#include "css/Interpolation.h"

#include "svg/Svg.h"

#include "css/Parser.h"
#include "css/ShapeOutside.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <numeric>
#include <unordered_map>

namespace sashfold::css {

namespace {

using S = ComputedStyle;
using V = AnimatedValue;

// What a written value is held to: the range the property's grammar has
// (an easing may overshoot past either end), and whether it is a whole
// number.
enum Range : unsigned char {
    Any,
    NonNegative,
    Unit, // [0, 1]
    AtLeastOne,
    Weight, // [1, 1000]
};

}

struct AnimatableProperty {
    std::string_view name;
    bool inherited;
    V::Kind kind;
    Range range;
    bool integer;
    std::optional<V> (*read)(S const&);
    void (*write)(V const&, S&, unsigned&);
};

namespace {

double clamp_to(Range range, double value)
{
    switch (range) {
    case Any: return value;
    case NonNegative: return std::max(0.0, value);
    case Unit: return std::clamp(value, 0.0, 1.0);
    case AtLeastOne: return std::max(1.0, value);
    case Weight: return std::clamp(value, 1.0, 1000.0);
    }
    return value;
}

double round_half_up(double value) { return std::floor(value + 0.5); }

V number(double n)
{
    V value;
    value.kind = V::Kind::Number;
    value.number = n;
    return value;
}

std::optional<V> length(LengthPercent const& l)
{
    V value;
    value.kind = V::Kind::Length;
    switch (l.kind) {
    case LengthPercent::Kind::Px: value.px = static_cast<double>(l.value); return value;
    case LengthPercent::Kind::Percent: value.percent = static_cast<double>(l.value); return value;
    case LengthPercent::Kind::Calc:
        value.px = static_cast<double>(l.value);
        value.percent = static_cast<double>(l.percent);
        return value;
    case LengthPercent::Kind::Math:
        if (!expression_reads_anchor(l.expression))
            return std::nullopt;
        value.expression = l.expression;
        return value;
    default: return std::nullopt; // auto and the content sizes: discrete
    }
}

std::optional<std::uint32_t> expression_of(V const& v)
{
    if (v.expression != 0)
        return v.expression;
    return keep_expression({ LengthExpression::Op::Leaf, static_cast<float>(v.px), static_cast<float>(v.percent) });
}

// Two lengths, each so many times, added.
V mixed_lengths(V const& a, double of_a, V const& b, double of_b)
{
    V out;
    out.kind = V::Kind::Length;
    if (a.expression == 0 && b.expression == 0) {
        out.px = a.px * of_a + b.px * of_b;
        out.percent = a.percent * of_a + b.percent * of_b;
        return out;
    }
    std::optional<std::uint32_t> const left = expression_of(a);
    std::optional<std::uint32_t> const right = expression_of(b);
    std::optional<std::uint32_t> const sum
        = left && right ? mixed_expression(*left, static_cast<float>(of_a), *right, static_cast<float>(of_b)) : std::nullopt;
    if (!sum)
        return of_b < of_a ? a : b;
    out.expression = *sum;
    return out;
}

LengthPercent to_length(double px, double percent, Range range)
{
    // A length alone or a percentage alone is held to the range; a mix is
    // a calc() whose sign layout settles.
    if (percent == 0)
        px = clamp_to(range == Unit ? Any : range, px);
    if (px == 0)
        percent = clamp_to(range == Unit ? Any : range, percent);
    return LengthPercent::calc(static_cast<float>(px), static_cast<float>(percent));
}

LengthPercent to_length(V const& v, Range range)
{
    return v.expression != 0 ? LengthPercent::math(v.expression) : to_length(v.px, v.percent, range);
}

// A decoration's thickness or offset; the keywords are discrete.
std::optional<V> decoration_length(DecorationLength const& l)
{
    switch (l.kind) {
    case DecorationLength::Kind::Length: return length(LengthPercent::px(l.value));
    case DecorationLength::Kind::Percent: return length(LengthPercent::calc(l.plus, l.value));
    default: return std::nullopt;
    }
}

DecorationLength to_decoration_length(V const& v, Range range)
{
    LengthPercent const l = to_length(v.px, v.percent, range);
    if (l.kind == LengthPercent::Kind::Px)
        return { DecorationLength::Kind::Length, l.value, 0 };
    return { DecorationLength::Kind::Percent, l.kind == LengthPercent::Kind::Percent ? l.value : l.percent,
        l.kind == LengthPercent::Kind::Percent ? 0.0f : l.value };
}

std::optional<V> pair(LengthPercent const& x, LengthPercent const& y)
{
    std::optional<V> const a = length(x);
    std::optional<V> const b = length(y);
    if (!a || !b)
        return std::nullopt;
    V value;
    value.kind = V::Kind::Lengths;
    value.lengths = { { a->px, a->percent }, { b->px, b->percent } };
    value.percentages = (x.kind != LengthPercent::Kind::Px ? 1u : 0u) | (y.kind != LengthPercent::Kind::Px ? 2u : 0u);
    return value;
}

// One length of a list written back: a percentage where nothing but a
// percentage went into it.
LengthPercent listed_length(V const& v, std::size_t i, Range range)
{
    if (v.lengths[i].first == 0 && (v.percentages >> i & 1u) != 0)
        return LengthPercent::percent_of(static_cast<float>(clamp_to(range == Unit ? Any : range, v.lengths[i].second)));
    return to_length(v.lengths[i].first, v.lengths[i].second, range);
}

// An object-view-box as an animation sees it: its four lengths, and which
// function they are of; nullopt for none and for a rect() with an auto.
std::optional<V> view_box_value(std::shared_ptr<ObjectViewBox const> const& box)
{
    if (!box)
        return std::nullopt;
    V value;
    value.kind = V::Kind::Lengths;
    for (std::size_t i = 0; i < 4; ++i) {
        std::optional<V> const side = box->automatic[i] ? std::nullopt : length(box->values[i]);
        if (!side)
            return std::nullopt;
        value.lengths.emplace_back(side->px, side->percent);
        if (box->values[i].kind != LengthPercent::Kind::Px)
            value.percentages |= 1u << i;
    }
    value.numbers = { static_cast<double>(box->kind) };
    return value;
}

ObjectViewBox view_box_of(V const& v)
{
    ObjectViewBox box;
    box.kind = static_cast<ObjectViewBox::Kind>(static_cast<int>(v.numbers.empty() ? 0 : v.numbers[0]));
    for (std::size_t i = 0; i < 4 && i < v.lengths.size(); ++i)
        box.values[i] = listed_length(v, i, Any);
    return box;
}

std::optional<V> color(Color const& c)
{
    V value;
    value.kind = V::Kind::Color;
    value.r = c.r / 255.0;
    value.g = c.g / 255.0;
    value.b = c.b / 255.0;
    value.a = c.a / 255.0;
    return value;
}

Color to_color(V const& v)
{
    auto const channel = [](double c) {
        return static_cast<std::uint8_t>(std::lround(std::clamp(c, 0.0, 1.0) * 255.0));
    };
    return Color { channel(v.r), channel(v.g), channel(v.b), channel(v.a) };
}

// A basic shape as it animates; none and a box alone do not.
std::optional<V> shape_value(std::shared_ptr<ClipPath const> const& shape)
{
    if (!shape || shape->shape == ClipPath::Shape::Box)
        return std::nullopt;
    V value;
    value.kind = V::Kind::Shape;
    value.shape = shape;
    return value;
}

// A shadow list as it animates: currentcolor taken as the element's color.
std::optional<V> shadows_of(std::shared_ptr<Shadows const> const& list, Color current)
{
    V value;
    value.kind = V::Kind::ShadowList;
    if (!list)
        return value;
    for (Shadow const& shadow : *list) {
        Color const c = shadow.current_color ? current : shadow.color;
        value.shadows.push_back(AnimatedShadow { static_cast<double>(shadow.x), static_cast<double>(shadow.y),
            static_cast<double>(shadow.blur), static_cast<double>(shadow.spread), c.r / 255.0, c.g / 255.0,
            c.b / 255.0, c.a / 255.0, shadow.inset });
    }
    return value;
}

// A shadow list written back: blur held at zero and up, colors to the gamut.
void write_shadows(V const& v, std::shared_ptr<Shadows const>& to)
{
    if (v.shadows.empty()) {
        to.reset();
        return;
    }
    Shadows list;
    for (AnimatedShadow const& from : v.shadows) {
        Shadow shadow;
        shadow.x = static_cast<float>(from.x);
        shadow.y = static_cast<float>(from.y);
        shadow.blur = static_cast<float>(std::max(0.0, from.blur));
        shadow.spread = static_cast<float>(from.spread);
        V color_value;
        color_value.r = from.r;
        color_value.g = from.g;
        color_value.b = from.b;
        color_value.a = from.a;
        shadow.color = to_color(color_value);
        shadow.current_color = false;
        shadow.inset = from.inset;
        list.push_back(shadow);
    }
    to = std::make_shared<Shadows const>(std::move(list));
}

// A path as an animation sees it: every command made absolute (a relative
// one is where it lands), an arc's flags among its numbers.
V path_value(std::string const& data)
{
    V value;
    value.kind = V::Kind::Path;
    double x = 0, y = 0, start_x = 0, start_y = 0;
    for (svg::PathSegment const& segment : svg::path_segments(data)) {
        bool const relative = segment.command >= 'a' && segment.command <= 'z';
        char const command = relative ? static_cast<char>(segment.command - 32) : segment.command;
        int const arity = svg::path_command_arity(command);
        std::array<double, 7> numbers {};
        for (int i = 0; i < arity; ++i)
            numbers[static_cast<std::size_t>(i)] = static_cast<double>(segment.values[static_cast<std::size_t>(i)]);
        if (relative) {
            if (command == 'H') {
                numbers[0] += x;
            } else if (command == 'V') {
                numbers[0] += y;
            } else if (command == 'A') {
                numbers[5] += x;
                numbers[6] += y;
            } else {
                for (int i = 0; i + 1 < arity; i += 2) {
                    numbers[static_cast<std::size_t>(i)] += x;
                    numbers[static_cast<std::size_t>(i + 1)] += y;
                }
            }
        }
        if (command == 'H') {
            x = numbers[0];
        } else if (command == 'V') {
            y = numbers[0];
        } else if (command == 'Z') {
            x = start_x;
            y = start_y;
        } else {
            x = numbers[static_cast<std::size_t>(arity - 2)];
            y = numbers[static_cast<std::size_t>(arity - 1)];
            if (command == 'M') {
                start_x = x;
                start_y = y;
            }
        }
        value.commands += command;
        for (int i = 0; i < arity; ++i)
            value.numbers.push_back(numbers[static_cast<std::size_t>(i)]);
    }
    return value;
}

std::string path_text(V const& value)
{
    std::vector<svg::PathSegment> segments;
    std::size_t at = 0;
    for (char const command : value.commands) {
        svg::PathSegment segment;
        segment.command = command;
        int const arity = svg::path_command_arity(command);
        for (int i = 0; i < arity && at < value.numbers.size(); ++i, ++at) {
            double number = value.numbers[at];
            // An arc's flags are on or off: mixed, the nearer of the two.
            if (command == 'A' && (i == 3 || i == 4))
                number = number >= 0.5 ? 1 : 0;
            segment.values[static_cast<std::size_t>(i)] = static_cast<float>(number);
        }
        segments.push_back(segment);
    }
    return svg::path_segments_text(segments);
}

#define SVG_LENGTH(css, member, range)                                                                                \
    AnimatableProperty                                                                                                \
    {                                                                                                                 \
        css, false, V::Kind::Length, range, false, [](S const& s) { return length(s.svg_geometry().member); },       \
            [](V const& v, S& s, unsigned&) {                                                                         \
                SvgGeometry geometry = s.svg_geometry();                                                              \
                geometry.member = to_length(v.px, v.percent, range);                                                  \
                s.svg = std::make_shared<SvgGeometry const>(std::move(geometry));                                     \
            }                                                                                                         \
    }

#define LENGTH(css, member, range)                                                                                    \
    AnimatableProperty                                                                                                \
    {                                                                                                                 \
        css, false, V::Kind::Length, range, false, [](S const& s) { return length(s.member); },                      \
            [](V const& v, S& s, unsigned&) { s.member = to_length(v, range); }                                          \
    }

#define SCROLL_MARGIN(css, side)                                                                                      \
    AnimatableProperty                                                                                                \
    {                                                                                                                 \
        css, false, V::Kind::Length, Any, false,                                                                      \
            [](S const& s) { return length(LengthPercent::px(scroll_style_of(s).margin[side])); },                    \
            [](V const& v, S& s, unsigned&) {                                                                         \
                edit_scroll_style(s, [&](ScrollStyle& to) { to.margin[side] = static_cast<float>(v.px); });            \
            }                                                                                                         \
    }

#define SCROLL_PADDING(css, side)                                                                                     \
    AnimatableProperty                                                                                                \
    {                                                                                                                 \
        css, false, V::Kind::Length, NonNegative, false,                                                              \
            [](S const& s) { return length(scroll_style_of(s).padding[side]); },                                      \
            [](V const& v, S& s, unsigned&) {                                                                         \
                edit_scroll_style(s, [&](ScrollStyle& to) { to.padding[side] = to_length(v.px, v.percent, NonNegative); }); \
            }                                                                                                         \
    }

#define PX(css, inherited, member, range)                                                                             \
    AnimatableProperty                                                                                                \
    {                                                                                                                 \
        css, inherited, V::Kind::Length, range, false,                                                                \
            [](S const& s) -> std::optional<V> {                                                                      \
                V value;                                                                                              \
                value.kind = V::Kind::Length;                                                                         \
                value.px = static_cast<double>(s.member);                                                                                \
                return value;                                                                                         \
            },                                                                                                        \
            [](V const& v, S& s, unsigned&) { s.member = static_cast<float>(clamp_to(range, v.px)); }                  \
    }

#define NUMBER(css, inherited, member, range, integer)                                                                \
    AnimatableProperty                                                                                                \
    {                                                                                                                 \
        css, inherited, V::Kind::Number, range, integer,                                                              \
            [](S const& s) -> std::optional<V> { return number(static_cast<double>(s.member)); },                    \
            [](V const& v, S& s, unsigned&) {                                                                         \
                double const n = clamp_to(range, integer ? round_half_up(v.number) : v.number);                       \
                s.member = static_cast<decltype(s.member)>(n);                                                        \
            }                                                                                                         \
    }

#define COLOR(css, inherited, member)                                                                                 \
    AnimatableProperty                                                                                                \
    {                                                                                                                 \
        css, inherited, V::Kind::Color, Any, false, [](S const& s) { return color(s.member); },                       \
            [](V const& v, S& s, unsigned&) { s.member = to_color(v); }                                                \
    }

#define BORDER_COLOR(css, side, bit)                                                                                  \
    AnimatableProperty                                                                                                \
    {                                                                                                                 \
        css, false, V::Kind::Color, Any, false, [](S const& s) { return color(s.side.color); },                       \
            [](V const& v, S& s, unsigned& set) {                                                                     \
                s.side.color = to_color(v);                                                                           \
                s.side.current_color = false;                                                                         \
                set |= bit;                                                                                           \
            }                                                                                                         \
    }

#define RADIUS(css, member)                                                                                           \
    AnimatableProperty                                                                                                \
    {                                                                                                                 \
        css, false, V::Kind::Lengths, NonNegative, false, [](S const& s) { return pair(s.member.x, s.member.y); },     \
            [](V const& v, S& s, unsigned&) {                                                                         \
                if (v.lengths.size() != 2)                                                                            \
                    return;                                                                                           \
                s.member.x = to_length(v.lengths[0].first, v.lengths[0].second, NonNegative);                         \
                s.member.y = to_length(v.lengths[1].first, v.lengths[1].second, NonNegative);                         \
            }                                                                                                         \
    }

std::optional<V> svg_paint_color(SvgPaint const& paint)
{
    if (paint.kind != SvgPaint::Kind::Color)
        return std::nullopt;
    return color(paint.color);
}

void write_svg_paint(SvgPaint& paint, V const& v)
{
    paint = SvgPaint {};
    paint.kind = SvgPaint::Kind::Color;
    paint.color = to_color(v);
}

std::vector<AnimatableProperty> const& property_table()
{
    static std::vector<AnimatableProperty> const table = {
        // Box sizes and edges: <length-percentage> with keywords that do
        // not interpolate.
        LENGTH("width", width, NonNegative),
        LENGTH("height", height, NonNegative),
        LENGTH("min-width", min_width, NonNegative),
        LENGTH("min-height", min_height, NonNegative),
        LENGTH("max-width", max_width, NonNegative),
        LENGTH("max-height", max_height, NonNegative),
        LENGTH("margin-top", margin_top, Any),
        LENGTH("margin-right", margin_right, Any),
        LENGTH("margin-bottom", margin_bottom, Any),
        LENGTH("margin-left", margin_left, Any),
        LENGTH("padding-top", padding_top, NonNegative),
        LENGTH("padding-right", padding_right, NonNegative),
        LENGTH("padding-bottom", padding_bottom, NonNegative),
        LENGTH("padding-left", padding_left, NonNegative),
        LENGTH("top", top, Any),
        LENGTH("right", right, Any),
        LENGTH("bottom", bottom, Any),
        LENGTH("left", left, Any),
        LENGTH("flex-basis", flex_basis, NonNegative),
        // A gutter: `normal` is no length, and a change to or from it is a
        // step (css-align-3 §8.1).
        AnimatableProperty { "row-gap", false, V::Kind::Length, NonNegative, false,
            [](S const& s) -> std::optional<V> { return s.row_gap_normal ? std::nullopt : length(s.row_gap); },
            [](V const& v, S& s, unsigned&) {
                s.row_gap = to_length(v.px, v.percent, NonNegative);
                s.row_gap_normal = false;
            } },
        AnimatableProperty { "column-gap", false, V::Kind::Length, NonNegative, false,
            [](S const& s) -> std::optional<V> { return s.column_gap_normal ? std::nullopt : length(s.column_gap); },
            [](V const& v, S& s, unsigned&) {
                s.column_gap = to_length(v.px, v.percent, NonNegative);
                s.column_gap_normal = false;
            } },
        AnimatableProperty { "text-indent", true, V::Kind::Length, Any, false, [](S const& s) { return length(s.text_indent); },
            [](V const& v, S& s, unsigned&) { s.text_indent = to_length(v.px, v.percent, Any); } },
        // baseline-shift (css-inline-3 §4.2.3), which vertical-align is the
        // shorthand of: a length or percentage raises the box by that much,
        // and the keywords are discrete.
        AnimatableProperty { "baseline-shift", false, V::Kind::Length, Any, false,
            [](S const& s) -> std::optional<V> {
                if (s.vertical_align.shift != VerticalAlign::Shift::Length)
                    return std::nullopt;
                return length(s.vertical_align.offset);
            },
            [](V const& v, S& s, unsigned&) {
                s.vertical_align.shift = VerticalAlign::Shift::Length;
                s.vertical_align.offset = to_length(v.px, v.percent, Any);
            } },
        SVG_LENGTH("cx", cx, Any),
        SVG_LENGTH("cy", cy, Any),
        SVG_LENGTH("x", x, Any),
        SVG_LENGTH("y", y, Any),
        SVG_LENGTH("r", r, NonNegative),
        SVG_LENGTH("rx", rx, NonNegative),
        SVG_LENGTH("ry", ry, NonNegative),
        AnimatableProperty { "d", false, V::Kind::Path, Any, false,
            [](S const& s) -> std::optional<V> {
                if (!s.svg_geometry().d)
                    return std::nullopt;
                return path_value(*s.svg_geometry().d);
            },
            [](V const& v, S& s, unsigned&) {
                SvgGeometry geometry = s.svg_geometry();
                geometry.d = std::make_shared<std::string const>(path_text(v));
                s.svg = std::make_shared<SvgGeometry const>(std::move(geometry));
            } },
        AnimatableProperty { "stroke-width", true, V::Kind::Length, NonNegative, false,
            [](S const& s) { return length(s.stroke_width); },
            [](V const& v, S& s, unsigned&) { s.stroke_width = to_length(v.px, v.percent, NonNegative); } },
        // Lengths held as px.
        PX("font-size", true, font_size, NonNegative),
        PX("border-top-width", false, border_top.width, NonNegative),
        PX("border-right-width", false, border_right.width, NonNegative),
        PX("border-bottom-width", false, border_bottom.width, NonNegative),
        PX("border-left-width", false, border_left.width, NonNegative),
        PX("outline-width", false, outline.width, NonNegative),
        PX("outline-offset", false, outline.offset, Any),
        PX("column-rule-width", false, column_rule.width, NonNegative),
        AnimatableProperty { "column-width", false, V::Kind::Length, NonNegative, false,
            [](S const& s) -> std::optional<V> {
                if (!s.column_width)
                    return std::nullopt;
                V value;
                value.kind = V::Kind::Length;
                value.px = static_cast<double>(*s.column_width);
                return value;
            },
            [](V const& v, S& s, unsigned&) { s.column_width = static_cast<float>(std::max(0.0, v.px)); } },
        PX("letter-spacing", true, letter_spacing, Any),
        PX("word-spacing", true, word_spacing, Any),
        // Numbers.
        NUMBER("opacity", false, opacity, Unit, false),
        NUMBER("fill-opacity", true, fill_opacity, Unit, false),
        NUMBER("stroke-opacity", true, stroke_opacity, Unit, false),
        NUMBER("stop-opacity", false, stop_opacity, Unit, false),
        NUMBER("flex-grow", false, flex_grow, NonNegative, false),
        NUMBER("flex-shrink", false, flex_shrink, NonNegative, false),
        NUMBER("stroke-miterlimit", true, stroke_miterlimit, AtLeastOne, false),
        NUMBER("stroke-dashoffset", true, stroke_dashoffset, Any, false),
        NUMBER("font-weight", true, font_weight, Weight, true),
        NUMBER("font-stretch", true, font_stretch, NonNegative, true),
        NUMBER("order", false, order, Any, true),
        NUMBER("orphans", true, orphans, AtLeastOne, true),
        NUMBER("widows", true, widows, AtLeastOne, true),
        AnimatableProperty { "column-count", false, V::Kind::Number, AtLeastOne, true,
            [](S const& s) -> std::optional<V> {
                if (s.column_count <= 0)
                    return std::nullopt;
                return number(s.column_count);
            },
            [](V const& v, S& s, unsigned&) { s.column_count = std::max(1, static_cast<int>(round_half_up(v.number))); } },
        AnimatableProperty { "z-index", false, V::Kind::Number, Any, true,
            [](S const& s) -> std::optional<V> {
                if (!s.z_index)
                    return std::nullopt;
                return number(*s.z_index);
            },
            [](V const& v, S& s, unsigned&) { s.z_index = static_cast<int>(round_half_up(v.number)); } },
        // Colors.
        COLOR("color", true, color),
        AnimatableProperty { "background-color", false, V::Kind::Color, Any, false,
            [](S const& s) { return color(s.background_color); },
            [](V const& v, S& s, unsigned&) {
                s.background_color = to_color(v);
                s.background_color_current = false;
            } },
        COLOR("stop-color", false, stop_color),
        // (auto is no color to go between.)
        AnimatableProperty { "accent-color", true, V::Kind::Color, Any, false,
            [](S const& s) { return s.accent_color.kind == ChosenColor::Kind::Auto ? std::nullopt : color(s.accent_color.value_or({}, s.color)); },
            [](V const& v, S& s, unsigned&) { s.accent_color = { ChosenColor::Kind::Own, to_color(v) }; } },
        AnimatableProperty { "caret-color", true, V::Kind::Color, Any, false,
            [](S const& s) {
                return s.caret_color.kind == ChosenColor::Kind::Auto || s.caret_text_color.kind != ChosenColor::Kind::Auto
                    ? std::nullopt
                    : color(s.caret_color.value_or({}, s.color));
            },
            [](V const& v, S& s, unsigned&) { s.caret_color = { ChosenColor::Kind::Own, to_color(v) }; } },
        BORDER_COLOR("border-top-color", border_top, 1u),
        BORDER_COLOR("border-right-color", border_right, 2u),
        BORDER_COLOR("border-bottom-color", border_bottom, 4u),
        BORDER_COLOR("border-left-color", border_left, 8u),
        AnimatableProperty { "outline-color", false, V::Kind::Color, Any, false,
            [](S const& s) { return color(s.outline.color); },
            [](V const& v, S& s, unsigned&) {
                s.outline.color = to_color(v);
                s.outline.current_color = false;
            } },
        AnimatableProperty { "column-rule-color", false, V::Kind::Color, Any, false,
            [](S const& s) { return color(s.column_rule.color); },
            [](V const& v, S& s, unsigned&) {
                s.column_rule.color = to_color(v);
                s.column_rule.current_color = false;
            } },
        AnimatableProperty { "text-decoration-color", false, V::Kind::Color, Any, false,
            [](S const& s) { return color(s.text_decoration_current_color ? s.color : s.text_decoration_color); },
            [](V const& v, S& s, unsigned&) {
                s.text_decoration_color = to_color(v);
                s.text_decoration_current_color = false;
            } },
        AnimatableProperty { "text-emphasis-color", true, V::Kind::Color, Any, false,
            [](S const& s) { return color(s.text_emphasis_color.value_or(s.color)); },
            [](V const& v, S& s, unsigned&) { s.text_emphasis_color = to_color(v); } },
        AnimatableProperty { "text-decoration-thickness", false, V::Kind::Length, NonNegative, false,
            [](S const& s) { return decoration_length(s.text_decoration_thickness); },
            [](V const& v, S& s, unsigned&) { s.text_decoration_thickness = to_decoration_length(v, NonNegative); } },
        AnimatableProperty { "text-underline-offset", true, V::Kind::Length, Any, false,
            [](S const& s) { return decoration_length(s.text_underline_offset); },
            [](V const& v, S& s, unsigned&) { s.text_underline_offset = to_decoration_length(v, Any); } },
        AnimatableProperty { "text-decoration-inset", false, V::Kind::Lengths, Any, false,
            [](S const& s) -> std::optional<V> {
                DecorationInset const inset = s.text_decoration_inset ? *s.text_decoration_inset : DecorationInset {};
                return inset.automatic ? std::nullopt : pair(inset.start, inset.end);
            },
            [](V const& v, S& s, unsigned&) {
                s.text_decoration_inset
                    = std::make_shared<DecorationInset const>(DecorationInset { false, listed_length(v, 0, Any), listed_length(v, 1, Any) });
            } },
        AnimatableProperty { "box-shadow", false, V::Kind::ShadowList, Any, false,
            [](S const& s) { return shadows_of(s.box_shadow, s.color); },
            [](V const& v, S& s, unsigned&) { write_shadows(v, s.box_shadow); } },
        AnimatableProperty { "text-shadow", true, V::Kind::ShadowList, Any, false,
            [](S const& s) { return shadows_of(s.text_shadow, s.color); },
            [](V const& v, S& s, unsigned&) { write_shadows(v, s.text_shadow); } },
        AnimatableProperty { "fill", true, V::Kind::Color, Any, false, [](S const& s) { return svg_paint_color(s.fill); },
            [](V const& v, S& s, unsigned&) { write_svg_paint(s.fill, v); } },
        AnimatableProperty { "stroke", true, V::Kind::Color, Any, false, [](S const& s) { return svg_paint_color(s.stroke); },
            [](V const& v, S& s, unsigned&) { write_svg_paint(s.stroke, v); } },
        // Pairs of lengths.
        RADIUS("border-top-left-radius", border_top_left_radius),
        RADIUS("border-top-right-radius", border_top_right_radius),
        RADIUS("border-bottom-right-radius", border_bottom_right_radius),
        RADIUS("border-bottom-left-radius", border_bottom_left_radius),
        AnimatableProperty { "object-position", false, V::Kind::Lengths, Any, false,
            [](S const& s) { return pair(s.object_position_x, s.object_position_y); },
            [](V const& v, S& s, unsigned&) {
                if (v.lengths.size() != 2)
                    return;
                s.object_position_x = listed_length(v, 0, Any);
                s.object_position_y = listed_length(v, 1, Any);
            } },
        // A border image's slices (css-backgrounds-3 §6.2): four numbers or
        // percentages, then which of them are percentages and whether the
        // middle is kept, which two values must share to be mixed.
        AnimatableProperty { "border-image-slice", false, V::Kind::Numbers, NonNegative, false,
            [](S const& s) -> std::optional<V> {
                BorderImage const initial;
                BorderImage const& image = s.border_image ? *s.border_image : initial;
                V value;
                value.kind = V::Kind::Numbers;
                double percentages = 0;
                for (std::size_t i = 0; i < 4; ++i) {
                    BorderImage::Measure const& side = image.slice[i];
                    if (side.kind == BorderImage::Measure::Kind::Number) {
                        value.numbers.push_back(static_cast<double>(side.number));
                    } else if (side.kind == BorderImage::Measure::Kind::Length && side.length.kind == LengthPercent::Kind::Percent) {
                        value.numbers.push_back(static_cast<double>(side.length.value));
                        percentages += static_cast<double>(1u << i);
                    } else {
                        return std::nullopt;
                    }
                }
                value.numbers.push_back(percentages);
                value.numbers.push_back(image.fill ? 1 : 0);
                return value;
            },
            [](V const& v, S& s, unsigned&) {
                if (v.numbers.size() != 6)
                    return;
                BorderImage const initial;
                BorderImage whole = s.border_image ? *s.border_image : initial;
                unsigned const percentages = static_cast<unsigned>(v.numbers[4]);
                for (std::size_t i = 0; i < 4; ++i) {
                    auto const amount = static_cast<float>(std::max(0.0, v.numbers[i]));
                    whole.slice[i] = (percentages >> i & 1u) != 0
                        ? BorderImage::Measure { BorderImage::Measure::Kind::Length, 0, LengthPercent::percent_of(amount) }
                        : BorderImage::Measure { BorderImage::Measure::Kind::Number, amount, {} };
                }
                whole.fill = v.numbers[5] != 0;
                s.border_image = std::make_shared<BorderImage const>(std::move(whole));
            } },
        AnimatableProperty { "object-view-box", false, V::Kind::Lengths, Any, false,
            [](S const& s) { return view_box_value(s.object_view_box); },
            [](V const& v, S& s, unsigned&) {
                if (v.lengths.size() == 4)
                    s.object_view_box = std::make_shared<ObjectViewBox const>(view_box_of(v));
            } },
        AnimatableProperty { "border-spacing", true, V::Kind::Lengths, NonNegative, false,
            [](S const& s) { return pair(s.border_spacing_horizontal, s.border_spacing_vertical); },
            [](V const& v, S& s, unsigned&) {
                if (v.lengths.size() != 2)
                    return;
                s.border_spacing_horizontal = to_length(v.lengths[0].first, v.lengths[0].second, NonNegative);
                s.border_spacing_vertical = to_length(v.lengths[1].first, v.lengths[1].second, NonNegative);
            } },
        // The transforms. A box with one animating is a stacking context
        // throughout (css-transforms-1 §6): `none` reads as the value that
        // does nothing, and what is written back is never none.
        AnimatableProperty { "translate", false, V::Kind::Lengths, Any, false,
            [](S const& s) {
                TranslateValue const moved = s.transforms && s.transforms->translate ? *s.transforms->translate : TranslateValue {};
                V value;
                value.kind = V::Kind::Lengths;
                value.lengths = { { moved.x.px, moved.x.percent }, { moved.y.px, moved.y.percent }, { moved.z, 0 } };
                return std::optional<V>(std::move(value));
            },
            [](V const& v, S& s, unsigned&) {
                if (v.lengths.size() != 3)
                    return;
                edit_transforms(s, [&](Transforms& t) {
                    t.translate = TranslateValue { { v.lengths[0].first, v.lengths[0].second }, { v.lengths[1].first, v.lengths[1].second },
                        v.lengths[2].first };
                });
            } },
        AnimatableProperty { "rotate", false, V::Kind::Numbers, Any, false,
            [](S const& s) {
                RotateValue const turned = s.transforms && s.transforms->rotate ? *s.transforms->rotate : RotateValue {};
                V value;
                value.kind = V::Kind::Numbers;
                value.numbers = { turned.x, turned.y, turned.z, turned.degrees };
                return std::optional<V>(std::move(value));
            },
            [](V const& v, S& s, unsigned&) {
                if (v.numbers.size() != 4)
                    return;
                edit_transforms(s, [&](Transforms& t) { t.rotate = RotateValue { v.numbers[0], v.numbers[1], v.numbers[2], v.numbers[3] }; });
            } },
        AnimatableProperty { "scale", false, V::Kind::Numbers, Any, false,
            [](S const& s) {
                ScaleValue const sized = s.transforms && s.transforms->scale ? *s.transforms->scale : ScaleValue {};
                V value;
                value.kind = V::Kind::Numbers;
                value.numbers = { sized.x, sized.y, sized.z };
                return std::optional<V>(std::move(value));
            },
            [](V const& v, S& s, unsigned&) {
                if (v.numbers.size() != 3)
                    return;
                edit_transforms(s, [&](Transforms& t) { t.scale = ScaleValue { v.numbers[0], v.numbers[1], v.numbers[2] }; });
            } },
        AnimatableProperty { "transform", false, V::Kind::Transform, Any, false,
            [](S const& s) {
                V value;
                value.kind = V::Kind::Transform;
                value.transform = s.transforms ? s.transforms->list : nullptr;
                return std::optional<V>(std::move(value));
            },
            [](V const& v, S& s, unsigned&) {
                // Written back as a list even when it holds nothing: the
                // box stays what a transformed box is.
                std::shared_ptr<TransformList const> list = v.transform;
                if (!list)
                    list = std::make_shared<TransformList const>();
                edit_transforms(s, [&](Transforms& t) { t.list = list; });
            } },
        AnimatableProperty { "transform-origin", false, V::Kind::Lengths, Any, false,
            [](S const& s) {
                Transforms const initial;
                Transforms const& t = s.transforms ? *s.transforms : initial;
                V value;
                value.kind = V::Kind::Lengths;
                value.lengths = { { t.origin_x.px, t.origin_x.percent }, { t.origin_y.px, t.origin_y.percent }, { t.origin_z, 0 } };
                return std::optional<V>(std::move(value));
            },
            [](V const& v, S& s, unsigned&) {
                if (v.lengths.size() != 3)
                    return;
                edit_transforms(s, [&](Transforms& t) {
                    t.origin_x = { v.lengths[0].first, v.lengths[0].second };
                    t.origin_y = { v.lengths[1].first, v.lengths[1].second };
                    t.origin_z = v.lengths[2].first;
                    t.origin_set = true;
                });
            } },
        AnimatableProperty { "perspective-origin", false, V::Kind::Lengths, Any, false,
            [](S const& s) {
                Transforms const initial;
                Transforms const& t = s.transforms ? *s.transforms : initial;
                V value;
                value.kind = V::Kind::Lengths;
                value.lengths = { { t.perspective_origin_x.px, t.perspective_origin_x.percent },
                    { t.perspective_origin_y.px, t.perspective_origin_y.percent } };
                return std::optional<V>(std::move(value));
            },
            [](V const& v, S& s, unsigned&) {
                if (v.lengths.size() != 2)
                    return;
                edit_transforms(s, [&](Transforms& t) {
                    t.perspective_origin_x = { v.lengths[0].first, v.lengths[0].second };
                    t.perspective_origin_y = { v.lengths[1].first, v.lengths[1].second };
                });
            } },
        // The background layers' positions, two lengths a layer.
        AnimatableProperty { "background-position", false, V::Kind::Lengths, Any, false,
            [](S const& s) -> std::optional<V> {
                V value;
                value.kind = V::Kind::Lengths;
                std::vector<BackgroundPosition> const fallback { BackgroundPosition {} };
                auto const& positions = s.background_positions ? *s.background_positions : fallback;
                for (BackgroundPosition const& position : positions) {
                    std::optional<V> const x = length(position.x);
                    std::optional<V> const y = length(position.y);
                    if (!x || !y)
                        return std::nullopt;
                    value.lengths.emplace_back(x->px, x->percent);
                    value.lengths.emplace_back(y->px, y->percent);
                }
                return value;
            },
            [](V const& v, S& s, unsigned&) {
                std::vector<BackgroundPosition> positions;
                for (std::size_t i = 0; i + 1 < v.lengths.size(); i += 2)
                    positions.push_back({ to_length(v.lengths[i].first, v.lengths[i].second, Any),
                        to_length(v.lengths[i + 1].first, v.lengths[i + 1].second, Any) });
                s.background_positions = std::make_shared<std::vector<BackgroundPosition> const>(std::move(positions));
            } },
        // Lines and alignment: the length forms interpolate, the keywords
        // do not.
        AnimatableProperty { "line-height", true, V::Kind::Number, NonNegative, false,
            [](S const& s) -> std::optional<V> {
                if (s.line_height.kind == LineHeight::Kind::Number)
                    return number(static_cast<double>(s.line_height.value));
                if (s.line_height.kind == LineHeight::Kind::Px) {
                    V value;
                    value.kind = V::Kind::Length;
                    value.px = static_cast<double>(s.line_height.value);
                    return value;
                }
                return std::nullopt;
            },
            [](V const& v, S& s, unsigned&) {
                if (v.kind == V::Kind::Number)
                    s.line_height = { LineHeight::Kind::Number, static_cast<float>(std::max(0.0, v.number)) };
                else
                    s.line_height = { LineHeight::Kind::Px, static_cast<float>(std::max(0.0, v.px)) };
            } },
        // The dashes of a stroke: a list of numbers, repeated to meet.
        AnimatableProperty { "stroke-dasharray", true, V::Kind::Numbers, NonNegative, false,
            [](S const& s) -> std::optional<V> {
                if (!s.stroke_dasharray)
                    return std::nullopt;
                V value;
                value.kind = V::Kind::Numbers;
                for (float const dash : *s.stroke_dasharray)
                    value.numbers.push_back(static_cast<double>(dash));
                return value;
            },
            [](V const& v, S& s, unsigned&) {
                std::vector<float> dashes;
                for (double const dash : v.numbers)
                    dashes.push_back(static_cast<float>(std::max(0.0, dash)));
                s.stroke_dasharray = std::make_shared<std::vector<float> const>(std::move(dashes));
            } },
        AnimatableProperty { "clip-path", false, V::Kind::Shape, Any, false, [](S const& s) { return shape_value(s.clip_path); },
            [](V const& v, S& s, unsigned&) { s.clip_path = v.shape; } },
        AnimatableProperty { "shape-outside", false, V::Kind::Shape, Any, false,
            [](S const& s) { return shape_value(s.shape_outside ? s.shape_outside->shape : nullptr); },
            [](V const& v, S& s, unsigned&) {
                edit_shape_outside(s, [&](ShapeOutside& to) {
                    to.shape = v.shape;
                    to.image = {};
                });
            } },
        AnimatableProperty { "shape-margin", false, V::Kind::Length, NonNegative, false,
            [](S const& s) { return length(s.shape_outside ? s.shape_outside->margin : LengthPercent::px(0)); },
            [](V const& v, S& s, unsigned&) {
                edit_shape_outside(s, [&](ShapeOutside& to) { to.margin = to_length(v.px, v.percent, NonNegative); });
            } },
        AnimatableProperty { "shape-image-threshold", false, V::Kind::Number, Unit, false,
            [](S const& s) { return std::optional(number(s.shape_outside ? static_cast<double>(s.shape_outside->threshold) : 0.0)); },
            [](V const& v, S& s, unsigned&) {
                edit_shape_outside(s, [&](ShapeOutside& to) { to.threshold = static_cast<float>(std::clamp(v.number, 0.0, 1.0)); });
            } },
        SCROLL_MARGIN("scroll-margin-top", 0),
        SCROLL_MARGIN("scroll-margin-right", 1),
        SCROLL_MARGIN("scroll-margin-bottom", 2),
        SCROLL_MARGIN("scroll-margin-left", 3),
        SCROLL_PADDING("scroll-padding-top", 0),
        SCROLL_PADDING("scroll-padding-right", 1),
        SCROLL_PADDING("scroll-padding-bottom", 2),
        SCROLL_PADDING("scroll-padding-left", 3),
        AnimatableProperty { "visibility", true, V::Kind::Visibility, Any, false,
            [](S const& s) -> std::optional<V> {
                V value;
                value.kind = V::Kind::Visibility;
                value.visible = s.visibility == Visibility::Visible;
                return value;
            },
            [](V const& v, S& s, unsigned&) {
                s.visibility = v.visible ? Visibility::Visible : Visibility::Hidden;
            } },
    };
    return table;
}

std::unordered_map<std::string_view, AnimatableProperty const*> const& property_index()
{
    static std::unordered_map<std::string_view, AnimatableProperty const*> const index = [] {
        std::unordered_map<std::string_view, AnimatableProperty const*> made;
        for (AnimatableProperty const& property : property_table())
            made.emplace(property.name, &property);
        return made;
    }();
    return index;
}

// Two lists repeated to their least common multiple (css-values-4 §3.3,
// "repeatable list"); nullopt when either is empty or the multiple is
// out of reason.
template<typename T>
std::optional<std::pair<std::vector<T>, std::vector<T>>> repeated(std::vector<T> const& a, std::vector<T> const& b,
    std::size_t unit)
{
    if (a.empty() || b.empty() || a.size() % unit || b.size() % unit)
        return std::nullopt;
    std::size_t const na = a.size() / unit;
    std::size_t const nb = b.size() / unit;
    std::size_t const n = std::lcm(na, nb);
    if (n > 1024)
        return std::nullopt;
    std::pair<std::vector<T>, std::vector<T>> out;
    for (std::size_t i = 0; i < n * unit; ++i) {
        out.first.push_back(a[i % a.size()]);
        out.second.push_back(b[i % b.size()]);
    }
    return out;
}

double mix(double a, double b, double p) { return a + (b - a) * p; }

}

AnimatableProperty const* animatable_property(std::string_view longhand)
{
    auto const& index = property_index();
    auto const found = index.find(longhand);
    return found == index.end() ? nullptr : found->second;
}

std::string_view property_name(AnimatableProperty const& property) { return property.name; }

bool property_inherits(AnimatableProperty const& property) { return property.inherited; }

namespace {

std::unordered_map<std::string_view, std::vector<std::string_view>> const& shorthand_table()
{
    using Names = std::vector<std::string_view>;
    static std::unordered_map<std::string_view, Names> const shorthands = [] {
        std::unordered_map<std::string_view, Names> made = {
            { "margin", { "margin-top", "margin-right", "margin-bottom", "margin-left" } },
            { "margin-block", { "margin-block-start", "margin-block-end" } },
            { "margin-inline", { "margin-inline-start", "margin-inline-end" } },
            { "padding", { "padding-top", "padding-right", "padding-bottom", "padding-left" } },
            { "padding-block", { "padding-block-start", "padding-block-end" } },
            { "padding-inline", { "padding-inline-start", "padding-inline-end" } },
            { "inset", { "top", "right", "bottom", "left" } },
            { "inset-block", { "inset-block-start", "inset-block-end" } },
            { "inset-inline", { "inset-inline-start", "inset-inline-end" } },
            { "position-try", { "position-try-order", "position-try-fallbacks" } },
            { "scroll-timeline", { "scroll-timeline-name", "scroll-timeline-axis" } },
            { "text-box", { "text-box-trim", "text-box-edge" } },
            { "vertical-align", { "baseline-source", "alignment-baseline", "baseline-shift" } },
            { "view-timeline", { "view-timeline-name", "view-timeline-axis", "view-timeline-inset" } },
            { "animation-range", { "animation-range-start", "animation-range-end" } },
            { "animation", { "animation-duration", "animation-timing-function", "animation-delay", "animation-iteration-count",
                               "animation-direction", "animation-fill-mode", "animation-play-state", "animation-name", "animation-timeline" } },
            { "transition", { "transition-property", "transition-duration", "transition-timing-function", "transition-delay",
                                "transition-behavior" } },
            { "scroll-margin", { "scroll-margin-top", "scroll-margin-right", "scroll-margin-bottom", "scroll-margin-left" } },
            { "scroll-margin-block", { "scroll-margin-block-start", "scroll-margin-block-end" } },
            { "scroll-margin-inline", { "scroll-margin-inline-start", "scroll-margin-inline-end" } },
            { "scroll-padding", { "scroll-padding-top", "scroll-padding-right", "scroll-padding-bottom", "scroll-padding-left" } },
            { "scroll-padding-block", { "scroll-padding-block-start", "scroll-padding-block-end" } },
            { "scroll-padding-inline", { "scroll-padding-inline-start", "scroll-padding-inline-end" } },
            { "line-clamp", { "max-lines", "block-ellipsis", "continue" } },
            { "-webkit-line-clamp", { "max-lines", "block-ellipsis", "continue" } },
            { "overflow-clip-margin",
                { "overflow-clip-margin-top", "overflow-clip-margin-right", "overflow-clip-margin-bottom", "overflow-clip-margin-left" } },
            { "overscroll-behavior", { "overscroll-behavior-x", "overscroll-behavior-y" } },
            { "border-width", { "border-top-width", "border-right-width", "border-bottom-width", "border-left-width" } },
            { "border-color", { "border-top-color", "border-right-color", "border-bottom-color", "border-left-color" } },
            { "border-style", { "border-top-style", "border-right-style", "border-bottom-style", "border-left-style" } },
            { "border-top", { "border-top-width", "border-top-style", "border-top-color" } },
            { "border-right", { "border-right-width", "border-right-style", "border-right-color" } },
            { "border-bottom", { "border-bottom-width", "border-bottom-style", "border-bottom-color" } },
            { "border-left", { "border-left-width", "border-left-style", "border-left-color" } },
            // `border` sets the sides and takes the border image back to
            // nothing (css-backgrounds-3 §3.4).
            { "border",
                { "border-top-width", "border-right-width", "border-bottom-width", "border-left-width", "border-top-style",
                    "border-right-style", "border-bottom-style", "border-left-style", "border-top-color", "border-right-color",
                    "border-bottom-color", "border-left-color", "border-image-source", "border-image-slice", "border-image-width",
                    "border-image-outset", "border-image-repeat" } },
            { "border-block-width", { "border-block-start-width", "border-block-end-width" } },
            { "border-block-style", { "border-block-start-style", "border-block-end-style" } },
            { "border-block-color", { "border-block-start-color", "border-block-end-color" } },
            { "border-inline-width", { "border-inline-start-width", "border-inline-end-width" } },
            { "border-inline-style", { "border-inline-start-style", "border-inline-end-style" } },
            { "border-inline-color", { "border-inline-start-color", "border-inline-end-color" } },
            { "border-block-start", { "border-block-start-width", "border-block-start-style", "border-block-start-color" } },
            { "border-block-end", { "border-block-end-width", "border-block-end-style", "border-block-end-color" } },
            { "border-inline-start", { "border-inline-start-width", "border-inline-start-style", "border-inline-start-color" } },
            { "border-inline-end", { "border-inline-end-width", "border-inline-end-style", "border-inline-end-color" } },
            { "border-block",
                { "border-block-start-width", "border-block-end-width", "border-block-start-style", "border-block-end-style",
                    "border-block-start-color", "border-block-end-color" } },
            { "border-inline",
                { "border-inline-start-width", "border-inline-end-width", "border-inline-start-style", "border-inline-end-style",
                    "border-inline-start-color", "border-inline-end-color" } },
            { "border-image",
                { "border-image-source", "border-image-slice", "border-image-width", "border-image-outset", "border-image-repeat" } },
            { "border-radius",
                { "border-top-left-radius", "border-top-right-radius", "border-bottom-right-radius",
                    "border-bottom-left-radius" } },
            { "outline", { "outline-color", "outline-style", "outline-width" } },
            { "column-rule", { "column-rule-color", "column-rule-style", "column-rule-width" } },
            { "columns", { "column-width", "column-count" } },
            { "flex", { "flex-grow", "flex-shrink", "flex-basis" } },
            { "flex-flow", { "flex-direction", "flex-wrap" } },
            { "container", { "container-name", "container-type" } },
            { "contain-intrinsic-size", { "contain-intrinsic-width", "contain-intrinsic-height" } },
            { "gap", { "row-gap", "column-gap" } },
            { "place-content", { "align-content", "justify-content" } },
            { "place-items", { "align-items", "justify-items" } },
            { "place-self", { "align-self", "justify-self" } },
            { "overflow", { "overflow-x", "overflow-y" } },
            { "background",
                { "background-color", "background-image", "background-position", "background-size", "background-repeat",
                    "background-origin", "background-clip", "background-attachment" } },
            // `font` sets these and takes every other font-variant-* back to
            // normal (css-fonts-4 §2.12).
            { "font",
                { "font-style", "font-variant-caps", "font-weight", "font-stretch", "font-size", "line-height", "font-family",
                    "font-variant-ligatures", "font-variant-numeric", "font-variant-east-asian", "font-variant-alternates",
                    "font-variant-position" } },
            { "font-variant",
                { "font-variant-ligatures", "font-variant-caps", "font-variant-alternates", "font-variant-numeric",
                    "font-variant-east-asian", "font-variant-position" } },
            { "font-synthesis",
                { "font-synthesis-weight", "font-synthesis-style", "font-synthesis-small-caps", "font-synthesis-position" } },
            { "mask",
                { "mask-image", "mask-mode", "mask-repeat", "mask-position", "mask-size", "mask-origin", "mask-clip",
                    "mask-composite" } },
            { "-webkit-mask",
                { "-webkit-mask-image", "-webkit-mask-repeat", "-webkit-mask-position", "-webkit-mask-size",
                    "-webkit-mask-origin", "-webkit-mask-clip", "-webkit-mask-composite" } },
            { "list-style", { "list-style-type", "list-style-position", "list-style-image" } },
            { "text-decoration",
                { "text-decoration-line", "text-decoration-thickness", "text-decoration-style", "text-decoration-color" } },
            { "text-emphasis", { "text-emphasis-style", "text-emphasis-color" } },
            { "text-wrap", { "text-wrap-mode", "text-wrap-style" } },
            { "-webkit-text-stroke", { "-webkit-text-stroke-width", "-webkit-text-stroke-color" } },
            { "marker", { "marker-start", "marker-mid", "marker-end" } },
            { "grid-row", { "grid-row-start", "grid-row-end" } },
            { "grid-column", { "grid-column-start", "grid-column-end" } },
            { "grid-area", { "grid-row-start", "grid-column-start", "grid-row-end", "grid-column-end" } },
            { "grid-template", { "grid-template-rows", "grid-template-columns", "grid-template-areas" } },
            { "grid",
                { "grid-template-rows", "grid-template-columns", "grid-template-areas", "grid-auto-flow", "grid-auto-rows",
                    "grid-auto-columns" } },
        };
        return made;
    }();
    return shorthands;
}

}

std::vector<std::string_view> const* shorthand_longhands(std::string_view name)
{
    auto const& shorthands = shorthand_table();
    auto const found = shorthands.find(name);
    return found == shorthands.end() ? nullptr : &found->second;
}

std::vector<std::string_view> shorthand_names()
{
    std::vector<std::string_view> names;
    for (auto const& [name, longhands] : shorthand_table())
        names.push_back(name);
    std::sort(names.begin(), names.end());
    return names;
}

bool is_not_animatable(std::string_view name)
{
    return name.starts_with("animation") || name.starts_with("transition") || name == "direction"
        || name == "unicode-bidi" || name == "writing-mode" || name == "text-orientation" || name == "will-change"
        || name == "all" || name == "contain" || name == "container"
        || name == "container-name" || name == "container-type";
}

std::optional<AnimatedValue> read_animated(AnimatableProperty const& property, ComputedStyle const& style)
{
    return property.read(style);
}

std::optional<AnimatedValue> read_declared(AnimatableProperty const& property, std::vector<ComponentValue> const& value)
{
    if (property.kind != V::Kind::Number || property.range != Unit)
        return std::nullopt;
    ComponentValue const* only = nullptr;
    for (ComponentValue const& item : value) {
        if (item.is_token(Token::Type::Whitespace))
            continue;
        if (only)
            return std::nullopt;
        only = &item;
    }
    if (!only || !only->is_token())
        return std::nullopt;
    Token const& token = only->token();
    if (token.type == Token::Type::Number)
        return number(token.numeric_value);
    if (token.type == Token::Type::Percentage)
        return number(token.numeric_value / 100.0);
    return std::nullopt;
}

void write_animated(AnimatableProperty const& property, AnimatedValue const& value, ComputedStyle& style,
    unsigned& border_colors)
{
    property.write(value, style, border_colors);
}

namespace {

// Two shadow lists made the same length (css-backgrounds-3 §7.1, "as shadow
// list"): the shorter padded with transparent zero shadows, each inset as
// its partner is; nullopt when a pair differs in inset.
std::optional<std::pair<std::vector<AnimatedShadow>, std::vector<AnimatedShadow>>> matched_shadows(
    std::vector<AnimatedShadow> a, std::vector<AnimatedShadow> b)
{
    while (a.size() < b.size()) {
        AnimatedShadow blank;
        blank.inset = b[a.size()].inset;
        a.push_back(blank);
    }
    while (b.size() < a.size()) {
        AnimatedShadow blank;
        blank.inset = a[b.size()].inset;
        b.push_back(blank);
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].inset != b[i].inset)
            return std::nullopt;
    }
    return std::pair { std::move(a), std::move(b) };
}

