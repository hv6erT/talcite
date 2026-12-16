#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include "tal/clock.hpp"
#include "tal/work.hpp"

namespace tal {

class Executor;

namespace detail {

struct Alarm;

class Chain;

[[nodiscard]] std::shared_ptr<Alarm> alarmed(Executor& where, std::chrono::milliseconds wait, Work what);

void withdraw_alarm(Alarm& which);

}

class Executor {
public:
    virtual ~Executor() = default;

    virtual void post(Work what) = 0;
};

class Loop : public Executor {
public:
    explicit Loop(Port<Clock> time = {});

    ~Loop() override;

    Loop(const Loop&) = delete;
    Loop& operator=(const Loop&) = delete;

    void post(Work what) override;

    bool turn();

    bool turn(std::chrono::steady_clock::time_point latest);

    int run();

    void pause();

    void stop(int code = 0);

    [[nodiscard]] Clock& clock() const { return *time_; }

    [[nodiscard]] std::uint64_t wake(std::chrono::steady_clock::time_point when, Work what);

    void unwake(std::uint64_t which);

    [[nodiscard]] bool idle() const;

    [[nodiscard]] std::optional<std::chrono::steady_clock::time_point> next() const;

protected:
    virtual void stir();

private:
    friend struct detail::Alarm;
    friend class detail::Chain;
    friend std::shared_ptr<detail::Alarm> detail::alarmed(Executor& where, std::chrono::milliseconds wait, Work what);
    friend void detail::withdraw_alarm(detail::Alarm& which);

    struct Life;

    [[nodiscard]] Work withdrawn(std::uint64_t which);

    void note_chain_left();

    void note_chain_returned();

    void drain();

    Port<Clock> time_;
    std::shared_ptr<Life> life_;
    mutable std::mutex guard_;
    std::condition_variable stirred_;
    std::deque<Work> ready_;
    std::multimap<std::chrono::steady_clock::time_point, std::uint64_t> due_;
    std::map<std::uint64_t, Work> timers_;
    std::uint64_t numbered_ = 0;
    std::size_t away_ = 0;
    bool stopping_ = false;
    int code_ = 0;
};

class Pool : public Executor {
public:
    explicit Pool(unsigned threads);

    ~Pool() override;

    Pool(const Pool&) = delete;
    Pool& operator=(const Pool&) = delete;

    void post(Work what) override;

    [[nodiscard]] bool idle() const;

private:
    void work();

    mutable std::mutex guard_;
    std::condition_variable stirred_;
    std::deque<Work> ready_;
    std::size_t working_ = 0;
    std::vector<std::thread> threads_;
    bool stopping_ = false;
};

[[nodiscard]] Loop& loop();

[[nodiscard]] Pool& pool();

[[nodiscard]] Pool& io();

}
