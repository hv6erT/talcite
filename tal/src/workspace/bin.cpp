#include "tal/workspace.hpp"

#include <algorithm>
#include <utility>

#include "tal/surface.hpp"
#include "tal/text.hpp"

namespace tal::workspace {

// The place to throw away what is carried, in the class "bin" ("bin card" for a card), shown by the
// program while something is carried (`show_drop`): across the whole row, the sign "✕" (the glyph
// "bin.sign") and what a drop does, in the middle. It takes what may be thrown away (`throwing`) in
// the state `drag` while it is over it, the words by the pointer saying where it goes in the tone
// of taking away; dropped, it goes (`throw_away`). Of its own it takes a card, which it asks to
// close (`CloseAsked`); a program adds loads of its own.
Bin::Bin(std::shared_ptr<const Words> words) : words_(std::move(words)) {
    set_classes({"bin"});

    hooks_.add(on<DragOver>([this](DragOver& what) {
        const std::optional<Throwing> told = what.carried != nullptr ? throwing(*what.carried) : std::nullopt;

        if (!told) return;

        what.accept(*this);

        if (auto* load = dynamic_cast<Carriage*>(what.carried.get())) load->set_aim(told->where, Aiming::remove);
    }));

    hooks_.add(on<Dropped>([this](Dropped& what) {
        if (throwable(what.carried.get())) throw_away(*what.carried);
    }));
}

// What throwing `load` away here does, for the row and by the pointer; none for what may not be
// thrown here. A card that still lives closes.
std::optional<Throwing> Bin::throwing(const Carried& load) const {
    const auto* card = dynamic_cast<const CardCarried*>(&load);

    if (card == nullptr || card->card.expired()) return std::nullopt;

    return Throwing{words_->close_card(), words_->closing()};
}

// Throws `load`, dropped here, away: a card is asked to close.
void Bin::throw_away(const Carried& load) {
    const auto* carried = dynamic_cast<const CardCarried*>(&load);

    if (const std::shared_ptr<Card> card = carried != nullptr ? carried->card.lock() : nullptr) {
        CloseAsked asked{*card};

        notify(asked);
    }
}

// Shows what a drop of `load` here does (in the class "card" for a card), or nothing for none.
void Bin::show_drop(const std::shared_ptr<Carried>& load) {
    load_ = load;

    std::vector<std::string> made{"bin"};

    if (dynamic_cast<const CardCarried*>(load.get()) != nullptr) made.emplace_back("card");

    set_classes(made);
    repaint();
}

// What a drop does ("Close the card"); the words by the pointer say more. Nothing while nothing is
// carried.
std::string Bin::words() const {
    const std::shared_ptr<Carried> load = load_.lock();
    const std::optional<Throwing> told = load != nullptr ? throwing(*load) : std::nullopt;

    return told ? told->words : std::string{};
}

// A row.
Size Bin::measure(Limits room) const { return Size{room.least.wide, 1}; }

// The row's look across, and the sign and the words in the middle.
void Bin::paint(Canvas& onto) const {
    onto.fill(Area{{0, 0}, onto.size()}, look());

    const std::string said = std::string{glyph("bin.sign")} + " " + words();
    const int wide = text::width(said, rendering());

    (void)onto.put({std::max((onto.size().wide - wide) / 2, 0), 0}, said, look());
}

}
