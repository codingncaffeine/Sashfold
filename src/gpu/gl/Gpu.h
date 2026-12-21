#pragma once

// The Vulkan device every WebGL context of the process draws through, apart
// from the one the window's compositor has: a page's shaders and geometry
// are kept away from what puts the window together. A real GPU is taken
// before a CPU implementation, and a CPU implementation before nothing.
//
// The device is shared by contexts on different page threads. What Vulkan
// wants one caller at a time for is the queue, which submit() and
// wait_idle() take under a lock; everything a context makes on the device
// (its command pool, descriptor pools, pictures and buffers) is used by
// that context's thread alone, and making and destroying objects of a
// device needs no lock in Vulkan.

#include "gpu/vulkan/VulkanDrawing.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace sashfold::gpu::gl {

// What the device was opened with, of the things a context asks about.
struct GpuFeatures {
    bool robust_buffer_access = false;
    bool anisotropy = false;
    bool wide_lines = false;
    bool large_points = false;
    bool full_index_uint32 = false;
    bool depth_bias_clamp = false;
    bool occlusion_precise = false;
    bool independent_blend = false;
    bool transform_feedback = false;
    bool attribute_divisor = false;
    bool provoking_vertex_last = false;
    bool compression_bc = false;
    bool compression_etc2 = false;
    bool compression_astc = false;
};

class Gpu {
public:
    // The process's device, opened the first time a context asks for it
    // and kept; null with `error` saying why when the machine has none. A
    // device that was lost is let go, and the next call opens another.
    static std::shared_ptr<Gpu> shared(std::string& error);
    // A device of the caller's own.
    static std::shared_ptr<Gpu> open(std::string& error);
    ~Gpu();
    Gpu(Gpu const&) = delete;
    Gpu& operator=(Gpu const&) = delete;

    vk::DrawingFunctions const& vk() const { return m_vk; }
    vk::VkDevice device() const { return m_device; }
    vk::VkPhysicalDevice physical() const { return m_physical; }
    std::uint32_t queue_family() const { return m_queue_family; }
    vk::VkPhysicalDeviceLimits const& limits() const { return m_limits; }
    GpuFeatures const& features() const { return m_features; }
    std::string const& name() const { return m_name; }
    bool is_software() const { return m_software; }

    std::optional<std::uint32_t> memory_type(std::uint32_t bits, vk::VkFlags wanted) const;
    // What the device does with a format; asked once for each.
    vk::VkFormatProperties format_properties(vk::VkFormat format);

    // The queue, one caller at a time.
    vk::VkResult submit(vk::VkCommandBuffer commands, vk::VkFence fence);
    void wait_idle();

    // The device stopped answering: every context on it is lost.
    bool lost() const { return m_lost.load(std::memory_order_relaxed); }
    void note(vk::VkResult result)
    {
        if (result == vk::error_device_lost)
            m_lost.store(true, std::memory_order_relaxed);
    }
    void lose() { m_lost.store(true, std::memory_order_relaxed); }

private:
    Gpu() = default;
    bool start(std::string& error);

    vk::DrawingFunctions m_vk;
    [[maybe_unused]] vk::VkInstance m_instance = nullptr; // unused where Vulkan is not opened
    vk::VkPhysicalDevice m_physical = nullptr;
    vk::VkDevice m_device = nullptr;
    vk::VkQueue m_queue = nullptr;
    std::uint32_t m_queue_family = 0;
    vk::VkPhysicalDeviceMemoryProperties m_memory {};
    vk::VkPhysicalDeviceLimits m_limits {};
    GpuFeatures m_features;
    std::string m_name;
    bool m_software = false;
    std::atomic<bool> m_lost { false };
    std::mutex m_queue_lock;
    std::mutex m_formats_lock;
    std::unordered_map<vk::VkFormat, vk::VkFormatProperties> m_formats;
};

// A buffer on the device, in memory the processor writes and reads: a GL
// buffer's bytes, a staging buffer, the uniforms of a frame. Let go when
// the last holder does; `kept` is the mark of the context whose pending
// commands hold it (Context::keep).
struct GpuBuffer {
    std::shared_ptr<Gpu> gpu;
    vk::VkBuffer buffer = 0;
    vk::VkDeviceMemory memory = 0;
    std::uint8_t* mapped = nullptr;
    std::uint64_t size = 0;
    std::uint64_t kept = 0;
    // The count of bytes its context's objects hold, which it is taken off
    // when it goes.
    std::shared_ptr<std::uint64_t> charged_to;
    std::uint64_t charged = 0;

    // Null when the device has no memory for it. The bytes start as zero.
    static std::shared_ptr<GpuBuffer> make(std::shared_ptr<Gpu> gpu, std::uint64_t size, vk::VkFlags usage);
    ~GpuBuffer();
    GpuBuffer() = default;
    GpuBuffer(GpuBuffer const&) = delete;
    GpuBuffer& operator=(GpuBuffer const&) = delete;
};

struct ImageShape {
    std::int32_t type = vk::image_type_2d;
    vk::VkFormat format = vk::format_r8g8b8a8_unorm;
    std::uint32_t width = 1;
    std::uint32_t height = 1;
    std::uint32_t depth = 1;
    std::uint32_t levels = 1;
    std::uint32_t layers = 1;
    vk::VkFlags samples = vk::sample_count_1;
    vk::VkFlags usage = 0;
    vk::VkFlags flags = 0;
    vk::VkFlags aspect = vk::aspect_color;
    // What its nothing has for alpha: 0 none, 1 one, 2 the integer one. A
    // format without alpha kept as one with it is opaque where it is empty.
    std::uint8_t clear_alpha = 0;
};

// What a view shows of a picture.
struct ViewKey {
    std::int32_t type = vk::view_type_2d;
    std::uint32_t base_level = 0;
    std::uint32_t levels = 1;
    std::uint32_t base_layer = 0;
    std::uint32_t layers = 1;
    vk::VkFlags aspect = vk::aspect_color;
    std::int32_t swizzle[4] = { 0, 0, 0, 0 };
    bool operator==(ViewKey const&) const = default;
};

// A picture on the device: a texture's levels, a renderbuffer, the drawing
// buffer. Kept in the general layout for all its life, so it can be drawn
// into, read as a texture and copied without anything keeping count of
// where it stands.
struct GpuImage {
    std::shared_ptr<Gpu> gpu;
    vk::VkImage image = 0;
    vk::VkDeviceMemory memory = 0;
    ImageShape shape;
    std::uint64_t bytes = 0; // what its memory takes
    std::uint64_t kept = 0;
    std::shared_ptr<std::uint64_t> charged_to;
    std::uint64_t charged = 0;
    // Still in the layout it was made in, with nothing in it: the context
    // moves it and clears it before its first use.
    bool fresh = true;

    static std::shared_ptr<GpuImage> make(std::shared_ptr<Gpu> gpu, ImageShape const& shape);
    ~GpuImage();
    GpuImage() = default;
    GpuImage(GpuImage const&) = delete;
    GpuImage& operator=(GpuImage const&) = delete;

    // A view, made the first time it is asked for; 0 when the device
    // refuses it.
    vk::VkImageView view(ViewKey const& key);

private:
    std::vector<std::pair<ViewKey, vk::VkImageView>> m_views;
};

}
