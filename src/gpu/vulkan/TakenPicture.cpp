#include "gpu/vulkan/TakenPicture.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <optional>

#ifdef __linux__
#include <unistd.h>
#endif

namespace sashfold::gpu::vulkan {

using namespace vk;

namespace {

VkImageSubresourceRange const whole_color { aspect_color, 0, 1, 0, 1 };
constexpr std::uint64_t patience_ns = 2'000'000'000;

void close_descriptor(int descriptor)
{
#ifdef __linux__
    ::close(descriptor);
#else
    static_cast<void>(descriptor);
#endif
}

class VulkanPixelFetcher final : public raster::PixelFetcher {
public:
    explicit VulkanPixelFetcher(std::shared_ptr<Device const> device)
        : m_device(std::move(device))
    {
    }

    std::shared_ptr<Bitmap const> fetch(SharedImage const& image) override
    {
        if (!m_device->identity() || !(image.device == *m_device->identity()))
            return nullptr;
        // One at a time: a page's pixels are asked for now and then.
        std::lock_guard const lock(m_mutex);
        Functions const& f = m_device->vk();
        VkDevice const device = m_device->device();
        TakenPicture taken;
        VkResult result = success;
        VkBuffer buffer = 0;
        VkDeviceMemory memory = 0;
        VkCommandPool pool = 0;
        VkFence fence = 0;
        std::shared_ptr<Bitmap const> read;
        if (!m_stuck && !take_over(*m_device, image.plane, shared_image_format, shared_image_usage, taken, result))
            read = copy(image.plane, taken, buffer, memory, pool, fence);
        if (m_stuck)
            return nullptr; // (the GPU may still be using what was made)
        if (fence)
            f.destroy_fence(device, fence, nullptr);
        if (pool)
            f.destroy_command_pool(device, pool, nullptr);
        if (buffer)
            f.destroy_buffer(device, buffer, nullptr);
        if (memory)
            f.free_memory(device, memory, nullptr);
        if (taken.view)
            f.destroy_image_view(device, taken.view, nullptr);
        if (taken.image)
            f.destroy_image(device, taken.image, nullptr);
        if (taken.memory)
            f.free_memory(device, taken.memory, nullptr);
        return read;
    }

private:
    std::shared_ptr<Bitmap const> copy(SharedPlanes::Plane const& plane, TakenPicture const& taken, VkBuffer& buffer, VkDeviceMemory& memory,
        VkCommandPool& pool, VkFence& fence)
    {
        Functions const& f = m_device->vk();
        VkDevice const device = m_device->device();
        std::uint64_t const bytes = static_cast<std::uint64_t>(plane.width) * static_cast<std::uint64_t>(plane.height) * 4u;
        VkBufferCreateInfo const sized { st::buffer_create_info, nullptr, 0, bytes, buffer_usage_transfer_dst, sharing_exclusive, 0, nullptr };
        if (f.create_buffer(device, &sized, nullptr, &buffer) != success)
            return nullptr;
        VkMemoryRequirements needs {};
        f.get_buffer_memory_requirements(device, buffer, &needs);
        std::optional<std::uint32_t> const type = m_device->memory_type(needs.memoryTypeBits, memory_host_visible | memory_host_coherent);
        if (!type)
            return nullptr;
        VkMemoryAllocateInfo const allocation { st::memory_allocate_info, nullptr, needs.size, *type };
        void* mapped = nullptr;
        if (f.allocate_memory(device, &allocation, nullptr, &memory) != success || f.bind_buffer_memory(device, buffer, memory, 0) != success
            || f.map_memory(device, memory, 0, bytes, 0, &mapped) != success)
            return nullptr;
        VkCommandPoolCreateInfo const pooled { st::command_pool_create_info, nullptr, command_pool_reset_command_buffer, m_device->queue_family() };
        if (f.create_command_pool(device, &pooled, nullptr, &pool) != success)
            return nullptr;
        VkCommandBufferAllocateInfo const one { st::command_buffer_allocate_info, nullptr, pool, command_buffer_level_primary, 1 };
        VkCommandBuffer commands = nullptr;
        VkFenceCreateInfo const fenced { st::fence_create_info, nullptr, 0 };
        VkCommandBufferBeginInfo const begin { st::command_buffer_begin_info, nullptr, command_buffer_one_time_submit, nullptr };
        if (f.allocate_command_buffers(device, &one, &commands) != success || f.create_fence(device, &fenced, nullptr, &fence) != success
            || f.begin_command_buffer(commands, &begin) != success)
            return nullptr;
        // Taken from the other device for the copy, and given back.
        VkImageMemoryBarrier const taken_from { st::image_memory_barrier, nullptr, 0, access_transfer_read, layout_shader_read_only,
            layout_transfer_src, queue_family_external, m_device->queue_family(), taken.image, whole_color };
        f.cmd_pipeline_barrier(commands, stage_top_of_pipe, stage_transfer, 0, 0, nullptr, 0, nullptr, 1, &taken_from);
        VkBufferImageCopy const region { 0, 0, 0, { aspect_color, 0, 0, 1 }, { 0, 0, 0 },
            { static_cast<std::uint32_t>(plane.width), static_cast<std::uint32_t>(plane.height), 1 } };
        f.cmd_copy_image_to_buffer(commands, taken.image, layout_transfer_src, buffer, 1, &region);
        VkImageMemoryBarrier const given_back { st::image_memory_barrier, nullptr, access_transfer_read, 0, layout_transfer_src,
            layout_shader_read_only, m_device->queue_family(), queue_family_external, taken.image, whole_color };
        f.cmd_pipeline_barrier(commands, stage_transfer, stage_bottom_of_pipe, 0, 0, nullptr, 0, nullptr, 1, &given_back);
        VkSubmitInfo const work { st::submit_info, nullptr, 0, nullptr, nullptr, 1, &commands, 0, nullptr };
        if (f.end_command_buffer(commands) != success || m_device->submit(work, fence) != success)
            return nullptr;
        if (f.wait_for_fences(device, 1, &fence, 1, patience_ns) != success) {
            m_stuck = true;
            return nullptr;
        }
        auto read = std::make_shared<Bitmap>(plane.width, plane.height);
        std::memcpy(read->writable_pixels().data(), mapped, bytes);
        return read;
    }

