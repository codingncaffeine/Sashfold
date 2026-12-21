#include "Test.h"

#include "gpu/gl/Context.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

// The GL state of a WebGL 1 context, driven as the bindings drive it and
// with no script: pictures drawn through Vulkan are read back and held to
// values worked out by hand, and calls a page must not get away with are
// held to the error the specification names.
//
// It runs on whatever Vulkan device the machine has, a CPU implementation
// included; with none it says so and is not run, unless
// SASHFOLD_REQUIRE_GPU=1 makes that a failure (CI installs one).

using namespace sashfold;
using namespace sashfold::gpu;
using namespace sashfold::gpu::gl;

namespace {

std::shared_ptr<Gpu> g_gpu;

std::unique_ptr<Context> make_context(int version, ContextAttributes const& attributes = {}, int width = 16, int height = 16)
{
    std::string error;
    std::unique_ptr<Context> context = Context::create(g_gpu, version, attributes, width, height, error);
    if (!context)
        std::cerr << "no context: " << error << "\n";
    return context;
}

ContextAttributes plain()
{
    ContextAttributes attributes;
    attributes.antialias = false;
    return attributes;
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

std::shared_ptr<Shader> shader(Context& gl, GLenum type, std::string const& source)
{
    std::shared_ptr<Shader> made = gl.create_shader(type);
    gl.shader_source(*made, source);
    gl.compile_shader(*made);
    if (!made->compiled)
        std::cerr << "a shader did not compile: " << made->log << "\n";
    return made;
}

std::shared_ptr<Program> program(Context& gl, std::string const& vertex, std::string const& fragment,
    std::vector<std::pair<std::string, int>> const& locations = {})
{
    std::shared_ptr<Program> made = gl.create_program();
    gl.attach_shader(*made, shader(gl, GL_VERTEX_SHADER, vertex));
    gl.attach_shader(*made, shader(gl, GL_FRAGMENT_SHADER, fragment));
    for (auto const& [name, location] : locations)
        gl.bind_attrib_location(*made, static_cast<std::uint32_t>(location), name);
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

std::shared_ptr<Buffer> array_buffer(Context& gl, std::vector<float> const& values)
{
    std::shared_ptr<Buffer> buffer = gl.create_buffer();
    gl.bind_buffer(GL_ARRAY_BUFFER, buffer);
    gl.buffer_data(GL_ARRAY_BUFFER, static_cast<std::int64_t>(values.size() * 4), reinterpret_cast<std::uint8_t const*>(values.data()),
        GL_STATIC_DRAW);
    return buffer;
}

char const* const flat_vertex = "attribute vec4 position;\nvoid main() { gl_Position = position; }\n";
char const* const flat_fragment = "precision mediump float;\nuniform vec4 color;\nvoid main() { gl_FragColor = color; }\n";

// Two triangles over the whole of clip space, at depth `z`.
std::vector<float> quad(float z = 0)
{
    return { -1, -1, z, 1, -1, z, -1, 1, z, -1, 1, z, 1, -1, z, 1, 1, z };
}

// A program that fills with a uniform color, in use, with a quad bound to
// its position.
std::shared_ptr<Program> flat_setup(Context& gl, float z = 0)
{
    std::shared_ptr<Program> p = program(gl, flat_vertex, flat_fragment, { { "position", 0 } });
    gl.use_program(p);
    array_buffer(gl, quad(z));
    gl.enable_vertex_attrib_array(0, true);
    gl.vertex_attrib_pointer(0, 3, GL_FLOAT, false, 0, 0, false);
    return p;
}

void test_clear_and_read()
{
    std::unique_ptr<Context> context = make_context(1, plain());
    CHECK(context != nullptr);
    if (!context)
        return;
    Context& gl = *context;
    CHECK_EQ(gl.drawing_buffer_width(), 16);
    CHECK_EQ(gl.drawing_buffer_height(), 16);
    // A new drawing buffer is transparent black.
    CHECK_EQ(pixel(gl, 0, 0), (Rgba { 0, 0, 0, 0 }));
    CHECK_EQ(pixel(gl, 15, 15), (Rgba { 0, 0, 0, 0 }));
    // 0.5 is 127.5 of 255: either neighbor is right.
    gl.clear_color(1, 0.5f, 0.25f, 1);
    gl.clear(GL_COLOR_BUFFER_BIT);
    CHECK_NEAR(pixel(gl, 3, 7), (Rgba { 255, 128, 64, 255 }));
    // The scissor keeps a clear to its box: x 4 to 11, y 2 to 5.
    gl.set_capability(GL_SCISSOR_TEST, true);
    gl.scissor(4, 2, 8, 4);
    gl.clear_color(0, 1, 0, 1);
    gl.clear(GL_COLOR_BUFFER_BIT);
    CHECK_EQ(pixel(gl, 4, 2), (Rgba { 0, 255, 0, 255 }));
    CHECK_EQ(pixel(gl, 11, 5), (Rgba { 0, 255, 0, 255 }));
    CHECK_NEAR(pixel(gl, 3, 2), (Rgba { 255, 128, 64, 255 }));
    CHECK_NEAR(pixel(gl, 12, 5), (Rgba { 255, 128, 64, 255 }));
    CHECK_NEAR(pixel(gl, 4, 1), (Rgba { 255, 128, 64, 255 }));
    CHECK_NEAR(pixel(gl, 4, 6), (Rgba { 255, 128, 64, 255 }));
    gl.set_capability(GL_SCISSOR_TEST, false);
    // The color mask holds channels back: white over the green box and
    // the orange around it, with green masked off.
    gl.color_mask(true, false, true, true);
    gl.clear_color(1, 1, 1, 1);
    gl.clear(GL_COLOR_BUFFER_BIT);
    CHECK_EQ(pixel(gl, 5, 3), (Rgba { 255, 255, 255, 255 }));
    CHECK_NEAR(pixel(gl, 0, 0), (Rgba { 255, 128, 255, 255 }));
    gl.color_mask(true, true, true, true);
    CHECK_NO_ERROR(gl);
    // Reading outside the buffer leaves the page's bytes as they were.
    std::uint8_t out[4 * 4] = {};
    std::memset(out, 7, sizeof out);
    gl.read_pixels(15, 0, 2, 2, GL_RGBA, GL_UNSIGNED_BYTE, out, sizeof out);
    CHECK_EQ(int { out[0] }, 255);
    CHECK_EQ(int { out[4] }, 7);
    CHECK_EQ(int { out[7] }, 7);
    CHECK_NO_ERROR(gl);
    // An array too small for the rectangle is refused, and nothing written.
    std::memset(out, 7, sizeof out);
    gl.read_pixels(0, 0, 4, 4, GL_RGBA, GL_UNSIGNED_BYTE, out, sizeof out);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_OPERATION });
    CHECK_EQ(int { out[0] }, 7);
    gl.read_pixels(0, 0, 1, 1, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, out, sizeof out);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_OPERATION });
    gl.read_pixels(0, 0, -1, 1, GL_RGBA, GL_UNSIGNED_BYTE, out, sizeof out);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_VALUE });
    CHECK_NO_ERROR(gl);
}

