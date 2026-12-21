#!/usr/bin/env python3
"""Holds the Vulkan structures declared in src/gpu/vulkan/Vulkan.h and
src/gpu/vulkan/VulkanDrawing.h against the Khronos headers of the machine it
runs on: the size of each and the offset of every member, and the value of
every constant, as compile-time assertions.

    python3 tools/vulkan-layout-check.py [c++ compiler]

Prints how many structures and members were held, or the compiler's words
where one differs. A machine without <vulkan/vulkan.h> cannot run it."""
import re
import subprocess
import sys
import tempfile
from pathlib import Path

root = Path(__file__).resolve().parent.parent
header = (root / "src/gpu/vulkan/Vulkan.h").read_text()
# What the GL state adds: its constants each name the Khronos one they stand
# for in a comment at the end of the line.
drawing = (root / "src/gpu/vulkan/VulkanDrawing.h").read_text()

# Members that stand for a run of the real structure's members.
stand_ins = {"limitsAndSparseProperties", "color", "depthStencil"}

checks = []
structures = 0
members = 0
for match in re.finditer(r"^(struct|union) (Vk\w+) \{\n(.*?)^\};", header + drawing, re.S | re.M):
    name, body = match.group(2), match.group(3)
    structures += 1
    checks.append(f"static_assert(sizeof(ours::{name}) == sizeof(::{name}), \"{name}: size\");")
    checks.append(f"static_assert(alignof(ours::{name}) == alignof(::{name}), \"{name}: alignment\");")
    depth = 0
    for line in body.splitlines():
        depth += line.count("{") - line.count("}")
        if depth != 0 or "{" in line or "}" in line:
            continue
        member = re.search(r"(\w+)(\[\d+\])?;\s*$", line)
        if not member or member.group(1) in stand_ins:
            continue
        members += 1
        field = member.group(1)
        checks.append(
            f"static_assert(offsetof(ours::{name}, {field}) == offsetof(::{name}, {field}), \"{name}.{field}: offset\");")

# The structure types, by their names; the other constants, by this table.
suffixes = {"memory_get_fd_info": "_KHR", "import_memory_fd_info": "_KHR", "drm_format_modifier_properties_list": "_EXT",
            "physical_device_image_drm_format_modifier_info": "_EXT", "image_drm_format_modifier_list_create_info": "_EXT",
            "image_drm_format_modifier_properties": "_EXT", "physical_device_drm_properties": "_EXT",
            "swapchain_create_info": "_KHR", "present_info": "_KHR"}
constants = 0
for match in re.finditer(r"^constexpr VkStructureType (\w+) = ", header, re.M):
    name = match.group(1)
    constants += 1
    checks.append(f"static_assert(ours::st::{name} == VK_STRUCTURE_TYPE_{name.upper()}{suffixes.get(name, '')}, \"st::{name}\");")
