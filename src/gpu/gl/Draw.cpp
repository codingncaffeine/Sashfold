#include "gpu/gl/Context.h"

#include "gpu/gl/Internal.h"

#include <algorithm>
#include <cmath>
#include <cstring>

// Drawing: a draw call checked as WebGL requires — nothing is read past
// the end of a bound buffer, no texture is read while it is drawn into —
// and then turned into the device's: a pipeline for the state it is drawn
// with (made once for each state, and found again after), the program's
// uniforms and textures as descriptor sets, and the vertex and index
// buffers.

namespace sashfold::gpu::gl {

using namespace vk;

namespace {

int attribute_type_bytes(GLenum type)
{
    switch (type) {
    case GL_BYTE:
    case GL_UNSIGNED_BYTE:
        return 1;
    case GL_SHORT:
    case GL_UNSIGNED_SHORT:
    case GL_HALF_FLOAT:
        return 2;
    default:
        return 4;
    }
}

int element_bytes(VertexAttribute const& attribute)
{
    if (attribute.type == GL_INT_2_10_10_10_REV || attribute.type == GL_UNSIGNED_INT_2_10_10_10_REV)
        return 4;
    return attribute.size * attribute_type_bytes(attribute.type);
}

// The device format that reads an attribute's bytes as they are, or 0
// when there is none and the values are converted first.
VkFormat attribute_format(VertexAttribute const& a)
{
    auto const pick = [&](VkFormat one, VkFormat two, VkFormat three, VkFormat four) {
        return a.size == 1 ? one : a.size == 2 ? two : a.size == 3 ? three : four;
    };
    switch (a.type) {
    case GL_BYTE:
        if (a.integer)
            return pick(format_r8_sint, format_r8g8_sint, format_r8g8b8_sint, format_r8g8b8a8_sint);
        if (a.normalized)
            return pick(format_r8_snorm, format_r8g8_snorm, format_r8g8b8_snorm, format_r8g8b8a8_snorm);
        return pick(format_r8_sscaled, format_r8g8_sscaled, format_r8g8b8_sscaled, format_r8g8b8a8_sscaled);
    case GL_UNSIGNED_BYTE:
        if (a.integer)
            return pick(format_r8_uint, format_r8g8_uint, format_r8g8b8_uint, format_r8g8b8a8_uint);
        if (a.normalized)
            return pick(format_r8_unorm, format_r8g8_unorm, format_r8g8b8_unorm, format_r8g8b8a8_unorm);
        return pick(format_r8_uscaled, format_r8g8_uscaled, format_r8g8b8_uscaled, format_r8g8b8a8_uscaled);
    case GL_SHORT:
        if (a.integer)
            return pick(format_r16_sint, format_r16g16_sint, format_r16g16b16_sint, format_r16g16b16a16_sint);
        if (a.normalized)
            return pick(format_r16_snorm, format_r16g16_snorm, format_r16g16b16_snorm, format_r16g16b16a16_snorm);
        return pick(format_r16_sscaled, format_r16g16_sscaled, format_r16g16b16_sscaled, format_r16g16b16a16_sscaled);
    case GL_UNSIGNED_SHORT:
        if (a.integer)
            return pick(format_r16_uint, format_r16g16_uint, format_r16g16b16_uint, format_r16g16b16a16_uint);
        if (a.normalized)
            return pick(format_r16_unorm, format_r16g16_unorm, format_r16g16b16_unorm, format_r16g16b16a16_unorm);
        return pick(format_r16_uscaled, format_r16g16_uscaled, format_r16g16b16_uscaled, format_r16g16b16a16_uscaled);
    case GL_INT:
        return a.integer ? pick(format_r32_sint, format_r32g32_sint, format_r32g32b32_sint, format_r32g32b32a32_sint) : 0;
    case GL_UNSIGNED_INT:
        return a.integer ? pick(format_r32_uint, format_r32g32_uint, format_r32g32b32_uint, format_r32g32b32a32_uint) : 0;
    case GL_FLOAT:
        return pick(format_r32_sfloat, format_r32g32_sfloat, format_r32g32b32_sfloat, format_r32g32b32a32_sfloat);
    case GL_HALF_FLOAT:
        return pick(format_r16_sfloat, format_r16g16_sfloat, format_r16g16b16_sfloat, format_r16g16b16a16_sfloat);
    case GL_INT_2_10_10_10_REV:
        return a.normalized ? format_a2b10g10r10_snorm : format_a2b10g10r10_sscaled;
    case GL_UNSIGNED_INT_2_10_10_10_REV:
        return a.normalized ? format_a2b10g10r10_unorm : format_a2b10g10r10_uscaled;
    default:
        return 0;
    }
}

float half_float(std::uint16_t h)
{
    int const exponent = (h >> 10) & 0x1f;
    int const mantissa = h & 0x3ff;
    float value = 0;
    if (exponent == 0)
        value = std::ldexp(static_cast<float>(mantissa), -24);
    else if (exponent == 31)
        value = mantissa ? std::nanf("") : INFINITY;
    else
        value = std::ldexp(static_cast<float>(mantissa + 1024), exponent - 25);
    return (h & 0x8000) ? -value : value;
}

// One element of an attribute as four numbers, the way the device would
// hand them to a shader.
void read_attribute(VertexAttribute const& a, std::uint8_t const* at, double* out)
{
    out[0] = out[1] = out[2] = 0;
    out[3] = 1;
    auto const scaled = [&](double value, double most) { return a.normalized ? std::max(value / most, -1.0) : value; };
    if (a.type == GL_INT_2_10_10_10_REV || a.type == GL_UNSIGNED_INT_2_10_10_10_REV) {
        std::uint32_t packed = 0;
        std::memcpy(&packed, at, 4);
        bool const is_signed = a.type == GL_INT_2_10_10_10_REV;
        for (int i = 0; i < 4; ++i) {
            int const bits = i == 3 ? 2 : 10;
            std::uint32_t const raw = (packed >> (i * 10)) & ((1u << bits) - 1);
            if (is_signed) {
                std::int32_t const value = (raw & (1u << (bits - 1))) ? static_cast<std::int32_t>(raw) - (1 << bits) : static_cast<std::int32_t>(raw);
                out[i] = scaled(value, (1 << (bits - 1)) - 1);
            } else {
                out[i] = scaled(raw, (1u << bits) - 1);
            }
        }
        return;
    }
    for (int i = 0; i < a.size; ++i) {
        switch (a.type) {
        case GL_BYTE:
            out[i] = scaled(static_cast<std::int8_t>(at[i]), 127);
            break;
        case GL_UNSIGNED_BYTE:
            out[i] = scaled(at[i], 255);
            break;
        case GL_SHORT: {
            std::int16_t value = 0;
            std::memcpy(&value, at + i * 2, 2);
            out[i] = scaled(value, 32767);
            break;
        }
        case GL_UNSIGNED_SHORT: {
            std::uint16_t value = 0;
            std::memcpy(&value, at + i * 2, 2);
            out[i] = scaled(value, 65535);
            break;
        }
        case GL_INT: {
            std::int32_t value = 0;
            std::memcpy(&value, at + i * 4, 4);
            out[i] = scaled(value, 2147483647.0);
            break;
        }
        case GL_UNSIGNED_INT: {
            std::uint32_t value = 0;
            std::memcpy(&value, at + i * 4, 4);
            out[i] = scaled(value, 4294967295.0);
            break;
        }
        case GL_HALF_FLOAT: {
            std::uint16_t value = 0;
            std::memcpy(&value, at + i * 2, 2);
            out[i] = static_cast<double>(half_float(value));
            break;
        }
        default: {
            float value = 0;
            std::memcpy(&value, at + i * 4, 4);
            out[i] = static_cast<double>(value);
            break;
        }
        }
    }
}

// Which texture of a unit a sampler type reads, and what its numbers are
// (0 float, 1 int, 2 unsigned, 3 a depth comparison).
struct SamplerKind {
    GLenum target = GL_TEXTURE_2D;
    int base = 0;
    std::int32_t view = view_type_2d;
};

SamplerKind sampler_kind(GLenum type)
{
    switch (type) {
    case GL_SAMPLER_2D:
        return { GL_TEXTURE_2D, 0, view_type_2d };
    case GL_SAMPLER_CUBE:
        return { GL_TEXTURE_CUBE_MAP, 0, view_type_cube };
    case GL_SAMPLER_3D:
        return { GL_TEXTURE_3D, 0, view_type_3d };
    case GL_SAMPLER_2D_ARRAY:
        return { GL_TEXTURE_2D_ARRAY, 0, view_type_2d_array };
    case GL_SAMPLER_2D_SHADOW:
        return { GL_TEXTURE_2D, 3, view_type_2d };
    case GL_SAMPLER_CUBE_SHADOW:
        return { GL_TEXTURE_CUBE_MAP, 3, view_type_cube };
    case GL_SAMPLER_2D_ARRAY_SHADOW:
        return { GL_TEXTURE_2D_ARRAY, 3, view_type_2d_array };
    case GL_INT_SAMPLER_2D:
        return { GL_TEXTURE_2D, 1, view_type_2d };
    case GL_INT_SAMPLER_CUBE:
        return { GL_TEXTURE_CUBE_MAP, 1, view_type_cube };
    case GL_INT_SAMPLER_3D:
        return { GL_TEXTURE_3D, 1, view_type_3d };
    case GL_INT_SAMPLER_2D_ARRAY:
        return { GL_TEXTURE_2D_ARRAY, 1, view_type_2d_array };
    case GL_UNSIGNED_INT_SAMPLER_2D:
        return { GL_TEXTURE_2D, 2, view_type_2d };
    case GL_UNSIGNED_INT_SAMPLER_CUBE:
        return { GL_TEXTURE_CUBE_MAP, 2, view_type_cube };
    case GL_UNSIGNED_INT_SAMPLER_3D:
        return { GL_TEXTURE_3D, 2, view_type_3d };
    default:
        return { GL_TEXTURE_2D_ARRAY, 2, view_type_2d_array };
    }
}

// How many vertices of a draw make whole primitives.
std::uint64_t whole_primitives(GLenum mode, std::uint64_t count)
{
    switch (mode) {
    case GL_LINES:
        return count / 2 * 2;
    case GL_TRIANGLES:
        return count / 3 * 3;
    default:
        return count;
    }
}

}

void Context::draw_arrays(GLenum mode, int first, int count, int instances, bool instanced_call)
{
    DrawCall call;
    call.mode = mode;
    call.first = first;
    call.count = count;
    call.instances = instances;
    draw(call, instanced_call ? "drawArraysInstanced" : "drawArrays");
}

void Context::draw_elements(GLenum mode, int count, GLenum type, std::int64_t offset, int instances, bool instanced_call)
{
    DrawCall call;
    call.mode = mode;
    call.indexed = true;
    call.count = count;
    call.type = type;
    call.offset = offset;
    call.instances = instances;
    draw(call, instanced_call ? "drawElementsInstanced" : "drawElements");
}

void Context::draw_range_elements(GLenum mode, std::uint32_t start, std::uint32_t end, int count, GLenum type, std::int64_t offset)
{
    if (end < start)
        return error(GL_INVALID_VALUE, "drawRangeElements: the range ends before it starts");
    DrawCall call;
    call.mode = mode;
    call.indexed = true;
    call.count = count;
    call.type = type;
    call.offset = offset;
    draw(call, "drawRangeElements");
}

void Context::draw(DrawCall const& call, char const* function)
{
    auto const refuse = [&](GLenum code, char const* why) { error(code, std::string(function) + ": " + why); };
    State const& s = m_state;
    if (call.mode > GL_TRIANGLE_FAN)
        return refuse(GL_INVALID_ENUM, "not a primitive");
    if (call.count < 0 || call.instances < 0 || (!call.indexed && call.first < 0))
        return refuse(GL_INVALID_VALUE, "a negative count");
    VertexArray& array = *m_vertex_array;
    if (call.indexed) {
        bool const wide = call.type == GL_UNSIGNED_INT && (webgl2() || enabled(Extension::OesElementIndexUint));
        if (call.type != GL_UNSIGNED_BYTE && call.type != GL_UNSIGNED_SHORT && !wide)
            return refuse(GL_INVALID_ENUM, "not a type indices can have");
        if (call.offset < 0)
            return refuse(GL_INVALID_VALUE, "a negative offset");
        if (call.offset % attribute_type_bytes(call.type) != 0)
            return refuse(GL_INVALID_OPERATION, "the offset is not a multiple of the index type's size");
        if (!array.elements)
            return refuse(GL_INVALID_OPERATION, "no buffer is bound to ELEMENT_ARRAY_BUFFER");
    }
    Target target;
    if (!resolve_target(false, target, function))
        return;
    // WebGL has one stencil reference and one pair of masks for both
    // faces: where the stencil test would run, values that differ in the
    // bits the buffer has are refused.
    if (s.stencil_test && target.has_stencil) {
        auto const held = [](int reference) { return std::clamp(reference, 0, 255); };
        if (held(s.stencil_front.reference) != held(s.stencil_back.reference)
            || ((s.stencil_front.value_mask ^ s.stencil_back.value_mask) & 0xffu) != 0
            || ((s.stencil_front.write_mask ^ s.stencil_back.write_mask) & 0xffu) != 0)
            return refuse(GL_INVALID_OPERATION, "the front and back stencil masks and references differ");
    }
    if (!m_program || !m_program->pipelines || !m_program->linked)
        return refuse(GL_INVALID_OPERATION, "no program that linked is in use");
    Program& program = *m_program;
    glsl::Program const& info = program.info;
    bool const feeding = webgl2() && m_feedback->active && !m_feedback->paused;
    if (feeding) {
        if (call.indexed)
            return refuse(GL_INVALID_OPERATION, "transform feedback records drawArrays alone");
        if (call.mode != m_feedback->primitive)
            return refuse(GL_INVALID_OPERATION, "the primitive is not the one transform feedback was begun with");
    }
    for (VertexAttribute const& attribute : array.attributes) {
        if (attribute.enabled && !attribute.buffer)
            return refuse(GL_INVALID_OPERATION, "an enabled vertex attribute array has no buffer");
    }

    // The greatest vertex the draw reads.
    IndexRange range;
    std::uint64_t last_vertex = 0;
    bool any_vertex = call.count > 0;
    // A draw of no instances reads nothing and is held to nothing.
    bool const reads = call.instances > 0;
    if (call.indexed && call.count > 0 && reads) {
        if (!index_range(*array.elements, call.type, static_cast<std::uint64_t>(call.offset), static_cast<std::uint32_t>(call.count), range))
            return refuse(GL_INVALID_OPERATION, "the indices reach past the end of the element array buffer");
        last_vertex = range.greatest;
        any_vertex = range.any;
    } else if (call.count > 0) {
        last_vertex = static_cast<std::uint64_t>(call.first) + static_cast<std::uint64_t>(call.count) - 1;
        if (last_vertex > 0x7fffffffull)
            return refuse(GL_INVALID_OPERATION, "the vertices are more than can be counted");
    }
    bool any_per_vertex = program.attribute_mask == 0;
    for (std::size_t location = 0; location < 16; ++location) {
        if (!(program.attribute_mask & (1u << location)))
            continue;
        VertexAttribute const& attribute = array.attributes[location];
        int const base = program.attribute_base[location];
        if (!attribute.enabled) {
            any_per_vertex = true;
            if (webgl2() && m_attribute_kinds[location] != base)
                return refuse(GL_INVALID_OPERATION, "a constant attribute's type is not the shader's");
            continue;
        }
        if (webgl2()) {
            bool const is_signed = attribute.type == GL_BYTE || attribute.type == GL_SHORT || attribute.type == GL_INT;
            int const given = !attribute.integer ? 0 : is_signed ? 1 : 2;
            if (given != base)
                return refuse(GL_INVALID_OPERATION, "a vertex attribute's type is not the shader's");
        }
        std::uint64_t needed = 0;
        if (attribute.divisor == 0) {
            any_per_vertex = true;
            needed = any_vertex && reads ? last_vertex + 1 : 0;
        } else if (call.instances > 0) {
            needed = static_cast<std::uint64_t>(call.instances - 1) / attribute.divisor + 1;
        }
        if (needed != 0) {
            auto const element = static_cast<std::uint64_t>(element_bytes(attribute));
            std::uint64_t const stride = attribute.stride ? static_cast<std::uint64_t>(attribute.stride) : element;
            if (static_cast<std::uint64_t>(attribute.offset) + (needed - 1) * stride + element > attribute.buffer->data.size())
                return refuse(GL_INVALID_OPERATION, "the vertices reach past the end of a vertex buffer");
        }
    }
    // ANGLE_instanced_arrays: some attribute the program reads advances
    // with each vertex.
    if (!webgl2() && !any_per_vertex && reads)
        return refuse(GL_INVALID_OPERATION, "no attribute the program reads advances with each vertex");

    // The textures the program's samplers read.
    struct Sampled {
        std::uint32_t binding = 0;
        VkImageView view = 0;
        VkSampler sampler = 0;
        std::shared_ptr<GpuImage> image;
    };
    std::vector<Sampled> sampled;
    std::array<GLenum, 32> unit_targets {};
    std::array<int, 32> unit_bases {};
    for (glsl::Uniform const& uniform : info.uniforms) {
        if (uniform.binding < 0 || type_shape(uniform.type).base != 4)
            continue;
        SamplerKind const kind = sampler_kind(uniform.type);
        for (int element = 0; element < std::max(1, uniform.size); ++element) {
            auto const binding = static_cast<std::size_t>(uniform.binding + element);
            auto const unit = static_cast<std::size_t>(binding < program.sampler_units.size() ? program.sampler_units[binding] : 0);
            if (unit_targets[unit] != 0 && (unit_targets[unit] != kind.target || unit_bases[unit] != kind.base))
                return refuse(GL_INVALID_OPERATION, "two samplers of different types read the same texture unit");
            unit_targets[unit] = kind.target;
            unit_bases[unit] = kind.base;
            Unit const& bound = m_units[unit];
            std::shared_ptr<Texture> const& texture = kind.target == GL_TEXTURE_2D ? bound.texture_2d
                : kind.target == GL_TEXTURE_CUBE_MAP                                                   ? bound.texture_cube
                : kind.target == GL_TEXTURE_3D                                                         ? bound.texture_3d
                                                                                                       : bound.texture_array;
            Sampled one;
            one.binding = static_cast<std::uint32_t>(binding);
            bool usable_texture = false;
            if (texture) {
                SamplerState const& sampling = bound.sampler ? bound.sampler->state : texture->sampling;
                usable_texture = complete(*texture, sampling);
                // A texture that is not complete is never read: black
                // stands for it, and there is no loop.
                if (usable_texture && feedback_loop(*texture))
                    return refuse(GL_INVALID_OPERATION, "a texture is read while it is attached to the framebuffer drawn into");
                if (usable_texture) {
                    int const base_level = texture->immutable ? std::min(texture->base_level, texture->immutable_levels - 1) : texture->base_level;
                    FormatInfo const& format = *texture->levels[0][static_cast<std::size_t>(base_level)].format;
                    if (webgl2()) {
                        int const has = format.is_depth_stencil() ? (sampling.compare_mode != GL_NONE ? 3 : 0)
                            : format.numeric == Numeric::Int                                           ? 1
                            : format.numeric == Numeric::UInt                                          ? 2
                                                                                                       : 0;
                        if (has != kind.base && !(kind.base == 3 && format.is_depth_stencil()))
                            return refuse(GL_INVALID_OPERATION, "a sampler's type is not its texture's");
                    }
                    if (!settle(*texture) || !texture->image)
                        return;
                    ViewKey key;
                    key.type = kind.view;
                    key.base_level = static_cast<std::uint32_t>(base_level - texture->image_base);
                    bool const mipmapped = sampling.min_filter != GL_NEAREST && sampling.min_filter != GL_LINEAR;
                    key.levels = static_cast<std::uint32_t>(mipmapped ? std::max(1, level_count(*texture)) : 1);
                    key.layers = texture->target == GL_TEXTURE_CUBE_MAP ? 6 : texture->target == GL_TEXTURE_2D_ARRAY ? texture->image->shape.layers : 1;
                    key.aspect = format.is_depth_stencil() ? aspect_depth : aspect_color;
                    switch (format.swizzle) {
                    case Swizzle::Luminance:
                        key.swizzle[0] = key.swizzle[1] = key.swizzle[2] = swizzle_r;
                        key.swizzle[3] = swizzle_one;
                        break;
                    case Swizzle::Alpha:
                        key.swizzle[0] = key.swizzle[1] = key.swizzle[2] = swizzle_zero;
                        key.swizzle[3] = swizzle_r;
                        break;
                    case Swizzle::LuminanceAlpha:
                        key.swizzle[0] = key.swizzle[1] = key.swizzle[2] = swizzle_r;
                        key.swizzle[3] = swizzle_g;
                        break;
                    case Swizzle::None:
                        break;
                    }
                    prepare(*texture->image);
                    one.view = texture->image->view(key);
                    one.sampler = sampler_for(sampling, *texture);
                    one.image = texture->image;
                }
            }
            if (!usable_texture) {
                // No texture, or one that is not complete: black, with an
                // alpha of one.
                GpuImage* const stand_in = fallback_texture(uniform.type);
                if (!stand_in)
                    return;
                ViewKey key;
                key.type = kind.view;
                key.layers = kind.target == GL_TEXTURE_CUBE_MAP ? 6 : 1;
                key.aspect = stand_in->shape.aspect;
                one.view = stand_in->view(key);
                SamplerState plain;
                plain.min_filter = GL_NEAREST;
                plain.mag_filter = GL_NEAREST;
                if (kind.base == 3)
                    plain.compare_mode = GL_COMPARE_REF_TO_TEXTURE;
                Texture none;
                if (kind.base == 3) {
                    none.levels[0][0].defined = true;
                    none.levels[0][0].format = sized_format(GL_DEPTH_COMPONENT16);
                }
                one.sampler = sampler_for(plain, none);
            }
            if (!one.view || !one.sampler)
                return;
            sampled.push_back(std::move(one));
        }
    }
    // What the fragment stage writes: every buffer drawn into has an
    // output (gl_FragColor is every buffer's), of the buffer's kind of
    // number; and 32-bit floats are not blended.
    bool const several = webgl2() || enabled(Extension::WebglDrawBuffers);
    bool const any_mask = s.color_mask[0] || s.color_mask[1] || s.color_mask[2] || s.color_mask[3];
    bool const everywhere = program.broadcasts
        && std::any_of(info.outputs.begin(), info.outputs.end(), [](glsl::Output const& output) { return output.name == "gl_FragColor"; });
    for (std::size_t i = 0; i < target.color.size(); ++i) {
        if (!target.color[i].image || !target.draws[i] || s.rasterizer_discard)
            continue;
        if (s.blend && !enabled(Extension::ExtFloatBlend) && target.color[i].format->is_float() && target.color[i].format->bits[0] == 32)
            return refuse(GL_INVALID_OPERATION, "a 32-bit float buffer is not blended");
        bool written = everywhere || (!several && i == 0);
        for (glsl::Output const& output : info.outputs) {
            if (static_cast<int>(i) < output.location || static_cast<int>(i) >= output.location + std::max(1, output.size))
                continue;
            written = true;
            if (!webgl2())
                continue;
            int const writes = type_shape(output.type).base;
            Numeric const numeric = target.color[i].format->numeric;
            int const holds = numeric == Numeric::Int ? 1 : numeric == Numeric::UInt ? 2 : 0;
            if (writes != holds)
                return refuse(GL_INVALID_OPERATION, "the fragment shader's output is not of the color buffer's type");
        }
        if (!written && any_mask)
            return refuse(GL_INVALID_OPERATION, "a buffer drawn into has no output of the fragment shader's");
    }
    if (webgl2()) {
        for (std::size_t i = 0; i < info.blocks.size(); ++i) {
            IndexedBuffer const& point = m_uniform_buffers[static_cast<std::size_t>(program.block_bindings[i])];
            if (!point.buffer)
                return refuse(GL_INVALID_OPERATION, "a uniform block has no buffer bound");
            std::int64_t const size = point.size != 0 ? point.size : static_cast<std::int64_t>(point.buffer->data.size()) - point.offset;
            if (size < info.blocks[i].size || point.offset + info.blocks[i].size > static_cast<std::int64_t>(point.buffer->data.size()))
                return refuse(GL_INVALID_OPERATION, "a uniform block's buffer is smaller than the block");
        }
    }
    std::uint64_t feedback_vertices = 0;
    if (feeding) {
        feedback_vertices = whole_primitives(call.mode, static_cast<std::uint64_t>(call.count)) * static_cast<std::uint64_t>(call.instances);
        if (m_feedback->vertices + feedback_vertices > m_feedback->capacity)
            return refuse(GL_INVALID_OPERATION, "transform feedback's buffers are too small for the draw");
    }
    if (call.count == 0 || call.instances == 0 || !any_vertex || lost())
        return;
    if (s.viewport[2] == 0 || s.viewport[3] == 0)
        return;

    // --- Everything the draw needs on the device, made before the pass. ---
    DrawingFunctions const& f = m_gpu->vk();
    ProgramPipelines& pipelines = *program.pipelines;
    PipelineKey key;
    std::array<VkBuffer, 16> vertex_buffers {};
    std::array<VkDeviceSize, 16> vertex_offsets {};
    for (std::size_t location = 0; location < 16; ++location) {
        if (!(program.attribute_mask & (1u << location)))
            continue;
        VertexAttribute const& attribute = array.attributes[location];
        key.input_mask |= 1u << location;
        PipelineKey::Input& input = key.inputs[location];
        if (!attribute.enabled) {
            // One value for every vertex: a stride of nothing.
            Room const constant = room(16);
            if (!constant.bytes)
                return;
            std::memcpy(constant.bytes, m_attribute_values[location].data(), 16);
            input.format = m_attribute_kinds[location] == 1 ? format_r32g32b32a32_sint
                : m_attribute_kinds[location] == 2          ? format_r32g32b32a32_uint
                                                            : format_r32g32b32a32_sfloat;
            vertex_buffers[location] = constant.buffer->buffer;
            vertex_offsets[location] = constant.offset;
            continue;
        }
        Buffer& buffer = *attribute.buffer;
        VkFormat format = attribute_format(attribute);
        if (format != 0 && !(m_gpu->format_properties(format).bufferFeatures & format_feature_vertex_buffer))
            format = 0;
        auto const element = static_cast<std::uint64_t>(element_bytes(attribute));
        std::uint64_t const stride = attribute.stride ? static_cast<std::uint64_t>(attribute.stride) : element;
        bool const divided = attribute.divisor > 1 && !m_gpu->features().attribute_divisor;
        if (format != 0 && !divided) {
            if (!sync_buffer(buffer))
                return;
            keep(buffer.gpu);
            input.format = format;
            input.stride = static_cast<std::uint32_t>(stride);
            input.divisor = attribute.divisor;
            vertex_buffers[location] = buffer.gpu->buffer;
            vertex_offsets[location] = static_cast<VkDeviceSize>(attribute.offset);
            continue;
        }
        // No format of the device's reads these bytes (or it cannot step
        // an attribute once every few instances): the values are worked
        // out here, one element for each vertex or instance the draw reads.
        read_back(buffer);
        std::uint64_t const elements = attribute.divisor == 0 ? last_vertex + 1 : static_cast<std::uint64_t>(call.instances);
        std::uint64_t const out_stride = static_cast<std::uint64_t>(attribute.size) * 4;
        if (elements * out_stride > (std::uint64_t { 64 } << 20))
            return refuse(GL_OUT_OF_MEMORY, "the vertices are too many to convert");
        Room const converted = room(elements * out_stride);
        if (!converted.bytes)
            return;
        std::uint64_t const from = attribute.divisor == 0 && !call.indexed ? static_cast<std::uint64_t>(call.first) : 0;
        bool const is_signed = attribute.type == GL_BYTE || attribute.type == GL_SHORT || attribute.type == GL_INT;
        for (std::uint64_t i = from; i < elements; ++i) {
            std::uint64_t const source = attribute.divisor == 0 ? i : i / attribute.divisor;
            double values[4];
            VertexAttribute plain = attribute;
            if (attribute.integer)
                plain.normalized = false;
            read_attribute(plain, buffer.data.data() + attribute.offset + source * stride, values);
            for (int c = 0; c < attribute.size; ++c) {
                std::uint8_t* const to = converted.bytes + i * out_stride + static_cast<std::uint64_t>(c) * 4;
                if (!attribute.integer) {
                    float const value = static_cast<float>(values[c]);
                    std::memcpy(to, &value, 4);
                } else if (is_signed) {
                    auto const value = static_cast<std::int32_t>(values[c]);
                    std::memcpy(to, &value, 4);
                } else {
                    auto const value = static_cast<std::uint32_t>(values[c]);
                    std::memcpy(to, &value, 4);
                }
            }
        }
        VertexAttribute as = attribute;
        as.type = !attribute.integer ? GL_FLOAT : is_signed ? GL_INT : GL_UNSIGNED_INT;
        as.normalized = false;
        input.format = attribute_format(as);
        input.stride = static_cast<std::uint32_t>(out_stride);
        input.divisor = attribute.divisor == 0 ? 0 : 1;
        vertex_buffers[location] = converted.buffer->buffer;
        vertex_offsets[location] = converted.offset;
    }

    // The indices: the element array's own where the device reads them as
    // they are, else a list made for this draw.
    bool indexed = call.indexed;
    VkBuffer index_buffer = 0;
    VkDeviceSize index_offset = 0;
    std::int32_t index_type = index_type_uint16;
    auto index_count = static_cast<std::uint32_t>(call.count);
    bool const loop = call.mode == GL_LINE_LOOP;
    bool const list = call.mode == GL_POINTS || call.mode == GL_LINES || call.mode == GL_TRIANGLES;
    bool restart = webgl2() && call.indexed && !list;
    if (call.indexed) {
        Buffer& elements = *array.elements;
        std::size_t const width = call.type == GL_UNSIGNED_BYTE ? 1 : call.type == GL_UNSIGNED_SHORT ? 2 : 4;
        bool const rewrite = width == 1 || loop || (webgl2() && range.restart && list);
        if (!rewrite) {
            if (!sync_buffer(elements))
                return;
            keep(elements.gpu);
            index_buffer = elements.gpu->buffer;
            index_offset = static_cast<VkDeviceSize>(call.offset);
            index_type = width == 2 ? index_type_uint16 : index_type_uint32;
        } else {
            std::size_t const out_width = width == 4 ? 4 : 2;
            Room const made = room((static_cast<std::uint64_t>(call.count) + 1) * out_width);
            if (!made.bytes)
                return;
            std::uint32_t const restart_in = width == 1 ? 0xffu : width == 2 ? 0xffffu : 0xffffffffu;
            std::uint32_t const restart_out = out_width == 2 ? 0xffffu : 0xffffffffu;
            std::uint8_t const* const in = elements.data.data() + call.offset;
            std::uint32_t written = 0;
            std::uint32_t run = 0; // vertices since the last restart
            auto const put = [&](std::uint32_t value) {
                if (out_width == 2) {
                    auto const two = static_cast<std::uint16_t>(value);
                    std::memcpy(made.bytes + written * 2u, &two, 2);
                } else {
                    std::memcpy(made.bytes + static_cast<std::size_t>(written) * 4u, &value, 4);
                }
                ++written;
            };
            std::uint32_t const per = call.mode == GL_LINES ? 2 : call.mode == GL_TRIANGLES ? 3 : 1;
            std::uint32_t first_index = 0;
            bool have_first = false;
            for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(call.count); ++i) {
                std::uint32_t value = 0;
                if (width == 1) {
                    value = in[i];
                } else if (width == 2) {
                    std::uint16_t two = 0;
                    std::memcpy(&two, in + i * 2u, 2);
                    value = two;
                } else {
                    std::memcpy(&value, in + static_cast<std::size_t>(i) * 4u, 4);
                }
                if (webgl2() && value == restart_in) {
                    if (list) {
                        // A restart in a list drops the primitive it cuts short.
                        written -= run % per;
                        run = 0;
                    } else {
                        put(restart_out);
                    }
                    continue;
                }
                if (!have_first) {
                    first_index = value;
                    have_first = true;
                }
                put(value);
                ++run;
            }
            if (loop && have_first)
                put(first_index);
            index_buffer = made.buffer->buffer;
            index_offset = made.offset;
            index_type = out_width == 2 ? index_type_uint16 : index_type_uint32;
            index_count = written;
        }
    } else if (loop) {
        Room const made = room((static_cast<std::uint64_t>(call.count) + 1) * 4);
        if (!made.bytes)
            return;
        for (std::uint32_t i = 0; i <= static_cast<std::uint32_t>(call.count); ++i) {
            std::uint32_t const value = static_cast<std::uint32_t>(call.first) + (i == static_cast<std::uint32_t>(call.count) ? 0 : i);
            std::memcpy(made.bytes + static_cast<std::size_t>(i) * 4u, &value, 4);
        }
        indexed = true;
        index_buffer = made.buffer->buffer;
        index_offset = made.offset;
        index_type = index_type_uint32;
        index_count = static_cast<std::uint32_t>(call.count) + 1;
    }
    if (index_count == 0)
        return;

