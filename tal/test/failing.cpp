#include "failing.hpp"

#include <algorithm>
#include <memory>
#include <utility>

#include "tal/trouble.hpp"

// Files that fail on the way while a new file is written beside an old one, as a disk that fills
// up: for the trials that a write cut off anywhere leaves the old file as it was.

namespace tal::trial {

// A file opened beside another through `Failing`, over the file in memory: its writes reach the
// file until `much` bytes are spent, the part that fits first, and then the disk is full; a flush
// is full when `flush_fails`.
Cut::Cut(tal::fs::File given, std::uint64_t much, bool flush_fails) : inner_(std::move(given)), budget_(much), flushing_(flush_fails) {}

// Reads as the file does.
tal::Task<tal::Bytes> Cut::read(std::uint64_t at, std::size_t most) { co_return co_await inner_.read(at, most); }

// Writes what fits in the budget, and is full past it.
tal::Task<void> Cut::write(std::uint64_t at, tal::Bytes what) {
    const std::uint64_t left = budget_ - std::min(budget_, written_);

    if (what.size() <= left) {
        written_ += what.size();
        co_await inner_.write(at, std::move(what));

        co_return;
    }

    what.resize(static_cast<std::size_t>(left));
    written_ = budget_;

    if (!what.empty()) co_await inner_.write(at, std::move(what));

    throw tal::Trouble{tal::Kind::full, "The disk is full."};
}

// The size of the file.
tal::Task<std::uint64_t> Cut::size() { co_return co_await inner_.size(); }

// Flushes, or is full.
tal::Task<void> Cut::flush() {
    if (flushing_) throw tal::Trouble{tal::Kind::full, "The disk is full."};

    co_await inner_.flush();
}

// Files in memory whose new file beside an old one fails at `where`: while it is written (past
// `much` bytes), at its flush, at the change of its rights or at its move into the old one's place.
Failing::Failing(At where, std::uint64_t much) : at_(where), budget_(much) {}

// Opens as memory does; a file made anew is cut.
tal::Task<tal::fs::File> Failing::open(const tal::Path& file, tal::fs::Mode how) {
    tal::fs::File made = co_await Memory::open(file, how);

    if (how != tal::fs::Mode::exclusive) co_return made;

    const std::uint64_t budget = at_ == At::writing ? budget_ : ~std::uint64_t{0};

    co_return tal::fs::File{std::make_shared<Cut>(std::move(made), budget, at_ == At::flushing)};
}

// Changes as memory does, or is full.
tal::Task<void> Failing::change(const tal::Path& what, tal::fs::Changing how) {
    if (at_ == At::rights) throw tal::Trouble{tal::Kind::full, "The disk is full."};

    co_await Memory::change(what, how);
}

// Moves as memory does, or is full.
tal::Task<void> Failing::move(const tal::Path& from, const tal::Path& to, tal::fs::Conflict how) {
    if (at_ == At::moving) throw tal::Trouble{tal::Kind::full, "The disk is full."};

    co_await Memory::move(from, to, how);
}

}
