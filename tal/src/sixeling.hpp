#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <string_view>

#include "tal/geometry.hpp"
#include "tal/pixels.hpp"

namespace tal::sixeling {

[[nodiscard]] std::string sixel(const media::Pixels& one, std::size_t still, std::size_t colors = 256);

struct Cutting {
    std::string said;
    int row = 0;
};

[[nodiscard]] bool divisible(std::string_view whole, Size room, Size cell);

[[nodiscard]] Cutting cut_out(std::string_view whole, Size room, Size cell, Area part, std::span<const char> seen, Area screen);

}
