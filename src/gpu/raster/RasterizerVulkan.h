#pragma once

// The rasterizer's way to the GPU, through Vulkan: the pictures on the
// device, the commands, and the one rectangle everything is drawn as. It is
// a part of Rasterizer.cpp, which includes it where its own helpers are
// already in sight, and is of no use to anything else; gpu/raster/
// RasterizerMetal.h is the same for Metal. What a list is drawn from these
// is Rasterizer.cpp's, and knows nothing of either.

#include "gpu/Shaders.h"
#include "gpu/raster/Rasterizer.h"
#include "gpu/raster/Shaders.h"
#include "gpu/vulkan/Device.h"

#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

namespace sashfold::gpu::raster {

using namespace vk;


// Every picture here: red, green, blue, alpha in memory, as a Bitmap has
// them, the colors premultiplied.
constexpr VkFormat picture_format = format_r8g8b8a8_unorm;
constexpr std::uint32_t sets_per_pool = 256;
constexpr std::uint64_t patience_ns = 5'000'000'000;

VkImageSubresourceRange const whole_color { aspect_color, 0, 1, 0, 1 };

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
    default:
        return { 0, is_source ? stage_top_of_pipe : stage_bottom_of_pipe };
    }
}

// A picture on the device: read by a shader, and, when it has a
// framebuffer, drawn into.
struct Texture {
    VkImage image = 0;
    VkDeviceMemory memory = 0;
    VkImageView view = 0;
    VkFramebuffer framebuffer = 0;
    VkDescriptorPool pool = 0;
    VkDescriptorSet set = 0;
    int width = 0;
    int height = 0;
    std::int32_t layout = layout_undefined;
    std::uint64_t used = 0; // the play it was last drawn in
    std::uint64_t bytes() const { return static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height) * 4u; }
};

struct Buffer {
    VkBuffer buffer = 0;
    VkDeviceMemory memory = 0;
    void* mapped = nullptr;
    std::uint64_t size = 0;
    std::uint64_t filled = 0;
};

struct Backend {
    // What draws a rectangle, and what a clip's coverage is read from.
    using Pipeline = VkPipeline;
    using ClipSet = VkDescriptorSet;

    vulkan::Device const& gpu;
    Functions const& f;
    VkDevice device;
    // The rasterizer's own: why it failed, whether the device is gone, and
    // what it has done.
    std::string& error;
    bool& lost;
    Rasterizer::Counts& counts;


    VkCommandPool command_pool = 0;
    VkCommandBuffer uploads = nullptr;
    VkCommandBuffer draws = nullptr;
    VkFence fence = 0;
    VkRenderPass pass_clear = 0;
    VkRenderPass pass_load = 0;
    VkSampler sampler = 0;
    VkDescriptorSetLayout set_layout = 0;
    VkPipelineLayout layout = 0;
    VkShaderModule vertex = 0;
    VkShaderModule picture_shader = 0;
    VkShaderModule fill_shader = 0;
    VkPipeline picture_over = 0;
    VkPipeline picture_copy = 0;
    VkPipeline fill_over = 0;
    VkPipeline fill_erase = 0;
    std::vector<VkDescriptorPool> pools;
    Texture white;
    std::vector<Buffer> staging;
    Buffer readback;
    std::uint64_t texture_bytes = 0;
    // What the pass that is open was last told, so it is not told again.
    VkPipeline bound = 0;
    VkDescriptorSet bound_sets[2] = { 0, 0 };
    Rect bound_scissor;
    bool scissored = false;
    bool recording = false;

    Backend(vulkan::Device const& the_device, std::string& the_error, bool& is_lost, Rasterizer::Counts& the_counts)
        : gpu(the_device)
        , f(the_device.vk())
        , device(the_device.device())
        , error(the_error)
        , lost(is_lost)
        , counts(the_counts)
    {
    }

    bool fail(char const* what, VkResult result = success)
    {
        error = what;
        if (result != success)
            error += " (Vulkan result " + std::to_string(result) + ")";
        if (result == error_device_lost)
            lost = true;
        return false;
    }

    std::uint32_t largest_picture() const { return gpu.largest_picture(); }
    static ClipSet clip_set(Texture const& texture) { return texture.set; }
    // Whether anything was drawn into it since it was last forgotten.
    static bool drawn(Texture const& texture) { return texture.layout != layout_undefined; }
    // What it held is not kept: it is drawn again whole.
    static void forget(Texture& texture) { texture.layout = layout_undefined; }
    // Drawn into, and from here on read by a shader.
    void readable(Texture& texture) { move(draws, texture, layout_shader_read_only); }
    // Nothing of the device's is still at work.
    void settle() { gpu.wait_idle(); }


