#include "gpu/gl/Gpu.h"

#include "gpu/vulkan/Library.h"

#include <algorithm>
#include <cstring>


namespace sashfold::gpu::gl {

using namespace vk;

namespace {

struct SharedGpu {
    std::mutex lock;
    std::shared_ptr<Gpu> gpu;
};

SharedGpu& shared_gpu()
{
    // Not destroyed as the program ends: the driver may be gone by then.
    static SharedGpu* const one = new SharedGpu;
    return *one;
}

}

std::shared_ptr<Gpu> Gpu::shared(std::string& error)
{
    SharedGpu& one = shared_gpu();
    std::lock_guard const guard(one.lock);
    if (one.gpu && one.gpu->lost())
        one.gpu.reset();
    if (!one.gpu)
        one.gpu = open(error);
    return one.gpu;
}

std::shared_ptr<Gpu> Gpu::open(std::string& error)
{
    std::shared_ptr<Gpu> gpu(new Gpu);
    if (!gpu->start(error))
        return nullptr;
    return gpu;
}

#ifdef SASHFOLD_VULKAN

Gpu::~Gpu()
{
    if (m_device) {
        m_vk.device_wait_idle(m_device);
        m_vk.destroy_device(m_device, nullptr);
    }
    if (m_instance)
        m_vk.destroy_instance(m_instance, nullptr);
}

bool Gpu::start(std::string& error)
{
    DrawingFunctions& f = m_vk;
    f.library = vulkan::open_loader();
    if (!f.library) {
        error = std::string("Vulkan is not installed (") + vulkan::loader_name() + ")";
        return false;
    }
    f.get_instance_proc_addr = reinterpret_cast<decltype(f.get_instance_proc_addr)>(vulkan::loader_symbol(f.library, "vkGetInstanceProcAddr"));
    if (!f.get_instance_proc_addr) {
        error = "the Vulkan loader has no entry point";
        return false;
    }
    bool all = true;
    auto const of_instance = [&](char const* name, auto& into) {
        into = reinterpret_cast<std::remove_reference_t<decltype(into)>>(f.get_instance_proc_addr(m_instance, name));
        all = all && into != nullptr;
    };
    of_instance("vkCreateInstance", f.create_instance);
    of_instance("vkEnumerateInstanceVersion", f.enumerate_instance_version);
    std::uint32_t version = 0;
    if (!all || f.enumerate_instance_version(&version) != success || version < api_version_1_1) {
        error = "the Vulkan loader is older than 1.1";
        return false;
    }
    VkApplicationInfo const application { st::application_info, nullptr, "Sashfold", 1, "Sashfold", 1, api_version_1_1 };
    VkInstanceCreateInfo const instance { st::instance_create_info, nullptr, 0, &application, 0, nullptr, 0, nullptr };
    if (f.create_instance(&instance, nullptr, &m_instance) != success) {
        m_instance = nullptr;
        error = "no Vulkan driver would start";
        return false;
    }
    of_instance("vkDestroyInstance", f.destroy_instance);
    of_instance("vkEnumeratePhysicalDevices", f.enumerate_physical_devices);
    of_instance("vkGetPhysicalDeviceProperties", f.get_physical_device_properties);
    of_instance("vkGetPhysicalDeviceProperties2", f.get_physical_device_properties2);
    of_instance("vkGetPhysicalDeviceFeatures2", f.get_physical_device_features2);
    of_instance("vkGetPhysicalDeviceQueueFamilyProperties", f.get_physical_device_queue_family_properties);
    of_instance("vkGetPhysicalDeviceMemoryProperties", f.get_physical_device_memory_properties);
    of_instance("vkEnumerateDeviceExtensionProperties", f.enumerate_device_extension_properties);
    of_instance("vkGetPhysicalDeviceFormatProperties2", f.get_physical_device_format_properties2);
    of_instance("vkGetPhysicalDeviceImageFormatProperties2", f.get_physical_device_image_format_properties2);
    of_instance("vkCreateDevice", f.create_device);
    of_instance("vkGetDeviceProcAddr", f.get_device_proc_addr);
    if (!all) {
        error = "the Vulkan loader is missing an entry point";
        return false;
    }

    // The device: a real GPU before a virtual one before the processor.
    std::uint32_t count = 0;
    f.enumerate_physical_devices(m_instance, &count, nullptr);
    std::vector<VkPhysicalDevice> devices(count);
    if (count == 0 || f.enumerate_physical_devices(m_instance, &count, devices.data()) < success) {
        error = "Vulkan found no device";
        return false;
    }
    devices.resize(count);
    int best = -1;
    std::vector<VkExtensionProperties> extensions;
    for (VkPhysicalDevice const device : devices) {
        VkPhysicalDeviceProperties properties {};
        f.get_physical_device_properties(device, &properties);
        if (properties.apiVersion < api_version_1_1)
            continue;
        std::uint32_t families = 0;
        f.get_physical_device_queue_family_properties(device, &families, nullptr);
        std::vector<VkQueueFamilyProperties> family(families);
        f.get_physical_device_queue_family_properties(device, &families, family.data());
        auto const drawing = std::find_if(family.begin(), family.end(),
            [](VkQueueFamilyProperties const& one) { return (one.queueFlags & queue_graphics) && one.queueCount > 0; });
        if (drawing == family.end())
            continue;
        int rank = 1;
        switch (properties.deviceType) {
        case device_type_discrete_gpu:
            rank = 4;
            break;
        case device_type_integrated_gpu:
            rank = 3;
            break;
        case device_type_virtual_gpu:
            rank = 2;
            break;
        case device_type_cpu:
            rank = 0;
            break;
        default:
            break;
        }
        if (rank <= best)
            continue;
        best = rank;
        m_physical = device;
        m_queue_family = static_cast<std::uint32_t>(drawing - family.begin());
        m_name = properties.deviceName;
        m_software = properties.deviceType == device_type_cpu;
        static_assert(sizeof(VkPhysicalDeviceLimits) <= sizeof properties.limitsAndSparseProperties);
        std::memcpy(&m_limits, properties.limitsAndSparseProperties, sizeof m_limits);
    }
    if (best < 0) {
        error = "no Vulkan device will do";
        return false;
    }
    f.get_physical_device_memory_properties(m_physical, &m_memory);
    std::uint32_t extension_count = 0;
    f.enumerate_device_extension_properties(m_physical, nullptr, &extension_count, nullptr);
    extensions.resize(extension_count);
    if (f.enumerate_device_extension_properties(m_physical, nullptr, &extension_count, extensions.data()) < success)
        extension_count = 0;
    extensions.resize(extension_count);
    auto const has = [&](char const* wanted) {
        return std::any_of(extensions.begin(), extensions.end(),
            [wanted](VkExtensionProperties const& extension) { return std::strcmp(extension.extensionName, wanted) == 0; });
    };

    // What the device offers of what a context can use, asked for by name
    // and switched on when it is there.
    constexpr char const* feedback_extension = "VK_EXT_transform_feedback";
    constexpr char const* divisor_extension = "VK_EXT_vertex_attribute_divisor";
    constexpr char const* provoking_extension = "VK_EXT_provoking_vertex";
    VkPhysicalDeviceTransformFeedbackFeaturesEXT feedback { st::physical_device_transform_feedback_features, nullptr, 0, 0 };
    VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT divisor { st::physical_device_vertex_attribute_divisor_features, nullptr, 0, 0 };
    VkPhysicalDeviceProvokingVertexFeaturesEXT provoking { st::physical_device_provoking_vertex_features, nullptr, 0, 0 };
    VkPhysicalDeviceFeatures2 offered { st::physical_device_features_2, nullptr, {} };
    std::vector<char const*> enabled;
    void** tail = &offered.pNext;
    if (has(feedback_extension)) {
        *tail = &feedback;
        tail = &feedback.pNext;
    }
    if (has(divisor_extension)) {
        *tail = &divisor;
        tail = &divisor.pNext;
    }
    if (has(provoking_extension)) {
        *tail = &provoking;
        tail = &provoking.pNext;
    }
    f.get_physical_device_features2(m_physical, &offered);
    VkPhysicalDeviceFeatures const& have = offered.features;
    VkPhysicalDeviceFeatures2 wanted { st::physical_device_features_2, nullptr, {} };
    VkPhysicalDeviceFeatures& want = wanted.features;
    want.robustBufferAccess = have.robustBufferAccess;
    want.samplerAnisotropy = have.samplerAnisotropy;
    want.wideLines = have.wideLines;
    want.largePoints = have.largePoints;
    want.fullDrawIndexUint32 = have.fullDrawIndexUint32;
    want.depthBiasClamp = have.depthBiasClamp;
    want.occlusionQueryPrecise = have.occlusionQueryPrecise;
    want.independentBlend = have.independentBlend;
    m_features.independent_blend = have.independentBlend != 0;
    want.textureCompressionBC = have.textureCompressionBC;
    want.textureCompressionETC2 = have.textureCompressionETC2;
    want.textureCompressionASTC_LDR = have.textureCompressionASTC_LDR;
    m_features.robust_buffer_access = have.robustBufferAccess != 0;
    m_features.anisotropy = have.samplerAnisotropy != 0;
    m_features.wide_lines = have.wideLines != 0;
    m_features.large_points = have.largePoints != 0;
    m_features.full_index_uint32 = have.fullDrawIndexUint32 != 0;
    m_features.depth_bias_clamp = have.depthBiasClamp != 0;
    m_features.occlusion_precise = have.occlusionQueryPrecise != 0;
    m_features.compression_bc = have.textureCompressionBC != 0;
    m_features.compression_etc2 = have.textureCompressionETC2 != 0;
    m_features.compression_astc = have.textureCompressionASTC_LDR != 0;
    tail = &wanted.pNext;
    feedback.pNext = nullptr;
    divisor.pNext = nullptr;
    provoking.pNext = nullptr;
    if (feedback.transformFeedback) {
        feedback.geometryStreams = 0;
        m_features.transform_feedback = true;
        enabled.push_back(feedback_extension);
        *tail = &feedback;
        tail = &feedback.pNext;
    }
    if (divisor.vertexAttributeInstanceRateDivisor) {
        divisor.vertexAttributeInstanceRateZeroDivisor = 0;
        m_features.attribute_divisor = true;
        enabled.push_back(divisor_extension);
        *tail = &divisor;
        tail = &divisor.pNext;
    }
    if (provoking.provokingVertexLast) {
        provoking.transformFeedbackPreservesProvokingVertex = 0;
        m_features.provoking_vertex_last = true;
        enabled.push_back(provoking_extension);
        *tail = &provoking;
        tail = &provoking.pNext;
    }

    float const priority = 1;
    VkDeviceQueueCreateInfo const queue { st::device_queue_create_info, nullptr, 0, m_queue_family, 1, &priority };
    VkDeviceCreateInfo const info { st::device_create_info, &wanted, 0, 1, &queue, 0, nullptr, static_cast<std::uint32_t>(enabled.size()),
        enabled.data(), nullptr };
    if (f.create_device(m_physical, &info, nullptr, &m_device) != success) {
        m_device = nullptr;
        error = m_name + " would not open";
        return false;
    }
    auto const of_device = [&](char const* name, auto& into) {
        into = reinterpret_cast<std::remove_reference_t<decltype(into)>>(f.get_device_proc_addr(m_device, name));
        all = all && into != nullptr;
    };
    of_device("vkDestroyDevice", f.destroy_device);
    of_device("vkGetDeviceQueue", f.get_device_queue);
    of_device("vkDeviceWaitIdle", f.device_wait_idle);
    of_device("vkCreateCommandPool", f.create_command_pool);
    of_device("vkDestroyCommandPool", f.destroy_command_pool);
    of_device("vkAllocateCommandBuffers", f.allocate_command_buffers);
    of_device("vkBeginCommandBuffer", f.begin_command_buffer);
    of_device("vkEndCommandBuffer", f.end_command_buffer);
    of_device("vkQueueSubmit", f.queue_submit);
    of_device("vkCreateFence", f.create_fence);
    of_device("vkDestroyFence", f.destroy_fence);
    of_device("vkWaitForFences", f.wait_for_fences);
    of_device("vkResetFences", f.reset_fences);
    of_device("vkGetFenceStatus", f.get_fence_status);
    of_device("vkCreateBuffer", f.create_buffer);
    of_device("vkDestroyBuffer", f.destroy_buffer);
    of_device("vkGetBufferMemoryRequirements", f.get_buffer_memory_requirements);
    of_device("vkCreateImage", f.create_image);
    of_device("vkDestroyImage", f.destroy_image);
    of_device("vkGetImageMemoryRequirements", f.get_image_memory_requirements);
    of_device("vkGetImageSubresourceLayout", f.get_image_subresource_layout);
    of_device("vkAllocateMemory", f.allocate_memory);
    of_device("vkFreeMemory", f.free_memory);
    of_device("vkBindBufferMemory", f.bind_buffer_memory);
    of_device("vkBindImageMemory", f.bind_image_memory);
    of_device("vkMapMemory", f.map_memory);
    of_device("vkUnmapMemory", f.unmap_memory);
    of_device("vkCreateImageView", f.create_image_view);
    of_device("vkDestroyImageView", f.destroy_image_view);
    of_device("vkCreateSampler", f.create_sampler);
    of_device("vkDestroySampler", f.destroy_sampler);
    of_device("vkCreateShaderModule", f.create_shader_module);
    of_device("vkDestroyShaderModule", f.destroy_shader_module);
    of_device("vkCreateRenderPass", f.create_render_pass);
    of_device("vkDestroyRenderPass", f.destroy_render_pass);
    of_device("vkCreateFramebuffer", f.create_framebuffer);
    of_device("vkDestroyFramebuffer", f.destroy_framebuffer);
    of_device("vkCreateDescriptorSetLayout", f.create_descriptor_set_layout);
    of_device("vkDestroyDescriptorSetLayout", f.destroy_descriptor_set_layout);
    of_device("vkCreatePipelineLayout", f.create_pipeline_layout);
    of_device("vkDestroyPipelineLayout", f.destroy_pipeline_layout);
    of_device("vkCreateGraphicsPipelines", f.create_graphics_pipelines);
    of_device("vkDestroyPipeline", f.destroy_pipeline);
    of_device("vkCreateDescriptorPool", f.create_descriptor_pool);
    of_device("vkDestroyDescriptorPool", f.destroy_descriptor_pool);
    of_device("vkResetDescriptorPool", f.reset_descriptor_pool);
    of_device("vkAllocateDescriptorSets", f.allocate_descriptor_sets);
    of_device("vkFreeDescriptorSets", f.free_descriptor_sets);
    of_device("vkUpdateDescriptorSets", f.update_descriptor_sets);
    of_device("vkCmdBeginRenderPass", f.cmd_begin_render_pass);
    of_device("vkCmdEndRenderPass", f.cmd_end_render_pass);
    of_device("vkCmdBindPipeline", f.cmd_bind_pipeline);
    of_device("vkCmdBindDescriptorSets", f.cmd_bind_descriptor_sets);
    of_device("vkCmdPushConstants", f.cmd_push_constants);
    of_device("vkCmdSetViewport", f.cmd_set_viewport);
    of_device("vkCmdSetScissor", f.cmd_set_scissor);
    of_device("vkCmdDraw", f.cmd_draw);
    of_device("vkCmdDrawIndexed", f.cmd_draw_indexed);
    of_device("vkCmdBindVertexBuffers", f.cmd_bind_vertex_buffers);
    of_device("vkCmdBindIndexBuffer", f.cmd_bind_index_buffer);
    of_device("vkCmdClearAttachments", f.cmd_clear_attachments);
    of_device("vkCmdClearColorImage", f.cmd_clear_color_image);
    of_device("vkCmdClearDepthStencilImage", f.cmd_clear_depth_stencil_image);
    of_device("vkCmdCopyBuffer", f.cmd_copy_buffer);
    of_device("vkCmdCopyImage", f.cmd_copy_image);
    of_device("vkCmdBlitImage", f.cmd_blit_image);
    of_device("vkCmdResolveImage", f.cmd_resolve_image);
    of_device("vkCmdCopyBufferToImage", f.cmd_copy_buffer_to_image);
    of_device("vkCmdCopyImageToBuffer", f.cmd_copy_image_to_buffer);
    of_device("vkCmdPipelineBarrier", f.cmd_pipeline_barrier);
    of_device("vkCmdSetLineWidth", f.cmd_set_line_width);
    of_device("vkCmdSetDepthBias", f.cmd_set_depth_bias);
    of_device("vkCmdSetBlendConstants", f.cmd_set_blend_constants);
    of_device("vkCmdSetStencilCompareMask", f.cmd_set_stencil_compare_mask);
    of_device("vkCmdSetStencilWriteMask", f.cmd_set_stencil_write_mask);
    of_device("vkCmdSetStencilReference", f.cmd_set_stencil_reference);
    of_device("vkCreateQueryPool", f.create_query_pool);
    of_device("vkDestroyQueryPool", f.destroy_query_pool);
    of_device("vkCmdResetQueryPool", f.cmd_reset_query_pool);
    of_device("vkCmdBeginQuery", f.cmd_begin_query);
    of_device("vkCmdEndQuery", f.cmd_end_query);
    of_device("vkGetQueryPoolResults", f.get_query_pool_results);
    if (m_features.transform_feedback) {
        of_device("vkCmdBindTransformFeedbackBuffersEXT", f.cmd_bind_transform_feedback_buffers);
        of_device("vkCmdBeginTransformFeedbackEXT", f.cmd_begin_transform_feedback);
        of_device("vkCmdEndTransformFeedbackEXT", f.cmd_end_transform_feedback);
    }
    if (!all) {
        error = m_name + " is missing an entry point";
        return false;
    }
    f.get_device_queue(m_device, m_queue_family, 0, &m_queue);
    return true;
}

#else

Gpu::~Gpu() = default;

bool Gpu::start(std::string& error)
{
    error = "WebGL draws through Vulkan, which this system's build does not open";
    return false;
}

#endif

std::optional<std::uint32_t> Gpu::memory_type(std::uint32_t bits, VkFlags wanted) const
{
    for (std::uint32_t i = 0; i < m_memory.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (m_memory.memoryTypes[i].propertyFlags & wanted) == wanted)
            return i;
    }
    return std::nullopt;
}

