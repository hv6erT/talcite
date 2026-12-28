#include <algorithm>
#include <exception>
#include <memory>
#include <type_traits>
#include <utility>

#include "tal/executor.hpp"
#include "tal/fs.hpp"
#include "tal/task.hpp"

#include "core.hpp"
#include "offload.hpp"

// The disk of the system as the `Files` port: every operation goes to the pool for calls that block
// (`io`) and comes back to the executor it was called on, around the synchronous core ported from
// talcite. The adapter checks first what the trials of the port expect of every adapter alike (a
// relative path is malformed, a root stays, a read-only file is not replaced even for root), and
// leaves the rest to the system, whose errors become troubles of their kind (`core::kind_of`).

namespace tal::platform {

namespace {


// A path the disk takes: absolute, in the system's form.
[[nodiscard]] path absolute(const Path& given) {
    if (!given.absolute()) throw Trouble{::tal::Kind::malformed, given.text() + " is not an absolute path.", given.text()};

    return core::native(given);
}

// The type of an entry in the port's terms.
[[nodiscard]] fs::Type typed(platform::Kind kind) {
    switch (kind) {
        case platform::Kind::file: return fs::Type::file;
        case platform::Kind::folder: return fs::Type::folder;
        case platform::Kind::link: return fs::Type::link;
        case platform::Kind::device: return fs::Type::device;
        default: return fs::Type::other;
    }
}

// An entry of the core in the port's terms, shown under `shown`.
[[nodiscard]] fs::Entry entered(const Entry& one, const Path& shown) {
    fs::Entry made;

    made.where = shown;
    made.type = typed(one.kind);
    made.reach = one.attributes.stale ? fs::Type::other : typed(one.reach == platform::Kind::none ? one.kind : one.reach);
    made.size = one.kind == platform::Kind::file ? one.size : 0;
    made.modified = std::chrono::floor<std::chrono::system_clock::duration>(one.modified);

    if (one.created) made.created = std::chrono::floor<std::chrono::system_clock::duration>(*one.created);
    made.attributes = fs::Attributes{one.attributes.hidden, one.attributes.readonly, one.attributes.system, one.attributes.executable};

    if (one.target) made.target = core::told(*one.target);

#ifndef _WIN32
    if (one.rights != std::filesystem::perms::unknown) made.rights = static_cast<std::uint16_t>(static_cast<unsigned>(one.rights) & 07777U);
#endif

    return made;
}

// The conflict rule of the port in the core's terms.
[[nodiscard]] Conflict conflicted(fs::Conflict how) {
    switch (how) {
        case fs::Conflict::fail: return Conflict::fail;
        case fs::Conflict::skip: return Conflict::skip;
        case fs::Conflict::rename: return Conflict::rename;
        case fs::Conflict::replace: return Conflict::overwrite;
    }

    return Conflict::fail;
}

// The entries of a folder, in order of the bytes of their names as the memory gives them.
[[nodiscard]] std::vector<Entry> listed(const path& folder) {
    std::vector<Entry> found = core::list_whole_at(folder);

    std::sort(found.begin(), found.end(), [](const Entry& one, const Entry& two) {
        return core::told(one.where.filename()).stored() < core::told(two.where.filename()).stored();
    });

    return found;
}

// A folder that must be there, as the system reaches it: itself, or where a link to a folder
// leads. Missing when nothing is there, of the wrong type when a file is.
[[nodiscard]] path folder_there(const path& where) {
    const platform::Kind kind = core::kind_at(where);

    if (kind == platform::Kind::none) throw ::tal::Trouble{::tal::Kind::missing, "There is no such folder.", core::told(where).text()};

    if (kind == platform::Kind::folder) return where;

    if (kind == platform::Kind::link && core::entry_at(where).reach == platform::Kind::folder) return core::canonical_at(where);

    throw ::tal::Trouble{::tal::Kind::other, "Not a folder.", core::told(where).text()};
}

#ifndef _WIN32

// Gives the right to run to whoever may read the entry, or takes it from all.
void set_runnable(const path& where, bool given) {
    using std::filesystem::perms;

    std::error_code trouble;
    const perms rights = std::filesystem::status(where, trouble).permissions();

    if (trouble) throw ::tal::Trouble{trouble, "Cannot read the rights.", core::told(where).text()};

    perms made = rights & ~(perms::owner_exec | perms::group_exec | perms::others_exec);

    if (given) {
        if ((rights & perms::owner_read) != perms::none) made |= perms::owner_exec;
        if ((rights & perms::group_read) != perms::none) made |= perms::group_exec;
        if ((rights & perms::others_read) != perms::none) made |= perms::others_exec;
    }

    std::filesystem::permissions(where, made, trouble);

    if (trouble) throw ::tal::Trouble{trouble, "Cannot set the rights.", core::told(where).text()};
}

#endif

// Where an entry goes by the conflict rule, as the memory settles it, and the rule left for the
// core: the target when it is free, none to skip, a free name beside it, or the target replaced
// whole. A file replaced by a file is left to the core, which writes beside it and renames over
// it, so the old file stays until the new one is whole; anything else that is replaced is taken
// away first, since the core would merge a folder into a folder until the first file that clashes.
std::pair<std::optional<path>, Conflict> settled(const path& source, const path& target, fs::Conflict how) {
    const platform::Kind there = core::kind_at(target);

    if (there == platform::Kind::none) return {target, Conflict::fail};

    switch (how) {
        case fs::Conflict::fail: throw ::tal::Trouble{::tal::Kind::exists, "The target already exists.", core::told(target).text()};
        case fs::Conflict::skip: return {std::nullopt, Conflict::fail};
        case fs::Conflict::rename: return {core::settled_on(target, Conflict::rename), Conflict::fail};
        case fs::Conflict::replace: break;
    }

    if (there == platform::Kind::file && core::kind_at(source) == platform::Kind::file) return {target, Conflict::overwrite};

    core::erase_whole(target);

    return {target, Conflict::fail};
}

// A root, which no operation takes away, moves or changes.
void check_not_root(const Path& given, std::string_view what) {
    if (given.root()) throw Trouble{::tal::Kind::denied, given.text() + " cannot be " + std::string{what} + ".", given.text()};
}

// Appends the entries below the folder, each folder before what it holds, links not followed. A
// folder is gone into by a copy of its path: what it holds goes into `found` too and may move it.
void append_below(const Path& shown, const path& folder, std::vector<fs::Entry>& found) {
    for (const Entry& one : listed(folder)) {
        if (core::stopped()) throw Cancelled{};

        found.push_back(entered(one, shown / core::told(one.where.filename()).stored()));

        if (one.kind != platform::Kind::folder) continue;

        const Path inside = found.back().where;

        append_below(inside, one.where, found);
    }
}

// A file kept open on the disk.
class Opening : public fs::Opened {
public:
    // The file the core opened.
    explicit Opening(std::shared_ptr<Handle> held) : held_(std::move(held)) {}

