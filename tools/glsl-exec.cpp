// A developer's check that compiled shaders compute what the language says:
// each vertex and fragment pair of a bundle is drawn twice — once compiled
// by the engine's own compiler and run through Vulkan, once handed as it
// is to a real OpenGL ES — and the two pictures are compared.
//
//   glsl-exec [--dump <folder>] [--export <folder>] [--only <name>] <bundle>...
//
// Both run on the CPU: Vulkan on lavapipe (the caller sets VK_DRIVER_FILES)
// and OpenGL ES on llvmpipe through a surfaceless EGL display. A bundle is
// a text file of pairs:
//
//   ### name
//   --- vertex            (left out: the bundle's plain vertex shader)
//   ...
//   --- fragment          (left out: the bundle's plain fragment shader)
//   ...
//   --- points            (drawn as points, not triangles)
//   --- expect-green      (not compared: our own picture must be green)
//
// A bundle whose name has "300" in it is GLSL ES 3.00 and each of its
// shaders is given the #version line and default precisions; the others are
// GLSL ES 1.00. Attributes, uniforms and textures are given the same
// made-up values on both sides, by name, so a pair needs nothing but its
// two sources. --export writes each pair as .vert and .frag files.
//
// Not part of the engine or its tests: tools/glsl-exec.sh builds and runs
// it. It links EGL and OpenGL ES, which the engine never does.

#include "gpu/glsl/Compiler.h"
#include "gpu/vulkan/Device.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <vulkan/vulkan.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace sashfold::gpu;

