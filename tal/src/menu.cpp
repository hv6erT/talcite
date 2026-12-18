#include "tal/menu.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tal/document.hpp"
#include "tal/key.hpp"
#include "tal/style.hpp"
#include "tal/text.hpp"
#include "tal/window.hpp"

#include "controlling.hpp"
#include "lettering.hpp"
#include "tree.hpp"

namespace tal {

using controlling::boxed;
using controlling::clicking;
using controlling::lined;
using controlling::pressing;
using controlling::spelled;

namespace {

// Where `one` stands on the screen: its area moved by the corners of the nodes above it.
[[nodiscard]] Area screened(const Node& one) {
    Spot at = one.area().at;

    for (const Node* above = one.parent(); above != nullptr; above = above->parent()) at = Spot{at.x + above->area().at.x, at.y + above->area().at.y};

    return Area{at, one.area().size};
}

// The nearest layers above `one`, or none.
[[nodiscard]] Layers* layered(Node& one) {
    for (Node* at = one.parent(); at != nullptr; at = at->parent())
        if (auto* found = dynamic_cast<Layers*>(at)) return found;

    return nullptr;
}

// Whether `key` is held with neither Ctrl nor Alt.
[[nodiscard]] bool bare(Key key) { return !key.mods().ctrl && !key.mods().alt; }

// Whether a cluster of `said` is the letter `letter`.
[[nodiscard]] bool holding(std::string_view said, std::optional<char32_t> letter, text::Rendering how) {
    const std::vector<std::string_view> clusters = text::clusters(said, how);

    return std::any_of(clusters.begin(), clusters.end(), [letter](std::string_view one) { return controlling::lettered(one, letter); });
}

// `said` in at most `wide` columns: whole when it fits, otherwise its start and `dots` after it.
// Narrower than `dots` it is `dots` alone, which the canvas clips.
std::string cut(std::string_view said, int wide, std::string_view dots, text::Rendering how) {
    if (text::width(said, how) <= wide) return std::string{said};

    const int room = wide - text::width(dots, how);
    std::string made;
    int taken = 0;

    for (const std::string_view one : text::clusters(said, how)) {
        const int needs = text::width(one, how);

        if (taken + needs > room) break;

        made += one;
        taken += needs;
    }

    return made + std::string{dots};
}

}

// A position of a menu, in the class "menu": an action (its text, letter, shortcut and whether it
// is enabled follow the action), or the title of a submenu, marked on the right with the glyph
// `menu.more`. The mouse over it gives it the focus, as in Midnight Commander, and a click picks
// it.
class Menu::Item : public Node {
public:
    Item(std::shared_ptr<Action> one, std::string text, std::optional<char32_t> letter, std::shared_ptr<Menu> sub);

    // The text shown: the action's or the submenu's.
    [[nodiscard]] const std::string& shown() const { return action != nullptr ? action->text() : said; }

    // The letter that picks it: the action's or the submenu's.
    [[nodiscard]] std::optional<char32_t> letter() const { return action != nullptr ? action->letter() : marked; }

    std::shared_ptr<Action> action;
    std::string said;
    std::optional<char32_t> marked;
    std::shared_ptr<Menu> below;

protected:
    [[nodiscard]] Size measure(Limits room) const override;

    void paint(Canvas& onto) const override;

private:
    [[nodiscard]] std::string hint() const;

    [[nodiscard]] int mark_room() const;

    [[nodiscard]] int text_at() const;

    Hooks hooks_;
};

// A row of a menu holding a line between groups of positions, in the kind of the menu's frame and
// the look of its part "line", a column short of each side of the inside.
class Menu::Separator : public Node {
protected:
    void paint(Canvas& onto) const override;
};

// A button of the strip of a menu (`Menu::set_strip`), in the classes "menu" and "strip": the icon
// of its action alone, in its middle. It is enabled as its action is; the mouse over it gives it
// the focus, a click, Enter or the space bar runs its action, ← and → go to the enabled buttons
// beside it (round the ends).
class Menu::Tile : public Node {
public:
    explicit Tile(std::shared_ptr<Action> one);

    std::shared_ptr<Action> action;

protected:
    [[nodiscard]] Size measure(Limits room) const override;

    void paint(Canvas& onto) const override;

private:
    Hooks hooks_;
};

// The strip of a menu: a line, then its buttons (`Tile`) sharing the inside but two columns on each
// side evenly, a column apart, the columns left over going to the first ones.
class Menu::Strip : public Node {
public:
    explicit Strip(std::vector<std::shared_ptr<Action>> actions);

    // Whether a button of it may take the focus.
    [[nodiscard]] bool reachable() const;

    void focus_entering();

    void step_focus(Tile& from, int by);

protected:
    [[nodiscard]] Size measure(Limits room) const override;

    void arrange(Area inside) override;

