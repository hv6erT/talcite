#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tal/bytes.hpp"
#include "tal/executor.hpp"
#include "tal/fs.hpp"
#include "tal/meta.hpp"
#include "tal/path.hpp"
#include "tal/port.hpp"
#include "tal/task.hpp"
#include "tal/trouble.hpp"

#include "tal/testing.hpp"

// Trials of `meta::revised`, which changes a Matroska file in place. Most files are put together
// here element by element, each trial shaping the room around what it changes (the Voids, the
// SeekHead, the size of the Segment); one was written by ffmpeg. After every change the whole file
// is walked again (`sound`): the sizes of all the elements we know add up, every CRC-32 is right
// and every entry of every SeekHead points to its element. What the readers say of it is matched
// against what they said before, with only the revised things changed. The changed files were also
// given to ffprobe once, outside the trials: it read them as revised, and the frames of the ffmpeg
// file decoded to the same sums as before.

namespace {

namespace meta = tal::meta;

using tal::Bytes;
using tal::Path;

constexpr std::uint32_t ebml_head = 0x1A45DFA3;
constexpr std::uint32_t segment = 0x18538067;
constexpr std::uint32_t seek_head = 0x114D9B74;
constexpr std::uint32_t seek = 0x4DBB;
constexpr std::uint32_t seek_id = 0x53AB;
constexpr std::uint32_t seek_position = 0x53AC;
constexpr std::uint32_t info = 0x1549A966;
constexpr std::uint32_t title = 0x7BA9;
constexpr std::uint32_t tracks = 0x1654AE6B;
constexpr std::uint32_t track_entry = 0xAE;
constexpr std::uint32_t chapters = 0x1043A770;
constexpr std::uint32_t edition_entry = 0x45B9;
constexpr std::uint32_t chapter_atom = 0xB6;
constexpr std::uint32_t chapter_display = 0x80;
constexpr std::uint32_t cluster = 0x1F43B675;
constexpr std::uint32_t void_element = 0xEC;
constexpr std::uint32_t crc_element = 0xBF;

// The masters `sound` walks into.
constexpr std::uint32_t masters[] = {segment, seek_head, seek, info, tracks, track_entry, chapters, edition_entry, chapter_atom, chapter_display, 0x1254C367, 0x7373};

// a.mkv, 2834 bytes: two seconds of FFV1 video, two FLAC tracks (Polish, named "Lektor" and the
// default one; English), SubRip subtitles in Polish, the title "Stary" and two chapters
// ("Pierwszy" and "Drugi"), written by ffmpeg. Its SeekHead has a Void of 77 bytes after it;
// Info, Tracks, Chapters and Tags follow each other with nothing between.
constexpr std::string_view ffmpeg_file =
"1a45dfa3a34286810142f7810142f2810442f381084282886d6174726f736b6142878104428581021853806701000000"
    "00000ade114d9b74cfbf84c420da3a4dbb8b53ab841549a96653ac81a14dbb8b53ab841654ae6b53ac81d44dbb8c53ab"
    "841043a77053ac8202944dbb8c53ab841254c36753ac8202ef4dbb8c53ab841c53bb6b53ac820ab1ec01000000000000"
    "440000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000001549a966aebf84ea34ca032ad7b1830f42407ba98553746172794d"
    "80844c6176665741844c617666448988409f4000000000001654ae6b41babf84b096b4a5ae0100000000000087d78101"
    "73c58800000000000000019c810022b59c83756e6488810083810123e383843b9aca00868f565f4d532f5646572f464f"
    "55524343e094b08110ba81109a810255b08855b1810055b9810255ee8100ec0100000000000002000063a2a828000000"
    "100000001000000001001800464656310003000000000000000000000000000000000000ae0100000000000070d78102"
    "73c58800000000000000029c8100536e864c656b746f7222b59c83706f6c8686415f464c4143838102e1919f8101b588"
    "40bf4000000000006264811055ee810063a2aa664c6143800000220240024000000b00000d01f400f000003e8022054b"
    "0f4ee3aba7e05490fd09d5799dae010000000000006ad7810373c58800000000000000039c810022b59c83656e678881"
    "008686415f464c4143838102e1919f8101b58840bf4000000000006264811055ee810063a2aa664c6143800000220240"
    "024000000b00000d01f400f000003e8022054b0f4ee3aba7e05490fd09d5799dae010000000000002fd7810473c58800"
    "000000000000049c810022b59c83706f6c888100868b535f544558542f5554463883811155ee81001043a770d6bf84b3"
    "2f026445b9010000000000004645db8101b69f73c4810191810092843b9aca00809085885069657277737a79437c8375"
    "6e64b69f73c4810291843b9aca00928477359400808d85854472756769437c83756e641254c367413dbf847031669273"
    "73cb63c08b63c588000000000000000167c89645a387454e434f4445524487894c617663206666763167c8a145a38844"
    "55524154494f4e44879330303a30303a30322e303030303030303030007373cb63c08b63c588000000000000000267c8"
    "9645a387454e434f4445524487894c61766320666c616367c8a145a3884455524154494f4e44879330303a30303a3032"
    "2e303030303030303030007373cb63c08b63c588000000000000000367c89645a387454e434f4445524487894c617663"
    "20666c616367c8a145a3884455524154494f4e44879330303a30303a30322e303030303030303030007373ca63c08b63"
    "c588000000000000000467c89545a387454e434f4445524487884c6176632073727467c8a145a3884455524154494f4e"
    "44879330303a30303a30312e303030303030303030001f43b6754679bf84ffbf70f7e78100a3417481000080e4640b3e"
    "9d687384fea8e5a7e1e82942264cc00071800075847d180f22bd477892498000fa73f7286c003e7c7ea3f90cb08007c7"
    "1fa871e180f5e0003ce0003d241481a0f307912a0007cb9efdbd5d72000f4404383141141100fe2075ef7fca60d3f140"
    "00f490e18e31c628c51000fa0007cfcae96fe1000f90001d218b0c5862c32432430003e5c92432431c31c31c31c31fa8"
    "e31c638c508a11422f5142284508a1284a12fca128461184611847f1846118461184611fc611846118462311e0007300"
    "08a708000940006a0038002140078000550001a0884c4bb3b03b60005a8001c8003e50003a8002d0003e4229f8000e70"
    "784fcbc03f0000b5000990002c8001ee210000ce1c30005a0005d040000791fc003e50e414924a42aaa494cbc98c1ad6"
    "87f5dbea03e000550140070003ac000428000940018a207400720c00042800096000b50005a8001cc07a0c83c0016a7e"
    "7c000f8c90003e700f4000b50005cf000da45a1f07e3f0002d45ec50a38f82000080fff8240800ca000000ce76a38f83"
    "000080fff8240800ca000000ce76a08da18784000000416c619b8203e8a38f82004880fff8240801cd000000a20ea38f"
    "83004880fff8240801cd000000a20ea38f82009080fff8240802c40000001686a38f83009080fff8240802c400000016"
    "86a38f8200d880fff8240803c30000007afea38f8300d880fff8240803c30000007afea38f82012080fff8240804d600"
    "0000ff93a38f83012080fff8240804d6000000ff93a38f82016880fff8240805d100000093eba38f83016880fff82408"
    "05d100000093eba38f8201b080fff8240806d80000002763a38f8301b080fff8240806d80000002763a38f8201f880ff"
    "f8240807df0000004b1ba38f8301f880fff8240807df0000004b1ba38f82024080fff8240808f2000000adbca38f8302"
    "4080fff8240808f2000000adbca38f82028880fff8240809f5000000c1c4a38f83028880fff8240809f5000000c1c4a3"
    "8f8202d080fff824080afc000000754ca38f8302d080fff824080afc000000754ca38f82031880fff824080bfb000000"
    "1934a38f83031880fff824080bfb0000001934a38f82036080fff824080cee0000009c59a38f83036080fff824080cee"
    "0000009c59a38f8203a880fff824080de9000000f021a38f8303a880fff824080de9000000f021a3412b8103e80000cf"
    "511f22bd471e24bb4b749a4d813e5cf7458b164448910079e3dd1f08f2e380ed8f7499b24074f0001e320fff09c27cc4"
    "e1ca1c39f7e5be8ffd90007afe46719c67100078c85d5fbbaa6257ca8021ab1ac6b1ac6b1000f88fcf2f5dfc2001f27d"
    "8de378de378de33f7c778de378de378de36f3b46d1b46d1b46d1b79da368da368da368d7ceb1ac6b1ac6b1ac6be758d6"
    "358d6358d635f3ac6b1ac6b1ac691a7000b88002917f48d866815008196ec5f31362a80f44b97f93b628002c97f06851"
    "0000d0085847b5f8400169f6f657725e30c0016c6220784002e6bd9939066ba930666cd741bfa60cce0017288001ce02"
    "274000e90003d210003ac000529d7d8503d92e41f4bc9131e2907c410003a8002d6100059994f934a001f38682003863"
    "bd4307e410a38f8203f080fff824080ee000000044a9a38f8303f080fff824080ee000000044a9a38f82043880fff824"
    "080fe700000028d1a38f83043880fff824080fe700000028d1a38f82048080fff8240810ba00000009e2a38f83048080"
    "fff8240810ba00000009e2a38f8204c880fff8240811bd000000659aa38f8304c880fff8240811bd000000659aa38f82"
    "051080fff8240812b4000000d112a38f83051080fff8240812b4000000d112a38f82055880fff8240813b3000000bd6a"
    "a38f83055880fff8240813b3000000bd6aa38f8205a080fff8240814a60000003807a38f8305a080fff8240814a60000"
    "003807a38f8205e880fff8240815a1000000547fa38f8305e880fff8240815a1000000547fa38f82063080fff8240816"
    "a8000000e0f7a38f83063080fff8240816a8000000e0f7a38f82067880fff8240817af0000008c8fa38f83067880fff8"
    "240817af0000008c8fa38f8206c080fff8240818820000006a28a38f8306c080fff8240818820000006a28a38f820708"
    "80fff8240819850000000650a38f83070880fff8240819850000000650a38f82075080fff824081a8c000000b2d8a38f"
    "83075080fff824081a8c000000b2d8a39182079880fff874081b01bffa0000007748a39183079880fff874081b01bffa"
    "00000077481c53bb6ba8bf8416a58244bba0b38100b78af78101f1820432f08109b78ff78104f1820432f08201a2b282"
    "03e8";

// Bytes from a string of lower-case hexadecimal digits.
[[nodiscard]] Bytes lump(std::string_view hex) {
    Bytes made;

    const auto value = [](char one) -> int { return one <= '9' ? one - '0' : one - 'a' + 10; };

    for (std::size_t at = 0; at + 1 < hex.size(); at += 2) made.push_back(std::byte{static_cast<std::uint8_t>(value(hex[at]) * 16 + value(hex[at + 1]))});

    return made;
}

// `value` in `many` bytes, the highest first.
[[nodiscard]] Bytes big(std::uint64_t value, std::size_t many) {
    Bytes made;

    for (std::size_t at = many; at > 0; --at) made.push_back(static_cast<std::byte>(value >> (8 * (at - 1)) & 0xFFu));

    return made;
}

// The bytes of `one` and then of `other`.
[[nodiscard]] Bytes joined(Bytes one, const Bytes& other) {
    one.insert(one.end(), other.begin(), other.end());

    return one;
}

// An element of `id` around `body`, its size in `length` bytes (the fewest that hold it when zero).
[[nodiscard]] Bytes element(std::uint32_t id, const Bytes& body, std::size_t length = 0) {
    std::size_t id_length = 1;

    while (id_length < 4 && id >> (8 * id_length) != 0) ++id_length;

    if (length == 0) {
        length = 1;

        while (body.size() >= (std::uint64_t{1} << (7 * length)) - 1) ++length;
    }

    return joined(joined(big(id, id_length), big(body.size() | std::uint64_t{1} << (7 * length), length)), body);
}

// An element of `id` around the children `parts`, one after another.
[[nodiscard]] Bytes master(std::uint32_t id, const std::vector<Bytes>& parts, std::size_t length = 0) {
    Bytes body;

    for (const Bytes& one : parts) body = joined(std::move(body), one);

    return element(id, body, length);
}

// An element of an unsigned number in `many` bytes.
[[nodiscard]] Bytes number(std::uint32_t id, std::uint64_t value, std::size_t many = 1) { return element(id, big(value, many)); }

// An element of text.
[[nodiscard]] Bytes words(std::uint32_t id, std::string_view text) {
    const auto bytes = std::as_bytes(std::span{text.data(), text.size()});

    return element(id, Bytes(bytes.begin(), bytes.end()));
}

// A Void of `length` bytes in all, its body zeros.
[[nodiscard]] Bytes void_of(std::size_t length) {
    if (length <= 2 + 126) return element(void_element, Bytes(length - 2), 1);

    return element(void_element, Bytes(length - 9), 8);
}

// The CRC-32 of `data` (the polynomial of zlib, bit by bit).
[[nodiscard]] std::uint32_t crc_of(std::span<const std::byte> data) {
    std::uint32_t made = 0xFFFFFFFFu;

    for (const std::byte one : data) {
        made ^= std::to_integer<std::uint32_t>(one);

        for (int bit = 0; bit < 8; ++bit) made = (made >> 1) ^ (0xEDB88320u & (0u - (made & 1u)));
    }

    return ~made;
}

// A master element of `id` whose children `parts` follow a CRC-32 of them, its size in `length`
// bytes (the fewest when zero).
[[nodiscard]] Bytes checked(std::uint32_t id, const std::vector<Bytes>& parts, std::size_t length = 0) {
    Bytes body;

    for (const Bytes& one : parts) body = joined(std::move(body), one);

    const std::uint32_t sum = crc_of(body);
    Bytes crc{std::byte{0xBF}, std::byte{0x84}};

    for (int at = 0; at < 4; ++at) crc.push_back(static_cast<std::byte>(sum >> (8 * at) & 0xFFu));

    return element(id, joined(crc, body), length);
}

// The head of an element: its id, the bytes of its id and size, and its size (none when unknown).
struct Head {
    std::uint32_t id = 0;
    std::size_t length = 0;
    std::optional<std::uint64_t> size;
};

// The head of the element at `at` of `data`; none when there is none.
[[nodiscard]] std::optional<Head> head_at(const Bytes& data, std::size_t at) {
    if (at >= data.size()) return std::nullopt;

    const auto first = std::to_integer<unsigned>(data[at]);
    const std::size_t id_length = first >= 0x80 ? 1 : first >= 0x40 ? 2 : first >= 0x20 ? 3 : first >= 0x10 ? 4 : 0;

    if (id_length == 0 || at + id_length >= data.size()) return std::nullopt;

    Head made;

    for (std::size_t one = 0; one < id_length; ++one) made.id = made.id << 8 | std::to_integer<std::uint32_t>(data[at + one]);

    const auto lead = std::to_integer<unsigned>(data[at + id_length]);
    std::size_t size_length = 1;

    while (size_length <= 8 && (lead & (0x80u >> (size_length - 1))) == 0) ++size_length;

    if (size_length > 8 || at + id_length + size_length > data.size()) return std::nullopt;

    std::uint64_t value = 0;

    for (std::size_t one = 0; one < size_length; ++one) value = value << 8 | std::to_integer<std::uint64_t>(data[at + id_length + one]);

    value &= (std::uint64_t{1} << (7 * size_length)) - 1;
    made.length = id_length + size_length;

    if (value != (std::uint64_t{1} << (7 * size_length)) - 1) made.size = value;

    return made;
}

// The number of the `many` bytes of `data` at `at`.
[[nodiscard]] std::uint64_t number_at(const Bytes& data, std::size_t at, std::size_t many) {
    std::uint64_t made = 0;

    for (std::size_t one = 0; one < many; ++one) made = made << 8 | std::to_integer<std::uint64_t>(data[at + one]);

    return made;
}

// Whether the children of the body from `from` to `to` of `data` fill it exactly, a CRC-32 first
// among them holds the sum of the others, those that are masters are sound in turn, and each Seek
// of a SeekHead (when `data_at` is where the Segment's data starts) points to its element.
[[nodiscard]] bool children_sound(const Bytes& data, std::size_t from, std::size_t to, std::size_t data_at) {
    for (std::size_t at = from; at < to;) {
        const std::optional<Head> head = head_at(data, at);

        if (!head || !head->size || at + head->length + *head->size > to) return false;

        const std::size_t body = at + head->length;
        const std::size_t end = body + static_cast<std::size_t>(*head->size);

        if (head->id == crc_element) {
            const std::uint32_t sum = crc_of(std::span<const std::byte>{data}.subspan(end, to - end));

            std::uint32_t kept = 0;

            for (std::size_t one = 4; one > 0 && *head->size == 4; --one) kept = kept << 8 | std::to_integer<std::uint32_t>(data[body + one - 1]);

            if (at != from || *head->size != 4 || kept != sum) return false;
        }

        if (std::find(std::begin(masters), std::end(masters), head->id) != std::end(masters) && !children_sound(data, body, end, data_at)) return false;

        if (head->id == seek) {
            std::uint64_t id = 0;
            std::uint64_t position = 0;

            for (std::size_t inner = body; inner < end;) {
                const std::optional<Head> one = head_at(data, inner);
                const std::size_t many = static_cast<std::size_t>(*one->size);

                if (one->id == seek_id) id = number_at(data, inner + one->length, many);
                else if (one->id == seek_position) position = number_at(data, inner + one->length, many);

                inner += one->length + many;
            }

            const std::optional<Head> pointed = head_at(data, data_at + position);

            if (!pointed || pointed->id != id) return false;
        }

        at = end;
    }

    return true;
}

// How many elements of `id` the body from `from` to `to` of `data` holds, in it and in the masters
// within; the bodies of Voids and Clusters are not looked into. The body must be sound.
[[nodiscard]] std::size_t count_of(const Bytes& data, std::size_t from, std::size_t to, std::uint32_t id) {
    std::size_t made = 0;

    for (std::size_t at = from; at < to;) {
        const std::optional<Head> head = head_at(data, at);
        const std::size_t body = at + head->length;
        const std::size_t end = head->size ? body + static_cast<std::size_t>(*head->size) : to;

        if (head->id == id) ++made;

        if (std::find(std::begin(masters), std::end(masters), head->id) != std::end(masters)) made += count_of(data, body, end, id);

        at = end;
    }

    return made;
}

// How many elements of `id` the sound Matroska file `data` holds outside Voids and Clusters.
[[nodiscard]] std::size_t count_of(const Bytes& data, std::uint32_t id) { return count_of(data, 0, data.size(), id); }

// Whether the Matroska file `data` is sound: its EBML header, then its Segment, whose size (when
// known) reaches the end of the file and whose elements are sound (`children_sound`); the Clusters
// are not looked into.
[[nodiscard]] bool sound(const Bytes& data) {
    const std::optional<Head> header = head_at(data, 0);

    if (!header || header->id != ebml_head || !header->size) return false;

    const std::size_t at = header->length + static_cast<std::size_t>(*header->size);
    const std::optional<Head> whole = head_at(data, at);

    if (!whole || whole->id != segment || (whole->size && at + whole->length + *whole->size != data.size())) return false;

    return children_sound(data, at + whole->length, data.size(), at + whole->length);
}

// The shape of a film made by `film`: the room after its SeekHead and after its Tracks, the bytes
// of the size of its Info (the fewest when zero), its parts that a trial leaves out or moves, and
// the size of its Segment.
struct Shape {
    std::size_t after_head = 60;
    std::size_t info_size = 0;
    std::size_t after_tracks = 0;
    bool head = true;
    bool tracks_sought = true;
    bool chapters_late = false;
    bool second_head = false;
    bool sized = true;
    bool trailing = false;
    std::vector<Bytes> editions;
};

// The editions of chapters of most films: a hidden default one with "Ukryty", then the default one
// with "Jeden" (in Polish), a hidden chapter "Schowany" and a chapter at two seconds without a
// display.
[[nodiscard]] std::vector<Bytes> editions() {
    const Bytes hidden = master(edition_entry, {number(0x45BD, 1), number(0x45DB, 1), master(chapter_atom, {number(0x73C4, 1), number(0x91, 0), master(chapter_display, {words(0x85, "Ukryty")})})});
    const Bytes first = master(chapter_atom, {number(0x73C4, 2), number(0x91, 0), master(chapter_display, {words(0x85, "Jeden"), words(0x437C, "pol")})});
    const Bytes secret = master(chapter_atom, {number(0x73C4, 3), number(0x91, 1000000000, 4), number(0x98, 1), master(chapter_display, {words(0x85, "Schowany")})});
    const Bytes last = master(chapter_atom, {number(0x73C4, 4), number(0x91, 2000000000, 4)});

    return {hidden, master(edition_entry, {number(0x45DB, 1), first, secret, last})};
}

// A Matroska film of three seconds shaped by `shape`: Info with the title "Film", Tracks of VP8
// video, sound in Polish ("Lektor", the default track) and subtitles in BCP 47 "pl-PL" (forced),
// Chapters (`editions` unless the shape gives its own) and one Cluster. The SeekHead names Info,
// Tracks and Chapters (as the shape says) with positions of four bytes.
[[nodiscard]] Bytes film(const Shape& shape) {
    const Bytes header = master(ebml_head, {number(0x4286, 1), number(0x42F7, 1), number(0x42F2, 4), number(0x42F3, 8), words(0x4282, "matroska"), number(0x4287, 4), number(0x4285, 2)});
    const Bytes said = checked(info, {number(0x2AD7B1, 1000000, 3), element(0x4489, big(0x45BB8000, 4)), words(title, "Film"), words(0x4D80, "trial")}, shape.info_size);
    const Bytes video = master(track_entry, {number(0xD7, 1), number(0x73C5, 11), number(0x83, 1), words(0x86, "V_VP8"), master(0xE0, {number(0xB0, 16), number(0xBA, 16)})});
    const Bytes sound = master(track_entry, {number(0xD7, 2), number(0x73C5, 12), number(0x83, 2), words(0x86, "A_PCM/INT/LIT"), words(0x22B59C, "pol"), words(0x536E, "Lektor"), number(0x88, 1)});
    const Bytes subtitles = master(track_entry, {number(0xD7, 3), number(0x73C5, 13), number(0x83, 17), words(0x86, "S_TEXT/UTF8"), words(0x22B59C, "pol"), words(0x22B59D, "pl-PL"), number(0x88, 0), number(0x55AA, 1)});
    const Bytes listed = checked(tracks, {video, sound, subtitles});
    const Bytes marked = master(chapters, shape.editions.empty() ? editions() : shape.editions);
    const Bytes clustered = master(cluster, {number(0xE7, 0), element(0xA3, Bytes{std::byte{0x81}, std::byte{0}, std::byte{0}, std::byte{0x80}, std::byte{0x10}})});

    std::vector<std::pair<std::uint32_t, Bytes>> tops{{info, said}, {tracks, listed}};

    if (shape.after_tracks != 0) tops.emplace_back(void_element, void_of(shape.after_tracks));

    if (!shape.chapters_late) tops.emplace_back(chapters, marked);

    tops.emplace_back(cluster, clustered);

    if (shape.chapters_late) tops.emplace_back(chapters, marked);

    const auto seek_of = [](std::uint32_t id, std::uint64_t at) { return master(seek, {element(seek_id, big(id, 4)), number(seek_position, at, 4)}); };
    std::vector<std::uint32_t> sought{info};

    if (shape.tracks_sought) sought.push_back(tracks);

    std::vector<std::uint32_t> later;

    (shape.second_head ? later : sought).push_back(chapters);

    if (shape.second_head) sought.push_back(seek_head);

    const std::size_t head_length = shape.head ? master(seek_head, std::vector<Bytes>(sought.size(), seek_of(info, 0))).size() : 0;
    std::size_t at = head_length + shape.after_head;
    std::vector<std::pair<std::uint32_t, std::uint64_t>> places;

    for (const auto& [id, bytes] : tops) {
        places.emplace_back(id, at);
        at += bytes.size();
    }

    places.emplace_back(seek_head, at);

    const auto place_of = [&places](std::uint32_t id) {
        for (const auto& [which, at] : places)
            if (which == id) return at;

        return std::uint64_t{0};
    };

    std::vector<Bytes> seeks;

    for (const std::uint32_t id : sought) seeks.push_back(seek_of(id, place_of(id)));

    Bytes body = shape.head ? master(seek_head, seeks) : Bytes{};

    if (shape.after_head != 0) body = joined(std::move(body), void_of(shape.after_head));

    for (const auto& [id, bytes] : tops) body = joined(std::move(body), bytes);

    if (shape.second_head) {
        std::vector<Bytes> ends;

        for (const std::uint32_t id : later) ends.push_back(seek_of(id, place_of(id)));

        body = joined(std::move(body), master(seek_head, ends));
    }

    const Bytes whole = shape.sized ? element(segment, body, 8) : joined(joined(big(segment, 4), big(0x01FFFFFFFFFFFFFF, 8)), body);
    Bytes made = joined(header, whole);

    if (shape.trailing) made = joined(std::move(made), void_of(10));

    return made;
}

// A disk in memory whose files' times of change move on at each look after the first `steady`
// looks, as if someone wrote to them meanwhile.
class Shifting final : public tal::fs::Memory {
public:
    explicit Shifting(std::size_t steady) : steady_(steady) {}

