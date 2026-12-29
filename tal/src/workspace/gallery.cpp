#include "tal/layouts.hpp"

#include <algorithm>
#include <utility>

#include "tal/controls.hpp"
#include "tal/document.hpp"
#include "tal/key.hpp"
#include "tal/layout.hpp"
#include "tal/style.hpp"
#include "tal/surface.hpp"
#include "tal/text.hpp"

namespace tal::workspace {

namespace {

// The inside of a tile where there is room for it, and the least it shrinks to.
constexpr Size roomy{20, 7};
constexpr Size tightest{14, 3};

// The most tiles in a row, and the cells between two tiles across and down where there is room.
constexpr int most_across = 4;
constexpr Size roomy_gap{2, 1};

// The lines of the frame of a tile on both of its sides.
constexpr int framed = 2;

// How the tiles stand: how many in a row, the inside of each, and the cells between two of them.
struct Tiling {
    int across = 1;
    Size inside = roomy;
    Size gap = roomy_gap;

    // A tile with its frame.
    [[nodiscard]] Size tile() const { return Size{inside.wide + framed, inside.high + framed}; }

    // The rows of `many` tiles.
    [[nodiscard]] int rows(int many) const { return (many + across - 1) / across; }

    // The room of `many` tiles.
    [[nodiscard]] Size whole(int many) const {
        const int down = rows(many);

        return Size{across * tile().wide + (across - 1) * gap.wide, down * tile().high + (down - 1) * gap.high};
    }
};

// `many` tiles in `room`: as many in a row as there may be, first narrowed and a cell closer to
// each other, then fewer in a row; rows that do not fit are lower, with nothing between them. The
// same tiling comes out for the room it takes as for the room it was given.
[[nodiscard]] Tiling tiled(int many, Size room) {
    Tiling made;

    made.across = std::max(std::min(many, most_across), 1);

    if (made.whole(many).wide > room.wide) {
        made.gap.wide = 1;

        for (;; --made.across) {
            made.inside.wide = std::min((room.wide - (made.across - 1) * made.gap.wide) / made.across - framed, roomy.wide);

            if (made.inside.wide >= tightest.wide || made.across == 1) break;
        }

        made.inside.wide = std::max(made.inside.wide, 1);
    }

    if (made.whole(many).high > room.high) {
        made.gap.high = 0;
        made.inside.high = std::clamp(room.high / made.rows(many) - framed, tightest.high, roomy.high);
    }

    return made;
}

// What a cell of the lit tile says of `seat`: a new pane `empty` ("+ empty" when that fits every
// new cell of the tile, else "+"); a pane that stays its number; one taking in cards "1 ← 3 4".
std::string said_of(const Seat& seat, const std::string& empty) {
    if (!seat.pane) return empty;

    std::string made = std::to_string(*seat.pane + 1);

    for (std::size_t at = 0; at < seat.joined.size(); ++at) made += (at == 0 ? " ← " : " ") + std::to_string(seat.joined[at] + 1);

    return made;
}

}

// The gallery of the layouts `offered` (their ids, in order), in the class "gallery": a tile each,
// up to four in a row, fewer and smaller where the room is small (`tiled`), a frame around a
// drawing of its panes (the part "tile", twin and in the state `current` for the one under the
// cursor, `at`; in the state `mark` for `current`, the layout of the workspace, which has ● in the
// corner, the part "now"), the number in the top edge (the part "number") and the panes in the part
// "cell". The tile lit (`lit`: the one under the mouse, else the cursor's) shows where the `panes`
// panes there are now would sit (`seated`), its cell chosen (`chosen`: the one under the mouse,
// else the one Tab moved to, else the last): a pane that stays with its number (the part "kept"), a
// new empty one, "+" where its cell is too narrow for more (the part "new"), the one taking in the
// cards of the panes that go with their numbers after "←" (the part "joins"). An id of no layout is
// left out. The arrows move the cursor (up and down a row), Tab the chosen cell, Enter or a click
// picks a tile (a click the cell under it), a digit from 1 picks that tile at once: `LayoutPicked`
// with its name and cell. The cursor starts on `current`, or, when that names none of them, on the
// first. With the name of a card `carried`, its chosen cell shows "◆" and the name under its words
// (the part "carried"), and the card carried over the gallery lights the cell under it (the part
// "aim"), the words by the pointer naming the layout and the cell; dropped on a cell, it picks it.
Gallery::Gallery(std::shared_ptr<const Words> words, std::vector<std::string> offered, std::string current, std::size_t panes, std::optional<std::string> carried)
    : words_(std::move(words)), current_(std::move(current)), had_(panes), carried_(std::move(carried)) {
    add_class("gallery");
    set_focusable(true);

    for (std::string& one : offered)
        if (layout_of(one) != nullptr && std::find(offered_.begin(), offered_.end(), one) == offered_.end()) offered_.push_back(std::move(one));

    for (std::size_t which = 0; which < offered_.size(); ++which)
        if (offered_[which] == current_) at = which;

    hooks_.add(on<KeyEvent>([this](KeyEvent& what) {
        const std::size_t many = offered_.size();
        const auto across = static_cast<std::size_t>(tiled(static_cast<int>(many), area().size).across);
        const char32_t letter = what.key.letter();

        if (what.key.mods() != Mods{} || many == 0) return;

        if (letter >= U'1' && letter < U'1' + static_cast<char32_t>(many)) {
            what.take();
            pick(static_cast<std::size_t>(letter - U'1'));

            return;
        }

        const std::size_t now = *at;

        switch (what.key.code()) {
            case Code::left: at = now == 0 ? 0 : now - 1; break;
            case Code::right: at = std::min(now + 1, many - 1); break;
            case Code::up: at = now < across ? now : now - across; break;
            case Code::down: at = now + across < many ? now + across : now; break;
            case Code::tab: {
                const std::size_t cells = panes_of(layout_of(offered_[now])->shape);

                cell_ = (cell_.value_or(cells - 1) + 1) % cells;
                pointed_.reset();
                repaint();

                break;
            }
            case Code::enter: pick(now, cell_); break;
            default: return;
        }

        if (*at != now) cell_.reset();

        what.take();
    }));

    hooks_.add(on<DragOver>([this](DragOver& what) {
        auto* load = dynamic_cast<Carriage*>(what.carried.get());

        if (load != nullptr) load->clear_aim();

        if (!carried_) return;

        const std::optional<Pointed> under = pointed_at(what.screen);

        if (under != pointed_ || !aiming_) {
            pointed_ = under;
            aiming_ = true;
            repaint();
        }

        if (!under || !under->cell) return;

        what.accept(*this);

        if (load != nullptr) load->set_aim(words_->to_cell(under->tile + 1, *under->cell + 1), Aiming::target);
    }));

    hooks_.add(on<Dropped>([this](Dropped&) {
        if (!carried_ || !pointed_ || !pointed_->cell) return;

        pick(pointed_->tile, pointed_->cell);
    }));

    hooks_.add(on<MouseEvent>([this](MouseEvent& what) {
        const std::optional<Pointed> under = pointed_at(what.screen);

        if (what.press == Press::move) {
            if (under != pointed_ || aiming_) {
                aiming_ = false;
                pointed_ = under;
                repaint();
            }

            return;
        }

        if (what.press != Press::click || what.button != MouseButton::left || !under) return;

        what.take();
        pick(under->tile, under->cell);
    }));
}

// The tile that shows where the panes would sit: the one under the mouse, else the cursor's.
std::size_t Gallery::lit() const { return pointed_ ? pointed_->tile : *at; }

// The cell of the lit tile picked for now: the one under the mouse, else the one Tab moved to; none
// (the last) without either.
std::optional<std::size_t> Gallery::chosen() const { return pointed_ ? pointed_->cell : cell_; }

// Picks the tile `which` with its cell `cell`: `LayoutPicked` with its layout's name and the cell;
// nothing for a tile there is not.
void Gallery::pick(std::size_t which, std::optional<std::size_t> cell) {
    if (which >= offered_.size()) return;

    at = which;

    LayoutPicked told{offered_[which], cell};

    notify(told);
}

// The tiles as they stand in the room there is.
Size Gallery::measure(Limits room) const {
    const auto many = static_cast<int>(offered_.size());

    return many == 0 ? Size{0, 0} : tiled(many, room.most).whole(many);
}

// Every tile: its frame and number, the ● of the layout of the workspace, its panes; in the lit
// one, where the panes would sit, each cell's words kept within it. A card carried is named under
// them, or in their place where the cell is one row high.
void Gallery::paint(Canvas& onto) const {
    const Document* in = document();
    const bool unicode = in == nullptr || display().unicode;

    for (std::size_t which = 0; which < offered_.size(); ++which) {
        const Layout& one = *layout_of(offered_[which]);
        const Area box = tile(which);
        const bool on = which == *at;
        States states;

        states.set(State::current, on);
        states.set(State::mark, one.id == current_);

        const Look frame = look("tile", states);
        const Lines lines = in != nullptr ? in->sheet().lines(on ? Border::twin : Border::thin, unicode) : StyleSheet{}.lines(Border::thin, false);

        onto.frame(box, lines, frame);
        (void)onto.put({box.at.x + 1, box.at.y}, " " + std::to_string(which + 1) + " ", look("number", states));

        if (one.id == current_) (void)onto.put({box.at.x + box.size.wide - 4, box.at.y}, " ● ", look("now", states));

        const std::vector<Area> areas = cells_of(which);
        const bool shown = which == lit();
        const std::vector<Seat> seats = seated(had_, areas.size(), chosen());
        std::string empty = words_->new_pane();
        const int needed = text::width(empty, rendering());

        for (std::size_t at_cell = 0; at_cell < areas.size(); ++at_cell)
            if (!seats[at_cell].pane && needed > areas[at_cell].size.wide) empty = "+";

        for (std::size_t at_cell = 0; at_cell < areas.size(); ++at_cell) {
            const Area& area = areas[at_cell];
            const Seat& seat = seats[at_cell];
            const bool landing = shown && carried_ && chosen() == at_cell;
            const bool alone = landing && area.size.high < 2;
            const std::string part = !shown ? "cell" : landing && aiming_ ? "aim" : !seat.pane ? "new" : seat.joined.empty() ? "kept" : "joins";
            const Look look_of = look(part, states);
            const std::string said = shown && !alone ? said_of(seat, empty) : std::string{};
            const int wide = text::width(said, rendering());
            Canvas inside = onto.within(area);

            inside.fill(Area{{0, 0}, area.size}, look_of);
            (void)inside.put({std::max((area.size.wide - wide) / 2, 0), (area.size.high - 1) / 2 - (landing ? 1 : 0)}, said, look_of);

            if (landing) (void)inside.put({0, alone ? 0 : (area.size.high - 1) / 2 + 1}, "◆ " + *carried_, look("carried", states));
        }
    }
}

// The cells of the tile `which`, counted from the gallery's corner, each a cell short of the line
// to the next one.
std::vector<Area> Gallery::cells_of(std::size_t which) const {
    const Area box = tile(which);
    const Area inside{{box.at.x + 1, box.at.y + 1}, {box.size.wide - framed, box.size.high - framed}};
    std::vector<Area> made;

    for (const Area& area : cells(layout_of(offered_[which])->shape, inside)) {
        const int right = area.at.x + area.size.wide < inside.at.x + inside.size.wide ? 1 : 0;
        const int below = area.at.y + area.size.high < inside.at.y + inside.size.high ? 1 : 0;

        made.push_back(Area{area.at, {std::max(area.size.wide - right, 1), std::max(area.size.high - below, 1)}});
    }

    return made;
}

// The frame of the tile `which`, counted from the gallery's corner.
Area Gallery::tile(std::size_t which) const {
    const Tiling how = tiled(static_cast<int>(offered_.size()), area().size);
    const Size size = how.tile();
    const auto column = static_cast<int>(which) % how.across;
    const auto row = static_cast<int>(which) / how.across;

    return Area{{column * (size.wide + how.gap.wide), row * (size.high + how.gap.high)}, size};
}

// The tile under `screen`, a spot of the screen, with the cell under it there (none on the frame
// and the lines between cells); none between the tiles and beside them.
std::optional<Gallery::Pointed> Gallery::pointed_at(Spot screen) const {
    const std::optional<Spot> here = local(screen);
    const auto inside = [&here](const Area& box) { return here->x >= box.at.x && here->x < box.at.x + box.size.wide && here->y >= box.at.y && here->y < box.at.y + box.size.high; };

    if (!here) return std::nullopt;

    for (std::size_t which = 0; which < offered_.size(); ++which) {
        if (!inside(tile(which))) continue;

        const std::vector<Area> areas = cells_of(which);

        for (std::size_t cell = 0; cell < areas.size(); ++cell)
            if (inside(areas[cell])) return Pointed{which, cell};

        return Pointed{which, std::nullopt};
    }

    return std::nullopt;
}

// The window of the layouts, large as no other (in the class "layouts"), loose: the gallery of the
// layouts `offered` for a workspace of `panes` panes, the cursor on `current`. A layout picked
// closes the window and is told on with its cell (`LayoutPicked`); Esc, or a press outside it
// (which goes on to what lies beneath), closes it. For a card `carried` (its name), the title asks
// where it should go, and a hint under the gallery says how.
LayoutsForm::LayoutsForm(std::shared_ptr<const Words> words, std::vector<std::string> offered, std::string current, std::size_t panes, std::optional<std::string> carried)
    : Window(carried ? words->placing(*carried) : words->layouts(), Modal::loose) {
    add_class("layouts");

    Column& column = children().add<Column>();

    gallery_ = &column.children().add<Gallery>(words, std::move(offered), std::move(current), panes, carried);

    if (carried) {
        Label& hint = column.children().add<Label>(words->placing_hint());

        hint.add_class("hint");
        hint.elide = Elide::end;
    }

    heard_.add(gallery_->on<LayoutPicked>([this](LayoutPicked& what) {
        const std::shared_ptr<Node> kept = shared_from_this();
        LayoutPicked told_on{what.layout, what.cell};

        close();
        notify(told_on);
    }));
}

// The focus goes to the gallery once the window is first laid out; to be called right after it is
// opened, whose layers give the focus to the first node that takes it.
void LayoutsForm::focus_first() {
    standing_ = on<Arranged>([this, done = false](Arranged&) mutable {
        if (std::exchange(done, true)) return;

        gallery_->focus();
    });
}

}
