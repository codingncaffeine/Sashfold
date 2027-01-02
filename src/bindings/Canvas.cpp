#include "bindings/Internal.h"
#include "bindings/MediaStream.h"

#include "core/Exif.h"
#include "ui/SourceSet.h"
#include "bindings/NodeSupport.h"

#include "bindings/Fetching.h"

// The canvas element's 2D context (HTML section4.12.5): HTMLCanvasElement's
// getContext, toDataURL and toBlob; CanvasRenderingContext2D over the
// drawing model of paint/Canvas2D, which rasterizes with the SVG renderer's
// path code; CanvasGradient, CanvasPattern, Path2D, TextMetrics, ImageData,
// ImageBitmap and createImageBitmap. A canvas keeps its state with its
// element's wrapper; the ones drawn on are listed for the host, which lays
// their pictures out and paints them as it does a video's frames, written
// again in place as the canvas changes.

#include "core/Ascii.h"
#include "core/Base64.h"
#include "core/Bitmap.h"
#include "core/Bmp.h"
#include "core/Gif.h"
#include "core/Jpeg.h"
#include "core/Png.h"
#include "core/Unicode.h"
#include "css/StyleResolver.h"
#include "dom/Direction.h"
#include "dom/Dom.h"
#include "js/Object.h"
#include "js/Runtime.h"
#include "js/Strings.h"
#include "net/DataUrl.h"
#include "paint/Canvas2D.h"
#include "paint/PictureColor.h"
#include "svg/Svg.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sashfold::bindings {

namespace {

using canvas::Surface;

// The largest bitmap a canvas is given, in pixels: past it the canvas
// keeps a bitmap of no size, and draws nothing (a browser refuses such a
// canvas too).
constexpr std::size_t max_canvas_pixels = 64u * 1024u * 1024u;

class ContextObject;
class OffscreenCanvasObject;

// A canvas element's own state, kept by its wrapper: its bitmap, its
// context, whether anything of another origin has been drawn into it, and
// the picture handed to the host. An OffscreenCanvas keeps one too, which
// no host is shown.
class CanvasStateObject final : public js::Object {
public:
    explicit CanvasStateObject(NodeWrapper* the_wrapper, OffscreenCanvasObject* the_offscreen = nullptr)
        : Object(nullptr, Class::Host)
        , wrapper(the_wrapper)
        , offscreen(the_offscreen)
    {
    }
    // The canvas it is the state of: one of the two.
    NodeWrapper* wrapper;
    OffscreenCanvasObject* offscreen;
    // An element whose control has gone to an OffscreenCanvas: what that
    // one has drawn, which is what the element shows from then on.
    std::shared_ptr<CanvasPlaceholder> placeholder;
    std::uint64_t taken_at = 0; // CanvasPlaceholder::painted, as last read into the bitmap
    std::shared_ptr<Surface> surface;
    // The color space its 2D context was made with (HTML §4.12.5.1.1,
    // CanvasRenderingContext2DSettings): the bitmap's.
    PixelSpace space = PixelSpace::Srgb;
    // Its colorType is float16: the bitmap keeps what the color space's
    // 8 bits would clip, which here means it is held in Display P3
    // whatever space the context names.
    bool float16 = false;
    ContextObject* context = nullptr;
    // The canvas's WebGL context, when that is the kind it has: what it
    // draws is brought into the bitmap when something reads the bitmap.
    js::Object* webgl = nullptr;
    // Its ImageBitmapRenderingContext, when that is the kind it has.
    js::Object* bitmap_renderer = nullptr;
    // The same picture with its colors straight, for a WebGL context that
    // keeps them so.
    std::shared_ptr<Bitmap> webgl_straight;
    bool origin_clean = true;
    // Made by a context whose alpha setting is false: every pixel stays
    // opaque (HTML section4.12.5.1.1), transparent black reading as opaque black.
    bool opaque = false;
    bool listed = false;
    std::uint64_t painted = 0; // moves with every change to the bitmap
    std::uint64_t blank = 0; // what `painted` was when its context was made, with nothing drawn yet
    std::uint64_t presented_at = ~std::uint64_t { 0 };
    std::shared_ptr<Bitmap> presented;
    std::uint64_t shape = 0;
    std::uint64_t frames = 0;

    void trace(js::Tracer& tracer) override;
    std::size_t size_in_bytes() const override { return sizeof(*this) + (surface ? surface->pixels.capacity() : 0); }
    // Gives it a bitmap, and tells the heap of it.
    void take_surface(std::shared_ptr<Surface> made)
    {
        surface = std::move(made);
        if (js::Heap* const owner = heap(); owner != nullptr && surface)
            owner->grew(surface->pixels.capacity());
    }
};

// The drawing state (HTML section4.12.5.1.2) that save() pushes.
struct ContextState {
    canvas::DrawState draw;
    canvas::Style fill;
    canvas::Style stroke;
    js::Value fill_object; // the CanvasGradient or CanvasPattern fillStyle returns, else undefined
    js::Value stroke_object;
    svg::StrokeStyle pen { 1, svg::LineCap::Butt, svg::LineJoin::Miter, 10, {}, 0 };
    // The line settings as script set them, which the attributes and
    // getLineDash answer with: the pen holds them in floats for the
    // rasterizer, and 0.3 in a float reads back as 0.30000001192092896.
    double line_width = 1;
    double miter_limit = 10;
    double dash_offset = 0;
    std::vector<double> dashes;
    canvas::Font font;
    std::string font_text = "10px sans-serif";
    canvas::TextLayout text;
    std::string direction = "inherit";
    std::string letter_spacing = "0px";
    std::string word_spacing = "0px";
    std::string font_kerning = "auto";
    std::string font_stretch = "normal";
    std::string font_variant_caps = "normal";
    std::string text_rendering = "auto";
    std::string lang = "inherit";
    std::string filter = "none";
    js::Value filter_object; // the CanvasFilter the attribute was given, else undefined
    // Whether the state was pushed by beginLayer rather than save.
    bool opens_layer = false;
    std::string smoothing_quality = "low";
    // The shadow's color as written when sRGB cannot hold it (Style::wide).
    bool shadow_wide = false;
    float shadow_wide_rgb[3] = { 0, 0, 0 };
};

// A layer that is open (beginLayer): what is drawn until it ends, and what
// it goes through then.
struct OpenLayer {
    Surface surface;
    paint::FilterGraph filter;
    bool dropped = false; // opened under a transform nothing can be drawn through
};

class ContextObject final : public js::Object {
public:
    ContextObject(js::Object* prototype, CanvasStateObject& the_owner)
        : Object(prototype, Class::Host)
        , owner(&the_owner)
    {
    }
    CanvasStateObject* owner;
    ContextState state;
    std::vector<ContextState> stack;
    std::vector<OpenLayer> layers;
    canvas::PathBuilder path;
    bool alpha = true;
    bool will_read_frequently = false;
    bool desynchronized = false;

    void trace(js::Tracer& tracer) override
    {
        Object::trace(tracer);
        tracer.visit(owner);
        tracer.visit(state.fill_object);
        tracer.visit(state.stroke_object);
        tracer.visit(state.filter_object);
        for (ContextState const& saved : stack) {
            tracer.visit(saved.fill_object);
            tracer.visit(saved.stroke_object);
            tracer.visit(saved.filter_object);
        }
    }
};

// An OffscreenCanvas (HTML section 4.12.5.3): its size, its state, and the
// element it draws for, if one gave it its control.
class OffscreenCanvasObject final : public EventTargetObject {
public:
    explicit OffscreenCanvasObject(js::Object* prototype)
        : EventTargetObject(prototype)
    {
    }
    double width = 0;
    double height = 0;
    CanvasStateObject* state = nullptr;
    std::shared_ptr<CanvasPlaceholder> placeholder;
    bool detached = false;
    bool waiting = false; // in Internals::offscreen_canvases_drawn

    void trace(js::Tracer& tracer) override
    {
        EventTargetObject::trace(tracer);
        tracer.visit(state);
    }
};

// An ImageBitmapRenderingContext (HTML section 4.12.5.2).
class BitmapRendererObject final : public js::Object {
public:
    BitmapRendererObject(js::Object* prototype, CanvasStateObject& the_owner)
        : Object(prototype, Class::Host)
        , owner(&the_owner)
    {
    }
    CanvasStateObject* owner;
    void trace(js::Tracer& tracer) override
    {
        Object::trace(tracer);
        tracer.visit(owner);
    }
};

void CanvasStateObject::trace(js::Tracer& tracer)
{
    Object::trace(tracer);
    tracer.visit(wrapper);
    tracer.visit(offscreen);
    tracer.visit(context);
    tracer.visit(webgl);
    tracer.visit(bitmap_renderer);
}

// The canvas a context's `canvas` attribute answers with.
js::Value canvas_of(CanvasStateObject const& state)
{
    return state.wrapper ? js::Value::object(state.wrapper) : js::Value::object(state.offscreen);
}

class GradientObject final : public js::Object {
public:
    GradientObject(js::Object* prototype, std::shared_ptr<canvas::Gradient> the_gradient)
        : Object(prototype, Class::Host)
        , gradient(std::move(the_gradient))
    {
    }
    std::shared_ptr<canvas::Gradient> gradient;
};

// A CanvasFilter: the steps its constructor read.
class CanvasFilterObject final : public js::Object {
public:
    CanvasFilterObject(js::Object* prototype, std::shared_ptr<paint::FilterGraph const> the_graph)
        : Object(prototype, Class::Host)
        , graph(std::move(the_graph))
    {
    }
    std::shared_ptr<paint::FilterGraph const> graph;
};

class PatternObject final : public js::Object {
public:
    PatternObject(js::Object* prototype, std::shared_ptr<canvas::Pattern> the_pattern, bool clean)
        : Object(prototype, Class::Host)
        , pattern(std::move(the_pattern))
        , origin_clean(clean)
    {
    }
    std::shared_ptr<canvas::Pattern> pattern;
    bool origin_clean;
};

class Path2DObject final : public js::Object {
public:
    explicit Path2DObject(js::Object* prototype)
        : Object(prototype, Class::Host)
    {
    }
    canvas::PathBuilder path;
    std::size_t size_in_bytes() const override { return sizeof(*this) + path.path.segments.capacity() * sizeof(svg::Path::Segment); }
};

// A text with what it was measured in: what its clusters are drawn from
// later, whatever the context's font has become.
struct MeasuredText {
    std::u32string text;
    canvas::Font font;
    canvas::TextLayout layout;

    // The text's length as a script counts it, and the character that
    // starts at (or holds) one of its code units.
    std::size_t units() const
    {
        return unit_of(text.size());
    }
    std::size_t unit_of(std::size_t character) const
    {
        std::size_t units = 0;
        for (std::size_t i = 0; i < character && i < text.size(); ++i)
            units += text[i] > 0xFFFF ? 2 : 1;
        return units;
    }
    std::size_t character_at(std::size_t unit) const
    {
        std::size_t units = 0;
        for (std::size_t i = 0; i < text.size(); ++i) {
            units += text[i] > 0xFFFF ? 2 : 1;
            if (units > unit)
                return i;
        }
        return text.size();
    }
};

class TextMetricsObject final : public js::Object {
public:
    TextMetricsObject(js::Object* prototype, canvas::TextMeasure the_measure, std::shared_ptr<MeasuredText const> the_text)
        : Object(prototype, Class::Host)
        , measure(the_measure)
        , text(std::move(the_text))
    {
    }
    canvas::TextMeasure measure;
    std::shared_ptr<MeasuredText const> text;
};

// Characters of a measured text that are drawn as one, and the point of
// them that is placed: (x, y) from the point the text is drawn at.
class TextClusterObject final : public js::Object {
public:
    explicit TextClusterObject(js::Object* prototype)
        : Object(prototype, Class::Host)
    {
    }
    std::shared_ptr<MeasuredText const> text;
    canvas::TextRange part;
    double left = 0; // its edges along the line, from the same point
    double right = 0;
    double x = 0;
    double y = 0;
    canvas::TextLayout::Align align = canvas::TextLayout::Align::Left;
    canvas::TextLayout::Baseline baseline = canvas::TextLayout::Baseline::Alphabetic;
};

class ImageDataObject final : public js::Object {
public:
    explicit ImageDataObject(js::Object* prototype)
        : Object(prototype, Class::Host)
    {
    }
    int width = 0;
    int height = 0;
    PixelSpace space = PixelSpace::Srgb; // colorSpace
    js::Value data; // a Uint8ClampedArray
    void trace(js::Tracer& tracer) override
    {
        Object::trace(tracer);
        tracer.visit(data);
    }
};

class ImageBitmapObject final : public js::Object {
public:
    explicit ImageBitmapObject(js::Object* prototype)
        : Object(prototype, Class::Host)
    {
    }
    std::shared_ptr<Surface const> surface; // null once closed
    // Its colors not multiplied by alpha, for one made with
    // premultiplyAlpha "none": what a texture made of it is given.
    std::shared_ptr<Bitmap const> straight;
    // The picture it is the whole of, when that one was turned by its Exif
    // block: the turn stays on record, for a canvas that asks for the
    // picture as it was stored (image-orientation: none).
    std::shared_ptr<Bitmap const> turned;
    int width = 0;
    int height = 0;
    bool origin_clean = true;
    std::size_t size_in_bytes() const override { return sizeof(*this) + (surface ? surface->pixels.size() : 0); }
};

// An <img>'s picture as the realm fetched and decoded it, kept by the
// element's wrapper for the source it was had for: for a canvas, and for an
// image the host does not fetch (one made by script), whose load or error
// event the realm fires itself.
class PictureObject final : public js::Object {
public:
    PictureObject()
        : Object(nullptr, Class::Host)
    {
    }
    std::string source;
    std::shared_ptr<Surface const> surface;
    std::shared_ptr<Bitmap const> straight; // as it was decoded
    bool origin_clean = true;
    bool failed = false; // the fetch failed: nothing came
    bool broken = false; // failed, or bytes that are no picture
    bool settled = false; // the realm fired this source's load or error event
    // The source the last load the realm queued is for: a queued task for
    // any other source, overtaken by a newer one, fires nothing.
    std::string pending;
    // The source whose bytes are on their way, on a thread of the loader's.
    std::string coming;
    std::size_t size_in_bytes() const override { return sizeof(*this) + (surface ? surface->pixels.size() : 0); }
};

// --- Helpers ---------------------------------------------------------------------------

template<typename T>
T* object_as(js::Value const& value)
{
    return value.is_object() ? dynamic_cast<T*>(value.as_object()) : nullptr;
}

Native not_enough(js::Interpreter& interp, std::string_view method, std::string_view interface, std::size_t required, std::size_t given)
{
    return interp.throw_type_error("Failed to execute '" + std::string(method) + "' on '" + std::string(interface) + "': "
        + std::to_string(required) + " argument" + (required == 1 ? "" : "s") + " required, but only " + std::to_string(given)
        + " present.");
}

// The arguments converted to numbers (unrestricted double), in order; the
// exception pending when one threw.
std::optional<std::vector<double>> numbers_of(js::Interpreter& interp, Args args, std::size_t from, std::size_t count)
{
    std::vector<double> out;
    out.reserve(count);
    for (std::size_t i = from; i < from + count; ++i) {
        std::optional<double> const value = interp.to_number(js::argument(args, i));
        if (!value)
            return std::nullopt;
        out.push_back(*value);
    }
    return out;
}

bool all_finite(std::vector<double> const& values)
{
    return std::all_of(values.begin(), values.end(), [](double v) { return std::isfinite(v); });
}

// WebIDL [EnforceRange] long.
std::optional<int> enforce_long(js::Interpreter& interp, js::Value const& value)
{
    std::optional<double> const number = interp.to_number(value);
    if (!number)
        return std::nullopt;
    if (!std::isfinite(*number))
        return interp.throw_type_error("The value is not a finite number.");
    double const truncated = std::trunc(*number);
    if (truncated < -2147483648.0 || truncated > 2147483647.0)
        return interp.throw_type_error("The value is outside the range of a long.");
    return static_cast<int>(truncated);
}

std::string number_text(double value) { return encode_utf8(js::number_to_string(value)); }

// A color as the context serializes it (HTML section4.12.5.1.3): #rrggbb when
// opaque, else rgba() with the alpha as short as it can be written and still
// come back to the same byte.
std::string serialize_color(Color color)
{
    char buffer[64];
    if (color.a == 255) {
        std::snprintf(buffer, sizeof buffer, "#%02x%02x%02x", color.r, color.g, color.b);
        return buffer;
    }
    std::string alpha;
    if (color.a == 0) {
        alpha = "0";
    } else {
        for (int digits = 1; digits <= 3; ++digits) {
            double const scale = digits == 1 ? 10 : digits == 2 ? 100 : 1000;
            double const rounded = std::round(color.a / 255.0 * scale) / scale;
            if (static_cast<int>(std::lround(rounded * 255)) == color.a || digits == 3) {
                std::snprintf(buffer, sizeof buffer, "%.*f", digits, rounded);
                alpha = buffer;
                while (!alpha.empty() && alpha.back() == '0')
                    alpha.pop_back();
                if (!alpha.empty() && alpha.back() == '.')
                    alpha.pop_back();
                break;
            }
        }
    }
    std::snprintf(buffer, sizeof buffer, "rgba(%d, %d, %d, %s)", color.r, color.g, color.b, alpha.c_str());
    return buffer;
}

dom::Element* canvas_element(CanvasStateObject const& state)
{
    if (!state.wrapper || state.wrapper->detached())
        return nullptr;
    dom::Node& node = state.wrapper->node();
    return node.is_element() ? &static_cast<dom::Element&>(node) : nullptr;
}

// A color string as fillStyle, strokeStyle, shadowColor and addColorStop
// take one; currentcolor is the canvas's own color, black without one.
Color current_color(Realm::Internals& in, dom::Element const* element)
{
    if (element && in.hooks.computed_style && &element->root() == in.document) {
        if (css::ComputedStyle const* style = in.hooks.computed_style(*element))
            return style->color;
    }
    return Color { 0, 0, 0, 255 };
}

std::optional<Color> parse_canvas_color(Realm::Internals& in, std::string_view text, dom::Element const* element)
{
    std::string trimmed(text);
    while (!trimmed.empty() && (trimmed.back() == ' ' || trimmed.back() == '\t' || trimmed.back() == '\n'))
        trimmed.pop_back();
    std::size_t start = 0;
    while (start < trimmed.size() && (trimmed[start] == ' ' || trimmed[start] == '\t' || trimmed[start] == '\n'))
        ++start;
    if (ascii_lower(std::string_view(trimmed).substr(start)) == "currentcolor") {
        return current_color(in, element);
    }
    bool const reads_current = ascii_lower(text).find("currentcolor") != std::string::npos;
    return css::parse_color_text(text, reads_current ? current_color(in, element) : Color { 0, 0, 0, 255 });
}

// A color given for a style, with what its bytes leave out.
struct CanvasColor {
    Color color;
    css::ColorF exact; // sRGB-encoded, past 0..1 where sRGB cannot hold it
    bool modern = false; // written past the legacy sRGB syntaxes
    std::string text; // how it is read back when it is
};

// The text of a color function: its channels to six places, `none` and a
// full alpha left out.
std::string modern_color_text(std::string_view text, css::ColorF const& color)
{
    std::string const lower = ascii_lower(text);
    std::size_t const start = std::min(lower.find_first_not_of(" \t\n\r\f"), lower.size());
    std::size_t const open = std::min(lower.find('(', start), lower.size());
    std::string function = lower.substr(start, open - start);
    // The space a color() names, or the one a color-mix() mixes in: the
    // last word before the channels, or the one after `in`.
    std::string space = "srgb";
    std::vector<std::string> words;
    std::string word;
    for (std::size_t i = open + (open < lower.size() ? 1 : 0); i < lower.size(); ++i) {
        char const c = lower[i];
        if (is_ascii_alphanumeric(static_cast<unsigned char>(c)) || c == '-') {
            word += c;
            continue;
        }
        if (!word.empty())
            words.push_back(std::exchange(word, {}));
    }
    constexpr std::string_view named[] = { "srgb", "srgb-linear", "display-p3", "a98-rgb", "prophoto-rgb", "rec2020", "xyz-d50", "xyz-d65", "xyz" };
    constexpr std::string_view own[] = { "lab", "lch", "oklab", "oklch" };
    auto const is_named = [&](std::string const& w) { return std::ranges::find(named, w) != std::end(named); };
    if (function == "color") {
        // A relative color's origin may be a color() too: the space is the
        // first name after it, which is the last of the names.
        for (std::string const& w : words) {
            if (is_named(w))
                space = w;
        }
    } else if (function == "color-mix") {
        function = "color";
        if (words.size() >= 2 && words[0] == "in") {
            if (std::ranges::find(own, words[1]) != std::end(own))
                function = words[1];
            else if (is_named(words[1]))
                space = words[1];
        }
    } else if (std::ranges::find(own, function) == std::end(own)) {
        function = "color";
    }
    if (space == "xyz")
        space = "xyz-d65";
    std::optional<css::ColorChannels> const channels = css::channels_of(function, space, color);
    if (!channels)
        return {};
    auto const number = [](double value) { return number_text(std::round(value * 1e6) / 1e6 + 0.0); };
    std::string out = function + "(";
    if (function == "color")
        out += space + " ";
    out += number(channels->values[0]) + " " + number(channels->values[1]) + " " + number(channels->values[2]);
    if (color.alpha < 1)
        out += " / " + number(color.alpha);
    return out + ")";
}

std::optional<CanvasColor> parse_style_color(Realm::Internals& in, std::string const& text, dom::Element const* element)
{
    std::optional<Color> const color = parse_canvas_color(in, text, element);
    if (!color)
        return std::nullopt;
    CanvasColor out { *color, css::to_color_f(*color), css::is_non_legacy_color_text(text), {} };
    if (std::optional<css::ColorF> const exact = css::parse_color_text_wide(text, out.modern ? current_color(in, element) : Color { 0, 0, 0, 255 }))
        out.exact = *exact;
    if (out.modern)
        out.text = modern_color_text(text, out.exact);
    return out;
}

// What a script gives for a color, as CSS text: text, a CSSColorValue, or a
// plain object with its components, `r`, `g`, `b` and `a`, from 0 to 1.
// Nullopt having thrown.
std::optional<std::string> color_input_text(Realm::Internals& in, js::Value const& value)
{
    if (std::optional<std::string> text = color_value_text(value))
        return text;
    if (value.is_object()) {
        js::Object& object = *value.as_object();
        if (object.has_property(in.interpreter.key("r"))) {
            double parts[4] = { 0, 0, 0, 1 };
            constexpr std::string_view names[4] = { "r", "g", "b", "a" };
            for (std::size_t i = 0; i < 4; ++i) {
                std::optional<js::Value> const part = object.get(in.interpreter, in.interpreter.key(names[i]), value);
                if (!part)
                    return std::nullopt;
                if (part->is_undefined())
                    continue;
                std::optional<double> const number = in.interpreter.to_number(*part);
                if (!number)
                    return std::nullopt;
                parts[i] = std::isfinite(*number) ? std::clamp(*number, 0.0, 1.0) : 0.0;
            }
            char text[160];
            std::snprintf(text, sizeof text, "rgb(%.6f%% %.6f%% %.6f%% / %.6f)", parts[0] * 100, parts[1] * 100, parts[2] * 100, parts[3]);
            return std::string(text);
        }
    }
    return in.to_utf8(value);
}

// --- The canvas's state and bitmap -------------------------------------------------------

int dimension_of(dom::Element const& element, std::string_view name, int fallback)
{
    dom::Attr const* const attribute = element.find_attribute(name);
    if (!attribute)
        return fallback;
    std::optional<double> const value = parse_html_non_negative_integer(attribute->value);
    if (!value || *value > 2147483647.0)
        return fallback;
    return static_cast<int>(*value);
}

std::pair<int, int> canvas_size(dom::Element const& element)
{
    return { dimension_of(element, "width", 300), dimension_of(element, "height", 150) };
}

CanvasStateObject& state_of(Realm::Internals& in, dom::Element& element)
{
    NodeWrapper& wrapper = wrapper_for(in, element);
    if (js::Object* const kept = wrapper.same_object("canvas state"))
        return *static_cast<CanvasStateObject*>(kept);
    CanvasStateObject* made = nullptr;
    {
        js::Heap::NoCollect const no_collect(in.interpreter.heap());
        made = in.interpreter.heap().allocate<CanvasStateObject>(&wrapper);
        wrapper.keep_same_object("canvas state", made);
    }
    return *made;
}

std::pair<int, int> offscreen_size(OffscreenCanvasObject const& canvas)
{
    // (One too large for a bitmap gets none, as an element's does.)
    double const most = 2147483647.0;
    return { static_cast<int>(std::min(canvas.width, most)), static_cast<int>(std::min(canvas.height, most)) };
}

std::shared_ptr<Surface> make_surface(std::pair<int, int> size)
{
    std::size_t const pixels = static_cast<std::size_t>(size.first) * static_cast<std::size_t>(size.second);
    if (pixels > max_canvas_pixels)
        return std::make_shared<Surface>();
    return std::make_shared<Surface>(size.first, size.second);
}

// An opaque canvas's alpha fixed at one. The colors are premultiplied, so
// what was drawn with less than full alpha reads as drawn over black.
void force_opaque(Surface& surface)
{
    for (std::size_t i = 3; i < surface.pixels.size(); i += 4)
        surface.pixels[i] = 255;
}

// The canvas's bitmap, made at its attributes' size the first time it is needed.
Surface& surface_of(CanvasStateObject& state)
{
    if (!state.surface) {
        dom::Element* element = canvas_element(state);
        state.take_surface(make_surface(element ? canvas_size(*element) : state.offscreen ? offscreen_size(*state.offscreen) : std::pair { 300, 150 }));
        if (state.opaque)
            force_opaque(*state.surface);
    }
    state.surface->space = state.float16 ? PixelSpace::DisplayP3 : state.space;
    return *state.surface;
}

// A picture as a canvas of `target`'s space draws it: its Display P3 copy
// for a canvas that holds Display P3, where it has one, else its pixels
// taken to the canvas's space when the two differ.
std::shared_ptr<Surface const> in_space_of(Surface const& target, std::shared_ptr<Surface const> const& source)
{
    if (!source)
        return source;
    std::shared_ptr<Surface const> const& from = target.space == PixelSpace::DisplayP3 && source->wide ? source->wide : source;
    if (from->space == target.space)
        return from;
    auto converted = std::make_shared<Surface>(*from);
    converted->wide = nullptr;
    convert_pixels(converted->pixels.data(), converted->pixels.size() / 4, from->space, target.space, true);
    converted->space = target.space;
    return converted;
}

// A color for a surface of a space: sRGB's as it is, Display P3's worked
// from the color as written when sRGB could not hold it.
Color color_in(PixelSpace space, Color color, bool wide = false, float const* wide_rgb = nullptr)
{
    if (space == PixelSpace::Srgb) {
        if (!wide)
            return color;
        // A canvas clips a color to what its bitmap holds, channel by channel.
        auto const clipped = [](float v) { return static_cast<std::uint8_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); };
        return Color { clipped(wide_rgb[0]), clipped(wide_rgb[1]), clipped(wide_rgb[2]), color.a };
    }
    if (!wide) {
        std::uint8_t pixel[4] = { color.r, color.g, color.b, 255 };
        convert_pixels(pixel, 1, PixelSpace::Srgb, space, false);
        return Color { pixel[0], pixel[1], pixel[2], color.a };
    }
    // sRGB-encoded components past 0..1: the curve mirrored below zero,
    // then to linear Display P3 and through the curve again.
    static constexpr double to_p3[9] = { 0.8224621, 0.1775380, 0.0, 0.0331941, 0.9668058, 0.0, 0.0170827, 0.0723974, 0.9105199 };
    auto const decode = [](double v) {
        double const a = std::abs(v);
        double const linear = a <= 0.04045 ? a / 12.92 : std::pow((a + 0.055) / 1.055, 2.4);
        return v < 0 ? -linear : linear;
    };
    auto const encode = [](double v) {
        v = std::clamp(v, 0.0, 1.0);
        return v <= 0.0031308 ? v * 12.92 : 1.055 * std::pow(v, 1.0 / 2.4) - 0.055;
    };
    double const linear[3] = { decode(static_cast<double>(wide_rgb[0])), decode(static_cast<double>(wide_rgb[1])), decode(static_cast<double>(wide_rgb[2])) };
    std::uint8_t out[3];
    for (std::size_t r = 0; r < 3; ++r)
        out[r] = static_cast<std::uint8_t>(std::lround(encode(to_p3[r * 3] * linear[0] + to_p3[r * 3 + 1] * linear[1] + to_p3[r * 3 + 2] * linear[2]) * 255.0));
    return Color { out[0], out[1], out[2], color.a };
}

