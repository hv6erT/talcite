#include "tal/app.hpp"

#include <algorithm>
#include <array>
#include <csignal>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tal/crypto.hpp"
#include "tal/notify.hpp"
#include "tal/port.hpp"

#include "decoder.hpp"
#include "ending.hpp"
#include "hexing.hpp"
#include "palette.hpp"
#include "sixeling.hpp"
#include "telling.hpp"
#include "unicode.hpp"

namespace tal {

namespace {

// The code `run` returns after the end `why` of the terminal: as the shell gives a program the
// signal ended (128 and SIGHUP for a terminal closed, 128 and SIGTERM for an end told); on Windows
// the code of a console program ended by its window, STATUS_CONTROL_C_EXIT.
int ended_code(Ending why) {
#ifdef _WIN32
    (void)why;

    return static_cast<int>(0xC000013Au);
#else
    return 128 + (why == Ending::closed ? SIGHUP : SIGTERM);
#endif
}

// A picture shown in pixels at `at`, with what it shows and which of its cells are seen: a sign for
// each by rows, `whole` when all are.
struct Placement {
    Spot at;
    Picture picture;
    std::vector<char> seen{};
    bool whole = true;

    // The cells of the screen it stands in, seen or not.
    [[nodiscard]] Area area() const { return Area{at, picture.size}; }

    // The place of the cell `where` of the screen among its own.
    [[nodiscard]] std::size_t index(Spot where) const {
        return static_cast<std::size_t>(where.y - at.y) * static_cast<std::size_t>(picture.size.wide) + static_cast<std::size_t>(where.x - at.x);
    }
};

// Whether two placements are the same picture at the same cell.
[[nodiscard]] bool same_place(const Placement& one, const Placement& two) { return one.picture.mark == two.picture.mark && one.at == two.at; }

// Whether `all` has the picture of `one` at its cell.
[[nodiscard]] bool stands(const std::vector<Placement>& all, const Placement& one) {
    return std::any_of(all.begin(), all.end(), [&one](const Placement& other) { return same_place(one, other); });
}

// A frame as it goes to the terminal: the document's surface, with its pictures in pixels where the
// terminal shows them. The cells that show one go out blank, with the paper they had and the
// picture's mark, so that they never equal an ordinary cell and comparing frames sees every change
// between the picture and characters.
//
// A picture is seen whole when every cell of its rectangle carries its mark and no cell elsewhere
// does. One covered in part (by a window, a menu, the name of what is carried, the edge of a
// scroll) shows in pixels where it is seen when it is a sixel that can be cut by the `cell` and the
// surface knows where it stands (`Picture::at`). Any other stays in characters, and its cells lose
// the mark, and so does one with a cell seen outside `room`. Without pictures in pixels every cell
// goes out as it is, without a mark.
class Frame {
public:
    Frame(const Surface& made, Graphics kind, Area room, Size cell) : made_(made), bare_(cells(made.size())) {
        if (kind == Graphics::none) return;

        struct Found {
            Area bounds;
            std::size_t many = 0;
        };

        std::vector<std::pair<std::uint32_t, Found>> found;
        const Size size = made.size();

        for (int y = 0; y < size.high; ++y)
            for (int x = 0; x < size.wide; ++x) {
                const std::uint32_t mark = made.at({x, y}).picture;

                if (mark == 0) continue;

                auto one = std::find_if(found.begin(), found.end(), [mark](const auto& known) { return known.first == mark; });

                if (one == found.end()) one = found.insert(found.end(), {mark, Found{Area{{x, y}, {1, 1}}, 0}});

                Area& bounds = one->second.bounds;
                const int right = std::max(bounds.at.x + bounds.size.wide, x + 1);
                const int left = std::min(bounds.at.x, x);

                bounds = Area{{left, bounds.at.y}, {right - left, y + 1 - bounds.at.y}};
                ++one->second.many;
            }

        for (const auto& [mark, one] : found) {
            const Picture* const shown = made.picture(mark);

            if (shown == nullptr || one.bounds.common(room) != one.bounds) continue;

            const std::size_t all = static_cast<std::size_t>(shown->size.wide) * static_cast<std::size_t>(shown->size.high);
            const bool whole = one.bounds.size == shown->size && one.many == all;

            if (!whole) {
                if (kind != Graphics::sixel || !shown->at || !shown->sixel) continue;

                if (one.bounds.common(Area{*shown->at, shown->size}) != one.bounds || !sixeling::divisible(*shown->sixel, shown->size, cell)) continue;
            }

            if (kind == Graphics::kitty && (!shown->pixels || shown->still >= shown->pixels->stills().size())) continue;

            Placement placed{whole ? one.bounds.at : *shown->at, *shown, std::vector<char>(all, 0), whole};

            for (int y = one.bounds.at.y; y < one.bounds.at.y + one.bounds.size.high; ++y)
                for (int x = one.bounds.at.x; x < one.bounds.at.x + one.bounds.size.wide; ++x) {
                    if (made.at({x, y}).picture != mark) continue;

                    bare_[index({x, y})] = mark;
                    placed.seen[placed.index({x, y})] = 1;
                }

            placed_.push_back(std::move(placed));
        }
    }

    // The size.
    [[nodiscard]] Size size() const { return made_.size(); }

    // The cell at `where` as it goes out: blank with its paper and the mark where a picture shows
    // in pixels, otherwise the surface's cell without a picture.
    [[nodiscard]] Cell at(Spot where) const {
        const Cell& one = made_.at(where);

        if (const std::uint32_t mark = bare_[index(where)]; mark != 0) {
            Cell made{" ", Look{}, mark, 0};

            made.look.paper = one.look.paper;

            return made;
        }

        if (one.picture == 0) return one;

        Cell made = one;

        made.picture = 0;

        return made;
    }

    // The address of the link `link`.
    [[nodiscard]] std::string_view address(std::uint32_t link) const { return made_.address(link); }

    // The pictures shown in pixels, in the order their first cells come.
    [[nodiscard]] const std::vector<Placement>& placed() const { return placed_; }

private:
    // Room for a mark per cell of `size`.
    [[nodiscard]] static std::vector<std::uint32_t> cells(Size size) { return std::vector<std::uint32_t>(static_cast<std::size_t>(size.wide) * static_cast<std::size_t>(size.high), 0); }

    // The place of the cell `where` among them.
    [[nodiscard]] std::size_t index(Spot where) const {
        return static_cast<std::size_t>(where.y) * static_cast<std::size_t>(made_.size().wide) + static_cast<std::size_t>(where.x);
    }

    const Surface& made_;
    std::vector<std::uint32_t> bare_;
    std::vector<Placement> placed_;
};

// What the terminal shows after the last frame, cell by cell, with the address of each link it
// shows. A frame compares with it the rows the document changed and takes those rows in; the others
// stand as they were. The surface gives a link's number to another address once no cell holds it,
// so a cell is the same as the one shown only when its link's address is the same too.
class Standing {
public:
    Standing() = default;

    // A blank screen of `size`, as after clearing it.
    explicit Standing(Size size)
        : size_(size), cells_(static_cast<std::size_t>(std::max(size.wide, 0)) * static_cast<std::size_t>(std::max(size.high, 0))) {}

    // The size.
    [[nodiscard]] Size size() const { return size_; }

    // The cell at `where`; a blank one outside.
    [[nodiscard]] Cell at(Spot where) const {
        if (where.x < 0 || where.y < 0 || where.x >= size_.wide || where.y >= size_.high) return Cell{};

        return cells_[static_cast<std::size_t>(where.y) * static_cast<std::size_t>(size_.wide) + static_cast<std::size_t>(where.x)];
    }

