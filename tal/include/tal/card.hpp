#pragma once

#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "tal/event.hpp"
#include "tal/geometry.hpp"
#include "tal/json.hpp"
#include "tal/node.hpp"
#include "tal/views.hpp"

namespace tal::workspace {

class Card;
class Pane;
class View;

inline constexpr std::chrono::milliseconds spring_step{100};
inline constexpr int spring_steps = 8;

enum class Aiming { target, remove };

enum class Side { left, right, up, down };

struct Welcome {
    Welcome() = default;

    Welcome(std::string into, Aiming done, std::optional<std::size_t> at = std::nullopt, bool waiting = false) : taken(true), where(std::move(into)), how(done), row(at), opens(waiting) {}

    bool taken = false;
    std::string where;
    Aiming how = Aiming::target;
    std::optional<std::size_t> row;
    bool opens = false;
};

struct Retitled : Event {};

struct CloseAsked : Event {
    explicit CloseAsked(Card& one) : card(one) {}

    Card& card;
};

struct Told : Event {
    explicit Told(Event& one) : event(one) {}

    Event& event;
};

class Card : public std::enable_shared_from_this<Card> {
public:
    Card();

    virtual ~Card();

    Card(const Card&) = delete;
    Card& operator=(const Card&) = delete;

    [[nodiscard]] const std::string& id() const { return id_; }

    void set_id(std::string given);

    [[nodiscard]] virtual std::string kind() const = 0;

    [[nodiscard]] virtual std::string title() const = 0;

    [[nodiscard]] virtual bool programmed() const = 0;

    [[nodiscard]] virtual std::string sign() const;

    [[nodiscard]] virtual json::Value saved() const = 0;

    [[nodiscard]] virtual std::shared_ptr<View> viewed() = 0;

    [[nodiscard]] virtual bool lasting() const { return true; }

    [[nodiscard]] virtual bool busy() const { return false; }

    [[nodiscard]] virtual const Card* pointed() const { return nullptr; }

    [[nodiscard]] virtual Welcome welcome(const Carried& load) const;

    virtual void receive(const Carried& load, Spot screen, Mods mods);

    void set_arrow(std::optional<std::size_t> pane);

    [[nodiscard]] std::optional<std::size_t> arrow() const { return arrow_; }

    template <typename E>
    [[nodiscard]] Hook on(Fn<E> what) {
        return bell_.on<E>(std::move(what));
    }

protected:
    void tell(Event& one) const;

    void tell_retitled() const;

    [[nodiscard]] json::Value recorded() const;

    void take_id(const json::Value& record);

    [[nodiscard]] std::string arrowed(std::string base) const;

private:
    Bell bell_;
    std::string id_;
    std::optional<std::size_t> arrow_;
};

struct Deck {
    std::vector<std::shared_ptr<Card>> cards;
    std::size_t shown = 0;
};

class View : public Node {
public:
    explicit View(std::shared_ptr<Card> card);

    [[nodiscard]] Card& card() const { return *card_; }

    virtual void focus_in() = 0;

    [[nodiscard]] virtual List* scroller() const;

    [[nodiscard]] virtual std::optional<Area> scrolled_rows() const;

    [[nodiscard]] virtual Welcome welcome(const Carried& load, Spot screen) const;

    virtual void receive(const Carried& load, Spot screen, Mods mods);

    virtual void aim(std::optional<std::size_t> row);

    [[nodiscard]] virtual std::optional<std::size_t> aimed() const;

    [[nodiscard]] virtual std::optional<bool> leaning_at(Spot screen) const;

    virtual void set_spring(double done);

    virtual void open(std::size_t row);

private:
    std::shared_ptr<Card> card_;
};

class Carriage : public Carried {
public:
    void set_aim(std::string where, Aiming how, bool holding = false);

    void clear_aim();

    [[nodiscard]] std::string said() const final;

    [[nodiscard]] std::string tone() const final;

    [[nodiscard]] const std::string& aim() const { return aim_; }

    [[nodiscard]] Aiming aiming() const { return aiming_; }

    [[nodiscard]] bool holding() const { return holding_; }

protected:
    [[nodiscard]] virtual std::string what() const = 0;

private:
    std::string aim_;
    Aiming aiming_ = Aiming::target;
    bool holding_ = false;
};

struct CardLanded : Event {};

struct CardCarried : Carriage {
    CardCarried(std::weak_ptr<Card> given, std::weak_ptr<Pane> lifted_by) : card(std::move(given)), by(std::move(lifted_by)) {}

    void land(bool taken) override;

    [[nodiscard]] std::string what() const override;

    std::weak_ptr<Card> card;
    std::weak_ptr<Pane> by;
};

class Words {
public:
    Words() = default;

    virtual ~Words() = default;

    Words(const Words&) = delete;
    Words& operator=(const Words&) = delete;

    [[nodiscard]] virtual std::string open_card() const = 0;

    [[nodiscard]] virtual std::string move_here() const = 0;

    [[nodiscard]] virtual std::string already_here() const = 0;

    [[nodiscard]] virtual std::string to_pane(std::size_t number) const = 0;

    [[nodiscard]] virtual std::string make_pane() const = 0;

    [[nodiscard]] virtual std::string to_new_pane(Side side) const = 0;

    [[nodiscard]] virtual std::string to_layouts() const = 0;

    [[nodiscard]] virtual std::string to_cell(std::size_t layout, std::size_t cell) const = 0;

    [[nodiscard]] virtual std::string closing() const = 0;

    [[nodiscard]] virtual std::string close_card() const = 0;

    [[nodiscard]] virtual std::string layout() const = 0;

    [[nodiscard]] virtual std::string layouts() const = 0;

    [[nodiscard]] virtual std::string new_pane() const = 0;

    [[nodiscard]] virtual std::string placing(const std::string& card) const = 0;

    [[nodiscard]] virtual std::string placing_hint() const = 0;
};

}