// The drawing state as a surface of a space reads it: its shadow's color
// in that space.
canvas::DrawState draw_state_in(PixelSpace space, ContextState const& state)
{
    canvas::DrawState out = state.draw;
    out.shadow_color = color_in(space, state.draw.shadow_color, state.shadow_wide, state.shadow_wide_rgb);
    return out;
}

// A change to the bitmap: the host's picture is out of date, and the canvas
// is listed for the host if it is not yet.
void touched(Realm::Internals& in, CanvasStateObject& state)
{
    if (state.opaque && state.surface)
        force_opaque(*state.surface);
    ++state.painted;
    if (state.offscreen) {
        // Shown by the element it draws for, once this turn of the loop is over.
        if (state.offscreen->placeholder && !state.offscreen->waiting) {
            state.offscreen->waiting = true;
            in.offscreen_canvases_drawn.push_back(state.offscreen);
        }
        return;
    }
    if (!state.listed) {
        state.listed = true;
        in.canvases.push_back(&state);
    }
}

// A canvas with a WebGL context: what the context has drawn since the
// bitmap last had it is read into the bitmap. False when nothing changed.
void bring_webgl(Realm::Internals& in, CanvasStateObject& state)
{
    if (state.placeholder) {
        // What the OffscreenCanvas that draws for it has shown so far.
        std::lock_guard<std::mutex> const lock(state.placeholder->mutex);
        if (state.placeholder->picture && state.taken_at != state.placeholder->painted) {
            state.taken_at = state.placeholder->painted;
            state.take_surface(std::make_shared<Surface>(Surface::from_bitmap(*state.placeholder->picture)));
            state.origin_clean = state.placeholder->origin_clean;
            ++state.painted;
        }
        return;
    }
    if (!state.webgl || !webgl_changed(*state.webgl))
        return;
    std::pair<int, int> const size = webgl_buffer_size(*state.webgl);
    if (size.first <= 0 || size.second <= 0)
        return;
    if (!state.surface || state.surface->width != size.first || state.surface->height != size.second)
        state.take_surface(std::make_shared<Surface>(size.first, size.second));
    if (webgl_premultiplied(*state.webgl)) {
        state.webgl_straight.reset();
        webgl_present(in, *state.webgl, state.surface->pixels.data(), true);
        return;
    }
    // A context whose colors are not multiplied by alpha: kept as they
    // are for what encodes or uploads the canvas, and multiplied for what
    // paints it, so that neither loses what the other needs.
    auto straight = std::make_shared<Bitmap>(size.first, size.second, Color { 0, 0, 0, 0 });
    if (!webgl_present(in, *state.webgl, straight->writable_pixels().data(), false))
        return;
    *state.surface = Surface::from_bitmap(*straight);
    state.webgl_straight = std::move(straight);
}

void reset_context(ContextObject& context)
{
    ContextState fresh;
    context.state = std::move(fresh);
    context.stack.clear();
    context.layers.clear();
    context.path = canvas::PathBuilder {};
}

// A canvas with a layer open has no picture to give yet: every use of its
// pixels throws (HTML section 4.12.5.1.3).
bool layers_open(CanvasStateObject const& state) { return state.context && !state.context->layers.empty(); }

Native throw_layers_open(Realm::Internals& in, std::string_view method)
{
    return in.throw_dom_exception("InvalidStateError", "Failed to execute '" + std::string(method) + "': a layer is open: endLayer() has not been called for every beginLayer().");
}

// --- Picture sources ---------------------------------------------------------------------

// What a CanvasImageSource offers to draw (HTML section4.12.5.1.15, "check the
// usability of the image argument"): a picture; nothing yet (draw nothing);
// or an error thrown.
struct SourcePicture {
    std::shared_ptr<Surface const> surface;
    // The same picture with its colors not multiplied by alpha, where the
    // source has it so: what a texture is made of.
    std::shared_ptr<Bitmap const> straight;
    bool origin_clean = true;
    bool usable = false; // false: draw nothing and return
};

PageRequest picture_request(net::Url const& url, bool cors)
{
    PageRequest request;
    request.url = url;
    request.mode = cors ? FetchMode::Cors : FetchMode::NoCors;
    request.destination = "image";
    return request;
}

std::optional<std::vector<std::uint8_t>> picture_bytes_of(FetchOutcome outcome, bool& clean)
{
    if (!outcome.ok || outcome.status < 200 || outcome.status > 299)
        return std::nullopt;
    clean = outcome.type != "opaque";
    return std::move(outcome.body);
}

std::optional<std::vector<std::uint8_t>> fetch_picture_bytes(Realm::Internals& in, net::Url const& url, bool cors, bool& clean)
{
    clean = true;
    if (url.scheme == "data") {
        std::optional<net::DataUrlPayload> payload = net::parse_data_url(url);
        if (!payload)
            return std::nullopt;
        return std::move(payload->bytes);
    }
    if (url.scheme == "blob") {
        auto const it = blob_for(in, url.serialize());
        if (!it)
            return std::nullopt;
        return it->bytes;
    }
    return picture_bytes_of(perform_fetch(in, picture_request(url, cors)), clean);
}

std::optional<Bitmap> decode_picture(std::vector<std::uint8_t> const& bytes)
{
    // (A picture whose file embeds a color profile is shown by it.)
    auto const by_its_profile = [&bytes](std::optional<Bitmap> decoded) {
        if (decoded)
            apply_embedded_color(*decoded, bytes);
        return decoded;
    };
    if (looks_like_png(bytes))
        return by_its_profile(decode_png(bytes));
    if (looks_like_gif(bytes))
        return decode_gif(bytes);
    if (looks_like_jpeg(bytes))
        return by_its_profile(decode_jpeg(bytes));
    if (looks_like_bmp(bytes))
        return decode_bmp(bytes);
    // A vector picture is not drawn here: its decoder styles it through the
    // cascade, which is the host's to run, and a script may run on any of
    // the runners' threads.
    return std::nullopt;
}

bool same_origin_url(Realm::Internals& in, net::Url const& url)
{
    if (url.scheme == "data" || url.scheme == "blob" || url.scheme == "about")
        return true;
    return url.serialize_origin() == in.origin_url.serialize_origin();
}

// Whether a picture the host fetched is CORS-same-origin with the document
// (HTML section 2.5.4): its bytes came from the document's origin where its
// redirects ended, or, for an element with a crossorigin attribute, from an
// origin whose response passed the CORS check (Fetch section 4.9) for the
// attribute's credentials mode. A picture whose source the host cannot
// say is another origin's.
bool host_picture_clean(Realm::Internals& in, dom::Element const& image, HostPicture const& picture)
{
    if (!picture.from)
        return false;
    if (same_origin_url(in, *picture.from))
        return true;
    dom::Attr const* const crossorigin = image.find_attribute("crossorigin");
    if (!crossorigin)
        return false;
    bool const credentials = ascii_lower(crossorigin->value) == "use-credentials";
    if (picture.allow_origin == "*")
        return !credentials;
    if (picture.allow_origin != in.origin_url.serialize_origin())
        return false;
    return !credentials || picture.allow_credentials;
}

// How an image asks for its picture, as its crossorigin attribute says:
// "none", "anonymous" or "use-credentials".
std::string cors_of(dom::Element const& image)
{
    dom::Attr const* const crossorigin = image.find_attribute("crossorigin");
    return !crossorigin ? "none" : ascii_lower(crossorigin->value) == "use-credentials" ? "use-credentials" : "anonymous";
}

// What came for an <img>'s source, decoded and kept for that source.
PictureObject& keep_picture(Realm::Internals& in, dom::Element& image, net::Url const& url,
    std::optional<std::vector<std::uint8_t>> const& bytes, bool cors, bool clean)
{
    NodeWrapper& wrapper = wrapper_for(in, image);
    auto* kept = static_cast<PictureObject*>(wrapper.same_object("canvas picture"));
    std::string const key = url.serialize();
    if (!kept) {
        js::Heap::NoCollect const no_collect(in.interpreter.heap());
        kept = in.interpreter.heap().allocate<PictureObject>();
        wrapper.keep_same_object("canvas picture", kept);
    }
    if (kept->source != key)
        kept->settled = false;
    kept->source = key;
    kept->surface.reset();
    kept->straight.reset();
    kept->failed = !bytes;
    kept->broken = !bytes;
    if (bytes) {
        if (std::optional<Bitmap> decoded = decode_picture(*bytes)) {
            kept->surface = std::make_shared<Surface const>(Surface::from_bitmap(*decoded));
            kept->straight = std::make_shared<Bitmap const>(std::move(*decoded));
        } else if (svg::looks_like_svg(*bytes)) {
            // A vector picture, drawn at the size it declares.
            if (std::optional<Bitmap> drawn = svg::decode_svg(*bytes)) {
                kept->surface = std::make_shared<Surface const>(Surface::from_bitmap(*drawn));
                kept->straight = std::make_shared<Bitmap const>(std::move(*drawn));
            }
        } else
            kept->broken = true;
    }
    kept->origin_clean = clean && (cors || same_origin_url(in, url));
    if (kept->surface && (url.scheme == "http" || url.scheme == "https")) {
        if (in.available_pictures.size() >= 256)
            std::erase_if(in.available_pictures, [](auto const& one) { return one.second.surface.expired(); });
        in.available_pictures[{ key, cors_of(image) }] = { kept->surface, kept->straight, kept->origin_clean };
    }
    return *kept;
}

// An image given an address whose picture the document already has takes it
// as it is, with nothing fetched (HTML §4.8.4.3.4, "update the image data").
bool take_available_picture(Realm::Internals& in, dom::Element const& image, PictureObject& picture, std::string const& key)
{
    auto const found = in.available_pictures.find({ key, cors_of(image) });
    if (found == in.available_pictures.end())
        return false;
    auto surface = std::static_pointer_cast<Surface const>(found->second.surface.lock());
    auto straight = std::static_pointer_cast<Bitmap const>(found->second.straight.lock());
    if (!surface || !straight)
        return false;
    picture.source = key;
    picture.surface = std::move(surface);
    picture.straight = std::move(straight);
    picture.origin_clean = found->second.origin_clean;
    picture.failed = false;
    picture.broken = false;
    picture.settled = false;
    return true;
}

// The picture of an <img>'s source as fetched and decoded here, the first
// time it is asked for and then kept for that source.
PictureObject& fetched_picture(Realm::Internals& in, dom::Element& image, net::Url const& url)
{
    if (auto* const kept = static_cast<PictureObject*>(wrapper_for(in, image).same_object("canvas picture")); kept && kept->source == url.serialize())
        return *kept;
    bool const cors = image.find_attribute("crossorigin") != nullptr;
    bool clean = true;
    std::optional<std::vector<std::uint8_t>> const bytes = fetch_picture_bytes(in, url, cors, clean);
    return keep_picture(in, image, url, bytes, cors, clean);
}

// Whether an image element names a picture at all.
bool names_picture(dom::Element const& image)
{
    if (!image.is_svg("image")) {
        dom::Attr const* const src = image.find_attribute("src");
        return src && !src->value.empty();
    }
    return std::ranges::any_of(image.attributes(), [](dom::Attr const& one) { return one.local_name == "href" && !one.value.empty(); });
}

// An <img>'s picture: from the host when it holds it, else fetched and
// decoded here the first time for its source.
Native image_picture(Realm::Internals& in, dom::Element& image, SourcePicture& out)
{
    std::optional<net::Url> url;
    if (image.is_svg("image")) {
        if (!names_picture(image))
            return js::Value::undefined();
        if (std::optional<ui::ImageSource> chosen = ui::select_image_source(image, &in.base_url(), css::MediaContext {}))
            url = std::move(chosen->url);
    } else {
        dom::Attr const* const src = image.find_attribute("src");
        if (!src || src->value.empty()) {
            // No picture named: nothing to draw.
            return js::Value::undefined();
        }
        url = net::parse_url(src->value, &in.base_url());
    }
    if (!url)
        return in.throw_dom_exception("InvalidStateError", "The image is broken.");
    // The host's picture for an element it fetches (one in the document);
    // one it does not fetch is fetched here.
    ImageState const state = in.hooks.image_picture && in.hooks.image_state ? in.hooks.image_state(image) : ImageState::None;
    if (state != ImageState::None) {
        if (state == ImageState::Pending)
            return js::Value::undefined();
        if (state == ImageState::Broken)
            return in.throw_dom_exception("InvalidStateError", "The image is broken.");
        HostPicture const held = in.hooks.image_picture(image);
        if (!held.bitmap)
            return js::Value::undefined();
        out.surface = std::make_shared<Surface const>(Surface::from_bitmap(*held.bitmap));
        out.straight = held.bitmap;
        out.origin_clean = host_picture_clean(in, image, held);
        out.usable = true;
        return js::Value::undefined();
    }
    // One whose bytes are on their way has nothing to draw yet.
    if (auto const* const coming = static_cast<PictureObject const*>(wrapper_for(in, image).same_object("canvas picture"));
        coming && !coming->coming.empty() && coming->coming == url->serialize() && coming->source != coming->coming)
        return js::Value::undefined();
    // Fetched now even while the load the realm queued for it waits for its
    // task, as a picture in the list of available images is had at once
    // (HTML section4.8.4.3.4's update the image data, step 6).
    PictureObject const& picture = fetched_picture(in, image, *url);
    // A picture that could not be had is broken once its failure is known:
    // its element is in the document, whose load it has had time to fail by,
    // or its error event has been fired. Before that one made by script is
    // taken as still on its way (draw nothing), as a browser's would be.
    // Bytes that are no picture are broken; a vector picture has nothing to
    // draw here.
    bool const broken = picture.broken && (!picture.failed || picture.settled || &image.root() == in.document);
    if (broken)
        return in.throw_dom_exception("InvalidStateError", "The image is broken.");
    out.surface = picture.surface;
    out.straight = picture.straight;
    out.origin_clean = picture.origin_clean;
    out.usable = picture.surface && picture.surface->width > 0 && picture.surface->height > 0;
    return js::Value::undefined();
}

// The picture of any CanvasImageSource; the exception pending on nullopt.
Native source_picture(Realm::Internals& in, js::Value const& value, SourcePicture& out, std::string_view method)
{
    js::Interpreter& interp = in.interpreter;
    if (NodeWrapper* const wrapper = in.wrapper_of(value); wrapper && wrapper->node().is_element()) {
        auto& element = static_cast<dom::Element&>(wrapper->node());
        if (element.is_html("img") || element.is_svg("image"))
            return image_picture(in, element, out);
        if (element.is_html("canvas")) {
            CanvasStateObject& state = state_of(in, element);
            if (layers_open(state))
                return throw_layers_open(in, method);
            bring_webgl(in, state);
            Surface const& surface = surface_of(state);
            if (surface.width == 0 || surface.height == 0)
                return in.throw_dom_exception("InvalidStateError", "The canvas has no pixels.");
            out.surface = std::make_shared<Surface const>(surface);
            if (state.webgl && state.webgl_straight)
                out.straight = std::make_shared<Bitmap const>(*state.webgl_straight);
            out.origin_clean = state.origin_clean;
            out.usable = true;
            return js::Value::undefined();
        }
        if (element.is_html("video")) {
            std::shared_ptr<Bitmap const> const picture = media_current_picture(in, element);
            if (!picture)
                return js::Value::undefined();
            out.surface = std::make_shared<Surface const>(Surface::from_bitmap(*picture));
            out.straight = picture;
            out.usable = true;
            return js::Value::undefined();
        }
    }
    if (auto* canvas = object_as<OffscreenCanvasObject>(value)) {
        if (canvas->detached)
            return in.throw_dom_exception("InvalidStateError", "The OffscreenCanvas has been transferred.");
        if (layers_open(*canvas->state))
            return throw_layers_open(in, method);
        Surface const& surface = surface_of(*canvas->state);
        if (surface.width == 0 || surface.height == 0)
            return in.throw_dom_exception("InvalidStateError", "The canvas has no pixels.");
        out.surface = std::make_shared<Surface const>(surface);
        out.origin_clean = canvas->state->origin_clean;
        out.usable = true;
        return js::Value::undefined();
    }
    if (auto* bitmap = object_as<ImageBitmapObject>(value)) {
        if (!bitmap->surface)
            return in.throw_dom_exception("InvalidStateError", "The ImageBitmap has been closed.");
        out.surface = bitmap->surface;
        out.straight = bitmap->turned;
        out.origin_clean = bitmap->origin_clean;
        out.usable = true;
        return js::Value::undefined();
    }
    return interp.throw_type_error("Failed to execute '" + std::string(method)
        + "' on 'CanvasRenderingContext2D': The provided value is not of type '(HTMLCanvasElement or HTMLImageElement or HTMLVideoElement or ImageBitmap or OffscreenCanvas or SVGImageElement or VideoFrame)'.");
}

// --- The context's this ------------------------------------------------------------------

std::optional<ContextObject*> this_context(js::Interpreter& interp, js::Value const& this_value)
{
    if (auto* context = object_as<ContextObject>(this_value))
        return context;
    return interp.throw_type_error("Illegal invocation");
}

using ContextBody = std::function<Native(Realm::Internals&, ContextObject&, Args)>;

void context_method(Realm::Internals& in, js::Object& prototype, std::string_view name, int length, ContextBody body)
{
    define_operation(in.interpreter, prototype, name, length,
        [body = std::move(body)](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<ContextObject*> const self = this_context(interp, this_value);
            if (!self)
                return std::nullopt;
            return body(internals_of(interp), **self, args);
        });
}

using ContextGetter = std::function<Native(Realm::Internals&, ContextObject&)>;
using ContextSetter = std::function<Native(Realm::Internals&, ContextObject&, js::Value const&)>;

void context_attribute(Realm::Internals& in, js::Object& prototype, std::string_view name, ContextGetter getter, ContextSetter setter = {})
{
    js::NativeFunction::Callback set;
    if (setter) {
        set = [setter = std::move(setter)](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<ContextObject*> const self = this_context(interp, this_value);
            if (!self)
                return std::nullopt;
            Native const done = setter(internals_of(interp), **self, js::argument(args, 0));
            if (!done)
                return std::nullopt;
            return js::Value::undefined();
        };
    }
    define_getter(
        in, prototype, name,
        [getter = std::move(getter)](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<ContextObject*> const self = this_context(interp, this_value);
            if (!self)
                return std::nullopt;
            return getter(internals_of(interp), **self);
        },
        std::move(set));
}

// An enumerated attribute: a value outside the list is ignored.
void enum_attribute(Realm::Internals& in, js::Object& prototype, std::string_view name, std::vector<std::string> values,
    std::function<std::string(ContextObject const&)> read, std::function<void(ContextObject&, std::string const&)> write)
{
    context_attribute(
        in, prototype, name, [read](Realm::Internals& internals, ContextObject& c) -> Native { return internals.string(read(c)); },
        [values = std::move(values), write](Realm::Internals& internals, ContextObject& c, js::Value const& value) -> Native {
            std::optional<std::string> const text = internals.to_utf8(value);
            if (!text)
                return std::nullopt;
            if (std::find(values.begin(), values.end(), *text) != values.end())
                write(c, *text);
            return js::Value::undefined();
        });
}

// --- Painting through the context ----------------------------------------------------

std::optional<svg::FillRule> fill_rule_of(Realm::Internals& in, js::Value const& value)
{
    if (value.is_undefined())
        return svg::FillRule::NonZero;
    std::optional<std::string> const text = in.to_utf8(value);
    if (!text)
        return std::nullopt;
    if (*text == "nonzero")
        return svg::FillRule::NonZero;
    if (*text == "evenodd")
        return svg::FillRule::EvenOdd;
    return in.interpreter.throw_type_error("The provided value '" + *text + "' is not a valid enum value of type CanvasFillRule.");
}

canvas::Transform transform_of(Matrix2D const& m) { return canvas::Transform { m.a, m.b, m.c, m.d, m.e, m.f }; }

// --- Filters ---------------------------------------------------------------------------

// Reads the members of one filter primitive written as an object, each an
// error (a TypeError left pending) when it is there and is not what it must
// be.
class PrimitiveReader {
public:
    PrimitiveReader(Realm::Internals& in, js::Object& object)
        : m_in(in)
        , m_object(object)
    {
    }

    // The member's value; `there` is false when the object has none.
    bool member(std::string_view name, js::Value& value, bool& there)
    {
        js::Interpreter& interp = m_in.interpreter;
        std::optional<bool> const has = interp.has_property(m_object, interp.key(name));
        if (!has)
            return false;
        there = *has;
        if (!there)
            return true;
        std::optional<js::Value> const got = interp.get(m_object, interp.key(name));
        if (!got)
            return false;
        value = *got;
        interp.root(value);
        return true;
    }

    bool wrong(std::string_view name)
    {
        m_in.interpreter.throw_type_error("The filter's '" + std::string(name) + "' is not a value it can take.");
        return false;
    }

    bool number(std::string_view name, double& out, double lowest = -std::numeric_limits<double>::infinity())
    {
        js::Value value;
        bool there = false;
        if (!member(name, value, there))
            return false;
        return !there || finite(name, value, out, lowest);
    }

    bool real(std::string_view name, float& out)
    {
        double value = static_cast<double>(out);
        if (!number(name, value))
            return false;
        out = static_cast<float>(value);
        return true;
    }

    // One number for both axes, or a pair with one for each.
    bool pair(std::string_view name, double& x, double& y, bool required = false, double lowest = -std::numeric_limits<double>::infinity())
    {
        js::Value value;
        bool there = false;
        if (!member(name, value, there))
            return false;
        if (!there)
            return !required || wrong(name);
        if (value.is_object() && js::Interpreter::is_array(value)) {
            std::optional<std::vector<js::Value>> const both = m_in.interpreter.iterable_to_list(value);
            if (!both)
                return false;
            if (both->size() == 2)
                return finite(name, (*both)[0], x, lowest) && finite(name, (*both)[1], y, lowest);
        }
        if (!finite(name, value, x, lowest))
            return false;
        y = x;
        return true;
    }

    // One of a few words.
    bool word(std::string_view name, std::span<std::string_view const> words, std::size_t& which)
    {
        js::Value value;
        bool there = false;
        if (!member(name, value, there))
            return false;
        if (!there)
            return true;
        std::optional<std::string> const text = m_in.to_utf8(value);
        if (!text)
            return false;
        for (std::size_t i = 0; i < words.size(); ++i) {
            if (words[i] == *text) {
                which = i;
                return true;
            }
        }
        return wrong(name);
    }

    bool numbers(std::string_view name, js::Value const& value, std::vector<float>& out)
    {
        if (!value.is_object())
            return wrong(name);
        std::optional<std::vector<js::Value>> const list = m_in.interpreter.iterable_to_list(value);
        if (!list)
            return false;
        for (js::Value const& one : *list) {
            double number = 0;
            if (!finite(name, one, number))
                return false;
            out.push_back(static_cast<float>(number));
        }
        return true;
    }

    bool finite(std::string_view name, js::Value const& value, double& out, double lowest = -std::numeric_limits<double>::infinity())
    {
        std::optional<double> const number = m_in.interpreter.to_number(value);
        if (!number)
            return false;
        if (!std::isfinite(*number) || *number < lowest)
            return wrong(name);
        out = *number;
        return true;
    }

private:
    Realm::Internals& m_in;
    js::Object& m_object;
};

bool read_transfer(Realm::Internals& in, PrimitiveReader& from, std::string_view name, paint::TransferFunction& out)
{
    js::Value value;
    bool there = false;
    if (!from.member(name, value, there))
        return false;
    if (!there || value.is_nullish())
        return true;
    if (!value.is_object())
        return from.wrong(name);
    PrimitiveReader function(in, *value.as_object());
    static constexpr std::string_view kinds[] = { "identity", "table", "discrete", "linear", "gamma" };
    std::size_t kind = 0;
    if (!function.word("type", kinds, kind))
        return false;
    out.kind = static_cast<paint::TransferFunction::Kind>(kind);
    js::Value table;
    if (!function.member("tableValues", table, there) || (there && !function.numbers("tableValues", table, out.table)))
        return false;
    return function.real("slope", out.slope) && function.real("intercept", out.intercept) && function.real("amplitude", out.amplitude)
        && function.real("exponent", out.exponent) && function.real("offset", out.offset);
}

