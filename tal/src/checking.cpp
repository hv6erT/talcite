#include "checking.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <complex>
#include <array>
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

#include "tal/checksums.hpp"
#include "tal/fourier.hpp"
#include "tal/trouble.hpp"

// Checking a sound file whole, in one reading: what is read for it, the checksums, and FLAC (also
// in Ogg) and Ogg pages; MPEG audio is in `mpeg.cpp`, next to its frame headers. The file is read a
// piece at a time, never all at once, and the progress counts the bytes read.
//
// FLAC is decoded frame by frame: each frame has its CRC-16, and the samples go into MD5 the way
// libFLAC sums them (each sample little-endian in as many bytes as its depth needs, the channels
// interleaved) and into the loudness measure. That MD5 is FLAC's checksum of its format, from
// `tal::checksums`: it guards against chance damage, not against anyone. A broken frame counts as
// damaged and decoding picks up at the next header whose CRC-8 agrees. The file is sound when no
// frame is damaged and the MD5 agrees with STREAMINFO; without the MD5 there is nothing to compare,
// so it is unproven.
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

[[nodiscard]] const Tables& tables() {
    static const Tables made;

    return made;
}

// The least that a frame is asked for with, when STREAMINFO does not know the largest frame.
constexpr std::size_t glimpse = std::size_t{64} << 10;

// The one sum of the sound of FLAC.
constexpr std::array<checksums::Kind, 1> md5_only{checksums::Kind::md5};

// The largest a frame is allowed to be read for: a FLAC frame is at most 65,535 samples of 8
// channels of 32 bits stored verbatim, some 2 MiB.
constexpr std::size_t widest = std::size_t{8} << 20;