    // The uniforms: the default block's bytes, where the round has them
    // already unless one was set since, and what GL keeps for the shaders.
    if (pipelines.round != m_submits) {
        pipelines.round = m_submits;
        pipelines.set0 = pipelines.set1 = pipelines.set2 = 0;
        pipelines.block_buffer = 0;
    }
    if (info.default_block_size > 0 && (pipelines.block_buffer == 0 || pipelines.block_pushed != program.block_version)) {
        Room const block = room(program.block.size());
        if (!block.bytes)
            return;
        std::memcpy(block.bytes, program.block.data(), program.block.size());
        pipelines.block_buffer = block.buffer->buffer;
        pipelines.block_offset = block.offset;
        pipelines.block_pushed = program.block_version;
    }
    Room builtins;
    if (info.reads_builtins) {
        builtins = room(sizeof(glsl::Builtins));
        if (!builtins.bytes)
            return;
        glsl::Builtins const values { { s.depth_range[0], s.depth_range[1], s.depth_range[1] - s.depth_range[0], 0 } };
        std::memcpy(builtins.bytes, &values, sizeof values);
    }
    std::vector<std::shared_ptr<GpuBuffer>> block_buffers;
    for (std::size_t i = 0; i < info.blocks.size(); ++i) {
        Buffer& buffer = *m_uniform_buffers[static_cast<std::size_t>(program.block_bindings[i])].buffer;
        if (!sync_buffer(buffer))
            return;
        keep(buffer.gpu);
        block_buffers.push_back(buffer.gpu);
    }
    std::size_t const feedback_buffers = feeding && m_gpu->features().transform_feedback ? info.feedback_strides.size() : 0;
    for (std::size_t i = 0; i < feedback_buffers; ++i) {
        Buffer& buffer = *m_feedback->buffers[i].buffer;
        if (!sync_buffer(buffer))
            return;
        keep(buffer.gpu);
    }