namespace {

constexpr int picture_size = 64;
constexpr int draw_buffers = 4;
constexpr int grid = 8;

// ---- The made-up inputs both sides are given -------------------------------

std::uint32_t hash_of(std::string const& text)
{
    std::uint32_t hash = 2166136261u;
    for (char const c : text)
        hash = (hash ^ static_cast<unsigned char>(c)) * 16777619u;
    return hash;
}

struct TypeShape {
    int columns = 1;
    int rows = 1;
    // 'f', 'i', 'u', 'b', or 's' for a sampler.
    char base = 'f';
    // For a sampler: 0 2D, 1 3D, 2 cube, 3 layered; shadow; 'f', 'i' or 'u'.
    int dimension = 0;
    bool shadow = false;
    char sampled = 'f';
};

TypeShape shape_of(std::uint32_t type)
{
    TypeShape shape;
    auto const vector = [&](char base, int rows) {
        shape.base = base;
        shape.rows = rows;
    };
    auto const matrix = [&](int columns, int rows) {
        shape.columns = columns;
        shape.rows = rows;
    };
    auto const sampler = [&](int dimension, bool shadow, char sampled) {
        shape.base = 's';
        shape.dimension = dimension;
        shape.shadow = shadow;
        shape.sampled = sampled;
    };
    switch (type) {
    case GL_FLOAT: vector('f', 1); break;
    case GL_FLOAT_VEC2: vector('f', 2); break;
    case GL_FLOAT_VEC3: vector('f', 3); break;
    case GL_FLOAT_VEC4: vector('f', 4); break;
    case GL_INT: vector('i', 1); break;
    case GL_INT_VEC2: vector('i', 2); break;
    case GL_INT_VEC3: vector('i', 3); break;
    case GL_INT_VEC4: vector('i', 4); break;
    case GL_UNSIGNED_INT: vector('u', 1); break;
    case GL_UNSIGNED_INT_VEC2: vector('u', 2); break;
    case GL_UNSIGNED_INT_VEC3: vector('u', 3); break;
    case GL_UNSIGNED_INT_VEC4: vector('u', 4); break;
    case GL_BOOL: vector('b', 1); break;
    case GL_BOOL_VEC2: vector('b', 2); break;
    case GL_BOOL_VEC3: vector('b', 3); break;
    case GL_BOOL_VEC4: vector('b', 4); break;
    case GL_FLOAT_MAT2: matrix(2, 2); break;
    case GL_FLOAT_MAT3: matrix(3, 3); break;
    case GL_FLOAT_MAT4: matrix(4, 4); break;
    case GL_FLOAT_MAT2x3: matrix(2, 3); break;
    case GL_FLOAT_MAT2x4: matrix(2, 4); break;
    case GL_FLOAT_MAT3x2: matrix(3, 2); break;
    case GL_FLOAT_MAT3x4: matrix(3, 4); break;
    case GL_FLOAT_MAT4x2: matrix(4, 2); break;
    case GL_FLOAT_MAT4x3: matrix(4, 3); break;
    case GL_SAMPLER_2D: sampler(0, false, 'f'); break;
    case GL_SAMPLER_3D: sampler(1, false, 'f'); break;
    case GL_SAMPLER_CUBE: sampler(2, false, 'f'); break;
    case GL_SAMPLER_2D_ARRAY: sampler(3, false, 'f'); break;
    case GL_SAMPLER_2D_SHADOW: sampler(0, true, 'f'); break;
    case GL_SAMPLER_CUBE_SHADOW: sampler(2, true, 'f'); break;
    case GL_SAMPLER_2D_ARRAY_SHADOW: sampler(3, true, 'f'); break;
    case GL_INT_SAMPLER_2D: sampler(0, false, 'i'); break;
    case GL_INT_SAMPLER_3D: sampler(1, false, 'i'); break;
    case GL_INT_SAMPLER_CUBE: sampler(2, false, 'i'); break;
    case GL_INT_SAMPLER_2D_ARRAY: sampler(3, false, 'i'); break;
    case GL_UNSIGNED_INT_SAMPLER_2D: sampler(0, false, 'u'); break;
    case GL_UNSIGNED_INT_SAMPLER_3D: sampler(1, false, 'u'); break;
    case GL_UNSIGNED_INT_SAMPLER_CUBE: sampler(2, false, 'u'); break;
    case GL_UNSIGNED_INT_SAMPLER_2D_ARRAY: sampler(3, false, 'u'); break;
    default: break;
    }
    return shape;
}

// One component of a uniform's element: a float in [0.25, 1), a small whole
// number or a bool, a matrix close to the identity so that it can be
// inverted.
double uniform_value(std::string const& element, TypeShape const& shape, int component)
{
    std::uint32_t const hash = hash_of(element) + static_cast<std::uint32_t>(component) * 7919u;
    double const fraction = static_cast<double>((hash >> 4) % 1000u) / 1000.0;
    if (shape.columns > 1) {
        int const column = component / shape.rows;
        int const row = component % shape.rows;
        return (column == row ? 1.0 : 0.0) + 0.25 * fraction;
    }
    if (shape.base == 'f')
        return 0.25 + 0.75 * fraction;
    if (shape.base == 'b')
        return static_cast<double>((hash >> 7) & 1u);
    return static_cast<double>((hash >> 5) % 5u + 1u);
}

struct Vertex {
    float x = 0;
    float y = 0;
    int index = 0;
};

// The mesh: a grid of squares over the whole of clip space, the right
// half's triangles wound the other way, or the grid's inner points.
std::vector<Vertex> mesh(bool points)
{
    std::vector<Vertex> vertices;
    auto const add = [&](double x, double y) {
        Vertex vertex;
        vertex.x = static_cast<float>(x);
        vertex.y = static_cast<float>(y);
        vertex.index = static_cast<int>(vertices.size());
        vertices.push_back(vertex);
    };
    if (points) {
        for (int j = 0; j < grid; ++j) {
            for (int i = 0; i < grid; ++i)
                add(-1.0 + (i + 0.5) * 2.0 / grid, -1.0 + (j + 0.5) * 2.0 / grid);
        }
        return vertices;
    }
    for (int j = 0; j < grid; ++j) {
        for (int i = 0; i < grid; ++i) {
            double const x0 = -1.0 + i * 2.0 / grid;
            double const x1 = -1.0 + (i + 1) * 2.0 / grid;
            double const y0 = -1.0 + j * 2.0 / grid;
            double const y1 = -1.0 + (j + 1) * 2.0 / grid;
            if (i < grid / 2) {
                add(x0, y0), add(x1, y0), add(x1, y1);
                add(x0, y0), add(x1, y1), add(x0, y1);
            } else {
                add(x0, y0), add(x1, y1), add(x1, y0);
                add(x0, y0), add(x0, y1), add(x1, y1);
            }
        }
    }
    return vertices;
}

// One component of an attribute at a vertex: the position for a name with
// "pos" in it, else something smooth of the position that differs by name.
double attribute_value(std::string const& name, TypeShape const& shape, Vertex const& vertex, int component)
{
    std::uint32_t const hash = hash_of(name);
    double const u = vertex.x * 0.5 + 0.5;
    double const v = vertex.y * 0.5 + 0.5;
    if (shape.base == 'i' || shape.base == 'u')
        return static_cast<double>((static_cast<std::uint32_t>(vertex.index / 6) + hash + static_cast<std::uint32_t>(component)) % 7u);
    if (name.find("pos") != std::string::npos || name.find("Pos") != std::string::npos) {
        double const position[4] = { vertex.x, vertex.y, 0.0, 1.0 };
        return position[component % 4];
    }
    double const a = 1.0 + static_cast<double>(hash % 3u);
    double const b = 1.0 + static_cast<double>((hash / 3u) % 3u);
    double const value = u * a * 0.37 + v * b * 0.23 + component * 0.171 + static_cast<double>(hash % 97u) / 97.0;
    return value - std::floor(value);
}

// The pictures samplers read. Every kind has two, chosen by the sampler's
// name, each with every level of detail down to one texel.
struct Picture {
    int dimension = 0;
    bool shadow = false;
    char sampled = 'f';
    int variant = 0;
    int size = 8;
    int depth = 1;
    int levels = 4;
};

std::vector<Picture> all_pictures()
{
    std::vector<Picture> pictures;
    for (int variant = 0; variant < 2; ++variant) {
        for (int dimension = 0; dimension < 4; ++dimension) {
            for (char const sampled : { 'f', 'i', 'u' }) {
                Picture picture;
                picture.dimension = dimension;
                picture.sampled = sampled;
                picture.variant = variant;
                picture.depth = dimension == 1 ? 8 : dimension == 2 ? 6 : dimension == 3 ? 3
                                                                                           : 1;
                pictures.push_back(picture);
            }
            if (dimension != 1) {
                Picture picture;
                picture.dimension = dimension;
                picture.shadow = true;
                picture.variant = variant;
                picture.depth = dimension == 2 ? 6 : dimension == 3 ? 3
                                                                      : 1;
                pictures.push_back(picture);
            }
        }
    }
    return pictures;
}

// One texel's four channels as bytes (a depth picture uses the first, as
// a fraction).
void texel(Picture const& picture, int level, int layer, int x, int y, std::uint8_t out[4])
{
    std::uint32_t const seed = static_cast<std::uint32_t>(picture.dimension * 31 + picture.variant * 17 + (picture.shadow ? 5 : 0) + (picture.sampled == 'i' ? 3 : picture.sampled == 'u' ? 7 : 0));
    std::uint32_t const at = static_cast<std::uint32_t>(x * 29 + y * 53 + layer * 71 + level * 113) + seed * 191u;
    out[0] = static_cast<std::uint8_t>((at * 37u + 11u) % 256u);
    out[1] = static_cast<std::uint8_t>((at * 59u + 83u) % 256u);
    out[2] = static_cast<std::uint8_t>((at * 101u + 151u) % 256u);
    out[3] = static_cast<std::uint8_t>(128u + (at * 13u) % 128u);
    if (picture.sampled != 'f') {
        // Whole numbers small enough to be told apart once divided.
        for (int c = 0; c < 4; ++c)
            out[c] = static_cast<std::uint8_t>(out[c] % 100u);
    }
}

std::string picture_key(TypeShape const& shape, std::string const& element)
{
    return std::to_string(shape.dimension) + (shape.shadow ? "s" : "c") + shape.sampled + std::to_string(hash_of(element) % 2u);
}

std::string picture_key(Picture const& picture)
{
    return std::to_string(picture.dimension) + (picture.shadow ? "s" : "c") + picture.sampled + std::to_string(picture.variant);
}

// A level's bytes: four a texel, or one float a texel for a depth picture.
std::vector<std::uint8_t> level_bytes(Picture const& picture, int level, int layer_from, int layer_count)
{
    int const size = std::max(1, picture.size >> level);
    std::vector<std::uint8_t> bytes;
    for (int layer = layer_from; layer < layer_from + layer_count; ++layer) {
        for (int y = 0; y < size; ++y) {
            for (int x = 0; x < size; ++x) {
                std::uint8_t rgba[4];
                texel(picture, level, layer, x, y, rgba);
                if (picture.shadow) {
                    float const depth = static_cast<float>(rgba[0]) / 255.0f;
                    std::uint8_t raw[4];
                    std::memcpy(raw, &depth, 4);
                    bytes.insert(bytes.end(), raw, raw + 4);
                } else {
                    bytes.insert(bytes.end(), rgba, rgba + 4);
                }
            }
        }
    }
    return bytes;
}

int level_depth(Picture const& picture, int level)
{
    return picture.dimension == 1 ? std::max(1, picture.depth >> level) : picture.depth;
}

using Pixels = std::vector<std::uint8_t>;

struct Pair {
    std::string name;
    std::string vertex;
    std::string fragment;
    bool points = false;
    // Not compared with OpenGL ES, which leaves what the pair is about
    // undefined: our own picture must be green in every pixel.
    bool expect_green = false;
    bool es3 = false;
};

// ---- OpenGL ES --------------------------------------------------------------

class Reference {
public:
    bool start(std::string& error);
    bool draw(Pair const& pair, Pixels& out, std::string& error, std::vector<std::string>& listing);

private:
    EGLDisplay m_display = EGL_NO_DISPLAY;
    EGLContext m_context = EGL_NO_CONTEXT;
    GLuint m_framebuffer = 0;
    std::map<std::string, GLuint> m_textures;
};

bool Reference::start(std::string& error)
{
    auto const get_platform_display = reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(eglGetProcAddress("eglGetPlatformDisplayEXT"));
    if (!get_platform_display) {
        error = "EGL has no eglGetPlatformDisplayEXT";
        return false;
    }
    m_display = get_platform_display(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
    EGLint major = 0;
    EGLint minor = 0;
    if (m_display == EGL_NO_DISPLAY || !eglInitialize(m_display, &major, &minor)) {
        error = "no surfaceless EGL display";
        return false;
    }
    eglBindAPI(EGL_OPENGL_ES_API);
    EGLint const config_wish[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE };
    EGLConfig config = nullptr;
    EGLint count = 0;
    if (!eglChooseConfig(m_display, config_wish, &config, 1, &count) || count == 0) {
        error = "no EGL config for OpenGL ES 3";
        return false;
    }
    EGLint const context_wish[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 0, EGL_NONE };
    m_context = eglCreateContext(m_display, config, EGL_NO_CONTEXT, context_wish);
    if (m_context == EGL_NO_CONTEXT || !eglMakeCurrent(m_display, EGL_NO_SURFACE, EGL_NO_SURFACE, m_context)) {
        error = "no OpenGL ES 3 context";
        return false;
    }
    std::string const renderer = reinterpret_cast<char const*>(glGetString(GL_RENDERER));
    if (renderer.find("llvmpipe") == std::string::npos) {
        error = "OpenGL ES is not on llvmpipe but on " + renderer;
        return false;
    }
    glGenFramebuffers(1, &m_framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, m_framebuffer);
    GLenum buffers[draw_buffers];
    for (int i = 0; i < draw_buffers; ++i) {
        GLuint color = 0;
        glGenTextures(1, &color);
        glBindTexture(GL_TEXTURE_2D, color);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, picture_size, picture_size);
        glFramebufferTexture2D(GL_FRAMEBUFFER, static_cast<GLenum>(GL_COLOR_ATTACHMENT0 + i), GL_TEXTURE_2D, color, 0);
        buffers[i] = static_cast<GLenum>(GL_COLOR_ATTACHMENT0 + i);
    }
    GLuint depth = 0;
    glGenRenderbuffers(1, &depth);
    glBindRenderbuffer(GL_RENDERBUFFER, depth);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT32F, picture_size, picture_size);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth);
    glDrawBuffers(draw_buffers, buffers);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        error = "the OpenGL ES framebuffer is not complete";
        return false;
    }
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    for (Picture const& picture : all_pictures()) {
        GLuint texture = 0;
        glGenTextures(1, &texture);
        GLenum const target = picture.dimension == 0 ? GL_TEXTURE_2D : picture.dimension == 1 ? GL_TEXTURE_3D
            : picture.dimension == 2                                                          ? GL_TEXTURE_CUBE_MAP
                                                                                              : GL_TEXTURE_2D_ARRAY;
        glBindTexture(target, texture);
        GLint const internal = picture.shadow ? GL_DEPTH_COMPONENT32F : picture.sampled == 'f' ? GL_RGBA8
            : picture.sampled == 'i'                                                           ? GL_RGBA8I
                                                                                               : GL_RGBA8UI;
        GLenum const format = picture.shadow ? GL_DEPTH_COMPONENT : picture.sampled == 'f' ? GL_RGBA
                                                                                           : GL_RGBA_INTEGER;
        GLenum const type = picture.shadow ? GL_FLOAT : picture.sampled == 'i' ? GL_BYTE
                                                                               : GL_UNSIGNED_BYTE;
        for (int level = 0; level < picture.levels; ++level) {
            int const size = std::max(1, picture.size >> level);
            if (picture.dimension == 0) {
                std::vector<std::uint8_t> const bytes = level_bytes(picture, level, 0, 1);
                glTexImage2D(target, level, internal, size, size, 0, format, type, bytes.data());
            } else if (picture.dimension == 2) {
                for (int face = 0; face < 6; ++face) {
                    std::vector<std::uint8_t> const bytes = level_bytes(picture, level, face, 1);
                    glTexImage2D(static_cast<GLenum>(GL_TEXTURE_CUBE_MAP_POSITIVE_X + face), level, internal, size, size, 0, format, type, bytes.data());
                }
            } else {
                int const depth_here = level_depth(picture, level);
                std::vector<std::uint8_t> const bytes = level_bytes(picture, level, 0, depth_here);
                glTexImage3D(target, level, internal, size, size, depth_here, 0, format, type, bytes.data());
            }
        }
        glTexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
        glTexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(target, GL_TEXTURE_WRAP_S, GL_REPEAT);
        glTexParameteri(target, GL_TEXTURE_WRAP_T, GL_REPEAT);
        glTexParameteri(target, GL_TEXTURE_WRAP_R, GL_REPEAT);
        glTexParameteri(target, GL_TEXTURE_MAX_LEVEL, picture.levels - 1);
        if (picture.shadow) {
            glTexParameteri(target, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
            glTexParameteri(target, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
        }
        m_textures[picture_key(picture)] = texture;
    }
    if (glGetError() != GL_NO_ERROR) {
        error = "OpenGL ES refused the pictures";
        return false;
    }
    return true;
}

bool Reference::draw(Pair const& pair, Pixels& out, std::string& error, std::vector<std::string>& listing)
{
    auto const shader = [&](GLenum kind, std::string const& source) -> GLuint {
        GLuint const id = glCreateShader(kind);
        char const* text = source.c_str();
        glShaderSource(id, 1, &text, nullptr);
        glCompileShader(id);
        GLint ok = 0;
        glGetShaderiv(id, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char log[2048] = "";
            glGetShaderInfoLog(id, sizeof log, nullptr, log);
            error = std::string("OpenGL ES: ") + log;
            return 0;
        }
        return id;
    };
    GLuint const vertex = shader(GL_VERTEX_SHADER, pair.vertex);
    GLuint const fragment = vertex ? shader(GL_FRAGMENT_SHADER, pair.fragment) : 0;
    if (!vertex || !fragment)
        return false;
    GLuint const program = glCreateProgram();
    glAttachShader(program, vertex);
    glAttachShader(program, fragment);
    glLinkProgram(program);
    GLint linked = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked) {
        char log[2048] = "";
        glGetProgramInfoLog(program, sizeof log, nullptr, log);
        error = std::string("OpenGL ES link: ") + log;
        return false;
    }
    glUseProgram(program);

    std::vector<Vertex> const vertices = mesh(pair.points);
    GLint attribute_count = 0;
    glGetProgramiv(program, GL_ACTIVE_ATTRIBUTES, &attribute_count);
    std::vector<GLuint> buffers;
    for (GLint i = 0; i < attribute_count; ++i) {
        char name[256] = "";
        GLint size = 0;
        GLenum type = 0;
        glGetActiveAttrib(program, static_cast<GLuint>(i), sizeof name, nullptr, &size, &type, name);
        GLint const location = glGetAttribLocation(program, name);
        if (location < 0)
            continue;
        listing.push_back(std::string("attribute ") + name + " " + std::to_string(type));
        TypeShape const shape = shape_of(type);
        int const components = shape.columns * shape.rows;
        GLuint buffer = 0;
        glGenBuffers(1, &buffer);
        glBindBuffer(GL_ARRAY_BUFFER, buffer);
        buffers.push_back(buffer);
        if (shape.base == 'f') {
            std::vector<float> data;
            for (Vertex const& at : vertices) {
                for (int c = 0; c < components; ++c)
                    data.push_back(static_cast<float>(attribute_value(name, shape, at, c)));
            }
            glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(data.size() * 4), data.data(), GL_STATIC_DRAW);
            for (int column = 0; column < shape.columns; ++column) {
                glEnableVertexAttribArray(static_cast<GLuint>(location + column));
                glVertexAttribPointer(static_cast<GLuint>(location + column), shape.rows, GL_FLOAT, GL_FALSE, components * 4,
                    reinterpret_cast<void const*>(static_cast<std::uintptr_t>(column * shape.rows * 4)));
            }
        } else {
            std::vector<std::int32_t> data;
            for (Vertex const& at : vertices) {
                for (int c = 0; c < components; ++c)
                    data.push_back(static_cast<std::int32_t>(attribute_value(name, shape, at, c)));
            }
            glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(data.size() * 4), data.data(), GL_STATIC_DRAW);
            glEnableVertexAttribArray(static_cast<GLuint>(location));
            glVertexAttribIPointer(static_cast<GLuint>(location), shape.rows, shape.base == 'u' ? GL_UNSIGNED_INT : GL_INT, components * 4, nullptr);
        }
    }

    GLint uniform_count = 0;
    glGetProgramiv(program, GL_ACTIVE_UNIFORMS, &uniform_count);
    GLint block_count = 0;
    glGetProgramiv(program, GL_ACTIVE_UNIFORM_BLOCKS, &block_count);
    std::vector<std::vector<std::uint8_t>> block_data(static_cast<std::size_t>(block_count));
    std::vector<std::string> block_names(static_cast<std::size_t>(block_count));
    for (GLint b = 0; b < block_count; ++b) {
        GLint size = 0;
        glGetActiveUniformBlockiv(program, static_cast<GLuint>(b), GL_UNIFORM_BLOCK_DATA_SIZE, &size);
        block_data[static_cast<std::size_t>(b)].assign(static_cast<std::size_t>(size), 0);
        char name[256] = "";
        glGetActiveUniformBlockName(program, static_cast<GLuint>(b), sizeof name, nullptr, name);
        block_names[static_cast<std::size_t>(b)] = name;
    }
    int unit = 0;
    for (GLint i = 0; i < uniform_count; ++i) {
        char raw_name[256] = "";
        GLint size = 0;
        GLenum type = 0;
        glGetActiveUniform(program, static_cast<GLuint>(i), sizeof raw_name, nullptr, &size, &type, raw_name);
        std::string name = raw_name;
        if (name.rfind("gl_", 0) == 0)
            continue;
        TypeShape const shape = shape_of(type);
        std::string base = name;
        if (base.size() > 3 && base.compare(base.size() - 3, 3, "[0]") == 0)
            base.resize(base.size() - 3);
        bool const is_array = base != name;
        GLuint const index = static_cast<GLuint>(i);
        GLint block = -1;
        GLint offset = 0;
        GLint array_stride = 0;
        GLint matrix_stride = 0;
        GLint row_major = 0;
        glGetActiveUniformsiv(program, 1, &index, GL_UNIFORM_BLOCK_INDEX, &block);
        glGetActiveUniformsiv(program, 1, &index, GL_UNIFORM_OFFSET, &offset);
        glGetActiveUniformsiv(program, 1, &index, GL_UNIFORM_ARRAY_STRIDE, &array_stride);
        glGetActiveUniformsiv(program, 1, &index, GL_UNIFORM_MATRIX_STRIDE, &matrix_stride);
        glGetActiveUniformsiv(program, 1, &index, GL_UNIFORM_IS_ROW_MAJOR, &row_major);
        if (block < 0)
            listing.push_back("uniform " + name + " " + std::to_string(type) + " " + std::to_string(size));
        int const components = shape.columns * shape.rows;
        for (int element = 0; element < size; ++element) {
            std::string const element_name = is_array ? base + "[" + std::to_string(element) + "]" : name;
            if (shape.base == 's') {
                GLint const location = glGetUniformLocation(program, element_name.c_str());
                glActiveTexture(static_cast<GLenum>(GL_TEXTURE0 + unit));
                GLenum const target = shape.dimension == 0 ? GL_TEXTURE_2D : shape.dimension == 1 ? GL_TEXTURE_3D
                    : shape.dimension == 2                                                        ? GL_TEXTURE_CUBE_MAP
                                                                                                  : GL_TEXTURE_2D_ARRAY;
                glBindTexture(target, m_textures[picture_key(shape, element_name)]);
                glUniform1i(location, unit);
                ++unit;
                continue;
            }
            float floats[16];
            GLint ints[16];
            GLuint uints[16];
            for (int c = 0; c < components; ++c) {
                double const value = uniform_value(element_name, shape, c);
                floats[c] = static_cast<float>(value);
                ints[c] = static_cast<GLint>(value);
                uints[c] = static_cast<GLuint>(value);
            }
            if (block >= 0) {
                // Into every instance of the block, at the place OpenGL ES
                // says the member has.
                std::string const& block_name = block_names[static_cast<std::size_t>(block)];
                std::string const stem = block_name.substr(0, block_name.find('['));
                for (std::size_t b = 0; b < block_data.size(); ++b) {
                    if (block_names[b].substr(0, block_names[b].find('[')) != stem)
                        continue;
                    std::vector<std::uint8_t>& data = block_data[b];
                    for (int c = 0; c < components; ++c) {
                        int const column = c / shape.rows;
                        int const row = c % shape.rows;
                        std::size_t at = static_cast<std::size_t>(offset + element * array_stride);
                        if (shape.columns > 1)
                            at += static_cast<std::size_t>(row_major ? row * matrix_stride + column * 4 : column * matrix_stride + row * 4);
                        else
                            at += static_cast<std::size_t>(c * 4);
                        if (at + 4 > data.size())
                            continue;
                        if (shape.base == 'f')
                            std::memcpy(&data[at], &floats[c], 4);
                        else
                            std::memcpy(&data[at], &uints[c], 4);
                    }
                }
                continue;
            }
            GLint const location = glGetUniformLocation(program, element_name.c_str());
            if (location < 0)
                continue;
            if (shape.columns > 1) {
                int const key = shape.columns * 10 + shape.rows;
                switch (key) {
                case 22: glUniformMatrix2fv(location, 1, GL_FALSE, floats); break;
                case 33: glUniformMatrix3fv(location, 1, GL_FALSE, floats); break;
                case 44: glUniformMatrix4fv(location, 1, GL_FALSE, floats); break;
                case 23: glUniformMatrix2x3fv(location, 1, GL_FALSE, floats); break;
                case 24: glUniformMatrix2x4fv(location, 1, GL_FALSE, floats); break;
                case 32: glUniformMatrix3x2fv(location, 1, GL_FALSE, floats); break;
                case 34: glUniformMatrix3x4fv(location, 1, GL_FALSE, floats); break;
                case 42: glUniformMatrix4x2fv(location, 1, GL_FALSE, floats); break;
                case 43: glUniformMatrix4x3fv(location, 1, GL_FALSE, floats); break;
                default: break;
                }
            } else if (shape.base == 'f') {
                switch (shape.rows) {
                case 1: glUniform1fv(location, 1, floats); break;
                case 2: glUniform2fv(location, 1, floats); break;
                case 3: glUniform3fv(location, 1, floats); break;
                default: glUniform4fv(location, 1, floats); break;
                }
            } else if (shape.base == 'u') {
                switch (shape.rows) {
                case 1: glUniform1uiv(location, 1, uints); break;
                case 2: glUniform2uiv(location, 1, uints); break;
                case 3: glUniform3uiv(location, 1, uints); break;
                default: glUniform4uiv(location, 1, uints); break;
                }
            } else {
                switch (shape.rows) {
                case 1: glUniform1iv(location, 1, ints); break;
                case 2: glUniform2iv(location, 1, ints); break;
                case 3: glUniform3iv(location, 1, ints); break;
                default: glUniform4iv(location, 1, ints); break;
                }
            }
        }
    }
    for (GLint b = 0; b < block_count; ++b) {
        GLuint buffer = 0;
        glGenBuffers(1, &buffer);
        glBindBuffer(GL_UNIFORM_BUFFER, buffer);
        std::vector<std::uint8_t> const& data = block_data[static_cast<std::size_t>(b)];
        glBufferData(GL_UNIFORM_BUFFER, static_cast<GLsizeiptr>(data.size()), data.data(), GL_STATIC_DRAW);
        glUniformBlockBinding(program, static_cast<GLuint>(b), static_cast<GLuint>(b));
        glBindBufferBase(GL_UNIFORM_BUFFER, static_cast<GLuint>(b), buffer);
        buffers.push_back(buffer);
    }

    glBindFramebuffer(GL_FRAMEBUFFER, m_framebuffer);
    glViewport(0, 0, picture_size, picture_size);
    glDisable(GL_CULL_FACE);
    glDisable(GL_DITHER);
    glDisable(GL_BLEND);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glDepthMask(GL_TRUE);
    glClearColor(0, 0, 0, 0);
    glClearDepthf(0.75f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glDrawArrays(pair.points ? GL_POINTS : GL_TRIANGLES, 0, static_cast<GLsizei>(vertices.size()));
    out.assign(static_cast<std::size_t>(draw_buffers * picture_size * picture_size * 4), 0);
    for (int i = 0; i < draw_buffers; ++i) {
        glReadBuffer(static_cast<GLenum>(GL_COLOR_ATTACHMENT0 + i));
        glReadPixels(0, 0, picture_size, picture_size, GL_RGBA, GL_UNSIGNED_BYTE, &out[static_cast<std::size_t>(i * picture_size * picture_size * 4)]);
    }
    bool const good = glGetError() == GL_NO_ERROR;
    if (!good)
        error = "OpenGL ES raised an error while drawing";
    for (int i = 0; i < 16; ++i)
        glDisableVertexAttribArray(static_cast<GLuint>(i));
    glDeleteBuffers(static_cast<GLsizei>(buffers.size()), buffers.data());
    glDeleteProgram(program);
    glDeleteShader(vertex);
    glDeleteShader(fragment);
    return good;
}

