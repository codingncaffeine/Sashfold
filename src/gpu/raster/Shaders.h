#pragma once

// The shaders a display list is drawn with on the GPU, as SPIR-V put
// together here (gpu/Spirv.h). Everything drawn is a rectangle: its corners
// come from the compositor's own vertex shader (gpu/Shaders.h), and its
// pixels are a color, or a picture's times a color — a glyph's coverage
// from the atlas times its ink, a picture times one — each faded by how
// much of the pixel the rounded clips in force leave, read from a picture
// of that coverage. Colors are premultiplied by their alpha throughout.

#include <cstdint>
#include <vector>

namespace sashfold::gpu::raster {

// What both stages are handed for each rectangle, as the shaders'
// push-constant block lays it out. The vertex shader reads the first three.
struct Constants {
    float dest[4]; // left, top, right, bottom, in clip space (-1 to 1)
    float source[4]; // the same corners in the picture, 0 to 1
    float color[4]; // multiplies the picture's pixels; or the fill
    // The clip's coverage picture: the target pixel its corner stands at,
    // and one over its size. All zero reads its first pixel everywhere,
    // which for no clip at all is a picture of one white pixel.
    float clip[4];
};
static_assert(sizeof(Constants) == 64);

// The picture's pixel (set 0) times the color times the clip's coverage
// (set 1).
std::vector<std::uint32_t> picture_fragment_shader();
// The color times the clip's coverage (set 1).
std::vector<std::uint32_t> fill_fragment_shader();

}
