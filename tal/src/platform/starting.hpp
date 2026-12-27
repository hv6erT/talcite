#pragma once

#include "tal/path.hpp"
#include "tal/process.hpp"
#include "tal/task.hpp"

namespace tal::platform {

void refuse_contradictory(const ::tal::Command& what);

[[nodiscard]] Path asker();

[[nodiscard]] Task<Process> lifted(::tal::Command what, Path by);

}
