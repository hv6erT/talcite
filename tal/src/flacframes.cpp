#include "checking.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

// FLAC frames decoded to samples (RFC 9639), for checking a file whole: a frame is its header
// (sync, block size, rate, channels, depth and the number of the frame or of its first sample,
// guarded by CRC-8), a subframe for each channel and CRC-16 of the whole frame. A subframe is a
// constant, the samples verbatim, or a prediction from the samples before (fixed polynomials of
// order 0 to 4, or LPC up to order 32) with a residual coded in Rice partitions. Stereo may be
// stored as left and side, side and right, or mid and side; the side channel then has one bit
// more. Samples are 64-bit, because the side of 32-bit sound has 33 bits.
//
// A frame that does not fit the stream (another rate, depth or number of channels than STREAMINFO
// says) is broken, as is one whose checksums disagree. One that runs past the bytes given is cut,
// and the caller decides whether more bytes would complete it.
namespace tal::meta::checking {

namespace {

constexpr std::array<std::uint32_t, 12> rates{0, 88200, 176400, 192000, 8000, 16000, 22050, 24000, 32000, 44100, 48000, 96000};

constexpr std::array<std::uint16_t, 8> depths{0, 8, 12, 0, 16, 20, 24, 32};

// The bits of a frame, most significant first. Reading past the end gives zeros and marks the
// reader `over`, which the decoder turns into a cut frame.
class Bits {
public:
    explicit Bits(std::span<const std::byte> bytes) : bytes_(bytes) {}

    // Whether a read went past the end.
    [[nodiscard]] bool over() const { return over_; }

    // The position in whole bytes (after `align`, exact).
    [[nodiscard]] std::size_t byte() const { return at_ / 8; }

    // The next `much` bits (at most 56) as an unsigned number.
    std::uint64_t read(unsigned much) {
        if (much == 0) return 0;

        if (at_ + much > bytes_.size() * 8) {
            over_ = true;
            at_ = bytes_.size() * 8;

            return 0;
        }

        const std::uint64_t word = loaded() << (at_ % 8);

        at_ += much;

        return word >> (64 - much);
    }

    // The next `much` bits (at most 56) as a two's complement number.
    std::int64_t read_signed(unsigned much) {
        if (much == 0) return 0;

        const std::uint64_t raw = read(much);
        const std::uint64_t sign = std::uint64_t{1} << (much - 1);

        return static_cast<std::int64_t>(raw ^ sign) - static_cast<std::int64_t>(sign);
    }

    // The number of zero bits before the next one bit, which is consumed too.
    [[nodiscard]] std::uint64_t unary() {
        std::uint64_t made = 0;

        while (true) {
            if (at_ >= bytes_.size() * 8) {
                over_ = true;

                return made;
            }

            const unsigned offset = static_cast<unsigned>(at_ % 8);
            const unsigned valid = 64 - offset;
            const std::uint64_t word = loaded() << offset;
            const unsigned zeros = static_cast<unsigned>(std::countl_zero(word));

            // Past the end `loaded` gives zeros, so a one bit found is within the bytes.
            if (zeros < valid) {
                at_ += zeros + 1;

                return made + zeros;
            }

            const std::size_t passed = std::min<std::size_t>(valid, bytes_.size() * 8 - at_);

            made += passed;
            at_ += passed;
        }
    }

    // Skips to the next whole byte.
    void align() { at_ = (at_ + 7) / 8 * 8; }

private:
    // The eight bytes from the byte of the position, zeros past the end.
    [[nodiscard]] std::uint64_t loaded() const {
        const std::size_t from = at_ / 8;
        std::uint64_t made = 0;

        if (from + 8 <= bytes_.size()) {
            for (std::size_t one = 0; one < 8; ++one) made = (made << 8) | std::to_integer<std::uint64_t>(bytes_[from + one]);

            return made;
        }

        for (std::size_t one = 0; one < 8; ++one) made = (made << 8) | (from + one < bytes_.size() ? std::to_integer<std::uint64_t>(bytes_[from + one]) : 0);

        return made;
    }

