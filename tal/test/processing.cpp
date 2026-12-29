#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <thread>
#include <vector>

#include "tal/bytes.hpp"
#include "tal/emulator.hpp"
#include "tal/executor.hpp"
#include "tal/geometry.hpp"
#include "tal/port.hpp"
#include "tal/process.hpp"
#include "tal/stream.hpp"
#include "tal/surface.hpp"
#include "tal/task.hpp"
#include "tal/text.hpp"

#include "tal/testing.hpp"

#include "platform/restraint.hpp"
#include "platform/starting.hpp"
#include "quieting.hpp"

#ifdef __linux__
#include <sys/syscall.h>
#include <unistd.h>
#endif

// Streams and processes of tal::core: pipes in memory, running a program to its end, its streams,
// stopping and killing it, its terminal size, programs on their own and opened ones, through the
// scripted adapter whose programs the trials write. The system's adapter of platform/ will run
// the same trials with real programs.

namespace {

using tal::Command;
using tal::Exit;
using tal::Path;

using namespace std::chrono_literals;

// Counts the frames that are alive, as in the trials of tasks.
struct Sentinel {
    std::atomic<int>& alive;

    // One more frame alive.
    explicit Sentinel(std::atomic<int>& counter) : alive(counter) { ++alive; }

    // One frame fewer.
    ~Sentinel() { --alive; }

    Sentinel(const Sentinel&) = delete;
    Sentinel& operator=(const Sentinel&) = delete;
};

// The row `at` of an emulated screen as text, without the spaces at its end.
[[nodiscard]] std::string row(const tal::Emulator& screen, int at) {
    std::string made;

    for (const tal::Cell& each : screen.row(at).cells) made += each.cluster;

    while (!made.empty() && made.back() == ' ') made.pop_back();

    return made;
}

// Whether a row of an emulated screen holds `wanted`.
[[nodiscard]] bool shown(const tal::Emulator& screen, std::string_view wanted) {
    for (int at = 0; at < screen.size().high; ++at)
        if (row(screen, at).find(wanted) != std::string::npos) return true;

    return false;
}

// A command for a program with the given arguments.
[[nodiscard]] Command command(std::string_view program, std::vector<std::string> arguments = {}, tal::Mode mode = tal::Mode::piped) {
    Command made;

    made.program = Path{program};
    made.arguments = std::move(arguments);
    made.mode = mode;

    return made;
}

// A script that reads its input to the end, writes it back in capitals with a warning on its
// errors, and ends with code 3.
[[nodiscard]] tal::Task<int> shouting(tal::Running& with) {
    tal::Bytes all = co_await tal::drained(with.input);

    for (std::byte& one : all)
        if (one >= std::byte{'a'} && one <= std::byte{'z'}) one = static_cast<std::byte>(static_cast<int>(one) - 32);

    co_await with.output.write(std::move(all));
    co_await with.errors.write(tal::bytes("uwaga"));

    co_return 3;
}

// A script that waits for input that never comes, keeping a sentinel in its frame.
[[nodiscard]] tal::Task<int> waiting(tal::Running& with, std::atomic<int>& alive) {
    const Sentinel here{alive};

    (void)co_await with.input.read(1);

    co_return 0;
}

// The kind of trouble a task fails with, or none when it does not fail.
template <typename T>
[[nodiscard]] std::optional<tal::Kind> refused(tal::Loop& loop, tal::Task<T> work) {
    try {
        (void)tal::wait(loop, std::move(work));
    } catch (const tal::Trouble& why) {
        return why.kind();
    }

    return std::nullopt;
}

}

TRIAL("Stream: a pipe gives what was written in order, waits for more and ends when closed") {
    tal::Loop loop;
    auto [reading, writing] = tal::detail::piped();

    tal::wait(loop, writing.write(tal::bytes("abc")));
    tal::wait(loop, writing.write(tal::bytes("def")));
    SAME(tal::text::of(tal::wait(loop, reading.read(4))), std::string{"abcd"});
    SAME(tal::text::of(tal::wait(loop, reading.read(10))), std::string{"ef"});

    const auto [got, wrote] = tal::wait(loop, tal::all(reading.read(10), [](tal::Stream into) -> tal::Task<int> {
        co_await tal::to(tal::pool());
        co_await into.write(tal::bytes("!"));

        co_return 1;
    }(writing)));

    SAME(tal::text::of(got), std::string{"!"});
    SAME(wrote, 1);

    writing.close();

    SAME(tal::wait(loop, reading.read(10)).size(), std::size_t{0});
    OUGHT(refused(loop, writing.write(tal::bytes("x"))) == tal::Kind::broken);
}

TRIAL("Stream: a closed reader breaks the writer; wrong ends, nothing held and two readers refuse") {
    tal::Loop loop;
    auto [reading, writing] = tal::detail::piped();

    OUGHT(refused(loop, reading.write(tal::bytes("x"))) == tal::Kind::unsupported);
    OUGHT(refused(loop, writing.read(1)) == tal::Kind::unsupported);
    OUGHT(refused(loop, tal::Stream{}.read(1)) == tal::Kind::missing);

    tal::Scope scope{loop};
    std::atomic<int> ended{0};

    scope.run([](tal::Stream from, std::atomic<int>& into) -> tal::Task<void> {
        if ((co_await from.read(1)).empty()) ++into;
    }(reading, ended));

    QUIETED(loop);

    OUGHT(refused(loop, reading.read(1)) == tal::Kind::busy);

    reading.close();

    UNTIL(loop, ended.load() == 1);

    OUGHT(refused(loop, writing.write(tal::bytes("x"))) == tal::Kind::broken);
}

// A read cancelled while it waits (its owner gave up) leaves the stream to the next read, which is
// not refused, and the bytes written after it are not lost to it.
TRIAL("Stream: a read cancelled while it waits leaves the stream, and no bytes are lost") {
    tal::Loop loop;
    auto [reading, writing] = tal::detail::piped();

    {
        tal::Scope scope{loop};

        scope.run([](tal::Stream from) -> tal::Task<void> { (void)co_await from.read(10); }(reading));

        QUIETED(loop);

        scope.cancel();

        UNTIL(loop, !scope.busy());
    }

    tal::Scope scope{loop};
    std::string got;

    scope.run([](tal::Stream from, std::string& into) -> tal::Task<void> {
        into = tal::text::of(co_await from.read(10));
    }(reading, got));

    QUIETED(loop);

    tal::wait(loop, writing.write(tal::bytes("abc")));

    UNTIL(loop, got == "abc");
}

