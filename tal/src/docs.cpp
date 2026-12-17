#include "tal/docs.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <deque>
#include <exception>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <utility>
#include <vector>

#include "tal/crypto.hpp"
#include "tal/executor.hpp"
#include "tal/text.hpp"
#include "tal/trouble.hpp"

#include "platform/core.hpp"
#include "rendering.hpp"

// Documents and pages rendered by another process: the ports `Renderer` and `Browser`, their
// chains, the adapters on any program that speaks the protocol of `rendering` and the scripted
// adapters of the trials.
//
// The adapter of a program keeps one process (`Engine`) and starts it when it is first needed. The
// process greets first; one that ends or keeps silent before its hello is an engine that is not
// there, and is not started again while the program lives, so a chain goes past it at once. One
// that ends after its hello takes every question waiting with it (`Trouble` broken), and the next
// question starts it anew; documents and views of the process that ended are lost with it. A
// question unanswered within its limit kills the process (`Trouble` overdue). Whatever the process
// says is checked before it is believed: a frame of another shape, an answer to nothing or a
// picture of another size than asked kills the process (`Trouble` malformed).
//
// The engine's own work (starting the process, reading what it says, answering its reads) runs on
// the pool of io, which outlives every loop, and holds the process's streams and the engine only
// for a moment, never the process itself: the engine alone holds that, and when the last of its
// adapters, documents and views lets it go, it kills the process (on that thread, or a moment later
// on the pool, when the engine's own work held it just then). The limits of time run on the clock
// of whoever asks.
namespace tal::docs {

namespace {

using rendering::Frame;
using rendering::Sort;

constexpr std::size_t read_at_once = std::size_t{64} << 10;

// The bytes of the frame of `sort` asking `id` with `payload`; apart from the coroutines, which
// take no braced lists. The payload is wiped once framed when it is `secret`.
[[nodiscard]] Bytes framed_as(Sort sort, std::uint32_t id, Bytes payload, bool secret = false) {
    Frame made;

    made.sort = sort;
    made.id = id;
    made.payload = std::move(payload);

    Bytes bytes = rendering::framed(made);

    if (secret) crypto::wipe(made.payload);

    return bytes;
}

// Throws `Trouble` (other) for a size of no pixels or over the ceiling.
void check_size(media::Size size) {
    const std::uint64_t much = std::uint64_t{size.width} * size.height;

    if (much == 0 || much > media::ceiling) throw Trouble{Kind::other, "A size of no pixels or over the ceiling."};
}

// What a view has told of itself unasked: its last change, the refusals kept (the last
// `most_refusals`, those before let go and counted), whether it is lost; and those waiting for its
// next change, every one woken by it, so that one waiter cancelled loses nothing for the others.
// A view that ends (dismissed, or its process ended) fails them.
class Watched {
public:
    // The change of `self` after the number `after`: at once when the view has told one since,
    // else when it does; `self` held meanwhile, so that the view may be closed under the waiting.
    // Throws `Trouble` broken once the view has ended.
    [[nodiscard]] static Task<Change> after(std::shared_ptr<Watched> self, std::uint64_t after) {
        Pending<void> waiting;

        {
            const std::lock_guard<std::mutex> kept{self->guard_};

            if (self->ended_) throw *self->ended_;

            if (self->current_.sequence > after) co_return self->made(after);

            self->waiters_.push_back(waiting);
        }

        co_await waiting.task();

        const std::lock_guard<std::mutex> kept{self->guard_};

        if (self->ended_) throw *self->ended_;

        co_return self->made(after);
    }

    // The view's title, address and state as `told`.
    void take_change(const rendering::Changed& told) {
        wake([&] {
            current_.title = told.title;
            current_.address = told.address;
            current_.loading = told.loading;
            current_.back = told.back;
            current_.forward = told.forward;
        });
    }

    // A refusal of the view.
    void take_refusal(Refusal refusal) {
        wake([&] {
            refusals_.emplace_back(current_.sequence + 1, std::move(refusal));

            if (refusals_.size() > most_refusals) {
                refusals_.pop_front();
                ++current_.skipped;
            }
        });
    }

    // The view lost: its page is gone with the process that showed it.
    void mark_lost() {
        wake([&] { current_.lost = true; });
    }

    // The view ended with `why`: those waiting and those who ask later get it.
    void end(const Trouble& why) {
        std::vector<Pending<void>> woken;

        {
            const std::lock_guard<std::mutex> kept{guard_};

            if (ended_) return;

            ended_ = why;
            woken.swap(waiters_);
        }

        for (Pending<void>& one : woken) one.settle();
    }

private:
    static constexpr std::size_t most_refusals = 16;

    // The change as one who saw the number `after` sees it: the state now, with the refusals since.
    [[nodiscard]] Change made(std::uint64_t after) const {
        Change one = current_;

        for (const auto& [sequence, refusal] : refusals_)
            if (sequence > after) one.refusals.push_back(refusal);

        return one;
    }

    // What `change` does to the state, as the next change, and everyone waiting woken.
    template <typename Changing>
    void wake(Changing change) {
        std::vector<Pending<void>> woken;

        {
            const std::lock_guard<std::mutex> kept{guard_};

            if (ended_) return;

            change();
            ++current_.sequence;
            woken.swap(waiters_);
        }

        for (Pending<void>& one : woken) one.settle();
    }

    mutable std::mutex guard_;
    Change current_;
    std::deque<std::pair<std::uint64_t, Refusal>> refusals_;
    std::vector<Pending<void>> waiters_;
    std::optional<Trouble> ended_;
};

// One process of an engine as its tasks see it: the engine's name, the process's streams, the
// hello, the questions waiting for an answer, the views it was ever asked to open and those still
// watched, and the last write, after which the next one goes (under `writing`). The tasks hold the
// run, and the engine only for a moment, never the process itself.
struct Run {
    std::string name;
    std::uint64_t generation = 0;
    Stream input;
    Stream output;
    Stream errors;
    std::shared_ptr<Shared<rendering::Hello>> greeting;
    Pending<rendering::Hello> hello;
    std::optional<Trouble> unavailable;
    bool greeted = false;
    bool ended = false;
    std::map<std::uint32_t, Pending<Frame>> waiting;
    std::set<std::uint32_t> views;
    std::map<std::uint32_t, std::weak_ptr<Watched>> watched;
    std::mutex writing;
    std::shared_ptr<Pending<void>> written;
};

// A place in the order of `run`'s writes, taken now: the write before it, and this one's end.
struct Turn {
    std::shared_ptr<Pending<void>> before;
    std::shared_ptr<Pending<void>> mine = std::make_shared<Pending<void>>();
};

// Takes the next place in the order of `run`'s writes.
Turn turn_of(Run& run) {
    Turn made;
    const std::lock_guard<std::mutex> kept{run.writing};

    made.before = std::exchange(run.written, made.mine);

    return made;
}

// The end of a turn, told when it goes out of scope however it goes: written, failed or cancelled,
// so that the writes after it never wait forever.
struct Ending {
    std::shared_ptr<Pending<void>> mine;

    // Tells the end.
    ~Ending() { mine->settle(); }
};

// Something secret, bytes or a text, wiped when it goes out of scope, however the scope ends.
template <typename Held>
struct Wiping {
    Held& held;
    bool secret = false;