// ---- Vulkan -----------------------------------------------------------------

#define VULKAN_FUNCTIONS(X) \
    X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) X(AllocateMemory) X(FreeMemory) X(BindBufferMemory) \
    X(MapMemory) X(UnmapMemory) X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) X(BindImageMemory) \
    X(CreateImageView) X(DestroyImageView) X(CreateSampler) X(CreateShaderModule) X(DestroyShaderModule) X(CreateRenderPass) \
    X(CreateFramebuffer) X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) X(CreatePipelineLayout) \
    X(DestroyPipelineLayout) X(CreateGraphicsPipelines) X(DestroyPipeline) X(CreateDescriptorPool) X(DestroyDescriptorPool) \
    X(AllocateDescriptorSets) X(UpdateDescriptorSets) X(CreateCommandPool) X(AllocateCommandBuffers) X(BeginCommandBuffer) \
    X(EndCommandBuffer) X(QueueSubmit) X(QueueWaitIdle) X(CmdBeginRenderPass) X(CmdEndRenderPass) X(CmdBindPipeline) \
    X(CmdBindDescriptorSets) X(CmdBindVertexBuffers) X(CmdBindIndexBuffer) X(CmdDrawIndexed) X(CmdCopyBufferToImage) X(CmdCopyImageToBuffer) \
    X(CmdPipelineBarrier) X(ResetCommandBuffer)

