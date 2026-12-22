#pragma once

// The compositor on the GPU, through Metal: a frame's plan of layers
// (gpu/FramePlan.h) drawn into a picture of the device's, held to what
// gpu::compose() gives. It is the Vulkan compositor's twin
// (gpu/vulkan/Compositor.h) for the system that has no Vulkan: the same
// textures kept for as long as their pictures live and brought up to date
// only where a plan says they changed, so a scroll sends the GPU nothing.
//
// Metal is spoken through the Objective-C runtime (platform/macos/Objc.h),
// and the shaders are Metal's own language, written in Compositor.cpp and
// compiled by the system when the compositor starts.

#include "gpu/FramePlan.h"

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>

struct objc_object;

namespace sashfold::gpu::metal {

using Object = objc_object*;

// The machine's GPU, as Metal names it.
class Device {
public:
    // Null with `error` saying why when the machine has none.
    static std::unique_ptr<Device> open(std::string& error);
    ~Device();
    Device(Device const&) = delete;
    Device& operator=(Device const&) = delete;

    std::string const& name() const { return m_name; }
    bool is_software() const { return false; }
    bool exports() const { return false; }
    std::uint32_t largest_picture() const { return 16384; }
    Object device() const { return m_device; }
    Object queue() const { return m_queue; }

private:
    Device() = default;
    Object m_device = nullptr;
    Object m_queue = nullptr;
    std::string m_name;
};

class Compositor {
public:
    static std::unique_ptr<Compositor> create(std::unique_ptr<Device> device, std::string& error);
    ~Compositor();
    Compositor(Compositor const&) = delete;
    Compositor& operator=(Compositor const&) = delete;

    Device const& device() const { return *m_device; }
    // The device, for who draws pages on it (gpu/raster/GpuPagePainter.h):
    // a picture drawn there is shown from where it is.
    std::shared_ptr<Device const> shared_device() const { return m_device; }

    // A picture of the device's to draw frames into.
    struct Target;
    Target* make_target(int width, int height);
    void destroy_target(Target* target);

    // Draws the plan, which is the target's size, and waits for the GPU.
    bool render(FramePlan const& plan, Target& target);
    // The target's picture as the device holds it (an MTLTexture, blue
    // first), for a window to show.
    static Object texture_of(Target const& target);
    // What was last drawn, as the processor reads it.
    bool read_back(Target& target, Bitmap& into);
    // Copies the target into a window's drawable (a CAMetalDrawable of the
    // target's size and format) and shows it.
    bool show(Target& target, Object drawable);

    std::string const& error() const { return m_error; }
    bool lost() const { return false; }

    struct Counts {
        std::uint64_t frames = 0;
        std::uint64_t uploads = 0; // pictures, or parts of one, sent to the GPU
        std::uint64_t uploaded_bytes = 0;
        std::size_t textures = 0; // pictures the GPU holds now
        std::uint64_t texture_bytes = 0;
        std::uint64_t drawn_there = 0;
        std::uint64_t shared_frames = 0;
        double render_ms = 0; // the processor's time over every frame, with the wait for the GPU
        double last_render_ms = 0;
    };
    Counts const& counts() const { return m_counts; }

private:
    struct Texture {
        Object image = nullptr;
        Object chroma = nullptr;
        bool yuv = false;
        int width = 0;
        int height = 0;
        int chroma_width = 0;
        int chroma_height = 0;
        std::weak_ptr<void const> owner; // the picture or the decoded frame
        std::uint64_t version = 0;
        std::uint64_t used = 0; // the frame it was last drawn in
        bool empty = true; // nothing sent yet
    };

    explicit Compositor(std::unique_ptr<Device> device);
    bool start(std::string& error);
    bool fail(std::string what);
    Object make_pipeline(char const* vertex, char const* fragment, bool blend, bool premultiplied, std::string& error);
    Object make_image(unsigned long format, int width, int height, unsigned long usage);
    Texture* texture_for(Layer const& layer, bool& send_all);
    void release_texture(Texture& texture);
    void forget_unused();

    std::shared_ptr<Device const> m_device;
    Object m_library = nullptr;
    Object m_copy_pipeline = nullptr;
    Object m_blend_pipeline = nullptr;
    Object m_fill_pipeline = nullptr;
    Object m_yuv_pipeline = nullptr;
    Object m_plane_pipeline = nullptr;
    Object m_sampler = nullptr; // the nearest pixel
    Object m_smooth_sampler = nullptr; // between the four around
    std::unordered_map<void const*, Texture> m_textures;
    Counts m_counts;
    std::string m_error;
};

}
