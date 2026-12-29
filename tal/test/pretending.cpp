#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include "tal/app.hpp"
#include "tal/controls.hpp"
#include "tal/document.hpp"
#include "tal/executor.hpp"
#include "tal/process.hpp"
#include "tal/task.hpp"
#include "tal/testing.hpp"
#include "tal/text.hpp"

#ifdef _WIN32

#include <io.h>
#include <windows.h>

#else

#include <sys/ioctl.h>
#include <sys/resource.h>
#include <unistd.h>

#ifdef __linux__
#include <sched.h>
#endif

#endif

// The programs a trial binary pretends to be (`--pretending <name> ...`), shared by every suite.
// The helpers live in the trials, not in the libraries: the binary starts itself, so the trials of
// starting programs do not depend on whether the machine happens to have a shell, `echo` or cmd.

namespace {

using Given = std::span<const std::string>;

// The first argument, or nothing.
[[nodiscard]] std::string first(Given given) { return given.empty() ? std::string{} : given[0]; }

// The first argument as milliseconds, zero without it.
[[nodiscard]] std::chrono::milliseconds waited_for(Given given) {
    return std::chrono::milliseconds{given.empty() ? 0 : std::atoi(given[0].c_str())};
}

// Writes the text to the stream as it is and flushes it at once.
void say(std::FILE* into, const std::string& what) {
    if (!what.empty()) std::fwrite(what.data(), 1, what.size(), into);

    std::fflush(into);
}

// The value of an environment variable in UTF-8, or "<none>" when it is not set.
[[nodiscard]] std::string around(const std::string& name) {
#ifdef _WIN32
    std::wstring room(32767, L'\0');

    const DWORD much = GetEnvironmentVariableW(tal::text::wide(name).c_str(), room.data(), static_cast<DWORD>(room.size()));

    if (much == 0) return "<none>";

    room.resize(much);

    return tal::text::narrow(room);
#else
    const char* told = std::getenv(name.c_str());

    return told == nullptr ? std::string{"<none>"} : std::string{told};
#endif
}

// The current folder in UTF-8.
[[nodiscard]] std::string here() {
#ifdef _WIN32
    return tal::text::narrow(std::filesystem::current_path().wstring());
#else
    return std::filesystem::current_path().string();
#endif
}

#ifdef _WIN32

// Takes every console event as handled, so that a Ctrl-Break does not end the program.
BOOL WINAPI deaf_to_breaks(DWORD) { return TRUE; }

// A line typed into the console, in UTF-8, without its line end; false at the end of the input.
// The C library reads the console in the console's code page (852 or 1250 on a Polish Windows),
// which has no place for many letters and turns them into others, so a console is read as UTF-16
// (ReadConsoleW) whatever its code page; input that is no console is read as it comes.
bool typed_line(std::string& line) {
    const HANDLE in = GetStdHandle(STD_INPUT_HANDLE);

    DWORD mode = 0;

    if (GetConsoleMode(in, &mode) == 0) return static_cast<bool>(std::getline(std::cin, line));

    std::wstring wide;

    while (true) {
        wchar_t one = 0;
        DWORD got = 0;

        if (ReadConsoleW(in, &one, 1, &got, nullptr) == 0 || got == 0) {
            if (wide.empty()) return false;

            break;
        }

        if (one == L'\n') break;

        wide += one;
    }

    line = tal::text::narrow(wide);

    return true;
}

#else

// A line of the input without its line end; false at the end of the input.
[[nodiscard]] bool typed_line(std::string& line) { return static_cast<bool>(std::getline(std::cin, line)); }

#endif

// Writes the first argument to the output.
[[nodiscard]] int spoken(Given given) {
    say(stdout, first(given));

    return 0;
}

// Writes the first argument to the errors.
[[nodiscard]] int moaned(Given given) {
    say(stderr, first(given));

    return 0;
}

// Writes to both streams.
[[nodiscard]] int both(Given) {
    say(stdout, "output");
    say(stderr, "error");

    return 0;
}

// Copies the input to the output until the input ends.
[[nodiscard]] int echoed(Given) {
    char room[4096];

    for (;;) {
        const std::size_t got = std::fread(room, 1, sizeof(room), stdin);

        if (got == 0) break;

        std::fwrite(room, 1, got, stdout);
    }

    std::fflush(stdout);

    return 0;
}

// More than a pipe holds, on both streams in turn. A reader that forgot to read both at once would
// get stuck here and wait forever.
[[nodiscard]] int much(Given) {
    const std::string one(1000, 'x');

    for (int at = 0; at < 300; ++at) {
        say(stdout, one);
        say(stderr, one);
    }

    return 0;
}

// Ends with the code given as the first argument.
[[nodiscard]] int coded(Given given) { return given.empty() ? 0 : std::atoi(given[0].c_str()); }

// Sleeps as many milliseconds as given.
[[nodiscard]] int sleeping(Given given) {
    std::this_thread::sleep_for(waited_for(given));

    return 0;
}

// A program that will not be asked to end: it ignores SIGTERM (Ctrl-Break on Windows) and sleeps
// on, so that only killing ends it.
[[nodiscard]] int stubborn(Given given) {
#ifdef _WIN32
    SetConsoleCtrlHandler(&deaf_to_breaks, TRUE);
#else
    (void)std::signal(SIGTERM, SIG_IGN);
#endif

    say(stdout, "ready\n");

    std::this_thread::sleep_for(waited_for(given));

    return 0;
}

// A parent with a grandchild: it starts itself as `sleeping` without any library, by a plain
// fork/exec or CreateProcessW, with no group of its own and no job, prints the grandchild's number
// and sleeps as long. That is what a shell or a batch file that started the real program looks
// like: killing the parent alone would leave the grandchild alive.
//
// On Windows the grandchild is `noted`, and the parent prints its number only once it has written
// it: a process still loading its libraries does not take a console event yet, and a Ctrl-Break
// sent a few milliseconds after its start reached the parent alone (verify.py 30.10: the parent
// ended with 0xC000013A after 2 to 10 ms, the grandchild slept on).
[[nodiscard]] int parent(Given given) {
    const std::string rest = first(given);

#ifdef _WIN32
    const std::filesystem::path note =
        std::filesystem::temp_directory_path() / ("talcite-parent-" + std::to_string(GetCurrentProcessId()));

    std::error_code gone;

    std::filesystem::remove(note, gone);

    std::wstring line = L"\"" + tal::text::wide(tal::testing::mine().text()) + L"\" --pretending noted \"" + note.wstring() +
                        L"\" " + tal::text::wide(rest);

    STARTUPINFOW setting{};
    setting.cb = sizeof setting;

    PROCESS_INFORMATION told{};

    if (CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &setting, &told) == 0) return 3;