// The sum of the samples, as libFLAC feeds MD5: each sample little-endian in `depth` rounded up to
// bytes, the channels interleaved.
void sum_samples(checksums::Checksums& sum, std::span<const std::vector<std::int64_t>> channels, std::size_t count, std::uint16_t depth, Bytes& buffer) {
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
[[nodiscard]] std::chrono::milliseconds lasting(std::uint64_t samples, std::uint32_t rate) {
    return std::chrono::milliseconds{static_cast<std::int64_t>(rate == 0 ? 0 : samples * 1000 / rate)};
}

// A big-endian number of `much` bytes at `at`.
[[nodiscard]] std::uint64_t big(std::span<const std::byte> bytes, std::size_t at, std::size_t much) {
    std::uint64_t made = 0;

    for (std::size_t one = 0; one < much; ++one) made = (made << 8) | std::to_integer<std::uint64_t>(bytes[at + one]);

    return made;
}

// A little-endian number of `much` bytes at `at`.
[[nodiscard]] std::uint64_t little(std::span<const std::byte> bytes, std::size_t at, std::size_t much) {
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
[[nodiscard]] std::optional<Info> info_of(std::span<const std::byte> block) {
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
    explicit Decoding(const Info& info) : info_(info), frames_(info.format), meter_(info.format.rate, info.format.channels), sum_(md5_only) {}

    // The frame at the start of `bytes`, taken in when whole.
    [[nodiscard]] Frame decoded(std::span<const std::byte> bytes) {
        const Frame made = frames_.decoded(bytes);

        if (made.state != Frame::State::whole) return made;

        sum_samples(sum_, frames_.channels(), made.samples, info_.format.depth, buffer_);
        meter_.feed(frames_.channels(), made.samples, info_.format.depth);
        samples_ += made.samples;

        return made;
    }

    // Whether `bytes` start with a frame header of the stream.
    [[nodiscard]] bool heads(std::span<const std::byte> bytes) const { return frames_.heads(bytes); }

    // The samples decoded so far.
    [[nodiscard]] std::uint64_t samples() const { return samples_; }

    // The verdict on top of `check`: damaged frames, then the MD5 against STREAMINFO.
    void judge(Check& check) {
        const Bytes summed = sum_.done().front();
        std::array<std::byte, 16> made{};

        std::copy_n(summed.begin(), made.size(), made.begin());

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
    checksums::Checksums sum_;
    Bytes buffer_;
    std::uint64_t samples_ = 0;
};

}

// Notes damage at the source's position, the first one with its place and time.
void note_damage(Check& check, std::uint64_t at, std::uint64_t samples, std::uint32_t rate) {
    ++check.damaged;

    if (check.damaged_at) return;

    check.damaged_at = at;
    check.damaged_when = lasting(samples, rate);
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

namespace {

// The metadata blocks of a FLAC file from "fLaC" up to the last one, the source left at the first
// frame: what STREAMINFO says, or none without it (or without "fLaC").
[[nodiscard]] Task<std::optional<Info>> flac_opened(Source& source) {
    std::span<const std::byte> bytes = co_await source.ahead(4);

    if (bytes.size() < 4 || std::memcmp(bytes.data(), "fLaC", 4) != 0) co_return std::nullopt;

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

    co_return info;
}

// Where in `bytes` the next frame header of `frames` begins: two bytes of sync and a header whose
// CRC-8 agrees; none when there is none.
[[nodiscard]] std::optional<std::size_t> header_in(std::span<const std::byte> bytes, const FlacFrames& frames) {
    for (std::size_t at = 0; at + 1 < bytes.size(); ++at)
        if (std::to_integer<unsigned>(bytes[at]) == 0xFFu && (std::to_integer<unsigned>(bytes[at + 1]) & 0xFEu) == 0xF8u && frames.heads(bytes.subspan(at))) return at;

    return std::nullopt;
}

}

// A FLAC file from "fLaC": the metadata blocks up to the last one, then the frames to the end.
Task<Check> flac_checked(Source& source) {
    Check check;
    std::span<const std::byte> bytes = co_await source.ahead(4);

    if (bytes.size() < 4 || std::memcmp(bytes.data(), "fLaC", 4) != 0) co_return check;

    const std::optional<Info> info = co_await flac_opened(source);

    if (!info) {
        note_damage(check, source.at(), 0, 0);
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

        note_damage(check, source.at(), decoding.samples(), info->format.rate);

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

    decoding.judge(check);

    co_return check;
}

// What a FLAC file sounds like in the windows `how` asks for (`tal::meta::spectra`): for each
// share of the frames' bytes, in order, the source leaps there (a window that would begin before
// the last one ended begins where it ended) and finds the next frame header (`header_in`), then
// decodes frames until the window's samples are in, the channels averaged and
// scaled to full scale 1; a broken frame is passed to the next header. Each run of `how.size`
// samples of a window goes through the Hann window and the transform into the power of its bins in
// dB (a full-scale sine about 0 dB, silence −200 dB). The bits used are the depth less the zero
// bits at the bottom every sample shares. Throws `Trouble`: malformed without STREAMINFO.
Task<Spectra> flac_spectra(Source& source, Listening how) {
    const std::optional<Info> info = co_await flac_opened(source);

    if (!info) throw Trouble{Kind::malformed, "The FLAC stream has no STREAMINFO."};

    Spectra made;

    made.rate = info->format.rate;
    made.depth = info->format.depth;
    made.size = how.size;

    const std::vector<double> window = fourier::hann(how.size);
    double weight = 0;

    for (const double one : window) weight += one;

    FlacFrames frames{info->format};
    const std::uint64_t first = source.at();
    const std::uint64_t last = source.end();
    const auto wanted = static_cast<std::size_t>(static_cast<std::uint64_t>(how.span.count()) * made.rate / 1000);
    const std::size_t opening = std::clamp<std::size_t>(2 * std::size_t{info->largest}, glimpse, widest);
    const double scale = std::ldexp(1.0, made.depth - 1);
    std::vector<double> shares = how.at;
    int zeros = 64;
    bool heard = false;

    std::sort(shares.begin(), shares.end());

    for (const double share : shares) {
        const auto target = first + static_cast<std::uint64_t>(std::clamp(share, 0.0, 1.0) * static_cast<double>(last - first));

        if (target > source.at()) source.skip(target - source.at());

        std::vector<double> mixed;
        std::size_t asked = opening;
        bool synced = false;

        while (source.left() > 0 && mixed.size() < wanted) {
            const std::span<const std::byte> bytes = co_await source.ahead(asked);
            const bool ending = bytes.size() >= source.left();

            if (!synced) {
                const std::optional<std::size_t> found = header_in(bytes, frames);

                if (!found) {
                    if (ending) break;

                    source.skip(bytes.size() > 16 ? bytes.size() - 16 : 1);

                    continue;
                }

                source.skip(*found);
                synced = true;

                continue;
            }

            const Frame frame = frames.decoded(bytes);

            if (frame.state == Frame::State::whole) {
                const std::span<const std::vector<std::int64_t>> channels = frames.channels();

                for (std::size_t at = 0; at < frame.samples; ++at) {
                    double sum = 0;

                    for (const std::vector<std::int64_t>& channel : channels) {
                        const std::int64_t value = channel[at];

                        if (value != 0) {
                            zeros = std::min(zeros, std::countr_zero(static_cast<std::uint64_t>(value)));
                            heard = true;
                        }

                        sum += static_cast<double>(value);
                    }

                    mixed.push_back(sum / static_cast<double>(channels.size()) / scale);
                }

                source.skip(frame.length);
                asked = opening;

                continue;
            }

            if (frame.state == Frame::State::cut && !ending && asked < widest) {
                asked *= 2;

                continue;
            }

            if (frame.state == Frame::State::cut && ending) break;

            source.skip(1);
            synced = false;
            asked = opening;
        }

        std::vector<double> part(how.size);

        for (std::size_t start = 0; start + how.size <= mixed.size() && start + how.size <= wanted; start += how.size) {
            for (std::size_t at = 0; at < how.size; ++at) part[at] = mixed[start + at] * window[at];

            const std::vector<std::complex<double>> bins = fourier::real_transformed(part);
            std::vector<float> powers(bins.size());

            for (std::size_t at = 0; at < bins.size(); ++at) powers[at] = static_cast<float>(std::max(-200.0, 10.0 * std::log10(std::norm(bins[at]) * 4.0 / (weight * weight) + 1e-20)));

            made.frames.push_back(std::move(powers));
        }
    }

    made.used = heard ? static_cast<std::uint16_t>(std::max(0, made.depth - zeros)) : std::uint16_t{0};

    co_return made;
}

// The walk through an Ogg file: the check so far, the number of the last page of each stream, the
// first stream, its decoding when it is FLAC, its rate, the samples its codec skips, the granule
// position reached, whether its first packet came, whether the walk is lost between pages, and
// the packet being assembled.
struct OggWalk {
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

    // The samples played by the granule position reached.
    [[nodiscard]] std::uint64_t played() const { return granule > skipped ? granule - skipped : 0; }

    // The damage at `at`, counted once while the walk is lost.
    void harm(std::uint64_t at) {
        if (!lost) note_damage(check, at, played(), rate);
    }

    // The first packet of the first stream: FLAC (decoded from here on), Vorbis or Opus, by which
    // the rate is known.
    void open(const Bytes& packet) {
        const std::string_view head{reinterpret_cast<const char*>(packet.data()), packet.size()};

        opened = true;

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
    }

    // The `segments` segments of the page `page` of the first stream, found at `at`, assembled into
    // packets: the first opens the stream, the frames of FLAC are decoded, a damaged one counted.
    void assemble(const Bytes& page, std::size_t segments, std::uint64_t at) {
        std::size_t from = 27 + segments;

        for (std::size_t one = 0; one < segments; ++one) {
            const std::size_t much = std::to_integer<std::size_t>(page[27 + one]);

            pending.insert(pending.end(), page.begin() + static_cast<std::ptrdiff_t>(from), page.begin() + static_cast<std::ptrdiff_t>(from + much));
            from += much;

            if (much == 255) continue;

            const Bytes packet = std::move(pending);

            pending.clear();

            if (!opened) {
                open(packet);

                continue;
            }

            if (!flac || packet.empty() || std::to_integer<unsigned>(packet[0]) != 0xFFu) continue;

            if (decoding->decoded(packet).state != Frame::State::whole) note_damage(check, at, decoding->samples(), rate);
        }
    }
};

// How far past the start of `bytes`, which is no page, the next "OggS" lies, where one may begin;
// none when no more is to be read than `bytes`. Without one in `bytes`, past all but their last
// bytes, where one may begin.
[[nodiscard]] std::optional<std::size_t> ogg_resumed(std::span<const std::byte> bytes, std::uint64_t left) {
    std::size_t next = 1;

    while (next + 4 <= bytes.size() && std::memcmp(bytes.data() + next, "OggS", 4) != 0) ++next;

    if (next + 4 > bytes.size()) {
        if (bytes.size() >= left) return std::nullopt;

        next = bytes.size() > 3 ? bytes.size() - 3 : 1;
    }

    return next;
}

// An Ogg file from its first page: every page checked (`OggWalk`), the packets of the first stream
// assembled when it is FLAC (`OggWalk::assemble`).
Task<Check> ogg_checked(Source& source) {
    OggWalk walk;
    Bytes page;

    while (source.left() > 0) {
        std::span<const std::byte> bytes = co_await source.ahead(27 + 255);

        // Not a page where one should start: the damage counts once, and the next "OggS" is
        // sought, keeping the last bytes seen, where one may begin.
        if (bytes.size() < 27 || std::memcmp(bytes.data(), "OggS", 4) != 0 || bytes[4] != std::byte{0}) {
            walk.harm(source.at());
            walk.lost = true;

            const std::optional<std::size_t> next = ogg_resumed(bytes, source.left());

            if (!next) break;

            source.skip(*next);
            walk.pending.clear();

            continue;
        }

        const std::size_t segments = std::to_integer<std::size_t>(bytes[26]);

        if (bytes.size() < 27 + segments) {
            walk.harm(source.at());

            break;
        }

        std::size_t body = 0;

        for (std::size_t one = 0; one < segments; ++one) body += std::to_integer<std::size_t>(bytes[27 + one]);

        bytes = co_await source.ahead(27 + segments + body);

        if (bytes.size() < 27 + segments + body) {
            walk.harm(source.at());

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
            walk.harm(source.at());
            walk.lost = true;
            source.skip(1);

            if (walk.first && serial == *walk.first) walk.pending.clear();

            continue;
        }

        ++walk.check.frames;
        walk.lost = false;

        const auto known = walk.numbers.find(serial);
        bool gap = false;

        if (known != walk.numbers.end() && number != known->second + 1) {
            note_damage(walk.check, source.at(), walk.played(), walk.rate);
            gap = true;
        }

        walk.numbers[serial] = number;

        if (!walk.first) walk.first = serial;

        source.skip(27 + segments + body);

        if (serial != *walk.first) continue;

        if (position != ~std::uint64_t{0}) walk.granule = position;

        if (gap || !continued) walk.pending.clear();

        walk.assemble(page, segments, source.at());
    }

    if (walk.decoding) {
        walk.decoding->judge(walk.check);

        co_return walk.check;
    }

    walk.check.samples = walk.played();
    walk.check.verdict = walk.check.damaged > 0 ? Check::Verdict::damaged : Check::Verdict::sound;

    co_return walk.check;
}

}
