#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "tal/bytes.hpp"
#include "tal/meta.hpp"
#include "tal/progress.hpp"
#include "tal/task.hpp"

namespace tal::meta::checking {

inline constexpr std::size_t piece = std::size_t{1} << 20;

class Source {
public:
    Source(Reader& from, std::uint64_t begin, std::uint64_t end, Progress& progress);

    [[nodiscard]] std::uint64_t at() const { return at_; }

    [[nodiscard]] std::uint64_t end() const { return end_; }

    [[nodiscard]] std::uint64_t left() const { return at_ < end_ ? end_ - at_ : 0; }

    [[nodiscard]] Task<std::span<const std::byte>> ahead(std::size_t much);

    void skip(std::uint64_t much);

private:
    Reader* from_;
    std::uint64_t at_;
    std::uint64_t end_;
    Progress* progress_;
    Bytes held_;
    std::uint64_t held_at_;
    std::uint64_t counted_;
};

[[nodiscard]] std::uint8_t crc8(std::span<const std::byte> bytes);

[[nodiscard]] std::uint16_t crc16(std::span<const std::byte> bytes, std::uint16_t crc);

[[nodiscard]] std::uint16_t crc16_reflected(std::span<const std::byte> bytes, std::uint16_t crc);

[[nodiscard]] std::uint32_t crc32_ogg(std::span<const std::byte> bytes, std::uint32_t crc);

class Md5 {
public:
    void feed(std::span<const std::byte> bytes);

    [[nodiscard]] std::array<std::byte, 16> done();

private:
    void block(const std::byte* bytes);

    std::array<std::uint32_t, 4> state_{0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u};
    std::array<std::byte, 64> pending_{};
    std::size_t filled_ = 0;
    std::uint64_t length_ = 0;
};

class Meter {
public:
    Meter(std::uint32_t rate, std::uint16_t channels);

    void feed(std::span<const std::vector<std::int64_t>> channels, std::size_t count, std::uint16_t depth);

    [[nodiscard]] Loudness done() const;

private:
    struct Filter {
        double x1 = 0;
        double x2 = 0;
        double y1 = 0;
        double y2 = 0;
        double z1 = 0;
        double z2 = 0;
    };

    std::vector<double> weights_;
    std::vector<Filter> filters_;
    std::vector<double> squares_;
    std::vector<double> quarters_;
    std::vector<double> energies_;
    std::size_t per_quarter_;
    std::size_t filled_ = 0;
    double peak_ = 0;
    std::array<double, 3> pre_b_{};
    std::array<double, 3> pre_a_{};
    std::array<double, 3> high_a_{};
};

struct Format {
    std::uint32_t rate = 0;
    std::uint16_t channels = 0;
    std::uint16_t depth = 0;
};

struct Frame {
    enum class State : std::uint8_t { whole, broken, cut };

    State state = State::broken;
    std::size_t length = 0;
    std::size_t samples = 0;
};

class FlacFrames {
public:
    explicit FlacFrames(Format format);

    [[nodiscard]] Frame decoded(std::span<const std::byte> bytes);

    [[nodiscard]] bool heads(std::span<const std::byte> bytes) const;

    [[nodiscard]] std::span<const std::vector<std::int64_t>> channels() const { return channels_; }

private:
    Format format_;
    std::vector<std::vector<std::int64_t>> channels_;
};

void harmed(Check& check, std::uint64_t at, std::uint64_t samples, std::uint32_t rate);

[[nodiscard]] Task<Check> flac_checked(Source& source);

[[nodiscard]] Task<Check> ogg_checked(Source& source);

[[nodiscard]] Task<Check> mpeg_checked(Source& source);

}
