#include "gpu/vulkan/Compositor.h"

#include "gpu/Shaders.h"
#include "gpu/raster/DrawnPicture.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#ifdef __linux__
#include <unistd.h>
#endif

namespace sashfold::gpu::vulkan {

using namespace vk;

namespace {

// Memory handed over by file descriptor is Linux's: elsewhere there is none
// to take.
int duplicate_descriptor(int descriptor)
{
#ifdef __linux__
    return ::dup(descriptor);
#else
    static_cast<void>(descriptor);
    return -1;
#endif
}

void close_descriptor(int descriptor)
{
#ifdef __linux__
    ::close(descriptor);
#else
    static_cast<void>(descriptor);
#endif
}

// Every target and what is drawn into it: blue, green, red, alpha in
// memory, as the display server's XRGB8888 has them. Textures are the
// bitmaps' own bytes: red, green, blue, alpha.
constexpr VkFormat target_format = format_b8g8r8a8_unorm;
constexpr VkFormat texture_format = format_r8g8b8a8_unorm;
constexpr std::uint32_t sets_per_pool = 256;
// How long the GPU is given for a frame before it is taken to be stuck.
constexpr std::uint64_t frame_patience_ns = 2'000'000'000;

VkImageSubresourceRange const whole_color { aspect_color, 0, 1, 0, 1 };

// What reads or writes a picture in a layout, and the stage that does.
struct LayoutUse {
    VkFlags access;
    VkFlags stage;
};

LayoutUse use_of(std::int32_t layout, bool is_source)
{
    switch (layout) {
    case layout_color_attachment:
        return { access_color_attachment_write, stage_color_attachment_output };
    case layout_transfer_src:
        return { access_transfer_read, stage_transfer };
    case layout_transfer_dst:
        return { access_transfer_write, stage_transfer };
    case layout_shader_read_only:
        return { access_shader_read, stage_fragment_shader };
    default: // undefined, or general: nothing of this device's touches it
        return { 0, is_source ? stage_top_of_pipe : stage_bottom_of_pipe };
    }
}

void barrier(Functions const& f, VkCommandBuffer commands, VkImage image, std::int32_t from, std::int32_t to,
    std::uint32_t from_family = queue_family_ignored, std::uint32_t to_family = queue_family_ignored)
{
    LayoutUse const before = use_of(from, true);
    LayoutUse const after = use_of(to, false);
    VkImageMemoryBarrier const change { st::image_memory_barrier, nullptr, before.access, after.access, from, to, from_family, to_family,
        image, whole_color };
    f.cmd_pipeline_barrier(commands, before.stage, after.stage, 0, 0, nullptr, 0, nullptr, 1, &change);
}

}

struct Compositor::Target {
    VkImage image = 0;
    VkDeviceMemory memory = 0;
    VkImageView view = 0;
    VkFramebuffer framebuffer = 0;
    int width = 0;
    int height = 0;
    bool exported = false;
    std::int32_t layout = layout_undefined;
    bool with_display = false; // handed over to who shows it
};

Compositor::Compositor(std::unique_ptr<Device> device)
    : m_device(std::move(device))
    , m_vk(m_device->vk())
{
}

std::unique_ptr<Compositor> Compositor::create(std::unique_ptr<Device> device, std::string& error)
{
    std::unique_ptr<Compositor> compositor(new Compositor(std::move(device)));
    if (!compositor->start(error)) {
        if (error.empty())
            error = compositor->m_error;
        return nullptr;
    }
    return compositor;
}

bool Compositor::fail(char const* what, VkResult result)
{
    m_error = what;
    if (result != success)
        m_error += " (Vulkan result " + std::to_string(result) + ")";
    if (result == error_device_lost)
        m_lost = true;
    return false;
}

bool Compositor::start(std::string& error)
{
    VkDevice const device = m_device->device();
    VkCommandPoolCreateInfo const pool { st::command_pool_create_info, nullptr, command_pool_reset_command_buffer, m_device->queue_family() };
    if (VkResult const r = m_vk.create_command_pool(device, &pool, nullptr, &m_pool); r != success)
        return fail("no command pool", r);
    VkCommandBufferAllocateInfo const commands { st::command_buffer_allocate_info, nullptr, m_pool, command_buffer_level_primary, 1 };
    if (VkResult const r = m_vk.allocate_command_buffers(device, &commands, &m_commands); r != success)
        return fail("no command buffer", r);
    VkFenceCreateInfo const fence { st::fence_create_info, nullptr, 0 };
    if (VkResult const r = m_vk.create_fence(device, &fence, nullptr, &m_fence); r != success)
        return fail("no fence", r);

    // One color attachment, cleared at the start and kept at the end; the
    // layouts around the pass are moved by hand (move_target).
    VkAttachmentDescription const attachment { 0, target_format, sample_count_1, load_op_clear, store_op_store, load_op_dont_care,
        store_op_dont_care, layout_color_attachment, layout_color_attachment };
    VkAttachmentReference const color { 0, layout_color_attachment };
    VkSubpassDescription const subpass { 0, bind_point_graphics, 0, nullptr, 1, &color, nullptr, nullptr, 0, nullptr };
    VkRenderPassCreateInfo const pass { st::render_pass_create_info, nullptr, 0, 1, &attachment, 1, &subpass, 0, nullptr };
    if (VkResult const r = m_vk.create_render_pass(device, &pass, nullptr, &m_pass); r != success)
        return fail("no render pass", r);

    // A layer is drawn at one pixel of its picture to one of the frame:
    // the nearest one is the one.
    VkSamplerCreateInfo const sampler { st::sampler_create_info, nullptr, 0, filter_nearest, filter_nearest, mipmap_nearest,
        address_clamp_to_edge, address_clamp_to_edge, address_clamp_to_edge, 0, 0, 1, 0, 0, 0, 0, 0, 0 };
    if (VkResult const r = m_vk.create_sampler(device, &sampler, nullptr, &m_sampler); r != success)
        return fail("no sampler", r);
    // A layer that is scaled reads between the pixels, to the edge and no
    // further.
    VkSamplerCreateInfo const smooth { st::sampler_create_info, nullptr, 0, filter_linear, filter_linear, mipmap_nearest,
        address_clamp_to_edge, address_clamp_to_edge, address_clamp_to_edge, 0, 0, 1, 0, 0, 0, 0, 0, 0 };
    if (VkResult const r = m_vk.create_sampler(device, &smooth, nullptr, &m_smooth_sampler); r != success)
        return fail("no sampler", r);
    VkDescriptorSetLayoutBinding const binding { 0, descriptor_combined_image_sampler, 1, shader_stage_fragment, nullptr };
    VkDescriptorSetLayoutCreateInfo const set_layout { st::descriptor_set_layout_create_info, nullptr, 0, 1, &binding };
    if (VkResult const r = m_vk.create_descriptor_set_layout(device, &set_layout, nullptr, &m_set_layout); r != success)
        return fail("no descriptor set layout", r);
    VkPushConstantRange const constants { shader_stage_vertex | shader_stage_fragment, 0, sizeof(QuadConstants) };
    VkPipelineLayoutCreateInfo const layout { st::pipeline_layout_create_info, nullptr, 0, 1, &m_set_layout, 1, &constants };
    if (VkResult const r = m_vk.create_pipeline_layout(device, &layout, nullptr, &m_layout); r != success)
        return fail("no pipeline layout", r);

    auto const shader = [&](std::vector<std::uint32_t> const& words, VkShaderModule& into) {
        VkShaderModuleCreateInfo const info { st::shader_module_create_info, nullptr, 0, words.size() * sizeof(std::uint32_t), words.data() };
        return m_vk.create_shader_module(device, &info, nullptr, &into) == success;
    };
    if (!shader(quad_vertex_shader(), m_vertex) || !shader(picture_fragment_shader(), m_picture) || !shader(fill_fragment_shader(), m_fill))
        return fail("a shader was refused");
    m_copy_pipeline = make_pipeline(m_vertex, m_picture, m_layout, false);
    m_blend_pipeline = make_pipeline(m_vertex, m_picture, m_layout, true);
    m_fill_pipeline = make_pipeline(m_vertex, m_fill, m_layout, true);
    if (!m_copy_pipeline || !m_blend_pipeline || !m_fill_pipeline)
        return fail("a pipeline was refused");

    // A decoded video frame: luma and the color differences, each read
    // between its pixels.
    VkDescriptorSetLayoutBinding const planes[2] = {
        { 0, descriptor_combined_image_sampler, 1, shader_stage_fragment, nullptr },
        { 1, descriptor_combined_image_sampler, 1, shader_stage_fragment, nullptr },
    };
    VkDescriptorSetLayoutCreateInfo const yuv_set_layout { st::descriptor_set_layout_create_info, nullptr, 0, 2, planes };
    if (VkResult const r = m_vk.create_descriptor_set_layout(device, &yuv_set_layout, nullptr, &m_yuv_set_layout); r != success)
        return fail("no descriptor set layout", r);
    VkPushConstantRange const yuv_constants { shader_stage_vertex | shader_stage_fragment, 0, sizeof(YuvConstants) };
    VkPipelineLayoutCreateInfo const yuv_layout { st::pipeline_layout_create_info, nullptr, 0, 1, &m_yuv_set_layout, 1, &yuv_constants };
    if (VkResult const r = m_vk.create_pipeline_layout(device, &yuv_layout, nullptr, &m_yuv_layout); r != success)
        return fail("no pipeline layout", r);
    if (!shader(yuv_fragment_shader(), m_yuv))
        return fail("a shader was refused");
    m_yuv_pipeline = make_pipeline(m_vertex, m_yuv, m_yuv_layout, false);
    if (!m_yuv_pipeline)
        return fail("a pipeline was refused");

    // A picture drawn as a plane: read at its nearest pixel, transparent
    // past its edges (the shader mixes the four around a point itself).
    VkSamplerCreateInfo const edged { st::sampler_create_info, nullptr, 0, filter_nearest, filter_nearest, mipmap_nearest,
        address_clamp_to_border, address_clamp_to_border, address_clamp_to_border, 0, 0, 1, 0, 0, 0, 0, 0, 0 };
    if (VkResult const r = m_vk.create_sampler(device, &edged, nullptr, &m_edged_sampler); r != success)
        return fail("no sampler", r);
    VkPushConstantRange const plane_constants { shader_stage_vertex | shader_stage_fragment, 0, sizeof(PlaneConstants) };
    VkPipelineLayoutCreateInfo const plane_layout { st::pipeline_layout_create_info, nullptr, 0, 1, &m_set_layout, 1, &plane_constants };
    if (VkResult const r = m_vk.create_pipeline_layout(device, &plane_layout, nullptr, &m_plane_layout); r != success)
        return fail("no pipeline layout", r);
    if (!shader(plane_vertex_shader(), m_plane_vertex) || !shader(plane_fragment_shader(), m_plane))
        return fail("a shader was refused");
    m_plane_pipeline = make_pipeline(m_plane_vertex, m_plane, m_plane_layout, true, true);
    if (!m_plane_pipeline)
        return fail("a pipeline was refused");
    static_cast<void>(error);
    return true;
}

VkPipeline Compositor::make_pipeline(VkShaderModule vertex, VkShaderModule fragment, VkPipelineLayout layout, bool blend, bool premultiplied)
{
    VkPipelineShaderStageCreateInfo const stages[2] = {
        { st::pipeline_shader_stage_create_info, nullptr, 0, shader_stage_vertex, vertex, "main", nullptr },
        { st::pipeline_shader_stage_create_info, nullptr, 0, shader_stage_fragment, fragment, "main", nullptr },
    };
    VkPipelineVertexInputStateCreateInfo const input { st::pipeline_vertex_input_state_create_info, nullptr, 0, 0, nullptr, 0, nullptr };
    VkPipelineInputAssemblyStateCreateInfo const assembly { st::pipeline_input_assembly_state_create_info, nullptr, 0, topology_triangle_strip, 0 };
    VkPipelineViewportStateCreateInfo const viewport { st::pipeline_viewport_state_create_info, nullptr, 0, 1, nullptr, 1, nullptr };
    VkPipelineRasterizationStateCreateInfo const raster { st::pipeline_rasterization_state_create_info, nullptr, 0, 0, 0, polygon_fill,
        cull_none, front_face_counter_clockwise, 0, 0, 0, 0, 1 };
    VkPipelineMultisampleStateCreateInfo const samples { st::pipeline_multisample_state_create_info, nullptr, 0, sample_count_1, 0, 0,
        nullptr, 0, 0 };
    // Laid over by the layer's alpha (which a premultiplied color has in
    // it already); the frame under it stays opaque.
    VkPipelineColorBlendAttachmentState const attachment { blend ? 1u : 0u, premultiplied ? blend_one : blend_src_alpha,
        blend_one_minus_src_alpha, blend_op_add, blend_one, blend_one_minus_src_alpha, blend_op_add, color_write_all };
    VkPipelineColorBlendStateCreateInfo const blending { st::pipeline_color_blend_state_create_info, nullptr, 0, 0, 0, 1, &attachment,
        { 0, 0, 0, 0 } };
    std::int32_t const dynamic_states[2] = { dynamic_viewport, dynamic_scissor };
    VkPipelineDynamicStateCreateInfo const dynamic { st::pipeline_dynamic_state_create_info, nullptr, 0, 2, dynamic_states };
    VkGraphicsPipelineCreateInfo const info { st::graphics_pipeline_create_info, nullptr, 0, 2, stages, &input, &assembly, nullptr, &viewport,
        &raster, &samples, nullptr, &blending, &dynamic, layout, m_pass, 0, 0, -1 };
    VkPipeline pipeline = 0;
    if (m_vk.create_graphics_pipelines(m_device->device(), 0, 1, &info, nullptr, &pipeline) != success)
        return 0;
    return pipeline;
}

bool Compositor::take_shared_pictures()
{
    if (!m_device->identity())
        return false;
    set_shared_picture_taker(m_device->identity());
    m_takes_shared = true;
    return true;
}

Compositor::~Compositor()
{
    if (m_takes_shared && shared_picture_taker() == m_device->identity())
        set_shared_picture_taker(std::nullopt);
    VkDevice const device = m_device->device();
    m_device->wait_idle();
    for (auto& [bitmap, texture] : m_textures)
        release_texture(texture);
    while (!m_targets.empty())
        destroy_target(m_targets.back().get());
    release_buffer(m_staging);
    release_buffer(m_readback);
    for (VkDescriptorPool const pool : m_pools)
        m_vk.destroy_descriptor_pool(device, pool, nullptr);
    for (VkPipeline const pipeline : { m_copy_pipeline, m_blend_pipeline, m_fill_pipeline, m_yuv_pipeline, m_plane_pipeline }) {
        if (pipeline)
            m_vk.destroy_pipeline(device, pipeline, nullptr);
    }
    for (VkShaderModule const module : { m_vertex, m_picture, m_fill, m_yuv, m_plane_vertex, m_plane }) {
        if (module)
            m_vk.destroy_shader_module(device, module, nullptr);
    }
    if (m_edged_sampler)
        m_vk.destroy_sampler(device, m_edged_sampler, nullptr);
    for (VkPipelineLayout const layout : { m_layout, m_yuv_layout, m_plane_layout }) {
        if (layout)
            m_vk.destroy_pipeline_layout(device, layout, nullptr);
    }
    for (VkDescriptorSetLayout const layout : { m_set_layout, m_yuv_set_layout }) {
        if (layout)
            m_vk.destroy_descriptor_set_layout(device, layout, nullptr);
    }
    if (m_sampler)
        m_vk.destroy_sampler(device, m_sampler, nullptr);
    if (m_smooth_sampler)
        m_vk.destroy_sampler(device, m_smooth_sampler, nullptr);
    if (m_pass)
        m_vk.destroy_render_pass(device, m_pass, nullptr);
    if (m_fence)
        m_vk.destroy_fence(device, m_fence, nullptr);
    if (m_pool)
        m_vk.destroy_command_pool(device, m_pool, nullptr);
}

// --- Buffers the processor writes or reads -------------------------------

bool Compositor::ensure_buffer(Buffer& buffer, std::uint64_t size, VkFlags usage)
{
    if (buffer.size >= size)
        return true;
    release_buffer(buffer);
    VkDevice const device = m_device->device();
    // Grown in steps of a megabyte, so a window dragged larger does not
    // make a new one at every size.
    std::uint64_t const rounded = (size + 0xfffff) & ~std::uint64_t { 0xfffff };
    VkBufferCreateInfo const info { st::buffer_create_info, nullptr, 0, rounded, usage, sharing_exclusive, 0, nullptr };
    if (VkResult const r = m_vk.create_buffer(device, &info, nullptr, &buffer.buffer); r != success)
        return fail("no buffer", r);
    VkMemoryRequirements needs {};
    m_vk.get_buffer_memory_requirements(device, buffer.buffer, &needs);
    std::optional<std::uint32_t> const type = m_device->memory_type(needs.memoryTypeBits, memory_host_visible | memory_host_coherent);
    if (!type)
        return fail("no memory the processor can reach");
    VkMemoryAllocateInfo const allocation { st::memory_allocate_info, nullptr, needs.size, *type };
    if (VkResult const r = m_vk.allocate_memory(device, &allocation, nullptr, &buffer.memory); r != success)
        return fail("no memory for a buffer", r);
    if (VkResult const r = m_vk.bind_buffer_memory(device, buffer.buffer, buffer.memory, 0); r != success)
        return fail("a buffer's memory would not bind", r);
    if (VkResult const r = m_vk.map_memory(device, buffer.memory, 0, rounded, 0, &buffer.mapped); r != success)
        return fail("a buffer would not map", r);
    buffer.size = rounded;
    return true;
}

void Compositor::release_buffer(Buffer& buffer)
{
    VkDevice const device = m_device->device();
    if (buffer.buffer)
        m_vk.destroy_buffer(device, buffer.buffer, nullptr);
    if (buffer.memory)
        m_vk.free_memory(device, buffer.memory, nullptr); // unmaps it
    buffer = Buffer {};
}

// --- Textures -------------------------------------------------------------

namespace {

std::uint64_t bytes_of(int width, int height, int chroma_width, int chroma_height, bool yuv)
{
    std::uint64_t const picture = static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height);
    return yuv ? picture + static_cast<std::uint64_t>(chroma_width) * static_cast<std::uint64_t>(chroma_height) * 2u : picture * 4u;
}

}