named = {
    "success": "VK_SUCCESS", "timeout": "VK_TIMEOUT", "incomplete": "VK_INCOMPLETE", "error_device_lost": "VK_ERROR_DEVICE_LOST",
    "api_version_1_1": "VK_API_VERSION_1_1", "queue_family_ignored": "VK_QUEUE_FAMILY_IGNORED",
    "queue_family_foreign": "VK_QUEUE_FAMILY_FOREIGN_EXT", "queue_family_external": "VK_QUEUE_FAMILY_EXTERNAL",
    "external_memory_opaque_fd": "VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT",
    "device_type_integrated_gpu": "VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU", "device_type_discrete_gpu": "VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU",
    "device_type_virtual_gpu": "VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU", "device_type_cpu": "VK_PHYSICAL_DEVICE_TYPE_CPU",
    "queue_graphics": "VK_QUEUE_GRAPHICS_BIT", "format_r8g8b8a8_unorm": "VK_FORMAT_R8G8B8A8_UNORM",
    "format_r8_unorm": "VK_FORMAT_R8_UNORM", "format_r8g8_unorm": "VK_FORMAT_R8G8_UNORM",
    "format_b8g8r8a8_unorm": "VK_FORMAT_B8G8R8A8_UNORM", "image_type_2d": "VK_IMAGE_TYPE_2D", "view_type_2d": "VK_IMAGE_VIEW_TYPE_2D",
    "tiling_optimal": "VK_IMAGE_TILING_OPTIMAL", "tiling_drm_format_modifier": "VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT",
    "sample_count_1": "VK_SAMPLE_COUNT_1_BIT", "sharing_exclusive": "VK_SHARING_MODE_EXCLUSIVE",
    "image_usage_transfer_src": "VK_IMAGE_USAGE_TRANSFER_SRC_BIT", "image_usage_transfer_dst": "VK_IMAGE_USAGE_TRANSFER_DST_BIT",
    "image_usage_sampled": "VK_IMAGE_USAGE_SAMPLED_BIT", "image_usage_color_attachment": "VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT",
    "buffer_usage_transfer_src": "VK_BUFFER_USAGE_TRANSFER_SRC_BIT", "buffer_usage_transfer_dst": "VK_BUFFER_USAGE_TRANSFER_DST_BIT",
    "format_feature_sampled_image": "VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT",
    "format_feature_color_attachment": "VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT",
    "memory_device_local": "VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT", "memory_host_visible": "VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT",
    "memory_host_coherent": "VK_MEMORY_PROPERTY_HOST_COHERENT_BIT", "aspect_color": "VK_IMAGE_ASPECT_COLOR_BIT",
    "aspect_memory_plane_0": "VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT", "layout_undefined": "VK_IMAGE_LAYOUT_UNDEFINED",
    "layout_general": "VK_IMAGE_LAYOUT_GENERAL", "layout_color_attachment": "VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL",
    "layout_shader_read_only": "VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL", "layout_transfer_src": "VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL",
    "layout_transfer_dst": "VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL", "access_shader_read": "VK_ACCESS_SHADER_READ_BIT",
    "access_color_attachment_write": "VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT", "access_transfer_read": "VK_ACCESS_TRANSFER_READ_BIT",
    "access_transfer_write": "VK_ACCESS_TRANSFER_WRITE_BIT", "stage_top_of_pipe": "VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT",
    "stage_fragment_shader": "VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT",
    "stage_color_attachment_output": "VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT", "stage_transfer": "VK_PIPELINE_STAGE_TRANSFER_BIT",
    "stage_bottom_of_pipe": "VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT",
    "shader_stage_vertex": "VK_SHADER_STAGE_VERTEX_BIT", "shader_stage_fragment": "VK_SHADER_STAGE_FRAGMENT_BIT",
    "command_pool_reset_command_buffer": "VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT",
    "command_buffer_level_primary": "VK_COMMAND_BUFFER_LEVEL_PRIMARY",
    "command_buffer_one_time_submit": "VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT", "load_op_load": "VK_ATTACHMENT_LOAD_OP_LOAD",
    "load_op_clear": "VK_ATTACHMENT_LOAD_OP_CLEAR", "load_op_dont_care": "VK_ATTACHMENT_LOAD_OP_DONT_CARE",
    "store_op_store": "VK_ATTACHMENT_STORE_OP_STORE", "store_op_dont_care": "VK_ATTACHMENT_STORE_OP_DONT_CARE",
    "bind_point_graphics": "VK_PIPELINE_BIND_POINT_GRAPHICS", "subpass_contents_inline": "VK_SUBPASS_CONTENTS_INLINE",
    "topology_triangle_strip": "VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP", "polygon_fill": "VK_POLYGON_MODE_FILL", "cull_none": "VK_CULL_MODE_NONE",
    "front_face_counter_clockwise": "VK_FRONT_FACE_COUNTER_CLOCKWISE", "blend_zero": "VK_BLEND_FACTOR_ZERO", "blend_one": "VK_BLEND_FACTOR_ONE",
    "blend_src_alpha": "VK_BLEND_FACTOR_SRC_ALPHA", "blend_one_minus_src_alpha": "VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA",
    "blend_op_add": "VK_BLEND_OP_ADD", "dynamic_viewport": "VK_DYNAMIC_STATE_VIEWPORT", "dynamic_scissor": "VK_DYNAMIC_STATE_SCISSOR",
    "filter_nearest": "VK_FILTER_NEAREST", "filter_linear": "VK_FILTER_LINEAR", "mipmap_nearest": "VK_SAMPLER_MIPMAP_MODE_NEAREST",
    "address_clamp_to_edge": "VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE",
    "address_clamp_to_border": "VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER",
    "descriptor_combined_image_sampler": "VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER",
    "descriptor_pool_free_descriptor_set": "VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT",
    "external_memory_dma_buf": "VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT",
    "not_ready": "VK_NOT_READY", "suboptimal": "VK_SUBOPTIMAL_KHR", "error_out_of_date": "VK_ERROR_OUT_OF_DATE_KHR",
    "layout_present_src": "VK_IMAGE_LAYOUT_PRESENT_SRC_KHR", "color_space_srgb_nonlinear": "VK_COLOR_SPACE_SRGB_NONLINEAR_KHR",
    "present_mode_fifo": "VK_PRESENT_MODE_FIFO_KHR", "composite_alpha_opaque": "VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR",
    "external_memory_feature_exportable": "VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT",
}
declared = set(re.findall(r"^constexpr (?:VkResult|VkFormat|VkFlags|std::u?int32_t) (\w+) = ", header, re.M))
unheld = sorted(declared - set(named) - {"color_write_all"})
if unheld:
    print("constants in Vulkan.h this check does not hold: " + ", ".join(unheld))
    sys.exit(1)
for ours, theirs in named.items():
    constants += 1
    checks.append(f"static_assert(static_cast<long long>(ours::{ours}) == static_cast<long long>({theirs}), \"{ours}\");")

scope = "ours::"
for line in drawing.splitlines():
    if line.startswith("namespace st {"):
        scope = "ours::st::"
    elif line.startswith("}"):
        scope = "ours::"
    match = re.match(r"constexpr [\w:]+ (\w+) = [^;]+; // (VK_\w+)$", line)
    if match:
        constants += 1
        checks.append(f"static_assert(static_cast<long long>({scope}{match.group(1)}) == static_cast<long long>({match.group(2)}), \"{match.group(1)}\");")
    elif line.startswith("constexpr "):
        print("a constant in VulkanDrawing.h names no Khronos one: " + line)
        sys.exit(1)

source = "\n".join([
    "#include <vulkan/vulkan.h>",
    "#include <cstddef>",
    '#include "gpu/vulkan/VulkanDrawing.h"',
    "namespace ours = sashfold::gpu::vk;",
    *checks,
    "int main() { return 0; }",
])
compiler = sys.argv[1] if len(sys.argv) > 1 else "c++"
with tempfile.TemporaryDirectory() as folder:
    path = Path(folder) / "check.cpp"
    path.write_text(source)
    done = subprocess.run([compiler, "-std=c++23", "-fsyntax-only", "-Wno-invalid-offsetof", f"-I{root / 'src'}", str(path)],
                          capture_output=True, text=True)
if done.returncode != 0:
    print(done.stderr)
    sys.exit(1)
print(f"{structures} structures, {members} members and {constants} constants as the Khronos headers have them")
