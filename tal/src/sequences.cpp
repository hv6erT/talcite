#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tagging.hpp"

// The parameter sets of a picture stream, where a transport stream keeps what MP4 and Matroska keep
// in their headers: the sequence parameter set of H.264 (ITU-T H.264 7.3.2.1) and of HEVC (ITU-T
// H.265 7.3.2.2), with their VUI, and the sequence header of MPEG-2 and MPEG-1 (ISO/IEC 13818-2
// 6.2.2) with its extension. The stream is in the byte stream format of Annex B: NAL units or start
// codes after 00 00 01.
//
// They give the size (after cropping), the bit depth, the chroma subsampling, the profile and the
// level, and from the VUI the shape of a pixel (hence the display aspect), the colours with their
// transfer and the frame rate of the timing information. What the stream does not say stays as it
// was.
//
// The first frame of a picture, or the decoder configuration of MP4 and Matroska, may carry the
// text its encoder writes into an SEI message of unregistered user data (x264, x265): the encoder
// and its settings, written as MediaInfo writes them; and the SEI messages of HDR10, the mastering
// display and the light levels. What the configuration's parameter sets say goes under what the
// container says. And the record of Dolby Vision's configuration (dvcC, dvvC, dvwC), which Matroska
// and MP4 carry beside the stream, is read here too.
namespace tal::meta::tagging {

namespace {

// The shape of a pixel by aspect_ratio_idc of H.264 and HEVC (Table E-1), from 1.
constexpr std::array<std::pair<unsigned, unsigned>, 16> pixel_shapes{{{1, 1},
                                                                      {12, 11},
                                                                      {10, 11},
                                                                      {16, 11},
                                                                      {40, 33},
                                                                      {24, 11},
                                                                      {20, 11},
                                                                      {32, 11},
                                                                      {80, 33},
                                                                      {18, 11},
                                                                      {15, 11},
                                                                      {64, 33},
                                                                      {160, 99},
                                                                      {4, 3},
                                                                      {3, 2},
                                                                      {2, 1}}};

// The frame rates of MPEG-2 by frame_rate_code, from 1.
constexpr std::array<std::pair<std::uint32_t, std::uint32_t>, 8> mpeg_rates{{{24000, 1001}, {24, 1}, {25, 1}, {30000, 1001}, {30, 1}, {50, 1}, {60000, 1001}, {60, 1}}};

// The most characters of an encoder's settings kept.
constexpr std::size_t most_settings = 4096;

// The largest picture side believed: 65535 pixels.
constexpr std::uint64_t widest = 0xFFFF;

// The NAL units, or for MPEG-2 the start codes, of a byte stream: the bytes after each 00 00 01 up
// to the next one.
[[nodiscard]] std::vector<std::span<const std::byte>> units_of(std::span<const std::byte> stream) {
    std::vector<std::size_t> starts;

    for (std::size_t at = 0; at + 3 <= stream.size(); ++at)
        if (stream[at] == std::byte{0} && stream[at + 1] == std::byte{0} && stream[at + 2] == std::byte{1}) starts.push_back(at + 3);

    std::vector<std::span<const std::byte>> made;

    for (std::size_t one = 0; one < starts.size(); ++one) {
        const std::size_t end = one + 1 < starts.size() ? starts[one + 1] - 3 : stream.size();

        made.push_back(stream.subspan(starts[one], end - starts[one]));
    }

    return made;
}

// The chroma subsampling by chroma_format_idc.
[[nodiscard]] std::string chroma_named(std::uint32_t code) {
    constexpr std::array<std::string_view, 4> named{"4:0:0", "4:2:0", "4:2:2", "4:4:4"};

    return code < named.size() ? std::string{named[code]} : std::string{};
}

// The size of a picture after cropping, given when it is believed.
void set_cropped_size(std::uint64_t wide, std::uint64_t high, Stream& made) {
    if (wide == 0 || high == 0 || wide > widest || high > widest) return;

    made.width = static_cast<std::uint32_t>(wide);
    made.height = static_cast<std::uint32_t>(high);
}

// The part of a VUI common to H.264 and HEVC up to the chroma location: the shape of a pixel,
// which with the size gives the display aspect, and the colours (with the full range and the
// transfer they make). Leaves `bits` after chroma_loc_info.
void read_common_vui(Bits& bits, Stream& made) {
    std::pair<std::uint64_t, std::uint64_t> pixel{1, 1};

    if (bits.flag()) {
        const auto code = static_cast<unsigned>(bits.read(8));

        if (code == 255) {
            pixel.first = bits.read(16);
            pixel.second = bits.read(16);
        } else if (code >= 1 && code <= pixel_shapes.size()) {
            pixel = pixel_shapes[code - 1];
        }
    }

    if (bits.flag()) bits.skip(1);

    if (bits.flag()) {
        bits.skip(3);

        const bool full = bits.flag();

        if (bits.flag()) {
            Colour colour;
            const auto primaries = static_cast<std::uint8_t>(bits.read(8));
            const auto transfer = static_cast<std::uint8_t>(bits.read(8));
            const auto matrix = static_cast<std::uint8_t>(bits.read(8));

            colour.primaries = primaries;
            colour.transfer = transfer;
            colour.matrix = matrix;
            colour.full_range = full;

            if (!bits.spoiled()) {
                made.colour = colour;
                made.transfer = transfer_of(transfer);
            }
        }
    }

    if (bits.flag()) {
        (void)bits.golomb();
        (void)bits.golomb();
    }

    if (!bits.spoiled() && made.width && made.height)
        made.aspect = reduced(std::uint64_t{*made.width} * pixel.first, std::uint64_t{*made.height} * pixel.second);
}

// The scaling list of H.264 (7.3.2.1.1.1): `size` deltas, until the next scale is zero.
void skip_avc_scaling(Bits& bits, unsigned size) {
    std::int64_t last = 8;
    std::int64_t next = 8;

    for (unsigned one = 0; one < size && !bits.spoiled(); ++one) {
        if (next != 0) next = ((last + bits.signed_golomb()) % 256 + 256) % 256;

        last = next == 0 ? last : next;
    }
}

// The sequence parameter set of H.264 (after its NAL header, without emulation prevention), with
// the frames of reference and the scan: progressive frames, fields (interlaced), or frames whose
// pairs of macroblocks may be fields (MBAFF).
void read_avc_sequence(std::span<const std::byte> payload, Stream& made) {
    Bits bits{payload};
    const auto profile = static_cast<unsigned>(bits.read(8));
    const auto constraints = static_cast<unsigned>(bits.read(8));
    const auto level = static_cast<unsigned>(bits.read(8));
    std::uint32_t chroma = 1;
    std::uint32_t depth = 0;

    (void)bits.golomb();

    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 || profile == 83 || profile == 86 || profile == 118 ||
        profile == 128 || profile == 138 || profile == 139 || profile == 134 || profile == 135) {
        chroma = bits.golomb();

        if (chroma == 3) bits.skip(1);

        depth = bits.golomb();
        (void)bits.golomb();
        bits.skip(1);

        if (bits.flag())
            for (unsigned list = 0; list < (chroma == 3 ? 12u : 8u); ++list)
                if (bits.flag()) skip_avc_scaling(bits, list < 6 ? 16 : 64);
    }

