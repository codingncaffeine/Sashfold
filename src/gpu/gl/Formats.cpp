#include "gpu/gl/Formats.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace sashfold::gpu::gl {

using namespace vk;

namespace {

constexpr Numeric UN = Numeric::UNorm;
constexpr Numeric SN = Numeric::SNorm;
constexpr Numeric FL = Numeric::Float;
constexpr Numeric SI = Numeric::Int;
constexpr Numeric UI = Numeric::UInt;

FormatInfo color(GLenum internal, GLenum format, VkFormat kept, Numeric numeric, int channels, int r, int g, int b, int a, bool renderable,
    bool filterable, GLenum t0, GLenum t1 = 0, GLenum t2 = 0)
{
    FormatInfo info;
    info.internal = internal;
    info.format = format;
    info.vk = kept;
    info.numeric = numeric;
    info.channels = static_cast<std::uint8_t>(channels);
    info.bits[0] = static_cast<std::uint8_t>(r);
    info.bits[1] = static_cast<std::uint8_t>(g);
    info.bits[2] = static_cast<std::uint8_t>(b);
    info.bits[3] = static_cast<std::uint8_t>(a);
    info.renderable = renderable;
    info.filterable = filterable;
    info.types[0] = t0;
    info.types[1] = t1;
    info.types[2] = t2;
    return info;
}

FormatInfo float_color(GLenum internal, GLenum format, VkFormat kept, int channels, int bits, bool renderable_with_extension, bool filterable,
    GLenum t0, GLenum t1 = 0, GLenum t2 = 0)
{
    FormatInfo info = color(internal, format, kept, FL, channels, bits, channels > 1 ? bits : 0, channels > 2 ? bits : 0, channels > 3 ? bits : 0,
        false, filterable, t0, t1, t2);
    info.renderable_with_float_extension = renderable_with_extension;
    return info;
}

FormatInfo depth(GLenum internal, GLenum format, VkFormat kept, Numeric numeric, int depth_bits, int stencil_bits, GLenum t0, GLenum t1 = 0)
{
    FormatInfo info;
    info.internal = internal;
    info.format = format;
    info.vk = kept;
    info.numeric = numeric;
    info.channels = 1;
    info.depth_bits = static_cast<std::uint8_t>(depth_bits);
    info.stencil_bits = static_cast<std::uint8_t>(stencil_bits);
    info.renderable = true;
    info.types[0] = t0;
    info.types[1] = t1;
    return info;
}

FormatInfo unsized(GLenum format, GLenum type, VkFormat kept, Numeric numeric, int channels, int r, int g, int b, int a, bool renderable,
    bool filterable, Swizzle swizzle = Swizzle::None)
{
    FormatInfo info = color(format, format, kept, numeric, channels, r, g, b, a, renderable, filterable, type);
    info.type = type;
    info.swizzle = swizzle;
    return info;
}

FormatInfo compressed(GLenum internal, VkFormat kept, int block_width, int block_height, int block_bytes, bool alpha, bool srgb)
{
    FormatInfo info;
    info.internal = internal;
    info.format = alpha ? GL_RGBA : GL_RGB;
    info.vk = kept;
    info.channels = alpha ? 4 : 3;
    info.bits[0] = info.bits[1] = info.bits[2] = 8;
    info.bits[3] = alpha ? 8 : 0;
    info.filterable = true;
    info.srgb = srgb;
    info.block_width = static_cast<std::uint8_t>(block_width);
    info.block_height = static_cast<std::uint8_t>(block_height);
    info.block_bytes = static_cast<std::uint8_t>(block_bytes);
    return info;
}

std::vector<FormatInfo> make_sized()
{
    constexpr GLenum UB = GL_UNSIGNED_BYTE, SB = GL_BYTE, US = GL_UNSIGNED_SHORT, SS = GL_SHORT, UL = GL_UNSIGNED_INT, SL = GL_INT,
                     HF = GL_HALF_FLOAT, F = GL_FLOAT;
    std::vector<FormatInfo> t;
    t.reserve(96); // (room for all: g++ 13 misreads the growing as an overflow)
    t.push_back(color(GL_R8, GL_RED, format_r8_unorm, UN, 1, 8, 0, 0, 0, true, true, UB));
    t.push_back(color(GL_R8_SNORM, GL_RED, format_r8_snorm, SN, 1, 8, 0, 0, 0, false, true, SB));
    t.push_back(color(GL_RG8, GL_RG, format_r8g8_unorm, UN, 2, 8, 8, 0, 0, true, true, UB));
    t.push_back(color(GL_RG8_SNORM, GL_RG, format_r8g8_snorm, SN, 2, 8, 8, 0, 0, false, true, SB));
    t.push_back(color(GL_RGB8, GL_RGB, format_r8g8b8a8_unorm, UN, 3, 8, 8, 8, 0, true, true, UB));
    t.push_back(color(GL_RGB8_SNORM, GL_RGB, format_r8g8b8a8_snorm, SN, 3, 8, 8, 8, 0, false, true, SB));
    t.push_back(color(GL_RGB565, GL_RGB, format_r8g8b8a8_unorm, UN, 3, 5, 6, 5, 0, true, true, UB, GL_UNSIGNED_SHORT_5_6_5));
    t.push_back(color(GL_RGBA4, GL_RGBA, format_r8g8b8a8_unorm, UN, 4, 4, 4, 4, 4, true, true, UB, GL_UNSIGNED_SHORT_4_4_4_4));
    t.push_back(color(GL_RGB5_A1, GL_RGBA, format_r8g8b8a8_unorm, UN, 4, 5, 5, 5, 1, true, true, UB, GL_UNSIGNED_SHORT_5_5_5_1,
        GL_UNSIGNED_INT_2_10_10_10_REV));
    t.push_back(color(GL_RGBA8, GL_RGBA, format_r8g8b8a8_unorm, UN, 4, 8, 8, 8, 8, true, true, UB));
    t.push_back(color(GL_RGBA8_SNORM, GL_RGBA, format_r8g8b8a8_snorm, SN, 4, 8, 8, 8, 8, false, true, SB));
    t.push_back(color(GL_RGB10_A2, GL_RGBA, format_a2b10g10r10_unorm, UN, 4, 10, 10, 10, 2, true, true, GL_UNSIGNED_INT_2_10_10_10_REV));
    t.push_back(color(GL_RGB10_A2UI, GL_RGBA_INTEGER, format_a2b10g10r10_uint, UI, 4, 10, 10, 10, 2, true, false,
        GL_UNSIGNED_INT_2_10_10_10_REV));
    t.push_back(color(GL_SRGB8, GL_RGB, format_r8g8b8a8_srgb, UN, 3, 8, 8, 8, 0, false, true, UB));
    t.back().srgb = true;
    t.push_back(color(GL_SRGB8_ALPHA8, GL_RGBA, format_r8g8b8a8_srgb, UN, 4, 8, 8, 8, 8, true, true, UB));
    t.back().srgb = true;
    t.push_back(float_color(GL_R16F, GL_RED, format_r16_sfloat, 1, 16, true, true, HF, F));
    t.push_back(float_color(GL_RG16F, GL_RG, format_r16g16_sfloat, 2, 16, true, true, HF, F));
    t.push_back(float_color(GL_RGB16F, GL_RGB, format_r16g16b16a16_sfloat, 3, 16, false, true, HF, F));
    t.push_back(float_color(GL_RGBA16F, GL_RGBA, format_r16g16b16a16_sfloat, 4, 16, true, true, HF, F));
    t.push_back(float_color(GL_R32F, GL_RED, format_r32_sfloat, 1, 32, true, false, F));
    t.push_back(float_color(GL_RG32F, GL_RG, format_r32g32_sfloat, 2, 32, true, false, F));
    t.push_back(float_color(GL_RGB32F, GL_RGB, format_r32g32b32a32_sfloat, 3, 32, false, false, F));
    t.push_back(float_color(GL_RGBA32F, GL_RGBA, format_r32g32b32a32_sfloat, 4, 32, true, false, F));
    t.push_back(float_color(GL_R11F_G11F_B10F, GL_RGB, format_b10g11r11_ufloat, 3, 11, true, true, GL_UNSIGNED_INT_10F_11F_11F_REV, HF, F));
    t.back().bits[2] = 10;
    t.push_back(float_color(GL_RGB9_E5, GL_RGB, format_e5b9g9r9_ufloat, 3, 9, false, true, GL_UNSIGNED_INT_5_9_9_9_REV, HF, F));
    struct Integer {
        GLenum internal;
        GLenum format;
        VkFormat kept;
        Numeric numeric;
        int channels;
        int bits;
        GLenum type;
    };
    Integer const integers[] = {
        { GL_R8I, GL_RED_INTEGER, format_r8_sint, SI, 1, 8, SB },
        { GL_R8UI, GL_RED_INTEGER, format_r8_uint, UI, 1, 8, UB },
        { GL_R16I, GL_RED_INTEGER, format_r16_sint, SI, 1, 16, SS },
        { GL_R16UI, GL_RED_INTEGER, format_r16_uint, UI, 1, 16, US },
        { GL_R32I, GL_RED_INTEGER, format_r32_sint, SI, 1, 32, SL },
        { GL_R32UI, GL_RED_INTEGER, format_r32_uint, UI, 1, 32, UL },
        { GL_RG8I, GL_RG_INTEGER, format_r8g8_sint, SI, 2, 8, SB },
        { GL_RG8UI, GL_RG_INTEGER, format_r8g8_uint, UI, 2, 8, UB },
        { GL_RG16I, GL_RG_INTEGER, format_r16g16_sint, SI, 2, 16, SS },
        { GL_RG16UI, GL_RG_INTEGER, format_r16g16_uint, UI, 2, 16, US },
        { GL_RG32I, GL_RG_INTEGER, format_r32g32_sint, SI, 2, 32, SL },
        { GL_RG32UI, GL_RG_INTEGER, format_r32g32_uint, UI, 2, 32, UL },
        { GL_RGB8I, GL_RGB_INTEGER, format_r8g8b8a8_sint, SI, 3, 8, SB },
        { GL_RGB8UI, GL_RGB_INTEGER, format_r8g8b8a8_uint, UI, 3, 8, UB },
        { GL_RGB16I, GL_RGB_INTEGER, format_r16g16b16a16_sint, SI, 3, 16, SS },
        { GL_RGB16UI, GL_RGB_INTEGER, format_r16g16b16a16_uint, UI, 3, 16, US },
        { GL_RGB32I, GL_RGB_INTEGER, format_r32g32b32a32_sint, SI, 3, 32, SL },
        { GL_RGB32UI, GL_RGB_INTEGER, format_r32g32b32a32_uint, UI, 3, 32, UL },
        { GL_RGBA8I, GL_RGBA_INTEGER, format_r8g8b8a8_sint, SI, 4, 8, SB },
        { GL_RGBA8UI, GL_RGBA_INTEGER, format_r8g8b8a8_uint, UI, 4, 8, UB },
        { GL_RGBA16I, GL_RGBA_INTEGER, format_r16g16b16a16_sint, SI, 4, 16, SS },
        { GL_RGBA16UI, GL_RGBA_INTEGER, format_r16g16b16a16_uint, UI, 4, 16, US },
        { GL_RGBA32I, GL_RGBA_INTEGER, format_r32g32b32a32_sint, SI, 4, 32, SL },
        { GL_RGBA32UI, GL_RGBA_INTEGER, format_r32g32b32a32_uint, UI, 4, 32, UL },
    };
    for (Integer const& i : integers) {
        t.push_back(color(i.internal, i.format, i.kept, i.numeric, i.channels, i.bits, i.channels > 1 ? i.bits : 0, i.channels > 2 ? i.bits : 0,
            i.channels > 3 ? i.bits : 0, i.channels != 3, false, i.type));
    }
    t.push_back(depth(GL_DEPTH_COMPONENT16, GL_DEPTH_COMPONENT, format_d16_unorm, UN, 16, 0, US, UL));
    t.push_back(depth(GL_DEPTH_COMPONENT24, GL_DEPTH_COMPONENT, format_x8_d24_unorm, UN, 24, 0, UL));
    t.push_back(depth(GL_DEPTH_COMPONENT32F, GL_DEPTH_COMPONENT, format_d32_sfloat, FL, 32, 0, F));
    t.push_back(depth(GL_DEPTH24_STENCIL8, GL_DEPTH_STENCIL, format_d24_unorm_s8_uint, UN, 24, 8, GL_UNSIGNED_INT_24_8));
    t.push_back(depth(GL_DEPTH32F_STENCIL8, GL_DEPTH_STENCIL, format_d32_sfloat_s8_uint, FL, 32, 8, GL_FLOAT_32_UNSIGNED_INT_24_8_REV));
    // Renderbuffers alone.
    t.push_back(depth(GL_STENCIL_INDEX8, GL_NONE, format_s8_uint, UI, 0, 8, 0));
    // WebGL 1's packed depth and stencil renderbuffer.
    t.push_back(depth(GL_DEPTH_STENCIL, GL_DEPTH_STENCIL, format_d24_unorm_s8_uint, UN, 24, 8, GL_UNSIGNED_INT_24_8));
    return t;
}

std::vector<FormatInfo> make_unsized()
{
    constexpr GLenum UB = GL_UNSIGNED_BYTE;
    std::vector<FormatInfo> t;
    t.reserve(96); // (room for all: g++ 13 misreads the growing as an overflow)
    t.push_back(unsized(GL_RGBA, UB, format_r8g8b8a8_unorm, UN, 4, 8, 8, 8, 8, true, true));
    t.push_back(unsized(GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4, format_r8g8b8a8_unorm, UN, 4, 4, 4, 4, 4, true, true));
    t.push_back(unsized(GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1, format_r8g8b8a8_unorm, UN, 4, 5, 5, 5, 1, true, true));
    t.push_back(unsized(GL_RGB, UB, format_r8g8b8a8_unorm, UN, 3, 8, 8, 8, 0, true, true));
    t.push_back(unsized(GL_RGB, GL_UNSIGNED_SHORT_5_6_5, format_r8g8b8a8_unorm, UN, 3, 5, 6, 5, 0, true, true));
    t.push_back(unsized(GL_LUMINANCE_ALPHA, UB, format_r8g8_unorm, UN, 2, 8, 0, 0, 8, false, true, Swizzle::LuminanceAlpha));
    t.push_back(unsized(GL_LUMINANCE, UB, format_r8_unorm, UN, 1, 8, 0, 0, 0, false, true, Swizzle::Luminance));
    t.push_back(unsized(GL_ALPHA, UB, format_r8_unorm, UN, 1, 0, 0, 0, 8, false, true, Swizzle::Alpha));
    // OES_texture_float and OES_texture_half_float.
    for (GLenum const type : { static_cast<GLenum>(GL_FLOAT), static_cast<GLenum>(GL_HALF_FLOAT_OES) }) {
        bool const full = type == GL_FLOAT;
        int const bits = full ? 32 : 16;
        t.push_back(unsized(GL_RGBA, type, full ? format_r32g32b32a32_sfloat : format_r16g16b16a16_sfloat, FL, 4, bits, bits, bits, bits, false,
            false));
        t.push_back(unsized(GL_RGB, type, full ? format_r32g32b32a32_sfloat : format_r16g16b16a16_sfloat, FL, 3, bits, bits, bits, 0, false,
            false));
        t.push_back(unsized(GL_LUMINANCE_ALPHA, type, full ? format_r32g32_sfloat : format_r16g16_sfloat, FL, 2, bits, 0, 0, bits, false, false,
            Swizzle::LuminanceAlpha));
        t.push_back(unsized(GL_LUMINANCE, type, full ? format_r32_sfloat : format_r16_sfloat, FL, 1, bits, 0, 0, 0, false, false,
            Swizzle::Luminance));
        t.push_back(unsized(GL_ALPHA, type, full ? format_r32_sfloat : format_r16_sfloat, FL, 1, 0, 0, 0, bits, false, false, Swizzle::Alpha));
    }
    // EXT_sRGB.
    t.push_back(unsized(GL_SRGB_EXT, UB, format_r8g8b8a8_srgb, UN, 3, 8, 8, 8, 0, false, true));
    t.back().srgb = true;
    t.push_back(unsized(GL_SRGB_ALPHA_EXT, UB, format_r8g8b8a8_srgb, UN, 4, 8, 8, 8, 8, true, true));
    t.back().srgb = true;
    // WEBGL_depth_texture.
    FormatInfo d16 = depth(GL_DEPTH_COMPONENT, GL_DEPTH_COMPONENT, format_d16_unorm, UN, 16, 0, GL_UNSIGNED_SHORT);
    d16.type = GL_UNSIGNED_SHORT;
    t.push_back(d16);
    FormatInfo d24 = depth(GL_DEPTH_COMPONENT, GL_DEPTH_COMPONENT, format_x8_d24_unorm, UN, 24, 0, GL_UNSIGNED_INT);
    d24.type = GL_UNSIGNED_INT;
    t.push_back(d24);
    FormatInfo d24s8 = depth(GL_DEPTH_STENCIL, GL_DEPTH_STENCIL, format_d24_unorm_s8_uint, UN, 24, 8, GL_UNSIGNED_INT_24_8);
    d24s8.type = GL_UNSIGNED_INT_24_8;
    t.push_back(d24s8);
    return t;
}

std::vector<FormatInfo> make_compressed()
{
    std::vector<FormatInfo> t;
    t.reserve(96); // (room for all: g++ 13 misreads the growing as an overflow)
    t.push_back(compressed(GL_COMPRESSED_RGB_S3TC_DXT1_EXT, format_bc1_rgb_unorm, 4, 4, 8, false, false));
    t.push_back(compressed(GL_COMPRESSED_RGBA_S3TC_DXT1_EXT, format_bc1_rgba_unorm, 4, 4, 8, true, false));
    t.push_back(compressed(GL_COMPRESSED_RGBA_S3TC_DXT3_EXT, format_bc2_unorm, 4, 4, 16, true, false));
    t.push_back(compressed(GL_COMPRESSED_RGBA_S3TC_DXT5_EXT, format_bc3_unorm, 4, 4, 16, true, false));
    t.push_back(compressed(GL_COMPRESSED_SRGB_S3TC_DXT1_EXT, format_bc1_rgb_srgb, 4, 4, 8, false, true));
    t.push_back(compressed(GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT, format_bc1_rgba_srgb, 4, 4, 8, true, true));
    t.push_back(compressed(GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT3_EXT, format_bc2_srgb, 4, 4, 16, true, true));
    t.push_back(compressed(GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT, format_bc3_srgb, 4, 4, 16, true, true));
    t.push_back(compressed(GL_COMPRESSED_R11_EAC, format_eac_r11_unorm, 4, 4, 8, false, false));
    t.push_back(compressed(GL_COMPRESSED_SIGNED_R11_EAC, format_eac_r11_snorm, 4, 4, 8, false, false));
    t.push_back(compressed(GL_COMPRESSED_RG11_EAC, format_eac_r11g11_unorm, 4, 4, 16, false, false));
    t.push_back(compressed(GL_COMPRESSED_SIGNED_RG11_EAC, format_eac_r11g11_snorm, 4, 4, 16, false, false));
    t.push_back(compressed(GL_COMPRESSED_RGB8_ETC2, format_etc2_r8g8b8_unorm, 4, 4, 8, false, false));
    t.push_back(compressed(GL_COMPRESSED_SRGB8_ETC2, format_etc2_r8g8b8_srgb, 4, 4, 8, false, true));
    t.push_back(compressed(GL_COMPRESSED_RGB8_PUNCHTHROUGH_ALPHA1_ETC2, format_etc2_r8g8b8a1_unorm, 4, 4, 8, true, false));
    t.push_back(compressed(GL_COMPRESSED_SRGB8_PUNCHTHROUGH_ALPHA1_ETC2, format_etc2_r8g8b8a1_srgb, 4, 4, 8, true, true));
    t.push_back(compressed(GL_COMPRESSED_RGBA8_ETC2_EAC, format_etc2_r8g8b8a8_unorm, 4, 4, 16, true, false));
    t.push_back(compressed(GL_COMPRESSED_SRGB8_ALPHA8_ETC2_EAC, format_etc2_r8g8b8a8_srgb, 4, 4, 16, true, true));
    // ASTC: fourteen block sizes, each linear and sRGB, numbered in a row
    // in GL and in pairs on the device.
    constexpr int sizes[14][2] = { { 4, 4 }, { 5, 4 }, { 5, 5 }, { 6, 5 }, { 6, 6 }, { 8, 5 }, { 8, 6 }, { 8, 8 }, { 10, 5 }, { 10, 6 },
        { 10, 8 }, { 10, 10 }, { 12, 10 }, { 12, 12 } };
    for (int i = 0; i < 14; ++i) {
        t.push_back(compressed(GL_COMPRESSED_RGBA_ASTC_4x4_KHR + static_cast<GLenum>(i), format_astc_4x4_unorm + i * 2, sizes[i][0], sizes[i][1],
            16, true, false));
        t.push_back(compressed(GL_COMPRESSED_SRGB8_ALPHA8_ASTC_4x4_KHR + static_cast<GLenum>(i), format_astc_4x4_srgb + i * 2, sizes[i][0],
            sizes[i][1], 16, true, true));
    }
    return t;
}

// --- Numbers ---------------------------------------------------------------------------

float half_to_float(std::uint16_t h)
{
    std::uint32_t const sign = static_cast<std::uint32_t>(h >> 15) << 31;
    std::uint32_t exponent = (h >> 10) & 0x1f;
    std::uint32_t mantissa = h & 0x3ff;
    std::uint32_t bits = 0;
    if (exponent == 0) {
        if (mantissa == 0) {
            bits = sign;
        } else {
            // A subnormal half: normalize it.
            int shift = 0;
            while ((mantissa & 0x400) == 0) {
                mantissa <<= 1;
                ++shift;
            }
            mantissa &= 0x3ff;
            bits = sign | (static_cast<std::uint32_t>(127 - 15 - shift + 1) << 23) | (mantissa << 13);
        }
    } else if (exponent == 31) {
        bits = sign | 0x7f800000u | (mantissa << 13);
    } else {
        bits = sign | ((exponent + 127 - 15) << 23) | (mantissa << 13);
    }
    float out = 0;
    std::memcpy(&out, &bits, 4);
    return out;
}

std::uint16_t float_to_half(float value)
{
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, 4);
    std::uint32_t const sign = (bits >> 16) & 0x8000;
    std::int32_t const exponent = static_cast<std::int32_t>((bits >> 23) & 0xff) - 127 + 15;
    std::uint32_t mantissa = bits & 0x7fffff;
    if (((bits >> 23) & 0xff) == 0xff)
        return static_cast<std::uint16_t>(sign | 0x7c00 | (mantissa ? 0x200 : 0));
    if (exponent >= 31)
        return static_cast<std::uint16_t>(sign | 0x7c00);
    if (exponent <= 0) {
        if (exponent < -10)
            return static_cast<std::uint16_t>(sign);
        mantissa |= 0x800000;
        std::uint32_t const shift = static_cast<std::uint32_t>(14 - exponent);
        std::uint32_t half = mantissa >> shift;
        std::uint32_t const rest = mantissa & ((1u << shift) - 1);
        std::uint32_t const middle = 1u << (shift - 1);
        if (rest > middle || (rest == middle && (half & 1)))
            ++half;
        return static_cast<std::uint16_t>(sign | half);
    }
    std::uint32_t half = (static_cast<std::uint32_t>(exponent) << 10) | (mantissa >> 13);
    std::uint32_t const rest = mantissa & 0x1fff;
    if (rest > 0x1000 || (rest == 0x1000 && (half & 1)))
        ++half;
    return static_cast<std::uint16_t>(sign | half);
}

