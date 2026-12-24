#include "sixeling.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace tal::sixeling {

// Sixel: an image as a string of characters that the terminal draws as pixels, ported from
// talcite's sixel.cpp. Six rows of pixels make one band; within a band each color goes in a
// separate pass, and a character from ? to ~ carries six bits: which of the column's six pixels
// have that color. The encoder is our own, without a port: it is under two hundred lines, and no
// library would do it better.
//
// Three choices worth knowing:
//
// - Transparency through P2 = 1. A transparent pixel belongs to no color, and the terminal leaves
//   what was under it: the background of the cell that `App` has just written. The edge of a logo
//   on a window's background therefore comes out as it does with characters, with the background
//   underneath.
// - Height rounded down to full bands. A terminal that receives an incomplete band draws it as six
//   rows and may scroll the screen when the image stands at the bottom. So the height is cut to a
//   multiple of six (an image shorter than six stays as it is), losing at most five pixel rows.
// - The palette comes from median cut, weighted by pixel count, down to `colors` colors. An image
//   with fewer colors (a logo, an icon) gets them exactly. A photo goes through 5x5x5-bit buckets:
//   the buckets are cut, not the colors, and the nearest palette color is computed once per
//   bucket. An 800x1200 poster encodes this way in a few tens of milliseconds instead of almost a
//   second.
//
// The raster header "1;1;width;height declares square pixels and the image size, so the terminal
// can reserve the space at once.
namespace {

// The byte `one` as a number.
[[nodiscard]] constexpr std::uint8_t sample(std::byte one) { return std::to_integer<std::uint8_t>(one); }

// The alpha from which a pixel counts as opaque.
constexpr std::uint8_t solid = 128;

struct Tone {
    std::uint8_t red = 0;
    std::uint8_t green = 0;
    std::uint8_t blue = 0;

