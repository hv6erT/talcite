#pragma once

#include <string>
#include <string_view>

namespace tal::hex {

extern const std::string_view upper;

extern const std::string_view lower;

[[nodiscard]] int digit(char one);

void append_escaped(unsigned char one, std::string& into);

[[nodiscard]] std::string unescaped(std::string_view said);

}