    // Wipes what is held when it is secret.
    ~Wiping() {
        if (secret) crypto::wipe(held);
    }
};

// Writes `bytes` to `run`'s process in its place `turn`, after the write before it. Throws
// `Trouble` broken when the process cannot be written to.
Task<void> send_in_turn(std::shared_ptr<Run> run, Turn turn, Bytes bytes) {
    const Ending ending{turn.mine};

    if (turn.before) co_await turn.before->task();

    std::optional<Trouble> refused;

    try {
        co_await run->input.write(std::move(bytes));
    } catch (const Trouble& why) {
        refused = why;
    }

    if (refused) throw Trouble{Kind::broken, "The renderer " + run->name + " ended: " + refused->what()};
}

// Writes `bytes` to `run`'s process after every write asked before it. Throws `Trouble` broken
// when the process cannot be written to.
Task<void> send(std::shared_ptr<Run> run, Bytes bytes) {
    Turn turn = turn_of(*run);

    co_await send_in_turn(std::move(run), std::move(turn), std::move(bytes));
}

// Writes `bytes` to `run`'s process in its place `turn` and lets every trouble go: a process that
// cannot hear anymore is ending, and its reader says so.
Task<void> send_quietly(std::shared_ptr<Run> run, Turn turn, Bytes bytes) {
    try {
        co_await send_in_turn(std::move(run), std::move(turn), std::move(bytes));
    } catch (const Trouble&) {
    }
}

// Answers the question `id` of `run`'s process for `much` bytes at `at` of `reader`: a block, or
// unread with the trouble of the read (missing for a document the program does not know).
Task<void> serve_read(std::shared_ptr<Run> run, std::uint32_t id, std::shared_ptr<meta::Reader> reader, std::uint64_t at, std::uint32_t much) {
    Bytes answer;
    Sort sort = Sort::block;

    try {
        if (!reader) throw Trouble{Kind::missing, "No such document."};

        answer = co_await reader->read(at, much);
    } catch (const Trouble& why) {
        sort = Sort::unread;
        answer = rendering::failed_with(why);
    }

    Turn turn = turn_of(*run);

    co_await send_quietly(std::move(run), std::move(turn), framed_as(sort, id, std::move(answer)));
}

// Whether `head` is the head of a PDF: its header within it.
[[nodiscard]] bool pdf_head(std::span<const std::byte> head) {
    const std::string_view text{reinterpret_cast<const char*>(head.data()), std::min<std::size_t>(head.size(), 1024)};

    return text.find("%PDF-") != std::string_view::npos;
}


class Engine : public std::enable_shared_from_this<Engine> {
public:
    // An engine on `program`, started through `processes`, held to `limits`, called `name` (by
    // default the name of the program); its work runs on the pool of io.
    Engine(Command program, Limits limits, Port<Processes> processes, std::string name = {})
        : program_(std::move(program)), limits_(limits), processes_(std::move(processes)),
          name_(name.empty() ? std::string{program_.program.name()} : std::move(name)), scope_(std::make_unique<Scope>(io())) {}

    // Kills the process, if one runs; the work around it is cancelled with the scope.
    ~Engine() {
        if (process_.held()) process_.kill();
    }

    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    // The name of the engine's program.
    [[nodiscard]] const std::string& name() const { return name_; }

    // The limits of time.
    [[nodiscard]] const Limits& limits() const { return limits_; }

    // The number of the process now running, or of the last.
    [[nodiscard]] std::uint64_t generation() const {
        const std::lock_guard<std::mutex> kept{guard_};

        return run_ ? run_->generation : 0;
    }

    // The hello of the running process, the process started first when none runs, within the limit
    // of greeting (on the caller's clock). Throws `Trouble` unsupported when the engine is not
    // there: the process could not start, or ended, kept silent or spoke another version before its
    // hello, now or before.
    [[nodiscard]] Task<rendering::Hello> greeted() {
        const std::pair<std::shared_ptr<Run>, std::shared_ptr<Shared<rendering::Hello>>> greeting = greeting_now();
        bool late = false;
        rendering::Hello made;

        try {
            made = co_await within(limits_.greeting, greeting.second->get());
        } catch (const Overdue&) {
            late = true;
        }

        if (late) {
            const Trouble silent(Kind::unsupported, "The renderer " + name_ + " did not greet in time.");

            lose(greeting.first, silent);

            throw silent;
        }

        co_return made;
    }

    // The answer of the process to the question of `sort` with `payload`, within `limit`: of the
    // process `generation`, which must still run, or of any (zero), started when none runs. A
    // `secret` payload is wiped once framed.
    // Throws `Trouble`: what `greeted` throws; broken when the process `generation` has ended,
    // and what was open in it with it; the trouble the process answered with; overdue for no
    // answer within the limit (the process is killed; the message names the question); broken when
    // the process ends meanwhile; malformed when it breaks the protocol.
    [[nodiscard]] Task<Frame> asked(Sort sort, Bytes payload, std::chrono::milliseconds limit, std::uint64_t generation = 0, bool secret = false) {
        const Wiping<Bytes> wiping{payload, secret};

        if (generation == 0) (void)co_await greeted();

        Pending<Frame> answer;
        const std::pair<std::shared_ptr<Run>, std::uint32_t> asking = waiting_for(answer, generation);
        const std::shared_ptr<Run>& run = asking.first;
        const std::uint32_t id = asking.second;

        Frame got;

        try {
            co_await send(run, framed_as(sort, id, std::move(payload), secret));

            got = co_await within(limit, answer.task());
        } catch (const Overdue&) {
            const Trouble late(Kind::overdue, "The renderer " + name_ + " did not answer in time (" + std::string{rendering::named(sort)} + ").");

            forget(run, id);
            kill_run(run, late);

            throw late;
        } catch (...) {
            forget(run, id);

            throw;
        }

        if (got.sort == Sort::failed) throw believed(asking.first->generation, [&got] { return rendering::failure(got.payload); });

        co_return got;
    }

    // What `parse` makes of words of the process `generation`; a process whose words break the
    // protocol is killed. Throws what `parse` throws.
    template <typename Parse>
    [[nodiscard]] auto believed(std::uint64_t generation, Parse parse) -> decltype(parse()) {
        try {
            return parse();
        } catch (const Trouble& why) {
            break_off(generation, why);

            throw;
        }
    }

    // Tells the running process of `generation` the question of `sort` with `payload` and waits
    // for nothing: a document closed, a view dismissed; its answer is taken and let go. Its place
    // among the writes is taken now, so it goes before any question asked after it. Nothing when
    // that process is gone.
    void tell_process(std::uint64_t generation, Sort sort, Bytes payload) {
        std::shared_ptr<Run> run;
        std::uint32_t id = 0;

        {
            const std::lock_guard<std::mutex> kept{guard_};

            if (!run_ || run_->ended || run_->generation != generation) return;

            run = run_;
            id = ++questions_;
            run->waiting.emplace(id, Pending<Frame>());
        }

        Turn turn = turn_of(*run);

        scope_->run(send_quietly(run, std::move(turn), framed_as(sort, id, std::move(payload))));
    }

    // The process `generation` broke the protocol with `why`: killed, and whatever waits on it
    // failed. Nothing when another process runs now.
    void break_off(std::uint64_t generation, const Trouble& why) {
        std::shared_ptr<Run> run;

        {
            const std::lock_guard<std::mutex> kept{guard_};

            if (!run_ || run_->generation != generation) return;

            run = run_;
        }

        kill_run(run, why);
    }

