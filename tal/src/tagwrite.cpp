#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include "tal/bytes.hpp"
#include "tal/crypto.hpp"
#include "tal/meta.hpp"
#include "tal/text.hpp"
#include "tal/trouble.hpp"

#include "tagging.hpp"

// The tags of sound written: ID3v2 (2.3 and 2.4) and ID3v1 for MP3, Vorbis comments and pictures
// for FLAC, the comment packet of Ogg Vorbis and Ogg Opus with the pages counted anew, and the
// items of iTunes (ilst) for MP4 with the offsets of its chunks moved. Every format keeps what it
// does not change as it was: the frames, blocks, comments and items of other names, the order of
// the rest. The plan is pieces of the file kept and pieces made anew, which `written` lays out.
// Fields beyond the vocabulary of twa are written by the keys the reader gives them (`changes`):
// any Vorbis comment, the text frames and TXXX of ID3v2, the © items and freeform items of MP4.
namespace tal::meta::tagging {

namespace {

// How much room a new ID3v2 tag and a FLAC file leave for tags written later without moving the
// sound.
constexpr std::size_t id3_padding = 2048;
constexpr std::size_t flac_padding = 4096;

// The largest FLAC block (24 bits of length).
constexpr std::size_t flac_most = (std::size_t{1} << 24) - 1;

// One field of sound as the edit gives it: a name of the vocabulary of twa and the value, empty to
// take it away.
struct Said {
    std::string_view name;
    std::string value;
};

// A byte of `text` at `at` as a number.
[[nodiscard]] std::uint8_t byte_at(std::span<const std::byte> text, std::size_t at) { return std::to_integer<std::uint8_t>(text[at]); }

// Appends `text` to `out`.
void append(Bytes& out, std::string_view text) {
    for (const char one : text) out.push_back(static_cast<std::byte>(one));
}

// Appends the bytes `more` to `out`.
void append(Bytes& out, std::span<const std::byte> more) { out.insert(out.end(), more.begin(), more.end()); }

// Appends `value` as `count` bytes, the highest first.
void put_big(Bytes& out, std::uint64_t value, int count) {
    for (int at = count - 1; at >= 0; --at) out.push_back(static_cast<std::byte>((value >> (8 * at)) & 0xFF));
}

// Appends `value` as `count` bytes, the lowest first.
void put_little(Bytes& out, std::uint64_t value, int count) {
    for (int at = 0; at < count; ++at) out.push_back(static_cast<std::byte>((value >> (8 * at)) & 0xFF));
}

// The number of `count` bytes of `text` from `at`, the highest first.
[[nodiscard]] std::uint64_t big_at(std::span<const std::byte> text, std::size_t at, int count) {
    std::uint64_t made = 0;

    for (int one = 0; one < count; ++one) made = (made << 8) | byte_at(text, at + static_cast<std::size_t>(one));

    return made;
}

// The number of `count` bytes of `text` from `at`, the lowest first.
[[nodiscard]] std::uint64_t little_at(std::span<const std::byte> text, std::size_t at, int count) {
    std::uint64_t made = 0;

    for (int one = count - 1; one >= 0; --one) made = (made << 8) | byte_at(text, at + static_cast<std::size_t>(one));

    return made;
}

// Whether `text` begins with `magic` at `at`.
[[nodiscard]] bool begins(std::span<const std::byte> text, std::size_t at, std::string_view magic) {
    if (text.size() < at + magic.size()) return false;

    for (std::size_t one = 0; one < magic.size(); ++one)
        if (byte_at(text, at + one) != static_cast<std::uint8_t>(magic[one])) return false;

    return true;
}

// The characters of the UTF-8 `utf8`, U+FFFD for what is not well-formed.
[[nodiscard]] std::vector<char32_t> points_of(std::string_view utf8) {
    std::vector<char32_t> made;
    std::size_t at = 0;

    while (at < utf8.size()) made.push_back(text::decoded(utf8, at).value_or(U'\uFFFD'));

    return made;
}

// `text` as a string of its bytes.
[[nodiscard]] std::string chars_of(std::span<const std::byte> text) { return std::string{reinterpret_cast<const char*>(text.data()), text.size()}; }

// The number `value` as a decimal text; empty for nothing.
[[nodiscard]] std::string number_said(const std::optional<std::uint32_t>& value) { return value && *value > 0 ? std::to_string(*value) : std::string{}; }

// The fields of sound `edit` changes, in the vocabulary of twa: title, artist, album artist, album,
// date, genre, the four numbers of MusicBrainz, composer, label, catalogue number, ISRC and the
// four of ReplayGain. The numbers of the track and the disc and the cover go their own ways
// (`counted`, the pictures).
[[nodiscard]] std::vector<Said> said_of(const Edit& edit) {
    std::vector<Said> made;
    const auto add = [&made](std::string_view name, const std::optional<std::string>& value) {
        if (value) made.push_back(Said{name, *value});
    };

    add("title", edit.title);
    add("artist", edit.artist);
    add("album_artist", edit.album_artist);
    add("album", edit.album);
    add("date", edit.date);
    add("genre", edit.genre);
    add("recording_id", edit.recording_id);
    add("release_id", edit.release_id);
    add("release_group_id", edit.release_group_id);
    add("album_artist_id", edit.album_artist_id);
    add("composer", edit.composer);
    add("label", edit.label);
    add("catalog", edit.catalog);
    add("isrc", edit.isrc);
    add("track_gain", edit.track_gain);
    add("track_peak", edit.track_peak);
    add("album_gain", edit.album_gain);
    add("album_peak", edit.album_peak);

    return made;
}

// Whether `scheme` is one of the tags of sound that fields are written into by their keys.
[[nodiscard]] bool sound_scheme(Scheme scheme) { return scheme == Scheme::vorbis || scheme == Scheme::id3v2 || scheme == Scheme::itunes; }

// Whether `edit` or `changes` change any field of sound.
[[nodiscard]] bool sounding(const Edit& edit, const std::vector<Change>& changes) {
    return !said_of(edit).empty() || edit.track || edit.tracks || edit.disc || edit.discs || edit.cover ||
           std::any_of(changes.begin(), changes.end(), [](const Change& one) { return sound_scheme(one.scheme); });
}

// The value `one` as text: a number in decimal.
[[nodiscard]] std::string value_said(const Value& one) { return std::holds_alternative<std::string>(one) ? std::get<std::string>(one) : std::to_string(std::get<std::int64_t>(one)); }

// The changes of `changes`, all in `scheme`; a change of another scheme is refused, since that tag
// is not in this file.
[[nodiscard]] std::vector<Change> changes_in(const std::vector<Change>& changes, Scheme scheme) {
    std::vector<Change> made;

    for (const Change& one : changes) {
        if (one.scheme != scheme) throw Trouble{Kind::unsupported, "This file has no tag of the scheme of the field \"" + one.key + "\"."};

        made.push_back(one);
    }

    return made;
}

// "n/t" for a number `number` of `total`, each kept from `before` ("3/12") where the edit leaves
// it; empty when neither is left.
[[nodiscard]] std::string counted(const std::optional<std::uint32_t>& number, const std::optional<std::uint32_t>& total, std::string_view before) {
    const std::size_t slash = before.find('/');
    std::string first = number ? number_said(number) : std::string{before.substr(0, slash)};
    std::string second = total ? number_said(total) : slash == std::string_view::npos ? std::string{} : std::string{before.substr(slash + 1)};

    if (first.empty()) return second.empty() ? std::string{} : "0/" + second;

    return second.empty() ? first : first + "/" + second;
}

// The width and height of a picture in PNG or JPEG; zeros for another or a damaged one.
[[nodiscard]] std::pair<std::uint32_t, std::uint32_t> picture_size(std::span<const std::byte> picture) {
    if (begins(picture, 0, "\x89PNG") && picture.size() >= 24)
        return {static_cast<std::uint32_t>(big_at(picture, 16, 4)), static_cast<std::uint32_t>(big_at(picture, 20, 4))};

    if (picture.size() < 4 || byte_at(picture, 0) != 0xFF || byte_at(picture, 1) != 0xD8) return {0, 0};

    std::size_t at = 2;

    while (at + 9 < picture.size()) {
        if (byte_at(picture, at) != 0xFF) return {0, 0};

        const std::uint8_t marker = byte_at(picture, at + 1);
        const auto length = static_cast<std::size_t>(big_at(picture, at + 2, 2));
        const bool frame = marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC;

        if (frame) return {static_cast<std::uint32_t>(big_at(picture, at + 7, 2)), static_cast<std::uint32_t>(big_at(picture, at + 5, 2))};

        at += 2 + length;
    }

    return {0, 0};
}

// The type of the picture `cover`: as it is given, else by its first bytes.
[[nodiscard]] std::string picture_type(const Cover& cover) {
    if (!cover.type.empty()) return cover.type;

    return begins(cover.bytes, 0, "\x89PNG") ? "image/png" : "image/jpeg";
}

// The block PICTURE of FLAC (also the content of METADATA_BLOCK_PICTURE): the front cover with its
// type, its size and its bytes.
[[nodiscard]] Bytes picture_block(const Cover& cover) {
    Bytes made;
    const std::string type = picture_type(cover);
    const auto [wide, high] = picture_size(cover.bytes);

    put_big(made, 3, 4);
    put_big(made, type.size(), 4);
    append(made, type);
    put_big(made, 0, 4);
    put_big(made, wide, 4);
    put_big(made, high, 4);
    put_big(made, 24, 4);
    put_big(made, 0, 4);
    put_big(made, cover.bytes.size(), 4);
    append(made, cover.bytes);

    return made;
}

// --- Vorbis comments -----------------------------------------------------------------------------

// The name of a Vorbis comment for a field of twa.
[[nodiscard]] std::vector<std::string_view> vorbis_names(std::string_view field) {
    if (field == "title") return {"TITLE"};
    if (field == "artist") return {"ARTIST"};
    if (field == "album_artist") return {"ALBUMARTIST", "ALBUM ARTIST"};
    if (field == "album") return {"ALBUM"};
    if (field == "date") return {"DATE", "YEAR"};
    if (field == "genre") return {"GENRE"};
    if (field == "recording_id") return {"MUSICBRAINZ_TRACKID"};
    if (field == "release_id") return {"MUSICBRAINZ_ALBUMID"};
    if (field == "release_group_id") return {"MUSICBRAINZ_RELEASEGROUPID"};
    if (field == "album_artist_id") return {"MUSICBRAINZ_ALBUMARTISTID"};
    if (field == "composer") return {"COMPOSER"};
    if (field == "label") return {"LABEL"};
    if (field == "catalog") return {"CATALOGNUMBER"};
    if (field == "isrc") return {"ISRC"};
    if (field == "track_gain") return {"REPLAYGAIN_TRACK_GAIN"};
    if (field == "track_peak") return {"REPLAYGAIN_TRACK_PEAK"};
    if (field == "album_gain") return {"REPLAYGAIN_ALBUM_GAIN"};
    if (field == "album_peak") return {"REPLAYGAIN_ALBUM_PEAK"};

    return {};
}

// A list of Vorbis comments: the vendor and "NAME=value" entries, in order.
struct Comments {
    std::string vendor;
    std::vector<std::string> entries;
};

// The comments in `text` (after any magic): the vendor, the entries and where they end; none when
// they run past the end.
[[nodiscard]] std::optional<std::pair<Comments, std::size_t>> comments_read(std::span<const std::byte> text) {
    Comments made;

    if (text.size() < 8) return std::nullopt;

    const auto vendor = static_cast<std::size_t>(little_at(text, 0, 4));

    if (4 + vendor + 4 > text.size()) return std::nullopt;

    made.vendor = chars_of(text.subspan(4, vendor));

    std::size_t at = 4 + vendor;
    const auto count = static_cast<std::size_t>(little_at(text, at, 4));

    at += 4;

    for (std::size_t one = 0; one < count; ++one) {
        if (at + 4 > text.size()) return std::nullopt;

        const auto length = static_cast<std::size_t>(little_at(text, at, 4));

        if (at + 4 + length > text.size()) return std::nullopt;

        made.entries.push_back(chars_of(text.subspan(at + 4, length)));
        at += 4 + length;
    }

    return std::pair{std::move(made), at};
}

// The name of the entry `entry` ("TITLE=Heat": "TITLE"), in capitals.
[[nodiscard]] std::string entry_name(std::string_view entry) {
    std::string made{entry.substr(0, entry.find('='))};

    std::transform(made.begin(), made.end(), made.begin(), [](char one) { return one >= 'a' && one <= 'z' ? static_cast<char>(one - 'a' + 'A') : one; });

    return made;
}

// The value of the first entry named `name` in `comments`; empty without one.
[[nodiscard]] std::string entry_value(const Comments& comments, std::string_view name) {
    for (const std::string& one : comments.entries)
        if (entry_name(one) == name) return one.substr(one.find('=') + 1);

    return {};
}

// `comments` changed by `edit`: the entries of every field it changes taken away and the new
// value (if any) added under the first name; the numbers of the track and the disc and their
// totals; the front cover as METADATA_BLOCK_PICTURE when `pictures_inside` (Ogg; FLAC keeps it in
// blocks of its own). Then the fields of `changes` by their keys: the entries of the key taken
// away, an entry for each value added.
void edit_comments(Comments& comments, const Edit& edit, const std::vector<Change>& changes, bool pictures_inside) {
    const auto set = [&comments](std::vector<std::string_view> names, const std::string& value) {
        std::erase_if(comments.entries, [&names](const std::string& one) { return std::find(names.begin(), names.end(), entry_name(one)) != names.end(); });

        if (!value.empty()) comments.entries.push_back(std::string{names.front()} + "=" + value);
    };

    for (const Said& one : said_of(edit)) set(vorbis_names(one.name), one.value);

    for (const Change& one : changes_in(changes, Scheme::vorbis)) {
        const std::string name = entry_name(one.key);

        if (name.empty() || one.key.find('=') != std::string::npos) throw Trouble{Kind::malformed, "\"" + one.key + "\" is not the name of a Vorbis comment."};

        std::erase_if(comments.entries, [&name](const std::string& entry) { return entry_name(entry) == name; });

        for (const Value& value : one.values) comments.entries.push_back(name + "=" + value_said(value));
    }

    if (edit.track) set({"TRACKNUMBER"}, number_said(edit.track));
    if (edit.tracks) set({"TRACKTOTAL", "TOTALTRACKS"}, number_said(edit.tracks));
    if (edit.disc) set({"DISCNUMBER"}, number_said(edit.disc));
    if (edit.discs) set({"DISCTOTAL", "TOTALDISCS"}, number_said(edit.discs));

    if (pictures_inside && edit.cover) {
        std::vector<std::string> kept;

        for (std::string& one : comments.entries) {
            if (entry_name(one) == "METADATA_BLOCK_PICTURE") {
                const std::optional<Bytes> block = crypto::unbase64(std::string_view{one}.substr(one.find('=') + 1));

                if (block && block->size() >= 4 && big_at(*block, 0, 4) == 3) continue;
            }

            kept.push_back(std::move(one));
        }

        comments.entries = std::move(kept);

        if (*edit.cover) comments.entries.push_back("METADATA_BLOCK_PICTURE=" + crypto::base64(picture_block(**edit.cover)));
    }
}

// `comments` as bytes: the vendor, the count and each entry, each with its length.
[[nodiscard]] Bytes comments_written(const Comments& comments) {
    Bytes made;

    put_little(made, comments.vendor.size(), 4);
    append(made, comments.vendor);
    put_little(made, comments.entries.size(), 4);

    for (const std::string& one : comments.entries) {
        put_little(made, one.size(), 4);
        append(made, one);
    }

    return made;
}

// --- ID3 -----------------------------------------------------------------------------------------

// Four bytes of a synchsafe number.
void put_synchsafe(Bytes& out, std::uint64_t value) {
    for (int at = 3; at >= 0; --at) out.push_back(static_cast<std::byte>((value >> (7 * at)) & 0x7F));
}

// A synchsafe number of four bytes of `text` at `at`.
[[nodiscard]] std::uint64_t synchsafe_at(std::span<const std::byte> text, std::size_t at) {
    std::uint64_t made = 0;

    for (std::size_t one = 0; one < 4; ++one) made = (made << 7) | (byte_at(text, at + one) & 0x7F);

    return made;
}

// Every FF 00 of `text` back to FF (the unsynchronization of a whole tag of 2.3 undone).
[[nodiscard]] Bytes resynchronized(std::span<const std::byte> text) {
    Bytes made;

    made.reserve(text.size());

    for (std::size_t at = 0; at < text.size(); ++at) {
        made.push_back(text[at]);

        if (byte_at(text, at) == 0xFF && at + 1 < text.size() && byte_at(text, at + 1) == 0) ++at;
    }

    return made;
}

// A frame of an ID3v2 tag kept as it was read: its identifier and its whole bytes (header too).
struct Frame {
    std::string id;
    Bytes bytes;
    Bytes content;
};

// A string in the encoding `encoding` of ID3 (0 Latin-1, 1 UTF-16 with its mark, 2 UTF-16BE, 3
// UTF-8) at the start of `text`, as UTF-8, and how many bytes it took with its end.
[[nodiscard]] std::pair<std::string, std::size_t> id3_string(std::span<const std::byte> text, std::uint8_t encoding) {
    std::string made;

    if (encoding == 0 || encoding == 3) {
        std::size_t end = 0;

        while (end < text.size() && byte_at(text, end) != 0) ++end;

        for (std::size_t at = 0; at < end; ++at) {
            const std::uint8_t one = byte_at(text, at);

            if (encoding == 3 || one < 0x80) made.push_back(static_cast<char>(one));
            else {
                made.push_back(static_cast<char>(0xC0 | (one >> 6)));
                made.push_back(static_cast<char>(0x80 | (one & 0x3F)));
            }
        }

        return {made, std::min(end + 1, text.size())};
    }

    bool little_end = encoding == 1;
    std::size_t at = 0;

    if (encoding == 1 && text.size() >= 2) {
        little_end = !(byte_at(text, 0) == 0xFE && byte_at(text, 1) == 0xFF);

        if ((byte_at(text, 0) == 0xFF && byte_at(text, 1) == 0xFE) || (byte_at(text, 0) == 0xFE && byte_at(text, 1) == 0xFF)) at = 2;
    }

    while (at + 1 < text.size()) {
        const auto unit = static_cast<char32_t>(little_end ? little_at(text, at, 2) : big_at(text, at, 2));

        at += 2;

        if (unit == 0) return {made, at};

        char32_t point = unit;

        if (unit >= 0xD800 && unit < 0xDC00 && at + 1 < text.size()) {
            const auto low = static_cast<char32_t>(little_end ? little_at(text, at, 2) : big_at(text, at, 2));

            at += 2;
            point = 0x10000 + ((unit - 0xD800) << 10) + (low - 0xDC00);
        }

        text::append_utf8(made, point);
    }

    return {made, text.size()};
}

// The description of a TXXX frame, or the owner of a UFID, read from its content; empty for other
// frames.
std::string frame_key(const Frame& frame) {
    if (frame.content.empty()) return {};

    if (frame.id == "TXXX") return id3_string(std::span<const std::byte>{frame.content}.subspan(1), byte_at(frame.content, 0)).first;

    if (frame.id == "UFID") return id3_string(frame.content, 0).first;

    return {};
}

// The picture type of an APIC frame read from its content; none for a frame cut short.
[[nodiscard]] std::optional<std::uint8_t> picture_role(const Frame& frame) {
    if (frame.content.size() < 2) return std::nullopt;

    const std::uint8_t encoding = byte_at(frame.content, 0);
    const std::size_t type = id3_string(std::span<const std::byte>{frame.content}.subspan(1), 0).second;

    if (1 + type >= frame.content.size()) return std::nullopt;

    (void)encoding;

    return byte_at(frame.content, 1 + type);
}

// The text of a text frame (its first value) read from its content.
std::string frame_text(const Frame& frame) {
    if (frame.content.empty()) return {};

    return id3_string(std::span<const std::byte>{frame.content}.subspan(1), byte_at(frame.content, 0)).first;
}

// The frames of a tag of the version `version` in `body`; frames of 2.4 whose size is no synchsafe
// number (old iTunes) are read by their plain size where that lands on the next frame.
[[nodiscard]] std::vector<Frame> frames_of(std::span<const std::byte> body, std::uint8_t version) {
    std::vector<Frame> made;
    std::size_t at = 0;
    const auto framed = [&body](std::size_t where) {
        if (where == body.size()) return true;

        if (where + 10 > body.size()) return byte_at(body, where) == 0;

        for (std::size_t one = 0; one < 4; ++one) {
            const std::uint8_t letter = byte_at(body, where + one);

            if (!((letter >= 'A' && letter <= 'Z') || (letter >= '0' && letter <= '9'))) return byte_at(body, where) == 0;
        }

        return true;
    };

    while (at + 10 <= body.size() && byte_at(body, at) != 0) {
        std::uint64_t size = version == 4 ? synchsafe_at(body, at + 4) : big_at(body, at + 4, 4);

        if (version == 4 && !framed(at + 10 + static_cast<std::size_t>(std::min<std::uint64_t>(size, body.size())))) {
            const std::uint64_t plain = big_at(body, at + 4, 4);

            if (at + 10 + plain <= body.size() && framed(at + 10 + static_cast<std::size_t>(plain))) size = plain;
        }

        if (at + 10 + size > body.size()) break;

        Frame one;

        one.id = chars_of(body.subspan(at, 4));
        one.bytes.assign(body.begin() + static_cast<std::ptrdiff_t>(at), body.begin() + static_cast<std::ptrdiff_t>(at + 10 + size));

        const std::uint8_t format = byte_at(body, at + 9);
        const bool plain_content = version == 3 ? (format & 0xC0) == 0 : (format & 0x0F) == 0;

        if (plain_content) one.content.assign(one.bytes.begin() + 10, one.bytes.end());

        made.push_back(std::move(one));
        at += 10 + static_cast<std::size_t>(size);
    }

    return made;
}

// The text `value` in the encoding of the version `version`: UTF-8 for 2.4, UTF-16 with its mark
// for 2.3.
void put_id3_text(Bytes& out, std::string_view value, std::uint8_t version, bool ended) {
    if (version == 4) {
        append(out, value);

        if (ended) out.push_back(std::byte{0});

        return;
    }

    out.push_back(std::byte{0xFF});
    out.push_back(std::byte{0xFE});

    for (const char32_t point : points_of(value)) {
        if (point >= 0x10000) {
            const char32_t rest = point - 0x10000;

            put_little(out, 0xD800 + (rest >> 10), 2);
            put_little(out, 0xDC00 + (rest & 0x3FF), 2);
        } else {
            put_little(out, point, 2);
        }
    }

    if (ended) put_little(out, 0, 2);
}

// A frame `id` of the version `version` with the content `content`.
Bytes frame_made(std::string_view id, const Bytes& content, std::uint8_t version) {
    Bytes made;

    append(made, id);

    if (version == 4) put_synchsafe(made, content.size());
    else put_big(made, content.size(), 4);

    put_big(made, 0, 2);
    append(made, content);

    return made;
}

// A text frame `id` holding `value`.
[[nodiscard]] Bytes text_frame(std::string_view id, std::string_view value, std::uint8_t version) {
    Bytes content{std::byte{static_cast<std::uint8_t>(version == 4 ? 3 : 1)}};

    put_id3_text(content, value, version, false);

    return frame_made(id, content, version);
}

// A TXXX frame described `key` holding `value`.
[[nodiscard]] Bytes user_frame(std::string_view key, std::string_view value, std::uint8_t version) {
    Bytes content{std::byte{static_cast<std::uint8_t>(version == 4 ? 3 : 1)}};

    put_id3_text(content, key, version, true);
    put_id3_text(content, value, version, false);

    return frame_made("TXXX", content, version);
}

// The TXXX descriptions of the fields kept in user frames: the numbers of MusicBrainz as Picard
// writes them, the catalogue number and ReplayGain as foobar2000 and rsgain do.
[[nodiscard]] std::string_view user_key(std::string_view field) {
    if (field == "release_id") return "MusicBrainz Album Id";
    if (field == "release_group_id") return "MusicBrainz Release Group Id";
    if (field == "album_artist_id") return "MusicBrainz Album Artist Id";
    if (field == "catalog") return "CATALOGNUMBER";
    if (field == "track_gain") return "REPLAYGAIN_TRACK_GAIN";
    if (field == "track_peak") return "REPLAYGAIN_TRACK_PEAK";
    if (field == "album_gain") return "REPLAYGAIN_ALBUM_GAIN";
    if (field == "album_peak") return "REPLAYGAIN_ALBUM_PEAK";

    return {};
}

// The text frames of a field of twa: the one written first, the others it replaces.
[[nodiscard]] std::vector<std::string_view> id3_ids(std::string_view field, std::uint8_t version) {
    if (field == "title") return {"TIT2"};
    if (field == "artist") return {"TPE1"};
    if (field == "album_artist") return {"TPE2"};
    if (field == "album") return {"TALB"};
    if (field == "date") return version == 4 ? std::vector<std::string_view>{"TDRC", "TYER", "TDAT", "TIME", "TRDA"} : std::vector<std::string_view>{"TYER", "TDAT", "TIME", "TRDA", "TDRC"};
    if (field == "genre") return {"TCON"};
    if (field == "composer") return {"TCOM"};
    if (field == "label") return {"TPUB"};
    if (field == "isrc") return {"TSRC"};

    return {};
}

// Whether `id` is the identifier of a text frame of ID3v2 other than TXXX: T and three capitals or
// digits.
[[nodiscard]] bool text_frame_id(std::string_view id) {
    return id.size() == 4 && id[0] == 'T' && id != "TXXX" && std::all_of(id.begin() + 1, id.end(), [](char one) { return (one >= 'A' && one <= 'Z') || (one >= '0' && one <= '9'); });
}

// Latin-1 of `value` for ID3v1, `width` bytes padded with zeros; what Latin-1 lacks is "?".
void put_latin(Bytes& out, std::string_view value, std::size_t width) {
    std::size_t done = 0;

    for (const char32_t point : points_of(value)) {
        if (done == width) break;

        out.push_back(static_cast<std::byte>(point < 0x100 ? point : U'?'));
        ++done;
    }

    while (done++ < width) out.push_back(std::byte{0});
}

// The ID3v1 tag `old` (128 bytes) with the fields `edit` changes: title, artist, album, year and,
// in 1.1, the track.
[[nodiscard]] Bytes id3v1_edited(std::span<const std::byte> old, const Edit& edit) {
    Bytes made{old.begin(), old.end()};
    const auto field = [&made](std::size_t at, std::size_t width, const std::optional<std::string>& value) {
        if (!value) return;

        Bytes part;

        put_latin(part, *value, width);
        std::copy(part.begin(), part.end(), made.begin() + static_cast<std::ptrdiff_t>(at));
    };

    field(3, 30, edit.title);
    field(33, 30, edit.artist);
    field(63, 30, edit.album);

    if (edit.date) field(93, 4, edit.date->substr(0, std::min<std::size_t>(4, edit.date->size())));

    if (edit.track && byte_at(old, 125) == 0) made[126] = static_cast<std::byte>(std::min<std::uint32_t>(*edit.track, 255));

    return made;
}

// The ID3v2 tag at the start of a file: its version (4 for a file without one), its frames and
// where the sound starts after it (and its footer).
struct Id3Held {
    std::uint8_t version = 4;
    std::vector<Frame> frames;
    std::uint64_t sound = 0;
};

// The ID3v2 tag at the start of `from`, `size` long, its frames read past an extended header and
// resynchronized in 2.3. Throws Trouble unsupported for a version other than 2.3 and 2.4, Trouble
// malformed for a tag or its extended header running past their ends.
[[nodiscard]] Task<Id3Held> id3_held(Reader& from, std::uint64_t size) {
    const Bytes head = co_await from.read(0, 10);
    Id3Held made;

    if (begins(head, 0, "ID3") && head.size() == 10) {
        made.version = byte_at(head, 3);

        if (made.version < 3 || made.version > 4) throw Trouble{Kind::unsupported, "An ID3v2." + std::to_string(made.version) + " tag is not written."};

        const std::uint8_t flags = byte_at(head, 5);
        const std::uint64_t length = synchsafe_at(head, 6);

        if (10 + length > size || length > most_held) throw Trouble{Kind::malformed, "The ID3v2 tag runs past the end."};

        Bytes body = co_await from.read(10, static_cast<std::size_t>(length));

        if (made.version == 3 && (flags & 0x80) != 0) body = resynchronized(body);

        std::size_t start = 0;

        if ((flags & 0x40) != 0 && body.size() >= 4) start = made.version == 4 ? static_cast<std::size_t>(synchsafe_at(body, 0)) : 4 + static_cast<std::size_t>(big_at(body, 0, 4));

        if (start > body.size()) throw Trouble{Kind::malformed, "The extended header of the ID3v2 tag runs past it."};

        made.frames = frames_of(std::span<const std::byte>{body}.subspan(start), made.version);
        made.sound = 10 + length + (made.version == 4 && (flags & 0x10) != 0 ? 10 : 0);
    }

    co_return made;
}

// The plan of an MP3 (or anything behind an ID3v2 tag): the tag made anew in its own version (2.4
// for a file without one), the frames `edit` changes in place of theirs, the rest as they were,
// room left after them; the sound kept; an ID3v1 tag at the end changed too. A tag of 2.2 is not
// written.
[[nodiscard]] Task<std::vector<Piece>> mp3_plan(Reader& from, std::uint64_t size, const Edit& edit, const std::vector<Change>& changes) {
    Task<Id3Held> reading = id3_held(from, size);
    Id3Held held = co_await std::move(reading);
    const std::uint8_t version = held.version;
    std::vector<Frame>& frames = held.frames;
    const std::uint64_t sound = held.sound;

    std::vector<Bytes> written;
    const auto dropped = [&frames](const std::vector<std::string_view>& ids, const std::function<bool(const Frame&)>& also) {
        std::erase_if(frames, [&](const Frame& one) { return std::find(ids.begin(), ids.end(), one.id) != ids.end() && also(one); });
    };
    const auto any = [](const Frame&) { return true; };
    std::string before_track;
    std::string before_disc;

    for (const Frame& one : frames) {
        if (one.id == "TRCK") before_track = frame_text(one);
        if (one.id == "TPOS") before_disc = frame_text(one);
    }

    for (const Said& one : said_of(edit)) {
        if (const std::vector<std::string_view> ids = id3_ids(one.name, version); !ids.empty()) {
            dropped(ids, any);

            if (!one.value.empty()) written.push_back(text_frame(ids.front(), version == 3 && one.name == "date" ? one.value.substr(0, 4) : one.value, version));
        } else if (one.name == "recording_id") {
            dropped({"UFID"}, [](const Frame& frame) { return frame_key(frame) == "http://musicbrainz.org"; });

            if (!one.value.empty()) {
                Bytes content;

                append(content, "http://musicbrainz.org");
                content.push_back(std::byte{0});
                append(content, one.value);
                written.push_back(frame_made("UFID", content, version));
            }
        } else if (const std::string_view key = user_key(one.name); !key.empty()) {
            dropped({"TXXX"}, [key](const Frame& frame) { return text::lowered(frame_key(frame)) == text::lowered(key); });

            if (!one.value.empty()) written.push_back(user_frame(key, one.value, version));
        }
    }

    for (const Change& one : changes_in(changes, Scheme::id3v2)) {
        std::string joined;

        for (const Value& value : one.values) joined += (joined.empty() ? std::string{} : version == 4 ? std::string(1, '\0') : std::string{"/"}) + value_said(value);

        if (one.key.starts_with("TXXX:")) {
            const std::string key = one.key.substr(5);

            dropped({"TXXX"}, [&key](const Frame& frame) { return text::lowered(frame_key(frame)) == text::lowered(key); });

            if (!one.values.empty()) written.push_back(user_frame(key, joined, version));
        } else if (text_frame_id(one.key)) {
            dropped({one.key}, any);

            if (!one.values.empty()) written.push_back(text_frame(one.key, joined, version));
        } else {
            throw Trouble{Kind::unsupported, "The ID3v2 frame \"" + one.key + "\" is not written by its key."};
        }
    }

    if (edit.track || edit.tracks) {
        dropped({"TRCK"}, any);

        if (const std::string value = counted(edit.track, edit.tracks, before_track); !value.empty()) written.push_back(text_frame("TRCK", value, version));
    }

    if (edit.disc || edit.discs) {
        dropped({"TPOS"}, any);

        if (const std::string value = counted(edit.disc, edit.discs, before_disc); !value.empty()) written.push_back(text_frame("TPOS", value, version));
    }

    if (edit.cover) {
        dropped({"APIC"}, [](const Frame& frame) { return picture_role(frame) == std::optional<std::uint8_t>{3}; });

        if (*edit.cover) {
            Bytes content{std::byte{0}};

            append(content, picture_type(**edit.cover));
            content.push_back(std::byte{0});
            content.push_back(std::byte{3});
            content.push_back(std::byte{0});
            append(content, (*edit.cover)->bytes);
            written.push_back(frame_made("APIC", content, version));
        }
    }

    Bytes tag;

    append(tag, "ID3");
    tag.push_back(static_cast<std::byte>(version));
    tag.push_back(std::byte{0});
    tag.push_back(std::byte{0});

    Bytes body;

    for (const Frame& one : frames) append(body, one.bytes);

    for (const Bytes& one : written) append(body, one);

    body.resize(body.size() + id3_padding, std::byte{0});
    put_synchsafe(tag, body.size());
    append(tag, body);

    std::vector<Piece> made;

    made.push_back(Piece{0, 0, std::move(tag)});

    std::uint64_t end = size;
    std::optional<Bytes> v1;

    if (size >= sound + 128) {
        const Bytes last = co_await from.read(size - 128, 128);

        if (begins(last, 0, "TAG") && last.size() == 128) {
            v1 = id3v1_edited(last, edit);
            end = size - 128;
        }
    }

    if (end > sound) made.push_back(Piece{sound, end - sound, {}});

    if (v1) made.push_back(Piece{0, 0, std::move(*v1)});

    co_return made;
}

// --- FLAC ----------------------------------------------------------------------------------------

// The plan of a FLAC file (after an ID3v2 tag, which stays): its blocks with the comments changed
// by `edit` (made when there were none), the front covers replaced when the edit gives a cover,
// the padding there was made one block of `flac_padding`; the frames kept.
[[nodiscard]] Task<std::vector<Piece>> flac_plan(Reader& from, std::uint64_t size, std::uint64_t start, const Edit& edit, const std::vector<Change>& changes) {
    std::vector<std::pair<std::uint8_t, Bytes>> blocks;
    std::uint64_t at = start + 4;
    bool last = false;

    while (!last) {
        if (at + 4 > size) throw Trouble{Kind::malformed, "The blocks of the FLAC file run past its end."};

        const Bytes header = co_await from.read(at, 4);
        const std::uint8_t kind = byte_at(header, 0) & 0x7F;
        const auto length = static_cast<std::size_t>(big_at(header, 1, 3));

        last = (byte_at(header, 0) & 0x80) != 0;

        if (at + 4 + length > size) throw Trouble{Kind::malformed, "A block of the FLAC file runs past its end."};

        Bytes content;

        if (kind != 1) content = co_await from.read(at + 4, length);

        blocks.emplace_back(kind, std::move(content));
        at += 4 + length;
    }

    if (blocks.empty() || blocks.front().first != 0) throw Trouble{Kind::malformed, "The FLAC file does not begin with its STREAMINFO."};

    Comments comments{"tal", {}};
    std::size_t place = 1;

    for (std::size_t one = 0; one < blocks.size(); ++one)
        if (blocks[one].first == 4) {
            if (const auto read = comments_read(blocks[one].second)) comments = read->first;

            place = one;

            break;
        }

    edit_comments(comments, edit, changes, false);

    std::vector<std::pair<std::uint8_t, Bytes>> kept;

    for (std::size_t one = 0; one < blocks.size(); ++one) {
        auto& [kind, content] = blocks[one];

        if (one == place && kind == 4) continue;

        if (kind == 1) continue;

        if (kind == 6 && edit.cover && content.size() >= 4 && big_at(content, 0, 4) == 3) continue;

        kept.emplace_back(kind, std::move(content));
    }

    const std::size_t where = std::min(place, kept.size());
    Bytes written_comments = comments_written(comments);

    if (written_comments.size() > flac_most) throw Trouble{Kind::unsupported, "The comments do not fit in a FLAC block."};

    kept.insert(kept.begin() + static_cast<std::ptrdiff_t>(where), {4, std::move(written_comments)});

    if (edit.cover && *edit.cover) {
        Bytes picture = picture_block(**edit.cover);

        if (picture.size() > flac_most) throw Trouble{Kind::unsupported, "The cover does not fit in a FLAC block."};

        kept.insert(kept.begin() + static_cast<std::ptrdiff_t>(where + 1), {6, std::move(picture)});
    }

    kept.emplace_back(1, Bytes(flac_padding, std::byte{0}));

    Bytes out;

    append(out, "fLaC");

    for (std::size_t one = 0; one < kept.size(); ++one) {
        const bool final = one + 1 == kept.size();

        out.push_back(static_cast<std::byte>(kept[one].first | (final ? 0x80 : 0)));
        put_big(out, kept[one].second.size(), 3);
        append(out, kept[one].second);
    }

    std::vector<Piece> made;

    if (start > 0) made.push_back(Piece{0, start, {}});

    made.push_back(Piece{0, 0, std::move(out)});

    if (size > at) made.push_back(Piece{at, size - at, {}});

    co_return made;
}

// --- Ogg -----------------------------------------------------------------------------------------

// The CRC of Ogg (polynomial 04C11DB7, not reflected) of `bytes`, from `crc`.
[[nodiscard]] std::uint32_t ogg_crc(std::uint32_t crc, std::span<const std::byte> bytes) {
    static const std::array<std::uint32_t, 256> table = [] {
        std::array<std::uint32_t, 256> made{};

        for (std::uint32_t one = 0; one < 256; ++one) {
            std::uint32_t value = one << 24;

            for (int bit = 0; bit < 8; ++bit) value = (value & 0x80000000U) != 0 ? (value << 1) ^ 0x04C11DB7U : value << 1;

            made[one] = value;
        }

        return made;
    }();

    for (const std::byte one : bytes) crc = (crc << 8) ^ table[((crc >> 24) ^ std::to_integer<std::uint32_t>(one)) & 0xFF];

    return crc;
}

// A page of Ogg as read: where it lies, its header (27 bytes and the lacing) and where its data is.
struct Page {
    std::uint64_t at = 0;
    Bytes header;
    std::uint64_t data = 0;
    std::uint64_t much = 0;
};

// The page at `at`, its header and the place of its data; none past the end or for what is no page.
[[nodiscard]] Task<std::optional<Page>> page_at(Reader& from, std::uint64_t size, std::uint64_t at) {
    if (at + 27 > size) co_return std::nullopt;

    Bytes header = co_await from.read(at, 27);

    if (!begins(header, 0, "OggS") || byte_at(header, 4) != 0) co_return std::nullopt;

    const std::uint8_t count = byte_at(header, 26);
    const Bytes lacing = co_await from.read(at + 27, count);

    if (lacing.size() < count) co_return std::nullopt;

    std::uint64_t much = 0;

    for (const std::byte one : lacing) much += std::to_integer<std::uint64_t>(one);

    append(header, lacing);

    Page made{at, std::move(header), at + 27 + count, much};

    if (made.data + much > size) co_return std::nullopt;

    co_return made;
}

// The pages of the packets `packets` of the stream `serial`, numbered from `sequence`, each packet
// laced in segments of 255, a page holding at most 255 segments and continuing the packet of the
// one before when it was cut; their granule position 0 (headers).
[[nodiscard]] std::vector<Bytes> paged(const std::vector<Bytes>& packets, std::uint32_t serial, std::uint32_t sequence) {
    std::vector<Bytes> made;
    std::vector<std::uint8_t> lacing;
    Bytes data;
    bool continued = false;
    bool next_continued = false;
    const auto flush = [&] {
        Bytes page;

        append(page, "OggS");
        page.push_back(std::byte{0});
        page.push_back(static_cast<std::byte>(continued ? 1 : 0));
        put_little(page, 0, 8);
        put_little(page, serial, 4);
        put_little(page, sequence++, 4);
        put_little(page, 0, 4);
        page.push_back(static_cast<std::byte>(lacing.size()));

        for (const std::uint8_t one : lacing) page.push_back(static_cast<std::byte>(one));

        append(page, data);

        const std::uint32_t crc = ogg_crc(0, page);

        for (int one = 0; one < 4; ++one) page[22 + static_cast<std::size_t>(one)] = static_cast<std::byte>((crc >> (8 * one)) & 0xFF);

        made.push_back(std::move(page));
        lacing.clear();
        data.clear();
        continued = next_continued;
    };

    for (const Bytes& packet : packets) {
        std::size_t at = 0;

        for (;;) {
            const std::size_t piece = std::min<std::size_t>(255, packet.size() - at);

            lacing.push_back(static_cast<std::uint8_t>(piece));
            data.insert(data.end(), packet.begin() + static_cast<std::ptrdiff_t>(at), packet.begin() + static_cast<std::ptrdiff_t>(at + piece));
            at += piece;

            const bool ended = piece < 255;

            if (lacing.size() == 255) {
                next_continued = !ended;
                flush();
                next_continued = false;
            }

            if (ended) break;
        }
    }

    if (!lacing.empty()) flush();

    return made;
}

// The plan of an Ogg Vorbis or Ogg Opus file: the comment packet changed by `edit` (the vendor,
// the comments of other names and any data after them kept), the header packets paged anew, the
// pages of the stream after them numbered on (their CRC counted again) when the count of pages
// changed; the rest kept. A stream of another codec, or the headers mixed with another stream, is
// not written.
[[nodiscard]] Task<std::vector<Piece>> ogg_plan(Reader& from, std::uint64_t size, const Edit& edit, const std::vector<Change>& changes) {
    std::vector<Bytes> packets;
    Bytes packet;
    std::uint64_t at = 0;
    std::uint32_t serial = 0;
    std::size_t wanted = 0;
    std::size_t pages = 0;
    Page first;

    while (wanted == 0 || packets.size() < wanted) {
        const std::optional<Page> page = co_await page_at(from, size, at);

        if (!page) throw Trouble{Kind::malformed, "The Ogg file ends within its headers."};

        const std::uint32_t own = static_cast<std::uint32_t>(little_at(page->header, 14, 4));

        if (pages == 0) {
            serial = own;
            first = *page;
        } else if (own != serial) {
            throw Trouble{Kind::unsupported, "The headers of this Ogg file are mixed with another stream."};
        }

        const Bytes data = co_await from.read(page->data, static_cast<std::size_t>(page->much));
        const std::uint8_t count = byte_at(page->header, 26);
        std::size_t taken = 0;

        for (std::size_t one = 0; one < count; ++one) {
            const std::uint8_t length = byte_at(page->header, 27 + one);

            packet.insert(packet.end(), data.begin() + static_cast<std::ptrdiff_t>(taken), data.begin() + static_cast<std::ptrdiff_t>(taken + length));
            taken += length;

            if (length < 255) {
                packets.push_back(std::move(packet));
                packet.clear();

                if (packets.size() == 1) {
                    if (begins(packets.front(), 0, "\x01vorbis")) wanted = 3;
                    else if (begins(packets.front(), 0, "OpusHead")) wanted = 2;
                    else throw Trouble{Kind::unsupported, "The tags of this Ogg stream are not written."};
                }
            }
        }

        ++pages;
        at = page->data + page->much;

        if (wanted != 0 && packets.size() > wanted) throw Trouble{Kind::malformed, "The headers of the Ogg file share a page with its sound."};
    }

    if (!packet.empty()) throw Trouble{Kind::malformed, "The headers of the Ogg file share a page with its sound."};

    const bool vorbis = wanted == 3;
    const std::size_t magic = vorbis ? 7 : 8;
    Bytes& tags = packets[1];

    if (!begins(tags, 0, vorbis ? "\x03vorbis" : "OpusTags")) throw Trouble{Kind::malformed, "The second packet of the Ogg file holds no comments."};

    const std::optional<std::pair<Comments, std::size_t>> read = comments_read(std::span<const std::byte>{tags}.subspan(magic));

    if (!read) throw Trouble{Kind::malformed, "The comments of the Ogg file run past their packet."};

    Comments comments = read->first;
    const Bytes after{tags.begin() + static_cast<std::ptrdiff_t>(magic + read->second), tags.end()};

    edit_comments(comments, edit, changes, true);

    Bytes fresh{tags.begin(), tags.begin() + static_cast<std::ptrdiff_t>(magic)};

    append(fresh, comments_written(comments));

    if (vorbis) fresh.push_back(std::byte{1});
    else append(fresh, after);

    tags = std::move(fresh);

    if (first.header.size() != 28 || byte_at(first.header, 26) != 1) throw Trouble{Kind::malformed, "The first page of the Ogg file holds more than its first packet."};

    std::vector<Bytes> rest{packets.begin() + 1, packets.end()};
    const std::vector<Bytes> header_pages = paged(rest, serial, 1);
    const auto shift = static_cast<std::int64_t>(header_pages.size()) - static_cast<std::int64_t>(pages - 1);
    std::vector<Piece> made;

    made.push_back(Piece{0, first.data + first.much, {}});

    for (const Bytes& one : header_pages) made.push_back(Piece{0, 0, one});

    if (shift == 0) {
        if (size > at) made.push_back(Piece{at, size - at, {}});

        co_return made;
    }

    while (at < size) {
        const std::optional<Page> page = co_await page_at(from, size, at);

        if (!page) {
            made.push_back(Piece{at, size - at, {}});

            break;
        }

        if (static_cast<std::uint32_t>(little_at(page->header, 14, 4)) != serial) {
            made.push_back(Piece{page->at, page->header.size() + page->much, {}});
            at = page->data + page->much;

            continue;
        }

        Bytes header = page->header;
        const auto sequence = static_cast<std::uint32_t>(static_cast<std::int64_t>(little_at(header, 18, 4)) + shift);

        for (int one = 0; one < 4; ++one) {
            header[18 + static_cast<std::size_t>(one)] = static_cast<std::byte>((sequence >> (8 * one)) & 0xFF);
            header[22 + static_cast<std::size_t>(one)] = std::byte{0};
        }

        std::uint32_t crc = ogg_crc(0, header);

        for (std::uint64_t done = 0; done < page->much;) {
            const auto much = static_cast<std::size_t>(std::min<std::uint64_t>(window, page->much - done));
            const Bytes part = co_await from.read(page->data + done, much);

            crc = ogg_crc(crc, part);
            done += much;
        }

        for (int one = 0; one < 4; ++one) header[22 + static_cast<std::size_t>(one)] = static_cast<std::byte>((crc >> (8 * one)) & 0xFF);

        made.push_back(Piece{0, 0, std::move(header)});

        if (page->much > 0) made.push_back(Piece{page->data, page->much, {}});

        at = page->data + page->much;
    }

    co_return made;
}

// --- MP4 -----------------------------------------------------------------------------------------

// An atom of MP4 read: its type, where its content begins and ends (within the bytes held or the
// file).
struct Atom {
    std::string type;
    std::size_t at = 0;
    std::size_t content = 0;
    std::size_t end = 0;
};

// The atoms in `text` from `from` to `to`, each with its type and bounds; none past a damaged one.
[[nodiscard]] std::vector<Atom> atoms_in(std::span<const std::byte> text, std::size_t from, std::size_t to) {
    std::vector<Atom> made;
    std::size_t at = from;

    while (at + 8 <= to) {
        std::uint64_t size = big_at(text, at, 4);
        std::size_t header = 8;

        if (size == 1) {
            if (at + 16 > to) break;

            size = big_at(text, at + 8, 8);
            header = 16;
        } else if (size == 0) {
            size = to - at;
        }

        if (size < header || at + size > to) break;

        made.push_back(Atom{chars_of(text.subspan(at + 4, 4)), at, at + header, at + static_cast<std::size_t>(size)});
        at += static_cast<std::size_t>(size);
    }

    return made;
}

// An atom of `type` holding `content`.
[[nodiscard]] Bytes atom(std::string_view type, std::span<const std::byte> content) {
    Bytes made;

    put_big(made, content.size() + 8, 4);
    append(made, type);
    append(made, content);

    return made;
}

// A data atom of the class `kind` (1 text, 0 numbers, 13 JPEG, 14 PNG) holding `value`.
[[nodiscard]] Bytes data_atom(std::uint32_t kind, std::span<const std::byte> value) {
    Bytes content;

    put_big(content, kind, 4);
    put_big(content, 0, 4);
    append(content, value);

    return atom("data", content);
}

// The item of iTunes for a field of twa ("©nam"); empty for those held as freeform items.
[[nodiscard]] std::string_view itunes_type(std::string_view field) {
    if (field == "title") return "\xA9nam";
    if (field == "artist") return "\xA9" "ART";
    if (field == "album_artist") return "aART";
    if (field == "album") return "\xA9" "alb";
    if (field == "date") return "\xA9" "day";
    if (field == "genre") return "\xA9gen";
    if (field == "composer") return "\xA9wrt";

    return {};
}

// The name of the freeform item (----, com.apple.iTunes) of a field: the numbers of MusicBrainz as
// Picard writes them, ReplayGain in small letters as foobar2000 does.
[[nodiscard]] std::string_view itunes_name(std::string_view field) {
    if (field == "recording_id") return "MusicBrainz Track Id";

    if (field == "label") return "LABEL";
    if (field == "isrc") return "ISRC";
    if (field == "track_gain") return "replaygain_track_gain";
    if (field == "track_peak") return "replaygain_track_peak";
    if (field == "album_gain") return "replaygain_album_gain";
    if (field == "album_peak") return "replaygain_album_peak";

    return user_key(field);
}

// The name of the freeform item `item` (its child "name"); empty for another item.
[[nodiscard]] std::string freeform_name(std::span<const std::byte> moov, const Atom& item) {
    if (item.type != "----") return {};

    for (const Atom& one : atoms_in(moov, item.content, item.end))
        if (one.type == "name" && one.end >= one.content + 4) return chars_of(moov.subspan(one.content + 4, one.end - one.content - 4));

    return {};
}

// The namespace of the freeform item `item` (its child "mean"); empty for another item.
[[nodiscard]] std::string freeform_mean(std::span<const std::byte> moov, const Atom& item) {
    if (item.type != "----") return {};

    for (const Atom& one : atoms_in(moov, item.content, item.end))
        if (one.type == "mean" && one.end >= one.content + 4) return chars_of(moov.subspan(one.content + 4, one.end - one.content - 4));

    return {};
}

// The item of a key of a change as the reader gives it: the four characters of a plain item
// ("©wrt", its © back in Latin-1), or the namespace and name of a freeform one
// ("----:com.apple.iTunes:LABEL"). Throws `Trouble` (unsupported) for another key.
[[nodiscard]] std::tuple<std::string, std::string, std::string> item_of(std::string_view key) {
    if (key.starts_with("----:")) {
        const std::size_t colon = key.find(':', 5);

        if (colon != std::string_view::npos && colon > 5 && colon + 1 < key.size()) return {"----", std::string{key.substr(5, colon - 5)}, std::string{key.substr(colon + 1)}};
    }

    const std::vector<char32_t> points = points_of(key);

    if (points.size() == 4 && points[0] == U'\u00A9' && std::all_of(points.begin(), points.end(), [](char32_t one) { return one < 0x100; })) {
        std::string type;

        for (const char32_t one : points) type.push_back(static_cast<char>(one));

        return {type, {}, {}};
    }

    throw Trouble{Kind::unsupported, "The MP4 item \"" + std::string{key} + "\" is not written by its key."};
}

// The number pair (track or disc) of the item `item` of `moov`: what it holds, none when it holds
// nothing.
[[nodiscard]] std::pair<std::uint32_t, std::uint32_t> pair_of(std::span<const std::byte> moov, const Atom& item) {
    for (const Atom& one : atoms_in(moov, item.content, item.end))
        if (one.type == "data" && one.end >= one.content + 14) return {static_cast<std::uint32_t>(big_at(moov, one.content + 10, 2)), static_cast<std::uint32_t>(big_at(moov, one.content + 12, 2))};

    return {0, 0};
}

// The new ilst: the items of `moov` in `old` (if any) that `edit` and `changes` leave, then the
// items they give.
[[nodiscard]] Bytes ilst_made(std::span<const std::byte> moov, const std::optional<Atom>& old, const Edit& edit, const std::vector<Change>& changes) {
    Bytes items;
    std::pair<std::uint32_t, std::uint32_t> track{0, 0};
    std::pair<std::uint32_t, std::uint32_t> disc{0, 0};
    const std::vector<Said> said = said_of(edit);
    std::vector<std::pair<Change, std::tuple<std::string, std::string, std::string>>> keyed;

    for (const Change& one : changes_in(changes, Scheme::itunes)) keyed.emplace_back(one, item_of(one.key));

    if (old) {
        for (const Atom& item : atoms_in(moov, old->content, old->end)) {
            bool gone = false;

            for (const Said& one : said) {
                const std::string_view type = itunes_type(one.name);

                if (!type.empty() && item.type == type) gone = true;

                if (type.empty() && text::lowered(freeform_name(moov, item)) == text::lowered(itunes_name(one.name))) gone = true;

                if (one.name == "genre" && item.type == "gnre") gone = true;
            }

            if (item.type == "trkn") {
                track = pair_of(moov, item);
                gone = gone || edit.track || edit.tracks;
            }

            if (item.type == "disk") {
                disc = pair_of(moov, item);
                gone = gone || edit.disc || edit.discs;
            }

            if (item.type == "covr" && edit.cover) gone = true;

            for (const auto& [change, where] : keyed) {
                const auto& [type, mean, name] = where;

                if (item.type == type && (type != "----" || (freeform_mean(moov, item) == mean && text::lowered(freeform_name(moov, item)) == text::lowered(name)))) gone = true;
            }

            if (!gone) append(items, moov.subspan(item.at, item.end - item.at));
        }
    }

    for (const Said& one : said) {
        if (one.value.empty()) continue;

        const Bytes value = bytes(one.value);

        if (const std::string_view type = itunes_type(one.name); !type.empty()) {
            append(items, atom(type, data_atom(1, value)));

            continue;
        }

        Bytes content;
        Bytes mean{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}};
        Bytes name{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}};

