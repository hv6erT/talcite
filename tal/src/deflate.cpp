#include "deflating.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <queue>
#include <vector>

#include "tal/trouble.hpp"

// Our own deflate (RFC 1951), for what tal writes compressed: the thumbnails it keeps as PNG (in a
// zlib wrapper, RFC 1950) and the zip and gzip archives it writes (raw, in pieces). Matches of LZ77
// are found through chains of a hash of three bytes over a window of 32 KiB, each chain followed at
// most `longest_chain` links, so the time is linear in the input whatever it holds. The matches go
// into blocks of at most `block_tokens` symbols and `block_bytes` bytes of input, and each block is
// written in whichever of the three forms is shortest: its own Huffman codes (written in the block,
// lengths limited to 15 bits), the fixed codes, or stored as it is. It is checked by our own
// `Inflater`, which takes back what it gives, and against zlib in the trials.
namespace tal::deflating {

namespace {

constexpr std::size_t window = 32768;
constexpr std::size_t shortest = 3;
constexpr std::size_t longest = 258;
constexpr std::size_t longest_chain = 64;
constexpr std::size_t hash_bits = 15;
constexpr std::size_t block_tokens = 32768;
constexpr std::uint64_t block_bytes = 256 * 1024;
constexpr std::size_t stored_most = 65535;

// The first length of each length code (257 to 285) and how many extra bits follow it.
constexpr std::array<std::uint16_t, 29> length_base{3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
constexpr std::array<std::uint8_t, 29> length_extra{0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};

// The first distance of each distance code (0 to 29) and how many extra bits follow it.
constexpr std::array<std::uint16_t, 30> distance_base{1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
                                                      193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
constexpr std::array<std::uint8_t, 30> distance_extra{0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

// The order in which the lengths of the code of code lengths are written.
constexpr std::array<std::uint8_t, 19> length_order{16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

// A byte as an unsigned number.
[[nodiscard]] constexpr std::uint32_t sample(std::byte one) { return std::to_integer<std::uint32_t>(one); }

// The length code (0 to 28, for the symbols 257 to 285) of a match of `length` bytes.
[[nodiscard]] std::size_t length_code(std::size_t length) {
    std::size_t code = length_base.size() - 1;

    while (length_base[code] > length) --code;

    return code;
}

// The distance code (0 to 29) of a match `distance` bytes back.
[[nodiscard]] std::size_t distance_code(std::size_t distance) {
    std::size_t code = distance_base.size() - 1;

    while (distance_base[code] > distance) --code;

    return code;
}

// The length of the fixed code of the literal or length symbol `one`.
[[nodiscard]] int fixed_length(std::size_t one) { return one < 144 ? 8 : one < 256 ? 9 : one < 280 ? 7 : 8; }

// The fixed code of the literal or length symbol `one`, its highest bit first.
[[nodiscard]] std::uint32_t fixed_code(std::size_t one) {
    const auto symbol = static_cast<std::uint32_t>(one);

    return one < 144 ? 0x30 + symbol : one < 256 ? 0x190 + symbol - 144 : one < 280 ? symbol - 256 : 0xC0 + symbol - 280;
}

// The lengths of a Huffman code for symbols of the frequencies `counts`, none longer than `limit`:
// a symbol never seen gets none (0). Where the code Huffman builds is too deep, the counts are
// halved (none below 1) and the code built again, until it fits; the code is then near the best,
// and the lengths always make a whole code when two symbols or more are seen.
[[nodiscard]] std::vector<int> huffman_lengths(std::vector<std::uint64_t> counts, int limit) {
    std::vector<int> made(counts.size(), 0);

    for (;;) {
        struct Node {
            std::uint64_t weight;
            int left;
            int right;
        };

        std::vector<Node> nodes;
        using Waiting = std::pair<std::uint64_t, int>;
        std::priority_queue<Waiting, std::vector<Waiting>, std::greater<>> queue;

        for (std::size_t one = 0; one < counts.size(); ++one) {
            if (counts[one] == 0) continue;

            nodes.push_back(Node{counts[one], -1 - static_cast<int>(one), 0});
            queue.emplace(counts[one], static_cast<int>(nodes.size()) - 1);
        }

        std::fill(made.begin(), made.end(), 0);

        if (nodes.size() == 1) {
            made[static_cast<std::size_t>(-1 - nodes.front().left)] = 1;

            return made;
        }

        if (nodes.empty()) return made;

        while (queue.size() > 1) {
            const auto [first_weight, first] = queue.top();

            queue.pop();

            const auto [second_weight, second] = queue.top();

            queue.pop();
            nodes.push_back(Node{first_weight + second_weight, first, second});
            queue.emplace(first_weight + second_weight, static_cast<int>(nodes.size()) - 1);
        }

        int deepest = 0;
        std::vector<std::pair<int, int>> walk{{queue.top().second, 0}};

        while (!walk.empty()) {
            const auto [node, depth] = walk.back();

            walk.pop_back();

            if (nodes[static_cast<std::size_t>(node)].left < 0) {
                made[static_cast<std::size_t>(-1 - nodes[static_cast<std::size_t>(node)].left)] = depth;
                deepest = std::max(deepest, depth);

                continue;
            }

            walk.emplace_back(nodes[static_cast<std::size_t>(node)].left, depth + 1);
            walk.emplace_back(nodes[static_cast<std::size_t>(node)].right, depth + 1);
        }

        if (deepest <= limit) return made;

        for (std::uint64_t& count : counts)
            if (count != 0) count = std::max<std::uint64_t>(1, count / 2);
    }
}

// The canonical codes of the lengths `lengths` (RFC 1951, 3.2.2).
[[nodiscard]] std::vector<std::uint32_t> canonical(const std::vector<int>& lengths) {
    std::array<std::uint32_t, 16> counted{};
    std::array<std::uint32_t, 16> next{};
    std::vector<std::uint32_t> made(lengths.size(), 0);

    for (const int one : lengths)
        if (one > 0) ++counted[static_cast<std::size_t>(one)];

    std::uint32_t code = 0;

    for (std::size_t bits = 1; bits < 16; ++bits) {
        code = (code + counted[bits - 1]) << 1;
        next[bits] = code;
    }

    for (std::size_t one = 0; one < lengths.size(); ++one)
        if (lengths[one] > 0) made[one] = next[static_cast<std::size_t>(lengths[one])]++;

    return made;
}

// One symbol of the code of code lengths: a length (0 to 15) or a run (16 to 18) with its extra
// bits.
struct Run {
    std::uint8_t symbol = 0;
    std::uint8_t extra = 0;
};

// The lengths `lengths` written as the code of code lengths writes them: runs of a repeated length
// (16, 3 to 6 more), of zeros (17, 3 to 10; 18, 11 to 138), single lengths otherwise.
[[nodiscard]] std::vector<Run> runs_of(const std::vector<int>& lengths) {
    std::vector<Run> made;

    for (std::size_t at = 0; at < lengths.size();) {
        const int one = lengths[at];
        std::size_t same = 1;

        while (at + same < lengths.size() && lengths[at + same] == one) ++same;

        if (one == 0 && same >= 3) {
            const std::size_t take = std::min<std::size_t>(same, 138);

            made.push_back(take >= 11 ? Run{18, static_cast<std::uint8_t>(take - 11)} : Run{17, static_cast<std::uint8_t>(take - 3)});
            at += take;

            continue;
        }

        made.push_back(Run{static_cast<std::uint8_t>(one), 0});
        ++at;

        if (one == 0) continue;

        for (std::size_t left = same - 1; left >= 3;) {
            const std::size_t take = std::min<std::size_t>(left, 6);

            made.push_back(Run{16, static_cast<std::uint8_t>(take - 3)});
            at += take;
            left -= take;
        }
    }

    return made;
}

// The lengths `lengths` made a whole code where fewer than two symbols have one: the symbol used
// (or the first) and another get a code of one bit. A code of one symbol, or none, is no whole
// code, and zlib refuses such a code of code lengths.
void make_whole(std::vector<int>& lengths) {
    if (std::count_if(lengths.begin(), lengths.end(), [](int one) { return one > 0; }) >= 2) return;

    const auto used = static_cast<std::size_t>(std::find_if(lengths.begin(), lengths.end(), [](int one) { return one > 0; }) - lengths.begin());
    const std::size_t first = used < lengths.size() ? used : 0;

    std::fill(lengths.begin(), lengths.end(), 0);
    lengths[first] = 1;
    lengths[first == 0 ? 1 : 0] = 1;
}

// How many extra bits the run symbol `symbol` takes.
[[nodiscard]] int run_extra(std::uint8_t symbol) { return symbol == 16 ? 2 : symbol == 17 ? 3 : symbol == 18 ? 7 : 0; }

// The Adler-32 of the bytes, the check of zlib.
[[nodiscard]] std::uint32_t adler32(std::span<const std::byte> given) {
    std::uint32_t low = 1;
    std::uint32_t high = 0;

    for (const std::byte one : given) {
        low = (low + sample(one)) % 65521;
        high = (high + low) % 65521;
    }

    return (high << 16) | low;
}

}

// A raw deflate stream begun: nothing taken, nothing written.
Deflater::Deflater() : head_(std::size_t{1} << hash_bits, -1), previous_(window, -1) {}

// `given` taken in: what of the stream is ready, in whole bytes (a match needs what follows a
// place, so the last bytes wait for more, or for `finish`).
Bytes Deflater::feed(std::span<const std::byte> given) {
    if (finished_) throw Trouble{Kind::other, "The deflate stream is finished."};

    data_.insert(data_.end(), given.begin(), given.end());
    encode(false);

    return taken_out(false);
}

// The rest of the stream: everything taken encoded, the last block marked final, the last byte
// filled up with zeros.
Bytes Deflater::finish() {
    if (finished_) throw Trouble{Kind::other, "The deflate stream is finished."};

    encode(true);
    emit(true);
    finished_ = true;

    return taken_out(true);
}

// The hash of the three bytes at `place`; the caller made sure they are there.
std::size_t Deflater::hashed(std::uint64_t place) const {
    const std::uint32_t three = (sample(at(place)) << 16) | (sample(at(place + 1)) << 8) | sample(at(place + 2));

    return (three * 2654435761u) >> (32 - hash_bits);
}

// The place `place` entered into the chain of its hash, when three bytes are there.
void Deflater::remember(std::uint64_t place) {
    if (place + shortest > end()) return;

    const std::size_t key = hashed(place);

    previous_[place % window] = head_[key];
    head_[key] = static_cast<std::int64_t>(place);
}

// The bytes taken turned into matches and literals, each place matched as far as the chains find:
// up to the end when `last`, else while a whole longest match and the hash of its last place could
// still follow (so that the stream is the same however the input comes); a full block is written
// as it fills.
void Deflater::encode(bool last) {
    while (next_ < end() && (last || end() - next_ >= longest + shortest)) {
        std::size_t best = 0;
        std::size_t best_distance = 0;

        if (next_ + shortest <= end()) {
            std::int64_t candidate = head_[hashed(next_)];
            const auto most = static_cast<std::size_t>(std::min<std::uint64_t>(longest, end() - next_));

            for (std::size_t links = 0; candidate >= 0 && links < longest_chain; ++links) {
                const auto from = static_cast<std::uint64_t>(candidate);

                if (next_ - from > window || from < base_) break;

                std::size_t length = 0;

                while (length < most && at(from + length) == at(next_ + length)) ++length;

                if (length > best) {
                    best = length;
                    best_distance = static_cast<std::size_t>(next_ - from);

                    if (length == most) break;
                }

                const std::int64_t further = previous_[from % window];

                if (further >= candidate) break;

                candidate = further;
            }
        }

        if (best >= shortest) {
            tokens_.push_back(Token{static_cast<std::uint16_t>(best), static_cast<std::uint16_t>(best_distance), 0});

            for (std::size_t one = 0; one < best; ++one) remember(next_ + one);

            next_ += best;
        } else {
            tokens_.push_back(Token{0, 0, static_cast<std::uint8_t>(sample(at(next_)))});
            remember(next_);
            ++next_;
        }

        if (tokens_.size() >= block_tokens || next_ - block_ >= block_bytes) emit(false);
    }

    trim();
}

// The bytes no longer needed let go: those before both the window behind the next place and the
// block not yet written (stored, a block needs its bytes), once there are enough of them.
void Deflater::trim() {
    const std::uint64_t keep = std::min(block_, next_ > window ? next_ - window : 0);

    if (keep <= base_ || keep - base_ < block_bytes) return;

    data_.erase(data_.begin(), data_.begin() + static_cast<std::ptrdiff_t>(keep - base_));
    base_ = keep;
}

// The block of the matches gathered written, final when `last`, in whichever form is shortest: its
// own codes, the fixed codes, or stored (in pieces of at most 65,535 bytes).
void Deflater::emit(bool last) {
    std::vector<std::uint64_t> literal_counts(286, 0);
    std::vector<std::uint64_t> distance_counts(30, 0);
    std::uint64_t extra_bits = 0;

    for (const Token& one : tokens_) {
        if (one.length == 0) {
            ++literal_counts[one.literal];

            continue;
        }

        const std::size_t code = length_code(one.length);
        const std::size_t far = distance_code(one.distance);

        ++literal_counts[257 + code];
        ++distance_counts[far];
        extra_bits += length_extra[code] + distance_extra[far];
    }

    ++literal_counts[256];

    std::vector<int> literal_lengths = huffman_lengths(literal_counts, 15);
    std::vector<int> distance_lengths = huffman_lengths(distance_counts, 15);

    make_whole(literal_lengths);
    make_whole(distance_lengths);

    std::size_t literals = 286;

    while (literals > 257 && literal_lengths[literals - 1] == 0) --literals;

    std::size_t distances = 30;

    while (distances > 1 && distance_lengths[distances - 1] == 0) --distances;

    std::vector<int> joined(literal_lengths.begin(), literal_lengths.begin() + static_cast<std::ptrdiff_t>(literals));

    joined.insert(joined.end(), distance_lengths.begin(), distance_lengths.begin() + static_cast<std::ptrdiff_t>(distances));

    const std::vector<Run> runs = runs_of(joined);
    std::vector<std::uint64_t> run_counts(19, 0);

    for (const Run& one : runs) ++run_counts[one.symbol];

    std::vector<int> run_lengths = huffman_lengths(run_counts, 7);

    make_whole(run_lengths);
    std::size_t told = 19;

    while (told > 4 && run_lengths[length_order[told - 1]] == 0) --told;

    std::uint64_t dynamic = 3 + 5 + 5 + 4 + 3 * told + extra_bits;
    std::uint64_t fixed = 3 + extra_bits;

    for (const Run& one : runs) dynamic += static_cast<std::uint64_t>(run_lengths[one.symbol] + run_extra(one.symbol));

    for (std::size_t one = 0; one < 286; ++one) {
        dynamic += literal_counts[one] * static_cast<std::uint64_t>(literal_lengths[one]);
        fixed += literal_counts[one] * static_cast<std::uint64_t>(fixed_length(one));
    }

    for (std::size_t one = 0; one < 30; ++one) {
        dynamic += distance_counts[one] * static_cast<std::uint64_t>(distance_lengths[one]);
        fixed += distance_counts[one] * 5;
    }

    const std::uint64_t raw = next_ - block_;
    const std::uint64_t pieces = std::max<std::uint64_t>(1, (raw + stored_most - 1) / stored_most);
    const std::uint64_t stored = pieces * (3 + 7 + 32) + 8 * raw;

    if (stored < dynamic && stored < fixed) {
        for (std::uint64_t piece = 0; piece < pieces; ++piece) {
            const std::uint64_t from = block_ + piece * stored_most;
            const auto much = static_cast<std::uint32_t>(std::min<std::uint64_t>(stored_most, next_ - from));

            put(last && piece + 1 == pieces ? 1 : 0, 1);
            put(0, 2);
            align();
            put(much, 16);
            put(~much & 0xFFFF, 16);

            for (std::uint64_t one = 0; one < much; ++one) out_.push_back(at(from + one));
        }
    } else {
        const bool own = dynamic < fixed;
        std::vector<std::uint32_t> literal_codes;
        std::vector<std::uint32_t> distance_codes;

        put(last ? 1 : 0, 1);
        put(own ? 2 : 1, 2);

        if (own) {
            const std::vector<std::uint32_t> run_codes = canonical(run_lengths);

            put(static_cast<std::uint32_t>(literals - 257), 5);
            put(static_cast<std::uint32_t>(distances - 1), 5);
            put(static_cast<std::uint32_t>(told - 4), 4);

            for (std::size_t one = 0; one < told; ++one) put(static_cast<std::uint32_t>(run_lengths[length_order[one]]), 3);

            for (const Run& one : runs) {
                put_code(run_codes[one.symbol], run_lengths[one.symbol]);
                put(one.extra, run_extra(one.symbol));
            }

            literal_codes = canonical(literal_lengths);
            distance_codes = canonical(distance_lengths);
        } else {
            for (std::size_t one = 0; one < 286; ++one) {
                literal_codes.push_back(fixed_code(one));
                literal_lengths[one] = fixed_length(one);
            }

            distance_codes.resize(30);
            distance_lengths.assign(30, 5);

            for (std::size_t one = 0; one < 30; ++one) distance_codes[one] = static_cast<std::uint32_t>(one);
        }

        for (const Token& one : tokens_) {
            if (one.length == 0) {
                put_code(literal_codes[one.literal], literal_lengths[one.literal]);

                continue;
            }

            const std::size_t code = length_code(one.length);
            const std::size_t far = distance_code(one.distance);

            put_code(literal_codes[257 + code], literal_lengths[257 + code]);
            put(static_cast<std::uint32_t>(one.length - length_base[code]), length_extra[code]);
            put_code(distance_codes[far], distance_lengths[far]);
            put(static_cast<std::uint32_t>(one.distance - distance_base[far]), distance_extra[far]);
        }

        put_code(literal_codes[256], literal_lengths[256]);
    }

    tokens_.clear();
    block_ = next_;
}

// Appends the `many` lowest bits of `value`, the lowest first.
void Deflater::put(std::uint32_t value, int many) {
    for (int one = 0; one < many; ++one) {
        if (filled_ == 0) out_.push_back(std::byte{0});

        if (((value >> one) & 1u) != 0) out_.back() |= static_cast<std::byte>(1u << filled_);

        filled_ = (filled_ + 1) % 8;
    }
}

// Appends a Huffman code of `many` bits, whose highest bit goes first.
void Deflater::put_code(std::uint32_t value, int many) {
    for (int one = many - 1; one >= 0; --one) put((value >> one) & 1u, 1);
}

// The bits filled up to the next whole byte with zeros.
void Deflater::align() { filled_ = 0; }

// The bytes written so far handed over: all of them when `whole`, else all but a byte still being
// filled.
Bytes Deflater::taken_out(bool whole) {
    Bytes made;

    if (whole || filled_ == 0) {
        made.swap(out_);
        filled_ = 0;

        return made;
    }

    const std::byte partial = out_.back();

    out_.pop_back();
    made.swap(out_);
    out_.push_back(partial);

    return made;
}

// The bytes compressed into a zlib stream: its header (deflate, window of 32 KiB), the deflate
// stream, and the Adler-32 of the bytes.
Bytes deflated(std::span<const std::byte> given) {
    Deflater deflater;
    Bytes made{std::byte{0x78}, std::byte{0x01}};
    const Bytes body = deflater.feed(given);
    const Bytes rest = deflater.finish();

    made.insert(made.end(), body.begin(), body.end());
    made.insert(made.end(), rest.begin(), rest.end());

    const std::uint32_t check = adler32(given);

    for (int shift = 24; shift >= 0; shift -= 8) made.push_back(static_cast<std::byte>((check >> shift) & 0xFF));

    return made;
}

}
