#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace tal {

[[nodiscard]] std::string placed_said(std::size_t line, std::size_t column, std::string_view why);

}
