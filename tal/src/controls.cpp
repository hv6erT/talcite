#include "tal/controls.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <string>
#include <utility>

#include "tal/document.hpp"
#include "tal/key.hpp"
#include "tal/style.hpp"
#include "tal/text.hpp"

#include "controlling.hpp"
#include "dropping.hpp"
#include "lettering.hpp"

namespace tal {

namespace {

// The edges of a button from the glyphs `glyph` gives: "button.left" and "button.right", within
// them for the primary button "button.primary.left" and "button.primary.right".
template <typename Glyphs>
[[nodiscard]] std::pair<std::string, std::string> edged(bool primary, Glyphs glyph) {
    std::string left{glyph("button.left")};
    std::string right{glyph("button.right")};

    if (primary) {
        left += glyph("button.primary.left");
        right.insert(0, glyph("button.primary.right"));
    }

    return {left, right};
}

// How long a busy gauge's block stands before it moves on: the eye sees motion, and an idle program
// wakes ten times a second, and only while something is really busy.
constexpr std::chrono::milliseconds beat{100};

// The widest text that never needs a second line: what a label measures without wrapping against.
constexpr int unbounded = 1 << 20;

}

namespace controlling {

// Whether `cluster` is the letter `letter`, the same character or, for ASCII, the same letter in
// the other case.
bool lettered(std::string_view cluster, std::optional<char32_t> letter) {
    std::size_t at = 0;
    const std::optional<char32_t> first = text::decoded(cluster, at);

    return first && lettering::same(*first, letter);
}

// Writes `said` at `at`, its first cluster that is `letter` in `marked` and the rest in `plain`;
// returns how many columns it took.
[[nodiscard]] int spelled(Canvas& onto, Spot at, std::string_view said, std::optional<char32_t> letter, const Look& plain, const Look& marked,
            text::Rendering how) {
    bool found = false;
    int x = at.x;

    for (const std::string_view one : text::clusters(said, how)) {
        const bool here = !found && lettered(one, letter);

        found = found || here;
        x += onto.put({x, at.y}, one, here ? marked : plain);
    }

    return x - at.x;
}

// Whether `key` is Enter or the space bar without modifiers: the keys that press a button.
bool pressing(Key key) {
    if (key.mods() != Mods{}) return false;

    return key.code() == Code::enter || key.letter() == U' ';
}

// Whether the mouse event is a click of the left button.
bool clicking(const MouseEvent& one) { return one.press == Press::click && one.button == MouseButton::left; }

// The name of a line's kind in the glyphs of a sheet; no border draws the thin lines.
std::string_view lined(Border kind) {
    switch (kind) {
        case Border::twin: return "twin";
        case Border::thick: return "thick";
        case Border::none:
        case Border::thin: break;
    }

    return "thin";
}

// Writes the stretch from `from` to `upto` of `whole` in a row of `wide` columns from `at`: cut as
// `elide` asks, with `dots` where it was cut, and stood as `justify` says. What lies under one of
// `marks` (bytes of `whole`) takes the look `marked` holds for that mark and, with an address,
// becomes a link; the rest and the dots take `plain`. Returns how many columns it took.
int line(Canvas& onto, Spot at, int wide, std::string_view whole, std::size_t from, std::size_t upto, const std::vector<Mark>& marks,
         const std::vector<Look>& marked, Elide elide, Edge justify, const Look& plain, std::string_view dots, text::Rendering how) {
    struct Stretch {
        std::size_t from = 0;
        std::size_t upto = 0;
    };

    // The pieces of the line in order: stretches of the text and, where it was cut, the dots.
    struct Piece {
        Stretch part;
        bool glyph = false;
    };

    const std::string_view view = whole.substr(from, upto - from);
    const int dotted = text::width(dots, how);
    std::vector<Piece> pieces{Piece{{from, upto}}};

    if (text::width(view, how) > wide && elide != Elide::none) {
        const std::vector<std::string_view> clusters = text::clusters(view, how);

        // The first clusters that fit `room` columns, as a stretch, and their width.
        const auto front = [&](int room, int& taken) {
            std::size_t end = from;

            taken = 0;

            for (const std::string_view one : clusters) {
                const int cells = text::width(one, how);

                if (taken + cells > room) break;

                taken += cells;
                end = static_cast<std::size_t>(one.data() - whole.data()) + one.size();
            }

            return Stretch{from, end};
        };

        // The last clusters that fit `room` columns, as a stretch.
        const auto back = [&](int room) {
            std::size_t start = upto;
            int taken = 0;

            for (auto one = clusters.rbegin(); one != clusters.rend(); ++one) {
                const int cells = text::width(*one, how);

                if (taken + cells > room) break;

                taken += cells;
                start = static_cast<std::size_t>(one->data() - whole.data());
            }

            return Stretch{start, upto};
        };

        const int room = wide - dotted;
        int taken = 0;

        if (room < 0) pieces = {Piece{front(wide, taken)}};
        else if (elide == Elide::end) pieces = {Piece{front(room, taken)}, Piece{{}, true}};
        else if (elide == Elide::start) pieces = {Piece{{}, true}, Piece{back(room)}};
        else {
            const Stretch first = front((room + 1) / 2, taken);

            pieces = {Piece{first}, Piece{{}, true}, Piece{back(room - taken)}};
        }
    }

    int length = 0;

    for (const Piece& one : pieces) length += one.glyph ? dotted : text::width(whole.substr(one.part.from, one.part.upto - one.part.from), how);

    const int spare = std::max(wide - length, 0);
    int x = at.x + (justify == Edge::start ? 0 : justify == Edge::middle ? spare / 2 : spare);

    for (const Piece& one : pieces) {
        if (one.glyph) {
            x += onto.put({x, at.y}, dots, plain);

            continue;
        }

        // The stretch cut where marks begin and end, each piece in its own look.
        std::vector<std::size_t> cuts{one.part.from, one.part.upto};

        for (const Mark& mark : marks)
            for (const std::size_t edge : {mark.from, mark.upto})
                if (edge > one.part.from && edge < one.part.upto) cuts.push_back(edge);

        std::sort(cuts.begin(), cuts.end());
        cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());

        for (std::size_t piece = 0; piece + 1 < cuts.size(); ++piece) {
            const std::size_t start = cuts[piece];
            const auto found = std::find_if(marks.begin(), marks.end(), [start](const Mark& mark) { return mark.from <= start && start < mark.upto; });
            const bool under = found != marks.end();
            const Look& chosen = under ? marked[static_cast<std::size_t>(found - marks.begin())] : plain;
            const int width = onto.put({x, at.y}, whole.substr(start, cuts[piece + 1] - start), chosen);

            if (under && !found->address.empty()) onto.link(Area{{x, at.y}, {width, 1}}, found->address);

            x += width;
        }
    }

