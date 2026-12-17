#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tagging.hpp"

// MPEG transport stream (ISO/IEC 13818-1): packets of 188 bytes, each opening with the sync byte
// 0x47, or of 192 bytes in BDAV (Blu-ray's m2ts, AVCHD's mts), where four bytes of arrival time
// stand before each packet. A packet carries a 13-bit PID, the start of a payload unit, an
// adaptation field (with the program clock, PCR) and a payload.
//
// The programs: PID 0 carries the PAT, which names the PID of each program's PMT; the PMT of the
// first program lists its elementary streams, each with its type, its PID and its descriptors
// (ISO 639 for the language; AC-3, E-AC-3, DTS and DVB subtitles in the descriptors of private
// data), and the PID of the program clock. Tables are put together from the payloads of the
// packets of their PID, so that a PMT longer than one packet is whole.
//
// Only the first `scanned` bytes are read for the tables, and the first and the last `scanned`
// bytes for the clock: the duration runs from the first PCR to the last. From the same first bytes
// come the elementary streams, put together from the payloads of their PES packets: a picture's
// parameter sets (`read_sequence`) and encoder (`read_encoded`; its frame rate, when they do not
// give it, from the most common step between the timestamps of its PES packets), a sound's first
// frame (`read_sound`), and from the first timestamps each sound's delay after the picture. A file
// whose tables are not found in the first bytes is marked damaged.
namespace tal::meta::tagging {

namespace {

// The bytes read at the start of a file for the tables and the first clock, and at its end for
// the last clock.
constexpr std::size_t scanned = std::size_t{4} << 20;

// The packet of a transport stream without the four bytes BDAV puts before it.
constexpr std::size_t packet_size = 188;

// The ticks of the program clock's base in a second.
constexpr std::uint64_t ticks = 90'000;

// The program clock's base counts in 33 bits and then starts again.
constexpr std::uint64_t clock_turn = std::uint64_t{1} << 33;

// The PID of a packet that carries no program clock: no PCR_PID.
constexpr std::uint16_t no_pid = 0x1FFF;

// The bytes of a picture's elementary stream gathered for its parameter sets, and of a sound's
// first PES packet for its frame.
constexpr std::size_t most_picture = 512 * 1024;
constexpr std::size_t most_sound = 64 * 1024;

// The fewest steps between timestamps that give a frame rate.
constexpr std::size_t fewest_steps = 3;

// What the PES packets of one elementary stream gave: the bytes of the stream, whether a sound's
// first packet is over, the first timestamp and those of every packet (of a picture).
struct Gathering {
    Bytes data;
    bool closed = false;
    std::optional<std::uint64_t> first;
    std::vector<std::uint64_t> stamps;
};

// A packet's parts: its PID, whether a payload unit starts in it, its payload and its program
// clock (the base, in ticks of 90 kHz).
struct Packet {
    std::uint16_t pid = 0;
    bool starts = false;
    std::span<const std::byte> payload;
    std::optional<std::uint64_t> clock;
};

// The byte at `at` of `data` as a number.
[[nodiscard]] unsigned byte_at(std::span<const std::byte> data, std::size_t at) { return std::to_integer<unsigned>(data[at]); }

// The packet of 188 bytes in `data`, none when its sync byte is not there.
[[nodiscard]] std::optional<Packet> packet_of(std::span<const std::byte> data) {
    if (data.size() < packet_size || byte_at(data, 0) != 0x47) return std::nullopt;

    Packet made;

    made.pid = static_cast<std::uint16_t>((byte_at(data, 1) & 0x1Fu) << 8 | byte_at(data, 2));
    made.starts = (byte_at(data, 1) & 0x40u) != 0;

    const unsigned control = byte_at(data, 3) >> 4 & 0x03u;
    std::size_t at = 4;

    if ((control & 0x02u) != 0) {
        const std::size_t length = byte_at(data, 4);

        if (5 + length > packet_size) return std::nullopt;

        if (length >= 7 && (byte_at(data, 5) & 0x10u) != 0)
            made.clock = std::uint64_t{byte_at(data, 6)} << 25 | std::uint64_t{byte_at(data, 7)} << 17 | std::uint64_t{byte_at(data, 8)} << 9 |
                         std::uint64_t{byte_at(data, 9)} << 1 | byte_at(data, 10) >> 7;

        at = 5 + length;
    }

    if ((control & 0x01u) != 0) made.payload = data.subspan(at, packet_size - at);

    return made;
}

// The packets of `data`, `step` bytes apart, the sync byte `lead` bytes into each step, given one
// by one to `each`.
template <typename Each>
void each_packet(std::span<const std::byte> data, std::size_t step, std::size_t lead, Each&& each) {
    for (std::size_t at = 0; at + step <= data.size(); at += step)
        if (const std::optional<Packet> one = packet_of(data.subspan(at + lead, packet_size))) each(*one);
}

// A table (PSI section) put together from the payloads of the packets of one PID: it starts in a
// packet that starts a unit, after the pointer field, and is whole when it holds the three bytes
// of its head and the length they give.
struct Section {
    Bytes data;
    bool open = false;