    (void)bits.golomb();

    const std::uint32_t order = bits.golomb();

    if (order == 0) {
        (void)bits.golomb();
    } else if (order == 1) {
        bits.skip(1);
        (void)bits.signed_golomb();
        (void)bits.signed_golomb();

        const std::uint32_t cycle = bits.golomb();

        for (std::uint32_t one = 0; one < cycle && !bits.spoiled(); ++one) (void)bits.signed_golomb();
    }

    const std::uint32_t references = bits.golomb();

    bits.skip(1);

    const std::uint64_t across = std::uint64_t{bits.golomb()} + 1;
    const std::uint64_t down = std::uint64_t{bits.golomb()} + 1;
    const bool frames = bits.flag();
    const bool adaptive = !frames && bits.flag();

    bits.skip(1);

    std::uint64_t left = 0;
    std::uint64_t right = 0;
    std::uint64_t top = 0;
    std::uint64_t bottom = 0;

    if (bits.flag()) {
        left = bits.golomb();
        right = bits.golomb();
        top = bits.golomb();
        bottom = bits.golomb();
    }

    if (bits.spoiled() || chroma > 3) return;

    const std::uint64_t unit_across = chroma == 0 || chroma == 3 ? 1 : 2;
    const std::uint64_t unit_down = (chroma == 1 ? 2 : 1) * (frames ? 1 : 2);
    const std::uint64_t wide = across * 16;
    const std::uint64_t high = down * 16 * (frames ? 1 : 2);

