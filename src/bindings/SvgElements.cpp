#include "bindings/Internal.h"

// The SVG DOM (SVG 2 §4, §5, §8, §9, §10, §13, §14, §15, Filter Effects §9):
// an interface for every SVG element as the browsers have them —
// SVGGraphicsElement and SVGGeometryElement under SVGElement, the shapes,
// SVGSVGElement, text, the paint servers, clipping, masking, filters and
// animation — with the animated attributes a script reads geometry through
// (SVGAnimatedLength over SVGLength, SVGAnimatedNumber, SVGAnimatedString,
// SVGAnimatedEnumeration, SVGAnimatedRect, SVGAnimatedTransformList over
// SVGTransformList and SVGTransform, SVGAnimatedPreserveAspectRatio, the
// point list) and the geometry methods: getBBox, getCTM, getScreenCTM,
// getTotalLength, getPointAtLength, isPointInFill, isPointInStroke,
// getComputedTextLength. The answers come from svg::'s geometry, the walk
// the painter draws by, at the size layout gave the outermost <svg>.
//
// No animation runs (SMIL is not written): every animVal reads what its
// baseVal reads, and writing one is NoModificationAllowedError. SVGPoint,
// SVGMatrix and SVGRect are DOMPoint, DOMMatrix and DOMRect under their
// legacy window names (Geometry.cpp, Node.cpp), as Firefox has them.

#include "bindings/NodeSupport.h"
#include "core/Ascii.h"
#include "dom/Dom.h"
#include "js/Object.h"
#include "js/Strings.h"
#include "css/Interpolation.h"
#include "svg/Smil.h"
#include "svg/Svg.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sashfold::bindings {

namespace {

// ---- which interface an element has

struct TagInterface {
    std::string_view tag;
    std::string_view interface;
};

constexpr TagInterface svg_tags[] = {
    { "a", "SVGAElement" },
    { "animate", "SVGAnimateElement" },
    { "animateMotion", "SVGAnimateMotionElement" },
    { "animateTransform", "SVGAnimateTransformElement" },
    { "circle", "SVGCircleElement" },
    { "clipPath", "SVGClipPathElement" },
    { "defs", "SVGDefsElement" },
    { "desc", "SVGDescElement" },
    { "ellipse", "SVGEllipseElement" },
    { "feBlend", "SVGFEBlendElement" },
    { "feColorMatrix", "SVGFEColorMatrixElement" },
    { "feComponentTransfer", "SVGFEComponentTransferElement" },
    { "feComposite", "SVGFECompositeElement" },
    { "feConvolveMatrix", "SVGFEConvolveMatrixElement" },
    { "feDiffuseLighting", "SVGFEDiffuseLightingElement" },
    { "feDisplacementMap", "SVGFEDisplacementMapElement" },
    { "feDistantLight", "SVGFEDistantLightElement" },
    { "feDropShadow", "SVGFEDropShadowElement" },
    { "feFlood", "SVGFEFloodElement" },
    { "feFuncA", "SVGFEFuncAElement" },
    { "feFuncB", "SVGFEFuncBElement" },
    { "feFuncG", "SVGFEFuncGElement" },
    { "feFuncR", "SVGFEFuncRElement" },
    { "feGaussianBlur", "SVGFEGaussianBlurElement" },
    { "feImage", "SVGFEImageElement" },
    { "feMerge", "SVGFEMergeElement" },
    { "feMergeNode", "SVGFEMergeNodeElement" },
    { "feMorphology", "SVGFEMorphologyElement" },
    { "feOffset", "SVGFEOffsetElement" },
    { "fePointLight", "SVGFEPointLightElement" },
    { "feSpecularLighting", "SVGFESpecularLightingElement" },
    { "feSpotLight", "SVGFESpotLightElement" },
    { "feTile", "SVGFETileElement" },
    { "feTurbulence", "SVGFETurbulenceElement" },
    { "filter", "SVGFilterElement" },
    { "foreignObject", "SVGForeignObjectElement" },
    { "g", "SVGGElement" },
    { "image", "SVGImageElement" },
    { "line", "SVGLineElement" },
    { "linearGradient", "SVGLinearGradientElement" },
    { "marker", "SVGMarkerElement" },
    { "mask", "SVGMaskElement" },
    { "metadata", "SVGMetadataElement" },
    { "mpath", "SVGMPathElement" },
    { "path", "SVGPathElement" },
    { "pattern", "SVGPatternElement" },
    { "polygon", "SVGPolygonElement" },
    { "polyline", "SVGPolylineElement" },
    { "radialGradient", "SVGRadialGradientElement" },
    { "rect", "SVGRectElement" },
    { "script", "SVGScriptElement" },
    { "set", "SVGSetElement" },
    { "stop", "SVGStopElement" },
    { "style", "SVGStyleElement" },
    { "svg", "SVGSVGElement" },
    { "switch", "SVGSwitchElement" },
    { "symbol", "SVGSymbolElement" },
    { "text", "SVGTextElement" },
    { "textPath", "SVGTextPathElement" },
    { "title", "SVGTitleElement" },
    { "tspan", "SVGTSpanElement" },
    { "use", "SVGUseElement" },
    { "view", "SVGViewElement" },
};

// ---- lengths (§4.6.2)

namespace unit {
[[maybe_unused]] constexpr int unknown = 0; // SVG_LENGTHTYPE_UNKNOWN, which no length here is
constexpr int number = 1;
constexpr int percentage = 2;
constexpr int ems = 3;
constexpr int exs = 4;
constexpr int px = 5;
constexpr int cm = 6;
constexpr int mm = 7;
constexpr int in = 8;
constexpr int pt = 9;
constexpr int pc = 10;
}

struct Length {
    double number = 0;
    int unit = unit::number;
};

constexpr std::pair<std::string_view, int> unit_suffixes[] = { { "%", unit::percentage }, { "em", unit::ems }, { "ex", unit::exs },
    { "px", unit::px }, { "cm", unit::cm }, { "mm", unit::mm }, { "in", unit::in }, { "pt", unit::pt }, { "pc", unit::pc } };

std::string_view trim(std::string_view text)
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\n' || text.front() == '\r' || text.front() == '\f'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\n' || text.back() == '\r' || text.back() == '\f'))
        text.remove_suffix(1);
    return text;
}

// A number as SVG writes one: sign, digits, a fraction, an exponent.
std::optional<double> parse_number_prefix(std::string_view text, std::size_t& used)
{
    std::size_t i = 0;
    if (i < text.size() && (text[i] == '+' || text[i] == '-'))
        ++i;
    std::size_t digits = 0;
    while (i < text.size() && text[i] >= '0' && text[i] <= '9') {
        ++i;
        ++digits;
    }
    if (i < text.size() && text[i] == '.') {
        ++i;
        while (i < text.size() && text[i] >= '0' && text[i] <= '9') {
            ++i;
            ++digits;
        }
    }
    if (digits == 0)
        return std::nullopt;
    if (i < text.size() && (text[i] == 'e' || text[i] == 'E')) {
        std::size_t j = i + 1;
        if (j < text.size() && (text[j] == '+' || text[j] == '-'))
            ++j;
        std::size_t exponent_digits = 0;
        while (j < text.size() && text[j] >= '0' && text[j] <= '9') {
            ++j;
            ++exponent_digits;
        }
        if (exponent_digits > 0)
            i = j;
    }
    used = i;
    std::string const copy(text.substr(0, i));
    return std::strtod(copy.c_str(), nullptr);
}

std::optional<Length> parse_length(std::string_view text)
{
    text = trim(text);
    std::size_t used = 0;
    std::optional<double> const number = parse_number_prefix(text, used);
    if (!number)
        return std::nullopt;
    std::string_view const rest = text.substr(used);
    if (rest.empty())
        return Length { *number, unit::number };
    for (auto const& [suffix, kind] : unit_suffixes) {
        if (rest.size() == suffix.size() && ascii_ci_equals(rest, suffix))
            return Length { *number, kind };
    }
    return std::nullopt;
}

std::string number_text(double value)
{
    std::u16string const text = js::number_to_string(value);
    return std::string(text.begin(), text.end());
}

std::string serialize(Length const& length)
{
    std::string out = number_text(length.number);
    for (auto const& [suffix, kind] : unit_suffixes) {
        if (kind == length.unit)
            out += suffix;
    }
    return out;
}

// Which viewport dimension a length attribute's percentage is of.
enum class Direction : std::uint8_t { Horizontal, Vertical, Diagonal };

Direction direction_of(std::string_view attribute)
{
    if (attribute == "y" || attribute == "cy" || attribute == "height" || attribute == "y1" || attribute == "y2" || attribute == "ry"
        || attribute == "fy" || attribute == "refY" || attribute == "markerHeight")
        return Direction::Vertical;
    if (attribute == "r" || attribute == "fr" || attribute == "textLength" || attribute == "startOffset")
        return Direction::Diagonal;
    return Direction::Horizontal;
}

// The context a length's relative units need: the font size and the
// nearest viewport, from layout when the element is laid out.
struct LengthContext {
    double em = 16;
    double viewport_width = 0;
    double viewport_height = 0;
};

svg::StyleOf style_lookup(Realm::Internals& in)
{
    return [&in](dom::Element const& element) -> css::ComputedStyle const* {
        return in.hooks.computed_style ? in.hooks.computed_style(element) : nullptr;
    };
}

// Where an element sits: its outermost <svg>, that box on the page, and the
// element's user space in it.
struct Placement {
    dom::Element const* root = nullptr;
    LayoutBox box;
    svg::UserSpace space;
};

std::optional<Placement> place(Realm::Internals& in, dom::Element const& element)
{
    dom::Element const* const root = svg::outermost_svg(element);
    if (!root)
        return std::nullopt;
    Placement placement;
    placement.root = root;
    if (in.hooks.layout_box) {
        if (std::optional<LayoutBox> const box = in.hooks.layout_box(*root))
            placement.box = *box;
    }
    std::optional<svg::UserSpace> const space = svg::user_space(*root, element, placement.box.width, placement.box.height, style_lookup(in));
    if (!space)
        return std::nullopt;
    placement.space = *space;
    return placement;
}

LengthContext length_context(Realm::Internals& in, dom::Element const& element)
{
    LengthContext context;
    if (css::ComputedStyle const* const style = in.hooks.computed_style ? in.hooks.computed_style(element) : nullptr)
        context.em = static_cast<double>(style->font_size);
    // A percentage is of the viewport the element's own lengths are drawn
    // in: its parent's for an <svg>, which establishes the next one.
    dom::Element const* reference = &element;
    if (element.is_svg("svg") && element.parent() && element.parent()->is_element())
        reference = static_cast<dom::Element const*>(element.parent());
    if (std::optional<Placement> const placement = place(in, *reference)) {
        context.viewport_width = static_cast<double>(placement->space.viewport_width);
        context.viewport_height = static_cast<double>(placement->space.viewport_height);
    }
    return context;
}

}

SmilLengthContext smil_length_context_of(Realm::Internals& in, dom::Element const& element)
{
    LengthContext const context = length_context(in, element);
    return SmilLengthContext { context.em, context.viewport_width, context.viewport_height };
}

namespace {

double user_units(Length const& length, Direction direction, LengthContext const& context)
{
    switch (length.unit) {
    case unit::percentage: {
        double base = context.viewport_width;
        if (direction == Direction::Vertical)
            base = context.viewport_height;
        else if (direction == Direction::Diagonal)
            base = std::sqrt((context.viewport_width * context.viewport_width + context.viewport_height * context.viewport_height) / 2);
        return length.number * base / 100;
    }
    case unit::ems:
        return length.number * context.em;
    case unit::exs:
        return length.number * context.em / 2;
    case unit::cm:
        return length.number * 96 / 2.54;
    case unit::mm:
        return length.number * 96 / 25.4;
    case unit::in:
        return length.number * 96;
    case unit::pt:
        return length.number * 4 / 3;
    case unit::pc:
        return length.number * 16;
    default:
        return length.number;
    }
}

// One number, or two with white space or a comma between (SVG's
// <number-optional-number>): the second is the first when only one is
// written. Nothing when the text is not that.
std::optional<std::pair<double, double>> number_pair(std::string_view text)
{
    text = trim(text);
    std::size_t used = 0;
    std::optional<double> const first = parse_number_prefix(text, used);
    if (!first)
        return std::nullopt;
    std::string_view rest = text.substr(used);
    bool comma = false;
    while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t' || rest.front() == '\n' || rest.front() == '\r' || (rest.front() == ',' && !comma))) {
        comma = comma || rest.front() == ',';
        rest.remove_prefix(1);
    }
    if (rest.empty())
        return comma ? std::nullopt : std::optional(std::pair { *first, *first });
    std::optional<double> const second = parse_number_prefix(rest, used);
    if (!second || used != rest.size())
        return std::nullopt;
    return std::pair { *first, *second };
}

// The items of a list attribute as written: split at white space and
// commas (a list of numbers or lengths), or at the one separator a string
// list has, each item trimmed.
std::vector<std::string> list_items(std::string_view text, bool strings, char separator)
{
    std::vector<std::string> items;
    if (strings && separator == ',') {
        while (!text.empty()) {
            std::size_t const end = text.find(',');
            std::string_view const item = trim(text.substr(0, end));
            if (!item.empty())
                items.emplace_back(item);
            if (end == std::string_view::npos)
                break;
            text.remove_prefix(end + 1);
        }
        return items;
    }
    std::string current;
    for (char const c : text) {
        bool const space = c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
        if (space || (!strings && c == ',')) {
            if (!current.empty())
                items.push_back(std::move(current));
            current.clear();
        } else {
            current += c;
        }
    }
    if (!current.empty())
        items.push_back(std::move(current));
    return items;
}

std::string join_items(std::vector<std::string> const& items, char separator)
{
    std::string text;
    for (std::string const& item : items) {
        if (!text.empty())
            text += separator == ',' ? ", " : " ";
        text += item;
    }
    return text;
}

// ---- the value objects

// What an object over an attribute is.
enum class Kind : std::uint8_t {
    AnimatedLength,
    Length,
    AnimatedNumber,
    AnimatedString,
    AnimatedEnumeration,
    AnimatedRect,
    AnimatedTransformList,
    TransformList,
    Transform,
    AnimatedPreserveAspectRatio,
    PreserveAspectRatio,
    PointList,
    AnimatedBoolean,
    AnimatedInteger,
    AnimatedNumberList,
    NumberList,
    AnimatedLengthList,
    LengthList,
    StringList,
    AnimatedAngle,
    Angle,
};

struct EnumTable {
    std::string_view attribute;
    std::span<std::string_view const> keywords; // index + 1 is the value; 0 is unknown
    int missing; // the value with the attribute absent
};

// An attribute of an element seen as one of the types above; or, with no
// element, a value of its own (createSVGLength, createSVGTransform).
class SvgValueObject final : public ElementBackedObject {
public:
    SvgValueObject(js::Object* prototype, NodeWrapper* the_wrapper, Kind the_kind, std::string the_attribute)
        : ElementBackedObject(prototype, the_wrapper)
        , kind(the_kind)
        , attribute(std::move(the_attribute))
    {
        if (is_list())
            mark_uncacheable();
    }
    bool is_list() const
    {
        return kind == Kind::TransformList || kind == Kind::NumberList || kind == Kind::LengthList || kind == Kind::StringList
            || kind == Kind::PointList;
    }
    // A list's items by index (its supported property indices are 0 to
    // numberOfItems − 1), each what getItem gives.
    std::optional<js::Value> get(js::Interpreter& interpreter, js::PropertyKey const& key, js::Value const& receiver) override
    {
        if (!is_list() || !key.is_index())
            return Object::get(interpreter, key, receiver);
        js::Value const self = js::Value::object(this);
        std::optional<js::Value> const count = Object::get(interpreter, interpreter.key("numberOfItems"), self);
        if (!count)
            return std::nullopt;
        if (!count->is_number() || static_cast<double>(key.as_index()) >= count->as_number())
            return js::Value::undefined();
        std::optional<js::Value> const item = Object::get(interpreter, interpreter.key("getItem"), self);
        if (!item)
            return std::nullopt;
        js::Value const place = js::Value::number(static_cast<double>(key.as_index()));
        return interpreter.call(*item, self, std::span<js::Value const>(&place, 1));
    }
    // list[index] = item is replaceItem(item, index).
    std::optional<bool> set(js::Interpreter& interpreter, js::PropertyKey const& key, js::Value const& value, js::Value const& receiver) override
    {
        if (!is_list() || !key.is_index())
            return Object::set(interpreter, key, value, receiver);
        js::Value const self = js::Value::object(this);
        std::optional<js::Value> const replace = Object::get(interpreter, interpreter.key("replaceItem"), self);
        if (!replace)
            return std::nullopt;
        js::Value const arguments[2] = { value, js::Value::number(static_cast<double>(key.as_index())) };
        if (!interpreter.call(*replace, self, arguments))
            return std::nullopt;
        return true;
    }
    Kind kind;
    std::string attribute;
    bool read_only = false; // an animVal
    double fallback = 0; // a number's or a length's value with the attribute absent
    std::string fallback_text; // a length's, as written (an <svg>'s 100%)
    EnumTable const* table = nullptr;
    std::size_t index = 0; // a transform's place in its list, or a list item's
    // Which number of a pair written in one attribute ("stdDeviation" has
    // two): 1 the first, 2 the second, which is the first when only one is
    // written; 0 for an attribute that is one number.
    int pair = 0;
    // An item of a list attribute (a number list's SVGNumber, a length
    // list's SVGLength), at `index`.
    bool in_list = false;
    // What separates a string list's items when it is written.
    char separator = ' ';
    // A detached value: a length, a number or a transform of its own.
    Length own_length;
    double own_number = 0;
    int own_type = 1; // a transform's
    svg::Matrix own_matrix;
    double own_angle = 0;
    std::vector<double> own_values; // a transform's numbers as they were set; empty for one made from a matrix
};

std::optional<SvgValueObject*> this_value_object(js::Interpreter& interp, js::Value const& this_value, Kind kind)
{
    if (this_value.is_object()) {
        if (auto* object = dynamic_cast<SvgValueObject*>(this_value.as_object()); object && object->kind == kind)
            return object;
    }
    interp.throw_type_error("Illegal invocation");
    return std::nullopt;
}

std::string attribute_text(dom::Element const& element, std::string_view name)
{
    dom::Attr const* const attr = element.find_attribute(name);
    return attr ? attr->value : std::string();
}

bool has_attribute(dom::Element const& element, std::string_view name)
{
    return element.find_attribute(name) != nullptr;
}

// An attribute as the element's SMIL animations have it at this moment:
// what an animVal reads. Nullopt when none animates it, and the animVal is
// the base value. An attribute that is a property (a rect's width) is
// animated in the element's computed style and read from there.
std::optional<std::string> animated_text(Realm::Internals& in, dom::Element const& element, std::string_view name)
{
    if (!element.document().smil)
        return std::nullopt;
    svg::SmilTimeline const& timeline = *svg::SmilTimeline::find(element.document());
    if (std::optional<std::string_view> const text = timeline.animated_value(element, name))
        return std::string(*text);
    std::vector<svg::SmilSandwich> const* const sandwiches = timeline.property_sandwiches(element);
    if (!sandwiches)
        return std::nullopt;
    for (svg::SmilSandwich const& sandwich : *sandwiches) {
        if (sandwich.attribute != name)
            continue;
        css::ComputedStyle const* const style = in.hooks.computed_style ? in.hooks.computed_style(element) : nullptr;
        css::AnimatableProperty const* const property = css::animatable_property(name);
        if (!style || !property)
            return std::nullopt;
        std::optional<css::AnimatedValue> const value = css::read_animated(*property, *style);
        if (!value)
            return std::nullopt;
        // A length with a percentage in it, in user units.
        if (value->kind == css::AnimatedValue::Kind::Length && value->percent != 0) {
            Length whole { value->percent, unit::percentage };
            return number_text(value->px + user_units(whole, direction_of(name), length_context(in, element)));
        }
        return css::serialize_animated(*property, *value);
    }
    return std::nullopt;
}

