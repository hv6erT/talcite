#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "tagging.hpp"

// The headers of sound frames, read without decoding: what the first frame of a track tells
// beyond its container. The layouts and the commercial names are spelled as MediaInfo spells them,
// so that its report can be matched.
//
// AC-3 and E-AC-3 (ETSI TS 102 366): the layout from acmod and lfeon, E-AC-3's dependent
// substreams adding the channels of their chanmap; the bitrate from the frame size; Dolby Atmos in
// E-AC-3 (joint object coding) from an EMDF container in the frame that carries a JOC payload.
// Dolby TrueHD: the major sync gives the sampling rate, the channels of the most complete
// presentation, the peak data rate and whether a 16-channel presentation (Atmos) is there. DTS
// (ETSI TS 102 114): the core gives the layout, the rate and the bitrate; the extension substream
// of DTS-HD gives the profile by the sync words of its extensions (XLL lossless, XBR and X96 and
// XXCH high resolution, LBR Express) and DTS:X by its own. AAC from its AudioSpecificConfig or ADTS
// header, Opus from its channel mapping.
namespace tal::meta::tagging {

namespace {

// The layouts of AC-3 by acmod, without LFE and with it.
constexpr std::array<std::string_view, 8> ac3_plain{"M M", "M", "L R", "L R C", "L R S", "L R C Cs", "L R Ls Rs", "L R C Ls Rs"};
constexpr std::array<std::string_view, 8> ac3_lfe{"1+1 LFE", "C LFE", "L R LFE", "L R C LFE", "L R S LFE", "L R C LFE Cs", "L R LFE Ls Rs", "L R C LFE Ls Rs"};

// The full-band channels of AC-3 by acmod.
constexpr std::array<unsigned, 8> ac3_channels{2, 1, 2, 3, 3, 4, 4, 5};

// The bitrates of AC-3 in kilobits a second by frmsizecod divided by two.
constexpr std::array<unsigned, 19> ac3_rates{32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 448, 512, 576, 640};

// The channels of E-AC-3's chanmap that a dependent substream adds, from its sixth bit (the
// first five are the main ones), the highest bit first.
constexpr std::array<std::string_view, 10> chanmap_added{"Lc Rc", "Lrs Rrs", "Cs", "Ts", "Lsd Rsd", "Lw Rw", "Lvh Rvh", "Vhc", "Lts Rts", "LFE2"};

// The channels of TrueHD's channel assignment, by bit from the lowest.
constexpr std::array<std::string_view, 13> truehd_named{"L R", "C", "LFE", "Ls Rs", "Tfl Tfr", "Lsc Rsc", "Lb Rb", "Cb", "Tc", "Lsd Rsd", "Lw Rw", "Tfc", "LFE2"};

// The layouts of the DTS core by amode.
constexpr std::array<std::string_view, 16> dts_layouts{"M", "M M", "L R", "L R", "Lt Rt", "C L R", "L R Cs", "C L R Cs", "L R Ls Rs", "C L R Ls Rs", "Cl Cr L R Ls Rs",
                                                       "C L R Ls Rs", "C L R Ls Rs Lrs Rrs", "C L R Ls Rs Lrs Rrs", "L R Ls Rs Rls Cs Cs Rrs", "C L R Ls Rs Rls Cs Rrs"};

// The sampling rates of the DTS core by sfreq; zero for the codes not used.
constexpr std::array<std::uint32_t, 16> dts_frequencies{0, 8000, 16000, 32000, 0, 0, 11025, 22050, 44100, 0, 0, 12000, 24000, 48000, 0, 0};

// The bitrates of the DTS core in bits a second by its rate code; past them it is open, variable
// or lossless.
constexpr std::array<std::uint32_t, 29> dts_rates{32000,   56000,   64000,   96000,   112000,  128000,  192000,  224000,  256000,  320000,
                                                   384000,  448000,  512000,  576000,  640000,  768000,  960000,  1024000, 1152000, 1280000,
                                                   1344000, 1408000, 1411200, 1472000, 1536000, 1920000, 2048000, 3072000, 3840000};

// The sync words of the extensions inside the DTS-HD extension substream.
constexpr std::uint32_t dts_xll = 0x41A29547;
constexpr std::uint32_t dts_xbr = 0x655E315E;
constexpr std::uint32_t dts_x96 = 0x1D95F262;
constexpr std::uint32_t dts_xxch = 0x47004A03;
constexpr std::uint32_t dts_lbr = 0x0A801921;

// The sync words of DTS:X metadata (and of IMAX Enhanced, which is DTS:X too) in the substream.
constexpr std::array<std::uint32_t, 6> dts_x{0x02000850, 0xF14000D0, 0xF14000D1, 0xF14000D2, 0xF14000D3, 0xF14000D4};

// The sync word of the DTS core and of the DTS-HD extension substream.
constexpr std::uint32_t dts_core = 0x7FFE8001;
constexpr std::uint32_t dts_substream = 0x64582025;

// The sampling rates of AAC by sampling_frequency_index.
constexpr std::array<std::uint32_t, 13> aac_frequencies{96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350};

// The layouts of AAC by channelConfiguration; empty for the ones not named.
constexpr std::array<std::string_view, 13> aac_layouts{"", "M", "L R", "C L R", "C L R Cs", "C L R Ls Rs", "C L R Ls Rs LFE", "", "", "L R Cs", "L R Ls Rs", "C L R Ls Rs Cs LFE",
                                                       "C L R Ls Rs Lsr Rsr LFE"};

// The layouts of Opus in its mapping family 1, by the number of channels.
constexpr std::array<std::string_view, 9> opus_layouts{"", "M", "L R", "L C R", "L R BL BR", "L C R BL BR", "L C R BL BR LFE", "L C R SL SR BC LFE", "L C R SL SR BL BR LFE"};

// The EMDF payload of joint object coding (Dolby Atmos in E-AC-3).
constexpr std::uint64_t joc_payload = 14;

// The number of names in a layout, a pair counting two ("L R C LFE" is four).
[[nodiscard]] std::uint16_t counted(std::string_view layout) {
    std::uint16_t made = 0;
    bool inside = false;

    for (const char one : layout) {
        if (one != ' ' && !inside) ++made;

        inside = one != ' ';
    }

    return made;
}

// The 32 bits of `data` from `at`, big-endian; zero past the end.
[[nodiscard]] std::uint32_t word_at(std::span<const std::byte> data, std::size_t at) {
    if (at + 4 > data.size()) return 0;

    return be32_of(data, at);
}

// Whether `data` holds the 32-bit word `wanted` at some byte.
[[nodiscard]] bool holds(std::span<const std::byte> data, std::uint32_t wanted) {
    for (std::size_t at = 0; at + 4 <= data.size(); ++at)
        if (be32_of(data, at) == wanted) return true;

    return false;
}

// The variable_bits of EMDF: groups of `bits` bits, each followed by a flag that another follows,
// every further group counting from the end of the range of the ones before.
[[nodiscard]] std::uint64_t variable_bits(Bits& bits, unsigned many) {
    std::uint64_t made = 0;

    for (int groups = 0; groups < 8; ++groups) {
        made += bits.read(many);

        if (!bits.flag()) break;

        made = (made << many) + (std::uint64_t{1} << many);
    }

    return made;
}

// Whether an EMDF container stands at the cursor of `bits` and carries a payload of joint object
// coding: its sync word and length, version 0, the key, then the payloads, each with its id, its
// configuration and its size, up to the end id, followed by the protection bits, all within the
// length the container gives (as MediaInfo tests it).
[[nodiscard]] bool joined(Bits bits) {
    if (bits.read(16) != 0x5838) return false;

    const std::uint64_t length = bits.read(16) * 8 + 17;

    if (length > bits.left() || bits.read(2) != 0) return false;

    if (bits.read(3) == 7) (void)variable_bits(bits, 3);

    bool joint = false;

    for (int payloads = 0; payloads < 64 && !bits.spoiled(); ++payloads) {
        std::uint64_t id = bits.read(5);

        if (id == 0) break;

        if (id == 0x1F) id += variable_bits(bits, 5);

        const bool offset = bits.flag();

        if (offset) bits.skip(12);

        if (bits.flag()) (void)variable_bits(bits, 11);

        if (bits.flag()) (void)variable_bits(bits, 2);

        if (bits.flag()) return false;

        if (!bits.flag()) {
            const bool aligned = !offset && bits.flag();

            if (aligned) bits.skip(2);

            if (offset || aligned) bits.skip(7);
        }

        bits.skip(variable_bits(bits, 8) * 8);

        if (id == joc_payload) joint = true;
    }

    const std::array<unsigned, 4> sizes{0, 8, 32, 128};
    const std::uint64_t primary = bits.read(2);

    if (primary == 0) return false;

    bits.skip(sizes[primary]);
    bits.skip(sizes[bits.read(2)]);

    return joint && !bits.spoiled() && bits.left() >= 17;
}

// Whether an E-AC-3 frame carries joint object coding: an EMDF container at any bit of it.
[[nodiscard]] bool joint_coded(std::span<const std::byte> frame) {
    Bits bits{frame};

    while (bits.left() > 18) {
        if (bits.peek(16) == 0x5838 && joined(bits)) return true;

        bits.skip(1);
    }

    return false;
}

// AC-3 (bsid up to 10): the layout, the rate and the bitrate of syncinfo and bsi.
void read_ac3(std::span<const std::byte> frame, Stream& made) {
    Bits bits{frame};

    bits.skip(16 + 16);

    const auto rate_code = static_cast<unsigned>(bits.read(2));
    const auto size_code = static_cast<unsigned>(bits.read(6));

    bits.skip(5 + 3);

    const auto mode = static_cast<unsigned>(bits.read(3));

    if ((mode & 1u) != 0 && mode != 1) bits.skip(2);

    if ((mode & 4u) != 0) bits.skip(2);

    if (mode == 2) bits.skip(2);

    const bool lfe = bits.flag();

    if (bits.spoiled() || rate_code == 3 || size_code / 2 >= ac3_rates.size()) return;

    made.layout = std::string{lfe ? ac3_lfe[mode] : ac3_plain[mode]};
    made.commercial = "Dolby Digital";
    made.bitrate_mode = BitrateMode::constant;
    made.lossless = false;

    if (!made.bitrate) made.bitrate = ac3_rates[size_code / 2] * 1000;

    if (!made.channels) made.channels = static_cast<std::uint16_t>(ac3_channels[mode] + (lfe ? 1 : 0));
}

// E-AC-3 (bsid 11 to 16): the layout of the independent substream with the channels its dependent
// substreams add (chanmap), the bitrate of all of them, and Dolby Atmos when the frame carries
// joint object coding.
void read_eac3(std::span<const std::byte> frame, Stream& made) {
    std::string layout;
    std::uint64_t bytes = 0;
    std::uint32_t rate = 0;
    unsigned blocks = 6;

    for (std::size_t at = 0; at + 6 <= frame.size() && be32_of(frame, at) >> 16 == 0x0B77;) {
        Bits bits{frame.subspan(at)};

        bits.skip(16);

        const auto kind = static_cast<unsigned>(bits.read(2));

        bits.skip(3);

        const std::size_t size = (bits.read(11) + 1) * 2;
        const auto rate_code = static_cast<unsigned>(bits.read(2));
        const auto blocks_code = static_cast<unsigned>(bits.read(2));
        const auto mode = static_cast<unsigned>(bits.read(3));
        const bool lfe = bits.flag();

        bits.skip(5 + 5);

        if (bits.flag()) bits.skip(8);

        if (mode == 0) {
            bits.skip(5);

            if (bits.flag()) bits.skip(8);
        }

        if (bits.spoiled() || at + size > frame.size()) break;

        if (kind != 1) {
            if (!layout.empty()) break;

            constexpr std::array<std::uint32_t, 3> rates{48000, 44100, 32000};
            constexpr std::array<std::uint32_t, 3> halves{24000, 22050, 16000};
            constexpr std::array<unsigned, 4> counts{1, 2, 3, 6};

            if (rate_code == 3 && blocks_code == 3) return;

            rate = rate_code == 3 ? halves[blocks_code] : rates[rate_code];
            blocks = rate_code == 3 ? 6 : counts[blocks_code];
            layout = std::string{lfe ? ac3_lfe[mode] : ac3_plain[mode]};
        } else if (!layout.empty() && bits.flag()) {
            const auto map = static_cast<unsigned>(bits.read(16));

            for (std::size_t one = 0; one < chanmap_added.size(); ++one)
                if ((map >> (10 - one) & 1u) != 0) layout += " " + std::string{chanmap_added[one]};
        }

        bytes += size;
        at += size;
    }

    if (layout.empty()) return;

    made.layout = layout;
    made.commercial = joint_coded(frame) ? "Dolby Digital Plus with Dolby Atmos" : "Dolby Digital Plus";
    made.bitrate_mode = BitrateMode::constant;
    made.lossless = false;

    if (!made.bitrate) made.bitrate = static_cast<std::uint32_t>(bytes * 8 * rate / (blocks * 256));

    if (!made.channels) made.channels = counted(layout);
}

// Dolby TrueHD: the major sync after the four bytes of the access unit's head (the first access
// unit with one, as AC-3 frames may come first on Blu-ray) gives the rate, the channels of the
// 8-channel presentation (of the 6-channel one without it), the peak data rate and the 16-channel
// presentation of Dolby Atmos. Lossless at a varying bitrate.
void read_truehd(std::span<const std::byte> whole, Stream& made) {
    std::size_t sync = 4;

    while (sync + 4 <= whole.size() && word_at(whole, sync) != 0xF8726FBA) ++sync;

    if (sync + 4 > whole.size()) return;

    const std::span<const std::byte> frame = whole.subspan(sync - 4);

    Bits bits{frame.subspan(8)};
    const auto rate_code = static_cast<unsigned>(bits.read(4));

    bits.skip(4 + 2 + 2);

    const auto six = static_cast<unsigned>(bits.read(5));

    bits.skip(2);

    const auto eight = static_cast<unsigned>(bits.read(13));

    bits.skip(16);

    const auto flags = static_cast<unsigned>(bits.read(16));

    bits.skip(16 + 1);

    const std::uint64_t peak = bits.read(15);

    bits.skip(4 + 2 + 2);

    const bool atmos = bits.flag();

    if (bits.spoiled() || rate_code == 15) return;

    const std::uint32_t rate = (rate_code & 8u) != 0 ? 44100u << (rate_code & 7u) : 48000u << rate_code;
    const unsigned assignment = eight != 0 ? eight : six;
    std::string layout;

    for (unsigned bit = 0; bit < 13; ++bit) {
        if ((assignment >> bit & 1u) == 0) continue;

        const std::string_view name = (flags & 0x0800u) != 0 && bit >= 4 ? (bit == 4 ? std::string_view{"Tsl Tsr"} : std::string_view{}) : truehd_named[bit];

        if (name.empty()) {
            layout.clear();

            break;
        }

        layout += (layout.empty() ? "" : " ") + std::string{name};
    }

    if (assignment == 2) layout = "M";

    made.layout = layout;
    made.commercial = atmos ? "Dolby TrueHD with Dolby Atmos" : "Dolby TrueHD";
    made.bitrate_mode = BitrateMode::variable;
    made.lossless = true;
    made.peak_bitrate = static_cast<std::uint32_t>((peak * rate + 8) >> 4);

    if (!made.rate) made.rate = rate;

    if (!made.channels && !layout.empty()) made.channels = counted(layout);
}

// The DTS-HD extension substream at the start of `data`: its whole length by its header, none when
// it is not one or runs past `data`.
[[nodiscard]] std::size_t substream_length(std::span<const std::byte> data) {
    if (word_at(data, 0) != dts_substream) return 0;

    Bits bits{data.subspan(4)};

    bits.skip(8 + 2);

    const bool wide = bits.flag();

    bits.skip(wide ? 12 : 8);

    const std::size_t length = static_cast<std::size_t>(bits.read(wide ? 20 : 16)) + 1;

    return bits.spoiled() || length > data.size() ? 0 : length;
}

// DTS: the core (amode and LFE, the rate, the bitrate) and the extension substream after it, or
// alone, which names the profile: MA with XLL (lossless, varying), HRA with XBR, X96 or XXCH,
// Express with LBR; DTS:X joins the name. The core's layout counts only when the container gives
// as many channels, or none: a 7.1 MA keeps a 5.1 core.
void read_dts(std::span<const std::byte> frame, Stream& made) {
    std::size_t extension = 0;
    std::string layout;
    std::optional<std::uint32_t> bitrate;

    if (word_at(frame, 0) == dts_core) {
        Bits bits{frame.subspan(4)};

        bits.skip(1 + 5 + 1 + 7);

        const std::size_t size = static_cast<std::size_t>(bits.read(14)) + 1;
        const auto mode = static_cast<unsigned>(bits.read(6));
        const auto frequency = static_cast<unsigned>(bits.read(4));
        const auto rate_code = static_cast<unsigned>(bits.read(5));

        bits.skip(5 + 3 + 1 + 1);

        const bool lfe = bits.read(2) != 0;

        if (bits.spoiled() || mode >= dts_layouts.size()) return;

        layout = std::string{dts_layouts[mode]} + (lfe ? " LFE" : "");
        extension = size;

        if (rate_code < dts_rates.size()) bitrate = dts_rates[rate_code];

        if (!made.rate && dts_frequencies[frequency] != 0) made.rate = dts_frequencies[frequency];
    } else if (word_at(frame, 0) != dts_substream) {
        return;
    }

    const std::size_t length = extension < frame.size() ? substream_length(frame.subspan(extension)) : 0;
    const std::span<const std::byte> substream = length > 0 ? frame.subspan(extension, length) : std::span<const std::byte>{};
    const bool lossless = holds(substream, dts_xll);
    const bool high = holds(substream, dts_xbr) || holds(substream, dts_x96) || holds(substream, dts_xxch);
    const bool express = holds(substream, dts_lbr);
    bool objects = false;

    for (const std::uint32_t one : dts_x) objects = objects || holds(substream, one);

    if (lossless) made.profile = "MA";
    else if (high) made.profile = "HRA";
    else if (express) made.profile = "Express";

    if (objects) made.commercial = lossless ? "DTS-HD MA + DTS:X" : high ? "DTS-HD HRA + DTS:X" : "DTS:X";
    else if (lossless) made.commercial = "DTS-HD Master Audio";
    else if (high) made.commercial = "DTS-HD High Resolution Audio";
    else if (express) made.commercial = "DTS Express";
    else made.commercial = "DTS";

    made.lossless = lossless;
    made.bitrate_mode = lossless || objects ? BitrateMode::variable : BitrateMode::constant;

    if (!layout.empty() && (!made.channels || *made.channels == counted(layout))) {
        made.layout = layout;

        if (!made.channels) made.channels = counted(layout);
    }

    if (bitrate && length == 0 && !made.bitrate) made.bitrate = bitrate;
}

// AAC in an ADTS header (MPEG-TS): the profile and the layout of its object type and channel
// configuration.
void read_adts(std::span<const std::byte> frame, Stream& made) {
    Bits bits{frame};

    if (bits.read(12) != 0xFFF) return;

    bits.skip(1 + 2 + 1);

    const auto object = static_cast<unsigned>(bits.read(2)) + 1;
    const auto frequency = static_cast<unsigned>(bits.read(4));

    bits.skip(1);

    const auto channels = static_cast<unsigned>(bits.read(3));

    if (bits.spoiled() || frequency >= aac_frequencies.size()) return;

    constexpr std::array<std::string_view, 5> named{"", "Main", "LC", "SSR", "LTP"};

    made.profile = std::string{named[object]};
    made.lossless = false;

    if (!made.rate) made.rate = aac_frequencies[frequency];

    if (!aac_layouts[channels].empty()) {
        made.layout = std::string{aac_layouts[channels]};

        if (!made.channels) made.channels = counted(made.layout);
    }
}

}

// What the first frame of a sound tells, by its codec: the layout, the commercial name, the
// profile, the bitrate and its mode, whether it is lossless, the peak bitrate. What the container
// said of the channels, the rate and the bitrate stays; a frame that is not what the codec says
// tells nothing.
void read_sound(std::span<const std::byte> frame, Stream& made) {
    const std::string& codec = made.codec;

    if (codec == "ac3" || codec == "eac3") {
        if (frame.size() < 6 || be32_of(frame, 0) >> 16 != 0x0B77) return;

        const unsigned bsid = std::to_integer<unsigned>(frame[5]) >> 3;

        if (bsid <= 10) read_ac3(frame, made);
        else if (bsid <= 16) read_eac3(frame, made);
    } else if (codec == "truehd") {
        read_truehd(frame, made);
    } else if (codec == "dts") {
        read_dts(frame, made);
    } else if (codec == "aac") {
        read_adts(frame, made);
    }
}

// AAC's AudioSpecificConfig (in Matroska's CodecPrivate, in MP4's esds): the profile of its
// object type (HE-AAC with SBR, HE-AACv2 with PS as well), the rate of its index and the layout
// of its channel configuration.
void read_aac_config(std::span<const std::byte> config, Stream& made) {
    Bits bits{config};
    auto object = static_cast<unsigned>(bits.read(5));

    if (object == 31) object = 32 + static_cast<unsigned>(bits.read(6));

    const auto frequency = static_cast<unsigned>(bits.read(4));

    if (frequency == 15) bits.skip(24);

    const auto channels = static_cast<unsigned>(bits.read(4));

    if (bits.spoiled()) return;

    switch (object) {
        case 1: made.profile = "Main"; break;
        case 2: made.profile = "LC"; break;
        case 3: made.profile = "SSR"; break;
        case 4: made.profile = "LTP"; break;
        case 5: made.profile = "HE-AAC"; break;
        case 29: made.profile = "HE-AACv2"; break;
        case 42: made.profile = "xHE-AAC"; break;
        default: break;
    }

    made.lossless = false;

    if (channels < aac_layouts.size() && !aac_layouts[channels].empty()) {
        made.layout = std::string{aac_layouts[channels]};

        if (!made.channels) made.channels = counted(made.layout);
    }
}

// Opus by its channels and its mapping family: family 0 is mono or stereo, family 1 the layouts
// of Vorbis up to eight channels; others are not named.
void read_opus_config(unsigned channels, unsigned family, Stream& made) {
    made.lossless = false;

    if ((family == 0 && channels >= 1 && channels <= 2) || (family == 1 && channels >= 1 && channels < opus_layouts.size()))
        made.layout = std::string{opus_layouts[channels]};
}

}