    // Whether the screen shows at `where` what the frame `made` has there, its link's address
    // included.
    [[nodiscard]] bool shows(const Frame& made, Spot where) const {
        const Cell one = made.at(where);

        if (!(one == at(where))) return false;

        if (one.link == 0) return true;

        const auto found = shown_.find(one.link);

        return found != shown_.end() && found->second == made.address(one.link);
    }

    // Row `y` of a frame of the same size, as it now stands on the screen.
    void note_shown_row(const Frame& made, int y) {
        if (y < 0 || y >= size_.high) return;

        for (int x = 0; x < size_.wide; ++x) {
            const Cell one = made.at({x, y});

            cells_[static_cast<std::size_t>(y) * static_cast<std::size_t>(size_.wide) + static_cast<std::size_t>(x)] = one;

            if (one.link != 0) shown_[one.link] = std::string{made.address(one.link)};
        }
    }

    // Forgets what stands in the cells of the picture `one`, which goes or moves: none of them is
    // the same as any cell of a frame until it is written again, since its pixels are there.
    void forget_picture(const Placement& one) {
        const Area gone = one.area().common(Area{{0, 0}, size_});

        for (int y = gone.at.y; y < gone.at.y + gone.size.high; ++y)
            for (int x = gone.at.x; x < gone.at.x + gone.size.wide; ++x) {
                Cell& held = cells_[static_cast<std::size_t>(y) * static_cast<std::size_t>(size_.wide) + static_cast<std::size_t>(x)];

                if (held.picture == one.picture.mark) held = Cell{{}, {}, one.picture.mark, 0};
            }
    }

private:
    Size size_;
    std::vector<Cell> cells_;
    std::map<std::uint32_t, std::string> shown_;
};

// The squared distance between two channel values.
[[nodiscard]] int apart(int one, int two) { return (one - two) * (one - two); }

// The nearest entry of the 256-color palette: the 6x6x6 cube or the grey ramp. The closer of the
// two wins, because a grey from the cube may be farther than the separate grey ladder.
[[nodiscard]] int indexed(Color one) {
    const auto closest = [](int given) {
        int best = 0;

        for (int which = 1; which < 6; ++which)
            if (apart(given, palette::steps[static_cast<std::size_t>(which)]) < apart(given, palette::steps[static_cast<std::size_t>(best)]))
                best = which;

        return best;
    };

    const int red = closest(one.red);
    const int green = closest(one.green);
    const int blue = closest(one.blue);

    const int cube = apart(one.red, palette::steps[static_cast<std::size_t>(red)]) + apart(one.green, palette::steps[static_cast<std::size_t>(green)]) +
                     apart(one.blue, palette::steps[static_cast<std::size_t>(blue)]);

    int grey = (one.red + one.green + one.blue) / 3;
    int level = (grey - 8) / 10;

    level = level < 0 ? 0 : (level > 23 ? 23 : level);
    grey = 8 + 10 * level;

    const int plain = apart(one.red, grey) + apart(one.green, grey) + apart(one.blue, grey);

    if (plain < cube) return 232 + level;

    return 16 + 36 * red + 6 * green + blue;
}

// The nearest of the palette's sixteen basic colors. The values are xterm's; other terminals paint
// them a little differently, but choosing the nearest is an approximation anyway.
[[nodiscard]] int shortened(Color one) {
    int best = 0;
    int least = -1;

    for (int which = 0; which < 16; ++which) {
        const Color basic = palette::basics[static_cast<std::size_t>(which)];
        const int much = apart(one.red, basic.red) + apart(one.green, basic.green) + apart(one.blue, basic.blue);

        if (least < 0 || much < least) {
            least = much;
            best = which;
        }
    }

    return best;
}

// Appends the SGR parameters for an ink or paper color at the terminal's color level: 24-bit,
// 256-color, or the sixteen basic ones. Nothing for no color or a mono terminal.
void append_tint(const std::optional<Color>& one, bool ink, Colors how, std::string& into) {
    if (!one || how == Colors::mono) return;

    if (how == Colors::rgb) {
        into += ink ? ";38;2;" : ";48;2;";
        into += std::to_string(one->red) + ";" + std::to_string(one->green) + ";" + std::to_string(one->blue);

        return;
    }

    if (how == Colors::palette) {
        into += ink ? ";38;5;" : ";48;5;";
        into += std::to_string(indexed(*one));

        return;
    }

    const int which = shortened(*one);

    if (which < 8) into += ";" + std::to_string((ink ? 30 : 40) + which);
    else into += ";" + std::to_string((ink ? 90 : 100) + which - 8);
}

// Appends the SGR sequence for a look, always written from a reset. Computing the difference
// between two looks would save a few bytes but cost remembering which attribute turns off what;
// the cursor jumps are the expensive part anyway, not those few characters.
void append_look(const Look& what, Colors how, std::string& into) {
    into += "\x1b[0";

    if (what.bold) into += ";1";
    if (what.faint) into += ";2";
    if (what.italic) into += ";3";
    if (what.under) into += ";4";
    if (what.reverse) into += ";7";
    if (what.crossed) into += ";9";

    append_tint(what.ink, true, how, into);
    append_tint(what.paper, false, how, into);

    into += "m";
}

// Appends a cursor jump to `where` (zero-based).
void append_jump(Spot where, std::string& into) {
    into += "\x1b[" + std::to_string(where.y + 1) + ";" + std::to_string(where.x + 1) + "H";
}

// The kitty graphics protocol: appends the sending of one picture's frame. A frame goes to the
// terminal once, under the picture's mark, and after that it is only placed and taken away. Pixels
// (f=32, RGBA) in base64, in pieces of 4096 characters, the pieces after the first carrying only m
// and q; q=2 silences the answers that would otherwise come as keys. A picture that comes coded
// already (a drawing codes its bands on the pool) goes as it is, zlib in base64 (o=z); any other
// goes raw.
void append_kitty_frame(const Picture& one, std::string& into) {
    const media::Pixels& pixels = *one.pixels;
    const std::string coded = one.coded ? std::string{} : crypto::base64(pixels.stills()[one.still].rgba);
    const std::string& sent = one.coded ? *one.coded : coded;
    constexpr std::size_t piece = 4096;

    for (std::size_t at = 0;; at += piece) {
        const bool more = at + piece < sent.size();

        into += "\x1b_G";

        if (at == 0)
            into += "a=t,f=32," + std::string{one.coded ? "o=z," : ""} + "s=" + std::to_string(pixels.size().width) + ",v=" + std::to_string(pixels.size().height) + ",i=" + std::to_string(one.mark) + ",";

        into += more ? "q=2,m=1;" : "q=2,m=0;";
        into.append(sent, at, piece);
        into += "\x1b\\";

        if (!more) return;
    }
}

// Appends the placing of a picture sent before, over its rectangle of cells: in columns and rows
// (c, r), so that the terminal fits it into them even where we know the cell's size wrong, and C=1
// leaves the cursor where it is, which is why with kitty the last row may hold a picture.
void append_placement(const Placement& one, std::string& into) {
    append_jump(one.at, into);

    into += "\x1b_Ga=p,i=" + std::to_string(one.picture.mark) + ",c=" + std::to_string(one.picture.size.wide) + ",r=" +
            std::to_string(one.picture.size.high) + ",C=1,q=2\x1b\\";
}

// Appends the taking away of the picture `mark` from the screen (d=i, the terminal keeps its
// pixels) or its forgetting (d=I, the pixels go too).
void append_removal(std::uint32_t mark, bool forget, std::string& into) {
    into += "\x1b_Ga=d,d=";
    into += forget ? 'I' : 'i';
    into += ",i=" + std::to_string(mark) + ",q=2\x1b\\";
}

// The rectangles that hold the cells marked in `cells`, a sign for each cell of `size` by rows, and
// no other: the runs of each row, joined downward where they are alike.
[[nodiscard]] std::vector<Area> rectangles(const std::vector<char>& cells, Size size) {
    std::vector<Area> made;

    for (int y = 0; y < size.high; ++y)
        for (int x = 0; x < size.wide;) {
            const auto marked = [&](int column) { return cells[static_cast<std::size_t>(y) * static_cast<std::size_t>(size.wide) + static_cast<std::size_t>(column)] != 0; };

            if (!marked(x)) {
                ++x;

                continue;
            }

            const int from = x;

            while (x < size.wide && marked(x)) ++x;

            const auto above = std::find_if(made.begin(), made.end(), [&](const Area& one) {
                return one.at.x == from && one.size.wide == x - from && one.at.y + one.size.high == y;
            });

            if (above != made.end()) ++above->size.high;
            else made.push_back(Area{{from, y}, {x - from, 1}});
        }

    return made;
}

// Appends the pixels of the sixel `one` over its cells marked in `stale`, a sign for each by rows,
// which the terminal shows without them, on a screen that takes sixels within `room`. The whole
// sequence goes when all of the picture is seen and most of it is stale, or when its parts would
// come out no shorter; otherwise only the parts, so that a small thing passing over a large picture
// costs what it uncovers.
void append_sixel(const Placement& one, const std::vector<char>& stale, Area room, Size cell, std::string& into) {
    const std::string& sixel = *one.picture.sixel;
    const Size size = one.picture.size;
    const auto many = static_cast<std::size_t>(std::count_if(stale.begin(), stale.end(), [](char sign) { return sign != 0; }));
    std::string parts;

    if (many == 0) return;

    if (!one.whole || (many * 2 <= stale.size() && sixeling::divisible(sixel, size, cell))) {
        const Area screen{{room.at.x - one.at.x, room.at.y - one.at.y}, room.size};

        for (const Area& part : rectangles(stale, size)) {
            const sixeling::Cutting cutting = sixeling::cut_out(sixel, size, cell, part, one.seen, screen);

            if (cutting.said.empty()) continue;

            append_jump({one.at.x + part.at.x, one.at.y + cutting.row}, parts);
            parts += cutting.said;
        }

        if (!one.whole || parts.size() < sixel.size()) {
            into += parts;

            return;
        }
    }

    append_jump(one.at, into);
    into += sixel;
}

// The longest address that goes to the terminal as a hyperlink, in bytes once escaped. Terminals
// keep a link's address in their own limits and cut or drop a longer one without a word; this is
// the limit of the strictest of them (VTE), and what is longer stays plain text.
constexpr std::size_t farthest = 2083;

// The address as a hyperlink may carry it, or nothing for an empty one or one above `farthest`.
// OSC 8 takes only printable ASCII, so every other byte (a space, a control character, each byte of
// a multibyte character) goes as %XX, the way an address is written anyway; an escape or a BEL can
// thus never end the control string early.
[[nodiscard]] std::optional<std::string> addressed(std::string_view address) {
    if (address.empty()) return std::nullopt;

    std::string made;

    for (const char letter : address) {
        const auto one = static_cast<unsigned char>(letter);

        if (one > 0x20 && one < 0x7F) {
            made += letter;
        } else {
            hex::append_escaped(one, made);
        }
    }

    if (made.size() > farthest) return std::nullopt;

    return made;
}

// The hyperlinks of a frame the terminal is given, by number, with their addresses as OSC 8
// carries them, gathered as the cells ask for them; none at all when the terminal does not take
// links.
class Addresses {
public:
    Addresses(const Frame& made, bool linking) : made_(made), linking_(linking) {}

