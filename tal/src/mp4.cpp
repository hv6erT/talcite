#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "tagging.hpp"

// ISO-BMFF (m4a, m4b, mp4, mov), ported from talcite-adapters' tags. The file is a tree of atoms
// (size, four-character type, content). The fields sit in moov/udta/meta/ilst: each atom there is
// one field with a four-character key ("©nam", "aART", "trkn"), and a program's own field is "----"
// with a namespace and a name, which are joined into a key like "----:com.apple.iTunes:MusicBrainz
// Album Id". The values are carried by one or more "data" atoms with a type: UTF-8 and UTF-16 text,
// signed and unsigned numbers, pictures (JPEG, PNG, BMP).  The number/total pair in "trkn" and
// "disk" is two numbers in one atom; it is given as the string "5/12" in the spelling of ID3 TRCK,
// so that the caller parses one notation for both formats. "gnre" is the ID3v1 genre number plus
// one; it stays a number, as in the file.  Properties: the duration from mvhd (or from the mdhd of
// the sound track), channels and sample rate from the sample entry, bit depth only for lossless
// codecs (ALAC, FLAC), since the 16 in an AAC entry is a nominal value, not a depth. A video track
// makes the file a video; without one it is audio.  Streams: every picture, sound and subtitle
// track, with its number, whether it is enabled (on by default) and the duration it presents from
// tkhd, its codec from the sample entry, its language from mdhd, a picture's size from the sample
// entry, its bit depth, profile and chroma subsampling from hvcC, avcC and av1C, its colours from
// colr, mdcv and clli (over those of the SPS's VUI and the SEI of HDR10 in its configuration or
// first sample), whether it is CABAC and its frames of reference from avcC, its display aspect from
// pasp, its frame rate from stts, a sound's properties as above; the average bitrate from btrt or
// esds, else from the bytes of the samples (stsz) over the track's duration, and the count of the
// samples. A sound's profile and layout come from AAC's AudioSpecificConfig (esds) or Opus's dOps,
// and from the header of its first sample (read where stco puts it, `read_sound`); its delay after
// the picture from the edit lists. A picture's encoder comes from the SEI of its first sample or of
// its hvcC, else from the name ffmpeg writes as that of the compressor ("Lavc60.31.102 h264_nvenc";
// other programs name the format there), its Dolby Vision from dvcC, dvvC or dvwC. A QuickTime text
// track counts as subtitles only when it is enabled: disabled ones carry chapters, read from the
// track a tref names as chapters, else from Nero's chpl.  The container: MPEG-4, its version the
// major brand of ftyp, its brands (the major one, then the compatible ones), the date of mvhd and
// the application of the "©too" field.  The moov atom often comes after mdat, that is at the end of
// a file of several hundred megabytes, so the content of atoms that do not matter here is skipped
// instead of read. An atom that fits in the window is loaded together with its header; a larger one
// (mdat, often moov) is read piece by piece, each structure loading the bytes it reads.
namespace tal::meta::tagging {

namespace {

// Seconds from the start of 1904, from which MP4 counts its dates, to the start of 1970.
constexpr std::int64_t since_1904 = 2'082'844'800;

// The most entries of an stsz table summed for the bytes of a stream: two million samples, a day of
// pictures at 24 frames a second, eight megabytes of table.
constexpr std::uint64_t most_sizes = 2'000'000;

// The entries of an stsz table read at once.
constexpr std::uint64_t sizes_at_once = 16384;

// The samples of a chapter track read, and the tracks a tref names as chapters.
constexpr std::size_t most_marks = 256;
constexpr std::size_t most_named = 8;

// The keys of QuickTime's metadata (a keys atom) read, at most.
constexpr std::uint32_t most_keys = 256;

// The bytes of a chapter's text read: its length and up to 256 bytes of UTF-8.
constexpr std::size_t most_title = 2 + 256;

// The 100-nanosecond units of Nero's chapters (chpl) in a millisecond.
constexpr std::uint64_t nero_millisecond = 10'000;

// The edits of an edit list read.
constexpr std::uint32_t most_edits = 8;

// The bytes of a track's first sample read for its frame header, and of a decoder configuration
// (hvcC, avcC, av1C), whose parameter sets may carry the encoder's SEI.
constexpr std::uint64_t most_frame = 64 * 1024;

// The most compatible brands of ftyp kept.
constexpr std::size_t most_brands = 16;

}

// The next atom from the parent's cursor, or none when the parent has ended. Size 1 means a 64-bit
// size right after the type; size 0 means up to the end of the parent. An atom shorter than its own
// header means a broken file. A body that fits in the window is loaded right after the header, so
// that the part holds it in memory.
Task<std::optional<Box>> boxed(Walk& parent, Gathered& out) {
    if (parent.left() < 8) co_return std::nullopt;

    co_await parent.load(4 + 4 + 8);

    std::uint64_t size = parent.be32();
    std::string type = parent.chars(4);
    std::uint64_t header = 8;

    if (size == 1) {
        size = parent.be64();
        header = 16;
    } else if (size == 0) {
        size = parent.left() + header;
    }

    if (size < header) {
        out.damage();
        parent.seek(parent.end());

        co_return std::nullopt;
    }

    if (size - header > parent.left()) out.damage();

    if (size - header <= windowed()) co_await parent.load(static_cast<std::size_t>(size - header));

    co_return Box{std::move(type), parent.part(size - header)};
}

namespace {

// The offset from UTC, in minutes east of it, at the end of the time `text` QuickTime writes in
// com.apple.quicktime.creationdate ("2024-07-14T19:00:00+0200", "…+02:00", "…Z"); none for a
// time without one, or of another form.
[[nodiscard]] std::optional<int> offset_written(std::string_view text) {
    if (text.size() < 19) return std::nullopt;

    std::size_t at = 19;

    if (at < text.size() && text[at] == '.') at = std::min(text.find_first_not_of("0123456789", at + 1), text.size());

    const std::string_view zone = text.substr(at);

    if (zone == "Z") return 0;

    const bool colon = zone.size() == 6 && zone[3] == ':';

    if ((zone.size() != 5 && !colon) || (zone[0] != '+' && zone[0] != '-')) return std::nullopt;

    const std::string_view hours = zone.substr(1, 2);
    const std::string_view minutes = zone.substr(colon ? 4 : 3, 2);
    const auto digits = [](std::string_view part) { return part.size() == 2 && part[0] >= '0' && part[0] <= '9' && part[1] >= '0' && part[1] <= '9'; };

    if (!digits(hours) || !digits(minutes)) return std::nullopt;

    const int made = ((hours[0] - '0') * 10 + (hours[1] - '0')) * 60 + (minutes[0] - '0') * 10 + (minutes[1] - '0');

    if (made > 14 * 60) return std::nullopt;

    return zone[0] == '-' ? -made : made;
}

// A brand of ftyp without the spaces that pad it to four characters ("qt  ": "qt").
[[nodiscard]] std::string trimmed_brand(const std::string& brand) { return brand.substr(0, brand.find_last_not_of(' ') + 1); }

// `units` of a time scale of `scale` a second as milliseconds, rounded down: whole seconds first, so
// that no product overflows; none for a scale of zero or a time past what milliseconds hold.
[[nodiscard]] std::optional<std::chrono::milliseconds> milliseconds_of(std::uint64_t units, std::uint32_t scale) {
    if (scale == 0) return std::nullopt;

    const std::uint64_t seconds = units / scale;
    const std::uint64_t rest = units % scale;

    if (seconds > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) / 1000 - 1) return std::nullopt;

