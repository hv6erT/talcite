#include <algorithm>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tal/controls.hpp"
#include "tal/document.hpp"
#include "tal/event.hpp"
#include "tal/geometry.hpp"
#include "tal/json.hpp"
#include "tal/key.hpp"
#include "tal/layout.hpp"
#include "tal/layouts.hpp"
#include "tal/model.hpp"
#include "tal/scene.hpp"
#include "tal/style.hpp"
#include "tal/trouble.hpp"
#include "tal/views.hpp"
#include "tal/workspace.hpp"

#include "tal/testing.hpp"

// tal-workspace as a program uses it that has nothing to do with files: cards of notes in panes,
// their strips, the cards carried between panes, the layouts and their gallery, a load and an event
// of the program's own that the module does not know, a pane chosen, the bin, the layout saved and
// read back.

namespace {

using namespace std::chrono_literals;
using tal::Code;
using tal::Document;
using tal::Key;
using tal::MouseButton;
using tal::Press;
using tal::Spot;
using tal::testing::Scene;
using tal::workspace::Aiming;
using tal::workspace::Card;
using tal::workspace::Deck;
using tal::workspace::Pane;
using tal::workspace::View;
using tal::workspace::Welcome;
using tal::workspace::Workspace;

// What the panes say, in words of one kind.
class Plain : public tal::workspace::Words {
public:
    [[nodiscard]] std::string open_card() const override { return "Open"; }

    [[nodiscard]] std::string move_here() const override { return "Move here"; }

    [[nodiscard]] std::string already_here() const override { return "Here already"; }

    [[nodiscard]] std::string to_pane(std::size_t number) const override { return "pane " + std::to_string(number); }

    [[nodiscard]] std::string make_pane() const override { return "New pane"; }

    [[nodiscard]] std::string to_new_pane(tal::workspace::Side side) const override {
        switch (side) {
            case tal::workspace::Side::left: return "a new pane, left";
            case tal::workspace::Side::right: return "a new pane, right";
            case tal::workspace::Side::up: return "a new pane, up";
            case tal::workspace::Side::down: return "a new pane, down";
        }

        return {};
    }

    [[nodiscard]] std::string to_layouts() const override { return "layouts"; }

    [[nodiscard]] std::string to_cell(std::size_t layout, std::size_t cell) const override { return "layout " + std::to_string(layout) + ", cell " + std::to_string(cell); }

    [[nodiscard]] std::string closing() const override { return "closing"; }

    [[nodiscard]] std::string close_card() const override { return "Close"; }

    [[nodiscard]] std::string layout() const override { return "Layout"; }

    [[nodiscard]] std::string layouts() const override { return "Layouts"; }

    [[nodiscard]] std::string new_pane() const override { return "+ empty"; }

    [[nodiscard]] std::string placing(const std::string& card) const override { return "Where to put " + card + "?"; }

    [[nodiscard]] std::string placing_hint() const override { return "Point at a cell"; }
};

// The words, one for all.
std::shared_ptr<const tal::workspace::Words> words() { return std::make_shared<Plain>(); }

// An event of the program's own that a card tells.
struct Rung : tal::Event {
    explicit Rung(int given) : times(given) {}

    int times;
};

// Something of the program's own carried with the mouse.
struct Apples : tal::workspace::Carriage {
    explicit Apples(int given) : many(given) {}

    [[nodiscard]] std::string what() const override { return std::to_string(many) + " apples"; }

    int many;
};

// The lines of a card.
class Lines : public tal::Model {
public:
    Lines(const std::string& named, int many) {
        for (int one = 0; one < many; ++one) rows_.push_back(tal::Entry{named + std::to_string(one)});
    }

    [[nodiscard]] std::size_t rows() const override { return rows_.size(); }

    [[nodiscard]] tal::Entry entry(std::size_t row, std::size_t) const override { return rows_.at(row); }

private:
    std::vector<tal::Entry> rows_;
};

// A card of a few lines, whose rows and whole view take apples.
class Notes : public Card {
public:
    explicit Notes(std::string named, int lines = 3) : lines_(std::make_shared<Lines>(named, lines)), named_(std::move(named)) {}

    [[nodiscard]] std::string kind() const override { return "notes"; }

    [[nodiscard]] std::string title() const override { return named_; }

    [[nodiscard]] bool programmed() const override { return special; }

    [[nodiscard]] bool busy() const override { return held; }

    [[nodiscard]] bool lasting() const override { return !passing; }

    [[nodiscard]] tal::json::Value saved() const override {
        tal::json::Value made = recorded();

        made.put("named", named_);

        return made;
    }

    [[nodiscard]] std::shared_ptr<View> viewed() override;

    [[nodiscard]] Welcome welcome(const tal::Carried& load) const override { return dynamic_cast<const Apples*>(&load) != nullptr && hungry ? Welcome{named_, Aiming::target} : Welcome{}; }

    void receive(const tal::Carried& load, Spot, tal::Mods) override { got.push_back(-dynamic_cast<const Apples&>(load).many); }

    void rename(std::string given) {
        named_ = std::move(given);
        tell_retitled();
    }

    void ring(int times) const {
        Rung told{times};

        tell(told);
    }

    void ask_closing() {
        tal::workspace::CloseAsked asked{*this};

        tell(asked);
    }

    // The card out of its record.
    [[nodiscard]] static std::shared_ptr<Card> restored(const tal::json::Value& record) {
        const tal::json::Value* found = record.kind() == tal::json::Kind::object ? record.find("named") : nullptr;

        if (found == nullptr) throw tal::Trouble{tal::Kind::malformed, "No notes."};

        auto made = std::make_shared<Notes>(found->string());

        made->take_id(record);

        return made;
    }

