#include "gpu/vulkan/Swapchain.h"

#include <algorithm>

namespace sashfold::gpu::vulkan {

using namespace vk;

namespace {

constexpr std::uint64_t patience_ns = 1'000'000'000;
constexpr VkImageSubresourceRange whole_color { aspect_color, 0, 1, 0, 1 };

void move(Functions const& f, VkCommandBuffer commands, VkImage image, std::int32_t from, std::int32_t to, VkFlags written, VkFlags read)
{
    VkImageMemoryBarrier const barrier { st::image_memory_barrier, nullptr, written, read, from, to, queue_family_ignored, queue_family_ignored, image,
        whole_color };
    f.cmd_pipeline_barrier(commands, stage_transfer, stage_transfer | stage_bottom_of_pipe, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

}

Swapchain::Swapchain(std::shared_ptr<Device const> device)
    : m_device(std::move(device))
    , m_vk(m_device->vk())
{
}

std::unique_ptr<Swapchain> Swapchain::create(std::shared_ptr<Device const> device, VkSurfaceKHR surface, std::string& error)
{
    std::unique_ptr<Swapchain> made(new Swapchain(std::move(device)));
    made->m_surface = surface;
    if (!made->start()) {
        error = made->m_error;
        return nullptr;
    }
    return made;
}

Swapchain::~Swapchain()
{
    m_device->wait_idle();
    let_go();
    VkDevice const device = m_device->device();
    if (m_free)
        m_vk.destroy_semaphore(device, m_free, nullptr);
    if (m_fence)
        m_vk.destroy_fence(device, m_fence, nullptr);
    if (m_pool)
        m_vk.destroy_command_pool(device, m_pool, nullptr);
    if (m_surface)
        m_vk.destroy_surface(m_device->instance(), m_surface, nullptr);
}

bool Swapchain::fail(char const* what, VkResult result)
{
    m_error = what;
    if (result != success)
        m_error += " (Vulkan " + std::to_string(result) + ")";
    return false;
}

bool Swapchain::start()
{
    VkBool32 presents = 0;
    if (m_vk.get_physical_device_surface_support(m_device->physical(), m_device->queue_family(), m_surface, &presents) != success || !presents)
        return fail("the device's queue does not present to the window");
    std::uint32_t count = 0;
    m_vk.get_physical_device_surface_formats(m_device->physical(), m_surface, &count, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(count);
    if (count == 0 || m_vk.get_physical_device_surface_formats(m_device->physical(), m_surface, &count, formats.data()) < success)
        return fail("the window has no picture format");
    formats.resize(count);
    // The frame's bytes as they are: a format that encodes them once more
    // would show every color too light.
    auto const plain = std::find_if(formats.begin(), formats.end(), [](VkSurfaceFormatKHR const& one) {
        return one.colorSpace == color_space_srgb_nonlinear && (one.format == format_b8g8r8a8_unorm || one.format == format_r8g8b8a8_unorm);
    });
    if (plain == formats.end())
        return fail("the window has no plain 8-bit picture format");
    m_format = *plain;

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
    VkSemaphoreCreateInfo const semaphore { st::semaphore_create_info, nullptr, 0 };
    if (VkResult const r = m_vk.create_semaphore(device, &semaphore, nullptr, &m_free); r != success)
        return fail("no semaphore", r);
    return true;
}

void Swapchain::let_go()
{
    VkDevice const device = m_device->device();
    for (VkSemaphore const one : m_drawn)
        m_vk.destroy_semaphore(device, one, nullptr);
    m_drawn.clear();
    m_images.clear();
    if (m_swapchain)
        m_vk.destroy_swapchain(device, m_swapchain, nullptr);
    m_swapchain = 0;
    m_extent = VkExtent2D { 0, 0 };
}

bool Swapchain::make(VkSurfaceCapabilitiesKHR const& surface)
{
    m_device->wait_idle();
    let_go();
    if (!(surface.supportedUsageFlags & image_usage_transfer_dst))
        return fail("the window's pictures cannot be copied into");
    if (!(surface.supportedCompositeAlpha & composite_alpha_opaque))
        return fail("the window's pictures cannot be opaque");
    std::uint32_t pictures = std::max(surface.minImageCount + 1, 3u);
    if (surface.maxImageCount != 0)
        pictures = std::min(pictures, surface.maxImageCount);
    VkSwapchainCreateInfoKHR const info { st::swapchain_create_info, nullptr, 0, m_surface, pictures, m_format.format, m_format.colorSpace,
        surface.currentExtent, 1, image_usage_transfer_dst, sharing_exclusive, 0, nullptr, surface.currentTransform, composite_alpha_opaque,
        present_mode_fifo, 1, 0 };
    VkDevice const device = m_device->device();
    if (VkResult const r = m_vk.create_swapchain(device, &info, nullptr, &m_swapchain); r != success) {
        m_swapchain = 0;
        return fail("no swapchain", r);
    }
    std::uint32_t count = 0;
    m_vk.get_swapchain_images(device, m_swapchain, &count, nullptr);
    m_images.resize(count);
    if (count == 0 || m_vk.get_swapchain_images(device, m_swapchain, &count, m_images.data()) < success)
        return fail("the swapchain has no pictures");
    m_images.resize(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        VkSemaphoreCreateInfo const semaphore { st::semaphore_create_info, nullptr, 0 };
        VkSemaphore made = 0;
        if (VkResult const r = m_vk.create_semaphore(device, &semaphore, nullptr, &made); r != success)
            return fail("no semaphore", r);
        m_drawn.push_back(made);
    }
    m_extent = surface.currentExtent;
    return true;
}

Swapchain::Shown Swapchain::show(VkImage picture, int width, int height)
{
    VkDevice const device = m_device->device();
    // Twice at most: the window may change size between the question and the
    // answer, and the pictures are then made again.
    for (int attempt = 0; attempt < 2; ++attempt) {
        VkSurfaceCapabilitiesKHR surface {};
        if (VkResult const r = m_vk.get_physical_device_surface_capabilities(m_device->physical(), m_surface, &surface); r != success) {
            fail("the window's surface is gone", r);
            return Shown::Failed;
        }
        if (surface.currentExtent.width == 0 || surface.currentExtent.height == 0)
            return Shown::Not;
        if ((!m_swapchain || surface.currentExtent.width != m_extent.width || surface.currentExtent.height != m_extent.height) && !make(surface))
            return Shown::Failed;

        std::uint32_t index = 0;
        VkResult const acquired = m_vk.acquire_next_image(device, m_swapchain, patience_ns, m_free, 0, &index);
        if (acquired == error_out_of_date) {
            let_go();
            continue;
        }
        if (acquired == timeout || acquired == not_ready)
            return Shown::Not; // a window nothing shows gives none back
        if (acquired != success && acquired != suboptimal) {
            fail("the window gave no picture", acquired);
            return Shown::Failed;
        }

        VkCommandBufferBeginInfo const begin { st::command_buffer_begin_info, nullptr, command_buffer_one_time_submit, nullptr };
        m_vk.begin_command_buffer(m_commands, &begin);
        VkImage const shown = m_images[index];
        move(m_vk, m_commands, shown, layout_undefined, layout_transfer_dst, 0, access_transfer_write);
        bool const same = static_cast<std::uint32_t>(width) == m_extent.width && static_cast<std::uint32_t>(height) == m_extent.height;
        VkImageBlit const region { { aspect_color, 0, 0, 1 }, { { 0, 0, 0 }, { width, height, 1 } }, { aspect_color, 0, 0, 1 },
            { { 0, 0, 0 }, { static_cast<std::int32_t>(m_extent.width), static_cast<std::int32_t>(m_extent.height), 1 } } };
        m_vk.cmd_blit_image(m_commands, picture, layout_transfer_src, shown, layout_transfer_dst, 1, &region, same ? filter_nearest : filter_linear);
        move(m_vk, m_commands, shown, layout_transfer_dst, layout_present_src, access_transfer_write, 0);
        if (VkResult const r = m_vk.end_command_buffer(m_commands); r != success) {
            fail("the copy was refused", r);
            return Shown::Failed;
        }
        VkFlags const waits_at = stage_transfer;
        VkSubmitInfo const submit { st::submit_info, nullptr, 1, &m_free, &waits_at, 1, &m_commands, 1, &m_drawn[index] };
        if (VkResult const r = m_device->submit(submit, m_fence); r != success) {
            fail("the copy was not taken", r);
            return Shown::Failed;
        }
        VkPresentInfoKHR const present { st::present_info, nullptr, 1, &m_drawn[index], 1, &m_swapchain, &index, nullptr };
        VkResult const presented = m_device->present(present);
        VkResult const waited = m_vk.wait_for_fences(device, 1, &m_fence, 1, 5 * patience_ns);
        if (waited != success) {
            fail("the GPU did not finish the copy", waited);
            return Shown::Failed;
        }
        m_vk.reset_fences(device, 1, &m_fence);
        if (presented == error_out_of_date) {
            m_device->wait_idle();
            let_go();
            continue;
        }
        if (presented != success && presented != suboptimal) {
            fail("the picture was not shown", presented);
            return Shown::Failed;
        }
        return Shown::Yes;
    }
    return Shown::Not; // the window is still changing: its next frame comes
}

}
