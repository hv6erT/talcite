#include "checking.hpp"
#include "tagging.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>

// Properties of an MPEG audio stream (MP3, MP2, MP1), ported from talcite-adapters' tags. There are
// no tags here: they sit around the stream (ID3v2 before it, APE and ID3v1 after it), and `gather`
// reads them. This file computes the duration and bitrate from the first frame: from a Xing or Info
// header (LAME, variable bitrate), from a VBRI header (Fraunhofer), and without them from the
// stream size at a constant bitrate, because that is all that is known without walking the whole
// file. The header also gives the bitrate's mode (Xing and VBRI variable, Info and none constant),
// the LAME tag after Xing or Info the encoder and its settings (`read_lame`), and the frames of the
// first `glanced` bytes of sound whether joint stereo is mid/side or intensity stereo.
//
// A first frame is accepted only when a second one of the same version, layer and sample rate
// follows it: the bytes FF Ex occur in garbage before the stream, in pictures embedded without a
// tag and in leftover padding, but two matching frames in a row do not occur by chance.
namespace tal::meta::tagging {

namespace {

// How many bytes from the start of the stream are searched for the first frame: enough to cover the
// garbage that programs leave before the stream.
constexpr std::size_t searched = 64 * 1024;

// The bytes of the first frames of sound whose modes say whether joint stereo is mid/side or
// intensity stereo.
constexpr std::size_t glanced = 64 * 1024;

constexpr std::array<std::array<std::uint16_t, 15>, 3> first{{
    {0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448},
    {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384},
    {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320},
}};

constexpr std::array<std::array<std::uint16_t, 15>, 2> later{{
    {0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256},
    {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160},
}};

constexpr std::array<std::array<std::uint32_t, 3>, 3> rates{{
    {44100, 48000, 32000},
    {22050, 24000, 16000},
    {11025, 12000, 8000},
}};

// What the first frame says beyond its header: from a Xing or Info header the number of frames
// and the bytes of the stream, from a VBRI header the same, and from the LAME tag after Xing or
// Info its CRCs and what the encoder knew (`read_lame`).
struct Info {
    bool xing = false;
    std::optional<std::uint32_t> frames;
    std::optional<std::uint32_t> sized;
    std::optional<std::uint32_t> quality;
    std::optional<std::size_t> lame_at;
    std::optional<std::uint16_t> delay;
    std::optional<std::uint16_t> padding;
    std::optional<double> track_gain;
    std::optional<double> album_gain;
    std::optional<double> peak;
    std::optional<std::uint32_t> music;
    std::uint16_t music_crc = 0;
    std::uint16_t tag_crc = 0;
};

// A ReplayGain field of the LAME tag: three bits of its name (1 for the track, 2 for the album),
// three of who set it, the sign and the gain in tenths of a decibel. None when the name differs or
// the field is empty.
[[nodiscard]] std::optional<double> gain_of(std::uint32_t field, std::uint32_t name) {
    if ((field >> 13) != name) return std::nullopt;

    const double made = static_cast<double>(field & 0x1FFu) / 10.0;

    return (field & 0x200u) != 0 ? -made : made;
}

// The encoder of the LAME tag at `at` of the first frame (its first nine bytes, "LAME3.100" or
// ffmpeg's "Lavc60.31") and its settings, as MediaInfo writes them, by its VBR method: "-b" and the
// bitrate of the frame for CBR, "--abr" and its bitrate for ABR, "-V" and "-q" of the quality in
// Xing (`quality`) for VBR (with "--vbr-old" for the old method), then "-lowpass" of its lowpass
// in kilohertz. The method also sets the mode of the bitrate. Nothing without four letters first.
// The rest of the tag goes into `info`: the peak (2^23 is full scale), the gains of the track and
// the album, the delay and the padding the encoder added (gapless playback), the length of the
// music and its CRC, and the CRC of the frame up to the tag's own.
void read_lame(std::span<const std::byte> frame, std::size_t at, std::uint32_t bitrate, Info& info, Stream& into) {
    if (at + 21 > frame.size()) return;

    std::string encoder;

    for (std::size_t one = 0; one < 9; ++one) {
        const auto letter = static_cast<char>(std::to_integer<unsigned>(frame[at + one]));

        if (letter < 0x20 || letter > 0x7E) break;

        encoder += letter;
    }

    if (encoder.size() < 4 || !std::all_of(encoder.begin(), encoder.begin() + 4, [](char one) { return (one >= 'A' && one <= 'Z') || (one >= 'a' && one <= 'z'); }))
        return;

    while (!encoder.empty() && encoder.back() == ' ') encoder.pop_back();

    const unsigned method = std::to_integer<unsigned>(frame[at + 9]) & 0x0Fu;
    const unsigned lowpass = std::to_integer<unsigned>(frame[at + 10]);
    const unsigned average = std::to_integer<unsigned>(frame[at + 20]);
    std::string settings;

    if (method == 1 || method == 8) {
        settings = "-b " + std::to_string(bitrate);
        into.bitrate_mode = BitrateMode::constant;
    } else if (method == 2 || method == 9) {
        settings = "--abr " + std::to_string(average);
        into.bitrate_mode = BitrateMode::variable;
    } else if (method >= 3 && method <= 5) {
        if (info.quality && *info.quality <= 100) settings = "-V " + std::to_string((100 - *info.quality) / 10) + " -q " + std::to_string((100 - *info.quality) % 10);

        if (method == 3) settings += settings.empty() ? "--vbr-old" : " --vbr-old";

        into.bitrate_mode = BitrateMode::variable;
    }

    if (lowpass > 0 && !settings.empty())
        settings += " -lowpass " + std::to_string(lowpass / 10) + (lowpass % 10 == 0 ? std::string{} : "." + std::to_string(lowpass % 10));

    into.encoder = std::move(encoder);
    into.settings = std::move(settings);
    info.lame_at = at;

    if (at + 36 > frame.size()) return;

    const std::uint32_t peak = be32_of(frame, at + 11);
    const std::uint32_t gains = be32_of(frame, at + 15);
    const std::uint32_t gapless = be32_of(frame, at + 20) & 0xFFFFFFu;

    if (peak > 0) info.peak = static_cast<double>(peak) / static_cast<double>(1u << 23);

    info.track_gain = gain_of(gains >> 16, 1);
    info.album_gain = gain_of(gains & 0xFFFFu, 2);
    info.delay = static_cast<std::uint16_t>(gapless >> 12);
    info.padding = static_cast<std::uint16_t>(gapless & 0xFFFu);
    info.music = be32_of(frame, at + 28);
    info.music_crc = static_cast<std::uint16_t>(be32_of(frame, at + 32) >> 16);
    info.tag_crc = static_cast<std::uint16_t>(be32_of(frame, at + 32) & 0xFFFFu);
}

struct Header {
    int version = 1;
    int layer = 3;
    std::uint32_t bitrate = 0;
    std::uint32_t rate = 0;
    bool mono = false;
    std::uint32_t samples = 0;
    std::uint32_t length = 0;
    std::uint32_t mode = 0;
    std::uint32_t extension = 0;
    bool guarded = false;
    bool copyrighted = false;
    bool original = false;
    std::uint8_t emphasis = 0;
};

// Version: 0 is MPEG 1, 1 is MPEG 2, 2 is MPEG 2.5. The "free" bitrate (index 0) is rejected:
// without a bitrate there is no frame length, and music does not use it. A frame is guarded when
// its protection bit is zero: CRC-16 follows the header.
[[nodiscard]] std::optional<Header> header(std::uint32_t word) {
    if ((word >> 21) != 0x7FF) return std::nullopt;

    const std::uint32_t version_bits = (word >> 19) & 3u;
    const std::uint32_t layer_bits = (word >> 17) & 3u;
    const std::uint32_t bitrate_bits = (word >> 12) & 15u;
    const std::uint32_t rate_bits = (word >> 10) & 3u;

    if (version_bits == 1 || layer_bits == 0 || bitrate_bits == 0 || bitrate_bits == 15 || rate_bits == 3)
        return std::nullopt;

    Header made;

    const int version = version_bits == 3 ? 0 : version_bits == 2 ? 1 : 2;

    made.version = version;
    made.layer = 4 - static_cast<int>(layer_bits);
    made.bitrate = version == 0 ? first[static_cast<std::size_t>(made.layer - 1)][bitrate_bits]
                                : later[made.layer == 1 ? 0 : 1][bitrate_bits];
    made.rate = rates[static_cast<std::size_t>(version)][rate_bits];
    made.mode = (word >> 6) & 3u;
    made.extension = (word >> 4) & 3u;
    made.mono = made.mode == 3;
    made.guarded = ((word >> 16) & 1u) == 0;
    made.copyrighted = ((word >> 3) & 1u) != 0;
    made.original = ((word >> 2) & 1u) != 0;
    made.emphasis = static_cast<std::uint8_t>(word & 3u);

    const std::uint32_t padding = (word >> 9) & 1u;

    if (made.layer == 1) {
        made.samples = 384;
        made.length = (12 * made.bitrate * 1000 / made.rate + padding) * 4;
    } else {
        made.samples = made.layer == 3 && version != 0 ? 576 : 1152;
        made.length = made.samples / 8 * made.bitrate * 1000 / made.rate + padding;
    }

    return made;
}

// Whether two frame headers belong to one stream: the same version, layer and sample rate.
[[nodiscard]] bool fellow(const Header& one, const Header& two) {
    return one.version == two.version && one.layer == two.layer && one.rate == two.rate;
}

// The length of the side information of layer III, which the CRC of a guarded frame covers and
// after which Xing or Info stands: it depends on the version and the number of channels.
[[nodiscard]] std::size_t side_of(const Header& one) { return one.version == 0 ? (one.mono ? 17 : 32) : (one.mono ? 9 : 17); }

// Where the first frame of the stream from `began` to `end` of `from` starts, with its header.
// A frame is accepted only when a second one of the same kind follows it, or when it ends the
// stream exactly.
[[nodiscard]] Task<std::optional<std::pair<Header, std::uint64_t>>> first_frame(Reader& from, std::uint64_t began, std::uint64_t end) {
    const Bytes head = co_await from.read(began, static_cast<std::size_t>(std::min<std::uint64_t>(searched + 4, end - began)));
    const std::span<const std::byte> all{head};

    for (std::size_t at = 0; at + 4 <= all.size(); ++at) {
        if (std::to_integer<int>(all[at]) != 0xFF) continue;

        const std::optional<Header> one = header(be32_of(all, at));

        if (!one) continue;

        const std::uint64_t next = began + at + one->length;

        if (next == end) co_return std::pair{*one, began + at};

        if (next + 4 > end) continue;

        // The second header is usually among the bytes searched; past them it is read alone.
        std::uint32_t word = 0;

        if (next - began + 4 <= all.size()) {
            word = be32_of(all, static_cast<std::size_t>(next - began));
        } else {
            const Bytes four = co_await from.read(next, 4);

            word = be32_of(four, 0);
        }

        const std::optional<Header> two = header(word);

        if (two && fellow(*one, *two)) co_return std::pair{*one, began + at};
    }

    co_return std::nullopt;
}

// What the first frame `bytes` with header `one` holds beyond its sound: Xing or Info, VBRI and the
// LAME tag. The encoder and the bitrate's mode go into `into`.
[[nodiscard]] Info info_of(std::span<const std::byte> bytes, const Header& one, Stream& into) {
    Info made;

    // Xing/Info follows the side information (and the CRC of a guarded frame).
    const std::size_t xing = 4 + (one.guarded ? 2 : 0) + side_of(one);

    into.bitrate_mode = BitrateMode::constant;

    if (bytes.size() >= xing + 16 &&
        (std::memcmp(bytes.data() + xing, "Xing", 4) == 0 || std::memcmp(bytes.data() + xing, "Info", 4) == 0)) {
        const std::uint32_t flags = be32_of(bytes, xing + 4);
        std::size_t at = xing + 8;

        made.xing = true;

        if (std::memcmp(bytes.data() + xing, "Xing", 4) == 0) into.bitrate_mode = BitrateMode::variable;

        if ((flags & 1u) != 0) {
            made.frames = be32_of(bytes, at);
            at += 4;
        }

        if ((flags & 2u) != 0) {
            if (at + 4 <= bytes.size()) made.sized = be32_of(bytes, at);

            at += 4;
        }

        if ((flags & 4u) != 0) at += 100;

        if ((flags & 8u) != 0) {
            if (at + 4 <= bytes.size()) made.quality = be32_of(bytes, at);

            at += 4;
        }

        read_lame(bytes, at, one.bitrate, made, into);
    } else if (bytes.size() >= 4 + 32 + 18 && std::memcmp(bytes.data() + 36, "VBRI", 4) == 0) {
        made.sized = be32_of(bytes, 36 + 10);
        made.frames = be32_of(bytes, 36 + 14);
        made.xing = true;
        into.bitrate_mode = BitrateMode::variable;
    }

    return made;
}

}

// An MPEG audio stream from `walk.at()` to `walk.end()`: finds the first frame and computes the
// properties. False when it is not MPEG audio. With the LAME tag the number of samples is exact:
// the frames' samples less the encoder's delay and padding.
Task<bool> mpeg(Walk& walk, Gathered& out) {
    Reader& from = walk.reader();
    const std::uint64_t end = walk.end();
    const std::optional<std::pair<Header, std::uint64_t>> found = co_await first_frame(from, walk.at(), end);

    if (!found) co_return false;

    const auto& [one, start] = *found;

    out.into.type = "audio/mpeg";
    out.codec = one.layer == 3 ? "mp3" : one.layer == 2 ? "mp2" : "mp1";
    out.into.properties.rate = one.rate;
    out.into.properties.channels = static_cast<std::uint16_t>(one.mono ? 1 : 2);

    const Bytes frame = co_await from.read(start, one.length);
    const Info info = info_of(frame, one, out.lone);

    // The flags of the sound are those of its first frame of sound: the encoder writes the Info
    // frame with its own (LAME and ffmpeg as stereo, not joint, and not as the original). Of Layer
    // III in joint stereo, the extensions of the modes of the frames of sound in the first
    // `glanced` bytes say whether it is mid/side or intensity stereo: an encoder turns them on
    // frame by frame, often not in the first ones, which are quiet.
    const std::uint64_t sound_at = info.xing ? start + one.length : start;
    Header sounding = one;
    std::uint32_t extensions = 0;

    if (sound_at + 4 <= end) {
        const Bytes glance = co_await from.read(sound_at, static_cast<std::size_t>(std::min<std::uint64_t>(end - sound_at, glanced)));

        for (std::size_t at = 0; at + 4 <= glance.size();) {
            const std::optional<Header> next = header(be32_of(glance, at));

            if (!next || !fellow(one, *next) || next->length == 0) break;

            if (at == 0) sounding = *next;

            if (next->mode == 1) extensions |= next->extension;

            at += next->length;
        }
    }

    Mpeg mpeg;

    mpeg.version = one.version == 0 ? Mpeg::Version::one : one.version == 1 ? Mpeg::Version::two : Mpeg::Version::two_half;
    mpeg.layer = static_cast<std::uint8_t>(one.layer);
    mpeg.mode = static_cast<Mpeg::Mode>(sounding.mode);
    mpeg.mid_side = one.layer == 3 && mpeg.mode == Mpeg::Mode::joint && (extensions & 2u) != 0;
    mpeg.intensity = one.layer == 3 && mpeg.mode == Mpeg::Mode::joint && (extensions & 1u) != 0;
    mpeg.emphasis = sounding.emphasis;
    mpeg.guarded = sounding.guarded;
    mpeg.copyrighted = sounding.copyrighted;
    mpeg.original = sounding.original;
    mpeg.delay = info.delay;
    mpeg.padding = info.padding;
    mpeg.track_gain = info.track_gain;
    mpeg.album_gain = info.album_gain;
    mpeg.peak = info.peak;
    out.lone.mpeg = mpeg;

    // A frame with a Xing or VBRI header is a silent frame: it does not count among the frames and
    // is not audio, although the size in the header includes it.
    const std::uint64_t stream = end - start;
    const std::uint64_t told = info.sized && *info.sized > 0 && *info.sized <= stream ? *info.sized : stream;
    const std::uint64_t audio = info.frames && told > one.length ? told - one.length : told;

    if (info.frames && *info.frames > 0) {
        const std::uint64_t framed = static_cast<std::uint64_t>(*info.frames) * one.samples;
        const std::uint64_t cut = std::uint64_t{info.delay.value_or(0)} + info.padding.value_or(0);
        const std::uint64_t samples = cut < framed ? framed - cut : framed;
        const std::uint64_t ms = framed * 1000 / one.rate;

        // The bitrate is that of the frames as they are played, the delay and padding included.
        out.lone.samples = samples;
        out.into.properties.duration = std::chrono::milliseconds{static_cast<std::int64_t>(samples * 1000 / one.rate)};

        if (ms > 0) out.into.properties.bitrate = static_cast<std::uint32_t>(audio * 8 * 1000 / ms);
    } else {
        const std::uint64_t bps = static_cast<std::uint64_t>(one.bitrate) * 1000;

        out.into.properties.bitrate = static_cast<std::uint32_t>(bps);
        out.into.properties.duration = std::chrono::milliseconds{static_cast<std::int64_t>(audio * 8 * 1000 / bps)};
    }

    co_return true;
}

}