std::string attribute_text(Realm::Internals& in, dom::Element const& element, std::string_view name, bool animated)
{
    if (animated) {
        if (std::optional<std::string> text = animated_text(in, element, name))
            return std::move(*text);
    }
    return attribute_text(element, name);
}

bool has_attribute(Realm::Internals& in, dom::Element const& element, std::string_view name, bool animated)
{
    return has_attribute(element, name) || (animated && animated_text(in, element, name).has_value());
}

// The same for a value object, whose animVal objects are the read-only ones.
std::string attribute_text(SvgValueObject const& object, dom::Element const& element)
{
    if (object.read_only && object.wrapper)
        return attribute_text(object.wrapper->realm().internals(), element, object.attribute, true);
    return attribute_text(element, object.attribute);
}

bool has_attribute(SvgValueObject const& object, dom::Element const& element)
{
    if (object.read_only && object.wrapper)
        return has_attribute(object.wrapper->realm().internals(), element, object.attribute, true);
    return has_attribute(element, object.attribute);
}

// The [SameObject] child of a value object or of an element: made once with
// the realm's interface, kept on the element's wrapper by key.
SvgValueObject* kept_value(Realm::Internals& in, NodeWrapper& wrapper, std::string const& key, std::string_view interface, Kind kind,
    std::string const& attribute)
{
    if (js::Object* const kept = wrapper.same_object(key))
        return static_cast<SvgValueObject*>(kept);
    js::Interpreter::Roots const roots(in.interpreter);
    in.interpreter.root(js::Value::object(&wrapper));
    auto* made = in.interpreter.heap().allocate<SvgValueObject>(wrapper.realm().internals().prototype(interface), &wrapper, kind, attribute);
    wrapper.keep_same_object(key, made);
    return made;
}

Native no_modification(js::Interpreter& interp)
{
    return internals_of(interp).throw_dom_exception("NoModificationAllowedError", "An animVal cannot be modified.");
}

// -- SVGLength

Length length_of(SvgValueObject const& object)
{
    if (object.in_list) {
        dom::Element const* const element = object.element();
        std::vector<std::string> const items = element ? list_items(attribute_text(object, *element), false, ' ') : std::vector<std::string> {};
        return object.index < items.size() ? parse_length(items[object.index]).value_or(Length {}) : Length {};
    }
    if (dom::Element const* const element = object.element()) {
        if (std::optional<Length> const parsed = parse_length(attribute_text(object, *element)); parsed && has_attribute(object, *element))
            return *parsed;
        if (!object.fallback_text.empty())
            return parse_length(object.fallback_text).value_or(Length {});
        return Length { object.fallback, unit::number };
    }
    return object.own_length;
}

double length_value(Realm::Internals& in, SvgValueObject const& object)
{
    Length const length = length_of(object);
    dom::Element const* const element = object.element();
    if (!element)
        return user_units(length, Direction::Horizontal, LengthContext {});
    return user_units(length, direction_of(object.attribute), length_context(in, *element));
}

Native write_length(Realm::Internals& in, SvgValueObject& object, Length const& length)
{
    if (object.read_only)
        return no_modification(in.interpreter);
    if (object.in_list) {
        if (dom::Element* const element = object.element()) {
            std::vector<std::string> items = list_items(attribute_text(*element, object.attribute), false, ' ');
            if (object.index < items.size()) {
                items[object.index] = serialize(length);
                set_attribute(in, *element, object.attribute, join_items(items, ' '));
            }
        }
        return js::Value::undefined();
    }
    if (dom::Element* const element = object.element())
        set_attribute(in, *element, object.attribute, serialize(length));
    else
        object.own_length = length;
    return js::Value::undefined();
}

// -- transforms (§8.5)

constexpr int transform_matrix = 1;
constexpr int transform_translate = 2;
constexpr int transform_scale = 3;
constexpr int transform_rotate = 4;
constexpr int transform_skew_x = 5;
constexpr int transform_skew_y = 6;

struct TransformItem {
    int type = transform_matrix;
    std::vector<double> values; // as written
};

svg::Matrix item_matrix(TransformItem const& item)
{
    auto const at = [&](std::size_t i, double fallback) { return i < item.values.size() ? item.values[i] : fallback; };
    switch (item.type) {
    case transform_translate:
        return svg::Matrix::translate(static_cast<float>(at(0, 0)), static_cast<float>(at(1, 0)));
    case transform_scale:
        return svg::Matrix::scale(static_cast<float>(at(0, 1)), static_cast<float>(at(1, at(0, 1))));
    case transform_rotate: {
        svg::Matrix const rotation = svg::Matrix::rotate(static_cast<float>(at(0, 0)));
        if (item.values.size() >= 3) {
            float const cx = static_cast<float>(item.values[1]);
            float const cy = static_cast<float>(item.values[2]);
            return svg::Matrix::translate(-cx, -cy).then(rotation).then(svg::Matrix::translate(cx, cy));
        }
        return rotation;
    }
    case transform_skew_x:
        return svg::Matrix::skew_x(static_cast<float>(at(0, 0)));
    case transform_skew_y:
        return svg::Matrix::skew_y(static_cast<float>(at(0, 0)));
    default:
        return svg::Matrix { static_cast<float>(at(0, 1)), static_cast<float>(at(1, 0)), static_cast<float>(at(2, 0)),
            static_cast<float>(at(3, 1)), static_cast<float>(at(4, 0)), static_cast<float>(at(5, 0)) };
    }
}

// The transform list microsyntax (§8.5): an empty list for anything wrong,
// as the browsers read an invalid attribute.
std::vector<TransformItem> parse_transform_items(std::string_view text)
{
    std::vector<TransformItem> items;
    std::size_t i = 0;
    auto const skip = [&] {
        while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '\n' || text[i] == '\r' || text[i] == ','))
            ++i;
    };
    constexpr std::pair<std::string_view, int> names[] = { { "matrix", transform_matrix }, { "translate", transform_translate },
        { "scale", transform_scale }, { "rotate", transform_rotate }, { "skewX", transform_skew_x }, { "skewY", transform_skew_y } };
    skip();
    while (i < text.size()) {
        int type = 0;
        for (auto const& [name, kind] : names) {
            if (text.substr(i, name.size()) == name) {
                type = kind;
                i += name.size();
                break;
            }
        }
        if (type == 0)
            return {};
        while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '\n' || text[i] == '\r'))
            ++i;
        if (i >= text.size() || text[i] != '(')
            return {};
        ++i;
        TransformItem item;
        item.type = type;
        for (;;) {
            skip();
            if (i < text.size() && text[i] == ')') {
                ++i;
                break;
            }
            std::size_t used = 0;
            std::optional<double> const number = parse_number_prefix(text.substr(i), used);
            if (!number)
                return {};
            item.values.push_back(*number);
            i += used;
        }
        std::size_t const count = item.values.size();
        bool const valid = (type == transform_matrix && count == 6) || ((type == transform_translate || type == transform_scale) && (count == 1 || count == 2))
            || (type == transform_rotate && (count == 1 || count == 3)) || ((type == transform_skew_x || type == transform_skew_y) && count == 1);
        if (!valid)
            return {};
        items.push_back(std::move(item));
        skip();
    }
    return items;
}

std::string serialize_items(std::vector<TransformItem> const& items)
{
    constexpr std::string_view names[] = { "", "matrix", "translate", "scale", "rotate", "skewX", "skewY" };
    std::string out;
    for (TransformItem const& item : items) {
        if (!out.empty())
            out += ' ';
        out += names[item.type];
        out += '(';
        for (std::size_t k = 0; k < item.values.size(); ++k) {
            if (k > 0)
                out += ' ';
            out += number_text(item.values[k]);
        }
        out += ')';
    }
    return out;
}

TransformItem matrix_item(svg::Matrix const& m)
{
    return TransformItem { transform_matrix, { static_cast<double>(m.a), static_cast<double>(m.b), static_cast<double>(m.c), static_cast<double>(m.d), static_cast<double>(m.e), static_cast<double>(m.f) } };
}

// A transform's own data: its type, matrix and angle.
struct TransformData {
    int type = transform_matrix;
    svg::Matrix matrix;
    double angle = 0;
};

TransformData data_of(TransformItem const& item)
{
    TransformData data;
    data.type = item.type;
    data.matrix = item_matrix(item);
    if (item.type == transform_rotate || item.type == transform_skew_x || item.type == transform_skew_y)
        data.angle = item.values.empty() ? 0 : item.values[0];
    return data;
}

std::optional<TransformData> transform_data(SvgValueObject const& object)
{
    if (dom::Element const* const element = object.element()) {
        std::vector<TransformItem> const items = parse_transform_items(attribute_text(object, *element));
        if (object.index >= items.size())
            return std::nullopt;
        return data_of(items[object.index]);
    }
    return TransformData { object.own_type, object.own_matrix, object.own_angle };
}

// Writes one item of a transform, in its list or of its own.
Native write_transform(Realm::Internals& in, SvgValueObject& object, TransformItem const& item)
{
    if (object.read_only)
        return no_modification(in.interpreter);
    if (dom::Element* const element = object.element()) {
        std::vector<TransformItem> items = parse_transform_items(attribute_text(*element, object.attribute));
        if (object.index < items.size()) {
            items[object.index] = item;
            set_attribute(in, *element, object.attribute, serialize_items(items));
        }
        return js::Value::undefined();
    }
    TransformData const data = data_of(item);
    object.own_type = data.type;
    object.own_matrix = data.matrix;
    object.own_angle = data.angle;
    object.own_values = item.values;
    return js::Value::undefined();
}

Matrix2D to_2d(svg::Matrix const& m)
{
    return Matrix2D { static_cast<double>(m.a), static_cast<double>(m.b), static_cast<double>(m.c), static_cast<double>(m.d), static_cast<double>(m.e), static_cast<double>(m.f) };
}

svg::Matrix from_2d(Matrix2D const& m)
{
    return svg::Matrix { static_cast<float>(m.a), static_cast<float>(m.b), static_cast<float>(m.c), static_cast<float>(m.d),
        static_cast<float>(m.e), static_cast<float>(m.f) };
}

SvgValueObject* new_transform(Realm::Internals& in, NodeWrapper* wrapper, std::string const& attribute, std::size_t index, bool read_only)
{
    auto* made = in.interpreter.heap().allocate<SvgValueObject>(in.prototype("SVGTransform"), wrapper, Kind::Transform, attribute);
    made->index = index;
    made->read_only = read_only;
    return made;
}

// A transform object passed in (appendItem, initialize): its data.
std::optional<TransformItem> item_from(js::Interpreter& interp, js::Value const& value)
{
    if (value.is_object()) {
        if (auto const* object = dynamic_cast<SvgValueObject const*>(value.as_object()); object && object->kind == Kind::Transform) {
            // One of a list: that item as its list has it. One of its own:
            // its kind and the numbers it was set with.
            if (dom::Element const* const element = object->element()) {
                std::vector<TransformItem> const items = parse_transform_items(attribute_text(*object, *element));
                if (object->index < items.size())
                    return items[object->index];
            } else if (!object->own_values.empty()) {
                return TransformItem { object->own_type, object->own_values };
            } else {
                svg::Matrix const& m = object->own_matrix;
                switch (object->own_type) {
                case transform_translate:
                    return TransformItem { transform_translate, { static_cast<double>(m.e), static_cast<double>(m.f) } };
                case transform_scale:
                    return TransformItem { transform_scale, { static_cast<double>(m.a), static_cast<double>(m.d) } };
                case transform_rotate:
                case transform_skew_x:
                case transform_skew_y:
                    return TransformItem { object->own_type, { object->own_angle } };
                default:
                    return matrix_item(m);
                }
            }
        }
    }
    interp.throw_type_error("The value is not of type 'SVGTransform'.");
    return std::nullopt;
}

// ---- enumerations

constexpr std::string_view unit_keywords[] = { "userSpaceOnUse", "objectBoundingBox" };
constexpr std::string_view spread_keywords[] = { "pad", "reflect", "repeat" };
constexpr std::string_view length_adjust_keywords[] = { "spacing", "spacingAndGlyphs" };
constexpr std::string_view marker_unit_keywords[] = { "userSpaceOnUse", "strokeWidth" };
constexpr std::string_view method_keywords[] = { "align", "stretch" };
constexpr std::string_view spacing_keywords[] = { "auto", "exact" };

EnumTable const units_user_space { "", unit_keywords, 1 };
EnumTable const units_bounding_box { "", unit_keywords, 2 };
EnumTable const spread_method { "spreadMethod", spread_keywords, 1 };
EnumTable const length_adjust { "lengthAdjust", length_adjust_keywords, 1 };
EnumTable const marker_units { "markerUnits", marker_unit_keywords, 2 };
EnumTable const text_path_method { "method", method_keywords, 1 };
EnumTable const text_path_spacing { "spacing", spacing_keywords, 2 };

// The filter primitives' enumerations (Filter Effects §9), and a marker's
// orientation.
constexpr std::string_view blend_keywords[] = { "normal", "multiply", "screen", "darken", "lighten", "overlay", "color-dodge",
    "color-burn", "hard-light", "soft-light", "difference", "exclusion", "hue", "saturation", "color", "luminosity" };
constexpr std::string_view color_matrix_keywords[] = { "matrix", "saturate", "hueRotate", "luminanceToAlpha" };
constexpr std::string_view transfer_keywords[] = { "identity", "table", "discrete", "linear", "gamma" };
constexpr std::string_view composite_keywords[] = { "over", "in", "out", "atop", "xor", "arithmetic" };
constexpr std::string_view edge_keywords[] = { "duplicate", "wrap", "none" };
constexpr std::string_view channel_keywords[] = { "R", "G", "B", "A" };
constexpr std::string_view morphology_keywords[] = { "erode", "dilate" };
constexpr std::string_view turbulence_keywords[] = { "fractalNoise", "turbulence" };
constexpr std::string_view stitch_keywords[] = { "stitch", "noStitch" };
constexpr std::string_view orient_keywords[] = { "auto", "0", "auto-start-reverse" };

EnumTable const blend_mode { "mode", blend_keywords, 1 };
EnumTable const color_matrix_type { "type", color_matrix_keywords, 1 };
EnumTable const transfer_type { "type", transfer_keywords, 1 };
EnumTable const composite_operator { "operator", composite_keywords, 1 };
EnumTable const edge_duplicate { "edgeMode", edge_keywords, 1 };
EnumTable const edge_none { "edgeMode", edge_keywords, 3 };
EnumTable const channel_selector { "", channel_keywords, 4 };
EnumTable const morphology_operator { "operator", morphology_keywords, 1 };
EnumTable const turbulence_type { "type", turbulence_keywords, 2 };
EnumTable const stitch_tiles { "stitchTiles", stitch_keywords, 2 };
EnumTable const marker_orient { "orient", orient_keywords, 2 };

int enumeration_value(SvgValueObject const& object, bool animated = false)
{
    dom::Element const* const element = object.element();
    if (!element || !object.wrapper)
        return object.table->missing;
    Realm::Internals& in = object.wrapper->realm().internals();
    if (!has_attribute(in, *element, object.attribute, animated))
        return object.table->missing;
    std::string const text = attribute_text(in, *element, object.attribute, animated);
    if (object.table == &marker_orient) {
        // orient: auto, auto-start-reverse (which the interface has no
        // settled number for: unknown), or an angle.
        std::string_view const trimmed = trim(text);
        if (trimmed == "auto")
            return 1;
        if (trimmed == "auto-start-reverse")
            return 3;
        return 2;
    }
    for (std::size_t i = 0; i < object.table->keywords.size(); ++i) {
        if (text == object.table->keywords[i])
            return static_cast<int>(i) + 1;
    }
    return object.table->missing;
}

// ---- preserveAspectRatio (§8.6)

constexpr std::string_view align_keywords[] = { "none", "xMinYMin", "xMidYMin", "xMaxYMin", "xMinYMid", "xMidYMid", "xMaxYMid",
    "xMinYMax", "xMidYMax", "xMaxYMax" };

std::pair<int, int> aspect_ratio_of(SvgValueObject const& object)
{
    dom::Element const* const element = object.element();
    std::string const text = element ? std::string(trim(attribute_text(object, *element))) : std::string();
    int align = 6; // xMidYMid
    int meet_or_slice = 1; // meet
    std::size_t const space = text.find(' ');
    std::string_view const first = space == std::string::npos ? std::string_view(text) : std::string_view(text).substr(0, space);
    std::string_view const second = space == std::string::npos ? std::string_view() : trim(std::string_view(text).substr(space + 1));
    for (std::size_t i = 0; i < std::size(align_keywords); ++i) {
        if (first == align_keywords[i])
            align = static_cast<int>(i) + 1;
    }
    if (second == "slice")
        meet_or_slice = 2;
    return { align, meet_or_slice };
}

// ---- the geometry methods

Native bbox_of(Realm::Internals& in, dom::Element& element, svg::BoxOptions const& options = {})
{
    // What is not rendered (inside a <defs>, display: none) has no box.
    std::optional<Placement> const placement = svg::in_never_rendered(element) ? std::nullopt : place(in, element);
    if (!placement)
        return make_rect(in, 0, 0, 0, 0);
    svg::Box const box = svg::bounding_box(element, placement->space, style_lookup(in), options);
    return make_rect(in, static_cast<double>(box.left), static_cast<double>(box.top), static_cast<double>(box.right - box.left), static_cast<double>(box.bottom - box.top));
}

std::optional<svg::Path> path_of(Realm::Internals& in, dom::Element const& element)
{
    std::optional<Placement> const placement = place(in, element);
    svg::UserSpace space;
    if (placement)
        space = placement->space;
    return svg::geometry_of(element, space, style_lookup(in));
}

std::optional<std::pair<double, double>> scroll_of(Realm::Internals& in)
{
    if (!in.hooks.scroll_position)
        return std::pair { 0.0, 0.0 };
    std::pair<int, int> const scroll = in.hooks.scroll_position(*in.document);
    return std::pair { static_cast<double>(scroll.first), static_cast<double>(scroll.second) };
}

// getScreenCTM: the CTM, then the outermost <svg>'s place in the viewport.
std::optional<svg::Matrix> screen_ctm(Realm::Internals& in, dom::Element const& element)
{
    std::optional<Placement> const placement = place(in, element);
    if (!placement)
        return std::nullopt;
    std::pair<double, double> const scroll = *scroll_of(in);
    return placement->space.ctm.then(svg::Matrix::translate(static_cast<float>(static_cast<double>(placement->box.x) - scroll.first),
        static_cast<float>(static_cast<double>(placement->box.y) - scroll.second)));
}

