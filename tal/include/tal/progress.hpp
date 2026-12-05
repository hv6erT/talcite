#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace tal {

class Progress {
public:
    Progress() = default;

    Progress(const Progress&) = delete;
    Progress& operator=(const Progress&) = delete;

    [[nodiscard]] std::uint64_t done() const { return done_.load(); }

    [[nodiscard]] std::uint64_t total() const { return total_.load(); }

    void add(std::uint64_t much) { done_.fetch_add(much); }

    void expect(std::uint64_t total) { total_.store(total); }

private:
    std::atomic<std::uint64_t> done_{0};
    std::atomic<std::uint64_t> total_{0};
};

// A pause of long work, held from another thread by whoever runs the work: the work rests at its
// next piece while the pause is held and goes on once it is released. Work cancelled while it
// rests stops resting within a twentieth of a second.
class Pause {
public:
    Pause() = default;

    Pause(const Pause&) = delete;
    Pause& operator=(const Pause&) = delete;

    // Holds the pause: the work rests at its next piece.
    void hold() {
        const std::lock_guard<std::mutex> kept{guard_};

        held_ = true;
    }

    // Releases the pause: the work resting goes on.
    void release() {
        {
            const std::lock_guard<std::mutex> kept{guard_};

            held_ = false;
        }

        woken_.notify_all();
    }

    // Whether the pause is held.
    [[nodiscard]] bool held() const {
        const std::lock_guard<std::mutex> kept{guard_};

        return held_;
    }

    // Rests while the pause is held: true once it is released, false when `stopped` comes true
    // (the work was cancelled).
    [[nodiscard]] bool rested(const std::atomic<bool>* stopped) const {
        using namespace std::chrono_literals;

        std::unique_lock<std::mutex> kept{guard_};

        while (held_) {
            if (stopped != nullptr && stopped->load()) return false;

            (void)woken_.wait_for(kept, 50ms);
        }

        return stopped == nullptr || !stopped->load();
    }

private:
    mutable std::mutex guard_;
    mutable std::condition_variable woken_;
    bool held_ = false;
};

}
