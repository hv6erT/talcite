#include "archiving.hpp"
#include "deflating.hpp"

#include <algorithm>
#include <array>
#include <exception>
#include <map>
#include <memory>
#include <utility>

#include "tal/crypto.hpp"
#include "tal/text.hpp"
#include "tal/trouble.hpp"

// Archives as folders that can only be read, ported from talcite's archive.cpp: zip, and tar plain
// or through gzip. Opening reads the table of contents once (`zip_read`, `read_tar`) into members
// whose names are laid out safely (`laid`): a name that leads out of the archive (an absolute path,
// a drive, `..`) or carries control characters stays listed but refused, so that extracting never
// writes outside the place it was given, whatever the archive says. Folders that the names imply
// but no entry names are added, and of two entries with one name the later counts, as unpackers do.
//
// Extracting writes through `tal::fs`: a file appears under its name only whole, written beside it
// and moved there, a conflict settled as a copy settles it, and what the extraction made goes again
// when it does not finish, unless it went into places that stood before. The bytes are checked as
// they come: a zip member against its CRC-32 and size, so a damaged member never stays on disk
// looking whole. A tar is read in its own order, in one pass for all the picks, since through gzip
// no member is reached but through the ones before it. Before the first byte the whole must fit:
// an archive that unpacks to more than the target holds, a zip bomb among them, is refused instead
// of filling the disk, and no member comes out larger than it says.
namespace tal::archive {

namespace archiving {

namespace {

// The upper half of code page 437, as Unicode.
constexpr std::array<char32_t, 128> cp437{
    0x00C7, 0x00FC, 0x00E9, 0x00E2, 0x00E4, 0x00E0, 0x00E5, 0x00E7, 0x00EA, 0x00EB, 0x00E8, 0x00EF, 0x00EE, 0x00EC, 0x00C4, 0x00C5, 0x00C9, 0x00E6, 0x00C6,
    0x00F4, 0x00F6, 0x00F2, 0x00FB, 0x00F9, 0x00FF, 0x00D6, 0x00DC, 0x00A2, 0x00A3, 0x00A5, 0x20A7, 0x0192, 0x00E1, 0x00ED, 0x00F3, 0x00FA, 0x00F1, 0x00D1,
    0x00AA, 0x00BA, 0x00BF, 0x2310, 0x00AC, 0x00BD, 0x00BC, 0x00A1, 0x00AB, 0x00BB, 0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556, 0x2555,
    0x2563, 0x2551, 0x2557, 0x255D, 0x255C, 0x255B, 0x2510, 0x2514, 0x2534, 0x252C, 0x251C, 0x2500, 0x253C, 0x255E, 0x255F, 0x255A, 0x2554, 0x2569, 0x2566,
    0x2560, 0x2550, 0x256C, 0x2567, 0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256B, 0x256A, 0x2518, 0x250C, 0x2588, 0x2584, 0x258C, 0x2590,
    0x2580, 0x03B1, 0x00DF, 0x0393, 0x03C0, 0x03A3, 0x03C3, 0x00B5, 0x03C4, 0x03A6, 0x0398, 0x03A9, 0x03B4, 0x221E, 0x03C6, 0x03B5, 0x2229, 0x2261, 0x00B1,
    0x2265, 0x2264, 0x2320, 0x2321, 0x00F7, 0x2248, 0x00B0, 0x2219, 0x00B7, 0x221A, 0x207F, 0x00B2, 0x25A0, 0x00A0};

// The largest file of FAT.
constexpr std::uint64_t fat_most = (std::uint64_t{1} << 32) - 1;

// The furthest time from 1970 an archive may say, about 272 years either way: a clock counts no
// further in nanoseconds without overflowing.
constexpr std::int64_t furthest = std::int64_t{1} << 33;

}

// The moment `seconds` after 1970, held within 272 years of it.
std::chrono::system_clock::time_point instant(std::int64_t seconds) {
    return std::chrono::system_clock::time_point{std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::seconds{std::clamp(seconds, -furthest, furthest)})};
}

// The bytes `raw` read as code page 437, in UTF-8.
std::string from_cp437(std::string_view raw) {
    std::string made;

    for (const char one : raw) {
        const auto byte = static_cast<unsigned char>(one);

        if (byte < 0x80) made += one;
        else text::append_utf8(made, cp437[byte - 0x80]);
    }

    return made;
}

// The bytes `raw` read as Latin-1, in UTF-8.
std::string from_latin1(std::string_view raw) {
    std::string made;

    for (const char one : raw) text::append_utf8(made, static_cast<char32_t>(static_cast<unsigned char>(one)));

    return made;
}

// Throws `Trouble` unless files of `bytes` in all, the largest of `largest`, fit on `volume` for
// `to`: full when it has less room (a volume that tells no size has room enough), unsupported when
// the largest is too large for FAT.
void check_fits(const fs::Volume& volume, std::uint64_t bytes, std::uint64_t largest, const Path& to) {
    std::string format = volume.format;

    std::transform(format.begin(), format.end(), format.begin(), [](char one) { return one >= 'A' && one <= 'Z' ? static_cast<char>(one - 'A' + 'a') : one; });

    if (volume.total != 0 && bytes > volume.free) throw Trouble{Kind::full, "The archive's files do not fit on the volume.", to.text()};

    if (largest > fat_most && (format == "vfat" || format == "fat" || format == "fat32" || format == "msdos"))
        throw Trouble{Kind::unsupported, "A file of the archive is too large for FAT.", to.text()};
}

// The stored name `stored` laid out as a path within the archive: backslashes count as slashes,
// empty parts and `.` drop out. Unsafe, and laid out as well as it goes for showing, is a name that
// starts at the root, names a drive or an alternate stream (a colon anywhere), climbs out with
// `..`, or carries control characters.
Laid laid(std::string_view stored) {
    Laid made;
    std::string text{stored};
    std::string joined;

    std::replace(text.begin(), text.end(), '\\', '/');

    if (!text.empty() && text.front() == '/') made.unsafe = true;

    if (std::any_of(text.begin(), text.end(), [](char one) { return static_cast<unsigned char>(one) < 0x20 || one == 0x7F || one == ':'; })) made.unsafe = true;

    for (std::size_t from = 0; from <= text.size();) {
        const std::size_t to = std::min(text.find('/', from), text.size());
        const std::string part = text.substr(from, to - from);

        from = to + 1;

        if (part.empty() || part == ".") continue;

        if (part == "..") {
            made.unsafe = true;

            continue;
        }

        joined += (joined.empty() ? "" : "/") + part;
    }

    made.name = Path{joined};

    return made;
}

}

