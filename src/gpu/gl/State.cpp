#include "gpu/gl/Context.h"

#include "gpu/gl/Internal.h"

#include <algorithm>
#include <cmath>

// The fixed state: what enable, the blend, depth, stencil and raster calls
// set, pixelStorei, and what getParameter answers.

namespace sashfold::gpu::gl {

namespace {

bool is_compare(GLenum func)
{
    return func >= GL_NEVER && func <= GL_ALWAYS;
}

bool is_stencil_op(GLenum op)
{
    switch (op) {
    case GL_KEEP:
    case GL_ZERO:
    case GL_REPLACE:
    case GL_INCR:
    case GL_DECR:
    case GL_INVERT:
    case GL_INCR_WRAP:
    case GL_DECR_WRAP:
        return true;
    default:
        return false;
    }
}

bool is_blend_factor(GLenum factor, bool as_destination, bool webgl2)
{
    switch (factor) {
    case GL_ZERO:
    case GL_ONE:
    case GL_SRC_COLOR:
    case GL_ONE_MINUS_SRC_COLOR:
    case GL_DST_COLOR:
    case GL_ONE_MINUS_DST_COLOR:
    case GL_SRC_ALPHA:
    case GL_ONE_MINUS_SRC_ALPHA:
    case GL_DST_ALPHA:
    case GL_ONE_MINUS_DST_ALPHA:
    case GL_CONSTANT_COLOR:
    case GL_ONE_MINUS_CONSTANT_COLOR:
    case GL_CONSTANT_ALPHA:
    case GL_ONE_MINUS_CONSTANT_ALPHA:
        return true;
    case GL_SRC_ALPHA_SATURATE:
        return !as_destination || webgl2;
    default:
        return false;
    }
}

bool is_constant_color(GLenum factor)
{
    return factor == GL_CONSTANT_COLOR || factor == GL_ONE_MINUS_CONSTANT_COLOR;
}

bool is_constant_alpha(GLenum factor)
{
    return factor == GL_CONSTANT_ALPHA || factor == GL_ONE_MINUS_CONSTANT_ALPHA;
}

float clamp01(float value)
{
    if (std::isnan(value))
        return 0;
    return std::clamp(value, 0.0f, 1.0f);
}

}

void Context::active_texture(GLenum texture)
{
    if (texture < GL_TEXTURE0 || texture >= GL_TEXTURE0 + static_cast<GLenum>(m_limits.max_combined_texture_units))
        return error(GL_INVALID_ENUM, "activeTexture: no such texture unit");
    m_state.active_unit = texture - GL_TEXTURE0;
}

void Context::blend_color(float r, float g, float b, float a)
{
    // Kept unclamped where the drawing buffer could be floating point;
    // clamped when the blend is done for a fixed-point one.
    bool const wide = webgl2() || enabled(Extension::WebglColorBufferFloat) || enabled(Extension::ExtColorBufferHalfFloat);
    float const values[4] = { r, g, b, a };
    for (int i = 0; i < 4; ++i)
        m_state.blend_color[i] = wide ? (std::isnan(values[i]) ? 0 : values[i]) : clamp01(values[i]);
    ++m_dynamic_stamp;
}

void Context::blend_equation_separate(GLenum rgb, GLenum alpha)
{
    auto const valid = [&](GLenum equation) {
        if (equation == GL_FUNC_ADD || equation == GL_FUNC_SUBTRACT || equation == GL_FUNC_REVERSE_SUBTRACT)
            return true;
        return (equation == GL_MIN || equation == GL_MAX) && (webgl2() || enabled(Extension::ExtBlendMinmax));
    };
    if (!valid(rgb) || !valid(alpha))
        return error(GL_INVALID_ENUM, "blendEquation: not a blend equation");
    m_state.blend_equation_rgb = rgb;
    m_state.blend_equation_alpha = alpha;
}

void Context::blend_func_separate(GLenum src_rgb, GLenum dst_rgb, GLenum src_alpha, GLenum dst_alpha)
{
    if (!is_blend_factor(src_rgb, false, webgl2()) || !is_blend_factor(src_alpha, false, webgl2()) || !is_blend_factor(dst_rgb, true, webgl2())
        || !is_blend_factor(dst_alpha, true, webgl2()))
        return error(GL_INVALID_ENUM, "blendFunc: not a blend factor");
    // WebGL: a constant color and a constant alpha cannot be the source and
    // the destination of one blend.
    if ((is_constant_color(src_rgb) && is_constant_alpha(dst_rgb)) || (is_constant_alpha(src_rgb) && is_constant_color(dst_rgb)))
        return error(GL_INVALID_OPERATION, "blendFunc: constant color and constant alpha cannot be used together");
    m_state.blend_src_rgb = src_rgb;
    m_state.blend_dst_rgb = dst_rgb;
    m_state.blend_src_alpha = src_alpha;
    m_state.blend_dst_alpha = dst_alpha;
}

void Context::clear_color(float r, float g, float b, float a)
{
    float const values[4] = { r, g, b, a };
    for (int i = 0; i < 4; ++i)
        m_state.clear_color[i] = std::isnan(values[i]) ? 0 : values[i];
}

void Context::clear_depth(float depth)
{
    m_state.clear_depth = clamp01(depth);
}

void Context::clear_stencil(int stencil)
{
    m_state.clear_stencil = stencil;
}

void Context::color_mask(bool r, bool g, bool b, bool a)
{
    m_state.color_mask[0] = r;
    m_state.color_mask[1] = g;
    m_state.color_mask[2] = b;
    m_state.color_mask[3] = a;
}

void Context::cull_face(GLenum mode)
{
    if (mode != GL_FRONT && mode != GL_BACK && mode != GL_FRONT_AND_BACK)
        return error(GL_INVALID_ENUM, "cullFace: not a face");
    m_state.cull_face = mode;
}

void Context::depth_func(GLenum func)
{
    if (!is_compare(func))
        return error(GL_INVALID_ENUM, "depthFunc: not a comparison");
    m_state.depth_func = func;
}

void Context::depth_mask(bool flag)
{
    m_state.depth_mask = flag;
}

void Context::depth_range(float near_plane, float far_plane)
{
    if (near_plane > far_plane)
        return error(GL_INVALID_OPERATION, "depthRange: the near plane is beyond the far one");
    near_plane = clamp01(near_plane);
    far_plane = clamp01(far_plane);
    m_state.depth_range[0] = near_plane;
    m_state.depth_range[1] = far_plane;
    ++m_dynamic_stamp;
}

void Context::set_capability(GLenum capability, bool on)
{
    switch (capability) {
    case GL_BLEND:
        m_state.blend = on;
        break;
    case GL_CULL_FACE:
        m_state.cull = on;
        break;
    case GL_DEPTH_TEST:
        m_state.depth_test = on;
        break;
    case GL_DITHER:
        m_state.dither = on;
        break;
    case GL_POLYGON_OFFSET_FILL:
        m_state.polygon_offset_fill = on;
        break;
    case GL_SAMPLE_ALPHA_TO_COVERAGE:
        m_state.sample_alpha_to_coverage = on;
        break;
    case GL_SAMPLE_COVERAGE:
        m_state.sample_coverage_on = on;
        break;
    case GL_SCISSOR_TEST:
        m_state.scissor_test = on;
        ++m_dynamic_stamp;
        break;
    case GL_STENCIL_TEST:
        m_state.stencil_test = on;
        break;
    case GL_RASTERIZER_DISCARD:
        if (!webgl2())
            return error(GL_INVALID_ENUM, "enable: not a capability");
        m_state.rasterizer_discard = on;
        break;
    default:
        return error(GL_INVALID_ENUM, "enable: not a capability");
    }
}

bool Context::is_enabled(GLenum capability)
{
    switch (capability) {
    case GL_BLEND:
        return m_state.blend;
    case GL_CULL_FACE:
        return m_state.cull;
    case GL_DEPTH_TEST:
        return m_state.depth_test;
    case GL_DITHER:
        return m_state.dither;
    case GL_POLYGON_OFFSET_FILL:
        return m_state.polygon_offset_fill;
    case GL_SAMPLE_ALPHA_TO_COVERAGE:
        return m_state.sample_alpha_to_coverage;
    case GL_SAMPLE_COVERAGE:
        return m_state.sample_coverage_on;
    case GL_SCISSOR_TEST:
        return m_state.scissor_test;
    case GL_STENCIL_TEST:
        return m_state.stencil_test;
    case GL_RASTERIZER_DISCARD:
        if (webgl2())
            return m_state.rasterizer_discard;
        break;
    default:
        break;
    }
    error(GL_INVALID_ENUM, "isEnabled: not a capability");
    return false;
}

void Context::front_face(GLenum mode)
{
    if (mode != GL_CW && mode != GL_CCW)
        return error(GL_INVALID_ENUM, "frontFace: not a winding");
    m_state.front_face = mode;
}

void Context::hint(GLenum target, GLenum mode)
{
    bool const derivative = target == GL_FRAGMENT_SHADER_DERIVATIVE_HINT && (webgl2() || enabled(Extension::OesStandardDerivatives));
    if (target != GL_GENERATE_MIPMAP_HINT && !derivative)
        return error(GL_INVALID_ENUM, "hint: not a hint");
    if (mode != GL_DONT_CARE && mode != GL_FASTEST && mode != GL_NICEST)
        return error(GL_INVALID_ENUM, "hint: not a mode");
    (derivative ? m_state.derivative_hint : m_state.mipmap_hint) = mode;
}

void Context::line_width(float width)
{
    if (!(width > 0))
        return error(GL_INVALID_VALUE, "lineWidth: the width is not positive");
    m_state.line_width = width;
    ++m_dynamic_stamp;
}

void Context::pixel_store(GLenum name, int value)
{
    auto const not_negative = [&](int& into) {
        if (value < 0)
            return error(GL_INVALID_VALUE, "pixelStorei: a negative value");
        into = value;
    };
    switch (name) {
    case GL_UNPACK_ALIGNMENT:
    case GL_PACK_ALIGNMENT:
        if (value != 1 && value != 2 && value != 4 && value != 8)
            return error(GL_INVALID_VALUE, "pixelStorei: an alignment is 1, 2, 4 or 8");
        (name == GL_UNPACK_ALIGNMENT ? m_store.unpack_alignment : m_store.pack_alignment) = value;
        return;
    case GL_UNPACK_FLIP_Y_WEBGL:
        m_store.unpack_flip_y = value != 0;
        return;
    case GL_UNPACK_PREMULTIPLY_ALPHA_WEBGL:
        m_store.unpack_premultiply_alpha = value != 0;
        return;
    case GL_UNPACK_COLORSPACE_CONVERSION_WEBGL:
        if (static_cast<GLenum>(value) != GL_NONE && static_cast<GLenum>(value) != GL_BROWSER_DEFAULT_WEBGL)
            return error(GL_INVALID_VALUE, "pixelStorei: not a color space conversion");
        m_store.unpack_colorspace_conversion = static_cast<GLenum>(value);
        return;
    default:
        break;
    }
    if (webgl2()) {
        switch (name) {
        case GL_UNPACK_ROW_LENGTH:
            return not_negative(m_store.unpack_row_length);
        case GL_UNPACK_SKIP_ROWS:
            return not_negative(m_store.unpack_skip_rows);
        case GL_UNPACK_SKIP_PIXELS:
            return not_negative(m_store.unpack_skip_pixels);
        case GL_UNPACK_SKIP_IMAGES:
            return not_negative(m_store.unpack_skip_images);
        case GL_UNPACK_IMAGE_HEIGHT:
            return not_negative(m_store.unpack_image_height);
        case GL_PACK_ROW_LENGTH:
            return not_negative(m_store.pack_row_length);
        case GL_PACK_SKIP_ROWS:
            return not_negative(m_store.pack_skip_rows);
        case GL_PACK_SKIP_PIXELS:
            return not_negative(m_store.pack_skip_pixels);
        default:
            break;
        }
    }
    error(GL_INVALID_ENUM, "pixelStorei: not a pixel store parameter");
}

void Context::polygon_offset(float factor, float units)
{
    m_state.polygon_offset_factor = std::isnan(factor) ? 0 : factor;
    m_state.polygon_offset_units = std::isnan(units) ? 0 : units;
    ++m_dynamic_stamp;
}

void Context::sample_coverage(float value, bool invert)
{
    m_state.sample_coverage = clamp01(value);
    m_state.sample_coverage_invert = invert;
}

void Context::scissor(int x, int y, int width, int height)
{
    if (width < 0 || height < 0)
        return error(GL_INVALID_VALUE, "scissor: a negative size");
    m_state.scissor[0] = x;
    m_state.scissor[1] = y;
    m_state.scissor[2] = width;
    m_state.scissor[3] = height;
    ++m_dynamic_stamp;
}

void Context::viewport(int x, int y, int width, int height)
{
    if (width < 0 || height < 0)
        return error(GL_INVALID_VALUE, "viewport: a negative size");
    m_state.viewport[0] = x;
    m_state.viewport[1] = y;
    m_state.viewport[2] = std::min(width, m_limits.max_viewport[0]);
    m_state.viewport[3] = std::min(height, m_limits.max_viewport[1]);
    ++m_dynamic_stamp;
}

void Context::stencil_func_separate(GLenum face, GLenum func, int reference, std::uint32_t mask)
{
    if (face != GL_FRONT && face != GL_BACK && face != GL_FRONT_AND_BACK)
        return error(GL_INVALID_ENUM, "stencilFunc: not a face");
    if (!is_compare(func))
        return error(GL_INVALID_ENUM, "stencilFunc: not a comparison");
    for (StencilFace* side : { &m_state.stencil_front, &m_state.stencil_back }) {
        if ((side == &m_state.stencil_front && face == GL_BACK) || (side == &m_state.stencil_back && face == GL_FRONT))
            continue;
        side->func = func;
        side->reference = reference;
        side->value_mask = mask;
    }
    ++m_dynamic_stamp;
}

void Context::stencil_mask_separate(GLenum face, std::uint32_t mask)
{
    if (face != GL_FRONT && face != GL_BACK && face != GL_FRONT_AND_BACK)
        return error(GL_INVALID_ENUM, "stencilMask: not a face");
    if (face != GL_BACK)
        m_state.stencil_front.write_mask = mask;
    if (face != GL_FRONT)
        m_state.stencil_back.write_mask = mask;
    ++m_dynamic_stamp;
}

void Context::stencil_op_separate(GLenum face, GLenum fail, GLenum depth_fail, GLenum pass)
{
    if (face != GL_FRONT && face != GL_BACK && face != GL_FRONT_AND_BACK)
        return error(GL_INVALID_ENUM, "stencilOp: not a face");
    if (!is_stencil_op(fail) || !is_stencil_op(depth_fail) || !is_stencil_op(pass))
        return error(GL_INVALID_ENUM, "stencilOp: not a stencil operation");
    for (StencilFace* side : { &m_state.stencil_front, &m_state.stencil_back }) {
        if ((side == &m_state.stencil_front && face == GL_BACK) || (side == &m_state.stencil_back && face == GL_FRONT))
            continue;
        side->fail = fail;
        side->depth_fail = depth_fail;
        side->pass = pass;
    }
}

Param Context::get_parameter(GLenum name)
{
    State const& s = m_state;
    auto const floats = [](std::initializer_list<float> values) { return Param::of_floats(std::vector<double>(values.begin(), values.end())); };
    auto const ints = [](std::initializer_list<double> values) { return Param::of_ints(values); };
    // The bits of the buffer drawn into.
    auto const bits = [&](int which) -> Param {
        Target target;
        bool ok = false;
        if (m_draw_framebuffer)
            ok = resolve_framebuffer(m_draw_framebuffer.get(), target);
        else {
            default_target(target);
            ok = true;
        }
        if (!ok)
            return Param::of_int(0);
        if (which < 4) {
            FormatInfo const* format = nullptr;
            for (TargetImage const& color : target.color) {
                if (color.image) {
                    format = color.format;
                    break;
                }
            }
            return Param::of_int(format ? format->bits[which] : 0);
        }
        if (which == 4)
            return Param::of_int(target.has_depth && target.depth_stencil.format ? target.depth_stencil.format->depth_bits : 0);
        if (which == 5)
            return Param::of_int(target.has_stencil && target.depth_stencil.format ? target.depth_stencil.format->stencil_bits : 0);
        if (which == 6)
            return Param::of_int(target.samples > 1 ? 1 : 0);
        return Param::of_int(target.samples > 1 ? target.samples : 0);
    };
    switch (name) {
    case GL_ACTIVE_TEXTURE:
        return Param::of_uint(GL_TEXTURE0 + s.active_unit);
    case GL_ALIASED_LINE_WIDTH_RANGE:
        return floats({ m_limits.line_width[0], m_limits.line_width[1] });
    case GL_ALIASED_POINT_SIZE_RANGE:
        return floats({ m_limits.point_size[0], m_limits.point_size[1] });
    case GL_ALPHA_BITS:
        return bits(3);
    case GL_ARRAY_BUFFER_BINDING:
        return Param::of_object(m_array_buffer);
    case GL_BLEND:
        return Param::of_bool(s.blend);
    case GL_BLEND_COLOR:
        return floats({ s.blend_color[0], s.blend_color[1], s.blend_color[2], s.blend_color[3] });
    case GL_BLEND_DST_ALPHA:
        return Param::of_uint(s.blend_dst_alpha);
    case GL_BLEND_DST_RGB:
        return Param::of_uint(s.blend_dst_rgb);
    case GL_BLEND_EQUATION_ALPHA:
        return Param::of_uint(s.blend_equation_alpha);
    case GL_BLEND_EQUATION_RGB:
        return Param::of_uint(s.blend_equation_rgb);
    case GL_BLEND_SRC_ALPHA:
        return Param::of_uint(s.blend_src_alpha);
    case GL_BLEND_SRC_RGB:
        return Param::of_uint(s.blend_src_rgb);
    case GL_BLUE_BITS:
        return bits(2);
    case GL_COLOR_CLEAR_VALUE:
        return floats({ s.clear_color[0], s.clear_color[1], s.clear_color[2], s.clear_color[3] });
    case GL_COLOR_WRITEMASK:
        return Param::of_bools({ s.color_mask[0], s.color_mask[1], s.color_mask[2], s.color_mask[3] });
    case GL_COMPRESSED_TEXTURE_FORMATS: {
        std::vector<double> formats;
        auto const range = [&](GLenum first, int count) {
            for (int i = 0; i < count; ++i)
                formats.push_back(first + static_cast<GLenum>(i));
        };
        if (enabled(Extension::WebglCompressedTextureS3tc))
            range(GL_COMPRESSED_RGB_S3TC_DXT1_EXT, 4);
        if (enabled(Extension::WebglCompressedTextureS3tcSrgb))
            range(GL_COMPRESSED_SRGB_S3TC_DXT1_EXT, 4);
        if (enabled(Extension::WebglCompressedTextureEtc))
            range(GL_COMPRESSED_R11_EAC, 10);
        if (enabled(Extension::WebglCompressedTextureAstc)) {
            range(GL_COMPRESSED_RGBA_ASTC_4x4_KHR, 14);
            range(GL_COMPRESSED_SRGB8_ALPHA8_ASTC_4x4_KHR, 14);
        }
        return Param::of_uints(std::move(formats));
    }
    case GL_CULL_FACE:
        return Param::of_bool(s.cull);
    case GL_CULL_FACE_MODE:
        return Param::of_uint(s.cull_face);
    case GL_CURRENT_PROGRAM:
        return Param::of_object(m_program);
    case GL_DEPTH_BITS:
        return bits(4);
    case GL_DEPTH_CLEAR_VALUE:
        return Param::of_float(static_cast<double>(s.clear_depth));
    case GL_DEPTH_FUNC:
        return Param::of_uint(s.depth_func);
    case GL_DEPTH_RANGE:
        return floats({ s.depth_range[0], s.depth_range[1] });
    case GL_DEPTH_TEST:
        return Param::of_bool(s.depth_test);
    case GL_DEPTH_WRITEMASK:
        return Param::of_bool(s.depth_mask);
    case GL_DITHER:
        return Param::of_bool(s.dither);
    case GL_ELEMENT_ARRAY_BUFFER_BINDING:
        return Param::of_object(m_vertex_array->elements);
    case GL_FRAMEBUFFER_BINDING:
        return Param::of_object(m_draw_framebuffer);
    case GL_FRONT_FACE:
        return Param::of_uint(s.front_face);
    case GL_GENERATE_MIPMAP_HINT:
        return Param::of_uint(s.mipmap_hint);
    case GL_GREEN_BITS:
        return bits(1);
    case GL_IMPLEMENTATION_COLOR_READ_FORMAT:
    case GL_IMPLEMENTATION_COLOR_READ_TYPE: {
        TargetImage source;
        int width = 0;
        int height = 0;
        // Asked of a framebuffer that is not complete, it is this error
        // rather than the one a read would be.
        if (m_read_framebuffer && status_of(*m_read_framebuffer) != GL_FRAMEBUFFER_COMPLETE) {
            error(GL_INVALID_OPERATION, "getParameter: the framebuffer is not complete");
            return Param::null();
        }
        if (!read_source(source, width, height, "getParameter"))
            return Param::null();
        bool const type = name == GL_IMPLEMENTATION_COLOR_READ_TYPE;
        if (source.format->numeric == Numeric::Int)
            return Param::of_uint(type ? GL_INT : GL_RGBA_INTEGER);
        if (source.format->numeric == Numeric::UInt)
            return Param::of_uint(type ? GL_UNSIGNED_INT : GL_RGBA_INTEGER);
        if (source.format->numeric == Numeric::Float)
            return Param::of_uint(type ? GL_FLOAT : GL_RGBA);
        return Param::of_uint(type ? GL_UNSIGNED_BYTE : GL_RGBA);
    }
    case GL_LINE_WIDTH:
        return Param::of_float(static_cast<double>(s.line_width));
    case GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS:
        return Param::of_int(m_limits.max_combined_texture_units);
    case GL_MAX_CUBE_MAP_TEXTURE_SIZE:
        return Param::of_int(m_limits.max_cube_size);
    case GL_MAX_FRAGMENT_UNIFORM_VECTORS:
        return Param::of_int(m_limits.max_fragment_uniform_vectors);
    case GL_MAX_RENDERBUFFER_SIZE:
        return Param::of_int(m_limits.max_renderbuffer_size);
    case GL_MAX_TEXTURE_IMAGE_UNITS:
        return Param::of_int(m_limits.max_texture_units);
    case GL_MAX_TEXTURE_SIZE:
        return Param::of_int(m_limits.max_texture_size);
    case GL_MAX_VARYING_VECTORS:
        return Param::of_int(m_limits.max_varying_vectors);
    case GL_MAX_VERTEX_ATTRIBS:
        return Param::of_int(m_limits.max_vertex_attribs);
    case GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS:
        return Param::of_int(m_limits.max_vertex_texture_units);
    case GL_MAX_VERTEX_UNIFORM_VECTORS:
        return Param::of_int(m_limits.max_vertex_uniform_vectors);
    case GL_MAX_VIEWPORT_DIMS:
        return ints({ static_cast<double>(m_limits.max_viewport[0]), static_cast<double>(m_limits.max_viewport[1]) });
    case GL_PACK_ALIGNMENT:
        return Param::of_int(m_store.pack_alignment);
    case GL_POLYGON_OFFSET_FACTOR:
        return Param::of_float(static_cast<double>(s.polygon_offset_factor));
    case GL_POLYGON_OFFSET_FILL:
        return Param::of_bool(s.polygon_offset_fill);
    case GL_POLYGON_OFFSET_UNITS:
        return Param::of_float(static_cast<double>(s.polygon_offset_units));
    case GL_RED_BITS:
        return bits(0);
    case GL_RENDERBUFFER_BINDING:
        return Param::of_object(m_renderbuffer);
    case GL_RENDERER:
        return Param::of_string("Sashfold WebGL");
    case GL_SAMPLE_ALPHA_TO_COVERAGE:
        return Param::of_bool(s.sample_alpha_to_coverage);
    case GL_SAMPLE_BUFFERS:
        return bits(6);
    case GL_SAMPLE_COVERAGE:
        return Param::of_bool(s.sample_coverage_on);
    case GL_SAMPLE_COVERAGE_INVERT:
        return Param::of_bool(s.sample_coverage_invert);
    case GL_SAMPLE_COVERAGE_VALUE:
        return Param::of_float(static_cast<double>(s.sample_coverage));
    case GL_SAMPLES:
        return bits(7);
    case GL_SCISSOR_BOX:
        return ints({ static_cast<double>(s.scissor[0]), static_cast<double>(s.scissor[1]), static_cast<double>(s.scissor[2]),
            static_cast<double>(s.scissor[3]) });
    case GL_SCISSOR_TEST:
        return Param::of_bool(s.scissor_test);
    case GL_SHADING_LANGUAGE_VERSION:
        return Param::of_string(webgl2() ? "WebGL GLSL ES 3.00 (Sashfold)" : "WebGL GLSL ES 1.0 (Sashfold)");
    case GL_STENCIL_BACK_FAIL:
        return Param::of_uint(s.stencil_back.fail);
    case GL_STENCIL_BACK_FUNC:
        return Param::of_uint(s.stencil_back.func);
    case GL_STENCIL_BACK_PASS_DEPTH_FAIL:
        return Param::of_uint(s.stencil_back.depth_fail);
    case GL_STENCIL_BACK_PASS_DEPTH_PASS:
        return Param::of_uint(s.stencil_back.pass);
    case GL_STENCIL_BACK_REF:
        return Param::of_int(s.stencil_back.reference);
    case GL_STENCIL_BACK_VALUE_MASK:
        return Param::of_uint(s.stencil_back.value_mask);
    case GL_STENCIL_BACK_WRITEMASK:
        return Param::of_uint(s.stencil_back.write_mask);
    case GL_STENCIL_BITS:
        return bits(5);
    case GL_STENCIL_CLEAR_VALUE:
        return Param::of_int(s.clear_stencil);
    case GL_STENCIL_FAIL:
        return Param::of_uint(s.stencil_front.fail);
    case GL_STENCIL_FUNC:
        return Param::of_uint(s.stencil_front.func);
    case GL_STENCIL_PASS_DEPTH_FAIL:
        return Param::of_uint(s.stencil_front.depth_fail);
    case GL_STENCIL_PASS_DEPTH_PASS:
        return Param::of_uint(s.stencil_front.pass);
    case GL_STENCIL_REF:
        return Param::of_int(s.stencil_front.reference);
    case GL_STENCIL_TEST:
        return Param::of_bool(s.stencil_test);
    case GL_STENCIL_VALUE_MASK:
        return Param::of_uint(s.stencil_front.value_mask);
    case GL_STENCIL_WRITEMASK:
        return Param::of_uint(s.stencil_front.write_mask);
    case GL_SUBPIXEL_BITS:
        return Param::of_int(4);
    case GL_TEXTURE_BINDING_2D:
        return Param::of_object(m_units[s.active_unit].texture_2d);
    case GL_TEXTURE_BINDING_CUBE_MAP:
        return Param::of_object(m_units[s.active_unit].texture_cube);
    case GL_UNPACK_ALIGNMENT:
        return Param::of_int(m_store.unpack_alignment);
    case GL_UNPACK_COLORSPACE_CONVERSION_WEBGL:
        return Param::of_uint(m_store.unpack_colorspace_conversion);
    case GL_UNPACK_FLIP_Y_WEBGL:
        return Param::of_bool(m_store.unpack_flip_y);
    case GL_UNPACK_PREMULTIPLY_ALPHA_WEBGL:
        return Param::of_bool(m_store.unpack_premultiply_alpha);
    case GL_VENDOR:
        return Param::of_string("Sashfold");
    case GL_VERSION:
        return Param::of_string(webgl2() ? "WebGL 2.0 (Sashfold)" : "WebGL 1.0 (Sashfold)");
    case GL_VIEWPORT:
        return ints({ static_cast<double>(s.viewport[0]), static_cast<double>(s.viewport[1]), static_cast<double>(s.viewport[2]),
            static_cast<double>(s.viewport[3]) });
    default:
        break;
    }
    // What the extensions add.
    if (name == GL_FRAGMENT_SHADER_DERIVATIVE_HINT && (webgl2() || enabled(Extension::OesStandardDerivatives)))
        return Param::of_uint(s.derivative_hint);
    if (name == GL_VERTEX_ARRAY_BINDING && (webgl2() || enabled(Extension::OesVertexArrayObject)))
        return Param::of_object(m_vertex_array == m_default_vertex_array ? nullptr : m_vertex_array);
    if (name == GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT && enabled(Extension::ExtTextureFilterAnisotropic))
        return Param::of_float(static_cast<double>(m_limits.max_anisotropy));
    if ((name == GL_UNMASKED_VENDOR_WEBGL || name == GL_UNMASKED_RENDERER_WEBGL) && enabled(Extension::WebglDebugRendererInfo))
        return Param::of_string(name == GL_UNMASKED_VENDOR_WEBGL ? "Sashfold" : "Sashfold WebGL");
    if (webgl2() || enabled(Extension::WebglDrawBuffers)) {
        if (name == GL_MAX_DRAW_BUFFERS)
            return Param::of_int(m_limits.max_draw_buffers);
        if (name == GL_MAX_COLOR_ATTACHMENTS)
            return Param::of_int(m_limits.max_color_attachments);
        if (name >= GL_DRAW_BUFFER0 && name < GL_DRAW_BUFFER0 + static_cast<GLenum>(m_limits.max_draw_buffers)) {
            std::size_t const index = name - GL_DRAW_BUFFER0;
            if (m_draw_framebuffer)
                return Param::of_uint(m_draw_framebuffer->draw_buffers[index]);
            return Param::of_uint(index == 0 ? m_default_draw_buffer : GL_NONE);
        }
    }
    if (webgl2()) {
        bool known = false;
        Param const value = parameter_webgl2(name, known);
        if (known)
            return value;
    }
    error(GL_INVALID_ENUM, "getParameter: not a parameter");
    return Param::null();
}

Param Context::parameter_webgl2(GLenum name, bool& known)
{
    known = true;
    State const& s = m_state;
    switch (name) {
    case GL_COPY_READ_BUFFER_BINDING:
        return Param::of_object(m_copy_read_buffer);
    case GL_COPY_WRITE_BUFFER_BINDING:
        return Param::of_object(m_copy_write_buffer);
    case GL_DRAW_FRAMEBUFFER_BINDING:
        return Param::of_object(m_draw_framebuffer);
    case GL_READ_FRAMEBUFFER_BINDING:
        return Param::of_object(m_read_framebuffer);
    case GL_MAX_3D_TEXTURE_SIZE:
        return Param::of_int(m_limits.max_3d_size);
    case GL_MAX_ARRAY_TEXTURE_LAYERS:
        return Param::of_int(m_limits.max_array_layers);
    case GL_MAX_CLIENT_WAIT_TIMEOUT_WEBGL:
        return Param::of_int(0);
    case GL_MAX_COMBINED_FRAGMENT_UNIFORM_COMPONENTS:
    case GL_MAX_COMBINED_VERTEX_UNIFORM_COMPONENTS:
        return Param::of_int(static_cast<std::int64_t>(m_limits.max_vertex_uniform_vectors) * 4
            + static_cast<std::int64_t>(m_limits.max_uniform_block_size) / 4 * 12);
    case GL_MAX_COMBINED_UNIFORM_BLOCKS:
        return Param::of_int(24);
    case GL_MAX_ELEMENT_INDEX:
        return Param::of_int(m_gpu->features().full_index_uint32 ? 4294967294ll : 16777215ll);
    case GL_MAX_ELEMENTS_INDICES:
    case GL_MAX_ELEMENTS_VERTICES:
        return Param::of_int(1 << 24);
    case GL_MAX_FRAGMENT_INPUT_COMPONENTS:
        return Param::of_int(60);
    case GL_MAX_FRAGMENT_UNIFORM_BLOCKS:
    case GL_MAX_VERTEX_UNIFORM_BLOCKS:
        return Param::of_int(12);
    case GL_MAX_FRAGMENT_UNIFORM_COMPONENTS:
        return Param::of_int(m_limits.max_fragment_uniform_vectors * 4);
    case GL_MAX_PROGRAM_TEXEL_OFFSET:
        return Param::of_int(7);
    case GL_MIN_PROGRAM_TEXEL_OFFSET:
        return Param::of_int(-8);
    case GL_MAX_SAMPLES:
        return Param::of_int(m_limits.max_samples);
    case GL_MAX_SERVER_WAIT_TIMEOUT:
        return Param::of_int(0);
    case GL_MAX_TEXTURE_LOD_BIAS:
        return Param::of_float(2);
    case GL_MAX_TRANSFORM_FEEDBACK_INTERLEAVED_COMPONENTS:
        return Param::of_int(64);
    case GL_MAX_TRANSFORM_FEEDBACK_SEPARATE_ATTRIBS:
        return Param::of_int(4);
    case GL_MAX_TRANSFORM_FEEDBACK_SEPARATE_COMPONENTS:
        return Param::of_int(4);
    case GL_MAX_UNIFORM_BLOCK_SIZE:
        return Param::of_int(m_limits.max_uniform_block_size);
    case GL_MAX_UNIFORM_BUFFER_BINDINGS:
        return Param::of_int(m_limits.max_uniform_buffer_bindings);
    case GL_MAX_VARYING_COMPONENTS:
        return Param::of_int(m_limits.max_varying_vectors * 4);
    case GL_MAX_VERTEX_OUTPUT_COMPONENTS:
        return Param::of_int(64);
    case GL_MAX_VERTEX_UNIFORM_COMPONENTS:
        return Param::of_int(m_limits.max_vertex_uniform_vectors * 4);
    case GL_PACK_ROW_LENGTH:
        return Param::of_int(m_store.pack_row_length);
    case GL_PACK_SKIP_PIXELS:
        return Param::of_int(m_store.pack_skip_pixels);
    case GL_PACK_SKIP_ROWS:
        return Param::of_int(m_store.pack_skip_rows);
    case GL_PIXEL_PACK_BUFFER_BINDING:
        return Param::of_object(m_pack_buffer);
    case GL_PIXEL_UNPACK_BUFFER_BINDING:
        return Param::of_object(m_unpack_buffer);
    case GL_RASTERIZER_DISCARD:
        return Param::of_bool(s.rasterizer_discard);
    case GL_READ_BUFFER:
        return Param::of_uint(m_read_framebuffer ? m_read_framebuffer->read_buffer : m_default_read_buffer);
    case GL_SAMPLER_BINDING:
        return Param::of_object(m_units[s.active_unit].sampler);
    case GL_TEXTURE_BINDING_2D_ARRAY:
        return Param::of_object(m_units[s.active_unit].texture_array);
    case GL_TEXTURE_BINDING_3D:
        return Param::of_object(m_units[s.active_unit].texture_3d);
    case GL_TRANSFORM_FEEDBACK_ACTIVE:
        return Param::of_bool(m_feedback->active);
    case GL_TRANSFORM_FEEDBACK_BINDING:
        return Param::of_object(m_feedback == m_default_feedback ? nullptr : m_feedback);
    case GL_TRANSFORM_FEEDBACK_BUFFER_BINDING:
        return Param::of_object(m_feedback->generic);
    case GL_TRANSFORM_FEEDBACK_PAUSED:
        return Param::of_bool(m_feedback->paused);
    case GL_UNIFORM_BUFFER_BINDING:
        return Param::of_object(m_uniform_buffer);
    case GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT:
        return Param::of_int(m_limits.uniform_buffer_offset_alignment);
    case GL_UNPACK_IMAGE_HEIGHT:
        return Param::of_int(m_store.unpack_image_height);
    case GL_UNPACK_ROW_LENGTH:
        return Param::of_int(m_store.unpack_row_length);
    case GL_UNPACK_SKIP_IMAGES:
        return Param::of_int(m_store.unpack_skip_images);
    case GL_UNPACK_SKIP_PIXELS:
        return Param::of_int(m_store.unpack_skip_pixels);
    case GL_UNPACK_SKIP_ROWS:
        return Param::of_int(m_store.unpack_skip_rows);
    default:
        break;
    }
    known = false;
    return Param::null();
}

Param Context::get_indexed_parameter(GLenum target, std::uint32_t index)
{
    switch (target) {
    case GL_TRANSFORM_FEEDBACK_BUFFER_BINDING:
    case GL_TRANSFORM_FEEDBACK_BUFFER_SIZE:
    case GL_TRANSFORM_FEEDBACK_BUFFER_START: {
        if (index >= m_feedback->buffers.size()) {
            error(GL_INVALID_VALUE, "getIndexedParameter: no such binding point");
            return Param::null();
        }
        IndexedBuffer const& bound = m_feedback->buffers[index];
        if (target == GL_TRANSFORM_FEEDBACK_BUFFER_BINDING)
            return Param::of_object(bound.buffer);
        return Param::of_int(target == GL_TRANSFORM_FEEDBACK_BUFFER_SIZE ? bound.size : bound.offset);
    }
    case GL_UNIFORM_BUFFER_BINDING:
    case GL_UNIFORM_BUFFER_SIZE:
    case GL_UNIFORM_BUFFER_START: {
        if (index >= static_cast<std::uint32_t>(m_limits.max_uniform_buffer_bindings)) {
            error(GL_INVALID_VALUE, "getIndexedParameter: no such binding point");
            return Param::null();
        }
        IndexedBuffer const& bound = m_uniform_buffers[index];
        if (target == GL_UNIFORM_BUFFER_BINDING)
            return Param::of_object(bound.buffer);
        return Param::of_int(target == GL_UNIFORM_BUFFER_SIZE ? bound.size : bound.offset);
    }
    default:
        error(GL_INVALID_ENUM, "getIndexedParameter: not an indexed parameter");
        return Param::null();
    }
}

}
