#pragma once

// Fragmentation into columns (css-multicol-1, css-break-3), over laid-out
// fragments. A multi-column container lays its content out once, as one
// column of the column width (the "flow"); this file finds where that flow
// may be cut, chooses the cuts for a column height — balancing the columns
// when asked — and moves each slice of the flow into its column, splitting
// the boxes a cut passes through into pieces that paint as slices of the
// whole (css-break-3 §5.4, box-decoration-break: slice).
//
// The flow is never laid out again: a line or an unbreakable box a cut
// would pass through goes whole to the next column because the cut is put
// at its top, which is where the layout-time strut of other engines would
// have pushed it. What that costs is what follows such a push: content
// after it is not re-flowed, so it keeps the place it had in the flow.

#include "layout/Box.h"

#include <cstdint>
#include <utility>
#include <vector>

namespace sashfold::layout::columns {

// A place the flow may be cut: everything at or below `y` goes to the
// next column.
struct BreakPoint {
    enum class Kind : std::uint8_t {
        Allowed,
        Avoid, // a break the content asks not to have (break-*: avoid, orphans, widows)
        Forced, // break-before/after: column (or always)
    };
    float y = 0;
    Kind kind = Kind::Allowed;
    // Where the content before the break ends: a break with nothing
    // between a column's top and it would leave that column empty, and is
    // not taken there.
    float after = 0;
};

// Where the flow held by `flow` (its runs, lines and in-flow children, in
// page coordinates) may be cut. Besides the points between lines and
// boxes, a cut may fall anywhere a box is only space — an empty block, its
// padding, the gap a height leaves — so long as it passes through no
// line and no box that does not break (`solid`), and, when it can, through
// no box that asks not to be broken (`avoided`).
struct Breaks {
    std::vector<BreakPoint> points; // in order of y
    std::vector<std::pair<float, float>> solid;
    std::vector<std::pair<float, float>> avoided;
    std::vector<std::pair<float, float>> boxes; // the boxes that may be cut through: never the space between them
    std::vector<std::pair<float, float>> lines; // every line and every box that does not break, one by one
};
Breaks break_points(Box const& flow);

// The breaks of `breaks` between `top` and `end`, for a stretch of the flow.
Breaks within(Breaks const& breaks, float top, float end);

// The tops of the columns the flow [top, end) fills at `height` per
// column: the first is `top`. As many as the content needs, forced breaks
// included; content that cannot be cut short enough runs past a column's
// bottom.
std::vector<float> cut(Breaks const& breaks, float top, float end, float height);

// The least column height at which the flow [top, end) fills no more than
// `count` columns — or, when its forced breaks alone make more than that,
// no more than those make at `ceiling` — never above `ceiling`.
float balanced_height(Breaks const& breaks, float top, float end, int count, float ceiling);

// Where one stretch of the flow goes: everything from `start` (up to the
// next placement's start) moves by `dx` across and `dy` down. A spanner's
// stretch is `spanner`: the boxes around the spanner that reach into it
// leave pieces there that paint nothing of their own.
struct Placement {
    float start = 0;
    float dx = 0;
    float dy = 0;
    bool spanner = false;
    // The column's bottom in the flow (start plus the column height): a box
    // that goes on in the next column fills this one down to it.
    float bottom = 0;
};

// Moves the content of `flow` (its runs, lines and children) to the
// placements, which are in order of `start`. A box a cut passes through
// is split into one piece per placement it reaches.
void distribute(Box& flow, std::vector<Placement> const& placements);

// How far down the content of `box` reaches: its own bottom, or what
// overflows it — a child taller than it, a positioned box inside — unless
// nothing breaks in it.
float reach(Box const& box);

} // namespace sashfold::layout::columns