    CloseHandle(told.hThread);
    CloseHandle(told.hProcess);

    for (int tries = 0; tries < 1000 && !std::filesystem::exists(note, gone); ++tries)
        std::this_thread::sleep_for(std::chrono::milliseconds{10});

    std::filesystem::remove(note, gone);

    say(stdout, std::to_string(told.dwProcessId) + "\n");
#else
    const std::string self{tal::testing::mine().stored()};
    const pid_t which = ::fork();

    if (which < 0) return 3;

    if (which == 0) {
        ::execl(self.c_str(), self.c_str(), "--pretending", "sleeping", rest.c_str(), static_cast<char*>(nullptr));
        ::_exit(127);
    }

    say(stdout, std::to_string(which) + "\n");
#endif

    std::this_thread::sleep_for(waited_for(given));

    return 0;
}

// A program let go has no pipes, so it speaks through the file named first: its number, and on
// POSIX also its session and parent. The file is written under another name and renamed in one
// piece, so that the reader never sees half of it. Then it sleeps as long as the second argument.
[[nodiscard]] int noted(Given given) {
#ifdef _WIN32
    const std::string made = std::to_string(GetCurrentProcessId());
#else
    const std::string made = std::to_string(::getpid()) + " " + std::to_string(::getsid(0)) + " " + std::to_string(::getppid());
#endif
    const std::filesystem::path where{first(given)};

    std::filesystem::path part = where;

    part += ".part";

    {
        std::ofstream out{part, std::ios::binary};

        out << made;
    }

    std::error_code why;

    std::filesystem::rename(part, where, why);

    if (given.size() > 1) std::this_thread::sleep_for(std::chrono::milliseconds{std::atoi(given[1].c_str())});

    return why ? 4 : 0;
}