    return std::chrono::milliseconds{static_cast<std::int64_t>(seconds * 1000 + rest * 1000 / scale)};
}

// The duration from an mvhd or mdhd atom: a 32-bit time scale and a duration that is 32-bit in
// version 0 and 64-bit in version 1. None when the atom is truncated, the scale is zero, the
// duration is the all-ones "unknown" value or too long to be held (`milliseconds_of`).
[[nodiscard]] std::optional<std::chrono::milliseconds> lasting(Walk& body) {
    const std::uint8_t version = body.u8();

    body.skip(3);

    std::uint32_t scale = 0;
    std::uint64_t duration = 0;

    if (version == 1) {
        body.skip(16);
        scale = body.be32();
        duration = body.be64();
    } else {
        body.skip(8);
        scale = body.be32();
        duration = body.be32();
    }

    if (body.spoiled() || duration == ~std::uint64_t{0} || duration == 0xFFFFFFFFull) return std::nullopt;

    return milliseconds_of(duration, scale);
}

// The date an mvhd atom was made: seconds since the start of 1904, in 32 bits in version 0 and 64
// in version 1. None for zero, which says nothing, and for a truncated atom.
[[nodiscard]] std::optional<std::chrono::system_clock::time_point> made_on(Walk body) {
    const std::uint8_t version = body.u8();

    body.skip(3);

    const std::uint64_t since = version == 1 ? body.be64() : body.be32();

    if (body.spoiled() || since == 0 || since > std::uint64_t{1} << 40) return std::nullopt;

    return std::chrono::system_clock::time_point{} + std::chrono::seconds{static_cast<std::int64_t>(since) - since_1904};
}

// The length of an MPEG-4 descriptor: up to four bytes of seven bits each.
[[nodiscard]] std::uint32_t described_size(Walk& body) {
    std::uint32_t made = 0;

    for (int which = 0; which < 4; ++which) {
        const std::uint8_t one = body.u8();

        made = (made << 7) | (one & 0x7Fu);

        if ((one & 0x80u) == 0) break;
    }

    return made;
}

struct Elementary {
    std::optional<std::uint8_t> object;
    std::optional<std::uint32_t> bitrate;
    Bytes config;
};

// The bytes of a DecoderSpecificInfo kept: an AudioSpecificConfig is a few of them.
constexpr std::size_t most_config = 64;

// The most bytes `elementary` reads: the full atom header, the ES_Descriptor's tag and size, its
// stream number, flags and optional fields (a URL of up to 255 bytes), the tag and size of the
// DecoderConfigDescriptor, its fields up to the average bitrate, and the DecoderSpecificInfo after
// them, up to `most_config` bytes of it.
constexpr std::size_t esds_most = 4 + 1 + 4 + 2 + 1 + 2 + 1 + 255 + 2 + 1 + 4 + 1 + 8 + 4 + 1 + 4 + 64;

// esds: an ES_Descriptor containing a DecoderConfigDescriptor with the object type (which audio
// codec, MPEG-4 AAC or MPEG-1/2 Layer III), the average bitrate and the DecoderSpecificInfo (AAC's
// AudioSpecificConfig).
[[nodiscard]] Elementary elementary(Walk& body) {
    Elementary made;

    body.skip(4);

    if (body.u8() != 0x03) return made;

    (void)described_size(body);
    body.skip(2);

    const std::uint8_t flags = body.u8();

    if ((flags & 0x80u) != 0) body.skip(2);

    if ((flags & 0x40u) != 0) body.skip(body.u8());

    if ((flags & 0x20u) != 0) body.skip(2);

    if (body.u8() != 0x04) return made;

    (void)described_size(body);

    const std::uint8_t object = body.u8();

    body.skip(1 + 3 + 4);

    const std::uint32_t average = body.be32();

    if (body.spoiled()) return made;

    made.object = object;

    if (average > 0) made.bitrate = average;

    if (body.u8() != 0x05 || body.spoiled()) return made;

    const std::uint32_t size = described_size(body);
    Bytes config = body.bytes(std::min<std::size_t>(size, most_config));

    if (!body.spoiled()) made.config = std::move(config);

    return made;
}

struct Marks {
    std::vector<std::uint32_t> durations;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> runs;
    std::vector<std::uint64_t> chunks;
    std::vector<std::uint32_t> sizes;
};

struct Track {
    std::string handler;
    bool enabled = true;
    std::optional<std::uint64_t> presented;
    std::optional<std::chrono::milliseconds> duration;
    std::uint32_t scale = 0;
    std::optional<std::uint32_t> delta;
    bool varying = false;
    std::optional<Ratio> pixel;
    Colour colour;
    std::optional<std::uint64_t> sample_at;
    std::uint64_t sample_size = 0;
    std::uint64_t empty = 0;
    unsigned length_size = 0;
    std::vector<std::uint32_t> chaptered;
    Marks marks;
    std::string compressor;
    Properties sound;
    Stream stream;
};

// The codec of a sample entry by its four characters, in the short names of the meta streams; an
// entry not listed stays as it is called.
[[nodiscard]] std::string coded(const std::string& entry) {
    static constexpr std::pair<std::string_view, std::string_view> known[] = {
        {"avc1", "h264"}, {"avc3", "h264"}, {"hvc1", "hevc"}, {"hev1", "hevc"}, {"dvh1", "hevc"}, {"dvhe", "hevc"},
        {"av01", "av1"}, {"vp09", "vp9"}, {"vp08", "vp8"}, {"mp4v", "mpeg4"}, {"apcn", "prores"}, {"apch", "prores"},
        {"apcs", "prores"}, {"apco", "prores"}, {"ap4h", "prores"}, {"jpeg", "mjpeg"}, {"mjpa", "mjpeg"},
        {"mp4a", "aac"}, {".mp3", "mp3"}, {"ac-3", "ac3"}, {"ec-3", "eac3"}, {"alac", "alac"}, {"fLaC", "flac"},
        {"Opus", "opus"}, {"mlpa", "truehd"}, {"dtsc", "dts"}, {"dtsh", "dts"}, {"dtsl", "dts"}, {"dtse", "dts"},
        {"lpcm", "pcm"}, {"sowt", "pcm"}, {"twos", "pcm"}, {"ipcm", "pcm"}, {"fpcm", "pcm"}, {"tx3g", "mov_text"},
        {"wvtt", "webvtt"}, {"stpp", "ttml"}, {"c608", "cea608"}};

    for (const auto& [given, made] : known)
        if (entry == given) return std::string{made};

    return entry;
}

// The language of mdhd: three letters of five bits each after the time fields (ISO 639-2/T, "und"
// for none). A QuickTime file may give a Macintosh language number instead, under 0x400, which
// says nothing here.
[[nodiscard]] std::string spoken(Walk& body) {
    const std::uint8_t version = body.u8();

    body.skip(3 + (version == 1 ? 8 + 8 + 4 + 8 : 4 + 4 + 4 + 4));

    const std::uint16_t code = body.be16();

    if (body.spoiled() || code < 0x400) return {};

    std::string made;

    for (const int shift : {10, 5, 0}) made += static_cast<char>(((code >> shift) & 0x1Fu) + 0x60);

    return made;
}

// A code of ITU-T H.273 as one byte; none for a larger one.
[[nodiscard]] std::optional<std::uint8_t> coded_as(std::uint16_t code) {
    return code < 256 ? std::optional<std::uint8_t>{static_cast<std::uint8_t>(code)} : std::nullopt;
}

// colr: the colours by the codes of H.273 (primaries, transfer, matrix) and the transfer they make,
// in nclx (MP4) and nclc (QuickTime); nclx adds the full range flag. Other kinds (ICC profiles)
// are passed.
void read_colours(Walk& one, Track& track) {
    const std::string kind = one.chars(4);
    const std::uint16_t primaries = one.be16();
    const std::uint16_t transfer = one.be16();
    const std::uint16_t matrix = one.be16();

    if (one.spoiled() || (kind != "nclx" && kind != "nclc")) return;

    track.stream.transfer = transfer_of(transfer);
    track.colour.primaries = coded_as(primaries);
    track.colour.transfer = coded_as(transfer);
    track.colour.matrix = coded_as(matrix);

    if (kind != "nclx") return;

    const std::uint8_t full = one.u8();

    if (!one.spoiled()) track.colour.full_range = (full & 0x80u) != 0;
}

// mdcv: the mastering display as SMPTE ST 2086 writes it, the chromaticities of the primaries in
// the order green, blue, red and of the white point in units of 0.00002, then the luminance at its
// brightest and darkest in units of 0.0001 candela per square metre.
void read_mastering(Walk& one, Track& track) {
    std::array<double, 8> point{};

    for (double& each : point) each = one.be16() * 0.00002;

    const std::uint32_t brightest = one.be32();
    const std::uint32_t darkest = one.be32();

    if (one.spoiled()) return;

    Mastering made;

    made.primaries = {Chromaticity{point[4], point[5]}, Chromaticity{point[0], point[1]}, Chromaticity{point[2], point[3]}};
    made.white = Chromaticity{point[6], point[7]};
    made.brightest = brightest * 0.0001;
    made.darkest = darkest * 0.0001;
    track.colour.mastering = made;
}

// The boxes inside a sample entry that tell more than the entry: btrt (the average bitrate), and
// for a picture hvcC, avcC and av1C (the bit depth, the profile and the chroma subsampling, and
// the size of the lengths before its NAL units), dvcC, dvvC and dvwC (Dolby Vision), colr, mdcv
// and clli (the colours, the mastering display and the light levels) and pasp (the shape of a
// pixel).
[[nodiscard]] Task<void> read_sample_boxes(Walk& body, Track& track, Gathered& out) {
    while (true) {
        std::optional<Box> inner = co_await boxed(body, out);

        if (!inner) break;

        Walk& one = inner->body;

        if (inner->type == "btrt") {
            co_await one.load(8 + 4);
            one.skip(8);

            const std::uint32_t average = one.be32();

            if (!one.spoiled() && average > 0) track.stream.bitrate = average;
        } else if (inner->type == "hvcC" || inner->type == "avcC" || inner->type == "av1C") {
            const std::string_view codec = inner->type == "hvcC" ? "hevc" : inner->type == "avcC" ? "h264" : "av1";

            co_await one.load(most_frame);

            const Bytes record = one.bytes(static_cast<std::size_t>(std::min<std::uint64_t>(one.left(), most_frame)));

            if (const std::optional<std::uint16_t> depth = depth_in(codec, record)) track.stream.depth = depth;

            read_profile(codec, record, track.stream);
            read_configuration(record, track.stream);

            if (codec == "h264" && record.size() > 4) track.length_size = (std::to_integer<unsigned>(record[4]) & 3u) + 1;
            else if (codec == "hevc" && record.size() > 21) track.length_size = (std::to_integer<unsigned>(record[21]) & 3u) + 1;
        } else if (inner->type == "dvcC" || inner->type == "dvvC" || inner->type == "dvwC") {
            co_await one.load(24);

            const Bytes record = one.bytes(static_cast<std::size_t>(std::min<std::uint64_t>(one.left(), 24)));

            track.stream.dolby_vision = dolby_vision_of(record);
        } else if (inner->type == "colr") {
            co_await one.load(4 + 2 + 2 + 2 + 1);
            read_colours(one, track);
        } else if (inner->type == "mdcv") {
            co_await one.load(8 * 2 + 4 + 4);
            read_mastering(one, track);
        } else if (inner->type == "clli") {
            co_await one.load(2 + 2);

            const std::uint16_t content = one.be16();
            const std::uint16_t frame = one.be16();

            if (!one.spoiled()) {
                track.colour.brightest_content = content;
                track.colour.brightest_frame = frame;
            }
        } else if (inner->type == "pasp") {
            co_await one.load(4 + 4);

            const std::uint32_t across = one.be32();
            const std::uint32_t down = one.be32();

            if (!one.spoiled()) track.pixel = reduced(across, down);
        }
    }
}

// A visual sample entry: the coded size in pixels, the name of the compressor (its length in a
// byte, then up to 31 characters), then the boxes that tell more.
[[nodiscard]] Task<void> read_visual_entry(Box& entry, Track& track, Gathered& out) {
    Walk& body = entry.body;

    co_await body.load(24 + 2 + 2 + 14 + 32 + 4);
    body.skip(24);

    const std::uint16_t wide = body.be16();
    const std::uint16_t high = body.be16();

    body.skip(14);

    const std::size_t named = body.u8();
    const std::string name = body.chars(31);

    body.skip(4);

    if (body.spoiled()) co_return;

    track.compressor = name.substr(0, named);

    if (wide > 0) track.stream.width = wide;

    if (high > 0) track.stream.height = high;

    co_await read_sample_boxes(body, track, out);
}

// An audio sample entry (mp4a, alac, fLaC, Opus…): channels and sample rate in the common part, or
// elsewhere in QuickTime version 2; the codec atoms follow.
[[nodiscard]] Task<void> read_audio_entry(Box& entry, Track& track, Gathered& out) {
    Walk& body = entry.body;

    co_await body.load(8 + 2 + 6 + 2 + 6 + 4 + 4 + 8 + 4);
    body.skip(8);

    const std::uint16_t version = body.be16();

    body.skip(6);

    std::uint32_t channels = body.be16();

    body.skip(6);

    std::uint32_t rate = body.be32() >> 16;

    if (version == 1) {
        body.skip(16);
    } else if (version == 2) {
        body.skip(4);

        const double precise = std::bit_cast<double>(body.be64());

        channels = body.be32();
        body.skip(20);

        rate = precise > 0 && precise < 1e7 ? static_cast<std::uint32_t>(precise) : 0;
    }

    if (rate > 0) track.sound.rate = rate;

    if (channels > 0 && channels < 0x10000) track.sound.channels = static_cast<std::uint16_t>(channels);

    while (true) {
        std::optional<Box> inner = co_await boxed(body, out);

        if (!inner) break;

        if (inner->type == "esds") {
            co_await inner->body.load(esds_most);

            const Elementary made = elementary(inner->body);

            if (made.bitrate) track.sound.bitrate = made.bitrate;

            if (made.object == 0x69 || made.object == 0x6B) track.stream.codec = "mp3";
            else if (!made.config.empty()) read_aac_config(made.config, track.stream);
        } else if (inner->type == "dOps") {
            co_await inner->body.load(11);
            inner->body.skip(1);

            const std::uint8_t channels = inner->body.u8();

            inner->body.skip(8);

            const std::uint8_t family = inner->body.u8();

            if (!inner->body.spoiled()) read_opus_config(channels, family, track.stream);
        } else if (inner->type == "btrt") {
            co_await inner->body.load(8 + 4);
            inner->body.skip(8);

            const std::uint32_t average = inner->body.be32();

            if (!inner->body.spoiled() && average > 0 && !track.sound.bitrate) track.sound.bitrate = average;
        } else if (inner->type == "alac") {
            Walk& alac = inner->body;

            co_await alac.load(4 + 4 + 1 + 1 + 3 + 1 + 2 + 4 + 4 + 4);
            alac.skip(4 + 4 + 1);

            const std::uint8_t depth = alac.u8();

            alac.skip(3);

            const std::uint8_t heard = alac.u8();

            alac.skip(2 + 4);

            const std::uint32_t bitrate = alac.be32();
            const std::uint32_t sampled_at = alac.be32();

            if (!alac.spoiled()) {
                if (depth > 0) track.sound.depth = depth;

                if (heard > 0) track.sound.channels = heard;

                if (bitrate > 0) track.sound.bitrate = bitrate;

                if (sampled_at > 0) track.sound.rate = sampled_at;
            }
        } else if (inner->type == "dfLa") {
            // FLAC in MP4: ordinary FLAC blocks after the full atom header, the first one being
            // STREAMINFO, which loads its own bytes and tells what FLAC tells of its sound.
            Walk& flac = inner->body;

            flac.skip(4 + 4);

            Description seen;
            Gathered aside{seen};

            co_await read_streaminfo(flac, aside);

            if (seen.properties.depth) track.sound.depth = seen.properties.depth;

            track.stream.lossless = aside.lone.lossless;
            track.stream.blocking = aside.lone.blocking;
            track.stream.md5 = aside.lone.md5;
        }
    }
}

// The time scale of an mdhd atom (units a second), zero when it is truncated.
[[nodiscard]] std::uint32_t scale_of(Walk body) {
    const std::uint8_t version = body.u8();

    body.skip(3 + (version == 1 ? 16 : 8));

    const std::uint32_t made = body.be32();

    return body.spoiled() ? 0 : made;
}

// stts: the durations of the samples, as runs of samples of one duration. One run means a constant
// frame rate, its duration given; more mean a varying one.
void read_timings(Walk& body, Track& track) {
    body.skip(4);

    const std::uint32_t runs = body.be32();

    body.skip(4);

    const std::uint32_t delta = body.be32();

    if (body.spoiled() || runs == 0) return;

    if (runs > 1) track.varying = true;
    else if (delta > 0) track.delta = delta;
}

// stsz: the count of the samples, and the bytes of all of them: the size of each when they are of
// one size, else the sum of a table of at most `most_sizes` entries, read `sizes_at_once` at a
// time. A table longer than its atom says neither. The size of the first sample is kept, for its
// frame.
[[nodiscard]] Task<void> read_sizes(Walk& body, Track& track) {
    co_await body.load(4 + 4 + 4);
    body.skip(4);

    const std::uint32_t size = body.be32();
    const std::uint32_t count = body.be32();

    if (body.spoiled()) co_return;

    if (size != 0) {
        track.stream.frames = count;
        track.stream.bytes = std::uint64_t{size} * count;
        track.sample_size = size;

        co_return;
    }

    if (std::uint64_t{count} * 4 > body.left()) co_return;

    track.stream.frames = count;

    if (count > 0) {
        co_await body.load(4);

        Walk peeked = body;

        track.sample_size = peeked.be32();
    }

    if (count > most_sizes) co_return;

    std::uint64_t sum = 0;

    for (std::uint64_t left = count; left > 0;) {
        const std::uint64_t piece = std::min(left, sizes_at_once);

        co_await body.load(static_cast<std::size_t>(piece * 4));

        for (std::uint64_t at = 0; at < piece; ++at) sum += body.be32();

        left -= piece;
    }

    if (!body.spoiled()) track.stream.bytes = sum;
}

// The edit list (elst in edts) of a track: the empty edits before the first that shows media, in
// units of the movie, at most `most_edits` of them. The media time of that edit only trims what
// comes before it (an encoder's priming, the reordering of pictures) and does not move the track.
[[nodiscard]] Task<void> read_edits(Walk& body, Track& track, Gathered& out) {
    while (true) {
        std::optional<Box> box = co_await boxed(body, out);

        if (!box) break;

        if (box->type != "elst") continue;

        co_await box->body.load(4 + 4 + most_edits * 20);

        const std::uint8_t version = box->body.u8();

        box->body.skip(3);

        const std::uint32_t count = box->body.be32();

        for (std::uint32_t one = 0; one < count && one < most_edits && !box->body.spoiled(); ++one) {
            const std::uint64_t lasting = version == 1 ? box->body.be64() : box->body.be32();
            const std::int64_t start = version == 1 ? std::bit_cast<std::int64_t>(box->body.be64()) : std::bit_cast<std::int32_t>(box->body.be32());

            box->body.skip(4);

            if (box->body.spoiled()) break;

            if (start != -1) break;

            track.empty += lasting;
        }
    }
}

// One table of the samples of a text track (which may carry chapters), at most `most_marks` of its
// entries: the durations of stts, one for each sample; the runs of stsc (the first chunk and its
// samples); the sizes of stsz; the chunks' offsets of stco or co64.
[[nodiscard]] Task<void> read_table(const std::string& type, Walk body, Marks& into) {
    co_await body.load(4 + 4 + 4 + most_marks * 12);
    body.skip(4);

    if (type == "stsz") {
        const std::uint32_t size = body.be32();
        const std::uint32_t count = body.be32();

        for (std::uint32_t one = 0; one < count && into.sizes.size() < most_marks && !body.spoiled(); ++one) into.sizes.push_back(size != 0 ? size : body.be32());

        co_return;
    }

    const std::uint32_t count = body.be32();

    for (std::uint32_t one = 0; one < count && one < most_marks && !body.spoiled(); ++one) {
        if (type == "stts") {
            const std::uint32_t samples = body.be32();
            const std::uint32_t duration = body.be32();

            for (std::uint32_t sample = 0; sample < samples && into.durations.size() < most_marks; ++sample) into.durations.push_back(duration);
        } else if (type == "stsc") {
            const std::uint32_t first = body.be32();
            const std::uint32_t samples = body.be32();

            body.skip(4);
            into.runs.emplace_back(first, samples);
        } else {
            into.chunks.push_back(type == "co64" ? body.be64() : body.be32());
        }
    }

    if (body.spoiled()) into = Marks{};
}

// Reads a trak atom into `track`, descending through mdia, minf and stbl, each inside the one
// before as the standard nests them (`level` counts the steps taken), so that a file of atoms
// nested a million deep, eight bytes each, is not followed: the number and whether it is enabled
// from tkhd with the duration it presents, the duration, the time scale and the language from mdhd,
// the handler ("soun", "vide", "sbtl"…) from hdlr, from the first sample entry in stsd the codec
// (its type kept as the codec's id) and, for a sound or a picture, what its entry tells, the
// durations of the samples from stts and their count and bytes from stsz, where the first sample
// lies from stco or co64, and the edits of edts; the tracks its tref names as chapters, and of a
// text track its tables of samples.
[[nodiscard]] Task<void> track_read(Walk& body, Track& track, Gathered& out, std::size_t level = 0) {
    constexpr std::array<std::string_view, 3> nested{"mdia", "minf", "stbl"};

    while (true) {
        std::optional<Box> box = co_await boxed(body, out);

        if (!box) break;

        const bool tabled = box->type == "stts" || box->type == "stsc" || box->type == "stsz" || box->type == "stco" || box->type == "co64";

        if (tabled && (track.handler == "text" || track.handler == "sbtl")) co_await read_table(box->type, box->body, track.marks);

        if (level < nested.size() && box->type == nested[level]) {
            co_await track_read(box->body, track, out, level + 1);
        } else if (box->type == "tref") {
            while (true) {
                std::optional<Box> inner = co_await boxed(box->body, out);

                if (!inner) break;

                if (inner->type != "chap") continue;

                co_await inner->body.load(4 * most_named);

                while (inner->body.left() >= 4 && track.chaptered.size() < most_named) track.chaptered.push_back(inner->body.be32());
            }
        } else if (box->type == "tkhd") {
            co_await box->body.load(1 + 3 + 8 + 8 + 4 + 4 + 8);

            const std::uint8_t version = box->body.u8();
            const std::uint32_t flags = box->body.be24();

            if (box->body.spoiled()) continue;

            track.enabled = (flags & 1u) != 0;
            box->body.skip(version == 1 ? 16 : 8);

            const std::uint32_t number = box->body.be32();

            if (!box->body.spoiled() && number > 0) track.stream.number = number;

            box->body.skip(4);

            const std::uint64_t presented = version == 1 ? box->body.be64() : box->body.be32();

            if (!box->body.spoiled() && presented != ~std::uint64_t{0} && presented != 0xFFFFFFFFull) track.presented = presented;
        } else if (box->type == "mdhd") {
            co_await box->body.load(4 + 8 + 8 + 4 + 8 + 2);

            Walk again = box->body;

            track.scale = scale_of(box->body);
            track.duration = lasting(box->body);
            track.stream.language = spoken(again);
        } else if (box->type == "stts") {
            co_await box->body.load(4 + 4 + 4 + 4);
            read_timings(box->body, track);
        } else if (box->type == "stsz") {
            co_await read_sizes(box->body, track);
        } else if (box->type == "stco" || box->type == "co64") {
            co_await box->body.load(4 + 4 + 8);
            box->body.skip(4);

            const std::uint32_t chunks = box->body.be32();
            const std::uint64_t first = box->type == "co64" ? box->body.be64() : box->body.be32();

            if (!box->body.spoiled() && chunks > 0) track.sample_at = first;
        } else if (box->type == "edts") {
            co_await read_edits(box->body, track, out);
        } else if (box->type == "hdlr") {
            co_await box->body.load(8 + 4);
            box->body.skip(8);
            track.handler = box->body.chars(4);
        } else if (box->type == "stsd") {
            box->body.skip(8);

            std::optional<Box> entry = co_await boxed(box->body, out);

            if (!entry) continue;

            track.stream.codec = coded(entry->type);
            track.stream.codec_id = entry->type;

            if (track.handler == "soun") co_await read_audio_entry(*entry, track, out);
            else if (track.handler == "vide") co_await read_visual_entry(*entry, track, out);
        }
    }
}

// The stream of a read track: a picture (with its colours, its display aspect from the size and
// the shape of a pixel, and its frame rate: the time scale over the one duration of a constant
// one, the samples over the duration of a varying one), a sound (with the properties of its
// entry) or subtitles; none for other tracks (hints, time codes, metadata) and for a disabled
// QuickTime text track, which carries chapters. The bitrate, where nothing gave it, is the bytes of
// the samples over the duration of the track. The duration of the stream is the one tkhd presents,
// in the units of the movie (`movie_scale`), after its edits.
[[nodiscard]] std::optional<Stream> streamed(Track track, std::uint32_t movie_scale) {
    Stream made = std::move(track.stream);

    if (track.presented) made.duration = milliseconds_of(*track.presented, movie_scale);

    made.by_default = track.enabled;

    if (made.bytes && !made.bitrate && track.duration && track.duration->count() > 0) {
        const std::uint64_t bytes = *made.bytes;
        const auto ms = static_cast<std::uint64_t>(track.duration->count());
        const std::uint64_t rate = bytes <= std::numeric_limits<std::uint64_t>::max() / 8000 ? bytes * 8000 / ms : bytes / ms * 8000;

        if (rate > 0 && rate <= 0xFFFFFFFFu) made.bitrate = static_cast<std::uint32_t>(rate);
    }

    if (track.handler == "vide") {
        made.kind = Stream::Kind::video;

        put_colours(track.colour, made, true);

        if (made.width && made.height) {
            const Ratio pixel = track.pixel.value_or(Ratio{1, 1});

            made.aspect = reduced(std::uint64_t{*made.width} * pixel.numerator, std::uint64_t{*made.height} * pixel.denominator);
        }

        if (track.delta && track.scale > 0) {
            made.frame_rate = frame_rate_of(static_cast<double>(track.scale) / *track.delta);
            made.constant_rate = made.frame_rate.has_value();
        } else if (track.varying) {
            made.constant_rate = false;

            if (made.frames && track.duration && track.duration->count() > 0)
                made.frame_rate = frame_rate_of(static_cast<double>(*made.frames) * 1000 / static_cast<double>(track.duration->count()));
        }
    } else if (track.handler == "soun") {
        made.kind = Stream::Kind::audio;
        made.channels = track.sound.channels;
        made.rate = track.sound.rate;
        made.depth = track.sound.depth;
        made.bitrate = track.sound.bitrate ? track.sound.bitrate : made.bitrate;
    } else if (track.handler == "sbtl" || track.handler == "subt" || track.handler == "clcp" || (track.handler == "text" && track.enabled)) {
        made.kind = Stream::Kind::subtitle;
    } else {
        return std::nullopt;
    }

    return made;
}

// A big-endian integer of up to eight bytes from a "data" atom; with `signed_` a shorter value is
// sign-extended.
[[nodiscard]] std::int64_t number(const Bytes& given, bool signed_) {
    std::uint64_t made = 0;

    for (const std::byte one : given) made = (made << 8) | std::to_integer<std::uint64_t>(one);

    if (signed_ && !given.empty() && given.size() < 8 && (std::to_integer<int>(given[0]) & 0x80) != 0)
        made |= ~std::uint64_t{0} << (given.size() * 8);

    return static_cast<std::int64_t>(made);
}

// One ilst field: "data" atoms (and for "----", "mean" and "name" before them). The first 16 bytes
// of a picture, which tell its type when the atom does not, are read from the file as they are,
// even past the atom. Under QuickTime's keys (`keys`, of a meta whose handler is mdta) the field's
// type is the number of its key, counted from 1, and the key is its name
// ("com.apple.quicktime.creationdate"); a field of no key is passed by.
[[nodiscard]] Task<void> read_item(Box& box, Gathered& out, const std::vector<std::string>& keys) {
    std::string key = latin1(std::span{reinterpret_cast<const std::byte*>(box.type.data()), box.type.size()});

    if (!keys.empty() && box.type.size() == 4) {
        const std::uint32_t index = be32_of(std::span{reinterpret_cast<const std::byte*>(box.type.data()), box.type.size()}, 0);

        if (index < 1 || index > keys.size()) co_return;

        key = keys[index - 1];
    }
    std::string mean;
    std::string name;

    while (true) {
        std::optional<Box> inner = co_await boxed(box.body, out);

        if (!inner) break;

        if (out.done()) co_return;

        Walk& body = inner->body;

        if (inner->type == "mean" || inner->type == "name") {
            body.skip(4);
            co_await body.load(1024);

            std::string& into = inner->type == "mean" ? mean : name;

            into = utf8(body.bytes(static_cast<std::size_t>(std::min<std::uint64_t>(body.left(), 1024))));

            continue;
        }

        if (inner->type != "data") continue;

        co_await body.load(4);

        const std::uint32_t kind = body.be32() & 0x00FFFFFFu;

        body.skip(4);

        const std::uint64_t size = body.left();

        if (box.type == "covr") {
            const Bytes head = co_await body.reader().read(body.at(), 16);
            std::string type = kind == 13 ? "image/jpeg" : kind == 14 ? "image/png" : kind == 27 ? "image/bmp" : image_type(head);

            if (out.pictured({Role::front, std::move(type), {}, static_cast<std::size_t>(size)})) {
                Bytes data = co_await body.take(static_cast<std::size_t>(size));

                out.hand_over(std::move(data));
            }

            continue;
        }

        if (out.wanted || size > most_text) continue;

        if (box.type == "----") key = "----:" + mean + ":" + name;

        const Bytes value = co_await body.take(static_cast<std::size_t>(size));

        if ((box.type == "trkn" || box.type == "disk") && value.size() >= 6) {
            const std::uint32_t one = (std::to_integer<std::uint32_t>(value[2]) << 8) | std::to_integer<std::uint32_t>(value[3]);
            const std::uint32_t all = (std::to_integer<std::uint32_t>(value[4]) << 8) | std::to_integer<std::uint32_t>(value[5]);

            out.add_field(Scheme::itunes, key, all > 0 ? std::to_string(one) + "/" + std::to_string(all) : std::to_string(one));

            continue;
        }

        switch (kind) {
            case 1: out.add_field(Scheme::itunes, key, utf8(value)); break;
            case 2: out.add_field(Scheme::itunes, key, utf16(value, true)); break;
            case 0:
            case 21:
            case 22:
                if (!value.empty() && value.size() <= 8 && (kind != 0 || box.type == "gnre"))
                    out.add_field(Scheme::itunes, key, number(value, kind == 21));

                break;
            default: break;
        }
    }
}

// The fields of an ilst atom, one child atom per field, until the search is done; under QuickTime's
// keys (`keys`) named by them.
[[nodiscard]] Task<void> read_list(Walk& body, Gathered& out, const std::vector<std::string>& keys) {
    while (true) {
        std::optional<Box> box = co_await boxed(body, out);

        if (!box) break;

        co_await read_item(*box, out, keys);

        if (out.done()) co_return;
    }
}

// The names of QuickTime's keys (a keys atom): after the version and flags, their count, then each
// as its size (with the eight bytes of its head), its namespace and its name; at most `most_keys`,
// and none past a key that does not fit.
[[nodiscard]] Task<std::vector<std::string>> keys_read(Walk& body) {
    std::vector<std::string> made;

    co_await body.load(8);
    body.skip(4);

    const std::uint32_t count = body.be32();

    for (std::uint32_t at = 0; at < count && at < most_keys; ++at) {
        co_await body.load(8);

        if (body.left() < 8) break;

        const std::uint32_t size = body.be32();

        body.skip(4);

        if (size < 8 || size - 8 > body.left() || size - 8 > most_text) break;

        co_await body.load(size - 8);
        made.push_back(utf8(body.bytes(size - 8)));
    }

    co_return made;
}

// meta is a full atom in MP4 (version and flags before the children) and a plain one in QuickTime.
// A peek into the file tells them apart: when an hdlr atom follows right after the header, there
// are no four version bytes. QuickTime's keys (keys) name the fields of the ilst after them.
[[nodiscard]] Task<void> read_meta(Walk& body, Gathered& out) {
    const Bytes head = co_await body.reader().read(body.at(), 8);
    std::vector<std::string> keys;

    if (!(head.size() == 8 && std::memcmp(head.data() + 4, "hdlr", 4) == 0)) body.skip(4);

    while (true) {
        std::optional<Box> box = co_await boxed(body, out);

        if (!box) break;

        if (box->type == "keys") keys = co_await keys_read(box->body);

        if (box->type == "ilst") co_await read_list(box->body, out, keys);

        if (out.done()) co_return;
    }
}

}

