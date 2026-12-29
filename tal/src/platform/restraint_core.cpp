#include "restraint.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <optional>
#include <string>

#include "core.hpp"

#include "tal/trouble.hpp"

#ifdef _WIN32

#include <windows.h>

#else

#include <cerrno>
#include <csignal>
#include <sys/types.h>

#ifdef __linux__
#include <charconv>
#include <cstdio>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <sched.h>
#include <string_view>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <system_error>
#include <unistd.h>
#endif

#endif

// Holding a running program where it stands and holding it to a part of the machine, with all it
// started. On Windows the job of the program does most of it, also for what starts later. On Linux
// the processes are found in /proc, and what they start later inherits what was set. A control
// group would hold them more tightly, but only a service whose group was delegated to it may make
// one, so that is for such a service. Other systems hold and release by signals and refuse an
// allowance.

namespace tal::platform {

// `many` logical processors out of `cores` (each a core with its logical processors), one of every
// core before a second of any, after the first `skipped` in that order and on from its start again
// once it ends; all of them for 0 or for more than there are.
std::vector<int> spread_over(const std::vector<std::vector<int>>& cores, unsigned many, unsigned skipped) {
    std::vector<int> made;
    std::size_t deepest = 0;

    for (const std::vector<int>& one : cores) deepest = std::max(deepest, one.size());

    for (std::size_t at = 0; at < deepest; ++at)
        for (const std::vector<int>& one : cores)
            if (at < one.size()) made.push_back(one[at]);

    if (many == 0 || many >= made.size()) return made;

    std::rotate(made.begin(), made.begin() + static_cast<std::ptrdiff_t>(skipped % made.size()), made.end());
    made.resize(many);

    return made;
}

// Counts a sample of a family of processes. Its time adds up those alive and what their children
// waited for used, so it falls when a process goes that nobody of the family waited for; what is
// missing then was used all the same and is kept.
void Meter::add(const Sample& sample) {
    if (sample.computed < last_) lost_ += last_ - sample.computed;

    last_ = sample.computed;
    whole_.computed = std::max(whole_.computed, last_ + lost_);
    whole_.peak = std::max(whole_.peak, sample.memory);
}

namespace {

// How many times the processes of a program are looked through for new ones. Each time those found
// are held, so only a program that starts others without end gets this far.
[[maybe_unused]] constexpr int rounds = 64;

// Keeps the first trouble of several steps, so that the rest are still taken.
[[maybe_unused]] void keep_first(std::optional<Trouble>& kept, Trouble met) {
    if (!kept) kept = std::move(met);
}

#ifdef _WIN32

using Suspending = LONG(WINAPI*)(HANDLE);
using Informing = BOOL(WINAPI*)(HANDLE, int, void*, DWORD);

// The state of power throttling as `SetProcessInformation` takes it (Windows 10 1709); declared
// here, because older SDKs lack it.
struct Throttling {
    ULONG version = 1;
    ULONG control = 1;
    ULONG state = 0;
};

// The number of ProcessPowerThrottling among the kinds of information on a process.
constexpr int power_throttling = 4;

// A function of a library that is always loaded, or null where this Windows has none.
template <typename Function>
[[nodiscard]] Function found_in(const wchar_t* library, const char* name) {
    const HMODULE held = GetModuleHandleW(library);

    return held == nullptr ? nullptr : reinterpret_cast<Function>(reinterpret_cast<void*>(GetProcAddress(held, name)));
}

// The numbers of the processes in the job now; nothing when the system does not tell.
[[nodiscard]] std::vector<DWORD> processes_of(HANDLE job) {
    std::vector<std::byte> room(sizeof(JOBOBJECT_BASIC_PROCESS_ID_LIST) + 64 * sizeof(ULONG_PTR));

    for (;;) {
        const BOOL done = QueryInformationJobObject(job, JobObjectBasicProcessIdList, room.data(), static_cast<DWORD>(room.size()), nullptr);

        if (done == 0 && GetLastError() == ERROR_MORE_DATA) {
            room.resize(room.size() * 2);

            continue;
        }

        if (done == 0) return {};

        const auto* told = reinterpret_cast<const JOBOBJECT_BASIC_PROCESS_ID_LIST*>(room.data());

        std::vector<DWORD> made;

        for (DWORD at = 0; at < told->NumberOfProcessIdsInList; ++at) made.push_back(static_cast<DWORD>(told->ProcessIdList[at]));

        return made;
    }
}

// Opens a process of the job by its number; null when it is gone or its number is someone else's
// by now, and null with `ERROR_ACCESS_DENIED` when it is there and out of our reach. The full right
// to ask is tried first, since older systems tell the job of a process for no less.
[[nodiscard]] HANDLE opened_in(HANDLE job, DWORD which, DWORD rights) {
    HANDLE one = OpenProcess(rights | PROCESS_QUERY_INFORMATION, FALSE, which);

    if (one == nullptr && GetLastError() == ERROR_ACCESS_DENIED) one = OpenProcess(rights | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, which);

    if (one == nullptr) return nullptr;

    BOOL ours = FALSE;

    const bool told = IsProcessInJob(one, job, &ours) != 0;

    if (told && ours != FALSE) return one;

    CloseHandle(one);
    SetLastError(told ? ERROR_INVALID_PARAMETER : ERROR_ACCESS_DENIED);

    return nullptr;
}

// The cores of the machine with the logical processors of each that `system` has.
[[nodiscard]] std::vector<std::vector<int>> cores_among(DWORD_PTR system) {
    DWORD much = 0;

    (void)GetLogicalProcessorInformation(nullptr, &much);

    std::vector<SYSTEM_LOGICAL_PROCESSOR_INFORMATION> told(much / sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION));
    std::vector<std::vector<int>> made;

