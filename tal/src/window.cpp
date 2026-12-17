#include "tal/window.hpp"

#include <algorithm>
#include <cstddef>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tal/controls.hpp"
#include "tal/document.hpp"
#include "tal/key.hpp"
#include "tal/model.hpp"
#include "tal/text.hpp"
#include "tal/views.hpp"

#include "lettering.hpp"
#include "tree.hpp"

namespace tal {

using tree::taking;
using tree::under;

// A window titled `named`, in the class "window", and a modal or loose one in the class "dialog"
// too: the sheet gives them their frames and shadows. Its bound actions run on their shortcuts and
// letters, and a modal or loose window closes on Esc; these are default actions, so a node inside
// takes a key first. A loose window holds the keys as a modal one does, but a press of the mouse
// outside it closes it and goes on to what lies beneath (`Document`).
Window::Window(std::string named, Modal modal) : title(*this, Effect::layout, std::move(named)), modal_(modal) {
    set_classes(modal != Modal::no ? std::vector<std::string>{"window", "dialog"} : std::vector<std::string>{"window"});

    hooks_.add(otherwise<KeyEvent>([this](KeyEvent& what) {
        const Key key = what.key;

        for (const std::shared_ptr<Action>& one : bound_)
            if (one->enabled() && one->key() && alike(*one->key(), key)) {
                what.take();
                one->run();

                return;
            }

        const Mods mods = key.mods();

        if (key.letter() != 0 && !mods.ctrl)
            for (const std::shared_ptr<Action>& one : bound_)
                if (one->enabled() && lettering::same(key.letter(), one->letter())) {
                    what.take();
                    one->run();

                    return;
                }

        if (modal_ != Modal::no && key.code() == Code::escape && mods == Mods{}) {
            what.take();
            close();
        }
    }));
}

// Stands the window at `where` in its layers, or, with nothing, at its anchor or in the middle in
// the size of its content.
void Window::set_seat(std::optional<Area> where) {
    if (where == seat_) return;

    seat_ = where;

    relayout();
}

// Stands the window with its corner at `at` in its layers, in the size of its content, moved left
// as far as it must to fit. The `above` rows over `at` belong to the one it opens for, as a field
// over its list: a window that does not fit under them stands over them when it fits there, and
// otherwise moves up as far as it must. With nothing, as `set_seat` says.
void Window::set_anchor(std::optional<Spot> at, int above) {
    above = std::max(above, 0);

    if (at == anchor_ && above == above_) return;

    anchor_ = at;
    above_ = above;

    relayout();
}

// Binds `one` to the window: its shortcut and its letter run it while the focus is inside. Bound
// twice, it still runs once, since the first match takes the key.
void Window::bind(std::shared_ptr<Action> one) {
    if (one == nullptr) throw std::invalid_argument{"tal::Window::bind: no action"};

    bound_.push_back(std::move(one));
}

// Closes the window: its layers take it away and give the focus back, then it hears `Closed`. A
// window outside layers only hears `Closed`.
void Window::close() {
    const std::shared_ptr<Node> kept = shared_from_this();

    if (auto* layers = dynamic_cast<Layers*>(parent())) layers->remove_closing(*this);

    Closed told;

    notify(told);
}

// As large as its content, and wide enough for its title on the frame, between two spaces.
Size Window::measure(Limits room) const {
    Size made = Node::measure(room);

    if (!title->empty() && style().border != Border::none) made.wide = std::max(made.wide, text::width(*title, rendering()) + 2);

    return made;
}

// The title on the top edge of the frame, in the look of the part "title": in the middle between
// two spaces, or, when the sheet's caption is a bar, from the second column of the whole edge laid
// in that look; a window without a frame shows none.
void Window::outline(Canvas& box) const {
    if (title->empty() || style().border == Border::none) return;

    const Look titled = look("title");

    if (style().caption == Caption::bar) {
        for (int x = 0; x < box.size().wide; ++x) (void)box.put({x, 0}, " ", titled);

        (void)box.put({1, 0}, *title, titled);

        return;
    }

    const std::string named = " " + *title + " ";

    (void)box.put({std::max((box.size().wide - text::width(named, rendering())) / 2, 0), 0}, named, titled);
}

// Puts the window in the state `current` (`on`) or out of it: the window on top of its layers is
// current, so that the sheet can tell the window that holds the focus from those under it.
void Window::set_crowned(bool on) { set_state(State::current, on); }

// Empty layers, in the class "layers". A press of the mouse in a window that is not on top raises
// it, before the press goes on to what lies under it.
Layers::Layers() {
    set_classes({"layers"});

    hooks_.add(on<MouseEvent>(
        [this](MouseEvent& what) {
            if (what.press != Press::down) return;

            for (Node* at = &what.target(); at != nullptr; at = at->parent()) {
                if (at->parent() != this) continue;

                auto* window = dynamic_cast<Window*>(at);

                if (window != nullptr && window->modal() == Modal::no) raise(*window);

                return;
            }
        },
        Phase::capture));
}

// Opens `one` on top: a modeless window above the other modeless ones and under every modal one, a
// modal window above everything, confining the focus and the mouse. The focus goes into the window
// once it is laid out, when it is the top one; it comes back where it was when the window closes. A
// window already open somewhere throws std::logic_error, and none std::invalid_argument. The
// window on top is in the state `current`, and only it.
Window& Layers::open(std::shared_ptr<Window> one) {
    if (one == nullptr) throw std::invalid_argument{"tal::Layers::open: no window"};

    if (one->parent() != nullptr) throw std::logic_error{"tal::Layers::open: the window is open already"};

    keep_focus();

    Opened made;

    if (document() != nullptr)
        if (Node* focus = document()->focused()) made.returning = focus->weak_from_this();

    const std::size_t at = one->modal() != Modal::no ? children().size() : modals();
    auto& window = static_cast<Window&>(children().insert(at, std::move(one)));

    made.window = std::static_pointer_cast<Window>(window.shared_from_this());
    made.arranged = window.on<Arranged>([this, &window](Arranged&) {
        Opened* held = record(window);

        if (held == nullptr || held->entered) return;

        held->entered = true;

        if (top() == &window) focus_window(window);
    });

    opened_.push_back(std::move(made));

    if (window.modal() != Modal::no && document() != nullptr) document()->confine(&window);

    crown_top();

    return window;
}

// The window on top, or none.
Window* Layers::top() const {
    if (children().empty()) return nullptr;

    Node* last = nullptr;

    for (Node& one : children()) last = &one;

    return dynamic_cast<Window*>(last);
}

// Where the spot `screen` of the screen lies for the seats and anchors of these layers: counted
// from the corner of their inside, past their border and padding.
Spot Layers::local(Spot screen) const {
    Spot at = area().at;

    for (const Node* above = parent(); above != nullptr; above = above->parent()) at = Spot{at.x + above->area().at.x, at.y + above->area().at.y};

    const int line = style().border == Border::none ? 0 : 1;

    return Spot{screen.x - at.x - line - style().padding.left, screen.y - at.y - line - style().padding.top};
}

// Raises the modeless window `one` above the other modeless ones; under an open modal window it
// stays under it, without the focus. Taken out of the tree and put back, it is laid out anew, and
// the focus goes into it then, as on opening, and the window on top is current. A window that is
// not one of these layers' modeless windows throws std::logic_error.
void Layers::raise(Window& one) {
    if (one.parent() != this || one.modal() != Modal::no) throw std::logic_error{"tal::Layers::raise: not a modeless window of these layers"};

    if (uppermost(Modal::no, nullptr) == &one) return;

    keep_focus();

    const std::shared_ptr<Node> held = children().remove(one);

    if (Opened* made = record(one)) made->entered = false;

    (void)children().insert(modals(), held);
    crown_top();
}

// Raises the modeless window opened after the top one, round the end.
void Layers::raise_next() { raise_neighbour(false); }

// Raises the modeless window opened before the top one, round the start.
void Layers::raise_previous() { raise_neighbour(true); }

// Places every window: a full one over the whole inside, a seated one at its seat (from the
// inside's corner), an anchored one at its anchor in the size of its content, moved back inside
// where it would stick out or over the rows above its anchor (`Window::set_anchor`), the others in
// the middle in the size of their content, no larger than the inside without two columns on each
// side and a row above and below.
void Layers::arrange(Area inside) {
    for (Node& one : children()) {
        auto* window = dynamic_cast<Window*>(&one);

        if (window != nullptr && *window->full) {
            one.place(inside);

            continue;
        }

        if (window != nullptr && window->seat()) {
            const Area seat = *window->seat();

            one.place(Area{{inside.at.x + seat.at.x, inside.at.y + seat.at.y}, seat.size});

            continue;
        }

        if (window != nullptr && window->anchor()) {
            const Spot at = *window->anchor();
            const Size size = one.measured(Limits{{0, 0}, inside.size});
            const int x = std::max(std::min(at.x, inside.size.wide - size.wide), 0);
            const int over = at.y - window->above() - size.high;
            const bool lifted = at.y + size.high > inside.size.high && window->above() > 0 && over >= 0;
            const int y = lifted ? over : std::max(std::min(at.y, inside.size.high - size.high), 0);

            one.place(Area{{inside.at.x + x, inside.at.y + y}, size});

            continue;
        }

        const Size most{std::max(inside.size.wide - 4, 0), std::max(inside.size.high - 2, 0)};
        const Size size = one.measured(Limits{{0, 0}, most});

        one.place(Area{{inside.at.x + (inside.size.wide - size.wide) / 2, inside.at.y + (inside.size.high - size.high) / 2}, size});
    }
}

// Takes away the window `one`, which is closing: the focus is confined to the modal window left on
// top, or freed; a node that asked for the focus meanwhile gets it now, and when none did and the
// focus was in the closing window, it goes back where it was before the window opened (when that
// lies outside the confinement left, it waits there like any request), or else into the window now
// on top, which becomes current.
void Layers::remove_closing(Window& one) {
    const Opened* held = record(one);
    const std::shared_ptr<Node> returning = held != nullptr ? held->returning.lock() : nullptr;

    if (Document* in = document()) {
        const Node* before = in->focused();
        const bool inside = before == nullptr || under(one, *before);

        if (in->confined() == &one) in->confine(uppermost(Modal::yes, &one));

        const Node* after = in->focused();

        if (inside && (after == nullptr || under(one, *after))) {
            if (returning != nullptr && returning->document() == in && !under(one, *returning) && returning->focusable()) {
                returning->focus();
            } else if (Window* next = uppermost(Modal::yes, &one) != nullptr ? uppermost(Modal::yes, &one) : uppermost(Modal::no, &one)) {
                focus_window(*next);
            }
        }
    }

    std::erase_if(opened_, [&one](const Opened& made) { return made.window.lock().get() == &one; });

    const std::shared_ptr<Node> gone = children().remove(one);

    one.set_crowned(false);
    crown_top();
}

// Puts the focus into `one`: where it was when the window last lost it, or on the first node inside
// that takes it.
void Layers::focus_window(Window& one) {
    if (const Opened* held = record(one))
        if (const std::shared_ptr<Node> was = held->kept.lock(); was != nullptr && under(one, *was) && was->focusable()) {
            was->focus();

            return;
        }

    if (Node* first = taking(one)) first->focus();
}

// Makes the window on top current and none of the others (`Window::set_crowned`).
void Layers::crown_top() {
    const Window* above = top();

    for (Node& one : children())
        if (auto* window = dynamic_cast<Window*>(&one)) window->set_crowned(window == above);
}

// Remembers the focus in the window that holds it, for when it comes back on top.
void Layers::keep_focus() {
    if (document() == nullptr || document()->focused() == nullptr) return;

    Node* focus = document()->focused();

    for (Opened& made : opened_)
        if (const std::shared_ptr<Window> window = made.window.lock(); window != nullptr && under(*window, *focus)) made.kept = focus->weak_from_this();
}

// Raises the modeless window opened after (or, `back`, before) the top one, round the end.
void Layers::raise_neighbour(bool back) {
    std::vector<Window*> order;

    for (const Opened& made : opened_)
        if (const std::shared_ptr<Window> window = made.window.lock(); window != nullptr && window->modal() == Modal::no) order.push_back(window.get());

    if (order.size() < 2) return;

    const auto found = std::find(order.begin(), order.end(), uppermost(Modal::no, nullptr));
    const std::size_t at = found == order.end() ? 0 : static_cast<std::size_t>(found - order.begin());
    const std::size_t to = back ? (at + order.size() - 1) % order.size() : (at + 1) % order.size();

    raise(*order[to]);
}

// What is remembered about the open window `one`, or nothing.
Layers::Opened* Layers::record(const Window& one) {
    for (Opened& made : opened_)
        if (made.window.lock().get() == &one) return &made;

    return nullptr;
}

// The topmost window that confines (modal or loose) or does not (modeless), as `modal` says, other
// than `besides`, or none.
Window* Layers::uppermost(Modal modal, const Window* besides) const {
    Window* made = nullptr;

    for (Node& one : children())
        if (auto* window = dynamic_cast<Window*>(&one); window != nullptr && window != besides && (window->modal() == Modal::no) == (modal == Modal::no)) made = window;

    return made;
}

// Where the modal and loose windows begin among the children: after every modeless one.
std::size_t Layers::modals() const {
    std::size_t made = 0;

    for (Node& one : children()) {
        auto* window = dynamic_cast<Window*>(&one);

        if (window != nullptr && window->modal() != Modal::no) break;

        ++made;
    }

    return made;
}

// A modal message titled `named`, in the class "message": the text, wrapped to the room, over the
// answers as buttons in the middle. An answer runs its action and closes the message, unless a
// handler of the action takes the run; Esc closes it without an answer.
Message::Message(std::string named, std::string text, std::vector<std::shared_ptr<Action>> answers)
    : Window(std::move(named), Modal::yes) {
    add_class("message");

    Column& column = children().add<Column>(1);
    Label& said = column.children().add<Label>(std::move(text));

    said.wrap = true;

    if (answers.empty()) return;

    Row& row = column.children().add<Align>(Axis::horizontal, Edge::middle).children().add<Row>(1);

    for (const std::shared_ptr<Action>& one : answers) {
        (void)row.children().add<Button>(one);

        bind(one);

        answered_.add(one->on<Run>([this](Run&) { close(); }));
    }
}

// A form titled `named`, in the class "form": its body, which takes the room the window has to
// spare, over the row of answers in the middle.
Form::Form(std::string named, Modal modal) : Window(std::move(named), modal) {
    add_class("form");

    Column& column = children().add<Column>(1);

    body_ = &column.children().add<Column>();
    body_->set_share(Share{1, 0});
    answers_ = &column.children().add<Align>(Axis::horizontal, Edge::middle).children().add<Row>(1);
}

// Adds the answer `one` as a button in the row of answers, bound to the window.
void Form::answer(std::shared_ptr<Action> one) {
    (void)answers_->children().add<Button>(one);

    bind(std::move(one));
}

namespace {

// How a text answers a query typed in a palette: its letters matched in order (the byte ranges of
// the text they take) and how well, more for letters at the start of a word and for letters right
// after the one matched before.
struct Answer {
    std::vector<Mark> marks;
    int score = 0;
};

// The query's letters found in `text` in order, case aside, each after the one before: right after
// it when the letter stands there, else at the first start of a word where it stands (so that "kd"
// takes the K and the D of "Kopiuj do"), else at the first place where it stands. Spaces in the
// query count for nothing. None when a letter is not found.
[[nodiscard]] std::optional<Answer> answered(std::string_view query, std::string_view text) {
    struct Letter {
        char32_t folded = 0;
        std::size_t from = 0;
        std::size_t upto = 0;
        bool starts = false;
    };

    std::vector<Letter> letters;
    bool after_space = true;

    for (std::size_t at = 0; at < text.size();) {
        const std::size_t from = at;
        const std::optional<char32_t> one = text::decoded(text, at);

        if (!one) {
            after_space = false;

            continue;
        }

        const bool space = *one == U' ' || *one == U'-' || *one == U'_' || *one == U'/' || *one == U'.';

        letters.push_back(Letter{text::folded(*one), from, at, after_space && !space});
        after_space = space;
    }

    Answer made;
    std::size_t next = 0;
    std::optional<std::size_t> last;

    for (std::size_t at = 0; at < query.size();) {
        const std::optional<char32_t> one = text::decoded(query, at);

        if (!one || *one == U' ') continue;

        const char32_t wanted = text::folded(*one);
        std::optional<std::size_t> found;

        for (std::size_t where = next; where < letters.size(); ++where)
            if (letters[where].folded == wanted) {
                if (!found) found = where;

                if (letters[where].starts && (!last || where != *last + 1)) {
                    found = where;

                    break;
                }

                if (last && where == *last + 1) break;
            }

        if (!found) return std::nullopt;

        made.score += letters[*found].starts ? 2 : 0;
        made.score += last && *found == *last + 1 ? 1 : 0;

        if (!made.marks.empty() && made.marks.back().upto == letters[*found].from) {
            made.marks.back().upto = letters[*found].upto;
        } else {
            made.marks.push_back(Mark{letters[*found].from, letters[*found].upto, "key", {}});
        }

        last = found;
        next = *found + 1;
    }

    return made;
}

}

// The rows of a palette: the actions that answer the query, best first, each with its text, the
// letters matched in the part "key", and its shortcut.
class Palette::Rows : public Model {
public:
    // The actions answering, each with its marks, in order.
    void reset(std::vector<std::pair<std::shared_ptr<Action>, std::vector<Mark>>> made) {
        shown_ = std::move(made);
        tell(Changes{Changes::Kind::reset});
    }

