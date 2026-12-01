#include "checking.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

// Checking a sound file whole, in one reading: what is read for it, the checksums, and FLAC (also
// in Ogg) and Ogg pages; MPEG audio is in `mpeg.cpp`, next to its frame headers. The file is read a
// piece at a time, never all at once, and the progress counts the bytes read.
//
// FLAC is decoded frame by frame: each frame has its CRC-16, and the samples go into MD5 the way
// libFLAC sums them (each sample little-endian in as many bytes as its depth needs, the channels
// interleaved) and into the loudness measure. That MD5 is FLAC's checksum of its format, ours and
// kept here: it guards against chance damage, not against anyone, so it is not the MD5 of
// `tal::crypto`, which only TAL_WEAK_SUMS turns on. A broken frame counts as damaged and decoding
// picks up at the next header whose CRC-8 agrees. The file is sound when no frame is damaged and
// the MD5 agrees with STREAMINFO; without the MD5 there is nothing to compare, so it is unproven.
//
// Ogg is a chain of pages, each with its CRC-32 and its number in its stream: a page whose CRC
// disagrees or that skips a number is damaged. With every page whole Vorbis and Opus are sound,
// since the pages are their reference; FLAC in Ogg is decoded besides, packet by packet, and judged
// like FLAC.
namespace tal::meta::checking {

namespace {

// The CRC tables: CRC-8 of FLAC (polynomial 0x07), CRC-16 of FLAC and MPEG (0x8005, most
// significant bit first), CRC-16 of LAME (0x8005 reflected, as 0xA001) and CRC-32 of Ogg
// (0x04C11DB7, most significant bit first).
struct Tables {
    std::array<std::uint8_t, 256> eight{};
    std::array<std::uint16_t, 256> sixteen{};
    std::array<std::uint16_t, 256> reflected{};
    std::array<std::uint32_t, 256> ogg{};

    Tables() {
        for (std::uint32_t one = 0; one < 256; ++one) {
            std::uint32_t small = one;
            std::uint32_t middle = one << 8;
            std::uint32_t mirrored = one;
            std::uint32_t large = one << 24;

            for (int bit = 0; bit < 8; ++bit) {
                small = (small & 0x80u) != 0 ? (small << 1) ^ 0x07u : small << 1;
                middle = (middle & 0x8000u) != 0 ? (middle << 1) ^ 0x8005u : middle << 1;
                mirrored = (mirrored & 1u) != 0 ? (mirrored >> 1) ^ 0xA001u : mirrored >> 1;
                large = (large & 0x80000000u) != 0 ? (large << 1) ^ 0x04C11DB7u : large << 1;
            }

            eight[one] = static_cast<std::uint8_t>(small);
            sixteen[one] = static_cast<std::uint16_t>(middle);
            reflected[one] = static_cast<std::uint16_t>(mirrored);
            ogg[one] = large;
        }
    }
};

const Tables& tables() {
    static const Tables made;

    return made;
}

// The shifts and the constants of the 64 steps of MD5 (RFC 1321).
constexpr std::array<unsigned, 64> turns{7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
                                         4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};

constexpr std::array<std::uint32_t, 64> sines{
    0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501, 0x698098d8, 0x8b44f7af, 0xffff5bb1,
    0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453,
    0xd8a1e681, 0xe7d3fbc8, 0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a, 0xfffa3942,
    0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70, 0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05,
    0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665, 0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d,
    0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};

// The least that a frame is asked for with, when STREAMINFO does not know the largest frame.
constexpr std::size_t glimpse = std::size_t{64} << 10;

// The largest a frame is allowed to be read for: a FLAC frame is at most 65,535 samples of 8
// channels of 32 bits stored verbatim, some 2 MiB.
constexpr std::size_t widest = std::size_t{8} << 20;

// The sum of the samples, as libFLAC feeds MD5: each sample little-endian in `depth` rounded up to
// bytes, the channels interleaved.
void summed(Md5& sum, std::span<const std::vector<std::int64_t>> channels, std::size_t count, std::uint16_t depth, Bytes& buffer) {
    const std::size_t width = (depth + 7u) / 8u;

    buffer.resize(count * channels.size() * width);

    std::size_t at = 0;

    for (std::size_t sample = 0; sample < count; ++sample) {
        for (const std::vector<std::int64_t>& channel : channels) {
            const auto value = static_cast<std::uint64_t>(channel[sample]);

            for (std::size_t one = 0; one < width; ++one) buffer[at++] = static_cast<std::byte>((value >> (8 * one)) & 0xFFu);
        }
    }

    sum.feed(buffer);
}

// The milliseconds of `samples` at `rate`.
std::chrono::milliseconds lasting(std::uint64_t samples, std::uint32_t rate) {
    return std::chrono::milliseconds{static_cast<std::int64_t>(rate == 0 ? 0 : samples * 1000 / rate)};
}

// A big-endian number of `much` bytes at `at`.
std::uint64_t big(std::span<const std::byte> bytes, std::size_t at, std::size_t much) {
    std::uint64_t made = 0;

    for (std::size_t one = 0; one < much; ++one) made = (made << 8) | std::to_integer<std::uint64_t>(bytes[at + one]);

    return made;
}

// A little-endian number of `much` bytes at `at`.
std::uint64_t little(std::span<const std::byte> bytes, std::size_t at, std::size_t much) {
    std::uint64_t made = 0;

    for (std::size_t one = much; one > 0; --one) made = (made << 8) | std::to_integer<std::uint64_t>(bytes[at + one - 1]);

    return made;
}

// What STREAMINFO says for checking: the format, the MD5 when the encoder summed the sound and the
// largest frame.
struct Info {
    Format format;
    std::optional<std::array<std::byte, 16>> md5;
    std::uint32_t largest = 0;
};

// STREAMINFO from its 34 bytes.
std::optional<Info> info_of(std::span<const std::byte> block) {
    if (block.size() < 34) return std::nullopt;

    Info made;
    const std::uint64_t packed = big(block, 10, 8);

    made.largest = static_cast<std::uint32_t>(big(block, 7, 3));
    made.format.rate = static_cast<std::uint32_t>(packed >> 44);
    made.format.channels = static_cast<std::uint16_t>(((packed >> 41) & 7u) + 1);
    made.format.depth = static_cast<std::uint16_t>(((packed >> 36) & 31u) + 1);

    if (made.format.rate == 0 || made.format.depth < 4) return std::nullopt;

    std::array<std::byte, 16> sum{};

    std::copy(block.begin() + 18, block.begin() + 34, sum.begin());

    if (std::any_of(sum.begin(), sum.end(), [](std::byte one) { return one != std::byte{0}; })) made.md5 = sum;

    return made;
}

// The decoding of FLAC frames with what they add up to: the samples, the MD5 and the loudness.
class Decoding {
public:
    explicit Decoding(const Info& info) : info_(info), frames_(info.format), meter_(info.format.rate, info.format.channels) {}