    // A number for the document read through `from`, whose reads the process may ask for.
    [[nodiscard]] std::uint32_t kept(std::shared_ptr<meta::Reader> from) {
        const std::lock_guard<std::mutex> kept{guard_};

        readers_[++numbers_] = std::move(from);

        return numbers_;
    }

    // A number for a view of the process `generation`, numbered apart from documents, with what
    // the process will tell of it watched from now on, before it is even asked to open it. Throws
    // `Trouble` broken when that process has ended.
    [[nodiscard]] std::pair<std::uint32_t, std::shared_ptr<Watched>> watching(std::uint64_t generation) {
        const std::lock_guard<std::mutex> kept{guard_};

        if (!run_ || run_->ended || run_->generation != generation) throw Trouble{Kind::broken, "The renderer " + name_ + " ended: before it was asked."};

        auto watched = std::make_shared<Watched>();
        const std::uint32_t number = ++views_;

        run_->views.insert(number);
        run_->watched[number] = watched;

        return {number, watched};
    }

    // What the process `generation` tells of the view `number` no longer watched.
    void forget_view(std::uint64_t generation, std::uint32_t number) {
        const std::lock_guard<std::mutex> kept{guard_};

        if (run_ && run_->generation == generation) run_->watched.erase(number);
    }

    // Lets go of the reader of the document `number`.
    void forget_document(std::uint32_t number) {
        const std::lock_guard<std::mutex> kept{guard_};

        readers_.erase(number);
    }

private:
    // The running process and its greeting, or a process started now, on the pool of io.
    [[nodiscard]] std::pair<std::shared_ptr<Run>, std::shared_ptr<Shared<rendering::Hello>>> greeting_now() {
        const std::lock_guard<std::mutex> kept{guard_};

        if (lost_) throw Trouble{Kind::unsupported, "The renderer " + name_ + " is not there."};

        if (!run_ || run_->ended) {
            auto run = std::make_shared<Run>();

            run->name = name_;
            run->generation = ++generations_;
            run->greeting = std::make_shared<Shared<rendering::Hello>>(begun(weak_from_this(), run), io());
            run_ = run;
        }

        return {run_, run_->greeting};
    }

    // A number for a question to the running process, of `generation` unless that is zero,
    // whose answer goes to `answer`. Throws `Trouble` broken when that process has ended.
    [[nodiscard]] std::pair<std::shared_ptr<Run>, std::uint32_t> waiting_for(const Pending<Frame>& answer, std::uint64_t generation) {
        const std::lock_guard<std::mutex> kept{guard_};

        if (!run_ || run_->ended || (generation != 0 && run_->generation != generation))
            throw Trouble{Kind::broken, "The renderer " + name_ + " ended: " + (generation != 0 ? "what was open in it was lost." : "before it was asked.")};

        run_->waiting.emplace(++questions_, answer);

        return {run_, questions_};
    }

    // Forgets the question `id` to `run`.
    void forget(const std::shared_ptr<Run>& run, std::uint32_t id) {
        const std::lock_guard<std::mutex> kept{guard_};

        run->waiting.erase(id);
    }

    // Starts the process of `run`, with the tasks that read its output and errors, and waits for
    // its hello (`greeted` holds the limit); the engine is held only between the waits, so that
    // one let go meanwhile kills what it started. Throws `Trouble` unsupported, the engine then
    // lost for good, when it cannot start, ends first, or greets in another version.
    [[nodiscard]] static Task<rendering::Hello> begun(std::weak_ptr<Engine> weak, std::shared_ptr<Run> run) {
        std::shared_ptr<Engine> engine = weak.lock();

        if (!engine) throw Trouble{Kind::unsupported, "The renderer is gone."};

        const std::string name = engine->name_;
        const Port<Processes> processes = engine->processes_;
        const Command program = engine->program_;
        std::optional<Trouble> refused;

        engine.reset();

        Process started;

        try {
            started = co_await processes->start(program);
        } catch (const Trouble& why) {
            refused = why;
        }

        engine = weak.lock();

        if (!engine) {
            if (started.held()) started.kill();

            throw Trouble{Kind::unsupported, "The renderer is gone."};
        }

        if (refused) {
            engine->lose(run, *refused);

            throw Trouble{Kind::unsupported, "The renderer " + name + " cannot start: " + refused->what()};
        }

        engine->adopt(run, std::move(started));
        engine->scope_->run(listen(weak, run));
        engine->scope_->run(drain_errors(run));
        engine.reset();

        rendering::Hello hello;

        try {
            hello = co_await run->hello.task();
        } catch (const Trouble& why) {
            refused = why;
        }

        engine = weak.lock();

        if (!engine) throw Trouble{Kind::unsupported, "The renderer is gone."};

        if (!refused && hello.version != rendering::version) refused.emplace(Kind::unsupported, "it speaks version " + std::to_string(hello.version) + ".");

        if (refused) {
            engine->lose(run, *refused);

            if (run->unavailable) throw *run->unavailable;

            throw Trouble{Kind::unsupported, "The renderer " + name + " did not greet: " + refused->what()};
        }

        co_return hello;
    }

    // Reads the frames of `run`'s process to its end and hands them on; then the process has
    // ended for every question still waiting.
    static Task<void> listen(std::weak_ptr<Engine> weak, std::shared_ptr<Run> run) {
        rendering::Unframing frames;
        std::optional<Trouble> why;

        try {
            for (;;) {
                const Bytes got = co_await run->output.read(read_at_once);

                if (got.empty()) break;

                frames.add(got);

                for (std::optional<Frame> one = frames.next(); one; one = frames.next()) {
                    std::shared_ptr<Engine> engine = weak.lock();

                    if (!engine) co_return;

                    engine->take_frame(run, std::move(*one));
                }
            }
        } catch (const Trouble& trouble) {
            why = trouble;
        }

        std::shared_ptr<Engine> engine = weak.lock();

        if (!engine) co_return;

        if (why && why->kind() == Kind::malformed) {
            engine->kill_run(run, *why);
        } else {
            engine->kill_run(run, Trouble{Kind::broken, "The renderer " + engine->name_ + " ended: " + (why ? why->what() : "its output closed.")});
        }
    }

    // Reads the errors of `run`'s process to their end and lets them go, so that a process that
    // writes there never stops on a full pipe.
    static Task<void> drain_errors(std::shared_ptr<Run> run) {
        try {
            for (;;) {
                const Bytes got = co_await run->errors.read(read_at_once);

                if (got.empty()) break;
            }
        } catch (const Trouble&) {
        }
    }

