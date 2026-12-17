#pragma once

#include <cstdint>

#include "tal/bytes.hpp"
#include "tal/fs.hpp"
#include "tal/path.hpp"
#include "tal/task.hpp"

namespace tal::trial {

class Cut final : public tal::fs::Opened {
public:
    Cut(tal::fs::File given, std::uint64_t much, bool flush_fails);

    tal::Task<tal::Bytes> read(std::uint64_t at, std::size_t most) override;

    tal::Task<void> write(std::uint64_t at, tal::Bytes what) override;

    [[nodiscard]] tal::Task<std::uint64_t> size() override;

    tal::Task<void> flush() override;

private:
    tal::fs::File inner_;
    std::uint64_t budget_;
    std::uint64_t written_ = 0;
    bool flushing_;
};

class Failing final : public tal::fs::Memory {
public:
    enum class At { writing, flushing, rights, moving };

    explicit Failing(At where, std::uint64_t much = 0);

    tal::Task<tal::fs::File> open(const tal::Path& file, tal::fs::Mode how) override;

    tal::Task<void> change(const tal::Path& what, tal::fs::Changing how) override;

    tal::Task<void> move(const tal::Path& from, const tal::Path& to, tal::fs::Moving how) override;

private:
    At at_;
    std::uint64_t budget_;
};

}