    // Closes the file on a thread of the pool for blocking calls: closing a file of a slow or
    // sleeping share waits on the server, and the loop letting the file go must not wait with it.
    ~Opening() override {
        io().post([held = std::move(held_)]() mutable { held.reset(); });
    }

    // At most `most` bytes from `at`.
    Task<Bytes> read(std::uint64_t at, std::size_t most) override {
        return offloaded([held = held_, at, most] { return core::read_at(*held, at, most); });
    }

    // Writes at `at`, or at the end when appending; a file open to read refuses.
    Task<void> write(std::uint64_t at, Bytes what) override {
        return offloaded([held = held_, at, what = std::move(what)] {
            if (held->mode == Mode::read) throw ::tal::Trouble{::tal::Kind::denied, "The file is open for reading only.", core::told(held->where).text()};

            (void)core::write_at(*held, at, what);
        });
    }

    // The size of the file now.
    [[nodiscard]] Task<std::uint64_t> size() override {
        return offloaded([held = held_] { return std::uint64_t{core::sized(*held)}; });
    }

    // Waits until what was written is on the medium.
    Task<void> flush() override {
        return offloaded([held = held_] { core::sync_at(*held); });
    }

private:
    std::shared_ptr<Handle> held_;
};

// The listing of a folder of the disk a part at a time: each portion read in the background from
// where the one before ended (`core::Reader`), the folder opened with the first.
class Portions : public fs::Listed, public std::enable_shared_from_this<Portions> {
public:
    Portions(Path folder, std::size_t most) : folder_(std::move(folder)), most_(std::max<std::size_t>(most, 1)) {}

