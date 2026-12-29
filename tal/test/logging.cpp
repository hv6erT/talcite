#include "logging.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "tal/log.hpp"
#include "tal/text.hpp"
#include "tal/testing.hpp"

// The log: its entries given to an adapter and written into a file, which keeps their order, stays
// within its size and never lets one entry pose as two.

namespace {

using tal::Level;
using tal::LogEntry;

// A folder of its own in the system's place for temporary files, gone with this.
struct Folder {
    std::filesystem::path made = std::filesystem::canonical(std::filesystem::temp_directory_path()) / ("talcite-logging-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));

    // The folder is made.
    Folder() { std::filesystem::create_directory(made); }

    // The folder goes with all it holds.
    ~Folder() {
        std::error_code ignored;

        std::filesystem::remove_all(made, ignored);
    }

    Folder(const Folder&) = delete;
    Folder& operator=(const Folder&) = delete;

    // The path of `name` in it.
    [[nodiscard]] tal::Path at(const std::string& name) const {
#ifdef _WIN32
        return tal::Path{tal::text::narrow((made / name).native())};
#else
        return tal::Path{(made / name).string()};
#endif
    }

    // What the file `name` holds; nothing when there is none.
    [[nodiscard]] std::string whole(const std::string& name) const {
        std::ifstream from{made / name, std::ios::binary};

        return {std::istreambuf_iterator<char>{from}, {}};
    }
};

// An adapter that keeps what it is given, and logs or fails itself when told to.
struct Keeping : tal::Logging {
    std::vector<LogEntry> given;
    bool logs = false;
    bool fails = false;

    // The adapter's name.
    [[nodiscard]] std::string_view name() const override { return "keeping"; }

    // Keeps the entry.
    void write(const LogEntry& entry) override {
        given.push_back(entry);

        if (logs) tal::log(Level::info, "from the adapter");
        if (fails) throw tal::Trouble{tal::Kind::broken, "The adapter fails."};
    }
};

// The log given to `to` while this lives, to nobody after.
struct Given {
    // Every entry goes to `to` from now on.
    explicit Given(std::shared_ptr<tal::Logging> to) { tal::set_logging(std::move(to)); }

    // The adapter is let go, which writes what it holds.
    ~Given() { tal::set_logging(nullptr); }

