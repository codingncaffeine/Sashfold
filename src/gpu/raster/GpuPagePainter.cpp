#include "gpu/raster/GpuPagePainter.h"

#include "gpu/raster/Rasterizer.h"

#include <algorithm>
#include <iostream>
#include <mutex>
#include <string>

namespace sashfold::gpu::raster {

namespace {

class GpuPagePainter final : public PagePainter, public std::enable_shared_from_this<GpuPagePainter> {
public:
    explicit GpuPagePainter(std::shared_ptr<Device const> device)
        : m_device(std::move(device))
    {
    }

    std::shared_ptr<OnGpu const> draw(paint::DisplayList const& list, Rect part) override;

    void let_go(Rasterizer::Picture* picture)
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        if (m_rasterizer)
            m_rasterizer->destroy_picture(picture);
    }

private:
    std::shared_ptr<Device const> m_device;
    std::mutex m_mutex;
    std::unique_ptr<Rasterizer> m_rasterizer; // made at the first page drawn, on that page's thread
    bool m_failed = false;
};

struct Drawn final : OnGpu {
    std::shared_ptr<GpuPagePainter> painter;
    Rasterizer::Picture* picture = nullptr;
    ~Drawn() override
    {
        if (painter && picture)
            painter->let_go(picture);
    }
};

std::shared_ptr<OnGpu const> GpuPagePainter::draw(paint::DisplayList const& list, Rect part)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    if (m_failed || part.is_empty() || static_cast<std::uint32_t>(std::max(part.width, part.height)) > m_device->largest_picture())
        return nullptr;
    std::string error;
    if (!m_rasterizer)
        m_rasterizer = Rasterizer::create(*m_device, error);
    Rasterizer::Picture* const picture = m_rasterizer ? m_rasterizer->make_picture(part.width, part.height) : nullptr;
    if (!picture || !m_rasterizer->play(list, *picture, part)) {
        // Pages are painted in software from here on, whatever was wrong:
        // a picture that could not be drawn once would fail every frame.
        m_failed = true;
        std::cerr << "sashfold: pages are painted without the GPU: " << (m_rasterizer ? m_rasterizer->error() : error) << "\n";
        if (picture)
            m_rasterizer->destroy_picture(picture);
        return nullptr;
    }
    auto drawn = std::make_shared<Drawn>();
    drawn->device = m_device.get();
#if defined(SASHFOLD_METAL)
    drawn->view = reinterpret_cast<std::uint64_t>(Rasterizer::texture_of(*picture));
#else
    drawn->view = static_cast<std::uint64_t>(Rasterizer::view_of(*picture));
#endif
    drawn->painter = shared_from_this();
    drawn->picture = picture;
    return drawn;
}

}

std::shared_ptr<PagePainter> make_page_painter(std::shared_ptr<Device const> device)
{
    return std::make_shared<GpuPagePainter>(std::move(device));
}

}