    tal::Task<std::optional<tal::fs::Entry>> look(const Path& one) override {
        tal::Task<std::optional<tal::fs::Entry>> asked = Memory::look(one);
        std::optional<tal::fs::Entry> made = co_await std::move(asked);

        if (made && looks_++ >= steady_) made->modified += std::chrono::seconds{static_cast<int>(looks_)};

        co_return made;
    }

private:
    std::size_t steady_;
    std::size_t looks_ = 0;
};

// What a trial's change left: the bytes of the file, and the kind of trouble when the change was
// refused (empty when it was not).
struct Revised {
    Bytes bytes;
    std::string refused;
};

// The bytes `raw` written as a file on a disk in memory (`files`, set as the port of files while
// it lasts), changed by `revision` and read back.
[[nodiscard]] Revised revised(const Bytes& raw, const meta::Revision& revision, std::shared_ptr<tal::fs::Memory> files = std::make_shared<tal::fs::Memory>()) {
    tal::defaults().set<tal::fs::Files>(files);

    tal::Loop loop;
    const Path file{"/film.mkv"};
    Revised made;

    tal::wait(loop, tal::fs::write(file, raw));

    try {
        tal::wait(loop, meta::revise(file, revision));
    } catch (const tal::Trouble& why) {
        made.refused = std::string{tal::spoken(why.kind())};
    }

    made.bytes = tal::wait(loop, tal::fs::read(file)).value();
    tal::defaults().clear<tal::fs::Files>();

    return made;
}

// What the readers say of `data`.
[[nodiscard]] meta::Description described(const Bytes& data) {
    tal::Loop loop;
    meta::Held from{data};

    return tal::wait(loop, meta::described(from));
}

// The fields of `one` without its title, and with `title` when it is not empty.
void set_title(meta::Description& one, const std::string& title) {
    std::erase_if(one.fields, [](const meta::Field& field) { return field.key == "TITLE"; });

    if (!title.empty()) one.fields.insert(one.fields.begin(), meta::Field{meta::Scheme::matroska, "TITLE", title});
}

// The revision of the title alone.
[[nodiscard]] meta::Revision retitled(std::string title) {
    meta::Revision made;

    made.title = std::move(title);

    return made;
}

}

