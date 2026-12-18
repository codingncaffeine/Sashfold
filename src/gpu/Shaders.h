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

// The same for a video's frame as it was decoded: after the quad's three,
// the rows that make red, green and blue of (Y, Cb, Cr, 1), and the part of
// the planes that is the picture (left, top, right and bottom, at the
// centers of its outermost pixels). `color` is how far right the color
// differences' coordinate is moved from luma's, then how much further in
// from each side theirs is kept, across and down.
struct YuvConstants {
    QuadConstants quad;
    float to_rgb[3][4];
    float within[4];
};
static_assert(sizeof(YuvConstants) == 112);

std::vector<std::uint32_t> quad_vertex_shader();
// A frame's luma (binding 0) and color differences (binding 1) as RGB.
std::vector<std::uint32_t> yuv_fragment_shader();
// The picture's pixel times the color.
std::vector<std::uint32_t> picture_fragment_shader();
// The color.
std::vector<std::uint32_t> fill_fragment_shader();

}
