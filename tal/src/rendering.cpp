#include "rendering.hpp"

#include <bit>
#include <cmath>
#include <cstring>
#include <utility>

#include "tal/text.hpp"
#include "tal/trouble.hpp"

// The protocol between a program and a process that renders documents or pages for it (version 2),
// described for the makers of engines in RENDERING.md at the root of tal: frames over the process's
// standard streams, each its length, sort, number and payload, little-endian.
//
// Everything a frame says is checked as the words of a stranger: a frame is at most `widest` long
// (a picture at the ceiling of pixels and some), a text at most a frame, and a frame read to its
// end leaves nothing behind. What a process tells of its views unasked (changed, refused, lost)
// is held to the same: a title or an address at most `widest_said` bytes, a reason of refusal
// that the protocol names.
namespace tal::rendering {

namespace {

// The number of `much` bytes at `at` of `from`, little-endian.
[[nodiscard]] std::uint64_t little(std::span<const std::byte> from, std::size_t at, std::size_t much) {
    std::uint64_t made = 0;

    for (std::size_t one = much; one > 0; --one) made = (made << 8) | std::to_integer<std::uint64_t>(from[at + one - 1]);

    return made;
}

// `value` in `much` bytes, little-endian, after the bytes of `into`.
void put(Bytes& into, std::uint64_t value, std::size_t much) {
    for (std::size_t one = 0; one < much; ++one) into.push_back(static_cast<std::byte>((value >> (8 * one)) & 0xFF));
}

}

// The frame `frame` in bytes, ready to be written.
Bytes framed(const Frame& frame) {
    Bytes made;

    made.reserve(head + frame.payload.size());
    put(made, 5 + frame.payload.size(), 4);
    made.push_back(static_cast<std::byte>(frame.sort));
    put(made, frame.id, 4);
    made.insert(made.end(), frame.payload.begin(), frame.payload.end());

    return made;
}

// Keeps `more` after what came before it and is not taken yet.
void Unframing::add(std::span<const std::byte> more) {
    if (at_ > 0) {
        held_.erase(held_.begin(), held_.begin() + static_cast<std::ptrdiff_t>(at_));
        at_ = 0;
    }

    held_.insert(held_.end(), more.begin(), more.end());
}

// The next whole frame, when it has come. Throws `Trouble` malformed for a length shorter than the
// sort and the number or longer than the most allowed.
std::optional<Frame> Unframing::next() {
    const std::span<const std::byte> left{held_.data() + at_, held_.size() - at_};

    if (left.size() < 4) return std::nullopt;

    const std::uint64_t length = little(left, 0, 4);

    if (length < 5 || length > most_ - 4) throw Trouble{Kind::malformed, "The renderer broke the protocol: a frame of " + std::to_string(length) + " bytes."};

    if (left.size() < 4 + length) return std::nullopt;

    Frame made;

    made.sort = static_cast<Sort>(std::to_integer<std::uint8_t>(left[4]));
    made.id = static_cast<std::uint32_t>(little(left, 5, 4));
    made.payload.assign(left.begin() + head, left.begin() + static_cast<std::ptrdiff_t>(4 + length));
    at_ += 4 + static_cast<std::size_t>(length);

    if (at_ == held_.size()) {
        held_.clear();
        at_ = 0;
    }

    return made;
}

// Writes `value` in one byte.
Writing& Writing::u8(std::uint8_t value) {
    put(made_, value, 1);

    return *this;
}

// Writes `value` in four bytes.
Writing& Writing::u32(std::uint32_t value) {
    put(made_, value, 4);

    return *this;
}

// Writes `value` in eight bytes.
Writing& Writing::u64(std::uint64_t value) {
    put(made_, value, 8);

    return *this;
}

// Writes `value` as IEEE 754 in eight bytes.
Writing& Writing::f64(double value) {
    put(made_, std::bit_cast<std::uint64_t>(value), 8);

    return *this;
}

// Writes `value` as its length and its bytes.
Writing& Writing::text(std::string_view value) {
    put(made_, value.size(), 4);

    for (const char one : value) made_.push_back(static_cast<std::byte>(one));

    return *this;
}

// Writes the bytes `value` as they are, with no length.
Writing& Writing::bytes(std::span<const std::byte> value) {
    made_.insert(made_.end(), value.begin(), value.end());

    return *this;
}

// The next `much` bytes. Throws `Trouble` malformed when fewer are left.
std::span<const std::byte> Reading::taken(std::size_t much) {
    if (much > from_.size() - at_) throw Trouble{Kind::malformed, "The renderer broke the protocol: a frame shorter than what it says."};

    const std::span<const std::byte> made = from_.subspan(at_, much);

    at_ += much;

    return made;
}

// The next byte.
std::uint8_t Reading::u8() { return static_cast<std::uint8_t>(little(taken(1), 0, 1)); }

// The next four bytes as a number.
std::uint32_t Reading::u32() { return static_cast<std::uint32_t>(little(taken(4), 0, 4)); }

// The next eight bytes as a number.
std::uint64_t Reading::u64() { return little(taken(8), 0, 8); }

// The next eight bytes as a fraction. Throws `Trouble` malformed for one that is not finite.
double Reading::f64() {
    const double made = std::bit_cast<double>(little(taken(8), 0, 8));

    if (!std::isfinite(made)) throw Trouble{Kind::malformed, "The renderer broke the protocol: a number that is not finite."};

    return made;
}

// The next text, its broken UTF-8 repaired (U+FFFD for what is not well-formed).
std::string Reading::text() {
    const std::uint32_t much = u32();
    const std::span<const std::byte> bytes = taken(much);

    return text::repaired(std::string_view{reinterpret_cast<const char*>(bytes.data()), bytes.size()});
}

// The next `much` bytes as they are.
std::span<const std::byte> Reading::bytes(std::size_t much) { return taken(much); }

// Everything left.
std::span<const std::byte> Reading::rest() { return taken(from_.size() - at_); }

// Throws `Trouble` malformed when anything is left.
void Reading::check_ended() const {
    if (at_ != from_.size()) throw Trouble{Kind::malformed, "The renderer broke the protocol: a frame longer than what it says."};
}

// The hello in `payload`. Throws `Trouble` malformed for one of another shape.
Hello greeting(std::span<const std::byte> payload) {
    Reading from{payload};
    Hello made;

    made.version = from.u32();
    made.engine = from.text();
    made.abilities = from.u8();
    from.check_ended();

    return made;
}

// The payload of the hello `hello`.
Bytes greeted(const Hello& hello) { return Writing{}.u32(hello.version).text(hello.engine).u8(hello.abilities).done(); }

// The trouble a process answered with, out of the payload of a failed frame: the kind and the
// sentence. Throws `Trouble` malformed for one of another shape or of a kind tal does not know.
Trouble failure(std::span<const std::byte> payload) {
    Reading from{payload};
    const std::uint8_t kind = from.u8();
    std::string said = from.text();

    from.check_ended();

    if (kind > static_cast<std::uint8_t>(Kind::other)) throw Trouble{Kind::malformed, "The renderer broke the protocol: a trouble of no kind."};

    return Trouble{static_cast<Kind>(kind), std::move(said)};
}

// The payload of a failed frame for `trouble`.
Bytes failed_with(const Trouble& trouble) { return Writing().u8(static_cast<std::uint8_t>(trouble.kind())).text(trouble.what()).done(); }

// What a document that needs a password says when `none` was given, or another one; the words of
// every engine of tal and of the scripted renderer.
std::string locked_said(bool none) { return none ? "The document needs a password." : "The password does not open the document."; }

// The picture of `size` in `from`, as the process sent it: the width, the height, RGBA, straight
// alpha. Throws `Trouble` malformed for another size than asked or a length that is not the
// size's.
media::Pixels pictured(Reading& from, media::Size size) {
    const std::uint32_t wide = from.u32();
    const std::uint32_t high = from.u32();

    if (wide != size.width || high != size.height) throw Trouble{Kind::malformed, "The renderer broke the protocol: a picture of another size than asked."};

    const std::span<const std::byte> rgba = from.rest();

    if (rgba.size() != std::size_t{wide} * high * 4) throw Trouble{Kind::malformed, "The renderer broke the protocol: a picture of a wrong length."};

    std::vector<media::Still> stills(1);

    stills.front().rgba.assign(rgba.begin(), rgba.end());

    return media::Pixels{size, std::move(stills)};
}

// The pages of a document as its process told them: their number, then the width and height of
// each. Throws `Trouble` malformed for more pages than the frame holds or a page of no area.
std::vector<docs::Page> paged(std::span<const std::byte> payload) {
    Reading from{payload};
    const std::uint32_t count = from.u32();

    if (std::uint64_t{count} * 16 > payload.size()) throw Trouble{Kind::malformed, "The renderer broke the protocol: more pages than it sent."};

    std::vector<docs::Page> made(count);

    for (docs::Page& one : made) {
        one.width = from.f64();
        one.height = from.f64();

        if (one.width <= 0 || one.height <= 0) throw Trouble{Kind::malformed, "The renderer broke the protocol: a page of no area."};
    }

    from.check_ended();

    return made;
}

// The letters of a page as its process told them: their number, then of each its code and its box
// (left, top, width, height in fractions of the page as it is shown). Throws `Trouble` malformed
// for more letters than the frame holds, a code that is no character, or a box that is no number,
// of a negative size or not within the page.
std::vector<docs::Letter> lettered(std::span<const std::byte> payload) {
    Reading from{payload};
    const std::uint32_t count = from.u32();

    if (std::uint64_t{count} * 36 > payload.size()) throw Trouble{Kind::malformed, "The renderer broke the protocol: more letters than it sent."};

    std::vector<docs::Letter> made(count);

    for (docs::Letter& one : made) {
        const std::uint32_t code = from.u32();

        if (code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF)) throw Trouble{Kind::malformed, "The renderer broke the protocol: a letter that is no character."};

        one.code = static_cast<char32_t>(code);
        one.box.left = from.f64();
        one.box.top = from.f64();
        one.box.width = from.f64();
        one.box.height = from.f64();

        const docs::Region& box = one.box;
        const bool numbers = std::isfinite(box.left) && std::isfinite(box.top) && std::isfinite(box.width) && std::isfinite(box.height);

        if (!numbers || box.width < 0 || box.height < 0 || box.left < 0 || box.top < 0 || box.left + box.width > 1 || box.top + box.height > 1)
            throw Trouble{Kind::malformed, "The renderer broke the protocol: a letter not within its page."};
    }

