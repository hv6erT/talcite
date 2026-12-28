#include "tal/workspace.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tal/trouble.hpp"

#include "tal/layouts.hpp"

#include "shapes.hpp"

namespace tal::workspace {

namespace {

// The member `name` of the object `one`, of the kind `kind`; none when it is missing, and a member
// of another kind throws `Trouble` of kind `malformed`.
const json::Value* member(const json::Value& one, std::string_view name, json::Kind kind) {
    const json::Value* found = one.find(name);

    if (found != nullptr && found->kind() != kind) throw Trouble{Kind::malformed, "The layout: \"" + std::string{name} + "\" of the wrong kind."};

    return found;
}

// The decks past the `need`th joined to it, after its own cards.
void join_decks(std::vector<Deck>& decks, std::size_t need) {
    if (decks.size() <= need) return;

    Deck& last = decks[need - 1];

    for (std::size_t at = need; at < decks.size(); ++at)
        for (std::shared_ptr<Card>& one : decks[at].cards) last.cards.push_back(std::move(one));

    decks.resize(need);
}

// The parts of the splits out of `parts`: numbers, one that is not positive (or not a number)
// counting as one.
std::vector<double> parted(const json::Value* parts) {
    std::vector<double> made;

    if (parts == nullptr) return made;

    for (std::size_t at = 0; at < parts->size(); ++at) {
        const json::Value& given = parts->at(at);
        const double part = given.kind() == json::Kind::number || given.kind() == json::Kind::integer ? given.number() : 1;

        made.push_back(std::isfinite(part) && part > 0 ? part : 1);
    }

    return made;
}

// Gives the splits of `shape` the parts of `parts` from `next` on, moving `next` past those given,
// each split's after those of the split holding it.
void give_parts(Shape& shape, const std::vector<double>& parts, std::size_t& next) {
    for (double& one : shape.parts) one = parts[next++];

    for (Shape& kid : shape.kids) give_parts(kid, parts, next);
}

// How many parts the splits of `shape` have.
std::size_t parts_of(const Shape& shape) {
    std::size_t made = shape.parts.size();

    for (const Shape& kid : shape.kids) made += parts_of(kid);

    return made;
}

// The tree of `record` (`read_tree`), its panes counted into `panes`.
Shape read_part(const json::Value& record, std::size_t& panes) {
    if (record.kind() == json::Kind::string && record.string() == "pane") {
        if (++panes > most_panes) throw Trouble{Kind::malformed, "The layout: too many panes."};

        return Shape{};
    }

    if (record.kind() != json::Kind::object) throw Trouble{Kind::malformed, "The layout: a part that is neither a pane nor a split."};

    const json::Value* axis = member(record, "axis", json::Kind::string);
    const json::Value* kids = member(record, "kids", json::Kind::array);

    if (axis == nullptr || (axis->string() != "across" && axis->string() != "down")) throw Trouble{Kind::malformed, "The layout: a split without its axis."};

    if (kids == nullptr || kids->size() < 2) throw Trouble{Kind::malformed, "The layout: a split of fewer than two parts."};

    Shape made{axis->string() == "across" ? Axis::horizontal : Axis::vertical, parted(member(record, "parts", json::Kind::array)), {}};

    if (made.parts.size() != kids->size()) throw Trouble{Kind::malformed, "The layout: a split whose parts are not as many as its children."};

    for (std::size_t at = 0; at < kids->size(); ++at) made.kids.push_back(read_part(kids->at(at), panes));

    return made;
}

}

// `shape` as a layout keeps it: a pane as "pane", a split as an object with its axis ("across" or
// "down"), the parts of its children and the children themselves.
json::Value written_tree(const Shape& shape) {
    if (!shape.axis) return json::Value{"pane"};

    json::Value parts = json::Value::array();
    json::Value kids = json::Value::array();

    for (const double one : shape.parts) parts.push(one);

    for (const Shape& one : shape.kids) kids.push(written_tree(one));

    json::Value made = json::Value::object();

    made.put("axis", *shape.axis == Axis::horizontal ? "across" : "down");
    made.put("parts", std::move(parts));
    made.put("kids", std::move(kids));

    return made;
}

// The tree out of `record`, what `written_tree` gives; anything else, and more than `most_panes`
// panes, throws `Trouble` of kind `malformed`.
Shape read_tree(const json::Value& record) {
    std::size_t panes = 0;

    return read_part(record, panes);
}

// The decks of the panes out of a saved layout (what `Workspace::saved` gives), its cards made out
// of their records by `cards`: how the panes divide the room (`read_tree`), pane after pane its
// cards' records (none for an empty pane) and the place of the card it shows (one past the last
// shows the last), and the number of the active pane; other than as many panes as the tree has are
// wrong. A layout of version 1, without a tree, gives the name of a layout there is, and the parts
// of its splits, which count when there are as many as the splits have children (`give_parts`);
// panes past the layout's join their cards to its last pane, and fewer than it has are wrong. A
// version above `layout_version` marks the arrangement as one a newer program saved (`newer`).
// Anything else throws `Trouble` of kind `malformed`, as `cards` does for a record it cannot read.
Arrangement arranged(const json::Value& record, CardSource& cards) {
    if (record.kind() != json::Kind::object) throw Trouble{Kind::malformed, "The layout: not an object."};

    Arrangement made;

    if (const json::Value* version = member(record, "version", json::Kind::integer); version != nullptr && version->integer() > layout_version) made.newer = true;

    if (const json::Value* active = member(record, "active", json::Kind::integer); active != nullptr && active->integer() > 0)
        made.active = static_cast<std::size_t>(active->integer());

    const json::Value* tree = record.find("tree");

    if (tree != nullptr) {
        made.shape = read_tree(*tree);
    } else {
        const json::Value* layout = member(record, "layout", json::Kind::string);
        const Layout* found = layout != nullptr ? layout_of(layout->string()) : nullptr;

        if (found == nullptr) throw Trouble{Kind::malformed, "The layout: no layout there is."};

        const std::vector<double> parts = parted(member(record, "parts", json::Kind::array));
        std::size_t next = 0;

        made.shape = found->shape;

        if (parts.size() == parts_of(made.shape)) give_parts(made.shape, parts, next);
    }

    const std::size_t need = panes_of(made.shape);
    const json::Value* panes = member(record, "panes", json::Kind::array);

    if (panes == nullptr || panes->size() < need || (tree != nullptr && panes->size() != need)) throw Trouble{Kind::malformed, "The layout: not the panes it says it has."};

    for (std::size_t at = 0; at < panes->size(); ++at) {
        const json::Value& pane = panes->at(at);

        if (pane.kind() != json::Kind::object) throw Trouble{Kind::malformed, "The layout: a pane that is not an object."};

        const json::Value* records = member(pane, "cards", json::Kind::array);

        if (records == nullptr) throw Trouble{Kind::malformed, "The layout: a pane without cards."};

        Deck deck;

        for (std::size_t one = 0; one < records->size(); ++one) deck.cards.push_back(cards.restored(records->at(one)));

        if (const json::Value* which = member(pane, "shown", json::Kind::integer); which != nullptr && which->integer() > 0 && records->size() > 0)
            deck.shown = std::min(static_cast<std::size_t>(which->integer()), records->size() - 1);

        made.decks.push_back(std::move(deck));
    }

    join_decks(made.decks, need);

    return made;
}

}
