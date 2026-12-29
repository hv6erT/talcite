#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "tal/path.hpp"
#include "tal/port.hpp"

namespace tal {

enum class Level { debug, info, warning, error };

struct LogEntry {
    std::chrono::system_clock::time_point time;
    Level level = Level::info;
    std::string said;
};

class Logging : public Adapter {
public:
    static constexpr std::string_view kind = "logging";

    virtual void write(const LogEntry& entry) = 0;
};

void log(Level level, std::string_view said);

[[nodiscard]] std::vector<LogEntry> recent();

void set_logging(std::shared_ptr<Logging> to);

[[nodiscard]] std::shared_ptr<Logging> logging_into(Path file, Level least = Level::info, std::uint64_t most = 1024 * 1024);

namespace detail {

void report_unhandled(std::string_view said);

void tolerate(int change);

[[nodiscard]] std::uint64_t unhandled_count();

}

}
