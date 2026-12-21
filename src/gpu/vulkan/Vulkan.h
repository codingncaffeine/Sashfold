#pragma once

// Vulkan as the compositor uses it: the handles, structures and constants
// of the part it calls, declared here with the layout the Khronos headers
// give them on a 64-bit target, so the build needs none of those headers
// and links nothing — the loader (libvulkan.so.1) is opened at run time
// (gpu/vulkan/Device.cpp). tests/vulkan_layout_check.cpp holds every
// structure here against the real headers where a machine has them.

#include <cstddef>
#include <cstdint>

namespace sashfold::gpu::vk {

static_assert(sizeof(void*) == 8, "Vulkan's handles are declared here as a 64-bit target has them");

// Handles: the dispatchable ones are pointers; the others are 64-bit values.
using VkInstance = struct VkInstanceOpaque*;
using VkPhysicalDevice = struct VkPhysicalDeviceOpaque*;
using VkDevice = struct VkDeviceOpaque*;
using VkQueue = struct VkQueueOpaque*;
using VkCommandBuffer = struct VkCommandBufferOpaque*;
using VkDeviceMemory = std::uint64_t;
using VkBuffer = std::uint64_t;
using VkImage = std::uint64_t;
using VkImageView = std::uint64_t;
using VkCommandPool = std::uint64_t;
using VkFence = std::uint64_t;
using VkSampler = std::uint64_t;
using VkShaderModule = std::uint64_t;
using VkRenderPass = std::uint64_t;
using VkFramebuffer = std::uint64_t;
using VkDescriptorSetLayout = std::uint64_t;
using VkPipelineLayout = std::uint64_t;
using VkPipeline = std::uint64_t;
using VkPipelineCache = std::uint64_t;
using VkDescriptorPool = std::uint64_t;
using VkDescriptorSet = std::uint64_t;

using VkVoidFunction = void (*)();

using VkResult = std::int32_t;
using VkStructureType = std::int32_t;
using VkFormat = std::int32_t;
using VkFlags = std::uint32_t;
using VkBool32 = std::uint32_t;
using VkDeviceSize = std::uint64_t;

constexpr VkResult success = 0;
constexpr VkResult timeout = 2;
constexpr VkResult incomplete = 5;
constexpr VkResult error_device_lost = -4;
constexpr VkResult not_ready = 1;
constexpr VkResult suboptimal = 1000001003;
constexpr VkResult error_out_of_date = -1000001004;

namespace st {
constexpr VkStructureType application_info = 0;
constexpr VkStructureType instance_create_info = 1;
constexpr VkStructureType device_queue_create_info = 2;
constexpr VkStructureType device_create_info = 3;
constexpr VkStructureType submit_info = 4;
constexpr VkStructureType memory_allocate_info = 5;
constexpr VkStructureType fence_create_info = 8;
constexpr VkStructureType buffer_create_info = 12;
constexpr VkStructureType image_create_info = 14;
constexpr VkStructureType image_view_create_info = 15;
constexpr VkStructureType shader_module_create_info = 16;
constexpr VkStructureType pipeline_shader_stage_create_info = 18;
constexpr VkStructureType pipeline_vertex_input_state_create_info = 19;
constexpr VkStructureType pipeline_input_assembly_state_create_info = 20;
constexpr VkStructureType pipeline_viewport_state_create_info = 22;
constexpr VkStructureType pipeline_rasterization_state_create_info = 23;
constexpr VkStructureType pipeline_multisample_state_create_info = 24;
constexpr VkStructureType pipeline_color_blend_state_create_info = 26;
constexpr VkStructureType pipeline_dynamic_state_create_info = 27;
constexpr VkStructureType graphics_pipeline_create_info = 28;
constexpr VkStructureType pipeline_layout_create_info = 30;
constexpr VkStructureType sampler_create_info = 31;
constexpr VkStructureType descriptor_set_layout_create_info = 32;
constexpr VkStructureType descriptor_pool_create_info = 33;
constexpr VkStructureType descriptor_set_allocate_info = 34;
constexpr VkStructureType write_descriptor_set = 35;
constexpr VkStructureType framebuffer_create_info = 37;
constexpr VkStructureType render_pass_create_info = 38;
constexpr VkStructureType command_pool_create_info = 39;
constexpr VkStructureType command_buffer_allocate_info = 40;
constexpr VkStructureType command_buffer_begin_info = 42;
constexpr VkStructureType render_pass_begin_info = 43;
constexpr VkStructureType image_memory_barrier = 45;
constexpr VkStructureType physical_device_properties_2 = 1000059001;
constexpr VkStructureType format_properties_2 = 1000059002;
constexpr VkStructureType image_format_properties_2 = 1000059003;
constexpr VkStructureType physical_device_image_format_info_2 = 1000059004;
constexpr VkStructureType physical_device_external_image_format_info = 1000071000;
constexpr VkStructureType external_image_format_properties = 1000071001;
constexpr VkStructureType physical_device_id_properties = 1000071004;
constexpr VkStructureType external_memory_image_create_info = 1000072001;
constexpr VkStructureType export_memory_allocate_info = 1000072002;
constexpr VkStructureType import_memory_fd_info = 1000074000;
constexpr VkStructureType memory_get_fd_info = 1000074002;
constexpr VkStructureType memory_dedicated_allocate_info = 1000127001;
constexpr VkStructureType drm_format_modifier_properties_list = 1000158000;
constexpr VkStructureType physical_device_image_drm_format_modifier_info = 1000158002;
constexpr VkStructureType image_drm_format_modifier_list_create_info = 1000158003;
constexpr VkStructureType image_drm_format_modifier_properties = 1000158005;
constexpr VkStructureType physical_device_drm_properties = 1000353000;
constexpr VkStructureType semaphore_create_info = 9;
constexpr VkStructureType swapchain_create_info = 1000001000;
constexpr VkStructureType present_info = 1000001001;
}

constexpr std::uint32_t api_version_1_1 = (1u << 22) | (1u << 12);
constexpr std::uint32_t queue_family_ignored = ~0u;
constexpr std::uint32_t queue_family_foreign = ~2u; // VK_QUEUE_FAMILY_FOREIGN_EXT
constexpr std::uint32_t queue_family_external = ~1u; // VK_QUEUE_FAMILY_EXTERNAL
constexpr VkFlags external_memory_opaque_fd = 0x1;

constexpr std::int32_t device_type_integrated_gpu = 1;
constexpr std::int32_t device_type_discrete_gpu = 2;
constexpr std::int32_t device_type_virtual_gpu = 3;
constexpr std::int32_t device_type_cpu = 4;

constexpr VkFlags queue_graphics = 0x1;

constexpr VkFormat format_r8_unorm = 9;
constexpr VkFormat format_r8g8_unorm = 16;
constexpr VkFormat format_r8g8b8a8_unorm = 37;
constexpr VkFormat format_b8g8r8a8_unorm = 44;

constexpr std::int32_t image_type_2d = 1;
constexpr std::int32_t view_type_2d = 1;
constexpr std::int32_t tiling_optimal = 0;
constexpr std::int32_t tiling_drm_format_modifier = 1000158000;
constexpr VkFlags sample_count_1 = 0x1;
constexpr std::int32_t sharing_exclusive = 0;

constexpr VkFlags image_usage_transfer_src = 0x1;
constexpr VkFlags image_usage_transfer_dst = 0x2;
constexpr VkFlags image_usage_sampled = 0x4;
constexpr VkFlags image_usage_color_attachment = 0x10;
constexpr VkFlags buffer_usage_transfer_src = 0x1;
constexpr VkFlags buffer_usage_transfer_dst = 0x2;

constexpr VkFlags format_feature_sampled_image = 0x1;
constexpr VkFlags format_feature_color_attachment = 0x80;

constexpr VkFlags memory_device_local = 0x1;
constexpr VkFlags memory_host_visible = 0x2;
constexpr VkFlags memory_host_coherent = 0x4;

constexpr VkFlags aspect_color = 0x1;
constexpr VkFlags aspect_memory_plane_0 = 0x80;

constexpr std::int32_t layout_undefined = 0;
constexpr std::int32_t layout_general = 1;
constexpr std::int32_t layout_color_attachment = 2;
constexpr std::int32_t layout_shader_read_only = 5;
constexpr std::int32_t layout_transfer_src = 6;
constexpr std::int32_t layout_transfer_dst = 7;
constexpr std::int32_t layout_present_src = 1000001002;
constexpr std::int32_t color_space_srgb_nonlinear = 0;
constexpr std::int32_t present_mode_fifo = 2;
constexpr std::int32_t composite_alpha_opaque = 0x1;

constexpr VkFlags access_shader_read = 0x20;
constexpr VkFlags access_color_attachment_write = 0x100;
constexpr VkFlags access_transfer_read = 0x800;
constexpr VkFlags access_transfer_write = 0x1000;

constexpr VkFlags stage_top_of_pipe = 0x1;
constexpr VkFlags stage_fragment_shader = 0x80;
constexpr VkFlags stage_color_attachment_output = 0x400;
constexpr VkFlags stage_transfer = 0x1000;
constexpr VkFlags stage_bottom_of_pipe = 0x2000;

constexpr VkFlags shader_stage_vertex = 0x1;
constexpr VkFlags shader_stage_fragment = 0x10;

constexpr VkFlags command_pool_reset_command_buffer = 0x2;
constexpr std::int32_t command_buffer_level_primary = 0;
constexpr VkFlags command_buffer_one_time_submit = 0x1;

constexpr std::int32_t load_op_load = 0;
constexpr std::int32_t load_op_clear = 1;
constexpr std::int32_t load_op_dont_care = 2;
constexpr std::int32_t store_op_store = 0;
constexpr std::int32_t store_op_dont_care = 1;
constexpr std::int32_t bind_point_graphics = 0;
constexpr std::int32_t subpass_contents_inline = 0;

constexpr std::int32_t topology_triangle_strip = 4;
constexpr std::int32_t polygon_fill = 0;
constexpr VkFlags cull_none = 0;
constexpr std::int32_t front_face_counter_clockwise = 0;
constexpr std::int32_t blend_zero = 0;
constexpr std::int32_t blend_one = 1;
constexpr std::int32_t blend_src_alpha = 6;
constexpr std::int32_t blend_one_minus_src_alpha = 7;
constexpr std::int32_t blend_op_add = 0;
constexpr VkFlags color_write_all = 0xf;
constexpr std::int32_t dynamic_viewport = 0;
constexpr std::int32_t dynamic_scissor = 1;

constexpr std::int32_t filter_nearest = 0;
constexpr std::int32_t filter_linear = 1;
constexpr std::int32_t mipmap_nearest = 0;
constexpr std::int32_t address_clamp_to_edge = 2;
constexpr std::int32_t address_clamp_to_border = 3;

constexpr std::int32_t descriptor_combined_image_sampler = 1;
constexpr VkFlags descriptor_pool_free_descriptor_set = 0x1;

constexpr VkFlags external_memory_dma_buf = 0x200;
constexpr VkFlags external_memory_feature_exportable = 0x2;

struct VkExtent2D {
    std::uint32_t width;
    std::uint32_t height;
};

struct VkExtent3D {
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t depth;
};

struct VkOffset2D {
    std::int32_t x;
    std::int32_t y;
};

struct VkOffset3D {
    std::int32_t x;
    std::int32_t y;
    std::int32_t z;
};

struct VkRect2D {
    VkOffset2D offset;
    VkExtent2D extent;
};

struct VkApplicationInfo {
    VkStructureType sType;
    void const* pNext;
    char const* pApplicationName;
    std::uint32_t applicationVersion;
    char const* pEngineName;
    std::uint32_t engineVersion;
    std::uint32_t apiVersion;
};

struct VkInstanceCreateInfo {
    VkStructureType sType;
    void const* pNext;
    VkFlags flags;
    VkApplicationInfo const* pApplicationInfo;
    std::uint32_t enabledLayerCount;
    char const* const* ppEnabledLayerNames;
    std::uint32_t enabledExtensionCount;
    char const* const* ppEnabledExtensionNames;
};

// Only the head is read; the limits and sparse properties are kept as bytes.
struct VkPhysicalDeviceProperties {
    std::uint32_t apiVersion;
    std::uint32_t driverVersion;
    std::uint32_t vendorID;
    std::uint32_t deviceID;
    std::int32_t deviceType;
    char deviceName[256];
    std::uint8_t pipelineCacheUUID[16];
    alignas(8) std::uint8_t limitsAndSparseProperties[528];
};

struct VkPhysicalDeviceProperties2 {
    VkStructureType sType;
    void* pNext;
    VkPhysicalDeviceProperties properties;
};

// VK_EXT_physical_device_drm: the device's nodes under /dev/dri, by number.
struct VkPhysicalDeviceDrmPropertiesEXT {
    VkStructureType sType;
    void* pNext;
    VkBool32 hasPrimary;
    VkBool32 hasRender;
    std::int64_t primaryMajor;
    std::int64_t primaryMinor;
    std::int64_t renderMajor;
    std::int64_t renderMinor;
};

struct VkQueueFamilyProperties {
    VkFlags queueFlags;
    std::uint32_t queueCount;
    std::uint32_t timestampValidBits;
    VkExtent3D minImageTransferGranularity;
};

struct VkExtensionProperties {
    char extensionName[256];
    std::uint32_t specVersion;
};

struct VkDeviceQueueCreateInfo {
    VkStructureType sType;
    void const* pNext;
    VkFlags flags;
    std::uint32_t queueFamilyIndex;
    std::uint32_t queueCount;
    float const* pQueuePriorities;
};

struct VkDeviceCreateInfo {
    VkStructureType sType;
    void const* pNext;
    VkFlags flags;
    std::uint32_t queueCreateInfoCount;
    VkDeviceQueueCreateInfo const* pQueueCreateInfos;
    std::uint32_t enabledLayerCount;
    char const* const* ppEnabledLayerNames;
    std::uint32_t enabledExtensionCount;
    char const* const* ppEnabledExtensionNames;
    void const* pEnabledFeatures;
};

struct VkMemoryType {
    VkFlags propertyFlags;
    std::uint32_t heapIndex;
};

struct VkMemoryHeap {
    VkDeviceSize size;
    VkFlags flags;
};

struct VkPhysicalDeviceMemoryProperties {
    std::uint32_t memoryTypeCount;
    VkMemoryType memoryTypes[32];
    std::uint32_t memoryHeapCount;
    VkMemoryHeap memoryHeaps[16];
};

struct VkMemoryRequirements {
    VkDeviceSize size;
    VkDeviceSize alignment;
    std::uint32_t memoryTypeBits;
};

struct VkMemoryAllocateInfo {
    VkStructureType sType;
    void const* pNext;
    VkDeviceSize allocationSize;
    std::uint32_t memoryTypeIndex;
};

struct VkExportMemoryAllocateInfo {
    VkStructureType sType;
    void const* pNext;
    VkFlags handleTypes;
};

struct VkMemoryDedicatedAllocateInfo {
    VkStructureType sType;
    void const* pNext;
    VkImage image;
    VkBuffer buffer;
};

// Memory another device of the same GPU exported, taken over by its
// descriptor (which the allocation then owns).
struct VkImportMemoryFdInfoKHR {
    VkStructureType sType;
    void const* pNext;
    VkFlags handleType;
    int fd;
};

// Which GPU a device is, and which driver drives it.
struct VkPhysicalDeviceIDProperties {
    VkStructureType sType;
    void* pNext;
    std::uint8_t deviceUUID[16];
    std::uint8_t driverUUID[16];
    std::uint8_t deviceLUID[8];
    std::uint32_t deviceNodeMask;
    VkBool32 deviceLUIDValid;
};

struct VkMemoryGetFdInfoKHR {
    VkStructureType sType;
    void const* pNext;
    VkDeviceMemory memory;
    VkFlags handleType;
};

struct VkBufferCreateInfo {
    VkStructureType sType;
    void const* pNext;
    VkFlags flags;
    VkDeviceSize size;
    VkFlags usage;
    std::int32_t sharingMode;
    std::uint32_t queueFamilyIndexCount;
    std::uint32_t const* pQueueFamilyIndices;
};

struct VkImageCreateInfo {
    VkStructureType sType;
    void const* pNext;
    VkFlags flags;
    std::int32_t imageType;
    VkFormat format;
    VkExtent3D extent;
    std::uint32_t mipLevels;
    std::uint32_t arrayLayers;
    VkFlags samples;
    std::int32_t tiling;
    VkFlags usage;
    std::int32_t sharingMode;
    std::uint32_t queueFamilyIndexCount;
    std::uint32_t const* pQueueFamilyIndices;
    std::int32_t initialLayout;
};

struct VkExternalMemoryImageCreateInfo {
    VkStructureType sType;
    void const* pNext;
    VkFlags handleTypes;
};

struct VkImageDrmFormatModifierListCreateInfoEXT {
    VkStructureType sType;
    void const* pNext;
    std::uint32_t drmFormatModifierCount;
    std::uint64_t const* pDrmFormatModifiers;
};

struct VkImageDrmFormatModifierPropertiesEXT {
    VkStructureType sType;
    void* pNext;
    std::uint64_t drmFormatModifier;
};

struct VkDrmFormatModifierPropertiesEXT {
    std::uint64_t drmFormatModifier;
    std::uint32_t drmFormatModifierPlaneCount;
    VkFlags drmFormatModifierTilingFeatures;
};

struct VkDrmFormatModifierPropertiesListEXT {
    VkStructureType sType;
    void* pNext;
    std::uint32_t drmFormatModifierCount;
    VkDrmFormatModifierPropertiesEXT* pDrmFormatModifierProperties;
};

struct VkFormatProperties {
    VkFlags linearTilingFeatures;
    VkFlags optimalTilingFeatures;
    VkFlags bufferFeatures;
};

struct VkFormatProperties2 {
    VkStructureType sType;
    void* pNext;
    VkFormatProperties formatProperties;
};

struct VkPhysicalDeviceImageFormatInfo2 {
    VkStructureType sType;
    void const* pNext;
    VkFormat format;
    std::int32_t type;
    std::int32_t tiling;
    VkFlags usage;
    VkFlags flags;
};

struct VkPhysicalDeviceExternalImageFormatInfo {
    VkStructureType sType;
    void const* pNext;
    VkFlags handleType;
};

struct VkPhysicalDeviceImageDrmFormatModifierInfoEXT {
    VkStructureType sType;
    void const* pNext;
    std::uint64_t drmFormatModifier;
    std::int32_t sharingMode;
    std::uint32_t queueFamilyIndexCount;
    std::uint32_t const* pQueueFamilyIndices;
};

struct VkImageFormatProperties {
    VkExtent3D maxExtent;
    std::uint32_t maxMipLevels;
    std::uint32_t maxArrayLayers;
    VkFlags sampleCounts;
    VkDeviceSize maxResourceSize;
};

struct VkImageFormatProperties2 {
    VkStructureType sType;
    void* pNext;
    VkImageFormatProperties imageFormatProperties;
};

struct VkExternalMemoryProperties {
    VkFlags externalMemoryFeatures;
    VkFlags exportFromImportedHandleTypes;
    VkFlags compatibleHandleTypes;
};

struct VkExternalImageFormatProperties {
    VkStructureType sType;
    void* pNext;
    VkExternalMemoryProperties externalMemoryProperties;
};

struct VkComponentMapping {
    std::int32_t r;
    std::int32_t g;
    std::int32_t b;
    std::int32_t a;
};

struct VkImageSubresource {
    VkFlags aspectMask;
    std::uint32_t mipLevel;
    std::uint32_t arrayLayer;
};

struct VkImageSubresourceLayers {
    VkFlags aspectMask;
    std::uint32_t mipLevel;
    std::uint32_t baseArrayLayer;
    std::uint32_t layerCount;
};

struct VkImageSubresourceRange {
    VkFlags aspectMask;
    std::uint32_t baseMipLevel;
    std::uint32_t levelCount;
    std::uint32_t baseArrayLayer;
    std::uint32_t layerCount;
};

struct VkSubresourceLayout {
    VkDeviceSize offset;
    VkDeviceSize size;
    VkDeviceSize rowPitch;
    VkDeviceSize arrayPitch;
    VkDeviceSize depthPitch;
};

struct VkImageViewCreateInfo {
    VkStructureType sType;
    void const* pNext;
    VkFlags flags;
    VkImage image;
    std::int32_t viewType;
    VkFormat format;
    VkComponentMapping components;
    VkImageSubresourceRange subresourceRange;
};

struct VkCommandPoolCreateInfo {
    VkStructureType sType;
    void const* pNext;
    VkFlags flags;
    std::uint32_t queueFamilyIndex;
};

struct VkCommandBufferAllocateInfo {
    VkStructureType sType;
    void const* pNext;
    VkCommandPool commandPool;
    std::int32_t level;
    std::uint32_t commandBufferCount;
};

struct VkCommandBufferBeginInfo {
    VkStructureType sType;
    void const* pNext;
    VkFlags flags;
    void const* pInheritanceInfo;
};

struct VkFenceCreateInfo {
    VkStructureType sType;
    void const* pNext;
    VkFlags flags;
};

struct VkSubmitInfo {
    VkStructureType sType;
    void const* pNext;
    std::uint32_t waitSemaphoreCount;
    void const* pWaitSemaphores;
    VkFlags const* pWaitDstStageMask;
    std::uint32_t commandBufferCount;
    VkCommandBuffer const* pCommandBuffers;
    std::uint32_t signalSemaphoreCount;
    void const* pSignalSemaphores;
};

struct VkBufferImageCopy {
    VkDeviceSize bufferOffset;
    std::uint32_t bufferRowLength;
    std::uint32_t bufferImageHeight;
    VkImageSubresourceLayers imageSubresource;
    VkOffset3D imageOffset;
    VkExtent3D imageExtent;
};

struct VkImageMemoryBarrier {
    VkStructureType sType;
    void const* pNext;
    VkFlags srcAccessMask;
    VkFlags dstAccessMask;
    std::int32_t oldLayout;
    std::int32_t newLayout;
    std::uint32_t srcQueueFamilyIndex;
    std::uint32_t dstQueueFamilyIndex;
    VkImage image;
    VkImageSubresourceRange subresourceRange;
};

struct VkShaderModuleCreateInfo {
    VkStructureType sType;
    void const* pNext;
    VkFlags flags;
    std::size_t codeSize;
    std::uint32_t const* pCode;
};

struct VkSamplerCreateInfo {
    VkStructureType sType;
    void const* pNext;
    VkFlags flags;
    std::int32_t magFilter;
    std::int32_t minFilter;
    std::int32_t mipmapMode;
    std::int32_t addressModeU;
    std::int32_t addressModeV;
    std::int32_t addressModeW;
    float mipLodBias;
    VkBool32 anisotropyEnable;
    float maxAnisotropy;
    VkBool32 compareEnable;
    std::int32_t compareOp;
    float minLod;
    float maxLod;
    std::int32_t borderColor;
    VkBool32 unnormalizedCoordinates;
};

struct VkAttachmentDescription {
    VkFlags flags;
    VkFormat format;
    VkFlags samples;
    std::int32_t loadOp;
    std::int32_t storeOp;
    std::int32_t stencilLoadOp;
    std::int32_t stencilStoreOp;
    std::int32_t initialLayout;
    std::int32_t finalLayout;
};

struct VkAttachmentReference {
    std::uint32_t attachment;
    std::int32_t layout;
};

struct VkSubpassDescription {
    VkFlags flags;
    std::int32_t pipelineBindPoint;
    std::uint32_t inputAttachmentCount;
    VkAttachmentReference const* pInputAttachments;
    std::uint32_t colorAttachmentCount;
    VkAttachmentReference const* pColorAttachments;
    VkAttachmentReference const* pResolveAttachments;
    VkAttachmentReference const* pDepthStencilAttachment;
    std::uint32_t preserveAttachmentCount;
    std::uint32_t const* pPreserveAttachments;
};

struct VkRenderPassCreateInfo {
    VkStructureType sType;
    void const* pNext;
    VkFlags flags;
    std::uint32_t attachmentCount;
    VkAttachmentDescription const* pAttachments;
    std::uint32_t subpassCount;
    VkSubpassDescription const* pSubpasses;
    std::uint32_t dependencyCount;
    void const* pDependencies;
};

struct VkFramebufferCreateInfo {
    VkStructureType sType;
    void const* pNext;
    VkFlags flags;
    VkRenderPass renderPass;
    std::uint32_t attachmentCount;
    VkImageView const* pAttachments;
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t layers;
};

union VkClearValue {
    float color[4];
    struct {
        float depth;
        std::uint32_t stencil;
    } depthStencil;
};

struct VkRenderPassBeginInfo {
    VkStructureType sType;
    void const* pNext;
    VkRenderPass renderPass;
    VkFramebuffer framebuffer;
    VkRect2D renderArea;
    std::uint32_t clearValueCount;
    VkClearValue const* pClearValues;
};

struct VkDescriptorSetLayoutBinding {
    std::uint32_t binding;
    std::int32_t descriptorType;
    std::uint32_t descriptorCount;
    VkFlags stageFlags;
    VkSampler const* pImmutableSamplers;
};

struct VkDescriptorSetLayoutCreateInfo {
    VkStructureType sType;
    void const* pNext;
    VkFlags flags;
    std::uint32_t bindingCount;
    VkDescriptorSetLayoutBinding const* pBindings;
};

struct VkPushConstantRange {
    VkFlags stageFlags;
    std::uint32_t offset;
    std::uint32_t size;
};

struct VkPipelineLayoutCreateInfo {
    VkStructureType sType;
    void const* pNext;
    VkFlags flags;
    std::uint32_t setLayoutCount;
    VkDescriptorSetLayout const* pSetLayouts;
    std::uint32_t pushConstantRangeCount;
    VkPushConstantRange const* pPushConstantRanges;
};

struct VkDescriptorPoolSize {
    std::int32_t type;
    std::uint32_t descriptorCount;
};

struct VkDescriptorPoolCreateInfo {
    VkStructureType sType;
    void const* pNext;
    VkFlags flags;
    std::uint32_t maxSets;
    std::uint32_t poolSizeCount;
    VkDescriptorPoolSize const* pPoolSizes;
};

struct VkDescriptorSetAllocateInfo {
    VkStructureType sType;
    void const* pNext;
    VkDescriptorPool descriptorPool;
    std::uint32_t descriptorSetCount;
    VkDescriptorSetLayout const* pSetLayouts;
};

struct VkDescriptorImageInfo {
    VkSampler sampler;
    VkImageView imageView;
    std::int32_t imageLayout;
};

struct VkWriteDescriptorSet {
    VkStructureType sType;
    void const* pNext;
    VkDescriptorSet dstSet;
    std::uint32_t dstBinding;
    std::uint32_t dstArrayElement;
    std::uint32_t descriptorCount;
    std::int32_t descriptorType;
    VkDescriptorImageInfo const* pImageInfo;
    void const* pBufferInfo;
    void const* pTexelBufferView;
};

struct VkPipelineShaderStageCreateInfo {
    VkStructureType sType;
    void const* pNext;
    VkFlags flags;
    VkFlags stage;
    VkShaderModule module;
    char const* pName;
    void const* pSpecializationInfo;
};

struct VkPipelineVertexInputStateCreateInfo {
    VkStructureType sType;
    void const* pNext;
    VkFlags flags;
    std::uint32_t vertexBindingDescriptionCount;
    void const* pVertexBindingDescriptions;
    std::uint32_t vertexAttributeDescriptionCount;
    void const* pVertexAttributeDescriptions;
};

struct VkPipelineInputAssemblyStateCreateInfo {
    VkStructureType sType;
    void const* pNext;
    VkFlags flags;
    std::int32_t topology;
    VkBool32 primitiveRestartEnable;
};

struct VkViewport {
    float x;
    float y;
    float width;
    float height;
    float minDepth;
    float maxDepth;
};

struct VkPipelineViewportStateCreateInfo {
    VkStructureType sType;
    void const* pNext;
    VkFlags flags;
    std::uint32_t viewportCount;
    VkViewport const* pViewports;
    std::uint32_t scissorCount;
    VkRect2D const* pScissors;
};

struct VkPipelineRasterizationStateCreateInfo {
    VkStructureType sType;
    void const* pNext;
    VkFlags flags;
    VkBool32 depthClampEnable;
    VkBool32 rasterizerDiscardEnable;
    std::int32_t polygonMode;
    VkFlags cullMode;
    std::int32_t frontFace;
    VkBool32 depthBiasEnable;
    float depthBiasConstantFactor;
    float depthBiasClamp;
    float depthBiasSlopeFactor;
    float lineWidth;
};

struct VkPipelineMultisampleStateCreateInfo {
    VkStructureType sType;
    void const* pNext;
    VkFlags flags;
    VkFlags rasterizationSamples;
    VkBool32 sampleShadingEnable;
    float minSampleShading;
    std::uint32_t const* pSampleMask;
    VkBool32 alphaToCoverageEnable;
    VkBool32 alphaToOneEnable;
};

struct VkPipelineColorBlendAttachmentState {
    VkBool32 blendEnable;
    std::int32_t srcColorBlendFactor;
    std::int32_t dstColorBlendFactor;
    std::int32_t colorBlendOp;
    std::int32_t srcAlphaBlendFactor;
    std::int32_t dstAlphaBlendFactor;
    std::int32_t alphaBlendOp;
    VkFlags colorWriteMask;
};

struct VkPipelineColorBlendStateCreateInfo {
    VkStructureType sType;
    void const* pNext;
    VkFlags flags;
    VkBool32 logicOpEnable;
    std::int32_t logicOp;
    std::uint32_t attachmentCount;
    VkPipelineColorBlendAttachmentState const* pAttachments;
    float blendConstants[4];
};

struct VkPipelineDynamicStateCreateInfo {
    VkStructureType sType;
    void const* pNext;
    VkFlags flags;
    std::uint32_t dynamicStateCount;
    std::int32_t const* pDynamicStates;
};

struct VkGraphicsPipelineCreateInfo {
    VkStructureType sType;
    void const* pNext;
    VkFlags flags;
    std::uint32_t stageCount;
    VkPipelineShaderStageCreateInfo const* pStages;
    VkPipelineVertexInputStateCreateInfo const* pVertexInputState;
    VkPipelineInputAssemblyStateCreateInfo const* pInputAssemblyState;
    void const* pTessellationState;
    VkPipelineViewportStateCreateInfo const* pViewportState;
    VkPipelineRasterizationStateCreateInfo const* pRasterizationState;
    VkPipelineMultisampleStateCreateInfo const* pMultisampleState;
    void const* pDepthStencilState;
    VkPipelineColorBlendStateCreateInfo const* pColorBlendState;
    VkPipelineDynamicStateCreateInfo const* pDynamicState;
    VkPipelineLayout layout;
    VkRenderPass renderPass;
    std::uint32_t subpass;
    VkPipeline basePipelineHandle;
    std::int32_t basePipelineIndex;
};

// The entry points the compositor calls, found through the loader.
struct VkImageBlit {
    VkImageSubresourceLayers srcSubresource;
    VkOffset3D srcOffsets[2];
    VkImageSubresourceLayers dstSubresource;
    VkOffset3D dstOffsets[2];
};

// --- A window's surface and its swapchain (VK_KHR_surface, VK_KHR_swapchain) ----

using VkSurfaceKHR = std::uint64_t;
using VkSwapchainKHR = std::uint64_t;
using VkSemaphore = std::uint64_t;

struct VkSemaphoreCreateInfo {
    VkStructureType sType;
    void const* pNext;
    VkFlags flags;
};
struct VkSurfaceCapabilitiesKHR {
    std::uint32_t minImageCount;
    std::uint32_t maxImageCount;
    VkExtent2D currentExtent;
    VkExtent2D minImageExtent;
    VkExtent2D maxImageExtent;
    std::uint32_t maxImageArrayLayers;
    VkFlags supportedTransforms;
    std::int32_t currentTransform;
    VkFlags supportedCompositeAlpha;
    VkFlags supportedUsageFlags;
};
struct VkSurfaceFormatKHR {
    VkFormat format;
    std::int32_t colorSpace;
};
struct VkSwapchainCreateInfoKHR {
    VkStructureType sType;
    void const* pNext;
    VkFlags flags;
    VkSurfaceKHR surface;
    std::uint32_t minImageCount;
    VkFormat imageFormat;
    std::int32_t imageColorSpace;
    VkExtent2D imageExtent;
    std::uint32_t imageArrayLayers;
    VkFlags imageUsage;
    std::int32_t imageSharingMode;
    std::uint32_t queueFamilyIndexCount;
    std::uint32_t const* pQueueFamilyIndices;
    std::int32_t preTransform;
    std::int32_t compositeAlpha;
    std::int32_t presentMode;
    VkBool32 clipped;
    VkSwapchainKHR oldSwapchain;
};
struct VkPresentInfoKHR {
    VkStructureType sType;
    void const* pNext;
    std::uint32_t waitSemaphoreCount;
    VkSemaphore const* pWaitSemaphores;
    std::uint32_t swapchainCount;
    VkSwapchainKHR const* pSwapchains;
    std::uint32_t const* pImageIndices;
    VkResult* pResults;
};

struct Functions {
    void* library = nullptr;
    VkVoidFunction (*get_instance_proc_addr)(VkInstance, char const*) = nullptr;
    VkVoidFunction (*get_device_proc_addr)(VkDevice, char const*) = nullptr;
    VkResult (*enumerate_instance_version)(std::uint32_t*) = nullptr;
    VkResult (*create_instance)(VkInstanceCreateInfo const*, void const*, VkInstance*) = nullptr;
    void (*destroy_instance)(VkInstance, void const*) = nullptr;
    VkResult (*enumerate_physical_devices)(VkInstance, std::uint32_t*, VkPhysicalDevice*) = nullptr;
    void (*get_physical_device_properties)(VkPhysicalDevice, VkPhysicalDeviceProperties*) = nullptr;
    void (*get_physical_device_properties2)(VkPhysicalDevice, VkPhysicalDeviceProperties2*) = nullptr;
    void (*get_physical_device_queue_family_properties)(VkPhysicalDevice, std::uint32_t*, VkQueueFamilyProperties*) = nullptr;
    void (*get_physical_device_memory_properties)(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties*) = nullptr;
    VkResult (*enumerate_device_extension_properties)(VkPhysicalDevice, char const*, std::uint32_t*, VkExtensionProperties*) = nullptr;
    void (*get_physical_device_format_properties2)(VkPhysicalDevice, VkFormat, VkFormatProperties2*) = nullptr;
    VkResult (*get_physical_device_image_format_properties2)(VkPhysicalDevice, VkPhysicalDeviceImageFormatInfo2 const*, VkImageFormatProperties2*) = nullptr;
    VkResult (*create_device)(VkPhysicalDevice, VkDeviceCreateInfo const*, void const*, VkDevice*) = nullptr;

