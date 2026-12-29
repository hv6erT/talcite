#include "tal/process.hpp"

#include "platform/core.hpp"
#include "platform/starting.hpp"

#include "tal/trouble.hpp"

// Processes of tal::core: the handle a program works with, the free way to run one to its end,
// and the scripted adapter, whose programs are coroutines a trial writes. A scripted program runs
// on the adapter's executor with pipes in memory for its streams; stopping or killing it cancels
// its coroutine, and its streams end either way.

namespace tal {

namespace platform {

// Refuses what cannot be had together, before anything starts: a program tied to us is our child,
// so it is not let loose, opened or lifted; one with the rights of an administrator is named by its
// whole path, so that nobody puts another in its place, and gets nothing but its arguments, since
// neither UAC nor polkit passes the rest on.
void refuse_contradictory(const ::tal::Command& what) {
    if (what.tied && what.mode != ::tal::Mode::piped && what.mode != ::tal::Mode::terminal) throw Trouble{::tal::Kind::malformed, "Only a program on pipes or in a terminal can be tied to this one.", what.program.text()};

    if (what.mode != ::tal::Mode::lifted) return;

    if (!what.program.absolute()) throw Trouble{::tal::Kind::malformed, "A program with the rights of an administrator is named by its whole path.", what.program.text()};

    if (!what.environment.empty() || !what.folder.empty() || what.memory != 0 || what.merged)
        throw Trouble{::tal::Kind::malformed, "A program with the rights of an administrator takes only arguments.", what.program.text()};
}

}

// A process over what the adapter gave, with its three streams.
Process::Process(std::shared_ptr<Spawned> held, Stream input, Stream output, Stream errors)
    : held_(std::move(held)), input_(std::move(input)), output_(std::move(output)), errors_(std::move(errors)) {}

namespace {

// Writes the input to a program and ends it; a program that stops reading early does not make the
// run fail, it has what it needs.
[[nodiscard]] Task<int> fed(Stream input, Bytes given) {
    try {
        if (!given.empty()) co_await input.write(std::move(given));
    } catch (const Trouble& why) {
        if (why.kind() != Kind::broken) throw;
    }

    input.close();

    co_return 0;
}

}

// Runs a program to its end through the default adapter: writes `input` to it while it gathers what
// the program writes on both outputs, all at once, since a program that fills a pipe nobody reads
// stops, and then how it ended.
Task<Output> Process::run(Command what, Bytes input) {
    const Process child = co_await start(std::move(what));

    auto [done, output, errors] = co_await all(fed(child.input(), std::move(input)), drained(child.output()), drained(child.errors()));
    const Exit exit = co_await child.ended();

    (void)done;

    co_return Output{exit, std::move(output), std::move(errors)};
}

// Starts a program through the default adapter. A `tied` one is killed by the system the moment we
// end, however we do, held or not: on Windows with all it started, on Linux and FreeBSD alone;
// where the system cannot promise it, the program does not start (`Kind::unsupported`). Letting the
// process go never ends it. A program `Mode::lifted` runs with the rights of an administrator once
// the person agrees, with no streams of ours; a refusal is `Kind::refused`, thrown here on Windows
// and by `ended()` elsewhere, since polkit answers only by the end of its own program.
Task<Process> Process::start(Command what) {
    const Port<Processes> processes;

    co_return co_await processes->start(std::move(what));
}

// The system's number of the process; 0 when there is none.
std::int64_t Process::id() const { return held_ ? held_->id() : 0; }

// How the process ended, once it has; any number of tasks may wait for it.
Task<Exit> Process::ended() const {
    return [](std::shared_ptr<Spawned> held) -> Task<Exit> {
        if (held == nullptr) throw Trouble{Kind::missing, "No process is held."};

        co_return co_await held->ended();
    }(held_);
}

// Asks the process to end, and ends it by force if it does not soon.
void Process::stop() const {
    if (held_) held_->stop();
}

// Ends the process by force.
void Process::kill() const {
    if (held_) held_->kill();
}

// Hangs up the terminal of a process in one, as closing a terminal window does; a process on pipes
// has none.
void Process::hang_up() const {
    if (held_) held_->hang_up();
}

// Tells a process in a terminal its new size.
void Process::resize(int columns, int rows) const {
    if (held_) held_->resize(columns, rows);
}

// Stops the process where it stands, with all it started, until `release()`; what it has open stays
// open. Stopping, killing and hanging up work on a held process as on any other.
void Process::hold() const {
    if (held_) held_->hold();
}

// Lets a held process go on.
void Process::release() const {
    if (held_) held_->release();
}

// Holds the process, with all it started, to a part of the machine from now on: at most `cores`
// logical processors, on cores apart while there are enough (0 for all of them), the first
// `skipped` of them left to others (counted on from the first again where there are too few, so
// that the process always gets as many as it is allowed), at most `share` of the time of those, a
// lower clock when `frugal`, and `background` behind everything else that runs. Each call says the
// whole allowance. What the system cannot hold it to is thrown as `Kind::unsupported` or
// `Kind::denied`, once everything it can is in force.
void Process::allow(const Allowance& allowance) const {
    if (!(allowance.share > 0.0)) throw Trouble{Kind::malformed, "A share of the processors has to be above zero."};

    if (held_) held_->allow(allowance);
}

// What the process has used so far with all it started: the time of processors and the most memory
// at once. It is told while the process runs and after its end, and never goes back. Windows counts
// both for the whole family. Linux adds up the family there is and the children waited for: the
// time of one that left the family and ended between two questions is lost, and the memory is the
// most seen when asked, after the end at least that of the largest process. Elsewhere it is known
// after the end alone. A program that is not ours to follow is `Kind::unsupported`.
Task<Consumption> Process::consumed() const {
    return [](std::shared_ptr<Spawned> held) -> Task<Consumption> {
        if (held == nullptr) throw Trouble{Kind::missing, "No process is held."};

        co_return co_await held->consumed();
    }(held_);
}

namespace {

// The signals a scripted program is said to end by.
constexpr int hanging_signal = 1;
constexpr int stopping_signal = 15;
constexpr int killing_signal = 9;

}

// The scripts, the programs started and the work of those still running.
struct Scripted::State {
    std::mutex guard;
    Executor* where = nullptr;
    std::map<std::string, std::shared_ptr<Script>, std::less<>> scripts;
    std::vector<Command> started;
    std::vector<std::shared_ptr<Scope>> running;
    std::vector<std::weak_ptr<Spawned>> acting;
    std::int64_t numbered = 1000;
};

namespace {

// A scripted program while it runs, and how it ended once it has.
struct Acting : Spawned {
    std::int64_t number = 0;
    std::shared_ptr<Running> running;
    std::shared_ptr<Scope> scope;
    bool lifted = false;
    Pending<Exit> exit;
    Shared<Exit> exited;

