#include "gpu/gl/Context.h"

#include "gpu/gl/Internal.h"

#include <algorithm>
#include <cmath>
#include <cstring>

// Textures. A GL texture's levels are each defined on their own, with any
// size and format, and only become one picture when they agree with each
// other; so each level says where its texels are — bytes kept here, or a
// level of a picture on the device — and the texture's picture is settled
// when something needs it: it holds every level that fits the chain its
// base level starts, and a level that does not fit stays where it was.

namespace sashfold::gpu::gl {

using namespace vk;

namespace {

int full_chain(int width, int height, int depth)
{
    int levels = 1;
    int size = std::max({ width, height, depth });
    while (size > 1) {
        size >>= 1;
        ++levels;
    }
    return levels;
}

bool is_min_filter(GLenum filter)
{
    return filter == GL_NEAREST || filter == GL_LINEAR || (filter >= GL_NEAREST_MIPMAP_NEAREST && filter <= GL_LINEAR_MIPMAP_LINEAR);
}

bool uses_mipmaps(GLenum min_filter)
{
    return min_filter != GL_NEAREST && min_filter != GL_LINEAR;
}

bool is_wrap(GLenum wrap)
{
    return wrap == GL_REPEAT || wrap == GL_CLAMP_TO_EDGE || wrap == GL_MIRRORED_REPEAT;
}

std::int32_t address_mode(GLenum wrap)
{
    return wrap == GL_CLAMP_TO_EDGE ? address_clamp_to_edge : wrap == GL_MIRRORED_REPEAT ? address_mirrored_repeat : address_repeat;
}

bool is_face(GLenum target)
{
    return target >= GL_TEXTURE_CUBE_MAP_POSITIVE_X && target <= GL_TEXTURE_CUBE_MAP_NEGATIVE_Z;
}

}

std::shared_ptr<Texture> Context::create_texture()
{
    auto texture = std::make_shared<Texture>();
    texture->context = m_id;
    return texture;
}

std::shared_ptr<Sampler> Context::create_sampler()
{
    auto sampler = std::make_shared<Sampler>();
    sampler->context = m_id;
    return sampler;
}

std::shared_ptr<Texture>* Context::texture_slot(GLenum target)
{
    Unit& unit = m_units[m_state.active_unit];
    switch (target) {
    case GL_TEXTURE_2D:
        return &unit.texture_2d;
    case GL_TEXTURE_CUBE_MAP:
        return &unit.texture_cube;
    case GL_TEXTURE_3D:
        return webgl2() ? &unit.texture_3d : nullptr;
    case GL_TEXTURE_2D_ARRAY:
        return webgl2() ? &unit.texture_array : nullptr;
    default:
        return nullptr;
    }
}

Texture* Context::texture_at(GLenum target, char const* function)
{
    std::shared_ptr<Texture>* const slot = texture_slot(target);
    if (!slot) {
        error(GL_INVALID_ENUM, std::string(function) + ": not a texture target");
        return nullptr;
    }
    if (!*slot) {
        error(GL_INVALID_OPERATION, std::string(function) + ": no texture is bound");
        return nullptr;
    }
    return slot->get();
}

bool Context::texture_target(GLenum target, bool three, bool faces_too, TexTarget& out, char const* function)
{
    GLenum binding = target;
    out.face = 0;
    out.three = three;
    if (three) {
        if (!webgl2() || (target != GL_TEXTURE_3D && target != GL_TEXTURE_2D_ARRAY)) {
            error(GL_INVALID_ENUM, std::string(function) + ": not a 3D texture target");
            return false;
        }
    } else if (is_face(target) && faces_too) {
        binding = GL_TEXTURE_CUBE_MAP;
        out.face = static_cast<int>(target - GL_TEXTURE_CUBE_MAP_POSITIVE_X);
    } else if (target != GL_TEXTURE_2D) {
        error(GL_INVALID_ENUM, std::string(function) + ": not a texture target");
        return false;
    }
    out.texture = texture_at(binding, function);
    return out.texture != nullptr;
}

void Context::bind_texture(GLenum target, std::shared_ptr<Texture> texture)
{
    std::shared_ptr<Texture>* const slot = texture_slot(target);
    if (!slot)
        return error(GL_INVALID_ENUM, "bindTexture: not a texture target");
    if (!usable(texture.get(), true, "bindTexture"))
        return;
    if (texture) {
        if (texture->target != 0 && texture->target != target)
            return error(GL_INVALID_OPERATION, "bindTexture: the texture was bound to another target before");
        texture->target = target;
    }
    *slot = std::move(texture);
}

void Context::texture_changed(Texture& texture)
{
    ++texture.version;
}

void Context::delete_texture(std::shared_ptr<Texture> const& texture)
{
    if (!texture || texture->context != m_id || texture->deleted)
        return;
    texture->deleted = true;
    for (Unit& unit : m_units) {
        for (std::shared_ptr<Texture>* slot : { &unit.texture_2d, &unit.texture_cube, &unit.texture_3d, &unit.texture_array }) {
            if (*slot == texture)
                slot->reset();
        }
    }
    detach_everywhere(texture.get(), nullptr);
}

void Context::delete_sampler(std::shared_ptr<Sampler> const& sampler)
{
    if (!sampler || sampler->context != m_id || sampler->deleted)
        return;
    sampler->deleted = true;
    for (Unit& unit : m_units) {
        if (unit.sampler == sampler)
            unit.sampler.reset();
    }
}

// --- Parameters -----------------------------------------------------------------------

namespace {

// Sets one of a sampler's parameters; 0 when done, else the error.
GLenum set_sampling(SamplerState& state, GLenum name, double value, bool webgl2, bool anisotropic, float max_anisotropy, bool& known)
{
    known = true;
    auto const as_enum = static_cast<GLenum>(static_cast<std::int64_t>(value));
    switch (name) {
    case GL_TEXTURE_MIN_FILTER:
        if (!is_min_filter(as_enum))
            return GL_INVALID_ENUM;
        state.min_filter = as_enum;
        return 0;
    case GL_TEXTURE_MAG_FILTER:
        if (as_enum != GL_NEAREST && as_enum != GL_LINEAR)
            return GL_INVALID_ENUM;
        state.mag_filter = as_enum;
        return 0;
    case GL_TEXTURE_WRAP_S:
    case GL_TEXTURE_WRAP_T:
        if (!is_wrap(as_enum))
            return GL_INVALID_ENUM;
        (name == GL_TEXTURE_WRAP_S ? state.wrap_s : state.wrap_t) = as_enum;
        return 0;
    default:
        break;
    }
    if (name == GL_TEXTURE_MAX_ANISOTROPY_EXT && anisotropic) {
        if (!(value >= 1))
            return GL_INVALID_VALUE;
        state.max_anisotropy = std::min(static_cast<float>(value), max_anisotropy);
        return 0;
    }
    if (webgl2) {
        switch (name) {
        case GL_TEXTURE_WRAP_R:
            if (!is_wrap(as_enum))
                return GL_INVALID_ENUM;
            state.wrap_r = as_enum;
            return 0;
        case GL_TEXTURE_MIN_LOD:
            state.min_lod = static_cast<float>(value);
            return 0;
        case GL_TEXTURE_MAX_LOD:
            state.max_lod = static_cast<float>(value);
            return 0;
        case GL_TEXTURE_COMPARE_MODE:
            if (as_enum != GL_NONE && as_enum != GL_COMPARE_REF_TO_TEXTURE)
                return GL_INVALID_ENUM;
            state.compare_mode = as_enum;
            return 0;
        case GL_TEXTURE_COMPARE_FUNC:
            if (as_enum < GL_NEVER || as_enum > GL_ALWAYS)
                return GL_INVALID_ENUM;
            state.compare_func = as_enum;
            return 0;
        default:
            break;
        }
    }
    known = false;
    return GL_INVALID_ENUM;
}

Param get_sampling(SamplerState const& state, GLenum name, bool webgl2, bool anisotropic, bool& known)
{
    known = true;
    switch (name) {
    case GL_TEXTURE_MIN_FILTER:
        return Param::of_uint(state.min_filter);
    case GL_TEXTURE_MAG_FILTER:
        return Param::of_uint(state.mag_filter);
    case GL_TEXTURE_WRAP_S:
        return Param::of_uint(state.wrap_s);
    case GL_TEXTURE_WRAP_T:
        return Param::of_uint(state.wrap_t);
    default:
        break;
    }
    if (name == GL_TEXTURE_MAX_ANISOTROPY_EXT && anisotropic)
        return Param::of_float(static_cast<double>(state.max_anisotropy));
    if (webgl2) {
        switch (name) {
        case GL_TEXTURE_WRAP_R:
            return Param::of_uint(state.wrap_r);
        case GL_TEXTURE_MIN_LOD:
            return Param::of_float(static_cast<double>(state.min_lod));
        case GL_TEXTURE_MAX_LOD:
            return Param::of_float(static_cast<double>(state.max_lod));
        case GL_TEXTURE_COMPARE_MODE:
            return Param::of_uint(state.compare_mode);
        case GL_TEXTURE_COMPARE_FUNC:
            return Param::of_uint(state.compare_func);
        default:
            break;
        }
    }
    known = false;
    return Param::null();
}

}

void Context::tex_parameter(GLenum target, GLenum name, double value, bool as_float)
{
    Texture* const texture = texture_at(target, "texParameter");
    if (!texture)
        return;
    static_cast<void>(as_float);
    if (webgl2() && (name == GL_TEXTURE_BASE_LEVEL || name == GL_TEXTURE_MAX_LEVEL)) {
        if (value < 0)
            return error(GL_INVALID_VALUE, "texParameter: a negative level");
        (name == GL_TEXTURE_BASE_LEVEL ? texture->base_level : texture->max_level) = static_cast<int>(std::min(value, 100000.0));
        texture_changed(*texture);
        return;
    }
    bool known = false;
    GLenum const failed
        = set_sampling(texture->sampling, name, value, webgl2(), enabled(Extension::ExtTextureFilterAnisotropic), m_limits.max_anisotropy, known);
    if (failed != 0)
        return error(failed, known ? "texParameter: not a value the parameter takes" : "texParameter: not a texture parameter");
    texture_changed(*texture);
}

Param Context::get_tex_parameter(GLenum target, GLenum name)
{
    Texture* const texture = texture_at(target, "getTexParameter");
    if (!texture)
        return Param::null();
    if (webgl2()) {
        switch (name) {
        case GL_TEXTURE_BASE_LEVEL:
            return Param::of_int(texture->base_level);
        case GL_TEXTURE_MAX_LEVEL:
            return Param::of_int(texture->max_level);
        case GL_TEXTURE_IMMUTABLE_FORMAT:
            return Param::of_bool(texture->immutable);
        case GL_TEXTURE_IMMUTABLE_LEVELS:
            return Param::of_int(texture->immutable_levels);
        default:
            break;
        }
    }
    bool known = false;
    Param const value = get_sampling(texture->sampling, name, webgl2(), enabled(Extension::ExtTextureFilterAnisotropic), known);
    if (!known)
        error(GL_INVALID_ENUM, "getTexParameter: not a texture parameter");
    return value;
}

void Context::bind_sampler(std::uint32_t unit, std::shared_ptr<Sampler> sampler)
{
    if (unit >= static_cast<std::uint32_t>(m_limits.max_combined_texture_units))
        return error(GL_INVALID_VALUE, "bindSampler: no such texture unit");
    if (!usable(sampler.get(), true, "bindSampler"))
        return;
    m_units[unit].sampler = std::move(sampler);
}

void Context::sampler_parameter(Sampler& sampler, GLenum name, double value, bool as_float)
{
    static_cast<void>(as_float);
    bool known = false;
    GLenum const failed = set_sampling(sampler.state, name, value, true, enabled(Extension::ExtTextureFilterAnisotropic), m_limits.max_anisotropy, known);
    if (failed != 0)
        error(failed, known ? "samplerParameter: not a value the parameter takes" : "samplerParameter: not a sampler parameter");
}

Param Context::get_sampler_parameter(Sampler& sampler, GLenum name)
{
    bool known = false;
    Param const value = get_sampling(sampler.state, name, true, enabled(Extension::ExtTextureFilterAnisotropic), known);
    if (!known)
        error(GL_INVALID_ENUM, "getSamplerParameter: not a sampler parameter");
    return value;
}

// --- Formats and sizes ----------------------------------------------------------------

bool Context::format_usable(FormatInfo const& info) const
{
    if (info.type == GL_FLOAT && info.internal != GL_DEPTH_COMPONENT)
        return enabled(Extension::OesTextureFloat);
    if (info.type == GL_HALF_FLOAT_OES)
        return enabled(Extension::OesTextureHalfFloat);
    if (info.internal == GL_SRGB_EXT || info.internal == GL_SRGB_ALPHA_EXT)
        return enabled(Extension::ExtSrgb);
    if (info.is_depth_stencil() && info.type != 0)
        return enabled(Extension::WebglDepthTexture);
    return true;
}

FormatInfo const* Context::texture_format(GLenum internal_format, GLenum format, GLenum type, char const* function)
{
    auto const refuse = [&](GLenum code, char const* why) -> FormatInfo const* {
        error(code, std::string(function) + ": " + why);
        return nullptr;
    };
    if (webgl2()) {
        FormatInfo const* info = sized_format(internal_format);
        if (info && (info->internal == GL_STENCIL_INDEX8 || info->internal == GL_DEPTH_STENCIL))
            info = nullptr;
        bool const unsized_name = internal_format == GL_RGBA || internal_format == GL_RGB || internal_format == GL_LUMINANCE_ALPHA
            || internal_format == GL_LUMINANCE || internal_format == GL_ALPHA;
        if (!info && !unsized_name)
            return refuse(GL_INVALID_VALUE, "not an internal format");
        if (!is_pixel_format(format) || format == GL_SRGB_EXT || format == GL_SRGB_ALPHA_EXT)
            return refuse(GL_INVALID_ENUM, "not a pixel format");
        if (!is_pixel_type(type) || type == GL_HALF_FLOAT_OES)
            return refuse(GL_INVALID_ENUM, "not a pixel type");
        if (!info) {
            if (internal_format != format)
                return refuse(GL_INVALID_OPERATION, "the format is not the internal format's");
            info = unsized_format(format, type);
            if (!info || type == GL_FLOAT)
                return refuse(GL_INVALID_OPERATION, "the format and type do not go together");
            return info;
        }
        if (!info->accepts(format, type))
            return refuse(GL_INVALID_OPERATION, "the format and type are not ones the internal format takes");
        return info;
    }
    bool known_internal = false;
    switch (internal_format) {
    case GL_ALPHA:
    case GL_RGB:
    case GL_RGBA:
    case GL_LUMINANCE:
    case GL_LUMINANCE_ALPHA:
        known_internal = true;
        break;
    case GL_DEPTH_COMPONENT:
    case GL_DEPTH_STENCIL:
        known_internal = enabled(Extension::WebglDepthTexture);
        break;
    case GL_SRGB_EXT:
    case GL_SRGB_ALPHA_EXT:
        known_internal = enabled(Extension::ExtSrgb);
        break;
    default:
        break;
    }
    if (!known_internal)
        return refuse(GL_INVALID_VALUE, "not an internal format");
    bool known_type = false;
    switch (type) {
    case GL_UNSIGNED_BYTE:
    case GL_UNSIGNED_SHORT_5_6_5:
    case GL_UNSIGNED_SHORT_4_4_4_4:
    case GL_UNSIGNED_SHORT_5_5_5_1:
        known_type = true;
        break;
    case GL_FLOAT:
        known_type = enabled(Extension::OesTextureFloat);
        break;
    case GL_HALF_FLOAT_OES:
        known_type = enabled(Extension::OesTextureHalfFloat);
        break;
    case GL_UNSIGNED_SHORT:
    case GL_UNSIGNED_INT:
    case GL_UNSIGNED_INT_24_8:
        known_type = enabled(Extension::WebglDepthTexture);
        break;
    default:
        break;
    }
    if (!is_pixel_format(format) || format != internal_format) {
        if (!is_pixel_format(format) || format == GL_RED || format == GL_RG || format >= GL_RED_INTEGER)
            return refuse(GL_INVALID_ENUM, "not a pixel format");
        return refuse(GL_INVALID_OPERATION, "the format is not the internal format");
    }
    if (!known_type)
        return refuse(GL_INVALID_ENUM, "not a pixel type");
    FormatInfo const* const info = unsized_format(format, type);
    if (!info || !format_usable(*info))
        return refuse(GL_INVALID_OPERATION, "the format and type do not go together");
    return info;
}

bool Context::check_level_size(GLenum target, int level, int width, int height, int depth, char const* function)
{
    auto const refuse = [&](char const* why) {
        error(GL_INVALID_VALUE, std::string(function) + ": " + why);
        return false;
    };
    bool const cube = target == GL_TEXTURE_CUBE_MAP || is_face(target);
    int const largest = target == GL_TEXTURE_3D ? m_limits.max_3d_size : cube ? m_limits.max_cube_size : m_limits.max_texture_size;
    if (level < 0 || level >= Texture::max_levels || (largest >> level) == 0)
        return refuse("no such level");
    if (width < 0 || height < 0 || depth < 0)
        return refuse("a negative size");
    if (width > (largest >> level) || height > (largest >> level))
        return refuse("larger than a texture's level may be");
    if (target == GL_TEXTURE_3D && depth > (largest >> level))
        return refuse("deeper than a texture's level may be");
    if (target == GL_TEXTURE_2D_ARRAY && depth > m_limits.max_array_layers)
        return refuse("more layers than a texture may have");
    if (cube && width != height)
        return refuse("a cube map's faces are square");
    if (!webgl2() && level > 0 && (!is_power_of_two(width) || !is_power_of_two(height)) && width != 0 && height != 0)
        return refuse("a level above the first has sizes that are powers of two");
    return true;
}

std::size_t Context::level_bytes(TextureLevel const& level, int width, int height, int depth) const
{
    FormatInfo const& info = *level.format;
    auto const w = static_cast<std::size_t>(width);
    auto const h = static_cast<std::size_t>(height);
    auto const d = static_cast<std::size_t>(depth);
    if (info.is_compressed())
        return ((w + info.block_width - 1) / info.block_width) * ((h + info.block_height - 1) / info.block_height) * info.block_bytes * d;
    std::size_t bytes = w * h * d * texel_bytes(level.kept);
    if (info.depth_bits != 0 && info.stencil_bits != 0)
        bytes += w * h * d;
    return bytes;
}

// --- Levels and the picture they live in ----------------------------------------------

ImageShape Context::texture_shape(Texture const& texture, TextureLevel const& first, int levels) const
{
    ImageShape shape;
    shape.format = first.kept;
    shape.clear_alpha = empty_alpha(*first.format);
    shape.width = static_cast<std::uint32_t>(first.width);
    shape.height = static_cast<std::uint32_t>(first.height);
    shape.levels = static_cast<std::uint32_t>(levels);
    shape.aspect = aspects_of(first.kept);
    shape.usage = image_usage_sampled | image_usage_transfer_src | image_usage_transfer_dst;
    VkFormatProperties const can = m_gpu->format_properties(first.kept);
    if (shape.aspect != aspect_color)
        shape.usage |= image_usage_depth_stencil_attachment;
    else if (can.optimalTilingFeatures & format_feature_color_attachment)
        shape.usage |= image_usage_color_attachment;
    if (texture.target == GL_TEXTURE_3D) {
        shape.type = image_type_3d;
        shape.depth = static_cast<std::uint32_t>(first.depth);
        if (shape.usage & image_usage_color_attachment)
            shape.flags = image_create_2d_array_compatible;
    } else if (texture.target == GL_TEXTURE_2D_ARRAY) {
        shape.layers = static_cast<std::uint32_t>(first.depth);
    } else if (texture.target == GL_TEXTURE_CUBE_MAP) {
        shape.layers = 6;
        shape.flags = image_create_cube_compatible;
    }
    return shape;
}

bool Context::level_fits(Texture const& texture, int face, int level) const
{
    TextureLevel const& one = texture.levels[static_cast<std::size_t>(face)][static_cast<std::size_t>(level)];
    if (!texture.image || !one.defined || one.format != texture.image_format)
        return false;
    int const at = level - texture.image_base;
    ImageShape const& shape = texture.image->shape;
    if (at < 0 || at >= static_cast<int>(shape.levels) || one.kept != shape.format)
        return false;
    if (one.width != level_size(static_cast<int>(shape.width), at) || one.height != level_size(static_cast<int>(shape.height), at))
        return false;
    if (texture.target == GL_TEXTURE_3D)
        return one.depth == level_size(static_cast<int>(shape.depth), at);
    if (texture.target == GL_TEXTURE_2D_ARRAY)
        return one.depth == static_cast<int>(shape.layers);
    return true;
}

bool Context::settle(Texture& texture)
{
    if (texture.immutable || texture.target == 0)
        return true;
    int const base = std::min(texture.base_level, Texture::max_levels - 1);
    TextureLevel const& zero = texture.levels[0][0];
    TextureLevel const& at_base = texture.levels[0][static_cast<std::size_t>(base)];
    bool const volume = texture.target == GL_TEXTURE_3D;
    // The chain starts at level 0 when the base level belongs to it, and
    // at the base level when it does not.
    bool from_zero = base == 0;
    if (!from_zero && zero.defined && at_base.defined && zero.format == at_base.format && at_base.width == level_size(zero.width, base)
        && at_base.height == level_size(zero.height, base)
        && (volume ? at_base.depth == level_size(zero.depth, base) : at_base.depth == zero.depth))
        from_zero = true;
    int const anchor = from_zero ? 0 : base;
    TextureLevel const& first = texture.levels[0][static_cast<std::size_t>(anchor)];
    if (!first.defined)
        return true;
    int const levels = std::min(full_chain(first.width, first.height, volume ? first.depth : 1), Texture::max_levels - anchor);
    ImageShape const wanted = texture_shape(texture, first, levels);
    std::shared_ptr<GpuImage> const old = texture.image;
    bool const same = old && texture.image_base == anchor && texture.image_format == first.format && old->shape.format == wanted.format
        && old->shape.width == wanted.width && old->shape.height == wanted.height && old->shape.depth == wanted.depth
        && old->shape.layers == wanted.layers && old->shape.levels == wanted.levels;
    if (!same) {
        std::shared_ptr<GpuImage> made = make_image(wanted);
        if (!made)
            return false;
        texture.image = std::move(made);
        texture.image_base = anchor;
        texture.image_format = first.format;
    }
    // Every level that fits the picture and is not in it yet moves in:
    // copied from the picture it was in, written from its bytes, or left
    // as the zeros a new picture is.
    GpuImage& image = *texture.image;
    DrawingFunctions const& f = m_gpu->vk();
    for (int face = 0; face < texture.faces(); ++face) {
        for (int level = 0; level < Texture::max_levels; ++level) {
            TextureLevel& one = texture.levels[static_cast<std::size_t>(face)][static_cast<std::size_t>(level)];
            auto const face_layer = static_cast<std::uint32_t>(face);
            auto const at = static_cast<std::uint32_t>(level - texture.image_base);
            if (!one.defined || (one.home == texture.image && one.home_level == at && one.home_layer == face_layer) || !level_fits(texture, face, level))
                continue;
            prepare(image);
            std::uint32_t const layers = texture.target == GL_TEXTURE_2D_ARRAY ? static_cast<std::uint32_t>(one.depth) : 1;
            if (one.home) {
                prepare(*one.home);
                end_pass();
                keep(one.home);
                keep(texture.image);
                VkImageCopy const copy { { image.shape.aspect, one.home_level, one.home_layer, layers }, { 0, 0, 0 },
                    { image.shape.aspect, at, face_layer, layers }, { 0, 0, 0 },
                    { static_cast<std::uint32_t>(one.width), static_cast<std::uint32_t>(one.height),
                        volume ? static_cast<std::uint32_t>(one.depth) : 1 } };
                f.cmd_copy_image(commands(), one.home->image, layout_general, image.image, layout_general, 1, &copy);
                barrier();
            } else if (!one.staged.empty()) {
                keep(texture.image);
                upload(image, at, face_layer, 0, 0, 0, one.width, one.height, one.depth, one.staged.data(), one.staged.size(),
                    one.format->depth_bits != 0 && one.format->stencil_bits != 0);
            } else if (same) {
                // An old picture's level, defined again as zeros.
                keep(texture.image);
                clear_image(image, at, 1, face_layer, layers);
            }
            one.staged = {};
            one.staged_zero = false;
            one.home = texture.image;
            one.home_level = at;
            one.home_layer = face_layer;
        }
    }
    return true;
}

void Context::define_level(Texture& texture, int face, int level, FormatInfo const& format, int width, int height, int depth,
    std::vector<std::uint8_t> texels)
{
    TextureLevel& one = texture.levels[static_cast<std::size_t>(face)][static_cast<std::size_t>(level)];
    one = TextureLevel {};
    texture_changed(texture);
    if (width == 0 || height == 0 || depth == 0)
        return;
    one.defined = true;
    one.width = width;
    one.height = height;
    one.depth = depth;
    one.format = &format;
    one.kept = format.is_compressed() ? format.vk : kept_format(format);
    one.staged_zero = texels.empty();
    one.staged = std::move(texels);
}

void Context::write_level(Texture& texture, int face, int level, int x, int y, int z, int width, int height, int depth,
    std::vector<std::uint8_t> const& texels)
{
    if (width == 0 || height == 0 || depth == 0)
        return;
    if (!settle(texture))
        return;
    TextureLevel& one = texture.levels[static_cast<std::size_t>(face)][static_cast<std::size_t>(level)];
    texture_changed(texture);
    bool const both = one.format->depth_bits != 0 && one.format->stencil_bits != 0;
    if (one.home) {
        keep(one.home);
        upload(*one.home, one.home_level, one.home_layer, x, y, z, width, height, depth, texels.data(), texels.size(), both);
        return;
    }
    // A level that fits no picture: its bytes are kept here, and written
    // into here.
    if (one.staged.empty()) {
        one.staged.assign(level_bytes(one, one.width, one.height, one.depth), 0);
        one.staged_zero = false;
    }
    FormatInfo const& info = *one.format;
    if (info.is_compressed()) {
        std::size_t const block_row = static_cast<std::size_t>((one.width + info.block_width - 1) / info.block_width) * info.block_bytes;
        std::size_t const rows = static_cast<std::size_t>((height + info.block_height - 1) / info.block_height);
        std::size_t const row = static_cast<std::size_t>((width + info.block_width - 1) / info.block_width) * info.block_bytes;
        std::size_t const plane = block_row * static_cast<std::size_t>((one.height + info.block_height - 1) / info.block_height);
        for (int layer = 0; layer < depth; ++layer) {
            for (std::size_t r = 0; r < rows; ++r) {
                std::memcpy(one.staged.data() + plane * static_cast<std::size_t>(z + layer)
                        + block_row * (static_cast<std::size_t>(y / info.block_height) + r)
                        + static_cast<std::size_t>(x / info.block_width) * info.block_bytes,
                    texels.data() + (static_cast<std::size_t>(layer) * rows + r) * row, row);
            }
        }
        return;
    }
    std::size_t const texel = texel_bytes(one.kept);
    auto const level_w = static_cast<std::size_t>(one.width);
    auto const level_h = static_cast<std::size_t>(one.height);
    auto const w = static_cast<std::size_t>(width);
    auto const h = static_cast<std::size_t>(height);
    auto const d = static_cast<std::size_t>(depth);
    for (std::size_t layer = 0; layer < d; ++layer) {
        for (std::size_t r = 0; r < h; ++r) {
            std::size_t const to = ((static_cast<std::size_t>(z) + layer) * level_h + static_cast<std::size_t>(y) + r) * level_w
                + static_cast<std::size_t>(x);
            std::memcpy(one.staged.data() + to * texel, texels.data() + (layer * h + r) * w * texel, w * texel);
            if (both) {
                std::size_t const stencil_at = level_w * level_h * static_cast<std::size_t>(one.depth) * texel;
                std::memcpy(one.staged.data() + stencil_at + to, texels.data() + w * h * d * texel + (layer * h + r) * w, w);
            }
        }
    }
}

bool Context::level_image(Texture& texture, int face, int level, TargetImage& out)
{
    if (level < 0 || level >= Texture::max_levels)
        return false;
    if (!settle(texture))
        return false;
    TextureLevel& one = texture.levels[static_cast<std::size_t>(face)][static_cast<std::size_t>(level)];
    if (!one.defined)
        return false;
    if (!one.home) {
        // A level that fits no picture gets one of its own.
        ImageShape shape = texture_shape(texture, one, 1);
        shape.layers = texture.target == GL_TEXTURE_2D_ARRAY ? static_cast<std::uint32_t>(one.depth) : 1;
        shape.flags &= ~image_create_cube_compatible;
        std::shared_ptr<GpuImage> made = make_image(shape);
        if (!made)
            return false;
        if (!one.staged.empty())
            upload(*made, 0, 0, 0, 0, 0, one.width, one.height, one.depth, one.staged.data(), one.staged.size(),
                one.format->depth_bits != 0 && one.format->stencil_bits != 0);
        one.staged = {};
        one.staged_zero = false;
        one.home = std::move(made);
        one.home_level = 0;
        one.home_layer = 0;
    }
    out.image = one.home;
    out.level = one.home_level;
    out.layer = one.home_layer;
    out.format = one.format;
    return true;
}

int Context::level_count(Texture const& texture) const
{
    int const base = texture.immutable ? std::min(texture.base_level, texture.immutable_levels - 1) : texture.base_level;
    if (base < 0 || base >= Texture::max_levels)
        return 0;
    TextureLevel const& first = texture.levels[0][static_cast<std::size_t>(base)];
    if (!first.defined)
        return 0;
    int const chain = full_chain(first.width, first.height, texture.target == GL_TEXTURE_3D ? first.depth : 1);
    int last = std::min(base + chain - 1, texture.max_level);
    if (texture.immutable)
        last = std::min(last, texture.immutable_levels - 1);
    last = std::min(last, Texture::max_levels - 1);
    return std::max(0, last - base + 1);
}

bool Context::complete(Texture const& texture, SamplerState const& sampling) const
{
    int const base = texture.immutable ? std::min(texture.base_level, texture.immutable_levels - 1) : texture.base_level;
    if (base < 0 || base >= Texture::max_levels)
        return false;
    TextureLevel const& first = texture.levels[0][static_cast<std::size_t>(base)];
    if (!first.defined)
        return false;
    bool const volume = texture.target == GL_TEXTURE_3D;
    bool const mipmapped = uses_mipmaps(sampling.min_filter);
    int const count = mipmapped ? level_count(texture) : 1;
    if (count < 1)
        return false;
    for (int face = 0; face < texture.faces(); ++face) {
        for (int i = 0; i < count; ++i) {
            TextureLevel const& one = texture.levels[static_cast<std::size_t>(face)][static_cast<std::size_t>(base + i)];
            if (!one.defined || one.format != first.format || one.width != level_size(first.width, i) || one.height != level_size(first.height, i))
                return false;
            if (volume ? one.depth != level_size(first.depth, i) : one.depth != first.depth)
                return false;
        }
    }
    if (texture.target == GL_TEXTURE_CUBE_MAP && first.width != first.height)
        return false;
    FormatInfo const& info = *first.format;
    if (!webgl2() && (!is_power_of_two(first.width) || !is_power_of_two(first.height))
        && (mipmapped || sampling.wrap_s != GL_CLAMP_TO_EDGE || sampling.wrap_t != GL_CLAMP_TO_EDGE))
        return false;
    bool const linear = sampling.mag_filter == GL_LINEAR
        || (sampling.min_filter != GL_NEAREST && sampling.min_filter != GL_NEAREST_MIPMAP_NEAREST);
    if (linear) {
        bool filterable = info.filterable;
        if (info.is_float()) {
            bool const full = info.bits[0] == 32 || info.bits[3] == 32;
            if (full)
                filterable = enabled(Extension::OesTextureFloatLinear);
            else if (info.type != 0)
                filterable = enabled(Extension::OesTextureHalfFloatLinear);
        }
        if (info.is_depth_stencil())
            filterable = !webgl2() || sampling.compare_mode != GL_NONE;
        if (!filterable)
            return false;
    }
    return true;
}

VkSampler Context::sampler_for(SamplerState const& state, Texture const& texture)
{
    SamplerState key = state;
    // Comparison is a depth texture's alone.
    TextureLevel const& first = texture.levels[0][static_cast<std::size_t>(std::clamp(texture.base_level, 0, Texture::max_levels - 1))];
    if (!first.defined || !first.format->is_depth_stencil())
        key.compare_mode = GL_NONE;
    for (auto const& [have, sampler] : m_samplers) {
        if (have == key)
            return sampler;
    }
    bool const mipmapped = uses_mipmaps(key.min_filter);
    bool const min_linear = key.min_filter == GL_LINEAR || key.min_filter == GL_LINEAR_MIPMAP_NEAREST || key.min_filter == GL_LINEAR_MIPMAP_LINEAR;
    bool const mip_linear = key.min_filter == GL_NEAREST_MIPMAP_LINEAR || key.min_filter == GL_LINEAR_MIPMAP_LINEAR;
    bool const anisotropic = key.max_anisotropy > 1 && m_gpu->features().anisotropy;
    VkSamplerCreateInfo info {};
    info.sType = st::sampler_create_info;
    info.magFilter = key.mag_filter == GL_LINEAR ? filter_linear : filter_nearest;
    info.minFilter = min_linear ? filter_linear : filter_nearest;
    info.mipmapMode = mip_linear ? mipmap_linear : mipmap_nearest;
    info.addressModeU = address_mode(key.wrap_s);
    info.addressModeV = address_mode(key.wrap_t);
    info.addressModeW = address_mode(key.wrap_r);
    info.anisotropyEnable = anisotropic ? 1 : 0;
    info.maxAnisotropy = anisotropic ? key.max_anisotropy : 1;
    info.compareEnable = key.compare_mode == GL_COMPARE_REF_TO_TEXTURE ? 1 : 0;
    info.compareOp = compare_op(key.compare_func);
    // Without mipmaps only the first level is read: the level of detail
    // is held under a quarter, where the nearest level is that one.
    info.minLod = mipmapped ? std::clamp(key.min_lod, 0.0f, 1000.0f) : 0;
    info.maxLod = mipmapped ? std::clamp(key.max_lod, info.minLod, 1000.0f) : 0.25f;
    VkSampler made = 0;
    if (VkResult const r = m_gpu->vk().create_sampler(m_gpu->device(), &info, nullptr, &made); r != success) {
        m_gpu->note(r);
        fail("no sampler");
        return 0;
    }
    m_samplers.emplace_back(key, made);
    return made;
}

GpuImage* Context::fallback_texture(GLenum sampler_type)
{
    auto const found = m_fallbacks.find(sampler_type);
    if (found != m_fallbacks.end())
        return found->second.get();
    ImageShape shape;
    shape.usage = image_usage_sampled | image_usage_transfer_dst;
    std::uint8_t texel[4] = { 0, 0, 0, 255 };
    switch (sampler_type) {
    case GL_INT_SAMPLER_2D:
    case GL_INT_SAMPLER_3D:
    case GL_INT_SAMPLER_CUBE:
    case GL_INT_SAMPLER_2D_ARRAY:
        shape.format = format_r8g8b8a8_sint;
        texel[3] = 1;
        break;
    case GL_UNSIGNED_INT_SAMPLER_2D:
    case GL_UNSIGNED_INT_SAMPLER_3D:
    case GL_UNSIGNED_INT_SAMPLER_CUBE:
    case GL_UNSIGNED_INT_SAMPLER_2D_ARRAY:
        shape.format = format_r8g8b8a8_uint;
        texel[3] = 1;
        break;
    case GL_SAMPLER_2D_SHADOW:
    case GL_SAMPLER_CUBE_SHADOW:
    case GL_SAMPLER_2D_ARRAY_SHADOW:
        shape.format = m_depth16;
        shape.aspect = aspects_of(m_depth16) & aspect_depth;
        shape.usage |= image_usage_depth_stencil_attachment;
        break;
    default:
        break;
    }
    switch (sampler_type) {
    case GL_SAMPLER_CUBE:
    case GL_INT_SAMPLER_CUBE:
    case GL_UNSIGNED_INT_SAMPLER_CUBE:
    case GL_SAMPLER_CUBE_SHADOW:
        shape.layers = 6;
        shape.flags = image_create_cube_compatible;
        break;
    case GL_SAMPLER_3D:
    case GL_INT_SAMPLER_3D:
    case GL_UNSIGNED_INT_SAMPLER_3D:
        shape.type = image_type_3d;
        break;
    default:
        break;
    }
    std::shared_ptr<GpuImage> image = GpuImage::make(m_gpu, shape);
    if (!image) {
        fail("no memory for a stand-in texture");
        return nullptr;
    }
    // Black with an alpha of one, which is what an incomplete texture
    // reads as; a depth one stays zero.
    if (shape.aspect == aspect_color) {
        for (std::uint32_t layer = 0; layer < shape.layers; ++layer)
            upload(*image, 0, layer, 0, 0, 0, 1, 1, 1, texel, 4, false);
    } else {
        prepare(*image);
    }
    GpuImage* const made = image.get();
    m_fallbacks.emplace(sampler_type, std::move(image));
    return made;
}

// --- Uploads --------------------------------------------------------------------------

void Context::tex_image(bool three, bool sub, GLenum target, int level, GLenum internal_format, int x, int y, int z, int width, int height,
    int depth, int border, GLenum format, GLenum type, std::uint8_t const* data, std::size_t size, bool given, PixelStore const& store,
    Conversion conversion, char const* function)
{
    auto const refuse = [&](GLenum code, char const* why) { error(code, std::string(function) + ": " + why); };
    TexTarget where;
    if (!texture_target(target, three, true, where, function))
        return;
    Texture& texture = *where.texture;
    if (level < 0 || level >= Texture::max_levels)
        return refuse(GL_INVALID_VALUE, "no such level");
    FormatInfo const* info = nullptr;
    TextureLevel* existing = &texture.levels[static_cast<std::size_t>(where.face)][static_cast<std::size_t>(level)];
    if (!sub) {
        if (texture.immutable)
            return refuse(GL_INVALID_OPERATION, "the texture's storage cannot be changed");
        info = texture_format(internal_format, format, type, function);
        if (!info)
            return;
        if (!check_level_size(target, level, width, height, depth, function))
            return;
        if (border != 0)
            return refuse(GL_INVALID_VALUE, "the border is not 0");
        if (info->is_depth_stencil()) {
            if (where.face != 0 || target != GL_TEXTURE_2D) {
                if (!webgl2() || target == GL_TEXTURE_3D)
                    return refuse(GL_INVALID_OPERATION, "a depth texture is two-dimensional");
            }
            if (!webgl2() && (level != 0 || given))
                return refuse(GL_INVALID_OPERATION, "a depth texture has one level and is made without pixels");
        }
    } else {
        if (!is_pixel_format(format))
            return refuse(GL_INVALID_ENUM, "not a pixel format");
        if (!is_pixel_type(type))
            return refuse(GL_INVALID_ENUM, "not a pixel type");
        if (!existing->defined)
            return refuse(GL_INVALID_OPERATION, "the level has not been defined");
        info = existing->format;
        if (width < 0 || height < 0 || depth < 0 || x < 0 || y < 0 || z < 0)
            return refuse(GL_INVALID_VALUE, "a negative offset or size");
        if (static_cast<std::int64_t>(x) + width > existing->width || static_cast<std::int64_t>(y) + height > existing->height
            || static_cast<std::int64_t>(z) + depth > existing->depth)
            return refuse(GL_INVALID_VALUE, "the pixels reach outside the level");
        if (info->is_compressed())
            return refuse(GL_INVALID_OPERATION, "the level is compressed");
        bool const matches = info->type != 0 ? (format == info->format && type == info->type) : info->accepts(format, type);
        if (!matches)
            return refuse(GL_INVALID_OPERATION, "the format and type are not the level's");
        if (!webgl2() && info->is_depth_stencil())
            return refuse(GL_INVALID_OPERATION, "a depth texture is not written to");
    }
    ClientLayout layout;
    if (!unpack_layout(store, format, type, width, height, depth, layout))
        return refuse(GL_INVALID_OPERATION, "the pixels are more than can be counted");
    if (!given) {
        if (sub)
            return refuse(GL_INVALID_VALUE, "no pixels");
        define_level(texture, where.face, level, *info, width, height, depth, {});
        return;
    }
    if (size < layout.needed)
        return refuse(GL_INVALID_OPERATION, "the pixels handed in are fewer than the size needs");
    if (three && (conversion.flip_y || conversion.premultiply))
        return refuse(GL_INVALID_OPERATION, "3D pixels are neither flipped nor multiplied by alpha");
    TextureLevel shape;
    shape.format = info;
    shape.kept = kept_format(*info);
    std::size_t const bytes = level_bytes(shape, width, height, depth);
    if (!charge(bytes))
        return;
    std::vector<std::uint8_t> texels;
    try {
        texels.resize(bytes);
    } catch (std::bad_alloc const&) {
        return refuse(GL_OUT_OF_MEMORY, "no memory for the pixels");
    }
    if (bytes != 0)
        unpack_pixels(*info, shape.kept, format, type, data + layout.first, layout, width, height, depth, conversion, texels.data());
    if (!sub)
        define_level(texture, where.face, level, *info, width, height, depth, std::move(texels));
    else
        write_level(texture, where.face, level, x, y, z, width, height, depth, texels);
}

void Context::tex_image_2d(GLenum target, int level, GLenum internal_format, int width, int height, int border, GLenum format, GLenum type,
    Bytes data)
{
    if (m_unpack_buffer)
        return error(GL_INVALID_OPERATION, "texImage2D: a buffer is bound to PIXEL_UNPACK_BUFFER");
    Conversion const conversion { m_store.unpack_flip_y, m_store.unpack_premultiply_alpha, false };
    tex_image(false, false, target, level, internal_format, 0, 0, 0, width, height, 1, border, format, type, data.data, data.size, data.given,
        m_store, conversion, "texImage2D");
}

void Context::tex_sub_image_2d(GLenum target, int level, int x, int y, int width, int height, GLenum format, GLenum type, Bytes data)
{
    if (m_unpack_buffer)
        return error(GL_INVALID_OPERATION, "texSubImage2D: a buffer is bound to PIXEL_UNPACK_BUFFER");
    Conversion const conversion { m_store.unpack_flip_y, m_store.unpack_premultiply_alpha, false };
    tex_image(false, true, target, level, 0, x, y, 0, width, height, 1, 0, format, type, data.data, data.size, data.given, m_store, conversion,
        "texSubImage2D");
}

void Context::tex_image_3d(GLenum target, int level, GLenum internal_format, int width, int height, int depth, int border, GLenum format,
    GLenum type, Bytes data)
{
    if (m_unpack_buffer)
        return error(GL_INVALID_OPERATION, "texImage3D: a buffer is bound to PIXEL_UNPACK_BUFFER");
    Conversion const conversion { m_store.unpack_flip_y, m_store.unpack_premultiply_alpha, false };
    tex_image(true, false, target, level, internal_format, 0, 0, 0, width, height, depth, border, format, type, data.data, data.size, data.given,
        m_store, conversion, "texImage3D");
}

void Context::tex_sub_image_3d(GLenum target, int level, int x, int y, int z, int width, int height, int depth, GLenum format, GLenum type,
    Bytes data)
{
    if (m_unpack_buffer)
        return error(GL_INVALID_OPERATION, "texSubImage3D: a buffer is bound to PIXEL_UNPACK_BUFFER");
    Conversion const conversion { m_store.unpack_flip_y, m_store.unpack_premultiply_alpha, false };
    tex_image(true, true, target, level, 0, x, y, z, width, height, depth, 0, format, type, data.data, data.size, data.given, m_store,
        conversion, "texSubImage3D");
}

void Context::tex_image_from_buffer(bool sub, bool three, GLenum target, int level, GLenum internal_format, int x, int y, int z, int width,
    int height, int depth, int border, GLenum format, GLenum type, std::int64_t offset)
{
    char const* const function = sub ? (three ? "texSubImage3D" : "texSubImage2D") : (three ? "texImage3D" : "texImage2D");
    if (!m_unpack_buffer)
        return error(GL_INVALID_OPERATION, std::string(function) + ": no buffer is bound to PIXEL_UNPACK_BUFFER");
    if (offset < 0)
        return error(GL_INVALID_VALUE, std::string(function) + ": a negative offset");
    if (m_store.unpack_flip_y || m_store.unpack_premultiply_alpha)
        return error(GL_INVALID_OPERATION, std::string(function) + ": a buffer's pixels are neither flipped nor multiplied by alpha");
    Buffer& buffer = *m_unpack_buffer;
    read_back(buffer);
    std::size_t const size = buffer.data.size();
    auto const start = static_cast<std::uint64_t>(offset);
    std::uint8_t const* const data = start <= size ? buffer.data.data() + start : nullptr;
    tex_image(three, sub, target, level, internal_format, x, y, z, width, height, depth, border, format, type, data,
        start <= size ? size - static_cast<std::size_t>(start) : 0, true, m_store, Conversion {}, function);
}

void Context::tex_picture(bool three, bool sub, GLenum target, int level, GLenum internal_format, int x, int y, int z, GLenum format, GLenum type,
    Picture const& picture, PictureCut const* cut, char const* function)
{
    if (m_unpack_buffer)
        return error(GL_INVALID_OPERATION, std::string(function) + ": a buffer is bound to PIXEL_UNPACK_BUFFER");
    auto const refuse = [&](GLenum code, char const* why) { error(code, std::string(function) + ": " + why); };
    TexTarget where;
    if (!texture_target(target, three, true, where, function))
        return;
    Texture& texture = *where.texture;
    if (level < 0 || level >= Texture::max_levels)
        return refuse(GL_INVALID_VALUE, "no such level");
    // What of the picture goes in: all of it, or the part a size names.
    // Rows are counted in the picture as the flip leaves it, so that a
    // texel row is always the row of that number.
    bool const flip = !picture.as_is && m_store.unpack_flip_y;
    int width = picture.width;
    int height = picture.height;
    int depth = 1;
    std::int64_t skip_x = 0;
    std::int64_t first_row = 0;
    std::int64_t image_rows = picture.height;
    if (cut) {
        if (cut->width < 0 || cut->height < 0 || cut->depth < 0)
            return refuse(GL_INVALID_VALUE, "a negative size");
        width = cut->width;
        height = cut->height;
        depth = three ? cut->depth : 1;
        skip_x = m_store.unpack_skip_pixels;
        image_rows = three && m_store.unpack_image_height > 0 ? m_store.unpack_image_height : height;
        first_row = m_store.unpack_skip_rows + (three ? static_cast<std::int64_t>(m_store.unpack_skip_images) * image_rows : 0);
        if (skip_x + width > picture.width
            || (depth > 0 && first_row + static_cast<std::int64_t>(depth - 1) * image_rows + height > picture.height))
            return refuse(GL_INVALID_OPERATION, "the size reaches outside the picture");
    }
    FormatInfo const* info = nullptr;
    TextureLevel& existing = texture.levels[static_cast<std::size_t>(where.face)][static_cast<std::size_t>(level)];
    if (!sub) {
        if (texture.immutable)
            return refuse(GL_INVALID_OPERATION, "the texture's storage cannot be changed");
        info = texture_format(internal_format, format, type, function);
        if (!info)
            return;
        if (!check_level_size(target, level, width, height, depth, function))
            return;
    } else {
        if (!is_pixel_format(format))
            return refuse(GL_INVALID_ENUM, "not a pixel format");
        if (!is_pixel_type(type))
            return refuse(GL_INVALID_ENUM, "not a pixel type");
        if (!existing.defined)
            return refuse(GL_INVALID_OPERATION, "the level has not been defined");
        info = existing.format;
        if (x < 0 || y < 0 || z < 0)
            return refuse(GL_INVALID_VALUE, "a negative offset");
        if (static_cast<std::int64_t>(x) + width > existing.width || static_cast<std::int64_t>(y) + height > existing.height
            || static_cast<std::int64_t>(z) + depth > existing.depth)
            return refuse(GL_INVALID_VALUE, "the picture reaches outside the level");
        bool const matches = info->type != 0 ? (format == info->format && type == info->type) : info->accepts(format, type);
        if (!matches)
            return refuse(GL_INVALID_OPERATION, "the format and type are not the level's");
    }
    if (info->is_depth_stencil() || info->is_compressed())
        return refuse(GL_INVALID_OPERATION, "a picture is not depth, stencil or compressed");
    if (info->is_integer() && format != GL_RGBA_INTEGER && format != GL_RGB_INTEGER && format != GL_RG_INTEGER && format != GL_RED_INTEGER)
        return refuse(GL_INVALID_OPERATION, "the format and type are not the level's");
    Conversion conversion;
    if (!picture.as_is) {
        conversion.premultiply = m_store.unpack_premultiply_alpha && !picture.premultiplied;
        conversion.unpremultiply = !m_store.unpack_premultiply_alpha && picture.premultiplied;
    }
    TextureLevel shape;
    shape.format = info;
    shape.kept = kept_format(*info);
    std::size_t const bytes = level_bytes(shape, width, height, depth);
    if (!charge(bytes))
        return;
    std::vector<std::uint8_t> texels(bytes);
    ClientLayout layout;
    layout.pixel = 4;
    layout.row_stride = static_cast<std::size_t>(width) * 4;
    layout.image_stride = layout.row_stride * static_cast<std::size_t>(height);
    std::uint8_t const* source = picture.pixels;
    std::vector<std::uint8_t> arranged;
    if (cut) {
        // The rows the cut names, each image's after the last's, in the
        // order the texels have them.
        arranged.resize(layout.image_stride * static_cast<std::size_t>(depth));
        for (int image = 0; image < depth; ++image) {
            for (int row = 0; row < height; ++row) {
                std::int64_t const counted = first_row + image * image_rows + row;
                std::int64_t const from = flip ? picture.height - 1 - counted : counted;
                std::memcpy(arranged.data() + layout.image_stride * static_cast<std::size_t>(image) + layout.row_stride * static_cast<std::size_t>(row),
                    picture.pixels + (static_cast<std::size_t>(from) * static_cast<std::size_t>(picture.width) + static_cast<std::size_t>(skip_x)) * 4,
                    layout.row_stride);
            }
        }
        source = arranged.data();
    } else {
        conversion.flip_y = flip;
    }
    // The picture's bytes are colors from 0 to 255; an integer format
    // takes them as those numbers.
    GLenum const source_format = info->is_integer() ? GL_RGBA_INTEGER : GL_RGBA;
    if (bytes != 0)
        unpack_pixels(*info, shape.kept, source_format, GL_UNSIGNED_BYTE, source, layout, width, height, depth, conversion, texels.data());
    if (!sub)
        define_level(texture, where.face, level, *info, width, height, depth, std::move(texels));
    else
        write_level(texture, where.face, level, x, y, z, width, height, depth, texels);
}

void Context::tex_image_2d(GLenum target, int level, GLenum internal_format, GLenum format, GLenum type, Picture const& picture,
    PictureCut const* cut)
{
    tex_picture(false, false, target, level, internal_format, 0, 0, 0, format, type, picture, cut, "texImage2D");
}

void Context::tex_sub_image_2d(GLenum target, int level, int x, int y, GLenum format, GLenum type, Picture const& picture, PictureCut const* cut)
{
    tex_picture(false, true, target, level, 0, x, y, 0, format, type, picture, cut, "texSubImage2D");
}

void Context::tex_image_3d(GLenum target, int level, GLenum internal_format, GLenum format, GLenum type, Picture const& picture,
    PictureCut const& cut)
{
    tex_picture(true, false, target, level, internal_format, 0, 0, 0, format, type, picture, &cut, "texImage3D");
}

void Context::tex_sub_image_3d(GLenum target, int level, int x, int y, int z, GLenum format, GLenum type, Picture const& picture,
    PictureCut const& cut)
{
    tex_picture(true, true, target, level, 0, x, y, z, format, type, picture, &cut, "texSubImage3D");
}

// --- Storage, compressed levels, mipmaps and copies -----------------------------------

void Context::tex_storage_2d(GLenum target, int levels, GLenum internal_format, int width, int height)
{
    if (target != GL_TEXTURE_2D && target != GL_TEXTURE_CUBE_MAP)
        return error(GL_INVALID_ENUM, "texStorage2D: not a texture target");
    tex_storage_3d(target, levels, internal_format, width, height, 1);
}

void Context::tex_storage_3d(GLenum target, int levels, GLenum internal_format, int width, int height, int depth)
{
    char const* const function = (target == GL_TEXTURE_3D || target == GL_TEXTURE_2D_ARRAY) ? "texStorage3D" : "texStorage2D";
    auto const refuse = [&](GLenum code, char const* why) { error(code, std::string(function) + ": " + why); };
    Texture* const texture = texture_at(target, function);
    if (!texture)
        return;
    FormatInfo const* info = sized_format(internal_format);
    if (!info)
        info = compressed_format(internal_format);
    if (!info || info->internal == GL_STENCIL_INDEX8 || info->internal == GL_DEPTH_STENCIL)
        return refuse(GL_INVALID_ENUM, "not a sized internal format");
    if (texture->immutable)
        return refuse(GL_INVALID_OPERATION, "the texture has storage already");
    if (levels < 1 || width < 1 || height < 1 || depth < 1)
        return refuse(GL_INVALID_VALUE, "a size or level count under one");
    if (!check_level_size(target, 0, width, height, depth, function))
        return;
    if (levels > full_chain(width, height, target == GL_TEXTURE_3D ? depth : 1))
        return refuse(GL_INVALID_OPERATION, "more levels than the size has");
    if (info->is_depth_stencil() && target == GL_TEXTURE_3D)
        return refuse(GL_INVALID_OPERATION, "a depth texture is not three-dimensional");
    TextureLevel first;
    first.width = width;
    first.height = height;
    first.depth = depth;
    first.format = info;
    first.kept = info->is_compressed() ? info->vk : kept_format(*info);
    std::shared_ptr<GpuImage> image = make_image(texture_shape(*texture, first, levels));
    if (!image)
        return;
    texture->image = image;
    texture->image_format = info;
    texture->image_base = 0;
    texture->immutable = true;
    texture->immutable_levels = levels;
    for (int face = 0; face < texture->faces(); ++face) {
        for (int level = 0; level < Texture::max_levels; ++level) {
            TextureLevel& one = texture->levels[static_cast<std::size_t>(face)][static_cast<std::size_t>(level)];
            one = TextureLevel {};
            if (level >= levels)
                continue;
            one.defined = true;
            one.width = level_size(width, level);
            one.height = level_size(height, level);
            one.depth = target == GL_TEXTURE_3D ? level_size(depth, level) : depth;
            one.format = info;
            one.kept = first.kept;
            one.home = image;
            one.home_level = static_cast<std::uint32_t>(level);
            one.home_layer = static_cast<std::uint32_t>(face);
        }
    }
    texture_changed(*texture);
}

void Context::compressed_tex_image(bool three, GLenum target, int level, GLenum internal_format, int width, int height, int depth, int border,
    Bytes data)
{
    char const* const function = three ? "compressedTexImage3D" : "compressedTexImage2D";
    auto const refuse = [&](GLenum code, char const* why) { error(code, std::string(function) + ": " + why); };
    FormatInfo const* const info = compressed_format(internal_format);
    Param const offered = get_parameter(GL_COMPRESSED_TEXTURE_FORMATS);
    if (!info || std::find(offered.numbers.begin(), offered.numbers.end(), static_cast<double>(internal_format)) == offered.numbers.end())
        return refuse(GL_INVALID_ENUM, "not a compressed format the context has");
    TexTarget where;
    if (!texture_target(target, three, true, where, function))
        return;
    if (three && target == GL_TEXTURE_3D)
        return refuse(GL_INVALID_OPERATION, "a compressed texture is not three-dimensional");
    if (where.texture->immutable)
        return refuse(GL_INVALID_OPERATION, "the texture's storage cannot be changed");
    if (!check_level_size(target, level, width, height, depth, function))
        return;
    if (border != 0)
        return refuse(GL_INVALID_VALUE, "the border is not 0");
    // The first level's sizes are multiples of a block's four, and a
    // higher level's are what such a first level comes down to.
    bool const s3tc = info->vk >= format_bc1_rgb_unorm && info->vk <= format_bc3_srgb;
    if (s3tc && (((static_cast<std::int64_t>(width) << level) & 3) != 0 || ((static_cast<std::int64_t>(height) << level) & 3) != 0))
        return refuse(GL_INVALID_OPERATION, "the sizes are not those of a level under a first level made of whole blocks");
    TextureLevel shape;
    shape.format = info;
    shape.kept = info->vk;
    std::size_t const bytes = level_bytes(shape, width, height, depth);
    if (!data.given || data.size != bytes)
        return refuse(GL_INVALID_VALUE, "the data is not the size the level takes");
    if (!charge(bytes))
        return;
    define_level(*where.texture, where.face, level, *info, width, height, depth, std::vector<std::uint8_t>(data.data, data.data + data.size));
}

void Context::compressed_tex_sub_image(bool three, GLenum target, int level, int x, int y, int z, int width, int height, int depth,
    GLenum format, Bytes data)
{
    char const* const function = three ? "compressedTexSubImage3D" : "compressedTexSubImage2D";
    auto const refuse = [&](GLenum code, char const* why) { error(code, std::string(function) + ": " + why); };
    FormatInfo const* const info = compressed_format(format);
    Param const offered = get_parameter(GL_COMPRESSED_TEXTURE_FORMATS);
    if (!info || std::find(offered.numbers.begin(), offered.numbers.end(), static_cast<double>(format)) == offered.numbers.end())
        return refuse(GL_INVALID_ENUM, "not a compressed format the context has");
    TexTarget where;
    if (!texture_target(target, three, true, where, function))
        return;
    if (level < 0 || level >= Texture::max_levels)
        return refuse(GL_INVALID_VALUE, "no such level");
    TextureLevel& one = where.texture->levels[static_cast<std::size_t>(where.face)][static_cast<std::size_t>(level)];
    if (!one.defined || one.format != info)
        return refuse(GL_INVALID_OPERATION, "the level is not of this format");
    if (width < 0 || height < 0 || depth < 0 || x < 0 || y < 0 || z < 0)
        return refuse(GL_INVALID_VALUE, "a negative offset or size");
    if (static_cast<std::int64_t>(x) + width > one.width || static_cast<std::int64_t>(y) + height > one.height
        || static_cast<std::int64_t>(z) + depth > one.depth)
        return refuse(GL_INVALID_VALUE, "the blocks reach outside the level");
    // Whole blocks only: the offsets on a block's corner, and the size a
    // multiple of a block unless it ends at the level's edge.
    if (x % info->block_width != 0 || y % info->block_height != 0 || (width % info->block_width != 0 && x + width != one.width)
        || (height % info->block_height != 0 && y + height != one.height))
        return refuse(GL_INVALID_OPERATION, "the rectangle is not made of whole blocks");
    TextureLevel shape;
    shape.format = info;
    shape.kept = info->vk;
    if (!data.given || data.size != level_bytes(shape, width, height, depth))
        return refuse(GL_INVALID_VALUE, "the data is not the size the rectangle takes");
    write_level(*where.texture, where.face, level, x, y, z, width, height, depth, std::vector<std::uint8_t>(data.data, data.data + data.size));
}

void Context::generate_mipmap(GLenum target)
{
    Texture* const texture = texture_at(target, "generateMipmap");
    if (!texture)
        return;
    auto const refuse = [&](char const* why) { error(GL_INVALID_OPERATION, std::string("generateMipmap: ") + why); };
    int const base = texture->immutable ? std::min(texture->base_level, texture->immutable_levels - 1) : texture->base_level;
    if (base < 0 || base >= Texture::max_levels || !texture->levels[0][static_cast<std::size_t>(base)].defined)
        return refuse("the base level has not been defined");
    TextureLevel const first = texture->levels[0][static_cast<std::size_t>(base)];
    FormatInfo const& info = *first.format;
    if (texture->target == GL_TEXTURE_CUBE_MAP) {
        for (int face = 0; face < 6; ++face) {
            TextureLevel const& one = texture->levels[static_cast<std::size_t>(face)][static_cast<std::size_t>(base)];
            if (!one.defined || one.format != first.format || one.width != first.width || one.height != first.height || one.width != one.height)
                return refuse("the cube map's faces are not all there and alike");
        }
    }
    if (!webgl2() && (!is_power_of_two(first.width) || !is_power_of_two(first.height)))
        return refuse("the sizes are not powers of two");
    if (info.is_compressed() || info.is_depth_stencil() || info.is_integer())
        return refuse("the format has no mipmaps made for it");
    bool renderable = info.renderable || (info.type == 0 && info.renderable_with_float_extension && enabled(Extension::ExtColorBufferFloat));
    // Unsized formats (WebGL 1's, and the few WebGL 2 keeps) all make mipmaps.
    if (info.type != 0)
        renderable = !info.srgb || webgl2();
    if (info.type == 0 && (!renderable || !info.filterable))
        return refuse("the format is not one that is both drawn into and filtered");
    if (!webgl2() && info.srgb)
        return refuse("an sRGB texture has no mipmaps made for it");
    bool const volume = texture->target == GL_TEXTURE_3D;
    int count = full_chain(first.width, first.height, volume ? first.depth : 1);
    count = std::min(count, Texture::max_levels - base);
    if (texture->immutable)
        count = std::min(count, texture->immutable_levels - base);
    else
        count = std::min(count, std::max(1, texture->max_level - base + 1));
    if (!texture->immutable) {
        for (int face = 0; face < texture->faces(); ++face) {
            for (int i = 1; i < count; ++i) {
                define_level(*texture, face, base + i, info, level_size(first.width, i), level_size(first.height, i),
                    volume ? level_size(first.depth, i) : first.depth, {});
            }
        }
    }
    if (count < 2 || !settle(*texture))
        return;
    VkFormatProperties const can = m_gpu->format_properties(first.kept);
    constexpr VkFlags needed = format_feature_blit_src | format_feature_blit_dst | format_feature_sampled_image_filter_linear;
    if ((can.optimalTilingFeatures & needed) != needed)
        return;
    GpuImage& image = *texture->image;
    prepare(image);
    end_pass();
    keep(texture->image);
    std::uint32_t const layers = texture->target == GL_TEXTURE_CUBE_MAP ? 6 : texture->target == GL_TEXTURE_2D_ARRAY ? image.shape.layers : 1;
    for (int i = 1; i < count; ++i) {
        auto const from = static_cast<std::uint32_t>(base - texture->image_base + i - 1);
        VkImageBlit blit {};
        blit.srcSubresource = { aspect_color, from, 0, layers };
        blit.dstSubresource = { aspect_color, from + 1, 0, layers };
        blit.srcOffsets[1] = { level_size(first.width, i - 1), level_size(first.height, i - 1), volume ? level_size(first.depth, i - 1) : 1 };
        blit.dstOffsets[1] = { level_size(first.width, i), level_size(first.height, i), volume ? level_size(first.depth, i) : 1 };
        m_gpu->vk().cmd_blit_image(commands(), image.image, layout_general, image.image, layout_general, 1, &blit, filter_linear);
        barrier();
    }
    texture_changed(*texture);
}

void Context::copy_tex_image_2d(GLenum target, int level, GLenum internal_format, int x, int y, int width, int height, int border)
{
    char const* const function = "copyTexImage2D";
    auto const refuse = [&](GLenum code, char const* why) { error(code, std::string(function) + ": " + why); };
    TexTarget where;
    if (!texture_target(target, false, true, where, function))
        return;
    // The formats a copy can make: WebGL 1's unsized ones, and in WebGL 2
    // the sized ones too.
    FormatInfo const* info = unsized_format(internal_format, GL_UNSIGNED_BYTE);
    if (info && (info->srgb || info->is_depth_stencil()))
        info = nullptr;
    if (!info && webgl2()) {
        info = sized_format(internal_format);
        if (info && (info->is_depth_stencil() || info->internal == GL_RGB9_E5))
            info = nullptr;
    }
    if (!info)
        return refuse(GL_INVALID_ENUM, "not an internal format a copy can make");
    if (where.texture->immutable)
        return refuse(GL_INVALID_OPERATION, "the texture's storage cannot be changed");
    if (!check_level_size(target, level, width, height, 1, function))
        return;
    if (border != 0)
        return refuse(GL_INVALID_VALUE, "the border is not 0");
    TargetImage source;
    int source_width = 0;
    int source_height = 0;
    if (!read_source(source, source_width, source_height, function))
        return;
    FormatInfo const& from = *source.format;
    // An unsized format copied from floats is of the floats' type.
    if (info->type == GL_UNSIGNED_BYTE && from.is_float() && !webgl2()) {
        info = unsized_format(internal_format, from.bits[0] == 32 ? GL_FLOAT : GL_HALF_FLOAT_OES);
        if (!info)
            return refuse(GL_INVALID_OPERATION, "the framebuffer's floats have no such format");
    }
    // The copy keeps a subset of what the source has.
    bool const needs_alpha = info->bits[3] != 0;
    bool const needs_color = info->bits[0] != 0;
    if ((needs_alpha && from.bits[3] == 0) || (needs_color && from.bits[0] == 0) || (info->bits[1] != 0 && from.bits[1] == 0)
        || (info->bits[2] != 0 && from.bits[2] == 0))
        return refuse(GL_INVALID_OPERATION, "the framebuffer has no such channels");
    if (info->numeric != from.numeric && (info->is_integer() || from.is_integer() || info->is_float() != from.is_float()))
        return refuse(GL_INVALID_OPERATION, "the framebuffer's kind of number is not the format's");
    if (info->type == 0 && info->srgb != from.srgb)
        return refuse(GL_INVALID_OPERATION, "the framebuffer's color encoding is not the format's");
    if (feedback_source_is(*where.texture, where.face, level))
        return refuse(GL_INVALID_OPERATION, "the level is the one being read");
    define_level(*where.texture, where.face, level, *info, width, height, 1, {});
    copy_from_framebuffer(*where.texture, where.face, level, 0, 0, 0, x, y, width, height, function);
}

void Context::copy_tex_sub_image_2d(GLenum target, int level, int xoffset, int yoffset, int x, int y, int width, int height)
{
    TexTarget where;
    if (!texture_target(target, false, true, where, "copyTexSubImage2D"))
        return;
    copy_from_framebuffer(*where.texture, where.face, level, xoffset, yoffset, 0, x, y, width, height, "copyTexSubImage2D");
}

void Context::copy_tex_sub_image_3d(GLenum target, int level, int xoffset, int yoffset, int zoffset, int x, int y, int width, int height)
{
    TexTarget where;
    if (!texture_target(target, true, false, where, "copyTexSubImage3D"))
        return;
    copy_from_framebuffer(*where.texture, where.face, level, xoffset, yoffset, zoffset, x, y, width, height, "copyTexSubImage3D");
}

void Context::copy_from_framebuffer(Texture& texture, int face, int level, int xoffset, int yoffset, int zoffset, int x, int y, int width,
    int height, char const* function)
{
    auto const refuse = [&](GLenum code, char const* why) { error(code, std::string(function) + ": " + why); };
    if (level < 0 || level >= Texture::max_levels)
        return refuse(GL_INVALID_VALUE, "no such level");
    TextureLevel const& one = texture.levels[static_cast<std::size_t>(face)][static_cast<std::size_t>(level)];
    if (!one.defined)
        return refuse(GL_INVALID_OPERATION, "the level has not been defined");
    if (width < 0 || height < 0 || xoffset < 0 || yoffset < 0 || zoffset < 0)
        return refuse(GL_INVALID_VALUE, "a negative offset or size");
    if (static_cast<std::int64_t>(xoffset) + width > one.width || static_cast<std::int64_t>(yoffset) + height > one.height
        || zoffset >= one.depth)
        return refuse(GL_INVALID_VALUE, "the pixels reach outside the level");
    FormatInfo const& info = *one.format;
    if (info.is_compressed() || info.is_depth_stencil())
        return refuse(GL_INVALID_OPERATION, "the level's format is not one a copy writes");
    TargetImage source;
    int source_width = 0;
    int source_height = 0;
    if (!read_source(source, source_width, source_height, function))
        return;
    FormatInfo const& from = *source.format;
    if ((info.bits[3] != 0 && from.bits[3] == 0) || (info.bits[0] != 0 && from.bits[0] == 0))
        return refuse(GL_INVALID_OPERATION, "the framebuffer has no such channels");
    if (info.numeric != from.numeric && (info.is_integer() || from.is_integer() || info.is_float() != from.is_float()))
        return refuse(GL_INVALID_OPERATION, "the framebuffer's kind of number is not the format's");
    if (feedback_source_is(texture, face, level))
        return refuse(GL_INVALID_OPERATION, "the level is the one being read");
    // The part of the rectangle that is inside the framebuffer: what is
    // outside leaves the level as it is.
    int const left = std::max(x, 0);
    int const bottom = std::max(y, 0);
    int const right = static_cast<int>(std::min<std::int64_t>(static_cast<std::int64_t>(x) + width, source_width));
    int const top = static_cast<int>(std::min<std::int64_t>(static_cast<std::int64_t>(y) + height, source_height));
    if (right <= left || top <= bottom)
        return;
    int const w = right - left;
    int const h = top - bottom;
    VkFormat const source_kept = source.image->shape.format;
    std::vector<std::uint8_t> const read = download(*source.image, source.level, source.layer, left, bottom, w, h, aspect_color);
    if (read.empty())
        return;
    // Through the page's own pixel types: bytes, floats or integers,
    // whichever holds the source's numbers whole.
    GLenum format = GL_RGBA;
    GLenum type = GL_UNSIGNED_BYTE;
    if (from.numeric == Numeric::Int) {
        format = GL_RGBA_INTEGER;
        type = GL_INT;
    } else if (from.numeric == Numeric::UInt) {
        format = GL_RGBA_INTEGER;
        type = GL_UNSIGNED_INT;
    } else if (from.numeric == Numeric::Float || from.bits[0] > 8) {
        type = GL_FLOAT;
    }
    std::size_t const pixel = client_pixel_bytes(format, type);
    std::vector<std::uint8_t> client(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * pixel);
    pack_pixels(source_kept, from.numeric, from.bits[3] == 0, read.data(), w, h, format, type, static_cast<std::size_t>(w) * pixel, client.data());
    TextureLevel shape;
    shape.format = &info;
    shape.kept = one.kept;
    std::vector<std::uint8_t> texels(level_bytes(shape, w, h, 1));
    ClientLayout layout;
    layout.pixel = pixel;
    layout.row_stride = static_cast<std::size_t>(w) * pixel;
    layout.image_stride = layout.row_stride * static_cast<std::size_t>(h);
    unpack_pixels(info, one.kept, format, type, client.data(), layout, w, h, 1, Conversion {}, texels.data());
    write_level(texture, face, level, xoffset + (left - x), yoffset + (bottom - y), zoffset, w, h, 1, texels);
}

}