// The size of the terminal as columns x rows: the window's on Windows, the terminal's on POSIX.
[[nodiscard]] std::string measured() {
#ifdef _WIN32
    CONSOLE_SCREEN_BUFFER_INFO told{};

    if (GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &told) == 0) return "?";

    return std::to_string(told.srWindow.Right - told.srWindow.Left + 1) + "x" +
           std::to_string(told.srWindow.Bottom - told.srWindow.Top + 1);
#else
    winsize told{};

    if (::ioctl(STDOUT_FILENO, TIOCGWINSZ, &told) != 0) return "?";

    return std::to_string(told.ws_col) + "x" + std::to_string(told.ws_row);
#endif
}

// A program in a terminal: it says whether its input and output are a terminal and how large that
// is, then answers line by line: `size` gives the size again, `bar` asks for a blinking bar for a
// cursor and `usual` for the terminal's usual one, `quit` ends it, anything else comes back after
// "got:".
[[nodiscard]] int tty(Given) {
#ifdef _WIN32
    const bool typed = _isatty(_fileno(stdin)) != 0 && _isatty(_fileno(stdout)) != 0;

    SetConsoleOutputCP(CP_UTF8);
#else
    const bool typed = ::isatty(STDIN_FILENO) != 0 && ::isatty(STDOUT_FILENO) != 0;
#endif

    say(stdout, std::string{"tty "} + (typed ? "1 " : "0 ") + measured() + "\n");

    std::string line;

    while (typed_line(line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();

        if (line == "quit") return 0;

        if (line == "size")
            say(stdout, "size " + measured() + "\n");
        else if (line == "bar")
            say(stdout, "\x1b[5 qbarred\n");
        else if (line == "usual")
            say(stdout, "\x1b[0 qas usual\n");
        else
            say(stdout, "got:" + line + "\n");
    }

    return 0;
}

// A shell's prompt as a shell integrated with its terminal gives it: two lines of output, the
// folder (OSC 7) and the marks of the prompt (OSC 133), then the prompt itself. It waits for a line
// and ends at `quit`.
[[nodiscard]] int prompted(Given) {
    say(stdout, "one\ntwo\n\x1b]7;file://here/tmp/prompted\x07\x1b]133;A\x07$ \x1b]133;B\x07");

    std::string line;

    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();

        if (line == "quit") return 0;
    }

    return 0;
}

// A program that says much and goes at once: three thousand numbered lines, more than one read of
// the terminal takes, then the mark of a finished command (OSC 133 D) and "bye". Its exit is known
// while the rest of what it said still waits to be read.
[[nodiscard]] int farewell(Given) {
    std::string made;

    for (int at = 0; at < 3000; ++at) made += "line " + std::to_string(at) + " of what goes before the end\n";

    made += "\x1b]133;D;0\x07" "bye\n";

    say(stdout, made);

    return 0;
}

// A program that leaves another one holding its terminal: on POSIX a child that sleeps three
// seconds with the terminal for its output. It says "left" and goes.
[[nodiscard]] int forsaking(Given) {
#ifndef _WIN32
    if (::fork() == 0) {
        (void)::sleep(3);

        ::_exit(0);
    }
#endif

    say(stdout, "left\n");

    return 0;
}

// Writes the current folder.
[[nodiscard]] int where(Given) {
    say(stdout, here());

    return 0;
}

// Writes the value of the environment variable named first.
[[nodiscard]] int surrounded(Given given) {
    say(stdout, given.empty() ? std::string{"<none>"} : around(given[0]));

    return 0;
}

// Writes every argument on a line of its own.
[[nodiscard]] int args(Given given) {
    std::string made;

    for (const std::string& one : given) {
        made += one;
        made += '\n';
    }

    say(stdout, made);

    return 0;
}

