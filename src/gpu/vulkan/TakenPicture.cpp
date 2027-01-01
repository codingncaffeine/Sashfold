#include "gpu/vulkan/TakenPicture.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <optional>
#include <vector>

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
        std::vector<std::uint8_t> bytes;
        if (!read(image.device, image.plane, shared_image_format, shared_image_usage, 4, bytes))
            return nullptr;
        return std::make_shared<Bitmap const>(image.plane.width, image.plane.height, std::move(bytes));
    }

    bool fetch(SharedPlanes const& planes, YuvPicture const& frame, std::vector<std::uint8_t>& luma, std::vector<std::uint8_t>& chroma) override
    {
        std::vector<std::uint8_t> all;
        return read(planes.device, planes.luma, format_r8_unorm, shared_plane_usage, 1, all)
            && cut(all, planes.luma, 1, Rect { frame.crop_x, frame.crop_y, frame.width, frame.height }, luma)
            && read(planes.device, planes.chroma, format_r8g8_unorm, shared_plane_usage, 2, all)
            && cut(all, planes.chroma, 2, Rect { frame.crop_x / 2, frame.crop_y / 2, frame.chroma_width, frame.chroma_height }, chroma);
    }

private:
    static bool cut(std::vector<std::uint8_t> const& from, SharedPlanes::Plane const& plane, std::size_t pixel_bytes, Rect part, std::vector<std::uint8_t>& into)
    {
        if (part.is_empty() || part.x < 0 || part.y < 0 || part.right() > plane.width || part.bottom() > plane.height)
            return false;
        std::size_t const row = static_cast<std::size_t>(part.width) * pixel_bytes;
        std::size_t const pitch = static_cast<std::size_t>(plane.width) * pixel_bytes;
        into.resize(row * static_cast<std::size_t>(part.height));
        for (std::size_t y = 0; y < static_cast<std::size_t>(part.height); ++y)
            std::memcpy(into.data() + y * row, from.data() + (static_cast<std::size_t>(part.y) + y) * pitch + static_cast<std::size_t>(part.x) * pixel_bytes, row);
        return true;
    }

    // All of a picture another device of this GPU exported.
    bool read(DeviceIdentity const& made_on, SharedPlanes::Plane const& plane, VkFormat format, VkFlags usage, std::uint64_t pixel_bytes,
        std::vector<std::uint8_t>& into)
    {
        if (!m_device->identity() || !(made_on == *m_device->identity()))
            return false;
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
        bool const done = !m_stuck && !take_over(*m_device, plane, format, usage, taken, result)
            && copy(plane, pixel_bytes, taken, buffer, memory, pool, fence, into);
        if (m_stuck)
            return false; // (the GPU may still be using what was made)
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
        return done;
    }

    bool copy(SharedPlanes::Plane const& plane, std::uint64_t pixel_bytes, TakenPicture const& taken, VkBuffer& buffer, VkDeviceMemory& memory,
        VkCommandPool& pool, VkFence& fence, std::vector<std::uint8_t>& into)
    {
        Functions const& f = m_device->vk();
        VkDevice const device = m_device->device();
        std::uint64_t const bytes = static_cast<std::uint64_t>(plane.width) * static_cast<std::uint64_t>(plane.height) * pixel_bytes;
        VkBufferCreateInfo const sized { st::buffer_create_info, nullptr, 0, bytes, buffer_usage_transfer_dst, sharing_exclusive, 0, nullptr };
        if (f.create_buffer(device, &sized, nullptr, &buffer) != success)
            return false;
        VkMemoryRequirements needs {};
        f.get_buffer_memory_requirements(device, buffer, &needs);
        std::optional<std::uint32_t> const type = m_device->memory_type(needs.memoryTypeBits, memory_host_visible | memory_host_coherent);
        if (!type)
            return false;
        VkMemoryAllocateInfo const allocation { st::memory_allocate_info, nullptr, needs.size, *type };
        void* mapped = nullptr;
        if (f.allocate_memory(device, &allocation, nullptr, &memory) != success || f.bind_buffer_memory(device, buffer, memory, 0) != success
            || f.map_memory(device, memory, 0, bytes, 0, &mapped) != success)
            return false;
        VkCommandPoolCreateInfo const pooled { st::command_pool_create_info, nullptr, command_pool_reset_command_buffer, m_device->queue_family() };
        if (f.create_command_pool(device, &pooled, nullptr, &pool) != success)
            return false;
        VkCommandBufferAllocateInfo const one { st::command_buffer_allocate_info, nullptr, pool, command_buffer_level_primary, 1 };
        VkCommandBuffer commands = nullptr;
        VkFenceCreateInfo const fenced { st::fence_create_info, nullptr, 0 };
        VkCommandBufferBeginInfo const begin { st::command_buffer_begin_info, nullptr, command_buffer_one_time_submit, nullptr };
        if (f.allocate_command_buffers(device, &one, &commands) != success || f.create_fence(device, &fenced, nullptr, &fence) != success
            || f.begin_command_buffer(commands, &begin) != success)
            return false;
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
            return false;
        if (f.wait_for_fences(device, 1, &fence, 1, patience_ns) != success) {
            m_stuck = true;
            return false;
        }
        auto const* const from = static_cast<std::uint8_t const*>(mapped);
        into.assign(from, from + bytes);
        return true;
    }

    std::shared_ptr<Device const> m_device;
    std::mutex m_mutex;
    bool m_stuck = false; // the GPU did not answer: not asked again
};

}

bool make_memory(Device const& on, int width, int height, VkFormat format, VkFlags usage, SharedPlanes::Plane& into)
{
    Functions const& f = on.vk();
    VkDevice const device = on.device();
    if (width <= 0 || height <= 0 || static_cast<std::uint32_t>(std::max(width, height)) > on.largest_picture())
        return false;
    VkExternalMemoryImageCreateInfo const external { st::external_memory_image_create_info, nullptr, external_memory_opaque_fd };
    VkImageCreateInfo const info { st::image_create_info, &external, 0, image_type_2d, format,
        { static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height), 1 }, 1, 1, sample_count_1, tiling_optimal, usage,
        sharing_exclusive, 0, nullptr, layout_undefined };
    VkImage image = 0;
    if (f.create_image(device, &info, nullptr, &image) != success)
        return false;
    VkMemoryRequirements needs {};
    f.get_image_memory_requirements(device, image, &needs);
    std::optional<std::uint32_t> type = on.memory_type(needs.memoryTypeBits, memory_device_local);
    if (!type)
        type = on.memory_type(needs.memoryTypeBits, 0);
    // Memory of the picture's own, as drivers ask of memory they export.
    VkMemoryDedicatedAllocateInfo const dedicated { st::memory_dedicated_allocate_info, nullptr, image, 0 };
    VkExportMemoryAllocateInfo const exported { st::export_memory_allocate_info, &dedicated, external_memory_opaque_fd };
    VkMemoryAllocateInfo const allocation { st::memory_allocate_info, &exported, needs.size, type.value_or(0) };
    VkDeviceMemory memory = 0;
    int descriptor = -1;
    bool made = type && f.allocate_memory(device, &allocation, nullptr, &memory) == success;
    if (made) {
        VkMemoryGetFdInfoKHR const get { st::memory_get_fd_info, nullptr, memory, external_memory_opaque_fd };
        made = f.get_memory_fd(device, &get, &descriptor) == success && descriptor >= 0;
        f.free_memory(device, memory, nullptr); // (the descriptor holds it)
    }
    f.destroy_image(device, image, nullptr);
    if (made)
        into = { descriptor, needs.size, *type, width, height };
    return made;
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
