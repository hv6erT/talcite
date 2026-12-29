#include "logging.hpp"

#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

#include "tal/bytes.hpp"
#include "tal/text.hpp"
#include "tal/trouble.hpp"

#include "platform/core.hpp"

// The log of a program: its last entries, kept in memory, and whoever is given every entry, as the
// file `logging_into` writes.
namespace tal {

namespace {

// The last entries of the log, kept for a crash report: at most this many.
constexpr std::size_t kept_entries = 200;

// The log's memory: the last entries and who is given each of them, under one lock.
struct Logbook {
    std::mutex guard;
    std::deque<LogEntry> entries;
    std::shared_ptr<Logging> to;
};

// The process's one logbook, made on first use and never destroyed, so that logging from a thread
// that outlives static destruction still finds it.
[[nodiscard]] Logbook& logbook() {
    static auto* const made = new Logbook;

    return *made;
}

// Whether this thread is giving an entry on now: what an adapter logs itself stays in memory, or it
// would be given its own entries without end.
thread_local bool giving = false;

}

namespace logging {

// The level as the word of an entry.
std::string_view word_of(Level level) {
    switch (level) {
        case Level::debug: return "debug";
        case Level::info: return "info";
        case Level::warning: return "warning";
        case Level::error: return "error";
    }

    return "";
}

// The entry as one line of a file: its time in UTC to a millisecond, its level and what it says.
// Characters that control a terminal, the ends of lines among them, become their pictures
// (`text::shown`), so that a foreign name in an entry can neither pose as another entry nor steer
// the terminal that shows the file. A text longer than 8 KiB is cut.
std::string line_of(const LogEntry& entry) {
    constexpr std::size_t longest = 8192;

    const auto whole = std::chrono::floor<std::chrono::milliseconds>(entry.time);
    const auto day = std::chrono::floor<std::chrono::days>(whole);
    const std::chrono::year_month_day date{day};
    const std::chrono::hh_mm_ss<std::chrono::milliseconds> time{whole - day};
    char stamp[48];

    (void)std::snprintf(stamp, sizeof stamp, "%04d-%02u-%02uT%02d:%02d:%02d.%03dZ ", static_cast<int>(date.year()), static_cast<unsigned>(date.month()), static_cast<unsigned>(date.day()),
                        static_cast<int>(time.hours().count()), static_cast<int>(time.minutes().count()), static_cast<int>(time.seconds().count()), static_cast<int>(time.subseconds().count()));

    std::string made = stamp;

    made += word_of(entry.level);
    made += ": ";

    const std::size_t limit = made.size() + longest;

    for (std::size_t at = 0; at < entry.said.size();) {
        if (made.size() >= limit) {
            made += "…";

            break;
        }

        const std::size_t from = at;
        const std::optional<char32_t> one = text::decoded(entry.said, at);

        if (at == from) ++at;

        text::append_utf8(made, one ? text::shown(*one) : U'\uFFFD');
    }

    made += '\n';

    return made;
}

}

// Writes an entry: into the memory of the last entries, to whoever is given every entry
// (`set_logging`), and to the error stream when `TAL_LOG` is set or the build is a debug build and
// the entry is an error. It never fails, whatever becomes of the entry on the way.
void log(Level level, std::string_view said) {
    const LogEntry entry{std::chrono::system_clock::now(), level, std::string{said}};

#ifndef NDEBUG
    const bool loud = level == Level::error || std::getenv("TAL_LOG") != nullptr;
#else
    const bool loud = std::getenv("TAL_LOG") != nullptr;
#endif

    if (loud) std::fprintf(stderr, "%s: %s\n", std::string{logging::word_of(level)}.c_str(), entry.said.c_str());

    Logbook& book = logbook();
    std::shared_ptr<Logging> to;

    {
        const std::lock_guard<std::mutex> kept{book.guard};

        book.entries.push_back(entry);

        if (book.entries.size() > kept_entries) book.entries.pop_front();

        to = book.to;
    }

    if (to == nullptr || giving) return;

    giving = true;

    try {
        to->write(entry);
    } catch (...) {
    }

    giving = false;
}

// The last entries of the log, oldest first.
std::vector<LogEntry> recent() {
    Logbook& book = logbook();
    const std::lock_guard<std::mutex> kept{book.guard};

    return {book.entries.begin(), book.entries.end()};
}

// Every entry from now on is given to `to`, on the thread that logs it; nobody is given any with
// none. The one before is let go here, and when the program ends the last one is, so that it can
// finish what it holds.
void set_logging(std::shared_ptr<Logging> to) {
    static std::once_flag once;

    std::call_once(once, [] { (void)std::atexit([] { set_logging(nullptr); }); });

    Logbook& book = logbook();

    {
        const std::lock_guard<std::mutex> kept{book.guard};

        book.to.swap(to);
    }

    to.reset();
}

namespace {

// How many entries may wait for the disk, and how long the end of the program waits for them.
constexpr std::size_t most_waiting = 1000;
constexpr std::chrono::seconds farewell{2};

// The most written at once, which a whole line always fits, and the least a file may be bounded to.
constexpr std::size_t portion = 16384;
constexpr std::uint64_t least_size = portion;

// The file of a log, written by a thread of its own.
class LogFile {
public:
    // The file `where`, which goes over to its other name once it would grow past `most` bytes.
    LogFile(platform::path where, std::uint64_t most) : where_(std::move(where)), old_(where_), most_(std::max(most, least_size)) { old_ += ".old"; }