    if (!told.empty() && GetLogicalProcessorInformation(told.data(), &much) != 0) {
        for (const SYSTEM_LOGICAL_PROCESSOR_INFORMATION& one : told) {
            if (one.Relationship != RelationProcessorCore) continue;

            std::vector<int> core;

            for (int at = 0; at < static_cast<int>(sizeof(DWORD_PTR) * 8); ++at)
                if ((one.ProcessorMask & system & (DWORD_PTR{1} << at)) != 0) core.push_back(at);

            if (!core.empty()) made.push_back(std::move(core));
        }
    }

    if (!made.empty()) return made;

    for (int at = 0; at < static_cast<int>(sizeof(DWORD_PTR) * 8); ++at)
        if ((system & (DWORD_PTR{1} << at)) != 0) made.push_back({at});

    return made;
}

#endif

}

#ifdef _WIN32

// Lets the handles of the processes go; a program still held stays so, as one let go of keeps
// running.
Restraint::~Restraint() {
    for (void* one : suspended_) CloseHandle(one);
}

// Suspends every process of the job, and looks again until there is no new one: a process not yet
// suspended may have started another meanwhile. Without a job only the program itself. Throws once
// all that can be held are, when one of them cannot.
void Restraint::hold(void* process, void* job) {
    if (held_) return;

    static const auto suspend = found_in<Suspending>(L"ntdll.dll", "NtSuspendProcess");

    if (suspend == nullptr) throw Trouble{::tal::Kind::unsupported, "This system cannot hold a program."};

    std::optional<Trouble> met;

    if (job == nullptr) {
        HANDLE one = nullptr;

        if (DuplicateHandle(GetCurrentProcess(), process, GetCurrentProcess(), &one, 0, FALSE, DUPLICATE_SAME_ACCESS) == 0 || suspend(one) < 0) {
            if (one != nullptr) CloseHandle(one);

            throw Trouble{::tal::Kind::denied, "Cannot hold the program."};
        }

        suspended_.push_back(one);
    } else {
        std::set<DWORD> seen;

        for (int round = 0; round < rounds; ++round) {
            bool fresh = false;

            for (const DWORD which : processes_of(job)) {
                if (!seen.insert(which).second) continue;

                fresh = true;

                const HANDLE one = opened_in(job, which, PROCESS_SUSPEND_RESUME);

                if (one == nullptr) {
                    if (GetLastError() == ERROR_ACCESS_DENIED) keep_first(met, Trouble{::tal::Kind::denied, "Cannot hold a process of the program."});

                    continue;
                }

                if (suspend(one) < 0) {
                    keep_first(met, Trouble{::tal::Kind::denied, "Cannot hold a process of the program."});
                    CloseHandle(one);

                    continue;
                }

                suspended_.push_back(one);
            }

            if (!fresh) break;
        }
    }

    held_ = true;

    if (met) throw *met;
}