void test_errors_and_state()
{
    std::unique_ptr<Context> context = make_context(1, plain());
    if (!context)
        return;
    Context& gl = *context;
    gl.set_capability(0x1234, true);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_ENUM });
    CHECK_NO_ERROR(gl);
    gl.clear(0x10000);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_VALUE });
    // Each kind of error is held once, in the order they came.
    gl.clear(0x10000);
    gl.set_capability(0x1234, true);
    gl.clear(0x10000);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_VALUE });
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_ENUM });
    CHECK_NO_ERROR(gl);
    gl.viewport(0, 0, -1, 4);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_VALUE });
    gl.depth_range(0.75f, 0.25f);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_OPERATION });
    gl.blend_func_separate(GL_CONSTANT_COLOR, GL_CONSTANT_ALPHA, GL_ONE, GL_ZERO);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_OPERATION });
    gl.blend_func_separate(GL_ONE, GL_SRC_ALPHA_SATURATE, GL_ONE, GL_ZERO);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_ENUM });
    gl.blend_equation_separate(GL_MIN, GL_FUNC_ADD);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_ENUM });
    gl.pixel_store(GL_UNPACK_ALIGNMENT, 3);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_VALUE });
    gl.line_width(0);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_VALUE });
    gl.active_texture(GL_TEXTURE0 + 32);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_ENUM });
    // What was set is what is read.
    gl.blend_func_separate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ZERO);
    CHECK_EQ(gl.get_parameter(GL_BLEND_SRC_RGB).integer, std::int64_t { GL_SRC_ALPHA });
    CHECK_EQ(gl.get_parameter(GL_BLEND_DST_ALPHA).integer, std::int64_t { GL_ZERO });
    gl.stencil_func_separate(GL_BACK, GL_EQUAL, 5, 0x0f);
    CHECK_EQ(gl.get_parameter(GL_STENCIL_BACK_REF).integer, std::int64_t { 5 });
    CHECK_EQ(gl.get_parameter(GL_STENCIL_REF).integer, std::int64_t { 0 });
    gl.viewport(1, 2, 3, 4);
    Param const viewport = gl.get_parameter(GL_VIEWPORT);
    CHECK_EQ(viewport.numbers.size(), std::size_t { 4 });
    CHECK_EQ(viewport.numbers[3], 4.0);
    CHECK_EQ(gl.get_parameter(GL_MAX_VERTEX_ATTRIBS).integer, std::int64_t { 16 });
    CHECK(gl.get_parameter(GL_MAX_TEXTURE_SIZE).integer >= 2048);
    CHECK_EQ(gl.get_parameter(GL_RED_BITS).integer, std::int64_t { 8 });
    CHECK_EQ(gl.get_parameter(GL_ALPHA_BITS).integer, std::int64_t { 8 });
    CHECK_EQ(gl.get_parameter(GL_DEPTH_BITS).integer, std::int64_t { 24 });
    CHECK_EQ(gl.get_parameter(GL_STENCIL_BITS).integer, std::int64_t { 0 });
    CHECK_EQ(gl.get_parameter(GL_VERSION).text.substr(0, 9), std::string("WebGL 1.0"));
    CHECK_NO_ERROR(gl);
    // WebGL 2's names are not WebGL 1's.
    gl.get_parameter(GL_MAX_3D_TEXTURE_SIZE);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_ENUM });
    // An object of another context is refused.
    std::unique_ptr<Context> other = make_context(1, plain());
    if (other) {
        std::shared_ptr<Buffer> const theirs = other->create_buffer();
        gl.bind_buffer(GL_ARRAY_BUFFER, theirs);
        CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_OPERATION });
        CHECK(gl.bound_buffer(GL_ARRAY_BUFFER) == nullptr);
    }
}

void test_buffers()
{
    std::unique_ptr<Context> context = make_context(1, plain());
    if (!context)
        return;
    Context& gl = *context;
    gl.buffer_data(GL_ARRAY_BUFFER, 16, nullptr, GL_STATIC_DRAW);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_OPERATION });
    std::shared_ptr<Buffer> const buffer = gl.create_buffer();
    gl.bind_buffer(GL_ARRAY_BUFFER, buffer);
    gl.buffer_data(GL_ARRAY_BUFFER, 16, nullptr, 0x1234);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_ENUM });
    gl.buffer_data(GL_ARRAY_BUFFER, -1, nullptr, GL_STATIC_DRAW);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_VALUE });
    gl.buffer_data(GL_ARRAY_BUFFER, 16, nullptr, GL_STATIC_DRAW);
    CHECK_EQ(gl.get_buffer_parameter(GL_ARRAY_BUFFER, GL_BUFFER_SIZE).integer, std::int64_t { 16 });
    // A buffer made without data is zeros.
    CHECK(std::all_of(buffer->data.begin(), buffer->data.end(), [](std::uint8_t byte) { return byte == 0; }));
    std::uint8_t const bytes[4] = { 1, 2, 3, 4 };
    gl.buffer_sub_data(GL_ARRAY_BUFFER, 13, bytes, 4);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_VALUE });
    gl.buffer_sub_data(GL_ARRAY_BUFFER, 12, bytes, 4);
    CHECK_NO_ERROR(gl);
    CHECK_EQ(int { buffer->data[15] }, 4);
    // A buffer of indices is never anything else.
    gl.bind_buffer(GL_ELEMENT_ARRAY_BUFFER, buffer);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_OPERATION });
    gl.delete_buffer(buffer);
    CHECK(gl.bound_buffer(GL_ARRAY_BUFFER) == nullptr);
    gl.bind_buffer(GL_ARRAY_BUFFER, buffer);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_OPERATION });
}

