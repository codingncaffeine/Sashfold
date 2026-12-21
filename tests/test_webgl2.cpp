#include "Test.h"

#include "gpu/gl/Context.h"

#include <array>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

// The GL state of a WebGL 2 context, driven with no script: what WebGL 2
// adds to WebGL 1 — 3D and array textures, storage that cannot change,
// integer and float buffers, several draw buffers, framebuffers read and
// drawn apart, multisampling, uniform buffers, instancing, vertex array
// and sampler objects, transform feedback, queries, syncs and pixel
// buffers — each read back and held to values worked out by hand.
//
// It runs on whatever Vulkan device the machine has; with none it says so
// and is not run, unless SASHFOLD_REQUIRE_GPU=1 makes that a failure.

using namespace sashfold;
using namespace sashfold::gpu;
using namespace sashfold::gpu::gl;

namespace {

std::shared_ptr<Gpu> g_gpu;

std::unique_ptr<Context> make_context(int width = 8, int height = 8)
{
    ContextAttributes attributes;
    attributes.antialias = false;
    std::string error;
    std::unique_ptr<Context> context = Context::create(g_gpu, 2, attributes, width, height, error);
    if (!context)
        std::cerr << "no context: " << error << "\n";
    return context;
}

struct Rgba {
    int r = 0;
    int g = 0;
    int b = 0;
    int a = 0;
    bool operator==(Rgba const&) const = default;
};

std::ostream& operator<<(std::ostream& out, Rgba const& c)
{
    return out << "(" << c.r << ", " << c.g << ", " << c.b << ", " << c.a << ")";
}

Rgba pixel(Context& gl, int x, int y)
{
    std::uint8_t bytes[4] = { 9, 9, 9, 9 };
    gl.read_pixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, bytes, 4);
    return { bytes[0], bytes[1], bytes[2], bytes[3] };
}

bool near(Rgba const& a, Rgba const& b, int tolerance = 1)
{
    return std::abs(a.r - b.r) <= tolerance && std::abs(a.g - b.g) <= tolerance && std::abs(a.b - b.b) <= tolerance
        && std::abs(a.a - b.a) <= tolerance;
}