// A shorter title in an Info followed by Tracks: Info stays where it was and a Void of the bytes it
// lost (three, then two, the least a Void takes) follows it; the file keeps its length.
TRIAL("Revising: a shorter title written in place, a Void after it") {
    for (const std::string title : {"F", "Fi"}) {
        const Bytes raw = film({});
        const Revised got = revised(raw, retitled(title));
        meta::Description wanted = described(raw);

        set_title(wanted, title);

        SAME(got.refused, std::string{});
        SAME(got.bytes.size(), raw.size());
        OUGHT(sound(got.bytes));
        OUGHT(described(got.bytes) == wanted);
        SAME(count_of(got.bytes, void_element), std::size_t{2});
    }
}

// An Info whose size took eight bytes is written with its size in one: a title three bytes longer
// fits where it stood, with a Void of four bytes after it.
TRIAL("Revising: a size written in fewer bytes makes room") {
    const Bytes raw = film({.info_size = 8});
    const Revised got = revised(raw, retitled("Filmowy"));
    meta::Description wanted = described(raw);

    set_title(wanted, "Filmowy");

    SAME(got.refused, std::string{});
    SAME(got.bytes.size(), raw.size());
    OUGHT(sound(got.bytes));
    OUGHT(described(got.bytes) == wanted);
}

