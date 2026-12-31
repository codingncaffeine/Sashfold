#include "css/StyleResolver.h"

#include "css/Animation.h"

#include "css/Parser.h"
#include "css/ShapeOutside.h"
#include "css/AnchorStyle.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

// Two computed styles compared field by field, deeply: what a shared list
// holds rather than which object holds it, since a style computed twice
// holds equal lists in different objects. Custom properties compare by the
// values an element sees, whatever base they are stored over.

namespace sashfold::css {

namespace {

bool same(float a, float b) { return a == b || (a != a && b != b); }
bool same(int a, int b) { return a == b; }
bool same(long long a, long long b) { return a == b; }
bool same(bool a, bool b) { return a == b; }
bool same(std::string const& a, std::string const& b) { return a == b; }
bool same(ListStyleType const& a, ListStyleType const& b) { return a == b; }
bool same(Color const& a, Color const& b) { return a == b; }
bool same(TextEdge const& a, TextEdge const& b) { return a == b; }
bool same(AlignmentWord const& a, AlignmentWord const& b) { return a == b; }
bool same(InitialLetter const& a, InitialLetter const& b) { return a == b; }
bool same(ComputedStyle::ContainIntrinsic const& a, ComputedStyle::ContainIntrinsic const& b) { return a == b; }
bool same(GridLanesDirection const& a, GridLanesDirection const& b) { return a == b; }
bool same(SvgGeometry const& a, SvgGeometry const& b) { return a == b; }
bool same(ComputedStyle::ColorScheme const& a, ComputedStyle::ColorScheme const& b) { return a == b; }

template<typename Enum>
    requires std::is_enum_v<Enum>
bool same(Enum a, Enum b)
{
    return a == b;
}

// Declared ahead of the templates over lists and pointers, which find
// their element's comparison when they are defined.
bool same(GridTrackList::Track const& a, GridTrackList::Track const& b);
bool same(GridAreas::Area const& a, GridAreas::Area const& b);
bool same(GradientStop const& a, GradientStop const& b);
bool same(BackgroundImage const& a, BackgroundImage const& b);
bool same(BackgroundRepeatPair const& a, BackgroundRepeatPair const& b);
bool same(BackgroundPosition const& a, BackgroundPosition const& b);
bool same(BackgroundSize const& a, BackgroundSize const& b);
bool same(CounterOp const& a, CounterOp const& b);
bool same(Shadow const& a, Shadow const& b) { return a == b; }
bool same(ScrollStyle const& a, ScrollStyle const& b) { return a == b; }
bool same(OverflowStyle const& a, OverflowStyle const& b) { return a == b; }
bool same(BlockEllipsis const& a, BlockEllipsis const& b) { return a == b; }
bool same(EmphasisMark const& a, EmphasisMark const& b) { return a == b; }
bool same(DecorationInset const& a, DecorationInset const& b) { return a == b; }
bool same(AnchorStyle const& a, AnchorStyle const& b);
bool same(DecorationLength const& a, DecorationLength const& b) { return a == b; }
bool same(Decoration const& a, Decoration const& b) { return a == b; }
bool same(FontFeature const& a, FontFeature const& b) { return a == b; }
bool same(text::AxisSetting const& a, text::AxisSetting const& b) { return a == b; }
bool same(FontVariant const& a, FontVariant const& b) { return a == b; }
bool same(FilterFunction const& a, FilterFunction const& b) { return a == b; }
bool same(Transforms const& a, Transforms const& b) { return a == b; }
bool same(ClipPath const& a, ClipPath const& b);
bool same(ObjectViewBox const& a, ObjectViewBox const& b) { return a == b; }
bool same(ComputedStyle::ImageResolution const& a, ComputedStyle::ImageResolution const& b) { return a == b; }
bool same(Masks const& a, Masks const& b);
bool same(ShapeOutside const& a, ShapeOutside const& b);
bool same(ContentItem const& a, ContentItem const& b);
bool same(ComponentValue const& a, ComponentValue const& b);
bool same(GeneratedBox const& a, GeneratedBox const& b);
bool same(GridTrackList const& a, GridTrackList const& b);
bool same(GridAreas const& a, GridAreas const& b);
bool same(Gradient const& a, Gradient const& b);
bool same(BorderImage const& a, BorderImage const& b);
bool same(Content const& a, Content const& b);
bool same(CustomProperties const& a, CustomProperties const& b);
bool same(AnimationLists const& a, AnimationLists const& b) { return a == b; }
bool same(TimelineStyle const& a, TimelineStyle const& b) { return a == b; }
bool same(TransitionLists const& a, TransitionLists const& b) { return a == b; }
bool same(GeneratedContent const& a, GeneratedContent const& b);
bool same(ComputedStyle const& a, ComputedStyle const& b);
template<typename A, typename B>
bool same(std::pair<A, B> const& a, std::pair<A, B> const& b);

bool same(LengthPercent const& a, LengthPercent const& b)
{
    return a.kind == b.kind && same(a.value, b.value) && same(a.percent, b.percent) && a.expression == b.expression;
}

bool same(FlowTolerance const& a, FlowTolerance const& b) { return a.kind == b.kind && same(a.length, b.length); }

bool same(AspectRatio const& a, AspectRatio const& b) { return a.with_auto == b.with_auto && same(a.ratio, b.ratio); }
bool same(LineHeight const& a, LineHeight const& b) { return a.kind == b.kind && same(a.value, b.value); }
bool same(VerticalAlign const& a, VerticalAlign const& b)
{
    return a.alignment == b.alignment && a.shift == b.shift && a.source == b.source && same(a.offset, b.offset);
}

bool same(BorderSide const& a, BorderSide const& b)
{
    return same(a.width, b.width) && a.style == b.style && a.color == b.color && a.current_color == b.current_color;
}

bool same(ComputedStyle::Outline const& a, ComputedStyle::Outline const& b)
{
    return same(a.width, b.width) && a.style == b.style && a.automatic == b.automatic && a.color == b.color
        && a.current_color == b.current_color && same(a.offset, b.offset);
}

bool same(CornerRadius const& a, CornerRadius const& b) { return same(a.x, b.x) && same(a.y, b.y); }

bool same(ClipPath const& a, ClipPath const& b)
{
    if (a.shape != b.shape || a.box != b.box || a.center_given != b.center_given || a.even_odd != b.even_odd || a.path != b.path || a.points.size() != b.points.size())
        return false;
    for (std::size_t i = 0; i < 4; ++i) {
        if (!same(a.inset[i], b.inset[i]))
            return false;
    }
    for (std::size_t i = 0; i < 8; ++i) {
        if (!same(a.radii[i], b.radii[i]))
            return false;
    }
    for (std::size_t i = 0; i < a.points.size(); ++i) {
        if (!same(a.points[i].first, b.points[i].first) || !same(a.points[i].second, b.points[i].second))
            return false;
    }
    return a.radius_x.kind == b.radius_x.kind && same(a.radius_x.length, b.radius_x.length) && a.radius_y.kind == b.radius_y.kind
        && same(a.radius_y.length, b.radius_y.length) && same(a.center_x, b.center_x) && same(a.center_y, b.center_y);
}

bool same(SvgPaint const& a, SvgPaint const& b)
{
    return a.kind == b.kind && a.color == b.color && a.reference == b.reference && a.has_fallback == b.has_fallback;
}

bool same(GridLine const& a, GridLine const& b) { return a.kind == b.kind && a.number == b.number && a.name == b.name; }

bool same(TrackBreadth const& a, TrackBreadth const& b)
{
    return a.kind == b.kind && same(a.length, b.length) && same(a.fr, b.fr);
}

template<typename T>
bool same(std::optional<T> const& a, std::optional<T> const& b)
{
    if (a.has_value() != b.has_value())
        return false;
    return !a || same(*a, *b);
}

bool same(TrackSize const& a, TrackSize const& b)
{
    return same(a.min, b.min) && same(a.max, b.max) && same(a.fit_content, b.fit_content);
}

template<typename T>
bool same(std::vector<T> const& a, std::vector<T> const& b)
{
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (!same(a[i], b[i]))
            return false;
    }
    return true;
}

template<typename A, typename B>
bool same(std::pair<A, B> const& a, std::pair<A, B> const& b)
{
    return same(a.first, b.first) && same(a.second, b.second);
}

bool same(GridTrackList::Track const& a, GridTrackList::Track const& b)
{
    return same(a.names, b.names) && same(a.size, b.size);
}

bool same(GridTrackList const& a, GridTrackList const& b)
{
    return same(a.tracks, b.tracks) && same(a.trailing_names, b.trailing_names) && a.auto_repeat == b.auto_repeat
        && a.auto_repeat_at == b.auto_repeat_at && same(a.auto_repeat_leading_names, b.auto_repeat_leading_names)
        && same(a.auto_repeat_tracks, b.auto_repeat_tracks)
        && same(a.auto_repeat_trailing_names, b.auto_repeat_trailing_names) && a.subgrid == b.subgrid
        && same(a.subgrid_names, b.subgrid_names) && a.subgrid_fill_at == b.subgrid_fill_at
        && same(a.subgrid_fill_names, b.subgrid_fill_names);
}

bool same(GridAreas::Area const& a, GridAreas::Area const& b)
{
    return a.name == b.name && a.row_start == b.row_start && a.row_end == b.row_end
        && a.column_start == b.column_start && a.column_end == b.column_end;
}

bool same(GridAreas const& a, GridAreas const& b)
{
    return same(a.areas, b.areas) && a.rows == b.rows && a.columns == b.columns;
}

bool same(GradientStop const& a, GradientStop const& b)
{
    return a.color == b.color && a.hint == b.hint && a.wide == b.wide && same(a.position, b.position);
}

bool same(Gradient const& a, Gradient const& b)
{
    return a.kind == b.kind && a.repeating == b.repeating && same(a.angle, b.angle) && a.corner == b.corner
        && a.shape == b.shape && a.extent == b.extent && same(a.radius_x, b.radius_x) && same(a.radius_y, b.radius_y)
        && a.interpolation_space == b.interpolation_space && a.hue_interpolation == b.hue_interpolation && same(a.center_x, b.center_x)
        && same(a.center_y, b.center_y) && same(a.stops, b.stops);
}

template<typename T>
bool same(std::shared_ptr<T const> const& a, std::shared_ptr<T const> const& b);

bool same(BackgroundImage const& a, BackgroundImage const& b)
{
    // (What an image-set() or a cross-fade() was written with is compared by which object holds it.)
    return a.url == b.url && same(a.resolution, b.resolution) && same(a.gradient, b.gradient) && a.flat == b.flat && a.set == b.set
        && a.fade == b.fade;
}
bool same(BorderImage const& a, BorderImage const& b)
{
    auto const sides = [](std::array<BorderImage::Measure, 4> const& x, std::array<BorderImage::Measure, 4> const& y) {
        for (std::size_t i = 0; i < 4; ++i) {
            if (x[i].kind != y[i].kind || !same(x[i].number, y[i].number) || !same(x[i].length, y[i].length))
                return false;
        }
        return true;
    };
    return same(a.source, b.source) && sides(a.slice, b.slice) && a.fill == b.fill && sides(a.width, b.width) && sides(a.outset, b.outset)
        && a.repeat_x == b.repeat_x && a.repeat_y == b.repeat_y;
}
bool same(BackgroundRepeatPair const& a, BackgroundRepeatPair const& b) { return a.x == b.x && a.y == b.y; }
bool same(BackgroundPosition const& a, BackgroundPosition const& b) { return same(a.x, b.x) && same(a.y, b.y); }

bool same(BackgroundSize const& a, BackgroundSize const& b)
{
    return a.kind == b.kind && same(a.width, b.width) && same(a.height, b.height);
}

bool same(CounterOp const& a, CounterOp const& b) { return a == b; }

bool same(ShapeOutside const& a, ShapeOutside const& b)
{
    return same(a.shape, b.shape) && same(a.image, b.image) && same(a.margin, b.margin) && same(a.threshold, b.threshold);
}

bool same(Masks const& a, Masks const& b)
{
    return same(a.images, b.images) && same(a.modes, b.modes) && same(a.repeats, b.repeats)
        && same(a.positions, b.positions) && same(a.sizes, b.sizes) && same(a.origins, b.origins)
        && same(a.clips, b.clips) && same(a.composites, b.composites);
}

bool same(ContentItem const& a, ContentItem const& b)
{
    return a.kind == b.kind && a.text == b.text && a.fallback == b.fallback && a.style == b.style;
}

bool same(Content const& a, Content const& b)
{
    return a.kind == b.kind && same(a.items, b.items) && a.alt.has_value() == b.alt.has_value() && (!a.alt || same(*a.alt, *b.alt));
}

bool same(ComponentValue const& a, ComponentValue const& b);

bool same(Token const& a, Token const& b)
{
    return a.type == b.type && a.value == b.value && a.delim == b.delim && a.numeric_value == b.numeric_value
        && a.numeric_type == b.numeric_type && a.has_sign == b.has_sign && a.unit == b.unit
        && a.hash_type == b.hash_type && a.range_start == b.range_start && a.range_end == b.range_end;
}

bool same(ComponentValue const& a, ComponentValue const& b)
{
    if (a.value.index() != b.value.index())
        return false;
    if (a.is_token())
        return same(a.token(), b.token());
    if (a.is_function())
        return a.function().name == b.function().name && same(a.function().values, b.function().values);
    return a.block().open == b.block().open && same(a.block().values, b.block().values);
}

// The entries an element sees: the base's, each replaced by an entry of the
// same name over it, the invalid ones hiding theirs. Both lists are sorted.
std::vector<CustomProperty const*> visible_entries(CustomProperties const& set)
{
    std::vector<CustomProperty const*> seen;
    std::vector<CustomProperties::Entry> const empty;
    std::vector<CustomProperties::Entry> const& under = set.base ? set.base->entries : empty;
    std::size_t i = 0;
    std::size_t j = 0;
    while (i < set.entries.size() || j < under.size()) {
        CustomProperty const* pick = nullptr;
        if (j >= under.size() || (i < set.entries.size() && set.entries[i]->name <= under[j]->name)) {
            if (j < under.size() && set.entries[i]->name == under[j]->name)
                ++j;
            pick = set.entries[i++].get();
        } else {
            pick = under[j++].get();
        }
        if (pick->valid)
            seen.push_back(pick);
    }
    return seen;
}

bool same(CustomProperties const& a, CustomProperties const& b)
{
    std::vector<CustomProperty const*> const left = visible_entries(a);
    std::vector<CustomProperty const*> const right = visible_entries(b);
    if (left.size() != right.size())
        return false;
    for (std::size_t i = 0; i < left.size(); ++i) {
        if (left[i] == right[i])
            continue;
        if (left[i]->name != right[i]->name || !same(left[i]->value, right[i]->value))
            return false;
    }
    return true;
}

bool same(GeneratedBox const& a, GeneratedBox const& b)
{
    return a.text == b.text && a.alt == b.alt && !first_style_difference(a.style, b.style);
}

bool same(GeneratedContent const& a, GeneratedContent const& b)
{
    return same(a.before, b.before) && same(a.after, b.after) && same(a.marker, b.marker) && same(a.backdrop, b.backdrop);
}

bool same(ChosenColor const& a, ChosenColor const& b) { return a == b; }

bool same(ComputedStyle const& a, ComputedStyle const& b) { return !first_style_difference(a, b); }

template<typename T>
bool same(std::shared_ptr<T const> const& a, std::shared_ptr<T const> const& b);

bool same(AnchorStyle const& a, AnchorStyle const& b)
{
    if (!(a == b))
        return false;
    for (std::size_t i = 0; i < a.tries.size(); ++i) {
        if (!same(a.tries[i], b.tries[i]))
            return false;
    }
    return true;
}

template<typename T>
bool same(std::shared_ptr<T const> const& a, std::shared_ptr<T const> const& b)
{
    if (a == b)
        return true;
    if (!a || !b)
        return false;
    return same(*a, *b);
}

}