// An unsigned float of `mantissa_bits` and five bits of exponent, as
// R11F_G11F_B10F has three of.
std::uint32_t to_small_float(double value, int mantissa_bits)
{
    if (std::isnan(value))
        return (31u << mantissa_bits) | 1u;
    if (value <= 0)
        return 0;
    if (std::isinf(value))
        return 31u << mantissa_bits;
    std::uint16_t const half = float_to_half(static_cast<float>(value));
    if ((half & 0x7c00) == 0x7c00)
        return (30u << mantissa_bits) | ((1u << mantissa_bits) - 1);
    return static_cast<std::uint32_t>(half & 0x7fff) >> (10 - mantissa_bits);
}

double from_small_float(std::uint32_t bits, int mantissa_bits)
{
    return static_cast<double>(half_to_float(static_cast<std::uint16_t>(bits << (10 - mantissa_bits))));
}

std::uint32_t to_rgb9e5(double const* c)
{
    constexpr double largest = (511.0 / 512.0) * 65536.0;
    auto const held = [&](double v) { return std::isnan(v) ? 0.0 : std::clamp(v, 0.0, largest); };
    double const r = held(c[0]);
    double const g = held(c[1]);
    double const b = held(c[2]);
    double const most = std::max({ r, g, b });
    int exponent = std::max(-16, static_cast<int>(std::floor(std::log2(std::max(most, 1e-30))))) + 1 + 15;
    double scale = std::ldexp(1.0, exponent - 15 - 9);
    if (static_cast<int>(std::floor(most / scale + 0.5)) == 512) {
        ++exponent;
        scale *= 2;
    }
    auto const part = [&](double v) { return static_cast<std::uint32_t>(std::floor(v / scale + 0.5)); };
    return part(r) | (part(g) << 9) | (part(b) << 18) | (static_cast<std::uint32_t>(exponent) << 27);
}