    Given(const Given&) = delete;
    Given& operator=(const Given&) = delete;
};

// The lines of `whole`, each without its end.
[[nodiscard]] std::vector<std::string> lines_of(const std::string& whole) {
    std::vector<std::string> made;

    for (std::size_t from = 0; from < whole.size();) {
        const std::size_t end = std::min(whole.find('\n', from), whole.size());

        made.push_back(whole.substr(from, end - from));
        from = end + 1;
    }

    return made;
}

}

TRIAL("Log: an entry tells when, how grave and what, and an adapter is given each, whatever it does itself") {
    const auto keeping = std::make_shared<Keeping>();
    const auto before = std::chrono::system_clock::now();

    {
        const Given given{keeping};

        tal::log(Level::warning, "one");
        keeping->logs = true;
        tal::log(Level::info, "two");
        keeping->logs = false;
        keeping->fails = true;
        tal::log(Level::debug, "three");
    }

    tal::log(Level::info, "four");

    SAME(keeping->given.size(), std::size_t{3});
    SAME(keeping->given.front().said, std::string{"one"});
    OUGHT(keeping->given.front().level == Level::warning);
    OUGHT(keeping->given.front().time >= before && keeping->given.front().time <= std::chrono::system_clock::now());

    const std::vector<LogEntry> last = tal::recent();

    OUGHT(last.size() >= 5);
    SAME(last.back().said, std::string{"four"});
    SAME(last[last.size() - 3].said, std::string{"from the adapter"});
}

TRIAL("Log: a line of the file has its time in UTC, and nothing in it ends the line or steers a terminal") {
    const auto time = std::chrono::sys_days{std::chrono::year{2026} / 12 / 28} + std::chrono::hours{7} + std::chrono::minutes{5} + std::chrono::seconds{9} + std::chrono::milliseconds{42};

    SAME(tal::logging::line_of({time, Level::warning, "Żółw"}), std::string{"2026-12-28T07:05:09.042Z warning: Żółw\n"});
    SAME(tal::logging::line_of({time, Level::error, "a\n2026-12-28T07:05:10.000Z info: b\x1b[2J\xff"}), std::string{"2026-12-28T07:05:09.042Z error: a␊2026-12-28T07:05:10.000Z info: b␛[2J\xEF\xBF\xBD\n"});

    const std::string cut = tal::logging::line_of({time, Level::info, std::string(100000, 'x')});

    OUGHT(cut.size() < 9000);
    OUGHT(cut.ends_with("x…\n"));
}

TRIAL("Log: the file is made with its folder, takes the entries of every thread in order and leaves out the light ones") {
    const Folder folder;

    {
        const Given given{tal::logging_into(folder.at("logs") / "program.log", Level::info)};
        std::vector<std::thread> threads;

        for (int which = 0; which < 4; ++which)
            threads.emplace_back([which] {
                for (int at = 0; at < 100; ++at) tal::log(at % 2 == 0 ? Level::info : Level::debug, std::to_string(which) + " " + std::to_string(at));
            });

        for (std::thread& one : threads) one.join();
    }

    const std::vector<std::string> lines = lines_of(folder.whole("logs/program.log"));

    SAME(lines.size(), std::size_t{200});

    for (int which = 0; which < 4; ++which) {
        std::vector<std::string> theirs;
        std::vector<std::string> wanted;

        for (int at = 0; at < 100; at += 2) wanted.push_back(std::to_string(at));

        for (const std::string& one : lines)
            if (const std::size_t from = one.find(" info: " + std::to_string(which) + " "); from != std::string::npos) theirs.push_back(one.substr(from + 9));

        SAME(theirs, wanted);
    }

#ifndef _WIN32
    OUGHT((std::filesystem::status(folder.made / "logs" / "program.log").permissions() & std::filesystem::perms::all) == (std::filesystem::perms::owner_read | std::filesystem::perms::owner_write));
#endif
}

// Four times the most a file may hold: two files are left, neither past it, and the last entry is
// in the new one. A program that starts again goes on in the same file.
TRIAL("Log: a full file goes aside over the one before it, and the next start goes on in the new one") {
    const Folder folder;
    constexpr std::uint64_t most = 20000;
    const std::string text(400, 'x');

    for (int start = 0; start < 2; ++start) {
        const Given given{tal::logging_into(folder.at("program.log"), Level::info, most)};

        for (int at = 0; at < 100; ++at) tal::log(Level::info, std::to_string(at) + text);
    }

    const std::string now = folder.whole("program.log");
    const std::string before = folder.whole("program.log.old");

    OUGHT(!now.empty() && now.size() <= most);
    OUGHT(!before.empty() && before.size() <= most);
    OUGHT(lines_of(now).back().find(" info: 99x") != std::string::npos);
    SAME(std::distance(std::filesystem::directory_iterator{folder.made}, std::filesystem::directory_iterator{}), std::ptrdiff_t{2});

    const std::vector<std::string> all = lines_of(before + now);

    for (std::size_t at = 1; at < all.size(); ++at) {
        const auto number = [](const std::string& line) { return std::stoi(line.substr(line.find(": ") + 2)); };

        SAME(number(all[at]), (number(all[at - 1]) + 1) % 100);
    }
}

// The place of the file is taken by a folder: the program goes on, and once the place is free the
// file begins with how many entries it misses.
TRIAL("Log: a file that cannot be written is told of later, and the entries left out are counted") {
    const Folder folder;

    std::filesystem::create_directory(folder.made / "program.log");

    {
        const Given given{tal::logging_into(folder.at("program.log"))};

        for (int at = 0; at < 3; ++at) tal::log(Level::info, "lost");

        // The thread takes them as they come; what it could not write it has counted by then.
        std::this_thread::sleep_for(std::chrono::milliseconds{200});
        std::filesystem::remove(folder.made / "program.log");
        tal::log(Level::info, "kept");
    }

    const std::vector<std::string> lines = lines_of(folder.whole("program.log"));

    SAME(lines.size(), std::size_t{2});

    if (lines.size() == 2) {
        OUGHT(lines[0].ends_with(" warning: 3 entries of the log were left out."));
        OUGHT(lines[1].ends_with(" info: kept"));
    }
}

// More than may wait comes at once: every entry is in the file or counted as left out.
TRIAL("Log: a burst past what may wait leaves entries out and says how many") {
    const Folder folder;
    constexpr int many = 20000;

    {
        const Given given{tal::logging_into(folder.at("program.log"), Level::info, 64 * 1024 * 1024)};

        for (int at = 0; at < many; ++at) tal::log(Level::info, "one");

        // The next entry finds room, so what is missing is told before it.
        std::this_thread::sleep_for(std::chrono::milliseconds{200});
        tal::log(Level::info, "last");
    }

    int whole = 0;

    for (const std::string& one : lines_of(folder.whole("program.log"))) {
        const std::size_t from = one.find(" warning: ");

        whole += from == std::string::npos ? 1 : std::stoi(one.substr(from + 10));
    }

    SAME(whole, many + 1);
}
