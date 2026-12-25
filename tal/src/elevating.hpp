#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "tal/bytes.hpp"
#include "tal/fs.hpp"
#include "tal/path.hpp"
#include "tal/trouble.hpp"

namespace tal::elevating {

inline constexpr std::uint32_t version = 2;

inline constexpr std::size_t widest = std::size_t{64} << 20;

inline constexpr std::size_t portion = std::size_t{8} << 20;

inline constexpr std::string_view program = "tal-elevated";

enum class Sort : std::uint8_t {
    hello = 1,
    done = 2,
    failed = 3,
    progress = 4,
    entry = 5,
    entries = 6,
    volume = 7,
    opened = 8,
    piece = 9,
    make = 10,
    move = 11,
    copy = 12,
    remove = 13,
    change = 14,
    link = 15,
    write = 16,
    look = 17,
    walk = 18,
    measure = 19,
    open = 20,
    read = 21,
    fill = 22,
    size = 23,
    flush = 24,
    shut = 25,
    trash = 26,
    cancel = 30,
    hold = 31,
    release = 32,
    sized = 40,
};

[[nodiscard]] bool asks(Sort sort);

[[nodiscard]] bool asks_of_open(Sort sort);

struct Hello {
    std::uint32_t version = 0;
    std::string token;
};

[[nodiscard]] Bytes greeted(const Hello& hello);

[[nodiscard]] Hello greeting(std::span<const std::byte> payload);

struct Request {
    Path first;
    Path second;
    fs::Conflict conflict = fs::Conflict::fail;
    bool held = false;
    bool deep = false;
    fs::Changing changing{};
    fs::Writing writing{};
    fs::Mode mode = fs::Mode::read;
    std::uint64_t file = 0;
    std::uint64_t at = 0;
    std::uint64_t most = 0;
    Bytes bytes;
};

[[nodiscard]] Bytes asked(Sort sort, const Request& request);

[[nodiscard]] Request request_of(Sort sort, std::span<const std::byte> payload);

[[nodiscard]] Bytes failed_with(const Trouble& trouble);

[[nodiscard]] Trouble failure(std::span<const std::byte> payload);

struct Advance {
    std::uint64_t done = 0;
    std::uint64_t total = 0;
};

[[nodiscard]] Bytes advanced(const Advance& advance);

[[nodiscard]] Advance advance_of(std::span<const std::byte> payload);

[[nodiscard]] Bytes entry_said(const std::optional<fs::Entry>& entry);

[[nodiscard]] std::optional<fs::Entry> entry_of(std::span<const std::byte> payload);

[[nodiscard]] Bytes entries_said(const std::vector<fs::Entry>& entries);

[[nodiscard]] std::vector<fs::Entry> entries_of(std::span<const std::byte> payload);

[[nodiscard]] Bytes number_said(std::uint64_t number);

[[nodiscard]] std::uint64_t number_of(std::span<const std::byte> payload);

[[nodiscard]] Bytes piece_said(std::span<const std::byte> piece);

[[nodiscard]] Bytes piece_of(std::span<const std::byte> payload);

[[nodiscard]] Bytes volume_said(const fs::Volume& volume);

[[nodiscard]] fs::Volume volume_of(std::span<const std::byte> payload);

}
