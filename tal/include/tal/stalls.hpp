#pragma once

#include <chrono>
#include <memory>
#include <thread>

#include "tal/executor.hpp"
#include "tal/path.hpp"

namespace tal {

class StallWatch {
public:
    StallWatch(Loop& loop, Path file, std::chrono::milliseconds patience = std::chrono::seconds{5});

    ~StallWatch();

    StallWatch(const StallWatch&) = delete;
    StallWatch& operator=(const StallWatch&) = delete;

private:
    struct Held;

    std::shared_ptr<Held> held_;
    std::thread thread_;
};

}