namespace {

using archiving::Kept;
using archiving::Laid;
using archiving::Source;
using archiving::Spot;
using archiving::laid;
using archiving::read_tar;
using archiving::zip_read;

// What is written at once.
constexpr std::size_t piece = 64 * 1024;

// What is read of a deflated member at once.
constexpr std::size_t packed_piece = 16 * 1024;

constexpr std::uint32_t local_mark = 0x04034b50;
constexpr std::size_t local_size = 30;

// Whether the in-archive name `inner` is `folder` or lies in it; everything lies in the root, the
// empty name. Names compare exactly, as archives hold them.
[[nodiscard]] bool inside(const Path& inner, const Path& folder) {
    if (folder.empty()) return true;

    const std::string_view mine = inner.stored();
    const std::string_view theirs = folder.stored();

    return mine == theirs || (mine.size() > theirs.size() && mine.starts_with(theirs) && mine[theirs.size()] == '/');
}

// `inner` relative to `folder`, in which it lies.
[[nodiscard]] std::string_view below(const Path& inner, const Path& folder) { return folder.empty() ? inner.stored() : inner.stored().substr(folder.stored().size() + 1); }

// The archive's table made whole from what its reader listed: entries without a name (the root
// itself, "./") left out, of two with one name the later in the place of the earlier, every name
// laid out safely (`laid`, an unsafe one refused), a link refused (nothing follows it out of the
// archive), and every folder that the names imply but no entry names added after them, without a
// time of their own. An unsafe name implies nothing: what it was laid out to is for showing, not a
// place. Each member keeps the place of its entry among those listed (`raw`); an implied folder
// has none.
void finish_table(Archive::Held& held) {
    std::vector<Member> members;
    std::vector<std::size_t> raw;
    std::map<std::string, std::size_t> named;
    constexpr std::size_t implied = static_cast<std::size_t>(-1);

    for (std::size_t at = 0; at < held.listed->members.size(); ++at) {
        Member one = held.listed->members[at];
        const Laid laying = laid(one.stored);

        one.name = laying.name;

        if (laying.unsafe) one.refusal = Refusal::unsafe;
        else if (one.type == fs::Type::link && one.refusal == Refusal::none) one.refusal = Refusal::link;

        if (one.name.empty()) continue;

        if (const auto found = named.find(std::string{one.name.stored()}); found != named.end()) {
            members[found->second] = std::move(one);
            raw[found->second] = at;

            continue;
        }

        named.emplace(std::string{one.name.stored()}, members.size());
        members.push_back(std::move(one));
        raw.push_back(at);
    }

    const std::size_t given = members.size();

    for (std::size_t at = 0; at < given; ++at) {
        if (members[at].refusal == Refusal::unsafe) continue;

        for (Path up = members[at].name.parent(); !up.empty(); up = up.parent()) {
            if (named.contains(std::string{up.stored()})) break;

            Member folder;

            folder.name = up;
            folder.stored = std::string{up.stored()};
            folder.type = fs::Type::folder;

            named.emplace(std::string{up.stored()}, members.size());
            members.push_back(std::move(folder));
            raw.push_back(implied);
        }
    }

    held.members = std::move(members);
    held.raw = std::move(raw);
}

// A free name beside `taken` on `files`: "name (2).ext", "name (3).ext" and so on.
[[nodiscard]] Task<Path> renamed(Port<fs::Files> files, Path taken) {
    const std::string stem{taken.stem()};
    const std::string extension = taken.extension().empty() ? std::string{} : "." + std::string{taken.extension()};

    for (int number = 2;; ++number) {
        const Path made = taken.parent() / (stem + " (" + std::to_string(number) + ")" + extension);
        const std::optional<fs::Entry> there = co_await files->look(made);

        if (!there) co_return made;
    }
}

// Where an entry for `to` on `files` goes by the conflict rule `how`: `to` when it is free or
// replaced, a free name beside it, or nothing to skip; throws `Trouble` (exists) to fail.
Task<std::optional<Path>> settled_on(Port<fs::Files> files, Path to, fs::Conflict how) {
    const std::optional<fs::Entry> there = co_await files->look(to);

    if (!there) co_return to;

    switch (how) {
        case fs::Conflict::fail: throw Trouble{Kind::exists, "The target already exists.", to.text()};
        case fs::Conflict::skip: co_return std::nullopt;
        case fs::Conflict::rename: co_return co_await renamed(files, to);
        case fs::Conflict::replace: break;
    }

    co_return to;
}

// What an extraction made on its files, taken away again when it does not finish, last first;
// unless what it went into stood before, where taking anything away could take what was there.
class Undoing {
public:
    // An undoing on `files` that acts only when `whole` says every target was new.
    Undoing(Port<fs::Files> files, bool whole) : files_(std::move(files)), whole_(whole) {}

    // Remembers that `one` was made.
    void note_made(Path one) { made_.push_back(std::move(one)); }

    // Takes back what was made, as well as it goes.
    Task<void> roll_back() {
        if (!whole_) co_return;

        for (auto at = made_.rbegin(); at != made_.rend(); ++at) {
            try {
                co_await files_->remove(*at, fs::Removing{.trash = false, .deep = true});
            } catch (const Trouble&) {
            }
        }
    }

private:
    Port<fs::Files> files_;
    bool whole_;
    std::vector<Path> made_;
};

// The bytes of one zip member of the table `kept`: stored as they are, deflated through the
// inflater, the whole checked against the size and the CRC-32 of the directory. A member that
// gives more than its size, or less, or other bytes, is damage.
class Unzipping {
public:
    // The member `which` of `kept` in `file` of `size` bytes; its data starts after its local
    // header, which must be there.
    [[nodiscard]] static Task<std::unique_ptr<Unzipping>> started(const Kept& kept, fs::File file, std::uint64_t size, std::size_t which) {
        auto made = std::unique_ptr<Unzipping>(new Unzipping(kept, file, which));
        const Spot& spot = kept.spots[which];

        if (spot.at > size || size - spot.at < local_size) throw Trouble{Kind::malformed, "A zip member lies outside the file.", kept.where.text()};

        const Bytes local = co_await file.read(spot.at, local_size);

        if (local.size() != local_size) throw Trouble{Kind::malformed, "A zip member lies outside the file.", kept.where.text()};

        const auto le = [&local](std::size_t at) { return std::to_integer<std::uint32_t>(local[at]) | (std::to_integer<std::uint32_t>(local[at + 1]) << 8); };

        if ((le(0) | (le(2) << 16)) != local_mark) throw Trouble{Kind::malformed, "A zip local header is damaged.", kept.where.text()};

        made->at_ = spot.at + local_size + le(26) + le(28);

        if (made->at_ > size || size - made->at_ < spot.packed) throw Trouble{Kind::malformed, "A zip member lies outside the file.", kept.where.text()};

        if (spot.method == 8) made->inflater_.emplace(inflating::Wrapping::raw);

        co_return made;
    }

