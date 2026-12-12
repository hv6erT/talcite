#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <numbers>
#include <string_view>
#include <vector>

#include "tal/bytes.hpp"
#include "tal/executor.hpp"
#include "tal/fourier.hpp"
#include "tal/fs.hpp"
#include "tal/meta.hpp"
#include "tal/path.hpp"
#include "tal/task.hpp"
#include "tal/trouble.hpp"

#include "tal/testing.hpp"

#include "sounds_of.hpp"

// The fast Fourier transform against the transform by its definition, forward and back, of real
// samples and the Hann window; then what the sound of FLAC is like in windows of it: white noise
// whole to 22 kHz (its level that of its variance: 6σ²/N in a bin of the Hann window, σ² = a²/3
// of noise even in ±a), the same through MP3 at 64 kb/s (a wall near 17 kHz), 16 bits written as 24
// and 44.1 kHz resampled to 96, made by ffmpeg; leaps to shares of the file (none past the last
// frame header), a frame spoiled on the way, a file on a disk and what is not FLAC.
namespace {

namespace meta = tal::meta;
namespace fourier = tal::fourier;

using tal::Bytes;

// The bytes of a file kept as text.
[[nodiscard]] Bytes bytes_of(std::string_view text) {
    Bytes made(text.size());

    for (std::size_t at = 0; at < text.size(); ++at) made[at] = static_cast<std::byte>(text[at]);

    return made;
}

// The transform of `values` by its definition: X_k = Σ x_n e^(−2πi kn/N).
[[nodiscard]] std::vector<std::complex<double>> by_definition(const std::vector<std::complex<double>>& values) {
    const std::size_t size = values.size();
    std::vector<std::complex<double>> made(size);

    for (std::size_t k = 0; k < size; ++k)
        for (std::size_t n = 0; n < size; ++n) made[k] += values[n] * std::polar(1.0, -2.0 * std::numbers::pi * static_cast<double>(k * n) / static_cast<double>(size));

    return made;
}

// Values that look random, the same every time.
[[nodiscard]] std::vector<double> scattered(std::size_t size, std::uint32_t seed) {
    std::vector<double> made(size);

    for (double& one : made) {
        seed = seed * 1664525u + 1013904223u;
        one = static_cast<double>(seed >> 8) / static_cast<double>(1u << 24) - 0.5;
    }

    return made;
}

// The spectra of `given` listened to in three windows of 100 ms, at its start, 0.3 and 0.6 of it
// (each a block of 4608 samples, the next one after the share).
[[nodiscard]] meta::Spectra listened(const Bytes& given) {
    tal::Loop loop;
    meta::Held from{given};

    return tal::wait(loop, meta::spectra(from, meta::Listening{{0.0, 0.3, 0.6}, std::chrono::milliseconds{100}, 4096}));
}

// The mean power of the bins of `spectra` from `low` to `high` hertz, in dB (the mean taken of the
// power, not of the decibels).
[[nodiscard]] double band(const meta::Spectra& spectra, double low, double high) {
    double sum = 0;
    std::size_t count = 0;

    for (const std::vector<float>& frame : spectra.frames)
        for (std::size_t at = 0; at < frame.size(); ++at) {
            const double hertz = static_cast<double>(at) * spectra.rate / spectra.size;

            if (hertz < low || hertz > high) continue;

            sum += std::pow(10.0, frame[at] / 10.0);
            ++count;
        }

    return count == 0 ? -200.0 : 10.0 * std::log10(sum / static_cast<double>(count));
}

}

TRIAL("Fourier: the transform against its definition, forward and back, and sizes it does not take") {
    std::vector<std::complex<double>> impulse{1.0, 0.0, 0.0, 0.0};

    fourier::transform(impulse);

    for (const std::complex<double>& one : impulse) OUGHT(std::abs(one - std::complex<double>{1.0, 0.0}) < 1e-12);

    const std::vector<double> real = scattered(64, 7);
    const std::vector<double> imaginary = scattered(64, 11);
    std::vector<std::complex<double>> values(64);

    for (std::size_t at = 0; at < values.size(); ++at) values[at] = {real[at], imaginary[at]};

    const std::vector<std::complex<double>> expected = by_definition(values);
    std::vector<std::complex<double>> made = values;

    fourier::transform(made);

    for (std::size_t at = 0; at < made.size(); ++at) OUGHT(std::abs(made[at] - expected[at]) < 1e-9);

    fourier::transform(made, fourier::Direction::inverse);

    for (std::size_t at = 0; at < made.size(); ++at) OUGHT(std::abs(made[at] - values[at]) < 1e-12);

    std::vector<std::complex<double>> one{{2.0, 3.0}};

    fourier::transform(one);
    SAME(one.front(), (std::complex<double>{2.0, 3.0}));

    std::vector<std::complex<double>> twelve(12);

    THREW(fourier::transform(twelve));

    std::vector<std::complex<double>> none;

    THREW(fourier::transform(none));
}

