#include "tal/card.hpp"

#include <utility>

#include "tal/workspace.hpp"

namespace tal::workspace {

// What opens once something carried waits over it (a row of a view, a card of a strip, "⊞
// Layout") fills from the left a step at a time: `spring_steps` of `spring_step`, 800 ms in all.

// What a drop over what lies under the pointer does: what is carried goes to `where` (a pane, a
// place in one, a bin), in the tone `how` (a place that takes it, or one that takes it away),
// `holding` while that place opens after a wait. Every move of the pointer clears it first
// (`clear_aim`), so only what lies under it now says where.
void Carriage::set_aim(std::string where, Aiming how, bool holding) {
    aim_ = std::move(where);
    aiming_ = how;
    holding_ = holding;
}

// No place under the pointer says where what is carried goes.
void Carriage::clear_aim() {
    aim_.clear();
    aiming_ = Aiming::target;
    holding_ = false;
}

// By the pointer: what is carried (`what`), and where a drop sends it ("2 items → Heat (1995)"),
// with ⧗ while that place opens after a wait.
std::string Carriage::said() const {
    const std::string carried = what();

    if (carried.empty() || aim_.empty()) return carried;

    return carried + " → " + aim_ + (holding_ ? " ⧗" : "");
}

// The class the document adds by the pointer: "target" where a drop puts it somewhere, "remove"
// where it takes it away; none while no place says where.
std::string Carriage::tone() const {
    if (aim_.empty()) return {};

    return aiming_ == Aiming::remove ? "remove" : "target";
}

// Tells the pane that lifted the card that the carrying ended, however it landed
// (`Pane::tell_landed`).
void CardCarried::land(bool taken) {
    (void)taken;

    if (const std::shared_ptr<Pane> held = by.lock()) held->tell_landed();
}

// The card as its strip shows it, its sign before the title of a card of the program; nothing once
// the card is gone.
std::string CardCarried::what() const {
    const std::shared_ptr<Card> held = card.lock();

    if (held == nullptr) return {};

    return held->programmed() ? std::string{held->sign()} + " " + held->title() : held->title();
}

}