    from.check_ended();

    return made;
}

// The payload that tells `letters`, as `lettered` reads it.
Bytes letters_with(const std::vector<docs::Letter>& letters) {
    Writing made;

    made.u32(static_cast<std::uint32_t>(letters.size()));

    for (const docs::Letter& one : letters) made.u32(static_cast<std::uint32_t>(one.code)).f64(one.box.left).f64(one.box.top).f64(one.box.width).f64(one.box.height);

    return made.done();
}

namespace {

// A text of what a process said of a view, at most `widest_said` bytes. Throws `Trouble`
// malformed for a longer one.
[[nodiscard]] std::string said(Reading& from) {
    std::string made = from.text();

    if (made.size() > widest_said) throw Trouble{Kind::malformed, "The renderer broke the protocol: a title or an address longer than 64 KiB."};

    return made;
}

}

// The change of a view a process told: the view, its title and address, whether it is loading and
// whether it can go back and forward. Throws `Trouble` malformed for one of another shape, a text
// over `widest_said` bytes or a flag other than 0 and 1.
Changed changing(std::span<const std::byte> payload) {
    Reading from{payload};
    Changed made;

    const auto flag = [&from] {
        const std::uint8_t one = from.u8();

        if (one > 1) throw Trouble{Kind::malformed, "The renderer broke the protocol: a flag other than 0 and 1."};

        return one == 1;
    };

    made.view = from.u32();
    made.title = said(from);
    made.address = said(from);
    made.loading = flag();
    made.back = flag();
    made.forward = flag();
    from.check_ended();

    return made;
}

