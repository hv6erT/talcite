#pragma once

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "tal/fs.hpp"
#include "tal/path.hpp"
#include "tal/port.hpp"
#include "tal/task.hpp"

namespace tal {

class Secrets : public Adapter {
public:
    static constexpr std::string_view kind = "secrets";

    [[nodiscard]] static std::shared_ptr<Secrets> builtin();

    [[nodiscard]] virtual std::string_view store() const = 0;

    [[nodiscard]] virtual Task<std::optional<std::string>> read(std::string name) = 0;

    [[nodiscard]] virtual Task<void> write(std::string name, std::string secret) = 0;

    [[nodiscard]] virtual Task<void> remove(std::string name) = 0;
};

class MemorySecrets : public Secrets {
public:
    [[nodiscard]] std::string_view name() const override { return "memory"; }

    [[nodiscard]] std::string_view store() const override { return "memory"; }

    [[nodiscard]] Task<std::optional<std::string>> read(std::string name) override;

    [[nodiscard]] Task<void> write(std::string name, std::string secret) override;

    [[nodiscard]] Task<void> remove(std::string name) override;

    std::map<std::string, std::string> held;
    bool refusing = false;
};

#ifdef TAL_SECRETS_FILE

class FileSecrets : public Secrets {
public:
    explicit FileSecrets(Path file, std::shared_ptr<Secrets> system = Secrets::builtin(), Port<fs::Files> files = {});

    [[nodiscard]] std::string_view name() const override { return "file"; }

    [[nodiscard]] std::string_view store() const override;

    [[nodiscard]] bool spare() const { return spare_; }

    [[nodiscard]] Task<std::optional<std::string>> read(std::string name) override;

    [[nodiscard]] Task<void> write(std::string name, std::string secret) override;

    [[nodiscard]] Task<void> remove(std::string name) override;

private:
    [[nodiscard]] Task<std::map<std::string, std::string>> held() const;

    [[nodiscard]] Task<void> write_secrets(std::map<std::string, std::string> secrets);

    Path file_;
    std::shared_ptr<Secrets> system_;
    Port<fs::Files> files_;
    bool spare_ = false;
};

#endif

namespace secreting {

[[nodiscard]] Path& tool();

}

}