// A title one byte shorter leaves one byte, too few for a Void: the size of Info takes it, written
// in one byte more.
TRIAL("Revising: one byte left over goes into a longer size") {
    const Bytes raw = film({});
    const Revised got = revised(raw, retitled("Fil"));
    meta::Description wanted = described(raw);

    set_title(wanted, "Fil");

    SAME(got.refused, std::string{});
    SAME(got.bytes.size(), raw.size());
    OUGHT(sound(got.bytes));
    OUGHT(described(got.bytes) == wanted);
}

// An empty title takes the Title element away.
TRIAL("Revising: an empty title takes it away") {
    const Bytes raw = film({});
    const Revised got = revised(raw, retitled(""));
    meta::Description wanted = described(raw);

    set_title(wanted, "");

    SAME(got.refused, std::string{});
    SAME(got.bytes.size(), raw.size());
    OUGHT(sound(got.bytes));
    OUGHT(described(got.bytes) == wanted);
    SAME(count_of(raw, title), std::size_t{1});
    SAME(count_of(got.bytes, title), std::size_t{0});
}

// A longer name of a track fits into the Void after Tracks, which shrinks; a Void that it fills to
// the byte is gone.
TRIAL("Revising: a track grows into the Void after it") {
    for (const std::size_t room : {std::size_t{40}, std::size_t{5}}) {
        Shape shape;

        shape.after_tracks = room;

        const Bytes raw = film(shape);
        meta::Revision revision;

        revision.tracks.push_back({.number = 2, .name = "Lektor 2"});

        const Revised got = revised(raw, revision);
        meta::Description wanted = described(raw);

        wanted.streams[1].name = "Lektor 2";

        SAME(got.refused, std::string{});
        SAME(got.bytes.size(), raw.size());
        OUGHT(sound(got.bytes));
        OUGHT(described(got.bytes) == wanted);
    }
}

