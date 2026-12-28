#include <algorithm>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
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

// Two panes side by side, each 42 wide, on a screen 84 by 12: a, b and c on the left, d on the
// right; and a node of no width that lifts.
struct Shown {
    Shown() : document(scene.time()) {
        tal::Row& row = document.children().add<tal::Row>();

        lifter = &row.children().add<Lifter>();
        space = &row.children().add<Workspace>(words());
        space->hold({Deck{{a, b, c}, 0}, Deck{{d}, 0}}, "cols2");
        document.set_sheet(tal::StyleSheet::parsed(R"({"rules": [{"select": "pane", "style": {"border": "thin"}}], "glyphs": {"pane.thumb": "#", "pane.up": "^", "pane.down": "v", "bin.sign": "x"}})"));
        scene.show(document);
        scene.wait(0ms);
    }

    [[nodiscard]] Pane& left() const { return *space->panes()[0]; }

    [[nodiscard]] Pane& right() const { return *space->panes().back(); }

    // A spot on the card `which` of the strip of `pane`.
    [[nodiscard]] static Spot tab(const Pane& pane, std::size_t which) {
        for (int x = 0; x < 84; ++x)
            if (pane.card_at(Spot{x, 0}) == std::optional<std::size_t>{which}) return Spot{x + 1, 0};

        return Spot{-1, -1};
    }

    // Carries with the mouse from `from` to `to`, letting go there.
    void drag(Spot from, Spot to) {
        document.mouse(Press::down, MouseButton::left, from);
        document.mouse(Press::move, MouseButton::left, Spot{from.x, 5});
        document.mouse(Press::move, MouseButton::left, to);
        document.mouse(Press::up, MouseButton::left, to);
        scene.wait(0ms);
    }

    Scene scene{{.screen = {84, 12}}};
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
// word, it goes; its pane is told empty with the last of its cards, and stays.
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
    OUGHT(here.right().cards().empty());
    SAME(last, std::vector<std::string>{"d"});
    here.scene.wait(0ms);
    OUGHT(here.scene.where("Open").has_value());

    const std::weak_ptr<Card> gone = here.c;

    std::exchange(here.c, nullptr)->ask_closing();
    here.scene.wait(0ms);
    SAME(titles(here.left()), (std::vector<std::string>{"a", "b"}));
    OUGHT(gone.expired());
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
    here.space->lay("nine");
    SAME(here.space->layout(), std::string{"one"});

    Scene scene{{.screen = {100, 24}}};
    Document document{scene.time()};
    std::vector<std::string> all;

    for (const tal::workspace::Layout& one : tal::workspace::layouts()) all.push_back(one.id);

    tal::workspace::Gallery& gallery = document.children().add<tal::workspace::Gallery>(words(), all, "cols2", "a");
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

    SAME(made.layout, std::string{"cols2"});
    SAME(made.active, std::size_t{2});
    SAME(made.decks[0].cards.size(), std::size_t{2});
    SAME(made.decks[0].cards[1]->id(), here.c->id());
    OUGHT(!made.newer);

    Workspace other{words()};

    other.hold(std::move(made.decks), made.layout, std::move(made.parts));
    other.activate(*other.panes()[1]);
    SAME(tal::json::written(other.saved()), tal::json::written(saved));

    tal::json::Value newer = saved;

    newer.put("version", tal::workspace::layout_version + 1);
    OUGHT(tal::workspace::arranged(newer, kept).newer);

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
