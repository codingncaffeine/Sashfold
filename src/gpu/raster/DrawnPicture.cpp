#include "gpu/raster/DrawnPicture.h"

namespace sashfold::gpu::raster {

namespace {

std::mutex s_painter_mutex;
std::shared_ptr<PagePainter> s_painter;
std::mutex s_fetcher_mutex;
std::shared_ptr<PixelFetcher> s_fetcher;

}

std::shared_ptr<Bitmap const> Recording::software() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    if (!m_software) {
        auto whole = std::make_shared<Bitmap>(m_list.width, m_list.height, m_background);
        paint::play(m_list, *whole);
        m_software = std::move(whole);
    }
    return m_software;
}

std::shared_ptr<Bitmap const> DrawnPicture::software() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    if (!m_software && !m_recording) {
        if (std::shared_ptr<PixelFetcher> const fetcher = pixel_fetcher(); fetcher && m_on_gpu && m_on_gpu->shared)
            m_software = fetcher->fetch(*m_on_gpu->shared);
        // (One that cannot be read shows as nothing painted.)
        if (!m_software || m_software->width() != m_part.width || m_software->height() != m_part.height)
            m_software = std::make_shared<Bitmap const>(m_part.width, m_part.height);
    }
    if (!m_software) {
        std::shared_ptr<Bitmap const> const whole = m_recording->software();
        auto part = std::make_shared<Bitmap>(m_part.width, m_part.height);
        part->blit(*whole, -m_part.x, -m_part.y);
        m_software = std::move(part);
    }
    return m_software;
}

void set_pixel_fetcher(std::shared_ptr<PixelFetcher> fetcher)
{
    std::lock_guard<std::mutex> const lock(s_fetcher_mutex);
    std::swap(s_fetcher, fetcher);
}

std::shared_ptr<PixelFetcher> pixel_fetcher()
{
    std::lock_guard<std::mutex> const lock(s_fetcher_mutex);
    return s_fetcher;
}

void set_page_painter(std::shared_ptr<PagePainter> painter)
{
    // The one before is let go outside the lock: it may be the last to hold
    // a device.
    std::lock_guard<std::mutex> const lock(s_painter_mutex);
    std::swap(s_painter, painter);
}

std::shared_ptr<PagePainter> page_painter()
{
    std::lock_guard<std::mutex> const lock(s_painter_mutex);
    return s_painter;
}

}