// The first sample of each sound and picture in `listed` (a track with the index of its stream),
// read where stco puts it, to `read_sound` or to `read_encoded`; then each sound's delay after the
// first picture: where each track starts by its empty edits (in units of the movie, `scale`), the
// sound's start less the picture's.
[[nodiscard]] Task<void> read_frames(Reader& from, const std::vector<std::pair<Track, std::size_t>>& listed, std::uint32_t scale, Gathered& out) {
    const auto started = [scale](const Track& one) { return scale > 0 ? static_cast<double>(one.empty) * 1000 / scale : 0.0; };

    for (const auto& [track, index] : listed) {
        if ((track.handler != "soun" && track.handler != "vide") || !track.sample_at || track.sample_size == 0) continue;

        const Bytes frame = co_await from.read(*track.sample_at, static_cast<std::size_t>(std::min(track.sample_size, most_frame)));

        if (track.handler == "soun") read_sound(frame, out.into.streams[index]);
        else read_encoded(frame, track.length_size, out.into.streams[index]);
    }

    const auto picture = std::find_if(listed.begin(), listed.end(), [](const auto& one) { return one.first.handler == "vide"; });

    if (picture == listed.end()) co_return;

    for (const auto& [track, index] : listed) {
        if (track.handler != "soun") continue;

        const double apart = started(track) - started(picture->first);

        if (std::isfinite(apart) && std::abs(apart) < 3.6e11) out.into.streams[index].delay = std::chrono::milliseconds{std::llround(apart)};
    }
}