    // Closes the folder opened on a thread of the pool for blocking calls, as `Opening` closes a
    // file: a listing let go on the loop (a read of a folder given up for another) never waits
    // there on a slow or sleeping share.
    ~Portions() override {
        if (reader_ != nullptr) io().post([reader = std::move(reader_)]() mutable { reader.reset(); });
    }

    // The next portion, in the order the system gives the entries; none at the end. One at a time.
    Task<std::vector<fs::Entry>> next() override {
        if (over_) co_return std::vector<fs::Entry>{};

        if (busy_) throw Trouble{::tal::Kind::busy, "The folder is being listed already.", folder_.text()};

        busy_ = true;

        const std::shared_ptr<Portions> self = shared_from_this();
        std::vector<fs::Entry> made;

        try {
            made = co_await offloaded([self] { return self->read(); });
        } catch (...) {
            busy_ = false;
            over_ = true;
            throw;
        }

        busy_ = false;

        if (made.empty()) over_ = true;

        co_return made;
    }

private:
    // The next portion, read on the thread of the work: the folder opened the first time.
    std::vector<fs::Entry> read() {
        if (reader_ == nullptr) reader_ = std::make_unique<core::Reader>(folder_there(absolute(folder_)));

        std::vector<fs::Entry> found;

        for (const Entry& one : reader_->more(most_)) found.push_back(entered(one, folder_ / core::told(one.where.filename()).stored()));

        return found;
    }

    Path folder_;
    std::size_t most_;
    std::unique_ptr<core::Reader> reader_;
    bool busy_ = false;
    bool over_ = false;
};

// The system's disk.
class Disk : public fs::Files {
public:
    // The adapter's name.
    [[nodiscard]] std::string_view name() const override { return "disk"; }

    // The entries directly inside a folder, in order of name.
    [[nodiscard]] Task<std::vector<fs::Entry>> list(const Path& folder) override {
        return offloaded([folder] {
            const path where = folder_there(absolute(folder));

            std::vector<fs::Entry> found;

            for (const Entry& one : listed(where)) found.push_back(entered(one, folder / core::told(one.where.filename()).stored()));

            return found;
        });
    }

    // The entries directly inside a folder in portions of at most `most`, as the system gives them.
    [[nodiscard]] fs::Listing listing(const Path& folder, std::size_t most) override { return fs::Listing{std::make_shared<Portions>(folder, most)}; }

    // Every entry below a folder, each folder before what it holds; links are not followed.
    Task<std::vector<fs::Entry>> walk(const Path& folder) override {
        return offloaded([folder] {
            const path where = folder_there(absolute(folder));

            std::vector<fs::Entry> found;

            append_below(folder, where, found);

            return found;
        });
    }

    // The entry itself, none where there is none (or none the system tells of); a link is looked
    // at, not followed.
    Task<std::optional<fs::Entry>> look(const Path& one) override {
        return offloaded([one]() -> std::optional<fs::Entry> {
            const path where = absolute(one);
            const Entry found = core::entry_at(where);

            if (found.kind == platform::Kind::none) return std::nullopt;

            return entered(found, one);
        });
    }

