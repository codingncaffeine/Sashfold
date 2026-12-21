#pragma once

// OpenGL ES 2.0 and 3.0 as WebGL has them, drawn through Vulkan: one
// Context is one WebGL context's whole GL state — its objects, its fixed
// state, its drawing buffer — with every call checked as the WebGL
// specifications say and its errors kept for getError. Nothing here knows
// of script: the bindings (bindings/WebGL.cpp) hand in plain values and
// bytes.
//
// A context is used by one thread. Its commands are recorded and sent to
// the device when something needs their result (readPixels, the page's
// painter, a buffer read back) or when asked (flush); what a recorded
// command uses is held until it has run.
//
// Security is part of the contract: every texture, renderbuffer and buffer
// starts as zeros, no draw reads outside the buffers bound to it (index
// ranges are checked against them, and the device clamps what is left
// where it can), and every size is checked against overflow and against
// the limits the context advertises before memory is asked for.

#include "gpu/gl/Formats.h"
#include "gpu/gl/Gpu.h"
#include "gpu/glsl/Compiler.h"

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace sashfold::gpu::gl {

class Context;

// What getContext's second argument asks for.
struct ContextAttributes {
    bool alpha = true;
    bool depth = true;
    bool stencil = false;
    bool antialias = true;
    bool premultiplied_alpha = true;
    bool preserve_drawing_buffer = false;
    bool fail_if_major_performance_caveat = false;
    bool desynchronized = false;
    std::string power_preference = "default";
};

// Every object a context makes carries the context's number: an object of
// another context, or of this one before it was lost, is refused.
struct Object {
    std::uint64_t context = 0;
    bool deleted = false;
    // The script's wrapper, for the bindings.
    void* wrapper = nullptr;
    virtual ~Object() = default;
};

struct IndexRange {
    GLenum type = 0;
    std::uint64_t offset = 0;
    std::uint32_t count = 0;
    std::uint32_t greatest = 0; // of the indices that are not the restart index
    bool any = false; // an index that is not the restart index was found
    bool restart = false; // the restart index was found
};

struct Buffer : Object {
    // What the buffer was first bound as: an element array's indices are
    // never read as anything else, and the other way round.
    bool bound_once = false;
    bool holds_indices = false;
    GLenum usage = GL_STATIC_DRAW;
    // The bytes, kept beside the device's copy: index ranges are checked
    // against them and getBufferSubData reads them.
    std::vector<std::uint8_t> data;
    // The device's copy, made when a draw first needs it, and the part of
    // it that is behind the bytes above.
    std::shared_ptr<GpuBuffer> gpu;
    std::size_t stale_from = 0;
    std::size_t stale_to = 0;
    // The device's copy has bytes the processor's has not (transform
    // feedback or a packed readPixels wrote them).
    bool gpu_newer = false;
    std::vector<IndexRange> ranges;
    // The bytes counted against the context's memory, given back when the
    // buffer goes.
    std::shared_ptr<std::uint64_t> charged_to;
    std::uint64_t charged = 0;
    ~Buffer() override
    {
        if (charged_to)
            *charged_to -= std::min(*charged_to, charged);
    }
};

struct TextureLevel {
    bool defined = false;
    int width = 0;
    int height = 0;
    int depth = 1;
    FormatInfo const* format = nullptr;
    vk::VkFormat kept = 0;
    // Where its texels are: bytes here, as the device would have them (or
    // all zeros, not yet written out), or level `home_level` of a picture
    // — the texture's own, or one of its own when it does not fit there —
    // from layer `home_layer` on.
    std::vector<std::uint8_t> staged;
    bool staged_zero = false;
    std::shared_ptr<GpuImage> home;
    std::uint32_t home_level = 0;
    std::uint32_t home_layer = 0;
};

struct SamplerState {
    GLenum min_filter = GL_NEAREST_MIPMAP_LINEAR;
    GLenum mag_filter = GL_LINEAR;
    GLenum wrap_s = GL_REPEAT;
    GLenum wrap_t = GL_REPEAT;
    GLenum wrap_r = GL_REPEAT;
    float min_lod = -1000;
    float max_lod = 1000;
    GLenum compare_mode = GL_NONE;
    GLenum compare_func = GL_LEQUAL;
    float max_anisotropy = 1;
    bool operator==(SamplerState const&) const = default;
};

struct Texture : Object {
    static constexpr int max_levels = 15;
    GLenum target = 0; // set when first bound
    std::array<std::array<TextureLevel, max_levels>, 6> levels; // by face, then level
    SamplerState sampling;
    int base_level = 0;
    int max_level = 1000;
    bool immutable = false;
    int immutable_levels = 0;
    // The picture the levels that agree with each other live in; its first
    // level is the texture's level `image_base`.
    std::shared_ptr<GpuImage> image;
    FormatInfo const* image_format = nullptr;
    int image_base = 0;
    // Moves with every change to what a draw would see of it.
    std::uint64_t version = 1;

    int faces() const { return target == GL_TEXTURE_CUBE_MAP ? 6 : 1; }
};

struct Sampler : Object {
    SamplerState state;
};

struct Renderbuffer : Object {
    bool bound_once = false;
    GLenum internal_format = GL_RGBA4;
    FormatInfo const* format = nullptr;
    vk::VkFormat kept = 0;
    int width = 0;
    int height = 0;
    int samples = 0;
    std::shared_ptr<GpuImage> image;
};

struct Attachment {
    std::shared_ptr<Renderbuffer> renderbuffer;
    std::shared_ptr<Texture> texture;
    int level = 0;
    int face = 0;
    int layer = 0;
    bool empty() const { return !renderbuffer && !texture; }
};

struct PassTarget;
struct PipelineKey;

struct Framebuffer : Object {
    static constexpr int max_color = 8;
    bool bound_once = false;
    std::array<Attachment, max_color> color;
    Attachment depth;
    Attachment stencil;
    // WebGL 1 keeps the combined attachment point apart from the two.
    Attachment depth_stencil;
    std::array<GLenum, max_color> draw_buffers { GL_COLOR_ATTACHMENT0, GL_NONE, GL_NONE, GL_NONE, GL_NONE, GL_NONE, GL_NONE, GL_NONE };
    GLenum read_buffer = GL_COLOR_ATTACHMENT0;
    std::shared_ptr<PassTarget> target;
};

struct Shader : Object {
    GLenum type = GL_VERTEX_SHADER;
    std::string source;
    bool compiled = false; // compileShader was called and succeeded
    std::string log;
    std::shared_ptr<glsl::Shader const> shader;
    // The source compiled asked for GL_EXT_draw_buffers: only then is its
    // gl_FragColor every draw buffer's.
    bool asks_draw_buffers = false;
    // How many programs it is attached to: deleted, it lives while any is.
    int attachments = 0;
};

struct ProgramPipelines;

// One linked program's uniform, with where a page's values for it are kept.
struct UniformSlot {
    int uniform = 0; // index into the linked program's uniforms
    int element = 0;
};

struct Program : Object {
    std::shared_ptr<Shader> vertex;
    std::shared_ptr<Shader> fragment;
    std::vector<std::pair<std::string, int>> bound_attributes; // bindAttribLocation, for the next link
    std::vector<std::string> feedback_varyings; // transformFeedbackVaryings, for the next link
    GLenum feedback_mode = GL_INTERLEAVED_ATTRIBS;
    bool linked = false;
    bool validated = false;
    std::string log;
    // Moves with every link: a uniform location of an earlier link is refused.
    std::uint64_t link_serial = 0;
    // What the last successful link gave.
    glsl::Program info;
    // Its gl_FragColor is written to every draw buffer.
    bool broadcasts = false;
    std::vector<std::string> linked_feedback_varyings;
    GLenum linked_feedback_mode = GL_INTERLEAVED_ATTRIBS;
    std::vector<UniformSlot> locations; // a location is an index into this
    std::vector<int> first_location; // by uniform: its element 0's location, -1 for a block's
    std::vector<std::uint8_t> block; // the default block's bytes
    std::vector<int> sampler_units; // by binding in set 1: the texture unit
    std::vector<int> block_bindings; // by uniform block: the binding point
    // Which attribute locations the program reads, and as what (0 float,
    // 1 int, 2 unsigned).
    std::uint32_t attribute_mask = 0;
    std::array<std::uint8_t, 16> attribute_base {};
    std::array<GLenum, 16> attribute_type {};
    std::shared_ptr<ProgramPipelines> pipelines;
    std::uint64_t block_version = 1; // moves when a uniform is set
    std::uint64_t sampler_version = 1; // moves when a sampler uniform is set
    ~Program() override
    {
        if (vertex)
            --vertex->attachments;
        if (fragment)
            --fragment->attachments;
    }
};

struct VertexAttribute {
    bool enabled = false;
    int size = 4;
    GLenum type = GL_FLOAT;
    bool normalized = false;
    bool integer = false;
    int stride = 0;
    std::int64_t offset = 0;
    std::uint32_t divisor = 0;
    std::shared_ptr<Buffer> buffer;
};

struct VertexArray : Object {
    bool bound_once = false;
    std::array<VertexAttribute, 16> attributes;
    std::shared_ptr<Buffer> elements;
};

struct Query : Object {
    GLenum target = 0; // set when first begun
    bool active = false;
    bool ended = false; // has a result on its way
    bool resolved = false; // the device's count has been read
    std::uint64_t result = 0;
    // The turn of the page's loop it was ended in: its result is not shown
    // before a later one, as WebGL requires.
    std::uint64_t ended_at = 0;
    // How many rounds of commands had been sent when it ended: its count
    // can be read once one more has.
    std::uint64_t ended_round = 0;
    // An occlusion query counts in a slot of its pool for each pass it
    // spans; past the last slot it answers that something was drawn.
    static constexpr std::uint32_t slot_count = 64;
    vk::VkQueryPool pool = 0;
    std::uint32_t slots = 0;
    bool in_pass = false;
    bool overflowed = false;
    std::shared_ptr<Gpu> gpu;
    ~Query() override;
};

struct Sync : Object {
    bool signaled = false;
    std::uint64_t made_at = 0; // the turn it was made in
    std::uint64_t flushed_at = 0; // the flush that sent what came before it
};

struct IndexedBuffer {
    std::shared_ptr<Buffer> buffer;
    std::int64_t offset = 0;
    std::int64_t size = 0; // 0: the whole buffer
};

struct TransformFeedback : Object {
    bool bound_once = false;
    bool active = false;
    bool paused = false;
    GLenum primitive = GL_POINTS;
    std::array<IndexedBuffer, 4> buffers;
    std::shared_ptr<Buffer> generic;
    std::shared_ptr<Program> program;
    // How far each buffer has been written since begin, in bytes.
    std::array<std::uint64_t, 4> written {};
    std::uint64_t vertices = 0; // recorded since begin
    std::uint64_t capacity = 0; // vertices the buffers have room for
};

// A value a query of the context answers with.
struct Param {
    enum class Kind : std::uint8_t {
        Null,
        Bool,
        Int,
        Uint,
        Float,
        String,
        Floats, // a Float32Array
        Ints, // an Int32Array
        Uints, // a Uint32Array
        Bools, // an array of booleans
        Numbers, // an array of numbers
        Object,
    };
    Kind kind = Kind::Null;
    bool boolean = false;
    std::int64_t integer = 0;
    double number = 0;
    std::string text;
    std::vector<double> numbers;
    std::vector<bool> booleans;
    std::shared_ptr<gl::Object> object;

    static Param null() { return {}; }
    static Param of_bool(bool value);
    static Param of_int(std::int64_t value);
    static Param of_uint(std::uint64_t value);
    static Param of_float(double value);
    static Param of_string(std::string value);
    static Param of_floats(std::vector<double> values);
    static Param of_ints(std::vector<double> values);
    static Param of_uints(std::vector<double> values);
    static Param of_bools(std::vector<bool> values);
    static Param of_numbers(std::vector<double> values);
    static Param of_object(std::shared_ptr<gl::Object> value);
};

// Bytes a page handed in: none at all (null), or some.
struct Bytes {
    std::uint8_t const* data = nullptr;
    std::size_t size = 0;
    bool given = false;
    static Bytes none() { return {}; }
    static Bytes of(std::uint8_t const* data, std::size_t size) { return { data, size, true }; }
};

// A picture from the page — an image, a canvas, a video frame, an
// ImageData: red, green, blue, alpha, eight bits each, the top row first.
struct Picture {
    int width = 0;
    int height = 0;
    std::uint8_t const* pixels = nullptr;
    bool premultiplied = false;
    // Taken as it is (an ImageBitmap): neither flipped nor changed in
    // alpha, whatever the pixel store says.
    bool as_is = false;
};

// The part of a picture a WebGL 2 call names by a size: so wide and so
// high, and for a 3D level `depth` such images one under another, from
// where the pixel store's skips say in the picture as UNPACK_FLIP_Y_WEBGL
// leaves it.
struct PictureCut {
    int width = 0;
    int height = 0;
    int depth = 1;
};

// The extensions a context can have; each is off until getExtension.
enum class Extension : std::uint8_t {
    AngleInstancedArrays,
    OesVertexArrayObject,
    OesElementIndexUint,
    OesStandardDerivatives,
    ExtFragDepth,
    WebglDrawBuffers,
    ExtShaderTextureLod,
    OesTextureFloat,
    OesTextureFloatLinear,
    OesTextureHalfFloat,
    OesTextureHalfFloatLinear,
    WebglDepthTexture,
    ExtBlendMinmax,
    ExtSrgb,
    ExtTextureFilterAnisotropic,
    WebglColorBufferFloat,
    ExtColorBufferFloat,
    ExtColorBufferHalfFloat,
    ExtFloatBlend,
    WebglCompressedTextureS3tc,
    WebglCompressedTextureS3tcSrgb,
    WebglCompressedTextureEtc,
    WebglCompressedTextureAstc,
    WebglLoseContext,
    WebglDebugRendererInfo,
    Count,
};

// The name a page asks for an extension by.
std::string_view extension_name(Extension extension);

struct Limits {
    int max_texture_size = 4096;
    int max_cube_size = 4096;
    int max_3d_size = 256;
    int max_array_layers = 256;
    int max_renderbuffer_size = 4096;
    int max_viewport[2] = { 4096, 4096 };
    int max_vertex_attribs = 16;
    int max_texture_units = 16;
    int max_vertex_texture_units = 16;
    int max_combined_texture_units = 32;
    int max_vertex_uniform_vectors = 1024;
    int max_fragment_uniform_vectors = 1024;
    int max_varying_vectors = 30;
    int max_draw_buffers = 8;
    int max_color_attachments = 8;
    int max_samples = 4;
    int max_uniform_buffer_bindings = 24;
    int max_uniform_block_size = 65536;
    int uniform_buffer_offset_alignment = 16;
    float max_anisotropy = 1;
    float point_size[2] = { 1, 1 };
    float line_width[2] = { 1, 1 };
};

// The drawing buffer as who shows it sees it: the picture drawn into, its
// memory, its size, and a count that moves whenever its pixels may have
// changed. (The page's painter reads it back today; a compositor that takes
// the picture itself needs no more than this.)
struct DrawingBufferView {
    vk::VkImage image = 0;
    vk::VkDeviceMemory memory = 0;
    vk::VkFormat format = 0;
    int width = 0;
    int height = 0;
    std::uint64_t changed = 0;
};

class Context {
public:
    // Null with `error` saying why: no device, or one that could not make
    // the drawing buffer. `version` is 1 or 2.
    static std::unique_ptr<Context> create(std::shared_ptr<Gpu> gpu, int version, ContextAttributes const& attributes, int width, int height,
        std::string& error);
    ~Context();
    Context(Context const&) = delete;
    Context& operator=(Context const&) = delete;

    int version() const { return m_version; }
    bool webgl2() const { return m_version == 2; }
    std::uint64_t id() const { return m_id; }
    Gpu& gpu() { return *m_gpu; }
    Limits const& limits() const { return m_limits; }
    // The attributes the context has, which may be less than was asked.
    ContextAttributes const& attributes() const { return m_attributes; }
    // The device stopped, or memory ran out where nothing could be done.
    bool lost() const { return m_failed || m_gpu->lost(); }

    // --- Errors ---
    GLenum get_error();
    void error(GLenum code, std::string message);
    // What was said of errors since the last call, for the console.
    std::vector<std::string> take_messages();
    bool has_messages() const { return !m_messages.empty(); }
    // A count that moves whenever the drawing buffer's pixels may have changed.
    std::uint64_t changes() const { return m_changed; }

    // --- Extensions ---
    bool supports(Extension extension) const;
    void enable(Extension extension);
    bool enabled(Extension extension) const { return m_extensions[static_cast<std::size_t>(extension)]; }

    // --- The drawing buffer ---
    int drawing_buffer_width() const { return m_buffer_width; }
    int drawing_buffer_height() const { return m_buffer_height; }
    // The canvas has a new size: a new drawing buffer, cleared.
    void resize(int width, int height);
    DrawingBufferView drawing_buffer();
    // The drawing buffer's pixels as the page shows them: red, green, blue,
    // alpha with the top row first, premultiplied or not as `premultiply`
    // asks. False when the device failed.
    bool read_drawing_buffer(std::uint8_t* rgba, bool premultiply);
    // The picture was shown: unless preserveDrawingBuffer, it is cleared.
    void presented();
    // Whether the page has drawn since the picture was last shown: a
    // buffer only cleared by being shown is no new picture.
    bool drawn_since_presented() const { return m_drawn_since_presented; }
    // The page's loop came round: queries and syncs made before may answer.
    void new_turn() { ++m_turn; }

    // --- Objects ---
    std::shared_ptr<Buffer> create_buffer();
    std::shared_ptr<Texture> create_texture();
    std::shared_ptr<Renderbuffer> create_renderbuffer();
    std::shared_ptr<Framebuffer> create_framebuffer();
    std::shared_ptr<Shader> create_shader(GLenum type);
    std::shared_ptr<Program> create_program();
    std::shared_ptr<VertexArray> create_vertex_array();
    std::shared_ptr<Sampler> create_sampler();
    std::shared_ptr<Query> create_query();
    std::shared_ptr<TransformFeedback> create_transform_feedback();
    void delete_buffer(std::shared_ptr<Buffer> const& buffer);
    void delete_texture(std::shared_ptr<Texture> const& texture);
    void delete_renderbuffer(std::shared_ptr<Renderbuffer> const& renderbuffer);
    void delete_framebuffer(std::shared_ptr<Framebuffer> const& framebuffer);
    void delete_shader(std::shared_ptr<Shader> const& shader);
    void delete_program(std::shared_ptr<Program> const& program);
    void delete_vertex_array(std::shared_ptr<VertexArray> const& array);
    void delete_sampler(std::shared_ptr<Sampler> const& sampler);
    void delete_query(std::shared_ptr<Query> const& query);
    void delete_sync(std::shared_ptr<Sync> const& sync);
    void delete_transform_feedback(std::shared_ptr<TransformFeedback> const& feedback);
    // An object of this context that is not deleted; an error is set and
    // false returned for one of another context or a deleted one. Null is
    // fine where `nullable`.
    bool usable(Object const* object, bool nullable, char const* what);

    // --- Fixed state ---
    void active_texture(GLenum texture);
    void blend_color(float r, float g, float b, float a);
    void blend_equation_separate(GLenum rgb, GLenum alpha);
    void blend_func_separate(GLenum src_rgb, GLenum dst_rgb, GLenum src_alpha, GLenum dst_alpha);
    void clear_color(float r, float g, float b, float a);
    void clear_depth(float depth);
    void clear_stencil(int stencil);
    void color_mask(bool r, bool g, bool b, bool a);
    void cull_face(GLenum mode);
    void depth_func(GLenum func);
    void depth_mask(bool flag);
    void depth_range(float near_plane, float far_plane);
    void set_capability(GLenum capability, bool on);
    bool is_enabled(GLenum capability);
    void front_face(GLenum mode);
    void hint(GLenum target, GLenum mode);
    void line_width(float width);
    void pixel_store(GLenum name, int value);
    void polygon_offset(float factor, float units);
    void sample_coverage(float value, bool invert);
    void scissor(int x, int y, int width, int height);
    void stencil_func_separate(GLenum face, GLenum func, int reference, std::uint32_t mask);
    void stencil_mask_separate(GLenum face, std::uint32_t mask);
    void stencil_op_separate(GLenum face, GLenum fail, GLenum depth_fail, GLenum pass);
    void viewport(int x, int y, int width, int height);
    Param get_parameter(GLenum name);
    Param get_indexed_parameter(GLenum target, std::uint32_t index);
    void flush();
    void finish();

    // --- Buffers ---
    void bind_buffer(GLenum target, std::shared_ptr<Buffer> buffer);
    void bind_buffer_base(GLenum target, std::uint32_t index, std::shared_ptr<Buffer> buffer);
    void bind_buffer_range(GLenum target, std::uint32_t index, std::shared_ptr<Buffer> buffer, std::int64_t offset, std::int64_t size);
    // `data` null with `size` set makes a buffer of zeros.
    void buffer_data(GLenum target, std::int64_t size, std::uint8_t const* data, GLenum usage);
    void buffer_sub_data(GLenum target, std::int64_t offset, std::uint8_t const* data, std::size_t size);
    void copy_buffer_sub_data(GLenum read_target, GLenum write_target, std::int64_t read_offset, std::int64_t write_offset, std::int64_t size);
    void get_buffer_sub_data(GLenum target, std::int64_t offset, std::uint8_t* out, std::size_t size);
    Param get_buffer_parameter(GLenum target, GLenum name);

    // --- Textures ---
    void bind_texture(GLenum target, std::shared_ptr<Texture> texture);
    void tex_parameter(GLenum target, GLenum name, double value, bool as_float);
    Param get_tex_parameter(GLenum target, GLenum name);
    void tex_image_2d(GLenum target, int level, GLenum internal_format, int width, int height, int border, GLenum format, GLenum type,
        Bytes data);
    void tex_image_2d(GLenum target, int level, GLenum internal_format, GLenum format, GLenum type, Picture const& picture,
        PictureCut const* cut = nullptr);
    void tex_sub_image_2d(GLenum target, int level, int x, int y, int width, int height, GLenum format, GLenum type, Bytes data);
    void tex_sub_image_2d(GLenum target, int level, int x, int y, GLenum format, GLenum type, Picture const& picture,
        PictureCut const* cut = nullptr);
    void tex_image_3d(GLenum target, int level, GLenum internal_format, int width, int height, int depth, int border, GLenum format, GLenum type,
        Bytes data);
    void tex_image_3d(GLenum target, int level, GLenum internal_format, GLenum format, GLenum type, Picture const& picture,
        PictureCut const& cut);
    void tex_sub_image_3d(GLenum target, int level, int x, int y, int z, int width, int height, int depth, GLenum format, GLenum type,
        Bytes data);
    void tex_sub_image_3d(GLenum target, int level, int x, int y, int z, GLenum format, GLenum type, Picture const& picture,
        PictureCut const& cut);
    // With a buffer bound to PIXEL_UNPACK_BUFFER, the pixels are in it at
    // `offset`: the page's `data` above must then be none, and these read it.
    void tex_image_from_buffer(bool sub, bool three, GLenum target, int level, GLenum internal_format, int x, int y, int z, int width, int height,
        int depth, int border, GLenum format, GLenum type, std::int64_t offset);
    void tex_storage_2d(GLenum target, int levels, GLenum internal_format, int width, int height);
    void tex_storage_3d(GLenum target, int levels, GLenum internal_format, int width, int height, int depth);
    void copy_tex_image_2d(GLenum target, int level, GLenum internal_format, int x, int y, int width, int height, int border);
    void copy_tex_sub_image_2d(GLenum target, int level, int xoffset, int yoffset, int x, int y, int width, int height);
    void copy_tex_sub_image_3d(GLenum target, int level, int xoffset, int yoffset, int zoffset, int x, int y, int width, int height);
    void compressed_tex_image(bool three, GLenum target, int level, GLenum internal_format, int width, int height, int depth, int border,
        Bytes data);
    void compressed_tex_sub_image(bool three, GLenum target, int level, int x, int y, int z, int width, int height, int depth, GLenum format,
        Bytes data);
    void generate_mipmap(GLenum target);
    // A PIXEL_UNPACK_BUFFER is bound: a page's own pixels are refused.
    bool unpack_buffer_bound() const { return m_unpack_buffer != nullptr; }
    bool pack_buffer_bound() const { return m_pack_buffer != nullptr; }
    PixelStore const& pixel_store() const { return m_store; }

    // --- Samplers ---
    void bind_sampler(std::uint32_t unit, std::shared_ptr<Sampler> sampler);
    void sampler_parameter(Sampler& sampler, GLenum name, double value, bool as_float);
    Param get_sampler_parameter(Sampler& sampler, GLenum name);

    // --- Renderbuffers and framebuffers ---
    void bind_renderbuffer(GLenum target, std::shared_ptr<Renderbuffer> renderbuffer);
    void renderbuffer_storage(GLenum target, int samples, GLenum internal_format, int width, int height, bool multisample_call);
    Param get_renderbuffer_parameter(GLenum target, GLenum name);
    void bind_framebuffer(GLenum target, std::shared_ptr<Framebuffer> framebuffer);
    void framebuffer_renderbuffer(GLenum target, GLenum attachment, GLenum renderbuffer_target, std::shared_ptr<Renderbuffer> renderbuffer);
    void framebuffer_texture_2d(GLenum target, GLenum attachment, GLenum texture_target, std::shared_ptr<Texture> texture, int level);
    void framebuffer_texture_layer(GLenum target, GLenum attachment, std::shared_ptr<Texture> texture, int level, int layer);
    GLenum check_framebuffer_status(GLenum target);
    Param get_framebuffer_attachment_parameter(GLenum target, GLenum attachment, GLenum name);
    void draw_buffers(std::span<GLenum const> buffers);
    void read_buffer(GLenum source);
    void blit_framebuffer(int sx0, int sy0, int sx1, int sy1, int dx0, int dy0, int dx1, int dy1, std::uint32_t mask, GLenum filter);
    void invalidate_framebuffer(GLenum target, std::span<GLenum const> attachments, bool sub, int x, int y, int width, int height);
    Param get_internalformat_parameter(GLenum target, GLenum internal_format, GLenum name);

    // --- Clearing and reading ---
    void clear(std::uint32_t mask);
    // clearBufferfv, clearBufferiv, clearBufferuiv: `values` as the bits of
    // the type `kind` names (0 float, 1 int, 2 unsigned).
    void clear_buffer(GLenum buffer, int draw_buffer, int kind, std::span<std::uint32_t const> values);
    void clear_buffer_depth_stencil(GLenum buffer, int draw_buffer, float depth, int stencil);
    void read_pixels(int x, int y, int width, int height, GLenum format, GLenum type, std::uint8_t* out, std::size_t out_size);
    void read_pixels_to_buffer(int x, int y, int width, int height, GLenum format, GLenum type, std::int64_t offset);

    // --- Shaders and programs ---
    void shader_source(Shader& shader, std::string source);
    void compile_shader(Shader& shader);
    Param get_shader_parameter(Shader& shader, GLenum name);
    void attach_shader(Program& program, std::shared_ptr<Shader> shader);
    void detach_shader(Program& program, Shader& shader);
    void bind_attrib_location(Program& program, std::uint32_t index, std::string_view name);
    void link_program(Program& program);
    void validate_program(Program& program);
    void use_program(std::shared_ptr<Program> program);
    Param get_program_parameter(Program& program, GLenum name);
    int get_attrib_location(Program& program, std::string_view name);
    // A uniform's location, or -1.
    int get_uniform_location(Program& program, std::string_view name);
    // What getShaderPrecisionFormat answers: range minimum, range maximum
    // and precision; false after an error.
    bool shader_precision_format(GLenum shader_type, GLenum precision_type, int out[3]);
    // uniform[1234][fi]v and their unsigned kin: `kind` 0 float, 1 int,
    // 2 unsigned; `components` 1 to 4; the values' bits.
    void uniform(Program* program, std::uint64_t serial, int location, int kind, int components, std::span<std::uint32_t const> values);
    void uniform_matrix(Program* program, std::uint64_t serial, int location, int columns, int rows, bool transpose, std::span<float const> values);
    Param get_uniform(Program& program, std::uint64_t serial, int location);
    // WebGL 2's questions about a program.
    Param get_active_uniforms(Program& program, std::span<std::uint32_t const> indices, GLenum name);
    std::uint32_t get_uniform_block_index(Program& program, std::string_view name);
    Param get_active_uniform_block_parameter(Program& program, std::uint32_t index, GLenum name);
    std::optional<std::string> get_active_uniform_block_name(Program& program, std::uint32_t index);
    void uniform_block_binding(Program& program, std::uint32_t index, std::uint32_t binding);
    void transform_feedback_varyings(Program& program, std::vector<std::string> names, GLenum mode);
    int get_frag_data_location(Program& program, std::string_view name);
    // The limits and extensions a shader of this context compiles under.
    glsl::Options compiler_options() const;

    // --- Vertex attributes ---
    void bind_vertex_array(std::shared_ptr<VertexArray> array);
    void enable_vertex_attrib_array(std::uint32_t index, bool on);
    void vertex_attrib_pointer(std::uint32_t index, int size, GLenum type, bool normalized, int stride, std::int64_t offset, bool integer);
    void vertex_attrib_divisor(std::uint32_t index, std::uint32_t divisor);
    // vertexAttrib[1234]f, vertexAttribI4i, vertexAttribI4ui: the four
    // values' bits and their kind (0 float, 1 int, 2 unsigned).
    void vertex_attrib(std::uint32_t index, int kind, std::array<std::uint32_t, 4> bits);
    Param get_vertex_attrib(std::uint32_t index, GLenum name);
    std::int64_t get_vertex_attrib_offset(std::uint32_t index, GLenum name);

    // --- Drawing ---
    void draw_arrays(GLenum mode, int first, int count, int instances, bool instanced_call);
    void draw_elements(GLenum mode, int count, GLenum type, std::int64_t offset, int instances, bool instanced_call);
    void draw_range_elements(GLenum mode, std::uint32_t start, std::uint32_t end, int count, GLenum type, std::int64_t offset);

    // --- Queries, syncs, transform feedback (WebGL 2) ---
    void begin_query(GLenum target, std::shared_ptr<Query> query);
    void end_query(GLenum target);
    Param get_query(GLenum target, GLenum name);
    Param get_query_parameter(Query& query, GLenum name);
    std::shared_ptr<Sync> fence_sync(GLenum condition, std::uint32_t flags);
    GLenum client_wait_sync(Sync& sync, std::uint32_t flags, std::uint64_t timeout);
    Param get_sync_parameter(Sync& sync, GLenum name);
    void bind_transform_feedback(GLenum target, std::shared_ptr<TransformFeedback> feedback);
    void begin_transform_feedback(GLenum primitive);
    void end_transform_feedback();
    void pause_transform_feedback();
    void resume_transform_feedback();

    // What is bound where, for the bindings' own checks.
    std::shared_ptr<Program> const& current_program() const { return m_program; }
    std::shared_ptr<Buffer> const& bound_buffer(GLenum target);

    // One attachment of what is drawn into, as the device sees it.
    struct TargetImage {
        std::shared_ptr<GpuImage> image;
        std::uint32_t level = 0;
        std::uint32_t layer = 0;
        FormatInfo const* format = nullptr;
    };
    // A framebuffer, resolved: the pictures a pass draws into.
    struct Target {
        std::array<TargetImage, Framebuffer::max_color> color;
        std::array<bool, Framebuffer::max_color> draws {}; // drawBuffers names it
        TargetImage depth_stencil;
        bool has_depth = false;
        bool has_stencil = false;
        int width = 0;
        int height = 0;
        int samples = 1;
        bool is_default = false;
    };

private:
    Context() = default;
    bool start(int width, int height, std::string& error);

    // --- Recording (Context.cpp) ---
    vk::VkCommandBuffer commands();
    void end_pass();
    // Sends what was recorded and waits for it; false when the device failed.
    bool submit();
    void keep(std::shared_ptr<GpuBuffer> const& buffer);
    void keep(std::shared_ptr<GpuImage> const& image);
    void keep_other(std::shared_ptr<void> other) { m_kept_others.push_back(std::move(other)); }
    // Room in a buffer that lives until the next submit: for uniforms,
    // staged pixels, made-up indices and constant attributes.
    struct Room {
        GpuBuffer* buffer = nullptr;
        std::uint64_t offset = 0;
        std::uint8_t* bytes = nullptr;
    };
    Room room(std::uint64_t size);
    void barrier();
    void fail(char const* what);
    // Memory for `bytes` more of the page's objects: false, with
    // OUT_OF_MEMORY set, past the context's cap.
    bool charge(std::uint64_t bytes);
    std::shared_ptr<GpuImage> make_image(ImageShape const& shape);
    // A new picture's first use: moved to the general layout and cleared.
    void prepare(GpuImage& image);
    void clear_image(GpuImage& image, std::uint32_t level, std::uint32_t levels, std::uint32_t layer, std::uint32_t layers);
    vk::VkFormat kept_format(FormatInfo const& info) const;
    bool device_can(vk::VkFormat format, vk::VkFlags features);
    void upload(GpuImage& image, std::uint32_t level, std::uint32_t layer, int x, int y, int z, int width, int height, int depth,
        std::uint8_t const* texels, std::size_t size, bool with_stencil);
    // A picture's texels read back, tightly packed; empty when the device failed.
    std::vector<std::uint8_t> download(GpuImage& image, std::uint32_t level, std::uint32_t layer, int x, int y, int width, int height,
        vk::VkFlags aspect);

    // --- Fixed state (State.cpp) ---
    Param parameter_webgl2(GLenum name, bool& known);

    // --- Buffers (Buffers.cpp) ---
    std::shared_ptr<Buffer>* buffer_slot(GLenum target);
    Buffer* buffer_at(GLenum target, char const* function);
    // The device's copy brought up to the bytes; false when there is no memory.
    bool sync_buffer(Buffer& buffer);
    void buffer_changed(Buffer& buffer, std::size_t from, std::size_t to);
    // The bytes brought up to the device's copy.
    void read_back(Buffer& buffer);
    bool bound_for_feedback(Buffer const& buffer) const;
    bool bound_elsewhere(Buffer const& buffer) const;
    bool bind_allowed(GLenum target, Buffer& buffer, char const* function);

    // --- Textures (Textures.cpp) ---
    struct TexTarget {
        Texture* texture = nullptr;
        int face = 0;
        bool three = false; // 3D or an array
    };
    bool texture_target(GLenum target, bool three, bool faces_too, TexTarget& out, char const* function);
    std::shared_ptr<Texture>* texture_slot(GLenum target);
    Texture* texture_at(GLenum target, char const* function);
    FormatInfo const* texture_format(GLenum internal_format, GLenum format, GLenum type, char const* function);
    bool format_usable(FormatInfo const& info) const;
    bool check_level_size(GLenum target, int level, int width, int height, int depth, char const* function);
    // `texels` empty makes a level of zeros.
    void define_level(Texture& texture, int face, int level, FormatInfo const& format, int width, int height, int depth,
        std::vector<std::uint8_t> texels);
    void write_level(Texture& texture, int face, int level, int x, int y, int z, int width, int height, int depth,
        std::vector<std::uint8_t> const& texels);
    std::size_t level_bytes(TextureLevel const& level, int width, int height, int depth) const;
    void tex_image(bool three, bool sub, GLenum target, int level, GLenum internal_format, int x, int y, int z, int width, int height, int depth,
        int border, GLenum format, GLenum type, std::uint8_t const* data, std::size_t size, bool given, PixelStore const& store,
        Conversion conversion, char const* function);
    void tex_picture(bool three, bool sub, GLenum target, int level, GLenum internal_format, int x, int y, int z, GLenum format, GLenum type,
        Picture const& picture, PictureCut const* cut, char const* function);
    ImageShape texture_shape(Texture const& texture, TextureLevel const& first, int levels) const;
    // The texture's picture made to hold every level that agrees with its
    // base; false when the device has no memory for it.
    bool settle(Texture& texture);
    bool level_fits(Texture const& texture, int face, int level) const;
    // A level's own picture, for a framebuffer attachment.
    bool level_image(Texture& texture, int face, int level, TargetImage& out);
    // Whether a sampler can read the texture, by the completeness rules.
    bool complete(Texture const& texture, SamplerState const& sampling) const;
    int level_count(Texture const& texture) const;
    void texture_changed(Texture& texture);
    void unbind_texture_everywhere(std::shared_ptr<Texture> const& texture);
    vk::VkSampler sampler_for(SamplerState const& state, Texture const& texture);
    GpuImage* fallback_texture(GLenum sampler_type);
    void copy_from_framebuffer(Texture& texture, int face, int level, int xoffset, int yoffset, int zoffset, int x, int y, int width,
        int height, char const* function);

    // --- Framebuffers (Framebuffers.cpp) ---
    Framebuffer* framebuffer_at(GLenum target, char const* function, bool& ok);
    Attachment* attachment_slot(Framebuffer& framebuffer, GLenum attachment);
    GLenum status_of(Framebuffer const& framebuffer);
    bool attachment_info(Attachment const& attachment, FormatInfo const*& format, int& width, int& height, int& samples) const;
    // The framebuffer drawn into (or read from), resolved; false with
    // INVALID_FRAMEBUFFER_OPERATION set when it is not complete.
    bool resolve_target(bool reading, Target& out, char const* function);
    bool resolve_framebuffer(Framebuffer* framebuffer, Target& out);
    void default_target(Target& out);
    // The pass that draws into a target, begun unless it is the open one.
    bool begin_pass(Target const& target, Framebuffer* framebuffer);
    vk::VkRenderPass render_pass_for(Target const& target);
    bool make_drawing_buffer(int width, int height);
    // The multisampled drawing buffer's pixels brought into the picture
    // that is read.
    void resolve_drawing_buffer();
    void drawing_buffer_changed();
    // The color a read reads: the read buffer's picture, single-sampled.
    bool read_source(TargetImage& out, int& width, int& height, char const* function);
    void detach_everywhere(Texture const* texture, Renderbuffer const* renderbuffer);
    // What a clear does: which buffers, the values, and whether the masks
    // and the scissor hold it back (they do not for the clears the context
    // makes on its own).
    struct Clearing {
        bool color = false;
        int only_color = -1; // one draw buffer, or all of them
        int kind = 0; // of the color: 0 float, 1 int, 2 unsigned
        std::uint32_t color_bits[4] = { 0, 0, 0, 0 };
        bool depth = false;
        float depth_value = 1;
        bool stencil = false;
        int stencil_value = 0;
        bool masked = true;
    };
    void clear_attachments(Target const& target, Framebuffer* framebuffer, Clearing const& clearing);
    vk::VkPipeline fill_pipeline(vk::VkRenderPass pass, bool color, std::uint32_t color_mask, bool stencil, int samples);
    bool feedback_loop(Texture const& texture) const;
    bool feedback_source_is(Texture const& texture, int face, int level) const;
    bool color_renderable(FormatInfo const& info, vk::VkFormat kept);
    Attachment const* depth_attachment(Framebuffer const& framebuffer) const;
    Attachment const* stencil_attachment(Framebuffer const& framebuffer) const;
    bool attachment_image(Attachment const& attachment, TargetImage& out);

    // --- Programs (Programs.cpp) ---
    bool location_ok(Program* program, std::uint64_t serial, int location, char const* function, bool& silent);
    void build_program(Program& program);
    void release_program(Program& program);

    // --- Drawing (Draw.cpp) ---
    struct DrawCall {
        GLenum mode = 0;
        bool indexed = false;
        int first = 0;
        int count = 0;
        GLenum type = 0;
        std::int64_t offset = 0;
        int instances = 1;
    };
    void draw(DrawCall const& call, char const* function);
    bool index_range(Buffer& buffer, GLenum type, std::uint64_t offset, std::uint32_t count, IndexRange& out);
    vk::VkPipeline make_pipeline(ProgramPipelines& pipelines, PipelineKey const& key, bool feeding);

    // --- Queries and feedback (Queries.cpp) ---
    void settle_queries();
    std::shared_ptr<Query>* query_slot(GLenum target);
    // An occlusion query that is running counts inside each pass.
    void query_pass_begin();
    void query_pass_end();

    friend struct ProgramPipelines;
    friend struct DrawState;

    std::shared_ptr<Gpu> m_gpu;
    int m_version = 1;
    std::uint64_t m_id = 0;
    ContextAttributes m_attributes;
    Limits m_limits;
    bool m_failed = false;
    std::array<bool, static_cast<std::size_t>(Extension::Count)> m_extensions {};
    std::vector<GLenum> m_errors;
    std::vector<std::string> m_messages;
    std::uint64_t m_turn = 0;
    std::uint64_t m_charged = 0;
    std::shared_ptr<std::uint64_t> m_charge; // what the context's objects hold, given back as they go

    // The device formats that stand for GL's depth and stencil formats here.
    vk::VkFormat m_depth16 = 0;
    vk::VkFormat m_depth24 = 0;
    vk::VkFormat m_depth24_stencil8 = 0;
    vk::VkFormat m_depth32f_stencil8 = 0;
    vk::VkFormat m_stencil8 = 0;

    // Recording.
    vk::VkCommandPool m_pool = 0;
    vk::VkCommandBuffer m_commands = nullptr;
    vk::VkFence m_fence = 0;
    bool m_recording = false;
    std::uint64_t m_epoch = 1;
    std::uint64_t m_submits = 0;
    std::vector<std::shared_ptr<GpuBuffer>> m_kept_buffers;
    std::vector<std::shared_ptr<GpuImage>> m_kept_images;
    std::vector<std::shared_ptr<void>> m_kept_others;
    struct Chunk {
        std::shared_ptr<GpuBuffer> buffer;
        std::uint64_t used = 0;
    };
    std::vector<Chunk> m_chunks;
    std::size_t m_chunk = 0;
    std::vector<vk::VkDescriptorPool> m_pools;
    std::size_t m_pool_at = 0;
    vk::VkDescriptorPool descriptor_pool(bool next);

    // The pass that is open, and what has been set in it.
    PassTarget* m_pass = nullptr;
    struct InPass {
        vk::VkPipeline pipeline = 0;
        bool discarding = false; // the pipeline bound discards before rasterizing
        bool dynamic = false; // the dynamic state was set since the pass began
        std::uint64_t dynamic_stamp = 0;
    } m_in_pass;
    std::uint64_t m_dynamic_stamp = 1; // moves when viewport, scissor or the like change
    std::map<std::vector<std::uint32_t>, vk::VkRenderPass> m_passes;
    std::vector<std::pair<SamplerState, vk::VkSampler>> m_samplers;
    std::map<GLenum, std::shared_ptr<GpuImage>> m_fallbacks;
    vk::VkShaderModule m_quad_vertex = 0;
    vk::VkShaderModule m_fill_fragment = 0;
    vk::VkShaderModule m_empty_fragment = 0;
    vk::VkPipelineLayout m_fill_layout = 0;
    std::map<std::vector<std::uint32_t>, vk::VkPipeline> m_fill_pipelines;

    // The drawing buffer.
    // The size the canvas asked for, which the buffer's may be under.
    int m_asked_width = -1;
    int m_asked_height = -1;
    int m_buffer_width = 0;
    int m_buffer_height = 0;
    std::shared_ptr<GpuImage> m_color; // what is read and shown
    std::shared_ptr<GpuImage> m_multisample; // what is drawn into, with antialiasing
    std::shared_ptr<GpuImage> m_depth_stencil;
    std::shared_ptr<PassTarget> m_default_target;
    bool m_resolve_stale = false;
    std::uint64_t m_changed = 1;
    bool m_drawn_since_presented = true;

    // Fixed state.
    struct StencilFace {
        GLenum func = GL_ALWAYS;
        int reference = 0;
        std::uint32_t value_mask = 0xffffffffu;
        std::uint32_t write_mask = 0xffffffffu;
        GLenum fail = GL_KEEP;
        GLenum depth_fail = GL_KEEP;
        GLenum pass = GL_KEEP;
    };
    struct State {
        std::uint32_t active_unit = 0;
        float blend_color[4] = { 0, 0, 0, 0 };
        GLenum blend_equation_rgb = GL_FUNC_ADD;
        GLenum blend_equation_alpha = GL_FUNC_ADD;
        GLenum blend_src_rgb = GL_ONE;
        GLenum blend_dst_rgb = GL_ZERO;
        GLenum blend_src_alpha = GL_ONE;
        GLenum blend_dst_alpha = GL_ZERO;
        float clear_color[4] = { 0, 0, 0, 0 };
        float clear_depth = 1;
        int clear_stencil = 0;
        bool color_mask[4] = { true, true, true, true };
        GLenum cull_face = GL_BACK;
        GLenum depth_func = GL_LESS;
        bool depth_mask = true;
        float depth_range[2] = { 0, 1 };
        GLenum front_face = GL_CCW;
        GLenum mipmap_hint = GL_DONT_CARE;
        GLenum derivative_hint = GL_DONT_CARE;
        float line_width = 1;
        float polygon_offset_factor = 0;
        float polygon_offset_units = 0;
        float sample_coverage = 1;
        bool sample_coverage_invert = false;
        int scissor[4] = { 0, 0, 0, 0 };
        int viewport[4] = { 0, 0, 0, 0 };
        StencilFace stencil_front;
        StencilFace stencil_back;
        bool blend = false;
        bool cull = false;
        bool depth_test = false;
        bool dither = true;
        bool polygon_offset_fill = false;
        bool sample_alpha_to_coverage = false;
        bool sample_coverage_on = false;
        bool scissor_test = false;
        bool stencil_test = false;
        bool rasterizer_discard = false;
    } m_state;
    PixelStore m_store;

    // What is bound.
    struct Unit {
        std::shared_ptr<Texture> texture_2d;
        std::shared_ptr<Texture> texture_cube;
        std::shared_ptr<Texture> texture_3d;
        std::shared_ptr<Texture> texture_array;
        std::shared_ptr<Sampler> sampler;
    };
    std::array<Unit, 32> m_units;
    std::shared_ptr<Buffer> m_array_buffer;
    std::shared_ptr<Buffer> m_copy_read_buffer;
    std::shared_ptr<Buffer> m_copy_write_buffer;
    std::shared_ptr<Buffer> m_pack_buffer;
    std::shared_ptr<Buffer> m_unpack_buffer;
    std::shared_ptr<Buffer> m_uniform_buffer;
    std::array<IndexedBuffer, 24> m_uniform_buffers;
    std::shared_ptr<Renderbuffer> m_renderbuffer;
    std::shared_ptr<Framebuffer> m_draw_framebuffer;
    std::shared_ptr<Framebuffer> m_read_framebuffer;
    std::shared_ptr<Program> m_program;
    std::shared_ptr<VertexArray> m_default_vertex_array;
    std::shared_ptr<VertexArray> m_vertex_array; // never null
    std::shared_ptr<TransformFeedback> m_default_feedback;
    std::shared_ptr<TransformFeedback> m_feedback; // never null in WebGL 2
    std::shared_ptr<Query> m_query_samples;
    std::shared_ptr<Query> m_query_feedback;
    std::vector<std::shared_ptr<Query>> m_pending_queries;
    // The default framebuffer's drawBuffers and readBuffer.
    GLenum m_default_draw_buffer = GL_BACK;
    GLenum m_default_read_buffer = GL_BACK;
    // The constant value of each attribute, and its kind.
    std::array<std::array<std::uint32_t, 4>, 16> m_attribute_values {};
    std::array<std::uint8_t, 16> m_attribute_kinds {};
};

}