void test_textures_and_framebuffers()
{
    std::unique_ptr<Context> context = make_context(1, plain());
    if (!context)
        return;
    Context& gl = *context;
    std::shared_ptr<Texture> const texture = gl.create_texture();
    gl.bind_texture(GL_TEXTURE_2D, texture);
    gl.bind_texture(GL_TEXTURE_CUBE_MAP, texture);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_OPERATION });
    // Two by two, the first row first: red, green; blue, half white.
    std::uint8_t const texels[16] = { 255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 128 };
    gl.tex_image_2d(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, Bytes::of(texels, 16));
    CHECK_NO_ERROR(gl);
    std::shared_ptr<Framebuffer> const framebuffer = gl.create_framebuffer();
    gl.bind_framebuffer(GL_FRAMEBUFFER, framebuffer);
    CHECK_EQ(gl.check_framebuffer_status(GL_FRAMEBUFFER), GLenum { GL_FRAMEBUFFER_INCOMPLETE_MISSING_ATTACHMENT });
    gl.clear(GL_COLOR_BUFFER_BIT);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_FRAMEBUFFER_OPERATION });
    gl.framebuffer_texture_2d(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    CHECK_EQ(gl.check_framebuffer_status(GL_FRAMEBUFFER), GLenum { GL_FRAMEBUFFER_COMPLETE });
    CHECK_EQ(pixel(gl, 0, 0), (Rgba { 255, 0, 0, 255 }));
    CHECK_EQ(pixel(gl, 1, 0), (Rgba { 0, 255, 0, 255 }));
    CHECK_EQ(pixel(gl, 0, 1), (Rgba { 0, 0, 255, 255 }));
    CHECK_EQ(pixel(gl, 1, 1), (Rgba { 255, 255, 255, 128 }));
    // Flipped, the rows change places; multiplied by alpha, the half white
    // becomes 255 * 128 / 255 = 128.
    gl.pixel_store(GL_UNPACK_FLIP_Y_WEBGL, 1);
    gl.pixel_store(GL_UNPACK_PREMULTIPLY_ALPHA_WEBGL, 1);
    gl.tex_image_2d(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, Bytes::of(texels, 16));
    CHECK_EQ(pixel(gl, 0, 0), (Rgba { 0, 0, 255, 255 }));
    CHECK_EQ(pixel(gl, 1, 0), (Rgba { 128, 128, 128, 128 }));
    CHECK_EQ(pixel(gl, 0, 1), (Rgba { 255, 0, 0, 255 }));
    gl.pixel_store(GL_UNPACK_FLIP_Y_WEBGL, 0);
    gl.pixel_store(GL_UNPACK_PREMULTIPLY_ALPHA_WEBGL, 0);
    // A part written over: the top right texel alone.
    std::uint8_t const one[4] = { 10, 20, 30, 40 };
    gl.tex_sub_image_2d(GL_TEXTURE_2D, 0, 1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, Bytes::of(one, 4));
    CHECK_EQ(pixel(gl, 1, 1), (Rgba { 10, 20, 30, 40 }));
    CHECK_EQ(pixel(gl, 0, 1), (Rgba { 255, 0, 0, 255 }));
    gl.tex_sub_image_2d(GL_TEXTURE_2D, 0, 2, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, Bytes::of(one, 4));
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_VALUE });
    gl.tex_sub_image_2d(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RGB, GL_UNSIGNED_BYTE, Bytes::of(one, 4));
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_OPERATION });
    // Three bytes a pixel with an alignment of four: the second row starts
    // at byte 8. A format without alpha reads back with an alpha of one.
    std::uint8_t const rgb[16] = { 1, 2, 3, 4, 5, 6, 0, 0, 7, 8, 9, 10, 11, 12, 0, 0 };
    gl.tex_image_2d(GL_TEXTURE_2D, 0, GL_RGB, 2, 2, 0, GL_RGB, GL_UNSIGNED_BYTE, Bytes::of(rgb, 14));
    CHECK_NO_ERROR(gl);
    CHECK_EQ(pixel(gl, 1, 0), (Rgba { 4, 5, 6, 255 }));
    CHECK_EQ(pixel(gl, 0, 1), (Rgba { 7, 8, 9, 255 }));
    gl.tex_image_2d(GL_TEXTURE_2D, 0, GL_RGB, 2, 2, 0, GL_RGB, GL_UNSIGNED_BYTE, Bytes::of(rgb, 13));
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_OPERATION });
    // 5-6-5: 0xF800 is all of red; 0x07E0 all of green.
    std::uint16_t const packed[1] = { 0x07e0 };
    gl.tex_image_2d(GL_TEXTURE_2D, 0, GL_RGB, 1, 1, 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, Bytes::of(reinterpret_cast<std::uint8_t const*>(packed), 2));
    CHECK_EQ(pixel(gl, 0, 0), (Rgba { 0, 255, 0, 255 }));
    // A texture made without pixels is zeros, not what memory held.
    gl.tex_image_2d(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, Bytes::none());
    CHECK_EQ(pixel(gl, 0, 0), (Rgba { 0, 0, 0, 0 }));
    CHECK_EQ(pixel(gl, 7, 7), (Rgba { 0, 0, 0, 0 }));
    // Cleared through the framebuffer, then copied into another texture.
    gl.clear_color(0.2f, 0.4f, 0.6f, 0.8f);
    gl.clear(GL_COLOR_BUFFER_BIT);
    CHECK_EQ(pixel(gl, 3, 3), (Rgba { 51, 102, 153, 204 }));
    std::shared_ptr<Texture> const copy = gl.create_texture();
    gl.bind_texture(GL_TEXTURE_2D, copy);
    gl.copy_tex_image_2d(GL_TEXTURE_2D, 0, GL_RGB, 2, 2, 4, 4, 0);
    CHECK_NO_ERROR(gl);
    gl.framebuffer_texture_2d(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, copy, 0);
    CHECK_EQ(pixel(gl, 3, 3), (Rgba { 51, 102, 153, 255 }));
    // What cannot be drawn into is not a complete attachment.
    std::shared_ptr<Texture> const luminance = gl.create_texture();
    gl.bind_texture(GL_TEXTURE_2D, luminance);
    std::uint8_t const grey[1] = { 100 };
    gl.tex_image_2d(GL_TEXTURE_2D, 0, GL_LUMINANCE, 1, 1, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE, Bytes::of(grey, 1));
    gl.framebuffer_texture_2d(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, luminance, 0);
    CHECK_EQ(gl.check_framebuffer_status(GL_FRAMEBUFFER), GLenum { GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT });
    // A renderbuffer starts as zeros; depth and stencil together are a conflict.
    std::shared_ptr<Renderbuffer> const color = gl.create_renderbuffer();
    gl.bind_renderbuffer(GL_RENDERBUFFER, color);
    gl.renderbuffer_storage(GL_RENDERBUFFER, 0, GL_RGBA4, 4, 4, false);
    gl.framebuffer_renderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, color);
    CHECK_EQ(gl.check_framebuffer_status(GL_FRAMEBUFFER), GLenum { GL_FRAMEBUFFER_COMPLETE });
    CHECK_EQ(pixel(gl, 2, 2), (Rgba { 0, 0, 0, 0 }));
    std::shared_ptr<Renderbuffer> const depth = gl.create_renderbuffer();
    gl.bind_renderbuffer(GL_RENDERBUFFER, depth);
    gl.renderbuffer_storage(GL_RENDERBUFFER, 0, GL_DEPTH_COMPONENT16, 4, 4, false);
    gl.framebuffer_renderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth);
    CHECK_EQ(gl.check_framebuffer_status(GL_FRAMEBUFFER), GLenum { GL_FRAMEBUFFER_COMPLETE });
    std::shared_ptr<Renderbuffer> const stencil = gl.create_renderbuffer();
    gl.bind_renderbuffer(GL_RENDERBUFFER, stencil);
    gl.renderbuffer_storage(GL_RENDERBUFFER, 0, GL_STENCIL_INDEX8, 4, 4, false);
    gl.framebuffer_renderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, stencil);
    CHECK_EQ(gl.check_framebuffer_status(GL_FRAMEBUFFER), GLenum { GL_FRAMEBUFFER_UNSUPPORTED });
    gl.renderbuffer_storage(GL_RENDERBUFFER, 0, GL_RGBA8, 4, 4, false);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_ENUM });
    gl.renderbuffer_storage(GL_RENDERBUFFER, 0, GL_RGBA4, 1 << 20, 4, false);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_VALUE });
    // A level past the first with a size that is no power of two, and a
    // size past the limit, are refused before any memory is asked for.
    gl.bind_texture(GL_TEXTURE_2D, texture);
    gl.tex_image_2d(GL_TEXTURE_2D, 1, GL_RGBA, 3, 3, 0, GL_RGBA, GL_UNSIGNED_BYTE, Bytes::none());
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_VALUE });
    gl.tex_image_2d(GL_TEXTURE_2D, 0, GL_RGBA, 1 << 20, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, Bytes::none());
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_VALUE });
    gl.tex_image_2d(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGB, GL_UNSIGNED_BYTE, Bytes::none());
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_OPERATION });
    gl.tex_image_2d(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_FLOAT, Bytes::none());
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_ENUM });
    CHECK_NO_ERROR(gl);
}

