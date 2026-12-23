#include "layout/Columns.h"

#include "css/ComputedStyle.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_map>
#include <utility>

namespace sashfold::layout::columns {

namespace {

using css::ComputedStyle;
using Between = ComputedStyle::BreakBetween;
using Inside = ComputedStyle::BreakInside;

// Positions closer than this are one position.
constexpr float slack = 0.01f;

// A box nothing breaks inside (css-break-3 §4.4): a replaced element or a
// control, a scroll container, a box with size containment, an atomic
// inline, and for now a nested multi-column container.
bool monolithic(Box const& box)
{
    if (box.image || box.control)
        return true;
    if (!box.style)
        return false;
    ComputedStyle const& style = *box.style;
    if ((style.multicol() && !box.column_rows) || (style.used_contain() & ComputedStyle::contain_size) != 0)
        return true;
    auto const scrolls = [](css::Overflow overflow) {
        return overflow != css::Overflow::Visible && overflow != css::Overflow::Clip;
    };
    if (style.overflow_applies && (scrolls(style.overflow_x) || scrolls(style.overflow_y)))
        return true;
    switch (style.display) {
    case css::Display::InlineFlex:
    case css::Display::InlineGrid:
    case css::Display::InlineBlock:
    case css::Display::InlineTable:
        return true;
    default:
        break;
    }
    return false;
}

// A box in the block flow of its parent: not a float, not out of the
// flow, not a box standing on one of the parent's lines.
bool in_block_flow(Box const& box)
{
    return !box.floating && !box.out_of_flow && box.line == 0;
}

bool forces_column(Between value) { return value == Between::Column || value == Between::Always; }

bool avoids_column(Between value) { return value == Between::Avoid || value == Between::AvoidColumn; }

bool avoids_inside(Box const& box)
{
    return box.style && (box.style->break_inside == Inside::Avoid || box.style->break_inside == Inside::AvoidColumn);
}

std::vector<Box const*> block_children(Box const& box)
{
    std::vector<Box const*> out;
    for (Box const& child : box.children) {
        if (in_block_flow(child))
            out.push_back(&child);
    }
    return out;
}

// The break values at a box's edges (css-break-3 §3.1): its own, joined
// with those of the first (last) in-flow child, whose break propagates to
// the parent's edge. A forced break wins over avoid, avoid over auto.
int strength(Between value)
{
    if (forces_column(value))
        return 2;
    if (avoids_column(value))
        return 1;
    return 0;
}

Between edge_break(Box const& box, bool before)
{
    Between own = box.style ? (before ? box.style->break_before : box.style->break_after) : Between::Auto;
    if (monolithic(box))
        return own;
    std::vector<Box const*> const blocks = block_children(box);
    if (blocks.empty())
        return own;
    Between const inner = edge_break(before ? *blocks.front() : *blocks.back(), before);
    return strength(inner) > strength(own) ? inner : own;
}

// The space in a box below everything in it, down to its padding: where
// a box taller than its content — an empty one, one with a height — may
// be cut anywhere. Its padding and border are not cut (nor are they in
// the engines that ship).
std::optional<std::pair<float, float>> empty_room(Box const& box, float containing_width)
{
    float top = box.y;
    float bottom = box.y + box.height;
    if (box.style) {
        auto const px = [&](css::LengthPercent const& length) {
            return length.kind == css::LengthPercent::Kind::Percent ? length.value / 100 * containing_width
                                                                     : length.value;
        };
        top += box.style->border_top.width + std::max(0.0f, px(box.style->padding_top));
        bottom -= box.style->border_bottom.width + std::max(0.0f, px(box.style->padding_bottom));
    }
    for (Fragment::LineBox const& line : box.lines)
        top = std::max(top, line.bottom);
    for (Box const& child : box.children) {
        if (!child.out_of_flow)
            top = std::max(top, child.y + child.height);
    }
    if (bottom - top <= slack)
        return std::nullopt;
    return std::pair { top, bottom };
}

ComputedStyle const* own_style_of(Box const& box, ComputedStyle const* paragraph)
{
    return box.style ? box.style : paragraph;
}

void collect(Box const& box, ComputedStyle const* paragraph, bool avoid, Breaks& breaks)
{
    std::vector<BreakPoint>& out = breaks.points;
    // A box's lines stand together: between two of them is no space, so
    // a cut there is one of the points between lines below.
    for (Fragment::LineBox const& line : box.lines)
        breaks.lines.emplace_back(line.top, line.bottom);
    if (!box.lines.empty()) {
        float first = box.lines.front().top;
        float last = box.lines.front().bottom;
        for (Fragment::LineBox const& line : box.lines) {
            first = std::min(first, line.top);
            last = std::max(last, line.bottom);
        }
        breaks.solid.emplace_back(first, last);
    }
    // A float breaks as a block does, its content cut where it may be;
    // it offers no break between boxes of the flow around it.
    for (Box const& child : box.children) {
        if (!child.floating)
            continue;
        if (monolithic(child)) {
            breaks.solid.emplace_back(child.y, child.y + child.height);
        } else {
            if (std::optional<std::pair<float, float>> const room = empty_room(child, box.width))
                breaks.boxes.push_back(*room);
            if (avoids_inside(child))
                breaks.avoided.emplace_back(child.y, child.y + child.height);
            Breaks inner;
            collect(child, own_style_of(child, paragraph), avoid || avoids_inside(child), inner);
            // Its own points between lines and boxes are left out: a cut
            // there would pass through the flow beside it unguarded. A cut
            // through its space is guarded by the solid spans of both.
            breaks.solid.insert(breaks.solid.end(), inner.solid.begin(), inner.solid.end());
            breaks.avoided.insert(breaks.avoided.end(), inner.avoided.begin(), inner.avoided.end());
            breaks.boxes.insert(breaks.boxes.end(), inner.boxes.begin(), inner.boxes.end());
        }
    }
    ComputedStyle const* const own = box.style ? box.style : paragraph;
    // Between lines (§4.4 class B), where orphans and widows allow.
    if (box.lines.size() > 1) {
        std::vector<Fragment::LineBox const*> lines;
        lines.reserve(box.lines.size());
        for (Fragment::LineBox const& line : box.lines)
            lines.push_back(&line);
        std::stable_sort(lines.begin(), lines.end(),
            [](Fragment::LineBox const* a, Fragment::LineBox const* b) { return a->top < b->top; });
        int const orphans = own ? own->orphans : 2;
        int const widows = own ? own->widows : 2;
        int const count = static_cast<int>(lines.size());
        for (int i = 1; i < count; ++i) {
            bool const kept = i >= orphans && count - i >= widows;
            out.push_back({ lines[static_cast<std::size_t>(i)]->top,
                avoid || !kept ? BreakPoint::Kind::Avoid : BreakPoint::Kind::Allowed,
                lines[static_cast<std::size_t>(i) - 1]->bottom });
        }
    }
    // Between sibling blocks (class A).
    std::vector<Box const*> const blocks = block_children(box);
    // Only between boxes stacked one over the next: flex items on a line,
    // grid items in a row and table cells stand side by side, and a break
    // between those would cut through the ones beside.
    // (A block's children follow one another even when a negative margin
    // pulls one up over the last.)
    bool const parallel = box.style
        && (box.style->display == css::Display::Flex || box.style->display == css::Display::Grid
            || css::is_table_display(box.style->display) || css::is_table_internal(box.style->display));
    float stacked_bottom = blocks.empty() ? 0.0f : blocks.front()->y + blocks.front()->height;
    for (std::size_t j = 1; j < blocks.size(); ++j) {
        bool const below = !parallel || blocks[j]->y >= stacked_bottom - slack;
        stacked_bottom = std::max(stacked_bottom, blocks[j]->y + blocks[j]->height);
        if (!below)
            continue;
        Between const after = edge_break(*blocks[j - 1], false);
        Between const before = edge_break(*blocks[j], true);
        BreakPoint::Kind kind = BreakPoint::Kind::Allowed;
        if (forces_column(after) || forces_column(before))
            kind = BreakPoint::Kind::Forced;
        else if (avoid || avoids_column(after) || avoids_column(before))
            kind = BreakPoint::Kind::Avoid;
        out.push_back({ blocks[j]->y, kind, blocks[j - 1]->y + blocks[j - 1]->height });
    }
    // And inside each block that may break.
    for (Box const* child : blocks) {
        if (monolithic(*child)) {
            breaks.solid.emplace_back(child->y, child->y + child->height);
            breaks.lines.emplace_back(child->y, child->y + child->height);
            continue;
        }
        if (std::optional<std::pair<float, float>> const room = empty_room(*child, box.width))
            breaks.boxes.push_back(*room);
        if (avoids_inside(*child))
            breaks.avoided.emplace_back(child->y, child->y + child->height);
        collect(*child, own, avoid || avoids_inside(*child), breaks);
    }
}

int rank(BreakPoint::Kind kind)
{
    switch (kind) {
    case BreakPoint::Kind::Forced: return 2;
    case BreakPoint::Kind::Avoid: return 1;
    case BreakPoint::Kind::Allowed: return 0;
    }
    return 0;
}

struct Cutting {
    std::vector<float> starts;
    bool overflowed = false; // some column holds more than the height
    int avoided = 0; // breaks taken where the content asked for none
};

bool inside_any(std::vector<std::pair<float, float>> const& spans, float y)
{
    for (auto const& [from, to] : spans) {
        if (from + slack < y && y < to - slack)
            return true;
    }
    return false;
}

Cutting cut_with(Breaks const& breaks, float top, float end, float height)
{
    std::vector<BreakPoint> const& points = breaks.points;
    Cutting out;
    out.starts.push_back(top);
    float s = top;
    std::size_t from = 0;
    for (std::size_t guard = 0; guard < 100000; ++guard) {
        while (from < points.size() && points[from].y <= s + slack)
            ++from;
        float const limit = s + height + slack;
        // A break with nothing above it in this column is no break.
        auto const usable = [&](BreakPoint const& point) { return point.after > s + slack; };
        // A forced break within reach ends the column there.
        std::optional<float> forced;
        for (std::size_t i = from; i < points.size() && points[i].y <= limit; ++i) {
            if (points[i].kind == BreakPoint::Kind::Forced && usable(points[i])) {
                forced = points[i].y;
                break;
            }
        }
        if (forced) {
            s = *forced;
            out.starts.push_back(s);
            continue;
        }
        if (end - s <= height + slack)
            break;
        // Else the latest break within reach that nothing asks to avoid; an
        // avoided one when there is no other; and when nothing is within
        // reach, the first break past it, the column overflowing.
        std::optional<float> allowed;
        std::optional<float> avoided;
        for (std::size_t i = from; i < points.size() && points[i].y <= limit; ++i) {
            if (!usable(points[i]))
                continue;
            if (points[i].kind == BreakPoint::Kind::Allowed)
                allowed = points[i].y;
            else if (points[i].kind == BreakPoint::Kind::Avoid)
                avoided = points[i].y;
        }
        // A cut at the column's very bottom, through nothing but space,
        // is the latest of all.
        bool const on_point = std::any_of(points.begin() + static_cast<std::ptrdiff_t>(from), points.end(),
            [&](BreakPoint const& point) { return std::fabs(point.y - (limit - slack)) <= 2 * slack; });
        if (!on_point && limit - slack > s + slack && limit < end && inside_any(breaks.boxes, limit - slack)
            && !inside_any(breaks.solid, limit - slack)) {
            if (!inside_any(breaks.avoided, limit - slack))
                allowed = limit - slack;
            else if (!allowed)
                avoided = limit - slack;
        }
        std::optional<float> chosen = allowed ? allowed : avoided;
        if (!allowed && avoided)
            ++out.avoided;
        if (!chosen) {
            out.overflowed = true;
            std::size_t next = from;
            while (next < points.size() && !usable(points[next]))
                ++next;
            if (next >= points.size())
                break;
            chosen = points[next].y;
        }
        s = *chosen;
        out.starts.push_back(s);
    }
    if (end - out.starts.back() > height + slack)
        out.overflowed = true;
    return out;
}

// A run's or a box's column: the last whose top is at or above `y`.
int column_of(std::vector<float> const& starts, float y)
{
    auto const it = std::upper_bound(starts.begin(), starts.end(), y + slack);
    return std::max(0, static_cast<int>(it - starts.begin()) - 1);
}

struct Mover {
    std::vector<Placement> const& placements;
    std::vector<float> starts;

