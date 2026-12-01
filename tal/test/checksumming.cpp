#include <algorithm>
#include <array>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "tal/bytes.hpp"
#include "tal/checksums.hpp"

#include "tal/testing.hpp"

// Trials of the checksums for comparing files: each sum against the check values of its standard
// (RFC 1321 for MD5, FIPS 180-2's examples for SHA-1, SHA-256 and SHA-512, the catalogue's
// "123456789" for CRC-32), fed whole and in pieces of every size, and several sums fed together.

namespace {

namespace checksums = tal::checksums;

using tal::Bytes;
using checksums::Kind;

// The bytes of `text`.
[[nodiscard]] Bytes bytes_of(std::string_view text) {
    Bytes made(text.size());

    std::transform(text.begin(), text.end(), made.begin(), [](char one) { return static_cast<std::byte>(one); });

    return made;
}

// `sum` in lower-case hexadecimal.
[[nodiscard]] std::string hexed(const Bytes& sum) {
    std::string made;

    for (const std::byte one : sum) {
        made += "0123456789abcdef"[std::to_integer<unsigned>(one) >> 4];
        made += "0123456789abcdef"[std::to_integer<unsigned>(one) & 15u];
    }

    return made;
}

// The sum `kind` of `text` fed `step` bytes at a time.
[[nodiscard]] std::string summed(Kind kind, std::string_view text, std::size_t step) {
    const Bytes raw = bytes_of(text);
    const std::array<Kind, 1> kinds{kind};
    checksums::Checksums sum{kinds};

    for (std::size_t at = 0; at < raw.size(); at += step) sum.feed(std::span<const std::byte>{raw}.subspan(at, std::min(step, raw.size() - at)));

    return hexed(sum.done().front());
}

const std::string digits = "12345678901234567890123456789012345678901234567890123456789012345678901234567890";
const std::string pairs = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";

}

TRIAL("Checksums: CRC-32 of the catalogue, big-endian as .sfv writes it") {
    SAME(summed(Kind::crc32, "123456789", 1), std::string{"cbf43926"});
    SAME(summed(Kind::crc32, "123456789", 4), std::string{"cbf43926"});
    SAME(summed(Kind::crc32, "", 1), std::string{"00000000"});
}

TRIAL("Checksums: MD5 gives the values of RFC 1321, fed whole or in pieces") {
    SAME(summed(Kind::md5, "", 1), std::string{"d41d8cd98f00b204e9800998ecf8427e"});
    SAME(summed(Kind::md5, "abc", 1), std::string{"900150983cd24fb0d6963f7d28e17f72"});
    SAME(summed(Kind::md5, "message digest", 5), std::string{"f96b697d7cb7938d525a2f31aaf161d0"});
    SAME(summed(Kind::md5, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789", 7), std::string{"d174ab98d277d9f5a5611c2c9f419d9f"});
    SAME(summed(Kind::md5, digits, 80), std::string{"57edf4a22be3c955ac49da2e2107b67a"});
    SAME(summed(Kind::md5, digits, 3), std::string{"57edf4a22be3c955ac49da2e2107b67a"});
}

TRIAL("Checksums: SHA-1 gives the values of FIPS 180-2, a million a's among them") {
    SAME(summed(Kind::sha1, "", 1), std::string{"da39a3ee5e6b4b0d3255bfef95601890afd80709"});
    SAME(summed(Kind::sha1, "abc", 1), std::string{"a9993e364706816aba3e25717850c26c9cd0d89d"});
    SAME(summed(Kind::sha1, pairs, 56), std::string{"84983e441c3bd26ebaae4aa1f95129e5e54670f1"});
    SAME(summed(Kind::sha1, pairs, 9), std::string{"84983e441c3bd26ebaae4aa1f95129e5e54670f1"});
    SAME(summed(Kind::sha1, std::string(1000000, 'a'), 4096), std::string{"34aa973cd4c4daa4f61eeb2bdbad27316534016f"});
}

TRIAL("Checksums: SHA-256 and SHA-512 of the system give the values of FIPS 180-2") {
    SAME(summed(Kind::sha256, "abc", 1), std::string{"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"});
    SAME(summed(Kind::sha512, "abc", 2),
         std::string{"ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f"});
}

TRIAL("Checksums: several sums fed the same bytes come back in the order asked, a moved one too") {
    const std::array<Kind, 5> kinds{Kind::sha512, Kind::crc32, Kind::sha1, Kind::md5, Kind::sha256};
    checksums::Checksums first{kinds};
    const Bytes raw = bytes_of("abc");

    first.feed(raw);

    checksums::Checksums moved = std::move(first);
    const std::vector<Bytes> got = moved.done();

    SAME(got.size(), std::size_t{5});
    SAME(hexed(got[1]), summed(Kind::crc32, "abc", 3));
    SAME(hexed(got[2]), std::string{"a9993e364706816aba3e25717850c26c9cd0d89d"});
    SAME(hexed(got[3]), std::string{"900150983cd24fb0d6963f7d28e17f72"});
    SAME(hexed(got[4]), std::string{"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"});
    SAME(hexed(got[0]).substr(0, 8), std::string{"ddaf35a1"});
    OUGHT(checksums::Checksums{std::span<const Kind>{}}.done().empty());
}