    // The number the cell is written under: its link when the terminal gets it, otherwise none.
    [[nodiscard]] std::uint32_t of(const Cell& one) {
        if (!linking_ || one.link == 0) return 0;

        auto found = known_.find(one.link);

        if (found == known_.end()) found = known_.emplace(one.link, addressed(made_.address(one.link))).first;

        return found->second ? one.link : 0;
    }

    // The address of the link `mark`, which `of` gave.
    [[nodiscard]] const std::string& at(std::uint32_t mark) const { return *known_.at(mark); }

private:
    const Frame& made_;
    bool linking_;
    std::map<std::uint32_t, std::optional<std::string>> known_;
};

// Appends the switch to the hyperlink `mark` (OSC 8 with the number as its id), or its end for
// zero. A link is a state of the terminal like the look: it covers every character written until
// the next switch, wherever the cursor jumps in between.
void append_link(std::uint32_t mark, const Addresses& known, std::string& into) {
    if (mark == 0) {
        into += "\x1b]8;;\x1b\\";

        return;
    }

    into += "\x1b]8;id=" + std::to_string(mark) + ";" + known.at(mark) + "\x1b\\";
}

// Whether the terminal may count the cell's cluster in other cells than tal does: a cluster of
// several characters, which the terminal cuts and measures by its own rules (the conjuncts of Indic
// scripts, the vowels of Thai, the emoji sequences), a spacing mark or a prepended character, which
// a terminal following UAX #29 joins to the character beside it, unlike tal. The terminal moves its
// cursor by its own count, so what is written after such a cluster in one piece lands elsewhere
// than in its cells.
[[nodiscard]] bool uncertain(std::string_view cluster) {
    std::size_t at = 0;
    const std::optional<char32_t> first = text::decoded(cluster, at);

    if (!first) return false;

    return at < cluster.size() || text::unicode::spacing(*first) || text::unicode::prepending(*first);
}

// The longest gap between changed cells that is rewritten rather than jumped over.
constexpr int nearby = 4;

// Whether `cluster` parts words as a space does: a character of ASCII other than a letter or a
// digit, or one of the punctuation, symbols, arrows, box drawing, blocks, shapes and dingbats
// (U+2000 to U+2BFF) or of the punctuation of CJK (U+3000 to U+303F). No script joins or shapes a
// letter with such a sign, and they stand right beside text without a space: the frame of a
// window, the dots of a cut text, the bar of a scroll.
[[nodiscard]] bool parting(std::string_view cluster) {
    std::size_t at = 0;
    const std::optional<char32_t> first = text::decoded(cluster, at);

    if (!first) return false;

    const char32_t one = *first;

    if (one < 0x80) return !text::in_word(one);

    return (one >= 0x2000 && one <= 0x2BFF) || (one >= 0x3000 && one <= 0x303F);
}

// The end of the stretch of row `y` that starts at `x`: a space or a parting sign (`parting`)
// alone, or a word, the cells up to the next space or parting sign. The terminal joins and shapes
// characters only within a word, so a sign right after a word goes out after the jump that follows
// the word, in its own cell whatever the terminal counted for the word.
[[nodiscard]] int worded(const Frame& made, int y, int x) {
    const std::string& first = made.at({x, y}).cluster;

    if (first == " " || parting(first)) return x + 1;

    int end = x + 1;

    while (end < made.size().wide && made.at({end, y}).cluster != " " && !parting(made.at({end, y}).cluster)) ++end;

    return end;
}

// Whether a cell in [from, upto) of row `y` has a cluster the terminal may count otherwise.
[[nodiscard]] bool unsure(const Frame& made, int y, int from, int upto) {
    for (int x = from; x < upto; ++x)
        if (uncertain(made.at({x, y}).cluster)) return true;

    return false;
}

// Whether a cell in [from, upto) of row `y` differs from what the terminal has.
[[nodiscard]] bool altered(const Frame& made, const Standing& standing, int y, int from, int upto) {
    for (int x = from; x < upto; ++x)
        if (!standing.shows(made, {x, y})) return true;

    return false;
}

// The settings the terminal cannot guess from a frame: it has to be told them with a sequence and
// told to undo them with another.
struct Sending {
    Screen screen = Screen::none;
    Mouse mouse = Mouse::none;
    bool hover = false;
    bool bracketed_paste = false;
    bool focus = false;
    bool measuring = false;
};

// The effective screen, mouse, hover, bracketed-paste and focus settings. Tracking motion without a
// pressed button has nothing to measure in the terminal: no reply says whether ?1003 is understood.
// So the wish alone decides, and the default is off, because when on, it makes the terminal report
// every twitch of the pointer, even when nobody cares, and over ssh that is real traffic on the
// link. The window's focus (?1004) is reported whenever the terminal says it knows how.
//
// The cell is measured anew (`measuring`) on a terminal that told its cell in pixels when the
// application did not fix one: zooming changes it while the program runs. Mode 2048 asks for the
// size in-band with pixels at every change; a terminal that does not know it ignores it, and gets
// `CSI 16 t` at every change of the size instead. `cell` is the cell as last measured.
[[nodiscard]] Sending sending(const Capabilities& compat, const Setup& wish, Size cell) {
    Sending made;

    made.screen = wish.screen.value_or(compat.screen());
    made.mouse = wish.mouse.value_or(compat.mouse());
    made.hover = wish.hover.value_or(false);

    const Size used = wish.cell.value_or(cell);

    if (made.mouse == Mouse::pixels && (used.wide <= 0 || used.high <= 0)) made.mouse = Mouse::sgr;
    made.bracketed_paste = wish.bracketed_paste.value_or(compat.bracketed_paste());
    made.focus = compat.focus_events();
    made.measuring = !wish.cell.has_value() && compat.cell().wide > 0 && compat.cell().high > 0;

    return made;
}

// The cell in pixels while the mouse reports pixels (`Mouse::pixels`), for the decoder to turn
// them into cells; none while it reports cells. `cell` is the cell as last measured.
[[nodiscard]] std::optional<Size> pixelled(const Capabilities& compat, const Setup& wish, Size cell) {
    if (sending(compat, wish, cell).mouse != Mouse::pixels) return std::nullopt;

    return wish.cell.value_or(cell);
}

// The effective block-glyph density. The only field where the wish does not win outright:
// `Capabilities::blocks()` returns a ceiling, the density the terminal does not yet break up. A
// glyph wider than a cell breaks the surface, mouse hits and writing the difference, so the smaller
// of the two is taken.
[[nodiscard]] Blocks blocked(const Capabilities& compat, const Setup& wish) {
    const Blocks want = wish.blocks.value_or(Blocks::basic);
    const Blocks most = compat.blocks();

    return want < most ? want : most;
}

// How this terminal draws emoji sequences and spacing marks, from the probe's widths: a programmer
// (woman, ZWJ, laptop) two columns wide means it joins the sequence, a red heart with the emoji
// selector two columns wide means the selector widens, a Thai letter with its spacing vowel two
// columns wide means the vowel takes a cell of its own. Without an answer the rendering stays tal's
// usual one.
[[nodiscard]] text::Rendering drawn(const Capabilities& compat) {
    text::Rendering made;

    if (compat.joined() > 0) made.joined = compat.joined() <= 2;

    if (compat.varied() > 0) made.presented = compat.varied() >= 2;

    if (compat.spaced() > 0) made.spaced = compat.spaced() >= 2;

    return made;
}

// What holds for this terminal: the wish where it says something, otherwise the measurement, and
// the size and the cell as last measured.
[[nodiscard]] Abilities effective(const Capabilities& compat, const Setup& wish, Size size, Size cell) {
    Abilities made;

    made.size = size;
    made.colors = wish.colors.value_or(compat.colors());
    made.mouse = wish.mouse.value_or(compat.mouse());
    made.screen = wish.screen.value_or(compat.screen());
    made.shade = wish.shade.value_or(compat.shade());
    made.graphics = wish.graphics.value_or(compat.graphics());
    made.blocks = blocked(compat, wish);
    made.cell = wish.cell.value_or(cell);
    made.unicode = wish.unicode.value_or(compat.unicode());
    made.rendering = drawn(compat);
    made.links = wish.links.value_or(compat.links());
    made.titles = wish.titles.value_or(compat.titles());
    made.synchronized = wish.synchronized.value_or(compat.synchronized());
    made.bracketed_paste = wish.bracketed_paste.value_or(compat.bracketed_paste());

    return made;
}

// Turns mouse reporting on. ?1003 is added to tracking that is already on, and only when it is on:
// without mouse reporting at all nobody would send that motion. It is turned off first (in
// `disable_mouse`), because it covers what ?1002 does; turned off last, it would leave the terminal
// with the wider tracking for a moment.
//
// A terminal without SGR (1006) gets drags (1002) too, or selecting with the mouse would not work
// at all, and the urxvt encoding (1015), which writes cells in decimal: one that knows it reports
// past the 223rd column, where X10 cannot, and one that does not ignores the request. Pixels
// (1016) are SGR whose numbers count pixels instead of cells.
void enable_mouse(Console& out, Mouse given, bool hover) {
    if (given == Mouse::pixels) out.write("\x1b[?1000h\x1b[?1002h\x1b[?1016h");
    else if (given == Mouse::sgr) out.write("\x1b[?1000h\x1b[?1002h\x1b[?1006h");
    else if (given == Mouse::basic) out.write("\x1b[?1000h\x1b[?1002h\x1b[?1015h");

    if (given != Mouse::none && hover) out.write("\x1b[?1003h");
}

// Turns mouse reporting off, in the reverse order of `enable_mouse`.
void disable_mouse(Console& out, Mouse given, bool hover) {
    if (given != Mouse::none && hover) out.write("\x1b[?1003l");

    if (given == Mouse::pixels) out.write("\x1b[?1016l\x1b[?1002l\x1b[?1000l");
    else if (given == Mouse::sgr) out.write("\x1b[?1006l\x1b[?1002l\x1b[?1000l");
    else if (given == Mouse::basic) out.write("\x1b[?1015l\x1b[?1002l\x1b[?1000l");
}

// Switches to the alternate screen (1049, or the older 47).
void enter_alternate(Console& out, Screen given) {
    if (given == Screen::apart) out.write("\x1b[?1049h");
    else if (given == Screen::older) out.write("\x1b[?47h");
}

// Switches back from the alternate screen.
void leave_alternate(Console& out, Screen given) {
    if (given == Screen::apart) out.write("\x1b[?1049l");
    else if (given == Screen::older) out.write("\x1b[?47l");
}

// The look of the terminal's cursor before anyone asked for another one.
constexpr Caret usual{};

// Whether two carets look the same, wherever they stand.
[[nodiscard]] bool alike(const Caret& one, const Caret& two) { return one.form == two.form && one.blink == two.blink; }

// The sequence that asks the terminal for a cursor's shape (DECSCUSR, `CSI Ps SP q`): 0 for its
// usual one, 1 and 2 a block, 3 and 4 an underline, 5 and 6 a bar, the odd ones blinking.
[[nodiscard]] std::string shaping(const Caret& shape) {
    int number = 0;

    switch (shape.form) {
        case Caret::Form::usual: number = 0; break;
        case Caret::Form::block: number = shape.blink ? 1 : 2; break;
        case Caret::Form::underline: number = shape.blink ? 3 : 4; break;
        case Caret::Form::bar: number = shape.blink ? 5 : 6; break;
    }

    return "\x1b[" + std::to_string(number) + " q";
}

// The terminal's usual cursor back, when it was asked for another one; afterwards the shape is
// not known, since whoever takes the terminal may change it.
void restore_caret(Console& out, std::optional<Caret>& shaped) {
    if (!shaped || !alike(*shaped, usual)) out.write(shaping(usual));

    shaped.reset();
}

// Dressing the terminal: the screen, a hidden cursor, no autowrap, a cleared screen, the mouse,
// bracketed paste, the window's focus and the size in-band. Dressing and undressing are two halves
// of one thing, so they stand side by side and have one place: the constructor, the destructor and
// stepping aside for another program all use them. Written out in three places, they would drift
// apart at the first change.
void dress_terminal(Console& out, const Sending& now) {
    enter_alternate(out, now.screen);

    out.write("\x1b[?25l\x1b[?7l\x1b[2J\x1b[H");

    enable_mouse(out, now.mouse, now.hover);

    if (now.bracketed_paste) out.write("\x1b[?2004h");

    if (now.focus) out.write("\x1b[?1004h");

    if (now.measuring) out.write("\x1b[?2048h");
}

// Undressing the terminal, in the reverse order of `dress_terminal`.
void undress_terminal(Console& out, const Sending& now) {
    if (now.measuring) out.write("\x1b[?2048l");

    if (now.focus) out.write("\x1b[?1004l");

    if (now.bracketed_paste) out.write("\x1b[?2004l");

    disable_mouse(out, now.mouse, now.hover);

    out.write("\x1b[?7h\x1b[?25h");

    leave_alternate(out, now.screen);
}

// Sends only the difference between two sets of settings, not the whole: repeating ?1049h
// unconditionally on a terminal already on the alternate screen would cost a flicker, and for the
// mouse it would lose the intermediate state.
void send_changes(Console& out, const Sending& was, const Sending& now) {
    if (was.measuring != now.measuring) out.write(now.measuring ? "\x1b[?2048h" : "\x1b[?2048l");

    if (was.bracketed_paste != now.bracketed_paste) out.write(now.bracketed_paste ? "\x1b[?2004h" : "\x1b[?2004l");

    if (was.mouse != now.mouse || was.hover != now.hover) {
        disable_mouse(out, was.mouse, was.hover);
        enable_mouse(out, now.mouse, now.hover);
    }

    if (was.screen != now.screen) {
        leave_alternate(out, was.screen);
        enter_alternate(out, now.screen);

        out.write("\x1b[?25l\x1b[?7l\x1b[2J\x1b[H");
    }
}

// Reads the size from the console; true when it changed. A console that does not know its size (a
// pipe, a test) keeps the previous one, 80x25 at the start.
[[nodiscard]] bool measured(const Console& from, Size& size) {
    const std::optional<Size> now = from.size();

    if (!now.has_value() || now->wide <= 0 || now->high <= 0) return false;

    if (*now == size) return false;

    size = *now;

    return true;
}

// The writing of one frame's cells (`made`) into `into`, keeping the terminal's look, cursor and
// open link (`now`, `at`, `linked`) as they go; links the terminal is not given stay plain text.
struct Pen {
    const Frame& made;
    Addresses& known;
    const Colors& palette;
    std::string& into;
    Look& now;
    Spot& at;
    std::uint32_t& linked;

