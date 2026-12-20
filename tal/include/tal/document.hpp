#pragma once

#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "tal/capabilities.hpp"
#include "tal/clock.hpp"
#include "tal/event.hpp"
#include "tal/geometry.hpp"
#include "tal/node.hpp"
#include "tal/path.hpp"
#include "tal/port.hpp"
#include "tal/process.hpp"
#include "tal/style.hpp"
#include "tal/surface.hpp"
#include "tal/task.hpp"
#include "tal/text.hpp"
#include "tal/work.hpp"

namespace tal {

class App;

struct Display {
    Size screen{};
    Colors colors = Colors::rgb;
    bool unicode = true;
    text::Rendering rendering{};
    Graphics graphics = Graphics::none;
    Blocks blocks = Blocks::basic;
    Size cell{};

    friend bool operator==(const Display&, const Display&) = default;
};

struct Tally {
    std::uint64_t styled = 0;
    std::uint64_t measured = 0;
    std::uint64_t arranged = 0;
    std::uint64_t painted = 0;

    friend bool operator==(const Tally&, const Tally&) = default;
};

class Timer {
public:
    Timer() = default;

    ~Timer();

    Timer(Timer&& other) noexcept;
    Timer& operator=(Timer&& other) noexcept;
    Timer(const Timer&) = delete;
    Timer& operator=(const Timer&) = delete;

    void restart(std::chrono::milliseconds wait);

    [[nodiscard]] bool waiting() const;

private:
    friend class Document;

    struct State;

    explicit Timer(std::shared_ptr<State> state);

    std::shared_ptr<State> state_;
};

class Document : public Node {
public:
    explicit Document(Port<Clock> time = {}, Port<Processes> processes = {});

    ~Document() override;

    void set_sheet(StyleSheet given);

    [[nodiscard]] const StyleSheet& sheet() const { return sheet_; }

    void set_display(Display shown);

    [[nodiscard]] bool due() const;

    const Surface& make_frame();

    [[nodiscard]] const Tally& tally() const { return tally_; }

    [[nodiscard]] std::uint64_t framed() const { return frames_; }

    void set_double_click(std::chrono::milliseconds most);

    [[nodiscard]] Node* focused() const { return focus_; }

    void confine(Node* within);

    [[nodiscard]] Node* confined() const { return confined_; }

    [[nodiscard]] std::optional<Caret> caret() const override;

    [[nodiscard]] Timer after(std::chrono::milliseconds wait, Fn<Timer> what);

    [[nodiscard]] std::chrono::steady_clock::time_point now() const;

    void deliver_key(Key one);

    void mouse(Press press, MouseButton button, Spot screen, Mods mods = {}, int steps = 0, Axis axis = Axis::vertical, std::optional<Spot> pixel = std::nullopt);

    void paste(std::string text);

    void tell_window_focus(bool focused);

    void follow(std::string address);

    [[nodiscard]] std::optional<std::chrono::steady_clock::time_point> alarm() const;

    void ring();

    [[nodiscard]] std::shared_ptr<Carried> carried() const;

    void follow_shift();

private:
    friend class App;
    friend class Node;
    friend class Children;

    enum class Stage { idle, styling, laying, settling, painting };

    void deliver(Event& one, Node& target);

    [[nodiscard]] Node& under(Spot screen);

    [[nodiscard]] Node& reachable(Node& one);

    [[nodiscard]] Node& keyed();

    void paint_node(Node& one, Area box, Area seen, Area clip, Area part);

    void move_focus(Node* to);

    [[nodiscard]] Node* following(const Node* from, bool back, const Node* skipped);

    void forget_node(Node& gone);

    void set_hovered(Node* now);

    void take_click(Press press, MouseButton button, Spot screen, Mods mods, std::chrono::steady_clock::time_point now, std::optional<Spot> pixel);

    void take_mouse(Press press, MouseButton button, Spot screen, Mods mods, int steps, Axis axis, std::chrono::steady_clock::time_point now, std::optional<Spot> pixel);

    void damage(Area part);

    void style_node(Node& one);

    void lay_out();

    void paint_tree(Node& one, Spot origin, Area clip, Area part);

    [[nodiscard]] Task<void> open_link(std::string address);

    [[nodiscard]] bool queue_after_drop(Work again);

    void deliver_paste(std::string text);

    [[nodiscard]] Task<void> check_drop(std::vector<Path> paths, std::string text, std::weak_ptr<int> ticket);

    void deliver_drop(bool there, std::vector<Path> paths, std::string text);

    void release_waiting();

    void begin_carrying(std::shared_ptr<Carried> carried);

    void carry_over(Spot screen);

    void end_carrying(bool dropping, Mods mods = {});

    [[nodiscard]] std::optional<Area> badge() const;

    [[nodiscard]] std::vector<std::string> badge_classes() const;

    void repaint_badge();

    void set_home(Executor* home);

    void show_inspector();

    Port<Clock> time_;
    Port<Processes> processes_;
    std::optional<Scope> scope_;
    StyleSheet sheet_;
    Display display_{.colors = Colors::mono, .unicode = false};
    Surface surface_{{0, 0}};
    std::vector<Area> damage_;
    bool restyling_ = true;
    Stage stage_ = Stage::idle;
    std::uint64_t frames_ = 0;
    std::uint64_t passes_ = 0;
    std::uint64_t settled_ = 0;
    std::chrono::milliseconds double_click_{400};
    Tally tally_;
    std::vector<std::shared_ptr<Node>> arranged_;
    Node* focus_ = nullptr;
    Node* captured_ = nullptr;
    Node* confined_ = nullptr;
    std::weak_ptr<Node> deferred_;
    std::vector<Node*> hover_;
    Spot began_;
    MouseButton pressing_ = MouseButton::none;
    std::optional<std::chrono::steady_clock::time_point> first_click_;
    Spot waiting_;
    MouseButton clicked_ = MouseButton::none;
    std::vector<std::weak_ptr<Timer::State>> timers_;
    std::uint64_t timed_ = 0;
    Hooks own_;
    Executor* home_ = nullptr;
    App* app_ = nullptr;
    std::optional<Scope> drops_;
    std::string dropped_;
    bool checking_ = false;
    bool releasing_ = false;
    std::deque<Work> held_;
    std::shared_ptr<int> ticket_;

    struct Carrying {
        std::shared_ptr<Carried> carried;
        std::weak_ptr<Node> taker;
    };

    std::optional<Carrying> carrying_;
    std::optional<Area> badge_;
    std::string badge_told_;
    Spot pointer_;
};

}
