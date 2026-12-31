#include "bindings/LayoutOracle.h"

#include "bindings/Internal.h"
#include "html/DocumentBase.h"
#include "paint/Painter.h"
#include "layout/RunGlyphs.h"
#include "text/FontManager.h"

#include <algorithm>
#include <functional>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace sashfold::bindings {

layout::EmbeddedStates embedded_states(Realm& realm)
{
    using Represents = Realm::Internals::Represents;
    layout::EmbeddedStates states;
    for (auto const& [element, represents] : realm.internals().embedder_states) {
        switch (represents) {
        case Represents::Navigable: states.emplace(element, layout::Embedded::Document); break;
        case Represents::Image: states.emplace(element, layout::Embedded::Image); break;
        case Represents::Fallback: states.emplace(element, layout::Embedded::Fallback); break;
        case Represents::Nothing: states.emplace(element, layout::Embedded::Nothing); break;
        }
    }
    return states;
}

namespace {

layout::Fragment const* find_fragment(layout::Fragment const& fragment, dom::Element const& element)
{
    if (fragment.element == &element && !fragment.is_backdrop())
        return &fragment;
    for (auto const* list : { &fragment.children, &fragment.skipped }) {
        for (layout::Fragment const& child : *list) {
            if (layout::Fragment const* found = find_fragment(child, element))
                return found;
        }
    }
    return nullptr;
}

// The runs whose element chain reaches `element`, joined into one box.
// The chain is the flat tree's: the text of an inline host's shadow tree,
// and of what is slotted into it, is inside the host's box. The line's
// exact ascent lives in the font; the box is taken as the run's font-size
// line, which is what a script measuring an inline element gets to within
// a pixel or two.
//
// `through` is what the transforms of the boxes around the runs come to,
// null under none: the joined box is of the runs as laid out, and `seen`
// of the same runs as drawn.
struct Seen {
    bool any = false;
    float left = 0;
    float top = 0;
    float right = 0;
    float bottom = 0;
    void take(float x, float y, float width, float height, css::PlaneTransform const* through)
    {
        double l = static_cast<double>(x);
        double t = static_cast<double>(y);
        double r = static_cast<double>(x + width);
        double b = static_cast<double>(y + height);
        if (through && !through->map_rect(l, t, r - l, b - t, l, t, r, b))
            return;
        if (!any) {
            left = static_cast<float>(l);
            top = static_cast<float>(t);
            right = static_cast<float>(r);
            bottom = static_cast<float>(b);
            any = true;
            return;
        }
        left = std::min(left, static_cast<float>(l));
        top = std::min(top, static_cast<float>(t));
        right = std::max(right, static_cast<float>(r));
        bottom = std::max(bottom, static_cast<float>(b));
    }
};

// What a box's own transform adds to the transforms around it.
std::optional<css::PlaneTransform> joined(layout::Fragment const& fragment, css::PlaneTransform const* through)
{
    if (!fragment.transform)
        return std::nullopt;
    css::PlaneTransform const own = fragment.transform->about(static_cast<double>(fragment.x), static_cast<double>(fragment.y));
    return through ? *through * own : own;
}

// An element's flat-tree ancestors, nearest first: the boxes that may hold
// its own. A box of any other element holds none of the element's boxes or
// runs unless that element is inside it, so the walks below go only down
// the element's own line, as an engine goes from an element to its box
// without searching the page.
struct Lineage {
    dom::Element const& element;
    std::vector<dom::Node const*> above;
    explicit Lineage(dom::Element const& the_element)
        : element(the_element)
    {
        for (dom::Node const* node = dom::flat_parent(element); node; node = dom::flat_parent(*node))
            above.push_back(node);
    }
    bool is_above(dom::Node const* node) const { return std::find(above.begin(), above.end(), node) != above.end(); }
    // Whether `node` is the element or inside it: up from it to the element,
    // or to one of the element's ancestors (it is not), whichever comes first.
    bool holds(dom::Node const* node) const
    {
        for (; node; node = dom::flat_parent(*node)) {
            if (node == &element)
                return true;
            if (is_above(node))
                return false;
        }
        return false;
    }
};

// Whether a box is an annotation of the element sought, or of a ruby in it:
// those stand beside its text and are no part of its box. (The box of an
// annotation container is its annotations'.)
bool annotates(layout::Fragment const& fragment, bool sought_annotation)
{
    return !sought_annotation && fragment.style
        && (fragment.style->ruby_role == css::RubyRole::Text || fragment.style->ruby_role == css::RubyRole::TextContainer);
}

void union_runs(layout::Fragment const& fragment, dom::Element const& element, bool annotation, LayoutBox& box, bool& found, Seen& seen,
    bool& transformed, css::PlaneTransform const* through = nullptr)
{
    std::optional<css::PlaneTransform> const own = joined(fragment, through);
    if (own)
        through = &*own;
    for (layout::TextRun const& run : fragment.runs) {
        if (run.is_mark)
            continue;
        for (dom::Node const* node = run.element; node; node = dom::flat_parent(*node)) {
            if (node != &element)
                continue;
            float const size = run.style ? run.style->font_size : 16.0f;
            float const top = run.baseline_y - size * 0.8f;
            float const height = size * 1.2f;
            seen.take(run.x, top, run.width, height, through);
            transformed = transformed || through != nullptr;
            if (!found) {
                box = LayoutBox { run.x, top, run.width, height };
                found = true;
            } else {
                float const right = std::max(box.x + box.width, run.x + run.width);
                float const bottom = std::max(box.y + box.height, top + height);
                box.x = std::min(box.x, run.x);
                box.y = std::min(box.y, top);
                box.width = right - box.x;
                box.height = bottom - box.y;
            }
            break;
        }
    }
    for (auto const* list : { &fragment.children, &fragment.skipped }) {
        for (layout::Fragment const& child : *list) {
            if (child.element && annotates(child, annotation) && Lineage(element).holds(child.element))
                continue;
            union_runs(child, element, annotation, box, found, seen, transformed, through);
        }
    }
}

// union_runs down the element's line: a box inside the element has only
// the element's runs, a box of no relation to it none.
void union_runs_along(layout::Fragment const& fragment, Lineage const& lineage, bool annotation, bool inside, LayoutBox& box, bool& found,
    Seen& seen, bool& transformed, css::PlaneTransform const* through = nullptr)
{
    std::optional<css::PlaneTransform> const own = joined(fragment, through);
    if (own)
        through = &*own;
    for (layout::TextRun const& run : fragment.runs) {
        if (run.is_mark || run.element == nullptr || (!inside && !lineage.holds(run.element)))
            continue;
        float const size = run.style ? run.style->font_size : 16.0f;
        float const top = run.baseline_y - size * 0.8f;
        float const height = size * 1.2f;
        seen.take(run.x, top, run.width, height, through);
        transformed = transformed || through != nullptr;
        if (!found) {
            box = LayoutBox { run.x, top, run.width, height };
            found = true;
        } else {
            float const right = std::max(box.x + box.width, run.x + run.width);
            float const bottom = std::max(box.y + box.height, top + height);
            box.x = std::min(box.x, run.x);
            box.y = std::min(box.y, top);
            box.width = right - box.x;
            box.height = bottom - box.y;
        }
    }
    for (auto const* list : { &fragment.children, &fragment.skipped }) {
        for (layout::Fragment const& child : *list) {
            bool child_inside = inside;
            if (!inside && child.element != nullptr && !lineage.is_above(child.element)) {
                if (!lineage.holds(child.element))
                    continue;
                child_inside = true;
            }
            if (child_inside && annotates(child, annotation))
                continue;
            union_runs_along(child, lineage, annotation, child_inside, box, found, seen, transformed, through);
        }
    }
}

} // namespace

