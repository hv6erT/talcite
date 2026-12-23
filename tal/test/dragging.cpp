#include <chrono>
#include <cstdlib>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "tal/document.hpp"
#include "tal/event.hpp"
#include "tal/geometry.hpp"
#include "tal/key.hpp"
#include "tal/layout.hpp"
#include "tal/node.hpp"
#include "tal/scene.hpp"
#include "tal/style.hpp"
#include "tal/text.hpp"
#include "tal/views.hpp"

#include "tal/testing.hpp"

// Carrying a load with the mouse: a node begins it, the nodes under the pointer are told the load
// is over them and one may take it (the state `drag` while it does), the release drops it on the
// one that took it last; Esc, a new press, or a release over nothing that takes it drops nothing.

namespace {

using namespace std::chrono_literals;
using tal::Document;
using tal::DragOver;
using tal::Dropped;
using tal::Hook;
using tal::Key;
using tal::MouseButton;
using tal::Node;
using tal::Press;
using tal::Spot;
using tal::State;
using tal::testing::Scene;

// A load of a kind, named.
struct Apple : tal::Carried {
    explicit Apple(std::string named) : name(std::move(named)) {}

    std::string name;
};

// A load of another kind.
struct Stone : tal::Carried {};

// A load with a name for the pointer, "two" unless named.
struct Sack : tal::Carried {
    explicit Sack(std::string named = "two") : name(std::move(named)) {}

    // Its name.
    [[nodiscard]] std::string said() const override { return name; }

    std::string name;
};

// An apple with a name for the pointer and a tone, which baskets take.
struct Toned : Apple {
    Toned(std::string named, std::string toned) : Apple(std::move(named)), sound(std::move(toned)) {}

    // Its name.
    [[nodiscard]] std::string said() const override { return name; }

    // Its tone.
    [[nodiscard]] std::string tone() const override { return sound; }

    std::string sound;
};

// `many` rows "r<number>" in one column.
class Numbers : public tal::Model {
public:
    explicit Numbers(std::size_t all) : many(all) {}

    // How many rows there are.
    [[nodiscard]] std::size_t rows() const override { return many; }

    // The row's number after "r".
    [[nodiscard]] tal::Entry entry(std::size_t row, std::size_t column) const override {
        (void)column;

        tal::Entry one;

        one.text = "r" + std::to_string(row);

        return one;
    }

    std::size_t many = 0;
};

// An apple that keeps, in `heard`, how each carrying of it landed.
struct Heeded : Apple {
    explicit Heeded(std::shared_ptr<std::vector<bool>> kept) : Apple("heeded"), heard(std::move(kept)) {}

    // Keeps `taken`.
    void land(bool taken) override { heard->push_back(taken); }

    std::shared_ptr<std::vector<bool>> heard;
};

// A node that begins carrying an apple named after it when the left button, pressed on it, moves
// more than a cell away.
class Tree : public Node {
public:
    explicit Tree(std::string named) : name(std::move(named)) {
        hook_ = on<tal::MouseEvent>([this](tal::MouseEvent& what) {
            if (what.press == Press::down && what.button == MouseButton::left) {
                from = what.screen;
                capture();
                what.take();
            } else if (what.press == Press::move && from && (std::abs(what.screen.x - from->x) > 1 || std::abs(what.screen.y - from->y) > 1)) {
                from.reset();
                what.take();
                start_carrying(std::make_shared<Apple>(name));
            }
        });
    }

    // Begins carrying `one` at once.
    void lift(std::shared_ptr<tal::Carried> one) { start_carrying(std::move(one)); }