    void paint(Canvas& onto) const override;

private:
    Tile* last_ = nullptr;
};

// The position for `one` (an action) or, without one, for the submenu `sub` shown as `text` with
// `letter`.
Menu::Item::Item(std::shared_ptr<Action> one, std::string text, std::optional<char32_t> letter, std::shared_ptr<Menu> sub)
    : action(std::move(one)), said(std::move(text)), marked(letter), below(std::move(sub)) {
    set_classes({"menu"});
    set_focusable(true);

    if (action != nullptr) {
        enable(action->enabled());

        hooks_.add(action->on<Altered>([this](Altered& what) {
            enable(what.action.enabled());
            relayout();
        }));
    }

    hooks_.add(otherwise<MouseEvent>([this](MouseEvent& what) {
        if (what.press == Press::move) {
            if (!focused()) focus();

            return;
        }

        if (!clicking(what)) return;

        what.take();

        if (auto* menu = dynamic_cast<Menu*>(parent())) menu->pick(*this);
    }));
}

// What stands on the right: the shortcut of the action, or the glyph `menu.more` of a submenu.
std::string Menu::Item::hint() const {
    if (below != nullptr) return std::string{glyph("menu.more")};

    return action->key() ? to_string(*action->key()) : std::string{};
}

// How wide the widest mark of the menu it stands in is (a position is only measured and drawn in
// one): the glyph `choice.dot` of an action that is on or off, the icon of an action that has one;
// none without either, so that every position leaves room for the widest.
int Menu::Item::mark_room() const {
    int made = 0;

    for (const Node& one : parent()->children()) {
        const auto* item = dynamic_cast<const Item*>(&one);

        if (item == nullptr || item->action == nullptr) continue;

        if (item->action->checked()) made = std::max(made, text::width(glyph("choice.dot"), rendering()));

        if (item->action->icon()) made = std::max(made, text::width(glyph(*item->action->icon()), rendering()));
    }

    return made;
}

// Where the text stands: two columns in, or, in a menu with marks (`mark_room`), a column in, the
// widest mark and a column after it, so that a mark touches neither the frame nor the text.
int Menu::Item::text_at() const {
    const int room = mark_room();

    return room > 0 ? 1 + room + 1 : 2;
}

// The text from where it stands (`text_at`) with two columns after it, and the hint four columns
// further.
Size Menu::Item::measure(Limits room) const {
    (void)room;

    const std::string aside = hint();
    const int wide = text_at() + text::width(shown(), rendering()) + 2;

    return Size{aside.empty() ? wide : wide + 4 + text::width(aside, rendering()), 1};
}

// The text where it stands (`text_at`), its letter in the look of the part "key" (none when
// disabled, since it picks nothing), and the hint against the right edge, two columns in, in the
// look of the part "hint" (plain while disabled). In a menu with marks the column after the first
// holds the glyph `choice.dot` for an action that is on, else the action's icon, in the look of the
// part "icon" (of the part "danger" for a destructive action; plain while disabled).
void Menu::Item::paint(Canvas& onto) const {
    const Look plain = look();
    const std::string aside = hint();

    if (mark_room() > 0 && action != nullptr) {
        if (action->checked().value_or(false)) (void)onto.put({1, 0}, glyph("choice.dot"), plain);
        else if (action->icon()) (void)onto.put({1, 0}, glyph(*action->icon()), enabled() ? look(action->destructive() ? "danger" : "icon") : plain);
    }

    (void)spelled(onto, {text_at(), 0}, shown(), enabled() ? letter() : std::nullopt, plain, look("key"), rendering());

    if (!aside.empty()) (void)onto.put({onto.size().wide - 2 - text::width(aside, rendering()), 0}, aside, enabled() ? look("hint") : plain);
}

// The line across the row but its first and last column.
void Menu::Separator::paint(Canvas& onto) const {
    const auto* menu = dynamic_cast<const Menu*>(parent());
    const Border kind = menu != nullptr ? menu->bordered() : Border::none;
    const std::string_view across = glyph("line." + std::string{lined(kind)} + ".across");
    const Look edge = menu != nullptr ? menu->ruled() : look();

    for (int x = 1; x + 1 < onto.size().wide; ++x) (void)onto.put({x, 0}, across, edge);
}

// The button of `one`.
Menu::Tile::Tile(std::shared_ptr<Action> one) : action(std::move(one)) {
    set_classes({"menu", "strip"});
    set_focusable(true);
    enable(action->enabled());

    hooks_.add(action->on<Altered>([this](Altered& what) {
        enable(what.action.enabled());
        repaint();
    }));

    hooks_.add(otherwise<KeyEvent>([this](KeyEvent& what) {
        const Key key = what.key;
        auto* strip = dynamic_cast<Strip*>(parent());
        auto* menu = strip != nullptr ? dynamic_cast<Menu*>(strip->parent()) : nullptr;

        if (strip == nullptr || menu == nullptr) return;

        if (key.mods() == Mods{} && (key.code() == Code::left || key.code() == Code::right)) {
            what.take();
            strip->step_focus(*this, key.code() == Code::right ? 1 : -1);

            return;
        }

        if (!pressing(key)) return;

        what.take();
        menu->run_action(action);
    }));

    hooks_.add(otherwise<MouseEvent>([this](MouseEvent& what) {
        if (what.press == Press::move) {
            if (!focused()) focus();

            return;
        }

        if (!clicking(what)) return;

        what.take();

        if (auto* strip = dynamic_cast<Strip*>(parent()))
            if (auto* menu = dynamic_cast<Menu*>(strip->parent())) menu->run_action(action);
    }));
}

// The icon with a column on each side, at least.
Size Menu::Tile::measure(Limits room) const {
    (void)room;

    return Size{action->icon() ? text::width(glyph(*action->icon()), rendering()) + 2 : 3, 1};
}

// Its ground, and the icon in the middle.
void Menu::Tile::paint(Canvas& onto) const {
    const Look plain = look();

    onto.fill(Area{{0, 0}, onto.size()}, plain);

    if (!action->icon()) return;

    const std::string_view icon = glyph(*action->icon());

    (void)onto.put({(onto.size().wide - text::width(icon, rendering())) / 2, 0}, icon, plain);
}

// A strip of the buttons of `actions`.
Menu::Strip::Strip(std::vector<std::shared_ptr<Action>> actions) {
    for (std::shared_ptr<Action>& one : actions) (void)children().add<Tile>(std::move(one));
}

// Whether a button of it is enabled.
bool Menu::Strip::reachable() const {
    for (const Node& one : children())
        if (one.enabled()) return true;

    return false;
}

// The focus comes in: to the button that had it last, while it is enabled, else to the first
// enabled one.
void Menu::Strip::focus_entering() {
    if (last_ != nullptr && last_->enabled()) {
        last_->focus();

        return;
    }

    for (Node& one : children())
        if (one.enabled()) {
            one.focus();

            return;
        }
}

// Gives the focus to the enabled button `by` (1 or -1) away from `from`, round the ends.
void Menu::Strip::step_focus(Tile& from, int by) {
    std::vector<Tile*> tiles;

    for (Node& one : children())
        if (auto* tile = dynamic_cast<Tile*>(&one); tile != nullptr && tile->enabled()) tiles.push_back(tile);

    if (tiles.empty()) return;

    const std::size_t many = tiles.size();
    const auto found = std::find(tiles.begin(), tiles.end(), &from);
    const std::size_t here = found == tiles.end() ? 0 : static_cast<std::size_t>(found - tiles.begin());
    Tile* next = tiles[by > 0 ? (here + 1) % many : (here + many - 1) % many];

    last_ = next;
    next->focus();
}

// The line and the row of buttons: as wide as the buttons, a column apart, with two columns on
// each side.
Size Menu::Strip::measure(Limits room) const {
    int wide = 4;
    bool first = true;

    for (Node& one : children()) {
        wide += one.measured(Limits{{0, 0}, room.most}).wide + (first ? 0 : 1);
        first = false;
    }

    return Size{wide, 2};
}

// The buttons in the second row, sharing the inside but two columns on each side evenly, a column
// apart; the columns that do not divide go to the first buttons.
void Menu::Strip::arrange(Area inside) {
    const auto many = static_cast<int>(children().size());

    if (many == 0) return;

    const int room = std::max(inside.size.wide - 4 - (many - 1), 0);
    const int each = room / many;
    int extra = room - each * many;
    int x = inside.at.x + 2;

    for (Node& one : children()) {
        const int wide = each + (extra > 0 ? 1 : 0);

        if (extra > 0) --extra;

        one.place(Area{{x, inside.at.y + 1}, {wide, inside.size.high > 1 ? 1 : 0}});
        x += wide + 1;
    }
}

// The line over the buttons, as a separator draws it.
void Menu::Strip::paint(Canvas& onto) const {
    const auto* menu = dynamic_cast<const Menu*>(parent());
    const Border kind = menu != nullptr ? menu->bordered() : Border::none;
    const std::string_view across = glyph("line." + std::string{lined(kind)} + ".across");
    const Look edge = menu != nullptr ? menu->ruled() : look();

    for (int x = 1; x + 1 < onto.size().wide; ++x) (void)onto.put({x, 0}, across, edge);
}

// An empty menu, in the classes "menu" and "box": the sheet gives the box its frame. The box is
// only the ground under its positions and takes no hover, so the sheet's hover look stays on
// them. The arrows go round the enabled positions, Home and End go to the first and the last,
// Enter, the space bar or a position's letter pick it, and the right arrow opens a submenu; these
// are default actions, so the program may take the key before them.
Menu::Menu() {
    set_classes({"menu", "box"});
    set_hoverable(false);

    hooks_.add(otherwise<KeyEvent>([this](KeyEvent& what) {
        const Key key = what.key;
        auto* item = dynamic_cast<Item*>(&what.target());

        if (key.mods() == Mods{}) {
            const Code code = key.code();

            if (code == Code::up || code == Code::down || code == Code::home || code == Code::end) {
                what.take();
                step_focus(what.target(), code == Code::down || code == Code::end ? 1 : -1, code == Code::home || code == Code::end);

                return;
            }

            if (code == Code::right && item != nullptr && item->below != nullptr) {
                what.take();
                pick(*item);

                return;
            }
        }

        if (item != nullptr && pressing(key)) {
            what.take();
            pick(*item);

            return;
        }

        if (key.letter() == 0 || !bare(key)) return;

        for (Node& one : children())
            if (auto* found = dynamic_cast<Item*>(&one); found != nullptr && found->focusable() && lettering::same(key.letter(), found->letter())) {
                what.take();
                found->focus();
                pick(*found);

                return;
            }
    }));
}

// Adds a position for `one` at the end.
void Menu::add(std::shared_ptr<Action> one) {
    if (one == nullptr) throw std::invalid_argument{"tal::Menu::add: no action"};

    (void)add_above_strip(std::make_shared<Item>(std::move(one), std::string{}, std::nullopt, nullptr));
}

// Adds a position shown as `text` with `letter` that opens a submenu beside it, and gives the
// submenu, empty, to be filled.
Menu& Menu::add_submenu(std::string text, std::optional<char32_t> letter) {
    auto made = std::make_shared<Menu>();

    made->bar_ = bar_;

    (void)add_above_strip(std::make_shared<Item>(nullptr, std::move(text), letter, made));

    return *made;
}

// Adds a line between the positions above and below.
void Menu::add_separator() { (void)add_above_strip(std::make_shared<Separator>()); }

// Puts the buttons of `actions` at the foot of the menu, in a strip of their own under a line, each
// its action's icon alone (the strip there was goes; none for no actions). ↓ from the last position
// goes into the strip and ↑ out of it; the positions added later stand above it.
void Menu::set_strip(std::vector<std::shared_ptr<Action>> actions) {
    if (strip_ != nullptr) {
        const std::shared_ptr<Node> gone = children().remove(*strip_);

        strip_ = nullptr;
    }

    for (const std::shared_ptr<Action>& one : actions)
        if (one == nullptr) throw std::invalid_argument{"tal::Menu::strip: no action"};

    if (!actions.empty()) strip_ = &children().add<Strip>(std::move(actions));
}

// Adds `one` at the end, but above the strip, and gives it.
Node& Menu::add_above_strip(std::shared_ptr<Node> one) {
    if (strip_ == nullptr) return children().add(std::move(one));

    return children().insert(children().size() - 1, std::move(one));
}

// As wide as its widest row and as high as its rows: one for each position and line, two for the
// strip.
Size Menu::measure(Limits room) const {
    int wide = 0;
    int high = 0;

    for (Node& one : children()) {
        const Size wanted = one.measured(Limits{{0, 0}, room.most});

        wide = std::max(wide, wanted.wide);
        high += std::max(wanted.high, 1);
    }

    return Size{wide, high};
}

// The rows one under another, each across the whole inside, as high as it is; those below its end
// get no room.
void Menu::arrange(Area inside) {
    int y = inside.at.y;

    for (Node& one : children()) {
        const int high = std::max(one.measured(Limits{{0, 0}, inside.size}).high, 1);
        const bool room = y + high <= inside.at.y + inside.size.high;

        one.place(Area{{inside.at.x, y}, {inside.size.wide, room ? high : 0}});

        if (room) y += high;
    }
}

// The frame again in the look of the part "frame".
void Menu::outline(Canvas& box) const {
    if (style().border == Border::none) return;

    const std::string stem = "line." + std::string{lined(style().border)} + ".";
    const auto line = [this, &stem](std::string_view rest) { return glyph(stem + std::string{rest}); };
    const Look edge = look("frame");

    box.frame(Area{{0, 0}, box.size()}, Lines{line("upper.left"), line("upper.right"), line("lower.left"), line("lower.right"),
                                             line("across"), line("upright"), line("left.joint"), line("right.joint")},
              edge);
}

// Picks `one`: a submenu opens beside it; an action closes every open menu of the bar first and
// then runs, so that a window it opens stands over the screen, not under a menu.
void Menu::pick(Item& one) {
    if (one.below != nullptr) {
        if (bar_ != nullptr) bar_->open_submenu(*one.below, one);

        return;
    }

    run_action(one.action);
}

// Runs `one` once every open menu of the bar is closed, so that a window it opens stands over the
// screen, not under a menu.
void Menu::run_action(const std::shared_ptr<Action>& one) {
    const std::shared_ptr<Action> held = one;

    if (bar_ != nullptr) bar_->close();

    held->run();
}

// Gives the focus to the enabled row `by` (1 or -1) away from the one `from` stands in (a position,
// or the strip, which counts as one row below the positions), round the ends, or with `ends` to the
// last position (1) or the first (-1).
void Menu::step_focus(Node& from, int by, bool ends) {
    std::vector<Node*> rows;

    for (Node& one : children())
        if (auto* item = dynamic_cast<Item*>(&one); item != nullptr && item->focusable()) rows.push_back(item);

    const std::size_t items = rows.size();

    if (strip_ != nullptr && strip_->reachable()) rows.push_back(strip_);

    if (rows.empty()) return;

    const std::size_t many = rows.size();
    const auto focus_on = [](Node* one) {
        if (auto* strip = dynamic_cast<Strip*>(one)) strip->focus_entering();
        else one->focus();
    };

    if (ends) {
        if (items > 0) rows[by > 0 ? items - 1 : 0]->focus();

        return;
    }

    Node* here = from.parent() == strip_ && strip_ != nullptr ? static_cast<Node*>(strip_) : &from;
    const auto found = std::find(rows.begin(), rows.end(), here);
    const std::size_t at = found == rows.end() ? 0 : static_cast<std::size_t>(found - rows.begin());

    focus_on(rows[by > 0 ? (at + 1) % many : (at + many - 1) % many]);
}

// The border of the menu's frame, which its separators take up. (Here, not in `Separator`: MSVC
// does not let a nested class reach what the menu inherits as protected through a pointer to it,
// as the standard does.)
Border Menu::bordered() const { return style().border; }

// The look of the menu's frame, for the same reason here.
Look Menu::framed() const { return look("frame"); }

// The look of the lines between groups of positions, its part "line", for the same reason here.
Look Menu::ruled() const { return look("line"); }

// The title of a menu in the bar, in the class "menubar": the text between two spaces, its letter
// in the look of the part "key". While its menu is open it is lit with the state `focus`, though
// the focus is in the menu. A press opens its menu.
class MenuBar::Title : public Node {
public:
    Title(std::string text, std::optional<char32_t> letter);