VkFormatProperties Gpu::format_properties(VkFormat format)
{
    std::lock_guard const guard(m_formats_lock);
    auto const found = m_formats.find(format);
    if (found != m_formats.end())
        return found->second;
    VkFormatProperties2 properties { st::format_properties_2, nullptr, {} };
    m_vk.get_physical_device_format_properties2(m_physical, format, &properties);
    m_formats.emplace(format, properties.formatProperties);
    return properties.formatProperties;
}

VkResult Gpu::submit(VkCommandBuffer commands, VkFence fence)
{
    VkSubmitInfo const info { st::submit_info, nullptr, 0, nullptr, nullptr, 1, &commands, 0, nullptr };
    std::lock_guard const guard(m_queue_lock);
    VkResult const result = m_vk.queue_submit(m_queue, 1, &info, fence);
    note(result);
    return result;
}

void Gpu::wait_idle()
{
    std::lock_guard const guard(m_queue_lock);
    note(m_vk.device_wait_idle(m_device));
}

// --- Buffers and pictures -------------------------------------------------------------

std::shared_ptr<GpuBuffer> GpuBuffer::make(std::shared_ptr<Gpu> gpu, std::uint64_t size, VkFlags usage)
{
    auto made = std::make_shared<GpuBuffer>();
    made->gpu = std::move(gpu);
    Gpu& g = *made->gpu;
    DrawingFunctions const& f = g.vk();
    std::uint64_t const rounded = std::max<std::uint64_t>(size, 16);
    VkBufferCreateInfo const info { st::buffer_create_info, nullptr, 0, rounded, usage, sharing_exclusive, 0, nullptr };
    if (VkResult const r = f.create_buffer(g.device(), &info, nullptr, &made->buffer); r != success) {
        g.note(r);
        made->buffer = 0;
        return nullptr;
    }
    VkMemoryRequirements needs {};
    f.get_buffer_memory_requirements(g.device(), made->buffer, &needs);
    std::optional<std::uint32_t> const type = g.memory_type(needs.memoryTypeBits, memory_host_visible | memory_host_coherent);
    if (!type)
        return nullptr;
    VkMemoryAllocateInfo const allocation { st::memory_allocate_info, nullptr, needs.size, *type };
    if (VkResult const r = f.allocate_memory(g.device(), &allocation, nullptr, &made->memory); r != success) {
        g.note(r);
        made->memory = 0;
        return nullptr;
    }
    void* mapped = nullptr;
    if (f.bind_buffer_memory(g.device(), made->buffer, made->memory, 0) != success
        || f.map_memory(g.device(), made->memory, 0, needs.size, 0, &mapped) != success)
        return nullptr;
    made->mapped = static_cast<std::uint8_t*>(mapped);
    made->size = rounded;
    std::memset(made->mapped, 0, static_cast<std::size_t>(needs.size));
    return made;
}