    std::string name;
    std::optional<Spot> from;

private:
    Hook hook_;
};

// A node that takes apples (not stones) over its whole area, or only over its right half when
// `half`, and keeps what was dropped on it and where.
class Basket : public Node {
public:
    explicit Basket(bool halved = false) : half(halved) {
        over_ = on<DragOver>([this](DragOver& what) {
            ++overs;

            if (dynamic_cast<Apple*>(what.carried.get()) == nullptr) return;

            const std::optional<Spot> here = local(what.screen);

            if (half && here && here->x < area().size.wide / 2) return;

            what.accept(*this);
        });
        dropped_ = on<Dropped>([this](Dropped& what) {
            got.push_back(dynamic_cast<Apple&>(*what.carried).name);
            at.push_back(what.at);
            mods.push_back(what.mods);
        });
        moused_ = on<tal::MouseEvent>([this](tal::MouseEvent&) { ++mice; });
    }

    bool half = false;
    int overs = 0;
    int mice = 0;
    std::vector<std::string> got;
    std::vector<Spot> at;
    std::vector<tal::Mods> mods;

private:
    Hook over_;
    Hook dropped_;
    Hook moused_;
};

// A row of a tree and two baskets, each ten columns wide, on a screen of 30 by 4.
struct Orchard {
    Orchard() : document(scene.time()) {
        tal::Row& row = document.children().add<tal::Row>();

        tree = &row.children().add<Tree>("first");
        left = &row.children().add<Basket>();
        right = &row.children().add<Basket>(true);

        for (Node* one : {static_cast<Node*>(tree), static_cast<Node*>(left), static_cast<Node*>(right)}) one->set_share(tal::Share{1, 10});

        scene.show(document);
        scene.wait(0ms);
    }

    Scene scene{{.screen = {30, 4}}};
    Document document;
    Tree* tree = nullptr;
    Basket* left = nullptr;
    Basket* right = nullptr;
};

}

// Pressed on the tree and moved away, an apple is carried; over a basket it is taken there (the
// state `drag`), over the next one taken there instead, over the left half of the right basket by
// nobody; the release drops it where it was last taken, the spot counted from the basket, with the
// keys held (Alt). Nothing of the mouse but the wheel reaches the nodes while it is carried, and no
// click comes of it.
TRIAL("Dragging: carried over the nodes, taken, and dropped where taken") {
    Orchard here;
    Document& document = here.document;

    document.mouse(Press::down, MouseButton::left, Spot{2, 1});
    document.mouse(Press::move, MouseButton::left, Spot{3, 1});

    OUGHT(document.carried() == nullptr);

    document.mouse(Press::move, MouseButton::left, Spot{12, 2});

    OUGHT(document.carried() != nullptr);
    OUGHT(here.left->states().has(State::drag));
    SAME(here.left->overs, 1);

    document.mouse(Press::move, MouseButton::left, Spot{27, 2});

    OUGHT(!here.left->states().has(State::drag));
    OUGHT(here.right->states().has(State::drag));

    document.mouse(Press::wheel, MouseButton::none, Spot{27, 2}, {}, 1);
    document.deliver_key(Key{tal::Code::escape, tal::Mods{.shift = true}});

    OUGHT(document.carried() != nullptr);
    SAME(here.right->mice, 1);

    document.mouse(Press::move, MouseButton::left, Spot{21, 2});

    OUGHT(!here.right->states().has(State::drag));

    document.mouse(Press::move, MouseButton::left, Spot{15, 3});
    document.mouse(Press::up, MouseButton::left, Spot{15, 3}, tal::Mods{.alt = true});

    OUGHT(document.carried() == nullptr);
    SAME(here.left->got, (std::vector<std::string>{"first"}));
    OUGHT(here.left->at == (std::vector<Spot>{Spot{5, 3}}));
    OUGHT(here.left->mods.size() == 1 && here.left->mods.front().alt);
    OUGHT(!here.left->states().has(State::drag));
    OUGHT(here.right->got.empty());

    document.mouse(Press::move, MouseButton::left, Spot{2, 1});
    document.mouse(Press::down, MouseButton::left, Spot{2, 1});
    document.mouse(Press::up, MouseButton::left, Spot{2, 1});

    OUGHT(document.carried() == nullptr);
    SAME(here.left->got.size(), std::size_t{1});
}