    return x - at.x;
}

// The border and padding of a node of style `style` on each side: how far its content lies from the
// edges of its box.
Sides boxed(const Style& style) {
    const int line = style.border == Border::none ? 0 : 1;

    return Sides{style.padding.top + line, style.padding.right + line, style.padding.bottom + line, style.padding.left + line};
}

// The default of `told`, which `from` told: when nobody took it, the document of `from` opens its
// address (`Document::follow`).
void follow_unheeded(const Node& from, const Followed& told) {
    if (!told.taken() && from.document() != nullptr) from.document()->follow(told.address);
}

}

using controlling::clicking;
using controlling::lined;
using controlling::pressing;
using controlling::spelled;

namespace {

// Writes the line `y` of a label as `controlling::line` does, from `from` to `upto` of `whole` in
// `wide` columns; a line `cut` short (the last a label shows of more) ends in `dots` right after
// its text, the text cut at its end to leave room for them, the two standing together as
// `justify` says.
void write_line(Canvas& onto, int y, int wide, std::string_view whole, std::size_t from, std::size_t upto, const std::vector<Mark>& marks,
             const std::vector<Look>& marked, Elide elide, Edge justify, const Look& plain, std::string_view dots, text::Rendering how, bool cut) {
    if (!cut) {
        (void)controlling::line(onto, {0, y}, wide, whole, from, upto, marks, marked, elide, justify, plain, dots, how);

        return;
    }

    const int dotted = text::width(dots, how);
    const int taken = std::min(text::width(whole.substr(from, upto - from), how), std::max(wide - dotted, 0));
    const int spare = wide - taken - dotted;
    const int x = justify == Edge::end ? spare : justify == Edge::middle ? spare / 2 : 0;
    Canvas part = onto.within(Area{{x, y}, {taken, 1}});
    const int drawn = std::min(controlling::line(part, {0, 0}, taken, whole, from, upto, marks, marked, Elide::none, Edge::start, plain, dots, how), taken);

    (void)onto.put({x + drawn, y}, dots, plain);
}

}

