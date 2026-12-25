#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "tal/bytes.hpp"
#include "tal/elevation.hpp"
#include "tal/executor.hpp"
#include "tal/fs.hpp"
#include "tal/path.hpp"
#include "tal/port.hpp"
#include "tal/process.hpp"
#include "tal/progress.hpp"
#include "tal/task.hpp"
#include "tal/text.hpp"
#include "tal/trouble.hpp"

#include "tal/testing.hpp"

#include "elevating.hpp"
#include "framing.hpp"

// The helper with the rights of an administrator: the protocol between a program and tal-elevated
// read as the words of a stranger; the very helper started as the person (`unlifted`) doing the
// changes on the disk, telling how far a copy came, cancelled and held, its troubles carried with
// their kind and path, ended with the connection and started anew, files written and read through
// it in pieces, the person's trash there and back; tal-elevated refusing to be
// started by hand or by another process; the scripted elevation of the programs' trials.

namespace {

using namespace std::chrono_literals;
using tal::Path;
using tal::elevating::Sort;

// A fresh folder of the system's for the trial, taken away with everything in it at the end.
struct Scratch {
    std::filesystem::path made = std::filesystem::temp_directory_path() / ("tal-elevating-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));

    Scratch() { std::filesystem::create_directories(made); }

    ~Scratch() {
        std::error_code ignored;

        std::filesystem::remove_all(made, ignored);
    }

    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;

    // A path below the folder.
    [[nodiscard]] Path at(std::string_view where) const {
        const std::u8string spelled = std::filesystem::canonical(made).generic_u8string();

        return Path::restored(std::string{spelled.begin(), spelled.end()}) / where;
    }
};

// The kind of trouble `work` fails with, or none.
template <typename T>
std::optional<tal::Kind> refused(tal::Loop& loop, tal::Task<T> work) {
    try {
        (void)tal::wait(loop, std::move(work));
    } catch (const tal::Trouble& why) {
        return why.kind();
    }

    return std::nullopt;
}

// The trouble `work` fails with.
template <typename T>
tal::Trouble trouble_of(tal::Loop& loop, tal::Task<T> work) {
    try {
        (void)tal::wait(loop, std::move(work));
    } catch (const tal::Trouble& why) {
        return why;
    }

    return tal::Trouble{tal::Kind::other, "nothing failed"};
}

// Waits on `loop` for about `much`.
void rest(tal::Loop& loop, std::chrono::milliseconds much) { tal::wait(loop, [](std::chrono::milliseconds wait) -> tal::Task<void> { co_await tal::after(wait); }(much)); }

}

// What a request says comes back the same; a hello, an entry, entries, a volume, a trouble and a
// progress too.
TRIAL("Elevating: the frames of the protocol read back as they were written") {
    tal::elevating::Request asked;

    asked.first = Path{"/a/b"};
    asked.second = Path{"/c"};
    asked.conflict = tal::fs::Conflict::replace;
    asked.held = true;

    const tal::elevating::Request copy = tal::elevating::request_of(Sort::copy, tal::elevating::asked(Sort::copy, asked));

    OUGHT(copy.first == asked.first && copy.second == asked.second && copy.conflict == tal::fs::Conflict::replace && copy.held);

    tal::elevating::Request changing;
    tal::fs::Attributes attributes;

    attributes.readonly = true;
    attributes.hidden = true;
    changing.first = Path{"/a"};
    changing.changing.attributes = attributes;
    changing.changing.rights = std::uint16_t{0640};

    const tal::elevating::Request change = tal::elevating::request_of(Sort::change, tal::elevating::asked(Sort::change, changing));

    OUGHT(change.changing.attributes == attributes);
    OUGHT(!change.changing.modified.has_value());
    SAME(change.changing.rights, std::optional<std::uint16_t>{0640});

    tal::elevating::Request writing;

    writing.first = Path{"/w.txt"};
    writing.bytes = tal::bytes("Poirot");
    writing.writing.atomic = false;

    const tal::elevating::Request write = tal::elevating::request_of(Sort::write, tal::elevating::asked(Sort::write, writing));

    SAME(tal::text::of(write.bytes), std::string{"Poirot"});
    OUGHT(!write.writing.atomic);

    tal::elevating::Request opening;

    opening.first = Path{"/o.zip"};
    opening.mode = tal::fs::Mode::exclusive;

    OUGHT(tal::elevating::request_of(Sort::open, tal::elevating::asked(Sort::open, opening)).mode == tal::fs::Mode::exclusive);

    tal::elevating::Request filling;

    filling.file = 7;
    filling.at = 5'000'000'000;
    filling.bytes = tal::bytes("Marple");

    const tal::elevating::Request fill = tal::elevating::request_of(Sort::fill, tal::elevating::asked(Sort::fill, filling));

    OUGHT(fill.file == 7 && fill.at == 5'000'000'000 && fill.first.empty());
    SAME(tal::text::of(fill.bytes), std::string{"Marple"});

    filling.most = 100;

    const tal::elevating::Request read = tal::elevating::request_of(Sort::read, tal::elevating::asked(Sort::read, filling));

    OUGHT(read.file == 7 && read.at == 5'000'000'000 && read.most == 100 && read.bytes.empty());
    SAME(tal::elevating::request_of(Sort::shut, tal::elevating::asked(Sort::shut, filling)).file, std::uint64_t{7});
    SAME(tal::text::of(tal::elevating::piece_of(tal::elevating::piece_said(tal::bytes("Marple")))), std::string{"Marple"});
    SAME(tal::elevating::number_of(tal::elevating::number_said(42)), std::uint64_t{42});

    tal::fs::Entry entry;

    entry.where = Path{"/e.txt"};
    entry.type = tal::fs::Type::file;
    entry.size = 42;
    entry.modified = std::chrono::system_clock::time_point{std::chrono::seconds{1700000000}};
    entry.attributes.system = true;
    entry.rights = std::uint16_t{0755};

    const std::optional<tal::fs::Entry> back = tal::elevating::entry_of(tal::elevating::entry_said(entry));

    OUGHT(back.has_value() && back->where == entry.where && back->size == 42 && back->modified == entry.modified && back->attributes == entry.attributes && back->rights == entry.rights);
    OUGHT(!back->created.has_value());
    OUGHT(!tal::elevating::entry_of(tal::elevating::entry_said(std::nullopt)).has_value());
    SAME(tal::elevating::entries_of(tal::elevating::entries_said({entry, entry})).size(), std::size_t{2});

    tal::fs::Volume volume;

    volume.where = Path{"/media/stick"};
    volume.label = "Stick";
    volume.total = 1000;
    volume.readonly = true;

    const tal::fs::Volume measured = tal::elevating::volume_of(tal::elevating::volume_said(volume));

    OUGHT(measured.where == volume.where && measured.label == "Stick" && measured.total == 1000 && measured.readonly && !measured.ejectable);

    const tal::Trouble failed = tal::elevating::failure(tal::elevating::failed_with(tal::Trouble{tal::Kind::denied, "Access is denied.", "/a", 5}));

    OUGHT(failed.kind() == tal::Kind::denied);
    SAME(std::string{failed.what()}, std::string{"Access is denied."});
    SAME(failed.where(), std::string{"/a"});
    SAME(failed.code(), 5);

    const tal::elevating::Hello hello = tal::elevating::greeting(tal::elevating::greeted(tal::elevating::Hello{1, "abc"}));

    SAME(hello.token, std::string{"abc"});
    SAME(tal::elevating::advance_of(tal::elevating::advanced(tal::elevating::Advance{3, 9})).total, std::uint64_t{9});
}

// A stranger's frame is refused: a relative path, a request with no path or one path for two, a
// sort that is no request, an attribute or a conflict of no name, rights out of range, bytes left
// over, and a frame longer than allowed.
TRIAL("Elevating: a frame that breaks the protocol is refused") {
    const auto broken = [](Sort sort, tal::Bytes payload) {
        try {
            (void)tal::elevating::request_of(sort, payload);
        } catch (const tal::Trouble& why) {
            return why.kind() == tal::Kind::malformed;
        }

        return false;
    };

    OUGHT(broken(Sort::make, tal::framing::Writing{}.text("relative").text("").done()));
    OUGHT(broken(Sort::make, tal::framing::Writing{}.text("").text("").done()));
    OUGHT(broken(Sort::copy, tal::framing::Writing{}.text("/a").text("").u8(0).u8(0).done()));
    OUGHT(broken(Sort::done, tal::framing::Writing{}.text("/a").text("").done()));
    OUGHT(broken(Sort::copy, tal::framing::Writing{}.text("/a").text("/b").u8(9).u8(0).done()));
    OUGHT(broken(Sort::copy, tal::framing::Writing{}.text("/a").text("/b").u8(0).u8(2).done()));
    OUGHT(broken(Sort::change, tal::framing::Writing{}.text("/a").text("").u8(1).u8(16).u8(0).u64(0).u8(0).u32(0).done()));
    OUGHT(broken(Sort::change, tal::framing::Writing{}.text("/a").text("").u8(0).u8(0).u8(0).u64(0).u8(1).u32(010000).done()));
    OUGHT(broken(Sort::remove, tal::framing::Writing{}.text("/a").text("").u8(2).done()));
    OUGHT(broken(Sort::make, tal::framing::Writing{}.text("/a").text("").u8(0).done()));
    OUGHT(broken(Sort::write, tal::framing::Writing{}.text("/a").text("").u8(0).u8(1).u8(0).u32(0).u64(1000).done()));
    OUGHT(broken(Sort::open, tal::framing::Writing{}.text("/a").text("").u8(5).done()));
    OUGHT(broken(Sort::read, tal::framing::Writing{}.u64(1).u64(0).u64(tal::elevating::portion + 1).done()));
    OUGHT(broken(Sort::fill, tal::framing::Writing{}.u64(1).u64(0).u64(1000).done()));
    OUGHT(broken(Sort::fill, tal::framing::Writing{}.u64(1).u64(0).u64(~std::uint64_t{0}).done()));
    OUGHT(broken(Sort::shut, tal::framing::Writing{}.u64(1).u8(0).done()));
    OUGHT(broken(Sort::flush, {}));
    OUGHT(broken(Sort::sized, tal::framing::Writing{}.u64(1).done()));

    tal::framing::Unframing unframing{"The helper", 64};
    const tal::Bytes huge = tal::framing::framed(static_cast<std::uint8_t>(Sort::done), 1, tal::Bytes(100));

    unframing.add(huge);

    bool refused_frame = false;

    try {
        (void)unframing.next();
    } catch (const tal::Trouble& why) {
        refused_frame = why.kind() == tal::Kind::malformed;
    }

    OUGHT(refused_frame);
}

// The helper started as the person does what is asked on the disk: it makes a folder, writes a
// file, looks and walks, changes the attributes, copies telling the whole of it, moves, links
// where the system lets it, measures the volume and removes; a trouble comes back with its kind
// and path; what only reads goes past it.
TRIAL("Elevation: the helper started as the person changes the disk") {
    tal::Loop loop;
    Scratch scratch;
    const std::shared_ptr<tal::fs::Elevation> elevation = tal::fs::Elevation::unlifted();

    OUGHT(elevation->available());
    OUGHT(!elevation->running());

    const tal::Port<tal::fs::Files> files = tal::wait(loop, elevation->files());

    OUGHT(elevation->running());

    tal::wait(loop, files->make(scratch.at("Kopie")));
    tal::wait(loop, files->write(scratch.at("Kopie/raport.txt"), tal::Bytes(300000, std::byte{7})));

    const std::optional<tal::fs::Entry> looked = tal::wait(loop, files->look(scratch.at("Kopie/raport.txt")));

    OUGHT(looked.has_value() && looked->size == 300000 && looked->type == tal::fs::Type::file);
    SAME(tal::wait(loop, files->walk(scratch.at("Kopie"))).size(), std::size_t{1});

    tal::fs::Attributes locked;

    locked.readonly = true;

    tal::fs::Changing changing;

    changing.attributes = locked;
    tal::wait(loop, files->change(scratch.at("Kopie/raport.txt"), changing));

    OUGHT(tal::wait(loop, files->look(scratch.at("Kopie/raport.txt")))->attributes.readonly);

    changing.attributes = tal::fs::Attributes{};
    tal::wait(loop, files->change(scratch.at("Kopie/raport.txt"), changing));

    tal::Progress progress;
    tal::fs::Copying copying;

    copying.progress = &progress;
    tal::wait(loop, files->copy(scratch.at("Kopie/raport.txt"), scratch.at("kopia.txt"), copying));

    SAME(progress.done(), std::uint64_t{300000});
    SAME(std::filesystem::file_size(scratch.made / "kopia.txt"), std::uintmax_t{300000});

    tal::wait(loop, files->move(scratch.at("kopia.txt"), scratch.at("przeniesiona.txt"), tal::fs::Moving{}));

    OUGHT(std::filesystem::exists(scratch.made / "przeniesiona.txt"));
    OUGHT(!std::filesystem::exists(scratch.made / "kopia.txt"));

    const tal::fs::Volume volume = tal::wait(loop, files->volume(scratch.at("Kopie")));

    OUGHT(volume.total > 0);

    const tal::Trouble missing = trouble_of(loop, files->copy(scratch.at("nie-ma.txt"), scratch.at("x.txt"), tal::fs::Copying{}));

    OUGHT(missing.kind() == tal::Kind::missing);
    OUGHT(missing.where().find("nie-ma.txt") != std::string::npos);
    SAME(tal::wait(loop, files->read(scratch.at("Kopie/raport.txt"), {}))->size(), std::size_t{300000});
    SAME(tal::wait(loop, files->list(scratch.at("Kopie"))).size(), std::size_t{1});

    tal::wait(loop, files->remove(scratch.at("Kopie"), tal::fs::Removing{false, true}));

    OUGHT(!std::filesystem::exists(scratch.made / "Kopie"));

    elevation->end();
    tal::wait(loop, elevation->ended());
}

// A copy held by its pause waits in the helper; taken back (its task cancelled), the helper goes on
// answering. Ended, the helper fails what is asked of its files and is started anew when asked.
TRIAL("Elevation: a request held and taken back, the helper ended and started anew") {
    tal::Loop loop;
    Scratch scratch;
    const std::shared_ptr<tal::fs::Elevation> elevation = tal::fs::Elevation::unlifted();
    const tal::Port<tal::fs::Files> files = tal::wait(loop, elevation->files());

    tal::wait(loop, files->write(scratch.at("duzy.bin"), tal::Bytes(4000000, std::byte{1})));

    tal::Pause pause;
    tal::Progress progress;
    tal::fs::Copying copying;

    pause.hold();
    copying.pause = &pause;
    copying.progress = &progress;

    {
        tal::Scope copying_it{loop};

        copying_it.run(files->copy(scratch.at("duzy.bin"), scratch.at("kopia.bin"), copying));
        rest(loop, 400ms);

        SAME(progress.done(), std::uint64_t{0});
    }

    rest(loop, 100ms);

    OUGHT(tal::wait(loop, files->look(scratch.at("duzy.bin"))).has_value());

    elevation->end();
    tal::wait(loop, elevation->ended());

    OUGHT(!elevation->running());
    OUGHT(refused(loop, files->make(scratch.at("Nowy"))) == tal::Kind::broken);

    const tal::Port<tal::fs::Files> again = tal::wait(loop, elevation->files());

    OUGHT(elevation->running());
    OUGHT(tal::wait(loop, again->look(scratch.at("duzy.bin"))).has_value());

    elevation->end();
    tal::wait(loop, elevation->ended());
}

// A file opened through the helper is written and read at any place, in as many pieces as it takes,
// told its size, flushed, and shut before the move that follows. One the helper was still making
// when it ended is gone; one that stood before it stays.
TRIAL("Elevation: files written and read through the helper") {
    tal::Loop loop;
    Scratch scratch;
    const std::shared_ptr<tal::fs::Elevation> elevation = tal::fs::Elevation::unlifted();
    const tal::Port<tal::fs::Files> files = tal::wait(loop, elevation->files());
    tal::Bytes whole(2 * tal::elevating::portion + 12345);

    for (std::size_t at = 0; at < whole.size(); ++at) whole[at] = static_cast<std::byte>((at * 31) >> 3U);

    tal::fs::File made = tal::wait(loop, files->open(scratch.at("nowy.part"), tal::fs::Mode::exclusive));

    tal::wait(loop, made.write(0, whole));
    tal::wait(loop, made.write(10, tal::bytes("Poirot")));
    tal::wait(loop, made.write(whole.size(), {}));
    tal::wait(loop, made.flush());
    std::copy_n(tal::bytes("Poirot").begin(), 6, whole.begin() + 10);

    SAME(tal::wait(loop, made.size()), std::uint64_t{whole.size()});
    OUGHT(tal::wait(loop, made.read(0, whole.size() + 100)) == whole);
    OUGHT(tal::wait(loop, made.read(whole.size(), 10)).empty());
    OUGHT(refused(loop, files->open(scratch.at("nowy.part"), tal::fs::Mode::exclusive)) == tal::Kind::exists);

    made.close();
    tal::wait(loop, files->move(scratch.at("nowy.part"), scratch.at("nowy.zip"), tal::fs::Moving{}));

    SAME(std::filesystem::file_size(scratch.made / "nowy.zip"), std::uintmax_t{whole.size()});

    {
        const tal::fs::File standing = tal::wait(loop, files->open(scratch.at("nowy.zip"), tal::fs::Mode::write));
        const tal::fs::File unfinished = tal::wait(loop, files->open(scratch.at("reszta.part"), tal::fs::Mode::exclusive));

        tal::wait(loop, unfinished.write(0, tal::bytes("half")));
        OUGHT(std::filesystem::exists(scratch.made / "reszta.part"));

        elevation->end();
        tal::wait(loop, elevation->ended());

        OUGHT(refused(loop, unfinished.write(4, tal::bytes("more"))) == tal::Kind::broken);
    }

    UNTIL(loop, !std::filesystem::exists(scratch.made / "reszta.part"));
    OUGHT(std::filesystem::exists(scratch.made / "nowy.zip"));
}

#ifndef _WIN32

// What the helper throws away goes to the trash of the person, with a record of theirs; it comes
// back where it was, or is removed for good, the record going each time. A throwing that fails
// leaves no record behind.
TRIAL("Elevation: the trash of the person, there and back") {
    tal::Loop loop;
    Scratch scratch;
    const char* before = std::getenv("XDG_DATA_HOME");
    const std::optional<std::string> kept = before != nullptr ? std::optional<std::string>{before} : std::nullopt;
    const std::string data = (scratch.made / "dane").string();
    const std::shared_ptr<tal::fs::Elevation> elevation = tal::fs::Elevation::unlifted();
    const tal::Port<tal::fs::Files> files = tal::wait(loop, elevation->files());
    const auto records = [&data] {
        std::error_code ignored;

        return std::distance(std::filesystem::directory_iterator{std::filesystem::path{data} / "Trash" / "info", ignored}, std::filesystem::directory_iterator{});
    };

    std::filesystem::create_directories(data);
    (void)::setenv("XDG_DATA_HOME", data.c_str(), 1);

    tal::wait(loop, files->make(scratch.at("Folder")));
    tal::wait(loop, files->write(scratch.at("Folder/a.txt"), tal::bytes("a")));

    const tal::fs::Trashed thrown = tal::wait(loop, files->trash(scratch.at("Folder")));

    OUGHT(!std::filesystem::exists(scratch.made / "Folder"));
    OUGHT(thrown.kept.text().starts_with(Path::restored(std::filesystem::canonical(data).string()).text()));
    SAME(records(), std::ptrdiff_t{1});

    const std::vector<tal::fs::Binned> binned = tal::wait(loop, files->binned());

    OUGHT(std::any_of(binned.begin(), binned.end(), [&](const tal::fs::Binned& one) { return one.trashed.from == scratch.at("Folder"); }));

    tal::wait(loop, files->restore(thrown));

    OUGHT(std::filesystem::exists(scratch.made / "Folder" / "a.txt"));
    SAME(records(), std::ptrdiff_t{0});

    const tal::fs::Trashed again = tal::wait(loop, files->trash(scratch.at("Folder")));

    tal::wait(loop, files->erase(again));

    OUGHT(!std::filesystem::exists(scratch.made / "dane" / "Trash" / "files" / "Folder"));
    SAME(records(), std::ptrdiff_t{0});
    OUGHT(refused(loop, files->trash(scratch.at("nie-ma"))) == tal::Kind::missing);
    SAME(records(), std::ptrdiff_t{0});

    if (kept) (void)::setenv("XDG_DATA_HOME", kept->c_str(), 1);
    else (void)::unsetenv("XDG_DATA_HOME");

    elevation->end();
    tal::wait(loop, elevation->ended());
}

#ifdef __linux__

// Thrown away from a medium where the person may make no trash, an entry goes to their home trash
// across the media and comes back from it; the administrator who moves it leaves it its owner and
// its rights. Nothing to try without a second medium the person may write on.
TRIAL("Elevation: the home trash for a medium without one") {
    const std::filesystem::path other = "/dev/shm";
    const std::filesystem::path blocked = other / (".Trash-" + std::to_string(::getuid()));
    struct stat here {};
    struct stat there {};
    Scratch scratch;

    if (::stat(scratch.made.c_str(), &here) != 0 || ::stat(other.c_str(), &there) != 0 || here.st_dev == there.st_dev || ::access(other.c_str(), W_OK) != 0 || std::filesystem::exists(blocked)) return;

    tal::Loop loop;
    const char* before = std::getenv("XDG_DATA_HOME");
    const std::optional<std::string> kept = before != nullptr ? std::optional<std::string>{before} : std::nullopt;
    const std::shared_ptr<tal::fs::Elevation> elevation = tal::fs::Elevation::unlifted();
    const tal::Port<tal::fs::Files> files = tal::wait(loop, elevation->files());
    const std::filesystem::path folder = other / scratch.made.filename();
    const bool root = ::geteuid() == 0;

    (void)::setenv("XDG_DATA_HOME", (scratch.made / "dane").c_str(), 1);

    // A file where the trash of the medium would be: the folder cannot be made.
    tal::wait(loop, files->write(Path{blocked.string()}, {}));
    tal::wait(loop, files->make(Path{folder.string()}));
    tal::wait(loop, files->write(Path{(folder / "a.conf").string()}, tal::bytes("a")));
    OUGHT(::chmod((folder / "a.conf").c_str(), 0640) == 0);

    if (root) OUGHT(::chown((folder / "a.conf").c_str(), 1234, 4321) == 0 && ::chown(folder.c_str(), 1234, 4321) == 0);

    const tal::fs::Trashed thrown = tal::wait(loop, files->trash(Path{folder.string()}));

    OUGHT(!std::filesystem::exists(folder));
    OUGHT(thrown.kept.text().starts_with(scratch.at("dane").text()));

    const auto owned = [root](const std::filesystem::path& where, mode_t rights) {
        struct stat told {};

        return ::lstat(where.c_str(), &told) == 0 && (told.st_mode & 07777) == rights && (!root || (told.st_uid == 1234 && told.st_gid == 4321));
    };

    OUGHT(owned(std::filesystem::path{thrown.kept.text()} / "a.conf", 0640));

    tal::wait(loop, files->restore(thrown));

    OUGHT(owned(folder / "a.conf", 0640));

    if (root) OUGHT(owned(folder, 0755));

    tal::wait(loop, files->remove(Path{folder.string()}, tal::fs::Removing{false, true}));
    tal::wait(loop, files->remove(Path{blocked.string()}));

    if (kept) (void)::setenv("XDG_DATA_HOME", kept->c_str(), 1);
    else (void)::unsetenv("XDG_DATA_HOME");

    elevation->end();
    tal::wait(loop, elevation->ended());
}

#endif

#endif

// tal-elevated started by hand, with arguments of another shape or by another process than the one
// it names, refuses and ends at once.
TRIAL("Elevation: tal-elevated refuses to be started by hand or by another process") {
    tal::Loop loop;
    const Path program = tal::beside_us(tal::elevating::program);

    tal::Command bare;

    bare.program = program;

    SAME(tal::wait(loop, tal::Process::run(bare)).exit.code, 2);

    tal::Command other;

    other.program = program;
    other.arguments = {"--socket", "/nowhere/socket", "--parent", "1", "--token", "abc"};

    OUGHT(tal::wait(loop, tal::Process::run(other)).exit.code != 0);
}

// The scripted elevation gives its files once started, counts the starts, refuses as it is told
// and ends when told.
TRIAL("ScriptedElevation: files given, refused, ended") {
    tal::Loop loop;
    const auto memory = std::make_shared<tal::fs::Memory>();
    tal::fs::ScriptedElevation elevation{memory};

    elevation.refusal = tal::Trouble{tal::Kind::refused, "No."};

    OUGHT(refused(loop, elevation.files()) == tal::Kind::refused);
    OUGHT(!elevation.running());

    elevation.refusal.reset();

    const tal::Port<tal::fs::Files> files = tal::wait(loop, elevation.files());

    OUGHT(files.shared() == memory);
    OUGHT(elevation.running());
    SAME(elevation.started, std::size_t{1});

    elevation.end();
    tal::wait(loop, elevation.ended());

    OUGHT(!elevation.running());

    elevation.possible = false;

    OUGHT(refused(loop, elevation.files()) == tal::Kind::unsupported);
}