    // A frame from `run`'s process: its hello, an answer, or a question for bytes of a document.
    // Throws `Trouble` malformed for anything else, a second hello, a frame before the hello or
    // an answer to no question.
    void take_frame(const std::shared_ptr<Run>& run, Frame frame) {
        if (!run->greeted && frame.sort == Sort::failed && frame.id == 0) {
            const Trouble why = rendering::failure(frame.payload);

            run->unavailable = Trouble{Kind::unsupported, why.what()};
            run->hello.fail(std::make_exception_ptr(*run->unavailable));

            return;
        }

        if (!run->greeted) {
            if (frame.sort != Sort::hello) throw Trouble{Kind::malformed, "The renderer broke the protocol: no hello first."};

            run->greeted = true;
            run->hello.settle(rendering::greeting(frame.payload));

            return;
        }

        if (frame.sort == Sort::done || frame.sort == Sort::failed) {
            std::optional<Pending<Frame>> answer;

            {
                const std::lock_guard<std::mutex> kept{guard_};
                const auto found = run->waiting.find(frame.id);

                if (found != run->waiting.end()) {
                    answer = found->second;
                    run->waiting.erase(found);
                }
            }

            if (!answer)
                throw Trouble{Kind::malformed, std::string{"The renderer broke the protocol: an answer to no question (number "} + std::to_string(frame.id) +
                                                   (frame.sort == Sort::done ? ", done)." : ", failed).")};

            answer->settle(std::move(frame));

            return;
        }

        if (frame.sort == Sort::read) {
            rendering::Reading from{frame.payload};
            const std::uint32_t document = from.u32();
            const std::uint64_t at = from.u64();
            const std::uint32_t much = from.u32();

            from.check_ended();

            if (much > rendering::widest_block) throw Trouble{Kind::malformed, "The renderer broke the protocol: a read of more than a block."};

            std::shared_ptr<meta::Reader> reader;

            {
                const std::lock_guard<std::mutex> kept{guard_};
                const auto found = readers_.find(document);

                if (found != readers_.end()) reader = found->second;
            }

            scope_->run(serve_read(run, frame.id, std::move(reader), at, much));

            return;
        }

        if (frame.sort == Sort::changed || frame.sort == Sort::refused || frame.sort == Sort::lost) {
            if (frame.id != 0) throw Trouble{Kind::malformed, "The renderer broke the protocol: an event with a number."};

            take_unasked(run, frame);

            return;
        }

        throw Trouble{Kind::malformed, "The renderer broke the protocol: a frame of an unknown sort."};
    }

    // What `run`'s process told of a view unasked, `frame`, handed to whoever watches the view;
    // nothing when nobody does any longer. Throws `Trouble` malformed for a frame of another shape
    // or a view that process was never asked to open.
    void take_unasked(const std::shared_ptr<Run>& run, const Frame& frame) {
        std::optional<rendering::Changed> changed;
        std::optional<rendering::Refused> refused;
        std::uint32_t view = 0;

        if (frame.sort == Sort::changed) {
            changed = rendering::changing(frame.payload);
            view = changed->view;
        } else if (frame.sort == Sort::refused) {
            refused = rendering::refusing(frame.payload);
            view = refused->view;
        } else {
            view = rendering::losing(frame.payload);
        }

        std::shared_ptr<Watched> watched;

        {
            const std::lock_guard<std::mutex> kept{guard_};

            if (!run->views.contains(view)) throw Trouble{Kind::malformed, "The renderer broke the protocol: an event of a view it never had."};

            if (const auto found = run->watched.find(view); found != run->watched.end()) watched = found->second.lock();
        }

        if (!watched) return;

        if (changed) {
            watched->take_change(*changed);
        } else if (refused) {
            watched->take_refusal(Refusal{static_cast<Refusal::Reason>(refused->reason), std::move(refused->address)});
        } else {
            watched->mark_lost();
        }
    }

    // The process `started` is `run`'s: its streams go to the run, the process to the engine.
    // Killed at once when another run has come meanwhile or the run has ended.
    void adopt(const std::shared_ptr<Run>& run, Process started) {
        std::optional<Process> stray;

        {
            const std::lock_guard<std::mutex> kept{guard_};

            run->input = started.input();
            run->output = started.output();
            run->errors = started.errors();

            if (run_ == run && !run->ended) {
                process_ = std::move(started);
            } else {
                stray = std::move(started);
            }
        }

        if (stray) stray->kill();
    }

    // The process of `run` ended before its hello, or greeted wrongly: killed, and the engine
    // lost for good.
    void lose(const std::shared_ptr<Run>& run, const Trouble& why) {
        {
            const std::lock_guard<std::mutex> kept{guard_};

            lost_ = true;
        }

        kill_run(run, why);
    }

    // The process of `run` ends with `why`: killed when it still runs, its hello and every
    // question waiting failed with `why`.
    void kill_run(const std::shared_ptr<Run>& run, const Trouble& why) {
        std::map<std::uint32_t, Pending<Frame>> waiting;
        std::map<std::uint32_t, std::weak_ptr<Watched>> watched;
        Process process;

        {
            const std::lock_guard<std::mutex> kept{guard_};

            if (run->ended) return;

            run->ended = true;
            waiting.swap(run->waiting);
            watched.swap(run->watched);

            if (run_ == run) process = process_;
        }

        if (process.held()) process.kill();

        const std::exception_ptr failed = std::make_exception_ptr(why);

        run->hello.fail(failed);

        for (auto& [id, answer] : waiting) answer.fail(failed);

        const Trouble gone = why.kind() == Kind::broken ? why : Trouble{Kind::broken, "The renderer " + name_ + " ended: " + why.what()};

        for (auto& [view, weak] : watched)
            if (const std::shared_ptr<Watched> one = weak.lock()) one->end(gone);
    }

    Command program_;
    Limits limits_;
    Port<Processes> processes_;
    std::string name_;
    mutable std::mutex guard_;
    std::unique_ptr<Scope> scope_;
    std::shared_ptr<Run> run_;
    Process process_;
    std::uint64_t generations_ = 0;
    std::uint32_t questions_ = 0;
    std::uint32_t numbers_ = 0;
    std::uint32_t views_ = 0;
    std::map<std::uint32_t, std::shared_ptr<meta::Reader>> readers_;
    bool lost_ = false;
};

// A document open in a process.
class Opened final : public Document {
public:
    // The document `number` of the process `generation` of `engine`, with `pages`, whose letters
    // the process gives when `lettered`.
    Opened(std::shared_ptr<Engine> engine, std::uint32_t number, std::uint64_t generation, std::vector<Page> pages, bool lettered)
        : engine_(std::move(engine)), number_(number), generation_(generation), pages_(std::move(pages)), lettered_(lettered) {}

    // Closes the document in its process and lets go of its reader.
    ~Opened() override {
        engine_->tell_process(generation_, Sort::close, rendering::Writing().u32(number_).done());
        engine_->forget_document(number_);
    }

    // The pages and their sizes.
    [[nodiscard]] const std::vector<Page>& pages() const override { return pages_; }

    // The page `page` at `size`, the part `region` of it. Throws `Trouble`: other for a page that
    // is not there, a size of no pixels or over the ceiling, or a region not within the page;
    // what `Engine::asked` throws, broken among it when the process that opened the document has
    // ended.
    [[nodiscard]] Task<media::Pixels> rendered(std::size_t page, media::Size size, Region region) override {
        if (page >= pages_.size()) throw Trouble{Kind::other, "No such page."};

        check_size(size);
        check_within_page(region);

        Bytes payload = rendering::Writing()
                            .u32(number_)
                            .u32(static_cast<std::uint32_t>(page))
                            .u32(size.width)
                            .u32(size.height)
                            .f64(region.left)
                            .f64(region.top)
                            .f64(region.width)
                            .f64(region.height)
                            .done();
        const Frame got = co_await engine_->asked(Sort::render, std::move(payload), engine_->limits().answer, generation_);

        co_return engine_->believed(generation_, [&got, size] {
            rendering::Reading from{got.payload};

            return rendering::pictured(from, size);
        });
    }