// The text an element holds, its descendants' in order, and its length in
// UTF-16 code units, which is what a character count means here.
void gather_text(dom::Node const& node, std::string& out)
{
    for (dom::Node const* child : node.children()) {
        if (child->is_text())
            out += static_cast<dom::Text const&>(*child).data;
        else if (child->is_element())
            gather_text(*child, out);
    }
}

std::size_t utf16_length(std::string const& utf8)
{
    std::size_t units = 0;
    for (std::size_t i = 0; i < utf8.size(); ++i) {
        unsigned char const c = static_cast<unsigned char>(utf8[i]);
        if ((c & 0xC0) == 0x80)
            continue;
        units += c >= 0xF0 ? 2 : 1;
    }
    return units;
}

// ---- lists of numbers, lengths and strings (§4.6.5 to §4.6.9)

// An SVGNumber's value: a list item's as the attribute has it, else its own.
double number_of(SvgValueObject const& object)
{
    if (!object.in_list)
        return object.own_number;
    dom::Element const* const element = object.element();
    std::vector<std::string> const items = element ? list_items(attribute_text(object, *element), false, ' ') : std::vector<std::string> {};
    std::size_t used = 0;
    return object.index < items.size() ? parse_number_prefix(items[object.index], used).value_or(0) : 0;
}

// A list's items as written; a list of numbers or of lengths with an item
// that is neither is no list at all (§4.2.3: the attribute is in error).
std::vector<std::string> items_of(SvgValueObject const& list)
{
    dom::Element const* const element = list.element();
    if (!element)
        return {};
    std::vector<std::string> items = list_items(attribute_text(list, *element), list.kind == Kind::StringList, list.separator);
    for (std::string const& item : items) {
        std::size_t used = 0;
        if (list.kind == Kind::NumberList && (!parse_number_prefix(item, used) || used != item.size()))
            return {};
        if (list.kind == Kind::LengthList && !parse_length(item))
            return {};
    }
    return items;
}

// The object for a list's item: a string itself, an SVGNumber or an
// SVGLength over the item's place, the same object each time it is asked
// for.
js::Value item_object(Realm::Internals& in, SvgValueObject& list, std::size_t index, std::vector<std::string> const& items)
{
    if (list.kind == Kind::StringList)
        return in.string(items[index]);
    bool const numbers = list.kind == Kind::NumberList;
    std::string const key = "svg:" + list.attribute + (list.read_only ? ":anim" : ":base") + ":item:" + std::to_string(index);
    SvgValueObject* const item = kept_value(in, *list.wrapper, key, numbers ? "SVGNumber" : "SVGLength", numbers ? Kind::AnimatedNumber : Kind::Length, list.attribute);
    item->in_list = true;
    item->index = index;
    item->read_only = list.read_only;
    return js::Value::object(item);
}

// What a script hands a list to hold, as the item it is written as: an
// SVGNumber's or an SVGLength's value, any string.
std::optional<std::string> item_text(js::Interpreter& interp, SvgValueObject const& list, js::Value const& value)
{
    Realm::Internals& in = internals_of(interp);
    if (list.kind == Kind::StringList)
        return in.to_utf8(value);
    auto* const object = value.is_object() ? dynamic_cast<SvgValueObject*>(value.as_object()) : nullptr;
    if (list.kind == Kind::NumberList && object && object->kind == Kind::AnimatedNumber && object->table == nullptr && (object->in_list || !object->wrapper))
        return number_text(number_of(*object));
    if (list.kind == Kind::LengthList && object && object->kind == Kind::Length)
        return serialize(length_of(*object));
    interp.throw_type_error(list.kind == Kind::NumberList ? "The item is not an SVGNumber." : "The item is not an SVGLength.");
    return std::nullopt;
}

// A value of its own holding what an item held: what removeItem returns.
js::Value detached_item(Realm::Internals& in, SvgValueObject const& list, std::string const& text)
{
    if (list.kind == Kind::StringList)
        return in.string(text);
    bool const numbers = list.kind == Kind::NumberList;
    auto* const made = in.interpreter.heap().allocate<SvgValueObject>(in.prototype(numbers ? "SVGNumber" : "SVGLength"), nullptr,
        numbers ? Kind::AnimatedNumber : Kind::Length, std::string());
    std::size_t used = 0;
    if (numbers)
        made->own_number = parse_number_prefix(text, used).value_or(0);
    else
        made->own_length = parse_length(text).value_or(Length {});
    return js::Value::object(made);
}

void install_list(Realm::Internals& in, std::string_view name, Kind kind)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Object* const list = define_interface(in, name, nullptr);
    for (std::string_view const member : { "numberOfItems", "length" }) {
        define_getter(in, *list, member, [kind](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, kind);
            if (!self)
                return std::nullopt;
            return js::Value::number(static_cast<double>(items_of(**self).size()));
        });
    }
    // What changes the list: `change` is given the items and answers with
    // what the operation returns, or throws.
    auto const write = [](Realm::Internals& internals, SvgValueObject& self, std::vector<std::string> const& items) {
        if (dom::Element* const element = self.element())
            set_attribute(internals, *element, self.attribute, join_items(items, self.separator));
    };
    define_operation(interpreter, *list, "clear", 0, [kind, write](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, kind);
        if (!self)
            return std::nullopt;
        if ((*self)->read_only)
            return no_modification(interp);
        write(internals_of(interp), **self, {});
        return js::Value::undefined();
    });
    define_operation(interpreter, *list, "getItem", 1, [kind](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, kind);
        if (!self)
            return std::nullopt;
        std::optional<std::uint32_t> const index = interp.to_uint32(js::argument(args, 0));
        if (!index)
            return std::nullopt;
        Realm::Internals& internals = internals_of(interp);
        std::vector<std::string> const items = items_of(**self);
        if (*index >= items.size())
            return internals.throw_dom_exception("IndexSizeError", "The index provided is greater than or equal to the number of items.");
        return item_object(internals, **self, *index, items);
    });
    // initialize, appendItem: one item; insertItemBefore, replaceItem: an item and a place.
    for (std::string_view const member : { "initialize", "appendItem", "insertItemBefore", "replaceItem" }) {
        bool const placed = member == "insertItemBefore" || member == "replaceItem";
        define_operation(interpreter, *list, member, placed ? 2 : 1, [kind, write, member = std::string(member), placed](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, kind);
            if (!self)
                return std::nullopt;
            if (args.size() < (placed ? 2u : 1u))
                return interp.throw_type_error("Not enough arguments.");
            Realm::Internals& internals = internals_of(interp);
            if ((*self)->read_only)
                return no_modification(interp);
            std::optional<std::string> text = item_text(interp, **self, args[0]);
            if (!text)
                return std::nullopt;
            std::vector<std::string> items = member == "initialize" ? std::vector<std::string> {} : items_of(**self);
            std::size_t at = items.size();
            if (placed) {
                std::optional<std::uint32_t> const index = interp.to_uint32(args[1]);
                if (!index)
                    return std::nullopt;
                if (member == "replaceItem") {
                    if (*index >= items.size())
                        return internals.throw_dom_exception("IndexSizeError", "The index provided is greater than or equal to the number of items.");
                    at = *index;
                    items[at] = std::move(*text);
                } else {
                    at = std::min<std::size_t>(*index, items.size());
                    items.insert(items.begin() + static_cast<std::ptrdiff_t>(at), std::move(*text));
                }
            } else {
                items.push_back(std::move(*text));
            }
            write(internals, **self, items);
            return item_object(internals, **self, at, items);
        });
    }
    define_operation(interpreter, *list, "removeItem", 1, [kind, write](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, kind);
        if (!self)
            return std::nullopt;
        std::optional<std::uint32_t> const index = interp.to_uint32(js::argument(args, 0));
        if (!index)
            return std::nullopt;
        Realm::Internals& internals = internals_of(interp);
        if ((*self)->read_only)
            return no_modification(interp);
        std::vector<std::string> items = items_of(**self);
        if (*index >= items.size())
            return internals.throw_dom_exception("IndexSizeError", "The index provided is greater than or equal to the number of items.");
        std::string const removed = std::move(items[*index]);
        items.erase(items.begin() + static_cast<std::ptrdiff_t>(*index));
        write(internals, **self, items);
        return detached_item(internals, **self, removed);
    });
}

void animated_pair(Realm::Internals& in, js::Object& prototype, Kind animated, Kind child, std::string_view child_interface);

void install_lists(Realm::Internals& in)
{
    install_list(in, "SVGNumberList", Kind::NumberList);
    install_list(in, "SVGLengthList", Kind::LengthList);
    install_list(in, "SVGStringList", Kind::StringList);
    animated_pair(in, *define_interface(in, "SVGAnimatedNumberList", nullptr), Kind::AnimatedNumberList, Kind::NumberList, "SVGNumberList");
    animated_pair(in, *define_interface(in, "SVGAnimatedLengthList", nullptr), Kind::AnimatedLengthList, Kind::LengthList, "SVGLengthList");
}

// ---- angles (§4.6.3): a marker's orient, or a value of its own

struct Angle {
    double number = 0;
    int unit = 1; // SVG_ANGLETYPE_UNSPECIFIED; 2 deg, 3 rad, 4 grad
};

constexpr std::string_view angle_suffixes[] = { "", "", "deg", "rad", "grad" };

std::optional<Angle> parse_angle(std::string_view text)
{
    text = trim(text);
    std::size_t used = 0;
    std::optional<double> const number = parse_number_prefix(text, used);
    if (!number)
        return std::nullopt;
    std::string_view const rest = text.substr(used);
    if (rest.empty())
        return Angle { *number, 1 };
    for (int unit = 2; unit <= 4; ++unit) {
        if (rest == angle_suffixes[unit])
            return Angle { *number, unit };
    }
    return std::nullopt;
}

double degrees_per(int unit)
{
    return unit == 3 ? 180.0 / 3.14159265358979323846 : unit == 4 ? 0.9 : 1.0;
}

Angle angle_of(SvgValueObject const& object)
{
    if (dom::Element const* const element = object.element())
        return parse_angle(attribute_text(object, *element)).value_or(Angle {});
    return Angle { object.own_number, object.own_type };
}

Native write_angle(Realm::Internals& in, SvgValueObject& object, Angle const& angle)
{
    if (object.read_only)
        return no_modification(in.interpreter);
    if (dom::Element* const element = object.element()) {
        set_attribute(in, *element, object.attribute, number_text(angle.number) + std::string(angle_suffixes[angle.unit]));
    } else {
        object.own_number = angle.number;
        object.own_type = angle.unit;
    }
    return js::Value::undefined();
}

void install_angle(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Object* const angle_proto = define_interface(in, "SVGAngle", nullptr);
    js::Value const constructor = *interpreter.get(*interpreter.global(), interpreter.key("SVGAngle"));
    for (auto const& [name, value] : { std::pair { "SVG_ANGLETYPE_UNKNOWN", 0 }, std::pair { "SVG_ANGLETYPE_UNSPECIFIED", 1 },
             std::pair { "SVG_ANGLETYPE_DEG", 2 }, std::pair { "SVG_ANGLETYPE_RAD", 3 }, std::pair { "SVG_ANGLETYPE_GRAD", 4 } }) {
        angle_proto->put(interpreter.key(name), js::Value::number(value), js::Enumerable);
        constructor.as_object()->put(interpreter.key(name), js::Value::number(value), js::Enumerable);
    }
    define_getter(in, *angle_proto, "unitType", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::Angle);
        if (!self)
            return std::nullopt;
        return js::Value::number(angle_of(**self).unit);
    });
    for (bool const specified : { false, true }) {
        define_getter(
            in, *angle_proto, specified ? "valueInSpecifiedUnits" : "value",
            [specified](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::Angle);
                if (!self)
                    return std::nullopt;
                Angle const angle = angle_of(**self);
                return js::Value::number(specified ? angle.number : angle.number * degrees_per(angle.unit));
            },
            [specified](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::Angle);
                if (!self)
                    return std::nullopt;
                std::optional<double> const number = interp.to_number(js::argument(args, 0));
                if (!number)
                    return std::nullopt;
                if (!std::isfinite(*number))
                    return interp.throw_type_error("The provided value is non-finite.");
                Angle angle = angle_of(**self);
                angle.number = specified ? *number : *number / degrees_per(angle.unit);
                return write_angle(internals_of(interp), **self, angle);
            });
    }
    define_getter(
        in, *angle_proto, "valueAsString",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::Angle);
            if (!self)
                return std::nullopt;
            Angle const angle = angle_of(**self);
            return internals_of(interp).string(number_text(angle.number) + std::string(angle_suffixes[angle.unit]));
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::Angle);
            if (!self)
                return std::nullopt;
            Realm::Internals& internals = internals_of(interp);
            std::optional<std::string> const text = internals.to_utf8(js::argument(args, 0));
            if (!text)
                return std::nullopt;
            std::optional<Angle> const parsed = parse_angle(*text);
            if (!parsed)
                return internals.throw_dom_exception("SyntaxError", "The value is not an angle.");
            return write_angle(internals, **self, *parsed);
        });
    for (bool const convert : { false, true }) {
        define_operation(interpreter, *angle_proto, convert ? "convertToSpecifiedUnits" : "newValueSpecifiedUnits", convert ? 1 : 2,
            [convert](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::Angle);
                if (!self)
                    return std::nullopt;
                if (args.size() < (convert ? 1u : 2u))
                    return interp.throw_type_error("Not enough arguments.");
                std::optional<std::uint32_t> const unit = interp.to_uint32(args[0]);
                if (!unit)
                    return std::nullopt;
                Realm::Internals& internals = internals_of(interp);
                Angle angle = angle_of(**self);
                std::uint32_t const type = *unit & 0xFFFFu;
                if (convert) {
                    if (type < 1 || type > 4)
                        return internals.throw_dom_exception("NotSupportedError", "The unit type is not one an angle has.");
                    angle.number = angle.number * degrees_per(angle.unit) / degrees_per(static_cast<int>(type));
                } else {
                    std::optional<double> const number = interp.to_number(args[1]);
                    if (!number)
                        return std::nullopt;
                    if (!std::isfinite(*number))
                        return interp.throw_type_error("The provided value is non-finite.");
                    if (type < 1 || type > 4)
                        return internals.throw_dom_exception("NotSupportedError", "The unit type is not one an angle has.");
                    angle.number = *number;
                }
                angle.unit = static_cast<int>(type);
                return write_angle(internals, **self, angle);
            });
    }
    animated_pair(in, *define_interface(in, "SVGAnimatedAngle", nullptr), Kind::AnimatedAngle, Kind::Angle, "SVGAngle");
}

// ---- installing

js::Object* interface(Realm::Internals& in, std::string_view name, std::string_view parent)
{
    return define_interface(in, name, in.prototype(parent));
}

// An SVGAnimated* attribute of an element: the one object for it, kept.
template<Kind kind>
void animated_attribute(Realm::Internals& in, js::Object& prototype, std::string_view name, std::string_view attribute,
    std::string_view interface_name, double fallback = 0, std::string_view fallback_text = {}, EnumTable const* table = nullptr,
    int pair = 0, char separator = ' ')
{
    std::string const key = "svg:" + std::string(name);
    std::string const attribute_name(attribute);
    std::string const interface_string(interface_name);
    std::string const fallback_string(fallback_text);
    element_getter(in, prototype, name, [key, attribute_name, interface_string, fallback, fallback_string, table, pair, separator](Realm::Internals& internals, dom::Element& e) -> Native {
        NodeWrapper& wrapper = wrapper_for(internals, e);
        SvgValueObject* const object = kept_value(internals, wrapper, key, interface_string, kind, attribute_name);
        object->fallback = fallback;
        object->fallback_text = fallback_string;
        object->table = table;
        object->pair = pair;
        object->separator = separator;
        // (A polygon's animatedPoints: its points as they are animated.)
        object->read_only = key == "svg:animatedPoints";
        return js::Value::object(object);
    });
}

void lengths(Realm::Internals& in, js::Object& prototype, std::initializer_list<std::string_view> names)
{
    for (std::string_view const name : names)
        animated_attribute<Kind::AnimatedLength>(in, prototype, name, name, "SVGAnimatedLength");
}

// The same for attributes that read as something other than 0 when absent:
// each name with what it reads as.
void lengths(Realm::Internals& in, js::Object& prototype, std::initializer_list<std::pair<std::string_view, std::string_view>> names)
{
    for (auto const& [name, initial] : names)
        animated_attribute<Kind::AnimatedLength>(in, prototype, name, name, "SVGAnimatedLength", 0, initial);
}

// The baseVal and animVal of an animated value: the child object kept on
// the element's wrapper, read-only for animVal.
void animated_pair(Realm::Internals& in, js::Object& prototype, Kind animated, Kind child, std::string_view child_interface)
{
    for (bool const animation : { false, true }) {
        std::string const child_name(child_interface);
        define_getter(in, prototype, animation ? "animVal" : "baseVal",
            [animated, child, child_name, animation](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, animated);
                if (!self)
                    return std::nullopt;
                if (!(*self)->wrapper)
                    return js::Value::null();
                Realm::Internals& internals = internals_of(interp);
                bool const list = child == Kind::TransformList || child == Kind::NumberList || child == Kind::LengthList;
                std::string const key = "svg:" + (*self)->attribute + (animation ? ":anim" : ":base") + (list ? ":list" : "");
                SvgValueObject* const made = kept_value(internals, *(*self)->wrapper, key, child_name, child, (*self)->attribute);
                made->read_only = animation;
                made->fallback = (*self)->fallback;
                made->fallback_text = (*self)->fallback_text;
                return js::Value::object(made);
            });
    }
}