// The payload of a changed frame for `changed`.
Bytes changed_with(const Changed& changed) {
    return Writing{}
        .u32(changed.view)
        .text(changed.title)
        .text(changed.address)
        .u8(changed.loading ? 1 : 0)
        .u8(changed.back ? 1 : 0)
        .u8(changed.forward ? 1 : 0)
        .done();
}

// What a view refused, as a process told it: the view, the reason and the address. Throws
// `Trouble` malformed for one of another shape, a reason the protocol does not name or an address
// over `widest_said` bytes.
Refused refusing(std::span<const std::byte> payload) {
    Reading from{payload};
    Refused made;

    made.view = from.u32();
    made.reason = from.u8();
    made.address = said(from);
    from.check_ended();

    if (made.reason > last_refusal) throw Trouble{Kind::malformed, "The renderer broke the protocol: a refusal of no reason."};

    return made;
}

// The payload of a refused frame for `refused`.
Bytes refused_with(const Refused& refused) { return Writing{}.u32(refused.view).u8(refused.reason).text(refused.address).done(); }

// The view a process lost, out of the payload of a lost frame. Throws `Trouble` malformed for one
// of another shape.
std::uint32_t losing(std::span<const std::byte> payload) {
    Reading from{payload};
    const std::uint32_t made = from.u32();

    from.check_ended();

    return made;
}

// The name of `sort` as RENDERING.md writes it, for messages; "unknown" for a number it does not
// name.
std::string_view named(Sort sort) {
    switch (sort) {
        case Sort::hello: return "hello";
        case Sort::done: return "done";
        case Sort::failed: return "failed";
        case Sort::read: return "read";
        case Sort::changed: return "changed";
        case Sort::refused: return "refused";
        case Sort::lost: return "lost";
        case Sort::open: return "open";
        case Sort::render: return "render";
        case Sort::close: return "close";
        case Sort::navigate: return "navigate";
        case Sort::shot: return "shot";
        case Sort::resize: return "resize";
        case Sort::dismiss: return "dismiss";
        case Sort::letters: return "letters";
        case Sort::block: return "block";
        case Sort::unread: return "unread";
        case Sort::go: return "go";
        case Sort::click: return "click";
        case Sort::wheel: return "wheel";
        case Sort::key: return "key";
        case Sort::type: return "type";
        case Sort::zoom: return "zoom";
    }

    return "unknown";
}

}