// Tracks without room after them go to the end of the Segment: the Segment's size grows by them,
// the SeekHead points to their new place and the old one is a Void. Each kind of change is there:
// a name, a language with BCP 47, one without (which takes the old BCP 47 away) and the flags.
TRIAL("Revising: tracks without room move to the end") {
    const Bytes raw = film({});
    meta::Revision revision;

    revision.tracks.push_back({.number = 1, .name = "Obraz", .language = "pol", .language_bcp47 = "pl", .commentary = true});
    revision.tracks.push_back({.number = 2, .name = "", .language = "eng", .by_default = false, .hearing_impaired = true});
    revision.tracks.push_back({.number = 3, .language = "ger", .by_default = true, .forced = false});

    const Revised got = revised(raw, revision);
    meta::Description wanted = described(raw);

    wanted.streams[0].name = "Obraz";
    wanted.streams[0].language = "pl";
    wanted.streams[0].commentary = true;
    wanted.streams[1].name = "";
    wanted.streams[1].language = "eng";
    wanted.streams[1].by_default = false;
    wanted.streams[1].hearing_impaired = true;
    wanted.streams[2].language = "ger";
    wanted.streams[2].by_default = true;
    wanted.streams[2].forced = false;

    SAME(got.refused, std::string{});
    OUGHT(got.bytes.size() > raw.size());
    OUGHT(sound(got.bytes));
    OUGHT(described(got.bytes) == wanted);
    SAME(count_of(got.bytes, 0x536E), std::size_t{1});
}

