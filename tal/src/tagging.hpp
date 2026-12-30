#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "tal/bytes.hpp"
#include "tal/meta.hpp"
#include "tal/task.hpp"

namespace tal::meta::tagging {

inline constexpr std::size_t most_text = std::size_t{1} << 20;
inline constexpr std::size_t most_block = std::size_t{16} << 20;
inline constexpr std::size_t most_packet = std::size_t{64} << 20;
inline constexpr std::size_t most_picture = std::size_t{64} << 20;
inline constexpr std::size_t window = std::size_t{64} << 10;
inline constexpr std::size_t most_held = std::size_t{64} << 20;
inline constexpr std::uint64_t unpack_times = 4;
inline constexpr std::uint64_t unpack_extra = most_packet;

[[nodiscard]] std::size_t windowed();

void set_window(std::size_t least);

class Walk {
public:
    Walk(Reader& from, std::uint64_t size, std::uint64_t at, std::uint64_t end);

    [[nodiscard]] static Task<Walk> over(Reader& from);

    [[nodiscard]] std::uint64_t at() const { return at_; }

    [[nodiscard]] std::uint64_t end() const { return end_; }

    [[nodiscard]] std::uint64_t left() const { return at_ < end_ ? end_ - at_ : 0; }

    [[nodiscard]] std::uint64_t size() const { return size_; }

    [[nodiscard]] bool spoiled() const { return spoiled_; }

    void spoil() { spoiled_ = true; }

    [[nodiscard]] Reader& reader() const { return *from_; }

    [[nodiscard]] Task<void> load(std::size_t much);

    [[nodiscard]] Task<Bytes> take(std::size_t much);

    [[nodiscard]] std::uint8_t u8();

    [[nodiscard]] std::uint16_t be16();

    [[nodiscard]] std::uint32_t be24();

    [[nodiscard]] std::uint32_t be32();

    [[nodiscard]] std::uint64_t be64();

    [[nodiscard]] std::uint16_t le16();

    [[nodiscard]] std::uint32_t le32();

    [[nodiscard]] Bytes bytes(std::size_t much);

    [[nodiscard]] std::string chars(std::size_t much);

    [[nodiscard]] bool ahead(std::string_view magic) const;

    void skip(std::uint64_t much);

    void seek(std::uint64_t to);

    [[nodiscard]] Walk part(std::uint64_t much);

private:
    [[nodiscard]] const std::byte* near(std::size_t much);

    Reader* from_;
    std::uint64_t size_;
    std::uint64_t at_;
    std::uint64_t end_;
    bool spoiled_ = false;
    std::shared_ptr<const Bytes> held_;
    std::span<const std::byte> window_;
    std::uint64_t window_at_ = 0;
};

struct Said {
    std::optional<std::uint8_t> orientation;
    std::string make;
    std::string model;
    std::string taken;
    std::optional<Place> place;
};

struct Shot {
    Said exif;
    Said xmp;
    Said iptc;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::optional<std::uint8_t> turned;
    std::string extended;
};

struct Spent {
    std::uint64_t size = 0;
    std::uint64_t held = 0;
    std::uint64_t unpacked = 0;
};

struct Gathered {
    explicit Gathered(Description& given, std::optional<std::size_t> picked = std::nullopt, Bytes* taken = nullptr)
        : into(given), wanted(picked), bytes(taken) {}

    Gathered(Description& given, const Gathered& beside) : into(given), wanted(beside.wanted), bytes(beside.bytes), spent(beside.spent) {}

    Description& into;
    std::optional<std::size_t> wanted;
    Bytes* bytes = nullptr;
    bool found = false;
    std::string refused;
    std::string codec;
    Stream lone;
    std::shared_ptr<Spent> spent = std::make_shared<Spent>();

    void add_field(Scheme scheme, std::string_view key, Value value);

    void stream(Stream one);

    void add_chapter(Chapter one);

    void add_attachment(Attachment one);

    [[nodiscard]] bool pictured(Picture one);

    [[nodiscard]] std::uint64_t unpackable() const;

    void count_unpacked(std::uint64_t much);

    void hand_over(Bytes data);

    [[nodiscard]] bool done() const { return found || !refused.empty(); }

    [[nodiscard]] bool wanting() const { return wanted && !found && *wanted == into.pictures.size(); }

