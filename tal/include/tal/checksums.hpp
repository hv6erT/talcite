#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "tal/bytes.hpp"

namespace tal::checksums {

enum class Kind : std::uint8_t { crc32, md5, sha1, sha256, sha512 };

class Checksums {
public:
    explicit Checksums(std::span<const Kind> kinds);

    ~Checksums();

    Checksums(Checksums&& other) noexcept;
    Checksums& operator=(Checksums&& other) noexcept;

    Checksums(const Checksums&) = delete;
    Checksums& operator=(const Checksums&) = delete;

    void feed(std::span<const std::byte> bytes);

    [[nodiscard]] std::vector<Bytes> done();

    struct Held;

private:
    std::unique_ptr<Held> held_;
};

}
