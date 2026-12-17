#include "tal/meta.hpp"

#include <algorithm>
#include <cstring>
#include <exception>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "tal/executor.hpp"
#include "tal/text.hpp"
#include "tal/trouble.hpp"

#include "checking.hpp"
#include "tagging.hpp"

// Embedded metadata, ported from talcite-adapters' tags: the readers are our own, in tal-media,
// and run on the pool as coroutines that wait only where they reach into the file (`Walk::need`,
// and the windows the PDF reader reads by itself).
// This file recognizes the container by its magic bytes (never by the file name: a file manager
// looks at other people's disks, where the extension may not match the content) and sets the order
// of the readers, which is the order in the file: ID3v2 at the start (MP3, sometimes FLAC), then
// the container, and APE and ID3v1 at the end. A PDF document is recognized by "%PDF-" among its
// first bytes, where readers look for it, since writers may put junk before it.
//
// Trailing tags are read only for the families in which they occur: MPEG audio, WavPack, Monkey's
// Audio, Musepack. They are not looked for in FLAC, Ogg and MP4: "TAG" in the last 128 bytes of a
// FLAC stream is a coincidence, not a tag.
//
// An unknown file gives an empty description, not a refusal: "I do not know what this is" is an
// answer, not an error. The exception: when an ID3v2 tag stood before the unknown content, its
// fields stay, because the tag was real even though the stream behind it was not recognized.
namespace tal::meta {

namespace {

// A file opened through the port of files, as a reader.
class Opened final : public Reader {
public:
    // A reader of `file`, which it keeps open while it lives.
    explicit Opened(fs::File file) : file_(std::move(file)) {}

    // The size, as the file says it now.
    [[nodiscard]] Task<std::uint64_t> size() override { co_return co_await file_.size(); }

    // Up to `much` bytes from `at`.
    Task<Bytes> read(std::uint64_t at, std::size_t much) override { co_return co_await file_.read(at, much); }

private:
    fs::File file_;
};

// A file opened elsewhere, read through a reference, so that its owner can close it.
class Borrowed final : public Reader {
public:
    // A reader of `file`, which must outlive it.
    explicit Borrowed(const fs::File& file) : file_(file) {}

    // The size, as the file says it now.
    [[nodiscard]] Task<std::uint64_t> size() override { co_return co_await file_.size(); }

