#include "gpu/raster/VulkanPagePainter.h"

#include "gpu/MadePictures.h"
#include "gpu/raster/Rasterizer.h"

#include <algorithm>
#include <iostream>
#include <mutex>
#include <string>

namespace sashfold::gpu::raster {

namespace {

class VulkanPagePainter final : public PagePainter, public std::enable_shared_from_this<VulkanPagePainter> {
public:
    VulkanPagePainter(std::shared_ptr<vulkan::Device const> device, bool apart)
        : m_device(std::move(device))
        , m_apart(apart)
    {
    }

    std::shared_ptr<OnGpu const> draw(paint::DisplayList const& list, Rect part) override;
    bool read_back(OnGpu const& picture, Bitmap& into) override;

    void let_go(Rasterizer::Picture* picture)
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        if (m_rasterizer)
            m_rasterizer->destroy_picture(picture);
    }

private:
    std::shared_ptr<vulkan::Device const> m_device;
    bool const m_apart; // the compositor is on another device
    std::mutex m_mutex;
    std::unique_ptr<Rasterizer> m_rasterizer; // made at the first page drawn, on that page's thread
    bool m_failed = false;
};

struct Drawn final : OnGpu {
    std::shared_ptr<VulkanPagePainter> painter;
    Rasterizer::Picture* picture = nullptr;
    ~Drawn() override
    {
        if (painter && picture)
            painter->let_go(picture);
    }
};

std::shared_ptr<OnGpu const> VulkanPagePainter::draw(paint::DisplayList const& list, Rect part)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    if (m_failed || part.is_empty() || static_cast<std::uint32_t>(std::max(part.width, part.height)) > m_device->largest_picture())
        return nullptr;
    std::string error;
    if (!m_rasterizer)
        m_rasterizer = Rasterizer::create(*m_device, error);
    std::shared_ptr<SharedImage const> memory;
    if (m_apart && m_rasterizer) {
        memory = made_pictures()->image(*m_device->identity(), part.width, part.height);
        if (!memory)
            return nullptr; // the window has no room for it now
    }
    Rasterizer::Picture* const picture = !m_rasterizer ? nullptr
        : memory ? m_rasterizer->make_picture_in(std::move(memory))
                  : m_rasterizer->make_picture(part.width, part.height);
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
    drawn->view = static_cast<std::uint64_t>(Rasterizer::view_of(*picture));
    drawn->shared = Rasterizer::shared_of(*picture);
    drawn->painter = shared_from_this();
    drawn->picture = picture;
    return drawn;
}

bool VulkanPagePainter::read_back(OnGpu const& picture, Bitmap& into)
{
    auto const* const drawn = dynamic_cast<Drawn const*>(&picture);
    std::lock_guard<std::mutex> const lock(m_mutex);
    if (drawn == nullptr || drawn->painter.get() != this || !m_rasterizer || m_failed)
        return false;
    return m_rasterizer->read_back(*drawn->picture, into);
}

}

std::shared_ptr<PagePainter> make_vulkan_page_painter(std::shared_ptr<vulkan::Device const> device)
{
    return std::make_shared<VulkanPagePainter>(std::move(device), false);
}

std::shared_ptr<PagePainter> make_page_painter_apart(std::shared_ptr<vulkan::Device const> device, std::string& error)
{
    if (!device->identity()) {
        error = device->name() + " hands no pictures over";
        return nullptr;
    }
    return std::make_shared<VulkanPagePainter>(std::move(device), true);
}

}
