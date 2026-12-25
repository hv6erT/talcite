#include <algorithm>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include "tal/archive.hpp"
#include "tal/crypto.hpp"
#include "tal/trouble.hpp"

// Archives as folders over other files: a path that leads through a file whose name says it is an
// archive a reader reads (`archive::format_of`, `Archiving::reads`) lies inside that archive, and
// reading it lists, looks at, reads and copies out the archive's members; the archive's file itself
// lists as the archive's root. Everything else goes to the files beneath as it is. Nothing inside
// an archive is written, moved or removed here: an archive changes whole, as its reader writes it.
// The table of each archive is read once and kept while its file stays as it was (its size and its
// last change). An archive locked by a password is read with it while a key to it lives
// (`unlock`); the password is wiped when the last key goes.

namespace tal::fs {

namespace {

// Where a path stands as to an archive: the archive's file, and the member's name inside it (empty
// for the archive's root).
struct Inside {
    Path archive;
    Path inner;
};

// The entry of the member `one` of the archive at `archive`, by its place inside it.
[[nodiscard]] Entry entry_of(const Path& archive, const archive::Member& one) {
    Entry made;

    made.where = archive / one.name.stored();
    made.type = one.type;
    made.reach = one.type;
    made.size = one.size;
    made.modified = one.modified;
    made.rights = one.rights;

    return made;
}

// The refusal of a change inside an archive, which changes whole.
[[nodiscard]] Trouble unchanged(const Path& where) { return Trouble{Kind::unsupported, "An archive changes only whole.", where.text()}; }

// A file of an archive kept open for reading, by one reader at a time: its bytes come from the
// archive's reader in order, so a read further on goes on from where the last stopped, and a read
// further back unpacks the member again from its start.
class Unpacked final : public Opened {
public:
    // The member `member` of `archive`, `size` bytes long.
    Unpacked(archive::Archive archive, std::size_t member, std::uint64_t size) : archive_(std::move(archive)), member_(member), size_(size) {}

    // At most `most` bytes from `at`; fewer at the end.
    Task<Bytes> read(std::uint64_t at, std::size_t most) override {
        if (stream_ == nullptr || at < at_) {
            stream_ = co_await archive_.unpacked({member_});
            at_ = 0;
            waiting_.clear();

            if (!(co_await stream_->next())) co_return Bytes{};
        }

        Bytes made;

        while (made.size() < most) {
            if (waiting_.empty()) {
                std::optional<Bytes> some = co_await stream_->more();

                if (!some) break;

                waiting_ = std::move(*some);
            }

            if (at > at_) {
                const auto skip = static_cast<std::size_t>(std::min<std::uint64_t>(at - at_, waiting_.size()));

                waiting_.erase(waiting_.begin(), waiting_.begin() + static_cast<std::ptrdiff_t>(skip));
                at_ += skip;

                continue;
            }

            const std::size_t take = std::min(most - made.size(), waiting_.size());

            made.insert(made.end(), waiting_.begin(), waiting_.begin() + static_cast<std::ptrdiff_t>(take));
            waiting_.erase(waiting_.begin(), waiting_.begin() + static_cast<std::ptrdiff_t>(take));
            at_ += take;
        }

        co_return made;
    }

    // Refused: a file of an archive is only read.
    Task<void> write(std::uint64_t at, Bytes what) override {
        (void)at;
        (void)what;

        throw Trouble{Kind::denied, "A file of an archive is only read.", archive_.where().text()};

        co_return;
    }

    // The member's size, as the archive says.
    Task<std::uint64_t> size() override { co_return size_; }

    // Nothing written, nothing to keep.
    Task<void> flush() override { co_return; }

private:
    archive::Archive archive_;
    std::size_t member_;
    std::uint64_t size_;
    std::unique_ptr<archive::Unpacking> stream_;
    std::uint64_t at_ = 0;
    Bytes waiting_;
};

}

// A password an archive is read with while a key holds it: wiped when the last key goes, and the
// table read with it forgotten.
struct Archives::Key::Lock {
    Lock(std::weak_ptr<State> overlay, std::string named, const std::string& secret) : state(std::move(overlay)), key(std::move(named)), password(secret) {}