// `b` scaled by `t` added to `a` (an interpolation is a's (1 - p) plus b's p),
// lengths as they are and colors premultiplied.
AnimatedShadow weighted_shadow(AnimatedShadow const& a, double s, AnimatedShadow const& b, double t)
{
    AnimatedShadow out;
    out.x = a.x * s + b.x * t;
    out.y = a.y * s + b.y * t;
    out.blur = a.blur * s + b.blur * t;
    out.spread = a.spread * s + b.spread * t;
    double const alpha = std::clamp(a.a * s + b.a * t, 0.0, 1.0);
    out.a = alpha;
    if (alpha > 0) {
        out.r = (a.r * a.a * s + b.r * b.a * t) / alpha;
        out.g = (a.g * a.a * s + b.g * b.a * t) / alpha;
        out.b = (a.b * a.a * s + b.b * b.a * t) / alpha;
    }
    out.inset = a.inset;
    return out;
}

}

std::optional<AnimatedValue> interpolate_animated(AnimatableProperty const& property, AnimatedValue const& a,
    AnimatedValue const& b, double p)
{
    if (a.kind != b.kind)
        return std::nullopt;
    V out;
    out.kind = a.kind;
    if (property.name == "rotate" && a.numbers.size() == 4 && b.numbers.size() == 4) {
        RotateValue const turned = interpolate(RotateValue { a.numbers[0], a.numbers[1], a.numbers[2], a.numbers[3] },
            RotateValue { b.numbers[0], b.numbers[1], b.numbers[2], b.numbers[3] }, p);
        out.numbers = { turned.x, turned.y, turned.z, turned.degrees };
        return out;
    }
    if (property.name == "border-image-slice") {
        if (a.numbers.size() != 6 || b.numbers.size() != 6 || a.numbers[4] != b.numbers[4] || a.numbers[5] != b.numbers[5])
            return std::nullopt;
        for (std::size_t i = 0; i < 4; ++i)
            out.numbers.push_back(mix(a.numbers[i], b.numbers[i], p));
        out.numbers.push_back(a.numbers[4]);
        out.numbers.push_back(a.numbers[5]);
        return out;
    }
    switch (a.kind) {
    case V::Kind::Transform:
        out.transform = interpolate(a.transform, b.transform, p);
        return out;
    case V::Kind::Shape:
        out.shape = interpolate_shapes(*a.shape, *b.shape, p);
        return out.shape ? std::optional(out) : std::nullopt;
    case V::Kind::Path:
        // Paths of the same commands mix number by number (SVG 2 §9.3.2);
        // any others do not mix.
        if (a.commands != b.commands || a.numbers.size() != b.numbers.size())
            return std::nullopt;
        out.commands = a.commands;
        for (std::size_t i = 0; i < a.numbers.size(); ++i)
            out.numbers.push_back(mix(a.numbers[i], b.numbers[i], p));
        return out;
    case V::Kind::Number:
        out.number = mix(a.number, b.number, p);
        if (property.integer)
            out.number = round_half_up(out.number);
        return out;
    case V::Kind::Length:
        if (a.expression != 0 || b.expression != 0)
            return mixed_lengths(a, 1 - p, b, p);
        out.px = mix(a.px, b.px, p);
        out.percent = mix(a.percent, b.percent, p);
        return out;
    case V::Kind::Color: {
        // Premultiplied, so a transparent end lends no color of its own.
        double const alpha = std::clamp(mix(a.a, b.a, p), 0.0, 1.0);
        out.a = alpha;
        if (alpha > 0) {
            out.r = mix(a.r * a.a, b.r * b.a, p) / alpha;
            out.g = mix(a.g * a.a, b.g * b.a, p) / alpha;
            out.b = mix(a.b * a.a, b.b * b.a, p) / alpha;
        }
        return out;
    }
    case V::Kind::Lengths: {
        if (a.lengths.size() != b.lengths.size()) {
            auto const lists = repeated(a.lengths, b.lengths, property.name == "background-position" ? 2 : 1);
            if (!lists)
                return std::nullopt;
            V left;
            left.kind = V::Kind::Lengths;
            left.lengths = lists->first;
            V right;
            right.kind = V::Kind::Lengths;
            right.lengths = lists->second;
            return interpolate_animated(property, left, right, p);
        }
        // (An object-view-box of one function does not become one of another.)
        if (a.numbers != b.numbers)
            return std::nullopt;
        for (std::size_t i = 0; i < a.lengths.size(); ++i)
            out.lengths.emplace_back(mix(a.lengths[i].first, b.lengths[i].first, p),
                mix(a.lengths[i].second, b.lengths[i].second, p));
        out.percentages = a.percentages | b.percentages;
        out.numbers = a.numbers;
        return out;
    }
    case V::Kind::Numbers: {
        auto const lists = repeated(a.numbers, b.numbers, 1);
        if (!lists)
            return std::nullopt;
        for (std::size_t i = 0; i < lists->first.size(); ++i)
            out.numbers.push_back(mix(lists->first[i], lists->second[i], p));
        return out;
    }
    case V::Kind::ShadowList: {
        auto const lists = matched_shadows(a.shadows, b.shadows);
        if (!lists)
            return std::nullopt;
        for (std::size_t i = 0; i < lists->first.size(); ++i)
            out.shadows.push_back(weighted_shadow(lists->first[i], 1 - p, lists->second[i], p));
        return out;
    }
    case V::Kind::Visibility:
        // css-values-4 §3 for visibility: visible throughout (0, 1) when
        // either end is; the ends are themselves.
        if (!a.visible && !b.visible)
            return std::nullopt;
        if (p <= 0)
            return a;
        if (p >= 1)
            return b;
        out.visible = true;
        return out;
    }
    return std::nullopt;
}