    // --- The pass, the pipeline and what is bound. ---
    if (!begin_pass(target, m_draw_framebuffer.get()))
        return;
    key.pass = m_pass->pass;
    switch (call.mode) {
    case GL_POINTS:
        key.topology = topology_point_list;
        break;
    case GL_LINES:
        key.topology = topology_line_list;
        break;
    case GL_LINE_LOOP:
    case GL_LINE_STRIP:
        key.topology = topology_line_strip;
        break;
    case GL_TRIANGLES:
        key.topology = topology_triangle_list;
        break;
    case GL_TRIANGLE_STRIP:
        key.topology = topology_triangle_strip;
        break;
    default:
        key.topology = topology_triangle_fan;
        break;
    }
    key.restart = restart ? 1 : 0;
    key.cull = !s.cull ? 0 : s.cull_face == GL_FRONT ? cull_front : s.cull_face == GL_BACK ? cull_back : cull_front_and_back;
    // GL's bottom row is the first row in memory here, which turns the
    // winding the device sees over.
    key.front_clockwise = s.front_face == GL_CCW ? 1 : 0;
    key.polygon_offset = s.polygon_offset_fill ? 1 : 0;
    key.rasterizer_discard = s.rasterizer_discard ? 1 : 0;
    key.depth_test = s.depth_test && target.has_depth ? 1 : 0;
    key.depth_write = key.depth_test && s.depth_mask ? 1 : 0;
    key.depth_func = static_cast<std::uint8_t>(compare_op(s.depth_func));
    key.stencil_test = s.stencil_test && target.has_stencil ? 1 : 0;
    StencilFace const* const faces[2] = { &s.stencil_front, &s.stencil_back };
    for (int face = 0; face < 2; ++face) {
        key.stencil[face][0] = static_cast<std::uint8_t>(stencil_op(faces[face]->fail));
        key.stencil[face][1] = static_cast<std::uint8_t>(stencil_op(faces[face]->depth_fail));
        key.stencil[face][2] = static_cast<std::uint8_t>(stencil_op(faces[face]->pass));
        key.stencil[face][3] = static_cast<std::uint8_t>(compare_op(faces[face]->func));
    }
    key.blend = s.blend ? 1 : 0;
    key.blend_equation[0] = static_cast<std::uint8_t>(blend_op(s.blend_equation_rgb));
    key.blend_equation[1] = static_cast<std::uint8_t>(blend_op(s.blend_equation_alpha));
    key.blend_factor[0] = static_cast<std::uint8_t>(blend_factor(s.blend_src_rgb));
    key.blend_factor[1] = static_cast<std::uint8_t>(blend_factor(s.blend_dst_rgb));
    key.blend_factor[2] = static_cast<std::uint8_t>(blend_factor(s.blend_src_alpha));
    key.blend_factor[3] = static_cast<std::uint8_t>(blend_factor(s.blend_dst_alpha));
    key.color_count = static_cast<std::uint8_t>(m_pass->color_count);
    std::uint8_t const mask = static_cast<std::uint8_t>((s.color_mask[0] ? 1 : 0) | (s.color_mask[1] ? 2 : 0) | (s.color_mask[2] ? 4 : 0)
        | (s.color_mask[3] ? 8 : 0));
    for (std::size_t i = 0; i < key.color_count; ++i) {
        key.color_mask[i] = mask;
        // A format without alpha is kept with an alpha of one: nothing
        // writes over it. Bit 4 marks a buffer of integers, which never blends.
        if (target.color[i].image && target.color[i].format->bits[3] == 0)
            key.color_mask[i] &= 7;
        if (target.color[i].image && target.color[i].format->is_integer())
            key.color_mask[i] |= 16;
    }
    if (!m_gpu->features().independent_blend) {
        for (std::size_t i = 1; i < key.color_count; ++i)
            key.color_mask[i] = key.color_mask[0];
    }
    key.samples = static_cast<std::uint8_t>(target.samples);
    key.alpha_to_coverage = s.sample_alpha_to_coverage && target.samples > 1 ? 1 : 0;
    key.sample_mask = 0xffffffffu;
    if (s.sample_coverage_on && target.samples > 1) {
        auto const covered = static_cast<std::uint32_t>(std::lround(static_cast<double>(s.sample_coverage) * target.samples));
        key.sample_mask = covered >= 32 ? 0xffffffffu : (1u << covered) - 1;
        if (s.sample_coverage_invert)
            key.sample_mask = ~key.sample_mask;
    }
    VkPipeline pipeline = 0;
    if (auto const found = pipelines.pipelines.find(key); found != pipelines.pipelines.end()) {
        pipeline = found->second;
    } else {
        pipeline = make_pipeline(pipelines, key, feeding);
        if (!pipeline)
            return;
        pipelines.pipelines.emplace(key, pipeline);
    }
    VkCommandBuffer const cmd = commands();
    if (pipelines.kept != m_epoch) {
        pipelines.kept = m_epoch;
        keep_other(program.pipelines);
    }
    // A pipeline that discards before rasterizing has no fragment stage,
    // and so none of the state set for one: going between the two kinds,
    // what is set while drawing is set again.
    bool const discarding = key.rasterizer_discard != 0;
    if (m_in_pass.pipeline != pipeline) {
        f.cmd_bind_pipeline(cmd, bind_point_graphics, pipeline);
        m_in_pass.pipeline = pipeline;
        if (m_in_pass.discarding != discarding)
            m_in_pass.dynamic = false;
        m_in_pass.discarding = discarding;
    }
    if (!m_in_pass.dynamic || m_in_pass.dynamic_stamp != m_dynamic_stamp) {
        m_in_pass.dynamic = true;
        m_in_pass.dynamic_stamp = m_dynamic_stamp;
        VkViewport const view { static_cast<float>(s.viewport[0]), static_cast<float>(s.viewport[1]), static_cast<float>(s.viewport[2]),
            static_cast<float>(s.viewport[3]), s.depth_range[0], s.depth_range[1] };
        f.cmd_set_viewport(cmd, 0, 1, &view);
        std::int64_t left = 0;
        std::int64_t bottom = 0;
        std::int64_t right = target.width;
        std::int64_t top = target.height;
        if (s.scissor_test) {
            left = std::max<std::int64_t>(left, s.scissor[0]);
            bottom = std::max<std::int64_t>(bottom, s.scissor[1]);
            right = std::min<std::int64_t>(right, static_cast<std::int64_t>(s.scissor[0]) + s.scissor[2]);
            top = std::min<std::int64_t>(top, static_cast<std::int64_t>(s.scissor[1]) + s.scissor[3]);
        }
        VkRect2D const cut { { static_cast<std::int32_t>(std::min(left, right)), static_cast<std::int32_t>(std::min(bottom, top)) },
            { static_cast<std::uint32_t>(std::max<std::int64_t>(0, right - left)), static_cast<std::uint32_t>(std::max<std::int64_t>(0, top - bottom)) } };
        f.cmd_set_scissor(cmd, 0, 1, &cut);
        f.cmd_set_line_width(cmd, m_gpu->features().wide_lines ? std::clamp(s.line_width, m_limits.line_width[0], m_limits.line_width[1]) : 1.0f);
        f.cmd_set_depth_bias(cmd, s.polygon_offset_units, 0, s.polygon_offset_factor);
        if (!discarding) {
            f.cmd_set_blend_constants(cmd, s.blend_color);
            f.cmd_set_stencil_compare_mask(cmd, stencil_face_front, s.stencil_front.value_mask & 0xffu);
            f.cmd_set_stencil_compare_mask(cmd, stencil_face_back, s.stencil_back.value_mask & 0xffu);
            f.cmd_set_stencil_write_mask(cmd, stencil_face_front, s.stencil_front.write_mask & 0xffu);
            f.cmd_set_stencil_write_mask(cmd, stencil_face_back, s.stencil_back.write_mask & 0xffu);
            f.cmd_set_stencil_reference(cmd, stencil_face_front, static_cast<std::uint32_t>(std::clamp(s.stencil_front.reference, 0, 255)));
            f.cmd_set_stencil_reference(cmd, stencil_face_back, static_cast<std::uint32_t>(std::clamp(s.stencil_back.reference, 0, 255)));
        }
    }