layout::Fragment const* find_element_fragment(layout::Fragment const& root, dom::Element const& element)
{
    return find_fragment(root, element);
}

namespace {

// A length as layout resolves it, a percentage of `base`.
float length_px(css::LengthPercent const& length, float base)
{
    switch (length.kind) {
    case css::LengthPercent::Kind::Px: return length.value;
    case css::LengthPercent::Kind::Percent: return base * length.value / 100.0f;
    case css::LengthPercent::Kind::Calc: return length.value + base * length.percent / 100.0f;
    case css::LengthPercent::Kind::Math: return css::resolve_expression(length.expression, base);
    default: return 0;
    }
}

// find_fragment, keeping the width of the containing block of the box found
// (CSS 2 §10.1): the content box of the box around it, or, for one taken out
// of flow, the padding box of its nearest positioned ancestor (the root's
// box standing in for the viewport). Anonymous boxes pass their own on.
// `through` gathers the transforms the box found is drawn through, its
// own and those of the boxes around it, outermost last to be applied.
layout::Fragment const* find_fragment_within(layout::Fragment const& fragment, dom::Element const& element, float viewport, float in_flow,
    float positioned, float& containing_width, std::optional<css::PlaneTransform>& through, Lineage const* lineage = nullptr)
{
    for (std::span<layout::Fragment const> const list : { std::span<layout::Fragment const>(fragment.children),
             std::span<layout::Fragment const>(fragment.skipped) })
    for (layout::Fragment const& child : list) {
        // A box of an element the one sought is not inside cannot hold its box.
        if (lineage != nullptr && child.element != nullptr && child.element != &element && !lineage->is_above(child.element))
            continue;
        css::ComputedStyle const* const style = child.style;
        float cb = in_flow;
        if (style != nullptr && style->position == css::Position::Absolute)
            cb = positioned;
        else if (style != nullptr && style->position == css::Position::Fixed)
            cb = viewport;
        if (child.element == &element && !child.is_backdrop()) {
            containing_width = cb;
            through = joined(child, nullptr);
            return &child;
        }
        float inner_flow = in_flow;
        float inner_positioned = positioned;
        if (style != nullptr) {
            float const borders = style->border_left.width + style->border_right.width;
            float const padding = length_px(style->padding_left, cb) + length_px(style->padding_right, cb);
            inner_flow = std::max(0.0f, child.width - borders - padding);
            if (style->position != css::Position::Static)
                inner_positioned = std::max(0.0f, child.width - borders);
        }
        if (layout::Fragment const* found
            = find_fragment_within(child, element, viewport, inner_flow, inner_positioned, containing_width, through, lineage)) {
            if (child.transform) {
                css::PlaneTransform const own = child.transform->about(static_cast<double>(child.x), static_cast<double>(child.y));
                through = through ? own * *through : own;
            }
            return found;
        }
    }
    return nullptr;
}

// The page edges what is in a box reaches.
struct Reached {
    float left = 0;
    float top = 0;
    float right = 0;
    float bottom = 0;

    void take(float l, float t, float r, float b)
    {
        left = std::min(left, l);
        top = std::min(top, t);
        right = std::max(right, r);
        bottom = std::max(bottom, b);
    }
    // A run reaches along its line alone: down the page when it is turned.
    void take(layout::TextRun const& run)
    {
        if (run.swapped) {
            top = std::min(top, run.x);
            bottom = std::max(bottom, run.x + run.width);
        } else {
            left = std::min(left, run.x);
            right = std::max(right, run.x + run.width);
        }
    }
};

// What a box's descendants reach, those inside a box that clips them left
// out.
void reach_of(layout::Fragment const& box, Reached& far)
{
    for (layout::TextRun const& run : box.runs)
        far.take(run);
    for (layout::Fragment const& child : box.children) {
        // A box broken across columns counts as the one box it was before
        // the breaks: its first piece, as tall as the whole.
        if ((child.slice && child.slice->index > 0) || child.cut_bottom || child.fixed)
            continue;
        // An empty box of no size is nothing to scroll to.
        if (child.width <= 0 && child.height <= 0) {
            if (!child.style || !child.style->overflow_applies || child.style->overflow == css::Overflow::Visible)
                reach_of(child, far);
            continue;
        }
        bool const across = child.slice && child.slice->across;
        float const whole_across = across ? child.slice->whole_height : child.width;
        float const from = across && child.slice->backwards ? child.x + child.width - whole_across : child.x;
        far.take(from, child.y, from + whole_across,
            child.y + (child.slice && !across ? child.slice->whole_height : child.height));
        if (child.control && !child.control->contents)
            continue;
        bool const clips = child.style != nullptr && child.style->overflow_applies
            && (child.style->overflow_x != css::Overflow::Visible || child.style->overflow_y != css::Overflow::Visible);
        if (!clips) {
            reach_of(child, far);
        } else if (!layout::is_scroll_container(child)) {
            // One that only clips shows its content as far as its clip edge.
            Reached inside { child.x, child.y, child.x + child.width, child.y + child.height };
            reach_of(child, inside);
            layout::ClipInsets const edges = layout::clip_insets(child);
            if (child.style->overflow_x != css::Overflow::Visible) {
                inside.left = std::max(inside.left, child.x + std::min(0.0f, edges.left));
                inside.right = std::min(inside.right, child.x + child.width - std::min(0.0f, edges.right));
            }
            if (child.style->overflow_y != css::Overflow::Visible) {
                inside.top = std::max(inside.top, child.y + std::min(0.0f, edges.top));
                inside.bottom = std::min(inside.bottom, child.y + child.height - std::min(0.0f, edges.bottom));
            }
            far.take(inside.left, inside.top, inside.right, inside.bottom);
        }
    }
}

// Where the margin boxes of a box's in-flow children end, which its end
// padding comes after, as layout settles a scroll range.
void in_flow_reach(layout::Fragment const& box, float base, bool with_margins, Reached& far)
{
    for (layout::TextRun const& run : box.runs)
        far.take(run);
    for (layout::Fragment const& child : box.children) {
        if (child.style && (child.style->position == css::Position::Absolute || child.style->position == css::Position::Fixed))
            continue;
        if ((child.slice && child.slice->index > 0) || child.fixed || (child.width <= 0 && child.height <= 0))
            continue;
        css::ComputedStyle const* const s = child.style;
        auto const margin = [&](css::LengthPercent css::ComputedStyle::* side) {
            float const written = s ? length_px(s->*side, base) : 0.0f;
            return with_margins ? written : std::min(written, 0.0f);
        };
        using Style = css::ComputedStyle;
        far.take(child.x - margin(&Style::margin_left), child.y - margin(&Style::margin_top),
            child.x + child.width + margin(&Style::margin_right),
            child.y + (child.slice ? child.slice->whole_height : child.height) + margin(&Style::margin_bottom));
    }
}

}