void test_drawing()
{
    std::unique_ptr<Context> context = make_context(1, plain());
    if (!context)
        return;
    Context& gl = *context;
    std::shared_ptr<Program> const p = flat_setup(gl);
    CHECK(p->linked);
    if (!p->linked)
        return;
    CHECK_EQ(gl.get_attrib_location(*p, "position"), 0);
    CHECK(gl.get_uniform_location(*p, "color") >= 0);
    CHECK_EQ(gl.get_uniform_location(*p, "nothing"), -1);
    uniform4f(gl, *p, "color", 1, 0, 0, 1);
    gl.draw_arrays(GL_TRIANGLES, 0, 6, 1, false);
    CHECK_NO_ERROR(gl);
    CHECK_EQ(pixel(gl, 0, 0), (Rgba { 255, 0, 0, 255 }));
    CHECK_EQ(pixel(gl, 15, 15), (Rgba { 255, 0, 0, 255 }));
    Param const read = gl.get_uniform(*p, p->link_serial, gl.get_uniform_location(*p, "color"));
    CHECK_EQ(read.numbers.size(), std::size_t { 4 });
    CHECK_EQ(read.numbers[0], 1.0);

    // The viewport places clip space: its lower left quarter is x 0 to 7,
    // y 0 to 7, and y counts from the bottom row.
    gl.viewport(0, 0, 8, 8);
    uniform4f(gl, *p, "color", 0, 1, 0, 1);
    gl.draw_arrays(GL_TRIANGLES, 0, 6, 1, false);
    CHECK_EQ(pixel(gl, 7, 7), (Rgba { 0, 255, 0, 255 }));
    CHECK_EQ(pixel(gl, 8, 7), (Rgba { 255, 0, 0, 255 }));
    CHECK_EQ(pixel(gl, 7, 8), (Rgba { 255, 0, 0, 255 }));
    // As the page shows it, the first row is the top one: the green
    // quarter is at the bottom left of the picture.
    std::vector<std::uint8_t> shown(16 * 16 * 4);
    CHECK(gl.read_drawing_buffer(shown.data(), true));
    CHECK_EQ(int { shown[(15 * 16 + 0) * 4 + 1] }, 255);
    CHECK_EQ(int { shown[(0 * 16 + 0) * 4 + 1] }, 0);
    gl.viewport(0, 0, 16, 16);

    // The first triangle alone covers the lower left half: its edge runs
    // from the lower right corner to the upper left one.
    uniform4f(gl, *p, "color", 0, 0, 1, 1);
    gl.draw_arrays(GL_TRIANGLES, 0, 3, 1, false);
    CHECK_EQ(pixel(gl, 2, 2), (Rgba { 0, 0, 255, 255 }));
    CHECK_EQ(pixel(gl, 13, 13), (Rgba { 255, 0, 0, 255 }));

    // Blending: half-transparent white over blue is (255 + 0) / 2 in red
    // and green, and blue stays.
    gl.clear_color(0, 0, 1, 1);
    gl.clear(GL_COLOR_BUFFER_BIT);
    gl.set_capability(GL_BLEND, true);
    gl.blend_func_separate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ZERO);
    uniform4f(gl, *p, "color", 1, 1, 1, 0.5f);
    gl.draw_arrays(GL_TRIANGLES, 0, 6, 1, false);
    CHECK_NEAR(pixel(gl, 5, 5), (Rgba { 128, 128, 255, 128 }));
    // A constant color as the source factor: 0.25 of white over nothing kept.
    gl.blend_color(0.25f, 0.5f, 0.75f, 1);
    gl.blend_func_separate(GL_CONSTANT_COLOR, GL_ZERO, GL_CONSTANT_ALPHA, GL_ZERO);
    uniform4f(gl, *p, "color", 1, 1, 1, 1);
    gl.draw_arrays(GL_TRIANGLES, 0, 6, 1, false);
    CHECK_NEAR(pixel(gl, 5, 5), (Rgba { 64, 128, 191, 255 }));
    gl.set_capability(GL_BLEND, false);

    // The scissor and the color mask hold a draw as they hold a clear.
    gl.clear_color(0, 0, 0, 1);
    gl.clear(GL_COLOR_BUFFER_BIT);
    gl.set_capability(GL_SCISSOR_TEST, true);
    gl.scissor(2, 3, 4, 5);
    gl.color_mask(true, true, false, true);
    gl.draw_arrays(GL_TRIANGLES, 0, 6, 1, false);
    CHECK_EQ(pixel(gl, 2, 3), (Rgba { 255, 255, 0, 255 }));
    CHECK_EQ(pixel(gl, 5, 7), (Rgba { 255, 255, 0, 255 }));
    CHECK_EQ(pixel(gl, 6, 7), (Rgba { 0, 0, 0, 255 }));
    CHECK_EQ(pixel(gl, 5, 8), (Rgba { 0, 0, 0, 255 }));
    CHECK_EQ(pixel(gl, 1, 3), (Rgba { 0, 0, 0, 255 }));
    gl.set_capability(GL_SCISSOR_TEST, false);
    gl.color_mask(true, true, true, true);
    CHECK_NO_ERROR(gl);

    // Culling: the quad's triangles wind counter-clockwise, which is the
    // front; culled as BACK they stay, as FRONT they go.
    gl.clear(GL_COLOR_BUFFER_BIT);
    gl.set_capability(GL_CULL_FACE, true);
    gl.cull_face(GL_FRONT);
    gl.draw_arrays(GL_TRIANGLES, 0, 6, 1, false);
    CHECK_EQ(pixel(gl, 8, 8), (Rgba { 0, 0, 0, 255 }));
    gl.cull_face(GL_BACK);
    gl.draw_arrays(GL_TRIANGLES, 0, 6, 1, false);
    CHECK_EQ(pixel(gl, 8, 8), (Rgba { 255, 255, 255, 255 }));
    gl.front_face(GL_CW);
    gl.clear(GL_COLOR_BUFFER_BIT);
    gl.draw_arrays(GL_TRIANGLES, 0, 6, 1, false);
    CHECK_EQ(pixel(gl, 8, 8), (Rgba { 0, 0, 0, 255 }));
    gl.front_face(GL_CCW);
    gl.set_capability(GL_CULL_FACE, false);

    // A draw with no program, and one past the buffer's end, draw nothing
    // and say why.
    gl.clear(GL_COLOR_BUFFER_BIT);
    gl.draw_arrays(GL_TRIANGLES, 0, 7, 1, false);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_OPERATION });
    gl.draw_arrays(GL_TRIANGLES, 4, 3, 1, false);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_OPERATION });
    gl.draw_arrays(0x7, 0, 3, 1, false);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_ENUM });
    gl.draw_arrays(GL_TRIANGLES, 0, -1, 1, false);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_VALUE });
    gl.use_program(nullptr);
    gl.draw_arrays(GL_TRIANGLES, 0, 6, 1, false);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_OPERATION });
    CHECK_EQ(pixel(gl, 8, 8), (Rgba { 0, 0, 0, 255 }));
    gl.use_program(p);
    // An enabled attribute with no buffer is an error whoever reads it.
    gl.enable_vertex_attrib_array(3, true);
    gl.draw_arrays(GL_TRIANGLES, 0, 6, 1, false);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_OPERATION });
    gl.enable_vertex_attrib_array(3, false);
    // A constant attribute: every vertex at the origin is no area at all;
    // as a point it is one pixel, at the middle of the viewport.
    gl.enable_vertex_attrib_array(0, false);
    gl.vertex_attrib(0, 0, { bits_of(0.01f), bits_of(0.01f), bits_of(0), bits_of(1) });
    gl.draw_arrays(GL_POINTS, 0, 1, 1, false);
    CHECK_NO_ERROR(gl);
    CHECK_EQ(pixel(gl, 8, 8), (Rgba { 255, 255, 255, 255 }));
    CHECK_EQ(pixel(gl, 7, 8), (Rgba { 0, 0, 0, 255 }));
    CHECK_EQ(pixel(gl, 9, 8), (Rgba { 0, 0, 0, 255 }));
    gl.enable_vertex_attrib_array(0, true);
}

