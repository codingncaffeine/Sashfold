#pragma once

// CSS Color 4 and 5 beyond rgb() and hsl(): the color spaces (lab, lch,
// oklab, oklch, color() with its predefined spaces, hwb), color-mix() and
// light-dark(), parsed to a color in sRGB terms that may lie outside its
// gamut, and that color mapped into the gamut for display (css-color-4
// §13.2, the OKLCH chroma reduction).

#include "core/Bitmap.h"
#include "css/Parser.h"

#include <functional>
#include <optional>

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

}