// The chapters of the default edition, as the readers count them (the hidden chapter not among
// them): the first one retitled in place, the one without a display given one, which moves
// Chapters to the end. Without a default edition shown, the first shown one is revised.
TRIAL("Revising: chapters of the shown edition retitled") {
    const Bytes raw = film({});
    meta::Revision revision;

    revision.chapters.push_back({.index = 0, .title = "Raz"});
    revision.chapters.push_back({.index = 1, .title = "Trzy"});

    const Revised got = revised(raw, revision);
    meta::Description wanted = described(raw);

    SAME(wanted.chapters.size(), std::size_t{2});

    wanted.chapters[0].title = "Raz";
    wanted.chapters[1].title = "Trzy";

    SAME(got.refused, std::string{});
    OUGHT(sound(got.bytes));
    OUGHT(described(got.bytes) == wanted);
    SAME(count_of(got.bytes, 0x85), count_of(raw, 0x85) + 1);

    const Bytes other = master(edition_entry, {master(chapter_atom, {number(0x73C4, 5), number(0x91, 0), master(chapter_display, {words(0x85, "Inny")})})});
    const Bytes plain = film({.editions = {editions()[0], other}});
    meta::Revision first;

    first.chapters.push_back({.index = 0, .title = "Nowy"});

    const Revised shown = revised(plain, first);
    meta::Description fallen = described(plain);

    SAME(fallen.chapters.size(), std::size_t{1});

    fallen.chapters[0].title = "Nowy";

    SAME(shown.refused, std::string{});
    OUGHT(sound(shown.bytes));
    OUGHT(described(shown.bytes) == fallen);
}