struct Functions {
#define X(name) PFN_vk##name name = nullptr;
    VULKAN_FUNCTIONS(X)
#undef X
};

struct Texture {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
};

struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* mapped = nullptr;
    VkDeviceSize size = 0;
};

class Ours {
public:
    bool start(std::string& error);
    // `written` gets a bit for each draw buffer the program writes: what a
    // program leaves alone is nobody's to compare.
    bool draw(Pair const& pair, Pixels& out, std::string& error, std::vector<std::string>& listing, std::uint32_t& written);

private:
    Buffer make_buffer(VkDeviceSize size, VkBufferUsageFlags usage);
    void drop(Buffer& buffer);
    VkDeviceMemory memory_for(VkMemoryRequirements const& requirements, bool host);
    bool make_texture(Picture const& picture);
    void run(std::function<void()> const& record);

    std::unique_ptr<vulkan::Device> m_owner;
    VkDevice m_device = VK_NULL_HANDLE;
    VkQueue m_queue = VK_NULL_HANDLE;
    Functions vk;
    VkCommandPool m_pool = VK_NULL_HANDLE;
    VkCommandBuffer m_commands = VK_NULL_HANDLE;
    VkRenderPass m_pass = VK_NULL_HANDLE;
    VkFramebuffer m_framebuffer = VK_NULL_HANDLE;
    VkImage m_colors[draw_buffers] = {};
    Buffer m_readback;
    std::map<std::string, Texture> m_textures;
};

VkDeviceMemory Ours::memory_for(VkMemoryRequirements const& requirements, bool host)
{
    VkFlags const wanted = host ? (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) : 0;
    VkMemoryAllocateInfo info { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, requirements.size, m_owner->memory_type(requirements.memoryTypeBits, wanted).value_or(0) };
    VkDeviceMemory memory = VK_NULL_HANDLE;
    vk.AllocateMemory(m_device, &info, nullptr, &memory);
    return memory;
}

