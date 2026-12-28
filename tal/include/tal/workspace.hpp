#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tal/action.hpp"
#include "tal/card.hpp"
#include "tal/controls.hpp"
#include "tal/event.hpp"
#include "tal/geometry.hpp"
#include "tal/json.hpp"
#include "tal/layouts.hpp"
#include "tal/node.hpp"

namespace tal::workspace {

struct Target {
    std::string words;
    bool here = false;
};

struct CardPicked : Event {
    explicit CardPicked(Card& one) : card(one) {}

    Card& card;
};

struct CardAsked : Event {
    explicit CardAsked(Pane& one) : pane(one) {}

    Pane& pane;
};

struct CardLifted : Event {
    explicit CardLifted(Card& one) : card(one) {}

    Card& card;
};

struct CardMenuAsked : Event {
    CardMenuAsked(Card& one, Spot screen) : card(one), at(screen) {}

    Card& card;
    Spot at;
};

struct OpenAsked : Event {
    explicit OpenAsked(Pane& one) : pane(one) {}

    Pane& pane;
};

class Pane : public Node {
public:
    struct Aim {
        std::optional<std::size_t> slot;
        std::optional<Side> edge;

        friend bool operator==(const Aim&, const Aim&) = default;
    };

    struct Spring {
        std::size_t card = 0;
        double done = 0.0;

        friend bool operator==(const Spring&, const Spring&) = default;
    };

    explicit Pane(std::shared_ptr<const Words> words);

    void hold(Deck deck);

    [[nodiscard]] const std::vector<std::shared_ptr<Card>>& cards() const { return cards_; }

    [[nodiscard]] std::optional<std::size_t> place_of(const Card& one) const;

    void put(std::shared_ptr<Card> card, std::size_t at);

    std::shared_ptr<Card> take(const Card& one);

    void show(const Card& one);

    [[nodiscard]] Card* card() const;

    [[nodiscard]] View* view() const { return view_; }

    void focus_in();

    void reword();

    void set_number(std::size_t one);

    [[nodiscard]] std::size_t number() const { return number_; }

    void set_active(bool on);

    void set_target(std::optional<Target> one);

    [[nodiscard]] const std::optional<Target>& target() const { return target_; }

    void set_receiving(bool on);

    void set_note(std::string said);

    [[nodiscard]] const std::string& note() const { return note_; }

    [[nodiscard]] bool receiving() const { return receiving_; }

    void set_leaning(std::optional<bool> down);

    [[nodiscard]] std::optional<bool> leaning() const { return leaning_; }

    void set_spring(std::optional<Spring> one);

    [[nodiscard]] const std::optional<Spring>& spring() const { return spring_; }

    void set_hints(std::vector<std::string> lines);

    void set_holding(const Card* one);

    [[nodiscard]] const Card* holding() const { return holding_; }

    void aim(std::optional<Aim> one);

    [[nodiscard]] const std::optional<Aim>& aimed() const { return aim_; }

    void tell_landed();

    [[nodiscard]] std::optional<Aim> aim_at(Spot screen, const Card& carried) const;

    [[nodiscard]] bool divisible(Side side) const;

    [[nodiscard]] bool adding_at(Spot screen) const;

    [[nodiscard]] std::optional<std::size_t> card_at(Spot screen) const;

    [[nodiscard]] Node& taker();

    [[nodiscard]] std::size_t first() const { return first_; }

protected:
    [[nodiscard]] Size measure(Limits room) const override;

    void arrange(Area inside) override;

    void outline(Canvas& box) const override;

    void paint(Canvas& onto) const override;

private:
    struct Piece {
        enum class Kind { card, earlier, later, add };

        Kind kind = Kind::card;
        std::size_t card = 0;
        int x = 0;
        int wide = 0;
        std::string text;
    };

    struct Fit {
        int start = 0;
        int room = 0;
        int cap = 0;
        bool whole = true;
        std::vector<int> wide;
    };

    struct Hold {
        std::weak_ptr<Card> card;
        Spot at;
    };

    struct Track {
        int y = 0;
        int high = 0;
    };

    class Mark;