// A label showing `said`, in the class "label". A click on a mark with an address tells `Followed`,
// and the document opens it when nobody takes it.
Label::Label(std::string said) : text(*this, Effect::layout, std::move(said)) {
    set_classes({"label"});

    hooks_.add(otherwise<MouseEvent>([this](MouseEvent& what) {
        if (what.press != Press::click || what.button != MouseButton::left || what.mods.ctrl) return;

        std::string address = linked(what.at);

        if (address.empty()) return;

        Followed one{std::move(address)};

        what.take();
        notify(one);
        controlling::follow_unheeded(*this, one);
    }));
}

// The address of the mark drawn at `at` of the label, drawn again as `paint` draws it; none where
// no mark with an address stands.
std::string Label::linked(Spot at) const {
    const Sides in = controlling::boxed(style());
    const int wide = area().size.wide - in.left - in.right;
    const int y = at.y - in.top;
    const std::vector<Stretch> shown = lines(wide);

    if (y < 0 || static_cast<std::size_t>(y) >= shown.size()) return {};

    const std::vector<Look> marked(marks->size(), look());

    const bool cut = *most_lines > 0 && std::cmp_equal(y + 1, *most_lines) && std::cmp_greater(shown.size(), *most_lines);

    return controlling::addressed(wide, at.x - in.left, rendering(), [&](Canvas& onto) {
        write_line(onto, 0, wide, *text, shown[static_cast<std::size_t>(y)].from, shown[static_cast<std::size_t>(y)].upto, *marks, marked, *elide, *justify,
                look(), glyph("elide"), rendering(), cut);
    });
}

// As wide as its widest line and as high as its lines, wrapped to the room when it wraps; at most
// `most_lines` of them when that is more than 0, the last then with room for the `elide` glyph.
Size Label::measure(Limits room) const {
    const std::string& said = *text;
    const text::Rendering how = rendering();
    std::vector<Stretch> shown = lines(*wrap ? room.most.wide : unbounded);
    const bool cut = *most_lines > 0 && std::cmp_greater(shown.size(), *most_lines);

    if (cut) shown.resize(static_cast<std::size_t>(*most_lines));

    int wide = 0;

    for (const Stretch& one : shown) wide = std::max(wide, text::width(std::string_view{said}.substr(one.from, one.upto - one.from), how));

    if (cut) {
        const int last = text::width(std::string_view{said}.substr(shown.back().from, shown.back().upto - shown.back().from), how) + text::width(glyph("elide"), how);

        wide = std::max(wide, *wrap ? std::min(last, room.most.wide) : last);
    }

    return Size{wide, static_cast<int>(shown.size())};
}

// The lines that show, as stretches of the text: one per line of the text, or, when it wraps, the
// lines `text::wrapped` makes at `wide` columns, without the spaces it leaves at the end of a line
// broken after them, since they show nothing and would only make the line look too wide.
std::vector<Label::Stretch> Label::lines(int wide) const {
    const std::string& said = *text;
    std::vector<Stretch> made;

    if (*wrap) {
        for (const std::string_view piece : text::wrapped(said, wide, rendering())) {
            const auto from = static_cast<std::size_t>(piece.data() - said.data());
            std::size_t upto = from + piece.size();

            while (upto > from && said[upto - 1] == ' ') --upto;

            made.push_back(Stretch{from, upto});
        }

        return made;
    }

    std::size_t start = 0;

    for (;;) {
        const std::size_t found = said.find('\n', start);

        if (found == std::string::npos) {
            made.push_back(Stretch{start, said.size()});

            return made;
        }

        made.push_back(Stretch{start, found});
        start = found + 1;
    }
}