std::optional<AnimatedValue> accumulate_animated(AnimatableProperty const& property, AnimatedValue const& a,
    AnimatedValue const& b, double count)
{
    if (a.kind != b.kind)
        return std::nullopt;
    V out;
    out.kind = a.kind;
    switch (a.kind) {
    case V::Kind::Number:
        out.number = a.number + b.number * count;
        if (property.integer)
            out.number = round_half_up(out.number);
        return out;
    case V::Kind::Length:
        if (a.expression != 0 || b.expression != 0)
            return mixed_lengths(a, 1, b, count);
        out.px = a.px + b.px * count;
        out.percent = a.percent + b.percent * count;
        return out;
    case V::Kind::Color: {
        // Added premultiplied, the alpha held to [0, 1] and the channels
        // left past the gamut until the value is written, so that a sum
        // still interpolates as itself (the engines all do).
        double const alpha = std::clamp(a.a + b.a * count, 0.0, 1.0);
        out.a = alpha;
        if (alpha > 0) {
            out.r = (a.r * a.a + b.r * b.a * count) / alpha;
            out.g = (a.g * a.a + b.g * b.a * count) / alpha;
            out.b = (a.b * a.a + b.b * b.a * count) / alpha;
        }
        return out;
    }
    case V::Kind::Lengths: {
        if (a.lengths.size() != b.lengths.size())
            return std::nullopt;
        if (a.numbers != b.numbers)
            return std::nullopt;
        for (std::size_t i = 0; i < a.lengths.size(); ++i)
            out.lengths.emplace_back(a.lengths[i].first + b.lengths[i].first * count,
                a.lengths[i].second + b.lengths[i].second * count);
        out.percentages = a.percentages | b.percentages;
        out.numbers = a.numbers;
        return out;
    }
    case V::Kind::Numbers:
        // A dash list is not additive (SVG 2 §13.5.7): the value replaces.
        return std::nullopt;
    case V::Kind::ShadowList: {
        auto const lists = matched_shadows(a.shadows, b.shadows);
        if (!lists)
            return std::nullopt;
        for (std::size_t i = 0; i < lists->first.size(); ++i)
            out.shadows.push_back(weighted_shadow(lists->first[i], 1, lists->second[i], count));
        return out;
    }
    case V::Kind::Visibility:
    case V::Kind::Path:
    case V::Kind::Shape: return std::nullopt;
    case V::Kind::Transform:
        out.transform = accumulate(a.transform, b.transform, count);
        return out;
    }
    return std::nullopt;
}

