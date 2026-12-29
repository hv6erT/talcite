#include "tal/task.hpp"

#include <string>
#include <utility>

// How tasks run. A chain is one root coroutine and everything it awaits, innermost last; only one
// frame of a chain runs at a time, on the chain's executor. A chain is in one of four states:
// running, waiting (suspended at a leaf: a pending result, a timer, a move to another executor),
// doomed (cancelled while waiting: its root is being destroyed) and ended. Leaves wake a chain from
// any thread through `resume`, which posts to the executor and resumes only a chain still waiting;
// cancellation dooms a waiting chain at once and a running one at its next suspension. A doomed
// chain is destroyed from the root without resuming anything, so only destructors of its frames
// run, and the leaf awaiters withdraw themselves from what they waited for (`Leaf::bury`). Each
// leaf has its own lock, held from registering until the chain is marked waiting, so that a result
// arriving on another thread cannot resume a chain that has not suspended yet, and the destruction
// of a doomed chain waits until the awaiter that suspended it has let go of its frame.

namespace tal {

namespace detail {

// Gives the chain its root coroutine, suspended at its start, and the work to run once the chain
// ends or is destroyed.
void Chain::root(std::coroutine_handle<> root, Work gone) {
    root_ = root;
    gone_ = std::move(gone);
}

// Moves the chain to `to`. A chain that leaves a loop for another executor is away from that loop,
// its home, which then waits for it before it goes; a chain coming back home returns the loop,
// which the caller tells the loop (`note_chain_returned`) once the work that wakes the chain there
// is queued, so that the loop cannot go between.
Loop* Chain::moved(Executor& to) {
    Executor* const from = where_.exchange(&to);

    if (home_ == nullptr && from != &to)
        if (auto* const loop = dynamic_cast<Loop*>(from); loop != nullptr) {
            loop->note_chain_left();
            home_ = loop;
        }

    if (home_ != &to) return nullptr;

    return std::exchange(home_, nullptr);
}

// Tells the loop `home` that a chain away from it came back, or ended or was destroyed away.
void Chain::tell_returned(Loop& home) { home.note_chain_returned(); }

// Starts the root on the chain's executor; a chain cancelled before it ran is destroyed instead.
void Chain::start() { resume(root_); }

// Cancels the chain: a waiting one is doomed at once, a running one at its next suspension, and
// one that blocks in a call of the system is woken out of it (`heed`). What depends on the chain is
// cancelled with it, before its frames are destroyed on its executor: a branch whose wake is queued
// already would otherwise run before them, in the place of an owner that is gone.
void Chain::cancel() {
    cancelled_.store(true);

    std::vector<std::shared_ptr<Dependant>> with;

    {
        const std::lock_guard<std::mutex> kept{adopting_};

        with.swap(dependants_);
    }

    for (const std::shared_ptr<Dependant>& one : with) one->cancel();

    {
        const std::lock_guard<std::mutex> kept{heeding_};

        if (heeded_ != nullptr) heeded_->wake();
    }

    int was = waiting;

    if (state_.compare_exchange_strong(was, doomed)) doom();
}

// From now on `one` is cancelled with the chain; at once when the chain is cancelled already.
void Chain::adopt(const std::shared_ptr<Dependant>& one) {
    {
        const std::lock_guard<std::mutex> kept{adopting_};

        if (!cancelled_.load()) {
            dependants_.push_back(one);

            return;
        }
    }

    one->cancel();
}

// The chain no longer cancels `one`.
void Chain::disown(const std::shared_ptr<Dependant>& one) {
    const std::lock_guard<std::mutex> kept{adopting_};

    std::erase(dependants_, one);
}

// The chain has suspended at a leaf. Called with the leaf's lock held, before anyone can wake it.
// A cancellation that came while it ran dooms it now.
void Chain::note_suspended() {
    state_.store(waiting);

    if (!cancelled_.load()) return;

    int was = waiting;

    if (state_.compare_exchange_strong(was, doomed)) doom();
}

// Wakes the chain at `leaf` on its executor, unless it was doomed meanwhile.
void Chain::resume(std::coroutine_handle<> leaf) {
    where().post([self = shared_from_this(), leaf] {
        int was = waiting;

        if (self->state_.compare_exchange_strong(was, running)) leaf.resume();
    });
}

// The root ended on its own; whatever it held is let go, and a loop it was away from is told.
void Chain::finish() {
    state_.store(ended);

    if (gone_) std::exchange(gone_, {})();

    if (Loop* const back = std::exchange(home_, nullptr)) back->note_chain_returned();
}

// Whether the chain is over: ended, or doomed and so never to run again.
bool Chain::over() const {
    const int now = state_.load();

    return now == ended || now == doomed;
}

namespace {

// The destruction of a doomed chain, posted to its executor. Work dropped unrun (a loop destroyed
// with it still queued) destroys the chain all the same, so no frame is left behind.
struct Dooming {
    std::shared_ptr<Chain> chain;

    // Holds the chain to destroy.
    explicit Dooming(std::shared_ptr<Chain> given) : chain(std::move(given)) {}