    [[nodiscard]] Fit fitted(int wide) const;

    [[nodiscard]] std::size_t last_from(const Fit& fit, std::size_t first) const;

    [[nodiscard]] std::size_t furthest(const Fit& fit) const;

    [[nodiscard]] std::vector<Piece> pieces(int wide) const;

    [[nodiscard]] std::optional<Piece> piece_at(Spot screen) const;

    [[nodiscard]] std::optional<Side> edge_at(Spot here, const Card& carried) const;

    void dress_mark();

    void set_view();

    void listen();

    void scroll(int by);

    void answer_strip(MouseEvent& what);

    [[nodiscard]] std::optional<Track> track() const;

    void answer_bar(MouseEvent& what);

    void follow_list();

    std::shared_ptr<const Words> words_;
    std::vector<std::shared_ptr<Card>> cards_;
    std::size_t shown_ = 0;
    std::size_t first_ = 0;
    bool reveal_ = true;
    View* view_ = nullptr;
    Button* opener_ = nullptr;
    std::shared_ptr<Action> open_;
    Mark* mark_ = nullptr;
    Mark* half_ = nullptr;
    std::size_t number_ = 0;
    std::optional<Target> target_;
    bool receiving_ = false;
    std::string note_;
    std::optional<bool> leaning_;
    std::optional<Spring> spring_;
    std::vector<std::string> hints_;
    int hinted_at_ = 0;
    std::optional<int> grip_;
    Hooks followed_;
    const Card* holding_ = nullptr;
    std::optional<Aim> aim_;
    std::optional<Hold> pressed_;
    std::vector<Hook> heard_;
    Hooks hooks_;
};

struct CloseHeld : Event {
    explicit CloseHeld(Card& one) : card(one) {}

    Card& card;
};

struct Joined : Event {
    explicit Joined(Card& one) : card(one) {}

    Card& card;
};

struct Emptied : Event {
    Emptied(Pane& left, Card& gone) : pane(left), last(gone) {}

    Pane& pane;
    Card& last;
};

struct Shown : Event {};

class Choice {
public:
    Choice() = default;

    virtual ~Choice() = default;

    Choice(const Choice&) = delete;
    Choice& operator=(const Choice&) = delete;

    [[nodiscard]] virtual Target offered(const Pane& pane, bool active) const = 0;

    [[nodiscard]] virtual std::shared_ptr<Card> moving() const { return nullptr; }
};

class CardChoice : public Choice {
public:
    CardChoice(std::shared_ptr<const Words> words, std::weak_ptr<Card> one, bool lifted) : words_(std::move(words)), card_(std::move(one)), carried_(lifted) {}

    [[nodiscard]] Target offered(const Pane& pane, bool active) const override;

    [[nodiscard]] std::shared_ptr<Card> moving() const override { return card_.lock(); }

    [[nodiscard]] bool carried() const { return carried_; }

private:
    std::shared_ptr<const Words> words_;
    std::weak_ptr<Card> card_;
    bool carried_;
};

struct PaneChosen : Event {
    PaneChosen(std::shared_ptr<const Choice> made, Pane& into, bool fresh) : choice(std::move(made)), pane(into), anew(fresh) {}

    std::shared_ptr<const Choice> choice;
    Pane& pane;
    bool anew;
};

class Workspace : public Node {
public:
    explicit Workspace(std::shared_ptr<const Words> words);

    void hold(std::vector<Deck> decks, const Shape& shape);

    [[nodiscard]] std::vector<Card*> cards() const;

    Card& add(std::shared_ptr<Card> card, Pane& into);

    bool close(Card& card, bool anyway = false);

    bool move(Card& card, Pane& into, std::optional<std::size_t> slot);

    bool move_beside(Card& card, Pane& pane, Side side);

    bool replace(Card& card, std::shared_ptr<Card> made);

    void pick(Card& card);

    void cycle(bool back);

    void lay(std::string_view layout, std::optional<std::size_t> chosen = std::nullopt);

    bool lay_for(Card& card, std::string_view layout, std::size_t cell);

    [[nodiscard]] std::string layout() const;

