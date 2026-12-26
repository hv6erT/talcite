#include "archiving.hpp"

#include <algorithm>
#include <ctime>
#include <string>
#include <utility>

#include "tal/trouble.hpp"

#include "deflating.hpp"

// The archives tal writes itself: zip (files deflated, one up to 1 MiB stored when deflate makes it
// no smaller, folders stored, names in UTF-8 with their flag, the time to the second in an extended
// timestamp beside the DOS time, the rights of Unix; ZIP64 where a size, a place or the count needs
// it) and tar in the pax form (ustar headers, with a pax header before one whose name, size or time
// a ustar header cannot hold), plain or through gzip. What a packer gives is held to what it said:
// a member longer or shorter than its size, a name that leads out of the archive and a kind other
// than a file or a folder are refused. The bytes go out in pieces through `Out`, which writes them
// at their place in the file.
namespace tal::archive::archiving {

namespace {

// What is gathered before it is written.
constexpr std::size_t piece = 256 * 1024;

// The largest file of a zip packed whole, and stored when deflate does not make it smaller.
constexpr std::uint64_t small_file = 1024 * 1024;

// The bytes of an archive written into a file in pieces, at their places from its start.
class Out {
public:
    explicit Out(fs::File file) : file_(std::move(file)) {}

    // Where the next byte goes.
    [[nodiscard]] std::uint64_t at() const { return written_ + gathered_.size(); }

    // `bytes` added, written once enough are gathered.
    [[nodiscard]] Task<void> add(std::span<const std::byte> bytes) {
        gathered_.insert(gathered_.end(), bytes.begin(), bytes.end());

        if (gathered_.size() >= piece) co_await flush();
    }

    // What is gathered written.
    [[nodiscard]] Task<void> flush() {
        if (gathered_.empty()) co_return;

        const std::size_t much = gathered_.size();

        co_await file_.write(written_, std::exchange(gathered_, Bytes{}));
        written_ += much;
    }

    // `bytes` written over what stands at `place`, which was written already.
    [[nodiscard]] Task<void> patch(std::uint64_t place, Bytes bytes) {
        co_await flush();
        co_await file_.write(place, std::move(bytes));
    }