    bool special = false;
    bool held = false;
    bool passing = false;
    bool hungry = true;
    std::vector<int> got;
    std::vector<std::size_t> opened;

    [[nodiscard]] const std::shared_ptr<Lines>& lines() const { return lines_; }

private:
    std::shared_ptr<Lines> lines_;
    std::string named_;
};

// The view of the notes: a list, whose first row alone takes apples and opens after a wait.
class NotesView : public View {
public:
    explicit NotesView(std::shared_ptr<Notes> card) : View(card), list_(&children().add<tal::List>(card->lines())) {}

    [[nodiscard]] Notes& notes() const { return static_cast<Notes&>(card()); }

    void focus_in() override { list_->focus(); }

    [[nodiscard]] tal::List* scroller() const override { return list_; }

    [[nodiscard]] std::optional<tal::Area> scrolled_rows() const override {
        const std::optional<Spot> origin = list_->local(Spot{0, 0});

        return origin ? std::optional<tal::Area>{tal::Area{{-origin->x, -origin->y}, list_->area().size}} : std::nullopt;
    }

    [[nodiscard]] Welcome welcome(const tal::Carried& load, Spot screen) const override {
        if (dynamic_cast<const Apples*>(&load) == nullptr) return Welcome{};

        const std::optional<std::size_t> row = list_->row_at(screen);

        if (row == std::size_t{0}) return Welcome{"the first", Aiming::remove, row, true};

        return row ? Welcome{} : Welcome{"all", Aiming::target};
    }

    void receive(const tal::Carried& load, Spot screen, tal::Mods mods) override {
        notes().got.push_back(dynamic_cast<const Apples&>(load).many * (list_->row_at(screen) ? 100 : 1) + (mods.alt ? 1000 : 0));
    }

    void aim(std::optional<std::size_t> row) override { aimed_ = row; }

    [[nodiscard]] std::optional<std::size_t> aimed() const override { return aimed_; }

    void set_spring(double done) override { filled = done; }

    void open(std::size_t row) override { notes().opened.push_back(row); }