void install_types(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Object* global = interpreter.global();

    // SVGLength (§4.6.2).
    js::Object* length = define_interface(in, "SVGLength", nullptr);
    js::Value const length_constructor = *interpreter.get(*global, interpreter.key("SVGLength"));
    constexpr std::pair<char const*, int> length_types[] = { { "SVG_LENGTHTYPE_UNKNOWN", 0 }, { "SVG_LENGTHTYPE_NUMBER", 1 },
        { "SVG_LENGTHTYPE_PERCENTAGE", 2 }, { "SVG_LENGTHTYPE_EMS", 3 }, { "SVG_LENGTHTYPE_EXS", 4 }, { "SVG_LENGTHTYPE_PX", 5 },
        { "SVG_LENGTHTYPE_CM", 6 }, { "SVG_LENGTHTYPE_MM", 7 }, { "SVG_LENGTHTYPE_IN", 8 }, { "SVG_LENGTHTYPE_PT", 9 }, { "SVG_LENGTHTYPE_PC", 10 } };
    for (auto const& [name, value] : length_types) {
        length->put(interpreter.key(name), js::Value::number(value), js::Enumerable);
        length_constructor.as_object()->put(interpreter.key(name), js::Value::number(value), js::Enumerable);
    }
    define_getter(in, *length, "unitType", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::Length);
        if (!self)
            return std::nullopt;
        return js::Value::number(length_of(**self).unit);
    });
    define_getter(
        in, *length, "value",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::Length);
            if (!self)
                return std::nullopt;
            return js::Value::number(length_value(internals_of(interp), **self));
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::Length);
            if (!self)
                return std::nullopt;
            std::optional<double> const number = interp.to_number(js::argument(args, 0));
            if (!number)
                return std::nullopt;
            if (!std::isfinite(*number))
                return interp.throw_type_error("The provided value is non-finite.");
            // The value in user units, kept in the unit the length has.
            Realm::Internals& internals = internals_of(interp);
            Length current = length_of(**self);
            double const per_unit = current.number != 0 ? length_value(internals, **self) / current.number : 0;
            if (per_unit == 0 || current.unit == unit::number || current.unit == unit::px)
                current = Length { *number, current.unit == unit::px ? unit::px : unit::number };
            else
                current.number = *number / per_unit;
            return write_length(internals, **self, current);
        });
    define_getter(
        in, *length, "valueInSpecifiedUnits",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::Length);
            if (!self)
                return std::nullopt;
            return js::Value::number(length_of(**self).number);
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::Length);
            if (!self)
                return std::nullopt;
            std::optional<double> const number = interp.to_number(js::argument(args, 0));
            if (!number)
                return std::nullopt;
            if (!std::isfinite(*number))
                return interp.throw_type_error("The provided value is non-finite.");
            Length current = length_of(**self);
            current.number = *number;
            return write_length(internals_of(interp), **self, current);
        });
    define_getter(
        in, *length, "valueAsString",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::Length);
            if (!self)
                return std::nullopt;
            return internals_of(interp).string(serialize(length_of(**self)));
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::Length);
            if (!self)
                return std::nullopt;
            Realm::Internals& internals = internals_of(interp);
            std::optional<std::string> const text = internals.to_utf8(js::argument(args, 0));
            if (!text)
                return std::nullopt;
            std::optional<Length> const parsed = parse_length(*text);
            if (!parsed)
                return internals.throw_dom_exception("SyntaxError", "The value provided ('" + *text + "') is invalid.");
            return write_length(internals, **self, *parsed);
        });
    define_operation(interpreter, *length, "newValueSpecifiedUnits", 2, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::Length);
        if (!self)
            return std::nullopt;
        // WebIDL unsigned short: ToUint16 (NaN is 0, out of range wraps).
        std::optional<std::uint32_t> const type_bits = interp.to_uint32(js::argument(args, 0));
        std::optional<double> const type = type_bits ? std::optional<double>(*type_bits & 0xFFFFu) : std::nullopt;
        std::optional<double> const number = type ? interp.to_number(js::argument(args, 1)) : std::nullopt;
        if (!number)
            return std::nullopt;
        if (!std::isfinite(*number))
            return interp.throw_type_error("The provided value is non-finite.");
        if (*type < 1 || *type > 10)
            return internals_of(interp).throw_dom_exception("NotSupportedError", "The unit type is not supported.");
        return write_length(internals_of(interp), **self, Length { *number, static_cast<int>(*type) });
    });
    define_operation(interpreter, *length, "convertToSpecifiedUnits", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::Length);
        if (!self)
            return std::nullopt;
        std::optional<std::uint32_t> const type_bits = interp.to_uint32(js::argument(args, 0));
        if (!type_bits)
            return std::nullopt;
        std::optional<double> const type = static_cast<double>(*type_bits & 0xFFFFu);
        if (*type < 1 || *type > 10)
            return internals_of(interp).throw_dom_exception("NotSupportedError", "The unit type is not supported.");
        Realm::Internals& internals = internals_of(interp);
        double const value = length_value(internals, **self);
        Length const unit_length { 1, static_cast<int>(*type) };
        LengthContext context;
        Direction direction = Direction::Horizontal;
        if (dom::Element const* const element = (*self)->element()) {
            context = length_context(internals, *element);
            direction = direction_of((*self)->attribute);
        }
        double const per_unit = user_units(unit_length, direction, context);
        return write_length(internals, **self, Length { per_unit != 0 ? value / per_unit : 0, static_cast<int>(*type) });
    });

    // SVGAnimatedLength (§4.6.3).
    js::Object* animated_length = define_interface(in, "SVGAnimatedLength", nullptr);
    animated_pair(in, *animated_length, Kind::AnimatedLength, Kind::Length, "SVGLength");

    // SVGAnimatedNumber, SVGAnimatedInteger, SVGAnimatedBoolean: baseVal a
    // primitive over the attribute.
    for (Kind const kind : { Kind::AnimatedNumber, Kind::AnimatedInteger, Kind::AnimatedBoolean }) {
        std::string_view const name = kind == Kind::AnimatedNumber ? "SVGAnimatedNumber" : kind == Kind::AnimatedInteger ? "SVGAnimatedInteger" : "SVGAnimatedBoolean";
        js::Object* animated = define_interface(in, name, nullptr);
        auto const read_as = [kind](bool animation) {
          return [kind, animation](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, kind);
            if (!self)
                return std::nullopt;
            dom::Element const* const element = (*self)->element();
            std::string const text = element
                ? std::string(trim(attribute_text(internals_of(interp), *element, (*self)->attribute, animation)))
                : std::string();
            if (kind == Kind::AnimatedBoolean)
                return js::Value::boolean(text == "true");
            if ((*self)->pair != 0) {
                std::optional<std::pair<double, double>> const both = number_pair(text);
                double const number = both ? ((*self)->pair == 1 ? both->first : both->second) : (*self)->fallback;
                return js::Value::number(kind == Kind::AnimatedInteger ? std::trunc(number) : number);
            }
            std::size_t used = 0;
            std::optional<double> number = parse_number_prefix(text, used);
            if (number && kind == Kind::AnimatedNumber && used < text.size() && text[used] == '%')
                *number /= 100; // an offset written as a percentage
            if (!number || (used < text.size() && text[used] != '%'))
                number = (*self)->fallback;
            return js::Value::number(kind == Kind::AnimatedInteger ? std::trunc(*number) : *number);
          };
        };
        define_getter(in, *animated, "baseVal", read_as(false), [kind](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, kind);
            if (!self)
                return std::nullopt;
            js::Value const value = js::argument(args, 0);
            std::string text;
            if (kind == Kind::AnimatedBoolean) {
                text = js::Interpreter::to_boolean(value) ? "true" : "false";
            } else {
                std::optional<double> const number = interp.to_number(value);
                if (!number)
                    return std::nullopt;
                if (!std::isfinite(*number))
                    return interp.throw_type_error("The provided value is non-finite.");
                text = number_text(kind == Kind::AnimatedInteger ? std::trunc(*number) : *number);
            }
            dom::Element* const element = (*self)->element();
            if (element && (*self)->pair != 0) {
                // The other number of the pair stays what it was.
                std::pair<double, double> both = number_pair(trim(attribute_text(*element, (*self)->attribute)))
                    .value_or(std::pair { (*self)->fallback, (*self)->fallback });
                std::string const other = number_text((*self)->pair == 1 ? both.second : both.first);
                text = (*self)->pair == 1 ? text + " " + other : other + " " + text;
            }
            if (element)
                set_attribute(internals_of(interp), *element, (*self)->attribute, text);
            return js::Value::undefined();
        });
        define_getter(in, *animated, "animVal", read_as(true));
    }

    // SVGAnimatedEnumeration (§4.6.10).
    js::Object* enumeration = define_interface(in, "SVGAnimatedEnumeration", nullptr);
    define_getter(
        in, *enumeration, "baseVal",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::AnimatedEnumeration);
            if (!self)
                return std::nullopt;
            return js::Value::number(enumeration_value(**self));
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::AnimatedEnumeration);
            if (!self)
                return std::nullopt;
            // WebIDL unsigned short: ToUint16 (-1 wraps to 65535, NaN is 0).
            std::optional<std::uint32_t> const number = interp.to_uint32(js::argument(args, 0));
            if (!number)
                return std::nullopt;
            std::size_t const index = *number & 0xFFFFu;
            if (index < 1 || index > (*self)->table->keywords.size())
                return interp.throw_type_error("The enumeration value provided is not a valid value.");
            if (dom::Element* const element = (*self)->element())
                set_attribute(internals_of(interp), *element, (*self)->attribute, std::string((*self)->table->keywords[index - 1]));
            return js::Value::undefined();
        });
    define_getter(in, *enumeration, "animVal", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::AnimatedEnumeration);
        if (!self)
            return std::nullopt;
        return js::Value::number(enumeration_value(**self, true));
    });

    // SVGAnimatedRect (§4.6.12): the viewBox as a DOMRect that stays the
    // same object and follows the attribute, all zeros without one; writing
    // a number of baseVal writes the attribute, and animVal is read only.
    js::Object* animated_rect = define_interface(in, "SVGAnimatedRect", nullptr);
    for (std::string_view const name : { "baseVal", "animVal" }) {
        bool const animation = name == "animVal";
        define_getter(in, *animated_rect, name, [animation](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::AnimatedRect);
            if (!self)
                return std::nullopt;
            NodeWrapper* const wrapper = (*self)->wrapper;
            if (!wrapper)
                return js::Value::null();
            std::string const attribute = (*self)->attribute;
            std::string const key = "svg:" + attribute + (animation ? ":anim" : ":base");
            if (js::Object* const kept = wrapper->same_object(key))
                return js::Value::object(kept);
            js::Interpreter::Roots const roots(interp);
            interp.root(js::Value::object(wrapper));
            auto read = [wrapper, attribute, animation]() -> std::array<double, 4> {
                std::array<double, 4> numbers {};
                if (wrapper->detached())
                    return numbers;
                std::string const text = attribute_text(wrapper->realm().internals(), static_cast<dom::Element const&>(wrapper->node()), attribute, animation);
                std::string_view rest = text;
                std::size_t count = 0;
                for (;;) {
                    while (!rest.empty() && (rest.front() == ' ' || rest.front() == ',' || rest.front() == '\t' || rest.front() == '\n' || rest.front() == '\r'))
                        rest.remove_prefix(1);
                    if (rest.empty())
                        break;
                    std::size_t used = 0;
                    std::optional<double> const number = parse_number_prefix(rest, used);
                    if (!number || count == 4)
                        return std::array<double, 4> {};
                    numbers[count++] = *number;
                    rest.remove_prefix(used);
                }
                return count == 4 ? numbers : std::array<double, 4> {};
            };
            std::function<void(std::array<double, 4> const&)> write;
            if (!animation) {
                write = [wrapper, attribute](std::array<double, 4> const& numbers) {
                    if (wrapper->detached())
                        return;
                    set_attribute(wrapper->realm().internals(), static_cast<dom::Element&>(wrapper->node()), attribute,
                        number_text(numbers[0]) + " " + number_text(numbers[1]) + " " + number_text(numbers[2]) + " " + number_text(numbers[3]));
                };
            }
            js::Value const made = make_bound_rect(wrapper->realm().internals(), *wrapper, std::move(read), std::move(write));
            wrapper->keep_same_object(key, made.as_object());
            return made;
        });
    }

    // SVGPreserveAspectRatio and its animated form (§8.6.4).
    js::Object* aspect = define_interface(in, "SVGPreserveAspectRatio", nullptr);
    js::Value const aspect_constructor = *interpreter.get(*global, interpreter.key("SVGPreserveAspectRatio"));
    constexpr std::pair<char const*, int> aspect_constants[] = { { "SVG_PRESERVEASPECTRATIO_UNKNOWN", 0 }, { "SVG_PRESERVEASPECTRATIO_NONE", 1 },
        { "SVG_PRESERVEASPECTRATIO_XMINYMIN", 2 }, { "SVG_PRESERVEASPECTRATIO_XMIDYMIN", 3 }, { "SVG_PRESERVEASPECTRATIO_XMAXYMIN", 4 },
        { "SVG_PRESERVEASPECTRATIO_XMINYMID", 5 }, { "SVG_PRESERVEASPECTRATIO_XMIDYMID", 6 }, { "SVG_PRESERVEASPECTRATIO_XMAXYMID", 7 },
        { "SVG_PRESERVEASPECTRATIO_XMINYMAX", 8 }, { "SVG_PRESERVEASPECTRATIO_XMIDYMAX", 9 }, { "SVG_PRESERVEASPECTRATIO_XMAXYMAX", 10 },
        { "SVG_MEETORSLICE_UNKNOWN", 0 }, { "SVG_MEETORSLICE_MEET", 1 }, { "SVG_MEETORSLICE_SLICE", 2 } };
    for (auto const& [name, value] : aspect_constants) {
        aspect->put(interpreter.key(name), js::Value::number(value), js::Enumerable);
        aspect_constructor.as_object()->put(interpreter.key(name), js::Value::number(value), js::Enumerable);
    }
    // Writing either writes the attribute whole; a number that names no
    // keyword is refused, and so is a write to an animVal.
    for (bool const slice : { false, true }) {
        define_getter(
            in, *aspect, slice ? "meetOrSlice" : "align",
            [slice](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::PreserveAspectRatio);
                if (!self)
                    return std::nullopt;
                std::pair<int, int> const now = aspect_ratio_of(**self);
                return js::Value::number(slice ? now.second : now.first);
            },
            [slice](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::PreserveAspectRatio);
                if (!self)
                    return std::nullopt;
                std::optional<std::uint32_t> const number = interp.to_uint32(js::argument(args, 0));
                if (!number)
                    return std::nullopt;
                Realm::Internals& internals = internals_of(interp);
                if ((*self)->read_only)
                    return no_modification(interp);
                std::uint32_t const value = *number & 0xFFFFu;
                if (value == 0 || value > (slice ? 2u : 10u))
                    return internals.throw_dom_exception("NotSupportedError", "The value is not one of the interface's constants.");
                std::pair<int, int> now = aspect_ratio_of(**self);
                (slice ? now.second : now.first) = static_cast<int>(value);
                if (dom::Element* const element = (*self)->element()) {
                    std::string text(align_keywords[static_cast<std::size_t>(now.first) - 1]);
                    if (now.second == 2)
                        text += " slice";
                    set_attribute(internals, *element, (*self)->attribute, std::move(text));
                }
                return js::Value::undefined();
            });
    }
    js::Object* animated_aspect = define_interface(in, "SVGAnimatedPreserveAspectRatio", nullptr);
    animated_pair(in, *animated_aspect, Kind::AnimatedPreserveAspectRatio, Kind::PreserveAspectRatio, "SVGPreserveAspectRatio");

    // SVGTransform (§8.7.1).
    js::Object* transform = define_interface(in, "SVGTransform", nullptr);
    js::Value const transform_constructor = *interpreter.get(*global, interpreter.key("SVGTransform"));
    constexpr std::pair<char const*, int> transform_types[] = { { "SVG_TRANSFORM_UNKNOWN", 0 }, { "SVG_TRANSFORM_MATRIX", 1 },
        { "SVG_TRANSFORM_TRANSLATE", 2 }, { "SVG_TRANSFORM_SCALE", 3 }, { "SVG_TRANSFORM_ROTATE", 4 }, { "SVG_TRANSFORM_SKEWX", 5 },
        { "SVG_TRANSFORM_SKEWY", 6 } };
    for (auto const& [name, value] : transform_types) {
        transform->put(interpreter.key(name), js::Value::number(value), js::Enumerable);
        transform_constructor.as_object()->put(interpreter.key(name), js::Value::number(value), js::Enumerable);
    }
    define_getter(in, *transform, "type", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::Transform);
        if (!self)
            return std::nullopt;
        std::optional<TransformData> const data = transform_data(**self);
        return js::Value::number(data ? data->type : 0);
    });
    define_getter(in, *transform, "angle", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::Transform);
        if (!self)
            return std::nullopt;
        std::optional<TransformData> const data = transform_data(**self);
        return js::Value::number(data ? data->angle : 0);
    });
    define_getter(in, *transform, "matrix", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::Transform);
        if (!self)
            return std::nullopt;
        std::optional<TransformData> const data = transform_data(**self);
        return new_dom_matrix_2d(internals_of(interp), to_2d(data ? data->matrix : svg::Matrix {}));
    });
    define_operation(interpreter, *transform, "setMatrix", 0, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::Transform);
        if (!self)
            return std::nullopt;
        Realm::Internals& internals = internals_of(interp);
        std::optional<Matrix2D> const matrix = matrix_2d_from_init(internals, js::argument(args, 0));
        if (!matrix)
            return std::nullopt;
        return write_transform(internals, **self, matrix_item(from_2d(*matrix)));
    });
    constexpr std::pair<char const*, int> setters[] = { { "setTranslate", transform_translate }, { "setScale", transform_scale },
        { "setRotate", transform_rotate }, { "setSkewX", transform_skew_x }, { "setSkewY", transform_skew_y } };
    for (auto const& [name, type] : setters) {
        int const arguments = type == transform_rotate ? 3 : type == transform_translate || type == transform_scale ? 2 : 1;
        define_operation(interpreter, *transform, name, arguments, [type, arguments](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::Transform);
            if (!self)
                return std::nullopt;
            TransformItem item;
            item.type = type;
            for (int k = 0; k < arguments; ++k) {
                std::optional<double> const number = interp.to_number(js::argument(args, static_cast<std::size_t>(k)));
                if (!number)
                    return std::nullopt;
                if (!std::isfinite(*number))
                    return interp.throw_type_error("The provided value is non-finite.");
                item.values.push_back(*number);
            }
            return write_transform(internals_of(interp), **self, item);
        });
    }

    // SVGTransformList (§8.7.2).
    js::Object* list = define_interface(in, "SVGTransformList", nullptr);
    auto const items_of = [](SvgValueObject const& self) {
        dom::Element const* const element = self.element();
        return element ? parse_transform_items(attribute_text(self, *element)) : std::vector<TransformItem> {};
    };
    for (std::string_view const name : { "numberOfItems", "length" }) {
        define_getter(in, *list, name, [items_of](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::TransformList);
            if (!self)
                return std::nullopt;
            return js::Value::number(static_cast<double>(items_of(**self).size()));
        });
    }
    define_operation(interpreter, *list, "getItem", 1, [items_of](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::TransformList);
        if (!self)
            return std::nullopt;
        // WebIDL unsigned long: ToUint32 (NaN is 0, a negative wraps).
        std::optional<std::uint32_t> const index = interp.to_uint32(js::argument(args, 0));
        if (!index)
            return std::nullopt;
        Realm::Internals& internals = internals_of(interp);
        if (*index >= items_of(**self).size())
            return internals.throw_dom_exception("IndexSizeError", "The index provided is greater than or equal to the number of items.");
        return js::Value::object(new_transform(internals, (*self)->wrapper, (*self)->attribute, static_cast<std::size_t>(*index), (*self)->read_only));
    });
    define_operation(interpreter, *list, "consolidate", 0, [items_of](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::TransformList);
        if (!self)
            return std::nullopt;
        Realm::Internals& internals = internals_of(interp);
        std::vector<TransformItem> const items = items_of(**self);
        if (items.empty())
            return js::Value::null();
        if ((*self)->read_only)
            return no_modification(interp);
        svg::Matrix combined;
        // The last of the list is the first a point goes through.
        for (std::size_t k = items.size(); k-- > 0;)
            combined = combined.then(item_matrix(items[k]));
        if (dom::Element* const element = (*self)->element())
            set_attribute(internals, *element, (*self)->attribute, serialize_items({ matrix_item(combined) }));
        return js::Value::object(new_transform(internals, (*self)->wrapper, (*self)->attribute, 0, false));
    });
    define_operation(interpreter, *list, "clear", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::TransformList);
        if (!self)
            return std::nullopt;
        if ((*self)->read_only)
            return no_modification(interp);
        if (dom::Element* const element = (*self)->element())
            set_attribute(internals_of(interp), *element, (*self)->attribute, "");
        return js::Value::undefined();
    });
    // initialize, appendItem, insertItemBefore, replaceItem, removeItem: the
    // list rewritten and the transform at its new place handed back.
    enum class Edit : std::uint8_t { Initialize, Append, Insert, Replace, Remove };
    constexpr std::pair<char const*, Edit> edits[] = { { "initialize", Edit::Initialize }, { "appendItem", Edit::Append },
        { "insertItemBefore", Edit::Insert }, { "replaceItem", Edit::Replace }, { "removeItem", Edit::Remove } };
    for (auto const& [name, edit] : edits) {
        int const arguments = edit == Edit::Insert || edit == Edit::Replace ? 2 : 1;
        define_operation(interpreter, *list, name, arguments, [edit, items_of](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::TransformList);
            if (!self)
                return std::nullopt;
            if ((*self)->read_only)
                return no_modification(interp);
            Realm::Internals& internals = internals_of(interp);
            std::vector<TransformItem> items = items_of(**self);
            std::optional<TransformItem> item;
            if (edit != Edit::Remove) {
                item = item_from(interp, js::argument(args, 0));
                if (!item)
                    return std::nullopt;
            }
            std::size_t index = items.size();
            if (edit == Edit::Insert || edit == Edit::Replace || edit == Edit::Remove) {
                // WebIDL unsigned long: ToUint32.
                std::optional<std::uint32_t> const at = interp.to_uint32(js::argument(args, edit == Edit::Remove ? 0 : 1));
                if (!at)
                    return std::nullopt;
                index = *at;
                if ((edit != Edit::Insert && index >= items.size()))
                    return internals.throw_dom_exception("IndexSizeError", "The index provided is greater than or equal to the number of items.");
                index = std::min(index, items.size());
            }
            TransformItem removed;
            switch (edit) {
            case Edit::Initialize:
                items = { *item };
                index = 0;
                break;
            case Edit::Append:
                items.push_back(*item);
                index = items.size() - 1;
                break;
            case Edit::Insert:
                items.insert(items.begin() + static_cast<std::ptrdiff_t>(index), *item);
                break;
            case Edit::Replace:
                items[index] = *item;
                break;
            case Edit::Remove:
                removed = items[index];
                items.erase(items.begin() + static_cast<std::ptrdiff_t>(index));
                break;
            }
            if (dom::Element* const element = (*self)->element())
                set_attribute(internals, *element, (*self)->attribute, serialize_items(items));
            if (edit == Edit::Remove) {
                SvgValueObject* const detached = new_transform(internals, nullptr, std::string(), 0, false);
                TransformData const data = data_of(removed);
                detached->own_type = data.type;
                detached->own_matrix = data.matrix;
                detached->own_angle = data.angle;
                detached->own_values = removed.values;
                return js::Value::object(detached);
            }
            return js::Value::object(new_transform(internals, (*self)->wrapper, (*self)->attribute, index, false));
        });
    }
    define_operation(interpreter, *list, "createSVGTransformFromMatrix", 0, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<Matrix2D> const matrix = matrix_2d_from_init(internals, js::argument(args, 0));
        if (!matrix)
            return std::nullopt;
        SvgValueObject* const made = new_transform(internals, nullptr, std::string(), 0, false);
        made->own_matrix = from_2d(*matrix);
        return js::Value::object(made);
    });
    js::Object* animated_list = define_interface(in, "SVGAnimatedTransformList", nullptr);
    animated_pair(in, *animated_list, Kind::AnimatedTransformList, Kind::TransformList, "SVGTransformList");

    // SVGPointList (§10.7.2, with §4.6.4's list operations): the points as
    // DOMPoints that follow the list, each the same object for its place;
    // writing one's x or y writes the attribute. animatedPoints is the list
    // as it is animated, and read only.
    js::Object* points = define_interface(in, "SVGPointList", nullptr);
    using PointPairs = std::vector<std::pair<double, double>>;
    auto const points_of = [](SvgValueObject const& self) -> PointPairs {
        dom::Element const* const element = self.element();
        return element ? svg::parse_point_pairs(attribute_text(self, *element)) : PointPairs {};
    };
    auto const points_text = [](PointPairs const& pairs) {
        std::string out;
        for (auto const& [x, y] : pairs) {
            if (!out.empty())
                out += ' ';
            out += number_text(x) + "," + number_text(y);
        }
        return out;
    };
    auto const point_item = [points_text](SvgValueObject& of_list, std::size_t index) -> js::Value {
        NodeWrapper* const wrapper = of_list.wrapper;
        Realm::Internals& owner = wrapper->realm().internals();
        bool const animated = of_list.read_only;
        std::string const attribute = of_list.attribute;
        std::string const key = "svg:" + attribute + (animated ? ":anim" : ":base") + ":point:" + std::to_string(index);
        if (js::Object* const kept = wrapper->same_object(key))
            return js::Value::object(kept);
        js::Interpreter::Roots const roots(owner.interpreter);
        owner.interpreter.root(js::Value::object(wrapper));
        auto read = [wrapper, attribute, animated, index]() -> std::optional<std::pair<double, double>> {
            if (wrapper->detached())
                return std::nullopt;
            PointPairs const pairs = svg::parse_point_pairs(
                attribute_text(wrapper->realm().internals(), static_cast<dom::Element const&>(wrapper->node()), attribute, animated));
            if (index >= pairs.size())
                return std::nullopt;
            return pairs[index];
        };
        std::function<void(double, double)> write;
        if (!animated) {
            write = [wrapper, attribute, index, points_text](double x, double y) {
                if (wrapper->detached())
                    return;
                dom::Element& element = static_cast<dom::Element&>(wrapper->node());
                PointPairs pairs = svg::parse_point_pairs(attribute_text(element, attribute));
                if (index >= pairs.size())
                    return;
                pairs[index] = { x, y };
                set_attribute(wrapper->realm().internals(), element, attribute, points_text(pairs));
            };
        }
        js::Value const made = new_bound_dom_point(owner, *wrapper, std::move(read), std::move(write));
        wrapper->keep_same_object(key, made.as_object());
        return made;
    };
    // The point an operation was given: a DOMPoint and nothing else.
    auto const given_point = [](js::Interpreter& interp, js::Value const& value) -> std::optional<std::pair<double, double>> {
        Realm::Internals& internals = internals_of(interp);
        bool is_point = false;
        if (value.is_object()) {
            for (js::Object const* at = value.as_object()->prototype(); at != nullptr && !is_point; at = at->prototype())
                is_point = at == internals.prototype("DOMPointReadOnly");
        }
        if (!is_point) {
            interp.throw_type_error("The item is not a DOMPoint.");
            return std::nullopt;
        }
        std::optional<std::array<double, 4>> const numbers = dom_point_from_init(internals, value);
        if (!numbers)
            return std::nullopt;
        return std::pair { (*numbers)[0], (*numbers)[1] };
    };
    for (std::string_view const name : { "numberOfItems", "length" }) {
        define_getter(in, *points, name, [points_of](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::PointList);
            if (!self)
                return std::nullopt;
            return js::Value::number(static_cast<double>(points_of(**self).size()));
        });
    }
    define_operation(interpreter, *points, "getItem", 1, [points_of, point_item](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::PointList);
        if (!self)
            return std::nullopt;
        if (args.empty())
            return interp.throw_type_error("Failed to execute 'getItem' on 'SVGPointList': 1 argument required.");
        std::optional<std::uint32_t> const index = interp.to_uint32(js::argument(args, 0));
        if (!index)
            return std::nullopt;
        if (*index >= points_of(**self).size())
            return internals_of(interp).throw_dom_exception("IndexSizeError", "The index provided is greater than or equal to the number of items.");
        return point_item(**self, *index);
    });
    define_operation(interpreter, *points, "clear", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::PointList);
        if (!self)
            return std::nullopt;
        if ((*self)->read_only)
            return no_modification(interp);
        if (dom::Element* const element = (*self)->element())
            set_attribute(internals_of(interp), *element, (*self)->attribute, std::string());
        return js::Value::undefined();
    });
    // initialize, appendItem, insertItemBefore and replaceItem: the list
    // with the point put in, and the point of that place given back.
    enum class Put : std::uint8_t { Initialize, Append, Insert, Replace };
    for (auto const& [name, put] : { std::pair { "initialize", Put::Initialize }, std::pair { "appendItem", Put::Append },
             std::pair { "insertItemBefore", Put::Insert }, std::pair { "replaceItem", Put::Replace } }) {
        int const arity = put == Put::Insert || put == Put::Replace ? 2 : 1;
        std::string const operation(name);
        define_operation(interpreter, *points, name, arity,
            [put, arity, operation, points_of, points_text, point_item, given_point](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::PointList);
                if (!self)
                    return std::nullopt;
                if (args.size() < static_cast<std::size_t>(arity))
                    return interp.throw_type_error("Failed to execute '" + operation + "' on 'SVGPointList': not enough arguments.");
                std::optional<std::pair<double, double>> const point = given_point(interp, args[0]);
                if (!point)
                    return std::nullopt;
                std::uint32_t index = 0;
                if (arity == 2) {
                    std::optional<std::uint32_t> const given = interp.to_uint32(args[1]);
                    if (!given)
                        return std::nullopt;
                    index = *given;
                }
                if ((*self)->read_only)
                    return no_modification(interp);
                PointPairs pairs = points_of(**self);
                switch (put) {
                case Put::Initialize:
                    pairs.assign(1, *point);
                    index = 0;
                    break;
                case Put::Append:
                    pairs.push_back(*point);
                    index = static_cast<std::uint32_t>(pairs.size() - 1);
                    break;
                case Put::Insert:
                    index = static_cast<std::uint32_t>(std::min<std::size_t>(index, pairs.size()));
                    pairs.insert(pairs.begin() + index, *point);
                    break;
                case Put::Replace:
                    if (index >= pairs.size())
                        return internals_of(interp).throw_dom_exception("IndexSizeError", "The index provided is greater than or equal to the number of items.");
                    pairs[index] = *point;
                    break;
                }
                if (dom::Element* const element = (*self)->element())
                    set_attribute(internals_of(interp), *element, (*self)->attribute, points_text(pairs));
                return point_item(**self, index);
            });
    }
    // removeItem gives the point back as one of its own.
    define_operation(interpreter, *points, "removeItem", 1, [points_of, points_text](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::PointList);
        if (!self)
            return std::nullopt;
        if (args.empty())
            return interp.throw_type_error("Failed to execute 'removeItem' on 'SVGPointList': 1 argument required.");
        std::optional<std::uint32_t> const index = interp.to_uint32(args[0]);
        if (!index)
            return std::nullopt;
        if ((*self)->read_only)
            return no_modification(interp);
        PointPairs pairs = points_of(**self);
        if (*index >= pairs.size())
            return internals_of(interp).throw_dom_exception("IndexSizeError", "The index provided is greater than or equal to the number of items.");
        std::pair<double, double> const removed = pairs[*index];
        pairs.erase(pairs.begin() + *index);
        if (dom::Element* const element = (*self)->element())
            set_attribute(internals_of(interp), *element, (*self)->attribute, points_text(pairs));
        return new_dom_point(internals_of(interp), removed.first, removed.second);
    });

    // SVGNumber (§4.6.1): createSVGNumber's object, a value of its own.
    js::Object* number = define_interface(in, "SVGNumber", nullptr);
    define_getter(
        in, *number, "value",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::AnimatedNumber);
            if (!self)
                return std::nullopt;
            return js::Value::number(number_of(**self));
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::AnimatedNumber);
            if (!self)
                return std::nullopt;
            std::optional<double> const value = interp.to_number(js::argument(args, 0));
            if (!value)
                return std::nullopt;
            if (!std::isfinite(*value))
                return interp.throw_type_error("The provided value is non-finite.");
            if ((*self)->read_only)
                return no_modification(interp);
            if ((*self)->in_list) {
                if (dom::Element* const element = (*self)->element()) {
                    std::vector<std::string> items = list_items(attribute_text(*element, (*self)->attribute), false, ' ');
                    if ((*self)->index < items.size()) {
                        items[(*self)->index] = number_text(*value);
                        set_attribute(internals_of(interp), *element, (*self)->attribute, join_items(items, ' '));
                    }
                }
                return js::Value::undefined();
            }
            (*self)->own_number = *value;
            return js::Value::undefined();
        });
    install_lists(in);
    install_angle(in);

    // SVGUnitTypes (§4.7): constants only.
    js::Object* unit_types = define_interface(in, "SVGUnitTypes", nullptr);
    js::Value const unit_types_constructor = *interpreter.get(*global, interpreter.key("SVGUnitTypes"));
    for (auto const& [name, value] : { std::pair { "SVG_UNIT_TYPE_UNKNOWN", 0 }, std::pair { "SVG_UNIT_TYPE_USERSPACEONUSE", 1 },
             std::pair { "SVG_UNIT_TYPE_OBJECTBOUNDINGBOX", 2 } }) {
        unit_types->put(interpreter.key(name), js::Value::number(value), js::Enumerable);
        unit_types_constructor.as_object()->put(interpreter.key(name), js::Value::number(value), js::Enumerable);
    }
}