    // The letters of the page `page`. Throws `Trouble`: unsupported when the process gives no
    // letters, other for a page that is not there; what `Engine::asked` throws, broken among it
    // when the process that opened the document has ended.
    [[nodiscard]] Task<std::vector<Letter>> letters(std::size_t page) override {
        if (!lettered_) throw Trouble{Kind::unsupported, "The renderer " + std::string{engine_->name()} + " gives no letters."};

        if (page >= pages_.size()) throw Trouble{Kind::other, "No such page."};

        Bytes payload = rendering::Writing().u32(number_).u32(static_cast<std::uint32_t>(page)).done();
        const Frame got = co_await engine_->asked(Sort::letters, std::move(payload), engine_->limits().answer, generation_);

        co_return engine_->believed(generation_, [&got] { return rendering::lettered(got.payload); });
    }

private:
    // Throws `Trouble` (other) for a region not within the page or of no area.
    static void check_within_page(const Region& region) {
        const bool fits = region.left >= 0 && region.top >= 0 && region.width > 0 && region.height > 0 && region.left + region.width <= 1 &&
                          region.top + region.height <= 1;

        if (!fits) throw Trouble{Kind::other, "A region not within the page."};
    }

    std::shared_ptr<Engine> engine_;
    std::uint32_t number_;
    std::uint64_t generation_;
    std::vector<Page> pages_;
    bool lettered_;
};

// The adapter of `Renderer` on a program that speaks the protocol.
class Rendering final : public Renderer {
public:
    // The program `program`, which takes what `takes` recognizes, held to `limits`, called `name`
    // (by default the name of the program).
    Rendering(Command program, Recognizing takes, Limits limits, Port<Processes> processes, std::string name = {})
        : engine_(std::make_shared<Engine>(std::move(program), limits, std::move(processes), std::move(name))), takes_(std::move(takes)) {}

    // The name of the engine.
    [[nodiscard]] std::string_view name() const override { return engine_->name(); }

    // Whether the program takes a document that starts with `head`.
    [[nodiscard]] bool takes(std::span<const std::byte> head) const override { return takes_ && takes_(head); }

    // The document read through `from`, opened in the process with `password` (none when empty),
    // which is wiped once sent. Throws `Trouble`: unsupported when the engine is not there or
    // renders no documents; what reading the size and `Engine::asked` throw, denied among it for
    // a document that needs a password or another one.
    [[nodiscard]] Task<std::shared_ptr<Document>> opened(std::shared_ptr<meta::Reader> from, std::string password) override {
        const Wiping<std::string> wiping{password, true};
        const std::uint64_t size = co_await from->size();
        const rendering::Hello hello = co_await engine_->greeted();

        if ((hello.abilities & rendering::documents) == 0) throw Trouble{Kind::unsupported, "The renderer " + engine_->name() + " renders no documents."};

        const std::uint64_t generation = engine_->generation();
        const std::uint32_t number = engine_->kept(std::move(from));
        std::vector<Page> pages;

        try {
            Bytes payload = rendering::Writing().u32(number).u64(size).text(password).done();

            crypto::wipe(password);

            const Frame got = co_await engine_->asked(Sort::open, std::move(payload), engine_->limits().answer, generation, true);

            pages = engine_->believed(generation, [&got] { return rendering::paged(got.payload); });
        } catch (...) {
            engine_->forget_document(number);

            throw;
        }

        co_return std::make_shared<Opened>(engine_, number, generation, std::move(pages), (hello.abilities & rendering::letters) != 0);
    }

private:
    std::shared_ptr<Engine> engine_;
    Recognizing takes_;
};

// The number of a named key in the protocol, for `code`, or none for a key it does not name.
[[nodiscard]] std::optional<rendering::Named> named(Code code) {
    switch (code) {
        case Code::enter: return rendering::Named::enter;
        case Code::tab: return rendering::Named::tab;
        case Code::backspace: return rendering::Named::backspace;
        case Code::remove: return rendering::Named::remove;
        case Code::escape: return rendering::Named::escape;
        case Code::up: return rendering::Named::up;
        case Code::down: return rendering::Named::down;
        case Code::left: return rendering::Named::left;
        case Code::right: return rendering::Named::right;
        case Code::home: return rendering::Named::home;
        case Code::end: return rendering::Named::end;
        case Code::pageup: return rendering::Named::pageup;
        case Code::pagedown: return rendering::Named::pagedown;
        default: return std::nullopt;
    }
}

// A view open in a process.
class Viewed final : public Browsed {
public:
    // The view `number` of the process `generation` of `engine`, at `size`, what the process
    // tells of it `watched`.
    Viewed(std::shared_ptr<Engine> engine, std::uint32_t number, std::uint64_t generation, media::Size size, std::shared_ptr<Watched> watched)
        : engine_(std::move(engine)), number_(number), generation_(generation), size_(size), watched_(std::move(watched)) {}

    // Dismisses the view in its process; whoever waits for a change of it gets `Trouble` broken.
    ~Viewed() override {
        engine_->forget_view(generation_, number_);
        watched_->end(Trouble{Kind::broken, "The view was closed."});
        engine_->tell_process(generation_, Sort::dismiss, rendering::Writing().u32(number_).done());
    }

    // The view taken to `address`, once the process has taken the way there (the page loads
    // after, and tells so as changes). Throws what `Engine::asked` throws: refused among it for an
    // address the view may not go to.
    Task<void> go_to(std::string address) override {
        (void)co_await engine_->asked(Sort::go, rendering::Writing().u32(number_).u8(static_cast<std::uint8_t>(rendering::Going::address)).text(address).done(),
                                      engine_->limits().answer, generation_);
    }

    // The view taken back, forward, loaded again or stopped, as `step` says. Throws what
    // `Engine::asked` throws.
    Task<void> step(Step step) override {
        const auto going = static_cast<rendering::Going>(static_cast<std::uint8_t>(step) + 1);

        (void)co_await engine_->asked(Sort::go, rendering::Writing().u32(number_).u8(static_cast<std::uint8_t>(going)).done(), engine_->limits().answer,
                                      generation_);
    }

    // A click at (`x`, `y`) in pixels of the view. Throws `Trouble` other for a point outside the
    // view; what `Engine::asked` throws.
    Task<void> click(double x, double y) override {
        const media::Size size = current();

        if (!(x >= 0 && y >= 0 && x < size.width && y < size.height)) throw Trouble{Kind::other, "A point outside the view."};

        (void)co_await engine_->asked(Sort::click, rendering::Writing().u32(number_).f64(x).f64(y).done(), engine_->limits().answer, generation_);
    }

    // The view scrolled by (`dx`, `dy`) pixels. Throws `Trouble` other for a distance that is not
    // finite; what `Engine::asked` throws.
    Task<void> wheel(double dx, double dy) override {
        if (!std::isfinite(dx) || !std::isfinite(dy)) throw Trouble{Kind::other, "A distance that is not finite."};

        (void)co_await engine_->asked(Sort::wheel, rendering::Writing().u32(number_).f64(dx).f64(dy).done(), engine_->limits().answer, generation_);
    }

