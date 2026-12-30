#include "css/ColorInput.h"

#include "css/ColorSpaces.h"
#include "css/StyleResolver.h"

#include <cmath>
#include <cstdio>

namespace sashfold::css {

namespace {

std::string component(double value)
{
    char text[32];
    std::snprintf(text, sizeof text, "%.6f", value);
    std::string out = text;
    while (out.back() == '0')
        out.pop_back();
    if (out.back() == '.')
        out.pop_back();
    return out == "-0" ? "0" : out;
}

}

std::string color_well_value(std::string_view text, bool alpha, bool display_p3)
{
    ColorF color = parse_color_text_wide(text).value_or(ColorF {});
    if (!alpha && !display_p3) {
        color.alpha = 1;
        Color const shown = to_display_color(color);
        char hex[8];
        std::snprintf(hex, sizeof hex, "#%02x%02x%02x", static_cast<unsigned>(shown.r), static_cast<unsigned>(shown.g), static_cast<unsigned>(shown.b));
        return hex;
    }
    double channels[3] = { color.r, color.g, color.b };
    if (display_p3) {
        if (std::optional<ColorChannels> const wide = channels_of("color", "display-p3", color)) {
            for (int i = 0; i < 3; ++i)
                channels[i] = wide->values[static_cast<std::size_t>(i)];
        }
    }
    std::string out = display_p3 ? "color(display-p3" : "color(srgb";
    for (double const channel : channels)
        out += " " + component(channel);
    if (alpha && color.alpha < 1)
        out += " / " + component(color.alpha);
    return out + ")";
}

Color color_well_color(std::string_view value)
{
    return to_display_color(parse_color_text_wide(value).value_or(ColorF {}));
}

}