    // Adds the payload of a packet; true when the table is whole.
    bool add(const Packet& one) {
        std::span<const std::byte> payload = one.payload;

        if (one.starts) {
            if (payload.empty()) return false;

            const std::size_t pointer = byte_at(payload, 0);

            if (1 + pointer > payload.size()) return false;

            data.assign(payload.begin() + static_cast<std::ptrdiff_t>(1 + pointer), payload.end());
            open = true;
        } else if (open) {
            data.insert(data.end(), payload.begin(), payload.end());
        } else {
            return false;
        }

        if (data.size() < 3) return false;

        const std::size_t length = 3 + ((byte_at(data, 1) & 0x0Fu) << 8 | byte_at(data, 2));

        if (data.size() < length) return false;

        data.resize(length);
        open = false;

        return true;
    }
};

// The PID of the PMT of the first program in a PAT (program 0 names the network table, not a
// program); none when there is no program.
[[nodiscard]] std::optional<std::uint16_t> program_of(std::span<const std::byte> table) {
    if (table.size() < 12 || byte_at(table, 0) != 0x00) return std::nullopt;

    for (std::size_t at = 8; at + 4 <= table.size() - 4; at += 4) {
        const unsigned number = byte_at(table, at) << 8 | byte_at(table, at + 1);

        if (number != 0) return static_cast<std::uint16_t>((byte_at(table, at + 2) & 0x1Fu) << 8 | byte_at(table, at + 3));
    }

    return std::nullopt;
}

// Three letters of ISO 639 in lower case; empty when they are not letters.
[[nodiscard]] std::string language_of(std::span<const std::byte> said) {
    std::string made;

    for (const std::byte one : said.first(3)) {
        const auto letter = static_cast<char>(std::to_integer<unsigned>(one));

        if (!(letter >= 'a' && letter <= 'z') && !(letter >= 'A' && letter <= 'Z')) return {};

        made += static_cast<char>(letter | 0x20);
    }

    return made;
}

// The codec and the kind of a stream by its type in the PMT, and for private data (type 6) by its
// descriptors; the types Blu-ray gives its own meaning only in BDAV (`hdmv`). None for a stream
// that is no picture, sound or subtitles (tables, metadata, menus).
[[nodiscard]] std::optional<std::pair<Stream::Kind, std::string>> coded_as(unsigned type, const std::vector<unsigned>& described, bool hdmv) {
    using Kind = Stream::Kind;

    switch (type) {
        case 0x01: return std::pair{Kind::video, std::string{"mpeg1"}};
        case 0x02: return std::pair{Kind::video, std::string{"mpeg2"}};
        case 0x03:
        case 0x04: return std::pair{Kind::audio, std::string{"mp2"}};
        case 0x0F:
        case 0x11: return std::pair{Kind::audio, std::string{"aac"}};
        case 0x10: return std::pair{Kind::video, std::string{"mpeg4"}};
        case 0x1B: return std::pair{Kind::video, std::string{"h264"}};
        case 0x24: return std::pair{Kind::video, std::string{"hevc"}};
        case 0x81: return std::pair{Kind::audio, std::string{"ac3"}};
        case 0x87: return std::pair{Kind::audio, std::string{"eac3"}};
        default: break;
    }

    if (type == 0x06) {
        for (const unsigned tag : described) {
            if (tag == 0x6A) return std::pair{Kind::audio, std::string{"ac3"}};

            if (tag == 0x7A) return std::pair{Kind::audio, std::string{"eac3"}};

            if (tag == 0x7B) return std::pair{Kind::audio, std::string{"dts"}};

            if (tag == 0x59) return std::pair{Kind::subtitle, std::string{"dvb"}};
        }

        return std::nullopt;
    }

    if (!hdmv) return std::nullopt;

    switch (type) {
        case 0x80: return std::pair{Kind::audio, std::string{"pcm"}};
        case 0x82:
        case 0x85:
        case 0x86:
        case 0xA2: return std::pair{Kind::audio, std::string{"dts"}};
        case 0x83: return std::pair{Kind::audio, std::string{"truehd"}};
        case 0x84:
        case 0xA1: return std::pair{Kind::audio, std::string{"eac3"}};
        case 0x90: return std::pair{Kind::subtitle, std::string{"pgs"}};
        case 0x92: return std::pair{Kind::subtitle, std::string{"hdmv_text"}};
        case 0xEA: return std::pair{Kind::video, std::string{"vc1"}};
        default: return std::nullopt;
    }
}

// The streams of a PMT, numbered by their PIDs, their stream_type in decimal as the codec's id,
// with the language of an ISO 639 descriptor or of a DVB subtitling descriptor; the PID of the
// program clock goes to `clocked`.
void read_streams(std::span<const std::byte> table, bool hdmv, std::uint16_t& clocked, Gathered& out) {
    if (table.size() < 16 || byte_at(table, 0) != 0x02) return;

    clocked = static_cast<std::uint16_t>((byte_at(table, 8) & 0x1Fu) << 8 | byte_at(table, 9));

    const std::size_t end = table.size() - 4;
    std::size_t at = 12 + ((byte_at(table, 10) & 0x0Fu) << 8 | byte_at(table, 11));

    while (at + 5 <= end) {
        const unsigned type = byte_at(table, at);
        const auto pid = static_cast<std::uint32_t>((byte_at(table, at + 1) & 0x1Fu) << 8 | byte_at(table, at + 2));
        const std::size_t length = (byte_at(table, at + 3) & 0x0Fu) << 8 | byte_at(table, at + 4);
        const std::size_t stop = std::min(at + 5 + length, end);
        std::vector<unsigned> tags;
        std::string language;

        for (std::size_t inner = at + 5; inner + 2 <= stop;) {
            const unsigned tag = byte_at(table, inner);
            const std::size_t size = byte_at(table, inner + 1);

            if (inner + 2 + size > stop) break;

            tags.push_back(tag);

            if ((tag == 0x0A || tag == 0x59) && size >= 3 && language.empty()) language = language_of(table.subspan(inner + 2, 3));

            inner += 2 + size;
        }

        if (const auto coded = coded_as(type, tags, hdmv)) {
            Stream made;

            made.kind = coded->first;
            made.codec = coded->second;
            made.codec_id = std::to_string(type);
            made.language = language;
            made.number = pid;
            out.stream(std::move(made));
        }

        at += 5 + length;
    }
}

// The presentation timestamp of a PES packet's header (in ticks of 90 kHz), none without one.
[[nodiscard]] std::optional<std::uint64_t> stamped(std::span<const std::byte> header) {
    if (header.size() < 14 || (byte_at(header, 7) & 0x80u) == 0) return std::nullopt;

    return std::uint64_t{byte_at(header, 9) >> 1 & 0x07u} << 30 | std::uint64_t{byte_at(header, 10)} << 22 | std::uint64_t{byte_at(header, 11) >> 1} << 15 |
           std::uint64_t{byte_at(header, 12)} << 7 | byte_at(header, 13) >> 1;
}

// The payload of a packet of an elementary stream into its gathering: a packet that starts a unit
// opens a PES packet, whose header gives the timestamp and is passed; a picture gathers its stream
// up to `most_picture` bytes, a sound only its first PES packet, up to `most_sound`.
void gather(const Packet& one, bool picture, Gathering& into) {
    std::span<const std::byte> payload = one.payload;

    if (one.starts) {
        if (payload.size() < 9 || byte_at(payload, 0) != 0 || byte_at(payload, 1) != 0 || byte_at(payload, 2) != 1) return;

        const std::size_t header = 9 + byte_at(payload, 8);

        if (header > payload.size()) return;

        if (const std::optional<std::uint64_t> stamp = stamped(payload)) {
            if (!into.first) into.first = *stamp;

            if (picture) into.stamps.push_back(*stamp);
        }

        if (!picture && !into.data.empty()) into.closed = true;

        payload = payload.subspan(header);
    } else if (into.data.empty() && !into.first) {
        return;
    }

    if (into.closed) return;

    const std::size_t most = picture ? most_picture : most_sound;
    const std::size_t taken = std::min(payload.size(), most - std::min(most, into.data.size()));

    into.data.insert(into.data.end(), payload.begin(), payload.begin() + static_cast<std::ptrdiff_t>(taken));
}

// The frame rate of a picture by its timestamps: the most common step between them in order, when
// there are at least `fewest_steps`.
[[nodiscard]] std::optional<Ratio> rate_of(std::vector<std::uint64_t> stamps) {
    std::sort(stamps.begin(), stamps.end());
    stamps.erase(std::unique(stamps.begin(), stamps.end()), stamps.end());

    std::map<std::uint64_t, std::size_t> steps;

    for (std::size_t one = 1; one < stamps.size(); ++one) ++steps[stamps[one] - stamps[one - 1]];

    std::size_t counted = 0;
    std::size_t most = 0;
    std::uint64_t common = 0;

    for (const auto& [step, many] : steps) {
        counted += many;

        if (many > most) {
            most = many;
            common = step;
        }
    }

    if (counted < fewest_steps || common == 0) return std::nullopt;

    return frame_rate_of(static_cast<double>(ticks) / static_cast<double>(common));
}

// The elementary streams of the first bytes `head`: each stream's packets gathered, then a
// picture's parameter sets and frame rate, a sound's frame, and a sound's delay after the first
// picture by their first timestamps.
void read_elementary(std::span<const std::byte> head, std::size_t step, std::size_t lead, Gathered& out) {
    std::map<std::uint16_t, std::pair<std::size_t, Gathering>> streams;

    for (std::size_t index = 0; index < out.into.streams.size(); ++index)
        if (const std::optional<std::uint32_t> pid = out.into.streams[index].number) streams[static_cast<std::uint16_t>(*pid)].first = index;

    each_packet(head, step, lead, [&](const Packet& one) {
        const auto found = streams.find(one.pid);

        if (found == streams.end() || one.payload.empty()) return;

        gather(one, out.into.streams[found->second.first].kind == Stream::Kind::video, found->second.second);
    });

    std::optional<std::uint64_t> pictured;

    for (auto& [pid, held] : streams) {
        Stream& stream = out.into.streams[held.first];
        const Gathering& got = held.second;

        if (stream.kind == Stream::Kind::video) {
            read_sequence(got.data, stream);
            read_encoded(got.data, 0, stream);

            if (!stream.frame_rate) stream.frame_rate = rate_of(got.stamps);

            if (!pictured) pictured = got.first;
        } else if (stream.kind == Stream::Kind::audio) {
            read_sound(got.data, stream);
        }
    }

    if (!pictured) return;

    for (auto& [pid, held] : streams) {
        Stream& stream = out.into.streams[held.first];

        if (stream.kind != Stream::Kind::audio || !held.second.first) continue;

        const std::uint64_t ahead = (*held.second.first + clock_turn - *pictured) % clock_turn;
        const std::int64_t apart = ahead < clock_turn / 2 ? static_cast<std::int64_t>(ahead) : static_cast<std::int64_t>(ahead) - static_cast<std::int64_t>(clock_turn);

        stream.delay = std::chrono::milliseconds{apart * 1000 / static_cast<std::int64_t>(ticks)};
    }
}

// The program clock of `pid` in the packets of `data`, the first or the last one.
[[nodiscard]] std::optional<std::uint64_t> clock_in(std::span<const std::byte> data, std::size_t step, std::size_t lead, std::uint16_t pid, bool last) {
    std::optional<std::uint64_t> made;

    each_packet(data, step, lead, [&](const Packet& one) {
        if (one.pid == pid && one.clock && (last || !made)) made = one.clock;
    });

    return made;
}

}

// Whether `head`, the first bytes of a file, opens a transport stream of `step`-byte packets: the
// sync byte at the start of each of the first three.
bool transported(std::span<const std::byte> head, std::size_t step) {
    const std::size_t lead = step - packet_size;

    for (std::size_t one = 0; one < 3; ++one)
        if (lead + one * step >= head.size() || byte_at(head, lead + one * step) != 0x47) return false;

    return true;
}

// Parses a transport stream of `size` bytes in packets of `step` bytes (188, or 192 for BDAV): the
// tables of the first program in the first `scanned` bytes, the duration from the program clock
// in those and in the last `scanned` bytes. Sets the type, the streams, the duration with the
// bitrate it makes over the file's size, and the container (MPEG-TS or BDAV).
Task<void> read_mpegts(Reader& from, std::uint64_t size, std::size_t step, Gathered& out) {
    const std::size_t lead = step - packet_size;
    const bool hdmv = step != packet_size;
    const Bytes head = co_await from.read(0, static_cast<std::size_t>(std::min<std::uint64_t>(size, scanned)));

    out.into.type = "video/mp2t";
    out.into.container = Container{.format = hdmv ? "BDAV" : "MPEG-TS"};

    std::map<std::uint16_t, Section> sections;
    std::optional<std::uint16_t> program;
    std::uint16_t clocked = no_pid;
    bool listed = false;

    each_packet(head, step, lead, [&](const Packet& one) {
        if (listed || one.payload.empty() || (one.pid != 0 && one.pid != program)) return;

        if (!sections[one.pid].add(one)) return;

        const Bytes& table = sections[one.pid].data;

        if (one.pid == 0) {
            if (!program) program = program_of(table);
        } else if (!table.empty() && byte_at(table, 0) == 0x02) {
            read_streams(table, hdmv, clocked, out);
            listed = true;
        }
    });

    if (!listed) {
        out.damage();

        co_return;
    }

    read_elementary(head, step, lead, out);

    if (clocked == no_pid) co_return;

    const std::optional<std::uint64_t> first = clock_in(head, step, lead, clocked, false);
    const std::uint64_t tail_at = size > scanned ? (size - scanned) / step * step : 0;
    const Bytes tail = co_await from.read(tail_at, static_cast<std::size_t>(size - tail_at));
    const std::optional<std::uint64_t> last = clock_in(tail, step, lead, clocked, true);

    if (!first || !last) co_return;

    const std::uint64_t span = (*last + clock_turn - *first) % clock_turn;

    if (span == 0) co_return;

    const std::chrono::milliseconds lasting{static_cast<std::int64_t>(span * 1000 / ticks)};

    out.into.properties.duration = lasting;

    if (lasting.count() > 0) out.into.properties.bitrate = static_cast<std::uint32_t>(std::min<std::uint64_t>(size * 8 * 1000 / static_cast<std::uint64_t>(lasting.count()), 0xFFFFFFFFu));
}

}