void from_rgb9e5(std::uint32_t bits, double* c)
{
    double const scale = std::ldexp(1.0, static_cast<int>(bits >> 27) - 15 - 9);
    c[0] = (bits & 0x1ff) * scale;
    c[1] = ((bits >> 9) & 0x1ff) * scale;
    c[2] = ((bits >> 18) & 0x1ff) * scale;
}

template<typename T>
T get(std::uint8_t const* at)
{
    T value;
    std::memcpy(&value, at, sizeof(T));
    return value;
}

template<typename T>
void put(std::uint8_t* at, T value)
{
    std::memcpy(at, &value, sizeof(T));
}

double unorm(double value, double most)
{
    if (!(value > 0))
        return 0;
    return std::floor(std::min(value, 1.0) * most + 0.5);
}

double snorm(double value, double most)
{
    if (std::isnan(value))
        return 0;
    return std::round(std::clamp(value, -1.0, 1.0) * most);
}

template<typename T>
T whole(double value)
{
    if (std::isnan(value))
        return 0;
    if (value <= static_cast<double>(std::numeric_limits<T>::min()))
        return std::numeric_limits<T>::min();
    if (value >= static_cast<double>(std::numeric_limits<T>::max()))
        return std::numeric_limits<T>::max();
    return static_cast<T>(value);
}