#define CHECK_NEAR(actual, expected) \
    do { \
        Rgba const actual_value = (actual); \
        Rgba const expected_value = (expected); \
        if (!::sashfold::test::check(near(actual_value, expected_value), #actual " is about " #expected, __FILE__, __LINE__)) \
            std::cerr << "       actual:   " << actual_value << "\n       expected: " << expected_value << "\n"; \
    } while (false)

#define CHECK_NO_ERROR(gl) CHECK_EQ((gl).get_error(), GLenum { GL_NO_ERROR })
#define CHECK_ERROR(gl, code) CHECK_EQ((gl).get_error(), GLenum { code })

std::shared_ptr<Program> program(Context& gl, std::string const& vertex, std::string const& fragment,
    std::vector<std::pair<std::string, int>> const& locations = {}, std::vector<std::string> const& feedback = {})
{
    std::shared_ptr<Program> made = gl.create_program();
    for (auto const& [type, source] : { std::pair<GLenum, std::string const&> { GL_VERTEX_SHADER, vertex },
             std::pair<GLenum, std::string const&> { GL_FRAGMENT_SHADER, fragment } }) {
        std::shared_ptr<Shader> shader = gl.create_shader(type);
        gl.shader_source(*shader, source);
        gl.compile_shader(*shader);
        if (!shader->compiled)
            std::cerr << "a shader did not compile: " << shader->log << "\n";
        gl.attach_shader(*made, shader);
    }
    for (auto const& [name, location] : locations)
        gl.bind_attrib_location(*made, static_cast<std::uint32_t>(location), name);
    if (!feedback.empty())
        gl.transform_feedback_varyings(*made, feedback, GL_INTERLEAVED_ATTRIBS);
    gl.link_program(*made);
    if (!made->linked)
        std::cerr << "a program did not link: " << made->log << "\n";
    return made;
}

std::uint32_t bits_of(float value)
{
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, 4);
    return bits;
}

void uniform4f(Context& gl, Program& p, char const* name, float x, float y, float z, float w)
{
    std::uint32_t const values[4] = { bits_of(x), bits_of(y), bits_of(z), bits_of(w) };
    gl.uniform(&p, p.link_serial, gl.get_uniform_location(p, name), 0, 4, values);
}

void uniform1i(Context& gl, Program& p, char const* name, int value)
{
    std::uint32_t const values[1] = { static_cast<std::uint32_t>(value) };
    gl.uniform(&p, p.link_serial, gl.get_uniform_location(p, name), 1, 1, values);
}

template<typename T>
std::shared_ptr<Buffer> buffer_of(Context& gl, GLenum target, std::vector<T> const& values, GLenum usage = GL_STATIC_DRAW)
{
    std::shared_ptr<Buffer> buffer = gl.create_buffer();
    gl.bind_buffer(target, buffer);
    gl.buffer_data(target, static_cast<std::int64_t>(values.size() * sizeof(T)), reinterpret_cast<std::uint8_t const*>(values.data()), usage);
    return buffer;
}

char const* const flat_vertex = "#version 300 es\nin vec4 position;\nvoid main() { gl_Position = position; }\n";
char const* const flat_fragment = "#version 300 es\nprecision mediump float;\nuniform vec4 color;\nout vec4 result;\nvoid main() { result = color; }\n";

std::vector<float> const quad { -1, -1, 1, -1, -1, 1, -1, 1, 1, -1, 1, 1 };

std::shared_ptr<Texture> texture_2d(Context& gl, GLenum internal_format, int width, int height)
{
    std::shared_ptr<Texture> texture = gl.create_texture();
    gl.bind_texture(GL_TEXTURE_2D, texture);
    gl.tex_storage_2d(GL_TEXTURE_2D, 1, internal_format, width, height);
    return texture;
}

std::shared_ptr<Framebuffer> framebuffer_of(Context& gl, std::shared_ptr<Texture> const& texture)
{
    std::shared_ptr<Framebuffer> framebuffer = gl.create_framebuffer();
    gl.bind_framebuffer(GL_FRAMEBUFFER, framebuffer);
    gl.framebuffer_texture_2d(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    return framebuffer;
}

void test_textures()
{
    std::unique_ptr<Context> context = make_context();
    CHECK(context != nullptr);
    if (!context)
        return;
    Context& gl = *context;
    CHECK_EQ(gl.get_parameter(GL_VERSION).text.substr(0, 9), std::string("WebGL 2.0"));
    CHECK(gl.get_parameter(GL_MAX_3D_TEXTURE_SIZE).integer >= 256);
    // A 3D texture, two by one by two: each layer read through a framebuffer.
    std::shared_ptr<Texture> const volume = gl.create_texture();
    gl.bind_texture(GL_TEXTURE_3D, volume);
    std::uint8_t const texels[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
    gl.tex_image_3d(GL_TEXTURE_3D, 0, GL_RGBA8, 2, 1, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, Bytes::of(texels, 16));
    CHECK_NO_ERROR(gl);
    std::shared_ptr<Framebuffer> const framebuffer = gl.create_framebuffer();
    gl.bind_framebuffer(GL_FRAMEBUFFER, framebuffer);
    gl.framebuffer_texture_layer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, volume, 0, 0);
    CHECK_EQ(gl.check_framebuffer_status(GL_FRAMEBUFFER), GLenum { GL_FRAMEBUFFER_COMPLETE });
    CHECK_EQ(pixel(gl, 1, 0), (Rgba { 5, 6, 7, 8 }));
    gl.framebuffer_texture_layer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, volume, 0, 1);
    CHECK_EQ(pixel(gl, 0, 0), (Rgba { 9, 10, 11, 12 }));
    CHECK_EQ(pixel(gl, 1, 0), (Rgba { 13, 14, 15, 16 }));
    gl.framebuffer_texture_layer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, volume, 0, 2);
    CHECK_EQ(gl.check_framebuffer_status(GL_FRAMEBUFFER), GLenum { GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT });
    // An array texture with storage: zeros, then one layer written.
    std::shared_ptr<Texture> const layers = gl.create_texture();
    gl.bind_texture(GL_TEXTURE_2D_ARRAY, layers);
    gl.tex_storage_3d(GL_TEXTURE_2D_ARRAY, 1, GL_RGBA8, 2, 2, 3);
    std::uint8_t const one[4] = { 40, 50, 60, 70 };
    gl.tex_sub_image_3d(GL_TEXTURE_2D_ARRAY, 0, 1, 1, 2, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, Bytes::of(one, 4));
    CHECK_NO_ERROR(gl);
    gl.framebuffer_texture_layer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, layers, 0, 2);
    CHECK_EQ(pixel(gl, 1, 1), (Rgba { 40, 50, 60, 70 }));
    CHECK_EQ(pixel(gl, 0, 0), (Rgba { 0, 0, 0, 0 }));
    gl.framebuffer_texture_layer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, layers, 0, 1);
    CHECK_EQ(pixel(gl, 1, 1), (Rgba { 0, 0, 0, 0 }));
    // Storage is for good.
    gl.tex_storage_3d(GL_TEXTURE_2D_ARRAY, 1, GL_RGBA8, 2, 2, 3);
    CHECK_ERROR(gl, GL_INVALID_OPERATION);
    gl.tex_image_3d(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, 2, 2, 3, 0, GL_RGBA, GL_UNSIGNED_BYTE, Bytes::none());
    CHECK_ERROR(gl, GL_INVALID_OPERATION);
    gl.tex_storage_2d(GL_TEXTURE_2D, 1, GL_RGBA8, 4, 4);
    CHECK_ERROR(gl, GL_INVALID_OPERATION);
    std::shared_ptr<Texture> const flat = gl.create_texture();
    gl.bind_texture(GL_TEXTURE_2D, flat);
    gl.tex_storage_2d(GL_TEXTURE_2D, 4, GL_RGBA8, 4, 4);
    CHECK_ERROR(gl, GL_INVALID_OPERATION);
    gl.tex_storage_2d(GL_TEXTURE_2D, 1, GL_RGBA, 4, 4);
    CHECK_ERROR(gl, GL_INVALID_ENUM);
    // The pairs of format and type an internal format takes, and no others.
    gl.tex_image_2d(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_FLOAT, Bytes::none());
    CHECK_ERROR(gl, GL_INVALID_OPERATION);
    gl.tex_image_2d(GL_TEXTURE_2D, 0, GL_RGBA16F, 1, 1, 0, GL_RGBA, GL_HALF_FLOAT, Bytes::none());
    CHECK_NO_ERROR(gl);
    gl.tex_image_2d(GL_TEXTURE_2D, 0, GL_R8UI, 1, 1, 0, GL_RED, GL_UNSIGNED_BYTE, Bytes::none());
    CHECK_ERROR(gl, GL_INVALID_OPERATION);
    gl.tex_image_2d(GL_TEXTURE_2D, 0, GL_R8UI, 1, 1, 0, GL_RED_INTEGER, GL_UNSIGNED_BYTE, Bytes::none());
    CHECK_NO_ERROR(gl);
    // Pixels with a row length, rows skipped and pixels skipped: the one
    // pixel taken is the third of the second row of rows four pixels long.
    std::uint8_t wide[32] = {};
    for (std::size_t i = 0; i < 32; ++i)
        wide[i] = static_cast<std::uint8_t>(i);
    gl.pixel_store(GL_UNPACK_ROW_LENGTH, 4);
    gl.pixel_store(GL_UNPACK_SKIP_ROWS, 1);
    gl.pixel_store(GL_UNPACK_SKIP_PIXELS, 2);
    std::shared_ptr<Texture> const packed = gl.create_texture();
    gl.bind_texture(GL_TEXTURE_2D, packed);
    gl.tex_image_2d(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, Bytes::of(wide, 32));
    gl.pixel_store(GL_UNPACK_ROW_LENGTH, 0);
    gl.pixel_store(GL_UNPACK_SKIP_ROWS, 0);
    gl.pixel_store(GL_UNPACK_SKIP_PIXELS, 0);
    gl.framebuffer_texture_2d(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, packed, 0);
    CHECK_EQ(pixel(gl, 0, 0), (Rgba { 24, 25, 26, 27 }));
    CHECK_NO_ERROR(gl);
}

