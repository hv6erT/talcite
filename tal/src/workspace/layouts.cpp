#include "tal/layouts.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <stdexcept>
#include <utility>

#include "tal/layout.hpp"

#include "shapes.hpp"

namespace tal::workspace {

namespace {

// A pane.
Shape pane() { return Shape{}; }

// The shapes `kids` along `axis` in the parts `parts`.
Shape along(Axis axis, std::vector<double> parts, std::vector<Shape> kids) { return Shape{axis, std::move(parts), std::move(kids)}; }

// Whether `one` and `two` divide the room alike, whatever the parts.
bool alike(const Shape& one, const Shape& two) {
    return one.axis == two.axis && std::equal(one.kids.begin(), one.kids.end(), two.kids.begin(), two.kids.end(), alike);
}

// Builds the tree of `shape` out of `panes` from `next` on, moving `next` past those used. A split
// gives each of its children `least_wide` columns or `least_high` rows at least; where it has less
// room than that for each, the panes not active give up their place.
std::shared_ptr<Node> grown(const Shape& shape, const std::vector<std::shared_ptr<Node>>& panes, std::size_t& next) {
    if (!shape.axis) return panes[next++];

    auto made = std::make_shared<Split>(*shape.axis);

    made->set_share(Share{1, 0});
    made->least = *shape.axis == Axis::horizontal ? least_wide : least_high;

    for (std::size_t at = 0; at < shape.kids.size(); ++at) {
        Node& child = made->children().add(grown(shape.kids[at], panes, next));

        child.set_share(Share{1, 0});
        made->set_part(child, shape.parts[at]);
    }

    return made;
}

// Lays the cells of `shape` over `room` into `into`, its parts by their weights: a split's cells
// one after another along its axis, each ending where its share of the length, rounded, ends.
void lay_cells(const Shape& shape, Area room, std::vector<Area>& into) {
    if (!shape.axis) {
        into.push_back(room);

        return;
    }

    const bool across = *shape.axis == Axis::horizontal;
    const int length = across ? room.size.wide : room.size.high;
    const double whole = std::accumulate(shape.parts.begin(), shape.parts.end(), 0.0);
    int at = 0;
    double sum = 0;

    for (std::size_t one = 0; one < shape.kids.size(); ++one) {
        sum += shape.parts[one];

        const int end = static_cast<int>(std::lround(length * sum / whole));
        const Area part = across ? Area{{room.at.x + at, room.at.y}, {end - at, room.size.high}} : Area{{room.at.x, room.at.y + at}, {room.size.wide, end - at}};

        lay_cells(shape.kids[one], part, into);
        at = end;
    }
}

}

// The eight layouts in the order of the gallery: one pane; two side by side; two one over the
// other; a large one on the left with two over each other beside it; a large one at the top with
// two side by side under it; three columns; four in a grid; a large one on the left with three
// beside it.
const std::vector<Layout>& layouts() {
    static const std::vector<Layout> made{
        {"one", pane()},
        {"cols2", along(Axis::horizontal, {1, 1}, {pane(), pane()})},
        {"rows2", along(Axis::vertical, {1, 1}, {pane(), pane()})},
        {"left1", along(Axis::horizontal, {1, 1}, {pane(), along(Axis::vertical, {1, 1}, {pane(), pane()})})},
        {"top1", along(Axis::vertical, {3, 2}, {pane(), along(Axis::horizontal, {1, 1}, {pane(), pane()})})},
        {"cols3", along(Axis::horizontal, {1, 1, 1}, {pane(), pane(), pane()})},
        {"grid4", along(Axis::vertical, {1, 1}, {along(Axis::horizontal, {1, 1}, {pane(), pane()}), along(Axis::horizontal, {1, 1}, {pane(), pane()})})},
        {"left3", along(Axis::horizontal, {3, 2}, {pane(), along(Axis::vertical, {1, 1, 1}, {pane(), pane(), pane()})})},
    };

    return made;
}

// The layout called `id`, or none.
const Layout* layout_of(std::string_view id) {
    for (const Layout& one : layouts())
        if (one.id == id) return &one;

    return nullptr;
}

// The layout that divides the room as `shape` does, whatever the parts and however splits along the
// same axis are nested, or none.
const Layout* layout_of(const Shape& shape) {
    const Shape flat = flattened(shape);

    for (const Layout& one : layouts())
        if (alike(one.shape, flat)) return &one;

    return nullptr;
}

// `shape` with no split right inside one along the same axis: the children of such a split stand
// among those of the one that held it, sharing its part.
Shape flattened(const Shape& shape) {
    if (!shape.axis) return shape;

    Shape made{shape.axis, {}, {}};

    for (std::size_t at = 0; at < shape.kids.size(); ++at) {
        Shape kid = flattened(shape.kids[at]);

        if (kid.axis != shape.axis) {
            made.parts.push_back(shape.parts[at]);
            made.kids.push_back(std::move(kid));

            continue;
        }

        const double whole = std::accumulate(kid.parts.begin(), kid.parts.end(), 0.0);

        for (std::size_t one = 0; one < kid.kids.size(); ++one) {
            const double part = shape.parts[at] * (kid.parts[one] / whole);

            made.parts.push_back(std::isfinite(part) && part > 0 ? part : 1);
            made.kids.push_back(std::move(kid.kids[one]));
        }
    }

    return made;
}

// How many panes `shape` holds.
std::size_t panes_of(const Shape& shape) {
    if (!shape.axis) return 1;

    std::size_t made = 0;

    for (const Shape& one : shape.kids) made += panes_of(one);

    return made;
}

// The tree of splits of `shape` holding `panes` in order, one for each of its panes; another count
// throws std::invalid_argument.
std::shared_ptr<Node> built(const Shape& shape, const std::vector<std::shared_ptr<Node>>& panes) {
    if (panes.size() != panes_of(shape)) throw std::invalid_argument{"workspace::built: the panes do not fit the shape"};

    std::size_t next = 0;
    std::shared_ptr<Node> made = grown(shape, panes, next);

    made->set_share(Share{1, 0});

    return made;
}

// The areas of the panes of `shape` laid over `room`, in the order of its panes.
std::vector<Area> cells(const Shape& shape, Area room) {
    std::vector<Area> made;

    lay_cells(shape, room, made);

    return made;
}

// Where the `had` panes of a workspace sit in a layout of `many` cells, cell after cell, the cell
// `chosen` (the last, when none is or it lies past them) picked by the person. With more cells, the
// chosen one and as many of the last ones as are needed besides stay empty for new panes, and the
// panes fill the rest in order. With as many or fewer, cell k keeps pane k, and the chosen cell
// takes in the cards of the panes past the layout's (`joined`).
std::vector<Seat> seated(std::size_t had, std::size_t many, std::optional<std::size_t> chosen) {
    std::vector<Seat> made(many);

    if (many == 0) return made;

    const std::size_t picked = chosen && *chosen < many ? *chosen : many - 1;

    if (many <= had) {
        for (std::size_t at = 0; at < many; ++at) made[at].pane = at;

        for (std::size_t at = many; at < had; ++at) made[picked].joined.push_back(at);

        return made;
    }

    std::vector<bool> fresh(many, false);
    std::size_t empty = 1;

    fresh[picked] = true;

    for (std::size_t at = many; at-- > 0 && empty < many - had;)
        if (!fresh[at]) {
            fresh[at] = true;
            ++empty;
        }

    std::size_t next = 0;

    for (std::size_t at = 0; at < many; ++at)
        if (!fresh[at]) made[at].pane = next++;

    return made;
}

}
