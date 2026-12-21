#pragma once

// The formats of WebGL's textures and renderbuffers: what each internal
// format is kept as on the device, which pairs of format and type a page
// may hand its pixels in, whether it can be drawn into or filtered, and
// the conversions between a page's pixels and the device's — packing,
// unpacking, flipping, and multiplying or dividing by alpha.

#include "gpu/gl/Constants.h"
#include "gpu/vulkan/VulkanDrawing.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace sashfold::gpu::gl {

// What a channel holds.
enum class Numeric : std::uint8_t {
    UNorm,
    SNorm,
    Float,
    Int,
    UInt,
};

// How a format with fewer channels than the device's picture is read back
// by a sampler.
enum class Swizzle : std::uint8_t {
    None,
    Luminance, // (r, r, r, 1)
    Alpha, // (0, 0, 0, r)
    LuminanceAlpha, // (r, r, r, g)
};

struct FormatInfo {
    GLenum internal = 0; // the sized format, or the unsized one a page named
    GLenum type = 0; // for an unsized format, the type it was given with
    GLenum format = 0; // the format of pixels handed to it
    vk::VkFormat vk = 0; // what it is kept as
    Numeric numeric = Numeric::UNorm;
    std::uint8_t channels = 4; // that the format has: 3 for RGB kept as RGBA
    std::uint8_t bits[4] = { 0, 0, 0, 0 }; // red, green, blue, alpha
    std::uint8_t depth_bits = 0;
    std::uint8_t stencil_bits = 0;
    bool renderable = false; // as the specification has it, extensions aside
    bool filterable = false;
    bool renderable_with_float_extension = false;
    bool srgb = false;
    Swizzle swizzle = Swizzle::None;
    GLenum types[3] = { 0, 0, 0 }; // the types pixels for it may come in
    // A compressed format: its blocks.
    std::uint8_t block_width = 0;
    std::uint8_t block_height = 0;
    std::uint8_t block_bytes = 0;

    bool is_depth_stencil() const { return depth_bits != 0 || stencil_bits != 0; }
    bool is_integer() const { return numeric == Numeric::Int || numeric == Numeric::UInt; }
    bool is_float() const { return numeric == Numeric::Float; }
    bool is_compressed() const { return block_bytes != 0; }
    bool has_alpha() const { return bits[3] != 0; }
    bool accepts(GLenum format_given, GLenum type_given) const;
};

// The alpha an empty picture of a format has, as ImageShape::clear_alpha
// has it: one for a color format without alpha, which may be kept as one
// with it.
inline std::uint8_t empty_alpha(FormatInfo const& info)
{
    if (info.is_depth_stencil() || info.is_compressed() || info.swizzle != Swizzle::None || info.bits[3] != 0)
        return 0;
    return info.is_integer() ? 2 : 1;
}

// A sized internal format (RGBA8, DEPTH24_STENCIL8, ...), or null.
FormatInfo const* sized_format(GLenum internal);
// An unsized format with its type (RGBA with UNSIGNED_BYTE, LUMINANCE with
// FLOAT, ...), or null when the pair is not one.
FormatInfo const* unsized_format(GLenum format, GLenum type);
// A compressed format, or null.
FormatInfo const* compressed_format(GLenum internal);

// How many bytes a texel of a device format takes; 0 for a compressed one.
std::size_t texel_bytes(vk::VkFormat format);
// The aspects of a device format.
vk::VkFlags aspects_of(vk::VkFormat format);

// Whether `format` and `type` are a pair pixels can come in at all (ES 3.0
// table 3.2's columns, and WebGL 1's), and how many bytes one takes.
bool is_pixel_format(GLenum format);
bool is_pixel_type(GLenum type);
std::size_t client_pixel_bytes(GLenum format, GLenum type);

// The pixel store parameters, as pixelStorei sets them.
struct PixelStore {
    int unpack_alignment = 4;
    int unpack_row_length = 0;
    int unpack_skip_rows = 0;
    int unpack_skip_pixels = 0;
    int unpack_skip_images = 0;
    int unpack_image_height = 0;
    bool unpack_flip_y = false;
    bool unpack_premultiply_alpha = false;
    GLenum unpack_colorspace_conversion = GL_BROWSER_DEFAULT_WEBGL;
    int pack_alignment = 4;
    int pack_row_length = 0;
    int pack_skip_rows = 0;
    int pack_skip_pixels = 0;
};

// Where a rectangle (or box) of client pixels lies in the bytes a page
// handed over: the stride of a row and of an image, the first byte, and how
// many bytes the page must have given. False when the sizes overflow.
struct ClientLayout {
    std::size_t pixel = 0;
    std::size_t row_stride = 0;
    std::size_t image_stride = 0;
    std::size_t first = 0;
    std::size_t needed = 0;
};
bool unpack_layout(PixelStore const& store, GLenum format, GLenum type, int width, int height, int depth, ClientLayout& out);
bool pack_layout(PixelStore const& store, GLenum format, GLenum type, int width, int height, ClientLayout& out);

// What is done to pixels on their way in.
struct Conversion {
    bool flip_y = false;
    // Multiply the colors by alpha, or divide them by it: what
    // UNPACK_PREMULTIPLY_ALPHA_WEBGL asks against how the source has them.
    bool premultiply = false;
    bool unpremultiply = false;
};

// A box of client pixels made into the device's texels for `info`, kept as
// `kept` (the device format the context chose for it). `source` starts at
// the box's first pixel with the strides of `layout`; `out` is tightly
// packed, row after row, image after image.
void unpack_pixels(FormatInfo const& info, vk::VkFormat kept, GLenum format, GLenum type, std::uint8_t const* source, ClientLayout const& layout,
    int width, int height, int depth, Conversion conversion, std::uint8_t* out);

// Texels read back from the device made into client pixels: `texels` is
// tightly packed rows of `kept`; `out` gets `width` pixels a row with the
// row stride of `layout`. `opaque` forces alpha to one (a format with no
// alpha, kept as one that has it).
void pack_pixels(vk::VkFormat kept, Numeric numeric, bool opaque, std::uint8_t const* texels, int width, int height, GLenum format, GLenum type,
    std::size_t row_stride, std::uint8_t* out);

}