namespace {

// How far what a box holds reaches past its padding box, from the edges its
// content starts at.
std::pair<float, float> reach_beyond(layout::Fragment const& box)
{
    css::ComputedStyle const* const style = box.style;
    float const top = box.y + (style ? style->border_top.width : 0);
    bool const across = box.slice && box.slice->across;
    float const left = box.x + (style ? style->border_left.width : 0)
        + (across && box.slice->backwards ? box.width - box.slice->whole_height : 0.0f);
    float const width = (across ? box.slice->whole_height : box.width) - (style ? style->border_left.width + style->border_right.width : 0);
    float const height = (box.slice && !across ? box.slice->whole_height : box.height)
        - (style ? style->border_top.width + style->border_bottom.width : 0);
    Reached all { left, top, left + width, top + height };
    reach_of(box, all);
    // The end padding after the in-flow content, as for a box that scrolls.
    layout::ScrollOrigin const origin = style ? layout::scroll_origin_of(*style) : layout::ScrollOrigin {};
    if (style != nullptr && (!box.children.empty() || !box.runs.empty())) {
        Reached flow { left + width, top + height, left, top };
        // (The margins around flex and grid items are room to scroll to in a
        // box that scrolls, and nothing in one that does not.)
        bool const items = style->display == css::Display::Flex || style->display == css::Display::InlineFlex
            || style->display == css::Display::Grid || style->display == css::Display::InlineGrid;
        in_flow_reach(box, width, !items, flow);
        all.right = std::max(all.right, flow.right + length_px(style->padding_right, width));
        // A block with nothing at its end edge lets its last child's bottom
        // margin collapse through it, out of its box: then that margin is not
        // content of its own.
        float const end_padding = length_px(style->padding_bottom, width);
        if (end_padding > 0 || style->border_bottom.width > 0 || style->display != css::Display::Block)
            all.bottom = std::max(all.bottom, flow.bottom + end_padding);
    }
    // Past the edge its content starts at, nothing counts.
    return { std::max(0.0f, origin.right ? left - all.left : all.right - (left + width)),
        std::max(0.0f, origin.bottom ? top - all.top : all.bottom - (top + height)) };
}

}

ElementScroll scroll_of_box(layout::Fragment const& box, layout::ScrollOffsets const* offsets)
{
    ElementScroll at;
    if (layout::is_scroll_container(box)) {
        layout::ScrollOffset const now = layout::scroll_of(box, offsets);
        at.x = now.x;
        at.y = now.y;
        at.range_x = box.scroll_range_x;
        at.range_y = box.scroll_range_y;
        at.least_x = box.scroll_least_x;
        at.least_y = box.scroll_least_y;
        bool const across = !box.control && !css::scrolls(box.style->overflow_x);
        bool const down = !box.control && !css::scrolls(box.style->overflow_y);
        if (across || down) {
            auto const [x, y] = reach_beyond(box);
            at.clipped_x = across ? x : 0.0f;
            at.clipped_y = down ? y : 0.0f;
        }
        return at;
    }
    at.scrolls = false;
    std::tie(at.range_x, at.range_y) = reach_beyond(box);
    return at;
}

namespace {

// A run's advance over its first `count` characters as drawn, in its own
// faces: where its character `count` begins (RunGlyphs.h), a cluster's
// room shared out among its characters. In the built-in face alone, a
// count times one advance and the spacing, exact as layout's widths are.
float run_prefix(layout::TextRun const& run, std::size_t count)
{
    std::u32string_view const prefix = std::u32string_view(run.text).substr(0, std::min(count, run.text.size()));
    float const size = run.style ? run.style->font_size : 16;
    if (run.fonts && run.style && !run.shaped && run.fonts->builtin_alone()) {
        float width = run.fonts->measure(prefix, size);
        if (run.style->letter_spacing != 0 || run.style->word_spacing != 0) {
            float extra = run.style->letter_spacing * static_cast<float>(prefix.size());
            for (char32_t const c : prefix) {
                if (run.style->word_spacing != 0 && text::is_word_separator(c))
                    extra += run.style->word_spacing;
            }
            width += extra;
        }
        return width;
    }
    if (run.fonts && run.style)
        return layout::run_character_stops(run)[prefix.size()];
    return static_cast<float>(prefix.size()) * size * 0.6f;
}

void collect_text_boxes(layout::Fragment const& fragment, dom::Node const& text, std::uint32_t from, std::uint32_t to,
    std::vector<LayoutBox>& out, css::PlaneTransform const* through = nullptr)
{
    std::optional<css::PlaneTransform> const own = joined(fragment, through);
    if (own)
        through = &*own;
    for (layout::TextRun const& run : fragment.runs) {
        if (run.source != &text || run.text.empty())
            continue;
        std::uint32_t const length = static_cast<std::uint32_t>(run.text.size());
        std::uint32_t const start = std::max(from, run.source_from);
        std::uint32_t const end = std::min(to, run.source_from + length);
        // A collapsed range touching the run is a caret's place in it.
        bool const caret = from == to && from >= run.source_from && from <= run.source_from + length;
        if (start >= end && !caret)
            continue;
        std::uint32_t a = (caret ? from : start) - run.source_from;
        std::uint32_t b = (caret ? from : end) - run.source_from;
        if (run.source_reversed) {
            std::uint32_t const drawn_a = length - b;
            b = length - a;
            a = drawn_a;
        }
        float const size = run.style ? run.style->font_size : 16;
        float ascent = size * 0.8f;
        float descent = size * 0.2f;
        if (run.fonts) {
            text::FaceMetrics const metrics = run.fonts->primary().metrics(size);
            ascent = metrics.ascent;
            descent = metrics.descent;
        }
        float const left = run.x + run_prefix(run, a);
        float const right = run.x + run_prefix(run, b);
        LayoutBox box;
        box.x = left;
        box.y = run.baseline_y - ascent;
        box.width = right - left;
        box.height = ascent + descent;
        if (through) {
            Seen seen;
            seen.take(box.x, box.y, box.width, box.height, through);
            if (seen.any)
                box.seen = std::array<float, 4> { seen.left, seen.top, seen.right - seen.left, seen.bottom - seen.top };
        } else if (run.source_reversed && !out.empty() && !out.back().seen && out.back().y == box.y && out.back().height == box.height
            && std::abs(box.x + box.width - out.back().x) < 0.02f && box.width > 0) {
            // Right-to-left text is laid a word at a time; one stretch of it
            // is one box all the same.
            out.back().width += out.back().x - box.x;
            out.back().x = box.x;
            continue;
        }
        out.push_back(box);
    }
    // Skipped contents are still laid out for a script that measures them
    // (css-contain-2 §4.1).
    for (auto const* list : { &fragment.children, &fragment.skipped }) {
        for (layout::Fragment const& child : *list)
            collect_text_boxes(child, text, from, to, out, through);
    }
}

std::uint32_t code_points_before(std::string const& utf8, std::uint32_t units)
{
    std::uint32_t seen = 0;
    std::uint32_t points = 0;
    for (std::size_t i = 0; i < utf8.size() && seen < units; ++i) {
        auto const byte = static_cast<unsigned char>(utf8[i]);
        if ((byte & 0xC0) == 0x80)
            continue;
        seen += byte >= 0xF0 ? 2 : 1;
        ++points;
    }
    return points;
}

}

