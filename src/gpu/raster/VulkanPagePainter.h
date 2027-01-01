#pragma once

// A page painter (DrawnPicture.h) on a Vulkan device shared with the
// window's compositor: one rasterizer and its caches for every page, used
// by one thread at a time. The device's queue is the two's in turn
// (vulkan::Device::submit).

#include "gpu/raster/DrawnPicture.h"
#include "gpu/vulkan/Device.h"

#include <memory>
#include <string>

namespace sashfold::gpu::raster {

std::shared_ptr<PagePainter> make_vulkan_page_painter(std::shared_ptr<vulkan::Device const> device);

// One on a device of its own, as a page's process has: what it draws is left
// for the compositor of the same GPU to take over (OnGpu::shared). Null with
// `error` when the device cannot hand pictures over.
std::shared_ptr<PagePainter> make_page_painter_apart(std::shared_ptr<vulkan::Device const> device, std::string& error);

}
