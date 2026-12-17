#pragma once

#include <cstddef>
#include <span>

#include "tal/pixels.hpp"

namespace tal::media::gifting {

void decode_gif(std::span<const std::byte> what, const Taking& each);

}