std::vector<LayoutBox> find_text_boxes(layout::Fragment const& root, dom::Node const& text, std::uint32_t from, std::uint32_t to)
{
    std::vector<LayoutBox> boxes;
    if (!text.is_text())
        return boxes;
    std::string const& data = static_cast<dom::Text const&>(text).data;
    // A start in the middle of a surrogate pair takes in its character.
    std::uint32_t first = code_points_before(data, from);
    if (from < to && first > 0 && code_points_before(data, from + 1) == first)
        --first;
    collect_text_boxes(root, text, first, code_points_before(data, to), boxes);
    return boxes;
}

// An element's box from its fragment, found with the width its padding
// percentages read and the transforms it is drawn through.
LayoutBox box_of_fragment(layout::Fragment const& root, dom::Element const& element, layout::Fragment const& found,
    float containing_width, std::optional<css::PlaneTransform> const& through)
{
    layout::Fragment const* const fragment = &found;
    LayoutBox box { fragment->x, fragment->y, fragment->width, fragment->height };
    box.anchored = fragment->anchor_result;
    // A box broken into pieces across columns (css-break-3): its border
    // box is the one around all of them, as CSSOM View takes the union
    // of the fragments' boxes.
    if (fragment->slice) {
        float left = box.x;
        float top = box.y;
        float right = box.x + box.width;
        float bottom = box.y + box.height;
        std::vector<std::array<float, 4>> pieces;
        std::function<void(layout::Fragment const&)> gather = [&](layout::Fragment const& at) {
            if (at.element == &element && !at.is_backdrop()) {
                pieces.push_back({ at.x, at.y, at.width, at.height });
                left = std::min(left, at.x);
                top = std::min(top, at.y);
                right = std::max(right, at.x + at.width);
                bottom = std::max(bottom, at.y + at.height);
            }
            for (layout::Fragment const& child : at.children)
                gather(child);
        };
        gather(root);
        box = LayoutBox { left, top, right - left, bottom - top };
        box.anchored = fragment->anchor_result;
        if (pieces.size() > 1) {
            box.pieces = std::move(pieces);
            // (Across the page in a vertical writing mode, where the
            // columns stack down it.)
            bool const across = fragment->slice->across;
            box.whole = across ? std::array<float, 2> { fragment->slice->whole_height, fragment->height }
                               : std::array<float, 2> { fragment->width, fragment->slice->whole_height };
        }
    }
    if (through) {
        Seen seen;
        seen.take(box.x, box.y, box.width, box.height, &*through);
        if (seen.any)
            box.seen = std::array<float, 4> { seen.left, seen.top, seen.right - seen.left, seen.bottom - seen.top };
    }
    if (css::ComputedStyle const* const style = fragment->style) {
        // Padding percentages are all of the containing block's width.
        box.padding_top = std::max(0.0f, length_px(style->padding_top, containing_width));
        box.padding_right = std::max(0.0f, length_px(style->padding_right, containing_width));
        box.padding_bottom = std::max(0.0f, length_px(style->padding_bottom, containing_width));
        box.padding_left = std::max(0.0f, length_px(style->padding_left, containing_width));
    }
    return box;
}

namespace {

// The boxes of an inline that wraps, one for each line it is on: its runs
// joined line by line. False when some of it is inside a box of its own (an
// inline-block, say), whose lines are not the inline's.
bool line_boxes(layout::Fragment const& fragment, Lineage const& lineage, bool annotation, std::vector<std::pair<std::uint32_t, LayoutBox>>& lines)
{
    for (layout::TextRun const& run : fragment.runs) {
        if (run.is_mark || run.element == nullptr || !lineage.holds(run.element))
            continue;
        if (run.line == 0)
            return false;
        float const size = run.style ? run.style->font_size : 16.0f;
        LayoutBox const at { run.x, run.baseline_y - size * 0.8f, run.width, size * 1.2f };
        auto const line = std::ranges::find(lines, run.line, &std::pair<std::uint32_t, LayoutBox>::first);
        if (line == lines.end()) {
            lines.emplace_back(run.line, at);
            continue;
        }
        LayoutBox& box = line->second;
        float const right = std::max(box.x + box.width, at.x + at.width);
        float const bottom = std::max(box.y + box.height, at.y + at.height);
        box.x = std::min(box.x, at.x);
        box.y = std::min(box.y, at.y);
        box.width = right - box.x;
        box.height = bottom - box.y;
    }
    for (auto const* list : { &fragment.children, &fragment.skipped }) {
        for (layout::Fragment const& child : *list) {
            if (child.element != nullptr && !lineage.is_above(child.element)) {
                if (lineage.holds(child.element) && !annotates(child, annotation))
                    return false;
                continue;
            }
            if (!line_boxes(child, lineage, annotation, lines))
                return false;
        }
    }
    return true;
}

}

std::optional<LayoutBox> find_element_box(layout::Fragment const& root, dom::Element const& element,
    css::StyleMap const& styles)
{
    // Its generated boxes and text are drawn as its parent's, but carry it
    // as their element: they are not its box.
    auto const own_style = styles.find(&element);
    if (own_style != styles.end() && own_style->second.display == css::Display::Contents)
        return std::nullopt;
    bool const annotation = own_style != styles.end()
        && (own_style->second.ruby_role == css::RubyRole::Text || own_style->second.ruby_role == css::RubyRole::TextContainer);
    Lineage const lineage(element);
    auto const find = [&](bool whole) -> std::optional<LayoutBox> {
        float containing_width = root.width;
        std::optional<css::PlaneTransform> through;
        if (root.element == &element)
            through = joined(root, nullptr);
        layout::Fragment const* const fragment = root.element == &element
            ? &root
            : find_fragment_within(root, element, root.width, root.width, root.width, containing_width, through, whole ? nullptr : &lineage);
        if (fragment != nullptr && root.element != &element && root.transform) {
            css::PlaneTransform const own = root.transform->about(static_cast<double>(root.x), static_cast<double>(root.y));
            through = through ? own * *through : own;
        }
        if (fragment != nullptr)
            return box_of_fragment(root, element, *fragment, containing_width, through);
        LayoutBox box;
        bool found = false;
        Seen seen;
        bool transformed = false;
        if (whole)
            union_runs(root, element, annotation, box, found, seen, transformed);
        else
            union_runs_along(root, lineage, annotation, root.element == &element, box, found, seen, transformed);
        if (found) {
            if (transformed && seen.any)
                box.seen = std::array<float, 4> { seen.left, seen.top, seen.right - seen.left, seen.bottom - seen.top };
            std::vector<std::pair<std::uint32_t, LayoutBox>> lines;
            if (!transformed && root.element != &element && line_boxes(root, lineage, annotation, lines) && lines.size() > 1) {
                for (auto const& [line, at] : lines)
                    box.pieces.push_back({ at.x, at.y, at.width, at.height });
            }
            return box;
        }
        return std::nullopt;
    };
    std::optional<LayoutBox> const box = find(false);
    // SASHFOLD_CHECK_LAYOUT: the walk down the element's line against the
    // walk of the whole tree.
    static bool const checked = [] { char const* const value = std::getenv("SASHFOLD_CHECK_LAYOUT"); return value && *value && *value != '0'; }();
    if (checked) {
        std::optional<LayoutBox> const whole = find(true);
        auto const far = [](float a, float b) { return std::fabs(a - b) > 0.01f; };
        bool const differs = static_cast<bool>(box) != static_cast<bool>(whole)
            || (box
                && (far(box->x, whole->x) || far(box->y, whole->y) || far(box->width, whole->width) || far(box->height, whole->height)
                    || static_cast<bool>(box->seen) != static_cast<bool>(whole->seen)));
        if (differs)
            std::cerr << "box check: " + element.local_name() + " found along its line differs from the whole walk\n";
    }
    return box;
}