    // Rewrites the cells [from, upto) of row `y` instead of jumping over them, when that is
    // possible; returns whether it did. A cursor jump costs several bytes, a character one. A short
    // gap between changed cells is cheaper to rewrite than to jump over, provided the rewritten
    // cells come out exactly as they already are: the same look and the same hyperlink as the
    // current ones, no double-width character and nothing that is only its continuation, and no
    // picture, whose pixels writing the cell would erase.
    [[nodiscard]] bool bridged(int y, int from, int upto) const {
        if (upto - from > nearby) return false;

        for (int x = from; x < upto; ++x) {
            const Cell& one = made.at({x, y});

            if (one.picture != 0 || one.cluster.empty() || (x + 1 < made.size().wide && made.at({x + 1, y}).cluster.empty())) return false;

            if (!(one.look == now) || known.of(one) != linked) return false;
        }

        for (int x = from; x < upto; ++x) into += made.at({x, y}).cluster;

        return true;
    }

    // Brings the cursor to (x, y): rewriting a short stretch of cells when that is cheaper than a
    // jump, otherwise a jump.
    void move_cursor_to(int x, int y) {
        if (at == Spot{x, y}) return;

        if (at.y != y || at.x < 0 || at.x > x || !bridged(y, at.x, x)) append_jump({x, y}, into);

        at = Spot{x, y};
    }

