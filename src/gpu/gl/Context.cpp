#include "gpu/gl/Context.h"

#include "gpu/Shaders.h"
#include "gpu/Spirv.h"
#include "gpu/gl/Internal.h"

#include <algorithm>
#include <atomic>
#include <cstring>

// The context itself: how it is made, how its commands are recorded and
// sent, the memory its objects are held to, pictures made, filled and read
// back, and its errors and extensions.

namespace sashfold::gpu::gl {

using namespace vk;

namespace {

std::atomic<std::uint64_t> next_context_id { 1 };

// What a context's objects may hold on the device, all told.
constexpr std::uint64_t memory_cap = std::uint64_t { 1 } << 30;
constexpr std::uint64_t chunk_bytes = std::uint64_t { 1 } << 20;
// How long the device is given for what was recorded before the context
// is taken to be lost.
constexpr std::uint64_t patience_ns = 20'000'000'000ull;

}

Param Param::of_bool(bool value)
{
    Param p;
    p.kind = Kind::Bool;
    p.boolean = value;
    return p;
}

Param Param::of_int(std::int64_t value)
{
    Param p;
    p.kind = Kind::Int;
    p.integer = value;
    return p;
}

Param Param::of_uint(std::uint64_t value)
{
    Param p;
    p.kind = Kind::Uint;
    p.integer = static_cast<std::int64_t>(value);
    return p;
}

Param Param::of_float(double value)
{
    Param p;
    p.kind = Kind::Float;
    p.number = value;
    return p;
}

Param Param::of_string(std::string value)
{
    Param p;
    p.kind = Kind::String;
    p.text = std::move(value);
    return p;
}

Param Param::of_floats(std::vector<double> values)
{
    Param p;
    p.kind = Kind::Floats;
    p.numbers = std::move(values);
    return p;
}

Param Param::of_ints(std::vector<double> values)
{
    Param p;
    p.kind = Kind::Ints;
    p.numbers = std::move(values);
    return p;
}

Param Param::of_uints(std::vector<double> values)
{
    Param p;
    p.kind = Kind::Uints;
    p.numbers = std::move(values);
    return p;
}

Param Param::of_bools(std::vector<bool> values)
{
    Param p;
    p.kind = Kind::Bools;
    p.booleans = std::move(values);
    return p;
}

Param Param::of_numbers(std::vector<double> values)
{
    Param p;
    p.kind = Kind::Numbers;
    p.numbers = std::move(values);
    return p;
}

Param Param::of_object(std::shared_ptr<gl::Object> value)
{
    Param p;
    if (value) {
        p.kind = Kind::Object;
        p.object = std::move(value);
    }
    return p;
}

std::string_view extension_name(Extension extension)
{
    switch (extension) {
    case Extension::AngleInstancedArrays:
        return "ANGLE_instanced_arrays";
    case Extension::OesVertexArrayObject:
        return "OES_vertex_array_object";
    case Extension::OesElementIndexUint:
        return "OES_element_index_uint";
    case Extension::OesStandardDerivatives:
        return "OES_standard_derivatives";
    case Extension::ExtFragDepth:
        return "EXT_frag_depth";
    case Extension::WebglDrawBuffers:
        return "WEBGL_draw_buffers";
    case Extension::ExtShaderTextureLod:
        return "EXT_shader_texture_lod";
    case Extension::OesTextureFloat:
        return "OES_texture_float";
    case Extension::OesTextureFloatLinear:
        return "OES_texture_float_linear";
    case Extension::OesTextureHalfFloat:
        return "OES_texture_half_float";
    case Extension::OesTextureHalfFloatLinear:
        return "OES_texture_half_float_linear";
    case Extension::WebglDepthTexture:
        return "WEBGL_depth_texture";
    case Extension::ExtBlendMinmax:
        return "EXT_blend_minmax";
    case Extension::ExtSrgb:
        return "EXT_sRGB";
    case Extension::ExtTextureFilterAnisotropic:
        return "EXT_texture_filter_anisotropic";
    case Extension::WebglColorBufferFloat:
        return "WEBGL_color_buffer_float";
    case Extension::ExtColorBufferFloat:
        return "EXT_color_buffer_float";
    case Extension::ExtColorBufferHalfFloat:
        return "EXT_color_buffer_half_float";
    case Extension::ExtFloatBlend:
        return "EXT_float_blend";
    case Extension::WebglCompressedTextureS3tc:
        return "WEBGL_compressed_texture_s3tc";
    case Extension::WebglCompressedTextureS3tcSrgb:
        return "WEBGL_compressed_texture_s3tc_srgb";
    case Extension::WebglCompressedTextureEtc:
        return "WEBGL_compressed_texture_etc";
    case Extension::WebglCompressedTextureAstc:
        return "WEBGL_compressed_texture_astc";
    case Extension::WebglLoseContext:
        return "WEBGL_lose_context";
    case Extension::WebglDebugRendererInfo:
        return "WEBGL_debug_renderer_info";
    case Extension::Count:
        break;
    }
    return "";
}

Query::~Query()
{
    if (pool && gpu)
        gpu->vk().destroy_query_pool(gpu->device(), pool, nullptr);
}

std::unique_ptr<Context> Context::create(std::shared_ptr<Gpu> gpu, int version, ContextAttributes const& attributes, int width, int height,
    std::string& error)
{
    if (!gpu) {
        error = "no device";
        return nullptr;
    }
    if (attributes.fail_if_major_performance_caveat && gpu->is_software()) {
        error = "the only device draws on the processor";
        return nullptr;
    }
    std::unique_ptr<Context> context(new Context);
    context->m_gpu = std::move(gpu);
    context->m_version = version == 2 ? 2 : 1;
    context->m_id = next_context_id.fetch_add(1);
    context->m_attributes = attributes;
    context->m_charge = std::make_shared<std::uint64_t>(0);
    if (!context->start(width, height, error))
        return nullptr;
    return context;
}

bool Context::device_can(VkFormat format, VkFlags features)
{
    return (m_gpu->format_properties(format).optimalTilingFeatures & features) == features;
}

bool Context::start(int width, int height, std::string& error)
{
    DrawingFunctions const& f = m_gpu->vk();
    VkDevice const device = m_gpu->device();
    VkPhysicalDeviceLimits const& have = m_gpu->limits();
    GpuFeatures const& features = m_gpu->features();

    auto const at_most = [](std::uint32_t value, int cap) { return static_cast<int>(std::min<std::uint32_t>(value, static_cast<std::uint32_t>(cap))); };
    m_limits.max_texture_size = at_most(have.maxImageDimension2D, 8192);
    m_limits.max_cube_size = at_most(have.maxImageDimensionCube, 4096);
    m_limits.max_3d_size = at_most(have.maxImageDimension3D, 2048);
    m_limits.max_array_layers = at_most(have.maxImageArrayLayers, 2048);
    m_limits.max_renderbuffer_size = at_most(std::min(have.maxFramebufferWidth, have.maxFramebufferHeight), 8192);
    m_limits.max_renderbuffer_size = std::min(m_limits.max_renderbuffer_size, m_limits.max_texture_size);
    m_limits.max_viewport[0] = at_most(have.maxViewportDimensions[0], 16384);
    m_limits.max_viewport[1] = at_most(have.maxViewportDimensions[1], 16384);
    m_limits.max_draw_buffers = std::clamp(at_most(have.maxColorAttachments, Framebuffer::max_color), 1, Framebuffer::max_color);
    m_limits.max_color_attachments = m_limits.max_draw_buffers;
    VkFlags const counts = have.framebufferColorSampleCounts & have.framebufferDepthSampleCounts & have.framebufferStencilSampleCounts;
    m_limits.max_samples = (counts & sample_count_4) ? 4 : 1;
    int const vectors = std::clamp(at_most(have.maxUniformBufferRange / 32, 1024), 128, 1024);
    m_limits.max_vertex_uniform_vectors = vectors;
    m_limits.max_fragment_uniform_vectors = vectors;
    m_limits.max_uniform_block_size = at_most(have.maxUniformBufferRange, 65536);
    m_limits.uniform_buffer_offset_alignment = std::max(1, at_most(static_cast<std::uint32_t>(have.minUniformBufferOffsetAlignment), 256));
    m_limits.max_anisotropy = features.anisotropy ? std::min(have.maxSamplerAnisotropy, 16.0f) : 1.0f;
    if (features.large_points) {
        m_limits.point_size[0] = std::max(1.0f, have.pointSizeRange[0]);
        m_limits.point_size[1] = std::min(have.pointSizeRange[1], 1024.0f);
    }
    if (features.wide_lines) {
        m_limits.line_width[0] = std::max(1.0f, have.lineWidthRange[0]);
        m_limits.line_width[1] = have.lineWidthRange[1];
    }

    // GL's depth and stencil formats, each as the nearest the device draws into.
    auto const first_of = [&](std::initializer_list<VkFormat> candidates) -> VkFormat {
        for (VkFormat const candidate : candidates) {
            if (device_can(candidate, format_feature_depth_stencil_attachment))
                return candidate;
        }
        return 0;
    };
    m_depth16 = first_of({ format_d16_unorm, format_x8_d24_unorm, format_d32_sfloat });
    m_depth24 = first_of({ format_x8_d24_unorm, format_d24_unorm_s8_uint, format_d32_sfloat });
    m_depth24_stencil8 = first_of({ format_d24_unorm_s8_uint, format_d32_sfloat_s8_uint });
    m_depth32f_stencil8 = first_of({ format_d32_sfloat_s8_uint });
    m_stencil8 = first_of({ format_s8_uint, format_d24_unorm_s8_uint, format_d32_sfloat_s8_uint });
    if (!m_depth16 || !m_depth24 || !m_depth24_stencil8 || !m_stencil8) {
        error = m_gpu->name() + " draws into no depth format";
        return false;
    }

    VkCommandPoolCreateInfo const pool { st::command_pool_create_info, nullptr, command_pool_reset_command_buffer, m_gpu->queue_family() };
    VkFenceCreateInfo const fence { st::fence_create_info, nullptr, 0 };
    if (f.create_command_pool(device, &pool, nullptr, &m_pool) != success) {
        error = "no command pool";
        return false;
    }
    VkCommandBufferAllocateInfo const commands { st::command_buffer_allocate_info, nullptr, m_pool, command_buffer_level_primary, 1 };
    if (f.allocate_command_buffers(device, &commands, &m_commands) != success || f.create_fence(device, &fence, nullptr, &m_fence) != success) {
        error = "no command buffer";
        return false;
    }

    // The rectangle a masked clear draws: the compositor's quad, filled
    // with one color.
    auto const module = [&](std::vector<std::uint32_t> const& words, VkShaderModule& into) {
        VkShaderModuleCreateInfo const info { st::shader_module_create_info, nullptr, 0, words.size() * sizeof(std::uint32_t), words.data() };
        return f.create_shader_module(device, &info, nullptr, &into) == success;
    };
    VkPushConstantRange const constants { shader_stage_vertex | shader_stage_fragment, 0, sizeof(QuadConstants) };
    VkPipelineLayoutCreateInfo const layout { st::pipeline_layout_create_info, nullptr, 0, 0, nullptr, 1, &constants };
    // A stencil clear under a mask writes no color: its fragment stage
    // has nothing in it.
    spirv::Module nothing;
    spirv::Id const main = nothing.begin_function(nothing.type_void());
    nothing.end_function();
    nothing.entry_point(spirv::ExecutionModel::Fragment, main, "main", std::initializer_list<spirv::Id> {});
    nothing.origin_upper_left(main);
    if (!module(quad_vertex_shader(), m_quad_vertex) || !module(fill_fragment_shader(), m_fill_fragment)
        || !module(nothing.words(), m_empty_fragment) || f.create_pipeline_layout(device, &layout, nullptr, &m_fill_layout) != success) {
        error = "the clearing shaders were refused";
        return false;
    }

    m_default_vertex_array = std::make_shared<VertexArray>();
    m_default_vertex_array->context = m_id;
    m_vertex_array = m_default_vertex_array;
    if (webgl2()) {
        m_default_feedback = std::make_shared<TransformFeedback>();
        m_default_feedback->context = m_id;
        m_feedback = m_default_feedback;
    }
    for (auto& value : m_attribute_values) {
        float const one = 1;
        value = { 0, 0, 0, 0 };
        std::memcpy(&value[3], &one, 4);
    }
    if (!m_attributes.depth && m_attributes.stencil)
        m_attributes.depth = false;
    if (m_limits.max_samples < 4)
        m_attributes.antialias = false;
    if (!make_drawing_buffer(width, height)) {
        error = "no memory for the drawing buffer";
        return false;
    }
    m_state.viewport[2] = m_buffer_width;
    m_state.viewport[3] = m_buffer_height;
    m_state.scissor[2] = m_buffer_width;
    m_state.scissor[3] = m_buffer_height;
    m_errors.clear();
    m_messages.clear();
    return !lost();
}

Context::~Context()
{
    DrawingFunctions const& f = m_gpu->vk();
    VkDevice const device = m_gpu->device();
    // What was recorded and never sent is dropped; what was sent is waited
    // for inside submit, so nothing of this context is running.
    if (m_recording) {
        if (m_pass)
            f.cmd_end_render_pass(m_commands);
        f.end_command_buffer(m_commands);
    }
    m_pass = nullptr;
    m_default_target.reset();
    m_kept_others.clear();
    m_kept_buffers.clear();
    m_kept_images.clear();
    for (auto const& [state, sampler] : m_samplers)
        f.destroy_sampler(device, sampler, nullptr);
    for (auto const& [key, pipeline] : m_fill_pipelines)
        f.destroy_pipeline(device, pipeline, nullptr);
    for (VkDescriptorPool const pool : m_pools)
        f.destroy_descriptor_pool(device, pool, nullptr);
    if (m_fill_layout)
        f.destroy_pipeline_layout(device, m_fill_layout, nullptr);
    if (m_quad_vertex)
        f.destroy_shader_module(device, m_quad_vertex, nullptr);
    if (m_fill_fragment)
        f.destroy_shader_module(device, m_fill_fragment, nullptr);
    if (m_empty_fragment)
        f.destroy_shader_module(device, m_empty_fragment, nullptr);
    // Framebuffers the context's objects still hold are made of render
    // passes that go now: they are let go first.
    if (m_draw_framebuffer)
        m_draw_framebuffer->target.reset();
    if (m_read_framebuffer)
        m_read_framebuffer->target.reset();
    for (auto const& [key, pass] : m_passes)
        f.destroy_render_pass(device, pass, nullptr);
    if (m_fence)
        f.destroy_fence(device, m_fence, nullptr);
    if (m_pool)
        f.destroy_command_pool(device, m_pool, nullptr);
}

// --- Errors ---------------------------------------------------------------------------

GLenum Context::get_error()
{
    if (m_errors.empty())
        return GL_NO_ERROR;
    GLenum const first = m_errors.front();
    m_errors.erase(m_errors.begin());
    return first;
}

void Context::error(GLenum code, std::string message)
{
    // Each kind of error is held once until it is read.
    if (std::find(m_errors.begin(), m_errors.end(), code) == m_errors.end())
        m_errors.push_back(code);
    if (m_messages.size() < 32) {
        char const* name = "error";
        switch (code) {
        case GL_INVALID_ENUM:
            name = "INVALID_ENUM";
            break;
        case GL_INVALID_VALUE:
            name = "INVALID_VALUE";
            break;
        case GL_INVALID_OPERATION:
            name = "INVALID_OPERATION";
            break;
        case GL_INVALID_FRAMEBUFFER_OPERATION:
            name = "INVALID_FRAMEBUFFER_OPERATION";
            break;
        case GL_OUT_OF_MEMORY:
            name = "OUT_OF_MEMORY";
            break;
        default:
            break;
        }
        m_messages.push_back(std::string("WebGL: ") + name + ": " + message);
    }
}

std::vector<std::string> Context::take_messages()
{
    return std::exchange(m_messages, {});
}

void Context::fail(char const* what)
{
    if (!m_failed)
        m_messages.push_back(std::string("WebGL: the context is lost: ") + what);
    m_failed = true;
}

bool Context::usable(Object const* object, bool nullable, char const* what)
{
    if (!object) {
        if (!nullable)
            error(GL_INVALID_VALUE, std::string(what) + ": no object");
        return nullable;
    }
    if (object->context != m_id) {
        error(GL_INVALID_OPERATION, std::string(what) + ": the object belongs to another context");
        return false;
    }
    if (object->deleted) {
        // A program still in use and a shader still attached live on until
        // they are let go; once gone, their names are no objects at all.
        if (auto const* program = dynamic_cast<Program const*>(object)) {
            if (m_program.get() == program)
                return true;
            error(GL_INVALID_VALUE, std::string(what) + ": the program was deleted");
            return false;
        }
        if (auto const* shader = dynamic_cast<Shader const*>(object)) {
            if (shader->attachments > 0)
                return true;
            error(GL_INVALID_VALUE, std::string(what) + ": the shader was deleted");
            return false;
        }
        error(GL_INVALID_OPERATION, std::string(what) + ": the object was deleted");
        return false;
    }
    return true;
}

// --- Extensions -----------------------------------------------------------------------

bool Context::supports(Extension extension) const
{
    GpuFeatures const& features = m_gpu->features();
    auto const can = [&](VkFormat format, VkFlags wanted) {
        return (m_gpu->format_properties(format).optimalTilingFeatures & wanted) == wanted;
    };
    constexpr VkFlags drawn = format_feature_color_attachment | format_feature_sampled_image;
    switch (extension) {
    case Extension::AngleInstancedArrays:
    case Extension::OesVertexArrayObject:
    case Extension::OesElementIndexUint:
    case Extension::OesStandardDerivatives:
    case Extension::ExtFragDepth:
    case Extension::ExtShaderTextureLod:
    case Extension::OesTextureHalfFloat:
    case Extension::WebglDepthTexture:
    case Extension::ExtBlendMinmax:
    case Extension::ExtSrgb:
        return !webgl2();
    case Extension::WebglDrawBuffers:
        return !webgl2() && m_limits.max_draw_buffers >= 4;
    case Extension::OesTextureFloat:
        return !webgl2() && can(format_r32g32b32a32_sfloat, format_feature_sampled_image);
    case Extension::OesTextureFloatLinear:
        return can(format_r32g32b32a32_sfloat, format_feature_sampled_image | format_feature_sampled_image_filter_linear);
    case Extension::OesTextureHalfFloatLinear:
        return !webgl2() && can(format_r16g16b16a16_sfloat, format_feature_sampled_image | format_feature_sampled_image_filter_linear);
    case Extension::ExtTextureFilterAnisotropic:
        return features.anisotropy;
    case Extension::WebglColorBufferFloat:
        return !webgl2() && can(format_r32g32b32a32_sfloat, drawn);
    case Extension::ExtColorBufferFloat:
        return webgl2() && can(format_r32g32b32a32_sfloat, drawn) && can(format_r16g16b16a16_sfloat, drawn)
            && can(format_b10g11r11_ufloat, drawn);
    case Extension::ExtColorBufferHalfFloat:
        return can(format_r16g16b16a16_sfloat, drawn);
    case Extension::ExtFloatBlend:
        return can(format_r32g32b32a32_sfloat, drawn | format_feature_color_attachment_blend);
    case Extension::WebglCompressedTextureS3tc:
    case Extension::WebglCompressedTextureS3tcSrgb:
        return features.compression_bc;
    case Extension::WebglCompressedTextureEtc:
        return features.compression_etc2;
    case Extension::WebglCompressedTextureAstc:
        return features.compression_astc;
    case Extension::WebglLoseContext:
    case Extension::WebglDebugRendererInfo:
        return true;
    case Extension::Count:
        break;
    }
    return false;
}

void Context::enable(Extension extension)
{
    if (!supports(extension))
        return;
    m_extensions[static_cast<std::size_t>(extension)] = true;
    // What an extension implies is on with it.
    if (extension == Extension::WebglColorBufferFloat)
        m_extensions[static_cast<std::size_t>(Extension::OesTextureFloat)] = true;
    if (extension == Extension::ExtColorBufferHalfFloat && !webgl2())
        m_extensions[static_cast<std::size_t>(Extension::OesTextureHalfFloat)] = true;
    if (extension == Extension::ExtColorBufferFloat)
        m_extensions[static_cast<std::size_t>(Extension::ExtColorBufferHalfFloat)] = true;
    // Pages written before blending 32-bit floats was an extension of its
    // own expect it of the float color buffers: it comes with them.
    if ((extension == Extension::WebglColorBufferFloat || extension == Extension::ExtColorBufferFloat) && supports(Extension::ExtFloatBlend))
        m_extensions[static_cast<std::size_t>(Extension::ExtFloatBlend)] = true;
}

// --- Recording ------------------------------------------------------------------------

VkCommandBuffer Context::commands()
{
    if (!m_recording) {
        VkCommandBufferBeginInfo const begin { st::command_buffer_begin_info, nullptr, command_buffer_one_time_submit, nullptr };
        if (VkResult const r = m_gpu->vk().begin_command_buffer(m_commands, &begin); r != success) {
            m_gpu->note(r);
            fail("the device takes no commands");
        }
        m_recording = true;
    }
    return m_commands;
}

void Context::barrier()
{
    // Pictures stay in the general layout, so only the order of what reads
    // and writes them has to be said: everything before, then everything after.
    VkMemoryBarrier const all { st::memory_barrier, nullptr, access_memory_read | access_memory_write, access_memory_read | access_memory_write };
    m_gpu->vk().cmd_pipeline_barrier(commands(), stage_all_commands, stage_all_commands, 0, 1, &all, 0, nullptr, 0, nullptr);
}

void Context::end_pass()
{
    if (!m_pass)
        return;
    query_pass_end();
    m_gpu->vk().cmd_end_render_pass(m_commands);
    m_pass = nullptr;
    m_in_pass = InPass {};
    barrier();
}

bool Context::submit()
{
    if (!m_recording)
        return !lost();
    DrawingFunctions const& f = m_gpu->vk();
    VkDevice const device = m_gpu->device();
    end_pass();
    bool ok = true;
    if (VkResult const r = f.end_command_buffer(m_commands); r != success) {
        m_gpu->note(r);
        ok = false;
    }
    m_recording = false;
    if (ok && !lost()) {
        if (m_gpu->submit(m_commands, m_fence) != success) {
            ok = false;
        } else {
            VkResult const waited = f.wait_for_fences(device, 1, &m_fence, 1, patience_ns);
            m_gpu->note(waited);
            if (waited != success) {
                // The device is still at it, or gone: nothing made on it
                // can be let go safely until it is idle, so the whole
                // device is given up.
                m_gpu->lose();
                m_gpu->wait_idle();
                ok = false;
            }
            f.reset_fences(device, 1, &m_fence);
        }
    }
    if (!ok)
        fail("the device did not run the commands");
    ++m_epoch;
    ++m_submits;
    m_kept_buffers.clear();
    m_kept_images.clear();
    m_kept_others.clear();
    // The room of this round is free again; more than a few chunks, or an
    // outsize one, is given back.
    std::erase_if(m_chunks, [&](Chunk const& chunk) { return chunk.buffer->size > chunk_bytes; });
    if (m_chunks.size() > 8)
        m_chunks.resize(8);
    for (Chunk& chunk : m_chunks)
        chunk.used = 0;
    m_chunk = 0;
    for (VkDescriptorPool const pool : m_pools)
        f.reset_descriptor_pool(device, pool, 0);
    m_pool_at = 0;
    settle_queries();
    return ok && !lost();
}

void Context::flush()
{
    submit();
}

void Context::finish()
{
    submit();
}

void Context::keep(std::shared_ptr<GpuBuffer> const& buffer)
{
    if (buffer && buffer->kept != m_epoch) {
        buffer->kept = m_epoch;
        m_kept_buffers.push_back(buffer);
    }
}

void Context::keep(std::shared_ptr<GpuImage> const& image)
{
    if (image && image->kept != m_epoch) {
        image->kept = m_epoch;
        m_kept_images.push_back(image);
    }
}

Context::Room Context::room(std::uint64_t size)
{
    constexpr std::uint64_t alignment = 256;
    std::uint64_t const rounded = (std::max<std::uint64_t>(size, 1) + alignment - 1) / alignment * alignment;
    while (m_chunk < m_chunks.size()) {
        Chunk& chunk = m_chunks[m_chunk];
        if (chunk.used + rounded <= chunk.buffer->size) {
            Room const made { chunk.buffer.get(), chunk.used, chunk.buffer->mapped + chunk.used };
            chunk.used += rounded;
            return made;
        }
        ++m_chunk;
    }
    constexpr VkFlags usage = buffer_usage_uniform_buffer | buffer_usage_vertex_buffer | buffer_usage_index_buffer | buffer_usage_transfer_src
        | buffer_usage_transfer_dst;
    std::shared_ptr<GpuBuffer> buffer = GpuBuffer::make(m_gpu, std::max(rounded, chunk_bytes), usage);
    if (!buffer) {
        fail("no memory for a frame's data");
        return {};
    }
    m_chunks.push_back({ buffer, rounded });
    m_chunk = m_chunks.size() - 1;
    return { buffer.get(), 0, buffer->mapped };
}

VkDescriptorPool Context::descriptor_pool(bool next)
{
    if (next)
        ++m_pool_at;
    if (m_pool_at < m_pools.size())
        return m_pools[m_pool_at];
    constexpr std::uint32_t sets = 512;
    VkDescriptorPoolSize const sizes[2] = { { descriptor_combined_image_sampler, sets * 8 }, { descriptor_uniform_buffer_dynamic, sets * 4 } };
    VkDescriptorPoolCreateInfo const info { st::descriptor_pool_create_info, nullptr, 0, sets, 2, sizes };
    VkDescriptorPool made = 0;
    if (VkResult const r = m_gpu->vk().create_descriptor_pool(m_gpu->device(), &info, nullptr, &made); r != success) {
        m_gpu->note(r);
        fail("no descriptor pool");
        return 0;
    }
    m_pools.push_back(made);
    m_pool_at = m_pools.size() - 1;
    return made;
}

// --- Memory and pictures --------------------------------------------------------------

bool Context::charge(std::uint64_t bytes)
{
    if (*m_charge + bytes > memory_cap) {
        error(GL_OUT_OF_MEMORY, "the context's objects would hold more than a gigabyte");
        return false;
    }
    return true;
}

std::shared_ptr<GpuImage> Context::make_image(ImageShape const& shape)
{
    // What the picture will take, near enough, before the device is asked.
    std::uint64_t texel = texel_bytes(shape.format);
    if (texel == 0)
        texel = 4;
    if (aspects_of(shape.format) != aspect_color)
        texel = 8;
    std::uint64_t estimate = static_cast<std::uint64_t>(shape.width) * shape.height * shape.depth * shape.layers * texel;
    if (shape.levels > 1)
        estimate += estimate / 3;
    if (shape.samples != sample_count_1)
        estimate *= 4;
    if (!charge(estimate))
        return nullptr;
    std::shared_ptr<GpuImage> image = GpuImage::make(m_gpu, shape);
    if (!image) {
        error(GL_OUT_OF_MEMORY, "the device has no memory for a picture");
        return nullptr;
    }
    image->charged_to = m_charge;
    image->charged = std::max(estimate, image->bytes);
    *m_charge += image->charged;
    return image;
}

void Context::prepare(GpuImage& image)
{
    if (!image.fresh)
        return;
    image.fresh = false;
    end_pass();
    DrawingFunctions const& f = m_gpu->vk();
    VkImageSubresourceRange const all { image.shape.aspect, 0, image.shape.levels, 0, remaining_array_layers };
    VkImageMemoryBarrier const move { st::image_memory_barrier, nullptr, 0, access_memory_read | access_memory_write, layout_undefined,
        layout_general, queue_family_ignored, queue_family_ignored, image.image, all };
    f.cmd_pipeline_barrier(commands(), stage_top_of_pipe, stage_all_commands, 0, 0, nullptr, 0, nullptr, 1, &move);
    clear_image(image, 0, image.shape.levels, 0, image.shape.layers);
}

void Context::clear_image(GpuImage& image, std::uint32_t level, std::uint32_t levels, std::uint32_t layer, std::uint32_t layers)
{
    end_pass();
    DrawingFunctions const& f = m_gpu->vk();
    VkImageSubresourceRange const range { image.shape.aspect, level, levels, layer, layers };
    if (image.shape.aspect != aspect_color) {
        // A depth buffer's nothing is the farthest depth, as WebGL has a
        // new one; a stencil's is zero.
        VkClearDepthStencilValue const cleared { 1, 0 };
        f.cmd_clear_depth_stencil_image(commands(), image.image, layout_general, &cleared, 1, &range);
    } else if (texel_bytes(image.shape.format) != 0) {
        VkClearValue zero {};
        if (image.shape.clear_alpha == 1) {
            zero.color[3] = 1;
        } else if (image.shape.clear_alpha == 2) {
            std::uint32_t const one = 1;
            std::memcpy(&zero.color[3], &one, sizeof one);
        }
        f.cmd_clear_color_image(commands(), image.image, layout_general, &zero, 1, &range);
    } else {
        // A compressed picture cannot be cleared: blocks of zeros are
        // copied into it. Every compressed format here has blocks of 8 or
        // 16 bytes over at least 4 by 4 texels, so 16 bytes a block is enough.
        for (std::uint32_t l = level; l < level + levels; ++l) {
            std::uint32_t const w = std::max(1u, image.shape.width >> l);
            std::uint32_t const h = std::max(1u, image.shape.height >> l);
            std::uint64_t const size = static_cast<std::uint64_t>((w + 3) / 4) * ((h + 3) / 4) * 16;
            Room const zeros = room(size);
            if (!zeros.bytes)
                return;
            std::memset(zeros.bytes, 0, static_cast<std::size_t>(size));
            VkBufferImageCopy const copy { zeros.offset, 0, 0, { aspect_color, l, layer, layers }, { 0, 0, 0 }, { w, h, 1 } };
            f.cmd_copy_buffer_to_image(commands(), zeros.buffer->buffer, image.image, layout_general, 1, &copy);
        }
    }
    barrier();
}

VkFormat Context::kept_format(FormatInfo const& info) const
{
    switch (info.vk) {
    case format_d16_unorm:
        return m_depth16;
    case format_x8_d24_unorm:
        return m_depth24;
    case format_d24_unorm_s8_uint:
        return m_depth24_stencil8;
    case format_d32_sfloat_s8_uint:
        return m_depth32f_stencil8 ? m_depth32f_stencil8 : m_depth24_stencil8;
    case format_s8_uint:
        return m_stencil8;
    default:
        return info.vk;
    }
}

void Context::upload(GpuImage& image, std::uint32_t level, std::uint32_t layer, int x, int y, int z, int width, int height, int depth,
    std::uint8_t const* texels, std::size_t size, bool with_stencil)
{
    if (width <= 0 || height <= 0 || depth <= 0 || size == 0)
        return;
    prepare(image);
    end_pass();
    Room const staged = room(size);
    if (!staged.bytes)
        return;
    std::memcpy(staged.bytes, texels, size);
    DrawingFunctions const& f = m_gpu->vk();
    bool const volume = image.shape.type == image_type_3d;
    auto const w = static_cast<std::uint32_t>(width);
    auto const h = static_cast<std::uint32_t>(height);
    auto const d = static_cast<std::uint32_t>(depth);
    VkImageSubresourceLayers layers { aspect_color, level, volume ? 0 : layer + static_cast<std::uint32_t>(z), volume ? 1 : d };
    VkOffset3D const offset { x, y, volume ? z : 0 };
    VkExtent3D const extent { w, h, volume ? d : 1 };
    VkFlags const aspects = image.shape.aspect;
    if (aspects == aspect_color) {
        VkBufferImageCopy const copy { staged.offset, 0, 0, layers, offset, extent };
        f.cmd_copy_buffer_to_image(commands(), staged.buffer->buffer, image.image, layout_general, 1, &copy);
    } else {
        std::size_t const depth_bytes = static_cast<std::size_t>(w) * h * d * texel_bytes(image.shape.format);
        if (aspects & aspect_depth) {
            layers.aspectMask = aspect_depth;
            VkBufferImageCopy const copy { staged.offset, 0, 0, layers, offset, extent };
            f.cmd_copy_buffer_to_image(commands(), staged.buffer->buffer, image.image, layout_general, 1, &copy);
            if (with_stencil && (aspects & aspect_stencil) && size >= depth_bytes + static_cast<std::size_t>(w) * h * d) {
                // The stencil bytes follow the depth ones; a copy starts
                // on a multiple of four.
                std::size_t const stencil_bytes = static_cast<std::size_t>(w) * h * d;
                Room const stencil = room(stencil_bytes);
                if (!stencil.bytes)
                    return;
                std::memcpy(stencil.bytes, texels + depth_bytes, stencil_bytes);
                layers.aspectMask = aspect_stencil;
                VkBufferImageCopy const second { stencil.offset, 0, 0, layers, offset, extent };
                f.cmd_copy_buffer_to_image(commands(), stencil.buffer->buffer, image.image, layout_general, 1, &second);
            }
        } else {
            layers.aspectMask = aspect_stencil;
            VkBufferImageCopy const copy { staged.offset, 0, 0, layers, offset, extent };
            f.cmd_copy_buffer_to_image(commands(), staged.buffer->buffer, image.image, layout_general, 1, &copy);
        }
    }
    barrier();
}

std::vector<std::uint8_t> Context::download(GpuImage& image, std::uint32_t level, std::uint32_t layer, int x, int y, int width, int height,
    VkFlags aspect)
{
    std::vector<std::uint8_t> out;
    if (width <= 0 || height <= 0)
        return out;
    prepare(image);
    end_pass();
    std::size_t const texel = aspect == aspect_stencil ? 1 : texel_bytes(image.shape.format);
    std::size_t const size = static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * texel;
    std::shared_ptr<GpuBuffer> const buffer = GpuBuffer::make(m_gpu, size, buffer_usage_transfer_dst);
    if (!buffer) {
        error(GL_OUT_OF_MEMORY, "no memory to read pixels back into");
        return out;
    }
    bool const volume = image.shape.type == image_type_3d;
    VkBufferImageCopy const copy { 0, 0, 0, { aspect, level, volume ? 0 : layer, 1 }, { x, y, volume ? static_cast<std::int32_t>(layer) : 0 },
        { static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height), 1 } };
    m_gpu->vk().cmd_copy_image_to_buffer(commands(), image.image, layout_general, buffer->buffer, 1, &copy);
    if (!submit())
        return out;
    out.assign(buffer->mapped, buffer->mapped + size);
    return out;
}

