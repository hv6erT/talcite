#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tal/app.hpp"
#include "tal/clock.hpp"
#include "tal/console.hpp"
#include "tal/document.hpp"
#include "tal/node.hpp"
#include "tal/pixels.hpp"
#include "tal/surface.hpp"

#include "tal/testing.hpp"

#include "sixeling.hpp"

// Sixels covered and uncovered in part, moved and changed at random: what `App` writes goes to a
// model of a terminal, cells and pixels, and after every frame each cell must show what the
// document has there, its letter or exactly its part of the picture.

namespace {

using tal::Area;
using tal::Canvas;
using tal::Document;
using tal::Look;
using tal::Node;
using tal::Port;
using tal::Size;
using tal::Spot;

using Tone = std::array<int, 3>;

// A pixel of no color.
constexpr Tone clear{-1, -1, -1};

// The picture `mark` of `room` cells of `cell` pixels as RGBA: other colors for every mark, few
// enough for a palette to have them all, and holes seen through.
[[nodiscard]] tal::media::Pixels painted(std::uint32_t mark, Size room, Size cell) {
    const int wide = room.wide * cell.wide;
    const int high = room.high * cell.high;
    tal::Bytes made;

    for (int y = 0; y < high; ++y)
        for (int x = 0; x < wide; ++x) {
            const auto one = static_cast<std::uint32_t>(x * 7 + y * 13 + x * y) + mark * 5;

            made.push_back(static_cast<std::byte>(one % 6 * 51));
            made.push_back(static_cast<std::byte>(one / 6 % 6 * 51));
            made.push_back(static_cast<std::byte>(mark % 6 * 51));
            made.push_back(static_cast<std::byte>(one % 11 == 0 ? 0 : 255));
        }

    return {tal::media::Size{static_cast<std::uint32_t>(wide), static_cast<std::uint32_t>(high)}, {tal::media::Still{made, std::chrono::milliseconds{0}}}};
}

// A terminal as far as frames need it: letters a cell wide and the pixels over them, of which a
// cell written loses its own. A sixel reaching below the row before the last is noted (`reached`).
class Glass {
public:
    Glass(Size size, Size cell) : size_(size), cell_(cell) { wipe(); }

    // Takes what was written.
    void take(std::string_view text) {
        for (std::size_t at = 0; at < text.size();) {
            if (text.substr(at).starts_with("\x1bP")) {
                const std::size_t end = text.find("\x1b\\", at);

                draw_sixel(text.substr(at, end - at));
                at = end + 2;
            } else if (text.substr(at).starts_with("\x1b[")) {
                const std::size_t end = text.find_first_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz", at + 2);

                obey(text.substr(at + 2, end - at - 2), text[end]);
                at = end + 1;
            } else {
                std::size_t end = at + 1;

                while (end < text.size() && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) ++end;

                write(std::string{text.substr(at, end - at)});
                at = end;
            }
        }
    }

    // The letter of the cell `where`.
    [[nodiscard]] const std::string& letter(Spot where) const { return letters_[static_cast<std::size_t>(where.y * size_.wide + where.x)]; }

    // The pixel at (x, y).
    [[nodiscard]] const Tone& pixel(int x, int y) const { return pixels_[static_cast<std::size_t>(y * size_.wide * cell_.wide + x)]; }

    // How low the sixels reached, in pixels.
    [[nodiscard]] int reached() const { return reached_; }

    // How many bytes of sixels came.
    std::size_t drawn = 0;

private:
    // A blank screen.
    void wipe() {
        letters_.assign(static_cast<std::size_t>(size_.wide * size_.high), " ");
        pixels_.assign(static_cast<std::size_t>(size_.wide * cell_.wide * size_.high * cell_.high), clear);
    }

    // A control sequence: a jump, a cleared screen or cells erased; the rest shows nothing here.
    void obey(std::string_view what, char last) {
        if (last == 'J') {
            wipe();
        } else if (last == 'H') {
            const std::size_t part = what.find(';');

            at_ = part == std::string_view::npos ? Spot{0, 0} : Spot{std::stoi(std::string{what.substr(part + 1)}) - 1, std::stoi(std::string{what.substr(0, part)}) - 1};
        } else if (last == 'X') {
            const Spot from = at_;

            for (int left = std::stoi(std::string{what}); left > 0; --left) write(" ");

            at_ = from;
        }
    }

    // A letter where the cursor stands, the pixels of the cell gone.
    void write(std::string letter) {
        OUGHT(at_.y >= 0);

        if (at_.x >= size_.wide) return;

        letters_[static_cast<std::size_t>(at_.y * size_.wide + at_.x)] = std::move(letter);

        for (int y = 0; y < cell_.high; ++y)
            for (int x = 0; x < cell_.wide; ++x) set_pixel(at_.x * cell_.wide + x, at_.y * cell_.high + y, clear);

        ++at_.x;
    }

