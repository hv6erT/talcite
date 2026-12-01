#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <numbers>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "tal/bytes.hpp"
#include "tal/executor.hpp"
#include "tal/fs.hpp"
#include "tal/meta.hpp"
#include "tal/path.hpp"
#include "tal/progress.hpp"
#include "tal/task.hpp"

#include "tal/testing.hpp"

#include "checking.hpp"
#include "sounds_of.hpp"

// Trials of checking sound files whole (`meta::checked`) and of what describing FLAC and MP3 tells
// beyond W2. The files in test/sounds were made by ffmpeg 6.1 (its own FLAC encoder, libmp3lame,
// libvorbis, libopus), which also gave the numbers they are held to: the samples (ffprobe), the
// loudness (its ebur128 filter, to 0.1 LU) and the places of the frames (ffprobe's packets). Each
// FLAC file covers a kind of subframe or of stereo: `silence` constant subframes, `noise` verbatim
// ones, `fixed` the fixed predictors, `leftside` left and side, `rightside` side and right,
// `stereo` LPC, `deep` mid and side of 32 bits, `wasted` samples with a zero bit at the bottom,
// `surround` 24 bits in 5.1, `mono` 8 kHz. Their MD5 is the one ffmpeg wrote into
// STREAMINFO, which our decoder has to reproduce.
//
// Damage is made here, on copies in memory: a byte changed in a frame, the end cut off, bytes put
// between frames, a page of Ogg spoiled. MPEG frames with CRC, MPEG 2.5 and the flags of the header
// no current encoder writes are assembled byte by byte. Loudness is held to the test signals of
// EBU Tech 3341 made here: a sine of 1 kHz at -23 dBFS is -23.0 LUFS.

namespace {

namespace meta = tal::meta;
namespace checking = tal::meta::checking;

using tal::Bytes;

// The bytes of a file kept as text.
[[nodiscard]] Bytes bytes_of(std::string_view text) {
    Bytes made(text.size());

    for (std::size_t at = 0; at < text.size(); ++at) made[at] = static_cast<std::byte>(text[at]);

    return made;
}

// The bytes of `text`, for the catalogue's check values.
[[nodiscard]] Bytes ascii(std::string_view text) { return bytes_of(text); }

// The description of `given`.
[[nodiscard]] meta::Description described(const Bytes& given) {
    tal::Loop loop;
    meta::Held from{given};

    return tal::wait(loop, meta::described(from));
}

// The check of `given`.
[[nodiscard]] meta::Check checked(const Bytes& given) {
    tal::Loop loop;
    meta::Held from{given};
    tal::Progress progress;

    return tal::wait(loop, meta::checked(from, progress));
}

// The one stream of a description of a sound.
[[nodiscard]] const meta::Stream& lone(const meta::Description& one) {
    OUGHT(one.streams.size() == 1);

    return one.streams.front();
}

// Whether `given` is within `tolerance` of `wanted`.
[[nodiscard]] bool near(std::optional<double> given, double wanted, double tolerance) { return given && std::abs(*given - wanted) <= tolerance; }

// `seconds` of a sine of 1 kHz at `dbfs` in each of `channels` at `rate`, as 24-bit samples.
[[nodiscard]] std::vector<std::vector<std::int64_t>> sine(double seconds, double dbfs, std::uint16_t channels, std::uint32_t rate) {
    const auto count = static_cast<std::size_t>(seconds * rate);
    const double amplitude = std::pow(10.0, dbfs / 20.0) * 8388607.0;
    std::vector<std::int64_t> one(count);

    for (std::size_t at = 0; at < count; ++at) one[at] = std::llround(amplitude * std::sin(2.0 * std::numbers::pi * 1000.0 * static_cast<double>(at) / rate));

    return std::vector<std::vector<std::int64_t>>(channels, one);
}

// The loudness of `pieces` fed one after another into one measure of `channels` at `rate`.
[[nodiscard]] meta::Loudness measured(const std::vector<std::vector<std::vector<std::int64_t>>>& pieces, std::uint16_t channels, std::uint32_t rate) {
    checking::Meter meter{rate, channels};

    for (const auto& piece : pieces) meter.feed(piece, piece.front().size(), 24);

    return meter.done();
}

// A frame of MPEG audio from its four header bytes, `length` long, zeros after the header but for
// `fill`, with its CRC-16 over the header's last two bytes and `side` bytes of side information
// when the header says it is guarded.
[[nodiscard]] Bytes framed(std::array<std::uint8_t, 4> header, std::size_t length, std::size_t side, std::uint8_t fill) {
    Bytes made(length, static_cast<std::byte>(fill));

    for (std::size_t at = 0; at < 4; ++at) made[at] = static_cast<std::byte>(header[at]);

    if ((header[1] & 1u) == 0) {
        const std::array<std::byte, 2> covered{made[2], made[3]};
        const std::uint16_t crc = checking::crc16(std::span<const std::byte>{made}.subspan(6, side), checking::crc16(covered, 0xFFFF));

        made[4] = static_cast<std::byte>(crc >> 8);
        made[5] = static_cast<std::byte>(crc & 0xFFu);
    }

    return made;
}

// `count` frames of `one` one after another.
[[nodiscard]] Bytes repeated(const Bytes& one, std::size_t count) {
    Bytes made;

    for (std::size_t at = 0; at < count; ++at) made.insert(made.end(), one.begin(), one.end());

    return made;
}

// Bits written most significant first, for FLAC frames assembled by hand.
class Writer {
public:
    // The lowest `much` bits of `value`.
    void put(std::uint64_t value, unsigned much) {
        for (unsigned bit = much; bit > 0; --bit) pushed(((value >> (bit - 1)) & 1u) != 0);
    }

    // `value` in two's complement of `much` bits.
    void put_signed(std::int64_t value, unsigned much) { put(static_cast<std::uint64_t>(value), much); }

    // `zeros` zero bits and a one.
    void unary(std::uint64_t zeros) {
        for (std::uint64_t one = 0; one < zeros; ++one) pushed(false);

        pushed(true);
    }

    // `value` in Rice code with `parameter`: folded to unsigned, the high part in unary, the low
    // bits as they are.
    void rice(std::int64_t value, unsigned parameter) {
        const std::uint64_t folded = value >= 0 ? 2 * static_cast<std::uint64_t>(value) : 2 * static_cast<std::uint64_t>(-value) - 1;

        unary(folded >> parameter);
        put(folded, parameter);
    }

