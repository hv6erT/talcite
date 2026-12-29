#pragma once

#include <string>

#include "tal/log.hpp"

namespace tal::logging {

[[nodiscard]] std::string_view word_of(Level level);

[[nodiscard]] std::string line_of(const LogEntry& entry);

}