// A picture of the device's to be read by a shader, with its memory and a
// view of it.
bool Compositor::make_image(VkFormat format, int width, int height, VkImage& image, VkDeviceMemory& memory, VkImageView& view)
{
    VkDevice const device = m_device->device();
    VkImageCreateInfo const info { st::image_create_info, nullptr, 0, image_type_2d, format,
        { static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height), 1 }, 1, 1, sample_count_1, tiling_optimal,
        image_usage_sampled | image_usage_transfer_dst, sharing_exclusive, 0, nullptr, layout_undefined };
    if (VkResult const r = m_vk.create_image(device, &info, nullptr, &image); r != success)
        return fail("no texture", r);
    VkMemoryRequirements needs {};
    m_vk.get_image_memory_requirements(device, image, &needs);
    std::optional<std::uint32_t> type = m_device->memory_type(needs.memoryTypeBits, memory_device_local);
    if (!type)
        type = m_device->memory_type(needs.memoryTypeBits, 0);
    if (!type)
        return fail("no memory for a texture");
    VkMemoryAllocateInfo const allocation { st::memory_allocate_info, nullptr, needs.size, *type };
    if (VkResult const r = m_vk.allocate_memory(device, &allocation, nullptr, &memory); r != success)
        return fail("no memory for a texture", r);
    if (VkResult const r = m_vk.bind_image_memory(device, image, memory, 0); r != success)
        return fail("a texture's memory would not bind", r);
    VkImageViewCreateInfo const viewed { st::image_view_create_info, nullptr, 0, image, view_type_2d, format, { 0, 0, 0, 0 }, whole_color };
    if (VkResult const r = m_vk.create_image_view(device, &viewed, nullptr, &view); r != success)
        return fail("no view of a texture", r);
    return true;
}

