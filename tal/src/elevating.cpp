#include "elevating.hpp"

#include <chrono>
#include <string>
#include <string_view>
#include <utility>

#include "framing.hpp"

// The protocol between a program and its helper with the rights of an administrator (tal-elevated,
// `fs::Elevation`), version 2: frames of `framing`, one request and its answer under one number.
// The helper greets first with the version and the token it was started with; then each request
// (make, move, copy, remove, change, link, write, look, walk, measure, trash) is answered by done,
// failed (the kind, the sentence, the path and the system's code of the trouble), an entry, entries
// or a volume, a copy or a move telling how far it came (progress) on the way. A file is opened
// (open, answered by the number it goes by from then on: opened) and then read, filled, sized,
// flushed and shut by that number, a piece of at most `portion` bytes at a time. The program may
// cancel a request, or hold and release it. Everything is read as the words of a stranger: a path
// that is not absolute, a sort, kind, mode or conflict the protocol does not name, a frame longer
// or shorter than what it says are refused.
namespace tal::elevating {

namespace {

// Who breaks the protocol when an answer is wrong.
constexpr std::string_view helper_said = "The helper";

// Who breaks the protocol when a request is wrong.
constexpr std::string_view program_said = "The program";


// `when` as nanoseconds since the epoch, in eight bytes.
void put_time(framing::Writing& into, std::chrono::system_clock::time_point when) {
    into.u64(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(when.time_since_epoch()).count()));
}

// The time of eight bytes of nanoseconds since the epoch.
[[nodiscard]] std::chrono::system_clock::time_point time_of(framing::Reading& from) {
    const auto nanoseconds = static_cast<std::int64_t>(from.u64());

    return std::chrono::system_clock::time_point{std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::nanoseconds{nanoseconds})};
}

// The path of a text, absolute or empty. Throws `Trouble` malformed for one relative.
[[nodiscard]] Path path_of(framing::Reading& from) {
    std::string said = from.text();

    if (said.empty()) return {};

    Path made{std::move(said)};

    if (!made.absolute()) throw Trouble{Kind::malformed, std::string{from.speaker()} + " broke the protocol: a path that is not absolute."};

    return made;
}

// The attributes in one byte, a bit each.
[[nodiscard]] std::uint8_t bits_of(const fs::Attributes& one) {
    return static_cast<std::uint8_t>((one.hidden ? 1U : 0U) | (one.readonly ? 2U : 0U) | (one.system ? 4U : 0U) | (one.executable ? 8U : 0U));
}

// The attributes of one byte. Throws `Trouble` malformed for a bit the protocol does not name.
[[nodiscard]] fs::Attributes attributes_of(std::uint8_t bits, std::string_view speaker) {
    if ((bits & ~15U) != 0) throw Trouble{Kind::malformed, std::string{speaker} + " broke the protocol: an attribute of no name."};

    fs::Attributes made;

    made.hidden = (bits & 1U) != 0;
    made.readonly = (bits & 2U) != 0;
    made.system = (bits & 4U) != 0;
    made.executable = (bits & 8U) != 0;

    return made;
}

// A yes or no of one byte. Throws `Trouble` malformed for another value.
[[nodiscard]] bool flag_of(framing::Reading& from) {
    const std::uint8_t made = from.u8();

    if (made > 1) throw Trouble{Kind::malformed, std::string{from.speaker()} + " broke the protocol: a yes or no of another value."};

    return made == 1;
}

// The conflict of one byte. Throws `Trouble` malformed for one the protocol does not name.
[[nodiscard]] fs::Conflict conflict_of(std::uint8_t one, std::string_view speaker) {
    if (one > static_cast<std::uint8_t>(fs::Conflict::rename)) throw Trouble{Kind::malformed, std::string{speaker} + " broke the protocol: a conflict of no name."};

    return static_cast<fs::Conflict>(one);
}

// The type of one byte. Throws `Trouble` malformed for one the protocol does not name.
[[nodiscard]] fs::Type type_of(std::uint8_t one, std::string_view speaker) {
    if (one > static_cast<std::uint8_t>(fs::Type::other)) throw Trouble{Kind::malformed, std::string{speaker} + " broke the protocol: a type of no name."};

    return static_cast<fs::Type>(one);
}