// className (SVG 2 §4.4.1): an SVGAnimatedString over class.
void install_class_name(Realm::Internals& in, js::Object& svg_element)
{
    animated_attribute<Kind::AnimatedString>(in, svg_element, "className", "class", "SVGAnimatedString");
}

}

std::string_view svg_interface_for(std::string_view local_name)
{
    for (TagInterface const& entry : svg_tags) {
        if (entry.tag == local_name)
            return entry.interface;
    }
    return "SVGElement";
}

std::optional<LayoutBox> svg_client_box(Realm::Internals& in, dom::Element const& element)
{
    if (element.namespace_uri() != dom::ns::svg || svg::outermost_svg(element) == &element)
        return std::nullopt;
    // What is never rendered has a box of nothing, not a layout box.
    if (svg::in_never_rendered(element) && svg::outermost_svg(element) != nullptr)
        return LayoutBox { 0, 0, 0, 0 };
    std::optional<Placement> const placement = place(in, element);
    if (!placement || !in.hooks.layout_box || !in.hooks.layout_box(*placement->root))
        return std::nullopt;
    svg::Box const local = svg::bounding_box(element, placement->space, style_lookup(in));
    std::pair<double, double> const scroll = *scroll_of(in);
    svg::Matrix const to_client = placement->space.ctm.then(
        svg::Matrix::translate(static_cast<float>(static_cast<double>(placement->box.x) - scroll.first), static_cast<float>(static_cast<double>(placement->box.y) - scroll.second)));
    svg::Point const corners[4] = { to_client.apply(svg::Point { local.left, local.top }), to_client.apply(svg::Point { local.right, local.top }),
        to_client.apply(svg::Point { local.left, local.bottom }), to_client.apply(svg::Point { local.right, local.bottom }) };
    float left = corners[0].x;
    float top = corners[0].y;
    float right = corners[0].x;
    float bottom = corners[0].y;
    for (svg::Point const& p : corners) {
        left = std::min(left, p.x);
        top = std::min(top, p.y);
        right = std::max(right, p.x);
        bottom = std::max(bottom, p.y);
    }
    return LayoutBox { left, top, right - left, bottom - top };
}

void install_svg(Realm::Internals& in)
{
    install_svg_elements(in, *in.prototype("SVGElement"));
    // An <a> (§16.2.2): what a hyperlink's origin is read from is its href.
    js::Object& anchor = *interface(in, "SVGAElement", "SVGGraphicsElement");
    animated_attribute<Kind::AnimatedString>(in, anchor, "href", "href", "SVGAnimatedString");
    animated_attribute<Kind::AnimatedString>(in, anchor, "target", "target", "SVGAnimatedString");
    for (std::string_view const name : { "download", "ping", "rel", "hreflang", "type" })
        reflect_string(in, anchor, name, name);
    reflect_string(in, anchor, "referrerPolicy", "referrerpolicy");
    // The parts of its href's URL (HTML §4.6.3's HTMLHyperlinkElementUtils,
    // which SVG 2 §16.2.2 gives an <a> but for href itself): read from the
    // href resolved against the document, and written back through it.
    auto const part = [](std::string_view which) {
        return [which](Realm::Internals& internals, dom::Element& e) -> Native {
            std::string const* const href = svg_href(e);
            std::optional<net::Url> const url = href ? net::parse_url(*href, &internals.base_url()) : std::nullopt;
            if (!url)
                return internals.string("");
            if (which == "protocol")
                return internals.string(url->protocol());
            if (which == "username")
                return internals.string(url->username);
            if (which == "password")
                return internals.string(url->password);
            if (which == "host")
                return internals.string(url->host_with_port());
            if (which == "hostname")
                return internals.string(url->serialize_host());
            if (which == "port")
                return internals.string(url->port_string());
            if (which == "pathname")
                return internals.string(url->serialize_path());
            if (which == "search")
                return internals.string(url->search());
            if (which == "hash")
                return internals.string(url->hash());
            return internals.string(url->serialize_origin());
        };
    };
    for (std::string_view const name : { "protocol", "username", "password", "host", "hostname", "port", "pathname", "search", "hash" }) {
        element_accessor(
            in, anchor, name, part(name), [name = std::string(name)](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
                std::optional<std::string> const text = internals.to_utf8(value);
                if (!text)
                    return std::nullopt;
                std::string const* const href = svg_href(e);
                std::optional<net::Url> url = href ? net::parse_url(*href, &internals.base_url()) : std::nullopt;
                if (!url)
                    return js::Value::undefined();
                if (apply_url_part(*url, name, *text))
                    set_svg_href(internals, e, url->serialize());
                return js::Value::undefined();
            });
    }
    element_getter(in, anchor, "origin", part("origin"));
    element_forwarding_getter(
        in, anchor, "relList",
        [](Realm::Internals& internals, dom::Element& e) -> Native {
            // [SameObject]: the one list, kept on the element's wrapper.
            js::Interpreter::Roots const roots(internals.interpreter);
            NodeWrapper& wrapper = wrapper_for(internals, e);
            internals.interpreter.root(js::Value::object(&wrapper));
            if (js::Object* const kept = wrapper.same_object("relList"))
                return js::Value::object(kept);
            js::Value const made = make_token_list(internals, e, "rel");
            wrapper.keep_same_object("relList", made.as_object());
            return made;
        },
        "value");
}

