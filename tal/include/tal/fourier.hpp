#pragma once

#include <complex>
#include <cstddef>
#include <span>
#include <vector>

namespace tal::fourier {

enum class Direction { forward, inverse };

void transform(std::span<std::complex<double>> values, Direction direction = Direction::forward);

[[nodiscard]] std::vector<std::complex<double>> real_transformed(std::span<const double> samples);

[[nodiscard]] std::vector<double> hann(std::size_t size);

}