bool Compositor::make_texture(Texture& texture, int width, int height)
{
    if (take_spare(texture, false, width, height, 0, 0))
        return true;
    if (!make_image(texture_format, width, height, texture.image, texture.memory, texture.view))
        return false;
    texture.width = width;
    texture.height = height;
    texture.empty = true;
    ++m_counts.textures;
    m_counts.texture_bytes += bytes_of(width, height, 0, 0, false);
    return make_set(texture, m_sampler, texture.pool, texture.set);
}

bool Compositor::make_yuv_texture(Texture& texture, YuvPicture const& picture)
{
    if (take_spare(texture, true, picture.width, picture.height, picture.chroma_width, picture.chroma_height))
        return true;
    texture.yuv = true;
    if (!make_image(format_r8_unorm, picture.width, picture.height, texture.image, texture.memory, texture.view)
        || !make_image(format_r8g8_unorm, picture.chroma_width, picture.chroma_height, texture.chroma_image, texture.chroma_memory,
            texture.chroma_view))
        return false;
    texture.width = picture.width;
    texture.height = picture.height;
    texture.chroma_width = picture.chroma_width;
    texture.chroma_height = picture.chroma_height;
    texture.empty = true;
    ++m_counts.textures;
    m_counts.texture_bytes += bytes_of(texture.width, texture.height, texture.chroma_width, texture.chroma_height, true);
    return make_set(texture, m_smooth_sampler, texture.pool, texture.set);
}

// A picture another device of this GPU made and exported, made again here
// over the same memory: the same format, size and uses, as sharing memory
// this way requires.
bool Compositor::take_over(SharedPlanes::Plane const& plane, VkFormat format, VkImage& image, VkDeviceMemory& memory, VkImageView& view)
{
    VkDevice const device = m_device->device();
    if (plane.descriptor < 0 || plane.width <= 0 || plane.height <= 0)
        return fail("a shared picture has no memory");
    VkExternalMemoryImageCreateInfo const external { st::external_memory_image_create_info, nullptr, external_memory_opaque_fd };
    VkImageCreateInfo const info { st::image_create_info, &external, 0, image_type_2d, format,
        { static_cast<std::uint32_t>(plane.width), static_cast<std::uint32_t>(plane.height), 1 }, 1, 1, sample_count_1, tiling_optimal,
        image_usage_sampled | image_usage_transfer_src | image_usage_transfer_dst, sharing_exclusive, 0, nullptr, layout_undefined };
    if (VkResult const r = m_vk.create_image(device, &info, nullptr, &image); r != success)
        return fail("no picture over shared memory", r);
    // The allocation takes the descriptor for its own when it succeeds:
    // a copy of the one the planes keep.
    int const descriptor = duplicate_descriptor(plane.descriptor);
    if (descriptor < 0)
        return fail("a shared picture's descriptor could not be copied");
    VkMemoryDedicatedAllocateInfo const dedicated { st::memory_dedicated_allocate_info, nullptr, image, 0 };
    VkImportMemoryFdInfoKHR const imported { st::import_memory_fd_info, &dedicated, external_memory_opaque_fd, descriptor };
    VkMemoryAllocateInfo const allocation { st::memory_allocate_info, &imported, plane.allocation_size, plane.memory_type };
    if (VkResult const r = m_vk.allocate_memory(device, &allocation, nullptr, &memory); r != success) {
        close_descriptor(descriptor);
        return fail("shared memory was not taken over", r);
    }
    if (VkResult const r = m_vk.bind_image_memory(device, image, memory, 0); r != success)
        return fail("shared memory would not bind", r);
    VkImageViewCreateInfo const viewed { st::image_view_create_info, nullptr, 0, image, view_type_2d, format, { 0, 0, 0, 0 }, whole_color };
    if (VkResult const r = m_vk.create_image_view(device, &viewed, nullptr, &view); r != success)
        return fail("no view of a shared picture", r);
    return true;
}