    // Zeros up to a whole byte.
    void align() {
        while (filled_ % 8 != 0) pushed(false);
    }

    // The bytes so far.
    [[nodiscard]] const Bytes& bytes() const { return bytes_; }

private:
    // One bit.
    void pushed(bool one) {
        if (filled_ % 8 == 0) bytes_.push_back(std::byte{0});

        if (one) bytes_.back() |= static_cast<std::byte>(0x80u >> (filled_ % 8));

        ++filled_;
    }

    Bytes bytes_;
    std::size_t filled_ = 0;
};

// The header of a FLAC frame by its codes, as RFC 9639 lays them out.
struct Header {
    unsigned block = 1;
    std::uint64_t block_more = 0;
    unsigned rate = 0;
    std::uint64_t rate_more = 0;
    unsigned assignment = 0;
    unsigned depth = 0;
    unsigned reserved = 0;
    std::vector<std::uint8_t> number{0};
    std::uint16_t sync = 0x3FFE;
};

// A frame of `head` with the subframes `written` puts, its CRC-8 and CRC-16 spoiled on demand.
[[nodiscard]] Bytes flac_frame(const Header& head, const std::function<void(Writer&)>& written, bool spoil_head = false, bool spoil_frame = false) {
    Writer out;

    out.put(head.sync, 14);
    out.put(0, 1);
    out.put(0, 1);
    out.put(head.block, 4);
    out.put(head.rate, 4);
    out.put(head.assignment, 4);
    out.put(head.depth, 3);
    out.put(head.reserved, 1);

    for (const std::uint8_t one : head.number) out.put(one, 8);

    if (head.block == 6) out.put(head.block_more, 8);

    if (head.block == 7) out.put(head.block_more, 16);

    if (head.rate == 12) out.put(head.rate_more, 8);

    if (head.rate == 13 || head.rate == 14) out.put(head.rate_more, 16);

    out.put(checking::crc8(out.bytes()) ^ (spoil_head ? 1u : 0u), 8);
    written(out);
    out.align();
    out.put(checking::crc16(out.bytes(), 0) ^ (spoil_frame ? 1u : 0u), 16);

    return out.bytes();
}

// A verbatim subframe of `samples` of `depth` bits.
void verbatim(Writer& out, const std::vector<std::int64_t>& samples, unsigned depth) {
    out.put(0, 1);
    out.put(1, 6);
    out.put(0, 1);

    for (const std::int64_t one : samples) out.put_signed(one, depth);
}

// A residual in Rice partitions: method 0 (4-bit parameters) or 1 (5-bit), one parameter per
// partition, an escaped one taking `raw` bits a sample; the first partition is short by `order`
// warm-up samples.
void residual(Writer& out, unsigned method, const std::vector<std::optional<unsigned>>& parameters, unsigned raw, std::size_t order,
              const std::vector<std::int64_t>& values) {
    const auto split = static_cast<unsigned>(std::countr_zero(parameters.size()));
    const std::size_t per = (values.size() + order) >> split;
    std::size_t at = 0;

    out.put(method, 2);
    out.put(split, 4);

    for (std::size_t part = 0; part < parameters.size(); ++part) {
        const std::size_t count = per - (part == 0 ? order : 0);

        if (!parameters[part]) {
            out.put(method == 0 ? 15 : 31, method == 0 ? 4 : 5);
            out.put(raw, 5);

            for (std::size_t one = 0; one < count; ++one) out.put_signed(values[at++], raw);
        } else {
            out.put(*parameters[part], method == 0 ? 4 : 5);

            for (std::size_t one = 0; one < count; ++one) out.rice(values[at++], *parameters[part]);
        }
    }
}

// The samples of a frame of `format` decoded, none unless it is whole to its last byte.
[[nodiscard]] std::optional<std::vector<std::vector<std::int64_t>>> decoded(const Bytes& frame, checking::Format format) {
    checking::FlacFrames frames{format};
    const checking::Frame got = frames.decoded(frame);

    if (got.state != checking::Frame::State::whole || got.length != frame.size()) return std::nullopt;

    std::vector<std::vector<std::int64_t>> made;

    for (const std::vector<std::int64_t>& one : frames.channels()) made.emplace_back(one.begin(), one.begin() + static_cast<std::ptrdiff_t>(got.samples));

    return made;
}

// What becomes of a frame of `format`.
[[nodiscard]] checking::Frame::State state_of(const Bytes& frame, checking::Format format) { return checking::FlacFrames{format}.decoded(frame).state; }

// `count` samples of `depth` bits going from the lowest to the highest and on round.
[[nodiscard]] std::vector<std::int64_t> ramp(std::size_t count, unsigned depth) {
    const std::int64_t low = -(std::int64_t{1} << (depth - 1));
    const std::int64_t span = std::int64_t{1} << depth;
    std::vector<std::int64_t> made(count);

    for (std::size_t at = 0; at < count; ++at) made[at] = low + static_cast<std::int64_t>((at * 2654435761u) % static_cast<std::uint64_t>(span));

    return made;
}

// The FLAC files with the samples ffprobe counts in them.
const std::vector<std::tuple<std::string_view, std::string_view, std::uint64_t>> flacs{
    {"silence", sounds_of::silence, 13230}, {"noise", sounds_of::noise, 8820},       {"fixed", sounds_of::fixed, 13230},
    {"leftside", sounds_of::leftside, 13230}, {"stereo", sounds_of::stereo, 22050},  {"surround", sounds_of::surround, 14400},
    {"mono", sounds_of::mono, 2400},          {"deep", sounds_of::deep, 4410},       {"tone", sounds_of::tone, 96000},
    {"rightside", sounds_of::rightside, 8820}, {"wasted", sounds_of::wasted, 8820},
};

}

TRIAL("Sound check: the CRCs give the check values of the catalogue for \"123456789\"") {
    const Bytes nine = ascii("123456789");

    SAME(checking::crc8(nine), std::uint8_t{0xF4});
    SAME(checking::crc16(nine, 0), std::uint16_t{0xFEE8});
    SAME(checking::crc16(nine, 0xFFFF), std::uint16_t{0xAEE7});
    SAME(checking::crc16_reflected(nine, 0), std::uint16_t{0xBB3D});
    SAME(checking::crc32_ogg(nine, 0), std::uint32_t{0x89A1897F});
}