    // The bytes of a file, or of the part of it asked for; none where there is no such entry.
    Task<std::optional<Bytes>> read(const Path& file, fs::Range part) override {
        return offloaded([file, part]() -> std::optional<Bytes> {
            const path where = absolute(file);
            const platform::Kind kind = core::kind_at(where);

            if (kind == platform::Kind::none) return std::nullopt;

            if (kind == platform::Kind::folder) throw ::tal::Trouble{::tal::Kind::other, "Not a file.", core::told(where).text()};

            if (part.from == 0 && !part.much) return core::read_whole(where);

            const std::shared_ptr<Handle> held = core::open_at(where, Mode::read);
            const std::uint64_t size = core::sized(*held);
            const std::uint64_t from = std::min(part.from, size);
            const std::uint64_t much = std::min(part.much.value_or(size), size - from);

            return core::read_at(*held, from, static_cast<std::size_t>(much));
        });
    }

    // Writes a file whole, beside it and renamed over it when it is there, or put under its name
    // whole when atomic; a read-only file refuses to be replaced, whoever runs the program.
    Task<void> write(const Path& file, Bytes what, fs::Writing how) override {
        return offloaded([file, what = std::move(what), how] {
            const path where = absolute(file);

            if (file.root() || core::kind_at(where) == platform::Kind::folder) throw ::tal::Trouble{::tal::Kind::other, "Not a file.", core::told(where).text()};

            (void)folder_there(where.parent_path());

            if (how.conflict == fs::Conflict::replace && core::kind_at(where) == platform::Kind::file && core::attributes_at(where).readonly)
                throw ::tal::Trouble{::tal::Kind::denied, "The file is read-only.", core::told(where).text()};

            (void)core::write_whole(where, what, conflicted(how.conflict), how.rights, how.atomic);
        });
    }

    // Opens a file as asked; a read-only file opens only to read.
    Task<fs::File> open(const Path& file, fs::Mode how) override {
        return offloaded([file, how] {
            const path where = absolute(file);
            const platform::Kind found = core::kind_at(where);

            if (file.root() || found == platform::Kind::folder) throw ::tal::Trouble{::tal::Kind::other, "Not a file.", core::told(where).text()};

            if (how != fs::Mode::read && found == platform::Kind::file && core::attributes_at(where).readonly)
                throw ::tal::Trouble{::tal::Kind::denied, "The file is read-only.", core::told(where).text()};

            if (how != fs::Mode::read && found == platform::Kind::none) (void)folder_there(where.parent_path());

            const Mode mode = how == fs::Mode::read        ? Mode::read
                              : how == fs::Mode::write     ? Mode::write
                              : how == fs::Mode::truncate  ? Mode::truncate
                              : how == fs::Mode::exclusive ? Mode::exclusive
                                                           : Mode::append;

            return fs::File{std::make_shared<Opening>(core::open_at(where, mode))};
        });
    }

    // Makes a folder and every missing folder on the way to it.
    Task<void> make(const Path& folder) override {
        return offloaded([folder] { core::make_folder_at(absolute(folder)); });
    }

    // Moves an entry with all it holds; across media entry by entry, counting bytes in the progress
    // and resting while the pause is held.
    Task<void> move(const Path& from, const Path& to, fs::Moving moving) override {
        return offloaded([from, to, how = moving.conflict, progress = moving.progress, pause = moving.pause] {
            const core::Resting resting{pause};
            const path source = absolute(from);
            const path target = absolute(to);

            check_not_root(from, "moved");

            if (core::kind_at(source) == platform::Kind::none) throw ::tal::Trouble{::tal::Kind::missing, "Nothing to move.", core::told(source).text()};

            (void)folder_there(target.parent_path());

            if (to.within(from) && !to.same(from)) throw ::tal::Trouble{::tal::Kind::other, "A folder cannot go inside itself.", core::told(target).text()};

            if (to.same(from)) return;

            if (how == fs::Conflict::replace && from.within(to))
                throw ::tal::Trouble{::tal::Kind::other, "The target holds what would replace it.", core::told(target).text()};

            const auto [into, left] = settled(source, target, how);

            if (into) core::move_whole(source, *into, left, progress);
        });
    }