// The lines one under another, each standing as `justify` says. A line wider than the label is cut
// where `elide` says, with the sheet's `elide` glyph in the gap; without elision its end is cut.
// Past `most_lines` (when more than 0) no line shows, and the last one shown ends in the glyph.
void Label::paint(Canvas& onto) const {
    const std::string& said = *text;
    const std::vector<Mark>& all = *marks;
    std::vector<Look> marked;

    marked.reserve(all.size());

    for (const Mark& one : all) marked.push_back(look(one.part));

    const std::vector<Stretch> shown = lines(onto.size().wide);
    const std::size_t most = *most_lines > 0 ? std::min(shown.size(), static_cast<std::size_t>(*most_lines)) : shown.size();

    for (std::size_t y = 0; y < most && static_cast<int>(y) < onto.size().high; ++y)
        write_line(onto, static_cast<int>(y), onto.size().wide, said, shown[y].from, shown[y].upto, all, marked, *elide, *justify, look(), glyph("elide"),
                rendering(), y + 1 == most && most < shown.size());
}

// A status line showing `said`, in the class "status", cut at its end when it does not fit.
Status::Status(std::string said) : Label(std::move(said)) {
    set_classes({"status"});

    elide = Elide::end;
}

// One row over the whole width it gets.
Size Status::measure(Limits room) const { return Size{room.most.wide, 1}; }

// A rule along `axis` with `named` in its middle as its title, in the class "rule".
Rule::Rule(Axis axis, std::string named) : title(*this, Effect::layout, std::move(named)), axis_(axis) { set_classes({"rule"}); }

// One row (or column) as long as the room's least, and long enough for the title with a line on
// either side.
Size Rule::measure(Limits room) const {
    if (axis_ == Axis::vertical) return Size{1, std::max(room.least.high, 1)};

    const int named = title->empty() ? 1 : text::width(*title, rendering()) + 4;

    return Size{std::max(room.least.wide, named), 1};
}

// The line drawn with the sheet's glyphs of the rule's kind (thin for none), and the title in the
// middle between two spaces, in the look of the part "title". The kind is the rule's own: a border
// from the sheet would frame the rule's box instead.
void Rule::paint(Canvas& onto) const {
    const std::string stem = std::string{"line."} + std::string{lined(*kind)} + ".";

    if (axis_ == Axis::vertical) {
        const std::string_view upright = glyph(stem + "upright");

        for (int y = 0; y < onto.size().high; ++y) (void)onto.put({0, y}, upright, look());

        return;
    }

    const std::string_view across = glyph(stem + "across");

    for (int x = 0; x < onto.size().wide; ++x) (void)onto.put({x, 0}, across, look());

    if (title->empty()) return;

    const std::string named = " " + *title + " ";
    const int width = text::width(named, rendering());

    (void)onto.put({std::max((onto.size().wide - width) / 2, 0), 0}, named, look("title"));
}

// A button for `one`: its text, its letter and whether it is enabled follow the action. Enter, the
// space bar and a click run the action; they are default actions, so the program may take the
// event before them. The primary button carries the class "primary" as well.
Button::Button(std::shared_ptr<Action> one) : action_(std::move(one)) {
    set_classes({"button"});
    set_focusable(true);
    enable(action_->enabled());

    hooks_.add(on<Changed>([this](Changed& what) {
        if (!what.of(primary)) return;

        if (*primary) add_class("primary");
        else drop_class("primary");
    }));

    hooks_.add(action_->on<Altered>([this](Altered& what) {
        enable(what.action.enabled());
        relayout();
    }));

    hooks_.add(otherwise<KeyEvent>([this](KeyEvent& what) {
        if (!pressing(what.key)) return;

        what.take();
        action_->run();
    }));

    hooks_.add(otherwise<MouseEvent>([this](MouseEvent& what) {
        if (!clicking(what)) return;

        what.take();
        action_->run();
    }));
}