TRIAL("Stream: drained() gathers everything until the end, also from a writer that went away") {
    tal::Loop loop;
    tal::Stream reading;

    {
        auto [from, into] = tal::detail::piped();

        reading = from;
        tal::wait(loop, into.write(tal::bytes(std::string(100000, 'x'))));
        tal::wait(loop, into.write(tal::bytes("end")));
    }

    const tal::Bytes all = tal::wait(loop, tal::drained(reading));

    SAME(all.size(), std::size_t{100003});
    SAME(tal::text::of(std::span{all}.subspan(100000)), std::string{"end"});
}

TRIAL("Process: run() writes the input, gathers output and errors, and gives the exit code") {
    tal::Loop loop;
    const auto scripted = std::make_shared<tal::Scripted>(loop);

    scripted->add("shout", shouting);
    tal::defaults().set<tal::Processes>(scripted);

    const tal::Output got = tal::wait(loop, tal::Process::run(command("/usr/bin/shout", {"-v"}), tal::bytes("poirot")));

    OUGHT(got.exit == (Exit{Exit::Ended::normal, 3, 0}));
    SAME(tal::text::of(got.output), std::string{"POIROT"});
    SAME(tal::text::of(got.errors), std::string{"uwaga"});
    SAME(scripted->started().size(), std::size_t{1});
    OUGHT(scripted->started()[0].program == Path{"/usr/bin/shout"});
    SAME(scripted->started()[0].arguments, (std::vector<std::string>{"-v"}));

    Command merged = command("shout");

    merged.merged = true;

    const tal::Output together = tal::wait(loop, tal::Process::run(merged, tal::bytes("a")));

    SAME(tal::text::of(together.output), std::string{"Auwaga"});
    SAME(together.errors.size(), std::size_t{0});

    const tal::Output opened = tal::wait(loop, tal::Process::run(command("plik.pdf", {}, tal::Mode::opened), tal::bytes("x")));

    OUGHT(opened.exit.ended == Exit::Ended::lost);

    tal::defaults().clear<tal::Processes>();
}

TRIAL("Process: an unknown program refuses, a failing script is lost, and run() without an adapter refuses") {
    tal::Loop loop;
    tal::Scripted scripted{loop};

    scripted.add("failing", [](tal::Running&) -> tal::Task<int> {
        co_await tal::to(tal::loop());

        throw tal::Trouble{tal::Kind::broken, "zepsuty"};
    });

    OUGHT(refused(loop, scripted.start(command("none"))) == tal::Kind::missing);

    const tal::Process child = tal::wait(loop, scripted.start(command("failing")));

    OUGHT(tal::wait(loop, child.ended()).ended == Exit::Ended::lost);
    OUGHT(refused(loop, tal::Process::run(command("none"))) == tal::Kind::missing);
    OUGHT(refused(loop, tal::Process{}.ended()) == tal::Kind::missing);
}

TRIAL("Process: kill() and stop() end a waiting program, destroy its frames and end its streams") {
    tal::Loop loop;
    tal::Scripted scripted{loop};
    std::atomic<int> alive{0};

    scripted.add("wait", [&alive](tal::Running& with) { return waiting(with, alive); });

    const tal::Process killed = tal::wait(loop, scripted.start(command("wait")));
    const tal::Process stopped = tal::wait(loop, scripted.start(command("wait")));

    UNTIL(loop, alive.load() == 2);

    OUGHT(killed.id() != stopped.id());
    OUGHT(killed.id() > 0);

    killed.kill();
    stopped.stop();

    const auto [first, second] = tal::wait(loop, tal::all(killed.ended(), stopped.ended()));

    OUGHT(first == (Exit{Exit::Ended::killed, 0, 9}));
    OUGHT(second == (Exit{Exit::Ended::killed, 0, 15}));
    OUGHT(tal::wait(loop, killed.ended()) == first);
    SAME(tal::wait(loop, tal::drained(killed.output())).size(), std::size_t{0});

    UNTIL(loop, alive.load() == 0);
}

TRIAL("Process: hang_up() ends a scripted program as SIGHUP does, and ends its streams") {
    tal::Loop loop;
    tal::Scripted scripted{loop};
    std::atomic<int> alive{0};

    scripted.add("wait", [&alive](tal::Running& with) { return waiting(with, alive); });

    const tal::Process hung = tal::wait(loop, scripted.start(command("wait", {}, tal::Mode::terminal)));

    UNTIL(loop, alive.load() == 1);

    hung.hang_up();

    OUGHT(tal::wait(loop, hung.ended()) == (Exit{Exit::Ended::killed, 0, 1}));
    SAME(tal::wait(loop, tal::drained(hung.output())).size(), std::size_t{0});
    UNTIL(loop, alive.load() == 0);

    tal::Process{}.hang_up();
}

TRIAL("Process: a program in a terminal sees its size change; letting the process go does not end it") {
    tal::Loop loop;
    tal::Scripted scripted{loop};

    scripted.add("size", [](tal::Running& with) -> tal::Task<int> {
        for (;;) {
            if ((co_await with.input.read(1)).empty()) co_return 0;

            co_await with.output.write(tal::bytes(std::to_string(with.columns.load()) + "x" + std::to_string(with.rows.load()) + " "));
        }
    });

    Command terminal = command("size", {}, tal::Mode::terminal);

    terminal.columns = 120;
    terminal.rows = 40;

    tal::Process child = tal::wait(loop, scripted.start(terminal));
    const tal::Stream input = child.input();
    const tal::Stream output = child.output();

    tal::wait(loop, input.write(tal::bytes(".")));
    SAME(tal::text::of(tal::wait(loop, output.read(100))), std::string{"120x40 "});

    child.resize(100, 30);
    tal::wait(loop, input.write(tal::bytes(".")));
    SAME(tal::text::of(tal::wait(loop, output.read(100))), std::string{"100x30 "});

    child = tal::Process{};

    tal::wait(loop, input.write(tal::bytes(".")));
    SAME(tal::text::of(tal::wait(loop, output.read(100))), std::string{"100x30 "});

    input.close();
    SAME(tal::wait(loop, output.read(100)).size(), std::size_t{0});
}