    // The key `key` pressed in the view: a letter without Ctrl and Alt as typed text, a named key
    // or a letter with them as a key. Throws `Trouble` other for a key the protocol does not name
    // (F1 and the like) or none; what `Engine::asked` throws.
    Task<void> press_key(Key key) override {
        const Mods mods = key.mods();

        if (key.letter() != 0 && !mods.ctrl && !mods.alt) {
            std::string text;

            text::append_utf8(text, key.letter());
            co_await type(std::move(text));
            co_return;
        }

        const std::optional<rendering::Named> name = named(key.code());

        if (key.letter() == 0 && !name) throw Trouble{Kind::other, "A key a page does not take."};

        const std::uint8_t with = (mods.shift ? rendering::shift : 0) | (mods.ctrl ? rendering::ctrl : 0) | (mods.alt ? rendering::alt : 0);
        Bytes payload = rendering::Writing()
                            .u32(number_)
                            .u8(static_cast<std::uint8_t>(name.value_or(rendering::Named::none)))
                            .u32(static_cast<std::uint32_t>(key.letter()))
                            .u8(with)
                            .done();

        (void)co_await engine_->asked(Sort::key, std::move(payload), engine_->limits().answer, generation_);
    }

    // `text` typed into the view where its focus is. Throws `Trouble` other for text that is not
    // UTF-8; what `Engine::asked` throws.
    Task<void> type(std::string text) override {
        if (!text::valid(text)) throw Trouble{Kind::other, "Text that is not UTF-8."};

        (void)co_await engine_->asked(Sort::type, rendering::Writing().u32(number_).text(text).done(), engine_->limits().answer, generation_);
    }

    // The view zoomed to `factor` (0.25 to 5). Throws `Trouble` other for a factor out of that
    // range; what `Engine::asked` throws.
    Task<void> zoom(double factor) override {
        if (!(factor >= 0.25 && factor <= 5)) throw Trouble{Kind::other, "A zoom out of range."};

        (void)co_await engine_->asked(Sort::zoom, rendering::Writing().u32(number_).f64(factor).done(), engine_->limits().answer, generation_);
    }

    // The change of the view after the number `after`, at once or when it comes. Throws `Trouble`
    // broken when the view was closed or its process ended.
    [[nodiscard]] Task<Change> changed(std::uint64_t after) override { return Watched::after(watched_, after); }

    // The picture of the view, its title and address. Throws what `Engine::asked` throws, broken
    // among it when the process of the view has ended.
    [[nodiscard]] Task<Shot> shot() override {
        const media::Size size = current();
        const Frame got = co_await engine_->asked(Sort::shot, rendering::Writing().u32(number_).done(), engine_->limits().answer, generation_);

        co_return engine_->believed(generation_, [&got, size] {
            rendering::Reading from{got.payload};
            Shot made;

            made.title = from.text();
            made.address = from.text();
            made.pixels = rendering::pictured(from, size);

            return made;
        });
    }

    // The view brought to `size`. Throws `Trouble`: other for a size of no pixels or over the
    // ceiling; what `Engine::asked` throws, broken among it when the process of the view has
    // ended.
    Task<void> resize(media::Size size) override {
        check_size(size);
        (void)co_await engine_->asked(Sort::resize, rendering::Writing().u32(number_).u32(size.width).u32(size.height).done(), engine_->limits().answer,
                                      generation_);

        const std::lock_guard<std::mutex> kept{guard_};

        size_ = size;
    }

private:
    // The size the view has now.
    [[nodiscard]] media::Size current() const {
        const std::lock_guard<std::mutex> kept{guard_};

        return size_;
    }

    std::shared_ptr<Engine> engine_;
    std::uint32_t number_;
    std::uint64_t generation_;
    mutable std::mutex guard_;
    media::Size size_;
    std::shared_ptr<Watched> watched_;
};

// The adapter of `Browser` on a program that speaks the protocol.
class Showing final : public Browser {
public:
    // The program `program`, held to `limits`, called `name` (by default the name of the program).
    Showing(Command program, Limits limits, Port<Processes> processes, std::string name = {})
        : engine_(std::make_shared<Engine>(std::move(program), limits, std::move(processes), std::move(name))) {}

    // The name of the program.
    [[nodiscard]] std::string_view name() const override { return engine_->name(); }

    // The page at `address` in a view of `size`, with scripts and the network as `how` allows.
    // Throws `Trouble`: other for a size of no pixels or over the ceiling; unsupported when the
    // engine is not there, shows no pages, or cannot allow what `how` asks for; what
    // `Engine::asked` throws.
    Task<std::shared_ptr<Browsed>> open(std::string address, Browsing how, media::Size size) override {
        check_size(size);

        const rendering::Hello hello = co_await engine_->greeted();

        if ((hello.abilities & rendering::pages) == 0) throw Trouble{Kind::unsupported, "The renderer " + engine_->name() + " shows no pages."};

        if (how.scripts && (hello.abilities & rendering::scripts) == 0) throw Trouble{Kind::unsupported, "The renderer " + engine_->name() + " runs no scripts."};

        if (how.network && (hello.abilities & rendering::network) == 0) throw Trouble{Kind::unsupported, "The renderer " + engine_->name() + " has no network."};

        const std::uint64_t generation = engine_->generation();
        const std::pair<std::uint32_t, std::shared_ptr<Watched>> watching = engine_->watching(generation);
        const std::uint32_t number = watching.first;
        Bytes payload = rendering::Writing()
                            .u32(number)
                            .text(address)
                            .u8(how.scripts ? 1 : 0)
                            .u8(how.network ? 1 : 0)
                            .u32(size.width)
                            .u32(size.height)
                            .done();

        std::optional<Trouble> refused;

        try {
            (void)co_await engine_->asked(Sort::navigate, std::move(payload), engine_->limits().browsing, generation);
        } catch (const Trouble& why) {
            refused = why;
        }

        if (refused) {
            engine_->forget_view(generation, number);
            engine_->tell_process(generation, Sort::dismiss, rendering::Writing().u32(number).done());

            throw *refused;
        }

        co_return std::make_shared<Viewed>(engine_, number, generation, size, watching.second);
    }

private:
    std::shared_ptr<Engine> engine_;
};

// A document of the scripted renderer: its pages, each rendered in one tone, the number of the
// page, and their letters when it was given any.
class Played final : public Document {
public:
    // The pages `pages` with the letters `letters`, page by page.
    Played(std::vector<Page> pages, std::vector<std::vector<Letter>> letters) : pages_(std::move(pages)), letters_(std::move(letters)) {}

    // The pages.
    [[nodiscard]] const std::vector<Page>& pages() const override { return pages_; }

    // The page `page` at `size`, opaque in the tone of its number. Throws `Trouble` other for a
    // page that is not there or a size of no pixels or over the ceiling.
    [[nodiscard]] Task<media::Pixels> rendered(std::size_t page, media::Size size, Region) override {
        if (page >= pages_.size()) throw Trouble{Kind::other, "No such page."};

        check_size(size);
        co_return toned(size, static_cast<std::uint8_t>(page));
    }

    // The letters of the page `page`, as the renderer was given them (none for a page it was given
    // none of). Throws `Trouble`: unsupported when it was given no letters, other for a page that
    // is not there.
    [[nodiscard]] Task<std::vector<Letter>> letters(std::size_t page) override {
        if (letters_.empty()) throw Trouble{Kind::unsupported, "The scripted renderer gives no letters."};

        if (page >= pages_.size()) throw Trouble{Kind::other, "No such page."};

        co_return page < letters_.size() ? letters_[page] : std::vector<Letter>{};
    }

