#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tagging.hpp"

// Matroska and WebM (mkv, mka, webm), ported from talcite-adapters' tags. The file is a tree of
// EBML elements: an id of one to four bytes that keeps its marker bits (0x1A45DFA3 for the EBML
// header), a size of one to eight bytes without them, and the content. A size of all ones means
// "unknown": the element lasts to the end of its parent, which live recordings write for the
// Segment and the Clusters.
//
// Read here: the document type and its version from the EBML header (matroska or webm), and from
// the Segment the Info (the duration in units of the timestamp scale, by default a millisecond,
// the title of the whole file, which MakeMKV and "mkvmerge --title" write, as the field TITLE, the
// segment's id, the programs that wrote it and the date) and the Tracks: every track entry becomes
// a stream with its number, codec, language, name and flags, a picture's size, display aspect,
// frame rate, profile, chroma subsampling, bit depth and colours (PQ and HLG mean HDR, with the
// mastering display and the light levels), a sound's channels, sample rate and depth. Both stand
// before the first Cluster in what mkvmerge and ffmpeg write, and the reading stops at the first
// Cluster: past it come the frames, possibly gigabytes of them. Of the Tags, which writers put
// after the Clusters, only the statistics mkvmerge writes for each track are read (its bitrate,
// frames and bytes), where the SeekHead says the Tags lie: one more read near the end of the file.
// An element of known size that fits in the window is loaded together with its header; a larger
// one is read piece by piece.
namespace tal::meta::tagging {

namespace {

constexpr std::uint32_t ebml_head = 0x1A45DFA3;
constexpr std::uint32_t doc_type = 0x4282;
constexpr std::uint32_t doc_type_version = 0x4287;
constexpr std::uint32_t seek_head = 0x114D9B74;
constexpr std::uint32_t seek = 0x4DBB;
constexpr std::uint32_t seek_id = 0x53AB;
constexpr std::uint32_t seek_position = 0x53AC;
constexpr std::uint32_t segment_uid = 0x73A4;
constexpr std::uint32_t muxing_app = 0x4D80;
constexpr std::uint32_t writing_app = 0x5741;
constexpr std::uint32_t date_utc = 0x4461;
constexpr std::uint32_t track_number = 0xD7;
constexpr std::uint32_t track_uid = 0x73C5;
constexpr std::uint32_t flag_default = 0x88;
constexpr std::uint32_t flag_forced = 0x55AA;
constexpr std::uint32_t flag_hearing_impaired = 0x55AB;
constexpr std::uint32_t flag_commentary = 0x55AF;
constexpr std::uint32_t default_duration = 0x23E383;
constexpr std::uint32_t display_width = 0x54B0;
constexpr std::uint32_t display_height = 0x54BA;
constexpr std::uint32_t display_unit = 0x54B2;
constexpr std::uint32_t matrix_coefficients = 0x55B1;
constexpr std::uint32_t chroma_subsampling_horz = 0x55B3;
constexpr std::uint32_t chroma_subsampling_vert = 0x55B4;
constexpr std::uint32_t range = 0x55B9;
constexpr std::uint32_t primaries = 0x55BB;
constexpr std::uint32_t max_cll = 0x55BC;
constexpr std::uint32_t max_fall = 0x55BD;
constexpr std::uint32_t mastering_metadata = 0x55D0;
constexpr std::uint32_t luminance_max = 0x55D9;
constexpr std::uint32_t luminance_min = 0x55DA;
constexpr std::uint32_t tags = 0x1254C367;
constexpr std::uint32_t tag = 0x7373;
constexpr std::uint32_t targets = 0x63C0;
constexpr std::uint32_t tag_track_uid = 0x63C5;
constexpr std::uint32_t simple_tag = 0x67C8;
constexpr std::uint32_t tag_name = 0x45A3;
constexpr std::uint32_t tag_string = 0x4487;
constexpr std::uint32_t segment = 0x18538067;
constexpr std::uint32_t info = 0x1549A966;
constexpr std::uint32_t timestamp_scale = 0x2AD7B1;
constexpr std::uint32_t duration = 0x4489;
constexpr std::uint32_t title = 0x7BA9;
constexpr std::uint32_t tracks = 0x1654AE6B;
constexpr std::uint32_t track_entry = 0xAE;
constexpr std::uint32_t track_type = 0x83;
constexpr std::uint32_t codec_id = 0x86;
constexpr std::uint32_t codec_private = 0x63A2;
constexpr std::uint32_t language = 0x22B59C;
constexpr std::uint32_t language_bcp47 = 0x22B59D;
constexpr std::uint32_t track_name = 0x536E;
constexpr std::uint32_t video = 0xE0;
constexpr std::uint32_t pixel_width = 0xB0;
constexpr std::uint32_t pixel_height = 0xBA;
constexpr std::uint32_t colour = 0x55B0;
constexpr std::uint32_t bits_per_channel = 0x55B2;
constexpr std::uint32_t transfer_characteristics = 0x55BA;
constexpr std::uint32_t audio = 0xE1;
constexpr std::uint32_t sampling_frequency = 0xB5;
constexpr std::uint32_t channels = 0x9F;
constexpr std::uint32_t bit_depth = 0x6264;
constexpr std::uint32_t cluster = 0x1F43B675;

// How many bytes of a string element are read; a longer one is cut at a character's boundary.
constexpr std::size_t most_said = 256;

// The default timestamp scale: nanoseconds per unit of the duration, so a unit is a millisecond.
constexpr std::uint64_t millisecond = 1'000'000;

// Longer than this is not a running time but garbage: a hundred thousand hours, in milliseconds.
constexpr double longest = 3.6e11;

// The moment DateUTC counts from, 2001-01-01 00:00:00 UTC, in seconds of the Unix epoch.
constexpr std::int64_t millennium = 978'307'200;

// The bytes of CodecPrivate read for the profile: enough for avcC with its parameter sets.
constexpr std::size_t most_private = 256;

struct Element {
    std::uint32_t id = 0;
    Walk body;
};

// The id of the next element, with its marker bits, as the specification writes ids. None for a
// first byte that marks no length of one to four bytes, or past the parent.
[[nodiscard]] std::optional<std::uint32_t> identified(Walk& parent) {
    const std::uint8_t first = parent.u8();
    const int length = first >= 0x80 ? 1 : first >= 0x40 ? 2 : first >= 0x20 ? 3 : first >= 0x10 ? 4 : 0;

    std::uint32_t made = first;

    for (int at = 1; at < length; ++at) made = (made << 8) | parent.u8();

    if (length == 0 || parent.spoiled()) return std::nullopt;

    return made;
}

struct Size {
    std::uint64_t value = 0;
    bool unknown = false;
};

// The size of the next element: the leading zeros of the first byte give its length, the marker
// bit is dropped, and all ones that remain mean an unknown size. None for a first byte of zero
// (a length over eight bytes) or past the parent.
[[nodiscard]] std::optional<Size> sized(Walk& parent) {
    const std::uint8_t first = parent.u8();

    if (first == 0) return std::nullopt;

    const int length = std::countl_zero(first) + 1;
    const std::uint8_t marker = static_cast<std::uint8_t>(0x80u >> (length - 1));

    std::uint64_t value = first & (marker - 1u);
    std::uint64_t ones = marker - 1u;

    for (int at = 1; at < length; ++at) {
        value = (value << 8) | parent.u8();
        ones = (ones << 8) | 0xFFu;
    }

    if (parent.spoiled()) return std::nullopt;

    return Size{value, value == ones};
}

// The next element from the parent's cursor, or none when the parent has ended. An element of
// unknown size takes the rest of the parent; one that promises more than the parent holds is
// clipped, and a broken id or size ends the parent: the file is damaged. A body of known size that
// fits in the window is loaded right after the header, so that the part holds it in memory.
[[nodiscard]] Task<std::optional<Element>> next(Walk& parent, Gathered& out) {
    if (parent.left() < 2) co_return std::nullopt;

    co_await parent.need(4 + 8);

    const std::optional<std::uint32_t> id = identified(parent);
    const std::optional<Size> size = id ? sized(parent) : std::nullopt;

    if (!size) {
        out.damaged();
        parent.seek(parent.end());

        co_return std::nullopt;
    }

    if (size->unknown) co_return Element{*id, parent.part(parent.left())};

    if (size->value > parent.left()) out.damaged();

    if (size->value <= windowed()) co_await parent.need(static_cast<std::size_t>(size->value));

    co_return Element{*id, parent.part(size->value)};
}

// An unsigned integer element: up to eight bytes, big-endian. None when it is longer or truncated.
[[nodiscard]] std::optional<std::uint64_t> unsigned_of(Walk& body) {
    if (body.left() > 8 || body.spoiled()) return std::nullopt;

    std::uint64_t made = 0;

    while (body.left() > 0) made = (made << 8) | body.u8();

    if (body.spoiled()) return std::nullopt;

    return made;
}

// A float element: four or eight bytes, IEEE 754 big-endian; an empty one is zero. None for any
// other length.
[[nodiscard]] std::optional<double> float_of(Walk& body) {
    if (body.spoiled()) return std::nullopt;

    double made = 0;

    if (body.left() == 4) made = std::bit_cast<float>(body.be32());
    else if (body.left() == 8) made = std::bit_cast<double>(body.be64());
    else if (body.left() != 0) return std::nullopt;

    if (body.spoiled()) return std::nullopt;

    return made;
}

struct Seen {
    std::optional<double> duration;
    std::uint64_t scale = millisecond;
    bool info = false;
    bool tracks = false;
    bool video = false;
    bool audio = false;
    Container container;
    std::optional<std::uint64_t> tags_at;
    std::vector<std::pair<std::uint64_t, std::size_t>> uids;
};

// A signed integer element: up to eight bytes, big-endian, two's complement. None when it is
// longer, empty or truncated.
[[nodiscard]] std::optional<std::int64_t> signed_of(Walk& body) {
    const std::uint64_t length = body.left();
    const std::optional<std::uint64_t> raw = length > 0 ? unsigned_of(body) : std::nullopt;

    if (!raw) return std::nullopt;

    if (length == 8) return std::bit_cast<std::int64_t>(*raw);

    const std::uint64_t sign = std::uint64_t{1} << (length * 8 - 1);

    return static_cast<std::int64_t>(*raw ^ sign) - static_cast<std::int64_t>(sign);
}

// The bytes of a binary element as lower-case hexadecimal, at most sixteen of them.
[[nodiscard]] std::string hex_of(Walk& body) {
    static constexpr char digits[] = "0123456789abcdef";
    const std::uint64_t many = std::min<std::uint64_t>(body.left(), 16);
    std::string made;

    for (std::uint64_t at = 0; at < many; ++at) {
        const std::uint8_t one = body.u8();

        made += digits[one >> 4];
        made += digits[one & 0x0F];
    }

    return body.spoiled() ? std::string{} : made;
}

// A string element (ASCII or UTF-8) as UTF-8, without the NULs that may pad it, at most `most_said`
// bytes of it: a longer one is cut before the character the limit falls in, and a broken sequence
// becomes the replacement character (`utf8`).
[[nodiscard]] std::string text_of(Walk& body) {
    const bool cut = body.left() > most_said;
    std::string made = body.chars(static_cast<std::size_t>(std::min<std::uint64_t>(body.left(), most_said)));

    if (cut) {
        std::size_t lead = made.size();

        while (lead > 0 && (static_cast<unsigned char>(made[lead - 1]) & 0xC0) == 0x80) --lead;

        if (lead > 0) {
            const auto first = static_cast<unsigned char>(made[lead - 1]);
            const std::size_t length = (first & 0xE0) == 0xC0 ? 2 : (first & 0xF0) == 0xE0 ? 3 : (first & 0xF8) == 0xF0 ? 4 : 1;

            if (made.size() - (lead - 1) < length) made.resize(lead - 1);
        }
    }

    return utf8(std::as_bytes(std::span{made.data(), made.size()}));
}

// The Info element: the timestamp scale, the duration in its units, the title, the segment's id,
// the programs that wrote the file (the library muxing, the application writing) and the date
// (nanoseconds since the start of 2001). Each child is loaded up to `most_said` bytes, the most
// any of them reads.
[[nodiscard]] Task<void> info_read(Walk& body, Seen& seen, Gathered& out) {
    seen.info = true;

    while (true) {
        std::optional<Element> one = co_await next(body, out);

        if (!one) break;

        co_await one->body.need(most_said);

        if (one->id == timestamp_scale) {
            if (const std::optional<std::uint64_t> scale = unsigned_of(one->body); scale && *scale > 0) seen.scale = *scale;
        } else if (one->id == duration) {
            seen.duration = float_of(one->body);
        } else if (one->id == title) {
            if (std::string said = text_of(one->body); !said.empty()) out.field(Scheme::matroska, "TITLE", std::move(said));
        } else if (one->id == segment_uid) {
            seen.container.id = hex_of(one->body);
        } else if (one->id == muxing_app) {
            seen.container.library = text_of(one->body);
        } else if (one->id == writing_app) {
            seen.container.application = text_of(one->body);
        } else if (one->id == date_utc) {
            if (const std::optional<std::int64_t> since = signed_of(one->body))
                seen.container.made = std::chrono::system_clock::time_point{} + std::chrono::seconds{millennium} +
                                      std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::nanoseconds{*since});
        }
    }
}

// The codec of a CodecID, in the short names of the meta streams; an id not listed stays as the
// file says it.
[[nodiscard]] std::string codec_named(const std::string& id) {
    static constexpr std::pair<std::string_view, std::string_view> exact[] = {
        {"V_MPEG4/ISO/AVC", "h264"}, {"V_MPEGH/ISO/HEVC", "hevc"}, {"V_AV1", "av1"}, {"V_VP9", "vp9"}, {"V_VP8", "vp8"},
        {"V_MPEG2", "mpeg2"}, {"V_MPEG1", "mpeg1"}, {"V_FFV1", "ffv1"}, {"V_THEORA", "theora"}, {"V_MJPEG", "mjpeg"},
        {"V_PRORES", "prores"}, {"A_MPEG/L3", "mp3"}, {"A_MPEG/L2", "mp2"}, {"A_MPEG/L1", "mp1"}, {"A_AC3", "ac3"},
        {"A_EAC3", "eac3"}, {"A_TRUEHD", "truehd"}, {"A_FLAC", "flac"}, {"A_ALAC", "alac"}, {"A_OPUS", "opus"},
        {"A_VORBIS", "vorbis"}, {"A_WAVPACK4", "wavpack"}, {"S_TEXT/UTF8", "srt"}, {"S_TEXT/ASCII", "srt"},
        {"S_TEXT/ASS", "ass"}, {"S_TEXT/SSA", "ssa"}, {"S_TEXT/WEBVTT", "webvtt"}, {"S_HDMV/PGS", "pgs"},
        {"S_VOBSUB", "vobsub"}, {"S_DVBSUB", "dvb"}};
    static constexpr std::pair<std::string_view, std::string_view> leading[] = {
        {"V_MPEG4/ISO/", "mpeg4"}, {"A_AAC", "aac"}, {"A_DTS", "dts"}, {"A_PCM/", "pcm"}};

    for (const auto& [given, made] : exact)
        if (id == given) return std::string{made};

    for (const auto& [given, made] : leading)
        if (id.starts_with(given)) return std::string{made};

    return id;
}

// Whether the codec keeps every sample as it was, so that its bit depth means something.
[[nodiscard]] bool lossless(const std::string& codec) {
    return codec == "pcm" || codec == "flac" || codec == "alac" || codec == "wavpack" || codec == "truehd";
}

// The MasteringMetadata of a Colour element: the chromaticities of the three primaries and of
// the white point, then the luminance at its brightest and darkest, in candelas per square metre.
// None unless every one of the ten is there as a number.
[[nodiscard]] Task<std::optional<Mastering>> mastering_read(Walk& body, Gathered& out) {
    std::array<std::optional<double>, 10> got{};

    while (true) {
        std::optional<Element> one = co_await next(body, out);

        if (!one) break;

        co_await one->body.need(8);

        if (one->id >= 0x55D1 && one->id <= 0x55DA) got[one->id - 0x55D1] = float_of(one->body);
    }

    if (std::any_of(got.begin(), got.end(), [](const std::optional<double>& value) { return !value || !std::isfinite(*value) || *value < 0; })) co_return std::nullopt;

    Mastering made;

    for (std::size_t at = 0; at < 3; ++at) made.primaries[at] = Chromaticity{*got[2 * at], *got[2 * at + 1]};

    made.white = Chromaticity{*got[6], *got[7]};
    made.brightest = *got[luminance_max - 0x55D1];
    made.darkest = *got[luminance_min - 0x55D1];

    co_return made;
}

// The Colour element of a Video: the bit depth and the transfer of the stream, and its colours by
// the codes of ITU-T H.273 (primaries, transfer, matrix), the range (1 limited, 2 full), the light
// levels (MaxCLL, MaxFALL) and the mastering display; the chroma subsampling from the
// subsampling of the two axes (the codec's own configuration, read after, has the last word).
// None of the colours when the element says none of them.
[[nodiscard]] Task<void> colour_read(Walk& body, Stream& made, Gathered& out) {
    Colour said;
    std::optional<std::uint64_t> across;
    std::optional<std::uint64_t> down;

    while (true) {
        std::optional<Element> one = co_await next(body, out);

        if (!one) break;

        if (one->id == mastering_metadata) {
            said.mastering = co_await mastering_read(one->body, out);

            continue;
        }

        co_await one->body.need(8);

        const std::optional<std::uint64_t> value = unsigned_of(one->body);

        if (!value) continue;

        const auto code = [&value]() { return *value < 256 ? std::optional<std::uint8_t>{static_cast<std::uint8_t>(*value)} : std::nullopt; };
        const auto light = [&value]() { return *value < 0x10000 ? std::optional<std::uint16_t>{static_cast<std::uint16_t>(*value)} : std::nullopt; };

        switch (one->id) {
            case bits_per_channel:
                if (*value > 0 && *value <= 32) made.depth = static_cast<std::uint16_t>(*value);

                break;
            case transfer_characteristics:
                made.transfer = transfer_of(*value);
                said.transfer = code();
                break;
            case primaries: said.primaries = code(); break;
            case matrix_coefficients: said.matrix = code(); break;
            case range:
                if (*value == 1 || *value == 2) said.full_range = *value == 2;

                break;
            case max_cll: said.brightest_content = light(); break;
            case max_fall: said.brightest_frame = light(); break;
            case chroma_subsampling_horz: across = *value; break;
            case chroma_subsampling_vert: down = *value; break;
            default: break;
        }
    }

    if (across && down && *across <= 1 && *down <= 1) made.chroma = *across == 0 ? "4:4:4" : *down == 1 ? "4:2:0" : "4:2:2";

    if (!(said == Colour{})) made.colour = said;
}

// The Video element of a track entry: the size, the display size (each side the picture's own
// where it is not given) that gives the display aspect in any known unit, and the Colour
// (`colour_read`). Each number is loaded with its eight bytes at most before it is read.
[[nodiscard]] Task<void> video_read(Walk& body, Stream& made, Gathered& out) {
    std::optional<std::uint64_t> shown_wide;
    std::optional<std::uint64_t> shown_high;
    std::uint64_t unit = 0;

    while (true) {
        std::optional<Element> one = co_await next(body, out);

        if (!one) break;

        if (one->id == colour) {
            co_await colour_read(one->body, made, out);

            continue;
        }

        co_await one->body.need(8);

        if (one->id == pixel_width) {
            if (const std::optional<std::uint64_t> value = unsigned_of(one->body); value && *value > 0 && *value < 0x10000)
                made.width = static_cast<std::uint32_t>(*value);
        } else if (one->id == pixel_height) {
            if (const std::optional<std::uint64_t> value = unsigned_of(one->body); value && *value > 0 && *value < 0x10000)
                made.height = static_cast<std::uint32_t>(*value);
        } else if (one->id == display_width) {
            shown_wide = unsigned_of(one->body);
        } else if (one->id == display_height) {
            shown_high = unsigned_of(one->body);
        } else if (one->id == display_unit) {
            unit = unsigned_of(one->body).value_or(0);
        }
    }

    if (unit <= 3) made.aspect = reduced(shown_wide.value_or(made.width.value_or(0)), shown_high.value_or(made.height.value_or(0)));
}

// The Audio element of a track entry: the sample rate, the channels (one when not given) and the
// bit depth. Each number is loaded with its eight bytes at most before it is read.
[[nodiscard]] Task<void> audio_read(Walk& body, Stream& made, Gathered& out) {
    made.channels = std::uint16_t{1};

    while (true) {
        std::optional<Element> one = co_await next(body, out);

        if (!one) break;

        co_await one->body.need(8);

        if (one->id == sampling_frequency) {
            if (const std::optional<double> value = float_of(one->body); value && *value >= 1 && *value < 1e7)
                made.rate = static_cast<std::uint32_t>(std::llround(*value));
        } else if (one->id == channels) {
            if (const std::optional<std::uint64_t> value = unsigned_of(one->body); value && *value > 0 && *value < 0x10000)
                made.channels = static_cast<std::uint16_t>(*value);
        } else if (one->id == bit_depth) {
            if (const std::optional<std::uint64_t> value = unsigned_of(one->body); value && *value > 0 && *value <= 64)
                made.depth = static_cast<std::uint16_t>(*value);
        }
    }
}

// One track entry as a stream: video (type 1), audio (2) or subtitles (17); other types (buttons,
// logos, complex tracks) are none. The language is English when the entry does not say it, as the
// specification sets; a BCP 47 language takes the place of the older code. The flags take the
// specification's defaults (on by default, not forced) where the entry leaves them out; a picture
// gets its profile and chroma subsampling from CodecPrivate (`profiled`) and its frame rate from
// DefaultDuration, a constant one. The track's UID goes to `uid` (zero without one), for the tags
// that name it. Each child is loaded up to `most_said` bytes, the most any of the simple ones
// reads.
[[nodiscard]] Task<std::optional<Stream>> track_read(Walk& body, std::uint64_t& uid, Gathered& out) {
    Stream made;
    std::optional<std::uint64_t> kind;
    std::optional<std::uint64_t> lasting;
    std::string older = "eng";
    std::string newer;
    Bytes data;

    made.by_default = true;
    made.forced = false;

    while (true) {
        std::optional<Element> one = co_await next(body, out);

        if (!one) break;

        co_await one->body.need(most_said);

        switch (one->id) {
            case track_type: kind = unsigned_of(one->body); break;
            case codec_id: made.codec = codec_named(text_of(one->body)); break;
            case codec_private: data = one->body.bytes(static_cast<std::size_t>(std::min<std::uint64_t>(one->body.left(), most_private))); break;
            case track_number:
                if (const std::optional<std::uint64_t> value = unsigned_of(one->body); value && *value > 0 && *value <= 0xFFFFFFFFu)
                    made.number = static_cast<std::uint32_t>(*value);

                break;
            case track_uid: uid = unsigned_of(one->body).value_or(0); break;
            case flag_default: made.by_default = unsigned_of(one->body).value_or(1) != 0; break;
            case flag_forced: made.forced = unsigned_of(one->body).value_or(0) != 0; break;
            case flag_hearing_impaired: made.hearing_impaired = unsigned_of(one->body).value_or(0) != 0; break;
            case flag_commentary: made.commentary = unsigned_of(one->body).value_or(0) != 0; break;
            case default_duration: lasting = unsigned_of(one->body); break;
            case language: older = text_of(one->body); break;
            case language_bcp47: newer = text_of(one->body); break;
            case track_name: made.name = text_of(one->body); break;
            case video: co_await video_read(one->body, made, out); break;
            case audio: co_await audio_read(one->body, made, out); break;
            default: break;
        }
    }

    if (kind == 1u) made.kind = Stream::Kind::video;
    else if (kind == 2u) made.kind = Stream::Kind::audio;
    else if (kind == 17u) made.kind = Stream::Kind::subtitle;
    else co_return std::nullopt;

    if (made.kind != Stream::Kind::audio) made.channels.reset();

    made.language = newer.empty() ? older : newer;

    // Windows codecs carry their header in CodecPrivate: BITMAPINFOHEADER with the four characters
    // at byte 16, WAVEFORMATEX with the format tag at byte 0.
    if (made.codec == "V_MS/VFW/FOURCC" && data.size() >= 20)
        made.codec = vfw_codec(std::string(reinterpret_cast<const char*>(data.data()) + 16, 4));
    else if (made.codec == "A_MS/ACM" && data.size() >= 2)
        made.codec = acm_codec(static_cast<std::uint16_t>(std::to_integer<unsigned>(data[0]) | (std::to_integer<unsigned>(data[1]) << 8)));

    if (made.kind == Stream::Kind::video && !made.depth) made.depth = depth_in(made.codec, data);

    if (made.kind == Stream::Kind::video) profiled(made.codec, data, made);

    if (made.kind == Stream::Kind::video && lasting && *lasting > 0) {
        made.frame_rate = frame_rate_of(1e9 / static_cast<double>(*lasting));
        made.constant_rate = made.frame_rate.has_value();
    }

    // A lossy sound has no depth of its own; the one a muxer writes is the decoder's sample format.
    if (made.kind == Stream::Kind::audio && !lossless(made.codec)) made.depth.reset();

    co_return made;
}

// The Tracks element: every track entry as a stream, with the UID of each one taken, and whether
// there is a video and a sound track.
[[nodiscard]] Task<void> tracks_read(Walk& body, Seen& seen, Gathered& out) {
    seen.tracks = true;

    while (true) {
        std::optional<Element> entry = co_await next(body, out);

        if (!entry) break;

        if (entry->id != track_entry) continue;

        std::uint64_t uid = 0;
        std::optional<Stream> one = co_await track_read(entry->body, uid, out);

        if (!one) continue;

        if (one->kind == Stream::Kind::video) seen.video = true;

        if (one->kind == Stream::Kind::audio) seen.audio = true;

        const std::size_t before = out.into.streams.size();

        out.stream(std::move(*one));

        if (uid != 0 && out.into.streams.size() > before) seen.uids.emplace_back(uid, before);
    }
}

// The SeekHead element: where the Tags lie, counted from the start of the Segment's data.
[[nodiscard]] Task<void> seek_head_read(Walk& body, Seen& seen, Gathered& out) {
    while (true) {
        std::optional<Element> entry = co_await next(body, out);

        if (!entry) break;

        if (entry->id != seek) continue;

        std::optional<std::uint64_t> id;
        std::optional<std::uint64_t> position;

        while (true) {
            std::optional<Element> one = co_await next(entry->body, out);

            if (!one) break;

            co_await one->body.need(8);

            if (one->id == seek_id) id = unsigned_of(one->body);
            else if (one->id == seek_position) position = unsigned_of(one->body);
        }

        if (id == tags && position) seen.tags_at = position;
    }
}

// One Tag of the Tags: the statistics mkvmerge writes for a track (BPS, NUMBER_OF_FRAMES,
// NUMBER_OF_BYTES, in decimal), given to the stream whose UID its Targets name. Other tags are
// passed.
[[nodiscard]] Task<void> statistics_read(Walk& body, Seen& seen, Gathered& out) {
    std::optional<std::uint64_t> uid;
    std::vector<std::pair<std::string, std::string>> said;

    while (true) {
        std::optional<Element> one = co_await next(body, out);

        if (!one) break;

        if (one->id == targets) {
            while (true) {
                std::optional<Element> inner = co_await next(one->body, out);

                if (!inner) break;

                co_await inner->body.need(8);

                if (inner->id == tag_track_uid) uid = unsigned_of(inner->body);
            }
        } else if (one->id == simple_tag) {
            std::string name;
            std::string value;

            while (true) {
                std::optional<Element> inner = co_await next(one->body, out);

                if (!inner) break;

                co_await inner->body.need(most_said);

                if (inner->id == tag_name) name = text_of(inner->body);
                else if (inner->id == tag_string) value = text_of(inner->body);
            }

            said.emplace_back(std::move(name), std::move(value));
        }
    }

    const auto found = std::find_if(seen.uids.begin(), seen.uids.end(), [&uid](const auto& one) { return uid == one.first; });

    if (!uid || found == seen.uids.end()) co_return;

    Stream& stream = out.into.streams[found->second];

    for (const auto& [name, value] : said) {
        std::uint64_t number = 0;
        const auto [end, fault] = std::from_chars(value.data(), value.data() + value.size(), number);

        if (fault != std::errc{} || end != value.data() + value.size()) continue;

        if (name == "BPS" && number > 0 && number <= 0xFFFFFFFFu) stream.bitrate = static_cast<std::uint32_t>(number);
        else if (name == "NUMBER_OF_FRAMES") stream.frames = number;
        else if (name == "NUMBER_OF_BYTES") stream.bytes = number;
    }
}

// The Tags element at `at` in the Segment `parent` (its data starting at `start`): the statistics
// of each Tag (`statistics_read`). Nothing when the position lies outside the Segment or holds no
// Tags.
[[nodiscard]] Task<void> tags_read(const Walk& parent, std::uint64_t start, std::uint64_t at, Seen& seen, Gathered& out) {
    if (at > parent.end() - start) co_return;

    Walk from{parent.reader(), parent.size(), start + at, parent.end()};
    std::optional<Element> found = co_await next(from, out);

    if (!found || found->id != tags) co_return;

    while (true) {
        std::optional<Element> one = co_await next(found->body, out);

        if (!one) break;

        if (one->id == tag) co_await statistics_read(one->body, seen, out);
    }
}

}