// Nero's chapters (chpl in udta): a full atom (version 1 with four more bytes), the count in a
// byte, each chapter its start (in units of 100 nanoseconds) and its title after its length in a
// byte. Each ends where the next begins, the last at the end of the movie (`whole`, from mvhd,
// which comes before).
[[nodiscard]] std::vector<Chapter> nero_read(Walk& body, std::optional<std::chrono::milliseconds> whole) {
    std::vector<Chapter> made;
    const std::uint8_t version = body.u8();

    body.skip(3 + (version == 1 ? 4 : 0));

    const std::uint8_t count = body.u8();

    for (std::uint8_t one = 0; one < count && !body.spoiled(); ++one) {
        const std::uint64_t start = body.be64();
        const std::uint8_t length = body.u8();
        const std::string title = body.chars(length);

        if (body.spoiled()) break;

        made.push_back(Chapter{std::chrono::milliseconds{static_cast<std::int64_t>(start / nero_millisecond)}, std::nullopt, utf8(std::as_bytes(std::span{title.data(), title.size()})), {}});
    }

    for (std::size_t one = 0; one < made.size(); ++one) made[one].end = one + 1 < made.size() ? std::optional{made[one + 1].start} : whole;

    return made;
}

// The chapters of a QuickTime chapter track: each sample a title (its length in two bytes, then
// UTF-8, or UTF-16 after a byte order mark), read where the chunks of stco and the runs of stsc
// put it, starting at the durations of stts before it, in the track's time scale, and ending at
// its own; in the language of the track (none for "und").
[[nodiscard]] Task<std::vector<Chapter>> marks_read(Reader& from, const Track& track) {
    std::vector<Chapter> made;
    const Marks& marks = track.marks;
    std::size_t sample = 0;
    std::uint64_t clock = 0;

    if (track.scale == 0) co_return made;

    for (std::size_t chunk = 0; chunk < marks.chunks.size() && sample < marks.sizes.size(); ++chunk) {
        std::uint32_t per_chunk = 0;

        for (const auto& [first, samples] : marks.runs)
            if (first <= chunk + 1) per_chunk = samples;

        std::uint64_t at = marks.chunks[chunk];

        for (std::uint32_t one = 0; one < per_chunk && sample < marks.sizes.size() && sample < marks.durations.size(); ++one, ++sample) {
            const Bytes data = co_await from.read(at, std::min<std::size_t>(marks.sizes[sample], most_title));
            const std::uint64_t ends = clock + marks.durations[sample];
            std::string title;

            if (data.size() >= 2) {
                const std::size_t length = std::min<std::size_t>(std::to_integer<std::size_t>(data[0]) << 8 | std::to_integer<std::size_t>(data[1]), data.size() - 2);
                const std::span<const std::byte> said = std::span{data}.subspan(2, length);
                const bool wide = said.size() >= 2 && said[0] == std::byte{0xFE} && said[1] == std::byte{0xFF};

                title = wide ? utf16(said.subspan(2), true) : utf8(said);
            }

            const std::optional<std::chrono::milliseconds> start = milliseconds_of(clock, track.scale);

            if (!start) break;

            made.push_back(Chapter{*start, milliseconds_of(ends, track.scale), std::move(title), track.stream.language == "und" ? std::string{} : track.stream.language});
            at += marks.sizes[sample];
            clock = ends;
        }
    }

    co_return made;
}

