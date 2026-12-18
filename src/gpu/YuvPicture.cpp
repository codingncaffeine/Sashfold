#include "gpu/YuvPicture.h"

#include <algorithm>
#include <cmath>

namespace sashfold::gpu {

Bitmap const& YuvPicture::rgba() const
{
    std::call_once(m_once, [this] {
        std::vector<std::uint8_t> pixels(static_cast<std::size_t>(std::max(width, 0)) * static_cast<std::size_t>(std::max(height, 0)) * 4u);
        if (convert) {
            convert(*this, pixels);
        } else {
            // No converter of the maker's: the matrix, each pixel with the
            // color differences of the place that covers it.
            for (int y = 0; y < height; ++y) {
                for (int x = 0; x < width; ++x) {
                    std::size_t const at = static_cast<std::size_t>(y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(x);
                    std::size_t const chroma_at = (static_cast<std::size_t>(std::min(y / 2, chroma_height - 1)) * static_cast<std::size_t>(chroma_width)
                                                      + static_cast<std::size_t>(std::min(x / 2, chroma_width - 1)))
                        * 2u;
                    float const sample[4] = { static_cast<float>(luma[at]) / 255.0f, static_cast<float>(chroma[chroma_at]) / 255.0f,
                        static_cast<float>(chroma[chroma_at + 1]) / 255.0f, 1.0f };
                    for (std::size_t c = 0; c < 3; ++c) {
                        float value = 0;
                        for (std::size_t i = 0; i < 4; ++i)
                            value += to_rgb[c][i] * sample[i];
                        pixels[at * 4 + c] = static_cast<std::uint8_t>(std::lround(std::clamp(value, 0.0f, 1.0f) * 255.0f));
                    }
                    pixels[at * 4 + 3] = 255;
                }
            }
        }
        m_rgba = Bitmap(width, height, std::move(pixels));
    });
    return m_rgba;
}

}