// A taker that comes of the lift itself, before the screen was laid out again (a bar turned into a
// basket as the carrying begins): the load carried there and dropped in the same frame is taken,
// the screen laid out before the pointer is matched with what lies under it.
TRIAL("Dragging: a taker that came of the lift takes the load dropped before the next frame") {
    Scene scene{{.screen = {30, 4}}};
    Document document{scene.time()};
    tal::Row& row = document.children().add<tal::Row>();
    Tree& tree = row.children().add<Tree>("first");
    Basket& bar = row.children().add<Basket>();

    tree.set_share(tal::Share{1, 10});
    bar.set_share(tal::Share{0, 0});
    scene.show(document);
    scene.wait(0ms);

    OUGHT(bar.area().size.wide == 0);

    tree.lift(std::make_shared<Apple>("lifted"));
    bar.set_share(tal::Share{1, 10});
    document.mouse(Press::move, MouseButton::left, Spot{25, 2});

    OUGHT(bar.states().has(State::drag));

    document.mouse(Press::up, MouseButton::left, Spot{25, 2});

    SAME(bar.got, (std::vector<std::string>{"lifted"}));

    tree.lift(std::make_shared<Apple>("again"));
    bar.set_share(tal::Share{2, 10});
    document.mouse(Press::up, MouseButton::left, Spot{25, 2});

    SAME(bar.got, (std::vector<std::string>{"lifted", "again"}));
}

// A release over nothing that takes the load, over a half that does not, Esc, or a new press whose
// release was lost: nothing is dropped and no basket keeps the state `drag`. A stone is taken by
// no basket. A basket taken away while it holds the load gets nothing.
TRIAL("Dragging: given up, refused, or the taker gone") {
    Orchard here;
    Document& document = here.document;

    here.tree->lift(std::make_shared<Apple>("a"));
    document.mouse(Press::move, MouseButton::left, Spot{22, 0});
    document.mouse(Press::up, MouseButton::left, Spot{22, 0});

    OUGHT(here.right->got.empty());

    here.tree->lift(std::make_shared<Apple>("b"));
    document.mouse(Press::move, MouseButton::left, Spot{12, 0});
    document.deliver_key(Key{tal::Code::escape});

    OUGHT(document.carried() == nullptr);
    OUGHT(!here.left->states().has(State::drag));

    document.mouse(Press::move, MouseButton::left, Spot{13, 0});
    document.mouse(Press::up, MouseButton::left, Spot{13, 0});

    OUGHT(here.left->got.empty());

    here.tree->lift(std::make_shared<Apple>("c"));
    document.mouse(Press::move, MouseButton::left, Spot{12, 0});
    document.mouse(Press::down, MouseButton::left, Spot{12, 0});

    OUGHT(document.carried() == nullptr);
    OUGHT(!here.left->states().has(State::drag));

    document.mouse(Press::up, MouseButton::left, Spot{12, 0});

    OUGHT(here.left->got.empty());

    here.tree->lift(std::make_shared<Stone>());
    document.mouse(Press::move, MouseButton::left, Spot{12, 0});

    OUGHT(!here.left->states().has(State::drag));

    document.mouse(Press::up, MouseButton::left, Spot{12, 0});

    OUGHT(here.left->got.empty());

    here.tree->lift(std::make_shared<Apple>("d"));
    document.mouse(Press::move, MouseButton::left, Spot{12, 0});

    const std::shared_ptr<Node> gone = here.left->parent()->children().remove(*here.left);

    document.mouse(Press::up, MouseButton::left, Spot{12, 0});

    OUGHT(document.carried() == nullptr);
    OUGHT(here.left->got.empty());
    OUGHT(!here.left->states().has(State::drag));
}