// How many channels a client format carries.
int client_channels(GLenum format)
{
    switch (format) {
    case GL_RGBA:
    case GL_RGBA_INTEGER:
    case GL_SRGB_ALPHA_EXT:
        return 4;
    case GL_RGB:
    case GL_RGB_INTEGER:
    case GL_SRGB_EXT:
        return 3;
    case GL_RG:
    case GL_RG_INTEGER:
    case GL_LUMINANCE_ALPHA:
    case GL_DEPTH_STENCIL:
        return 2;
    case GL_RED:
    case GL_RED_INTEGER:
    case GL_LUMINANCE:
    case GL_ALPHA:
    case GL_DEPTH_COMPONENT:
        return 1;
    default:
        return 0;
    }
}

bool is_integer_format(GLenum format)
{
    return format == GL_RGBA_INTEGER || format == GL_RGB_INTEGER || format == GL_RG_INTEGER || format == GL_RED_INTEGER;
}

// One client pixel as red, green, blue and alpha; for depth, the depth
// and the stencil in the first two.
void read_client(GLenum format, GLenum type, std::uint8_t const* at, double* c)
{
    double v[4] = { 0, 0, 0, 1 };
    int const channels = client_channels(format);
    bool const integer = is_integer_format(format);
    switch (type) {
    case GL_UNSIGNED_BYTE:
        for (int i = 0; i < channels; ++i)
            v[i] = integer ? at[i] : at[i] / 255.0;
        break;
    case GL_BYTE:
        for (int i = 0; i < channels; ++i) {
            auto const s = static_cast<std::int8_t>(at[i]);
            v[i] = integer ? s : std::max(s / 127.0, -1.0);
        }
        break;
    case GL_UNSIGNED_SHORT:
        for (int i = 0; i < channels; ++i)
            v[i] = integer ? get<std::uint16_t>(at + i * 2) : get<std::uint16_t>(at + i * 2) / 65535.0;
        break;
    case GL_SHORT:
        for (int i = 0; i < channels; ++i)
            v[i] = integer ? get<std::int16_t>(at + i * 2) : std::max(get<std::int16_t>(at + i * 2) / 32767.0, -1.0);
        break;
    case GL_UNSIGNED_INT:
        for (int i = 0; i < channels; ++i)
            v[i] = integer ? get<std::uint32_t>(at + i * 4) : get<std::uint32_t>(at + i * 4) / 4294967295.0;
        break;
    case GL_INT:
        for (int i = 0; i < channels; ++i)
            v[i] = integer ? get<std::int32_t>(at + i * 4) : std::max(get<std::int32_t>(at + i * 4) / 2147483647.0, -1.0);
        break;
    case GL_FLOAT:
        for (int i = 0; i < channels; ++i)
            v[i] = static_cast<double>(get<float>(at + i * 4));
        break;
    case GL_HALF_FLOAT:
    case GL_HALF_FLOAT_OES:
        for (int i = 0; i < channels; ++i)
            v[i] = static_cast<double>(half_to_float(get<std::uint16_t>(at + i * 2)));
        break;
    case GL_UNSIGNED_SHORT_5_6_5: {
        std::uint16_t const p = get<std::uint16_t>(at);
        v[0] = (p >> 11) / 31.0;
        v[1] = ((p >> 5) & 63) / 63.0;
        v[2] = (p & 31) / 31.0;
        break;
    }
    case GL_UNSIGNED_SHORT_4_4_4_4: {
        std::uint16_t const p = get<std::uint16_t>(at);
        v[0] = (p >> 12) / 15.0;
        v[1] = ((p >> 8) & 15) / 15.0;
        v[2] = ((p >> 4) & 15) / 15.0;
        v[3] = (p & 15) / 15.0;
        break;
    }
    case GL_UNSIGNED_SHORT_5_5_5_1: {
        std::uint16_t const p = get<std::uint16_t>(at);
        v[0] = (p >> 11) / 31.0;
        v[1] = ((p >> 6) & 31) / 31.0;
        v[2] = ((p >> 1) & 31) / 31.0;
        v[3] = p & 1;
        break;
    }
    case GL_UNSIGNED_INT_2_10_10_10_REV: {
        std::uint32_t const p = get<std::uint32_t>(at);
        v[0] = p & 1023;
        v[1] = (p >> 10) & 1023;
        v[2] = (p >> 20) & 1023;
        v[3] = p >> 30;
        if (!integer) {
            v[0] /= 1023.0;
            v[1] /= 1023.0;
            v[2] /= 1023.0;
            v[3] /= 3.0;
        }
        break;
    }
    case GL_UNSIGNED_INT_10F_11F_11F_REV: {
        std::uint32_t const p = get<std::uint32_t>(at);
        v[0] = from_small_float(p & 0x7ff, 6);
        v[1] = from_small_float((p >> 11) & 0x7ff, 6);
        v[2] = from_small_float(p >> 22, 5);
        break;
    }
    case GL_UNSIGNED_INT_5_9_9_9_REV:
        from_rgb9e5(get<std::uint32_t>(at), v);
        break;
    case GL_UNSIGNED_INT_24_8: {
        std::uint32_t const p = get<std::uint32_t>(at);
        v[0] = (p >> 8) / 16777215.0;
        v[1] = p & 0xff;
        break;
    }
    case GL_FLOAT_32_UNSIGNED_INT_24_8_REV:
        v[0] = static_cast<double>(get<float>(at));
        v[1] = at[4];
        break;
    default:
        break;
    }
    switch (format) {
    case GL_LUMINANCE:
        c[0] = c[1] = c[2] = v[0];
        c[3] = 1;
        break;
    case GL_ALPHA:
        c[0] = c[1] = c[2] = 0;
        c[3] = v[0];
        break;
    case GL_LUMINANCE_ALPHA:
        c[0] = c[1] = c[2] = v[0];
        c[3] = v[1];
        break;
    case GL_DEPTH_COMPONENT:
    case GL_DEPTH_STENCIL:
        c[0] = v[0];
        c[1] = v[1];
        c[2] = 0;
        c[3] = 0;
        break;
    default:
        c[0] = v[0];
        c[1] = channels > 1 ? v[1] : 0;
        c[2] = channels > 2 ? v[2] : 0;
        c[3] = channels > 3 ? v[3] : 1;
        break;
    }
}