    // A program with the given number, its streams, the scope its coroutine runs in and whether it
    // has the rights of an administrator.
    Acting(std::int64_t given, std::shared_ptr<Running> streams, std::shared_ptr<Scope> held, bool rights, Executor& where)
        : number(given), running(std::move(streams)), scope(std::move(held)), lifted(rights), exited(exit.task(), where) {}

    // The number of the program.
    [[nodiscard]] std::int64_t id() const override { return number; }

    // How it ended.
    Task<Exit> ended() override { return exited.get(); }

    // A scripted program stops at once.
    void stop() override {
        refuse_lifted();
        end_by_signal(stopping_signal);
    }

    // Ends the program by force.
    void kill() override {
        refuse_lifted();
        end_by_signal(killing_signal);
    }

    // A scripted program hung up ends at once, as by SIGHUP.
    void hang_up() override { end_by_signal(hanging_signal); }

    // The program sees the new size of its terminal.
    void resize(int columns, int rows) override {
        if (running == nullptr) return;

        running->columns = columns;
        running->rows = rows;
    }

    // The program sees it is held; its coroutine goes on, and minds that itself.
    void hold() override {
        refuse_lifted();

        if (running != nullptr) running->held = true;
    }

    // The program sees it is let go.
    void release() override {
        if (running != nullptr) running->held = false;
    }

