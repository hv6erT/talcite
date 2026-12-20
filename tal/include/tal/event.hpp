#pragma once

#include <concepts>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <typeindex>
#include <utility>
#include <vector>

#include "tal/geometry.hpp"
#include "tal/key.hpp"
#include "tal/path.hpp"
#include "tal/trouble.hpp"

namespace tal {

class Node;
class Document;
class Action;

template <typename T>
class Property;

template <typename E>
class Fn {
public:
    Fn() = default;

    template <typename F>
        requires(!std::same_as<std::decay_t<F>, Fn> && std::invocable<std::decay_t<F>&, E&>)
    Fn(F&& what) : held_(std::make_unique<Held<std::decay_t<F>>>(std::forward<F>(what))) {}

    Fn(Fn&&) noexcept = default;
    Fn& operator=(Fn&&) noexcept = default;
    Fn(const Fn&) = delete;
    Fn& operator=(const Fn&) = delete;

    explicit operator bool() const { return held_ != nullptr; }

    void operator()(E& one) { held_->run(one); }

private:
    struct Base {
        virtual ~Base() = default;
        virtual void run(E& one) = 0;
    };

    template <typename F>
    struct Held final : Base {
        explicit Held(F given) : what(std::move(given)) {}

        void run(E& one) override { what(one); }

        F what;
    };

    std::unique_ptr<Base> held_;
};

class Event {
public:
    Event() = default;

    virtual ~Event() = default;

    Event(const Event&) = delete;
    Event& operator=(const Event&) = delete;

    void take() { taken_ = true; }

    [[nodiscard]] bool taken() const { return taken_; }

    [[nodiscard]] Node& target() const { return *target_; }

private:
    friend class Node;
    friend class Document;

    bool taken_ = false;
    Node* target_ = nullptr;
};

enum class Phase { capture, bubble };

enum class MouseButton { none, left, middle, right, back, forward };

enum class Press { down, up, move, wheel, click, double_click };

struct KeyEvent : Event {
    explicit KeyEvent(Key given) : key(given) {}

    Key key;
};

struct MouseEvent : Event {
    MouseEvent(Press made, MouseButton which, Mods with, Spot screened, int stepped, Axis along = Axis::vertical)
        : press(made), button(which), mods(with), screen(screened), steps(stepped), axis(along) {}

    Press press;
    MouseButton button;
    Mods mods;
    Spot at;
    Spot screen;
    int steps = 0;
    Axis axis = Axis::vertical;
    std::optional<Spot> pixel;
};

struct PasteEvent : Event {
    explicit PasteEvent(std::string given) : text(std::move(given)) {}

    std::string text;
};

struct DropEvent : Event {
    DropEvent(std::vector<Path> given, std::string pasted) : paths(std::move(given)), text(std::move(pasted)) {}

    std::vector<Path> paths;
    std::string text;
};

class Carried {
public:
    Carried() = default;

    virtual ~Carried() = default;

    Carried(const Carried&) = delete;
    Carried& operator=(const Carried&) = delete;

    virtual void land(bool taken);

    [[nodiscard]] virtual std::string said() const;

    [[nodiscard]] virtual std::string tone() const;
};

struct DragOver : Event {
    DragOver(std::shared_ptr<Carried> held, Spot screened) : carried(std::move(held)), screen(screened) {}

    void accept(Node& by) {
        taker = &by;
        take();
    }

    std::shared_ptr<Carried> carried;
    Spot at;
    Spot screen;
    Node* taker = nullptr;
};

struct Dropped : Event {
    Dropped(std::shared_ptr<Carried> held, Spot point, Mods with = {}) : carried(std::move(held)), at(point), mods(with) {}

    std::shared_ptr<Carried> carried;
    Spot at;
    Mods mods;
};

struct WindowFocused : Event {};

struct WindowBlurred : Event {};

struct Focused : Event {};

struct Blurred : Event {};

struct Enabled : Event {};

struct Disabled : Event {};

struct Arranged : Event {};

struct Followed : Event {
    explicit Followed(std::string given) : address(std::move(given)) {}

    std::string address;
};

struct Unfollowed : Event {
    Unfollowed(std::string given, Trouble reason) : address(std::move(given)), why(std::move(reason)) {}

    std::string address;
    Trouble why;
};

struct Changed : Event {
    explicit Changed(const void* source) : source_(source) {}

    template <typename T>
    [[nodiscard]] bool of(const Property<T>& one) const {
        return source_ == static_cast<const void*>(&one);
    }

private:
    const void* source_;
};

namespace detail {

struct Slot {
    virtual ~Slot() = default;

    virtual void call(Event& one) = 0;

    Phase phase = Phase::bubble;
    bool fallback = false;
    bool live = true;
};

template <typename E>
struct Typed final : Slot {
    explicit Typed(Fn<E> given) : what(std::move(given)) {}

    void call(Event& one) override { what(static_cast<E&>(one)); }

    Fn<E> what;
};

}

class Hook {
public:
    Hook() = default;

    ~Hook();

    Hook(Hook&& other) noexcept;
    Hook& operator=(Hook&& other) noexcept;
    Hook(const Hook&) = delete;
    Hook& operator=(const Hook&) = delete;

private:
    friend class Node;
    friend class Action;
    friend class Bell;
    friend class Model;
    friend class Hunks;
    friend class Text;

    explicit Hook(std::weak_ptr<detail::Slot> slot) : slot_(std::move(slot)) {}

    void release();

    std::weak_ptr<detail::Slot> slot_;
};

class Hooks {
public:
    void add(Hook one);

private:
    std::vector<Hook> held_;
};

class Bell {
public:
    Bell() = default;

    Bell(const Bell&) = delete;
    Bell& operator=(const Bell&) = delete;

    template <typename E>
        requires std::derived_from<E, Event>
    [[nodiscard]] Hook on(Fn<E> what) {
        return hook(typeid(E), std::make_shared<detail::Typed<E>>(std::move(what)));
    }

    void ring(Event& one) const;

private:
    [[nodiscard]] Hook hook(std::type_index type, std::shared_ptr<detail::Slot> slot);

    std::vector<std::pair<std::type_index, std::shared_ptr<detail::Slot>>> slots_;
};

}