    auto const new_set = [&](VkDescriptorSetLayout layout) -> VkDescriptorSet {
        for (int attempt = 0; attempt < 2; ++attempt) {
            VkDescriptorPool const pool = descriptor_pool(attempt == 1);
            if (!pool)
                return 0;
            VkDescriptorSetAllocateInfo const allocate { st::descriptor_set_allocate_info, nullptr, pool, 1, &layout };
            VkDescriptorSet set = 0;
            if (f.allocate_descriptor_sets(m_gpu->device(), &allocate, &set) == success)
                return set;
        }
        fail("no descriptor set");
        return 0;
    };
    // Set 0: the default block and GL's own values, each at its place in
    // this round's room.
    if (info.default_block_size > 0 || info.reads_builtins) {
        VkBuffer const buffers[2] = { info.default_block_size > 0 ? pipelines.block_buffer : 0, info.reads_builtins ? builtins.buffer->buffer : 0 };
        if (!pipelines.set0 || pipelines.set0_buffers[0] != buffers[0] || pipelines.set0_buffers[1] != buffers[1]) {
            pipelines.set0 = new_set(pipelines.set_layouts[0]);
            if (!pipelines.set0)
                return;
            pipelines.set0_buffers[0] = buffers[0];
            pipelines.set0_buffers[1] = buffers[1];
            VkDescriptorBufferInfo const infos[2] = { { buffers[0], 0, static_cast<VkDeviceSize>(std::max(1, info.default_block_size)) },
                { buffers[1], 0, sizeof(glsl::Builtins) } };
            VkWriteDescriptorSet writes[2];
            std::uint32_t count = 0;
            for (std::uint32_t binding = 0; binding < 2; ++binding) {
                if (buffers[binding])
                    writes[count++] = { st::write_descriptor_set, nullptr, pipelines.set0, binding, 0, 1, descriptor_uniform_buffer_dynamic, nullptr,
                        &infos[binding], nullptr };
            }
            f.update_descriptor_sets(m_gpu->device(), count, writes, 0, nullptr);
        }
        std::uint32_t offsets[2];
        std::uint32_t count = 0;
        if (buffers[0])
            offsets[count++] = static_cast<std::uint32_t>(pipelines.block_offset);
        if (buffers[1])
            offsets[count++] = static_cast<std::uint32_t>(builtins.offset);
        f.cmd_bind_descriptor_sets(cmd, bind_point_graphics, pipelines.layout, 0, 1, &pipelines.set0, count, offsets);
    }
    // Set 1: the textures, made again only when what a sampler reads changed.
    if (!sampled.empty()) {
        std::vector<std::uint64_t> made_of;
        made_of.reserve(sampled.size() * 2);
        for (Sampled const& one : sampled) {
            made_of.push_back(one.view);
            made_of.push_back(one.sampler);
            if (one.image)
                keep(one.image);
        }
        if (!pipelines.set1 || pipelines.set1_made_of != made_of) {
            pipelines.set1 = new_set(pipelines.set_layouts[1]);
            if (!pipelines.set1)
                return;
            std::vector<VkDescriptorImageInfo> images(sampled.size());
            std::vector<VkWriteDescriptorSet> writes(sampled.size());
            for (std::size_t i = 0; i < sampled.size(); ++i) {
                images[i] = { sampled[i].sampler, sampled[i].view, layout_general };
                writes[i] = { st::write_descriptor_set, nullptr, pipelines.set1, sampled[i].binding, 0, 1, descriptor_combined_image_sampler,
                    &images[i], nullptr, nullptr };
            }
            f.update_descriptor_sets(m_gpu->device(), static_cast<std::uint32_t>(writes.size()), writes.data(), 0, nullptr);
            pipelines.set1_made_of = std::move(made_of);
        }
        f.cmd_bind_descriptor_sets(cmd, bind_point_graphics, pipelines.layout, 1, 1, &pipelines.set1, 0, nullptr);
    }
    // Set 2: the named uniform blocks, each at its buffer's offset.
    if (!info.blocks.empty()) {
        std::vector<std::uint64_t> made_of;
        for (std::shared_ptr<GpuBuffer> const& buffer : block_buffers)
            made_of.push_back(buffer->buffer);
        if (!pipelines.set2 || pipelines.set2_made_of != made_of) {
            pipelines.set2 = new_set(pipelines.set_layouts[2]);
            if (!pipelines.set2)
                return;
            std::vector<VkDescriptorBufferInfo> buffers(info.blocks.size());
            std::vector<VkWriteDescriptorSet> writes(info.blocks.size());
            for (std::size_t i = 0; i < info.blocks.size(); ++i) {
                buffers[i] = { block_buffers[i]->buffer, 0, static_cast<VkDeviceSize>(std::max(1, info.blocks[i].size)) };
                writes[i] = { st::write_descriptor_set, nullptr, pipelines.set2, static_cast<std::uint32_t>(info.blocks[i].binding), 0, 1,
                    descriptor_uniform_buffer_dynamic, nullptr, &buffers[i], nullptr };
            }
            f.update_descriptor_sets(m_gpu->device(), static_cast<std::uint32_t>(writes.size()), writes.data(), 0, nullptr);
            pipelines.set2_made_of = std::move(made_of);
        }
        // Dynamic offsets go in the order of the bindings' numbers.
        std::vector<std::pair<int, std::uint32_t>> ordered;
        for (std::size_t i = 0; i < info.blocks.size(); ++i)
            ordered.emplace_back(info.blocks[i].binding,
                static_cast<std::uint32_t>(m_uniform_buffers[static_cast<std::size_t>(program.block_bindings[i])].offset));
        std::sort(ordered.begin(), ordered.end());
        std::vector<std::uint32_t> offsets;
        for (auto const& [binding, offset] : ordered)
            offsets.push_back(offset);
        f.cmd_bind_descriptor_sets(cmd, bind_point_graphics, pipelines.layout, 2, 1, &pipelines.set2, static_cast<std::uint32_t>(offsets.size()),
            offsets.data());
    }
    for (std::uint32_t location = 0; location < 16; ++location) {
        if (key.input_mask & (1u << location))
            f.cmd_bind_vertex_buffers(cmd, location, 1, &vertex_buffers[location], &vertex_offsets[location]);
    }
    if (feedback_buffers != 0) {
        std::array<VkBuffer, 4> buffers {};
        std::array<VkDeviceSize, 4> offsets {};
        std::array<VkDeviceSize, 4> sizes {};
        for (std::size_t i = 0; i < feedback_buffers; ++i) {
            IndexedBuffer const& point = m_feedback->buffers[i];
            buffers[i] = point.buffer->gpu->buffer;
            offsets[i] = static_cast<VkDeviceSize>(point.offset) + m_feedback->written[i];
            sizes[i] = point.buffer->gpu->size - offsets[i];
        }
        f.cmd_bind_transform_feedback_buffers(cmd, 0, static_cast<std::uint32_t>(feedback_buffers), buffers.data(), offsets.data(), sizes.data());
        f.cmd_begin_transform_feedback(cmd, 0, 0, nullptr, nullptr);
    }
    auto const instances = static_cast<std::uint32_t>(call.instances);
    if (indexed) {
        f.cmd_bind_index_buffer(cmd, index_buffer, index_offset, index_type);
        f.cmd_draw_indexed(cmd, index_count, instances, 0, 0, 0);
    } else {
        f.cmd_draw(cmd, index_count, instances, static_cast<std::uint32_t>(call.first), 0);
    }
    if (feedback_buffers != 0)
        f.cmd_end_transform_feedback(cmd, 0, 0, nullptr, nullptr);
    if (feeding) {
        for (std::size_t i = 0; i < info.feedback_strides.size() && i < m_feedback->buffers.size(); ++i) {
            m_feedback->written[i] += feedback_vertices * static_cast<std::uint64_t>(info.feedback_strides[i]);
            if (Buffer* const buffer = m_feedback->buffers[i].buffer.get(); buffer && feedback_buffers != 0) {
                buffer->gpu_newer = true;
                buffer->ranges.clear();
            }
        }
        m_feedback->vertices += feedback_vertices;
        if (m_query_feedback) {
            std::uint64_t const per = call.mode == GL_TRIANGLES ? 3 : call.mode == GL_LINES ? 2 : 1;
            m_query_feedback->result += feedback_vertices / per;
        }
    }
    if (target.is_default)
        drawing_buffer_changed();
}

