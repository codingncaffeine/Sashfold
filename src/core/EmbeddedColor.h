#pragma once

// What a picture file says of its colors beside its pixels: the ICC profile
// it embeds (a PNG's iCCP chunk, a JPEG's APP2 ICC_PROFILE segments, a
// WebP's ICCP chunk), or the color space a PNG names outright by code
// points (its cICP chunk, which goes before any profile). Finding it reads
// the file's structure and none of its pixels.

#include <cstdint>
#include <vector>

namespace sashfold {

struct EmbeddedColor {
    enum class Kind : std::uint8_t {
        None, // nothing said: the samples are sRGB
        Srgb, // said to be sRGB outright
        DisplayP3, // said to be Display P3 outright
        Profile, // `icc` holds the profile
    };
    Kind kind = Kind::None;
    std::vector<std::uint8_t> icc;
};

EmbeddedColor embedded_color(std::vector<std::uint8_t> const& bytes);

}
