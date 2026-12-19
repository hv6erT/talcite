#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "tal/bytes.hpp"

namespace tal::deflating {

class Deflater {
public:
    Deflater();

    [[nodiscard]] Bytes feed(std::span<const std::byte> given);

    [[nodiscard]] Bytes finish();

    [[nodiscard]] std::uint64_t taken() const { return end(); }

private:
    struct Token {
        std::uint16_t length = 0;
        std::uint16_t distance = 0;
        std::uint8_t literal = 0;
    };

    void encode(bool last);

    void emit(bool last);

    void put(std::uint32_t value, int many);

    void put_code(std::uint32_t value, int many);

    void align();

    [[nodiscard]] std::uint64_t end() const { return base_ + data_.size(); }

    [[nodiscard]] std::byte at(std::uint64_t place) const { return data_[static_cast<std::size_t>(place - base_)]; }

    [[nodiscard]] std::size_t hashed(std::uint64_t place) const;

    void remember(std::uint64_t place);

    void trim();

    [[nodiscard]] Bytes taken_out(bool whole);

    Bytes data_;
    std::uint64_t base_ = 0;
    std::uint64_t next_ = 0;
    std::uint64_t block_ = 0;
    std::vector<std::int64_t> head_;
    std::vector<std::int64_t> previous_;
    std::vector<Token> tokens_;
    Bytes out_;
    int filled_ = 0;
    bool finished_ = false;
};

[[nodiscard]] Bytes deflated(std::span<const std::byte> given);

}
