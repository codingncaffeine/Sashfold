#include "gpu/raster/Rasterizer.h"

#include "gpu/Shaders.h"
#include "gpu/raster/Shaders.h"
#include "text/Face.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <unordered_map>
#include <vector>

namespace sashfold::gpu::raster {

using namespace vk;
using paint::DisplayList;
using Kind = paint::DisplayList::Kind;

namespace {

// Every picture here: red, green, blue, alpha in memory, as a Bitmap has
// them, the colors premultiplied.
constexpr VkFormat picture_format = format_r8g8b8a8_unorm;
constexpr std::uint32_t sets_per_pool = 256;
constexpr std::uint64_t patience_ns = 5'000'000'000;
// The atlas's pages, and the largest glyph one takes.
constexpr int atlas_side = 1024;
constexpr float largest_atlas_glyph = 160;
// A shape drawn once by the processor and kept is no larger than this many
// pixels; a picture scaled once and kept, than this many.
constexpr long long largest_kept_shape = 2'000'000;
constexpr std::size_t largest_key = 1u << 20;
constexpr long long largest_kept_scaling = 4'000'000;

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

Rect overlap(Rect const& a, Rect const& b)
{
    int const x0 = std::max(a.x, b.x);
    int const y0 = std::max(a.y, b.y);
    return Rect { x0, y0, std::max(0, std::min(a.right(), b.right()) - x0), std::max(0, std::min(a.bottom(), b.bottom()) - y0) };
}

long long area_of(Rect const& rect)
{
    return static_cast<long long>(rect.width) * rect.height;
}

// A picture's bytes with its colors multiplied by their alpha, as the GPU
// is sent them.
void premultiply(std::uint8_t const* from, std::uint8_t* to, std::size_t pixels)
{
    for (std::size_t i = 0; i < pixels * 4; i += 4) {
        unsigned const a = from[i + 3];
        if (a == 255) {
            std::memcpy(to + i, from + i, 4);
            continue;
        }
        to[i + 0] = static_cast<std::uint8_t>((from[i + 0] * a + 127u) / 255u);
        to[i + 1] = static_cast<std::uint8_t>((from[i + 1] * a + 127u) / 255u);
        to[i + 2] = static_cast<std::uint8_t>((from[i + 2] * a + 127u) / 255u);
        to[i + 3] = static_cast<std::uint8_t>(a);
    }
}

// The other way, for the software player to paint over what the GPU drew.
void unpremultiply(std::uint8_t const* from, std::uint8_t* to, std::size_t pixels)
{
    for (std::size_t i = 0; i < pixels * 4; i += 4) {
        unsigned const a = from[i + 3];
        if (a == 255 || a == 0) {
            std::memcpy(to + i, from + i, 4);
            continue;
        }
        to[i + 0] = static_cast<std::uint8_t>(std::min(255u, (from[i + 0] * 255u + a / 2) / a));
        to[i + 1] = static_cast<std::uint8_t>(std::min(255u, (from[i + 1] * 255u + a / 2) / a));
        to[i + 2] = static_cast<std::uint8_t>(std::min(255u, (from[i + 2] * 255u + a / 2) / a));
        to[i + 3] = static_cast<std::uint8_t>(a);
    }
}

// A key's bytes: the values a kept picture was made from.
template<typename T>
void put(std::string& key, T const& value)
{
    key.append(reinterpret_cast<char const*>(&value), sizeof value);
}

// A place on the plane from its picture's corner, to a 512th of a pixel: the
// same thing further down a long page is a rounding away from itself.
void put_place(std::string& key, double value, int from)
{
    put(key, static_cast<std::int64_t>(std::llround((value - static_cast<double>(from)) * 512)));
}

void put_place(std::string& key, float value, int from)
{
    put_place(key, static_cast<double>(value), from);
}

void put_shape(std::string& key, RoundedRect const& shape, int left, int top)
{
    put_place(key, shape.x, left);
    put_place(key, shape.y, top);
    for (float const value : { shape.width, shape.height,
             shape.top_left_x, shape.top_left_y, shape.top_right_x, shape.top_right_y, shape.bottom_right_x, shape.bottom_right_y,
             shape.bottom_left_x, shape.bottom_left_y })
        put(key, value);
}

void put_rect(std::string& key, Rect const& rect, int left, int top)
{
    for (int const value : { rect.x - left, rect.y - top, rect.width, rect.height })
        put(key, value);
}

void put_polygons(std::string& key, std::vector<svg::Polygon> const& polygons, int left, int top)
{
    put(key, polygons.size());
    for (svg::Polygon const& polygon : polygons) {
        put(key, polygon.size());
        for (svg::Point const& point : polygon) {
            put_place(key, point.x, left);
            put_place(key, point.y, top);
        }
    }
}

void put_color(std::string& key, Color color)
{
    key.push_back(static_cast<char>(color.r));
    key.push_back(static_cast<char>(color.g));
    key.push_back(static_cast<char>(color.b));
    key.push_back(static_cast<char>(color.a));
}

// Whether a pixel lies wholly in the straight part of a rounded shape,
// where nothing of a corner's curve can reach it.
bool clear_of_corners(RoundedRect const& shape, int x, int y)
{
    auto const fx = static_cast<float>(x);
    auto const fy = static_cast<float>(y);
    float const right = shape.x + shape.width;
    float const bottom = shape.y + shape.height;
    if (fx < shape.x || fy < shape.y || fx + 1 > right || fy + 1 > bottom)
        return false;
    float const left_reach = std::max(shape.top_left_x, shape.bottom_left_x);
    float const right_reach = std::max(shape.top_right_x, shape.bottom_right_x);
    float const top_reach = std::max(shape.top_left_y, shape.top_right_y);
    float const bottom_reach = std::max(shape.bottom_left_y, shape.bottom_right_y);
    return (fx >= shape.x + left_reach && fx + 1 <= right - right_reach) || (fy >= shape.y + top_reach && fy + 1 <= bottom - bottom_reach);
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

struct Rasterizer::Picture {
    Texture texture;
    std::shared_ptr<SharedImage> shared; // another device can take it over
};

namespace {

struct Buffer {
    VkBuffer buffer = 0;
    VkDeviceMemory memory = 0;
    void* mapped = nullptr;
    std::uint64_t size = 0;
    std::uint64_t filled = 0;
};

// A picture sent to the GPU as it is, or scaled to a size first.
struct PictureKey {
    Bitmap const* bitmap;
    int width;
    int height;
    bool operator==(PictureKey const&) const = default;
};
struct PictureKeyHash {
    std::size_t operator()(PictureKey const& key) const
    {
        return std::hash<void const*> {}(key.bitmap) * 31 + static_cast<std::size_t>(key.width) * 7919 + static_cast<std::size_t>(key.height);
    }
};
struct SentPicture {
    Texture texture;
    std::weak_ptr<Bitmap const> owner;
    // A few of its pixels, to see a picture painted on again in place.
    std::uint64_t glance = 0;
};

// What a kept picture was drawn from stays alive while it is kept, so that
// a picture freed never answers for another at its address.
using Sources = std::vector<std::shared_ptr<void const>>;

struct KeptShape {
    // A picture of its own; or, for a small one, a place on a shared page.
    Texture texture;
    std::optional<std::uint32_t> page;
    int x = 0;
    int y = 0;
    Sources sources;
};

struct GlyphKey {
    text::Face const* face;
    std::uint32_t glyph;
    std::uint32_t size_bits;
    bool bold;
    bool italic;
    bool operator==(GlyphKey const&) const = default;
};
struct GlyphKeyHash {
    std::size_t operator()(GlyphKey const& key) const
    {
        return std::hash<void const*> {}(key.face) * 31 + key.glyph * 2654435761u + key.size_bits * 40503u + (key.bold ? 1u : 0u) + (key.italic ? 2u : 0u);
    }
};
struct Glyph {
    // Where its coverage lies in the atlas, and where its corner stands
    // from the whole pixel its pen is rounded to, `rise` above the baseline
    // (text::Face::Coverage). No size: no ink.
    std::uint32_t page = 0;
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    int left = 0;
    int top = 0;
    float rise = 0;
    // Not a plain coverage (a glyph in colors of its own), or larger than
    // a page of the atlas: its run is left to the software player.
    bool unfit = false;
};
struct AtlasPage {
    Texture texture;
    int shelf_top = 0;
    int shelf_height = 0;
    int next_x = 0;
};

// SASHFOLD_TRACE_RASTER=1: every item the processor's code draws for the
// GPU, on stderr — whether it was kept or drawn for this play alone, its
// kind, its bounds in the list's plane (and the list's size), what a group
// holds and the milliseconds it took.
bool raster_traced()
{
    static bool const traced = [] {
        char const* const set = std::getenv("SASHFOLD_TRACE_RASTER");
        return set != nullptr && set[0] == '1';
    }();
    return traced;
}

void trace_drawn(char const* how, DisplayList const& list, std::size_t at, Rect box, double ms)
{
    DisplayList::Item const& item = list.items[at];
    std::string line = std::string("raster: ") + how + " kind " + std::to_string(static_cast<int>(item.kind)) + " " + std::to_string(box.width) + "x"
        + std::to_string(box.height) + " at " + std::to_string(box.x) + "," + std::to_string(box.y) + " of " + std::to_string(list.width) + "x"
        + std::to_string(list.height);
    if (DisplayList::is_group(item.kind)) {
        DisplayList::Group const& group = list.groups[item.data];
        line += ", " + std::to_string(group.end - at) + " items, area " + std::to_string(group.area.width) + "x" + std::to_string(group.area.height);
        // The groups inside, with their filters.
        for (std::size_t inner = at; inner < group.end; ++inner) {
            DisplayList::Item const& one = list.items[inner];
            if (!DisplayList::is_group(one.kind))
                continue;
            DisplayList::Group const& held = list.groups[one.data];
            line += " [" + std::to_string(static_cast<int>(one.kind));
            if (held.filter) {
                for (css::FilterFunction const& function : *held.filter)
                    line += " f" + std::to_string(static_cast<int>(function.kind)) + ":" + std::to_string(function.amount);
            }
            line += " " + std::to_string(held.area.width) + "x" + std::to_string(held.area.height) + "]";
        }
    }
    line += ", " + std::to_string(ms) + " ms\n";
    std::cerr << line;
}

std::uint64_t glance_at(Bitmap const& bitmap)
{
    PixelView const pixels = bitmap.pixels();
    std::uint64_t hash = 14695981039346656037ull;
    std::size_t const count = pixels.size() / 4;
    std::size_t const step = std::max<std::size_t>(1, count / 509);
    for (std::size_t i = 0; i < count; i += step) {
        std::uint32_t pixel = 0;
        std::memcpy(&pixel, pixels.data() + i * 4, 4);
        hash = (hash ^ pixel) * 1099511628211ull;
    }
    return hash;
}

}

struct Rasterizer::State {
    Rasterizer& owner;
    vulkan::Device const& gpu;
    Functions const& f;
    VkDevice device;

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

    std::unordered_map<PictureKey, SentPicture, PictureKeyHash> pictures;
    std::unordered_map<std::string, KeptShape> shapes;
    std::unordered_map<std::string, Texture> clips;
    std::unordered_map<GlyphKey, Glyph, GlyphKeyHash> glyphs;
    std::vector<AtlasPage> atlas;
    std::vector<AtlasPage> shape_pages; // the small kept shapes
    std::vector<std::unique_ptr<Texture>> spare_surfaces;
    std::vector<Texture> used_once; // pictures of this play alone
    std::vector<std::unique_ptr<Rasterizer::Picture>> made;
    std::uint64_t texture_bytes = 0;
    std::uint64_t play_number = 0;

    // What is being drawn on: the picture, or a group's.
    struct ClipUse {
        Rect scissor; // in the surface's own pixels
        VkDescriptorSet set = 0;
        float clip[4] = { 0, 0, 0, 0 };
        bool nothing = false;
    };
    struct Surface {
        Texture* texture = nullptr;
        int width = 0;
        int height = 0;
        // The plane's coordinates of the surface's corner.
        int left = 0;
        int top = 0;
        bool begun = false;
        bool open = false;
        bool pooled = false;
        std::unordered_map<std::uint32_t, ClipUse> clip_uses;
    };
    std::vector<Surface> surfaces;
    // What the pass that is open was last told, so it is not told again.
    VkPipeline bound = 0;
    VkDescriptorSet bound_sets[2] = { 0, 0 };
    Rect bound_scissor;
    bool scissored = false;
    bool recording = false;
    Options options;

    State(Rasterizer& rasterizer, vulkan::Device const& the_device)
        : owner(rasterizer)
        , gpu(the_device)
        , f(the_device.vk())
        , device(the_device.device())
    {
    }

    bool fail(char const* what, VkResult result = success) { return owner.fail(what, result); }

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

    ~State()
    {
        gpu.wait_idle();
        for (auto& [key, sent] : pictures)
            release(sent.texture);
        for (auto& [key, kept] : shapes)
            release(kept.texture);
        for (auto& [key, texture] : clips)
            release(texture);
        for (AtlasPage& page : atlas)
            release(page.texture);
        for (AtlasPage& page : shape_pages)
            release(page.texture);
        for (std::unique_ptr<Texture>& surface : spare_surfaces)
            release(*surface);
        for (Texture& texture : used_once)
            release(texture);
        for (std::unique_ptr<Rasterizer::Picture>& picture : made)
            release(picture->texture);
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

    // With `shared`, in memory of its own that is exported, and said there.
    bool make_texture(Texture& texture, int width, int height, bool drawn_into, SharedImage* shared = nullptr)
    {
        if (width <= 0 || height <= 0 || static_cast<std::uint32_t>(std::max(width, height)) > gpu.largest_picture())
            return fail("a picture of that size cannot be made");
        VkFlags const usage = image_usage_sampled | image_usage_transfer_dst
            | (drawn_into ? image_usage_color_attachment | image_usage_transfer_src : 0);
        VkExternalMemoryImageCreateInfo const external { st::external_memory_image_create_info, nullptr, external_memory_opaque_fd };
        VkImageCreateInfo const info { st::image_create_info, shared ? &external : nullptr, 0, image_type_2d, picture_format,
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
        VkMemoryDedicatedAllocateInfo const dedicated { st::memory_dedicated_allocate_info, nullptr, texture.image, 0 };
        VkExportMemoryAllocateInfo const exported { st::export_memory_allocate_info, &dedicated, external_memory_opaque_fd };
        VkMemoryAllocateInfo const allocation { st::memory_allocate_info, shared ? &exported : nullptr, needs.size, *type };
        if (VkResult const r = f.allocate_memory(device, &allocation, nullptr, &texture.memory); r != success)
            return fail("no memory for a picture", r);
        if (shared) {
            VkMemoryGetFdInfoKHR const get { st::memory_get_fd_info, nullptr, texture.memory, external_memory_opaque_fd };
            int descriptor = -1;
            if (VkResult const r = f.get_memory_fd(device, &get, &descriptor); r != success || descriptor < 0)
                return fail("a picture's memory was not exported", r);
            shared->device = *gpu.identity();
            shared->plane = { descriptor, needs.size, *type, width, height };
        }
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

    // A shared picture, given over to the other device to be read there, or
    // taken back from it.
    void hand(VkCommandBuffer commands, Texture& texture, std::int32_t to, bool over)
    {
        LayoutUse const before = use_of(texture.layout, true);
        LayoutUse const after = use_of(to, false);
        VkImageMemoryBarrier const change { st::image_memory_barrier, nullptr, before.access, after.access, texture.layout, to,
            over ? gpu.queue_family() : queue_family_external, over ? queue_family_external : gpu.queue_family(), texture.image, whole_color };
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
            owner.m_lost = true;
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
        ++owner.m_counts.uploads;
        owner.m_counts.uploaded_bytes += static_cast<std::uint64_t>(part.width) * static_cast<std::uint64_t>(part.height) * 4u;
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

    void close(Surface& surface)
    {
        if (!surface.open)
            return;
        f.cmd_end_render_pass(draws);
        surface.open = false;
    }

    void open(Surface& surface)
    {
        if (surface.open)
            return;
        move(draws, *surface.texture, layout_color_attachment);
        VkClearValue clear {};
        VkRenderPassBeginInfo const pass { st::render_pass_begin_info, nullptr, surface.begun ? pass_load : pass_clear,
            surface.texture->framebuffer,
            { { 0, 0 }, { static_cast<std::uint32_t>(surface.width), static_cast<std::uint32_t>(surface.height) } }, 1, &clear };
        f.cmd_begin_render_pass(draws, &pass, subpass_contents_inline);
        VkViewport const viewport { 0, 0, static_cast<float>(surface.width), static_cast<float>(surface.height), 0, 1 };
        f.cmd_set_viewport(draws, 0, 1, &viewport);
        surface.begun = true;
        surface.open = true;
        bound = 0;
        bound_sets[0] = bound_sets[1] = 0;
        scissored = false;
    }

    // A rectangle of the surface, in its own pixels, drawn through a clip:
    // from a picture (the part of it given, 0 to 1) or as a color.
    void quad(Surface& surface, VkPipeline pipeline, Texture const* picture, ClipUse const& clip, float x0, float y0, float x1, float y1,
        float const source[4], float const color[4])
    {
        open(surface);
        if (pipeline != bound) {
            f.cmd_bind_pipeline(draws, bind_point_graphics, pipeline);
            bound = pipeline;
        }
        // A run of glyphs is hundreds of rectangles through one clip from
        // one page of the atlas: what does not change is not set again.
        if (!scissored || !(clip.scissor == bound_scissor)) {
            VkRect2D const scissor { { clip.scissor.x, clip.scissor.y },
                { static_cast<std::uint32_t>(clip.scissor.width), static_cast<std::uint32_t>(clip.scissor.height) } };
            f.cmd_set_scissor(draws, 0, 1, &scissor);
            bound_scissor = clip.scissor;
            scissored = true;
        }
        Constants constants {};
        float const to_clip_x = 2.0f / static_cast<float>(surface.width);
        float const to_clip_y = 2.0f / static_cast<float>(surface.height);
        constants.dest[0] = x0 * to_clip_x - 1;
        constants.dest[1] = y0 * to_clip_y - 1;
        constants.dest[2] = x1 * to_clip_x - 1;
        constants.dest[3] = y1 * to_clip_y - 1;
        std::memcpy(constants.source, source, sizeof constants.source);
        std::memcpy(constants.color, color, sizeof constants.color);
        std::memcpy(constants.clip, clip.clip, sizeof constants.clip);
        VkDescriptorSet const sets[2] = { picture ? picture->set : white.set, clip.set ? clip.set : white.set };
        if (sets[0] != bound_sets[0] || sets[1] != bound_sets[1]) {
            f.cmd_bind_descriptor_sets(draws, bind_point_graphics, layout, 0, 2, sets, 0, nullptr);
            bound_sets[0] = sets[0];
            bound_sets[1] = sets[1];
        }
        f.cmd_push_constants(draws, layout, shader_stage_vertex | shader_stage_fragment, 0, sizeof constants, &constants);
        f.cmd_draw(draws, 4, 1, 0, 0);
    }

    // The whole of a texture's first `width` by `height` pixels, laid at a
    // rectangle of the surface's plane.
    void lay(Surface& surface, VkPipeline pipeline, Texture const& picture, int width, int height, ClipUse const& clip, Rect at,
        float const color[4])
    {
        float const source[4] = { 0, 0, static_cast<float>(width) / static_cast<float>(picture.width),
            static_cast<float>(height) / static_cast<float>(picture.height) };
        quad(surface, pipeline, &picture, clip, static_cast<float>(at.x - surface.left), static_cast<float>(at.y - surface.top),
            static_cast<float>(at.right() - surface.left), static_cast<float>(at.bottom() - surface.top), source, color);
    }

    // --- Clips ----------------------------------------------------------------------

    // How much of each pixel of `box` (the plane's coordinates) the rounded
    // shapes leave, as the software player fades a write by them.
    Texture* coverage_of(std::vector<RoundedRect const*> const& rounds, Rect box)
    {
        std::string key;
        put(key, box.width);
        put(key, box.height);
        for (RoundedRect const* const shape : rounds)
            put_shape(key, *shape, box.x, box.y);
        if (auto const found = clips.find(key); found != clips.end()) {
            found->second.used = play_number;
            return &found->second;
        }
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(box.width) * static_cast<std::size_t>(box.height) * 4u);
        std::size_t at = 0;
        for (int y = box.y; y < box.bottom(); ++y) {
            for (int x = box.x; x < box.right(); ++x, at += 4) {
                unsigned covered = 255;
                for (RoundedRect const* const shape : rounds) {
                    if (clear_of_corners(*shape, x, y))
                        continue;
                    unsigned const own = shape->coverage(x, y);
                    if (own == 255)
                        continue;
                    covered = own == 0 ? 0 : (covered * own + 127u) / 255u;
                    if (covered == 0)
                        break;
                }
                bytes[at] = bytes[at + 1] = bytes[at + 2] = bytes[at + 3] = static_cast<std::uint8_t>(covered);
            }
        }
        Texture texture;
        if (!make_texture(texture, box.width, box.height, false) || !send(texture, Rect { 0, 0, box.width, box.height }, bytes.data())) {
            release(texture);
            return nullptr;
        }
        texture.used = play_number;
        return &clips.emplace(std::move(key), texture).first->second;
    }

    // What a clip of the list comes to on a surface.
    ClipUse const& clip_on(DisplayList const& list, Surface& surface, std::uint32_t clip)
    {
        if (auto const found = surface.clip_uses.find(clip); found != surface.clip_uses.end())
            return found->second;
        ClipUse use;
        DisplayList::Clip const& wanted = list.clips[clip];
        Rect box { surface.left, surface.top, surface.width, surface.height };
        if (wanted.rect)
            box = overlap(box, *wanted.rect);
        std::vector<RoundedRect const*> rounds;
        for (std::uint32_t at = wanted.rounds; at != 0; at = list.round_clips[at - 1].under) {
            rounds.push_back(&list.round_clips[at - 1].shape);
            box = overlap(box, rounds.back()->bounds());
        }
        std::reverse(rounds.begin(), rounds.end());
        use.nothing = box.is_empty();
        if (!use.nothing && !rounds.empty()) {
            if (Texture const* const coverage = coverage_of(rounds, box)) {
                use.set = coverage->set;
                use.clip[0] = static_cast<float>(box.x - surface.left);
                use.clip[1] = static_cast<float>(box.y - surface.top);
                use.clip[2] = 1.0f / static_cast<float>(box.width);
                use.clip[3] = 1.0f / static_cast<float>(box.height);
            } else {
                use.nothing = true;
            }
        }
        use.scissor = Rect { box.x - surface.left, box.y - surface.top, box.width, box.height };
        return surface.clip_uses.emplace(clip, use).first->second;
    }

    // --- Glyphs ---------------------------------------------------------------------

    Glyph const& glyph_of(GlyphKey const& key, float size)
    {
        if (auto const found = glyphs.find(key); found != glyphs.end())
            return found->second;
        Glyph glyph;
        // The coverage the face itself blends for the glyph, as it is.
        text::Face::Coverage const coverage = key.face->coverage(key.glyph, size, key.bold, key.italic);
        glyph.unfit = !coverage.plain || coverage.width > atlas_side || coverage.height > atlas_side;
        if (!glyph.unfit && coverage.width > 0 && coverage.height > 0 && coverage.alpha) {
            glyph.width = coverage.width;
            glyph.height = coverage.height;
            glyph.left = coverage.left;
            glyph.top = coverage.top;
            glyph.rise = coverage.rise;
            if (!place(glyph)) {
                glyph.unfit = true;
            } else {
                std::size_t const count = static_cast<std::size_t>(glyph.width) * static_cast<std::size_t>(glyph.height);
                std::vector<std::uint8_t> bytes(count * 4u);
                for (std::size_t i = 0; i < count; ++i)
                    bytes[i * 4] = bytes[i * 4 + 1] = bytes[i * 4 + 2] = bytes[i * 4 + 3] = coverage.alpha[i];
                if (!send(atlas[glyph.page].texture, Rect { glyph.x, glyph.y, glyph.width, glyph.height }, bytes.data()))
                    glyph.unfit = true;
            }
        }
        ++owner.m_counts.glyphs;
        return glyphs.emplace(key, glyph).first->second;
    }

    bool place(Glyph& glyph)
    {
        return place_on(atlas, glyph.width, glyph.height, glyph.page, glyph.x, glyph.y);
    }

    // Room for a picture on shared pages: on the last page's open shelf, on
    // a new shelf under it, or on a new page.
    bool place_on(std::vector<AtlasPage>& pages, int width, int height, std::uint32_t& on, int& x, int& y)
    {
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (!pages.empty()) {
                AtlasPage& page = pages.back();
                if (page.next_x + width > atlas_side) {
                    page.shelf_top += page.shelf_height;
                    page.shelf_height = 0;
                    page.next_x = 0;
                }
                if (page.shelf_top + height <= atlas_side && width <= atlas_side) {
                    on = static_cast<std::uint32_t>(pages.size() - 1);
                    x = page.next_x;
                    y = page.shelf_top;
                    page.next_x += width;
                    page.shelf_height = std::max(page.shelf_height, height);
                    return true;
                }
            }
            if (attempt == 1)
                break;
            AtlasPage page;
            if (!make_texture(page.texture, atlas_side, atlas_side, false)) {
                release(page.texture);
                return false;
            }
            pages.push_back(page);
        }
        return false;
    }

    // The glyphs of a run the atlas can draw, each with where its coverage
    // goes; none when the run is not one the atlas draws whole.
    struct PlacedCoverage {
        Glyph const* glyph;
        int x;
        int y;
    };
    bool coverages_of(DisplayList const& list, DisplayList::Text const& text, std::vector<PlacedCoverage>& out)
    {
        DisplayList::GlyphRun const& run = list.runs[text.run];
        if (run.vertical || run.decorations != 0 || !run.shaped)
            return false;
        if (run.style.text_stroke_width > 0 && (text.one_ink || run.style.stroke_ink.a != 0))
            return false;
        // The pen's steps, as the software player takes them.
        float x = text.left;
        for (text::PlacedGlyph const& glyph : run.shaped->glyphs) {
            float const size = run.style.font_size * glyph.scale;
            float const at_x = x + glyph.x_offset;
            float const at_y = text.line + glyph.y_offset;
            x += glyph.advance;
            x += glyph.word_space;
            if (!(size > 0) || size > largest_atlas_glyph || !(std::fabs(at_x) < 1.0e6f) || !(std::fabs(at_y) < 1.0e6f))
                return false;
            bool const designed = glyph.face->designs_every_style();
            std::uint32_t size_bits = 0;
            std::memcpy(&size_bits, &size, sizeof size_bits);
            GlyphKey const key { glyph.face, glyph.glyph, size_bits, run.style.drawn_bold(designed), run.style.drawn_slant(designed) };
            Glyph const& kept = glyph_of(key, size);
            if (kept.unfit)
                return false;
            if (kept.width == 0)
                continue;
            // The corner the face itself lays the coverage at (Face::Coverage).
            out.push_back(PlacedCoverage { &kept, static_cast<int>(std::floor(at_x + 0.5f)) + kept.left,
                static_cast<int>(std::floor(at_y - kept.rise + 0.5f)) + kept.top });
        }
        return true;
    }

    // --- Pictures -------------------------------------------------------------------

    // A picture as a texture of the size it is drawn at: as it is, or
    // scaled once by the painter's own rule and kept.
    Texture* sent_picture(std::shared_ptr<Bitmap const> const& bitmap, int width, int height)
    {
        PictureKey const key { bitmap.get(), width, height };
        std::uint64_t const glance = glance_at(*bitmap);
        if (auto const found = pictures.find(key); found != pictures.end()) {
            if (found->second.owner.lock() == bitmap && found->second.glance == glance) {
                found->second.texture.used = play_number;
                return &found->second.texture;
            }
            used_once.push_back(found->second.texture);
            pictures.erase(found);
        }
        SentPicture sent;
        sent.owner = bitmap;
        sent.glance = glance;
        bool ok = make_texture(sent.texture, width, height, false);
        if (ok && width == bitmap->width() && height == bitmap->height()) {
            ok = send_bitmap(sent.texture, *bitmap);
        } else if (ok) {
            Bitmap scaled(width, height, Color::rgba(0, 0, 0, 0));
            scaled.draw_scaled(*bitmap, Rect { 0, 0, width, height });
            ok = send_bitmap(sent.texture, scaled);
        }
        if (!ok) {
            release(sent.texture);
            return nullptr;
        }
        sent.texture.used = play_number;
        return &pictures.emplace(key, std::move(sent)).first->second.texture;
    }

    // --- Shapes the processor draws once --------------------------------------------

    // The key a shape is kept under and the box of the plane its picture
    // covers; false for an item that is not kept.
    bool shape_key(DisplayList const& list, DisplayList::Item const& item, std::string& key, Rect& box, Sources& sources)
    {
        box = item.bounds;
        key.push_back(static_cast<char>(item.kind));
        switch (item.kind) {
        case Kind::FillRounded:
            put_shape(key, list.rounded[item.data], box.x, box.y);
            break;
        case Kind::FillRoundRect:
            put(key, box.width);
            put(key, box.height);
            put(key, item.data);
            break;
        case Kind::Ring:
            put_shape(key, list.rounded[item.data], box.x, box.y);
            put_shape(key, list.rounded[item.data + 1], box.x, box.y);
            break;
        case Kind::BorderRing: {
            DisplayList::BorderRing const& ring = list.border_rings[item.data];
            put_shape(key, ring.outer, box.x, box.y);
            for (css::BorderSide const& side : ring.sides) {
                put(key, side.width);
                key.push_back(static_cast<char>(side.style));
                put_color(key, side.color);
            }
            break;
        }
        case Kind::OuterShadow:
        case Kind::InsetShadow: {
            DisplayList::Shadow const& shadow = list.shadows[item.data];
            box = shadow.area;
            put_shape(key, shadow.shape, box.x, box.y);
            put_shape(key, shadow.box, box.x, box.y);
            put(key, box.width);
            put(key, box.height);
            put(key, shadow.blur);
            key.push_back(static_cast<char>(shadow.whole ? 1 : 0));
            // Where the shadow is cut, from the area's own left edge.
            put(key, shadow.cut_left ? *shadow.cut_left - box.x : -1);
            put(key, shadow.cut_right ? *shadow.cut_right - box.x : -1);
            break;
        }
        case Kind::Tiles: {
            DisplayList::Tiles const& tiles = list.tiles[item.data];
            box = tiles.clip;
            void const* const from = tiles.picture ? static_cast<void const*>(tiles.picture.get()) : static_cast<void const*>(tiles.gradient.get());
            sources.push_back(tiles.picture ? std::shared_ptr<void const>(tiles.picture) : std::shared_ptr<void const>(tiles.gradient));
            put(key, from);
            for (float const value : { tiles.width, tiles.height, tiles.start_x - static_cast<float>(box.x), tiles.start_y - static_cast<float>(box.y),
                     tiles.step_x, tiles.step_y, tiles.end_x - static_cast<float>(box.x), tiles.end_y - static_cast<float>(box.y) })
                put(key, value);
            put(key, box.width);
            put(key, box.height);
            if (tiles.picture)
                put(key, glance_at(*tiles.picture));
            break;
        }
        default:
            return false;
        }
        put_color(key, item.color);
        return !box.is_empty();
    }

    // The bytes of everything an item's pixels come from, its place among
    // them measured from (left, top): two items of the same key are the same
    // picture, wherever each is drawn. A group's key holds its items'. False
    // for one that reads what lies under it, or shows a video.
    bool item_key(DisplayList const& list, std::size_t at, int left, int top, std::string& key, Sources& sources) const
    {
        DisplayList::Item const& item = list.items[at];
        key.push_back(static_cast<char>(item.kind));
        put_color(key, item.color);
        put_rect(key, item.bounds, left, top);
        switch (item.kind) {
        case Kind::FillRect:
        case Kind::End:
        case Kind::CutToInk:
            return true;
        case Kind::FillRoundRect:
            put(key, item.data);
            return true;
        case Kind::Punch:
        case Kind::BackdropFilter:
            return false;
        case Kind::FillRounded:
        case Kind::Ring:
        case Kind::BorderRing:
        case Kind::OuterShadow:
        case Kind::InsetShadow:
        case Kind::Tiles: {
            Rect box;
            if (!const_cast<State*>(this)->shape_key(list, item, key, box, sources))
                return false;
            put_rect(key, box, left, top);
            return true;
        }
        case Kind::Text:
        case Kind::TextShadow: {
            DisplayList::Text const& text = list.texts[item.data];
            DisplayList::GlyphRun const& run = list.runs[text.run];
            if (!run.shaped)
                return false;
            // A shadow's pen is placed from its area's corner already.
            bool const shadow = item.kind == Kind::TextShadow;
            // (`left` is along the line: down the page on a vertical one.)
            put_place(key, text.left, shadow ? 0 : run.vertical ? top : left);
            put_place(key, text.line, shadow ? 0 : run.vertical ? left : top);
            key.push_back(static_cast<char>((text.one_ink ? 1 : 0) | (run.shifted ? 2 : 0) | (run.vertical ? 4 : 0) | (run.clockwise ? 8 : 0)
                | (run.style.bold_designed ? 16 : 0) | (run.style.bold_synthesized ? 32 : 0) | (run.sideways ? 64 : 0)));
            key.push_back(static_cast<char>((run.style.slant_designed ? 1 : 0) | (run.style.slant_synthesized ? 2 : 0)));
            key.push_back(static_cast<char>(run.style.text_decoration_skip_ink));
            put(key, run.style.font_size);
            put(key, run.style.text_stroke_width);
            put_color(key, run.style.stroke_ink);
            put(key, run.shaped->glyphs.size());
            for (text::PlacedGlyph const& glyph : run.shaped->glyphs) {
                put(key, glyph.face);
                put(key, glyph.glyph);
                for (float const value : { glyph.advance, glyph.word_space, glyph.x_offset, glyph.y_offset, glyph.scale })
                    put(key, value);
            }
            put(key, run.shaped->width);
            put(key, run.shaped->pen_end);
            if (run.decorations != 0) {
                DisplayList::Decorations const& worn = list.decorations[run.decorations - 1];
                put(key, worn.skips.size());
                for (paint::DecorationBand::Stretch const& skip : worn.skips) {
                    put(key, skip.from);
                    put(key, skip.to);
                }
                for (auto const* bands : { &worn.under, &worn.through }) {
                    put(key, bands->size());
                    for (paint::DecorationBand const& band : *bands) {
                        put(key, band.line);
                        for (float const value : { band.top, band.thickness, band.extent })
                            put(key, value);
                        key.push_back(static_cast<char>(band.style));
                        put_color(key, band.color);
                        key.push_back(static_cast<char>((band.from_line_baseline ? 1 : 0) | (band.drawn ? 2 : 0)));
                        if (band.drawn) {
                            put(key, band.drawn->from);
                            put(key, band.drawn->to);
                        }
                        // Dashes, dots and waves keep step with the plane,
                        // not with the run (paint_band): where in their step
                        // the run begins is part of what is drawn.
                        float const strokes = band.style == css::DecorationStyle::Dashed ? 5.0f
                            : band.style == css::DecorationStyle::Dotted                 ? 2.0f
                            : band.style == css::DecorationStyle::Wavy                   ? 6.0f
                                                                                         : 0.0f;
                        if (strokes > 0 && band.thickness > 0)
                            put_place(key, std::fmod(text.left, strokes * band.thickness), 0);
                    }
                }
            }
            if (shadow) {
                DisplayList::TextShadow const& cast = list.text_shadows[text.shadow - 1];
                put_rect(key, cast.area, left, top);
                put(key, cast.blur);
            }
            return true;
        }
        case Kind::Picture: {
            DisplayList::Picture const& picture = list.pictures[item.data];
            if (picture.video || !picture.bitmap)
                return false;
            put(key, picture.bitmap.get());
            put(key, glance_at(*picture.bitmap));
            sources.push_back(picture.bitmap);
            return true;
        }
        case Kind::Shapes: {
            DisplayList::Shapes const& shape = list.shapes[item.data];
            put_rect(key, shape.limit, left, top);
            put_polygons(key, shape.polygons, left, top);
            return true;
        }
        case Kind::BorderImage: {
            DisplayList::BorderImage const& image = list.border_images[item.data];
            put(key, image.picture.get());
            put(key, image.gradient.get());
            if (image.picture)
                put(key, glance_at(*image.picture));
            sources.push_back(image.picture);
            sources.push_back(image.gradient);
            put(key, image.width);
            put(key, image.height);
            put(key, image.pieces.size());
            for (DisplayList::BorderImage::Piece const& piece : image.pieces) {
                for (int const value : { piece.x, piece.y, piece.width, piece.height })
                    put(key, value);
                put_rect(key, piece.to, left, top);
                put(key, piece.across.start - static_cast<float>(left));
                put(key, piece.down.start - static_cast<float>(top));
                for (auto const* run : { &piece.across, &piece.down }) {
                    put(key, run->size);
                    put(key, run->step);
                    put(key, run->count);
                }
            }
            return true;
        }
        default:
            break;
        }
        if (!DisplayList::is_group(item.kind))
            return false;
        DisplayList::Group const& group = list.groups[item.data];
        if (group.blend != css::BlendMode::Normal)
            return false;
        // A transformed group's plane lies on the page as it was laid out,
        // wherever the transform then takes it: its size, and below, how
        // its own pixels land.
        if (item.kind == Kind::Transform) {
            put_rect(key, group.area, group.area.x, group.area.y);
            put_rect(key, group.shown, left, top);
        } else {
            put_rect(key, group.area, left, top);
        }
        put(key, group.end - at);
        put(key, static_cast<std::int64_t>(group.content_end) - static_cast<std::int64_t>(at));
        put(key, group.alpha);
        key.push_back(static_cast<char>((group.transparent ? 1 : 0) | (group.clipped ? 2 : 0) | (group.even_odd ? 4 : 0) | (group.masked ? 8 : 0)
            | (group.luminance ? 16 : 0) | (group.bottom ? 32 : 0) | (group.cut ? 64 : 0)));
        key.push_back(static_cast<char>(group.fill));
        key.push_back(static_cast<char>(group.op));
        put(key, group.filter ? group.filter->size() : 0);
        if (group.filter) {
            for (css::FilterFunction const& function : *group.filter) {
                key.push_back(static_cast<char>(function.kind));
                put(key, function.amount);
                put(key, function.x);
                put(key, function.y);
                put_color(key, function.color);
                key.push_back(function.current_color ? 1 : 0);
                put(key, function.reference.size());
                key += function.reference;
            }
        }
        put_color(key, group.current);
        put_polygons(key, group.outline, left, top);
        if (item.kind == Kind::Transform) {
            css::PlaneTransform const placed = css::PlaneTransform::translation(-static_cast<double>(left), -static_cast<double>(top)) * group.to_target
                * css::PlaneTransform::translation(static_cast<double>(group.area.x), static_cast<double>(group.area.y));
            for (std::size_t i = 0; i < placed.h.size(); ++i) {
                if (i == 2 || i == 5)
                    put_place(key, placed.h[i], 0);
                else
                    put(key, static_cast<float>(placed.h[i]));
            }
        }
        for (std::size_t inner = at + 1; inner < group.end; ++inner) {
            // The clip each is drawn through, on the group's own plane.
            DisplayList::Clip const& clip = list.clips[list.items[inner].clip];
            key.push_back(clip.rect ? 1 : 0);
            if (clip.rect)
                put_rect(key, *clip.rect, 0, 0);
            for (std::uint32_t round = clip.rounds; round != 0; round = list.round_clips[round - 1].under)
                put_shape(key, list.round_clips[round - 1].shape, 0, 0);
            key.push_back(2);
            if (!item_key(list, inner, 0, 0, key, sources))
                return false;
            if (DisplayList::is_group(list.items[inner].kind))
                inner = list.groups[list.items[inner].data].end;
            if (key.size() > largest_key)
                return false;
        }
        return true;
    }

    // The key an item is kept under and the box of the plane its picture
    // covers; false for one that is not kept.
    bool kept_key(DisplayList const& list, std::size_t at, std::string& key, Rect& box, Sources& sources)
    {
        DisplayList::Item const& item = list.items[at];
        switch (item.kind) {
        case Kind::FillRounded:
        case Kind::FillRoundRect:
        case Kind::Ring:
        case Kind::BorderRing:
        case Kind::OuterShadow:
        case Kind::InsetShadow:
        case Kind::Tiles:
            if (!shape_key(list, item, key, box, sources))
                return false;
            break;
        default:
            box = item.bounds;
            if (box.is_empty() || area_of(box) > largest_kept_shape || !item_key(list, at, box.x, box.y, key, sources))
                return false;
            break;
        }
        return !box.is_empty() && area_of(box) <= largest_kept_shape;
    }

    KeptShape const* kept_shape(DisplayList const& list, std::size_t at, std::string const& key, Rect box, Sources sources)
    {
        if (auto const found = shapes.find(key); found != shapes.end()) {
            found->second.texture.used = play_number;
            return &found->second;
        }
        auto const started = std::chrono::steady_clock::now();
        Bitmap drawn(box.width, box.height, Color::rgba(0, 0, 0, 0));
        paint::play_item(list, at, drawn, box.x, box.y, false);
        if (raster_traced())
            trace_drawn("kept", list, at, box, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
        ++owner.m_counts.kept_made[static_cast<std::size_t>(list.items[at].kind)];
        KeptShape kept;
        kept.sources = std::move(sources);
        kept.texture.used = play_number;
        std::uint32_t page = 0;
        if (box.width <= atlas_side / 2 && box.height <= atlas_side / 8 && place_on(shape_pages, box.width, box.height, page, kept.x, kept.y)) {
            // A texture of its own costs more than a small picture does.
            kept.page = page;
            std::size_t const pixels = static_cast<std::size_t>(box.width) * static_cast<std::size_t>(box.height);
            std::vector<std::uint8_t> bytes(pixels * 4u);
            premultiply(drawn.pixels().data(), bytes.data(), pixels);
            if (!send(shape_pages[page].texture, Rect { kept.x, kept.y, box.width, box.height }, bytes.data()))
                return nullptr;
        } else if (!make_texture(kept.texture, box.width, box.height, false) || !send_bitmap(kept.texture, drawn)) {
            release(kept.texture);
            return nullptr;
        }
        return &shapes.emplace(key, std::move(kept)).first->second;
    }

    // The item laid down from the picture kept of it, which is drawn if this
    // is the first time; `kept` says whether it is an item that is kept.
    bool play_kept(DisplayList const& list, std::size_t at, Surface& surface, bool& is_kept)
    {
        std::string key;
        Rect box;
        Sources sources;
        is_kept = kept_key(list, at, key, box, sources);
        if (!is_kept)
            return true;
        ClipUse const& clip = clip_on(list, surface, list.items[at].clip);
        if (clip.nothing)
            return true;
        KeptShape const* const shape = kept_shape(list, at, key, box, std::move(sources));
        if (!shape)
            return false;
        float const color[4] = { 1, 1, 1, 1 };
        if (!shape->page) {
            lay(surface, picture_over, shape->texture, box.width, box.height, clip, box, color);
            return true;
        }
        float const scale = 1.0f / static_cast<float>(atlas_side);
        float const from[4] = { static_cast<float>(shape->x) * scale, static_cast<float>(shape->y) * scale,
            static_cast<float>(shape->x + box.width) * scale, static_cast<float>(shape->y + box.height) * scale };
        quad(surface, picture_over, &shape_pages[*shape->page].texture, clip, static_cast<float>(box.x - surface.left), static_cast<float>(box.y - surface.top),
            static_cast<float>(box.right() - surface.left), static_cast<float>(box.bottom() - surface.top), from, color);
        return true;
    }

    // --- Surfaces -------------------------------------------------------------------

    Texture* take_surface(int width, int height)
    {
        std::size_t best = spare_surfaces.size();
        for (std::size_t i = 0; i < spare_surfaces.size(); ++i) {
            Texture const& spare = *spare_surfaces[i];
            if (spare.width < width || spare.height < height)
                continue;
            if (best == spare_surfaces.size() || spare.bytes() < spare_surfaces[best]->bytes())
                best = i;
        }
        if (best != spare_surfaces.size() && spare_surfaces[best]->bytes() <= 4 * static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height) * 4u + 65536u) {
            Texture* const taken = spare_surfaces[best].release();
            spare_surfaces.erase(spare_surfaces.begin() + static_cast<std::ptrdiff_t>(best));
            return taken;
        }
        auto made_one = std::make_unique<Texture>();
        if (!make_texture(*made_one, (width + 63) & ~63, (height + 63) & ~63, true)) {
            release(*made_one);
            return nullptr;
        }
        return made_one.release();
    }

    // --- The list -------------------------------------------------------------------

    enum class Way : std::uint8_t { Drawn, Kept, Software, ReadBack };

    static void premultiplied(Color color, float out[4], float alpha = 1)
    {
        float const a = static_cast<float>(color.a) / 255.0f * alpha;
        out[0] = static_cast<float>(color.r) / 255.0f * a;
        out[1] = static_cast<float>(color.g) / 255.0f * a;
        out[2] = static_cast<float>(color.b) / 255.0f * a;
        out[3] = a;
    }

    void count(Way way, Kind kind)
    {
        std::size_t const index = static_cast<std::size_t>(kind);
        switch (way) {
        case Way::Drawn: ++owner.m_counts.drawn[index]; break;
        case Way::Kept: ++owner.m_counts.kept[index]; break;
        case Way::Software: ++owner.m_counts.software[index]; break;
        case Way::ReadBack: ++owner.m_counts.read_back[index]; break;
        }
    }

    bool in_software(Kind kind) const { return (options.in_software >> static_cast<unsigned>(kind) & 1u) != 0; }

    // The item drawn by the software player into a picture of what shows of
    // it, through its own clip, and laid over the surface.
    bool play_in_software(DisplayList const& list, std::size_t at, Surface& surface)
    {
        DisplayList::Item const& item = list.items[at];
        ClipUse const& clip = clip_on(list, surface, item.clip);
        Rect const box = overlap(item.bounds, Rect { clip.scissor.x + surface.left, clip.scissor.y + surface.top, clip.scissor.width, clip.scissor.height });
        if (clip.nothing || box.is_empty())
            return true;
        auto const started = std::chrono::steady_clock::now();
        Bitmap drawn(box.width, box.height, Color::rgba(0, 0, 0, 0));
        paint::play_item(list, at, drawn, box.x, box.y);
        if (raster_traced())
            trace_drawn("once", list, at, box, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
        Texture texture;
        if (!make_texture(texture, box.width, box.height, false) || !send_bitmap(texture, drawn)) {
            release(texture);
            return false;
        }
        used_once.push_back(texture);
        ClipUse plain;
        plain.scissor = Rect { box.x - surface.left, box.y - surface.top, box.width, box.height };
        float const color[4] = { 1, 1, 1, 1 };
        lay(surface, picture_over, used_once.back(), box.width, box.height, plain, box, color);
        return true;
    }

    // The same for an item that reads what is painted under it: that is
    // fetched from the GPU first, the item is played over it, and the
    // result put back in its place.
    bool play_over_read_back(DisplayList const& list, std::size_t at, Surface& surface)
    {
        DisplayList::Item const& item = list.items[at];
        Rect const whole { surface.left, surface.top, surface.width, surface.height };
        Rect write = overlap(item.bounds, whole);
        Rect read = write;
        if (item.kind == Kind::BackdropFilter)
            read = overlap(list.backdrops[item.data].read, whole);
        if (write.is_empty() || read.is_empty())
            return true;
        // Everything recorded so far is drawn, and the part fetched.
        close(surface);
        std::uint64_t const bytes = static_cast<std::uint64_t>(read.width) * static_cast<std::uint64_t>(read.height) * 4u;
        if (readback.size < bytes) {
            release(readback);
            if (!make_buffer(readback, bytes, buffer_usage_transfer_dst))
                return false;
        }
        move(draws, *surface.texture, layout_transfer_src);
        VkBufferImageCopy const region { 0, 0, 0, { aspect_color, 0, 0, 1 }, { read.x - surface.left, read.y - surface.top, 0 },
            { static_cast<std::uint32_t>(read.width), static_cast<std::uint32_t>(read.height), 1 } };
        f.cmd_copy_image_to_buffer(draws, surface.texture->image, layout_transfer_src, readback.buffer, 1, &region);
        if (!flush() || !begin())
            return false;
        Bitmap under(read.width, read.height, Color::rgba(0, 0, 0, 0));
        unpremultiply(static_cast<std::uint8_t const*>(readback.mapped), under.writable_pixels().data(),
            static_cast<std::size_t>(read.width) * static_cast<std::size_t>(read.height));
        auto const started = std::chrono::steady_clock::now();
        paint::play_item(list, at, under, read.x, read.y);
        if (raster_traced())
            trace_drawn("over", list, at, read, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
        Texture texture;
        if (!make_texture(texture, read.width, read.height, false) || !send_bitmap(texture, under)) {
            release(texture);
            return false;
        }
        used_once.push_back(texture);
        ClipUse plain;
        plain.scissor = Rect { write.x - surface.left, write.y - surface.top, write.width, write.height };
        float const color[4] = { 1, 1, 1, 1 };
        lay(surface, picture_copy, used_once.back(), read.width, read.height, plain, read, color);
        return true;
    }

    // Whether anything among the items reads, or opens, what the group they
    // are in stands on: the group cannot then be drawn apart from it.
    bool reads_under(DisplayList const& list, std::size_t from, std::size_t to) const
    {
        for (std::size_t at = from; at < to; ++at) {
            DisplayList::Item const& item = list.items[at];
            if (item.kind == Kind::Punch || item.kind == Kind::BackdropFilter)
                return true;
            if ((item.kind == Kind::Effects || item.kind == Kind::Transform) && list.groups[item.data].blend != css::BlendMode::Normal)
                return true;
        }
        return false;
    }

    // A clip's rectangle alone on a surface, its rounded shapes left out.
    ClipUse rectangle_on(DisplayList const& list, Surface const& surface, std::uint32_t clip) const
    {
        ClipUse use;
        Rect box { surface.left, surface.top, surface.width, surface.height };
        if (list.clips[clip].rect)
            box = overlap(box, *list.clips[clip].rect);
        use.nothing = box.is_empty();
        use.scissor = Rect { box.x - surface.left, box.y - surface.top, box.width, box.height };
        return use;
    }

    // A group drawn into a picture of its own and laid back at an alpha:
    // through the whole of its clip, or through the clip's rectangle alone,
    // which is all the software player moves a group at an opacity back
    // through (Bitmap::blend_over).
    bool play_group(DisplayList const& list, std::size_t at, std::size_t depth, float alpha, bool through_rounds)
    {
        DisplayList::Item const& item = list.items[at];
        DisplayList::Group const& group = list.groups[item.data];
        Rect shown;
        {
            Surface& parent = surfaces[depth];
            ClipUse const clip = through_rounds ? clip_on(list, parent, item.clip) : rectangle_on(list, parent, item.clip);
            shown = overlap(group.area, Rect { clip.scissor.x + parent.left, clip.scissor.y + parent.top, clip.scissor.width, clip.scissor.height });
            if (clip.nothing || shown.is_empty())
                return true;
            close(parent);
        }
        Texture* const texture = take_surface(shown.width, shown.height);
        if (!texture)
            return false;
        Surface inner;
        inner.texture = texture;
        inner.width = shown.width;
        inner.height = shown.height;
        inner.left = shown.x - group.area.x;
        inner.top = shown.y - group.area.y;
        inner.pooled = true;
        surfaces.push_back(std::move(inner));
        // Opened even when nothing is drawn in it: it is cleared by that.
        open(surfaces.back());
        bool const ok = play_range(list, at + 1, group.end, depth + 1);
        close(surfaces.back());
        move(draws, *texture, layout_shader_read_only);
        surfaces.pop_back();
        if (ok) {
            Surface& parent = surfaces[depth];
            float const color[4] = { alpha, alpha, alpha, alpha };
            ClipUse const clip = through_rounds ? clip_on(list, parent, item.clip) : rectangle_on(list, parent, item.clip);
            lay(parent, picture_over, *texture, shown.width, shown.height, clip, shown, color);
        }
        spare_surfaces.push_back(std::unique_ptr<Texture>(texture));
        return ok;
    }

    bool play_range(DisplayList const& list, std::size_t from, std::size_t to, std::size_t depth)
    {
        for (std::size_t at = from; at < to;) {
            DisplayList::Item const& item = list.items[at];
            std::size_t const next = DisplayList::is_group(item.kind) ? list.groups[item.data].end + 1 : at + 1;
            Surface& surface = surfaces[depth];
            Rect const whole { surface.left, surface.top, surface.width, surface.height };
            if (item.kind == Kind::End || item.kind == Kind::CutToInk || overlap(item.bounds, whole).is_empty()) {
                at = next;
                continue;
            }
            bool const forced = in_software(item.kind);
            Way way = Way::Software;
            bool ok = true;
            switch (item.kind) {
            case Kind::FillRect:
            case Kind::Punch: {
                if (forced)
                    break;
                ClipUse const& clip = clip_on(list, surface, item.clip);
                way = Way::Drawn;
                if (clip.nothing)
                    break;
                float color[4] = { 0, 0, 0, 1 };
                if (item.kind == Kind::FillRect)
                    premultiplied(item.color, color);
                if (item.kind == Kind::FillRect && item.color.a == 0)
                    break;
                float const source[4] = { 0, 0, 1, 1 };
                quad(surface, item.kind == Kind::Punch ? fill_erase : fill_over, nullptr, clip, static_cast<float>(item.bounds.x - surface.left),
                    static_cast<float>(item.bounds.y - surface.top), static_cast<float>(item.bounds.right() - surface.left),
                    static_cast<float>(item.bounds.bottom() - surface.top), source, color);
                break;
            }
            case Kind::Text: {
                if (forced)
                    break;
                std::vector<PlacedCoverage> coverages;
                if (!coverages_of(list, list.texts[item.data], coverages))
                    break;
                way = Way::Drawn;
                ClipUse const& clip = clip_on(list, surface, item.clip);
                if (clip.nothing || item.color.a == 0)
                    break;
                float color[4];
                premultiplied(item.color, color);
                for (PlacedCoverage const& one : coverages) {
                    Glyph const& glyph = *one.glyph;
                    float const scale = 1.0f / static_cast<float>(atlas_side);
                    float const source[4] = { static_cast<float>(glyph.x) * scale, static_cast<float>(glyph.y) * scale,
                        static_cast<float>(glyph.x + glyph.width) * scale, static_cast<float>(glyph.y + glyph.height) * scale };
                    atlas[glyph.page].texture.used = play_number;
                    quad(surface, picture_over, &atlas[glyph.page].texture, clip, static_cast<float>(one.x - surface.left),
                        static_cast<float>(one.y - surface.top), static_cast<float>(one.x + glyph.width - surface.left),
                        static_cast<float>(one.y + glyph.height - surface.top), source, color);
                }
                break;
            }
            case Kind::Picture: {
                DisplayList::Picture const& picture = list.pictures[item.data];
                if (forced || picture.video || !picture.bitmap || item.bounds.is_empty() || picture.bitmap->width() <= 0
                    || picture.bitmap->height() <= 0 || area_of(item.bounds) > largest_kept_scaling
                    || static_cast<std::uint32_t>(std::max(item.bounds.width, item.bounds.height)) > gpu.largest_picture())
                    break;
                way = Way::Drawn;
                ClipUse const& clip = clip_on(list, surface, item.clip);
                if (clip.nothing)
                    break;
                Texture* const texture = sent_picture(picture.bitmap, item.bounds.width, item.bounds.height);
                if (!texture) {
                    ok = false;
                    break;
                }
                float const color[4] = { 1, 1, 1, 1 };
                lay(surface, picture_over, *texture, item.bounds.width, item.bounds.height, clip, item.bounds, color);
                break;
            }
            case Kind::FillRounded:
            case Kind::FillRoundRect:
            case Kind::Ring:
            case Kind::BorderRing:
            case Kind::OuterShadow:
            case Kind::InsetShadow:
            case Kind::Tiles:
                break; // kept, below
            case Kind::Opacity:
            case Kind::Isolated: {
                DisplayList::Group const& group = list.groups[item.data];
                if (reads_under(list, at + 1, group.end) || forced) {
                    // A group at an opacity is painted on a copy of what it
                    // stands on, which something in it reads or opens: the
                    // software player's own arithmetic, over what the GPU
                    // has drawn. A group painted on nothing reads nothing.
                    way = item.kind == Kind::Opacity ? Way::ReadBack : Way::Software;
                    break;
                }
                way = Way::Drawn;
                float const alpha = item.kind == Kind::Opacity
                    ? static_cast<float>(std::clamp(static_cast<int>(group.alpha * 255.0f + 0.5f), 0, 255)) / 255.0f
                    : 1.0f;
                ok = play_group(list, at, depth, alpha, item.kind == Kind::Isolated);
                break;
            }
            case Kind::BackdropFilter:
                way = Way::ReadBack;
                break;
            case Kind::Effects:
            case Kind::Transform:
                // Laid on by a blend mode, it reads what is under it.
                if (list.groups[item.data].blend != css::BlendMode::Normal)
                    way = Way::ReadBack;
                break;
            default:
                break;
            }
            if (ok && way == Way::Software && !forced) {
                bool is_kept = false;
                ok = play_kept(list, at, surfaces[depth], is_kept);
                if (is_kept)
                    way = Way::Kept;
            }
            if (ok && way == Way::Software)
                ok = play_in_software(list, at, surfaces[depth]);
            else if (ok && way == Way::ReadBack)
                ok = play_over_read_back(list, at, surfaces[depth]);
            if (!ok)
                return false;
            count(way, item.kind);
            at = next;
        }
        return true;
    }

    // What has gone longest undrawn is let go until the caches fit.
    void keep_to_budget()
    {
        for (Texture& texture : used_once)
            release(texture);
        used_once.clear();
        while (spare_surfaces.size() > 6) {
            release(*spare_surfaces.front());
            spare_surfaces.erase(spare_surfaces.begin());
        }
        for (std::uint64_t age = 600; texture_bytes > owner.m_budget && age > 0; age /= 4) {
            auto const old = [&](Texture const& texture) { return texture.used + age <= play_number; };
            std::erase_if(pictures, [&](auto& entry) { return old(entry.second.texture) ? (release(entry.second.texture), true) : false; });
            std::erase_if(shapes, [&](auto& entry) { return !entry.second.page && old(entry.second.texture) ? (release(entry.second.texture), true) : false; });
            std::erase_if(clips, [&](auto& entry) { return old(entry.second) ? (release(entry.second), true) : false; });
        }
        // The atlas is let go whole when it has grown past its share: what
        // the next play draws is put in again.
        if (atlas.size() > 16) {
            for (AtlasPage& page : atlas)
                release(page.texture);
            atlas.clear();
            glyphs.clear();
            owner.m_counts.glyphs = 0;
        }
        // So are the small shapes' pages.
        if (shape_pages.size() > 12 || (texture_bytes > owner.m_budget && !shape_pages.empty())) {
            std::erase_if(shapes, [](auto const& entry) { return entry.second.page.has_value(); });
            for (AtlasPage& page : shape_pages)
                release(page.texture);
            shape_pages.clear();
        }
        owner.m_counts.texture_bytes = texture_bytes;
    }
};

Rasterizer::Rasterizer(vulkan::Device const& device)
    : m_vk(device.vk())
    , m_state(std::make_unique<State>(*this, device))
{
}

Rasterizer::~Rasterizer() = default;

std::unique_ptr<Rasterizer> Rasterizer::create(vulkan::Device const& device, std::string& error)
{
    std::unique_ptr<Rasterizer> rasterizer(new Rasterizer(device));
    if (!rasterizer->start()) {
        error = rasterizer->m_error;
        return nullptr;
    }
    return rasterizer;
}

bool Rasterizer::start()
{
    return m_state->start();
}

bool Rasterizer::fail(char const* what, VkResult result)
{
    m_error = what;
    if (result != success)
        m_error += " (Vulkan result " + std::to_string(result) + ")";
    if (result == error_device_lost)
        m_lost = true;
    return false;
}

Rasterizer::Picture* Rasterizer::make_picture(int width, int height)
{
    auto picture = std::make_unique<Picture>();
    if (!m_state->make_texture(picture->texture, width, height, true)) {
        m_state->release(picture->texture);
        return nullptr;
    }
    m_state->made.push_back(std::move(picture));
    return m_state->made.back().get();
}

Rasterizer::Picture* Rasterizer::make_shared_picture(int width, int height)
{
    if (!m_state->gpu.identity()) {
        fail("the GPU hands no pictures over");
        return nullptr;
    }
    auto picture = std::make_unique<Picture>();
    picture->shared = std::make_shared<SharedImage>();
    if (!m_state->make_texture(picture->texture, width, height, true, picture->shared.get())) {
        m_state->release(picture->texture);
        return nullptr;
    }
    m_state->made.push_back(std::move(picture));
    return m_state->made.back().get();
}

std::shared_ptr<SharedImage const> Rasterizer::shared_of(Picture const& picture)
{
    return picture.shared;
}

void Rasterizer::destroy_picture(Picture* picture)
{
    auto& made = m_state->made;
    auto const found = std::find_if(made.begin(), made.end(), [picture](std::unique_ptr<Picture> const& one) { return one.get() == picture; });
    if (found == made.end())
        return;
    m_state->release((*found)->texture);
    made.erase(found);
}

VkImage Rasterizer::image_of(Picture const& picture)
{
    return picture.texture.image;
}

VkImageView Rasterizer::view_of(Picture const& picture)
{
    return picture.texture.view;
}

int Rasterizer::width_of(Picture const& picture)
{
    return picture.texture.width;
}

int Rasterizer::height_of(Picture const& picture)
{
    return picture.texture.height;
}

bool Rasterizer::play(DisplayList const& list, Picture& into, Rect part, Options const& options)
{
    auto const started = std::chrono::steady_clock::now();
    if (m_lost)
        return false;
    if (part.width != into.texture.width || part.height != into.texture.height)
        return fail("the part is not the picture's size");
    State& state = *m_state;
    ++state.play_number;
    ++m_counts.plays;
    state.options = options;
    if (!state.begin())
        return false;
    // The picture is drawn again whole: what it held is not kept.
    into.texture.layout = layout_undefined;
    State::Surface top;
    top.texture = &into.texture;
    top.width = part.width;
    top.height = part.height;
    top.left = part.x;
    top.top = part.y;
    state.surfaces.clear();
    state.surfaces.reserve(64);
    state.surfaces.push_back(std::move(top));
    state.open(state.surfaces.back());
    bool ok = true;
    if (list.reads_around && (part.x != 0 || part.y != 0 || part.width != list.width || part.height != list.height)) {
        // Something in the list reads around itself, which a part of the
        // picture does not hold: the whole is played in software, and the
        // part of that sent.
        Bitmap whole(list.width, list.height, Color::rgba(0, 0, 0, 0));
        paint::play(list, whole);
        Bitmap cut(part.width, part.height, Color::rgba(0, 0, 0, 0));
        cut.blit(whole, -part.x, -part.y);
        Texture texture;
        ok = state.make_texture(texture, part.width, part.height, false) && state.send_bitmap(texture, cut);
        if (ok) {
            state.used_once.push_back(texture);
            State::ClipUse plain;
            plain.scissor = Rect { 0, 0, part.width, part.height };
            float const color[4] = { 1, 1, 1, 1 };
            state.lay(state.surfaces.back(), state.picture_copy, state.used_once.back(), part.width, part.height, plain, part, color);
        } else {
            state.release(texture);
        }
    } else {
        ok = state.play_range(list, 0, list.items.size(), 0);
    }
    if (state.recording) {
        state.close(state.surfaces.back());
        if (into.shared)
            state.hand(state.draws, into.texture, layout_shader_read_only, true);
        else
            state.move(state.draws, into.texture, layout_shader_read_only);
    }
    ok = state.flush() && ok;
    state.surfaces.clear();
    state.keep_to_budget();
    m_counts.last_play_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    return ok;
}

bool Rasterizer::read_back(Picture& picture, Bitmap& into)
{
    if (m_lost)
        return false;
    State& state = *m_state;
    Texture& texture = picture.texture;
    if (texture.layout == layout_undefined)
        return fail("nothing was drawn into the picture");
    std::uint64_t const bytes = texture.bytes();
    if (state.readback.size < bytes) {
        state.release(state.readback);
        if (!state.make_buffer(state.readback, bytes, buffer_usage_transfer_dst))
            return false;
    }
    if (!state.begin())
        return false;
    std::int32_t const was = texture.layout;
    if (picture.shared)
        state.hand(state.draws, texture, layout_transfer_src, false);
    else
        state.move(state.draws, texture, layout_transfer_src);
    VkBufferImageCopy const region { 0, 0, 0, { aspect_color, 0, 0, 1 }, { 0, 0, 0 },
        { static_cast<std::uint32_t>(texture.width), static_cast<std::uint32_t>(texture.height), 1 } };
    m_vk.cmd_copy_image_to_buffer(state.draws, texture.image, layout_transfer_src, state.readback.buffer, 1, &region);
    if (picture.shared)
        state.hand(state.draws, texture, was, true);
    else
        state.move(state.draws, texture, was);
    if (!state.flush())
        return false;
    if (into.width() != texture.width || into.height() != texture.height)
        into = Bitmap(texture.width, texture.height);
    std::memcpy(into.writable_pixels().data(), state.readback.mapped, bytes);
    return true;
}

}