// A program of tal on the real console (`tal::App`): shows "ready", runs until its terminal ends,
// then writes into the file `given[0]` what its document heard ("closed", "told" or "none") and
// the code `run` gave; with "stuck" after it, it goes on sleeping after that, so that only the
// grace of the console ends it. With "aside" after it, the signals that end it reach another thread
// alone, which sleeps, so that only the console's waking (not the signal cutting its wait short)
// lets the program hear the end.
[[nodiscard]] int ending(Given given) {
#ifndef _WIN32
    if (given.size() > 1 && given[1] == "aside") {
        std::thread([] {
            while (true) std::this_thread::sleep_for(std::chrono::seconds{1});
        }).detach();

        sigset_t ends;

        sigemptyset(&ends);
        sigaddset(&ends, SIGHUP);
        sigaddset(&ends, SIGTERM);
        sigaddset(&ends, SIGALRM);
        (void)::pthread_sigmask(SIG_BLOCK, &ends, nullptr);
    }
#endif

    tal::App app;
    tal::Document document;
    std::string heard = "none";

    (void)document.children().add<tal::Label>("ready");

    const tal::Hook hearing = document.on<tal::Ended>([&heard](tal::Ended& what) { heard = what.why == tal::Ending::closed ? "closed" : "told"; });

    app.show(document);

    const int code = app.run();

    {
#ifdef _WIN32
        std::ofstream into{std::filesystem::path{tal::text::wide(first(given))}};
#else
        std::ofstream into{std::filesystem::path{first(given)}};
#endif

        into << heard << ' ' << code;
    }

    if (given.size() > 1 && given[1] == "stuck")
        while (true) std::this_thread::sleep_for(std::chrono::seconds{1});

    return code;
}