        append(mean, "com.apple.iTunes");
        append(name, itunes_name(one.name));
        append(content, atom("mean", mean));
        append(content, atom("name", name));
        append(content, data_atom(1, value));
        append(items, atom("----", content));
    }

    const auto numbers = [&items](std::string_view type, std::pair<std::uint32_t, std::uint32_t> was, const std::optional<std::uint32_t>& number, const std::optional<std::uint32_t>& total, bool track_kind) {
        const std::uint32_t first = number ? *number : was.first;
        const std::uint32_t second = total ? *total : was.second;

        if (first == 0 && second == 0) return;

        Bytes value;

        put_big(value, 0, 2);
        put_big(value, std::min<std::uint32_t>(first, 0xFFFF), 2);
        put_big(value, std::min<std::uint32_t>(second, 0xFFFF), 2);

        if (track_kind) put_big(value, 0, 2);

        append(items, atom(type, data_atom(0, value)));
    };

    if (edit.track || edit.tracks) numbers("trkn", track, edit.track, edit.tracks, true);

    if (edit.disc || edit.discs) numbers("disk", disc, edit.disc, edit.discs, false);

    if (edit.cover && *edit.cover) append(items, atom("covr", data_atom(picture_type(**edit.cover) == "image/png" ? 14 : 13, (*edit.cover)->bytes)));