std::unordered_map<dom::Element const*, LayoutBox> find_element_boxes(layout::Fragment const& root,
    std::span<dom::Element const* const> elements, css::StyleMap const& styles)
{
    std::unordered_map<dom::Element const*, LayoutBox> boxes;
    struct Found {
        layout::Fragment const* fragment = nullptr;
        float containing_width = 0;
        std::optional<css::PlaneTransform> through;
    };
    std::unordered_map<dom::Element const*, Found> wanted;
    for (dom::Element const* element : elements) {
        auto const it = styles.find(element);
        if (it != styles.end() && it->second.display == css::Display::Contents)
            continue;
        wanted.emplace(element, Found {});
    }
    if (wanted.empty())
        return boxes;
    // One walk, as find_fragment_within makes one per element: the widths a
    // child's padding percentages read, and the transforms of the boxes it
    // is in, outermost first.
    std::size_t left = wanted.size();
    float const viewport = root.width;
    std::function<void(layout::Fragment const&, float, float, std::optional<css::PlaneTransform> const&)> walk
        = [&](layout::Fragment const& fragment, float in_flow, float positioned, std::optional<css::PlaneTransform> const& around) {
              for (std::span<layout::Fragment const> const list : { std::span<layout::Fragment const>(fragment.children),
                       std::span<layout::Fragment const>(fragment.skipped) })
                  for (layout::Fragment const& child : list) {
                      if (left == 0)
                          return;
                      css::ComputedStyle const* const style = child.style;
                      float cb = in_flow;
                      if (style != nullptr && style->position == css::Position::Absolute)
                          cb = positioned;
                      else if (style != nullptr && style->position == css::Position::Fixed)
                          cb = viewport;
                      if (child.element && !child.is_backdrop()) {
                          if (auto const it = wanted.find(child.element); it != wanted.end() && !it->second.fragment) {
                              std::optional<css::PlaneTransform> own = joined(child, nullptr);
                              if (around)
                                  own = own ? *around * *own : *around;
                              it->second = Found { &child, cb, own };
                              --left;
                          }
                      }
                      float inner_flow = in_flow;
                      float inner_positioned = positioned;
                      if (style != nullptr) {
                          float const borders = style->border_left.width + style->border_right.width;
                          float const padding = length_px(style->padding_left, cb) + length_px(style->padding_right, cb);
                          inner_flow = std::max(0.0f, child.width - borders - padding);
                          if (style->position != css::Position::Static)
                              inner_positioned = std::max(0.0f, child.width - borders);
                      }
                      std::optional<css::PlaneTransform> inner = around;
                      if (child.transform) {
                          css::PlaneTransform const own = child.transform->about(static_cast<double>(child.x), static_cast<double>(child.y));
                          inner = inner ? *inner * own : own;
                      }
                      walk(child, inner_flow, inner_positioned, inner);
                  }
          };
    std::optional<css::PlaneTransform> around;
    if (root.transform)
        around = root.transform->about(static_cast<double>(root.x), static_cast<double>(root.y));
    walk(root, root.width, root.width, around);
    for (auto const& [element, found] : wanted) {
        // The root, a box broken across columns, and one with no box of its
        // own (an inline's runs) are found the one way.
        if (!found.fragment || found.fragment->slice || root.element == element) {
            if (std::optional<LayoutBox> const box = find_element_box(root, *element, styles))
                boxes.emplace(element, *box);
            continue;
        }
        boxes.emplace(element, box_of_fragment(root, *element, *found.fragment, found.containing_width, found.through));
    }
    // SASHFOLD_CHECK_LAYOUT: each box found in the one walk against the box
    // found alone.
    static bool const checked = [] { char const* const value = std::getenv("SASHFOLD_CHECK_LAYOUT"); return value && *value && *value != '0'; }();
    if (checked) {
        auto const far = [](float a, float b) { return std::fabs(a - b) > 0.01f; };
        for (dom::Element const* element : elements) {
            std::optional<LayoutBox> const alone = find_element_box(root, *element, styles);
            auto const together = boxes.find(element);
            bool const differs = static_cast<bool>(alone) != (together != boxes.end())
                || (alone
                    && (far(alone->x, together->second.x) || far(alone->y, together->second.y) || far(alone->width, together->second.width)
                        || far(alone->height, together->second.height) || static_cast<bool>(alone->seen) != static_cast<bool>(together->second.seen)
                        || (alone->seen && (far((*alone->seen)[0], (*together->second.seen)[0]) || far((*alone->seen)[1], (*together->second.seen)[1])))
                        || far(alone->padding_left, together->second.padding_left)));
            if (differs)
                std::cerr << "box check: " + element->local_name() + " found together differs from alone\n";
        }
    }
    return boxes;
}

std::optional<LayoutBox> find_generated_box(layout::Fragment const& root, dom::Element const& element,
    css::StyleMap const& styles, std::string_view pseudo)
{
    int const which = pseudo == "before" ? 1 : pseudo == "after" ? 2 : pseudo == "backdrop" ? 3 : 0;
    auto const it = styles.find(&element);
    if (which == 0 || it == styles.end() || !it->second.generated)
        return std::nullopt;
    std::optional<css::GeneratedBox> const& generated = which == 1 ? it->second.generated->before
        : which == 2                                               ? it->second.generated->after
                                                                   : it->second.generated->backdrop;
    if (!generated || generated->style.display == css::Display::Inline || generated->style.display == css::Display::Contents)
        return std::nullopt;
    css::ComputedStyle const* const wanted = &generated->style;
    std::function<layout::Fragment const*(layout::Fragment const&)> const find = [&](layout::Fragment const& at) -> layout::Fragment const* {
        // (One placed by an anchor may be drawn with a style of its own.)
        if (at.element == &element && (at.style == wanted || (at.anchor_result && at.anchor_box == which)))
            return &at;
        for (layout::Fragment const& child : at.children) {
            if (layout::Fragment const* const found = find(child))
                return found;
        }
        return nullptr;
    };
    layout::Fragment const* const fragment = find(root);
    if (!fragment)
        return std::nullopt;
    LayoutBox box { fragment->x, fragment->y, fragment->width, fragment->height };
    box.anchored = fragment->anchor_result;
    return box;
}