// One primitive as a step of the graph; a name that is no primitive's adds
// nothing.
bool read_primitive(Realm::Internals& in, dom::Element const* element, js::Value const& value, paint::FilterGraph& graph)
{
    using Step = paint::FilterStep;
    if (!value.is_object()) {
        in.interpreter.throw_type_error("The provided value is not of type 'CanvasFilterPrimitive'.");
        return false;
    }
    PrimitiveReader from(in, *value.as_object());
    js::Value named;
    bool there = false;
    if (!from.member("name", named, there))
        return false;
    if (!there)
        return true;
    std::optional<std::string> const name = in.to_utf8(named);
    if (!name)
        return false;
    Step step;
    step.inputs = { graph.empty() ? Step::source_graphic : static_cast<int>(graph.size()) - 1 };
    if (*name == "gaussianBlur") {
        step.kind = Step::Kind::Blur;
        if (!from.pair("stdDeviation", step.x_amount, step.y_amount, true))
            return false;
    } else if (*name == "dropShadow") {
        step.kind = Step::Kind::DropShadow;
        step.dx = step.dy = step.x_amount = step.y_amount = 2;
        if (!from.number("dx", step.dx) || !from.number("dy", step.dy) || !from.pair("stdDeviation", step.x_amount, step.y_amount) || !from.real("floodOpacity", step.opacity))
            return false;
        js::Value color;
        if (!from.member("floodColor", color, there))
            return false;
        if (there) {
            std::optional<std::string> const text = in.to_utf8(color);
            if (!text)
                return false;
            std::optional<Color> const parsed = parse_canvas_color(in, *text, element);
            if (!parsed)
                return from.wrong("floodColor");
            step.color = *parsed;
        }
    } else if (*name == "colorMatrix") {
        step.kind = Step::Kind::ColorMatrix;
        static constexpr std::string_view kinds[] = { "matrix", "saturate", "hueRotate", "luminanceToAlpha" };
        std::size_t kind = 0;
        if (!from.word("type", kinds, kind))
            return false;
        if (kind == 0) {
            js::Value values;
            std::vector<float> matrix;
            if (!from.member("values", values, there) || !from.numbers("values", values, matrix))
                return false;
            if (matrix.size() != step.matrix.size())
                return from.wrong("values");
            std::copy(matrix.begin(), matrix.end(), step.matrix.begin());
        } else if (kind == 3) {
            step.matrix = paint::luminance_to_alpha_matrix();
        } else {
            double amount = kind == 1 ? 1 : 0;
            if (!from.number("values", amount))
                return false;
            step.matrix = kind == 1 ? paint::saturate_matrix(static_cast<float>(amount)) : paint::hue_rotate_matrix(static_cast<float>(amount));
        }
    } else if (*name == "componentTransfer") {
        step.kind = Step::Kind::ComponentTransfer;
        static constexpr std::string_view channels[] = { "funcR", "funcG", "funcB", "funcA" };
        for (std::size_t k = 0; k < 4; ++k) {
            if (!read_transfer(in, from, channels[k], step.functions[k]))
                return false;
        }
    } else if (*name == "convolveMatrix") {
        step.kind = Step::Kind::Convolve;
        js::Value kernel;
        if (!from.member("kernelMatrix", kernel, there))
            return false;
        if (!there || !kernel.is_object())
            return from.wrong("kernelMatrix");
        std::optional<std::vector<js::Value>> const rows = in.interpreter.iterable_to_list(kernel);
        if (!rows)
            return false;
        std::size_t columns = 0;
        for (std::size_t i = 0; i < rows->size(); ++i) {
            std::size_t const before = step.kernel.size();
            if (!from.numbers("kernelMatrix", (*rows)[i], step.kernel))
                return false;
            std::size_t const here = step.kernel.size() - before;
            if (i > 0 && here != columns)
                return from.wrong("kernelMatrix");
            columns = here;
        }
        if (rows->empty() || (columns == 0 && rows->size() > 1) || columns > 64 || rows->size() > 64)
            return from.wrong("kernelMatrix");
        step.columns = static_cast<int>(columns);
        step.rows = columns == 0 ? 0 : static_cast<int>(rows->size());
        float sum = 0;
        for (float const weight : step.kernel)
            sum += weight;
        step.divisor = sum != 0 ? sum : 1;
        double target_x = step.columns / 2;
        double target_y = step.rows / 2;
        static constexpr std::string_view edges[] = { "none", "duplicate", "wrap" };
        std::size_t edge = 1;
        if (!from.real("divisor", step.divisor) || !from.real("bias", step.bias) || !from.number("targetX", target_x, 0) || !from.number("targetY", target_y, 0)
            || !from.word("edgeMode", edges, edge))
            return false;
        step.edge = static_cast<Step::Edge>(edge);
        step.target_x = static_cast<int>(std::min(target_x, 64.0));
        step.target_y = static_cast<int>(std::min(target_y, 64.0));
        js::Value preserve;
        if (!from.member("preserveAlpha", preserve, there))
            return false;
        step.preserve_alpha = there && js::Interpreter::to_boolean(preserve);
    } else if (*name == "turbulence") {
        step.kind = Step::Kind::Turbulence;
        step.inputs.clear();
        double octaves = 1;
        double seed = 0;
        static constexpr std::string_view kinds[] = { "turbulence", "fractalNoise" };
        static constexpr std::string_view stitches[] = { "noStitch", "stitch" };
        std::size_t kind = 0;
        std::size_t stitch = 0;
        if (!from.pair("baseFrequency", step.frequency_x, step.frequency_y, false, 0) || !from.number("numOctaves", octaves, 0) || !from.number("seed", seed)
            || !from.word("stitchTiles", stitches, stitch) || !from.word("type", kinds, kind))
            return false;
        step.octaves = static_cast<int>(std::min(octaves, 16.0));
        step.seed = std::lround(std::clamp(seed, -2.0e9, 2.0e9));
        step.linear = true; // the noise is a linear light's, as an SVG filter's is
        step.stitch = stitch == 1;
        step.fractal = kind == 1;
    } else {
        return true;
    }
    graph.push_back(std::move(step));
    return true;
}

// One primitive, or a sequence of them, each drawing on the one before.
bool read_primitives(Realm::Internals& in, dom::Element const* element, js::Value const& value, paint::FilterGraph& graph)
{
    if (!js::Interpreter::is_array(value))
        return read_primitive(in, element, value, graph);
    std::optional<std::vector<js::Value>> const list = in.interpreter.iterable_to_list(value);
    if (!list)
        return false;
    for (js::Value const& one : *list) {
        in.interpreter.root(one);
        if (!read_primitive(in, element, one, graph))
            return false;
    }
    return true;
}

// A filter written as text, as the steps it is drawn by. The boxes of an
// SVG filter it refers to are fractions of the canvas.
std::optional<paint::FilterGraph> written_filter(Realm::Internals& in, ContextObject& context, std::string const& text)
{
    dom::Element* const element = canvas_element(*context.owner);
    Color const current = parse_canvas_color(in, "currentcolor", element).value_or(Color { 0, 0, 0, 255 });
    std::optional<css::FilterList> const list = css::parse_filter_text(text, context.state.font.size, current);
    if (!list)
        return paint::FilterGraph {};
    Surface const& surface = surface_of(*context.owner);
    svg::FilterPlace place;
    place.viewport_width = static_cast<float>(surface.width);
    place.viewport_height = static_cast<float>(surface.height);
    place.bounds = svg::Box { 0, 0, place.viewport_width, place.viewport_height };
    svg::StyleOf const styles = [&in](dom::Element const& of) -> css::ComputedStyle const* {
        return in.hooks.computed_style ? in.hooks.computed_style(of) : nullptr;
    };
    return svg::filter_graph(*list, current, place, element && &element->root() == in.document ? in.document : nullptr, styles);
}

// The state's filter as steps, when the attribute holds text: worked out
// again for each shape, as its lengths follow the font and what it refers
// to may have changed.
void settle_filter(Realm::Internals& in, ContextObject& context)
{
    ContextState& state = context.state;
    if (!state.filter_object.is_undefined())
        return;
    state.draw.filter = nullptr;
    if (state.filter == "none")
        return;
    std::optional<paint::FilterGraph> graph = written_filter(in, context, state.filter);
    if (graph && !graph->empty())
        state.draw.filter = std::make_shared<paint::FilterGraph const>(std::move(*graph));
}

// beginLayer's filter: text, one primitive or a sequence of them.
bool layer_filter(Realm::Internals& in, ContextObject& context, js::Value const& value, paint::FilterGraph& graph)
{
    if (value.is_nullish())
        return true;
    if (auto const* const object = object_as<CanvasFilterObject>(value)) {
        graph = *object->graph;
        return true;
    }
    if (value.is_object())
        return read_primitives(in, canvas_element(*context.owner), value, graph);
    std::optional<std::string> const text = in.to_utf8(value);
    if (!text)
        return false;
    if (std::optional<paint::FilterGraph> made = written_filter(in, context, *text))
        graph = std::move(*made);
    return true;
}

// What the context draws on: the innermost open layer, else the canvas.
Surface& target_of(ContextObject& context)
{
    Surface& base = surface_of(*context.owner);
    return context.layers.empty() ? base : context.layers.back().surface;
}

// The same for a shape about to be drawn, the state's filter made ready.
Surface& drawing_on(Realm::Internals& in, ContextObject& context)
{
    settle_filter(in, context);
    return target_of(context);
}

// What was drawn shows, unless it is in a layer that is still open.
void drawn_on(Realm::Internals& in, ContextObject& context)
{
    if (context.layers.empty())
        touched(in, *context.owner);
}

void paint(Realm::Internals& in, ContextObject& context, svg::Mask const& coverage, canvas::Style const& style)
{
    Surface& surface = target_of(context);
    // A pattern's picture in another space than the surface's (a canvas
    // of the other kind, a wide picture) is taken to it.
    bool const pattern_elsewhere = style.pattern && style.pattern->image
        && (style.pattern->image->space != surface.space || (surface.space == PixelSpace::DisplayP3 && style.pattern->image->wide));
    if (surface.space == PixelSpace::Srgb && !pattern_elsewhere && !style.wide && !context.state.shadow_wide) {
        canvas::paint_mask(surface, coverage, style, context.state.draw);
    } else {
        // The style's colors are sRGB's: taken to the surface's space.
        canvas::Style converted = style;
        converted.color = color_in(surface.space, style.color, style.wide, style.wide_rgb);
        if (style.gradient && surface.space != PixelSpace::Srgb) {
            auto gradient = std::make_shared<canvas::Gradient>(*style.gradient);
            for (canvas::ColorStop& stop : gradient->drawn)
                stop.color = color_in(surface.space, stop.color);
            converted.gradient = std::move(gradient);
        }
        if (pattern_elsewhere) {
            auto pattern = std::make_shared<canvas::Pattern>(*style.pattern);
            pattern->image = in_space_of(surface, style.pattern->image);
            converted.pattern = std::move(pattern);
        }
        canvas::paint_mask(surface, coverage, converted, draw_state_in(surface.space, context.state));
    }
    drawn_on(in, context);
}

// The style's picture, if it has one, taints the canvas when it is of
// another origin (HTML section4.12.5.1.21).
void note_style_origin(ContextObject& context, js::Value const& object)
{
    if (auto* pattern = object_as<PatternObject>(object); pattern && !pattern->origin_clean)
        context.owner->origin_clean = false;
}

// fill()'s, stroke()'s and clip()'s arguments: an optional Path2D first.
struct PathArgument {
    svg::Path const* path = nullptr; // device space
    svg::Path transformed;
    std::size_t next = 0; // the argument after it
};

PathArgument path_argument(ContextObject& context, Args args)
{
    PathArgument out;
    if (auto* given = object_as<Path2DObject>(js::argument(args, 0))) {
        out.transformed = given->path.path.transformed(context.state.draw.transform.to_matrix());
        out.path = &out.transformed;
        out.next = 1;
    } else {
        out.path = &context.path.path;
    }
    return out;
}

bool is_path_object(js::Value const& value) { return object_as<Path2DObject>(value) != nullptr; }

// --- ImageData -----------------------------------------------------------------------

std::optional<ImageDataObject*> new_image_data(Realm::Internals& in, int width, int height, js::Value data = js::Value::undefined())
{
    js::Interpreter& interp = in.interpreter;
    js::Interpreter::Roots const roots(interp);
    if (data.is_undefined()) {
        if (static_cast<double>(width) * static_cast<double>(height) > static_cast<double>(max_canvas_pixels)) {
            interp.throw_range_error("The ImageData is too large.");
            return std::nullopt;
        }
        std::size_t const bytes = static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4u;
        std::optional<js::TypedArrayObject*> const array = js::new_typed_array(interp, js::ElementType::Uint8Clamped, static_cast<double>(bytes));
        if (!array)
            return std::nullopt;
        data = js::Value::object(*array);
    }
    interp.root(data);
    auto* image = interp.heap().allocate<ImageDataObject>(in.prototype("ImageData"));
    image->width = width;
    image->height = height;
    image->data = data;
    return image;
}

std::uint8_t* image_data_bytes(ImageDataObject const& image, std::size_t& length)
{
    length = 0;
    auto* array = object_as<js::TypedArrayObject>(image.data);
    if (!array || array->is_out_of_bounds())
        return nullptr;
    length = array->byte_length();
    return array->buffer()->data() + array->byte_offset();
}

// A PredefinedColorSpace by its name.
std::optional<PixelSpace> pixel_space_named(std::string_view name)
{
    if (name == "srgb")
        return PixelSpace::Srgb;
    if (name == "display-p3")
        return PixelSpace::DisplayP3;
    return std::nullopt;
}

std::string_view pixel_space_name(PixelSpace space)
{
    return space == PixelSpace::DisplayP3 ? "display-p3" : "srgb";
}

// ImageDataSettings: its colorSpace, which must be srgb or display-p3; the
// inner value is empty when the dictionary names none. Nothing on a throw.
std::optional<std::optional<PixelSpace>> read_image_data_settings(Realm::Internals& in, js::Value const& settings)
{
    std::optional<PixelSpace> named;
    if (settings.is_undefined() || settings.is_null())
        return named;
    if (!settings.is_object()) {
        in.interpreter.throw_type_error("The settings are not a dictionary.");
        return std::nullopt;
    }
    js::Interpreter& interp = in.interpreter;
    std::optional<js::Value> const space = interp.get(*settings.as_object(), interp.key("colorSpace"));
    if (!space)
        return std::nullopt;
    if (!space->is_undefined()) {
        std::optional<std::string> const text = in.to_utf8(*space);
        if (!text)
            return std::nullopt;
        named = pixel_space_named(*text);
        if (!named) {
            interp.throw_type_error("The provided value '" + *text + "' is not a valid enum value of type PredefinedColorSpace.");
            return std::nullopt;
        }
    }
    return named;
}

// --- Text ---------------------------------------------------------------------------

std::optional<std::u32string> text_argument(Realm::Internals& in, js::Value const& value)
{
    std::optional<std::string> const utf8 = in.to_utf8(value);
    if (!utf8)
        return std::nullopt;
    std::u32string text = decode_utf8(*utf8);
    // The text preparation algorithm (HTML section4.12.5.1.4): white space
    // becomes a space.
    for (char32_t& c : text) {
        if (c == U'\t' || c == U'\n' || c == U'\f' || c == U'\r')
            c = U' ';
    }
    return text;
}

// A CSS <length> as letterSpacing and wordSpacing take one, in px; em
// against the context's font.
struct Spacing {
    float px = 0;
    std::string text; // as the attribute serializes it
};

std::optional<Spacing> spacing_length(std::string_view text, float font_size)
{
    std::string const lower = ascii_lower(text);
    std::size_t end = 0;
    double value = 0;
    if (lower.empty() || !(std::isdigit(static_cast<unsigned char>(lower[0])) || lower[0] == '-' || lower[0] == '+' || lower[0] == '.'))
        return std::nullopt;
    try {
        value = std::stod(lower, &end);
    } catch (...) {
        return std::nullopt;
    }
    if (!std::isfinite(value))
        return std::nullopt;
    std::string const unit = lower.substr(end);
    double const em = static_cast<double>(font_size);
    struct Unit {
        std::string_view name;
        double px;
    };
    Unit const units[] = { { "px", 1 }, { "em", em }, { "rem", 16 }, { "ex", em / 2 }, { "ch", em / 2 }, { "ic", em }, { "pt", 4.0 / 3.0 },
        { "pc", 16 }, { "in", 96 }, { "cm", 96 / 2.54 }, { "mm", 96 / 25.4 }, { "q", 96 / 101.6 } };
    for (Unit const& u : units) {
        if (unit == u.name)
            return Spacing { static_cast<float>(value * u.px), number_text(value) + std::string(u.name) };
    }
    if (unit.empty() && value == 0)
        return Spacing { 0, "0px" };
    return std::nullopt;
}

bool is_generic_family(std::string_view family)
{
    std::string const lower = ascii_lower(family);
    for (std::string_view const generic : { "serif", "sans-serif", "monospace", "cursive", "fantasy", "system-ui", "math",
             "emoji", "fangsong", "ui-serif", "ui-sans-serif", "ui-monospace", "ui-rounded" }) {
        if (lower == generic)
            return true;
    }
    return false;
}

std::string font_serialization(css::FontShorthandValue const& font)
{
    std::string out;
    if (font.oblique)
        out += "oblique ";
    else if (font.italic)
        out += "italic ";
    if (font.small_caps)
        out += "small-caps ";
    if (font.weight != 400)
        out += (font.weight == 700 ? std::string("bold") : std::to_string(font.weight)) + " ";
    out += number_text(static_cast<double>(font.size)) + "px";
    for (std::size_t i = 0; i < font.families.size(); ++i) {
        std::string const& family = font.families[i];
        out += i == 0 ? " " : ", ";
        // A generic family is its keyword, lowercased; any other name is
        // written as it was unless something in it needs a string.
        if (is_generic_family(family)) {
            out += ascii_lower(family);
            continue;
        }
        bool plain = !family.empty() && !(family[0] >= '0' && family[0] <= '9');
        for (char const ch : family) {
            auto const u = static_cast<unsigned char>(ch);
            if (!(std::isalnum(u) || ch == '-' || ch == '_' || ch == ' ' || u >= 0x80))
                plain = false;
        }
        if (plain) {
            out += family;
            continue;
        }
        out += '"';
        for (char const ch : family) {
            if (ch == '"' || ch == '\\')
                out += '\\';
            out += ch;
        }
        out += '"';
    }
    return out;
}

// Text is shaped with the page's own fonts, through the host, which also
// keeps other pages' layouts out of the process's font manager meanwhile.
void with_page_fonts(Realm::Internals& in, std::function<void()> const& use)
{
    if (in.hooks.with_fonts)
        in.hooks.with_fonts(use);
    else
        use();
}

bool resolved_rtl(Realm::Internals& in, ContextObject& context)
{
    if (context.state.direction == "rtl")
        return true;
    if (context.state.direction == "ltr")
        return false;
    dom::Element* element = canvas_element(*context.owner);
    if (element && in.hooks.computed_style && &element->root() == in.document) {
        if (css::ComputedStyle const* style = in.hooks.computed_style(*element))
            return style->direction == css::Direction::Rtl;
    }
    return element && dom::directionality(*element) == dom::Directionality::Rtl;
}

constexpr std::pair<std::string_view, canvas::TextLayout::Align> align_names[] = {
    { "start", canvas::TextLayout::Align::Start },
    { "end", canvas::TextLayout::Align::End },
    { "left", canvas::TextLayout::Align::Left },
    { "right", canvas::TextLayout::Align::Right },
    { "center", canvas::TextLayout::Align::Center },
};
constexpr std::pair<std::string_view, canvas::TextLayout::Baseline> baseline_names[] = {
    { "top", canvas::TextLayout::Baseline::Top },
    { "hanging", canvas::TextLayout::Baseline::Hanging },
    { "middle", canvas::TextLayout::Baseline::Middle },
    { "alphabetic", canvas::TextLayout::Baseline::Alphabetic },
    { "ideographic", canvas::TextLayout::Baseline::Ideographic },
    { "bottom", canvas::TextLayout::Baseline::Bottom },
};

template<typename Names, typename Value>
std::string_view name_among(Names const& names, Value value)
{
    for (auto const& [name, one] : names) {
        if (one == value)
            return name;
    }
    return {};
}

// The state's text styles as a run is laid out in them now.
canvas::TextLayout layout_of_state(Realm::Internals& in, ContextObject& context)
{
    canvas::TextLayout layout = context.state.text;
    layout.rtl = resolved_rtl(in, context);
    layout.language = context.state.lang;
    if (layout.language == "inherit") {
        layout.language.clear();
        dom::Element* const element = canvas_element(*context.owner);
        // The nearest lang around it; a canvas in no tree has the document's.
        dom::Node const* node = element ? static_cast<dom::Node const*>(element) : in.document ? document_element(*in.document) : nullptr;
        for (; node; node = node->parent_or_host()) {
            dom::Attr const* const lang = node->is_element() ? static_cast<dom::Element const&>(*node).find_attribute("lang") : nullptr;
            if (lang) {
                layout.language = lang->value;
                break;
            }
        }
    }
    return layout;
}

// A member of an options dictionary: its value, or undefined for one that
// is not there. False with an exception pending.
bool option_of(js::Interpreter& interp, js::Value const& options, std::string_view name, js::Value& value)
{
    if (!options.is_object())
        return true;
    std::optional<js::Value> const got = interp.get(*options.as_object(), interp.key(name));
    if (!got)
        return false;
    value = *got;
    interp.root(value);
    return true;
}

// An option that is one of a few words; a TypeError for any other.
template<typename Names, typename Value>
bool word_option(Realm::Internals& in, js::Value const& options, std::string_view name, Names const& names, Value& value)
{
    js::Value given;
    if (!option_of(in.interpreter, options, name, given))
        return false;
    if (given.is_undefined())
        return true;
    std::optional<std::string> const text = in.to_utf8(given);
    if (!text)
        return false;
    for (auto const& [word, one] : names) {
        if (word == *text) {
            value = one;
            return true;
        }
    }
    in.interpreter.throw_type_error("The provided value '" + *text + "' is not a valid '" + std::string(name) + "'.");
    return false;
}

bool number_option(Realm::Internals& in, js::Value const& options, std::string_view name, double& value)
{
    js::Value given;
    if (!option_of(in.interpreter, options, name, given))
        return false;
    if (given.is_undefined())
        return true;
    std::optional<double> const number = in.interpreter.to_number(given);
    if (!number)
        return false;
    if (!std::isfinite(*number)) {
        in.interpreter.throw_type_error("The provided double value is non-finite.");
        return false;
    }
    value = *number;
    return true;
}

// How far right of a piece's left edge the point an alignment names is.
double aligned_at(canvas::TextLayout::Align align, bool rtl, double width)
{
    using Align = canvas::TextLayout::Align;
    if (align == Align::Center)
        return width / 2;
    return align == Align::Right || align == (rtl ? Align::Start : Align::End) ? width : 0;
}

// The two code unit indexes of a TextMetrics method, as characters of its
// text: whole numbers no less than zero (a TypeError else) and within the
// text (an IndexSizeError else), the start short of its end when `inside`.
std::optional<canvas::TextRange> text_range(Realm::Internals& in, MeasuredText const& text, js::Value const& start, js::Value const& end, bool inside)
{
    std::size_t units[2] = {};
    std::size_t i = 0;
    for (js::Value const& value : { start, end }) {
        std::optional<double> const number = in.interpreter.to_number(value);
        if (!number)
            return std::nullopt;
        if (!std::isfinite(*number) || std::trunc(*number) < 0 || *number > 4294967295.0) {
            in.interpreter.throw_type_error("The index is outside the range of an unsigned long.");
            return std::nullopt;
        }
        units[i++] = static_cast<std::size_t>(*number);
    }
    std::size_t const length = text.units();
    if (units[0] > length || units[1] > length || (inside && units[0] == length)) {
        in.throw_dom_exception("IndexSizeError", "The index is not in the text.");
        return std::nullopt;
    }
    canvas::TextRange range { text.character_at(units[0]), text.character_at(units[1]) };
    // An end inside a character takes that character in.
    if (units[1] > units[0] && text.unit_of(range.to) < units[1])
        ++range.to;
    return range;
}

Native draw_text_cluster(Realm::Internals& in, ContextObject& context, Args args, bool stroke, std::string_view method)
{
    js::Interpreter& interp = in.interpreter;
    if (args.size() < 3)
        return not_enough(interp, method, "CanvasRenderingContext2D", 3, args.size());
    auto const* const cluster = object_as<TextClusterObject>(args[0]);
    if (!cluster)
        return interp.throw_type_error("Failed to execute '" + std::string(method) + "': parameter 1 is not of type 'TextCluster'.");
    std::optional<std::vector<double>> const xy = numbers_of(interp, args, 1, 2);
    if (!xy)
        return std::nullopt;
    js::Value const options = js::argument(args, 3);
    if (!options.is_nullish() && !options.is_object())
        return interp.throw_type_error("Failed to execute '" + std::string(method) + "': The provided value is not of type 'TextClusterOptions'.");
    canvas::TextLayout::Align align = cluster->align;
    canvas::TextLayout::Baseline baseline = cluster->baseline;
    double x = cluster->x;
    double y = cluster->y;
    if (!word_option(in, options, "align", align_names, align) || !word_option(in, options, "baseline", baseline_names, baseline)
        || !number_option(in, options, "x", x) || !number_option(in, options, "y", y))
        return std::nullopt;
    if (!all_finite(*xy))
        return js::Value::undefined();
    MeasuredText const& text = *cluster->text;
    Surface& surface = drawing_on(in, context);
    std::optional<double> const pen = stroke ? std::optional<double>(context.state.pen.width) : std::nullopt;
    svg::Mask coverage;
    with_page_fonts(in, [&] {
        // The whole text put where this piece of it lands on its point.
        double const across = x - aligned_at(align, text.layout.rtl, cluster->right - cluster->left) - cluster->left;
        double const down = y + canvas::baseline_above_alphabetic(text.font, baseline) - canvas::baseline_above_alphabetic(text.font, text.layout.baseline);
        coverage = canvas::text_coverage(surface, text.text, text.font, text.layout, (*xy)[0] + across, (*xy)[1] + down, std::nullopt,
            context.state.draw.transform, pen, &context.state.draw, cluster->part);
    });
    paint(in, context, coverage, stroke ? context.state.stroke : context.state.fill);
    note_style_origin(context, stroke ? context.state.stroke_object : context.state.fill_object);
    return js::Value::undefined();
}

Native draw_text(Realm::Internals& in, ContextObject& context, Args args, bool stroke, std::string_view method)
{
    js::Interpreter& interp = in.interpreter;
    if (args.size() < 3)
        return not_enough(interp, method, "CanvasRenderingContext2D", 3, args.size());
    std::optional<std::u32string> const text = text_argument(in, args[0]);
    if (!text)
        return std::nullopt;
    std::optional<std::vector<double>> const xy = numbers_of(interp, args, 1, 2);
    if (!xy)
        return std::nullopt;
    std::optional<double> max_width;
    if (args.size() > 3 && !args[3].is_undefined()) {
        std::optional<double> const given = interp.to_number(args[3]);
        if (!given)
            return std::nullopt;
        max_width = *given;
    }
    if (!all_finite(*xy) || (max_width && !std::isfinite(*max_width)))
        return js::Value::undefined();
    canvas::TextLayout const layout = layout_of_state(in, context);
    Surface& surface = drawing_on(in, context);
    std::optional<double> const pen = stroke ? std::optional<double>(context.state.pen.width) : std::nullopt;
    svg::Mask coverage;
    with_page_fonts(in, [&] {
        coverage = canvas::text_coverage(surface, *text, context.state.font, layout, (*xy)[0], (*xy)[1], max_width,
            context.state.draw.transform, pen, &context.state.draw);
    });
    paint(in, context, coverage, stroke ? context.state.stroke : context.state.fill);
    note_style_origin(context, stroke ? context.state.stroke_object : context.state.fill_object);
    return js::Value::undefined();
}

// --- Encoding ------------------------------------------------------------------------

// The kind of file a canvas is written as: a JPEG where one is asked for,
// and a PNG for every other name, as the specification has it for a kind an
// engine does not write.
struct CanvasFormat {
    bool jpeg = false;
    int quality = 92;

    char const* type() const { return jpeg ? "image/jpeg" : "image/png"; }
};
std::optional<CanvasFormat> canvas_format(Realm::Internals& in, js::Value const& type, js::Value const& quality)
{
    CanvasFormat format;
    if (!type.is_undefined()) {
        std::optional<std::string> const name = in.to_utf8(type);
        if (!name)
            return std::nullopt;
        format.jpeg = ascii_ci_equals(*name, "image/jpeg");
    }
    if (quality.is_number() && quality.as_number() >= 0 && quality.as_number() <= 1)
        format.quality = static_cast<int>(std::lround(quality.as_number() * 100));
    return format;
}

// Empty for a picture the format has no room for.
std::vector<std::uint8_t> encode_canvas(Bitmap const& picture, CanvasFormat const& format)
{
    return format.jpeg ? encode_jpeg(picture, format.quality) : encode_png(picture);
}

// --- Styles --------------------------------------------------------------------------

Native style_value(Realm::Internals& in, canvas::Style const& style, js::Value const& object)
{
    if (!object.is_undefined())
        return object;
    return in.string(serialize_color(style.color));
}