    // --- What is made once ------------------------------------------------------

    VkPipeline make_pipeline(VkShaderModule fragment, bool blend, std::int32_t source_factor)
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
        // Colors are premultiplied: what is drawn is added to what of the
        // picture its alpha leaves; an opening adds nothing.
        VkPipelineColorBlendAttachmentState const attachment { blend ? 1u : 0u, source_factor, blend_one_minus_src_alpha, blend_op_add,
            source_factor, blend_one_minus_src_alpha, blend_op_add, color_write_all };
        VkPipelineColorBlendStateCreateInfo const blending { st::pipeline_color_blend_state_create_info, nullptr, 0, 0, 0, 1, &attachment,
            { 0, 0, 0, 0 } };
        std::int32_t const dynamic_states[2] = { dynamic_viewport, dynamic_scissor };
        VkPipelineDynamicStateCreateInfo const dynamic { st::pipeline_dynamic_state_create_info, nullptr, 0, 2, dynamic_states };
        VkGraphicsPipelineCreateInfo const info { st::graphics_pipeline_create_info, nullptr, 0, 2, stages, &input, &assembly, nullptr, &viewport,
            &raster, &samples, nullptr, &blending, &dynamic, layout, pass_clear, 0, 0, -1 };
        VkPipeline pipeline = 0;
        if (f.create_graphics_pipelines(device, 0, 1, &info, nullptr, &pipeline) != success)
            return 0;
        return pipeline;
    }

    bool start()
    {
        VkCommandPoolCreateInfo const pool { st::command_pool_create_info, nullptr, command_pool_reset_command_buffer, gpu.queue_family() };
        if (VkResult const r = f.create_command_pool(device, &pool, nullptr, &command_pool); r != success)
            return fail("no command pool", r);
        VkCommandBuffer both[2] = { nullptr, nullptr };
        VkCommandBufferAllocateInfo const commands { st::command_buffer_allocate_info, nullptr, command_pool, command_buffer_level_primary, 2 };
        if (VkResult const r = f.allocate_command_buffers(device, &commands, both); r != success)
            return fail("no command buffers", r);
        uploads = both[0];
        draws = both[1];
        VkFenceCreateInfo const fence_info { st::fence_create_info, nullptr, 0 };
        if (VkResult const r = f.create_fence(device, &fence_info, nullptr, &fence); r != success)
            return fail("no fence", r);

        // One color attachment, cleared or kept at the start; the layouts
        // around a pass are moved by hand.
        for (bool const clear : { true, false }) {
            VkAttachmentDescription const attachment { 0, picture_format, sample_count_1, clear ? load_op_clear : load_op_load, store_op_store,
                load_op_dont_care, store_op_dont_care, layout_color_attachment, layout_color_attachment };
            VkAttachmentReference const color { 0, layout_color_attachment };
            VkSubpassDescription const subpass { 0, bind_point_graphics, 0, nullptr, 1, &color, nullptr, nullptr, 0, nullptr };
            VkRenderPassCreateInfo const pass { st::render_pass_create_info, nullptr, 0, 1, &attachment, 1, &subpass, 0, nullptr };
            if (VkResult const r = f.create_render_pass(device, &pass, nullptr, clear ? &pass_clear : &pass_load); r != success)
                return fail("no render pass", r);
        }
        // Everything is drawn a pixel of its picture to a pixel of the
        // target: the nearest one is the one.
        VkSamplerCreateInfo const sampler_info { st::sampler_create_info, nullptr, 0, filter_nearest, filter_nearest, mipmap_nearest,
            address_clamp_to_edge, address_clamp_to_edge, address_clamp_to_edge, 0, 0, 1, 0, 0, 0, 0, 0, 0 };
        if (VkResult const r = f.create_sampler(device, &sampler_info, nullptr, &sampler); r != success)
            return fail("no sampler", r);
        VkDescriptorSetLayoutBinding const binding { 0, descriptor_combined_image_sampler, 1, shader_stage_fragment, nullptr };
        VkDescriptorSetLayoutCreateInfo const set_layout_info { st::descriptor_set_layout_create_info, nullptr, 0, 1, &binding };
        if (VkResult const r = f.create_descriptor_set_layout(device, &set_layout_info, nullptr, &set_layout); r != success)
            return fail("no descriptor set layout", r);
        // The picture drawn, and the clip's coverage.
        VkDescriptorSetLayout const sets[2] = { set_layout, set_layout };
        VkPushConstantRange const constants { shader_stage_vertex | shader_stage_fragment, 0, sizeof(Constants) };
        VkPipelineLayoutCreateInfo const layout_info { st::pipeline_layout_create_info, nullptr, 0, 2, sets, 1, &constants };
        if (VkResult const r = f.create_pipeline_layout(device, &layout_info, nullptr, &layout); r != success)
            return fail("no pipeline layout", r);
        auto const shader = [&](std::vector<std::uint32_t> const& words, VkShaderModule& into) {
            VkShaderModuleCreateInfo const info { st::shader_module_create_info, nullptr, 0, words.size() * sizeof(std::uint32_t), words.data() };
            return f.create_shader_module(device, &info, nullptr, &into) == success;
        };
        if (!shader(gpu::quad_vertex_shader(), vertex) || !shader(picture_fragment_shader(), picture_shader)
            || !shader(fill_fragment_shader(), fill_shader))
            return fail("a shader was refused");
        picture_over = make_pipeline(picture_shader, true, blend_one);
        picture_copy = make_pipeline(picture_shader, false, blend_one);
        fill_over = make_pipeline(fill_shader, true, blend_one);
        fill_erase = make_pipeline(fill_shader, true, blend_zero);
        if (!picture_over || !picture_copy || !fill_over || !fill_erase)
            return fail("a pipeline was refused");
        // No clip at all is a picture of one white pixel.
        if (!begin() || !make_texture(white, 1, 1, false))
            return false;
        std::uint8_t const one[4] = { 255, 255, 255, 255 };
        if (!send(white, Rect { 0, 0, 1, 1 }, one))
            return false;
        return flush();
    }

    void release(Texture& texture)
    {
        if (texture.framebuffer)
            f.destroy_framebuffer(device, texture.framebuffer, nullptr);
        if (texture.set)
            f.free_descriptor_sets(device, texture.pool, 1, &texture.set);
        if (texture.view)
            f.destroy_image_view(device, texture.view, nullptr);
        if (texture.image) {
            f.destroy_image(device, texture.image, nullptr);
            texture_bytes -= std::min(texture_bytes, texture.bytes());
        }
        if (texture.memory)
            f.free_memory(device, texture.memory, nullptr);
        texture = Texture {};
    }

    void release(Buffer& buffer)
    {
        if (buffer.buffer)
            f.destroy_buffer(device, buffer.buffer, nullptr);
        if (buffer.memory)
            f.free_memory(device, buffer.memory, nullptr);
        buffer = Buffer {};
    }

    // Everything the rasterizer keeps has been released by now (its State).
    ~Backend()
    {
        release(white);
        for (Buffer& buffer : staging)
            release(buffer);
        release(readback);
        for (VkPipeline const pipeline : { picture_over, picture_copy, fill_over, fill_erase }) {
            if (pipeline)
                f.destroy_pipeline(device, pipeline, nullptr);
        }
        for (VkShaderModule const module : { vertex, picture_shader, fill_shader }) {
            if (module)
                f.destroy_shader_module(device, module, nullptr);
        }
        if (layout)
            f.destroy_pipeline_layout(device, layout, nullptr);
        if (set_layout)
            f.destroy_descriptor_set_layout(device, set_layout, nullptr);
        for (VkDescriptorPool const pool : pools)
            f.destroy_descriptor_pool(device, pool, nullptr);
        if (sampler)
            f.destroy_sampler(device, sampler, nullptr);
        for (VkRenderPass const pass : { pass_clear, pass_load }) {
            if (pass)
                f.destroy_render_pass(device, pass, nullptr);
        }
        if (fence)
            f.destroy_fence(device, fence, nullptr);
        if (command_pool)
            f.destroy_command_pool(device, command_pool, nullptr);
    }

    // --- Pictures on the device ---------------------------------------------------

    bool make_set(Texture& texture)
    {
        for (int attempt = 0; attempt < 2 && !texture.set; ++attempt) {
            if (attempt == 1 || pools.empty()) {
                VkDescriptorPoolSize const size { descriptor_combined_image_sampler, sets_per_pool };
                VkDescriptorPoolCreateInfo const info { st::descriptor_pool_create_info, nullptr, descriptor_pool_free_descriptor_set,
                    sets_per_pool, 1, &size };
                VkDescriptorPool pool = 0;
                if (VkResult const r = f.create_descriptor_pool(device, &info, nullptr, &pool); r != success)
                    return fail("no descriptor pool", r);
                pools.push_back(pool);
            }
            VkDescriptorSetAllocateInfo const allocation { st::descriptor_set_allocate_info, nullptr, pools.back(), 1, &set_layout };
            if (f.allocate_descriptor_sets(device, &allocation, &texture.set) == success)
                texture.pool = pools.back();
            else
                texture.set = 0;
        }
        if (!texture.set)
            return fail("no descriptor set");
        VkDescriptorImageInfo const image { sampler, texture.view, layout_shader_read_only };
        VkWriteDescriptorSet const write { st::write_descriptor_set, nullptr, texture.set, 0, 0, 1, descriptor_combined_image_sampler, &image,
            nullptr, nullptr };
        f.update_descriptor_sets(device, 1, &write, 0, nullptr);
        return true;
    }

    bool make_texture(Texture& texture, int width, int height, bool drawn_into)
    {
        if (width <= 0 || height <= 0 || static_cast<std::uint32_t>(std::max(width, height)) > gpu.largest_picture())
            return fail("a picture of that size cannot be made");
        VkFlags const usage = image_usage_sampled | image_usage_transfer_dst
            | (drawn_into ? image_usage_color_attachment | image_usage_transfer_src : 0);
        VkImageCreateInfo const info { st::image_create_info, nullptr, 0, image_type_2d, picture_format,
            { static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height), 1 }, 1, 1, sample_count_1, tiling_optimal, usage,
            sharing_exclusive, 0, nullptr, layout_undefined };
        if (VkResult const r = f.create_image(device, &info, nullptr, &texture.image); r != success)
            return fail("no picture", r);
        texture.width = width;
        texture.height = height;
        texture_bytes += texture.bytes();
        VkMemoryRequirements needs {};
        f.get_image_memory_requirements(device, texture.image, &needs);
        std::optional<std::uint32_t> type = gpu.memory_type(needs.memoryTypeBits, memory_device_local);
        if (!type)
            type = gpu.memory_type(needs.memoryTypeBits, 0);
        if (!type)
            return fail("no memory for a picture");
        VkMemoryAllocateInfo const allocation { st::memory_allocate_info, nullptr, needs.size, *type };
        if (VkResult const r = f.allocate_memory(device, &allocation, nullptr, &texture.memory); r != success)
            return fail("no memory for a picture", r);
        if (VkResult const r = f.bind_image_memory(device, texture.image, texture.memory, 0); r != success)
            return fail("a picture's memory would not bind", r);
        VkImageViewCreateInfo const viewed { st::image_view_create_info, nullptr, 0, texture.image, view_type_2d, picture_format, { 0, 0, 0, 0 },
            whole_color };
        if (VkResult const r = f.create_image_view(device, &viewed, nullptr, &texture.view); r != success)
            return fail("no view of a picture", r);
        if (drawn_into) {
            VkFramebufferCreateInfo const framebuffer { st::framebuffer_create_info, nullptr, 0, pass_clear, 1, &texture.view,
                static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height), 1 };
            if (VkResult const r = f.create_framebuffer(device, &framebuffer, nullptr, &texture.framebuffer); r != success)
                return fail("no framebuffer", r);
        }
        return make_set(texture);
    }

    void move(VkCommandBuffer commands, Texture& texture, std::int32_t to)
    {
        if (texture.layout == to)
            return;
        LayoutUse const before = use_of(texture.layout, true);
        LayoutUse const after = use_of(to, false);
        VkImageMemoryBarrier const change { st::image_memory_barrier, nullptr, before.access, after.access, texture.layout, to,
            queue_family_ignored, queue_family_ignored, texture.image, whole_color };
        f.cmd_pipeline_barrier(commands, before.stage, after.stage, 0, 0, nullptr, 0, nullptr, 1, &change);
        texture.layout = to;
    }

    // --- Commands -----------------------------------------------------------------

    bool begin()
    {
        if (recording)
            return true;
        VkCommandBufferBeginInfo const info { st::command_buffer_begin_info, nullptr, command_buffer_one_time_submit, nullptr };
        for (VkCommandBuffer const commands : { uploads, draws }) {
            if (VkResult const r = f.begin_command_buffer(commands, &info); r != success)
                return fail("no commands could be begun", r);
        }
        recording = true;
        bound = 0;
        return true;
    }

    // What has been recorded is done by the GPU, the pictures sent first.
    bool flush()
    {
        if (!recording)
            return true;
        recording = false;
        for (VkCommandBuffer const commands : { uploads, draws }) {
            if (VkResult const r = f.end_command_buffer(commands); r != success)
                return fail("the commands were refused", r);
        }
        VkCommandBuffer const both[2] = { uploads, draws };
        VkSubmitInfo const submit { st::submit_info, nullptr, 0, nullptr, nullptr, 2, both, 0, nullptr };
        if (VkResult const r = gpu.submit(submit, fence); r != success)
            return fail("the commands were not taken", r);
        VkResult const waited = f.wait_for_fences(device, 1, &fence, 1, patience_ns);
        if (waited != success) {
            lost = true;
            return fail("the GPU did not finish", waited);
        }
        f.reset_fences(device, 1, &fence);
        for (Buffer& buffer : staging)
            buffer.filled = 0;
        return true;
    }

    bool make_buffer(Buffer& buffer, std::uint64_t size, VkFlags usage)
    {
        std::uint64_t const rounded = (size + 0xfffff) & ~std::uint64_t { 0xfffff };
        VkBufferCreateInfo const info { st::buffer_create_info, nullptr, 0, rounded, usage, sharing_exclusive, 0, nullptr };
        if (VkResult const r = f.create_buffer(device, &info, nullptr, &buffer.buffer); r != success)
            return fail("no buffer", r);
        VkMemoryRequirements needs {};
        f.get_buffer_memory_requirements(device, buffer.buffer, &needs);
        std::optional<std::uint32_t> const type = gpu.memory_type(needs.memoryTypeBits, memory_host_visible | memory_host_coherent);
        if (!type)
            return fail("no memory the processor can reach");
        VkMemoryAllocateInfo const allocation { st::memory_allocate_info, nullptr, needs.size, *type };
        if (VkResult const r = f.allocate_memory(device, &allocation, nullptr, &buffer.memory); r != success)
            return fail("no memory for a buffer", r);
        if (VkResult const r = f.bind_buffer_memory(device, buffer.buffer, buffer.memory, 0); r != success)
            return fail("a buffer's memory would not bind", r);
        if (VkResult const r = f.map_memory(device, buffer.memory, 0, rounded, 0, &buffer.mapped); r != success)
            return fail("a buffer would not map", r);
        buffer.size = rounded;
        return true;
    }

    // Room for bytes on their way to the GPU: in a buffer that has it, or a
    // new one. Buffers are not moved while commands that read them wait.
    std::uint8_t* staged(std::uint64_t bytes, VkBuffer& buffer, std::uint64_t& offset)
    {
        for (Buffer& one : staging) {
            if (one.size - one.filled >= bytes) {
                buffer = one.buffer;
                offset = one.filled;
                one.filled += (bytes + 3) & ~std::uint64_t { 3 };
                return static_cast<std::uint8_t*>(one.mapped) + offset;
            }
        }
        Buffer fresh;
        if (!make_buffer(fresh, std::max<std::uint64_t>(bytes, std::uint64_t { 4 } << 20), buffer_usage_transfer_src)) {
            release(fresh);
            return nullptr;
        }
        fresh.filled = (bytes + 3) & ~std::uint64_t { 3 };
        staging.push_back(fresh);
        buffer = fresh.buffer;
        offset = 0;
        return static_cast<std::uint8_t*>(fresh.mapped);
    }

    // `part` of a texture written from bytes already premultiplied, their
    // rows one after another.
    bool send(Texture& texture, Rect part, std::uint8_t const* bytes)
    {
        std::uint64_t const count = static_cast<std::uint64_t>(part.width) * static_cast<std::uint64_t>(part.height) * 4u;
        VkBuffer buffer = 0;
        std::uint64_t offset = 0;
        std::uint8_t* const to = staged(count, buffer, offset);
        if (!to)
            return false;
        std::memcpy(to, bytes, count);
        return sent(texture, part, buffer, offset);
    }

    bool sent(Texture& texture, Rect part, VkBuffer buffer, std::uint64_t offset)
    {
        move(uploads, texture, layout_transfer_dst);
        VkBufferImageCopy const region { offset, 0, 0, { aspect_color, 0, 0, 1 }, { part.x, part.y, 0 },
            { static_cast<std::uint32_t>(part.width), static_cast<std::uint32_t>(part.height), 1 } };
        f.cmd_copy_buffer_to_image(uploads, buffer, texture.image, layout_transfer_dst, 1, &region);
        move(uploads, texture, layout_shader_read_only);
        ++counts.uploads;
        counts.uploaded_bytes += static_cast<std::uint64_t>(part.width) * static_cast<std::uint64_t>(part.height) * 4u;
        return true;
    }

    // A whole bitmap sent to a texture of its size, premultiplied on the way.
    bool send_bitmap(Texture& texture, Bitmap const& bitmap)
    {
        std::size_t const pixels = static_cast<std::size_t>(bitmap.width()) * static_cast<std::size_t>(bitmap.height());
        VkBuffer buffer = 0;
        std::uint64_t offset = 0;
        std::uint8_t* const to = staged(pixels * 4, buffer, offset);
        if (!to)
            return false;
        premultiply(bitmap.pixels().data(), to, pixels);
        return sent(texture, Rect { 0, 0, bitmap.width(), bitmap.height() }, buffer, offset);
    }


    // --- Drawing ------------------------------------------------------------------

    void close_pass()
    {
        f.cmd_end_render_pass(draws);
    }

    // A pass into the first `width` by `height` pixels of a picture, which
    // keeps what it holds or is cleared.
    void open_pass(Texture& target, int width, int height, bool keep)
    {
        move(draws, target, layout_color_attachment);
        VkClearValue clear {};
        VkRenderPassBeginInfo const pass { st::render_pass_begin_info, nullptr, keep ? pass_load : pass_clear, target.framebuffer,
            { { 0, 0 }, { static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height) } }, 1, &clear };
        f.cmd_begin_render_pass(draws, &pass, subpass_contents_inline);
        VkViewport const viewport { 0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1 };
        f.cmd_set_viewport(draws, 0, 1, &viewport);
        bound = 0;
        bound_sets[0] = bound_sets[1] = 0;
        scissored = false;
    }

    // One rectangle in the open pass: from a picture or as a color, through
    // a clip's coverage, inside a scissor.
    void draw(Pipeline pipeline, Texture const* picture, ClipSet clip, Rect const& scissor_rect, Constants const& constants)
    {
        if (pipeline != bound) {
            f.cmd_bind_pipeline(draws, bind_point_graphics, pipeline);
            bound = pipeline;
        }
        // A run of glyphs is hundreds of rectangles through one clip from
        // one page of the atlas: what does not change is not set again.
        if (!scissored || !(scissor_rect == bound_scissor)) {
            VkRect2D const scissor { { scissor_rect.x, scissor_rect.y },
                { static_cast<std::uint32_t>(scissor_rect.width), static_cast<std::uint32_t>(scissor_rect.height) } };
            f.cmd_set_scissor(draws, 0, 1, &scissor);
            bound_scissor = scissor_rect;
            scissored = true;
        }
        VkDescriptorSet const sets[2] = { picture ? picture->set : white.set, clip ? clip : white.set };
        if (sets[0] != bound_sets[0] || sets[1] != bound_sets[1]) {
            f.cmd_bind_descriptor_sets(draws, bind_point_graphics, layout, 0, 2, sets, 0, nullptr);
            bound_sets[0] = sets[0];
            bound_sets[1] = sets[1];
        }
        f.cmd_push_constants(draws, layout, shader_stage_vertex | shader_stage_fragment, 0, sizeof constants, &constants);
        f.cmd_draw(draws, 4, 1, 0, 0);
    }

    // `part` of a picture as the device holds it, its rows one after
    // another: everything recorded is done first. The bytes are good until
    // the next fetch. With `restore` the picture is left as it was found;
    // without, it is left to be drawn into again.
    std::uint8_t const* fetch(Texture& texture, Rect part, bool restore)
    {
        std::uint64_t const bytes = static_cast<std::uint64_t>(part.width) * static_cast<std::uint64_t>(part.height) * 4u;
        if (readback.size < bytes) {
            release(readback);
            if (!make_buffer(readback, bytes, buffer_usage_transfer_dst))
                return nullptr;
        }
        if (!begin())
            return nullptr;
        std::int32_t const was = texture.layout;
        move(draws, texture, layout_transfer_src);
        VkBufferImageCopy const region { 0, 0, 0, { aspect_color, 0, 0, 1 }, { part.x, part.y, 0 },
            { static_cast<std::uint32_t>(part.width), static_cast<std::uint32_t>(part.height), 1 } };
        f.cmd_copy_image_to_buffer(draws, texture.image, layout_transfer_src, readback.buffer, 1, &region);
        if (restore)
            move(draws, texture, was);
        if (!flush())
            return nullptr;
        return static_cast<std::uint8_t const*>(readback.mapped);
    }
};

}