    // The next bytes of the member, or nothing when there are no more, once the whole is checked:
    // a member that came out shorter than its size, or other than its CRC-32, is damage.
    Task<std::optional<Bytes>> next() {
        const Spot& spot = kept_.spots[which_];
        const Member& member = kept_.members[which_];
        Bytes made;

        while (made.empty()) {
            if (taken_ >= spot.packed) {
                if (given_ != member.size || (inflater_ && !inflater_->ended())) throw Trouble{Kind::malformed, "A zip member is cut short: " + member.stored + ".", kept_.where.text()};

                if (crc_ != spot.crc) throw Trouble{Kind::malformed, "A zip member is damaged (its CRC-32 differs): " + member.stored + ".", kept_.where.text()};

                co_return std::nullopt;
            }

            const Bytes packed = co_await file_.read(at_ + taken_, static_cast<std::size_t>(std::min<std::uint64_t>(inflater_ ? packed_piece : piece, spot.packed - taken_)));

            if (packed.empty()) throw Trouble{Kind::malformed, "A zip member is cut short.", kept_.where.text()};

            taken_ += packed.size();
            made = inflater_ ? inflater_->feed(packed) : packed;
        }

        given_ += made.size();
        crc_ = inflating::crc32(crc_, made);

        if (given_ > member.size) throw Trouble{Kind::malformed, "A zip member is longer than the archive says: " + member.stored + ".", kept_.where.text()};

        co_return made;
    }

private:
    // The pump of the member `which` of `kept` in `file`.
    Unzipping(const Kept& kept, fs::File file, std::size_t which) : kept_(kept), file_(std::move(file)), which_(which) {}

    const Kept& kept_;
    fs::File file_;
    std::size_t which_;
    std::uint64_t at_ = 0;
    std::uint64_t taken_ = 0;
    std::uint64_t given_ = 0;
    std::uint32_t crc_ = 0;
    std::optional<inflating::Inflater> inflater_;
};

// The members `wanted` of a table tal read itself (`kept`), in the order their data lie in `file`:
// zip members each from its own place, tar members in one pass (through gzip no member is reached
// but through the ones before it). A tar carries no checksum of the data.
class Unpacked final : public Unpacking {
public:
    // The members `wanted` of `kept` in `file`.
    Unpacked(std::shared_ptr<const Kept> kept, fs::File file, std::vector<std::size_t> wanted) : kept_(std::move(kept)), file_(std::move(file)), wanted_(std::move(wanted)) {
        std::sort(wanted_.begin(), wanted_.end(), [this](std::size_t one, std::size_t two) { return kept_->spots[one].at < kept_->spots[two].at; });
        wanted_.erase(std::unique(wanted_.begin(), wanted_.end()), wanted_.end());
    }

    // The next member wanted, or nothing after the last.
    Task<std::optional<std::size_t>> next() override {
        if (next_ >= wanted_.size()) co_return std::nullopt;

        const std::size_t which = wanted_[next_++];

        if (size_ == 0) size_ = co_await file_.size();

        if (kept_->format == Format::zip) {
            zipped_ = co_await Unzipping::started(*kept_, file_, size_, which);
        } else {
            if (!source_) source_.emplace(file_, kept_->where, size_, kept_->format == Format::tar_gzip);

            co_await source_->skip(kept_->spots[which].at - source_->at());
            left_ = kept_->members[which].size;
        }

        co_return which;
    }

    // The next bytes of the current member, or nothing at its end.
    Task<std::optional<Bytes>> more() override {
        if (zipped_) co_return co_await zipped_->next();

        if (left_ == 0) co_return std::nullopt;

        Bytes made(static_cast<std::size_t>(std::min<std::uint64_t>(piece, left_)));

        co_await source_->take(made);
        left_ -= made.size();

        co_return made;
    }

private:
    std::shared_ptr<const Kept> kept_;
    fs::File file_;
    std::vector<std::size_t> wanted_;
    std::size_t next_ = 0;
    std::uint64_t size_ = 0;
    std::unique_ptr<Unzipping> zipped_;
    std::optional<Source> source_;
    std::uint64_t left_ = 0;
};

// The archives tal reads and writes itself: zip, and tar plain or through gzip.
class Builtin final : public Archiving {
public:
    [[nodiscard]] std::string_view name() const override { return "builtin"; }

    // zip, tar and tar.gz.
    [[nodiscard]] bool reads(Format format) const override { return format == Format::zip || format == Format::tar || format == Format::tar_gzip; }

    // zip, tar and tar.gz.
    [[nodiscard]] bool writes(Format format) const override { return reads(format); }

    // A new archive of `format` written into `into` from what `from` gives (`zip_written`,
    // `tar_written`); tal encrypts none.
    Task<void> packed(fs::File into, Format format, Packing& from, std::optional<Lock> lock) override {
        if (lock) {
            crypto::wipe(lock->password);

            throw Trouble{Kind::unsupported, "tal writes no encrypted archives itself."};
        }

        if (!writes(format)) throw Trouble{Kind::unsupported, "Not an archive tal writes."};

        if (format == Format::zip) co_await archiving::zip_written(std::move(into), from);
        else co_await archiving::tar_written(std::move(into), from, format == Format::tar_gzip);
    }

    // The table of `file`, an archive at `where` of `format`; tal reads no passwords.
    Task<std::shared_ptr<const Listed>> listed(fs::File file, Path where, Format format, std::optional<std::string> password) override {
        if (password) crypto::wipe(*password);

        if (!reads(format)) throw Trouble{Kind::unsupported, "Not an archive tal reads.", where.text()};

        auto made = std::make_shared<Kept>();

        made->where = where;
        made->format = format;

        const std::uint64_t size = co_await file.size();

        if (format == Format::zip) {
            co_await zip_read(*made, file, size);
        } else {
            Source source{file, where, size, format == Format::tar_gzip};

            co_await read_tar(*made, source);
        }

        co_return made;
    }