    // Switches the terminal to the look, unless it has it already.
    void switch_look(const Look& look) {
        if (look == now) return;

        append_look(look, palette, into);

        now = look;
    }

    // Writes the cell at (x, y), where the cursor stands, after switching the look and the link
    // where they differ from the terminal's.
    void write_cell(int x, int y) {
        const Cell& one = made.at({x, y});

        switch_look(one.look);

        if (const std::uint32_t link = known.of(one); link != linked) {
            append_link(link, known, into);

            linked = link;
        }

        into += one.cluster;

        const bool broad = x + 1 < made.size().wide && made.at({x + 1, y}).cluster.empty();

        at.x += broad ? 2 : 1;

        // Autowrap is off, so at the last column the cursor stands in an undefined place; the
        // next character gets its own jump.
        if (at.x >= made.size().wide) at = Spot{-1, -1};
    }

    // Row `y` goes out by stretches: spaces and words. A word with a cluster the terminal may count
    // otherwise (`uncertain`) goes out whole whenever any of its cells changed, because the
    // terminal joins its characters by its own rules: its cells are erased first (ECH), so that
    // nothing of the previous picture stays where the terminal draws it narrower, and after it the
    // cursor jumps to the next cell instead of trusting the terminal's count. A terminal that drew
    // it wider covered the cells after it, so once such a word went out, the rest of the row goes
    // out again too, and `covered` says from which column. Elsewhere only the cells that differ
    // from what stands go.
    void write_row(int y, const Standing& standing, int& covered) {
        bool covering = false;

        for (int x = 0; x < made.size().wide;) {
            const int end = worded(made, y, x);

            if (unsure(made, y, x, end)) {
                if (covering || altered(made, standing, y, x, end)) {
                    move_cursor_to(x, y);

                    // ECH erases in the background of the current look, so the word's own goes
                    // first.
                    switch_look(made.at({x, y}).look);

                    into += "\x1b[" + std::to_string(end - x) + "X";

                    for (int on = x; on < end; ++on)
                        if (!made.at({on, y}).cluster.empty()) write_cell(on, y);

                    if (!covering) covered = x;

                    covering = true;
                }

                // Where the terminal's cursor stands after the word is not known, and the word
                // must not be rewritten as a mere gap either.
                at = Spot{-1, -1};
                x = end;

                continue;
            }

            for (; x < end; ++x) {
                const Cell& one = made.at({x, y});

                // The continuation of a wide character went out together with its first half.
                if (one.cluster.empty()) continue;

                if (!covering && standing.shows(made, {x, y})) continue;

                move_cursor_to(x, y);
                write_cell(x, y);
            }
        }
    }
};

}

// How long a turn waits for the loop's work while the terminal belongs to another program.
constexpr std::chrono::milliseconds glancing{100};

// The loop of an application: the program's work runs on it between hearings, and work posted to
// it, a timer set or a stop from any thread ends the hearing under way, so the application turns
// at once.
class Listening final : public Loop {
public:
    Listening(Port<Clock> time, Port<Console> console) : Loop(std::move(time)), console_(std::move(console)) {}

protected:
    // Ends the console's hearing, so that the application runs what was posted.
    void stir() override { console_->interrupt(); }

private:
    Port<Console> console_;
};

// The application's state, behind a pointer so the public header stays free of it.
struct App::Held {
    Held(Port<Console> with, Port<Clock> time) : console(with), compat(with), loop(std::move(time), std::move(with)) {}