    void (*destroy_device)(VkDevice, void const*) = nullptr;
    void (*get_device_queue)(VkDevice, std::uint32_t, std::uint32_t, VkQueue*) = nullptr;
    VkResult (*device_wait_idle)(VkDevice) = nullptr;
    VkResult (*create_command_pool)(VkDevice, VkCommandPoolCreateInfo const*, void const*, VkCommandPool*) = nullptr;
    void (*destroy_command_pool)(VkDevice, VkCommandPool, void const*) = nullptr;
    VkResult (*allocate_command_buffers)(VkDevice, VkCommandBufferAllocateInfo const*, VkCommandBuffer*) = nullptr;
    VkResult (*begin_command_buffer)(VkCommandBuffer, VkCommandBufferBeginInfo const*) = nullptr;
    VkResult (*end_command_buffer)(VkCommandBuffer) = nullptr;
    VkResult (*queue_submit)(VkQueue, std::uint32_t, VkSubmitInfo const*, VkFence) = nullptr;
    VkResult (*create_fence)(VkDevice, VkFenceCreateInfo const*, void const*, VkFence*) = nullptr;
    void (*destroy_fence)(VkDevice, VkFence, void const*) = nullptr;
    VkResult (*wait_for_fences)(VkDevice, std::uint32_t, VkFence const*, VkBool32, std::uint64_t) = nullptr;
    VkResult (*reset_fences)(VkDevice, std::uint32_t, VkFence const*) = nullptr;
    VkResult (*create_buffer)(VkDevice, VkBufferCreateInfo const*, void const*, VkBuffer*) = nullptr;
    void (*destroy_buffer)(VkDevice, VkBuffer, void const*) = nullptr;
    void (*get_buffer_memory_requirements)(VkDevice, VkBuffer, VkMemoryRequirements*) = nullptr;
    VkResult (*create_image)(VkDevice, VkImageCreateInfo const*, void const*, VkImage*) = nullptr;
    void (*destroy_image)(VkDevice, VkImage, void const*) = nullptr;
    void (*get_image_memory_requirements)(VkDevice, VkImage, VkMemoryRequirements*) = nullptr;
    void (*get_image_subresource_layout)(VkDevice, VkImage, VkImageSubresource const*, VkSubresourceLayout*) = nullptr;
    VkResult (*allocate_memory)(VkDevice, VkMemoryAllocateInfo const*, void const*, VkDeviceMemory*) = nullptr;
    void (*free_memory)(VkDevice, VkDeviceMemory, void const*) = nullptr;
    VkResult (*bind_buffer_memory)(VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize) = nullptr;
    VkResult (*bind_image_memory)(VkDevice, VkImage, VkDeviceMemory, VkDeviceSize) = nullptr;
    VkResult (*map_memory)(VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, VkFlags, void**) = nullptr;
    void (*unmap_memory)(VkDevice, VkDeviceMemory) = nullptr;
    VkResult (*create_image_view)(VkDevice, VkImageViewCreateInfo const*, void const*, VkImageView*) = nullptr;
    void (*destroy_image_view)(VkDevice, VkImageView, void const*) = nullptr;
    VkResult (*create_sampler)(VkDevice, VkSamplerCreateInfo const*, void const*, VkSampler*) = nullptr;
    void (*destroy_sampler)(VkDevice, VkSampler, void const*) = nullptr;
    VkResult (*create_shader_module)(VkDevice, VkShaderModuleCreateInfo const*, void const*, VkShaderModule*) = nullptr;
    void (*destroy_shader_module)(VkDevice, VkShaderModule, void const*) = nullptr;
    VkResult (*create_render_pass)(VkDevice, VkRenderPassCreateInfo const*, void const*, VkRenderPass*) = nullptr;
    void (*destroy_render_pass)(VkDevice, VkRenderPass, void const*) = nullptr;
    VkResult (*create_framebuffer)(VkDevice, VkFramebufferCreateInfo const*, void const*, VkFramebuffer*) = nullptr;
    void (*destroy_framebuffer)(VkDevice, VkFramebuffer, void const*) = nullptr;
    VkResult (*create_descriptor_set_layout)(VkDevice, VkDescriptorSetLayoutCreateInfo const*, void const*, VkDescriptorSetLayout*) = nullptr;
    void (*destroy_descriptor_set_layout)(VkDevice, VkDescriptorSetLayout, void const*) = nullptr;
    VkResult (*create_pipeline_layout)(VkDevice, VkPipelineLayoutCreateInfo const*, void const*, VkPipelineLayout*) = nullptr;
    void (*destroy_pipeline_layout)(VkDevice, VkPipelineLayout, void const*) = nullptr;
    VkResult (*create_graphics_pipelines)(VkDevice, VkPipelineCache, std::uint32_t, VkGraphicsPipelineCreateInfo const*, void const*, VkPipeline*) = nullptr;
    void (*destroy_pipeline)(VkDevice, VkPipeline, void const*) = nullptr;
    VkResult (*create_descriptor_pool)(VkDevice, VkDescriptorPoolCreateInfo const*, void const*, VkDescriptorPool*) = nullptr;
    void (*destroy_descriptor_pool)(VkDevice, VkDescriptorPool, void const*) = nullptr;
    VkResult (*allocate_descriptor_sets)(VkDevice, VkDescriptorSetAllocateInfo const*, VkDescriptorSet*) = nullptr;
    VkResult (*free_descriptor_sets)(VkDevice, VkDescriptorPool, std::uint32_t, VkDescriptorSet const*) = nullptr;
    void (*update_descriptor_sets)(VkDevice, std::uint32_t, VkWriteDescriptorSet const*, std::uint32_t, void const*) = nullptr;
    void (*cmd_begin_render_pass)(VkCommandBuffer, VkRenderPassBeginInfo const*, std::int32_t) = nullptr;
    void (*cmd_end_render_pass)(VkCommandBuffer) = nullptr;
    void (*cmd_bind_pipeline)(VkCommandBuffer, std::int32_t, VkPipeline) = nullptr;
    void (*cmd_bind_descriptor_sets)(VkCommandBuffer, std::int32_t, VkPipelineLayout, std::uint32_t, std::uint32_t, VkDescriptorSet const*, std::uint32_t, std::uint32_t const*) = nullptr;
    void (*cmd_push_constants)(VkCommandBuffer, VkPipelineLayout, VkFlags, std::uint32_t, std::uint32_t, void const*) = nullptr;
    void (*cmd_set_viewport)(VkCommandBuffer, std::uint32_t, std::uint32_t, VkViewport const*) = nullptr;
    void (*cmd_set_scissor)(VkCommandBuffer, std::uint32_t, std::uint32_t, VkRect2D const*) = nullptr;
    void (*cmd_draw)(VkCommandBuffer, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t) = nullptr;
    void (*cmd_copy_buffer_to_image)(VkCommandBuffer, VkBuffer, VkImage, std::int32_t, std::uint32_t, VkBufferImageCopy const*) = nullptr;
    void (*cmd_copy_image_to_buffer)(VkCommandBuffer, VkImage, std::int32_t, VkBuffer, std::uint32_t, VkBufferImageCopy const*) = nullptr;
    void (*cmd_pipeline_barrier)(VkCommandBuffer, VkFlags, VkFlags, VkFlags, std::uint32_t, void const*, std::uint32_t, void const*, std::uint32_t, VkImageMemoryBarrier const*) = nullptr;
    void (*cmd_blit_image)(VkCommandBuffer, VkImage, std::int32_t, VkImage, std::int32_t, std::uint32_t, VkImageBlit const*, std::int32_t) = nullptr;
    // With the extensions that present to a window.
    void (*destroy_surface)(VkInstance, VkSurfaceKHR, void const*) = nullptr;
    VkResult (*get_physical_device_surface_support)(VkPhysicalDevice, std::uint32_t, VkSurfaceKHR, VkBool32*) = nullptr;
    VkResult (*get_physical_device_surface_capabilities)(VkPhysicalDevice, VkSurfaceKHR, VkSurfaceCapabilitiesKHR*) = nullptr;
    VkResult (*get_physical_device_surface_formats)(VkPhysicalDevice, VkSurfaceKHR, std::uint32_t*, VkSurfaceFormatKHR*) = nullptr;
    VkResult (*create_swapchain)(VkDevice, VkSwapchainCreateInfoKHR const*, void const*, VkSwapchainKHR*) = nullptr;
    void (*destroy_swapchain)(VkDevice, VkSwapchainKHR, void const*) = nullptr;
    VkResult (*get_swapchain_images)(VkDevice, VkSwapchainKHR, std::uint32_t*, VkImage*) = nullptr;
    VkResult (*acquire_next_image)(VkDevice, VkSwapchainKHR, std::uint64_t, VkSemaphore, VkFence, std::uint32_t*) = nullptr;
    VkResult (*queue_present)(VkQueue, VkPresentInfoKHR const*) = nullptr;
    VkResult (*create_semaphore)(VkDevice, VkSemaphoreCreateInfo const*, void const*, VkSemaphore*) = nullptr;
    void (*destroy_semaphore)(VkDevice, VkSemaphore, void const*) = nullptr;
    // With the extensions that export a picture's memory as a dmabuf.
    VkResult (*get_memory_fd)(VkDevice, VkMemoryGetFdInfoKHR const*, int*) = nullptr;
    VkResult (*get_image_drm_format_modifier_properties)(VkDevice, VkImage, VkImageDrmFormatModifierPropertiesEXT*) = nullptr;
};

}