    // The members `wanted` of a table this reader listed.
    Task<std::unique_ptr<Unpacking>> unpacked(std::shared_ptr<const Listed> listed, fs::File file, std::vector<std::size_t> wanted) override {
        auto kept = std::dynamic_pointer_cast<const Kept>(listed);

        if (kept == nullptr) throw Trouble{Kind::other, "The archive was listed by another reader."};

        co_return std::make_unique<Unpacked>(std::move(kept), std::move(file), std::move(wanted));
    }
};

// One file to write: which member, and where.
struct Job {
    std::size_t member = 0;
    Path to;
};

// One folder to make: which member (none for the folder a pick of the root names), and where.
struct Making {
    std::optional<std::size_t> member;
    Path to;
};

// What the picks come to: the files to write, the folders to make (each made with the folders on
// the way to it), the members refused, and the bytes in all.
struct Plan {
    std::vector<Job> files;
    std::vector<Making> folders;
    std::vector<Member> refused;
    std::uint64_t bytes = 0;
};

// The picks `picks` laid over the members of `held`: a file goes where its pick says, a folder (the
// root, an empty name, too) goes there with everything under it, each in its place below. A pick
// that names nothing in the archive is missing.
[[nodiscard]] Plan planned(const Archive::Held& held, const std::vector<Pick>& picks) {
    Plan made;

    for (const Pick& pick : picks) {
        const auto named = std::find_if(held.members.begin(), held.members.end(), [&pick](const Member& one) { return one.name == pick.inner; });

        if (!pick.inner.empty() && named == held.members.end()) throw Trouble{Kind::missing, "The archive holds no such member.", (held.where / pick.inner.stored()).text()};

        if (!pick.inner.empty() && named->type != fs::Type::folder) {
            if (named->refusal != Refusal::none) made.refused.push_back(*named);
            else made.files.push_back(Job{static_cast<std::size_t>(named - held.members.begin()), pick.to});

            continue;
        }

        made.folders.push_back(Making{pick.inner.empty() ? std::nullopt : std::optional{static_cast<std::size_t>(named - held.members.begin())}, pick.to});

        for (std::size_t at = 0; at < held.members.size(); ++at) {
            const Member& one = held.members[at];

            if (one.name == pick.inner || !inside(one.name, pick.inner)) continue;

            if (one.refusal != Refusal::none) {
                made.refused.push_back(one);

                continue;
            }

            const Path to = pick.to / below(one.name, pick.inner);

            if (one.type == fs::Type::folder) made.folders.push_back(Making{at, to});
            else made.files.push_back(Job{at, to});
        }
    }

    for (const Job& one : made.files) made.bytes += held.members[one.member].size;

    return made;
}

// Throws `Trouble` unless `bytes` fit on `files` where `to` goes, on the volume of the nearest
// folder on the way to it that stands (`check_fits`).
Task<void> check_fits_at(Port<fs::Files> files, Path to, std::uint64_t bytes, std::uint64_t largest) {
    Path standing_at = to.parent();

    while (!standing_at.empty() && !standing_at.root()) {
        const std::optional<fs::Entry> there = co_await files->look(standing_at);

        if (there) break;

        standing_at = standing_at.parent();
    }

    archiving::check_fits(co_await files->volume(standing_at.empty() ? to : standing_at), bytes, largest, to);
}

// The member `member` written on `files` from the current member of `pump` to `to`, the conflict
// settled by `how`: written beside and moved there whole, then given its time and rights. A member
// skipped still counts as done, its bytes drained. A failure takes the half-written file away.
Task<void> write_member(Port<fs::Files> files, const Member& member, Unpacking& pump, Path to, fs::Conflict how, Progress* progress, Undoing& undoing) {
    const std::optional<Path> where = co_await settled_on(files, to, how);

    if (!where) {
        while (co_await pump.more()) {
        }

        if (progress != nullptr) progress->add(member.size);

        co_return;
    }

    const std::optional<fs::Entry> before = co_await files->look(*where);
    const bool fresh = !before;
    const Bytes drawn = crypto::random(6);
    std::string mark;

    for (const std::byte one : drawn) mark += "0123456789abcdef"[std::to_integer<unsigned>(one) >> 4], mark += "0123456789abcdef"[std::to_integer<unsigned>(one) & 15];

    const Path beside = where->parent() / ("." + std::string{where->name()} + "." + mark + ".part");
    std::exception_ptr failed;

    try {
        fs::File file = co_await files->open(beside, fs::Mode::exclusive);
        std::uint64_t at = 0;
        std::uint64_t given = 0;

        for (;;) {
            std::optional<Bytes> some = co_await pump.more();

            if (!some) break;

            const std::size_t much = some->size();

            given += much;

            if (given > member.size) throw Trouble{Kind::malformed, "A member is longer than the archive says: " + member.stored + ".", to.text()};

            co_await file.write(at, std::move(*some));
            at += much;

            if (progress != nullptr) progress->add(much);
        }

        co_await file.flush();
        file.close();
        co_await files->move(beside, *where, fs::Moving{how == fs::Conflict::replace ? fs::Conflict::replace : fs::Conflict::fail});
    } catch (...) {
        failed = std::current_exception();
    }

    if (failed) {
        try {
            co_await files->remove(beside);
        } catch (const Trouble&) {
        }

        std::rethrow_exception(failed);
    }

    if (fresh) undoing.note_made(*where);

    fs::Changing changing;

    if (member.modified.time_since_epoch().count() != 0) changing.modified = member.modified;

#ifndef _WIN32
    changing.rights = member.rights;
#endif

    if (changing.modified || changing.rights) co_await files->change(*where, changing);
}

// The extraction of `given` from `held` by `how`, counted in `progress`; the members left out as
// refused. The files come from the archive's reader in the order it reads them; a member picked
// twice is written once and copied to its other places.
[[nodiscard]] Task<std::vector<Member>> extracting(std::shared_ptr<Archive::Held> held, std::vector<Pick> given, fs::Conflict how, Progress* progress) {
    const Port<fs::Files> files = held->files;
    std::vector<Pick> picks;
    bool whole = true;

    for (const Pick& one : given) {
        const auto named = std::find_if(held->members.begin(), held->members.end(), [&one](const Member& each) { return each.name == one.inner; });
        const bool folder = one.inner.empty() || (named != held->members.end() && named->type == fs::Type::folder);

        const std::optional<fs::Entry> there = co_await files->look(one.to);

        whole = whole && !there;

        if (!folder) {
            picks.push_back(one);

            continue;
        }

        std::optional<Path> to = co_await settled_on(files, one.to, how);

        if (to) picks.push_back(Pick{one.inner, std::move(*to)});
    }

    const Plan plan = planned(*held, picks);

    if (!plan.files.empty()) {
        std::uint64_t largest = 0;

        for (const Job& one : plan.files) largest = std::max(largest, held->members[one.member].size);

        co_await check_fits_at(files, plan.files.front().to, plan.bytes, largest);
    }

    if (progress != nullptr) progress->expect(plan.bytes);

    Undoing undoing{files, whole};
    std::exception_ptr failed;

    try {
        for (const Making& one : plan.folders) {
            const std::optional<fs::Entry> there = co_await files->look(one.to);

            if (there && there->type == fs::Type::folder) continue;

            if (there) throw Trouble{Kind::exists, "Something other than a folder stands where a folder goes.", one.to.text()};

            co_await files->make(one.to);
            undoing.note_made(one.to);
        }

        std::map<std::size_t, std::vector<std::size_t>> jobs;
        std::vector<std::size_t> wanted;

        for (std::size_t at = 0; at < plan.files.size(); ++at) {
            const std::size_t raw = held->raw[plan.files[at].member];

            if (!jobs.contains(raw)) wanted.push_back(raw);

            jobs[raw].push_back(at);
        }

        if (!wanted.empty()) {
            const fs::File file = co_await files->open(held->where, fs::Mode::read);
            const std::unique_ptr<Unpacking> unpacking = co_await held->by->unpacked(held->listed, file, wanted);

            while (const std::optional<std::size_t> raw = co_await unpacking->next()) {
                const auto found = jobs.find(*raw);

                if (found == jobs.end()) throw Trouble{Kind::other, "The archive's reader gave a member that was not asked for.", held->where.text()};

                const Job& first = plan.files[found->second.front()];
                const Member& member = held->members[first.member];

                co_await write_member(files, member, *unpacking, first.to, how, progress, undoing);

                for (std::size_t at = 1; at < found->second.size(); ++at) {
                    const Job& again = plan.files[found->second[at]];
                    const std::optional<Path> to = co_await settled_on(files, again.to, how);

                    if (!to) continue;

                    const bool fresh = !(co_await files->look(*to));

                    co_await files->copy(first.to, *to, fs::Copying{how == fs::Conflict::replace ? fs::Conflict::replace : fs::Conflict::fail});

                    if (fresh) undoing.note_made(*to);
                }

                jobs.erase(found);
            }

            if (!jobs.empty()) throw Trouble{Kind::malformed, "The archive's reader did not give every member asked for.", held->where.text()};
        }

        for (auto at = plan.folders.rbegin(); at != plan.folders.rend(); ++at) {
            if (!at->member) continue;

            const Member& one = held->members[*at->member];
            fs::Changing changing;

            if (one.modified.time_since_epoch().count() != 0) changing.modified = one.modified;

#ifndef _WIN32
            changing.rights = one.rights;
#endif

            if (changing.modified || changing.rights) co_await files->change(at->to, changing);
        }
    } catch (...) {
        failed = std::current_exception();
    }

    if (failed) {
        co_await undoing.roll_back();
        std::rethrow_exception(failed);
    }

    co_return plan.refused;
}

// The members of an archive, given by its reader in the reader's order, told by their places among
// the archive's members rather than among those the reader listed.
class Translated final : public Unpacking {
public:
    // The members of `inner`, whose places among those listed `members` maps to the archive's.
    Translated(std::unique_ptr<Unpacking> inner, std::map<std::size_t, std::size_t> members) : inner_(std::move(inner)), members_(std::move(members)) {}