    std::span<const std::byte> bytes_;
    std::size_t at_ = 0;
    bool over_ = false;
};

// What a frame header says.
struct Head {
    std::size_t block = 0;
    unsigned assignment = 0;
    std::size_t length = 0;
};

enum class Read : std::uint8_t { whole, broken, cut };

// The header of the frame at the start of `bits`, checked against the stream's `format` and by its
// CRC-8.
[[nodiscard]] Read headed(Bits& bits, std::span<const std::byte> bytes, const Format& format, Head& head) {
    if (bits.read(15) != 0x7FFC) return bits.over() ? Read::cut : Read::broken;

    (void)bits.read(1);

    const auto block_code = static_cast<unsigned>(bits.read(4));
    const auto rate_code = static_cast<unsigned>(bits.read(4));
    const auto assignment = static_cast<unsigned>(bits.read(4));
    const auto depth_code = static_cast<unsigned>(bits.read(3));

    if (bits.read(1) != 0) return Read::broken;

    // The coded number, UTF-8 style up to seven bytes: only its form matters here.
    const auto lead = static_cast<unsigned>(bits.read(8));
    const unsigned ones = static_cast<unsigned>(std::countl_one(static_cast<std::uint8_t>(lead)));

    if (ones == 1 || ones > 7) return Read::broken;

    for (unsigned more = 1; more < ones; ++more) {
        if (bits.read(2) != 2) return bits.over() ? Read::cut : Read::broken;

        (void)bits.read(6);
    }

    if (block_code == 0) return Read::broken;

    if (block_code == 1) head.block = 192;
    else if (block_code <= 5) head.block = std::size_t{576} << (block_code - 2);
    else if (block_code == 6) head.block = bits.read(8) + 1;
    else if (block_code == 7) head.block = bits.read(16) + 1;
    else head.block = std::size_t{256} << (block_code - 8);

    std::uint32_t rate = format.rate;

    if (rate_code >= 1 && rate_code <= 11) rate = rates[rate_code];
    else if (rate_code == 12) rate = static_cast<std::uint32_t>(bits.read(8) * 1000);
    else if (rate_code == 13) rate = static_cast<std::uint32_t>(bits.read(16));
    else if (rate_code == 14) rate = static_cast<std::uint32_t>(bits.read(16) * 10);
    else if (rate_code == 15) return Read::broken;

    if (bits.over()) return Read::cut;

    const std::uint16_t depth = depth_code == 0 ? format.depth : depths[depth_code];
    const std::uint16_t channels = assignment <= 7 ? static_cast<std::uint16_t>(assignment + 1) : assignment <= 10 ? 2 : 0;

    if (rate != format.rate || depth != format.depth || depth == 0 || channels != format.channels) return Read::broken;

    const std::size_t length = bits.byte();
    const auto crc = static_cast<std::uint8_t>(bits.read(8));

    if (bits.over()) return Read::cut;

    if (crc8(bytes.first(length)) != crc) return Read::broken;

    head.assignment = assignment;
    head.length = length + 1;

    return Read::whole;
}

// The residual of a subframe after `order` warm-up samples, into `samples` from `order` on.
[[nodiscard]] Read residual(Bits& bits, std::size_t order, std::vector<std::int64_t>& samples) {
    const std::size_t block = samples.size();
    const auto method = static_cast<unsigned>(bits.read(2));

    if (method > 1) return Read::broken;

    const unsigned wide = method == 0 ? 4 : 5;
    const unsigned escape = method == 0 ? 15 : 31;
    const auto split = static_cast<unsigned>(bits.read(4));
    const std::size_t per = block >> split;

    if ((per << split) != block || per < order) return Read::broken;

    std::size_t at = order;

    for (std::size_t part = 0; part < (std::size_t{1} << split); ++part) {
        const std::size_t count = per - (part == 0 ? order : 0);
        const auto parameter = static_cast<unsigned>(bits.read(wide));

        if (parameter == escape) {
            const auto raw = static_cast<unsigned>(bits.read(5));

            for (std::size_t one = 0; one < count; ++one) samples[at++] = bits.read_signed(raw);
        } else {
            for (std::size_t one = 0; one < count; ++one) {
                const std::uint64_t high = bits.unary();

                if (high > (std::uint64_t{1} << 32)) return Read::broken;

                const std::uint64_t folded = (high << parameter) | bits.read(parameter);

                samples[at++] = static_cast<std::int64_t>(folded >> 1) ^ -static_cast<std::int64_t>(folded & 1u);
            }
        }

        if (bits.over()) return Read::cut;
    }

    return Read::whole;
}

// One subframe of `depth` bits into `samples` (sized to the block).
[[nodiscard]] Read subframe(Bits& bits, unsigned depth, std::vector<std::int64_t>& samples) {
    if (bits.read(1) != 0) return bits.over() ? Read::cut : Read::broken;

    const auto type = static_cast<unsigned>(bits.read(6));
    unsigned wasted = 0;

    if (bits.read(1) != 0) wasted = static_cast<unsigned>(std::min<std::uint64_t>(bits.unary() + 1, 64));

    if (bits.over()) return Read::cut;

    if (wasted >= depth) return Read::broken;

    const unsigned bits_each = depth - wasted;
    const std::size_t block = samples.size();

    if (type == 0) {
        const std::int64_t value = bits.read_signed(bits_each);

        std::fill(samples.begin(), samples.end(), value);
    } else if (type == 1) {
        for (std::int64_t& one : samples) one = bits.read_signed(bits_each);
    } else if (type >= 8 && type <= 12) {
        const std::size_t order = type - 8;

        if (order > block) return Read::broken;

        for (std::size_t one = 0; one < order; ++one) samples[one] = bits.read_signed(bits_each);

        if (const Read read = residual(bits, order, samples); read != Read::whole) return read;

        for (std::size_t at = order; at < block; ++at) {
            const std::int64_t* before = samples.data() + at;

            switch (order) {
                case 1: samples[at] += before[-1]; break;
                case 2: samples[at] += 2 * before[-1] - before[-2]; break;
                case 3: samples[at] += 3 * before[-1] - 3 * before[-2] + before[-3]; break;
                case 4: samples[at] += 4 * before[-1] - 6 * before[-2] + 4 * before[-3] - before[-4]; break;
                default: break;
            }
        }
    } else if (type >= 32) {
        const std::size_t order = type - 31;

        if (order > block) return Read::broken;

        for (std::size_t one = 0; one < order; ++one) samples[one] = bits.read_signed(bits_each);

        const auto precision = static_cast<unsigned>(bits.read(4)) + 1;
        const std::int64_t shift = bits.read_signed(5);

        if (bits.over()) return Read::cut;

        if (precision == 16 || shift < 0) return Read::broken;

        std::array<std::int64_t, 32> coefficients{};

        for (std::size_t one = 0; one < order; ++one) coefficients[one] = bits.read_signed(precision);

        if (const Read read = residual(bits, order, samples); read != Read::whole) return read;

        for (std::size_t at = order; at < block; ++at) {
            std::int64_t sum = 0;

            for (std::size_t one = 0; one < order; ++one) sum += coefficients[one] * samples[at - 1 - one];

            samples[at] += sum >> shift;
        }
    } else {
        return Read::broken;
    }

    if (bits.over()) return Read::cut;

    if (wasted > 0)
        for (std::int64_t& one : samples) one = static_cast<std::int64_t>(static_cast<std::uint64_t>(one) << wasted);

    return Read::whole;
}

}

// A decoder of frames of a stream of `format`.
FlacFrames::FlacFrames(Format format) : format_(format), channels_(format.channels) {}

// The frame at the start of `bytes`, its samples left in `channels` when it is whole.
Frame FlacFrames::decoded(std::span<const std::byte> bytes) {
    Frame made;
    Bits bits{bytes};
    Head head;
    const Read read = headed(bits, bytes, format_, head);

    if (read != Read::whole) {
        made.state = read == Read::cut ? Frame::State::cut : Frame::State::broken;

        return made;
    }

    for (std::uint16_t channel = 0; channel < format_.channels; ++channel) {
        const bool side = (head.assignment == 8 && channel == 1) || (head.assignment == 9 && channel == 0) || (head.assignment == 10 && channel == 1);
        std::vector<std::int64_t>& samples = channels_[channel];

        samples.resize(head.block);

        const Read one = subframe(bits, format_.depth + (side ? 1u : 0u), samples);

        if (one != Read::whole) {
            made.state = one == Read::cut ? Frame::State::cut : Frame::State::broken;

            return made;
        }
    }

    bits.align();

    const std::size_t length = bits.byte();
    const auto crc = static_cast<std::uint16_t>(bits.read(16));

    if (bits.over()) {
        made.state = Frame::State::cut;

        return made;
    }

    if (crc16(bytes.first(length), 0) != crc) return made;

    if (head.assignment >= 8) {
        std::vector<std::int64_t>& first = channels_[0];
        std::vector<std::int64_t>& second = channels_[1];

        for (std::size_t at = 0; at < head.block; ++at) {
            if (head.assignment == 8) {
                second[at] = first[at] - second[at];
            } else if (head.assignment == 9) {
                first[at] += second[at];
            } else {
                const std::int64_t side = second[at];
                const std::int64_t mid = static_cast<std::int64_t>(static_cast<std::uint64_t>(first[at]) << 1) | (side & 1);

                first[at] = (mid + side) >> 1;
                second[at] = (mid - side) >> 1;
            }
        }
    }

    made.state = Frame::State::whole;
    made.length = length + 2;
    made.samples = head.block;

    return made;
}

// Whether `bytes` start with a frame header of this stream whose CRC-8 agrees: where decoding
// picks up after damage.
bool FlacFrames::heads(std::span<const std::byte> bytes) const {
    Bits bits{bytes};
    Head head;

    return headed(bits, bytes, format_, head) == Read::whole;
}

}
