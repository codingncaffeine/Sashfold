#pragma once

// A page painter (DrawnPicture.h) on a Vulkan device shared with the
// window's compositor: one rasterizer and its caches for every page, used
// by one thread at a time. The device's queue is the two's in turn
// (vulkan::Device::submit).

#include "gpu/raster/DrawnPicture.h"
#include "gpu/vulkan/Device.h"

#include <memory>

namespace sashfold::gpu::raster {

std::shared_ptr<PagePainter> make_vulkan_page_painter(std::shared_ptr<vulkan::Device const> device);

}