// With the size of the Segment unknown, what moves is appended and no size is written.
TRIAL("Revising: a Segment of unknown size") {
    const Bytes raw = film({.sized = false});
    meta::Revision revision = retitled("Film o wiele dłuższy");
    const Revised got = revised(raw, revision);
    meta::Description wanted = described(raw);

    set_title(wanted, "Film o wiele dłuższy");

    SAME(got.refused, std::string{});
    OUGHT(got.bytes.size() > raw.size());
    OUGHT(sound(got.bytes));
    OUGHT(described(got.bytes) == wanted);
}

// A SeekHead that does not name Tracks gets an entry for their new place, in the Void after it;
// without that Void nothing is written.
TRIAL("Revising: an entry added to the SeekHead, or refused without room") {
    meta::Revision revision;

    revision.tracks.push_back({.number = 2, .name = "Lektor ze zmienioną nazwą"});

    const Bytes raw = film({.tracks_sought = false});
    const Revised got = revised(raw, revision);
    meta::Description wanted = described(raw);

    wanted.streams[1].name = "Lektor ze zmienioną nazwą";

    SAME(got.refused, std::string{});
    OUGHT(sound(got.bytes));
    OUGHT(described(got.bytes) == wanted);

    const Bytes tight = film({.after_head = 0, .tracks_sought = false});
    const Revised refused = revised(tight, revision);

    SAME(refused.refused, std::string{"unsupported"});
    OUGHT(refused.bytes == tight);

    const Bytes headless = film({.after_head = 0, .head = false});

    SAME(revised(headless, revision).refused, std::string{"unsupported"});
}

