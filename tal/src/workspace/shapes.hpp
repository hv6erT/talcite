#pragma once

#include <cstddef>

#include "tal/json.hpp"
#include "tal/layouts.hpp"

namespace tal::workspace {

inline constexpr int least_wide = 24;
inline constexpr int least_high = 6;

inline constexpr std::size_t most_panes = 64;

[[nodiscard]] Shape flattened(const Shape& shape);

[[nodiscard]] json::Value written_tree(const Shape& shape);

[[nodiscard]] Shape read_tree(const json::Value& record);

}
