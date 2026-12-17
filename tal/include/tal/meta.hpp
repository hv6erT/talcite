#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "tal/bytes.hpp"
#include "tal/fs.hpp"
#include "tal/path.hpp"
#include "tal/port.hpp"
#include "tal/progress.hpp"
#include "tal/task.hpp"

namespace tal::meta {

enum class Scheme : std::uint8_t { id3v2, id3v1, vorbis, ape, itunes, pdf, matroska, exif, xmp, iptc, riff };

using Value = std::variant<std::string, std::int64_t>;

struct Field {
    Scheme scheme = Scheme::id3v2;
    std::string key;
    Value value;

    friend bool operator==(const Field&, const Field&) = default;
};

enum class Role : std::uint8_t { front, back, artist, other };

struct Picture {
    Role role = Role::other;
    std::string type;
    std::string said;
    std::size_t size = 0;

    friend bool operator==(const Picture&, const Picture&) = default;
};

struct Properties {
    std::optional<std::chrono::milliseconds> duration;
    std::optional<std::uint32_t> rate;
    std::optional<std::uint16_t> channels;
    std::optional<std::uint16_t> depth;
    std::optional<std::uint32_t> bitrate;

    friend bool operator==(const Properties&, const Properties&) = default;
};

enum class Transfer : std::uint8_t { standard, pq, hlg };

enum class BitrateMode : std::uint8_t { constant, variable };

enum class Scan : std::uint8_t { progressive, interlaced, mbaff };

struct Ratio {
    std::uint32_t numerator = 0;
    std::uint32_t denominator = 1;

    friend bool operator==(const Ratio&, const Ratio&) = default;
};

struct Chromaticity {
    double x = 0;
    double y = 0;

    friend bool operator==(const Chromaticity&, const Chromaticity&) = default;
};

struct Mastering {
    std::array<Chromaticity, 3> primaries{};
    Chromaticity white{};
    double darkest = 0;
    double brightest = 0;

    friend bool operator==(const Mastering&, const Mastering&) = default;
};

struct Colour {
    std::optional<std::uint8_t> primaries{};
    std::optional<std::uint8_t> transfer{};
    std::optional<std::uint8_t> matrix{};
    std::optional<bool> full_range{};
    std::optional<std::uint16_t> brightest_content{};
    std::optional<std::uint16_t> brightest_frame{};
    std::optional<Mastering> mastering{};

    friend bool operator==(const Colour&, const Colour&) = default;
};

struct DolbyVision {
    std::uint8_t version_major = 0;
    std::uint8_t version_minor = 0;
    std::uint8_t profile = 0;
    std::uint8_t level = 0;
    bool rpu = false;
    bool el = false;
    bool bl = false;
    std::uint8_t compatibility = 0;

    friend bool operator==(const DolbyVision&, const DolbyVision&) = default;
};

struct Blocking {
    std::uint16_t shortest = 0;
    std::uint16_t longest = 0;
    std::uint32_t smallest = 0;
    std::uint32_t largest = 0;

    friend bool operator==(const Blocking&, const Blocking&) = default;
};

struct Mpeg {
    enum class Version : std::uint8_t { one, two, two_half };
    enum class Mode : std::uint8_t { stereo, joint, dual, mono };

    Version version = Version::one;
    std::uint8_t layer = 3;
    Mode mode = Mode::stereo;
    std::uint8_t emphasis = 0;
    bool guarded = false;
    bool copyrighted = false;
    bool original = false;
    std::optional<std::uint16_t> delay;
    std::optional<std::uint16_t> padding;
    std::optional<double> track_gain;
    std::optional<double> album_gain;
    std::optional<double> peak;
    bool mid_side = false;
    bool intensity = false;

    friend bool operator==(const Mpeg&, const Mpeg&) = default;
};

struct Stream {
    enum class Kind : std::uint8_t { video, audio, subtitle };