// The bytes that come next, after how many they are. Throws `Trouble` malformed for more than the
// frame holds.
[[nodiscard]] Bytes bytes_of(framing::Reading& from) {
    const std::uint64_t much = from.u64();

    if (much > widest) throw Trouble{Kind::malformed, std::string{from.speaker()} + " broke the protocol: bytes longer than the frame."};

    const std::span<const std::byte> bytes = from.bytes(static_cast<std::size_t>(much));

    return Bytes{bytes.begin(), bytes.end()};
}

// Writes the entry `one`.
void put_entry(framing::Writing& into, const fs::Entry& one) {
    into.text(one.where.text()).u8(static_cast<std::uint8_t>(one.type)).u8(static_cast<std::uint8_t>(one.reach));
    into.u8(one.target ? 1 : 0).text(one.target ? one.target->text() : std::string{});
    into.u64(one.size);
    put_time(into, one.modified);
    into.u8(one.created ? 1 : 0);
    put_time(into, one.created.value_or(std::chrono::system_clock::time_point{}));
    into.u8(bits_of(one.attributes)).u8(one.rights ? 1 : 0).u32(one.rights.value_or(0));
}

// The next entry.
[[nodiscard]] fs::Entry taken_entry(framing::Reading& from) {
    fs::Entry made;

    made.where = path_of(from);
    made.type = type_of(from.u8(), from.speaker());
    made.reach = type_of(from.u8(), from.speaker());

    const bool targeted = flag_of(from);
    std::string target = from.text();

    if (targeted) made.target = Path{std::move(target)};

    made.size = from.u64();
    made.modified = time_of(from);

    const bool born = flag_of(from);
    const std::chrono::system_clock::time_point created = time_of(from);

    if (born) made.created = created;

    made.attributes = attributes_of(from.u8(), from.speaker());

    const bool righted = flag_of(from);
    const std::uint32_t rights = from.u32();

    if (rights > 07777) throw Trouble{Kind::malformed, std::string{from.speaker()} + " broke the protocol: rights out of their range."};

    if (righted) made.rights = static_cast<std::uint16_t>(rights);

    return made;
}

}

// Whether `sort` is a request of the program, answered by the helper.
bool asks(Sort sort) {
    switch (sort) {
        case Sort::make:
        case Sort::move:
        case Sort::copy:
        case Sort::remove:
        case Sort::change:
        case Sort::link:
        case Sort::write:
        case Sort::look:
        case Sort::walk:
        case Sort::measure:
        case Sort::open:
        case Sort::trash: return true;
        default: return asks_of_open(sort);
    }
}

// Whether `sort` is a request about a file opened before, by its number.
bool asks_of_open(Sort sort) { return sort == Sort::read || sort == Sort::fill || sort == Sort::size || sort == Sort::flush || sort == Sort::shut; }

// The payload of the hello `hello`.
Bytes greeted(const Hello& hello) { return framing::Writing{}.u32(hello.version).text(hello.token).done(); }

// The hello in `payload`. Throws `Trouble` malformed for one of another shape.
Hello greeting(std::span<const std::byte> payload) {
    framing::Reading from{payload, helper_said};
    Hello made;

    made.version = from.u32();
    made.token = from.text();
    from.check_ended();

    return made;
}

// The payload of the request `request` of the sort `sort`: the paths, then what the sort needs (a
// copy or a move whether it begins held); of one about an open file its number, and where and how
// much to read, or where to put what bytes.
Bytes asked(Sort sort, const Request& request) {
    framing::Writing made;

    if (asks_of_open(sort)) {
        made.u64(request.file);

        if (sort == Sort::read) made.u64(request.at).u64(request.most);

        if (sort == Sort::fill) made.u64(request.at).u64(request.bytes.size()).bytes(request.bytes);

        return made.done();
    }

    made.text(request.first.text()).text(request.second.text());

    switch (sort) {
        case Sort::move:
        case Sort::copy: made.u8(static_cast<std::uint8_t>(request.conflict)).u8(request.held ? 1 : 0); break;
        case Sort::remove: made.u8(request.deep ? 1 : 0); break;
        case Sort::open: made.u8(static_cast<std::uint8_t>(request.mode)); break;
        case Sort::change: {
            const fs::Changing& one = request.changing;

            made.u8(one.attributes ? 1 : 0).u8(bits_of(one.attributes.value_or(fs::Attributes{})));
            made.u8(one.modified ? 1 : 0);
            put_time(made, one.modified.value_or(std::chrono::system_clock::time_point{}));
            made.u8(one.rights ? 1 : 0).u32(one.rights.value_or(0));

            break;
        }
        case Sort::write: {
            const fs::Writing& one = request.writing;

            made.u8(static_cast<std::uint8_t>(one.conflict)).u8(one.atomic ? 1 : 0).u8(one.rights ? 1 : 0).u32(one.rights.value_or(0));
            made.u64(request.bytes.size()).bytes(request.bytes);

            break;
        }
        default: break;
    }

    return made.done();
}