bool Compositor::make_shared_texture(Texture& texture, SharedPlanes const& planes)
{
    texture.yuv = true;
    texture.shared = true;
    if (!take_over(planes.luma, format_r8_unorm, texture.image, texture.memory, texture.view)
        || !take_over(planes.chroma, format_r8g8_unorm, texture.chroma_image, texture.chroma_memory, texture.chroma_view))
        return false;
    texture.width = planes.luma.width;
    texture.height = planes.luma.height;
    texture.chroma_width = planes.chroma.width;
    texture.chroma_height = planes.chroma.height;
    texture.empty = false;
    ++m_counts.textures;
    return make_set(texture, m_smooth_sampler, texture.pool, texture.set);
}

// A texture of the same shape whose picture is gone, taken over in place of
// making one: a video shows a new picture of one size many times a second,
// and each would otherwise be a new picture of the device's and its memory.
bool Compositor::take_spare(Texture& into, bool yuv, int width, int height, int chroma_width, int chroma_height)
{
    for (auto it = m_textures.begin(); it != m_textures.end(); ++it) {
        Texture& spare = it->second;
        if (&spare == &into || !spare.image || spare.shared || spare.used == m_counts.frames || !spare.owner.expired())
            continue;
        if (spare.yuv != yuv || spare.width != width || spare.height != height || spare.chroma_width != chroma_width
            || spare.chroma_height != chroma_height)
            continue;
        into = spare;
        into.owner.reset();
        into.version = 0;
        into.used = 0;
        into.empty = true; // what it holds is another picture's
        m_textures.erase(it);
        return true;
    }
    return false;
}

// A descriptor set that reads the texture through the sampler, from the last
// pool or a new one.
bool Compositor::make_set(Texture const& texture, VkSampler sampler, VkDescriptorPool& pool, VkDescriptorSet& set)
{
    VkDevice const device = m_device->device();
    VkDescriptorSetLayout const layout = texture.yuv ? m_yuv_set_layout : m_set_layout;
    set = 0;
    for (int attempt = 0; attempt < 2 && !set; ++attempt) {
        if (attempt == 1 || m_pools.empty()) {
            // Room for every set to be a video frame's, which reads two.
            VkDescriptorPoolSize const size { descriptor_combined_image_sampler, sets_per_pool * 2 };
            VkDescriptorPoolCreateInfo const info { st::descriptor_pool_create_info, nullptr, descriptor_pool_free_descriptor_set,
                sets_per_pool, 1, &size };
            VkDescriptorPool made = 0;
            if (VkResult const r = m_vk.create_descriptor_pool(device, &info, nullptr, &made); r != success)
                return fail("no descriptor pool", r);
            m_pools.push_back(made);
        }
        VkDescriptorSetAllocateInfo const allocation { st::descriptor_set_allocate_info, nullptr, m_pools.back(), 1, &layout };
        if (m_vk.allocate_descriptor_sets(device, &allocation, &set) == success)
            pool = m_pools.back();
        else
            set = 0;
    }
    if (!set)
        return fail("no descriptor set");
    VkDescriptorImageInfo const images[2] = {
        { sampler, texture.view, layout_shader_read_only },
        { sampler, texture.chroma_view, layout_shader_read_only },
    };
    VkWriteDescriptorSet const writes[2] = {
        { st::write_descriptor_set, nullptr, set, 0, 0, 1, descriptor_combined_image_sampler, &images[0], nullptr, nullptr },
        { st::write_descriptor_set, nullptr, set, 1, 0, 1, descriptor_combined_image_sampler, &images[1], nullptr, nullptr },
    };
    m_vk.update_descriptor_sets(device, texture.yuv ? 2 : 1, writes, 0, nullptr);
    return true;
}

void Compositor::release_texture(Texture& texture)
{
    VkDevice const device = m_device->device();
    if (texture.set)
        m_vk.free_descriptor_sets(device, texture.pool, 1, &texture.set);
    if (texture.smooth_set)
        m_vk.free_descriptor_sets(device, texture.smooth_pool, 1, &texture.smooth_set);
    if (texture.edged_set)
        m_vk.free_descriptor_sets(device, texture.edged_pool, 1, &texture.edged_set);
    for (VkImageView const view : { texture.view, texture.chroma_view }) {
        if (view && !texture.lent)
            m_vk.destroy_image_view(device, view, nullptr);
    }
    for (VkImage const image : { texture.image, texture.chroma_image }) {
        if (image)
            m_vk.destroy_image(device, image, nullptr);
    }
    for (VkDeviceMemory const memory : { texture.memory, texture.chroma_memory }) {
        if (memory)
            m_vk.free_memory(device, memory, nullptr);
    }
    if (texture.width > 0 && m_counts.textures > 0) {
        --m_counts.textures;
        if (!texture.shared && !texture.lent)
            m_counts.texture_bytes -= bytes_of(texture.width, texture.height, texture.chroma_width, texture.chroma_height, texture.yuv);
    }
    texture = Texture {};
}

// The texture of a layer's picture, made if this is the first sight of the
// picture; `send_all` when none of what it holds can be kept.
Compositor::Texture* Compositor::texture_for(Layer const& layer, bool& send_all)
{
    // A frame left on this GPU by its decoder is known by the planes it is
    // in, which the decoder lends again and again: taken over once.
    if (!m_refuses_shared && layer.yuv && layer.yuv->on_gpu && m_device->identity() && layer.yuv->on_gpu->device == *m_device->identity()) {
        std::shared_ptr<void const> const planes = layer.yuv->on_gpu;
        Texture& texture = m_textures[planes.get()];
        bool const same = texture.image && texture.shared && !texture.owner.owner_before(planes) && !planes.owner_before(texture.owner);
        if (!same) {
            release_texture(texture);
            if (!make_shared_texture(texture, *layer.yuv->on_gpu)) {
                release_texture(texture);
                m_textures.erase(planes.get());
                return nullptr;
            }
            texture.owner = planes;
        }
        send_all = false;
        return &texture;
    }
    // A picture the page's thread drew on this very device: read where it is.
    if (layer.drawn) {
        std::shared_ptr<raster::OnGpu const> const& there = layer.drawn->on_gpu();
        Texture& texture = m_textures[there.get()];
        bool const same = texture.view && texture.lent && !texture.owner.owner_before(there) && !there.owner_before(texture.owner);
        if (!same) {
            release_texture(texture);
            texture.lent = true;
            texture.view = there->view;
            texture.width = layer.drawn->width();
            texture.height = layer.drawn->height();
            ++m_counts.textures;
            if (!make_set(texture, m_sampler, texture.pool, texture.set)) {
                release_texture(texture);
                m_textures.erase(there.get());
                return nullptr;
            }
            texture.owner = there;
            texture.empty = false;
        }
        send_all = false;
        return &texture;
    }
    std::shared_ptr<void const> const owner = layer.yuv ? std::shared_ptr<void const>(layer.yuv) : std::shared_ptr<void const>(layer.picture);
    bool const yuv = layer.yuv != nullptr;
    int const width = yuv ? layer.yuv->width : layer.picture->width();
    int const height = yuv ? layer.yuv->height : layer.picture->height();
    Texture& texture = m_textures[owner.get()];
    // The same address is another picture when it has another owner or
    // another size: a picture that died and one made where it was.
    bool const same = texture.image && texture.yuv == yuv && texture.width == width && texture.height == height
        && !texture.owner.owner_before(owner) && !owner.owner_before(texture.owner);
    if (!same) {
        release_texture(texture);
        if (!(yuv ? make_yuv_texture(texture, *layer.yuv) : make_texture(texture, width, height))) {
            release_texture(texture);
            m_textures.erase(owner.get());
            return nullptr;
        }
        texture.owner = owner;
    }
    send_all = texture.empty || (!yuv && texture.version != layer.version && layer.changed.is_empty());
    return &texture;
}