std::optional<AnimatedValue> add_animated(AnimatableProperty const& property, AnimatedValue const& a,
    AnimatedValue const& b)
{
    // Shadow lists add by putting one after the other (css-backgrounds-3
    // §7.1): the shadows under, then the ones added.
    if (a.kind == V::Kind::ShadowList && b.kind == V::Kind::ShadowList) {
        V out = a;
        out.shadows.insert(out.shadows.end(), b.shadows.begin(), b.shadows.end());
        return out;
    }
    // Transform lists add the same way (css-transforms-1 §13): the
    // functions under, then the ones added.
    if (a.kind == V::Kind::Transform && b.kind == V::Kind::Transform) {
        TransformList joined;
        if (a.transform)
            joined.functions = a.transform->functions;
        if (b.transform)
            joined.functions.insert(joined.functions.end(), b.transform->functions.begin(), b.transform->functions.end());
        V out;
        out.kind = V::Kind::Transform;
        out.transform = std::make_shared<TransformList const>(std::move(joined));
        return out;
    }
    return accumulate_animated(property, a, b, 1);
}

bool same_animated(AnimatedValue const& a, AnimatedValue const& b)
{
    if (a.kind != b.kind)
        return false;
    switch (a.kind) {
    case V::Kind::Number: return a.number == b.number;
    case V::Kind::Length: return a.px == b.px && a.percent == b.percent && a.expression == b.expression;
    case V::Kind::Color: return to_color(a) == to_color(b);
    case V::Kind::Lengths: return a.lengths == b.lengths;
    case V::Kind::Numbers: return a.numbers == b.numbers;
    case V::Kind::Visibility: return a.visible == b.visible;
    case V::Kind::ShadowList: return a.shadows == b.shadows;
    case V::Kind::Path: return a.commands == b.commands && a.numbers == b.numbers;
    case V::Kind::Shape: {
        // Equal when they are written alike.
        auto const text = [](V const& v) {
            return clip_path_text(*v.shape, ClipPath::Box::Border,
                [](LengthPercent const& l) { return std::to_string(l.value) + "/" + std::to_string(l.percent) + "/" + std::to_string(static_cast<int>(l.kind)); });
        };
        return a.shape == b.shape || text(a) == text(b);
    }
    case V::Kind::Transform: return a.transform == b.transform || (a.transform && b.transform && *a.transform == *b.transform);
    }
    return false;
}

}

