#pragma once

// A video's picture as its decoder left it: luma at the picture's size, and
// the two color differences at half of it each way, side by side. A
// compositor on the GPU takes it like this — a third of the bytes of the
// same picture in RGBA — and makes the colors in a shader as it scales the
// picture into its place; nothing on the processor converts it.
//
// Who needs the painter's RGBA of it all the same (a canvas that draws the
// video, the compositor in software) asks rgba(), which makes it once.

#include "core/Bitmap.h"

#include <cstdint>
#include <functional>
#include <mutex>
#include <span>
#include <vector>

namespace sashfold::gpu {

struct YuvPicture {
    int width = 0;
    int height = 0;
    int chroma_width = 0;
    int chroma_height = 0;
    std::vector<std::uint8_t> luma; // width * height
    std::vector<std::uint8_t> chroma; // chroma_width * 2 * chroma_height: Cb then Cr for each place
    // Red, green and blue each from (Y, Cb, Cr, 1), samples and colors both
    // counted from 0 to 1.
    float to_rgb[3][4] = { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 } };
    // The same conversion as the decoder's side does it on the processor,
    // into width * height * 4 bytes: the maker's.
    std::function<void(YuvPicture const&, std::span<std::uint8_t>)> convert;

    // The picture in RGBA, made at the first call; from any thread.
    Bitmap const& rgba() const;

private:
    mutable std::once_flag m_once;
    mutable Bitmap m_rgba { 0, 0 };
};

}