namespace tal::meta::checking {

namespace {

// The bytes of an MPEG stream counted into the CRC of LAME's music, which runs from the end of the
// Info frame to the music's end that the tag gives.
class Music {
public:
    Music(std::uint64_t begin, std::uint64_t end) : begin_(begin), end_(end) {}

    // `bytes` at `at` of the file, as far as they are music.
    void feed(std::uint64_t at, std::span<const std::byte> bytes) {
        const std::uint64_t from = std::max(at, begin_);
        const std::uint64_t until = std::min(at + bytes.size(), end_);

        if (from >= until) return;

        crc_ = crc16_reflected(bytes.subspan(static_cast<std::size_t>(from - at), static_cast<std::size_t>(until - from)), crc_);
    }

    // The CRC so far.
    [[nodiscard]] std::uint16_t crc() const { return crc_; }

private:
    std::uint64_t begin_;
    std::uint64_t end_;
    std::uint16_t crc_ = 0;
};

// The position in `bytes` (from 1) where a frame of the kind of `one` starts and is followed by
// another such frame or by the end of the stream, `left` bytes away from the start of `bytes`;
// none in sight.
[[nodiscard]] std::optional<std::size_t> resumed(std::span<const std::byte> bytes, std::uint64_t left, const tagging::Header& one) {
    for (std::size_t at = 1; at + 4 <= bytes.size(); ++at) {
        if (std::to_integer<unsigned>(bytes[at]) != 0xFFu) continue;

        const std::optional<tagging::Header> here = tagging::header(tagging::be32_of(bytes, at));

        if (!here || !tagging::fellow(one, *here)) continue;

        const std::uint64_t next = at + here->length;

        if (next == left) return at;

        if (next + 4 > bytes.size()) continue;

        const std::optional<tagging::Header> after = tagging::header(tagging::be32_of(bytes, static_cast<std::size_t>(next)));

        if (after && tagging::fellow(one, *after)) return at;
    }

    return std::nullopt;
}

}

// An MPEG audio stream from the source's position to its end (the tags at the end are not in it):
// every frame of the kind of the first, CRC-16 of guarded layer III frames, the number of frames
// against Xing, and the CRCs of the LAME tag and of the music it was made for. Bytes between frames
// and a frame cut at the end are damage; the bytes before the first frame are not, as they are
// skipped when describing too.
Task<Check> mpeg_checked(Source& source) {
    Check check;
    std::span<const std::byte> bytes = co_await source.ahead(tagging::searched + 8192);
    std::optional<std::size_t> found;
    std::optional<tagging::Header> one;

    for (std::size_t at = 0; at + 4 <= bytes.size() && !found; ++at) {
        if (std::to_integer<unsigned>(bytes[at]) != 0xFFu) continue;

        one = tagging::header(tagging::be32_of(bytes, at));

        if (!one) continue;

        const std::uint64_t next = at + one->length;

        if (next == source.left()) found = at;
        else if (next + 4 > bytes.size()) continue;
        else if (const std::optional<tagging::Header> two = tagging::header(tagging::be32_of(bytes, static_cast<std::size_t>(next))); two && tagging::fellow(*one, *two)) found = at;
    }

    if (!found) co_return check;

    source.skip(*found);

    const std::uint64_t start = source.at();

    bytes = co_await source.ahead(one->length);

    Stream ignored;
    const tagging::Info info = tagging::info_of(bytes, *one, ignored);
    const bool tagged = info.lame_at && *info.lame_at + 36 <= bytes.size() && info.music && *info.music > one->length;
    const std::uint64_t music_end = tagged ? start + *info.music : source.end();
    Music music{start + (info.xing ? one->length : 0), music_end};
    std::uint64_t samples = 0;
    bool lost = false;

    // LAME sums the frame up to the tag's CRC, ffmpeg always the first 190 bytes, which in a frame
    // shorter than that runs past it into whatever ffmpeg held there; such a CRC cannot be judged.
    if (tagged) {
        const bool lamed = crc16_reflected(bytes.first(*info.lame_at + 34), 0) == info.tag_crc;
        const bool ffmpeged = bytes.size() >= 190 && crc16_reflected(bytes.first(190), 0) == info.tag_crc;

        if (!lamed && !ffmpeged && bytes.size() >= 190) note_damage(check, start, 0, one->rate);
    }

    if (info.xing) source.skip(one->length);

    while (source.left() > 0) {
        bytes = co_await source.ahead(4);

        const std::optional<tagging::Header> here = bytes.size() == 4 ? tagging::header(tagging::be32_of(bytes, 0)) : std::nullopt;

        if (here && tagging::fellow(*one, *here)) {
            bytes = co_await source.ahead(here->length);

            if (bytes.size() < here->length) {
                if (!lost) note_damage(check, source.at(), samples, one->rate);

                music.feed(source.at(), bytes);
                source.skip(bytes.size());

                break;
            }

            if (here->guarded && here->layer == 3 && here->length >= 6 + tagging::side_of(*here)) {
                const std::array<std::byte, 2> covered{bytes[2], bytes[3]};
                const std::uint16_t told = static_cast<std::uint16_t>((std::to_integer<unsigned>(bytes[4]) << 8) | std::to_integer<unsigned>(bytes[5]));
                const std::uint16_t made = crc16(bytes.subspan(6, tagging::side_of(*here)), crc16(covered, 0xFFFF));

                if (made != told) note_damage(check, source.at(), samples, one->rate);
            }

            ++check.frames;
            samples += here->samples;
            lost = false;
            music.feed(source.at(), bytes);
            source.skip(here->length);

            continue;
        }

        if (!lost) note_damage(check, source.at(), samples, one->rate);

        lost = true;
        bytes = co_await source.ahead(2 * 8192);

        const std::optional<std::size_t> next = resumed(bytes, source.left(), *one);
        const std::size_t passed = next ? *next : bytes.size() >= source.left() || bytes.size() <= 4 ? bytes.size() : bytes.size() - 3;

        music.feed(source.at(), bytes.first(passed));
        source.skip(passed);
    }

    if (info.frames && *info.frames != check.frames) ++check.damaged;

    if (tagged && music_end > source.end()) ++check.damaged;

    const std::uint64_t cut = std::uint64_t{info.delay.value_or(0)} + info.padding.value_or(0);

    check.samples = cut < samples ? samples - cut : samples;

    if (check.damaged > 0) check.verdict = Check::Verdict::damaged;
    else if (!tagged) check.verdict = Check::Verdict::unproven;
    else if (music.crc() != info.music_crc) {
        ++check.damaged;
        check.verdict = Check::Verdict::damaged;
    } else {
        check.verdict = Check::Verdict::sound;
    }

    co_return check;
}

}