    double filled = 0;

private:
    tal::List* list_;
    std::optional<std::size_t> aimed_;
};

// The view.
std::shared_ptr<View> Notes::viewed() { return std::make_shared<NotesView>(std::static_pointer_cast<Notes>(shared_from_this())); }

// A node that carries what it is given at once.
class Lifter : public tal::Node {
public:
    void lift(std::shared_ptr<tal::Carried> one) { start_carrying(std::move(one)); }
};

// The titles of the cards of `pane`, in order.
std::vector<std::string> titles(const Pane& pane) {
    std::vector<std::string> made;

    for (const std::shared_ptr<Card>& one : pane.cards()) made.push_back(one->title());

    return made;
}

// Two panes side by side over `screen`, each 42 wide and 12 high unless it says otherwise: a, b and
// c on the left, d on the right; and a node of no width that lifts.
struct Shown {
    explicit Shown(tal::Size screen = {84, 12}) : scene{{.screen = screen}}, document(scene.time()) {
        tal::Row& row = document.children().add<tal::Row>();

        lifter = &row.children().add<Lifter>();
        space = &row.children().add<Workspace>(words());
        space->hold({Deck{{a, b, c}, 0}, Deck{{d}, 0}}, tal::workspace::layout_of("cols2")->shape);
        document.set_sheet(tal::StyleSheet::parsed(R"({"rules": [{"select": "pane", "style": {"border": "thin"}}], "glyphs": {"pane.thumb": "#", "pane.up": "^", "pane.down": "v", "bin.sign": "x"}})"));
        scene.show(document);
        scene.wait(0ms);
    }

    [[nodiscard]] Pane& left() const { return *space->panes()[0]; }

    [[nodiscard]] Pane& right() const { return *space->panes().back(); }

    // A spot on the card `which` of the strip of `pane`.
    [[nodiscard]] static Spot tab(const Pane& pane, std::size_t which) {
        for (int x = 0; x < 200; ++x)
            if (pane.card_at(Spot{x, 0}) == std::optional<std::size_t>{which}) return Spot{x + 1, 0};

        return Spot{-1, -1};
    }

    // Presses at `from` and carries what it lifts to `to`; what the words by the pointer say there.
    std::string carry(Spot from, Spot to) {
        document.mouse(Press::down, MouseButton::left, from);
        document.mouse(Press::move, MouseButton::left, Spot{from.x, 5});

        return over(to);
    }

    // Moves what is carried to `to`; what the words by the pointer say there.
    std::string over(Spot to) {
        document.mouse(Press::move, MouseButton::left, to);
        scene.wait(0ms);

        return document.carried() != nullptr ? document.carried()->said() : std::string{};
    }

    // Carries with the mouse from `from` to `to`, letting go there.
    void drag(Spot from, Spot to) {
        document.mouse(Press::down, MouseButton::left, from);
        document.mouse(Press::move, MouseButton::left, Spot{from.x, 5});
        document.mouse(Press::move, MouseButton::left, to);
        document.mouse(Press::up, MouseButton::left, to);
        scene.wait(0ms);
    }

    Scene scene;
    Document document;
    std::shared_ptr<Notes> a = std::make_shared<Notes>("a");
    std::shared_ptr<Notes> b = std::make_shared<Notes>("b");
    std::shared_ptr<Notes> c = std::make_shared<Notes>("c");
    std::shared_ptr<Notes> d = std::make_shared<Notes>("d");
    Lifter* lifter = nullptr;
    Workspace* space = nullptr;
};

}

// The strip: the number, the cards, ◆ before one of the program's, "+", a note at its end; a click
// shows a card and makes its pane active, the middle button closes one, "+" asks for a new one; a
// card renamed is written anew.
TRIAL("Workspace: the strip of a pane") {
    Shown here;
    std::vector<std::size_t> asked;
    const tal::Hook asking = here.space->on<tal::workspace::CardAsked>([&asked](tal::workspace::CardAsked& what) { asked.push_back(what.pane.number()); });

    OUGHT(here.scene.row(0).find("┌1─ a │ b │ c │ + ─") != std::string::npos);

    here.b->special = true;
    here.b->rename("beta");
    here.left().set_note("aimed");
    here.scene.wait(0ms);
    OUGHT(here.scene.row(0).find("┌1─ a │ ◆ beta │ c │ + ─") != std::string::npos);
    OUGHT(here.scene.row(0).find(" aimed ┐") != std::string::npos);

    here.scene.click(Shown::tab(here.right(), 0));
    SAME(here.space->active(), &here.right());
    here.scene.click(Shown::tab(here.left(), 1));
    SAME(here.left().card(), static_cast<Card*>(here.b.get()));
    SAME(here.space->active(), &here.left());

    here.scene.click(Shown::tab(here.left(), 2), MouseButton::middle);
    SAME(titles(here.left()), (std::vector<std::string>{"a", "beta"}));

    for (int x = 0; x < 84; ++x)
        if (here.right().adding_at(Spot{x, 0})) {
            here.scene.click(Spot{x, 0});

            break;
        }

    SAME(asked, std::vector<std::size_t>{2});
}

// A busy card stays when it is asked to close, and says so; closed anyway, or closing by its own
// word, it goes; its pane is told empty with the last of its cards, and goes; the only pane stays.
TRIAL("Workspace: cards close") {
    Shown here;
    int held = 0;
    std::vector<std::string> last;
    const tal::Hook holding = here.space->on<tal::workspace::CloseHeld>([&held](tal::workspace::CloseHeld&) { ++held; });
    const tal::Hook emptied = here.space->on<tal::workspace::Emptied>([&last](tal::workspace::Emptied& what) { last.push_back(what.last.title()); });

    here.d->held = true;
    OUGHT(!here.space->close(*here.d));
    SAME(held, 1);
    OUGHT(here.space->close(*here.d, true));
    SAME(last, std::vector<std::string>{"d"});
    SAME(here.space->panes().size(), std::size_t{1});
    here.scene.wait(0ms);
    SAME(here.left().area().size.wide, 84);

    const std::weak_ptr<Card> gone = here.c;

    std::exchange(here.c, nullptr)->ask_closing();
    here.scene.wait(0ms);
    SAME(titles(here.left()), (std::vector<std::string>{"a", "b"}));
    OUGHT(gone.expired());

    (void)here.space->close(*here.a);
    (void)here.space->close(*here.b);
    here.scene.wait(0ms);
    SAME(here.space->panes().size(), std::size_t{1});
    OUGHT(here.left().cards().empty() && here.scene.where("Open").has_value());
    SAME(last, (std::vector<std::string>{"d", "b"}));
}

namespace {

// The splits and the widths of the panes of `space`, in order, as text: "[30 [15 15]]" a split
// across of a pane 30 wide and a split across of two, "(…)" a split down.
std::string divided(const Workspace& space) {
    std::vector<Pane*> panes = space.panes();
    std::size_t next = 0;

    const std::function<std::string(const tal::workspace::Shape&)> said = [&](const tal::workspace::Shape& shape) {
        if (!shape.axis) return std::to_string(panes.at(next++)->area().size.wide);

        const bool across = shape.axis == tal::Axis::horizontal;
        std::string made = across ? "[" : "(";

        for (const tal::workspace::Shape& kid : shape.kids) made += (made.size() > 1 ? " " : "") + said(kid);

        return made + (across ? "]" : ")");
    };

    return said(space.shape());
}

}

// A card carried near an edge of a pane gets a pane of its own there: within a quarter of the way
// from the edge, under the strip, the nearest edge; the half it would get says so. Elsewhere it
// goes to the pane as ever, and Esc changes nothing.
TRIAL("Workspace: a new pane at an edge") {
    Shown here{{120, 24}};

    SAME(here.carry(Shown::tab(here.left(), 0), Spot{118, 8}), std::string{"a → a new pane, right"});
    SAME(here.document.carried()->tone(), std::string{"target"});
    OUGHT(here.scene.where("New pane").has_value() && here.scene.where("New pane")->x > 90);
    OUGHT(!here.scene.where("Move here").has_value() && here.scene.where("Here already").has_value());

    SAME(here.over(Spot{105, 12}), std::string{"a → a new pane, right"});
    SAME(here.over(Spot{104, 12}), std::string{"a → pane 2"});
    OUGHT(!here.scene.where("New pane").has_value() && here.scene.where("Move here").has_value());
    SAME(here.over(Spot{75, 12}), std::string{"a → pane 2"});
    SAME(here.over(Spot{74, 12}), std::string{"a → a new pane, left"});
    SAME(here.over(Spot{90, 6}), std::string{"a → a new pane, up"});
    SAME(here.over(Spot{90, 7}), std::string{"a → pane 2"});
    SAME(here.over(Spot{90, 17}), std::string{"a → pane 2"});
    SAME(here.over(Spot{90, 18}), std::string{"a → a new pane, down"});
    SAME(here.over(Spot{118, 20}), std::string{"a → a new pane, right"});
    SAME(here.over(Spot{110, 0}), std::string{"a → pane 2"});

    here.scene.press(Key{Code::escape});
    here.scene.wait(0ms);
    SAME(divided(*here.space), std::string{"[60 60]"});
    OUGHT(!here.scene.where("New pane").has_value() && here.space->choosing() == nullptr);

    here.drag(Shown::tab(here.left(), 0), Spot{118, 12});
    here.scene.wait(0ms);
    SAME(divided(*here.space), std::string{"[60 [30 30]]"});
    SAME(titles(*here.space->panes()[1]), std::vector<std::string>{"d"});
    SAME(titles(here.right()), std::vector<std::string>{"a"});
    SAME(here.space->active(), &here.right());
    SAME(here.right().number(), std::size_t{3});
    SAME(here.space->layout(), std::string{"cols3"});
    OUGHT(here.document.focused() != nullptr);

    here.drag(Shown::tab(here.left(), 0), Spot{10, 2});
    here.scene.wait(0ms);
    SAME(divided(*here.space), std::string{"[(60 60) [30 30]]"});

    // On a narrower screen every pane keeps its place while there is room for all.
    here.scene.resize({78, 24});
    here.scene.wait(0ms);
    SAME(divided(*here.space), std::string{"[(30 30) [24 24]]"});
    here.scene.resize({120, 24});
    here.scene.wait(0ms);
    SAME(titles(here.left()), std::vector<std::string>{"b"});
    SAME(titles(*here.space->panes()[1]), std::vector<std::string>{"c"});
    SAME(here.space->layout(), std::string{});
}

// Where no edge gives a pane: in a pane too small for two along it, in one holding no card but the
// one carried, and in an empty one, which takes the card whole.
TRIAL("Workspace: edges that give no pane") {
    Shown here;

    SAME(here.carry(Shown::tab(here.left(), 0), Spot{83, 5}), std::string{"a → pane 2"});
    SAME(here.over(Spot{60, 11}), std::string{"a → a new pane, down"});
    here.scene.press(Key{Code::escape});

    SAME(here.carry(Shown::tab(here.right(), 0), Spot{60, 11}), std::string{"d"});
    here.scene.press(Key{Code::escape});
    OUGHT(!here.space->move_beside(*here.d, here.right(), tal::workspace::Side::down));
    OUGHT(!here.space->move_beside(*here.a, here.right(), tal::workspace::Side::left));

    Shown wide{{120, 24}};

    wide.space->lay("cols2", 1);
    wide.space->lay("one");
    wide.space->lay("cols2", 1);
    wide.scene.wait(0ms);
    OUGHT(wide.right().cards().empty());
    SAME(wide.carry(Shown::tab(wide.left(), 0), Spot{118, 12}), std::string{"a → pane 2"});
    wide.scene.press(Key{Code::escape});
    SAME(wide.space->panes().size(), std::size_t{2});
}

// The only card of a pane dropped elsewhere: the pane goes, and the carrying ends as any other
// does, told once.
TRIAL("Workspace: a pane its last card leaves goes") {
    Shown here{{120, 24}};
    int landed = 0;
    const tal::Hook hook = here.space->on<tal::workspace::CardLanded>([&landed](tal::workspace::CardLanded&) { ++landed; });

    here.drag(Shown::tab(here.right(), 0), Spot{30, 12});
    SAME(landed, 1);
    OUGHT(here.space->choosing() == nullptr);
    SAME(divided(*here.space), std::string{"120"});
    SAME(titles(here.left()), (std::vector<std::string>{"a", "b", "c", "d"}));
    OUGHT(!here.left().target() && here.left().holding() == nullptr);

    // Its room goes back to the pane it was divided from, and the split between them with it.
    OUGHT(here.space->move_beside(*here.d, here.left(), tal::workspace::Side::right));
    here.scene.wait(0ms);
    OUGHT(here.space->move_beside(*here.c, *here.space->panes()[0], tal::workspace::Side::down));
    here.scene.wait(0ms);
    SAME(divided(*here.space), std::string{"[(60 60) 60]"});

    // The pane a card leaves for a new one goes at the same time.
    OUGHT(here.space->move_beside(*here.c, here.right(), tal::workspace::Side::left));
    here.scene.wait(0ms);
    SAME(divided(*here.space), std::string{"[60 [30 30]]"});
    SAME(titles(*here.space->panes()[1]), std::vector<std::string>{"c"});

    // The pane active last before is active again.
    here.space->activate(here.left());
    here.space->activate(here.right());
    here.space->activate(*here.space->panes()[1]);
    OUGHT(here.space->close(*here.c));
    here.scene.wait(0ms);
    SAME(here.space->active(), &here.right());
    SAME(divided(*here.space), std::string{"[60 60]"});

    // A pane that is not active goes, and the active one stays so.
    OUGHT(here.space->move_beside(*here.b, here.left(), tal::workspace::Side::up));
    here.space->activate(here.right());
    OUGHT(here.space->close(*here.b));
    here.scene.wait(0ms);
    SAME(here.space->active(), &here.right());
    OUGHT(here.right().view() != nullptr && here.document.focused() != nullptr);

    // Of three beside each other, the others share the room as wide as they are.
    here.space->hold({Deck{{here.a}, 0}, Deck{{here.b}, 0}, Deck{{here.c}, 0}}, tal::workspace::Shape{tal::Axis::horizontal, {2, 1, 1}, {{}, {}, {}}});
    here.scene.wait(0ms);
    SAME(divided(*here.space), std::string{"[60 30 30]"});
    OUGHT(here.space->close(*here.c));
    here.scene.wait(0ms);
    SAME(divided(*here.space), std::string{"[80 40]"});
}

// A card carried: into a gap of another strip, and onto the view of another pane, after its cards;
// over its own view it goes nowhere. The words by the pointer name the pane.
TRIAL("Workspace: a card goes to another pane") {
    Shown here;

    here.drag(Shown::tab(here.left(), 0), Shown::tab(here.right(), 0));
    SAME(titles(here.right()), (std::vector<std::string>{"a", "d"}));
    SAME(here.space->active(), &here.right());

    here.drag(Shown::tab(here.left(), 0), Spot{70, 6});
    SAME(titles(here.right()), (std::vector<std::string>{"a", "d", "b"}));

    const Spot at = Shown::tab(here.left(), 0);

    here.document.mouse(Press::down, MouseButton::left, at);
    here.document.mouse(Press::move, MouseButton::left, Spot{at.x, 6});
    OUGHT(here.document.carried() != nullptr && here.document.carried()->said() == "c");
    here.document.mouse(Press::move, MouseButton::left, Spot{70, 6});
    OUGHT(here.document.carried() != nullptr && here.document.carried()->said() == "c → pane 2" && here.document.carried()->tone() == "target");
    OUGHT(dynamic_cast<const tal::workspace::CardChoice*>(here.space->choosing().get()) != nullptr);
    here.scene.press(Key{Code::escape});
    OUGHT(here.space->choosing() == nullptr);
    SAME(titles(here.left()), std::vector<std::string>{"c"});
}

// A load the module does not know: the view of a pane says of each spot whether it takes it, a row
// or the whole of it, and gets what is dropped there; a card not shown gets what is dropped on the
// strip. Held over a row or such a card, it opens.
TRIAL("Workspace: a load of the program's own") {
    Shown here;
    const auto view = [&here] { return dynamic_cast<NotesView*>(here.left().view()); };
    const auto carry = [&here](Spot to) {
        here.lifter->lift(std::make_shared<Apples>(5));
        here.document.mouse(Press::move, MouseButton::left, to);
    };
    const auto drop = [&here](Spot at, tal::Mods mods = {}) {
        here.document.mouse(Press::up, MouseButton::left, at, mods);
        here.scene.wait(0ms);
    };
    const Spot first{10, 1};
    const Spot second{10, 2};
    const Spot below{10, 8};

    carry(first);
    SAME(here.document.carried()->said(), std::string{"5 apples → the first"});
    SAME(here.document.carried()->tone(), std::string{"remove"});
    SAME(view()->aimed(), std::optional<std::size_t>{0});
    drop(first);
    here.space->clear_aims();
    OUGHT(!view()->aimed());

    carry(second);
    SAME(here.document.carried()->said(), std::string{"5 apples"});
    drop(second);

    carry(below);
    SAME(here.document.carried()->said(), std::string{"5 apples → all"});
    drop(below, tal::Mods{.alt = true});
    SAME(here.a->got, (std::vector<int>{500, 1005}));

    const Spot hidden = Shown::tab(here.left(), 1);

    carry(hidden);
    SAME(here.document.carried()->said(), std::string{"5 apples → b"});
    drop(hidden);
    SAME(here.b->got, std::vector<int>{-5});
    SAME(here.left().card(), static_cast<Card*>(here.a.get()));

    carry(first);

    for (int step = 0; step < 3; ++step) here.scene.wait(100ms);

    SAME(here.document.carried()->said(), std::string{"5 apples → the first ⧗"});
    OUGHT(view()->filled > 0);

    for (int step = 0; step < 6; ++step) here.scene.wait(100ms);

    SAME(here.a->opened, std::vector<std::size_t>{0});
    here.document.mouse(Press::move, MouseButton::left, hidden);

    for (int step = 0; step < 9; ++step) here.scene.wait(100ms);

    SAME(here.left().card(), static_cast<Card*>(here.b.get()));
    here.scene.press(Key{Code::escape});
}

// Whatever a card tells comes to the workspace as it is, once, however many cards its pane holds; a
// listener of the card itself that takes it keeps it.
TRIAL("Workspace: an event of the program's own") {
    Shown here;
    std::vector<int> heard;
    const tal::Hook hearing = here.space->on<Rung>([&heard](Rung& what) { heard.push_back(what.times); });

    here.c->ring(3);
    here.d->ring(4);
    SAME(heard, (std::vector<int>{3, 4}));

    const tal::Hook keeping = here.c->on<Rung>([](Rung& what) { what.take(); });

    here.c->ring(5);
    SAME(heard, (std::vector<int>{3, 4}));
}

namespace {

// A choice of the program's own: what to do with a pane is said by its number.
struct Counting : tal::workspace::Choice {
    [[nodiscard]] tal::workspace::Target offered(const Pane& pane, bool active) const override { return {"take " + std::to_string(pane.number()), active}; }
};

}

// A pane chosen: every one veiled with what choosing it does; the choice is told with the pane.
TRIAL("Workspace: a pane chosen for something of the program's own") {
    Shown here;
    std::vector<std::size_t> counted;
    const tal::Hook hook = here.space->on<tal::workspace::PaneChosen>([&counted](tal::workspace::PaneChosen& what) {
        if (dynamic_cast<const Counting*>(what.choice.get()) != nullptr) counted.push_back(what.pane.number());
    });

    here.space->choose(std::make_shared<Counting>());
    here.scene.wait(0ms);
    OUGHT(here.left().target()->here && here.scene.where("take 1").has_value() && here.scene.where("take 2").has_value());
    here.scene.click(Spot{70, 6});
    SAME(counted, std::vector<std::size_t>{2});
    OUGHT(here.space->choosing() == nullptr && !here.left().target());

    here.space->choose(std::make_shared<tal::workspace::CardChoice>(words(), here.a, false));
    here.scene.wait(0ms);
    OUGHT(here.scene.where("Here already").has_value() && here.scene.where("Move here").has_value());
    OUGHT(here.space->choose_pane(here.right()));
    SAME(titles(here.right()), (std::vector<std::string>{"d", "a"}));
    SAME(counted.size(), std::size_t{1});
}

// The bar of the list a view scrolls on the edge of its pane, none for one that fits; a press under
// its thumb moves the list. The panes turned, by number and by side.
TRIAL("Workspace: the bar, and the active pane") {
    Shown here;
    const auto tall = std::make_shared<Notes>("tall", 60);

    here.scene.wait(0ms);
    SAME(here.scene.at({41, 1}).cluster, std::string{"│"});
    (void)here.space->add(tall, here.left());
    here.scene.wait(0ms);
    SAME(here.scene.at({41, 1}).cluster, std::string{"#"});
    SAME(here.scene.at({41, 10}).cluster, std::string{"│"});
    here.scene.click(Spot{41, 10});
    OUGHT(here.left().view()->scroller()->top() > 0);
    SAME(here.scene.at({41, 1}).cluster, std::string{"│"});

    OUGHT(here.space->focus(std::size_t{2}));
    SAME(here.space->active(), &here.right());
    OUGHT(!here.space->focus(std::size_t{3}));
    OUGHT(here.space->focus(tal::workspace::Side::left));
    OUGHT(!here.space->focus(tal::workspace::Side::up));
    here.space->activate_next(false);
    SAME(here.space->active(), &here.right());
    here.space->pick(*here.a);
    here.space->cycle(true);
    SAME(here.left().card(), static_cast<Card*>(tall.get()));
}

// The layouts: more panes leave the new ones empty, fewer join their cards; the gallery picks one
// by its digit and by a card carried onto a cell.
TRIAL("Workspace: the layouts and their gallery") {
    Shown here;

    here.space->lay("left1");
    SAME(here.space->panes().size(), std::size_t{3});
    OUGHT(here.right().cards().empty());
    here.space->lay("one");
    SAME(titles(here.left()), (std::vector<std::string>{"a", "b", "c", "d"}));
    OUGHT(here.space->lay_for(*here.a, "cols2", 1));
    SAME(titles(here.right()), std::vector<std::string>{"a"});
    SAME(here.space->active(), &here.right());

    // The only card of a pane carried to another cell: the layout asked for stays, the pane empty.
    OUGHT(here.space->lay_for(*here.a, "cols3", 2));
    SAME(here.space->panes().size(), std::size_t{3});
    OUGHT(here.space->panes()[1]->cards().empty());
    SAME(titles(here.right()), std::vector<std::string>{"a"});
    OUGHT(!here.space->lay_for(*here.a, "cols2", 2));
    SAME(here.space->layout(), std::string{"cols3"});
    here.space->lay("one");
    here.space->lay("nine");
    SAME(here.space->layout(), std::string{"one"});

    Scene scene{{.screen = {100, 24}}};
    Document document{scene.time()};
    std::vector<std::string> all;

    for (const tal::workspace::Layout& one : tal::workspace::layouts()) all.push_back(one.id);

    tal::workspace::Gallery& gallery = document.children().add<tal::workspace::Gallery>(words(), all, "cols2", std::size_t{2}, "a");
    std::vector<std::string> picked;
    const tal::Hook hook = gallery.on<tal::workspace::LayoutPicked>([&picked](tal::workspace::LayoutPicked& what) { picked.push_back(what.layout + (what.cell ? std::to_string(*what.cell) : "")); });

    scene.show(document);
    gallery.focus();
    scene.press(Key{Code::right});
    scene.press(Key{Code::tab});
    scene.press(Key{Code::enter});
    scene.press(Key{U'1'});
    SAME(picked, (std::vector<std::string>{"rows20", "one"}));
}

// The gallery in a small room: four narrower tiles in a row as long as they fit, then fewer, and
// lower ones where the rows do not fit. Whatever the room, all eight lie in it, a click on the last
// one picks it, down goes to the tile below, and a card carried shows its name in the cell.
TRIAL("Gallery: the tiles shrink to a small screen and stay where they are seen") {
    struct Case {
        tal::Size screen;
        std::size_t across = 0;
        tal::Size whole;
    };

    std::vector<std::string> all;

    for (const tal::workspace::Layout& one : tal::workspace::layouts()) all.push_back(one.id);

    for (const Case& one : {Case{{120, 40}, 4, {94, 19}}, Case{{94, 19}, 4, {94, 19}}, Case{{93, 19}, 4, {91, 19}}, Case{{80, 24}, 4, {79, 19}}, Case{{67, 18}, 4, {67, 18}}, Case{{60, 40}, 3, {59, 29}},
                            Case{{60, 24}, 3, {59, 24}}, Case{{40, 40}, 2, {39, 39}}, Case{{40, 24}, 2, {39, 24}}, Case{{20, 40}, 1, {20, 40}}}) {
        Scene scene{{.screen = one.screen}};
        Document document{scene.time()};
        tal::workspace::Gallery& gallery = document.children().add<tal::workspace::Gallery>(words(), all, "one", std::size_t{2}, "nest");
        std::vector<std::string> picked;
        const tal::Hook hook = gallery.on<tal::workspace::LayoutPicked>([&picked](tal::workspace::LayoutPicked& what) { picked.push_back(what.layout); });

        scene.show(document);
        gallery.focus();
        scene.wait(0ms);

        const tal::Size whole = gallery.measured(tal::Limits{{0, 0}, one.screen});

        SAME(whole.wide, one.whole.wide);
        SAME(whole.high, one.whole.high);
        OUGHT(gallery.measured(tal::Limits{{0, 0}, whole}) == whole);

        for (const char* number : {" 1 ", " 8 "}) OUGHT(scene.where(number).has_value());

        scene.press(Key{Code::down});
        SAME(*gallery.at, one.across);

        scene.press(Key{Code::tab});
        scene.wait(0ms);

        OUGHT(scene.where("◆ ne").has_value());

        if (const std::optional<Spot> last = scene.where(" 8 ")) scene.click({last->x + 1, last->y + 1});

        SAME(picked, std::vector<std::string>{"left3"});
    }
}

// "⊞ Layout" over the panes: a click asks for the layouts, and so does a card held over it.
TRIAL("Workspace: the bar of the layouts") {
    Scene scene{{.screen = {40, 4}}};
    Document document{scene.time()};
    tal::Column& column = document.children().add<tal::Column>();
    auto& bar = column.children().add<tal::workspace::LayoutsBar>(words());
    Lifter& lifter = column.children().add<Lifter>();
    const auto card = std::make_shared<Notes>("a");
    std::vector<std::string> asked;
    const tal::Hook hook = bar.on<tal::workspace::LayoutAsked>([&asked](tal::workspace::LayoutAsked& what) {
        const std::shared_ptr<Card> held = what.card.lock();

        asked.push_back(held != nullptr ? held->title() : "");
    });

    bar.show_shortcut(*Key::from_string("F9"));
    scene.show(document);
    scene.wait(0ms);

    const std::optional<Spot> field = scene.where("⊞ Layout");

    OUGHT(field.has_value() && scene.where("F9").has_value());

    if (!field) return;

    scene.click(*field);
    bar.set_carrying(true);
    lifter.lift(std::make_shared<tal::workspace::CardCarried>(card, std::weak_ptr<Pane>{}));
    document.mouse(Press::move, MouseButton::left, *field);

    for (int step = 0; step < 9; ++step) scene.wait(100ms);

    SAME(asked, (std::vector<std::string>{"", "a"}));
    scene.press(Key{Code::escape});
}

namespace {

// A bin that takes apples too.
class Basket : public tal::workspace::Bin {
public:
    Basket() : Bin(::words()) {}