    [[nodiscard]] Shape shape() const;

    [[nodiscard]] std::vector<Pane*> panes() const;

    [[nodiscard]] Pane* active() const;

    void activate(Pane& pane);

    void reword();

    bool focus(std::size_t number);

    bool focus(Side side);

    void activate_next(bool back);

    [[nodiscard]] std::vector<Pane*> recent() const;

    [[nodiscard]] Pane* pane_of(const Card& one) const;

    void point_arrows();

    void choose(std::shared_ptr<const Choice> one);

    [[nodiscard]] const std::shared_ptr<const Choice>& choosing() const { return choice_; }

    bool choose_pane(Pane& pane, bool anew = false);

    void give_up_choice();

    void clear_aims();

    void set_hints(std::vector<std::string> lines);

    [[nodiscard]] json::Value saved() const;

private:
    struct Spring {
        std::weak_ptr<Node> pane;
        std::size_t row = 0;
        std::optional<std::size_t> card;
        int ticks = 0;
        Timer timer;
    };

    void place(const std::vector<std::shared_ptr<Pane>>& panes, const Shape& shape);

    bool fold(Pane& pane);

    void release();

    [[nodiscard]] bool focused_inside() const;

    void listen_to(Pane& pane);

    void take_over(DragOver& what);

    void join(Card& card);

    void renumber();

    void take_drop(Pane& onto, const Dropped& what);

    void lift(Card& card);

    std::shared_ptr<Card> take_out(Pane& pane, Card& card);

    void carry_over(Card& card, Pane& from, Pane& into, std::size_t gap);

    void land();

    void light(const Pane* pane);

    void touch(Pane& pane);

    void follow_row_spring(Pane& pane, std::size_t row);

    void follow_card_spring(Pane& pane, std::size_t card);

    void begin_spring(Pane& pane);

    void end_spring();

    [[nodiscard]] static std::optional<std::size_t> shown_place(const Pane& pane);

    [[nodiscard]] static std::optional<std::size_t> hidden_at(const Pane& pane, Spot screen);

    void tick(Timer& self);

    [[nodiscard]] Area located(const Node& one) const;

    void veil();

    void tell_shown();

    std::shared_ptr<const Words> words_;
    std::weak_ptr<Node> active_;
    std::weak_ptr<Node> focusing_;
    std::map<const Pane*, Hooks> heard_;
    std::vector<std::shared_ptr<Pane>> leaving_;
    Spot over_;
    std::vector<std::weak_ptr<Node>> recent_;
    std::shared_ptr<const Choice> choice_;
    std::vector<std::string> hints_;
    std::optional<Spring> spring_;
    Hooks hooks_;
};

struct Throwing {
    std::string words;
    std::string where;
};

class Bin : public Node {
public:
    explicit Bin(std::shared_ptr<const Words> words);

    [[nodiscard]] bool throwable(const Carried* load) const { return load != nullptr && throwing(*load).has_value(); }

    void show_drop(const std::shared_ptr<Carried>& load);

    [[nodiscard]] std::shared_ptr<Carried> carried() const { return load_.lock(); }

    [[nodiscard]] std::string words() const;

protected:
    [[nodiscard]] virtual std::optional<Throwing> throwing(const Carried& load) const;

    virtual void throw_away(const Carried& load);

    [[nodiscard]] Size measure(Limits room) const override;

    void paint(Canvas& onto) const override;

private:
    std::shared_ptr<const Words> words_;
    std::weak_ptr<Carried> load_;
    Hooks hooks_;
};

struct Arrangement {
    std::vector<Deck> decks;
    Shape shape;
    std::size_t active = 1;
    bool newer = false;
};

inline constexpr std::int64_t layout_version = 2;

class CardSource {
public:
    CardSource() = default;

    virtual ~CardSource() = default;

    CardSource(const CardSource&) = delete;
    CardSource& operator=(const CardSource&) = delete;

    [[nodiscard]] virtual std::shared_ptr<Card> restored(const json::Value& record) = 0;
};

[[nodiscard]] Arrangement arranged(const json::Value& record, CardSource& cards);

}