// A scripted program is told what a real one would only feel, so that a trial of what governs
// programs may act on it.
TRIAL("Process: a scripted program sees that it is held, let go, and what it is allowed") {
    tal::Loop loop;
    tal::Scripted scripted{loop};

    scripted.add("telling", [](tal::Running& with) -> tal::Task<int> {
        for (;;) {
            if ((co_await with.input.read(1)).empty()) co_return 0;

            const bool behind = with.priority.load() == tal::Priority::background;

            co_await with.output.write(tal::bytes(std::string{with.held.load() ? "held " : "free "} + std::to_string(with.cores.load()) + " " +
                                                  std::to_string(with.skipped.load()) + " " + std::to_string(static_cast<int>(with.share.load() * 100)) + (with.frugal.load() ? " frugal" : " full") +
                                                  (behind ? " behind" : " beside")));
        }
    });

    const tal::Process child = tal::wait(loop, scripted.start(command("telling")));

    const auto told = [&loop, &child] {
        tal::wait(loop, child.input().write(tal::bytes(".")));

        return tal::text::of(tal::wait(loop, child.output().read(100)));
    };

    SAME(told(), std::string{"free 0 0 100 full beside"});

    child.hold();
    child.allow({4, 2, 0.5, true, tal::Priority::background});
    SAME(told(), std::string{"held 4 2 50 frugal behind"});

    child.release();
    child.allow({});
    SAME(told(), std::string{"free 0 0 100 full beside"});

    THREW(child.allow({0, 0, 0.0, false, tal::Priority::normal}));
    THREW(child.allow({0, 0, -1.0, false, tal::Priority::normal}));
    SAME(told(), std::string{"free 0 0 100 full beside"});
}

// Asked while it runs and after its end, a scripted program has used what its script says; one with
// the rights of an administrator is not ours to follow, nor is one let loose.
TRIAL("Process: a scripted program tells what it has used") {
    tal::Loop loop;
    tal::Scripted scripted{loop};

    scripted.add("/opt/using", [](tal::Running& with) -> tal::Task<int> {
        with.computed = 2s;
        with.peak = 1024;

        co_await with.output.write(tal::bytes("."));

        (void)co_await with.input.read(1);

        with.computed = 3s;

        co_return 0;
    });

    const tal::Process child = tal::wait(loop, scripted.start(command("/opt/using")));

    (void)tal::wait(loop, child.output().read(1));
    OUGHT(tal::wait(loop, child.consumed()) == (tal::Consumption{2s, 1024}));

    child.input().close();
    (void)tal::wait(loop, child.ended());
    OUGHT(tal::wait(loop, child.consumed()) == (tal::Consumption{3s, 1024}));

    for (const tal::Mode mode : {tal::Mode::detached, tal::Mode::lifted}) {
        const tal::Process other = tal::wait(loop, scripted.start(command("/opt/using", {}, mode)));

        OUGHT(refused(loop, other.consumed()) == tal::Kind::unsupported);
    }

    OUGHT(refused(loop, tal::Process{}.consumed()) == tal::Kind::missing);
}

TRIAL("Process: a detached program runs on its own and an opened one needs no script; both are lost") {
    tal::Loop loop;
    tal::Scripted scripted{loop};
    std::atomic<int> done{0};

    scripted.add("daemon", [&done](tal::Running& with) -> tal::Task<int> {
        co_await tal::to(tal::loop());
        co_await with.output.write(tal::bytes("nobody reads this"));

        ++done;

        co_return 0;
    });

    const tal::Process daemon = tal::wait(loop, scripted.start(command("daemon", {}, tal::Mode::detached)));

    OUGHT(tal::wait(loop, daemon.ended()).ended == Exit::Ended::lost);

    UNTIL(loop, done.load() != 0);


    SAME(done.load(), 1);

    const tal::Process opened = tal::wait(loop, scripted.start(command("https://example.org", {}, tal::Mode::opened)));

    SAME(opened.id(), std::int64_t{0});
    OUGHT(tal::wait(loop, opened.ended()).ended == Exit::Ended::lost);
    SAME(tal::wait(loop, tal::drained(opened.output())).size(), std::size_t{0});
    OUGHT(refused(loop, opened.input().write(tal::bytes("x"))) == tal::Kind::broken);
    SAME(scripted.started().size(), std::size_t{2});
}

TRIAL("Process: the scripted adapter going away ends every program it still runs") {
    tal::Loop loop;
    std::atomic<int> alive{0};
    tal::Process child;

    {
        tal::Scripted scripted{loop};

        scripted.add("wait", [&alive](tal::Running& with) { return waiting(with, alive); });
        child = tal::wait(loop, scripted.start(command("wait")));

        UNTIL(loop, alive.load() == 1);
    }

    UNTIL(loop, alive.load() == 0);

    OUGHT(tal::wait(loop, child.ended()) == (Exit{Exit::Ended::killed, 0, 9}));
    SAME(tal::wait(loop, tal::drained(child.output())).size(), std::size_t{0});
}

namespace {

// The trial program itself pretending to be another one (`--pretending`), so that the trials of
// the system's processes need no shell, no echo and no cmd on the machine.
[[nodiscard]] Command pretended(std::vector<std::string> what, tal::Mode mode = tal::Mode::piped) {
    what.insert(what.begin(), "--pretending");

    Command made = command({}, std::move(what), mode);

    made.program = tal::testing::mine();

    return made;
}

// A program run to its end by the system's adapter, the built-in default of the port.
[[nodiscard]] tal::Output ran(tal::Loop& loop, Command what, tal::Bytes input = {}) {
    return tal::wait(loop, tal::Process::run(std::move(what), std::move(input)));
}

// A program started by the system's adapter.
[[nodiscard]] tal::Process started(tal::Loop& loop, Command what) { return tal::wait(loop, tal::Process::start(std::move(what))); }

}

TRIAL("System: run() gives what a program writes on its output and errors, and its exit code") {
    tal::Loop loop;

    OUGHT(tal::Port<tal::Processes>{}->name() == "system");

    const tal::Output said = ran(loop, pretended({"said", "Poirot"}));

    OUGHT(said.exit == (Exit{Exit::Ended::normal, 0, 0}));
    SAME(tal::text::of(said.output), std::string{"Poirot"});
    SAME(said.errors.size(), std::size_t{0});
    SAME(tal::text::of(ran(loop, pretended({"moaned", "zawiodło"})).errors), std::string{"zawiodło"});
    SAME(ran(loop, pretended({"code", "7"})).exit.code, 7);

    Command both = pretended({"both"});

    both.merged = true;

    const tal::Output merged = ran(loop, both);

    OUGHT(tal::text::of(merged.output).find("output") != std::string::npos);
    OUGHT(tal::text::of(merged.output).find("error") != std::string::npos);
    SAME(merged.errors.size(), std::size_t{0});
}

// The input goes whole and the outputs come whole, read both at once: a program that writes more
// than a pipe holds to both would otherwise stop and never end.
TRIAL("System: run() feeds the input and reads both outputs at once, byte for byte") {
    tal::Loop loop;
    const std::string given = std::string{"zażółć\0\xFF", sizeof("zażółć\0\xFF") - 1} + std::string(200000, 'x');

    SAME(tal::text::of(ran(loop, pretended({"echo"}), tal::bytes(given)).output), given);

    const tal::Output much = ran(loop, pretended({"much"}));

    SAME(much.output.size(), std::size_t{300000});
    SAME(much.errors.size(), std::size_t{300000});
}

