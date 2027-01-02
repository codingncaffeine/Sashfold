#include "gpu/vulkan/Device.h"

#include "gpu/vulkan/Library.h"

#include <algorithm>
#include <cstring>
#ifdef __linux__
#include <sys/sysmacros.h>
#endif
#include <vector>

namespace sashfold::gpu::vulkan {

using namespace vk;

namespace {

// What exporting a picture as a dmabuf takes of a device.
constexpr char const* export_extensions[] = {
    "VK_KHR_external_memory_fd",
    "VK_EXT_external_memory_dma_buf",
    "VK_KHR_image_format_list",
    "VK_EXT_image_drm_format_modifier",
};
constexpr char const* foreign_extension = "VK_EXT_queue_family_foreign";
constexpr char const* swapchain_extension = "VK_KHR_swapchain";
constexpr char const* drm_extension = "VK_EXT_physical_device_drm";

struct Candidate {
    VkPhysicalDevice device = nullptr;
    std::uint32_t queue_family = 0;
    std::string name;
    int rank = 0;
    bool software = false;
    bool exports = false;
    bool hands_over = false;
    std::uint32_t largest_picture = 0;
};

}

std::unique_ptr<Device> Device::open(DeviceWish const& wish, std::string& error)
{
    std::unique_ptr<Device> device(new Device);
    if (!device->load(wish, error) || !device->choose(wish, error) || !device->create(error))
        return nullptr;
    return device;
}

Device::~Device()
{
    if (m_device) {
        m_vk.device_wait_idle(m_device);
        m_vk.destroy_device(m_device, nullptr);
    }
    if (m_instance)
        m_vk.destroy_instance(m_instance, nullptr);
}

bool Device::load(DeviceWish const& wish, std::string& error)
{
    m_vk.library = open_loader();
    if (!m_vk.library) {
        error = std::string("Vulkan is not installed (") + loader_name() + ")";
        return false;
    }
    m_vk.get_instance_proc_addr = reinterpret_cast<decltype(m_vk.get_instance_proc_addr)>(loader_symbol(m_vk.library, "vkGetInstanceProcAddr"));
    if (!m_vk.get_instance_proc_addr || !instance_function("vkCreateInstance", m_vk.create_instance)) {
        error = "the Vulkan loader has no entry point";
        return false;
    }
    std::uint32_t version = 0;
    if (!instance_function("vkEnumerateInstanceVersion", m_vk.enumerate_instance_version) || m_vk.enumerate_instance_version(&version) != success
        || version < api_version_1_1) {
        error = "the Vulkan loader is older than 1.1";
        return false;
    }
    VkApplicationInfo const application { st::application_info, nullptr, "Sashfold", 1, "Sashfold", 1, api_version_1_1 };
    std::vector<char const*> extensions;
    if (wish.window_system)
        extensions = { "VK_KHR_surface", wish.window_system };
    VkInstanceCreateInfo const info { st::instance_create_info, nullptr, 0, &application, 0, nullptr, static_cast<std::uint32_t>(extensions.size()),
        extensions.data() };
    if (m_vk.create_instance(&info, nullptr, &m_instance) != success) {
        m_instance = nullptr;
        error = "no Vulkan driver would start";
        return false;
    }
    m_presents = wish.window_system != nullptr;
    bool all = instance_function("vkDestroyInstance", m_vk.destroy_instance)
        && instance_function("vkEnumeratePhysicalDevices", m_vk.enumerate_physical_devices)
        && instance_function("vkGetPhysicalDeviceProperties", m_vk.get_physical_device_properties)
        && instance_function("vkGetPhysicalDeviceProperties2", m_vk.get_physical_device_properties2)
        && instance_function("vkGetPhysicalDeviceQueueFamilyProperties", m_vk.get_physical_device_queue_family_properties)
        && instance_function("vkGetPhysicalDeviceMemoryProperties", m_vk.get_physical_device_memory_properties)
        && instance_function("vkEnumerateDeviceExtensionProperties", m_vk.enumerate_device_extension_properties)
        && instance_function("vkGetPhysicalDeviceFormatProperties2", m_vk.get_physical_device_format_properties2)
        && instance_function("vkGetPhysicalDeviceImageFormatProperties2", m_vk.get_physical_device_image_format_properties2)
        && instance_function("vkCreateDevice", m_vk.create_device) && instance_function("vkGetDeviceProcAddr", m_vk.get_device_proc_addr);
    if (all && m_presents)
        all = instance_function("vkDestroySurfaceKHR", m_vk.destroy_surface)
            && instance_function("vkGetPhysicalDeviceSurfaceSupportKHR", m_vk.get_physical_device_surface_support)
            && instance_function("vkGetPhysicalDeviceSurfaceCapabilitiesKHR", m_vk.get_physical_device_surface_capabilities)
            && instance_function("vkGetPhysicalDeviceSurfaceFormatsKHR", m_vk.get_physical_device_surface_formats);
    if (!all)
        error = "the Vulkan loader is missing an entry point";
    return all;
}

static DeviceIdentity identity_of(vk::Functions const& vk, VkPhysicalDevice device)
{
    VkPhysicalDeviceIDProperties id {};
    id.sType = st::physical_device_id_properties;
    VkPhysicalDeviceProperties2 with_id { st::physical_device_properties_2, &id, {} };
    vk.get_physical_device_properties2(device, &with_id);
    DeviceIdentity identity;
    std::memcpy(identity.device.data(), id.deviceUUID, 16);
    std::memcpy(identity.driver.data(), id.driverUUID, 16);
    return identity;
}

bool Device::choose(DeviceWish const& wish, std::string& error)
{
    std::uint32_t count = 0;
    m_vk.enumerate_physical_devices(m_instance, &count, nullptr);
    std::vector<VkPhysicalDevice> devices(count);
    if (count == 0 || m_vk.enumerate_physical_devices(m_instance, &count, devices.data()) < success) {
        error = "Vulkan found no device";
        return false;
    }
    devices.resize(count);
    std::optional<Candidate> best;
    std::string refused;
    for (VkPhysicalDevice const device : devices) {
        VkPhysicalDeviceProperties properties {};
        m_vk.get_physical_device_properties(device, &properties);
        Candidate candidate;
        candidate.device = device;
        candidate.name = properties.deviceName;
        candidate.software = properties.deviceType == device_type_cpu;
        std::memcpy(&candidate.largest_picture, properties.limitsAndSparseProperties + 4, sizeof candidate.largest_picture);
        auto const refuse = [&](char const* why) { refused += (refused.empty() ? "" : "; ") + candidate.name + ": " + why; };
        if (properties.apiVersion < api_version_1_1) {
            refuse("Vulkan older than 1.1");
            continue;
        }
        if (candidate.software && !wish.software_too) {
            refuse("a CPU implementation");
            continue;
        }
        std::uint32_t families = 0;
        m_vk.get_physical_device_queue_family_properties(device, &families, nullptr);
        std::vector<VkQueueFamilyProperties> family(families);
        m_vk.get_physical_device_queue_family_properties(device, &families, family.data());
        auto const drawing = std::find_if(family.begin(), family.end(),
            [](VkQueueFamilyProperties const& one) { return (one.queueFlags & queue_graphics) && one.queueCount > 0; });
        if (drawing == family.end()) {
            refuse("no queue that draws");
            continue;
        }
        candidate.queue_family = static_cast<std::uint32_t>(drawing - family.begin());

        std::uint32_t extension_count = 0;
        m_vk.enumerate_device_extension_properties(device, nullptr, &extension_count, nullptr);
        std::vector<VkExtensionProperties> extensions(extension_count);
        if (m_vk.enumerate_device_extension_properties(device, nullptr, &extension_count, extensions.data()) < success)
            extension_count = 0;
        extensions.resize(extension_count);
        auto const has = [&](char const* wanted) {
            return std::any_of(extensions.begin(), extensions.end(),
                [wanted](VkExtensionProperties const& extension) { return std::strcmp(extension.extensionName, wanted) == 0; });
        };
        candidate.exports = std::all_of(std::begin(export_extensions), std::end(export_extensions), has);
        candidate.hands_over = candidate.exports && has(foreign_extension);
        if (wish.exports && !candidate.exports) {
            refuse("cannot hand its pictures to the display server");
            continue;
        }
        if (wish.same_as && !(identity_of(m_vk, device) == *wish.same_as)) {
            refuse("not the device the pictures are for");
            continue;
        }
        if (m_presents && !has(swapchain_extension)) {
            refuse("cannot present to a window");
            continue;
        }
        switch (properties.deviceType) {
        case device_type_discrete_gpu:
            candidate.rank = 4;
            break;
        case device_type_integrated_gpu:
            candidate.rank = 3;
            break;
        case device_type_virtual_gpu:
            candidate.rank = 2;
            break;
        default:
            candidate.rank = candidate.software ? 0 : 1;
        }
#ifdef __linux__
        if (wish.display_device && has(drm_extension)) {
            VkPhysicalDeviceDrmPropertiesEXT drm { st::physical_device_drm_properties, nullptr, 0, 0, 0, 0, 0, 0 };
            VkPhysicalDeviceProperties2 with_drm { st::physical_device_properties_2, &drm, {} };
            m_vk.get_physical_device_properties2(device, &with_drm);
            auto const major_of = static_cast<std::int64_t>(major(*wish.display_device));
            auto const minor_of = static_cast<std::int64_t>(minor(*wish.display_device));
            if ((drm.hasPrimary && drm.primaryMajor == major_of && drm.primaryMinor == minor_of)
                || (drm.hasRender && drm.renderMajor == major_of && drm.renderMinor == minor_of))
                candidate.rank += 10;
        }
#endif
        if (!best || candidate.rank > best->rank)
            best = std::move(candidate);
    }
    if (!best) {
        error = "no Vulkan device will do (" + refused + ")";
        return false;
    }
    m_physical = best->device;
    m_queue_family = best->queue_family;
    m_name = best->name;
    m_software = best->software;
    m_exports = best->exports;
    m_hands_over = best->hands_over;
    m_largest_picture = best->largest_picture;
    m_vk.get_physical_device_memory_properties(m_physical, &m_memory);
    // A device that hands memory over by descriptor can take another
    // device's the same way, when both are the same GPU: which one this is.
    if (m_exports)
        m_identity = identity_of(m_vk, m_physical);
    return true;
}

VkResult Device::submit(VkSubmitInfo const& work, VkFence fence) const
{
    std::lock_guard<std::mutex> const lock(m_queue_mutex);
    return m_vk.queue_submit(m_queue, 1, &work, fence);
}

VkResult Device::present(VkPresentInfoKHR const& shown) const
{
    std::lock_guard<std::mutex> const lock(m_queue_mutex);
    return m_vk.queue_present(m_queue, &shown);
}

void Device::wait_idle() const
{
    std::lock_guard<std::mutex> const lock(m_queue_mutex);
    m_vk.device_wait_idle(m_device);
}

bool Device::create(std::string& error)
{
    float const priority = 1;
    VkDeviceQueueCreateInfo const queue { st::device_queue_create_info, nullptr, 0, m_queue_family, 1, &priority };
    std::vector<char const*> extensions;
    if (m_exports) {
        extensions.assign(std::begin(export_extensions), std::end(export_extensions));
        if (m_hands_over)
            extensions.push_back(foreign_extension);
    }
    if (m_presents)
        extensions.push_back(swapchain_extension);
    VkDeviceCreateInfo const info { st::device_create_info, nullptr, 0, 1, &queue, 0, nullptr,
        static_cast<std::uint32_t>(extensions.size()), extensions.data(), nullptr };
    if (m_vk.create_device(m_physical, &info, nullptr, &m_device) != success) {
        m_device = nullptr;
        error = m_name + " would not open";
        return false;
    }
    Functions& f = m_vk;
    bool all = device_function("vkDestroyDevice", f.destroy_device) && device_function("vkGetDeviceQueue", f.get_device_queue)
        && device_function("vkDeviceWaitIdle", f.device_wait_idle) && device_function("vkCreateCommandPool", f.create_command_pool)
        && device_function("vkDestroyCommandPool", f.destroy_command_pool)
        && device_function("vkAllocateCommandBuffers", f.allocate_command_buffers)
        && device_function("vkBeginCommandBuffer", f.begin_command_buffer) && device_function("vkEndCommandBuffer", f.end_command_buffer)
        && device_function("vkQueueSubmit", f.queue_submit) && device_function("vkCreateFence", f.create_fence)
        && device_function("vkDestroyFence", f.destroy_fence) && device_function("vkWaitForFences", f.wait_for_fences)
        && device_function("vkResetFences", f.reset_fences) && device_function("vkCreateBuffer", f.create_buffer)
        && device_function("vkDestroyBuffer", f.destroy_buffer)
        && device_function("vkGetBufferMemoryRequirements", f.get_buffer_memory_requirements)
        && device_function("vkCreateImage", f.create_image) && device_function("vkDestroyImage", f.destroy_image)
        && device_function("vkGetImageMemoryRequirements", f.get_image_memory_requirements)
        && device_function("vkGetImageSubresourceLayout", f.get_image_subresource_layout)
        && device_function("vkAllocateMemory", f.allocate_memory) && device_function("vkFreeMemory", f.free_memory)
        && device_function("vkBindBufferMemory", f.bind_buffer_memory) && device_function("vkBindImageMemory", f.bind_image_memory)
        && device_function("vkMapMemory", f.map_memory) && device_function("vkUnmapMemory", f.unmap_memory)
        && device_function("vkCreateImageView", f.create_image_view) && device_function("vkDestroyImageView", f.destroy_image_view)
        && device_function("vkCreateSampler", f.create_sampler) && device_function("vkDestroySampler", f.destroy_sampler)
        && device_function("vkCreateShaderModule", f.create_shader_module)
        && device_function("vkDestroyShaderModule", f.destroy_shader_module)
        && device_function("vkCreateRenderPass", f.create_render_pass) && device_function("vkDestroyRenderPass", f.destroy_render_pass)
        && device_function("vkCreateFramebuffer", f.create_framebuffer) && device_function("vkDestroyFramebuffer", f.destroy_framebuffer)
        && device_function("vkCreateDescriptorSetLayout", f.create_descriptor_set_layout)
        && device_function("vkDestroyDescriptorSetLayout", f.destroy_descriptor_set_layout)
        && device_function("vkCreatePipelineLayout", f.create_pipeline_layout)
        && device_function("vkDestroyPipelineLayout", f.destroy_pipeline_layout)
        && device_function("vkCreateGraphicsPipelines", f.create_graphics_pipelines)
        && device_function("vkDestroyPipeline", f.destroy_pipeline)
        && device_function("vkCreateDescriptorPool", f.create_descriptor_pool)
        && device_function("vkDestroyDescriptorPool", f.destroy_descriptor_pool)
        && device_function("vkAllocateDescriptorSets", f.allocate_descriptor_sets)
        && device_function("vkFreeDescriptorSets", f.free_descriptor_sets)
        && device_function("vkUpdateDescriptorSets", f.update_descriptor_sets)
        && device_function("vkCmdBeginRenderPass", f.cmd_begin_render_pass) && device_function("vkCmdEndRenderPass", f.cmd_end_render_pass)
        && device_function("vkCmdBindPipeline", f.cmd_bind_pipeline)
        && device_function("vkCmdBindDescriptorSets", f.cmd_bind_descriptor_sets)
        && device_function("vkCmdPushConstants", f.cmd_push_constants) && device_function("vkCmdSetViewport", f.cmd_set_viewport)
        && device_function("vkCmdSetScissor", f.cmd_set_scissor) && device_function("vkCmdDraw", f.cmd_draw)
        && device_function("vkCmdCopyBufferToImage", f.cmd_copy_buffer_to_image)
        && device_function("vkCmdCopyImageToBuffer", f.cmd_copy_image_to_buffer)
        && device_function("vkCmdPipelineBarrier", f.cmd_pipeline_barrier)
        && device_function("vkCmdBlitImage", f.cmd_blit_image);
    if (all && m_presents)
        all = device_function("vkCreateSwapchainKHR", f.create_swapchain) && device_function("vkDestroySwapchainKHR", f.destroy_swapchain)
            && device_function("vkGetSwapchainImagesKHR", f.get_swapchain_images)
            && device_function("vkAcquireNextImageKHR", f.acquire_next_image) && device_function("vkQueuePresentKHR", f.queue_present)
            && device_function("vkCreateSemaphore", f.create_semaphore) && device_function("vkDestroySemaphore", f.destroy_semaphore);
    if (all && m_exports)
        all = device_function("vkGetMemoryFdKHR", f.get_memory_fd)
            && device_function("vkGetImageDrmFormatModifierPropertiesEXT", f.get_image_drm_format_modifier_properties);
    if (!all) {
        error = m_name + " is missing an entry point";
        return false;
    }
    m_vk.get_device_queue(m_device, m_queue_family, 0, &m_queue);
    return true;
}

std::optional<std::uint32_t> Device::memory_type(std::uint32_t bits, VkFlags wanted) const
{
    for (std::uint32_t i = 0; i < m_memory.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (m_memory.memoryTypes[i].propertyFlags & wanted) == wanted)
            return i;
    }
    return std::nullopt;
}

}