Native set_style(Realm::Internals& in, ContextObject& context, js::Value const& value, bool fill)
{
    canvas::Style& style = fill ? context.state.fill : context.state.stroke;
    js::Value& object = fill ? context.state.fill_object : context.state.stroke_object;
    if (auto* gradient = object_as<GradientObject>(value)) {
        style = canvas::Style {};
        style.gradient = gradient->gradient;
        object = value;
        return js::Value::undefined();
    }
    if (auto* pattern = object_as<PatternObject>(value)) {
        style = canvas::Style {};
        style.pattern = pattern->pattern;
        object = value;
        return js::Value::undefined();
    }
    std::optional<std::string> const text = color_input_text(in, value);
    if (!text)
        return std::nullopt;
    std::optional<CanvasColor> const color = parse_style_color(in, *text, canvas_element(*context.owner));
    if (!color)
        return js::Value::undefined();
    style = canvas::Style {};
    style.color = color->color;
    // A color sRGB cannot hold keeps its components as written, for a
    // canvas whose bitmap can.
    css::ColorF const& exact = color->exact;
    if (exact.r < 0 || exact.r > 1 || exact.g < 0 || exact.g > 1 || exact.b < 0 || exact.b > 1) {
        style.wide = true;
        style.wide_rgb[0] = static_cast<float>(exact.r);
        style.wide_rgb[1] = static_cast<float>(exact.g);
        style.wide_rgb[2] = static_cast<float>(exact.b);
    }
    object = color->text.empty() ? js::Value::undefined() : in.string(color->text);
    return js::Value::undefined();
}

// --- The installer's parts -------------------------------------------------------------

void install_path_methods(Realm::Internals& in, js::Object& prototype, bool on_context)
{
    // The builder behind `this` and the transform its points go through.
    struct Target {
        canvas::PathBuilder* path;
        canvas::Transform transform;
    };
    auto const target_of = [on_context](js::Interpreter& interp, js::Value const& this_value) -> std::optional<Target> {
        if (on_context) {
            if (auto* context = object_as<ContextObject>(this_value))
                return Target { &context->path, context->state.draw.transform };
        } else if (auto* path = object_as<Path2DObject>(this_value)) {
            return Target { &path->path, canvas::Transform {} };
        }
        return interp.throw_type_error("Illegal invocation");
    };
    std::string const interface = on_context ? "CanvasRenderingContext2D" : "Path2D";
    auto const method = [&](std::string_view name, std::size_t required,
                            std::function<Native(Realm::Internals&, Target&, std::vector<double> const&, Args)> body) {
        std::string const method_name(name);
        define_operation(in.interpreter, prototype, name, static_cast<int>(required),
            [target_of, required, body, method_name, interface](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                std::optional<Target> target = target_of(interp, this_value);
                if (!target)
                    return std::nullopt;
                if (args.size() < required)
                    return not_enough(interp, method_name, interface, required, args.size());
                std::optional<std::vector<double>> const values = numbers_of(interp, args, 0, required);
                if (!values)
                    return std::nullopt;
                return body(internals_of(interp), *target, *values, args);
            });
    };
    method("closePath", 0, [](Realm::Internals&, Target& t, std::vector<double> const&, Args) -> Native {
        t.path->close();
        return js::Value::undefined();
    });
    method("moveTo", 2, [](Realm::Internals&, Target& t, std::vector<double> const& v, Args) -> Native {
        if (all_finite(v))
            t.path->move_to(t.transform, v[0], v[1]);
        return js::Value::undefined();
    });
    method("lineTo", 2, [](Realm::Internals&, Target& t, std::vector<double> const& v, Args) -> Native {
        if (all_finite(v))
            t.path->line_to(t.transform, v[0], v[1]);
        return js::Value::undefined();
    });
    method("quadraticCurveTo", 4, [](Realm::Internals&, Target& t, std::vector<double> const& v, Args) -> Native {
        if (all_finite(v))
            t.path->quadratic_to(t.transform, v[0], v[1], v[2], v[3]);
        return js::Value::undefined();
    });
    method("bezierCurveTo", 6, [](Realm::Internals&, Target& t, std::vector<double> const& v, Args) -> Native {
        if (all_finite(v))
            t.path->bezier_to(t.transform, v[0], v[1], v[2], v[3], v[4], v[5]);
        return js::Value::undefined();
    });
    method("arcTo", 5, [](Realm::Internals& internals, Target& t, std::vector<double> const& v, Args) -> Native {
        if (!all_finite(v))
            return js::Value::undefined();
        if (v[4] < 0)
            return internals.throw_dom_exception("IndexSizeError", "The radius provided is negative.");
        t.path->arc_to(t.transform, v[0], v[1], v[2], v[3], v[4]);
        return js::Value::undefined();
    });
    method("rect", 4, [](Realm::Internals&, Target& t, std::vector<double> const& v, Args) -> Native {
        if (all_finite(v))
            t.path->rect(t.transform, v[0], v[1], v[2], v[3]);
        return js::Value::undefined();
    });
    method("arc", 5, [](Realm::Internals& internals, Target& t, std::vector<double> const& v, Args args) -> Native {
        bool const anticlockwise = js::Interpreter::to_boolean(js::argument(args, 5));
        if (!all_finite(v))
            return js::Value::undefined();
        if (v[2] < 0)
            return internals.throw_dom_exception("IndexSizeError", "The radius provided is negative.");
        t.path->ellipse(t.transform, v[0], v[1], v[2], v[2], 0, v[3], v[4], anticlockwise);
        return js::Value::undefined();
    });
    method("ellipse", 7, [](Realm::Internals& internals, Target& t, std::vector<double> const& v, Args args) -> Native {
        bool const anticlockwise = js::Interpreter::to_boolean(js::argument(args, 7));
        if (!all_finite(v))
            return js::Value::undefined();
        if (v[2] < 0 || v[3] < 0)
            return internals.throw_dom_exception("IndexSizeError", "The radius provided is negative.");
        t.path->ellipse(t.transform, v[0], v[1], v[2], v[3], v[4], v[5], v[6], anticlockwise);
        return js::Value::undefined();
    });
    method("roundRect", 4, [](Realm::Internals& internals, Target& t, std::vector<double> const& v, Args args) -> Native {
        js::Interpreter& interp = internals.interpreter;
        // The radii: a number, a DOMPointInit, or a sequence of one to four
        // of them (HTML section4.12.5.1.14).
        js::Value const given = js::argument(args, 4);
        std::vector<js::Value> list;
        bool finite = true;
        if (given.is_undefined()) {
            list.push_back(js::Value::number(0));
        } else if (given.is_object() && !given.as_object()->is_callable()) {
            std::optional<js::Value> const iterator = interp.get(given, js::PropertyKey::symbol(interp.atoms().symbol_iterator));
            if (!iterator)
                return std::nullopt;
            if (iterator->is_undefined() || iterator->is_null()) {
                list.push_back(given);
            } else {
                std::optional<std::vector<js::Value>> items = interp.iterable_to_list(given);
                if (!items)
                    return std::nullopt;
                list = std::move(*items);
            }
        } else {
            list.push_back(given);
        }
        js::Interpreter::Roots const roots(interp);
        for (js::Value const& item : list)
            interp.root(item);
        if (list.empty() || list.size() > 4)
            return interp.throw_range_error("Failed to execute 'roundRect': " + std::to_string(list.size()) + " radii provided. Between one and four radii are necessary.");
        std::vector<svg::Point> radii;
        for (js::Value const& item : list) {
            double rx = 0;
            double ry = 0;
            if (item.is_object()) {
                std::optional<js::Value> const x = interp.get(*item.as_object(), interp.key("x"));
                if (!x)
                    return std::nullopt;
                std::optional<double> const nx = x->is_undefined() ? std::optional<double>(0) : interp.to_number(*x);
                if (!nx)
                    return std::nullopt;
                std::optional<js::Value> const y = interp.get(*item.as_object(), interp.key("y"));
                if (!y)
                    return std::nullopt;
                std::optional<double> const ny = y->is_undefined() ? std::optional<double>(0) : interp.to_number(*y);
                if (!ny)
                    return std::nullopt;
                rx = *nx;
                ry = *ny;
            } else {
                std::optional<double> const n = interp.to_number(item);
                if (!n)
                    return std::nullopt;
                rx = ry = *n;
            }
            if (!std::isfinite(rx) || !std::isfinite(ry)) {
                finite = false;
                continue;
            }
            if (rx < 0 || ry < 0)
                return interp.throw_range_error("Failed to execute 'roundRect': A radius provided is negative.");
            radii.push_back(svg::Point { static_cast<float>(rx), static_cast<float>(ry) });
        }
        if (!all_finite(v) || !finite)
            return js::Value::undefined();
        std::array<svg::Point, 4> corners;
        switch (radii.size()) {
        case 1:
            corners = { radii[0], radii[0], radii[0], radii[0] };
            break;
        case 2:
            corners = { radii[0], radii[1], radii[0], radii[1] };
            break;
        case 3:
            corners = { radii[0], radii[1], radii[2], radii[1] };
            break;
        default:
            corners = { radii[0], radii[1], radii[2], radii[3] };
            break;
        }
        t.path->round_rect(t.transform, v[0], v[1], v[2], v[3], corners);
        return js::Value::undefined();
    });
}