Buffer Ours::make_buffer(VkDeviceSize size, VkBufferUsageFlags usage)
{
    Buffer buffer;
    buffer.size = std::max<VkDeviceSize>(size, 16);
    VkBufferCreateInfo info { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, buffer.size, usage, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr };
    vk.CreateBuffer(m_device, &info, nullptr, &buffer.buffer);
    VkMemoryRequirements requirements {};
    vk.GetBufferMemoryRequirements(m_device, buffer.buffer, &requirements);
    buffer.memory = memory_for(requirements, true);
    vk.BindBufferMemory(m_device, buffer.buffer, buffer.memory, 0);
    vk.MapMemory(m_device, buffer.memory, 0, VK_WHOLE_SIZE, 0, &buffer.mapped);
    std::memset(buffer.mapped, 0, static_cast<std::size_t>(buffer.size));
    return buffer;
}

void Ours::drop(Buffer& buffer)
{
    vk.DestroyBuffer(m_device, buffer.buffer, nullptr);
    vk.FreeMemory(m_device, buffer.memory, nullptr);
    buffer = Buffer {};
}

void Ours::run(std::function<void()> const& record)
{
    vk.ResetCommandBuffer(m_commands, 0);
    VkCommandBufferBeginInfo begin { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr };
    vk.BeginCommandBuffer(m_commands, &begin);
    record();
    vk.EndCommandBuffer(m_commands);
    VkSubmitInfo submit { VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &m_commands, 0, nullptr };
    vk.QueueSubmit(m_queue, 1, &submit, VK_NULL_HANDLE);
    vk.QueueWaitIdle(m_queue);
}