    for (const auto& [change, where] : keyed) {
        const auto& [type, mean, name] = where;
        Bytes content;

        if (change.values.empty()) continue;

        if (type == "----") {
            Bytes said_mean{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}};
            Bytes said_name{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}};

            append(said_mean, mean);
            append(said_name, name);
            append(content, atom("mean", said_mean));
            append(content, atom("name", said_name));
        }

        for (const Value& value : change.values) append(content, data_atom(1, bytes(value_said(value))));

        append(items, atom(type, content));
    }

    return atom("ilst", items);
}

// The atom `path[depth]` of `moov` with the last atom of `path` made anew as `made`, every atom on
// the way to it taking the new size.
[[nodiscard]] Bytes replaced_in(std::span<const std::byte> moov, const std::vector<Atom>& path, std::size_t depth, const Bytes& made) {
    if (depth + 1 == path.size()) return made;

    const Atom& here = path[depth];
    const Atom& inner = path[depth + 1];
    Bytes content;

    append(content, moov.subspan(here.content, inner.at - here.content));
    append(content, replaced_in(moov, path, depth + 1, made));
    append(content, moov.subspan(inner.end, here.end - inner.end));

    return atom(here.type, content);
}

// The chunk offsets of every track of `moov` (stco, co64) moved by `shift`, for those at or past
// `from` (the sound behind the moov).
void move_offsets(Bytes& moov, std::size_t from_atom, std::size_t to_atom, std::int64_t shift, std::uint64_t from) {
    for (const Atom& one : atoms_in(moov, from_atom, to_atom)) {
        if (one.type == "trak" || one.type == "mdia" || one.type == "minf" || one.type == "stbl") {
            move_offsets(moov, one.content, one.end, shift, from);

            continue;
        }

        if ((one.type != "stco" && one.type != "co64") || one.end < one.content + 8) continue;

        const bool wide = one.type == "co64";
        const std::size_t width = wide ? 8 : 4;
        const auto count = static_cast<std::size_t>(big_at(moov, one.content + 4, 4));

        if (one.content + 8 + count * width > one.end) throw Trouble{Kind::malformed, "A table of chunk offsets runs past its atom."};

        for (std::size_t entry = 0; entry < count; ++entry) {
            const std::size_t at = one.content + 8 + entry * width;
            const std::uint64_t value = big_at(moov, at, static_cast<int>(width));

            if (value < from) continue;

            const auto moved = static_cast<std::uint64_t>(static_cast<std::int64_t>(value) + shift);

            if (!wide && moved > 0xFFFFFFFFULL) throw Trouble{Kind::unsupported, "The sound would move past what 32-bit chunk offsets reach."};

            for (std::size_t byte = 0; byte < width; ++byte) moov[at + byte] = static_cast<std::byte>((moved >> (8 * (width - 1 - byte))) & 0xFF);
        }
    }
}