void test_integer_and_float_buffers()
{
    std::unique_ptr<Context> context = make_context();
    if (!context)
        return;
    Context& gl = *context;
    // Unsigned integers: cleared with clearBufferuiv, read as integers.
    std::shared_ptr<Texture> const integers = texture_2d(gl, GL_RGBA8UI, 2, 2);
    std::shared_ptr<Framebuffer> const framebuffer = framebuffer_of(gl, integers);
    CHECK_EQ(gl.check_framebuffer_status(GL_FRAMEBUFFER), GLenum { GL_FRAMEBUFFER_COMPLETE });
    std::uint32_t const values[4] = { 5, 6, 7, 200 };
    gl.clear_buffer(GL_COLOR, 0, 2, values);
    CHECK_NO_ERROR(gl);
    std::uint32_t read[4] = {};
    gl.read_pixels(1, 1, 1, 1, GL_RGBA_INTEGER, GL_UNSIGNED_INT, reinterpret_cast<std::uint8_t*>(read), sizeof read);
    CHECK_NO_ERROR(gl);
    CHECK_EQ(read[0], 5u);
    CHECK_EQ(read[3], 200u);
    // Bytes are no way to read integers, floats no way to clear them.
    std::uint8_t bytes[4] = {};
    gl.read_pixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, bytes, 4);
    CHECK_ERROR(gl, GL_INVALID_OPERATION);
    gl.clear_buffer(GL_COLOR, 0, 0, values);
    CHECK_ERROR(gl, GL_INVALID_OPERATION);
    gl.clear(GL_COLOR_BUFFER_BIT);
    CHECK_ERROR(gl, GL_INVALID_OPERATION);
    CHECK_EQ(gl.get_parameter(GL_IMPLEMENTATION_COLOR_READ_TYPE).integer, std::int64_t { GL_UNSIGNED_INT });
    // Signed integers keep their sign.
    std::shared_ptr<Texture> const signeds = texture_2d(gl, GL_RGBA16I, 1, 1);
    gl.framebuffer_texture_2d(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, signeds, 0);
    std::int32_t const negative[4] = { -300, 2, -3, 32767 };
    std::uint32_t as_bits[4];
    std::memcpy(as_bits, negative, 16);
    gl.clear_buffer(GL_COLOR, 0, 1, as_bits);
    std::int32_t signed_read[4] = {};
    gl.read_pixels(0, 0, 1, 1, GL_RGBA_INTEGER, GL_INT, reinterpret_cast<std::uint8_t*>(signed_read), sizeof signed_read);
    CHECK_NO_ERROR(gl);
    CHECK_EQ(signed_read[0], -300);
    CHECK_EQ(signed_read[3], 32767);
    // Floats are drawn into only once the extension is on.
    std::shared_ptr<Texture> const floats = texture_2d(gl, GL_RGBA16F, 1, 1);
    gl.framebuffer_texture_2d(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, floats, 0);
    CHECK_EQ(gl.check_framebuffer_status(GL_FRAMEBUFFER), GLenum { GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT });
    if (gl.supports(Extension::ExtColorBufferFloat)) {
        gl.enable(Extension::ExtColorBufferFloat);
        CHECK_EQ(gl.check_framebuffer_status(GL_FRAMEBUFFER), GLenum { GL_FRAMEBUFFER_COMPLETE });
        std::uint32_t const real[4] = { bits_of(0.5f), bits_of(2.0f), bits_of(-1.25f), bits_of(1.0f) };
        gl.clear_buffer(GL_COLOR, 0, 0, real);
        float float_read[4] = {};
        gl.read_pixels(0, 0, 1, 1, GL_RGBA, GL_FLOAT, reinterpret_cast<std::uint8_t*>(float_read), sizeof float_read);
        CHECK_NO_ERROR(gl);
        CHECK_EQ(float_read[0], 0.5f);
        CHECK_EQ(float_read[1], 2.0f);
        CHECK_EQ(float_read[2], -1.25f);
    }
    // A texture of floats uploaded as floats and read back as its bytes
    // would be: RGB10_A2 keeps ten bits a color.
    std::shared_ptr<Texture> const ten = gl.create_texture();
    gl.bind_texture(GL_TEXTURE_2D, ten);
    std::uint32_t const packed = 1023u | (512u << 10) | (0u << 20) | (3u << 30);
    gl.tex_image_2d(GL_TEXTURE_2D, 0, GL_RGB10_A2, 1, 1, 0, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV,
        Bytes::of(reinterpret_cast<std::uint8_t const*>(&packed), 4));
    gl.framebuffer_texture_2d(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ten, 0);
    CHECK_NEAR(pixel(gl, 0, 0), (Rgba { 255, 128, 0, 255 }));
    std::uint32_t ten_read = 0;
    gl.read_pixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV, reinterpret_cast<std::uint8_t*>(&ten_read), 4);
    CHECK_EQ(ten_read, packed);
    CHECK_NO_ERROR(gl);
}