    Kind kind = Kind::video;
    std::string codec{};
    std::string language{};
    std::string name{};
    std::optional<std::uint32_t> width{};
    std::optional<std::uint32_t> height{};
    std::optional<std::uint16_t> depth{};
    std::optional<Transfer> transfer{};
    std::optional<std::uint16_t> channels{};
    std::optional<std::uint32_t> rate{};
    std::optional<std::uint32_t> bitrate{};
    std::optional<std::uint32_t> number{};
    std::string profile{};
    std::string chroma{};
    std::optional<Ratio> frame_rate{};
    std::optional<bool> constant_rate{};
    std::optional<std::uint64_t> frames{};
    std::optional<Ratio> aspect{};
    std::optional<Colour> colour{};
    std::optional<std::uint64_t> bytes{};
    std::optional<bool> by_default{};
    std::optional<bool> forced{};
    std::optional<bool> hearing_impaired{};
    std::optional<bool> commentary{};
    std::string layout{};
    std::string commercial{};
    std::optional<BitrateMode> bitrate_mode{};
    std::optional<std::uint32_t> peak_bitrate{};
    std::optional<bool> lossless{};
    std::optional<std::chrono::milliseconds> delay{};
    std::string encoder{};
    std::string settings{};
    std::optional<DolbyVision> dolby_vision{};
    std::string codec_id{};
    std::optional<std::uint64_t> samples{};
    std::optional<std::array<std::byte, 16>> md5{};
    std::optional<Blocking> blocking{};
    std::optional<Mpeg> mpeg{};
    std::optional<std::chrono::milliseconds> duration{};
    std::optional<bool> cabac{};
    std::optional<std::uint8_t> references{};
    std::optional<Scan> scan{};

    friend bool operator==(const Stream&, const Stream&) = default;
};

struct Container {
    std::string format{};
    std::string version{};
    std::string id{};
    std::string application{};
    std::string library{};
    std::optional<std::chrono::system_clock::time_point> made{};
    std::optional<int> offset{};
    std::vector<std::string> brands{};

    friend bool operator==(const Container&, const Container&) = default;
};

struct Sheet {
    double width = 0;
    double height = 0;
    std::uint32_t pages = 0;

    friend bool operator==(const Sheet&, const Sheet&) = default;
};

struct Document {
    std::string version;
    std::uint32_t pages = 0;
    std::vector<Sheet> sheets;
    std::uint32_t with_text = 0;
    std::uint32_t fonts = 0;
    std::uint32_t embedded = 0;
    std::uint32_t bookmarks = 0;
    std::uint32_t links = 0;
    bool form = false;
    bool encrypted = false;

    friend bool operator==(const Document&, const Document&) = default;
};

struct Place {
    double latitude = 0;
    double longitude = 0;
    std::optional<double> altitude;

    friend bool operator==(const Place&, const Place&) = default;
};

struct Photo {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint8_t orientation = 1;
    std::string make;
    std::string model;
    std::string taken;
    std::optional<Place> place;

    friend bool operator==(const Photo&, const Photo&) = default;
};

struct Change {
    Scheme scheme = Scheme::exif;
    std::string key;
    std::vector<Value> values;

    friend bool operator==(const Change&, const Change&) = default;
};

struct Cover {
    std::string type;
    Bytes bytes;

    friend bool operator==(const Cover&, const Cover&) = default;
};

struct Edit {
    std::optional<std::uint8_t> orientation;
    std::optional<std::string> taken;
    std::optional<std::string> description;
    std::optional<std::vector<std::string>> keywords;
    std::optional<std::int64_t> rating;
    std::optional<std::string> creator;
    std::optional<std::string> copyright;

    std::optional<std::string> title;
    std::optional<std::string> artist;
    std::optional<std::string> album_artist;
    std::optional<std::string> album;
    std::optional<std::string> date;
    std::optional<std::string> genre;
    std::optional<std::uint32_t> track;
    std::optional<std::uint32_t> tracks;
    std::optional<std::uint32_t> disc;
    std::optional<std::uint32_t> discs;
    std::optional<std::string> recording_id;
    std::optional<std::string> release_id;
    std::optional<std::string> release_group_id;
    std::optional<std::string> album_artist_id;
    std::optional<std::string> composer;
    std::optional<std::string> label;
    std::optional<std::string> catalog;
    std::optional<std::string> isrc;
    std::optional<std::string> track_gain;
    std::optional<std::string> track_peak;
    std::optional<std::string> album_gain;
    std::optional<std::string> album_peak;
    std::optional<std::optional<Cover>> cover;

    friend bool operator==(const Edit&, const Edit&) = default;
};

struct Chapter {
    std::chrono::milliseconds start{0};
    std::optional<std::chrono::milliseconds> end;
    std::string title;
    std::string language;

