#pragma once

// CSS Color 4 and 5 beyond rgb() and hsl(): the color spaces (lab, lch,
// oklab, oklch, color() with its predefined spaces, hwb), color-mix() and
// light-dark(), parsed to a color in sRGB terms that may lie outside its
// gamut, and that color mapped into the gamut for display (css-color-4
// §13.2, the OKLCH chroma reduction).

#include "core/Bitmap.h"
#include "css/Parser.h"

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>
#include <vector>

namespace sashfold::css {

// A color as sRGB-encoded components that may run past 0..1 (a wide-gamut
// color keeps what sRGB cannot show), and its alpha 0..1.
struct ColorF {
    double r = 0;
    double g = 0;
    double b = 0;
    double alpha = 1;
};

ColorF to_color_f(Color color);

// Into sRGB's gamut by the css-color-4 §13.2 mapping, then to 8 bits.
Color to_display_color(ColorF color);

// Whether the colors being worked out are an element's whose used color
// scheme is dark (css-color-adjust-1 §2): light-dark() gives its second
// color then, and the system colors their dark values. It is the calling
// thread's own, set for the while an element's declarations are applied
// (DarkColors, on the stack) and light at every other time.
bool dark_colors();
class DarkColors {
public:
    explicit DarkColors(bool dark);
    ~DarkColors();
    DarkColors(DarkColors const&) = delete;
    DarkColors& operator=(DarkColors const&) = delete;

private:
    bool m_before;
};

// lab(), lch(), oklab(), oklch(), color(), hwb(), color-mix() and
// light-dark(); `nested` parses a color argument (any color syntax).
// Nullopt for a function that is none of them or a value it does not take.
std::optional<ColorF> parse_color_function(FunctionValue const& function,
    std::function<std::optional<ColorF>(ComponentValue const&)> const& nested);

// A color in the terms a color function writes colors in, for the keywords
// of its relative form (css-color-5 §4.1): `l`, `c` and `h` of an oklch().
// `space` is the space color() names. Nullopt for a function that has no
// relative form.
struct ColorChannels {
    std::array<std::string_view, 3> names;
    std::array<double, 3> values {};
};
std::optional<ColorChannels> channels_of(std::string_view function, std::string_view space, ColorF const& color);

// The same functions with their channels written out of another color's and
// worked to numbers, rgb() and hsl() too: nothing is held to sRGB.
std::optional<ColorF> parse_relative_color(std::string_view function, std::vector<ComponentValue const*> const& items);

// Whether parse_color_function answers for this name.
bool is_color_space_function(std::string_view name);

// A <color-interpolation-method> (css-color-4 §12): the space colors are
// mixed in, and for a polar one how the hue goes round.
enum class InterpolationSpace : std::uint8_t {
    Srgb,
    SrgbLinear,
    DisplayP3,
    A98Rgb,
    ProphotoRgb,
    Rec2020,
    XyzD50,
    XyzD65,
    Lab,
    Lch,
    Oklab,
    Oklch,
    Hsl,
    Hwb,
};
enum class HueInterpolation : std::uint8_t { Shorter, Longer, Increasing, Decreasing };
struct InterpolationMethod {
    InterpolationSpace space = InterpolationSpace::Srgb;
    HueInterpolation hue = HueInterpolation::Shorter;
};

// `in <space> [<hue-method> hue]?` starting at items[at]; on success `at`
// is past it. Nullopt (and `at` unmoved) when the items there are not one.
std::optional<InterpolationMethod> parse_interpolation_method(std::vector<ComponentValue const*> const& items,
    std::size_t& at);

// Whether a color value is written in a syntax past the legacy sRGB ones
// (css-color-4 §12.2): then gradients mix in OKLab by default.
bool is_non_legacy_color(ComponentValue const& value);

// The color `t` of the way from `a` to `b`, mixed premultiplied in the
// method's space (css-color-4 §12.3), in sRGB terms.
ColorF interpolate_colors(ColorF a, ColorF b, double t, InterpolationMethod method);

}