// Parses an ISO-BMFF file of `size` bytes: the brands from ftyp, then the first moov with the
// duration and the date (mvhd), the tracks and the metadata (meta in udta or directly in moov).
// Sets the type (video with a video track, audio/mp4 with a sound track or an "M4" brand), the
// properties of the first sound track, a bitrate averaged over the file size when the codec gives
// none, and the container (the application from the "©too" field). A file without moov is marked
// damaged.
Task<void> read_mp4(Reader& from, std::uint64_t size, Gathered& out) {
    Walk file{from, size, 0, size};

    std::string brand;
    std::vector<std::string> brands;
    bool moov = false;
    bool video = false;
    std::optional<std::chrono::milliseconds> whole;
    std::optional<std::chrono::system_clock::time_point> made_at;
    std::uint32_t movie_scale = 0;
    std::vector<std::pair<Track, std::size_t>> listed;
    std::vector<Track> texts;
    std::vector<std::uint32_t> chaptered;
    std::vector<Chapter> nero;
    std::optional<Track> sound;

    while (true) {
        std::optional<Box> top = co_await boxed(file, out);

        if (!top) break;

        if (top->type == "ftyp") {
            co_await top->body.load(4 + 4 + 4 * most_brands);
            brand = top->body.chars(4);
            top->body.skip(4);

            brands = {brand};

            while (top->body.left() >= 4 && brands.size() <= most_brands && !top->body.spoiled()) brands.push_back(top->body.chars(4));

            continue;
        }

        if (top->type != "moov") continue;

        moov = true;

        while (true) {
            std::optional<Box> box = co_await boxed(top->body, out);

            if (!box) break;

            if (box->type == "mvhd") {
                co_await box->body.load(4 + 16 + 4 + 8);
                made_at = made_on(box->body);
                movie_scale = scale_of(box->body);
                whole = lasting(box->body);
            } else if (box->type == "trak") {
                Track track;

                co_await track_read(box->body, track, out);

                if (track.handler == "vide") video = true;

                const std::size_t before = out.into.streams.size();

                if (std::optional<Stream> stream = streamed(track, movie_scale)) out.stream(std::move(*stream));

                if (out.into.streams.size() > before) listed.emplace_back(track, before);

                chaptered.insert(chaptered.end(), track.chaptered.begin(), track.chaptered.end());

                if (track.handler == "text" || track.handler == "sbtl") texts.push_back(track);

                if (track.handler == "soun" && !sound) sound = std::move(track);
            } else if (box->type == "udta") {
                while (true) {
                    std::optional<Box> inner = co_await boxed(box->body, out);

                    if (!inner) break;

                    if (inner->type == "meta") {
                        co_await read_meta(inner->body, out);
                    } else if (inner->type == "chpl") {
                        co_await inner->body.load(4 + 4 + 1 + 255 * (8 + 1 + 255));
                        nero = nero_read(inner->body, whole);
                    }
                }
            } else if (box->type == "meta") {
                co_await read_meta(box->body, out);
            }

            if (out.done()) co_return;
        }

        break;
    }

    const bool quick = brand == "qt  ";

    if (!video && (sound || brand.starts_with("M4"))) out.into.type = "audio/mp4";
    else out.into.type = quick ? "video/quicktime" : "video/mp4";

    if (!moov) {
        out.damage();

        co_return;
    }

    co_await read_frames(from, listed, movie_scale, out);

    for (const auto& [track, at] : listed) {
        Stream& stream = out.into.streams[at];

        if (stream.encoder.empty() && track.compressor.starts_with("Lavc")) stream.encoder = track.compressor;
    }

    const auto marked = std::find_if(texts.begin(), texts.end(), [&chaptered](const Track& one) {
        return one.stream.number && std::find(chaptered.begin(), chaptered.end(), *one.stream.number) != chaptered.end();
    });
    std::vector<Chapter> chapters;

    if (marked != texts.end()) chapters = co_await marks_read(from, *marked);

    if (chapters.empty()) chapters = std::move(nero);

    for (Chapter& one : chapters) out.add_chapter(std::move(one));

    Container container{.format = "MPEG-4", .version = trimmed_brand(brand), .made = made_at};

    for (const std::string& one : brands) container.brands.push_back(trimmed_brand(one));

    for (const Field& one : out.into.fields) {
        const std::string* said = std::get_if<std::string>(&one.value);

        if (one.scheme != Scheme::itunes || said == nullptr) continue;

        if (one.key == "©too") container.application = *said;
        else if (one.key == "com.apple.quicktime.creationdate") container.offset = offset_written(*said);
    }

    out.into.container = std::move(container);

    Properties& made = out.into.properties;

    // The duration from mvhd is the presentation time (after the edit list, without the AAC priming
    // samples); the track's mdhd counts the media samples including the priming, and is used only
    // when mvhd says nothing.
    if (sound) made = sound->sound;

    made.duration = whole ? whole : sound ? sound->duration : std::nullopt;

    if (!made.bitrate && made.duration && made.duration->count() > 0)
        made.bitrate = static_cast<std::uint32_t>(size * 8 * 1000 / static_cast<std::uint64_t>(made.duration->count()));
}

}
