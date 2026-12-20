#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "tal/bytes.hpp"

namespace tal::framing {

inline constexpr std::size_t head = 9;

struct Frame {
    std::uint8_t sort = 0;
    std::uint32_t id = 0;
    Bytes payload;
};

[[nodiscard]] Bytes framed(std::uint8_t sort, std::uint32_t id, std::span<const std::byte> payload);

class Unframing {
public:
    Unframing(std::string_view speaker, std::size_t most) : speaker_(speaker), most_(most) {}

    void add(std::span<const std::byte> more);

    [[nodiscard]] std::optional<Frame> next();

    [[nodiscard]] bool empty() const { return held_.size() == at_; }

private:
    std::string speaker_;
    std::size_t most_;
    Bytes held_;
    std::size_t at_ = 0;
};

class Writing {
public:
    Writing& u8(std::uint8_t value);

    Writing& u32(std::uint32_t value);

    Writing& u64(std::uint64_t value);

    Writing& f64(double value);

    Writing& text(std::string_view value);

    Writing& bytes(std::span<const std::byte> value);

    [[nodiscard]] Bytes done() { return std::move(made_); }

private:
    Bytes made_;
};

class Reading {
public:
    Reading(std::span<const std::byte> from, std::string_view speaker) : from_(from), speaker_(speaker) {}

    [[nodiscard]] std::uint8_t u8();

    [[nodiscard]] std::uint32_t u32();

    [[nodiscard]] std::uint64_t u64();

    [[nodiscard]] double f64();

    [[nodiscard]] std::string text();

    [[nodiscard]] std::span<const std::byte> bytes(std::size_t much);

    [[nodiscard]] std::span<const std::byte> rest();

    void check_ended() const;

    [[nodiscard]] std::string_view speaker() const { return speaker_; }

private:
    [[nodiscard]] std::span<const std::byte> taken(std::size_t much);

    std::span<const std::byte> from_;
    std::string_view speaker_;
    std::size_t at_ = 0;
};

}