// The text between the sheet's edges of a button with a space on each side: `[ text ]`, or
// `[< text >]` for the primary button, with the built-in glyphs; a sheet may leave the edges empty.
Size Button::measure(Limits room) const {
    (void)room;

    const auto [left, right] = edged(*primary, [this](std::string_view name) { return glyph(name); });

    return Size{text::width(left, rendering()) + text::width(action_->text(), rendering()) + text::width(right, rendering()) + 2, 1};
}

// The edges, the spaces and the text, its letter in the look of the part "key".
void Button::paint(Canvas& onto) const {
    const Look plain = look();
    const auto [left, right] = edged(*primary, [this](std::string_view name) { return glyph(name); });
    int x = onto.put({0, 0}, left + " ", plain);

    x += spelled(onto, {x, 0}, action_->text(), action_->letter(), plain, look("key"), rendering());

    (void)onto.put({x, 0}, " " + right, plain);
}

// A check box for `one`, ticked when `on`: its text, letter and whether it is enabled follow the
// action. Enter, the space bar and a click turn it over and then run the action. The state is
// `ticked`, not `on`, which would hide `Node::on`.
Tick::Tick(std::shared_ptr<Action> one, bool on) : ticked(*this, Effect::paint, on), action_(std::move(one)) {
    set_classes({"tick"});
    set_focusable(true);
    enable(action_->enabled());

    hooks_.add(action_->on<Altered>([this](Altered& what) {
        enable(what.action.enabled());
        relayout();
    }));

    hooks_.add(otherwise<KeyEvent>([this](KeyEvent& what) {
        if (!pressing(what.key)) return;

        what.take();
        toggle();
    }));

    hooks_.add(otherwise<MouseEvent>([this](MouseEvent& what) {
        if (!clicking(what)) return;

        what.take();
        toggle();
    }));
}

// The box and the text: `[x] text`.
Size Tick::measure(Limits room) const {
    (void)room;

    return Size{text::width(action_->text(), rendering()) + 4, 1};
}

// The box, ticked or not, and the text, its letter in the look of the part "key".
void Tick::paint(Canvas& onto) const {
    const Look plain = look();
    const int x = onto.put({0, 0}, *ticked ? "[x] " : "[ ] ", plain);

    (void)spelled(onto, {x, 0}, action_->text(), action_->letter(), plain, look("key"), rendering());
}

// Turns the box over and runs the action, which sees the new state.
void Tick::toggle() {
    ticked = !*ticked;

    action_->run();
}

// A group of radio options with the option `which` chosen (the last when it is past the end), in
// the class "choice". The group takes the focus as a whole, as a list does: Tab enters it once and
// leaves it once, the arrows, Home and End choose at once, as in Midnight Commander, and a click
// chooses the option under it. A group without options takes no focus.
Choice::Choice(std::vector<std::string> options, std::size_t which)
    : chosen(*this, Effect::paint, options.empty() ? 0 : std::min(which, options.size() - 1)), options_(std::move(options)) {
    set_classes({"choice"});
    set_focusable(!options_.empty());

    hooks_.add(otherwise<KeyEvent>([this](KeyEvent& what) {
        if (options_.empty() || what.key.mods() != Mods{}) return;

        const std::size_t now = std::min(*chosen, options_.size() - 1);
        const std::size_t last = options_.size() - 1;

        switch (what.key.code()) {
            case Code::up: chosen = now == 0 ? 0 : now - 1; break;
            case Code::down: chosen = std::min(now + 1, last); break;
            case Code::home: chosen = 0; break;
            case Code::end: chosen = last; break;
            default: return;
        }

        what.take();
    }));

    hooks_.add(otherwise<MouseEvent>([this](MouseEvent& what) {
        if (!clicking(what)) return;

        if (what.at.y < 0 || static_cast<std::size_t>(what.at.y) >= options_.size()) return;

        what.take();
        chosen = static_cast<std::size_t>(what.at.y);
    }));
}

// As wide as the widest option with its bracket, one row per option.
Size Choice::measure(Limits room) const {
    (void)room;

    int wide = 0;

    for (const std::string& one : options_) wide = std::max(wide, text::width(one, rendering()) + 4);

    return Size{wide, static_cast<int>(options_.size())};
}