LayoutOracle::LayoutOracle(dom::Document& document, net::Url const& base, css::SheetFetcher fetch, css::MediaContext media,
    css::SheetFetcher font_fetch)
    : m_document(&document)
    , m_base(base)
    , m_fetch(std::move(fetch))
    , m_font_fetch(std::move(font_fetch))
    , m_media(media)
    , m_fonts_on_demand([this](net::Url const& url, std::string_view nonce) -> std::optional<css::FetchedSheet> {
        css::SheetFetcher const& fetch_font = m_font_fetch ? m_font_fetch : m_fetch;
        return fetch_font ? fetch_font(url, nonce) : std::nullopt;
    })
{
}

void LayoutOracle::retarget(dom::Document& document, net::Url const& base)
{
    m_document = &document;
    m_base = base;
    m_computed = false;
    m_layout_cache.clear();
    m_style_set.reset();
    m_sheet_signature.clear();
    m_sheets_heard.clear();
    m_styles.clear();
    m_style_record = {};
    m_layout = {};
}

void LayoutOracle::set_viewport(float width, float height)
{
    if (width == m_media.width && height == m_media.height)
        return;
    m_media.width = width;
    m_media.height = height;
    // Media queries may answer otherwise now: the sheets are compiled again.
    m_computed = false;
    m_layout_cache.clear();
    m_style_set.reset();
}

void LayoutOracle::install(HostHooks& hooks)
{
    hooks.layout_box = [this](dom::Element const& element) { return box(element); };
    hooks.text_boxes = [this](dom::Node const& text, std::uint32_t from, std::uint32_t to) { return text_boxes(text, from, to); };
    hooks.computed_style = [this](dom::Element const& element) { return style(element); };
    hooks.computed_pseudo_style = [this](dom::Element const& element, std::string_view pseudo) { return pseudo_style(element, pseudo); };
    hooks.layout_pseudo_box = [this](dom::Element const& element, std::string_view pseudo) { return pseudo_box(element, pseudo); };
    hooks.element_from_point = [this](float x, float y) { return element_at(x, y); };
    hooks.caret_from_point = [this](float x, float y) { return caret_at(x, y); };
    hooks.with_fonts = [this](std::function<void()> const& use) { with_fonts(use); };
    hooks.element_scroll = [this](dom::Element const& element) { return element_scroll(element); };
    hooks.scroll_element = [this](dom::Element const& element, float x, float y) { scroll_element(element, x, y); };
    hooks.follows_page = [this](dom::Element const& element) {
        ensure();
        return layout::follows_page(m_layout.root, element);
    };
    // The document's own scroll. A frame's document asks through its page's
    // hooks and is not scrolled from here.
    hooks.scroll_position = [this](dom::Document const& document) {
        if (&document != m_document)
            return std::pair<int, int> { 0, 0 };
        layout::ScrollOffset const at = page_scroll();
        return std::pair<int, int> { static_cast<int>(std::lround(at.x)), static_cast<int>(std::lround(at.y)) };
    };
    hooks.scroll_to = [this](dom::Document const& document, int x, int y) {
        if (&document == m_document)
            scroll_page(static_cast<float>(x), static_cast<float>(y));
    };
    hooks.snap_container = [this](dom::Document const& document, dom::Element const* scroller) -> std::optional<layout::SnapContainer> {
        if (&document != m_document)
            return std::nullopt;
        ensure();
        return layout::snap_container(m_layout, scroller, m_media.width, m_media.height, m_page_applied, m_scrolls);
    };
    hooks.snapping_scrollers = [this](dom::Document const& document) {
        if (&document != m_document)
            return std::vector<dom::Element const*> {};
        ensure();
        return layout::snapping_scrollers(m_layout);
    };
}

namespace {

// What the stylesheets are: the elements that carry them and what they
// say, so that a script change elsewhere in the tree does not recompile
// every sheet (the shell keeps the same signature for its tabs).
std::string sheet_signature(dom::Node const& node)
{
    std::string signature;
    if (node.is_element()) {
        auto const& element = static_cast<dom::Element const&>(node);
        if (element.is_html("style") || element.is_svg("style")) {
            signature += "s" + std::to_string(reinterpret_cast<std::uintptr_t>(&element)) + ":";
            for (dom::Node const* child : element.children()) {
                // By what it says, not how long it is: a text of the same
                // length may say something else.
                if (child->is_text())
                    signature += std::to_string(css::sheet_text_mark(static_cast<dom::Text const*>(child)->data)) + ",";
            }
            // Its type and media say whether it applies at all.
            for (char const* const name : { "type", "media" }) {
                if (dom::Attr const* attribute = element.find_attribute(name))
                    signature += std::string(name) + "=" + attribute->value + ";";
            }
        } else if (element.is_html("link")) {
            signature += "l" + std::to_string(reinterpret_cast<std::uintptr_t>(&element)) + ":";
            if (dom::Attr const* href = element.find_attribute("href"))
                signature += href->value;
            if (dom::Attr const* rel = element.find_attribute("rel"))
                signature += rel->value;
            if (dom::Attr const* media = element.find_attribute("media"))
                signature += media->value;
            if (dom::Attr const* type = element.find_attribute("type"))
                signature += "|" + type->value;
            signature += ";";
        }
    }
    for (dom::Node const* child : node.children())
        signature += sheet_signature(*child);
    return signature;
}

// SASHFOLD_TRACE_FRAMES: why a script's measurement restyled the whole
// document, and when it parsed the page's sheets again.
bool frames_traced()
{
    static bool const traced = [] { char const* const asked = std::getenv("SASHFOLD_TRACE_FRAMES"); return asked && *asked && *asked != '0'; }();
    return traced;
}

} // namespace