    // Copies an entry with all it holds, counting bytes in the progress and resting while the
    // pause is held.
    Task<void> copy(const Path& from, const Path& to, fs::Copying how) override {
        return offloaded([from, to, how] {
            const core::Resting resting{how.pause};
            const path source = absolute(from);
            const path target = absolute(to);

            check_not_root(from, "copied whole");

            if (core::kind_at(source) == platform::Kind::none) throw ::tal::Trouble{::tal::Kind::missing, "Nothing to copy.", core::told(source).text()};

            (void)folder_there(target.parent_path());

            if (to.same(from)) throw ::tal::Trouble{::tal::Kind::exists, "The copy would be the entry itself.", core::told(target).text()};

            if (to.within(from)) throw ::tal::Trouble{::tal::Kind::other, "A folder cannot go inside itself.", core::told(target).text()};

            if (how.conflict == fs::Conflict::replace && from.within(to))
                throw ::tal::Trouble{::tal::Kind::other, "The target holds what would replace it.", core::told(target).text()};

            const auto [into, left] = settled(source, target, how.conflict);

            if (into) core::copy_whole(source, *into, how.progress, left);
        });
    }

    // Removes an entry: a folder that holds anything only when deep, into the trash when asked.
    Task<void> remove(const Path& what, fs::Removing how) override {
        return offloaded([what, how] {
            const path where = absolute(what);
            const platform::Kind found = core::kind_at(where);

            check_not_root(what, "removed");

            if (found == platform::Kind::none) throw ::tal::Trouble{::tal::Kind::missing, "There is no such entry.", core::told(where).text()};

            if (!how.deep && found == platform::Kind::folder && !core::list_whole_at(where).empty())
                throw ::tal::Trouble{::tal::Kind::other, "The folder is not empty.", core::told(where).text()};

            if (how.trash) {
                (void)core::trashed_at(where);
            } else {
                core::erase_whole(where);
            }
        });
    }

    // Throws an entry with all it holds into the system's trash, telling where the trash keeps it
    // (nothing when the system did not say).
    [[nodiscard]] Task<fs::Trashed> trash(const Path& what) override {
        return offloaded([what] {
            const path where = absolute(what);

            check_not_root(what, "removed");

            if (core::kind_at(where) == platform::Kind::none) throw ::tal::Trouble{::tal::Kind::missing, "There is no such entry.", core::told(where).text()};

            const path kept = core::trashed_at(where);

            return fs::Trashed{what, kept.empty() ? Path{} : core::told(kept)};
        });
    }

    // Gives an entry back from the system's trash to where it was, by the conflict rule `how` when
    // the place is taken, and forgets the trash's record of it; the folder it was in must be there.
    // Without a place in the trash nothing can come back.
    Task<void> restore(const fs::Trashed& one, fs::Conflict how) override {
        return offloaded([one, how] {
            if (one.kept.empty()) throw ::tal::Trouble{::tal::Kind::unsupported, "The trash did not say where it keeps this.", core::told(absolute(one.from)).text()};

            const path source = absolute(one.kept);
            const path target = absolute(one.from);

            if (core::kind_at(source) == platform::Kind::none) throw ::tal::Trouble{::tal::Kind::missing, "It is no longer in the trash.", core::told(source).text()};

            (void)folder_there(target.parent_path());

            const auto [into, left] = settled(source, target, how);

            if (!into) return;

            core::move_whole(source, *into, left);
            core::forget_trashed_at(source);
        });
    }