// One row per option: `( ) option`, the chosen one with the sheet's dot in its bracket.
void Choice::paint(Canvas& onto) const {
    const Look plain = look();
    const std::string_view dot = glyph("choice.dot");

    for (std::size_t at = 0; at < options_.size() && static_cast<int>(at) < onto.size().high; ++at) {
        const int y = static_cast<int>(at);
        int x = onto.put({0, y}, "(", plain);

        x += onto.put({x, y}, at == *chosen ? dot : std::string_view{" "}, plain);
        x += onto.put({x, y}, ") ", plain);

        (void)onto.put({x, y}, options_[at], plain);
    }
}

// In the bracket of the chosen option.
std::optional<Caret> Choice::caret() const {
    if (*chosen >= options_.size()) return std::nullopt;

    return Caret{{1, static_cast<int>(*chosen)}};
}

// The list of a selection's options, `rows` of them at most, in a holder of the class "options" too
// (`dropping::Drop`), the chosen one current: the option taken is chosen.
class Select::Drop : public dropping::Drop {
public:
    explicit Drop(Select& owner)
        : dropping::Drop(owner, owner.options_, std::min(*owner.chosen, owner.options_.size() - 1), *owner.rows, "options") {}

protected:
    // Chooses the option `row`.
    void take_row(Node& owner, std::size_t row) override { static_cast<Select&>(owner).chosen = row; }
};

// A selection of one of `options`, the option `which` chosen (the last when it is past the end), in
// the class "select": the chosen option on one row with the sheet's mark at its right edge. Enter,
// the space bar and a click drop the list of the options; the side arrows, Home and End choose at
// once, and at an end of the options leave the key to the nodes above, as up and down are left for
// going between the fields. These are default actions, so the program may take the key first. A
// selection without options takes the focus, since it shows, but drops nothing and chooses nothing.
// Disabled, it closes its list.
Select::Select(std::vector<std::string> options, std::size_t which)
    : chosen(*this, Effect::paint, options.empty() ? 0 : std::min(which, options.size() - 1)), options_(std::move(options)) {
    set_classes({"select"});
    set_focusable(true);

    hooks_.add(on<Disabled>([this](Disabled&) { close(); }));

    hooks_.add(otherwise<KeyEvent>([this](KeyEvent& what) {
        if (options_.empty()) return;

        if (pressing(what.key)) {
            what.take();
            open();

            return;
        }

        if (what.key.mods() != Mods{}) return;

        const std::size_t now = std::min(*chosen, options_.size() - 1);
        const std::size_t last = options_.size() - 1;
        std::size_t next = now;

        switch (what.key.code()) {
            case Code::left: next = now == 0 ? now : now - 1; break;
            case Code::right: next = std::min(now + 1, last); break;
            case Code::home: next = 0; break;
            case Code::end: next = last; break;
            default: return;
        }

        if (next == now) return;

        what.take();
        chosen = next;
    }));

    hooks_.add(otherwise<MouseEvent>([this](MouseEvent& what) {
        if (!clicking(what)) return;

        what.take();
        open();
    }));
}

// Drops the list of the options under the selection, or over it when there is no room under it
// (`dropping::Drop`). Nothing without options or layers, while it shows, or while the selection
// cannot take the focus, being disabled.
void Select::open() {
    if (options_.empty() || opened()) return;

    auto drop = std::make_shared<Drop>(*this);

    if (drop->dropped()) drop_ = drop;
}

// Closes the list of the options, when it shows.
void Select::close() {
    if (const std::shared_ptr<Node> drop = drop_.lock()) static_cast<Drop&>(*drop).close();
}

// Whether the list of the options shows.
bool Select::opened() const { return !drop_.expired(); }

// One row, as wide as the widest option with the space and the mark after it.
Size Select::measure(Limits room) const {
    (void)room;

    int wide = 0;

    for (const std::string& one : options_) wide = std::max(wide, text::width(one, rendering()));

    return Size{wide + 2, 1};
}

// The chosen option cut at its end where it does not fit (`elide`), and the glyph `select.mark` at
// the right edge.
void Select::paint(Canvas& onto) const {
    const Look plain = look();
    const int wide = onto.size().wide;

    if (wide <= 0) return;

    (void)onto.put({wide - 1, 0}, glyph("select.mark"), plain);

    if (*chosen >= options_.size()) return;

    const std::string& shown = options_[*chosen];

    (void)controlling::line(onto, {0, 0}, wide - 2, shown, 0, shown.size(), {}, {}, Elide::end, Edge::start, plain, glyph("elide"), rendering());
}

