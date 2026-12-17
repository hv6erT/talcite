#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tal/fs.hpp"
#include "tal/meta.hpp"
#include "tal/path.hpp"
#include "tal/port.hpp"
#include "tal/task.hpp"
#include "tal/trouble.hpp"

#include "inflating.hpp"

// Revising a Matroska or WebM file in place, as mkvpropedit does: the title of the Segment (Info),
// the names, languages and flags of the tracks (Tracks) and the titles of the chapters (Chapters).
// A film of sixty gigabytes is not copied for a change of language: only those three elements are
// written anew, each in its own place when it fits there with the Void elements after it, else at
// the end of the Segment, with the SeekHead pointing to it and its old place made a Void.
//
// An element written anew keeps every child the revision does not touch byte for byte, unknown
// ones too, and its CRC-32 counted again. Only the heads of the elements are written; the bodies
// of the Voids keep whatever bytes they held.
namespace tal::meta {

namespace {

constexpr std::uint32_t ebml_head = 0x1A45DFA3;
constexpr std::uint32_t segment = 0x18538067;
constexpr std::uint32_t seek_head = 0x114D9B74;
constexpr std::uint32_t seek = 0x4DBB;
constexpr std::uint32_t seek_id = 0x53AB;
constexpr std::uint32_t seek_position = 0x53AC;
constexpr std::uint32_t info = 0x1549A966;
constexpr std::uint32_t segment_title = 0x7BA9;
constexpr std::uint32_t tracks = 0x1654AE6B;
constexpr std::uint32_t track_entry = 0xAE;
constexpr std::uint32_t track_number = 0xD7;
constexpr std::uint32_t track_name = 0x536E;
constexpr std::uint32_t language = 0x22B59C;
constexpr std::uint32_t language_bcp47 = 0x22B59D;
constexpr std::uint32_t flag_default = 0x88;
constexpr std::uint32_t flag_forced = 0x55AA;
constexpr std::uint32_t flag_hearing_impaired = 0x55AB;
constexpr std::uint32_t flag_commentary = 0x55AF;
constexpr std::uint32_t chapters = 0x1043A770;
constexpr std::uint32_t edition_entry = 0x45B9;
constexpr std::uint32_t edition_flag_hidden = 0x45BD;
constexpr std::uint32_t edition_flag_default = 0x45DB;
constexpr std::uint32_t chapter_atom = 0xB6;
constexpr std::uint32_t chapter_time_start = 0x91;
constexpr std::uint32_t chapter_flag_hidden = 0x98;
constexpr std::uint32_t chapter_flag_enabled = 0x4598;
constexpr std::uint32_t chapter_display = 0x80;
constexpr std::uint32_t chap_string = 0x85;
constexpr std::uint32_t cluster = 0x1F43B675;
constexpr std::uint32_t void_element = 0xEC;
constexpr std::uint32_t crc_element = 0xBF;

// The largest element written anew, read whole into memory.
constexpr std::uint64_t most_element = 16 * 1024 * 1024;

// The top elements of the Segment looked at before its first Cluster, and the SeekHeads followed.
constexpr std::size_t most_top = 256;
constexpr std::size_t most_heads = 4;

// The chapter atoms counted, as the reader counts them (`most_chapters` of matroska.cpp).
constexpr std::size_t most_atoms = 1000;

// The bytes read for the head of an element: an id of four bytes and a size of eight.
constexpr std::size_t head_bytes = 12;

// The Void that fills a remainder: up to this many bytes its size takes one byte.
constexpr std::uint64_t short_void = 2 + 126;

// The head of an element: its id (with its marker bits), where it starts, how many bytes its id and
// size take, how many of them the size, and the size of its body (none when unknown).
struct Head {
    std::uint32_t id = 0;
    std::uint64_t at = 0;
    std::size_t length = 0;
    std::size_t size_length = 0;
    std::optional<std::uint64_t> size;