    if (unit_across * (left + right) < wide && unit_down * (top + bottom) < high) set_cropped_size(wide - unit_across * (left + right), high - unit_down * (top + bottom), made);

    made.depth = static_cast<std::uint16_t>(8 + std::min<std::uint32_t>(depth, 8));
    made.chroma = chroma_named(chroma);
    made.references = static_cast<std::uint8_t>(std::min<std::uint32_t>(references, 255));
    made.scan = frames ? Scan::progressive : adaptive ? Scan::mbaff : Scan::interlaced;

    if (std::string name = avc_named(profile, constraints, level); !name.empty()) made.profile = std::move(name);

    if (!bits.flag()) return;

    read_common_vui(bits, made);

    if (!bits.flag()) return;

    const std::uint64_t tick = bits.read(32);
    const std::uint64_t scale = bits.read(32);
    const bool fixed = bits.flag();

    if (bits.spoiled() || tick == 0 || scale == 0) return;

    made.frame_rate = frame_rate_of(static_cast<double>(scale) / static_cast<double>(2 * tick));

    if (fixed) made.constant_rate = true;
}

// One short-term reference picture set of HEVC (7.3.7) in the SPS, number `index`, its count of
// pictures entered in `counts`: predicted from the set before it, or listed.
void read_short_term_set(Bits& bits, std::size_t index, std::vector<std::uint32_t>& counts) {
    if (index != 0 && bits.flag()) {
        bits.skip(1);
        (void)bits.golomb();

        std::uint32_t made = 0;

        for (std::uint32_t one = 0; one <= counts[index - 1] && !bits.spoiled(); ++one) {
            const bool used = bits.flag();
            const bool kept = used || bits.flag();

            if (kept) ++made;
        }

        counts.push_back(made);

        return;
    }

    const std::uint32_t before = bits.golomb();
    const std::uint32_t after = bits.golomb();

    if (before > 16 || after > 16) {
        bits.skip(bits.left() + 1);

        return;
    }

    for (std::uint32_t one = 0; one < before + after; ++one) {
        (void)bits.golomb();
        bits.skip(1);
    }

    counts.push_back(before + after);
}

// The scaling list data of HEVC (7.3.4), passed.
void skip_hevc_scaling(Bits& bits) {
    for (unsigned size = 0; size < 4; ++size) {
        for (unsigned matrix = 0; matrix < 6; matrix += size == 3 ? 3 : 1) {
            if (!bits.flag()) {
                (void)bits.golomb();

                continue;
            }

            const unsigned many = std::min(64u, 1u << (4 + (size << 1)));

            if (size > 1) (void)bits.signed_golomb();

            for (unsigned one = 0; one < many && !bits.spoiled(); ++one) (void)bits.signed_golomb();
        }
    }
}

// The sequence parameter set of HEVC (after its two-byte NAL header, without emulation
// prevention): the profile, tier and level, the size after the conformance window, the depth and
// chroma, then through the coding parameters and the reference picture sets to the VUI.
void read_hevc_sequence(std::span<const std::byte> payload, Stream& made) {
    Bits bits{payload};

    bits.skip(4);

    const auto layers = static_cast<unsigned>(bits.read(3));

    bits.skip(1 + 2);

    const bool high = bits.flag();
    const auto profile = static_cast<unsigned>(bits.read(5));

    bits.skip(32 + 4 + 43 + 1);

    const auto level = static_cast<unsigned>(bits.read(8));
    std::array<bool, 8> profiled_layer{};
    std::array<bool, 8> levelled_layer{};

    for (unsigned one = 0; one < layers; ++one) {
        profiled_layer[one] = bits.flag();
        levelled_layer[one] = bits.flag();
    }

    if (layers > 0) bits.skip(2 * (8 - layers));

    for (unsigned one = 0; one < layers; ++one) {
        if (profiled_layer[one]) bits.skip(88);

        if (levelled_layer[one]) bits.skip(8);
    }

    (void)bits.golomb();

    const std::uint32_t chroma = bits.golomb();

    if (chroma == 3) bits.skip(1);

    const std::uint64_t wide = bits.golomb();
    const std::uint64_t high_side = bits.golomb();
    std::uint64_t left = 0;
    std::uint64_t right = 0;
    std::uint64_t top = 0;
    std::uint64_t bottom = 0;

    if (bits.flag()) {
        left = bits.golomb();
        right = bits.golomb();
        top = bits.golomb();
        bottom = bits.golomb();
    }

    const std::uint32_t depth = bits.golomb();

    (void)bits.golomb();

    const std::uint32_t order_bits = bits.golomb() + 4;

    if (bits.spoiled() || chroma > 3) return;

    const std::uint64_t unit_across = chroma == 1 || chroma == 2 ? 2 : 1;
    const std::uint64_t unit_down = chroma == 1 ? 2 : 1;

    if (unit_across * (left + right) < wide && unit_down * (top + bottom) < high_side)
        set_cropped_size(wide - unit_across * (left + right), high_side - unit_down * (top + bottom), made);

    made.depth = static_cast<std::uint16_t>(8 + std::min<std::uint32_t>(depth, 8));
    made.chroma = chroma_named(chroma);

    if (std::string name = hevc_named(profile, high, level); !name.empty()) made.profile = std::move(name);

    const bool ordering = bits.flag();

    for (unsigned one = ordering ? 0 : layers; one <= layers; ++one) {
        (void)bits.golomb();
        (void)bits.golomb();
        (void)bits.golomb();
    }

    for (int one = 0; one < 6; ++one) (void)bits.golomb();

    if (bits.flag() && bits.flag()) skip_hevc_scaling(bits);

    bits.skip(2);

    if (bits.flag()) {
        bits.skip(8);
        (void)bits.golomb();
        (void)bits.golomb();
        bits.skip(1);
    }

    const std::uint32_t sets = bits.golomb();

    if (sets > 64) return;

    std::vector<std::uint32_t> counts;

    for (std::uint32_t one = 0; one < sets && !bits.spoiled(); ++one) read_short_term_set(bits, one, counts);

    if (bits.flag()) {
        const std::uint32_t long_term = bits.golomb();

        if (long_term > 32 || order_bits > 16) return;

        for (std::uint32_t one = 0; one < long_term; ++one) bits.skip(order_bits + 1);
    }

    bits.skip(2);

    if (bits.spoiled() || !bits.flag()) return;

    read_common_vui(bits, made);
    bits.skip(3);

    if (bits.flag())
        for (int one = 0; one < 4; ++one) (void)bits.golomb();

    if (!bits.flag()) return;

    const std::uint64_t tick = bits.read(32);
    const std::uint64_t scale = bits.read(32);

    if (bits.spoiled() || tick == 0 || scale == 0) return;

    made.frame_rate = frame_rate_of(static_cast<double>(scale) / static_cast<double>(tick));
}

// The sequence header of MPEG-2 or MPEG-1 and the sequence extension of MPEG-2: the size, the
// display aspect (of MPEG-2's aspect_ratio_information), the frame rate, the profile and level
// and the chroma subsampling.
void read_mpeg_sequence(const std::vector<std::span<const std::byte>>& units, Stream& made) {
    const bool second = made.codec == "mpeg2";
    std::optional<Bits> header;
    std::optional<Bits> extension;

    for (const std::span<const std::byte> one : units) {
        if (one.empty()) continue;

        if (one[0] == std::byte{0xB3} && !header) header.emplace(one.subspan(1));
        else if (one[0] == std::byte{0xB5} && one.size() > 1 && (std::to_integer<unsigned>(one[1]) >> 4) == 1 && header && !extension) extension.emplace(one.subspan(1));
    }

    if (!header) return;

    std::uint64_t wide = header->read(12);
    std::uint64_t high = header->read(12);
    const auto shape = static_cast<unsigned>(header->read(4));
    const auto rate = static_cast<unsigned>(header->read(4));

    if (header->spoiled()) return;

    std::uint32_t chroma = 1;

    if (second && extension) {
        extension->skip(4);

        const auto profile_level = static_cast<unsigned>(extension->read(8));

        extension->skip(1);
        chroma = static_cast<std::uint32_t>(extension->read(2));
        wide |= extension->read(2) << 12;
        high |= extension->read(2) << 12;

        constexpr std::array<std::string_view, 8> profiles{"", "High", "Spatial", "SNR", "Main", "Simple", "", ""};
        const std::string_view level = (profile_level & 0x0Fu) == 4 ? "High" : (profile_level & 0x0Fu) == 6 ? "High 1440" : (profile_level & 0x0Fu) == 8 ? "Main" : (profile_level & 0x0Fu) == 10 ? "Low" : "";
        const std::string_view profile = (profile_level & 0x80u) != 0 ? std::string_view{} : profiles[profile_level >> 4 & 0x07u];

        if (!extension->spoiled() && !profile.empty() && !level.empty()) made.profile = std::string{profile} + "@" + std::string{level};
    }

    set_cropped_size(wide, high, made);
    made.depth = 8;
    made.chroma = chroma_named(chroma);

    if (rate >= 1 && rate <= mpeg_rates.size()) made.frame_rate = Ratio{mpeg_rates[rate - 1].first, mpeg_rates[rate - 1].second};

    if (!second || !made.width || !made.height) return;

    if (shape == 1) made.aspect = reduced(*made.width, *made.height);
    else if (shape == 2) made.aspect = Ratio{4, 3};
    else if (shape == 3) made.aspect = Ratio{16, 9};
    else if (shape == 4) made.aspect = Ratio{221, 100};
}

// The units of a frame: NAL units after start codes (Annex B) when `length_size` is zero, else
// each after its length in `length_size` bytes (as MP4 and Matroska store them).
[[nodiscard]] std::vector<std::span<const std::byte>> nals_of(std::span<const std::byte> frame, unsigned length_size) {
    if (length_size == 0) return units_of(frame);

    std::vector<std::span<const std::byte>> made;

    for (std::size_t at = 0; at + length_size <= frame.size();) {
        std::size_t length = 0;

        for (unsigned one = 0; one < length_size; ++one) length = length << 8 | std::to_integer<std::size_t>(frame[at + one]);

        at += length_size;

        if (length == 0 || length > frame.size() - at) break;

        made.push_back(frame.subspan(at, length));
        at += length;
    }

    return made;
}

// The encoder and its settings from the text of an SEI message: x264's "x264 - core 164 r3095
// baf4209 - … - options: cabac=1 ref=3 …" and x265's "x265 (build 199) - 3.5+1-f0c1022b6:[…] - …
// - options: …" as "x264 core 164 r3095 baf4209" or "x265 3.5+1-f0c1022b6:[…]", the options
// joined by " / ". Other texts say nothing.
void read_encoder_text(std::string_view text, Stream& made) {
    const std::size_t first = text.find(" - ");

    if (first == std::string_view::npos) return;

    const std::string_view name = text.substr(0, first);
    const std::size_t second = text.find(" - ", first + 3);
    const std::string_view version = text.substr(first + 3, second == std::string_view::npos ? std::string_view::npos : second - first - 3);

    if (name == "x264") made.encoder = "x264 " + std::string{version};
    else if (name.starts_with("x265 (build ")) made.encoder = "x265 " + std::string{version};
    else return;

    const std::size_t options = text.find("options: ");

    if (options == std::string_view::npos) return;

    std::string settings;

    for (std::size_t at = options + 9; at < text.size() && settings.size() < most_settings;) {
        const std::size_t space = std::min(text.find(' ', at), text.size());

        if (space > at) settings += (settings.empty() ? "" : " / ") + std::string{text.substr(at, space - at)};

        at = space + 1;
    }

    made.settings = std::move(settings);
}

// The SEI messages of one NAL unit's payload (without emulation prevention): unregistered user
// data (type 5) whose text names an encoder, while none is known; the colour volume of the
// mastering display (137: the primaries green, blue and red and the white point in units of
// 0.00002, the luminance at its brightest and darkest in units of 0.0001 candela per square
// metre) and the light levels of the content (144: MaxCLL and MaxFALL), which go under the
// colours of the container (`put_colours`).
void read_sei(std::span<const std::byte> payload, Stream& made) {
    std::size_t at = 0;
    Colour told;

    while (at < payload.size()) {
        std::size_t type = 0;
        std::size_t size = 0;

        for (; at < payload.size() && payload[at] == std::byte{0xFF}; ++at) type += 255;

        if (at >= payload.size()) break;

        type += std::to_integer<std::size_t>(payload[at++]);

        for (; at < payload.size() && payload[at] == std::byte{0xFF}; ++at) size += 255;

        if (at >= payload.size()) break;

        size += std::to_integer<std::size_t>(payload[at++]);

        if (size > payload.size() - at) break;

        const std::span<const std::byte> body = payload.subspan(at, size);
        const auto number = [&body](std::size_t from, std::size_t bytes) {
            std::uint32_t made_up = 0;

            for (std::size_t one = 0; one < bytes; ++one) made_up = made_up << 8 | std::to_integer<std::uint32_t>(body[from + one]);

            return made_up;
        };

        if (type == 5 && size > 16 && made.encoder.empty()) {
            std::string said;

            for (const std::byte one : body.subspan(16)) {
                const auto letter = static_cast<char>(std::to_integer<unsigned>(one));

                if (letter == '\0') break;

                said += letter;
            }

            read_encoder_text(said, made);
        } else if (type == 137 && size >= 24) {
            std::array<double, 8> point{};

            for (std::size_t one = 0; one < point.size(); ++one) point[one] = number(2 * one, 2) * 0.00002;

            Mastering display;

            display.primaries = {Chromaticity{point[4], point[5]}, Chromaticity{point[0], point[1]}, Chromaticity{point[2], point[3]}};
            display.white = Chromaticity{point[6], point[7]};
            display.brightest = number(16, 4) * 0.0001;
            display.darkest = number(20, 4) * 0.0001;
            told.mastering = display;
        } else if (type == 144 && size >= 4) {
            told.brightest_content = static_cast<std::uint16_t>(number(0, 2));
            told.brightest_frame = static_cast<std::uint16_t>(number(2, 2));
        }

        at += size;
    }

    put_colours(told, made, false);
}

// The sequence parameter set `payload` (without its header and emulation prevention) of the
// picture `made`, under what its container says: the colours of its VUI (`put_colours`), the depth,
// the frames of reference and the scan where nothing says them yet.
void read_sequence_under(std::span<const std::byte> payload, Stream& made) {
    Stream seen;

    seen.codec = made.codec;

    if (made.codec == "h264") read_avc_sequence(payload, seen);
    else read_hevc_sequence(payload, seen);

    if (seen.colour) put_colours(*seen.colour, made, false);

    if (!made.depth) made.depth = seen.depth;

    if (!made.references) made.references = seen.references;

    if (!made.scan) made.scan = seen.scan;
}

// The picture parameter set `payload` of H.264 (7.3.2.2, without its header and emulation
// prevention): whether the entropy coding is CABAC.
void read_picture_set(std::span<const std::byte> payload, Stream& made) {
    Bits bits{payload};

    (void)bits.golomb();
    (void)bits.golomb();

    const bool cabac = bits.flag();

    if (!bits.spoiled()) made.cabac = cabac;
}

}