    explicit Mover(std::vector<Placement> const& given)
        : placements(given)
    {
        for (Placement const& placement : given)
            starts.push_back(placement.start);
    }

    int at(float y) const { return column_of(starts, y); }
    float dx_of(int k) const { return placements[static_cast<std::size_t>(k)].dx; }
    float dy_of(int k) const { return placements[static_cast<std::size_t>(k)].dy; }
    bool spanner(int k) const { return placements[static_cast<std::size_t>(k)].spanner; }

    static void move_run(TextRun& run, float x, float y)
    {
        run.x += run.swapped ? y : x;
        run.baseline_y += run.swapped ? x : y;
    }

    // The placement of a run or box on a line: its line's.
    int at_line(std::unordered_map<std::uint32_t, float> const& tops, std::uint32_t line, float fallback) const
    {
        auto const it = tops.find(line);
        return at(it == tops.end() ? fallback : it->second);
    }

    // Splits `box` into the pieces it leaves in each placement, each moved
    // there: (placement, piece), in order.
    // How far down a box's content reaches: its own bottom, or what
    // overflows it in the flow — its floats, a child taller than it.
    // (An absolutely positioned box inside counts: it is fragmented with
    // the flow it stands in, css-break-3 §2.1.)
    static float reach(Box const& box)
    {
        float bottom = box.y + box.height;
        // (What a box clips down the page does not reach past it.)
        if (monolithic(box) || (box.style && box.style->overflow_applies && box.style->overflow_y == css::Overflow::Clip))
            return bottom;
        for (Box const& child : box.children) {
            if (!child.out_of_flow || !child.fixed)
                bottom = std::max(bottom, reach(child));
        }
        return bottom;
    }