    // A sixel from the cursor on, its clear pixels leaving what is there; afterwards nobody knows
    // where the cursor stands.
    void draw_sixel(std::string_view text) {
        std::map<int, Tone> palette;
        std::size_t at = text.find('"') + 5;
        Tone tone = clear;
        int x = 0;
        int top = at_.y * cell_.high;

        const auto number = [&] {
            int made = 0;

            while (at < text.size() && text[at] >= '0' && text[at] <= '9') made = made * 10 + (text[at++] - '0');

            return made;
        };

        drawn += text.size();
        (void)number();
        ++at;
        (void)number();

        while (at < text.size()) {
            const char sign = text[at++];

            if (sign == '#') {
                const int which = number();

                if (at < text.size() && text[at] == ';') {
                    at += 3;

                    Tone made{};

                    for (int& one : made) {
                        one = number();

                        if (at < text.size() && text[at] == ';') ++at;
                    }

                    palette[which] = made;
                } else {
                    OUGHT(palette.contains(which));

                    tone = palette[which];
                }
            } else if (sign == '$') {
                x = 0;
            } else if (sign == '-') {
                x = 0;
                top += 6;
            } else {
                const int run = sign == '!' ? number() : 1;
                const int bits = (sign == '!' ? text[at++] : sign) - '?';

                for (int step = 0; step < run; ++step, ++x)
                    for (int row = 0; row < 6; ++row)
                        if ((bits & (1 << row)) != 0) set_pixel(at_.x * cell_.wide + x, top + row, tone);
            }
        }

        reached_ = std::max(reached_, top + 6);
        at_ = {-1, -1};
    }

    // Colors the pixel (x, y), which lies on the screen.
    void set_pixel(int x, int y, const Tone& tone) {
        OUGHT(x >= 0 && x < size_.wide * cell_.wide && y >= 0 && y < size_.high * cell_.high);

        pixels_[static_cast<std::size_t>(y * size_.wide * cell_.wide + x)] = tone;
    }

    Size size_;
    Size cell_;
    Spot at_{0, 0};
    std::vector<std::string> letters_;
    std::vector<Tone> pixels_;
    int reached_ = 0;
};

// A picture anywhere, off the screen in part too, with letters under it for whenever it is not in
// pixels, and things over it.
class Table : public Node {
public:
    Spot at{2, 1};
    Size size{7, 5};
    std::uint32_t mark = 1;
    std::shared_ptr<const std::string> sixel;
    std::vector<Area> covers;

    // Paints it again.
    void paint_again() { repaint(); }

protected:
    // The whole room.
    Size measure(tal::Limits room) const override { return room.most; }

    // Dots, the picture over its letters and the covers over it.
    void paint(Canvas& onto) const override {
        for (int y = 0; y < onto.size().high; ++y) (void)onto.put({0, y}, std::string(static_cast<std::size_t>(onto.size().wide), '.'), Look{});

        for (int y = 0; y < size.high; ++y)
            for (int x = 0; x < size.wide; ++x) (void)onto.put({at.x + x, at.y + y}, "p", Look{});

        onto.mark_picture({at, size}, tal::Picture{.mark = mark, .size = size, .sixel = sixel});

        for (const Area& one : covers)
            for (int y = 0; y < one.size.high; ++y)
                for (int x = 0; x < one.size.wide; ++x) (void)onto.put({one.at.x + x, one.at.y + y}, "c", Look{});
    }
};

// An application on a scripted console with a cell of `cell` pixels, showing a `Table` on a screen
// of 20 by 12, and the glass that takes what it writes.
struct Bench {
    explicit Bench(Size cell) : cell_(cell), glass(screen, cell) {
        tal::Setup wish;

        wish.graphics = tal::Graphics::sixel;
        wish.cell = cell;
        line->window = screen;
        repicture(1);
        app = std::make_unique<tal::App>(wish, Port<tal::Console>{line}, Port<tal::Clock>{clock});
        line->written.clear();
        app->show(document);
    }

    // Gives the table the picture `mark`.
    void repicture(std::uint32_t mark) {
        pixels = painted(mark, table.size, cell_);
        table.mark = mark;
        table.sixel = std::make_shared<const std::string>(tal::sixeling::sixel(pixels, 0));
    }

    // A frame, on the glass; how many bytes of sixels it took.
    std::size_t show() {
        const std::size_t before = glass.drawn;

        table.paint_again();
        (void)app->turn();
        glass.take(line->written);
        line->written.clear();

        return glass.drawn - before;
    }

