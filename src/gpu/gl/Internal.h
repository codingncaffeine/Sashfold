#pragma once

// What the GL state's files share that a user of Context.h has no use for:
// the device-side objects a framebuffer and a program keep, and GL's names
// turned into the device's.

#include "gpu/gl/Context.h"

#include <algorithm>
#include <cstring>

namespace sashfold::gpu::gl {

// A framebuffer as the device has it, for one set of attachments: made
// when a pass first draws into them, and kept by the framebuffer until its
// attachments change.
struct PassTarget {
    std::shared_ptr<Gpu> gpu;
    vk::VkFramebuffer framebuffer = 0;
    vk::VkRenderPass pass = 0; // the context's, not this one's to destroy
    int width = 0;
    int height = 0;
    int samples = 1;
    std::uint32_t color_count = 0;
    bool has_depth_stencil = false;
    // What it was made of: the pictures (held, so their views live), and
    // which level and layer of each.
    std::vector<std::shared_ptr<GpuImage>> images;
    std::vector<std::uint64_t> stamp;

    ~PassTarget()
    {
        if (framebuffer)
            gpu->vk().destroy_framebuffer(gpu->device(), framebuffer, nullptr);
    }
};

// Everything of a pipeline that is not set while drawing. Compared and
// hashed as bytes: made with its padding zeroed.
struct PipelineKey {
    vk::VkRenderPass pass;
    struct Input {
        std::int32_t format;
        std::uint32_t stride;
        std::uint32_t divisor;
    } inputs[16];
    std::uint32_t input_mask;
    std::uint8_t topology;
    std::uint8_t restart;
    std::uint8_t cull; // 0 none, else the device's bits
    std::uint8_t front_clockwise;
    std::uint8_t polygon_offset;
    std::uint8_t rasterizer_discard;
    std::uint8_t depth_test;
    std::uint8_t depth_write;
    std::uint8_t depth_func;
    std::uint8_t stencil_test;
    std::uint8_t stencil[2][4]; // front and back: fail, depth fail, pass, func
    std::uint8_t blend;
    std::uint8_t blend_equation[2];
    std::uint8_t blend_factor[4];
    std::uint8_t color_mask[8];
    std::uint8_t color_count;
    std::uint8_t samples;
    std::uint8_t alpha_to_coverage;
    std::uint8_t pad;
    std::uint32_t sample_mask;

    PipelineKey() { std::memset(this, 0, sizeof *this); }
    bool operator==(PipelineKey const& other) const { return std::memcmp(this, &other, sizeof *this) == 0; }
};

struct PipelineKeyHash {
    std::size_t operator()(PipelineKey const& key) const
    {
        // FNV-1a over the bytes.
        auto const* bytes = reinterpret_cast<unsigned char const*>(&key);
        std::uint64_t hash = 1469598103934665603ull;
        for (std::size_t i = 0; i < sizeof key; ++i)
            hash = (hash ^ bytes[i]) * 1099511628211ull;
        return static_cast<std::size_t>(hash);
    }
};

// A linked program on the device: its two modules, the layouts of its
// three descriptor sets, and the pipelines made of it so far, one for each
// state it has been drawn with.
struct ProgramPipelines {
    std::shared_ptr<Gpu> gpu;
    vk::VkShaderModule vertex = 0;
    vk::VkShaderModule fragment = 0;
    vk::VkDescriptorSetLayout set_layouts[3] = { 0, 0, 0 };
    vk::VkPipelineLayout layout = 0;
    std::unordered_map<PipelineKey, vk::VkPipeline, PipelineKeyHash> pipelines;
    std::uint64_t kept = 0;
    // What was made for the round of commands being recorded (the count of
    // the context's submits says which round): the descriptor sets, what
    // each was made of, and where the default block's bytes were put.
    std::uint64_t round = ~std::uint64_t { 0 };
    vk::VkDescriptorSet set0 = 0;
    vk::VkBuffer set0_buffers[2] = { 0, 0 };
    vk::VkDescriptorSet set1 = 0;
    std::vector<std::uint64_t> set1_made_of;
    vk::VkDescriptorSet set2 = 0;
    std::vector<std::uint64_t> set2_made_of;
    std::uint64_t block_pushed = 0;
    vk::VkBuffer block_buffer = 0;
    std::uint64_t block_offset = 0;