// A progress bar in the class "gauge", empty and showing its percentage.
Gauge::Gauge() {
    set_classes({"gauge"});

    hooks_.add(on<Changed>([this](Changed& what) {
        if (what.of(busy)) keep_beating();
    }));

    hooks_.add(on<Arranged>([this](Arranged&) { keep_beating(); }));
}

// At least ten cells for the bar with its brackets, and five before it for the percentage.
Size Gauge::measure(Limits room) const { return Size{std::max(room.least.wide, (*percent ? 5 : 0) + 10), 1}; }

// The percentage, whole percents rounded down, so that 100% means done; then the bar in the sheet's
// glyphs: done cells in the look of the part "done", the cell under way an eighth at a time
// (`gauge.eighth.1` to `.7`, in the ink of "done" on the gauge's paper; a sheet without them
// leaves it as the rest), the rest in the gauge's look, so that the bar moves every percent from
// thirteen cells on. The brackets (`gauge.left`, `gauge.right`) take the cells their glyphs take,
// none when a sheet leaves them empty, and the bar the rest. A busy gauge shows a block running to
// and fro instead, and no number. The fraction is cut to [0, 1]; the inverted test also takes NaN,
// which is neither, as zero.
void Gauge::paint(Canvas& onto) const {
    const Look plain = look();
    const Look filled = look("done");
    const double part = !(*done >= 0.0) ? 0.0 : std::min(*done, 1.0);
    // A hair over the product, so that a fraction such as 0.29 is not taken for 28.99… percent.
    const double nudge = 1e-9;
    int x = 0;

    if (*percent) {
        std::string shown(5, ' ');

        if (!*busy) {
            const std::string number = std::to_string(static_cast<int>(std::floor(part * 100.0 + nudge)));

            shown = std::string(3 - number.size(), ' ') + number + "% ";
        }

        x += onto.put({0, 0}, shown, look("text"));
    }

    const int bar = onto.size().wide - x;
    const std::string_view left = glyph("gauge.left");
    const std::string_view right = glyph("gauge.right");
    const int before = text::width(left, rendering());
    const int after = text::width(right, rendering());

    if (bar < before + after) return;

    const int inner = bar - before - after;
    const std::string_view done_glyph = glyph("gauge.done");
    const std::string_view rest_glyph = glyph("gauge.rest");
    const int eighths = static_cast<int>(std::floor(part * inner * 8 + nudge));
    int from = 0;
    int upto = eighths / 8;
    const int under_way = *busy ? 0 : eighths % 8;

    if (*busy) {
        const int block = std::max(1, inner / 5);
        const int span = std::max(inner - block, 0);
        int at = span == 0 ? 0 : at_ % (2 * span);

        if (at > span) at = 2 * span - at;

        from = at;
        upto = at + block;
    }

    (void)onto.put({x, 0}, left, plain);

    for (int cell = 0; cell < inner; ++cell) {
        const bool lit = cell >= from && cell < upto;
        const std::string_view eighth = cell == upto && under_way > 0 ? glyph("gauge.eighth." + std::to_string(under_way)) : std::string_view{};

        if (!eighth.empty()) {
            Look partly = plain;

            partly.ink = filled.ink;
            (void)onto.put({x + before + cell, 0}, eighth, partly);

            continue;
        }

        (void)onto.put({x + before + cell, 0}, lit ? done_glyph : rest_glyph, lit ? filled : plain);
    }

    (void)onto.put({x + before + inner, 0}, right, plain);
}

// Keeps the busy block running on the document's clock while the gauge is busy and in a document,
// and stops it otherwise.
void Gauge::keep_beating() {
    if (!*busy || document() == nullptr) {
        beat_ = Timer{};

        return;
    }

    if (beat_.waiting()) return;

    beat_ = document()->after(beat, [this](Timer& one) {
        ++at_;
        repaint();
        one.restart(beat);
    });
}

}
