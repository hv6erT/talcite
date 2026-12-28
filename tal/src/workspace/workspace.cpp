#include "tal/workspace.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "tal/document.hpp"
#include "tal/layout.hpp"

#include "tal/layouts.hpp"

namespace tal::workspace {

namespace {

// The rows the workspace keeps at least: with fewer on the screen, the bars over and under it give
// up theirs.
constexpr int roomy = 10;

// The panes under `from` in the order of the tree: a split's children one after another, each
// pane once.
void gather_panes(Node& from, std::vector<Pane*>& into) {
    if (auto* pane = dynamic_cast<Pane*>(&from)) {
        into.push_back(pane);

        return;
    }

    if (dynamic_cast<Split*>(&from) == nullptr) return;

    for (Node& child : from.children()) gather_panes(child, into);
}

// The splits under `from`, each before those inside it.
void gather_splits(Node& from, std::vector<Split*>& into) {
    auto* split = dynamic_cast<Split*>(&from);

    if (split == nullptr) return;

    into.push_back(split);

    for (Node& child : from.children()) gather_splits(child, into);
}

}

// A workspace, in the class "workspace": the panes of a layout over the whole of its room, each
// holding its own cards and showing one of them, in the language of `words`. A press of a mouse
// button in a pane makes it the active one, as a focus moved there by the mouse does; while panes
// are being chosen (`choose`) it chooses the pane instead ("+" on its strip asking for a new card).
// A card carried over a pane is taken by it where a drop changes something: dropped on a gap of its
// strip it goes there, dropped on another pane's view it goes to the end of that pane's cards, the
// words by the pointer naming the pane; a pane its last card leaves stays empty, told as `Emptied`.
// Anything else carried is the program's: a card on a strip that is not shown says whether it takes
// it (`Card::welcome`), and so does the view of the pane (`View::welcome`), a row of its own or the
// whole of it, the row or the pane lit meanwhile and the words by the pointer saying where it goes
// (`Carriage::set_aim`); dropped, it is theirs (`receive`). Such a card, or a row that opens, under
// it for 800 ms, filling meanwhile, opens (`follow_row_spring`, `follow_card_spring`), the words
// saying so; a list under it at its first or last row moves, its pane showing which way
// (`Pane::set_leaning`). A pane's strip picks and closes its cards; "+" on it is told on as
// `CardAsked`, "Open a card" of an empty pane as `OpenAsked`, a card lifted off a strip and landed
// as `CardLifted` and `CardLanded`, and whatever else a card tells as it is (`Told`). A focus that
// waits for a pane to be laid out (`activate`) goes in once the workspace is. The workspace tells
// `Joined` of every card that comes in, and `Shown` whenever which card a pane shows, the active
// pane, the cards or the choice change.
Workspace::Workspace(std::shared_ptr<const Words> words) : words_(std::move(words)) {
    set_classes({"workspace"});
    set_share(Share{1, roomy});

    hooks_.add(on<MouseEvent>(
        [this](MouseEvent& what) {
            if (what.press != Press::down) return;

            for (Node* at = &what.target(); at != nullptr && at != this; at = at->parent())
                if (auto* pane = dynamic_cast<Pane*>(at)) {
                    if (choice_ != nullptr) {
                        what.take();
                        (void)choose_pane(*pane, pane->adding_at(what.screen));

                        return;
                    }

                    active_ = pane->weak_from_this();
                    touch(*pane);
                    light(pane);
                    tell_shown();

                    return;
                }
        },
        Phase::capture));

    hooks_.add(on<Arranged>([this](Arranged&) {
        const std::shared_ptr<Node> waiting = focusing_.lock();

        focusing_.reset();

        if (auto* pane = dynamic_cast<Pane*>(waiting.get()); pane != nullptr && active() == pane) pane->focus_in();
    }));

    hooks_.add(on<DragOver>([this](DragOver& what) { take_over(what); }));
}

// Something is carried over the workspace: the pane under it, if any, says whether it takes it and
// where (see the constructor), and every other pane lights nothing.
void Workspace::take_over(DragOver& what) {
    over_ = what.screen;

    auto* load = dynamic_cast<Carriage*>(what.carried.get());

    if (load != nullptr) load->clear_aim();

    Pane* pane = nullptr;

    for (Node* at = &what.target(); at != nullptr && at != this; at = at->parent())
        if ((pane = dynamic_cast<Pane*>(at)) != nullptr) break;

    std::optional<Pane::Aim> aim;
    std::optional<std::size_t> waited;
    Welcome told;

    if (const auto* carried = dynamic_cast<const CardCarried*>(what.carried.get()); pane != nullptr && carried != nullptr) {
        if (const std::shared_ptr<Card> card = carried->card.lock()) {
            aim = pane->aim_at(what.screen, *card);
            told.taken = aim ? aim->slot.has_value() : pane_of(*card) != pane;
            told.where = words_->to_pane(pane->number());
        }
    } else if (pane != nullptr && what.carried != nullptr) {
        if (const std::optional<std::size_t> card = hidden_at(*pane, what.screen)) {
            told = pane->cards()[*card]->welcome(*what.carried);
            told.row.reset();

            if (told.taken) waited = card;
        }

        if (!told.taken && pane->view() != nullptr) told = pane->view()->welcome(*what.carried, what.screen);
    }

    const std::optional<std::size_t> row = told.taken ? told.row : std::nullopt;
    const bool whole = told.taken && !row && !waited && dynamic_cast<const CardCarried*>(what.carried.get()) == nullptr;

    if (waited) follow_card_spring(*pane, *waited);
    else if (row && told.opens) follow_row_spring(*pane, *row);
    else end_spring();

    if (load != nullptr && told.taken) load->set_aim(told.where, told.how, spring_ && spring_->ticks > 0);

    for (Pane* one : panes()) {
        const bool here = one == pane;

        one->set_receiving(here && whole);
        one->aim(here ? aim : std::nullopt);

        if (one->view() != nullptr) one->view()->aim(here ? row : std::nullopt);

        one->set_leaning(here && one->view() != nullptr ? one->view()->leaning_at(what.screen) : std::nullopt);
    }

    if (told.taken) what.accept(pane->taker());
}

// Holds `decks` in panes laid out as the layout called `layout` says, one deck a pane, and the
// splits in `parts` when they fit. A layout of another name, a count of decks other than its
// panes', throws std::invalid_argument; a deck without cards leaves its pane empty. The first pane
// becomes the active one.
void Workspace::hold(std::vector<Deck> decks, std::string_view layout, std::vector<double> parts) {
    const Layout* found = layout_of(layout);

    if (found == nullptr) throw std::invalid_argument{"workspace::Workspace::hold: no layout \"" + std::string{layout} + "\""};

    if (decks.size() != panes_of(found->shape)) throw std::invalid_argument{"workspace::Workspace::hold: not a deck a pane"};

    choice_.reset();

    std::vector<std::shared_ptr<Pane>> made;

    for (Deck& one : decks) {
        auto pane = std::make_shared<Pane>(words_);

        pane->hold(std::move(one));
        made.push_back(std::move(pane));
    }

    active_ = made.front()->weak_from_this();
    place(std::move(made), found->id, parts);

    for (Card* one : cards()) join(*one);

    light(active());
    renumber();
    tell_shown();
}

// Every card, pane after pane, each pane's in order.
std::vector<Card*> Workspace::cards() const {
    std::vector<Card*> made;

    for (const Pane* pane : panes())
        for (const std::shared_ptr<Card>& one : pane->cards()) made.push_back(one.get());

    return made;
}

// Puts `card` at the end of the cards of `into` and gives it, shown there, the pane made active.
Card& Workspace::add(std::shared_ptr<Card> card, Pane& into) {
    Card& made = *card;

    into.put(std::move(card), into.cards().size());
    join(made);
    into.show(made);
    activate(into);
    point_arrows();

    return made;
}

// Tells that `card` came in (`Joined`), before its pane shows it by a command.
void Workspace::join(Card& card) {
    Joined told_on{card};

    notify(told_on);
}

// Closes `card`: its pane shows the card before it (after it, for the first), or nothing when it
// was the pane's only one (`take_out`). A busy card (`Card::busy`) stays, told on as `CloseHeld`,
// unless `anyway`. False for a card in no pane, and for one that stays.
bool Workspace::close(Card& card, bool anyway) {
    Pane* pane = pane_of(card);

    if (pane == nullptr) return false;

    if (card.busy() && !anyway) {
        CloseHeld told_on{card};

        notify(told_on);

        return false;
    }

    (void)take_out(*pane, card);

    if (pane == active()) activate(*pane);

    point_arrows();
    tell_shown();

    return true;
}

// Puts `made` in the place of `card` among the cards of its pane, just before it, and lets `card`
// go: the pane shows `made` when it showed `card` (`Pane::take`). The active pane stays as it is.
// False for a card in no pane.
bool Workspace::replace(Card& card, std::shared_ptr<Card> made) {
    Pane* pane = pane_of(card);

    if (pane == nullptr || made == nullptr) return false;

    Card& fresh = *made;

    pane->put(std::move(made), *pane->place_of(card));
    (void)pane->take(card);
    join(fresh);
    point_arrows();
    tell_shown();

    return true;
}

// Moves `card` into the gap `slot` of the cards of `into` (0 before the first, the count after the
// last; none after the last) and shows it there, the pane made active; the pane it leaves may stay
// empty (`take_out`). Within its own pane it changes places only, the pane showing what it showed.
// A card in no pane, and a gap where it stands already, do nothing, and false says so.
bool Workspace::move(Card& card, Pane& into, std::optional<std::size_t> slot) {
    Pane* from = pane_of(card);

    if (from == nullptr) return false;

    const std::size_t at = *from->place_of(card);
    const std::size_t gap = std::min(slot.value_or(into.cards().size()), into.cards().size());

    if (from == &into) {
        if (gap == at || gap == at + 1) return false;

        Card* was = into.card();
        std::shared_ptr<Card> held = into.take(card);

        if (held == nullptr) return false;

        into.put(std::move(held), gap > at ? gap - 1 : gap);
        into.show(*was);
        tell_shown();

        return true;
    }

    std::shared_ptr<Card> held = take_out(*from, card);

    into.put(std::move(held), gap);
    into.show(card);
    activate(into);
    point_arrows();

    return true;
}

// Shows `card` in its pane, which becomes active.
void Workspace::pick(Card& card) {
    Pane* pane = pane_of(card);

    if (pane == nullptr) return;

    pane->show(card);
    activate(*pane);
    point_arrows();
}

// Shows in the active pane the card after its shown one (before it, when `back`), round the ends.
void Workspace::cycle(bool back) {
    Pane* pane = active();

    if (pane == nullptr || pane->card() == nullptr) return;

    const std::size_t many = pane->cards().size();
    const std::size_t at = *pane->place_of(*pane->card());

    pane->show(*pane->cards()[back ? (at + many - 1) % many : (at + 1) % many]);
    activate(*pane);
    point_arrows();
}

// Lays the panes out as the layout called `layout` says (another name does nothing), its cell
// `chosen` picked by the person (see `seated`): the panes there were keep their cards and sit in
// their cells in order; a new pane is empty; the cards of the panes past the layout's join the
// chosen cell's pane, after its own. The active pane stays active while it stays; when it goes,
// the pane its cards joined is, showing the card it showed.
void Workspace::lay(std::string_view layout, std::optional<std::size_t> chosen) {
    const Layout* found = layout_of(layout);

    if (found == nullptr || panes().empty()) return;

    const std::vector<Pane*> old = panes();
    Pane* was = active();
    Card* showing = was != nullptr ? was->card() : nullptr;
    const std::vector<Seat> seats = seated(old.size(), panes_of(found->shape), chosen);
    std::vector<std::shared_ptr<Pane>> made;
    Pane* taking = nullptr;

    for (const Seat& seat : seats) {
        if (!seat.pane) {
            auto pane = std::make_shared<Pane>(words_);

            pane->hold(Deck{});
            made.push_back(std::move(pane));

            continue;
        }

        made.push_back(std::static_pointer_cast<Pane>(old[*seat.pane]->shared_from_this()));

        for (const std::size_t one : seat.joined) {
            const std::vector<std::shared_ptr<Card>> going = old[one]->cards();

            taking = made.back().get();

            for (const std::shared_ptr<Card>& card : going) taking->put(card, taking->cards().size());
        }
    }

    const bool stays = std::find_if(made.begin(), made.end(), [was](const std::shared_ptr<Pane>& one) { return one.get() == was; }) != made.end();

    for (Pane* one : old) (void)one->parent()->children().remove(*one);

    place(std::move(made), found->id, {});
    renumber();

    if (!stays && taking != nullptr && showing != nullptr) taking->show(*showing);

    Pane* lit = stays || taking == nullptr ? was : taking;

    if (lit == nullptr && !panes().empty()) lit = panes().front();

    if (lit != nullptr) activate(*lit);

    point_arrows();
}

// Every pane in the language spoken now (`Pane::reword`); when the focus was in the active pane,
// it goes into the pane's new view.
void Workspace::reword() {
    const Document* in = document();
    Pane* now = active();
    bool held = false;

    for (const Node* at = in != nullptr ? in->focused() : nullptr; at != nullptr && !held; at = at->parent()) held = at == now;

    for (Pane* pane : panes()) pane->reword();

    if (held) activate(*now);
}

// The panes in the order of the tree: what their numbers count.
std::vector<Pane*> Workspace::panes() const {
    std::vector<Pane*> made;

    for (Node& child : children()) gather_panes(child, made);

    return made;
}

// The pane the commands act on: the one last made active (by a command, or by a press of the mouse
// in it), or else the one holding the focus, or else the first.
Pane* Workspace::active() const {
    const std::vector<Pane*> all = panes();

    if (all.empty()) return nullptr;

    const std::shared_ptr<Node> held = active_.lock();

    if (const auto found = std::find(all.begin(), all.end(), dynamic_cast<Pane*>(held.get())); found != all.end()) return *found;

    if (const Document* in = document(); in != nullptr && in->focused() != nullptr)
        for (const Node* at = in->focused(); at != nullptr; at = at->parent())
            if (const auto found = std::find(all.begin(), all.end(), dynamic_cast<const Pane*>(at)); found != all.end()) return *found;

    return all.front();
}

// Makes `pane` the active one, shown so, with the focus in its view (or on "Open a card", when it
// has no card); a pane or a view just placed in the tree takes no focus until it is laid out, so
// the focus waits for that then. A focus left on "Open a card" of a pane that has just got a card
// is not in its view, and waits too.
void Workspace::activate(Pane& pane) {
    active_ = pane.weak_from_this();
    touch(pane);
    focusing_.reset();
    light(&pane);
    tell_shown();
    pane.focus_in();

    const Document* in = document();
    const Node* goal = pane.view() != nullptr ? static_cast<const Node*>(pane.view()) : &pane;

    for (const Node* at = in != nullptr ? in->focused() : nullptr; at != nullptr; at = at->parent())
        if (at == goal) return;

    focusing_ = pane.weak_from_this();
}

// Makes the pane numbered `number` (from 1) active; false for a number no pane has.
bool Workspace::focus(std::size_t number) {
    const std::vector<Pane*> all = panes();

    if (number == 0 || number > all.size()) return false;

    activate(*all[number - 1]);

    return true;
}

// Makes active the pane next to the active one on the side `side`: of the panes wholly beyond its
// edge there and beside it along that edge, the nearest, then the one sharing more of the edge,
// then the one whose middle lies nearer. False when there is none.
bool Workspace::focus(Side side) {
    Pane* from = active();

    if (from == nullptr) return false;

    const Area here = located(*from);
    Pane* best = nullptr;
    long long best_gap = std::numeric_limits<long long>::max();
    long long best_shared = -1;
    long long best_off = std::numeric_limits<long long>::max();

    for (Pane* one : panes()) {
        if (one == from) continue;

        const Area there = located(*one);
        const bool across = side == Side::left || side == Side::right;
        long long gap = 0;

        switch (side) {
            case Side::right: gap = there.at.x - (here.at.x + here.size.wide); break;
            case Side::left: gap = here.at.x - (there.at.x + there.size.wide); break;
            case Side::down: gap = there.at.y - (here.at.y + here.size.high); break;
            case Side::up: gap = here.at.y - (there.at.y + there.size.high); break;
        }

        if (gap < 0) continue;

        const long long from_low = across ? here.at.y : here.at.x;
        const long long from_high = from_low + (across ? here.size.high : here.size.wide);
        const long long low = across ? there.at.y : there.at.x;
        const long long high = low + (across ? there.size.high : there.size.wide);
        const long long shared = std::min(from_high, high) - std::max(from_low, low);

        if (shared <= 0) continue;

        const long long off = std::llabs((low + high) - (from_low + from_high));

        if (gap < best_gap || (gap == best_gap && (shared > best_shared || (shared == best_shared && off < best_off)))) {
            best = one;
            best_gap = gap;
            best_shared = shared;
            best_off = off;
        }
    }

    if (best == nullptr) return false;

    activate(*best);

    return true;
}

// Makes active the pane after the active one in order (before it, when `back`), round the ends.
void Workspace::activate_next(bool back) {
    const std::vector<Pane*> all = panes();
    Pane* from = active();

    if (all.empty() || from == nullptr) return;

    const auto at = static_cast<std::size_t>(std::find(all.begin(), all.end(), from) - all.begin());
    const std::size_t many = all.size();

    activate(*all[back ? (at + many - 1) % many : (at + 1) % many]);
}

// The panes, those active lately first (the latest first), then the others in order.
std::vector<Pane*> Workspace::recent() const {
    const std::vector<Pane*> all = panes();
    std::vector<Pane*> made;

    for (const std::weak_ptr<Node>& one : recent_)
        if (auto* pane = dynamic_cast<Pane*>(one.lock().get()); pane != nullptr && std::find(all.begin(), all.end(), pane) != all.end()) made.push_back(pane);

    for (Pane* one : all)
        if (std::find(made.begin(), made.end(), one) == made.end()) made.push_back(one);

    return made;
}

// The pane holding `one`, or none.
Pane* Workspace::pane_of(const Card& one) const {
    for (Pane* pane : panes())
        if (pane->place_of(one)) return pane;

    return nullptr;
}

// Points every card that points at another (`Card::pointed`: one that follows a folder card, a tree
// that leads one) at the number of the pane holding that one, and at nothing when no pane does.
void Workspace::point_arrows() {
    for (Card* one : cards()) {
        const Card* to = one->pointed();
        const Pane* pane = to != nullptr ? pane_of(*to) : nullptr;

        one->set_arrow(pane != nullptr ? std::optional<std::size_t>{pane->number()} : std::nullopt);
    }
}

// What choosing `pane` does with the card: it moves there, or is there already.
Target CardChoice::offered(const Pane& pane, bool active) const {
    (void)active;

    const std::shared_ptr<Card> card = card_.lock();
    const bool own = card != nullptr && pane.place_of(*card);

    return Target{own ? words_->already_here() : words_->move_here(), own};
}

// Begins the choice `one` of a pane: every pane is veiled with what choosing it does
// (`Choice::offered`), until a pane is chosen (`choose_pane`) or the choice is given up
// (`give_up_choice`).
void Workspace::choose(std::shared_ptr<const Choice> one) {
    choice_ = std::move(one);
    veil();
    tell_shown();
}

// Ends the choice under way with `pane` chosen (`anew` when "+" on its strip was: a new card there
// in any case): the card it moves (`Choice::moving`), if any, goes to it, after its cards; then the
// choice is told on (`PaneChosen`). False when no choice is under way.
bool Workspace::choose_pane(Pane& pane, bool anew) {
    if (choice_ == nullptr) return false;

    PaneChosen told_on{choice_, pane, anew};

    give_up_choice();

    if (const std::shared_ptr<Card> card = told_on.choice->moving()) (void)move(*card, pane, std::nullopt);

    notify(told_on);

    return true;
}

// Ends the choice under way with nothing chosen.
void Workspace::give_up_choice() {
    if (choice_ == nullptr) return;

    choice_.reset();
    veil();
    tell_shown();
}

// The workspace as the layout keeps it: its version (`layout_version`), the layout, pane after pane
// its lasting cards' records (not those that cannot come back, `Card::lasting`) and the place among
// them of the card it shows (the first when that one does not last), the number of the active pane,
// and the parts of the splits, each split's after those of the split holding it.
json::Value Workspace::saved() const {
    json::Value made = json::Value::object();
    json::Value decks = json::Value::array();
    json::Value parts = json::Value::array();
    const std::vector<Pane*> all = panes();
    const auto at = std::find(all.begin(), all.end(), active());

    for (const Pane* pane : all) {
        json::Value deck = json::Value::object();
        json::Value records = json::Value::array();

        std::int64_t shown = 0;

        for (const std::shared_ptr<Card>& one : pane->cards()) {
            if (!one->lasting()) continue;

            if (one.get() == pane->card()) shown = static_cast<std::int64_t>(records.size());

            records.push(one->saved());
        }

        deck.put("cards", std::move(records));
        deck.put("shown", shown);
        decks.push(std::move(deck));
    }

    std::vector<Split*> found;

    for (Node& child : children()) gather_splits(child, found);

    for (Split* split : found)
        for (const Node& child : split->children()) parts.push(split->part(child));

    made.put("version", layout_version);
    made.put("layout", layout_);
    made.put("panes", std::move(decks));
    made.put("active", static_cast<std::int64_t>(at == all.end() ? 1 : at - all.begin() + 1));
    made.put("parts", std::move(parts));

    return made;
}

// Holds `panes` laid out as the layout called `layout` (which there is) says, in place of what it
// held, listening to what is dropped on each; `parts` gives the parts of the splits, in the order
// `saved` keeps them, when there are as many as the splits have children.
void Workspace::place(std::vector<std::shared_ptr<Pane>> panes, const std::string& layout, const std::vector<double>& parts) {
    for (const std::shared_ptr<Pane>& one : panes) one->set_hints(hints_);

    const Layout& found = *layout_of(layout);
    std::vector<std::shared_ptr<Node>> nodes(panes.begin(), panes.end());

    heard_.clear();
    children().clear();
    (void)children().add(built(found.shape, nodes));
    layout_ = layout;

    std::vector<Split*> held;

    for (Node& child : children()) gather_splits(child, held);

    std::size_t many = 0;

    for (Split* split : held) many += split->children().size();

    if (many == parts.size()) {
        std::size_t next = 0;

        for (Split* split : held)
            for (Node& child : split->children()) {
                const double part = parts[next++];

                split->set_part(child, part > 0 ? part : 1);
            }
    }

    for (const std::shared_ptr<Pane>& one : panes) listen_to(*one);
}

// Listens to `pane`: what is dropped on it, its strip picking, closing, lifting and landing cards,
// asking for the menu of one, for a new one and, empty, for its first (told on as `CardMenuAsked`,
// `CardAsked` and `OpenAsked`), and whatever its cards tell (`Told`), told on as it is, but that
// one is to close, which the workspace does itself.
void Workspace::listen_to(Pane& pane) {
    Hooks& hooks = heard_[&pane];

    hooks.add(pane.on<Dropped>([this, &pane](Dropped& what) { take_drop(pane, what); }));
    hooks.add(pane.on<CardPicked>([this](CardPicked& what) { pick(what.card); }));
    hooks.add(pane.on<CloseAsked>([this](CloseAsked& what) { (void)close(what.card); }));
    hooks.add(pane.on<CardLifted>([this](CardLifted& what) { lift(what.card); }));
    hooks.add(pane.on<CardLanded>([this](CardLanded&) { land(); }));
    hooks.add(pane.on<CardMenuAsked>([this](CardMenuAsked& what) { notify(what); }));
    hooks.add(pane.on<CardAsked>([this](CardAsked& what) { notify(what); }));
    hooks.add(pane.on<OpenAsked>([this](OpenAsked& what) { notify(what); }));
    hooks.add(pane.on<Told>([this](Told& what) {
        if (dynamic_cast<const CloseAsked*>(&what.event) == nullptr) notify(what.event);
    }));
}

// Numbers the panes in order and points the cards that follow others at their panes.
void Workspace::renumber() {
    const std::vector<Pane*> all = panes();

    for (std::size_t at = 0; at < all.size(); ++at) all[at]->set_number(at + 1);

    point_arrows();
}

// What was dropped on `onto`: a card carried to its strip goes into the gap aimed at; one carried
// to its view goes to the end of its cards, unless it is the pane's own. Anything else goes to the
// card not shown it fell on on the strip when that takes it, else to the view when it takes it
// still where it was lit: by the row it fell on, or by the whole of it.
void Workspace::take_drop(Pane& onto, const Dropped& what) {
    const bool receiving = onto.receiving();
    const std::optional<Pane::Aim> aim = onto.aimed();

    onto.set_receiving(false);
    onto.aim(std::nullopt);

    if (const auto* carried = dynamic_cast<const CardCarried*>(what.carried.get())) {
        const std::shared_ptr<Card> card = carried->card.lock();

        if (card == nullptr) return;

        if (aim) {
            if (aim->slot) (void)move(*card, onto, aim->slot);
        } else if (pane_of(*card) != &onto) {
            (void)move(*card, onto, std::nullopt);
        }

        return;
    }

    if (what.carried == nullptr) return;

    if (const std::optional<std::size_t> card = hidden_at(onto, over_); card && onto.cards()[*card]->welcome(*what.carried).taken) {
        onto.cards()[*card]->receive(*what.carried, over_, what.mods);

        return;
    }

    View* view = onto.view();

    if (view == nullptr) return;

    const Welcome told = view->welcome(*what.carried, over_);

    if (told.taken && (told.row ? view->aimed() == told.row : receiving)) view->receive(*what.carried, over_, what.mods);
}

// A card lifted off its pane's strip: the panes are chosen meanwhile (a pane chosen by the keys
// takes the card at the end of its own), and its pane shows it carried; told on as `CardLifted`.
void Workspace::lift(Card& card) {
    choose(std::make_shared<CardChoice>(words_, card.weak_from_this(), true));

    if (Pane* pane = pane_of(card)) pane->set_holding(&card);

    CardLifted told_on{card};

    notify(told_on);
}

// The card carried landed, or was given up: the choice ends, and no pane holds or aims anymore;
// told on as `CardLanded`.
void Workspace::land() {
    for (Pane* one : panes()) one->set_holding(nullptr);

    clear_aims();
    give_up_choice();

    CardLanded told_on;

    notify(told_on);
}

// What is carried is over something besides the panes, or landed: no pane takes it or aims a card,
// no row of a view is lit, no wait goes on.
void Workspace::clear_aims() {
    end_spring();

    for (Pane* one : panes()) {
        one->set_receiving(false);
        one->aim(std::nullopt);
        one->set_leaning(std::nullopt);

        if (one->view() != nullptr) one->view()->aim(std::nullopt);
    }
}

// The lines an empty pane shows under "Open a card", for every pane now and later.
void Workspace::set_hints(std::vector<std::string> lines) {
    hints_ = std::move(lines);

    for (Pane* one : panes()) one->set_hints(hints_);
}

// The card on the strip of `pane` under `screen`, a spot of the screen, when it is not the one
// shown; none elsewhere.
std::optional<std::size_t> Workspace::hidden_at(const Pane& pane, Spot screen) {
    const std::optional<std::size_t> card = pane.card_at(screen);

    return card != shown_place(pane) ? card : std::nullopt;
}

// Where the card `pane` shows stands on its strip; none for a pane without cards.
std::optional<std::size_t> Workspace::shown_place(const Pane& pane) {
    const Card* shown = pane.card();

    return shown != nullptr ? pane.place_of(*shown) : std::nullopt;
}

// Something is carried over the row `row` of the view of `pane`, which opens: a wait over the same
// row goes on, one over another row begins, its row filling from the left a tenth of the way every
// 100 ms (`tick`).
void Workspace::follow_row_spring(Pane& pane, std::size_t row) {
    if (spring_ && !spring_->card && spring_->pane.lock().get() == &pane && spring_->row == row) return;

    begin_spring(pane);

    if (spring_) spring_->row = row;
}

// Something is carried over the card `card` on the strip of `pane`, one not shown that takes it: a
// wait over the same card goes on, one over another begins, the card filling from the left as a row
// does (`tick`), and once it ends the pane shows it.
void Workspace::follow_card_spring(Pane& pane, std::size_t card) {
    if (spring_ && spring_->card == card && spring_->pane.lock().get() == &pane) return;

    begin_spring(pane);

    if (spring_) spring_->card = card;
}

// A wait over something of `pane` begins, the one there was given up; none without a document to
// time it.
void Workspace::begin_spring(Pane& pane) {
    end_spring();

    Document* in = document();

    if (in == nullptr) return;

    spring_.emplace();
    spring_->pane = pane.weak_from_this();
    spring_->timer = in->after(spring_step, [this](Timer& self) { tick(self); });
}

// The wait given up: a card filling on a strip is filled no more.
void Workspace::end_spring() {
    if (spring_ && spring_->card)
        if (auto* pane = dynamic_cast<Pane*>(spring_->pane.lock().get())) pane->set_spring(std::nullopt);

    spring_.reset();
}

// A step of the wait: the row or the card fills further, and the words by the pointer say it is
// about to open (`tal::Document::follow_shift` tells the load where it is again); after the last
// step the view opens the row (`View::open`), or the pane shows the card, and what is carried is
// over what lies there then. A row or a card no longer under the load ends the wait.
void Workspace::tick(Timer& self) {
    const std::shared_ptr<Node> held = spring_ ? spring_->pane.lock() : nullptr;
    auto* pane = dynamic_cast<Pane*>(held.get());
    View* view = pane != nullptr ? pane->view() : nullptr;
    const bool card = spring_ && spring_->card;

    if (pane == nullptr || (card && *spring_->card >= pane->cards().size()) || (!card && (view == nullptr || view->aimed() != spring_->row))) {
        end_spring();

        return;
    }

    if (++spring_->ticks < spring_steps) {
        const double done = static_cast<double>(spring_->ticks) / spring_steps;

        if (card) pane->set_spring(Pane::Spring{*spring_->card, done});
        else view->set_spring(done);

        self.restart(spring_step);

        if (Document* in = document()) in->follow_shift();

        return;
    }

    if (card) {
        Card& shown = *pane->cards()[*spring_->card];

        end_spring();
        pane->show(shown);
        point_arrows();
    } else {
        const std::size_t row = spring_->row;

        end_spring();
        view->open(row);
    }

    if (Document* in = document()) in->follow_shift();
}

// Takes `card` out of `pane` and gives it; when that leaves the pane empty, it is told (`Emptied`).
std::shared_ptr<Card> Workspace::take_out(Pane& pane, Card& card) {
    std::shared_ptr<Card> made = pane.take(card);

    if (made != nullptr && pane.cards().empty()) {
        Emptied told_on{pane, *made};

        notify(told_on);
    }

    return made;
}

// Shows `pane` as the active one and every other pane as not. Where the room is too short for the
// panes side by side, the others give up their place to it: in every split, the children not
// holding it yield (`tal::Share::yields`).
void Workspace::light(const Pane* pane) {
    for (Pane* one : panes()) one->set_active(one == pane);

    std::vector<Split*> held;

    for (Node& child : children()) gather_splits(child, held);

    for (Split* split : held)
        for (Node& one : split->children()) {
            bool holds = false;

            for (const Node* at = pane; at != nullptr && !holds; at = at->parent()) holds = at == &one;

            one.set_share(Share{1, 0, holds ? 0 : 1});
        }
}

// Puts `pane` first among the panes active lately.
void Workspace::touch(Pane& pane) {
    std::erase_if(recent_, [&pane](const std::weak_ptr<Node>& one) {
        const std::shared_ptr<Node> held = one.lock();

        return held == nullptr || held.get() == &pane;
    });

    recent_.insert(recent_.begin(), pane.weak_from_this());
}

// Where `one` stands, counted from the workspace's corner.
Area Workspace::located(const Node& one) const {
    Area made = one.area();

    for (const Node* at = one.parent(); at != nullptr && at != this; at = at->parent())
        made.at = Spot{made.at.x + at->area().at.x, made.at.y + at->area().at.y};

    return made;
}

// The veils of the choice under way on the panes, or none.
void Workspace::veil() {
    const Pane* now = active();

    for (Pane* pane : panes()) pane->set_target(choice_ != nullptr ? std::optional<Target>{choice_->offered(*pane, pane == now)} : std::nullopt);
}

// Tells `Shown`.
void Workspace::tell_shown() {
    Shown made;

    notify(made);
}

}
