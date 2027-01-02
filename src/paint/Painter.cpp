#include "paint/Painter.h"

#include "core/Exif.h"

#include "core/Unicode.h"
#include "css/ColorSpaces.h"
#include "dom/Dom.h"
#include "paint/Blur.h"
#include "paint/DisplayList.h"
#include "paint/Canvas2D.h"
#include "layout/RunGlyphs.h"
#include "paint/Effects.h"
#include "svg/GlyphPath.h"
#include "svg/Svg.h"
#include "text/Face.h"
#include "text/FontManager.h"
#include "text/TrueType.h"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <list>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace sashfold::paint {

namespace {

// Whether the fields' carets are in their shown phase (CaretsShown).
thread_local bool g_carets_shown = true;

using css::BorderStyle;
using css::ComputedStyle;
using layout::Fragment;
using layout::TextRun;

// text-overflow: ellipsis (css-overflow-3 §7.1), as one painting of the page
// shows it. Layout leaves every line whole; a block that ends its lines in
// an ellipsis has, for each line that runs out past its end edge where the
// content now stands, the characters and the atomic inlines that give way
// to the ellipsis, and the ellipsis itself. Nothing here outlives the
// painting: content that is scrolled is read again where it then stands.
struct Elisions {
    // The characters of a run that show, [from, to), and how far from the
    // run's left edge the first of them begins. A run not named shows whole.
    struct Kept {
        std::size_t from = 0;
        std::size_t to = 0;
        float shift = 0;
        float width = 0; // how long the part that shows is
    };
    std::unordered_map<TextRun const*, Kept> runs;
    // The atomic inlines that do not show.
    std::unordered_set<Fragment const*> hidden;
    // The ellipses, by the fragment that holds their lines' words.
    std::unordered_map<Fragment const*, std::vector<TextRun>> marks;
};

struct Context {
    // What is drawn is recorded (DisplayList.h): the target stands for the
    // picture being painted, or for the plane of the group being painted.
    Recorder& target;
    float dx;
    float dy;
    layout::BackgroundImages const* backgrounds;
    // The box whose background already went onto the canvas: it does not
    // paint that background again over its own box.
    Fragment const* canvas_owner = nullptr;
    // How far each box that scrolls has moved its content. Null leaves
    // every scrollport at its origin, which is what a single render of a
    // page shows.
    layout::ScrollOffsets const* scrolls = nullptr;
    // Device px per CSS px, for the shapes the painter draws on its own.
    float device_scale = 1;
    // The clip the page as a whole is painted through: all that clips a
    // fixed box, wherever in the tree it stands.
    std::optional<Rect> page_clip = std::nullopt;
    // Where the pictures went, for a host that asked (paint_page).
    std::vector<PaintedPicture>* pictures = nullptr;
    // The videos' pictures the host shows itself: their places are left open.
    std::vector<Bitmap const*> const* shown_apart = nullptr;
    // Where this target's corner lies in the one the host gave: a group
    // painted apart is a part of it, and the pictures are noted in the
    // host's own coordinates.
    int origin_x = 0;
    int origin_y = 0;
    // What text-overflow hides and adds in this painting; null hides nothing.
    Elisions* elisions = nullptr;
    // The page's fixed boxes painted with the rest, left out, or alone; the
    // root they stand at.
    FixedBoxes fixed_boxes = FixedBoxes::All;
    Fragment const* page_root = nullptr;
    // The sticky boxes painted apart with the fixed ones (sticky_apart_boxes).
    std::unordered_set<Fragment const*> const* sticky_apart = nullptr;
    // Whether any box of the page has a blend mode: a group is then painted
    // once on a transparent surface, where a box in it can tell what the
    // group has under it from the nothing the group stands on.
    bool blends = false;
    // Text is laid down in this color alone, with no shadow: its ink, for
    // the background cut to it (background-clip: text).
    std::optional<Color> ink_alone = std::nullopt;
    // The box whose lines are being painted: it holds the words of the
    // inline boxes in them.
    Fragment const* line_holder = nullptr;
    // The boxes the host shows apart, left out of this painting. A group
    // painted as one has none: a box inside it goes with it.
    ApartBoxes const* apart = nullptr;
};

canvas::Composite composite_of(css::BlendMode mode)
{
    switch (mode) {
    case css::BlendMode::Normal: return canvas::Composite::SourceOver;
    case css::BlendMode::Multiply: return canvas::Composite::Multiply;
    case css::BlendMode::Screen: return canvas::Composite::Screen;
    case css::BlendMode::Overlay: return canvas::Composite::Overlay;
    case css::BlendMode::Darken: return canvas::Composite::Darken;
    case css::BlendMode::Lighten: return canvas::Composite::Lighten;
    case css::BlendMode::ColorDodge: return canvas::Composite::ColorDodge;
    case css::BlendMode::ColorBurn: return canvas::Composite::ColorBurn;
    case css::BlendMode::HardLight: return canvas::Composite::HardLight;
    case css::BlendMode::SoftLight: return canvas::Composite::SoftLight;
    case css::BlendMode::Difference: return canvas::Composite::Difference;
    case css::BlendMode::Exclusion: return canvas::Composite::Exclusion;
    case css::BlendMode::Hue: return canvas::Composite::Hue;
    case css::BlendMode::Saturation: return canvas::Composite::Saturation;
    case css::BlendMode::Color: return canvas::Composite::Color;
    case css::BlendMode::Luminosity: return canvas::Composite::Luminosity;
    case css::BlendMode::PlusLighter: return canvas::Composite::Lighter;
    }
    return canvas::Composite::SourceOver;
}

// A color laid on a pixel of the target by a blend mode.
void blend_by(Bitmap& target, int x, int y, Color color, css::BlendMode mode)
{
    if (mode == css::BlendMode::Normal) {
        target.blend_pixel(x, y, color);
        return;
    }
    canvas::Composite const op = composite_of(mode);
    target.mix_pixel(x, y, color, [op](Color under, Color over) { return canvas::composite_colors(op, over, under); });
}

// A picture laid on the target by a blend mode, through its clips.
void draw_blended(Bitmap& target, Bitmap const& picture, int left, int top, css::BlendMode mode)
{
    if (mode == css::BlendMode::Normal) {
        target.draw(picture, left, top);
        return;
    }
    for (int y = 0; y < picture.height(); ++y) {
        for (int x = 0; x < picture.width(); ++x)
            blend_by(target, left + x, top + y, picture.pixel(x, y), mode);
    }
}

// Whether a box of the context that `root` makes blends with what the
// context paints under it: the context is then a picture of its own
// (compositing-1 §3.2), and nothing outside it is blended with.
bool holds_blend(Fragment const& root)
{
    for (Fragment const& child : root.children) {
        if (child.stacking_context ? child.style && child.style->mix_blend != css::BlendMode::Normal : holds_blend(child))
            return true;
    }
    return false;
}

// The same, of any box in the page.
bool any_blend(Fragment const& box)
{
    return (box.style && box.style->mix_blend != css::BlendMode::Normal)
        || std::any_of(box.children.begin(), box.children.end(), [](Fragment const& child) { return any_blend(child); });
}

void paint_text_ink(Context& context, Fragment const& box);

int round_px(float value)
{
    // Halves go down the page and to the right whatever the sign, so a
    // picture painted in parts (the bands an engine keeps) has its edges
    // on the same rows as one painted whole. A coordinate beyond the int
    // range saturates: the cast is undefined for it, and nothing that far
    // from the canvas is drawn anyway.
    float const rounded = std::floor(value + 0.5f);
    if (rounded != rounded)
        return 0;
    if (rounded >= 2147483648.0f)
        return 2147483647;
    if (rounded <= -2147483648.0f)
        return -2147483647 - 1;
    return static_cast<int>(rounded);
}

Rect snap(float x, float y, float width, float height)
{
    int const left = round_px(x);
    int const top = round_px(y);
    return Rect { left, top, round_px(x + width) - left, round_px(y + height) - top };
}

// --- Backgrounds ------------------------------------------------------------------

float resolve_length(css::LengthPercent const& length, float base)
{
    switch (length.kind) {
    case css::LengthPercent::Kind::Auto: return 0;
    case css::LengthPercent::Kind::Px: return length.value;
    case css::LengthPercent::Kind::Percent: return base * length.value / 100.0f;
    case css::LengthPercent::Kind::Calc: return length.value + base * length.percent / 100.0f;
    case css::LengthPercent::Kind::Math: return css::resolve_expression(length.expression, base);
    // Painting is given lengths, never a size property: a content keyword
    // can only arrive here through a value that never carries one.
    case css::LengthPercent::Kind::MinContent:
    case css::LengthPercent::Kind::MaxContent:
    case css::LengthPercent::Kind::FitContent: return 0;
    }
    return 0;
}

struct Area {
    float x = 0;
    float y = 0;
    float width = 0;
    float height = 0;
};

// The box a background property names, in target coordinates: the border
// box, the padding box inside the borders, or the content box inside the
// padding too.
Area box_of(Context const& context, Fragment const& fragment, css::BackgroundBox box)
{
    ComputedStyle const& style = *fragment.style;
    Area area { fragment.x + context.dx, fragment.y + context.dy, fragment.width, fragment.height };
    if (box == css::BackgroundBox::BorderBox)
        return area;
    auto const inset = [&](float left, float top, float right, float bottom) {
        area.x += left;
        area.y += top;
        area.width = std::max(0.0f, area.width - left - right);
        area.height = std::max(0.0f, area.height - top - bottom);
    };
    inset(style.border_left.width, style.border_top.width, style.border_right.width, style.border_bottom.width);
    if (box == css::BackgroundBox::ContentBox) {
        float const base = fragment.width;
        inset(resolve_length(style.padding_left, base), resolve_length(style.padding_top, base),
            resolve_length(style.padding_right, base), resolve_length(style.padding_bottom, base));
    }
    return area;
}

// The viewport on the page being painted, for backgrounds that are fixed
// (css-backgrounds-3 §2.5); none while painting what a transform turns or a
// compositor moves, where one scrolls with its box as every engine has it.
thread_local std::optional<Area> t_viewport;

struct ViewportFor {
    std::optional<Area> before = t_viewport;
    explicit ViewportFor(std::optional<Area> now) { t_viewport = now; }
    explicit ViewportFor(layout::LayoutResult const& page)
    {
        float const height = page.viewport_height > 0 ? page.viewport_height : page.page_height;
        t_viewport = Area { page.viewport_x, page.viewport_y, page.viewport_width, height };
    }
    ~ViewportFor() { t_viewport = before; }
    ViewportFor(ViewportFor const&) = delete;
    ViewportFor& operator=(ViewportFor const&) = delete;
};

// How the background layer `n` is attached; `local` where the box scrolls.
css::BackgroundAttachment attachment_of(ComputedStyle const& style, Fragment const& fragment, std::size_t n)
{
    if (!style.background_attachments || style.background_attachments->empty())
        return css::BackgroundAttachment::Scroll;
    css::BackgroundAttachment const how = (*style.background_attachments)[n % style.background_attachments->size()];
    return how == css::BackgroundAttachment::Local && !layout::is_scroll_container(fragment) ? css::BackgroundAttachment::Scroll : how;
}

// A box of a scroller as its contents have it: that box grown by how far the
// contents go, and moved with them.
Area scrolled_box(Context const& context, Fragment const& fragment, css::BackgroundBox box)
{
    if (box == css::BackgroundBox::BorderBox || box == css::BackgroundBox::Text)
        box = css::BackgroundBox::PaddingBox;
    Area area = box_of(context, fragment, box);
    layout::ScrollOffset const at = layout::scroll_of(fragment, context.scrolls);
    area.x += fragment.scroll_least_x - at.x;
    area.y += fragment.scroll_least_y - at.y;
    area.width += fragment.scroll_extent_x();
    area.height += fragment.scroll_extent_y();
    return area;
}

Rect intersect(Rect const& a, Rect const& b);

// --- Rounded corners --------------------------------------------------------------

// A radius resolves against the border box: the horizontal one against
// its width, the vertical one against its height.
float resolve_radius(css::LengthPercent const& length, float base)
{
    return std::max(0.0f, resolve_length(length, base));
}

// The shape a box's border box makes, its corners curved by
// border-radius and settled so no edge's two radii overrun it. The
// straight edges land where `snap` puts them, so a square box paints
// exactly the pixels the plain rectangle would.
RoundedRect rounded_box_at(Fragment const& fragment, float dx, float dy)
{
    ComputedStyle const& style = *fragment.style;
    Rect const box = snap(fragment.x + dx, fragment.y + dy, fragment.width, fragment.height);
    RoundedRect shape = RoundedRect::of(box);
    float const across = static_cast<float>(box.width);
    float const down = static_cast<float>(box.height);
    auto const corner = [&](css::CornerRadius const& radius, float& x, float& y) {
        if (radius.is_zero())
            return;
        x = resolve_radius(radius.x, across);
        y = resolve_radius(radius.y, down);
    };
    corner(style.border_top_left_radius, shape.top_left_x, shape.top_left_y);
    corner(style.border_top_right_radius, shape.top_right_x, shape.top_right_y);
    corner(style.border_bottom_right_radius, shape.bottom_right_x, shape.bottom_right_y);
    corner(style.border_bottom_left_radius, shape.bottom_left_x, shape.bottom_left_y);
    shape.settle();
    return shape;
}

RoundedRect rounded_box(Context const& context, Fragment const& fragment) { return rounded_box_at(fragment, context.dx, context.dy); }

// The border box's shape narrowed to a background box: the padding box
// inside the borders, or the content box inside the padding too. The
// edges are snapped the same way `box_of` snaps them, so the curve and
// the straight parts agree.
RoundedRect rounded_area(Context const& context, Fragment const& fragment, css::BackgroundBox box)
{
    RoundedRect const outer = rounded_box(context, fragment);
    if (box == css::BackgroundBox::BorderBox)
        return outer;
    ComputedStyle const& style = *fragment.style;
    float left = style.border_left.width;
    float top = style.border_top.width;
    float right = style.border_right.width;
    float bottom = style.border_bottom.width;
    if (box == css::BackgroundBox::ContentBox) {
        float const base = fragment.width;
        left += resolve_length(style.padding_left, base);
        top += resolve_length(style.padding_top, base);
        right += resolve_length(style.padding_right, base);
        bottom += resolve_length(style.padding_bottom, base);
    }
    Area const inner = box_of(context, fragment, box);
    Rect const snapped = snap(inner.x, inner.y, inner.width, inner.height);
    RoundedRect shape = outer.inset(left, top, right, bottom);
    shape.x = static_cast<float>(snapped.x);
    shape.y = static_cast<float>(snapped.y);
    shape.width = static_cast<float>(snapped.width);
    shape.height = static_cast<float>(snapped.height);
    shape.settle();
    return shape;
}

// The color of a gradient at a place along its stops (css-images-3 §3.5),
// for many places one after another: what does not depend on the place is
// worked out once for each pair of stops, and the pair is looked for only
// when a place has left the one the last place was in. Between two stops
// the colors are mixed premultiplied (§3.5.2): a stop going transparent
// fades its neighbor's color out, not toward black. A position past what a
// float holds leaves no fraction to mix by: the far stop.
class GradientRamp {
public:
    GradientRamp(std::vector<std::pair<float, Color>> const& stops, bool repeating)
        : m_stops(stops)
        , m_repeating(repeating)
    {
        m_pairs.resize(stops.size());
        for (std::size_t i = 1; i < stops.size(); ++i) {
            auto const& [p0, c0] = stops[i - 1];
            auto const& [p1, c1] = stops[i];
            Pair& pair = m_pairs[i];
            pair.p0 = p0;
            pair.rising = p1 > p0;
            pair.span = p1 - p0;
            pair.a0 = static_cast<float>(c0.a);
            pair.alpha_step = static_cast<float>(c1.a) - pair.a0;
            std::uint8_t const from[3] = { c0.r, c0.g, c0.b };
            std::uint8_t const to[3] = { c1.r, c1.g, c1.b };
            float const a1 = static_cast<float>(c1.a);
            for (int channel = 0; channel < 3; ++channel) {
                pair.weighted[channel] = static_cast<float>(from[channel]) * pair.a0;
                pair.weighted_step[channel] = static_cast<float>(to[channel]) * a1 - static_cast<float>(from[channel]) * pair.a0;
                pair.plain[channel] = static_cast<float>(from[channel]);
                pair.plain_step[channel] = static_cast<float>(to[channel]) - static_cast<float>(from[channel]);
            }
        }
    }

    Color at(float t)
    {
        std::vector<std::pair<float, Color>> const& stops = m_stops;
        if (stops.empty())
            return Color::rgba(0, 0, 0, 0);
        if (m_repeating) {
            float const first = stops.front().first;
            float const last = stops.back().first;
            float const span = last - first;
            if (span > 0) {
                t = first + std::fmod(t - first, span);
                if (t < first)
                    t += span;
            } else {
                return stops.back().second;
            }
        }
        if (t <= stops.front().first)
            return stops.front().second;
        if (t >= stops.back().first)
            return stops.back().second;
        // The first stop at or past t, after the first of them all: the
        // one the last place found, when t still lies in its pair.
        std::size_t i = m_last;
        if (!(i >= 1 && i < stops.size() && stops[i].first >= t && (i == 1 || stops[i - 1].first < t))) {
            auto const past = std::lower_bound(stops.begin() + 1, stops.end(), t,
                [](std::pair<float, Color> const& stop, float place) { return stop.first < place; });
            i = static_cast<std::size_t>(past - stops.begin());
            if (i >= stops.size())
                return stops.back().second;
            m_last = i;
        }
        Pair const& pair = m_pairs[i];
        float f = pair.rising ? (t - pair.p0) / pair.span : 1.0f;
        if (!(f >= 0.0f && f <= 1.0f))
            f = f < 0.0f ? 0.0f : 1.0f;
        float const alpha = pair.a0 + pair.alpha_step * f;
        auto const mix = [&](int channel) {
            float const value = alpha > 0 ? (pair.weighted[channel] + pair.weighted_step[channel] * f) / alpha
                                          : pair.plain[channel] + pair.plain_step[channel] * f;
            return static_cast<std::uint8_t>(std::clamp(static_cast<int>(value + 0.5f), 0, 255));
        };
        return Color::rgba(mix(0), mix(1), mix(2), static_cast<std::uint8_t>(std::clamp(static_cast<int>(alpha + 0.5f), 0, 255)));
    }

private:
    struct Pair {
        float p0 = 0;
        float span = 0;
        bool rising = false;
        float a0 = 0;
        float alpha_step = 0;
        float weighted[3] = {};
        float weighted_step[3] = {};
        float plain[3] = {};
        float plain_step[3] = {};
    };
    std::vector<std::pair<float, Color>> const& m_stops;
    bool m_repeating;
    std::vector<Pair> m_pairs;
    std::size_t m_last = 0;
};

// The stops' positions along a line of `length` px, as fractions: written
// ones resolved, the first at 0 and the last at 1 when unwritten, the rest
// spread evenly between their neighbors, and none before the one before it.
std::vector<std::pair<float, Color>> settle_stops(css::Gradient const& gradient, float length)
{
    std::vector<std::optional<float>> positions;
    for (css::GradientStop const& stop : gradient.stops) {
        if (!stop.position) {
            positions.emplace_back();
            continue;
        }
        float const px = resolve_length(*stop.position, length);
        float const at = length > 0 ? px / length : 0.0f;
        // One that resolved to no number is placed as if unwritten; one
        // past every number, as far that way as a place can be.
        if (std::isfinite(at))
            positions.emplace_back(at);
        else if (std::isinf(at))
            positions.emplace_back(at > 0 ? 1e9f : -1e9f);
        else
            positions.emplace_back();
    }
    if (!positions.front())
        positions.front() = 0.0f;
    if (!positions.back())
        positions.back() = 1.0f;
    float floor = *positions.front();
    for (std::size_t i = 0; i < positions.size(); ++i) {
        if (!positions[i])
            continue;
        if (*positions[i] < floor)
            positions[i] = floor;
        floor = *positions[i];
    }
    for (std::size_t i = 0; i < positions.size(); ++i) {
        if (positions[i])
            continue;
        std::size_t next = i;
        while (!positions[next])
            ++next;
        float const from = *positions[i - 1];
        float const to = *positions[next];
        auto const count = static_cast<float>(next - i + 1);
        for (std::size_t k = i; k < next; ++k)
            positions[k] = from + (to - from) * static_cast<float>(k - i + 1) / count;
        i = next;
    }
    // The stops alone, each with the hint before the next one, if any, as
    // the share of the way there its middle color stands at.
    std::vector<std::pair<float, Color>> settled;
    std::vector<std::size_t> at_stop;
    std::vector<std::optional<double>> hint_after;
    for (std::size_t i = 0; i < positions.size(); ++i) {
        if (!gradient.stops[i].hint) {
            settled.emplace_back(*positions[i], gradient.stops[i].color);
            at_stop.push_back(i);
            hint_after.emplace_back();
            continue;
        }
        double const from = static_cast<double>(*positions[i - 1]);
        double const span = static_cast<double>(*positions[i + 1]) - from;
        hint_after.back() = span > 0 ? (static_cast<double>(*positions[i]) - from) / span : 0.5;
    }
    bool const hinted = std::any_of(hint_after.begin(), hint_after.end(), [](auto const& hint) { return hint.has_value(); });
    auto const wide = [&](std::size_t i) {
        std::array<float, 4> const& w = gradient.stops[at_stop[i]].wide;
        return css::ColorF { static_cast<double>(w[0]), static_cast<double>(w[1]), static_cast<double>(w[2]),
            static_cast<double>(w[3]) };
    };
    // Mixed in another space (css-images-4 §3.4): each span between two
    // stops gets stops of its own, worked in that space, so the sRGB blend
    // between them follows its curve.
    // A hint bends the way from one to the next (css-images-4 §3.5.3).
    if (gradient.interpolation_space != 0 || hinted) {
        css::InterpolationMethod const method { static_cast<css::InterpolationSpace>(gradient.interpolation_space),
            static_cast<css::HueInterpolation>(gradient.hue_interpolation) };
        constexpr int pieces = 512;
        std::vector<std::pair<float, Color>> dense;
        for (std::size_t i = 0; i < settled.size(); ++i) {
            dense.push_back(settled[i]);
            if (i + 1 == settled.size() || settled[i + 1].first <= settled[i].first)
                continue;
            std::optional<double> const hint = hint_after[i];
            if (!hint && gradient.interpolation_space == 0)
                continue;
            // At an end of the way, the whole of it is the other stop's color.
            if (hint && (*hint <= 0 || *hint >= 1)) {
                dense.emplace_back(*hint <= 0 ? settled[i].first : settled[i + 1].first, settled[*hint <= 0 ? i + 1 : i].second);
                continue;
            }
            double const bend = hint ? std::log(0.5) / std::log(*hint) : 1.0;
            css::ColorF const from = wide(i);
            css::ColorF const to = wide(i + 1);
            for (int k = 1; k < pieces; ++k) {
                double const t = static_cast<double>(k) / pieces;
                float const at = settled[i].first + (settled[i + 1].first - settled[i].first) * static_cast<float>(t);
                dense.emplace_back(at, css::to_display_color(css::interpolate_colors(from, to, hint ? std::pow(t, bend) : t, method)));
            }
        }
        return dense;
    }
    return settled;
}

// The sine and cosine of an angle in degrees, the same to the bit on
// every system: the angle reduced to an octant, then a fixed series in
// double — only additions, multiplications and divisions, which IEEE
// rounds identically everywhere (contraction is off for the build).
std::pair<float, float> sin_cos_degrees(float degrees)
{
    double a = std::fmod(static_cast<double>(degrees), 360.0);
    if (a < 0)
        a += 360.0;
    int const quadrant = static_cast<int>(a / 90.0) % 4;
    double r = a - static_cast<double>(quadrant) * 90.0;
    bool const swap = r > 45.0;
    if (swap)
        r = 90.0 - r;
    double const x = r * (3.14159265358979323846 / 180.0);
    double const x2 = x * x;
    double s = x * (1.0 - x2 / 6.0 * (1.0 - x2 / 20.0 * (1.0 - x2 / 42.0 * (1.0 - x2 / 72.0 * (1.0 - x2 / 110.0)))));
    double c = 1.0 - x2 / 2.0 * (1.0 - x2 / 12.0 * (1.0 - x2 / 30.0 * (1.0 - x2 / 56.0 * (1.0 - x2 / 90.0))));
    if (swap)
        std::swap(s, c);
    switch (quadrant) {
    case 1: {
        double const t = s;
        s = c;
        c = -t;
        break;
    }
    case 2:
        s = -s;
        c = -c;
        break;
    case 3: {
        double const t = s;
        s = -c;
        c = t;
        break;
    }
    default:
        break;
    }
    return { static_cast<float>(s), static_cast<float>(c) };
}

// Paints a gradient over one tile of the image, clipped to `clip`: a
// linear gradient along its line through the tile's center, a radial one
// out from its center to the extent named.
//
// The target's corner stands at (left, top) of the plane the tile is given
// in: every color is worked out where the tile lies, and written at its
// place in the target, so a part of a picture painted alone has the colors
// the whole has.
void paint_gradient(Bitmap& target, css::Gradient const& gradient, Area const& tile, Rect const& clip, int left = 0, int top = 0)
{
    Rect const bounds = intersect(intersect(snap(tile.x, tile.y, tile.width, tile.height), clip),
        Rect { left, top, target.width(), target.height() });
    if (bounds.width <= 0 || bounds.height <= 0 || tile.width <= 0 || tile.height <= 0)
        return;
    float const w = tile.width;
    float const h = tile.height;
    if (gradient.kind == css::Gradient::Kind::Linear) {
        // The gradient line's direction. Toward a corner it is perpendicular
        // to the diagonal between the two other corners (a square root,
        // which IEEE rounds the same everywhere); at an angle it comes from
        // a sine and cosine computed here — no libm, whose results differ
        // from one system to the next, and the reftests must not.
        float dir_x = 0;
        float dir_y = 0;
        if (gradient.corner != css::Gradient::Corner::None) {
            float const d = std::sqrt(w * w + h * h);
            float const ux = d > 0 ? h / d : 0.0f;
            float const uy = d > 0 ? w / d : 0.0f;
            switch (gradient.corner) {
            case css::Gradient::Corner::TopRight: dir_x = ux; dir_y = -uy; break;
            case css::Gradient::Corner::BottomRight: dir_x = ux; dir_y = uy; break;
            case css::Gradient::Corner::BottomLeft: dir_x = -ux; dir_y = uy; break;
            case css::Gradient::Corner::TopLeft: dir_x = -ux; dir_y = -uy; break;
            case css::Gradient::Corner::None: break;
            }
        } else {
            auto const [s, c] = sin_cos_degrees(gradient.angle);
            dir_x = s;
            dir_y = -c;
        }
        float const length = std::fabs(w * dir_x) + std::fabs(h * dir_y);
        std::vector<std::pair<float, Color>> const stops = settle_stops(gradient, length);
        float const cx = tile.x + w / 2;
        float const cy = tile.y + h / 2;
        GradientRamp ramp(stops, gradient.repeating);
        std::vector<Color> row(static_cast<std::size_t>(bounds.width));
        auto const place = [&](int px, int py) {
            float const rx = static_cast<float>(px) + 0.5f - cx;
            float const ry = static_cast<float>(py) + 0.5f - cy;
            return length > 0 ? (rx * dir_x + ry * dir_y) / length + 0.5f : 0.0f;
        };
        // Straight down or straight across — most gradients — every pixel
        // of a row, or of a column, lies at the same place along the line
        // (the other axis adds nothing to the sum): one color for the row,
        // or one row of colors for them all.
        bool const rows_alike = dir_x == 0.0f || !(length > 0);
        bool const columns_alike = !rows_alike && dir_y == 0.0f;
        if (columns_alike) {
            for (int px = bounds.x; px < bounds.right(); ++px)
                row[static_cast<std::size_t>(px - bounds.x)] = ramp.at(place(px, bounds.y));
        }
        for (int py = bounds.y; py < bounds.bottom(); ++py) {
            if (rows_alike) {
                std::fill(row.begin(), row.end(), ramp.at(place(bounds.x, py)));
            } else if (!columns_alike) {
                for (int px = bounds.x; px < bounds.right(); ++px)
                    row[static_cast<std::size_t>(px - bounds.x)] = ramp.at(place(px, py));
            }
            target.blend_row(bounds.x - left, py - top, row);
        }
        return;
    }
    float const cx = tile.x + resolve_length(gradient.center_x, w);
    float const cy = tile.y + resolve_length(gradient.center_y, h);
    if (gradient.kind == css::Gradient::Kind::Conic) {
        // Around the center, clockwise from the top (css-images-4 §3.3): the
        // stops' positions are shares of the turn.
        std::vector<std::pair<float, Color>> const stops = settle_stops(gradient, 1);
        constexpr double turn = 6.28318530717958647692;
        double const start = static_cast<double>(gradient.angle) / 360.0;
        GradientRamp ramp(stops, gradient.repeating);
        std::vector<Color> row(static_cast<std::size_t>(bounds.width));
        for (int py = bounds.y; py < bounds.bottom(); ++py) {
            for (int px = bounds.x; px < bounds.right(); ++px) {
                double const rx = static_cast<double>(px) + 0.5 - static_cast<double>(cx);
                double const ry = static_cast<double>(py) + 0.5 - static_cast<double>(cy);
                double t = canvas::portable_atan2(rx, -ry) / turn - start;
                t -= std::floor(t);
                row[static_cast<std::size_t>(px - bounds.x)] = ramp.at(static_cast<float>(t));
            }
            target.blend_row(bounds.x - left, py - top, row);
        }
        return;
    }
    // Radial.
    float const to_left = cx - tile.x;
    float const to_right = tile.x + w - cx;
    float const to_top = cy - tile.y;
    float const to_bottom = tile.y + h - cy;
    float rx = 0;
    float ry = 0;
    bool const closest = gradient.extent == css::Gradient::Extent::ClosestSide
        || gradient.extent == css::Gradient::Extent::ClosestCorner;
    float const side_x = closest ? std::min(to_left, to_right) : std::max(to_left, to_right);
    float const side_y = closest ? std::min(to_top, to_bottom) : std::max(to_top, to_bottom);
    bool const corner = gradient.extent == css::Gradient::Extent::ClosestCorner
        || gradient.extent == css::Gradient::Extent::FarthestCorner;
    if (gradient.shape == css::Gradient::Shape::Circle) {
        float r = closest ? std::min(side_x, side_y) : std::max(side_x, side_y);
        if (corner)
            r = std::sqrt(side_x * side_x + side_y * side_y);
        rx = r;
        ry = r;
    } else {
        rx = side_x;
        ry = side_y;
        if (corner && side_x > 0 && side_y > 0) {
            // The ellipse through the corner with the sides' aspect ratio.
            float const ratio = side_y / side_x;
            rx = std::sqrt(side_x * side_x + (side_y * side_y) / (ratio * ratio));
            ry = rx * ratio;
        }
    }
    if (gradient.radius_x) {
        rx = resolve_length(*gradient.radius_x, w);
        ry = gradient.radius_y ? resolve_length(*gradient.radius_y, h) : rx;
    }
    // A shape with no size is next to nothing across, and all of the tile
    // lies past its last stop (css-images-3 §3.2.3).
    rx = std::max(rx, 1e-4f);
    ry = std::max(ry, 1e-4f);
    std::vector<std::pair<float, Color>> const stops = settle_stops(gradient, rx);
    GradientRamp ramp(stops, gradient.repeating);
    std::vector<Color> row(static_cast<std::size_t>(bounds.width));
    for (int py = bounds.y; py < bounds.bottom(); ++py) {
        for (int px = bounds.x; px < bounds.right(); ++px) {
            float const dx = (static_cast<float>(px) + 0.5f - cx) / rx;
            float const dy = (static_cast<float>(py) + 0.5f - cy) / ry;
            float const t = std::sqrt(dx * dx + dy * dy);
            row[static_cast<std::size_t>(px - bounds.x)] = ramp.at(t);
        }
        target.blend_row(bounds.x - left, py - top, row);
    }
}

// One image layer (css-backgrounds-3 §3): the picture, or the gradient
// when `bitmap` is null, sized by `size` against the positioning area
// `area`, placed by `position`, and tiled as `repeat` says over the
// painting area `painting`; `clip_rect` is that area as pixels, for the
// gradient. The caller sets the target's clip. Mask layers are laid out
// the same way (css-masking-1 §6).
void note_picture(Context const& context, Bitmap const& picture, Rect drawn);
bool named_apart(Context const& context, Bitmap const* picture);
void refuse_picture(Context const& context, Bitmap const& picture);
bool open_for_tiles(Context& context, std::shared_ptr<Bitmap const> const& picture, DisplayList::Tiles const& tiles);

void paint_image_layer(Context& context, css::BackgroundImage const& image, std::shared_ptr<Bitmap const> bitmap,
    css::BackgroundRepeatPair repeat, css::BackgroundPosition const& position, css::BackgroundSize const& size,
    Area const& area, Area const& painting, Rect const& clip_rect)
{
    // What the image has of a size of its own, in the target's px: a
    // picture its width and height at its density, unless it is a vector
    // picture that gives neither, or not even a ratio; a gradient nothing.
    std::optional<float> own_w;
    std::optional<float> own_h;
    std::optional<float> ratio;
    if (bitmap && bitmap->width() > 0 && bitmap->height() > 0) {
        Bitmap::NaturalSize const& natural = bitmap->natural;
        float const scale = context.device_scale > 0 ? context.device_scale : 1.0f;
        float const per_pixel = scale / (natural.density > 0 ? natural.density : 1.0f) / (image.resolution > 0 ? image.resolution : 1.0f);
        if (natural.width)
            own_w = static_cast<float>(bitmap->width()) * per_pixel;
        if (natural.height)
            own_h = static_cast<float>(bitmap->height()) * per_pixel;
        if (natural.ratio)
            ratio = static_cast<float>(bitmap->width()) / static_cast<float>(bitmap->height());
    }
    // The image's size (css-backgrounds-3 §3.9, by the default sizing
    // algorithm of css-images-3 §5.3, the positioning area standing for
    // the default object size): what is given is taken, a side left auto
    // follows the ratio, else the image's own side, else the area's.
    float w = area.width;
    float h = area.height;
    // Contain or cover: the largest size of the image's ratio inside the
    // area, or the smallest that covers it (an area with no width is
    // covered by the height alone, and contains nothing).
    auto const fit = [&](bool cover) {
        if (!ratio || *ratio <= 0)
            return;
        float const across = area.width / *ratio;
        float const down = area.height;
        float const scale = cover ? std::max(across, down) : std::min(across, down);
        w = *ratio * scale;
        h = scale;
    };
    switch (size.kind) {
    case css::BackgroundSize::Kind::Cover:
    case css::BackgroundSize::Kind::Contain:
        fit(size.kind == css::BackgroundSize::Kind::Cover);
        break;
    case css::BackgroundSize::Kind::Auto:
    case css::BackgroundSize::Kind::Lengths: {
        bool const auto_w = size.kind == css::BackgroundSize::Kind::Auto || size.width.is_auto();
        bool const auto_h = size.kind == css::BackgroundSize::Kind::Auto || size.height.is_auto();
        if (!auto_w)
            w = resolve_length(size.width, area.width);
        if (!auto_h)
            h = resolve_length(size.height, area.height);
        if (auto_w && auto_h) {
            if (own_w && own_h) {
                w = *own_w;
                h = *own_h;
            } else if (own_w) {
                w = *own_w;
                h = ratio ? w / *ratio : area.height;
            } else if (own_h) {
                h = *own_h;
                w = ratio ? h * *ratio : area.width;
            } else {
                fit(false);
            }
        } else if (auto_w) {
            w = ratio ? h * *ratio : own_w.value_or(area.width);
        } else if (auto_h) {
            h = ratio ? w / *ratio : own_h.value_or(area.height);
        }
        break;
    }
    }
    // `round` stretches the tile in its direction until a whole
    // number of them fills the area (css-backgrounds-3 §3.5); when
    // the other side was left auto and does not round itself, it
    // follows so a picture keeps its shape.
    bool const round_x = repeat.x == css::BackgroundRepeat::Round;
    bool const round_y = repeat.y == css::BackgroundRepeat::Round;
    if (round_x && w > 0 && area.width > 0)
        w = area.width / std::max(1.0f, std::floor(area.width / w + 0.5f));
    if (round_y && h > 0 && area.height > 0)
        h = area.height / std::max(1.0f, std::floor(area.height / h + 0.5f));
    bool const auto_size = size.kind == css::BackgroundSize::Kind::Auto;
    if (ratio && round_x && !round_y && (auto_size || (size.kind == css::BackgroundSize::Kind::Lengths && size.height.is_auto())))
        h = w / *ratio;
    else if (ratio && round_y && !round_x && (auto_size || (size.kind == css::BackgroundSize::Kind::Lengths && size.width.is_auto())))
        w = h * *ratio;
    if (w < 0.5f || h < 0.5f)
        return;
    // Its position: a percentage aligns the image's point with the area's.
    auto const offset = [](css::LengthPercent const& length, float room, float extent) {
        if (length.kind == css::LengthPercent::Kind::Percent)
            return (room - extent) * length.value / 100.0f;
        if (length.kind == css::LengthPercent::Kind::Calc)
            return length.value + (room - extent) * length.percent / 100.0f;
        if (length.kind == css::LengthPercent::Kind::Math)
            return css::resolve_expression(length.expression, room - extent);
        return resolve_length(length, room);
    };
    float const x0 = area.x + offset(position.x, area.width, w);
    float const y0 = area.y + offset(position.y, area.height, h);
    // The tiles: where the first one goes, how far apart they stand,
    // and where to stop. `space` fits as many whole tiles as it can
    // and shares the room left over between them, so the first and
    // last touch the edges and background-position has no say;
    // `round` and `repeat` tile edge to edge from the position.
    auto const tiling = [](css::BackgroundRepeat how, float first, float extent, float from,
                            float room, float& step, float& start) {
        step = extent;
        start = first;
        if (how == css::BackgroundRepeat::NoRepeat)
            return first + extent;
        if (how == css::BackgroundRepeat::Space) {
            float const count = std::floor(room / extent);
            if (count < 2)
                return first + extent; // no room for two: it stays where it was put
            step = extent + (room - count * extent) / (count - 1);
            start = from;
            return from + room;
        }
        start = first - std::ceil((first - from) / extent) * extent;
        return from + room;
    };
    float step_x = w;
    float step_y = h;
    float start_x = x0;
    float start_y = y0;
    float const end_x = tiling(repeat.x, x0, w, painting.x, painting.width, step_x, start_x);
    float const end_y = tiling(repeat.y, y0, h, painting.y, painting.height, step_y, start_y);
    // A picture that moves and that the host shows itself (a layer of the
    // page's compositor): its one tile's place is left open, through the
    // clips the layer is painted through, and said, as a video's is.
    bool const apart = bitmap && named_apart(context, bitmap.get());
    if (apart && !bitmap->natural.see_through && !(start_x + step_x < end_x) && !(start_y + step_y < end_y)) {
        Rect const tile = snap(start_x, start_y, w, h);
        context.target.punch(tile);
        note_picture(context, *bitmap, tile);
        return;
    }
    // A vector picture is drawn again at the tile's size, sharp there.
    std::shared_ptr<Bitmap const> redrawn;
    if (bitmap && bitmap->natural.vector) {
        Rect const tile = snap(start_x, start_y, w, h);
        if ((tile.width != bitmap->width() || tile.height != bitmap->height()) && tile.width > 0 && tile.height > 0) {
            redrawn = bitmap->natural.vector->at(tile.width, tile.height);
            if (redrawn)
                bitmap = redrawn;
        }
    }
    DisplayList::Tiles tiles;
    tiles.picture = std::move(bitmap);
    if (!tiles.picture)
        tiles.gradient = image.gradient;
    tiles.width = w;
    tiles.height = h;
    tiles.start_x = start_x;
    tiles.start_y = start_y;
    tiles.step_x = step_x;
    tiles.step_y = step_y;
    tiles.end_x = end_x;
    tiles.end_y = end_y;
    tiles.clip = clip_rect;
    if (apart && open_for_tiles(context, tiles.picture, tiles))
        return;
    context.target.tiles(std::move(tiles));
}

// The tiles of an image layer, drawn.
void play_tiles(Bitmap& target, DisplayList::Tiles const& layer, int left = 0, int top = 0)
{
    float const w = layer.width;
    float const h = layer.height;
    int tiles = 0;
    for (float ty = layer.start_y; ty < layer.end_y && tiles < 100000; ty += layer.step_y) {
        for (float tx = layer.start_x; tx < layer.end_x && tiles < 100000; tx += layer.step_x) {
            ++tiles;
            if (layer.picture) {
                Rect const tile = snap(tx, ty, w, h);
                target.draw_scaled(*layer.picture, Rect { tile.x - left, tile.y - top, tile.width, tile.height });
            } else {
                paint_gradient(target, *layer.gradient, Area { tx, ty, w, h }, layer.clip, left, top);
            }
        }
    }
}

// The background images of a box, the last layer first: each sized by
// background-size against its positioning area, placed by
// background-position, tiled as background-repeat says, and clipped to
// its background-clip box.
// `layers_from` names the style whose image layers to draw when it is not
// the fragment's own: a background the body handed to the canvas is laid
// out as if it had been written on the root element (css-backgrounds-3
// §2.11.2), so the layers come from the body and the box from the root.
// `only` draws that one layer.
void paint_background_layers(Context& context, Fragment const& fragment, Rect const* over = nullptr,
    ComputedStyle const* layers_from = nullptr, std::optional<std::size_t> only = std::nullopt)
{
    ComputedStyle const& style = layers_from ? *layers_from : *fragment.style;
    std::vector<css::BackgroundImage> const& images = *style.background_images;
    auto const pick = [](auto const* list, std::size_t i, auto fallback) {
        if (!list || list->empty())
            return fallback;
        return (*list)[i % list->size()];
    };
    std::optional<Rect> const saved = context.target.clip();
    for (std::size_t n = images.size(); n-- > 0;) {
        css::BackgroundImage const& image = images[n];
        if (image.none() || (only && *only != n))
            continue;
        std::shared_ptr<Bitmap const> bitmap;
        if (!image.url.empty()) {
            if (!context.backgrounds)
                continue;
            auto const it = context.backgrounds->find(image.url);
            if (it == context.backgrounds->end() || !it->second)
                continue;
            // image-orientation: none (css-images-3 §6.2): as it was stored.
            bitmap = style.image_orientation_none ? as_stored(it->second) : it->second;
        }
        css::BackgroundRepeatPair const repeat
            = pick(style.background_repeats.get(), n, css::BackgroundRepeatPair {});
        css::BackgroundPosition const position
            = pick(style.background_positions.get(), n, css::BackgroundPosition {});
        css::BackgroundSize const size = pick(style.background_sizes.get(), n, css::BackgroundSize {});
        css::BackgroundBox const origin = pick(style.background_origins.get(), n, css::BackgroundBox::PaddingBox);
        css::BackgroundBox const clip = pick(style.background_clips.get(), n, css::BackgroundBox::BorderBox);
        css::BackgroundAttachment const attached = attachment_of(style, fragment, n);
        bool const local = attached == css::BackgroundAttachment::Local && !over;
        Area area = box_of(context, fragment, origin);
        // A transformed box's fixed background scrolls with it (css-transforms-1 §6).
        if (attached == css::BackgroundAttachment::Fixed && t_viewport && !fragment.transform && !style.transformed() && !style.will_change_contains)
            area = Area { t_viewport->x + context.dx, t_viewport->y + context.dy, t_viewport->width, t_viewport->height };
        else if (local)
            area = scrolled_box(context, fragment, origin);
        // The canvas takes the root's picture over the whole surface,
        // laid out from where the root's own box would have started it.
        Area const painting = over ? Area { static_cast<float>(over->x), static_cast<float>(over->y),
                                        static_cast<float>(over->width), static_cast<float>(over->height) }
            : local                    ? scrolled_box(context, fragment, clip)
                                       : box_of(context, fragment, clip);
        Rect clip_rect = snap(painting.x, painting.y, painting.width, painting.height);
        if (local) {
            Area const port = box_of(context, fragment, css::BackgroundBox::PaddingBox);
            clip_rect = intersect(clip_rect, snap(port.x, port.y, port.width, port.height));
        }
        if (saved)
            clip_rect = intersect(clip_rect, *saved);
        if (clip_rect.width <= 0 || clip_rect.height <= 0)
            continue;
        context.target.set_clip(clip_rect);
        std::size_t const rounds = context.target.round_clip_depth();
        if (!over && style.rounded()) {
            RoundedRect const curve = rounded_area(context, fragment, local && clip == css::BackgroundBox::BorderBox ? css::BackgroundBox::PaddingBox : clip);
            if (!curve.is_rectangular())
                context.target.push_round_clip(curve);
        }
        if (bitmap && !bitmap->natural.vector && !style.image_resolution.usual()) {
            // image-resolution (css-images-4 §5.1) over what image-set() says.
            css::BackgroundImage resolved = image;
            resolved.resolution *= style.image_resolution.of(bitmap->natural.resolution, context.device_scale);
            paint_image_layer(context, resolved, bitmap, repeat, position, size, area, painting, clip_rect);
        } else {
            paint_image_layer(context, image, bitmap, repeat, position, size, area, painting, clip_rect);
        }
        context.target.truncate_round_clips(rounds);
        context.target.set_clip(saved);
    }
}

// The darker and the lighter shade of a color, for the sides of an inset,
// outset, groove or ridge border that face away from the light or toward
// it (css-backgrounds-3 §4.2 leaves the shades to the engine; these are the
// shipping engines'): darker by a third of the brightest channel, lighter
// by a third, with black lightened to a dark gray and white darkened to a
// light one so that neither vanishes.
Color darker_shade(Color color)
{
    auto const scaled = [&](float multiplier) {
        auto const channel = [&](std::uint8_t value) {
            return static_cast<std::uint8_t>(std::clamp(static_cast<float>(value) * multiplier, 0.0f, 255.0f));
        };
        Color out = Color::rgb(channel(color.r), channel(color.g), channel(color.b));
        out.a = color.a;
        return out;
    };
    if (color.r == 255 && color.g == 255 && color.b == 255) {
        Color out = Color::rgb(0xab, 0xab, 0xab);
        out.a = color.a;
        return out;
    }
    float const brightest = static_cast<float>(std::max({ color.r, color.g, color.b })) / 255.0f;
    if (brightest <= 0)
        return color;
    return scaled(std::max(0.0f, (brightest - 0.33f) / brightest));
}

Color lighter_shade(Color color)
{
    float const brightest = static_cast<float>(std::max({ color.r, color.g, color.b })) / 255.0f;
    if (brightest <= 0) {
        Color out = Color::rgb(0x54, 0x54, 0x54);
        out.a = color.a;
        return out;
    }
    float const multiplier = std::min(1.0f, brightest + 0.33f) / brightest;
    auto const channel = [&](std::uint8_t value) {
        return static_cast<std::uint8_t>(std::clamp(static_cast<float>(value) * multiplier, 0.0f, 255.0f));
    };
    Color out = Color::rgb(channel(color.r), channel(color.g), channel(color.b));
    out.a = color.a;
    return out;
}

// A color toward the shadow or toward the light — but one already nearly
// black is not darkened further, and one already nearly white not
// lightened.
Color shaded(Color color, bool dark)
{
    auto const distance = [](Color a, int r, int g, int b) {
        int const dr = a.r - r;
        int const dg = a.g - g;
        int const db = a.b - b;
        return dr * dr + dg * dg + db * db;
    };
    if (dark)
        return distance(color, 0, 0, 0) > 3 * 0x20 * 0x20 ? darker_shade(color) : color;
    return distance(color, 255, 255, 255) > 3 * (255 - 0xeb) * (255 - 0xeb) ? lighter_shade(color) : color;
}

// What one side of a border, or of an outline, draws at a point `depth`
// into it from its outer edge and `along` it from its start, on a side
// `length` long: whether the point is inked, and in what color. The light
// falls from the top left, which decides the 3D styles' shades.
bool border_ink(css::BorderSide const& side, float depth, float along, float length, bool top_or_left, Color& out)
{
    float const width = side.width;
    switch (side.style) {
    case BorderStyle::None:
    case BorderStyle::Hidden:
        return false;
    case BorderStyle::Solid:
        out = side.color;
        return true;
    case BorderStyle::Double:
        // Two lines and the space between them, a third each; too thin
        // for three thirds, one line.
        out = side.color;
        return width < 3 || depth < width / 3 || depth >= width - width / 3;
    case BorderStyle::Inset:
    case BorderStyle::Outset:
        out = shaded(side.color, top_or_left == (side.style == BorderStyle::Inset));
        return true;
    case BorderStyle::Groove:
    case BorderStyle::Ridge: {
        // The outer half as an inset (groove) or outset (ridge) border, the
        // inner half the other way.
        bool const outer_half = depth < width / 2;
        bool const inset_half = outer_half == (side.style == BorderStyle::Groove);
        out = shaded(side.color, top_or_left == inset_half);
        return true;
    }
    case BorderStyle::Dotted: {
        // Dots a border's width across, one centred at each end and the
        // rest spread evenly between, at least a dot apart; round once
        // they are big enough to be seen round, square below.
        out = side.color;
        float const span = length - width;
        if (span <= 0)
            return true;
        float const gaps = std::max(1.0f, std::round(span / (2 * width)));
        float const spacing = span / gaps;
        float const nearest = std::clamp(std::round((along - width / 2) / spacing), 0.0f, gaps);
        float const dx = along - (width / 2 + nearest * spacing);
        float const dy = depth - width / 2;
        float const radius = width / 2;
        if (width < 3)
            return std::fabs(dx) <= radius;
        return dx * dx + dy * dy <= radius * radius;
    }
    case BorderStyle::Dashed: {
        // Dashes three widths long, one at each end, and gaps near that
        // long between them.
        out = side.color;
        float const dash = 3 * width;
        if (length <= 2 * dash)
            return true;
        float const count = std::max(2.0f, std::round((length + dash) / (2 * dash)));
        float const gap = (length - count * dash) / (count - 1);
        if (gap <= 0)
            return true;
        return std::fmod(along, dash + gap) < dash;
    }
    }
    return false;
}

// The ring between a shape and the same shape inset by four sides' widths:
// every pixel takes the side whose edge is nearest measured in that side's
// own width — which puts the seam between two sides on the corner's
// diagonal, where CSS 2.1 §8.5.4 asks for it — and is drawn as that side's
// style says there. Sides are top, right, bottom, left.
void paint_border_ring(Bitmap& target, RoundedRect const& outer, std::array<css::BorderSide const*, 4> const& sides)
{
    auto const drawn = [](css::BorderSide const& side) {
        return css::border_style_draws(side.style) && side.width > 0 ? side.width : 0.0f;
    };
    float const top = drawn(*sides[0]);
    float const right = drawn(*sides[1]);
    float const bottom = drawn(*sides[2]);
    float const left = drawn(*sides[3]);
    if (top <= 0 && right <= 0 && bottom <= 0 && left <= 0)
        return;
    RoundedRect const inner = outer.inset(left, top, right, bottom);
    float const outer_right = outer.x + outer.width;
    float const outer_bottom = outer.y + outer.height;
    auto const side_at = [&](float px, float py, Color& color) {
        float nearest = 0;
        int chosen = -1;
        float depth = 0;
        auto const consider = [&](int index, float width, float distance) {
            if (width <= 0)
                return;
            float const reach = distance / width;
            if (chosen >= 0 && reach >= nearest)
                return;
            nearest = reach;
            chosen = index;
            depth = distance;
        };
        consider(0, top, py - outer.y);
        consider(1, right, outer_right - px);
        consider(2, bottom, outer_bottom - py);
        consider(3, left, px - outer.x);
        if (chosen < 0)
            return false;
        bool const across = chosen == 0 || chosen == 2;
        float const along = across ? px - outer.x : py - outer.y;
        float const length = across ? outer.width : outer.height;
        return border_ink(*sides[static_cast<std::size_t>(chosen)], depth, along, length, chosen == 0 || chosen == 3, color);
    };
    // Solid sides of one color all round have no seam to find, and no
    // pattern inside them.
    bool const plain = [&] {
        Color const* first = nullptr;
        for (std::size_t i = 0; i < 4; ++i) {
            if (drawn(*sides[i]) <= 0)
                continue;
            if (sides[i]->style != BorderStyle::Solid)
                return false;
            if (first && !(*first == sides[i]->color))
                return false;
            first = &sides[i]->color;
        }
        return true;
    }();
    if (plain) {
        target.fill_ring(outer, inner, side_at);
        return;
    }
    // A seam between two colors, and the edge of a dot or a dash, crosses
    // pixels: each takes its share of what its quarters are inked with.
    target.fill_ring(outer, inner, [&](float px, float py, Color& color) {
        float red = 0;
        float green = 0;
        float blue = 0;
        float alpha = 0;
        int found = 0;
        for (float const dy : { -0.25f, 0.25f }) {
            for (float const dx : { -0.25f, 0.25f }) {
                Color sample;
                if (!side_at(px + dx, py + dy, sample))
                    continue;
                ++found;
                float const share = static_cast<float>(sample.a) / 255.0f;
                red += static_cast<float>(sample.r) * share;
                green += static_cast<float>(sample.g) * share;
                blue += static_cast<float>(sample.b) * share;
                alpha += share;
            }
        }
        if (found == 0)
            return false;
        if (alpha <= 0) {
            color = Color { 0, 0, 0, 0 };
            return true;
        }
        color = Color::rgb(static_cast<std::uint8_t>(std::clamp(red / alpha + 0.5f, 0.0f, 255.0f)),
            static_cast<std::uint8_t>(std::clamp(green / alpha + 0.5f, 0.0f, 255.0f)),
            static_cast<std::uint8_t>(std::clamp(blue / alpha + 0.5f, 0.0f, 255.0f)));
        color.a = static_cast<std::uint8_t>(std::clamp(alpha / 4 * 255.0f + 0.5f, 0.0f, 255.0f));
        return true;
    });
}

// A box's four borders around the shape given (its border box, curved or
// not).
void paint_rounded_borders(Context& context, Fragment const& fragment, RoundedRect const& outer)
{
    ComputedStyle const& style = *fragment.style;
    context.target.border_ring(outer, { &style.border_top, &style.border_right, &style.border_bottom, &style.border_left });
}

// --- Shadows ----------------------------------------------------------------------

// A shadow larger than this many pixels is laid down unblurred: the blur
// costs time in proportion, and nothing that size is a soft edge anyone sees.
constexpr std::size_t max_blurred_shadow_pixels = std::size_t { 1 } << 24;

// css-backgrounds-3 §6.1.1 and §4.2's "outset-adjusted border radius": a
// corner's radius moved by a spread distance. Shrunk, it loses the spread
// and stops at zero. Grown — an outer shadow's shape, or an inset shadow's
// hole under a negative spread, as the engines all draw it — a small radius
// on a rectangular box grows by less than the spread, so that a nearly
// sharp corner does not turn round; `coverage` (twice the corner's smaller
// share of the box's sides) leaves a nearly elliptical box as round as it
// was.
float spread_radius(float radius, float spread, float coverage)
{
    if (spread <= 0)
        return std::max(0.0f, radius + spread);
    if (radius > spread || coverage > 1)
        return radius + spread;
    float const t = 1 - radius / spread;
    return radius + spread * (1 - t * t * t * (1 - coverage * coverage * coverage));
}

// A box's shape moved by an offset and grown (or, below zero, shrunk) by a
// spread distance on every side: an outer shadow's shape, or an inset
// shadow's hole.
RoundedRect spread_shape(RoundedRect const& box, float dx, float dy, float spread)
{
    RoundedRect shape = box;
    shape.x = box.x + dx - spread;
    shape.y = box.y + dy - spread;
    shape.width = std::max(0.0f, box.width + 2 * spread);
    shape.height = std::max(0.0f, box.height + 2 * spread);
    auto const corner = [&](float& x, float& y) {
        float const coverage = box.width > 0 && box.height > 0 ? 2 * std::min(x / box.width, y / box.height) : 0;
        x = spread_radius(x, spread, coverage);
        y = spread_radius(y, spread, coverage);
    };
    corner(shape.top_left_x, shape.top_left_y);
    corner(shape.top_right_x, shape.top_right_y);
    corner(shape.bottom_right_x, shape.bottom_right_y);
    corner(shape.bottom_left_x, shape.bottom_left_y);
    shape.settle();
    return shape;
}

Rect intersected(Rect const& a, Rect const& b)
{
    int const left = std::max(a.x, b.x);
    int const top = std::max(a.y, b.y);
    int const right = std::min(a.x + a.width, b.x + b.width);
    int const bottom = std::min(a.y + a.height, b.y + b.height);
    return Rect { left, top, std::max(0, right - left), std::max(0, bottom - top) };
}

// The pixels a shadow blurred `margin` beyond `bounds` can reach and still
// be seen: no further than that reach beyond the target's edges.
Rect shadow_work_area(Context const& context, Rect bounds, int margin)
{
    Rect const grown { bounds.x - margin, bounds.y - margin, bounds.width + 2 * margin, bounds.height + 2 * margin };
    Rect const reach { -margin, -margin, context.target.width() + 2 * margin, context.target.height() + 2 * margin };
    return intersected(grown, reach);
}

// How far a blur radius reaches: three deviations, the blur's deviation
// being half the radius (css-backgrounds-3 §7.1).
int blur_margin(float blur)
{
    return blur > 0 ? static_cast<int>(std::ceil(static_cast<double>(blur) / 2 * 3)) + 1 : 0;
}

// `color` laid over the target through `mask` (one value per pixel of
// `area`, 0 to 1).
void paint_through_mask(Bitmap& target, std::vector<float> const& mask, Rect const& area, Color color)
{
    for (int y = 0; y < area.height; ++y) {
        for (int x = 0; x < area.width; ++x) {
            float const a = mask[static_cast<std::size_t>(y) * static_cast<std::size_t>(area.width) + static_cast<std::size_t>(x)];
            if (a <= 0)
                continue;
            Color shade = color;
            shade.a = static_cast<std::uint8_t>(std::lround(static_cast<float>(color.a) * std::min(a, 1.0f)));
            if (shade.a != 0)
                target.blend_pixel(area.x + x, area.y + y, shade);
        }
    }
}

// The coverage of `shape` over `area`, 0 to 1 per pixel.
std::vector<float> coverage_of(RoundedRect const& shape, Rect const& area)
{
    std::vector<float> plane(static_cast<std::size_t>(area.width) * static_cast<std::size_t>(area.height), 0);
    Rect const inside = intersected(area, shape.bounds());
    for (int y = inside.y; y < inside.y + inside.height; ++y) {
        for (int x = inside.x; x < inside.x + inside.width; ++x)
            plane[static_cast<std::size_t>(y - area.y) * static_cast<std::size_t>(area.width) + static_cast<std::size_t>(x - area.x)]
                = static_cast<float>(shape.coverage(x, y)) / 255.0f;
    }
    return plane;
}

// css-backgrounds-3 §7.1: the outer shadows, under the background, drawn
// only outside the border box; the first in the list on top.
void paint_outer_shadows(Context& context, Fragment const& fragment, RoundedRect const& border_box)
{
    ComputedStyle const& style = *fragment.style;
    for (auto it = style.box_shadow->rbegin(); it != style.box_shadow->rend(); ++it) {
        css::Shadow const& shadow = *it;
        Color const color = shadow.current_color ? style.color : shadow.color;
        if (shadow.inset || color.a == 0)
            continue;
        int const margin = blur_margin(shadow.blur);
        // A piece of an inline box broken across lines casts the shadow of
        // the box as if it were unbroken (css-break-3 §5.4): past an edge
        // the box carries on beyond, the box is taken to run on, and the
        // shadow is cut where the piece ends.
        RoundedRect box = border_box;
        float const far = static_cast<float>(margin) + std::fabs(shadow.x) + std::fabs(shadow.spread) + 2;
        if (fragment.open_left) {
            box.x -= far;
            box.width += far;
            box.top_left_x = box.top_left_y = box.bottom_left_x = box.bottom_left_y = 0;
        }
        if (fragment.open_right) {
            box.width += far;
            box.top_right_x = box.top_right_y = box.bottom_right_x = box.bottom_right_y = 0;
        }
        RoundedRect const shape = spread_shape(box, shadow.x, shadow.y, shadow.spread);
        if (shape.is_empty())
            continue;
        Rect const area = shadow_work_area(context, shape.bounds(), margin);
        if (area.width <= 0 || area.height <= 0)
            continue;
        DisplayList::Shadow cast { shape, box, area, shadow.blur, false, {}, {} };
        if (fragment.open_left)
            cast.cut_left = static_cast<int>(std::lround(border_box.x));
        if (fragment.open_right)
            cast.cut_right = static_cast<int>(std::lround(border_box.x + border_box.width));
        context.target.outer_shadow(std::move(cast), color);
    }
}

// An outer shadow, drawn: its shape's coverage over the area, blurred, kept
// off the border box, and laid down in its color.
void play_outer_shadow(Bitmap& target, DisplayList::Shadow const& shadow, Color color, int left = 0, int top = 0)
{
    RoundedRect const& shape = shadow.shape;
    RoundedRect const& border_box = shadow.box;
    Rect const& area = shadow.area;
    std::vector<float> mask = coverage_of(shape, area);
    if (shadow.blur > 0 && mask.size() <= max_blurred_shadow_pixels)
        gaussian_plane(mask, area.width, area.height, static_cast<double>(shadow.blur) / 2);
    // The box itself casts it: none falls inside the border box.
    Rect const under = intersected(area, border_box.bounds());
    for (int y = under.y; y < under.y + under.height; ++y) {
        for (int x = under.x; x < under.x + under.width; ++x) {
            float& a = mask[static_cast<std::size_t>(y - area.y) * static_cast<std::size_t>(area.width) + static_cast<std::size_t>(x - area.x)];
            a *= 1.0f - static_cast<float>(border_box.coverage(x, y)) / 255.0f;
        }
    }
    // Cut where the box's piece ends and the box carries on.
    if (shadow.cut_left || shadow.cut_right) {
        int const from = shadow.cut_left.value_or(area.x);
        int const to = shadow.cut_right.value_or(area.x + area.width);
        for (int y = 0; y < area.height; ++y) {
            for (int x = area.x; x < area.x + area.width; ++x) {
                if (x < from || x >= to)
                    mask[static_cast<std::size_t>(y) * static_cast<std::size_t>(area.width) + static_cast<std::size_t>(x - area.x)] = 0;
            }
        }
    }
    paint_through_mask(target, mask, Rect { area.x - left, area.y - top, area.width, area.height }, color);
}

// The inset shadows, over the background and under the border: the padding
// box shaded but for a hole the shadow's shape cuts, moved by the offset and
// shrunk by the spread, its edge blurred.
void paint_inset_shadows(Context& context, Fragment const& fragment)
{
    ComputedStyle const& style = *fragment.style;
    RoundedRect const padding = rounded_area(context, fragment, css::BackgroundBox::PaddingBox);
    if (padding.is_empty())
        return;
    for (auto it = style.box_shadow->rbegin(); it != style.box_shadow->rend(); ++it) {
        css::Shadow const& shadow = *it;
        Color const color = shadow.current_color ? style.color : shadow.color;
        if (!shadow.inset || color.a == 0)
            continue;
        RoundedRect const hole = spread_shape(padding, shadow.x, shadow.y, -shadow.spread);
        int const margin = blur_margin(shadow.blur);
        Rect const area = shadow_work_area(context, padding.bounds(), margin);
        if (area.width <= 0 || area.height <= 0)
            continue;
        context.target.inset_shadow(DisplayList::Shadow { hole, padding, area, shadow.blur, hole.is_empty(), {}, {} }, color);
    }
}

// An inset shadow, drawn: the padding box shaded but for the hole, the
// hole's edge blurred.
void play_inset_shadow(Bitmap& target, DisplayList::Shadow const& shadow, Color color, int left = 0, int top = 0)
{
    RoundedRect const& hole = shadow.shape;
    RoundedRect const& padding = shadow.box;
    Rect const& area = shadow.area;
    std::vector<float> mask = shadow.whole
        ? std::vector<float>(static_cast<std::size_t>(area.width) * static_cast<std::size_t>(area.height), 0)
        : coverage_of(hole, area);
    if (shadow.blur > 0 && mask.size() <= max_blurred_shadow_pixels)
        gaussian_plane(mask, area.width, area.height, static_cast<double>(shadow.blur) / 2);
    for (int y = 0; y < area.height; ++y) {
        for (int x = 0; x < area.width; ++x) {
            float& a = mask[static_cast<std::size_t>(y) * static_cast<std::size_t>(area.width) + static_cast<std::size_t>(x)];
            a = (1.0f - a) * static_cast<float>(padding.coverage(area.x + x, area.y + y)) / 255.0f;
        }
    }
    paint_through_mask(target, mask, Rect { area.x - left, area.y - top, area.width, area.height }, color);
}

bool casts_shadow(ComputedStyle const& style, bool inset)
{
    if (!style.box_shadow)
        return false;
    return std::any_of(style.box_shadow->begin(), style.box_shadow->end(), [inset](css::Shadow const& s) { return s.inset == inset; });
}

// border-image (css-backgrounds-3 §6): the picture cut in nine by its
// slices, the corners drawn in the corners of the border image area, the
// sides and the middle stretched or tiled between them. False when there is
// no picture to draw, and the border's own styles show.
bool paint_border_image(Context& context, Fragment const& fragment)
{
    ComputedStyle const& style = *fragment.style;
    css::BorderImage const& image = *style.border_image;
    using Measure = css::BorderImage::Measure;
    using Repeat = css::BorderImage::Repeat;
    if (image.source.none())
        return false;
    std::array<float, 4> const border { style.border_top.width, style.border_right.width, style.border_bottom.width, style.border_left.width };
    float const device = context.device_scale > 0 ? context.device_scale : 1.0f;
    // The area the picture is drawn over.
    std::array<float, 4> out {};
    for (std::size_t i = 0; i < 4; ++i)
        out[i] = image.outset[i].kind == Measure::Kind::Number ? image.outset[i].number * border[i] : resolve_length(image.outset[i].length, 0);
    Area const area { fragment.x + context.dx - out[3], fragment.y + context.dy - out[0], fragment.width + out[1] + out[3],
        fragment.height + out[0] + out[2] };
    Rect const whole = snap(area.x, area.y, area.width, area.height);
    if (whole.is_empty() || static_cast<long long>(whole.width) * whole.height > 64LL * 1024 * 1024)
        return true;
    // The picture's size is all that is read of it here: a gradient is
    // painted, and the pieces are cut, when the list is played.
    struct Size {
        int across = 0;
        int down = 0;
        int width() const { return across; }
        int height() const { return down; }
    };
    Size size;
    Size const* const picture = &size;
    DisplayList::BorderImage recorded;
    float per_px = 1; // picture pixels in one of its own px
    if (image.source.gradient) {
        // A gradient has no size of its own: it takes the area's.
        recorded.gradient = image.source.gradient;
        size = Size { whole.width, whole.height };
        per_px = device;
    } else {
        if (!context.backgrounds)
            return false;
        auto const it = context.backgrounds->find(image.source.url);
        if (it == context.backgrounds->end() || !it->second)
            return false;
        recorded.picture = style.image_orientation_none ? as_stored(it->second) : it->second;
        size = Size { recorded.picture->width(), recorded.picture->height() };
        per_px = (it->second->natural.density > 0 ? it->second->natural.density : 1.0f) * (image.source.resolution > 0 ? image.source.resolution : 1.0f);
    }
    recorded.width = size.across;
    recorded.height = size.down;
    if (picture->width() <= 0 || picture->height() <= 0)
        return false;
    // The slices, in the picture's pixels; the widths they are drawn at.
    std::array<int, 4> cut {};
    std::array<float, 4> wide {};
    for (std::size_t i = 0; i < 4; ++i) {
        bool const across = i % 2 == 1;
        int const side = across ? picture->width() : picture->height();
        Measure const& slice = image.slice[i];
        float const at = slice.kind == Measure::Kind::Number ? slice.number * per_px : resolve_length(slice.length, static_cast<float>(side));
        cut[i] = static_cast<int>(std::clamp(at + 0.5f, 0.0f, static_cast<float>(side)));
        Measure const& width = image.width[i];
        wide[i] = width.kind == Measure::Kind::Number ? width.number * border[i]
            : width.kind == Measure::Kind::Auto       ? static_cast<float>(cut[i]) / per_px * device
                                                      : resolve_length(width.length, across ? area.width : area.height);
        wide[i] = std::max(0.0f, wide[i]);
    }
    // Sides that would overlap are all made smaller together.
    float shrink = 1;
    if (wide[1] + wide[3] > 0)
        shrink = std::min(shrink, area.width / (wide[1] + wide[3]));
    if (wide[0] + wide[2] > 0)
        shrink = std::min(shrink, area.height / (wide[0] + wide[2]));
    for (float& side : wide)
        side *= shrink;
    // One of the nine: its place in the picture, and on the page.
    auto const piece = [&](int sx, int sy, int sw, int sh, Rect const& to, float tile_w, float tile_h, Repeat along_x, Repeat along_y) {
        if (sw <= 0 || sh <= 0 || to.is_empty())
            return;
        // Where the tiles start along an axis, how long one is and how far
        // apart two stand.
        using Run = DisplayList::BorderImage::Run;
        auto const run = [](Repeat way, float origin, float room, float tile) -> Run {
            if (way == Repeat::Stretch || !(tile > 0))
                return { origin, room, room, 1 };
            if (way == Repeat::Round) {
                float const count = std::max(1.0f, std::floor(room / tile + 0.5f));
                return { origin, room / count, room / count, static_cast<int>(count) };
            }
            if (way == Repeat::Space) {
                float const count = std::floor(room / tile + 0.001f);
                if (count < 1)
                    return { origin, tile, tile, 0 };
                float const gap = (room - count * tile) / (count + 1);
                return { origin + gap, tile, tile + gap, static_cast<int>(count) };
            }
            // Tiled out from one centered.
            float const before = std::ceil((room - tile) / 2 / tile);
            return { origin + (room - tile) / 2 - before * tile, tile, tile, static_cast<int>(2 * before) + 1 };
        };
        Run const x = run(along_x, static_cast<float>(to.x), static_cast<float>(to.width), tile_w);
        Run const y = run(along_y, static_cast<float>(to.y), static_cast<float>(to.height), tile_h);
        if (static_cast<long long>(x.count) * y.count > 100000)
            return;
        recorded.pieces.push_back(DisplayList::BorderImage::Piece { sx, sy, sw, sh, to, x, y });
    };
    int const x0 = whole.x;
    int const x3 = whole.right();
    int const y0 = whole.y;
    int const y3 = whole.bottom();
    int const x1 = round_px(area.x + wide[3]);
    int const x2 = std::max(x1, round_px(area.x + area.width - wide[1]));
    int const y1 = round_px(area.y + wide[0]);
    int const y2 = std::max(y1, round_px(area.y + area.height - wide[2]));
    int const mid_w = picture->width() - cut[3] - cut[1];
    int const mid_h = picture->height() - cut[0] - cut[2];
    int const right_x = picture->width() - cut[1];
    int const bottom_y = picture->height() - cut[2];
    auto const scale = [&](std::size_t i) { return cut[i] > 0 ? wide[i] / static_cast<float>(cut[i]) : 0.0f; };
    Repeat const still = Repeat::Stretch;
    piece(0, 0, cut[3], cut[0], Rect { x0, y0, x1 - x0, y1 - y0 }, 0, 0, still, still);
    piece(right_x, 0, cut[1], cut[0], Rect { x2, y0, x3 - x2, y1 - y0 }, 0, 0, still, still);
    piece(0, bottom_y, cut[3], cut[2], Rect { x0, y2, x1 - x0, y3 - y2 }, 0, 0, still, still);
    piece(right_x, bottom_y, cut[1], cut[2], Rect { x2, y2, x3 - x2, y3 - y2 }, 0, 0, still, still);
    float const across = static_cast<float>(std::max(0, mid_w));
    float const down = static_cast<float>(std::max(0, mid_h));
    piece(cut[3], 0, mid_w, cut[0], Rect { x1, y0, x2 - x1, y1 - y0 }, across * scale(0), 0, image.repeat_x, still);
    piece(cut[3], bottom_y, mid_w, cut[2], Rect { x1, y2, x2 - x1, y3 - y2 }, across * scale(2), 0, image.repeat_x, still);
    piece(0, cut[0], cut[3], mid_h, Rect { x0, y1, x1 - x0, y2 - y1 }, 0, down * scale(3), still, image.repeat_y);
    piece(right_x, cut[0], cut[1], mid_h, Rect { x2, y1, x3 - x2, y2 - y1 }, 0, down * scale(1), still, image.repeat_y);
    if (image.fill) {
        // The middle is scaled as the sides beside it: the top's (or the
        // bottom's) across, the left's (or the right's) down.
        float const by_x = scale(0) > 0 ? scale(0) : scale(2) > 0 ? scale(2) : device / per_px;
        float const by_y = scale(3) > 0 ? scale(3) : scale(1) > 0 ? scale(1) : device / per_px;
        piece(cut[3], cut[0], mid_w, mid_h, Rect { x1, y1, x2 - x1, y2 - y1 }, across * by_x, down * by_y, image.repeat_x, image.repeat_y);
    }
    context.target.border_image(std::move(recorded), whole);
    return true;
}

// A border image, drawn: each of its pieces cut from the picture and laid
// through its place, stretched or tiled.
void play_border_image(Bitmap& target, DisplayList::BorderImage const& image, int left = 0, int top = 0)
{
    Bitmap const* picture = image.picture.get();
    std::optional<Bitmap> drawn;
    if (image.gradient) {
        drawn.emplace(image.width, image.height, Color::rgba(0, 0, 0, 0));
        Rect const all { 0, 0, image.width, image.height };
        paint_gradient(*drawn, *image.gradient, Area { 0, 0, static_cast<float>(image.width), static_cast<float>(image.height) }, all);
        picture = &*drawn;
    }
    for (DisplayList::BorderImage::Piece const& piece : image.pieces) {
        Bitmap part(piece.width, piece.height, Color::rgba(0, 0, 0, 0));
        part.blit(*picture, -piece.x, -piece.y);
        DisplayList::BorderImage::Run const& x = piece.across;
        DisplayList::BorderImage::Run const& y = piece.down;
        Rect const to { piece.to.x - left, piece.to.y - top, piece.to.width, piece.to.height };
        std::optional<Rect> const saved = target.clip();
        target.set_clip(saved ? intersect(to, *saved) : to);
        for (int row = 0; row < y.count; ++row) {
            for (int column = 0; column < x.count; ++column) {
                Rect const tile = snap(x.start + static_cast<float>(column) * x.step, y.start + static_cast<float>(row) * y.step, x.size, y.size);
                target.draw_scaled(part, Rect { tile.x - left, tile.y - top, tile.width, tile.height });
            }
        }
        target.set_clip(saved);
    }
}

// The color of a box's background, over the last layer's clip box.
void paint_background_color(Context& context, Fragment const& fragment)
{
    ComputedStyle const& style = *fragment.style;
    if (style.background_color.a == 0)
        return;
    css::BackgroundBox clip = css::BackgroundBox::BorderBox;
    if (style.background_clips && !style.background_clips->empty())
        clip = style.background_clips->back();
    // Under a last layer that scrolls with the contents the color does too.
    std::size_t const last = style.background_images && !style.background_images->empty() ? style.background_images->size() - 1 : 0;
    bool const local = attachment_of(style, fragment, last) == css::BackgroundAttachment::Local;
    if (local && clip == css::BackgroundBox::BorderBox)
        clip = css::BackgroundBox::PaddingBox;
    if (style.rounded() && !rounded_box(context, fragment).is_rectangular()) {
        context.target.fill_rounded(rounded_area(context, fragment, clip), style.background_color);
        return;
    }
    Area const area = local ? scrolled_box(context, fragment, clip) : box_of(context, fragment, clip);
    Rect shown = snap(area.x, area.y, area.width, area.height);
    if (local) {
        Area const port = box_of(context, fragment, css::BackgroundBox::PaddingBox);
        shown = intersect(shown, snap(port.x, port.y, port.width, port.height));
    }
    context.target.fill_rect(shown, style.background_color);
}

// A background whose layers are mixed with one another, or cut to the text
// in the box: the color and then each layer, last first, drawn apart, cut,
// and laid by its mode on a picture of the background alone, for it blends
// with nothing behind the box (compositing-1 §3.4).
void paint_background_apart(Context& context, Fragment const& fragment)
{
    ComputedStyle const& style = *fragment.style;
    Area const box = box_of(context, fragment, css::BackgroundBox::BorderBox);
    Rect area = intersect(snap(box.x, box.y, box.width, box.height), Rect { 0, 0, context.target.width(), context.target.height() });
    if (std::optional<Rect> const held = context.target.clip())
        area = intersect(area, *held);
    if (area.is_empty())
        return;
    // The plane the background is put together on, and on it a plane for
    // the ink and one for each layer: all of the box's size.
    auto const apart = [&] {
        Context inside { context.target, context.dx - static_cast<float>(area.x), context.dy - static_cast<float>(area.y), context.backgrounds,
            context.canvas_owner, context.scrolls };
        inside.device_scale = context.device_scale;
        inside.elisions = context.elisions;
        return inside;
    };
    auto const plane = [&] {
        DisplayList::Group group;
        group.area = area;
        return group;
    };
    context.target.begin_group(DisplayList::Kind::Apart, plane());
    if (style.background_clips_text()) {
        context.target.begin_group(DisplayList::Kind::Ink, plane());
        Context inside = apart();
        inside.ink_alone = Color::rgb(0, 0, 0);
        inside.line_holder = context.line_holder;
        paint_text_ink(inside, fragment);
        context.target.end_group();
    }
    auto const clip_of = [&](std::size_t n) {
        return style.background_clips && !style.background_clips->empty() ? (*style.background_clips)[n % style.background_clips->size()]
                                                                          : css::BackgroundBox::BorderBox;
    };
    {
        Context inside = apart();
        paint_background_color(inside, fragment);
        if (style.background_clips && !style.background_clips->empty() && style.background_clips->back() == css::BackgroundBox::Text)
            context.target.cut_to_ink();
    }
    std::size_t const layers = style.background_images ? style.background_images->size() : 0;
    for (std::size_t n = layers; n-- > 0;) {
        if ((*style.background_images)[n].none())
            continue;
        DisplayList::Group layer = plane();
        layer.cut = clip_of(n) == css::BackgroundBox::Text;
        layer.blend = style.background_blends && !style.background_blends->empty()
            ? (*style.background_blends)[n % style.background_blends->size()]
            : css::BlendMode::Normal;
        context.target.begin_group(DisplayList::Kind::ApartLayer, std::move(layer));
        Context inside = apart();
        paint_background_layers(inside, fragment, nullptr, nullptr, n);
        context.target.end_group();
    }
    context.target.end_group();
}

bool paints_background_apart(ComputedStyle const& style)
{
    return style.background_clips_text()
        || (style.background_blends && style.background_images
            && std::any_of(style.background_blends->begin(), style.background_blends->end(),
                [](css::BlendMode mode) { return mode != css::BlendMode::Normal; }));
}

void paint_background_and_borders(Context& context, Fragment const& fragment,
    bool skip_it)
{
    ComputedStyle const& style = *fragment.style;
    bool const skip_background = skip_it || &fragment == context.canvas_owner;
    float const x = fragment.x + context.dx;
    float const y = fragment.y + context.dy;
    RoundedRect const shape = style.rounded() ? rounded_box(context, fragment) : RoundedRect {};
    bool const round = !shape.is_rectangular();
    if (casts_shadow(style, false))
        paint_outer_shadows(context, fragment, rounded_box(context, fragment));
    if (!skip_background && paints_background_apart(style)) {
        paint_background_apart(context, fragment);
    } else if (!skip_background) {
        paint_background_color(context, fragment);
        if (style.background_images && !style.background_images->empty())
            paint_background_layers(context, fragment);
    }
    if (casts_shadow(style, true))
        paint_inset_shadows(context, fragment);
    if (style.border_image && paint_border_image(context, fragment))
        return;

    if (round) {
        paint_rounded_borders(context, fragment, shape);
        return;
    }
    // Sides that meet in different colors, or in one that lets the page
    // show through, meet along the corner's diagonal (CSS 2.1 §8.5.4):
    // each side is the trapezoid, or the triangle, the diagonals leave it,
    // and no corner is painted twice.
    {
        int drawn = 0;
        bool same = true;
        bool opaque = true;
        Color const* first = nullptr;
        bool patterned = false;
        for (css::BorderSide const* const side : { &style.border_top, &style.border_right, &style.border_bottom, &style.border_left }) {
            if (!css::border_style_draws(side->style) || side->width <= 0)
                continue;
            ++drawn;
            patterned = patterned || side->style != BorderStyle::Solid;
            opaque = opaque && side->color.a == 255;
            if (first && !(*first == side->color))
                same = false;
            first = &side->color;
        }
        // Dots, dashes, two lines and shades are drawn by the ring too.
        if (patterned || (drawn > 1 && (!same || !opaque))) {
            paint_rounded_borders(context, fragment, rounded_box(context, fragment));
            return;
        }
    }

    if (style.border_top.style == BorderStyle::Solid && style.border_top.width > 0)
        context.target.fill_rect(snap(x, y, fragment.width, style.border_top.width),
            style.border_top.color);
    if (style.border_bottom.style == BorderStyle::Solid && style.border_bottom.width > 0)
        context.target.fill_rect(snap(x, y + fragment.height - style.border_bottom.width,
                                     fragment.width, style.border_bottom.width),
            style.border_bottom.color);
    if (style.border_left.style == BorderStyle::Solid && style.border_left.width > 0)
        context.target.fill_rect(snap(x, y, style.border_left.width, fragment.height),
            style.border_left.color);
    if (style.border_right.style == BorderStyle::Solid && style.border_right.width > 0)
        context.target.fill_rect(snap(x + fragment.width - style.border_right.width, y,
                                     style.border_right.width, fragment.height),
            style.border_right.color);
}

// --- Text decorations (css-text-decor-4) ------------------------------------

// The bands a run's decorations draw (DecorationBand, DisplayList.h), the underlines and overlines or the
// line-throughs (`through`): an `auto` or `from-font` thickness and position
// from the decorated text's own font, its own lines where it gives them
// (OpenType `post` and `OS/2`), as Chrome draws them; a length or a
// percentage from the decorating box's.
std::vector<DecorationBand> decoration_bands(TextRun const& run, ComputedStyle const& style, bool through)
{
    std::vector<DecorationBand> out;
    if (!run.fonts)
        return out;
    text::Face const& face = run.fonts->primary();
    text::FaceMetrics const own = face.metrics(style.font_size);
    text::FaceMetrics font = own;
    if (style.font_variation_settings) {
        if (text::TrueTypeFont const* const varied = face.truetype_font(); varied && varied->units_per_em() > 0) {
            // A variable font's lines at the instance asked for.
            float const scale = style.font_size / static_cast<float>(varied->units_per_em());
            auto const delta = [&](char const (&tag)[5]) {
                std::uint32_t name = 0;
                for (int i = 0; i < 4; ++i)
                    name = name << 8 | static_cast<unsigned char>(tag[i]);
                return varied->metric_delta(name, *style.font_variation_settings) * scale;
            };
            font.underline_offset -= delta("undo");
            font.underline_thickness += delta("unds");
            font.strikeout_offset += delta("stro");
            font.strikeout_thickness += delta("strs");
        }
    }
    // Text set down the page has its underline at a side (§2.6): the left
    // one is where its under edge is, and the overline goes to the other.
    // (Laid all on its side the text is set as horizontal text is.)
    bool const sided = (run.mode == css::WritingMode::VerticalRl || run.mode == css::WritingMode::VerticalLr)
        && style.text_orientation != css::TextOrientation::Sideways;
    std::vector<css::Decoration> const worn = style.all_decorations();
    for (std::size_t at = 0; at < worn.size(); ++at) {
        css::Decoration const& decoration = worn[at];
        std::optional<DecorationBand::Stretch> drawn;
        if (decoration.inset && run.decor && at < run.decor->drawn.size())
            drawn = DecorationBand::Stretch { run.decor->drawn[at].from, run.decor->drawn[at].to };
        // One thickness and one place all along a line, whatever the size of
        // the text under it: those of the decorating box's own (§2.3).
        // A block's lines are those of the inline box its text is all in,
        // which has the font of the block the line is in.
        float const box_size = decoration.of_block && run.line_font_size > 0 ? run.line_font_size : decoration.font_size;
        float const of_box = style.font_size > 0 ? box_size / style.font_size : 1.0f;
        float thickness = 0;
        switch (decoration.thickness.kind) {
        case css::DecorationLength::Kind::Auto:
        case css::DecorationLength::Kind::FromFont:
            thickness = font.underline_thickness > 0 ? font.underline_thickness * of_box : box_size / 14.0f;
            break;
        case css::DecorationLength::Kind::Length:
        case css::DecorationLength::Kind::Percent:
            thickness = decoration.thickness.px_at(decoration.font_size);
            break;
        }
        // Whole device pixels, at least one, floored as Firefox floors it:
        // a line of 2.3px or 2.7px is drawn 2px thick, every style alike.
        thickness = std::max(1.0f, std::floor(thickness));
        // A double line is two strokes a stroke apart; a wavy one swings a
        // stroke and a half either side of its middle.
        float const extent = decoration.style == css::DecorationStyle::Double ? 3 * thickness
            : decoration.style == css::DecorationStyle::Wavy                ? 4 * thickness
                                                                             : thickness;
        bool const offset_given = decoration.offset.kind == css::DecorationLength::Kind::Length
            || decoration.offset.kind == css::DecorationLength::Kind::Percent;
        float const offset = offset_given ? decoration.offset.px_at(decoration.font_size) : 0;
        // A block's lines run at the line's own baseline, wherever a
        // sub- or superscript has moved this run's.
        float const shift = decoration.on_line_baseline ? -run.root_shift : 0.0f;
        auto const add = [&](std::uint8_t line, float top) {
            out.push_back(DecorationBand { line, top + shift, thickness, extent, decoration.style, decoration.color,
                decoration.on_line_baseline, drawn });
        };
        if (!through) {
            if (decoration.lines & css::DecorationLine::Underline) {
                // §4.1–§4.2: under the text's under edge with `under`, else
                // the font's own position; a given offset is taken from the
                // under edge or from the baseline instead.
                float top = 0;
                if (sided)
                    top = (decoration.position & css::UnderlinePosition::Right) ? -own.ascent - extent - offset : own.descent + offset;
                else if (decoration.position & css::UnderlinePosition::Under)
                    top = own.descent + offset;
                else if (offset_given && !(decoration.position & css::UnderlinePosition::FromFont))
                    top = offset;
                else
                    top = (font.underline_thickness > 0 ? font.underline_offset * of_box : box_size / 16.0f + 1.0f) + offset;
                add(css::DecorationLine::Underline, top);
            }
            if (decoration.lines & css::DecorationLine::Overline)
                // Above the decorating box's em box (Firefox's position): one
                // height across the line however small or raised the text
                // under it, the band ending where the em box begins.
                add(css::DecorationLine::Overline,
                    sided && (decoration.position & css::UnderlinePosition::Right) ? own.descent : -face.metrics(decoration.font_size).ascent - extent);
        } else if (decoration.lines & css::DecorationLine::LineThrough) {
            // Through the middle of the lower-case letters: the font's
            // strikeout, else half the x-height, else a quarter em.
            float const middle = font.strikeout_thickness > 0 ? font.strikeout_offset - font.strikeout_thickness / 2.0f
                : font.x_height > 0                            ? font.x_height / 2.0f
                                                               : style.font_size / 4.0f;
            add(css::DecorationLine::LineThrough, -middle - extent / 2.0f);
        }
    }
    return out;
}

// css-text-decor-4 §5.1 (skip-ink): the stretches along a horizontal run
// where its glyphs' ink crosses a band, each widened along the line by a
// stroke on either side. Only ink inside the band counts: a thick line just
// under the baseline is not cut by the letters it sits under. The glyphs
// are drawn once into a mask as tall as the band and read a column at a
// time.
std::vector<std::pair<float, float>> ink_gaps(DisplayList::GlyphRun::Style const& style, text::ShapedText const& shaped, float left,
    DecorationBand const& band)
{
    // Widened by the line's thickness, but never by more than 13px (as
    // Chrome does): a thicker line over a thinner one leaves the same gaps.
    float const pad = std::min(band.thickness, 13.0f);
    float const over = band.top;
    float const under = band.top + band.extent;
    float width = 0;
    for (text::PlacedGlyph const& glyph : shaped.glyphs)
        width += glyph.advance + glyph.word_space;
    int const columns = static_cast<int>(std::ceil(width)) + 2;
    int const rows = std::max(1, static_cast<int>(std::round(under - over)));
    if (columns <= 2 || rows <= 0 || static_cast<long long>(columns) * rows > 4'000'000)
        return {};
    Bitmap ink(columns, rows, Color::rgba(0, 0, 0, 0));
    float x = 1;
    for (text::PlacedGlyph const& glyph : shaped.glyphs) {
        bool const designed = glyph.face->designs_every_style();
        glyph.face->draw_glyph(ink, glyph.glyph, x + glyph.x_offset, -over + glyph.y_offset, style.font_size * glyph.scale,
            Color::rgb(0, 0, 0), style.drawn_bold(designed), style.drawn_slant(designed));
        x += glyph.advance + glyph.word_space;
    }
    PixelView const pixels = ink.pixels();
    std::vector<std::pair<float, float>> gaps;
    for (int column = 0; column < columns; ++column) {
        bool inked = false;
        for (int row = 0; row < rows && !inked; ++row)
            inked = pixels[(static_cast<std::size_t>(row) * static_cast<std::size_t>(columns) + static_cast<std::size_t>(column)) * 4 + 3] > 64;
        if (!inked)
            continue;
        float const a = left + static_cast<float>(column - 1) - pad;
        float const b = left + static_cast<float>(column) + pad;
        if (!gaps.empty() && a <= gaps.back().second)
            gaps.back().second = b;
        else
            gaps.emplace_back(a, b);
    }
    return gaps;
}

// Whether a style's text wears any decoration at all.
bool decorated(ComputedStyle const& style)
{
    return (style.text_decoration_line & ~css::DecorationLine::Blink) != 0 || (style.decorations && !style.decorations->empty());
}

// Draws one band along [from, to) of the line, `place` taking a point
// (along the line, across it from the baseline) to the target's pixels,
// and `gaps` the stretches along the line it leaves out.
template<typename Place>
void draw_decoration_band(Bitmap& onto, DecorationBand const& band, float from, float to, Place const& place,
    std::vector<std::pair<float, float>> const& gaps, Color ink)
{
    if (to <= from || ink.a == 0)
        return;
    float const t = band.thickness;
    // The stretches drawn: [from, to) with the gaps cut out.
    std::vector<std::pair<float, float>> pieces { { from, to } };
    for (auto const& [gap_from, gap_to] : gaps) {
        std::vector<std::pair<float, float>> kept;
        for (auto const& [a, b] : pieces) {
            if (gap_to <= a || gap_from >= b) {
                kept.emplace_back(a, b);
                continue;
            }
            if (gap_from > a)
                kept.emplace_back(a, gap_from);
            if (gap_to < b)
                kept.emplace_back(gap_to, b);
        }
        pieces = std::move(kept);
    }
    auto const rect = [&](float a, float b, float across_from, float across_to) {
        svg::Point const p = place(a, across_from);
        svg::Point const q = place(b, across_to);
        onto.fill_rect(snap(std::min(p.x, q.x), std::min(p.y, q.y), std::abs(q.x - p.x), std::abs(q.y - p.y)), ink);
    };
    auto const fill_polygons = [&](std::vector<svg::Polygon> const& polygons) {
        std::optional<svg::Box> const box = svg::bounds_of(polygons);
        if (!box)
            return;
        int const left = std::max(0, static_cast<int>(std::floor(box->left)) - 1);
        int const top = std::max(0, static_cast<int>(std::floor(box->top)) - 1);
        int const right = std::min(onto.width(), static_cast<int>(std::ceil(box->right)) + 1);
        int const bottom = std::min(onto.height(), static_cast<int>(std::ceil(box->bottom)) + 1);
        if (right <= left || bottom <= top)
            return;
        svg::Mask const mask = svg::rasterize(polygons, svg::FillRule::NonZero, left, top, right, bottom);
        for (int y = 0; y < mask.height; ++y)
            for (int x = 0; x < mask.width; ++x) {
                std::uint8_t const coverage = mask.at(mask.left + x, mask.top + y);
                if (coverage == 0)
                    continue;
                Color shade = ink;
                shade.a = static_cast<std::uint8_t>((static_cast<int>(ink.a) * coverage + 127) / 255);
                onto.blend_pixel(mask.left + x, mask.top + y, shade);
            }
    };
    for (auto const& [a, b] : pieces) {
        switch (band.style) {
        case css::DecorationStyle::Solid:
            rect(a, b, band.top, band.top + t);
            break;
        case css::DecorationStyle::Double:
            rect(a, b, band.top, band.top + t);
            rect(a, b, band.top + 2 * t, band.top + 3 * t);
            break;
        case css::DecorationStyle::Dashed: {
            // Dashes three strokes long with two between, in step with the
            // page rather than the run, so the runs of one decorating box
            // (a line broken by direction, or by a span) read as one.
            float const dash = 3 * t;
            float const period = 5 * t;
            // Each dash is drawn whole by the run it starts in, so one that
            // crosses into the next run is neither cut nor drawn twice.
            for (float at = std::ceil(a / period) * period; at < b; at += period)
                rect(at, at + dash, band.top, band.top + t);
            break;
        }
        case css::DecorationStyle::Dotted: {
            // Dots a stroke wide with a stroke between: round from two px,
            // square below that, where a circle would be a smudge.
            float const period = 2 * t;
            std::vector<svg::Polygon> dots;
            for (float at = std::ceil(a / period) * period; at < b; at += period) {
                if (t < 2) {
                    rect(at, at + t, band.top, band.top + t);
                    continue;
                }
                svg::Polygon circle;
                int const steps = 16;
                for (int i = 0; i < steps; ++i) {
                    float const angle = static_cast<float>(i) * 6.2831853f / steps;
                    circle.push_back(place(at + t / 2 + std::cos(angle) * t / 2, band.top + t / 2 + std::sin(angle) * t / 2));
                }
                dots.push_back(std::move(circle));
            }
            fill_polygons(dots);
            break;
        }
        case css::DecorationStyle::Wavy: {
            // A sine a stroke wide, swinging a stroke and a half either side
            // of the band's middle, one wave every six strokes.
            float const middle = band.top + band.extent / 2;
            float const amplitude = 1.5f * t;
            float const wavelength = 6 * t;
            svg::Polyline wave;
            float const step = std::max(0.5f, wavelength / 16);
            for (float at = a; at <= b + step / 2; at += step) {
                float const x = std::min(at, b);
                float const phase = x / wavelength * 6.2831853f;
                wave.points.push_back(place(x, middle - std::sin(phase) * amplitude));
            }
            svg::StrokeStyle stroke;
            stroke.width = t;
            stroke.join = svg::LineJoin::Round;
            fill_polygons(svg::stroke({ wave }, stroke));
            break;
        }
        }
    }
}

// A run on a vertical line: the text advances down the page — up, in
// `sideways-lr` — and every glyph is turned a quarter circle, clockwise
// unless the line reads upwards. `x` is where the run's text begins along
// the line and `baseline_y` is the page x its baseline stands at.
//
// The run is drawn onto a target with its baseline at `line` and its pen
// starting at `from`: the glyphs, then the decoration line. The glyphs are
// as shaped along the line, each turned with the line: its offset along the
// line goes with the advance, its offset across it with the ascenders.
// (`moved_x`, `moved_y`, here and in a horizontal run: how far the target's
// corner stands from the plane the run was recorded on. The run is worked
// out where it was recorded, so that a dash or a wave keeps its step with
// the page, and only what is drawn is moved.)
void draw_vertical_run(Bitmap& onto, DisplayList::GlyphRun const& run, DisplayList::Decorations const& lines, float line, float from,
    Color ink, std::optional<Color> decoration_ink, float moved_x = 0, float moved_y = 0)
{
    DisplayList::GlyphRun::Style const& style = run.style;
    bool const clockwise = run.clockwise;
    std::shared_ptr<text::ShapedText const> const& shaped = run.shaped;
    {
        // The decorations, measured along the run (down the page, or up it
        // in sideways-lr) and across it toward the side the descenders
        // point at: the underlines and overlines under the glyphs, the
        // line-throughs over them.
        float length = 0;
        for (text::PlacedGlyph const& glyph : shaped->glyphs)
            length += glyph.advance + glyph.word_space;
        float const top_along = clockwise ? from : from - length;
        auto const place = [&](float along, float across) {
            return svg::Point { (clockwise ? line - across : line + across) - moved_x, along - moved_y };
        };
        auto const decorate = [&](bool through) {
            for (DecorationBand const& band : through ? lines.through : lines.under) {
                // (Measured from the end the line starts at: the lower one
                // when it runs up the page.)
                auto const stretch = [&](DecorationBand::Stretch const& of) {
                    return clockwise ? std::pair { from + of.from, from + of.to } : std::pair { from - of.to, from - of.from };
                };
                std::vector<std::pair<float, float>> gaps;
                if (!through && style.text_decoration_skip_ink != css::SkipInk::None && run.sideways && !(band.from_line_baseline && run.shifted)) {
                    for (auto const& [a, b] : ink_gaps(style, *shaped, 0, band))
                        gaps.push_back(stretch({ a, b }));
                }
                for (DecorationBand::Stretch const& skip : lines.skips)
                    gaps.push_back(stretch(skip));
                auto const [first, last] = band.drawn ? stretch(*band.drawn) : std::pair { top_along, top_along + length };
                draw_decoration_band(onto, band, first, last, place, gaps, decoration_ink.value_or(band.color));
            }
        };
        decorate(false);
        float y = from;
        for (text::PlacedGlyph const& glyph : shaped->glyphs) {
            float const glyph_size = style.font_size * glyph.scale;
            // The pen: a glyph turned counter-clockwise is drawn up the page
            // from it, so its advance is not taken off again here.
            float const along = clockwise ? y + glyph.x_offset : y - glyph.x_offset;
            float const across = clockwise ? line - glyph.y_offset : line + glyph.y_offset;
            bool const designed = glyph.face->designs_every_style();
            glyph.face->draw_glyph_turned(onto, glyph.glyph, across - moved_x, along - moved_y, glyph_size,
                ink, style.drawn_bold(designed), style.drawn_slant(designed), clockwise);
            float step = glyph.advance;
            step += glyph.word_space;
            y += clockwise ? step : -step;
        }
        decorate(true);
    }
}

// A run as the list keeps it: its glyphs, what of its style the drawing
// reads, and the bands of its decorations.
std::uint32_t record_run(Context& context, TextRun const& run, std::shared_ptr<text::ShapedText const> shaped)
{
    ComputedStyle const& style = *run.style;
    DisplayList::GlyphRun recorded;
    recorded.shaped = std::move(shaped);
    recorded.style.font_size = style.font_size;
    recorded.style.bold_designed = style.drawn_bold(true);
    recorded.style.bold_synthesized = style.drawn_bold(false);
    recorded.style.slant_designed = style.drawn_slant(true);
    recorded.style.slant_synthesized = style.drawn_slant(false);
    recorded.style.text_stroke_width = style.text_stroke_width;
    recorded.style.stroke_ink = style.text_stroke_ink();
    recorded.style.text_decoration_skip_ink = style.text_decoration_skip_ink;
    recorded.shifted = run.root_shift != 0;
    recorded.vertical = css::is_vertical(run.mode);
    recorded.clockwise = !css::inline_runs_up(run.mode);
    recorded.sideways = run.mode == css::WritingMode::SidewaysRl || run.mode == css::WritingMode::SidewaysLr;
    if (run.text.empty() || !decorated(style))
        return context.target.add_run(std::move(recorded));
    DisplayList::Decorations lines { decoration_bands(run, style, false), decoration_bands(run, style, true) };
    if (run.decor) {
        for (layout::RunDecor::Stretch const& skip : run.decor->skips)
            lines.skips.push_back({ skip.from, skip.to });
    }
    return context.target.add_run(std::move(recorded), &lines);
}

// The decorations a run of the list wears: none, for most.
DisplayList::Decorations const& lines_of(DisplayList const& list, DisplayList::GlyphRun const& run)
{
    static DisplayList::Decorations const none;
    return run.decorations == 0 ? none : list.decorations[run.decorations - 1];
}

// The highlight behind a selected run, as tall as its letters.
void paint_behind(Context& context, TextRun const& run, bool under_shadows)
{
    if (!run.decor || run.decor->behind.a == 0 || run.decor->behind_under_shadows != under_shadows || context.ink_alone)
        return;
    text::FaceMetrics const metrics = run.fonts->primary().metrics(run.style->font_size);
    float const line = run.baseline_y;
    if (!css::is_vertical(run.mode))
        context.target.fill_rect(snap(run.x + context.dx, line - metrics.ascent + context.dy, run.width, metrics.ascent + metrics.descent), run.decor->behind);
    else
        context.target.fill_rect(snap(line - (css::inline_runs_up(run.mode) ? metrics.ascent : metrics.descent) + context.dx, run.x + context.dy,
                                     metrics.ascent + metrics.descent, run.width),
            run.decor->behind);
}

void paint_vertical_run(Context& context, TextRun const& run)
{
    ComputedStyle const& style = *run.style;
    float const baseline_x = run.baseline_y + context.dx;
    if (baseline_x + style.font_size < 0
        || baseline_x - style.font_size > static_cast<float>(context.target.width()))
        return;
    bool const clockwise = !css::inline_runs_up(run.mode);
    float const start = run.x + context.dy + (clockwise ? 0.0f : run.width);
    std::uint32_t const recorded = record_run(context, run, layout::shaped_of(run));
    // The shadows, as a horizontal run's: the run drawn apart in each,
    // blurred, and laid down in its color, the first on top.
    if (context.ink_alone) {
        context.target.text(recorded, start, baseline_x, *context.ink_alone, true);
        return;
    }
    paint_behind(context, run, true);
    if (style.text_shadow && !run.text.empty()) {
        float const pad = style.font_size / 3;
        Rect const ink = snap(baseline_x - style.font_size * 1.25f, run.x + context.dy - pad, style.font_size * 2.5f, run.width + 2 * pad);
        for (auto it = style.text_shadow->rbegin(); it != style.text_shadow->rend(); ++it) {
            css::Shadow const& shadow = *it;
            Color const shade = shadow.current_color ? style.color : shadow.color;
            if (shade.a == 0)
                continue;
            int const margin = blur_margin(shadow.blur);
            Rect const moved = snap(static_cast<float>(ink.x) + shadow.x, static_cast<float>(ink.y) + shadow.y,
                static_cast<float>(ink.width), static_cast<float>(ink.height));
            Rect const area = shadow_work_area(context, moved, margin);
            if (area.width <= 0 || area.height <= 0)
                continue;
            context.target.text_shadow(recorded, start + shadow.y - static_cast<float>(area.y),
                baseline_x + shadow.x - static_cast<float>(area.x), area, shadow.blur, shade);
        }
    }
    paint_behind(context, run, false);
    context.target.text(recorded, start, baseline_x, style.text_ink(), false);
}

// The outline of one glyph (-webkit-text-stroke), `width` px across, from the
// font's own contours; a face that keeps none (bitmaps) has none to draw.
void stroke_glyph(Bitmap& onto, text::PlacedGlyph const& glyph, float x, float baseline, float size, float width, Color ink)
{
    text::TrueTypeFont const* const font = glyph.face->truetype_font();
    if (!font || font->units_per_em() <= 0)
        return;
    std::optional<text::GlyphOutline> const outline = font->outline(static_cast<std::uint16_t>(glyph.glyph));
    if (!outline)
        return;
    svg::Path const path = svg::glyph_path(*outline, static_cast<double>(size) / font->units_per_em())
                               .transformed(svg::Matrix { 1, 0, 0, -1, x, baseline });
    if (path.empty())
        return;
    svg::StrokeStyle pen;
    pen.width = width;
    std::vector<svg::Polygon> const polygons = svg::stroke(svg::flatten(path), pen);
    std::optional<svg::Box> const box = svg::bounds_of(polygons);
    if (!box)
        return;
    int const left = std::max(0, static_cast<int>(std::floor(box->left)) - 1);
    int const top = std::max(0, static_cast<int>(std::floor(box->top)) - 1);
    int const right = std::min(onto.width(), static_cast<int>(std::ceil(box->right)) + 1);
    int const bottom = std::min(onto.height(), static_cast<int>(std::ceil(box->bottom)) + 1);
    if (right <= left || bottom <= top)
        return;
    svg::Mask const mask = svg::rasterize(polygons, svg::FillRule::NonZero, left, top, right, bottom);
    for (int row = 0; row < mask.height; ++row) {
        for (int column = 0; column < mask.width; ++column) {
            Color shade = ink;
            shade.a = static_cast<std::uint8_t>((static_cast<int>(ink.a) * mask.at(mask.left + column, mask.top + row) + 127) / 255);
            onto.blend_pixel(mask.left + column, mask.top + row, shade);
        }
    }
}

// A run drawn onto a target with its pen at (`left`, `line`): the glyphs,
// then the decoration line. Measures it when `onto` is null. Returns the
// run's width.
float draw_run(Bitmap* onto, DisplayList::GlyphRun const& run, DisplayList::Decorations const& lines, float left, float line, Color ink,
    std::optional<Color> decoration_ink, float moved_x = 0, float moved_y = 0)
{
    DisplayList::GlyphRun::Style const& style = run.style;
    std::shared_ptr<text::ShapedText const> const& shaped = run.shaped;
    {
        // Drawn in one color, as a shadow is, the outline is of it too.
        Color const outline_ink = decoration_ink.value_or(style.text_stroke_ink());
        float width = 0;
        for (text::PlacedGlyph const& glyph : shaped->glyphs)
            width += glyph.advance + glyph.word_space;
        if (!onto)
            return width;
        // The decorations (css-text-decor-4 §2): underlines and overlines
        // under the glyphs, leaving out where the ink crosses them unless
        // skip-ink is none, and line-throughs over them.
        auto const place = [&](float along, float across) { return svg::Point { along - moved_x, line + across - moved_y }; };
        auto const decorate = [&](bool through) {
            for (DecorationBand const& band : through ? lines.through : lines.under) {
                std::vector<std::pair<float, float>> gaps;
                // Ink is gone around where the line crosses glyphs standing on
                // the baseline it is drawn from; text vertical-align moved
                // off that baseline is crossed, as Chrome draws it.
                bool const moved = band.from_line_baseline && run.shifted;
                if (!through && style.text_decoration_skip_ink != css::SkipInk::None && !moved)
                    gaps = ink_gaps(style, *shaped, left, band);
                for (DecorationBand::Stretch const& skip : lines.skips)
                    gaps.emplace_back(left + skip.from, left + skip.to);
                draw_decoration_band(*onto, band, left + (band.drawn ? band.drawn->from : 0.0f), left + (band.drawn ? band.drawn->to : width), place,
                    gaps, decoration_ink.value_or(band.color));
            }
        };
        decorate(false);
        float x = left;
        for (text::PlacedGlyph const& glyph : shaped->glyphs) {
            // The steps layout measured: the glyph drawn at the pen and its
            // offset, the pen moved by its advance (a letter's worth of
            // extra room in it at a cluster's end), and a word's worth
            // after a word separator.
            bool const designed = glyph.face->designs_every_style();
            // Drawn away from where it was recorded, a glyph is put on the
            // rows its face puts it on there.
            float const pen_y = moved_x != 0 || moved_y != 0
                ? glyph.face->settled_baseline(line + glyph.y_offset, style.font_size * glyph.scale) - moved_y
                : line + glyph.y_offset;
            if (onto)
                glyph.face->draw_glyph(*onto, glyph.glyph, x + glyph.x_offset - moved_x, pen_y, style.font_size * glyph.scale,
                    ink, style.drawn_bold(designed), style.drawn_slant(designed));
            x += glyph.advance;
            x += glyph.word_space;
        }
        // The outline goes over the fill, half of it to either side of the
        // glyph's edge (paint-order: normal).
        if (style.text_stroke_width > 0 && outline_ink.a != 0) {
            x = left;
            for (text::PlacedGlyph const& glyph : shaped->glyphs) {
                stroke_glyph(*onto, glyph, x + glyph.x_offset - moved_x, line + glyph.y_offset - moved_y, style.font_size * glyph.scale, style.text_stroke_width, outline_ink);
                x += glyph.advance + glyph.word_space;
            }
        }
        decorate(true);
        return width;
    }
}

// A run's shadow, drawn: the run and its decorations apart over the area in
// one ink, blurred, and laid down in the shadow's color.
void play_text_shadow(Bitmap& target, DisplayList const& list, DisplayList::Text const& text, Color shade, Rect const& area)
{
    DisplayList::GlyphRun const& run = list.runs[text.run];
    DisplayList::TextShadow const& shadow = list.text_shadows[text.shadow - 1];
    Bitmap apart(area.width, area.height, Color::rgba(0, 0, 0, 0));
    Color const opaque = Color::rgb(0, 0, 0);
    if (run.vertical)
        draw_vertical_run(apart, run, lines_of(list, run), text.line, text.left, opaque, opaque);
    else
        draw_run(&apart, run, lines_of(list, run), text.left, text.line, opaque, opaque);
    std::vector<float> mask(static_cast<std::size_t>(area.width) * static_cast<std::size_t>(area.height));
    PixelView const pixels = apart.pixels();
    if (shadow.blur <= 0) {
        // Laid down with the shades text of that color has.
        for (int y = 0; y < area.height; ++y) {
            for (int x = 0; x < area.width; ++x) {
                Color ink = shade;
                ink.a = static_cast<std::uint8_t>(shade.a * pixels[(static_cast<std::size_t>(y) * static_cast<std::size_t>(area.width) + static_cast<std::size_t>(x)) * 4 + 3] / 255);
                target.blend_pixel(area.x + x, area.y + y, ink);
            }
        }
        return;
    }
    for (std::size_t i = 0; i < mask.size(); ++i)
        mask[i] = static_cast<float>(pixels[i * 4 + 3]) / 255.0f;
    if (shadow.blur > 0 && mask.size() <= max_blurred_shadow_pixels)
        gaussian_plane(mask, area.width, area.height, static_cast<double>(shadow.blur) / 2);
    paint_through_mask(target, mask, area, shade);
}

void paint_whole_run(Context& context, TextRun const& run)
{
    if (!run.style || !run.fonts)
        return;
    if (css::is_vertical(run.mode)) {
        paint_vertical_run(context, run);
        return;
    }
    ComputedStyle const& style = *run.style;
    float const baseline = run.baseline_y + context.dy;
    // A run entirely above or below the target draws nothing: skip it before
    // rasterizing — a scrolled page has thousands of such runs. One em of
    // margin covers descenders, decorations, and synthesized styles.
    if (baseline + style.font_size < 0
        || baseline - style.font_size > static_cast<float>(context.target.height()))
        return;

    if (!run.fonts)
        return;
    std::shared_ptr<text::ShapedText const> const shaped = layout::shaped_of(run);
    float const start_x = run.x + context.dx;
    // A placeholder wears what ::placeholder gives it, its color at its
    // opacity; given no color of its own, it is the field's at a little over
    // half strength, so that it reads as a hint on a light field and on a
    // dark one.
    Color color = style.text_ink();
    if (run.placeholder) {
        if (style.placeholder && style.placeholder->color != style.color)
            color = style.placeholder->color;
        else
            color.a = static_cast<std::uint8_t>(color.a * 0.54f);
        if (style.placeholder)
            color.a = static_cast<std::uint8_t>(std::lround(color.a * std::clamp(style.placeholder->opacity, 0.0f, 1.0f)));
    }
    std::uint32_t const recorded = record_run(context, run, shaped);
    // css-text-decor-4 §7: the shadows under the text, the first on top, each
    // the run and its decoration drawn apart, blurred, and laid down in the
    // shadow's color.
    if (context.ink_alone) {
        context.target.text(recorded, start_x, baseline, *context.ink_alone, true);
        return;
    }
    paint_behind(context, run, true);
    if (style.text_shadow && !run.text.empty()) {
        float width = 0;
        for (text::PlacedGlyph const& glyph : shaped->glyphs)
            width += glyph.advance + glyph.word_space;
        // The run's ink: an em and a quarter above the baseline, half an em
        // below, a third of an em to either side for slants and overhangs.
        float const pad = style.font_size / 3;
        Rect const ink = snap(start_x - pad, baseline - style.font_size * 1.25f, width + 2 * pad, style.font_size * 1.75f);
        for (auto it = style.text_shadow->rbegin(); it != style.text_shadow->rend(); ++it) {
            css::Shadow const& shadow = *it;
            Color const shade = shadow.current_color ? style.color : shadow.color;
            if (shade.a == 0)
                continue;
            int const margin = blur_margin(shadow.blur);
            Rect const moved = snap(static_cast<float>(ink.x) + shadow.x, static_cast<float>(ink.y) + shadow.y,
                static_cast<float>(ink.width), static_cast<float>(ink.height));
            Rect const area = shadow_work_area(context, moved, margin);
            if (area.width <= 0 || area.height <= 0)
                continue;
            context.target.text_shadow(recorded, start_x + shadow.x - static_cast<float>(area.x),
                baseline + shadow.y - static_cast<float>(area.y), area, shadow.blur, shade);
        }
    }
    paint_behind(context, run, false);
    context.target.text(recorded, start_x, baseline, color, false);
}

// A run as the page shows it: whole, or the part of it text-overflow left.
void paint_run(Context& context, TextRun const& run)
{
    if (context.elisions && !context.elisions->runs.empty()) {
        if (auto const it = context.elisions->runs.find(&run); it != context.elisions->runs.end()) {
            Elisions::Kept const& kept = it->second;
            if (kept.from >= kept.to)
                return;
            TextRun const part = layout::part_of_run(run, kept.from, kept.to, kept.shift, kept.width);
            paint_whole_run(context, part);
            return;
        }
    }
    paint_whole_run(context, run);
}

// The text in a box and in the boxes inside it that paint with it, wherever
// they flow: the ink a background is cut to.
void paint_text_ink(Context& context, Fragment const& box)
{
    // An inline box's words are held with the line's.
    if (context.line_holder && context.line_holder != &box && box.element && box.style && box.style->display == css::Display::Inline) {
        auto const within = [&](dom::Node const* node) {
            while (node && node != box.element)
                node = dom::flat_parent(*node);
            return node != nullptr;
        };
        for (TextRun const& run : context.line_holder->runs) {
            if (run.style && !run.style->hidden() && within(run.element))
                paint_run(context, run);
        }
    }
    for (TextRun const& run : box.runs) {
        if (run.style && !run.style->hidden())
            paint_run(context, run);
    }
    for (Fragment const& child : box.children) {
        if (!child.positioned && !child.stacking_context)
            paint_text_ink(context, child);
    }
}

// Whether text-overflow has taken a box off its line.
bool elided(Context const& context, Fragment const& fragment)
{
    return context.elisions && !context.elisions->hidden.empty() && context.elisions->hidden.contains(&fragment);
}

// Where each character of a run begins, from the run's left edge, and where
// the last one ends: the pen's steps as `paint_whole_run` takes them.
std::vector<float> stops_of(TextRun const& run)
{
    return layout::run_character_stops(run);
}

// Whether a run may be cut in front of its character `at`: not inside what
// a reader takes for one character — a letter and the marks on it, an emoji
// and what is joined to it. `reversed` runs hold their text last character
// first, so the mark comes before its letter there.
bool cut_allowed(TextRun const& run, std::size_t at)
{
    if (at == 0 || at >= run.text.size())
        return true;
    char32_t const earlier = run.source_reversed ? run.text[at] : run.text[at - 1];
    char32_t const later = run.source_reversed ? run.text[at - 1] : run.text[at];
    auto const joins = [](char32_t c) {
        // (And the vowel signs of Thai and Lao that stand after their letter
        // but are read with it, SpacingMark in UAX #29, and the later parts
        // of a Hangul syllable.)
        return is_combining_mark(c) || c == 0x0E33 || c == 0x0EB3 || (c >= 0x1160 && c <= 0x11FF) || c == 0x200D || (c >= 0xFE00 && c <= 0xFE0F) || (c >= 0x1F3FB && c <= 0x1F3FF);
    };
    return !joins(later) && earlier != 0x200D && layout::run_cut_allowed(run, at);
}

// One thing on a line that text-overflow hides or keeps: a run of text, or
// an atomic inline.
struct LineItem {
    TextRun const* run = nullptr;
    Fragment const* box = nullptr;
    float left = 0;
    float right = 0;
};

// A block's edges as its lines run: across the page, down it or up it. A
// place along a line grows toward the line's right-hand end, whichever way
// that lies on the page.
struct Along {
    bool swapped = false;
    bool reversed = false;

    std::pair<float, float> of(float from, float extent) const
    {
        return reversed ? std::pair { -(from + extent), -from } : std::pair { from, from + extent };
    }
};

// What a fragment holds of each line, by the line's number: its own runs,
// the atomic inlines placed on the line, and what the inline boxes that
// took their words with them hold.
void gather_line_items(Fragment const& holder, Along const& along, std::unordered_map<std::uint32_t, std::vector<LineItem>>& lines)
{
    for (TextRun const& run : holder.runs) {
        if (run.line == 0 || run.swapped != along.swapped || !run.style || !run.fonts || run.text.empty())
            continue;
        auto const [left, right] = along.of(run.x, run.width);
        lines[run.line].push_back(LineItem { &run, nullptr, left, right });
    }
    for (Fragment const& child : holder.children) {
        if (child.line == 0 || child.floating || child.out_of_flow || !child.style)
            continue;
        if (child.style->display == css::Display::Inline && !child.image && !child.control) {
            gather_line_items(child, along, lines);
        } else {
            auto const [left, right] = along.swapped ? along.of(child.y, child.height) : along.of(child.x, child.width);
            lines[child.line].push_back(LineItem { nullptr, &child, left, right });
        }
    }
}

// Ends the lines one fragment holds for a block with text-overflow: `holder`
// is the block itself or an anonymous block inside it.
void plan_elision_of(Elisions& plan, Fragment const& block, Fragment const& holder)
{
    plan.marks.erase(&holder);
    Along const along { block.elision->swapped, block.elision->reversed };
    std::vector<Fragment::LineBox> const& ended = along.swapped ? holder.turned_lines : holder.lines;
    if (ended.empty())
        return;
    auto const [edge_left, edge_right] = along.of(block.elision->left, block.elision->right - block.elision->left);
    float const slack = 0.01f;
    std::unordered_map<std::uint32_t, std::vector<LineItem>> lines;
    gather_line_items(holder, along, lines);
    for (Fragment::LineBox const& line : ended) {
        auto const found = lines.find(line.number);
        if (found == lines.end() || !line.marks)
            continue;
        std::vector<LineItem> const& items = found->second;
        float const left = edge_left + line.left_inset;
        float const right = edge_right - line.right_inset;
        bool cut_left = false;
        bool cut_right = false;
        // The line's first: the one that starts nearest its start edge.
        LineItem const* first = nullptr;
        for (LineItem const& item : items) {
            if (item.right <= item.left)
                continue;
            cut_left = cut_left || item.left < left - slack;
            cut_right = cut_right || item.right > right + slack;
            if (!first || (line.rtl ? item.right > first->right : item.left < first->left))
                first = &item;
        }
        cut_left = cut_left && !line.marks->runs[0].empty();
        cut_right = cut_right && !line.marks->runs[1].empty();
        if (!first || (!cut_left && !cut_right))
            continue;
        // The first character or atomic inline of a line is clipped where it
        // runs out, never taken away — unless it has been scrolled out of
        // view, where there is nothing of it to keep.
        if (line.rtl ? first->right > right + slack : first->left < left - slack)
            first = nullptr;
        // How far the line's content may reach on a side it is cut at, the
        // mark beyond it; and where what is left of it ends, which is where
        // the mark goes.
        constexpr float far = std::numeric_limits<float>::infinity();
        float const least = cut_left ? left + line.marks->room[0] : -far;
        float const most = cut_right ? right - line.marks->room[1] : far;
        float shown_left = far;
        float shown_right = -far;
        auto const shows = [&](float from, float to) {
            shown_left = std::min(shown_left, from);
            shown_right = std::max(shown_right, to);
        };
        for (LineItem const& item : items) {
            bool const is_first = &item == first;
            if (item.left >= least - slack && item.right <= most + slack) {
                shows(item.left, item.right);
                continue;
            }
            if (item.box) {
                if (is_first)
                    shows(item.left, item.right);
                else
                    plan.hidden.insert(item.box);
                continue;
            }
            // The characters from the first that begins inside the room to
            // the last that ends there.
            TextRun const& run = *item.run;
            std::size_t const count = run.text.size();
            std::vector<float> const stops = stops_of(run);
            std::size_t from = 0;
            while (from < count && !(item.left + stops[from] >= least - slack && cut_allowed(run, from)))
                ++from;
            std::size_t to = count;
            while (to > 0 && !(item.left + (to == count ? run.width : stops[to]) <= most + slack && cut_allowed(run, to)))
                --to;
            if (is_first && from >= to) {
                if (line.rtl) {
                    to = count;
                    from = count - 1;
                    while (from > 0 && !cut_allowed(run, from))
                        --from;
                } else {
                    from = 0;
                    to = 1;
                    while (to < count && !cut_allowed(run, to))
                        ++to;
                }
            }
            if (from >= to) {
                plan.runs.insert_or_assign(&run, Elisions::Kept {});
                continue;
            }
            float const starts = stops[from];
            float const ends = to == count ? run.width : stops[to];
            plan.runs.insert_or_assign(&run, Elisions::Kept { from, to, starts, ends - starts });
            shows(item.left + starts, item.left + ends);
        }
        // The marks, on the block's own baseline whatever they stand in for,
        // right beside what is left of the line, or at the line's end when
        // nothing is.
        for (std::size_t side = 0; side < 2; ++side) {
            if (side == 0 ? !cut_left : !cut_right)
                continue;
            float const at = side == 0 ? (shown_left == far ? left : shown_left - line.marks->room[0])
                                       : (shown_right == -far ? most : shown_right);
            for (TextRun mark : line.marks->runs[side]) {
                float const from = at + mark.x;
                mark.x = along.reversed ? -(from + mark.width) : from;
                mark.baseline_y = line.baseline;
                mark.line = line.number;
                plan.marks[&holder].push_back(std::move(mark));
            }
        }
    }
}

// Ends the lines of a block that ends its lines in an ellipsis: its own,
// and those of the anonymous blocks its inline content stands in between
// its block children — whose own lines are theirs to end.
void plan_elision(Context const& context, Fragment const& block)
{
    if (!context.elisions || !block.elision || !block.style || (block.control && block.control->scrolled))
        return;
    plan_elision_of(*context.elisions, block, block);
    for (Fragment const& child : block.children) {
        if (!child.style && !child.element)
            plan_elision_of(*context.elisions, block, child);
    }
}

// A form control's look: the page's own background and borders when the
// author gave it any, else the built-in look — a white or gray fill with a
// gray border — and then the check mark, the radio dot, the select's arrow,
// the focus ring and the caret. The text inside is the fragment's runs.
void paint_control(Context& context, Fragment const& fragment)
{
    using layout::ControlKind;
    Fragment::ControlBox const& control = *fragment.control;
    ComputedStyle const& style = *fragment.style;
    float const x = control.x + context.dx;
    float const y = control.y + context.dy;
    Rect const rect = snap(x, y, control.width, control.height);
    if (rect.width <= 0 || rect.height <= 0)
        return;
    auto const solid = [](css::BorderSide const& side) {
        return css::border_style_draws(side.style) && side.width > 0;
    };
    // A background picture is the author's look as much as a colour is: a
    // button that is an icon — `border: 0; background: url(…)` — has no face
    // of ours behind it.
    bool const pictured = style.background_images && !style.background_images->empty();
    // A <button> says which it is by its declarations instead: its own
    // sheet gives it a background and a border, which the face stands for.
    bool const author_look = control.contents
        ? !control.themed
        : style.author_decorated
            && (style.background_color.a != 0 || pictured || solid(style.border_top) || solid(style.border_bottom)
                || solid(style.border_left) || solid(style.border_right));
    // The built-in look is the used color scheme's (css-color-adjust-1 §2):
    // on a dark one a field is dark with light ink, as the system colors
    // Field, ButtonFace and ButtonBorder are there.
    bool const dark = style.dark_scheme;
    Color const border = dark ? (control.disabled ? Color::rgb(0x6b, 0x6b, 0x6b) : Color::rgb(0xc3, 0xc3, 0xc3))
                              : (control.disabled ? Color::rgb(0xc0, 0xc0, 0xc0) : Color::rgb(0x76, 0x76, 0x76));
    Color const white = dark ? Color::rgb(0x3b, 0x3b, 0x3b) : Color::rgb(0xff, 0xff, 0xff);
    Color const gray = dark ? Color::rgb(0x6b, 0x6b, 0x6b) : Color::rgb(0xef, 0xef, 0xef);
    Color const ink = dark ? (control.disabled ? Color::rgb(0xa0, 0xa0, 0xa0) : Color::rgb(0xf0, 0xf0, 0xf0))
                           : (control.disabled ? Color::rgb(0x8d, 0x8d, 0x8d) : Color::rgb(0x1a, 0x1a, 0x1a));
    // The built-in shapes are drawn in CSS px, scaled to the display: a
    // one-px line is `px` device px wide, an inset of n is n of them.
    float const scale = context.device_scale > 0 ? context.device_scale : 1.0f;
    auto const px = [scale](int css) { return std::max(1, static_cast<int>(std::lround(static_cast<float>(css) * scale))); };
    int const line = px(1);
    auto const frame = [&](Rect const& r, Color color) {
        context.target.fill_rect(Rect { r.x, r.y, r.width, line }, color);
        context.target.fill_rect(Rect { r.x, r.y + r.height - line, r.width, line }, color);
        context.target.fill_rect(Rect { r.x, r.y, line, r.height }, color);
        context.target.fill_rect(Rect { r.x + r.width - line, r.y, line, r.height }, color);
    };
    auto const inset = [](Rect const& r, int by) {
        return Rect { r.x + by, r.y + by, r.width - 2 * by, r.height - 2 * by };
    };
    // What is on, or filled, is in the page's accent-color or the engine's,
    // and what stands on that in black or white, whichever shows. One that
    // can be seen through lies on the canvas's color (css-ui-4 §6.1).
    Color const accent = [&] {
        if (control.disabled)
            return border;
        Color const given = style.accent_color.value_or(dark ? Color::rgb(153, 200, 255) : Color::rgb(0, 117, 255), style.color);
        int const canvas = dark ? 18 : 255;
        auto const over = [&](std::uint8_t channel) {
            return static_cast<std::uint8_t>((channel * given.a + canvas * (255 - given.a) + 127) / 255);
        };
        return Color::rgb(over(given.r), over(given.g), over(given.b));
    }();
    double const luminance = (0.2126 * accent.r + 0.7152 * accent.g + 0.0722 * accent.b) / 255.0;
    Color const on_accent = luminance > 0.55 ? Color::rgb(0x1a, 0x1a, 0x1a) : Color::rgb(0xff, 0xff, 0xff);
    // `appearance: none` leaves a control nothing but its own box.
    bool const native = style.appearance != css::Appearance::None;
    using Role = Fragment::ControlBox::PartRole;
    using Span = Fragment::ControlBox::Span;
    auto const placed = [&](Span const& span) {
        return snap(span.x0 + context.dx, span.top + context.dy, span.x1 - span.x0, span.bottom - span.top);
    };
    // A piece the page styles: a box of that style.
    auto const paint_piece = [&](Fragment::ControlBox::Part const& part, std::optional<Color> ground = std::nullopt) {
        if (part.style->visibility != css::Visibility::Visible || part.style->display == css::Display::None || part.style->opacity <= 0)
            return;
        ComputedStyle own = *part.style;
        if (ground) {
            own.background_color = *ground;
            own.background_color_current = false;
        }
        Fragment piece;
        piece.element = fragment.element;
        piece.style = &own;
        piece.x = part.box.x0;
        piece.y = part.box.top;
        piece.width = part.box.x1 - part.box.x0;
        piece.height = part.box.bottom - part.box.top;
        if (piece.width > 0 && piece.height > 0)
            paint_background_and_borders(context, piece, false);
    };
    auto const strokes = [&](std::vector<svg::Polyline> const& lines, float width, Color color) {
        svg::StrokeStyle stroke;
        stroke.width = width;
        stroke.cap = svg::LineCap::Round;
        stroke.join = svg::LineJoin::Round;
        std::optional<Rect> const clip = context.target.clip();
        context.target.shapes(svg::stroke(lines, stroke), clip ? intersect(rect, *clip) : rect, color);
    };
    // A box or a button to check is the largest square its room has, in the
    // middle of it.
    Rect mark_at = rect;
    if (control.kind == ControlKind::Checkbox || control.kind == ControlKind::Radio) {
        int const side = std::min(rect.width, rect.height);
        mark_at = Rect { rect.x + (rect.width - side) / 2, rect.y + (rect.height - side) / 2, side, side };
    }
    switch (control.kind) {
    case ControlKind::Checkbox: {
        if (!native)
            break;
        if (control.switched) {
            // A track with a knob at the end where the text starts when it is
            // off, and at the other when it is on.
            int const thick = control.upright ? std::min(rect.width, px(15)) : std::min(rect.height, px(15));
            Rect const track = control.upright ? Rect { rect.x + (rect.width - thick) / 2, rect.y, thick, rect.height }
                                               : Rect { rect.x, rect.y + (rect.height - thick) / 2, rect.width, thick };
            Color const off = dark ? Color::rgb(0x85, 0x85, 0x85) : Color::rgb(0x8f, 0x8f, 0x9d);
            context.target.fill_round_rect(track, thick / 2, control.checked ? accent : off);
            int const gap = px(2);
            int const knob = std::max(1, thick - 2 * gap);
            int const travel = std::max(0, (control.upright ? track.height : track.width) - 2 * gap - knob);
            int const along = control.checked != control.backwards ? travel : 0;
            context.target.fill_round_rect(Rect { track.x + gap + (control.upright ? 0 : along), track.y + gap + (control.upright ? along : 0), knob, knob }, knob / 2,
                control.checked ? on_accent : Color::rgb(0xff, 0xff, 0xff));
            break;
        }
        bool const on = control.checked || control.indeterminate;
        context.target.fill_round_rect(mark_at, px(2), on ? accent : border);
        if (!on) {
            context.target.fill_round_rect(inset(mark_at, px(1)), px(2), control.disabled ? gray : white);
            break;
        }
        // The tick, or the bar of one neither on nor off, on a grid of 13.
        float const ux = static_cast<float>(mark_at.width) / 13;
        float const uy = static_cast<float>(mark_at.height) / 13;
        auto const at = [&](float cx, float cy) { return svg::Point { static_cast<float>(mark_at.x) + cx * ux, static_cast<float>(mark_at.y) + cy * uy }; };
        if (control.indeterminate)
            strokes({ svg::Polyline { { at(3.5f, 6.5f), at(9.5f, 6.5f) }, false } }, 1.8f * std::min(ux, uy), on_accent);
        else
            strokes({ svg::Polyline { { at(3, 6.8f), at(5.4f, 9.2f), at(10, 4) }, false } }, 1.8f * std::min(ux, uy), on_accent);
        break;
    }
    case ControlKind::Radio: {
        if (!native)
            break;
        int const radius = mark_at.width / 2;
        context.target.fill_round_rect(mark_at, radius, control.checked ? accent : border);
        context.target.fill_round_rect(inset(mark_at, px(1)), radius - px(1), control.disabled ? gray : white);
        if (control.checked)
            context.target.fill_round_rect(inset(mark_at, px(3)), radius - px(3), accent);
        break;
    }
    case ControlKind::Range:
    case ControlKind::Progress:
    case ControlKind::Meter:
        for (Fragment::ControlBox::Part const& part : control.parts) {
            if (part.style) {
                paint_piece(part);
                continue;
            }
            Rect const at = placed(part.box);
            if (at.width <= 0 || at.height <= 0)
                continue;
            int const thin = std::min(at.width, at.height);
            if (part.role == Role::Thumb) {
                context.target.fill_round_rect(at, thin / 2, accent);
            } else if (part.role == Role::Track) {
                int const round = std::min(thin / 2, px(4));
                context.target.fill_round_rect(at, round, dark ? Color::rgb(0x85, 0x85, 0x85) : Color::rgb(0xb2, 0xb2, 0xb2));
                context.target.fill_round_rect(inset(at, line), std::max(0, round - line), dark ? Color::rgb(0x3b, 0x3b, 0x3b) : Color::rgb(0xef, 0xef, 0xef));
                if (!control.determinate) {
                    // Under way, but nobody knows how far: a piece that goes
                    // to and fro.
                    Rect some = at;
                    int const whole = control.upright ? at.height : at.width;
                    int const piece = std::max(1, whole * 2 / 5);
                    (control.upright ? some.height : some.width) = piece;
                    (control.upright ? some.y : some.x) += static_cast<int>(std::lround(static_cast<float>(whole - piece) * control.busy_at));
                    context.target.fill_round_rect(some, round, accent);
                }
            } else {
                Color color = accent;
                if (control.kind == ControlKind::Meter)
                    color = control.region == 0 ? Color::rgb(0x10, 0x7c, 0x10) : control.region == 1 ? Color::rgb(0xff, 0xb9, 0x00) : Color::rgb(0xd8, 0x3b, 0x01);
                // Its corners are the whole bar's, however short it is.
                int const round = control.kind == ControlKind::Range ? thin / 2 : std::min({ rect.height / 2, rect.width / 2, px(4) });
                context.target.fill_round_rect(at, std::min(round, thin / 2), color);
            }
        }
        for (Span const& tick : control.ticks)
            context.target.fill_rect(placed(tick), border);
        break;
    case ControlKind::Color:
        for (Fragment::ControlBox::Part const& part : control.parts) {
            // A color one can see through has squares behind it.
            Rect const at = placed(part.box);
            if (control.swatch.a != 255) {
                int const step = px(4);
                for (int y0 = 0; y0 < at.height; y0 += step) {
                    for (int x0 = 0; x0 < at.width; x0 += step)
                        context.target.fill_rect(Rect { at.x + x0, at.y + y0, std::min(step, at.width - x0), std::min(step, at.height - y0) },
                            ((x0 + y0) / step) % 2 == 0 ? Color::rgb(0xff, 0xff, 0xff) : Color::rgb(0xcc, 0xcc, 0xcc));
                }
            }
            if (part.style)
                paint_piece(part, control.swatch);
            else
                context.target.fill_rect(at, control.swatch);
        }
        break;
    default: {
        bool const button = control.kind == ControlKind::Submit || control.kind == ControlKind::Button
            || control.kind == ControlKind::File;
        // A field keeps whichever half of its face the page left it: any
        // border it was given — `border: none` too — takes the frame away,
        // any background the fill, as in every engine (Blink's
        // hasAuthorBorder and hasAuthorBackground). Once its border is the
        // page's, the white is a CSS background (the cascade gives it one),
        // drawn under that border and within its corners.
        bool const field = !control.contents
            && (control.kind == ControlKind::Text || control.kind == ControlKind::Password
                || control.kind == ControlKind::TextArea || control.kind == ControlKind::Date);
        // A file input's face is its button alone; what was chosen beside it
        // is text on the page.
        Fragment::ControlBox::Part const* const button_part = control.part(Role::Button);
        if (button_part && button_part->style) {
            paint_piece(*button_part);
            break;
        }
        Rect const face = control.kind == ControlKind::File && control.button_width > 0
            ? Rect { rect.x, rect.y, std::max(1, static_cast<int>(std::lround(control.button_width))), rect.height }
            : rect;
        if (field ? !style.author_background && !style.author_border : !author_look) {
            if (control.kind == ControlKind::File)
                context.target.fill_rect(face, control.disabled ? gray : dark ? Color::rgb(0x5a, 0x5a, 0x5e) : Color::rgb(0xe9, 0xe9, 0xed));
            else
                context.target.fill_rect(face, button || control.disabled ? gray : white);
        }
        if (field ? !style.author_border : !author_look)
            frame(face, border);
        if (control.kind == ControlKind::Select && !control.list && native) {
            // A small triangle pointing down, near the right edge: four
            // rows of 7, 5, 3 and 1 CSS px, each row `line` device px tall.
            // On a face of the page's own it is the color of the words, as
            // the other engines draw it: the page knows its ground.
            Color const arrow = author_look && !control.disabled ? style.color : ink;
            int const tip_x = rect.x + rect.width - px(12);
            int const top = rect.y + rect.height / 2 - px(2);
            for (int row = 0; row < 4; ++row) {
                int const half = static_cast<int>(std::lround(static_cast<float>(3 - row) * scale));
                context.target.fill_rect(Rect { tip_x - half, top + row * line, 2 * half + line, line }, arrow);
            }
        }
        break;
    }
    }
    if (control.side != Fragment::ControlBox::SideButton::None && control.side_shown) {
        Rect const at = placed(layout::side_button_box(control, style.direction == css::Direction::Rtl, scale));
        Color const mark = dark ? Color::rgb(0xd0, 0xd0, 0xd0) : Color::rgb(0x5c, 0x5c, 0x5c);
        float const cx = static_cast<float>(at.x) + static_cast<float>(at.width) / 2;
        float const cy = static_cast<float>(at.y) + static_cast<float>(at.height) / 2;
        auto const by = [&](float dx, float dy) { return svg::Point { cx + dx * scale, cy + dy * scale }; };
        if (control.side == Fragment::ControlBox::SideButton::Spin) {
            strokes({ svg::Polyline { { by(-3, -2.5f), by(0, -5.5f), by(3, -2.5f) }, false }, svg::Polyline { { by(-3, 2.5f), by(0, 5.5f), by(3, 2.5f) }, false } },
                1.4f * scale, mark);
        } else if (control.side == Fragment::ControlBox::SideButton::Clear) {
            strokes({ svg::Polyline { { by(-3.2f, -3.2f), by(3.2f, 3.2f) }, false }, svg::Polyline { { by(-3.2f, 3.2f), by(3.2f, -3.2f) }, false } },
                1.5f * scale, mark);
        } else if (control.side == Fragment::ControlBox::SideButton::Calendar) {
            strokes({ svg::Polyline { { by(-5.5f, -4), by(5.5f, -4), by(5.5f, 5.5f), by(-5.5f, 5.5f) }, true },
                        svg::Polyline { { by(-5.5f, -1), by(5.5f, -1) }, false }, svg::Polyline { { by(-2.5f, -6), by(-2.5f, -3) }, false },
                        svg::Polyline { { by(2.5f, -6), by(2.5f, -3) }, false } },
                1.2f * scale, mark);
        } else if (control.side == Fragment::ControlBox::SideButton::Clock) {
            svg::Polyline ring { {}, true };
            for (int i = 0; i < 24; ++i) {
                float const turn = static_cast<float>(i) * 0.2617994f;
                ring.points.push_back(by(5.8f * std::cos(turn), 5.8f * std::sin(turn)));
            }
            strokes({ ring, svg::Polyline { { by(0, -3.6f), by(0, 0), by(2.6f, 1.6f) }, false } }, 1.2f * scale, mark);
        }
    }
    for (Fragment::ControlBox::Ground const& ground : control.grounds)
        context.target.fill_rect(placed(ground.box), ground.color);
    // A selected value: the selection's color behind the text, which is
    // drawn after this.
    for (Fragment::ControlBox::Span const& span : control.selected)
        context.target.fill_rect(snap(span.x0 + context.dx, span.top + context.dy, span.x1 - span.x0, span.bottom - span.top),
            Color::rgba(0x5b, 0x9c, 0xf6, 0x66));
    for (Fragment::ControlBox::Span const& span : control.rules)
        context.target.fill_rect(snap(span.x0 + context.dx, span.top + context.dy, span.x1 - span.x0, span.bottom - span.top), border);
    // A list box with more rows than it shows: where it is in them.
    if (control.list && control.line_count > control.rows_shown) {
        int const width = px(6);
        int const track = rect.height - 2 * px(3);
        int const thumb = std::max(2 * width, static_cast<int>(static_cast<std::size_t>(std::max(0, track)) * control.rows_shown / control.line_count));
        std::size_t const travel = control.line_count - control.rows_shown;
        int const top = static_cast<int>(static_cast<std::size_t>(std::max(0, track - thumb)) * control.first_row / travel);
        context.target.fill_round_rect(Rect { rect.x + rect.width - width - px(3), rect.y + px(3) + top, width, std::min(thumb, track) }, width / 2,
            Color::rgba(border.r, border.g, border.b, 0x99));
    }
    // Misspelled words: a red wave under each, as every engine marks them
    // (a period of four device px, two tall).
    for (Fragment::ControlBox::Span const& span : control.misspelled) {
        int const x0 = static_cast<int>(std::lround(span.x0 + context.dx));
        int const x1 = static_cast<int>(std::lround(span.x1 + context.dx));
        int const top = static_cast<int>(std::lround(span.top + context.dy));
        int const amplitude = std::max(1, px(1));
        int const period = 2 * std::max(2, px(2));
        Color const red = Color::rgb(0xe0, 0x1b, 0x24);
        for (int wave_x = x0; wave_x < x1; ++wave_x) {
            int const phase = (wave_x - x0) % period;
            int const rise = phase < period / 2 ? phase : period - phase;
            int const wave_y = top + amplitude * 2 - rise * amplitude * 2 / std::max(1, period / 2);
            context.target.fill_rect(Rect { wave_x, wave_y, 1, line }, red);
        }
    }
    Color const caret_ink = style.caret_color.value_or(ink, style.color);
    // The focus ring is the control's outline now (`:focus-visible
    // { outline: auto }` in the built-in sheet), drawn with every outline.
    if (control.caret_x && g_carets_shown) {
        // A textarea's caret is as tall as its line; a field's stands clear
        // of its edges.
        if (control.kind == ControlKind::TextArea && control.caret_bottom > control.caret_top)
            context.target.fill_rect(snap(*control.caret_x + context.dx, control.caret_top + context.dy, line,
                                         control.caret_bottom - control.caret_top),
                caret_ink);
        else
            context.target.fill_rect(snap(*control.caret_x + context.dx, y + control.pad_top + px(4), line,
                                         control.height - control.pad_top - control.pad_bottom - 2 * px(4)),
                caret_ink);
    }
    if (control.preedit_span && control.preedit_span->second > control.preedit_span->first) {
        // The composing text is underlined, as every editor shows it.
        context.target.fill_rect(snap(control.preedit_span->first + context.dx, y + control.height - px(5),
                                     control.preedit_span->second - control.preedit_span->first, line),
            ink);
    }
}

// `in_own_plane`: the root is being painted flat, on the way through its
// own transform, which is then not applied a second time.
void paint_stacking_context(Context& context, Fragment const& root, bool is_canvas_background_owner, bool in_own_plane = false);
void paint_flow(Context& context, Fragment const& fragment, bool is_canvas_background_owner);

// css-ui-4 §3: a box's outline, around its border box and `outline-offset`
// outside it, taking no room, its corners following the box's border-radius
// (as both engines draw every outline now). An inline box's outline is drawn
// around each line's piece of it. `auto` is the platform's focus ring, two
// toned so that it shows on any page, light or dark: two CSS px of the
// accent the chrome uses, and one of white outside it. Every other style is
// drawn solid, as the borders are.
void paint_outline(Context& context, Fragment const& fragment)
{
    ComputedStyle const* style = fragment.style;
    if (!style || style->visibility != css::Visibility::Visible)
        return;
    css::ComputedStyle::Outline const& outline = style->outline;
    // No style, no outline: an anonymous box's style keeps the initial
    // medium width beside it.
    if (outline.style == css::BorderStyle::None && !outline.automatic)
        return;
    if (outline.width <= 0 && !outline.automatic)
        return;
    float const scale = context.device_scale > 0 ? context.device_scale : 1.0f;
    float const width = outline.automatic ? 2 * scale : outline.width;
    Color const color = outline.automatic ? Color::rgb(0x00, 0x60, 0xdf) : outline.color;
    if (color.a == 0)
        return;
    RoundedRect const border = rounded_box(context, fragment);
    RoundedRect const inside = spread_shape(border, 0, 0, outline.offset);
    RoundedRect const ring = spread_shape(border, 0, 0, outline.offset + width);
    if (ring.width <= 0 || ring.height <= 0)
        return;
    if (!outline.automatic && outline.style != css::BorderStyle::Solid) {
        // Dotted, dashed, double and the shaded styles, drawn as a border
        // of the outline's style on all four sides would be.
        css::BorderSide side;
        side.width = width;
        side.style = outline.style;
        side.color = color;
        context.target.border_ring(ring, { &side, &side, &side, &side });
        return;
    }
    context.target.ring(ring, inside, color);
    if (outline.automatic) {
        RoundedRect const halo = spread_shape(border, 0, 0, outline.offset + width + scale);
        context.target.ring(halo, ring, Color::rgb(0xff, 0xff, 0xff));
    }
}

// A ring in one color, drawn.
void play_ring(Bitmap& target, RoundedRect const& outer, RoundedRect const& inner, Color fill)
{
    target.fill_ring(outer, inner, [fill](float, float, Color& out) {
        out = fill;
        return true;
    });
}

std::optional<Rect> clip_within(Context const& context, Fragment const& fragment, std::optional<Rect> const& current);
std::optional<Rect> clip_for(Context& context, Fragment const& fragment);

// Every outline in a stacking context, after all else in it (CSS 2.1
// Appendix E, step 10), through the clips its boxes sit in; a stacking
// context inside paints its own.
void paint_outlines(Context& context, Fragment const& box)
{
    for (Fragment const& child : box.children) {
        if (child.stacking_context)
            continue;
        paint_outline(context, child);
        if (!child.children.empty()) {
            std::size_t const rounds = context.target.round_clip_depth();
            std::optional<Rect> const restore = context.target.clip();
            context.target.set_clip(clip_within(context, child, restore));
            paint_outlines(context, child);
            context.target.truncate_round_clips(rounds);
            context.target.set_clip(restore);
        }
    }
}

// The box's own background and borders — nothing when its visibility is
// hidden (the box keeps its room).
Rect intersect(Rect const& a, Rect const& b);

// css-multicol-1 §4: the rules between columns, each drawn as a left
// border of the rule's width and style would be, centred in its gap.
void paint_column_rules(Context& context, Fragment const& fragment)
{
    css::BorderSide const& rule = fragment.style->column_rule;
    if (rule.width <= 0 || rule.style == css::BorderStyle::None || rule.style == css::BorderStyle::Hidden
        || rule.color.a == 0)
        return;
    css::BorderSide none;
    none.width = 0;
    // Snapped as a border's width is in the engines that ship: a hairline
    // up to one device pixel, anything wider down to a whole one.
    css::BorderSide snapped = rule;
    float const scale = context.device_scale > 0 ? context.device_scale : 1.0f;
    float const device = rule.width * scale;
    snapped.width = (device < 1 ? 1.0f : std::floor(device)) / scale;
    for (Fragment::ColumnRule const& line : fragment.column_rules) {
        RoundedRect ring;
        ring.x = line.x - snapped.width / 2 + context.dx;
        ring.y = line.top + context.dy;
        ring.width = snapped.width;
        ring.height = line.bottom - line.top;
        if (ring.height <= 0)
            continue;
        if (rule.style == css::BorderStyle::Solid)
            context.target.fill_rect(snap(ring.x, ring.y, ring.width, ring.height), rule.color);
        else
            context.target.border_ring(ring, { &none, &none, &none, &snapped });
    }
}

void paint_box_background(Context& context, Fragment const& fragment, bool skip_background)
{
    // A table's row, row group or column: a background under the cells.
    if (fragment.background_style && !skip_background && !fragment.background_style->hidden()) {
        // With pictures: the whole of the style's background, over a box of
        // these sides and no border.
        ComputedStyle plain = *fragment.background_style;
        for (css::BorderSide* const side : { &plain.border_top, &plain.border_right, &plain.border_bottom, &plain.border_left })
            side->width = 0;
        Fragment area;
        area.element = fragment.element;
        area.style = &plain;
        area.x = fragment.x;
        area.y = fragment.y;
        area.width = fragment.width;
        area.height = fragment.height;
        if (paints_background_apart(plain)) {
            if (plain.background_clips_text())
                area.children = fragment.children;
            paint_background_apart(context, area);
        } else {
            paint_background_color(context, area);
            paint_background_layers(context, area);
        }
    } else if (fragment.background && !skip_background && fragment.background->a != 0
        && (!fragment.style || !fragment.style->hidden()))
        context.target.fill_rect(
            snap(fragment.x + context.dx, fragment.y + context.dy, fragment.width, fragment.height),
            *fragment.background);
    if (!fragment.style || fragment.style->hidden())
        return;
    if (fragment.slice && fragment.slice->bare)
        return;
    if (fragment.slice && !fragment.style->box_decoration_clone) {
        // One piece of a box a fragmentation context broke apart: its slice
        // of the box as a whole (css-break-3 §5.4), the whole painted and
        // cut to the piece across the block axis.
        Fragment whole;
        whole.element = fragment.element;
        whole.style = fragment.style;
        whole.x = fragment.x;
        whole.width = fragment.width;
        whole.y = fragment.y;
        whole.height = fragment.height;
        bool const across = fragment.slice->across;
        (across ? whole.x : whole.y) -= fragment.slice->near(across ? fragment.width : fragment.height);
        (across ? whole.width : whole.height) = fragment.slice->whole_height;
        std::optional<Rect> const before = context.target.clip();
        int const top = round_px(fragment.y + context.dy);
        int const bottom = round_px(fragment.y + fragment.height + context.dy);
        int const left = round_px(fragment.x + context.dx);
        int const right = round_px(fragment.x + fragment.width + context.dx);
        Rect const cut = across ? Rect { left, -(1 << 24), std::max(0, right - left), 1 << 25 }
                                : Rect { -(1 << 24), top, 1 << 25, std::max(0, bottom - top) };
        context.target.set_clip(before ? intersect(*before, cut) : cut);
        paint_background_and_borders(context, whole, skip_background);
        context.target.set_clip(before);
    } else {
        paint_background_and_borders(context, fragment, skip_background);
    }
    // A <button>'s face is its background: under everything inside it,
    // the backgrounds of the blocks it holds among them.
    if (fragment.control && fragment.control->contents)
        paint_control(context, fragment);
    if (!fragment.column_rules.empty())
        paint_column_rules(context, fragment);
}

// Where a picture went, for a host that asked: its rectangle as far as the
// clip and the target let it show.
void note_picture(Context const& context, Bitmap const& picture, Rect drawn)
{
    if (context.pictures == nullptr)
        return;
    int left = std::max(drawn.x, 0);
    int top = std::max(drawn.y, 0);
    int right = std::min(drawn.right(), context.target.width());
    int bottom = std::min(drawn.bottom(), context.target.height());
    if (std::optional<Rect> const& clip = context.target.clip()) {
        left = std::max(left, clip->x);
        top = std::max(top, clip->y);
        right = std::min(right, clip->right());
        bottom = std::min(bottom, clip->bottom());
    }
    if (right > left && bottom > top) {
        context.pictures->push_back({ &picture, Rect { left + context.origin_x, top + context.origin_y, right - left, bottom - top },
            Rect { drawn.x + context.origin_x, drawn.y + context.origin_y, drawn.width, drawn.height } });
    }
}

// Whether the host shows the picture itself.
bool named_apart(Context const& context, Bitmap const* picture)
{
    return context.shown_apart != nullptr
        && std::find(context.shown_apart->begin(), context.shown_apart->end(), picture) != context.shown_apart->end();
}

// The host is told that a picture it meant to show is the page's to paint.
void refuse_picture(Context const& context, Bitmap const& picture)
{
    if (context.pictures != nullptr)
        context.pictures->push_back({ &picture, Rect {}, Rect {}, nullptr, true });
}

// The part of a rectangle that the clip and the target let show.
Rect seen_of(Context const& context, Rect rect)
{
    rect = intersect(rect, Rect { 0, 0, context.target.width(), context.target.height() });
    if (std::optional<Rect> const& clip = context.target.clip())
        rect = intersect(rect, *clip);
    return rect;
}

// The opening for a placement whose place shows `seen` of the target, and
// the placement's own picture of what is under it.
DisplayList::Opening opening_for(Placement& placed, Rect seen)
{
    auto under = std::make_shared<Bitmap>(seen.width, seen.height, Color::rgb(0, 0, 0));
    placed.under = under;
    return { seen, std::move(under), {} };
}

void note_placed(Context const& context, Bitmap const& picture, Rect seen, std::shared_ptr<Placement const> placed)
{
    if (context.pictures == nullptr)
        return;
    seen.x += context.origin_x;
    seen.y += context.origin_y;
    context.pictures->push_back({ &picture, seen, seen, std::move(placed), false });
}

// The most tiles of one picture that the host is asked to put.
constexpr std::size_t most_tiles_apart = 1024;

// A moving picture that lets through what is under it, or that is tiled:
// its place is left open, with what was painted there kept, and the host is
// told where the tiles go. False when the page is to paint it.
bool open_for_tiles(Context& context, std::shared_ptr<Bitmap const> const& picture, DisplayList::Tiles const& tiles)
{
    auto placed = std::make_shared<Placement>();
    placed->see_through = picture->natural.see_through;
    // The tiles as play_tiles goes through them, those that show.
    Rect const all = seen_of(context, tiles.clip);
    if (all.is_empty())
        return false;
    bool too_many = false;
    auto const spans = [&too_many](float start, float end, float step, float size, int from, int to) {
        std::vector<Placement::Span> found;
        int gone_through = 0;
        for (float at = start; at < end; at += step) {
            int const first = round_px(at);
            int const extent = round_px(at + size) - first;
            if (extent > 0 && first < to && first + extent > from)
                found.push_back({ first, extent });
            if (found.size() > most_tiles_apart || ++gone_through > 100000 || !(step > 0)) {
                too_many = !(step > 0) ? found.size() > 1 : true;
                break;
            }
        }
        return found;
    };
    placed->across = spans(tiles.start_x, tiles.end_x, tiles.step_x, tiles.width, all.x, all.right());
    placed->down = spans(tiles.start_y, tiles.end_y, tiles.step_y, tiles.height, all.y, all.bottom());
    std::size_t const count = placed->across.size() * placed->down.size();
    if (count == 0 && !too_many)
        return false;
    // One drawn at under half its size is averaged from more of its pixels
    // than a host reads; and tiles that let through what is under them meet
    // without a seam only at their own size.
    bool const shrunk = tiles.width * 2 < static_cast<float>(picture->width()) || tiles.height * 2 < static_cast<float>(picture->height());
    bool const own_size = std::all_of(placed->across.begin(), placed->across.end(), [&](Placement::Span const& span) { return span.size == picture->width(); })
        && std::all_of(placed->down.begin(), placed->down.end(), [&](Placement::Span const& span) { return span.size == picture->height(); });
    if (too_many || count > most_tiles_apart || shrunk || (count > 1 && placed->see_through && !own_size)) {
        refuse_picture(context, *picture);
        return false;
    }
    Placement::Span const& left = placed->across.front();
    Placement::Span const& right = placed->across.back();
    Placement::Span const& top = placed->down.front();
    Placement::Span const& bottom = placed->down.back();
    Rect const reached { left.at, top.at, right.at + right.size - left.at, bottom.at + bottom.size - top.at };
    Rect const seen = intersect(all, reached);
    if (seen.is_empty())
        return false;
    for (Placement::Span& span : placed->across)
        span.at -= seen.x;
    for (Placement::Span& span : placed->down)
        span.at -= seen.y;
    // Made smaller, it is read between its pixels.
    if (count == 1 && placed->see_through && (left.size < picture->width() || top.size < picture->height())) {
        placed->transform = std::array<double, 9> { static_cast<double>(left.size) / picture->width(), 0, static_cast<double>(left.at), 0,
            static_cast<double>(top.size) / picture->height(), static_cast<double>(top.at), 0, 0, 1 };
        placed->across.clear();
        placed->down.clear();
    }
    context.target.punch(seen, opening_for(*placed, seen));
    note_placed(context, *picture, seen, std::move(placed));
    return true;
}

// A transformed group just recorded, `opened_by` the item that opened it:
// when all it holds is one picture that the host shows itself, the group
// becomes an opening of the shape the picture lands in, and the host is
// told how it gets there. A group that holds such a picture and more is
// painted as it is, and the host told so.
void open_transformed(Context& context, std::size_t opened_by)
{
    using Kind = DisplayList::Kind;
    if (context.shown_apart == nullptr || context.shown_apart->empty())
        return;
    DisplayList const& list = context.target.recorded();
    std::shared_ptr<Bitmap const> picture;
    std::size_t at_item = 0;
    std::size_t held = 0;
    for (std::size_t at = opened_by + 1; at + 1 < list.items.size(); ++at) {
        DisplayList::Item const& item = list.items[at];
        if (item.kind == Kind::FillRect && item.color.a == 0)
            continue;
        ++held;
        std::shared_ptr<Bitmap const> const found = item.kind == Kind::Picture ? list.pictures[item.data].bitmap
            : item.kind == Kind::Tiles                                        ? list.tiles[item.data].picture
            : item.kind == Kind::BorderImage                                  ? list.border_images[item.data].picture
                                                                              : nullptr;
        if (found && named_apart(context, found.get())) {
            if (picture)
                refuse_picture(context, *found);
            picture = found;
            at_item = at;
        }
    }
    if (!picture)
        return;
    DisplayList::Item const& item = list.items[at_item];
    DisplayList::Group const& group = list.groups[list.items[opened_by].data];
    DisplayList::Clip const& clip = list.clips[item.clip];
    std::array<double, 9> const& h = group.to_target.h;
    Rect drawn = item.bounds;
    bool fits = held == 1 && item.kind != Kind::BorderImage && clip.rounds == 0 && group.to_target.is_affine();
    if (fits && item.kind == Kind::Tiles) {
        DisplayList::Tiles const& tiles = list.tiles[item.data];
        fits = !(tiles.start_x + tiles.step_x < tiles.end_x) && !(tiles.start_y + tiles.step_y < tiles.end_y);
        drawn = snap(tiles.start_x, tiles.start_y, tiles.width, tiles.height);
    }
    fits = fits && !drawn.is_empty();
    double const across = fits ? static_cast<double>(drawn.width) / picture->width() : 0;
    double const down = fits ? static_cast<double>(drawn.height) / picture->height() : 0;
    // (Under half its size it is averaged from more than a host reads.)
    fits = fits && std::hypot(h[0], h[3]) * across >= 0.5 && std::hypot(h[1], h[4]) * down >= 0.5;
    if (!fits) {
        refuse_picture(context, *picture);
        return;
    }
    Rect inside = intersect(drawn, Rect { 0, 0, group.area.width, group.area.height });
    if (clip.rect)
        inside = intersect(inside, *clip.rect);
    // From the picture's own pixels to its rectangle on the group's plane,
    // and through the transform.
    css::PlaneTransform to_plane;
    to_plane.h = { across, 0, static_cast<double>(group.area.x + drawn.x), 0, down, static_cast<double>(group.area.y + drawn.y), 0, 0, 1 };
    css::PlaneTransform const lands = group.to_target * to_plane;
    svg::Polygon outline;
    double left = 1e9;
    double top = 1e9;
    double right = -1e9;
    double bottom = -1e9;
    for (auto const& [x, y] : { std::pair { inside.x, inside.y }, std::pair { inside.right(), inside.y },
             std::pair { inside.right(), inside.bottom() }, std::pair { inside.x, inside.bottom() } }) {
        double to_x = 0;
        double to_y = 0;
        group.to_target.map(group.area.x + x, group.area.y + y, to_x, to_y);
        outline.push_back({ static_cast<float>(to_x), static_cast<float>(to_y) });
        left = std::min(left, to_x);
        top = std::min(top, to_y);
        right = std::max(right, to_x);
        bottom = std::max(bottom, to_y);
    }
    auto const whole = [](double value) { return static_cast<int>(std::clamp(value, -1.0e8, 1.0e8)); };
    Rect const box { whole(std::floor(left)), whole(std::floor(top)), whole(std::ceil(right)) - whole(std::floor(left)),
        whole(std::ceil(bottom)) - whole(std::floor(top)) };
    Rect const seen = inside.is_empty() ? Rect {} : seen_of(context, box);
    if (seen.is_empty())
        return; // nothing of it shows, and the group draws nothing
    auto placed = std::make_shared<Placement>();
    placed->see_through = picture->natural.see_through;
    placed->transform = lands.h;
    (*placed->transform)[2] -= seen.x;
    (*placed->transform)[5] -= seen.y;
    DisplayList::Opening opening = opening_for(*placed, seen);
    opening.outline.push_back(std::move(outline));
    context.target.open_instead(opened_by, std::move(opening));
    note_placed(context, *picture, seen, std::move(placed));
}

// A picture made smaller for where it is drawn, kept for the next paint as
// every engine keeps an image decoded at its displayed size: averaging a
// large photo down to its box on every paint was most of a paint of a page
// of photos. Per thread (each page paints on its own), by the picture —
// held weakly, so one freed never answers for another at its address — and
// the size drawn; the least recently drawn go past a budget.
class ScaledPictures {
public:
    std::shared_ptr<Bitmap const> at(std::shared_ptr<Bitmap const> const& source, int width, int height)
    {
        Key const key { source.get(), width, height };
        if (auto const found = m_index.find(key); found != m_index.end()) {
            if (found->second->source.lock() == source) {
                m_order.splice(m_order.begin(), m_order, found->second);
                return found->second->scaled;
            }
            m_bytes -= bytes_of(*found->second->scaled);
            m_order.erase(found->second);
            m_index.erase(found);
        }
        auto scaled = std::make_shared<Bitmap>(width, height, Color::rgba(0, 0, 0, 0));
        scaled->draw_scaled(*source, Rect { 0, 0, width, height });
        m_bytes += bytes_of(*scaled);
        m_order.push_front(Entry { key, source, scaled });
        m_index.emplace(key, m_order.begin());
        while (m_bytes > budget && m_order.size() > 1) {
            Entry const& last = m_order.back();
            m_bytes -= bytes_of(*last.scaled);
            m_index.erase(last.key);
            m_order.pop_back();
        }
        return scaled;
    }

private:
    static constexpr std::size_t budget = 96u << 20;
    static std::size_t bytes_of(Bitmap const& bitmap)
    {
        return static_cast<std::size_t>(bitmap.width()) * static_cast<std::size_t>(bitmap.height()) * 4;
    }
    struct Key {
        Bitmap const* source;
        int width;
        int height;
        bool operator==(Key const&) const = default;
    };
    struct KeyHash {
        std::size_t operator()(Key const& key) const
        {
            return std::hash<void const*> {}(key.source) * 31 + static_cast<std::size_t>(key.width) * 7919
                + static_cast<std::size_t>(key.height);
        }
    };
    struct Entry {
        Key key;
        std::weak_ptr<Bitmap const> source;
        std::shared_ptr<Bitmap const> scaled;
    };
    std::list<Entry> m_order;
    std::unordered_map<Key, std::list<Entry>::iterator, KeyHash> m_index;
    std::size_t m_bytes = 0;
};

thread_local ScaledPictures t_scaled_pictures;

// A picture into its rectangle, drawn: a video's frame smoothly, as browsers
// draw video, anything else with the painter's own filtering.
void play_picture(Bitmap& target, std::shared_ptr<Bitmap const> const& bitmap, Rect drawn, bool video)
{
    if (video)
        target.draw_scaled_opaque(*bitmap, drawn);
    else if (drawn.width > 0 && drawn.height > 0 && drawn.width < bitmap->width() && drawn.height < bitmap->height()
        && static_cast<long long>(drawn.width) * drawn.height >= 4096 && static_cast<long long>(drawn.width) * drawn.height <= 16'000'000)
        target.draw(*t_scaled_pictures.at(bitmap, drawn.width, drawn.height), drawn.x, drawn.y);
    else
        target.draw_scaled(*bitmap, drawn);
}

// A picture into its rectangle. One that the host shows itself — a video's
// frame, or a picture that moves — is not drawn: its place is left open.
void draw_picture(Context& context, Fragment::ImageBox const& box, Rect drawn)
{
    // One the host lays over the page is not drawn here; where it would
    // have been, and through what, is said.
    if (context.apart != nullptr && !box.crisp) {
        ApartBoxes const& over = *context.apart;
        Bitmap const* const picture = box.bitmap.get();
        bool const left_out = over.pictures != nullptr && over.pictures->contains(picture);
        if (over.reached != nullptr && (left_out || (over.pictures_noted != nullptr && over.pictures_noted->contains(picture))))
            over.reached->push_back({ nullptr, context.target.clip(), context.target.round_clip_depth() > 0, picture, drawn });
        if (left_out) {
            if (over.watched_picture == picture)
                context.target.watched();
            return;
        }
    }
    bool apart = named_apart(context, box.bitmap.get());
    if (apart && box.bitmap->natural.see_through) {
        DisplayList::Tiles one;
        one.width = one.step_x = static_cast<float>(drawn.width);
        one.height = one.step_y = static_cast<float>(drawn.height);
        one.start_x = static_cast<float>(drawn.x);
        one.start_y = static_cast<float>(drawn.y);
        one.end_x = static_cast<float>(drawn.right());
        one.end_y = static_cast<float>(drawn.bottom());
        one.clip = drawn;
        apart = open_for_tiles(context, box.bitmap, one);
        if (!apart)
            context.target.picture(box.bitmap, drawn, false);
    } else {
        if (apart)
            context.target.punch(drawn);
        else
            context.target.picture(box.bitmap, drawn, box.video && !box.crisp);
        note_picture(context, *box.bitmap, drawn);
    }
    // SASHFOLD_PAINT_TRACE=1: every picture drawn — its size, where, and
    // how many of its pixels are not transparent — the instrument for an
    // image laid out and not seen: rasterized empty, or drawn and covered.
    static bool const traced = [] { char const* const set = std::getenv("SASHFOLD_PAINT_TRACE"); return set != nullptr && set[0] == '1'; }();
    if (traced) {
        unsigned opaque = 0;
        for (int y = 0; y < box.bitmap->height(); ++y) {
            for (int x = 0; x < box.bitmap->width(); ++x)
                opaque += box.bitmap->pixel(x, y).a != 0 ? 1u : 0u;
        }
        std::cerr << "paint: " << (box.video ? "video " : "image ") << box.bitmap->width() << "x" << box.bitmap->height() << " at " << drawn.x << "," << drawn.y
                  << " " << drawn.width << "x" << drawn.height << " opaque " << opaque << (apart ? " (shown apart)" : "") << "\n";
    }
}

// A media element's controls (layout/MediaControls.h), over its picture:
// drawn after it, so over a video the host shows apart too (what the page
// paints over the opening lies over the layer). An audio element's are a
// light rounded bar with dark marks; a video's a shade rising from its
// foot with white ones, shown only while the shell says the bar is up.
void paint_media_controls(Context& context, Fragment const& fragment)
{
    Fragment::MediaControlsBox const& box = *fragment.media_controls;
    if (!box.view || box.width <= 0 || box.height <= 0)
        return;
    layout::MediaControlsView const& view = *box.view;
    if (box.video && !view.bar_shown)
        return;
    float const s = box.scale > 0 ? box.scale : 1.0f;
    layout::MediaControlsGeometry const g = layout::media_controls_geometry(box.x + context.dx, box.y + context.dy, box.width, box.height,
        box.video, s, view, box.fonts);
    Recorder& target = context.target;
    std::optional<Rect> const before = target.clip();
    Rect limit = snap(box.x + context.dx, box.y + context.dy, box.width, box.height);
    if (before)
        limit = intersect(limit, *before);
    target.set_clip(limit);
    auto rect_of = [](layout::MediaControlsGeometry::Box const& b) { return snap(b.x, b.y, b.width, b.height); };
    Color const ink = box.video ? Color::rgb(255, 255, 255) : Color::rgba(0, 0, 0, 222);
    auto faded = [](Color c, float share) { return Color::rgba(c.r, c.g, c.b, static_cast<std::uint8_t>(std::lround(c.a * std::clamp(share, 0.0f, 1.0f)))); };
    if (box.video) {
        // The shade: clear at the top of the bar and a little above, to 60%
        // black at the foot, so white marks read over any picture.
        float const top = g.bar.y - 16 * s;
        float const bottom = g.bar.y + g.bar.height;
        for (int y = static_cast<int>(std::floor(top)); y < static_cast<int>(std::ceil(bottom)); ++y) {
            float const share = std::clamp((static_cast<float>(y) + 0.5f - top) / (bottom - top), 0.0f, 1.0f);
            target.fill_rect(Rect { limit.x, y, limit.width, 1 }, Color::rgba(0, 0, 0, static_cast<std::uint8_t>(std::lround(153 * share))));
        }
    } else {
        Rect const bar = rect_of(g.bar);
        target.fill_round_rect(bar, std::min(bar.height / 2, static_cast<int>(std::lround(27 * s))), Color::rgb(241, 243, 244));
    }
    auto fill = [&](std::vector<svg::Polygon> const& shapes, Color color) { target.shapes(shapes, limit, color); };
    auto strokes = [&](std::vector<svg::Polyline> const& lines, float width, Color color) {
        svg::StrokeStyle style;
        style.width = width;
        style.cap = svg::LineCap::Round;
        style.join = svg::LineJoin::Round;
        fill(svg::stroke(lines, style), color);
    };
    auto disc = [](float cx, float cy, float r) {
        svg::Polygon round;
        for (int i = 0; i < 24; ++i) {
            float const a = static_cast<float>(i) * 6.2831853f / 24;
            round.push_back({ cx + r * std::cos(a), cy + r * std::sin(a) });
        }
        return round;
    };
    auto bar_shape = [](float x0, float y0, float x1, float y1) { return svg::Polygon { { x0, y0 }, { x1, y0 }, { x1, y1 }, { x0, y1 } }; };
    auto lit = [&](layout::MediaControlsPart part) { return view.hover == part ? ink : faded(ink, box.video ? 0.9f : 0.85f); };

    if (!g.play.empty()) {
        float const cx = g.play.x + g.play.width / 2;
        float const cy = g.play.y + g.play.height / 2;
        float const u = g.icon / 16;
        if (view.paused || view.ended)
            fill({ svg::Polygon { { cx - 5 * u, cy - 7 * u }, { cx + 7 * u, cy }, { cx - 5 * u, cy + 7 * u } } }, lit(layout::MediaControlsPart::Play));
        else
            fill({ bar_shape(cx - 6 * u, cy - 7 * u, cx - 2 * u, cy + 7 * u), bar_shape(cx + 2 * u, cy - 7 * u, cx + 6 * u, cy + 7 * u) },
                lit(layout::MediaControlsPart::Play));
    }
    if (!g.mute.empty()) {
        float const cx = g.mute.x + g.mute.width / 2 - 2 * s;
        float const cy = g.mute.y + g.mute.height / 2;
        float const u = g.icon / 16;
        Color const color = lit(layout::MediaControlsPart::Mute);
        fill({ svg::Polygon { { cx - 7 * u, cy - 3 * u }, { cx - 3 * u, cy - 3 * u }, { cx + 2 * u, cy - 8 * u }, { cx + 2 * u, cy + 8 * u },
                 { cx - 3 * u, cy + 3 * u }, { cx - 7 * u, cy + 3 * u } } },
            color);
        if (view.muted || view.volume <= 0) {
            strokes({ svg::Polyline { { { cx + 5 * u, cy - 4 * u }, { cx + 11 * u, cy + 4 * u } } },
                        svg::Polyline { { { cx + 5 * u, cy + 4 * u }, { cx + 11 * u, cy - 4 * u } } } },
                1.8f * u, color);
        } else {
            std::vector<svg::Polyline> waves;
            for (float r : { 5.0f, 9.0f }) {
                if (r > 6 && view.volume < 0.5)
                    continue;
                svg::Polyline arc;
                for (int i = 0; i <= 8; ++i) {
                    float const a = -0.8f + 1.6f * static_cast<float>(i) / 8;
                    arc.points.push_back({ cx + 2 * u + r * u * std::cos(a), cy + r * u * std::sin(a) });
                }
                waves.push_back(arc);
            }
            strokes(waves, 1.8f * u, color);
        }
    }
    if (!g.fullscreen.empty()) {
        float const cx = g.fullscreen.x + g.fullscreen.width / 2;
        float const cy = g.fullscreen.y + g.fullscreen.height / 2;
        float const u = g.icon / 16;
        float const out = 6 * u, leg = 4 * u;
        std::vector<svg::Polyline> corners;
        for (float sx : { -1.0f, 1.0f }) {
            for (float sy : { -1.0f, 1.0f }) {
                // Corners pointing out to enter full screen, in to leave it.
                float const ox = cx + sx * out, oy = cy + sy * out;
                float const in = view.fullscreen ? 1.0f : -1.0f;
                corners.push_back(svg::Polyline { { { ox + in * sx * leg, oy }, { ox, oy }, { ox, oy + in * sy * leg } } });
            }
        }
        strokes(corners, 2 * u, lit(layout::MediaControlsPart::Fullscreen));
    }
    auto slider = [&](layout::MediaControlsGeometry::Box const& track, double share, std::vector<std::pair<double, double>> const* ranges,
                      double length, bool hovered) {
        float const r = track.height / 2;
        auto segment = [&](double from, double to, Color color) {
            float const x0 = track.x + track.width * static_cast<float>(std::clamp(from, 0.0, 1.0));
            float const x1 = track.x + track.width * static_cast<float>(std::clamp(to, 0.0, 1.0));
            if (x1 - x0 < 0.5f)
                return;
            svg::Polygon shape;
            // A stadium: the ends rounded by half the line's height.
            for (int i = 0; i <= 8; ++i) {
                float const a = 1.5707963f + 3.1415927f * static_cast<float>(i) / 8;
                shape.push_back({ x0 + r + r * std::cos(a), track.y + r - r * std::sin(a) });
            }
            for (int i = 0; i <= 8; ++i) {
                float const a = -1.5707963f + 3.1415927f * static_cast<float>(i) / 8;
                shape.push_back({ x1 - r + r * std::cos(a), track.y + r - r * std::sin(a) });
            }
            fill({ shape }, color);
        };
        segment(0, 1, faded(ink, box.video ? 0.3f : 0.15f));
        if (ranges && length > 0 && std::isfinite(length)) {
            for (auto const& [from, to] : *ranges)
                segment(from / length, to / length, faded(ink, box.video ? 0.5f : 0.3f));
        }
        segment(0, share, ink);
        float const thumb = (hovered ? 7 : 6) * s;
        fill({ disc(track.x + track.width * static_cast<float>(std::clamp(share, 0.0, 1.0)), track.y + r, thumb) }, ink);
    };
    if (!g.timeline.empty()) {
        double share = 0;
        if (view.scrubbing)
            share = *view.scrubbing;
        else if (std::isfinite(view.duration) && view.duration > 0)
            share = view.position / view.duration;
        slider(g.timeline, share, &view.buffered, view.duration, view.hover == layout::MediaControlsPart::Timeline);
    }
    if (!g.volume.empty())
        slider(g.volume, view.muted ? 0.0 : view.volume, nullptr, 0, view.hover == layout::MediaControlsPart::Volume);
    if (!g.time.empty() && box.fonts) {
        double const shown = view.scrubbing && std::isfinite(view.duration) ? *view.scrubbing * view.duration : view.position;
        std::string const text = layout::media_time_text(shown, view.duration);
        float const baseline = g.time.y + g.time.height / 2 + g.text_size * 0.35f;
        // The digits as a run of their own: each glyph at the pen, the pen
        // moved by its advance.
        auto shaped = std::make_shared<text::ShapedText>();
        for (char c : text) {
            text::FontStack::Glyph const glyph = box.fonts->glyph_for(static_cast<char32_t>(static_cast<unsigned char>(c)));
            text::PlacedGlyph placed;
            placed.face = glyph.face;
            placed.glyph = glyph.glyph;
            placed.advance = glyph.face->advance(glyph.glyph, g.text_size);
            shaped->glyphs.push_back(placed);
            shaped->pen_end += placed.advance;
        }
        shaped->width = shaped->pen_end;
        DisplayList::GlyphRun time;
        time.shaped = std::move(shaped);
        time.style.font_size = g.text_size;
        target.text(target.add_run(std::move(time)), g.time.x, baseline, ink, false);
    }
    target.set_clip(before);
}

// A place opened in the target, what it held kept first where the opening
// asks for it.
void play_punch(Bitmap& target, DisplayList const& list, DisplayList::Item const& item, int left = 0, int top = 0)
{
    Rect const bounds { item.bounds.x - left, item.bounds.y - top, item.bounds.width, item.bounds.height };
    if (item.data == 0) {
        target.punch(bounds);
        return;
    }
    DisplayList::Opening const& opening = list.openings[item.data - 1];
    opening.under->blit(target, left - opening.place.x, top - opening.place.y);
    if (opening.outline.empty()) {
        target.punch(bounds);
        return;
    }
    svg::Mask const mask = svg::rasterize_exact(opening.outline, svg::FillRule::NonZero, opening.place.x, opening.place.y,
        opening.place.right(), opening.place.bottom());
    target.punch(Rect { mask.left - left, mask.top - top, mask.width, mask.height }, mask.alpha);
}

// Polygons filled with a color, drawn, as far as `limit` reaches.
void play_shapes(Bitmap& target, DisplayList::Shapes const& shapes, Color color, int left = 0, int top = 0)
{
    Rect const& limit = shapes.limit;
    auto faded = [](Color c, float share) { return Color::rgba(c.r, c.g, c.b, static_cast<std::uint8_t>(std::lround(c.a * std::clamp(share, 0.0f, 1.0f)))); };
    svg::Mask const mask = svg::rasterize(shapes.polygons, svg::FillRule::NonZero, limit.x, limit.y, limit.right(), limit.bottom());
    for (int y = 0; y < mask.height; ++y) {
        for (int x = 0; x < mask.width; ++x) {
            std::uint8_t const covered = mask.alpha[static_cast<std::size_t>(y * mask.width + x)];
            if (covered != 0)
                target.blend_pixel(mask.left + x - left, mask.top + y - top, faded(color, covered / 255.0f));
        }
    }
}

// The box's replaced content: its picture or its control. Appendix E
// paints a block-level replaced element's content after the floats, with
// the inline content, and its background before them with the other block
// backgrounds, so the two halves are separate.
void paint_box_replaced(Context& context, Fragment const& fragment)
{
    if (!fragment.style || fragment.style->hidden())
        return;
    if (fragment.control && !fragment.control->contents)
        paint_control(context, fragment);
    if (fragment.image && fragment.image->bitmap) {
        Fragment::ImageBox const& box = *fragment.image;
        // A replaced element's picture is cut as any box's contents are, by
        // its overflow (css-overflow-3 §3): at the edge of its content box
        // unless a rule says otherwise, and to that edge's curve.
        std::size_t const rounds = context.target.round_clip_depth();
        std::optional<Rect> const before = clip_for(context, fragment);
        // object-fit gives the picture another shape than its box, and so
        // does a drawing that reaches past it.
        if (box.drawn)
            draw_picture(context, box, snap(box.drawn->x + context.dx, box.drawn->y + context.dy, box.drawn->width, box.drawn->height));
        else
            draw_picture(context, box, snap(box.x + context.dx, box.y + context.dy, box.width, box.height));
        context.target.set_clip(before);
        context.target.truncate_round_clips(rounds);
    }
    if (fragment.media_controls)
        paint_media_controls(context, fragment);
}

// The box's own painting, whole: background, borders, picture, control.
void paint_box(Context& context, Fragment const& fragment, bool skip_background)
{
    paint_box_background(context, fragment, skip_background);
    paint_box_replaced(context, fragment);
}

Rect intersect(Rect const& a, Rect const& b)
{
    int const left = std::max(a.x, b.x);
    int const top = std::max(a.y, b.y);
    int const right = std::min(a.right(), b.right());
    int const bottom = std::min(a.bottom(), b.bottom());
    return Rect { left, top, std::max(0, right - left), std::max(0, bottom - top) };
}

// The clip a box imposes on what it contains: its overflow clip edge, when
// its overflow is not visible and overflow applies to it; else the clip as it
// was.
// Whether a box clips what it holds on each axis: by its overflow, where
// overflow applies, or on both axes by paint containment.
bool clips_x(ComputedStyle const& style)
{
    return (style.overflow_applies && style.overflow_x != css::Overflow::Visible) || style.paint_contained();
}

bool clips_y(ComputedStyle const& style)
{
    return (style.overflow_applies && style.overflow_y != css::Overflow::Visible) || style.paint_contained();
}

std::optional<Rect> clip_within(Context const& context, Fragment const& fragment,
    std::optional<Rect> const& current)
{
    if (fragment.control && fragment.control->text_inset) {
        auto const [from_left, from_right] = *fragment.control->text_inset;
        Rect const area = snap(fragment.x + context.dx + from_left, fragment.y + context.dy,
            std::max(0.0f, fragment.width - from_left - from_right), fragment.height);
        return current ? intersect(area, *current) : area;
    }
    if (!fragment.style || (!clips_x(*fragment.style) && !clips_y(*fragment.style)))
        return current;
    ComputedStyle const& style = *fragment.style;
    layout::ClipInsets const edges = layout::clip_insets(fragment);
    Rect box = snap(fragment.x + context.dx + edges.left, fragment.y + context.dy + edges.top,
        std::max(0.0f, fragment.width - edges.left - edges.right), std::max(0.0f, fragment.height - edges.top - edges.bottom));
    // An axis left visible is not clipped at all: `overflow: clip visible`
    // holds the sides in and lets the box run off the top and bottom.
    if (!clips_x(style)) {
        box.x = 0;
        box.width = context.target.width();
    }
    if (!clips_y(style)) {
        box.y = 0;
        box.height = context.target.height();
    }
    return current ? intersect(box, *current) : box;
}

// The curve a box's contents are cut along: the border box's moved in to the
// overflow clip edge, or out to it as an outer shadow's is by its spread
// (css-overflow-4 §3.2).
RoundedRect clip_curve_at(Fragment const& fragment, float dx, float dy)
{
    layout::ClipInsets const edges = layout::clip_insets(fragment);
    RoundedRect const outer = rounded_box_at(fragment, dx, dy);
    RoundedRect shape = outer.inset(std::max(0.0f, edges.left), std::max(0.0f, edges.top), std::max(0.0f, edges.right), std::max(0.0f, edges.bottom));
    auto const grown = [&](float& across, float& down, float outer_across, float outer_down, float side, float end) {
        float const coverage = outer.width > 0 && outer.height > 0 ? 2 * std::min(outer_across / outer.width, outer_down / outer.height) : 0;
        if (side < 0)
            across = spread_radius(outer_across, -side, coverage);
        if (end < 0)
            down = spread_radius(outer_down, -end, coverage);
    };
    grown(shape.top_left_x, shape.top_left_y, outer.top_left_x, outer.top_left_y, edges.left, edges.top);
    grown(shape.top_right_x, shape.top_right_y, outer.top_right_x, outer.top_right_y, edges.right, edges.top);
    grown(shape.bottom_right_x, shape.bottom_right_y, outer.bottom_right_x, outer.bottom_right_y, edges.right, edges.bottom);
    grown(shape.bottom_left_x, shape.bottom_left_y, outer.bottom_left_x, outer.bottom_left_y, edges.left, edges.bottom);
    Rect const snapped = snap(fragment.x + dx + edges.left, fragment.y + dy + edges.top,
        std::max(0.0f, fragment.width - edges.left - edges.right), std::max(0.0f, fragment.height - edges.top - edges.bottom));
    shape.x = static_cast<float>(snapped.x);
    shape.y = static_cast<float>(snapped.y);
    shape.width = static_cast<float>(snapped.width);
    shape.height = static_cast<float>(snapped.height);
    shape.settle();
    return shape;
}

RoundedRect clip_curve(Context const& context, Fragment const& fragment) { return clip_curve_at(fragment, context.dx, context.dy); }

// Whether a box's corners cut what it holds. Only a box that clips both
// ways does: with one axis left visible there is nothing to round
// against (CSS Overflow §corner clipping).
bool clips_corners(Fragment const& fragment)
{
    return fragment.style && clips_x(*fragment.style) && clips_y(*fragment.style);
}

// Narrows the clip to a box's padding box while its contents paint, when
// its overflow is not visible; returns what to restore. A box with
// curved corners clips along the curve as well.
std::optional<Rect> clip_for(Context& context, Fragment const& fragment)
{
    std::optional<Rect> const previous = context.target.clip();
    context.target.set_clip(clip_within(context, fragment, previous));
    if (clips_corners(fragment) && fragment.style->rounded()) {
        RoundedRect const curve = clip_curve(context, fragment);
        if (!curve.is_rectangular())
            context.target.push_round_clip(curve);
    }
    return previous;
}

// A child painted at its own level of the stacking context rather than in
// the flow: a positioned box, at its z-index, or a box that is a stacking
// context for another reason — an opacity below one, a transform — which
// CSS Color §3.2 paints as if it were positioned at level zero.
bool paints_as_layer(Fragment const& child)
{
    return child.positioned || child.stacking_context;
}

// An inline-level box: an inline box's piece on a line, an inline-block,
// an inline flex or grid container, an inline table, an inline replaced
// element — painted with the line it is on. Everything else is
// block-level, the boxes of the flow's own making (anonymous, without a
// style) and the table parts included.
bool inline_level(Fragment const& fragment)
{
    if (!fragment.style)
        return false;
    switch (fragment.style->display) {
    case css::Display::Inline:
    case css::Display::InlineBlock:
    case css::Display::InlineFlex:
    case css::Display::InlineGrid:
    case css::Display::InlineTable:
        return true;
    default:
        return false;
    }
}

bool block_level(Fragment const& fragment)
{
    return !inline_level(fragment);
}

// A box that paints as one unit at the inline-content step, as if it made
// a stacking context of its own with its block descendants and floats
// inside it: an atomic inline — Appendix E says so of an inline-block and
// an inline table — and a flex or grid item, which css-flexbox §4 and
// css-grid §6 paint exactly as inline-blocks. An inline box is not: it is
// open to the flow around it, and a block it was split around is the
// containing block's block-level descendant, painted with the others.
bool paints_whole(Fragment const& parent, Fragment const& child)
{
    if (parent.style) {
        switch (parent.style->display) {
        case css::Display::Flex:
        case css::Display::InlineFlex:
        case css::Display::Grid:
        case css::Display::InlineGrid:
            return true;
        default:
            break;
        }
    }
    return inline_level(child) && child.style->display != css::Display::Inline;
}

// Walks into a box for one of the steps below with the clip the box puts
// on what it holds, and takes the clip off again after.
template <typename Walk>
void descend(Context& context, Fragment const& box, Walk const& walk)
{
    std::size_t const rounds = context.target.round_clip_depth();
    std::optional<Rect> const restore = clip_for(context, box);
    // A box whose contents the host shows apart is not walked into at any
    // of the steps; the clip its contents would have been painted through
    // is said (once for each step that came to it).
    if (context.apart != nullptr && context.apart->scrollers != nullptr && context.apart->scrollers->contains(&box)) {
        if (context.apart->reached != nullptr)
            context.apart->reached->push_back({ &box, context.target.clip(), context.target.round_clip_depth() > 0 });
    } else {
        walk(context, box);
    }
    context.target.truncate_round_clips(rounds);
    context.target.set_clip(restore);
}

// CSS 2.1 Appendix E, step 3: the backgrounds and borders of every in-flow
// block-level descendant, in tree order — through an inline box, whose
// own background is inline content, to a block it was split around. The
// floats, the positioned boxes and the stacking contexts are painted at
// their own steps and levels, and an atomic inline paints whole at step 6.
void paint_block_backgrounds(Context& context, Fragment const& box)
{
    for (Fragment const& child : box.children) {
        if (child.floating || paints_as_layer(child) || paints_whole(box, child))
            continue;
        if (block_level(child))
            paint_box_background(context, child, false);
        descend(context, child, paint_block_backgrounds);
    }
}

// What a float cut off at the end of a line-clamp container keeps: all that
// is above the cut, however far to its sides.
Rect cut_rect_of(Context const& context, Fragment const& fragment)
{
    constexpr float far = 1.0e6f;
    float const bottom = fragment.cut_bottom.value_or(far) + context.dy;
    return snap(-far, -far, 2 * far, bottom + far);
}

// Step 4: every non-positioned float in tree order, each as one unit — its
// own box and then its own steps 3 to 6 — except that its positioned
// descendants and the stacking contexts inside it belong to the context
// around it, which is what the layer walk gathers.
void paint_floats(Context& context, Fragment const& box)
{
    for (Fragment const& child : box.children) {
        if (paints_as_layer(child))
            continue;
        if (child.floating) {
            std::optional<Rect> const saved = context.target.clip();
            if (child.cut_bottom) {
                Rect const cut = cut_rect_of(context, child);
                context.target.set_clip(saved ? intersect(*saved, cut) : cut);
            }
            paint_flow(context, child, false);
            context.target.set_clip(saved);
            continue;
        }
        if (paints_whole(box, child))
            continue;
        descend(context, child, paint_floats);
    }
}

// Step 6: the inline content of the box and of each in-flow block-level
// descendant, in tree order — a block-level replaced element's picture,
// then the pieces of the inline boxes on the lines, each with its own
// background, borders and whatever it holds, the atomic inlines as units,
// and the lines' text. A box's boxes come before its own runs, so a line's
// words are over the inline box drawn under them.
void paint_inline_content(Context& context, Fragment const& box)
{
    Fragment const* const outer_holder = context.line_holder;
    if (!box.runs.empty() || !inline_level(box))
        context.line_holder = &box;
    for (Fragment const& child : box.children) {
        if (child.floating || paints_as_layer(child) || elided(context, child))
            continue;
        if (paints_whole(box, child)) {
            paint_flow(context, child, false);
        } else if (block_level(child)) {
            paint_box_replaced(context, child);
            descend(context, child, paint_inline_content);
        } else {
            paint_flow(context, child, false);
        }
    }
    context.line_holder = outer_holder;
    for (TextRun const& run : box.runs) {
        if (!run.style->hidden())
            paint_run(context, run);
    }
    // The ellipses its lines end in.
    if (context.elisions && !context.elisions->marks.empty()) {
        if (auto const it = context.elisions->marks.find(&box); it != context.elisions->marks.end()) {
            for (TextRun const& mark : it->second) {
                if (!mark.style->hidden())
                    paint_whole_run(context, mark);
            }
        }
    }
}

// What flows inside a box, in the order of CSS 2.1 Appendix E: the
// backgrounds of all the block-level boxes in it first, then the floats
// over them, then the inline content — the lines and their inline boxes —
// over the floats, clipped to the box when its overflow is hidden. So a
// float overlapping a later block sits over that block's background and
// under its words, as it does in every engine. The positioned descendants
// and the stacking contexts are not here: they belong to the stacking
// context and paint at their level in it.
void paint_contents(Context& context, Fragment const& fragment)
{
    std::size_t const rounds = context.target.round_clip_depth();
    std::optional<Rect> const restore = clip_for(context, fragment);
    // A box whose contents the host shows apart: nothing of them here, and
    // the clip they would have been painted through said.
    if (context.apart != nullptr && context.apart->scrollers != nullptr && context.apart->scrollers->contains(&fragment)) {
        if (context.apart->reached != nullptr)
            context.apart->reached->push_back({ &fragment, context.target.clip(), context.target.round_clip_depth() > 0 });
        context.target.truncate_round_clips(rounds);
        context.target.set_clip(restore);
        return;
    }
    paint_block_backgrounds(context, fragment);
    paint_floats(context, fragment);
    paint_inline_content(context, fragment);
    context.target.truncate_round_clips(rounds);
    context.target.set_clip(restore);
}

// A box and what flows inside it.
void paint_flow(Context& context, Fragment const& fragment, bool is_canvas_background_owner)
{
    paint_box(context, fragment, is_canvas_background_owner);
    paint_contents(context, fragment);
}

// --- Scrollbars -------------------------------------------------------------------

// The scrollport: the padding box of a box that scrolls, where its content
// is shown and where its bars are drawn.
Rect scrollport(Fragment const& box)
{
    ComputedStyle const& s = *box.style;
    return snap(box.x + s.border_left.width, box.y + s.border_top.width,
        box.width - s.border_left.width - s.border_right.width,
        box.height - s.border_top.width - s.border_bottom.width);
}

// A bar along one axis: the track fills the scrollport's edge, and the
// thumb is as long a part of it as the scrollport is of the whole content,
// placed as far along as the content has been scrolled. It never falls
// below a size a reader can catch hold of.
ScrollbarGeometry bar_along(Rect track, float visible, float range, float at, bool vertical)
{
    int const length = vertical ? track.height : track.width;
    float const whole = visible + range;
    int const minimum = std::min(length, 20);
    int thumb = whole > 0 ? round_px(static_cast<float>(length) * visible / whole) : length;
    thumb = std::clamp(thumb, minimum, length);
    float const fraction = range > 0 ? std::clamp(at / range, 0.0f, 1.0f) : 0.0f;
    int const travel = length - thumb;
    int const start = round_px(fraction * static_cast<float>(travel));
    Rect thumb_rect = track;
    if (vertical) {
        thumb_rect.y += start;
        thumb_rect.height = thumb;
    } else {
        thumb_rect.x += start;
        thumb_rect.width = thumb;
    }
    return ScrollbarGeometry { track, thumb_rect };
}

// A box shows a bar on an axis when the style asks for one always, or asks
// for one when there is something out of sight and there is. The bars sit
// inside the scrollport over the content rather than taking room from it:
// reserving room would have to happen while the box is being laid out, and
// what the box holds is what decides whether a bar is needed at all.
std::optional<ScrollbarGeometry> vertical_bar(Fragment const& box, layout::ScrollOffset offset)
{
    if (!box.style || !box.style->overflow_applies)
        return std::nullopt;
    if (!css::shows_scrollbar(box.style->overflow_y, box.scroll_extent_y() > 0))
        return std::nullopt;
    Rect const port = scrollport(box);
    int const width = round_px(scrollbar_width);
    if (port.width <= width || port.height <= 0)
        return std::nullopt;
    bool const across = css::shows_scrollbar(box.style->overflow_x, box.scroll_extent_x() > 0);
    Rect track { port.x + port.width - width, port.y, width,
        port.height - (across ? width : 0) };
    if (track.height <= 0)
        return std::nullopt;
    return bar_along(track, static_cast<float>(track.height), box.scroll_extent_y(), offset.y - box.scroll_least_y, true);
}

std::optional<ScrollbarGeometry> horizontal_bar(Fragment const& box, layout::ScrollOffset offset)
{
    if (!box.style || !box.style->overflow_applies)
        return std::nullopt;
    if (!css::shows_scrollbar(box.style->overflow_x, box.scroll_extent_x() > 0))
        return std::nullopt;
    Rect const port = scrollport(box);
    int const width = round_px(scrollbar_width);
    if (port.height <= width || port.width <= 0)
        return std::nullopt;
    bool const down = css::shows_scrollbar(box.style->overflow_y, box.scroll_extent_y() > 0);
    Rect track { port.x, port.y + port.height - width, port.width - (down ? width : 0), width };
    if (track.width <= 0)
        return std::nullopt;
    return bar_along(track, static_cast<float>(track.width), box.scroll_extent_x(), offset.x - box.scroll_least_x, false);
}

// Drawn in the greys a bar keeps when the page asks for no colour of its
// own: a track that barely marks the edge and a thumb dark enough to find
// on any background, both translucent so the content stays legible under
// them.
constexpr Color bar_track = Color::rgba(0, 0, 0, 20);
constexpr Color bar_thumb = Color::rgba(0, 0, 0, 120);

void paint_bar(Context& context, ScrollbarGeometry const& bar)
{
    Rect track = bar.track;
    Rect thumb = bar.thumb;
    int const dx = round_px(context.dx);
    int const dy = round_px(context.dy);
    track.x += dx;
    track.y += dy;
    thumb.x += dx;
    thumb.y += dy;
    context.target.fill_rect(track, bar_track);
    int const radius = std::min(4, std::min(thumb.width, thumb.height) / 2);
    context.target.fill_round_rect(thumb, radius, bar_thumb);
}

void paint_scrollbars(Context& context, Fragment const& box)
{
    // No offsets means no shell behind this render: nothing has been
    // scrolled and nothing can be, so there is no bar to draw. A single
    // picture of a page shows the page, not the chrome around it.
    if (!context.scrolls)
        return;
    // A box whose contents the host shows apart has its bars drawn by the
    // host too, over the contents and where the host has scrolled them to.
    if (context.apart != nullptr && context.apart->scrollers != nullptr && context.apart->scrollers->contains(&box))
        return;
    layout::ScrollOffset const offset = layout::scroll_of(box, context.scrolls);
    if (std::optional<ScrollbarGeometry> const bar = vertical_bar(box, offset))
        paint_bar(context, *bar);
    if (std::optional<ScrollbarGeometry> const bar = horizontal_bar(box, offset))
        paint_bar(context, *bar);
}

// A positioned box a stacking context paints, with the clip the ancestors
// that contain it impose: every overflow-clipping ancestor for a box in
// flow (relative, sticky); only the positioned ones — its containing
// blocks — for an absolutely or fixed positioned box.
struct Layer {
    Fragment const* box = nullptr;
    std::optional<Rect> clip;
    // The curves of the clipping ancestors that round their corners,
    // outermost first: a layer is faded along them as the flow is.
    std::vector<RoundedRect> rounds;
};

// The rounded clips a box adds for what it holds: the ancestors' and, when
// the box clips its overflow along curved corners, its own padding box.
std::vector<RoundedRect> rounds_within(Context const& context, Fragment const& fragment,
    std::vector<RoundedRect> const& current)
{
    if (!clips_corners(fragment) || !fragment.style->rounded())
        return current;
    RoundedRect const curve = clip_curve(context, fragment);
    if (curve.is_rectangular())
        return current;
    std::vector<RoundedRect> rounds = current;
    rounds.push_back(curve);
    return rounds;
}

// --- Tree order among a context's layers ---------------------------------------------
//
// CSS 2.1 Appendix E paints the positioned descendants of a stacking
// context in tree order within a z-index level. The fragments mostly are in
// that order, but a box out of the flow is kept under its containing block
// after everything that block holds in the flow, wherever in the tree its
// element stands: a backdrop written first and laid over its parent would
// be painted over the positioned content written after it.

// An element's ancestors in the flat tree, the root first, itself last.
std::vector<dom::Node const*> tree_path(dom::Element const& element)
{
    std::vector<dom::Node const*> path;
    for (dom::Node const* node = &element; node; node = dom::flat_parent(*node))
        path.push_back(node);
    std::reverse(path.begin(), path.end());
    return path;
}

// Each node of a document's flat tree by its place in tree order, kept on
// this thread until the flat tree changes (Document::flat_tree_version):
// what orders the layers without walking up from each one every paint.
struct FlatTreeOrder {
    std::uint64_t version = ~std::uint64_t { 0 };
    std::unordered_map<dom::Node const*, std::uint32_t> index;
};
// By document serial: a page and its frames each keep theirs.
thread_local std::unordered_map<std::uint64_t, FlatTreeOrder> g_flat_tree_orders;

std::optional<std::uint32_t> flat_tree_index(dom::Element const& element)
{
    dom::Document const& document = element.document();
    if (g_flat_tree_orders.size() > 16 && !g_flat_tree_orders.contains(document.serial()))
        g_flat_tree_orders.clear();
    FlatTreeOrder& order = g_flat_tree_orders[document.serial()];
    if (order.version != document.flat_tree_version()) {
        order.version = document.flat_tree_version();
        order.index.clear();
        std::uint32_t next = 0;
        std::vector<dom::Node const*> stack { &document };
        while (!stack.empty()) {
            dom::Node const* node = stack.back();
            stack.pop_back();
            if (node->is_element())
                order.index.emplace(node, next++);
            std::vector<dom::Node const*> children;
            for (dom::Node const* child : dom::flat_children(*node))
                children.push_back(child);
            for (auto it = children.rbegin(); it != children.rend(); ++it)
                stack.push_back(*it);
        }
    }
    auto const found = order.index.find(&element);
    if (found == order.index.end())
        return std::nullopt;
    return found->second;
}

// Whether the element `a` leads to comes after the one `b` leads to in tree
// order: inside it, or in a later branch of the ancestor they share.
bool follows_in_tree(std::vector<dom::Node const*> const& a, std::vector<dom::Node const*> const& b)
{
    std::size_t shared = 0;
    while (shared < a.size() && shared < b.size() && a[shared] == b[shared])
        ++shared;
    if (shared == a.size() || shared == 0)
        return false; // the same element, an ancestor of the other, or another tree
    if (shared == b.size())
        return true;
    for (dom::Node const* child : dom::flat_children(*a[shared - 1])) {
        if (child == b[shared])
            return true;
        if (child == a[shared])
            return false;
    }
    return false;
}

// Puts each layer that is out of the flow back where its element stands in
// the tree: before the first layer in the flow whose element follows its
// own. The layers in the flow are in the order layout gave them, which is
// tree order as `order` changes it among flex and grid items, and keep it;
// so do the layers out of the flow among themselves, placed in that order
// too. Both the painter and the hit test read the layers through this, so
// what is on top is what answers the pointer.
template <typename Layers>
void put_in_tree_order(Layers& layers)
{
    using Entry = typename Layers::value_type;
    auto const hoisted = [](Entry const& layer) { return layer.box->out_of_flow && layer.box->element != nullptr; };
    if (layers.size() < 2 || std::none_of(layers.begin(), layers.end(), hoisted))
        return;
    struct Placed {
        Entry layer;
        std::vector<dom::Node const*> path;
        std::optional<std::uint32_t> index; // in the flat tree's order, when known
        bool hoisted = false;
    };
    std::vector<Placed> kept;
    std::vector<Placed> moved;
    for (Entry& layer : layers) {
        bool const out = hoisted(layer);
        std::optional<std::uint32_t> const index = layer.box->element ? flat_tree_index(*layer.box->element) : std::nullopt;
        // The path up is walked only for an element the order does not hold.
        std::vector<dom::Node const*> path = layer.box->element && !index ? tree_path(*layer.box->element)
                                                                          : std::vector<dom::Node const*> {};
        (out ? moved : kept).push_back(Placed { std::move(layer), std::move(path), index, out });
    }
    // `a` after `b` in tree order: a later index (a node inside another
    // comes after it), or by their paths up where either has no index.
    auto const follows = [](Placed const& a, Placed const& b) {
        if (a.index && b.index)
            return *a.index > *b.index;
        std::vector<dom::Node const*> const a_path = !a.path.empty() || !a.layer.box->element ? a.path : tree_path(*a.layer.box->element);
        std::vector<dom::Node const*> const b_path = !b.path.empty() || !b.layer.box->element ? b.path : tree_path(*b.layer.box->element);
        return !a_path.empty() && !b_path.empty() && follows_in_tree(a_path, b_path);
    };
    for (Placed& placed : moved) {
        auto at = kept.begin();
        while (at != kept.end() && (at->hoisted || !at->layer.box->element || !follows(*at, placed)))
            ++at;
        kept.insert(at, std::move(placed));
    }
    layers.clear();
    for (Placed& placed : kept)
        layers.push_back(std::move(placed.layer));
}

// The layers a stacking context paints: every positioned descendant, and
// every descendant that is a stacking context for another reason, reached
// without crossing another stacking context (a positioned box with
// z-index auto is walked through — its positioned descendants are the
// parent context's, per CSS 2.1 Appendix E).
struct Clips {
    std::optional<Rect> rect;
    std::vector<RoundedRect> rounds;
};

// clip (CSS 2.1 §11.1.2): the rectangle an absolutely or fixed positioned
// box cuts itself and all it holds to, in the target's pixels — each side
// an offset from its border box's top or left edge, `auto` that edge
// itself; a rectangle turned inside out holds nothing. None without one.
std::optional<Rect> clip_rect_of(Context const& context, Fragment const& fragment)
{
    if (fragment.cut_bottom)
        return cut_rect_of(context, fragment);
    if (!fragment.style || !fragment.style->clip || !fragment.out_of_flow)
        return std::nullopt;
    ComputedStyle::ClipRect const& clip = *fragment.style->clip;
    float const x = fragment.x + context.dx;
    float const y = fragment.y + context.dy;
    float const left = x + clip.left.value_or(0.0f);
    float const right = x + clip.right.value_or(fragment.width);
    float const top = y + clip.top.value_or(0.0f);
    float const bottom = y + clip.bottom.value_or(fragment.height);
    return snap(left, top, std::max(0.0f, right - left), std::max(0.0f, bottom - top));
}

// A clip narrowed by another, either of which may be none.
std::optional<Rect> narrowed(std::optional<Rect> const& clip, std::optional<Rect> const& by)
{
    if (!by)
        return clip;
    return clip ? intersect(*clip, *by) : *by;
}

void collect_positioned(Context const& context, Fragment const& fragment, Clips const& in_flow,
    Clips const& out_of_flow, std::vector<Layer>& out, std::vector<Layer>& bars)
{
    // What is inside a box whose contents the host shows apart is no part
    // of this painting, the positioned boxes in it included.
    if (context.apart != nullptr && context.apart->scrollers != nullptr && context.apart->scrollers->contains(&fragment))
        return;
    for (Fragment const& child : fragment.children) {
        if (child.anchor_hidden)
            continue; // nor the positioned boxes in it
        std::optional<Rect> const own_clip = clip_rect_of(context, child);
        // A block that ends its lines in an ellipsis is read here, before
        // anything of the context is painted: what it hides may paint at
        // any of the context's steps. A stacking context reads its own.
        if (child.elision && !child.stacking_context)
            plan_elision(context, child);
        if (paints_as_layer(child)) {
            if (child.fixed) {
                out.push_back(Layer { &child, narrowed(context.page_clip, own_clip), {} });
            } else {
                Clips const& clips = child.out_of_flow ? out_of_flow : in_flow;
                out.push_back(Layer { &child, narrowed(clips.rect, own_clip), clips.rounds });
            }
        }
        if (child.stacking_context)
            continue;
        // What cuts the child itself cuts what it holds: a box placed against
        // it is not let out of a clip that it is in, nor is a box in its flow
        // held by a clip that it is out of.
        Clips const page { context.page_clip, {} };
        Clips const& around = child.fixed ? page : child.out_of_flow ? out_of_flow : in_flow;
        Clips const inner { narrowed(clip_within(context, child, around.rect), own_clip),
            rounds_within(context, child, around.rounds) };
        // A scroll container's bars are drawn over everything it holds,
        // and a positioned descendant of it paints at this context's level
        // rather than inside it, so the bars are gathered here and drawn
        // after the whole context.
        if (context.scrolls && child.style && child.style->overflow_applies
            && (css::scrolls(child.style->overflow_x) || css::scrolls(child.style->overflow_y)))
            bars.push_back(Layer { &child, in_flow.rect, in_flow.rounds });
        Clips const inner_out_of_flow = child.positioned ? inner : out_of_flow;
        collect_positioned(context, child, inner, inner_out_of_flow, out, bars);
    }
}

// CSS 2.1 Appendix E, the reader-web subset: the context's own flow first,
// then its positioned descendants by z-index — negative ones under the
// flow — in tree order within a level; a descendant that is itself a
// stacking context paints as one unit, one with z-index auto as its flow
// alone (its positioned descendants are already in this list).
void paint_opaque_context(Context& context, Fragment const& root, bool is_canvas_background_owner)
{
    // The root's overflow clips everything inside it that it contains: its
    // flow, and the positioned descendants whose containing block it is.
    std::optional<Rect> const outer = context.target.clip();
    std::size_t const outer_rounds = context.target.round_clip_depth();
    Clips const outside { outer, {} };
    Clips const inside { clip_within(context, root, outer), rounds_within(context, root, {}) };
    std::vector<Layer> positioned;
    std::vector<Layer> bars;
    if (context.scrolls && root.style && root.style->overflow_applies
        && (css::scrolls(root.style->overflow_x) || css::scrolls(root.style->overflow_y)))
        bars.push_back(Layer { &root, inside.rect, inside.rounds });
    plan_elision(context, root);
    collect_positioned(context, root, inside, root.positioned ? inside : outside, positioned, bars);
    put_in_tree_order(positioned);
    std::stable_sort(positioned.begin(), positioned.end(),
        [](Layer const& a, Layer const& b) { return a.box->z_index < b.box->z_index; });
    auto const paint_one = [&](Layer const& layer) {
        if (elided(context, *layer.box))
            return;
        context.target.set_clip(layer.clip);
        for (RoundedRect const& round : layer.rounds)
            context.target.push_round_clip(round);
        if (layer.box->stacking_context)
            paint_stacking_context(context, *layer.box, false);
        else
            paint_flow(context, *layer.box, false);
        context.target.truncate_round_clips(outer_rounds);
        context.target.set_clip(outer);
    };
    // The page's fixed boxes over the flow, painted apart from the rest of
    // the page or alone.
    bool const split = context.fixed_boxes != FixedBoxes::All && &root == context.page_root;
    auto const apart = [&context](Layer const& layer) {
        return (layer.box->fixed || (context.sticky_apart != nullptr && context.sticky_apart->contains(layer.box))) && layer.box->z_index >= 0;
    };
    if (split && context.fixed_boxes == FixedBoxes::Only) {
        for (Layer const& layer : positioned) {
            if (apart(layer))
                paint_one(layer);
        }
        return;
    }
    // The root's own box comes before its negative descendants, which come
    // before the rest of its flow; the positioned ones over it all.
    paint_box(context, root, is_canvas_background_owner);
    for (Layer const& layer : positioned) {
        if (layer.box->z_index < 0)
            paint_one(layer);
    }
    paint_contents(context, root);
    for (Layer const& layer : positioned) {
        if (layer.box->z_index >= 0 && !(split && apart(layer)))
            paint_one(layer);
    }
    // The outlines, last of all (CSS 2.1 Appendix E, step 10).
    context.target.set_clip(inside.rect);
    paint_outline(context, root);
    paint_outlines(context, root);
    context.target.set_clip(outer);
    // A scroll container's bars are drawn over everything it holds, and a
    // positioned descendant of it paints at this level, so they come after
    // the whole context (css-overflow-3 §3.2).
    for (Layer const& bar : bars) {
        context.target.set_clip(bar.clip);
        paint_scrollbars(context, *bar.box);
    }
    context.target.set_clip(outer);
}

// Where a subtree could put ink, in page coordinates: the union of every
// box in it with every run's line, generously. It is only used to size the
// buffer a group at less than full opacity is painted into, so being too
// large costs memory and being too small would lose ink — the run's box is
// therefore taken as a whole em above and below its baseline, which covers
// its decorations and the way a synthesized italic leans.
//
// A box drawn through a transform puts its ink where the transform takes
// it; `through_own` false asks for the box's ink in its own plane, as it
// was laid out, which is what the picture drawn through the transform is
// sized by.
void ink_bounds(Fragment const& box, float& left, float& top, float& right, float& bottom, bool through_own = true)
{
    if (box.transform && through_own) {
        float own_left = std::numeric_limits<float>::max();
        float own_top = own_left;
        float own_right = std::numeric_limits<float>::lowest();
        float own_bottom = own_right;
        ink_bounds(box, own_left, own_top, own_right, own_bottom, false);
        double to_left = 0;
        double to_top = 0;
        double to_right = 0;
        double to_bottom = 0;
        if (box.transform->about(static_cast<double>(box.x), static_cast<double>(box.y))
                .map_rect(static_cast<double>(own_left), static_cast<double>(own_top), static_cast<double>(own_right - own_left),
                    static_cast<double>(own_bottom - own_top), to_left, to_top, to_right, to_bottom)) {
            left = std::min(left, static_cast<float>(to_left) - 1);
            top = std::min(top, static_cast<float>(to_top) - 1);
            right = std::max(right, static_cast<float>(to_right) + 1);
            bottom = std::max(bottom, static_cast<float>(to_bottom) + 1);
        }
        return;
    }
    // What the box draws beyond its border box: its outline, and the
    // shadows it casts outwards.
    float out_left = 0;
    float out_top = 0;
    float out_right = 0;
    float out_bottom = 0;
    if (box.style) {
        ComputedStyle const& style = *box.style;
        if (style.outline.style != css::BorderStyle::None) {
            float const reach = std::max(0.0f, style.outline.width + std::max(0.0f, style.outline.offset)) + 1;
            out_left = out_top = out_right = out_bottom = reach;
        }
        // The focus ring: three CSS px at any scale up to four, generously.
        if (style.outline.automatic) {
            float const reach = std::max(0.0f, style.outline.offset) + 13;
            out_left = out_top = out_right = out_bottom = std::max(out_left, reach);
        }
        if (style.box_shadow) {
            for (css::Shadow const& shadow : *style.box_shadow) {
                if (shadow.inset)
                    continue;
                float const spread = std::max(0.0f, shadow.spread) + std::max(0.0f, shadow.blur) * 1.5f + 1;
                out_left = std::max(out_left, spread - shadow.x);
                out_right = std::max(out_right, spread + shadow.x);
                out_top = std::max(out_top, spread - shadow.y);
                out_bottom = std::max(out_bottom, spread + shadow.y);
            }
        }
    }
    left = std::min(left, box.x - out_left);
    top = std::min(top, box.y - out_top);
    right = std::max(right, box.x + box.width + out_right);
    bottom = std::max(bottom, box.y + box.height + out_bottom);
    for (TextRun const& run : box.runs) {
        float const em = run.style ? run.style->font_size : 0.0f;
        float x0 = css::is_vertical(run.mode) ? run.baseline_y - em : run.x;
        float y0 = css::is_vertical(run.mode) ? run.x : run.baseline_y - em;
        float x1 = css::is_vertical(run.mode) ? run.baseline_y + em : run.x + run.width;
        float y1 = css::is_vertical(run.mode) ? run.x + run.width : run.baseline_y + em;
        if (run.style && run.style->text_shadow) {
            float cast_left = 0;
            float cast_top = 0;
            float cast_right = 0;
            float cast_bottom = 0;
            for (css::Shadow const& shadow : *run.style->text_shadow) {
                float const blur = std::max(0.0f, shadow.blur) * 1.5f + 1;
                cast_left = std::max(cast_left, blur - shadow.x);
                cast_right = std::max(cast_right, blur + shadow.x);
                cast_top = std::max(cast_top, blur - shadow.y);
                cast_bottom = std::max(cast_bottom, blur + shadow.y);
            }
            x0 -= cast_left;
            y0 -= cast_top;
            x1 += cast_right;
            y1 += cast_bottom;
        }
        left = std::min(left, x0);
        top = std::min(top, y0);
        right = std::max(right, x1);
        bottom = std::max(bottom, y1);
    }
    for (Fragment const& child : box.children)
        ink_bounds(child, left, top, right, bottom);
}

// css-color-4 §12: a box whose opacity is below one is composited as a
// group — everything inside it paints at full strength against each other
// first, and the whole is then laid over the page at that alpha. Painting
// it straight onto the page would fade each piece separately, so where two
// of them overlap the one underneath would show through the one above.
//
// The group is painted onto a copy of the backdrop it stands on and moved
// back over it by its alpha, which for content that composites only
// source-over is exactly the group's colour there — the arithmetic is in
// `Bitmap::blend_over`. It costs one buffer the size of the group's ink,
// held to whatever clip is already in force.
// The box a clip path is sized against (css-masking-1 §5.1): the border
// box unless it names another, moved by (dx, dy).
ShapeBox clip_box_of(Fragment const& fragment, float dx, float dy)
{
    ComputedStyle const& style = *fragment.style;
    ShapeBox box { fragment.x + dx, fragment.y + dy, fragment.width, fragment.height };
    auto const inset = [&](float left, float top, float right, float bottom) {
        box.x += left;
        box.y += top;
        box.width = std::max(0.0f, box.width - left - right);
        box.height = std::max(0.0f, box.height - top - bottom);
    };
    float const base = fragment.width;
    using Box = css::ClipPath::Box;
    Box const named = style.clip_path ? style.clip_path->box : Box::Border;
    if (named == Box::Padding || named == Box::Content)
        inset(style.border_left.width, style.border_top.width, style.border_right.width, style.border_bottom.width);
    if (named == Box::Content)
        inset(resolve_length(style.padding_left, base), resolve_length(style.padding_top, base),
            resolve_length(style.padding_right, base), resolve_length(style.padding_bottom, base));
    if (named == Box::Margin) {
        float const left = resolve_length(style.margin_left, base);
        float const top = resolve_length(style.margin_top, base);
        box.x -= left;
        box.y -= top;
        box.width += left + resolve_length(style.margin_right, base);
        box.height += top + resolve_length(style.margin_bottom, base);
    }
    return box;
}

Rect grown(Rect const& rect, Reach const& by)
{
    return Rect { rect.x - by.left, rect.y - by.top, rect.width + by.left + by.right, rect.height + by.top + by.bottom };
}

// How far beyond an area its filters' result there is made from. A blur
// reads as far on every side as it spreads ink. A drop shadow is the
// picture moved and then blurred: it reads its blur's reach on every side
// of the area, where the moved picture is blurred, and of where the shadow
// comes from (up and to the left of it for one cast down and to the right).
Reach read_by(css::FilterList const& filters)
{
    Reach read;
    for (css::FilterFunction const& function : filters) {
        bool const shadow = function.kind == css::FilterFunction::Kind::DropShadow;
        if (function.kind != css::FilterFunction::Kind::Blur && !shadow)
            continue;
        int const by = function.amount <= 0 ? 0 : static_cast<int>(std::ceil(static_cast<double>(function.amount) * 3.0));
        int const dx = shadow ? static_cast<int>(std::lround(static_cast<double>(function.x))) : 0;
        int const dy = shadow ? static_cast<int>(std::lround(static_cast<double>(function.y))) : 0;
        read.left += by + std::max(0, dx);
        read.top += by + std::max(0, dy);
        read.right += by + std::max(0, -dx);
        read.bottom += by + std::max(0, -dy);
    }
    return read;
}

// The box a mask layer names (css-masking-1 §6.4), in the context's
// coordinates. A box that is not SVG takes its content box for fill-box
// and its border box for stroke-box and view-box.
Area mask_box_of(Context const& context, Fragment const& fragment, css::MaskBox box)
{
    using css::MaskBox;
    switch (box) {
    case MaskBox::PaddingBox: return box_of(context, fragment, css::BackgroundBox::PaddingBox);
    case MaskBox::ContentBox:
    case MaskBox::FillBox: return box_of(context, fragment, css::BackgroundBox::ContentBox);
    case MaskBox::MarginBox: {
        ComputedStyle const& style = *fragment.style;
        float const base = fragment.width;
        Area area = box_of(context, fragment, css::BackgroundBox::BorderBox);
        float const left = resolve_length(style.margin_left, base);
        float const top = resolve_length(style.margin_top, base);
        area.x -= left;
        area.y -= top;
        area.width = std::max(0.0f, area.width + left + resolve_length(style.margin_right, base));
        area.height = std::max(0.0f, area.height + top + resolve_length(style.margin_bottom, base));
        return area;
    }
    case MaskBox::BorderBox:
    case MaskBox::StrokeBox:
    case MaskBox::ViewBox:
    case MaskBox::NoClip: break;
    }
    return box_of(context, fragment, css::BackgroundBox::BorderBox);
}

// How much of each pixel of `area` (target pixels, row-major) a masked
// box lets show, from 0 to 1 (css-masking-1 §6): every layer laid out as a
// background layer is, on a transparent picture of its own, read by its
// alpha or its luminance, and joined to the layers below it by its
// operator, the last layer first. A picture that did not load is a
// transparent layer, as `none` is; a reference to an SVG mask element,
// which nothing here draws yet, lets everything show.
//
// Recorded, each layer is a group after the masked group's content: the
// picture it is read from is drawn on the layer's own plane.
void record_mask_layers(Context const& context, Fragment const& root, Rect const& area)
{
    css::Masks const& masks = *root.style->mask;
    auto const pick = [](auto const& list, std::size_t i, auto fallback) {
        return list.empty() ? fallback : list[i % list.size()];
    };
    for (std::size_t n = masks.images.size(); n-- > 0;) {
        css::BackgroundImage const& image = masks.images[n];
        css::MaskMode const mode = pick(masks.modes, n, css::MaskMode::MatchSource);
        DisplayList::Group layer;
        layer.area = area;
        layer.luminance = mode == css::MaskMode::Luminance;
        layer.op = pick(masks.composites, n, css::MaskComposite::Add);
        layer.bottom = n + 1 == masks.images.size();
        std::shared_ptr<Bitmap const> bitmap;
        if (image.url.starts_with('#')) {
            layer.fill = DisplayList::Group::Fill::Everything;
        } else {
            layer.fill = DisplayList::Group::Fill::Nothing;
            if (!image.url.empty() && context.backgrounds) {
                auto const it = context.backgrounds->find(image.url);
                if (it != context.backgrounds->end())
                    bitmap = root.style->image_orientation_none ? as_stored(it->second) : it->second;
            }
        }
        if (layer.fill == DisplayList::Group::Fill::Everything || (!bitmap && !image.gradient)) {
            context.target.begin_group(DisplayList::Kind::MaskLayer, std::move(layer));
            context.target.end_group();
            continue;
        }
        // The plane is the group's own size, so where its layer is placed
        // can be worked before it is opened.
        Context inside { context.target, context.dx - static_cast<float>(area.x),
            context.dy - static_cast<float>(area.y), context.backgrounds, context.canvas_owner, context.scrolls };
        inside.device_scale = context.device_scale;
        css::MaskBox const origin = pick(masks.origins, n, css::MaskBox::BorderBox);
        css::MaskBox const clip = pick(masks.clips, n, css::MaskBox::BorderBox);
        Area const placed = mask_box_of(inside, root, origin);
        Area const painting = clip == css::MaskBox::NoClip
            ? Area { 0, 0, static_cast<float>(area.width), static_cast<float>(area.height) }
            : mask_box_of(inside, root, clip);
        Rect const clip_rect = intersect(snap(painting.x, painting.y, painting.width, painting.height),
            Rect { 0, 0, area.width, area.height });
        if (clip_rect.is_empty()) {
            context.target.begin_group(DisplayList::Kind::MaskLayer, std::move(layer));
            context.target.end_group();
            continue;
        }
        layer.fill = DisplayList::Group::Fill::Picture;
        context.target.begin_group(DisplayList::Kind::MaskLayer, std::move(layer));
        context.target.set_clip(clip_rect);
        paint_image_layer(inside, image, bitmap, pick(masks.repeats, n, css::BackgroundRepeatPair {}),
            pick(masks.positions, n, css::BackgroundPosition {}), pick(masks.sizes, n, css::BackgroundSize {}),
            placed, painting, clip_rect);
        context.target.set_clip(std::nullopt);
        context.target.end_group();
    }
}

struct Plane;
std::size_t play_one(DisplayList const& list, std::size_t at, Plane& plane);
void play_range(DisplayList const& list, std::size_t from, std::size_t to, Plane& plane);
void play_onto(DisplayList const& list, std::size_t from, std::size_t to, Bitmap& target);

// The mask the layers recorded in [from, to) make over a plane of the
// area's size.
std::vector<float> mask_coverage(DisplayList const& list, std::size_t from, std::size_t to, Rect const& area)
{
    std::size_t const count = static_cast<std::size_t>(area.width) * static_cast<std::size_t>(area.height);
    std::vector<float> result(count, 0.0f);
    std::vector<float> layer(count);
    for (std::size_t at = from; at < to; at = list.groups[list.items[at].data].end + 1) {
        DisplayList::Group const& group = list.groups[list.items[at].data];
        if (group.fill == DisplayList::Group::Fill::Everything) {
            std::fill(layer.begin(), layer.end(), 1.0f);
        } else {
            std::fill(layer.begin(), layer.end(), 0.0f);
            if (group.fill == DisplayList::Group::Fill::Picture) {
                Bitmap picture(area.width, area.height, Color::rgba(0, 0, 0, 0));
                play_onto(list, at + 1, group.end, picture);
                {
                    picture.set_clip(std::nullopt);
                    bool const luminance = group.luminance;
                    for (int y = 0; y < area.height; ++y) {
                        for (int x = 0; x < area.width; ++x) {
                            Color const pixel = picture.pixel(x, y);
                            float value = static_cast<float>(pixel.a) / 255.0f;
                            if (luminance)
                                value *= (0.2126f * pixel.r + 0.7152f * pixel.g + 0.0722f * pixel.b) / 255.0f;
                            layer[static_cast<std::size_t>(y) * static_cast<std::size_t>(area.width)
                                + static_cast<std::size_t>(x)]
                                = value;
                        }
                    }
                }
            }
        }
        if (group.bottom) {
            // The bottom layer has nothing below it to join.
            result.swap(layer);
            layer.assign(count, 0.0f);
            continue;
        }
        using Op = css::MaskComposite;
        Op const op = group.op;
        for (std::size_t i = 0; i < count; ++i) {
            float const s = layer[i];
            float const d = result[i];
            float out = 0;
            switch (op) {
            case Op::Add:
            case Op::DestinationOver: out = s + d * (1 - s); break;
            case Op::Subtract: out = s * (1 - d); break;
            case Op::Intersect:
            case Op::DestinationIn: out = s * d; break;
            case Op::Exclude: out = s * (1 - d) + d * (1 - s); break;
            case Op::Clear: out = 0; break;
            case Op::Copy:
            case Op::DestinationAtop: out = s; break;
            case Op::SourceAtop: out = d; break;
            case Op::DestinationOut: out = d * (1 - s); break;
            case Op::PlusLighter: out = std::min(1.0f, s + d); break;
            }
            result[i] = out;
        }
    }
    return result;
}

// backdrop-filter (filter-effects-2 §2): what is already painted behind
// the box, within its border box and its corners, passed through the list
// before anything of the box itself is painted over it. A blur reads from
// beyond the box, as far as the picture reaches.
void filter_backdrop(Context& context, Fragment const& root)
{
    css::FilterList const& filters = *root.style->backdrop_filter;
    RoundedRect const shape = rounded_box(context, root);
    Rect const whole { 0, 0, context.target.width(), context.target.height() };
    Rect area = intersect(shape.bounds(), whole);
    if (std::optional<Rect> const held = context.target.clip())
        area = intersect(area, *held);
    if (area.is_empty())
        return;
    Rect const read = intersect(grown(area, read_by(filters)), whole);
    context.target.backdrop_filter(DisplayList::Backdrop { shape, area, read, root.style->backdrop_filter, root.style->color });
}

// A backdrop filter, drawn.
void play_backdrop_filter(Bitmap& target, DisplayList::Backdrop const& backdrop, int left = 0, int top = 0)
{
    RoundedRect const& shape = backdrop.shape;
    Rect const& area = backdrop.area;
    Rect const& read = backdrop.read;
    Bitmap behind(read.width, read.height);
    behind.blit(target, -(read.x - left), -(read.y - top));
    EffectLayer layer = layer_of(behind);
    apply_filters(layer, *backdrop.filters, backdrop.current);
    Bitmap const filtered = bitmap_of(layer);
    for (int y = area.y; y < area.bottom(); ++y) {
        for (int x = area.x; x < area.right(); ++x) {
            std::uint8_t const covered = shape.coverage(x, y);
            if (covered == 0)
                continue;
            Color color = filtered.pixel(x - read.x, y - read.y);
            color.a = static_cast<std::uint8_t>(static_cast<int>(color.a) * covered / 255);
            target.blend_pixel(x - left, y - top, color);
        }
    }
}

// The most pixels a filtered or transformed box is recorded whole in
// (Recorder::keep_groups_whole), its plane's included; a larger one is cut
// to what the picture shows of it.
constexpr long long largest_whole_group = 2'000'000;

// A box with a filter, a clip path or a mask (filter-effects-1 §4,
// css-masking-1 §5, §6): everything in it is painted as one picture with
// transparency of its own, which then goes through the filters, is cut to
// the shape, is masked, takes the
// box's opacity and is laid over the page. The picture is read back from
// two paintings of the group, over black and over white (`layer_from`).
void paint_through_effects(Context& context, Fragment const& root, bool is_canvas_background_owner, float alpha)
{
    ComputedStyle const& style = *root.style;
    if (style.backdrop_filter)
        filter_backdrop(context, root);
    bool const isolates = context.blends && holds_blend(root);
    if (!style.filter && !style.clip_path && !style.masked() && style.mix_blend == css::BlendMode::Normal && !isolates) {
        // Only the backdrop was filtered: the box itself paints as ever.
        if (alpha >= 1) {
            paint_opaque_context(context, root, is_canvas_background_owner);
            return;
        }
    }
    float left = std::numeric_limits<float>::max();
    float top = left;
    float right = std::numeric_limits<float>::lowest();
    float bottom = right;
    ink_bounds(root, left, top, right, bottom, false);
    Reach const reach = style.filter ? reach_of(*style.filter) : Reach {};
    Rect const ink = snap(left + context.dx, top + context.dy, right - left, bottom - top);
    Rect const whole { 0, 0, context.target.width(), context.target.height() };
    // What of the result can show, and what of the group has to be painted
    // to make it: a filter that reaches out draws from as far beyond.
    Rect shown = intersect(grown(ink, reach), whole);
    if (std::optional<Rect> const held = context.target.clip())
        shown = intersect(shown, *held);
    if (shown.is_empty())
        return;
    if (context.target.groups_whole()) {
        // All of it that its clip lets show, wherever the picture ends, when
        // that is not too large (Recorder::keep_groups_whole).
        Rect all = grown(ink, reach);
        if (std::optional<Rect> const held = context.target.clip())
            all = intersect(all, *held);
        if (static_cast<long long>(all.width) * all.height <= largest_whole_group)
            shown = all;
    }
    Rect const area = intersect(grown(shown, style.filter ? read_by(*style.filter) : Reach {}), grown(ink, reach));
    if (area.is_empty() || static_cast<long long>(area.width) * area.height > 64LL * 1024 * 1024)
        return;
    DisplayList::Group recorded;
    recorded.area = area;
    recorded.transparent = context.blends;
    recorded.filter = style.filter;
    recorded.current = style.color;
    if (style.clip_path) {
        recorded.clipped = true;
        recorded.outline = clip_outline(*style.clip_path, clip_box_of(root, context.dx, context.dy), recorded.even_odd);
    }
    recorded.masked = style.masked();
    recorded.alpha = alpha;
    recorded.blend = style.mix_blend;
    context.target.begin_group(DisplayList::Kind::Effects, std::move(recorded));
    {
        Context inside { context.target, context.dx - static_cast<float>(area.x), context.dy - static_cast<float>(area.y),
            context.backgrounds, context.canvas_owner, context.scrolls };
        inside.device_scale = context.device_scale;
        inside.pictures = context.pictures;
        inside.shown_apart = context.shown_apart;
        inside.origin_x = context.origin_x + area.x;
        inside.origin_y = context.origin_y + area.y;
        inside.elisions = context.elisions;
        inside.blends = context.blends;
        paint_opaque_context(inside, root, is_canvas_background_owner);
    }
    context.target.end_content();
    if (style.masked())
        record_mask_layers(context, root, area);
    context.target.end_group();
}

// The group painted over a backdrop: its items, on a plane of its own.
Bitmap group_over(DisplayList const& list, std::size_t opened_by, Color backdrop)
{
    DisplayList::Group const& group = list.groups[list.items[opened_by].data];
    Bitmap plane(group.area.width, group.area.height, backdrop);
    play_onto(list, opened_by + 1, group.content_end, plane);
    return plane;
}

// The group as a picture with transparency of its own: painted once on
// nothing, or read back from two paintings, over black and over white.
EffectLayer group_layer(DisplayList const& list, std::size_t opened_by)
{
    if (list.groups[list.items[opened_by].data].transparent)
        return layer_of(group_over(list, opened_by, Color::rgba(0, 0, 0, 0)));
    Bitmap const over_black = group_over(list, opened_by, Color::rgb(0, 0, 0));
    Bitmap const over_white = group_over(list, opened_by, Color::rgb(255, 255, 255));
    return layer_from(over_black, over_white);
}

// A group through its effects, drawn: the picture filtered, cut, masked,
// faded, and laid over the target by its blend mode.
// (`left`, `top`, here and in the groups below: where the target's corner
// stands in the plane the group was recorded on, for play_item.)
void play_effects(Bitmap& target, DisplayList const& list, std::size_t opened_by, int left = 0, int top = 0)
{
    DisplayList::Group const& group = list.groups[list.items[opened_by].data];
    Rect const& area = group.area;
    float const alpha = group.alpha;
    EffectLayer layer = group_layer(list, opened_by);
    if (group.filter)
        apply_filters(layer, *group.filter, group.current);
    if (group.clipped)
        cut_to(layer, group.outline, group.even_odd, area.x, area.y);
    if (group.masked) {
        std::vector<float> const coverage = mask_coverage(list, group.content_end, group.end, area);
        for (std::vector<float>* const plane : { &layer.red, &layer.green, &layer.blue, &layer.alpha }) {
            for (std::size_t i = 0; i < plane->size() && i < coverage.size(); ++i)
                (*plane)[i] *= coverage[i];
        }
    }
    if (alpha < 1) {
        for (std::vector<float>* const plane : { &layer.red, &layer.green, &layer.blue, &layer.alpha }) {
            for (float& value : *plane)
                value *= alpha;
        }
    }
    draw_blended(target, bitmap_of(layer), area.x - left, area.y - top, group.blend);
}

// Whether a transformed box keeps its children's depth and is nothing but
// their holder: no paint of its own, and every child a transformed box.
bool only_holds_depth(Fragment const& root)
{
    css::ComputedStyle const* const s = root.style;
    if (!s || !root.transform || !s->transforms || !s->transforms->preserve_3d || s->paints_through_effects() || s->opacity < 1 || s->isolate
        || (s->overflow_applies && s->overflow != css::Overflow::Visible) || root.children.empty() || !root.runs.empty()
        || root.image || root.control || root.background || root.background_style || !root.column_rules.empty() || !root.skipped.empty()
        || s->background_color.a != 0 || s->background_images || s->border_image || s->box_shadow || (s->outline.width > 0 && s->outline.style != css::BorderStyle::None)
        || s->border_top.width > 0 || s->border_right.width > 0 || s->border_bottom.width > 0 || s->border_left.width > 0)
        return false;
    return std::all_of(root.children.begin(), root.children.end(), [&](Fragment const& child) {
        return child.element && child.style && child.transform && child.style->transformed() && !child.style->z_index
            && !child.style->paints_through_effects() && child.element->parent() == root.element;
    });
}

// A box with a transform that does more than move it (css-transforms-1
// §3): it and everything in it are painted flat, as one picture with
// transparency of its own, in the plane the box was laid out in, and the
// picture goes onto the page through the transform. Each pixel of the page
// it reaches takes the picture's color at the place the transform's
// inverse says the pixel came from, weighed between the four pixels of the
// picture around that place — which is what softens a turned box's edges
// too. A picture drawn at less than half its size along an axis is halved
// along it first, as often as that takes, so that every pixel of it has
// its say.
// (`around`: the transform of a box whose plane this one does not share.)
void paint_transformed(Context& context, Fragment const& root, bool is_canvas_background_owner, css::PlaneTransform const* around = nullptr)
{
    // Boxes in a space of their own (transform-style: preserve-3d), when
    // what holds them there shows nothing itself: each goes onto the page at
    // once, and not by way of that box's plane, where it may stand edge on.
    if (only_holds_depth(root)) {
        css::PlaneTransform const own = root.transform->about(static_cast<double>(root.x), static_cast<double>(root.y));
        css::PlaneTransform const through = around ? *around * own : own;
        for (Fragment const& child : root.children) {
            if (!child.back_hidden && !child.anchor_hidden && child.style->opacity > 0)
                paint_transformed(context, child, is_canvas_background_owner, &through);
        }
        return;
    }
    float left = std::numeric_limits<float>::max();
    float top = left;
    float right = std::numeric_limits<float>::lowest();
    float bottom = right;
    ink_bounds(root, left, top, right, bottom, false);
    if (root.style && root.style->filter) {
        Reach const reach = reach_of(*root.style->filter);
        left -= static_cast<float>(reach.left);
        top -= static_cast<float>(reach.top);
        right += static_cast<float>(reach.right);
        bottom += static_cast<float>(reach.bottom);
    }
    if (!(right > left) || !(bottom > top))
        return;
    css::PlaneTransform const to_target = css::PlaneTransform::translation(static_cast<double>(context.dx), static_cast<double>(context.dy))
        * (around ? *around : css::PlaneTransform {}) * root.transform->about(static_cast<double>(root.x), static_cast<double>(root.y));
    std::optional<css::PlaneTransform> const from_target = to_target.inverse();
    if (!from_target)
        return; // flattened to a line or a point: nothing of it shows
    Rect reach { 0, 0, context.target.width(), context.target.height() };
    if (std::optional<Rect> const held = context.target.clip())
        reach = intersect(reach, *held);
    auto const down = [](double value) { return static_cast<int>(std::floor(std::clamp(value, -1.0e9, 1.0e9))); };
    auto const up = [](double value) { return static_cast<int>(std::ceil(std::clamp(value, -1.0e9, 1.0e9))); };
    double to_left = 0;
    double to_top = 0;
    double to_right = 0;
    double to_bottom = 0;
    if (!to_target.map_rect(static_cast<double>(left), static_cast<double>(top), static_cast<double>(right - left),
            static_cast<double>(bottom - top), to_left, to_top, to_right, to_bottom))
        return;
    Rect shown { down(to_left) - 1, down(to_top) - 1, 0, 0 };
    shown.width = up(to_right) + 1 - shown.x;
    shown.height = up(to_bottom) + 1 - shown.y;
    // All of it that its clip lets show, wherever the picture ends, when
    // that and the plane it is painted in are not too large and the
    // recording keeps groups whole (Recorder::keep_groups_whole). (Not one whose picture
    // play_transform halves first, from the plane's corner — one turned
    // and drawn at under half its size, or seen through a perspective:
    // the same box would be halved in other pairs of pixels.)
    Rect all = shown;
    if (std::optional<Rect> const held = context.target.clip())
        all = intersect(all, *held);
    shown = intersect(shown, reach);
    if (shown.is_empty())
        return;
    bool const halved = !to_target.is_affine()
        || ((to_target.h[1] != 0 || to_target.h[3] != 0)
            && (std::hypot(to_target.h[0], to_target.h[3]) < 0.5 || std::hypot(to_target.h[1], to_target.h[4]) < 0.5));
    if (context.target.groups_whole() && !halved && static_cast<long long>(all.width) * all.height <= largest_whole_group) {
        double l = 0;
        double t = 0;
        double r = 0;
        double b = 0;
        if (from_target->map_rect(all.x, all.y, all.width, all.height, l, t, r, b)
            && (std::min(r, static_cast<double>(right)) - std::max(l, static_cast<double>(left)) + 4)
                    * (std::min(b, static_cast<double>(bottom)) - std::max(t, static_cast<double>(top)) + 4)
                <= static_cast<double>(largest_whole_group))
            shown = all;
    }
    // What of the plane lands there: no more of the group is painted.
    double from_left = static_cast<double>(left);
    double from_top = static_cast<double>(top);
    double from_right = static_cast<double>(right);
    double from_bottom = static_cast<double>(bottom);
    {
        double l = 0;
        double t = 0;
        double r = 0;
        double b = 0;
        if (from_target->map_rect(shown.x, shown.y, shown.width, shown.height, l, t, r, b)) {
            from_left = std::max(from_left, l - 2);
            from_top = std::max(from_top, t - 2);
            from_right = std::min(from_right, r + 2);
            from_bottom = std::min(from_bottom, b + 2);
        }
    }
    if (!(from_right > from_left) || !(from_bottom > from_top))
        return;
    Rect const area { down(from_left), down(from_top), up(from_right) - down(from_left), up(from_bottom) - down(from_top) };
    if (area.is_empty() || static_cast<long long>(area.width) * area.height > 64LL * 1024 * 1024)
        return;
    DisplayList::Group recorded;
    recorded.area = area;
    recorded.shown = shown;
    recorded.to_target = to_target;
    recorded.from_target = *from_target;
    recorded.transparent = context.blends;
    recorded.blend = root.style ? root.style->mix_blend : css::BlendMode::Normal;
    std::size_t const opened_by = context.target.position();
    context.target.begin_group(DisplayList::Kind::Transform, std::move(recorded));
    {
        ViewportFor const turned(std::optional<Area> {});
        Context inside { context.target, -static_cast<float>(area.x), -static_cast<float>(area.y), context.backgrounds, context.canvas_owner,
            context.scrolls };
        inside.device_scale = context.device_scale;
        inside.elisions = context.elisions;
        inside.blends = context.blends;
        paint_stacking_context(inside, root, is_canvas_background_owner, true);
    }
    context.target.end_group();
    open_transformed(context, opened_by);
}

// A group through its transform, drawn: each pixel of the target it reaches
// takes the group's picture at the place the pixel came from.
void play_transform(Bitmap& target, DisplayList const& list, std::size_t opened_by, int left = 0, int top = 0)
{
    DisplayList::Group const& group = list.groups[list.items[opened_by].data];
    Rect const& area = group.area;
    // Only the pixels the target has, and its clip lets through: the group
    // may reach beyond it (paint_transformed records it whole).
    Rect shown = intersect(group.shown, Rect { left, top, target.width(), target.height() });
    if (std::optional<Rect> const held = target.clip())
        shown = intersect(shown, Rect { held->x + left, held->y + top, held->width, held->height });
    if (shown.is_empty())
        return;
    css::PlaneTransform const& to_target = group.to_target;
    css::PlaneTransform const* const from_target = &group.from_target;
    EffectLayer layer = group_layer(list, opened_by);
    auto const sample = [&](std::vector<float> const& plane, int x, int y) -> float {
        if (x < 0 || y < 0 || x >= layer.width || y >= layer.height)
            return 0.0f;
        return plane[static_cast<std::size_t>(y) * static_cast<std::size_t>(layer.width) + static_cast<std::size_t>(x)];
    };
    auto const put = [&](int px, int py, float r, float g, float b, float alpha) {
        if (alpha <= 0.0f)
            return;
        auto const channel = [alpha](float value) {
            return static_cast<std::uint8_t>(std::clamp(value / alpha * 255.0f + 0.5f, 0.0f, 255.0f));
        };
        Color color = Color::rgb(channel(r), channel(g), channel(b));
        color.a = static_cast<std::uint8_t>(std::clamp(alpha * 255.0f + 0.5f, 0.0f, 255.0f));
        blend_by(target, px - left, py - top, color, group.blend);
    };
    // Stretched or squeezed along the page's own axes, and no more: each
    // pixel of the page covers a rectangle of the picture, and takes the
    // average of what lies under it — every pixel of a picture drawn
    // smaller has its say, and one drawn larger keeps its edges where
    // they were. Inside a picture drawn larger the colors run smoothly
    // from one of its pixels to the next, as a scaled photograph's must,
    // while a hard edge of the picture itself — all there on one side,
    // nothing on the other — stays as sharp as the box that made it.
    if (to_target.is_affine() && to_target.h[1] == 0 && to_target.h[3] == 0) {
        double const scale_x = to_target.h[0];
        double const scale_y = to_target.h[4];
        auto const span = [](double scale, double shift, int pixel, int origin, double& from, double& to) {
            double const a = (pixel - shift) / scale - origin;
            double const b = (pixel + 1 - shift) / scale - origin;
            from = std::min(a, b);
            to = std::max(a, b);
        };
        // The average of a plane under [u0, u1) x [v0, v1), in the layer's
        // own pixels.
        auto const under = [&](std::vector<float> const& plane, double u0, double u1, double v0, double v1) -> float {
            int const x0 = std::max(0, static_cast<int>(std::floor(u0)));
            int const x1 = std::min(layer.width, static_cast<int>(std::ceil(u1)));
            int const y0 = std::max(0, static_cast<int>(std::floor(v0)));
            int const y1 = std::min(layer.height, static_cast<int>(std::ceil(v1)));
            double sum = 0;
            for (int y = y0; y < y1; ++y) {
                double const tall = std::min(v1, y + 1.0) - std::max(v0, static_cast<double>(y));
                if (tall <= 0)
                    continue;
                for (int x = x0; x < x1; ++x) {
                    double const wide = std::min(u1, x + 1.0) - std::max(u0, static_cast<double>(x));
                    if (wide > 0)
                        sum += static_cast<double>(plane[static_cast<std::size_t>(y) * static_cast<std::size_t>(layer.width) + static_cast<std::size_t>(x)]) * wide * tall;
                }
            }
            return static_cast<float>(sum / ((u1 - u0) * (v1 - v0)));
        };
        bool const grows = std::fabs(scale_x) > 1 || std::fabs(scale_y) > 1;
        for (int py = shown.y; py < shown.bottom(); ++py) {
            double v0 = 0;
            double v1 = 0;
            span(scale_y, to_target.h[5], py, area.y, v0, v1);
            if (v1 <= 0 || v0 >= layer.height)
                continue;
            for (int px = shown.x; px < shown.right(); ++px) {
                double u0 = 0;
                double u1 = 0;
                span(scale_x, to_target.h[2], px, area.x, u0, u1);
                if (u1 <= 0 || u0 >= layer.width)
                    continue;
                float const covered = under(layer.alpha, u0, u1, v0, v1);
                if (!grows) {
                    put(px, py, under(layer.red, u0, u1, v0, v1), under(layer.green, u0, u1, v0, v1),
                        under(layer.blue, u0, u1, v0, v1), covered);
                    continue;
                }
                // Between the four pixels around the middle of what this
                // pixel covers.
                double const u = (u0 + u1) / 2 - 0.5;
                double const v = (v0 + v1) / 2 - 0.5;
                int const x0 = static_cast<int>(std::floor(u));
                int const y0 = static_cast<int>(std::floor(v));
                auto const fx = static_cast<float>(u - x0);
                auto const fy = static_cast<float>(v - y0);
                float const taps[4] = { sample(layer.alpha, x0, y0), sample(layer.alpha, x0 + 1, y0), sample(layer.alpha, x0, y0 + 1),
                    sample(layer.alpha, x0 + 1, y0 + 1) };
                float const weights[4] = { (1 - fx) * (1 - fy), fx * (1 - fy), (1 - fx) * fy, fx * fy };
                auto const mixed = [&](std::vector<float> const& plane) {
                    return sample(plane, x0, y0) * weights[0] + sample(plane, x0 + 1, y0) * weights[1]
                        + sample(plane, x0, y0 + 1) * weights[2] + sample(plane, x0 + 1, y0 + 1) * weights[3];
                };
                float const smooth = taps[0] * weights[0] + taps[1] * weights[1] + taps[2] * weights[2] + taps[3] * weights[3];
                if (smooth <= 0.0f)
                    continue;
                bool const hard = std::all_of(std::begin(taps), std::end(taps), [](float tap) { return tap <= 0.001f || tap >= 0.999f; });
                float const alpha = hard ? covered : smooth;
                float const keep = alpha / smooth;
                put(px, py, mixed(layer.red) * keep, mixed(layer.green) * keep, mixed(layer.blue) * keep, alpha);
            }
        }
        return;
    }
    // Halved along an axis it is drawn at under half its size on.
    double shrink_x = 1;
    double shrink_y = 1;
    {
        double const along_x = std::hypot(to_target.h[0], to_target.h[3]) / std::max(1e-9, std::fabs(to_target.h[8]));
        double const along_y = std::hypot(to_target.h[1], to_target.h[4]) / std::max(1e-9, std::fabs(to_target.h[8]));
        auto const halve = [&](bool horizontal) {
            int const width = horizontal ? (layer.width + 1) / 2 : layer.width;
            int const height = horizontal ? layer.height : (layer.height + 1) / 2;
            EffectLayer half;
            half.width = width;
            half.height = height;
            for (std::vector<float> EffectLayer::* const plane : { &EffectLayer::red, &EffectLayer::green, &EffectLayer::blue, &EffectLayer::alpha }) {
                std::vector<float> const& from = layer.*plane;
                std::vector<float>& to = half.*plane;
                to.assign(static_cast<std::size_t>(width) * static_cast<std::size_t>(height), 0.0f);
                for (int y = 0; y < height; ++y) {
                    for (int x = 0; x < width; ++x) {
                        int const x0 = horizontal ? x * 2 : x;
                        int const y0 = horizontal ? y : y * 2;
                        int const x1 = horizontal ? std::min(x0 + 1, layer.width - 1) : x0;
                        int const y1 = horizontal ? y0 : std::min(y0 + 1, layer.height - 1);
                        // A last odd column or row is averaged with nothing.
                        bool const pair = horizontal ? x0 + 1 < layer.width : y0 + 1 < layer.height;
                        float const a = from[static_cast<std::size_t>(y0) * static_cast<std::size_t>(layer.width) + static_cast<std::size_t>(x0)];
                        float const b = pair ? from[static_cast<std::size_t>(y1) * static_cast<std::size_t>(layer.width) + static_cast<std::size_t>(x1)] : 0.0f;
                        to[static_cast<std::size_t>(y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(x)] = (a + b) / 2;
                    }
                }
            }
            layer = std::move(half);
        };
        while (along_x * shrink_x < 0.5 && layer.width > 1 && shrink_x < 4096) {
            halve(true);
            shrink_x *= 2;
        }
        while (along_y * shrink_y < 0.5 && layer.height > 1 && shrink_y < 4096) {
            halve(false);
            shrink_y *= 2;
        }
    }
    for (int py = shown.y; py < shown.bottom(); ++py) {
        for (int px = shown.x; px < shown.right(); ++px) {
            double x = 0;
            double y = 0;
            if (!from_target->map(px + 0.5, py + 0.5, x, y))
                continue;
            double const u = (x - area.x) / shrink_x - 0.5;
            double const v = (y - area.y) / shrink_y - 0.5;
            if (u <= -1 || v <= -1 || u >= layer.width || v >= layer.height)
                continue;
            int const x0 = static_cast<int>(std::floor(u));
            int const y0 = static_cast<int>(std::floor(v));
            auto const fx = static_cast<float>(u - x0);
            auto const fy = static_cast<float>(v - y0);
            float const w00 = (1 - fx) * (1 - fy);
            float const w10 = fx * (1 - fy);
            float const w01 = (1 - fx) * fy;
            float const w11 = fx * fy;
            auto const mixed = [&](std::vector<float> const& plane) {
                return sample(plane, x0, y0) * w00 + sample(plane, x0 + 1, y0) * w10 + sample(plane, x0, y0 + 1) * w01
                    + sample(plane, x0 + 1, y0 + 1) * w11;
            };
            put(px, py, mixed(layer.red), mixed(layer.green), mixed(layer.blue), mixed(layer.alpha));
        }
    }
}

void paint_stacking_context(Context& context, Fragment const& root, bool is_canvas_background_owner, bool in_own_plane)
{
    // A box the host shows apart paints nothing here; what is under it,
    // and what it would have been painted through, are said.
    if (context.apart != nullptr) {
        ApartBoxes const& apart = *context.apart;
        bool const left_out = apart.boxes != nullptr && apart.boxes->contains(&root);
        if (apart.reached != nullptr && (left_out || (apart.noted != nullptr && apart.noted->contains(&root))))
            apart.reached->push_back({ &root, context.target.clip(), context.target.round_clip_depth() > 0 });
        if (left_out) {
            if (apart.watched == &root)
                context.target.watched();
            return;
        }
    }
    float const alpha = root.style ? root.style->opacity : 1.0f;
    if (alpha <= 0)
        return; // nothing of it paints, its positioned descendants included
    if (root.back_hidden || root.anchor_hidden)
        return; // turned to show a back it does not show
    if (root.transform && !in_own_plane) {
        paint_transformed(context, root, is_canvas_background_owner);
        return;
    }
    if (root.style && (root.style->paints_through_effects() || (context.blends && &root != context.page_root && holds_blend(root)))) {
        paint_through_effects(context, root, is_canvas_background_owner, alpha);
        return;
    }
    if (alpha >= 1) {
        paint_opaque_context(context, root, is_canvas_background_owner);
        return;
    }
    float left = std::numeric_limits<float>::max();
    float top = left;
    float right = std::numeric_limits<float>::lowest();
    float bottom = right;
    ink_bounds(root, left, top, right, bottom, false);
    Rect const whole { 0, 0, context.target.width(), context.target.height() };
    Rect area = intersect(
        snap(left + context.dx, top + context.dy, right - left, bottom - top), whole);
    if (std::optional<Rect> const held = context.target.clip())
        area = intersect(area, *held);
    if (area.is_empty())
        return;
    // The group's plane begins as a copy of what it stands on, takes the
    // clip in force in its own coordinates, and is moved back over the
    // target by its alpha (play_opacity).
    std::optional<Rect> const held = context.target.clip();
    DisplayList::Group recorded;
    recorded.area = area;
    recorded.alpha = alpha;
    context.target.begin_group(DisplayList::Kind::Opacity, std::move(recorded));
    Context inside { context.target, context.dx - static_cast<float>(area.x),
        context.dy - static_cast<float>(area.y), context.backgrounds, context.canvas_owner,
        context.scrolls };
    inside.pictures = context.pictures;
    inside.shown_apart = context.shown_apart;
    inside.origin_x = context.origin_x + area.x;
    inside.origin_y = context.origin_y + area.y;
    inside.elisions = context.elisions;
    inside.blends = context.blends;
    if (held)
        context.target.set_clip(Rect { held->x - area.x, held->y - area.y, held->width, held->height });
    paint_opaque_context(inside, root, is_canvas_background_owner);
    context.target.end_group();
}

// --- The list, played ---------------------------------------------------------------

// What the items are being drawn on: the picture, or a group's plane, and
// the clip of the list its own clip was last set from.
struct Plane {
    Bitmap& target;
    // The rounded clips the target came with stay under the list's.
    std::size_t rounds_under = 0;
    std::optional<std::uint32_t> clip;
    // Set when only a part is played: every clip is narrowed to it.
    std::optional<Rect> part = std::nullopt;
    // The target's corner stands at (left, top) of the plane the items were
    // recorded on: one item drawn into a picture of its own (play_item).
    int left = 0;
    int top = 0;
    // The items are drawn through no clip at all.
    bool unclipped = false;
};

Rect moved(Rect rect, int left, int top)
{
    rect.x -= left;
    rect.y -= top;
    return rect;
}

void use_clip(DisplayList const& list, Plane& plane, std::uint32_t clip)
{
    if (plane.clip && *plane.clip == clip)
        return;
    DisplayList::Clip const& wanted = list.clips[clip];
    std::uint32_t const rounds_now = plane.clip ? list.clips[*plane.clip].rounds : ~std::uint32_t { 0 };
    plane.clip = clip;
    std::optional<Rect> const rect = wanted.rect ? std::optional<Rect>(moved(*wanted.rect, plane.left, plane.top)) : std::nullopt;
    if (plane.part)
        plane.target.set_clip(rect ? intersect(*rect, *plane.part) : *plane.part);
    else
        plane.target.set_clip(rect);
    if (wanted.rounds == rounds_now)
        return;
    plane.target.truncate_round_clips(plane.rounds_under);
    // Outermost first, as they were pushed; where they were recorded, which
    // a target that stands elsewhere knows of (Bitmap::set_origin).
    std::vector<std::uint32_t> chain;
    for (std::uint32_t at = wanted.rounds; at != 0; at = list.round_clips[at - 1].under)
        chain.push_back(at);
    for (auto it = chain.rbegin(); it != chain.rend(); ++it)
        plane.target.push_round_clip(list.round_clips[*it - 1].shape);
}

// A group at an opacity, drawn: painted onto a copy of what it stands on,
// which is then moved back over the target by the group's alpha.
void play_opacity(Bitmap& target, DisplayList const& list, std::size_t opened_by, int left = 0, int top = 0)
{
    DisplayList::Group const& recorded = list.groups[list.items[opened_by].data];
    Rect const area = moved(recorded.area, left, top);
    Bitmap group(area.width, area.height);
    group.blit(target, -area.x, -area.y);
    play_onto(list, opened_by + 1, recorded.end, group);
    target.blend_over(group, area.x, area.y, recorded.alpha);
}

// A background put together apart, drawn: the color and each layer on a
// plane of its own, cut to the ink where it says so, the layers laid on by
// their modes, and the whole over the target.
void play_apart(Bitmap& target, DisplayList const& list, std::size_t opened_by, int left = 0, int top = 0)
{
    DisplayList::Group const& recorded = list.groups[list.items[opened_by].data];
    Rect const& area = recorded.area;
    Color const clear = Color::rgba(0, 0, 0, 0);
    std::optional<Bitmap> ink;
    auto const cut = [&](Bitmap& layer) {
        if (!ink)
            return;
        std::span<std::uint8_t> const pixels = layer.writable_pixels();
        PixelView const held = ink->pixels();
        for (std::size_t i = 3; i < pixels.size(); i += 4)
            pixels[i] = static_cast<std::uint8_t>((static_cast<unsigned>(pixels[i]) * held[i] + 127u) / 255u);
    };
    Bitmap whole(area.width, area.height, clear);
    Plane plane { whole, 0, 0 };
    for (std::size_t at = opened_by + 1; at < recorded.end;) {
        DisplayList::Item const& item = list.items[at];
        if (item.kind == DisplayList::Kind::Ink) {
            ink.emplace(area.width, area.height, clear);
            play_onto(list, at + 1, list.groups[item.data].end, *ink);
            at = list.groups[item.data].end + 1;
        } else if (item.kind == DisplayList::Kind::ApartLayer) {
            DisplayList::Group const& part = list.groups[item.data];
            Bitmap layer(area.width, area.height, clear);
            play_onto(list, at + 1, part.end, layer);
            if (part.cut)
                cut(layer);
            draw_blended(whole, layer, 0, 0, part.blend);
            at = part.end + 1;
        } else if (item.kind == DisplayList::Kind::CutToInk) {
            cut(whole);
            ++at;
        } else {
            at = play_one(list, at, plane);
        }
    }
    target.draw(whole, area.x - left, area.y - top);
}

// A group painted on nothing and laid over the target.
void play_isolated(Bitmap& target, DisplayList const& list, std::size_t opened_by, int left = 0, int top = 0)
{
    DisplayList::Group const& recorded = list.groups[list.items[opened_by].data];
    Bitmap group(recorded.area.width, recorded.area.height, Color::rgba(0, 0, 0, 0));
    play_onto(list, opened_by + 1, recorded.end, group);
    target.draw(group, recorded.area.x - left, recorded.area.y - top);
}

// One item drawn on a plane whose corner is not the recorded plane's: the
// item's own geometry moved, and a group put back where it then lies.
std::size_t play_moved(DisplayList const& list, std::size_t at, Plane& plane)
{
    using Kind = DisplayList::Kind;
    DisplayList::Item const& item = list.items[at];
    Bitmap& target = plane.target;
    int const left = plane.left;
    int const top = plane.top;
    auto const fleft = static_cast<float>(left);
    auto const ftop = static_cast<float>(top);
    switch (item.kind) {
    case Kind::FillRect:
        target.fill_rect(moved(item.bounds, left, top), item.color);
        break;
    // A shape with a curve is given where it was recorded: the target
    // knows where its own corner stands there (Bitmap::set_origin).
    case Kind::FillRounded:
        target.fill_rounded(list.rounded[item.data], item.color);
        break;
    case Kind::FillRoundRect:
        target.fill_round_rect(moved(item.bounds, left, top), static_cast<int>(item.data), item.color);
        break;
    case Kind::Punch:
        play_punch(target, list, item, left, top);
        break;
    case Kind::Ring:
        play_ring(target, list.rounded[item.data], list.rounded[item.data + 1], item.color);
        break;
    case Kind::BorderRing: {
        DisplayList::BorderRing const& ring = list.border_rings[item.data];
        paint_border_ring(target, ring.outer, { &ring.sides[0], &ring.sides[1], &ring.sides[2], &ring.sides[3] });
        break;
    }
    case Kind::Tiles:
        play_tiles(target, list.tiles[item.data], left, top);
        break;
    case Kind::BorderImage:
        play_border_image(target, list.border_images[item.data], left, top);
        break;
    case Kind::OuterShadow:
        play_outer_shadow(target, list.shadows[item.data], item.color, left, top);
        break;
    case Kind::InsetShadow:
        play_inset_shadow(target, list.shadows[item.data], item.color, left, top);
        break;
    case Kind::Text: {
        DisplayList::Text const& text = list.texts[item.data];
        DisplayList::GlyphRun const& run = list.runs[text.run];
        std::optional<Color> const decoration_ink = text.one_ink ? std::optional<Color>(item.color) : std::nullopt;
        if (run.vertical)
            draw_vertical_run(target, run, lines_of(list, run), text.line, text.left, item.color, decoration_ink, fleft, ftop);
        else
            draw_run(&target, run, lines_of(list, run), text.left, text.line, item.color, decoration_ink, fleft, ftop);
        break;
    }
    case Kind::TextShadow: {
        // The run's place is given from the area's corner: the area moves.
        DisplayList::Text const& text = list.texts[item.data];
        DisplayList::TextShadow const& shadow = list.text_shadows[text.shadow - 1];
        play_text_shadow(target, list, text, item.color, moved(shadow.area, left, top));
        break;
    }
    case Kind::Picture: {
        DisplayList::Picture const& picture = list.pictures[item.data];
        play_picture(target, picture.bitmap, moved(item.bounds, left, top), picture.video);
        break;
    }
    case Kind::Shapes:
        play_shapes(target, list.shapes[item.data], item.color, left, top);
        break;
    case Kind::BackdropFilter:
        play_backdrop_filter(target, list.backdrops[item.data], left, top);
        break;
    case Kind::Opacity:
        play_opacity(target, list, at, left, top);
        return list.groups[item.data].end + 1;
    case Kind::Effects:
        play_effects(target, list, at, left, top);
        return list.groups[item.data].end + 1;
    case Kind::Transform:
        play_transform(target, list, at, left, top);
        return list.groups[item.data].end + 1;
    case Kind::Isolated:
        play_isolated(target, list, at, left, top);
        return list.groups[item.data].end + 1;
    case Kind::Apart:
        play_apart(target, list, at, left, top);
        return list.groups[item.data].end + 1;
    case Kind::Ink:
    case Kind::ApartLayer:
    case Kind::MaskLayer:
        return list.groups[item.data].end + 1;
    case Kind::CutToInk:
    case Kind::End:
        break;
    }
    return at + 1;
}

// One item drawn, a group with all it holds; where the next one is.
std::size_t play_one(DisplayList const& list, std::size_t at, Plane& plane)
{
    using Kind = DisplayList::Kind;
    DisplayList::Item const& item = list.items[at];
    Bitmap& target = plane.target;
    if (!plane.unclipped)
        use_clip(list, plane, item.clip);
    if (plane.left != 0 || plane.top != 0)
        return play_moved(list, at, plane);
    switch (item.kind) {
    case Kind::FillRect:
        target.fill_rect(item.bounds, item.color);
        break;
    case Kind::FillRounded:
        target.fill_rounded(list.rounded[item.data], item.color);
        break;
    case Kind::FillRoundRect:
        target.fill_round_rect(item.bounds, static_cast<int>(item.data), item.color);
        break;
    case Kind::Punch:
        play_punch(target, list, item);
        break;
    case Kind::Ring:
        play_ring(target, list.rounded[item.data], list.rounded[item.data + 1], item.color);
        break;
    case Kind::BorderRing: {
        DisplayList::BorderRing const& ring = list.border_rings[item.data];
        paint_border_ring(target, ring.outer, { &ring.sides[0], &ring.sides[1], &ring.sides[2], &ring.sides[3] });
        break;
    }
    case Kind::Tiles:
        play_tiles(target, list.tiles[item.data]);
        break;
    case Kind::BorderImage:
        play_border_image(target, list.border_images[item.data]);
        break;
    case Kind::OuterShadow:
        play_outer_shadow(target, list.shadows[item.data], item.color);
        break;
    case Kind::InsetShadow:
        play_inset_shadow(target, list.shadows[item.data], item.color);
        break;
    case Kind::Text: {
        DisplayList::Text const& text = list.texts[item.data];
        DisplayList::GlyphRun const& run = list.runs[text.run];
        std::optional<Color> const decoration_ink = text.one_ink ? std::optional<Color>(item.color) : std::nullopt;
        if (run.vertical)
            draw_vertical_run(target, run, lines_of(list, run), text.line, text.left, item.color, decoration_ink);
        else
            draw_run(&target, run, lines_of(list, run), text.left, text.line, item.color, decoration_ink);
        break;
    }
    case Kind::TextShadow: {
        DisplayList::Text const& text = list.texts[item.data];
        play_text_shadow(target, list, text, item.color, list.text_shadows[text.shadow - 1].area);
        break;
    }
    case Kind::Picture: {
        DisplayList::Picture const& picture = list.pictures[item.data];
        play_picture(target, picture.bitmap, item.bounds, picture.video);
        break;
    }
    case Kind::Shapes:
        play_shapes(target, list.shapes[item.data], item.color);
        break;
    case Kind::BackdropFilter:
        play_backdrop_filter(target, list.backdrops[item.data]);
        break;
    case Kind::Opacity:
        play_opacity(target, list, at);
        return list.groups[item.data].end + 1;
    case Kind::Effects:
        play_effects(target, list, at);
        return list.groups[item.data].end + 1;
    case Kind::Transform:
        play_transform(target, list, at);
        return list.groups[item.data].end + 1;
    case Kind::Isolated:
        play_isolated(target, list, at);
        return list.groups[item.data].end + 1;
    case Kind::Apart:
        play_apart(target, list, at);
        return list.groups[item.data].end + 1;
    // These are read by the group that holds them.
    case Kind::Ink:
    case Kind::ApartLayer:
    case Kind::MaskLayer:
        return list.groups[item.data].end + 1;
    case Kind::CutToInk:
    case Kind::End:
        break;
    }
    return at + 1;
}

void play_range(DisplayList const& list, std::size_t from, std::size_t to, Plane& plane)
{
    for (std::size_t at = from; at < to;)
        at = play_one(list, at, plane);
}

// The items in [from, to) drawn on a plane that begins with no clip, which
// is left with none.
void play_onto(DisplayList const& list, std::size_t from, std::size_t to, Bitmap& target)
{
    Plane plane { target, target.round_clip_depth(), 0 };
    play_range(list, from, to, plane);
    target.truncate_round_clips(plane.rounds_under);
    target.set_clip(std::nullopt);
}

// --- What is under a point --------------------------------------------------------
//
// The painter's order, taken backwards. What was painted last at a point is
// what a reader sees there, and so what they are pointing at. Each walk
// below undoes one of the walks above — the last step first, the last
// sibling first — and asks the same questions of a box to decide which step
// it belongs to, so the two cannot disagree about which of two boxes that
// overlap is the one on top: an empty positioned link laid over a whole
// card answers for the card, a float answers over the block behind it, and
// a line's words answer over both.

struct Probe {
    float x = 0;
    float y = 0;
};

bool holds(float left, float top, float width, float height, Probe at)
{
    return at.x >= left && at.x < left + width && at.y >= top && at.y < top + height;
}

// Whether a box's border area holds the point: not in the corners its
// border-radius cuts off (css-backgrounds-3 §4.3).
bool area_holds(Fragment const& box, Probe at)
{
    return holds(box.x, box.y, box.width, box.height, at)
        // (A piece of an inline box is round only at the ends the box has there,
        // which the piece does not say.)
        && (!box.style || !box.style->rounded() || box.style->display == css::Display::Inline || rounded_box_at(box, 0, 0).contains_point(at.x, at.y));
}

// Whether the pointer is heard by what a style dresses: not while it is
// hidden, which paints nothing, not with `pointer-events: none`, and not
// when it is inert (what is behind it answers, as Chrome does). A box
// at no opacity at all is still heard, as it is in every engine — a page
// lays a transparent control over the picture of one it drew itself.
bool hears_pointer(ComputedStyle const* style)
{
    return style && !style->hidden() && style->pointer_events && !style->inert;
}

// The question hit_test_by asks instead, while it walks.
thread_local TakesPoint const* g_takes = nullptr;

bool takes_point(dom::Element const* element, ComputedStyle const* style, PointHit::Part part)
{
    if (g_takes == nullptr)
        return hears_pointer(style);
    return element && style && !style->hidden() && (*g_takes)(*element, *style, part);
}

// What a box that clips holds is out of reach outside its padding box, on
// the axes it clips: `clip_within`, asked of one point.
bool clip_lets_through(Fragment const& box, Probe at)
{
    if (!box.style)
        return true;
    if (box.control && box.control->text_inset)
        return at.x >= box.x + box.control->text_inset->first && at.x < box.x + box.width - box.control->text_inset->second;
    ComputedStyle const& s = *box.style;
    bool const across = clips_x(s);
    bool const down = clips_y(s);
    if (!across && !down)
        return true;
    layout::ClipInsets const edges = layout::clip_insets(box);
    if (across && (at.x < box.x + edges.left || at.x >= box.x + box.width - edges.right))
        return false;
    if (clips_corners(box) && s.rounded() && !clip_curve_at(box, 0, 0).contains_point(at.x, at.y))
        return false;
    return !down || (at.y >= box.y + edges.top && at.y < box.y + box.height - edges.bottom);
}

// The words of the lines a box holds, the last painted first.
std::optional<PointHit> hit_words(Fragment const& box, Probe at)
{
    for (auto run = box.runs.rbegin(); run != box.runs.rend(); ++run) {
        if (!run->element || (g_takes == nullptr && !hears_pointer(run->style)))
            continue;
        float const size = run->style->font_size;
        text::FaceMetrics const face = run->fonts
            ? run->fonts->primary().metrics(size)
            : text::FaceMetrics { size * 25.0f / 32.0f, size * 7.0f / 32.0f, 0 };
        // A run written down the page carries the page's y in `x` and the
        // page's x in `baseline_y`; its glyphs reach to either side of that
        // line by as much as the face's taller half.
        bool const held = css::is_vertical(run->mode)
            ? holds(run->baseline_y - std::max(face.ascent, face.descent), run->x,
                  2 * std::max(face.ascent, face.descent), run->width, at)
            : holds(run->x, run->baseline_y - face.ascent, run->width, face.ascent + face.descent, at);
        if (held && takes_point(run->element, run->style, PointHit::Part::Words))
            return PointHit { run->element, &box, PointHit::Part::Words };
    }
    return std::nullopt;
}

// What `paint_box_replaced` draws: a control's face, a picture.
std::optional<PointHit> hit_replaced(Fragment const& box, Probe at)
{
    if (!box.element)
        return std::nullopt;
    if (box.control
        && holds(box.control->x, box.control->y, box.control->width, box.control->height, at)
        && takes_point(box.element, box.style, PointHit::Part::Control))
        return PointHit { box.element, &box, PointHit::Part::Control };
    if (box.image && holds(box.x, box.y, box.width, box.height, at) && takes_point(box.element, box.style, PointHit::Part::Picture))
        return PointHit { box.element, &box, PointHit::Part::Picture };
    return std::nullopt;
}

// The box's own painting, whole: what it shows in place of content, then
// its area — the background and the borders, drawn or not.
std::optional<PointHit> hit_box(Fragment const& box, Probe at)
{
    if (std::optional<PointHit> const hit = hit_replaced(box, at))
        return hit;
    if (!box.element || !area_holds(box, at) || !takes_point(box.element, box.style, PointHit::Part::Box))
        return std::nullopt;
    return PointHit { box.element, &box, PointHit::Part::Box };
}

std::optional<PointHit> hit_flow(Fragment const& box, Probe at);

// `paint_inline_content` backwards: a box's own words were painted after
// its boxes, and its boxes in tree order.
std::optional<PointHit> hit_inline_content(Fragment const& box, Probe at)
{
    if (std::optional<PointHit> const hit = hit_words(box, at))
        return hit;
    for (auto child = box.children.rbegin(); child != box.children.rend(); ++child) {
        if (child->floating || paints_as_layer(*child))
            continue;
        std::optional<PointHit> hit;
        if (paints_whole(box, *child) || !block_level(*child)) {
            hit = hit_flow(*child, at);
        } else {
            if (clip_lets_through(*child, at))
                hit = hit_inline_content(*child, at);
            if (!hit)
                hit = hit_replaced(*child, at);
        }
        if (hit)
            return hit;
    }
    return std::nullopt;
}

// `paint_floats` backwards: each float one unit, the last over the rest.
std::optional<PointHit> hit_floats(Fragment const& box, Probe at)
{
    for (auto child = box.children.rbegin(); child != box.children.rend(); ++child) {
        if (paints_as_layer(*child))
            continue;
        std::optional<PointHit> hit;
        if (child->floating) {
            if (!child->cut_bottom || at.y < *child->cut_bottom)
                hit = hit_flow(*child, at);
        } else if (!paints_whole(box, *child) && clip_lets_through(*child, at))
            hit = hit_floats(*child, at);
        if (hit)
            return hit;
    }
    return std::nullopt;
}

// `paint_block_backgrounds` backwards: a block's background went down
// before those of the blocks inside it, so they answer before it does.
std::optional<PointHit> hit_blocks(Fragment const& box, Probe at)
{
    for (auto child = box.children.rbegin(); child != box.children.rend(); ++child) {
        if (child->floating || paints_as_layer(*child) || paints_whole(box, *child))
            continue;
        std::optional<PointHit> hit;
        if (clip_lets_through(*child, at))
            hit = hit_blocks(*child, at);
        if (!hit && block_level(*child) && child->element && area_holds(*child, at)
            && takes_point(child->element, child->style, PointHit::Part::Box))
            hit = PointHit { child->element, &*child, PointHit::Part::Box };
        if (hit)
            return hit;
    }
    return std::nullopt;
}

// `paint_contents` backwards: the inline content, the floats under it, the
// blocks' backgrounds under those — all of it inside the box's clip.
std::optional<PointHit> hit_contents(Fragment const& box, Probe at)
{
    if (!clip_lets_through(box, at))
        return std::nullopt;
    if (std::optional<PointHit> const hit = hit_inline_content(box, at))
        return hit;
    if (std::optional<PointHit> const hit = hit_floats(box, at))
        return hit;
    return hit_blocks(box, at);
}

// `paint_flow` backwards: what flows inside the box, then the box.
std::optional<PointHit> hit_flow(Fragment const& box, Probe at)
{
    if (std::optional<PointHit> const hit = hit_contents(box, at))
        return hit;
    return hit_box(box, at);
}

// A layer of a stacking context and whether the point is inside the clip
// its ancestors put on it — `Layer`, asked of one point.
struct HitLayer {
    Fragment const* box = nullptr;
    bool in_reach = true;
};

// `collect_positioned`, with the two clips as the two answers they give
// for this point.
void collect_hit_layers(Fragment const& fragment, Probe at, bool in_flow, bool out_of_flow,
    std::vector<HitLayer>& out)
{
    for (Fragment const& child : fragment.children) {
        if (child.anchor_hidden)
            continue;
        if (paints_as_layer(child))
            out.push_back(HitLayer { &child, child.fixed ? true : child.out_of_flow ? out_of_flow : in_flow });
        if (child.stacking_context)
            continue;
        bool const inside = (child.fixed ? true : child.out_of_flow ? out_of_flow : in_flow) && clip_lets_through(child, at);
        collect_hit_layers(child, at, inside, child.positioned ? inside : out_of_flow, out);
    }
}

// `paint_opaque_context` backwards: the layers at zero and above from the
// top down, the context's own flow, the layers below zero, its own box.
std::optional<PointHit> hit_context(Fragment const& root, Probe at, bool in_own_plane = false)
{
    if (root.back_hidden || root.anchor_hidden)
        return std::nullopt;
    // A box drawn through a transform is pointed at through it: the point
    // is taken back to where it lies in the box's own plane.
    if (root.transform && !in_own_plane) {
        std::optional<css::PlaneTransform> const back
            = root.transform->about(static_cast<double>(root.x), static_cast<double>(root.y)).inverse();
        double x = 0;
        double y = 0;
        if (!back || !back->map(static_cast<double>(at.x), static_cast<double>(at.y), x, y))
            return std::nullopt;
        return hit_context(root, Probe { static_cast<float>(x), static_cast<float>(y) }, true);
    }
    // Outside its clip path nothing of the box is there to point at
    // (css-masking-1 §5.1: pointer events are not dispatched on the
    // clipped-away region).
    if (root.style && root.style->clip_path && !clip_holds(*root.style->clip_path, clip_box_of(root, 0, 0), at.x, at.y))
        return std::nullopt;
    bool const inside = clip_lets_through(root, at);
    std::vector<HitLayer> layers;
    collect_hit_layers(root, at, inside, root.positioned ? inside : true, layers);
    put_in_tree_order(layers);
    std::stable_sort(layers.begin(), layers.end(),
        [](HitLayer const& a, HitLayer const& b) { return a.box->z_index < b.box->z_index; });
    auto const hit_one = [&](HitLayer const& layer) -> std::optional<PointHit> {
        if (!layer.in_reach)
            return std::nullopt;
        return layer.box->stacking_context ? hit_context(*layer.box, at) : hit_flow(*layer.box, at);
    };
    for (auto layer = layers.rbegin(); layer != layers.rend(); ++layer) {
        if (layer->box->z_index < 0)
            break;
        if (std::optional<PointHit> const hit = hit_one(*layer))
            return hit;
    }
    if (std::optional<PointHit> const hit = hit_contents(root, at))
        return hit;
    for (auto layer = layers.rbegin(); layer != layers.rend(); ++layer) {
        if (layer->box->z_index >= 0)
            continue;
        if (std::optional<PointHit> const hit = hit_one(*layer))
            return hit;
    }
    return hit_box(root, at);
}

} // namespace

bool within_clip(layout::Fragment const& box, float px, float py)
{
    return clip_lets_through(box, Probe { px, py });
}

std::optional<PointHit> hit_test(layout::Fragment const& root, float px, float py)
{
    Probe const at { px, py };
    if (std::optional<PointHit> const hit = hit_context(root, at))
        return hit;
    // The canvas is the root element's: a point on the bare page under a
    // short document is a point on its root, as it is in every engine.
    if (root.element && hears_pointer(root.style))
        return PointHit { root.element, &root, PointHit::Part::Box };
    return std::nullopt;
}

std::optional<PointHit> hit_test_by(layout::Fragment const& root, float px, float py, TakesPoint const& takes)
{
    struct Asked {
        explicit Asked(TakesPoint const& takes) { g_takes = &takes; }
        ~Asked() { g_takes = nullptr; }
    } const asked(takes);
    return hit_context(root, Probe { px, py });
}

std::optional<PointHit> hit_test(layout::Fragment const& root, float px, float py,
    std::function<css::ComputedStyle const*(dom::Element const&)> const& styles)
{
    std::optional<PointHit> hit = hit_test(root, px, py);
    if (!hit || !hit->element || !hit->box || !hit->element->is_svg("svg") || !hit->box->image || !styles)
        return hit;
    layout::Fragment::ImageBox const& picture = *hit->box->image;
    if (dom::Element const* const inside = svg::element_at(*hit->element, picture.width, picture.height,
            svg::Point { px - picture.x, py - picture.y }, styles))
        hit->element = inside;
    return hit;
}

// The box whose background became the canvas's: the root, or the body it
// handed the job to when it had nothing of its own.
Fragment const* canvas_background_owner(layout::LayoutResult const& page)
{
    if (!page.canvas_background_from_body)
        return &page.root;
    for (Fragment const& child : page.root.children) {
        if (child.element && child.element->is_html("body"))
            return &child;
    }
    return nullptr;
}

std::optional<ScrollbarGeometry> vertical_scrollbar(
    layout::Fragment const& box, layout::ScrollOffset offset)
{
    return vertical_bar(box, offset);
}

std::optional<ScrollbarGeometry> horizontal_scrollbar(
    layout::Fragment const& box, layout::ScrollOffset offset)
{
    return horizontal_bar(box, offset);
}

namespace {
void paint_page_over(Recorder& target, layout::LayoutResult const& page, float offset_x, float offset_y,
    layout::BackgroundImages const* backgrounds, layout::ScrollOffsets const* scrolls, std::vector<PaintedPicture>* pictures,
    std::vector<Bitmap const*> const* shown_apart, FixedBoxes fixed_boxes, ApartBoxes const* apart);
}

namespace {

// A list played alone, on nothing: over black and over white, read back as
// a picture with transparency. What the two agree on is its ink, and how far
// they differ is how much it lets through (paint/Effects.h).
std::shared_ptr<Bitmap> played_alone(DisplayList const& list)
{
    auto const over = [&list](Color backdrop) {
        Bitmap group(list.width, list.height, backdrop);
        play(list, group);
        return group;
    };
    return std::make_shared<Bitmap>(bitmap_of(layer_from(over(Color::rgb(0, 0, 0)), over(Color::rgb(255, 255, 255)))));
}

}

bool can_paint_plane(layout::Fragment const& root)
{
    return root.stacking_context && root.style != nullptr && !root.style->paints_through_effects() && !root.back_hidden && !root.anchor_hidden && !any_blend(root);
}

std::optional<Rect> plane_bounds(layout::Fragment const& root)
{
    float left = std::numeric_limits<float>::max();
    float top = left;
    float right = std::numeric_limits<float>::lowest();
    float bottom = right;
    ink_bounds(root, left, top, right, bottom, false);
    if (!(right > left) || !(bottom > top))
        return std::nullopt;
    auto const down = [](float value) { return static_cast<int>(std::floor(std::clamp(value, -1.0e9f, 1.0e9f))); };
    auto const up = [](float value) { return static_cast<int>(std::ceil(std::clamp(value, -1.0e9f, 1.0e9f))); };
    Rect const area { down(left), down(top), up(right) - down(left), up(bottom) - down(top) };
    if (area.is_empty() || static_cast<long long>(area.width) * area.height > 16LL * 1024 * 1024)
        return std::nullopt;
    return area;
}

std::optional<PaintedPlane> paint_plane(layout::LayoutResult const& page, layout::Fragment const& root,
    layout::BackgroundImages const* backgrounds, layout::ScrollOffsets const* scrolls)
{
    if (!can_paint_plane(root))
        return std::nullopt;
    std::optional<Rect> const bounds = plane_bounds(root);
    if (!bounds)
        return std::nullopt;
    Rect const area = *bounds;
    // Over black and over white, read back as the box alone: what the two
    // agree on is its ink, and how far they differ is how much it lets
    // through (paint/Effects.h).
    DisplayList list;
    {
        Recorder target(list, area.width, area.height, std::nullopt);
        Context inside { target, -static_cast<float>(area.x), -static_cast<float>(area.y), backgrounds, canvas_background_owner(page), scrolls };
        inside.device_scale = page.device_scale;
        Elisions elisions;
        inside.elisions = &elisions;
        paint_opaque_context(inside, root, false);
    }
    PaintedPlane plane;
    plane.picture = played_alone(list);
    plane.x = area.x;
    plane.y = area.y;
    return plane;
}

Color bar_track_color() { return bar_track; }

std::shared_ptr<Bitmap> bar_thumb_picture(int width, int height)
{
    // Drawn over white as the painter draws it, and read back: the thumb is
    // black, so how far each pixel fell from white is how much of it is there.
    width = std::max(width, 0);
    height = std::max(height, 0);
    Bitmap over_white(width, height, Color::rgb(255, 255, 255));
    int const radius = std::min(4, std::min(width, height) / 2);
    over_white.fill_round_rect(Rect { 0, 0, width, height }, radius, bar_thumb);
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4u);
    PixelView const drawn = over_white.pixels();
    for (std::size_t i = 0; i < pixels.size(); i += 4) {
        pixels[i] = bar_thumb.r;
        pixels[i + 1] = bar_thumb.g;
        pixels[i + 2] = bar_thumb.b;
        pixels[i + 3] = static_cast<std::uint8_t>(255 - drawn[i]);
    }
    return std::make_shared<Bitmap>(width, height, std::move(pixels));
}

Rect scrollport_of(layout::Fragment const& box)
{
    if (box.style == nullptr)
        return snap(box.x, box.y, box.width, box.height);
    ComputedStyle const& style = *box.style;
    return snap(box.x + style.border_left.width, box.y + style.border_top.width, box.width - style.border_left.width - style.border_right.width,
        box.height - style.border_top.width - style.border_bottom.width);
}

namespace {

// Whether anything under the box is placed against a box outside it (an
// out-of-flow box with no positioned box between), stays put on the screen,
// or sticks; `held`: a positioned box is around.
bool moves_as_one(Fragment const& box, bool held)
{
    for (auto const* list : { &box.children, &box.skipped }) {
        for (Fragment const& child : *list) {
            if (child.fixed || child.sticky_dx != 0 || child.sticky_dy != 0 || child.anchor_follow)
                return false;
            if (child.style != nullptr && child.style->position == css::Position::Sticky)
                return false;
            if (child.out_of_flow && !held)
                return false;
            if (!moves_as_one(child, held || child.positioned))
                return false;
        }
    }
    return true;
}

}

namespace {

// Whether a box here has a background that stays put on the screen, which
// moves against everything else as the page scrolls.
bool any_fixed_background(Fragment const& box)
{
    if (box.style && box.style->background_images && box.style->background_attached(css::BackgroundAttachment::Fixed))
        return true;
    return std::any_of(box.children.begin(), box.children.end(), [](Fragment const& child) { return any_fixed_background(child); });
}

}

bool can_scroll_apart(layout::Fragment const& box)
{
    if (box.style == nullptr || box.control || !layout::is_scroll_container(box) || box.style->rounded() || any_blend(box)
        || box.style->background_attached(css::BackgroundAttachment::Local) || any_fixed_background(box))
        return false;
    // A box that turns or scales its contents, or filters them, paints
    // them as a group with itself.
    if (box.transform || box.style->paints_through_effects() || box.style->opacity < 1)
        return false;
    return moves_as_one(box, box.positioned);
}

std::shared_ptr<Bitmap> paint_scroller_contents(layout::LayoutResult const& page, layout::Fragment const& box, Rect area,
    layout::BackgroundImages const* backgrounds, layout::ScrollOffsets const* scrolls)
{
    if (area.is_empty() || static_cast<long long>(area.width) * area.height > 16LL * 1024 * 1024)
        return nullptr;
    // Over black and over white, read back as the contents alone, as a
    // plane is (paint_plane).
    DisplayList list;
    {
        Recorder group(list, area.width, area.height, std::nullopt);
        Context inside { group, -static_cast<float>(area.x), -static_cast<float>(area.y), backgrounds, canvas_background_owner(page), scrolls };
        inside.device_scale = page.device_scale;
        Elisions elisions;
        inside.elisions = &elisions;
        // The box as a group of its own: its positioned descendants by
        // their levels around what flows in it, none of them cut by the
        // box's scrollport — the compositor cuts the whole to it.
        Clips const none { std::nullopt, {} };
        std::vector<Layer> positioned;
        std::vector<Layer> bars;
        plan_elision(inside, box);
        collect_positioned(inside, box, none, none, positioned, bars);
        put_in_tree_order(positioned);
        std::stable_sort(positioned.begin(), positioned.end(), [](Layer const& a, Layer const& b) { return a.box->z_index < b.box->z_index; });
        auto const paint_one = [&](Layer const& layer) {
            if (elided(inside, *layer.box))
                return;
            group.set_clip(layer.clip);
            for (RoundedRect const& round : layer.rounds)
                group.push_round_clip(round);
            if (layer.box->stacking_context)
                paint_stacking_context(inside, *layer.box, false);
            else
                paint_flow(inside, *layer.box, false);
            group.truncate_round_clips(0);
            group.set_clip(std::nullopt);
        };
        for (Layer const& layer : positioned) {
            if (layer.box->z_index < 0)
                paint_one(layer);
        }
        paint_block_backgrounds(inside, box);
        paint_floats(inside, box);
        paint_inline_content(inside, box);
        for (Layer const& layer : positioned) {
            if (layer.box->z_index >= 0)
                paint_one(layer);
        }
        paint_outlines(inside, box);
        for (Layer const& bar : bars) {
            group.set_clip(bar.clip);
            paint_scrollbars(inside, *bar.box);
        }
        group.set_clip(std::nullopt);
    }
    return played_alone(list);
}

namespace {

// The page recorded into a list that holds nothing yet.
// Whether every pixel of a picture is opaque: looked at once for a picture
// and remembered while the picture lives (a thread's own memory, as its
// scaled pictures are).
bool every_pixel_opaque(std::shared_ptr<Bitmap const> const& picture)
{
    if (!picture || picture->width() <= 0 || picture->height() <= 0)
        return false;
    struct Known {
        std::weak_ptr<Bitmap const> picture;
        bool opaque = false;
    };
    thread_local std::unordered_map<Bitmap const*, Known> known;
    if (auto const found = known.find(picture.get()); found != known.end()) {
        if (found->second.picture.lock() == picture)
            return found->second.opaque;
        known.erase(found);
    }
    if (known.size() >= 256)
        std::erase_if(known, [](auto const& entry) { return entry.second.picture.expired(); });
    if (known.size() >= 1024)
        known.clear();
    PixelView const pixels = picture->pixels();
    bool opaque = true;
    for (std::size_t at = 3; at < pixels.size(); at += 4) {
        if (pixels[at] != 255) {
            opaque = false;
            break;
        }
    }
    known.emplace(picture.get(), Known { picture, opaque });
    return opaque;
}

// What is drawn and then covered whole is not drawn (occlusion, as every
// compositor culls what an opaque layer hides): an item of the list's own
// level — or a group, with all that is in it — whose every pixel a later
// item paints over opaquely is made an item that draws nothing, and an
// item covered at one end is drawn through a clip that leaves the covered
// end out. The later item is a color with no clearness in it, or a picture
// with none, drawn through a plain rectangle of a clip; only those that
// cover a good part of the picture are looked at.
//
// Left alone: a list in which something reads what is painted around it (a
// backdrop filter) or under a box being watched; and, behind a group that
// is not itself covered whole, everything — a group may blend with what
// lies under it.
void hide_covered(DisplayList& list)
{
    using Kind = DisplayList::Kind;
    if (list.reads_around || list.watched || list.items.size() < 2 || list.width <= 0 || list.height <= 0)
        return;
    struct Entry {
        std::uint32_t first = 0;
        std::uint32_t last = 0;
        bool group = false;
        bool hidden = false;
        Rect touched;
    };
    auto const through_clip = [&list](DisplayList::Item const& item) {
        DisplayList::Clip const& clip = list.clips[item.clip];
        return clip.rect ? intersect(item.bounds, *clip.rect) : item.bounds;
    };
    std::vector<Entry> entries;
    entries.reserve(list.items.size());
    for (std::uint32_t at = 0; at < list.items.size();) {
        DisplayList::Item const& item = list.items[at];
        if (item.kind == Kind::End || item.clip >= list.clips.size())
            return; // not a list this pass understands
        Entry entry;
        entry.first = at;
        entry.group = DisplayList::is_group(item.kind);
        entry.last = entry.group ? list.groups[item.data].end : at;
        if (entry.last < at || entry.last >= list.items.size())
            return;
        entry.touched = through_clip(item);
        entries.push_back(entry);
        at = entry.last + 1;
    }
    // What an item covers with no clearness left in it, if anything.
    auto const covered_by = [&](DisplayList::Item const& item) -> Rect {
        if (list.clips[item.clip].rounds != 0)
            return {};
        switch (item.kind) {
        case Kind::FillRect:
            return item.color.a == 255 ? through_clip(item) : Rect {};
        case Kind::Picture: {
            DisplayList::Picture const& picture = list.pictures[item.data];
            return picture.video || every_pixel_opaque(picture.bitmap) ? through_clip(item) : Rect {};
        }
        case Kind::Tiles: {
            DisplayList::Tiles const& tiles = list.tiles[item.data];
            if (!tiles.picture || !(tiles.start_x < tiles.end_x) || !(tiles.start_y < tiles.end_y))
                return {};
            // (The first tile, which is always drawn; the rest are more.)
            Rect const tile = intersect(snap(tiles.start_x, tiles.start_y, tiles.width, tiles.height), through_clip(item));
            return !tile.is_empty() && every_pixel_opaque(tiles.picture) ? tile : Rect {};
        }
        default:
            return {};
        }
    };
    auto const holds = [](Rect const& outer, Rect const& inner) {
        return inner.x >= outer.x && inner.y >= outer.y && inner.right() <= outer.right() && inner.bottom() <= outer.bottom();
    };
    long long const enough = static_cast<long long>(list.width) * list.height / 16;
    int looked = 0;
    for (std::size_t k = entries.size(); k-- > 1 && looked < 16;) {
        Entry const& over = entries[k];
        if (over.group || over.hidden || static_cast<long long>(over.touched.width) * over.touched.height < enough)
            continue;
        Rect const covered = covered_by(list.items[over.first]);
        if (static_cast<long long>(covered.width) * covered.height < enough)
            continue;
        ++looked;
        for (std::size_t j = k; j-- > 0;) {
            Entry& under = entries[j];
            if (under.hidden || under.touched.is_empty())
                continue;
            if (holds(covered, under.touched)) {
                under.hidden = true;
                for (std::uint32_t at = under.first; at <= under.last; ++at) {
                    DisplayList::Item& item = list.items[at];
                    item.kind = Kind::FillRect;
                    item.color = Color::rgba(0, 0, 0, 0);
                    item.bounds = Rect {};
                    item.data = 0;
                }
            } else if (under.group) {
                break;
            } else if (Rect const hidden = intersect(covered, under.touched);
                       static_cast<long long>(hidden.width) * hidden.height >= enough) {
                // Covered in part, and what is left of it is one rectangle
                // (the cover takes it from side to side at one end, or from
                // top to bottom at one side: a strip of a page painted
                // taller than the picture over it): drawn through a clip
                // that is what is left.
                Rect const& all = under.touched;
                Rect rest;
                if (hidden.x == all.x && hidden.right() == all.right() && hidden.y == all.y)
                    rest = Rect { all.x, hidden.bottom(), all.width, all.bottom() - hidden.bottom() };
                else if (hidden.x == all.x && hidden.right() == all.right() && hidden.bottom() == all.bottom())
                    rest = Rect { all.x, all.y, all.width, hidden.y - all.y };
                else if (hidden.y == all.y && hidden.bottom() == all.bottom() && hidden.x == all.x)
                    rest = Rect { hidden.right(), all.y, all.right() - hidden.right(), all.height };
                else if (hidden.y == all.y && hidden.bottom() == all.bottom() && hidden.right() == all.right())
                    rest = Rect { all.x, all.y, hidden.x - all.x, all.height };
                else
                    continue;
                DisplayList::Item& item = list.items[under.first];
                DisplayList::Clip narrowed = list.clips[item.clip];
                narrowed.rect = rest;
                list.clips.push_back(narrowed);
                item.clip = static_cast<std::uint32_t>(list.clips.size() - 1);
                // (A gradient is cut to a rectangle of its own.)
                if (item.kind == Kind::Tiles && !list.tiles[item.data].picture)
                    list.tiles[item.data].clip = intersect(list.tiles[item.data].clip, rest);
                under.touched = rest;
            }
        }
    }
}

void record_page_into(DisplayList& list, int width, int height, std::optional<Rect> clip, layout::LayoutResult const& page,
    float offset_x, float offset_y, layout::BackgroundImages const* backgrounds, layout::ScrollOffsets const* scrolls,
    std::vector<PaintedPicture>* pictures, std::vector<Bitmap const*> const* shown_apart, FixedBoxes fixed_boxes, ApartBoxes const* apart,
    bool groups_whole = false)
{
    // A list with no room yet is given about what the page will need, so
    // its tables do not grow, and move, a dozen times while it is recorded:
    // at most a run and a drawing of it for every run laid out, and a few
    // items for every box.
    if (list.items.capacity() == 0 && page.root.style) {
        std::size_t boxes = 0;
        std::size_t runs = 0;
        std::vector<Fragment const*> open { &page.root };
        while (!open.empty()) {
            Fragment const& box = *open.back();
            open.pop_back();
            ++boxes;
            runs += box.runs.size();
            for (Fragment const& child : box.children)
                open.push_back(&child);
        }
        list.runs.reserve(runs);
        list.texts.reserve(runs);
        list.items.reserve(runs + 2 * boxes + 16);
    }
    Recorder target(list, width, height, clip);
    if (groups_whole)
        target.keep_groups_whole();
    bool const alone = fixed_boxes == FixedBoxes::Only;
    target.fill_rect(Rect { 0, 0, target.width(), target.height() }, alone ? Color::rgba(0, 0, 0, 0) : page.canvas_background);
    if (!page.root.style)
        return;
    // A page that gives the canvas no color is a group on nothing, laid over
    // the white at the end (compositing-1 §3.2.1): its boxes do not blend
    // with that white. A video shown apart needs its opening in the target.
    if (!alone && !page.canvas_background_given && target.width() > 0 && target.height() > 0 && (!shown_apart || shown_apart->empty())
        && page.canvas_background.a == 255 && any_blend(page.root)) {
        // (Nothing is shown apart from a page that blends: its boxes are
        // painted together.)
        DisplayList::Group group;
        group.area = Rect { 0, 0, target.width(), target.height() };
        target.begin_group(DisplayList::Kind::Isolated, std::move(group));
        target.set_clip(clip);
        paint_page_over(target, page, offset_x, offset_y, backgrounds, scrolls, pictures, shown_apart, fixed_boxes, nullptr);
        target.end_group();
        return;
    }
    paint_page_over(target, page, offset_x, offset_y, backgrounds, scrolls, pictures, shown_apart, fixed_boxes, apart);
    hide_covered(list);
}

// The list a thread's last painting was recorded in, emptied: the next is
// recorded in the room its tables already have, so a page painted band
// after band asks for no memory. Lent to one painting at a time.
thread_local DisplayList t_spare_list;
thread_local bool t_spare_list_lent = false;

}

DisplayList record_page(int width, int height, std::optional<Rect> clip, layout::LayoutResult const& page, float offset_x,
    float offset_y, layout::BackgroundImages const* backgrounds, layout::ScrollOffsets const* scrolls,
    std::vector<PaintedPicture>* pictures, std::vector<Bitmap const*> const* shown_apart, FixedBoxes fixed_boxes, ApartBoxes const* apart)
{
    DisplayList list;
    record_page_into(list, width, height, clip, page, offset_x, offset_y, backgrounds, scrolls, pictures, shown_apart, fixed_boxes, apart, true);
    return list;
}

void paint_page(Bitmap& target, layout::LayoutResult const& page, float offset_x, float offset_y,
    layout::BackgroundImages const* backgrounds, layout::ScrollOffsets const* scrolls, std::vector<PaintedPicture>* pictures,
    std::vector<Bitmap const*> const* shown_apart, FixedBoxes fixed_boxes, ApartBoxes const* apart)
{
    // SASHFOLD_PAINT_TIMES=1: what each painting was made of and what its two
    // halves cost, on stderr.
    static bool const timed = [] { char const* const set = std::getenv("SASHFOLD_PAINT_TIMES"); return set != nullptr && set[0] == '1'; }();
    auto const started = timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
    bool const borrowed = !t_spare_list_lent;
    DisplayList own;
    DisplayList& list = borrowed ? t_spare_list : own;
    if (borrowed)
        t_spare_list_lent = true;
    record_page_into(list, target.width(), target.height(), target.clip(), page, offset_x, offset_y, backgrounds, scrolls, pictures,
        shown_apart, fixed_boxes, apart);
    auto const recorded = timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
    if (apart != nullptr && apart->under != nullptr && list.watched)
        play(list, target, *apart->under);
    else
        play(list, target);
    if (timed) {
        auto const played = std::chrono::steady_clock::now();
        std::cerr << "paint: " << target.width() << "x" << target.height() << ", " << list.items.size() << " items (" << list.runs.size()
                  << " runs, " << list.groups.size() << " groups, " << list.clips.size() << " clips), recorded in "
                  << std::chrono::duration<double, std::milli>(recorded - started).count() << " ms, played in "
                  << std::chrono::duration<double, std::milli>(played - recorded).count() << " ms\n";
    }
    if (borrowed) {
        // What the list held is let go at once; its room is kept, unless one
        // very large page made it far more than the next will need.
        if (list.items.capacity() > (std::size_t { 1 } << 20))
            list = DisplayList {};
        else
            list.clear();
        t_spare_list_lent = false;
    }
}

void play(DisplayList const& list, Bitmap& target)
{
    std::optional<Rect> const clip = target.clip();
    Plane plane { target, target.round_clip_depth(), std::nullopt };
    play_range(list, 0, list.items.size(), plane);
    target.truncate_round_clips(plane.rounds_under);
    target.set_clip(clip);
}

void play(DisplayList const& list, Bitmap& target, std::optional<Bitmap>& under)
{
    std::optional<Rect> const clip = target.clip();
    Plane plane { target, target.round_clip_depth(), std::nullopt };
    std::size_t const watched = std::min(list.watched.value_or(list.items.size()), list.items.size());
    play_range(list, 0, watched, plane);
    if (list.watched)
        under.emplace(target);
    play_range(list, watched, list.items.size(), plane);
    target.truncate_round_clips(plane.rounds_under);
    target.set_clip(clip);
}

void play_item(DisplayList const& list, std::size_t index, Bitmap& target, int left, int top, bool through_clip)
{
    std::optional<Rect> const clip = target.clip();
    Plane plane { target, target.round_clip_depth(), std::nullopt, std::nullopt, left, top, !through_clip };
    target.set_origin(left, top);
    play_one(list, index, plane);
    target.set_origin(0, 0);
    target.truncate_round_clips(plane.rounds_under);
    target.set_clip(clip);
}

void play(DisplayList const& list, Bitmap& target, Rect part)
{
    std::optional<Rect> const clip = target.clip();
    if (list.reads_around) {
        // Something in the list reads what is painted around it, which a
        // picture painted in part does not hold: the whole is played on a
        // copy, and the part taken from that.
        Bitmap whole(target.width(), target.height());
        whole.blit(target, 0, 0);
        play(list, whole);
        target.set_clip(part);
        target.blit(whole, 0, 0);
        target.set_clip(clip);
        return;
    }
    Plane plane { target, target.round_clip_depth(), std::nullopt, part };
    for (std::size_t at = 0; at < list.items.size();) {
        DisplayList::Item const& item = list.items[at];
        // What does not touch the part is passed over, a group with all it
        // holds.
        if (intersect(item.bounds, part).is_empty()) {
            at = DisplayList::is_group(item.kind) ? list.groups[item.data].end + 1 : at + 1;
            continue;
        }
        at = play_one(list, at, plane);
    }
    target.truncate_round_clips(plane.rounds_under);
    target.set_clip(clip);
}

namespace {

// The page laid over what the target holds.
void paint_page_over(Recorder& target, layout::LayoutResult const& page, float offset_x, float offset_y,
    layout::BackgroundImages const* backgrounds, layout::ScrollOffsets const* scrolls, std::vector<PaintedPicture>* pictures,
    std::vector<Bitmap const*> const* shown_apart, FixedBoxes fixed_boxes, ApartBoxes const* apart)
{
    ViewportFor const viewport(page);
    bool const alone = fixed_boxes == FixedBoxes::Only;
    // The html fragment's own background became the canvas, so it skips
    // itself. A promoted opaque body background repaints the same color over
    // its own box, which is invisible; translucent body backgrounds are the
    // one known double-composite, noted for the reftest era.
    Fragment const* const owner = canvas_background_owner(page);
    Context context { target, offset_x, offset_y, backgrounds, owner, scrolls, page.device_scale, target.clip(), pictures, shown_apart };
    Elisions elisions;
    context.elisions = &elisions;
    context.fixed_boxes = fixed_boxes;
    context.page_root = &page.root;
    context.blends = any_blend(page.root);
    context.apart = context.blends ? nullptr : apart;
    std::unordered_set<Fragment const*> sticky;
    if (fixed_boxes != FixedBoxes::All) {
        for (Fragment const* box : sticky_apart_boxes(page))
            sticky.insert(box);
        context.sticky_apart = &sticky;
    }
    // The canvas takes the whole background of the box that owns it, its
    // pictures included: they cover the surface, sized and placed against
    // the root element's box whichever box they came from.
    if (!alone && owner && owner->style && owner->style->background_images
        && !owner->style->background_images->empty()) {
        Rect const whole { 0, 0, target.width(), target.height() };
        paint_background_layers(context, page.root, &whole, owner->style);
    }
    paint_stacking_context(context, page.root, true);
}

}

namespace {

// The sticky boxes no scrolling box is around.
void gather_page_sticky(Fragment const& box, bool root, std::unordered_set<Fragment const*>& out)
{
    if (!root && box.style != nullptr && box.style->position == css::Position::Sticky)
        out.insert(&box);
    if (!root && layout::is_scroll_container(box))
        return;
    for (auto const* list : { &box.children, &box.skipped }) {
        for (Fragment const& child : *list)
            gather_page_sticky(child, false, out);
    }
}

}

std::vector<Fragment const*> sticky_apart_boxes(layout::LayoutResult const& page)
{
    std::vector<Fragment const*> boxes;
    if (!page.root.style)
        return boxes;
    std::unordered_set<Fragment const*> page_sticky;
    gather_page_sticky(page.root, true, page_sticky);
    if (page_sticky.empty())
        return boxes;
    // Of those, the ones that paint at the root's own level, as
    // paint_opaque_context gathers its layers: the only ones it can leave
    // out or paint alone.
    DisplayList unused;
    Recorder scratch(unused, 1, 1, std::nullopt);
    Context context { scratch, 0, 0, nullptr, nullptr, nullptr, page.device_scale, std::nullopt, nullptr, nullptr };
    std::vector<Layer> positioned;
    std::vector<Layer> bars;
    Clips const none { std::nullopt, {} };
    collect_positioned(context, page.root, none, none, positioned, bars);
    for (Layer const& layer : positioned) {
        if (layer.box->z_index >= 0 && page_sticky.contains(layer.box))
            boxes.push_back(layer.box);
    }
    return boxes;
}

namespace {

struct Signer {
    int band_rows = 128;
    int first_band = 0;
    std::unordered_map<dom::Element const*, std::uint64_t> const& stamps;
    std::unordered_set<Fragment const*> const& sticky_apart;
    bool carets_shown = true;
    float scroll_y = 0;
    BandSignatures out;
    // The boxes shown apart as planes, and the one being walked: what is in
    // it goes into its own number, measured from its corner (ox, oy).
    std::unordered_map<Fragment const*, std::uint64_t> const* planes = nullptr;
    Fragment const* plane = nullptr;
    float ox = 0;
    float oy = 0;
    // The boxes whose contents are shown apart, and the bands of the one
    // being walked: what is in it goes there, measured from where its
    // contents begin (ox, oy).
    std::unordered_map<Fragment const*, ScrollerBands> const* scrollers = nullptr;
    std::vector<std::uint64_t>* into = nullptr;
    int into_first = 0;
    static std::uint64_t mix(std::uint64_t seed, std::uint64_t value)
    {
        std::uint64_t z = seed + 0x9E3779B97F4A7C15ull + value;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    static std::uint64_t bits(float value)
    {
        std::uint32_t raw = 0;
        std::memcpy(&raw, &value, sizeof raw);
        return raw;
    }
    static std::uint64_t pointer(void const* value) { return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(value)); }
    std::uint64_t stamp(dom::Element const* element) const
    {
        if (element == nullptr)
            return 0;
        auto const found = stamps.find(element);
        return found == stamps.end() ? 0 : found->second;
    }
    static float own_reach(css::ComputedStyle const& style)
    {
        float reach = 0;
        if (style.outline.style != css::BorderStyle::None || style.outline.automatic)
            reach = std::max(reach, style.outline.width + std::fabs(style.outline.offset) + 2);
        for (css::Shadows const* shadows : { style.box_shadow.get(), style.text_shadow.get() }) {
            if (shadows == nullptr)
                continue;
            for (css::Shadow const& shadow : *shadows)
                reach = std::max(reach, std::fabs(shadow.x) + std::fabs(shadow.y) + 2 * shadow.blur + std::fabs(shadow.spread) + 2);
        }
        if (style.border_image) {
            float widest = 0;
            for (float const width : { style.border_top.width, style.border_right.width, style.border_bottom.width, style.border_left.width })
                widest = std::max(widest, width);
            for (css::BorderImage::Measure const& out : style.border_image->outset)
                reach = std::max(reach, (out.kind == css::BorderImage::Measure::Kind::Number ? out.number * widest : out.length.value) + 2);
        }
        for (css::FilterList const* filters : { style.filter.get(), style.backdrop_filter.get() }) {
            if (filters == nullptr)
                continue;
            Reach const r = reach_of(*filters);
            reach = std::max(reach, static_cast<float>(std::max({ r.left, r.top, r.right, r.bottom })) + 2);
        }
        return reach;
    }
    // The bands a page rectangle (grown by `reach`, drawn through `through`) touches.
    void put(std::uint64_t hash, float left, float top, float right, float bottom, float reach, css::PlaneTransform const* through, bool apart)
    {
        if (plane != nullptr) {
            out.planes[plane] = mix(out.planes[plane], hash);
            return;
        }
        if (apart) {
            out.apart = mix(out.apart, hash);
            return;
        }
        // The page's bands, or those of the box whose contents are being
        // walked, counted from where its contents begin.
        std::vector<std::uint64_t>& bands = into != nullptr ? *into : out.bands;
        int const first = into != nullptr ? into_first : first_band;
        // (ox and oy are 0 on the page itself; in a box whose contents are
        // walked, a transform is about a point measured the same way.)
        double l = static_cast<double>(left - ox - reach);
        double t = static_cast<double>(top - oy - reach);
        double r = static_cast<double>(right - ox + reach);
        double b = static_cast<double>(bottom - oy + reach);
        if (through != nullptr) {
            double ml = 0, mt = 0, mr = 0, mb = 0;
            if (!through->map_rect(l, t, r - l, b - t, ml, mt, mr, mb)) {
                // Nowhere to say: every band.
                for (std::uint64_t& band : bands)
                    band = mix(band, hash);
                return;
            }
            l = ml, t = mt, r = mr, b = mb;
        }
        if (!(b > t) || !std::isfinite(t) || !std::isfinite(b))
            return;
        double const rows = static_cast<double>(band_rows);
        long long const from = std::max<long long>(0, static_cast<long long>(std::floor(t / rows)) - first);
        long long const to = std::min<long long>(static_cast<long long>(bands.size()) - 1, static_cast<long long>(std::floor((b - 1e-3) / rows)) - first);
        for (long long index = from; index <= to; ++index)
            bands[static_cast<std::size_t>(index)] = mix(bands[static_cast<std::size_t>(index)], hash);
    }
    // put() for a box whose paint in a band reads only the part of it
    // there and its edges near it: each band takes the box's rows within
    // its own (grown by the reach), so a box growing far below a band
    // leaves the band as it was.
    void put_clipped(std::uint64_t hash, float left, float top, float right, float bottom, float reach, bool apart)
    {
        if (plane != nullptr) {
            out.planes[plane] = mix(mix(out.planes[plane], hash), bits(top - oy) << 32 | bits(bottom - oy));
            return;
        }
        if (apart) {
            out.apart = mix(mix(out.apart, hash), bits(top - oy) << 32 | bits(bottom - oy));
            return;
        }
        std::vector<std::uint64_t>& bands = into != nullptr ? *into : out.bands;
        int const first = into != nullptr ? into_first : first_band;
        // (Measured from where the contents begin, in a box whose contents
        // are walked; from the page's corner otherwise, ox and oy being 0.)
        left -= ox;
        right -= ox;
        top -= oy;
        bottom -= oy;
        float const rows = static_cast<float>(band_rows);
        float const t = top - reach;
        float const b = bottom + reach;
        if (!(b > t) || !std::isfinite(t) || !std::isfinite(b))
            return;
        long long const from = std::max<long long>(0, static_cast<long long>(std::floor(t / rows)) - first);
        long long const to = std::min<long long>(static_cast<long long>(bands.size()) - 1, static_cast<long long>(std::floor((b - 1e-3f) / rows)) - first);
        for (long long index = from; index <= to; ++index) {
            float const band_top = static_cast<float>(index + first) * rows - reach;
            float const band_bottom = static_cast<float>(index + first + 1) * rows + reach;
            std::uint64_t const seen = bits(std::max(top, band_top)) << 32 | bits(std::min(bottom, band_bottom));
            bands[static_cast<std::size_t>(index)] = mix(bands[static_cast<std::size_t>(index)], mix(hash, seen ^ bits(left) << 7 ^ bits(right) << 21));
        }
    }
    // Whether a box paints from its whole size (a picture placed or sized
    // by it, a radius of a share of it, what it scrolls, what is cut or
    // masked to it) and not from its part in a band alone.
    static bool paints_from_whole(Fragment const& box, css::PlaneTransform const* through)
    {
        if (through != nullptr || box.transform || box.background_style || box.image || box.control || box.media_controls || box.slice || !box.column_rules.empty()
            || box.elision || layout::is_scroll_container(box))
            return true;
        css::ComputedStyle const* const style = box.style;
        if (style == nullptr)
            return false;
        if ((style->background_images && !style->background_images->empty()) || style->border_image || style->clip_path || style->masked() || style->filter
            || style->backdrop_filter)
            return true;
        for (css::CornerRadius const* corner : { &style->border_top_left_radius, &style->border_top_right_radius,
                 &style->border_bottom_right_radius, &style->border_bottom_left_radius }) {
            if (corner->x.has_percent() || corner->y.has_percent())
                return true;
        }
        return false;
    }
    void walk(Fragment const& box, css::PlaneTransform const* through, float inherited_reach, bool apart)
    {
        // Where the walk is measured from, put back when the box is done.
        float const outer_ox = ox;
        float const outer_oy = oy;
        // A box shown apart as a plane: all of it into its own number, from
        // its own corner, and blind to what moves it — its transform, its
        // opacity (the style as a whole is the host's to watch: the number
        // it gave), and where on the page it stands.
        bool const plane_root = planes != nullptr && plane == nullptr && planes->contains(&box);
        if (plane_root) {
            plane = &box;
            ox = box.x;
            oy = box.y;
            out.planes[&box] = mix(0x51AB5u, planes->at(&box));
            through = nullptr;
            apart = false;
        }
        // What is painted apart with the fixed boxes is measured from the
        // top of the view (oy is the scroll): that is where it is painted.
        bool const was_apart = apart;
        apart = plane == nullptr && (apart || box.fixed || sticky_apart.contains(&box));
        if (apart && !was_apart)
            oy += scroll_y;
        std::optional<css::PlaneTransform> own;
        if (box.transform && !plane_root) {
            css::PlaneTransform const mine = box.transform->about(static_cast<double>(box.x - ox), static_cast<double>(box.y - oy));
            own = through ? *through * mine : mine;
            through = &*own;
        }
        float reach = inherited_reach;
        if (box.style != nullptr)
            reach += own_reach(*box.style);
        // In a plane, what is the root element's own — its box, its
        // anonymous boxes, its words — is not told by the element's stamp
        // or its style's address, which an animation moves at every frame
        // (and a layout made again gives anonymous boxes new styles): the
        // host's number says when the root's style changed in what paints.
        bool const roots_own = plane != nullptr && (box.element == nullptr || box.element == plane->element);
        std::uint64_t h = mix(pointer(box.element), roots_own ? 0 : stamp(box.element));
        h = mix(h, roots_own ? 0 : pointer(box.style));
        // A box whose contents are shown apart: the host's mark in its own
        // number (its bars are painted with the page, where it has scrolled
        // to), and from its words on, everything into its own bands.
        ScrollerBands const* shown_apart = nullptr;
        if (scrollers != nullptr && into == nullptr && plane == nullptr) {
            if (auto const found = scrollers->find(&box); found != scrollers->end()) {
                shown_apart = &found->second;
                h = mix(h, shown_apart->mark);
            }
        }
        bool const whole = paints_from_whole(box, through) || plane != nullptr;
        // What is painted apart, by where it is in the view.
        float const shown_y = box.y - oy;
        h = mix(h, bits(box.x - ox) << 32 | (whole || apart ? bits(shown_y) : 0));
        h = mix(h, bits(box.width) << 32 | (whole ? bits(box.height) : 0));
        h = mix(h, (box.transform && !plane_root ? 1u : 0u) | (box.back_hidden || box.anchor_hidden ? 2u : 0u) | (box.positioned ? 4u : 0u) | (box.stacking_context ? 8u : 0u));
        h = mix(h, static_cast<std::uint64_t>(static_cast<std::int64_t>(box.z_index)));
        h = mix(h, bits(box.scroll_range_x) << 32 | bits(box.scroll_range_y));
        if (box.scroll_least_x < 0 || box.scroll_least_y < 0)
            h = mix(h, bits(box.scroll_least_x) << 32 | bits(box.scroll_least_y));
        if (box.cut_bottom)
            h = mix(h, bits(*box.cut_bottom - oy));
        if (box.background_style)
            h = mix(h, pointer(box.background_style));
        if (box.background)
            h = mix(h, static_cast<std::uint64_t>(box.background->r) << 24 | static_cast<std::uint64_t>(box.background->g) << 16
                    | static_cast<std::uint64_t>(box.background->b) << 8 | box.background->a);
        if (box.slice)
            h = mix(mix(h, bits(box.slice->before) << 32 | bits(box.slice->whole_height) | (box.slice->bare ? 1ull << 63 : 0)),
                (box.slice->across ? 1u : 0u) | (box.slice->backwards ? 2u : 0u));
        for (Fragment::ColumnRule const& rule : box.column_rules)
            h = mix(h, bits(rule.x - ox) ^ bits(rule.top - oy) << 20 ^ bits(rule.bottom - oy) << 40);
        if (box.elision)
            h = mix(h, bits(box.elision->left - (box.elision->swapped ? oy : ox)) << 32 | bits(box.elision->right - (box.elision->swapped ? oy : ox)));
        if (box.image) {
            Fragment::ImageBox const& image = *box.image;
            h = mix(h, pointer(image.bitmap.get()));
            h = mix(h, bits(image.x - ox) << 32 | bits(image.y - oy));
            h = mix(h, bits(image.width) << 32 | bits(image.height));
            if (image.drawn)
                h = mix(h, bits(image.drawn->x - ox) ^ bits(image.drawn->y - oy) << 16 ^ bits(image.drawn->width) << 32 ^ bits(image.drawn->height) << 48);
            h = mix(h, image.video ? 1 : 0);
        }
        if (box.media_controls) {
            h = mix(h, pointer(box.media_controls->view.get()));
            h = mix(h, bits(box.media_controls->x - ox) << 32 | bits(box.media_controls->y - oy));
            h = mix(h, bits(box.media_controls->width) << 32 | bits(box.media_controls->height));
        }
        if (box.control) {
            Fragment::ControlBox const& control = *box.control;
            h = mix(h, static_cast<std::uint64_t>(control.kind) | (control.checked ? 1u << 8 : 0) | (control.focused ? 1u << 9 : 0)
                    | (control.disabled ? 1u << 10 : 0) | (control.contents ? 1u << 11 : 0) | (control.themed ? 1u << 12 : 0)
                    | (control.focused && carets_shown ? 1u << 13 : 0));
            h = mix(h, bits(control.x - ox) << 32 | bits(control.y - oy));
            if (control.text_inset)
                h = mix(h, bits(control.text_inset->first) << 32 | bits(control.text_inset->second) | (control.scrolled ? 1ull << 63 : 0));
            h = mix(h, bits(control.width) << 32 | bits(control.height));
            h = mix(h, control.caret_x ? bits(*control.caret_x) | 1ull << 40 : 0);
            h = mix(h, control.focus_x ? bits(*control.focus_x) | 1ull << 40 : 0);
            if (control.preedit_span)
                h = mix(h, bits(control.preedit_span->first) << 32 | bits(control.preedit_span->second));
            for (auto const* spans : { &control.selected, &control.misspelled, &control.rules, &control.ticks }) {
                h = mix(h, spans->size());
                for (Fragment::ControlBox::Span const& span : *spans)
                    h = mix(h, bits(span.x0) ^ bits(span.x1) << 16 ^ bits(span.top) << 32 ^ bits(span.bottom) << 48);
            }
            h = mix(h, control.grounds.size());
            for (Fragment::ControlBox::Ground const& ground : control.grounds) {
                h = mix(h, bits(ground.box.x0) ^ bits(ground.box.x1) << 16 ^ bits(ground.box.top) << 32 ^ bits(ground.box.bottom) << 48);
                h = mix(h, static_cast<std::uint64_t>(ground.color.r) << 24 | static_cast<std::uint64_t>(ground.color.g) << 16
                        | static_cast<std::uint64_t>(ground.color.b) << 8 | ground.color.a);
            }
            h = mix(h, bits(control.caret_top) << 32 | bits(control.caret_bottom));
            h = mix(h, bits(control.pad_top) << 32 | bits(control.pad_bottom));
            h = mix(h, bits(control.button_width) << 32 | control.line_count << 16 | control.rows_shown);
            h = mix(h, control.first_row << 1 | (control.list ? 1u : 0u));
            h = mix(h, bits(control.position) << 32 | static_cast<std::uint64_t>(control.side) << 16 | static_cast<std::uint64_t>(control.region) << 8
                    | (control.upright ? 1u : 0u) | (control.backwards ? 2u : 0u) | (control.determinate ? 4u : 0u) | (control.indeterminate ? 8u : 0u)
                    | (control.side_shown ? 16u : 0u) | (control.switched ? 32u : 0u));
            if (!control.determinate)
                h = mix(h, bits(control.busy_at));
            h = mix(h, static_cast<std::uint64_t>(control.swatch.r) << 24 | static_cast<std::uint64_t>(control.swatch.g) << 16
                    | static_cast<std::uint64_t>(control.swatch.b) << 8 | control.swatch.a);
            for (Fragment::ControlBox::Part const& part : control.parts) {
                h = mix(h, pointer(part.style.get()) ^ static_cast<std::uint64_t>(part.role));
                h = mix(h, bits(part.box.x0 - ox) << 32 | bits(part.box.x1 - ox));
                h = mix(h, bits(part.box.top - oy) << 32 | bits(part.box.bottom - oy));
            }
            for (Fragment::ControlBox::TextLine const& line : control.lines) {
                h = mix(h, line.from << 32 | line.to);
                h = mix(h, bits(line.top) << 32 | bits(line.bottom));
                for (float const stop : line.stops)
                    h = mix(h, bits(stop));
            }
        }
        // Its lines move with its words when it scrolls: for a box whose
        // contents are shown apart they are told with those, from where the
        // contents begin.
        std::uint64_t lines_apart = 0;
        for (Fragment::LineBox const& line : box.lines) {
            float const from = shown_apart != nullptr ? shown_apart->origin_y : oy;
            std::uint64_t const said = bits(line.baseline - from) ^ bits(line.top - from) << 16 ^ bits(line.bottom - from) << 32 ^ bits(line.left_inset) << 48
                ^ bits(line.right_inset);
            if (shown_apart != nullptr)
                lines_apart = mix(lines_apart, said);
            else
                h = mix(h, said);
        }
        float left = box.x;
        float top = box.y;
        float right = box.x + box.width;
        float bottom = box.y + box.height;
        if (box.image) {
            left = std::min(left, box.image->x);
            top = std::min(top, box.image->y);
            right = std::max(right, box.image->x + box.image->width);
            bottom = std::max(bottom, box.image->y + box.image->height);
        }
        if (plane != nullptr)
            out.planes[plane] = mix(out.planes[plane], h);
        else if (apart)
            out.apart = mix(out.apart, h);
        else if (whole)
            put(h, left, top, right, bottom, reach + 2, through, apart);
        else
            put_clipped(h, left, top, right, bottom, reach + 2, apart);
        if (shown_apart != nullptr) {
            std::vector<std::uint64_t>& bands = out.scrollers[&box];
            bands.assign(static_cast<std::size_t>(std::max(0, shown_apart->band_count)), mix(mix(0x51AB5u, shown_apart->seed), lines_apart));
            into = &bands;
            into_first = shown_apart->first_band;
            ox = shown_apart->origin_x;
            oy = shown_apart->origin_y;
            through = nullptr;
        }
        for (layout::TextRun const& run : box.runs) {
            float const size = run.style ? run.style->font_size : 16.0f;
            bool const roots_words = plane != nullptr && (run.element == nullptr || run.element == plane->element);
            std::uint64_t r = mix(pointer(run.element), roots_words ? 0 : stamp(run.element));
            r = mix(r, roots_words ? 0 : pointer(run.style));
            // (A plane's words are told by what they say and where: the
            // shaping is made again with every layout, the same each time.)
            r = mix(r, plane != nullptr ? 0 : pointer(run.fonts));
            r = mix(r, bits(run.x - ox) << 32 | bits(run.baseline_y - oy));
            r = mix(r, bits(run.width) << 32 | bits(run.root_shift));
            r = mix(r, plane != nullptr ? 0 : pointer(run.shaped.get()));
            r = mix(r, static_cast<std::uint64_t>(run.mode) | (run.swapped ? 1u << 8 : 0) | (run.placeholder ? 1u << 9 : 0) | static_cast<std::uint64_t>(run.line) << 16);
            for (char32_t const c : run.text)
                r = mix(r, c);
            if (run.decor) {
                for (auto const* const list : { &run.decor->skips, &run.decor->drawn }) {
                    for (layout::RunDecor::Stretch const& stretch : *list)
                        r = mix(r, bits(stretch.from) << 32 | bits(stretch.to));
                }
                Color const behind = run.decor->behind;
                r = mix(r, static_cast<std::uint64_t>(behind.r) << 32 | static_cast<std::uint64_t>(behind.g) << 24
                        | static_cast<std::uint64_t>(behind.b) << 16 | static_cast<std::uint64_t>(behind.a) << 8 | (run.decor->behind_under_shadows ? 1u : 0u));
            }
            float const run_reach = reach + (run.style ? own_reach(*run.style) : 0) + size;
            // Sideways runs reach along the other axis: the box around them is the bound.
            if (run.mode != css::WritingMode::HorizontalTb)
                put(r, box.x, box.y, box.x + box.width, box.y + box.height, run_reach, through, apart);
            else
                put(r, run.x, run.baseline_y - size, run.x + run.width, run.baseline_y + size * 0.5f, run_reach, through, apart);
        }
        // What a filter blurs spreads its descendants' ink as far.
        float inner = inherited_reach;
        if (box.style != nullptr && box.style->filter) {
            Reach const r = reach_of(*box.style->filter);
            inner += static_cast<float>(std::max({ r.left, r.top, r.right, r.bottom }));
        }
        for (auto const* list : { &box.children, &box.skipped }) {
            for (Fragment const& child : *list)
                walk(child, through, inner, apart);
        }
        if (plane_root)
            plane = nullptr;
        if (shown_apart != nullptr)
            into = nullptr;
        ox = outer_ox;
        oy = outer_oy;
    }
};

}

BandSignatures band_signatures(layout::LayoutResult const& page, int band_rows, int first_band, int band_count,
    std::unordered_map<dom::Element const*, std::uint64_t> const& stamps, std::unordered_set<Fragment const*> const& sticky_apart,
    bool carets_shown, float scroll_y, std::unordered_map<Fragment const*, std::uint64_t> const* planes,
    std::unordered_map<Fragment const*, ScrollerBands> const* scrollers)
{
    Signer signer { band_rows, first_band, stamps, sticky_apart, carets_shown, scroll_y, {}, planes, nullptr, 0, 0, scrollers };
    signer.out.bands.assign(static_cast<std::size_t>(std::max(0, band_count)), 0x51AB5u);
    std::optional<css::PlaneTransform> around;
    if (page.root.transform)
        around = page.root.transform->about(static_cast<double>(page.root.x), static_cast<double>(page.root.y));
    // The page's own: what every band shows behind the boxes.
    std::uint64_t const canvas = Signer::mix(page.canvas_background.r | page.canvas_background.g << 8 | page.canvas_background.b << 16
            | static_cast<std::uint64_t>(page.canvas_background.a) << 24,
        Signer::bits(page.device_scale) | (page.vertical ? 1ull << 40 : 0));
    for (std::uint64_t& band : signer.out.bands)
        band = Signer::mix(band, canvas);
    signer.out.apart = Signer::mix(signer.out.apart, canvas);
    signer.walk(page.root, nullptr, 0, false);
    (void)around;
    return std::move(signer.out);
}

FixedApart fixed_apart(layout::LayoutResult const& page, std::unordered_set<Fragment const*> const* sticky_apart)
{
    if (!page.root.style)
        return FixedApart::None;
    if (any_fixed_background(page.root))
        return FixedApart::Tangled;
    // The root's positioned layers in the order they paint, as
    // paint_opaque_context gathers them.
    DisplayList unused;
    Recorder scratch(unused, 1, 1, std::nullopt);
    Context context { scratch, 0, 0, nullptr, nullptr, nullptr, page.device_scale, std::nullopt, nullptr, nullptr };
    std::vector<Layer> positioned;
    std::vector<Layer> bars;
    Clips const none { std::nullopt, {} };
    collect_positioned(context, page.root, none, none, positioned, bars);
    put_in_tree_order(positioned);
    std::stable_sort(positioned.begin(), positioned.end(),
        [](Layer const& a, Layer const& b) { return a.box->z_index < b.box->z_index; });
    std::unordered_set<Fragment const*> found;
    if (sticky_apart == nullptr) {
        for (Fragment const* box : sticky_apart_boxes(page))
            found.insert(box);
    }
    std::unordered_set<Fragment const*> const& sticky = sticky_apart != nullptr ? *sticky_apart : found;
    // A box that paints over a fixed one is tangled with it only where the
    // two can meet: the page moves up and down under the fixed boxes, so
    // what shares no column with one never comes under it.
    std::vector<std::pair<float, float>> columns;
    auto const across = [](Fragment const& box) {
        float left = std::numeric_limits<float>::max();
        float top = left;
        float right = std::numeric_limits<float>::lowest();
        float bottom = right;
        ink_bounds(box, left, top, right, bottom);
        return std::pair<float, float> { left, right };
    };
    for (Layer const& layer : positioned) {
        if (layer.box->z_index < 0)
            continue;
        std::pair<float, float> column = across(*layer.box);
        // Only as wide as what clips it lets show: a box kept for screen
        // readers alone, clipped to nothing, paints over nothing.
        if (layer.clip) {
            column.first = std::max(column.first, static_cast<float>(layer.clip->x));
            column.second = std::min(column.second, static_cast<float>(layer.clip->x + layer.clip->width));
            if (layer.clip->height <= 0)
                column.second = column.first;
        }
        if (column.second <= column.first)
            continue;
        if (layer.box->fixed || sticky.contains(layer.box)) {
            // One that blends with the page under it is painted with it.
            if (layer.box->style && layer.box->style->mix_blend != css::BlendMode::Normal)
                return FixedApart::Tangled;
            columns.push_back(column);
            continue;
        }
        for (std::pair<float, float> const& fixed : columns) {
            if (column.first < fixed.second && fixed.first < column.second) {
                // SASHFOLD_TRACE_FRAMES: which box tangles the fixed ones.
                static bool const traced = [] { char const* const asked = std::getenv("SASHFOLD_TRACE_FRAMES"); return asked && *asked && *asked != '0'; }();
                if (traced) {
                    auto const name = [](Fragment const& box) {
                        if (!box.element)
                            return std::string("(anonymous)");
                        dom::Attr const* const classes = box.element->find_attribute("class");
                        return "<" + box.element->local_name() + (classes ? " class=\"" + classes->value.substr(0, 60) + "\"" : std::string()) + ">";
                    };
                    std::cerr << "fixed boxes tangled: " + name(*layer.box) + " z " + std::to_string(layer.box->z_index) + " across "
                            + std::to_string(static_cast<int>(column.first)) + ".." + std::to_string(static_cast<int>(column.second)) + "\n";
                }
                return FixedApart::Tangled;
            }
        }
    }
    return columns.empty() ? FixedApart::None : FixedApart::Apart;
}

CaretsShown::CaretsShown(bool shown)
    : m_was(g_carets_shown)
{
    g_carets_shown = shown;
}

CaretsShown::~CaretsShown()
{
    g_carets_shown = m_was;
}

void draw_gradient(Bitmap& target, css::Gradient const& gradient, float width, float height)
{
    paint_gradient(target, gradient, Area { 0, 0, width, height }, Rect { 0, 0, target.width(), target.height() });
}

}
