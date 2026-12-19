#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "tal/bytes.hpp"

#include "tal/testing.hpp"

#include "deflating.hpp"
#include "inflating.hpp"

// tal's own deflate in pieces: whatever the input (nothing, one byte, noise that does not pack,
// text that packs well, a byte repeated, noise and text by turns), the stream our inflater reads
// back to the byte, the same stream however the input is cut, each block in the shortest of its
// forms (noise stored, a few bytes over its size; text in codes of its own), and nothing taken
// once finished. Streams of this deflater were also read by zlib when it was written.

namespace {

using tal::Bytes;

// Bytes of noise, `size` of them, the same each time.
Bytes noise(std::size_t size) {
    Bytes made(size);
    std::uint32_t state = 7;

    for (std::byte& one : made) {
        state = state * 1664525u + 1013904223u;
        one = static_cast<std::byte>(state >> 24);
    }

    return made;
}

// Text of `size` bytes, words drawn from a few.
Bytes text(std::size_t size) {
    const std::vector<std::string> words{"Hercule ", "Poirot ", "Hastings ", "Japp ", "the ", "grey ", "cells ", "\n"};
    Bytes made;
    std::uint32_t state = 11;

    while (made.size() < size) {
        state = state * 1664525u + 1013904223u;

        for (const char one : words[(state >> 24) % words.size()]) made.push_back(static_cast<std::byte>(one));
    }

    made.resize(size);

    return made;
}

// `given` deflated, fed in pieces of `piece` bytes (all at once when 0).
Bytes deflated_in(const Bytes& given, std::size_t piece) {
    tal::deflating::Deflater deflater;
    Bytes made;

    for (std::size_t at = 0; at < given.size();) {
        const std::size_t much = piece == 0 ? given.size() - at : std::min(piece, given.size() - at);
        const Bytes some = deflater.feed(std::span{given}.subspan(at, much));

        made.insert(made.end(), some.begin(), some.end());
        at += much;
    }

    const Bytes rest = deflater.finish();

    made.insert(made.end(), rest.begin(), rest.end());

    return made;
}

// The raw stream `stream` inflated by tal's inflater, which must find its end.
Bytes inflated(const Bytes& stream) {
    tal::inflating::Inflater inflater{tal::inflating::Wrapping::raw};
    Bytes made = inflater.feed(stream);

    OUGHT(inflater.ended());

    return made;
}

}

// Every input read back to the byte, the stream the same however the input is cut (byte by byte
// only for the short ones, for time), noise stored, text and repeats packed well; a finished stream
// takes nothing more.
TRIAL("Deflate: in pieces, read back to the byte, each block in its shortest form") {
    Bytes mixed;

    for (int round = 0; round < 8; ++round) {
        const Bytes part = round % 2 == 0 ? noise(40000) : text(60000);

        mixed.insert(mixed.end(), part.begin(), part.end());
    }

    const std::vector<Bytes> inputs{Bytes{}, Bytes{std::byte{65}}, noise(300000), text(2000000), Bytes(1000000, std::byte{'a'}), mixed};

    for (const Bytes& one : inputs) {
        const Bytes whole = deflated_in(one, 0);

        OUGHT(inflated(whole) == one);
        if (one.size() <= 100000) OUGHT(deflated_in(one, 1) == whole);

        OUGHT(deflated_in(one, 7001) == whole);
        OUGHT(deflated_in(one, 65536) == whole);
    }

    SAME(inflated(deflated_in(text(200000), 1)), text(200000));
    OUGHT(deflated_in(noise(300000), 0).size() <= 300000 + 64);
    OUGHT(deflated_in(text(2000000), 0).size() < 2000000 / 7);
    OUGHT(deflated_in(Bytes(1000000, std::byte{'a'}), 0).size() < 2000);

    tal::deflating::Deflater deflater;

    (void)deflater.feed(text(10));
    (void)deflater.finish();

    THREW((void)deflater.feed(text(10)));
    THREW((void)deflater.finish());
}