    // Lights the title, or puts it out.
    void light(bool on) { set_state(State::focus, on); }

    std::string said;
    std::optional<char32_t> marked;
    std::shared_ptr<Menu> menu;

protected:
    [[nodiscard]] Size measure(Limits room) const override;

    void paint(Canvas& onto) const override;

private:
    Hooks hooks_;
};

// The window an open menu stands in: modal, in the class "popup" too, which the sheet leaves
// without a frame but with the shadow. A press of the mouse outside the menu comes to it, as to a
// curtain, and goes to the bar; the side arrows the menu leaves step the bar or, in a submenu, the
// left one closes it. Closed, it tells the bar and is gone, since only its layers held it, and its
// menu leaves it then.
class MenuBar::Drop : public Window {
public:
    explicit Drop(MenuBar& owner);

    MenuBar& bar;

private:
    Hooks heard_;
};

// A title shown as `text` with `letter`.
MenuBar::Title::Title(std::string text, std::optional<char32_t> letter) : said(std::move(text)), marked(letter) {
    set_classes({"menubar"});

    hooks_.add(otherwise<MouseEvent>([this](MouseEvent& what) {
        if (what.press != Press::down || what.button != MouseButton::left) return;

        auto* bar = dynamic_cast<MenuBar*>(parent());

        if (bar == nullptr) return;

        const std::vector<Title*> all = bar->titles();
        const auto at = std::find(all.begin(), all.end(), this);

        what.take();
        bar->open(static_cast<std::size_t>(at - all.begin()));
    }));
}

// The text between two spaces.
Size MenuBar::Title::measure(Limits room) const {
    (void)room;

    return Size{text::width(said, rendering()) + 2, 1};
}

// The text one column in, its letter in the look of the part "key"; the first title of a folded bar
// shows the bar's folded text instead.
void MenuBar::Title::paint(Canvas& onto) const {
    const auto* bar = dynamic_cast<const MenuBar*>(parent());

    if (bar != nullptr && bar->folding() && bar->titles().front() == this) {
        (void)onto.put({1, 0}, *bar->folded, look());

        return;
    }

    (void)spelled(onto, {1, 0}, said, marked, look(), look("key"), rendering());
}

// A drop for `owner`'s menus.
MenuBar::Drop::Drop(MenuBar& owner) : Window({}, Modal::yes), bar(owner) {
    add_class("popup");

    heard_.add(on<Closed>([this](Closed&) { bar.remove_drop(*this); }));

    heard_.add(otherwise<MouseEvent>([this](MouseEvent& what) {
        if (&what.target() != this || what.press != Press::down) return;

        what.take();
        bar.take_outside_press(what.screen, *this);
    }));

    heard_.add(otherwise<KeyEvent>([this](KeyEvent& what) {
        const Code code = what.key.code();

        if (what.key.mods() != Mods{} || (code != Code::left && code != Code::right)) return;

        what.take();

        if (code == Code::left && bar.drops_.front().lock().get() != this) {
            close();

            return;
        }

        bar.open_neighbour(code == Code::right ? 1 : -1);
    }));
}

// An empty bar, in the class "menubar". The bar is only the ground under its titles and takes no
// hover, so the sheet's hover look stays on them.
MenuBar::MenuBar() {
    set_classes({"menubar"});
    set_hoverable(false);
}

// Closes the menus still open, so that none outlives the bar that runs them.
MenuBar::~MenuBar() { shut(0); }

// Adds a title shown as `text` with `letter` at the end, and gives its menu, empty, to be filled.
Menu& MenuBar::add(std::string text, std::optional<char32_t> letter) {
    Title& made = children().add<Title>(std::move(text), letter);

    made.menu = std::make_shared<Menu>();
    made.menu->bar_ = this;

    return *made.menu;
}

// Opens the menu `which` (counted from 0) under its title in the nearest layers above the bar,
// lights the title and closes any menu open before. A menu past the last throws std::out_of_range,
// a bar outside layers std::logic_error.
void MenuBar::open(std::size_t which) {
    const std::vector<Title*> all = titles();

    if (which >= all.size()) throw std::out_of_range{"tal::MenuBar::open: no such menu"};

    Layers* layers = layered(*this);

    if (layers == nullptr) throw std::logic_error{"tal::MenuBar::open: the bar is not in layers"};

    shut(0);

    Title& title = *all[which];
    const Area at = screened(title);
    auto drop = std::make_shared<Drop>(*this);

    (void)drop->children().add(title.menu);
    drop->set_anchor(layers->local(Spot{at.at.x, at.at.y + 1}));

    root_ = which;
    drops_.push_back(drop);

    for (Title* one : all) one->light(one == &title || (folding_ && one == all.front()));

    (void)layers->open(drop);
}

// Closes every open menu, the submenus first; the focus goes back where it was before.
void MenuBar::close() { shut(0); }

// Whether a menu of the bar is open.
bool MenuBar::opened() const {
    return std::any_of(drops_.begin(), drops_.end(), [](const std::weak_ptr<Drop>& held) { return !held.expired(); });
}

// A row of the titles as wide as they are.
Size MenuBar::measure(Limits room) const {
    int wide = 0;

    for (Node& one : children()) wide += one.measured(Limits{{0, 0}, room.most}).wide;

    return Size{wide, 1};
}

// The titles from the left, each as wide as it wants while there is room. When they do not all fit
// and the bar has a folded text (`folded`), the first title shows that text alone and the others
// take no room, every menu opening under it; the arrows still go from menu to menu.
void MenuBar::arrange(Area inside) {
    int x = inside.at.x;
    const int end = inside.at.x + inside.size.wide;
    int wanted = 0;

    for (Node& one : children()) wanted += one.measured(Limits{{0, 0}, inside.size}).wide;

    folding_ = !folded->empty() && wanted > inside.size.wide;

    if (folding_) {
        const int wide = std::min(text::width(*folded, rendering()) + 2, inside.size.wide);
        bool first = true;

        for (Node& one : children()) {
            one.place(Area{{x, inside.at.y}, {first ? wide : 0, first ? std::min(inside.size.high, 1) : 0}});
            first = false;
        }

        return;
    }

    for (Node& one : children()) {
        const int wide = std::min(one.measured(Limits{{0, 0}, inside.size}).wide, end - x);

        one.place(Area{{x, inside.at.y}, {wide, std::min(inside.size.high, 1)}});
        x += wide;
    }
}

// The titles of the bar, in order.
std::vector<MenuBar::Title*> MenuBar::titles() const {
    std::vector<Title*> made;

    for (Node& one : children())
        if (auto* title = dynamic_cast<Title*>(&one)) made.push_back(title);

    return made;
}

// Opens the submenu `one` beside the position `beside` of the menu open on top, in the same layers.
// A submenu picked while no menu of the bar is open (its menu put elsewhere by hand) opens nothing.
void MenuBar::open_submenu(Menu& one, const Node& beside) {
    const std::shared_ptr<Drop> top = drops_.empty() ? nullptr : drops_.back().lock();
    auto* layers = top != nullptr ? dynamic_cast<Layers*>(top->parent()) : nullptr;

    if (layers == nullptr) return;

    const Area box = screened(*beside.parent());
    auto drop = std::make_shared<Drop>(*this);

    (void)drop->children().add(one.shared_from_this());
    drop->set_anchor(layers->local(Spot{box.at.x + box.size.wide, screened(beside).at.y - 1}));

    drops_.push_back(drop);

    (void)layers->open(drop);
}

// Closes the open drops from the top down to the one at `from`; each, closed, takes itself off
// (`remove_drop`).
void MenuBar::shut(std::size_t from) {
    while (drops_.size() > from) {
        const std::shared_ptr<Drop> top = drops_.back().lock();

        if (top == nullptr) {
            drops_.pop_back();

            continue;
        }

        top->close();
    }
}

// The drop `one` has closed, always the one on top, since only it hears keys and the mouse: it
// leaves the stack, and when none is left the title goes out.
void MenuBar::remove_drop(Drop& one) {
    std::erase_if(drops_, [&one](const std::weak_ptr<Drop>& held) { return held.lock().get() == &one; });

    if (!drops_.empty()) return;

    for (Title* title : titles()) title->light(false);
}

// A press at `screen` outside the menu of the drop `one`: in a menu below it the submenus above
// that one close; on a title its menu opens, or on the open one's all close; anywhere else every
// menu closes.
void MenuBar::take_outside_press(Spot screen, Drop& one) {
    const auto mine = std::find_if(drops_.begin(), drops_.end(), [&one](const std::weak_ptr<Drop>& held) { return held.lock().get() == &one; });

    for (auto index = static_cast<std::size_t>(mine - drops_.begin()); index-- > 0;)
        if (const std::shared_ptr<Drop> drop = drops_[index].lock(); drop != nullptr && screened(*drop).contains(screen)) {
            shut(index + 1);

            return;
        }

    const std::vector<Title*> all = titles();

    for (std::size_t index = 0; index < all.size(); ++index) {
        if (!screened(*all[index]).contains(screen)) continue;

        if (index == root_) {
            shut(0);
        } else {
            open(index);
        }

        return;
    }

    shut(0);
}

// Opens the menu `by` (1 or -1) titles away from the open one, round the ends.
void MenuBar::open_neighbour(int by) {
    const std::size_t many = titles().size();

    if (many == 0) return;

    open(by > 0 ? (root_ + 1) % many : (root_ + many - 1) % many);
}

// A key of a key bar, in the class "keybar": a tag and the text of its action, enabled with it. A
// click runs the action without taking the focus, as the bar of Midnight Commander does.
class KeyBar::Item : public Node {
public:
    explicit Item(std::shared_ptr<Action> one);

protected:
    [[nodiscard]] Size measure(Limits room) const override;