void test_draw_buffers_and_blits()
{
    std::unique_ptr<Context> context = make_context();
    if (!context)
        return;
    Context& gl = *context;
    char const* const fragment = "#version 300 es\nprecision mediump float;\nlayout(location = 0) out vec4 first;\nlayout(location = 1) out vec4 second;\n"
                                 "void main() { first = vec4(1.0, 0.0, 0.0, 1.0); second = vec4(0.0, 0.0, 1.0, 1.0); }\n";
    std::shared_ptr<Program> const p = program(gl, flat_vertex, fragment, { { "position", 0 } });
    CHECK(p->linked);
    if (!p->linked)
        return;
    gl.use_program(p);
    buffer_of(gl, GL_ARRAY_BUFFER, quad);
    gl.enable_vertex_attrib_array(0, true);
    gl.vertex_attrib_pointer(0, 2, GL_FLOAT, false, 0, 0, false);
    std::shared_ptr<Texture> const a = texture_2d(gl, GL_RGBA8, 4, 4);
    std::shared_ptr<Texture> const b = texture_2d(gl, GL_RGBA8, 4, 4);
    std::shared_ptr<Framebuffer> const framebuffer = framebuffer_of(gl, a);
    gl.framebuffer_texture_2d(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, b, 0);
    GLenum const both[2] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1 };
    gl.draw_buffers(both);
    gl.draw_arrays(GL_TRIANGLES, 0, 6, 1, false);
    CHECK_NO_ERROR(gl);
    CHECK_EQ(pixel(gl, 1, 1), (Rgba { 255, 0, 0, 255 }));
    gl.read_buffer(GL_COLOR_ATTACHMENT1);
    CHECK_EQ(pixel(gl, 1, 1), (Rgba { 0, 0, 255, 255 }));
    // With the first buffer off, only the second is drawn and cleared.
    GLenum const second_only[2] = { GL_NONE, GL_COLOR_ATTACHMENT1 };
    gl.draw_buffers(second_only);
    gl.clear_color(0, 1, 0, 1);
    gl.clear(GL_COLOR_BUFFER_BIT);
    CHECK_EQ(pixel(gl, 1, 1), (Rgba { 0, 255, 0, 255 }));
    gl.read_buffer(GL_COLOR_ATTACHMENT0);
    CHECK_EQ(pixel(gl, 1, 1), (Rgba { 255, 0, 0, 255 }));
    GLenum const wrong[2] = { GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT0 };
    gl.draw_buffers(wrong);
    CHECK_ERROR(gl, GL_INVALID_OPERATION);
    gl.draw_buffers(both);

    // A blit from one framebuffer to another, scaled and turned over: the
    // source's left half is green, its right half red; drawn mirrored into
    // a buffer twice as wide, the left half comes out red.
    gl.set_capability(GL_SCISSOR_TEST, true);
    gl.scissor(0, 0, 2, 4);
    GLenum const first_only[1] = { GL_COLOR_ATTACHMENT0 };
    gl.draw_buffers(first_only);
    gl.clear(GL_COLOR_BUFFER_BIT);
    gl.set_capability(GL_SCISSOR_TEST, false);
    CHECK_EQ(pixel(gl, 0, 0), (Rgba { 0, 255, 0, 255 }));
    CHECK_EQ(pixel(gl, 3, 0), (Rgba { 255, 0, 0, 255 }));
    std::shared_ptr<Texture> const big = texture_2d(gl, GL_RGBA8, 8, 4);
    std::shared_ptr<Framebuffer> const target = gl.create_framebuffer();
    gl.bind_framebuffer(GL_DRAW_FRAMEBUFFER, target);
    gl.framebuffer_texture_2d(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, big, 0);
    gl.blit_framebuffer(0, 0, 4, 4, 8, 0, 0, 4, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    CHECK_NO_ERROR(gl);
    gl.bind_framebuffer(GL_READ_FRAMEBUFFER, target);
    CHECK_EQ(pixel(gl, 0, 0), (Rgba { 255, 0, 0, 255 }));
    CHECK_EQ(pixel(gl, 3, 3), (Rgba { 255, 0, 0, 255 }));
    CHECK_EQ(pixel(gl, 4, 0), (Rgba { 0, 255, 0, 255 }));
    CHECK_EQ(pixel(gl, 7, 3), (Rgba { 0, 255, 0, 255 }));
    gl.blit_framebuffer(0, 0, 4, 4, 0, 0, 4, 4, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    CHECK_ERROR(gl, GL_INVALID_OPERATION);
    gl.bind_framebuffer(GL_READ_FRAMEBUFFER, framebuffer);
    gl.blit_framebuffer(0, 0, 4, 4, 0, 0, 4, 4, GL_DEPTH_BUFFER_BIT, GL_LINEAR);
    CHECK_ERROR(gl, GL_INVALID_OPERATION);

    // A multisampled renderbuffer, drawn into and resolved by a blit: the
    // pixel the triangle's edge crosses is partly covered.
    std::shared_ptr<Renderbuffer> const samples = gl.create_renderbuffer();
    gl.bind_renderbuffer(GL_RENDERBUFFER, samples);
    gl.renderbuffer_storage(GL_RENDERBUFFER, 4, GL_RGBA8, 8, 8, true);
    CHECK_NO_ERROR(gl);
    CHECK(gl.get_renderbuffer_parameter(GL_RENDERBUFFER, GL_RENDERBUFFER_SAMPLES).integer >= 4);
    std::shared_ptr<Framebuffer> const multisampled = gl.create_framebuffer();
    gl.bind_framebuffer(GL_FRAMEBUFFER, multisampled);
    gl.framebuffer_renderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, samples);
    CHECK_EQ(gl.check_framebuffer_status(GL_FRAMEBUFFER), GLenum { GL_FRAMEBUFFER_COMPLETE });
    std::uint8_t unread[4] = {};
    gl.read_pixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, unread, 4);
    CHECK_ERROR(gl, GL_INVALID_OPERATION);
    std::shared_ptr<Program> const flat = program(gl, flat_vertex, flat_fragment, { { "position", 0 } });
    gl.use_program(flat);
    uniform4f(gl, *flat, "color", 1, 1, 1, 1);
    gl.viewport(0, 0, 8, 8);
    gl.draw_arrays(GL_TRIANGLES, 0, 3, 1, false);
    std::shared_ptr<Texture> const resolved = texture_2d(gl, GL_RGBA8, 8, 8);
    std::shared_ptr<Framebuffer> const single = gl.create_framebuffer();
    gl.bind_framebuffer(GL_DRAW_FRAMEBUFFER, single);
    gl.framebuffer_texture_2d(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, resolved, 0);
    gl.blit_framebuffer(0, 0, 8, 8, 0, 0, 8, 8, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    CHECK_NO_ERROR(gl);
    gl.bind_framebuffer(GL_READ_FRAMEBUFFER, single);
    CHECK_EQ(pixel(gl, 1, 1), (Rgba { 255, 255, 255, 255 }));
    CHECK_EQ(pixel(gl, 6, 6), (Rgba { 0, 0, 0, 0 }));
    Rgba const edge = pixel(gl, 3, 4);
    CHECK(edge.r > 0 && edge.r < 255);
    CHECK_NO_ERROR(gl);
}