    // The next member, by its place in the archive.
    Task<std::optional<std::size_t>> next() override {
        const std::optional<std::size_t> raw = co_await inner_->next();

        if (!raw) co_return std::nullopt;

        const auto found = members_.find(*raw);

        if (found == members_.end()) throw Trouble{Kind::other, "The archive's reader gave a member that was not asked for."};

        co_return found->second;
    }

    // The next bytes of the current member, or nothing at its end.
    Task<std::optional<Bytes>> more() override { co_return co_await inner_->more(); }

private:
    std::unique_ptr<Unpacking> inner_;
    std::map<std::size_t, std::size_t> members_;
};

// What goes into an archive written anew: the members kept of an old one (`held`), in the order
// its reader gives them, under their new names, its folders first; folders made; then the files
// and folders added (`pieces`), read from `sources`. The bytes are counted in `progress`. What is
// left out goes into `left`: a member of the old archive that cannot be unpacked, an entry added
// that is no file or folder (a link is not followed).
class Repacking final : public Packing {
public:
    // The members of `held` (none for a new archive) changed by `changes`, and the folders made and
    // the pieces added that they say, from `sources`.
    Repacking(std::shared_ptr<Archive::Held> held, const std::vector<Change>& changes, Port<fs::Files> sources, Progress* progress)
        : held_(std::move(held)), sources_(std::move(sources)), progress_(progress) {
        for (const Change& one : changes) {
            if (one.kind == Change::Kind::add) pieces_.push_back(Piece{one.from, one.inner});
            else if (one.kind == Change::Kind::make) made_.push_back(one.inner);
        }

        if (held_ == nullptr) return;

        for (std::size_t at = 0; at < held_->members.size(); ++at) {
            const Member& one = held_->members[at];
            std::optional<Path> name = renamed(one.name, changes);

            if (!name) continue;

            if (one.refusal != Refusal::none) {
                if (one.refusal == Refusal::encrypted) throw Trouble{Kind::unsupported, "The archive holds encrypted members, and they would be written without their password.", held_->where.text()};

                left_.push_back(one);

                continue;
            }

            names_.emplace(at, *name);

            if (one.type == fs::Type::folder) folders_.push_back(at);
            else files_.push_back(at);
        }
    }

    // The members left out.
    [[nodiscard]] const std::vector<Member>& left() const { return left_; }

    // The next member: an old folder, a folder made, an old file, then what is added.
    Task<std::optional<Member>> next() override {
        if (folder_ < folders_.size()) co_return member_named(folders_[folder_++]);

        if (make_ < made_.size()) {
            Member folder;

            folder.name = made_[make_++];
            folder.stored = std::string{folder.name.stored()};
            folder.type = fs::Type::folder;
            folder.modified = std::chrono::system_clock::now();

            co_return folder;
        }

        if (!files_.empty() && !old_ended_) {
            if (old_ == nullptr) old_ = co_await Archive{held_}.unpacked(files_);

            const std::optional<std::size_t> which = co_await old_->next();

            if (which) {
                reading_old_ = true;

                co_return member_named(*which);
            }

            old_ended_ = true;
            old_.reset();
        }

        reading_old_ = false;
        file_.close();

        for (;;) {
            if (adding_ < adding_entries_.size()) {
                const auto& [entry, inner] = adding_entries_[adding_++];
                Member made;

                made.name = inner;
                made.stored = std::string{inner.stored()};
                made.type = entry.type;
                made.size = entry.type == fs::Type::file ? entry.size : 0;
                made.modified = entry.modified;
                made.rights = entry.rights;

                if (entry.type == fs::Type::file) {
                    file_ = co_await sources_->open(entry.where, fs::Mode::read);
                    file_at_ = 0;
                    file_left_ = entry.size;
                }

                co_return made;
            }

            if (piece_ >= pieces_.size()) co_return std::nullopt;

            co_await gather(pieces_[piece_++]);
        }
    }

    // The next bytes of the current member, or nothing at its end.
    Task<std::optional<Bytes>> more() override {
        std::optional<Bytes> made;

        if (reading_old_) {
            made = co_await old_->more();
        } else if (file_.held() && file_left_ > 0) {
            Bytes some = co_await file_.read(file_at_, static_cast<std::size_t>(std::min<std::uint64_t>(file_left_, piece)));

            if (some.empty()) throw Trouble{Kind::broken, "A file to pack ended before its size."};

            file_at_ += some.size();
            file_left_ -= some.size();
            made = std::move(some);
        }

        if (made && progress_ != nullptr) progress_->add(made->size());

        co_return made;
    }

private:
    // The new name of `name` by `changes`: removed (none), within a folder removed (none), renamed,
    // within a folder renamed (moved with it), or replaced by a piece added under the same name
    // (none); else as it was.
    [[nodiscard]] static std::optional<Path> renamed(const Path& name, const std::vector<Change>& changes) {
        Path made = name;

        for (const Change& one : changes) {
            if (one.kind == Change::Kind::remove && inside(made, one.inner)) return std::nullopt;

            if (one.kind == Change::Kind::rename && inside(made, one.inner))
                made = made.stored() == one.inner.stored() ? one.to : one.to / std::string{below(made, one.inner)};
        }

        for (const Change& one : changes)
            if (one.kind == Change::Kind::add && made.stored() == one.inner.stored()) return std::nullopt;

        return made;
    }

    // The member `at` of the old archive under its new name.
    [[nodiscard]] Member member_named(std::size_t at) const {
        Member made = held_->members[at];

        made.name = names_.at(at);
        made.stored = std::string{made.name.stored()};

        return made;
    }