    // Everything written and the file flushed.
    [[nodiscard]] Task<void> end() {
        co_await flush();
        co_await file_.flush();
    }

private:
    fs::File file_;
    Bytes gathered_;
    std::uint64_t written_ = 0;
};

// `value` appended in `width` bytes, the lowest first.
void put(Bytes& into, std::uint64_t value, std::size_t width) {
    for (std::size_t one = 0; one < width; ++one) into.push_back(static_cast<std::byte>((value >> (8 * one)) & 0xFF));
}

// `text` appended as it is.
void put_text(Bytes& into, std::string_view text) {
    for (const char one : text) into.push_back(static_cast<std::byte>(one));
}

// The name `one` is written under in an archive: its laid out name (as given when it has none),
// a folder's with "/" at its end. Refused as malformed when there is none, or when it leads out of
// the archive or carries control characters (`laid`).
[[nodiscard]] std::string written_name(const Member& one) {
    std::string made = one.name.empty() ? one.stored : std::string{one.name.stored()};

    while (!made.empty() && made.back() == '/') made.pop_back();

    if (made.empty()) throw Trouble{Kind::malformed, "A member to pack has no name."};

    if (laid(made).unsafe) throw Trouble{Kind::malformed, "A member's name leads out of the archive: " + made + "."};

    if (one.type == fs::Type::folder) made += "/";
    else if (one.type != fs::Type::file) throw Trouble{Kind::unsupported, "Only files and folders are packed: " + made + "."};

    return made;
}

// The seconds since the epoch of `when`, or none when it was not told (the epoch itself).
[[nodiscard]] std::optional<std::int64_t> seconds_of(std::chrono::system_clock::time_point when) {
    if (when.time_since_epoch().count() == 0) return std::nullopt;

    return std::chrono::floor<std::chrono::seconds>(when).time_since_epoch().count();
}

// The DOS date and time of `seconds` (local time, as zip readers take it), within 1980 to 2107;
// the start of 1980 for a time not told.
[[nodiscard]] std::pair<std::uint16_t, std::uint16_t> dos_stamp(std::optional<std::int64_t> seconds) {
    if (!seconds) return {static_cast<std::uint16_t>(1 << 5 | 1), 0};

    const auto plain = static_cast<std::time_t>(*seconds);
    std::tm fields{};

#ifdef _WIN32
    if (localtime_s(&fields, &plain) != 0) return {static_cast<std::uint16_t>(1 << 5 | 1), 0};
#else
    if (localtime_r(&plain, &fields) == nullptr) return {static_cast<std::uint16_t>(1 << 5 | 1), 0};
#endif

    const int year = std::clamp(fields.tm_year + 1900, 1980, 2107);
    const auto date = static_cast<std::uint16_t>((year - 1980) << 9 | (fields.tm_mon + 1) << 5 | fields.tm_mday);
    const auto time = static_cast<std::uint16_t>(fields.tm_hour << 11 | fields.tm_min << 5 | fields.tm_sec / 2);

    return {date, time};
}

// The bytes of the member whose header was written, passed on through `take` as they come and
// counted against its size: refused as malformed when longer or shorter than it said.
template <typename Take>
[[nodiscard]] Task<std::uint64_t> stream_member(Packing& from, const Member& one, const std::string& name, Take take) {
    std::uint64_t given = 0;

    if (one.type != fs::Type::file) co_return 0;

    for (;;) {
        std::optional<Bytes> some = co_await from.more();

        if (!some) break;

        given += some->size();

        if (given > one.size) throw Trouble{Kind::malformed, "A member to pack is longer than it said: " + name + "."};

        co_await take(std::move(*some));
    }

    if (given != one.size) throw Trouble{Kind::malformed, "A member to pack is shorter than it said: " + name + "."};

    co_return given;
}

// What the central directory of a zip tells of one member.
struct Central {
    std::string name;
    std::uint64_t at = 0;
    std::uint64_t size = 0;
    std::uint64_t packed = 0;
    std::uint32_t crc = 0;
    std::uint16_t method = 0;
    std::uint16_t date = 0;
    std::uint16_t time = 0;
    std::optional<std::int64_t> seconds;
    std::uint32_t mode = 0;
    bool folder = false;
};

// Whether a number does not fit the 32 bits of zip's fixed fields (their full value tells that
// ZIP64 holds it).
[[nodiscard]] bool wide(std::uint64_t value) { return value >= 0xFFFFFFFF; }

// The extended timestamp of `seconds` (tag 0x5455, the time of the change), when it fits its 32
// bits.
void put_stamp(Bytes& into, std::optional<std::int64_t> seconds) {
    if (!seconds || *seconds < 0 || *seconds > 0xFFFFFFFF) return;

    put(into, 0x5455, 2);
    put(into, 5, 2);
    put(into, 1, 1);
    put(into, static_cast<std::uint64_t>(*seconds), 4);
}

// The header block of tar for `name` of `size` bytes, of the kind `type` ('0' a file, '5' a folder,
// 'x' a pax header), with `mode` and `seconds`, its checksum filled in; the name cut to its first
// 100 bytes (a longer one, or one beyond ASCII, goes in a pax header before it).
[[nodiscard]] Bytes tar_header(std::string_view name, std::uint64_t size, char type, std::uint32_t mode, std::int64_t seconds) {
    Bytes made(512, std::byte{0});

    const auto field = [&made](std::size_t at, std::size_t width, std::uint64_t value) {
        std::string digits(width - 1, '0');

        for (std::size_t place = width - 1; place-- > 0 && value > 0; value /= 8) digits[place] = static_cast<char>('0' + value % 8);

        for (std::size_t one = 0; one < digits.size(); ++one) made[at + one] = static_cast<std::byte>(digits[one]);
    };

    const std::string_view cut = name.substr(0, std::min<std::size_t>(name.size(), 100));

    for (std::size_t one = 0; one < cut.size(); ++one) made[one] = static_cast<std::byte>(cut[one]);

    field(100, 8, mode);
    field(108, 8, 0);
    field(116, 8, 0);
    field(124, 12, std::min<std::uint64_t>(size, 077777777777));
    field(136, 12, static_cast<std::uint64_t>(std::clamp<std::int64_t>(seconds, 0, 077777777777)));
    made[156] = static_cast<std::byte>(type);

    const std::string_view magic{"ustar\0" "00", 8};

    for (std::size_t one = 0; one < magic.size(); ++one) made[257 + one] = static_cast<std::byte>(magic[one]);

    for (std::size_t one = 148; one < 156; ++one) made[one] = static_cast<std::byte>(' ');

    std::uint64_t sum = 0;

    for (const std::byte one : made) sum += std::to_integer<std::uint64_t>(one);

    field(148, 7, sum);

    return made;
}

// The pax record "key=value", with its length before it (which counts itself).
[[nodiscard]] std::string pax_record(std::string_view key, std::string_view value) {
    const std::size_t body = key.size() + value.size() + 3;
    std::size_t length = body + std::to_string(body).size();

    if (std::to_string(length).size() != std::to_string(body).size()) ++length;

    return std::to_string(length) + " " + std::string{key} + "=" + std::string{value} + "\n";
}

// Whether `text` is all printable ASCII, as a ustar name must be for every reader.
[[nodiscard]] bool plain_ascii(std::string_view text) {
    return std::all_of(text.begin(), text.end(), [](char one) { return static_cast<unsigned char>(one) >= 0x20 && static_cast<unsigned char>(one) < 0x7F; });
}

}

// A zip written into `into` from what `from` gives. A file up to 1 MiB is packed whole and stored
// when deflate does not make it smaller. A larger one is deflated as it comes: its local header is
// written with its sizes and CRC to come and filled in once the member is written (the file is
// written at its places, so no data descriptors are needed); a file that may pass 4 GiB packed
// takes a ZIP64 field from the start.
Task<void> zip_written(fs::File into, Packing& from) {
    Out out{std::move(into)};
    std::vector<Central> central;

    for (;;) {
        std::optional<Member> one = co_await from.next();

        if (!one) break;

        const std::string name = written_name(*one);

        if (name.size() > 0xFFFF) throw Trouble{Kind::malformed, "A member's name is too long for a zip: " + name + "."};

        if (central.size() >= members_most) throw Trouble{Kind::malformed, "Too many members for an archive."};

        Central made;

        made.name = name;
        made.at = out.at();
        made.folder = one->type == fs::Type::folder;
        made.method = made.folder ? 0 : 8;
        made.seconds = seconds_of(one->modified);
        std::tie(made.date, made.time) = dos_stamp(made.seconds);
        made.mode = (made.folder ? 0040000u : 0100000u) | one->rights.value_or(made.folder ? 0755 : 0644);

        // A small file is packed whole first, and stored as it is when deflate would not make it
        // smaller (a few bytes of text, a picture packed already); its header is then written
        // whole.
        std::optional<Bytes> whole;

        // A "mimetype" that comes first is the mark of an EPUB or an OpenDocument: stored as it is,
        // with nothing between its name and its bytes, so that its place in the file tells the kind.
        const bool mark = central.empty() && !made.folder && name == "mimetype";

        if (!made.folder && one->size <= small_file) {
            Bytes given;

            made.size = co_await stream_member(from, *one, name, [&given](Bytes some) -> Task<void> {
                given.insert(given.end(), some.begin(), some.end());

                co_return;
            });

            deflating::Deflater deflater;
            Bytes packed = deflater.feed(given);
            const Bytes rest = deflater.finish();

            packed.insert(packed.end(), rest.begin(), rest.end());
            made.crc = inflating::crc32(0, given);
            made.method = !mark && packed.size() < given.size() ? 8 : 0;
            made.packed = made.method == 8 ? packed.size() : given.size();
            whole = made.method == 8 ? std::move(packed) : std::move(given);
        }

        // Deflate makes at most a few bytes more of a block it cannot pack; a file near 4 GiB
        // takes the ZIP64 field from the start, its local sizes then in it.
        const bool large = !made.folder && one->size >= 0xFFFFFFFF - 0x100000;
        Bytes header;

        put(header, 0x04034b50, 4);
        put(header, large ? 45 : 20, 2);
        put(header, 0x0800, 2);
        put(header, made.method, 2);
        put(header, made.time, 2);
        put(header, made.date, 2);
        put(header, made.crc, 4);
        put(header, large ? 0xFFFFFFFF : made.packed, 4);
        put(header, large ? 0xFFFFFFFF : made.size, 4);
        put(header, name.size(), 2);

        Bytes extra;

        if (!mark) put_stamp(extra, made.seconds);

        std::size_t wide_at = 0;

        if (large) {
            wide_at = 30 + name.size() + extra.size() + 4;
            put(extra, 0x0001, 2);
            put(extra, 16, 2);
            put(extra, 0, 8);
            put(extra, 0, 8);
        }

        put(header, extra.size(), 2);
        put_text(header, name);
        header.insert(header.end(), extra.begin(), extra.end());
        co_await out.add(header);

        if (whole) {
            co_await out.add(*whole);
            central.push_back(std::move(made));

            continue;
        }

        const std::uint64_t data_at = out.at();
        deflating::Deflater deflater;
        std::uint32_t crc = 0;

        made.size = co_await stream_member(from, *one, name, [&out, &deflater, &crc](Bytes some) -> Task<void> {
            crc = inflating::crc32(crc, some);

            co_await out.add(deflater.feed(some));
        });

        if (!made.folder) co_await out.add(deflater.finish());

        made.crc = crc;
        made.packed = out.at() - data_at;

        if (!large && (wide(made.packed) || wide(made.size))) throw Trouble{Kind::unsupported, "A member grew past 4 GiB packed: " + name + "."};

        Bytes filled;

        put(filled, made.crc, 4);
        put(filled, large ? 0xFFFFFFFF : made.packed, 4);
        put(filled, large ? 0xFFFFFFFF : made.size, 4);
        co_await out.patch(made.at + 14, std::move(filled));

        if (large) {
            Bytes sizes;

            put(sizes, made.size, 8);
            put(sizes, made.packed, 8);
            co_await out.patch(made.at + wide_at, std::move(sizes));
        }

        central.push_back(std::move(made));
    }

    const std::uint64_t directory_at = out.at();

    for (const Central& one : central) {
        const bool far = wide(one.size) || wide(one.packed) || wide(one.at);
        Bytes extra;

        put_stamp(extra, one.seconds);

        if (far) {
            Bytes values;

            if (wide(one.size)) put(values, one.size, 8);

            if (wide(one.packed)) put(values, one.packed, 8);

            if (wide(one.at)) put(values, one.at, 8);

            put(extra, 0x0001, 2);
            put(extra, values.size(), 2);
            extra.insert(extra.end(), values.begin(), values.end());
        }

        Bytes entry;

        put(entry, 0x02014b50, 4);
        put(entry, 3 << 8 | (far ? 45 : 20), 2);
        put(entry, far ? 45 : 20, 2);
        put(entry, 0x0800, 2);
        put(entry, one.method, 2);
        put(entry, one.time, 2);
        put(entry, one.date, 2);
        put(entry, one.crc, 4);
        put(entry, wide(one.packed) ? 0xFFFFFFFF : one.packed, 4);
        put(entry, wide(one.size) ? 0xFFFFFFFF : one.size, 4);
        put(entry, one.name.size(), 2);
        put(entry, extra.size(), 2);
        put(entry, 0, 2);
        put(entry, 0, 2);
        put(entry, 0, 2);
        put(entry, static_cast<std::uint64_t>(one.mode) << 16 | (one.folder ? 0x10 : 0), 4);
        put(entry, wide(one.at) ? 0xFFFFFFFF : one.at, 4);
        put_text(entry, one.name);
        entry.insert(entry.end(), extra.begin(), extra.end());
        co_await out.add(entry);
    }

    const std::uint64_t directory_size = out.at() - directory_at;
    const bool many = central.size() >= 0xFFFF || wide(directory_at) || wide(directory_size);
    Bytes end;

    if (many) {
        const std::uint64_t record_at = out.at();

        put(end, 0x06064b50, 4);
        put(end, 44, 8);
        put(end, 3 << 8 | 45, 2);
        put(end, 45, 2);
        put(end, 0, 4);
        put(end, 0, 4);
        put(end, central.size(), 8);
        put(end, central.size(), 8);
        put(end, directory_size, 8);
        put(end, directory_at, 8);
        put(end, 0x07064b50, 4);
        put(end, 0, 4);
        put(end, record_at, 8);
        put(end, 1, 4);
    }

    put(end, 0x06054b50, 4);
    put(end, 0, 2);
    put(end, 0, 2);
    put(end, many ? 0xFFFF : central.size(), 2);
    put(end, many ? 0xFFFF : central.size(), 2);
    put(end, many ? 0xFFFFFFFF : directory_size, 4);
    put(end, many ? 0xFFFFFFFF : directory_at, 4);
    put(end, 0, 2);
    co_await out.add(end);
    co_await out.end();
}

// A tar in the pax form written into `into` from what `from` gives, through gzip when `gzip`: a
// ustar header for each member, after a pax header for a name over 100 bytes or beyond ASCII, a
// size over 8 GiB or a time before 1970 or past 2242; the data in blocks of 512 bytes, the end
// two blocks of zeros. Through gzip, the whole goes into one deflate stream with the CRC-32 and the
// length at its end.
Task<void> tar_written(fs::File into, Packing& from, bool gzip) {
    Out out{std::move(into)};
    std::optional<deflating::Deflater> deflater;
    std::uint32_t crc = 0;
    std::uint64_t length = 0;
    std::size_t count = 0;

    if (gzip) {
        deflater.emplace();
        co_await out.add(Bytes{std::byte{0x1f}, std::byte{0x8b}, std::byte{8}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0xFF}});
    }