void LayoutOracle::ensure()
{
    std::uint64_t const mutations = m_realm ? m_realm->mutation_count() : 0;
    if (m_computed && mutations == m_mutations && !m_scroll_stale)
        return;
    // Only animations moved styles since the last answer: what they changed
    // may be paint's alone, which the boxes as laid out take.
    std::uint64_t const style_mutations = m_realm ? m_realm->style_mutation_count() : 0;
    bool const styles_alone = m_computed && style_mutations >= m_style_mutations
        && mutations - m_mutations == style_mutations - m_style_mutations;
    sheets_up_to_date();
    // A frame's document is laid out in its own fonts, and the page's are put
    // back: the process has one set at a time, and it is the page's between
    // layouts.
    std::vector<text::FontManager::PageFace> page_faces;
    if (m_keep_page_fonts)
        page_faces = text::FontManager::instance().page_faces();
    text::FontManager::instance().set_page_fonts(m_fonts);
    struct FontsBack {
        bool wanted;
        std::vector<text::FontManager::PageFace>& faces;
        ~FontsBack()
        {
            if (wanted)
                text::FontManager::instance().restore_page_faces(std::move(faces));
        }
    } const fonts_back { m_keep_page_fonts, page_faces };
    // Only what changed since the last answer is computed again; layout
    // stays whole.
    css::RestyleOutcome const outcome = css::update_styles(*m_document, *m_style_set, m_styles, m_style_record);
    if (outcome.whole && frames_traced())
        std::cerr << "measure restyle: whole, " + std::to_string(outcome.computed) + " elements: " + std::string(outcome.reason) + "\n";
    // What the restyle changed no longer stands in the boxes kept: a box is
    // made from more of a style than what moves it (an inline box only where
    // there is something of it to paint, a run of its own for a
    // ::first-letter's color).
    if (outcome.whole || outcome.boxes_reset)
        m_layout_cache.clear();
    else
        m_layout_cache.drop(outcome.changed);
    if (styles_alone && !m_scroll_stale && !outcome.whole && !outcome.layout && !m_style_set->reads_anchors()
        && layout::restyle_in_place(m_layout, outcome.repainted, m_styles, nullptr)) {
        m_mutations = mutations;
        m_style_mutations = style_mutations;
        return;
    }
    // The objects and embeds as the realm has decided them, so that a script
    // measuring an object's fallback, or an embed that represents nothing,
    // measures what is drawn.
    layout::EmbeddedStates const embedded = m_realm ? embedded_states(*m_realm) : layout::EmbeddedStates {};
    // Where the scripts have scrolled things to: what an anchored box that
    // follows a scroller is tried against.
    layout::LaidOutScrolls const scrolled { &m_scrolls, m_page_scroll };
    m_scroll_stale = false;
    m_layout = layout::layout_document(*m_document, m_styles, m_media.width, nullptr, nullptr, m_media.height, 1,
        m_realm ? &embedded : nullptr, nullptr, &m_layout_cache, &scrolled);
    // Container queries answered against the boxes the layout made.
    layout::settle_containers(*m_style_set, m_layout, [&] {
        css::RestyleOutcome const settled = css::update_styles(*m_document, *m_style_set, m_styles, m_style_record);
        if (settled.whole || settled.boxes_reset)
            m_layout_cache.clear();
        else
            m_layout_cache.drop(settled.changed);
        m_layout = layout::layout_document(*m_document, m_styles, m_media.width, nullptr, nullptr, m_media.height, 1,
            m_realm ? &embedded : nullptr, nullptr, &m_layout_cache, &scrolled);
    });
    m_computed = true;
    m_mutations = mutations;
    m_style_mutations = style_mutations;
    // A fresh layout stands at the top of the page, and every box in it at
    // the start of its contents.
    m_page_applied = {};
    m_scrolls_applied.clear();
    if (!m_scrolls.empty()) {
        layout::apply_scroll(m_layout.root, m_scrolls, m_scrolls_applied);
        layout::apply_page_scroll(m_layout, m_media.width, m_media.height, m_page_applied, m_page_applied, &m_scrolls_applied);
    }
    settle_page_scroll();
}

bool LayoutOracle::announce_sheets()
{
    m_sheets_announced = false;
    sheets_up_to_date();
    return m_sheets_announced;
}

void LayoutOracle::settle_page_scroll()
{
    float const reach = m_layout.viewport_overflow_y == css::Overflow::Clip
        ? 0.0f
        : std::max(0.0f, m_layout.page_height - m_media.height);
    layout::ScrollOffset const want { std::clamp(m_page_scroll.x, m_layout.page_least_x, m_layout.page_range_x),
        std::clamp(m_page_scroll.y, 0.0f, reach) };
    if (want.x == m_page_applied.x && want.y == m_page_applied.y)
        return;
    layout::apply_page_scroll(m_layout, m_media.width, m_media.height, want, m_page_applied, &m_scrolls_applied);
}

layout::ScrollOffset LayoutOracle::page_scroll()
{
    ensure();
    return m_page_applied;
}

void LayoutOracle::scroll_page(float x, float y)
{
    ensure();
    layout::ScrollOffset const before = m_page_applied;
    m_page_scroll = { x, y };
    settle_page_scroll();
    // What the page could not reach is not kept for a later, longer page.
    m_page_scroll = m_page_applied;
    bool const moved = m_page_applied.x != before.x || m_page_applied.y != before.y;
    if (moved && m_layout.scroll_placed.page)
        m_scroll_stale = true;
    if (moved && m_realm != nullptr)
        m_realm->scrolled(nullptr);
}

void LayoutOracle::with_fonts(std::function<void()> const& use)
{
    sheets_up_to_date();
    std::vector<text::FontManager::PageFace> page_faces;
    if (m_keep_page_fonts)
        page_faces = text::FontManager::instance().page_faces();
    text::FontManager::instance().set_page_fonts(m_fonts);
    struct FontsBack {
        bool wanted;
        std::vector<text::FontManager::PageFace>& faces;
        ~FontsBack()
        {
            if (wanted)
                text::FontManager::instance().restore_page_faces(std::move(faces));
        }
    } const fonts_back { m_keep_page_fonts, page_faces };
    use();
}

void LayoutOracle::sheets_up_to_date()
{
    // The sheets are parsed and compiled again only when the elements
    // carrying them changed; every mutation still cascades and lays out.
    std::string signature = sheet_signature(*m_document) + css::scripted_sheets_signature(*m_document);
    if (!m_style_set || signature != m_sheet_signature) {
        if (frames_traced())
            std::cerr << std::string("measure sheets: ") + (m_style_set ? "changed" : "first") + ", parsed again\n";
        css::InlineSheetCheck check;
        if (m_policy) {
            check = [this](dom::Element const& style, std::string_view text) {
                dom::Attr const* const nonce = style.find_attribute("nonce");
                return !m_policy->inline_refusal(net::InlineKind::Style, nonce ? nonce->value : std::string(), text);
            };
        }
        std::vector<css::LinkSheetOutcome> heard;
        std::vector<css::SheetSource> const sheets = css::collect_stylesheets(*m_document, &m_base, m_fetch, m_media, check, &heard);
        // Each stylesheet link's and style element's load or error event,
        // once for each sheet it is heard of with.
        if (m_realm) {
            std::unordered_map<dom::Element const*, std::string> now;
            for (css::LinkSheetOutcome& one : heard) {
                auto const before = m_sheets_heard.find(one.element);
                if (before == m_sheets_heard.end() || before->second != one.url) {
                    m_realm->resource_settled(*one.element, one.loaded);
                    m_sheets_announced = true;
                }
                now.emplace(one.element, std::move(one.url));
            }
            m_sheets_heard = std::move(now);
        }
        // The page's own fonts answer its measurements, as they do the
        // render: a test that measures text in Ahem and then sets a width
        // from it must measure in Ahem.
        m_fonts = m_fonts_on_demand.collect(sheets, m_media);
        net::Url const named_against = html::document_base_url(*m_document, m_base);
        m_style_set.emplace(sheets, m_media, &named_against);
        if (m_policy) {
            m_style_set->set_style_attribute_check([this](dom::Element const&, std::string_view text) {
                return !m_policy->inline_refusal(net::InlineKind::StyleAttribute, {}, text);
            });
        }
        m_sheet_signature = std::move(signature);
    }
}