    // The entries a piece adds: a file as it is, a folder with everything under it (links and
    // other kinds left out), each under its name inside the archive.
    Task<void> gather(Piece one) {
        adding_entries_.clear();
        adding_ = 0;

        const std::optional<fs::Entry> root = co_await sources_->look(one.from);

        if (!root) throw Trouble{Kind::missing, "What is to be packed is not there.", one.from.text()};

        const auto take = [this](const fs::Entry& entry, const Path& inner) {
            if (entry.type == fs::Type::file || entry.type == fs::Type::folder) {
                adding_entries_.emplace_back(entry, inner);

                return;
            }

            Member skipped;

            skipped.name = inner;
            skipped.stored = std::string{inner.stored()};
            skipped.type = entry.type;
            skipped.refusal = Refusal::link;
            left_.push_back(std::move(skipped));
        };

        take(*root, one.inner);

        if (root->type != fs::Type::folder) co_return;

        const std::string_view head = one.from.stored();

        for (const fs::Entry& entry : co_await sources_->walk(one.from)) {
            const std::string_view whole = entry.where.stored();

            if (whole.size() <= head.size()) continue;

            take(entry, one.inner / std::string{whole.substr(head.size() + 1)});
        }
    }

    std::shared_ptr<Archive::Held> held_;
    Port<fs::Files> sources_;
    Progress* progress_ = nullptr;
    std::vector<Piece> pieces_;
    std::vector<Path> made_;
    std::map<std::size_t, Path> names_;
    std::vector<std::size_t> folders_;
    std::vector<std::size_t> files_;
    std::vector<Member> left_;
    std::size_t folder_ = 0;
    std::size_t make_ = 0;
    std::unique_ptr<Unpacking> old_;
    bool old_ended_ = false;
    bool reading_old_ = false;
    std::size_t piece_ = 0;
    std::vector<std::pair<fs::Entry, Path>> adding_entries_;
    std::size_t adding_ = 0;
    fs::File file_;
    std::uint64_t file_at_ = 0;
    std::uint64_t file_left_ = 0;
};

// The password of `lock`, when there is one, wiped at the end of the scope.
class Wiping {
public:
    explicit Wiping(std::optional<Lock>& lock) : lock_(lock) {}

    // The password wiped.
    ~Wiping() {
        if (lock_) crypto::wipe(lock_->password);
    }

    Wiping(const Wiping&) = delete;
    Wiping& operator=(const Wiping&) = delete;

private:
    std::optional<Lock>& lock_;
};

// A new archive of `format` written into `into` on `files` by `archiving` from what `packing`
// gives, encrypted by `lock` when there is one: into a file made beside it first, then moved into
// its place, so that a failure leaves nothing behind and nothing half written ever stands under
// the name. A way to encrypt that `archiving` does not write is refused, never left out.
[[nodiscard]] Task<void> write_whole(Port<fs::Files> files, Port<Archiving> archiving, Format format, Path into, Packing& packing, std::optional<Lock> lock) {
    const Wiping wiping{lock};

    if (!archiving->writes(format)) throw Trouble{Kind::unsupported, "No archives of this kind are written here.", into.text()};

    if (lock) {
        const std::vector<Encryption> known = archiving->encrypts(format);

        if (lock->password.empty()) throw Trouble{Kind::other, "An archive is not encrypted with an empty password.", into.text()};

        if (std::find(known.begin(), known.end(), lock->encryption) == known.end()) throw Trouble{Kind::unsupported, "No archives of this kind are encrypted so here.", into.text()};

        if (lock->names && !archiving->hides_names(format)) throw Trouble{Kind::unsupported, "No archives of this kind hide the names of their members here.", into.text()};
    }

    if (co_await files->look(into)) throw Trouble{Kind::exists, "There is something there already.", into.text()};

    std::string mark;

    for (const std::byte one : crypto::random(6)) mark += "0123456789abcdef"[std::to_integer<unsigned>(one) >> 4], mark += "0123456789abcdef"[std::to_integer<unsigned>(one) & 15];

    const Path beside = into.parent() / ("." + std::string{into.name()} + "." + mark + ".part");
    std::exception_ptr failed;

    try {
        fs::File file = co_await files->open(beside, fs::Mode::exclusive);

        co_await archiving->packed(file, format, packing, lock);
        file.close();
        co_await files->move(beside, into, fs::Moving{fs::Conflict::fail});
    } catch (...) {
        failed = std::current_exception();
    }

    if (failed) {
        try {
            co_await files->remove(beside);
        } catch (const Trouble&) {
        }

        std::rethrow_exception(failed);
    }
}

// The archive at `where` on `files` opened by `archiving` and its table read (`finish_table`); the
// format comes from the name (`format_of`), a `password` given to its reader. Throws `Trouble`:
// unsupported for a name of no archive or a format the reader does not read, malformed for damage.
[[nodiscard]] Task<Archive> archive_at(Path where, Port<fs::Files> files, Port<Archiving> archiving, std::optional<std::string> password) {
    const std::optional<Format> format = format_of(where);

    if (!format || !archiving->reads(*format)) {
        if (password) crypto::wipe(*password);

        throw Trouble{Kind::unsupported, "Not an archive tal reads.", where.text()};
    }

    auto held = std::make_shared<Archive::Held>(Archive::Held{where, *format, {}, {}, archiving.shared(), nullptr, files});
    const fs::File file = co_await files->open(where, fs::Mode::read);

    if (password) held->lock = Lock{*password};

    held->listed = co_await archiving->listed(file, where, *format, std::move(password));

    if (held->lock) {
        held->lock->encryption = held->listed->encryption;
        held->lock->names = held->listed->names_hidden;
    }

    finish_table(*held);

    co_return Archive{held};
}

}

// The password the archive was opened with wiped.
Archive::Held::~Held() {
    if (lock) crypto::wipe(lock->password);
}

// What a reader listed goes with it.
Listed::~Listed() = default;

// The reader of the archives tal reads itself: zip, tar and tar.gz (`Builtin`).
std::shared_ptr<Archiving> Archiving::builtin() {
    static const std::shared_ptr<Archiving> made = std::make_shared<Builtin>();

    return made;
}

// Whether `format` can be written: by no reader unless it says so.
bool Archiving::writes(Format format) const {
    (void)format;

    return false;
}

// Whether members of `format` locked by a password can be read with it: by no reader unless it
// says so.
bool Archiving::decrypts(Format format) const {
    (void)format;

    return false;
}

// The ways `format` can be written encrypted, the strongest first: none, unless the reader says so.
std::vector<Encryption> Archiving::encrypts(Format format) const {
    (void)format;

    return {};
}

// Whether `format` can be written with the names of its members hidden too: by no reader unless it
// says so.
bool Archiving::hides_names(Format format) const {
    (void)format;

    return false;
}

// A new archive of `format` written into `into` from what `from` gives, encrypted by `lock` when
// there is one: refused as unsupported, unless the reader writes archives.
Task<void> Archiving::packed(fs::File into, Format format, Packing& from, std::optional<Lock> lock) {
    (void)into;
    (void)from;

    if (lock) crypto::wipe(lock->password);

    return [](Format which) -> Task<void> {
        throw Trouble{Kind::unsupported, "This reader writes no archives of the format " + std::to_string(static_cast<int>(which)) + "."};

        co_return;
    }(format);
}