void test_buffers_and_arrays()
{
    std::unique_ptr<Context> context = make_context();
    if (!context)
        return;
    Context& gl = *context;
    // A uniform block, fed from a buffer's range.
    char const* const block_fragment = "#version 300 es\nprecision mediump float;\nuniform Colors { vec4 tint; vec4 other; };\nout vec4 result;\n"
                                       "void main() { result = tint + other; }\n";
    std::shared_ptr<Program> const p = program(gl, flat_vertex, block_fragment, { { "position", 0 } });
    CHECK(p->linked);
    if (!p->linked)
        return;
    gl.use_program(p);
    std::shared_ptr<VertexArray> const array = gl.create_vertex_array();
    gl.bind_vertex_array(array);
    buffer_of(gl, GL_ARRAY_BUFFER, quad);
    gl.enable_vertex_attrib_array(0, true);
    gl.vertex_attrib_pointer(0, 2, GL_FLOAT, false, 0, 0, false);
    CHECK_EQ(gl.get_uniform_block_index(*p, "Colors"), 0u);
    CHECK_EQ(gl.get_uniform_block_index(*p, "Nothing"), GLenum { GL_INVALID_INDEX });
    CHECK_EQ(gl.get_active_uniform_block_parameter(*p, 0, GL_UNIFORM_BLOCK_DATA_SIZE).integer, std::int64_t { 32 });
    gl.uniform_block_binding(*p, 0, 3);
    gl.draw_arrays(GL_TRIANGLES, 0, 6, 1, false);
    CHECK_ERROR(gl, GL_INVALID_OPERATION);
    // The block is at the buffer's second 256 bytes (an offset every device aligns to).
    std::vector<float> data(64 + 8, 0.0f);
    float const colors[8] = { 0.2f, 0.0f, 0.4f, 0.5f, 0.0f, 0.6f, 0.0f, 0.5f };
    std::memcpy(data.data() + 64, colors, sizeof colors);
    std::shared_ptr<Buffer> const uniforms = buffer_of(gl, GL_UNIFORM_BUFFER, data, GL_DYNAMIC_DRAW);
    gl.bind_buffer_range(GL_UNIFORM_BUFFER, 3, uniforms, 256, 32);
    CHECK_NO_ERROR(gl);
    gl.draw_arrays(GL_TRIANGLES, 0, 6, 1, false);
    CHECK_NO_ERROR(gl);
    CHECK_EQ(pixel(gl, 2, 2), (Rgba { 51, 153, 102, 255 }));
    gl.bind_buffer_range(GL_UNIFORM_BUFFER, 3, uniforms, 256, 16);
    gl.draw_arrays(GL_TRIANGLES, 0, 6, 1, false);
    CHECK_ERROR(gl, GL_INVALID_OPERATION);
    gl.bind_buffer_range(GL_UNIFORM_BUFFER, 3, uniforms, 256, 32);
    // Changed in place, the next draw sees the new bytes and the last one
    // keeps the old.
    float const more[4] = { 0.0f, 0.0f, 0.6f, 0.5f };
    gl.buffer_sub_data(GL_UNIFORM_BUFFER, 256 + 16, reinterpret_cast<std::uint8_t const*>(more), 16);
    gl.set_capability(GL_SCISSOR_TEST, true);
    gl.scissor(0, 0, 4, 8);
    gl.draw_arrays(GL_TRIANGLES, 0, 6, 1, false);
    gl.set_capability(GL_SCISSOR_TEST, false);
    CHECK_EQ(pixel(gl, 2, 2), (Rgba { 51, 0, 255, 255 }));
    CHECK_EQ(pixel(gl, 6, 2), (Rgba { 51, 153, 102, 255 }));

    // A vertex array keeps its own attributes: a second one starts empty.
    std::shared_ptr<VertexArray> const other = gl.create_vertex_array();
    gl.bind_vertex_array(other);
    CHECK(!gl.get_vertex_attrib(0, GL_VERTEX_ATTRIB_ARRAY_ENABLED).boolean);
    gl.bind_vertex_array(array);
    CHECK(gl.get_vertex_attrib(0, GL_VERTEX_ATTRIB_ARRAY_ENABLED).boolean);
    CHECK(gl.get_parameter(GL_VERTEX_ARRAY_BINDING).object == array);

    // Copied between buffers and read back.
    std::shared_ptr<Buffer> const from = buffer_of(gl, GL_COPY_READ_BUFFER, std::vector<std::uint8_t> { 1, 2, 3, 4, 5, 6, 7, 8 });
    std::shared_ptr<Buffer> const to = buffer_of(gl, GL_COPY_WRITE_BUFFER, std::vector<std::uint8_t>(8, 0));
    gl.copy_buffer_sub_data(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 2, 4, 3);
    std::uint8_t out[8] = {};
    gl.get_buffer_sub_data(GL_COPY_WRITE_BUFFER, 0, out, 8);
    CHECK_NO_ERROR(gl);
    CHECK_EQ(int { out[3] }, 0);
    CHECK_EQ(int { out[4] }, 3);
    CHECK_EQ(int { out[6] }, 5);
    CHECK_EQ(int { out[7] }, 0);
    gl.copy_buffer_sub_data(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 6, 0, 3);
    CHECK_ERROR(gl, GL_INVALID_VALUE);
    gl.bind_buffer(GL_COPY_WRITE_BUFFER, from);
    gl.copy_buffer_sub_data(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 2, 4);
    CHECK_ERROR(gl, GL_INVALID_VALUE);

    // Pixels read into a buffer, and a texture made from a buffer's bytes.
    gl.clear_color(0.2f, 0.4f, 0.6f, 1);
    gl.clear(GL_COLOR_BUFFER_BIT);
    std::shared_ptr<Buffer> const pixels = gl.create_buffer();
    gl.bind_buffer(GL_PIXEL_PACK_BUFFER, pixels);
    gl.buffer_data(GL_PIXEL_PACK_BUFFER, 16, nullptr, GL_STREAM_READ);
    gl.read_pixels_to_buffer(0, 0, 2, 1, GL_RGBA, GL_UNSIGNED_BYTE, 4);
    CHECK_NO_ERROR(gl);
    std::uint8_t packed[16] = {};
    gl.get_buffer_sub_data(GL_PIXEL_PACK_BUFFER, 0, packed, 16);
    CHECK_EQ(int { packed[0] }, 0);
    CHECK_EQ(int { packed[4] }, 51);
    CHECK_EQ(int { packed[10] }, 153);
    CHECK_EQ(int { packed[12] }, 0);
    gl.read_pixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, packed, 16);
    CHECK_ERROR(gl, GL_INVALID_OPERATION);
    gl.read_pixels_to_buffer(0, 0, 4, 1, GL_RGBA, GL_UNSIGNED_BYTE, 4);
    CHECK_ERROR(gl, GL_INVALID_OPERATION);
    gl.bind_buffer(GL_PIXEL_PACK_BUFFER, nullptr);
    gl.bind_buffer(GL_PIXEL_UNPACK_BUFFER, pixels);
    std::shared_ptr<Texture> const texture = gl.create_texture();
    gl.bind_texture(GL_TEXTURE_2D, texture);
    gl.tex_image_from_buffer(false, false, GL_TEXTURE_2D, 0, GL_RGBA8, 0, 0, 0, 2, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, 4);
    CHECK_NO_ERROR(gl);
    gl.tex_image_2d(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, Bytes::of(packed, 4));
    CHECK_ERROR(gl, GL_INVALID_OPERATION);
    gl.tex_image_from_buffer(false, false, GL_TEXTURE_2D, 0, GL_RGBA8, 0, 0, 0, 4, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, 4);
    CHECK_ERROR(gl, GL_INVALID_OPERATION);
    gl.bind_buffer(GL_PIXEL_UNPACK_BUFFER, nullptr);
    std::shared_ptr<Framebuffer> const framebuffer = framebuffer_of(gl, texture);
    CHECK_EQ(pixel(gl, 1, 0), (Rgba { 51, 102, 153, 255 }));
    CHECK_NO_ERROR(gl);
}