    const auto add = [&out, &deflater, &crc, &length](std::span<const std::byte> bytes) -> Task<void> {
        length += bytes.size();

        if (!deflater) {
            co_await out.add(bytes);

            co_return;
        }

        crc = inflating::crc32(crc, bytes);

        co_await out.add(deflater->feed(bytes));
    };

    for (;;) {
        std::optional<Member> one = co_await from.next();

        if (!one) break;

        if (++count > members_most) throw Trouble{Kind::malformed, "Too many members for an archive."};

        const std::string name = written_name(*one);
        const bool folder = one->type == fs::Type::folder;
        const std::uint64_t size = folder ? 0 : one->size;
        const std::int64_t seconds = seconds_of(one->modified).value_or(0);
        const std::uint32_t mode = one->rights.value_or(folder ? 0755 : 0644);
        std::string records;

        if (name.size() > 100 || !plain_ascii(name)) records += pax_record("path", name);

        if (size > 077777777777) records += pax_record("size", std::to_string(size));

        if (seconds < 0 || seconds > 077777777777) records += pax_record("mtime", std::to_string(seconds));

        if (!records.empty()) {
            Bytes pax = tar_header("PaxHeader", records.size(), 'x', 0644, std::clamp<std::int64_t>(seconds, 0, 077777777777));

            put_text(pax, records);
            pax.resize((pax.size() + 511) / 512 * 512, std::byte{0});
            co_await add(pax);
        }

        co_await add(tar_header(plain_ascii(name) ? name : std::string{"member"}, size, folder ? '5' : '0', mode, seconds));

        const std::uint64_t given = co_await stream_member(from, *one, name, [&add](Bytes some) -> Task<void> { co_await add(some); });

        co_await add(Bytes((512 - given % 512) % 512, std::byte{0}));
    }

    co_await add(Bytes(1024, std::byte{0}));

    if (deflater) {
        Bytes trailer = deflater->finish();

        put(trailer, crc, 4);
        put(trailer, length & 0xFFFFFFFF, 4);
        co_await out.add(trailer);
    }

    co_await out.end();
}

}