// The release kept back by the terminal: the first move with no button held gives the load up, as
// does the terminal's window losing the focus; nothing is dropped, no basket keeps the state
// `drag`, that move goes on to what lies under it, and the release that comes late makes no click.
TRIAL("Dragging: a lost release ends the carrying at a move with no button or as the window blurs") {
    Orchard here;
    Document& document = here.document;
    int clicks = 0;
    const Hook clicked = here.left->on<tal::MouseEvent>([&](tal::MouseEvent& what) {
        if (what.press == Press::click) ++clicks;
    });

    document.mouse(Press::down, MouseButton::left, Spot{2, 1});
    document.mouse(Press::move, MouseButton::left, Spot{12, 1});

    OUGHT(here.left->states().has(State::drag));
    SAME(here.left->mice, 0);

    document.mouse(Press::move, MouseButton::none, Spot{13, 1});

    OUGHT(document.carried() == nullptr);
    OUGHT(!here.left->states().has(State::drag));
    SAME(here.left->mice, 1);

    document.mouse(Press::up, MouseButton::left, Spot{13, 1});

    OUGHT(here.left->got.empty());
    SAME(clicks, 0);

    here.tree->lift(std::make_shared<Apple>("again"));
    document.mouse(Press::move, MouseButton::left, Spot{12, 1});
    document.tell_window_focus(true);

    OUGHT(document.carried() != nullptr);

    document.tell_window_focus(false);

    OUGHT(document.carried() == nullptr);
    OUGHT(!here.left->states().has(State::drag));

    document.mouse(Press::up, MouseButton::left, Spot{12, 1});

    OUGHT(here.left->got.empty());
}

// The load hears once how each carrying of it ended: taken when dropped on a basket that took it,
// not taken when released over nothing that takes it, given up by Esc or by a new press, or when
// its taker went away; after the basket heard `Dropped`.
TRIAL("Dragging: the load hears how it landed") {
    Orchard here;
    Document& document = here.document;
    auto heard = std::make_shared<std::vector<bool>>();
    std::size_t got_before = 0;
    const Hook dropped = here.left->on<Dropped>([&](Dropped&) { got_before = heard->size(); });

    here.tree->lift(std::make_shared<Heeded>(heard));
    document.mouse(Press::move, MouseButton::left, Spot{12, 0});
    document.mouse(Press::up, MouseButton::left, Spot{12, 0});

    OUGHT(*heard == (std::vector<bool>{true}));
    SAME(got_before, std::size_t{0});

    here.tree->lift(std::make_shared<Heeded>(heard));
    document.mouse(Press::move, MouseButton::left, Spot{22, 0});
    document.mouse(Press::up, MouseButton::left, Spot{22, 0});

    here.tree->lift(std::make_shared<Heeded>(heard));
    document.mouse(Press::move, MouseButton::left, Spot{12, 0});
    document.deliver_key(Key{tal::Code::escape});

    here.tree->lift(std::make_shared<Heeded>(heard));
    document.mouse(Press::move, MouseButton::left, Spot{12, 0});
    document.mouse(Press::down, MouseButton::left, Spot{12, 0});
    document.mouse(Press::up, MouseButton::left, Spot{12, 0});

    here.tree->lift(std::make_shared<Heeded>(heard));
    document.mouse(Press::move, MouseButton::left, Spot{12, 0});

    const std::shared_ptr<Node> gone = here.left->parent()->children().remove(*here.left);

    document.mouse(Press::up, MouseButton::left, Spot{12, 0});

    OUGHT(*heard == (std::vector<bool>{true, false, false, false, false}));
}

// Without a document a node carries nothing; no load throws std::invalid_argument. A spot of the
// screen is counted from a node's corner (across and down), and not at all for a node not placed.
TRIAL("Dragging: nothing outside a document, no empty load; spots of the screen in a node") {
    Tree alone{"x"};
    Orchard here;

    alone.lift(std::make_shared<Apple>("x"));

    OUGHT(here.document.carried() == nullptr);

    bool threw = false;

    try {
        here.tree->lift(nullptr);
    } catch (const std::invalid_argument&) {
        threw = true;
    }

    OUGHT(threw);
    OUGHT(here.right->local(Spot{25, 3}) == (std::optional<Spot>{Spot{5, 3}}));
    OUGHT(!alone.local(Spot{1, 1}).has_value());

    Scene scene{{.screen = {10, 4}}};
    Document document{scene.time()};
    tal::Column& column = document.children().add<tal::Column>();

    (void)column.children().add<Node>().set_share(tal::Share{1, 1});

    Node& low = column.children().add<Node>();

    low.set_share(tal::Share{1, 1});
    scene.show(document);
    scene.wait(0ms);

    OUGHT(low.local(Spot{4, 3}) == (std::optional<Spot>{Spot{4, 1}}));
}

