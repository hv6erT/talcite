#pragma once

#include <optional>
#include <string>

#include "tal/geometry.hpp"
#include "tal/key.hpp"

namespace tal::xterm {

inline constexpr int key_shift = 1;
inline constexpr int key_alt = 2;
inline constexpr int key_ctrl = 4;

[[nodiscard]] int modifier(bool shift, bool alt, bool ctrl);

[[nodiscard]] Mods modifiers(int given);

[[nodiscard]] std::optional<Code> lettered(char letter);

[[nodiscard]] std::optional<Code> tilded(int number);

[[nodiscard]] std::string named(Code code, int modifier, bool ss3);

inline constexpr int mouse_buttons = 3;
inline constexpr int mouse_left = 0;
inline constexpr int mouse_middle = 1;
inline constexpr int mouse_right = 2;
inline constexpr int mouse_none = 3;
inline constexpr int mouse_shift = 4;
inline constexpr int mouse_alt = 8;
inline constexpr int mouse_ctrl = 16;
inline constexpr int mouse_motion = 32;
inline constexpr int mouse_wheel = 64;
inline constexpr int mouse_extra = 128;

inline constexpr int wheel_up = mouse_wheel;
inline constexpr int wheel_down = mouse_wheel + 1;
inline constexpr int wheel_left = mouse_wheel + 2;
inline constexpr int wheel_right = mouse_wheel + 3;

[[nodiscard]] int mouse_mods(bool shift, bool alt, bool ctrl);

[[nodiscard]] std::string sgr(int button, Spot at, bool released);

}