bool same_custom_properties(CustomProperties const& a, CustomProperties const& b) { return same(a, b); }

std::optional<std::string_view> first_style_difference(ComputedStyle const& a, ComputedStyle const& b)
{
    return first_style_difference_beyond(a, b, {});
}

std::optional<std::string_view> first_style_difference_beyond(
    ComputedStyle const& a, ComputedStyle const& b, std::span<std::string_view const> allowed)
{
    std::optional<std::string_view> found;
    // The values are compared first and the name looked up only for a pair
    // that differs: nearly every field of two styles of one element is the
    // same, and the list of allowed names is long.
    auto const field = [&found, allowed](std::string_view name, auto const& left, auto const& right) {
        if (found || same(left, right))
            return;
        if (std::find(allowed.begin(), allowed.end(), name) == allowed.end())
            found = name;
    };
    field("display", a.display, b.display);
    field("width", a.width, b.width);
    field("height", a.height, b.height);
    field("min_width", a.min_width, b.min_width);
    field("max_width", a.max_width, b.max_width);
    field("min_height", a.min_height, b.min_height);
    field("max_height", a.max_height, b.max_height);
    field("box_sizing", a.box_sizing, b.box_sizing);
    field("aspect_ratio", a.aspect_ratio, b.aspect_ratio);
    field("object_fit", a.object_fit, b.object_fit);
    field("object_position_x", a.object_position_x, b.object_position_x);
    field("object_position_y", a.object_position_y, b.object_position_y);
    field("object_view_box", a.object_view_box, b.object_view_box);
    field("image_rendering", a.image_rendering, b.image_rendering);
    field("image_orientation_none", a.image_orientation_none, b.image_orientation_none);
    field("image_resolution", a.image_resolution, b.image_resolution);
    field("margin_top", a.margin_top, b.margin_top);
    field("margin_right", a.margin_right, b.margin_right);
    field("margin_bottom", a.margin_bottom, b.margin_bottom);
    field("margin_left", a.margin_left, b.margin_left);
    field("padding_top", a.padding_top, b.padding_top);
    field("padding_right", a.padding_right, b.padding_right);
    field("padding_bottom", a.padding_bottom, b.padding_bottom);
    field("padding_left", a.padding_left, b.padding_left);
    field("border_top", a.border_top, b.border_top);
    field("border_right", a.border_right, b.border_right);
    field("border_bottom", a.border_bottom, b.border_bottom);
    field("border_left", a.border_left, b.border_left);
    field("outline", a.outline, b.outline);
    field("box_shadow", a.box_shadow, b.box_shadow);
    field("border_top_left_radius", a.border_top_left_radius, b.border_top_left_radius);
    field("border_top_right_radius", a.border_top_right_radius, b.border_top_right_radius);
    field("border_bottom_right_radius", a.border_bottom_right_radius, b.border_bottom_right_radius);
    field("border_bottom_left_radius", a.border_bottom_left_radius, b.border_bottom_left_radius);
    field("floating", a.floating, b.floating);
    field("clear", a.clear, b.clear);
    field("overflow", a.overflow, b.overflow);
    field("overflow_x", a.overflow_x, b.overflow_x);
    field("overflow_y", a.overflow_y, b.overflow_y);
    field("overflow_applies", a.overflow_applies, b.overflow_applies);
    field("viewport_overflow_x", a.viewport_overflow_x, b.viewport_overflow_x);
    field("viewport_overflow_y", a.viewport_overflow_y, b.viewport_overflow_y);
    field("border_collapse", a.border_collapse, b.border_collapse);
    field("border_spacing_horizontal", a.border_spacing_horizontal, b.border_spacing_horizontal);
    field("border_spacing_vertical", a.border_spacing_vertical, b.border_spacing_vertical);
    field("caption_side", a.caption_side, b.caption_side);
    field("empty_cells", a.empty_cells, b.empty_cells);
    field("table_layout", a.table_layout, b.table_layout);
    field("position", a.position, b.position);
    field("top", a.top, b.top);
    field("right", a.right, b.right);
    field("bottom", a.bottom, b.bottom);
    field("left", a.left, b.left);
    field("z_index", a.z_index, b.z_index);
    field("blockified", a.blockified, b.blockified);
    field("appearance", a.appearance, b.appearance);
    field("author_decorated", a.author_decorated, b.author_decorated);
    field("author_border", a.author_border, b.author_border);
    field("author_background", a.author_background, b.author_background);
    field("visibility", a.visibility, b.visibility);
    field("opacity", a.opacity, b.opacity);
    field("pointer_events", a.pointer_events, b.pointer_events);
    field("pointer_events_keyword", a.pointer_events_keyword, b.pointer_events_keyword);
    field("cursor", a.cursor, b.cursor);
    field("user_select", a.user_select, b.user_select);
    field("user_select_used", a.user_select_used, b.user_select_used);
    field("inert", a.inert, b.inert);
    field("transforms", a.transforms, b.transforms);
    field("isolate", a.isolate, b.isolate);
    field("mix_blend", a.mix_blend, b.mix_blend);
    field("perspective", a.perspective, b.perspective);
    field("contain", static_cast<int>(a.contain), static_cast<int>(b.contain));
    field("container_type", static_cast<int>(a.container_type), static_cast<int>(b.container_type));
    field("contain_intrinsic_width", a.contain_intrinsic_width, b.contain_intrinsic_width);
    field("contain_intrinsic_height", a.contain_intrinsic_height, b.contain_intrinsic_height);
    field("content_visibility", a.content_visibility, b.content_visibility);
    field("container_names", a.container_names, b.container_names);
    field("will_change", a.will_change, b.will_change);
    field("filter", a.filter, b.filter);
    field("backdrop_filter", a.backdrop_filter, b.backdrop_filter);
    field("clip_path", a.clip_path, b.clip_path);
    field("mask", a.mask, b.mask);
    field("scroll", a.scroll, b.scroll);
    field("shape_outside", a.shape_outside, b.shape_outside);
    field("anchor", a.anchor, b.anchor);
    field("timelines", a.timelines, b.timelines);
    field("overflowing", a.overflowing, b.overflowing);
    field("block_ellipsis", a.block_ellipsis, b.block_ellipsis);
    field("flex_direction", a.flex_direction, b.flex_direction);
    field("webkit_box", a.webkit_box, b.webkit_box);
    field("webkit_box_vertical", a.webkit_box_vertical, b.webkit_box_vertical);
    field("column_width", a.column_width, b.column_width);
    field("column_count", a.column_count, b.column_count);
    field("column_rule", a.column_rule, b.column_rule);
    field("orphans", a.orphans, b.orphans);
    field("widows", a.widows, b.widows);
    field("color_scheme", a.color_scheme, b.color_scheme);
    field("dark_scheme", a.dark_scheme, b.dark_scheme);
    field("break_before", static_cast<int>(a.break_before), static_cast<int>(b.break_before));
    field("break_after", static_cast<int>(a.break_after), static_cast<int>(b.break_after));
    field("break_inside", static_cast<int>(a.break_inside), static_cast<int>(b.break_inside));
    field("column_fill", static_cast<int>(a.column_fill), static_cast<int>(b.column_fill));
    field("column_span_all", a.column_span_all, b.column_span_all);
    field("box_decoration_clone", a.box_decoration_clone, b.box_decoration_clone);
    field("flex_wrap", a.flex_wrap, b.flex_wrap);
    field("justify_content", a.justify_content, b.justify_content);
    field("align_items", a.align_items, b.align_items);
    field("align_self", a.align_self, b.align_self);
    field("align_content", a.align_content, b.align_content);
    field("justify_items", a.justify_items, b.justify_items);
    field("justify_self", a.justify_self, b.justify_self);
    field("justify_content_word", a.justify_content_word, b.justify_content_word);
    field("align_content_word", a.align_content_word, b.align_content_word);
    field("align_items_word", a.align_items_word, b.align_items_word);
    field("justify_items_word", a.justify_items_word, b.justify_items_word);
    field("align_self_word", a.align_self_word, b.align_self_word);
    field("justify_self_word", a.justify_self_word, b.justify_self_word);
    field("flex_grow", a.flex_grow, b.flex_grow);
    field("flex_shrink", a.flex_shrink, b.flex_shrink);
    field("flex_basis", a.flex_basis, b.flex_basis);
    field("row_gap", a.row_gap, b.row_gap);
    field("column_gap", a.column_gap, b.column_gap);
    field("row_gap_normal", a.row_gap_normal, b.row_gap_normal);
    field("column_gap_normal", a.column_gap_normal, b.column_gap_normal);
    field("order", a.order, b.order);
    field("grid_template_columns", a.grid_template_columns, b.grid_template_columns);
    field("grid_template_rows", a.grid_template_rows, b.grid_template_rows);
    field("grid_template_areas", a.grid_template_areas, b.grid_template_areas);
    field("grid_auto_columns", a.grid_auto_columns, b.grid_auto_columns);
    field("grid_auto_rows", a.grid_auto_rows, b.grid_auto_rows);
    field("grid_auto_flow", a.grid_auto_flow, b.grid_auto_flow);
    field("grid_lanes", a.grid_lanes, b.grid_lanes);
    field("grid_lanes_direction", a.grid_lanes_direction, b.grid_lanes_direction);
    field("grid_lanes_dense", a.grid_lanes_dense, b.grid_lanes_dense);
    field("flow_tolerance", a.flow_tolerance, b.flow_tolerance);
    field("grid_row_start", a.grid_row_start, b.grid_row_start);
    field("grid_row_end", a.grid_row_end, b.grid_row_end);
    field("grid_column_start", a.grid_column_start, b.grid_column_start);
    field("grid_column_end", a.grid_column_end, b.grid_column_end);
    field("color", a.color, b.color);
    field("background_color", a.background_color, b.background_color);
    field("background_color_current", a.background_color_current, b.background_color_current);
    field("background_images", a.background_images, b.background_images);
    field("background_repeats", a.background_repeats, b.background_repeats);
    field("background_positions", a.background_positions, b.background_positions);
    field("background_sizes", a.background_sizes, b.background_sizes);
    field("background_origins", a.background_origins, b.background_origins);
    field("background_clips", a.background_clips, b.background_clips);
    field("background_blends", a.background_blends, b.background_blends);
    field("background_attachments", a.background_attachments, b.background_attachments);
    field("border_image", a.border_image, b.border_image);
    field("font_size", a.font_size, b.font_size);
    field("font_weight", a.font_weight, b.font_weight);
    field("font_stretch", a.font_stretch, b.font_stretch);
    field("font_style", a.font_style, b.font_style);
    field("font_family", a.font_family, b.font_family);
    field("line_height", a.line_height, b.line_height);
    field("vertical_align", a.vertical_align, b.vertical_align);
    field("dominant_baseline", a.dominant_baseline, b.dominant_baseline);
    field("initial_letter", a.initial_letter, b.initial_letter);
    field("direction", a.direction, b.direction);
    field("writing_mode", a.writing_mode, b.writing_mode);
    field("text_orientation", a.text_orientation, b.text_orientation);
    field("unicode_bidi", a.unicode_bidi, b.unicode_bidi);
    field("text_align", a.text_align, b.text_align);
    field("text_align_blocks", a.text_align_blocks, b.text_align_blocks);
    field("text_align_last", a.text_align_last, b.text_align_last);
    field("text_justify", a.text_justify, b.text_justify);
    field("white_space", a.white_space, b.white_space);
    field("text_wrap_style", a.text_wrap_style, b.text_wrap_style);
    field("text_box_trim", a.text_box_trim, b.text_box_trim);
    field("text_box_edge", a.text_box_edge, b.text_box_edge);
    field("line_fit_edge", a.line_fit_edge, b.line_fit_edge);
    field("accent_color", a.accent_color, b.accent_color);
    field("caret_color", a.caret_color, b.caret_color);
    field("caret_text_color", a.caret_text_color, b.caret_text_color);
    field("text_fill_color", a.text_fill_color, b.text_fill_color);
    field("text_stroke_color", a.text_stroke_color, b.text_stroke_color);
    field("text_stroke_width", a.text_stroke_width, b.text_stroke_width);
    field("word_break", a.word_break, b.word_break);
    field("hyphens", a.hyphens, b.hyphens);
    field("hyphenate_character", a.hyphenate_character, b.hyphenate_character);
    field("line_break", a.line_break, b.line_break);
    field("overflow_wrap", a.overflow_wrap, b.overflow_wrap);
    field("font_kerning", a.font_kerning, b.font_kerning);
    field("font_synthesis_weight", a.font_synthesis_weight, b.font_synthesis_weight);
    field("font_synthesis_style", a.font_synthesis_style, b.font_synthesis_style);
    field("font_synthesis_small_caps", a.font_synthesis_small_caps, b.font_synthesis_small_caps);
    field("font_synthesis_position", a.font_synthesis_position, b.font_synthesis_position);
    field("font_feature_settings", a.font_feature_settings, b.font_feature_settings);
    field("font_variation_settings", a.font_variation_settings, b.font_variation_settings);
    field("font_variant", a.font_variant, b.font_variant);
    field("font_language_override", a.font_language_override, b.font_language_override);
    field("language", a.language, b.language);
    field("text_transform", a.text_transform, b.text_transform);
    field("text_shadow", a.text_shadow, b.text_shadow);
    field("list_style_type", a.list_style_type, b.list_style_type);
    field("list_style_position", a.list_style_position, b.list_style_position);
    field("list_style_image", a.list_style_image.has_value(), b.list_style_image.has_value());
    if (!found && a.list_style_image && b.list_style_image && !same(*a.list_style_image, *b.list_style_image))
        found = "list_style_image";
    field("list_item_value", a.list_item_value, b.list_item_value);
    field("text_decoration_line", static_cast<int>(a.text_decoration_line), static_cast<int>(b.text_decoration_line));
    field("text_decoration_style", a.text_decoration_style, b.text_decoration_style);
    field("text_decoration_color", a.text_decoration_color, b.text_decoration_color);
    field("text_decoration_current_color", a.text_decoration_current_color, b.text_decoration_current_color);
    field("text_decoration_thickness", a.text_decoration_thickness, b.text_decoration_thickness);
    field("text_underline_offset", a.text_underline_offset, b.text_underline_offset);
    field("text_underline_position", static_cast<int>(a.text_underline_position), static_cast<int>(b.text_underline_position));
    field("text_decoration_skip_ink", a.text_decoration_skip_ink, b.text_decoration_skip_ink);
    field("text_decoration_skip_spaces", static_cast<int>(a.text_decoration_skip_spaces), static_cast<int>(b.text_decoration_skip_spaces));
    field("text_decoration_inset", a.text_decoration_inset, b.text_decoration_inset);
    field("text_emphasis", a.text_emphasis, b.text_emphasis);
    field("text_emphasis_color", a.text_emphasis_color, b.text_emphasis_color);
    field("text_emphasis_position", static_cast<int>(a.text_emphasis_position), static_cast<int>(b.text_emphasis_position));
    field("ruby_role", a.ruby_role, b.ruby_role);
    field("ruby_align", a.ruby_align, b.ruby_align);
    field("ruby_merge", a.ruby_merge, b.ruby_merge);
    field("ruby_overhang", a.ruby_overhang, b.ruby_overhang);
    field("ruby_position", a.ruby_position, b.ruby_position);
    field("decorations", a.decorations, b.decorations);
    field("clip", a.clip.has_value(), b.clip.has_value());
    if (!found && a.clip && b.clip && !(*a.clip == *b.clip))
        found = "clip";
    field("raised_inline", a.raised_inline, b.raised_inline);
    field("letter_spacing", a.letter_spacing, b.letter_spacing);
    field("word_spacing", a.word_spacing, b.word_spacing);
    field("text_indent", a.text_indent, b.text_indent);
    field("content", a.content, b.content);
    field("quotes", a.quotes, b.quotes);
    field("generated", a.generated, b.generated);
    field("counter_reset", a.counter_reset, b.counter_reset);
    field("counter_increment", a.counter_increment, b.counter_increment);
    field("counter_set", a.counter_set, b.counter_set);
    field("first_letter", a.first_letter, b.first_letter);
    field("placeholder", a.placeholder, b.placeholder);
    field("control_track", a.control_track, b.control_track);
    field("control_fill", a.control_fill, b.control_fill);
    field("custom", a.custom, b.custom);
    field("animation", a.animation, b.animation);
    field("transition", a.transition, b.transition);
    field("undisplayed", a.undisplayed, b.undisplayed);
    field("inherits_explicitly", a.inherits_explicitly, b.inherits_explicitly);
    field("selector_features", a.selector_features, b.selector_features);
    field("fill", a.fill, b.fill);
    field("stroke", a.stroke, b.stroke);
    field("fill_opacity", a.fill_opacity, b.fill_opacity);
    field("stroke_opacity", a.stroke_opacity, b.stroke_opacity);
    field("stroke_width", a.stroke_width, b.stroke_width);
    field("fill_rule", a.fill_rule, b.fill_rule);
    field("stroke_linecap", a.stroke_linecap, b.stroke_linecap);
    field("stroke_linejoin", a.stroke_linejoin, b.stroke_linejoin);
    field("stroke_miterlimit", a.stroke_miterlimit, b.stroke_miterlimit);
    field("stroke_dasharray", a.stroke_dasharray, b.stroke_dasharray);
    field("stroke_dashoffset", a.stroke_dashoffset, b.stroke_dashoffset);
    field("stop_color", a.stop_color, b.stop_color);
    field("stop_opacity", a.stop_opacity, b.stop_opacity);
    field("clip_rule", a.clip_rule, b.clip_rule);
    field("color_interpolation", a.color_interpolation, b.color_interpolation);
    field("color_interpolation_filters", a.color_interpolation_filters, b.color_interpolation_filters);
    field("shape_rendering", a.shape_rendering, b.shape_rendering);
    field("text_rendering", a.text_rendering, b.text_rendering);
    field("text_anchor", a.text_anchor, b.text_anchor);
    field("paint_order", a.paint_order, b.paint_order);
    field("marker_start", a.marker_start, b.marker_start);
    field("marker_mid", a.marker_mid, b.marker_mid);
    field("marker_end", a.marker_end, b.marker_end);
    field("svg", a.svg, b.svg);
    return found;
}

}
