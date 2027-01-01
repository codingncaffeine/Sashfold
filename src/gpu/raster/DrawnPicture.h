#pragma once

// A part of a page's painting drawn on the GPU by the page's own thread, as
// a layer of the window's frame: the recorded list it is of, and where the
// GPU has it. Who needs its pixels on the processor all the same (the
// compositor in software, a picture of the page someone asks for) has them
// from software(), played from the list the first time they are asked for.
//
// Who draws it is the window's to say: it offers a painter on the GPU it
// puts its frames together on (set_page_painter), and a page's thread that
// finds one records its bands and has them drawn there, before it says them.
// So the window's thread never waits for a page to be painted.

#include "core/Bitmap.h"
#include "gpu/YuvPicture.h"
#include "paint/DisplayList.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace sashfold::gpu::raster {

// A stretch of a page recorded once, for the pictures drawn of its parts.
class Recording {
public:
    // `background` is under all of it.
    Recording(paint::DisplayList list, Color background)
        : m_list(std::move(list))
        , m_background(background)
    {
    }
    paint::DisplayList const& list() const { return m_list; }
    // All of it, by the software player; made once, on whichever thread asks.
    std::shared_ptr<Bitmap const> software() const;

private:
    paint::DisplayList const m_list;
    Color const m_background;
    mutable std::mutex m_mutex;
    mutable std::shared_ptr<Bitmap const> m_software;
};

// A picture on a GPU, which is that device's until this is let go.
struct OnGpu {
    OnGpu() = default;
    OnGpu(OnGpu const&) = delete;
    OnGpu& operator=(OnGpu const&) = delete;
    virtual ~OnGpu() = default;
    void const* device = nullptr; // gpu::vulkan::Device
    std::uint64_t view = 0; // VkImageView, ready to be read by a shader
    // How another device of the same GPU takes it over; null when it was
    // drawn for its own device only.
    std::shared_ptr<SharedImage const> shared;
};

class DrawnPicture {
public:
    DrawnPicture(std::shared_ptr<Recording const> recording, Rect part, std::shared_ptr<OnGpu const> on_gpu)
        : m_recording(std::move(recording))
        , m_part(part)
        , m_on_gpu(std::move(on_gpu))
    {
    }
    // One that came from another process: how it was painted is not known
    // here, and its pixels are read back from the GPU when asked for.
    DrawnPicture(int width, int height, std::shared_ptr<OnGpu const> on_gpu)
        : m_part { 0, 0, width, height }
        , m_on_gpu(std::move(on_gpu))
    {
    }
    int width() const { return m_part.width; }
    int height() const { return m_part.height; }
    std::shared_ptr<OnGpu const> const& on_gpu() const { return m_on_gpu; }
    std::shared_ptr<Bitmap const> software() const;

private:
    std::shared_ptr<Recording const> m_recording;
    Rect m_part;
    std::shared_ptr<OnGpu const> m_on_gpu;
    mutable std::mutex m_mutex;
    mutable std::shared_ptr<Bitmap const> m_software;
};

// Draws parts of lists on a GPU, for any thread.
class PagePainter {
public:
    PagePainter() = default;
    PagePainter(PagePainter const&) = delete;
    PagePainter& operator=(PagePainter const&) = delete;
    virtual ~PagePainter() = default;
    // Null when it cannot: the part is then the software player's.
    virtual std::shared_ptr<OnGpu const> draw(paint::DisplayList const& list, Rect part) = 0;
    // What a picture it drew holds, its colors premultiplied, for a check
    // of it against the software player; false when it cannot say.
    virtual bool read_back(OnGpu const& /*picture*/, Bitmap& /*into*/) { return false; }
};

// Reads pictures another device drew (OnGpu::shared), for any thread.
class PixelFetcher {
public:
    PixelFetcher() = default;
    PixelFetcher(PixelFetcher const&) = delete;
    PixelFetcher& operator=(PixelFetcher const&) = delete;
    virtual ~PixelFetcher() = default;
    // Null when it cannot.
    virtual std::shared_ptr<Bitmap const> fetch(SharedImage const& image) = 0;
    // The planes of a video's frame that a decoder left on the GPU, cut to
    // the frame; false when it cannot.
    virtual bool fetch(SharedPlanes const& planes, YuvPicture const& frame, std::vector<std::uint8_t>& luma, std::vector<std::uint8_t>& chroma) = 0;
};

// The window's, none when it draws no layers on a GPU.
void set_pixel_fetcher(std::shared_ptr<PixelFetcher> fetcher);
std::shared_ptr<PixelFetcher> pixel_fetcher();

// The painter the window offers, none when it draws no layers on a GPU.
void set_page_painter(std::shared_ptr<PagePainter> painter);
std::shared_ptr<PagePainter> page_painter();

}