    friend constexpr auto operator<=>(Tone, Tone) = default;
};

// A color and how many pixels have it.
struct Counted {
    Tone tone;
    std::size_t many = 0;
};

// Median cut: the box with the largest spread on any channel is split into two halves by pixel
// count, until there are as many boxes as colors allowed (`most`). A box's color is its weighted
// mean. With no more colors than allowed, they are returned as they are.
[[nodiscard]] std::vector<Tone> palette_of(std::vector<Counted> all, std::size_t most) {
    std::vector<Tone> made;

    if (all.empty()) return made;

    if (all.size() <= most) {
        for (const Counted& one : all) made.push_back(one.tone);

        return made;
    }

    struct Box {
        std::size_t from = 0;
        std::size_t upto = 0;
        int widest = 0;
        int channel = 0;
    };

    // A box's spread is computed once, when the box is made; with a photo's hundred thousand
    // colors, recomputing it at every step would be quadratic.
    const auto measured = [&all](std::size_t from, std::size_t upto) {
        Box box{from, upto, -1, 0};

        if (upto - from < 2) {
            box.widest = 0;

            return box;
        }

        for (int band = 0; band < 3; ++band) {
            int least = 255;
            int largest = 0;

            for (std::size_t at = from; at < upto; ++at) {
                const Tone& one = all[at].tone;
                const int value = band == 0 ? one.red : band == 1 ? one.green : one.blue;

                least = std::min(least, value);
                largest = std::max(largest, value);
            }

            if (largest - least > box.widest) {
                box.widest = largest - least;
                box.channel = band;
            }
        }

        return box;
    };

    std::vector<Box> boxes{measured(0, all.size())};

    while (boxes.size() < most) {
        std::size_t chosen = boxes.size();
        int widest = 0;

        for (std::size_t at = 0; at < boxes.size(); ++at)
            if (boxes[at].widest > widest) {
                widest = boxes[at].widest;
                chosen = at;
            }

        if (chosen == boxes.size()) break;

        const Box box = boxes[chosen];
        const int channel = box.channel;

        const auto key = [channel](const Counted& one) {
            return channel == 0 ? one.tone.red : channel == 1 ? one.tone.green : one.tone.blue;
        };

        std::sort(all.begin() + static_cast<std::ptrdiff_t>(box.from), all.begin() + static_cast<std::ptrdiff_t>(box.upto),
                  [&key](const Counted& one, const Counted& two) { return key(one) < key(two); });

        std::size_t total = 0;

        for (std::size_t at = box.from; at < box.upto; ++at) total += all[at].many;

        std::size_t half = box.from;
        std::size_t gathered = 0;

        while (half < box.upto - 1 && gathered + all[half].many <= total / 2) gathered += all[half++].many;

        if (half == box.from) ++half;

        boxes[chosen] = measured(box.from, half);
        boxes.push_back(measured(half, box.upto));
    }

    for (const Box& box : boxes) {
        double sums[3] = {};
        std::size_t many = 0;

        for (std::size_t at = box.from; at < box.upto; ++at) {
            sums[0] += static_cast<double>(all[at].tone.red) * static_cast<double>(all[at].many);
            sums[1] += static_cast<double>(all[at].tone.green) * static_cast<double>(all[at].many);
            sums[2] += static_cast<double>(all[at].tone.blue) * static_cast<double>(all[at].many);
            many += all[at].many;
        }

        const auto mean = [many](double sum) {
            return static_cast<std::uint8_t>(std::clamp(sum / static_cast<double>(many) + 0.5, 0.0, 255.0));
        };

        made.push_back(Tone{mean(sums[0]), mean(sums[1]), mean(sums[2])});
    }

    return made;
}

// The index of the palette color closest to `one`, by squared distance weighted 2:4:3 for red,
// green and blue.
[[nodiscard]] std::size_t nearest(Tone one, const std::vector<Tone>& palette) {
    std::size_t made = 0;
    int least = std::numeric_limits<int>::max();

    for (std::size_t at = 0; at < palette.size(); ++at) {
        const int red = one.red - palette[at].red;
        const int green = one.green - palette[at].green;
        const int blue = one.blue - palette[at].blue;
        const int here = 2 * red * red + 4 * green * green + 3 * blue * blue;

        if (here < least) {
            least = here;
            made = at;
        }
    }

    return made;
}

// Appends the number in decimal.
void append_number(std::size_t value, std::string& into) { into += std::to_string(value); }

// Writes one run within a color's pass: the character repeated `run` times; from four repetitions
// on the repeat introducer ! is cheaper.
void flush_run(char sign, std::size_t run, std::string& into) {
    if (run == 0) return;

    if (run >= 4) {
        into += '!';
        append_number(run, into);
        into += sign;

        return;
    }

    into.append(run, sign);
}

// The color index of a transparent pixel, which belongs to no color.
constexpr std::uint16_t transparent = std::numeric_limits<std::uint16_t>::max();

// Whether the pixel `at` of `bytes` (RGBA) is seen: solid enough to be drawn.
[[nodiscard]] bool seen_at(const Bytes& bytes, std::size_t at) { return sample(bytes[at * 4 + 3]) >= solid; }

// The color of the pixel `at` of `bytes` (RGBA).
[[nodiscard]] Tone tone_at(const Bytes& bytes, std::size_t at) {
    return Tone{sample(bytes[at * 4]), sample(bytes[at * 4 + 1]), sample(bytes[at * 4 + 2])};
}

// The bucket of 5x5x5 bits of `tone`.
[[nodiscard]] std::size_t bin_of(Tone tone) {
    return (static_cast<std::size_t>(tone.red >> 3) << 10) | (static_cast<std::size_t>(tone.green >> 3) << 5) |
           static_cast<std::size_t>(tone.blue >> 3);
}

// The palette of an image and the index of every pixel in it (`transparent` for one not seen).
struct Paletted {
    std::vector<std::uint16_t> picked;
    std::vector<Tone> palette;
};

// The first `count` pixels of `bytes` by their own colors, when they have no more than `colors`: a
// logo or an icon ends here, with a palette in color order and the index found by binary search.
// None for more colors.
[[nodiscard]] std::optional<Paletted> exactly_paletted(const Bytes& bytes, std::size_t count, std::size_t colors) {
    std::unordered_map<std::uint32_t, std::size_t> exact;

    exact.reserve(colors * 2);

    for (std::size_t at = 0; at < count; ++at) {
        if (!seen_at(bytes, at)) continue;

        const Tone tone = tone_at(bytes, at);

        ++exact[(static_cast<std::uint32_t>(tone.red) << 16) | (static_cast<std::uint32_t>(tone.green) << 8) | tone.blue];

        if (exact.size() > colors) return std::nullopt;
    }

    Paletted made{std::vector<std::uint16_t>(count, transparent), {}};

    for (const auto& [key, many] : exact)
        made.palette.push_back(Tone{static_cast<std::uint8_t>(key >> 16), static_cast<std::uint8_t>(key >> 8),
                                    static_cast<std::uint8_t>(key)});

    std::sort(made.palette.begin(), made.palette.end());

    for (std::size_t at = 0; at < count; ++at)
        if (seen_at(bytes, at))
            made.picked[at] = static_cast<std::uint16_t>(
                std::lower_bound(made.palette.begin(), made.palette.end(), tone_at(bytes, at)) - made.palette.begin());

    return made;
}

// The first `count` pixels of `bytes` of a photo by a palette of `colors`: colors go into 5x5x5-bit
// buckets with channel sums, so median cut splits at most 32768 buckets rather than hundreds of
// thousands of colors, and a box's mean still comes out exact. A bucket gets its nearest palette
// color once, for its own mean.
[[nodiscard]] Paletted binned_paletted(const Bytes& bytes, std::size_t count, std::size_t colors) {
    struct Bin {
        std::size_t many = 0;
        std::uint64_t sums[3] = {};
    };

    std::vector<Bin> bins(32 * 32 * 32);

    for (std::size_t at = 0; at < count; ++at) {
        if (!seen_at(bytes, at)) continue;

        const Tone tone = tone_at(bytes, at);
        Bin& bin = bins[bin_of(tone)];

        ++bin.many;
        bin.sums[0] += tone.red;
        bin.sums[1] += tone.green;
        bin.sums[2] += tone.blue;
    }

    std::vector<Counted> all;
    std::vector<std::size_t> keys;

    for (std::size_t key = 0; key < bins.size(); ++key) {
        const Bin& bin = bins[key];

        if (bin.many == 0) continue;

        const auto mean = [&bin](std::uint64_t sum) { return static_cast<std::uint8_t>((sum + bin.many / 2) / bin.many); };

        all.push_back(Counted{Tone{mean(bin.sums[0]), mean(bin.sums[1]), mean(bin.sums[2])}, bin.many});
        keys.push_back(key);
    }

    std::vector<Tone> means;

    means.reserve(all.size());

    for (const Counted& counted : all) means.push_back(counted.tone);

    Paletted made{std::vector<std::uint16_t>(count, transparent), palette_of(std::move(all), colors)};
    std::vector<std::uint16_t> chosen(bins.size(), transparent);

    for (std::size_t at = 0; at < keys.size(); ++at) chosen[keys[at]] = static_cast<std::uint16_t>(nearest(means[at], made.palette));

    for (std::size_t at = 0; at < count; ++at)
        if (seen_at(bytes, at)) made.picked[at] = chosen[bin_of(tone_at(bytes, at))];

    return made;
}

// Writes into `made` the bands of six rows of the image `wide` by `high` whose pixels are `picked`
// of a palette of `colors`. Each band is walked once: every pixel adds its bit to the column of its
// color, and each color remembers its first and last occupied column. A color's pass starts with
// the empty columns as one ! repeat and ends at the last occupied column; empty columns at the end
// draw nothing, so they are not written.
void write_bands(std::string& made, const std::vector<std::uint16_t>& picked, std::size_t colors, std::size_t wide, std::size_t high) {
    std::vector<std::uint8_t> bits(colors * wide);
    std::vector<std::size_t> first(colors, wide);
    std::vector<std::size_t> last(colors, 0);
    std::vector<std::uint16_t> used;

    used.reserve(colors);

    for (std::size_t top = 0; top < high; top += 6) {
        const std::size_t rows = std::min<std::size_t>(6, high - top);

        used.clear();

        for (std::size_t row = 0; row < rows; ++row)
            for (std::size_t x = 0; x < wide; ++x) {
                const std::uint16_t which = picked[(top + row) * wide + x];

                if (which == transparent) continue;

                if (first[which] == wide) used.push_back(which);

                bits[which * wide + x] |= static_cast<std::uint8_t>(1u << row);
                first[which] = std::min(first[which], x);
                last[which] = std::max(last[which], x + 1);
            }

        std::sort(used.begin(), used.end());

        bool begun = false;

        for (const std::uint16_t which : used) {
            std::uint8_t* const line = bits.data() + static_cast<std::size_t>(which) * wide;

            if (begun) made += '$';

            begun = true;

            made += '#';
            append_number(which, made);

            flush_run('?', first[which], made);

            char sign = 0;
            std::size_t run = 0;

            for (std::size_t x = first[which]; x < last[which]; ++x) {
                const char here = static_cast<char>(63 + line[x]);

                line[x] = 0;

                if (here == sign) {
                    ++run;

                    continue;
                }

                flush_run(sign, run, made);

                sign = here;
                run = 1;
            }

            flush_run(sign, run, made);

            first[which] = wide;
            last[which] = 0;
        }

        if (top + 6 < high) made += '-';
    }
}

// What every sequence of ours starts with: transparency (P2 = 1) and square pixels, the image's
// width and height to follow.
constexpr std::string_view opening = "\x1bP0;1;0q\"1;1;";

// Appends the sequence's start for an image `wide` by `high` pixels.
void append_opening(std::size_t wide, std::size_t high, std::string& into) {
    into += opening;
    append_number(wide, into);
    into += ';';
    append_number(high, into);
}

// A reader of a sequence, from `at` on.
struct Scanner {
    std::string_view text;
    std::size_t at = 0;