void install_svg_elements(Realm::Internals& in, js::Object& svg_element)
{
    js::Interpreter& interpreter = in.interpreter;
    install_types(in);

    // SVGAnimatedString (SVG 2 §4.6.7): baseVal reads and writes the
    // attribute reflected, and animVal reads it as it is animated. An href
    // is the href in no namespace, else the one in the XLink namespace
    // (§16.1.1), and is written where it was read.
    js::Object* animated_string = define_interface(in, "SVGAnimatedString", nullptr);
    for (bool const animation : { false, true }) {
        auto const read = [animation](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::AnimatedString);
            if (!self)
                return std::nullopt;
            dom::Element const* const element = (*self)->element();
            Realm::Internals& internals = internals_of(interp);
            if (!element)
                return internals.string(std::string());
            if ((*self)->attribute == "href") {
                if (animation) {
                    if (std::optional<std::string> text = animated_text(internals, *element, "href"))
                        return internals.string(std::move(*text));
                }
                std::string const* const href = svg_href(*element);
                return internals.string(href ? *href : std::string());
            }
            return internals.string(attribute_text(internals, *element, (*self)->attribute, animation));
        };
        if (animation) {
            define_getter(in, *animated_string, "animVal", read);
        } else {
            define_getter(in, *animated_string, "baseVal", read, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                std::optional<SvgValueObject*> const self = this_value_object(interp, this_value, Kind::AnimatedString);
                if (!self)
                    return std::nullopt;
                Realm::Internals& internals = internals_of(interp);
                std::optional<std::string> value = internals.to_utf8(js::argument(args, 0));
                if (!value)
                    return std::nullopt;
                // A mutation of the element's own document's realm.
                if (dom::Element* const element = (*self)->element()) {
                    Realm::Internals& owner = (*self)->wrapper ? (*self)->wrapper->realm().internals() : internals;
                    if ((*self)->attribute == "href")
                        set_svg_href(owner, *element, std::move(*value));
                    else
                        set_attribute(owner, *element, (*self)->attribute, std::move(*value));
                }
                return js::Value::undefined();
            });
        }
    }
    install_class_name(in, svg_element);

    // The interfaces, parents first.
    js::Object* graphics = interface(in, "SVGGraphicsElement", "SVGElement");
    js::Object* geometry = interface(in, "SVGGeometryElement", "SVGGraphicsElement");
    animated_attribute<Kind::AnimatedTransformList>(in, *graphics, "transform", "transform", "SVGAnimatedTransformList");
    // getBBox(options): what the box counts is the fill alone unless the
    // options say otherwise (SVG 2 §4.8.3's SVGBoundingBoxOptions).
    element_method(in, *graphics, "getBBox", 0, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        js::Interpreter& interp = internals.interpreter;
        svg::BoxOptions options;
        js::Value const given = js::argument(args, 0);
        if (given.is_object()) {
            for (auto const& [name, member] : { std::pair { "clipped", &svg::BoxOptions::clipped }, std::pair { "fill", &svg::BoxOptions::fill },
                     std::pair { "markers", &svg::BoxOptions::markers }, std::pair { "stroke", &svg::BoxOptions::stroke } }) {
                std::optional<js::Value> const value = interp.get(*given.as_object(), interp.key(name));
                if (!value)
                    return std::nullopt;
                if (!value->is_undefined())
                    options.*member = js::Interpreter::to_boolean(*value);
            }
        } else if (!given.is_undefined() && !given.is_null()) {
            return interp.throw_type_error("Failed to execute 'getBBox' on 'SVGGraphicsElement': the options are not an object.");
        }
        return bbox_of(internals, e, options);
    });
    element_method(in, *graphics, "getCTM", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
        std::optional<Placement> const placement = place(internals, e);
        if (!placement)
            return js::Value::null();
        return new_dom_matrix_2d(internals, to_2d(placement->space.ctm));
    });
    element_method(in, *graphics, "getScreenCTM", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
        std::optional<svg::Matrix> const matrix = screen_ctm(internals, e);
        if (!matrix)
            return js::Value::null();
        return new_dom_matrix_2d(internals, to_2d(*matrix));
    });
    // SVGTests: what a <switch> picks by — every feature here.
    auto const tests = [&](js::Object& prototype) {
        animated_attribute<Kind::StringList>(in, prototype, "requiredExtensions", "requiredExtensions", "SVGStringList");
        animated_attribute<Kind::StringList>(in, prototype, "systemLanguage", "systemLanguage", "SVGStringList", 0, {}, nullptr, 0, ',');
    };
    tests(*graphics);

    animated_attribute<Kind::AnimatedNumber>(in, *geometry, "pathLength", "pathLength", "SVGAnimatedNumber");
    element_method(in, *geometry, "getTotalLength", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
        std::optional<svg::Path> const path = path_of(internals, e);
        return js::Value::number(path ? static_cast<double>(svg::path_length(*path)) : 0.0);
    });
    element_method(in, *geometry, "getPointAtLength", 1, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        std::optional<double> const distance = internals.interpreter.to_number(js::argument(args, 0));
        if (!distance)
            return std::nullopt;
        if (!std::isfinite(*distance))
            return internals.interpreter.throw_type_error("The provided value is non-finite.");
        std::optional<svg::Path> const path = path_of(internals, e);
        if (!path || path->empty())
            return internals.throw_dom_exception("InvalidStateError", "The element's path is empty.");
        svg::Point const point = svg::point_at_length(*path, static_cast<float>(*distance));
        return new_dom_point(internals, static_cast<double>(point.x), static_cast<double>(point.y));
    });
    for (bool const stroke : { false, true }) {
        element_method(in, *geometry, stroke ? "isPointInStroke" : "isPointInFill", 0, [stroke](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
            std::optional<std::array<double, 4>> const point = dom_point_from_init(internals, js::argument(args, 0));
            if (!point)
                return std::nullopt;
            std::optional<svg::Path> const path = path_of(internals, e);
            if (!path)
                return js::Value::boolean(false);
            css::ComputedStyle const* const style = internals.hooks.computed_style ? internals.hooks.computed_style(e) : nullptr;
            svg::Point const p { static_cast<float>((*point)[0]), static_cast<float>((*point)[1]) };
            if (stroke) {
                float width = 1;
                if (style && style->stroke_width.kind == css::LengthPercent::Kind::Px)
                    width = style->stroke_width.value;
                return js::Value::boolean(svg::point_in_stroke(*path, p, width));
            }
            bool const even_odd = style && style->fill_rule == css::FillRule::EvenOdd;
            return js::Value::boolean(svg::point_in_fill(*path, p, even_odd));
        });
    }

    // The shapes (§10).
    lengths(in, *interface(in, "SVGRectElement", "SVGGeometryElement"), { "x", "y", "width", "height", "rx", "ry" });
    lengths(in, *interface(in, "SVGCircleElement", "SVGGeometryElement"), { "cx", "cy", "r" });
    lengths(in, *interface(in, "SVGEllipseElement", "SVGGeometryElement"), { "cx", "cy", "rx", "ry" });
    lengths(in, *interface(in, "SVGLineElement", "SVGGeometryElement"), { "x1", "y1", "x2", "y2" });
    // Path data as segments (the SVG Paths module's SVGPathData): the d
    // attribute as it is written, never the d property and never an
    // animation of it.
    js::Object* path_element = interface(in, "SVGPathElement", "SVGGeometryElement");
    auto const segment_object = [](Realm::Internals& internals, std::string_view type, std::span<double const> values) -> js::Value {
        js::Interpreter& interp = internals.interpreter;
        js::Interpreter::Roots const roots(interp);
        js::Object* const segment = interp.new_object();
        interp.root(js::Value::object(segment));
        std::vector<js::Value> numbers;
        for (double const value : values)
            numbers.push_back(js::Value::number(value));
        js::Value const list = interp.root(js::Value::object(interp.new_array(numbers)));
        js::Value const name = interp.root(internals.string(type));
        segment->put(interp.key("type"), name);
        segment->put(interp.key("values"), list);
        return js::Value::object(segment);
    };
    auto const written_segment = [segment_object](Realm::Internals& internals, svg::PathSegment const& segment) -> js::Value {
        std::array<double, 7> values {};
        std::size_t const count = static_cast<std::size_t>(std::max(0, svg::path_command_arity(segment.command)));
        for (std::size_t i = 0; i < count; ++i)
            values[i] = static_cast<double>(segment.values[i]);
        return segment_object(internals, std::string_view(&segment.command, 1), std::span<double const>(values.data(), count));
    };
    element_method(in, *path_element, "getPathData", 0, [segment_object, written_segment](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        js::Interpreter& interp = internals.interpreter;
        // The settings dictionary: normalize gives absolute M, L, C and Z only.
        bool normalize = false;
        js::Value const settings = js::argument(args, 0);
        if (settings.is_object()) {
            std::optional<js::Value> const given = interp.get(*settings.as_object(), interp.key("normalize"));
            if (!given)
                return std::nullopt;
            normalize = js::Interpreter::to_boolean(*given);
        } else if (!settings.is_undefined() && !settings.is_null()) {
            return interp.throw_type_error("Failed to execute 'getPathData' on 'SVGPathElement': the settings are not an object.");
        }
        std::string const data = attribute_text(e, "d");
        js::Interpreter::Roots const roots(interp);
        std::vector<js::Value> made;
        if (normalize) {
            svg::Path const path = svg::parse_path_data(data);
            for (svg::Path::Segment const& segment : path.segments) {
                auto const n = [](float value) { return static_cast<double>(value); };
                switch (segment.verb) {
                case svg::Path::Verb::Move: {
                    double const values[2] = { n(segment.p1.x), n(segment.p1.y) };
                    made.push_back(interp.root(segment_object(internals, "M", values)));
                    break;
                }
                case svg::Path::Verb::Line: {
                    double const values[2] = { n(segment.p1.x), n(segment.p1.y) };
                    made.push_back(interp.root(segment_object(internals, "L", values)));
                    break;
                }
                case svg::Path::Verb::Cubic: {
                    double const values[6] = { n(segment.p1.x), n(segment.p1.y), n(segment.p2.x), n(segment.p2.y), n(segment.p3.x), n(segment.p3.y) };
                    made.push_back(interp.root(segment_object(internals, "C", values)));
                    break;
                }
                case svg::Path::Verb::Close:
                    made.push_back(interp.root(segment_object(internals, "Z", {})));
                    break;
                }
            }
        } else {
            for (svg::PathSegment const& segment : svg::path_segments(data))
                made.push_back(interp.root(written_segment(internals, segment)));
        }
        return js::Value::object(interp.new_array(made));
    });
    element_method(in, *path_element, "setPathData", 1, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        js::Interpreter& interp = internals.interpreter;
        if (args.empty())
            return interp.throw_type_error("Failed to execute 'setPathData' on 'SVGPathElement': 1 argument required.");
        // The sequence of dictionaries is read whole first, as WebIDL has it.
        js::Interpreter::Roots const roots(interp);
        std::optional<std::vector<js::Value>> const items = interp.iterable_to_list(args[0]);
        if (!items)
            return std::nullopt;
        for (js::Value const& item : *items)
            interp.root(item);
        struct Given {
            std::string type;
            std::vector<double> values;
        };
        std::vector<Given> given;
        for (js::Value const& item : *items) {
            if (!item.is_object())
                return interp.throw_type_error("Failed to execute 'setPathData' on 'SVGPathElement': a segment is not an object.");
            Given segment;
            std::optional<js::Value> const type = interp.get(*item.as_object(), interp.key("type"));
            if (!type)
                return std::nullopt;
            if (type->is_undefined())
                return interp.throw_type_error("Failed to execute 'setPathData' on 'SVGPathElement': a segment has no type.");
            std::optional<std::string> text = internals.to_utf8(*type);
            if (!text)
                return std::nullopt;
            segment.type = std::move(*text);
            std::optional<js::Value> const values = interp.get(*item.as_object(), interp.key("values"));
            if (!values)
                return std::nullopt;
            if (values->is_undefined())
                return interp.throw_type_error("Failed to execute 'setPathData' on 'SVGPathElement': a segment has no values.");
            std::optional<std::vector<js::Value>> const numbers = interp.iterable_to_list(*values);
            if (!numbers)
                return std::nullopt;
            for (js::Value const& number : *numbers)
                interp.root(number);
            for (js::Value const& number : *numbers) {
                std::optional<double> const value = interp.to_number(number);
                if (!value)
                    return std::nullopt;
                segment.values.push_back(*value);
            }
            given.push_back(std::move(segment));
        }
        // What is not a segment (a letter that is no command, the wrong
        // count of numbers, a number that is not finite, anything but a
        // moveto first) ends the data before it.
        std::string data;
        for (std::size_t i = 0; i < given.size(); ++i) {
            Given const& segment = given[i];
            int const arity = segment.type.size() == 1 ? svg::path_command_arity(segment.type[0]) : -1;
            bool whole = arity >= 0 && segment.values.size() == static_cast<std::size_t>(arity);
            for (double const value : segment.values)
                whole = whole && std::isfinite(value);
            if (i == 0 && segment.type != "M" && segment.type != "m")
                whole = false;
            if (!whole)
                break;
            if (!data.empty())
                data += ' ';
            char const command = segment.type[0];
            data += command == 'z' ? 'Z' : command;
            for (std::size_t k = 0; k < segment.values.size(); ++k) {
                data += ' ';
                // An arc's two flags are written 0 or 1.
                if ((command == 'A' || command == 'a') && (k == 3 || k == 4))
                    data += segment.values[k] != 0 ? '1' : '0';
                else
                    data += number_text(segment.values[k]);
            }
        }
        if (data.empty())
            remove_attribute(internals, e, "d");
        else
            set_attribute(internals, e, "d", std::move(data));
        return js::Value::undefined();
    });
    // The segment a distance along the path falls in; null for no path.
    element_method(in, *path_element, "getPathSegmentAtLength", 1, [written_segment](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        js::Interpreter& interp = internals.interpreter;
        if (args.empty())
            return interp.throw_type_error("Failed to execute 'getPathSegmentAtLength' on 'SVGPathElement': 1 argument required.");
        std::optional<double> const distance = interp.to_number(args[0]);
        if (!distance)
            return std::nullopt;
        if (!std::isfinite(*distance))
            return interp.throw_type_error("The provided float value is non-finite.");
        std::vector<svg::PathSegment> const segments = svg::path_segments(attribute_text(e, "d"));
        if (segments.empty())
            return js::Value::null();
        std::size_t found = segments.size() - 1;
        for (std::size_t count = 1; count <= segments.size(); ++count) {
            std::string const upto = svg::path_segments_text(std::span<svg::PathSegment const>(segments.data(), count));
            if (static_cast<double>(svg::path_length(svg::parse_path_data(upto))) >= *distance) {
                found = count - 1;
                break;
            }
        }
        return written_segment(internals, segments[found]);
    });
    for (std::string_view const name : { "SVGPolylineElement", "SVGPolygonElement" }) {
        js::Object* poly = interface(in, name, "SVGGeometryElement");
        for (std::string_view const member : { "points", "animatedPoints" })
            animated_attribute<Kind::PointList>(in, *poly, member, "points", "SVGPointList");
    }

    // The structure (§5).
    js::Object* svg = interface(in, "SVGSVGElement", "SVGGraphicsElement");
    js::Object* use = interface(in, "SVGUseElement", "SVGGraphicsElement");
    js::Object* image = interface(in, "SVGImageElement", "SVGGraphicsElement");
    js::Object* foreign = interface(in, "SVGForeignObjectElement", "SVGGraphicsElement");
    js::Object* symbol = interface(in, "SVGSymbolElement", "SVGGraphicsElement");
    interface(in, "SVGGElement", "SVGGraphicsElement");
    interface(in, "SVGDefsElement", "SVGGraphicsElement");
    interface(in, "SVGSwitchElement", "SVGGraphicsElement");
    js::Object* view = interface(in, "SVGViewElement", "SVGElement");
    for (std::string_view const name : { "x", "y", "width", "height" }) {
        // An <svg>'s own width and height default to 100%.
        std::string_view const fallback = (name == "width" || name == "height") ? "100%" : "";
        animated_attribute<Kind::AnimatedLength>(in, *svg, name, name, "SVGAnimatedLength", 0, fallback);
        animated_attribute<Kind::AnimatedLength>(in, *use, name, name, "SVGAnimatedLength");
        animated_attribute<Kind::AnimatedLength>(in, *image, name, name, "SVGAnimatedLength");
        animated_attribute<Kind::AnimatedLength>(in, *foreign, name, name, "SVGAnimatedLength");
    }
    for (js::Object* fits : { svg, symbol, view }) {
        animated_attribute<Kind::AnimatedRect>(in, *fits, "viewBox", "viewBox", "SVGAnimatedRect");
        animated_attribute<Kind::AnimatedPreserveAspectRatio>(in, *fits, "preserveAspectRatio", "preserveAspectRatio", "SVGAnimatedPreserveAspectRatio");
    }
    animated_attribute<Kind::AnimatedPreserveAspectRatio>(in, *image, "preserveAspectRatio", "preserveAspectRatio", "SVGAnimatedPreserveAspectRatio");
    for (js::Object* linked : { use, image })
        animated_attribute<Kind::AnimatedString>(in, *linked, "href", "href", "SVGAnimatedString");

    // SVGSVGElement's own members (§5.2.2).
    element_method(in, *svg, "createSVGPoint", 0, [](Realm::Internals& internals, dom::Element&, Args) -> Native { return new_dom_point(internals, 0, 0); });
    element_method(in, *svg, "createSVGMatrix", 0, [](Realm::Internals& internals, dom::Element&, Args) -> Native {
        return new_dom_matrix_2d(internals, Matrix2D {});
    });
    element_method(in, *svg, "createSVGRect", 0, [](Realm::Internals& internals, dom::Element&, Args) -> Native { return make_rect(internals, 0, 0, 0, 0); });
    element_method(in, *svg, "createSVGNumber", 0, [](Realm::Internals& internals, dom::Element&, Args) -> Native {
        return js::Value::object(internals.interpreter.heap().allocate<SvgValueObject>(internals.prototype("SVGNumber"), nullptr, Kind::AnimatedNumber, std::string()));
    });
    element_method(in, *svg, "createSVGLength", 0, [](Realm::Internals& internals, dom::Element&, Args) -> Native {
        return js::Value::object(internals.interpreter.heap().allocate<SvgValueObject>(internals.prototype("SVGLength"), nullptr, Kind::Length, std::string()));
    });
    element_method(in, *svg, "createSVGTransform", 0, [](Realm::Internals& internals, dom::Element&, Args) -> Native {
        return js::Value::object(new_transform(internals, nullptr, std::string(), 0, false));
    });
    element_method(in, *svg, "createSVGTransformFromMatrix", 0, [](Realm::Internals& internals, dom::Element&, Args args) -> Native {
        std::optional<Matrix2D> const matrix = matrix_2d_from_init(internals, js::argument(args, 0));
        if (!matrix)
            return std::nullopt;
        SvgValueObject* const made = new_transform(internals, nullptr, std::string(), 0, false);
        made->own_matrix = from_2d(*matrix);
        return js::Value::object(made);
    });
    element_method(in, *svg, "getElementById", 1, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        std::optional<std::string> const id = internals.to_utf8(js::argument(args, 0));
        if (!id)
            return std::nullopt;
        std::vector<dom::Node*> pending;
        for (dom::Node* child : e.children())
            pending.push_back(child);
        std::reverse(pending.begin(), pending.end());
        while (!pending.empty()) {
            dom::Node* const node = pending.back();
            pending.pop_back();
            if (node->is_element() && attribute_text(static_cast<dom::Element const&>(*node), "id") == *id)
                return js::Value::object(internals.wrap(*node));
            std::vector<dom::Node*> children(node->children().begin(), node->children().end());
            for (auto it = children.rbegin(); it != children.rend(); ++it)
                pending.push_back(*it);
        }
        return js::Value::null();
    });
    // The fragment's animation clock (SVG 2 §5.1.4 and SVG Animations
    // §2.13): its outermost <svg>'s, whichever <svg> of it is asked.
    element_method(in, *svg, "pauseAnimations", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
        if (svg::SmilTimeline* const timeline = &e.document() == internals.document ? smil_timeline(internals, true) : nullptr)
            timeline->pause(e, internals.now() / 1000);
        return js::Value::undefined();
    });
    element_method(in, *svg, "unpauseAnimations", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
        if (svg::SmilTimeline* const timeline = &e.document() == internals.document ? smil_timeline(internals, true) : nullptr)
            timeline->unpause(e, internals.now() / 1000);
        return js::Value::undefined();
    });
    element_method(in, *svg, "setCurrentTime", 1, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        std::optional<double> const seconds = internals.interpreter.to_number(js::argument(args, 0));
        if (!seconds)
            return std::nullopt;
        if (!std::isfinite(*seconds))
            return internals.interpreter.throw_type_error("The provided float value is non-finite.");
        if (svg::SmilTimeline* const timeline = &e.document() == internals.document ? smil_timeline(internals, true) : nullptr) {
            timeline->set_current_time(e, *seconds, internals.now() / 1000);
            ++internals.mutations;
            ++internals.style_mutations;
        }
        return js::Value::undefined();
    });
    for (std::string_view const name : { "unsuspendRedraw", "unsuspendRedrawAll", "forceRedraw" }) {
        element_method(in, *svg, name, name == "unsuspendRedraw" ? 1 : 0, [name](Realm::Internals& internals, dom::Element&, Args args) -> Native {
            if (name == "unsuspendRedraw" && args.empty())
                return internals.interpreter.throw_type_error("Failed to execute 'unsuspendRedraw' on 'SVGSVGElement': 1 argument required.");
            return js::Value::undefined();
        });
    }
    // deselectAll(): the document's selection emptied, wherever it was.
    element_method(in, *svg, "deselectAll", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
        if (&e.document() == internals.document)
            internals.realm.clear_selection();
        return js::Value::undefined();
    });
    element_method(in, *svg, "animationsPaused", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
        svg::SmilTimeline const* const timeline = &e.document() == internals.document ? smil_timeline(internals, false) : nullptr;
        return js::Value::boolean(timeline && timeline->paused(e));
    });
    element_method(in, *svg, "getCurrentTime", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
        svg::SmilTimeline const* const timeline = &e.document() == internals.document ? smil_timeline(internals, false) : nullptr;
        return js::Value::number(timeline ? timeline->current_time(e, internals.now() / 1000) : 0.0);
    });
    element_method(in, *svg, "suspendRedraw", 1, [](Realm::Internals&, dom::Element&, Args) -> Native { return js::Value::number(0); });
    element_method(in, *svg, "checkIntersection", 2, [](Realm::Internals&, dom::Element&, Args) -> Native { return js::Value::boolean(false); });
    element_method(in, *svg, "checkEnclosure", 2, [](Realm::Internals&, dom::Element&, Args) -> Native { return js::Value::boolean(false); });
    // currentScale and currentTranslate (§5.1.6): an outermost <svg>'s zoom
    // and pan, kept by its document and drawn with; another <svg> has none
    // (1, and a point that moves nothing).
    auto const zoom_changed = [](Realm::Internals& internals, dom::Element& e) {
        e.document().note_attribute_change();
        ++internals.mutations;
        ++internals.style_mutations;
    };
    element_accessor(
        in, *svg, "currentScale",
        [](Realm::Internals&, dom::Element& e) -> Native {
            auto const& all = e.document().svg_zoom_and_pan;
            auto const found = all.find(&e);
            return js::Value::number(found != all.end() && svg::outermost_svg(e) == &e ? found->second.scale : 1.0);
        },
        [zoom_changed](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
            std::optional<double> const scale = internals.interpreter.to_number(value);
            if (!scale)
                return std::nullopt;
            if (!std::isfinite(*scale))
                return internals.interpreter.throw_type_error("The provided float value is non-finite.");
            if (svg::outermost_svg(e) != &e)
                return js::Value::undefined();
            e.document().svg_zoom_and_pan[&e].scale = *scale;
            zoom_changed(internals, e);
            return js::Value::undefined();
        });
    element_getter(in, *svg, "currentTranslate", [zoom_changed](Realm::Internals& internals, dom::Element& e) -> Native {
        js::Interpreter::Roots const roots(internals.interpreter);
        NodeWrapper& wrapper = wrapper_for(internals, e);
        internals.interpreter.root(js::Value::object(&wrapper));
        if (js::Object* const kept = wrapper.same_object("svg:currentTranslate"))
            return js::Value::object(kept);
        NodeWrapper* const held = &wrapper;
        js::Value const made = new_bound_dom_point(
            wrapper.realm().internals(), wrapper,
            [held]() -> std::optional<std::pair<double, double>> {
                if (held->detached())
                    return std::nullopt;
                dom::Element const& element = static_cast<dom::Element const&>(held->node());
                auto const& all = element.document().svg_zoom_and_pan;
                auto const found = all.find(&element);
                if (found == all.end() || svg::outermost_svg(element) != &element)
                    return std::nullopt;
                return std::pair { found->second.x, found->second.y };
            },
            [held, zoom_changed](double x, double y) {
                if (held->detached())
                    return;
                dom::Element& element = static_cast<dom::Element&>(held->node());
                if (svg::outermost_svg(element) != &element)
                    return;
                dom::Document::SvgZoomAndPan& zoom = element.document().svg_zoom_and_pan[&element];
                zoom.x = x;
                zoom.y = y;
                zoom_changed(held->realm().internals(), element);
            });
        wrapper.keep_same_object("svg:currentTranslate", made.as_object());
        return made;
    });

    // Text (§11).
    js::Object* text_content = interface(in, "SVGTextContentElement", "SVGGraphicsElement");
    js::Object* text_content_constructor = interpreter.get(*interpreter.global(), interpreter.key("SVGTextContentElement"))->as_object();
    for (auto const& [name, value] : { std::pair { "LENGTHADJUST_UNKNOWN", 0 }, std::pair { "LENGTHADJUST_SPACING", 1 }, std::pair { "LENGTHADJUST_SPACINGANDGLYPHS", 2 } }) {
        text_content->put(interpreter.key(name), js::Value::number(value), js::Enumerable);
        text_content_constructor->put(interpreter.key(name), js::Value::number(value), js::Enumerable);
    }
    animated_attribute<Kind::AnimatedLength>(in, *text_content, "textLength", "textLength", "SVGAnimatedLength");
    animated_attribute<Kind::AnimatedEnumeration>(in, *text_content, "lengthAdjust", "lengthAdjust", "SVGAnimatedEnumeration", 0, {}, &length_adjust);
    element_method(in, *text_content, "getComputedTextLength", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
        return js::Value::number(static_cast<double>(svg::text_length(e, style_lookup(internals))));
    });
    element_method(in, *text_content, "getNumberOfChars", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
        (void)internals;
        std::string text;
        gather_text(e, text);
        return js::Value::number(static_cast<double>(utf16_length(text)));
    });
    element_method(in, *text_content, "getSubStringLength", 2, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        std::optional<double> const count = internals.interpreter.to_number(js::argument(args, 1));
        if (!count)
            return std::nullopt;
        std::string text;
        gather_text(e, text);
        double const characters = static_cast<double>(utf16_length(text));
        double const total = static_cast<double>(svg::text_length(e, style_lookup(internals)));
        return js::Value::number(characters == 0 ? 0 : total * std::clamp(*count, 0.0, characters) / characters);
    });
    js::Object* positioning = interface(in, "SVGTextPositioningElement", "SVGTextContentElement");
    (void)positioning;
    interface(in, "SVGTextElement", "SVGTextPositioningElement");
    interface(in, "SVGTSpanElement", "SVGTextPositioningElement");
    js::Object* text_path = interface(in, "SVGTextPathElement", "SVGTextContentElement");
    animated_attribute<Kind::AnimatedLength>(in, *text_path, "startOffset", "startOffset", "SVGAnimatedLength");
    animated_attribute<Kind::AnimatedEnumeration>(in, *text_path, "method", "method", "SVGAnimatedEnumeration", 0, {}, &text_path_method);
    animated_attribute<Kind::AnimatedEnumeration>(in, *text_path, "spacing", "spacing", "SVGAnimatedEnumeration", 0, {}, &text_path_spacing);
    animated_attribute<Kind::AnimatedString>(in, *text_path, "href", "href", "SVGAnimatedString");

    // Descriptive and document elements (§5.9, §6, §15).
    for (std::string_view const name : { "SVGTitleElement", "SVGDescElement", "SVGMetadataElement", "SVGMPathElement" })
        interface(in, name, "SVGElement");
    js::Object* style = interface(in, "SVGStyleElement", "SVGElement");
    for (std::string_view const name : { "type", "media", "title" }) {
        element_accessor(
            in, *style, name,
            [name](Realm::Internals& internals, dom::Element& e) -> Native { return internals.string(attribute_text(e, name)); },
            [name](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
                std::optional<std::string> text = internals.to_utf8(value);
                if (!text)
                    return std::nullopt;
                set_attribute(internals, e, name, std::move(*text));
                return js::Value::undefined();
            });
    }
    // Its style sheet (CSSOM §6.3's LinkStyle), and whether that is off.
    element_getter(in, *style, "sheet", [](Realm::Internals& internals, dom::Element& e) -> Native { return style_sheet_of(internals, e); });
    element_accessor(
        in, *style, "disabled",
        [](Realm::Internals& internals, dom::Element& e) -> Native {
            js::Value const sheet = style_sheet_of(internals, e);
            if (!sheet.is_object())
                return js::Value::boolean(false);
            return internals.interpreter.get(*sheet.as_object(), internals.interpreter.key("disabled"));
        },
        [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
            js::Value const sheet = style_sheet_of(internals, e);
            if (sheet.is_object()) {
                js::Interpreter::Roots const roots(internals.interpreter);
                internals.interpreter.root(sheet);
                if (!internals.interpreter.set(*sheet.as_object(), internals.interpreter.key("disabled"), js::Value::boolean(js::Interpreter::to_boolean(value)), true))
                    return std::nullopt;
            }
            return js::Value::undefined();
        });
    js::Object* script = interface(in, "SVGScriptElement", "SVGElement");
    animated_attribute<Kind::AnimatedString>(in, *script, "href", "href", "SVGAnimatedString");

    // Paint servers (§14).
    js::Object* gradient = interface(in, "SVGGradientElement", "SVGElement");
    js::Object* gradient_constructor = interpreter.get(*interpreter.global(), interpreter.key("SVGGradientElement"))->as_object();
    for (auto const& [name, value] : { std::pair { "SVG_SPREADMETHOD_UNKNOWN", 0 }, std::pair { "SVG_SPREADMETHOD_PAD", 1 },
             std::pair { "SVG_SPREADMETHOD_REFLECT", 2 }, std::pair { "SVG_SPREADMETHOD_REPEAT", 3 } }) {
        gradient->put(interpreter.key(name), js::Value::number(value), js::Enumerable);
        gradient_constructor->put(interpreter.key(name), js::Value::number(value), js::Enumerable);
    }
    animated_attribute<Kind::AnimatedEnumeration>(in, *gradient, "gradientUnits", "gradientUnits", "SVGAnimatedEnumeration", 0, {}, &units_bounding_box);
    animated_attribute<Kind::AnimatedTransformList>(in, *gradient, "gradientTransform", "gradientTransform", "SVGAnimatedTransformList");
    animated_attribute<Kind::AnimatedEnumeration>(in, *gradient, "spreadMethod", "spreadMethod", "SVGAnimatedEnumeration", 0, {}, &spread_method);
    animated_attribute<Kind::AnimatedString>(in, *gradient, "href", "href", "SVGAnimatedString");
    using Initial = std::pair<std::string_view, std::string_view>;
    lengths(in, *interface(in, "SVGLinearGradientElement", "SVGGradientElement"),
        { Initial { "x1", "0%" }, Initial { "y1", "0%" }, Initial { "x2", "100%" }, Initial { "y2", "0%" } });
    lengths(in, *interface(in, "SVGRadialGradientElement", "SVGGradientElement"),
        { Initial { "cx", "50%" }, Initial { "cy", "50%" }, Initial { "r", "50%" }, Initial { "fx", "50%" }, Initial { "fy", "50%" }, Initial { "fr", "0%" } });
    js::Object* stop = interface(in, "SVGStopElement", "SVGElement");
    animated_attribute<Kind::AnimatedNumber>(in, *stop, "offset", "offset", "SVGAnimatedNumber");
    js::Object* pattern = interface(in, "SVGPatternElement", "SVGElement");
    lengths(in, *pattern, { "x", "y", "width", "height" });
    animated_attribute<Kind::AnimatedEnumeration>(in, *pattern, "patternUnits", "patternUnits", "SVGAnimatedEnumeration", 0, {}, &units_bounding_box);
    animated_attribute<Kind::AnimatedEnumeration>(in, *pattern, "patternContentUnits", "patternContentUnits", "SVGAnimatedEnumeration", 0, {}, &units_user_space);
    animated_attribute<Kind::AnimatedTransformList>(in, *pattern, "patternTransform", "patternTransform", "SVGAnimatedTransformList");
    animated_attribute<Kind::AnimatedRect>(in, *pattern, "viewBox", "viewBox", "SVGAnimatedRect");
    animated_attribute<Kind::AnimatedString>(in, *pattern, "href", "href", "SVGAnimatedString");

    // Clipping, masking and markers (CSS Masking §14, SVG 2 §11.6).
    js::Object* clip_path = interface(in, "SVGClipPathElement", "SVGElement");
    animated_attribute<Kind::AnimatedEnumeration>(in, *clip_path, "clipPathUnits", "clipPathUnits", "SVGAnimatedEnumeration", 0, {}, &units_user_space);
    animated_attribute<Kind::AnimatedTransformList>(in, *clip_path, "transform", "transform", "SVGAnimatedTransformList");
    js::Object* mask = interface(in, "SVGMaskElement", "SVGElement");
    lengths(in, *mask, { Initial { "x", "-10%" }, Initial { "y", "-10%" }, Initial { "width", "120%" }, Initial { "height", "120%" } });
    animated_attribute<Kind::AnimatedEnumeration>(in, *mask, "maskUnits", "maskUnits", "SVGAnimatedEnumeration", 0, {}, &units_bounding_box);
    animated_attribute<Kind::AnimatedEnumeration>(in, *mask, "maskContentUnits", "maskContentUnits", "SVGAnimatedEnumeration", 0, {}, &units_user_space);
    js::Object* marker = interface(in, "SVGMarkerElement", "SVGElement");
    lengths(in, *marker, { Initial { "refX", "" }, Initial { "refY", "" }, Initial { "markerWidth", "3" }, Initial { "markerHeight", "3" } });
    animated_attribute<Kind::AnimatedEnumeration>(in, *marker, "markerUnits", "markerUnits", "SVGAnimatedEnumeration", 0, {}, &marker_units);
    animated_attribute<Kind::AnimatedRect>(in, *marker, "viewBox", "viewBox", "SVGAnimatedRect");
    animated_attribute<Kind::AnimatedPreserveAspectRatio>(in, *marker, "preserveAspectRatio", "preserveAspectRatio", "SVGAnimatedPreserveAspectRatio");

    // Filters (Filter Effects §9): the interfaces and their region; the
    // primitives' own attributes wait for the filters to be drawn.
    js::Object* filter = interface(in, "SVGFilterElement", "SVGElement");
    lengths(in, *filter, { Initial { "x", "-10%" }, Initial { "y", "-10%" }, Initial { "width", "120%" }, Initial { "height", "120%" } });
    animated_attribute<Kind::AnimatedEnumeration>(in, *filter, "filterUnits", "filterUnits", "SVGAnimatedEnumeration", 0, {}, &units_bounding_box);
    animated_attribute<Kind::AnimatedEnumeration>(in, *filter, "primitiveUnits", "primitiveUnits", "SVGAnimatedEnumeration", 0, {}, &units_user_space);
    js::Object* transfer_function = interface(in, "SVGComponentTransferFunctionElement", "SVGElement");
    (void)transfer_function;
    for (std::string_view const name : { "SVGFEFuncAElement", "SVGFEFuncBElement", "SVGFEFuncGElement", "SVGFEFuncRElement" })
        interface(in, name, "SVGComponentTransferFunctionElement");
    for (std::string_view const name : { "SVGFEBlendElement", "SVGFEColorMatrixElement", "SVGFEComponentTransferElement", "SVGFECompositeElement",
             "SVGFEConvolveMatrixElement", "SVGFEDiffuseLightingElement", "SVGFEDisplacementMapElement", "SVGFEDistantLightElement",
             "SVGFEDropShadowElement", "SVGFEFloodElement", "SVGFEGaussianBlurElement", "SVGFEImageElement", "SVGFEMergeElement",
             "SVGFEMergeNodeElement", "SVGFEMorphologyElement", "SVGFEOffsetElement", "SVGFEPointLightElement", "SVGFESpecularLightingElement",
             "SVGFESpotLightElement", "SVGFETileElement", "SVGFETurbulenceElement" }) {
        js::Object* primitive = interface(in, name, "SVGElement");
        if (name != "SVGFEDistantLightElement" && name != "SVGFEPointLightElement" && name != "SVGFESpotLightElement" && name != "SVGFEMergeNodeElement")
            lengths(in, *primitive, { Initial { "x", "0%" }, Initial { "y", "0%" }, Initial { "width", "100%" }, Initial { "height", "100%" } });
    }

    // TimeEvent (SVG Animations §2.14): what a SMIL animation's begin, end
    // and each repeat are told with; `detail` is the iteration of a repeat.
    {
        js::Object* const time_event = interface(in, "TimeEvent", "Event");
        auto const event_of = [](js::Interpreter& interp, js::Value const& this_value) -> EventObject* {
            EventObject* const event = this_value.is_object() ? dynamic_cast<EventObject*>(this_value.as_object()) : nullptr;
            if (!event)
                interp.throw_type_error("Illegal invocation");
            return event;
        };
        define_getter(in, *time_event, "view", [event_of](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            if (!event_of(interp, this_value))
                return std::nullopt;
            return js::Value::object(internals_of(interp).window_proxy());
        });
        define_getter(in, *time_event, "detail", [event_of](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            EventObject const* const event = event_of(interp, this_value);
            if (!event)
                return std::nullopt;
            return js::Value::number(event->detail);
        });
        define_operation(interpreter, *time_event, "initTimeEvent", 1, [event_of](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            EventObject* const event = event_of(interp, this_value);
            if (!event)
                return std::nullopt;
            if (args.empty())
                return interp.throw_type_error("Failed to execute 'initTimeEvent' on 'TimeEvent': 1 argument required.");
            std::optional<std::string> type = internals_of(interp).to_utf8(js::argument(args, 0));
            if (!type)
                return std::nullopt;
            std::optional<std::int32_t> const detail = interp.to_int32(js::argument(args, 2));
            if (!detail)
                return std::nullopt;
            if (event->dispatching)
                return js::Value::undefined();
            event->type = std::move(*type);
            event->detail = *detail;
            event->initialized = true;
            return js::Value::undefined();
        });
    }

    // Animation (SVG Animations §2.13): the elements and their timing
    // methods, on the document's SMIL timeline.
    js::Object* animation = interface(in, "SVGAnimationElement", "SVGElement");
    for (bool const begins : { true, false }) {
        for (bool const at : { false, true }) {
            std::string_view const name = begins ? (at ? "beginElementAt" : "beginElement") : (at ? "endElementAt" : "endElement");
            element_method(in, *animation, name, at ? 1 : 0, [begins, at](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
                double offset = 0;
                if (at) {
                    std::optional<double> const seconds = internals.interpreter.to_number(js::argument(args, 0));
                    if (!seconds)
                        return std::nullopt;
                    if (!std::isfinite(*seconds))
                        return internals.interpreter.throw_type_error("The provided float value is non-finite.");
                    offset = *seconds;
                }
                svg::SmilTimeline* const timeline = &e.document() == internals.document ? smil_timeline(internals, true) : nullptr;
                if (!timeline)
                    return js::Value::undefined();
                if (begins)
                    timeline->begin_element_at(e, offset, internals.now() / 1000);
                else
                    timeline->end_element_at(e, offset, internals.now() / 1000);
                return js::Value::undefined();
            });
        }
    }
    element_method(in, *animation, "getStartTime", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
        svg::SmilTimeline* const timeline = &e.document() == internals.document ? smil_timeline(internals, true) : nullptr;
        std::optional<double> const start = timeline ? timeline->start_time(e, internals.now() / 1000) : std::nullopt;
        if (!start)
            return internals.throw_dom_exception("InvalidStateError", "No current interval.");
        return js::Value::number(*start);
    });
    element_method(in, *animation, "getCurrentTime", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
        svg::SmilTimeline const* const timeline = &e.document() == internals.document ? smil_timeline(internals, false) : nullptr;
        return js::Value::number(timeline ? timeline->element_time(e, internals.now() / 1000) : 0.0);
    });
    element_method(in, *animation, "getSimpleDuration", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
        svg::SmilTimeline* const timeline = &e.document() == internals.document ? smil_timeline(internals, true) : nullptr;
        std::optional<double> const duration = timeline ? timeline->simple_duration(e) : std::nullopt;
        if (!duration)
            return internals.throw_dom_exception("NotSupportedError", "No simple duration defined.");
        return js::Value::number(*duration);
    });
    element_getter(in, *animation, "targetElement", [](Realm::Internals& internals, dom::Element& e) -> Native {
        svg::SmilTimeline* const timeline = &e.document() == internals.document ? smil_timeline(internals, true) : nullptr;
        dom::Element const* target = nullptr;
        if (timeline) {
            static_cast<void>(timeline->start_time(e, internals.now() / 1000)); // (reads the tree as it is now)
            target = timeline->target_of(e);
        } else if (dom::Node const* const parent = e.parent(); parent && parent->is_element()) {
            target = static_cast<dom::Element const*>(parent);
        }
        return target ? js::Value::object(internals.wrap(*const_cast<dom::Element*>(target))) : js::Value::null();
    });
    for (std::string_view const name : { "SVGAnimateElement", "SVGSetElement", "SVGAnimateMotionElement", "SVGAnimateTransformElement" })
        interface(in, name, "SVGAnimationElement");
    tests(*animation);
    static constexpr std::string_view animation_events[] = { "begin", "end", "repeat" };
    define_event_handlers(in, *animation, animation_events);

    // --- What the interfaces above still owed ---------------------------------
    js::Object* const global = interpreter.global();
    auto const constants = [&](std::string_view interface_name, std::initializer_list<std::pair<char const*, int>> list) {
        js::Object* const prototype = in.prototype(interface_name);
        js::Object* const constructor = interpreter.get(*global, interpreter.key(interface_name))->as_object();
        for (auto const& [name, value] : list) {
            prototype->put(interpreter.key(name), js::Value::number(value), js::Enumerable);
            constructor->put(interpreter.key(name), js::Value::number(value), js::Enumerable);
        }
    };
    auto const number = [&](js::Object& prototype, std::string_view name, double fallback = 0, std::string_view attribute = {}, int pair = 0) {
        animated_attribute<Kind::AnimatedNumber>(in, prototype, name, attribute.empty() ? name : attribute, "SVGAnimatedNumber", fallback, {}, nullptr, pair);
    };
    auto const integer = [&](js::Object& prototype, std::string_view name, double fallback = 0, std::string_view attribute = {}, int pair = 0) {
        animated_attribute<Kind::AnimatedInteger>(in, prototype, name, attribute.empty() ? name : attribute, "SVGAnimatedInteger", fallback, {}, nullptr, pair);
    };
    auto const string = [&](js::Object& prototype, std::string_view name, std::string_view attribute = {}) {
        animated_attribute<Kind::AnimatedString>(in, prototype, name, attribute.empty() ? name : attribute, "SVGAnimatedString");
    };
    auto const enumerated = [&](js::Object& prototype, std::string_view name, EnumTable const& table, std::string_view attribute = {}) {
        animated_attribute<Kind::AnimatedEnumeration>(in, prototype, name, attribute.empty() ? name : attribute, "SVGAnimatedEnumeration", 0, {}, &table);
    };
    auto const numbers = [&](js::Object& prototype, std::string_view name) {
        animated_attribute<Kind::AnimatedNumberList>(in, prototype, name, name, "SVGAnimatedNumberList");
    };
    auto const proto = [&](std::string_view name) -> js::Object& { return *in.prototype(name); };

    // The filter primitives (Filter Effects §9.3 on).
    for (std::string_view const name : { "SVGFEBlendElement", "SVGFEColorMatrixElement", "SVGFEComponentTransferElement", "SVGFECompositeElement",
             "SVGFEConvolveMatrixElement", "SVGFEDiffuseLightingElement", "SVGFEDisplacementMapElement", "SVGFEDropShadowElement",
             "SVGFEFloodElement", "SVGFEGaussianBlurElement", "SVGFEImageElement", "SVGFEMergeElement", "SVGFEMorphologyElement",
             "SVGFEOffsetElement", "SVGFESpecularLightingElement", "SVGFETileElement", "SVGFETurbulenceElement" })
        string(proto(name), "result");
    for (std::string_view const name : { "SVGFEBlendElement", "SVGFEColorMatrixElement", "SVGFEComponentTransferElement", "SVGFECompositeElement",
             "SVGFEConvolveMatrixElement", "SVGFEDiffuseLightingElement", "SVGFEDisplacementMapElement", "SVGFEDropShadowElement",
             "SVGFEGaussianBlurElement", "SVGFEMergeNodeElement", "SVGFEMorphologyElement", "SVGFEOffsetElement",
             "SVGFESpecularLightingElement", "SVGFETileElement" })
        string(proto(name), "in1", "in");
    for (std::string_view const name : { "SVGFEBlendElement", "SVGFECompositeElement", "SVGFEDisplacementMapElement" })
        string(proto(name), "in2");
    enumerated(proto("SVGFEBlendElement"), "mode", blend_mode);
    constants("SVGFEBlendElement", { { "SVG_FEBLEND_MODE_UNKNOWN", 0 }, { "SVG_FEBLEND_MODE_NORMAL", 1 }, { "SVG_FEBLEND_MODE_MULTIPLY", 2 },
        { "SVG_FEBLEND_MODE_SCREEN", 3 }, { "SVG_FEBLEND_MODE_DARKEN", 4 }, { "SVG_FEBLEND_MODE_LIGHTEN", 5 }, { "SVG_FEBLEND_MODE_OVERLAY", 6 },
        { "SVG_FEBLEND_MODE_COLOR_DODGE", 7 }, { "SVG_FEBLEND_MODE_COLOR_BURN", 8 }, { "SVG_FEBLEND_MODE_HARD_LIGHT", 9 },
        { "SVG_FEBLEND_MODE_SOFT_LIGHT", 10 }, { "SVG_FEBLEND_MODE_DIFFERENCE", 11 }, { "SVG_FEBLEND_MODE_EXCLUSION", 12 },
        { "SVG_FEBLEND_MODE_HUE", 13 }, { "SVG_FEBLEND_MODE_SATURATION", 14 }, { "SVG_FEBLEND_MODE_COLOR", 15 }, { "SVG_FEBLEND_MODE_LUMINOSITY", 16 } });
    enumerated(proto("SVGFEColorMatrixElement"), "type", color_matrix_type);
    numbers(proto("SVGFEColorMatrixElement"), "values");
    constants("SVGFEColorMatrixElement", { { "SVG_FECOLORMATRIX_TYPE_UNKNOWN", 0 }, { "SVG_FECOLORMATRIX_TYPE_MATRIX", 1 },
        { "SVG_FECOLORMATRIX_TYPE_SATURATE", 2 }, { "SVG_FECOLORMATRIX_TYPE_HUEROTATE", 3 }, { "SVG_FECOLORMATRIX_TYPE_LUMINANCETOALPHA", 4 } });
    js::Object& transfer = proto("SVGComponentTransferFunctionElement");
    enumerated(transfer, "type", transfer_type);
    numbers(transfer, "tableValues");
    number(transfer, "slope", 1);
    number(transfer, "intercept");
    number(transfer, "amplitude", 1);
    number(transfer, "exponent", 1);
    number(transfer, "offset");
    constants("SVGComponentTransferFunctionElement", { { "SVG_FECOMPONENTTRANSFER_TYPE_UNKNOWN", 0 }, { "SVG_FECOMPONENTTRANSFER_TYPE_IDENTITY", 1 },
        { "SVG_FECOMPONENTTRANSFER_TYPE_TABLE", 2 }, { "SVG_FECOMPONENTTRANSFER_TYPE_DISCRETE", 3 }, { "SVG_FECOMPONENTTRANSFER_TYPE_LINEAR", 4 },
        { "SVG_FECOMPONENTTRANSFER_TYPE_GAMMA", 5 } });
    js::Object& composite = proto("SVGFECompositeElement");
    enumerated(composite, "operator", composite_operator);
    for (std::string_view const name : { "k1", "k2", "k3", "k4" })
        number(composite, name);
    constants("SVGFECompositeElement", { { "SVG_FECOMPOSITE_OPERATOR_UNKNOWN", 0 }, { "SVG_FECOMPOSITE_OPERATOR_OVER", 1 },
        { "SVG_FECOMPOSITE_OPERATOR_IN", 2 }, { "SVG_FECOMPOSITE_OPERATOR_OUT", 3 }, { "SVG_FECOMPOSITE_OPERATOR_ATOP", 4 },
        { "SVG_FECOMPOSITE_OPERATOR_XOR", 5 }, { "SVG_FECOMPOSITE_OPERATOR_ARITHMETIC", 6 } });
    js::Object& convolve = proto("SVGFEConvolveMatrixElement");
    integer(convolve, "orderX", 3, "order", 1);
    integer(convolve, "orderY", 3, "order", 2);
    numbers(convolve, "kernelMatrix");
    number(convolve, "divisor", 1);
    number(convolve, "bias");
    integer(convolve, "targetX");
    integer(convolve, "targetY");
    enumerated(convolve, "edgeMode", edge_duplicate);
    number(convolve, "kernelUnitLengthX", 0, "kernelUnitLength", 1);
    number(convolve, "kernelUnitLengthY", 0, "kernelUnitLength", 2);
    animated_attribute<Kind::AnimatedBoolean>(in, convolve, "preserveAlpha", "preserveAlpha", "SVGAnimatedBoolean");
    for (std::string_view const name : { "SVGFEConvolveMatrixElement", "SVGFEGaussianBlurElement" })
        constants(name, { { "SVG_EDGEMODE_UNKNOWN", 0 }, { "SVG_EDGEMODE_DUPLICATE", 1 }, { "SVG_EDGEMODE_WRAP", 2 }, { "SVG_EDGEMODE_NONE", 3 } });
    for (std::string_view const name : { "SVGFEDiffuseLightingElement", "SVGFESpecularLightingElement" }) {
        number(proto(name), "surfaceScale", 1);
        number(proto(name), "kernelUnitLengthX", 0, "kernelUnitLength", 1);
        number(proto(name), "kernelUnitLengthY", 0, "kernelUnitLength", 2);
    }
    number(proto("SVGFEDiffuseLightingElement"), "diffuseConstant", 1);
    number(proto("SVGFESpecularLightingElement"), "specularConstant", 1);
    number(proto("SVGFESpecularLightingElement"), "specularExponent", 1);
    number(proto("SVGFEDistantLightElement"), "azimuth");
    number(proto("SVGFEDistantLightElement"), "elevation");
    for (std::string_view const name : { "SVGFEPointLightElement", "SVGFESpotLightElement" }) {
        for (std::string_view const member : { "x", "y", "z" })
            number(proto(name), member);
    }
    for (std::string_view const member : { "pointsAtX", "pointsAtY", "pointsAtZ", "limitingConeAngle" })
        number(proto("SVGFESpotLightElement"), member);
    number(proto("SVGFESpotLightElement"), "specularExponent", 1);
    js::Object& displacement = proto("SVGFEDisplacementMapElement");
    number(displacement, "scale");
    enumerated(displacement, "xChannelSelector", channel_selector);
    enumerated(displacement, "yChannelSelector", channel_selector);
    constants("SVGFEDisplacementMapElement", { { "SVG_CHANNEL_UNKNOWN", 0 }, { "SVG_CHANNEL_R", 1 }, { "SVG_CHANNEL_G", 2 }, { "SVG_CHANNEL_B", 3 },
        { "SVG_CHANNEL_A", 4 } });
    for (std::string_view const name : { "SVGFEDropShadowElement", "SVGFEGaussianBlurElement" }) {
        double const initial = name == "SVGFEDropShadowElement" ? 2 : 0;
        number(proto(name), "stdDeviationX", initial, "stdDeviation", 1);
        number(proto(name), "stdDeviationY", initial, "stdDeviation", 2);
        element_method(in, proto(name), "setStdDeviation", 2, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
            if (args.size() < 2)
                return internals.interpreter.throw_type_error("Not enough arguments.");
            std::optional<double> const x = internals.interpreter.to_number(args[0]);
            std::optional<double> const y = x ? internals.interpreter.to_number(args[1]) : std::nullopt;
            if (!y)
                return std::nullopt;
            if (!std::isfinite(*x) || !std::isfinite(*y))
                return internals.interpreter.throw_type_error("The provided value is non-finite.");
            set_attribute(internals, e, "stdDeviation", number_text(*x) + " " + number_text(*y));
            return js::Value::undefined();
        });
    }
    number(proto("SVGFEDropShadowElement"), "dx", 2);
    number(proto("SVGFEDropShadowElement"), "dy", 2);
    enumerated(proto("SVGFEGaussianBlurElement"), "edgeMode", edge_none);
    js::Object& fe_image = proto("SVGFEImageElement");
    animated_attribute<Kind::AnimatedPreserveAspectRatio>(in, fe_image, "preserveAspectRatio", "preserveAspectRatio", "SVGAnimatedPreserveAspectRatio");
    string(fe_image, "crossOrigin", "crossorigin");
    string(fe_image, "href");
    js::Object& morphology = proto("SVGFEMorphologyElement");
    enumerated(morphology, "operator", morphology_operator);
    number(morphology, "radiusX", 0, "radius", 1);
    number(morphology, "radiusY", 0, "radius", 2);
    constants("SVGFEMorphologyElement", { { "SVG_MORPHOLOGY_OPERATOR_UNKNOWN", 0 }, { "SVG_MORPHOLOGY_OPERATOR_ERODE", 1 },
        { "SVG_MORPHOLOGY_OPERATOR_DILATE", 2 } });
    number(proto("SVGFEOffsetElement"), "dx");
    number(proto("SVGFEOffsetElement"), "dy");
    js::Object& turbulence = proto("SVGFETurbulenceElement");
    number(turbulence, "baseFrequencyX", 0, "baseFrequency", 1);
    number(turbulence, "baseFrequencyY", 0, "baseFrequency", 2);
    integer(turbulence, "numOctaves", 1);
    number(turbulence, "seed");
    enumerated(turbulence, "stitchTiles", stitch_tiles);
    enumerated(turbulence, "type", turbulence_type);
    constants("SVGFETurbulenceElement", { { "SVG_TURBULENCE_TYPE_UNKNOWN", 0 }, { "SVG_TURBULENCE_TYPE_FRACTALNOISE", 1 },
        { "SVG_TURBULENCE_TYPE_TURBULENCE", 2 }, { "SVG_STITCHTYPE_UNKNOWN", 0 }, { "SVG_STITCHTYPE_STITCH", 1 }, { "SVG_STITCHTYPE_NOSTITCH", 2 } });

    // A marker's orientation (§13.8.1).
    constants("SVGMarkerElement", { { "SVG_MARKERUNITS_UNKNOWN", 0 }, { "SVG_MARKERUNITS_USERSPACEONUSE", 1 }, { "SVG_MARKERUNITS_STROKEWIDTH", 2 },
        { "SVG_MARKER_ORIENT_UNKNOWN", 0 }, { "SVG_MARKER_ORIENT_AUTO", 1 }, { "SVG_MARKER_ORIENT_ANGLE", 2 },
        { "SVG_MARKER_ORIENT_AUTO_START_REVERSE", 3 } });
    enumerated(*marker, "orientType", marker_orient, "orient");
    animated_attribute<Kind::AnimatedAngle>(in, *marker, "orientAngle", "orient", "SVGAnimatedAngle");
    reflect_string(in, *marker, "orient", "orient");
    element_method(in, *marker, "setOrientToAuto", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
        set_attribute(internals, e, "orient", "auto");
        return js::Value::undefined();
    });
    element_method(in, *marker, "setOrientToAngle", 1, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        js::Value const value = js::argument(args, 0);
        auto* const angle = value.is_object() ? dynamic_cast<SvgValueObject*>(value.as_object()) : nullptr;
        if (!angle || angle->kind != Kind::Angle)
            return internals.interpreter.throw_type_error("The argument is not an SVGAngle.");
        Angle const given = angle_of(*angle);
        set_attribute(internals, e, "orient", number_text(given.number) + std::string(angle_suffixes[given.unit]));
        return js::Value::undefined();
    });
    constants("SVGTextPathElement", { { "TEXTPATH_METHODTYPE_UNKNOWN", 0 }, { "TEXTPATH_METHODTYPE_ALIGN", 1 }, { "TEXTPATH_METHODTYPE_STRETCH", 2 },
        { "TEXTPATH_SPACINGTYPE_UNKNOWN", 0 }, { "TEXTPATH_SPACINGTYPE_AUTO", 1 }, { "TEXTPATH_SPACINGTYPE_EXACT", 2 } });

    // Where each glyph of a text goes (§11.2.1): lists of lengths, and of
    // the turns.
    for (std::string_view const name : { "x", "y", "dx", "dy" })
        animated_attribute<Kind::AnimatedLengthList>(in, *positioning, name, name, "SVGAnimatedLengthList");
    numbers(*positioning, "rotate");

    // The rest: an attribute each.
    string(proto("SVGMPathElement"), "href");
    animated_attribute<Kind::AnimatedPreserveAspectRatio>(in, *pattern, "preserveAspectRatio", "preserveAspectRatio", "SVGAnimatedPreserveAspectRatio");
    reflect_string(in, *script, "type", "type");
    for (js::Object* const fetched : { script, image })
        element_accessor(
            in, *fetched, "crossOrigin",
            [](Realm::Internals& internals, dom::Element& e) -> Native {
                dom::Attr const* const attr = e.find_attribute("crossorigin");
                if (!attr)
                    return js::Value::null();
                return internals.string(ascii_ci_equals(attr->value, "use-credentials") ? "use-credentials" : "anonymous");
            },
            [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
                if (value.is_nullish()) {
                    remove_attribute(internals, e, "crossorigin");
                    return js::Value::undefined();
                }
                std::optional<std::string> text = internals.to_utf8(value);
                if (!text)
                    return std::nullopt;
                set_attribute(internals, e, "crossorigin", std::move(*text));
                return js::Value::undefined();
            });
    element_method(in, *svg, "createSVGAngle", 0, [](Realm::Internals& internals, dom::Element&, Args) -> Native {
        return js::Value::object(internals.interpreter.heap().allocate<SvgValueObject>(internals.prototype("SVGAngle"), nullptr, Kind::Angle, std::string()));
    });
}

}