    void paint(Canvas& onto) const override;

private:
    [[nodiscard]] std::optional<char32_t> letter() const;

    std::shared_ptr<Action> action_;
    Hooks hooks_;
};

// A key for `one`.
KeyBar::Item::Item(std::shared_ptr<Action> one) : action_(std::move(one)) {
    set_classes({"keybar"});
    enable(action_->enabled());

    hooks_.add(action_->on<Altered>([this](Altered& what) {
        enable(what.action.enabled());
        repaint();
    }));

    hooks_.add(otherwise<MouseEvent>([this](MouseEvent& what) {
        if (!clicking(what)) return;

        what.take();
        action_->run();
    }));
}

// The width the bar gives it, one row.
Size KeyBar::Item::measure(Limits room) const {
    (void)room;

    return Size{0, 1};
}

// The letter the tag would show: a letter key's, or without a shortcut the action's letter; none
// for an F key or another named key.
std::optional<char32_t> KeyBar::Item::letter() const {
    if (const std::optional<Key> key = action_->key()) {
        if (key->letter() == 0) return std::nullopt;

        return key->letter();
    }

    return action_->letter();
}

// The tag in the look of the part "tag" (the number of an F key, else the letter), then the text in
// the look of the part "text" to the end. A letter that the text holds replaces the tag with its
// mark in the look of the part "key", since the same thing twice in a few cells is noise. A
// disabled key shows all in its own look, without a mark. A text too long ends with the glyph
// `elide`.
void KeyBar::Item::paint(Canvas& onto) const {
    const int wide = onto.size().wide;
    const text::Rendering how = rendering();
    const std::string_view dots = glyph("elide");
    const std::optional<char32_t> mark = letter();
    std::string tag;

    if (const std::optional<Key> key = action_->key(); key && key->code() >= Code::f1 && key->code() <= Code::f15)
        tag = std::to_string(static_cast<int>(key->code()) - static_cast<int>(Code::f1) + 1);
    else if (mark)
        text::append_utf8(tag, *mark);

    const std::string whole = cut(action_->text(), wide, dots, how);
    const bool marked = mark && holding(whole, mark, how);

    if (marked) tag.clear();

    const Look plain = enabled() ? look("tag") : look();
    const Look named = enabled() ? look("text") : look();
    const int aside = std::min(text::width(tag, how), wide);
    const std::string shown = cut(action_->text(), wide - aside, dots, how);

    onto.fill(Area{{0, 0}, {wide, 1}}, named);

    if (aside > 0) {
        onto.fill(Area{{0, 0}, {aside, 1}}, plain);
        (void)onto.put({0, 0}, cut(tag, aside, {}, how), plain);
    }

    (void)spelled(onto, {aside, 0}, shown, marked && enabled() ? mark : std::nullopt, named, look("key"), how);
}

// An empty key bar, in the class "keybar".
KeyBar::KeyBar() { set_classes({"keybar"}); }

// Adds a key for `one` at the end.
void KeyBar::add(std::shared_ptr<Action> one) {
    if (one == nullptr) throw std::invalid_argument{"tal::KeyBar::add: no action"};

    (void)children().add<Item>(std::move(one));
}

// Takes every key away.
void KeyBar::clear() { children().clear(); }

// The least width it is given, one row, or no row while it has no keys.
Size KeyBar::measure(Limits room) const { return Size{room.least.wide, children().empty() ? 0 : 1}; }

// The keys share the row evenly; what the division leaves goes one column each to the keys on the
// left.
void KeyBar::arrange(Area inside) {
    const auto many = static_cast<int>(children().size());

    if (many == 0) return;

    const int each = inside.size.wide / many;
    int left = inside.size.wide % many;
    int x = inside.at.x;

    for (Node& one : children()) {
        const int wide = each + (left > 0 ? 1 : 0);

        one.place(Area{{x, inside.at.y}, {wide, std::min(inside.size.high, 1)}});
        x += wide;

        if (left > 0) --left;
    }
}

// The name of a page, in the class "tab": the text between two spaces, its letter in the look of
// the part "key", with the state `current` while its page is shown. A click shows its page; a click
// of the middle button asks to close it (`Closing`).
class Tabs::Name : public Node {
public:
    Name(std::string text, std::optional<char32_t> letter);