// Chapters after the Cluster, named only by a second SeekHead at the end that the first names:
// they are found, and the entry of the second SeekHead follows them when they move.
TRIAL("Revising: chapters found through a second SeekHead") {
    const Bytes raw = film({.chapters_late = true, .second_head = true});
    meta::Revision revision;

    revision.chapters.push_back({.index = 0, .title = "Pierwszy rozdział filmu"});

    const Revised got = revised(raw, revision);
    meta::Description wanted = described(raw);

    SAME(wanted.chapters.size(), std::size_t{2});

    if (wanted.chapters.size() != 2) return;

    wanted.chapters[0].title = "Pierwszy rozdział filmu";

    SAME(got.refused, std::string{});
    OUGHT(sound(got.bytes));
    OUGHT(described(got.bytes) == wanted);
}

// Nothing can be appended to a Segment that does not end the file; what fits in place still can.
TRIAL("Revising: a Segment followed by more bytes") {
    const Bytes raw = film({.trailing = true});
    const Revised longer = revised(raw, retitled("Film o wiele dłuższy"));

    SAME(longer.refused, std::string{"unsupported"});
    OUGHT(longer.bytes == raw);

    const Revised shorter = revised(raw, retitled("F"));

    SAME(shorter.refused, std::string{});
    SAME(shorter.bytes.size(), raw.size());
}

// A track or a chapter that is not there, a file that is not Matroska and one cut short are
// refused, and nothing is written.
TRIAL("Revising: what cannot be revised is refused untouched") {
    const Bytes raw = film({});
    meta::Revision track;
    meta::Revision chapter;

    track.tracks.push_back({.number = 4, .name = "x"});
    chapter.chapters.push_back({.index = 2, .title = "x"});

    for (const meta::Revision& one : {track, chapter}) {
        const Revised got = revised(raw, one);

        SAME(got.refused, std::string{"missing"});
        OUGHT(got.bytes == raw);
    }

    const Bytes text = lump("3c3f786d6c2076657273696f6e3d22312e30223f3e");

    SAME(revised(text, retitled("x")).refused, std::string{"unsupported"});
    SAME(revised(Bytes(16), retitled("x")).refused, std::string{"unsupported"});

    const Bytes cut(raw.begin(), raw.begin() + 60);

    SAME(revised(cut, retitled("x")).refused, std::string{"malformed"});
}

// A file that changed between its reading and the writing is left as it is.
TRIAL("Revising: a file changed meanwhile is left alone") {
    const Bytes raw = film({});
    const Revised got = revised(raw, retitled("F"), std::make_shared<Shifting>(1));

    SAME(got.refused, std::string{"busy"});
    OUGHT(got.bytes == raw);
}

// The file of ffmpeg: a longer title moves Info to the end, a track and a chapter changed at once
// move Tracks and Chapters too; the inverse revision brings back what the readers said at first.
TRIAL("Revising: a file of ffmpeg revised and revised back") {
    const Bytes raw = lump(ffmpeg_file);
    meta::Revision revision = retitled("Gorączka");

    revision.tracks.push_back({.number = 2, .name = "Lektor PL", .language = "pol", .language_bcp47 = "pl-PL", .by_default = false});
    revision.tracks.push_back({.number = 4, .forced = true});
    revision.chapters.push_back({.index = 1, .title = "Koniec"});

    const Revised got = revised(raw, revision);
    const meta::Description before = described(raw);
    meta::Description wanted = before;

    set_title(wanted, "Gorączka");
    wanted.streams[1].name = "Lektor PL";
    wanted.streams[1].language = "pl-PL";
    wanted.streams[1].by_default = false;
    wanted.streams[3].forced = true;
    wanted.chapters[1].title = "Koniec";

    SAME(got.refused, std::string{});
    OUGHT(sound(raw));
    OUGHT(sound(got.bytes));
    OUGHT(described(got.bytes) == wanted);

    meta::Revision back = retitled("Stary");

    back.tracks.push_back({.number = 2, .name = "Lektor", .language = "pol", .by_default = true});
    back.tracks.push_back({.number = 4, .forced = false});
    back.chapters.push_back({.index = 1, .title = "Drugi"});

    const Revised again = revised(got.bytes, back);

    SAME(again.refused, std::string{});
    OUGHT(sound(again.bytes));
    OUGHT(described(again.bytes) == before);
}