TRIAL("Sound check: FLAC's MD5 gives the values of RFC 1321, fed whole or in pieces") {
    const auto hexed = [](const std::array<std::byte, 16>& sum) {
        std::string made;

        for (const std::byte one : sum) {
            made += "0123456789abcdef"[std::to_integer<unsigned>(one) >> 4];
            made += "0123456789abcdef"[std::to_integer<unsigned>(one) & 15u];
        }

        return made;
    };
    const auto summed = [&hexed](std::string_view text, std::size_t step) {
        const Bytes raw = ascii(text);
        checking::Md5 sum;

        for (std::size_t at = 0; at < raw.size(); at += step) sum.feed(std::span<const std::byte>{raw}.subspan(at, std::min(step, raw.size() - at)));

        return hexed(sum.done());
    };
    const std::string digits = "12345678901234567890123456789012345678901234567890123456789012345678901234567890";

    SAME(summed("", 1), std::string{"d41d8cd98f00b204e9800998ecf8427e"});
    SAME(summed("abc", 1), std::string{"900150983cd24fb0d6963f7d28e17f72"});
    SAME(summed("message digest", 5), std::string{"f96b697d7cb7938d525a2f31aaf161d0"});
    SAME(summed("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789", 7), std::string{"d174ab98d277d9f5a5611c2c9f419d9f"});
    SAME(summed(digits, 80), std::string{"57edf4a22be3c955ac49da2e2107b67a"});
    SAME(summed(digits, 3), std::string{"57edf4a22be3c955ac49da2e2107b67a"});
}

TRIAL("Sound: FLAC tells its blocks, frames, samples, MD5 and the library that wrote it, and is lossless") {
    const meta::Description got = described(bytes_of(sounds_of::stereo));
    const meta::Stream& sound = lone(got);

    OUGHT(sound.blocking == meta::Blocking{4608, 4608, 4931, 6271});
    SAME(sound.samples, std::optional<std::uint64_t>{22050});
    OUGHT(sound.md5.has_value());
    OUGHT(sound.encoder.starts_with("Lavf"));
    SAME(sound.lossless, std::optional<bool>{true});
    OUGHT(sound.bitrate_mode == meta::BitrateMode::variable);
}

TRIAL("Sound: Vorbis and Opus name their library and count their samples, Opus without pre-skip") {
    const meta::Stream vorbis = lone(described(bytes_of(sounds_of::vorbis)));
    const meta::Stream opus = lone(described(bytes_of(sounds_of::opus)));

    OUGHT(vorbis.encoder.starts_with("Lavf"));
    SAME(vorbis.samples, std::optional<std::uint64_t>{22050});
    OUGHT(opus.encoder.starts_with("Lavf"));
    SAME(opus.samples, std::optional<std::uint64_t>{24000});
}

TRIAL("Sound check: every FLAC file decodes whole to the MD5 of its STREAMINFO") {
    for (const auto& [name, file, samples] : flacs) {
        const Bytes raw = bytes_of(file);
        const meta::Check got = checked(raw);

        if (got.verdict != meta::Check::Verdict::sound) tal::testing::fell(__FILE__, __LINE__, ("not sound: " + std::string{name}).c_str());

        SAME(got.samples, std::optional<std::uint64_t>{samples});
        OUGHT(got.md5 == lone(described(raw)).md5);
        SAME(got.damaged, std::uint64_t{0});
        OUGHT(got.frames > 0);
        OUGHT(got.loudness.has_value());
    }
}

TRIAL("Sound check: FLAC in Ogg decodes whole too; ffmpeg leaves its MD5 empty, so it is unproven") {
    // ffmpeg cannot go back in Ogg to fill STREAMINFO in, so the samples and the MD5 are zeros. The
    // sound is the one of `fixed`, whose MD5 ffmpeg did write.
    const meta::Check got = checked(bytes_of(sounds_of::flac));

    OUGHT(got.verdict == meta::Check::Verdict::unproven);
    SAME(got.samples, std::optional<std::uint64_t>{13230});
    SAME(got.frames, std::uint64_t{3});
    OUGHT(got.md5 == lone(described(bytes_of(sounds_of::fixed))).md5);
    OUGHT(!lone(described(bytes_of(sounds_of::flac))).md5);
}

TRIAL("Sound check: a byte changed in a FLAC frame damages that frame alone, and the next ones decode") {
    Bytes raw = bytes_of(sounds_of::stereo);

    raw[23816] ^= std::byte{0x10};

    const meta::Check got = checked(raw);

    OUGHT(got.verdict == meta::Check::Verdict::damaged);
    SAME(got.damaged, std::uint64_t{1});
    SAME(got.damaged_at, std::optional<std::uint64_t>{20816});
    OUGHT(got.damaged_when == std::chrono::milliseconds{208});
    SAME(got.frames, std::uint64_t{4});
    SAME(got.samples, std::optional<std::uint64_t>{22050 - 4608});
}

TRIAL("Sound check: two damaged FLAC frames are counted, the first one placed") {
    Bytes raw = bytes_of(sounds_of::stereo);

    raw[14551 + 3000] ^= std::byte{0x10};
    raw[27075 + 3000] ^= std::byte{0x10};

    const meta::Check got = checked(raw);

    SAME(got.damaged, std::uint64_t{2});
    SAME(got.damaged_at, std::optional<std::uint64_t>{14551});
    SAME(got.frames, std::uint64_t{3});
}

TRIAL("Sound check: a FLAC frame larger than first asked for is asked for again with more") {
    // STREAMINFO without the largest frame, then one verbatim frame of 32,768 samples of 16 bits,
    // over 64 KiB; without an MD5 the file is unproven.
    Writer info;

    info.put(0x664C6143, 32);
    info.put(0x80000022, 32);
    info.put(32768, 16);
    info.put(32768, 16);
    info.put(0, 24);
    info.put(0, 24);
    info.put(44100, 20);
    info.put(0, 3);
    info.put(15, 5);
    info.put(32768, 36);

    for (int one = 0; one < 16; ++one) info.put(0, 8);

    const std::vector<std::int64_t> samples = ramp(32768, 16);
    Bytes raw = info.bytes();
    const Bytes frame = flac_frame(Header{.block = 15, .depth = 4}, [&samples](Writer& out) { verbatim(out, samples, 16); });

    raw.insert(raw.end(), frame.begin(), frame.end());

    const meta::Check got = checked(raw);

    OUGHT(got.verdict == meta::Check::Verdict::unproven);
    SAME(got.frames, std::uint64_t{1});
    SAME(got.samples, std::optional<std::uint64_t>{32768});
}

