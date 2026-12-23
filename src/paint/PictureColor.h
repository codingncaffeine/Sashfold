#pragma once

// A picture's colors brought to the two spaces the engine holds pixels in.
// A page is painted in sRGB; a canvas may hold Display P3 (HTML's
// PredefinedColorSpace). A decoded picture whose file embeds a profile is
// taken to sRGB, and kept in Display P3 beside that (Bitmap::wide) when the
// profile is not sRGB, so that a wide canvas gets the colors sRGB clips.

#include "core/Bitmap.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace sashfold {

enum class PixelSpace : std::uint8_t { Srgb, DisplayP3 };

// The decoded picture of `file`, by the profile the file embeds: its pixels
// to sRGB, and Bitmap::wide set when the profile says more than sRGB does.
// A file with no profile, an sRGB one or one that cannot be read is left
// as it is.
void apply_embedded_color(Bitmap& picture, std::vector<std::uint8_t> const& file);

// `count` RGBA pixels from one space to the other, in place; `premultiplied`
// says the colors are multiplied by alpha, and they are left so. A color the
// target cannot hold is clipped to it.
void convert_pixels(std::uint8_t* rgba, std::size_t count, PixelSpace from, PixelSpace to, bool premultiplied);

}