void test_depth_and_stencil()
{
    ContextAttributes attributes = plain();
    attributes.stencil = true;
    std::unique_ptr<Context> context = make_context(1, attributes);
    if (!context)
        return;
    Context& gl = *context;
    std::shared_ptr<Program> const p = flat_setup(gl, 0.5f);
    if (!p->linked)
        return;
    CHECK_EQ(gl.get_parameter(GL_STENCIL_BITS).integer, std::int64_t { 8 });
    // The quad is at z 0.5 in clip space: 0.75 of the depth range. Cleared
    // to 1 it passes LESS; cleared to 0.5 it does not.
    gl.set_capability(GL_DEPTH_TEST, true);
    gl.clear_color(0, 0, 0, 1);
    gl.clear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    uniform4f(gl, *p, "color", 1, 0, 0, 1);
    gl.draw_arrays(GL_TRIANGLES, 0, 6, 1, false);
    CHECK_EQ(pixel(gl, 4, 4), (Rgba { 255, 0, 0, 255 }));
    // Drawn again at the same depth, LESS fails; LEQUAL passes.
    uniform4f(gl, *p, "color", 0, 1, 0, 1);
    gl.draw_arrays(GL_TRIANGLES, 0, 6, 1, false);
    CHECK_EQ(pixel(gl, 4, 4), (Rgba { 255, 0, 0, 255 }));
    gl.depth_func(GL_LEQUAL);
    gl.draw_arrays(GL_TRIANGLES, 0, 6, 1, false);
    CHECK_EQ(pixel(gl, 4, 4), (Rgba { 0, 255, 0, 255 }));
    gl.depth_func(GL_LESS);
    gl.clear_depth(0.5f);
    gl.clear(GL_DEPTH_BUFFER_BIT);
    uniform4f(gl, *p, "color", 0, 0, 1, 1);
    gl.draw_arrays(GL_TRIANGLES, 0, 6, 1, false);
    CHECK_EQ(pixel(gl, 4, 4), (Rgba { 0, 255, 0, 255 }));
    // The depth range moves it: with the range 0 to 0.25 it lands at
    // 0.1875, in front of 0.5.
    gl.depth_range(0, 0.25f);
    gl.draw_arrays(GL_TRIANGLES, 0, 6, 1, false);
    CHECK_EQ(pixel(gl, 4, 4), (Rgba { 0, 0, 255, 255 }));
    gl.depth_range(0, 1);
    // With the depth mask off nothing is written: a draw at 0.75 still
    // fails against the 0.1875 just written.
    gl.set_capability(GL_DEPTH_TEST, false);

    // Stencil: write 3 in the left half, then draw only where it is 3.
    gl.clear_stencil(0);
    gl.clear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    gl.set_capability(GL_STENCIL_TEST, true);
    gl.set_capability(GL_SCISSOR_TEST, true);
    gl.scissor(0, 0, 8, 16);
    gl.stencil_func_separate(GL_FRONT_AND_BACK, GL_ALWAYS, 3, 0xff);
    gl.stencil_op_separate(GL_FRONT_AND_BACK, GL_KEEP, GL_KEEP, GL_REPLACE);
    gl.color_mask(false, false, false, false);
    gl.draw_arrays(GL_TRIANGLES, 0, 6, 1, false);
    gl.color_mask(true, true, true, true);
    gl.set_capability(GL_SCISSOR_TEST, false);
    gl.stencil_func_separate(GL_FRONT_AND_BACK, GL_EQUAL, 3, 0xff);
    gl.stencil_op_separate(GL_FRONT_AND_BACK, GL_KEEP, GL_KEEP, GL_KEEP);
    uniform4f(gl, *p, "color", 1, 1, 0, 1);
    gl.draw_arrays(GL_TRIANGLES, 0, 6, 1, false);
    CHECK_EQ(pixel(gl, 7, 9), (Rgba { 255, 255, 0, 255 }));
    CHECK_EQ(pixel(gl, 8, 9), (Rgba { 0, 0, 0, 255 }));
    // A stencil clear under a mask changes only the masked bits: 3 with
    // the low bit cleared is 2.
    gl.stencil_mask_separate(GL_FRONT_AND_BACK, 0x01);
    gl.clear(GL_STENCIL_BUFFER_BIT);
    gl.stencil_mask_separate(GL_FRONT_AND_BACK, 0xff);
    gl.stencil_func_separate(GL_FRONT_AND_BACK, GL_EQUAL, 2, 0xff);
    uniform4f(gl, *p, "color", 0, 1, 1, 1);
    gl.draw_arrays(GL_TRIANGLES, 0, 6, 1, false);
    CHECK_EQ(pixel(gl, 7, 9), (Rgba { 0, 255, 255, 255 }));
    CHECK_EQ(pixel(gl, 8, 9), (Rgba { 0, 0, 0, 255 }));
    // Front and back references that differ are refused at the draw.
    gl.stencil_func_separate(GL_FRONT, GL_EQUAL, 1, 0xff);
    gl.draw_arrays(GL_TRIANGLES, 0, 6, 1, false);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_OPERATION });
    CHECK_NO_ERROR(gl);
}