    ~Lock();

    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;

    std::weak_ptr<State> state;
    std::string key;
    std::string password;
};

// What the overlay keeps: the files beneath, the readers, each archive's table read (with the size
// and the last change of its file when it was read, and the lock it was read with, if any), and
// the locks of the archives unlocked.
struct Archives::State {
    struct Kept {
        std::uint64_t size = 0;
        std::chrono::system_clock::time_point modified;
        archive::Archive archive;
        bool unlocked = false;
        std::weak_ptr<Key::Lock> lock;
    };

    Port<Files> inner;
    Port<archive::Archiving> archiving;
    std::mutex guard;
    std::map<std::string, Kept> kept;
    std::map<std::string, std::weak_ptr<Key::Lock>> locks;

    // Where `one` stands as to an archive: the first file on its way (or `one` itself) whose name
    // says it is an archive the readers read, when such a file is there; none otherwise.
    [[nodiscard]] Task<std::optional<Inside>> inside(Path one) {
        std::vector<Path> way;

        for (Path at = one; !at.empty(); at = at.parent()) {
            way.push_back(at);

            if (at.root() || at.parent().same(at)) break;
        }

        for (auto at = way.rbegin(); at != way.rend(); ++at) {
            const std::optional<archive::Format> format = archive::format_of(*at);

            if (!format || !archiving->reads(*format)) continue;

            const std::optional<Entry> there = co_await inner->look(*at);

            if (!there || there->type != Type::file) continue;

            const std::string_view whole = one.stored();
            const std::string_view head = at->stored();
            Path made = whole.size() > head.size() ? Path{whole.substr(head.size() + 1)} : Path{};

            co_return Inside{*at, std::move(made)};
        }

        co_return std::nullopt;
    }

    // The archive at `where`, read with the password of its live lock, if it has one.
    [[nodiscard]] Task<archive::Archive> opened(Path where) {
        std::shared_ptr<Key::Lock> lock;

        {
            const std::lock_guard<std::mutex> held{guard};
            const auto found = locks.find(std::string{where.stored()});

            if (found != locks.end()) lock = found->second.lock();
        }

        co_return co_await opened(std::move(where), lock);
    }