// The members of a 2D context: an element's, or an OffscreenCanvas's, which
// has no element to draw a focus ring for.
void install_context(Realm::Internals& in, bool offscreen)
{
    js::Object* proto = define_interface(in, offscreen ? "OffscreenCanvasRenderingContext2D" : "CanvasRenderingContext2D", nullptr);
    js::Object& context = *proto;

    context_attribute(in, context, "canvas", [](Realm::Internals&, ContextObject& c) -> Native {
        return canvas_of(*c.owner);
    });
    context_method(in, context, "getContextAttributes", 0, [](Realm::Internals& internals, ContextObject& c, Args) -> Native {
        js::Interpreter& interp = internals.interpreter;
        js::Object* object = interp.new_object(interp.intrinsics().object_prototype);
        js::Interpreter::Roots const roots(interp);
        interp.root(js::Value::object(object));
        interp.create_data_property(*object, interp.key("alpha"), js::Value::boolean(c.alpha));
        // Each string rooted before the key is made: making a key may
        // collect.
        char const* const space_name = c.owner->space == PixelSpace::DisplayP3 ? "display-p3" : "srgb";
        char const* const type_name = c.owner->float16 ? "float16" : "unorm8";
        for (auto const& [name, text] : { std::pair<char const*, char const*> { "colorSpace", space_name }, std::pair<char const*, char const*> { "colorType", type_name } }) {
            js::Value const value = internals.string(text);
            interp.root(value);
            interp.create_data_property(*object, interp.key(name), value);
        }
        interp.create_data_property(*object, interp.key("desynchronized"), js::Value::boolean(c.desynchronized));
        interp.create_data_property(*object, interp.key("willReadFrequently"), js::Value::boolean(c.will_read_frequently));
        return js::Value::object(object);
    });

    // --- State ---
    context_method(in, context, "save", 0, [](Realm::Internals&, ContextObject& c, Args) -> Native {
        if (c.stack.size() < 1024)
            c.stack.push_back(c.state);
        return js::Value::undefined();
    });
    context_method(in, context, "restore", 0, [](Realm::Internals& internals, ContextObject& c, Args) -> Native {
        if (!c.stack.empty()) {
            if (c.stack.back().opens_layer)
                return internals.throw_dom_exception("InvalidStateError", "Failed to execute 'restore' on 'CanvasRenderingContext2D': a layer was opened after the last save().");
            c.state = std::move(c.stack.back());
            c.stack.pop_back();
        }
        return js::Value::undefined();
    });

    // --- Layers ---
    context_method(in, context, "beginLayer", 0, [](Realm::Internals& internals, ContextObject& c, Args args) -> Native {
        js::Interpreter& interp = internals.interpreter;
        js::Value const options = js::argument(args, 0);
        paint::FilterGraph filter;
        if (options.is_object()) {
            std::optional<js::Value> const given = interp.get(*options.as_object(), interp.key("filter"));
            if (!given)
                return std::nullopt;
            interp.root(*given);
            if (!layer_filter(internals, c, *given, filter))
                return std::nullopt;
        } else if (!options.is_nullish()) {
            return interp.throw_type_error("Failed to execute 'beginLayer' on 'CanvasRenderingContext2D': The provided value is not of type 'BeginLayerOptions'.");
        }
        if (c.layers.size() >= 256)
            return internals.throw_dom_exception("InvalidStateError", "Failed to execute 'beginLayer' on 'CanvasRenderingContext2D': too many layers are open.");
        canvas::Transform const& t = c.state.draw.transform;
        OpenLayer layer;
        layer.dropped = !t.inverse();
        layer.filter = paint::transformed(std::move(filter), t.a, t.b, t.c, t.d);
        layer.surface = canvas::make_layer(drawing_on(internals, c), layer.filter, c.state.draw);
        c.stack.push_back(c.state);
        c.stack.back().opens_layer = true;
        c.layers.push_back(std::move(layer));
        // Inside, everything the layer is drawn by starts afresh.
        c.state.filter = "none";
        c.state.filter_object = js::Value::undefined();
        c.state.shadow_wide = false;
        canvas::DrawState& draw = c.state.draw;
        canvas::DrawState const plain;
        draw.global_alpha = plain.global_alpha;
        draw.composite = plain.composite;
        draw.shadow_offset_x = plain.shadow_offset_x;
        draw.shadow_offset_y = plain.shadow_offset_y;
        draw.shadow_blur = plain.shadow_blur;
        draw.shadow_color = plain.shadow_color;
        draw.clip = nullptr;
        draw.clip_rect = std::nullopt;
        draw.filter = nullptr;
        return js::Value::undefined();
    });
    context_method(in, context, "endLayer", 0, [](Realm::Internals& internals, ContextObject& c, Args) -> Native {
        if (c.layers.empty() || c.stack.empty() || !c.stack.back().opens_layer)
            return internals.throw_dom_exception("InvalidStateError", "Failed to execute 'endLayer' on 'CanvasRenderingContext2D': no layer was opened after the last save().");
        OpenLayer const layer = std::move(c.layers.back());
        c.layers.pop_back();
        c.state = std::move(c.stack.back());
        c.stack.pop_back();
        c.state.opens_layer = false;
        if (!layer.dropped) {
            Surface& under = drawing_on(internals, c);
            canvas::draw_layer(under, layer.surface, layer.filter, draw_state_in(under.space, c.state));
            drawn_on(internals, c);
        }
        return js::Value::undefined();
    });
    context_method(in, context, "reset", 0, [](Realm::Internals& internals, ContextObject& c, Args) -> Native {
        reset_context(c);
        Surface& surface = surface_of(*c.owner);
        std::fill(surface.pixels.begin(), surface.pixels.end(), 0);
        touched(internals, *c.owner);
        return js::Value::undefined();
    });
    context_method(in, context, "isContextLost", 0, [](Realm::Internals&, ContextObject&, Args) -> Native { return js::Value::boolean(false); });

    // --- Transforms ---
    auto const transform_step = [&](std::string_view name, std::size_t count,
                                    std::function<canvas::Transform(std::vector<double> const&)> make, bool replace) {
        std::string const method(name);
        context_method(in, context, name, static_cast<int>(count),
            [count, make, replace, method](Realm::Internals& internals, ContextObject& c, Args args) -> Native {
                if (args.size() < count)
                    return not_enough(internals.interpreter, method, "CanvasRenderingContext2D", count, args.size());
                std::optional<std::vector<double>> const v = numbers_of(internals.interpreter, args, 0, count);
                if (!v)
                    return std::nullopt;
                if (!all_finite(*v))
                    return js::Value::undefined();
                canvas::Transform const step = make(*v);
                c.state.draw.transform = replace ? step : c.state.draw.transform.multiply(step);
                return js::Value::undefined();
            });
    };
    transform_step("scale", 2, [](std::vector<double> const& v) { return canvas::Transform { v[0], 0, 0, v[1], 0, 0 }; }, false);
    transform_step("rotate", 1, [](std::vector<double> const& v) {
        canvas::SineCosine const turn = canvas::sine_cosine(v[0]);
        return canvas::Transform { turn.cosine, turn.sine, -turn.sine, turn.cosine, 0, 0 };
    }, false);
    transform_step("translate", 2, [](std::vector<double> const& v) { return canvas::Transform { 1, 0, 0, 1, v[0], v[1] }; }, false);
    transform_step("transform", 6, [](std::vector<double> const& v) { return canvas::Transform { v[0], v[1], v[2], v[3], v[4], v[5] }; }, false);
    context_method(in, context, "setTransform", 0, [](Realm::Internals& internals, ContextObject& c, Args args) -> Native {
        js::Interpreter& interp = internals.interpreter;
        if (args.size() >= 6) {
            std::optional<std::vector<double>> const v = numbers_of(interp, args, 0, 6);
            if (!v)
                return std::nullopt;
            if (all_finite(*v))
                c.state.draw.transform = canvas::Transform { (*v)[0], (*v)[1], (*v)[2], (*v)[3], (*v)[4], (*v)[5] };
            return js::Value::undefined();
        }
        if (args.size() > 1)
            return not_enough(interp, "setTransform", "CanvasRenderingContext2D", 6, args.size());
        js::Value const init = js::argument(args, 0);
        if (!init.is_undefined() && !init.is_null() && !init.is_object())
            return interp.throw_type_error("Failed to execute 'setTransform' on 'CanvasRenderingContext2D': The provided value is not of type 'DOMMatrix2DInit'.");
        std::optional<Matrix2D> const m = matrix_2d_from_init(internals, init);
        if (!m)
            return std::nullopt;
        canvas::Transform const t = transform_of(*m);
        if (t.is_finite())
            c.state.draw.transform = t;
        return js::Value::undefined();
    });
    context_method(in, context, "resetTransform", 0, [](Realm::Internals&, ContextObject& c, Args) -> Native {
        c.state.draw.transform = canvas::Transform {};
        return js::Value::undefined();
    });
    context_method(in, context, "getTransform", 0, [](Realm::Internals& internals, ContextObject& c, Args) -> Native {
        canvas::Transform const& t = c.state.draw.transform;
        return new_dom_matrix_2d(internals, Matrix2D { t.a, t.b, t.c, t.d, t.e, t.f });
    });

    // --- Compositing and smoothing ---
    context_attribute(
        in, context, "globalAlpha", [](Realm::Internals&, ContextObject& c) -> Native { return js::Value::number(c.state.draw.global_alpha); },
        [](Realm::Internals& internals, ContextObject& c, js::Value const& value) -> Native {
            std::optional<double> const number = internals.interpreter.to_number(value);
            if (!number)
                return std::nullopt;
            if (std::isfinite(*number) && *number >= 0 && *number <= 1)
                c.state.draw.global_alpha = *number;
            return js::Value::undefined();
        });
    context_attribute(
        in, context, "globalCompositeOperation",
        [](Realm::Internals& internals, ContextObject& c) -> Native { return internals.string(canvas::composite_name(c.state.draw.composite)); },
        [](Realm::Internals& internals, ContextObject& c, js::Value const& value) -> Native {
            std::optional<std::string> const text = internals.to_utf8(value);
            if (!text)
                return std::nullopt;
            if (std::optional<canvas::Composite> const op = canvas::composite_by_name(*text))
                c.state.draw.composite = *op;
            return js::Value::undefined();
        });
    context_attribute(
        in, context, "imageSmoothingEnabled", [](Realm::Internals&, ContextObject& c) -> Native { return js::Value::boolean(c.state.draw.smoothing); },
        [](Realm::Internals&, ContextObject& c, js::Value const& value) -> Native {
            c.state.draw.smoothing = js::Interpreter::to_boolean(value);
            return js::Value::undefined();
        });
    enum_attribute(in, context, "imageSmoothingQuality", { "low", "medium", "high" },
        [](ContextObject const& c) { return c.state.smoothing_quality; },
        [](ContextObject& c, std::string const& v) { c.state.smoothing_quality = v; });

    // --- Fill and stroke styles ---
    context_attribute(
        in, context, "fillStyle", [](Realm::Internals& internals, ContextObject& c) -> Native { return style_value(internals, c.state.fill, c.state.fill_object); },
        [](Realm::Internals& internals, ContextObject& c, js::Value const& value) -> Native { return set_style(internals, c, value, true); });
    context_attribute(
        in, context, "strokeStyle", [](Realm::Internals& internals, ContextObject& c) -> Native { return style_value(internals, c.state.stroke, c.state.stroke_object); },
        [](Realm::Internals& internals, ContextObject& c, js::Value const& value) -> Native { return set_style(internals, c, value, false); });
    auto const make_gradient = [](Realm::Internals& internals, canvas::Gradient gradient) -> Native {
        return js::Value::object(internals.interpreter.heap().allocate<GradientObject>(internals.prototype("CanvasGradient"),
            std::make_shared<canvas::Gradient>(std::move(gradient))));
    };
    auto const gradient_numbers = [](Realm::Internals& internals, Args args, std::size_t count, std::string const& method) -> std::optional<std::vector<double>> {
        js::Interpreter& interp = internals.interpreter;
        if (args.size() < count) {
            not_enough(interp, method, "CanvasRenderingContext2D", count, args.size());
            return std::nullopt;
        }
        std::optional<std::vector<double>> const v = numbers_of(interp, args, 0, count);
        if (!v)
            return std::nullopt;
        if (!all_finite(*v)) {
            interp.throw_type_error("Failed to execute '" + method + "' on 'CanvasRenderingContext2D': The provided double value is non-finite.");
            return std::nullopt;
        }
        return v;
    };
    context_method(in, context, "createLinearGradient", 4, [make_gradient, gradient_numbers](Realm::Internals& internals, ContextObject&, Args args) -> Native {
        std::optional<std::vector<double>> const v = gradient_numbers(internals, args, 4, "createLinearGradient");
        if (!v)
            return std::nullopt;
        canvas::Gradient g;
        g.kind = canvas::Gradient::Kind::Linear;
        g.x0 = (*v)[0];
        g.y0 = (*v)[1];
        g.x1 = (*v)[2];
        g.y1 = (*v)[3];
        return make_gradient(internals, std::move(g));
    });
    context_method(in, context, "createRadialGradient", 6, [make_gradient, gradient_numbers](Realm::Internals& internals, ContextObject&, Args args) -> Native {
        std::optional<std::vector<double>> const v = gradient_numbers(internals, args, 6, "createRadialGradient");
        if (!v)
            return std::nullopt;
        if ((*v)[2] < 0 || (*v)[5] < 0)
            return internals.throw_dom_exception("IndexSizeError", "The radius provided is negative.");
        canvas::Gradient g;
        g.kind = canvas::Gradient::Kind::Radial;
        g.x0 = (*v)[0];
        g.y0 = (*v)[1];
        g.r0 = (*v)[2];
        g.x1 = (*v)[3];
        g.y1 = (*v)[4];
        g.r1 = (*v)[5];
        return make_gradient(internals, std::move(g));
    });
    context_method(in, context, "createConicGradient", 3, [make_gradient, gradient_numbers](Realm::Internals& internals, ContextObject&, Args args) -> Native {
        std::optional<std::vector<double>> const v = gradient_numbers(internals, args, 3, "createConicGradient");
        if (!v)
            return std::nullopt;
        canvas::Gradient g;
        g.kind = canvas::Gradient::Kind::Conic;
        g.angle = (*v)[0];
        g.x0 = (*v)[1];
        g.y0 = (*v)[2];
        return make_gradient(internals, std::move(g));
    });
    context_method(in, context, "createPattern", 2, [](Realm::Internals& internals, ContextObject&, Args args) -> Native {
        js::Interpreter& interp = internals.interpreter;
        if (args.size() < 2)
            return not_enough(interp, "createPattern", "CanvasRenderingContext2D", 2, args.size());
        SourcePicture picture;
        if (!source_picture(internals, args[0], picture, "createPattern"))
            return std::nullopt;
        std::string repetition;
        if (!args[1].is_null()) {
            std::optional<std::string> const text = internals.to_utf8(args[1]);
            if (!text)
                return std::nullopt;
            repetition = *text;
        }
        auto pattern = std::make_shared<canvas::Pattern>();
        if (repetition.empty() || repetition == "repeat") {
        } else if (repetition == "repeat-x") {
            pattern->repeat_y = false;
        } else if (repetition == "repeat-y") {
            pattern->repeat_x = false;
        } else if (repetition == "no-repeat") {
            pattern->repeat_x = pattern->repeat_y = false;
        } else {
            return internals.throw_dom_exception("SyntaxError", "The provided repetition type is not one of 'repeat', 'repeat-x', 'repeat-y' and 'no-repeat'.");
        }
        if (!picture.usable)
            return js::Value::null();
        pattern->image = picture.surface;
        return js::Value::object(interp.heap().allocate<PatternObject>(internals.prototype("CanvasPattern"), std::move(pattern), picture.origin_clean));
    });

    // --- Shadows ---
    context_attribute(
        in, context, "shadowOffsetX", [](Realm::Internals&, ContextObject& c) -> Native { return js::Value::number(c.state.draw.shadow_offset_x); },
        [](Realm::Internals& internals, ContextObject& c, js::Value const& value) -> Native {
            std::optional<double> const number = internals.interpreter.to_number(value);
            if (!number)
                return std::nullopt;
            if (std::isfinite(*number))
                c.state.draw.shadow_offset_x = *number;
            return js::Value::undefined();
        });
    context_attribute(
        in, context, "shadowOffsetY", [](Realm::Internals&, ContextObject& c) -> Native { return js::Value::number(c.state.draw.shadow_offset_y); },
        [](Realm::Internals& internals, ContextObject& c, js::Value const& value) -> Native {
            std::optional<double> const number = internals.interpreter.to_number(value);
            if (!number)
                return std::nullopt;
            if (std::isfinite(*number))
                c.state.draw.shadow_offset_y = *number;
            return js::Value::undefined();
        });
    context_attribute(
        in, context, "shadowBlur", [](Realm::Internals&, ContextObject& c) -> Native { return js::Value::number(c.state.draw.shadow_blur); },
        [](Realm::Internals& internals, ContextObject& c, js::Value const& value) -> Native {
            std::optional<double> const number = internals.interpreter.to_number(value);
            if (!number)
                return std::nullopt;
            if (std::isfinite(*number) && *number >= 0)
                c.state.draw.shadow_blur = *number;
            return js::Value::undefined();
        });
    context_attribute(
        in, context, "shadowColor", [](Realm::Internals& internals, ContextObject& c) -> Native { return internals.string(serialize_color(c.state.draw.shadow_color)); },
        [](Realm::Internals& internals, ContextObject& c, js::Value const& value) -> Native {
            std::optional<std::string> const text = internals.to_utf8(value);
            if (!text)
                return std::nullopt;
            if (std::optional<Color> const color = parse_canvas_color(internals, *text, canvas_element(*c.owner))) {
                c.state.draw.shadow_color = *color;
                c.state.shadow_wide = false;
                if (std::optional<css::ColorF> const wide = css::parse_color_text_wide(*text)) {
                    if (wide->r < 0 || wide->r > 1 || wide->g < 0 || wide->g > 1 || wide->b < 0 || wide->b > 1) {
                        c.state.shadow_wide = true;
                        c.state.shadow_wide_rgb[0] = static_cast<float>(wide->r);
                        c.state.shadow_wide_rgb[1] = static_cast<float>(wide->g);
                        c.state.shadow_wide_rgb[2] = static_cast<float>(wide->b);
                    }
                }
            }
            return js::Value::undefined();
        });
    context_attribute(
        in, context, "filter", [](Realm::Internals& internals, ContextObject& c) -> Native {
            return c.state.filter_object.is_undefined() ? Native(internals.string(c.state.filter)) : Native(c.state.filter_object);
        },
        [](Realm::Internals& internals, ContextObject& c, js::Value const& value) -> Native {
            if (auto const* const object = object_as<CanvasFilterObject>(value)) {
                c.state.filter_object = value;
                c.state.filter = "none";
                c.state.draw.filter = object->graph;
                return js::Value::undefined();
            }
            std::optional<std::string> const text = internals.to_utf8(value);
            if (!text)
                return std::nullopt;
            // Kept as it was written; what is not a filter changes nothing.
            if (!css::parse_filter_text(*text, c.state.font.size, Color { 0, 0, 0, 255 }))
                return js::Value::undefined();
            c.state.filter = *text;
            c.state.filter_object = js::Value::undefined();
            return js::Value::undefined();
        });

    // --- Rectangles ---
    auto const rect_method = [&](std::string_view name, std::function<void(Realm::Internals&, ContextObject&, double, double, double, double)> body) {
        std::string const method(name);
        context_method(in, context, name, 4, [body, method](Realm::Internals& internals, ContextObject& c, Args args) -> Native {
            if (args.size() < 4)
                return not_enough(internals.interpreter, method, "CanvasRenderingContext2D", 4, args.size());
            std::optional<std::vector<double>> const v = numbers_of(internals.interpreter, args, 0, 4);
            if (!v)
                return std::nullopt;
            if (all_finite(*v))
                body(internals, c, (*v)[0], (*v)[1], (*v)[2], (*v)[3]);
            return js::Value::undefined();
        });
    };
    rect_method("clearRect", [](Realm::Internals& internals, ContextObject& c, double x, double y, double w, double h) {
        if (w == 0 || h == 0)
            return;
        canvas::clear_rect(target_of(c), x, y, w, h, c.state.draw);
        drawn_on(internals, c);
    });
    rect_method("fillRect", [](Realm::Internals& internals, ContextObject& c, double x, double y, double w, double h) {
        if (w == 0 || h == 0)
            return;
        canvas::PathBuilder rectangle;
        rectangle.rect(c.state.draw.transform, x, y, w, h);
        paint(internals, c, canvas::fill_coverage(drawing_on(internals, c), rectangle.path, svg::FillRule::NonZero, &c.state.draw), c.state.fill);
        note_style_origin(c, c.state.fill_object);
    });
    rect_method("strokeRect", [](Realm::Internals& internals, ContextObject& c, double x, double y, double w, double h) {
        if (w == 0 && h == 0)
            return;
        // One side zero is a closed rectangle all the same: a line traced
        // out and back, joined at both ends and never capped.
        canvas::PathBuilder rectangle;
        rectangle.rect(c.state.draw.transform, x, y, w, h);
        paint(internals, c, canvas::stroke_coverage(drawing_on(internals, c), rectangle.path, c.state.pen, c.state.draw), c.state.stroke);
        note_style_origin(c, c.state.stroke_object);
    });

    // --- Paths ---
    context_method(in, context, "beginPath", 0, [](Realm::Internals&, ContextObject& c, Args) -> Native {
        c.path = canvas::PathBuilder {};
        return js::Value::undefined();
    });
    context_method(in, context, "fill", 0, [](Realm::Internals& internals, ContextObject& c, Args args) -> Native {
        PathArgument const target = path_argument(c, args);
        std::optional<svg::FillRule> const rule = fill_rule_of(internals, js::argument(args, target.next));
        if (!rule)
            return std::nullopt;
        paint(internals, c, canvas::fill_coverage(drawing_on(internals, c), *target.path, *rule, &c.state.draw), c.state.fill);
        note_style_origin(c, c.state.fill_object);
        return js::Value::undefined();
    });
    context_method(in, context, "stroke", 0, [](Realm::Internals& internals, ContextObject& c, Args args) -> Native {
        PathArgument const target = path_argument(c, args);
        paint(internals, c, canvas::stroke_coverage(drawing_on(internals, c), *target.path, c.state.pen, c.state.draw), c.state.stroke);
        note_style_origin(c, c.state.stroke_object);
        return js::Value::undefined();
    });
    context_method(in, context, "clip", 0, [](Realm::Internals& internals, ContextObject& c, Args args) -> Native {
        PathArgument const target = path_argument(c, args);
        std::optional<svg::FillRule> const rule = fill_rule_of(internals, js::argument(args, target.next));
        if (!rule)
            return std::nullopt;
        canvas::narrow_clip(target_of(c), c.state.draw, *target.path, *rule);
        return js::Value::undefined();
    });
    context_method(in, context, "isPointInPath", 2, [](Realm::Internals& internals, ContextObject& c, Args args) -> Native {
        js::Interpreter& interp = internals.interpreter;
        bool const with_path = is_path_object(js::argument(args, 0));
        std::size_t const first = with_path ? 1 : 0;
        if (args.size() < first + 2)
            return not_enough(interp, "isPointInPath", "CanvasRenderingContext2D", first + 2, args.size());
        std::optional<std::vector<double>> const v = numbers_of(interp, args, first, 2);
        if (!v)
            return std::nullopt;
        std::optional<svg::FillRule> const rule = fill_rule_of(internals, js::argument(args, first + 2));
        if (!rule)
            return std::nullopt;
        if (!all_finite(*v) || !c.state.draw.transform.inverse())
            return js::Value::boolean(false);
        PathArgument const target = path_argument(c, args);
        return js::Value::boolean(canvas::point_in_path(*target.path, *rule, (*v)[0], (*v)[1]));
    });
    context_method(in, context, "isPointInStroke", 2, [](Realm::Internals& internals, ContextObject& c, Args args) -> Native {
        js::Interpreter& interp = internals.interpreter;
        bool const with_path = is_path_object(js::argument(args, 0));
        std::size_t const first = with_path ? 1 : 0;
        if (args.size() < first + 2)
            return not_enough(interp, "isPointInStroke", "CanvasRenderingContext2D", first + 2, args.size());
        std::optional<std::vector<double>> const v = numbers_of(interp, args, first, 2);
        if (!v)
            return std::nullopt;
        if (!all_finite(*v))
            return js::Value::boolean(false);
        PathArgument const target = path_argument(c, args);
        return js::Value::boolean(canvas::point_in_stroke(*target.path, c.state.pen, c.state.draw.transform, (*v)[0], (*v)[1]));
    });
    if (!offscreen) // (which has no element to ring)
        context_method(in, context, "drawFocusIfNeeded", 1, [](Realm::Internals& internals, ContextObject&, Args args) -> Native {
            js::Value const element = is_path_object(js::argument(args, 0)) ? js::argument(args, 1) : js::argument(args, 0);
            NodeWrapper* const wrapper = internals.wrapper_of(element);
            if (!wrapper || !wrapper->node().is_element())
                return internals.interpreter.throw_type_error("Failed to execute 'drawFocusIfNeeded': parameter is not of type 'Element'.");
            return js::Value::undefined();
        });
    install_path_methods(in, context, true);

    // --- Line styles ---
    context_attribute(
        in, context, "lineWidth", [](Realm::Internals&, ContextObject& c) -> Native { return js::Value::number(c.state.line_width); },
        [](Realm::Internals& internals, ContextObject& c, js::Value const& value) -> Native {
            std::optional<double> const number = internals.interpreter.to_number(value);
            if (!number)
                return std::nullopt;
            if (std::isfinite(*number) && *number > 0) {
                c.state.line_width = *number;
                c.state.pen.width = static_cast<float>(*number);
            }
            return js::Value::undefined();
        });
    context_attribute(
        in, context, "miterLimit", [](Realm::Internals&, ContextObject& c) -> Native { return js::Value::number(c.state.miter_limit); },
        [](Realm::Internals& internals, ContextObject& c, js::Value const& value) -> Native {
            std::optional<double> const number = internals.interpreter.to_number(value);
            if (!number)
                return std::nullopt;
            if (std::isfinite(*number) && *number > 0) {
                c.state.miter_limit = *number;
                c.state.pen.miter_limit = static_cast<float>(*number);
            }
            return js::Value::undefined();
        });
    context_attribute(
        in, context, "lineDashOffset", [](Realm::Internals&, ContextObject& c) -> Native { return js::Value::number(c.state.dash_offset); },
        [](Realm::Internals& internals, ContextObject& c, js::Value const& value) -> Native {
            std::optional<double> const number = internals.interpreter.to_number(value);
            if (!number)
                return std::nullopt;
            if (std::isfinite(*number)) {
                c.state.dash_offset = *number;
                c.state.pen.dash_offset = static_cast<float>(*number);
            }
            return js::Value::undefined();
        });
    enum_attribute(in, context, "lineCap", { "butt", "round", "square" },
        [](ContextObject const& c) -> std::string {
            switch (c.state.pen.cap) {
            case svg::LineCap::Round: return "round";
            case svg::LineCap::Square: return "square";
            case svg::LineCap::Butt: return "butt";
            }
            return "butt";
        },
        [](ContextObject& c, std::string const& v) { c.state.pen.cap = v == "round" ? svg::LineCap::Round : v == "square" ? svg::LineCap::Square : svg::LineCap::Butt; });
    enum_attribute(in, context, "lineJoin", { "round", "bevel", "miter" },
        [](ContextObject const& c) -> std::string {
            switch (c.state.pen.join) {
            case svg::LineJoin::Round: return "round";
            case svg::LineJoin::Bevel: return "bevel";
            case svg::LineJoin::Miter: return "miter";
            }
            return "miter";
        },
        [](ContextObject& c, std::string const& v) { c.state.pen.join = v == "round" ? svg::LineJoin::Round : v == "bevel" ? svg::LineJoin::Bevel : svg::LineJoin::Miter; });
    context_method(in, context, "setLineDash", 1, [](Realm::Internals& internals, ContextObject& c, Args args) -> Native {
        js::Interpreter& interp = internals.interpreter;
        if (args.empty())
            return not_enough(interp, "setLineDash", "CanvasRenderingContext2D", 1, 0);
        if (!args[0].is_object())
            return interp.throw_type_error("Failed to execute 'setLineDash' on 'CanvasRenderingContext2D': The provided value cannot be converted to a sequence.");
        std::optional<std::vector<js::Value>> const items = interp.iterable_to_list(args[0]);
        if (!items)
            return std::nullopt;
        std::vector<double> dashes;
        for (js::Value const& item : *items) {
            std::optional<double> const number = interp.to_number(item);
            if (!number)
                return std::nullopt;
            if (!std::isfinite(*number) || *number < 0)
                return js::Value::undefined();
            dashes.push_back(*number);
        }
        if (dashes.size() % 2 == 1) {
            std::size_t const n = dashes.size();
            for (std::size_t i = 0; i < n; ++i)
                dashes.push_back(dashes[i]);
        }
        c.state.pen.dashes.clear();
        for (double const dash : dashes)
            c.state.pen.dashes.push_back(static_cast<float>(dash));
        c.state.dashes = std::move(dashes);
        return js::Value::undefined();
    });
    context_method(in, context, "getLineDash", 0, [](Realm::Internals& internals, ContextObject& c, Args) -> Native {
        std::vector<js::Value> values;
        for (double const dash : c.state.dashes)
            values.push_back(js::Value::number(dash));
        return js::Value::object(internals.interpreter.new_array(values));
    });

    // --- Text styles ---
    context_attribute(
        in, context, "font", [](Realm::Internals& internals, ContextObject& c) -> Native { return internals.string(c.state.font_text); },
        [](Realm::Internals& internals, ContextObject& c, js::Value const& value) -> Native {
            std::optional<std::string> const text = internals.to_utf8(value);
            if (!text)
                return std::nullopt;
            // Relative sizes are against the canvas's own font size while it
            // is in the document, else against 10px (HTML section4.12.5.1.4).
            float parent_size = 10;
            css::ComputedStyle const* around = nullptr;
            dom::Element* element = canvas_element(*c.owner);
            if (element && internals.hooks.computed_style && &element->root() == internals.document) {
                around = internals.hooks.computed_style(*element);
                if (around)
                    parent_size = around->font_size;
            }
            std::optional<css::FontShorthandValue> parsed;
            with_page_fonts(internals, [&] { parsed = css::parse_font_shorthand_text(*text, parent_size, around); });
            if (!parsed)
                return js::Value::undefined();
            for (std::string const& family : parsed->families) {
                std::string const lower = ascii_lower(family);
                if (lower == "initial" || lower == "inherit" || lower == "unset" || lower == "default" || lower == "revert"
                    || lower == "revert-layer")
                    return js::Value::undefined();
            }
            c.state.font.size = parsed->size;
            c.state.font.weight = parsed->weight;
            c.state.font.italic = parsed->italic;
            c.state.font.stretch = parsed->stretch;
            c.state.font.small_caps = parsed->small_caps;
            c.state.font.families = parsed->families;
            c.state.font_text = font_serialization(*parsed);
            // A spacing written in the font's units follows the new font.
            if (std::optional<Spacing> const letters = spacing_length(c.state.letter_spacing, c.state.font.size))
                c.state.text.letter_spacing = letters->px;
            if (std::optional<Spacing> const words = spacing_length(c.state.word_spacing, c.state.font.size))
                c.state.text.word_spacing = words->px;
            return js::Value::undefined();
        });
    enum_attribute(in, context, "textAlign", { "start", "end", "left", "right", "center" },
        [](ContextObject const& c) -> std::string {
            switch (c.state.text.align) {
            case canvas::TextLayout::Align::Start: return "start";
            case canvas::TextLayout::Align::End: return "end";
            case canvas::TextLayout::Align::Left: return "left";
            case canvas::TextLayout::Align::Right: return "right";
            case canvas::TextLayout::Align::Center: return "center";
            }
            return "start";
        },
        [](ContextObject& c, std::string const& v) {
            using Align = canvas::TextLayout::Align;
            c.state.text.align = v == "end" ? Align::End : v == "left" ? Align::Left : v == "right" ? Align::Right : v == "center" ? Align::Center : Align::Start;
        });
    enum_attribute(in, context, "textBaseline", { "top", "hanging", "middle", "alphabetic", "ideographic", "bottom" },
        [](ContextObject const& c) -> std::string {
            switch (c.state.text.baseline) {
            case canvas::TextLayout::Baseline::Top: return "top";
            case canvas::TextLayout::Baseline::Hanging: return "hanging";
            case canvas::TextLayout::Baseline::Middle: return "middle";
            case canvas::TextLayout::Baseline::Alphabetic: return "alphabetic";
            case canvas::TextLayout::Baseline::Ideographic: return "ideographic";
            case canvas::TextLayout::Baseline::Bottom: return "bottom";
            }
            return "alphabetic";
        },
        [](ContextObject& c, std::string const& v) {
            using Baseline = canvas::TextLayout::Baseline;
            c.state.text.baseline = v == "top" ? Baseline::Top : v == "hanging" ? Baseline::Hanging : v == "middle" ? Baseline::Middle
                : v == "ideographic" ? Baseline::Ideographic : v == "bottom" ? Baseline::Bottom : Baseline::Alphabetic;
        });
    enum_attribute(in, context, "direction", { "ltr", "rtl", "inherit" },
        [](ContextObject const& c) { return c.state.direction; },
        [](ContextObject& c, std::string const& v) { c.state.direction = v; });
    enum_attribute(in, context, "fontKerning", { "auto", "normal", "none" },
        [](ContextObject const& c) { return c.state.font_kerning; },
        [](ContextObject& c, std::string const& v) {
            c.state.font_kerning = v;
            using Kerning = canvas::TextLayout::Kerning;
            c.state.text.kerning = v == "none" ? Kerning::None : v == "normal" ? Kerning::Normal : Kerning::Auto;
        });
    enum_attribute(in, context, "fontStretch",
        { "ultra-condensed", "extra-condensed", "condensed", "semi-condensed", "normal", "semi-expanded", "expanded", "extra-expanded", "ultra-expanded" },
        [](ContextObject const& c) { return c.state.font_stretch; },
        [](ContextObject& c, std::string const& v) {
            static constexpr std::pair<std::string_view, int> stretches[] = { { "ultra-condensed", 50 }, { "extra-condensed", 62 },
                { "condensed", 75 }, { "semi-condensed", 87 }, { "normal", 100 }, { "semi-expanded", 112 }, { "expanded", 125 },
                { "extra-expanded", 150 }, { "ultra-expanded", 200 } };
            c.state.font_stretch = v;
            for (auto const& [name, percent] : stretches) {
                if (name == v)
                    c.state.font.stretch = percent;
            }
        });
    enum_attribute(in, context, "fontVariantCaps",
        { "normal", "small-caps", "all-small-caps", "petite-caps", "all-petite-caps", "unicase", "titling-caps" },
        [](ContextObject const& c) { return c.state.font_variant_caps; },
        [](ContextObject& c, std::string const& v) {
            using Caps = text::CapsVariant;
            c.state.font_variant_caps = v;
            c.state.text.caps = v == "small-caps" ? Caps::SmallCaps : v == "all-small-caps" ? Caps::AllSmallCaps
                : v == "petite-caps" ? Caps::PetiteCaps : v == "all-petite-caps" ? Caps::AllPetiteCaps
                : v == "unicase" ? Caps::Unicase : v == "titling-caps" ? Caps::TitlingCaps : Caps::Normal;
        });
    enum_attribute(in, context, "textRendering", { "auto", "optimizeSpeed", "optimizeLegibility", "geometricPrecision" },
        [](ContextObject const& c) { return c.state.text_rendering; },
        [](ContextObject& c, std::string const& v) { c.state.text_rendering = v; });
    context_attribute(
        in, context, "lang", [](Realm::Internals& internals, ContextObject& c) -> Native { return internals.string(c.state.lang); },
        [](Realm::Internals& internals, ContextObject& c, js::Value const& value) -> Native {
            std::optional<std::string> const text = internals.to_utf8(value);
            if (!text)
                return std::nullopt;
            c.state.lang = *text;
            return js::Value::undefined();
        });
    for (bool const letters : { true, false }) {
        context_attribute(
            in, context, letters ? "letterSpacing" : "wordSpacing",
            [letters](Realm::Internals& internals, ContextObject& c) -> Native { return internals.string(letters ? c.state.letter_spacing : c.state.word_spacing); },
            [letters](Realm::Internals& internals, ContextObject& c, js::Value const& value) -> Native {
                std::optional<std::string> const text = internals.to_utf8(value);
                if (!text)
                    return std::nullopt;
                std::optional<Spacing> const length = spacing_length(*text, c.state.font.size);
                if (!length)
                    return js::Value::undefined();
                if (letters) {
                    c.state.letter_spacing = length->text;
                    c.state.text.letter_spacing = length->px;
                } else {
                    c.state.word_spacing = length->text;
                    c.state.text.word_spacing = length->px;
                }
                return js::Value::undefined();
            });
    }

    // --- Text ---
    context_method(in, context, "fillText", 3, [](Realm::Internals& internals, ContextObject& c, Args args) -> Native {
        return draw_text(internals, c, args, false, "fillText");
    });
    context_method(in, context, "strokeText", 3, [](Realm::Internals& internals, ContextObject& c, Args args) -> Native {
        return draw_text(internals, c, args, true, "strokeText");
    });
    context_method(in, context, "measureText", 1, [](Realm::Internals& internals, ContextObject& c, Args args) -> Native {
        if (args.empty())
            return not_enough(internals.interpreter, "measureText", "CanvasRenderingContext2D", 1, 0);
        std::optional<std::u32string> const text = text_argument(internals, args[0]);
        if (!text)
            return std::nullopt;
        auto measured = std::make_shared<MeasuredText const>(MeasuredText { *text, c.state.font, layout_of_state(internals, c) });
        canvas::TextMeasure measure;
        with_page_fonts(internals, [&] { measure = canvas::measure_text(measured->text, measured->font, measured->layout); });
        return js::Value::object(internals.interpreter.heap().allocate<TextMetricsObject>(internals.prototype("TextMetrics"), measure, std::move(measured)));
    });
    context_method(in, context, "fillTextCluster", 3, [](Realm::Internals& internals, ContextObject& c, Args args) -> Native {
        return draw_text_cluster(internals, c, args, false, "fillTextCluster");
    });
    context_method(in, context, "strokeTextCluster", 3, [](Realm::Internals& internals, ContextObject& c, Args args) -> Native {
        return draw_text_cluster(internals, c, args, true, "strokeTextCluster");
    });

    // --- Images ---
    context_method(in, context, "drawImage", 3, [](Realm::Internals& internals, ContextObject& c, Args args) -> Native {
        js::Interpreter& interp = internals.interpreter;
        std::size_t const count = args.size() >= 9 ? 9 : args.size() >= 5 ? 5 : args.size() >= 3 ? 3 : 0;
        if (count == 0 || args.size() == 4 || (args.size() > 5 && args.size() < 9))
            return interp.throw_type_error("Failed to execute 'drawImage' on 'CanvasRenderingContext2D': Valid arities are: [3, 5, 9], but "
                + std::to_string(args.size()) + " arguments provided.");
        SourcePicture picture;
        // The numbers are converted before the image is looked at, as the
        // overload's arguments are.
        std::optional<std::vector<double>> const v = numbers_of(interp, args, 1, count - 1);
        if (!v)
            return std::nullopt;
        if (!source_picture(internals, args[0], picture, "drawImage"))
            return std::nullopt;
        if (!all_finite(*v) || !picture.usable || !picture.surface)
            return js::Value::undefined();
        // image-orientation: none on the canvas (css-images-3 §6.2): a
        // picture its Exif block turned is drawn as it was stored.
        if (picture.straight && picture.straight->natural.orientation > 1 && picture.origin_clean) {
            dom::Element* const element = canvas_element(*c.owner);
            css::ComputedStyle const* const style = element && internals.hooks.computed_style && &element->root() == internals.document
                ? internals.hooks.computed_style(*element)
                : nullptr;
            if (style && style->image_orientation_none)
                picture.surface = std::make_shared<Surface const>(Surface::from_bitmap(*as_stored(picture.straight)));
        }
        // In the canvas's color space.
        picture.surface = in_space_of(surface_of(*c.owner), picture.surface);
        Surface const& source = *picture.surface;
        double sx = 0, sy = 0, sw = source.width, sh = source.height;
        double dx = 0, dy = 0, dw = sw, dh = sh;
        if (count == 3) {
            dx = (*v)[0];
            dy = (*v)[1];
        } else if (count == 5) {
            dx = (*v)[0];
            dy = (*v)[1];
            dw = (*v)[2];
            dh = (*v)[3];
        } else {
            sx = (*v)[0];
            sy = (*v)[1];
            sw = (*v)[2];
            sh = (*v)[3];
            dx = (*v)[4];
            dy = (*v)[5];
            dw = (*v)[6];
            dh = (*v)[7];
        }
        if (sw == 0 || sh == 0)
            return js::Value::undefined();
        // Negative sizes flip the rectangles to their positive forms.
        if (sw < 0) {
            sx += sw;
            sw = -sw;
        }
        if (sh < 0) {
            sy += sh;
            sh = -sh;
        }
        if (dw < 0) {
            dx += dw;
            dw = -dw;
        }
        if (dh < 0) {
            dy += dh;
            dh = -dh;
        }
        // The source rectangle clipped to the picture, the destination with it.
        double const scale_x = dw / sw;
        double const scale_y = dh / sh;
        if (sx < 0) {
            dx -= sx * scale_x;
            dw += sx * scale_x;
            sw += sx;
            sx = 0;
        }
        if (sy < 0) {
            dy -= sy * scale_y;
            dh += sy * scale_y;
            sh += sy;
            sy = 0;
        }
        if (sx + sw > source.width) {
            double const cut = sx + sw - source.width;
            sw -= cut;
            dw -= cut * scale_x;
        }
        if (sy + sh > source.height) {
            double const cut = sy + sh - source.height;
            sh -= cut;
            dh -= cut * scale_y;
        }
        if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0)
            return js::Value::undefined();
        Surface& onto = drawing_on(internals, c);
        canvas::draw_image(onto, source, sx, sy, sw, sh, dx, dy, dw, dh, draw_state_in(onto.space, c.state));
        if (!picture.origin_clean)
            c.owner->origin_clean = false;
        drawn_on(internals, c);
        return js::Value::undefined();
    });

    // --- Pixels ---
    context_method(in, context, "createImageData", 1, [](Realm::Internals& internals, ContextObject& c, Args args) -> Native {
        js::Interpreter& interp = internals.interpreter;
        if (args.empty())
            return not_enough(interp, "createImageData", "CanvasRenderingContext2D", 1, 0);
        if (auto* other = object_as<ImageDataObject>(args[0])) {
            std::optional<ImageDataObject*> const made = new_image_data(internals, other->width, other->height);
            if (!made)
                return std::nullopt;
            (*made)->space = other->space;
            return js::Value::object(*made);
        }
        if (args.size() < 2)
            return interp.throw_type_error("Failed to execute 'createImageData' on 'CanvasRenderingContext2D': parameter 1 is not of type 'ImageData'.");
        std::optional<int> const w = enforce_long(interp, args[0]);
        if (!w)
            return std::nullopt;
        std::optional<int> const h = enforce_long(interp, args[1]);
        if (!h)
            return std::nullopt;
        std::optional<std::optional<PixelSpace>> const named = read_image_data_settings(internals, js::argument(args, 2));
        if (!named)
            return std::nullopt;
        if (*w == 0 || *h == 0)
            return internals.throw_dom_exception("IndexSizeError", "The source width and height must not be zero.");
        std::optional<ImageDataObject*> const made = new_image_data(internals, std::abs(*w), std::abs(*h));
        if (!made)
            return std::nullopt;
        (*made)->space = named->value_or(c.owner->space); // the canvas's, unless one is named
        return js::Value::object(*made);
    });
    context_method(in, context, "getImageData", 4, [](Realm::Internals& internals, ContextObject& c, Args args) -> Native {
        js::Interpreter& interp = internals.interpreter;
        if (args.size() < 4)
            return not_enough(interp, "getImageData", "CanvasRenderingContext2D", 4, args.size());
        int v[4];
        for (std::size_t i = 0; i < 4; ++i) {
            std::optional<int> const n = enforce_long(interp, args[i]);
            if (!n)
                return std::nullopt;
            v[i] = *n;
        }
        std::optional<std::optional<PixelSpace>> const named = read_image_data_settings(internals, js::argument(args, 4));
        if (!named)
            return std::nullopt;
        if (v[2] == 0 || v[3] == 0)
            return internals.throw_dom_exception("IndexSizeError", "The source width and height must not be zero.");
        if (!c.owner->origin_clean)
            return internals.throw_dom_exception("SecurityError", "The canvas has been tainted by cross-origin data.");
        long long sx = v[0], sy = v[1], sw = v[2], sh = v[3];
        if (sw < 0) {
            sx += sw;
            sw = -sw;
        }
        if (sh < 0) {
            sy += sh;
            sh = -sh;
        }
        if (!c.layers.empty())
            return throw_layers_open(internals, "getImageData");
        std::optional<ImageDataObject*> const made = new_image_data(internals, static_cast<int>(sw), static_cast<int>(sh));
        if (!made)
            return std::nullopt;
        std::size_t length = 0;
        std::uint8_t* out = image_data_bytes(**made, length);
        Surface const& surface = surface_of(*c.owner);
        for (long long row = 0; row < sh; ++row) {
            long long const y = sy + row;
            if (y < 0 || y >= surface.height)
                continue;
            for (long long col = 0; col < sw; ++col) {
                long long const x = sx + col;
                if (x < 0 || x >= surface.width)
                    continue;
                std::uint8_t const* p = surface.pixels.data() + surface.offset(static_cast<int>(x), static_cast<int>(y));
                std::uint8_t* q = out + static_cast<std::size_t>((row * sw + col) * 4);
                unsigned const a = p[3];
                if (a == 0) {
                    q[0] = q[1] = q[2] = q[3] = 0;
                    continue;
                }
                q[0] = static_cast<std::uint8_t>(std::min(255u, (p[0] * 255u + a / 2) / a));
                q[1] = static_cast<std::uint8_t>(std::min(255u, (p[1] * 255u + a / 2) / a));
                q[2] = static_cast<std::uint8_t>(std::min(255u, (p[2] * 255u + a / 2) / a));
                q[3] = static_cast<std::uint8_t>(a);
            }
        }
        // In the space asked for; the canvas's own when none is.
        (*made)->space = named->value_or(c.owner->space);
        convert_pixels(out, length / 4, surface.space, (*made)->space, false);
        return js::Value::object(*made);
    });
    context_method(in, context, "putImageData", 3, [](Realm::Internals& internals, ContextObject& c, Args args) -> Native {
        js::Interpreter& interp = internals.interpreter;
        if (args.size() < 3)
            return not_enough(interp, "putImageData", "CanvasRenderingContext2D", 3, args.size());
        auto* image = object_as<ImageDataObject>(args[0]);
        if (!image)
            return interp.throw_type_error("Failed to execute 'putImageData' on 'CanvasRenderingContext2D': parameter 1 is not of type 'ImageData'.");
        if (args.size() != 3 && args.size() != 7)
            return interp.throw_type_error("Failed to execute 'putImageData' on 'CanvasRenderingContext2D': Valid arities are: [3, 7].");
        int v[7] = { 0, 0, 0, 0, image->width, image->height, 0 };
        for (std::size_t i = 1; i < args.size(); ++i) {
            std::optional<int> const n = enforce_long(interp, args[i]);
            if (!n)
                return std::nullopt;
            v[i - 1] = *n;
        }
        if (!c.layers.empty())
            return throw_layers_open(internals, "putImageData");
        std::size_t length = 0;
        std::uint8_t const* data = image_data_bytes(*image, length);
        if (!data && image->width * image->height > 0)
            return internals.throw_dom_exception("InvalidStateError", "The ImageData's buffer has been detached.");
        long long dx = v[0], dy = v[1];
        long long dirty_x = 0, dirty_y = 0, dirty_w = image->width, dirty_h = image->height;
        if (args.size() == 7) {
            dirty_x = v[2];
            dirty_y = v[3];
            dirty_w = v[4];
            dirty_h = v[5];
        }
        if (dirty_w < 0) {
            dirty_x += dirty_w;
            dirty_w = -dirty_w;
        }
        if (dirty_h < 0) {
            dirty_y += dirty_h;
            dirty_h = -dirty_h;
        }
        if (dirty_x < 0) {
            dirty_w += dirty_x;
            dirty_x = 0;
        }
        if (dirty_y < 0) {
            dirty_h += dirty_y;
            dirty_y = 0;
        }
        dirty_w = std::min<long long>(dirty_w, image->width - dirty_x);
        dirty_h = std::min<long long>(dirty_h, image->height - dirty_y);
        if (dirty_w <= 0 || dirty_h <= 0)
            return js::Value::undefined();
        Surface& surface = surface_of(*c.owner);
        // The pixels in the canvas's color space, when the ImageData's is another.
        std::vector<std::uint8_t> converted;
        if (image->space != surface.space) {
            converted.assign(data, data + length);
            convert_pixels(converted.data(), converted.size() / 4, image->space, surface.space, false);
            data = converted.data();
        }
        for (long long row = dirty_y; row < dirty_y + dirty_h; ++row) {
            long long const y = dy + row;
            if (y < 0 || y >= surface.height)
                continue;
            for (long long col = dirty_x; col < dirty_x + dirty_w; ++col) {
                long long const x = dx + col;
                if (x < 0 || x >= surface.width)
                    continue;
                std::size_t const from = static_cast<std::size_t>((row * image->width + col) * 4);
                if (from + 3 >= length)
                    continue;
                std::uint8_t const* p = data + from;
                std::uint8_t* q = surface.pixels.data() + surface.offset(static_cast<int>(x), static_cast<int>(y));
                unsigned const a = p[3];
                q[0] = static_cast<std::uint8_t>((p[0] * a + 127) / 255);
                q[1] = static_cast<std::uint8_t>((p[1] * a + 127) / 255);
                q[2] = static_cast<std::uint8_t>((p[2] * a + 127) / 255);
                q[3] = static_cast<std::uint8_t>(a);
            }
        }
        touched(internals, *c.owner);
        return js::Value::undefined();
    });
}