// The request of the sort `sort` in `payload`. Throws `Trouble` malformed for one of another shape,
// or for a sort that is no request.
Request request_of(Sort sort, std::span<const std::byte> payload) {
    if (!asks(sort)) throw Trouble{Kind::malformed, std::string{program_said} + " broke the protocol: a request of no name."};

    framing::Reading from{payload, program_said};
    Request made;

    if (asks_of_open(sort)) {
        made.file = from.u64();

        if (sort == Sort::read || sort == Sort::fill) made.at = from.u64();

        if (sort == Sort::read) made.most = from.u64();

        if (made.most > portion) throw Trouble{Kind::malformed, std::string{from.speaker()} + " broke the protocol: more to read than a piece."};

        if (sort == Sort::fill) made.bytes = bytes_of(from);

        from.check_ended();

        return made;
    }

    made.first = path_of(from);
    made.second = path_of(from);

    if (made.first.empty()) throw Trouble{Kind::malformed, std::string{from.speaker()} + " broke the protocol: a request with no path."};

    switch (sort) {
        case Sort::move:
        case Sort::copy:
            made.conflict = conflict_of(from.u8(), from.speaker());
            made.held = flag_of(from);

            break;
        case Sort::remove: made.deep = flag_of(from); break;
        case Sort::open: {
            const std::uint8_t mode = from.u8();

            if (mode > static_cast<std::uint8_t>(fs::Mode::append)) throw Trouble{Kind::malformed, std::string{from.speaker()} + " broke the protocol: a mode of no name."};

            made.mode = static_cast<fs::Mode>(mode);

            break;
        }
        case Sort::change: {
            const bool attributed = flag_of(from);
            const fs::Attributes attributes = attributes_of(from.u8(), from.speaker());
            const bool dated = flag_of(from);
            const std::chrono::system_clock::time_point modified = time_of(from);
            const bool righted = flag_of(from);
            const std::uint32_t rights = from.u32();

            if (rights > 07777) throw Trouble{Kind::malformed, std::string{from.speaker()} + " broke the protocol: rights out of their range."};

            if (attributed) made.changing.attributes = attributes;

            if (dated) made.changing.modified = modified;

            if (righted) made.changing.rights = static_cast<std::uint16_t>(rights);

            break;
        }
        case Sort::write: {
            made.writing.conflict = conflict_of(from.u8(), from.speaker());
            made.writing.atomic = flag_of(from);

            const bool righted = flag_of(from);
            const std::uint32_t rights = from.u32();

            if (rights > 07777) throw Trouble{Kind::malformed, std::string{from.speaker()} + " broke the protocol: rights out of their range."};

            if (righted) made.writing.rights = static_cast<std::uint16_t>(rights);

            made.bytes = bytes_of(from);

            break;
        }
        default: break;
    }

    if ((sort == Sort::move || sort == Sort::copy || sort == Sort::link) && made.second.empty()) throw Trouble{Kind::malformed, std::string{from.speaker()} + " broke the protocol: a request with one path for two."};

    from.check_ended();

    return made;
}

// The payload of a failed frame for `trouble`: its kind, sentence, path and the system's code.
Bytes failed_with(const Trouble& trouble) {
    return framing::Writing{}.u8(static_cast<std::uint8_t>(trouble.kind())).text(trouble.what()).text(trouble.where()).u32(static_cast<std::uint32_t>(trouble.code())).done();
}

