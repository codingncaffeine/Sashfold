// libFuzzer harness for pictures that move: hostile bytes opened as an
// animated GIF, PNG or WebP with a small pixel budget and played frame by
// frame, twice round at most — the composing of each frame onto the canvas
// as the file's own offsets, sizes, disposals and blends say; no crash, no
// sanitizer finding, and a canvas that keeps its size.

#include "core/AnimatedImage.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(std::uint8_t const* data, std::size_t size)
{
    using namespace sashfold;
    constexpr std::size_t max_pixels = 1u << 16;
    std::vector<std::uint8_t> input(data, data + size);
    (void)AnimatedImage::may_move(input);
    std::optional<AnimatedImage> image = AnimatedImage::open(std::move(input), max_pixels);
    if (!image)
        return 0;
    int const width = image->width();
    int const height = image->height();
    if (static_cast<std::size_t>(width) * static_cast<std::size_t>(height) > max_pixels)
        std::abort();
    std::size_t const steps = image->frame_count() > 32 ? 64 : image->frame_count() * 2;
    for (std::size_t step = 0; step < steps; ++step) {
        (void)image->delay_ms();
        if (!image->advance())
            break;
        if (image->width() != width || image->height() != height || image->frame_index() >= image->frame_count())
            std::abort();
    }
    return 0;
}
