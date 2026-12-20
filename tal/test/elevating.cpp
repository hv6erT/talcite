#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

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
// their kind and path, ended with the connection and started anew; tal-elevated refusing to be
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
// and path; reading is not its work.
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
    OUGHT(refused(loop, files->read(scratch.at("Kopie/raport.txt"), {})) == tal::Kind::unsupported);
    OUGHT(refused(loop, files->remove(scratch.at("Kopie"), tal::fs::Removing{true, true})) == tal::Kind::unsupported);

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
    OUGHT(refused(loop, files->look(scratch.at("duzy.bin"))) == tal::Kind::broken);

    const tal::Port<tal::fs::Files> again = tal::wait(loop, elevation->files());

    OUGHT(elevation->running());
    OUGHT(tal::wait(loop, again->look(scratch.at("duzy.bin"))).has_value());

    elevation->end();
    tal::wait(loop, elevation->ended());
}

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