    // The program sees its allowance.
    void allow(const Allowance& allowance) override {
        refuse_lifted();

        if (running == nullptr) return;

        running->cores = allowance.cores;
        running->skipped = allowance.skipped;
        running->share = allowance.share;
        running->frugal = allowance.frugal;
        running->priority = allowance.priority;
    }

    // What the script says the program has used.
    Task<Consumption> consumed() override {
        return [](std::shared_ptr<Running> from) -> Task<Consumption> {
            if (from == nullptr || from->command.mode == Mode::detached || from->command.mode == Mode::lifted) throw Trouble{Kind::unsupported, "What a program that is not ours to follow uses is not known."};

            co_return Consumption{from->computed.load(), from->peak.load()};
        }(running);
    }

    // Refuses what nobody without the rights of an administrator may do to a program with them.
    void refuse_lifted() const {
        if (lifted) throw Trouble{Kind::denied, "A program with the rights of an administrator is not ours to end, hold or limit."};
    }

    // Cancels the coroutine, ends its streams and settles the exit as killed by `signal`.
    void end_by_signal(int signal) {
        if (scope) scope->cancel();

        exit.settle(Exit{Exit::Ended::killed, 0, signal});

        if (running == nullptr) return;

        running->output.close();
        running->errors.close();
        running->input.close();
    }
};

// Runs a script to its end: its code, or lost when it fails; its streams end with it. The trouble a
// program `lifted` fails with is told to whoever waits for its end, as a refusal of the rights is.
Task<void> run_script(std::shared_ptr<Running> running, Task<int> script, Pending<Exit> exit, bool lifted) {
    Exit made;
    std::exception_ptr refusal;

    try {
        made.code = co_await std::move(script);
    } catch (const Cancelled&) {
        throw;
    } catch (const Trouble&) {
        made.ended = Exit::Ended::lost;

        if (lifted) refusal = std::current_exception();
    } catch (...) {
        made.ended = Exit::Ended::lost;
    }

    running->output.close();
    running->errors.close();
    running->input.close();

    if (refusal) exit.fail(refusal);
    else exit.settle(made);
}

// Where the streams of a detached or a lifted program go: what it writes is dropped, and it reads
// nothing.
struct Sink : Channel {
    // Nothing to read.
    Task<Bytes> read(std::size_t) override {
        return []() -> Task<Bytes> { co_return Bytes{}; }();
    }

    // The bytes are dropped.
    Task<void> write(Bytes) override {
        return []() -> Task<void> { co_return; }();
    }

