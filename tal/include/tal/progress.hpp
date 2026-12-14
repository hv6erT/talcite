#pragma once

#include <atomic>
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

class Pause {
public:
    Pause() = default;

    Pause(const Pause&) = delete;
    Pause& operator=(const Pause&) = delete;

    void hold();

    void release();

    [[nodiscard]] bool held() const;

    [[nodiscard]] bool rested(const std::atomic<bool>* stopped) const;

private:
    mutable std::mutex guard_;
    mutable std::condition_variable woken_;
    bool held_ = false;
};

}