// Arguments reach the program as they were given, also with spaces, quotes and nothing at all,
// which Windows has to put together into one line and the program to take apart again.
TRIAL("System: arguments, the folder and the environment reach the program as given") {
    tal::Loop loop;
    const std::vector<std::string> odd{"a b", "c\"d", "", "e\\", "zażółć"};
    std::vector<std::string> asked{"args"};

    asked.insert(asked.end(), odd.begin(), odd.end());

    std::string wanted;

    for (const std::string& one : odd) wanted += one + "\n";

    SAME(tal::text::of(ran(loop, pretended(asked)).output), wanted);

    const std::filesystem::path folder = std::filesystem::canonical(std::filesystem::temp_directory_path());
    Command where = pretended({"where"});

    where.folder = Path{folder.generic_string()};

    OUGHT((Path{tal::text::of(ran(loop, where).output)}.same)(where.folder));

    Command around = pretended({"around", "TAL_TRIAL_SAID"});

    around.environment.push_back({"TAL_TRIAL_SAID", "inspektor"});

    SAME(tal::text::of(ran(loop, around).output), std::string{"inspektor"});

    Command gone = pretended({"around", "PATH"});

    gone.environment.push_back({"PATH", std::nullopt});

    SAME(tal::text::of(ran(loop, gone).output), std::string{"<none>"});
}

TRIAL("System: a program that is not there refuses, a missing folder too") {
    tal::Loop loop;

    OUGHT(refused(loop, tal::Process::start(command("/nie/ma/takiego/programu"))) == tal::Kind::missing);

    Command nowhere = pretended({"where"});

    nowhere.folder = Path{"/nie/ma/takiego/folderu"};

    OUGHT(refused(loop, tal::Process::start(nowhere)).has_value());
}

// Ending a program: killing it at once, or asking it to end, with its group (its job on Windows).
TRIAL("System: kill() and stop() end a program that sleeps, and ended() tells how, to every waiter") {
    tal::Loop loop;
    const tal::Process killed = started(loop, pretended({"sleeping", "20000"}));
    const tal::Process stopped = started(loop, pretended({"sleeping", "20000"}));

    OUGHT(killed.id() > 0);
    OUGHT(killed.id() != stopped.id());

    killed.kill();
    stopped.stop();

    const auto [first, second] = tal::wait(loop, tal::all(killed.ended(), stopped.ended()));

#ifdef _WIN32
    OUGHT(first.ended != Exit::Ended::lost);
    OUGHT(second.ended != Exit::Ended::lost);
#else
    OUGHT(first == (Exit{Exit::Ended::killed, 0, 9}));
    OUGHT(second == (Exit{Exit::Ended::killed, 0, 15}));
#endif

    OUGHT(tal::wait(loop, killed.ended()) == first);
    SAME(tal::wait(loop, tal::drained(killed.output())).size(), std::size_t{0});
}

// A program that will not end when asked is killed `patience` later, and two tasks that wait for
// its end both learn it.
TRIAL("System: stop() kills a program that ignores it three seconds later") {
    tal::Loop loop;
    const tal::Process stubborn = started(loop, pretended({"stubborn", "20000"}));

    // Its "ready" says it ignores the request already.
    SAME(tal::text::of(tal::wait(loop, tal::within(5000ms, stubborn.output().read(6)))), std::string{"ready\n"});

    const auto since = std::chrono::steady_clock::now();

    stubborn.stop();

    const auto [first, second] = tal::wait(loop, tal::all(stubborn.ended(), stubborn.ended()));
    const auto took = std::chrono::steady_clock::now() - since;

    OUGHT(first == second);
    OUGHT(took >= 2500ms);
    OUGHT(took < 10s);
#ifndef _WIN32
    OUGHT(first == (Exit{Exit::Ended::killed, 0, 9}));
#endif
}

// A read that waits for a program that says nothing is woken by the cancellation of its task at
// once, by the bell of the io thread, not when the program next speaks.
TRIAL("System: cancelling a task that waits for a silent program's output ends the wait at once") {
    tal::Loop loop;
    const tal::Process silent = started(loop, pretended({"sleeping", "20000"}));
    std::atomic<int> alive{0};

    {
        tal::Scope scope{loop};

        scope.run([](tal::Stream from, std::atomic<int>& counter) -> tal::Task<void> {
            const Sentinel here{counter};

            (void)co_await from.read(10);
        }(silent.output(), alive));

        QUIETED(loop);

        // Time for the read to reach the io pool and block in the system there.
        std::this_thread::sleep_for(300ms);

        SAME(alive.load(), 1);
    }

    const auto since = std::chrono::steady_clock::now();

    while (alive.load() > 0 && std::chrono::steady_clock::now() - since < std::chrono::seconds{5}) {
        if (!loop.turn()) std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }

    SAME(alive.load(), 0);
    OUGHT(std::chrono::steady_clock::now() - since < std::chrono::seconds{2});

    silent.kill();
    (void)tal::wait(loop, silent.ended());
}

// A program in a terminal of its own sees a terminal of the size given, and its new size. Its
// output is read as a terminal reads it, through our emulator, which also answers what it is asked:
// a pseudoconsole on Windows does not pass the program's bytes on but repaints its screen, and put
// a window title between the first two letters of "tty" (seen on Windows, 17.11).
TRIAL("System: a program in a terminal sees one, of the size given and then of the new one") {
    tal::Loop loop;
    Command typed = pretended({"tty"}, tal::Mode::terminal);

    typed.columns = 120;
    typed.rows = 40;

    const tal::Process child = started(loop, typed);
    tal::Emulator screen{tal::Size{120, 40}};

    const auto until = [&](std::string_view wanted) {
        while (!shown(screen, wanted)) {
            const tal::Bytes more = tal::wait(loop, tal::within(5000ms, child.output().read(4096)));

            if (more.empty()) return;

            const tal::Fed fed = screen.feed(more);

            if (!fed.replies.empty()) tal::wait(loop, child.input().write(fed.replies));
        }
    };

    until("tty 1 120x40");
    OUGHT(shown(screen, "tty 1 120x40"));

    child.resize(100, 30);
    screen.resize(tal::Size{100, 30});
    tal::wait(loop, child.input().write(tal::bytes("size\r\n")));
    until("size 100x30");
    OUGHT(shown(screen, "size 100x30"));

    tal::wait(loop, child.input().write(tal::bytes("quit\r\n")));
    OUGHT(tal::wait(loop, tal::within(5000ms, child.ended())).ended == Exit::Ended::normal);
}