    // The archive at `where` read with the password of `lock` (without one when there is no lock),
    // its table read now or kept from before while its file stays as it was and it was read the
    // same way.
    [[nodiscard]] Task<archive::Archive> opened(Path where, std::shared_ptr<Key::Lock> lock) {
        const std::optional<Entry> there = co_await inner->look(where);

        if (!there) throw Trouble{Kind::missing, "The archive is not there.", where.text()};

        const std::string key{where.stored()};

        {
            const std::lock_guard<std::mutex> held{guard};
            const auto found = kept.find(key);

            if (found != kept.end() && found->second.size == there->size && found->second.modified == there->modified && found->second.unlocked == (lock != nullptr) &&
                !found->second.lock.owner_before(lock) && !lock.owner_before(found->second.lock))
                co_return found->second.archive;
        }

        std::optional<std::string> password;

        if (lock != nullptr) password = lock->password;

        archive::Archive made = co_await archive::opened(where, inner, archiving, std::move(password));

        const std::lock_guard<std::mutex> held{guard};

        kept[key] = Kept{there->size, there->modified, made, lock != nullptr, lock};

        co_return made;
    }
};

// An overlay of archives as folders over `inner`, read by `archiving`.
Archives::Archives(Port<Files> inner, Port<archive::Archiving> archiving) : state_(std::make_shared<State>()) {
    state_->inner = std::move(inner);
    state_->archiving = std::move(archiving);
}

// The archive `one` lies in, or is, read; none for a path of no archive.
Task<std::optional<archive::Archive>> Archives::archive_of(const Path& one) {
    return [](std::shared_ptr<State> state, Path given) -> Task<std::optional<archive::Archive>> {
        const std::optional<Inside> at = co_await state->inside(given);

        if (!at) co_return std::nullopt;

        co_return co_await state->opened(at->archive);
    }(state_, one);
}

// The password wiped, and the overlay told that its lock is gone.
Archives::Key::Lock::~Lock() {
    crypto::wipe(password);

    const std::shared_ptr<State> held = state.lock();

    if (held == nullptr) return;

    const std::lock_guard<std::mutex> guarded{held->guard};
    const auto lock = held->locks.find(key);

    if (lock != held->locks.end() && lock->second.expired()) held->locks.erase(lock);

    const auto kept = held->kept.find(key);

    if (kept != held->kept.end() && kept->second.unlocked && kept->second.lock.expired()) held->kept.erase(kept);
}

// The same archives over the files `beneath`, which reach the same places another way (with other
// rights): read by the same readers, and those unlocked here now read there with the same keys,
// while they live.
std::shared_ptr<Archives> Archives::over(Port<Files> beneath) const {
    auto made = std::make_shared<Archives>(std::move(beneath), state_->archiving);
    const std::lock_guard<std::mutex> held{state_->guard};

    made->state_->locks = state_->locks;

    return made;
}

// A key to the archive at `archive` locked by `password`: the archive is read with the password
// while a copy of the key lives. The password is tried on the smallest member it locks (on the
// smallest file when the names are locked too), up to 64 KiB of it, or all of it when it is
// shorter, so that its CRC-32 is checked as well; in a 7z on one of the first, and up to 64 MiB,
// since nothing but that sum tells a wrong password there. Throws `Trouble`: denied when the password does
// not fit (damage met while trying it counts so too, since the old zip lock lets one wrong password
// in 256 through its check), unsupported when the archive's reader reads no passwords, and what
// reading the archive throws.
Task<Archives::Key> Archives::unlock(Path archive, std::string password) {
    const auto unlocking = [](std::shared_ptr<State> state, Path given, std::string secret) -> Task<Key> {
        Key made;

        made.lock_ = std::make_shared<Key::Lock>(state, std::string{}, secret);
        crypto::wipe(secret);

        const std::optional<Inside> at = co_await state->inside(given);

        if (!at || !at->inner.empty()) throw Trouble{Kind::other, "Not an archive.", given.text()};

        if (!state->archiving->decrypts(*archive::format_of(at->archive))) throw Trouble{Kind::unsupported, "The archive's reader reads no passwords.", given.text()};

        made.lock_->key = std::string{at->archive.stored()};

        std::optional<archive::Archive> plain;

        try {
            plain = co_await state->opened(at->archive, nullptr);
        } catch (const Trouble& trouble) {
            if (trouble.kind() != Kind::denied) throw;
        }

        const archive::Archive locked = co_await state->opened(at->archive, made.lock_);
        const std::vector<archive::Member>& members = locked.members();

        if (std::any_of(members.begin(), members.end(), [](const archive::Member& one) { return one.refusal == archive::Refusal::encrypted; }))
            throw Trouble{Kind::unsupported, "The archive's reader leaves members locked by the password.", given.text()};

        // In a 7z a member comes out only through those before it, so none far from its start is tried.
        const bool solid = locked.format() == archive::Format::sevenzip;
        constexpr std::uint64_t near = 64 * 1024 * 1024;
        std::uint64_t before_it = 0;
        std::optional<std::size_t> tried;

        for (std::size_t at_one = 0; at_one < members.size(); ++at_one) {
            if (members[at_one].type != Type::file) continue;

            if (solid && tried && before_it > near) break;

            before_it += members[at_one].size;

            if (plain) {
                const std::optional<std::size_t> before = plain->found(members[at_one].name);

                if (!before || plain->members()[*before].refusal != archive::Refusal::encrypted) continue;
            }

            if (!tried || members[at_one].size < members[*tried].size) tried = at_one;
        }

        if (tried) {
            const std::size_t most = solid ? static_cast<std::size_t>(near) : 64 * 1024;

            try {
                std::unique_ptr<archive::Unpacking> stream = co_await locked.unpacked({*tried});

                if (co_await stream->next()) {
                    std::size_t read = 0;

                    while (read < most) {
                        std::optional<Bytes> some = co_await stream->more();

                        if (!some) break;

                        read += some->size();
                    }
                }
            } catch (const Trouble& trouble) {
                if (trouble.kind() != Kind::malformed) throw;

                throw Trouble{Kind::denied, "The password does not fit the archive.", given.text()};
            }
        }

        const std::lock_guard<std::mutex> held{state->guard};

        state->locks[made.lock_->key] = made.lock_;

        co_return made;
    };

    Task<Key> made = unlocking(state_, std::move(archive), password);

    crypto::wipe(password);

    return made;
}

// The key to the archive at `archive` while one lives; an empty one otherwise.
Archives::Key Archives::key_of(const Path& archive) const {
    Key made;
    const std::lock_guard<std::mutex> held{state_->guard};
    const auto found = state_->locks.find(std::string{archive.stored()});

    if (found != state_->locks.end()) made.lock_ = found->second.lock();

    return made;
}

// The entries of `folder`: in an archive (its file being its root), the members right in it, those
// that cannot be unpacked too; elsewhere as the files beneath list them.
Task<std::vector<Entry>> Archives::list(const Path& folder) {
    return [](std::shared_ptr<State> state, Path given) -> Task<std::vector<Entry>> {
        const std::optional<Inside> at = co_await state->inside(given);

        if (!at) co_return co_await state->inner->list(given);

        const archive::Archive archive = co_await state->opened(at->archive);

        if (!at->inner.empty()) {
            const std::optional<std::size_t> found = archive.found(at->inner);

            if (!found) throw Trouble{Kind::missing, "There is no such folder in the archive.", given.text()};

            if (archive.members()[*found].type != Type::folder) throw Trouble{Kind::other, "Not a directory.", given.text()};
        }

        std::vector<Entry> made;

        for (const std::size_t one : archive.within(at->inner)) made.push_back(entry_of(at->archive, archive.members()[one]));

        co_return made;
    }(state_, folder);
}

// `folder` listed in portions: on the way through a name of an archive all at once (`list`, which
// tells an archive from a file of such a name), elsewhere as the files beneath list it.
Listing Archives::listing(const Path& folder, std::size_t most) {
    bool through = false;

    for (Path at = folder; !at.empty() && !through; at = at.parent()) {
        const std::optional<archive::Format> format = archive::format_of(at);

        through = format && state_->archiving->reads(*format);

        if (at.root() || at.parent().same(at)) break;
    }

    return through ? Files::listing(folder, most) : state_->inner->listing(folder, most);
}

// The whole tree below `folder`: in an archive every member under it, each folder before what it
// holds as the archive orders them; elsewhere as the files beneath walk it.
Task<std::vector<Entry>> Archives::walk(const Path& folder) {
    return [](std::shared_ptr<State> state, Path given) -> Task<std::vector<Entry>> {
        const std::optional<Inside> at = co_await state->inside(given);

        if (!at) co_return co_await state->inner->walk(given);

        const archive::Archive archive = co_await state->opened(at->archive);
        std::vector<Entry> made;
        std::vector<Path> waiting{at->inner};

        while (!waiting.empty()) {
            const Path here = std::move(waiting.back());

            waiting.pop_back();

            for (const std::size_t one : archive.within(here)) {
                const archive::Member& member = archive.members()[one];

                made.push_back(entry_of(at->archive, member));

                if (member.type == Type::folder) waiting.push_back(member.name);
            }
        }

        co_return made;
    }(state_, folder);
}

// The entry `one`: a member of an archive (its file being a file still), or what the files beneath
// say; none where there is none.
Task<std::optional<Entry>> Archives::look(const Path& one) {
    return [](std::shared_ptr<State> state, Path given) -> Task<std::optional<Entry>> {
        const std::optional<Inside> at = co_await state->inside(given);

        if (!at || at->inner.empty()) co_return co_await state->inner->look(given);

        const archive::Archive archive = co_await state->opened(at->archive);
        const std::optional<std::size_t> found = archive.found(at->inner);

        if (!found) co_return std::nullopt;

        co_return entry_of(at->archive, archive.members()[*found]);
    }(state_, one);
}

// The bytes `part` of `file`: of a member of an archive unpacked, elsewhere as the files beneath
// read them; none where there is no such file.
Task<std::optional<Bytes>> Archives::read(const Path& file, Range part) {
    return [](std::shared_ptr<State> state, Path given, Range wanted) -> Task<std::optional<Bytes>> {
        const std::optional<Inside> at = co_await state->inside(given);

        if (!at || at->inner.empty()) co_return co_await state->inner->read(given, wanted);

        const archive::Archive archive = co_await state->opened(at->archive);
        const std::optional<std::size_t> found = archive.found(at->inner);

        if (!found || archive.members()[*found].type == Type::folder) co_return std::nullopt;

        co_return co_await archive.read(*found, wanted);
    }(state_, file, part);
}

// Writes `file` beneath; refused inside an archive.
Task<void> Archives::write(const Path& file, Bytes what, Writing how) {
    return [](std::shared_ptr<State> state, Path given, Bytes bytes, Writing writing) -> Task<void> {
        if (co_await state->inside(given.parent())) throw unchanged(given);

        co_await state->inner->write(given, std::move(bytes), writing);
    }(state_, file, std::move(what), how);
}

// Opens `file`: a member of an archive for reading alone, anything else as the files beneath open
// it.
Task<File> Archives::open(const Path& file, Mode how) {
    return [](std::shared_ptr<State> state, Path given, Mode mode) -> Task<File> {
        const std::optional<Inside> at = co_await state->inside(given);

        if (!at || at->inner.empty()) co_return co_await state->inner->open(given, mode);

        if (mode != Mode::read) throw unchanged(given);

        const archive::Archive archive = co_await state->opened(at->archive);
        const std::optional<std::size_t> found = archive.found(at->inner);

        if (!found || archive.members()[*found].type == Type::folder) throw Trouble{Kind::missing, "There is no such file in the archive.", given.text()};

        co_return File{std::make_shared<Unpacked>(archive, *found, archive.members()[*found].size)};
    }(state_, file, how);
}

// Makes `folder` beneath; refused inside an archive.
Task<void> Archives::make(const Path& folder) {
    return [](std::shared_ptr<State> state, Path given) -> Task<void> {
        if (co_await state->inside(given)) throw unchanged(given);

        co_await state->inner->make(given);
    }(state_, folder);
}

// Moves beneath; refused out of an archive or into one.
Task<void> Archives::move(const Path& from, const Path& to, Moving how) {
    return [](std::shared_ptr<State> state, Path source, Path target, Moving moving) -> Task<void> {
        if (co_await state->inside(source)) throw unchanged(source);

        if (co_await state->inside(target.parent())) throw unchanged(target);

        co_await state->inner->move(source, target, moving);
    }(state_, from, to, how);
}

// Copies: out of an archive by unpacking the member (a folder with all it holds) to `to`, the
// conflict settled as `how` says and the bytes counted in its progress; refused into an archive;
// anything else as the files beneath copy it.
Task<void> Archives::copy(const Path& from, const Path& to, Copying how) {
    return [](std::shared_ptr<State> state, Path source, Path target, Copying copying) -> Task<void> {
        if (co_await state->inside(target.parent())) throw unchanged(target);

        const std::optional<Inside> at = co_await state->inside(source);

        if (!at || at->inner.empty()) {
            co_await state->inner->copy(source, target, copying);

            co_return;
        }

        const archive::Archive archive = co_await state->opened(at->archive);
        const std::vector<archive::Member> refused = co_await archive.extracted({archive::Pick{at->inner, target}}, copying.conflict, copying.progress);

        if (!refused.empty()) throw Trouble{Kind::unsupported, "Some members of the archive cannot be unpacked: " + refused.front().stored + ".", source.text()};
    }(state_, from, to, how);
}

// Removes beneath; refused inside an archive.
Task<void> Archives::remove(const Path& what, Removing how) {
    return [](std::shared_ptr<State> state, Path given, Removing removing) -> Task<void> {
        const std::optional<Inside> at = co_await state->inside(given);

        if (at && !at->inner.empty()) throw unchanged(given);

        co_await state->inner->remove(given, removing);
    }(state_, what, how);
}

// Throws into the trash beneath; refused inside an archive.
Task<Trashed> Archives::trash(const Path& what) {
    return [](std::shared_ptr<State> state, Path given) -> Task<Trashed> {
        const std::optional<Inside> at = co_await state->inside(given);

        if (at && !at->inner.empty()) throw unchanged(given);

        co_return co_await state->inner->trash(given);
    }(state_, what);
}

// Gives back from the trash beneath.
Task<void> Archives::restore(const Trashed& one, Conflict how) { return state_->inner->restore(one, how); }

// What the trash beneath holds.
Task<std::vector<Binned>> Archives::binned() { return state_->inner->binned(); }

// Removes from the trash beneath for good.
Task<void> Archives::erase(const Trashed& one) { return state_->inner->erase(one); }

// Watches the trash beneath.
Task<Watch> Archives::watch_trash() { return state_->inner->watch_trash(); }

// Changes an entry beneath; refused inside an archive.
Task<void> Archives::change(const Path& what, Changing how) {
    return [](std::shared_ptr<State> state, Path given, Changing changing) -> Task<void> {
        const std::optional<Inside> at = co_await state->inside(given);

        if (at && !at->inner.empty()) throw unchanged(given);

        co_await state->inner->change(given, changing);
    }(state_, what, how);
}

// Makes a link beneath; refused inside an archive.
Task<void> Archives::link(const Path& where, const Path& onto) {
    return [](std::shared_ptr<State> state, Path given, Path target) -> Task<void> {
        if (co_await state->inside(given.parent())) throw unchanged(given);

        co_await state->inner->link(given, target);
    }(state_, where, onto);
}

// The path with every link resolved: inside an archive, the archive's file resolved with the
// member's name after it.
Task<Path> Archives::canonical(const Path& one) {
    return [](std::shared_ptr<State> state, Path given) -> Task<Path> {
        const std::optional<Inside> at = co_await state->inside(given);

        if (!at || at->inner.empty()) co_return co_await state->inner->canonical(given);

        co_return(co_await state->inner->canonical(at->archive)) / at->inner.stored();
    }(state_, one);
}

// The volume of `one`: inside an archive, that of the archive's file.
Task<Volume> Archives::volume(const Path& one) {
    return [](std::shared_ptr<State> state, Path given) -> Task<Volume> {
        const std::optional<Inside> at = co_await state->inside(given);

        co_return co_await state->inner->volume(at ? at->archive : given);
    }(state_, one);
}

// The volumes beneath.
Task<std::vector<Volume>> Archives::volumes() { return state_->inner->volumes(); }

// A known folder beneath.
Task<std::optional<Path>> Archives::known(Known which) { return state_->inner->known(which); }

// Watches `folder`: inside an archive, the folder of the archive's file, where the archive
// changing whole is heard; elsewhere as the files beneath watch it.
Task<Watch> Archives::watch(const Path& folder, bool deep) {
    return [](std::shared_ptr<State> state, Path given, bool below) -> Task<Watch> {
        const std::optional<Inside> at = co_await state->inside(given);

        co_return co_await state->inner->watch(at ? at->archive.parent() : given, at ? false : below);
    }(state_, folder, deep);
}

// The shares beneath.
Task<std::vector<Connection>> Archives::connections() { return state_->inner->connections(); }

// A share reached beneath.
Task<Path> Archives::reach(Share one) { return state_->inner->reach(std::move(one)); }

// A share connected beneath.
Task<Path> Archives::connect(Share one, bool again) { return state_->inner->connect(std::move(one), again); }

// A share connected beneath with a login.
Task<Path> Archives::connect(Share one, std::string user, std::string password, bool remember) {
    return state_->inner->connect(std::move(one), std::move(user), std::move(password), remember);
}

// The shares of a server beneath.
Task<std::vector<std::string>> Archives::shares(Share server) { return state_->inner->shares(std::move(server)); }

}