    // Everything that reaches the terminal goes through this port: frames, the title, the mouse and
    // the screen, and also input, raw mode, the size and the double-click time.
    Port<Console> console;

    // It measures the terminal and decides nothing; it asks through the same console we draw on.
    const Capabilities compat;
    Decoder decoder;
    Listening loop;

    // The application's wish; the effective value is formed as wish.value_or(measurement).
    Setup wish;
    Abilities able;

    // The cell in pixels as last measured: the probe's at the start, then each new measurement
    // the terminal sends (`Measured`). Zero in either dimension while the terminal has not said.
    Size cell;

    // A fresh configuration invalidates the screen image just as a change of the window size does.
    bool shifted = false;

    Document* onto = nullptr;

    std::string spare;

    bool running = true;
    int code = 0;
    bool entered = false;
    bool fresh = true;

    Standing standing;

    // The document's count of frames at the last one drawn (`Document::framed`). A frame in
    // between, which someone else asked for, took its damage away; the next one is then compared
    // whole.
    std::uint64_t framed = 0;

    Look now;
    std::uint32_t linked = 0;
    Spot at{-1, -1};
    bool showing = false;

    // The cursor's shape the terminal was last asked for; at the start its usual one. Nothing when
    // it is not known: another program had the terminal meanwhile.
    std::optional<Caret> shaped = usual;

    Size size{80, 25};

    // The sixels standing after the last frame.
    std::vector<Placement> sixels;

    // The kitty pictures standing after the last frame, and the frames whose pixels the terminal
    // holds under their marks, as long as someone here still holds them too.
    std::vector<Placement> placed;
    std::vector<std::pair<std::uint32_t, std::weak_ptr<const media::Pixels>>> sent;

    // The notifier the application puts among the defaults for its lifetime, which shows notices
    // through this terminal when it knows a way, through the system otherwise.
    std::shared_ptr<telling::Terminal> notifier;

    // The notifier set among the defaults before the application, or none, which stands again at
    // its end.
    std::shared_ptr<Notifier> before;

    // How many times we have stepped out of the terminal's way. A counter, not a flag, because
    // nested stepping aside is allowed and means one thing: the first one leaves, the last one
    // returns.
    int away = 0;

    // Whether the terminal reports the moves of the mouse with no button held because the document
    // carries something (`follow_carrying`).
    bool watching = false;

    // The settings the terminal is dressed with now.
    [[nodiscard]] Sending dressing() const {
        Sending made = sending(compat, wish, cell);

        made.hover = made.hover || watching;

        return made;
    }

    // While the document carries something, the terminal is asked for every move of the mouse
    // (?1003): a release it kept to itself then shows by the first move with no button held, which
    // ends the carrying. Turning ?1003 off turns off all tracking of moves in xterm and Windows
    // Terminal, so the drags (?1002) are asked for again behind it.
    void follow_carrying() {
        const bool now = onto != nullptr && onto->carried() != nullptr;

        if (now == watching || away > 0) return;

        watching = now;

        if (!entered || wish.hover.value_or(false) || dressing().mouse == Mouse::none) return;

        console->write(watching ? "\x1b[?1003h" : "\x1b[?1003l\x1b[?1002h");
    }

    // Tells the decoder the cell its pixel reports count by, and whether it follows measurements.
    void tune_decoder() {
        decoder.set_pixel_cell(pixelled(compat, wish, cell));
        decoder.set_following(dressing().measuring);
    }

    // Asks the terminal for its cell in pixels again, when the cell is measured anew: after a
    // change of the size and after the terminal was someone else's. A terminal in mode 2048 tells
    // it by itself too, and the second answer, the same, changes nothing.
    void ask_cell_size() {
        if (dressing().measuring) console->write("\x1b[16t");
    }

    // Takes a new measurement of the cell: the mouse in pixels, the abilities and the document
    // follow it, and the screen is drawn whole again, because the pictures on it stand in the old
    // pixels. The application's own cell (`Setup::cell`) leaves measurements nothing to change.
    void take_measurement(const Measured& one) {
        if (!dressing().measuring || one.cell == cell) return;

        cell = one.cell;

        tune_decoder();

        able = effective(compat, wish, size, cell);
        shifted = true;

        tell_display();
    }

    // Hands what the decoder heard to its place: measurements to the application, the rest to the
    // document shown, which a handler may switch on the way, or let go (then the rest go nowhere).
    void hand_heard(const std::vector<Heard>& given) {
        for (const Heard& one : given) {
            if (const auto* measurement = std::get_if<Measured>(&one)) take_measurement(*measurement);
            else if (onto != nullptr) dispatch(one, *onto);
        }
    }

    // Tells the document shown what the terminal is.
    void tell_display() const {
        if (onto != nullptr) onto->set_display(Display{able.size, able.colors, able.unicode, able.rendering, able.graphics, able.blocks, able.cell});
    }

    // Takes away and forgets every kitty picture, on leaving and when handing the terminal over:
    // the other program gets a clean screen, and our marks could meet its own.
    void forget_pictures() {
        if (placed.empty() && sent.empty()) return;

        console->write("\x1b_Ga=d,d=A,q=2\x1b\\");

        placed.clear();
        sent.clear();
    }