    // What the system's trash holds, from every local medium: each entry where the trash keeps it,
    // as large as all it holds (a folder by the trash's word, or else by its files counted), with
    // where it was and when it was thrown away. An entry that cannot be looked at is passed.
    [[nodiscard]] Task<std::vector<fs::Binned>> binned() override {
        return offloaded([] {
            std::vector<fs::Binned> made;

            for (const Thrown& one : core::thrown_at()) {
                if (core::stopped()) throw Cancelled{};

                const Entry found = core::entry_at(one.kept);

                if (found.kind == platform::Kind::none) continue;

                const Path kept = core::told(one.kept);
                fs::Binned listed{fs::Trashed{core::told(one.from), kept}, entered(found, kept), std::chrono::time_point_cast<std::chrono::system_clock::duration>(one.when)};

                if (found.kind == platform::Kind::folder) {
                    if (one.size) {
                        listed.entry.size = *one.size;
                    } else {
                        listed.entry.size = 0;

                        for (const Entry& below : core::walk_at(one.kept))
                            if (below.kind == platform::Kind::file) listed.entry.size += below.size;
                    }
                }

                made.push_back(std::move(listed));
            }

            return made;
        });
    }

    // Removes an entry of the system's trash for good, with all it holds and the trash's record of
    // it.
    Task<void> erase(const fs::Trashed& one) override {
        return offloaded([one] {
            if (one.kept.empty()) throw ::tal::Trouble{::tal::Kind::unsupported, "The trash did not say where it keeps this.", core::told(absolute(one.from)).text()};

            const path kept = absolute(one.kept);

            if (core::kind_at(kept) == platform::Kind::none) throw ::tal::Trouble{::tal::Kind::missing, "It is no longer in the trash.", core::told(kept).text()};

            core::erase_whole(kept);
            core::forget_trashed_at(kept);
        });
    }

    // Watches the records of the user's trashes that are there, as one watch: an entry thrown in,
    // given back or removed changes its record.
    Task<fs::Watch> watch_trash() override {
        return offloaded([] { return fs::Watch{core::watched_together(core::trash_records_at())}; });
    }

    // Changes the attributes, the time or the rights of an entry; Windows has no rights to set.
    Task<void> change(const Path& what, fs::Changing how) override {
        return offloaded([what, how] {
            const path where = absolute(what);

            check_not_root(what, "changed");

            if (core::kind_at(where) == platform::Kind::none) throw ::tal::Trouble{::tal::Kind::missing, "There is no such entry.", core::told(where).text()};

            if (how.attributes) {
                Attributes given = core::attributes_at(where);

                given.hidden = how.attributes->hidden;
                given.readonly = how.attributes->readonly;
                given.system = how.attributes->system;
                given.executable = how.attributes->executable;
                core::set_attributes_at(where, given);

#ifndef _WIN32
                // POSIX keeps the right to run in the rights: given to whoever may read, or taken
                // from all. Windows tells a program by its extension and has nothing to set.
                set_runnable(where, how.attributes->executable);
#endif
            }

            if (how.modified) core::stamp_at(where, std::chrono::time_point_cast<std::chrono::nanoseconds>(*how.modified));

            if (how.rights) {
#ifdef _WIN32
                throw ::tal::Trouble{::tal::Kind::unsupported, "Windows has no POSIX rights.", core::told(where).text()};
#else
                std::error_code trouble;

                std::filesystem::permissions(where, static_cast<std::filesystem::perms>(*how.rights), trouble);

                if (trouble) throw ::tal::Trouble{trouble, "Cannot set the rights.", core::told(where).text()};
#endif
            }
        });
    }