    std::shared_ptr<Device const> m_device;
    std::mutex m_mutex;
    bool m_stuck = false; // the GPU did not answer: not asked again
};

}

char const* take_over(Device const& on, SharedPlanes::Plane const& plane, VkFormat format, VkFlags usage, TakenPicture& into, VkResult& result)
{
    Functions const& f = on.vk();
    VkDevice const device = on.device();
    result = success;
    if (plane.descriptor < 0 || plane.width <= 0 || plane.height <= 0
        || static_cast<std::uint32_t>(std::max(plane.width, plane.height)) > on.largest_picture())
        return "a shared picture has no memory";
    VkExternalMemoryImageCreateInfo const external { st::external_memory_image_create_info, nullptr, external_memory_opaque_fd };
    VkImageCreateInfo const info { st::image_create_info, &external, 0, image_type_2d, format,
        { static_cast<std::uint32_t>(plane.width), static_cast<std::uint32_t>(plane.height), 1 }, 1, 1, sample_count_1, tiling_optimal, usage,
        sharing_exclusive, 0, nullptr, layout_undefined };
    if (result = f.create_image(device, &info, nullptr, &into.image); result != success)
        return "no picture over shared memory";
    // What is said of the memory has to fit the picture.
    VkMemoryRequirements needs {};
    f.get_image_memory_requirements(device, into.image, &needs);
    if (plane.allocation_size < needs.size || plane.memory_type >= 32 || !(needs.memoryTypeBits & (1u << plane.memory_type)))
        return "a shared picture is not in memory that holds it";
    // The allocation takes the descriptor for its own when it succeeds:
    // a copy of the one that came.
    int const descriptor = duplicate_descriptor(plane.descriptor);
    if (descriptor < 0)
        return "a shared picture's descriptor could not be copied";
    VkMemoryDedicatedAllocateInfo const dedicated { st::memory_dedicated_allocate_info, nullptr, into.image, 0 };
    VkImportMemoryFdInfoKHR const imported { st::import_memory_fd_info, &dedicated, external_memory_opaque_fd, descriptor };
    VkMemoryAllocateInfo const allocation { st::memory_allocate_info, &imported, plane.allocation_size, plane.memory_type };
    if (result = f.allocate_memory(device, &allocation, nullptr, &into.memory); result != success) {
        close_descriptor(descriptor);
        return "shared memory was not taken over";
    }
    if (result = f.bind_image_memory(device, into.image, into.memory, 0); result != success)
        return "shared memory would not bind";
    VkImageViewCreateInfo const viewed { st::image_view_create_info, nullptr, 0, into.image, view_type_2d, format, { 0, 0, 0, 0 }, whole_color };
    if (result = f.create_image_view(device, &viewed, nullptr, &into.view); result != success)
        return "no view of a shared picture";
    return nullptr;
}

std::shared_ptr<raster::PixelFetcher> make_pixel_fetcher(std::shared_ptr<Device const> device)
{
    return std::make_shared<VulkanPixelFetcher>(std::move(device));
}

}