    // A picture of `size` in the tone `tone`, opaque.
    [[nodiscard]] static media::Pixels toned(media::Size size, std::uint8_t tone) {
        std::vector<media::Still> stills(1);

        for (std::uint64_t at = 0; at < std::uint64_t{size.width} * size.height; ++at)
            for (const std::uint8_t band : {tone, tone, tone, std::uint8_t{255}}) stills.front().rgba.push_back(std::byte{band});

        return media::Pixels{size, std::move(stills)};
    }

private:
    std::vector<Page> pages_;
    std::vector<std::vector<Letter>> letters_;
};

// The place of PDFium in the chain of tal built without it: it takes PDF, and refuses every one
// (`Trouble` unsupported) with the sentence that says why, which a viewer shows over the text
// version.
class Unbuilt final : public Renderer {
public:
    // Its name.
    [[nodiscard]] std::string_view name() const override { return "pdfium"; }

    // Whether `head` is the start of a PDF.
    [[nodiscard]] bool takes(std::span<const std::byte> head) const override { return pdf_head(head); }

    // Throws `Trouble` unsupported when awaited, always; the password is wiped.
    [[nodiscard]] Task<std::shared_ptr<Document>> opened(std::shared_ptr<meta::Reader> from, std::string password) override {
        (void)from;
        crypto::wipe(password);

        throw Trouble{Kind::unsupported, "This program was built without a PDF engine."};

        co_return nullptr;
    }
};

// The place of a web engine in the chain of tal built without one: it refuses every page
// (`Trouble` unsupported) with the sentence that says why.
class Unshown final : public Browser {
public:
    // Its name.
    [[nodiscard]] std::string_view name() const override { return "none"; }

    // Throws `Trouble` unsupported when awaited, always.
    Task<std::shared_ptr<Browsed>> open(std::string address, Browsing how, media::Size size) override {
        (void)address;
        (void)how;
        (void)size;

        throw Trouble{Kind::unsupported, "This program was built without a web engine."};

        co_return nullptr;
    }
};

// A view of the scripted browser: its address as its title, in white; what it is asked to do
// written down in `browser`'s `heard`, which must outlive it, and what the browser tells of it
// watched.
class Shown final : public Browsed {
public:
    // The view of `address` at `size`, of `browser`.
    Shown(ScriptedBrowser& browser, std::string address, media::Size size) : browser_(browser), address_(std::move(address)), size_(size) {}

    // Closes the view: whoever waits for a change of it gets `Trouble` broken.
    ~Shown() override { watched->end(Trouble{Kind::broken, "The view was closed."}); }

    // The view in white, titled with its address, counted in the browser's `shots`. Throws what the
    // browser is to throw.
    [[nodiscard]] Task<Shot> shot() override {
        throw_refusal();
        ++browser_.shots;

        Shot made;

        made.pixels = Played::toned(size_, 255);
        made.title = address_;
        made.address = address_;

        co_return made;
    }

    // The view at `size`. Throws `Trouble` other for a size of no pixels or over the ceiling;
    // what the browser is to throw.
    Task<void> resize(media::Size size) override {
        check_size(size);
        note("resize " + std::to_string(size.width) + "x" + std::to_string(size.height));
        size_ = size;
        co_return;
    }

    // Written down as "go" and the address, which the view then shows.
    Task<void> go_to(std::string address) override {
        note("go " + address);
        address_ = std::move(address);
        co_return;
    }

    // Written down as the name of the step.
    Task<void> step(Step step) override {
        constexpr std::string_view names[] = {"back", "forward", "reload", "stop"};

        note(std::string{names[static_cast<std::size_t>(step)]});
        co_return;
    }

    // Written down as "click" and the point.
    Task<void> click(double x, double y) override {
        note("click " + spelled(x) + " " + spelled(y));
        co_return;
    }

    // Written down as "wheel" and the distance.
    Task<void> wheel(double dx, double dy) override {
        note("wheel " + spelled(dx) + " " + spelled(dy));
        co_return;
    }

    // Written down as "key", its modifiers ("ctrl+", "alt+", "shift+") and the letter or the
    // number of its code.
    Task<void> press_key(Key key) override {
        const Mods mods = key.mods();
        std::string made = "key ";

        if (mods.ctrl) made += "ctrl+";
        if (mods.alt) made += "alt+";
        if (mods.shift) made += "shift+";

        if (key.letter() != 0) text::append_utf8(made, key.letter());
        else made += std::to_string(static_cast<int>(key.code()));

        note(std::move(made));
        co_return;
    }

    // Written down as "type" and the text.
    Task<void> type(std::string text) override {
        note("type " + text);
        co_return;
    }

    // Written down as "zoom" and the factor.
    Task<void> zoom(double factor) override {
        note("zoom " + spelled(factor));
        co_return;
    }

    // The change after `after`, as the browser tells them.
    [[nodiscard]] Task<Change> changed(std::uint64_t after) override { return Watched::after(watched, after); }

    std::shared_ptr<Watched> watched = std::make_shared<Watched>();

private:
    // `what` written down, unless the browser is to throw, which it does then.
    void note(std::string what) {
        throw_refusal();
        browser_.heard.push_back(std::move(what));
    }

    // Throws what the browser is to throw, if anything.
    void throw_refusal() const {
        if (browser_.failing) throw *browser_.failing;
    }

    // `value` as the shortest decimal that reads back as it.
    [[nodiscard]] static std::string spelled(double value) {
        char made[32];
        const auto end = std::to_chars(made, made + sizeof made, value).ptr;

        return std::string{made, end};
    }

