#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "tal/geometry.hpp"

namespace tal::conhost {

struct Cell {
    char32_t glyph = U' ';
    std::u32string marks;
    std::uint8_t ink = 7;
    std::uint8_t paper = 0;
    bool under = false;
    bool trailing = false;

    friend bool operator==(const Cell&, const Cell&) = default;
};

struct Tracking {
    bool clicks = false;
    bool drags = false;
    bool moves = false;
    bool sgr = false;

    friend bool operator==(const Tracking&, const Tracking&) = default;
};

struct Rgb {
    int red = 0;
    int green = 0;
    int blue = 0;

    friend bool operator==(const Rgb&, const Rgb&) = default;
};

using Palette = std::array<Rgb, 16>;

[[nodiscard]] Palette classic();

[[nodiscard]] std::uint8_t nearest(const Palette& among, int red, int green, int blue);

class Screen {
public:
    Screen(Size size, std::uint8_t ink, std::uint8_t paper, Palette palette = classic());

    void feed(std::string_view bytes);

    void resize(Size size);

    void set_pixels(Size cell) { pixels_ = cell; }

    [[nodiscard]] Size size() const { return size_; }

    [[nodiscard]] const Cell& at(int x, int y) const;

    [[nodiscard]] Spot cursor() const { return cursor_; }

    [[nodiscard]] bool shown() const { return shown_; }

    [[nodiscard]] int caret() const { return caret_; }

    [[nodiscard]] bool apart() const { return apart_; }

    [[nodiscard]] const Tracking& tracking() const { return tracking_; }

    [[nodiscard]] std::vector<int> dirty();

    [[nodiscard]] std::string answers();

    [[nodiscard]] std::optional<std::string> title();

private:
    enum class Mode : std::uint8_t { ground, escape, csi, text, swallowed, ending };

    struct Pen {
        std::uint8_t ink = 7;
        std::uint8_t paper = 0;
        bool bold = false;
        bool under = false;
        bool reverse = false;
    };

    void take_byte(unsigned char byte);
    void take_escape_byte(unsigned char byte);
    void swallow_byte(unsigned char byte);
    void take_string_byte(unsigned char byte);
    void put(char32_t one);
    void run_control(unsigned char one);
    void dispatch(char last);
    void set_private_modes(bool on);
    void report_mode();
    void set_look();
    void set_color(std::size_t& at, bool foreground);
    void take_osc();
    void new_line();
    void erase_line(int how);
    void erase_screen(int how);
    void clear_cells(int x, int y, int much);
    void write_cell(int x, int y, const Cell& one);
    void touch_row(int y);
    void switch_screen(bool on, bool cursor);
    [[nodiscard]] Cell blank() const;
    [[nodiscard]] Cell inked(char32_t glyph) const;
    [[nodiscard]] int parameter(std::size_t which, int fallback) const;
    [[nodiscard]] Cell& cell(int x, int y);

    Size size_;
    std::vector<Cell> cells_;
    std::vector<Cell> kept_;
    Spot kept_cursor_{};
    std::vector<bool> dirty_;
    Spot cursor_{};
    Spot last_{-1, -1};
    Spot after_{-1, -1};
    bool pending_ = false;
    bool shown_ = true;
    int caret_ = 0;
    bool wrapping_ = true;
    bool apart_ = false;
    Tracking tracking_;
    Palette palette_;
    std::optional<Size> pixels_;

    std::uint8_t ink_;
    std::uint8_t paper_;
    Pen pen_;

    Mode mode_ = Mode::ground;
    bool lead_osc_ = false;
    std::string string_;
    std::vector<int> parameters_;
    char marker_ = 0;
    char intermediate_ = 0;
    std::size_t length_ = 0;
    std::string held_;

    std::string answers_;
    std::optional<std::string> title_;
};

struct Pressed {
    std::uint16_t key = 0;
    char16_t unit = 0;
    std::uint32_t state = 0;
    int repeat = 1;
};

[[nodiscard]] std::string typed(const Pressed& one, char16_t& pending);

struct Pointed {
    Spot at{};
    std::uint32_t buttons = 0;
    std::uint32_t flags = 0;
    std::uint32_t state = 0;
};

class Pointing {
public:
    [[nodiscard]] std::string pointed(const Pointed& one, const Tracking& wanted);

private:
    std::uint32_t held_ = 0;
};

}