    // Marks the name as the shown page's, or not.
    void light(bool on) { set_state(State::current, on); }

    // Gives the name the text `text`.
    void retitle(std::string text) {
        said = std::move(text);
        relayout();
    }

    // The columns it wants: the text and a space on each side.
    [[nodiscard]] int wanted() const { return text::width(said, rendering()) + 2; }

    std::string said;
    std::optional<char32_t> marked;

protected:
    [[nodiscard]] Size measure(Limits room) const override;

    void paint(Canvas& onto) const override;

private:
    Hooks hooks_;
};

// A name shown as `text` with `letter`.
Tabs::Name::Name(std::string text, std::optional<char32_t> letter) : said(std::move(text)), marked(letter) {
    set_classes({"tab"});

    hooks_.add(otherwise<MouseEvent>([this](MouseEvent& what) {
        auto* tabs = dynamic_cast<Tabs*>(parent());
        const bool closing = what.press == Press::click && what.button == MouseButton::middle;

        if ((!clicking(what) && !closing) || tabs == nullptr) return;

        const auto at = std::find(tabs->names_.begin(), tabs->names_.end(), this);

        if (at == tabs->names_.end()) return;

        what.take();

        const auto which = static_cast<std::size_t>(at - tabs->names_.begin());

        if (!closing) {
            tabs->current = which;

            return;
        }

        Closing asked{which};

        tabs->tell(asked);

        if (!asked.taken() && which < tabs->pages_.size()) tabs->remove(which);
    }));
}

// The text between two spaces.
Size Tabs::Name::measure(Limits room) const {
    (void)room;

    return Size{wanted(), 1};
}

// The text one column in, its letter in the look of the part "key".
void Tabs::Name::paint(Canvas& onto) const { (void)spelled(onto, {1, 0}, said, marked, look(), look("key"), rendering()); }

// Pages without any, in the class "tabs". Ctrl+PgUp and Ctrl+PgDn show the page before and after,
// round the ends, and Alt with a name's letter its page; these are default actions, so a node on
// the page may take the key first. A click on an arrow of crowded names steps too. Unframed, the
// names stand in the middle of the first row over a line; `framed` with a border, they stand in
// the top edge of the border after `heading`, the pages right under the edge (without a border, in
// the first row, the pages under it, without a line). A middle click on a name tells `Closing`,
// and closes the page unless a hook takes it.
Tabs::Tabs() {
    set_classes({"tabs"});

    hooks_.add(on<Changed>([this](Changed& what) {
        if (what.of(current)) follow_switch();
    }));

    hooks_.add(on<Arranged>([this](Arranged&) {
        if (!moving_) return;

        moving_ = false;

        if (pages_.empty()) return;

        if (Node* first = tree::taking(*pages_[shown()])) first->focus();
    }));

    hooks_.add(otherwise<KeyEvent>([this](KeyEvent& what) {
        const Key key = what.key;
        const Mods mods = key.mods();

        if (mods == Mods{true, false, false} && (key.code() == Code::pageup || key.code() == Code::pagedown)) {
            what.take();
            turn(key.code() == Code::pagedown ? 1 : -1);

            return;
        }

        if (!mods.alt || mods.ctrl || key.letter() == 0) return;

        for (std::size_t at = 0; at < names_.size(); ++at)
            if (lettering::same(key.letter(), names_[at]->marked)) {
                what.take();
                current = at;

                return;
            }
    }));

    hooks_.add(otherwise<MouseEvent>([this](MouseEvent& what) {
        if (!clicking(what) || &what.target() != this) return;

        if (*framed) {
            const std::optional<std::pair<int, int>> ends = arrows();
            const int row = edged() ? 0 : boxed(style()).top;

            if (!ends || what.at.y != row || (what.at.x != ends->first && what.at.x != ends->second)) return;

            what.take();
            turn(what.at.x == ends->first ? -1 : 1);

            return;
        }

        const Sides in = boxed(style());
        const int wide = area().size.wide - in.left - in.right;
        const int x = what.at.x - in.left;

        if (what.at.y != in.top || !crowded(wide) || (x != 0 && x != wide - 1)) return;

        what.take();
        turn(x == 0 ? -1 : 1);
    }));
}

// Adds a page with the name `title` and `letter` at the end, and gives it, empty, to be filled.
Column& Tabs::add(std::string title, std::optional<char32_t> letter) { return insert(pages_.size(), std::move(title), letter); }

// Puts a page with the name `title` and `letter` before the page `at` (at the end for the count of
// pages), and gives it, empty, to be filled. The page shown stays shown. A place past the end
// throws std::out_of_range.
Column& Tabs::insert(std::size_t at, std::string title, std::optional<char32_t> letter) {
    if (at > pages_.size()) throw std::out_of_range{"tal::Tabs::insert: the place lies past the pages"};

    const bool after = !pages_.empty() && at <= shown();
    Name& name = children().add<Name>(std::move(title), letter);
    Column& page = children().add<Column>();

    names_.insert(names_.begin() + static_cast<std::ptrdiff_t>(at), &name);
    pages_.insert(pages_.begin() + static_cast<std::ptrdiff_t>(at), &page);

    if (after) {
        current = shown() + 1;
    } else {
        show_current();
    }

    return page;
}

// Takes away the page `which` with its name. The page shown stays shown; when it is the one taken
// away, the next one is shown (the one before, for the last). A page that does not stand throws
// std::out_of_range.
void Tabs::remove(std::size_t which) {
    if (which >= pages_.size()) throw std::out_of_range{"tal::Tabs::remove: no such page"};

    const std::size_t was = shown();
    Name* name = names_[which];
    Column* page = pages_[which];
    const Document* in = document();
    const Node* focus = in != nullptr ? in->focused() : nullptr;
    const bool held = focus != nullptr && tree::under(*page, *focus);

    names_.erase(names_.begin() + static_cast<std::ptrdiff_t>(which));
    pages_.erase(pages_.begin() + static_cast<std::ptrdiff_t>(which));

    const std::shared_ptr<Node> gone = children().remove(*page);

    (void)children().remove(*name);

    const std::size_t now = pages_.empty() ? 0 : which < was ? was - 1 : std::min(was, pages_.size() - 1);

    if (*current != now) {
        current = now;
    } else {
        follow_switch();
    }

    if (held && !pages_.empty()) moving_ = true;

    relayout();
}

// Moves the page `from` with its name so that it stands at `to` among the pages. The page shown
// stays shown. A page or a place that does not stand throws std::out_of_range.
void Tabs::move(std::size_t from, std::size_t to) {
    if (from >= pages_.size() || to >= pages_.size()) throw std::out_of_range{"tal::Tabs::move: no such page"};

    if (from == to) return;

    Column* const shown_page = pages_[shown()];
    Name* const name = names_[from];
    Column* const page = pages_[from];

    names_.erase(names_.begin() + static_cast<std::ptrdiff_t>(from));
    pages_.erase(pages_.begin() + static_cast<std::ptrdiff_t>(from));
    names_.insert(names_.begin() + static_cast<std::ptrdiff_t>(to), name);
    pages_.insert(pages_.begin() + static_cast<std::ptrdiff_t>(to), page);

    const auto now = static_cast<std::size_t>(std::find(pages_.begin(), pages_.end(), shown_page) - pages_.begin());

    if (*current != now) {
        current = now;
    } else {
        show_current();
    }

    relayout();
}

// Gives the page `which` the name `said`. A page that does not stand throws std::out_of_range.
void Tabs::set_title(std::size_t which, std::string said) {
    if (which >= pages_.size()) throw std::out_of_range{"tal::Tabs::title: no such page"};

    names_[which]->retitle(std::move(said));
    relayout();
}

// The name of the page `which`. A page that does not stand throws std::out_of_range.
const std::string& Tabs::title(std::size_t which) const {
    if (which >= pages_.size()) throw std::out_of_range{"tal::Tabs::title: no such page"};

    return names_[which]->said;
}

// The page whose name stands at `screen`, a spot of the screen; none where no name shows.
std::optional<std::size_t> Tabs::named_at(Spot screen) const {
    for (std::size_t at = 0; at < names_.size(); ++at) {
        const std::optional<Spot> here = names_[at]->local(screen);

        if (here && here->x >= 0 && here->y >= 0 && here->x < names_[at]->area().size.wide && here->y < names_[at]->area().size.high) return at;
    }

    return std::nullopt;
}

// The page `which`. A page that does not stand throws std::out_of_range.
Column& Tabs::page(std::size_t which) const {
    if (which >= pages_.size()) throw std::out_of_range{"tal::Tabs::page: no such page"};

    return *pages_[which];
}

// The row of names, the line under them, and the largest page, so that the size stays when the
// page changes. Framed with a border, the names lie in the edge, which the box already counts.
Size Tabs::measure(Limits room) const {
    const bool edge = edged();
    const int above = edge ? 0 : *framed ? 1 : 2;
    const int names = lead() + named();
    Size most{0, 0};
    const Limits inner{{0, 0}, {room.most.wide, std::max(room.most.high - above, 0)}};

    for (Column* one : pages_) {
        const Size wants = one->measured(inner);

        most = Size{std::max(most.wide, wants.wide), std::max(most.high, wants.high)};
    }

    return Size{std::max(names, most.wide), most.high + above};
}

// The names in the middle of the first row (crowded, only the shown one, between the arrows), the
// shown page under the line; framed, the names one after another from the start after `heading`,
// a cell of the edge between them. The other names and pages stand without room, so that they
// take neither the focus nor the mouse.
void Tabs::arrange(Area inside) {
    const std::size_t at = shown();
    const bool edge = edged();
    const bool frame = *framed;
    const int start = edge ? 1 : inside.at.x;
    const int wide = edge ? area().size.wide - 2 : inside.size.wide;
    const int row = edge ? 0 : inside.at.y;
    const int room = wide - lead();
    const bool crowd = crowded(room);
    const Area none{inside.at, {0, 0}};
    const int total = named();
    int x = frame ? start + lead() : inside.at.x + (wide - total) / 2;

    for (std::size_t index = 0; index < names_.size(); ++index) {
        Name& name = *names_[index];

        if (!crowd) {
            name.place(Area{{x, row}, {name.wanted(), 1}});
            x += name.wanted() + (frame ? 1 : 0);
        } else if (index == at) {
            const int fits = std::min(name.wanted(), std::max(room - 2, 0));
            const int from = frame ? start + lead() + 1 : inside.at.x + (wide - fits) / 2;

            name.place(Area{{from, row}, {fits, 1}});
        } else {
            name.place(none);
        }
    }

    const int below = edge ? 0 : frame ? 1 : 2;
    const Area page{{inside.at.x, inside.at.y + below}, {inside.size.wide, std::max(inside.size.high - below, 0)}};

    for (std::size_t index = 0; index < pages_.size(); ++index) pages_[index]->place(index == at ? page : Area{page.at, {0, 0}});
}

// Unframed, the thin line under the names, thick under the shown one, and the arrows `tab.left`
// and `tab.right` at the ends of crowded names. Framed without a border, `heading` in the part
// "heading" at the start of the first row, and the arrows; with one, these go in the edge
// (`outline`).
void Tabs::paint(Canvas& onto) const {
    const int wide = onto.size().wide;
    const Look plain = look();

    if (*framed) {
        if (edged()) return;

        const Sides in = boxed(style());

        if (!heading->empty()) (void)onto.put({0, 0}, *heading, look("heading"));

        if (const std::optional<std::pair<int, int>> ends = arrows()) {
            (void)onto.put({ends->first - in.left, 0}, glyph("tab.left"), plain);
            (void)onto.put({ends->second - in.left, 0}, glyph("tab.right"), plain);
        }

        return;
    }

    if (onto.size().high >= 2) {
        const std::string_view thin = glyph("line.thin.across");
        const std::string_view thick = glyph("line.thick.across");

        for (int x = 0; x < wide; ++x) (void)onto.put({x, 1}, thin, plain);

        if (!names_.empty()) {
            const Area name = names_[shown()]->area();
            const int from = name.at.x - boxed(style()).left;

            for (int x = std::max(from, 0); x < std::min(from + name.size.wide, wide); ++x) (void)onto.put({x, 1}, thick, plain);
        }
    }

    if (!crowded(wide) || wide < 2) return;

    (void)onto.put({0, 0}, glyph("tab.left"), plain);
    (void)onto.put({wide - 1, 0}, glyph("tab.right"), plain);
}

// Framed with a border, `heading` in the part "heading" in the top edge after the corner, and the
// arrows of crowded names.
void Tabs::outline(Canvas& box) const {
    if (!edged()) return;

    if (!heading->empty()) (void)box.put({1, 0}, *heading, look("heading"));

    if (const std::optional<std::pair<int, int>> ends = arrows()) {
        (void)box.put({ends->first, 0}, glyph("tab.left"), look());
        (void)box.put({ends->second, 0}, glyph("tab.right"), look());
    }
}

// Framed, the columns of the arrows at the ends of the room for crowded names, counted from the
// corner of the tabs: the first column after `heading` and the last before the edge's corner (or
// the border, without an edge). None while the names fit, or the room is less than two columns.
std::optional<std::pair<int, int>> Tabs::arrows() const {
    const Sides in = boxed(style());
    const bool edge = edged();
    const int start = (edge ? 1 : in.left) + lead();
    const int room = (edge ? area().size.wide - 2 : area().size.wide - in.left - in.right) - lead();

    if (!crowded(room) || room < 2) return std::nullopt;

    return std::pair{start, start + room - 1};
}

// The page shown: `current`, or the last one when it lies past it.
std::size_t Tabs::shown() const { return pages_.empty() ? 0 : std::min(*current, pages_.size() - 1); }

// Whether the names do not fit in `wide` columns side by side (`named`).
bool Tabs::crowded(int wide) const { return named() > wide; }

// The columns the names take side by side: each its text and a space on either side, and framed, a
// cell of the edge between two of them.
int Tabs::named() const {
    int total = 0;

    for (const Name* one : names_) total += one->wanted();

    return total + (*framed && !names_.empty() ? static_cast<int>(names_.size()) - 1 : 0);
}

// Whether the names stand in the top edge of a border: framed, with a border.
bool Tabs::edged() const { return *framed && style().border != Border::none; }

// The columns before the first name: `heading` and a cell after it, framed with a heading; none
// otherwise.
int Tabs::lead() const { return *framed && !heading->empty() ? text::width(*heading, rendering()) + 1 : 0; }

// The names show which page is current.
void Tabs::show_current() {
    for (std::size_t at = 0; at < names_.size(); ++at) names_[at]->light(at == shown());
}

// The page changed: the names show which one is current, and a focus on a page now hidden moves to
// the first node of the shown page that takes it, once it is laid out. A shown page with nothing to
// take the focus leaves it where it was.
void Tabs::follow_switch() {
    show_current();

    const Document* in = document();
    const Node* focus = in != nullptr ? in->focused() : nullptr;

    if (focus == nullptr) return;

    for (std::size_t at = 0; at < pages_.size(); ++at)
        if (at != shown() && tree::under(*pages_[at], *focus)) moving_ = true;
}

// Shows the page `by` (1 or -1) away from the shown one, round the ends.
void Tabs::turn(int by) {
    const std::size_t many = pages_.size();

    if (many == 0) return;

    current = by > 0 ? (shown() + 1) % many : (shown() + many - 1) % many;
}

// Tells `one` as the tabs do, for a name of theirs (a nested class, which MSVC does not let reach
// what the tabs inherit as protected).
void Tabs::tell(Event& one) { notify(one); }

}