VkPipeline Context::make_pipeline(ProgramPipelines& pipelines, PipelineKey const& key, bool feeding)
{
    static_cast<void>(feeding);
    VkPipelineShaderStageCreateInfo const stages[2] = {
        { st::pipeline_shader_stage_create_info, nullptr, 0, shader_stage_vertex, pipelines.vertex, "main", nullptr },
        { st::pipeline_shader_stage_create_info, nullptr, 0, shader_stage_fragment, pipelines.fragment, "main", nullptr },
    };
    std::vector<VkVertexInputBindingDescription> bindings;
    std::vector<VkVertexInputAttributeDescription> attributes;
    std::vector<VkVertexInputBindingDivisorDescriptionEXT> divisors;
    for (std::uint32_t location = 0; location < 16; ++location) {
        if (!(key.input_mask & (1u << location)))
            continue;
        PipelineKey::Input const& input = key.inputs[location];
        bindings.push_back({ location, input.stride, input.divisor != 0 ? input_rate_instance : input_rate_vertex });
        attributes.push_back({ location, location, input.format, 0 });
        if (input.divisor > 1)
            divisors.push_back({ location, input.divisor });
    }
    VkPipelineVertexInputDivisorStateCreateInfoEXT const divisor_state { st::pipeline_vertex_input_divisor_state_create_info, nullptr,
        static_cast<std::uint32_t>(divisors.size()), divisors.data() };
    VkPipelineVertexInputStateCreateInfo const input { st::pipeline_vertex_input_state_create_info, divisors.empty() ? nullptr : &divisor_state, 0,
        static_cast<std::uint32_t>(bindings.size()), bindings.data(), static_cast<std::uint32_t>(attributes.size()), attributes.data() };
    VkPipelineInputAssemblyStateCreateInfo const assembly { st::pipeline_input_assembly_state_create_info, nullptr, 0, key.topology, key.restart };
    VkPipelineViewportStateCreateInfo const viewport { st::pipeline_viewport_state_create_info, nullptr, 0, 1, nullptr, 1, nullptr };
    // In GL the last vertex of a primitive is the one a flat varying takes.
    VkPipelineRasterizationProvokingVertexStateCreateInfoEXT const provoking { st::pipeline_rasterization_provoking_vertex_state_create_info, nullptr,
        provoking_vertex_last };
    VkPipelineRasterizationStateCreateInfo const raster { st::pipeline_rasterization_state_create_info,
        m_gpu->features().provoking_vertex_last ? &provoking : nullptr, 0, 0, key.rasterizer_discard, polygon_fill, key.cull,
        key.front_clockwise ? front_face_clockwise : front_face_counter_clockwise, key.polygon_offset, 0, 0, 0, 1 };
    std::uint32_t const sample_mask = key.sample_mask;
    VkPipelineMultisampleStateCreateInfo const multisample { st::pipeline_multisample_state_create_info, nullptr, 0, sample_bits(key.samples), 0, 0,
        &sample_mask, key.alpha_to_coverage, 0 };
    auto const face = [&](int which) {
        return VkStencilOpState { key.stencil[which][0], key.stencil[which][2], key.stencil[which][1], key.stencil[which][3], 0xff, 0xff, 0 };
    };
    VkPipelineDepthStencilStateCreateInfo const depth_stencil { st::pipeline_depth_stencil_state_create_info, nullptr, 0, key.depth_test,
        key.depth_write, key.depth_func, 0, key.stencil_test, face(0), face(1), 0, 1 };
    std::array<VkPipelineColorBlendAttachmentState, Framebuffer::max_color> attachments {};
    for (std::size_t i = 0; i < key.color_count; ++i) {
        bool const integers = (key.color_mask[i] & 16) != 0;
        attachments[i] = { key.blend && !integers ? 1u : 0u, key.blend_factor[0], key.blend_factor[1], key.blend_equation[0], key.blend_factor[2],
            key.blend_factor[3], key.blend_equation[1], static_cast<VkFlags>(key.color_mask[i] & 15) };
    }
    VkPipelineColorBlendStateCreateInfo const blending { st::pipeline_color_blend_state_create_info, nullptr, 0, 0, 0, key.color_count,
        attachments.data(), { 0, 0, 0, 0 } };
    std::int32_t const dynamic_states[8] = { dynamic_viewport, dynamic_scissor, dynamic_line_width, dynamic_depth_bias, dynamic_blend_constants,
        dynamic_stencil_compare_mask, dynamic_stencil_write_mask, dynamic_stencil_reference };
    // Discarding before rasterizing, there is no fragment stage and none
    // of what belongs to one.
    bool const discarding = key.rasterizer_discard != 0;
    VkPipelineDynamicStateCreateInfo const dynamic { st::pipeline_dynamic_state_create_info, nullptr, 0, discarding ? 4u : 8u, dynamic_states };
    VkGraphicsPipelineCreateInfo const create { st::graphics_pipeline_create_info, nullptr, 0, discarding ? 1u : 2u, stages, &input, &assembly,
        nullptr, &viewport, &raster, discarding ? nullptr : &multisample, discarding ? nullptr : &depth_stencil, discarding ? nullptr : &blending,
        &dynamic, pipelines.layout, key.pass, 0, 0, -1 };
    VkPipeline pipeline = 0;
    if (VkResult const r = m_gpu->vk().create_graphics_pipelines(m_gpu->device(), 0, 1, &create, nullptr, &pipeline); r != success) {
        m_gpu->note(r);
        error(GL_OUT_OF_MEMORY, "the device refused a pipeline");
        return 0;
    }
    return pipeline;
}

}