// Resumes what `hold()` suspended, the last one first, so that what a process started runs before
// the process that waits for it.
void Restraint::release() {
    static const auto resume = found_in<Suspending>(L"ntdll.dll", "NtResumeProcess");

    while (!suspended_.empty()) {
        if (resume != nullptr) (void)resume(suspended_.back());

        CloseHandle(suspended_.back());
        suspended_.pop_back();
    }

    held_ = false;
}

// What the processes of the job have used, also those that ended.
Consumption consumed_by(void* job) {
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION told{};
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};

    if (job == nullptr) throw Trouble{::tal::Kind::unsupported, "The program is in no job of ours, so what it uses is not known."};

    if (QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &told, sizeof told, nullptr) == 0 ||
        QueryInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits, nullptr) == 0)
        throw Trouble{std::error_code{static_cast<int>(GetLastError()), std::system_category()}, "The system does not tell what the program uses."};

    // The times are in units of 100 ns.
    return Consumption{std::chrono::nanoseconds{(told.TotalUserTime.QuadPart + told.TotalKernelTime.QuadPart) * 100}, static_cast<std::uint64_t>(limits.PeakJobMemoryUsed)};
}

// Holds the job to the allowance. What it once limited stays limited, to everything when the
// allowance says so: a limit taken off the job would leave its processes as they were.
void Restraint::allow(void* process, void* job, const Allowance& allowance) {
    if (allowance == Allowance{} && allowance_ == Allowance{}) return;

    if (job == nullptr) throw Trouble{::tal::Kind::unsupported, "The program is in no job of ours, so it cannot be limited."};

    std::optional<Trouble> met;

    DWORD_PTR ours = 0;
    DWORD_PTR system = 0;

    (void)GetProcessAffinityMask(GetCurrentProcess(), &ours, &system);

    const std::vector<std::vector<int>> cores = cores_among(ours);
    const std::vector<int> all = spread_over(cores, 0);
    const std::vector<int> some = spread_over(cores, allowance.cores, allowance.skipped);
    const bool cores_change = allowance.cores != allowance_.cores || allowance.skipped != allowance_.skipped;

    if (cores_change || allowance.priority != allowance_.priority) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit{};

        bool done = QueryInformationJobObject(job, JobObjectExtendedLimitInformation, &limit, sizeof limit, nullptr) != 0;

        if (cores_change) {
            limit.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_AFFINITY;
            limit.BasicLimitInformation.Affinity = 0;

            for (const int one : some) limit.BasicLimitInformation.Affinity |= DWORD_PTR{1} << one;

            // On a machine of several groups of processors a process may have no mask at all.
            if (limit.BasicLimitInformation.Affinity == 0) done = false;
        }

        if (allowance.priority != allowance_.priority) {
            limit.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_PRIORITY_CLASS;
            limit.BasicLimitInformation.PriorityClass = allowance.priority == Priority::background ? IDLE_PRIORITY_CLASS : NORMAL_PRIORITY_CLASS;
        }

        if (!done || SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limit, sizeof limit) == 0) {
            keep_first(met, Trouble{::tal::Kind::unsupported, "Cannot limit the processors and the priority of the program."});
        } else {
            allowance_.cores = allowance.cores;
            allowance_.skipped = allowance.skipped;
            allowance_.priority = allowance.priority;
        }
    }

    // The system takes a share of the whole machine, in ten-thousandths, while the allowance gives
    // one of the processors allowed.
    const double share = std::min(allowance.share, 1.0);

    if (share != allowance_.share || (share < 1.0 && !all.empty())) {
        JOBOBJECT_CPU_RATE_CONTROL_INFORMATION rate{};

        if (share < 1.0) {
            const double whole = all.empty() ? share : share * static_cast<double>(some.size()) / static_cast<double>(all.size());

            rate.ControlFlags = JOB_OBJECT_CPU_RATE_CONTROL_ENABLE | JOB_OBJECT_CPU_RATE_CONTROL_HARD_CAP;
            rate.CpuRate = std::clamp<DWORD>(static_cast<DWORD>(whole * 10000.0), 1, 10000);
        }

        if (SetInformationJobObject(job, JobObjectCpuRateControlInformation, &rate, sizeof rate) == 0)
            keep_first(met, Trouble{::tal::Kind::unsupported, "This system cannot limit the time a program computes."});
        else
            allowance_.share = share;
    }

    // Throttling belongs to each process on its own, so each call says it to every one there is.
    if (allowance.frugal || allowance_.frugal) {
        static const auto inform = found_in<Informing>(L"kernel32.dll", "SetProcessInformation");

        Throttling how;

        how.control = allowance.frugal ? 1 : 0;
        how.state = allowance.frugal ? 1 : 0;

        bool done = inform != nullptr && inform(process, power_throttling, &how, sizeof how) != 0;

        if (done) {
            for (const DWORD which : processes_of(job)) {
                const HANDLE one = opened_in(job, which, PROCESS_SET_INFORMATION);

                if (one == nullptr) continue;

                (void)inform(one, power_throttling, &how, sizeof how);
                CloseHandle(one);
            }

            allowance_.frugal = allowance.frugal;
        } else {
            keep_first(met, Trouble{::tal::Kind::unsupported, "This system cannot run a program at a lower clock."});
        }
    }

    if (met) throw *met;
}

