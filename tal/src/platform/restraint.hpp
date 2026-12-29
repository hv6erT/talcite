#pragma once

#include <chrono>
#include <cstdint>
#include <set>
#include <utility>
#include <vector>

#include "tal/process.hpp"

namespace tal::platform {

[[nodiscard]] std::vector<int> spread_over(const std::vector<std::vector<int>>& cores, unsigned many, unsigned skipped = 0);

struct Sample {
    std::chrono::nanoseconds computed{0};
    std::uint64_t memory = 0;
};

class Meter {
public:
    void add(const Sample& sample);

    [[nodiscard]] const Consumption& whole() const { return whole_; }

private:
    Consumption whole_;
    std::chrono::nanoseconds last_{0};
    std::chrono::nanoseconds lost_{0};
};

#ifdef _WIN32

[[nodiscard]] Consumption consumed_by(void* job);

class Restraint {
public:
    Restraint() = default;

    ~Restraint();

    Restraint(const Restraint&) = delete;
    Restraint& operator=(const Restraint&) = delete;

    void hold(void* process, void* job);

    void release();

    void allow(void* process, void* job, const Allowance& allowance);

private:
    std::vector<void*> suspended_;
    bool held_ = false;
    Allowance allowance_;
};

#else

[[nodiscard]] Sample sampled(std::int64_t leader);

class Restraint {
public:
    Restraint() = default;

    Restraint(const Restraint&) = delete;
    Restraint& operator=(const Restraint&) = delete;

    void hold(std::int64_t leader);

    void release(std::int64_t leader);

    void allow(std::int64_t leader, const Allowance& allowance);

private:
    std::vector<std::pair<std::int64_t, std::uint64_t>> stopped_;
    bool held_ = false;
    Allowance allowance_;
};

#endif

}