// A chain of readers: each format goes to the first link that reads it (and is written by the
// first that writes it), so a reader of more formats put before tal's own takes those it knows and
// leaves the rest to the next.
Chain::Chain(std::vector<std::shared_ptr<Archiving>> links, std::string name) : links_(std::move(links)), name_(std::move(name)) {}

// Whether a link reads `format`.
bool Chain::reads(Format format) const { return reading(format) != nullptr; }

// Whether a link writes `format`.
bool Chain::writes(Format format) const { return writing(format) != nullptr; }

// Whether the link that reads `format` reads it locked by a password.
bool Chain::decrypts(Format format) const {
    const Archiving* const link = reading(format);

    return link != nullptr && link->decrypts(format);
}

// The ways the link that encrypts `format` encrypts it.
std::vector<Encryption> Chain::encrypts(Format format) const {
    const Archiving* const link = encrypting(format);

    return link != nullptr ? link->encrypts(format) : std::vector<Encryption>{};
}

// Whether the link that encrypts `format` hides the names of its members too.
bool Chain::hides_names(Format format) const {
    const Archiving* const link = encrypting(format);

    return link != nullptr && link->hides_names(format);
}

// The table of `file` read by the first link that reads `format`.
Task<std::shared_ptr<const Listed>> Chain::listed(fs::File file, Path where, Format format, std::optional<std::string> password) {
    Archiving* const link = reading(format);

    if (link == nullptr) {
        if (password) crypto::wipe(*password);

        return [](Path which) -> Task<std::shared_ptr<const Listed>> {
            throw Trouble{Kind::unsupported, "No reader reads this archive.", which.text()};

            co_return nullptr;
        }(std::move(where));
    }

    return link->listed(std::move(file), std::move(where), format, std::move(password));
}

// The members `wanted` of `listed` unpacked by the link that reads its format, the one that listed
// it.
Task<std::unique_ptr<Unpacking>> Chain::unpacked(std::shared_ptr<const Listed> listed, fs::File file, std::vector<std::size_t> wanted) {
    Archiving* const link = listed != nullptr ? reading(listed->format) : nullptr;

    if (link == nullptr) {
        return []() -> Task<std::unique_ptr<Unpacking>> {
            throw Trouble{Kind::unsupported, "No reader reads this archive."};

            co_return nullptr;
        }();
    }

    return link->unpacked(std::move(listed), std::move(file), std::move(wanted));
}

// A new archive of `format` written by the first link that writes it, or, with a `lock`, by the
// first that writes it encrypted.
Task<void> Chain::packed(fs::File into, Format format, Packing& from, std::optional<Lock> lock) {
    const Wiping wiping{lock};
    Archiving* const link = lock ? encrypting(format) : writing(format);

    if (link == nullptr) return Archiving::packed(std::move(into), format, from, lock);

    return link->packed(std::move(into), format, from, lock);
}

// The first link that reads `format`, or none.
Archiving* Chain::reading(Format format) const {
    for (const std::shared_ptr<Archiving>& one : links_)
        if (one != nullptr && one->reads(format)) return one.get();

    return nullptr;
}

// The first link that writes `format`, or none.
Archiving* Chain::writing(Format format) const {
    for (const std::shared_ptr<Archiving>& one : links_)
        if (one != nullptr && one->writes(format)) return one.get();

    return nullptr;
}

// The first link that writes `format` encrypted, or none.
Archiving* Chain::encrypting(Format format) const {
    for (const std::shared_ptr<Archiving>& one : links_)
        if (one != nullptr && one->writes(format) && !one->encrypts(format).empty()) return one.get();

    return nullptr;
}

// The archive `held` read.
Archive::Archive(std::shared_ptr<Held> held) : held_(std::move(held)) {}

// The archive's file.
const Path& Archive::where() const { return held_->where; }

// The archive's format.
Format Archive::format() const { return held_->format; }

// Every member, in the archive's order, followed by the folders only the names imply.
const std::vector<Member>& Archive::members() const { return held_->members; }

// The place among `members` of the member named `inner`, or nothing.
std::optional<std::size_t> Archive::found(const Path& inner) const {
    const auto at = std::find_if(held_->members.begin(), held_->members.end(), [&inner](const Member& one) { return one.name == inner; });

    if (at == held_->members.end()) return std::nullopt;

    return static_cast<std::size_t>(at - held_->members.begin());
}

// The places of the members right in `folder` (the empty path is the root), in the archive's order.
std::vector<std::size_t> Archive::within(const Path& folder) const {
    std::vector<std::size_t> made;

    for (std::size_t at = 0; at < held_->members.size(); ++at)
        if (held_->members[at].name.parent() == folder) made.push_back(at);

    return made;
}

// The picks extracted on the pool through the archive's files, each member, or folder with all
// under it, or the root (an empty name), to where its pick says, with progress in bytes. A conflict
// is settled by `how` as a copy settles it: for a folder pick once for the folder (skipped,
// refused, renamed, or merged with what stands there when replacing), and then for each file in it.
// Gives the members left out as refused; a pick that names nothing (missing), a folder that cannot
// be made, damage and a file that cannot be written are troubles, and what this extraction made
// goes again; an empty archive is the caller's trouble (other).
Task<std::vector<Member>> Archive::extracted(std::vector<Pick> picks, fs::Conflict how, Progress* progress) const {
    if (held_ == nullptr) throw Trouble{Kind::other, "The archive is empty."};

    co_return co_await elsewhere(pool(), extracting(held_, std::move(picks), how, progress));
}

// The bytes of the members `members` (places among `members()`), as the archive's reader gives
// them, in its order: each member, then its bytes, whole and checked. A folder, or a member the
// reader cannot give (refused), is refused as unsupported.
Task<std::unique_ptr<Unpacking>> Archive::unpacked(std::vector<std::size_t> members) const {
    if (held_ == nullptr) throw Trouble{Kind::other, "The archive is empty."};

    const std::shared_ptr<Held> held = held_;
    std::map<std::size_t, std::size_t> raw;
    std::vector<std::size_t> wanted;

    for (const std::size_t one : members) {
        if (one >= held->members.size() || held->raw[one] == static_cast<std::size_t>(-1) || held->members[one].type == fs::Type::folder)
            throw Trouble{Kind::unsupported, "Only files of an archive are unpacked.", held->where.text()};

        if (held->members[one].refusal != Refusal::none) throw Trouble{Kind::unsupported, "This member cannot be unpacked: " + held->members[one].stored + ".", held->where.text()};

        if (raw.emplace(held->raw[one], one).second) wanted.push_back(held->raw[one]);
    }

    const fs::File file = co_await held->files->open(held->where, fs::Mode::read);

    co_return std::make_unique<Translated>(co_await held->by->unpacked(held->listed, file, std::move(wanted)), std::move(raw));
}