TRIAL("Sound check: samples of 12 and 20 bits go into MD5 in two and three bytes, as libFLAC sums them") {
    // The MD5s are Python's hashlib over the samples of `ramp` little-endian in two and three
    // bytes; ffmpeg writes neither depth.
    for (const auto& [depth, code, sum] : std::vector<std::tuple<std::uint16_t, unsigned, std::string_view>>{
             {12, 2, "305f7dc33cb4a1179fe5a0d61b80ec0d"}, {20, 5, "7ba86411d26d2c14c0c5bcb5bc66a965"}}) {
        Writer info;

        info.put(0x664C6143, 32);
        info.put(0x80000022, 32);
        info.put(192, 16);
        info.put(192, 16);
        info.put(0, 24);
        info.put(0, 24);
        info.put(44100, 20);
        info.put(0, 3);
        info.put(depth - 1u, 5);
        info.put(192, 36);

        for (std::size_t at = 0; at < sum.size(); at += 2) info.put(std::stoul(std::string{sum.substr(at, 2)}, nullptr, 16), 8);

        const std::vector<std::int64_t> samples = ramp(192, depth);
        Bytes raw = info.bytes();
        const Bytes frame = flac_frame(Header{.depth = code}, [&samples, depth](Writer& out) { verbatim(out, samples, depth); });

        raw.insert(raw.end(), frame.begin(), frame.end());

        OUGHT(checked(raw).verdict == meta::Check::Verdict::sound);
    }
}

TRIAL("Sound check: a FLAC file cut in its last frame is damaged where that frame starts") {
    Bytes raw = bytes_of(sounds_of::stereo);

    raw.resize(33346 + 1000);

    const meta::Check got = checked(raw);

    OUGHT(got.verdict == meta::Check::Verdict::damaged);
    SAME(got.damaged_at, std::optional<std::uint64_t>{33346});
    SAME(got.frames, std::uint64_t{4});
}

TRIAL("Sound check: an MD5 that disagrees with whole frames is damage without a place; none is unproven") {
    Bytes raw = bytes_of(sounds_of::stereo);

    raw[8 + 18] ^= std::byte{1};

    const meta::Check other = checked(raw);

    OUGHT(other.verdict == meta::Check::Verdict::damaged);
    SAME(other.damaged, std::uint64_t{0});
    OUGHT(!other.damaged_at);

    for (std::size_t at = 8 + 18; at < 8 + 34; ++at) raw[at] = std::byte{0};

    OUGHT(checked(raw).verdict == meta::Check::Verdict::unproven);
    OUGHT(!lone(described(raw)).md5);
}

TRIAL("Sound check: Vorbis and Opus are sound by the CRCs of their pages, a spoiled page is damage") {
    const meta::Check vorbis = checked(bytes_of(sounds_of::vorbis));
    const meta::Check opus = checked(bytes_of(sounds_of::opus));

    OUGHT(vorbis.verdict == meta::Check::Verdict::sound);
    SAME(vorbis.frames, std::uint64_t{3});
    SAME(vorbis.samples, std::optional<std::uint64_t>{22050});
    OUGHT(!vorbis.loudness);
    OUGHT(opus.verdict == meta::Check::Verdict::sound);
    SAME(opus.samples, std::optional<std::uint64_t>{24000});

    Bytes raw = bytes_of(sounds_of::vorbis);

    raw[4500] ^= std::byte{0x01};

    const meta::Check spoiled = checked(raw);

    OUGHT(spoiled.verdict == meta::Check::Verdict::damaged);
    SAME(spoiled.damaged, std::uint64_t{1});
    SAME(spoiled.damaged_at, std::optional<std::uint64_t>{3928});
    SAME(spoiled.frames, std::uint64_t{2});

    // Two spoiled pages in a row are one damage.
    raw[1000] ^= std::byte{0x01};

    const meta::Check both = checked(raw);

    SAME(both.damaged, std::uint64_t{1});
    SAME(both.damaged_at, std::optional<std::uint64_t>{58});
    SAME(both.frames, std::uint64_t{1});

    // A page missing: the next one skips a number.
    Bytes missing = bytes_of(sounds_of::vorbis);

    missing.erase(missing.begin() + 58, missing.begin() + 3928);

    const meta::Check gap = checked(missing);

    OUGHT(gap.verdict == meta::Check::Verdict::damaged);
    SAME(gap.damaged_at, std::optional<std::uint64_t>{58});
    SAME(gap.frames, std::uint64_t{2});
}

TRIAL("Sound: MP3 tells its version, layer, mode and the LAME tag's delay and padding, so its samples are exact") {
    const meta::Description got = described(bytes_of(sounds_of::vbr));
    const meta::Stream& sound = lone(got);

    OUGHT(sound.mpeg.has_value());
    OUGHT(sound.mpeg->version == meta::Mpeg::Version::one);
    SAME(sound.mpeg->layer, std::uint8_t{3});
    OUGHT(sound.mpeg->mode == meta::Mpeg::Mode::joint);
    SAME(sound.mpeg->delay, std::optional<std::uint16_t>{576});
    OUGHT(!sound.mpeg->track_gain && !sound.mpeg->album_gain && !sound.mpeg->peak);
    SAME(sound.samples, std::optional<std::uint64_t>{22050});
    OUGHT(got.properties.duration == std::chrono::milliseconds{500});
    OUGHT(!sound.mpeg->guarded);

    const meta::Stream small = lone(described(bytes_of(sounds_of::cbr)));

    OUGHT(small.mpeg->version == meta::Mpeg::Version::two);
    OUGHT(small.mpeg->mode == meta::Mpeg::Mode::mono);
    SAME(small.samples, std::optional<std::uint64_t>{11025});
}

