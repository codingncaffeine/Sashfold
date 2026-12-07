#pragma once

// CSS Color 4 and 5 beyond rgb() and hsl(): the color spaces (lab, lch,
// oklab, oklch, color() with its predefined spaces, hwb), color-mix() and
// light-dark(), parsed to a color in sRGB terms that may lie outside its
// gamut, and that color mapped into the gamut for display (css-color-4
// §13.2, the OKLCH chroma reduction).

#include "core/Bitmap.h"
#include "css/Parser.h"

#include <cstdint>
#include <functional>
#include <optional>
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

// lab(), lch(), oklab(), oklch(), color(), hwb(), color-mix() and
// light-dark(); `nested` parses a color argument (any color syntax).
// Nullopt for a function that is none of them or a value it does not take.
std::optional<ColorF> parse_color_function(FunctionValue const& function,
    std::function<std::optional<ColorF>(ComponentValue const&)> const& nested);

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