// A pixel written as a client type; `c` is red, green, blue, alpha.
void write_client(GLenum format, GLenum type, double const* c, std::uint8_t* at)
{
    int const channels = client_channels(format);
    bool const integer = is_integer_format(format);
    double v[4] = { c[0], c[1], c[2], c[3] };
    if (format == GL_ALPHA)
        v[0] = c[3];
    else if (format == GL_LUMINANCE_ALPHA)
        v[1] = c[3];
    switch (type) {
    case GL_UNSIGNED_BYTE:
        for (int i = 0; i < channels; ++i)
            at[i] = integer ? whole<std::uint8_t>(v[i]) : static_cast<std::uint8_t>(unorm(v[i], 255));
        break;
    case GL_BYTE:
        for (int i = 0; i < channels; ++i)
            at[i] = static_cast<std::uint8_t>(integer ? whole<std::int8_t>(v[i]) : static_cast<std::int8_t>(snorm(v[i], 127)));
        break;
    case GL_UNSIGNED_SHORT:
        for (int i = 0; i < channels; ++i)
            put<std::uint16_t>(at + i * 2, integer ? whole<std::uint16_t>(v[i]) : static_cast<std::uint16_t>(unorm(v[i], 65535)));
        break;
    case GL_SHORT:
        for (int i = 0; i < channels; ++i)
            put<std::int16_t>(at + i * 2, integer ? whole<std::int16_t>(v[i]) : static_cast<std::int16_t>(snorm(v[i], 32767)));
        break;
    case GL_UNSIGNED_INT:
        for (int i = 0; i < channels; ++i)
            put<std::uint32_t>(at + i * 4, integer ? whole<std::uint32_t>(v[i]) : static_cast<std::uint32_t>(unorm(v[i], 4294967295.0)));
        break;
    case GL_INT:
        for (int i = 0; i < channels; ++i)
            put<std::int32_t>(at + i * 4, integer ? whole<std::int32_t>(v[i]) : static_cast<std::int32_t>(snorm(v[i], 2147483647.0)));
        break;
    case GL_FLOAT:
        for (int i = 0; i < channels; ++i)
            put<float>(at + i * 4, static_cast<float>(v[i]));
        break;
    case GL_HALF_FLOAT:
    case GL_HALF_FLOAT_OES:
        for (int i = 0; i < channels; ++i)
            put<std::uint16_t>(at + i * 2, float_to_half(static_cast<float>(v[i])));
        break;
    case GL_UNSIGNED_SHORT_5_6_5:
        put<std::uint16_t>(at, static_cast<std::uint16_t>((static_cast<unsigned>(unorm(v[0], 31)) << 11)
                                   | (static_cast<unsigned>(unorm(v[1], 63)) << 5) | static_cast<unsigned>(unorm(v[2], 31))));
        break;
    case GL_UNSIGNED_SHORT_4_4_4_4:
        put<std::uint16_t>(at, static_cast<std::uint16_t>((static_cast<unsigned>(unorm(v[0], 15)) << 12)
                                   | (static_cast<unsigned>(unorm(v[1], 15)) << 8) | (static_cast<unsigned>(unorm(v[2], 15)) << 4)
                                   | static_cast<unsigned>(unorm(v[3], 15))));
        break;
    case GL_UNSIGNED_SHORT_5_5_5_1:
        put<std::uint16_t>(at, static_cast<std::uint16_t>((static_cast<unsigned>(unorm(v[0], 31)) << 11)
                                   | (static_cast<unsigned>(unorm(v[1], 31)) << 6) | (static_cast<unsigned>(unorm(v[2], 31)) << 1)
                                   | static_cast<unsigned>(unorm(v[3], 1))));
        break;
    case GL_UNSIGNED_INT_2_10_10_10_REV:
        if (integer)
            put<std::uint32_t>(at, (whole<std::uint32_t>(v[0]) & 1023) | ((whole<std::uint32_t>(v[1]) & 1023) << 10)
                                       | ((whole<std::uint32_t>(v[2]) & 1023) << 20) | ((whole<std::uint32_t>(v[3]) & 3) << 30));
        else
            put<std::uint32_t>(at, static_cast<std::uint32_t>(unorm(v[0], 1023)) | (static_cast<std::uint32_t>(unorm(v[1], 1023)) << 10)
                                       | (static_cast<std::uint32_t>(unorm(v[2], 1023)) << 20) | (static_cast<std::uint32_t>(unorm(v[3], 3)) << 30));
        break;
    case GL_UNSIGNED_INT_10F_11F_11F_REV:
        put<std::uint32_t>(at, to_small_float(v[0], 6) | (to_small_float(v[1], 6) << 11) | (to_small_float(v[2], 5) << 22));
        break;
    case GL_UNSIGNED_INT_5_9_9_9_REV:
        put<std::uint32_t>(at, to_rgb9e5(v));
        break;
    default:
        break;
    }
}

// How a device format's texel is laid out in memory.
enum class Texel : std::uint8_t {
    None,
    U8,
    S8,
    U16,
    S16,
    U32,
    S32,
    F16,
    F32,
    A2B10G10R10,
    B10G11R11,
    E5B9G9R9,
    D16,
    D24, // the low 24 bits of 32
    D32F,
};

struct TexelShape {
    Texel texel = Texel::None;
    std::uint8_t channels = 0;
    std::uint8_t bytes = 0;
};