    int eaten = 0;

protected:
    [[nodiscard]] std::optional<tal::workspace::Throwing> throwing(const tal::Carried& load) const override {
        if (dynamic_cast<const Apples*>(&load) != nullptr) return tal::workspace::Throwing{"Eat", "the mouth"};

        return Bin::throwing(load);
    }

    void throw_away(const tal::Carried& load) override {
        if (const auto* apples = dynamic_cast<const Apples*>(&load)) eaten += apples->many;
        else Bin::throw_away(load);
    }
};

}

// The bin: a card dropped there asks to close, and a program's own bin takes loads of its own.
TRIAL("Workspace: the bin") {
    Scene scene{{.screen = {40, 4}}};
    Document document{scene.time()};
    tal::Column& column = document.children().add<tal::Column>();
    Basket& bin = column.children().add<Basket>();
    Lifter& lifter = column.children().add<Lifter>();
    const auto card = std::make_shared<Notes>("a");
    int closing = 0;
    std::vector<std::string> said;
    const tal::Hook hook = bin.on<tal::workspace::CloseAsked>([&closing](tal::workspace::CloseAsked&) { ++closing; });

    scene.show(document);
    scene.wait(0ms);

    for (const std::shared_ptr<tal::Carried>& load : {std::shared_ptr<tal::Carried>{std::make_shared<Apples>(2)}, std::shared_ptr<tal::Carried>{std::make_shared<tal::workspace::CardCarried>(card, std::weak_ptr<Pane>{})}}) {
        bin.show_drop(load);
        lifter.lift(load);
        document.mouse(Press::move, MouseButton::left, Spot{5, 0});
        scene.wait(0ms);
        SAME(load->tone(), std::string{"remove"});
        said.push_back(bin.words());
        document.mouse(Press::up, MouseButton::left, Spot{5, 0});
    }

    SAME(said, (std::vector<std::string>{"Eat", "Close"}));
    SAME(bin.eaten, 2);
    SAME(closing, 1);
}

namespace {

// The notes out of their records.
struct Kept : tal::workspace::CardSource {
    [[nodiscard]] std::shared_ptr<Card> restored(const tal::json::Value& record) override { return Notes::restored(record); }
};

}

// The layout saved and read back is the same; a card that does not last is left out; what is not a
// layout is refused, and one of a newer program marked.
TRIAL("Workspace: saved and read back") {
    Shown here;
    Kept kept;

    here.b->passing = true;
    here.space->activate(here.right());

    const tal::json::Value saved = here.space->saved();
    tal::workspace::Arrangement made = tal::workspace::arranged(saved, kept);

    SAME(tal::workspace::layout_of(made.shape)->id, std::string{"cols2"});
    SAME(made.active, std::size_t{2});
    SAME(made.decks[0].cards.size(), std::size_t{2});
    SAME(made.decks[0].cards[1]->id(), here.c->id());
    OUGHT(!made.newer);

    Workspace other{words()};

    other.hold(std::move(made.decks), made.shape);
    other.activate(*other.panes()[1]);
    SAME(tal::json::written(other.saved()), tal::json::written(saved));

    tal::json::Value newer = saved;

    newer.put("version", tal::workspace::layout_version + 1);
    OUGHT(tal::workspace::arranged(newer, kept).newer);

    // The panes divided as no layout does: the same tree and parts again, and beside them the
    // layout nearest for a program that knows the layouts alone.
    const tal::workspace::Shape odd{tal::Axis::vertical, {3, 1}, {tal::workspace::Shape{tal::Axis::horizontal, {1, 2}, {{}, {}}}, tal::workspace::Shape{tal::Axis::horizontal, {1, 1, 5}, {{}, {}, {}}}}};

    other.hold({Deck{{here.a}, 0}, Deck{{here.b}, 0}, Deck{{here.c}, 0}, Deck{{here.d}, 0}, Deck{}}, odd);

    const tal::json::Value record = other.saved();
    tal::workspace::Arrangement again = tal::workspace::arranged(record, kept);

    SAME(tal::json::written(*record.find("tree")), std::string{R"({"axis":"down","parts":[3.0,1.0],"kids":[{"axis":"across","parts":[1.0,2.0],"kids":["pane","pane"]},{"axis":"across","parts":[1.0,1.0,5.0],"kids":["pane","pane","pane"]}]})"});
    SAME(record.find("layout")->string(), std::string{"grid4"});
    SAME(record.find("parts")->size(), std::size_t{0});
    other.hold(std::move(again.decks), again.shape);
    SAME(tal::json::written(other.saved()), tal::json::written(record));

    // Version 1: the layout by its name, its parts when there are as many as it has.
    tal::workspace::Arrangement old = tal::workspace::arranged(tal::json::parsed(R"({"version": 1, "layout": "left1", "parts": [3, 1, 2, 5], "panes": [{"cards": []}, {"cards": []}, {"cards": []}]})"), kept);

    SAME(old.shape.parts, (std::vector<double>{3, 1}));
    SAME(old.shape.kids[1].parts, (std::vector<double>{2, 5}));
    old = tal::workspace::arranged(tal::json::parsed(R"({"layout": "cols2", "parts": [3], "panes": [{"cards": []}, {"cards": []}, {"cards": [{"named": "x"}]}]})"), kept);
    SAME(old.shape.parts, (std::vector<double>{1, 1}));
    SAME(old.decks[1].cards.size(), std::size_t{1});

    const auto with_tree = [&kept](const std::string& tree, std::size_t panes) {
        std::string decks;

        for (std::size_t one = 0; one < panes; ++one) decks += one > 0 ? R"(, {"cards": []})" : R"({"cards": []})";

        return tal::workspace::arranged(tal::json::parsed(R"({"version": 2, "tree": )" + tree + R"(, "panes": [)" + decks + "]}"), kept);
    };
    const auto row = [](std::size_t panes) {
        std::string parts;
        std::string kids;

        for (std::size_t one = 0; one < panes; ++one) {
            parts += one > 0 ? ", 1" : "1";
            kids += one > 0 ? R"(, "pane")" : R"("pane")";
        }

        return R"({"axis": "across", "parts": [)" + parts + R"(], "kids": [)" + kids + "]}";
    };

    SAME(with_tree(R"("pane")", 1).decks.size(), std::size_t{1});
    SAME(with_tree(R"({"axis": "down", "parts": [0, "x"], "kids": ["pane", "pane"]})", 2).shape.parts, (std::vector<double>{1, 1}));
    SAME(with_tree(row(64), 64).decks.size(), std::size_t{64});
    THREW((void)with_tree(row(65), 65));
    THREW((void)with_tree(row(3), 2));
    THREW((void)with_tree(row(3), 4));

    for (const char* wrong : {"null", "3", R"("panel")", R"({"axis": "across", "parts": [1], "kids": ["pane"]})", R"({"axis": "across", "parts": [1], "kids": ["pane", "pane"]})",
                              R"({"axis": "askew", "parts": [1, 1], "kids": ["pane", "pane"]})", R"({"parts": [1, 1], "kids": ["pane", "pane"]})", R"({"axis": "down", "parts": [1, 1], "kids": ["pane", 2]})"})
        THREW((void)with_tree(wrong, 2));

    for (const char* wrong : {"[]", "{}", R"({"layout": "nine", "panes": []})", R"({"layout": "one", "panes": []})", R"({"layout": "one", "panes": [{}]})", R"({"layout": "one", "panes": [{"cards": [{}]}]})", R"({"layout": 1})"})
        THREW((void)tal::workspace::arranged(tal::json::parsed(wrong), kept));
}

// The module knows nothing of files: none of its sources asks for them.
TRIAL("Workspace: no word of files in the module") {
    const std::filesystem::path root = std::filesystem::path{__FILE__}.parent_path().parent_path();

    // The program of the trials may stand on another computer than its sources.
    if (!std::filesystem::exists(root / "src/workspace")) return;

    std::vector<std::filesystem::path> sources{root / "include/tal/card.hpp", root / "include/tal/layouts.hpp", root / "include/tal/workspace.hpp"};

    for (const auto& one : std::filesystem::directory_iterator{root / "src/workspace"}) sources.push_back(one.path());

    OUGHT(sources.size() > 10);

    for (const std::filesystem::path& one : sources) {
        std::ifstream from{one};
        const std::string text{std::istreambuf_iterator<char>{from}, {}};

        OUGHT(!text.empty() && text.find("tal/fs.hpp") == std::string::npos && text.find("fs::") == std::string::npos);
    }
}