TRIAL("Sound: the ReplayGain of the LAME tag, its sign and the peak") {
    Bytes raw = bytes_of(sounds_of::vbr);
    const std::size_t lame = 45 + 4 + 32 + 120;

    // The peak 0.5 (2^22), the track -7.9 dB (name 1, by the user, sign, 79), the album +2.5 dB
    // (name 2, 25).
    for (const auto& [at, value] : std::vector<std::pair<std::size_t, std::uint8_t>>{
             {11, 0x00}, {12, 0x40}, {13, 0x00}, {14, 0x00}, {15, 0x2E}, {16, 0x4F}, {17, 0x48}, {18, 0x19}})
        raw[lame + at] = static_cast<std::byte>(value);

    const meta::Mpeg mpeg = *lone(described(raw)).mpeg;

    OUGHT(near(mpeg.peak, 0.5, 1e-9));
    OUGHT(near(mpeg.track_gain, -7.9, 1e-9));
    OUGHT(near(mpeg.album_gain, 2.5, 1e-9));
    OUGHT(checked(raw).verdict == meta::Check::Verdict::damaged);
}

TRIAL("Sound check: MP3 by LAME is sound by the CRCs of its tag and its music, frame by frame") {
    const meta::Check got = checked(bytes_of(sounds_of::vbr));

    OUGHT(got.verdict == meta::Check::Verdict::sound);
    SAME(got.frames, std::uint64_t{21});
    SAME(got.samples, std::optional<std::uint64_t>{22050});
    OUGHT(!got.md5);
    OUGHT(!got.loudness);
    OUGHT(checked(bytes_of(sounds_of::cbr)).verdict == meta::Check::Verdict::sound);
}

TRIAL("Sound check: MP3 with a byte changed, bytes between frames or its end cut off is damaged") {
    Bytes changed = bytes_of(sounds_of::vbr);

    changed[1816 + 100] ^= std::byte{0x04};

    const meta::Check music = checked(changed);

    OUGHT(music.verdict == meta::Check::Verdict::damaged);
    SAME(music.frames, std::uint64_t{21});
    OUGHT(!music.damaged_at);

    Bytes between = bytes_of(sounds_of::vbr);
    const Bytes junk = ascii("garbage");

    between.insert(between.begin() + 1816, junk.begin(), junk.end());

    const meta::Check moved = checked(between);

    OUGHT(moved.verdict == meta::Check::Verdict::damaged);
    SAME(moved.damaged_at, std::optional<std::uint64_t>{1816});
    SAME(moved.frames, std::uint64_t{21});

    Bytes cut = bytes_of(sounds_of::vbr);

    cut.resize(4574 + 50);

    const meta::Check short_one = checked(cut);

    OUGHT(short_one.verdict == meta::Check::Verdict::damaged);
    SAME(short_one.damaged_at, std::optional<std::uint64_t>{4574});
    SAME(short_one.frames, std::uint64_t{20});

    // The cut frame, one frame less than Xing says, and less music than the LAME tag says.
    SAME(short_one.damaged, std::uint64_t{3});

    // Bytes before the last frame: it is found again although no frame follows it.
    Bytes last = bytes_of(sounds_of::vbr);

    last.insert(last.begin() + 4574, junk.begin(), junk.end());

    const meta::Check before_last = checked(last);

    SAME(before_last.damaged_at, std::optional<std::uint64_t>{4574});
    SAME(before_last.frames, std::uint64_t{21});
}

TRIAL("Sound check: guarded MPEG-1 frames are held to their CRC, and without LAME the stream is unproven") {
    // MPEG-1 layer III, 32 kb/s at 32 kHz (144 bytes), mono, copyrighted, original, emphasis 50/15
    // µs; guarded (protection bit 0) and not.
    const Bytes guarded = framed({0xFF, 0xFA, 0x18, 0xCD}, 144, 17, 0x00);
    const Bytes plain = framed({0xFF, 0xFB, 0x18, 0xCD}, 144, 17, 0x00);
    const meta::Description got = described(repeated(guarded, 4));
    const meta::Mpeg& mpeg = *lone(got).mpeg;

    OUGHT(mpeg.guarded);
    OUGHT(mpeg.copyrighted);
    OUGHT(mpeg.original);
    SAME(mpeg.emphasis, std::uint8_t{1});
    OUGHT(mpeg.mode == meta::Mpeg::Mode::mono);

    const meta::Mpeg own = *lone(described(repeated(framed({0xFF, 0xFB, 0x18, 0xC4}, 144, 17, 0x00), 3))).mpeg;

    OUGHT(!own.copyrighted);
    OUGHT(own.original);
    SAME(own.emphasis, std::uint8_t{0});

    const meta::Check whole = checked(repeated(guarded, 4));

    OUGHT(whole.verdict == meta::Check::Verdict::unproven);
    SAME(whole.frames, std::uint64_t{4});
    SAME(whole.samples, std::optional<std::uint64_t>{4 * 1152});

    Bytes broken = repeated(guarded, 4);

    broken[2 * 144 + 10] ^= std::byte{0x80};

    const meta::Check one = checked(broken);

    OUGHT(one.verdict == meta::Check::Verdict::damaged);
    SAME(one.damaged_at, std::optional<std::uint64_t>{2 * 144});
    SAME(one.frames, std::uint64_t{4});

    // A guarded Info frame: its header stands after the CRC, and the frames it counts are exact.
    Bytes informed = guarded;
    const Bytes info = ascii("Info");

    std::copy(info.begin(), info.end(), informed.begin() + 4 + 2 + 17);
    informed[4 + 2 + 17 + 7] = std::byte{1};
    informed[4 + 2 + 17 + 11] = std::byte{3};

    const Bytes counted = [&] {
        Bytes made = informed;
        const Bytes rest = repeated(guarded, 3);

        made.insert(made.end(), rest.begin(), rest.end());

        return made;
    }();

    OUGHT(described(counted).properties.duration == std::chrono::milliseconds{108});
    SAME(checked(counted).frames, std::uint64_t{3});

    Bytes unguarded = repeated(plain, 4);

    unguarded[2 * 144 + 10] ^= std::byte{0x80};

    OUGHT(checked(unguarded).verdict == meta::Check::Verdict::unproven);
}