// The plan of an MP4 (M4A) file: its moov made anew with the ilst `edit` changes (udta, meta and
// ilst made where there were none), the offsets of the chunks behind the moov moved by the change
// of its size; the rest kept. A fragmented file whose moov changes size is not written.
[[nodiscard]] Task<std::vector<Piece>> mp4_plan(Reader& from, std::uint64_t size, const Edit& edit, const std::vector<Change>& changes) {
    std::uint64_t at = 0;
    std::optional<std::pair<std::uint64_t, std::uint64_t>> moov_place;
    bool fragmented = false;
    bool sound_after = false;

    while (at + 8 <= size) {
        const Bytes head = co_await from.read(at, 16);
        std::uint64_t length = big_at(head, 0, 4);
        const std::string type = chars_of(std::span<const std::byte>{head}.subspan(4, 4));

        if (length == 1 && head.size() >= 16) length = big_at(head, 8, 8);
        else if (length == 0) length = size - at;

        if (length < 8 || at + length > size) throw Trouble{Kind::malformed, "An atom of the MP4 file runs past its end."};

        if (type == "moov") moov_place = std::pair{at, length};
        if (type == "moof") fragmented = true;
        if (type == "mdat" && moov_place) sound_after = true;

        at += length;
    }

    if (!moov_place) throw Trouble{Kind::malformed, "The MP4 file has no moov."};

    if (moov_place->second > most_held) throw Trouble{Kind::unsupported, "The moov of this MP4 file is too large to be written."};

    const Bytes old = co_await from.read(moov_place->first, static_cast<std::size_t>(moov_place->second));
    const std::span<const std::byte> moov{old};
    const std::vector<Atom> top = atoms_in(moov, 0, moov.size());

    if (top.empty() || top.front().type != "moov") throw Trouble{Kind::malformed, "The moov of the MP4 file is damaged."};

    const auto child = [&moov](const Atom& parent, std::string_view type) -> std::optional<Atom> {
        const std::size_t skip = parent.type == "meta" ? 4 : 0;

        for (const Atom& one : atoms_in(moov, parent.content + skip, parent.end))
            if (one.type == type) return one;

        return std::nullopt;
    };
    const auto meta_made = [&edit, &changes, &moov]() {
        Bytes content{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}};
        Bytes handler;

        put_big(handler, 0, 8);
        append(handler, "mdirappl");
        put_big(handler, 0, 9);
        append(content, atom("hdlr", handler));
        append(content, ilst_made(moov, std::nullopt, edit, changes));

        return atom("meta", content);
    };
    const auto grown = [&moov](const Atom& parent, const Bytes& more) {
        Bytes content{moov.begin() + static_cast<std::ptrdiff_t>(parent.content), moov.begin() + static_cast<std::ptrdiff_t>(parent.end)};

        append(content, more);

        return atom(parent.type, content);
    };
    std::vector<Atom> path{top.front()};
    Bytes made;
    const std::optional<Atom> udta = child(top.front(), "udta");
    const std::optional<Atom> meta = udta ? child(*udta, "meta") : std::nullopt;
    const std::optional<Atom> ilst = meta ? child(*meta, "ilst") : std::nullopt;

    if (!udta) {
        made = grown(top.front(), atom("udta", meta_made()));
    } else if (!meta) {
        path.push_back(*udta);
        made = grown(*udta, meta_made());
    } else if (!ilst) {
        path.insert(path.end(), {*udta, *meta});
        made = grown(*meta, ilst_made(moov, std::nullopt, edit, changes));
    } else {
        path.insert(path.end(), {*udta, *meta, *ilst});
        made = ilst_made(moov, ilst, edit, changes);
    }

    Bytes fresh = replaced_in(moov, path, 0, made);

    const auto shift = static_cast<std::int64_t>(fresh.size()) - static_cast<std::int64_t>(old.size());

    if (shift != 0 && fragmented) throw Trouble{Kind::unsupported, "The tags of a fragmented MP4 file are not written."};

    if (shift != 0 && sound_after) {
        const std::vector<Atom> again = atoms_in(fresh, 0, fresh.size());

        move_offsets(fresh, again.front().content, again.front().end, shift, moov_place->first + moov_place->second);
    }

    std::vector<Piece> pieces;

    if (moov_place->first > 0) pieces.push_back(Piece{0, moov_place->first, {}});

    pieces.push_back(Piece{0, 0, std::move(fresh)});

    const std::uint64_t after = moov_place->first + moov_place->second;

    if (size > after) pieces.push_back(Piece{after, size - after, {}});

    co_return pieces;
}

}