namespace sashfold::css {

std::vector<AnimatableProperty const*> const& animatable_properties()
{
    static std::vector<AnimatableProperty const*> const all = [] {
        std::vector<AnimatableProperty const*> made;
        for (AnimatableProperty const& property : property_table())
            made.push_back(&property);
        return made;
    }();
    return all;
}

namespace {

std::string number_text(double value)
{
    double const rounded = std::round(value * 1e6) / 1e6;
    if (rounded == 0)
        return "0";
    std::string text = std::to_string(rounded);
    if (text.find('.') != std::string::npos) {
        while (text.back() == '0')
            text.pop_back();
        if (text.back() == '.')
            text.pop_back();
    }
    return text;
}

std::string length_text(double px, double percent)
{
    if (percent == 0)
        return number_text(px) + "px";
    if (px == 0)
        return number_text(percent) + "%";
    return "calc(" + number_text(percent) + (px < 0 ? "% - " + number_text(-px) : "% + " + number_text(px)) + "px)";
}

}

std::string serialize_animated(AnimatableProperty const& property, AnimatedValue const& value)
{
    if (property.name == "rotate" && value.numbers.size() == 4)
        return serialize(RotateValue { value.numbers[0], value.numbers[1], value.numbers[2], value.numbers[3] });
    if (property.name == "scale" && value.numbers.size() == 3)
        return serialize(ScaleValue { value.numbers[0], value.numbers[1], value.numbers[2] });
    if (property.name == "translate" && value.lengths.size() == 3) {
        return serialize(TranslateValue { { value.lengths[0].first, value.lengths[0].second },
            { value.lengths[1].first, value.lengths[1].second }, value.lengths[2].first });
    }
    if (property.name == "border-image-slice" && value.numbers.size() == 6) {
        unsigned const percentages = static_cast<unsigned>(value.numbers[4]);
        std::string side[4];
        for (std::size_t i = 0; i < 4; ++i)
            side[i] = number_text(std::max(0.0, value.numbers[i])) + ((percentages >> i & 1u) != 0 ? "%" : "");
        std::size_t count = 4;
        if (side[3] == side[1])
            count = side[2] != side[0] ? 3 : side[1] != side[0] ? 2 : 1;
        std::string text = side[0];
        for (std::size_t i = 1; i < count; ++i)
            text += " " + side[i];
        return value.numbers[5] != 0 ? text + " fill" : text;
    }
    if (property.name == "object-view-box" && value.lengths.size() == 4) {
        return object_view_box_text(view_box_of(value), [](LengthPercent const& l) {
            return length_text(l.kind == LengthPercent::Kind::Percent ? 0 : static_cast<double>(l.value),
                static_cast<double>(l.kind == LengthPercent::Kind::Percent ? l.value : l.percent));
        });
    }
    switch (value.kind) {
    case V::Kind::Number:
        return number_text(property.integer ? round_half_up(value.number) : value.number);
    case V::Kind::Length:
        if (value.expression != 0)
            return expression_text(value.expression, [](float v) { return length_text(static_cast<double>(v), 0); },
                [](float v) { return number_text(static_cast<double>(v)); });
        return length_text(value.px, value.percent);
    case V::Kind::Color: {
        Color const color = to_color(value);
        if (color.a == 255)
            return "rgb(" + std::to_string(color.r) + ", " + std::to_string(color.g) + ", " + std::to_string(color.b) + ")";
        return "rgba(" + std::to_string(color.r) + ", " + std::to_string(color.g) + ", " + std::to_string(color.b) + ", "
            + number_text(std::round(color.a / 255.0 * 1000) / 1000) + ")";
    }
    case V::Kind::Lengths: {
        std::string text;
        for (std::size_t i = 0; i < value.lengths.size(); ++i) {
            auto const& [px, percent] = value.lengths[i];
            bool const percentage = px == 0 && i < 32 && (value.percentages >> i & 1u) != 0;
            text += (text.empty() ? "" : " ") + (percentage ? number_text(percent) + "%" : length_text(px, percent));
        }
        return text;
    }
    case V::Kind::Numbers: {
        std::string text;
        for (double const number : value.numbers)
            text += (text.empty() ? "" : ", ") + number_text(number);
        return text;
    }
    case V::Kind::Visibility: return value.visible ? "visible" : "hidden";
    case V::Kind::Transform: return value.transform ? serialize(*value.transform) : "none";
    case V::Kind::Path: return "path(\"" + path_text(value) + "\")";
    case V::Kind::Shape:
        return clip_path_text(*value.shape, property.name == "shape-outside" ? ClipPath::Box::Margin : ClipPath::Box::Border, [](LengthPercent const& l) {
            V one;
            one.kind = V::Kind::Length;
            one.px = l.kind == LengthPercent::Kind::Percent ? 0 : static_cast<double>(l.value);
            one.percent = static_cast<double>(l.kind == LengthPercent::Kind::Percent ? l.value : l.percent);
            return serialize_animated(*animatable_property("shape-margin"), one);
        });
    case V::Kind::ShadowList: {
        if (value.shadows.empty())
            return "none";
        bool const box = property.name == "box-shadow";
        std::string text;
        for (AnimatedShadow const& shadow : value.shadows) {
            V color_value;
            color_value.kind = V::Kind::Color;
            color_value.r = shadow.r;
            color_value.g = shadow.g;
            color_value.b = shadow.b;
            color_value.a = shadow.a;
            text += (text.empty() ? "" : ", ") + serialize_animated(property, color_value) + " " + length_text(shadow.x, 0) + " "
                + length_text(shadow.y, 0) + " " + length_text(std::max(0.0, shadow.blur), 0);
            if (box) {
                text += " " + length_text(shadow.spread, 0);
                if (shadow.inset)
                    text += " inset";
            }
        }
        return text;
    }
    }
    return {};
}

}

namespace sashfold::css {

bool is_current_color(AnimatableProperty const& property, ComputedStyle const& style)
{
    std::string_view const name = property.name;
    if (name == "border-top-color")
        return style.border_top.current_color;
    if (name == "border-right-color")
        return style.border_right.current_color;
    if (name == "border-bottom-color")
        return style.border_bottom.current_color;
    if (name == "border-left-color")
        return style.border_left.current_color;
    if (name == "outline-color")
        return style.outline.current_color;
    if (name == "column-rule-color")
        return style.column_rule.current_color;
    if (name == "text-decoration-color")
        return style.text_decoration_current_color;
    if (name == "text-emphasis-color")
        return !style.text_emphasis_color;
    if (name == "background-color")
        return style.background_color_current;
    if (name == "fill")
        return style.fill.kind == SvgPaint::Kind::CurrentColor;
    if (name == "stroke")
        return style.stroke.kind == SvgPaint::Kind::CurrentColor;
    return false;
}

}
