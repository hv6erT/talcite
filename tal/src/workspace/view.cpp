#include "tal/card.hpp"

#include <utility>

namespace tal::workspace {

// A view of `card` for one pane, in the class "view"; the card lives at least as long as the view.
View::View(std::shared_ptr<Card> card) : card_(std::move(card)) { add_class("view"); }

// The list the view scrolls, whose bar the pane draws on its edge; none by default.
List* View::scroller() const { return nullptr; }

// Where the rows of the list the view scrolls stand on the screen, along which the pane draws its
// bar; none by default.
std::optional<Area> View::scrolled_rows() const { return std::nullopt; }

// Whether the view takes `load`, carried over it at `screen`, where it would go, and the row of its
// own that would take it, if one does, which opens after 800 ms when it `opens`; nothing by
// default.
Welcome View::welcome(const Carried& load, Spot screen) const {
    (void)load;
    (void)screen;

    return Welcome{};
}

// Takes `load`, dropped on the view at `screen` with `mods` held; only what `welcome` takes comes.
void View::receive(const Carried& load, Spot screen, Mods mods) {
    (void)load;
    (void)screen;
    (void)mods;
}

// Lights `row` as the one what is carried would go into, or none; a view without rows does nothing.
void View::aim(std::optional<std::size_t> row) { (void)row; }

// The row lit so, or none.
std::optional<std::size_t> View::aimed() const { return std::nullopt; }

// Which way the list moves under something carried at `screen`: down (true), up, or none.
std::optional<bool> View::leaning_at(Spot screen) const {
    (void)screen;

    return std::nullopt;
}

// How much of the wait over the row lit has passed, 0 to 1.
void View::set_spring(double done) { (void)done; }

// Opens `row`, over which something carried waited to the end.
void View::open(std::size_t row) { (void)row; }

}