    // The sign under the reader, or a zero past the end.
    [[nodiscard]] char sign() const { return at < text.size() ? text[at] : '\0'; }

    // Reads a number; zero when none stands here.
    int read_number() {
        int made = 0;
        const char* const from = text.data() + at;
        const auto [end, wrong] = std::from_chars(from, text.data() + text.size(), made);

        at += static_cast<std::size_t>(end - from);

        return wrong == std::errc{} ? made : 0;
    }
};

// The size in pixels a sequence of ours declares and where what follows it starts.
struct Raster {
    int wide = 0;
    int high = 0;
    std::size_t end = 0;
};

// The raster of `whole`; none for a sequence that does not start as ours do.
[[nodiscard]] std::optional<Raster> raster_of(std::string_view whole) {
    if (!whole.starts_with(opening)) return std::nullopt;

    Scanner scanner{whole, opening.size()};
    Raster made;

    made.wide = scanner.read_number();

    if (scanner.sign() != ';') return std::nullopt;

    ++scanner.at;
    made.high = scanner.read_number();
    made.end = scanner.at;

    if (made.wide <= 0 || made.high <= 0) return std::nullopt;

    return made;
}

// How many colors a sequence of ours may have.
constexpr std::size_t registers = 256;

// The colors of a sequence as it defines them ("#n;2;r;g;b"), by number.
using Defined = std::array<std::string_view, registers>;

// Reads the colors defined at the start of the data; the reader stops at the first band.
void read_palette(Scanner& scanner, Defined& into) {
    while (scanner.sign() == '#') {
        const std::size_t from = scanner.at;

        ++scanner.at;

        const int which = scanner.read_number();

        if (scanner.sign() != ';') {
            scanner.at = from;

            return;
        }

        while (scanner.sign() == ';' || (scanner.sign() >= '0' && scanner.sign() <= '9')) ++scanner.at;

        if (which >= 0 && static_cast<std::size_t>(which) < registers) into[static_cast<std::size_t>(which)] = scanner.text.substr(from, scanner.at - from);
    }
}

// A rectangle of pixels of an image and the color of each (`transparent` for none).
struct Patch {
    int left = 0;
    int top = 0;
    int wide = 0;
    int high = 0;
    std::vector<std::uint16_t> picked;