TRIAL("Fourier: real samples by half a complex transform, and the Hann window") {
    for (const std::size_t size : {std::size_t{2}, std::size_t{4}, std::size_t{32}, std::size_t{1024}}) {
        const std::vector<double> samples = scattered(size, static_cast<std::uint32_t>(size));
        std::vector<std::complex<double>> whole(samples.begin(), samples.end());

        fourier::transform(whole);

        const std::vector<std::complex<double>> half = fourier::real_transformed(samples);

        SAME(half.size(), size / 2 + 1);

        for (std::size_t at = 0; at < half.size(); ++at) OUGHT(std::abs(half[at] - whole[at]) < 1e-9);
    }

    THREW((void)fourier::real_transformed(std::vector<double>(1)));
    THREW((void)fourier::real_transformed(std::vector<double>(6)));

    const std::vector<double> window = fourier::hann(4);

    SAME(window.size(), std::size_t{4});
    OUGHT(std::abs(window[0]) < 1e-15 && std::abs(window[1] - 0.5) < 1e-15 && std::abs(window[2] - 1.0) < 1e-15 && std::abs(window[3] - 0.5) < 1e-15);

    std::vector<double> sine(256);
    const std::vector<double> hann = fourier::hann(256);

    for (std::size_t at = 0; at < sine.size(); ++at) sine[at] = std::sin(2.0 * std::numbers::pi * 20.0 * static_cast<double>(at) / 256.0) * hann[at];

    const std::vector<std::complex<double>> bins = fourier::real_transformed(sine);
    std::size_t loudest = 0;

    for (std::size_t at = 0; at < bins.size(); ++at)
        if (std::abs(bins[at]) > std::abs(bins[loudest])) loudest = at;

    SAME(loudest, std::size_t{20});
    OUGHT(std::abs(bins[30]) < 1e-9 * std::abs(bins[20]));
}

TRIAL("Spectra: white noise to 22 kHz, the wall of MP3, 16 bits as 24 and 44.1 kHz as 96") {
    const meta::Spectra band = listened(bytes_of(sounds_of::band));

    SAME(band.rate, std::uint32_t{44100});
    SAME(band.depth, std::uint16_t{16});
    SAME(band.used, std::uint16_t{16});
    SAME(band.size, std::uint32_t{4096});
    SAME(band.frames.size(), std::size_t{3});

    if (band.frames.size() != 3) return;

    SAME(band.frames.front().size(), std::size_t{2049});
    OUGHT(std::abs(::band(band, 2000, 8000) - 10.0 * std::log10(6.0 * 0.006 * 0.006 / 3.0 / 4096.0)) < 3.0);
    OUGHT(std::abs(::band(band, 2000, 8000) - ::band(band, 18000, 21000)) < 3.0);

    const meta::Spectra lossy = listened(bytes_of(sounds_of::lossy));

    OUGHT(::band(lossy, 2000, 8000) - ::band(lossy, 18000, 21000) > 30.0);

    const meta::Spectra padded = listened(bytes_of(sounds_of::padded));

    SAME(padded.depth, std::uint16_t{24});
    SAME(padded.used, std::uint16_t{16});

    const meta::Spectra upsampled = listened(bytes_of(sounds_of::upsampled));

    SAME(upsampled.rate, std::uint32_t{96000});
    SAME(upsampled.used, std::uint16_t{24});
    OUGHT(!upsampled.frames.empty());
    OUGHT(::band(upsampled, 2000, 8000) - ::band(upsampled, 23000, 40000) > 20.0);
}

TRIAL("Spectra: leaps past a spoiled frame, from a disk, and not of what is not FLAC") {
    Bytes spoiled = bytes_of(sounds_of::band);

    for (std::size_t at = spoiled.size() / 2; at < spoiled.size() / 2 + 64; ++at) spoiled[at] = std::byte{0x55};

    const meta::Spectra passed = listened(spoiled);

    SAME(passed.frames.size(), std::size_t{3});

    tal::Loop loop;
    meta::Held one_window{bytes_of(sounds_of::band)};
    const meta::Spectra single = tal::wait(loop, meta::spectra(one_window, meta::Listening{{0.0}, std::chrono::milliseconds{400}, 4096}));

    SAME(single.frames.size(), std::size_t{4});

    meta::Held near_end{bytes_of(sounds_of::band)};
    const meta::Spectra late = tal::wait(loop, meta::spectra(near_end, meta::Listening{{0.9}, std::chrono::milliseconds{100}, 4096}));

    OUGHT(late.frames.empty());

    tal::defaults().set<tal::fs::Files>(std::make_shared<tal::fs::Memory>());
    tal::wait(loop, tal::fs::write(tal::Path{"/band.flac"}, bytes_of(sounds_of::band)));

    const meta::Spectra from_disk = tal::wait(loop, meta::spectra(tal::Path{"/band.flac"}, meta::Listening{}));

    tal::defaults().clear<tal::fs::Files>();

    OUGHT(!from_disk.frames.empty());

    meta::Held mp3{bytes_of(sounds_of::cbr)};
    bool unsupported = false;

    try {
        (void)tal::wait(loop, meta::spectra(mp3, meta::Listening{}));
    } catch (const tal::Trouble& trouble) {
        unsupported = trouble.kind() == tal::Kind::unsupported;
    }

    OUGHT(unsupported);
}