#else

namespace {

#ifdef __linux__

// What /proc says of a process, or of one of its threads.
struct Known {
    std::int64_t which = 0;
    std::int64_t parent = 0;
    std::int64_t group = 0;
    std::int64_t session = 0;
    std::uint64_t since = 0;
    std::uint64_t ticks = 0;
    std::uint64_t pages = 0;
};

// The numbers a folder of /proc lists: the processes, or the threads of one.
[[nodiscard]] std::vector<std::int64_t> numbers_in(const std::string& folder) {
    std::vector<std::int64_t> made;

    DIR* const held = ::opendir(folder.c_str());

    if (held == nullptr) return made;

    while (const dirent* const one = ::readdir(held)) {
        const std::string_view name{one->d_name};

        std::int64_t which = 0;

        const auto [end, why] = std::from_chars(name.data(), name.data() + name.size(), which);

        if (why == std::errc{} && end == name.data() + name.size()) made.push_back(which);
    }

    ::closedir(held);

    return made;
}

// The process as /proc/<which>/stat tells it, or nothing when it is gone. The name stands in
// brackets and may hold anything, brackets and spaces too, so the fields are read after the last
// closing one: the state, the parent, the group, the session, from the twelfth four times in ticks
// (its own and those of the children it waited for, in the program and in the system), the time of
// its start as the twentieth and the pages it holds in memory as the twenty-second.
[[nodiscard]] std::optional<Known> known(std::int64_t which) {
    const int held = ::open(("/proc/" + std::to_string(which) + "/stat").c_str(), O_RDONLY | O_CLOEXEC);

    if (held < 0) return std::nullopt;

    char room[1024];

    const ssize_t much = ::read(held, room, sizeof room);

    ::close(held);

    if (much <= 0) return std::nullopt;

    const std::string_view said{room, static_cast<std::size_t>(much)};
    const std::size_t named = said.rfind(')');

    if (named == std::string_view::npos) return std::nullopt;

    Known made;

    made.which = which;

    std::size_t at = named + 1;

    for (int field = 0; at < said.size(); ++field) {
        while (at < said.size() && said[at] == ' ') ++at;

        const std::size_t end = std::min(said.find(' ', at), said.size());
        const std::string_view word = said.substr(at, end - at);

        const auto read = [&word](auto& into) { (void)std::from_chars(word.data(), word.data() + word.size(), into); };

        if (field == 1) read(made.parent);
        else if (field == 2) read(made.group);
        else if (field == 3) read(made.session);
        else if (field >= 11 && field <= 14) {
            std::uint64_t more = 0;

            read(more);
            made.ticks += more;
        } else if (field == 19) {
            read(made.since);
        } else if (field == 21) {
            read(made.pages);

            return made;
        }

        at = end;
    }

    return std::nullopt;
}

// The processes of the program: its group, its session, and everything any of them started, also in
// groups and sessions of their own, each parent before what it started.
[[nodiscard]] std::vector<Known> family_of(std::int64_t leader) {
    std::multimap<std::int64_t, Known> children;
    std::vector<Known> made;
    std::set<std::int64_t> taken;

    for (const std::int64_t which : numbers_in("/proc")) {
        const std::optional<Known> one = known(which);

        if (!one) continue;

        children.emplace(one->parent, *one);

        if (one->which == leader || one->group == leader || one->session == leader) {
            taken.insert(one->which);
            made.push_back(*one);
        }
    }

    for (std::size_t at = 0; at < made.size(); ++at) {
        const auto [first, last] = children.equal_range(made[at].which);

        for (auto one = first; one != last; ++one)
            if (taken.insert(one->second.which).second) made.push_back(one->second);
    }

    return made;
}

// The cores of the machine with the logical processors of each that this program may run on.
[[nodiscard]] std::vector<std::vector<int>> cores_among(const cpu_set_t& ours) {
    std::map<std::pair<int, int>, std::vector<int>> made;

    const auto told = [](int which, const char* what, int otherwise) {
        const std::string where = "/sys/devices/system/cpu/cpu" + std::to_string(which) + "/topology/" + what;

        std::FILE* const held = std::fopen(where.c_str(), "re");

        int value = otherwise;

        if (held != nullptr) {
            if (std::fscanf(held, "%d", &value) != 1) value = otherwise;

            std::fclose(held);
        }

        return value;
    };

    for (int one = 0; one < CPU_SETSIZE; ++one)
        if (CPU_ISSET(one, &ours)) made[{told(one, "physical_package_id", 0), told(one, "core_id", one)}].push_back(one);

    std::vector<std::vector<int>> cores;

    for (auto& [where, core] : made) cores.push_back(std::move(core));

    return cores;
}

// What sched_setattr takes, up to the clamps of utilization (Linux 5.3); declared here, because
// older headers lack them.
struct Scheduling {
    std::uint32_t size = sizeof(Scheduling);
    std::uint32_t policy = 0;
    std::uint64_t flags = 0;
    std::int32_t nice = 0;
    std::uint32_t priority = 0;
    std::uint64_t runtime = 0;
    std::uint64_t deadline = 0;
    std::uint64_t period = 0;
    std::uint32_t least = 0;
    std::uint32_t most = 0;
};

// The policy and its parameters stay as they are (0x08, 0x10) and the upper clamp is set (0x40).
constexpr std::uint64_t clamping = 0x08 | 0x10 | 0x40;

// The clamp of a frugal program, out of 1024: the clock the scheduler asks for on its account.
constexpr std::uint32_t frugal_clamp = 410;
constexpr std::uint32_t whole_clamp = 1024;

// The nice value of a program in the background, the last there is.
constexpr int last_nice = 19;

// Whether a call on a thread failed for another reason than the thread being gone.
[[nodiscard]] bool refused(long done) { return done != 0 && errno != ESRCH; }

#endif

}

