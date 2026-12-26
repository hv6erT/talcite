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
// the Segment the Info (the duration in units of the timestamp scale, by default a millisecond, the
// title of the whole file, which MakeMKV and "mkvmerge --title" write, as the field TITLE, the
// segment's id, the programs that wrote it and the date) and the Tracks: every track entry becomes
// a stream with its number, codec, language, name and flags, a picture's size, display aspect,
// frame rate, profile, chroma subsampling, bit depth and colours (PQ and HLG mean HDR, with the
// mastering display and the light levels), a sound's channels, sample rate and depth. Both stand
// before the first Cluster in what mkvmerge and ffmpeg write. Past it come the frames, possibly
// gigabytes of them: only the heads of the first blocks are read, which give each track's first
// timestamp (a sound's delay after the picture), a sound's first frame (its layout, commercial name
// and bitrate, `read_sound`) and a picture's (its encoder, `read_encoded`). A picture's Dolby
// Vision comes from the BlockAdditionMapping of its entry. The Chapters (of the default edition)
// and the AttachedFiles (listed, the cover art among them a picture) are read before the first
// Cluster or where the SeekHead says they lie. Of the Tags, which writers put after the Clusters,
// only the statistics mkvmerge writes for each track are read (its bitrate, frames and bytes),
// where the SeekHead says the Tags lie: one more read near the end of the file. An element of known
// size that fits in the window is loaded together with its header; a larger one is read piece by
// piece.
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
constexpr std::uint32_t cluster_timestamp = 0xE7;
constexpr std::uint32_t simple_block = 0xA3;
constexpr std::uint32_t block_group = 0xA0;
constexpr std::uint32_t block = 0xA1;
constexpr std::uint32_t content_encodings = 0x6D80;
constexpr std::uint32_t content_encoding = 0x6240;
constexpr std::uint32_t content_compression = 0x5034;
constexpr std::uint32_t content_comp_algo = 0x4254;
constexpr std::uint32_t content_comp_settings = 0x4255;
constexpr std::uint32_t block_addition_mapping = 0x41E4;
constexpr std::uint32_t block_add_id_type = 0x41E7;
constexpr std::uint32_t block_add_id_extra_data = 0x41ED;
constexpr std::uint32_t chapters = 0x1043A770;
constexpr std::uint32_t edition_entry = 0x45B9;
constexpr std::uint32_t edition_flag_hidden = 0x45BD;
constexpr std::uint32_t edition_flag_default = 0x45DB;
constexpr std::uint32_t chapter_atom = 0xB6;
constexpr std::uint32_t chapter_time_start = 0x91;
constexpr std::uint32_t chapter_time_end = 0x92;
constexpr std::uint32_t chapter_flag_hidden = 0x98;
constexpr std::uint32_t chapter_flag_enabled = 0x4598;
constexpr std::uint32_t chapter_display = 0x80;
constexpr std::uint32_t chap_string = 0x85;
constexpr std::uint32_t chap_language = 0x437C;
constexpr std::uint32_t chap_language_bcp47 = 0x437D;
constexpr std::uint32_t attached_files = 0x1941A469;
constexpr std::uint32_t attached_file = 0x61A7;
constexpr std::uint32_t file_description = 0x467E;
constexpr std::uint32_t file_name = 0x466E;
constexpr std::uint32_t file_media_type = 0x4660;
constexpr std::uint32_t file_data = 0x465C;

// How many bytes of a string element are read; a longer one is cut at a character's boundary.
constexpr std::size_t most_said = 256;

// The default timestamp scale: nanoseconds per unit of the duration, so a unit is a millisecond.
constexpr std::uint64_t millisecond = 1'000'000;

// Longer than this is not a running time but garbage: a hundred thousand hours, in milliseconds.
constexpr double longest = 3.6e11;

// The moment DateUTC counts from, 2001-01-01 00:00:00 UTC, in seconds of the Unix epoch.
constexpr std::int64_t millennium = 978'307'200;

// The bytes of a track's first frame read for its header, and of its CodecPrivate (whose
// decoder configuration may carry the encoder's SEI among its parameter sets).
constexpr std::size_t most_frame = 64 * 1024;

// How far the first frames are looked for: the bytes of the Clusters walked, and the blocks.
constexpr std::uint64_t most_walked = 16 * 1024 * 1024;
constexpr std::size_t most_blocks = 4000;

// The top elements passed after the Tracks while looking for the first Cluster.
constexpr std::size_t most_passed = 256;

// The chapter atoms read from all the editions, and the attachments listed.
constexpr std::size_t most_chapters = 1000;
constexpr std::size_t most_attachments = 256;

