#include <string>

#include "tal/event.hpp"

namespace {

// Said by a program without a window.
struct Told : tal::Event {
    // The words `given`.
    explicit Told(std::string given) : words(std::move(given)) {}

    std::string words;
};

}

// A program without a terminal, linked with tal-core alone: it says an event of its own through a
// bell and hears it, and compares two keys, whose rule stands beside the events. The trial of the
// build reads its code of exit.
int main() {
    tal::Bell bell;
    std::string heard;
    Told told{"rang"};

    {
        const tal::Hook hook = bell.on<Told>([&heard](Told& what) { heard += what.words; });

        bell.ring(told);
    }

    bell.ring(told);

    return heard == "rang" && tal::alike(tal::Key{U'a'}, tal::Key{U'A'}) ? 0 : 1;
}