    // Gives the color `which` to the pixels of the image whose bits `bits` has set, in the band
    // that starts at row `band` and the columns from `from` up to `upto`; those outside are left.
    void color_run(int band, int from, int upto, unsigned bits, std::uint16_t which) {
        from = std::max(from - left, 0);
        upto = std::min(upto - left, wide);

        if (from >= upto) return;

        for (int bit = 0; bit < 6; ++bit) {
            const int row = band + bit - top;

            if ((bits & (1u << bit)) == 0 || row < 0 || row >= high) continue;

            const auto start = picked.begin() + static_cast<std::ptrdiff_t>(row) * wide;

            std::fill(start + from, start + upto, which);
        }
    }
};

// Reads the band under the reader, which starts at row `band` of the image, into `into`; the
// reader stops at the sign that ends it.
void read_band(Scanner& scanner, int band, Patch& into) {
    std::uint16_t which = transparent;
    int x = 0;

    for (char sign = scanner.sign(); sign != '\0' && sign != '-' && sign != '\x1b'; sign = scanner.sign()) {
        ++scanner.at;

        if (sign == '#') {
            const int given = scanner.read_number();

            which = given >= 0 && static_cast<std::size_t>(given) < registers ? static_cast<std::uint16_t>(given) : transparent;
        } else if (sign == '$') {
            x = 0;
        } else {
            int run = 1;

            if (sign == '!') {
                run = scanner.read_number();
                sign = scanner.sign();
                ++scanner.at;
            }

            // A run past the patch needs no exact end, and a number too long to be one makes none.
            const int upto = std::min(run, std::numeric_limits<int>::max() - x) + x;

            if (sign >= '?' && sign <= '~') into.color_run(band, x, upto, static_cast<unsigned>(sign - '?'), which);

            x = upto;
        }
    }
}

}

