#include "rendering.hpp"

#include <cmath>
#include <utility>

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

// The frame `frame` in bytes, ready to be written.
Bytes framed(const Frame& frame) { return framing::framed(static_cast<std::uint8_t>(frame.sort), frame.id, frame.payload); }

// The next whole frame, when it has come (`framing::Unframing::next`).
std::optional<Frame> Unframing::next() {
    std::optional<framing::Frame> found = inner_.next();

    if (!found) return std::nullopt;

    return Frame{static_cast<Sort>(found->sort), found->id, std::move(found->payload)};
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