    ScriptedBrowser& browser_;
    std::string address_;
    media::Size size_;
};

}

// A chain of the renderers `links`, asked in their order, under `name`. Throws `Trouble` (other)
// for a link of no renderer.
Renderers::Renderers(std::vector<std::shared_ptr<Renderer>> links, std::string name) : links_(std::move(links)), name_(std::move(name)) {
    for (const std::shared_ptr<Renderer>& one : links_)
        if (one == nullptr) throw Trouble{Kind::other, "A link of no renderer."};
}

// Whether a link takes the document that starts with `head`.
bool Renderers::takes(std::span<const std::byte> head) const {
    for (const std::shared_ptr<Renderer>& one : links_)
        if (one->takes(head)) return true;

    return false;
}

// The document read through `from`, opened with `password` by the first link that takes its
// head. Throws `Trouble`: unsupported when none does; what that link throws.
Task<std::shared_ptr<Document>> Renderers::opened(std::shared_ptr<meta::Reader> from, std::string password) {
    const Wiping<std::string> wiping{password, true};
    const std::uint64_t size = co_await from->size();
    const Bytes head = co_await from->read(0, static_cast<std::size_t>(std::min<std::uint64_t>(size, 1024)));

    for (const std::shared_ptr<Renderer>& one : links_)
        if (one->takes(head)) co_return co_await one->opened(std::move(from), std::move(password));

    throw Trouble{Kind::unsupported, "No renderer takes the document."};
}

// A chain of the browsers `links`, tried in their order, under `name`. Throws `Trouble` (other)
// for a link of no browser.
Browsers::Browsers(std::vector<std::shared_ptr<Browser>> links, std::string name) : links_(std::move(links)), name_(std::move(name)) {
    for (const std::shared_ptr<Browser>& one : links_)
        if (one == nullptr) throw Trouble{Kind::other, "A link of no browser."};
}

// The page at `address`, opened by the first link that can: a link that refuses (`Trouble`
// unsupported: its engine is not there, or cannot allow what `how` asks for) passes it to the
// next. Throws `Trouble`: unsupported when every link refuses, its sentence the reasons of them
// all, one after another; what a link throws otherwise.
Task<std::shared_ptr<Browsed>> Browsers::open(std::string address, Browsing how, media::Size size) {
    std::string reasons;

    for (const std::shared_ptr<Browser>& one : links_) {
        std::shared_ptr<Browsed> made;
        std::optional<Trouble> refused;

        try {
            made = co_await one->open(address, how, size);
        } catch (const Trouble& why) {
            if (why.kind() != Kind::unsupported) throw;

            refused = why;
        }

        if (made) co_return made;

        if (refused) reasons += (reasons.empty() ? "" : " ") + std::string{refused->what()};
    }

    throw Trouble{Kind::unsupported, reasons.empty() ? std::string{"No browser can open the page."} : reasons};
}

// The adapter of `Renderer` on `program`, a program that speaks the protocol of tal's renderers
// (described in RENDERING.md), for the documents `takes` recognizes, held to `limits`.
std::shared_ptr<Renderer> renderer(Command program, Recognizing takes, Limits limits, Port<Processes> processes) {
    return std::make_shared<Rendering>(std::move(program), std::move(takes), limits, std::move(processes));
}

// The adapter of `Browser` on `program`, a program that speaks the protocol of tal's renderers,
// held to `limits`.
std::shared_ptr<Browser> browser(Command program, Limits limits, Port<Processes> processes) {
    return std::make_shared<Showing>(std::move(program), limits, std::move(processes));
}

// The browsers built into tal, as a chain called "tal": WebView2 on Windows when tal is built with
// it (TAL_WEBVIEW2), WebKitGTK elsewhere when built with it (TAL_WEBKITGTK), otherwise a link that
// only says that the program has no web engine.
std::shared_ptr<Browser> Browser::builtin() {
    std::vector<std::shared_ptr<Browser>> links;

#if defined(TAL_WEBVIEW2)
    links.push_back(webview2());
#elif defined(TAL_WEBKITGTK)
    links.push_back(webkitgtk());
#else
    links.push_back(std::make_shared<Unshown>());
#endif

    return std::make_shared<Browsers>(std::move(links), "tal");
}

// The adapter on tal-render-gtk beside our own program, called "gtk": WebKitGTK 6 on a private
// Broadway display, held to `limits` and to 1 GiB of memory.
std::shared_ptr<Browser> webkitgtk(Limits limits, Port<Processes> processes) {
    Command program;

    program.program = beside_us("tal-render-gtk");
    program.memory = std::uint64_t{1} << 30;

    return std::make_shared<Showing>(std::move(program), limits, std::move(processes), "gtk");
}

// The adapter on tal-render-webview2 beside our own program, called "webview2", held to `limits`
// and to 1 GiB of memory.
std::shared_ptr<Browser> webview2(Limits limits, Port<Processes> processes) {
    Command program;

    program.program = beside_us("tal-render-webview2");
    program.memory = std::uint64_t{1} << 30;

    return std::make_shared<Showing>(std::move(program), limits, std::move(processes), "webview2");
}

// The letters of the page `page`, which a document gives only when it knows them: by default it
// throws `Trouble` unsupported.
Task<std::vector<Letter>> Document::letters(std::size_t page) {
    (void)page;

    throw Trouble{Kind::unsupported, "The document gives no letters."};

    co_return std::vector<Letter>{};
}

// The renderers built into tal, as a chain called "tal": PDFium when tal is built with it
// (TAL_PDFIUM), otherwise a link that takes PDF only to say that the program has no engine for it.
std::shared_ptr<Renderer> Renderer::builtin() {
    std::vector<std::shared_ptr<Renderer>> links;

#ifdef TAL_PDFIUM
    links.push_back(pdfium());
#else
    links.push_back(std::make_shared<Unbuilt>());
#endif

    return std::make_shared<Renderers>(std::move(links), "tal");
}

// The adapter on tal-render-pdfium beside our own program, called "pdfium", for PDF (its header
// within the first 1024 bytes, as readers of PDF accept it), held to `limits` and to 1 GiB of
// memory. Where the program is missing (tal built without TAL_PDFIUM), its engine is not there.
std::shared_ptr<Renderer> pdfium(Limits limits, Port<Processes> processes) {
    Command program;

    program.program = beside_us("tal-render-pdfium");
    program.memory = std::uint64_t{1} << 30;

    return std::make_shared<Rendering>(std::move(program), pdf_head, limits, std::move(processes), "pdfium");
}

// A scripted renderer whose documents have the pages `given`.
ScriptedRenderer::ScriptedRenderer(std::vector<Page> given) : pages(std::move(given)) {}

// Whether it takes the document: any.
bool ScriptedRenderer::takes(std::span<const std::byte>) const { return true; }

// A document of the scripted pages and their letters, whatever `from` holds, counted in `opening`;
// the documents are locked by `password` when it is not empty. Throws `Trouble` denied for another
// password than that.
Task<std::shared_ptr<Document>> ScriptedRenderer::opened(std::shared_ptr<meta::Reader>, std::string given) {
    ++opening;

    if (given != password) throw Trouble{Kind::denied, rendering::locked_said(given.empty())};

    co_return std::make_shared<Played>(pages, letters);
}

// A view of `address` at `size`, kept in `addresses` and `ways`. Throws `Trouble` other for a
// size of no pixels or over the ceiling.
Task<std::shared_ptr<Browsed>> ScriptedBrowser::open(std::string address, Browsing how, media::Size size) {
    check_size(size);

    if (failing) throw *failing;

    addresses.push_back(address);
    ways.push_back(how);

    auto made = std::make_shared<Shown>(*this, std::move(address), size);

    views_.push_back(made);

    co_return made;
}

// The last view opened, still open, told a change: `title`, `address`, whether it is `loading` and
// can go `back` and `forward`. Nothing when there is none.
void ScriptedBrowser::tell_changed(std::string title, std::string address, bool loading, bool back, bool forward) {
    if (const auto view = last()) {
        rendering::Changed told;

        told.title = std::move(title);
        told.address = std::move(address);
        told.loading = loading;
        told.back = back;
        told.forward = forward;
        std::static_pointer_cast<Shown>(view)->watched->take_change(told);
    }
}

// The last view opened, still open, told that it refused something.
void ScriptedBrowser::tell_refused(Refusal refusal) {
    if (const auto view = last()) std::static_pointer_cast<Shown>(view)->watched->take_refusal(std::move(refusal));
}

// The last view opened, still open, told that it is lost.
void ScriptedBrowser::tell_lost() {
    if (const auto view = last()) std::static_pointer_cast<Shown>(view)->watched->mark_lost();
}

// The last view opened, if it is still open.
std::shared_ptr<Browsed> ScriptedBrowser::last() const { return views_.empty() ? nullptr : views_.back().lock(); }

}