// Textures of pictures that are gone and were not drawn this frame.
void Compositor::forget_unused()
{
    for (auto it = m_textures.begin(); it != m_textures.end();) {
        if (it->second.used != m_counts.frames && it->second.owner.expired()) {
            release_texture(it->second);
            it = m_textures.erase(it);
        } else {
            ++it;
        }
    }
}

// --- Targets ----------------------------------------------------------------

bool Compositor::finish_target(Target& target)
{
    VkDevice const device = m_device->device();
    VkImageViewCreateInfo const view { st::image_view_create_info, nullptr, 0, target.image, view_type_2d, target_format, { 0, 0, 0, 0 },
        whole_color };
    if (VkResult const r = m_vk.create_image_view(device, &view, nullptr, &target.view); r != success)
        return fail("no view of a target", r);
    VkFramebufferCreateInfo const framebuffer { st::framebuffer_create_info, nullptr, 0, m_pass, 1, &target.view,
        static_cast<std::uint32_t>(target.width), static_cast<std::uint32_t>(target.height), 1 };
    if (VkResult const r = m_vk.create_framebuffer(device, &framebuffer, nullptr, &target.framebuffer); r != success)
        return fail("no framebuffer", r);
    return true;
}

Compositor::Target* Compositor::make_target(int width, int height)
{
    if (width <= 0 || height <= 0 || static_cast<std::uint32_t>(std::max(width, height)) > m_device->largest_picture()) {
        fail("a target of that size cannot be made");
        return nullptr;
    }
    VkDevice const device = m_device->device();
    auto target = std::make_unique<Target>();
    target->width = width;
    target->height = height;
    Target* const made = target.get();
    m_targets.push_back(std::move(target));
    VkImageCreateInfo const info { st::image_create_info, nullptr, 0, image_type_2d, target_format,
        { static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height), 1 }, 1, 1, sample_count_1, tiling_optimal,
        image_usage_color_attachment | image_usage_transfer_src, sharing_exclusive, 0, nullptr, layout_undefined };
    bool ok = false;
    if (VkResult const r = m_vk.create_image(device, &info, nullptr, &made->image); r != success) {
        fail("no target", r);
    } else {
        VkMemoryRequirements needs {};
        m_vk.get_image_memory_requirements(device, made->image, &needs);
        std::optional<std::uint32_t> type = m_device->memory_type(needs.memoryTypeBits, memory_device_local);
        if (!type)
            type = m_device->memory_type(needs.memoryTypeBits, 0);
        VkMemoryAllocateInfo const allocation { st::memory_allocate_info, nullptr, needs.size, type.value_or(0) };
        if (!type)
            fail("no memory for a target");
        else if (VkResult const r2 = m_vk.allocate_memory(device, &allocation, nullptr, &made->memory); r2 != success)
            fail("no memory for a target", r2);
        else if (VkResult const r3 = m_vk.bind_image_memory(device, made->image, made->memory, 0); r3 != success)
            fail("a target's memory would not bind", r3);
        else
            ok = finish_target(*made);
    }
    if (!ok) {
        destroy_target(made);
        return nullptr;
    }
    return made;
}

std::vector<std::uint64_t> Compositor::exportable_modifiers() const
{
    std::vector<std::uint64_t> modifiers;
    if (!m_device->exports())
        return modifiers;
    VkDrmFormatModifierPropertiesListEXT list { st::drm_format_modifier_properties_list, nullptr, 0, nullptr };
    VkFormatProperties2 properties { st::format_properties_2, &list, {} };
    m_vk.get_physical_device_format_properties2(m_device->physical(), target_format, &properties);
    std::vector<VkDrmFormatModifierPropertiesEXT> each(list.drmFormatModifierCount);
    list.pDrmFormatModifierProperties = each.data();
    m_vk.get_physical_device_format_properties2(m_device->physical(), target_format, &properties);
    each.resize(list.drmFormatModifierCount);
    for (VkDrmFormatModifierPropertiesEXT const& one : each) {
        if (!(one.drmFormatModifierTilingFeatures & format_feature_color_attachment))
            continue;
        // Drawn into, read back, and its memory exportable as a dmabuf.
        VkPhysicalDeviceImageDrmFormatModifierInfoEXT const modifier { st::physical_device_image_drm_format_modifier_info, nullptr,
            one.drmFormatModifier, sharing_exclusive, 0, nullptr };
        VkPhysicalDeviceExternalImageFormatInfo const external { st::physical_device_external_image_format_info, &modifier,
            external_memory_dma_buf };
        VkPhysicalDeviceImageFormatInfo2 const asked { st::physical_device_image_format_info_2, &external, target_format, image_type_2d,
            tiling_drm_format_modifier, image_usage_color_attachment | image_usage_transfer_src, 0 };
        VkExternalImageFormatProperties exported { st::external_image_format_properties, nullptr, {} };
        VkImageFormatProperties2 answer { st::image_format_properties_2, &exported, {} };
        if (m_vk.get_physical_device_image_format_properties2(m_device->physical(), &asked, &answer) != success)
            continue;
        if (!(exported.externalMemoryProperties.externalMemoryFeatures & external_memory_feature_exportable))
            continue;
        modifiers.push_back(one.drmFormatModifier);
    }
    return modifiers;
}

