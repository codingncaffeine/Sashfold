#pragma once

// The OpenGL ES Shading Language (1.00 and 3.00) compiled to SPIR-V: what a
// WebGL page's shaders become before the GPU sees them. No shader compiler
// is linked or run; the modules are written through gpu/Spirv.h.
//
// A shader is compiled alone (compile) and two of them are linked into a
// program (link), as GL has it: compile checks one stage's source against
// the language and WebGL's own rules and keeps what it read; link matches
// the two stages, gives everything its place and writes the two modules.
// What link says of the program — its attributes, uniforms, blocks and
// outputs — is all the GL state needs to answer a page's questions
// (getActiveUniform, getUniformLocation, getAttribLocation...) and to feed
// the modules when it draws.
//
// What the modules expect of the pipeline they run in:
//
//   Descriptor set 0, binding 0   every uniform of the default block that
//                                 is not a sampler, both stages' together,
//                                 as one block laid out by std140
//                                 (Uniform::offset; Program::default_block_size).
//   Descriptor set 0, binding 1   what GL keeps for a shader (Builtins below).
//   Descriptor set 1, binding n   a sampler, as a combined image sampler
//                                 (Uniform::binding; an array takes one
//                                 binding for each element, in a row).
//   Descriptor set 2, binding n   a named uniform block (UniformBlock::binding).
//   Vertex input at Location n    the attribute whose location is n; a
//                                 matrix takes a location for each column.
//   Fragment output at Location n the color written to draw buffer n.
//
//   Clip space is GL's going in and Vulkan's coming out: the vertex stage
//   ends by setting z to (z + w) / 2. Y is left alone: the GL state draws
//   with GL's bottom row as the first row in memory and names the other
//   winding as the front one, so gl_FragCoord and the derivatives are
//   Vulkan's own, gl_FrontFacing is Vulkan's, and only gl_PointCoord is
//   turned over (y becomes 1 - y). A vertex stage that never writes
//   gl_PointSize writes 1.
//
//   Nothing a shader reads is left undefined, as WebGL requires: a variable
//   declared without a value starts at zero, an output never written is
//   zero, and an index that is not a constant is held inside what it
//   indexes.
//
//   What follows from the above and from Vulkan, for whoever draws:
//
//   A bool in a block is four bytes, zero for false and anything else for
//   true; a bvec is so many of them, laid out as a vector of integers is.
//   A structure's samplers are not in the default block: the structure is
//   laid out as if they were not declared, and each has a binding.
//   gl_FragColor is written to draw buffer 0 alone where there is only
//   one — a WebGL 1 context without WEBGL_draw_buffers — and to every draw
//   buffer up to Limits::max_draw_buffers otherwise, as GL has it; the
//   fragment module then declares an output at each of those locations.
//   A flat varying takes its value from a triangle's first vertex in
//   Vulkan and from its last in GL: the pipeline asks for the last
//   (VK_EXT_provoking_vertex) or draws each primitive from its last
//   vertex round. The modules do nothing about it.
//   gl_PointSize is written whatever is drawn; sizes other than 1 need the
//   device's largePoints.
//   An integer attribute's module input is a signed or unsigned integer
//   (Attribute::type says which), and the vertex input's format must be
//   one: Vulkan does not convert.
//   texelFetch never reads outside its texture: the level and the
//   coordinate are held inside it, which costs the modules that use it the
//   ImageQuery capability, as textureSize does.
//   A vertex stage recorded by transform feedback declares the
//   TransformFeedback capability and execution mode; an array's element
//   and gl_Position are recorded through outputs of their own, past the
//   last location a varying has.

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sashfold::gpu::glsl {

enum class Stage : std::uint8_t {
    Vertex,
    Fragment,
};

// Which context the shader is for. A WebGL 1 context takes GLSL ES 1.00
// alone; a WebGL 2 context takes 1.00 and 3.00 (`#version 300 es`).
enum class Language : std::uint8_t {
    WebGL1,
    WebGL2,
};

// The context's limits, which a shader reads as gl_Max... and which compile
// and link hold it to.
struct Limits {
    int max_vertex_attribs = 16;
    int max_vertex_uniform_vectors = 1024;
    int max_fragment_uniform_vectors = 1024;
    int max_varying_vectors = 30;
    int max_vertex_texture_image_units = 16;
    int max_texture_image_units = 16;
    int max_combined_texture_image_units = 32;
    int max_draw_buffers = 8;
    // GLSL ES 3.00's own.
    int max_vertex_output_vectors = 16;
    int max_fragment_input_vectors = 15;
    int min_program_texel_offset = -8;
    int max_program_texel_offset = 7;
};

// The extensions the page has enabled on the context: a shader may ask for
// one with #extension only when it is on here.
struct Extensions {
    bool standard_derivatives = false; // OES_standard_derivatives (WebGL 1)
    bool frag_depth = false; // EXT_frag_depth (WebGL 1)
    bool draw_buffers = false; // WEBGL_draw_buffers (WebGL 1)
    bool shader_texture_lod = false; // EXT_shader_texture_lod (WebGL 1)
};

struct Options {
    Language language = Language::WebGL1;
    Limits limits;
    Extensions extensions;
};

// A type as GL names it by number: FLOAT 0x1406, FLOAT_VEC3 0x8B51,
// FLOAT_MAT4 0x8B5C, SAMPLER_2D 0x8B5E, INT_SAMPLER_3D 0x8DCB and so on.
using GlType = std::uint32_t;

// One stage's source, read and checked. Opaque: link reads it.
class Shader {
public:
    virtual ~Shader() = default;
    virtual Stage stage() const = 0;
    // 100 or 300.
    virtual int version() const = 0;
};

struct Compiled {
    // None when the source did not compile.
    std::shared_ptr<Shader const> shader;
    // What getShaderInfoLog gives: one line for each fault,
    // "ERROR: 0:<line>: <what>", empty when there is none.
    std::string log;
    bool ok() const { return shader != nullptr; }
};

Compiled compile(Stage stage, std::string_view source, Options const& options);

// Whether a source is written in the characters WebGL takes: what
// shaderSource answers INVALID_VALUE to when it is not. Comments may hold
// anything. (compile reports the same characters as errors.)
bool source_characters_allowed(std::string_view source);

struct Attribute {
    std::string name;
    GlType type = 0;
    int size = 1; // always 1: an attribute is not an array
    int location = -1;
};

struct Uniform {
    // As getActiveUniform names it: a structure's member by its path
    // ("light.color"), an array of structures one entry for each element
    // ("lights[2].color"), an array of anything else once, with "[0]"
    // ("weights[0]").
    std::string name;
    GlType type = 0;
    int size = 1; // elements, 1 when not an array
    int block = -1; // index into Program::blocks; -1 in the default block
    // Where its bytes are in its block (std140): -1 for a sampler.
    int offset = -1;
    int array_stride = 0; // between elements, 0 when not an array
    int matrix_stride = 0; // between columns (or rows), 0 when not a matrix
    bool row_major = false;
    // A sampler's first binding in descriptor set 1; -1 for anything else.
    int binding = -1;
    // Used by the stage, as far as its source shows (a uniform no stage
    // uses is not in the program at all).
    bool in_vertex = false;
    bool in_fragment = false;
};

struct UniformBlock {
    std::string name;
    int binding = -1; // in descriptor set 2
    int size = 0; // the bytes a buffer bound to it must hold
    std::vector<int> uniforms; // indices into Program::uniforms
    bool in_vertex = false;
    bool in_fragment = false;
};

struct Output {
    std::string name; // "gl_FragColor", "gl_FragData" or the shader's own
    GlType type = 0;
    int size = 1;
    int location = 0; // the draw buffer; gl_FragData takes `size` in a row
};

// A vertex stage's output recorded by transform feedback.
struct FeedbackVarying {
    std::string name;
    GlType type = 0;
    int size = 1;
    int buffer = 0; // which bound buffer it is written to
    int offset = 0; // bytes from the start of a vertex's record there
};

struct LinkOptions {
    // bindAttribLocation's pairs: an attribute named here gets the location
    // asked for, any other the lowest that is free.
    std::vector<std::pair<std::string, int>> attribute_locations;
    // transformFeedbackVaryings: the names, and whether each goes to a
    // buffer of its own (SEPARATE_ATTRIBS) or all to one (INTERLEAVED_ATTRIBS).
    std::vector<std::string> feedback_varyings;
    bool feedback_separate = false;
};

// What GL keeps for a shader, as the block at set 0, binding 1 lays it out.
struct Builtins {
    float depth_range[4]; // gl_DepthRange: near, far, far - near, unused
};
static_assert(sizeof(Builtins) == 16);

struct Program {
    bool ok = false;
    // What getProgramInfoLog gives.
    std::string log;
    // SPIR-V 1.0, each with the entry point "main". Empty when not ok.
    std::vector<std::uint32_t> vertex;
    std::vector<std::uint32_t> fragment;
    // The active ones, in the order getActiveAttrib and getActiveUniform
    // count them.
    std::vector<Attribute> attributes;
    std::vector<Uniform> uniforms;
    std::vector<UniformBlock> blocks;
    std::vector<Output> outputs;
    std::vector<FeedbackVarying> feedback;
    std::vector<int> feedback_strides; // bytes for each vertex, by buffer
    int default_block_size = 0; // bytes of the block at set 0, binding 0
    int sampler_bindings = 0; // bindings taken in set 1
    bool reads_builtins = false; // the block at set 0, binding 1 is declared
    bool writes_frag_depth = false;
    bool discards = false;
};

// The two must have come of the same Options. A shader of one version
// links only with one of the same.
Program link(Shader const& vertex, Shader const& fragment, LinkOptions const& options);

}