    // Makes a link at `where` leading to `onto`, which need not be there.
    Task<void> link(const Path& where, const Path& onto) override {
        return offloaded([where, onto] {
            const path at = absolute(where);

            (void)folder_there(at.parent_path());

            if (core::kind_at(at) != platform::Kind::none) throw ::tal::Trouble{::tal::Kind::exists, "The entry exists already.", core::told(at).text()};

            core::link_at(at, core::native(onto), false);
        });
    }

    // The path with every link resolved; it must lead somewhere.
    [[nodiscard]] Task<Path> canonical(const Path& one) override {
        return offloaded([one] {
            const path where = absolute(one);
            std::error_code trouble;

            if (!std::filesystem::exists(core::long_form(where), trouble)) throw ::tal::Trouble{::tal::Kind::missing, "The path leads nowhere.", core::told(where).text()};

            return core::told(core::canonical_at(where));
        });
    }

    // The volume holding a path.
    [[nodiscard]] Task<fs::Volume> volume(const Path& one) override {
        return offloaded([one] {
            const path asked = absolute(one);
            Volume found = core::volume_at(core::mounting_at(asked));

#ifndef _WIN32
            // The list of roots leaves out mounts of the system (a squashfs, say), whose medium
            // decides all the same whether the path takes writing.
            found.readonly = found.readonly || core::unwritable_at(asked);
#endif

            return described(found);
        });
    }

    // Every volume of the system.
    [[nodiscard]] Task<std::vector<fs::Volume>> volumes() override {
        return offloaded([] {
            std::vector<fs::Volume> found;

            for (const path& root : core::roots_at()) found.push_back(described(core::volume_at(root)));

            return found;
        });
    }

    // A known folder, when it is there.
    [[nodiscard]] Task<std::optional<Path>> known(fs::Known which) override {
        return offloaded([which]() -> std::optional<Path> {
            const std::optional<path> found = core::known_at(which);

            if (!found) return std::nullopt;

            return core::told(*found);
        });
    }

    // Watches a folder that is there; its changes come from the system as they happen. Reaching
    // the folder and setting the watch block on a slow or sleeping share, so they go to the pool
    // for such calls.
    Task<fs::Watch> watch(const Path& folder, bool deep) override {
        return offloaded([folder, deep] { return fs::Watch{core::watched(folder_there(absolute(folder)), deep)}; });
    }

    // The shares the system is connected to or remembers (`fs::connections`).
    [[nodiscard]] Task<std::vector<fs::Connection>> connections() override { return fs::connections(); }

    // The path of a share, with the login the system holds (`fs::reach`).
    Task<Path> reach(fs::Share one) override { return fs::reach(std::move(one)); }

    // Connects to a share, the system asking for a login in its own window (`fs::connect`).
    [[nodiscard]] Task<Path> connect(fs::Share one, bool again) override { return fs::connect(std::move(one), again); }

    // Connects to a share with the login given, remembered by the system when asked
    // (`fs::connect`); the password is wiped.
    [[nodiscard]] Task<Path> connect(fs::Share one, std::string user, std::string password, bool remember) override {
        return fs::connect(std::move(one), std::move(user), std::move(password), remember);
    }

    // The shares of a server (`fs::shares`).
    [[nodiscard]] Task<std::vector<std::string>> shares(fs::Share server) override { return fs::shares(std::move(server)); }

private:
    // A volume of the core in the port's terms.
    [[nodiscard]] static fs::Volume described(const Volume& one) {
        return fs::Volume{core::told(one.where),
                          one.source.empty() ? std::string{} : core::told(one.source).text(),
                          one.label,
                          one.format,
                          one.mount == Mount::remote,
                          one.mount == Mount::removable || one.mount == Mount::optical,
                          one.space.total,
                          one.space.free,
                          one.ejectable,
                          one.readonly};
    }
};

}

}

namespace tal::fs {

// The built-in adapter of the port: the system's disk, one for the whole program.
std::shared_ptr<Files> Files::builtin() {
    static const std::shared_ptr<Files> made = std::make_shared<platform::Disk>();

    return made;
}

}