    void damage() { into.damaged = true; }
};

class Bits {
public:
    explicit Bits(std::span<const std::byte> given) : data_(given) {}

    [[nodiscard]] std::uint64_t read(unsigned many);

    [[nodiscard]] std::uint64_t peek(unsigned many) const;

    [[nodiscard]] bool flag() { return read(1) != 0; }

    void skip(std::uint64_t many);

    [[nodiscard]] std::uint32_t golomb();

    [[nodiscard]] std::int64_t signed_golomb();

    [[nodiscard]] std::uint64_t at() const { return at_; }

    [[nodiscard]] std::uint64_t left() const { return at_ < data_.size() * 8 ? data_.size() * 8 - at_ : 0; }

    [[nodiscard]] bool spoiled() const { return spoiled_; }

private:
    std::span<const std::byte> data_;
    std::uint64_t at_ = 0;
    bool spoiled_ = false;
};

struct Box {
    std::string type;
    Walk body;
};

[[nodiscard]] Task<std::optional<Box>> boxed(Walk& parent, Gathered& out);

[[nodiscard]] std::optional<Bytes> inflated(std::span<const std::byte> given, std::size_t most, Gathered& out);

[[nodiscard]] bool valid_utf8(std::span<const std::byte> given);

[[nodiscard]] std::string latin1(std::span<const std::byte> given);

[[nodiscard]] std::string utf8(std::span<const std::byte> given);

[[nodiscard]] std::string utf16(std::span<const std::byte> given, bool big);

[[nodiscard]] std::string utf16(std::span<const std::byte> given);

[[nodiscard]] std::string upper(std::string ascii);

[[nodiscard]] std::uint32_t be32_of(std::span<const std::byte> given, std::size_t at);

[[nodiscard]] Role role_of(std::uint32_t kind);

[[nodiscard]] std::string image_type(std::span<const std::byte> head);

[[nodiscard]] std::string image_named(std::string_view said);

[[nodiscard]] std::optional<std::uint16_t> depth_in(std::string_view codec, std::span<const std::byte> data);

[[nodiscard]] Transfer transfer_of(std::uint64_t code);

void put_colours(const Colour& said, Stream& made, bool prevail);

void read_profile(std::string_view codec, std::span<const std::byte> data, Stream& made);

[[nodiscard]] std::string avc_named(unsigned profile, unsigned constraints, unsigned level);

[[nodiscard]] std::string hevc_named(unsigned profile, bool high, unsigned level);

[[nodiscard]] Bytes unescaped(std::span<const std::byte> given);

void read_sound(std::span<const std::byte> frame, Stream& made);

void read_aac_config(std::span<const std::byte> config, Stream& made);

void read_opus_config(unsigned channels, unsigned family, Stream& made);

void read_sequence(std::span<const std::byte> elementary, Stream& made);

void read_encoded(std::span<const std::byte> frame, unsigned length_size, Stream& made);

void read_configuration(std::span<const std::byte> record, Stream& made);

[[nodiscard]] std::optional<DolbyVision> dolby_vision_of(std::span<const std::byte> record);

[[nodiscard]] std::optional<Ratio> reduced(std::uint64_t numerator, std::uint64_t denominator);

[[nodiscard]] std::optional<Ratio> frame_rate_of(double per_second);

[[nodiscard]] std::string vfw_codec(std::string fourcc);

[[nodiscard]] std::string acm_codec(std::uint16_t tag);

[[nodiscard]] Task<std::uint64_t> id3v2(Walk& walk, Gathered& out);

[[nodiscard]] Task<bool> id3v2_at(Walk& walk);

[[nodiscard]] Task<std::uint64_t> id3v1(Reader& from, std::uint64_t size, std::uint64_t end, Gathered& out);

[[nodiscard]] Task<std::uint64_t> ape(Reader& from, std::uint64_t size, std::uint64_t end, Gathered& out);

[[nodiscard]] Task<std::uint64_t> ape_ahead(Walk& walk, Gathered& out);

[[nodiscard]] Task<bool> mpeg(Walk& walk, Gathered& out);

[[nodiscard]] Task<void> read_flac(Walk& walk, Gathered& out);

[[nodiscard]] Task<void> read_streaminfo(Walk& block, Gathered& out);

[[nodiscard]] Task<void> read_vorbis(Walk& block, Gathered& out);

[[nodiscard]] Task<void> read_picture_block(Walk& block, Gathered& out);

[[nodiscard]] Task<void> read_ogg(Reader& from, std::uint64_t size, Gathered& out);

[[nodiscard]] Task<void> read_mp4(Reader& from, std::uint64_t size, Gathered& out);

[[nodiscard]] Task<void> read_wavpack(Walk& walk, Gathered& out);

[[nodiscard]] Task<void> read_matroska(Reader& from, std::uint64_t size, Gathered& out);

[[nodiscard]] Task<void> read_avi(Reader& from, std::uint64_t size, Gathered& out);

[[nodiscard]] bool transported(std::span<const std::byte> head, std::size_t step);

[[nodiscard]] Task<void> read_mpegts(Reader& from, std::uint64_t size, std::size_t step, Gathered& out);

[[nodiscard]] Task<bool> pdf_at(Reader& from, std::uint64_t size);

[[nodiscard]] Task<void> read_pdf(Reader& from, std::uint64_t size, Gathered& out);

[[nodiscard]] std::uint64_t pdf_looks();

[[nodiscard]] std::string_view tag_name(std::string_view group, std::uint16_t number);

[[nodiscard]] std::string_view dataset_name(std::uint8_t record, std::uint8_t number);

[[nodiscard]] std::string_view space_prefix(std::string_view uri);

[[nodiscard]] Task<bool> exif(Reader& from, std::uint64_t size, std::uint64_t base, std::uint64_t end, bool whole, Gathered& out, Shot& shot);

void read_xmp(std::string_view packet, Gathered& out, Shot& shot);

void read_iim(std::span<const std::byte> data, Gathered& out, Shot& shot);

void read_resources(std::span<const std::byte> data, Gathered& out, Shot& shot);

[[nodiscard]] Photo photo_of(const Shot& shot);

[[nodiscard]] Task<void> read_jpeg(Reader& from, std::uint64_t size, Gathered& out);

[[nodiscard]] Task<void> read_png(Reader& from, std::uint64_t size, Gathered& out);

[[nodiscard]] Task<void> read_webp(Reader& from, std::uint64_t size, Gathered& out);

[[nodiscard]] Task<void> read_tiff(Reader& from, std::uint64_t size, Gathered& out);

[[nodiscard]] Task<void> read_heif(Reader& from, std::uint64_t size, bool avif, Gathered& out);

[[nodiscard]] bool xmp_marked(std::string_view head);

[[nodiscard]] Task<void> read_sidecar(Reader& from, std::uint64_t size, Gathered& out);

struct ExifChange {
    std::string_view group;
    std::uint16_t tag = 0;
    std::vector<Value> values;
};

struct IptcChange {
    std::uint8_t number = 0;
    std::vector<Value> values;
};

struct Piece {
    std::uint64_t from = 0;
    std::uint64_t much = 0;
    Bytes made;
};

[[nodiscard]] std::optional<std::uint16_t> tag_number(std::string_view group, std::string_view name);

[[nodiscard]] std::optional<std::uint8_t> dataset_number(std::uint8_t record, std::string_view name);

[[nodiscard]] std::string_view space_uri(std::string_view prefix);

[[nodiscard]] Bytes exif_rewritten(std::span<const std::byte> given, const std::vector<ExifChange>& changes);

[[nodiscard]] std::string xmp_rewritten(std::string_view given, const std::vector<Change>& changes, std::string_view extension, std::size_t most);

[[nodiscard]] Bytes iim_rewritten(std::span<const std::byte> given, const std::vector<IptcChange>& changes);

[[nodiscard]] Bytes resources_rewritten(std::span<const std::byte> given, const Bytes& iim);

[[nodiscard]] Task<std::vector<Piece>> planned(Reader& from, const Edit& edit, const std::vector<Change>& changes);

[[nodiscard]] Task<std::vector<Piece>> sidecar_plan(Reader& from, std::uint64_t size, const Edit& edit, const std::vector<Change>& changes);

[[nodiscard]] Task<std::optional<std::vector<Piece>>> sound_planned(Reader& from, std::uint64_t size, const Bytes& head, const Edit& edit, const std::vector<Change>& changes);

[[nodiscard]] Task<void> gather(Reader& from, Gathered& out);

}