// Parses a Matroska or WebM file of `size` bytes: the document type and its version from the EBML
// header, then the SeekHead, the Info and the Tracks of the first Segment, up to its first Cluster,
// and the statistics of the Tags where the SeekHead says they lie. Sets the type (video with a
// video track or without tracks, audio with sound tracks only), the duration and the container. A
// file without a Segment, or whose header is not EBML, is marked damaged.
Task<void> matroska(Reader& from, std::uint64_t size, Gathered& out) {
    Walk file{from, size, 0, size};

    const std::optional<Element> head = co_await next(file, out);

    if (!head || head->id != ebml_head) {
        out.damaged();

        co_return;
    }

    std::string document = "matroska";
    std::string version;
    Walk header = head->body;

    while (true) {
        std::optional<Element> one = co_await next(header, out);

        if (!one) break;

        if (one->id == doc_type_version) {
            co_await one->body.need(8);

            if (const std::optional<std::uint64_t> value = unsigned_of(one->body)) version = std::to_string(*value);
        }

        if (one->id != doc_type) continue;

        co_await one->body.need(16);
        document = one->body.chars(static_cast<std::size_t>(std::min<std::uint64_t>(one->body.left(), 16)));
    }

    const bool web = document == "webm";

    Seen seen;
    bool found = false;

    seen.container.format = web ? "WebM" : "Matroska";
    seen.container.version = version;

    while (true) {
        std::optional<Element> top = co_await next(file, out);

        if (!top) break;

        if (top->id != segment) continue;

        found = true;

        const Walk whole = top->body;
        const std::uint64_t start = whole.at();

        while (true) {
            std::optional<Element> child = co_await next(top->body, out);

            if (!child) break;

            if (child->id == cluster) break;

            if (child->id == seek_head && !seen.tags_at) co_await seek_head_read(child->body, seen, out);
            else if (child->id == info) co_await info_read(child->body, seen, out);
            else if (child->id == tracks) co_await tracks_read(child->body, seen, out);

            if (seen.info && seen.tracks) break;
        }

        if (seen.tags_at && !seen.uids.empty()) co_await tags_read(whole, start, *seen.tags_at, seen, out);

        break;
    }

    const bool sound = seen.audio && !seen.video;

    out.into.type = web ? (sound ? "audio/webm" : "video/webm") : (sound ? "audio/x-matroska" : "video/x-matroska");

    if (!found) {
        out.damaged();

        co_return;
    }

    out.into.container = seen.container;

    if (!seen.duration) co_return;

    const double lasting = *seen.duration * static_cast<double>(seen.scale) / 1e6;

    if (std::isfinite(lasting) && lasting > 0 && lasting < longest)
        out.into.properties.duration = std::chrono::milliseconds{static_cast<std::int64_t>(std::llround(lasting))};
}

}
