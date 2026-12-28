#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tal/card.hpp"
#include "tal/event.hpp"
#include "tal/geometry.hpp"
#include "tal/key.hpp"
#include "tal/node.hpp"
#include "tal/window.hpp"

namespace tal::workspace {

struct Shape {
    std::optional<Axis> axis;
    std::vector<double> parts;
    std::vector<Shape> kids;
};

struct Layout {
    std::string id;
    Shape shape;
};

struct Seat {
    std::optional<std::size_t> pane;
    std::vector<std::size_t> joined;
};

[[nodiscard]] const std::vector<Layout>& layouts();

[[nodiscard]] const Layout* layout_of(std::string_view id);

[[nodiscard]] const Layout* layout_of(const Shape& shape);

[[nodiscard]] std::size_t panes_of(const Shape& shape);

[[nodiscard]] std::shared_ptr<Node> built(const Shape& shape, const std::vector<std::shared_ptr<Node>>& panes);

[[nodiscard]] std::vector<Area> cells(const Shape& shape, Area room);

[[nodiscard]] std::vector<Seat> seated(std::size_t had, std::size_t many, std::optional<std::size_t> chosen);

struct LayoutPicked : Event {
    LayoutPicked(std::string given, std::optional<std::size_t> place) : layout(std::move(given)), cell(place) {}

    std::string layout;
    std::optional<std::size_t> cell;
};

class Gallery : public Node {
public:
    Gallery(std::shared_ptr<const Words> words, std::vector<std::string> offered, std::string current, std::size_t panes, std::optional<std::string> carried = std::nullopt);

    Property<std::size_t> at{*this, Effect::paint, 0};

    [[nodiscard]] const std::string& current() const { return current_; }

    [[nodiscard]] const std::vector<std::string>& offered() const { return offered_; }

    [[nodiscard]] std::size_t lit() const;

    [[nodiscard]] std::optional<std::size_t> chosen() const;

    void pick(std::size_t which, std::optional<std::size_t> cell = std::nullopt);

protected:
    [[nodiscard]] Size measure(Limits room) const override;

    void paint(Canvas& onto) const override;

private:
    struct Pointed {
        std::size_t tile = 0;
        std::optional<std::size_t> cell;

        friend bool operator==(const Pointed&, const Pointed&) = default;
    };

    [[nodiscard]] Area tile(std::size_t which) const;

    [[nodiscard]] std::vector<Area> cells_of(std::size_t which) const;

    [[nodiscard]] std::optional<Pointed> pointed_at(Spot screen) const;

    std::shared_ptr<const Words> words_;
    std::vector<std::string> offered_;
    std::string current_;
    std::size_t had_;
    std::optional<std::size_t> cell_;
    std::optional<Pointed> pointed_;
    bool aiming_ = false;
    std::optional<std::string> carried_;
    Hooks hooks_;
};

class LayoutsForm : public Window {
public:
    LayoutsForm(std::shared_ptr<const Words> words, std::vector<std::string> offered, std::string current, std::size_t panes, std::optional<std::string> carried = std::nullopt);

    [[nodiscard]] Gallery& gallery() const { return *gallery_; }

    void focus_first();

private:
    Gallery* gallery_ = nullptr;
    Hook standing_;
    Hooks heard_;
};

struct LayoutAsked : Event {
    explicit LayoutAsked(std::weak_ptr<Card> held = {}) : card(std::move(held)) {}

    std::weak_ptr<Card> card;
};

class LayoutsBar : public Node {
public:
    explicit LayoutsBar(std::shared_ptr<const Words> words);

    void set_carrying(bool on);

    [[nodiscard]] bool carrying() const { return carrying_; }

    void show_shortcut(std::optional<Key> key);

    void reword();

protected:
    [[nodiscard]] Size measure(Limits room) const override;

    void paint(Canvas& onto) const override;

private:
    struct Span {
        int x = 0;
        int wide = 0;
    };

    [[nodiscard]] std::string key_said() const;

    [[nodiscard]] Span layout_span() const;

    [[nodiscard]] static bool inside(const Span& one, int x);

    void tick(Timer& self);

    void end_spring();

    std::shared_ptr<const Words> words_;
    std::optional<Key> key_;
    bool carrying_ = false;
    bool offered_ = false;
    std::weak_ptr<Card> waiting_;
    Timer spring_;
    int ticks_ = 0;
    Hooks hooks_;
};

}
