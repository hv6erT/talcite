#include "tal/workspace.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tal/trouble.hpp"

#include "tal/layouts.hpp"

namespace tal::workspace {

namespace {

// The member `name` of the object `one`, of the kind `kind`; none when it is missing, and a
// member of another kind throws `Trouble` of kind `malformed`.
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
// counting as one, JSON having no infinities.
std::vector<double> parted(const json::Value* parts) {
    std::vector<double> made;

    if (parts == nullptr) return made;

    for (std::size_t at = 0; at < parts->size(); ++at) {
        const json::Value& given = parts->at(at);
        const double part = given.kind() == json::Kind::number || given.kind() == json::Kind::integer ? given.number() : 1;

        made.push_back(part > 0 ? part : 1);
    }

    return made;
}

}

// The decks of the panes out of a saved layout (what `Workspace::saved` gives), its cards made out
// of their records by `cards`: the name of a layout there is, pane after pane its cards' records
// (none for an empty pane) and the place of the card it shows (one past the last shows the last),
// the number of the active pane, and the parts of the splits (numbers; one that is not positive
// counts as one, JSON having no infinities). Panes past the layout's join their cards to its last
// pane; fewer panes than it has are wrong. A version above `layout_version` marks the arrangement
// as one a newer program saved (`newer`). Anything else throws `Trouble` of kind `malformed`, as
// `cards` does for a record it cannot read.
Arrangement arranged(const json::Value& record, CardSource& cards) {
    if (record.kind() != json::Kind::object) throw Trouble{Kind::malformed, "The layout: not an object."};

    Arrangement made;

    if (const json::Value* version = member(record, "version", json::Kind::integer); version != nullptr && version->integer() > layout_version) made.newer = true;

    if (const json::Value* active = member(record, "active", json::Kind::integer); active != nullptr && active->integer() > 0)
        made.active = static_cast<std::size_t>(active->integer());

    const json::Value* layout = member(record, "layout", json::Kind::string);
    const Layout* found = layout != nullptr ? layout_of(layout->string()) : nullptr;

    if (found == nullptr) throw Trouble{Kind::malformed, "The layout: no layout there is."};

    const std::size_t need = panes_of(found->shape);
    const json::Value* panes = member(record, "panes", json::Kind::array);

    made.layout = found->id;
    made.parts = parted(member(record, "parts", json::Kind::array));

    if (panes == nullptr || panes->size() < need) throw Trouble{Kind::malformed, "The layout: fewer panes than its layout has."};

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