void install_gradient_pattern_path(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Object* gradient = define_interface(in, "CanvasGradient", nullptr);
    define_operation(interpreter, *gradient, "addColorStop", 2, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        auto* self = object_as<GradientObject>(this_value);
        if (!self)
            return interp.throw_type_error("Illegal invocation");
        Realm::Internals& internals = internals_of(interp);
        if (args.size() < 2)
            return not_enough(interp, "addColorStop", "CanvasGradient", 2, args.size());
        std::optional<double> const offset = interp.to_number(args[0]);
        if (!offset)
            return std::nullopt;
        std::optional<std::string> const text = internals.to_utf8(args[1]);
        if (!text)
            return std::nullopt;
        if (!std::isfinite(*offset))
            return interp.throw_type_error("Failed to execute 'addColorStop' on 'CanvasGradient': The provided double value is non-finite.");
        if (*offset < 0 || *offset > 1)
            return internals.throw_dom_exception("IndexSizeError", "The provided value (" + number_text(*offset) + ") is outside the range (0.0, 1.0).");
        std::optional<CanvasColor> const color = parse_style_color(internals, *text, nullptr);
        if (!color)
            return internals.throw_dom_exception("SyntaxError", "The value provided ('" + *text + "') could not be parsed as a color.");
        self->gradient->add_stop(*offset, color->color, color->exact, color->modern);
        return js::Value::undefined();
    });
    // The space the stops' colors are mixed in, and how a hue goes round
    // there. A name that is none of them changes nothing.
    static constexpr std::string_view spaces[] = { "srgb", "srgb-linear", "display-p3", "a98-rgb", "prophoto-rgb", "rec2020", "xyz-d50", "xyz-d65",
        "lab", "lch", "oklab", "oklch", "hsl", "hwb", "xyz" };
    static constexpr std::string_view hues[] = { "shorter", "longer", "increasing", "decreasing" };
    define_getter(in, *gradient, "colorInterpolationMethod",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            auto const* self = object_as<GradientObject>(this_value);
            if (!self)
                return interp.throw_type_error("Illegal invocation");
            canvas::Gradient const& g = *self->gradient;
            css::InterpolationSpace const space = g.space.value_or(g.modern ? css::InterpolationSpace::Oklab : css::InterpolationSpace::Srgb);
            return internals_of(interp).string(spaces[static_cast<std::size_t>(space)]);
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            auto* self = object_as<GradientObject>(this_value);
            if (!self)
                return interp.throw_type_error("Illegal invocation");
            std::optional<std::string> const name = internals_of(interp).to_utf8(js::argument(args, 0));
            if (!name)
                return std::nullopt;
            auto const found = std::ranges::find(spaces, *name);
            if (found != std::end(spaces)) {
                self->gradient->space = *name == "xyz" ? css::InterpolationSpace::XyzD65 : static_cast<css::InterpolationSpace>(found - std::begin(spaces));
                self->gradient->settle();
            }
            return js::Value::undefined();
        });
    define_getter(in, *gradient, "hueInterpolationMethod",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            auto const* self = object_as<GradientObject>(this_value);
            if (!self)
                return interp.throw_type_error("Illegal invocation");
            return internals_of(interp).string(hues[static_cast<std::size_t>(self->gradient->hue)]);
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            auto* self = object_as<GradientObject>(this_value);
            if (!self)
                return interp.throw_type_error("Illegal invocation");
            std::optional<std::string> const name = internals_of(interp).to_utf8(js::argument(args, 0));
            if (!name)
                return std::nullopt;
            auto const found = std::ranges::find(hues, *name);
            if (found != std::end(hues)) {
                self->gradient->hue = static_cast<css::HueInterpolation>(found - std::begin(hues));
                self->gradient->settle();
            }
            return js::Value::undefined();
        });

    js::Object* pattern = define_interface(in, "CanvasPattern", nullptr);
    define_operation(interpreter, *pattern, "setTransform", 0, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        auto* self = object_as<PatternObject>(this_value);
        if (!self)
            return interp.throw_type_error("Illegal invocation");
        std::optional<Matrix2D> const m = matrix_2d_from_init(internals_of(interp), js::argument(args, 0));
        if (!m)
            return std::nullopt;
        canvas::Transform const t = transform_of(*m);
        if (t.is_finite())
            self->pattern->transform = t;
        return js::Value::undefined();
    });

    define_interface(in, "CanvasFilter", nullptr,
        [](js::Interpreter& interp, Args args, js::Object*) -> Native {
            Realm::Internals& internals = internals_of(interp);
            if (args.empty())
                return interp.throw_type_error("Failed to construct 'CanvasFilter': 1 argument required, but only 0 present.");
            if (!args[0].is_object())
                return interp.throw_type_error("Failed to construct 'CanvasFilter': The provided value is not of type '(CanvasFilterPrimitive or sequence)'.");
            auto graph = std::make_shared<paint::FilterGraph>();
            if (!read_primitives(internals, nullptr, args[0], *graph))
                return std::nullopt;
            return js::Value::object(interp.heap().allocate<CanvasFilterObject>(internals.prototype("CanvasFilter"), std::move(graph)));
        },
        1);

    js::Object* path = define_interface(in, "Path2D", nullptr,
        [](js::Interpreter& interp, Args args, js::Object*) -> Native {
            Realm::Internals& internals = internals_of(interp);
            js::Value const init = js::argument(args, 0);
            svg::Path initial;
            if (auto* other = object_as<Path2DObject>(init)) {
                initial = other->path.path;
            } else if (!init.is_undefined()) {
                std::optional<std::string> const text = internals.to_utf8(init);
                if (!text)
                    return std::nullopt;
                initial = svg::parse_path_data(*text);
            }
            auto* made = interp.heap().allocate<Path2DObject>(internals.prototype("Path2D"));
            made->path.path = std::move(initial);
            return js::Value::object(made);
        },
        0);
    define_operation(interpreter, *path, "addPath", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        auto* self = object_as<Path2DObject>(this_value);
        if (!self)
            return interp.throw_type_error("Illegal invocation");
        auto* other = object_as<Path2DObject>(js::argument(args, 0));
        if (!other)
            return interp.throw_type_error("Failed to execute 'addPath' on 'Path2D': parameter 1 is not of type 'Path2D'.");
        js::Value const init = js::argument(args, 1);
        if (!init.is_undefined() && !init.is_null() && !init.is_object())
            return interp.throw_type_error("Failed to execute 'addPath' on 'Path2D': parameter 2 is not of type 'DOMMatrix2DInit'.");
        std::optional<Matrix2D> const m = matrix_2d_from_init(internals_of(interp), init);
        if (!m)
            return std::nullopt;
        canvas::Transform const t = transform_of(*m);
        if (!t.is_finite())
            return js::Value::undefined();
        svg::Path const copy = other->path.path;
        self->path.add_path(copy, t);
        return js::Value::undefined();
    });
    install_path_methods(in, *path, false);

    js::Object* metrics = define_interface(in, "TextMetrics", nullptr);
    struct MetricMember {
        char const* name;
        double canvas::TextMeasure::*field;
    };
    for (MetricMember const member : {
             MetricMember { "width", &canvas::TextMeasure::width },
             MetricMember { "actualBoundingBoxLeft", &canvas::TextMeasure::actual_left },
             MetricMember { "actualBoundingBoxRight", &canvas::TextMeasure::actual_right },
             MetricMember { "fontBoundingBoxAscent", &canvas::TextMeasure::font_ascent },
             MetricMember { "fontBoundingBoxDescent", &canvas::TextMeasure::font_descent },
             MetricMember { "actualBoundingBoxAscent", &canvas::TextMeasure::actual_ascent },
             MetricMember { "actualBoundingBoxDescent", &canvas::TextMeasure::actual_descent },
             MetricMember { "emHeightAscent", &canvas::TextMeasure::em_ascent },
             MetricMember { "emHeightDescent", &canvas::TextMeasure::em_descent },
             MetricMember { "hangingBaseline", &canvas::TextMeasure::hanging_baseline },
             MetricMember { "alphabeticBaseline", &canvas::TextMeasure::alphabetic_baseline },
             MetricMember { "ideographicBaseline", &canvas::TextMeasure::ideographic_baseline },
         }) {
        auto const field = member.field;
        define_getter(in, *metrics, member.name, [field](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            auto* self = object_as<TextMetricsObject>(this_value);
            if (!self)
                return interp.throw_type_error("Illegal invocation");
            return js::Value::number(self->measure.*field);
        });
    }
    auto const metrics_method = [&in, metrics](std::string_view name, int length, auto run) {
        define_operation(in.interpreter, *metrics, name, length, [run](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            auto* self = object_as<TextMetricsObject>(this_value);
            if (!self)
                return interp.throw_type_error("Illegal invocation");
            js::Interpreter::Roots const roots(interp);
            return run(internals_of(interp), *self, args);
        });
    };
    metrics_method("getSelectionRects", 2, [](Realm::Internals& internals, TextMetricsObject& self, Args args) -> Native {
        if (args.size() < 2)
            return not_enough(internals.interpreter, "getSelectionRects", "TextMetrics", 2, args.size());
        std::optional<canvas::TextRange> const range = text_range(internals, *self.text, args[0], args[1], false);
        if (!range)
            return std::nullopt;
        canvas::TextEdges edges;
        with_page_fonts(internals, [&] { edges = canvas::text_edges(self.text->text, self.text->font, self.text->layout); });
        js::ArrayObject* const rects = internals.interpreter.new_array();
        internals.interpreter.root(js::Value::object(rects));
        double const top = -self.measure.font_ascent;
        double const height = self.measure.font_ascent + self.measure.font_descent;
        std::size_t const count = edges.left.size();
        if (range->from >= range->to) {
            // Nothing selected: the caret's place. Between characters that
            // only direct the text there is none.
            std::u32string const& text = self.text->text;
            if (range->to < text.size() && is_default_ignorable(text[range->to]) && (range->to == 0 || is_default_ignorable(text[range->to - 1])))
                return js::Value::object(rects);
            double at = 0;
            if (count > 0) {
                std::size_t const next = std::min(range->to, count - 1);
                at = (range->to < count) != edges.right_to_left[next] ? edges.left[next] : edges.right[next];
            }
            rects->push(make_rect(internals, at, top, 0, height));
            return js::Value::object(rects);
        }
        // One for each stretch that reads one way.
        for (std::size_t from = range->from; from < range->to;) {
            // What only says which way text goes has no place of its own.
            if (edges.left[from] == edges.right[from] && is_default_ignorable(self.text->text[from])) {
                ++from;
                continue;
            }
            std::size_t to = from;
            double left = edges.left[from];
            double right = edges.right[from];
            for (; to < range->to && edges.right_to_left[to] == edges.right_to_left[from]; ++to) {
                left = std::min(left, edges.left[to]);
                right = std::max(right, edges.right[to]);
            }
            rects->push(make_rect(internals, left, top, right - left, height));
            from = to;
        }
        return js::Value::object(rects);
    });
    metrics_method("getActualBoundingBox", 2, [](Realm::Internals& internals, TextMetricsObject& self, Args args) -> Native {
        if (args.size() < 2)
            return not_enough(internals.interpreter, "getActualBoundingBox", "TextMetrics", 2, args.size());
        std::optional<canvas::TextRange> const range = text_range(internals, *self.text, args[0], args[1], true);
        if (!range)
            return std::nullopt;
        canvas::TextMeasure ink;
        with_page_fonts(internals, [&] { ink = canvas::measure_ink(self.text->text, self.text->font, self.text->layout, *range); });
        return make_rect(internals, -ink.actual_left, -ink.actual_ascent, ink.actual_left + ink.actual_right, ink.actual_ascent + ink.actual_descent);
    });
    metrics_method("getIndexFromOffset", 1, [](Realm::Internals& internals, TextMetricsObject& self, Args args) -> Native {
        if (args.empty())
            return not_enough(internals.interpreter, "getIndexFromOffset", "TextMetrics", 1, 0);
        std::optional<double> const offset = internals.interpreter.to_number(args[0]);
        if (!offset)
            return std::nullopt;
        if (!std::isfinite(*offset))
            return internals.interpreter.throw_type_error("The provided double value is non-finite.");
        canvas::TextEdges edges;
        with_page_fonts(internals, [&] { edges = canvas::text_edges(self.text->text, self.text->font, self.text->layout); });
        // The nearest place a caret stops at, the first of two as near.
        std::size_t best = 0;
        double nearest = std::numeric_limits<double>::infinity();
        bool within = false;
        std::vector<std::size_t> const& starts = edges.cluster_starts;
        for (std::size_t i = 0; i < starts.size(); ++i) {
            std::size_t const from = starts[i];
            std::size_t const to = i + 1 < starts.size() ? starts[i + 1] : edges.left.size();
            if (from >= edges.left.size() || to <= from)
                continue;
            double left = edges.left[from];
            double right = edges.right[from];
            for (std::size_t k = from; k < to; ++k) {
                left = std::min(left, edges.left[k]);
                right = std::max(right, edges.right[k]);
            }
            bool const rtl = edges.right_to_left[from];
            for (auto const& [place, character] : { std::pair { rtl ? right : left, from }, std::pair { rtl ? left : right, to } }) {
                // Of two as near, the one of the cluster the point is in.
                double const distance = std::abs(place - *offset);
                bool const inside = *offset >= left && *offset < right;
                if (distance < nearest || (distance == nearest && inside && !within)) {
                    within = inside;
                    nearest = distance;
                    best = character;
                }
            }
        }
        return js::Value::number(static_cast<double>(self.text->unit_of(best)));
    });
    metrics_method("getTextClusters", 0, [](Realm::Internals& internals, TextMetricsObject& self, Args args) -> Native {
        js::Interpreter& interp = internals.interpreter;
        canvas::TextRange range { 0, self.text->text.size() };
        js::Value options = js::argument(args, 0);
        if (args.size() >= 2) {
            std::optional<canvas::TextRange> const asked = text_range(internals, *self.text, args[0], args[1], true);
            if (!asked)
                return std::nullopt;
            range = *asked;
            options = js::argument(args, 2);
        }
        if (!options.is_nullish() && !options.is_object())
            return interp.throw_type_error("Failed to execute 'getTextClusters' on 'TextMetrics': The provided value is not of type 'TextClusterOptions'.");
        canvas::TextLayout const& layout = self.text->layout;
        canvas::TextLayout::Align align = layout.align;
        canvas::TextLayout::Baseline baseline = layout.baseline;
        if (!word_option(internals, options, "align", align_names, align) || !word_option(internals, options, "baseline", baseline_names, baseline))
            return std::nullopt;
        canvas::TextEdges edges;
        double y = 0;
        with_page_fonts(internals, [&] {
            edges = canvas::text_edges(self.text->text, self.text->font, layout);
            y = canvas::baseline_above_alphabetic(self.text->font, layout.baseline) - canvas::baseline_above_alphabetic(self.text->font, baseline);
        });
        js::ArrayObject* const clusters = interp.new_array();
        interp.root(js::Value::object(clusters));
        for (std::size_t i = 0; i < edges.cluster_starts.size(); ++i) {
            canvas::TextRange const part { edges.cluster_starts[i], i + 1 < edges.cluster_starts.size() ? edges.cluster_starts[i + 1] : edges.left.size() };
            if (part.to <= range.from || part.from >= range.to || part.to <= part.from)
                continue;
            auto* const cluster = interp.heap().allocate<TextClusterObject>(internals.prototype("TextCluster"));
            clusters->push(js::Value::object(cluster));
            cluster->text = self.text;
            cluster->part = part;
            cluster->left = edges.left[part.from];
            cluster->right = edges.right[part.from];
            for (std::size_t k = part.from; k < part.to; ++k) {
                cluster->left = std::min(cluster->left, edges.left[k]);
                cluster->right = std::max(cluster->right, edges.right[k]);
            }
            cluster->align = align;
            cluster->baseline = baseline;
            cluster->x = cluster->left + aligned_at(align, layout.rtl, cluster->right - cluster->left);
            cluster->y = y;
        }
        return js::Value::object(clusters);
    });

    js::Object* cluster = define_interface(in, "TextCluster", nullptr);
    auto const cluster_getter = [&in, cluster](char const* name, auto read) {
        define_getter(in, *cluster, name, [read](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            auto const* const self = object_as<TextClusterObject>(this_value);
            if (!self)
                return interp.throw_type_error("Illegal invocation");
            return read(internals_of(interp), *self);
        });
    };
    cluster_getter("x", [](Realm::Internals&, TextClusterObject const& self) -> Native { return js::Value::number(self.x); });
    cluster_getter("y", [](Realm::Internals&, TextClusterObject const& self) -> Native { return js::Value::number(self.y); });
    cluster_getter("start", [](Realm::Internals&, TextClusterObject const& self) -> Native {
        return js::Value::number(static_cast<double>(self.text->unit_of(self.part.from)));
    });
    cluster_getter("end", [](Realm::Internals&, TextClusterObject const& self) -> Native {
        return js::Value::number(static_cast<double>(self.text->unit_of(self.part.to)));
    });
    cluster_getter("align", [](Realm::Internals& internals, TextClusterObject const& self) -> Native { return internals.string(name_among(align_names, self.align)); });
    cluster_getter("baseline", [](Realm::Internals& internals, TextClusterObject const& self) -> Native {
        return internals.string(name_among(baseline_names, self.baseline));
    });
}

void install_image_data(Realm::Internals& in)
{
    js::Object* image_data = define_interface(in, "ImageData", nullptr,
        [](js::Interpreter& interp, Args args, js::Object*) -> Native {
            Realm::Internals& internals = internals_of(interp);
            if (args.size() < 2)
                return not_enough(interp, "ImageData", "ImageData", 2, args.size());
            js::Value const first = args[0];
            // The overloads are told apart by the first argument: a
            // Uint8ClampedArray is the data; anything else, another typed
            // array included, is converted to the width (WebIDL's overload
            // resolution takes the numeric one).
            if (first.is_object() && first.as_object()->class_id() == js::Object::Class::TypedArray
                && static_cast<js::TypedArrayObject*>(first.as_object())->element_type() == js::ElementType::Uint8Clamped) {
                auto* array = static_cast<js::TypedArrayObject*>(first.as_object());
                // unsigned long, as WebIDL converts one: no range enforced.
                std::optional<double> const wn = interp.to_number(args[1]);
                if (!wn)
                    return std::nullopt;
                std::optional<std::int64_t> const w = to_unsigned_long(*wn);
                std::optional<std::int64_t> h;
                if (args.size() > 2 && !args[2].is_undefined()) {
                    std::optional<double> const hn = interp.to_number(args[2]);
                    if (!hn)
                        return std::nullopt;
                    h = to_unsigned_long(*hn);
                }
                std::optional<std::optional<PixelSpace>> const named = read_image_data_settings(internals, js::argument(args, 3));
                if (!named)
                    return std::nullopt;
                std::size_t const length = array->length();
                if (length == 0)
                    return internals.throw_dom_exception("InvalidStateError", "The input data has zero elements.");
                if (length % 4 != 0)
                    return internals.throw_dom_exception("InvalidStateError", "The input data length is not a multiple of 4.");
                if (*w <= 0 || *w > 2147483647)
                    return internals.throw_dom_exception("IndexSizeError", "The source width is zero or not a number.");
                std::size_t const pixels = length / 4;
                if (pixels % static_cast<std::size_t>(*w) != 0)
                    return internals.throw_dom_exception("IndexSizeError", "The input data length is not a multiple of (4 * width).");
                std::size_t const rows = pixels / static_cast<std::size_t>(*w);
                if (h && (*h <= 0 || static_cast<std::size_t>(*h) != rows))
                    return internals.throw_dom_exception("IndexSizeError", "The input data length is not equal to (4 * width * height).");
                std::optional<ImageDataObject*> const made = new_image_data(internals, static_cast<int>(*w), static_cast<int>(rows), first);
                if (!made)
                    return std::nullopt;
                (*made)->space = named->value_or(PixelSpace::Srgb);
                return js::Value::object(*made);
            }
            // unsigned long, as WebIDL converts one: no range enforced.
            std::optional<double> const wn = interp.to_number(args[0]);
            if (!wn)
                return std::nullopt;
            std::optional<double> const hn = interp.to_number(args[1]);
            if (!hn)
                return std::nullopt;
            std::uint32_t const w = to_unsigned_long(*wn);
            std::uint32_t const h = to_unsigned_long(*hn);
            std::optional<std::optional<PixelSpace>> const named = read_image_data_settings(internals, js::argument(args, 2));
            if (!named)
                return std::nullopt;
            if (w == 0 || h == 0)
                return internals.throw_dom_exception("IndexSizeError", "The source width or height is zero.");
            if (w > 2147483647u || h > 2147483647u || static_cast<double>(w) * h > static_cast<double>(max_canvas_pixels))
                return internals.throw_dom_exception("IndexSizeError", "The ImageData is too large.");
            std::optional<ImageDataObject*> const made = new_image_data(internals, static_cast<int>(w), static_cast<int>(h));
            if (!made)
                return std::nullopt;
            (*made)->space = named->value_or(PixelSpace::Srgb);
            return js::Value::object(*made);
        },
        2);
    define_getter(in, *image_data, "width", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        auto* self = object_as<ImageDataObject>(this_value);
        if (!self)
            return interp.throw_type_error("Illegal invocation");
        return js::Value::number(self->width);
    });
    define_getter(in, *image_data, "height", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        auto* self = object_as<ImageDataObject>(this_value);
        if (!self)
            return interp.throw_type_error("Illegal invocation");
        return js::Value::number(self->height);
    });
    define_getter(in, *image_data, "data", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        auto* self = object_as<ImageDataObject>(this_value);
        if (!self)
            return interp.throw_type_error("Illegal invocation");
        return self->data;
    });
    define_getter(in, *image_data, "colorSpace", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        auto* self = object_as<ImageDataObject>(this_value);
        if (!self)
            return interp.throw_type_error("Illegal invocation");
        return internals_of(interp).string(pixel_space_name(self->space));
    });
    define_getter(in, *image_data, "pixelFormat", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        if (!object_as<ImageDataObject>(this_value))
            return interp.throw_type_error("Illegal invocation");
        return internals_of(interp).string("rgba-unorm8");
    });
}

js::Value new_image_bitmap(Realm::Internals& in, std::shared_ptr<Surface const> surface, bool clean)
{
    auto* bitmap = in.interpreter.heap().allocate<ImageBitmapObject>(in.prototype("ImageBitmap"));
    bitmap->width = surface->width;
    bitmap->height = surface->height;
    bitmap->surface = std::move(surface);
    bitmap->origin_clean = clean;
    in.interpreter.heap().grew(bitmap->surface->pixels.size());
    return js::Value::object(bitmap);
}