// What the SEI messages of the first frame of a picture tell (`read_sei`: H.264's NAL units of type
// 6, HEVC's of type 39), the NAL units after start codes or after lengths of `length_size` bytes.
void read_encoded(std::span<const std::byte> frame, unsigned length_size, Stream& made) {
    for (const std::span<const std::byte> one : nals_of(frame, length_size)) {
        if (made.codec == "h264" && !one.empty() && (std::to_integer<unsigned>(one[0]) & 0x1Fu) == 6) read_sei(unescaped(one.subspan(1)), made);
        else if (made.codec == "hevc" && one.size() > 2 && (std::to_integer<unsigned>(one[0]) >> 1 & 0x3Fu) == 39) read_sei(unescaped(one.subspan(2)), made);
    }
}

// What a picture's decoder configuration tells beyond its profile: of HEVC (hvcC), the NAL units of
// its arrays after its 22 bytes, each after its length in two bytes: the SPS
// (`read_sequence_under`) and the SEI messages (`read_sei`), where ffmpeg and mkvmerge put x265's;
// of H.264 (avcC), its SPS and its PPS after its 6 bytes (`read_picture_set`, whether it is CABAC).
void read_configuration(std::span<const std::byte> record, Stream& made) {
    const auto lengthed = [&record](std::size_t& at) -> std::optional<std::span<const std::byte>> {
        if (at + 2 > record.size()) return std::nullopt;

        const std::size_t length = std::to_integer<std::size_t>(record[at]) << 8 | std::to_integer<std::size_t>(record[at + 1]);

        at += 2;

        if (length > record.size() - at) return std::nullopt;

        const std::span<const std::byte> unit = record.subspan(at, length);

        at += length;

        return unit;
    };

    if (made.codec == "h264" && record.size() >= 6 && record[0] == std::byte{1}) {
        std::size_t at = 6;

        for (unsigned sets = std::to_integer<unsigned>(record[5]) & 0x1Fu; sets > 0; --sets) {
            const std::optional<std::span<const std::byte>> unit = lengthed(at);

            if (!unit) return;

            if (!unit->empty()) read_sequence_under(unescaped(unit->subspan(1)), made);
        }

        if (at >= record.size()) return;

        for (unsigned sets = std::to_integer<unsigned>(record[at++]); sets > 0; --sets) {
            const std::optional<std::span<const std::byte>> unit = lengthed(at);

            if (!unit) return;

            if (!unit->empty() && !made.cabac) read_picture_set(unescaped(unit->subspan(1)), made);
        }

        return;
    }

    if (record.size() < 23 || made.codec != "hevc") return;

    std::size_t at = 23;

    for (unsigned array = 0; array < std::to_integer<unsigned>(record[22]) && at + 3 <= record.size(); ++array) {
        const unsigned type = std::to_integer<unsigned>(record[at]) & 0x3Fu;
        const std::size_t count = std::to_integer<std::size_t>(record[at + 1]) << 8 | std::to_integer<std::size_t>(record[at + 2]);

        at += 3;

        for (std::size_t one = 0; one < count; ++one) {
            const std::optional<std::span<const std::byte>> unit = lengthed(at);

            if (!unit) return;

            if (unit->size() <= 2) continue;

            if (type == 39) read_sei(unescaped(unit->subspan(2)), made);
            else if (type == 33) read_sequence_under(unescaped(unit->subspan(2)), made);
        }
    }
}