// The types of BlockAddIDType that carry Dolby Vision's configuration: dvcC, dvvC and dvwC.
constexpr std::array<std::uint64_t, 3> dolby_vision_types{0x64766343, 0x64767643, 0x64767743};

// The header-stripping compression of ContentCompAlgo: the bytes of ContentCompSettings were
// taken off the start of every frame.
constexpr std::uint64_t header_stripping = 3;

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
// fits in the window is loaded right after the header, so that the part holds it in memory, unless
// `load` says the body will be passed.
[[nodiscard]] Task<std::optional<Element>> next(Walk& parent, Gathered& out, bool load = true) {
    if (parent.left() < 2) co_return std::nullopt;

    co_await parent.load(4 + 8);

    const std::optional<std::uint32_t> id = identified(parent);
    const std::optional<Size> size = id ? sized(parent) : std::nullopt;

    if (!size) {
        out.damage();
        parent.seek(parent.end());

        co_return std::nullopt;
    }

    if (size->unknown) co_return Element{*id, parent.part(parent.left())};

    if (size->value > parent.left()) out.damage();

    if (load && size->value <= windowed()) co_await parent.load(static_cast<std::size_t>(size->value));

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

struct Tracked {
    std::uint64_t number = 0;
    std::size_t index = 0;
    Bytes stripped;
    unsigned length_size = 0;
    std::optional<std::int64_t> first;
};

struct Entry {
    std::uint64_t uid = 0;
    Bytes stripped;
    unsigned length_size = 0;
};

struct Seen {
    std::optional<double> duration;
    std::uint64_t scale = millisecond;
    bool info = false;
    bool tracks = false;
    bool video = false;
    bool audio = false;
    Container container;
    std::optional<std::uint64_t> tags_at;
    std::optional<std::uint64_t> chapters_at;
    std::optional<std::uint64_t> attachments_at;
    std::optional<std::uint64_t> info_at;
    std::optional<std::uint64_t> tracks_at;
    std::optional<std::uint64_t> head_at;
    bool chaptered = false;
    bool attached = false;
    std::vector<std::pair<std::uint64_t, std::size_t>> uids;
    std::vector<Tracked> tracked;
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
[[nodiscard]] Task<void> read_info(Walk& body, Seen& seen, Gathered& out) {
    seen.info = true;

    while (true) {
        std::optional<Element> one = co_await next(body, out);

        if (!one) break;

        co_await one->body.load(most_said);

        if (one->id == timestamp_scale) {
            if (const std::optional<std::uint64_t> scale = unsigned_of(one->body); scale && *scale > 0) seen.scale = *scale;
        } else if (one->id == duration) {
            seen.duration = float_of(one->body);
        } else if (one->id == title) {
            if (std::string said = text_of(one->body); !said.empty()) out.add_field(Scheme::matroska, "TITLE", std::move(said));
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

        co_await one->body.load(8);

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
// The colours prevail over the stream's (`put_colours`); none when the element says none of them.
[[nodiscard]] Task<void> read_colour(Walk& body, Stream& made, Gathered& out) {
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

        co_await one->body.load(8);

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

    put_colours(said, made, true);
}

// The Video element of a track entry: the size, the display size (each side the picture's own
// where it is not given) that gives the display aspect in any known unit, and the Colour
// (`read_colour`). Each number is loaded with its eight bytes at most before it is read.
[[nodiscard]] Task<void> read_video(Walk& body, Stream& made, Gathered& out) {
    std::optional<std::uint64_t> shown_wide;
    std::optional<std::uint64_t> shown_high;
    std::uint64_t unit = 0;

    while (true) {
        std::optional<Element> one = co_await next(body, out);

        if (!one) break;

        if (one->id == colour) {
            co_await read_colour(one->body, made, out);

            continue;
        }

        co_await one->body.load(8);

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
[[nodiscard]] Task<void> read_audio(Walk& body, Stream& made, Gathered& out) {
    made.channels = std::uint16_t{1};

    while (true) {
        std::optional<Element> one = co_await next(body, out);

        if (!one) break;

        co_await one->body.load(8);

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

// A BlockAdditionMapping of a track entry: Dolby Vision's configuration record when its
// BlockAddIDType is dvcC, dvvC or dvwC.
[[nodiscard]] Task<void> read_mapping(Walk& body, Stream& made, Gathered& out) {
    std::uint64_t kind = 0;
    Bytes record;

    while (true) {
        std::optional<Element> one = co_await next(body, out);

        if (!one) break;

        co_await one->body.load(most_said);

        if (one->id == block_add_id_type) kind = unsigned_of(one->body).value_or(0);
        else if (one->id == block_add_id_extra_data) record = one->body.bytes(static_cast<std::size_t>(std::min<std::uint64_t>(one->body.left(), most_said)));
    }

    if (std::find(dolby_vision_types.begin(), dolby_vision_types.end(), kind) != dolby_vision_types.end()) made.dolby_vision = dolby_vision_of(record);
}

// The ContentEncodings of a track entry: the bytes its header stripping took off every frame,
// none for another compression or none at all.
[[nodiscard]] Task<Bytes> stripping_read(Walk& body, Gathered& out) {
    Bytes made;

    while (true) {
        std::optional<Element> encoding = co_await next(body, out);

        if (!encoding) break;

        if (encoding->id != content_encoding) continue;

        while (true) {
            std::optional<Element> compression = co_await next(encoding->body, out);

            if (!compression) break;

            if (compression->id != content_compression) continue;

            std::uint64_t algorithm = 0;
            Bytes settings;

            while (true) {
                std::optional<Element> one = co_await next(compression->body, out);

                if (!one) break;

                co_await one->body.load(most_said);

                if (one->id == content_comp_algo) algorithm = unsigned_of(one->body).value_or(0);
                else if (one->id == content_comp_settings) settings = one->body.bytes(static_cast<std::size_t>(std::min<std::uint64_t>(one->body.left(), most_said)));
            }

            if (algorithm == header_stripping) made = std::move(settings);
        }
    }

    co_return made;
}

// One track entry as a stream, its CodecID kept as written: video (type 1), audio (2) or subtitles
// (17); other types (buttons, logos, complex tracks) are none. The language is English when the
// entry does not say it, as the specification sets; a BCP 47 language takes the place of the older
// code. The flags take the specification's defaults (on by default, not forced) where the entry
// leaves them out; a picture gets its profile and chroma subsampling from CodecPrivate
// (`read_profile`) and its frame rate from DefaultDuration, a constant one; AAC its profile and
// layout from its AudioSpecificConfig, Opus its layout from OpusHead. The track's UID (zero without
// one), for the tags that name it, and the bytes stripped off its frames go to `entry`. Each child
// is loaded up to `most_said` bytes, the most any of the simple ones reads.
[[nodiscard]] Task<std::optional<Stream>> track_read(Walk& body, Entry& entry, Gathered& out) {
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

        co_await one->body.load(most_said);

        switch (one->id) {
            case track_type: kind = unsigned_of(one->body); break;
            case codec_id:
                made.codec_id = text_of(one->body);
                made.codec = codec_named(made.codec_id);
                break;
            case codec_private:
                co_await one->body.load(most_frame);
                data = one->body.bytes(static_cast<std::size_t>(std::min<std::uint64_t>(one->body.left(), most_frame)));
                break;
            case track_number:
                if (const std::optional<std::uint64_t> value = unsigned_of(one->body); value && *value > 0 && *value <= 0xFFFFFFFFu)
                    made.number = static_cast<std::uint32_t>(*value);

                break;
            case track_uid: entry.uid = unsigned_of(one->body).value_or(0); break;
            case flag_default: made.by_default = unsigned_of(one->body).value_or(1) != 0; break;
            case flag_forced: made.forced = unsigned_of(one->body).value_or(0) != 0; break;
            case flag_hearing_impaired: made.hearing_impaired = unsigned_of(one->body).value_or(0) != 0; break;
            case flag_commentary: made.commentary = unsigned_of(one->body).value_or(0) != 0; break;
            case default_duration: lasting = unsigned_of(one->body); break;
            case language: older = text_of(one->body); break;
            case language_bcp47: newer = text_of(one->body); break;
            case track_name: made.name = text_of(one->body); break;
            case video: co_await read_video(one->body, made, out); break;
            case audio: co_await read_audio(one->body, made, out); break;
            case content_encodings: entry.stripped = co_await stripping_read(one->body, out); break;
            case block_addition_mapping: co_await read_mapping(one->body, made, out); break;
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

    if (made.kind == Stream::Kind::video) read_profile(made.codec, data, made);

    if (made.kind == Stream::Kind::video) read_configuration(data, made);

    if (made.codec == "h264" && data.size() > 4) entry.length_size = (std::to_integer<unsigned>(data[4]) & 3u) + 1;
    else if (made.codec == "hevc" && data.size() > 21) entry.length_size = (std::to_integer<unsigned>(data[21]) & 3u) + 1;

    if (made.kind == Stream::Kind::video && lasting && *lasting > 0) {
        made.frame_rate = frame_rate_of(1e9 / static_cast<double>(*lasting));
        made.constant_rate = made.frame_rate.has_value();
    }

    if (made.kind == Stream::Kind::audio && made.codec == "aac" && !data.empty()) read_aac_config(data, made);

    if (made.kind == Stream::Kind::audio && made.codec == "opus" && data.size() >= 19 && std::equal(data.begin(), data.begin() + 8, std::as_bytes(std::span{"OpusHead", 8}).begin()))
        read_opus_config(std::to_integer<unsigned>(data[9]), std::to_integer<unsigned>(data[18]), made);

    // A lossy sound has no depth of its own; the one a muxer writes is the decoder's sample format.
    if (made.kind == Stream::Kind::audio && !lossless(made.codec)) made.depth.reset();

    co_return made;
}

// The Tracks element: every track entry as a stream, with the UID and the number of each one
// taken (with the bytes stripped off its frames), and whether there is a video and a sound track.
[[nodiscard]] Task<void> read_tracks(Walk& body, Seen& seen, Gathered& out) {
    seen.tracks = true;

    while (true) {
        std::optional<Element> entry = co_await next(body, out);

        if (!entry) break;

        if (entry->id != track_entry) continue;

        Entry found;
        std::optional<Stream> one = co_await track_read(entry->body, found, out);

        if (!one) continue;

        const std::optional<std::uint32_t> number = one->number;

        if (one->kind == Stream::Kind::video) seen.video = true;

        if (one->kind == Stream::Kind::audio) seen.audio = true;

        const std::size_t before = out.into.streams.size();

        out.stream(std::move(*one));

        if (out.into.streams.size() <= before) continue;

        if (found.uid != 0) seen.uids.emplace_back(found.uid, before);

        if (number) seen.tracked.push_back(Tracked{*number, before, std::move(found.stripped), found.length_size, std::nullopt});
    }
}

// The SeekHead element: where the Info, the Tracks, the Tags, the Chapters, the AttachedFiles and
// a further SeekHead lie, counted from the start of the Segment's data; the first place given for
// each is kept.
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

            co_await one->body.load(8);

            if (one->id == seek_id) id = unsigned_of(one->body);
            else if (one->id == seek_position) position = unsigned_of(one->body);
        }

        if (!position) continue;

        std::optional<std::uint64_t>* const kept = id == info ? &seen.info_at
                                                 : id == tracks ? &seen.tracks_at
                                                 : id == tags ? &seen.tags_at
                                                 : id == chapters ? &seen.chapters_at
                                                 : id == attached_files ? &seen.attachments_at
                                                 : id == seek_head ? &seen.head_at
                                                                   : nullptr;

        if (kept != nullptr && !*kept) *kept = position;
    }
}

// A duration as the tags of Matroska write it, "HH:MM:SS.nnnnnnnnn" (the fraction of a second of
// any length, or none), to the nearest millisecond; none for one written otherwise.
[[nodiscard]] std::optional<std::chrono::milliseconds> clocked_tag(std::string_view text) {
    std::uint64_t parts[3]{};
    std::size_t at = 0;

    for (std::size_t part = 0; part < 3; ++part) {
        const auto [end, fault] = std::from_chars(text.data() + at, text.data() + text.size(), parts[part]);

        if (fault != std::errc{} || end == text.data() + at) return std::nullopt;

        at = static_cast<std::size_t>(end - text.data());

        if (part < 2 && (at >= text.size() || text[at++] != ':')) return std::nullopt;
    }

    if (parts[1] >= 60 || parts[2] >= 60 || parts[0] > 1'000'000) return std::nullopt;

    std::uint64_t nanoseconds = 0;

    if (at < text.size()) {
        if (text[at++] != '.' || at == text.size()) return std::nullopt;

        std::uint64_t scale = 100'000'000;

        for (; at < text.size(); ++at, scale /= 10) {
            if (text[at] < '0' || text[at] > '9') return std::nullopt;

            nanoseconds += static_cast<std::uint64_t>(text[at] - '0') * scale;
        }
    }

    return std::chrono::milliseconds{static_cast<std::int64_t>(((parts[0] * 60 + parts[1]) * 60 + parts[2]) * 1000 + (nanoseconds + 500'000) / 1'000'000)};
}

// One Tag of the Tags, given to the stream whose UID its Targets name: the statistics mkvmerge
// writes for a track (BPS, NUMBER_OF_FRAMES, NUMBER_OF_BYTES, in decimal), the duration ffmpeg and
// mkvmerge write (DURATION, `clocked_tag`), and the encoder ffmpeg writes (ENCODER), a picture's
// only when its SEI names none: the encoders of graphics cards and those of AV1 leave no other
// trace. Other tags are passed.
[[nodiscard]] Task<void> read_statistics(Walk& body, Seen& seen, Gathered& out) {
    std::optional<std::uint64_t> uid;
    std::vector<std::pair<std::string, std::string>> said;

    while (true) {
        std::optional<Element> one = co_await next(body, out);

        if (!one) break;

        if (one->id == targets) {
            while (true) {
                std::optional<Element> inner = co_await next(one->body, out);

                if (!inner) break;

                co_await inner->body.load(8);

                if (inner->id == tag_track_uid) uid = unsigned_of(inner->body);
            }
        } else if (one->id == simple_tag) {
            std::string name;
            std::string value;

            while (true) {
                std::optional<Element> inner = co_await next(one->body, out);

                if (!inner) break;

                co_await inner->body.load(most_said);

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
        if (name == "DURATION") stream.duration = clocked_tag(value);
        else if (name == "ENCODER" && !value.empty() && (stream.kind != Stream::Kind::video || stream.encoder.empty())) stream.encoder = value;

        std::uint64_t number = 0;
        const auto [end, fault] = std::from_chars(value.data(), value.data() + value.size(), number);

        if (fault != std::errc{} || end != value.data() + value.size()) continue;

        if (name == "BPS" && number > 0 && number <= 0xFFFFFFFFu) stream.bitrate = static_cast<std::uint32_t>(number);
        else if (name == "NUMBER_OF_FRAMES") stream.frames = number;
        else if (name == "NUMBER_OF_BYTES") stream.bytes = number;
    }
}

// The element of `id` at `at` in the Segment `parent` (its data starting at `start`), its body not
// loaded; none when the position lies outside the Segment or holds another element.
[[nodiscard]] Task<std::optional<Element>> located(const Walk& parent, std::uint64_t start, std::uint64_t at, std::uint32_t id, Gathered& out) {
    if (at > parent.end() - start) co_return std::nullopt;

    Walk from{parent.reader(), parent.size(), start + at, parent.end()};
    std::optional<Element> found = co_await next(from, out, false);

    if (!found || found->id != id) co_return std::nullopt;

    co_return found;
}

// The Tags element `found`: the statistics of each Tag (`read_statistics`).
[[nodiscard]] Task<void> read_tags(Element& found, Seen& seen, Gathered& out) {
    while (true) {
        std::optional<Element> one = co_await next(found.body, out);

        if (!one) break;

        if (one->id == tag) co_await read_statistics(one->body, seen, out);
    }
}

struct Edition {
    bool hidden = false;
    bool by_default = false;
    std::vector<Chapter> chapters;
};

// One ChapterAtom: its start and end (nanoseconds, as milliseconds), the title and language of its
// first ChapterDisplay (a BCP 47 language in place of the older code); none for a hidden or
// disabled chapter or one without a start. Atoms nested in it are not read.
[[nodiscard]] Task<std::optional<Chapter>> atom_read(Walk& body, Gathered& out) {
    Chapter made;
    bool started = false;
    bool shown = true;
    bool titled = false;

    while (true) {
        std::optional<Element> one = co_await next(body, out);

        if (!one) break;

        if (one->id == chapter_display) {
            std::string older;
            std::string newer;
            std::string title;

            while (true) {
                std::optional<Element> inner = co_await next(one->body, out);

                if (!inner) break;

                co_await inner->body.load(most_said);

                if (inner->id == chap_string) title = text_of(inner->body);
                else if (inner->id == chap_language) older = text_of(inner->body);
                else if (inner->id == chap_language_bcp47) newer = text_of(inner->body);
            }

            if (!titled) {
                made.title = std::move(title);
                made.language = newer.empty() ? older : newer;
                titled = true;
            }

            continue;
        }

        co_await one->body.load(8);

        const std::optional<std::uint64_t> value = unsigned_of(one->body);

        if (!value) continue;

        if (one->id == chapter_time_start) {
            made.start = std::chrono::milliseconds{static_cast<std::int64_t>(*value / millisecond)};
            started = true;
        } else if (one->id == chapter_time_end) {
            made.end = std::chrono::milliseconds{static_cast<std::int64_t>(*value / millisecond)};
        } else if (one->id == chapter_flag_hidden && *value != 0) {
            shown = false;
        } else if (one->id == chapter_flag_enabled && *value == 0) {
            shown = false;
        }
    }

    if (!started || !shown) co_return std::nullopt;

    co_return made;
}

// The Chapters element: the chapters of its default edition (of its first shown one without a
// default, of its first without a shown one), at most `most_chapters` atoms read in all.
[[nodiscard]] Task<void> read_chapters(Walk& body, Gathered& out) {
    std::vector<Edition> editions;
    std::size_t atoms = 0;

    while (atoms < most_chapters) {
        std::optional<Element> entry = co_await next(body, out, false);

        if (!entry) break;

        if (entry->id != edition_entry) continue;

        Edition edition;

        while (atoms < most_chapters) {
            std::optional<Element> one = co_await next(entry->body, out, false);

            if (!one) break;

            if (one->id == chapter_atom) {
                ++atoms;

                if (std::optional<Chapter> chapter = co_await atom_read(one->body, out)) edition.chapters.push_back(std::move(*chapter));

                continue;
            }

            co_await one->body.load(8);

            const std::uint64_t value = unsigned_of(one->body).value_or(0);

            if (one->id == edition_flag_hidden) edition.hidden = value != 0;
            else if (one->id == edition_flag_default) edition.by_default = value != 0;
        }

        editions.push_back(std::move(edition));
    }

    if (editions.empty()) co_return;

    auto chosen = std::find_if(editions.begin(), editions.end(), [](const Edition& one) { return one.by_default && !one.hidden; });

    if (chosen == editions.end()) chosen = std::find_if(editions.begin(), editions.end(), [](const Edition& one) { return !one.hidden; });

    if (chosen == editions.end()) chosen = editions.begin();

    for (Chapter& one : chosen->chapters) out.add_chapter(std::move(one));
}

// The AttachedFiles element: each file's name, type, size and description, its data not read; at
// most `most_attachments` of them. An image named as Matroska names its cover art (cover,
// cover_land, small_cover, small_cover_land) is a picture too, cover itself the front cover; its
// bytes are read only when it is the picture asked for.
[[nodiscard]] Task<void> read_attachments(Walk& body, Gathered& out) {
    std::size_t listed = 0;

    while (listed < most_attachments && !out.done()) {
        std::optional<Element> file = co_await next(body, out, false);

        if (!file) break;

        if (file->id != attached_file) continue;

        Attachment made;
        std::optional<Walk> data;

        while (true) {
            std::optional<Element> one = co_await next(file->body, out, false);

            if (!one) break;

            if (one->id == file_data) {
                made.size = one->body.left();
                data = one->body;

                continue;
            }

            co_await one->body.load(most_said);

            if (one->id == file_name) made.name = text_of(one->body);
            else if (one->id == file_media_type) made.type = text_of(one->body);
            else if (one->id == file_description) made.description = text_of(one->body);
        }

        ++listed;

        const std::string stem = made.name.substr(0, made.name.find('.'));
        const bool cover = stem == "cover" || stem == "cover_land" || stem == "small_cover" || stem == "small_cover_land";

        if (cover && made.type.starts_with("image/") && data) {
            const std::uint64_t size = made.size;

            if (out.pictured({stem == "cover" ? Role::front : Role::other, made.type, made.description, static_cast<std::size_t>(size)})) {
                Bytes bytes = co_await data->take(static_cast<std::size_t>(size));

                out.hand_over(std::move(bytes));
            }
        }

        out.add_attachment(std::move(made));
    }
}

// The first frame of a laced block's `data` (after the block's head), `whole` bytes long in the
// file: without lacing all of it; with Xiph lacing (1) the first of the sizes after the count; with
// EBML lacing (3) the first size, a number like an element's size, the differences after it
// passed; with fixed lacing (2) an equal share of the block.
[[nodiscard]] std::span<const std::byte> unlaced(std::span<const std::byte> data, unsigned lacing, std::uint64_t whole) {
    if (lacing == 0) return data;

    if (data.empty()) return {};

    const std::size_t count = std::to_integer<std::size_t>(data[0]);
    std::size_t at = 1;
    std::uint64_t first = 0;

    if (lacing == 2) {
        first = (whole - 1) / (count + 1);
    } else if (lacing == 1) {
        for (std::size_t one = 0; one < count && at < data.size(); ++one) {
            std::uint64_t size = 0;

            while (at < data.size()) {
                const auto part = std::to_integer<std::uint64_t>(data[at++]);

                size += part;

                if (part != 255) break;
            }

            if (one == 0) first = size;
        }
    } else {
        for (std::size_t one = 0; one < count && at < data.size(); ++one) {
            const unsigned lead = std::to_integer<unsigned>(data[at]);

            if (lead == 0) return {};

            const int length = std::countl_zero(static_cast<std::uint8_t>(lead)) + 1;

            if (one == 0 && at + static_cast<std::size_t>(length) <= data.size()) {
                first = lead & ((0x80u >> (length - 1)) - 1u);

                for (int byte = 1; byte < length; ++byte) first = first << 8 | std::to_integer<std::uint64_t>(data[at + static_cast<std::size_t>(byte)]);
            }

            at += static_cast<std::size_t>(length);
        }
    }

    if (at >= data.size()) return {};

    return data.subspan(at, static_cast<std::size_t>(std::min<std::uint64_t>(first, data.size() - at)));
}

// A block (SimpleBlock, or Block in a BlockGroup) in `body`: the number of its track, its timestamp
// relative to its Cluster (`clocked`) and its flags. The first block of a track gives the track's
// first timestamp, and its first frame (with the stripped header put back, at most `most_frame`
// bytes of it): a sound's to `read_sound`, a picture's to `read_encoded`, its NAL units after
// lengths of the size its CodecPrivate gives. The bodies of other blocks are not read.
[[nodiscard]] Task<void> read_block(Walk& body, std::int64_t clocked, Seen& seen, Gathered& out) {
    co_await body.load(8 + 2 + 1);

    const std::optional<Size> number = sized(body);
    const std::uint16_t offset = body.be16();
    const std::uint8_t flags = body.u8();

    if (!number || body.spoiled()) co_return;

    const auto found = std::find_if(seen.tracked.begin(), seen.tracked.end(), [&number](const Tracked& one) { return one.number == number->value; });

    if (found == seen.tracked.end() || found->first) co_return;

    found->first = clocked + std::bit_cast<std::int16_t>(offset);

    Stream& stream = out.into.streams[found->index];

    if (stream.kind == Stream::Kind::subtitle) co_return;

    const std::uint64_t whole = body.left();
    const Bytes data = co_await body.take(static_cast<std::size_t>(std::min<std::uint64_t>(whole, most_frame)));
    const std::span<const std::byte> frame = unlaced(data, flags >> 1 & 3u, whole);
    Bytes restored = found->stripped;

    restored.insert(restored.end(), frame.begin(), frame.end());

    if (stream.kind == Stream::Kind::audio) read_sound(restored, stream);
    else read_encoded(restored, found->length_size, stream);
}

// Whether every picture and sound track has its first block.
[[nodiscard]] bool all_found(const Seen& seen, const Gathered& out) {
    return std::all_of(seen.tracked.begin(), seen.tracked.end(), [&out](const Tracked& one) {
        return one.first || out.into.streams[one.index].kind == Stream::Kind::subtitle;
    });
}

// The first blocks of the tracks, from the Cluster `first` on through the Clusters after it in
// `segment`, their headers only, until every picture and sound has its first block or
// `most_walked` bytes of Clusters or `most_blocks` blocks have gone by. Then each sound's delay:
// its first timestamp less the first picture's.
[[nodiscard]] Task<void> read_frames(Walk& segment, Walk first, Seen& seen, Gathered& out) {
    std::optional<Walk> current = first;
    std::uint64_t walked = 0;
    std::size_t blocks = 0;

    while (current && walked < most_walked && blocks < most_blocks && !all_found(seen, out)) {
        std::int64_t clocked = 0;

        walked += current->left();

        while (blocks < most_blocks && !all_found(seen, out)) {
            std::optional<Element> one = co_await next(*current, out, false);

            if (!one) break;

            if (one->id == cluster_timestamp) {
                co_await one->body.load(8);
                clocked = static_cast<std::int64_t>(unsigned_of(one->body).value_or(0) & 0x7FFF'FFFF'FFFF'FFFFu);
            } else if (one->id == simple_block) {
                ++blocks;
                co_await read_block(one->body, clocked, seen, out);
            } else if (one->id == block_group) {
                while (true) {
                    std::optional<Element> inner = co_await next(one->body, out, false);

                    if (!inner) break;

                    if (inner->id != block) continue;

                    ++blocks;
                    co_await read_block(inner->body, clocked, seen, out);
                }
            }
        }

        current.reset();

        for (std::size_t passed = 0; passed < most_passed; ++passed) {
            std::optional<Element> one = co_await next(segment, out, false);

            if (!one) break;

            if (one->id == cluster) {
                current = one->body;

                break;
            }
        }
    }

    const auto picture = std::find_if(seen.tracked.begin(), seen.tracked.end(), [&out](const Tracked& one) {
        return one.first && out.into.streams[one.index].kind == Stream::Kind::video;
    });

    if (picture == seen.tracked.end()) co_return;

    for (const Tracked& one : seen.tracked) {
        Stream& stream = out.into.streams[one.index];

        if (stream.kind != Stream::Kind::audio || !one.first) continue;

        const double apart = static_cast<double>(*one.first - *picture->first) * static_cast<double>(seen.scale) / 1e6;

        if (std::isfinite(apart) && std::abs(apart) < longest) stream.delay = std::chrono::milliseconds{std::llround(apart)};
    }
}

}

// The Chapters or the AttachedFiles met among the top elements of the Segment, read once; other
// elements are passed.
[[nodiscard]] Task<void> read_aside(Element& one, Seen& seen, Gathered& out) {
    if (one.id == chapters && !seen.chaptered) {
        seen.chaptered = true;
        co_await read_chapters(one.body, out);
    } else if (one.id == attached_files && !seen.attached) {
        seen.attached = true;
        co_await read_attachments(one.body, out);
    }
}

// Parses a Matroska or WebM file of `size` bytes: the document type and its version from the EBML
// header, then the SeekHead, the Info and the Tracks of the first Segment, up to its first Cluster
// or where the SeekHead says they lie (as mkvpropedit leaves them, at the end, when they grow), a
// further SeekHead the first one names, the Chapters and the AttachedFiles before the Cluster or
// where the SeekHeads say they lie, the first blocks of the tracks from the first Cluster
// (`read_frames`), and the statistics of the Tags where the SeekHead says they lie. Sets the type
// (video with a video track or without tracks, audio with sound tracks only), the duration and the
// container. A file without a Segment, or whose header is not EBML, is marked damaged.
Task<void> read_matroska(Reader& from, std::uint64_t size, Gathered& out) {
    Walk file{from, size, 0, size};

    const std::optional<Element> head = co_await next(file, out);

    if (!head || head->id != ebml_head) {
        out.damage();

        co_return;
    }

    std::string document = "matroska";
    std::string version;
    Walk header = head->body;

    while (true) {
        std::optional<Element> one = co_await next(header, out);

        if (!one) break;

        if (one->id == doc_type_version) {
            co_await one->body.load(8);

            if (const std::optional<std::uint64_t> value = unsigned_of(one->body)) version = std::to_string(*value);
        }

        if (one->id != doc_type) continue;

        co_await one->body.load(16);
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
        std::optional<Walk> clustered;

        while (true) {
            std::optional<Element> child = co_await next(top->body, out);

            if (!child) break;

            if (child->id == cluster) {
                clustered = child->body;

                break;
            }

            if (child->id == seek_head) co_await seek_head_read(child->body, seen, out);
            else if (child->id == info) co_await read_info(child->body, seen, out);
            else if (child->id == tracks) co_await read_tracks(child->body, seen, out);
            else co_await read_aside(*child, seen, out);

            if (seen.info && seen.tracks) break;
        }

        for (std::size_t passed = 0; !clustered && passed < most_passed && seen.tracks; ++passed) {
            std::optional<Element> child = co_await next(top->body, out, false);

            if (!child) break;

            if (child->id == cluster) clustered = child->body;
            else co_await read_aside(*child, seen, out);
        }

        if (seen.head_at)
            if (std::optional<Element> found = co_await located(whole, start, *seen.head_at, seek_head, out)) co_await seek_head_read(found->body, seen, out);

        if (!seen.info && seen.info_at)
            if (std::optional<Element> found = co_await located(whole, start, *seen.info_at, info, out)) co_await read_info(found->body, seen, out);

        if (!seen.tracks && seen.tracks_at)
            if (std::optional<Element> found = co_await located(whole, start, *seen.tracks_at, tracks, out)) co_await read_tracks(found->body, seen, out);

        if (!seen.attached && seen.attachments_at)
            if (std::optional<Element> found = co_await located(whole, start, *seen.attachments_at, attached_files, out)) co_await read_aside(*found, seen, out);

        if (out.done()) co_return;

        if (!seen.chaptered && seen.chapters_at)
            if (std::optional<Element> found = co_await located(whole, start, *seen.chapters_at, chapters, out)) co_await read_aside(*found, seen, out);

        if (clustered) co_await read_frames(top->body, *clustered, seen, out);

        if (seen.tags_at && !seen.uids.empty())
            if (std::optional<Element> found = co_await located(whole, start, *seen.tags_at, tags, out)) co_await read_tags(*found, seen, out);

        break;
    }

    const bool sound = seen.audio && !seen.video;

    out.into.type = web ? (sound ? "audio/webm" : "video/webm") : (sound ? "audio/x-matroska" : "video/x-matroska");

    if (!found) {
        out.damage();

        co_return;
    }

    out.into.container = seen.container;

    if (!seen.duration) co_return;

    const double lasting = *seen.duration * static_cast<double>(seen.scale) / 1e6;

    if (std::isfinite(lasting) && lasting > 0 && lasting < longest)
        out.into.properties.duration = std::chrono::milliseconds{static_cast<std::int64_t>(std::llround(lasting))};
}

}