    ~ProgramPipelines()
    {
        vk::DrawingFunctions const& f = gpu->vk();
        for (auto const& [key, pipeline] : pipelines)
            f.destroy_pipeline(gpu->device(), pipeline, nullptr);
        if (layout)
            f.destroy_pipeline_layout(gpu->device(), layout, nullptr);
        for (vk::VkDescriptorSetLayout const one : set_layouts) {
            if (one)
                f.destroy_descriptor_set_layout(gpu->device(), one, nullptr);
        }
        if (vertex)
            f.destroy_shader_module(gpu->device(), vertex, nullptr);
        if (fragment)
            f.destroy_shader_module(gpu->device(), fragment, nullptr);
    }
};

// A GLSL type as GL names it, taken apart: what its numbers are (0 float,
// 1 int, 2 unsigned, 3 bool, 4 a sampler), and how many of them in how
// many columns.
struct TypeShape {
    int base = 0;
    int rows = 1; // components of a vector, or of a matrix's column
    int columns = 1;
};

inline TypeShape type_shape(GLenum type)
{
    switch (type) {
    case GL_FLOAT:
        return { 0, 1, 1 };
    case GL_FLOAT_VEC2:
        return { 0, 2, 1 };
    case GL_FLOAT_VEC3:
        return { 0, 3, 1 };
    case GL_FLOAT_VEC4:
        return { 0, 4, 1 };
    case GL_INT:
        return { 1, 1, 1 };
    case GL_INT_VEC2:
        return { 1, 2, 1 };
    case GL_INT_VEC3:
        return { 1, 3, 1 };
    case GL_INT_VEC4:
        return { 1, 4, 1 };
    case GL_UNSIGNED_INT:
        return { 2, 1, 1 };
    case GL_UNSIGNED_INT_VEC2:
        return { 2, 2, 1 };
    case GL_UNSIGNED_INT_VEC3:
        return { 2, 3, 1 };
    case GL_UNSIGNED_INT_VEC4:
        return { 2, 4, 1 };
    case GL_BOOL:
        return { 3, 1, 1 };
    case GL_BOOL_VEC2:
        return { 3, 2, 1 };
    case GL_BOOL_VEC3:
        return { 3, 3, 1 };
    case GL_BOOL_VEC4:
        return { 3, 4, 1 };
    case GL_FLOAT_MAT2:
        return { 0, 2, 2 };
    case GL_FLOAT_MAT3:
        return { 0, 3, 3 };
    case GL_FLOAT_MAT4:
        return { 0, 4, 4 };
    case GL_FLOAT_MAT2x3:
        return { 0, 3, 2 };
    case GL_FLOAT_MAT2x4:
        return { 0, 4, 2 };
    case GL_FLOAT_MAT3x2:
        return { 0, 2, 3 };
    case GL_FLOAT_MAT3x4:
        return { 0, 4, 3 };
    case GL_FLOAT_MAT4x2:
        return { 0, 2, 4 };
    case GL_FLOAT_MAT4x3:
        return { 0, 3, 4 };
    default:
        return { 4, 1, 1 };
    }
}

inline std::int32_t compare_op(GLenum func)
{
    return static_cast<std::int32_t>(func - GL_NEVER); // NEVER to ALWAYS are in the device's order
}

inline std::int32_t stencil_op(GLenum op)
{
    switch (op) {
    case GL_ZERO:
        return vk::stencil_zero;
    case GL_REPLACE:
        return vk::stencil_replace;
    case GL_INCR:
        return vk::stencil_increment_and_clamp;
    case GL_DECR:
        return vk::stencil_decrement_and_clamp;
    case GL_INVERT:
        return vk::stencil_invert;
    case GL_INCR_WRAP:
        return vk::stencil_increment_and_wrap;
    case GL_DECR_WRAP:
        return vk::stencil_decrement_and_wrap;
    default:
        return vk::stencil_keep;
    }
}

inline std::int32_t blend_factor(GLenum factor)
{
    switch (factor) {
    case GL_ONE:
        return vk::blend_one;
    case GL_SRC_COLOR:
        return vk::blend_src_color;
    case GL_ONE_MINUS_SRC_COLOR:
        return vk::blend_one_minus_src_color;
    case GL_SRC_ALPHA:
        return vk::blend_src_alpha;
    case GL_ONE_MINUS_SRC_ALPHA:
        return vk::blend_one_minus_src_alpha;
    case GL_DST_ALPHA:
        return vk::blend_dst_alpha;
    case GL_ONE_MINUS_DST_ALPHA:
        return vk::blend_one_minus_dst_alpha;
    case GL_DST_COLOR:
        return vk::blend_dst_color;
    case GL_ONE_MINUS_DST_COLOR:
        return vk::blend_one_minus_dst_color;
    case GL_SRC_ALPHA_SATURATE:
        return vk::blend_src_alpha_saturate;
    case GL_CONSTANT_COLOR:
        return vk::blend_constant_color;
    case GL_ONE_MINUS_CONSTANT_COLOR:
        return vk::blend_one_minus_constant_color;
    case GL_CONSTANT_ALPHA:
        return vk::blend_constant_alpha;
    case GL_ONE_MINUS_CONSTANT_ALPHA:
        return vk::blend_one_minus_constant_alpha;
    default:
        return vk::blend_zero;
    }
}

inline std::int32_t blend_op(GLenum equation)
{
    switch (equation) {
    case GL_FUNC_SUBTRACT:
        return vk::blend_op_subtract;
    case GL_FUNC_REVERSE_SUBTRACT:
        return vk::blend_op_reverse_subtract;
    case GL_MIN:
        return vk::blend_op_min;
    case GL_MAX:
        return vk::blend_op_max;
    default:
        return vk::blend_op_add;
    }
}

inline vk::VkFlags sample_bits(int samples)
{
    return samples >= 8 ? vk::sample_count_8 : samples >= 4 ? vk::sample_count_4 : samples >= 2 ? vk::sample_count_2 : vk::sample_count_1;
}

// The size of level `level` of a picture whose first level is `size`.
inline int level_size(int size, int level)
{
    return std::max(1, size >> level);
}

inline bool is_power_of_two(int value)
{
    return value > 0 && (value & (value - 1)) == 0;
}

}