// The record of Dolby Vision's configuration: its version, the profile (7 bits) and level (6),
// whether the RPU, the enhancement layer and the base layer are there, and the compatibility of
// the base layer's signal (4 bits). None for a record too short.
std::optional<DolbyVision> dolby_vision_of(std::span<const std::byte> record) {
    if (record.size() < 5) return std::nullopt;

    Bits bits{record};
    DolbyVision made;

    made.version_major = static_cast<std::uint8_t>(bits.read(8));
    made.version_minor = static_cast<std::uint8_t>(bits.read(8));
    made.profile = static_cast<std::uint8_t>(bits.read(7));
    made.level = static_cast<std::uint8_t>(bits.read(6));
    made.rpu = bits.flag();
    made.el = bits.flag();
    made.bl = bits.flag();
    made.compatibility = static_cast<std::uint8_t>(bits.read(4));

    return made;
}

// What the parameter sets in the byte stream `elementary` tell of a picture, by its codec: the
// first SPS of H.264 (and of its first PPS, whether it is CABAC) or HEVC, the first sequence header
// of MPEG-2 or MPEG-1.
void read_sequence(std::span<const std::byte> elementary, Stream& made) {
    const std::vector<std::span<const std::byte>> units = units_of(elementary);

    if (made.codec == "mpeg2" || made.codec == "mpeg1") {
        read_mpeg_sequence(units, made);

        return;
    }

    bool sequence = false;

    for (const std::span<const std::byte> one : units) {
        if (made.codec == "h264" && !one.empty() && (std::to_integer<unsigned>(one[0]) & 0x1Fu) == 8 && !made.cabac) read_picture_set(unescaped(one.subspan(1)), made);

        if (made.codec == "h264" && !one.empty() && (std::to_integer<unsigned>(one[0]) & 0x1Fu) == 7 && !sequence) {
            const Bytes payload = unescaped(one.subspan(1));

            read_avc_sequence(payload, made);
            sequence = true;
        }

        if (sequence && made.cabac) return;

        if (made.codec == "hevc" && one.size() > 2 && (std::to_integer<unsigned>(one[0]) >> 1 & 0x3Fu) == 33) {
            const Bytes payload = unescaped(one.subspan(2));

            read_hevc_sequence(payload, made);

            return;
        }
    }
}

}