// Encodes frame `still` of the image as a complete sixel sequence (DCS to ST) with at most `colors`
// colors (clamped to 1-256): its own colors when they fit (`exactly_paletted`), else a palette cut
// of them (`binned_paletted`), the bands of six rows after the palette (`write_bands`). Returns an
// empty string when the image is empty or has no such frame.
std::string sixel(const media::Pixels& one, std::size_t still, std::size_t colors) {
    if (!one.held() || still >= one.stills().size()) return {};

    const media::Size size = one.size();
    const Bytes& bytes = one.stills()[still].rgba;
    const std::size_t wide = size.width;
    const std::size_t full = size.height;
    const std::size_t high = full >= 6 ? full - full % 6 : full;
    const std::size_t count = wide * high;

    colors = std::clamp<std::size_t>(colors, 1, 256);

    std::optional<Paletted> exact = exactly_paletted(bytes, count, colors);
    const Paletted paletted = exact ? std::move(*exact) : binned_paletted(bytes, count, colors);
    const std::vector<Tone>& palette = paletted.palette;
    std::string made;

    append_opening(wide, high, made);

    for (std::size_t at = 0; at < palette.size(); ++at) {
        const auto percent = [](std::uint8_t value) { return static_cast<std::size_t>((value * 100 + 127) / 255); };

        made += '#';
        append_number(at, made);
        made += ";2;";
        append_number(percent(palette[at].red), made);
        made += ';';
        append_number(percent(palette[at].green), made);
        made += ';';
        append_number(percent(palette[at].blue), made);
    }

    write_bands(made, paletted.picked, palette.size(), wide, high);
    made += "\x1b\\";

    return made;
}

// Whether parts of `whole` can be cut out by cells (`cut_out`): it is a sequence as `sixel` writes
// them, whose pixels fill the `room` cells of `cell` pixels it stands in, the last band short of
// them or past them by less than its six rows.
bool divisible(std::string_view whole, Size room, Size cell) {
    const std::optional<Raster> raster = raster_of(whole);

    if (!raster || cell.wide <= 0 || cell.high <= 0) return false;

    const int wide = room.wide * cell.wide;
    const int high = room.high * cell.high;

    return raster->wide <= wide && raster->wide > wide - cell.wide && raster->high > high - 6 && raster->high < high + 6;
}