    [[nodiscard]] std::uint64_t end() const { return at + length + size.value_or(0); }
};

// The head of the element at the start of `data`, which stands at `at` in the file; none for bytes
// that are no head.
[[nodiscard]] std::optional<Head> head_of(std::span<const std::byte> data, std::uint64_t at) {
    if (data.empty()) return std::nullopt;

    const auto first = std::to_integer<unsigned>(data[0]);
    const std::size_t id_length = first >= 0x80 ? 1 : first >= 0x40 ? 2 : first >= 0x20 ? 3 : first >= 0x10 ? 4 : 0;

    if (id_length == 0 || data.size() < id_length + 1) return std::nullopt;

    Head made;

    made.at = at;

    for (std::size_t one = 0; one < id_length; ++one) made.id = made.id << 8 | std::to_integer<std::uint32_t>(data[one]);

    const auto lead = std::to_integer<unsigned>(data[id_length]);

    if (lead == 0) return std::nullopt;

    std::size_t size_length = 1;

    while ((lead & (0x80u >> (size_length - 1))) == 0) ++size_length;

    if (data.size() < id_length + size_length) return std::nullopt;

    std::uint64_t value = lead & ((0x80u >> (size_length - 1)) - 1u);
    std::uint64_t ones = (0x80u >> (size_length - 1)) - 1u;

    for (std::size_t one = 1; one < size_length; ++one) {
        value = value << 8 | std::to_integer<std::uint64_t>(data[id_length + one]);
        ones = ones << 8 | 0xFFu;
    }

    made.length = id_length + size_length;
    made.size_length = size_length;

    if (value != ones) made.size = value;

    return made;
}

// Appends `value` to `out` in `many` bytes, the highest first.
void put_big(Bytes& out, std::uint64_t value, std::size_t many) {
    for (std::size_t at = many; at > 0; --at) out.push_back(static_cast<std::byte>(value >> (8 * (at - 1)) & 0xFFu));
}

// The bytes `value` needs, at least one.
[[nodiscard]] std::size_t needed(std::uint64_t value) {
    std::size_t made = 1;

    while (made < 8 && value >> (8 * made) != 0) ++made;

    return made;
}

// The size of a body in `length` bytes, its marker bit set; the fewest that hold it when `length`
// is zero. Sizes of all ones (unknown) are never written.
[[nodiscard]] Bytes size_bytes(std::uint64_t size, std::size_t length = 0) {
    if (length == 0) {
        length = 1;

        while (length < 8 && size >= (std::uint64_t{1} << (7 * length)) - 1) ++length;
    }

    Bytes made;

    put_big(made, size | std::uint64_t{1} << (7 * length), length);

    return made;
}

// The largest size `length` bytes hold.
[[nodiscard]] std::uint64_t largest(std::size_t length) { return (std::uint64_t{1} << (7 * length)) - 2; }

// An element: its id, the size of `body` in `length` bytes (the fewest when zero) and `body`.
[[nodiscard]] Bytes element(std::uint32_t id, std::span<const std::byte> body, std::size_t length = 0) {
    Bytes made;

    put_big(made, id, needed(id));

    const Bytes size = size_bytes(body.size(), length);

    made.insert(made.end(), size.begin(), size.end());
    made.insert(made.end(), body.begin(), body.end());

    return made;
}

// An element of an unsigned number in the fewest bytes.
[[nodiscard]] Bytes number_element(std::uint32_t id, std::uint64_t value) {
    Bytes body;

    put_big(body, value, needed(value));

    return element(id, body);
}

// An element of text.
[[nodiscard]] Bytes text_element(std::uint32_t id, std::string_view text) { return element(id, std::as_bytes(std::span{text.data(), text.size()})); }

// The head of a Void of `length` bytes in all (at least two): its size in one byte up to
// `short_void` bytes, else in eight.
[[nodiscard]] Bytes void_head(std::uint64_t length) {
    Bytes made{static_cast<std::byte>(void_element)};
    const Bytes size = length <= short_void ? size_bytes(length - 2, 1) : size_bytes(length - 9, 8);

    made.insert(made.end(), size.begin(), size.end());

    return made;
}

// One child of a master element: its id and all its bytes.
struct Piece {
    std::uint32_t id = 0;
    Bytes bytes;
};

// The children of the body `body`; a child that is no element or runs past the body is malformed.
[[nodiscard]] std::vector<Piece> pieces_of(std::span<const std::byte> body) {
    std::vector<Piece> made;

    for (std::size_t at = 0; at < body.size();) {
        const std::optional<Head> head = head_of(body.subspan(at), at);

        if (!head || !head->size || *head->size > body.size() - at - head->length) throw Trouble{Kind::malformed, "A Matroska element is broken."};

        const std::size_t whole = head->length + static_cast<std::size_t>(*head->size);

        made.push_back(Piece{head->id, Bytes(body.begin() + static_cast<std::ptrdiff_t>(at), body.begin() + static_cast<std::ptrdiff_t>(at + whole))});
        at += whole;
    }

    return made;
}

// The body of a piece.
[[nodiscard]] std::span<const std::byte> body_of(const Piece& one) {
    const std::optional<Head> head = head_of(one.bytes, 0);

    return std::span<const std::byte>{one.bytes}.subspan(head ? head->length : one.bytes.size());
}

// The unsigned number of a piece; none for one longer than eight bytes.
[[nodiscard]] std::optional<std::uint64_t> number_of(const Piece& one) {
    const std::span<const std::byte> body = body_of(one);

    if (body.size() > 8) return std::nullopt;

    std::uint64_t made = 0;

    for (const std::byte part : body) made = made << 8 | std::to_integer<std::uint64_t>(part);

    return made;
}

// The pieces `parts` with every child of `id` taken away, and `made`, when given, put where the
// first of them stood (at the end when there was none).
void replace_children(std::vector<Piece>& parts, std::uint32_t id, std::optional<Bytes> made) {
    const auto first = std::find_if(parts.begin(), parts.end(), [id](const Piece& one) { return one.id == id; });
    const auto at = static_cast<std::size_t>(first - parts.begin());

    std::erase_if(parts, [id](const Piece& one) { return one.id == id; });

    if (made) parts.insert(parts.begin() + static_cast<std::ptrdiff_t>(std::min(at, parts.size())), Piece{id, std::move(*made)});
}

// A master element of `id` with the children `parts`, its CRC-32 (a first child of four bytes)
// counted again over the rest, its size in the fewest bytes (so that it fits where it can).
[[nodiscard]] Bytes sealed(std::uint32_t id, std::vector<Piece> parts) {
    Bytes body;

    for (const Piece& one : parts) body.insert(body.end(), one.bytes.begin(), one.bytes.end());

    if (!parts.empty() && parts.front().id == crc_element && parts.front().bytes.size() == 2 + 4) {
        const std::uint32_t sum = inflating::crc32(0, std::span<const std::byte>{body}.subspan(6));

        for (std::size_t at = 0; at < 4; ++at) body[2 + at] = static_cast<std::byte>(sum >> (8 * at) & 0xFFu);
    }

    return element(id, body);
}

// Info with the title of the Segment in place of the old one, or without one for an empty title.
[[nodiscard]] Bytes info_revised(std::span<const std::byte> body, const std::string& title) {
    std::vector<Piece> parts = pieces_of(body);

    replace_children(parts, segment_title, title.empty() ? std::nullopt : std::optional{text_element(segment_title, title)});

    return sealed(info, std::move(parts));
}

// A track entry with the revision of its number: its name (taken away when empty), its language
// (LanguageBCP47 with it when given, else taken away, as it would hide the new Language) and its
// flags.
[[nodiscard]] Bytes entry_revised(std::span<const std::byte> body, const TrackRevision& revision) {
    std::vector<Piece> parts = pieces_of(body);

    if (revision.name) replace_children(parts, track_name, revision.name->empty() ? std::nullopt : std::optional{text_element(track_name, *revision.name)});

    if (revision.language) replace_children(parts, language, text_element(language, *revision.language));

    if (revision.language_bcp47) replace_children(parts, language_bcp47, text_element(language_bcp47, *revision.language_bcp47));
    else if (revision.language) replace_children(parts, language_bcp47, std::nullopt);

    const std::array<std::pair<std::uint32_t, std::optional<bool>>, 4> flags{
        {{flag_default, revision.by_default}, {flag_forced, revision.forced}, {flag_hearing_impaired, revision.hearing_impaired}, {flag_commentary, revision.commentary}}};

    for (const auto& [id, value] : flags)
        if (value) replace_children(parts, id, number_element(id, *value ? 1 : 0));

    return sealed(track_entry, std::move(parts));
}

// Tracks with each entry whose TrackNumber a revision names revised (`entry_revised`); a revision
// of a number no entry has is missing.
[[nodiscard]] Bytes tracks_revised(std::span<const std::byte> body, const std::vector<TrackRevision>& revisions) {
    std::vector<Piece> parts = pieces_of(body);
    std::vector<bool> used(revisions.size(), false);

    for (Piece& part : parts) {
        if (part.id != track_entry) continue;

        std::optional<std::uint64_t> number;

        for (const Piece& one : pieces_of(body_of(part)))
            if (one.id == track_number) number = number_of(one);

        for (std::size_t at = 0; at < revisions.size(); ++at) {
            if (!number || revisions[at].number != *number) continue;

            part.bytes = entry_revised(body_of(part), revisions[at]);
            used[at] = true;
        }
    }

    for (std::size_t at = 0; at < revisions.size(); ++at)
        if (!used[at]) throw Trouble{Kind::missing, "There is no track " + std::to_string(revisions[at].number) + "."};

    return sealed(tracks, std::move(parts));
}

// A chapter atom with the title of its first ChapterDisplay given (a display of the title alone
// added when it has none).
[[nodiscard]] Bytes atom_titled(std::span<const std::byte> body, const std::string& title) {
    std::vector<Piece> parts = pieces_of(body);
    const auto display = std::find_if(parts.begin(), parts.end(), [](const Piece& one) { return one.id == chapter_display; });

    if (display == parts.end()) {
        parts.push_back(Piece{chapter_display, element(chapter_display, text_element(chap_string, title))});
    } else {
        std::vector<Piece> inner = pieces_of(body_of(*display));

        replace_children(inner, chap_string, text_element(chap_string, title));
        display->bytes = sealed(chapter_display, std::move(inner));
    }

    return sealed(chapter_atom, std::move(parts));
}

// Whether a chapter atom counts as the reader counts it: it has a start, and it is neither hidden
// nor disabled.
[[nodiscard]] bool counted(std::span<const std::byte> body) {
    bool started = false;
    bool shown = true;

    for (const Piece& one : pieces_of(body)) {
        if (one.id == chapter_time_start && number_of(one)) started = true;
        else if (one.id == chapter_flag_hidden && number_of(one).value_or(0) != 0) shown = false;
        else if (one.id == chapter_flag_enabled && number_of(one).value_or(1) == 0) shown = false;
    }

    return started && shown;
}

// Chapters with the titles of the revisions given to the chapters of the edition the reader
// shows (the default and shown one, else the first shown, else the first), counted as the reader
// counts them: no more than `most_atoms` atoms in all the editions, an edition begun past them not
// looked at. A revision of a chapter that is not there is missing.
[[nodiscard]] Bytes chapters_revised(std::span<const std::byte> body, const std::vector<ChapterRevision>& revisions) {
    struct Edition {
        std::size_t at = 0;
        std::size_t before = 0;
        bool hidden = false;
        bool by_default = false;
    };

    std::vector<Piece> parts = pieces_of(body);
    std::vector<Edition> editions;
    std::size_t atoms = 0;

    for (std::size_t at = 0; at < parts.size() && atoms < most_atoms; ++at) {
        if (parts[at].id != edition_entry) continue;

        Edition edition{at, atoms};

        for (const Piece& one : pieces_of(body_of(parts[at]))) {
            if (atoms >= most_atoms) break;

            if (one.id == chapter_atom) ++atoms;
            else if (one.id == edition_flag_hidden) edition.hidden = number_of(one).value_or(0) != 0;
            else if (one.id == edition_flag_default) edition.by_default = number_of(one).value_or(0) != 0;
        }

        editions.push_back(edition);
    }

    auto chosen = std::find_if(editions.begin(), editions.end(), [](const Edition& one) { return one.by_default && !one.hidden; });

    if (chosen == editions.end()) chosen = std::find_if(editions.begin(), editions.end(), [](const Edition& one) { return !one.hidden; });

    if (chosen == editions.end()) chosen = editions.begin();

    std::vector<bool> used(revisions.size(), false);

    if (chosen != editions.end()) {
        std::vector<Piece> inner = pieces_of(body_of(parts[chosen->at]));
        std::size_t seen = chosen->before;
        std::size_t index = 0;

        for (Piece& one : inner) {
            if (seen >= most_atoms) break;

            if (one.id != chapter_atom) continue;

            ++seen;

            if (!counted(body_of(one))) continue;

            for (std::size_t revision = 0; revision < revisions.size(); ++revision) {
                if (revisions[revision].index != index) continue;

                one.bytes = atom_titled(body_of(one), revisions[revision].title);
                used[revision] = true;
            }

            ++index;
        }

        parts[chosen->at].bytes = sealed(edition_entry, std::move(inner));
    }

    for (std::size_t at = 0; at < revisions.size(); ++at)
        if (!used[at]) throw Trouble{Kind::missing, "There is no chapter " + std::to_string(revisions[at].index) + "."};

    return sealed(chapters, std::move(parts));
}

// A SeekHead with the positions `moved` (an id and its position in the Segment's data) put in
// place of the ones it gives for those ids; an id it does not give is added only when `adding`.
[[nodiscard]] Bytes heads_revised(std::span<const std::byte> body, const std::vector<std::pair<std::uint32_t, std::uint64_t>>& moved, bool adding,
                                  std::vector<std::uint32_t>& placed) {
    std::vector<Piece> parts = pieces_of(body);

    for (Piece& part : parts) {
        if (part.id != seek) continue;

        std::vector<Piece> inner = pieces_of(body_of(part));
        std::optional<std::uint64_t> id;

        for (const Piece& one : inner)
            if (one.id == seek_id) id = number_of(one);

        for (const auto& [which, at] : moved) {
            if (id != which) continue;

            replace_children(inner, seek_position, number_element(seek_position, at));
            part.bytes = sealed(seek, std::move(inner));
            placed.push_back(which);

            break;
        }
    }

    for (const auto& [which, at] : moved) {
        if (!adding || std::find(placed.begin(), placed.end(), which) != placed.end()) continue;

        Bytes inner;
        Bytes id;

        put_big(id, which, needed(which));

        const Bytes named = element(seek_id, id);
        const Bytes position = number_element(seek_position, at);

        inner.insert(inner.end(), named.begin(), named.end());
        inner.insert(inner.end(), position.begin(), position.end());
        parts.push_back(Piece{seek, element(seek, inner)});
        placed.push_back(which);
    }

    return sealed(seek_head, std::move(parts));
}

// A write of `bytes` at `at`.
struct Write {
    std::uint64_t at = 0;
    Bytes bytes;
};

// What fits where an element stood: its new bytes, in a region of `room` bytes (the element and
// the Voids after it), with a Void after them; one byte left over goes into a longer size. None
// when they do not fit.
[[nodiscard]] std::optional<Bytes> fitted(const Bytes& made, std::uint64_t room) {
    if (made.size() > room) return std::nullopt;

    const std::uint64_t left = room - made.size();

    if (left == 1) {
        const std::optional<Head> head = head_of(made, 0);

        if (!head || head->size_length == 8) return std::nullopt;

        const std::span<const std::byte> body = std::span<const std::byte>{made}.subspan(head->length);

        return element(head->id, body, head->size_length + 1);
    }

    Bytes whole = made;

    if (left >= 2) {
        const Bytes rest = void_head(left);

        whole.insert(whole.end(), rest.begin(), rest.end());
    }

    return whole;
}

// The file as revising sees it: its size, the head of its Segment and where the Segment's data
// starts and ends, the SeekHeads found and the elements to be revised.
struct Layout {
    std::uint64_t size = 0;
    Head segment;
    std::uint64_t data = 0;
    std::uint64_t end = 0;
    std::vector<Head> heads;
    std::optional<Head> info;
    std::optional<Head> tracks;
    std::optional<Head> chapters;
};

// The head of the element at `at` of `file`; malformed when there is none.
[[nodiscard]] Task<Head> head_at(const fs::File& file, std::uint64_t at) {
    const Bytes data = co_await file.read(at, head_bytes);
    const std::optional<Head> made = head_of(data, at);

    if (!made) throw Trouble{Kind::malformed, "A Matroska element is broken."};

    co_return *made;
}

// The whole of the element of `head` read, at most `most_element` bytes.
[[nodiscard]] Task<Bytes> whole_of(const fs::File& file, const Head& head) {
    if (!head.size || head.length + *head.size > most_element) throw Trouble{Kind::unsupported, "A Matroska element is too large to revise."};

    Bytes made = co_await file.read(head.at, static_cast<std::size_t>(head.length + *head.size));

    if (made.size() != head.length + *head.size) throw Trouble{Kind::malformed, "A Matroska element runs past the file."};

    co_return made;
}

// The layout of `file`, of `size` bytes: the EBML header, the first Segment, its top elements up
// to the first Cluster (at most `most_top`), and the SeekHeads met there or named by those (at
// most `most_heads` in all), whose entries find Info, Tracks and Chapters where the walk did not.
// An entry pointing to no element of its id is passed, as the reader passes it.
[[nodiscard]] Task<Layout> layout_of(const fs::File& file, std::uint64_t size) {
    Layout made;

    made.size = size;

    const Bytes start = co_await file.read(0, head_bytes);
    const std::optional<Head> header = head_of(start, 0);

    if (!header || header->id != ebml_head || !header->size) throw Trouble{Kind::unsupported, "Only Matroska and WebM files are revised."};

    std::uint64_t at = header->end();

    while (true) {
        if (at >= size) throw Trouble{Kind::malformed, "The Matroska file has no Segment."};

        const Head one = co_await head_at(file, at);

        if (one.id == segment) {
            made.segment = one;

            break;
        }

        if (!one.size) throw Trouble{Kind::malformed, "The Matroska file has no Segment."};

        at = one.end();
    }

    made.data = made.segment.at + made.segment.length;
    made.end = made.segment.size ? made.data + *made.segment.size : size;

    if (made.end > size) throw Trouble{Kind::malformed, "The Segment runs past the file."};

    const auto noted = [&made](const Head& one) {
        if (one.id == info && !made.info) made.info = one;
        else if (one.id == tracks && !made.tracks) made.tracks = one;
        else if (one.id == chapters && !made.chapters) made.chapters = one;
        else if (one.id == seek_head && made.heads.size() < most_heads && std::none_of(made.heads.begin(), made.heads.end(), [&one](const Head& had) { return had.at == one.at; }))
            made.heads.push_back(one);
    };

    at = made.data;

    for (std::size_t walked = 0; walked < most_top && at < made.end; ++walked) {
        const Head one = co_await head_at(file, at);

        if (one.id == cluster || !one.size) break;

        noted(one);
        at = one.end();
    }

    for (std::size_t read = 0; read < made.heads.size(); ++read) {
        const Bytes whole = co_await whole_of(file, made.heads[read]);

        for (const Piece& part : pieces_of(std::span<const std::byte>{whole}.subspan(made.heads[read].length))) {
            if (part.id != seek) continue;

            std::optional<std::uint64_t> id;
            std::optional<std::uint64_t> position;

            for (const Piece& one : pieces_of(body_of(part))) {
                if (one.id == seek_id) id = number_of(one);
                else if (one.id == seek_position) position = number_of(one);
            }

            if (!id || !position || *position >= made.end - made.data) continue;

            const Bytes data = co_await file.read(made.data + *position, head_bytes);
            const std::optional<Head> found = head_of(data, made.data + *position);

            if (found && found->id == *id) noted(*found);
        }
    }

    co_return made;
}

// The room of the element of `head`: its bytes and those of the Voids right after it, up to the
// end of the Segment.
[[nodiscard]] Task<std::uint64_t> room_of(const fs::File& file, const Head& head, std::uint64_t end) {
    std::uint64_t at = head.end();

    while (at + 2 <= end) {
        const Head one = co_await head_at(file, at);

        if (one.id != void_element || !one.size || one.end() > end) break;

        at = one.end();
    }

    co_return at - head.at;
}

}

// Revises the Matroska or WebM file `where`, through `files`, in place: Info, Tracks and Chapters
// as the revision changes them, each written where it stood when it fits with the Voids after it,
// else appended to the Segment (which must end the file), its size written anew, the SeekHead
// pointing to the new place (an entry added when there was none, in the SeekHead's own room) and
// the old place made a Void. Every element is made before anything is written, and the file must
// have kept its size and time of change since it was read. Throws `Trouble`: unsupported for
// another format, for an element too large or a change that has no room; malformed for a broken
// file; missing for a track or chapter there is not, or an element the revision needs; busy when
// the file changed meanwhile; and the files' own.
Task<void> revise(Path where, Revision revision, Port<fs::Files> files) {
    where = co_await files->canonical(where);

    const std::optional<fs::Entry> before = co_await files->look(where);

    if (!before) throw Trouble{Kind::missing, "There is no " + where.text() + ".", where.text()};

    if (before->type != fs::Type::file) throw Trouble{Kind::unsupported, "Only a file is revised: " + where.text()};

    fs::File file = co_await files->open(where, fs::Mode::write);
    const Layout layout = co_await layout_of(file, before->size);
    std::vector<Write> writes;
    std::vector<Write> voided;
    std::vector<std::pair<std::uint32_t, std::uint64_t>> moved;
    std::uint64_t end = layout.end;

    const auto place = [&](const Head& head, Bytes made) -> Task<void> {
        const std::uint64_t room = co_await room_of(file, head, layout.end);

        if (std::optional<Bytes> fits = fitted(made, room)) {
            writes.push_back(Write{head.at, std::move(*fits)});

            co_return;
        }

        if (layout.end != layout.size) throw Trouble{Kind::unsupported, "The Segment does not end the file, so nothing can be added after it."};

        moved.emplace_back(head.id, end - layout.data);
        writes.push_back(Write{end, std::move(made)});
        end += writes.back().bytes.size();
        voided.push_back(Write{head.at, void_head(head.length + *head.size)});
    };

    if (revision.title) {
        if (!layout.info) throw Trouble{Kind::missing, "The Matroska file has no Info."};

        const Bytes whole = co_await whole_of(file, *layout.info);
        Bytes made = info_revised(std::span<const std::byte>{whole}.subspan(layout.info->length), *revision.title);
        Task<void> placing = place(*layout.info, std::move(made));

        co_await std::move(placing);
    }

    if (!revision.tracks.empty()) {
        if (!layout.tracks) throw Trouble{Kind::missing, "The Matroska file has no Tracks."};

        const Bytes whole = co_await whole_of(file, *layout.tracks);
        Bytes made = tracks_revised(std::span<const std::byte>{whole}.subspan(layout.tracks->length), revision.tracks);
        Task<void> placing = place(*layout.tracks, std::move(made));

        co_await std::move(placing);
    }

    if (!revision.chapters.empty()) {
        if (!layout.chapters) throw Trouble{Kind::missing, "The Matroska file has no Chapters."};

        const Bytes whole = co_await whole_of(file, *layout.chapters);
        Bytes made = chapters_revised(std::span<const std::byte>{whole}.subspan(layout.chapters->length), revision.chapters);
        Task<void> placing = place(*layout.chapters, std::move(made));

        co_await std::move(placing);
    }

    if (!moved.empty()) {
        if (layout.segment.size) {
            if (end - layout.data > largest(layout.segment.size_length)) throw Trouble{Kind::unsupported, "The Segment's size has no room for what is added."};

            writes.push_back(Write{layout.segment.at + layout.segment.length - layout.segment.size_length, size_bytes(end - layout.data, layout.segment.size_length)});
        }

        std::vector<std::uint32_t> placed;

        for (std::size_t at = layout.heads.size(); at-- > 0;) {
            const Head& head = layout.heads[at];
            const Bytes whole = co_await whole_of(file, head);
            const std::size_t before_placed = placed.size();
            Bytes made = heads_revised(std::span<const std::byte>{whole}.subspan(head.length), moved, at == 0, placed);

            if (placed.size() == before_placed) continue;

            const std::uint64_t room = co_await room_of(file, head, layout.end);
            std::optional<Bytes> fits = fitted(made, room);

            if (!fits) throw Trouble{Kind::unsupported, "The SeekHead has no room for the new places."};

            writes.push_back(Write{head.at, std::move(*fits)});
        }

        const auto pointed = [&placed](const std::pair<std::uint32_t, std::uint64_t>& one) { return std::find(placed.begin(), placed.end(), one.first) != placed.end(); };

        if (!std::all_of(moved.begin(), moved.end(), pointed)) throw Trouble{Kind::unsupported, "The file has no SeekHead to point to what is moved."};
    }

    const std::optional<fs::Entry> now = co_await files->look(where);

    if (!now || now->size != before->size || now->modified != before->modified) throw Trouble{Kind::busy, "The file changed while it was being revised."};

    for (Write& one : writes) co_await file.write(one.at, std::move(one.bytes));

    co_await file.flush();

    for (Write& one : voided) co_await file.write(one.at, std::move(one.bytes));

    co_await file.flush();
}

}
