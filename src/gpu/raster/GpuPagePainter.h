#pragma once

// A page painter (DrawnPicture.h) on the GPU device the window's compositor
// has: one rasterizer and its caches for every page, used by one thread at a
// time. The device's queue is the two's in turn.

#include "gpu/raster/DrawnPicture.h"
#include "gpu/raster/Rasterizer.h"

#include <memory>

namespace sashfold::gpu::raster {

std::shared_ptr<PagePainter> make_page_painter(std::shared_ptr<Device const> device);

}
