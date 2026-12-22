#pragma once

namespace tal::detail {

[[nodiscard]] bool on_loop();

void off_loop(const char* call);

}

#ifdef TAL_LOOP_GUARD
#define TAL_OFF_LOOP(call) ::tal::detail::off_loop(call)
#else
#define TAL_OFF_LOOP(call) static_cast<void>(0)
#endif