    // Writes the lines at the end of the file, which is made with its folder where there is none,
    // for its owner alone.
    void append(const std::string& lines) {
        if (held_ == nullptr) open();

        std::uint64_t size = platform::core::sized(*held_);

        if (size != 0 && size + lines.size() > most_) {
            held_.reset();

            if (!platform::core::replaced_at(where_, old_)) throw Trouble{platform::core::last_error(), "Cannot put the full log aside.", platform::core::told(old_).text()};

            open();
            size = platform::core::sized(*held_);
        }

        (void)platform::core::write_at(*held_, size, bytes(lines));
    }

    // Lets the file go after a failure; the next lines open it anew.
    void close() { held_.reset(); }

private:
    // Opens the file at its end.
    void open() {
        if (where_.has_parent_path() && !platform::core::exists_at(where_.parent_path())) platform::core::make_folder_at(where_.parent_path());

        held_ = platform::core::open_at(where_, platform::Mode::append, std::uint16_t{0600});
    }

    platform::path where_;
    platform::path old_;
    std::uint64_t most_;
    std::shared_ptr<platform::Handle> held_;
};

// The log written into a file. Whoever logs only leaves the entry here; a thread writes, so a slow
// disk holds nobody. What the disk does not keep up with, or refuses, is left out and counted, and
// the file says how much once it takes entries again.
class IntoFile : public Logging {
public:
    // The log into `file`, of entries of the level `least` and graver.
    IntoFile(platform::path file, Level least, std::uint64_t most) : least_(least), state_(std::make_shared<State>()) {
        std::thread{[state = state_, into = LogFile{std::move(file), most}]() mutable { keep_writing(*state, into); }}.detach();
    }

    IntoFile(const IntoFile&) = delete;
    IntoFile& operator=(const IntoFile&) = delete;

    // What waits is still written, for `farewell` at most: a disk that does not answer must not
    // hold the end of the program.
    ~IntoFile() override {
        std::unique_lock<std::mutex> kept{state_->guard};

        state_->ending = true;
        state_->changed.notify_all();
        state_->changed.wait_for(kept, farewell, [this] { return state_->over; });
    }

    // The adapter's name.
    [[nodiscard]] std::string_view name() const override { return "file"; }

    // Leaves the entry for the thread that writes.
    void write(const LogEntry& entry) override {
        if (entry.level < least_) return;

        const std::lock_guard<std::mutex> kept{state_->guard};

        if (state_->waiting.size() >= most_waiting) ++state_->omitted;
        else state_->waiting.push_back(entry);

        state_->changed.notify_all();
    }

private:
    struct State {
        std::mutex guard;
        std::condition_variable changed;
        std::deque<LogEntry> waiting;
        std::uint64_t omitted = 0;
        bool ending = false;
        bool over = false;
    };

    // Writes what comes until the log ends and nothing waits. The first failure in a row is told on
    // the error stream, not in the log.
    static void keep_writing(State& state, LogFile& into) {
        bool failing = false;

        for (;;) {
            std::deque<LogEntry> taken;
            std::uint64_t omitted = 0;

            {
                std::unique_lock<std::mutex> kept{state.guard};

                state.changed.wait(kept, [&state] { return state.ending || !state.waiting.empty(); });

                if (state.waiting.empty()) break;

                taken.swap(state.waiting);
                omitted = std::exchange(state.omitted, 0);
            }

            try {
                if (omitted != 0) into.append(logging::line_of(LogEntry{taken.front().time, Level::warning, std::to_string(omitted) + " entries of the log were left out."}));

                omitted = 0;

                while (!taken.empty()) {
                    std::string lines;
                    std::size_t many = 0;

                    for (; many < taken.size(); ++many) {
                        const std::string line = logging::line_of(taken[many]);

                        if (many != 0 && lines.size() + line.size() > portion) break;

                        lines += line;
                    }

                    into.append(lines);
                    taken.erase(taken.begin(), taken.begin() + static_cast<std::ptrdiff_t>(many));
                }

                failing = false;
            } catch (const std::exception& why) {
                into.close();

                if (!std::exchange(failing, true)) std::fprintf(stderr, "The log is not written: %s\n", why.what());

                const std::lock_guard<std::mutex> kept{state.guard};

                state.omitted += omitted + taken.size();
            }
        }

        const std::lock_guard<std::mutex> kept{state.guard};

        state.over = true;
        state.changed.notify_all();
    }

    Level least_;
    std::shared_ptr<State> state_;
};

}

// The log written into `file` by a thread in the background, one entry a line (`logging::line_of`),
// those of the level `least` and graver. A file that would grow past `most` bytes takes the name
// with ".old" at its end, over the one before it, and a new one begins, so the two never take more
// than twice that. It is written once given to `set_logging`.
std::shared_ptr<Logging> logging_into(Path file, Level least, std::uint64_t most) { return std::make_shared<IntoFile>(platform::core::native(file), least, most); }

}