TRIAL("Sound: MPEG 2.5 at 11,025 Hz, dual channel") {
    // Layer III of MPEG 2.5 (version bits 00), 64 kb/s at 11,025 Hz: 576 samples, 417 bytes.
    const meta::Description got = described(repeated(framed({0xFF, 0xE3, 0x80, 0x80}, 417, 17, 0x00), 3));
    const meta::Stream& sound = lone(got);

    OUGHT(sound.mpeg->version == meta::Mpeg::Version::two_half);
    OUGHT(sound.mpeg->mode == meta::Mpeg::Mode::dual);
    SAME(got.properties.rate, std::optional<std::uint32_t>{11025});
    SAME(checked(repeated(framed({0xFF, 0xE3, 0x80, 0x80}, 417, 17, 0x00), 3)).samples, std::optional<std::uint64_t>{3 * 576});
}

TRIAL("Sound check: other files are not supported, and the progress counts the bytes read") {
    OUGHT(checked(ascii("%PDF-1.7 nothing of sound here")).verdict == meta::Check::Verdict::unsupported);
    OUGHT(checked(Bytes(70000, std::byte{0x55})).verdict == meta::Check::Verdict::unsupported);

    tal::Loop loop;
    const Bytes raw = bytes_of(sounds_of::stereo);
    meta::Held from{raw};
    tal::Progress progress;

    (void)tal::wait(loop, meta::checked(from, progress));

    SAME(progress.total(), std::uint64_t{raw.size()});
    SAME(progress.done(), std::uint64_t{raw.size()});
}

TRIAL("Loudness: a sine of 1 kHz at -23 dBFS is -23.0 LUFS at 48 and 44.1 kHz, its peak -23 dBFS") {
    for (const std::uint32_t rate : {48000u, 44100u}) {
        const meta::Loudness got = measured({sine(5, -23, 2, rate)}, 2, rate);

        OUGHT(near(got.integrated, -23.0, 0.1));
        OUGHT(near(got.peak, std::pow(10.0, -23.0 / 20.0), 1e-4));
    }
}

TRIAL("Loudness: the gates leave out silence and what is 10 LU below the rest") {
    // EBU Tech 3341, case 3, at a quarter of its length: -36, -23 and -36 dBFS is -23.0 LUFS; the
    // blocks across the steps pull it down by some 0.05 LU.
    const auto quiet = sine(2.5, -36, 2, 48000);
    const auto loud = sine(15, -23, 2, 48000);
    const std::vector<std::vector<std::int64_t>> silence(2, std::vector<std::int64_t>(120000, 0));

    OUGHT(near(measured({quiet, loud, quiet}, 2, 48000).integrated, -23.0, 0.1));
    OUGHT(near(measured({silence, loud, silence}, 2, 48000).integrated, -23.0, 0.1));
    OUGHT(!measured({silence}, 2, 48000).integrated);
    OUGHT(!measured({sine(1, -80, 2, 48000)}, 2, 48000).integrated);
    OUGHT(!measured({sine(0.3, -23, 2, 48000)}, 2, 48000).integrated);
}

TRIAL("Loudness: surround channels weigh +1.5 dB and LFE nothing") {
    // The sine alone in one channel is 3 dB below the same in two: -26.0 LUFS in front, -24.5 at
    // the back.
    const auto sound = sine(3, -23, 1, 48000).front();
    const std::vector<std::int64_t> none(sound.size(), 0);
    std::vector<std::vector<std::int64_t>> front(6, none);
    std::vector<std::vector<std::int64_t>> back(6, none);
    std::vector<std::vector<std::int64_t>> low(6, none);

    front[0] = sound;
    back[4] = sound;
    low[3] = sound;

    OUGHT(near(measured({front}, 6, 48000).integrated, -26.0, 0.1));
    OUGHT(near(measured({back}, 6, 48000).integrated, -26.0 + 10.0 * std::log10(1.41), 0.1));
    OUGHT(!measured({low}, 6, 48000).integrated);
}

TRIAL("Loudness: an album from the histograms of its tracks is within 0.05 LU of measuring them in one") {
    const auto first = sine(3, -20, 2, 48000);
    const auto second = sine(4, -30, 2, 48000);
    const std::vector<meta::Loudness> parts{measured({first}, 2, 48000), measured({second}, 2, 48000)};
    const meta::Loudness album = meta::together(parts);
    const meta::Loudness whole = measured({first, second}, 2, 48000);

    OUGHT(album.integrated && whole.integrated);
    OUGHT(std::abs(*album.integrated - *whole.integrated) < 0.05);
    OUGHT(near(album.peak, std::pow(10.0, -20.0 / 20.0), 1e-4));
    OUGHT(!meta::together({}).integrated);

    // A track 20 LU quieter falls under the album's relative gate.
    const std::vector<meta::Loudness> gated{measured({first}, 2, 48000), measured({sine(4, -40, 2, 48000)}, 2, 48000)};

    OUGHT(near(meta::together(gated).integrated, -20.0, 0.1));
}

TRIAL("Loudness of files: the tone is -23.0 LUFS and the stereo file -26.8, as ffmpeg's ebur128 says") {
    const meta::Check tone = checked(bytes_of(sounds_of::tone));
    const meta::Check stereo = checked(bytes_of(sounds_of::stereo));

    OUGHT(near(tone.loudness->integrated, -23.0, 0.1));
    OUGHT(near(tone.loudness->peak, std::pow(10.0, -23.0 / 20.0), 1e-3));
    OUGHT(near(stereo.loudness->integrated, -26.8, 0.1));
    OUGHT(near(20.0 * std::log10(stereo.loudness->peak), -24.2, 0.1));
}

TRIAL("Sound check: the whole way through a file on a disk in memory") {
    tal::defaults().set<tal::fs::Files>(std::make_shared<tal::fs::Memory>());

    tal::Loop loop;
    const tal::Path file{"/tone.flac"};
    tal::Progress progress;

    tal::wait(loop, tal::fs::write(file, bytes_of(sounds_of::tone)));

    const meta::Check got = tal::wait(loop, meta::checked(file, progress));

    tal::defaults().clear<tal::fs::Files>();

    OUGHT(got.verdict == meta::Check::Verdict::sound);
    SAME(got.samples, std::optional<std::uint64_t>{96000});
}

