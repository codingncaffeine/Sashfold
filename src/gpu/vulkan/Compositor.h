#pragma once

// The compositor on the GPU: a frame's layers (gpu/FramePlan.h) drawn into
// a target by Vulkan. Each picture of a plan is kept as a texture for as
// long as the picture lives, so a frame that shows the same pictures at
// other places — a scroll — sends the GPU a few rectangles and nothing
// else; a picture painted on again in place sends only the part that
// changed. A target is a picture of the device's own, read back by a test,
// or one whose memory is handed to the display server as a dmabuf, which
// shows it without a copy.
//
// Everything here is called from one thread, and render() returns when the
// GPU has finished the frame.

#include "gpu/FramePlan.h"
#include "gpu/vulkan/Device.h"

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace sashfold::gpu::vulkan {

// DRM's names for the target's pixel format: blue, green, red and a fourth
// byte in memory, the fourth unused (XRGB8888) or alpha (ARGB8888).
constexpr std::uint32_t drm_format_xrgb8888 = 0x34325258;
constexpr std::uint32_t drm_format_argb8888 = 0x34325241;

class Compositor {
public:
    static std::unique_ptr<Compositor> create(std::unique_ptr<Device> device, std::string& error);
    ~Compositor();
    Compositor(Compositor const&) = delete;
    Compositor& operator=(Compositor const&) = delete;

    Device const& device() const { return *m_device; }
    // The device, for what draws on it beside this (a page painter): it
    // lives as long as whoever holds it.
    std::shared_ptr<Device const> shared_device() const { return m_device; }

    struct Target;
    // A target of the device's own.
    Target* make_target(int width, int height);
    // One to hand to the display server: its memory as a dmabuf
    // (`descriptor`, the caller's to close), laid out as one of the
    // `modifiers` the server takes for the format, in the planes said.
    struct Plane {
        std::uint32_t offset = 0;
        std::uint32_t stride = 0;
    };
    struct Exported {
        int descriptor = -1;
        std::uint64_t modifier = 0;
        std::vector<Plane> planes;
    };
    Target* make_exported_target(int width, int height, std::span<std::uint64_t const> modifiers, Exported& exported);
    void destroy_target(Target* target);
    // The modifiers this device can lay an exported target out with.
    std::vector<std::uint64_t> exportable_modifiers() const;

    // The plan drawn into the target, which is the plan's size. False when
    // the GPU would not (error() says why; lost() when the device is gone
    // for good).
    bool render(FramePlan const& plan, Target& target);
    // The picture a target of the device's own is, once drawn: left to be
    // copied from (layout_transfer_src).
    static vk::VkImage image_of(Target const& target);
    // What the target holds, as a picture.
    bool read_back(Target& target, Bitmap& into);

    std::string const& error() const { return m_error; }
    bool lost() const { return m_lost; }

    // From here on this compositor takes video frames left on its GPU by
    // their decoder (gpu::set_shared_picture_taker): the window's does,
    // while it lives. False where the device cannot.
    bool take_shared_pictures();

    struct Counts {
        std::uint64_t frames = 0;
        std::uint64_t uploads = 0; // pictures, or parts of one, sent to the GPU
        std::uint64_t uploaded_bytes = 0;
        std::size_t textures = 0; // pictures the GPU holds now
        std::uint64_t texture_bytes = 0;
        std::uint64_t drawn_there = 0; // pages' pictures drawn from where the GPU painted them, nothing sent
        std::uint64_t shared_frames = 0; // video frames drawn from where their decoder left them, nothing sent
        double render_ms = 0; // the processor's time over every frame, with the wait for the GPU
        double last_render_ms = 0;
    };
    Counts const& counts() const { return m_counts; }

private:
    struct Texture {
        vk::VkImage image = 0;
        vk::VkDeviceMemory memory = 0;
        vk::VkImageView view = 0;
        // A video frame as it was decoded has two pictures: luma above, and
        // the color differences here, at their own size.
        vk::VkImage chroma_image = 0;
        vk::VkDeviceMemory chroma_memory = 0;
        vk::VkImageView chroma_view = 0;
        int chroma_width = 0;
        int chroma_height = 0;
        bool yuv = false;
        // The two are another device's, left on the GPU by a decoder and
        // taken over here: nothing is sent to them, and each frame that
        // draws them takes them from that device and gives them back.
        bool shared = false;
        // The view is of a picture drawn on this device by the page's
        // thread, and is its painter's (raster::OnGpu).
        bool lent = false;
        vk::VkDescriptorPool pool = 0;
        vk::VkDescriptorSet set = 0;
        // The same picture read between its pixels, for a layer that is
        // scaled: made the first time one is.
        vk::VkDescriptorPool smooth_pool = 0;
        vk::VkDescriptorSet smooth_set = 0;
        // And read as a plane's shader reads it, with nothing past its
        // edges: made the first time it is drawn as a plane.
        vk::VkDescriptorPool edged_pool = 0;
        vk::VkDescriptorSet edged_set = 0;
        int width = 0;
        int height = 0;
        std::weak_ptr<void const> owner; // the picture or the decoded frame
        std::uint64_t version = 0;
        std::uint64_t used = 0; // the frame it was last drawn in
        bool empty = true; // nothing sent yet
    };
    struct Buffer {
        vk::VkBuffer buffer = 0;
        vk::VkDeviceMemory memory = 0;
        void* mapped = nullptr;
        std::uint64_t size = 0;
    };

    explicit Compositor(std::unique_ptr<Device> device);
    bool start(std::string& error);
    bool fail(char const* what, vk::VkResult result = vk::success);
    vk::VkPipeline make_pipeline(vk::VkShaderModule vertex, vk::VkShaderModule fragment, vk::VkPipelineLayout layout, bool blend,
        bool premultiplied = false);
    bool ensure_buffer(Buffer& buffer, std::uint64_t size, vk::VkFlags usage);
    void release_buffer(Buffer& buffer);
    Texture* texture_for(Layer const& layer, bool& send_all);
    bool make_image(vk::VkFormat format, int width, int height, vk::VkImage& image, vk::VkDeviceMemory& memory, vk::VkImageView& view);
    bool make_texture(Texture& texture, int width, int height);
    bool make_yuv_texture(Texture& texture, YuvPicture const& picture);
    bool take_spare(Texture& into, bool yuv, int width, int height, int chroma_width, int chroma_height);
    bool take_over(SharedPlanes::Plane const& plane, vk::VkFormat format, vk::VkFlags usage, vk::VkImage& image, vk::VkDeviceMemory& memory, vk::VkImageView& view);
    bool make_shared_texture(Texture& texture, SharedPlanes const& planes);
    bool make_set(Texture const& texture, vk::VkSampler sampler, vk::VkDescriptorPool& pool, vk::VkDescriptorSet& set);
    void release_texture(Texture& texture);
    bool finish_target(Target& target);
    void move_target(Target& target, std::int32_t layout, bool to_display);
    bool submit_and_wait();
    void forget_unused();

    std::shared_ptr<Device const> m_device;
    vk::Functions const& m_vk;
    vk::VkCommandPool m_pool = 0;
    vk::VkCommandBuffer m_commands = nullptr;
    vk::VkFence m_fence = 0;
    vk::VkRenderPass m_pass = 0;
    vk::VkSampler m_sampler = 0;
    vk::VkSampler m_smooth_sampler = 0;
    vk::VkDescriptorSetLayout m_set_layout = 0;
    vk::VkPipelineLayout m_layout = 0;
    vk::VkShaderModule m_vertex = 0;
    vk::VkShaderModule m_picture = 0;
    vk::VkShaderModule m_fill = 0;
    vk::VkPipeline m_copy_pipeline = 0;
    vk::VkPipeline m_blend_pipeline = 0;
    vk::VkPipeline m_fill_pipeline = 0;
    // A decoded video frame's own: two pictures read, and the rows that make
    // its colors after the quad's constants.
    vk::VkDescriptorSetLayout m_yuv_set_layout = 0;
    vk::VkPipelineLayout m_yuv_layout = 0;
    vk::VkShaderModule m_yuv = 0;
    vk::VkPipeline m_yuv_pipeline = 0;
    // A picture drawn as a plane (Layer::transform): its own two shaders,
    // a sampler that reads nothing past a picture's edges, and a blend of
    // colors that come premultiplied.
    vk::VkSampler m_edged_sampler = 0;
    vk::VkPipelineLayout m_plane_layout = 0;
    vk::VkShaderModule m_plane_vertex = 0;
    vk::VkShaderModule m_plane = 0;
    vk::VkPipeline m_plane_pipeline = 0;
    std::vector<vk::VkDescriptorPool> m_pools;
    std::unordered_map<void const*, Texture> m_textures;
    std::vector<std::unique_ptr<Target>> m_targets;
    Buffer m_staging;
    Buffer m_readback;
    std::string m_error;
    bool m_lost = false;
    bool m_takes_shared = false;
    bool m_refuses_shared = false; // taking planes over failed once: not tried again
    bool m_refuses_drawn = false; // the same of pictures drawn on another device
    Counts m_counts;
};

}
