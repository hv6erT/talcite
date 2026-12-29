#include "tal/stalls.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "platform/core.hpp"

#ifdef _WIN32
#include <windows.h>
#include <tlhelp32.h>
#else
#include <cerrno>
#include <csignal>
#include <dlfcn.h>
#include <execinfo.h>
#include <pthread.h>
#include <unistd.h>
#endif

namespace tal {

namespace {

// How many frames of a stack are told at most.
constexpr std::size_t deepest = 64;

// How long a dump waits before the next one while the loop is still silent.
constexpr std::chrono::seconds between{15};

// The frames of one thread, innermost first.
struct Stack {
    std::uint64_t thread = 0;
    std::array<std::uintptr_t, deepest> frames{};
    std::size_t many = 0;
};

// Milliseconds of the steady clock, for the beats of the loop.
std::int64_t now_ms() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// `address` as the module it lies in and how far into it: "C:\\tal\\twa.exe+0x6fc2ee", the form
// a symbolizer takes back to a function and a line.
std::string placed(std::uintptr_t address) {
    char made[1100];

#ifdef _WIN32
    HMODULE module = nullptr;
    wchar_t name[MAX_PATH] = L"?";

    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(address), &module) && module != nullptr)
        (void)GetModuleFileNameW(module, name, MAX_PATH);

    (void)std::snprintf(made, sizeof made, "%ls+0x%llx", name, static_cast<unsigned long long>(address - reinterpret_cast<std::uintptr_t>(module)));
#else
    Dl_info found{};

    if (dladdr(reinterpret_cast<void*>(address), &found) != 0 && found.dli_fname != nullptr)
        (void)std::snprintf(made, sizeof made, "%s+0x%llx", found.dli_fname, static_cast<unsigned long long>(address - reinterpret_cast<std::uintptr_t>(found.dli_fbase)));
    else (void)std::snprintf(made, sizeof made, "?+0x%llx", static_cast<unsigned long long>(address));
#endif

    return made;
}

#ifdef _WIN32

// The stack of the thread `id`, read while it is suspended: nothing is allocated meanwhile, since
// the thread may hold the lock of the heap; empty for a thread that cannot be opened.
Stack stack_of(DWORD id) {
    Stack made;

    made.thread = id;

    HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, id);

    if (thread == nullptr) return made;

    if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
        CONTEXT context{};

        context.ContextFlags = CONTEXT_FULL;

        if (GetThreadContext(thread, &context)) {
#if defined(_M_X64) || defined(__x86_64__)
            while (made.many < deepest && context.Rip != 0) {
                made.frames[made.many++] = static_cast<std::uintptr_t>(context.Rip);

                DWORD64 base = 0;
                PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(context.Rip, &base, nullptr);

                if (function == nullptr) {
                    context.Rip = *reinterpret_cast<DWORD64*>(context.Rsp);
                    context.Rsp += 8;

                    continue;
                }

                PVOID handler = nullptr;
                DWORD64 established = 0;

                (void)RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, context.Rip, function, &context, &handler, &established, nullptr);
            }
#endif
        }

        (void)ResumeThread(thread);
    }

    (void)CloseHandle(thread);

    return made;
}

// The stacks of every thread of the program but the one asking, each read alone (`stack_of`).
std::vector<Stack> stacks() {
    std::vector<DWORD> threads;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 entry{};

    entry.dwSize = sizeof entry;

    if (snapshot != INVALID_HANDLE_VALUE && Thread32First(snapshot, &entry)) {
        do {
            if (entry.th32OwnerProcessID == GetCurrentProcessId() && entry.th32ThreadID != GetCurrentThreadId()) threads.push_back(entry.th32ThreadID);
        } while (Thread32Next(snapshot, &entry));
    }

    if (snapshot != INVALID_HANDLE_VALUE) (void)CloseHandle(snapshot);

    std::vector<Stack> made;

    for (const DWORD one : threads) made.push_back(stack_of(one));

    return made;
}

// The number the system gives the thread that runs this, as the stacks tell it.
std::uint64_t thread_number() { return GetCurrentThreadId(); }

#else

// The stack a signal caught (`caught`), handed to the thread waiting for it (`told`).
Stack signalled;
std::atomic<bool> told{false};

// Catches the stack of the thread the signal came to: `backtrace` only, nothing allocated. The
// thread goes on where it stood, so the error of its last call is left as it was.
void caught(int) {
    const int error = errno;

    signalled.many = static_cast<std::size_t>(::backtrace(reinterpret_cast<void**>(signalled.frames.data()), static_cast<int>(deepest)));
    errno = error;
    told.store(true);
}

// The signal that asks a thread for its stack.
constexpr int asking = SIGUSR2;