void test_elements_and_textures()
{
    std::unique_ptr<Context> context = make_context(1, plain());
    if (!context)
        return;
    Context& gl = *context;
    char const* const vertex = "attribute vec2 position;\nvarying vec2 at;\nvoid main() { at = position * 0.5 + 0.5; gl_Position = vec4(position, 0.0, 1.0); }\n";
    char const* const fragment = "precision mediump float;\nvarying vec2 at;\nuniform sampler2D picture;\nvoid main() { gl_FragColor = texture2D(picture, at); }\n";
    std::shared_ptr<Program> const p = program(gl, vertex, fragment, { { "position", 0 } });
    CHECK(p->linked);
    if (!p->linked)
        return;
    gl.use_program(p);
    array_buffer(gl, { -1, -1, 1, -1, -1, 1, 1, 1 });
    gl.enable_vertex_attrib_array(0, true);
    gl.vertex_attrib_pointer(0, 2, GL_FLOAT, false, 0, 0, false);
    std::shared_ptr<Buffer> const indices = gl.create_buffer();
    gl.bind_buffer(GL_ELEMENT_ARRAY_BUFFER, indices);
    std::uint8_t const bytes[6] = { 0, 1, 2, 2, 1, 3 };
    gl.buffer_data(GL_ELEMENT_ARRAY_BUFFER, 6, bytes, GL_STATIC_DRAW);

    // No texture bound: black with an alpha of one.
    gl.draw_elements(GL_TRIANGLES, 6, GL_UNSIGNED_BYTE, 0, 1, false);
    CHECK_NO_ERROR(gl);
    CHECK_EQ(pixel(gl, 4, 4), (Rgba { 0, 0, 0, 255 }));

    // Two by two: the first row is the bottom one, red then green; above
    // it blue then white. Each texel covers a quarter of the buffer.
    std::shared_ptr<Texture> const texture = gl.create_texture();
    gl.bind_texture(GL_TEXTURE_2D, texture);
    std::uint8_t const texels[16] = { 255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 255 };
    gl.tex_image_2d(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, Bytes::of(texels, 16));
    // With the default filter it has no mipmaps to read: still black.
    gl.draw_elements(GL_TRIANGLES, 6, GL_UNSIGNED_BYTE, 0, 1, false);
    CHECK_EQ(pixel(gl, 4, 4), (Rgba { 0, 0, 0, 255 }));
    gl.tex_parameter(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST, false);
    gl.tex_parameter(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST, false);
    gl.draw_elements(GL_TRIANGLES, 6, GL_UNSIGNED_BYTE, 0, 1, false);
    CHECK_NO_ERROR(gl);
    CHECK_EQ(pixel(gl, 4, 4), (Rgba { 255, 0, 0, 255 }));
    CHECK_EQ(pixel(gl, 12, 4), (Rgba { 0, 255, 0, 255 }));
    CHECK_EQ(pixel(gl, 4, 12), (Rgba { 0, 0, 255, 255 }));
    CHECK_EQ(pixel(gl, 12, 12), (Rgba { 255, 255, 255, 255 }));
    // The sampler reads another unit when told to.
    gl.active_texture(GL_TEXTURE0 + 3);
    std::shared_ptr<Texture> const grey = gl.create_texture();
    gl.bind_texture(GL_TEXTURE_2D, grey);
    std::uint8_t const one[4] = { 90, 90, 90, 255 };
    gl.tex_image_2d(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, Bytes::of(one, 4));
    gl.tex_parameter(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST, false);
    uniform1i(gl, *p, "picture", 3);
    gl.draw_elements(GL_TRIANGLES, 6, GL_UNSIGNED_BYTE, 0, 1, false);
    CHECK_EQ(pixel(gl, 4, 4), (Rgba { 90, 90, 90, 255 }));
    uniform1i(gl, *p, "picture", 40);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_VALUE });
    uniform1i(gl, *p, "picture", 0);
    gl.active_texture(GL_TEXTURE0);
    // A mipmap made from it: the one texel of level 1 is the four's mean,
    // (255 + 0 + 0 + 255) / 4 = 127.5 in every channel.
    gl.generate_mipmap(GL_TEXTURE_2D);
    gl.tex_parameter(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST, false);
    gl.viewport(0, 0, 1, 1);
    gl.draw_elements(GL_TRIANGLES, 6, GL_UNSIGNED_BYTE, 0, 1, false);
    CHECK_NO_ERROR(gl);
    CHECK_NEAR(pixel(gl, 0, 0), (Rgba { 128, 128, 128, 255 }));
    gl.viewport(0, 0, 16, 16);
    gl.tex_parameter(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST, false);

    // Indices of two bytes; an index past the vertices is refused, and
    // nothing is drawn.
    std::uint16_t const shorts[6] = { 0, 1, 2, 2, 1, 4 };
    gl.buffer_data(GL_ELEMENT_ARRAY_BUFFER, 12, reinterpret_cast<std::uint8_t const*>(shorts), GL_STATIC_DRAW);
    gl.clear_color(0, 0, 0, 0);
    gl.clear(GL_COLOR_BUFFER_BIT);
    gl.draw_elements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, 0, 1, false);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_OPERATION });
    CHECK_EQ(pixel(gl, 4, 4), (Rgba { 0, 0, 0, 0 }));
    gl.draw_elements(GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, 0, 1, false);
    CHECK_NO_ERROR(gl);
    CHECK_EQ(pixel(gl, 4, 4), (Rgba { 255, 0, 0, 255 }));
    CHECK_EQ(pixel(gl, 12, 12), (Rgba { 0, 0, 0, 0 }));
    gl.draw_elements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, 2, 1, false);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_OPERATION });
    gl.draw_elements(GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, 1, 1, false);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_OPERATION });
    gl.draw_elements(GL_TRIANGLES, 3, GL_UNSIGNED_INT, 0, 1, false);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_ENUM });
    // Changed in place, the range is worked out again.
    std::uint16_t const three = 3;
    gl.buffer_sub_data(GL_ELEMENT_ARRAY_BUFFER, 10, reinterpret_cast<std::uint8_t const*>(&three), 2);
    gl.draw_elements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, 0, 1, false);
    CHECK_NO_ERROR(gl);
    CHECK_EQ(pixel(gl, 12, 12), (Rgba { 255, 255, 255, 255 }));

    // A fan of the four corners (0, 1, 3, 2) covers everything; a loop of
    // them draws the border and leaves the middle.
    std::uint8_t const around[4] = { 0, 1, 3, 2 };
    gl.buffer_data(GL_ELEMENT_ARRAY_BUFFER, 4, around, GL_STATIC_DRAW);
    gl.clear(GL_COLOR_BUFFER_BIT);
    gl.draw_elements(GL_TRIANGLE_FAN, 4, GL_UNSIGNED_BYTE, 0, 1, false);
    CHECK_EQ(pixel(gl, 12, 4), (Rgba { 0, 255, 0, 255 }));
    CHECK_EQ(pixel(gl, 4, 12), (Rgba { 0, 0, 255, 255 }));
    gl.clear(GL_COLOR_BUFFER_BIT);
    gl.draw_elements(GL_LINE_LOOP, 4, GL_UNSIGNED_BYTE, 0, 1, false);
    CHECK_NO_ERROR(gl);
    CHECK_EQ(pixel(gl, 8, 8), (Rgba { 0, 0, 0, 0 }));
    // A texture attached to the framebuffer drawn into is not read.
    std::shared_ptr<Framebuffer> const framebuffer = gl.create_framebuffer();
    gl.bind_framebuffer(GL_FRAMEBUFFER, framebuffer);
    gl.framebuffer_texture_2d(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    gl.draw_elements(GL_TRIANGLE_FAN, 4, GL_UNSIGNED_BYTE, 0, 1, false);
    CHECK_EQ(gl.get_error(), GLenum { GL_INVALID_OPERATION });
    gl.bind_framebuffer(GL_FRAMEBUFFER, nullptr);
    CHECK_NO_ERROR(gl);
}