// Hanging up a terminal ends its program, also one that ignores SIGTERM, and well before stop()
// would kill it; a program on pipes has no terminal, and hanging it up does nothing. Its output is
// read through the emulator, as above.
TRIAL("System: hang_up() ends a program in a terminal that ignores SIGTERM; one on pipes it leaves") {
    tal::Loop loop;
    const tal::Process child = started(loop, pretended({"stubborn", "20000"}, tal::Mode::terminal));
    tal::Emulator screen{tal::Size{80, 24}};

    while (!shown(screen, "ready")) {
        const tal::Bytes more = tal::wait(loop, tal::within(5000ms, child.output().read(4096)));

        if (more.empty()) break;

        const tal::Fed fed = screen.feed(more);

        if (!fed.replies.empty()) tal::wait(loop, child.input().write(fed.replies));
    }

    OUGHT(shown(screen, "ready"));

    const auto since = std::chrono::steady_clock::now();

    child.hang_up();

    const Exit ended = tal::wait(loop, tal::within(5000ms, child.ended()));

    OUGHT(std::chrono::steady_clock::now() - since < 2500ms);
#ifdef _WIN32
    OUGHT(ended.ended != Exit::Ended::lost);
#else
    OUGHT(ended == (Exit{Exit::Ended::killed, 0, 1}));
#endif

    const tal::Process piped = started(loop, pretended({"stubborn", "20000"}));

    SAME(tal::text::of(tal::wait(loop, tal::within(5000ms, piped.output().read(6)))), std::string{"ready\n"});

    piped.hang_up();

    std::this_thread::sleep_for(300ms);

    piped.kill();

#ifndef _WIN32
    OUGHT(tal::wait(loop, piped.ended()) == (Exit{Exit::Ended::killed, 0, 9}));
#else
    (void)tal::wait(loop, piped.ended());
#endif
}

