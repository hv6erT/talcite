#include "tal/checksums.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "tal/crypto.hpp"

#include "inflating.hpp"

// Checksums for comparing a file with the sum someone gives for it (a page, a .md5 or .sfv file
// beside an album) and for the formats that carry one (FLAC's MD5 of its sound). They guard
// against chance damage, not against anyone: MD5 and SHA-1 are broken for collisions, so they are
// never the digests of `tal::crypto`, which only TAL_WEAK_SUMS turns on, and nothing that decides
// trust may use them. Here they are always, our own (RFC 1321, FIPS 180-4), because the sums people
// publish are still made with them; CRC-32 is the one of zlib, SHA-256 and SHA-512 are the digests
// of `tal::crypto`, from the system. Every sum asked for is fed the same bytes.
namespace tal::checksums {

namespace {

// The shifts and the constants of the 64 steps of MD5 (RFC 1321).
constexpr std::array<unsigned, 64> turns{7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
                                         4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};

constexpr std::array<std::uint32_t, 64> sines{
    0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501, 0x698098d8, 0x8b44f7af, 0xffff5bb1,
    0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453,
    0xd8a1e681, 0xe7d3fbc8, 0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a, 0xfffa3942,
    0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70, 0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05,
    0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665, 0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d,
    0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};

// A sum fed a piece at a time.
class Machine {
public:
    Machine() = default;
    virtual ~Machine() = default;

    Machine(const Machine&) = delete;
    Machine& operator=(const Machine&) = delete;

    virtual void feed(std::span<const std::byte> bytes) = 0;

    [[nodiscard]] virtual Bytes done() = 0;
};

// A sum over blocks of 64 bytes, closed by a one bit, zeros and the length in bits as the last 8
// bytes of a block, little-endian for MD5 and big-endian for SHA-1 (`Core::big`).
template <typename Core>
class Blocked final : public Machine {
public:
    // Takes in `bytes`, a block whenever 64 are gathered.
    void feed(std::span<const std::byte> bytes) override {
        length_ += bytes.size();
        gather(bytes);
    }

    // The sum of all that was fed.
    [[nodiscard]] Bytes done() override {
        const std::uint64_t bits = length_ * 8;
        std::array<std::byte, 72> tail{};
        const std::size_t padding = filled_ < 56 ? 56 - filled_ : 120 - filled_;

        tail[0] = std::byte{0x80};

        for (std::size_t one = 0; one < 8; ++one) tail[padding + one] = static_cast<std::byte>((bits >> (8 * (Core::big ? 7 - one : one))) & 0xFFu);

        gather(std::span<const std::byte>{tail}.first(padding + 8));

        return core_.out();
    }

private:
    // Gathers `bytes` into blocks.
    void gather(std::span<const std::byte> bytes) {
        while (!bytes.empty()) {
            const std::size_t taken = std::min(bytes.size(), pending_.size() - filled_);

            std::copy_n(bytes.begin(), taken, pending_.begin() + static_cast<std::ptrdiff_t>(filled_));
            filled_ += taken;
            bytes = bytes.subspan(taken);

            if (filled_ < pending_.size()) break;

            core_.process_block(pending_.data());
            filled_ = 0;
        }
    }

    Core core_;
    std::array<std::byte, 64> pending_{};
    std::size_t filled_ = 0;
    std::uint64_t length_ = 0;
};

// MD5 (RFC 1321): the words little-endian.
struct Md5 {
    static constexpr bool big = false;

    std::array<std::uint32_t, 4> state{0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u};

    // One block through the four rounds.
    void process_block(const std::byte* bytes) {
        std::array<std::uint32_t, 16> words{};

        for (std::size_t word = 0; word < 16; ++word)
            for (std::size_t one = 0; one < 4; ++one) words[word] |= std::to_integer<std::uint32_t>(bytes[4 * word + one]) << (8 * one);

        std::uint32_t a = state[0];
        std::uint32_t b = state[1];
        std::uint32_t c = state[2];
        std::uint32_t d = state[3];

        for (std::size_t step = 0; step < 64; ++step) {
            std::uint32_t mixed = 0;
            std::size_t which = 0;

            if (step < 16) {
                mixed = (b & c) | (~b & d);
                which = step;
            } else if (step < 32) {
                mixed = (d & b) | (~d & c);
                which = (5 * step + 1) % 16;
            } else if (step < 48) {
                mixed = b ^ c ^ d;
                which = (3 * step + 5) % 16;
            } else {
                mixed = c ^ (b | ~d);
                which = (7 * step) % 16;
            }

            const std::uint32_t moved = d;

            d = c;
            c = b;
            b += std::rotl(a + mixed + sines[step] + words[which], static_cast<int>(turns[step]));
            a = moved;
        }

        state[0] += a;
        state[1] += b;
        state[2] += c;
        state[3] += d;
    }

