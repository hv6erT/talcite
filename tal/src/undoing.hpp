#pragma once

#include <optional>
#include <vector>

#include "tal/executor.hpp"
#include "tal/fs.hpp"
#include "tal/path.hpp"
#include "tal/port.hpp"
#include "tal/task.hpp"

namespace tal::fs {

[[nodiscard]] Path hidden_beside(const Path& where);

class Undoing {
public:
    Undoing(Port<Files> files, Executor& home);

    ~Undoing();

    Undoing(const Undoing&) = delete;
    Undoing& operator=(const Undoing&) = delete;

    void note_making(Path where);

    void note_made();

    void note_moved();

    void keep();

    [[nodiscard]] Task<void> roll_back();

private:
    Port<Files> files_;
    Executor* home_;
    std::vector<Path> made_;
    std::optional<Path> making_;
};

}
