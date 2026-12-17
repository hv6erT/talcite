#include "tal/fourier.hpp"

#include <cmath>
#include <numbers>
#include <string>
#include <utility>

#include "tal/trouble.hpp"

// The discrete Fourier transform, fast (Cooley–Tukey, radix 2): X_k = Σ x_n e^(−2πi kn/N), and
// back with e^(+2πi kn/N) and 1/N. A real signal of N samples is transformed as a complex one of
// N/2 (the even samples the real parts, the odd the imaginary) and untangled: its spectrum is
// symmetric, so N/2 + 1 bins say all of it.
namespace tal::fourier {

namespace {

// Whether `size` is a power of two (one included).
[[nodiscard]] bool power_of_two(std::size_t size) { return size != 0 && (size & (size - 1)) == 0; }

}

// Transforms `values` in place, forward or back (`direction`, back divided by their count): their
// order reversed by bits, then butterflies of widths 2, 4 … N, the twiddle of each width stepped by
// multiplying (recomputed from the angle every 32 steps, so that rounding does not pile up). Throws
// `Trouble` (unsupported) for a count that is not a power of two; nothing to do for one value.
void transform(std::span<std::complex<double>> values, Direction direction) {
    const std::size_t size = values.size();

    if (!power_of_two(size)) throw Trouble{Kind::unsupported, "The transform takes a power of two, not " + std::to_string(size) + "."};

    for (std::size_t at = 1, mirrored = 0; at < size; ++at) {
        std::size_t bit = size >> 1;

        for (; (mirrored & bit) != 0; bit >>= 1) mirrored ^= bit;

        mirrored ^= bit;

        if (at < mirrored) std::swap(values[at], values[mirrored]);
    }

    const double sign = direction == Direction::forward ? -1.0 : 1.0;

    for (std::size_t width = 2; width <= size; width <<= 1) {
        const double angle = sign * 2.0 * std::numbers::pi / static_cast<double>(width);
        const std::complex<double> step = std::polar(1.0, angle);
        const std::size_t half = width / 2;

        for (std::size_t start = 0; start < size; start += width) {
            std::complex<double> twiddle{1.0, 0.0};

            for (std::size_t at = 0; at < half; ++at) {
                if (at % 32 == 0) twiddle = std::polar(1.0, angle * static_cast<double>(at));

                const std::complex<double> even = values[start + at];
                const std::complex<double> odd = values[start + at + half] * twiddle;

                values[start + at] = even + odd;
                values[start + at + half] = even - odd;
                twiddle *= step;
            }
        }
    }

    if (direction == Direction::inverse)
        for (std::complex<double>& one : values) one /= static_cast<double>(size);
}

// The spectrum of the real `samples` (N of them, a power of two, at least 2): bins 0 to N/2. The
// even and odd samples make a complex signal z of N/2, transformed; Z_k and the conjugate of
// Z_(N/2−k) part into the spectra E and O of the even and odd samples, and X_k = E_k + e^(−2πik/N) O_k.
// Throws `Trouble` (unsupported) for another count.
std::vector<std::complex<double>> real_transformed(std::span<const double> samples) {
    const std::size_t size = samples.size();

    if (size < 2 || !power_of_two(size)) throw Trouble{Kind::unsupported, "The transform of real samples takes a power of two from 2, not " + std::to_string(size) + "."};

    const std::size_t half = size / 2;
    std::vector<std::complex<double>> packed(half);

    for (std::size_t at = 0; at < half; ++at) packed[at] = {samples[2 * at], samples[2 * at + 1]};

    transform(packed);

    std::vector<std::complex<double>> made(half + 1);

    for (std::size_t at = 0; at <= half; ++at) {
        const std::complex<double> z = packed[at % half];
        const std::complex<double> mirrored = std::conj(packed[(half - at) % half]);
        const std::complex<double> even = (z + mirrored) / 2.0;
        const std::complex<double> odd = (z - mirrored) / std::complex<double>{0.0, 2.0};

        made[at] = even + std::polar(1.0, -2.0 * std::numbers::pi * static_cast<double>(at) / static_cast<double>(size)) * odd;
    }

    return made;
}

// The periodic Hann window of `size` samples, w_n = ½(1 − cos(2πn/size)), as spectra take it: it
// repeats with the frame, so frames one after another sum to a constant.
std::vector<double> hann(std::size_t size) {
    std::vector<double> made(size);

    for (std::size_t at = 0; at < size; ++at) made[at] = 0.5 * (1.0 - std::cos(2.0 * std::numbers::pi * static_cast<double>(at) / static_cast<double>(size)));

    return made;
}

}