TRIAL("FLAC frames: every code of the block size, the explicit ones as one less") {
    const std::vector<std::tuple<unsigned, std::uint64_t, std::size_t>> codes{
        {1, 0, 192}, {2, 0, 576}, {3, 0, 1152}, {4, 0, 2304}, {5, 0, 4608}, {6, 99, 100}, {7, 999, 1000}, {8, 0, 256}, {9, 0, 512}, {12, 0, 4096}, {15, 0, 32768}};

    for (const auto& [code, more, size] : codes) {
        const std::vector<std::int64_t> samples = ramp(size, 8);
        const Bytes frame = flac_frame(Header{.block = code, .block_more = more, .depth = 1}, [&samples](Writer& out) { verbatim(out, samples, 8); });

        OUGHT(decoded(frame, {44100, 1, 8}) == std::vector<std::vector<std::int64_t>>{samples});
    }

    OUGHT(state_of(flac_frame(Header{.block = 0, .depth = 1}, [](Writer&) {}), {44100, 1, 8}) == checking::Frame::State::broken);
}

TRIAL("FLAC frames: every code of the rate, and a rate other than the stream's is broken") {
    const std::vector<std::tuple<unsigned, std::uint64_t, std::uint32_t>> codes{
        {1, 0, 88200}, {2, 0, 176400}, {3, 0, 192000}, {4, 0, 8000},  {5, 0, 16000},     {6, 0, 22050},     {7, 0, 24000},
        {8, 0, 32000}, {9, 0, 44100},  {10, 0, 48000}, {11, 0, 96000}, {12, 44, 44000}, {13, 22050, 22050}, {14, 4410, 44100}};
    const std::vector<std::int64_t> samples = ramp(192, 8);
    const auto frame = [&samples](unsigned code, std::uint64_t more) {
        return flac_frame(Header{.rate = code, .rate_more = more, .depth = 1}, [&samples](Writer& out) { verbatim(out, samples, 8); });
    };

    for (const auto& [code, more, rate] : codes) {
        OUGHT(decoded(frame(code, more), {rate, 1, 8}).has_value());
        OUGHT(state_of(frame(code, more), {rate + 1, 1, 8}) == checking::Frame::State::broken);
    }

    OUGHT(decoded(frame(0, 0), {12345, 1, 8}).has_value());
    OUGHT(state_of(frame(15, 0), {44100, 1, 8}) == checking::Frame::State::broken);
}

TRIAL("FLAC frames: every code of the depth, the extremes of each, and a depth other than the stream's is broken") {
    for (const auto& [code, depth] : std::vector<std::pair<unsigned, std::uint16_t>>{{1, 8}, {2, 12}, {4, 16}, {5, 20}, {6, 24}, {7, 32}}) {
        const std::vector<std::int64_t> samples{-(std::int64_t{1} << (depth - 1)), (std::int64_t{1} << (depth - 1)) - 1, 0, -1, 1};
        const Bytes frame = flac_frame(Header{.depth = code}, [&samples, depth](Writer& out) { verbatim(out, std::vector<std::int64_t>(192, samples[0]), depth); });
        const Bytes varied = flac_frame(Header{.block = 6, .block_more = 4, .depth = code}, [&samples, depth](Writer& out) { verbatim(out, samples, depth); });

        OUGHT(decoded(frame, {44100, 1, depth}).has_value());
        OUGHT(decoded(varied, {44100, 1, depth}) == std::vector<std::vector<std::int64_t>>{samples});
        OUGHT(state_of(varied, {44100, 1, static_cast<std::uint16_t>(depth == 8 ? 16 : 8)}) == checking::Frame::State::broken);
    }

    const std::vector<std::int64_t> samples = ramp(192, 16);

    OUGHT(decoded(flac_frame(Header{.depth = 0}, [&samples](Writer& out) { verbatim(out, samples, 16); }), {44100, 1, 16}).has_value());
    OUGHT(state_of(flac_frame(Header{.depth = 3}, [&samples](Writer& out) { verbatim(out, samples, 16); }), {44100, 1, 16}) == checking::Frame::State::broken);
}

TRIAL("FLAC frames: the coded number of one to seven bytes; a stray or a missing continuation is broken") {
    const std::vector<std::int64_t> samples = ramp(192, 8);
    const auto frame = [&samples](std::vector<std::uint8_t> number) { return flac_frame(Header{.depth = 1, .number = std::move(number)}, [&samples](Writer& out) { verbatim(out, samples, 8); }); };

    for (const std::vector<std::uint8_t>& number : std::vector<std::vector<std::uint8_t>>{
             {0x7F}, {0xC2, 0x80}, {0xE0, 0xA0, 0x80}, {0xF0, 0x90, 0x80, 0x80}, {0xF8, 0x88, 0x80, 0x80, 0x80}, {0xFC, 0x84, 0x80, 0x80, 0x80, 0x80},
             {0xFE, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80}})
        OUGHT(decoded(frame(number), {44100, 1, 8}).has_value());

    for (const std::vector<std::uint8_t>& number : std::vector<std::vector<std::uint8_t>>{{0x80}, {0xFF}, {0xC2, 0x00}, {0xE0, 0xA0, 0xC0}})
        OUGHT(state_of(frame(number), {44100, 1, 8}) == checking::Frame::State::broken);
}

TRIAL("FLAC frames: a wrong sync, reserved bit, CRC or channel count is broken, a short frame cut") {
    const std::vector<std::int64_t> samples = ramp(192, 8);
    const auto write = [&samples](Writer& out) { verbatim(out, samples, 8); };
    const checking::Format format{44100, 1, 8};
    const Bytes whole = flac_frame(Header{.depth = 1}, write);

    OUGHT(decoded(whole, format).has_value());
    OUGHT(checking::FlacFrames{format}.heads(whole));
    OUGHT(state_of(flac_frame(Header{.depth = 1, .sync = 0x3FFC}, write), format) == checking::Frame::State::broken);
    OUGHT(state_of(flac_frame(Header{.depth = 1, .reserved = 1}, write), format) == checking::Frame::State::broken);
    OUGHT(state_of(flac_frame(Header{.depth = 1}, write, true), format) == checking::Frame::State::broken);
    OUGHT(!checking::FlacFrames{format}.heads(flac_frame(Header{.depth = 1}, write, true)));
    OUGHT(state_of(flac_frame(Header{.depth = 1}, write, false, true), format) == checking::Frame::State::broken);
    OUGHT(state_of(flac_frame(Header{.assignment = 1, .depth = 1}, write), format) == checking::Frame::State::broken);
    OUGHT(state_of(flac_frame(Header{.assignment = 11, .depth = 1}, write), {44100, 2, 8}) == checking::Frame::State::broken);
    OUGHT(state_of(Bytes(whole.begin(), whole.end() - 1), format) == checking::Frame::State::cut);

    // A residual coded by a method of the reserved two.
    const Bytes reserved = flac_frame(Header{.depth = 1}, [](Writer& out) {
        out.put(0, 1);
        out.put(8, 6);
        out.put(0, 1);
        out.put(2, 2);
        out.put(0, 4);
        out.put(0, 5);

        for (int one = 0; one < 192; ++one) out.unary(0);
    });

    OUGHT(state_of(reserved, format) == checking::Frame::State::broken);
    OUGHT(state_of(Bytes(whole.begin(), whole.begin() + 3), format) == checking::Frame::State::cut);
}