// The trouble out of the payload of a failed frame. Throws `Trouble` malformed for one of another
// shape or of a kind tal does not know.
Trouble failure(std::span<const std::byte> payload) {
    framing::Reading from{payload, helper_said};
    const std::uint8_t kind = from.u8();
    std::string said = from.text();
    std::string where = from.text();
    const std::uint32_t code = from.u32();

    from.check_ended();

    if (kind > static_cast<std::uint8_t>(Kind::other)) throw Trouble{Kind::malformed, std::string{helper_said} + " broke the protocol: a trouble of no kind."};

    return Trouble{static_cast<Kind>(kind), std::move(said), std::move(where), static_cast<int>(code)};
}

// The payload of a progress frame.
Bytes advanced(const Advance& advance) { return framing::Writing{}.u64(advance.done).u64(advance.total).done(); }

// The progress in `payload`.
Advance advance_of(std::span<const std::byte> payload) {
    framing::Reading from{payload, helper_said};
    Advance made;

    made.done = from.u64();
    made.total = from.u64();
    from.check_ended();

    return made;
}

// The payload of an entry frame: whether there is one, then the entry.
Bytes entry_said(const std::optional<fs::Entry>& entry) {
    framing::Writing made;

    made.u8(entry ? 1 : 0);

    if (entry) put_entry(made, *entry);

    return made.done();
}

// The entry in `payload`, or none.
std::optional<fs::Entry> entry_of(std::span<const std::byte> payload) {
    framing::Reading from{payload, helper_said};
    std::optional<fs::Entry> made;

    if (flag_of(from)) made = taken_entry(from);

    from.check_ended();

    return made;
}

// The payload of an entries frame: how many, then each.
Bytes entries_said(const std::vector<fs::Entry>& entries) {
    framing::Writing made;

    made.u64(entries.size());

    for (const fs::Entry& one : entries) put_entry(made, one);

    return made.done();
}

// The entries in `payload`. Throws `Trouble` malformed for more than the frame can hold.
std::vector<fs::Entry> entries_of(std::span<const std::byte> payload) {
    framing::Reading from{payload, helper_said};
    const std::uint64_t much = from.u64();

    if (much > payload.size()) throw Trouble{Kind::malformed, std::string{from.speaker()} + " broke the protocol: more entries than the frame holds."};

    std::vector<fs::Entry> made;

    made.reserve(static_cast<std::size_t>(much));

    for (std::uint64_t one = 0; one < much; ++one) made.push_back(taken_entry(from));

    from.check_ended();

    return made;
}

// The payload of a frame that says a number: an opened file's, or its size.
Bytes number_said(std::uint64_t number) { return framing::Writing{}.u64(number).done(); }

// The number in `payload`.
std::uint64_t number_of(std::span<const std::byte> payload) {
    framing::Reading from{payload, helper_said};
    const std::uint64_t made = from.u64();

    from.check_ended();

    return made;
}

// The payload of a piece of a file.
Bytes piece_said(std::span<const std::byte> piece) { return framing::Writing{}.u64(piece.size()).bytes(piece).done(); }

// The piece of a file in `payload`.
Bytes piece_of(std::span<const std::byte> payload) {
    framing::Reading from{payload, helper_said};
    Bytes made = bytes_of(from);

    from.check_ended();

    return made;
}

// The payload of a volume frame.
Bytes volume_said(const fs::Volume& volume) {
    framing::Writing made;

    made.text(volume.where.text()).text(volume.source).text(volume.label).text(volume.format);
    made.u8(volume.remote ? 1 : 0).u8(volume.removable ? 1 : 0).u64(volume.total).u64(volume.free);
    made.u8(volume.ejectable ? 1 : 0).u8(volume.readonly ? 1 : 0);

    return made.done();
}

// The volume in `payload`.
fs::Volume volume_of(std::span<const std::byte> payload) {
    framing::Reading from{payload, helper_said};
    fs::Volume made;

    made.where = path_of(from);
    made.source = from.text();
    made.label = from.text();
    made.format = from.text();
    made.remote = flag_of(from);
    made.removable = flag_of(from);
    made.total = from.u64();
    made.free = from.u64();
    made.ejectable = flag_of(from);
    made.readonly = flag_of(from);
    from.check_ended();

    return made;
}

}
