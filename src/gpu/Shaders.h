#pragma once

// The compositor's shaders, as SPIR-V put together here (gpu/Spirv.h). A
// layer is one rectangle: four corners made from the vertex's number, placed
// and given their part of the picture by the push constants; its pixels are
// the picture's, times a color, or the color alone.

#include <cstdint>
#include <vector>

namespace sashfold::gpu {

// What both stages are handed for each rectangle drawn, as the shaders'
// push-constant block lays it out.
struct QuadConstants {
    float dest[4]; // left, top, right, bottom, in clip space (-1 to 1)
    float source[4]; // the same corners in the picture, 0 to 1
    float color[4]; // multiplies the picture's pixels; or the fill
};
static_assert(sizeof(QuadConstants) == 48);

std::vector<std::uint32_t> quad_vertex_shader();
// The picture's pixel times the color.
std::vector<std::uint32_t> picture_fragment_shader();
// The color.
std::vector<std::uint32_t> fill_fragment_shader();

}