TRIAL("FLAC frames: constant, fixed of each order, LPC, escaped and 5-bit partitions, wasted bits") {
    const checking::Format format{44100, 1, 16};
    const std::vector<std::int64_t> warm{100, -50, 25, 7};

    // Fixed predictors of each order: the warm-up, then the residual on the prediction.
    for (unsigned order = 0; order <= 4; ++order) {
        std::vector<std::int64_t> wanted(warm.begin(), warm.begin() + order);
        std::vector<std::int64_t> values(192 - order);

        for (std::size_t at = 0; at < values.size(); ++at) values[at] = static_cast<std::int64_t>(at % 9) - 4;

        for (std::size_t at = order; at < 192; ++at) {
            const std::int64_t* s = wanted.data() + at;
            const std::int64_t guess = order == 0 ? 0 : order == 1 ? s[-1] : order == 2 ? 2 * s[-1] - s[-2] : order == 3 ? 3 * s[-1] - 3 * s[-2] + s[-3] : 4 * s[-1] - 6 * s[-2] + 4 * s[-3] - s[-4];

            wanted.push_back(guess + values[at - order]);
        }

        const Bytes frame = flac_frame(Header{.depth = 4}, [&](Writer& out) {
            out.put(0, 1);
            out.put(8 + order, 6);
            out.put(0, 1);

            for (unsigned one = 0; one < order; ++one) out.put_signed(warm[one], 16);

            residual(out, 0, {2u, 3u}, 0, order, values);
        });

        OUGHT(decoded(frame, format) == std::vector<std::vector<std::int64_t>>{wanted});
    }

    // LPC of order 3, precision 12, shift 5, in four partitions: one escaped to 6 raw bits, one of
    // zeros at parameter 0, and with 5-bit parameters one over 15.
    const std::vector<std::int64_t> coefficients{40, -20, 9};
    std::vector<std::int64_t> values(192 - 3);

    for (std::size_t at = 0; at < values.size(); ++at) values[at] = static_cast<std::int64_t>(at % 13) - 6;

    for (std::size_t at = 48 - 3; at < 96 - 3; ++at) values[at] = 0;

    std::vector<std::int64_t> wanted{300, -200, 100};

    for (std::size_t at = 3; at < 192; ++at) {
        const std::int64_t sum = coefficients[0] * wanted[at - 1] + coefficients[1] * wanted[at - 2] + coefficients[2] * wanted[at - 3];

        wanted.push_back((sum >> 5) + values[at - 3]);
    }

    for (const unsigned method : {0u, 1u}) {
        const Bytes frame = flac_frame(Header{.depth = 4}, [&](Writer& out) {
            out.put(0, 1);
            out.put(32 + 3 - 1, 6);
            out.put(0, 1);

            for (unsigned one = 0; one < 3; ++one) out.put_signed(wanted[one], 16);

            out.put(12 - 1, 4);
            out.put(5, 5);

            for (const std::int64_t one : coefficients) out.put_signed(one, 12);

            residual(out, method, {std::nullopt, 0u, method == 0 ? 3u : 17u, 2u}, 6, 3, values);
        });

        OUGHT(decoded(frame, format) == std::vector<std::vector<std::int64_t>>{wanted});
    }

    // A constant, and samples with three zero bits at the bottom stored without them.
    const Bytes constant = flac_frame(Header{.depth = 4}, [](Writer& out) {
        out.put(0, 8);
        out.put_signed(-1234, 16);
    });
    const std::vector<std::int64_t> small = ramp(192, 13);
    std::vector<std::int64_t> shifted(small.size());

    for (std::size_t at = 0; at < small.size(); ++at) shifted[at] = small[at] * 8;

    const Bytes wasted = flac_frame(Header{.depth = 4}, [&small](Writer& out) {
        out.put(0, 1);
        out.put(1, 6);
        out.put(1, 1);
        out.unary(2);

        for (const std::int64_t one : small) out.put_signed(one, 13);
    });

    OUGHT(decoded(constant, format) == std::vector<std::vector<std::int64_t>>{std::vector<std::int64_t>(192, -1234)});
    OUGHT(decoded(wasted, format) == std::vector<std::vector<std::int64_t>>{shifted});
}

TRIAL("FLAC frames: left and side, side and right, mid and side, the side one bit wider") {
    const std::vector<std::int64_t> left{32767, -32768, 5, -6, 0, 1};
    const std::vector<std::int64_t> right{-32768, 32767, 4, 7, -1, 1};
    std::vector<std::int64_t> side(left.size());
    std::vector<std::int64_t> mid(left.size());

    for (std::size_t at = 0; at < left.size(); ++at) {
        side[at] = left[at] - right[at];
        mid[at] = (left[at] + right[at]) >> 1;
    }

    const std::vector<std::tuple<unsigned, std::vector<std::int64_t>, unsigned, std::vector<std::int64_t>, unsigned>> stereo{
        {8, left, 16, side, 17}, {9, side, 17, right, 16}, {10, mid, 16, side, 17}};

    for (const auto& [assignment, first, first_depth, second, second_depth] : stereo) {
        const Bytes frame = flac_frame(Header{.block = 6, .block_more = 5, .assignment = assignment, .depth = 4}, [&](Writer& out) {
            verbatim(out, first, first_depth);
            verbatim(out, second, second_depth);
        });

        OUGHT(decoded(frame, {44100, 2, 16}) == (std::vector<std::vector<std::int64_t>>{left, right}));
    }
}