// createImageBitmap's crop and resize (HTML section8.10, "cropped to the source
// rectangle with formatting").
std::optional<Surface> cropped(Realm::Internals& in, Surface const& source, Args args, std::size_t options_at, bool& ok,
    Bitmap const* straight_source = nullptr, std::shared_ptr<Bitmap const>* straight_out = nullptr)
{
    js::Interpreter& interp = in.interpreter;
    ok = false;
    bool keep_straight = false;
    int sx = 0, sy = 0, sw = source.width, sh = source.height;
    if (args.size() >= 5) {
        // long, as Web IDL converts one with no range enforced: a number
        // past it wraps round and is no error.
        int v[4];
        for (std::size_t i = 0; i < 4; ++i) {
            std::optional<double> const n = interp.to_number(args[1 + i]);
            if (!n)
                return std::nullopt;
            v[i] = js::Interpreter::double_to_int32(*n);
        }
        if (v[2] == 0 || v[3] == 0) {
            interp.throw_range_error("The crop rect width and height must not be zero.");
            return std::nullopt;
        }
        sx = v[0];
        sy = v[1];
        sw = v[2];
        sh = v[3];
        if (sw < 0) {
            sx += sw;
            sw = -sw;
        }
        if (sh < 0) {
            sy += sh;
            sh = -sh;
        }
    }
    int resize_w = 0;
    int resize_h = 0;
    bool flip = false;
    bool smooth = true;
    js::Value const options = js::argument(args, options_at);
    if (options.is_object()) {
        auto const read_size = [&](std::string_view name, int& out) -> bool {
            std::optional<js::Value> const got = interp.get(*options.as_object(), interp.key(name));
            if (!got)
                return false;
            if (got->is_undefined())
                return true;
            std::optional<double> const n = interp.to_number(*got);
            if (!n)
                return false;
            if (!std::isfinite(*n) || *n < 0 || *n > 4294967295.0) {
                interp.throw_type_error("The resize size is out of range.");
                return false;
            }
            out = static_cast<int>(std::min(*n, 1e6));
            if (out == 0) {
                in.throw_dom_exception("InvalidStateError", "The resize size must not be zero.");
                return false;
            }
            return true;
        };
        std::optional<js::Value> const orientation = interp.get(*options.as_object(), interp.key("imageOrientation"));
        if (!orientation)
            return std::nullopt;
        if (!orientation->is_undefined()) {
            std::optional<std::string> const text = in.to_utf8(*orientation);
            if (!text)
                return std::nullopt;
            flip = *text == "flipY";
        }
        // premultiplyAlpha: "none" keeps the colors as the source has
        // them, for what takes the bitmap's pixels as they are (a texture).
        std::optional<js::Value> const premultiply = interp.get(*options.as_object(), interp.key("premultiplyAlpha"));
        if (!premultiply)
            return std::nullopt;
        if (!premultiply->is_undefined()) {
            std::optional<std::string> const text = in.to_utf8(*premultiply);
            if (!text)
                return std::nullopt;
            if (*text != "none" && *text != "premultiply" && *text != "default") {
                interp.throw_type_error("The provided value '" + *text + "' is not a valid enum value of type PremultiplyAlpha.");
                return std::nullopt;
            }
            keep_straight = *text == "none";
        }
        std::optional<js::Value> const quality = interp.get(*options.as_object(), interp.key("resizeQuality"));
        if (!quality)
            return std::nullopt;
        if (!quality->is_undefined()) {
            std::optional<std::string> const text = in.to_utf8(*quality);
            if (!text)
                return std::nullopt;
            smooth = *text != "pixelated";
        }
        if (!read_size("resizeHeight", resize_h) || !read_size("resizeWidth", resize_w))
            return std::nullopt;
    }
    // The size it comes to: a side the options leave out follows from the
    // other by the rectangle's proportions, and may be far larger than it.
    double area_out = 0;
    if (resize_w || resize_h) {
        double const w = resize_w ? resize_w : std::max(1.0, std::round(static_cast<double>(sw) * resize_h / sh));
        double const h = resize_h ? resize_h : std::max(1.0, std::round(static_cast<double>(sh) * resize_w / sw));
        area_out = w * h;
    }
    if (static_cast<double>(sw) * sh > static_cast<double>(max_canvas_pixels) || area_out > static_cast<double>(max_canvas_pixels)) {
        in.throw_dom_exception("InvalidStateError", "The ImageBitmap would be too large.");
        return std::nullopt;
    }
    // The rectangle resized and turned over, as the options say: of the
    // picture, and of its Display P3 copy when it has one.
    auto const shaped = [&](Surface piece) {
        if (resize_w || resize_h) {
            int const w = resize_w ? resize_w : std::max(1, static_cast<int>(std::lround(static_cast<double>(sw) * resize_h / sh)));
            int const h = resize_h ? resize_h : std::max(1, static_cast<int>(std::lround(static_cast<double>(sh) * resize_w / sw)));
            Surface resized(w, h);
            resized.space = piece.space;
            canvas::DrawState state;
            state.smoothing = smooth;
            state.composite = canvas::Composite::Copy;
            canvas::draw_image(resized, piece, 0, 0, piece.width, piece.height, 0, 0, w, h, state);
            piece = std::move(resized);
        }
        if (flip) {
            for (int y = 0; y < piece.height / 2; ++y) {
                for (int x = 0; x < piece.width * 4; ++x)
                    std::swap(piece.pixels[piece.offset(0, y) + static_cast<std::size_t>(x)],
                        piece.pixels[piece.offset(0, piece.height - 1 - y) + static_cast<std::size_t>(x)]);
            }
        }
        return piece;
    };
    Surface out = source.crop(sx, sy, sw, sh);
    std::shared_ptr<Surface const> const wide = std::move(out.wide);
    out.wide = nullptr;
    out = shaped(std::move(out));
    if (wide)
        out.wide = std::make_shared<Surface const>(shaped(Surface(*wide)));
    if (keep_straight && straight_out) {
        if (straight_source && !resize_w && !resize_h && straight_source->width() == source.width && straight_source->height() == source.height) {
            // The same rectangle of the colors as they were, turned over
            // the same way; what lies outside the source is transparent.
            auto straight = std::make_shared<Bitmap>(sw, sh, Color { 0, 0, 0, 0 });
            PixelView const from = straight_source->pixels();
            std::span<std::uint8_t> const to = straight->writable_pixels();
            for (int y = 0; y < sh; ++y) {
                int const source_y = sy + y;
                int const dest_y = flip ? sh - 1 - y : y;
                if (source_y < 0 || source_y >= source.height)
                    continue;
                for (int x = 0; x < sw; ++x) {
                    int const source_x = sx + x;
                    if (source_x < 0 || source_x >= source.width)
                        continue;
                    std::copy_n(from.begin() + (static_cast<std::ptrdiff_t>(source_y) * source.width + source_x) * 4, 4,
                        to.begin() + (static_cast<std::ptrdiff_t>(dest_y) * sw + x) * 4);
                }
            }
            *straight_out = std::move(straight);
        } else {
            *straight_out = std::make_shared<Bitmap const>(out.to_bitmap());
        }
    }
    ok = true;
    return out;
}

void install_image_bitmap(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Object* bitmap = define_interface(in, "ImageBitmap", nullptr);
    define_getter(in, *bitmap, "width", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        auto* self = object_as<ImageBitmapObject>(this_value);
        if (!self)
            return interp.throw_type_error("Illegal invocation");
        return js::Value::number(self->surface ? self->width : 0);
    });
    define_getter(in, *bitmap, "height", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        auto* self = object_as<ImageBitmapObject>(this_value);
        if (!self)
            return interp.throw_type_error("Illegal invocation");
        return js::Value::number(self->surface ? self->height : 0);
    });
    define_operation(interpreter, *bitmap, "close", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        auto* self = object_as<ImageBitmapObject>(this_value);
        if (!self)
            return interp.throw_type_error("Illegal invocation");
        self->surface.reset();
        return js::Value::undefined();
    });

    define_promise_operation(interpreter, *interpreter.global(), "createImageBitmap", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        if (args.empty())
            return not_enough(interp, "createImageBitmap", "Window", 1, 0);
        if (args.size() >= 2 && args.size() < 5 && args.size() != 2)
            return interp.throw_type_error("Failed to execute 'createImageBitmap' on 'Window': Valid arities are: [1, 2, 5, 6].");
        std::size_t const options_at = args.size() >= 5 ? 5 : 1;
        js::Value const source = args[0];
        std::shared_ptr<Surface const> picture;
        std::shared_ptr<Bitmap const> straight_source;
        bool clean = true;
        auto const reject = [&](std::string_view name, std::string_view message) -> Native {
            return rejected_promise(interp, dom_exception_value(internals, name, message));
        };
        if (auto* blob = object_as<BlobObject>(source)) {
            std::optional<Bitmap> decoded = decode_picture(blob->bytes());
            if (!decoded)
                return reject("InvalidStateError", "The source image could not be decoded.");
            picture = std::make_shared<Surface const>(Surface::from_bitmap(*decoded));
            straight_source = std::make_shared<Bitmap const>(std::move(*decoded));
        } else if (auto* image = object_as<ImageDataObject>(source)) {
            std::size_t length = 0;
            std::uint8_t const* data = image_data_bytes(*image, length);
            if (!data)
                return internals.throw_dom_exception("InvalidStateError", "The ImageData's buffer has been detached.");
            Bitmap straight(image->width, image->height, Color { 0, 0, 0, 0 });
            std::copy_n(data, std::min(length, straight.writable_pixels().size()), straight.writable_pixels().begin());
            Surface made = Surface::from_bitmap(straight);
            made.space = image->space;
            picture = std::make_shared<Surface const>(std::move(made));
            straight_source = std::make_shared<Bitmap const>(std::move(straight));
        } else {
            SourcePicture found;
            if (!source_picture(internals, source, found, "createImageBitmap"))
                return std::nullopt;
            if (!found.usable || !found.surface)
                return reject("InvalidStateError", "The source image is not decoded yet.");
            picture = found.surface;
            straight_source = found.straight;
            if (auto* given = object_as<ImageBitmapObject>(source); given && given->straight)
                straight_source = given->straight;
            clean = found.origin_clean;
        }
        if (picture->width == 0 || picture->height == 0)
            return internals.throw_dom_exception("InvalidStateError", "The source image has no pixels.");
        // colorSpaceConversion: "none": the samples as the file stored
        // them, its color profile left unread.
        if (straight_source && straight_source->unconverted && options_at < args.size() && args[options_at].is_object()) {
            std::optional<js::Value> const conversion = interp.get(*args[options_at].as_object(), interp.key("colorSpaceConversion"));
            if (!conversion)
                return std::nullopt;
            std::optional<std::string> const word = conversion->is_undefined() ? std::optional<std::string>(std::string()) : internals.to_utf8(*conversion);
            if (!word)
                return std::nullopt;
            if (*word == "none") {
                straight_source = straight_source->unconverted;
                picture = std::make_shared<Surface const>(Surface::from_bitmap(*straight_source));
            }
        }
        // imageOrientation: "none", as the engines read it: the picture as
        // it was stored, the turn its Exif block asked for not made.
        if (straight_source && straight_source->natural.orientation > 1 && clean && options_at < args.size() && args[options_at].is_object()) {
            std::optional<js::Value> const orientation = interp.get(*args[options_at].as_object(), interp.key("imageOrientation"));
            if (!orientation)
                return std::nullopt;
            std::optional<std::string> const word = orientation->is_undefined() ? std::optional<std::string>(std::string()) : internals.to_utf8(*orientation);
            if (!word)
                return std::nullopt;
            if (*word == "none") {
                straight_source = as_stored(straight_source);
                picture = std::make_shared<Surface const>(Surface::from_bitmap(*straight_source));
            }
        }
        bool ok = false;
        std::shared_ptr<Bitmap const> straight_result;
        std::optional<Surface> result = cropped(internals, *picture, args, options_at, ok, straight_source.get(), &straight_result);
        if (!result)
            return std::nullopt;
        js::Interpreter::Roots const roots(interp);
        js::Value const made = new_image_bitmap(internals, std::make_shared<Surface const>(std::move(*result)), clean);
        interp.root(made);
        auto* const bitmap_object = static_cast<ImageBitmapObject*>(made.as_object());
        bitmap_object->straight = std::move(straight_result);
        // The whole of a picture its Exif block turned, as it is: the turn
        // stays on record, for a canvas that asks for it as it was stored.
        if (straight_source && straight_source->natural.orientation > 1 && bitmap_object->surface
            && bitmap_object->surface->width == picture->width && bitmap_object->surface->height == picture->height
            && bitmap_object->surface->pixels == picture->pixels)
            bitmap_object->turned = straight_source;
        // The bitmap is made "in parallel" (HTML §8.10): the promise is
        // resolved by a task, never within the script that asked.
        std::optional<js::PromiseCapability> const capability
            = js::new_promise_capability(interp, js::Value::object(interp.intrinsics().promise_constructor));
        if (!capability)
            return std::nullopt;
        interp.root(capability->promise);
        auto resolve = std::make_shared<js::Persistent>(interp.heap(), capability->resolve);
        auto held = std::make_shared<js::Persistent>(interp.heap(), made);
        internals.post_task([&internals, resolve, held] {
            Realm::Internals::Entry const entry(internals);
            js::Interpreter::Roots const task_roots(internals.interpreter);
            js::Value const arguments[1] = { held->value() };
            (void)internals.interpreter.call(resolve->value(), js::Value::undefined(), arguments);
        });
        return capability->promise;
    });
}

// --- The canvas element ------------------------------------------------------------------

Native context_of(Realm::Internals& in, CanvasStateObject& state, std::string_view id, Args args);

Native get_context(Realm::Internals& in, dom::Element& element, Args args)
{
    js::Interpreter& interp = in.interpreter;
    if (args.empty())
        return not_enough(interp, "getContext", "HTMLCanvasElement", 1, 0);
    std::optional<std::string> const id = in.to_utf8(args[0]);
    if (!id)
        return std::nullopt;
    CanvasStateObject& state = state_of(in, element);
    if (state.placeholder)
        return in.throw_dom_exception("InvalidStateError",
            "Failed to execute 'getContext' on 'HTMLCanvasElement': Cannot get context from a canvas that has transferred its control to offscreen.");
    if (state.bitmap_renderer && *id != "bitmaprenderer")
        return js::Value::null();
    if (is_webgl_context_id(*id)) {
        // A canvas has one kind of context for good: one drawn on in 2D
        // answers null for WebGL.
        if (state.context)
            return js::Value::null();
        bool const first = state.webgl == nullptr;
        Native const context = webgl_context_for(in, element, state.webgl, *id, js::argument(args, 1));
        if (context && first && state.webgl) {
            // The bitmap is the drawing buffer's size from here on, and
            // the canvas is one the host is shown.
            std::pair<int, int> const size = webgl_buffer_size(*state.webgl);
            state.take_surface(std::make_shared<Surface>(size.first, size.second));
            touched(in, state);
            state.blank = state.painted;
        }
        return context;
    }
    return context_of(in, state, *id, args);
}

// getContext's other kinds, for an element and for an OffscreenCanvas.
Native context_of(Realm::Internals& in, CanvasStateObject& state, std::string_view id, Args args)
{
    js::Interpreter& interp = in.interpreter;
    if (id == "bitmaprenderer" && !state.webgl && !state.context) {
        if (state.bitmap_renderer)
            return js::Value::object(state.bitmap_renderer);
        bool alpha = true;
        if (js::Value const options = js::argument(args, 1); options.is_object()) {
            std::optional<js::Value> const got = interp.get(*options.as_object(), interp.key("alpha"));
            if (!got)
                return std::nullopt;
            alpha = got->is_undefined() || js::Interpreter::to_boolean(*got);
        }
        state.bitmap_renderer = interp.heap().allocate<BitmapRendererObject>(in.prototype("ImageBitmapRenderingContext"), state);
        state.opaque = !alpha;
        surface_of(state);
        touched(in, state);
        state.blank = state.painted;
        return js::Value::object(state.bitmap_renderer);
    }
    if (id != "2d" || state.webgl || state.bitmap_renderer) {
        // A canvas that has a context answers null for any other kind,
        // and an id this engine makes no context for leaves the canvas
        // without one, free to make one later.
        return js::Value::null();
    }
    if (state.context)
        return js::Value::object(state.context);
    // The settings dictionary's members, read in order.
    bool alpha = true;
    bool will_read = false;
    bool desynchronized = false;
    PixelSpace color_space = PixelSpace::Srgb;
    bool float16 = false;
    js::Value const options = js::argument(args, 1);
    if (options.is_object()) {
        for (auto const& [name, out] : { std::pair<char const*, bool*> { "alpha", &alpha }, std::pair<char const*, bool*> { "desynchronized", &desynchronized },
                 std::pair<char const*, bool*> { "willReadFrequently", &will_read } }) {
            std::optional<js::Value> const got = interp.get(*options.as_object(), interp.key(name));
            if (!got)
                return std::nullopt;
            if (!got->is_undefined())
                *out = js::Interpreter::to_boolean(*got);
        }
        std::optional<js::Value> const space = interp.get(*options.as_object(), interp.key("colorSpace"));
        if (!space)
            return std::nullopt;
        if (!space->is_undefined()) {
            std::optional<std::string> const text = in.to_utf8(*space);
            if (!text)
                return std::nullopt;
            std::optional<PixelSpace> const named = pixel_space_named(*text);
            if (!named)
                return interp.throw_type_error("The provided value '" + *text + "' is not a valid enum value of type PredefinedColorSpace.");
            color_space = *named;
        }
        std::optional<js::Value> const type = interp.get(*options.as_object(), interp.key("colorType"));
        if (!type)
            return std::nullopt;
        if (!type->is_undefined()) {
            std::optional<std::string> const text = in.to_utf8(*type);
            if (!text)
                return std::nullopt;
            if (*text != "unorm8" && *text != "float16")
                return interp.throw_type_error("The provided value '" + *text + "' is not a valid enum value of type CanvasColorType.");
            float16 = *text == "float16";
        }
    }
    state.space = color_space;
    state.float16 = float16;
    ContextObject* made = nullptr;
    {
        js::Heap::NoCollect const no_collect(interp.heap());
        made = interp.heap().allocate<ContextObject>(in.prototype(state.offscreen ? "OffscreenCanvasRenderingContext2D" : "CanvasRenderingContext2D"), state);
        state.context = made;
    }
    made->alpha = alpha;
    made->will_read_frequently = will_read;
    made->desynchronized = desynchronized;
    state.opaque = !alpha;
    surface_of(state);
    touched(in, state);
    state.blank = state.painted;
    return js::Value::object(made);
}

Native to_data_url(Realm::Internals& in, dom::Element& element, Args args)
{
    std::optional<CanvasFormat> const format = canvas_format(in, js::argument(args, 0), js::argument(args, 1));
    if (!format)
        return std::nullopt;
    CanvasStateObject& state = state_of(in, element);
    if (!state.origin_clean)
        return in.throw_dom_exception("SecurityError", "Tainted canvases may not be exported.");
    if (layers_open(state))
        return throw_layers_open(in, "toDataURL");
    bring_webgl(in, state);
    Surface const& surface = surface_of(state);
    if (surface.width == 0 || surface.height == 0)
        return in.string("data:,");
    std::vector<std::uint8_t> const file = state.webgl && state.webgl_straight ? encode_canvas(*state.webgl_straight, *format) : encode_canvas(surface.to_bitmap(), *format);
    if (file.empty())
        return in.string("data:,");
    return in.string(std::string("data:") + format->type() + ";base64," + base64_encode(file));
}

Native to_blob(Realm::Internals& in, dom::Element& element, Args args)
{
    js::Interpreter& interp = in.interpreter;
    if (args.empty())
        return not_enough(interp, "toBlob", "HTMLCanvasElement", 1, 0);
    if (!js::Interpreter::is_callable(args[0]))
        return interp.throw_type_error("Failed to execute 'toBlob' on 'HTMLCanvasElement': parameter 1 is not of type 'BlobCallback'.");
    std::optional<CanvasFormat> const format = canvas_format(in, js::argument(args, 1), js::argument(args, 2));
    if (!format)
        return std::nullopt;
    CanvasStateObject& state = state_of(in, element);
    if (!state.origin_clean)
        return in.throw_dom_exception("SecurityError", "Tainted canvases may not be exported.");
    if (layers_open(state))
        return throw_layers_open(in, "toBlob");
    bring_webgl(in, state);
    Surface const& surface = surface_of(state);
    std::vector<std::uint8_t> file;
    if (surface.width > 0 && surface.height > 0)
        file = state.webgl && state.webgl_straight ? encode_canvas(*state.webgl_straight, *format) : encode_canvas(surface.to_bitmap(), *format);
    auto callback = std::make_shared<js::Persistent>(interp.heap(), args[0]);
    in.post_task([&in, callback, type = format->type(), file = std::move(file)]() mutable {
        Realm::Internals::Entry const entry(in);
        js::Interpreter::Roots const roots(in.interpreter);
        js::Value blob = js::Value::null();
        if (!file.empty()) {
            blob = js::Value::object(new_blob(in, std::move(file), type));
            in.interpreter.root(blob);
        }
        js::Value const arguments[] = { blob };
        in.call_reporting(callback->value(), js::Value::undefined(), arguments, "toBlob callback");
    });
    return js::Value::undefined();
}

// --- OffscreenCanvas ----------------------------------------------------------------------

OffscreenCanvasObject* new_offscreen(Realm::Internals& in, double width, double height, std::shared_ptr<CanvasPlaceholder> placeholder)
{
    js::Heap& heap = in.interpreter.heap();
    js::Heap::NoCollect const no_collect(heap);
    auto* const canvas = heap.allocate<OffscreenCanvasObject>(in.prototype("OffscreenCanvas"));
    canvas->width = width;
    canvas->height = height;
    canvas->placeholder = std::move(placeholder);
    canvas->state = heap.allocate<CanvasStateObject>(nullptr, canvas);
    return canvas;
}

// [EnforceRange] unsigned long long.
std::optional<double> canvas_length(js::Interpreter& interp, js::Value const& value)
{
    std::optional<double> const number = interp.to_number(value);
    if (!number)
        return std::nullopt;
    double const whole = std::trunc(*number);
    if (!std::isfinite(*number) || whole < 0 || whole > 9007199254740991.0) {
        interp.throw_type_error("Value is outside the 'unsigned long long' value range.");
        return std::nullopt;
    }
    return whole + 0.0;
}

Native set_dimension(Realm::Internals& in, dom::Element& element, std::string_view name, int fallback, js::Value const& value)
{
    std::optional<double> const number = in.interpreter.to_number(value);
    if (!number)
        return std::nullopt;
    if (state_of(in, element).placeholder)
        return in.throw_dom_exception("InvalidStateError",
            "Failed to set the '" + std::string(name) + "' property on 'HTMLCanvasElement': Cannot resize canvas after call to transferControlToOffscreen().");
    std::uint32_t const length = to_unsigned_long(*number);
    set_attribute(in, element, name, std::to_string(length > 2147483647u ? static_cast<std::uint32_t>(fallback) : length));
    return js::Value::undefined();
}

Native transfer_control(Realm::Internals& in, dom::Element& element, Args)
{
    CanvasStateObject& state = state_of(in, element);
    if (state.placeholder)
        return in.throw_dom_exception("InvalidStateError",
            "Failed to execute 'transferControlToOffscreen' on 'HTMLCanvasElement': Cannot transfer control from a canvas for more than one time.");
    if (state.context || state.webgl || state.bitmap_renderer)
        return in.throw_dom_exception("InvalidStateError",
            "Failed to execute 'transferControlToOffscreen' on 'HTMLCanvasElement': Cannot transfer control from a canvas that has a rendering context.");
    auto const [width, height] = canvas_size(element);
    auto placeholder = std::make_shared<CanvasPlaceholder>();
    placeholder->wake = in.agent.wake_loop;
    state.placeholder = placeholder;
    surface_of(state);
    touched(in, state);
    return js::Value::object(new_offscreen(in, width, height, std::move(placeholder)));
}

// The bitmap of an OffscreenCanvas thrown away for a clear one of its size,
// its 2D context with it as it was when made.
void clear_offscreen(Realm::Internals& in, OffscreenCanvasObject& canvas)
{
    CanvasStateObject& state = *canvas.state;
    state.surface.reset();
    state.origin_clean = true;
    if (state.context)
        reset_context(*state.context);
    if (state.context || state.bitmap_renderer) {
        surface_of(state);
        touched(in, state);
    }
}

void install_offscreen(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Object* const renderer = define_interface(in, "ImageBitmapRenderingContext", nullptr);
    define_getter(in, *renderer, "canvas", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        auto* const self = object_as<BitmapRendererObject>(this_value);
        return self ? Native(canvas_of(*self->owner)) : interp.throw_type_error("Illegal invocation");
    });
    define_operation(interpreter, *renderer, "transferFromImageBitmap", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        auto* const self = object_as<BitmapRendererObject>(this_value);
        if (!self)
            return interp.throw_type_error("Illegal invocation");
        if (args.empty())
            return not_enough(interp, "transferFromImageBitmap", "ImageBitmapRenderingContext", 1, 0);
        CanvasStateObject& state = *self->owner;
        if (args[0].is_nullish()) {
            state.surface.reset();
            state.origin_clean = true;
            surface_of(state);
            touched(internals, state);
            return js::Value::undefined();
        }
        auto* const bitmap = object_as<ImageBitmapObject>(args[0]);
        if (!bitmap)
            return interp.throw_type_error("Failed to execute 'transferFromImageBitmap' on 'ImageBitmapRenderingContext': parameter 1 is not of type 'ImageBitmap'.");
        if (!bitmap->surface)
            return internals.throw_dom_exception("InvalidStateError", "The input ImageBitmap has been detached.");
        state.take_surface(std::make_shared<Surface>(*bitmap->surface));
        state.origin_clean = bitmap->origin_clean;
        close_image_bitmap(*bitmap);
        touched(internals, state);
        return js::Value::undefined();
    });

    js::Object* const canvas = define_interface(in, "OffscreenCanvas", in.prototype("EventTarget"),
        [](js::Interpreter& interp, Args args, js::Object*) -> Native {
            if (args.size() < 2)
                return not_enough(interp, "OffscreenCanvas", "OffscreenCanvas", 2, args.size());
            std::optional<double> const width = canvas_length(interp, args[0]);
            std::optional<double> const height = width ? canvas_length(interp, args[1]) : std::nullopt;
            if (!height)
                return std::nullopt;
            return js::Value::object(new_offscreen(internals_of(interp), *width, *height, nullptr));
        },
        2);
    for (auto const& [name, member] : { std::pair { "width", &OffscreenCanvasObject::width }, std::pair { "height", &OffscreenCanvasObject::height } }) {
        define_getter(
            in, *canvas, name,
            [member](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                auto* const self = object_as<OffscreenCanvasObject>(this_value);
                return self ? Native(js::Value::number(self->*member)) : interp.throw_type_error("Illegal invocation");
            },
            [member](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                auto* const self = object_as<OffscreenCanvasObject>(this_value);
                if (!self)
                    return interp.throw_type_error("Illegal invocation");
                std::optional<double> const length = canvas_length(interp, js::argument(args, 0));
                if (!length)
                    return std::nullopt;
                if (self->detached)
                    return js::Value::undefined();
                self->*member = *length;
                clear_offscreen(internals_of(interp), *self);
                return js::Value::undefined();
            });
    }
    define_operation(interpreter, *canvas, "getContext", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        auto* const self = object_as<OffscreenCanvasObject>(this_value);
        if (!self)
            return interp.throw_type_error("Illegal invocation");
        if (args.empty())
            return not_enough(interp, "getContext", "OffscreenCanvas", 1, 0);
        std::optional<std::string> const id = internals.to_utf8(args[0]);
        if (!id)
            return std::nullopt;
        // OffscreenRenderingContextId, an enumeration: another word is an error.
        if (*id != "2d" && *id != "bitmaprenderer" && *id != "webgl" && *id != "webgl2" && *id != "webgpu")
            return interp.throw_type_error("Failed to execute 'getContext' on 'OffscreenCanvas': The provided value '" + *id
                + "' is not a valid enum value of type OffscreenRenderingContextType.");
        if (self->detached)
            return internals.throw_dom_exception("InvalidStateError", "Failed to execute 'getContext' on 'OffscreenCanvas': OffscreenCanvas object is detached.");
        return context_of(internals, *self->state, *id, args);
    });
    define_operation(interpreter, *canvas, "transferToImageBitmap", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        auto* const self = object_as<OffscreenCanvasObject>(this_value);
        if (!self)
            return interp.throw_type_error("Illegal invocation");
        if (self->detached)
            return internals.throw_dom_exception("InvalidStateError", "Cannot transfer an ImageBitmap from a detached OffscreenCanvas");
        CanvasStateObject& state = *self->state;
        if (!state.context && !state.bitmap_renderer)
            return internals.throw_dom_exception("InvalidStateError", "Cannot transfer an ImageBitmap from an OffscreenCanvas with no context");
        if (layers_open(state))
            return throw_layers_open(internals, "transferToImageBitmap");
        surface_of(state);
        std::shared_ptr<Surface const> const taken = std::exchange(state.surface, nullptr);
        js::Value const bitmap = new_image_bitmap(internals, taken, state.origin_clean);
        surface_of(state);
        touched(internals, state);
        return bitmap;
    });
    define_promise_operation(interpreter, *canvas, "convertToBlob", 0, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        auto* const self = object_as<OffscreenCanvasObject>(this_value);
        if (!self)
            return interp.throw_type_error("Illegal invocation");
        // ImageEncodeOptions' members, read in order.
        js::Value const options = js::argument(args, 0);
        if (!options.is_nullish() && !options.is_object())
            return interp.throw_type_error("Failed to execute 'convertToBlob' on 'OffscreenCanvas': The provided value is not of type 'ImageEncodeOptions'.");
        CanvasFormat format;
        if (options.is_object()) {
            js::Value quality = js::Value::undefined();
            std::optional<js::Value> const asked = interp.get(*options.as_object(), interp.key("quality"));
            if (!asked)
                return std::nullopt;
            if (!asked->is_undefined()) {
                std::optional<double> const number = interp.to_number(*asked);
                if (!number)
                    return std::nullopt;
                quality = js::Value::number(*number);
            }
            std::optional<js::Value> const type = interp.get(*options.as_object(), interp.key("type"));
            std::optional<CanvasFormat> const wanted = type ? canvas_format(internals, *type, quality) : std::nullopt;
            if (!wanted)
                return std::nullopt;
            format = *wanted;
        }
        if (self->detached)
            return internals.throw_dom_exception("InvalidStateError", "OffscreenCanvas object is detached.");
        if (!self->state->origin_clean)
            return internals.throw_dom_exception("SecurityError", "Tainted OffscreenCanvas may not be exported.");
        if (layers_open(*self->state))
            return throw_layers_open(internals, "convertToBlob");
        Surface const& surface = surface_of(*self->state);
        if (surface.width == 0 || surface.height == 0)
            return internals.throw_dom_exception("IndexSizeError", "The size of the OffscreenCanvas is zero.");
        std::vector<std::uint8_t> file = encode_canvas(surface.to_bitmap(), format);
        if (file.empty())
            return internals.throw_dom_exception("EncodingError", "The OffscreenCanvas could not be encoded.");
        js::Interpreter::Roots const roots(interp);
        std::optional<js::PromiseCapability> const capability
            = js::new_promise_capability(interp, js::Value::object(interp.intrinsics().promise_constructor));
        if (!capability)
            return std::nullopt;
        interp.root(capability->promise);
        auto resolve = std::make_shared<js::Persistent>(interp.heap(), capability->resolve);
        internals.post_task([&internals, resolve, type = format.type(), file = std::move(file)]() mutable {
            Realm::Internals::Entry const entry(internals);
            js::Interpreter::Roots const task_roots(internals.interpreter);
            js::Value const arguments[1] = { js::Value::object(new_blob(internals, std::move(file), type)) };
            internals.interpreter.root(arguments[0]);
            (void)internals.interpreter.call(resolve->value(), js::Value::undefined(), arguments);
        });
        return capability->promise;
    });
    static constexpr std::string_view events[] = { "contextlost", "contextrestored" };
    define_event_handlers(in, *canvas, events);
}

} // namespace