    // Takes the chain over from a moved-from destruction.
    Dooming(Dooming&& other) noexcept : chain(std::exchange(other.chain, {})) {}

    Dooming(const Dooming&) = delete;
    Dooming& operator=(const Dooming&) = delete;
    Dooming& operator=(Dooming&&) = delete;

    // Destroys the chain if the work never ran.
    ~Dooming() {
        if (chain) chain->destroy();
    }

    // Destroys the chain now.
    void operator()() {
        if (const auto held = std::exchange(chain, {})) held->destroy();
    }
};

}

// Destroys the root on the chain's executor, which destroys every frame below it from the root
// down, without resuming any.
void Chain::doom() { where().post(Dooming{shared_from_this()}); }

// Destroys the root and lets go of what the chain held, then tells a loop it was away from; once.
void Chain::destroy() {
    if (root_) std::exchange(root_, {}).destroy();

    if (gone_) std::exchange(gone_, {})();

    if (Loop* const back = std::exchange(home_, nullptr)) back->note_chain_returned();
}

// Gives what wakes the chain out of a blocking call of the system when it is cancelled, or none
// once the call is over; a cancellation that came before is told at once.
void Chain::heed(Waking* one) {
    const std::lock_guard<std::mutex> kept{heeding_};

    heeded_ = one;

    if (heeded_ != nullptr && cancelled_.load()) heeded_->wake();
}

// Cancels the branches of a task (`all`, `first`, `within`) that goes: those still working are not
// needed. A task cancelled while it waits for them has cancelled them already (`Chain::cancel`).
Branches::~Branches() {
    for (const std::shared_ptr<Dependant>& one : held_) {
        one->cancel();
        of_->disown(one);
    }
}

// One more branch, cancelled with the task or when the task goes, whichever comes first.
void Branches::add(std::shared_ptr<Dependant> one) {
    of_->adopt(one);
    held_.push_back(std::move(one));
}

// Nobody waits for the work of a `Shared` anymore nor holds it: it is cancelled.
Claim::~Claim() { work_->cancel(); }

// The task that waited is cancelled: its claim to the work goes now, not with its frame.
void Waiter::cancel() {
    std::shared_ptr<Claim> released;
    const std::lock_guard<std::mutex> kept{guard_};

    released.swap(claim_);
}

// Wakes the chain waiting here, once: a leaf whose awaiter is gone, or that already fired, does
// nothing.
void Leaf::fire() {
    const std::lock_guard<std::mutex> kept{guard};

    if (!armed || dead) return;

    armed = false;
    chain->resume(handle);
}

// The awaiter is gone with its frame; a later result must not touch it.
void Leaf::bury() {
    const std::lock_guard<std::mutex> kept{guard};

    dead = true;
    armed = false;
}

}

// A scope whose work starts on `where`, the program's loop unless given.
Scope::Scope(Executor& where) : state_(std::make_shared<State>()), where_(&where) {}

// Cancels all the work of the scope, with the branches of each piece and what it waits for in a
// `Shared`. It does not wait: each piece is destroyed on its own executor at its next suspension,
// so the owner may go at once. A task must not destroy the scope that runs it while it runs, since
// it would go on running in its destroyed owner until it suspends. A scope that lives in the frame
// of a task goes only with that frame, later than the owner: its work must not reach for the owner.
Scope::~Scope() { cancel(); }

// Cancels all the work of the scope; the scope can take new work afterwards.
void Scope::cancel() {
    std::vector<std::shared_ptr<detail::Chain>> all;

    {
        const std::lock_guard<std::mutex> kept{state_->guard};

        for (const auto& [id, weak] : state_->chains)
            if (auto one = weak.lock()) all.push_back(std::move(one));
    }

    for (const auto& one : all) one->cancel();
}

// Whether some work of the scope has not ended yet.
bool Scope::busy() const {
    const std::lock_guard<std::mutex> kept{state_->guard};

    return !state_->chains.empty();
}

// A number for the next piece of work.
std::uint64_t Scope::State::reserved() {
    const std::lock_guard<std::mutex> kept{guard};

    return ++numbered;
}

// Keeps a piece of work, so that cancelling the scope reaches it.
void Scope::State::keep(std::uint64_t id, const std::shared_ptr<detail::Chain>& chain) {
    const std::lock_guard<std::mutex> kept{guard};

    chains.emplace(id, chain);
}

// Forgets a piece of work that ended or was destroyed.
void Scope::State::forget(std::uint64_t id) {
    const std::lock_guard<std::mutex> kept{guard};

    chains.erase(id);
}

// A failure that left a piece of work unhandled goes to the log and stops a debug build
// (`detail::report_unhandled`); cancellation is no failure.
void Scope::report_failure(const std::exception_ptr& why) {
    if (!why) return;

    try {
        std::rethrow_exception(why);
    } catch (const Cancelled&) {
    } catch (const std::exception& one) {
        detail::report_unhandled(std::string{"Unhandled failure in a task: "} + one.what());
    } catch (...) {
        detail::report_unhandled("Unhandled failure in a task.");
    }
}

}