void test_presenting()
{
    // Without preserveDrawingBuffer the buffer is cleared once shown; with
    // alpha off it reads as opaque whatever was written.
    ContextAttributes attributes = plain();
    attributes.alpha = false;
    std::unique_ptr<Context> context = make_context(1, attributes, 4, 4);
    if (!context)
        return;
    Context& gl = *context;
    CHECK_EQ(gl.get_parameter(GL_ALPHA_BITS).integer, std::int64_t { 0 });
    CHECK_EQ(pixel(gl, 0, 0), (Rgba { 0, 0, 0, 255 }));
    gl.clear_color(1, 0, 0, 0);
    gl.clear(GL_COLOR_BUFFER_BIT);
    CHECK_EQ(pixel(gl, 0, 0), (Rgba { 255, 0, 0, 255 }));
    CHECK(gl.drawn_since_presented());
    std::vector<std::uint8_t> shown(4 * 4 * 4);
    CHECK(gl.read_drawing_buffer(shown.data(), true));
    CHECK_EQ(int { shown[0] }, 255);
    CHECK_EQ(int { shown[3] }, 255);
    std::uint64_t const changed = gl.changes();
    gl.presented();
    // Cleared for whoever reads it, with nothing new to show.
    CHECK_EQ(pixel(gl, 0, 0), (Rgba { 0, 0, 0, 255 }));
    CHECK(gl.changes() != changed);
    CHECK(!gl.drawn_since_presented());
    gl.clear(GL_COLOR_BUFFER_BIT);
    CHECK(gl.drawn_since_presented());
    // A canvas made another size has a new buffer, cleared.
    gl.resize(8, 2);
    CHECK_EQ(gl.drawing_buffer_width(), 8);
    CHECK_EQ(gl.drawing_buffer_height(), 2);
    CHECK_EQ(pixel(gl, 7, 1), (Rgba { 0, 0, 0, 255 }));
    CHECK_NO_ERROR(gl);

    // Antialiased, with the colors premultiplied: an edge pixel is partly
    // covered, and the picture read for the page is the resolved one.
    ContextAttributes smooth;
    std::unique_ptr<Context> second = make_context(1, smooth, 8, 8);
    if (!second)
        return;
    Context& aa = *second;
    std::shared_ptr<Program> const p = flat_setup(aa);
    if (!p->linked)
        return;
    uniform4f(aa, *p, "color", 1, 1, 1, 1);
    aa.draw_arrays(GL_TRIANGLES, 0, 3, 1, false);
    CHECK_EQ(pixel(aa, 1, 1), (Rgba { 255, 255, 255, 255 }));
    CHECK_EQ(pixel(aa, 6, 6), (Rgba { 0, 0, 0, 0 }));
    if (aa.attributes().antialias) {
        Rgba const edge = pixel(aa, 3, 4);
        CHECK(edge.r > 0 && edge.r < 255);
    }
    CHECK_NO_ERROR(aa);
}