    std::vector<std::pair<int, BoxLink>> split(BoxLink link) const
    {
        Box const& whole = *link;
        int const first = at(whole.y);
        int const last = std::max(first, at(reach(whole) - slack));
        // A box that starts in a spanner's stretch is the spanner or inside
        // it: it goes there whole.
        // Floats and absolutely positioned boxes break too, at the cuts the
        // flow around them makes (css-break-3 §2.1: a fragmented box's
        // contents fragment with it, out-of-flow ones included).
        bool const breakable
            = in_block_flow(whole) || (whole.floating && whole.line == 0) || (whole.out_of_flow && !whole.fixed);
        if (first == last || monolithic(whole) || !breakable || spanner(first)) {
            link.shift(dx_of(first), dy_of(first));
            std::vector<std::pair<int, BoxLink>> one;
            one.emplace_back(first, std::move(link));
            return one;
        }
        Box box = whole;
        link = {};
        std::vector<BoxLink> children = std::move(box.children.links());
        std::vector<BoxLink> skipped = std::move(box.skipped.links());
        std::vector<TextRun> runs = std::move(box.runs);
        std::vector<Fragment::LineBox> lines = std::move(box.lines);
        std::vector<Fragment::ColumnRule> rules = std::move(box.column_rules);
        box.children.clear();
        box.skipped.clear();
        box.runs.clear();
        box.lines.clear();
        box.column_rules.clear();
        std::optional<float> const first_baseline = box.first_baseline;
        std::optional<float> const last_baseline = box.last_baseline;
        box.first_baseline.reset();
        box.last_baseline.reset();

        float const whole_top = box.y;
        float const whole_bottom = box.y + box.height;
        std::uint32_t const index_base = box.slice ? box.slice->index : 0;
        std::vector<std::pair<int, BoxLink>> pieces;
        for (int k = first; k <= last; ++k) {
            Box piece = box; // the shell: nothing inside it yet
            float const top = k == first ? whole_top : starts[static_cast<std::size_t>(k)];
            float const column_bottom = std::max(placements[static_cast<std::size_t>(k)].bottom, top);
            float const bottom = k == last ? whole_bottom : std::min(whole_bottom, column_bottom);
            piece.y = top;
            piece.height = std::max(0.0f, bottom - top);
            piece.slice = Fragment::Slice { top - whole_top, whole_bottom - whole_top,
                index_base + static_cast<std::uint32_t>(k - first), spanner(k) };
            if (k == first && first_baseline)
                piece.first_baseline = first_baseline;
            if (k == last && last_baseline)
                piece.last_baseline = last_baseline;
            shift_fragment(piece, dx_of(k), dy_of(k));
            pieces.emplace_back(k, std::move(piece));
        }
        auto const piece_for = [&](int k) -> Box& {
            return pieces[static_cast<std::size_t>(std::clamp(k, first, last) - first)].second.edit();
        };
        std::unordered_map<std::uint32_t, float> tops;
        for (Fragment::LineBox const& line : lines)
            tops.emplace(line.number, line.top);
        for (Fragment::LineBox line : lines) {
            int const into = std::clamp(at(line.top), first, last);
            line.baseline += dy_of(into);
            line.top += dy_of(into);
            line.bottom += dy_of(into);
            piece_for(into).lines.push_back(line);
        }
        for (TextRun& run : runs) {
            int const into = std::clamp(at_line(tops, run.line, run.baseline_y), first, last);
            move_run(run, dx_of(into), dy_of(into));
            piece_for(into).runs.push_back(std::move(run));
        }
        for (BoxLink& child : children) {
            if (child->line != 0 && !(child->out_of_flow && !child->fixed)) {
                // A box on a line goes with its line, whole (a positioned
                // one is placed on its own, and breaks where it stands).
                int const into = std::clamp(at_line(tops, child->line, child->y), first, last);
                child.shift(dx_of(into), dy_of(into));
                piece_for(into).children.push_back(std::move(child));
                continue;
            }
            for (auto& [k, part] : split(std::move(child)))
                piece_for(k).children.push_back(std::move(part));
        }
        for (BoxLink& child : skipped) {
            child.shift(dx_of(first), dy_of(first));
            piece_for(first).skipped.push_back(std::move(child));
        }
        for (Fragment::ColumnRule rule : rules) {
            rule.x += dx_of(first);
            rule.top += dy_of(first);
            rule.bottom += dy_of(first);
            piece_for(first).column_rules.push_back(rule);
        }
        // A piece with no height and nothing in it is no piece: a cut at the
        // box's very end leaves it.
        std::erase_if(pieces, [](std::pair<int, BoxLink> const& entry) {
            Box const& piece = *entry.second;
            return piece.height <= slack && piece.children.empty() && piece.runs.empty() && piece.skipped.empty()
                && piece.slice && piece.slice->index > 0;
        });
        return pieces;
    }
};

} // namespace

Breaks break_points(Box const& flow)
{
    Breaks breaks;
    collect(flow, flow.style, false, breaks);
    std::vector<BreakPoint>& points = breaks.points;
    std::stable_sort(points.begin(), points.end(), [](BreakPoint const& a, BreakPoint const& b) { return a.y < b.y; });
    // One point per position, the strongest: a forced break, else an
    // avoided one (some box asks not to break there).
    std::vector<BreakPoint> merged;
    for (BreakPoint const& point : points) {
        if (!merged.empty() && std::fabs(merged.back().y - point.y) <= slack) {
            if (rank(point.kind) > rank(merged.back().kind))
                merged.back().kind = point.kind;
            merged.back().after = std::max(merged.back().after, point.after);
            continue;
        }
        merged.push_back(point);
    }
    // A point cuts the whole flow at its height: one that would pass
    // through a line or an unbreakable box beside it (in a flex item, a
    // grid item or a table cell next to the one it was found in) is none.
    std::erase_if(merged, [&](BreakPoint const& point) { return inside_any(breaks.lines, point.y); });
    points = std::move(merged);
    return breaks;
}

Breaks within(Breaks const& breaks, float top, float end)
{
    Breaks out;
    for (BreakPoint const& point : breaks.points) {
        if (point.y > top && point.y < end)
            out.points.push_back(point);
    }
    for (auto const& span : breaks.solid) {
        if (span.second > top && span.first < end)
            out.solid.push_back(span);
    }
    for (auto const& span : breaks.avoided) {
        if (span.second > top && span.first < end)
            out.avoided.push_back(span);
    }
    for (auto const& span : breaks.boxes) {
        if (span.second > top && span.first < end)
            out.boxes.push_back(span);
    }
    for (auto const& span : breaks.lines) {
        if (span.second > top && span.first < end)
            out.lines.push_back(span);
    }
    return out;
}

std::vector<float> cut(Breaks const& breaks, float top, float end, float height)
{
    return cut_with(breaks, top, end, height).starts;
}

float balanced_height(Breaks const& breaks, float top, float end, int count, float ceiling)
{
    float const total = end - top;
    if (total <= 0)
        return 0;
    float high = std::min(ceiling, total);
    Cutting const at_high = cut_with(breaks, top, end, high);
    std::size_t const allowed = std::max(static_cast<std::size_t>(std::max(count, 1)), at_high.starts.size());
    auto const fits = [&](float height) {
        Cutting const cutting = cut_with(breaks, top, end, height);
        // No more columns, no column overflowing and no break the content
        // asked not to have, unless the tallest columns allowed have those
        // too (css-break-3 §4.4: avoiding a break wins over balance).
        return cutting.starts.size() <= allowed && (!cutting.overflowed || at_high.overflowed)
            && cutting.avoided <= at_high.avoided;
    };
    float low = 0;
    for (int round = 0; round < 32 && high - low > 1.0f / 128; ++round) {
        float const middle = (low + high) / 2;
        if (fits(middle))
            high = middle;
        else
            low = middle;
    }
    // Up to the layout unit, so the columns' content is never a hair over.
    return std::min(std::ceil(high * 64) / 64, std::max(high, std::min(ceiling, total)));
}

void distribute(Box& flow, std::vector<Placement> const& placements)
{
    if (placements.empty())
        return;
    Mover const mover(placements);
    std::vector<BoxLink> children = std::move(flow.children.links());
    std::vector<TextRun> runs = std::move(flow.runs);
    std::vector<Fragment::LineBox> lines = std::move(flow.lines);
    flow.children.clear();
    flow.runs.clear();
    flow.lines.clear();
    std::unordered_map<std::uint32_t, float> tops;
    for (Fragment::LineBox const& line : lines)
        tops.emplace(line.number, line.top);
    for (Fragment::LineBox line : lines) {
        int const k = mover.at(line.top);
        line.baseline += mover.dy_of(k);
        line.top += mover.dy_of(k);
        line.bottom += mover.dy_of(k);
        flow.lines.push_back(line);
    }
    for (TextRun& run : runs) {
        int const k = mover.at_line(tops, run.line, run.baseline_y);
        Mover::move_run(run, mover.dx_of(k), mover.dy_of(k));
        flow.runs.push_back(std::move(run));
    }
    for (BoxLink& child : children) {
        if (child->line != 0 && !(child->out_of_flow && !child->fixed)) {
            int const k = mover.at_line(tops, child->line, child->y);
            child.shift(mover.dx_of(k), mover.dy_of(k));
            flow.children.push_back(std::move(child));
            continue;
        }
        for (auto& [k, part] : mover.split(std::move(child)))
            flow.children.push_back(std::move(part));
    }
}

// (A transformed box is drawn moved from where the flow put it: where it
// is drawn takes no column.)
float reach(Box const& box)
{
    if (box.style && box.style->transformed())
        return -std::numeric_limits<float>::infinity();
    float bottom = box.y + box.height;
    if (monolithic(box) || (box.style && box.style->overflow_applies && box.style->overflow_y == css::Overflow::Clip))
        return bottom;
    for (Box const& child : box.children) {
        if (!child.out_of_flow || !child.fixed)
            bottom = std::max(bottom, reach(child));
    }
    return bottom;
}

} // namespace sashfold::layout::columns