// --- The drawing buffer, shown --------------------------------------------------------

DrawingBufferView Context::drawing_buffer()
{
    resolve_drawing_buffer();
    DrawingBufferView view;
    if (m_color) {
        view.image = m_color->image;
        view.memory = m_color->memory;
        view.format = m_color->shape.format;
    }
    view.width = m_buffer_width;
    view.height = m_buffer_height;
    view.changed = m_changed;
    return view;
}

bool Context::read_drawing_buffer(std::uint8_t* rgba, bool premultiply)
{
    if (lost() || !m_color)
        return false;
    resolve_drawing_buffer();
    std::vector<std::uint8_t> const texels = download(*m_color, 0, 0, 0, 0, m_buffer_width, m_buffer_height, aspect_color);
    if (texels.empty())
        return false;
    auto const w = static_cast<std::size_t>(m_buffer_width);
    auto const h = static_cast<std::size_t>(m_buffer_height);
    bool const has = m_attributes.alpha;
    bool const multiply = has && premultiply && !m_attributes.premultiplied_alpha;
    bool const divide = has && !premultiply && m_attributes.premultiplied_alpha;
    for (std::size_t y = 0; y < h; ++y) {
        // GL's first row is the bottom one.
        std::uint8_t const* in = texels.data() + (h - 1 - y) * w * 4;
        std::uint8_t* to = rgba + y * w * 4;
        if (!multiply && !divide && has) {
            std::memcpy(to, in, w * 4);
            if (premultiply) {
                // A page that says its colors are premultiplied may still
                // write ones greater than their alpha: they are held to it.
                for (std::size_t i = 0; i < w * 4; i += 4) {
                    std::uint8_t const a = to[i + 3];
                    to[i] = std::min(to[i], a);
                    to[i + 1] = std::min(to[i + 1], a);
                    to[i + 2] = std::min(to[i + 2], a);
                }
            }
            continue;
        }
        for (std::size_t i = 0; i < w * 4; i += 4) {
            unsigned const a = has ? in[i + 3] : 255u;
            for (std::size_t c = 0; c < 3; ++c) {
                unsigned const value = in[i + c];
                if (multiply)
                    to[i + c] = static_cast<std::uint8_t>((value * a + 127) / 255);
                else if (divide)
                    to[i + c] = a == 0 ? 0 : static_cast<std::uint8_t>(std::min(255u, (value * 255 + a / 2) / a));
                else
                    to[i + c] = static_cast<std::uint8_t>(value);
            }
            to[i + 3] = static_cast<std::uint8_t>(a);
        }
    }
    return true;
}

}