// What the family of the program `leader` has used, as /proc tells it now.
Sample sampled(std::int64_t leader) {
#ifdef __linux__
    static const long ticking = ::sysconf(_SC_CLK_TCK);
    static const long paged = ::sysconf(_SC_PAGESIZE);

    Sample made;

    for (const Known& one : family_of(leader)) {
        made.computed += std::chrono::nanoseconds{static_cast<std::int64_t>(one.ticks) * (1'000'000'000 / std::max(ticking, 1L))};
        made.memory += one.pages * static_cast<std::uint64_t>(std::max(paged, 0L));
    }

    return made;
#else
    (void)leader;

    throw Trouble{::tal::Kind::unsupported, "This system tells what a program used only after its end."};
#endif
}

// Stops the program's group at once, and on Linux then the rest of its family, looking again until
// there is no new process: one not yet stopped may have started another meanwhile.
void Restraint::hold(std::int64_t leader) {
    if (held_) return;

    if (::kill(-static_cast<pid_t>(leader), SIGSTOP) != 0 && errno != ESRCH)
        throw Trouble{std::error_code{errno, std::generic_category()}, "Cannot hold the program."};

    held_ = true;

#ifdef __linux__
    std::set<std::int64_t> seen;

    for (int round = 0; round < rounds; ++round) {
        bool fresh = false;

        for (const Known& one : family_of(leader)) {
            if (!seen.insert(one.which).second) continue;

            fresh = true;

            if (one.group == leader) continue;

            if (::kill(static_cast<pid_t>(one.which), SIGSTOP) == 0) stopped_.emplace_back(one.which, one.since);
        }

        if (!fresh) break;
    }
#endif
}

// Lets the program go on: what stood outside its group first, the last found before the others, and
// then the group, so that a shell never wakes to find its job still stopped. A number that belongs
// to another process by now is left alone.
void Restraint::release(std::int64_t leader) {
    if (!held_) return;

#ifdef __linux__
    while (!stopped_.empty()) {
        const auto [which, since] = stopped_.back();

        stopped_.pop_back();

        if (const std::optional<Known> one = known(which); one && one->since == since) (void)::kill(static_cast<pid_t>(which), SIGCONT);
    }
#endif

    (void)::kill(-static_cast<pid_t>(leader), SIGCONT);

    held_ = false;
}

// Sets the allowance on every thread of the program's family, looking again until there is no new
// one; what they start later inherits it. The nice value may only go up without a privilege, so a
// program once in the background usually stays there, and asking it back is `Kind::denied`.
void Restraint::allow(std::int64_t leader, const Allowance& allowance) {
    if (allowance == Allowance{} && allowance_ == Allowance{}) return;

#ifdef __linux__
    std::optional<Trouble> met;

    const bool cores_change = allowance.cores != allowance_.cores || allowance.skipped != allowance_.skipped;
    const bool priority_changes = allowance.priority != allowance_.priority;
    const bool clock_changes = allowance.frugal != allowance_.frugal;

    cpu_set_t some;

    CPU_ZERO(&some);

    if (cores_change) {
        cpu_set_t ours;

        CPU_ZERO(&ours);

        if (::sched_getaffinity(0, sizeof ours, &ours) != 0)
            throw Trouble{std::error_code{errno, std::generic_category()}, "The processors of the machine are not known."};

        for (const int one : spread_over(cores_among(ours), allowance.cores, allowance.skipped)) CPU_SET(one, &some);
    }

    const int nice = allowance.priority == Priority::background ? last_nice : ::getpriority(PRIO_PROCESS, 0);

    Scheduling clock;

    clock.flags = clamping;
    clock.most = allowance.frugal ? frugal_clamp : whole_clamp;

    bool cores_held = true;
    bool priority_held = true;
    bool clock_held = true;

    std::set<std::int64_t> seen;

    for (int round = 0; round < rounds; ++round) {
        bool fresh = false;

        for (const Known& process : family_of(leader)) {
            for (const std::int64_t one : numbers_in("/proc/" + std::to_string(process.which) + "/task")) {
                if (!seen.insert(one).second) continue;

                fresh = true;

                const auto thread = static_cast<pid_t>(one);

                if (cores_change && refused(::sched_setaffinity(thread, sizeof some, &some))) {
                    cores_held = false;
                    keep_first(met, Trouble{std::error_code{errno, std::generic_category()}, "Cannot limit the processors of the program."});
                }

                if (priority_changes && refused(::setpriority(PRIO_PROCESS, static_cast<id_t>(thread), nice))) {
                    priority_held = false;
                    keep_first(met, Trouble{::tal::Kind::denied, "Cannot change the priority of the program."});
                }

                if (clock_changes && refused(::syscall(SYS_sched_setattr, thread, &clock, 0))) {
                    clock_held = false;
                    keep_first(met, Trouble{::tal::Kind::unsupported, "This system cannot run a program at a lower clock."});
                }
            }
        }

        if (!fresh) break;
    }

    if (cores_held) {
        allowance_.cores = allowance.cores;
        allowance_.skipped = allowance.skipped;
    }

    if (priority_held) allowance_.priority = allowance.priority;
    if (clock_held) allowance_.frugal = allowance.frugal;

    if (allowance.share < 1.0) keep_first(met, Trouble{::tal::Kind::unsupported, "This system limits the time a program computes only through control groups."});

    if (met) throw *met;
#else
    (void)leader;

    throw Trouble{::tal::Kind::unsupported, "This system cannot limit a running program."};
#endif
}

#endif

}