    // Writes the frame in a single write, held whole by the terminal if it can (mode 2026).
    void deliver_frame(const std::string& into) {
        if (into.empty()) return;

        if (able.synchronized) console->write("\x1b[?2026h");

        console->write(into);

        if (able.synchronized) console->write("\x1b[?2026l");
    }
};

// Takes over the terminal: raw mode, the probe of its capabilities, then the dressing (alternate
// screen, hidden cursor, mouse) according to the wish. The application's loop is made here and,
// when it is the first loop, it is the program's loop that tasks run on. Notices go through the
// terminal while the application lives (`telling::Terminal` among the defaults).
App::App(Setup wish, Port<Console> console, Port<Clock> time) : held_(std::make_unique<Held>(std::move(console), std::move(time))) {
    Held& held = *held_;

    held.wish = std::move(wish);

    Console& out = *held.console;

    out.set_raw(true);

    // The probe has to happen on a prepared terminal, but before entering the alternate screen;
    // otherwise the probe characters would flicker on the application's clean screen.
    (void)held.compat.colors();

    held.spare = held.compat.rest();
    held.cell = held.compat.cell();

    dress_terminal(out, held.dressing());
    held.tune_decoder();

    held.entered = true;

    // The size only after entering the alternate screen: on Windows it is a different buffer, and
    // we measure the one we draw on.
    (void)measured(out, held.size);

    held.able = effective(held.compat, held.wish, held.size, held.cell);

    // Last, so that a constructor that throws leaves no notifier on a loop that is gone.
    held.before = defaults().held<Notifier>();
    held.notifier = std::make_shared<telling::Terminal>(held.console, telling::way(held.compat.named()), defaults().get<Notifier>(), held.loop);
    defaults().set<Notifier>(held.notifier);
}

// Gives the terminal back, in reverse order, however we got here. A terminal left in raw mode
// without a cursor is unusable, and the user has no way to undo it. When the terminal is handed
// to someone else right now there is nothing to undo: `Pause` did it on entry. Notices waiting are
// written first, the notifier set before the application stands again (none when none was set,
// unless another was set meanwhile), and the document shown lets go of the loop.
App::~App() {
    Held& held = *held_;

    held.notifier->close();

    if (defaults().held<Notifier>() == held.notifier) {
        if (held.before != nullptr) defaults().set<Notifier>(held.before);
        else defaults().clear<Notifier>();
    }

    if (held.onto != nullptr) {
        held.onto->set_home(nullptr);
        held.onto->app_ = nullptr;
    }

    if (held.away > 0) return;

    held.forget_pictures();

    if (held.entered) {
        restore_caret(*held.console, held.shaped);

        undress_terminal(*held.console, held.dressing());
    }

    held.console->set_raw(false);

    detail::end_again();
}

// The loop the application turns.
Loop& App::loop() { return held_->loop; }

// Applies a new wish at the next turn, on the loop, so that it always comes in between frames and
// on the application's thread, wherever it was asked.
void App::reconfigure(Setup wish) {
    held_->loop.post([held = held_.get(), wish = std::move(wish)]() mutable {
        const Sending was = held->dressing();

        held->wish = std::move(wish);

        send_changes(*held->console, was, held->dressing());
        held->tune_decoder();

        // Another screen hides the cursor; the next frame shows and places it again.
        held->showing = false;
        held->at = Spot{-1, -1};
        held->able = effective(held->compat, held->wish, held->size, held->cell);
        held->shifted = true;

        held->tell_display();
    });
}

// What holds for this terminal now: the wish, else the measurement.
const Abilities& App::abilities() const { return held_->able; }

// Shows `one`: it is told the terminal's size, colors, Unicode, rendering and the console's
// double-click time, and drawn whole at the next turn. Documents can be switched while running, as
// screens switch. The document checks its drops on the application's loop; one shown before lets
// go of it, and so does another application that showed this one. A document that goes is let
// go of (`forget`).
void App::show(Document& one) {
    Held& held = *held_;

    if (held.onto != nullptr && held.onto != &one) {
        held.onto->set_home(nullptr);
        held.onto->app_ = nullptr;
    }

    if (one.app_ != nullptr && one.app_ != this) one.app_->forget();

    held.onto = &one;
    one.app_ = this;
    one.set_home(&held.loop);

    one.set_double_click(held.console->double_click());

    held.tell_display();

    held.shifted = true;
}

// The document shown, or nothing before `show`.
Document* App::shown() const { return held_->onto; }

// Lets go of the document shown, which goes or is shown by another application: none is shown
// now (a document knows the application only while it is shown there). A turn under way ends after
// what it delivered, and the next one throws, as without one.
void App::forget() { held_->onto = nullptr; }

// Sets the window title (OSC 0), when titles are enabled. A title often comes from a file name or
// another program, so its control characters (C0, DEL and C1 as UTF-8) are left out: an escape or a
// BEL would end the title early and command the terminal with what follows.
void App::set_title(std::string_view said) {
    if (!held_->able.titles) return;

    std::string made = "\x1b]0;";

    for (std::size_t at = 0; at < said.size(); ++at) {
        const auto one = static_cast<unsigned char>(said[at]);

        if (one < 0x20 || one == 0x7F) continue;

        if (one == 0xC2 && at + 1 < said.size() && static_cast<unsigned char>(said[at + 1]) >= 0x80 &&
            static_cast<unsigned char>(said[at + 1]) <= 0x9F) {
            ++at;

            continue;
        }

        made += said[at];
    }

    made += "\x1b\\";

    held_->console->write(made);
}

// Draws a frame of the document shown, which `turn` has checked: the document makes it, and only
// the difference from the screen goes to the terminal, in a single write.
//
// Pictures go after the cells. A sixel lies on the cells under it, and writing a cell erases the
// pixels under it, so the cells go first and the pixels over them: of every cell the picture is
// seen in when it is new, moved or another frame of an animation, otherwise only of the cells
// written now (uncovered, or gone out again with the rest of their row). It keeps off the last row,
// since after a sixel the terminal moves the cursor below it, and below the last row there is only
// scrolling. A kitty picture is no part of the text, so what decides is what stands: one gone or
// moved is taken away before the cells, one new placed after them, its frame sent first when the
// terminal does not hold it yet, and the terminal forgets a frame once nobody here holds its
// pixels.
void App::draw() {
    Held& held = *held_;

    const std::uint64_t before = held.framed;
    const Surface& surface = held.onto->make_frame();
    const Size size = surface.size();
    const Graphics kind = held.able.graphics == Graphics::sixel && (held.able.cell.wide <= 0 || held.able.cell.high <= 0) ? Graphics::none : held.able.graphics;
    const Area room{{0, 0}, {size.wide, kind == Graphics::sixel ? size.high - 1 : size.high}};
    const Frame made{surface, kind, room, held.able.cell};
    std::string into;

    held.framed = held.onto->framed();

    // A size change or a fresh configuration invalidates the previous frame: we compare with a
    // blank screen, so everything comes out anew. Clearing the screen leaves kitty pictures, which
    // are no text, so they go too; their pixels stay, and the frame places them again.
    const bool reset = held.shifted || !(held.standing.size() == made.size());

    if (reset) {
        if (!held.placed.empty()) into += "\x1b_Ga=d,d=a,q=2\x1b\\";

        held.placed.clear();
        held.sixels.clear();

        into += "\x1b[0m\x1b[2J";

        held.standing = Standing{made.size()};
        held.now = Look{};
        held.at = Spot{-1, -1};
        held.shifted = false;
    }

    std::vector<Placement> sixels;
    std::vector<Placement> kitties;

    for (const Placement& one : made.placed()) (kind == Graphics::sixel ? sixels : kitties).push_back(one);

    // The rows that may differ from the screen: those painted, and those of a picture that came,
    // went or moved, since how all its cells go out hangs on it, whichever of them were painted.
    std::vector<int> rows;

    const auto take_rows = [&rows, size](const Area& one) {
        for (int y = std::max(one.at.y, 0); y < std::min(one.at.y + one.size.high, size.high); ++y) rows.push_back(y);
    };

    // Those of the pictures of `some` that do not stand among `others`.
    const auto take_changed = [&take_rows](const std::vector<Placement>& some, const std::vector<Placement>& others) {
        for (const Placement& one : some)
            if (!stands(others, one)) take_rows(one.area());
    };

    for (const Placement& one : held.sixels)
        if (!stands(sixels, one)) held.standing.forget_picture(one);

    if (reset || held.framed != before + 1) {
        for (int y = 0; y < made.size().high; ++y) rows.push_back(y);
    } else {
        for (const Area& one : surface.damaged()) take_rows(one);

        take_changed(sixels, held.sixels);
        take_changed(held.sixels, sixels);
        take_changed(kitties, held.placed);
        take_changed(held.placed, kitties);

        std::sort(rows.begin(), rows.end());
        rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
    }

    for (const Placement& one : held.placed)
        if (!stands(kitties, one)) append_removal(one.picture.mark, false, into);

    Addresses known{made, held.able.links};
    Pen pen{made, known, held.able.colors, into, held.now, held.at, held.linked};
    std::vector<int> covered(static_cast<std::size_t>(std::max(size.high, 0)), size.wide);

    for (const int y : rows) pen.write_row(y, held.standing, covered[static_cast<std::size_t>(y)]);

    // No link stays open past the frame: whatever reaches the terminal outside a frame must not
    // land inside one.
    if (held.linked != 0) {
        append_link(0, known, into);

        held.linked = 0;
    }

    for (const Placement& one : sixels) {
        if (!one.picture.sixel) continue;

        std::vector<char> stale = one.seen;

        if (stands(held.sixels, one)) {
            const Area on = one.area().common(room);

            for (int y = on.at.y; y < on.at.y + on.size.high; ++y)
                for (int x = on.at.x; x < on.at.x + on.size.wide; ++x)
                    if (char& sign = stale[one.index({x, y})]; sign != 0 && x < covered[static_cast<std::size_t>(y)] && held.standing.shows(made, {x, y})) sign = 0;
        }

        const std::size_t written = into.size();

        append_sixel(one, stale, room, held.able.cell, into);

        if (into.size() != written) held.at = Spot{-1, -1};
    }

    held.sixels = std::move(sixels);

    for (const Placement& one : kitties) {
        if (stands(held.placed, one)) continue;

        if (std::none_of(held.sent.begin(), held.sent.end(), [&one](const auto& was) { return was.first == one.picture.mark; })) {
            append_kitty_frame(one.picture, into);

            held.sent.emplace_back(one.picture.mark, one.picture.pixels);
        }

        append_placement(one, into);

        held.at = Spot{-1, -1};
    }

    held.placed = std::move(kitties);

    // The cursor comes from the document: where the node with the focus wants it, in its shape,
    // shown; hidden when there is none. The shape goes before the cursor shows.
    if (const std::optional<Caret> caret = held.onto->caret()) {
        append_jump(caret->at, into);

        held.at = caret->at;

        if (!held.shaped || !alike(*held.shaped, *caret)) {
            into += shaping(*caret);

            held.shaped = *caret;
        }

        if (!held.showing) {
            into += "\x1b[?25h";

            held.showing = true;
        }
    } else if (held.showing) {
        into += "\x1b[?25l";

        held.showing = false;
    }

    for (const int y : rows) held.standing.note_shown_row(made, y);

    // The terminal forgets a frame whose pixels nobody here holds any more: last, once the memory
    // of this frame (`placed`) holds what stands.
    std::erase_if(held.sent, [&into](const auto& one) {
        if (!one.second.expired()) return false;

        append_removal(one.first, true, into);

        return true;
    });

    held.deliver_frame(into);
}

// Asks `run` to end after the current turn, with `code`; from any thread.
void App::stop(int code) {
    held_->loop.post([held = held_.get(), code] {
        held->running = false;
        held->code = code;
    });
}

// Turns until `stop`; returns the code it was given.
int App::run() {
    while (turn()) {
    }

    return held_->code;
}

// One turn: the loop's work, then waiting for input, the loop's work, a timer or the decoder's
// deadline, whichever comes first; delivers what came, rings the document's timers and draws when
// the document changed. Returns false once `stop` was called. Throws std::logic_error when no
// document is shown; a document let go of during the turn ends it after what it delivered.
bool App::turn() {
    Held& held = *held_;

    if (held.onto == nullptr) throw std::logic_error("tal::App: no document shown");

    Console& console = *held.console;
    Clock& clock = held.loop.clock();

    // The terminal is handed over: input belongs to the other program, the screen to whatever it
    // writes there. Only the loop remains, so that timers and work can finish; it waits for them
    // by the real clock, which its condition measures, so `run` does not spin.
    // The end of the terminal (`Console::ending`): the document hears `Ended`, and `run` returns
    // with the code of that end, what comes after it in the program done as after `stop`.
    const auto ended = [&held](Ending why) {
        held.running = false;
        held.code = ended_code(why);

        Ended told{why};

        held.onto->deliver(told, *held.onto);
    };

    if (held.away > 0) {
        (void)held.loop.turn(std::chrono::steady_clock::now() + glancing);

        if (const std::optional<Ending> why = console.ending()) ended(*why);

        return held.running;
    }

    (void)held.loop.turn();

    // Keys pressed during the probe have waited since start-up; they go first.
    if (!held.spare.empty()) {
        const std::string given = std::move(held.spare);

        held.spare.clear();

        held.hand_heard(held.decoder.feed(given, clock.now()));
    }

    // The first frame is drawn before waiting, because the wait may have no limit.
    if (held.fresh && held.onto != nullptr) {
        held.fresh = false;

        draw();
    }

    if (!held.running || held.onto == nullptr) return held.running;

    // The wait ends at the nearest of the decoder's deadline (a lone Esc, a paste without its
    // end), the document's timer and the loop's timer, or without a limit; work posted meanwhile
    // ends it early (`Listening`). All three are measured by the loop's clock, which the document
    // shares unless it was given another one.
    std::optional<std::chrono::steady_clock::time_point> until = held.decoder.due();

    for (const auto& one : {held.onto->alarm(), held.loop.next()})
        if (one && (!until || *one < *until)) until = one;

    // A frame can leave the document due, when a handler of `Arranged` laid something out again for
    // the next frame (the focus going into a window just opened); that frame comes at once.
    if (held.onto->due()) until = clock.now();

    std::optional<std::chrono::milliseconds> patience;

    if (until) patience = std::max(std::chrono::ceil<std::chrono::milliseconds>(*until - clock.now()), std::chrono::milliseconds{0});

    const std::string given = console.hear(patience);

    if (const std::optional<Ending> why = console.ending()) {
        ended(*why);

        return held.running;
    }

    // Resumed after a stop: meanwhile the terminal belonged to the shell, which removed our
    // dressing and wrote on the screen. We dress it again and redraw everything, cursor included;
    // the cell may have changed meanwhile.
    if (console.resumed()) {
        if (held.entered) dress_terminal(console, held.dressing());

        held.ask_cell_size();

        held.shifted = true;
        held.showing = false;
        held.shaped.reset();
        held.at = Spot{-1, -1};
    }

    const auto now = clock.now();

    if (!given.empty()) held.hand_heard(held.decoder.feed(given, now));

    // The size is checked at every turn: the window may have changed just now, and with it the
    // cell, when the terminal zoomed.
    if (measured(console, held.size)) {
        held.able.size = held.size;

        held.ask_cell_size();
        held.tell_display();
    }

    // The decoder's time has come: the Esc was alone, or the paste lost its end.
    if (const auto settling = held.decoder.due(); settling && now >= *settling) held.hand_heard(held.decoder.settle_lapsed(now));

    if (held.onto == nullptr) return held.running;

    held.onto->ring();

    (void)held.loop.turn();

    held.follow_carrying();

    if (held.onto != nullptr && (held.onto->due() || held.shifted)) draw();

    return held.running;
}

// Steps out of the terminal's way: we undo exactly what the constructor set up, in reverse order.
// The program that runs meanwhile finds the terminal as we found it, and no notice of ours. Nested
// pauses are one: the first leaves, the last returns.
App::Pause::Pause(App& one) : app_(one) {
    Held& held = *app_.held_;

    if (held.away++ > 0) return;

    held.notifier->set_away(true);
    held.forget_pictures();

    if (held.entered) {
        restore_caret(*held.console, held.shaped);

        undress_terminal(*held.console, held.dressing());
    }

    held.console->set_raw(false);
}

// Takes the terminal back: raw mode and the dressing again, and a full repaint at the next turn,
// with the cursor shown and placed anew. The size and the cell may have changed while we were away.
// Notices told meanwhile are written last.
App::Pause::~Pause() {
    Held& held = *app_.held_;

    if (--held.away > 0) return;

    Console& console = *held.console;

    console.set_raw(true);

    if (held.entered) dress_terminal(console, held.dressing());

    held.ask_cell_size();

    held.shifted = true;
    held.fresh = true;
    held.showing = false;
    held.at = Spot{-1, -1};

    if (measured(console, held.size)) {
        held.able.size = held.size;

        held.tell_display();
    }

    held.notifier->set_away(false);
}

}