Compositor::Target* Compositor::make_exported_target(int width, int height, std::span<std::uint64_t const> modifiers, Exported& exported)
{
    if (!m_device->exports()) {
        fail("this device exports nothing");
        return nullptr;
    }
    if (width <= 0 || height <= 0 || static_cast<std::uint32_t>(std::max(width, height)) > m_device->largest_picture()) {
        fail("a target of that size cannot be made");
        return nullptr;
    }
    // What both sides can do.
    std::vector<std::uint64_t> usable;
    for (std::uint64_t const ours : exportable_modifiers()) {
        if (std::find(modifiers.begin(), modifiers.end(), ours) != modifiers.end())
            usable.push_back(ours);
    }
    if (usable.empty()) {
        fail("the display server takes no layout this device can export");
        return nullptr;
    }
    VkDevice const device = m_device->device();
    auto target = std::make_unique<Target>();
    target->width = width;
    target->height = height;
    target->exported = true;
    Target* const made = target.get();
    m_targets.push_back(std::move(target));

    VkImageDrmFormatModifierListCreateInfoEXT const among { st::image_drm_format_modifier_list_create_info, nullptr,
        static_cast<std::uint32_t>(usable.size()), usable.data() };
    VkExternalMemoryImageCreateInfo const external { st::external_memory_image_create_info, &among, external_memory_dma_buf };
    VkImageCreateInfo const info { st::image_create_info, &external, 0, image_type_2d, target_format,
        { static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height), 1 }, 1, 1, sample_count_1, tiling_drm_format_modifier,
        image_usage_color_attachment | image_usage_transfer_src, sharing_exclusive, 0, nullptr, layout_undefined };
    auto const give_up = [&](char const* what, VkResult result = success) {
        fail(what, result);
        destroy_target(made);
        return nullptr;
    };
    if (VkResult const r = m_vk.create_image(device, &info, nullptr, &made->image); r != success)
        return give_up("no exported target", r);
    VkMemoryRequirements needs {};
    m_vk.get_image_memory_requirements(device, made->image, &needs);
    std::optional<std::uint32_t> type = m_device->memory_type(needs.memoryTypeBits, memory_device_local);
    if (!type)
        type = m_device->memory_type(needs.memoryTypeBits, 0);
    if (!type)
        return give_up("no memory for an exported target");
    // Memory of its own: what some drivers demand of a picture they export.
    VkMemoryDedicatedAllocateInfo const dedicated { st::memory_dedicated_allocate_info, nullptr, made->image, 0 };
    VkExportMemoryAllocateInfo const exporting { st::export_memory_allocate_info, &dedicated, external_memory_dma_buf };
    VkMemoryAllocateInfo const allocation { st::memory_allocate_info, &exporting, needs.size, *type };
    if (VkResult const r = m_vk.allocate_memory(device, &allocation, nullptr, &made->memory); r != success)
        return give_up("no memory for an exported target", r);
    if (VkResult const r = m_vk.bind_image_memory(device, made->image, made->memory, 0); r != success)
        return give_up("an exported target's memory would not bind", r);

    // Which layout the driver took, and where its planes are.
    VkImageDrmFormatModifierPropertiesEXT taken { st::image_drm_format_modifier_properties, nullptr, 0 };
    if (VkResult const r = m_vk.get_image_drm_format_modifier_properties(device, made->image, &taken); r != success)
        return give_up("the target's layout is not known", r);
    std::uint32_t planes = 1;
    {
        VkDrmFormatModifierPropertiesListEXT list { st::drm_format_modifier_properties_list, nullptr, 0, nullptr };
        VkFormatProperties2 properties { st::format_properties_2, &list, {} };
        m_vk.get_physical_device_format_properties2(m_device->physical(), target_format, &properties);
        std::vector<VkDrmFormatModifierPropertiesEXT> each(list.drmFormatModifierCount);
        list.pDrmFormatModifierProperties = each.data();
        m_vk.get_physical_device_format_properties2(m_device->physical(), target_format, &properties);
        each.resize(list.drmFormatModifierCount);
        for (VkDrmFormatModifierPropertiesEXT const& one : each) {
            if (one.drmFormatModifier == taken.drmFormatModifier)
                planes = std::clamp<std::uint32_t>(one.drmFormatModifierPlaneCount, 1, 4);
        }
    }
    exported = Exported {};
    exported.modifier = taken.drmFormatModifier;
    for (std::uint32_t plane = 0; plane < planes; ++plane) {
        VkImageSubresource const which { aspect_memory_plane_0 << plane, 0, 0 };
        VkSubresourceLayout where {};
        m_vk.get_image_subresource_layout(device, made->image, &which, &where);
        exported.planes.push_back(Plane { static_cast<std::uint32_t>(where.offset), static_cast<std::uint32_t>(where.rowPitch) });
    }
    VkMemoryGetFdInfoKHR const get { st::memory_get_fd_info, nullptr, made->memory, external_memory_dma_buf };
    if (VkResult const r = m_vk.get_memory_fd(device, &get, &exported.descriptor); r != success)
        return give_up("the target's memory would not export", r);
    if (!finish_target(*made)) {
        destroy_target(made);
        return nullptr;
    }
    return made;
}

void Compositor::destroy_target(Target* target)
{
    auto const found = std::find_if(m_targets.begin(), m_targets.end(), [target](auto const& one) { return one.get() == target; });
    if (found == m_targets.end())
        return;
    VkDevice const device = m_device->device();
    m_device->wait_idle();
    if (target->framebuffer)
        m_vk.destroy_framebuffer(device, target->framebuffer, nullptr);
    if (target->view)
        m_vk.destroy_image_view(device, target->view, nullptr);
    if (target->image)
        m_vk.destroy_image(device, target->image, nullptr);
    if (target->memory)
        m_vk.free_memory(device, target->memory, nullptr);
    m_targets.erase(found);
}

// A target into another layout, taken back from who shows it or handed to
// them. What it held is kept only between layouts that are both known.
void Compositor::move_target(Target& target, std::int32_t layout, bool to_display)
{
    bool const hands = m_device->hands_over();
    std::uint32_t from_family = queue_family_ignored;
    std::uint32_t to_family = queue_family_ignored;
    if (hands && target.with_display && !to_display) {
        from_family = queue_family_foreign;
        to_family = m_device->queue_family();
    } else if (hands && !target.with_display && to_display) {
        from_family = m_device->queue_family();
        to_family = queue_family_foreign;
    }
    barrier(m_vk, m_commands, target.image, target.layout, layout, from_family, to_family);
    target.layout = layout;
    target.with_display = to_display;
}

bool Compositor::submit_and_wait()
{
    VkDevice const device = m_device->device();
    if (VkResult const r = m_vk.end_command_buffer(m_commands); r != success)
        return fail("the frame's commands were refused", r);
    VkSubmitInfo const submit { st::submit_info, nullptr, 0, nullptr, nullptr, 1, &m_commands, 0, nullptr };
    if (VkResult const r = m_device->submit(submit, m_fence); r != success)
        return fail("the frame was not taken", r);
    VkResult const waited = m_vk.wait_for_fences(device, 1, &m_fence, 1, frame_patience_ns);
    if (waited != success) {
        m_lost = true; // a GPU that does not answer is not waited for again
        return fail("the GPU did not finish the frame", waited);
    }
    m_vk.reset_fences(device, 1, &m_fence);
    return true;
}

