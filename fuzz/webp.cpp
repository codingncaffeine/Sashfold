// libFuzzer harness for the WebP decoder: hostile bytes through decode_webp
// with a small pixel budget, and, read as an animation, through the scan of
// its frames and the decoding of each; no crash, no sanitizer finding, and
// no frame larger than its canvas.

#include "core/Bitmap.h"
#include "core/Webp.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(std::uint8_t const* data, std::size_t size)
{
    using namespace sashfold;
    constexpr std::size_t max_pixels = 1u << 18;
    std::vector<std::uint8_t> const input(data, data + size);
    (void)decode_webp(input, max_pixels);
    std::optional<WebpAnimation> const animation = scan_webp_animation(input, max_pixels);
    if (!animation)
        return 0;
    if (static_cast<std::size_t>(animation->width) * static_cast<std::size_t>(animation->height) > max_pixels)
        std::abort();
    for (std::size_t index = 0; index < std::min<std::size_t>(animation->frames.size(), 16); ++index) {
        WebpFrame const& frame = animation->frames[index];
        if (frame.x < 0 || frame.y < 0 || frame.x + frame.width > animation->width || frame.y + frame.height > animation->height)
            std::abort();
        std::optional<Bitmap> const picture = decode_webp_frame(input, *animation, index);
        if (picture && (picture->width() != frame.width || picture->height() != frame.height))
            std::abort();
    }
    return 0;
}