    // Whether the cell `where` lies under something.
    [[nodiscard]] bool covered(Spot where) const {
        return std::any_of(table.covers.begin(), table.covers.end(), [&](const Area& one) { return one.contains(where); });
    }

    // Whether every cell of the glass shows what the document has: the letter, or the picture's
    // part, whose rows past the last whole band are clear.
    [[nodiscard]] bool agreed() const {
        const Area on = Area{table.at, table.size}.common(Area{{0, 0}, screen});
        const int kept = table.size.high * cell_.high / 6 * 6;
        const tal::Bytes& bytes = pixels.stills().front().rgba;
        bool low = false;

        for (int x = on.at.x; x < on.at.x + on.size.wide; ++x) low = low || (on.at.y + on.size.high == screen.high && !covered({x, screen.high - 1}));

        for (int y = 0; y < screen.high; ++y)
            for (int x = 0; x < screen.wide; ++x) {
                const Spot here{x, y};
                const bool pictured = !low && on.contains(here) && !covered(here);

                if (glass.letter(here) != (covered(here) ? "c" : pictured ? " " : on.contains(here) ? "p" : ".")) return false;

                for (int down = 0; down < cell_.high; ++down)
                    for (int across = 0; across < cell_.wide; ++across) {
                        Tone wanted = clear;
                        const int inner = (y - table.at.y) * cell_.high + down;
                        const std::size_t at = static_cast<std::size_t>(inner * table.size.wide * cell_.wide + (x - table.at.x) * cell_.wide + across) * 4;

                        if (pictured && inner < kept && bytes[at + 3] != std::byte{0})
                            for (std::size_t band = 0; band < 3; ++band) wanted[band] = (std::to_integer<int>(bytes[at + band]) * 100 + 127) / 255;

                        if (glass.pixel(x * cell_.wide + across, y * cell_.high + down) != wanted) return false;
                    }
            }

        return glass.reached() <= (screen.high - 1) * cell_.high;
    }

    static constexpr Size screen{20, 12};

    Size cell_;
    std::shared_ptr<tal::ScriptedConsole> line = std::make_shared<tal::ScriptedConsole>();
    std::shared_ptr<tal::ManualClock> clock = std::make_shared<tal::ManualClock>();
    Document document{Port<tal::Clock>{clock}};
    Table& table = document.children().add<Table>();
    tal::media::Pixels pixels;
    Glass glass;
    std::unique_ptr<tal::App> app;
};

}

// Covers of any size come, go and move over a picture that moves too, off the edges of the screen
// among others, and gives its place to another; with cells whose height is a number of bands and
// those whose is not, one lower than a band among them.
TRIAL("Sixels: after every change each cell shows its letter or its part of the picture") {
    for (const Size cell : {Size{10, 20}, Size{9, 21}, Size{8, 18}, Size{4, 5}}) {
        Bench bench{cell};
        std::mt19937 dice{static_cast<std::uint32_t>(cell.high)};
        std::uint32_t mark = 1;

        const auto rolled = [&dice](int least, int most) { return std::uniform_int_distribution<int>{least, most}(dice); };

        bench.show();

        OUGHT(bench.agreed());

        for (int step = 0; step < 400; ++step) {
            const int what = rolled(0, 9);

            if (what == 0) {
                bench.table.at = {rolled(-4, 17), rolled(-3, 10)};
            } else if (what == 1) {
                bench.table.at.x += rolled(-1, 1);
                bench.table.at.y += rolled(-1, 1);
            } else if (what == 2) {
                bench.repicture(++mark);
            } else if (what == 3 || bench.table.covers.empty()) {
                bench.table.covers.push_back(Area{{rolled(-1, 15), rolled(0, 11)}, {rolled(1, 8), rolled(1, 4)}});
            } else if (what == 4) {
                bench.table.covers.pop_back();
            } else {
                bench.table.covers.back().at.x += rolled(-2, 2);
                bench.table.covers.back().at.y += rolled(-1, 1);
            }

            bench.show();

            OUGHT(bench.agreed());
        }
    }
}

// The name of what is carried goes over a picture: only what it leaves is sent again, a small part
// of the picture, and nothing of it while nothing is uncovered.
TRIAL("Sixels: a small thing passing over a picture costs what it uncovers") {
    Bench bench{Size{10, 20}};
    const std::size_t whole = bench.show();

    bench.table.covers.push_back(Area{{4, 3}, {2, 1}});

    SAME(bench.show(), std::size_t{0});

    bench.table.covers.back().at = {5, 3};

    const std::size_t moved = bench.show();

    OUGHT(moved > 0 && moved * 10 < whole);

    bench.table.covers.clear();

    const std::size_t gone = bench.show();

    OUGHT(gone > 0 && gone * 5 < whole);
    SAME(bench.show(), std::size_t{0});
    OUGHT(bench.agreed());
}