// The bytes `part` of the file `member` (a place among `members()`), unpacked from its start; past
// its end, fewer or none.
Task<Bytes> Archive::read(std::size_t member, fs::Range part) const {
    const std::unique_ptr<Unpacking> unpacking = co_await unpacked({member});
    Bytes made;
    std::uint64_t at = 0;

    if (!(co_await unpacking->next())) co_return made;

    while (!part.much || made.size() < *part.much) {
        std::optional<Bytes> some = co_await unpacking->more();

        if (!some) break;

        const std::uint64_t end = at + some->size();

        if (end > part.from) {
            const auto skip = static_cast<std::size_t>(part.from > at ? part.from - at : 0);
            const std::size_t room = part.much ? static_cast<std::size_t>(*part.much - made.size()) : some->size();
            const std::size_t take = std::min(room, some->size() - skip);

            made.insert(made.end(), some->begin() + static_cast<std::ptrdiff_t>(skip), some->begin() + static_cast<std::ptrdiff_t>(skip + take));
        }

        at = end;
    }

    co_return made;
}

// Whether the archive's readers write its format, so that it can be written anew.
bool Archive::writable() const { return held_ != nullptr && held_->by->writes(held_->format); }

// The archive written anew into `into` (on the files it was read from) by `changes`, in its own
// format: its members kept in one pass through it (unpacked and packed again) under their new
// names, the folders made, the files and folders added read from `sources`, a member replaced by
// one added under its name; bytes counted in `progress`. Gives the members left out (those that
// cannot be unpacked, and links among what is added). The archive itself stays as it was. Throws
// `Trouble`: unsupported for a format no reader writes and for an archive with encrypted members
// opened without their password, exists when `into` is taken, and what reading and writing meet;
// nothing is left at `into` then. An encrypted archive is encrypted again, by the password it was
// opened with and in its own way (any AES as AES-256), all its members now, and its names too when
// they were hidden.
Task<std::vector<Member>> Archive::rewritten(std::vector<Change> changes, Path into, Port<fs::Files> sources, Progress* progress) const {
    if (held_ == nullptr) throw Trouble{Kind::other, "The archive is empty."};

    return [](std::shared_ptr<Held> held, std::vector<Change> given, Path target, Port<fs::Files> from, Progress* counted) -> Task<std::vector<Member>> {
        Repacking repacking{held, given, std::move(from), counted};

        co_await elsewhere(pool(), write_whole(held->files, Port<Archiving>{held->by}, held->format, std::move(target), repacking, held->listed->encryption != Encryption::none ? held->lock : std::nullopt));

        co_return repacking.left();
    }(held_, std::move(changes), std::move(into), std::move(sources), progress);
}

// The format of an archive by the end of `name`: .zip; .7z; .rar; .tar; .tar.gz and .tgz; .tar.xz
// and .txz; .tar.bz2, .tbz2 and .tbz; .tar.zst and .tzst. Nothing for any other name, whatever the
// file holds; whether a reader reads it is the reader's to say.
std::optional<Format> format_of(const Path& name) {
    std::string lower{name.name()};

    std::transform(lower.begin(), lower.end(), lower.begin(), [](char one) { return one >= 'A' && one <= 'Z' ? static_cast<char>(one - 'A' + 'a') : one; });

    const auto ends = [&lower](std::string_view tail) { return lower.size() > tail.size() && lower.ends_with(tail); };

    if (ends(".zip")) return Format::zip;

    if (ends(".7z")) return Format::sevenzip;

    if (ends(".rar")) return Format::rar;

    if (ends(".tar.gz") || ends(".tgz")) return Format::tar_gzip;

    if (ends(".tar.xz") || ends(".txz")) return Format::tar_xz;

    if (ends(".tar.bz2") || ends(".tbz2") || ends(".tbz")) return Format::tar_bzip2;

    if (ends(".tar.zst") || ends(".tzst")) return Format::tar_zstd;

    if (ends(".tar")) return Format::tar;

    return std::nullopt;
}

// A new archive of `format` written into `into` on `files` by `archiving` from `pieces` (files and
// folders with everything under them, each under its name inside the archive), the bytes counted in
// `progress`, encrypted by `lock` when there is one; written beside first and moved into place.
// Gives what was left out (links). Throws `Trouble`: unsupported for a format the readers do not
// write, or do not encrypt as `lock` says, exists when `into` is taken, and what reading and
// writing meet; nothing is left at `into` then.
Task<std::vector<Member>> packed(Path into, Format format, std::vector<Piece> pieces, Port<fs::Files> files, Port<Archiving> archiving, Progress* progress, std::optional<Lock> lock) {
    const Wiping wiping{lock};
    std::vector<Change> changes;

    for (Piece& one : pieces) changes.push_back(Change{Change::Kind::add, std::move(one.inner), std::move(one.from), {}});

    Repacking repacking{nullptr, changes, files, progress};

    co_await elsewhere(pool(), write_whole(files, archiving, format, std::move(into), repacking, lock));

    co_return repacking.left();
}

// The archive at `where` on `files` opened by `archiving` and its table read on the pool
// (`archive_at`), with `password` for an encrypted one.
Task<Archive> opened(Path where, Port<fs::Files> files, Port<Archiving> archiving, std::optional<std::string> password) {
    co_return co_await elsewhere(pool(), archive_at(std::move(where), std::move(files), std::move(archiving), std::move(password)));
}

// What gzip files hold, unpacked as their bytes come, member after member (`feed`); the end of a
// member's stream is `ended`. Damage, a wrong CRC-32 or size among it, throws `Trouble`
// (malformed), as hostile bytes may come.
struct Gunzip::Held {
    inflating::Inflater inflater{inflating::Wrapping::gzip};
};

// A gzip stream not yet fed.
Gunzip::Gunzip() : held_(std::make_unique<Held>()) {}

Gunzip::~Gunzip() = default;

Gunzip::Gunzip(Gunzip&& other) noexcept = default;

Gunzip& Gunzip::operator=(Gunzip&& other) noexcept = default;

// What `given`, the next bytes of the stream, unpack to.
Bytes Gunzip::feed(std::span<const std::byte> given) { return held_->inflater.feed(given); }

// Whether the stream fed so far ends where a member ends.
bool Gunzip::ended() const { return held_->inflater.ended(); }

// `given` as one gzip member: our own deflate inside, without a name or a time, its CRC-32 and size
// after it.
Bytes gzipped(std::span<const std::byte> given) {
    const Bytes wrapped = deflating::deflated(given);
    Bytes made{std::byte{0x1F}, std::byte{0x8B}, std::byte{8}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0xFF}};

    made.insert(made.end(), wrapped.begin() + 2, wrapped.end() - 4);

    const auto put = [&made](std::uint32_t value) {
        for (int shift = 0; shift < 32; shift += 8) made.push_back(static_cast<std::byte>((value >> shift) & 0xFFU));
    };

    put(inflating::crc32(0, given));
    put(static_cast<std::uint32_t>(given.size()));

    return made;
}

}
