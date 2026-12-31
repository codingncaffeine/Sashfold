#include "layout/ScrollSnap.h"

#include "css/ComputedStyle.h"
#include "css/LengthMath.h"
#include "dom/Dom.h"

#include <algorithm>
#include <cmath>
#include <functional>

namespace sashfold::layout {

namespace {

using Align = css::ScrollStyle::SnapAlign;
using Axis = css::ScrollStyle::SnapAxis;

float padding_px(css::LengthPercent const& length, float base)
{
    switch (length.kind) {
    case css::LengthPercent::Kind::Px: return length.value;
    case css::LengthPercent::Kind::Percent: return length.value * base / 100;
    case css::LengthPercent::Kind::Calc: return std::max(0.0f, length.value + length.percent * base / 100);
    case css::LengthPercent::Kind::Math: return std::max(0.0f, css::resolve_expression(length.expression, base));
    default: return 0;
    }
}

Fragment const* fragment_of(Fragment const& box, dom::Element const& element)
{
    if (box.element == &element && !box.is_backdrop())
        return &box;
    for (Fragment const& child : box.children) {
        if (Fragment const* const found = fragment_of(child, element))
            return found;
    }
    return nullptr;
}

// The areas of the scroller whose contents `box` holds: every box inside
// that asks to be snapped to, down to the scrollers inside, whose contents
// are theirs. `to_x` and `to_y` bring a page place into the scroller's own.
void gather(Fragment const& box, css::ComputedStyle const& scroller, float to_x, float to_y, SnapContainer& into)
{
    for (Fragment const& child : box.children) {
        if (child.style && child.style->position == css::Position::Fixed)
            continue;
        if (child.element && child.style && child.style->scroll && child.element != box.element) {
            css::ScrollStyle const& s = *child.style->scroll;
            if (s.snap_block != Align::None || s.snap_inline != Align::None) {
                SnapContainer::Area area;
                area.element = child.element;
                area.stop = s.snap_stop_always;
                area.sides[0].start = child.x + to_x - s.margin[3];
                area.sides[0].end = child.x + child.width + to_x + s.margin[1];
                area.sides[1].start = child.y + to_y - s.margin[0];
                area.sides[1].end = child.y + child.height + to_y + s.margin[2];
                // The axes are the scroller's, and the box's own where it
                // is larger than the snapport (§5.1).
                auto const turned = [](Align align) { return align == Align::Start ? Align::End : align == Align::End ? Align::Start : align; };
                auto const along = [&](css::ComputedStyle const& mode, std::size_t axis) {
                    bool const vertical = css::is_vertical(mode.writing_mode);
                    bool const rtl = mode.direction == css::Direction::Rtl;
                    if (axis == 0) {
                        Align const align = vertical ? s.snap_block : s.snap_inline;
                        return (vertical ? css::blocks_run_left(mode.writing_mode) : rtl) ? turned(align) : align;
                    }
                    Align const align = vertical ? s.snap_inline : s.snap_block;
                    return vertical && css::inline_runs_up(mode.writing_mode) != rtl ? turned(align) : align;
                };
                auto const larger = [&](std::size_t axis) {
                    return area.sides[axis].end - area.sides[axis].start > into.port[axis] - into.inset_start[axis] - into.inset_end[axis];
                };
                Align const across = along(larger(0) ? *child.style : scroller, 0);
                Align const down = along(larger(1) ? *child.style : scroller, 1);
                dom::Document const& document = child.element->document();
                area.rank = document.focused() == child.element ? 2 : document.target() == child.element ? 1 : 0;
                area.sides[0].align = across;
                area.sides[1].align = down;
                into.areas.push_back(area);
            }
        }
        if (!is_scroll_container(child))
            gather(child, scroller, to_x, to_y, into);
    }
}

void settle(SnapContainer& container)
{
    for (SnapContainer::Area& area : container.areas) {
        for (std::size_t axis = 0; axis < 2; ++axis) {
            SnapContainer::Side& side = area.sides[axis];
            float const from = container.inset_start[axis];
            float const to = container.port[axis] - container.inset_end[axis];
            float at = side.start - from;
            if (side.align == Align::End)
                at = side.end - to;
            else if (side.align == Align::Center)
                at = (side.start + side.end) / 2 - (from + to) / 2;
            side.at = std::clamp(at, container.least[axis], container.range[axis]);
        }
    }
}

void read_style(SnapContainer& container, css::ComputedStyle const& style)
{
    css::ScrollStyle const& s = css::scroll_style_of(style);
    bool const vertical = css::is_vertical(style.writing_mode);
    container.snaps[0] = s.snap_axis == Axis::X || s.snap_axis == Axis::Both || s.snap_axis == (vertical ? Axis::Block : Axis::Inline);
    container.snaps[1] = s.snap_axis == Axis::Y || s.snap_axis == Axis::Both || s.snap_axis == (vertical ? Axis::Inline : Axis::Block);
    container.mandatory = s.snap_mandatory;
    container.block_across = vertical;
    container.smooth = s.smooth;
    container.inset_start[0] = padding_px(s.padding[3], container.port[0]);
    container.inset_end[0] = padding_px(s.padding[1], container.port[0]);
    container.inset_start[1] = padding_px(s.padding[0], container.port[1]);
    container.inset_end[1] = padding_px(s.padding[2], container.port[1]);
}

// Whether any of an area is in the snapport on one axis with the scroller at `at`.
bool in_sight(SnapContainer const& c, SnapContainer::Side const& side, std::size_t axis, float at)
{
    return side.end > at + c.inset_start[axis] && side.start < at + c.port[axis] - c.inset_end[axis];
}

struct Found {
    float at = 0;
    dom::Element const* element = nullptr;
};

// Which of two areas as near as each other is snapped to: the focused, the
// targeted, one that asks on both axes, the innermost (§6.2).
bool preferred(SnapContainer::Area const& one, SnapContainer::Area const& over, std::size_t axis)
{
    if (one.rank != over.rank)
        return one.rank > over.rank;
    bool const one_both = one.sides[1 - axis].align != Align::None;
    bool const over_both = over.sides[1 - axis].align != Align::None;
    if (one_both != over_both)
        return one_both;
    for (dom::Node const* node = one.element->parent(); node != nullptr; node = node->parent()) {
        if (node == over.element)
            return true;
    }
    return false;
}

// The place to rest on one axis, the other axis at `other`.
std::optional<Found> rest(SnapContainer const& c, std::size_t axis, float from, float asked, float other, SnapIntent intent)
{
    float const way = asked - from;
    bool const goes = intent == SnapIntent::Way && way != 0;
    std::optional<Found> best;
    std::optional<Found> stop;
    std::optional<Found> covered;
    SnapContainer::Area const* chosen = nullptr;
    float const snapport = c.port[axis] - c.inset_start[axis] - c.inset_end[axis];
    for (SnapContainer::Area const& area : c.areas) {
        SnapContainer::Side const& side = area.sides[axis];
        if (side.align == Align::None || !in_sight(c, area.sides[1 - axis], 1 - axis, other))
            continue;
        // One taller than the snapport is read through: any place where it
        // covers the snapport will do (§6.2.1).
        if (side.end - side.start > snapport && side.start <= asked + c.inset_start[axis]
            && side.end >= asked + c.port[axis] - c.inset_end[axis])
            covered = Found { asked, area.element };
        if (goes && (way > 0 ? side.at <= from : side.at >= from))
            continue; // a push one way never rests back the other
        if (goes && area.stop && (way > 0 ? side.at < asked : side.at > asked)
            && (!stop || (way > 0 ? side.at < stop->at : side.at > stop->at)))
            stop = Found { side.at, area.element };
        float const away = std::fabs(side.at - asked);
        float const least = best ? std::fabs(best->at - asked) : 0;
        if (!best || away < least - 0.5f || (away < least + 0.5f && preferred(area, *chosen, axis))) {
            best = Found { side.at, area.element };
            chosen = &area;
        }
    }
    if (stop)
        return stop;
    if (covered)
        return covered;
    if (!best && goes && c.mandatory)
        return rest(c, axis, from, asked, other, SnapIntent::Place); // nothing further on: the nearest there is
    // Proximity takes what is near: within a third of the scrollport, as Blink holds it.
    if (best && !c.mandatory && std::fabs(best->at - asked) > c.port[axis] / 3)
        return std::nullopt;
    return best;
}

}

std::optional<SnapContainer> snap_container(LayoutResult const& page, dom::Element const* element, float viewport_width,
    float viewport_height, ScrollOffset page_scroll, ScrollOffsets const& offsets)
{
    SnapContainer container;
    if (!element) {
        container.port[0] = viewport_width;
        container.port[1] = viewport_height;
        container.range[1]
            = page.viewport_overflow_y == css::Overflow::Clip ? 0 : std::max(0.0f, page.page_height - viewport_height);
        container.least[0] = page.page_least_x;
        container.range[0] = page.page_range_x;
        container.now = page_scroll;
        if (!page.root.style)
            return container;
        read_style(container, *page.root.style);
        if (container.snaps[0] || container.snaps[1])
            gather(page.root, *page.root.style, 0, 0, container);
        settle(container);
        return container;
    }
    Fragment const* const box = fragment_of(page.root, *element);
    if (!box || !is_scroll_container(*box))
        return std::nullopt;
    css::ComputedStyle const& style = *box->style;
    container.port[0] = std::max(0.0f, box->width - style.border_left.width - style.border_right.width);
    container.port[1] = std::max(0.0f, box->height - style.border_top.width - style.border_bottom.width);
    container.range[0] = box->scroll_range_x;
    container.range[1] = box->scroll_range_y;
    container.least[0] = box->scroll_least_x;
    container.least[1] = box->scroll_least_y;
    container.now = scroll_of(*box, &offsets);
    read_style(container, style);
    if (container.snaps[0] || container.snaps[1]) {
        gather(*box, style, container.now.x - box->x - style.border_left.width, container.now.y - box->y - style.border_top.width, container);
        settle(container);
    }
    return container;
}

SnapContainer divided(SnapContainer c, float per)
{
    for (std::size_t axis = 0; axis < 2; ++axis) {
        c.port[axis] /= per;
        c.inset_start[axis] /= per;
        c.inset_end[axis] /= per;
        c.range[axis] /= per;
        c.least[axis] /= per;
        for (SnapContainer::Area& area : c.areas) {
            area.sides[axis].start /= per;
            area.sides[axis].end /= per;
            area.sides[axis].at /= per;
        }
    }
    c.now.x /= per;
    c.now.y /= per;
    return c;
}

std::vector<dom::Element const*> snapping_scrollers(LayoutResult const& page)
{
    std::vector<dom::Element const*> found;
    auto const snaps = [](css::ComputedStyle const* style) { return style && style->scroll && style->scroll->snap_axis != Axis::None; };
    if (snaps(page.root.style))
        found.push_back(nullptr);
    std::function<void(Fragment const&)> const walk = [&](Fragment const& box) {
        for (Fragment const& child : box.children) {
            if (child.element && snaps(child.style) && is_scroll_container(child))
                found.push_back(child.element);
            walk(child);
        }
    };
    walk(page.root);
    return found;
}

Snapped snap(SnapContainer const& c, ScrollOffset from, ScrollOffset asked, SnapIntent intent)
{
    Snapped out;
    float const start[2] = { from.x, from.y };
    float at[2] = { std::clamp(asked.x, c.least[0], c.range[0]), std::clamp(asked.y, c.least[1], c.range[1]) };
    float const wanted[2] = { at[0], at[1] };
    std::optional<Found> found[2];
    for (std::size_t axis = 0; axis < 2; ++axis) {
        if (c.snaps[axis])
            found[axis] = rest(c, axis, start[axis], wanted[axis], wanted[1 - axis], intent);
    }
    // The two chosen must be in sight together: the one further off is
    // chosen again with the nearer in place.
    if (found[0] && found[1]) {
        auto const area_of = [&](dom::Element const* element) {
            return std::find_if(c.areas.begin(), c.areas.end(), [&](SnapContainer::Area const& area) { return area.element == element; });
        };
        bool const together = in_sight(c, area_of(found[0]->element)->sides[1], 1, found[1]->at)
            && in_sight(c, area_of(found[1]->element)->sides[0], 0, found[0]->at);
        if (!together) {
            std::size_t const further = std::fabs(found[0]->at - wanted[0]) > std::fabs(found[1]->at - wanted[1]) ? 0 : 1;
            found[further] = rest(c, further, start[further], wanted[further], found[1 - further]->at, intent);
        }
    }
    for (std::size_t axis = 0; axis < 2; ++axis) {
        if (found[axis]) {
            at[axis] = found[axis]->at;
            out.to[axis] = found[axis]->element;
        }
    }
    out.at = { at[0], at[1] };
    return out;
}

std::optional<Snapped> snap_again(SnapContainer const& c, dom::Element const* const (&to)[2])
{
    Snapped out;
    float at[2] = { c.now.x, c.now.y };
    bool any = false;
    for (std::size_t axis = 0; axis < 2; ++axis) {
        if (!to[axis] || !c.snaps[axis])
            continue;
        for (SnapContainer::Area const& area : c.areas) {
            if (area.element != to[axis] || area.sides[axis].align == Align::None)
                continue;
            SnapContainer::Side const& side = area.sides[axis];
            float const snapport = c.port[axis] - c.inset_start[axis] - c.inset_end[axis];
            bool const covers = side.end - side.start > snapport && side.start <= at[axis] + c.inset_start[axis]
                && side.end >= at[axis] + c.port[axis] - c.inset_end[axis];
            if (!covers)
                at[axis] = side.at;
            out.to[axis] = area.element;
            any = true;
            break;
        }
    }
    if (!any)
        return std::nullopt;
    out.at = { at[0], at[1] };
    return out;
}

}
