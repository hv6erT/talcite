#include "tal/progress.hpp"

#include <chrono>

// `Pause` is a pause of long work, held from another thread by whoever runs the work: the work rests
// at its next piece while the pause is held and goes on once it is released. Work cancelled while
// it rests stops resting within a twentieth of a second.
namespace tal {

// Holds the pause: the work rests at its next piece.
void Pause::hold() {
    const std::lock_guard<std::mutex> kept{guard_};

    held_ = true;
}

// Releases the pause: the work resting goes on.
void Pause::release() {
    {
        const std::lock_guard<std::mutex> kept{guard_};

        held_ = false;
    }

    woken_.notify_all();
}

// Whether the pause is held.
bool Pause::held() const {
    const std::lock_guard<std::mutex> kept{guard_};

    return held_;
}

// Rests while the pause is held: true once it is released, false when `stopped` comes true (the
// work was cancelled).
bool Pause::rested(const std::atomic<bool>* stopped) const {
    using namespace std::chrono_literals;

    std::unique_lock<std::mutex> kept{guard_};

    while (held_) {
        if (stopped != nullptr && stopped->load()) return false;

        (void)woken_.wait_for(kept, 50ms);
    }

    return stopped == nullptr || !stopped->load();
}

}
