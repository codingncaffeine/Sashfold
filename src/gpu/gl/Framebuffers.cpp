#include "gpu/gl/Context.h"

#include "gpu/Shaders.h"
#include "gpu/gl/Internal.h"

#include <algorithm>
#include <cmath>
#include <cstring>

// Renderbuffers, framebuffers and the drawing buffer: what is drawn into
// and read from, the completeness rules, and the calls that work on a
// framebuffer whole — clear, readPixels, blitFramebuffer.

namespace sashfold::gpu::gl {

using namespace vk;

namespace {

bool is_framebuffer_target(GLenum target, bool webgl2)
{
    return target == GL_FRAMEBUFFER || (webgl2 && (target == GL_DRAW_FRAMEBUFFER || target == GL_READ_FRAMEBUFFER));
}

}

std::shared_ptr<Renderbuffer> Context::create_renderbuffer()
{
    auto renderbuffer = std::make_shared<Renderbuffer>();
    renderbuffer->context = m_id;
    return renderbuffer;
}

std::shared_ptr<Framebuffer> Context::create_framebuffer()
{
    auto framebuffer = std::make_shared<Framebuffer>();
    framebuffer->context = m_id;
    return framebuffer;
}

// --- Renderbuffers --------------------------------------------------------------------

void Context::bind_renderbuffer(GLenum target, std::shared_ptr<Renderbuffer> renderbuffer)
{
    if (target != GL_RENDERBUFFER)
        return error(GL_INVALID_ENUM, "bindRenderbuffer: not RENDERBUFFER");
    if (!usable(renderbuffer.get(), true, "bindRenderbuffer"))
        return;
    if (renderbuffer)
        renderbuffer->bound_once = true;
    m_renderbuffer = std::move(renderbuffer);
}

bool Context::color_renderable(FormatInfo const& info, VkFormat kept)
{
    if (info.is_depth_stencil() || info.is_compressed() || info.swizzle != Swizzle::None)
        return false;
    if (!device_can(kept, format_feature_color_attachment))
        return false;
    if (info.is_float()) {
        bool const full = info.bits[0] == 32;
        if (info.type != 0) {
            // WebGL 1's float textures: drawn into where the device can,
            // as browsers allow with the texture extension alone.
            return info.channels >= 3;
        }
        if (!info.renderable_with_float_extension)
            return false;
        if (webgl2())
            return enabled(Extension::ExtColorBufferFloat) || (!full && info.internal != GL_R11F_G11F_B10F && enabled(Extension::ExtColorBufferHalfFloat));
        return full ? enabled(Extension::WebglColorBufferFloat) : enabled(Extension::ExtColorBufferHalfFloat);
    }
    return info.renderable;
}

void Context::renderbuffer_storage(GLenum target, int samples, GLenum internal_format, int width, int height, bool multisample_call)
{
    char const* const function = multisample_call ? "renderbufferStorageMultisample" : "renderbufferStorage";
    auto const refuse = [&](GLenum code, char const* why) { error(code, std::string(function) + ": " + why); };
    if (target != GL_RENDERBUFFER)
        return refuse(GL_INVALID_ENUM, "not RENDERBUFFER");
    FormatInfo const* info = sized_format(internal_format);
    if (info) {
        bool allowed = false;
        switch (internal_format) {
        case GL_RGBA4:
        case GL_RGB565:
        case GL_RGB5_A1:
        case GL_DEPTH_COMPONENT16:
        case GL_STENCIL_INDEX8:
        case GL_DEPTH_STENCIL:
            allowed = true;
            break;
        case GL_SRGB8_ALPHA8:
            allowed = webgl2() || enabled(Extension::ExtSrgb);
            break;
        case GL_RGBA32F:
            allowed = webgl2() ? enabled(Extension::ExtColorBufferFloat) : enabled(Extension::WebglColorBufferFloat);
            break;
        case GL_RGBA16F:
            allowed = enabled(Extension::ExtColorBufferHalfFloat) || (webgl2() && enabled(Extension::ExtColorBufferFloat));
            break;
        case GL_RGB16F:
            allowed = !webgl2() && enabled(Extension::ExtColorBufferHalfFloat);
            break;
        default:
            allowed = webgl2() && (info->is_depth_stencil() || color_renderable(*info, kept_format(*info)));
            break;
        }
        if (!allowed)
            info = nullptr;
    }
    if (!info)
        return refuse(GL_INVALID_ENUM, "not a format a renderbuffer can have");
    if (width < 0 || height < 0 || samples < 0)
        return refuse(GL_INVALID_VALUE, "a negative size");
    if (width > m_limits.max_renderbuffer_size || height > m_limits.max_renderbuffer_size)
        return refuse(GL_INVALID_VALUE, "larger than MAX_RENDERBUFFER_SIZE");
    if (samples > m_limits.max_samples || (samples > 0 && info->is_integer()))
        return refuse(GL_INVALID_OPERATION, "more samples than the format takes");
    if (!m_renderbuffer)
        return refuse(GL_INVALID_OPERATION, "no renderbuffer is bound");
    Renderbuffer& renderbuffer = *m_renderbuffer;
    renderbuffer.image.reset();
    renderbuffer.internal_format = internal_format;
    renderbuffer.format = info;
    renderbuffer.kept = kept_format(*info);
    renderbuffer.width = width;
    renderbuffer.height = height;
    // Any count asked for is rounded up to one the device has.
    renderbuffer.samples = samples == 0 ? 0 : m_limits.max_samples;
    if (width == 0 || height == 0)
        return;
    ImageShape shape;
    shape.format = renderbuffer.kept;
    shape.clear_alpha = empty_alpha(*renderbuffer.format);
    shape.width = static_cast<std::uint32_t>(width);
    shape.height = static_cast<std::uint32_t>(height);
    shape.samples = sample_bits(renderbuffer.samples);
    shape.aspect = aspects_of(renderbuffer.kept);
    shape.usage = image_usage_transfer_src | image_usage_transfer_dst
        | (shape.aspect == aspect_color ? image_usage_color_attachment : image_usage_depth_stencil_attachment);
    renderbuffer.image = make_image(shape);
    if (!renderbuffer.image) {
        renderbuffer.width = 0;
        renderbuffer.height = 0;
    }
}

Param Context::get_renderbuffer_parameter(GLenum target, GLenum name)
{
    if (target != GL_RENDERBUFFER) {
        error(GL_INVALID_ENUM, "getRenderbufferParameter: not RENDERBUFFER");
        return Param::null();
    }
    if (!m_renderbuffer) {
        error(GL_INVALID_OPERATION, "getRenderbufferParameter: no renderbuffer is bound");
        return Param::null();
    }
    Renderbuffer const& renderbuffer = *m_renderbuffer;
    FormatInfo const* const info = renderbuffer.format;
    bool const stored = info != nullptr && renderbuffer.image != nullptr;
    switch (name) {
    case GL_RENDERBUFFER_WIDTH:
        return Param::of_int(renderbuffer.width);
    case GL_RENDERBUFFER_HEIGHT:
        return Param::of_int(renderbuffer.height);
    case GL_RENDERBUFFER_INTERNAL_FORMAT:
        return Param::of_uint(renderbuffer.internal_format);
    case GL_RENDERBUFFER_RED_SIZE:
        return Param::of_int(stored ? info->bits[0] : 0);
    case GL_RENDERBUFFER_GREEN_SIZE:
        return Param::of_int(stored ? info->bits[1] : 0);
    case GL_RENDERBUFFER_BLUE_SIZE:
        return Param::of_int(stored ? info->bits[2] : 0);
    case GL_RENDERBUFFER_ALPHA_SIZE:
        return Param::of_int(stored ? info->bits[3] : 0);
    case GL_RENDERBUFFER_DEPTH_SIZE:
        return Param::of_int(stored ? info->depth_bits : 0);
    case GL_RENDERBUFFER_STENCIL_SIZE:
        return Param::of_int(stored ? info->stencil_bits : 0);
    case GL_RENDERBUFFER_SAMPLES:
        if (webgl2())
            return Param::of_int(renderbuffer.samples);
        break;
    default:
        break;
    }
    error(GL_INVALID_ENUM, "getRenderbufferParameter: not a renderbuffer parameter");
    return Param::null();
}

Param Context::get_internalformat_parameter(GLenum target, GLenum internal_format, GLenum name)
{
    if (target != GL_RENDERBUFFER) {
        error(GL_INVALID_ENUM, "getInternalformatParameter: not RENDERBUFFER");
        return Param::null();
    }
    FormatInfo const* const info = sized_format(internal_format);
    if (!info || (!info->is_depth_stencil() && !info->renderable && !info->renderable_with_float_extension)) {
        error(GL_INVALID_ENUM, "getInternalformatParameter: not a format a renderbuffer can have");
        return Param::null();
    }
    if (name != GL_SAMPLES) {
        error(GL_INVALID_ENUM, "getInternalformatParameter: not SAMPLES");
        return Param::null();
    }
    std::vector<double> counts;
    if (!info->is_integer() && m_limits.max_samples > 1)
        counts.push_back(m_limits.max_samples);
    return Param::of_ints(std::move(counts));
}

void Context::delete_renderbuffer(std::shared_ptr<Renderbuffer> const& renderbuffer)
{
    if (!renderbuffer || renderbuffer->context != m_id || renderbuffer->deleted)
        return;
    renderbuffer->deleted = true;
    if (m_renderbuffer == renderbuffer)
        m_renderbuffer.reset();
    detach_everywhere(nullptr, renderbuffer.get());
}

// --- Framebuffers ---------------------------------------------------------------------

void Context::bind_framebuffer(GLenum target, std::shared_ptr<Framebuffer> framebuffer)
{
    if (!is_framebuffer_target(target, webgl2()))
        return error(GL_INVALID_ENUM, "bindFramebuffer: not a framebuffer target");
    if (!usable(framebuffer.get(), true, "bindFramebuffer"))
        return;
    if (framebuffer)
        framebuffer->bound_once = true;
    if (target != GL_READ_FRAMEBUFFER)
        m_draw_framebuffer = framebuffer;
    if (target != GL_DRAW_FRAMEBUFFER)
        m_read_framebuffer = framebuffer;
}

void Context::delete_framebuffer(std::shared_ptr<Framebuffer> const& framebuffer)
{
    if (!framebuffer || framebuffer->context != m_id || framebuffer->deleted)
        return;
    framebuffer->deleted = true;
    if (m_draw_framebuffer == framebuffer)
        m_draw_framebuffer.reset();
    if (m_read_framebuffer == framebuffer)
        m_read_framebuffer.reset();
    if (m_pass && framebuffer->target.get() == m_pass)
        end_pass();
}

Framebuffer* Context::framebuffer_at(GLenum target, char const* function, bool& ok)
{
    ok = is_framebuffer_target(target, webgl2());
    if (!ok) {
        error(GL_INVALID_ENUM, std::string(function) + ": not a framebuffer target");
        return nullptr;
    }
    return target == GL_READ_FRAMEBUFFER ? m_read_framebuffer.get() : m_draw_framebuffer.get();
}

Attachment* Context::attachment_slot(Framebuffer& framebuffer, GLenum attachment)
{
    switch (attachment) {
    case GL_DEPTH_ATTACHMENT:
        return &framebuffer.depth;
    case GL_STENCIL_ATTACHMENT:
        return &framebuffer.stencil;
    case GL_DEPTH_STENCIL_ATTACHMENT:
        return &framebuffer.depth_stencil;
    default:
        break;
    }
    bool const many = webgl2() || enabled(Extension::WebglDrawBuffers);
    if (attachment >= GL_COLOR_ATTACHMENT0 && attachment < GL_COLOR_ATTACHMENT0 + static_cast<GLenum>(many ? m_limits.max_color_attachments : 1))
        return &framebuffer.color[attachment - GL_COLOR_ATTACHMENT0];
    return nullptr;
}

void Context::detach_everywhere(Texture const* texture, Renderbuffer const* renderbuffer)
{
    for (Framebuffer* framebuffer : { m_draw_framebuffer.get(), m_read_framebuffer.get() }) {
        if (!framebuffer)
            continue;
        auto const drop = [&](Attachment& attachment) {
            if ((texture && attachment.texture.get() == texture) || (renderbuffer && attachment.renderbuffer.get() == renderbuffer))
                attachment = Attachment {};
        };
        for (Attachment& color : framebuffer->color)
            drop(color);
        drop(framebuffer->depth);
        drop(framebuffer->stencil);
        drop(framebuffer->depth_stencil);
    }
}

void Context::framebuffer_renderbuffer(GLenum target, GLenum attachment, GLenum renderbuffer_target, std::shared_ptr<Renderbuffer> renderbuffer)
{
    bool ok = false;
    Framebuffer* const framebuffer = framebuffer_at(target, "framebufferRenderbuffer", ok);
    if (!ok)
        return;
    if (renderbuffer_target != GL_RENDERBUFFER)
        return error(GL_INVALID_ENUM, "framebufferRenderbuffer: not RENDERBUFFER");
    if (!framebuffer)
        return error(GL_INVALID_OPERATION, "framebufferRenderbuffer: no framebuffer is bound");
    Attachment* const slot = attachment_slot(*framebuffer, attachment);
    if (!slot)
        return error(GL_INVALID_ENUM, "framebufferRenderbuffer: not an attachment point");
    if (!usable(renderbuffer.get(), true, "framebufferRenderbuffer"))
        return;
    if (renderbuffer && !renderbuffer->bound_once)
        return error(GL_INVALID_OPERATION, "framebufferRenderbuffer: the renderbuffer has never been bound");
    Attachment made;
    made.renderbuffer = std::move(renderbuffer);
    if (webgl2() && attachment == GL_DEPTH_STENCIL_ATTACHMENT) {
        // In WebGL 2 the combined point is the two points together.
        framebuffer->depth = made;
        framebuffer->stencil = made;
        return;
    }
    *slot = std::move(made);
}

void Context::framebuffer_texture_2d(GLenum target, GLenum attachment, GLenum texture_target, std::shared_ptr<Texture> texture, int level)
{
    bool ok = false;
    Framebuffer* const framebuffer = framebuffer_at(target, "framebufferTexture2D", ok);
    if (!ok)
        return;
    bool const face = texture_target >= GL_TEXTURE_CUBE_MAP_POSITIVE_X && texture_target <= GL_TEXTURE_CUBE_MAP_NEGATIVE_Z;
    if (texture_target != GL_TEXTURE_2D && !face)
        return error(GL_INVALID_ENUM, "framebufferTexture2D: not a texture target");
    if (!framebuffer)
        return error(GL_INVALID_OPERATION, "framebufferTexture2D: no framebuffer is bound");
    Attachment* const slot = attachment_slot(*framebuffer, attachment);
    if (!slot)
        return error(GL_INVALID_ENUM, "framebufferTexture2D: not an attachment point");
    if (!usable(texture.get(), true, "framebufferTexture2D"))
        return;
    if (texture) {
        if (texture->target != (face ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D))
            return error(GL_INVALID_OPERATION, "framebufferTexture2D: the texture is not of that target, or was never bound");
        int const largest = face ? m_limits.max_cube_size : m_limits.max_texture_size;
        if (level < 0 || (webgl2() ? (largest >> level) == 0 || level >= Texture::max_levels : level != 0))
            return error(GL_INVALID_VALUE, "framebufferTexture2D: no such level");
    }
    Attachment made;
    if (texture) {
        made.texture = std::move(texture);
        made.level = level;
        made.face = face ? static_cast<int>(texture_target - GL_TEXTURE_CUBE_MAP_POSITIVE_X) : 0;
    }
    if (webgl2() && attachment == GL_DEPTH_STENCIL_ATTACHMENT) {
        framebuffer->depth = made;
        framebuffer->stencil = made;
        return;
    }
    *slot = std::move(made);
}

void Context::framebuffer_texture_layer(GLenum target, GLenum attachment, std::shared_ptr<Texture> texture, int level, int layer)
{
    bool ok = false;
    Framebuffer* const framebuffer = framebuffer_at(target, "framebufferTextureLayer", ok);
    if (!ok)
        return;
    if (!framebuffer)
        return error(GL_INVALID_OPERATION, "framebufferTextureLayer: no framebuffer is bound");
    Attachment* const slot = attachment_slot(*framebuffer, attachment);
    if (!slot)
        return error(GL_INVALID_ENUM, "framebufferTextureLayer: not an attachment point");
    if (!usable(texture.get(), true, "framebufferTextureLayer"))
        return;
    if (texture) {
        if (texture->target != GL_TEXTURE_3D && texture->target != GL_TEXTURE_2D_ARRAY)
            return error(GL_INVALID_OPERATION, "framebufferTextureLayer: the texture has no layers");
        bool const volume = texture->target == GL_TEXTURE_3D;
        int const largest = volume ? m_limits.max_3d_size : m_limits.max_texture_size;
        if (level < 0 || (largest >> level) == 0 || level >= Texture::max_levels)
            return error(GL_INVALID_VALUE, "framebufferTextureLayer: no such level");
        if (layer < 0 || layer >= (volume ? (largest >> level) : m_limits.max_array_layers))
            return error(GL_INVALID_VALUE, "framebufferTextureLayer: no such layer");
    }
    Attachment made;
    if (texture) {
        made.texture = std::move(texture);
        made.level = level;
        made.layer = layer;
    }
    if (attachment == GL_DEPTH_STENCIL_ATTACHMENT) {
        framebuffer->depth = made;
        framebuffer->stencil = made;
        return;
    }
    *slot = std::move(made);
}

bool Context::attachment_info(Attachment const& attachment, FormatInfo const*& format, int& width, int& height, int& samples) const
{
    if (attachment.renderbuffer) {
        Renderbuffer const& renderbuffer = *attachment.renderbuffer;
        if (!renderbuffer.image || !renderbuffer.format)
            return false;
        format = renderbuffer.format;
        width = renderbuffer.width;
        height = renderbuffer.height;
        samples = renderbuffer.samples;
        return true;
    }
    if (attachment.texture) {
        if (attachment.level < 0 || attachment.level >= Texture::max_levels)
            return false;
        TextureLevel const& level = attachment.texture->levels[static_cast<std::size_t>(attachment.face)][static_cast<std::size_t>(attachment.level)];
        if (!level.defined)
            return false;
        if ((attachment.texture->target == GL_TEXTURE_3D || attachment.texture->target == GL_TEXTURE_2D_ARRAY) && attachment.layer >= level.depth)
            return false;
        format = level.format;
        width = level.width;
        height = level.height;
        samples = 0;
        return true;
    }
    return false;
}

Attachment const* Context::depth_attachment(Framebuffer const& framebuffer) const
{
    if (!framebuffer.depth.empty())
        return &framebuffer.depth;
    if (!webgl2() && !framebuffer.depth_stencil.empty())
        return &framebuffer.depth_stencil;
    return nullptr;
}

Attachment const* Context::stencil_attachment(Framebuffer const& framebuffer) const
{
    if (!framebuffer.stencil.empty())
        return &framebuffer.stencil;
    if (!webgl2() && !framebuffer.depth_stencil.empty())
        return &framebuffer.depth_stencil;
    return nullptr;
}

GLenum Context::status_of(Framebuffer const& framebuffer)
{
    int first_width = -1;
    int first_height = -1;
    int first_samples = -1;
    bool any = false;
    bool sizes_differ = false;
    bool samples_differ = false;
    auto const check = [&](Attachment const& attachment, int point) -> bool {
        if (attachment.empty())
            return true;
        FormatInfo const* format = nullptr;
        int width = 0;
        int height = 0;
        int samples = 0;
        if (!attachment_info(attachment, format, width, height, samples))
            return false;
        // A cube map is attached whole or not at all: its six faces alike.
        if (attachment.texture && attachment.texture->target == GL_TEXTURE_CUBE_MAP) {
            for (std::size_t face = 0; face < 6; ++face) {
                TextureLevel const& one = attachment.texture->levels[face][static_cast<std::size_t>(attachment.level)];
                if (!one.defined || one.format != format || one.width != width || one.height != height || one.width != one.height)
                    return false;
            }
        }
        VkFormat const kept = format->is_compressed() ? format->vk : kept_format(*format);
        // 0 a color point, 1 depth, 2 stencil, 3 depth and stencil.
        switch (point) {
        case 0:
            if (!color_renderable(*format, kept))
                return false;
            break;
        case 1:
            if (format->depth_bits == 0 || (!webgl2() && format->stencil_bits != 0))
                return false;
            break;
        case 2:
            if (format->stencil_bits == 0 || (!webgl2() && format->depth_bits != 0))
                return false;
            break;
        default:
            if (format->depth_bits == 0 || format->stencil_bits == 0)
                return false;
            break;
        }
        if (any && (width != first_width || height != first_height))
            sizes_differ = true;
        if (any && samples != first_samples)
            samples_differ = true;
        if (!any) {
            first_width = width;
            first_height = height;
            first_samples = samples;
        }
        any = true;
        return true;
    };
    for (Attachment const& color : framebuffer.color) {
        if (!check(color, 0))
            return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT;
    }
    if (!check(framebuffer.depth, 1) || !check(framebuffer.stencil, 2) || (!webgl2() && !check(framebuffer.depth_stencil, 3)))
        return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT;
    if (!any)
        return GL_FRAMEBUFFER_INCOMPLETE_MISSING_ATTACHMENT;
    // One image is at one color point only.
    for (std::size_t i = 0; i < framebuffer.color.size(); ++i) {
        Attachment const& a = framebuffer.color[i];
        if (a.empty())
            continue;
        for (std::size_t j = i + 1; j < framebuffer.color.size(); ++j) {
            Attachment const& b = framebuffer.color[j];
            if (a.renderbuffer == b.renderbuffer && a.texture == b.texture && a.level == b.level && a.face == b.face && a.layer == b.layer)
                return GL_FRAMEBUFFER_UNSUPPORTED;
        }
    }
    if (!webgl2()) {
        if (sizes_differ)
            return GL_FRAMEBUFFER_INCOMPLETE_DIMENSIONS;
        // One of the three points at most: two are a conflict.
        int const points = (framebuffer.depth.empty() ? 0 : 1) + (framebuffer.stencil.empty() ? 0 : 1) + (framebuffer.depth_stencil.empty() ? 0 : 1);
        if (points > 1)
            return GL_FRAMEBUFFER_UNSUPPORTED;
    } else {
        if (samples_differ)
            return GL_FRAMEBUFFER_INCOMPLETE_MULTISAMPLE;
        Attachment const& d = framebuffer.depth;
        Attachment const& s = framebuffer.stencil;
        if (!d.empty() && !s.empty()
            && (d.renderbuffer != s.renderbuffer || d.texture != s.texture || d.level != s.level || d.face != s.face || d.layer != s.layer))
            return GL_FRAMEBUFFER_UNSUPPORTED;
    }
    return GL_FRAMEBUFFER_COMPLETE;
}

GLenum Context::check_framebuffer_status(GLenum target)
{
    bool ok = false;
    Framebuffer* const framebuffer = framebuffer_at(target, "checkFramebufferStatus", ok);
    if (!ok)
        return 0;
    return framebuffer ? status_of(*framebuffer) : GL_FRAMEBUFFER_COMPLETE;
}

bool Context::attachment_image(Attachment const& attachment, TargetImage& out)
{
    if (attachment.renderbuffer) {
        out.image = attachment.renderbuffer->image;
        out.level = 0;
        out.layer = 0;
        out.format = attachment.renderbuffer->format;
        return out.image != nullptr;
    }
    if (!attachment.texture || !level_image(*attachment.texture, attachment.face, attachment.level, out))
        return false;
    out.layer += static_cast<std::uint32_t>(attachment.layer);
    return true;
}

void Context::default_target(Target& out)
{
    out = Target {};
    out.is_default = true;
    out.color[0].image = m_multisample ? m_multisample : m_color;
    out.color[0].format = sized_format(m_attributes.alpha ? GL_RGBA8 : GL_RGB8);
    out.draws[0] = m_default_draw_buffer != GL_NONE;
    if (m_depth_stencil) {
        out.depth_stencil.image = m_depth_stencil;
        out.depth_stencil.format = sized_format(GL_DEPTH24_STENCIL8);
        out.has_depth = m_attributes.depth;
        out.has_stencil = m_attributes.stencil;
    }
    out.width = m_buffer_width;
    out.height = m_buffer_height;
    out.samples = m_multisample ? m_limits.max_samples : 1;
}

bool Context::resolve_framebuffer(Framebuffer* framebuffer, Target& out)
{
    if (!framebuffer) {
        default_target(out);
        return true;
    }
    if (status_of(*framebuffer) != GL_FRAMEBUFFER_COMPLETE)
        return false;
    out = Target {};
    int width = 1 << 30;
    int height = 1 << 30;
    auto const take = [&](Attachment const& attachment, TargetImage& into) -> bool {
        FormatInfo const* format = nullptr;
        int w = 0;
        int h = 0;
        int samples = 0;
        if (!attachment_info(attachment, format, w, h, samples) || !attachment_image(attachment, into))
            return false;
        width = std::min(width, w);
        height = std::min(height, h);
        out.samples = std::max(1, samples);
        return true;
    };
    for (std::size_t i = 0; i < framebuffer->color.size(); ++i) {
        if (framebuffer->color[i].empty())
            continue;
        if (!take(framebuffer->color[i], out.color[i]))
            return false;
        out.draws[i] = framebuffer->draw_buffers[i] != GL_NONE;
    }
    Attachment const* const depth = depth_attachment(*framebuffer);
    Attachment const* const stencil = stencil_attachment(*framebuffer);
    if (depth || stencil) {
        if (!take(depth ? *depth : *stencil, out.depth_stencil))
            return false;
        out.has_depth = depth != nullptr;
        out.has_stencil = stencil != nullptr;
    }
    out.width = width;
    out.height = height;
    return true;
}

bool Context::resolve_target(bool reading, Target& out, char const* function)
{
    Framebuffer* const framebuffer = reading ? m_read_framebuffer.get() : m_draw_framebuffer.get();
    if (!resolve_framebuffer(framebuffer, out)) {
        if (!lost())
            error(GL_INVALID_FRAMEBUFFER_OPERATION, std::string(function) + ": the framebuffer is not complete");
        return false;
    }
    return true;
}

VkRenderPass Context::render_pass_for(Target const& target)
{
    std::vector<std::uint32_t> key;
    std::vector<VkAttachmentDescription> attachments;
    std::array<VkAttachmentReference, Framebuffer::max_color> colors;
    std::uint32_t color_count = 0;
    VkFlags const samples = sample_bits(target.samples);
    key.push_back(samples);
    for (std::size_t i = 0; i < target.color.size(); ++i) {
        colors[i] = { attachment_unused, layout_general };
        if (!target.color[i].image || !target.draws[i]) {
            key.push_back(0);
            continue;
        }
        VkFormat const format = target.color[i].image->shape.format;
        key.push_back(static_cast<std::uint32_t>(format));
        colors[i] = { static_cast<std::uint32_t>(attachments.size()), layout_general };
        attachments.push_back({ 0, format, samples, load_op_load, store_op_store, load_op_dont_care, store_op_dont_care, layout_general, layout_general });
        color_count = static_cast<std::uint32_t>(i) + 1;
    }
    VkAttachmentReference depth { attachment_unused, layout_general };
    if (target.depth_stencil.image) {
        VkFormat const format = target.depth_stencil.image->shape.format;
        key.push_back(static_cast<std::uint32_t>(format));
        depth.attachment = static_cast<std::uint32_t>(attachments.size());
        attachments.push_back({ 0, format, samples, load_op_load, store_op_store, load_op_load, store_op_store, layout_general, layout_general });
    } else {
        key.push_back(0);
    }
    auto const found = m_passes.find(key);
    if (found != m_passes.end())
        return found->second;
    VkSubpassDescription const subpass { 0, bind_point_graphics, 0, nullptr, color_count, colors.data(), nullptr,
        target.depth_stencil.image ? &depth : nullptr, 0, nullptr };
    VkRenderPassCreateInfo const info { st::render_pass_create_info, nullptr, 0, static_cast<std::uint32_t>(attachments.size()), attachments.data(), 1,
        &subpass, 0, nullptr };
    VkRenderPass pass = 0;
    if (VkResult const r = m_gpu->vk().create_render_pass(m_gpu->device(), &info, nullptr, &pass); r != success) {
        m_gpu->note(r);
        fail("no render pass");
        return 0;
    }
    m_passes.emplace(std::move(key), pass);
    return pass;
}

bool Context::begin_pass(Target const& target, Framebuffer* framebuffer)
{
    // What the device's framebuffer would be made of, to know whether the
    // one made before still stands.
    std::vector<std::uint64_t> stamp;
    stamp.reserve(32);
    for (std::size_t i = 0; i < target.color.size(); ++i) {
        TargetImage const& color = target.color[i];
        bool const used = color.image && target.draws[i];
        stamp.push_back(used ? color.image->image : 0);
        stamp.push_back(used ? (static_cast<std::uint64_t>(color.level) << 32) | color.layer : 0);
    }
    stamp.push_back(target.depth_stencil.image ? target.depth_stencil.image->image : 0);
    stamp.push_back((static_cast<std::uint64_t>(target.depth_stencil.level) << 32) | target.depth_stencil.layer);
    stamp.push_back((static_cast<std::uint64_t>(static_cast<std::uint32_t>(target.width)) << 32) | static_cast<std::uint32_t>(target.height));
    std::shared_ptr<PassTarget>* const cache = target.is_default ? &m_default_target : framebuffer ? &framebuffer->target : nullptr;
    std::shared_ptr<PassTarget> made = cache ? *cache : nullptr;
    if (!made || made->stamp != stamp) {
        if (made && made.get() == m_pass)
            end_pass();
        made = std::make_shared<PassTarget>();
        made->gpu = m_gpu;
        made->stamp = stamp;
        made->pass = render_pass_for(target);
        made->width = target.width;
        made->height = target.height;
        made->samples = target.samples;
        if (!made->pass)
            return false;
        std::vector<VkImageView> views;
        for (std::size_t i = 0; i < target.color.size(); ++i) {
            TargetImage const& color = target.color[i];
            if (!color.image || !target.draws[i])
                continue;
            ViewKey key;
            key.base_level = color.level;
            key.base_layer = color.layer;
            views.push_back(color.image->view(key));
            made->images.push_back(color.image);
            made->color_count = static_cast<std::uint32_t>(i) + 1;
        }
        if (target.depth_stencil.image) {
            ViewKey key;
            key.base_level = target.depth_stencil.level;
            key.base_layer = target.depth_stencil.layer;
            key.aspect = target.depth_stencil.image->shape.aspect;
            views.push_back(target.depth_stencil.image->view(key));
            made->images.push_back(target.depth_stencil.image);
            made->has_depth_stencil = true;
        }
        if (std::find(views.begin(), views.end(), VkImageView { 0 }) != views.end()) {
            fail("a view of a picture was refused");
            return false;
        }
        VkFramebufferCreateInfo const info { st::framebuffer_create_info, nullptr, 0, made->pass, static_cast<std::uint32_t>(views.size()),
            views.data(), static_cast<std::uint32_t>(target.width), static_cast<std::uint32_t>(target.height), 1 };
        if (VkResult const r = m_gpu->vk().create_framebuffer(m_gpu->device(), &info, nullptr, &made->framebuffer); r != success) {
            m_gpu->note(r);
            made->framebuffer = 0;
            fail("no framebuffer");
            return false;
        }
        if (cache)
            *cache = made;
    }
    if (m_pass == made.get())
        return true;
    end_pass();
    for (std::shared_ptr<GpuImage> const& image : made->images) {
        prepare(*image);
        keep(image);
    }
    VkRenderPassBeginInfo const begin { st::render_pass_begin_info, nullptr, made->pass, made->framebuffer,
        { { 0, 0 }, { static_cast<std::uint32_t>(made->width), static_cast<std::uint32_t>(made->height) } }, 0, nullptr };
    m_gpu->vk().cmd_begin_render_pass(commands(), &begin, subpass_contents_inline);
    m_pass = made.get();
    m_in_pass = InPass {};
    keep_other(made);
    query_pass_begin();
    return !lost();
}

// --- The drawing buffer ---------------------------------------------------------------

bool Context::make_drawing_buffer(int width, int height)
{
    end_pass();
    m_default_target.reset();
    m_color.reset();
    m_multisample.reset();
    m_depth_stencil.reset();
    m_asked_width = width;
    m_asked_height = height;
    m_buffer_width = std::clamp(width, 1, m_limits.max_renderbuffer_size);
    m_buffer_height = std::clamp(height, 1, m_limits.max_renderbuffer_size);
    // A canvas too large for the context's memory gets a smaller buffer,
    // as the specification allows.
    while (static_cast<std::uint64_t>(m_buffer_width) * static_cast<std::uint64_t>(m_buffer_height) > 4096ull * 4096ull) {
        m_buffer_width = std::max(1, m_buffer_width / 2);
        m_buffer_height = std::max(1, m_buffer_height / 2);
    }
    ImageShape shape;
    shape.width = static_cast<std::uint32_t>(m_buffer_width);
    shape.height = static_cast<std::uint32_t>(m_buffer_height);
    shape.usage = image_usage_color_attachment | image_usage_transfer_src | image_usage_transfer_dst | image_usage_sampled;
    m_color = make_image(shape);
    if (!m_color)
        return false;
    VkFlags const samples = m_attributes.antialias ? sample_bits(m_limits.max_samples) : sample_count_1;
    if (m_attributes.antialias) {
        shape.samples = samples;
        shape.usage = image_usage_color_attachment | image_usage_transfer_src | image_usage_transfer_dst;
        m_multisample = make_image(shape);
        if (!m_multisample)
            return false;
    }
    if (m_attributes.depth || m_attributes.stencil) {
        shape.format = m_depth24_stencil8;
        shape.samples = samples;
        shape.aspect = aspects_of(m_depth24_stencil8);
        shape.usage = image_usage_depth_stencil_attachment | image_usage_transfer_src | image_usage_transfer_dst;
        m_depth_stencil = make_image(shape);
        if (!m_depth_stencil)
            return false;
    }
    // As the specification has a new drawing buffer: transparent black
    // (opaque where there is no alpha), the farthest depth, stencil zero.
    Target target;
    default_target(target);
    target.draws[0] = true;
    Clearing clearing;
    clearing.color = true;
    clearing.depth = true;
    clearing.stencil = true;
    clearing.masked = false;
    clear_attachments(target, nullptr, clearing);
    if (m_multisample) {
        m_resolve_stale = true;
        resolve_drawing_buffer();
    }
    return !lost();
}

void Context::resize(int width, int height)
{
    // Set to the size it has, the buffer and what is in it stay.
    if (m_color && width == m_asked_width && height == m_asked_height)
        return;
    submit();
    if (!make_drawing_buffer(width, height)) {
        fail("no memory for the drawing buffer");
        return;
    }
    ++m_changed;
    m_drawn_since_presented = false;
}

void Context::resolve_drawing_buffer()
{
    if (!m_multisample || !m_resolve_stale || !m_color)
        return;
    m_resolve_stale = false;
    end_pass();
    prepare(*m_multisample);
    prepare(*m_color);
    keep(m_multisample);
    keep(m_color);
    VkImageResolve const region { { aspect_color, 0, 0, 1 }, { 0, 0, 0 }, { aspect_color, 0, 0, 1 }, { 0, 0, 0 },
        { static_cast<std::uint32_t>(m_buffer_width), static_cast<std::uint32_t>(m_buffer_height), 1 } };
    m_gpu->vk().cmd_resolve_image(commands(), m_multisample->image, layout_general, m_color->image, layout_general, 1, &region);
    barrier();
}

void Context::drawing_buffer_changed()
{
    ++m_changed;
    m_drawn_since_presented = true;
    if (m_multisample)
        m_resolve_stale = true;
}

void Context::presented()
{
    if (m_attributes.preserve_drawing_buffer || !m_drawn_since_presented || lost())
        return;
    Target target;
    default_target(target);
    target.draws[0] = true;
    Clearing clearing;
    clearing.color = true;
    clearing.depth = true;
    clearing.stencil = true;
    clearing.masked = false;
    // The pixels changed, so whoever reads them reads the cleared ones;
    // but nothing was drawn, so there is no new picture to show.
    clear_attachments(target, nullptr, clearing);
    if (m_multisample)
        m_resolve_stale = true;
    m_drawn_since_presented = false;
}

// --- Clearing -------------------------------------------------------------------------

VkPipeline Context::fill_pipeline(VkRenderPass pass, bool color, std::uint32_t color_mask, bool stencil, int samples)
{
    std::vector<std::uint32_t> const key { static_cast<std::uint32_t>(pass), static_cast<std::uint32_t>(pass >> 32), color ? 1u : 0u, color_mask,
        stencil ? 1u : 0u, static_cast<std::uint32_t>(samples) };
    auto const found = m_fill_pipelines.find(key);
    if (found != m_fill_pipelines.end())
        return found->second;
    VkPipelineShaderStageCreateInfo const stages[2] = {
        { st::pipeline_shader_stage_create_info, nullptr, 0, shader_stage_vertex, m_quad_vertex, "main", nullptr },
        { st::pipeline_shader_stage_create_info, nullptr, 0, shader_stage_fragment, color ? m_fill_fragment : m_empty_fragment, "main", nullptr },
    };
    VkPipelineVertexInputStateCreateInfo const input { st::pipeline_vertex_input_state_create_info, nullptr, 0, 0, nullptr, 0, nullptr };
    VkPipelineInputAssemblyStateCreateInfo const assembly { st::pipeline_input_assembly_state_create_info, nullptr, 0, topology_triangle_strip, 0 };
    VkPipelineViewportStateCreateInfo const viewport { st::pipeline_viewport_state_create_info, nullptr, 0, 1, nullptr, 1, nullptr };
    VkPipelineRasterizationStateCreateInfo const raster { st::pipeline_rasterization_state_create_info, nullptr, 0, 0, 0, polygon_fill, cull_none,
        front_face_counter_clockwise, 0, 0, 0, 0, 1 };
    VkPipelineMultisampleStateCreateInfo const multisample { st::pipeline_multisample_state_create_info, nullptr, 0, sample_bits(samples), 0, 0,
        nullptr, 0, 0 };
    VkStencilOpState const replace { stencil_replace, stencil_replace, stencil_replace, compare_always, 0xff, 0xff, 0 };
    VkPipelineDepthStencilStateCreateInfo const depth_stencil { st::pipeline_depth_stencil_state_create_info, nullptr, 0, 0, 0, compare_always, 0,
        stencil ? 1u : 0u, replace, replace, 0, 1 };
    VkPipelineColorBlendAttachmentState const attachment { 0, blend_one, blend_zero, blend_op_add, blend_one, blend_zero, blend_op_add, color_mask };
    VkPipelineColorBlendStateCreateInfo const blending { st::pipeline_color_blend_state_create_info, nullptr, 0, 0, 0, color ? 1u : 0u, &attachment,
        { 0, 0, 0, 0 } };
    std::int32_t const dynamic_states[4] = { dynamic_viewport, dynamic_scissor, dynamic_stencil_write_mask, dynamic_stencil_reference };
    VkPipelineDynamicStateCreateInfo const dynamic { st::pipeline_dynamic_state_create_info, nullptr, 0, 4, dynamic_states };
    VkGraphicsPipelineCreateInfo const info { st::graphics_pipeline_create_info, nullptr, 0, 2, stages, &input, &assembly, nullptr, &viewport, &raster,
        &multisample, &depth_stencil, &blending, &dynamic, m_fill_layout, pass, 0, 0, -1 };
    VkPipeline pipeline = 0;
    if (VkResult const r = m_gpu->vk().create_graphics_pipelines(m_gpu->device(), 0, 1, &info, nullptr, &pipeline); r != success) {
        m_gpu->note(r);
        fail("a clearing pipeline was refused");
        return 0;
    }
    m_fill_pipelines.emplace(key, pipeline);
    return pipeline;
}

void Context::clear_attachments(Target const& target, Framebuffer* framebuffer, Clearing const& clearing)
{
    DrawingFunctions const& f = m_gpu->vk();
    // Where the clear lands: the whole buffer, or the scissor's part of it.
    std::int64_t left = 0;
    std::int64_t bottom = 0;
    std::int64_t right = target.width;
    std::int64_t top = target.height;
    if (clearing.masked && m_state.scissor_test) {
        left = std::max<std::int64_t>(left, m_state.scissor[0]);
        bottom = std::max<std::int64_t>(bottom, m_state.scissor[1]);
        right = std::min<std::int64_t>(right, static_cast<std::int64_t>(m_state.scissor[0]) + m_state.scissor[2]);
        top = std::min<std::int64_t>(top, static_cast<std::int64_t>(m_state.scissor[1]) + m_state.scissor[3]);
    }
    if (right <= left || top <= bottom)
        return;
    VkRect2D const area { { static_cast<std::int32_t>(left), static_cast<std::int32_t>(bottom) },
        { static_cast<std::uint32_t>(right - left), static_cast<std::uint32_t>(top - bottom) } };
    VkClearRect const rect { area, 0, 1 };

    std::uint32_t color_mask = 0;
    for (std::uint32_t i = 0; i < 4; ++i) {
        if (!clearing.masked || m_state.color_mask[i])
            color_mask |= 1u << i;
    }
    std::uint32_t const stencil_mask = clearing.masked ? (m_state.stencil_front.write_mask & 0xffu) : 0xffu;
    bool const depth = clearing.depth && target.has_depth && target.depth_stencil.image && (!clearing.masked || m_state.depth_mask);
    bool const stencil = clearing.stencil && target.has_stencil && target.depth_stencil.image && stencil_mask != 0;

    // What the device clears outright, in the framebuffer's own pass.
    std::vector<VkClearAttachment> direct;
    std::vector<std::size_t> by_quad;
    if (clearing.color && color_mask != 0) {
        for (std::size_t i = 0; i < target.color.size(); ++i) {
            TargetImage const& color = target.color[i];
            if (!color.image || !target.draws[i] || (clearing.only_color >= 0 && static_cast<std::size_t>(clearing.only_color) != i))
                continue;
            FormatInfo const& info = *color.format;
            // Channels the format does not have are not held back by the mask.
            std::uint32_t wanted = 0;
            for (std::uint32_t c = 0; c < 4; ++c) {
                if (info.bits[c] != 0)
                    wanted |= 1u << c;
            }
            if ((color_mask & wanted) == 0)
                continue;
            if ((color_mask & wanted) != wanted) {
                by_quad.push_back(i);
                continue;
            }
            VkClearAttachment one {};
            one.aspectMask = aspect_color;
            one.colorAttachment = static_cast<std::uint32_t>(i);
            if (clearing.kind == 0) {
                for (int c = 0; c < 4; ++c)
                    std::memcpy(&one.clearValue.color[c], &clearing.color_bits[c], 4);
                // A format without alpha is kept with an alpha of one.
                if (info.bits[3] == 0)
                    one.clearValue.color[3] = 1;
            } else {
                std::memcpy(one.clearValue.color, clearing.color_bits, 16);
                if (info.bits[3] == 0) {
                    std::uint32_t const whole = 1;
                    std::memcpy(&one.clearValue.color[3], &whole, 4);
                }
            }
            direct.push_back(one);
        }
    }
    bool const stencil_direct = stencil && stencil_mask == 0xffu;
    if (depth || stencil_direct) {
        VkClearAttachment one {};
        one.aspectMask = (depth ? aspect_depth : 0u) | (stencil_direct ? aspect_stencil : 0u);
        one.clearValue.depthStencil.depth = clearing.depth_value;
        one.clearValue.depthStencil.stencil = static_cast<std::uint32_t>(clearing.stencil_value) & 0xffu;
        direct.push_back(one);
    }
    if (!direct.empty()) {
        if (!begin_pass(target, framebuffer))
            return;
        f.cmd_clear_attachments(commands(), static_cast<std::uint32_t>(direct.size()), direct.data(), 1, &rect);
    }

    // What a mask holds back in part is drawn: a rectangle over the area,
    // through a pipeline that writes only what the mask lets through.
    auto const quad = [&](Target const& only, VkPipeline pipeline, QuadConstants const& constants) {
        if (!pipeline || !begin_pass(only, nullptr))
            return;
        VkViewport const view { 0, 0, static_cast<float>(only.width), static_cast<float>(only.height), 0, 1 };
        f.cmd_bind_pipeline(commands(), bind_point_graphics, pipeline);
        f.cmd_set_viewport(commands(), 0, 1, &view);
        f.cmd_set_scissor(commands(), 0, 1, &area);
        f.cmd_set_stencil_write_mask(commands(), stencil_face_front | stencil_face_back, stencil_mask);
        f.cmd_set_stencil_reference(commands(), stencil_face_front | stencil_face_back, static_cast<std::uint32_t>(clearing.stencil_value) & 0xffu);
        f.cmd_push_constants(commands(), m_fill_layout, shader_stage_vertex | shader_stage_fragment, 0, sizeof constants, &constants);
        f.cmd_draw(commands(), 4, 1, 0, 0);
        end_pass();
    };
    for (std::size_t const i : by_quad) {
        if (clearing.kind != 0)
            continue; // an integer buffer under a partial mask is left as it is
        Target only;
        only.color[0] = target.color[i];
        only.draws[0] = true;
        only.width = target.width;
        only.height = target.height;
        only.samples = target.samples;
        QuadConstants constants {};
        constants.dest[0] = constants.dest[1] = -1;
        constants.dest[2] = constants.dest[3] = 1;
        std::memcpy(constants.color, clearing.color_bits, 16);
        quad(only, fill_pipeline(render_pass_for(only), true, color_mask, false, target.samples), constants);
    }
    if (stencil && !stencil_direct) {
        Target only;
        only.depth_stencil = target.depth_stencil;
        only.has_stencil = true;
        only.width = target.width;
        only.height = target.height;
        only.samples = target.samples;
        QuadConstants constants {};
        constants.dest[0] = constants.dest[1] = -1;
        constants.dest[2] = constants.dest[3] = 1;
        quad(only, fill_pipeline(render_pass_for(only), false, 0, true, target.samples), constants);
    }
    if (target.is_default)
        drawing_buffer_changed();
}

void Context::clear(std::uint32_t mask)
{
    if ((mask & ~(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT)) != 0)
        return error(GL_INVALID_VALUE, "clear: not a buffer bit");
    Target target;
    if (!resolve_target(false, target, "clear"))
        return;
    if (mask & GL_COLOR_BUFFER_BIT) {
        for (std::size_t i = 0; i < target.color.size(); ++i) {
            if (target.color[i].image && target.draws[i] && target.color[i].format->is_integer())
                return error(GL_INVALID_OPERATION, "clear: an integer buffer is cleared with clearBuffer");
        }
    }
    if (m_state.rasterizer_discard)
        return;
    Clearing clearing;
    clearing.color = (mask & GL_COLOR_BUFFER_BIT) != 0;
    std::memcpy(clearing.color_bits, m_state.clear_color, 16);
    clearing.depth = (mask & GL_DEPTH_BUFFER_BIT) != 0;
    clearing.depth_value = m_state.clear_depth;
    clearing.stencil = (mask & GL_STENCIL_BUFFER_BIT) != 0;
    clearing.stencil_value = m_state.clear_stencil;
    clear_attachments(target, m_draw_framebuffer.get(), clearing);
}

void Context::clear_buffer(GLenum buffer, int draw_buffer, int kind, std::span<std::uint32_t const> values)
{
    char const* const names[3] = { "clearBufferfv", "clearBufferiv", "clearBufferuiv" };
    char const* const function = names[kind];
    auto const refuse = [&](GLenum code, char const* why) { error(code, std::string(function) + ": " + why); };
    bool const color = buffer == GL_COLOR;
    bool const depth = buffer == GL_DEPTH && kind == 0;
    bool const stencil = buffer == GL_STENCIL && kind == 1;
    if (!color && !depth && !stencil)
        return refuse(GL_INVALID_ENUM, "not a buffer this call clears");
    if (values.size() < (color ? 4u : 1u))
        return refuse(GL_INVALID_VALUE, "too few values");
    if (draw_buffer < 0 || (color ? draw_buffer >= m_limits.max_draw_buffers : draw_buffer != 0))
        return refuse(GL_INVALID_VALUE, "no such draw buffer");
    Target target;
    if (!resolve_target(false, target, function))
        return;
    Clearing clearing;
    if (color) {
        TargetImage const& into = target.color[static_cast<std::size_t>(draw_buffer)];
        if (!into.image || !target.draws[static_cast<std::size_t>(draw_buffer)])
            return;
        int const has = into.format->numeric == Numeric::Int ? 1 : into.format->numeric == Numeric::UInt ? 2 : 0;
        if (has != kind)
            return refuse(GL_INVALID_OPERATION, "the buffer's kind of number is not the call's");
        clearing.color = true;
        clearing.only_color = draw_buffer;
        clearing.kind = kind;
        std::memcpy(clearing.color_bits, values.data(), 16);
    } else if (depth) {
        float value = 0;
        std::memcpy(&value, values.data(), 4);
        clearing.depth = true;
        clearing.depth_value = std::isnan(value) ? 0 : std::clamp(value, 0.0f, 1.0f);
    } else {
        clearing.stencil = true;
        clearing.stencil_value = static_cast<std::int32_t>(values[0]);
    }
    if (m_state.rasterizer_discard)
        return;
    clear_attachments(target, m_draw_framebuffer.get(), clearing);
}

void Context::clear_buffer_depth_stencil(GLenum buffer, int draw_buffer, float depth, int stencil)
{
    if (buffer != GL_DEPTH_STENCIL)
        return error(GL_INVALID_ENUM, "clearBufferfi: not DEPTH_STENCIL");
    if (draw_buffer != 0)
        return error(GL_INVALID_VALUE, "clearBufferfi: no such draw buffer");
    Target target;
    if (!resolve_target(false, target, "clearBufferfi"))
        return;
    if (m_state.rasterizer_discard)
        return;
    Clearing clearing;
    clearing.depth = true;
    clearing.depth_value = std::isnan(depth) ? 0 : std::clamp(depth, 0.0f, 1.0f);
    clearing.stencil = true;
    clearing.stencil_value = stencil;
    clear_attachments(target, m_draw_framebuffer.get(), clearing);
}

// --- Draw and read buffers ------------------------------------------------------------

void Context::draw_buffers(std::span<GLenum const> buffers)
{
    if (!m_draw_framebuffer) {
        if (buffers.size() != 1)
            return error(GL_INVALID_OPERATION, "drawBuffers: the drawing buffer has one buffer");
        if (buffers[0] != GL_BACK && buffers[0] != GL_NONE)
            return error(GL_INVALID_OPERATION, "drawBuffers: the drawing buffer is drawn as BACK or NONE");
        m_default_draw_buffer = buffers[0];
        return;
    }
    if (buffers.size() > static_cast<std::size_t>(m_limits.max_draw_buffers))
        return error(GL_INVALID_VALUE, "drawBuffers: more buffers than MAX_DRAW_BUFFERS");
    for (std::size_t i = 0; i < buffers.size(); ++i) {
        GLenum const buffer = buffers[i];
        if (buffer == GL_NONE)
            continue;
        if (buffer == GL_BACK)
            return error(GL_INVALID_OPERATION, "drawBuffers: BACK is the drawing buffer's");
        if (buffer < GL_COLOR_ATTACHMENT0 || buffer > GL_COLOR_ATTACHMENT15)
            return error(GL_INVALID_ENUM, "drawBuffers: not a color attachment");
        if (buffer != GL_COLOR_ATTACHMENT0 + i)
            return error(GL_INVALID_OPERATION, "drawBuffers: buffer i is COLOR_ATTACHMENTi or NONE");
    }
    for (std::size_t i = 0; i < m_draw_framebuffer->draw_buffers.size(); ++i)
        m_draw_framebuffer->draw_buffers[i] = i < buffers.size() ? buffers[i] : GL_NONE;
}

void Context::read_buffer(GLenum source)
{
    if (!m_read_framebuffer) {
        if (source != GL_BACK && source != GL_NONE) {
            bool const attachment = source >= GL_COLOR_ATTACHMENT0 && source <= GL_COLOR_ATTACHMENT15;
            return error(attachment ? GL_INVALID_OPERATION : GL_INVALID_ENUM, "readBuffer: the drawing buffer is read as BACK or NONE");
        }
        m_default_read_buffer = source;
        return;
    }
    if (source == GL_BACK)
        return error(GL_INVALID_OPERATION, "readBuffer: BACK is the drawing buffer's");
    if (source != GL_NONE && (source < GL_COLOR_ATTACHMENT0 || source > GL_COLOR_ATTACHMENT15))
        return error(GL_INVALID_ENUM, "readBuffer: not a color attachment");
    if (source != GL_NONE && source >= GL_COLOR_ATTACHMENT0 + static_cast<GLenum>(m_limits.max_color_attachments))
        return error(GL_INVALID_OPERATION, "readBuffer: past MAX_COLOR_ATTACHMENTS");
    m_read_framebuffer->read_buffer = source;
}

bool Context::feedback_loop(Texture const& texture) const
{
    Framebuffer const* const framebuffer = m_draw_framebuffer.get();
    if (!framebuffer)
        return false;
    // Whatever drawBuffers says: an attached texture is one a draw may write.
    for (std::size_t i = 0; i < framebuffer->color.size(); ++i) {
        if (framebuffer->color[i].texture.get() == &texture)
            return true;
    }
    return framebuffer->depth.texture.get() == &texture || framebuffer->stencil.texture.get() == &texture
        || framebuffer->depth_stencil.texture.get() == &texture;
}

bool Context::feedback_source_is(Texture const& texture, int face, int level) const
{
    Framebuffer const* const framebuffer = m_read_framebuffer.get();
    if (!framebuffer || framebuffer->read_buffer == GL_NONE)
        return false;
    Attachment const& read = framebuffer->color[framebuffer->read_buffer - GL_COLOR_ATTACHMENT0];
    return read.texture.get() == &texture && read.face == face && read.level == level;
}

// --- Reading --------------------------------------------------------------------------

bool Context::read_source(TargetImage& out, int& width, int& height, char const* function)
{
    Framebuffer* const framebuffer = m_read_framebuffer.get();
    if (!framebuffer) {
        if (m_default_read_buffer == GL_NONE) {
            error(GL_INVALID_OPERATION, std::string(function) + ": the read buffer is NONE");
            return false;
        }
        resolve_drawing_buffer();
        out.image = m_color;
        out.level = 0;
        out.layer = 0;
        out.format = sized_format(m_attributes.alpha ? GL_RGBA8 : GL_RGB8);
        width = m_buffer_width;
        height = m_buffer_height;
        return out.image != nullptr;
    }
    if (status_of(*framebuffer) != GL_FRAMEBUFFER_COMPLETE) {
        error(GL_INVALID_FRAMEBUFFER_OPERATION, std::string(function) + ": the framebuffer is not complete");
        return false;
    }
    if (framebuffer->read_buffer == GL_NONE) {
        error(GL_INVALID_OPERATION, std::string(function) + ": the read buffer is NONE");
        return false;
    }
    Attachment const& read = framebuffer->color[framebuffer->read_buffer - GL_COLOR_ATTACHMENT0];
    FormatInfo const* format = nullptr;
    int samples = 0;
    if (read.empty() || !attachment_info(read, format, width, height, samples)) {
        error(GL_INVALID_OPERATION, std::string(function) + ": the read buffer has nothing attached");
        return false;
    }
    if (samples > 0) {
        error(GL_INVALID_OPERATION, std::string(function) + ": the read buffer is multisampled");
        return false;
    }
    return attachment_image(read, out);
}

namespace {

// Whether pixels of a buffer may be read as a format and type.
bool readable_as(FormatInfo const& from, GLenum format, GLenum type, bool webgl2, bool float_reads)
{
    switch (from.numeric) {
    case Numeric::Int:
        return format == GL_RGBA_INTEGER && type == GL_INT;
    case Numeric::UInt:
        return format == GL_RGBA_INTEGER && (type == GL_UNSIGNED_INT || (type == GL_UNSIGNED_INT_2_10_10_10_REV && from.internal == GL_RGB10_A2UI));
    case Numeric::Float:
        return format == GL_RGBA && (type == GL_FLOAT || type == (webgl2 ? GL_HALF_FLOAT : GL_HALF_FLOAT_OES)) && float_reads;
    default:
        break;
    }
    if (format != GL_RGBA)
        return false;
    if (type == GL_UNSIGNED_BYTE)
        return true;
    if (type == GL_UNSIGNED_INT_2_10_10_10_REV)
        return from.internal == GL_RGB10_A2;
    // A float texture drawn into in WebGL 1 reads as floats.
    return type == GL_FLOAT && float_reads && from.bits[0] > 8;
}

}

void Context::read_pixels(int x, int y, int width, int height, GLenum format, GLenum type, std::uint8_t* out, std::size_t out_size)
{
    auto const refuse = [&](GLenum code, char const* why) { error(code, std::string("readPixels: ") + why); };
    if (m_pack_buffer)
        return refuse(GL_INVALID_OPERATION, "a buffer is bound to PIXEL_PACK_BUFFER");
    // A framebuffer that is not complete is said before anything else of
    // the call is looked at.
    if (m_read_framebuffer && status_of(*m_read_framebuffer) != GL_FRAMEBUFFER_COMPLETE)
        return refuse(GL_INVALID_FRAMEBUFFER_OPERATION, "the framebuffer is not complete");
    bool const float_extensions = enabled(Extension::OesTextureFloat) || enabled(Extension::OesTextureHalfFloat)
        || enabled(Extension::WebglColorBufferFloat) || enabled(Extension::ExtColorBufferHalfFloat);
    bool const known_format = format == GL_ALPHA || format == GL_RGB || format == GL_RGBA
        || (webgl2() && (format == GL_RED || format == GL_RG || format == GL_RED_INTEGER || format == GL_RG_INTEGER || format == GL_RGB_INTEGER
                            || format == GL_RGBA_INTEGER));
    if (!known_format)
        return refuse(GL_INVALID_ENUM, "not a format pixels are read as");
    if (!is_pixel_type(type) || type == GL_UNSIGNED_INT_24_8 || type == GL_FLOAT_32_UNSIGNED_INT_24_8_REV
        || (!webgl2() && type != GL_UNSIGNED_BYTE && type != GL_UNSIGNED_SHORT_5_6_5 && type != GL_UNSIGNED_SHORT_4_4_4_4
            && type != GL_UNSIGNED_SHORT_5_5_5_1 && !((type == GL_FLOAT || type == GL_HALF_FLOAT_OES) && float_extensions)))
        return refuse(GL_INVALID_ENUM, "not a type pixels are read as");
    TargetImage source;
    int source_width = 0;
    int source_height = 0;
    if (!read_source(source, source_width, source_height, "readPixels"))
        return;
    bool const float_reads = webgl2() ? (enabled(Extension::ExtColorBufferFloat) || enabled(Extension::ExtColorBufferHalfFloat)) : true;
    if (!readable_as(*source.format, format, type, webgl2(), float_reads))
        return refuse(GL_INVALID_OPERATION, "the buffer's pixels are not read as that format and type");
    if (width < 0 || height < 0)
        return refuse(GL_INVALID_VALUE, "a negative size");
    ClientLayout layout;
    if (!pack_layout(m_store, format, type, width, height, layout))
        return refuse(GL_INVALID_OPERATION, "the pixels are more than can be counted");
    if (m_store.pack_row_length > 0 && m_store.pack_row_length < width)
        return refuse(GL_INVALID_OPERATION, "PACK_ROW_LENGTH is shorter than a row");
    if (layout.needed > out_size)
        return refuse(GL_INVALID_OPERATION, "the array is too small for the pixels");
    // The part inside the buffer is read; the rest of the array is left alone.
    int const left = std::max(x, 0);
    int const bottom = std::max(y, 0);
    int const right = static_cast<int>(std::min<std::int64_t>(static_cast<std::int64_t>(x) + width, source_width));
    int const top = static_cast<int>(std::min<std::int64_t>(static_cast<std::int64_t>(y) + height, source_height));
    if (right <= left || top <= bottom)
        return;
    std::vector<std::uint8_t> const texels = download(*source.image, source.level, source.layer, left, bottom, right - left, top - bottom,
        aspect_color);
    if (texels.empty())
        return;
    std::uint8_t* const first = out + layout.first + layout.row_stride * static_cast<std::size_t>(bottom - y)
        + layout.pixel * static_cast<std::size_t>(left - x);
    pack_pixels(source.image->shape.format, source.format->numeric, source.format->bits[3] == 0, texels.data(), right - left, top - bottom, format,
        type, layout.row_stride, first);
}

void Context::read_pixels_to_buffer(int x, int y, int width, int height, GLenum format, GLenum type, std::int64_t offset)
{
    if (!m_pack_buffer)
        return error(GL_INVALID_OPERATION, "readPixels: no buffer is bound to PIXEL_PACK_BUFFER");
    if (offset < 0)
        return error(GL_INVALID_VALUE, "readPixels: a negative offset");
    Buffer& buffer = *m_pack_buffer;
    if (bound_for_feedback(buffer) && m_feedback->active)
        return error(GL_INVALID_OPERATION, "readPixels: transform feedback is writing the buffer");
    read_back(buffer);
    auto const start = static_cast<std::uint64_t>(offset);
    if (start > buffer.data.size())
        return error(GL_INVALID_OPERATION, "readPixels: the offset is past the buffer's end");
    std::shared_ptr<Buffer> const held = std::exchange(m_pack_buffer, nullptr);
    std::size_t const before = m_errors.size();
    read_pixels(x, y, width, height, format, type, buffer.data.data() + start, buffer.data.size() - static_cast<std::size_t>(start));
    m_pack_buffer = held;
    if (m_errors.size() == before)
        buffer_changed(buffer, static_cast<std::size_t>(start), buffer.data.size());
}

// --- Blits and the rest ---------------------------------------------------------------

void Context::blit_framebuffer(int sx0, int sy0, int sx1, int sy1, int dx0, int dy0, int dx1, int dy1, std::uint32_t mask, GLenum filter)
{
    auto const refuse = [&](GLenum code, char const* why) { error(code, std::string("blitFramebuffer: ") + why); };
    if ((mask & ~(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT)) != 0)
        return refuse(GL_INVALID_VALUE, "not a buffer bit");
    if (filter != GL_NEAREST && filter != GL_LINEAR)
        return refuse(GL_INVALID_ENUM, "not a filter");
    if ((mask & (GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT)) != 0 && filter != GL_NEAREST)
        return refuse(GL_INVALID_OPERATION, "depth and stencil are copied with NEAREST");
    Target from;
    Target to;
    if (!resolve_framebuffer(m_read_framebuffer.get(), from) || !resolve_framebuffer(m_draw_framebuffer.get(), to))
        return refuse(GL_INVALID_FRAMEBUFFER_OPERATION, "a framebuffer is not complete");
    if (m_read_framebuffer == m_draw_framebuffer)
        return refuse(GL_INVALID_OPERATION, "the read and draw framebuffers are the same");
    if (to.samples > 1)
        return refuse(GL_INVALID_OPERATION, "the draw framebuffer is multisampled");
    auto const span_of = [](int a, int b) { return static_cast<std::int64_t>(b) - a; };
    if (std::abs(span_of(sx0, sx1)) > 0x7fffffff || std::abs(span_of(sy0, sy1)) > 0x7fffffff || std::abs(span_of(dx0, dx1)) > 0x7fffffff
        || std::abs(span_of(dy0, dy1)) > 0x7fffffff)
        return refuse(GL_INVALID_VALUE, "a rectangle is wider than can be counted");
    bool const same_size = span_of(sx0, sx1) == span_of(dx0, dx1) && span_of(sy0, sy1) == span_of(dy0, dy1);
    if (from.samples > 1 && !same_size)
        return refuse(GL_INVALID_OPERATION, "a multisampled buffer is copied at its own size");

    // The read color: the read buffer's attachment.
    TargetImage read_color;
    if (mask & GL_COLOR_BUFFER_BIT) {
        if (from.is_default) {
            read_color = from.color[0];
        } else if (m_read_framebuffer->read_buffer != GL_NONE) {
            read_color = from.color[m_read_framebuffer->read_buffer - GL_COLOR_ATTACHMENT0];
        }
        if (!read_color.image) {
            mask &= ~GL_COLOR_BUFFER_BIT;
        } else {
            for (std::size_t i = 0; i < to.color.size(); ++i) {
                if (!to.color[i].image || !to.draws[i])
                    continue;
                FormatInfo const& a = *read_color.format;
                FormatInfo const& b = *to.color[i].format;
                bool const alike = a.is_integer() ? a.numeric == b.numeric : !b.is_integer();
                if (!alike)
                    return refuse(GL_INVALID_OPERATION, "the buffers hold different kinds of number");
                if (a.is_integer() && filter == GL_LINEAR)
                    return refuse(GL_INVALID_OPERATION, "integers are copied with NEAREST");
                if (from.samples > 1 && a.internal != b.internal && read_color.image->shape.format != to.color[i].image->shape.format)
                    return refuse(GL_INVALID_OPERATION, "a multisampled buffer is copied into its own format");
            }
        }
    }
    if (mask & (GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT)) {
        bool const both = from.depth_stencil.image && to.depth_stencil.image;
        if (both && from.depth_stencil.image->shape.format != to.depth_stencil.image->shape.format)
            return refuse(GL_INVALID_OPERATION, "the depth and stencil formats differ");
        if (!both || (!(mask & GL_DEPTH_BUFFER_BIT) || !from.has_depth || !to.has_depth))
            mask &= ~GL_DEPTH_BUFFER_BIT;
        if (!both || !from.has_stencil || !to.has_stencil)
            mask &= ~GL_STENCIL_BUFFER_BIT;
    }
    if (mask == 0 || m_state.rasterizer_discard)
        return;

    // The rectangles, cut to both buffers (and the scissor): each cut of
    // one side cuts the same share off the other.
    struct Axis {
        double s0, s1, d0, d1;
    };
    auto const cut = [&](Axis axis, int source_size, int dest_size, int scissor_at, int scissor_size, Axis& out) -> bool {
        bool const flip = (axis.s1 < axis.s0) != (axis.d1 < axis.d0);
        double s_low = std::min(axis.s0, axis.s1);
        double s_high = std::max(axis.s0, axis.s1);
        double d_low = std::min(axis.d0, axis.d1);
        double d_high = std::max(axis.d0, axis.d1);
        if (s_high <= s_low || d_high <= d_low)
            return false;
        double const scale = (s_high - s_low) / (d_high - d_low);
        double d_min = 0;
        double d_max = dest_size;
        if (m_state.scissor_test) {
            d_min = std::max<double>(d_min, scissor_at);
            d_max = std::min<double>(d_max, static_cast<double>(scissor_at) + scissor_size);
        }
        auto const to_source = [&](double d) { return flip ? s_high - (d - d_low) * scale : s_low + (d - d_low) * scale; };
        double nd_low = std::max(d_low, d_min);
        double nd_high = std::min(d_high, d_max);
        if (nd_high <= nd_low)
            return false;
        double ns_a = to_source(nd_low);
        double ns_b = to_source(nd_high);
        // Then the source's own edges, carried back to the destination.
        auto const to_dest = [&](double s) { return flip ? d_low + (s_high - s) / scale : d_low + (s - s_low) / scale; };
        double const s_min = std::max(std::min(ns_a, ns_b), 0.0);
        double const s_max = std::min(std::max(ns_a, ns_b), static_cast<double>(source_size));
        if (s_max <= s_min)
            return false;
        double const da = to_dest(s_min);
        double const db = to_dest(s_max);
        nd_low = std::max(nd_low, std::round(std::min(da, db)));
        nd_high = std::min(nd_high, std::round(std::max(da, db)));
        if (nd_high <= nd_low)
            return false;
        ns_a = flip ? s_max : s_min;
        ns_b = flip ? s_min : s_max;
        out = { std::round(ns_a), std::round(ns_b), nd_low, nd_high };
        return std::round(ns_a) != std::round(ns_b);
    };
    Axis horizontal {};
    Axis vertical {};
    int const source_width = from.width;
    int const source_height = from.height;
    if (!cut({ static_cast<double>(sx0), static_cast<double>(sx1), static_cast<double>(dx0), static_cast<double>(dx1) }, source_width, to.width,
            m_state.scissor[0], m_state.scissor[2], horizontal)
        || !cut({ static_cast<double>(sy0), static_cast<double>(sy1), static_cast<double>(dy0), static_cast<double>(dy1) }, source_height,
            to.height, m_state.scissor[1], m_state.scissor[3], vertical))
        return;
    DrawingFunctions const& f = m_gpu->vk();
    end_pass();
    auto const copy = [&](TargetImage const& source, TargetImage const& dest, VkFlags aspect, bool linear) {
        prepare(*source.image);
        prepare(*dest.image);
        end_pass();
        keep(source.image);
        keep(dest.image);
        bool const source_volume = source.image->shape.type == image_type_3d;
        bool const dest_volume = dest.image->shape.type == image_type_3d;
        VkImageSubresourceLayers const source_layers { aspect, source.level, source_volume ? 0 : source.layer, 1 };
        VkImageSubresourceLayers const dest_layers { aspect, dest.level, dest_volume ? 0 : dest.layer, 1 };
        auto const sz = source_volume ? static_cast<std::int32_t>(source.layer) : 0;
        auto const dz = dest_volume ? static_cast<std::int32_t>(dest.layer) : 0;
        if (source.image->shape.samples != sample_count_1) {
            if (aspect != aspect_color)
                return; // a multisampled depth buffer is not resolved here
            VkImageResolve const region { source_layers,
                { static_cast<std::int32_t>(std::min(horizontal.s0, horizontal.s1)), static_cast<std::int32_t>(std::min(vertical.s0, vertical.s1)), sz },
                dest_layers, { static_cast<std::int32_t>(horizontal.d0), static_cast<std::int32_t>(vertical.d0), dz },
                { static_cast<std::uint32_t>(horizontal.d1 - horizontal.d0), static_cast<std::uint32_t>(vertical.d1 - vertical.d0), 1 } };
            f.cmd_resolve_image(commands(), source.image->image, layout_general, dest.image->image, layout_general, 1, &region);
        } else {
            VkImageBlit region {};
            region.srcSubresource = source_layers;
            region.dstSubresource = dest_layers;
            region.srcOffsets[0] = { static_cast<std::int32_t>(horizontal.s0), static_cast<std::int32_t>(vertical.s0), sz };
            region.srcOffsets[1] = { static_cast<std::int32_t>(horizontal.s1), static_cast<std::int32_t>(vertical.s1), sz + 1 };
            region.dstOffsets[0] = { static_cast<std::int32_t>(horizontal.d0), static_cast<std::int32_t>(vertical.d0), dz };
            region.dstOffsets[1] = { static_cast<std::int32_t>(horizontal.d1), static_cast<std::int32_t>(vertical.d1), dz + 1 };
            f.cmd_blit_image(commands(), source.image->image, layout_general, dest.image->image, layout_general, 1, &region,
                linear ? filter_linear : filter_nearest);
        }
        barrier();
    };
    if (mask & GL_COLOR_BUFFER_BIT) {
        if (from.is_default && m_multisample) {
            resolve_drawing_buffer();
            read_color.image = m_color;
        }
        for (std::size_t i = 0; i < to.color.size(); ++i) {
            if (!to.color[i].image || !to.draws[i])
                continue;
            TargetImage into = to.color[i];
            if (to.is_default && m_multisample)
                continue; // refused above: a multisampled draw buffer
            copy(read_color, into, aspect_color, filter == GL_LINEAR);
        }
    }
    VkFlags depth_aspects = 0;
    if (mask & GL_DEPTH_BUFFER_BIT)
        depth_aspects |= aspect_depth;
    if (mask & GL_STENCIL_BUFFER_BIT)
        depth_aspects |= aspect_stencil;
    depth_aspects &= from.depth_stencil.image ? from.depth_stencil.image->shape.aspect : 0u;
    if (depth_aspects != 0 && device_can(from.depth_stencil.image->shape.format, format_feature_blit_src | format_feature_blit_dst))
        copy(from.depth_stencil, to.depth_stencil, depth_aspects, false);
    if (to.is_default)
        drawing_buffer_changed();
}

void Context::invalidate_framebuffer(GLenum target, std::span<GLenum const> attachments, bool sub, int x, int y, int width, int height)
{
    static_cast<void>(x);
    static_cast<void>(y);
    bool ok = false;
    Framebuffer* const framebuffer = framebuffer_at(target, "invalidateFramebuffer", ok);
    if (!ok)
        return;
    if (sub && (width < 0 || height < 0))
        return error(GL_INVALID_VALUE, "invalidateSubFramebuffer: a negative size");
    for (GLenum const attachment : attachments) {
        if (!framebuffer) {
            if (attachment != GL_COLOR && attachment != GL_DEPTH && attachment != GL_STENCIL)
                return error(GL_INVALID_ENUM, "invalidateFramebuffer: not a buffer of the drawing buffer");
            continue;
        }
        if (attachment == GL_DEPTH_ATTACHMENT || attachment == GL_STENCIL_ATTACHMENT || attachment == GL_DEPTH_STENCIL_ATTACHMENT)
            continue;
        if (attachment < GL_COLOR_ATTACHMENT0 || attachment > GL_COLOR_ATTACHMENT15)
            return error(GL_INVALID_ENUM, "invalidateFramebuffer: not an attachment point");
        if (attachment >= GL_COLOR_ATTACHMENT0 + static_cast<GLenum>(m_limits.max_color_attachments))
            return error(GL_INVALID_OPERATION, "invalidateFramebuffer: past MAX_COLOR_ATTACHMENTS");
    }
    // The contents may be let go; keeping them is as good.
}

Param Context::get_framebuffer_attachment_parameter(GLenum target, GLenum attachment, GLenum name)
{
    auto const refuse = [&](GLenum code, char const* why) {
        error(code, std::string("getFramebufferAttachmentParameter: ") + why);
        return Param::null();
    };
    bool ok = false;
    Framebuffer* const framebuffer = framebuffer_at(target, "getFramebufferAttachmentParameter", ok);
    if (!ok)
        return Param::null();
    bool const sizes = webgl2();
    bool const encoding = webgl2() || enabled(Extension::ExtSrgb);
    bool const component = webgl2() || enabled(Extension::WebglColorBufferFloat) || enabled(Extension::ExtColorBufferHalfFloat);
    FormatInfo const* format = nullptr;
    Attachment const* attached = nullptr;
    bool present = false;
    if (!framebuffer) {
        if (!webgl2())
            return refuse(GL_INVALID_OPERATION, "the drawing buffer is bound");
        if (attachment == GL_BACK) {
            format = sized_format(m_attributes.alpha ? GL_RGBA8 : GL_RGB8);
            present = true;
        } else if (attachment == GL_DEPTH || attachment == GL_STENCIL) {
            format = sized_format(GL_DEPTH24_STENCIL8);
            present = attachment == GL_DEPTH ? m_attributes.depth : m_attributes.stencil;
        } else {
            return refuse(GL_INVALID_ENUM, "not a buffer of the drawing buffer");
        }
        if (name == GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE)
            return Param::of_uint(present ? GL_FRAMEBUFFER_DEFAULT : GL_NONE);
        if (name == GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME)
            return Param::null();
        if (!present)
            return refuse(GL_INVALID_OPERATION, "the drawing buffer has no such buffer");
    } else {
        if (webgl2() && attachment == GL_DEPTH_STENCIL_ATTACHMENT) {
            Attachment const& d = framebuffer->depth;
            Attachment const& s = framebuffer->stencil;
            if (d.renderbuffer != s.renderbuffer || d.texture != s.texture)
                return refuse(GL_INVALID_OPERATION, "depth and stencil are not the same object");
            if (name == GL_FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE)
                return refuse(GL_INVALID_OPERATION, "the combined attachment has no one component type");
            attached = &d;
        } else {
            attached = attachment_slot(*framebuffer, attachment);
            if (!attached) {
                if (webgl2() && attachment >= GL_COLOR_ATTACHMENT0 && attachment <= GL_COLOR_ATTACHMENT15)
                    return refuse(GL_INVALID_OPERATION, "past MAX_COLOR_ATTACHMENTS");
                return refuse(GL_INVALID_ENUM, "not an attachment point");
            }
        }
        present = !attached->empty();
        if (name == GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE)
            return Param::of_uint(attached->renderbuffer ? GL_RENDERBUFFER : attached->texture ? GL_TEXTURE : GL_NONE);
        if (name == GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME) {
            if (!present && !webgl2())
                return refuse(GL_INVALID_ENUM, "nothing is attached");
            if (attached->renderbuffer)
                return Param::of_object(attached->renderbuffer);
            return Param::of_object(attached->texture);
        }
        if (!present)
            return refuse(webgl2() ? GL_INVALID_OPERATION : GL_INVALID_ENUM, "nothing is attached");
        int width = 0;
        int height = 0;
        int samples = 0;
        attachment_info(*attached, format, width, height, samples);
        if (name == GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL || name == GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_CUBE_MAP_FACE
            || (webgl2() && name == GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LAYER)) {
            if (!attached->texture)
                return refuse(GL_INVALID_ENUM, "not a texture's parameter");
            if (name == GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL)
                return Param::of_int(attached->level);
            if (name == GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LAYER)
                return Param::of_int(attached->layer);
            return Param::of_uint(attached->texture->target == GL_TEXTURE_CUBE_MAP ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + static_cast<GLenum>(attached->face)
                                                                                    : 0u);
        }
    }
    bool const depth_point = attachment == GL_DEPTH_ATTACHMENT || attachment == GL_DEPTH || attachment == GL_DEPTH_STENCIL_ATTACHMENT;
    bool const stencil_point = attachment == GL_STENCIL_ATTACHMENT || attachment == GL_STENCIL || attachment == GL_DEPTH_STENCIL_ATTACHMENT;
    if (sizes) {
        switch (name) {
        case GL_FRAMEBUFFER_ATTACHMENT_RED_SIZE:
            return Param::of_int(format ? format->bits[0] : 0);
        case GL_FRAMEBUFFER_ATTACHMENT_GREEN_SIZE:
            return Param::of_int(format ? format->bits[1] : 0);
        case GL_FRAMEBUFFER_ATTACHMENT_BLUE_SIZE:
            return Param::of_int(format ? format->bits[2] : 0);
        case GL_FRAMEBUFFER_ATTACHMENT_ALPHA_SIZE:
            return Param::of_int(format ? format->bits[3] : 0);
        case GL_FRAMEBUFFER_ATTACHMENT_DEPTH_SIZE:
            return Param::of_int(format && depth_point ? format->depth_bits : 0);
        case GL_FRAMEBUFFER_ATTACHMENT_STENCIL_SIZE:
            return Param::of_int(format && stencil_point ? format->stencil_bits : 0);
        default:
            break;
        }
    }
    if (name == GL_FRAMEBUFFER_ATTACHMENT_COLOR_ENCODING && encoding)
        return Param::of_uint(format && format->srgb ? GL_SRGB : GL_LINEAR);
    if (name == GL_FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE && component) {
        if (attachment == GL_DEPTH_STENCIL_ATTACHMENT)
            return refuse(GL_INVALID_OPERATION, "the combined attachment has no one component type");
        if (!format)
            return Param::of_uint(GL_NONE);
        if (stencil_point && !depth_point)
            return Param::of_uint(GL_UNSIGNED_INT);
        switch (format->numeric) {
        case Numeric::Float:
            return Param::of_uint(GL_FLOAT);
        case Numeric::Int:
            return Param::of_uint(GL_INT);
        case Numeric::UInt:
            return Param::of_uint(GL_UNSIGNED_INT);
        case Numeric::SNorm:
            return Param::of_uint(GL_SIGNED_NORMALIZED);
        default:
            return Param::of_uint(GL_UNSIGNED_NORMALIZED);
        }
    }
    return refuse(GL_INVALID_ENUM, "not an attachment parameter");
}

}