    friend bool operator==(const Chapter&, const Chapter&) = default;
};

struct Attachment {
    std::string name;
    std::string type;
    std::uint64_t size = 0;
    std::string description;

    friend bool operator==(const Attachment&, const Attachment&) = default;
};

struct Description {
    std::string type;
    Properties properties;
    std::vector<Stream> streams;
    std::vector<Field> fields;
    std::vector<Picture> pictures;
    std::optional<Document> document;
    std::optional<Photo> photo;
    std::optional<Container> container;
    std::vector<Chapter> chapters;
    std::vector<Attachment> attachments;
    bool damaged = false;

    friend bool operator==(const Description&, const Description&) = default;
};

struct Loudness {
    std::optional<double> integrated;
    double peak = 0;
    std::vector<std::uint32_t> histogram;

    friend bool operator==(const Loudness&, const Loudness&) = default;
};

struct Check {
    enum class Verdict : std::uint8_t { sound, damaged, unproven, unsupported };

    Verdict verdict = Verdict::unsupported;
    std::uint64_t frames = 0;
    std::uint64_t damaged = 0;
    std::optional<std::uint64_t> damaged_at;
    std::optional<std::chrono::milliseconds> damaged_when;
    std::optional<std::uint64_t> samples;
    std::optional<std::array<std::byte, 16>> md5;
    std::optional<Loudness> loudness;

    friend bool operator==(const Check&, const Check&) = default;
};

struct Listening {
    std::vector<double> at{0.2, 0.5, 0.8};
    std::chrono::milliseconds span{4000};
    std::uint32_t size = 4096;

    friend bool operator==(const Listening&, const Listening&) = default;
};

struct Spectra {
    std::uint32_t rate = 0;
    std::uint16_t depth = 0;
    std::uint16_t used = 0;
    std::uint32_t size = 0;
    std::vector<std::vector<float>> frames;

    friend bool operator==(const Spectra&, const Spectra&) = default;
};

struct TrackRevision {
    std::uint32_t number = 0;
    std::optional<std::string> name;
    std::optional<std::string> language;
    std::optional<std::string> language_bcp47;
    std::optional<bool> by_default;
    std::optional<bool> forced;
    std::optional<bool> hearing_impaired;
    std::optional<bool> commentary;

    friend bool operator==(const TrackRevision&, const TrackRevision&) = default;
};

struct ChapterRevision {
    std::size_t index = 0;
    std::string title;

    friend bool operator==(const ChapterRevision&, const ChapterRevision&) = default;
};

struct Revision {
    std::optional<std::string> title;
    std::vector<TrackRevision> tracks;
    std::vector<ChapterRevision> chapters;

    friend bool operator==(const Revision&, const Revision&) = default;
};

class Reader {
public:
    virtual ~Reader() = default;

    [[nodiscard]] virtual Task<std::uint64_t> size() = 0;

    [[nodiscard]] virtual Task<Bytes> read(std::uint64_t at, std::size_t much) = 0;
};

class Held final : public Reader {
public:
    explicit Held(Bytes given) : bytes_(std::move(given)) {}

    [[nodiscard]] Task<std::uint64_t> size() override;

    [[nodiscard]] Task<Bytes> read(std::uint64_t at, std::size_t much) override;

private:
    Bytes bytes_;
};

[[nodiscard]] Task<Description> described(Reader& from);

[[nodiscard]] Task<Description> described(Path where, Port<fs::Files> files = {});

[[nodiscard]] Task<Bytes> pictured(Reader& from, std::size_t which);

[[nodiscard]] Task<Bytes> pictured(Path where, std::size_t which, Port<fs::Files> files = {});

[[nodiscard]] Task<void> write_edit(Path where, Edit edit, std::vector<Change> changes = {}, Port<fs::Files> files = {});

[[nodiscard]] Task<void> revise(Path where, Revision revision, Port<fs::Files> files = {});

[[nodiscard]] Task<Check> checked(Reader& from, Progress& progress);

[[nodiscard]] Task<Check> checked(Path where, Progress& progress, Port<fs::Files> files = {});

[[nodiscard]] Task<Spectra> spectra(Reader& from, Listening how);

[[nodiscard]] Task<Spectra> spectra(Path where, Listening how, Port<fs::Files> files = {});

[[nodiscard]] Loudness together(std::span<const Loudness> parts);

}