void test_instances_and_feedback()
{
    std::unique_ptr<Context> context = make_context();
    if (!context)
        return;
    Context& gl = *context;
    // Two instances of a quad a quarter of the buffer wide, each moved by
    // its own offset and colored by its own integer.
    char const* const vertex = "#version 300 es\nin vec2 position;\nin vec2 offset;\nin ivec4 tint;\nflat out ivec4 shade;\nout vec2 moved;\n"
                               "void main() { shade = tint; moved = position * 0.5 + offset; gl_Position = vec4(moved, 0.0, 1.0); }\n";
    char const* const fragment = "#version 300 es\nprecision mediump float;\nflat in ivec4 shade;\nin vec2 moved;\nout vec4 result;\n"
                                 "void main() { result = vec4(shade) / 255.0; }\n";
    std::shared_ptr<Program> const p = program(gl, vertex, fragment, { { "position", 0 }, { "offset", 1 }, { "tint", 2 } }, { "moved" });
    CHECK(p->linked);
    if (!p->linked)
        return;
    gl.use_program(p);
    buffer_of(gl, GL_ARRAY_BUFFER, quad);
    gl.enable_vertex_attrib_array(0, true);
    gl.vertex_attrib_pointer(0, 2, GL_FLOAT, false, 0, 0, false);
    buffer_of(gl, GL_ARRAY_BUFFER, std::vector<float> { -0.5f, -0.5f, 0.5f, 0.5f });
    gl.enable_vertex_attrib_array(1, true);
    gl.vertex_attrib_pointer(1, 2, GL_FLOAT, false, 0, 0, false);
    gl.vertex_attrib_divisor(1, 1);
    buffer_of(gl, GL_ARRAY_BUFFER, std::vector<std::uint8_t> { 255, 0, 0, 255, 0, 0, 255, 255 });
    gl.enable_vertex_attrib_array(2, true);
    gl.vertex_attrib_pointer(2, 4, GL_UNSIGNED_BYTE, false, 0, 0, true);
    CHECK_NO_ERROR(gl);
    gl.vertex_attrib_divisor(2, 1);
    gl.draw_arrays(GL_TRIANGLES, 0, 6, 2, true);
    // An unsigned attribute for a signed input is refused.
    CHECK_ERROR(gl, GL_INVALID_OPERATION);
    gl.vertex_attrib_pointer(2, 4, GL_BYTE, false, 0, 0, true);
    buffer_of(gl, GL_ARRAY_BUFFER, std::vector<std::int8_t> { 127, 0, 0, 127, 0, 0, 127, 127 });
    gl.vertex_attrib_pointer(2, 4, GL_BYTE, false, 0, 0, true);
    gl.draw_arrays(GL_TRIANGLES, 0, 6, 2, true);
    CHECK_NO_ERROR(gl);
    // The first is the lower left quarter, the second the upper right; 127
    // of 255 is 0.498.
    CHECK_NEAR(pixel(gl, 1, 1), (Rgba { 127, 0, 0, 127 }));
    CHECK_NEAR(pixel(gl, 6, 6), (Rgba { 0, 0, 127, 127 }));
    CHECK_EQ(pixel(gl, 6, 1), (Rgba { 0, 0, 0, 0 }));
    // Three instances read past the two the buffers hold.
    gl.draw_arrays(GL_TRIANGLES, 0, 6, 3, true);
    CHECK_ERROR(gl, GL_INVALID_OPERATION);

    // Transform feedback: the first triangle's moved positions, recorded.
    if (g_gpu->features().transform_feedback) {
        std::shared_ptr<Buffer> const record = gl.create_buffer();
        gl.bind_buffer(GL_TRANSFORM_FEEDBACK_BUFFER, record);
        gl.buffer_data(GL_TRANSFORM_FEEDBACK_BUFFER, 6 * 4, nullptr, GL_STATIC_READ);
        gl.bind_buffer_base(GL_TRANSFORM_FEEDBACK_BUFFER, 0, record);
        CHECK_NO_ERROR(gl);
        gl.begin_transform_feedback(GL_TRIANGLES);
        gl.draw_arrays(GL_POINTS, 0, 3, 1, false);
        CHECK_ERROR(gl, GL_INVALID_OPERATION);
        gl.draw_arrays(GL_TRIANGLES, 0, 6, 1, false);
        CHECK_ERROR(gl, GL_INVALID_OPERATION);
        gl.set_capability(GL_RASTERIZER_DISCARD, true);
        gl.draw_arrays(GL_TRIANGLES, 0, 3, 1, false);
        gl.set_capability(GL_RASTERIZER_DISCARD, false);
        gl.end_transform_feedback();
        CHECK_NO_ERROR(gl);
        gl.bind_buffer_base(GL_TRANSFORM_FEEDBACK_BUFFER, 0, nullptr);
        gl.bind_buffer(GL_ARRAY_BUFFER, record);
        float recorded[6] = {};
        gl.get_buffer_sub_data(GL_ARRAY_BUFFER, 0, reinterpret_cast<std::uint8_t*>(recorded), sizeof recorded);
        CHECK_NO_ERROR(gl);
        // position * 0.5 + the first instance's offset.
        CHECK_EQ(recorded[0], -1.0f);
        CHECK_EQ(recorded[1], -1.0f);
        CHECK_EQ(recorded[2], 0.0f);
        CHECK_EQ(recorded[3], -1.0f);
        CHECK_EQ(recorded[4], -1.0f);
        CHECK_EQ(recorded[5], 0.0f);
    } else {
        std::cout << "  this device records no transform feedback: that part is not run\n";
    }
}