bool Compositor::render(FramePlan const& whole_plan, Target& target)
{
    // A page's picture drawn on another device than this is taken as the
    // processor has it.
    auto const elsewhere = [this](Layer const& layer) {
        return layer.drawn && (!layer.drawn->on_gpu() || layer.drawn->on_gpu()->device != m_device.get() || layer.transform || !layer.dest.is_empty());
    };
    std::optional<FramePlan> fetched;
    if (std::any_of(whole_plan.layers.begin(), whole_plan.layers.end(), elsewhere)) {
        fetched = whole_plan;
        for (Layer& layer : fetched->layers) {
            if (!elsewhere(layer))
                continue;
            layer.picture = layer.drawn->software();
            layer.drawn = nullptr;
        }
    }
    FramePlan const& plan = fetched ? *fetched : whole_plan;
    auto const started = std::chrono::steady_clock::now();
    if (m_lost)
        return false;
    if (plan.width != target.width || plan.height != target.height)
        return fail("the plan is not the target's size");
    ++m_counts.frames;

    Rect const frame { 0, 0, plan.width, plan.height };
    auto const overlap = [](Rect const& a, Rect const& b) {
        int const x0 = std::max(a.x, b.x);
        int const y0 = std::max(a.y, b.y);
        return Rect { x0, y0, std::min(a.right(), b.right()) - x0, std::min(a.bottom(), b.bottom()) - y0 };
    };

    // What is drawn, and what of it has to be sent first.
    struct Drawn {
        Layer const* layer;
        Texture* texture;
        Rect scissor;
    };
    // Bytes to send: `part` of a picture of the device's, from rows `pitch`
    // bytes apart on the processor, each pixel `pixel_bytes` long.
    struct Sent {
        VkImage image;
        bool first; // nothing was sent to it before
        std::uint8_t const* bytes;
        std::size_t pitch;
        std::size_t pixel_bytes;
        Rect part;
        std::uint64_t offset;
    };
    std::vector<Drawn> drawn;
    std::vector<Sent> sent;
    std::vector<Texture*> shared; // another device's, taken for the frame
    std::uint64_t staged = 0;
    auto const stage = [&](VkImage image, bool first, std::uint8_t const* bytes, std::size_t pitch, std::size_t pixel_bytes, Rect const& part) {
        sent.push_back(Sent { image, first, bytes, pitch, pixel_bytes, part, staged });
        staged += static_cast<std::uint64_t>(part.width) * static_cast<std::uint64_t>(part.height) * pixel_bytes;
        staged = (staged + 3) & ~std::uint64_t { 3 }; // each copy starts at a multiple of four bytes
    };
    for (Layer const& layer : plan.layers) {
        Rect scissor = overlap(layer.clip, frame);
        if (layer.yuv)
            scissor = overlap(scissor, layer.dest);
        else if (layer.drawn)
            scissor = overlap(scissor, Rect { layer.x, layer.y, layer.drawn->width(), layer.drawn->height() });
        else if (layer.picture && !layer.transform)
            scissor = overlap(scissor, layer.dest.is_empty() ? Rect { layer.x, layer.y, layer.picture->width(), layer.picture->height() } : layer.dest);
        if (scissor.is_empty())
            continue;
        Texture* texture = nullptr;
        if (layer.yuv) {
            YuvPicture const& picture = *layer.yuv;
            if (picture.width <= 0 || picture.height <= 0 || picture.chroma_width <= 0 || picture.chroma_height <= 0)
                continue; // not a picture
            bool send_all = false;
            if (!m_refuses_shared && picture.on_gpu && m_device->identity() && picture.on_gpu->device == *m_device->identity()) {
                texture = texture_for(layer, send_all);
                if (!texture) {
                    // The planes could not be taken over: frames come by
                    // way of the processor from here on, this one too.
                    m_refuses_shared = true;
                    if (m_takes_shared && shared_picture_taker() == m_device->identity())
                        set_shared_picture_taker(std::nullopt);
                    m_error.clear();
                }
            }
            if (texture) {
                if (texture->used != m_counts.frames) {
                    shared.push_back(texture);
                    ++m_counts.shared_frames;
                }
                texture->used = m_counts.frames;
                drawn.push_back(Drawn { &layer, texture, scissor });
                continue;
            }
            if (!picture.have_planes())
                continue; // nothing to show of it
            if (static_cast<std::uint32_t>(std::max(picture.width, picture.height)) > m_device->largest_picture())
                return fail("a picture is larger than the GPU takes");
            texture = texture_for(layer, send_all);
            if (!texture)
                return false;
            bool const seen = texture->used == m_counts.frames;
            texture->used = m_counts.frames;
            if (!seen && send_all) {
                stage(texture->image, true, picture.luma.data(), static_cast<std::size_t>(picture.width), 1, Rect { 0, 0, picture.width, picture.height });
                stage(texture->chroma_image, true, picture.chroma.data(), static_cast<std::size_t>(picture.chroma_width) * 2u, 2,
                    Rect { 0, 0, picture.chroma_width, picture.chroma_height });
                texture->empty = false;
            }
        } else if (layer.drawn) {
            bool send_all = false;
            texture = texture_for(layer, send_all);
            if (!texture)
                return false;
            if (texture->used != m_counts.frames)
                ++m_counts.drawn_there;
            texture->used = m_counts.frames;
        } else if (layer.picture) {
            if (static_cast<std::uint32_t>(std::max(layer.picture->width(), layer.picture->height())) > m_device->largest_picture())
                return fail("a picture is larger than the GPU takes");
            bool send_all = false;
            texture = texture_for(layer, send_all);
            if (!texture)
                return false;
            // Drawn twice in a frame, a picture is sent once.
            bool const seen = texture->used == m_counts.frames;
            texture->used = m_counts.frames;
            if (layer.transform) {
                if (!texture->edged_set && !make_set(*texture, m_edged_sampler, texture->edged_pool, texture->edged_set))
                    return false;
            } else if (!layer.dest.is_empty() && !texture->smooth_set
                && !make_set(*texture, m_smooth_sampler, texture->smooth_pool, texture->smooth_set)) {
                return false;
            }
            if (!seen && (send_all || texture->version != layer.version)) {
                Rect const whole { 0, 0, texture->width, texture->height };
                Rect const part = send_all ? whole : overlap(layer.changed, whole);
                if (!part.is_empty()) {
                    stage(texture->image, texture->empty, layer.picture->pixels().data(), static_cast<std::size_t>(layer.picture->width()) * 4u, 4,
                        part);
                    texture->empty = false;
                }
                texture->version = layer.version;
            }
        }
        drawn.push_back(Drawn { &layer, texture, scissor });
    }

    if (staged > 0 && !ensure_buffer(m_staging, staged, buffer_usage_transfer_src))
        return false;
    VkCommandBufferBeginInfo const begin { st::command_buffer_begin_info, nullptr, command_buffer_one_time_submit, nullptr };
    if (VkResult const r = m_vk.begin_command_buffer(m_commands, &begin); r != success)
        return fail("no frame could be begun", r);

    for (Sent const& one : sent) {
        std::uint8_t* const to = static_cast<std::uint8_t*>(m_staging.mapped) + one.offset;
        std::size_t const row_bytes = static_cast<std::size_t>(one.part.width) * one.pixel_bytes;
        for (int row = 0; row < one.part.height; ++row) {
            std::size_t const from = static_cast<std::size_t>(one.part.y + row) * one.pitch + static_cast<std::size_t>(one.part.x) * one.pixel_bytes;
            std::memcpy(to + static_cast<std::size_t>(row) * row_bytes, one.bytes + from, row_bytes);
        }
        barrier(m_vk, m_commands, one.image, one.first ? layout_undefined : layout_shader_read_only, layout_transfer_dst);
        VkBufferImageCopy const region { one.offset, 0, 0, { aspect_color, 0, 0, 1 }, { one.part.x, one.part.y, 0 },
            { static_cast<std::uint32_t>(one.part.width), static_cast<std::uint32_t>(one.part.height), 1 } };
        m_vk.cmd_copy_buffer_to_image(m_commands, m_staging.buffer, one.image, layout_transfer_dst, 1, &region);
        barrier(m_vk, m_commands, one.image, layout_transfer_dst, layout_shader_read_only);
        ++m_counts.uploads;
        m_counts.uploaded_bytes += static_cast<std::uint64_t>(row_bytes) * static_cast<std::uint64_t>(one.part.height);
    }

    // Pictures a decoder left on the GPU are its device's: taken from it
    // for the frame, as they are, and given back after.
    for (Texture* const one : shared) {
        for (VkImage const image : { one->image, one->chroma_image })
            barrier(m_vk, m_commands, image, layout_shader_read_only, layout_shader_read_only, queue_family_external, m_device->queue_family());
    }

    // The whole target is drawn again: what it held is not kept.
    target.layout = layout_undefined;
    move_target(target, layout_color_attachment, false);
    VkClearValue clear {};
    clear.color[0] = static_cast<float>(plan.background.r) / 255.0f;
    clear.color[1] = static_cast<float>(plan.background.g) / 255.0f;
    clear.color[2] = static_cast<float>(plan.background.b) / 255.0f;
    clear.color[3] = 1;
    VkRenderPassBeginInfo const pass { st::render_pass_begin_info, nullptr, m_pass, target.framebuffer,
        { { 0, 0 }, { static_cast<std::uint32_t>(target.width), static_cast<std::uint32_t>(target.height) } }, 1, &clear };
    m_vk.cmd_begin_render_pass(m_commands, &pass, subpass_contents_inline);
    VkViewport const viewport { 0, 0, static_cast<float>(target.width), static_cast<float>(target.height), 0, 1 };
    m_vk.cmd_set_viewport(m_commands, 0, 1, &viewport);
    float const to_clip_x = 2.0f / static_cast<float>(plan.width);
    float const to_clip_y = 2.0f / static_cast<float>(plan.height);
    VkPipeline bound = 0;
    for (Drawn const& one : drawn) {
        Layer const& layer = *one.layer;
        bool const plane = one.texture && !one.texture->yuv && layer.transform.has_value();
        bool const scaled = one.texture && !plane && !layer.dest.is_empty();
        bool const yuv = one.texture && one.texture->yuv;
        VkPipeline const pipeline = yuv ? m_yuv_pipeline
            : plane ? m_plane_pipeline
            : !one.texture ? m_fill_pipeline
            : layer.blend && !scaled ? m_blend_pipeline
            : m_copy_pipeline;
        if (pipeline != bound) {
            m_vk.cmd_bind_pipeline(m_commands, bind_point_graphics, pipeline);
            bound = pipeline;
        }
        VkRect2D const scissor { { one.scissor.x, one.scissor.y },
            { static_cast<std::uint32_t>(one.scissor.width), static_cast<std::uint32_t>(one.scissor.height) } };
        m_vk.cmd_set_scissor(m_commands, 0, 1, &scissor);
        if (plane) {
            // The picture half a pixel past its edges each way, where the
            // shader reads transparency in: the plane's edges come out
            // smooth however it is turned. With solid edges, further past
            // them, and read no nearer to them than the middle of the
            // pixels that lie on them (Bitmap::draw_transformed).
            float const reach = layer.solid_edges ? 2.0f : 0.5f;
            float const nearest = layer.solid_edges ? 0.5f : -1.0f;
            std::array<double, 9> const& h = *layer.transform;
            PlaneConstants constants {};
            for (std::size_t row = 0; row < 3; ++row)
                for (std::size_t column = 0; column < 3; ++column)
                    constants.rows[row][column] = static_cast<float>(h[row * 3 + column]);
            constants.source[0] = -reach;
            constants.source[1] = -reach;
            constants.source[2] = static_cast<float>(one.texture->width) + reach;
            constants.source[3] = static_cast<float>(one.texture->height) + reach;
            constants.scale[0] = to_clip_x;
            constants.scale[1] = to_clip_y;
            constants.scale[2] = 1.0f / static_cast<float>(one.texture->width);
            constants.scale[3] = 1.0f / static_cast<float>(one.texture->height);
            constants.show[0] = std::clamp(layer.opacity, 0.0f, 1.0f);
            constants.show[1] = nearest;
            constants.show[2] = static_cast<float>(one.texture->width) - nearest;
            constants.show[3] = static_cast<float>(one.texture->height) - nearest;
            m_vk.cmd_bind_descriptor_sets(m_commands, bind_point_graphics, m_plane_layout, 0, 1, &one.texture->edged_set, 0, nullptr);
            m_vk.cmd_push_constants(m_commands, m_plane_layout, shader_stage_vertex | shader_stage_fragment, 0, sizeof constants, &constants);
            m_vk.cmd_draw(m_commands, 4, 1, 0, 0);
            continue;
        }
        Rect const box = scaled ? layer.dest : one.texture ? Rect { layer.x, layer.y, one.texture->width, one.texture->height } : one.scissor;
        QuadConstants constants {};
        constants.dest[0] = static_cast<float>(box.x) * to_clip_x - 1;
        constants.dest[1] = static_cast<float>(box.y) * to_clip_y - 1;
        constants.dest[2] = static_cast<float>(box.right()) * to_clip_x - 1;
        constants.dest[3] = static_cast<float>(box.bottom()) * to_clip_y - 1;
        constants.source[2] = 1;
        constants.source[3] = 1;
        if (yuv) {
            // The color differences are sited with the left one of the two
            // luma pixels they cover, and midway between the two rows: half
            // a luma pixel to the right of where their own picture has them.
            // The picture may be a part of what the planes hold (a decoder's
            // planes are as large as it codes, the picture cropped from
            // them): read from that part, and never past it.
            YuvConstants whole {};
            whole.quad = constants;
            float const across = static_cast<float>(one.texture->width);
            float const down = static_cast<float>(one.texture->height);
            float const left = one.texture->shared ? static_cast<float>(layer.yuv->crop_x) : 0.0f;
            float const top = one.texture->shared ? static_cast<float>(layer.yuv->crop_y) : 0.0f;
            float const right = left + static_cast<float>(layer.yuv->width);
            float const bottom = top + static_cast<float>(layer.yuv->height);
            whole.quad.source[0] = left / across;
            whole.quad.source[1] = top / down;
            whole.quad.source[2] = right / across;
            whole.quad.source[3] = bottom / down;
            whole.within[0] = (left + 0.5f) / across;
            whole.within[1] = (top + 0.5f) / down;
            whole.within[2] = (right - 0.5f) / across;
            whole.within[3] = (bottom - 0.5f) / down;
            whole.quad.color[0] = 0.5f / across;
            whole.quad.color[1] = 0.5f / across;
            whole.quad.color[2] = 0.5f / down;
            std::memcpy(whole.to_rgb, layer.yuv->to_rgb, sizeof whole.to_rgb);
            m_vk.cmd_bind_descriptor_sets(m_commands, bind_point_graphics, m_yuv_layout, 0, 1, &one.texture->set, 0, nullptr);
            m_vk.cmd_push_constants(m_commands, m_yuv_layout, shader_stage_vertex | shader_stage_fragment, 0, sizeof whole, &whole);
            m_vk.cmd_draw(m_commands, 4, 1, 0, 0);
            continue;
        }
        if (one.texture) {
            constants.color[0] = constants.color[1] = constants.color[2] = constants.color[3] = 1;
            m_vk.cmd_bind_descriptor_sets(m_commands, bind_point_graphics, m_layout, 0, 1, scaled ? &one.texture->smooth_set : &one.texture->set,
                0, nullptr);
        } else {
            constants.color[0] = static_cast<float>(layer.color.r) / 255.0f;
            constants.color[1] = static_cast<float>(layer.color.g) / 255.0f;
            constants.color[2] = static_cast<float>(layer.color.b) / 255.0f;
            constants.color[3] = static_cast<float>(layer.color.a) / 255.0f;
        }
        m_vk.cmd_push_constants(m_commands, m_layout, shader_stage_vertex | shader_stage_fragment, 0, sizeof constants, &constants);
        m_vk.cmd_draw(m_commands, 4, 1, 0, 0);
    }
    m_vk.cmd_end_render_pass(m_commands);
    for (Texture* const one : shared) {
        for (VkImage const image : { one->image, one->chroma_image })
            barrier(m_vk, m_commands, image, layout_shader_read_only, layout_shader_read_only, m_device->queue_family(), queue_family_external);
    }
    // An exported target goes to who shows it; another stays to be read.
    if (target.exported)
        move_target(target, layout_general, true);
    else
        move_target(target, layout_transfer_src, false);
    bool const done = submit_and_wait();
    forget_unused();
    double const ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    m_counts.last_render_ms = ms;
    m_counts.render_ms += ms;
    return done;
}