TexelShape shape_of(VkFormat format)
{
    switch (format) {
    case format_r8_unorm:
    case format_r8_uint:
        return { Texel::U8, 1, 1 };
    case format_r8_snorm:
    case format_r8_sint:
        return { Texel::S8, 1, 1 };
    case format_r8g8_unorm:
    case format_r8g8_uint:
        return { Texel::U8, 2, 2 };
    case format_r8g8_snorm:
    case format_r8g8_sint:
        return { Texel::S8, 2, 2 };
    case format_r8g8b8a8_unorm:
    case format_r8g8b8a8_srgb:
    case format_r8g8b8a8_uint:
        return { Texel::U8, 4, 4 };
    case format_r8g8b8a8_snorm:
    case format_r8g8b8a8_sint:
        return { Texel::S8, 4, 4 };
    case format_a2b10g10r10_unorm:
    case format_a2b10g10r10_uint:
        return { Texel::A2B10G10R10, 4, 4 };
    case format_r16_uint:
        return { Texel::U16, 1, 2 };
    case format_r16_sint:
        return { Texel::S16, 1, 2 };
    case format_r16_sfloat:
        return { Texel::F16, 1, 2 };
    case format_r16g16_uint:
        return { Texel::U16, 2, 4 };
    case format_r16g16_sint:
        return { Texel::S16, 2, 4 };
    case format_r16g16_sfloat:
        return { Texel::F16, 2, 4 };
    case format_r16g16b16a16_uint:
        return { Texel::U16, 4, 8 };
    case format_r16g16b16a16_sint:
        return { Texel::S16, 4, 8 };
    case format_r16g16b16a16_sfloat:
        return { Texel::F16, 4, 8 };
    case format_r32_uint:
        return { Texel::U32, 1, 4 };
    case format_r32_sint:
        return { Texel::S32, 1, 4 };
    case format_r32_sfloat:
        return { Texel::F32, 1, 4 };
    case format_r32g32_uint:
        return { Texel::U32, 2, 8 };
    case format_r32g32_sint:
        return { Texel::S32, 2, 8 };
    case format_r32g32_sfloat:
        return { Texel::F32, 2, 8 };
    case format_r32g32b32a32_uint:
        return { Texel::U32, 4, 16 };
    case format_r32g32b32a32_sint:
        return { Texel::S32, 4, 16 };
    case format_r32g32b32a32_sfloat:
        return { Texel::F32, 4, 16 };
    case format_b10g11r11_ufloat:
        return { Texel::B10G11R11, 3, 4 };
    case format_e5b9g9r9_ufloat:
        return { Texel::E5B9G9R9, 3, 4 };
    case format_d16_unorm:
        return { Texel::D16, 1, 2 };
    case format_x8_d24_unorm:
    case format_d24_unorm_s8_uint:
        return { Texel::D24, 1, 4 };
    case format_d32_sfloat:
    case format_d32_sfloat_s8_uint:
        return { Texel::D32F, 1, 4 };
    case format_s8_uint:
        return { Texel::U8, 1, 1 };
    default:
        return {};
    }
}

// A texel written from channel values in the order the device format has
// them.
void write_texel(TexelShape shape, Numeric numeric, double const* v, std::uint8_t* at)
{
    switch (shape.texel) {
    case Texel::U8:
        for (int i = 0; i < shape.channels; ++i)
            at[i] = numeric == Numeric::UInt ? whole<std::uint8_t>(v[i]) : static_cast<std::uint8_t>(unorm(v[i], 255));
        break;
    case Texel::S8:
        for (int i = 0; i < shape.channels; ++i)
            at[i] = static_cast<std::uint8_t>(numeric == Numeric::Int ? whole<std::int8_t>(v[i]) : static_cast<std::int8_t>(snorm(v[i], 127)));
        break;
    case Texel::U16:
        for (int i = 0; i < shape.channels; ++i)
            put<std::uint16_t>(at + i * 2, whole<std::uint16_t>(v[i]));
        break;
    case Texel::S16:
        for (int i = 0; i < shape.channels; ++i)
            put<std::int16_t>(at + i * 2, whole<std::int16_t>(v[i]));
        break;
    case Texel::U32:
        for (int i = 0; i < shape.channels; ++i)
            put<std::uint32_t>(at + i * 4, whole<std::uint32_t>(v[i]));
        break;
    case Texel::S32:
        for (int i = 0; i < shape.channels; ++i)
            put<std::int32_t>(at + i * 4, whole<std::int32_t>(v[i]));
        break;
    case Texel::F16:
        for (int i = 0; i < shape.channels; ++i)
            put<std::uint16_t>(at + i * 2, float_to_half(static_cast<float>(v[i])));
        break;
    case Texel::F32:
        for (int i = 0; i < shape.channels; ++i)
            put<float>(at + i * 4, static_cast<float>(v[i]));
        break;
    case Texel::A2B10G10R10:
        if (numeric == Numeric::UInt)
            put<std::uint32_t>(at, (whole<std::uint32_t>(v[0]) & 1023) | ((whole<std::uint32_t>(v[1]) & 1023) << 10)
                                       | ((whole<std::uint32_t>(v[2]) & 1023) << 20) | ((whole<std::uint32_t>(v[3]) & 3) << 30));
        else
            put<std::uint32_t>(at, static_cast<std::uint32_t>(unorm(v[0], 1023)) | (static_cast<std::uint32_t>(unorm(v[1], 1023)) << 10)
                                       | (static_cast<std::uint32_t>(unorm(v[2], 1023)) << 20) | (static_cast<std::uint32_t>(unorm(v[3], 3)) << 30));
        break;
    case Texel::B10G11R11:
        put<std::uint32_t>(at, to_small_float(v[0], 6) | (to_small_float(v[1], 6) << 11) | (to_small_float(v[2], 5) << 22));
        break;
    case Texel::E5B9G9R9:
        put<std::uint32_t>(at, to_rgb9e5(v));
        break;
    case Texel::D16:
        put<std::uint16_t>(at, static_cast<std::uint16_t>(unorm(v[0], 65535)));
        break;
    case Texel::D24:
        put<std::uint32_t>(at, static_cast<std::uint32_t>(unorm(v[0], 16777215)));
        break;
    case Texel::D32F:
        put<float>(at, static_cast<float>(std::clamp(v[0], 0.0, 1.0)));
        break;
    case Texel::None:
        break;
    }
}

void read_texel(TexelShape shape, Numeric numeric, std::uint8_t const* at, double* v)
{
    v[0] = v[1] = v[2] = 0;
    v[3] = 1;
    bool const integer = numeric == Numeric::Int || numeric == Numeric::UInt;
    switch (shape.texel) {
    case Texel::U8:
        for (int i = 0; i < shape.channels; ++i)
            v[i] = integer ? at[i] : at[i] / 255.0;
        break;
    case Texel::S8:
        for (int i = 0; i < shape.channels; ++i)
            v[i] = integer ? static_cast<std::int8_t>(at[i]) : std::max(static_cast<std::int8_t>(at[i]) / 127.0, -1.0);
        break;
    case Texel::U16:
        for (int i = 0; i < shape.channels; ++i)
            v[i] = get<std::uint16_t>(at + i * 2);
        break;
    case Texel::S16:
        for (int i = 0; i < shape.channels; ++i)
            v[i] = get<std::int16_t>(at + i * 2);
        break;
    case Texel::U32:
        for (int i = 0; i < shape.channels; ++i)
            v[i] = get<std::uint32_t>(at + i * 4);
        break;
    case Texel::S32:
        for (int i = 0; i < shape.channels; ++i)
            v[i] = get<std::int32_t>(at + i * 4);
        break;
    case Texel::F16:
        for (int i = 0; i < shape.channels; ++i)
            v[i] = static_cast<double>(half_to_float(get<std::uint16_t>(at + i * 2)));
        break;
    case Texel::F32:
        for (int i = 0; i < shape.channels; ++i)
            v[i] = static_cast<double>(get<float>(at + i * 4));
        break;
    case Texel::A2B10G10R10: {
        std::uint32_t const p = get<std::uint32_t>(at);
        v[0] = p & 1023;
        v[1] = (p >> 10) & 1023;
        v[2] = (p >> 20) & 1023;
        v[3] = p >> 30;
        if (!integer) {
            v[0] /= 1023.0;
            v[1] /= 1023.0;
            v[2] /= 1023.0;
            v[3] /= 3.0;
        }
        break;
    }
    case Texel::B10G11R11: {
        std::uint32_t const p = get<std::uint32_t>(at);
        v[0] = from_small_float(p & 0x7ff, 6);
        v[1] = from_small_float((p >> 11) & 0x7ff, 6);
        v[2] = from_small_float(p >> 22, 5);
        break;
    }
    case Texel::E5B9G9R9:
        from_rgb9e5(get<std::uint32_t>(at), v);
        break;
    case Texel::D16:
        v[0] = get<std::uint16_t>(at) / 65535.0;
        break;
    case Texel::D24:
        v[0] = (get<std::uint32_t>(at) & 0xffffff) / 16777215.0;
        break;
    case Texel::D32F:
        v[0] = static_cast<double>(get<float>(at));
        break;
    case Texel::None:
        break;
    }
}

}