GpuBuffer::~GpuBuffer()
{
    if (charged_to)
        *charged_to -= std::min(*charged_to, charged);
    if (!gpu)
        return;
    if (buffer)
        gpu->vk().destroy_buffer(gpu->device(), buffer, nullptr);
    if (memory)
        gpu->vk().free_memory(gpu->device(), memory, nullptr);
}

std::shared_ptr<GpuImage> GpuImage::make(std::shared_ptr<Gpu> gpu, ImageShape const& shape)
{
    auto made = std::make_shared<GpuImage>();
    made->gpu = std::move(gpu);
    made->shape = shape;
    Gpu& g = *made->gpu;
    DrawingFunctions const& f = g.vk();
    VkImageCreateInfo const info { st::image_create_info, nullptr, shape.flags, shape.type, shape.format, { shape.width, shape.height, shape.depth },
        shape.levels, shape.layers, shape.samples, tiling_optimal, shape.usage, sharing_exclusive, 0, nullptr, layout_undefined };
    if (VkResult const r = f.create_image(g.device(), &info, nullptr, &made->image); r != success) {
        g.note(r);
        made->image = 0;
        return nullptr;
    }
    VkMemoryRequirements needs {};
    f.get_image_memory_requirements(g.device(), made->image, &needs);
    std::optional<std::uint32_t> type = g.memory_type(needs.memoryTypeBits, memory_device_local);
    if (!type)
        type = g.memory_type(needs.memoryTypeBits, 0);
    if (!type)
        return nullptr;
    VkMemoryAllocateInfo const allocation { st::memory_allocate_info, nullptr, needs.size, *type };
    if (VkResult const r = f.allocate_memory(g.device(), &allocation, nullptr, &made->memory); r != success) {
        g.note(r);
        made->memory = 0;
        return nullptr;
    }
    if (f.bind_image_memory(g.device(), made->image, made->memory, 0) != success)
        return nullptr;
    made->bytes = needs.size;
    return made;
}

GpuImage::~GpuImage()
{
    if (charged_to)
        *charged_to -= std::min(*charged_to, charged);
    if (!gpu)
        return;
    for (auto const& [key, view] : m_views)
        gpu->vk().destroy_image_view(gpu->device(), view, nullptr);
    if (image)
        gpu->vk().destroy_image(gpu->device(), image, nullptr);
    if (memory)
        gpu->vk().free_memory(gpu->device(), memory, nullptr);
}

VkImageView GpuImage::view(ViewKey const& key)
{
    for (auto const& [have, view] : m_views) {
        if (have == key)
            return view;
    }
    VkImageViewCreateInfo const info { st::image_view_create_info, nullptr, 0, image, key.type, shape.format,
        { key.swizzle[0], key.swizzle[1], key.swizzle[2], key.swizzle[3] },
        { key.aspect, key.base_level, key.levels, key.base_layer, key.layers } };
    VkImageView made = 0;
    if (VkResult const r = gpu->vk().create_image_view(gpu->device(), &info, nullptr, &made); r != success) {
        gpu->note(r);
        return 0;
    }
    m_views.emplace_back(key, made);
    return made;
}

}
