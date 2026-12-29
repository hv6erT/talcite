#include <cerrno>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

#include "tal/executor.hpp"
#include "tal/path.hpp"
#include "tal/stalls.hpp"

#include "tal/testing.hpp"

#ifndef _WIN32
#include <unistd.h>
#endif

// The watch of stalls: a loop that answers leaves no trace; one held by a work longer than the
// patience has the stack of its thread added to the file, each frame as a module and how far into
// it, and once it answers again nothing more is added.

namespace {

using namespace std::chrono_literals;

// The text of `file`, empty when there is none.
std::string text_of(const std::filesystem::path& file) {
    std::ifstream in{file};

    return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

// Turns `loop` for `long_for`, as a program that answers does.
void answer(tal::Loop& loop, std::chrono::milliseconds long_for) {
    const auto until = std::chrono::steady_clock::now() + long_for;

    while (std::chrono::steady_clock::now() < until) (void)loop.turn(std::chrono::steady_clock::now() + 20ms);
}

}

#ifndef _WIN32

TRIAL("StallWatch: a loop held past its patience has its stack told, one that answers does not") {
    const std::filesystem::path file = std::filesystem::temp_directory_path() / ("tal-stalls-" + std::to_string(::getpid()) + ".txt");

    std::filesystem::remove(file);

    int kept = 0;

    {
        tal::Loop loop;
        const tal::StallWatch watch{loop, tal::Path{file.string()}, 300ms};

        answer(loop, 1200ms);

        OUGHT(!std::filesystem::exists(file));

        // Held by computing, not by a call of the system: the error of the last call is still there.
        loop.post([&kept] {
            const auto until = std::chrono::steady_clock::now() + 1500ms;

            errno = ERANGE;

            while (std::chrono::steady_clock::now() < until) {
            }

            kept = errno;
        });
        (void)loop.turn();

        answer(loop, 1200ms);
    }

    SAME(kept, ERANGE);

    const std::string told = text_of(file);

    std::filesystem::remove(file);

    OUGHT(told.find("the loop silent for") != std::string::npos);
    OUGHT(told.find("(the loop)") != std::string::npos);
    OUGHT(told.find("tal-test+0x") != std::string::npos);
    OUGHT(told.find("the loop silent for", told.find("the loop silent for") + 1) == std::string::npos);
}

#endif