// The stack of the loop's thread `loop` (told as `number`), asked for by a signal (`caught`),
// within a second; on POSIX a thread cannot be read from outside, so the loop's thread alone is
// told.
std::vector<Stack> stacks(pthread_t loop, std::uint64_t number) {
    told.store(false);
    signalled = Stack{};
    signalled.thread = number;

    if (pthread_kill(loop, asking) != 0) return {};

    for (int waited = 0; waited < 100 && !told.load(); ++waited) ::usleep(10000);

    if (!told.load()) return {};

    return {signalled};
}

// The number the system gives the thread that runs this, as the stacks tell it.
std::uint64_t thread_number() {
#ifdef __APPLE__
    std::uint64_t made = 0;

    (void)pthread_threadid_np(nullptr, &made);

    return made;
#else
    return static_cast<std::uint64_t>(::gettid());
#endif
}

#endif

}

// What the watch and the beats of the loop share: when the loop last answered, the loop's thread,
// the file, and the stop.
struct StallWatch::Held {
    std::atomic<std::int64_t> asked{0};
    std::atomic<std::int64_t> beat{0};
    std::atomic<std::uint64_t> thread{0};
#ifndef _WIN32
    pthread_t loop{};
    std::atomic<bool> known{false};
#endif
    std::mutex guard;
    std::condition_variable stirred;
    bool stopping = false;
};

// Watches `loop` from a thread of its own: the loop is asked to answer (a work that notes the time)
// once it answered the last ask, looked at a few times within `patience` (at most once a second),
// and when it has not answered for `patience` the stacks of the program are added to `file`: on
// Windows those of every thread, on POSIX that of the loop's thread (asked by SIGUSR2, whose
// handler the watch takes for good), each frame as a module and how far into it (to be taken to
// functions by a symbolizer with the build that has the information of a debugger), then again at
// most every 15 s while the loop stays silent. For a program that stands still where nothing tells
// why: a call on the loop that waits on the system, a lock never let go.
StallWatch::StallWatch(Loop& loop, Path file, std::chrono::milliseconds patience) : held_(std::make_shared<Held>()) {
#ifndef _WIN32
    struct sigaction how{};

    how.sa_handler = caught;
    sigemptyset(&how.sa_mask);
    (void)sigaction(asking, &how, nullptr);

    std::array<void*, 1> warm{};

    (void)::backtrace(warm.data(), 1);
#endif

    held_->asked = now_ms();
    loop.post([held = held_] {
#ifndef _WIN32
        held->loop = pthread_self();
        held->known = true;
#endif
        held->thread = thread_number();
        held->beat = now_ms();
    });

    const std::chrono::milliseconds pace = std::clamp(patience / 4, std::chrono::milliseconds{50}, std::chrono::milliseconds{1000});

    thread_ = std::thread{[held = held_, &loop, where = platform::core::native(file), patience, pace] {
        std::int64_t dumped = 0;

        for (;;) {
            {
                std::unique_lock<std::mutex> kept{held->guard};

                if (held->stirred.wait_for(kept, pace, [&held] { return held->stopping; })) return;
            }

            // Answered: the loop is asked again. Not answered: it has been silent since asked.
            if (held->beat.load() >= held->asked.load()) {
                held->asked = now_ms();
                loop.post([held] { held->beat = now_ms(); });
                dumped = 0;

                continue;
            }

            const std::int64_t silent = now_ms() - held->asked.load();

            if (silent < patience.count()) continue;

            if (dumped != 0 && now_ms() - dumped < std::chrono::duration_cast<std::chrono::milliseconds>(between).count()) continue;

            dumped = now_ms();

#ifdef _WIN32
            const std::vector<Stack> all = stacks();
#else
            const std::vector<Stack> all = held->known.load() ? stacks(held->loop, held->thread.load()) : std::vector<Stack>{};
#endif
            std::FILE* out = nullptr;

#ifdef _WIN32
            out = _wfopen(where.c_str(), L"a");
#else
            out = std::fopen(where.c_str(), "a");
#endif

            if (out == nullptr) continue;

            const std::time_t at = std::time(nullptr);
            std::tm fields{};
            char when[32] = "";

#ifdef _WIN32
            (void)localtime_s(&fields, &at);
#else
            (void)localtime_r(&at, &fields);
#endif
            (void)std::strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", &fields);
            (void)std::fprintf(out, "=== %s: the loop silent for %lld ms (thread %llu)\n", when, static_cast<long long>(silent), static_cast<unsigned long long>(held->thread.load()));

            for (const Stack& one : all) {
                (void)std::fprintf(out, "thread %llu%s\n", static_cast<unsigned long long>(one.thread), one.thread == held->thread.load() ? " (the loop)" : "");

                for (std::size_t at_frame = 0; at_frame < one.many; ++at_frame) (void)std::fprintf(out, "    %s\n", placed(one.frames[at_frame]).c_str());
            }

            (void)std::fclose(out);
        }
    }};
}

// Stops the watch and waits for its thread.
StallWatch::~StallWatch() {
    {
        const std::lock_guard<std::mutex> kept{held_->guard};

        held_->stopping = true;
    }

    held_->stirred.notify_all();
    thread_.join();
}

}
