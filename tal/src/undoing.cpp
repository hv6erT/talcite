#include "undoing.hpp"

#include <exception>
#include <string>
#include <utility>

#include "tal/crypto.hpp"
#include "tal/trouble.hpp"

#include "hexing.hpp"

// Work on files that leaves nothing behind when it does not finish. A failure is caught by the work
// itself, which takes back what it made (`roll_back`) and passes the failure on. Work cancelled
// halfway catches nothing: its frames are destroyed where it stood, and only destructors run. They
// cannot wait for files, so the destructor of an undoing sends what is still to be taken back as a
// task of its own to the executor the work came from. A loop waits for such a task before it goes,
// so the files go too when the program ends right after the cancellation.
namespace tal::fs {

namespace {

// The longest name a folder takes, in bytes of UTF-8: 255 of them on Linux and macOS, and never
// more than the 255 UTF-16 units of Windows.
constexpr std::size_t name_most = 255;

// Removes `made` on `files`, the last made first, a folder only when it is empty by then, so that
// what someone else put into it stays. What does not go is passed by.
Task<void> take_back(Port<Files> files, std::vector<Path> made) {
    while (!made.empty()) {
        const Path last = std::move(made.back());

        made.pop_back();

        try {
            co_await files->remove(last);
        } catch (const Trouble&) {
        }
    }
}

}

// A name beside `where` for a file until it is whole: hidden, the name of `where` (its end lent to
// the rest when it is near the longest a folder takes, never inside a character), twelve random
// digits, so that it hits no one else's file, and `.part`.
Path hidden_beside(const Path& where) {
    std::string after{"."};

    for (const std::byte one : crypto::random(6)) {
        after += hex::lower[std::to_integer<unsigned>(one) >> 4];
        after += hex::lower[std::to_integer<unsigned>(one) & 0x0F];
    }

    after += ".part";

    std::string name{where.name()};

    if (const std::size_t room = name_most - 1 - after.size(); name.size() > room) {
        std::size_t end = room;

        while (end > 0 && (static_cast<unsigned char>(name[end]) & 0xC0U) == 0x80U) --end;

        name.resize(end);
    }

    return where.parent() / ("." + name + after);
}

// Nothing made yet on `files`; what cancelled work leaves is taken back on `home`, the executor the
// work was started from, which lives at least as long as the work.
Undoing::Undoing(Port<Files> files, Executor& home) : files_(std::move(files)), home_(&home) {}

// Sends what is left to take back to `home`: what was made, and what was being made when the work
// was cut off, since no one is there to say whether it came to be. Nothing after `keep` or a whole
// `roll_back`.
Undoing::~Undoing() {
    try {
        if (making_) made_.push_back(std::move(*making_));

        if (!made_.empty()) detail::launched(*home_, take_back(files_, std::move(made_)), [](const detail::Outcome<void>&) {})->start();
    } catch (const std::exception&) {
    }
}

// Notes that `where`, where nothing stands, is about to be made. A failure to make it leaves it
// alone (`roll_back`), since what stands there then is someone else's.
void Undoing::note_making(Path where) { making_ = std::move(where); }

// Notes that what was being made is there.
void Undoing::note_made() {
    made_.push_back(std::move(*making_));
    making_.reset();
}

// Notes that the last thing made was moved to the place being made, or to one that is not to be
// taken back when none was.
void Undoing::note_moved() {
    made_.pop_back();

    if (making_) note_made();
}

// The work is whole: everything stays.
void Undoing::keep() {
    made_.clear();
    making_.reset();
}

// Takes back what was made, after a failure; what a cancellation meanwhile leaves goes as after any
// other.
Task<void> Undoing::roll_back() {
    making_.reset();

    while (!made_.empty()) {
        const Path last = made_.back();

        try {
            co_await files_->remove(last);
        } catch (const Trouble&) {
        }

        made_.pop_back();
    }
}

}