bool FormatInfo::accepts(GLenum format_given, GLenum type_given) const
{
    if (format_given != format)
        return false;
    return type_given != 0 && (type_given == types[0] || type_given == types[1] || type_given == types[2]);
}

FormatInfo const* sized_format(GLenum internal)
{
    static std::vector<FormatInfo> const table = make_sized();
    for (FormatInfo const& info : table) {
        if (info.internal == internal)
            return &info;
    }
    return nullptr;
}

FormatInfo const* unsized_format(GLenum format, GLenum type)
{
    static std::vector<FormatInfo> const table = make_unsized();
    for (FormatInfo const& info : table) {
        if (info.internal == format && info.type == type)
            return &info;
    }
    return nullptr;
}

FormatInfo const* compressed_format(GLenum internal)
{
    static std::vector<FormatInfo> const table = make_compressed();
    for (FormatInfo const& info : table) {
        if (info.internal == internal)
            return &info;
    }
    return nullptr;
}

std::size_t texel_bytes(VkFormat format)
{
    return shape_of(format).bytes;
}

VkFlags aspects_of(VkFormat format)
{
    switch (format) {
    case format_d16_unorm:
    case format_x8_d24_unorm:
    case format_d32_sfloat:
        return aspect_depth;
    case format_s8_uint:
        return aspect_stencil;
    case format_d24_unorm_s8_uint:
    case format_d32_sfloat_s8_uint:
        return aspect_depth | aspect_stencil;
    default:
        return aspect_color;
    }
}

bool is_pixel_format(GLenum format)
{
    return client_channels(format) != 0;
}

bool is_pixel_type(GLenum type)
{
    switch (type) {
    case GL_UNSIGNED_BYTE:
    case GL_BYTE:
    case GL_UNSIGNED_SHORT:
    case GL_SHORT:
    case GL_UNSIGNED_INT:
    case GL_INT:
    case GL_FLOAT:
    case GL_HALF_FLOAT:
    case GL_HALF_FLOAT_OES:
    case GL_UNSIGNED_SHORT_5_6_5:
    case GL_UNSIGNED_SHORT_4_4_4_4:
    case GL_UNSIGNED_SHORT_5_5_5_1:
    case GL_UNSIGNED_INT_2_10_10_10_REV:
    case GL_UNSIGNED_INT_10F_11F_11F_REV:
    case GL_UNSIGNED_INT_5_9_9_9_REV:
    case GL_UNSIGNED_INT_24_8:
    case GL_FLOAT_32_UNSIGNED_INT_24_8_REV:
        return true;
    default:
        return false;
    }
}

std::size_t client_pixel_bytes(GLenum format, GLenum type)
{
    auto const channels = static_cast<std::size_t>(client_channels(format));
    switch (type) {
    case GL_UNSIGNED_BYTE:
    case GL_BYTE:
        return channels;
    case GL_UNSIGNED_SHORT:
    case GL_SHORT:
    case GL_HALF_FLOAT:
    case GL_HALF_FLOAT_OES:
        return channels * 2;
    case GL_UNSIGNED_INT:
    case GL_INT:
    case GL_FLOAT:
        return channels * 4;
    case GL_UNSIGNED_SHORT_5_6_5:
    case GL_UNSIGNED_SHORT_4_4_4_4:
    case GL_UNSIGNED_SHORT_5_5_5_1:
        return 2;
    case GL_UNSIGNED_INT_2_10_10_10_REV:
    case GL_UNSIGNED_INT_10F_11F_11F_REV:
    case GL_UNSIGNED_INT_5_9_9_9_REV:
    case GL_UNSIGNED_INT_24_8:
        return 4;
    case GL_FLOAT_32_UNSIGNED_INT_24_8_REV:
        return 8;
    default:
        return 0;
    }
}

namespace {

bool layout_of(std::size_t pixel, int alignment, int row_length, int image_height, int skip_pixels, int skip_rows, int skip_images, int width,
    int height, int depth, ClientLayout& out)
{
    if (pixel == 0 || width < 0 || height < 0 || depth < 0)
        return false;
    auto const row_pixels = static_cast<std::uint64_t>(row_length > 0 ? row_length : width);
    auto const image_rows = static_cast<std::uint64_t>(image_height > 0 ? image_height : height);
    auto const align = static_cast<std::uint64_t>(alignment);
    std::uint64_t const row_bytes = row_pixels * pixel;
    std::uint64_t const stride = (row_bytes + align - 1) / align * align;
    std::uint64_t const image = stride * image_rows;
    constexpr std::uint64_t limit = std::uint64_t { 1 } << 40;
    if (stride > limit || image > limit)
        return false;
    out.pixel = pixel;
    out.row_stride = static_cast<std::size_t>(stride);
    out.image_stride = static_cast<std::size_t>(image);
    std::uint64_t const first = image * static_cast<std::uint64_t>(skip_images) + stride * static_cast<std::uint64_t>(skip_rows)
        + pixel * static_cast<std::uint64_t>(skip_pixels);
    std::uint64_t needed = 0;
    if (width > 0 && height > 0 && depth > 0) {
        // The last row is as long as its pixels, not padded to the alignment.
        needed = first + image * static_cast<std::uint64_t>(depth - 1) + stride * static_cast<std::uint64_t>(height - 1)
            + pixel * static_cast<std::uint64_t>(width);
    }
    if (first > limit || needed > limit)
        return false;
    out.first = static_cast<std::size_t>(first);
    out.needed = static_cast<std::size_t>(needed);
    return true;
}

}

bool unpack_layout(PixelStore const& store, GLenum format, GLenum type, int width, int height, int depth, ClientLayout& out)
{
    return layout_of(client_pixel_bytes(format, type), store.unpack_alignment, store.unpack_row_length, store.unpack_image_height,
        store.unpack_skip_pixels, store.unpack_skip_rows, store.unpack_skip_images, width, height, depth, out);
}

bool pack_layout(PixelStore const& store, GLenum format, GLenum type, int width, int height, ClientLayout& out)
{
    return layout_of(client_pixel_bytes(format, type), store.pack_alignment, store.pack_row_length, 0, store.pack_skip_pixels,
        store.pack_skip_rows, 0, width, height, 1, out);
}