    // The frame at the start of `bytes`, taken in when whole.
    Frame decoded(std::span<const std::byte> bytes) {
        const Frame made = frames_.decoded(bytes);

        if (made.state != Frame::State::whole) return made;

        summed(sum_, frames_.channels(), made.samples, info_.format.depth, buffer_);
        meter_.feed(frames_.channels(), made.samples, info_.format.depth);
        samples_ += made.samples;

        return made;
    }

    // Whether `bytes` start with a frame header of the stream.
    [[nodiscard]] bool heads(std::span<const std::byte> bytes) const { return frames_.heads(bytes); }

    // The samples decoded so far.
    [[nodiscard]] std::uint64_t samples() const { return samples_; }

    // The verdict on top of `check`: damaged frames, then the MD5 against STREAMINFO.
    void judged(Check& check) {
        const std::array<std::byte, 16> made = sum_.done();

        check.samples = samples_;
        check.md5 = made;
        check.loudness = meter_.done();

        if (check.damaged > 0) check.verdict = Check::Verdict::damaged;
        else if (!info_.md5) check.verdict = Check::Verdict::unproven;
        else check.verdict = *info_.md5 == made ? Check::Verdict::sound : Check::Verdict::damaged;
    }

private:
    Info info_;
    FlacFrames frames_;
    Meter meter_;
    Md5 sum_;
    Bytes buffer_;
    std::uint64_t samples_ = 0;
};

}

// Notes damage at the source's position, the first one with its place and time.
void harmed(Check& check, std::uint64_t at, std::uint64_t samples, std::uint32_t rate) {
    ++check.damaged;

    if (check.damaged_at) return;

    check.damaged_at = at;
    check.damaged_when = lasting(samples, rate);
}

// Feeds `bytes` to the sum, a block of 64 at a time.
void Md5::feed(std::span<const std::byte> bytes) {
    length_ += bytes.size();

    while (!bytes.empty()) {
        const std::size_t taken = std::min(bytes.size(), pending_.size() - filled_);

        std::copy_n(bytes.begin(), taken, pending_.begin() + static_cast<std::ptrdiff_t>(filled_));
        filled_ += taken;
        bytes = bytes.subspan(taken);

        if (filled_ < pending_.size()) break;

        block(pending_.data());
        filled_ = 0;
    }
}

// The sum of all that was fed: a one bit, zeros up to 56 bytes of the last block, the length in
// bits little-endian.
std::array<std::byte, 16> Md5::done() {
    const std::uint64_t bits = length_ * 8;
    std::array<std::byte, 72> tail{};
    const std::size_t padding = filled_ < 56 ? 56 - filled_ : 120 - filled_;

    tail[0] = std::byte{0x80};

    for (std::size_t one = 0; one < 8; ++one) tail[padding + one] = static_cast<std::byte>((bits >> (8 * one)) & 0xFFu);

    feed(std::span<const std::byte>{tail}.first(padding + 8));

    std::array<std::byte, 16> made{};

    for (std::size_t word = 0; word < 4; ++word)
        for (std::size_t one = 0; one < 4; ++one) made[4 * word + one] = static_cast<std::byte>((state_[word] >> (8 * one)) & 0xFFu);

    return made;
}

// One block of 64 bytes through the four rounds.
void Md5::block(const std::byte* bytes) {
    std::array<std::uint32_t, 16> words{};

    for (std::size_t word = 0; word < 16; ++word)
        for (std::size_t one = 0; one < 4; ++one) words[word] |= std::to_integer<std::uint32_t>(bytes[4 * word + one]) << (8 * one);

    std::uint32_t a = state_[0];
    std::uint32_t b = state_[1];
    std::uint32_t c = state_[2];
    std::uint32_t d = state_[3];

    for (std::size_t step = 0; step < 64; ++step) {
        std::uint32_t mixed = 0;
        std::size_t which = 0;

        if (step < 16) {
            mixed = (b & c) | (~b & d);
            which = step;
        } else if (step < 32) {
            mixed = (d & b) | (~d & c);
            which = (5 * step + 1) % 16;
        } else if (step < 48) {
            mixed = b ^ c ^ d;
            which = (3 * step + 5) % 16;
        } else {
            mixed = c ^ (b | ~d);
            which = (7 * step) % 16;
        }

        const std::uint32_t moved = d;

        d = c;
        c = b;
        b += std::rotl(a + mixed + sines[step] + words[which], static_cast<int>(turns[step]));
        a = moved;
    }

    state_[0] += a;
    state_[1] += b;
    state_[2] += c;
    state_[3] += d;
}

// A source over `from` from `begin` to `end`, whose progress expects those bytes.
Source::Source(Reader& from, std::uint64_t begin, std::uint64_t end, Progress& progress)
    : from_(&from), at_(begin), end_(end), progress_(&progress), held_at_(begin), counted_(begin) {
    progress.expect(end > begin ? end - begin : 0);
}

// Up to `much` bytes from the position, fewer only at the end. The bytes already held from the
// position on stay; the rest is read in pieces of at least `piece`.
Task<std::span<const std::byte>> Source::ahead(std::size_t much) {
    if (at_ >= end_) co_return std::span<const std::byte>{};

    const std::uint64_t wanted = std::min<std::uint64_t>(end_, at_ + much);

    if (held_at_ > at_ || held_at_ + held_.size() < wanted) {
        Bytes kept;

        if (held_at_ <= at_ && at_ < held_at_ + held_.size()) kept.assign(held_.begin() + static_cast<std::ptrdiff_t>(at_ - held_at_), held_.end());

        held_ = std::move(kept);
        held_at_ = at_;

        while (held_at_ + held_.size() < wanted) {
            const std::uint64_t from = held_at_ + held_.size();
            const auto asked = static_cast<std::size_t>(std::min<std::uint64_t>(std::max<std::uint64_t>(piece, wanted - from), end_ - from));
            const Bytes read = co_await from_->read(from, asked);

            if (read.empty()) {
                end_ = from;

                break;
            }

            held_.insert(held_.end(), read.begin(), read.end());

            if (from + read.size() > counted_) {
                progress_->add(from + read.size() - counted_);
                counted_ = from + read.size();
            }
        }
    }

    const std::uint64_t until = std::min<std::uint64_t>(wanted, held_at_ + held_.size());

    co_return std::span<const std::byte>{held_}.subspan(static_cast<std::size_t>(at_ - held_at_), static_cast<std::size_t>(until - at_));
}

// Moves the position `much` bytes on, at most to the end.
void Source::skip(std::uint64_t much) { at_ = std::min(end_, at_ + much); }

// CRC-8 of FLAC frame headers.
std::uint8_t crc8(std::span<const std::byte> bytes) {
    std::uint8_t made = 0;

    for (const std::byte one : bytes) made = tables().eight[made ^ std::to_integer<std::uint8_t>(one)];

    return made;
}

// CRC-16 most significant bit first, polynomial 0x8005, from `crc` (0 for FLAC, 0xFFFF for MPEG).
std::uint16_t crc16(std::span<const std::byte> bytes, std::uint16_t crc) {
    for (const std::byte one : bytes)
        crc = static_cast<std::uint16_t>((crc << 8) ^ tables().sixteen[((crc >> 8) ^ std::to_integer<unsigned>(one)) & 0xFFu]);

    return crc;
}

// CRC-16 least significant bit first, polynomial 0x8005 reflected, from `crc` (0 for LAME).
std::uint16_t crc16_reflected(std::span<const std::byte> bytes, std::uint16_t crc) {
    for (const std::byte one : bytes) crc = static_cast<std::uint16_t>((crc >> 8) ^ tables().reflected[(crc ^ std::to_integer<unsigned>(one)) & 0xFFu]);

    return crc;
}

// CRC-32 of Ogg pages, polynomial 0x04C11DB7 most significant bit first, from `crc`.
std::uint32_t crc32_ogg(std::span<const std::byte> bytes, std::uint32_t crc) {
    for (const std::byte one : bytes) crc = (crc << 8) ^ tables().ogg[((crc >> 24) ^ std::to_integer<std::uint32_t>(one)) & 0xFFu];

    return crc;
}

// A FLAC file from "fLaC": the metadata blocks up to the last one, then the frames to the end.
Task<Check> flac_checked(Source& source) {
    Check check;
    std::span<const std::byte> bytes = co_await source.ahead(4);

    if (bytes.size() < 4 || std::memcmp(bytes.data(), "fLaC", 4) != 0) co_return check;

    source.skip(4);

    std::optional<Info> info;
    bool last = false;

    while (!last) {
        bytes = co_await source.ahead(4);

        if (bytes.size() < 4) break;

        last = (std::to_integer<unsigned>(bytes[0]) & 0x80u) != 0;

        const unsigned kind = std::to_integer<unsigned>(bytes[0]) & 0x7Fu;
        const auto size = static_cast<std::size_t>(big(bytes, 1, 3));

        if (kind == 0 && !info) {
            bytes = co_await source.ahead(4 + 34);
            info = info_of(bytes.subspan(4));
        }

        if (size > source.left() - 4) {
            source.skip(source.left());
            last = true;
        } else {
            source.skip(4 + size);
        }
    }

    if (!info) {
        harmed(check, source.at(), 0, 0);
        check.verdict = Check::Verdict::damaged;

        co_return check;
    }

    Decoding decoding{*info};
    // A frame is asked for with room for twice the largest one, so that the bytes held are copied
    // over only once in a while; a frame longer than that is asked for again with more.
    const std::size_t opening = std::clamp<std::size_t>(2 * std::size_t{info->largest}, glimpse, widest);
    std::size_t window = opening;

    while (source.left() > 0) {
        bytes = co_await source.ahead(window);

        const Frame frame = decoding.decoded(bytes);

        if (frame.state == Frame::State::whole) {
            ++check.frames;
            source.skip(frame.length);
            window = opening;

            continue;
        }

        const bool ending = bytes.size() >= source.left();

        if (frame.state == Frame::State::cut && !ending && window < widest) {
            window *= 2;

            continue;
        }

        harmed(check, source.at(), decoding.samples(), info->format.rate);

        if (frame.state == Frame::State::cut && ending) break;

        // The next frame header after the damaged one: two bytes of sync and a header whose CRC-8
        // agrees. Without one in sight the bytes seen are passed, keeping the last ones, where a
        // header may begin.
        std::size_t next = 1;

        while (next + 1 < bytes.size() && !(std::to_integer<unsigned>(bytes[next]) == 0xFFu && (std::to_integer<unsigned>(bytes[next + 1]) & 0xFEu) == 0xF8u && decoding.heads(bytes.subspan(next))))
            ++next;

        if (next + 1 >= bytes.size()) {
            if (ending) break;

            next = bytes.size() > 16 ? bytes.size() - 16 : 1;
        }

        source.skip(next);
        window = opening;
    }

    decoding.judged(check);

    co_return check;
}

// An Ogg file from its first page: every page checked, the packets of the first stream assembled
// when it is FLAC.
Task<Check> ogg_checked(Source& source) {
    Check check;
    std::map<std::uint32_t, std::uint32_t> numbers;
    std::optional<std::uint32_t> first;
    std::optional<Decoding> decoding;
    std::uint32_t rate = 0;
    std::uint64_t skipped = 0;
    std::uint64_t granule = 0;
    bool opened = false;
    bool flac = false;
    bool lost = false;
    Bytes pending;
    Bytes page;
    const auto played = [&granule, &skipped] { return granule > skipped ? granule - skipped : 0; };

    while (source.left() > 0) {
        std::span<const std::byte> bytes = co_await source.ahead(27 + 255);

        // Not a page where one should start: the damage counts once, and the next "OggS" is
        // sought, keeping the last bytes seen, where one may begin.
        if (bytes.size() < 27 || std::memcmp(bytes.data(), "OggS", 4) != 0 || bytes[4] != std::byte{0}) {
            if (!lost) harmed(check, source.at(), played(), rate);

            lost = true;

            std::size_t next = 1;

            while (next + 4 <= bytes.size() && std::memcmp(bytes.data() + next, "OggS", 4) != 0) ++next;

            if (next + 4 > bytes.size()) {
                if (bytes.size() >= source.left()) break;

                next = bytes.size() > 3 ? bytes.size() - 3 : 1;
            }

            source.skip(next);
            pending.clear();

            continue;
        }

        const std::size_t segments = std::to_integer<std::size_t>(bytes[26]);

        if (bytes.size() < 27 + segments) {
            if (!lost) harmed(check, source.at(), played(), rate);

            break;
        }

        std::size_t body = 0;

        for (std::size_t one = 0; one < segments; ++one) body += std::to_integer<std::size_t>(bytes[27 + one]);

        bytes = co_await source.ahead(27 + segments + body);

        if (bytes.size() < 27 + segments + body) {
            if (!lost) harmed(check, source.at(), played(), rate);

            break;
        }

        page.assign(bytes.begin(), bytes.end());

        const auto said = static_cast<std::uint32_t>(little(page, 22, 4));

        std::fill_n(page.begin() + 22, 4, std::byte{0});

        const auto serial = static_cast<std::uint32_t>(little(page, 14, 4));
        const auto number = static_cast<std::uint32_t>(little(page, 18, 4));
        const std::uint64_t position = little(page, 6, 8);
        const bool continued = (std::to_integer<unsigned>(page[5]) & 1u) != 0;

        if (crc32_ogg(page, 0) != said) {
            if (!lost) harmed(check, source.at(), played(), rate);

            lost = true;
            source.skip(1);

            if (first && serial == *first) pending.clear();

            continue;
        }

        ++check.frames;
        lost = false;

        const auto known = numbers.find(serial);
        bool gap = false;

        if (known != numbers.end() && number != known->second + 1) {
            harmed(check, source.at(), played(), rate);
            gap = true;
        }

        numbers[serial] = number;

        if (!first) first = serial;

        source.skip(27 + segments + body);

        if (serial != *first) continue;

        if (position != ~std::uint64_t{0}) granule = position;

        if (gap || !continued) pending.clear();

        std::size_t at = 27 + segments;

        for (std::size_t one = 0; one < segments; ++one) {
            const std::size_t much = std::to_integer<std::size_t>(page[27 + one]);

            pending.insert(pending.end(), page.begin() + static_cast<std::ptrdiff_t>(at), page.begin() + static_cast<std::ptrdiff_t>(at + much));
            at += much;

            if (much == 255) continue;

            const Bytes packet = std::move(pending);

            pending.clear();

            if (!opened) {
                opened = true;

                const std::string_view head{reinterpret_cast<const char*>(packet.data()), packet.size()};

                if (head.starts_with("\x7F" "FLAC") && packet.size() >= 13 + 4 + 34) {
                    if (const std::optional<Info> info = info_of(std::span<const std::byte>{packet}.subspan(13 + 4)); info) {
                        flac = true;
                        rate = info->format.rate;
                        decoding.emplace(*info);
                    }
                } else if (head.starts_with("\x01vorbis") && packet.size() >= 16) {
                    rate = static_cast<std::uint32_t>(little(packet, 12, 4));
                } else if (head.starts_with("OpusHead") && packet.size() >= 12) {
                    rate = 48000;
                    skipped = little(packet, 10, 2);
                }

                continue;
            }

            if (!flac || packet.empty() || std::to_integer<unsigned>(packet[0]) != 0xFFu) continue;

            if (decoding->decoded(packet).state != Frame::State::whole) harmed(check, source.at(), decoding->samples(), rate);
        }
    }

    if (decoding) {
        decoding->judged(check);

        co_return check;
    }

    check.samples = played();
    check.verdict = check.damaged > 0 ? Check::Verdict::damaged : Check::Verdict::sound;

    co_return check;
}

}
