#pragma once

// Scroll snapping (css-scroll-snap-1): what a scroll container has to snap
// to, read from the boxes as laid out, and where a scroll asked for comes to
// rest. Used by whoever moves a scroller: the scripts' side, which rests
// every scroll, and through it the shell.

#include "css/ScrollStyle.h"
#include "layout/Layout.h"

#include <array>
#include <optional>
#include <vector>

namespace sashfold::layout {

// A scroller as a scroll sees it. Every number is in the page's px and in
// the scroller's own coordinates: 0 is where its contents start.
struct SnapContainer {
    // One axis of a box to snap to: its edges with scroll-margin, how it
    // asks to stand, and the offset that puts it there, within reach.
    struct Side {
        float start = 0;
        float end = 0;
        css::ScrollStyle::SnapAlign align = css::ScrollStyle::SnapAlign::None;
        float at = 0;
    };
    struct Area {
        dom::Element const* element = nullptr;
        std::array<Side, 2> sides; // across, down
        bool stop = false; // scroll-snap-stop: always
        // What is preferred of areas as near as each other (§6.2): 2 for
        // the focused element, 1 for the document's target.
        int rank = 0;
    };
    bool snaps[2] = { false, false }; // across, down
    bool mandatory = false;
    bool block_across = false; // a vertical writing mode: its block axis runs across
    // The scrollport, and what scroll-padding takes off its start and end.
    float port[2] = { 0, 0 };
    float inset_start[2] = { 0, 0 };
    float inset_end[2] = { 0, 0 };
    float range[2] = { 0, 0 };
    float least[2] = { 0, 0 }; // zero or below: how far back it scrolls
    ScrollOffset now;
    bool smooth = false; // scroll-behavior: smooth
    std::vector<Area> areas;
};

// The scroller `element` is, or with null the page's viewport, of
// `viewport_width` by `viewport_height`, scrolled to `page_scroll`. Nullopt
// for an element whose box does not scroll. The areas are gathered only
// when it snaps.
std::optional<SnapContainer> snap_container(LayoutResult const& page, dom::Element const* element, float viewport_width,
    float viewport_height, ScrollOffset page_scroll, ScrollOffsets const& offsets);

// The same in another px: every length divided by `per`.
SnapContainer divided(SnapContainer container, float per);

// The boxes of a page that scroll and snap; the page itself as null.
std::vector<dom::Element const*> snapping_scrollers(LayoutResult const& page);

// What a scroll was meant to do (css-scroll-snap-1 §6.2): end at a place
// (scrollTo, a dragged bar), or go some way from where it is (scrollBy, the
// wheel, a key), which passes no scroll-snap-stop: always.
enum class SnapIntent : std::uint8_t { Place, Way };

// Where a scroll from `from` meant to end at `asked` rests, and which boxes
// it is then snapped to (across, down; null for none).
struct Snapped {
    ScrollOffset at;
    dom::Element const* to[2] = { nullptr, nullptr };
};
Snapped snap(SnapContainer const& container, ScrollOffset from, ScrollOffset asked, SnapIntent intent);

// Where a scroller snapped to these boxes stands after a layout: with them,
// where they are now (§6.3); nullopt when neither is a box to snap to any more.
std::optional<Snapped> snap_again(SnapContainer const& container, dom::Element const* const (&to)[2]);

}