    // Nothing to end.
    void close() override {}
};

// The reading end of a stream that has already ended.
Stream ended_stream() { return detail::piped().first; }

// The writing end of a stream nobody reads.
[[nodiscard]] Stream deaf_stream() {
    auto [reading, writing] = detail::piped();

    reading.close();

    return writing;
}

}

// A scripted adapter whose programs run on `where`.
Scripted::Scripted(Executor& where) : state_(std::make_shared<State>()) { state_->where = &where; }

// Ends every program still running: one whose process is still held ends as killed, with its
// streams ended.
Scripted::~Scripted() {
    std::vector<std::shared_ptr<Scope>> all;
    std::vector<std::weak_ptr<Spawned>> held;

    {
        const std::lock_guard<std::mutex> kept{state_->guard};

        all.swap(state_->running);
        held.swap(state_->acting);
    }

    for (const auto& weak : held)
        if (const auto one = std::static_pointer_cast<Acting>(weak.lock())) one->end_by_signal(killing_signal);

    for (const auto& one : all) one->cancel();
}

// Keeps a script for a program, named by its path or by its name alone.
void Scripted::add_script(std::string program, std::shared_ptr<Script> script) {
    const std::lock_guard<std::mutex> kept{state_->guard};

    state_->scripts[std::move(program)] = std::move(script);
}

// The commands started so far, oldest first.
std::vector<Command> Scripted::started() const {
    const std::lock_guard<std::mutex> kept{state_->guard};

    return state_->started;
}

// Starts the script of the program: piped and in a terminal with its streams, detached on its own
// with none, lifted with none and its end told, and opened without any script at all.
Task<Process> Scripted::start(Command what) {
    return [](std::shared_ptr<State> state, Command command) -> Task<Process> {
        platform::refuse_contradictory(command);

        std::shared_ptr<Script> script;
        std::int64_t number = 0;

        {
            const std::lock_guard<std::mutex> kept{state->guard};

            state->started.push_back(command);
            std::erase_if(state->running, [](const std::shared_ptr<Scope>& one) { return !one->busy(); });
            std::erase_if(state->acting, [](const std::weak_ptr<Spawned>& one) { return one.expired(); });

            if (command.mode != Mode::opened) {
                auto found = state->scripts.find(command.program.stored());

                if (found == state->scripts.end()) found = state->scripts.find(command.program.name());

                if (found == state->scripts.end())
                    throw Trouble{Kind::missing, "There is no program " + command.program.text() + ".", command.program.text()};

                script = found->second;
                number = ++state->numbered;
            }
        }

        if (command.mode == Mode::opened) {
            const auto acting = std::make_shared<Acting>(0, nullptr, nullptr, false, *state->where);

            acting->exit.settle(Exit{Exit::Ended::lost, 0, 0});

            co_return Process{acting, deaf_stream(), ended_stream(), ended_stream()};
        }

        auto [script_input, our_input] = detail::piped();
        auto [our_output, script_output] = detail::piped();
        auto [our_errors, script_errors] = detail::piped();
        const auto running = std::make_shared<Running>();
        const bool detached = command.mode == Mode::detached;
        const bool lifted = command.mode == Mode::lifted;
        const bool silent = detached || lifted;

        running->command = command;
        running->input = silent ? ended_stream() : script_input;
        running->output = silent ? Stream{std::make_shared<Sink>()} : script_output;
        running->errors = silent ? running->output : command.merged ? script_output : script_errors;
        running->columns = command.columns;
        running->rows = command.rows;

        const auto scope = std::make_shared<Scope>(*state->where);
        const auto acting = std::make_shared<Acting>(number, running, scope, lifted, *state->where);

        {
            const std::lock_guard<std::mutex> kept{state->guard};

            state->running.push_back(scope);
            state->acting.push_back(acting);
        }

        scope->run(run_script(running, script->run(*running), acting->exit, lifted));

        if (detached) {
            acting->exit.settle(Exit{Exit::Ended::lost, 0, 0});

            co_return Process{acting, deaf_stream(), ended_stream(), ended_stream()};
        }

        if (lifted) co_return Process{acting, deaf_stream(), ended_stream(), ended_stream()};

        co_return Process{acting, our_input, our_output, command.merged ? ended_stream() : our_errors};
    }(state_, std::move(what));
}

// The program `name` beside our own (with ".exe" on Windows), as a whole path: never one looked for
// in PATH, where anyone could put one of that name. Empty when the system cannot tell where our own
// program is. Whether it is there is for the caller to ask.
Path beside_us(std::string_view name) {
    try {
        platform::path made = platform::core::own_program().parent_path() / platform::path{std::string{name}};

#ifdef _WIN32
        made += ".exe";
#endif

        return platform::core::told(made);
    } catch (const Trouble&) {
        return {};
    }
}

}