std::optional<LayoutBox> LayoutOracle::box(dom::Element const& element)
{
    ensure();
    return find_element_box(m_layout.root, element, m_styles);
}

std::vector<LayoutBox> LayoutOracle::text_boxes(dom::Node const& text, std::uint32_t from, std::uint32_t to)
{
    ensure();
    return find_text_boxes(m_layout.root, text, from, to);
}

css::ComputedStyle const* LayoutOracle::style(dom::Element const& element)
{
    ensure();
    auto const it = m_styles.find(&element);
    return it == m_styles.end() ? nullptr : &it->second;
}

std::optional<LayoutBox> LayoutOracle::pseudo_box(dom::Element const& element, std::string_view pseudo)
{
    ensure();
    return find_generated_box(m_layout.root, element, m_styles, pseudo);
}

std::optional<css::ComputedStyle> LayoutOracle::pseudo_style(dom::Element const& element, std::string_view pseudo)
{
    ensure();
    if (!m_style_set)
        return std::nullopt;
    return css::resolve_pseudo_style(element, *m_style_set, m_styles, pseudo);
}

std::optional<ElementScroll> LayoutOracle::element_scroll(dom::Element const& element)
{
    ensure();
    layout::Fragment const* const fragment = find_fragment(m_layout.root, element);
    if (fragment == nullptr)
        return std::nullopt;
    return scroll_of_box(*fragment, &m_scrolls);
}

void LayoutOracle::scroll_element(dom::Element const& element, float x, float y)
{
    std::optional<ElementScroll> const at = element_scroll(element);
    if (!at || !at->scrolls)
        return;
    layout::ScrollOffset const want { std::clamp(x, at->least_x, at->range_x), std::clamp(y, at->least_y, at->range_y) };
    if (want.x == at->x && want.y == at->y)
        return;
    m_scrolls[&element] = want;
    layout::apply_scroll(m_layout.root, m_scrolls, m_scrolls_applied);
    layout::apply_page_scroll(m_layout, m_media.width, m_media.height, m_page_applied, m_page_applied, &m_scrolls_applied);
    // A box placed by how far this one is scrolled is placed again.
    std::vector<dom::Element const*> const& placed_by = m_layout.scroll_placed.scrollers;
    if (std::find(placed_by.begin(), placed_by.end(), &element) != placed_by.end())
        m_scroll_stale = true;
    if (m_realm != nullptr)
        m_realm->scrolled(&element);
}

namespace {

void gather_runs(layout::Fragment const& fragment, std::vector<layout::TextRun const*>& out)
{
    for (layout::TextRun const& run : fragment.runs)
        out.push_back(&run);
    for (layout::Fragment const& child : fragment.children)
        gather_runs(child, out);
}

}

std::optional<std::pair<dom::Node*, std::uint32_t>> LayoutOracle::caret_at(float x, float y, dom::Node const* within)
{
    ensure();
    return find_caret(m_layout.root, x + m_page_applied.x, y + m_page_applied.y, within);
}

std::optional<std::pair<dom::Node*, std::uint32_t>> find_caret(layout::Fragment const& root, float x, float y, dom::Node const* within)
{
    std::vector<layout::TextRun const*> all;
    gather_runs(root, all);
    layout::TextRun const* hit = nullptr;
    std::size_t hit_offset = 0;
    layout::TextRun const* same_line = nullptr;
    float same_line_distance = 0;
    layout::TextRun const* above = nullptr;
    float above_bottom = 0;
    layout::TextRun const* first = nullptr;
    for (layout::TextRun const* candidate : all) {
        layout::TextRun const& run = *candidate;
        if (run.text.empty() || !run.source || !run.source->is_text() || !run.style || run.style->inert)
            continue;
        if (within) {
            bool inside = false;
            for (dom::Node const* at = run.source; at && !inside; at = at->parent())
                inside = at == within;
            if (!inside)
                continue;
        }
        if (!first)
            first = &run;
        float const size = run.style->font_size;
        text::FaceMetrics const metrics = run.fonts ? run.fonts->primary().metrics(size) : text::FaceMetrics { size * 0.8f, size * 0.2f, 0 };
        float const top = run.baseline_y - metrics.ascent;
        float const bottom = run.baseline_y + metrics.descent;
        if (y >= top && y < bottom) {
            if (x >= run.x && x < run.x + run.width) {
                hit = &run;
                float best = std::fabs(run.x - x);
                for (std::size_t i = 1; i <= run.text.size(); ++i) {
                    float const distance = std::fabs(run.x + run_prefix(run, i) - x);
                    if (distance < best) {
                        best = distance;
                        hit_offset = i;
                    }
                }
                break;
            }
            float const distance = x < run.x ? run.x - x : x - (run.x + run.width);
            if (!same_line || distance < same_line_distance) {
                same_line = &run;
                same_line_distance = distance;
            }
        } else if (bottom <= y && (!above || bottom >= above_bottom)) {
            above = &run;
            above_bottom = bottom;
        }
    }
    if (!hit && same_line) {
        hit = same_line;
        hit_offset = x < same_line->x ? 0 : same_line->text.size();
    }
    if (!hit && above) {
        hit = above;
        hit_offset = above->text.size();
    }
    if (!hit && first) {
        hit = first;
        hit_offset = 0;
    }
    if (!hit)
        return std::nullopt;
    // The run's character as a place in its node: code points to the
    // node's UTF-16 code units.
    std::uint32_t const length = static_cast<std::uint32_t>(hit->text.size());
    std::uint32_t const within_run = std::min<std::uint32_t>(static_cast<std::uint32_t>(hit_offset), length);
    std::uint32_t const point = hit->source_reversed ? hit->source_from + (length - within_run) : hit->source_from + within_run;
    std::string const& data = static_cast<dom::Text const&>(*hit->source).data;
    std::uint32_t seen = 0;
    std::uint32_t units = 0;
    for (std::size_t i = 0; i < data.size() && seen < point; ++i) {
        auto const byte = static_cast<unsigned char>(data[i]);
        if ((byte & 0xC0) == 0x80)
            continue;
        units += byte >= 0xF0 ? 2 : 1;
        ++seen;
    }
    return std::pair<dom::Node*, std::uint32_t> { const_cast<dom::Node*>(hit->source), units };
}

dom::Element const* LayoutOracle::element_at(float x, float y)
{
    ensure();
    // (The point is the viewport's; the boxes stand on the page.)
    std::optional<paint::PointHit> const hit = paint::hit_test(m_layout.root, x + m_page_applied.x, y + m_page_applied.y, [this](dom::Element const& element) -> css::ComputedStyle const* {
        auto const it = m_styles.find(&element);
        return it == m_styles.end() ? nullptr : &it->second;
    });
    if (hit)
        return hit->element;
    // The page behind a modal dialog is out of reach but for its root, which
    // hears what is pressed there.
    if (m_document != nullptr && m_document->blocking() != nullptr) {
        for (dom::Node const* const child : m_document->children()) {
            if (child->is_element())
                return static_cast<dom::Element const*>(child);
        }
    }
    return nullptr;
}

}