void install_canvas(Realm::Internals& in)
{
    js::Object* canvas_proto = in.prototype("HTMLCanvasElement");
    if (canvas_proto) {
        js::Object& canvas = *canvas_proto;
        element_method(in, canvas, "getContext", 1, get_context);
        element_method(in, canvas, "toDataURL", 0, to_data_url);
        element_method(in, canvas, "toBlob", 1, to_blob);
        element_method(in, canvas, "transferControlToOffscreen", 0, transfer_control);
        // Reflected as unsigned longs, but by a canvas whose control has
        // gone to an OffscreenCanvas, whose size is that one's to change.
        element_accessor(
            in, canvas, "width", [](Realm::Internals&, dom::Element& e) -> Native { return js::Value::number(canvas_size(e).first); },
            [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native { return set_dimension(internals, e, "width", 300, value); });
        element_accessor(
            in, canvas, "height", [](Realm::Internals&, dom::Element& e) -> Native { return js::Value::number(canvas_size(e).second); },
            [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native { return set_dimension(internals, e, "height", 150, value); });
        install_context(in, false);
    }
    install_context(in, true);
    install_gradient_pattern_path(in);
    install_image_data(in);
    install_image_bitmap(in);
    install_offscreen(in);
}

void size_placeholder_canvases(Realm::Internals& in)
{
    for (std::size_t i = 0; i < in.canvases.size(); ++i) {
        auto& state = static_cast<CanvasStateObject&>(*in.canvases[i]);
        dom::Element* const element = state.placeholder ? canvas_element(state) : nullptr;
        if (!element)
            continue;
        std::optional<std::pair<int, int>> size;
        {
            std::lock_guard<std::mutex> const lock(state.placeholder->mutex);
            if (state.placeholder->painted != 0)
                size = state.placeholder->size;
        }
        if (!size || *size == canvas_size(*element))
            continue;
        set_attribute(in, *element, "width", std::to_string(size->first));
        set_attribute(in, *element, "height", std::to_string(size->second));
    }
}

void show_offscreen_canvases(Realm::Internals& in)
{
    if (in.offscreen_canvases_drawn.empty())
        return;
    std::vector<js::Object*> const drawn = std::exchange(in.offscreen_canvases_drawn, {});
    for (js::Object* const object : drawn) {
        auto& canvas = static_cast<OffscreenCanvasObject&>(*object);
        canvas.waiting = false;
        if (canvas.detached || !canvas.placeholder)
            continue;
        Surface const& surface = surface_of(*canvas.state);
        auto picture = surface.width == 0 || surface.height == 0 ? nullptr : std::make_shared<Bitmap const>(surface.to_srgb_bitmap());
        std::function<void()> wake;
        {
            std::lock_guard<std::mutex> const lock(canvas.placeholder->mutex);
            canvas.placeholder->picture = std::move(picture);
            canvas.placeholder->origin_clean = canvas.state->origin_clean;
            canvas.placeholder->size = offscreen_size(canvas);
            ++canvas.placeholder->painted;
            wake = canvas.placeholder->wake;
        }
        if (wake)
            wake();
    }
}

std::optional<OffscreenCanvasCopy> offscreen_canvas_copy(js::Object const& object)
{
    auto const* const canvas = dynamic_cast<OffscreenCanvasObject const*>(&object);
    if (!canvas)
        return std::nullopt;
    OffscreenCanvasCopy copy;
    copy.width = canvas->width;
    copy.height = canvas->height;
    copy.placeholder = canvas->placeholder;
    copy.detached = canvas->detached;
    copy.has_context = canvas->state->context || canvas->state->webgl || canvas->state->bitmap_renderer;
    return copy;
}

js::Value offscreen_canvas_from_copy(Realm::Internals& in, OffscreenCanvasCopy const& copy)
{
    return js::Value::object(new_offscreen(in, copy.width, copy.height, copy.placeholder));
}

void detach_offscreen_canvas(js::Object& object)
{
    if (auto* const canvas = dynamic_cast<OffscreenCanvasObject*>(&object)) {
        canvas->detached = true;
        canvas->width = 0;
        canvas->height = 0;
        canvas->placeholder.reset();
        canvas->state->surface.reset();
    }
}

void canvas_size_changed(Realm::Internals& in, dom::Element& element)
{
    NodeWrapper* wrapper = element.wrapper ? dynamic_cast<NodeWrapper*>(element.wrapper) : nullptr;
    if (!wrapper)
        return;
    auto* state = static_cast<CanvasStateObject*>(wrapper->same_object("canvas state"));
    if (!state || state->placeholder)
        return;
    if (state->webgl) {
        // A new drawing buffer, cleared, at the size the context can make
        // it; the bitmap follows when it is next read.
        std::pair<int, int> const size = canvas_size(element);
        webgl_canvas_resized(in, *state->webgl, size.first, size.second);
        std::pair<int, int> made = webgl_buffer_size(*state->webgl);
        // A lost context has no buffer: the bitmap is the canvas's size.
        if (made.first <= 0 || made.second <= 0)
            made = { std::min(size.first, 4096), std::min(size.second, 4096) };
        // Set to the size it had, the buffer was kept, and so is its picture.
        if (state->surface && state->surface->width == made.first && state->surface->height == made.second && !webgl_changed(*state->webgl))
            return;
        state->webgl_straight.reset();
        state->take_surface(std::make_shared<Surface>(made.first, made.second));
        touched(in, *state);
        return;
    }
    state->take_surface(make_surface(canvas_size(element)));
    if (state->context)
        reset_context(*state->context);
    touched(in, *state);
}

Native texture_picture(Realm::Internals& in, js::Value const& source, TexturePicture& out, std::string_view method, std::string_view interface)
{
    out = TexturePicture {};
    if (auto* image = object_as<ImageDataObject>(source)) {
        std::size_t length = 0;
        std::uint8_t const* const data = image_data_bytes(*image, length);
        if (!data)
            return in.throw_dom_exception("InvalidStateError", "The ImageData's buffer has been detached.");
        out.width = image->width;
        out.height = image->height;
        auto const copied = std::make_shared<std::vector<std::uint8_t> const>(data, data + length);
        out.pixels = PixelView(copied->data(), copied->size());
        out.kept = copied;
        out.usable = length == static_cast<std::size_t>(image->width) * static_cast<std::size_t>(image->height) * 4;
        return js::Value::undefined();
    }
    bool const known = object_as<ImageBitmapObject>(source) != nullptr || object_as<OffscreenCanvasObject>(source) != nullptr;
    NodeWrapper* const wrapper = known ? nullptr : in.wrapper_of(source);
    bool const element = wrapper && wrapper->node().is_element();
    if (!known && !(element && (static_cast<dom::Element&>(wrapper->node()).is_html("img") || static_cast<dom::Element&>(wrapper->node()).is_html("canvas")
                                   || static_cast<dom::Element&>(wrapper->node()).is_html("video"))))
        return in.interpreter.throw_type_error("Failed to execute '" + std::string(method) + "' on '" + std::string(interface)
            + "': The provided value is not a picture a texture can be made of.");
    SourcePicture found;
    if (!source_picture(in, source, found, method))
        return std::nullopt;
    out.origin_clean = found.origin_clean;
    if (!found.usable || !found.surface)
        return js::Value::undefined();
    out.usable = true;
    if (auto* bitmap = object_as<ImageBitmapObject>(source)) {
        // An ImageBitmap's pixels are a texture's as they stand: which way
        // up and whether multiplied by alpha were settled when it was made.
        out.as_is = true;
        found.straight = bitmap->straight; // (null unless it was made unmultiplied)
    }
    if (found.straight) {
        out.width = found.straight->width();
        out.height = found.straight->height();
        out.pixels = found.straight->pixels();
        out.kept = found.straight;
        return js::Value::undefined();
    }
    out.width = found.surface->width;
    out.height = found.surface->height;
    out.pixels = PixelView(found.surface->pixels.data(), found.surface->pixels.size());
    out.kept = found.surface;
    out.premultiplied = true;
    return js::Value::undefined();
}

std::vector<VideoFrame> canvas_frames(Realm::Internals& in)
{
    show_offscreen_canvases(in);
    // The tree changed since the list was made: the canvases in it now,
    // any of them drawn on while out of it included.
    if (in.canvases_found_at != in.mutations) {
        in.canvases_found_at = in.mutations;
        for (js::Object* object : in.canvases)
            static_cast<CanvasStateObject*>(object)->listed = false;
        in.canvases.clear();
        auto const visit = [&](auto const& self, dom::Node& node) -> void {
            if (node.is_element()) {
                auto& element = static_cast<dom::Element&>(node);
                if (element.is_html("canvas") && element.wrapper) {
                    if (auto* wrapper = dynamic_cast<NodeWrapper*>(element.wrapper)) {
                        if (auto* state = static_cast<CanvasStateObject*>(wrapper->same_object("canvas state")); state && (state->surface || state->placeholder)) {
                            state->listed = true;
                            in.canvases.push_back(state);
                        }
                    }
                }
            }
            for (dom::Node* child : node.children())
                self(self, *child);
        };
        visit(visit, *in.document);
    }
    std::vector<VideoFrame> frames;
    for (js::Object* object : in.canvases) {
        auto& state = *static_cast<CanvasStateObject*>(object);
        dom::Element* element = canvas_element(state);
        if (!element || &element->root() != in.document)
            continue;
        if (state.placeholder)
            bring_webgl(in, state);
        if (!state.surface)
            continue;
        // What a WebGL context drew since the canvas was last shown is
        // taken now, and its drawing buffer cleared as one shown is. A
        // buffer that was only cleared so is no new picture: the host
        // keeps the one it has.
        bool const drawn = state.webgl && webgl_drawn(*state.webgl);
        if (drawn)
            bring_webgl(in, state);
        Surface const& surface = *state.surface;
        if (state.presented_at != state.painted || drawn) {
            state.presented_at = state.painted;
            if (surface.width == 0 || surface.height == 0) {
                state.presented.reset();
            } else if (state.presented && state.presented->width() == surface.width && state.presented->height() == surface.height) {
                *state.presented = surface.to_srgb_bitmap();
                ++state.frames;
            } else {
                state.presented = std::make_shared<Bitmap>(surface.to_srgb_bitmap());
                ++state.shape;
            }
        }
        if (drawn)
            webgl_shown(in, *state.webgl);
        if (state.presented)
            frames.push_back({ element, state.presented, state.shape, state.frames, nullptr, true });
    }
    return frames;
}

namespace {

// A canvas seen as a camera (Media Capture from DOM Elements §4.1): a frame
// each time it is found drawn on, no more often than was asked. It is
// looked at from the page's own thread, by whoever plays the track, and
// the track keeps the canvas.
class CanvasCamera final : public platform::Camera {
public:
    CanvasCamera(Realm::Internals& in, CanvasStateObject& state, std::optional<double> rate)
        : m_in(in)
        , m_alive(in.alive)
        , m_state(state)
        , m_rate(rate)
    {
    }

    Frame latest() override
    {
        if (m_alive.expired())
            return m_frame;
        bring_webgl(m_in, m_state);
        // (Nothing has been drawn on it yet: no frame, not a blank one.)
        if (!m_state.surface || m_state.painted == m_state.blank || m_state.painted == m_painted || m_state.surface->width <= 0 || m_state.surface->height <= 0)
            return m_frame;
        double const now = m_in.now();
        if (m_rate && (*m_rate == 0 ? !m_asked : !m_asked && now - m_at < 1000 / *m_rate))
            return m_frame;
        m_asked = false;
        m_painted = m_state.painted;
        m_at = now;
        m_frame.serial++;
        // What a page may not read, it may not send either: black in its place.
        m_frame.picture = m_state.origin_clean ? std::make_shared<Bitmap>(m_state.surface->to_srgb_bitmap())
                                               : std::make_shared<Bitmap>(m_state.surface->width, m_state.surface->height, Color::rgb(0, 0, 0));
        return m_frame;
    }

    platform::CameraMode mode() const override
    {
        return { m_state.surface ? m_state.surface->width : 0, m_state.surface ? m_state.surface->height : 0, m_rate.value_or(60) };
    }
    bool ok() const override { return true; }
    void ask()
    {
        m_asked = true;
        m_painted = 0; // the same picture again, when nothing has changed
    }

private:
    Realm::Internals& m_in;
    std::weak_ptr<bool> m_alive;
    CanvasStateObject& m_state;
    std::optional<double> m_rate;
    std::uint64_t m_painted = 0;
    bool m_asked = false;
    double m_at = -1e12;
    Frame m_frame;
};

}

std::optional<CanvasCapture> capture_canvas(Realm::Internals& in, dom::Element& canvas, std::optional<double> rate)
{
    CanvasStateObject& state = state_of(in, canvas);
    bring_webgl(in, state);
    if (!state.origin_clean)
        return std::nullopt;
    auto camera = std::make_shared<CanvasCamera>(in, state, rate);
    return CanvasCapture { camera, [camera] { camera->ask(); } };
}

void trace_canvases(Realm::Internals const& in, js::Tracer& tracer)
{
    for (js::Object* const canvas : in.offscreen_canvases_drawn)
        tracer.visit(canvas);
}

// The list of canvases drawn on keeps none: one in the document is kept by
// its element, and one a script made, drew on and dropped goes, bitmap and
// all.
void forget_canvases(Realm::Internals& in)
{
    std::erase_if(in.canvases, [](js::Object const* state) { return !state->marked(); });
}

bool image_fetch_pending(Realm::Internals& in, dom::Element& image)
{
    auto const* const picture = static_cast<PictureObject const*>(wrapper_for(in, image).same_object("canvas picture"));
    return picture != nullptr && !picture->pending.empty() && picture->source != picture->pending;
}

std::optional<std::pair<int, int>> realm_picture_size(Realm::Internals& in, dom::Element& image)
{
    auto const* const picture = static_cast<PictureObject const*>(wrapper_for(in, image).same_object("canvas picture"));
    if (picture == nullptr || !picture->surface || (!picture->pending.empty() && picture->source != picture->pending))
        return std::nullopt;
    return std::pair { picture->surface->width, picture->surface->height };
}

namespace {

// An <img>'s load is over: its event, and what decode() calls waited for.
void settle_picture(Realm::Internals& in, js::Value const& image, bool broken)
{
    auto* const picture = static_cast<PictureObject*>(in.wrapper_of(image)->same_object("canvas picture"));
    picture->pending.clear();
    picture->settled = true;
    EventObject* event = in.new_event("Event", broken ? "error" : "load", false, false);
    in.interpreter.root(js::Value::object(event));
    event->is_trusted = true;
    in.dispatch(*event, image.as_object());
    settle_image_decodes(in, image, !broken);
}

// Whether the picture waits until it is near what is seen (HTML §2.5.7): the
// load event does not wait for it in its turn.
bool lazy_picture(dom::Element const& image)
{
    dom::Attr const* const loading = image.is_html("img") ? image.find_attribute("loading") : nullptr;
    return loading && ascii_ci_equals(loading->value, "lazy");
}

// A picture on its way holds up the load event of its document (HTML
// §4.8.4.3.4), in the document or not: one that is over, however it went, is
// counted off as this goes, unless what comes next took it on.
struct PictureHold {
    Realm::Internals& in;
    std::uint64_t generation;
    bool mine;
    ~PictureHold()
    {
        if (!mine || generation != in.load_generation)
            return;
        --in.load_holds;
        in.load_settled();
    }
};

}

void image_source_changed(Realm::Internals& in, dom::Element& image)
{
    // What decode() calls wait for is no longer coming (HTML §4.8.4.3.4,
    // "update the image data": the pending request is replaced).
    settle_image_decodes(in, js::Value::object(&wrapper_for(in, image)), false);
    // An image in the document of a host that fetches pictures is the
    // host's to load, and to tell the realm of (Realm::resource_settled).
    if (in.hooks.image_state && &image.root() == in.document)
        return;
    // Only this realm's own document's images: one of a frame's document,
    // written to from here, is the frame's.
    if (&image.document() != in.document)
        return;
    // The picture its src, srcset, sizes and <picture> sources choose for
    // this viewport, as the host chooses one in the document.
    std::optional<ui::ImageSource> const chosen = ui::select_image_source(image, &in.base_url(), media_context(in));
    if (!chosen && !names_picture(image))
        return;
    std::string const key = chosen ? chosen->url.serialize() : std::string();
    NodeWrapper& wrapper = wrapper_for(in, image);
    auto* picture = static_cast<PictureObject*>(wrapper.same_object("canvas picture"));
    {
        js::Heap::NoCollect const no_collect(in.interpreter.heap());
        if (!picture) {
            picture = in.interpreter.heap().allocate<PictureObject>();
            wrapper.keep_same_object("canvas picture", picture);
        }
    }
    picture->pending = key;
    // (One that did not come is asked for again.)
    if (picture->source == key && picture->broken)
        picture->source.clear();
    if (picture->source != key)
        take_available_picture(in, image, *picture, key);
    // HTML section4.8.4.3.4: the picture is fetched and its event fired in a task,
    // never inside the script that set the source; the element's wrapper is
    // held until then. A source set again meanwhile queues its own task, and
    // this one does nothing.
    auto held = std::make_shared<js::Persistent>(in.interpreter.heap(), js::Value::object(&wrapper));
    bool const waited_for = !lazy_picture(image);
    in.load_holds += waited_for;
    in.post_task([&in, held, key, aborts = in.document_aborts, generation = in.load_generation, waited_for] {
        PictureHold hold { in, generation, waited_for };
        Realm::Internals::Entry const entry(in);
        js::Interpreter::Roots const roots(in.interpreter);
        NodeWrapper* const target = in.wrapper_of(held->value());
        if (!target || !target->node().is_element() || in.document_aborts != aborts)
            return;
        auto& element = static_cast<dom::Element&>(target->node());
        auto* kept = static_cast<PictureObject*>(target->same_object("canvas picture"));
        if (!kept || kept->pending != key)
            return;
        // Put into the document since, it is the host's to load, once.
        if (in.hooks.image_state && &element.root() == in.document) {
            kept->pending.clear();
            return;
        }
        std::optional<net::Url> const source = net::parse_url(key);
        if (!source || kept->source == key || (source->scheme != "http" && source->scheme != "https")) {
            settle_picture(in, held->value(), !source || fetched_picture(in, element, *source).broken);
            return;
        }
        if (kept->coming == key)
            return; // set to the same address again: the one on its way is it
        // The page goes on while the picture comes.
        kept->coming = key;
        bool const cors = element.find_attribute("crossorigin") != nullptr;
        hold.mine = false;
        perform_fetch_later(in, picture_request(*source, cors), [&in, held, key, aborts, generation, waited_for, cors, url = *source](FetchOutcome outcome) {
            PictureHold const coming { in, generation, waited_for };
            Realm::Internals::Entry const answer_entry(in);
            js::Interpreter::Roots const answer_roots(in.interpreter);
            NodeWrapper* const asked = in.wrapper_of(held->value());
            if (!asked || !asked->node().is_element())
                return;
            auto* const had = static_cast<PictureObject*>(asked->same_object("canvas picture"));
            if (!had)
                return;
            if (had->coming == key)
                had->coming.clear();
            if (had->pending != key || in.document_aborts != aborts)
                return;
            bool clean = true;
            std::optional<std::vector<std::uint8_t>> const bytes = picture_bytes_of(std::move(outcome), clean);
            bool const broken = keep_picture(in, static_cast<dom::Element&>(asked->node()), url, bytes, cors, clean).broken;
            settle_picture(in, held->value(), broken);
        });
    });
}

void load_parsed_images(Realm::Internals& in)
{
    if (in.hooks.image_state)
        return;
    std::vector<js::Persistent> images;
    {
        js::Heap::NoCollect const no_collect(in.interpreter.heap());
        auto const visit = [&](auto const& self, dom::Node& node) -> void {
            if (node.is_element()) {
                auto& element = static_cast<dom::Element&>(node);
                // One a script gave its source has its load on its way.
                // (A lazy one waits until it is near what is seen.)
                if (!lazy_picture(element) && (element.is_html("img") || element.is_svg("image")) && names_picture(element) && !wrapper_for(in, element).same_object("canvas picture"))
                    images.emplace_back(in.interpreter.heap(), js::Value::object(&wrapper_for(in, element)));
                if (dom::ShadowRoot* const shadow = element.shadow_root())
                    self(self, *shadow);
            }
            for (dom::Node* const child : node.children())
                self(self, *child);
        };
        visit(visit, *in.document);
    }
    for (js::Persistent const& held : images) {
        if (in.interpreter.terminated())
            return;
        Realm::Internals::Entry const entry(in);
        js::Interpreter::Roots const roots(in.interpreter);
        auto& element = static_cast<dom::Element&>(in.wrapper_of(held.value())->node());
        std::optional<ui::ImageSource> const chosen = ui::select_image_source(element, &in.base_url(), media_context(in));
        if (!chosen)
            continue;
        if (in.hooks.image_picture) {
            // A frame's, in a page whose host loads pictures: it comes while
            // the page goes on.
            image_source_changed(in, element);
            continue;
        }
        in.answer_late_by = 0;
        bool const broken = fetched_picture(in, element, chosen->url).broken;
        double const wait = std::exchange(in.answer_late_by, 0);
        if (wait <= 0) {
            settle_picture(in, held.value(), broken);
            continue;
        }
        // The document's load waits for it.
        ++in.load_holds;
        js::ClosureFunction* const comes = in.interpreter.new_closure("", 0, { held.value() },
            [&in, broken, generation = in.load_generation](js::Interpreter& interp, js::ClosureFunction& self, js::Value const&, Args) -> Native {
                if (generation != in.load_generation)
                    return js::Value::undefined();
                js::Interpreter::Roots const inner(interp);
                settle_picture(in, interp.root(self.slot(0)), broken);
                --in.load_holds;
                in.load_settled();
                return js::Value::undefined();
            });
        in.interpreter.root(js::Value::object(comes));
        if (std::isfinite(wait))
            schedule_native(in, wait, js::Value::object(comes));
    }
}

std::optional<ImageDataCopy> image_data_copy(js::Object const& object)
{
    auto const* image = dynamic_cast<ImageDataObject const*>(&object);
    if (!image)
        return std::nullopt;
    ImageDataCopy copy;
    copy.width = image->width;
    copy.height = image->height;
    std::size_t length = 0;
    if (std::uint8_t const* bytes = image_data_bytes(*image, length))
        copy.bytes.assign(bytes, bytes + length);
    return copy;
}

std::optional<ImageBitmapCopy> image_bitmap_copy(js::Object const& object)
{
    auto const* bitmap = dynamic_cast<ImageBitmapObject const*>(&object);
    if (!bitmap)
        return std::nullopt;
    ImageBitmapCopy copy;
    copy.surface = bitmap->surface;
    copy.straight = bitmap->straight;
    copy.turned = bitmap->turned;
    copy.width = bitmap->width;
    copy.height = bitmap->height;
    copy.origin_clean = bitmap->origin_clean;
    copy.closed = bitmap->surface == nullptr;
    return copy;
}

js::Value image_bitmap_from_copy(Realm::Internals& in, ImageBitmapCopy const& copy)
{
    auto* bitmap = in.interpreter.heap().allocate<ImageBitmapObject>(in.prototype("ImageBitmap"));
    bitmap->surface = std::static_pointer_cast<Surface const>(copy.surface);
    bitmap->straight = std::static_pointer_cast<Bitmap const>(copy.straight);
    bitmap->turned = std::static_pointer_cast<Bitmap const>(copy.turned);
    bitmap->width = copy.width;
    bitmap->height = copy.height;
    bitmap->origin_clean = copy.origin_clean;
    return js::Value::object(bitmap);
}

void close_image_bitmap(js::Object& object)
{
    if (auto* bitmap = dynamic_cast<ImageBitmapObject*>(&object)) {
        bitmap->surface.reset();
        bitmap->straight.reset();
        bitmap->turned.reset();
    }
}

std::optional<js::Value> image_data_from_copy(Realm::Internals& in, ImageDataCopy const& copy)
{
    std::optional<ImageDataObject*> const made = new_image_data(in, copy.width, copy.height);
    if (!made)
        return std::nullopt;
    std::size_t length = 0;
    if (std::uint8_t* bytes = image_data_bytes(**made, length))
        std::copy_n(copy.bytes.begin(), std::min(length, copy.bytes.size()), bytes);
    return js::Value::object(*made);
}

}