// A program of tal whose terminal is hung up ends by itself: its document hears that the terminal
// closed, `run` returns, and what the program does after `run` (a file written) is done; the end
// it gives then is the hang-up's, as without tal. One that does not end after that is ended once
// the grace of the console is over, five seconds; on Windows the system itself gives no longer.
// Told to end once more meanwhile (SIGTERM), it ends at once, as told the second time. Told to
// end alone, its terminal still there, it hears so (`told`) and ends as told, though the signal
// reached another thread than the one that listens.
TRIAL("System: a program of tal hung up does what comes after run, and ends as hung up") {
#ifdef _WIN32
    const std::vector<int> ways{0, 1};
#else
    const std::vector<int> ways{0, 1, 2, 3};
#endif

    for (const int way : ways) {
        const bool stuck = way == 1 || way == 2;
        tal::Loop loop;
        const std::filesystem::path folder = std::filesystem::canonical(std::filesystem::temp_directory_path());
        const std::filesystem::path told = folder / ("talcite-ending-" + std::to_string(way) + "-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
#ifdef _WIN32
        std::vector<std::string> asked{"ending", tal::text::narrow(told.native())};
#else
        std::vector<std::string> asked{"ending", told.string()};
#endif

        if (stuck) asked.emplace_back("stuck");

        if (way == 3) asked.emplace_back("aside");

        const tal::Process child = started(loop, pretended(asked, tal::Mode::terminal));
        tal::Emulator screen{tal::Size{80, 24}};

        while (!shown(screen, "ready")) {
            const tal::Bytes more = tal::wait(loop, tal::within(5000ms, child.output().read(4096)));

            if (more.empty()) break;

            const tal::Fed fed = screen.feed(more);

            if (!fed.replies.empty()) tal::wait(loop, child.input().write(fed.replies));
        }

        OUGHT(shown(screen, "ready"));

        const auto since = std::chrono::steady_clock::now();

        if (way == 3) child.stop();
        else child.hang_up();

#ifndef _WIN32
        if (way == 2) {
            std::this_thread::sleep_for(500ms);
            child.stop();
        }
#endif

        const Exit ended = tal::wait(loop, tal::within(10000ms, child.ended()));
        const auto took = std::chrono::steady_clock::now() - since;
        std::string written;

        {
            std::ifstream from{told};

            std::getline(from, written);
        }

        std::error_code ignored;

        (void)std::filesystem::remove(told, ignored);

#ifdef _WIN32
        SAME(written, "closed " + std::to_string(static_cast<int>(0xC000013Au)));
        OUGHT(ended.ended != Exit::Ended::lost);
        (void)took;
#else
        SAME(written, way == 3 ? "told " + std::to_string(128 + SIGTERM) : "closed " + std::to_string(128 + SIGHUP));
        OUGHT(ended == (Exit{Exit::Ended::killed, 0, way >= 2 ? SIGTERM : SIGHUP}));

        if (way == 1) OUGHT(took >= 4500ms && took < 8000ms);
        else OUGHT(took < 2500ms);
#endif
    }
}

// A program let loose is nobody's child: lost to us at once, with a number of its own.
TRIAL("System: a program let loose has a number and is lost at once") {
    tal::Loop loop;
    const tal::Process loose = started(loop, pretended({"sleeping", "100"}, tal::Mode::detached));

    OUGHT(loose.id() > 0);
    OUGHT(tal::wait(loop, loose.ended()).ended == Exit::Ended::lost);
    SAME(tal::wait(loop, tal::drained(loose.output())).size(), std::size_t{0});
}

namespace {

// What a program writes until it says nothing for `quiet`, or for three seconds when it never is.
[[nodiscard]] std::string heard_until_quiet(tal::Loop& loop, const tal::Process& child, std::chrono::milliseconds quiet) {
    const auto until = std::chrono::steady_clock::now() + 3s;

    std::string made;

    try {
        while (std::chrono::steady_clock::now() < until) {
            const tal::Bytes more = tal::wait(loop, tal::within(quiet, child.output().read(4096)));

            if (more.empty()) return made;

            made += tal::text::of(more);
        }
    } catch (const tal::Overdue&) {
        return made;
    }

    return made;
}

// Whether a program is heard to write both "a" and "b" within five seconds.
[[nodiscard]] bool both_heard(tal::Loop& loop, const tal::Process& child) {
    const auto until = std::chrono::steady_clock::now() + 5s;

    std::string made;

    while (std::chrono::steady_clock::now() < until) {
        made += tal::text::of(tal::wait(loop, tal::within(5000ms, child.output().read(4096))));

        if (made.find('a') != std::string::npos && made.find('b') != std::string::npos) return true;
    }

    return false;
}

}

// Holding stops the program and what it started, also in a session of its own, and nothing is lost
// of either: both go on when let go. Held twice, a program is let go by one release.
TRIAL("System: hold() stops a program with all it started, and release() lets both go on") {
    tal::Loop loop;
    const tal::Process child = started(loop, pretended({"ticking-both"}));

    OUGHT(both_heard(loop, child));

    for (int time = 0; time < 3; ++time) {
        child.hold();
        child.hold();

        // What was in the pipe comes first, and then nothing.
        (void)heard_until_quiet(loop, child, 300ms);
        SAME(heard_until_quiet(loop, child, 500ms), std::string{});

        child.release();
        OUGHT(both_heard(loop, child));
    }

    child.release();
    OUGHT(both_heard(loop, child));

    child.kill();
    (void)tal::wait(loop, child.ended());
}

// A held program hears a request to end, since it is let go for it, and is killed as it stands.
TRIAL("System: stop() and kill() end a held program") {
    tal::Loop loop;
    const tal::Process stopped = started(loop, pretended({"ticking", "x"}));
    const tal::Process killed = started(loop, pretended({"ticking", "x"}));

    (void)tal::wait(loop, stopped.output().read(1));
    (void)tal::wait(loop, killed.output().read(1));

    stopped.hold();
    killed.hold();

    const auto since = std::chrono::steady_clock::now();

    stopped.stop();
    killed.kill();

    const auto [first, second] = tal::wait(loop, tal::within(10000ms, tal::all(stopped.ended(), killed.ended())));

    OUGHT(std::chrono::steady_clock::now() - since < 2500ms);

#ifdef _WIN32
    OUGHT(first.ended != Exit::Ended::lost);
    OUGHT(second.ended != Exit::Ended::lost);
#else
    OUGHT(first == (Exit{Exit::Ended::killed, 0, SIGTERM}));
    OUGHT(second == (Exit{Exit::Ended::killed, 0, SIGKILL}));
#endif

    // Nothing is left to hold, to let go or to limit.
    stopped.hold();
    stopped.release();
    stopped.allow({1, 0, 1.0, false, tal::Priority::background});
}

#if defined(_WIN32) || defined(__linux__)

// The processors a program may use follow the allowance while it runs, and none is asked for more
// than there are. A priority once given up may stay given up on POSIX.
TRIAL("System: allow() holds a running program to some processors, and back to all of them") {
    tal::Loop loop;
    const tal::Process child = started(loop, pretended({"allowed"}));

    const auto told = [&loop, &child] {
        tal::wait(loop, child.input().write(tal::bytes("\n")));

        std::string made;

        while (made.empty() || made.back() != '\n') made += tal::text::of(tal::wait(loop, tal::within(5000ms, child.output().read(100))));

        while (!made.empty() && (made.back() == '\n' || made.back() == '\r')) made.pop_back();

        return made;
    };

    const std::string whole = told();

    OUGHT(whole.ends_with(" beside"));

    child.allow({});
    SAME(told(), whole);

    child.allow({1, 0, 1.0, false, tal::Priority::normal});
    SAME(told(), std::string{"1 beside"});

    child.allow({100000, 0, 1.0, false, tal::Priority::normal});
    SAME(told(), whole);

    child.allow({1, 0, 1.0, false, tal::Priority::background});
    SAME(told(), std::string{"1 behind"});

    // The processors come back even when the priority may not.
    try {
        child.allow({});
    } catch (const tal::Trouble& why) {
        OUGHT(why.kind() == tal::Kind::denied);
    }

    OUGHT(told().starts_with(whole.substr(0, whole.find(' ') + 1)));

    child.input().close();
    SAME(tal::wait(loop, child.ended()).code, 0);
}

#endif

// Four cores of two logical processors each: one of every core before a second of any, some
// skipped, on from the start again at the end, and all of them when as many or more are asked for.
TRIAL("Restraint: programs that skip each other's processors get others, and always as many as they ask for") {
    const std::vector<std::vector<int>> cores{{0, 4}, {1, 5}, {2, 6}, {3, 7}};
    const auto given = [&cores](unsigned many, unsigned skipped) { return tal::platform::spread_over(cores, many, skipped); };

    SAME(given(2, 0), (std::vector<int>{0, 1}));
    SAME(given(2, 2), (std::vector<int>{2, 3}));
    SAME(given(3, 3), (std::vector<int>{3, 4, 5}));
    SAME(given(3, 6), (std::vector<int>{6, 7, 0}));
    SAME(given(2, 17), (std::vector<int>{1, 2}));
    SAME(given(0, 3), (std::vector<int>{0, 1, 2, 3, 4, 5, 6, 7}));
    SAME(given(9, 3), (std::vector<int>{0, 1, 2, 3, 4, 5, 6, 7}));
    OUGHT(tal::platform::spread_over({}, 2, 1).empty());
}

// The time of a family falls when a process goes that nobody waited for: what it used stays
// counted, and what the others use after that is added to it.
TRIAL("Restraint: what a program used never goes back") {
    tal::platform::Meter meter;
    const auto after = [&meter](std::chrono::milliseconds computed, std::uint64_t memory) {
        meter.add({computed, memory});

        return meter.whole();
    };

    OUGHT(after(100ms, 50) == (tal::Consumption{100ms, 50}));
    OUGHT(after(150ms, 90) == (tal::Consumption{150ms, 90}));
    OUGHT(after(40ms, 20) == (tal::Consumption{150ms, 90}));
    OUGHT(after(60ms, 20) == (tal::Consumption{170ms, 90}));
    OUGHT(after(60ms, 95) == (tal::Consumption{170ms, 95}));
}

#if defined(_WIN32) || defined(__linux__)

// What a program computes is told while it runs, also what a child it waited for computed, and
// after the end no less.
TRIAL("System: a program tells what it has used, with its children, while it runs and after its end") {
    for (const bool by_child : {false, true}) {
        tal::Loop loop;
        const tal::Process child = started(loop, by_child ? pretended({"computing", "200", "child"}) : pretended({"computing", "200"}));
        tal::Consumption last;

        for (int round = 1; round <= 3; ++round) {
            (void)tal::wait(loop, tal::within(30000ms, child.output().read(1)));

            const tal::Consumption now = tal::wait(loop, child.consumed());

            // The system counts in ticks, a hundredth of a second or more.
            OUGHT(now.computed >= round * 150ms);
            OUGHT(now.computed >= last.computed);
            OUGHT(now.peak >= last.peak);
            OUGHT(now.peak >= 32U * 1024 * 1024);

            last = now;

            if (round < 3) tal::wait(loop, child.input().write(tal::bytes("\n")));
        }

        child.input().close();
        (void)tal::wait(loop, child.ended());

        const tal::Consumption whole = tal::wait(loop, child.consumed());

        OUGHT(whole.computed >= last.computed);
        OUGHT(whole.computed < 60s);
        OUGHT(whole.peak >= last.peak);
        OUGHT(tal::wait(loop, child.consumed()) == whole);
    }

    tal::Loop loop;
    const tal::Process loose = started(loop, pretended({"sleeping", "1"}, tal::Mode::detached));

    OUGHT(refused(loop, loose.consumed()) == tal::Kind::unsupported);
}

#endif

#ifdef _WIN32

// A program let loose has a console, so what it starts shares it and Ctrl+Break reaches them all,
// but nobody sees its window.
TRIAL("System: a program let loose has a console without a window") {
    tal::Loop loop;
    const std::filesystem::path told = std::filesystem::temp_directory_path() / ("talcite-consoled-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::string said;

    (void)started(loop, pretended({"consoled", tal::text::narrow(told.native())}, tal::Mode::detached));

    for (int tries = 0; tries < 200 && said.empty(); ++tries) {
        std::this_thread::sleep_for(50ms);

        std::ifstream from{told};

        said.assign(std::istreambuf_iterator<char>{from}, {});
    }

    std::error_code ignored;

    std::filesystem::remove(told, ignored);
    SAME(said, std::string{"console unseen"});
}

#endif

#ifdef __linux__

// Two programs that skip each other's processors run on different ones.
TRIAL("System: allow() leaves the processors skipped to others") {
    tal::Loop loop;
    const auto on = [](const tal::Process& child) {
        std::ifstream from{"/proc/" + std::to_string(child.id()) + "/status"};
        std::string line;

        while (std::getline(from, line))
            if (line.starts_with("Cpus_allowed_list:")) return line.substr(18);

        return std::string{};
    };

    const tal::Process one = started(loop, pretended({"allowed"}));
    const tal::Process two = started(loop, pretended({"allowed"}));
    const std::string whole = on(one);

    one.allow({1, 0, 1.0, false, tal::Priority::normal});
    two.allow({1, 1, 1.0, false, tal::Priority::normal});

    if (std::thread::hardware_concurrency() > 1) OUGHT(on(one) != on(two));

    const std::string first = on(one);

    one.allow({1, 1, 1.0, false, tal::Priority::normal});
    SAME(on(one), on(two));
    one.allow({1, 0, 1.0, false, tal::Priority::normal});
    SAME(on(one), first);
    one.allow({});
    SAME(on(one), whole);
}

#endif

#ifdef __linux__

// What cannot be held to is said, and the rest is in force all the same.
TRIAL("System: a share of time without a control group is unsupported, and the processors are limited still") {
    tal::Loop loop;
    const tal::Process child = started(loop, pretended({"allowed"}));

    std::optional<tal::Kind> why;

    try {
        child.allow({1, 0, 0.5, false, tal::Priority::normal});
    } catch (const tal::Trouble& one) {
        why = one.kind();
    }

    OUGHT(why == tal::Kind::unsupported);

    tal::wait(loop, child.input().write(tal::bytes("\n")));
    SAME(tal::text::of(tal::wait(loop, tal::within(5000ms, child.output().read(100)))), std::string{"1 beside\n"});

    child.input().close();
    SAME(tal::wait(loop, child.ended()).code, 0);
}

#endif

#ifdef __linux__

namespace {

// The upper clamp of utilization of a thread, out of 1024, as the scheduler holds it; nothing on a
// system without clamps.
[[nodiscard]] std::optional<std::uint32_t> clamp_of(std::int64_t which) {
    std::uint32_t told[14] = {};

    if (::syscall(SYS_sched_getattr, static_cast<pid_t>(which), told, sizeof told, 0) != 0 || told[0] < sizeof told) return std::nullopt;

    return told[13];
}

}

// A frugal program asks the scheduler for a lower clock, and stops asking when it need not be; a
// system without clamps says it cannot.
TRIAL("System: a frugal program is clamped to a lower clock, and no longer once it is let") {
    tal::Loop loop;
    const tal::Process child = started(loop, pretended({"sleeping", "20000"}));
    const std::optional<std::uint32_t> before = clamp_of(child.id());

    bool held = true;

    try {
        child.allow({0, 0, 1.0, true, tal::Priority::normal});
    } catch (const tal::Trouble& why) {
        OUGHT(why.kind() == tal::Kind::unsupported);

        held = false;
    }

    if (held) {
        OUGHT(before == 1024U);
        OUGHT(clamp_of(child.id()) < 1024U);

        child.allow({});
        OUGHT(clamp_of(child.id()) == 1024U);
    }

    child.kill();
    (void)tal::wait(loop, child.ended());
}

#endif

namespace {

// A file of the trial's own that a program ticks into, taken away at the end.
struct Ticked {
    std::filesystem::path made = std::filesystem::temp_directory_path() / ("tal-ticked-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));

    Ticked() = default;

    ~Ticked() {
        std::error_code ignored;

        std::filesystem::remove(made, ignored);
    }

    Ticked(const Ticked&) = delete;
    Ticked& operator=(const Ticked&) = delete;

    // Its path in UTF-8.
    [[nodiscard]] std::string named() const {
        const std::u8string spelled = made.u8string();

        return {spelled.begin(), spelled.end()};
    }

    // How much was ticked so far; 0 when nothing was yet.
    [[nodiscard]] std::uintmax_t size() const {
        std::error_code failed;
        const std::uintmax_t much = std::filesystem::file_size(made, failed);

        return failed ? 0 : much;
    }

    // Whether the program goes on ticking.
    [[nodiscard]] bool growing() const {
        const std::uintmax_t before = size();

        std::this_thread::sleep_for(500ms);

        return size() > before;
    }
};

}

#if defined(_WIN32) || defined(__linux__) || defined(__FreeBSD__)

// A program that breaks takes the one tied to it with it, let go before and held or not; one that
// is not tied goes on.
TRIAL("System: a tied program is killed with the one that started it, held or not") {
    tal::Loop loop;

    for (const char* how : {"tied", "held"}) {
        const Ticked into;
        const tal::Process breaking = started(loop, pretended({"tying", into.named(), how}));

        (void)tal::wait(loop, tal::within(10000ms, breaking.ended()));
        std::this_thread::sleep_for(300ms);
        OUGHT(into.size() > 0);
        OUGHT(!into.growing());
    }
}

#else

TRIAL("System: a tied program does not start where the system cannot tie it") {
    tal::Loop loop;
    Command what = pretended({"code", "0"});

    what.tied = true;
    OUGHT(refused(loop, tal::Process::start(what)) == tal::Kind::unsupported);
}

#endif

#ifdef __linux__

TRIAL("System: a program that is not tied outlives the one that started it") {
    tal::Loop loop;
    const Ticked into;
    const tal::Process breaking = started(loop, pretended({"tying", into.made.string(), "loose"}));

    (void)tal::wait(loop, tal::within(10000ms, breaking.ended()));
    OUGHT(into.growing());

    // Nobody's child now, it is found by the file it writes.
    for (const auto& one : std::filesystem::directory_iterator{"/proc"}) {
        const std::string number = one.path().filename().string();
        std::ifstream from{one.path() / "cmdline"};
        const std::string line{std::istreambuf_iterator<char>{from}, {}};

        if (line.find("ticking-into") != std::string::npos && line.find(into.made.string()) != std::string::npos) (void)::kill(std::atoi(number.c_str()), SIGKILL);
    }

    std::this_thread::sleep_for(100ms);
    OUGHT(!into.growing());
}

#endif

// What contradicts itself is refused before anything starts, by the system's adapter and the
// scripted one alike.
TRIAL("System: a program does not start with what cannot be had together") {
    tal::Loop loop;
    const auto kind = [&loop](tal::Mode mode, const std::function<void(Command&)>& change) {
        Command what = pretended({"code", "0"}, mode);

        change(what);

        tal::Scripted scripted;

        scripted.add(what.program.text(), [](tal::Running&) -> tal::Task<int> { co_return 0; });

        const std::optional<tal::Kind> made = refused(loop, tal::Process::start(what));

        OUGHT(made == refused(loop, scripted.start(what)));

        return made;
    };

    for (const tal::Mode mode : {tal::Mode::detached, tal::Mode::opened, tal::Mode::lifted}) OUGHT(kind(mode, [](Command& what) { what.tied = true; }) == tal::Kind::malformed);

    OUGHT(kind(tal::Mode::lifted, [](Command& what) { what.program = Path{"twmgr-elevated"}; }) == tal::Kind::malformed);
    OUGHT(kind(tal::Mode::lifted, [](Command& what) { what.environment = {{"NAZWA", "x"}}; }) == tal::Kind::malformed);
    OUGHT(kind(tal::Mode::lifted, [](Command& what) { what.folder = Path{"/"}; }) == tal::Kind::malformed);
    OUGHT(kind(tal::Mode::lifted, [](Command& what) { what.memory = 1; }) == tal::Kind::malformed);
    OUGHT(kind(tal::Mode::lifted, [](Command& what) { what.merged = true; }) == tal::Kind::malformed);
}

TRIAL("Process: a scripted program with the rights of an administrator is refused, ends, and is not ours") {
    tal::Loop loop;
    tal::Scripted scripted{loop};

    scripted.add("/opt/pomocnik", [](tal::Running& with) -> tal::Task<int> {
        if (with.command.arguments.at(0) == "nie") throw tal::Trouble{tal::Kind::refused, "The person refused."};

        co_return 7;
    });

    const tal::Process agreed = tal::wait(loop, scripted.start(command("/opt/pomocnik", {"tak"}, tal::Mode::lifted)));

    OUGHT(agreed.id() > 0);
    THREW(agreed.hold());
    THREW(agreed.kill());
    THREW(agreed.stop());
    THREW(agreed.allow({1, 0, 1.0, false, tal::Priority::normal}));
    SAME(tal::wait(loop, agreed.ended()).code, 7);
    SAME(tal::wait(loop, tal::drained(agreed.output())).size(), std::size_t{0});

    const tal::Process denied = tal::wait(loop, scripted.start(command("/opt/pomocnik", {"nie"}, tal::Mode::lifted)));

    OUGHT(refused(loop, denied.ended()) == tal::Kind::refused);
}

#ifndef _WIN32

// pkexec stood in for by a script: what it is asked, how the program it became ends, and each way
// it refuses, told apart from the codes of the program itself.
TRIAL("System: a program with the rights of an administrator goes through pkexec") {
    tal::Loop loop;
    const Ticked into;
    const auto by = [&into](std::string_view script) {
        {
            std::ofstream made{into.made};

            made << "#!/bin/sh\n" << script << "\n";
        }

        std::filesystem::permissions(into.made, std::filesystem::perms::owner_all);

        return Path::restored(into.made.string());
    };
    const auto lifted = [&loop](const Path& through, std::vector<std::string> what) { return tal::wait(loop, tal::platform::lifted(pretended(std::move(what), tal::Mode::lifted), through)); };

    const tal::Process agreed = lifted(by("exec \"$@\""), {"code", "9"});

    OUGHT(agreed.id() > 0);
    OUGHT(tal::wait(loop, agreed.ended()) == (Exit{Exit::Ended::normal, 9, 0}));
    SAME(tal::wait(loop, tal::drained(agreed.output())).size(), std::size_t{0});

    // More than a pipe holds, read by nobody of ours, does not stop it; its own 127 is its own.
    SAME(tal::wait(loop, tal::within(20000ms, lifted(by("exec \"$@\""), {"much"}).ended())).code, 0);
    SAME(tal::wait(loop, lifted(by("exec \"$@\""), {"code", "127"}).ended()).code, 127);

    for (const std::string_view why : {"Request dismissed", "Not authorized"})
        OUGHT(refused(loop, lifted(by("echo 'Error executing command as another user: " + std::string{why} + "' >&2; exit 126"), {"code", "0"}).ended()) == tal::Kind::refused);

    OUGHT(refused(loop, lifted(by("echo 'Error executing command as another user: No authentication agent found.' >&2; exit 127"), {"code", "0"}).ended()) == tal::Kind::unsupported);
    OUGHT(refused(loop, lifted(by("echo 'pkexec must be setuid root' >&2; exit 127"), {"code", "0"}).ended()) == tal::Kind::unsupported);
    OUGHT(refused(loop, tal::platform::lifted(pretended({"code", "0"}, tal::Mode::lifted), {})) == tal::Kind::unsupported);

    const tal::Process running = lifted(by("exec \"$@\""), {"sleeping", "700"});

    THREW(running.stop());
    THREW(running.kill());
    THREW(running.hold());
    THREW(running.allow({1, 0, 1.0, false, tal::Priority::normal}));
    running.release();
    SAME(tal::wait(loop, running.ended()).code, 0);
}

#endif

TRIAL("System: a program let loose is not ours to hold or to limit") {
    tal::Loop loop;
    const tal::Process loose = started(loop, pretended({"sleeping", "100"}, tal::Mode::detached));

    THREW(loose.hold());
    THREW(loose.allow({1, 0, 1.0, false, tal::Priority::normal}));
    loose.release();
}