void unpack_pixels(FormatInfo const& info, VkFormat kept, GLenum format, GLenum type, std::uint8_t const* source, ClientLayout const& layout,
    int width, int height, int depth, Conversion conversion, std::uint8_t* out)
{
    TexelShape const shape = shape_of(kept);
    auto const w = static_cast<std::size_t>(width);
    auto const h = static_cast<std::size_t>(height);
    std::size_t const out_row = w * shape.bytes;
    bool const with_stencil = info.stencil_bits != 0 && info.depth_bits != 0;
    std::uint8_t* stencil = out + out_row * h * static_cast<std::size_t>(depth);
    bool const alpha_work = (conversion.premultiply || conversion.unpremultiply) && !info.is_integer() && !info.is_depth_stencil();
    // A format of fewer bits than the texel it is kept in (RGB565, RGBA4,
    // RGB5_A1) holds only what those bits can: each channel is brought to
    // them, as a device that kept the format itself would.
    bool narrow = false;
    if (info.numeric == Numeric::UNorm && !info.is_depth_stencil() && shape.texel == Texel::U8) {
        for (std::uint8_t const bits : info.bits)
            narrow = narrow || (bits != 0 && bits < 8);
    }
    // A format without alpha kept with it has an alpha of one, whatever
    // the pixels handed in carry there.
    bool const drops_alpha = info.swizzle == Swizzle::None && info.channels < 4 && shape.channels == 4 && client_channels(format) == 4;
    // The same bytes on both sides: a row is copied as it is.
    bool same = !alpha_work && !narrow && !drops_alpha && !info.is_depth_stencil() && layout.pixel == shape.bytes
        && info.swizzle == Swizzle::None;
    if (same) {
        switch (type) {
        case GL_UNSIGNED_BYTE:
            same = shape.texel == Texel::U8;
            break;
        case GL_BYTE:
            same = shape.texel == Texel::S8;
            break;
        case GL_UNSIGNED_SHORT:
            same = shape.texel == Texel::U16;
            break;
        case GL_SHORT:
            same = shape.texel == Texel::S16;
            break;
        case GL_UNSIGNED_INT:
            same = shape.texel == Texel::U32;
            break;
        case GL_INT:
            same = shape.texel == Texel::S32;
            break;
        case GL_FLOAT:
            same = shape.texel == Texel::F32;
            break;
        case GL_HALF_FLOAT:
        case GL_HALF_FLOAT_OES:
            same = shape.texel == Texel::F16;
            break;
        case GL_UNSIGNED_INT_2_10_10_10_REV:
            same = shape.texel == Texel::A2B10G10R10;
            break;
        case GL_UNSIGNED_INT_10F_11F_11F_REV:
            same = shape.texel == Texel::B10G11R11;
            break;
        case GL_UNSIGNED_INT_5_9_9_9_REV:
            same = shape.texel == Texel::E5B9G9R9;
            break;
        default:
            same = false;
            break;
        }
    }
    // A one-channel format kept in one channel is the same bytes too.
    if (!same && !alpha_work && info.swizzle != Swizzle::None && layout.pixel == shape.bytes
        && ((type == GL_UNSIGNED_BYTE && shape.texel == Texel::U8) || (type == GL_FLOAT && shape.texel == Texel::F32)
            || ((type == GL_HALF_FLOAT_OES || type == GL_HALF_FLOAT) && shape.texel == Texel::F16)))
        same = true;
    bool const rgb_bytes = !same && !narrow && type == GL_UNSIGNED_BYTE && shape.texel == Texel::U8 && shape.channels == 4
        && client_channels(format) == 3 && info.numeric == Numeric::UNorm && format != GL_LUMINANCE_ALPHA;
    bool const rgba_bytes_alpha = alpha_work && !narrow && type == GL_UNSIGNED_BYTE && shape.texel == Texel::U8 && shape.channels == 4
        && client_channels(format) == 4 && info.numeric == Numeric::UNorm && info.channels == 4;
    for (int z = 0; z < depth; ++z) {
        for (int y = 0; y < height; ++y) {
            int const from_row = conversion.flip_y ? height - 1 - y : y;
            std::uint8_t const* in = source + layout.image_stride * static_cast<std::size_t>(z) + layout.row_stride * static_cast<std::size_t>(from_row);
            std::uint8_t* to = out + out_row * (static_cast<std::size_t>(z) * h + static_cast<std::size_t>(y));
            if (same) {
                std::memcpy(to, in, out_row);
                continue;
            }
            if (rgb_bytes) {
                for (std::size_t x = 0; x < w; ++x) {
                    to[x * 4 + 0] = in[x * 3 + 0];
                    to[x * 4 + 1] = in[x * 3 + 1];
                    to[x * 4 + 2] = in[x * 3 + 2];
                    to[x * 4 + 3] = 255;
                }
                continue;
            }
            if (rgba_bytes_alpha) {
                for (std::size_t x = 0; x < w; ++x) {
                    unsigned const a = in[x * 4 + 3];
                    for (std::size_t c = 0; c < 3; ++c) {
                        unsigned const value = in[x * 4 + c];
                        if (conversion.premultiply)
                            to[x * 4 + c] = static_cast<std::uint8_t>((value * a + 127) / 255);
                        else
                            to[x * 4 + c] = a == 0 ? static_cast<std::uint8_t>(value)
                                                   : static_cast<std::uint8_t>(std::min(255u, (value * 255 + a / 2) / a));
                    }
                    to[x * 4 + 3] = static_cast<std::uint8_t>(a);
                }
                continue;
            }
            for (std::size_t x = 0; x < w; ++x) {
                double c[4];
                read_client(format, type, in + x * layout.pixel, c);
                if (info.is_depth_stencil()) {
                    if (info.depth_bits != 0)
                        write_texel(shape, info.numeric, c, to + x * shape.bytes);
                    else
                        to[x] = static_cast<std::uint8_t>(c[1]);
                    if (with_stencil)
                        stencil[(static_cast<std::size_t>(z) * h + static_cast<std::size_t>(y)) * w + x] = static_cast<std::uint8_t>(c[1]);
                    continue;
                }
                if (alpha_work) {
                    if (conversion.premultiply) {
                        c[0] *= c[3];
                        c[1] *= c[3];
                        c[2] *= c[3];
                    } else if (c[3] > 0) {
                        c[0] /= c[3];
                        c[1] /= c[3];
                        c[2] /= c[3];
                    }
                }
                double v[4] = { c[0], c[1], c[2], c[3] };
                switch (info.swizzle) {
                case Swizzle::Alpha:
                    v[0] = c[3];
                    break;
                case Swizzle::LuminanceAlpha:
                    v[1] = c[3];
                    break;
                default:
                    break;
                }
                // A format without alpha, kept as one with it: alpha is one.
                if (info.swizzle == Swizzle::None && info.channels < 4)
                    v[3] = 1;
                if (narrow) {
                    for (int channel = 0; channel < 4; ++channel) {
                        std::uint8_t const bits = info.bits[channel];
                        if (bits == 0 || bits >= 8)
                            continue;
                        double const most = static_cast<double>((1u << bits) - 1);
                        v[channel] = unorm(v[channel], most) / most;
                    }
                }
                write_texel(shape, info.numeric, v, to + x * shape.bytes);
            }
        }
    }
}

void pack_pixels(VkFormat kept, Numeric numeric, bool opaque, std::uint8_t const* texels, int width, int height, GLenum format, GLenum type,
    std::size_t row_stride, std::uint8_t* out)
{
    TexelShape const shape = shape_of(kept);
    auto const w = static_cast<std::size_t>(width);
    std::size_t const in_row = w * shape.bytes;
    std::size_t const pixel = client_pixel_bytes(format, type);
    bool const same_bytes = format == GL_RGBA && type == GL_UNSIGNED_BYTE && shape.texel == Texel::U8 && shape.channels == 4
        && numeric == Numeric::UNorm;
    for (int y = 0; y < height; ++y) {
        std::uint8_t const* in = texels + in_row * static_cast<std::size_t>(y);
        std::uint8_t* to = out + row_stride * static_cast<std::size_t>(y);
        if (same_bytes) {
            std::memcpy(to, in, in_row);
            if (opaque) {
                for (std::size_t x = 0; x < w; ++x)
                    to[x * 4 + 3] = 255;
            }
            continue;
        }
        for (std::size_t x = 0; x < w; ++x) {
            double c[4];
            read_texel(shape, numeric, in + x * shape.bytes, c);
            if (opaque)
                c[3] = 1;
            write_client(format, type, c, to + x * pixel);
        }
    }
}

}
