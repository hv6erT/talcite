#include "tagging.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>

#include "tal/bytes.hpp"
#include "tal/crypto.hpp"

// FLAC and Vorbis comments, ported from talcite-adapters' tags. FLAC is the "fLaC" signature
// followed by metadata blocks: STREAMINFO (properties), VORBIS_COMMENT (fields), PICTURE
// (pictures); the rest does not matter for the description. Vorbis comments are shared by FLAC, Ogg
// Vorbis, Opus and FLAC in Ogg, so `ogg.cpp` calls `read_vorbis`, `read_streaminfo` and
// `read_picture_block` from here.
//
// A Vorbis comment key is case-insensitive, so it is stored in upper case: "Artist" and "ARTIST"
// are one field. The METADATA_BLOCK_PICTURE comment (a picture in Ogg, a PICTURE block in base64)
// and the older COVERART with COVERARTMIME are pictures, not fields.
namespace tal::meta::tagging {

namespace {

// How many base64 characters to decode when only describing a picture from a comment: the block
// header (type, description, dimensions, data length) fits with room to spare; the whole value is
// decoded only for the picture whose bytes are asked for.
constexpr std::size_t glimpsed = 64 * 1024;

// The layout of `channels` channels of FLAC in their default order (RFC 9639, 9.1.3), as MediaInfo
// names it; none past eight.
[[nodiscard]] std::string flac_layout(unsigned channels) {
    static constexpr std::array<std::string_view, 8> layouts{"M", "L R", "L R C", "L R Ls Rs", "L R C Ls Rs", "L R C LFE Ls Rs", "L R C LFE Cb Ls Rs", "L R C LFE Lb Rb Ls Rs"};

    return channels >= 1 && channels <= layouts.size() ? std::string{layouts[channels - 1]} : std::string{};
}

// The layout a WAVEFORMATEXTENSIBLE_CHANNEL_MASK names, hexadecimal or decimal: its speakers in the
// order of their bits, as MediaInfo names them; none for a value that is no mask or names none.
[[nodiscard]] std::string masked_layout(std::string_view value) {
    static constexpr std::array<std::string_view, 18> speakers{"L", "R", "C", "LFE", "Lb", "Rb", "Lc", "Rc", "Cb", "Ls", "Rs", "Tc", "Tfl", "Tfc", "Tfr", "Tbl", "Tbc", "Tbr"};
    const bool hex = value.starts_with("0x") || value.starts_with("0X");
    std::uint32_t mask = 0;

    if (hex) value.remove_prefix(2);

    const auto [end, fault] = std::from_chars(value.data(), value.data() + value.size(), mask, hex ? 16 : 10);

    if (fault != std::errc{} || end != value.data() + value.size()) return {};

    std::string made;

    for (std::size_t bit = 0; bit < speakers.size(); ++bit)
        if ((mask >> bit & 1u) != 0) made += (made.empty() ? "" : " ") + std::string{speakers[bit]};

    return made;
}

// A picture embedded in a comment in base64: a PICTURE block or, for COVERART, bare picture bytes.
Task<void> read_encoded_picture(Walk& value, bool block, Gathered& out) {
    const std::uint64_t size = value.left();

    if (size > most_packet) co_return out.damage();

    const std::size_t much = out.wanting() ? static_cast<std::size_t>(size)
                                           : static_cast<std::size_t>(std::min<std::uint64_t>(size, glimpsed));
    const Bytes taken = co_await value.take(much);
    std::string coded = text::of(taken);

    coded.resize(coded.size() / 4 * 4);

    std::optional<Bytes> raw = crypto::unbase64(coded);

    if (!raw) co_return out.damage();

    if (block) {
        Held held{std::move(*raw)};
        Walk inner = co_await Walk::over(held);

        co_await read_picture_block(inner, out);

        co_return;
    }

    // COVERART: the picture size is the length after decoding the whole value, computed from the
    // base64 length without the padding.
    const std::size_t padded = coded.ends_with("==") ? 2 : coded.ends_with('=') ? 1 : 0;
    const std::size_t whole = static_cast<std::size_t>(size / 4 * 3) - (much == size ? padded : 0);

    Picture one{Role::front, image_type(*raw), {}, whole};

    if (out.pictured(std::move(one))) out.hand_over(std::move(*raw));
}

}

// The FLAC STREAMINFO block (34 bytes), shared with FLAC in Ogg: the shortest and the longest block
// in samples, the smallest and the largest frame in bytes (zero when the encoder did not know), the
// rate, channels (laid out as FLAC lays them out by default, `flac_layout`), depth, the number of
// samples (zero when unknown) and the MD5 of the decoded sound (zeros when the encoder did not
// compute it). FLAC is lossless, and its bitrate varies with the sound. The caller computes the
// bitrate, because only it knows where the metadata ends.
Task<void> read_streaminfo(Walk& block, Gathered& out) {
    co_await block.load(34);

    Blocking blocking;

    blocking.shortest = block.be16();
    blocking.longest = block.be16();
    blocking.smallest = block.be24();
    blocking.largest = block.be24();

    const std::uint64_t packed = block.be64();
    const Bytes md5 = block.bytes(16);

    if (block.spoiled()) co_return out.damage();

    const auto rate = static_cast<std::uint32_t>(packed >> 44);
    const auto channels = static_cast<std::uint16_t>(((packed >> 41) & 7u) + 1);
    const auto depth = static_cast<std::uint16_t>(((packed >> 36) & 31u) + 1);
    const std::uint64_t samples = packed & 0xFFFFFFFFFull;

    if (rate == 0) co_return out.damage();

    out.into.properties.rate = rate;
    out.into.properties.channels = channels;
    out.into.properties.depth = depth;
    out.lone.layout = flac_layout(channels);
    out.lone.blocking = blocking;
    out.lone.lossless = true;
    out.lone.bitrate_mode = BitrateMode::variable;

    if (std::any_of(md5.begin(), md5.end(), [](std::byte one) { return one != std::byte{0}; })) {
        std::array<std::byte, 16> sum{};

        std::copy(md5.begin(), md5.end(), sum.begin());
        out.lone.md5 = sum;
    }

    if (samples > 0) {
        out.lone.samples = samples;
        out.into.properties.duration = std::chrono::milliseconds{static_cast<std::int64_t>(samples * 1000 / rate)};
    }
}

// Vorbis comments (FLAC, Ogg Vorbis, Opus, FLAC in Ogg), starting at the vendor string length.
// The vendor string names the library that wrote the stream ("reference libFLAC 1.4.3 20230623"),
// so it is the encoder, unless one was found before it.
Task<void> read_vorbis(Walk& block, Gathered& out) {
    co_await block.load(4);

    const std::uint32_t vendor = block.le32();

    if (vendor <= most_text) {
        co_await block.load(vendor);

        std::string named = block.chars(vendor);

        while (!named.empty() && (named.back() == ' ' || named.back() == '\0')) named.pop_back();

        if (!block.spoiled() && out.lone.encoder.empty()) out.lone.encoder = std::move(named);
    } else {
        block.skip(vendor);
    }

    co_await block.load(4);

    const std::uint32_t count = block.le32();

    for (std::uint32_t which = 0; which < count && !block.spoiled() && !out.done(); ++which) {
        co_await block.load(4);

        const std::uint32_t size = block.le32();

        if (size > block.left()) {
            out.damage();

            break;
        }

        Walk comment = block.part(size);

        // The key runs up to the equals sign; no program writes a key longer than this piece. The
        // piece is read and the cursor set back past the equals sign.
        const std::uint64_t began = comment.at();
        const std::size_t seen = static_cast<std::size_t>(std::min<std::uint64_t>(size, 256));

        co_await comment.load(seen);

        const std::string head = text::of(comment.bytes(seen));
        const std::size_t equals = head.find('=');

        if (equals == std::string::npos || equals == 0) continue;

        const std::string key = upper(head.substr(0, equals));

        comment.seek(began + equals + 1);

        if (key == "METADATA_BLOCK_PICTURE") {
            co_await read_encoded_picture(comment, true, out);

            continue;
        }

        if (key == "COVERART") {
            co_await read_encoded_picture(comment, false, out);

            continue;
        }

        if (out.wanted || key == "COVERARTMIME" || comment.left() > most_text) continue;

        const Bytes value = co_await comment.take(static_cast<std::size_t>(comment.left()));

        if (std::string said = utf8(value); !said.empty()) out.add_field(Scheme::vorbis, key, std::move(said));
    }

    if (block.spoiled()) out.damage();
}

// A FLAC picture block, also found in a METADATA_BLOCK_PICTURE comment after base64 decoding.
Task<void> read_picture_block(Walk& block, Gathered& out) {
    co_await block.load(4 + 4);

    const std::uint32_t kind = block.be32();
    const std::uint32_t typed = block.be32();

    if (typed > 256) co_return out.damage();

    co_await block.load(typed + 4);

    std::string type = image_named(block.chars(typed));

    const std::uint32_t said = block.be32();

    if (said > most_text) co_return out.damage();

    const Bytes told = co_await block.take(said);
    std::string described = utf8(told);

    block.skip(16);

    co_await block.load(4);

    const std::uint32_t data = block.be32();

    if (block.spoiled()) co_return out.damage();

    if (!out.pictured({role_of(kind), std::move(type), std::move(described), data})) co_return;

    Bytes taken = co_await block.take(data);

    out.hand_over(std::move(taken));

    if (block.spoiled()) out.damage();
}

// Native FLAC, starting at "fLaC"; the layout of its channels the one its comment
// WAVEFORMATEXTENSIBLE_CHANNEL_MASK names (`masked_layout`), when it names one.
Task<void> read_flac(Walk& walk, Gathered& out) {
    walk.skip(4);

    out.into.type = "audio/flac";
    out.codec = "flac";

    bool last = false;

    while (!last && walk.left() >= 4 && !out.done()) {
        co_await walk.load(4);

        const std::uint8_t head = walk.u8();
        const std::uint32_t size = walk.be24();
        const std::uint8_t kind = head & 0x7F;

        last = (head & 0x80) != 0;

        if (kind == 127) co_return out.damage();

        if (size > walk.left()) out.damage();

        Walk block = walk.part(size);

        if (kind == 0) {
            co_await read_streaminfo(block, out);
        } else if (kind == 4) {
            if (size <= most_block) co_await read_vorbis(block, out);
        } else if (kind == 6) {
            co_await read_picture_block(block, out);
        }
    }

    if (walk.spoiled()) out.damage();

    for (const Field& one : out.into.fields)
        if (one.key == "WAVEFORMATEXTENSIBLE_CHANNEL_MASK")
            if (const std::string* said = std::get_if<std::string>(&one.value))
                if (std::string layout = masked_layout(*said); !layout.empty()) out.lone.layout = std::move(layout);

    const std::optional<std::chrono::milliseconds> lasting = out.into.properties.duration;

    if (lasting && lasting->count() > 0 && walk.end() > walk.at())
        out.into.properties.bitrate =
            static_cast<std::uint32_t>((walk.end() - walk.at()) * 8 * 1000 / static_cast<std::uint64_t>(lasting->count()));
}

}