    // The action of the row `row`.
    [[nodiscard]] const std::shared_ptr<Action>& action(std::size_t row) const { return shown_[row].first; }

    // How many actions answer.
    [[nodiscard]] std::size_t rows() const override { return shown_.size(); }

    // The text with its marks in the first column, the shortcut in the second.
    [[nodiscard]] Entry entry(std::size_t row, std::size_t column) const override {
        const Action& one = *shown_[row].first;

        if (column == 0) return Entry{one.text(), {}, shown_[row].second, Elide::end, false};

        return Entry{one.key() ? to_string(*one.key()) : std::string{}, {}, {}, Elide::none, false};
    }

private:
    std::vector<std::pair<std::shared_ptr<Action>, std::vector<Mark>>> shown_;
};

// A palette titled `title`, in the class "palette": a field over a table of the enabled actions
// among `actions` that answer what the field holds, their letters in order (spaces aside), case
// aside, best first: more letters at the start of a word, more letters together, then in the order
// given. The arrows and the page keys move in the table while the field keeps the focus; Enter, or
// a double click, closes the palette, empties the field and runs the current action. An action that
// changes or turns on or off sifts them again. Esc, or a press outside (the palette is loose),
// closes it without running anything, and the field keeps what was typed for when it opens again.
Palette::Palette(std::vector<std::shared_ptr<Action>> actions, std::string named)
    : Window(std::move(named), Modal::loose), actions_(std::move(actions)), rows_(std::make_shared<Rows>()) {
    add_class("palette");

    std::erase(actions_, nullptr);

    int keys = 0;

    for (const std::shared_ptr<Action>& one : actions_)
        if (one->key()) keys = std::max(keys, text::width(to_string(*one->key())));

    Column& column = children().add<Column>();

    field_ = &column.children().add<Field>();
    table_ = &column.children().add<Table>(rows_, std::vector<Heading>{Heading{{}, Share{1, 10}, Edge::start}, Heading{{}, Share{0, keys}, Edge::end}});
    table_->heading = false;
    table_->set_share(Share{1, 0});

    heard_.add(field_->on<Changed>([this](Changed& what) {
        if (what.of(field_->text)) sift();
    }));

    heard_.add(table_->on<Picked>([this](Picked& what) {
        what.take();
        choose(what.row);
    }));

    heard_.add(on<KeyEvent>([this](KeyEvent& what) {
        const Code code = what.key.code();
        const std::size_t many = rows_->rows();

        if (what.key.mods() != Mods{}) return;

        if (code == Code::enter) {
            what.take();

            if (many != 0) choose(std::min(*table_->current, many - 1));

            return;
        }

        if (code != Code::up && code != Code::down && code != Code::pageup && code != Code::pagedown) return;

        what.take();

        if (many == 0) return;

        const std::size_t page = std::max<std::size_t>(table_->window(), 1);
        const std::size_t here = std::min(*table_->current, many - 1);

        switch (code) {
            case Code::up: table_->current = here == 0 ? 0 : here - 1; break;
            case Code::down: table_->current = std::min(here + 1, many - 1); break;
            case Code::pageup: table_->current = here > page ? here - page : 0; break;
            default: table_->current = std::min(here + page, many - 1); break;
        }
    }));

    for (const std::shared_ptr<Action>& one : actions_) heard_.add(one->on<Altered>([this](Altered&) { sift(); }));

    sift();
    field_->focus();
}

// As wide as the longest text with the widest shortcut beside it, and at least 40 columns or three
// fifths of the room, whichever is more; as high
// as the field over up to 12 rows of actions, all the actions given counted, so that the window
// keeps its size while they are sifted; no larger than the room.
Size Palette::measure(Limits room) const {
    int texts = 0;
    int keys = 0;

    for (const std::shared_ptr<Action>& one : actions_) {
        texts = std::max(texts, text::width(one->text()));

        if (one->key()) keys = std::max(keys, text::width(to_string(*one->key())));
    }

    const int wide = std::max({texts + 2 + keys, 40, room.most.wide * 3 / 5});
    const int high = 1 + static_cast<int>(std::min<std::size_t>(std::max<std::size_t>(actions_.size(), 1), 12));

    return Size{std::clamp(wide, room.least.wide, std::max(room.most.wide, room.least.wide)), std::clamp(high, room.least.high, std::max(room.most.high, room.least.high))};
}

// The rows again for what the field holds, the first of them current.
void Palette::sift() {
    std::vector<std::pair<Answer, std::size_t>> found;

    for (std::size_t at = 0; at < actions_.size(); ++at) {
        const Action& one = *actions_[at];

        if (!one.enabled() || one.text().empty()) continue;

        if (std::optional<Answer> answer = answered(*field_->text, one.text())) found.emplace_back(std::move(*answer), at);
    }

    std::stable_sort(found.begin(), found.end(), [](const auto& one, const auto& two) { return one.first.score > two.first.score; });

    std::vector<std::pair<std::shared_ptr<Action>, std::vector<Mark>>> made;

    for (auto& [answer, at] : found) made.emplace_back(actions_[at], std::move(answer.marks));

    rows_->reset(std::move(made));
    table_->current = 0;
    table_->set_top(0);
}

// Empties the field, closes the palette and runs the action of the row `row`. The palette may go
// with its closing, so the action is held apart first and the field emptied before.
void Palette::choose(std::size_t row) {
    if (row >= rows_->rows()) return;

    const std::shared_ptr<Action> one = rows_->action(row);

    field_->text = std::string{};
    close();
    one->run();
}

}
