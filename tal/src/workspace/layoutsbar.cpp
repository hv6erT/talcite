#include "tal/layouts.hpp"

#include <memory>
#include <string>
#include <utility>

#include "tal/surface.hpp"
#include "tal/text.hpp"

namespace tal::workspace {

namespace {

// The words of "⊞ Layout", a space on each side.
std::string layout_said(const Words& words) { return " ⊞ " + words.layout() + " "; }

}

// The bar over the panes, in the class "top": "⊞ Layout" (the part "layout") a cell from its right
// end, after its key (`show_shortcut`, in the part "key"), which a click on either asks for
// (`LayoutAsked`). A card carried over "⊞ Layout" is taken there, the words by the pointer saying
// the layouts; held over it for 800 ms, filling from the left meanwhile (the part "spring"), or
// dropped on it, it asks for the window of the layouts with it (`LayoutAsked`, once while it is
// carried, `set_carrying`), to be put in a pane of the layout picked.
LayoutsBar::LayoutsBar(std::shared_ptr<const Words> words) : words_(std::move(words)) {
    set_classes({"top"});

    hooks_.add(on<MouseEvent>([this](MouseEvent& what) {
        if (what.press != Press::click || what.button != MouseButton::left) return;

        const std::optional<Spot> here = local(what.screen);

        if (!here || !inside(layout_span(), here->x)) return;

        what.take();

        LayoutAsked asked;

        notify(asked);
    }));

    hooks_.add(on<DragOver>([this](DragOver& what) {
        auto* load = dynamic_cast<CardCarried*>(what.carried.get());
        const std::optional<Spot> here = local(what.screen);

        if (load == nullptr || load->card.expired() || !here || !inside(layout_span(), here->x) || offered_) {
            end_spring();

            return;
        }

        what.accept(*this);
        load->set_aim(words_->to_layouts(), Aiming::target, ticks_ > 0);

        if (spring_.waiting()) return;

        Document* in = document();

        if (in == nullptr) return;

        waiting_ = load->card;
        spring_ = in->after(spring_step, [this](Timer& self) { tick(self); });
    }));

    hooks_.add(on<Dropped>([this](Dropped& what) {
        const auto* load = dynamic_cast<const CardCarried*>(what.carried.get());

        end_spring();

        if (load == nullptr || load->card.expired() || offered_) return;

        offered_ = true;

        LayoutAsked asked{load->card};

        notify(asked);
    }));
}

// A step of the wait over "⊞ Layout": it fills further and the words by the pointer say it is
// about to open; after the last step it asks for the window of the layouts with the card. The
// card no longer over it (the bar no longer taking it) ends the wait.
void LayoutsBar::tick(Timer& self) {
    const std::shared_ptr<Card> card = waiting_.lock();

    if (card == nullptr || !states().has(State::drag) || offered_) {
        end_spring();

        return;
    }

    if (++ticks_ < spring_steps) {
        repaint();
        self.restart(spring_step);

        if (Document* in = document()) in->follow_shift();

        return;
    }

    end_spring();
    offered_ = true;

    LayoutAsked asked{card};

    notify(asked);
}

// The wait over "⊞ Layout" given up, its filling gone.
void LayoutsBar::end_spring() {
    if (ticks_ > 0) repaint();

    spring_ = Timer{};
    waiting_.reset();
    ticks_ = 0;
}

// Whether a card is carried: each carrying asks for the layouts once at most, and a wait over
// "⊞ Layout" ends with it.
void LayoutsBar::set_carrying(bool on) {
    carrying_ = on;
    offered_ = false;

    if (!on) end_spring();
}

// Shows `key`, the key of the window of the layouts, before "⊞ Layout"; none shows nothing.
void LayoutsBar::show_shortcut(std::optional<Key> key) {
    key_ = key;
    relayout();
}

// The bar in the language spoken now: its words measured again.
void LayoutsBar::reword() { relayout(); }

// As wide as the key and "⊞ Layout" with a cell after them.
Size LayoutsBar::measure(Limits room) const {
    (void)room;

    return Size{text::width(key_said() + layout_said(*words_), rendering()) + 1, 1};
}

// The bar's look across, the key and "⊞ Layout", filled from the left as far as a card waiting over
// it has waited.
void LayoutsBar::paint(Canvas& onto) const {
    onto.fill(Area{{0, 0}, onto.size()}, look());

    const Span layout = layout_span();
    const int x = layout.x + onto.put({layout.x, 0}, key_said(), look("key"));
    const int wide = onto.put({x, 0}, layout_said(*words_), look("layout"));

    if (ticks_ > 0) onto.shade(Area{{x, 0}, {wide * ticks_ / spring_steps, 1}}, look("spring"));
}

// Where the key and "⊞ Layout" stand: a cell from the right end.
LayoutsBar::Span LayoutsBar::layout_span() const {
    const int wide = text::width(key_said() + layout_said(*words_), rendering());

    return Span{area().size.wide - wide - 1, wide};
}

// The key of the window of the layouts as the bars write it ("F9"), or nothing.
std::string LayoutsBar::key_said() const { return key_ ? to_string(*key_) : std::string{}; }

// Whether the column `x` lies in `one`.
bool LayoutsBar::inside(const Span& one, int x) { return x >= one.x && x < one.x + one.wide; }

}
