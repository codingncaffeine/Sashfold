#pragma once

// Vulkan as the GL state uses it (gpu/gl): what drawing a page's own
// geometry takes beyond the compositor's part in Vulkan.h — depth and
// stencil, vertex input, every blend and comparison, the formats of the
// WebGL tables, copies between pictures, queries and transform feedback.
// Declared with the layout the Khronos headers give, and held against them
// by tools/vulkan-layout-check.py: every constant here names the Khronos
// one it stands for in the comment that follows it.

#include "gpu/vulkan/Vulkan.h"

namespace sashfold::gpu::vk {

using VkQueryPool = std::uint64_t;

constexpr VkResult not_ready = 1; // VK_NOT_READY
constexpr VkResult error_out_of_host_memory = -1; // VK_ERROR_OUT_OF_HOST_MEMORY
constexpr VkResult error_out_of_device_memory = -2; // VK_ERROR_OUT_OF_DEVICE_MEMORY

constexpr std::uint64_t whole_size = ~std::uint64_t { 0 }; // VK_WHOLE_SIZE
constexpr std::uint32_t attachment_unused = ~0u; // VK_ATTACHMENT_UNUSED
constexpr std::uint32_t remaining_mip_levels = ~0u; // VK_REMAINING_MIP_LEVELS
constexpr std::uint32_t remaining_array_layers = ~0u; // VK_REMAINING_ARRAY_LAYERS

namespace st {
constexpr VkStructureType query_pool_create_info = 11; // VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO
constexpr VkStructureType pipeline_depth_stencil_state_create_info = 25; // VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO
constexpr VkStructureType memory_barrier = 46; // VK_STRUCTURE_TYPE_MEMORY_BARRIER
constexpr VkStructureType physical_device_features_2 = 1000059000; // VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2
constexpr VkStructureType physical_device_transform_feedback_features = 1000028000; // VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT
constexpr VkStructureType physical_device_vertex_attribute_divisor_features = 1000190002; // VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT
constexpr VkStructureType pipeline_vertex_input_divisor_state_create_info = 1000190001; // VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT
constexpr VkStructureType physical_device_provoking_vertex_features = 1000254000; // VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT
constexpr VkStructureType pipeline_rasterization_provoking_vertex_state_create_info = 1000254001; // VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT
}

// The formats of the WebGL tables, and of vertex data.
constexpr VkFormat format_undefined = 0; // VK_FORMAT_UNDEFINED
constexpr VkFormat format_r8_unorm = 9; // VK_FORMAT_R8_UNORM
constexpr VkFormat format_r8_snorm = 10; // VK_FORMAT_R8_SNORM
constexpr VkFormat format_r8_uscaled = 11; // VK_FORMAT_R8_USCALED
constexpr VkFormat format_r8_sscaled = 12; // VK_FORMAT_R8_SSCALED
constexpr VkFormat format_r8_uint = 13; // VK_FORMAT_R8_UINT
constexpr VkFormat format_r8_sint = 14; // VK_FORMAT_R8_SINT
constexpr VkFormat format_r8g8_unorm = 16; // VK_FORMAT_R8G8_UNORM
constexpr VkFormat format_r8g8_snorm = 17; // VK_FORMAT_R8G8_SNORM
constexpr VkFormat format_r8g8_uscaled = 18; // VK_FORMAT_R8G8_USCALED
constexpr VkFormat format_r8g8_sscaled = 19; // VK_FORMAT_R8G8_SSCALED
constexpr VkFormat format_r8g8_uint = 20; // VK_FORMAT_R8G8_UINT
constexpr VkFormat format_r8g8_sint = 21; // VK_FORMAT_R8G8_SINT
constexpr VkFormat format_r8g8b8_unorm = 23; // VK_FORMAT_R8G8B8_UNORM
constexpr VkFormat format_r8g8b8_snorm = 24; // VK_FORMAT_R8G8B8_SNORM
constexpr VkFormat format_r8g8b8_uscaled = 25; // VK_FORMAT_R8G8B8_USCALED
constexpr VkFormat format_r8g8b8_sscaled = 26; // VK_FORMAT_R8G8B8_SSCALED
constexpr VkFormat format_r8g8b8_uint = 27; // VK_FORMAT_R8G8B8_UINT
constexpr VkFormat format_r8g8b8_sint = 28; // VK_FORMAT_R8G8B8_SINT
constexpr VkFormat format_r8g8b8a8_snorm = 38; // VK_FORMAT_R8G8B8A8_SNORM
constexpr VkFormat format_r8g8b8a8_uscaled = 39; // VK_FORMAT_R8G8B8A8_USCALED
constexpr VkFormat format_r8g8b8a8_sscaled = 40; // VK_FORMAT_R8G8B8A8_SSCALED
constexpr VkFormat format_r8g8b8a8_uint = 41; // VK_FORMAT_R8G8B8A8_UINT
constexpr VkFormat format_r8g8b8a8_sint = 42; // VK_FORMAT_R8G8B8A8_SINT
constexpr VkFormat format_r8g8b8a8_srgb = 43; // VK_FORMAT_R8G8B8A8_SRGB
constexpr VkFormat format_a2b10g10r10_unorm = 64; // VK_FORMAT_A2B10G10R10_UNORM_PACK32
constexpr VkFormat format_a2b10g10r10_snorm = 65; // VK_FORMAT_A2B10G10R10_SNORM_PACK32
constexpr VkFormat format_a2b10g10r10_uscaled = 66; // VK_FORMAT_A2B10G10R10_USCALED_PACK32
constexpr VkFormat format_a2b10g10r10_sscaled = 67; // VK_FORMAT_A2B10G10R10_SSCALED_PACK32
constexpr VkFormat format_a2b10g10r10_uint = 68; // VK_FORMAT_A2B10G10R10_UINT_PACK32
constexpr VkFormat format_a2b10g10r10_sint = 69; // VK_FORMAT_A2B10G10R10_SINT_PACK32
constexpr VkFormat format_r16_unorm = 70; // VK_FORMAT_R16_UNORM
constexpr VkFormat format_r16_snorm = 71; // VK_FORMAT_R16_SNORM
constexpr VkFormat format_r16_uscaled = 72; // VK_FORMAT_R16_USCALED
constexpr VkFormat format_r16_sscaled = 73; // VK_FORMAT_R16_SSCALED
constexpr VkFormat format_r16_uint = 74; // VK_FORMAT_R16_UINT
constexpr VkFormat format_r16_sint = 75; // VK_FORMAT_R16_SINT
constexpr VkFormat format_r16_sfloat = 76; // VK_FORMAT_R16_SFLOAT
constexpr VkFormat format_r16g16_unorm = 77; // VK_FORMAT_R16G16_UNORM
constexpr VkFormat format_r16g16_snorm = 78; // VK_FORMAT_R16G16_SNORM
constexpr VkFormat format_r16g16_uscaled = 79; // VK_FORMAT_R16G16_USCALED
constexpr VkFormat format_r16g16_sscaled = 80; // VK_FORMAT_R16G16_SSCALED
constexpr VkFormat format_r16g16_uint = 81; // VK_FORMAT_R16G16_UINT
constexpr VkFormat format_r16g16_sint = 82; // VK_FORMAT_R16G16_SINT
constexpr VkFormat format_r16g16_sfloat = 83; // VK_FORMAT_R16G16_SFLOAT
constexpr VkFormat format_r16g16b16_unorm = 84; // VK_FORMAT_R16G16B16_UNORM
constexpr VkFormat format_r16g16b16_snorm = 85; // VK_FORMAT_R16G16B16_SNORM
constexpr VkFormat format_r16g16b16_uscaled = 86; // VK_FORMAT_R16G16B16_USCALED
constexpr VkFormat format_r16g16b16_sscaled = 87; // VK_FORMAT_R16G16B16_SSCALED
constexpr VkFormat format_r16g16b16_uint = 88; // VK_FORMAT_R16G16B16_UINT
constexpr VkFormat format_r16g16b16_sint = 89; // VK_FORMAT_R16G16B16_SINT
constexpr VkFormat format_r16g16b16_sfloat = 90; // VK_FORMAT_R16G16B16_SFLOAT
constexpr VkFormat format_r16g16b16a16_unorm = 91; // VK_FORMAT_R16G16B16A16_UNORM
constexpr VkFormat format_r16g16b16a16_snorm = 92; // VK_FORMAT_R16G16B16A16_SNORM
constexpr VkFormat format_r16g16b16a16_uscaled = 93; // VK_FORMAT_R16G16B16A16_USCALED
constexpr VkFormat format_r16g16b16a16_sscaled = 94; // VK_FORMAT_R16G16B16A16_SSCALED
constexpr VkFormat format_r16g16b16a16_uint = 95; // VK_FORMAT_R16G16B16A16_UINT
constexpr VkFormat format_r16g16b16a16_sint = 96; // VK_FORMAT_R16G16B16A16_SINT
constexpr VkFormat format_r16g16b16a16_sfloat = 97; // VK_FORMAT_R16G16B16A16_SFLOAT
constexpr VkFormat format_r32_uint = 98; // VK_FORMAT_R32_UINT
constexpr VkFormat format_r32_sint = 99; // VK_FORMAT_R32_SINT
constexpr VkFormat format_r32_sfloat = 100; // VK_FORMAT_R32_SFLOAT
constexpr VkFormat format_r32g32_uint = 101; // VK_FORMAT_R32G32_UINT
constexpr VkFormat format_r32g32_sint = 102; // VK_FORMAT_R32G32_SINT
constexpr VkFormat format_r32g32_sfloat = 103; // VK_FORMAT_R32G32_SFLOAT
constexpr VkFormat format_r32g32b32_uint = 104; // VK_FORMAT_R32G32B32_UINT
constexpr VkFormat format_r32g32b32_sint = 105; // VK_FORMAT_R32G32B32_SINT
constexpr VkFormat format_r32g32b32_sfloat = 106; // VK_FORMAT_R32G32B32_SFLOAT
constexpr VkFormat format_r32g32b32a32_uint = 107; // VK_FORMAT_R32G32B32A32_UINT
constexpr VkFormat format_r32g32b32a32_sint = 108; // VK_FORMAT_R32G32B32A32_SINT
constexpr VkFormat format_r32g32b32a32_sfloat = 109; // VK_FORMAT_R32G32B32A32_SFLOAT
constexpr VkFormat format_b10g11r11_ufloat = 122; // VK_FORMAT_B10G11R11_UFLOAT_PACK32
constexpr VkFormat format_e5b9g9r9_ufloat = 123; // VK_FORMAT_E5B9G9R9_UFLOAT_PACK32
constexpr VkFormat format_d16_unorm = 124; // VK_FORMAT_D16_UNORM
constexpr VkFormat format_x8_d24_unorm = 125; // VK_FORMAT_X8_D24_UNORM_PACK32
constexpr VkFormat format_d32_sfloat = 126; // VK_FORMAT_D32_SFLOAT
constexpr VkFormat format_s8_uint = 127; // VK_FORMAT_S8_UINT
constexpr VkFormat format_d24_unorm_s8_uint = 129; // VK_FORMAT_D24_UNORM_S8_UINT
constexpr VkFormat format_d32_sfloat_s8_uint = 130; // VK_FORMAT_D32_SFLOAT_S8_UINT
constexpr VkFormat format_bc1_rgb_unorm = 131; // VK_FORMAT_BC1_RGB_UNORM_BLOCK
constexpr VkFormat format_bc1_rgb_srgb = 132; // VK_FORMAT_BC1_RGB_SRGB_BLOCK
constexpr VkFormat format_bc1_rgba_unorm = 133; // VK_FORMAT_BC1_RGBA_UNORM_BLOCK
constexpr VkFormat format_bc1_rgba_srgb = 134; // VK_FORMAT_BC1_RGBA_SRGB_BLOCK
constexpr VkFormat format_bc2_unorm = 135; // VK_FORMAT_BC2_UNORM_BLOCK
constexpr VkFormat format_bc2_srgb = 136; // VK_FORMAT_BC2_SRGB_BLOCK
constexpr VkFormat format_bc3_unorm = 137; // VK_FORMAT_BC3_UNORM_BLOCK
constexpr VkFormat format_bc3_srgb = 138; // VK_FORMAT_BC3_SRGB_BLOCK
constexpr VkFormat format_etc2_r8g8b8_unorm = 147; // VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK
constexpr VkFormat format_etc2_r8g8b8_srgb = 148; // VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK
constexpr VkFormat format_etc2_r8g8b8a1_unorm = 149; // VK_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK
constexpr VkFormat format_etc2_r8g8b8a1_srgb = 150; // VK_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK
constexpr VkFormat format_etc2_r8g8b8a8_unorm = 151; // VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK
constexpr VkFormat format_etc2_r8g8b8a8_srgb = 152; // VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK
constexpr VkFormat format_eac_r11_unorm = 153; // VK_FORMAT_EAC_R11_UNORM_BLOCK
constexpr VkFormat format_eac_r11_snorm = 154; // VK_FORMAT_EAC_R11_SNORM_BLOCK
constexpr VkFormat format_eac_r11g11_unorm = 155; // VK_FORMAT_EAC_R11G11_UNORM_BLOCK
constexpr VkFormat format_eac_r11g11_snorm = 156; // VK_FORMAT_EAC_R11G11_SNORM_BLOCK
constexpr VkFormat format_astc_4x4_unorm = 157; // VK_FORMAT_ASTC_4x4_UNORM_BLOCK
constexpr VkFormat format_astc_4x4_srgb = 158; // VK_FORMAT_ASTC_4x4_SRGB_BLOCK

constexpr std::int32_t image_type_3d = 2; // VK_IMAGE_TYPE_3D
constexpr std::int32_t view_type_3d = 2; // VK_IMAGE_VIEW_TYPE_3D
constexpr std::int32_t view_type_cube = 3; // VK_IMAGE_VIEW_TYPE_CUBE
constexpr std::int32_t view_type_2d_array = 5; // VK_IMAGE_VIEW_TYPE_2D_ARRAY
constexpr VkFlags image_create_cube_compatible = 0x10; // VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT
constexpr VkFlags image_create_2d_array_compatible = 0x20; // VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT
constexpr VkFlags sample_count_2 = 0x2; // VK_SAMPLE_COUNT_2_BIT
constexpr VkFlags sample_count_4 = 0x4; // VK_SAMPLE_COUNT_4_BIT
constexpr VkFlags sample_count_8 = 0x8; // VK_SAMPLE_COUNT_8_BIT

constexpr VkFlags image_usage_depth_stencil_attachment = 0x20; // VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
constexpr VkFlags buffer_usage_uniform_buffer = 0x10; // VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT
constexpr VkFlags buffer_usage_index_buffer = 0x40; // VK_BUFFER_USAGE_INDEX_BUFFER_BIT
constexpr VkFlags buffer_usage_vertex_buffer = 0x80; // VK_BUFFER_USAGE_VERTEX_BUFFER_BIT
constexpr VkFlags buffer_usage_transform_feedback_buffer = 0x800; // VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT

constexpr VkFlags format_feature_vertex_buffer = 0x40; // VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT
constexpr VkFlags format_feature_color_attachment_blend = 0x100; // VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT
constexpr VkFlags format_feature_depth_stencil_attachment = 0x200; // VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT
constexpr VkFlags format_feature_blit_src = 0x400; // VK_FORMAT_FEATURE_BLIT_SRC_BIT
constexpr VkFlags format_feature_blit_dst = 0x800; // VK_FORMAT_FEATURE_BLIT_DST_BIT
constexpr VkFlags format_feature_sampled_image_filter_linear = 0x1000; // VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT

constexpr VkFlags aspect_depth = 0x2; // VK_IMAGE_ASPECT_DEPTH_BIT
constexpr VkFlags aspect_stencil = 0x4; // VK_IMAGE_ASPECT_STENCIL_BIT

constexpr VkFlags access_memory_read = 0x8000; // VK_ACCESS_MEMORY_READ_BIT
constexpr VkFlags access_memory_write = 0x10000; // VK_ACCESS_MEMORY_WRITE_BIT
constexpr VkFlags stage_all_commands = 0x10000; // VK_PIPELINE_STAGE_ALL_COMMANDS_BIT

constexpr std::int32_t topology_point_list = 0; // VK_PRIMITIVE_TOPOLOGY_POINT_LIST
constexpr std::int32_t topology_line_list = 1; // VK_PRIMITIVE_TOPOLOGY_LINE_LIST
constexpr std::int32_t topology_line_strip = 2; // VK_PRIMITIVE_TOPOLOGY_LINE_STRIP
constexpr std::int32_t topology_triangle_list = 3; // VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST
constexpr std::int32_t topology_triangle_fan = 5; // VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN
constexpr VkFlags cull_front = 0x1; // VK_CULL_MODE_FRONT_BIT
constexpr VkFlags cull_back = 0x2; // VK_CULL_MODE_BACK_BIT
constexpr VkFlags cull_front_and_back = 0x3; // VK_CULL_MODE_FRONT_AND_BACK
constexpr std::int32_t front_face_clockwise = 1; // VK_FRONT_FACE_CLOCKWISE

constexpr std::int32_t compare_never = 0; // VK_COMPARE_OP_NEVER
constexpr std::int32_t compare_less = 1; // VK_COMPARE_OP_LESS
constexpr std::int32_t compare_equal = 2; // VK_COMPARE_OP_EQUAL
constexpr std::int32_t compare_less_or_equal = 3; // VK_COMPARE_OP_LESS_OR_EQUAL
constexpr std::int32_t compare_greater = 4; // VK_COMPARE_OP_GREATER
constexpr std::int32_t compare_not_equal = 5; // VK_COMPARE_OP_NOT_EQUAL
constexpr std::int32_t compare_greater_or_equal = 6; // VK_COMPARE_OP_GREATER_OR_EQUAL
constexpr std::int32_t compare_always = 7; // VK_COMPARE_OP_ALWAYS

constexpr std::int32_t stencil_keep = 0; // VK_STENCIL_OP_KEEP
constexpr std::int32_t stencil_zero = 1; // VK_STENCIL_OP_ZERO
constexpr std::int32_t stencil_replace = 2; // VK_STENCIL_OP_REPLACE
constexpr std::int32_t stencil_increment_and_clamp = 3; // VK_STENCIL_OP_INCREMENT_AND_CLAMP
constexpr std::int32_t stencil_decrement_and_clamp = 4; // VK_STENCIL_OP_DECREMENT_AND_CLAMP
constexpr std::int32_t stencil_invert = 5; // VK_STENCIL_OP_INVERT
constexpr std::int32_t stencil_increment_and_wrap = 6; // VK_STENCIL_OP_INCREMENT_AND_WRAP
constexpr std::int32_t stencil_decrement_and_wrap = 7; // VK_STENCIL_OP_DECREMENT_AND_WRAP
constexpr VkFlags stencil_face_front = 0x1; // VK_STENCIL_FACE_FRONT_BIT
constexpr VkFlags stencil_face_back = 0x2; // VK_STENCIL_FACE_BACK_BIT

constexpr std::int32_t blend_src_color = 2; // VK_BLEND_FACTOR_SRC_COLOR
constexpr std::int32_t blend_one_minus_src_color = 3; // VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR
constexpr std::int32_t blend_dst_color = 4; // VK_BLEND_FACTOR_DST_COLOR
constexpr std::int32_t blend_one_minus_dst_color = 5; // VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR
constexpr std::int32_t blend_dst_alpha = 8; // VK_BLEND_FACTOR_DST_ALPHA
constexpr std::int32_t blend_one_minus_dst_alpha = 9; // VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA
constexpr std::int32_t blend_constant_color = 10; // VK_BLEND_FACTOR_CONSTANT_COLOR
constexpr std::int32_t blend_one_minus_constant_color = 11; // VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR
constexpr std::int32_t blend_constant_alpha = 12; // VK_BLEND_FACTOR_CONSTANT_ALPHA
constexpr std::int32_t blend_one_minus_constant_alpha = 13; // VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA
constexpr std::int32_t blend_src_alpha_saturate = 14; // VK_BLEND_FACTOR_SRC_ALPHA_SATURATE
constexpr std::int32_t blend_op_subtract = 1; // VK_BLEND_OP_SUBTRACT
constexpr std::int32_t blend_op_reverse_subtract = 2; // VK_BLEND_OP_REVERSE_SUBTRACT
constexpr std::int32_t blend_op_min = 3; // VK_BLEND_OP_MIN
constexpr std::int32_t blend_op_max = 4; // VK_BLEND_OP_MAX

constexpr std::int32_t dynamic_line_width = 2; // VK_DYNAMIC_STATE_LINE_WIDTH
constexpr std::int32_t dynamic_depth_bias = 3; // VK_DYNAMIC_STATE_DEPTH_BIAS
constexpr std::int32_t dynamic_blend_constants = 4; // VK_DYNAMIC_STATE_BLEND_CONSTANTS
constexpr std::int32_t dynamic_stencil_compare_mask = 6; // VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK
constexpr std::int32_t dynamic_stencil_write_mask = 7; // VK_DYNAMIC_STATE_STENCIL_WRITE_MASK
constexpr std::int32_t dynamic_stencil_reference = 8; // VK_DYNAMIC_STATE_STENCIL_REFERENCE

constexpr std::int32_t mipmap_linear = 1; // VK_SAMPLER_MIPMAP_MODE_LINEAR
constexpr std::int32_t address_repeat = 0; // VK_SAMPLER_ADDRESS_MODE_REPEAT
constexpr std::int32_t address_mirrored_repeat = 1; // VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT

constexpr std::int32_t descriptor_uniform_buffer = 6; // VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
constexpr std::int32_t descriptor_uniform_buffer_dynamic = 8; // VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC

constexpr std::int32_t index_type_uint16 = 0; // VK_INDEX_TYPE_UINT16
constexpr std::int32_t index_type_uint32 = 1; // VK_INDEX_TYPE_UINT32
constexpr std::int32_t input_rate_vertex = 0; // VK_VERTEX_INPUT_RATE_VERTEX
constexpr std::int32_t input_rate_instance = 1; // VK_VERTEX_INPUT_RATE_INSTANCE

constexpr std::int32_t query_type_occlusion = 0; // VK_QUERY_TYPE_OCCLUSION
constexpr std::int32_t query_type_transform_feedback_stream = 1000028004; // VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT
constexpr VkFlags query_result_64 = 0x1; // VK_QUERY_RESULT_64_BIT
constexpr VkFlags query_result_wait = 0x2; // VK_QUERY_RESULT_WAIT_BIT

constexpr std::int32_t swizzle_identity = 0; // VK_COMPONENT_SWIZZLE_IDENTITY
constexpr std::int32_t swizzle_zero = 1; // VK_COMPONENT_SWIZZLE_ZERO
constexpr std::int32_t swizzle_one = 2; // VK_COMPONENT_SWIZZLE_ONE
constexpr std::int32_t swizzle_r = 3; // VK_COMPONENT_SWIZZLE_R
constexpr std::int32_t swizzle_g = 4; // VK_COMPONENT_SWIZZLE_G
constexpr std::int32_t swizzle_b = 5; // VK_COMPONENT_SWIZZLE_B
constexpr std::int32_t swizzle_a = 6; // VK_COMPONENT_SWIZZLE_A

constexpr std::int32_t provoking_vertex_last = 1; // VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT

struct VkPhysicalDeviceLimits {
    std::uint32_t maxImageDimension1D;
    std::uint32_t maxImageDimension2D;
    std::uint32_t maxImageDimension3D;
    std::uint32_t maxImageDimensionCube;
    std::uint32_t maxImageArrayLayers;
    std::uint32_t maxTexelBufferElements;
    std::uint32_t maxUniformBufferRange;
    std::uint32_t maxStorageBufferRange;
    std::uint32_t maxPushConstantsSize;
    std::uint32_t maxMemoryAllocationCount;
    std::uint32_t maxSamplerAllocationCount;
    VkDeviceSize bufferImageGranularity;
    VkDeviceSize sparseAddressSpaceSize;
    std::uint32_t maxBoundDescriptorSets;
    std::uint32_t maxPerStageDescriptorSamplers;
    std::uint32_t maxPerStageDescriptorUniformBuffers;
    std::uint32_t maxPerStageDescriptorStorageBuffers;
    std::uint32_t maxPerStageDescriptorSampledImages;
    std::uint32_t maxPerStageDescriptorStorageImages;
    std::uint32_t maxPerStageDescriptorInputAttachments;
    std::uint32_t maxPerStageResources;
    std::uint32_t maxDescriptorSetSamplers;
    std::uint32_t maxDescriptorSetUniformBuffers;
    std::uint32_t maxDescriptorSetUniformBuffersDynamic;
    std::uint32_t maxDescriptorSetStorageBuffers;
    std::uint32_t maxDescriptorSetStorageBuffersDynamic;
    std::uint32_t maxDescriptorSetSampledImages;
    std::uint32_t maxDescriptorSetStorageImages;
    std::uint32_t maxDescriptorSetInputAttachments;
    std::uint32_t maxVertexInputAttributes;
    std::uint32_t maxVertexInputBindings;
    std::uint32_t maxVertexInputAttributeOffset;
    std::uint32_t maxVertexInputBindingStride;
    std::uint32_t maxVertexOutputComponents;
    std::uint32_t maxTessellationGenerationLevel;
    std::uint32_t maxTessellationPatchSize;
    std::uint32_t maxTessellationControlPerVertexInputComponents;
    std::uint32_t maxTessellationControlPerVertexOutputComponents;
    std::uint32_t maxTessellationControlPerPatchOutputComponents;
    std::uint32_t maxTessellationControlTotalOutputComponents;
    std::uint32_t maxTessellationEvaluationInputComponents;
    std::uint32_t maxTessellationEvaluationOutputComponents;
    std::uint32_t maxGeometryShaderInvocations;
    std::uint32_t maxGeometryInputComponents;
    std::uint32_t maxGeometryOutputComponents;
    std::uint32_t maxGeometryOutputVertices;
    std::uint32_t maxGeometryTotalOutputComponents;
    std::uint32_t maxFragmentInputComponents;
    std::uint32_t maxFragmentOutputAttachments;
    std::uint32_t maxFragmentDualSrcAttachments;
    std::uint32_t maxFragmentCombinedOutputResources;
    std::uint32_t maxComputeSharedMemorySize;
    std::uint32_t maxComputeWorkGroupCount[3];
    std::uint32_t maxComputeWorkGroupInvocations;
    std::uint32_t maxComputeWorkGroupSize[3];
    std::uint32_t subPixelPrecisionBits;
    std::uint32_t subTexelPrecisionBits;
    std::uint32_t mipmapPrecisionBits;
    std::uint32_t maxDrawIndexedIndexValue;
    std::uint32_t maxDrawIndirectCount;
    float maxSamplerLodBias;
    float maxSamplerAnisotropy;
    std::uint32_t maxViewports;
    std::uint32_t maxViewportDimensions[2];
    float viewportBoundsRange[2];
    std::uint32_t viewportSubPixelBits;
    std::size_t minMemoryMapAlignment;
    VkDeviceSize minTexelBufferOffsetAlignment;
    VkDeviceSize minUniformBufferOffsetAlignment;
    VkDeviceSize minStorageBufferOffsetAlignment;
    std::int32_t minTexelOffset;
    std::uint32_t maxTexelOffset;
    std::int32_t minTexelGatherOffset;
    std::uint32_t maxTexelGatherOffset;
    float minInterpolationOffset;
    float maxInterpolationOffset;
    std::uint32_t subPixelInterpolationOffsetBits;
    std::uint32_t maxFramebufferWidth;
    std::uint32_t maxFramebufferHeight;
    std::uint32_t maxFramebufferLayers;
    VkFlags framebufferColorSampleCounts;
    VkFlags framebufferDepthSampleCounts;
    VkFlags framebufferStencilSampleCounts;
    VkFlags framebufferNoAttachmentsSampleCounts;
    std::uint32_t maxColorAttachments;
    VkFlags sampledImageColorSampleCounts;
    VkFlags sampledImageIntegerSampleCounts;
    VkFlags sampledImageDepthSampleCounts;
    VkFlags sampledImageStencilSampleCounts;
    VkFlags storageImageSampleCounts;
    std::uint32_t maxSampleMaskWords;
    VkBool32 timestampComputeAndGraphics;
    float timestampPeriod;
    std::uint32_t maxClipDistances;
    std::uint32_t maxCullDistances;
    std::uint32_t maxCombinedClipAndCullDistances;
    std::uint32_t discreteQueuePriorities;
    float pointSizeRange[2];
    float lineWidthRange[2];
    float pointSizeGranularity;
    float lineWidthGranularity;
    VkBool32 strictLines;
    VkBool32 standardSampleLocations;
    VkDeviceSize optimalBufferCopyOffsetAlignment;
    VkDeviceSize optimalBufferCopyRowPitchAlignment;
    VkDeviceSize nonCoherentAtomSize;
};

struct VkPhysicalDeviceFeatures {
    VkBool32 robustBufferAccess;
    VkBool32 fullDrawIndexUint32;
    VkBool32 imageCubeArray;
    VkBool32 independentBlend;
    VkBool32 geometryShader;
    VkBool32 tessellationShader;
    VkBool32 sampleRateShading;
    VkBool32 dualSrcBlend;
    VkBool32 logicOp;
    VkBool32 multiDrawIndirect;
    VkBool32 drawIndirectFirstInstance;
    VkBool32 depthClamp;
    VkBool32 depthBiasClamp;
    VkBool32 fillModeNonSolid;
    VkBool32 depthBounds;
    VkBool32 wideLines;
    VkBool32 largePoints;
    VkBool32 alphaToOne;
    VkBool32 multiViewport;
    VkBool32 samplerAnisotropy;
    VkBool32 textureCompressionETC2;
    VkBool32 textureCompressionASTC_LDR;
    VkBool32 textureCompressionBC;
    VkBool32 occlusionQueryPrecise;
    VkBool32 pipelineStatisticsQuery;
    VkBool32 vertexPipelineStoresAndAtomics;
    VkBool32 fragmentStoresAndAtomics;
    VkBool32 shaderTessellationAndGeometryPointSize;
    VkBool32 shaderImageGatherExtended;
    VkBool32 shaderStorageImageExtendedFormats;
    VkBool32 shaderStorageImageMultisample;
    VkBool32 shaderStorageImageReadWithoutFormat;
    VkBool32 shaderStorageImageWriteWithoutFormat;
    VkBool32 shaderUniformBufferArrayDynamicIndexing;
    VkBool32 shaderSampledImageArrayDynamicIndexing;
    VkBool32 shaderStorageBufferArrayDynamicIndexing;
    VkBool32 shaderStorageImageArrayDynamicIndexing;
    VkBool32 shaderClipDistance;
    VkBool32 shaderCullDistance;
    VkBool32 shaderFloat64;
    VkBool32 shaderInt64;
    VkBool32 shaderInt16;
    VkBool32 shaderResourceResidency;
    VkBool32 shaderResourceMinLod;
    VkBool32 sparseBinding;
    VkBool32 sparseResidencyBuffer;
    VkBool32 sparseResidencyImage2D;
    VkBool32 sparseResidencyImage3D;
    VkBool32 sparseResidency2Samples;
    VkBool32 sparseResidency4Samples;
    VkBool32 sparseResidency8Samples;
    VkBool32 sparseResidency16Samples;
    VkBool32 sparseResidencyAliased;
    VkBool32 variableMultisampleRate;
    VkBool32 inheritedQueries;
};

struct VkPhysicalDeviceFeatures2 {
    VkStructureType sType;
    void* pNext;
    VkPhysicalDeviceFeatures features;
};

struct VkPhysicalDeviceTransformFeedbackFeaturesEXT {
    VkStructureType sType;
    void* pNext;
    VkBool32 transformFeedback;
    VkBool32 geometryStreams;
};

struct VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT {
    VkStructureType sType;
    void* pNext;
    VkBool32 vertexAttributeInstanceRateDivisor;
    VkBool32 vertexAttributeInstanceRateZeroDivisor;
};

struct VkPhysicalDeviceProvokingVertexFeaturesEXT {
    VkStructureType sType;
    void* pNext;
    VkBool32 provokingVertexLast;
    VkBool32 transformFeedbackPreservesProvokingVertex;
};

struct VkPipelineRasterizationProvokingVertexStateCreateInfoEXT {
    VkStructureType sType;
    void const* pNext;
    std::int32_t provokingVertexMode;
};

struct VkVertexInputBindingDescription {
    std::uint32_t binding;
    std::uint32_t stride;
    std::int32_t inputRate;
};

struct VkVertexInputAttributeDescription {
    std::uint32_t location;
    std::uint32_t binding;
    VkFormat format;
    std::uint32_t offset;
};

struct VkVertexInputBindingDivisorDescriptionEXT {
    std::uint32_t binding;
    std::uint32_t divisor;
};

struct VkPipelineVertexInputDivisorStateCreateInfoEXT {
    VkStructureType sType;
    void const* pNext;
    std::uint32_t vertexBindingDivisorCount;
    VkVertexInputBindingDivisorDescriptionEXT const* pVertexBindingDivisors;
};

struct VkStencilOpState {
    std::int32_t failOp;
    std::int32_t passOp;
    std::int32_t depthFailOp;
    std::int32_t compareOp;
    std::uint32_t compareMask;
    std::uint32_t writeMask;
    std::uint32_t reference;
};

struct VkPipelineDepthStencilStateCreateInfo {
    VkStructureType sType;
    void const* pNext;
    VkFlags flags;
    VkBool32 depthTestEnable;
    VkBool32 depthWriteEnable;
    std::int32_t depthCompareOp;
    VkBool32 depthBoundsTestEnable;
    VkBool32 stencilTestEnable;
    VkStencilOpState front;
    VkStencilOpState back;
    float minDepthBounds;
    float maxDepthBounds;
};

struct VkDescriptorBufferInfo {
    VkBuffer buffer;
    VkDeviceSize offset;
    VkDeviceSize range;
};

struct VkBufferCopy {
    VkDeviceSize srcOffset;
    VkDeviceSize dstOffset;
    VkDeviceSize size;
};

struct VkImageCopy {
    VkImageSubresourceLayers srcSubresource;
    VkOffset3D srcOffset;
    VkImageSubresourceLayers dstSubresource;
    VkOffset3D dstOffset;
    VkExtent3D extent;
};

struct VkImageBlit {
    VkImageSubresourceLayers srcSubresource;
    VkOffset3D srcOffsets[2];
    VkImageSubresourceLayers dstSubresource;
    VkOffset3D dstOffsets[2];
};

struct VkImageResolve {
    VkImageSubresourceLayers srcSubresource;
    VkOffset3D srcOffset;
    VkImageSubresourceLayers dstSubresource;
    VkOffset3D dstOffset;
    VkExtent3D extent;
};

struct VkClearAttachment {
    VkFlags aspectMask;
    std::uint32_t colorAttachment;
    VkClearValue clearValue;
};

struct VkClearRect {
    VkRect2D rect;
    std::uint32_t baseArrayLayer;
    std::uint32_t layerCount;
};

struct VkClearDepthStencilValue {
    float depth;
    std::uint32_t stencil;
};

struct VkMemoryBarrier {
    VkStructureType sType;
    void const* pNext;
    VkFlags srcAccessMask;
    VkFlags dstAccessMask;
};

struct VkQueryPoolCreateInfo {
    VkStructureType sType;
    void const* pNext;
    VkFlags flags;
    std::int32_t queryType;
    std::uint32_t queryCount;
    VkFlags pipelineStatistics;
};

// The entry points the GL state calls beside the compositor's.
struct DrawingFunctions : Functions {
    void (*get_physical_device_features2)(VkPhysicalDevice, VkPhysicalDeviceFeatures2*) = nullptr;
    VkResult (*reset_descriptor_pool)(VkDevice, VkDescriptorPool, VkFlags) = nullptr;
    VkResult (*get_fence_status)(VkDevice, VkFence) = nullptr;
    void (*cmd_bind_vertex_buffers)(VkCommandBuffer, std::uint32_t, std::uint32_t, VkBuffer const*, VkDeviceSize const*) = nullptr;
    void (*cmd_bind_index_buffer)(VkCommandBuffer, VkBuffer, VkDeviceSize, std::int32_t) = nullptr;
    void (*cmd_draw_indexed)(VkCommandBuffer, std::uint32_t, std::uint32_t, std::uint32_t, std::int32_t, std::uint32_t) = nullptr;
    void (*cmd_clear_attachments)(VkCommandBuffer, std::uint32_t, VkClearAttachment const*, std::uint32_t, VkClearRect const*) = nullptr;
    void (*cmd_clear_color_image)(VkCommandBuffer, VkImage, std::int32_t, VkClearValue const*, std::uint32_t, VkImageSubresourceRange const*) = nullptr;
    void (*cmd_clear_depth_stencil_image)(VkCommandBuffer, VkImage, std::int32_t, VkClearDepthStencilValue const*, std::uint32_t, VkImageSubresourceRange const*) = nullptr;
    void (*cmd_copy_buffer)(VkCommandBuffer, VkBuffer, VkBuffer, std::uint32_t, VkBufferCopy const*) = nullptr;
    void (*cmd_copy_image)(VkCommandBuffer, VkImage, std::int32_t, VkImage, std::int32_t, std::uint32_t, VkImageCopy const*) = nullptr;
    void (*cmd_blit_image)(VkCommandBuffer, VkImage, std::int32_t, VkImage, std::int32_t, std::uint32_t, VkImageBlit const*, std::int32_t) = nullptr;
    void (*cmd_resolve_image)(VkCommandBuffer, VkImage, std::int32_t, VkImage, std::int32_t, std::uint32_t, VkImageResolve const*) = nullptr;
    void (*cmd_set_line_width)(VkCommandBuffer, float) = nullptr;
    void (*cmd_set_depth_bias)(VkCommandBuffer, float, float, float) = nullptr;
    void (*cmd_set_blend_constants)(VkCommandBuffer, float const*) = nullptr;
    void (*cmd_set_stencil_compare_mask)(VkCommandBuffer, VkFlags, std::uint32_t) = nullptr;
    void (*cmd_set_stencil_write_mask)(VkCommandBuffer, VkFlags, std::uint32_t) = nullptr;
    void (*cmd_set_stencil_reference)(VkCommandBuffer, VkFlags, std::uint32_t) = nullptr;
    VkResult (*create_query_pool)(VkDevice, VkQueryPoolCreateInfo const*, void const*, VkQueryPool*) = nullptr;
    void (*destroy_query_pool)(VkDevice, VkQueryPool, void const*) = nullptr;
    void (*cmd_reset_query_pool)(VkCommandBuffer, VkQueryPool, std::uint32_t, std::uint32_t) = nullptr;
    void (*cmd_begin_query)(VkCommandBuffer, VkQueryPool, std::uint32_t, VkFlags) = nullptr;
    void (*cmd_end_query)(VkCommandBuffer, VkQueryPool, std::uint32_t) = nullptr;
    VkResult (*get_query_pool_results)(VkDevice, VkQueryPool, std::uint32_t, std::uint32_t, std::size_t, void*, VkDeviceSize, VkFlags) = nullptr;
    // With VK_EXT_transform_feedback.
    void (*cmd_bind_transform_feedback_buffers)(VkCommandBuffer, std::uint32_t, std::uint32_t, VkBuffer const*, VkDeviceSize const*, VkDeviceSize const*) = nullptr;
    void (*cmd_begin_transform_feedback)(VkCommandBuffer, std::uint32_t, std::uint32_t, VkBuffer const*, VkDeviceSize const*) = nullptr;
    void (*cmd_end_transform_feedback)(VkCommandBuffer, std::uint32_t, std::uint32_t, VkBuffer const*, VkDeviceSize const*) = nullptr;
};

}
