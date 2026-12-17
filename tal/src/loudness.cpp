#include "checking.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <optional>
#include <span>
#include <vector>

// Loudness as ITU-R BS.1770-4 and EBU R128 measure it. Each channel goes through the K filter (a
// high shelf for the head, then a high pass), the squares of the filtered samples are summed in
// quarters of 100 ms, and every four quarters in a row make a block of 400 ms, so blocks overlap
// by three quarters. A block's energy is the mean square of its channels, each weighted (1, or
// 1.41 for the surround ones, 0 for LFE), and its loudness -0.691 + 10 lg of the energy in LUFS.
// Integrated loudness gates the blocks twice: away goes what is not over -70 LUFS, then what is not
// over 10 LU below the loudness of the rest; what is left is averaged by energy.
//
// For an album, blocks of all its tracks are gated together. Keeping every block of every track
// would be heavy, so the measure keeps a histogram of block loudness in steps of 0.1 LU from -70 to
// +5 LUFS, and an album is gated over the summed histograms with each bin's energy taken at its
// middle; that is off by less than 0.05 LU. The integrated loudness of one track comes from its
// blocks exactly.
namespace tal::meta {

namespace checking {

namespace {

constexpr double floor_lufs = -70.0;
constexpr double ceiling_lufs = 5.0;
constexpr double step_lu = 0.1;
constexpr std::size_t bins = 750;
constexpr double offset = -0.691;

// The loudness of a block of energy `energy`.
[[nodiscard]] double lufs_of(double energy) { return offset + 10.0 * std::log10(energy); }

// The energy of a block of loudness `lufs`.
[[nodiscard]] double energy_of(double lufs) { return std::pow(10.0, (lufs - offset) / 10.0); }

// The weight of channel `which` of `count` in FLAC's order: 3 to 8 channels have front left, right,
// centre, then for 4 and 5 the back pair, for 6 LFE and the back pair, for 7 LFE, back centre and
// the side pair, for 8 LFE, the back pair and the side pair. The surround channels weigh 1.41
// (+1.5 dB) and LFE nothing.
[[nodiscard]] double weight_of(std::uint16_t which, std::uint16_t count) {
    if (count >= 6 && which == 3) return 0.0;

    if ((count == 4 && which >= 2) || (count == 5 && which >= 3) || (count >= 6 && which >= 4)) return 1.41;

    return 1.0;
}


// The bin of the histogram for a block of loudness `lufs`.
[[nodiscard]] std::size_t bin_of(double lufs) {
    const double place = std::floor((std::min(lufs, ceiling_lufs) - floor_lufs) / step_lu);

    return static_cast<std::size_t>(std::clamp(place, 0.0, static_cast<double>(bins - 1)));
}

// The integrated loudness of blocks of `energies`, all already over the absolute gate: their mean
// energy sets the relative gate 10 LU lower, and the blocks over it are averaged. None without
// blocks.
[[nodiscard]] std::optional<double> gated(std::span<const double> energies) {
    if (energies.empty()) return std::nullopt;

    double sum = 0;

    for (const double one : energies) sum += one;

    const double gate = sum / static_cast<double>(energies.size()) / 10.0;
    double kept = 0;
    std::size_t count = 0;

    for (const double one : energies) {
        if (one <= gate) continue;

        kept += one;
        ++count;
    }

    if (count == 0) return std::nullopt;

    return lufs_of(kept / static_cast<double>(count));
}

}

// A measure of sound of `rate` and `channels`, with the K filter's coefficients for that rate
// (as libebur128 derives them from the filters of BS.1770 given for 48 kHz).
Meter::Meter(std::uint32_t rate, std::uint16_t channels) : filters_(channels), squares_(channels, 0.0), per_quarter_((rate + 5) / 10) {
    for (std::uint16_t one = 0; one < channels; ++one) weights_.push_back(weight_of(one, channels));

    const double shelf = std::tan(std::numbers::pi * 1681.974450955533 / rate);
    const double quality = 0.7071752369554196;
    const double high = std::pow(10.0, 3.999843853973347 / 20.0);
    const double band = std::pow(high, 0.4996667741545416);
    const double whole = 1.0 + shelf / quality + shelf * shelf;

    pre_b_[0] = (high + band * shelf / quality + shelf * shelf) / whole;
    pre_b_[1] = 2.0 * (shelf * shelf - high) / whole;
    pre_b_[2] = (high - band * shelf / quality + shelf * shelf) / whole;
    pre_a_[1] = 2.0 * (shelf * shelf - 1.0) / whole;
    pre_a_[2] = (1.0 - shelf / quality + shelf * shelf) / whole;

    const double pass = std::tan(std::numbers::pi * 38.13547087602444 / rate);
    const double damping = 0.5003270373238773;
    const double under = 1.0 + pass / damping + pass * pass;

    high_a_[1] = 2.0 * (pass * pass - 1.0) / under;
    high_a_[2] = (1.0 - pass / damping + pass * pass) / under;
}

// The first `count` samples of each of `channels`, of `depth` bits: the peak, the filtered squares
// and the blocks that the finished quarters complete.
void Meter::feed(std::span<const std::vector<std::int64_t>> channels, std::size_t count, std::uint16_t depth) {
    const double scale = 1.0 / static_cast<double>(std::uint64_t{1} << (depth - 1));

    for (std::size_t at = 0; at < count; ++at) {
        for (std::size_t which = 0; which < filters_.size(); ++which) {
            const double x = static_cast<double>(channels[which][at]) * scale;

            peak_ = std::max(peak_, std::abs(x));

            if (weights_[which] == 0.0) continue;

            Filter& state = filters_[which];
            const double y = pre_b_[0] * x + pre_b_[1] * state.x1 + pre_b_[2] * state.x2 - pre_a_[1] * state.y1 - pre_a_[2] * state.y2;
            const double z = y - 2.0 * state.y1 + state.y2 - high_a_[1] * state.z1 - high_a_[2] * state.z2;

            state.x2 = state.x1;
            state.x1 = x;
            state.y2 = state.y1;
            state.y1 = y;
            state.z2 = state.z1;
            state.z1 = z;
            squares_[which] += z * z;
        }

        if (++filled_ < per_quarter_) continue;

        double quarter = 0;

        for (std::size_t which = 0; which < squares_.size(); ++which) {
            quarter += weights_[which] * squares_[which];
            squares_[which] = 0;
        }

        filled_ = 0;
        quarters_.push_back(quarter);

        if (quarters_.size() > 4) quarters_.erase(quarters_.begin());

        if (quarters_.size() < 4) continue;

        const double energy = (quarters_[0] + quarters_[1] + quarters_[2] + quarters_[3]) / static_cast<double>(4 * per_quarter_);

        if (energy > 0 && lufs_of(energy) > floor_lufs) energies_.push_back(energy);
    }
}

// The loudness measured so far: integrated from the blocks, the sample peak (1 is full scale) and
// the histogram of the blocks.
Loudness Meter::done() const {
    Loudness made;

    made.integrated = gated(energies_);
    made.peak = peak_;
    made.histogram.assign(bins, 0);

    for (const double one : energies_) ++made.histogram[bin_of(lufs_of(one))];

    return made;
}

}

// The loudness of `parts` played one after another, as an album: the histograms summed and gated
// with each bin at its middle, the highest peak.
Loudness together(std::span<const Loudness> parts) {
    Loudness made;

    made.histogram.assign(checking::bins, 0);

    for (const Loudness& one : parts) {
        made.peak = std::max(made.peak, one.peak);

        for (std::size_t bin = 0; bin < std::min(one.histogram.size(), checking::bins); ++bin) made.histogram[bin] += one.histogram[bin];
    }

    double sum = 0;
    std::uint64_t count = 0;

    for (std::size_t bin = 0; bin < checking::bins; ++bin) {
        sum += static_cast<double>(made.histogram[bin]) * checking::energy_of(checking::floor_lufs + (static_cast<double>(bin) + 0.5) * checking::step_lu);
        count += made.histogram[bin];
    }

    if (count == 0) return made;

    const double gate = sum / static_cast<double>(count) / 10.0;
    double kept = 0;
    std::uint64_t taken = 0;

    for (std::size_t bin = 0; bin < checking::bins; ++bin) {
        const double energy = checking::energy_of(checking::floor_lufs + (static_cast<double>(bin) + 0.5) * checking::step_lu);

        if (energy <= gate) continue;

        kept += static_cast<double>(made.histogram[bin]) * energy;
        taken += made.histogram[bin];
    }

    if (taken > 0) made.integrated = checking::lufs_of(kept / static_cast<double>(taken));

    return made;
}

}