// The plan of the tags of sound `edit` and `changes` change in `from` (`size` bytes, beginning with
// `head`): FLAC (behind an ID3v2 tag too), MP3, Ogg Vorbis and Opus, MP4; none for a file of
// another kind or an edit that changes no tag of sound.
Task<std::optional<std::vector<Piece>>> sound_planned(Reader& from, std::uint64_t size, const Bytes& head, const Edit& edit, const std::vector<Change>& changes) {
    if (!sounding(edit, changes)) co_return std::nullopt;

    std::uint64_t flac = 0;
    bool id3 = begins(head, 0, "ID3") && head.size() >= 10;

    if (id3) {
        const std::uint64_t past = 10 + synchsafe_at(head, 6) + ((byte_at(head, 5) & 0x10) != 0 ? 10 : 0);
        const Bytes behind = co_await from.read(past, 4);

        if (begins(behind, 0, "fLaC")) flac = past;
    }

    if (begins(head, 0, "fLaC") || flac > 0) {
        std::vector<Piece> made = co_await flac_plan(from, size, flac, edit, changes);

        co_return made;
    }

    const bool mpeg = head.size() >= 2 && byte_at(head, 0) == 0xFF && (byte_at(head, 1) & 0xE0) == 0xE0;

    if (id3 || mpeg) {
        std::vector<Piece> made = co_await mp3_plan(from, size, edit, changes);

        co_return made;
    }

    if (begins(head, 0, "OggS")) {
        std::vector<Piece> made = co_await ogg_plan(from, size, edit, changes);

        co_return made;
    }

    if (begins(head, 4, "ftyp")) {
        std::vector<Piece> made = co_await mp4_plan(from, size, edit, changes);

        co_return made;
    }

    co_return std::nullopt;
}

}