void test_samplers_queries_and_strips()
{
    std::unique_ptr<Context> context = make_context();
    if (!context)
        return;
    Context& gl = *context;
    char const* const vertex = "#version 300 es\nin vec2 position;\nout vec2 at;\nvoid main() { at = position * 0.5 + 0.5; gl_Position = vec4(position, 0.0, 1.0); }\n";
    char const* const fragment = "#version 300 es\nprecision mediump float;\nin vec2 at;\nuniform sampler2D picture;\nout vec4 result;\n"
                                 "void main() { result = texture(picture, at); }\n";
    std::shared_ptr<Program> const p = program(gl, vertex, fragment, { { "position", 0 } });
    CHECK(p->linked);
    if (!p->linked)
        return;
    gl.use_program(p);
    buffer_of(gl, GL_ARRAY_BUFFER, std::vector<float> { -1, -1, 1, -1, -1, 1, 1, 1 });
    gl.enable_vertex_attrib_array(0, true);
    gl.vertex_attrib_pointer(0, 2, GL_FLOAT, false, 0, 0, false);
    // Two levels: the first red, the second blue. With the base level at
    // 1 the texture is its second level alone.
    std::shared_ptr<Texture> const texture = gl.create_texture();
    gl.bind_texture(GL_TEXTURE_2D, texture);
    std::uint8_t const red[16] = { 255, 0, 0, 255, 255, 0, 0, 255, 255, 0, 0, 255, 255, 0, 0, 255 };
    std::uint8_t const blue[4] = { 0, 0, 255, 255 };
    gl.tex_image_2d(GL_TEXTURE_2D, 0, GL_RGBA8, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, Bytes::of(red, 16));
    gl.tex_image_2d(GL_TEXTURE_2D, 1, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, Bytes::of(blue, 4));
    // A strip of the four corners, with an index that restarts it in the
    // middle of the list: the two triangles on either side are both drawn.
    buffer_of(gl, GL_ELEMENT_ARRAY_BUFFER, std::vector<std::uint16_t> { 0, 1, 2, 0xffff, 2, 1, 3 });
    gl.draw_elements(GL_TRIANGLE_STRIP, 7, GL_UNSIGNED_SHORT, 0, 1, false);
    CHECK_NO_ERROR(gl);
    CHECK_EQ(pixel(gl, 1, 1), (Rgba { 255, 0, 0, 255 }));
    CHECK_EQ(pixel(gl, 6, 6), (Rgba { 255, 0, 0, 255 }));
    gl.tex_parameter(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 1, false);
    gl.draw_elements(GL_TRIANGLE_STRIP, 7, GL_UNSIGNED_SHORT, 0, 1, false);
    CHECK_EQ(pixel(gl, 1, 1), (Rgba { 0, 0, 255, 255 }));
    gl.tex_parameter(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0, false);
    // A sampler object's filter stands in front of the texture's own: one
    // that asks for mipmaps of a texture kept to one level reads black.
    gl.tex_parameter(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0, false);
    gl.tex_parameter(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST, false);
    std::shared_ptr<Sampler> const sampler = gl.create_sampler();
    gl.sampler_parameter(*sampler, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR, false);
    gl.sampler_parameter(*sampler, GL_TEXTURE_MAG_FILTER, 0x1234, false);
    CHECK_ERROR(gl, GL_INVALID_ENUM);
    gl.tex_image_2d(GL_TEXTURE_2D, 1, GL_RGBA8, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, Bytes::none());
    gl.tex_parameter(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 1, false);
    gl.bind_sampler(0, sampler);
    gl.draw_elements(GL_TRIANGLE_STRIP, 7, GL_UNSIGNED_SHORT, 0, 1, false);
    CHECK_EQ(pixel(gl, 1, 1), (Rgba { 0, 0, 0, 255 }));
    gl.bind_sampler(0, nullptr);
    gl.draw_elements(GL_TRIANGLE_STRIP, 7, GL_UNSIGNED_SHORT, 0, 1, false);
    CHECK_EQ(pixel(gl, 1, 1), (Rgba { 255, 0, 0, 255 }));
    uniform1i(gl, *p, "picture", 0);
    CHECK_NO_ERROR(gl);

    // A query says whether anything was drawn, from the next turn on.
    std::shared_ptr<Query> const query = gl.create_query();
    gl.begin_query(GL_ANY_SAMPLES_PASSED, query);
    gl.draw_elements(GL_TRIANGLE_STRIP, 3, GL_UNSIGNED_SHORT, 0, 1, false);
    gl.end_query(GL_ANY_SAMPLES_PASSED);
    CHECK(!gl.get_query_parameter(*query, GL_QUERY_RESULT_AVAILABLE).boolean);
    gl.get_query_parameter(*query, GL_QUERY_RESULT);
    CHECK_ERROR(gl, GL_INVALID_OPERATION);
    gl.new_turn();
    CHECK(gl.get_query_parameter(*query, GL_QUERY_RESULT_AVAILABLE).boolean);
    CHECK_EQ(gl.get_query_parameter(*query, GL_QUERY_RESULT).integer, std::int64_t { 1 });
    gl.set_capability(GL_SCISSOR_TEST, true);
    gl.scissor(0, 0, 0, 0);
    gl.begin_query(GL_ANY_SAMPLES_PASSED, query);
    gl.draw_elements(GL_TRIANGLE_STRIP, 3, GL_UNSIGNED_SHORT, 0, 1, false);
    gl.end_query(GL_ANY_SAMPLES_PASSED);
    gl.set_capability(GL_SCISSOR_TEST, false);
    gl.new_turn();
    CHECK_EQ(gl.get_query_parameter(*query, GL_QUERY_RESULT).integer, std::int64_t { 0 });
    gl.end_query(GL_ANY_SAMPLES_PASSED);
    CHECK_ERROR(gl, GL_INVALID_OPERATION);
    // A sync is signaled once the turn it was made in is over.
    std::shared_ptr<Sync> const sync = gl.fence_sync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    CHECK_EQ(gl.get_sync_parameter(*sync, GL_SYNC_STATUS).integer, std::int64_t { GL_UNSIGNALED });
    CHECK_EQ(gl.client_wait_sync(*sync, 0, 0), GLenum { GL_TIMEOUT_EXPIRED });
    gl.new_turn();
    CHECK_EQ(gl.client_wait_sync(*sync, 0, 0), GLenum { GL_CONDITION_SATISFIED });
    CHECK_EQ(gl.client_wait_sync(*sync, 0, 0), GLenum { GL_ALREADY_SIGNALED });
    CHECK_NO_ERROR(gl);

    // A depth texture compared by a shadow sampler: the stored depth is
    // 0.5; a reference under it passes LEQUAL, one over it does not.
    char const* const shadow_fragment = "#version 300 es\nprecision mediump float;\nuniform mediump sampler2DShadow depths;\nuniform float reference;\n"
                                        "out vec4 result;\nvoid main() { float lit = texture(depths, vec3(0.5, 0.5, reference)); result = vec4(lit, lit, lit, 1.0); }\n";
    std::shared_ptr<Program> const shadow = program(gl, vertex, shadow_fragment, { { "position", 0 } });
    CHECK(shadow->linked);
    if (!shadow->linked)
        return;
    std::shared_ptr<Texture> const depths = gl.create_texture();
    gl.bind_texture(GL_TEXTURE_2D, depths);
    std::uint32_t const half = 0x80000000u;
    gl.tex_image_2d(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, 1, 1, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT,
        Bytes::of(reinterpret_cast<std::uint8_t const*>(&half), 4));
    CHECK_NO_ERROR(gl);
    gl.tex_parameter(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST, false);
    gl.tex_parameter(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST, false);
    gl.tex_parameter(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE, false);
    gl.use_program(shadow);
    std::uint32_t const near_value[1] = { bits_of(0.25f) };
    gl.uniform(shadow.get(), shadow->link_serial, gl.get_uniform_location(*shadow, "reference"), 0, 1, near_value);
    gl.draw_elements(GL_TRIANGLE_STRIP, 7, GL_UNSIGNED_SHORT, 0, 1, false);
    CHECK_NO_ERROR(gl);
    CHECK_EQ(pixel(gl, 2, 2), (Rgba { 255, 255, 255, 255 }));
    std::uint32_t const far_value[1] = { bits_of(0.75f) };
    gl.uniform(shadow.get(), shadow->link_serial, gl.get_uniform_location(*shadow, "reference"), 0, 1, far_value);
    gl.draw_elements(GL_TRIANGLE_STRIP, 7, GL_UNSIGNED_SHORT, 0, 1, false);
    CHECK_EQ(pixel(gl, 2, 2), (Rgba { 0, 0, 0, 255 }));
    CHECK_NO_ERROR(gl);
}

}

int main()
{
    std::string error;
    g_gpu = Gpu::shared(error);
    if (!g_gpu) {
        char const* const required = std::getenv("SASHFOLD_REQUIRE_GPU");
        if (required && std::string(required) == "1") {
            std::cerr << "FAILED webgl2: no Vulkan device (" << error << ")\n";
            return 1;
        }
        std::cout << "SKIP webgl2: no Vulkan device (" << error << ")\n";
        return 0;
    }
    std::cout << "  on " << g_gpu->name() << "\n";
    test_textures();
    test_integer_and_float_buffers();
    test_draw_buffers_and_blits();
    test_buffers_and_arrays();
    test_instances_and_feedback();
    test_samplers_queries_and_strips();
    g_gpu.reset();
    return test::report("webgl2");
}