// While the focus is confined (a modal window open), the load is over the confinement wherever the
// pointer is outside it: a basket outside does not take it.
TRIAL("Dragging: confined, over the confinement") {
    Orchard here;
    Document& document = here.document;

    document.confine(here.tree);
    here.tree->lift(std::make_shared<Apple>("e"));
    document.mouse(Press::move, MouseButton::left, Spot{12, 0});

    OUGHT(!here.left->states().has(State::drag));
    SAME(here.left->overs, 0);

    document.mouse(Press::up, MouseButton::left, Spot{12, 0});

    OUGHT(here.left->got.empty());
}

// The wheel turned while a load is carried goes to what lies under the pointer, and the load is
// over what lies there then, still taken. `shifted` tells the load over the same again, as the
// release does once before it drops it; with nothing carried it does nothing.
TRIAL("Dragging: the wheel and a shift under the load") {
    Orchard here;
    Document& document = here.document;

    here.tree->lift(std::make_shared<Apple>("f"));
    document.mouse(Press::move, MouseButton::left, Spot{12, 2});

    SAME(here.left->overs, 1);

    document.mouse(Press::wheel, MouseButton::none, Spot{12, 2}, {}, -1);

    SAME(here.left->mice, 1);
    SAME(here.left->overs, 2);
    OUGHT(here.left->states().has(State::drag));

    document.follow_shift();

    SAME(here.left->overs, 3);

    document.mouse(Press::up, MouseButton::left, Spot{12, 2});
    document.follow_shift();

    SAME(here.left->overs, 4);
    SAME(here.left->got, (std::vector<std::string>{"f"}));
}

// A load with a name shows it by the pointer, between two spaces, a cell to its right, or to its
// left where the screen would cut it; the place it left is painted again, and once it lands it
// shows nowhere. A load without a name shows nothing. A name longer than 32 columns is shortened
// in its middle, its start and its end showing.
TRIAL("Dragging: the name of the load by the pointer") {
    Orchard here;
    Document& document = here.document;

    here.tree->lift(std::make_shared<Sack>());
    document.mouse(Press::move, MouseButton::left, Spot{12, 2});
    here.scene.wait(0ms);

    SAME(here.scene.row(2), std::string(13, ' ') + " two " + std::string(12, ' '));

    document.mouse(Press::move, MouseButton::left, Spot{27, 1});
    here.scene.wait(0ms);

    SAME(here.scene.row(2), std::string(30, ' '));
    SAME(here.scene.row(1), std::string(22, ' ') + " two " + std::string(3, ' '));

    document.mouse(Press::up, MouseButton::left, Spot{27, 1});
    here.scene.wait(0ms);

    SAME(here.scene.row(1), std::string(30, ' '));

    here.tree->lift(std::make_shared<Apple>("g"));
    document.mouse(Press::move, MouseButton::left, Spot{12, 2});
    here.scene.wait(0ms);

    SAME(here.scene.row(2), std::string(30, ' '));

    document.mouse(Press::up, MouseButton::left, Spot{12, 2});
    here.scene.resize({60, 5});
    here.scene.wait(0ms);
    here.tree->lift(std::make_shared<Sack>("Ostatni seans filmowy (The Last Picture Show, 1971).mkv"));
    document.mouse(Press::move, MouseButton::left, Spot{2, 2});
    here.scene.wait(0ms);

    const std::string row = here.scene.row(2);
    const std::string shown = row.substr(0, row.find_last_not_of(' ') + 1);

    OUGHT(shown.starts_with("    Ostatni seans"));
    OUGHT(shown.ends_with("1971).mkv"));
    OUGHT(shown.find("…") != std::string::npos);
    SAME(tal::text::width(shown), 36);
}

