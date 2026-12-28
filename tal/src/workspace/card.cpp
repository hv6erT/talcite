#include "tal/card.hpp"

#include <algorithm>
#include <cstdint>
#include <string_view>
#include <utility>

namespace tal::workspace {

namespace {

// The number of the last id given out: ids are "v1", "v2" and so on, unique in a run of the program
// and, as ids read from a layout move it on, unique among the cards of that layout too.
std::uint64_t last = 0;

}

// A card with an id of its own.
Card::Card() : id_("v" + std::to_string(++last)) {}

// The card goes with its handlers.
Card::~Card() = default;

// The sign before the title of a card of the program in the strip of its pane: ◆, unless the kind
// has one of its own.
std::string Card::sign() const { return "◆"; }

// Gives the card the id `given` (a layout's, read back); ids given out later come after it.
void Card::set_id(std::string given) {
    if (given.size() > 1 && given[0] == 'v' && given.find_first_not_of("0123456789", 1) == std::string::npos && given.size() < 19)
        last = std::max<std::uint64_t>(last, std::stoull(given.substr(1)));

    id_ = std::move(given);
}

// Whether the card takes `load` carried over it on the strip of its pane while the pane shows
// another card, and where it would go; nothing by default. Held there for 800 ms, the pane shows
// the card.
Welcome Card::welcome(const Carried& load) const {
    (void)load;

    return Welcome{};
}

// Takes `load`, dropped on the card on the strip of its pane at `screen` with `mods` held; only
// what `welcome` takes comes.
void Card::receive(const Carried& load, Spot screen, Mods mods) {
    (void)load;
    (void)screen;
    (void)mods;
}

// Tells `one` to the card's handlers: its views, the cards that follow it, and then, unless one of
// them took it, the pane that holds the card (`Told`), which tells it on to the workspace whatever
// it is. The card may be closed for it, and stays until all have heard.
void Card::tell(Event& one) const {
    const std::shared_ptr<const Card> kept = weak_from_this().lock();

    bell_.ring(one);

    if (one.taken()) return;

    Told told{one};

    bell_.ring(told);
}

// Tells `Retitled`: the title changed, and the bar and the panes showing the card take the new one.
void Card::tell_retitled() const {
    Retitled made;

    tell(made);
}

// The start of the card's record in a layout: its kind and id.
json::Value Card::recorded() const {
    json::Value made = json::Value::object();

    made.put("kind", kind());
    made.put("id", id_);

    return made;
}

// Takes the id of `record`, a card's record in a layout, when it has one.
void Card::take_id(const json::Value& record) {
    if (record.kind() != json::Kind::object) return;

    if (const json::Value* given = record.find("id"); given != nullptr && given->kind() == json::Kind::string && !given->string().empty())
        set_id(given->string());
}

// Shows in the title the number of the pane that shows the card this one points at (`pointed`),
// none when no pane shows it; the bar and the panes take the new title.
void Card::set_arrow(std::optional<std::size_t> pane) {
    if (pane == arrow_) return;

    arrow_ = pane;
    tell_retitled();
}

// `base` with an arrow to the pane of the card pointed at, as in "Preview → 1"; `base` alone when
// no pane shows it.
std::string Card::arrowed(std::string base) const { return arrow_ ? base + " → " + std::to_string(*arrow_) : base; }

}