    // Up to `much` bytes from `at`.
    Task<Bytes> read(std::uint64_t at, std::size_t much) override { co_return co_await file_.read(at, much); }

private:
    const fs::File& file_;
};

// How many bytes of the file are copied at a time when it is written again.
constexpr std::size_t copied_piece = std::size_t{1} << 20;

// Whether `head` holds the magic bytes at offset `at`.
[[nodiscard]] bool starts(const Bytes& head, std::string_view magic, std::size_t at = 0) {
    return head.size() >= at + magic.size() && std::memcmp(head.data() + at, magic.data(), magic.size()) == 0;
}

// APE and ID3v1 from the end, in file order: first APE, then ID3v1, although they have to be read
// from the back, because only the end of ID3v1 tells where APE ends. Returns the end of the stream
// before the tags. ID3v1 is collected aside, within the budgets of the whole file (`Spent`), and
// the damage of what did not fit in them comes along.
[[nodiscard]] Task<std::uint64_t> trailing(Reader& from, std::uint64_t size, tagging::Gathered& out) {
    Description last;
    tagging::Gathered aside{last, out};
    const std::uint64_t before = co_await tagging::id3v1(from, size, size, aside);
    const std::uint64_t made = co_await tagging::ape(from, size, before, out);

    for (Field& one : last.fields) out.into.fields.push_back(std::move(one));

    if (last.damaged) out.damage();

    co_return made;
}

// Whether `head`, the start of the content after the tags, is a format other than MPEG audio, which
// has no signature of its own: then no frames are sought in it.
[[nodiscard]] bool foreign(const Bytes& head) {
    return starts(head, "\xFF\xD8\xFF") || starts(head, "\x89PNG") || starts(head, "RIFF") || starts(head, "ftyp", 4) || starts(head, "\x1A\x45\xDF\xA3") ||
           starts(head, "%PDF") || starts(head, "wvpk") || starts(head, "MAC ") || starts(head, "MPCK") || starts(head, "MP+") ||
           starts(head, std::string_view{"II*\0", 4}) || starts(head, std::string_view{"MM\0*", 4});
}

// The check of the sound of `from`, by its format: FLAC after the tags before it, Ogg from the
// start, MPEG audio between the tags before and after it; anything else is not supported. The tags
// are read aside only to find where the sound starts and ends.
[[nodiscard]] Task<Check> checking_of(Reader& from, Progress& progress) {
    tagging::Walk walk = co_await tagging::Walk::over(from);
    const std::uint64_t size = walk.size();
    Description aside;
    tagging::Gathered out{aside};

    out.spent->size = size;

    const bool tagged = co_await tagging::id3v2_at(walk);

    (void)co_await tagging::id3v2(walk, out);

    const std::uint64_t audio = co_await tagging::ape_ahead(walk, out);
    const Bytes head = co_await from.read(audio, 12);

    if (!tagged && starts(head, "OggS")) {
        checking::Source source{from, 0, size, progress};

        co_return co_await checking::ogg_checked(source);
    }

    if (!tagged && foreign(head)) co_return Check{};

    const std::uint64_t end = co_await trailing(from, size, out);
    checking::Source source{from, audio, end, progress};

    if (starts(head, "fLaC")) co_return co_await checking::flac_checked(source);

    co_return co_await checking::mpeg_checked(source);
}

// What the sound of `from` is like in the windows `how` asks for (`checking::flac_spectra`), after
// the tags in front and before those at its end. Throws `Trouble`: unsupported for what is not
// FLAC, malformed for FLAC without STREAMINFO.
[[nodiscard]] Task<Spectra> spectra_of(Reader& from, Listening how) {
    tagging::Walk walk = co_await tagging::Walk::over(from);
    const std::uint64_t size = walk.size();
    Description aside;
    tagging::Gathered out{aside};

    out.spent->size = size;
    (void)co_await tagging::id3v2(walk, out);

    const std::uint64_t audio = co_await tagging::ape_ahead(walk, out);
    const Bytes head = co_await from.read(audio, 4);

    if (!starts(head, "fLaC")) throw Trouble{Kind::unsupported, "Only the sound of FLAC is listened to."};

    const std::uint64_t end = co_await trailing(from, size, out);
    Progress progress;
    checking::Source source{from, audio, end, progress};

    co_return co_await checking::flac_spectra(source, std::move(how));
}

// The description with what a file of one sound lacks: it has no list of tracks, so its one stream
// is made from the codec the format names, the properties and what the format told of its sound
// beyond them (`lone`: the bitrate's mode, the encoder). Containers list their tracks themselves
// and name no codec here.
[[nodiscard]] Description completed(Description made, const std::string& codec, Stream lone) {
    if (codec.empty()) return made;

    Stream sound = std::move(lone);

    sound.kind = Stream::Kind::audio;
    sound.codec = codec;
    sound.channels = made.properties.channels;
    sound.rate = made.properties.rate;
    sound.depth = made.properties.depth;
    sound.bitrate = made.properties.bitrate;

    made.streams.push_back(std::move(sound));

    return made;
}

}

// The number of bytes.
Task<std::uint64_t> Held::size() { co_return bytes_.size(); }

// Up to `much` bytes from position `at`: fewer near the end, none past it.
Task<Bytes> Held::read(std::uint64_t at, std::size_t much) {
    if (at >= bytes_.size()) co_return Bytes{};

    const auto from = static_cast<std::size_t>(at);
    const std::size_t taken = std::min(much, bytes_.size() - from);

    co_return Bytes(bytes_.begin() + static_cast<std::ptrdiff_t>(from), bytes_.begin() + static_cast<std::ptrdiff_t>(from + taken));
}

namespace tagging {

namespace {

// Reads into `out` what `from` (`size` long) holds when it is a container known by its magic bytes
// at `audio` (the first of them, `head`) and stands after no ID3v2 tag: Ogg, a picture (JPEG, PNG,
// WebP, TIFF and its raws, HEIF and AVIF), MP4, Matroska, AVI, a sidecar of XMP, an MPEG transport
// stream. Whether it is one of them.
Task<bool> gather_container(Reader& from, std::uint64_t size, std::uint64_t audio, const Bytes& head, Gathered& out) {
    if (starts(head, "OggS")) {
        co_await read_ogg(from, size, out);

        co_return true;
    }

    if (starts(head, "\xFF\xD8\xFF")) {
        co_await read_jpeg(from, size, out);

        co_return true;
    }

    if (starts(head, "\x89PNG\r\n\x1A\n")) {
        co_await read_png(from, size, out);

        co_return true;
    }

    if (starts(head, "RIFF") && starts(head, "WEBP", 8)) {
        co_await read_webp(from, size, out);

        co_return true;
    }

    if ((starts(head, std::string_view{"II*\0", 4}) || starts(head, std::string_view{"MM\0*", 4}) || starts(head, "IIRO") ||
                    starts(head, "IIRS") || starts(head, "MMOR") || starts(head, std::string_view{"IIU\0", 4}))) {
        co_await read_tiff(from, size, out);

        co_return true;
    }

    if (starts(head, "ftyp", 4)) {
        const std::string_view brand = head.size() >= 12 ? std::string_view{reinterpret_cast<const char*>(head.data()) + 8, 4} : std::string_view{};
        const bool avif = brand == "avif" || brand == "avis";

        if (avif || brand == "heic" || brand == "heix" || brand == "heim" || brand == "heis" || brand == "hevc" || brand == "hevx" || brand == "mif1" ||
            brand == "msf1") {
            co_await read_heif(from, size, avif, out);

            co_return true;
        }

        co_await read_mp4(from, size, out);

        co_return true;
    }

    if (starts(head, "\x1A\x45\xDF\xA3")) {
        co_await read_matroska(from, size, out);

        co_return true;
    }

    if (starts(head, "RIFF") && starts(head, "AVI ", 8)) {
        co_await read_avi(from, size, out);

        co_return true;
    }

    const Bytes start = co_await from.read(audio, 1024);

    if (xmp_marked(std::string_view{reinterpret_cast<const char*>(start.data()), start.size()})) {
        co_await read_sidecar(from, size, out);

        co_return true;
    }

    if (head.size() > 4 && (head[0] == std::byte{0x47} || head[4] == std::byte{0x47})) {
        const Bytes opening = co_await from.read(0, 3 * 192);

        for (const std::size_t step : {std::size_t{188}, std::size_t{192}}) {
            if (!transported(opening, step)) continue;

            co_await read_mpegts(from, size, step, out);

            co_return true;
        }
    }

    co_return false;
}

// Reads into `out` the MPEG audio of `from` (`size` long) from `audio`, with the trailing tags,
// which belong to it only when there are frames or an ID3v2 tag stood before (`tagged`). MPEG
// audio has no signature, so we look for frames; the trailing tags mark the end of the stream, so
// they are read first, collected aside and joined only after recognition. The aside picture list
// starts with the pictures already gathered, so that picture numbers from APE continue after those
// from ID3v2.
Task<void> gather_mpeg(Reader& from, std::uint64_t size, std::uint64_t audio, bool tagged, Gathered& out) {
    Description trail;
    Gathered after{trail, out};

    trail.pictures = out.into.pictures;

    const std::uint64_t end = co_await trailing(from, size, after);
    Walk stream{from, size, audio, end};
    const bool heard = co_await mpeg(stream, out);

    if (!heard && !tagged) co_return;

    for (Field& one : trail.fields) out.into.fields.push_back(std::move(one));

    for (std::size_t at = out.into.pictures.size(); at < trail.pictures.size(); ++at) out.into.pictures.push_back(std::move(trail.pictures[at]));

    out.found = out.found || after.found;
    out.refused = out.refused.empty() ? after.refused : out.refused;

    if (trail.damaged) out.damage();
}

}

}

// Reads the whole file into `out`: ID3v2 and a leading APE tag first, then the container recognized
// by its magic bytes, which decides whether the trailing tags are read and where the stream ends;
// a sidecar of XMP by its packet (`gather_container`), MPEG audio last (`gather_mpeg`). Describing
// a file and handing out a picture both go through here. The size of the file sets the budget of
// unpacking (`unpackable`).
Task<void> tagging::gather(Reader& from, Gathered& out) {
    Walk walk = co_await Walk::over(from);
    const std::uint64_t size = walk.size();

    out.spent->size = size;

    const bool tagged = co_await id3v2_at(walk);
    std::uint64_t audio = co_await id3v2(walk, out);

    if (out.done()) co_return;

    audio = co_await ape_ahead(walk, out);

    if (out.done()) co_return;

    const Bytes head = co_await from.read(audio, 12);

    if (starts(head, "fLaC")) {
        Walk stream{from, size, audio, size};

        co_await read_flac(stream, out);

        co_return;
    }

    if (!tagged && co_await gather_container(from, size, audio, head, out)) co_return;

    if (starts(head, "wvpk")) {
        const std::uint64_t end = co_await trailing(from, size, out);
        Walk stream{from, size, audio, end};

        co_await read_wavpack(stream, out);

        co_return;
    }

    if (starts(head, "MAC ")) {
        out.into.type = "audio/x-ape";
        out.codec = "ape";
        (void)co_await trailing(from, size, out);

        co_return;
    }

    if (starts(head, "MPCK") || starts(head, "MP+")) {
        out.into.type = "audio/x-musepack";
        out.codec = "musepack";
        (void)co_await trailing(from, size, out);

        co_return;
    }

    if (!tagged) {
        const bool document = co_await pdf_at(from, size);

        if (document) {
            co_await read_pdf(from, size, out);

            co_return;
        }
    }

    co_await gather_mpeg(from, size, audio, tagged, out);
}

// The description of what `from` holds, read on the pool. Never refuses what it reads: an unknown
// or damaged file still gives a description, possibly empty or marked `damaged`; the reader's own
// trouble (a file that cannot be read) passes on.
Task<Description> described(Reader& from) {
    Executor& back = co_await detail::Here{};
    Description made;
    std::string codec;
    Stream lone;
    std::exception_ptr failed;

    co_await to(pool());

    try {
        tagging::Gathered out{made};

        co_await tagging::gather(from, out);

        codec = out.codec;
        lone = std::move(out.lone);
    } catch (...) {
        failed = std::current_exception();
    }

    co_await to(back);

    if (failed) std::rethrow_exception(failed);

    co_return completed(std::move(made), codec, std::move(lone));
}

// The description of the file `where`, opened through `files`.
Task<Description> described(Path where, Port<fs::Files> files) {
    fs::File file = co_await files->open(where);
    Opened from{std::move(file)};
    Description made = co_await described(from);

    co_return made;
}

// The bytes of picture number `which`, counted as in the description's list of pictures, read on
// the pool. Throws `Trouble`: missing when there is no such picture, full for a picture over the
// limit, and the reader's own.
Task<Bytes> pictured(Reader& from, std::size_t which) {
    Executor& back = co_await detail::Here{};
    Description seen;
    Bytes made;
    std::string refused;
    bool found = false;
    std::exception_ptr failed;

    co_await to(pool());

    try {
        tagging::Gathered out{seen, which, &made};

        co_await tagging::gather(from, out);

        refused = out.refused;
        found = out.found;
    } catch (...) {
        failed = std::current_exception();
    }

    co_await to(back);

    if (failed) std::rethrow_exception(failed);

    if (!refused.empty()) throw Trouble{Kind::full, refused};

    if (!found) throw Trouble{Kind::missing, "There is no such picture."};

    co_return made;
}

// The bytes of picture number `which` of the file `where`, opened through `files`.
Task<Bytes> pictured(Path where, std::size_t which, Port<fs::Files> files) {
    fs::File file = co_await files->open(where);
    Opened from{std::move(file)};
    Bytes made = co_await pictured(from, which);

    co_return made;
}

// The check of the sound of `from` read whole, on the pool, `progress` counting the bytes read: the
// verdict, the frames and the damage, the samples, and for FLAC the MD5 and the loudness. A file
// that is not FLAC, Ogg or MPEG audio is not supported. The reader's own trouble passes on, and so
// does the cancellation of the task.
Task<Check> checked(Reader& from, Progress& progress) {
    Executor& back = co_await detail::Here{};
    Check made;
    std::exception_ptr failed;

    co_await to(pool());

    try {
        made = co_await checking_of(from, progress);
    } catch (...) {
        failed = std::current_exception();
    }

    co_await to(back);

    if (failed) std::rethrow_exception(failed);

    co_return made;
}

// What the sound of `from` is like in the windows `how` asks for (`spectra_of`), on the pool: the
// power of the bins of each run of `how.size` samples in dB, and the bits the samples use. The
// reader's own trouble passes on, and so does the cancellation of the task.
Task<Spectra> spectra(Reader& from, Listening how) {
    Executor& back = co_await detail::Here{};
    Spectra made;
    std::exception_ptr failed;

    co_await to(pool());

    try {
        made = co_await spectra_of(from, std::move(how));
    } catch (...) {
        failed = std::current_exception();
    }

    co_await to(back);

    if (failed) std::rethrow_exception(failed);

    co_return made;
}

// What the sound of the file `where`, opened through `files`, is like (`spectra`).
Task<Spectra> spectra(Path where, Listening how, Port<fs::Files> files) {
    fs::File file = co_await files->open(where);
    Opened from{std::move(file)};
    Spectra made = co_await spectra(from, std::move(how));

    co_return made;
}

// The check of the sound of the file `where`, opened through `files`.
Task<Check> checked(Path where, Progress& progress, Port<fs::Files> files) {
    fs::File file = co_await files->open(where);
    Opened from{std::move(file)};
    Check made = co_await checked(from, progress);

    co_return made;
}

// Writes the edit and the changes into the file `where` (JPEG, PNG, WebP or a sidecar of XMP, an
// empty .xmp getting a new packet), through `files`: a link is followed to the file it leads to,
// which is written; the new file is written beside that one under a hidden name, the pieces the
// plan keeps copied from the file, the rest written anew; then, when the file has kept its size
// and its time of change, the new one takes its rights and its place. What goes wrong on the way removes the new file and leaves the old one as it was.
// Throws `Trouble`: the plan's (unsupported, malformed), unsupported for what is not a file, busy
// when the file changed meanwhile, and the files' own.
Task<void> write_edit(Path where, Edit edit, std::vector<Change> changes, Port<fs::Files> files) {
    where = co_await files->canonical(where);

    const std::optional<fs::Entry> before = co_await files->look(where);

    if (!before) throw Trouble{Kind::missing, "There is no " + where.text() + ".", where.text()};

    if (before->type != fs::Type::file) throw Trouble{Kind::unsupported, "Only a file is written: " + where.text()};

    fs::File source = co_await files->open(where);
    Borrowed from{source};
    const bool sidecar = before->size == 0 && text::lowered(where.extension()) == "xmp";
    const std::vector<tagging::Piece> plan = sidecar ? co_await tagging::sidecar_plan(from, 0, edit, changes) : co_await tagging::planned(from, edit, changes);
    std::optional<Path> temporary;
    fs::File out;

    for (int attempt = 0; attempt < 16 && !temporary; ++attempt) {
        const Path candidate = where.parent() / ("." + std::string{where.name()} + ".tal-" + std::to_string(attempt));

        try {
            out = co_await files->open(candidate, fs::Mode::exclusive);
            temporary = candidate;
        } catch (const Trouble& why) {
            if (why.kind() != Kind::exists) throw;
        }
    }

    if (!temporary) throw Trouble{Kind::exists, "No free name for the new file beside " + where.text() + "."};

    std::exception_ptr failed;

    try {
        std::uint64_t at = 0;

        for (const tagging::Piece& one : plan) {
            if (!one.made.empty()) {
                co_await out.write(at, one.made);
                at += one.made.size();

                continue;
            }

            for (std::uint64_t done = 0; done < one.much;) {
                const auto much = static_cast<std::size_t>(std::min<std::uint64_t>(copied_piece, one.much - done));
                Bytes part = co_await source.read(one.from + done, much);

                if (part.size() < much) throw Trouble{Kind::busy, "The file shrank while it was being written."};

                co_await out.write(at, std::move(part));
                at += much;
                done += much;
            }
        }

        co_await out.flush();
        out.close();
        source.close();

        const std::optional<fs::Entry> now = co_await files->look(where);

        if (!now || now->size != before->size || now->modified != before->modified) throw Trouble{Kind::busy, "The file changed while it was being written."};

        if (before->rights) co_await files->change(*temporary, fs::Changing{.rights = before->rights});

        co_await files->move(*temporary, where, fs::Moving{fs::Conflict::replace});
    } catch (...) {
        failed = std::current_exception();
    }

    if (!failed) co_return;

    out.close();

    try {
        co_await files->remove(*temporary);
    } catch (const Trouble&) {
    }

    std::rethrow_exception(failed);
}

}