// The name by the pointer is in the class "carried": with the load's tone added while a node takes
// it ("carried target"), with "none" over nothing that takes it, and plain for a load taken without
// a tone; a tone changed while the load rests is painted at once.
TRIAL("Dragging: the tone of the name by the pointer") {
    Orchard here;
    Document& document = here.document;

    document.set_sheet(tal::StyleSheet::parsed(
        R"({"rules": [{"select": "carried", "style": {"bold": true}}, {"select": "carried.target", "style": {"under": true}}, {"select": "carried.none", "style": {"italic": true}}], "glyphs": {}})"));

    const auto load = std::make_shared<Toned>("pear", "target");

    here.tree->lift(load);
    document.mouse(Press::move, MouseButton::left, Spot{12, 2});
    here.scene.wait(0ms);

    const tal::Look taken = here.scene.at(Spot{15, 2}).look;

    OUGHT(taken.bold && taken.under && !taken.italic);

    document.mouse(Press::move, MouseButton::left, Spot{2, 2});
    here.scene.wait(0ms);

    const tal::Look nowhere = here.scene.at(Spot{5, 2}).look;

    OUGHT(nowhere.bold && nowhere.italic && !nowhere.under);

    document.mouse(Press::move, MouseButton::left, Spot{12, 2});
    load->sound.clear();
    document.mouse(Press::move, MouseButton::left, Spot{12, 2});
    here.scene.wait(0ms);

    const tal::Look plain = here.scene.at(Spot{15, 2}).look;

    OUGHT(plain.bold && !plain.under && !plain.italic);

    document.mouse(Press::up, MouseButton::left, Spot{12, 2});
}

// A list under a load resting on its last row shown, with rows below, moves its view a row down
// every 100 ms till the last row shows; on its first row, up the same way; on a row between, or
// off the list, or once the load lands, it stays.
TRIAL("Dragging: a list under the load moves at its edges") {
    Scene scene{{.screen = {10, 5}}};
    Document document{scene.time()};
    tal::Row& row = document.children().add<tal::Row>();
    tal::List& list = row.children().add<tal::List>(std::make_shared<Numbers>(9));
    Tree& tree = row.children().add<Tree>("h");

    list.set_share(tal::Share{1, 5});
    tree.set_share(tal::Share{1, 5});
    scene.show(document);
    scene.wait(0ms);
    tree.lift(std::make_shared<Apple>("h"));
    document.mouse(Press::move, MouseButton::left, Spot{1, 4});
    scene.wait(99ms);

    SAME(list.top(), std::size_t{0});

    scene.wait(1ms);

    SAME(list.top(), std::size_t{1});

    for (int one = 0; one < 5; ++one) scene.wait(100ms);

    SAME(list.top(), std::size_t{4});

    document.mouse(Press::move, MouseButton::left, Spot{1, 0});
    scene.wait(100ms);

    SAME(list.top(), std::size_t{3});

    document.mouse(Press::move, MouseButton::left, Spot{1, 2});
    scene.wait(100ms);
    scene.wait(100ms);

    SAME(list.top(), std::size_t{3});

    document.mouse(Press::move, MouseButton::left, Spot{1, 0});
    scene.wait(100ms);
    document.mouse(Press::move, MouseButton::left, Spot{7, 0});
    scene.wait(100ms);
    scene.wait(100ms);

    SAME(list.top(), std::size_t{2});

    document.mouse(Press::move, MouseButton::left, Spot{1, 4});
    document.deliver_key(Key{tal::Code::escape});
    scene.wait(100ms);
    scene.wait(100ms);

    SAME(list.top(), std::size_t{2});
}
