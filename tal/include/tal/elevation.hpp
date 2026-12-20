#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

#include "tal/fs.hpp"
#include "tal/port.hpp"
#include "tal/task.hpp"
#include "tal/trouble.hpp"

namespace tal::fs {

class Elevation : public Adapter {
public:
    static constexpr std::string_view kind = "elevation";

    [[nodiscard]] static std::shared_ptr<Elevation> builtin();

    [[nodiscard]] static std::shared_ptr<Elevation> unlifted();

    [[nodiscard]] virtual bool available() const = 0;

    [[nodiscard]] virtual bool running() const = 0;

    [[nodiscard]] virtual Task<Port<Files>> files() = 0;

    [[nodiscard]] virtual Task<void> ended() = 0;

    virtual void end() = 0;
};

class ScriptedElevation : public Elevation {
public:
    explicit ScriptedElevation(std::shared_ptr<Files> lent);

    std::shared_ptr<Files> given;
    bool possible = true;
    std::optional<Trouble> refusal;
    std::size_t started = 0;

    [[nodiscard]] std::string_view name() const override { return "scripted"; }

    [[nodiscard]] bool available() const override { return possible; }

    [[nodiscard]] bool running() const override { return running_; }

    [[nodiscard]] Task<Port<Files>> files() override;

    [[nodiscard]] Task<void> ended() override;

    void end() override;

private:
    bool running_ = false;
    std::vector<Pending<void>> ends_;
};

}