    // The sum, the words little-endian.
    [[nodiscard]] Bytes out() const {
        Bytes made;

        for (const std::uint32_t word : state)
            for (int one = 0; one < 4; ++one) made.push_back(static_cast<std::byte>((word >> (8 * one)) & 0xFFu));

        return made;
    }
};

// SHA-1 (FIPS 180-4, 6.1): the words big-endian.
struct Sha1 {
    static constexpr bool big = true;

    std::array<std::uint32_t, 5> state{0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};

    // One block through the eighty steps.
    void process_block(const std::byte* bytes) {
        std::array<std::uint32_t, 80> words{};

        for (std::size_t word = 0; word < 16; ++word)
            for (std::size_t one = 0; one < 4; ++one) words[word] = (words[word] << 8) | std::to_integer<std::uint32_t>(bytes[4 * word + one]);

        for (std::size_t word = 16; word < 80; ++word) words[word] = std::rotl(words[word - 3] ^ words[word - 8] ^ words[word - 14] ^ words[word - 16], 1);

        std::array<std::uint32_t, 5> v = state;

        for (std::size_t step = 0; step < 80; ++step) {
            std::uint32_t mixed = 0;
            std::uint32_t added = 0;

            if (step < 20) {
                mixed = (v[1] & v[2]) | (~v[1] & v[3]);
                added = 0x5A827999u;
            } else if (step < 40) {
                mixed = v[1] ^ v[2] ^ v[3];
                added = 0x6ED9EBA1u;
            } else if (step < 60) {
                mixed = (v[1] & v[2]) | (v[1] & v[3]) | (v[2] & v[3]);
                added = 0x8F1BBCDCu;
            } else {
                mixed = v[1] ^ v[2] ^ v[3];
                added = 0xCA62C1D6u;
            }

            v = {std::rotl(v[0], 5) + mixed + v[4] + added + words[step], v[0], std::rotl(v[1], 30), v[2], v[3]};
        }

        for (std::size_t one = 0; one < 5; ++one) state[one] += v[one];
    }

    // The sum, the words big-endian.
    [[nodiscard]] Bytes out() const {
        Bytes made;

        for (const std::uint32_t word : state)
            for (int one = 3; one >= 0; --one) made.push_back(static_cast<std::byte>((word >> (8 * one)) & 0xFFu));

        return made;
    }
};

// CRC-32 of zlib, four bytes big-endian as .sfv files write it.
class Crc32 final : public Machine {
public:
    // Continues the CRC over `bytes`.
    void feed(std::span<const std::byte> bytes) override { crc_ = inflating::crc32(crc_, bytes); }

    // The CRC.
    [[nodiscard]] Bytes done() override {
        Bytes made;

        for (int one = 3; one >= 0; --one) made.push_back(static_cast<std::byte>((crc_ >> (8 * one)) & 0xFFu));

        return made;
    }

private:
    std::uint32_t crc_ = 0;
};

// A digest of `tal::crypto`.
class Digest final : public Machine {
public:
    // The digest `which`.
    explicit Digest(crypto::Sum which) : summing_(which) {}

    // Takes in `bytes`.
    void feed(std::span<const std::byte> bytes) override { summing_.feed(bytes); }

    // The digest.
    [[nodiscard]] Bytes done() override { return summing_.done(); }

private:
    crypto::Summing summing_;
};

// The machine of the sum `kind`.
[[nodiscard]] std::unique_ptr<Machine> machine_of(Kind kind) {
    switch (kind) {
        case Kind::crc32: return std::make_unique<Crc32>();
        case Kind::md5: return std::make_unique<Blocked<Md5>>();
        case Kind::sha1: return std::make_unique<Blocked<Sha1>>();
        case Kind::sha256: return std::make_unique<Digest>(crypto::Sum::sha256);
        case Kind::sha512: return std::make_unique<Digest>(crypto::Sum::sha512);
    }

    return nullptr;
}

}

struct Checksums::Held {
    std::vector<std::unique_ptr<Machine>> machines;
};

// The sums `kinds`, in their order. Throws what `tal::crypto` throws when the system gives no
// SHA-256 or SHA-512.
Checksums::Checksums(std::span<const Kind> kinds) : held_(std::make_unique<Held>()) {
    for (const Kind kind : kinds) held_->machines.push_back(machine_of(kind));
}

Checksums::~Checksums() = default;

Checksums::Checksums(Checksums&& other) noexcept = default;

Checksums& Checksums::operator=(Checksums&& other) noexcept = default;

// Feeds `bytes` to every sum.
void Checksums::feed(std::span<const std::byte> bytes) {
    for (const std::unique_ptr<Machine>& one : held_->machines) one->feed(bytes);
}

// The sums of all that was fed, in the order they were asked for.
std::vector<Bytes> Checksums::done() {
    std::vector<Bytes> made;

    for (const std::unique_ptr<Machine>& one : held_->machines) made.push_back(one->done());

    return made;
}

}