// Contexts on threads of their own, drawing at once on the one device.
void test_threads()
{
    std::array<Rgba, 4> seen {};
    std::array<bool, 4> ok {};
    std::vector<std::thread> threads;
    for (std::size_t i = 0; i < seen.size(); ++i) {
        threads.emplace_back([i, &seen, &ok] {
            std::unique_ptr<Context> context = make_context(1, plain(), 8, 8);
            if (!context)
                return;
            Context& gl = *context;
            std::shared_ptr<Program> const p = flat_setup(gl);
            if (!p->linked)
                return;
            for (int round = 0; round < 20; ++round) {
                float const level = static_cast<float>(i + 1) / 4.0f;
                uniform4f(gl, *p, "color", level, 0, 1 - level, 1);
                gl.draw_arrays(GL_TRIANGLES, 0, 6, 1, false);
                seen[i] = pixel(gl, 3, 3);
            }
            ok[i] = gl.get_error() == GL_NO_ERROR;
        });
    }
    for (std::thread& thread : threads)
        thread.join();
    for (std::size_t i = 0; i < seen.size(); ++i) {
        CHECK(ok[i]);
        int const level = static_cast<int>((i + 1) * 255 / 4);
        CHECK_NEAR(seen[i], (Rgba { level, 0, 255 - level, 255 }));
    }
}

}

int main()
{
    std::string error;
    g_gpu = Gpu::shared(error);
    if (!g_gpu) {
        char const* const required = std::getenv("SASHFOLD_REQUIRE_GPU");
        if (required && std::string(required) == "1") {
            std::cerr << "FAILED webgl: no Vulkan device (" << error << ")\n";
            return 1;
        }
        std::cout << "SKIP webgl: no Vulkan device (" << error << ")\n";
        return 0;
    }
    std::cout << "  on " << g_gpu->name() << "\n";
    test_clear_and_read();
    test_errors_and_state();
    test_buffers();
    test_textures_and_framebuffers();
    test_drawing();
    test_depth_and_stencil();
    test_elements_and_textures();
    test_presenting();
    test_threads();
    g_gpu.reset();
    return test::report("webgl");
}