// The sequence that draws the cells `part` of the image `whole`, which stands in `room` cells of
// `cell` pixels (`divisible`), and the row of the image's cells it is to be drawn from. Only what
// is `seen`, a sign for each cell of the image by rows, is drawn, the rest left clear. The pixels
// and their colors are read back from `whole`, so nothing else of the image has to be kept, and
// only the colors used go along.
//
// A cell is rarely a number of bands high, so the last band reaches below the part: it draws there
// what the image has, the same pixels again. Where that would reach out of the rows of `screen`
// (the cells the terminal may draw on, counted from the image's first), which could scroll it, the
// part starts higher instead, so that its end is the end of a band. Nothing to draw gives an empty
// sequence.
Cutting cut_out(std::string_view whole, Size room, Size cell, Area part, std::span<const char> seen, Area screen) {
    const std::optional<Raster> raster = raster_of(whole);

    if (!raster) return {};

    const int least = std::max(screen.at.y, 0);
    const int most = (screen.at.y + screen.size.high) * cell.high;
    const int end = (part.at.y + part.size.high) * cell.high;
    int row = part.at.y;

    while (row > least && row * cell.high + (end - row * cell.high + 5) / 6 * 6 > most) --row;

    Patch patch;

    patch.left = part.at.x * cell.wide;
    patch.top = row * cell.high;
    patch.wide = std::min(part.size.wide * cell.wide, raster->wide - patch.left);
    patch.high = (end - patch.top + 5) / 6 * 6;

    if (patch.top + patch.high > most) patch.high = (end - patch.top) / 6 * 6;

    patch.high = std::min(patch.high, raster->high - patch.top);

    if (patch.wide <= 0 || patch.high <= 0) return {};

    patch.picked.assign(static_cast<std::size_t>(patch.wide) * static_cast<std::size_t>(patch.high), transparent);

    Scanner scanner{whole, raster->end};
    Defined defined;

    read_palette(scanner, defined);

    // A dash ends a band and stands nowhere else, so the bands above are passed over by it.
    for (int band = 0; band < patch.top + patch.high; band += 6) {
        if (band + 6 > patch.top) read_band(scanner, band, patch);

        const std::size_t dash = whole.find('-', scanner.at);

        if (dash == std::string_view::npos) break;

        scanner.at = dash + 1;
    }

    std::array<bool, registers> used{};
    std::size_t colors = 0;

    for (int y = 0; y < patch.high; ++y) {
        const int down = (patch.top + y) / cell.high;
        const auto line = patch.picked.begin() + static_cast<std::ptrdiff_t>(y) * patch.wide;

        for (int x = 0; x < patch.wide; x += cell.wide) {
            const int across = part.at.x + x / cell.wide;
            const auto from = line + x;
            const auto upto = line + std::min(x + cell.wide, patch.wide);

            if (down >= room.high || seen[static_cast<std::size_t>(down) * static_cast<std::size_t>(room.wide) + static_cast<std::size_t>(across)] == 0) {
                std::fill(from, upto, transparent);

                continue;
            }

            for (auto one = from; one != upto; ++one) {
                if (*one == transparent) continue;

                used[*one] = true;
                colors = std::max<std::size_t>(colors, *one + 1u);
            }
        }
    }

    if (colors == 0) return {};

    Cutting made{{}, row};

    append_opening(static_cast<std::size_t>(patch.wide), static_cast<std::size_t>(patch.high), made.said);

    for (std::size_t which = 0; which < colors; ++which)
        if (used[which]) made.said += defined[which];

    write_bands(made.said, patch.picked, colors, static_cast<std::size_t>(patch.wide), static_cast<std::size_t>(patch.high));
    made.said += "\x1b\\";

    return made;
}

}
