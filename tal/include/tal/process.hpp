#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "tal/bytes.hpp"
#include "tal/executor.hpp"
#include "tal/path.hpp"
#include "tal/port.hpp"
#include "tal/stream.hpp"
#include "tal/task.hpp"

namespace tal {

struct Variable {
    std::string name;
    std::optional<std::string> value;
};

enum class Mode { piped, terminal, detached, opened, lifted };

struct Command {
    Path program;
    std::vector<std::string> arguments;
    std::vector<Variable> environment;
    Path folder;
    Mode mode = Mode::piped;
    bool merged = false;
    int columns = 80;
    int rows = 24;
    std::uint64_t memory = 0;
    bool tied = false;
};

struct Exit {
    enum class Ended { normal, killed, lost };

    Ended ended = Ended::normal;
    int code = 0;
    int signal = 0;

    friend bool operator==(const Exit&, const Exit&) = default;
};

enum class Priority { normal, background };

struct Allowance {
    unsigned cores = 0;
    unsigned skipped = 0;
    double share = 1.0;
    bool frugal = false;
    Priority priority = Priority::normal;

    friend bool operator==(const Allowance&, const Allowance&) = default;
};

struct Consumption {
    std::chrono::nanoseconds computed{0};
    std::uint64_t peak = 0;

    friend bool operator==(const Consumption&, const Consumption&) = default;
};

struct Output {
    Exit exit;
    Bytes output;
    Bytes errors;
};

class Spawned {
public:
    Spawned() = default;
    virtual ~Spawned() = default;

    Spawned(const Spawned&) = delete;
    Spawned& operator=(const Spawned&) = delete;

    [[nodiscard]] virtual std::int64_t id() const = 0;

    [[nodiscard]] virtual Task<Exit> ended() = 0;

    virtual void stop() = 0;

    virtual void kill() = 0;

    virtual void hang_up() = 0;

    virtual void resize(int columns, int rows) = 0;

    virtual void hold() = 0;

    virtual void release() = 0;

    virtual void allow(const Allowance& allowance) = 0;

    [[nodiscard]] virtual Task<Consumption> consumed() = 0;
};

class Process {
public:
    Process() = default;

    Process(std::shared_ptr<Spawned> held, Stream input, Stream output, Stream errors);

    [[nodiscard]] static Task<Output> run(Command what, Bytes input = {});

    [[nodiscard]] static Task<Process> start(Command what);

    [[nodiscard]] bool held() const { return held_ != nullptr; }

    [[nodiscard]] std::int64_t id() const;

    [[nodiscard]] const Stream& input() const { return input_; }

    [[nodiscard]] const Stream& output() const { return output_; }

    [[nodiscard]] const Stream& errors() const { return errors_; }

    [[nodiscard]] Task<Exit> ended() const;

    void stop() const;

    void kill() const;

    void hang_up() const;

    void resize(int columns, int rows) const;

    void hold() const;

    void release() const;

    void allow(const Allowance& allowance) const;

    [[nodiscard]] Task<Consumption> consumed() const;

private:
    std::shared_ptr<Spawned> held_;
    Stream input_;
    Stream output_;
    Stream errors_;
};

class Processes : public Adapter {
public:
    static constexpr std::string_view kind = "processes";

    [[nodiscard]] static std::shared_ptr<Processes> builtin();

    [[nodiscard]] virtual Task<Process> start(Command what) = 0;
};

struct Running {
    Command command;
    Stream input;
    Stream output;
    Stream errors;
    std::atomic<int> columns{80};
    std::atomic<int> rows{24};
    std::atomic<bool> held{false};
    std::atomic<unsigned> cores{0};
    std::atomic<unsigned> skipped{0};
    std::atomic<double> share{1.0};
    std::atomic<bool> frugal{false};
    std::atomic<Priority> priority{Priority::normal};
    std::atomic<std::chrono::nanoseconds> computed{std::chrono::nanoseconds{0}};
    std::atomic<std::uint64_t> peak{0};
};

class Scripted : public Processes {
public:
    explicit Scripted(Executor& where = loop());

    ~Scripted() override;

    Scripted(const Scripted&) = delete;
    Scripted& operator=(const Scripted&) = delete;

    [[nodiscard]] std::string_view name() const override { return "scripted"; }

    template <typename F>
        requires std::is_invocable_r_v<Task<int>, F&, Running&>
    void add(std::string program, F script) {
        struct Held : Script {
            F script;

            explicit Held(F given) : script(std::move(given)) {}

            Task<int> run(Running& with) override { return script(with); }
        };

        add_script(std::move(program), std::make_shared<Held>(std::move(script)));
    }

    [[nodiscard]] std::vector<Command> started() const;

    [[nodiscard]] Task<Process> start(Command what) override;

private:
    struct Script {
        Script() = default;
        virtual ~Script() = default;

        Script(const Script&) = delete;
        Script& operator=(const Script&) = delete;

        virtual Task<int> run(Running& with) = 0;
    };

    struct State;

    void add_script(std::string program, std::shared_ptr<Script> script);

    std::shared_ptr<State> state_;
};

[[nodiscard]] Path beside_us(std::string_view name);

}