bool Ours::make_texture(Picture const& picture)
{
    Texture texture;
    VkFormat const format = picture.shadow ? VK_FORMAT_D32_SFLOAT : picture.sampled == 'f' ? VK_FORMAT_R8G8B8A8_UNORM
        : picture.sampled == 'i'                                                           ? VK_FORMAT_R8G8B8A8_SINT
                                                                                           : VK_FORMAT_R8G8B8A8_UINT;
    bool const three = picture.dimension == 1;
    VkImageCreateInfo info {};
    info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    info.flags = picture.dimension == 2 ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
    info.imageType = three ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = { static_cast<std::uint32_t>(picture.size), static_cast<std::uint32_t>(picture.size), three ? static_cast<std::uint32_t>(picture.depth) : 1u };
    info.mipLevels = static_cast<std::uint32_t>(picture.levels);
    info.arrayLayers = three ? 1u : static_cast<std::uint32_t>(picture.depth);
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vk.CreateImage(m_device, &info, nullptr, &texture.image) != VK_SUCCESS)
        return false;
    VkMemoryRequirements requirements {};
    vk.GetImageMemoryRequirements(m_device, texture.image, &requirements);
    vk.BindImageMemory(m_device, texture.image, memory_for(requirements, false), 0);

    VkImageAspectFlags const aspect = picture.shadow ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    std::vector<std::uint8_t> all;
    std::vector<VkBufferImageCopy> regions;
    for (int level = 0; level < picture.levels; ++level) {
        int const size = std::max(1, picture.size >> level);
        int const depth_here = level_depth(picture, level);
        std::vector<std::uint8_t> const bytes = level_bytes(picture, level, 0, depth_here);
        VkBufferImageCopy region {};
        region.bufferOffset = all.size();
        region.imageSubresource = { aspect, static_cast<std::uint32_t>(level), 0, three ? 1u : static_cast<std::uint32_t>(depth_here) };
        region.imageExtent = { static_cast<std::uint32_t>(size), static_cast<std::uint32_t>(size), three ? static_cast<std::uint32_t>(depth_here) : 1u };
        regions.push_back(region);
        all.insert(all.end(), bytes.begin(), bytes.end());
    }
    Buffer staging = make_buffer(all.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    std::memcpy(staging.mapped, all.data(), all.size());
    VkImageSubresourceRange const range { aspect, 0, static_cast<std::uint32_t>(picture.levels), 0, info.arrayLayers };
    run([&] {
        VkImageMemoryBarrier barrier { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, texture.image, range };
        vk.CmdPipelineBarrier(m_commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
        vk.CmdCopyBufferToImage(m_commands, staging.buffer, texture.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, static_cast<std::uint32_t>(regions.size()), regions.data());
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        vk.CmdPipelineBarrier(m_commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    });
    drop(staging);

    VkImageViewCreateInfo view {};
    view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    view.image = texture.image;
    view.viewType = picture.dimension == 0 ? VK_IMAGE_VIEW_TYPE_2D : picture.dimension == 1 ? VK_IMAGE_VIEW_TYPE_3D
        : picture.dimension == 2                                                            ? VK_IMAGE_VIEW_TYPE_CUBE
                                                                                            : VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    view.format = format;
    view.subresourceRange = range;
    if (vk.CreateImageView(m_device, &view, nullptr, &texture.view) != VK_SUCCESS)
        return false;
    VkSamplerCreateInfo sampler {};
    sampler.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sampler.magFilter = VK_FILTER_NEAREST;
    sampler.minFilter = VK_FILTER_NEAREST;
    sampler.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sampler.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sampler.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sampler.compareEnable = picture.shadow ? VK_TRUE : VK_FALSE;
    sampler.compareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
    sampler.maxLod = static_cast<float>(picture.levels - 1);
    if (vk.CreateSampler(m_device, &sampler, nullptr, &texture.sampler) != VK_SUCCESS)
        return false;
    m_textures[picture_key(picture)] = texture;
    return true;
}

bool Ours::start(std::string& error)
{
    vulkan::DeviceWish wish;
    wish.software_too = true;
    m_owner = vulkan::Device::open(wish, error);
    if (!m_owner)
        return false;
    if (!m_owner->is_software()) {
        error = "Vulkan is not on a CPU implementation but on " + m_owner->name();
        return false;
    }
    m_device = reinterpret_cast<VkDevice>(m_owner->device());
    m_queue = reinterpret_cast<VkQueue>(m_owner->queue());
#define X(name) \
    vk.name = reinterpret_cast<PFN_vk##name>(m_owner->vk().get_device_proc_addr(m_owner->device(), "vk" #name)); \
    if (!vk.name) { \
        error = "Vulkan has no vk" #name; \
        return false; \
    }
    VULKAN_FUNCTIONS(X)
#undef X
    VkCommandPoolCreateInfo pool { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, m_owner->queue_family() };
    vk.CreateCommandPool(m_device, &pool, nullptr, &m_pool);
    VkCommandBufferAllocateInfo allocate { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, m_pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
    vk.AllocateCommandBuffers(m_device, &allocate, &m_commands);

    std::vector<VkAttachmentDescription> attachments;
    std::vector<VkAttachmentReference> references;
    std::vector<VkImageView> views;
    for (int i = 0; i <= draw_buffers; ++i) {
        bool const depth = i == draw_buffers;
        VkFormat const format = depth ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;
        VkAttachmentDescription attachment {};
        attachment.format = format;
        attachment.samples = VK_SAMPLE_COUNT_1_BIT;
        attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        attachment.storeOp = depth ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
        attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        attachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        attachment.finalLayout = depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        attachments.push_back(attachment);
        references.push_back({ static_cast<std::uint32_t>(i), depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL });

        VkImageCreateInfo info {};
        info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = format;
        info.extent = { picture_size, picture_size, 1 };
        info.mipLevels = 1;
        info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImage image = VK_NULL_HANDLE;
        if (vk.CreateImage(m_device, &info, nullptr, &image) != VK_SUCCESS) {
            error = "Vulkan made no picture to draw into";
            return false;
        }
        VkMemoryRequirements requirements {};
        vk.GetImageMemoryRequirements(m_device, image, &requirements);
        vk.BindImageMemory(m_device, image, memory_for(requirements, false), 0);
        if (!depth)
            m_colors[i] = image;
        VkImageViewCreateInfo view {};
        view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        view.image = image;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = format;
        view.subresourceRange = { depth ? static_cast<VkImageAspectFlags>(VK_IMAGE_ASPECT_DEPTH_BIT) : static_cast<VkImageAspectFlags>(VK_IMAGE_ASPECT_COLOR_BIT), 0, 1, 0, 1 };
        VkImageView made = VK_NULL_HANDLE;
        vk.CreateImageView(m_device, &view, nullptr, &made);
        views.push_back(made);
    }
    VkSubpassDescription subpass {};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = draw_buffers;
    subpass.pColorAttachments = references.data();
    subpass.pDepthStencilAttachment = &references[draw_buffers];
    VkRenderPassCreateInfo pass {};
    pass.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    pass.attachmentCount = static_cast<std::uint32_t>(attachments.size());
    pass.pAttachments = attachments.data();
    pass.subpassCount = 1;
    pass.pSubpasses = &subpass;
    if (vk.CreateRenderPass(m_device, &pass, nullptr, &m_pass) != VK_SUCCESS) {
        error = "Vulkan made no render pass";
        return false;
    }
    VkFramebufferCreateInfo framebuffer {};
    framebuffer.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    framebuffer.renderPass = m_pass;
    framebuffer.attachmentCount = static_cast<std::uint32_t>(views.size());
    framebuffer.pAttachments = views.data();
    framebuffer.width = picture_size;
    framebuffer.height = picture_size;
    framebuffer.layers = 1;
    vk.CreateFramebuffer(m_device, &framebuffer, nullptr, &m_framebuffer);
    m_readback = make_buffer(draw_buffers * picture_size * picture_size * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    for (Picture const& picture : all_pictures()) {
        if (!make_texture(picture)) {
            error = "Vulkan refused a picture";
            return false;
        }
    }
    return true;
}

bool Ours::draw(Pair const& pair, Pixels& out, std::string& error, std::vector<std::string>& listing, std::uint32_t& written)
{
    written = 0;
    glsl::Options options;
    options.language = pair.es3 ? glsl::Language::WebGL2 : glsl::Language::WebGL1;
    options.limits.max_draw_buffers = draw_buffers;
    options.extensions.standard_derivatives = true;
    options.extensions.frag_depth = true;
    options.extensions.draw_buffers = true;
    options.extensions.shader_texture_lod = true;
    glsl::Compiled const vertex = glsl::compile(glsl::Stage::Vertex, pair.vertex, options);
    glsl::Compiled const fragment = glsl::compile(glsl::Stage::Fragment, pair.fragment, options);
    if (!vertex.ok() || !fragment.ok()) {
        error = "ours: " + vertex.log + fragment.log;
        return false;
    }
    glsl::Program const program = glsl::link(*vertex.shader, *fragment.shader, glsl::LinkOptions {});
    if (!program.ok) {
        error = "ours, link: " + program.log;
        return false;
    }
    for (glsl::Attribute const& attribute : program.attributes) {
        if (attribute.location >= 0)
            listing.push_back("attribute " + attribute.name + " " + std::to_string(attribute.type));
    }
    for (glsl::Uniform const& uniform : program.uniforms) {
        if (uniform.block < 0)
            listing.push_back("uniform " + uniform.name + " " + std::to_string(uniform.type) + " " + std::to_string(uniform.size));
    }
    for (glsl::Output const& output : program.outputs) {
        for (int i = 0; i < output.size; ++i)
            written |= 1u << (output.location + i);
        if (output.name == "gl_FragColor")
            written |= (1u << draw_buffers) - 1u;
    }

    VkShaderModule modules[2] = {};
    for (int i = 0; i < 2; ++i) {
        std::vector<std::uint32_t> const& words = i == 0 ? program.vertex : program.fragment;
        VkShaderModuleCreateInfo info { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, words.size() * 4, words.data() };
        if (vk.CreateShaderModule(m_device, &info, nullptr, &modules[i]) != VK_SUCCESS) {
            error = "Vulkan refused a module";
            return false;
        }
    }

    // What the modules expect: the default block and GL's own at set 0,
    // the samplers at set 1, the named blocks at set 2.
    std::vector<VkDescriptorSetLayoutBinding> set_bindings[3];
    VkShaderStageFlags const both = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    set_bindings[0].push_back({ 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, both, nullptr });
    set_bindings[0].push_back({ 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, both, nullptr });
    for (int i = 0; i < program.sampler_bindings; ++i)
        set_bindings[1].push_back({ static_cast<std::uint32_t>(i), VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, both, nullptr });
    for (glsl::UniformBlock const& block : program.blocks)
        set_bindings[2].push_back({ static_cast<std::uint32_t>(block.binding), VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, both, nullptr });
    VkDescriptorSetLayout layouts[3] = {};
    for (int i = 0; i < 3; ++i) {
        VkDescriptorSetLayoutCreateInfo info { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, static_cast<std::uint32_t>(set_bindings[i].size()), set_bindings[i].data() };
        vk.CreateDescriptorSetLayout(m_device, &info, nullptr, &layouts[i]);
    }
    VkPipelineLayoutCreateInfo layout_info { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 3, layouts, 0, nullptr };
    VkPipelineLayout layout = VK_NULL_HANDLE;
    vk.CreatePipelineLayout(m_device, &layout_info, nullptr, &layout);

    // The vertices: a buffer for each attribute.
    std::vector<Vertex> const vertices = mesh(pair.points);
    std::vector<Buffer> vertex_buffers;
    std::vector<VkVertexInputBindingDescription> bindings;
    std::vector<VkVertexInputAttributeDescription> attributes;
    for (glsl::Attribute const& attribute : program.attributes) {
        if (attribute.location < 0)
            continue;
        TypeShape const shape = shape_of(attribute.type);
        int const components = shape.columns * shape.rows;
        Buffer buffer = make_buffer(vertices.size() * static_cast<std::size_t>(components) * 4, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
        std::uint8_t* at = static_cast<std::uint8_t*>(buffer.mapped);
        for (Vertex const& vertex_at : vertices) {
            for (int c = 0; c < components; ++c) {
                double const value = attribute_value(attribute.name, shape, vertex_at, c);
                if (shape.base == 'f') {
                    float const narrowed = static_cast<float>(value);
                    std::memcpy(at, &narrowed, 4);
                } else {
                    std::int32_t const whole = static_cast<std::int32_t>(value);
                    std::memcpy(at, &whole, 4);
                }
                at += 4;
            }
        }
        std::uint32_t const binding = static_cast<std::uint32_t>(bindings.size());
        bindings.push_back({ binding, static_cast<std::uint32_t>(components * 4), VK_VERTEX_INPUT_RATE_VERTEX });
        constexpr VkFormat float_formats[] = { VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT };
        constexpr VkFormat int_formats[] = { VK_FORMAT_R32_SINT, VK_FORMAT_R32G32_SINT, VK_FORMAT_R32G32B32_SINT, VK_FORMAT_R32G32B32A32_SINT };
        constexpr VkFormat uint_formats[] = { VK_FORMAT_R32_UINT, VK_FORMAT_R32G32_UINT, VK_FORMAT_R32G32B32_UINT, VK_FORMAT_R32G32B32A32_UINT };
        VkFormat const format = shape.base == 'f' ? float_formats[shape.rows - 1] : shape.base == 'i' ? int_formats[shape.rows - 1]
                                                                                                      : uint_formats[shape.rows - 1];
        for (int column = 0; column < shape.columns; ++column)
            attributes.push_back({ static_cast<std::uint32_t>(attribute.location + column), binding, format, static_cast<std::uint32_t>(column * shape.rows * 4) });
        vertex_buffers.push_back(buffer);
    }

    // A flat varying is the value at a triangle's last vertex in GL and at
    // its first in Vulkan: each triangle is drawn from its last vertex
    // round, through indices, so that every vertex keeps its own number.
    Buffer indices = make_buffer(vertices.size() * 4, VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
    for (std::size_t i = 0; i < vertices.size(); ++i) {
        std::uint32_t index = static_cast<std::uint32_t>(i);
        if (!pair.points)
            index = static_cast<std::uint32_t>(i - i % 3 + (i % 3 + 2) % 3);
        std::memcpy(static_cast<std::uint8_t*>(indices.mapped) + i * 4, &index, 4);
    }

    // The uniforms, each where the program says its bytes are.
    Buffer default_block = make_buffer(static_cast<VkDeviceSize>(program.default_block_size), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
    Buffer builtins = make_buffer(sizeof(glsl::Builtins), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
    glsl::Builtins const kept { { 0.0f, 1.0f, 1.0f, 0.0f } };
    std::memcpy(builtins.mapped, &kept, sizeof kept);
    std::vector<Buffer> block_buffers;
    for (glsl::UniformBlock const& block : program.blocks)
        block_buffers.push_back(make_buffer(static_cast<VkDeviceSize>(block.size), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT));
    std::vector<VkDescriptorImageInfo> images(static_cast<std::size_t>(program.sampler_bindings));
    for (glsl::Uniform const& uniform : program.uniforms) {
        TypeShape const shape = shape_of(uniform.type);
        std::string base = uniform.name;
        bool const is_array = base.size() > 3 && base.compare(base.size() - 3, 3, "[0]") == 0;
        if (is_array)
            base.resize(base.size() - 3);
        int const components = shape.columns * shape.rows;
        for (int element = 0; element < uniform.size; ++element) {
            std::string const element_name = is_array ? base + "[" + std::to_string(element) + "]" : uniform.name;
            if (shape.base == 's') {
                Texture const& texture = m_textures[picture_key(shape, element_name)];
                images[static_cast<std::size_t>(uniform.binding + element)] = { texture.sampler, texture.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
                continue;
            }
            std::vector<Buffer*> targets;
            if (uniform.block < 0) {
                targets.push_back(&default_block);
            } else {
                // Every instance of the block holds the same.
                std::string const stem = program.blocks[static_cast<std::size_t>(uniform.block)].name.substr(0, program.blocks[static_cast<std::size_t>(uniform.block)].name.find('['));
                for (std::size_t b = 0; b < program.blocks.size(); ++b) {
                    if (program.blocks[b].name.substr(0, program.blocks[b].name.find('[')) == stem)
                        targets.push_back(&block_buffers[b]);
                }
            }
            for (Buffer* target : targets) {
                for (int c = 0; c < components; ++c) {
                    int const column = c / shape.rows;
                    int const row = c % shape.rows;
                    std::size_t at = static_cast<std::size_t>(uniform.offset + element * uniform.array_stride);
                    if (shape.columns > 1)
                        at += static_cast<std::size_t>(uniform.row_major ? row * uniform.matrix_stride + column * 4 : column * uniform.matrix_stride + row * 4);
                    else
                        at += static_cast<std::size_t>(c * 4);
                    if (at + 4 > target->size)
                        continue;
                    double const value = uniform_value(element_name, shape, c);
                    if (shape.base == 'f') {
                        float const narrowed = static_cast<float>(value);
                        std::memcpy(static_cast<std::uint8_t*>(target->mapped) + at, &narrowed, 4);
                    } else {
                        std::uint32_t const whole = static_cast<std::uint32_t>(value);
                        std::memcpy(static_cast<std::uint8_t*>(target->mapped) + at, &whole, 4);
                    }
                }
            }
        }
    }

    std::uint32_t const buffer_count = 2 + static_cast<std::uint32_t>(block_buffers.size());
    VkDescriptorPoolSize const sizes[] = { { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, buffer_count }, { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, static_cast<std::uint32_t>(std::max(1, program.sampler_bindings)) } };
    VkDescriptorPoolCreateInfo pool_info { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 3, 2, sizes };
    VkDescriptorPool pool = VK_NULL_HANDLE;
    vk.CreateDescriptorPool(m_device, &pool_info, nullptr, &pool);
    VkDescriptorSet sets[3] = {};
    VkDescriptorSetAllocateInfo set_info { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, pool, 3, layouts };
    vk.AllocateDescriptorSets(m_device, &set_info, sets);
    std::vector<VkDescriptorBufferInfo> buffer_infos;
    buffer_infos.push_back({ default_block.buffer, 0, VK_WHOLE_SIZE });
    buffer_infos.push_back({ builtins.buffer, 0, VK_WHOLE_SIZE });
    for (Buffer const& buffer : block_buffers)
        buffer_infos.push_back({ buffer.buffer, 0, VK_WHOLE_SIZE });
    std::vector<VkWriteDescriptorSet> writes;
    auto const write = [&](VkDescriptorSet set, std::uint32_t binding, VkDescriptorType type, VkDescriptorImageInfo const* image, VkDescriptorBufferInfo const* buffer) {
        VkWriteDescriptorSet entry {};
        entry.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        entry.dstSet = set;
        entry.dstBinding = binding;
        entry.descriptorCount = 1;
        entry.descriptorType = type;
        entry.pImageInfo = image;
        entry.pBufferInfo = buffer;
        writes.push_back(entry);
    };
    write(sets[0], 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &buffer_infos[0]);
    write(sets[0], 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &buffer_infos[1]);
    for (std::size_t i = 0; i < images.size(); ++i) {
        if (images[i].sampler == VK_NULL_HANDLE) {
            error = "ours: the program lists no sampler for binding " + std::to_string(i);
            return false;
        }
        write(sets[1], static_cast<std::uint32_t>(i), VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &images[i], nullptr);
    }
    for (std::size_t b = 0; b < program.blocks.size(); ++b)
        write(sets[2], static_cast<std::uint32_t>(program.blocks[b].binding), VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &buffer_infos[2 + b]);
    vk.UpdateDescriptorSets(m_device, static_cast<std::uint32_t>(writes.size()), writes.data(), 0, nullptr);

    VkPipelineShaderStageCreateInfo stages[2] = {};
    for (int i = 0; i < 2; ++i) {
        stages[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[i].stage = i == 0 ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[i].module = modules[i];
        stages[i].pName = "main";
    }
    VkPipelineVertexInputStateCreateInfo input { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr, 0, static_cast<std::uint32_t>(bindings.size()), bindings.data(),
        static_cast<std::uint32_t>(attributes.size()), attributes.data() };
    VkPipelineInputAssemblyStateCreateInfo assembly { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0,
        pair.points ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE };
    // GL's bottom row is the first row in memory, so nothing is turned
    // over; what GL winds counter-clockwise is then clockwise here.
    VkViewport const viewport { 0, 0, picture_size, picture_size, 0, 1 };
    VkRect2D const scissor { { 0, 0 }, { picture_size, picture_size } };
    VkPipelineViewportStateCreateInfo viewport_state { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, &viewport, 1, &scissor };
    VkPipelineRasterizationStateCreateInfo raster {};
    raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.frontFace = VK_FRONT_FACE_CLOCKWISE;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo multisample {};
    multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo depth {};
    depth.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    depth.depthTestEnable = VK_TRUE;
    depth.depthWriteEnable = VK_TRUE;
    depth.depthCompareOp = VK_COMPARE_OP_LESS;
    VkPipelineColorBlendAttachmentState blend_each[draw_buffers] = {};
    for (VkPipelineColorBlendAttachmentState& each : blend_each)
        each.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blend {};
    blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    blend.attachmentCount = draw_buffers;
    blend.pAttachments = blend_each;
    VkGraphicsPipelineCreateInfo pipeline_info {};
    pipeline_info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pipeline_info.stageCount = 2;
    pipeline_info.pStages = stages;
    pipeline_info.pVertexInputState = &input;
    pipeline_info.pInputAssemblyState = &assembly;
    pipeline_info.pViewportState = &viewport_state;
    pipeline_info.pRasterizationState = &raster;
    pipeline_info.pMultisampleState = &multisample;
    pipeline_info.pDepthStencilState = &depth;
    pipeline_info.pColorBlendState = &blend;
    pipeline_info.layout = layout;
    pipeline_info.renderPass = m_pass;
    VkPipeline pipeline = VK_NULL_HANDLE;
    bool good = vk.CreateGraphicsPipelines(m_device, VK_NULL_HANDLE, 1, &pipeline_info, nullptr, &pipeline) == VK_SUCCESS;
    if (!good)
        error = "Vulkan made no pipeline of the modules";

    if (good) {
        run([&] {
            VkClearValue clears[draw_buffers + 1] = {};
            clears[draw_buffers].depthStencil = { 0.75f, 0 };
            VkRenderPassBeginInfo begin { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr, m_pass, m_framebuffer, scissor, draw_buffers + 1, clears };
            vk.CmdBeginRenderPass(m_commands, &begin, VK_SUBPASS_CONTENTS_INLINE);
            vk.CmdBindPipeline(m_commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
            vk.CmdBindDescriptorSets(m_commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 3, sets, 0, nullptr);
            for (std::size_t i = 0; i < vertex_buffers.size(); ++i) {
                VkDeviceSize const zero = 0;
                vk.CmdBindVertexBuffers(m_commands, static_cast<std::uint32_t>(i), 1, &vertex_buffers[i].buffer, &zero);
            }
            vk.CmdBindIndexBuffer(m_commands, indices.buffer, 0, VK_INDEX_TYPE_UINT32);
            vk.CmdDrawIndexed(m_commands, static_cast<std::uint32_t>(vertices.size()), 1, 0, 0, 0);
            vk.CmdEndRenderPass(m_commands);
            for (int i = 0; i < draw_buffers; ++i) {
                VkBufferImageCopy region {};
                region.bufferOffset = static_cast<VkDeviceSize>(i * picture_size * picture_size * 4);
                region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
                region.imageExtent = { picture_size, picture_size, 1 };
                vk.CmdCopyImageToBuffer(m_commands, m_colors[i], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, m_readback.buffer, 1, &region);
            }
        });
        out.assign(static_cast<std::uint8_t*>(m_readback.mapped), static_cast<std::uint8_t*>(m_readback.mapped) + draw_buffers * picture_size * picture_size * 4);
    }

    if (pipeline)
        vk.DestroyPipeline(m_device, pipeline, nullptr);
    vk.DestroyDescriptorPool(m_device, pool, nullptr);
    vk.DestroyPipelineLayout(m_device, layout, nullptr);
    for (VkDescriptorSetLayout const each : layouts)
        vk.DestroyDescriptorSetLayout(m_device, each, nullptr);
    for (VkShaderModule const each : modules)
        vk.DestroyShaderModule(m_device, each, nullptr);
    for (Buffer& buffer : vertex_buffers)
        drop(buffer);
    for (Buffer& buffer : block_buffers)
        drop(buffer);
    drop(default_block);
    drop(builtins);
    drop(indices);
    return good;
}

// ---- The bundles ------------------------------------------------------------

constexpr char const* prelude_300 = "#version 300 es\nprecision highp float;\nprecision highp int;\nprecision highp sampler3D;\nprecision highp sampler2DArray;\n"
                                    "precision highp sampler2DShadow;\nprecision highp samplerCubeShadow;\nprecision highp sampler2DArrayShadow;\n"
                                    "precision highp isampler2D;\nprecision highp isampler3D;\nprecision highp isamplerCube;\nprecision highp isampler2DArray;\n"
                                    "precision highp usampler2D;\nprecision highp usampler3D;\nprecision highp usamplerCube;\nprecision highp usampler2DArray;\n";
constexpr char const* prelude_100 = "precision highp float;\nprecision highp int;\n";

std::vector<Pair> read_bundle(std::string const& path)
{
    std::vector<Pair> pairs;
    std::ifstream file(path);
    bool const es3 = path.substr(path.find_last_of('/') + 1).find("300") != std::string::npos;
    std::string const prelude = es3 ? prelude_300 : prelude_100;
    std::string const plain_vertex = es3
        ? std::string(prelude) + "in vec2 a_position;\nout vec2 v_uv;\nvoid main() { v_uv = a_position * 0.5 + 0.5; gl_Position = vec4(a_position, 0.0, 1.0); }\n"
        : std::string(prelude) + "attribute vec2 a_position;\nvarying vec2 v_uv;\nvoid main() { v_uv = a_position * 0.5 + 0.5; gl_Position = vec4(a_position, 0.0, 1.0); }\n";
    std::string const plain_fragment = es3
        ? std::string(prelude) + "in vec4 v_color;\nout vec4 o_color;\nvoid main() { o_color = v_color; }\n"
        : std::string(prelude) + "varying vec4 v_color;\nvoid main() { gl_FragColor = v_color; }\n";
    // The default precisions go after a shader's own #extension lines,
    // which must come before anything else.
    auto const with_prelude = [&](std::string const& source) {
        std::size_t at = 0;
        while (source.compare(at, 10, "#extension") == 0) {
            at = source.find('\n', at);
            if (at == std::string::npos)
                return source;
            ++at;
        }
        if (!es3)
            return source.substr(0, at) + prelude + source.substr(at);
        std::string const version = "#version 300 es\n";
        return version + source.substr(0, at) + prelude.substr(version.size()) + source.substr(at);
    };
    std::string line;
    std::string* into = nullptr;
    auto const finish = [&]() {
        if (pairs.empty())
            return;
        Pair& pair = pairs.back();
        pair.es3 = es3;
        pair.vertex = pair.vertex.empty() ? plain_vertex : with_prelude(pair.vertex);
        pair.fragment = pair.fragment.empty() ? plain_fragment : with_prelude(pair.fragment);
    };
    while (std::getline(file, line)) {
        if (line.rfind("### ", 0) == 0) {
            finish();
            pairs.emplace_back();
            pairs.back().name = line.substr(4);
            into = nullptr;
        } else if (line.rfind("--- vertex", 0) == 0 && !pairs.empty()) {
            into = &pairs.back().vertex;
        } else if (line.rfind("--- fragment", 0) == 0 && !pairs.empty()) {
            into = &pairs.back().fragment;
        } else if (line.rfind("--- points", 0) == 0 && !pairs.empty()) {
            pairs.back().points = true;
        } else if (line.rfind("--- expect-green", 0) == 0 && !pairs.empty()) {
            pairs.back().expect_green = true;
        } else if (into) {
            *into += line + "\n";
        }
    }
    finish();
    return pairs;
}

void write_ppm(std::string const& path, Pixels const& pixels)
{
    std::ofstream file(path, std::ios::binary);
    file << "P6\n" << picture_size * draw_buffers << " " << picture_size << "\n255\n";
    for (int y = picture_size - 1; y >= 0; --y) {
        for (int buffer = 0; buffer < draw_buffers; ++buffer) {
            for (int x = 0; x < picture_size; ++x) {
                std::size_t const at = static_cast<std::size_t>(((buffer * picture_size + y) * picture_size + x) * 4);
                file.write(reinterpret_cast<char const*>(&pixels[at]), 3);
            }
        }
    }
}

}

int main(int argc, char** argv)
{
    std::string dump;
    std::string export_to;
    std::string only;
    std::vector<std::string> bundles;
    for (int i = 1; i < argc; ++i) {
        std::string const arg = argv[i];
        if (arg == "--dump" && i + 1 < argc)
            dump = argv[++i];
        else if (arg == "--export" && i + 1 < argc)
            export_to = argv[++i];
        else if (arg == "--only" && i + 1 < argc)
            only = argv[++i];
        else
            bundles.push_back(arg);
    }
    std::vector<Pair> pairs;
    for (std::string const& bundle : bundles) {
        std::vector<Pair> const read = read_bundle(bundle);
        pairs.insert(pairs.end(), read.begin(), read.end());
    }
    if (!export_to.empty()) {
        for (Pair const& pair : pairs) {
            std::ofstream(export_to + "/" + pair.name + ".vert") << pair.vertex;
            std::ofstream(export_to + "/" + pair.name + ".frag") << pair.fragment;
        }
        std::printf("%zu pairs written\n", pairs.size());
        return 0;
    }
    std::string error;
    Reference reference;
    if (!reference.start(error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 2;
    }
    Ours ours;
    if (!ours.start(error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 2;
    }
    int matched = 0;
    int differed = 0;
    int same_listing = 0;
    int blank = 0;
    int green = 0;
    for (Pair const& pair : pairs) {
        if (!only.empty() && pair.name != only)
            continue;
        Pixels theirs;
        Pixels mine;
        std::string their_error;
        std::string my_error;
        std::vector<std::string> their_listing;
        std::vector<std::string> my_listing;
        std::uint32_t written = 0;
        bool const my_ok = ours.draw(pair, mine, my_error, my_listing, written);
        if (pair.expect_green) {
            int wrong = 0;
            for (std::size_t i = 0; my_ok && i < static_cast<std::size_t>(picture_size * picture_size * 4); i += 4)
                wrong += !(mine[i] == 0 && mine[i + 1] == 255 && mine[i + 2] == 0 && mine[i + 3] == 255);
            if (my_ok && wrong == 0) {
                ++matched;
                ++green;
                std::printf("ok    %s  (green, as it must be)\n", pair.name.c_str());
            } else {
                ++differed;
                std::printf("FAIL  %s  %d pixels are not green %s\n", pair.name.c_str(), wrong, my_error.c_str());
            }
            continue;
        }
        bool const their_ok = reference.draw(pair, theirs, their_error, their_listing);
        if (!their_ok || !my_ok) {
            ++differed;
            std::printf("FAIL  %s\n      %s%s\n", pair.name.c_str(), their_error.c_str(), my_error.c_str());
            continue;
        }
        int worst = 0;
        int count = 0;
        bool any_drawn = false;
        for (std::size_t i = 0; i < theirs.size(); ++i) {
            if (!(written & (1u << (i / static_cast<std::size_t>(picture_size * picture_size * 4)))))
                continue;
            int const difference = std::abs(static_cast<int>(theirs[i]) - static_cast<int>(mine[i]));
            worst = std::max(worst, difference);
            if (difference > 1)
                ++count;
            any_drawn = any_drawn || theirs[i] != 0;
        }
        std::sort(their_listing.begin(), their_listing.end());
        std::sort(my_listing.begin(), my_listing.end());
        bool const listing_same = their_listing == my_listing;
        if (listing_same)
            ++same_listing;
        if (!any_drawn)
            ++blank;
        if (count == 0) {
            ++matched;
            std::printf("ok    %s%s%s\n", pair.name.c_str(), listing_same ? "" : "  (lists differ)", any_drawn ? "" : "  (NOTHING DRAWN)");
        } else {
            ++differed;
            std::printf("FAIL  %s  %d channels differ by more than 1, the worst by %d\n", pair.name.c_str(), count, worst);
            if (!dump.empty()) {
                write_ppm(dump + "/" + pair.name + ".theirs.ppm", theirs);
                write_ppm(dump + "/" + pair.name + ".ours.ppm", mine);
            }
        }
        if (!listing_same && !dump.empty()) {
            std::ofstream listing(dump + "/" + pair.name + ".lists.txt");
            listing << "OpenGL ES:\n";
            for (std::string const& entry : their_listing)
                listing << "  " << entry << "\n";
            listing << "ours:\n";
            for (std::string const& entry : my_listing)
                listing << "  " << entry << "\n";
        }
    }
    std::printf("%d pairs: %d match (%d against OpenGL ES within 1/255 in every channel, %d that must be green), %d do not; "
                "%d have the same attributes and uniforms listed by both; %d drew nothing\n",
        matched + differed, matched, matched - green, green, differed, same_listing, blank);
    // The pictures and buffers made at the start live as long as the
    // process: it ends here without taking the device down around them.
    std::fflush(stdout);
    std::_Exit(differed == 0 ? 0 : 1);
}