// Writes its first argument every ten milliseconds until it is killed, so that whoever reads knows
// whether it runs.
[[nodiscard]] int ticking(Given given) {
    for (;;) {
        say(stdout, first(given));
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
}

// Ticks with "a" beside another program it started, which ticks with "b" into the same output; on
// POSIX the other one has a session of its own, out of reach of a signal to the group.
[[nodiscard]] int ticking_both(Given) {
#ifdef _WIN32
    std::wstring line = L"\"" + tal::text::wide(tal::testing::mine().text()) + L"\" --pretending ticking b";

    STARTUPINFOW setting{};
    setting.cb = sizeof setting;
    setting.dwFlags = STARTF_USESTDHANDLES;
    setting.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    setting.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    setting.hStdError = GetStdHandle(STD_ERROR_HANDLE);

    PROCESS_INFORMATION told{};

    if (CreateProcessW(nullptr, line.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &setting, &told) == 0) return 3;

    CloseHandle(told.hThread);
    CloseHandle(told.hProcess);
#else
    const std::string self{tal::testing::mine().stored()};
    const pid_t which = ::fork();

    if (which < 0) return 3;

    if (which == 0) {
        (void)::setsid();
        ::execl(self.c_str(), self.c_str(), "--pretending", "ticking", "b", static_cast<char*>(nullptr));
        ::_exit(127);
    }
#endif

    const std::string mine[] = {"a"};

    return ticking(mine);
}

// Starts the program that ticks into the file `given[0]`, tied to this one unless "loose" comes
// after it, lets it go, held when "held" comes after it, and is killed by itself 200 ms later.
[[nodiscard]] int tying(Given given) {
    const auto told = [&given](std::string_view word) { return std::find(given.begin(), given.end(), word) != given.end(); };
    tal::Loop loop;
    tal::Command what;

    what.program = tal::testing::mine();
    what.arguments = {"--pretending", "ticking-into", first(given)};
    what.tied = !told("loose");

    {
        const tal::Process child = tal::wait(loop, tal::Process::start(what));

        (void)tal::wait(loop, child.output().read(1));

        if (told("held")) child.hold();
    }

    // Let go, the program goes on: only our end ends it.
    std::this_thread::sleep_for(std::chrono::milliseconds{200});

    // As a program that breaks: at once, with nothing of its own done.
#ifdef _WIN32
    (void)TerminateProcess(GetCurrentProcess(), 1);
#else
    (void)::raise(SIGKILL);
#endif

    return 0;
}

// Writes "." into the file `given[0]` every ten milliseconds, and once on the output at first.
[[nodiscard]] int ticking_into(Given given) {
#ifdef _WIN32
    std::ofstream into{std::filesystem::path{tal::text::wide(first(given))}};
#else
    std::ofstream into{std::filesystem::path{first(given)}};
#endif

    for (bool begun = false;; begun = true) {
        into << '.' << std::flush;

        if (!begun) say(stdout, "t");

        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
}

// The time of processors this process has used itself.
[[nodiscard]] std::chrono::milliseconds computed() {
#ifdef _WIN32
    FILETIME made{};
    FILETIME ended{};
    FILETIME kernel{};
    FILETIME user{};

    (void)GetProcessTimes(GetCurrentProcess(), &made, &ended, &kernel, &user);

    const auto ticks = [](const FILETIME& one) { return (static_cast<std::uint64_t>(one.dwHighDateTime) << 32) | one.dwLowDateTime; };

    return std::chrono::milliseconds{(ticks(kernel) + ticks(user)) / 10000};
#else
    rusage used{};

    (void)::getrusage(RUSAGE_SELF, &used);

    return std::chrono::milliseconds{(used.ru_utime.tv_sec + used.ru_stime.tv_sec) * 1000 + (used.ru_utime.tv_usec + used.ru_stime.tv_usec) / 1000};
#endif
}

// Computes until it has used `given[0]` milliseconds of processors, itself or, told "child", by a
// program it starts and waits for; then writes "." and goes on with every line it reads, until its
// input ends. It holds 32 MB meanwhile.
[[nodiscard]] int computing(Given given) {
    const std::chrono::milliseconds much{std::atoi(first(given).c_str())};
    std::vector<char> held(32 * 1024 * 1024, 'x');
    std::string line;

    for (int round = 1;; ++round) {
        if (given.size() > 1 && given[1] == "child") {
            tal::Loop loop;
            tal::Command what;

            what.program = tal::testing::mine();
            what.arguments = {"--pretending", "computing", first(given)};
            (void)tal::wait(loop, tal::Process::run(what));
        } else {
            while (computed() < much * round) held[static_cast<std::size_t>(round) % held.size()] ^= 1;
        }

        say(stdout, ".");

        if (!typed_line(line)) return 0;
    }
}

#ifdef _WIN32

// Writes into the file `given[0]` whether it has a console and whether that one has a window to
// see.
[[nodiscard]] int consoled(Given given) {
    const HWND window = GetConsoleWindow();
    std::ofstream into{std::filesystem::path{tal::text::wide(first(given))}};

    into << (GetConsoleCP() != 0 ? "console" : "none") << ' ' << (window != nullptr && IsWindowVisible(window) != 0 ? "seen" : "unseen") << std::flush;

    return 0;
}

#endif

// For every line it reads, writes how many logical processors it may run on and whether it stands
// in the background; "apart" when a second thread of it, there from the start, may run on others.
[[nodiscard]] int allowed(Given) {
    std::string line;

#ifdef __linux__
    std::atomic<pid_t> other{0};

    std::thread{[&other] {
        other = ::gettid();

        while (true) std::this_thread::sleep_for(std::chrono::seconds{1});
    }}.detach();

    while (other == 0) std::this_thread::yield();
#endif

    while (typed_line(line)) {
        int many = 0;
        bool behind = false;

#ifdef _WIN32
        DWORD_PTR ours = 0;
        DWORD_PTR system = 0;

        (void)GetProcessAffinityMask(GetCurrentProcess(), &ours, &system);

        for (; ours != 0; ours &= ours - 1) ++many;

        behind = GetPriorityClass(GetCurrentProcess()) == IDLE_PRIORITY_CLASS;
#else
#ifdef __linux__
        cpu_set_t ours;

        CPU_ZERO(&ours);
        (void)::sched_getaffinity(0, sizeof ours, &ours);

        many = CPU_COUNT(&ours);

        cpu_set_t theirs;

        CPU_ZERO(&theirs);
        (void)::sched_getaffinity(other, sizeof theirs, &theirs);

        if (CPU_EQUAL(&ours, &theirs) == 0) say(stdout, "apart ");
#endif
        behind = ::getpriority(PRIO_PROCESS, 0) == 19;
#endif

        say(stdout, std::to_string(many) + (behind ? " behind\n" : " beside\n"));
    }

    return 0;
}

// Every program above, registered under the name a trial gives after `--pretending`.
const tal::testing::Pretending pretended[] = {
    {"said", &spoken},       {"moaned", &moaned},     {"both", &both},         {"echo", &echoed},
    {"much", &much},         {"code", &coded},        {"sleeping", &sleeping}, {"stubborn", &stubborn},
    {"parent", &parent},     {"noted", &noted},       {"tty", &tty},           {"prompted", &prompted},
    {"farewell", &farewell}, {"forsaking", &forsaking}, {"where", &where},     {"around", &surrounded},
    {"args", &args},         {"ending", &ending},     {"ticking", &ticking},   {"ticking-both", &ticking_both},
    {"allowed", &allowed},   {"tying", &tying},       {"ticking-into", &ticking_into},
    {"computing", &computing},
#ifdef _WIN32
    {"consoled", &consoled},
#endif
};

}
