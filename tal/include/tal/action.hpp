#pragma once

#include <concepts>
#include <memory>
#include <optional>
#include <string>
#include <typeindex>
#include <typeinfo>
#include <utility>
#include <vector>

#include "tal/event.hpp"
#include "tal/key.hpp"

namespace tal {

class Action;

struct Run : Event {
    explicit Run(Action& one) : action(one) {}

    Action& action;
};

struct Altered : Event {
    explicit Altered(Action& one) : action(one) {}

    Action& action;
};

class Action {
public:
    explicit Action(std::string text, std::optional<char32_t> letter = std::nullopt, std::optional<Key> key = std::nullopt);

    Action(const Action&) = delete;
    Action& operator=(const Action&) = delete;

    void set_text(std::string said);

    [[nodiscard]] const std::string& text() const { return text_; }

    void set_letter(std::optional<char32_t> one);

    [[nodiscard]] std::optional<char32_t> letter() const { return letter_; }

    void set_key(std::optional<Key> one);

    [[nodiscard]] std::optional<Key> key() const { return key_; }

    void set_checked(std::optional<bool> on);

    [[nodiscard]] std::optional<bool> checked() const { return checked_; }

    void set_icon(std::optional<std::string> glyph);

    [[nodiscard]] const std::optional<std::string>& icon() const { return icon_; }

    void set_destructive(bool on);

    [[nodiscard]] bool destructive() const { return destructive_; }

    void enable(bool on);

    [[nodiscard]] bool enabled() const { return enabled_; }

    template <typename E>
        requires(std::same_as<E, Run> || std::same_as<E, Altered>)
    [[nodiscard]] Hook on(Fn<E> what) {
        return hook(typeid(E), std::make_shared<detail::Typed<E>>(std::move(what)));
    }

    void run();

private:
    [[nodiscard]] Hook hook(std::type_index type, std::shared_ptr<detail::Slot> slot);

    void tell(Event& one);

    void tell_altered();

    std::string text_;
    std::optional<char32_t> letter_;
    std::optional<Key> key_;
    std::optional<bool> checked_;
    std::optional<std::string> icon_;
    bool destructive_ = false;
    bool enabled_ = true;
    std::vector<std::pair<std::type_index, std::shared_ptr<detail::Slot>>> slots_;
};

}