VkImage Compositor::image_of(Target const& target)
{
    return target.image;
}

bool Compositor::read_back(Target& target, Bitmap& into)
{
    if (m_lost)
        return false;
    if (target.layout == layout_undefined)
        return fail("nothing was drawn into the target");
    std::uint64_t const bytes = static_cast<std::uint64_t>(target.width) * static_cast<std::uint64_t>(target.height) * 4u;
    if (!ensure_buffer(m_readback, bytes, buffer_usage_transfer_dst))
        return false;
    VkCommandBufferBeginInfo const begin { st::command_buffer_begin_info, nullptr, command_buffer_one_time_submit, nullptr };
    if (VkResult const r = m_vk.begin_command_buffer(m_commands, &begin); r != success)
        return fail("no read could be begun", r);
    std::int32_t const was_layout = target.layout;
    bool const was_with_display = target.with_display;
    if (was_layout != layout_transfer_src || was_with_display)
        move_target(target, layout_transfer_src, false);
    VkBufferImageCopy const region { 0, 0, 0, { aspect_color, 0, 0, 1 }, { 0, 0, 0 },
        { static_cast<std::uint32_t>(target.width), static_cast<std::uint32_t>(target.height), 1 } };
    m_vk.cmd_copy_image_to_buffer(m_commands, target.image, layout_transfer_src, m_readback.buffer, 1, &region);
    if (was_layout != layout_transfer_src || was_with_display)
        move_target(target, was_layout, was_with_display);
    if (!submit_and_wait())
        return false;
    if (into.width() != target.width || into.height() != target.height)
        into = Bitmap(target.width, target.height);
    std::uint8_t const* from = static_cast<std::uint8_t const*>(m_readback.mapped);
    std::uint8_t* to = into.writable_pixels().data();
    for (std::uint64_t i = 0; i < bytes; i += 4) {
        to[i + 0] = from[i + 2];
        to[i + 1] = from[i + 1];
        to[i + 2] = from[i + 0];
        to[i + 3] = from[i + 3];
    }
    return true;
}

}
