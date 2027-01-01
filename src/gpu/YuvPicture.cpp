#include "gpu/YuvPicture.h"

#include "gpu/MadePictures.h"

#include <algorithm>
#include <cmath>

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#endif

namespace sashfold::gpu {

SharedPlanes::~SharedPlanes()
{
    if (from) {
        from->done(luma_number);
        from->done(chroma_number);
    }
#if !defined(_WIN32)
    for (Plane const* plane : { &luma, &chroma }) {
        if (plane->descriptor >= 0)
            ::close(plane->descriptor);
    }
#endif
}

int duplicate_descriptor(int descriptor)
{
#if !defined(_WIN32)
    return descriptor < 0 ? -1 : ::fcntl(descriptor, F_DUPFD_CLOEXEC, 0);
#else
    static_cast<void>(descriptor);
    return -1;
#endif
}

SharedImage::~SharedImage()
{
    if (from)
        from->done(number);
#if !defined(_WIN32)
    if (plane.descriptor >= 0)
        ::close(plane.descriptor);
#endif
}

namespace {

std::mutex g_taker_mutex;
std::optional<DeviceIdentity> g_taker;

}

void set_shared_picture_taker(std::optional<DeviceIdentity> const& taker)
{
    std::lock_guard const lock(g_taker_mutex);
    g_taker = taker;
}

std::optional<DeviceIdentity> shared_picture_taker()
{
    std::lock_guard const lock(g_taker_mutex);
    return g_taker;
}

PixelView YuvPicture::luma_bytes() const
{
    if (!block)
        return { luma.data(), luma.size() };
    std::span<std::uint8_t const> const all = block->bytes();
    std::size_t const size = static_cast<std::size_t>(std::max(width, 0)) * static_cast<std::size_t>(std::max(height, 0));
    return { all.data(), std::min(size, all.size()) };
}

PixelView YuvPicture::chroma_bytes() const
{
    if (!block)
        return { chroma.data(), chroma.size() };
    std::span<std::uint8_t const> const all = block->bytes();
    std::size_t const from = luma_bytes().size();
    std::size_t const size = static_cast<std::size_t>(std::max(chroma_width, 0)) * static_cast<std::size_t>(std::max(chroma_height, 0)) * 2u;
    return { all.data() + from, std::min(size, all.size() - from) };
}

bool YuvPicture::have_planes() const
{
    std::call_once(m_fetch_once, [this] {
        if (block || !luma.empty() || !fetch)
            return;
        // The planes are this picture's own, filled in late: nobody reads
        // them before this returns.
        YuvPicture& self = const_cast<YuvPicture&>(*this);
        std::vector<std::uint8_t> fetched_luma;
        std::vector<std::uint8_t> fetched_chroma;
        if (fetch(*this, fetched_luma, fetched_chroma)) {
            self.luma = std::move(fetched_luma);
            self.chroma = std::move(fetched_chroma);
        }
    });
    return width > 0 && height > 0 && chroma_width > 0 && chroma_height > 0
        && luma_bytes().size() >= static_cast<std::size_t>(width) * static_cast<std::size_t>(height)
        && chroma_bytes().size() >= static_cast<std::size_t>(chroma_width) * static_cast<std::size_t>(chroma_height) * 2u;
}

Bitmap const& YuvPicture::rgba() const
{
    std::call_once(m_once, [this] {
        std::vector<std::uint8_t> pixels(static_cast<std::size_t>(std::max(width, 0)) * static_cast<std::size_t>(std::max(height, 0)) * 4u);
        if (!have_planes()) {
            // Nothing to convert: black, as a video before its first picture.
            for (std::size_t i = 3; i < pixels.size(); i += 4)
                pixels[i] = 255;
        } else if (convert) {
            convert(*this, pixels);
        } else {
            // No converter of the maker's: the matrix, each pixel with the
            // color differences of the place that covers it.
            PixelView const lumas = luma_bytes();
            PixelView const chromas = chroma_bytes();
            for (int y = 0; y < height; ++y) {
                for (int x = 0; x < width; ++x) {
                    std::size_t const at = static_cast<std::size_t>(y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(x);
                    std::size_t const chroma_at = (static_cast<std::size_t>(std::min(y / 2, chroma_height - 1)) * static_cast<std::size_t>(chroma_width)
                                                      + static_cast<std::size_t>(std::min(x / 2, chroma_width - 1)))
                        * 2u;
                    float const sample[4] = { static_cast<float>(lumas[at]) / 255.0f, static_cast<float>(chromas[chroma_at]) / 255.0f,
                        static_cast<float>(chromas[chroma_at + 1]) / 255.0f, 1.0f };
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
