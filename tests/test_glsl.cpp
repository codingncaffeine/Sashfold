#include "Test.h"

#include "gpu/glsl/Compiler.h"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <set>
#include <string>
#include <vector>

// The shading language compiler without a GPU: what compiles and what does
// not, with the line the log names; what WebGL adds to the language's own
// rules; the values of constant expressions; what a linked program says of
// its attributes, uniforms, blocks and outputs, the uniforms' places held to
// std140 worked out by hand; that every module written is well-formed
// SPIR-V in its structure; and that garbage is answered in bounded time.
//
// tools/glsl-validate.sh runs this with SASHFOLD_GLSL_DUMP set, which makes
// it write every module it links to that folder for spirv-val to judge;
// tools/glsl-exec.sh is what holds the modules' arithmetic to a real GPU
// API's.

using namespace sashfold;
using namespace sashfold::gpu::glsl;

namespace {

constexpr GlType gl_float = 0x1406;
constexpr GlType gl_int = 0x1404;
constexpr GlType gl_uint = 0x1405;
constexpr GlType gl_bool = 0x8B56;
constexpr GlType gl_vec2 = 0x8B50;
constexpr GlType gl_vec3 = 0x8B51;
constexpr GlType gl_vec4 = 0x8B52;
constexpr GlType gl_ivec2 = 0x8B53;
constexpr GlType gl_bvec2 = 0x8B57;
constexpr GlType gl_mat2 = 0x8B5A;
constexpr GlType gl_mat3 = 0x8B5B;
constexpr GlType gl_mat4 = 0x8B5C;
constexpr GlType gl_mat2x3 = 0x8B65;
constexpr GlType gl_sampler_2d = 0x8B5E;
constexpr GlType gl_sampler_cube = 0x8B60;
constexpr GlType gl_sampler_3d = 0x8B5F;

// Every source the test compiles, kept for the garbage made of them later.
std::vector<std::pair<Stage, std::string>> g_sources;
int g_modules = 0;

Options options_for(std::string const& source)
{
    Options options;
    if (source.rfind("#version 300 es", 0) == 0)
        options.language = Language::WebGL2;
    return options;
}

Compiled compiled(Stage stage, std::string const& source, Options const& options)
{
    g_sources.emplace_back(stage, source);
    return compile(stage, source, options);
}

Compiled compiled(Stage stage, std::string const& source)
{
    return compiled(stage, source, options_for(source));
}

bool compiles(Stage stage, std::string const& source)
{
    Compiled const result = compiled(stage, source);
    if (!result.ok())
        std::cerr << "      " << result.log;
    return result.ok();
}

// Refused, with the log's first error on the line given.
bool fails_at(Stage stage, std::string const& source, int line, Options const* options = nullptr)
{
    Compiled const result = compiled(stage, source, options ? *options : options_for(source));
    if (result.ok()) {
        std::cerr << "      compiled, and should not have:\n" << source << "\n";
        return false;
    }
    std::string const wanted = "ERROR: 0:" + std::to_string(line) + ":";
    std::size_t const first = result.log.find("ERROR:");
    if (first == std::string::npos || result.log.compare(first, wanted.size(), wanted) != 0) {
        std::cerr << "      the log does not begin with " << wanted << "\n      " << result.log;
        return false;
    }
    return true;
}

// The structure of a module: its header, every instruction whole, every
// function ended, every block ended by a branch that goes to a block of
// the same function.
bool well_formed(std::vector<std::uint32_t> const& words)
{
    if (words.size() < 5 || words[0] != 0x07230203 || words[1] != 0x00010000 || words[3] == 0)
        return false;
    std::set<std::uint32_t> labels;
    std::vector<std::uint32_t> targets;
    bool in_function = false;
    bool in_block = false;
    int entry_points = 0;
    for (std::size_t at = 5; at < words.size();) {
        std::uint32_t const count = words[at] >> 16;
        std::uint32_t const op = words[at] & 0xffff;
        if (count == 0 || at + count > words.size())
            return false;
        for (std::uint32_t i = 1; i < count && op != 15 && op != 5 && op != 11 && op != 43 && op != 251 && op != 12 && op != 71 && op != 72; ++i) {
            // Outside names, constants, decorations and the like every
            // operand that is an id is below the bound; literals are
            // small too, so the bound is held loosely here.
            if (op >= 126 && op <= 200 && words[at + i] >= words[3])
                return false;
        }
        switch (op) {
        case 15:
            ++entry_points;
            break;
        case 54:
            if (in_function)
                return false;
            in_function = true;
            labels.clear();
            targets.clear();
            break;
        case 56:
            if (!in_function || in_block)
                return false;
            for (std::uint32_t const target : targets) {
                if (!labels.count(target))
                    return false;
            }
            in_function = false;
            break;
        case 248:
            if (!in_function || in_block || !labels.insert(words[at + 1]).second)
                return false;
            in_block = true;
            break;
        case 249:
            targets.push_back(words[at + 1]);
            in_block = false;
            break;
        case 250:
            targets.push_back(words[at + 2]);
            targets.push_back(words[at + 3]);
            in_block = false;
            break;
        case 251:
            targets.push_back(words[at + 2]);
            for (std::uint32_t i = 4; i < count; i += 2)
                targets.push_back(words[at + i]);
            in_block = false;
            break;
        case 252:
        case 253:
        case 254:
        case 255:
            if (!in_block)
                return false;
            in_block = false;
            break;
        case 246:
        case 247:
            targets.push_back(words[at + 1]);
            break;
        default:
            // Everything else in a function is inside a block.
            if (in_function && !in_block && op != 55 && op != 59)
                return false;
            break;
        }
        at += count;
    }
    return !in_function && entry_points == 1;
}

void dump(Program const& program)
{
    ++g_modules;
    char const* folder = std::getenv("SASHFOLD_GLSL_DUMP");
    if (!folder)
        return;
    for (int i = 0; i < 2; ++i) {
        std::vector<std::uint32_t> const& words = i == 0 ? program.vertex : program.fragment;
        std::ofstream file(std::string(folder) + "/test-" + std::to_string(g_modules) + (i == 0 ? ".vert.spv" : ".frag.spv"), std::ios::binary);
        file.write(reinterpret_cast<char const*>(words.data()), static_cast<std::streamsize>(words.size() * sizeof(std::uint32_t)));
    }
}

Program linked(std::string const& vertex, std::string const& fragment, LinkOptions const& link_options = {}, Options const* given = nullptr)
{
    Options const options = given ? *given : options_for(vertex);
    Compiled const v = compiled(Stage::Vertex, vertex, options);
    Compiled const f = compiled(Stage::Fragment, fragment, options);
    if (!v.ok() || !f.ok()) {
        Program failed;
        failed.log = "did not compile: " + v.log + f.log;
        return failed;
    }
    Program program = link(*v.shader, *f.shader, link_options);
    if (program.ok) {
        CHECK(well_formed(program.vertex));
        CHECK(well_formed(program.fragment));
        dump(program);
    }
    return program;
}

Program linked_ok(std::string const& vertex, std::string const& fragment, LinkOptions const& link_options = {}, Options const* given = nullptr)
{
    Program program = linked(vertex, fragment, link_options, given);
    if (!program.ok)
        std::cerr << "      " << program.log << "\n";
    CHECK(program.ok);
    return program;
}

Uniform const* uniform_named(Program const& program, std::string const& name)
{
    for (Uniform const& uniform : program.uniforms) {
        if (uniform.name == name)
            return &uniform;
    }
    return nullptr;
}

bool uniform_is(Program const& program, std::string const& name, GlType type, int size, int offset, int array_stride = 0, int matrix_stride = 0)
{
    Uniform const* uniform = uniform_named(program, name);
    if (!uniform) {
        std::cerr << "      no uniform " << name << "\n";
        return false;
    }
    bool const good = uniform->type == type && uniform->size == size && uniform->offset == offset && uniform->array_stride == array_stride && uniform->matrix_stride == matrix_stride;
    if (!good)
        std::cerr << "      " << name << ": type " << uniform->type << " size " << uniform->size << " offset " << uniform->offset << " strides " << uniform->array_stride << ", " << uniform->matrix_stride << "\n";
    return good;
}

char const* const plain_vertex = "attribute vec2 a_position;\nvoid main() { gl_Position = vec4(a_position, 0.0, 1.0); }\n";
char const* const plain_fragment = "precision mediump float;\nvoid main() { gl_FragColor = vec4(1.0); }\n";
char const* const plain_vertex_300 = "#version 300 es\nin vec2 a_position;\nvoid main() { gl_Position = vec4(a_position, 0.0, 1.0); }\n";
char const* const plain_fragment_300 = "#version 300 es\nprecision mediump float;\nout vec4 o_color;\nvoid main() { o_color = vec4(1.0); }\n";

// The value of a constant expression that is a whole number, read back as
// the size of a uniform array declared with it. -1 when it does not compile.
int folded(std::string const& expression, bool es3 = false, std::string const& before = "")
{
    std::string fragment = es3 ? "#version 300 es\nprecision highp float;\nprecision highp int;\nout vec4 o_color;\n" : "precision highp float;\nprecision highp int;\n";
    fragment += before + "\nconst int probe = int(" + expression + ");\nuniform float u_probe[probe];\nvoid main() { ";
    fragment += es3 ? "o_color" : "gl_FragColor";
    fragment += " = vec4(u_probe[0]); }\n";
    Program const program = linked(es3 ? plain_vertex_300 : plain_vertex, fragment);
    if (!program.ok) {
        std::cerr << "      " << expression << ": " << program.log << "\n";
        return -1;
    }
    Uniform const* uniform = uniform_named(program, "u_probe[0]");
    return uniform ? uniform->size : -1;
}

void test_constant_folding()
{
    CHECK_EQ(folded("2 + 3 * 4"), 14);
    CHECK_EQ(folded("(7 - 10) / 2 + 5"), 4);
    CHECK_EQ(folded("7 / 2"), 3);
    CHECK_EQ(folded("-(-3)"), 3);
    CHECK_EQ(folded("int(2.9)"), 2);
    CHECK_EQ(folded("int(-2.9) + 5"), 3);
    CHECK_EQ(folded("int(true) + 1"), 2);
    CHECK_EQ(folded("floor(3.7)"), 3);
    CHECK_EQ(folded("ceil(3.2)"), 4);
    CHECK_EQ(folded("abs(-6.0)"), 6);
    CHECK_EQ(folded("sign(-3.0) + 5.0"), 4);
    CHECK_EQ(folded("fract(2.75) * 8.0"), 6);
    CHECK_EQ(folded("mod(7.0, 3.0)"), 1);
    CHECK_EQ(folded("min(3.0, 5.0) + max(3.0, 5.0)"), 8);
    CHECK_EQ(folded("clamp(9.0, 1.0, 4.0)"), 4);
    CHECK_EQ(folded("mix(2.0, 6.0, 0.5)"), 4);
    CHECK_EQ(folded("step(0.5, 0.7) + 1.0"), 2);
    CHECK_EQ(folded("smoothstep(0.0, 1.0, 0.5) * 10.0"), 5);
    CHECK_EQ(folded("pow(2.0, 5.0)"), 32);
    CHECK_EQ(folded("sqrt(49.0)"), 7);
    CHECK_EQ(folded("inversesqrt(0.25)"), 2);
    CHECK_EQ(folded("exp2(4.0)"), 16);
    CHECK_EQ(folded("log2(8.0) + 0.5"), 3);
    CHECK_EQ(folded("exp(0.0) + log(1.0) + 2.0"), 3);
    CHECK_EQ(folded("length(vec2(3.0, 4.0))"), 5);
    CHECK_EQ(folded("dot(vec3(1.0, 2.0, 3.0), vec3(4.0, 5.0, 6.0))"), 32);
    CHECK_EQ(folded("cross(vec3(1.0, 0.0, 0.0), vec3(0.0, 1.0, 0.0)).z + 1.0"), 2);
    CHECK_EQ(folded("distance(vec2(1.0, 1.0), vec2(4.0, 5.0))"), 5);
    CHECK_EQ(folded("normalize(vec2(0.0, 9.0)).y + 2.0"), 3);
    CHECK_EQ(folded("reflect(vec2(1.0, -1.0), vec2(0.0, 1.0)).y + 2.0"), 3);
    CHECK_EQ(folded("faceforward(vec2(0.0, 2.0), vec2(0.0, 1.0), vec2(0.0, 1.0)).y + 5.0"), 3);
    CHECK_EQ(folded("radians(180.0)"), 3);
    CHECK_EQ(folded("degrees(3.14159265) + 0.5"), 180);
    CHECK_EQ(folded("sin(0.0) + cos(0.0) + 1.0"), 2);
    CHECK_EQ(folded("tan(0.0) + asin(0.0) + acos(1.0) + atan(0.0) + atan(0.0, 1.0) + 4.0"), 4);
    CHECK_EQ(folded("vec3(1.0, 2.0, 3.0).zyx.x"), 3);
    CHECK_EQ(folded("vec4(vec2(1.0, 2.0), vec2(3.0, 4.0)).w"), 4);
    CHECK_EQ(folded("vec3(7.0).y"), 7);
    CHECK_EQ(folded("mat2(1.0, 2.0, 3.0, 4.0)[1][0]"), 3);
    CHECK_EQ(folded("mat3(5.0)[1][1] + mat3(5.0)[1][0]"), 5);
    CHECK_EQ(folded("(mat2(1.0, 2.0, 3.0, 4.0) * vec2(1.0, 1.0)).x"), 4);
    CHECK_EQ(folded("(vec2(1.0, 1.0) * mat2(1.0, 2.0, 3.0, 4.0)).y"), 7);
    CHECK_EQ(folded("(mat2(1.0, 2.0, 3.0, 4.0) * mat2(1.0, 0.0, 0.0, 2.0))[1][1]"), 8);
    CHECK_EQ(folded("(mat2(1.0, 2.0, 3.0, 4.0) * 2.0 + 1.0)[0][1]"), 5);
    CHECK_EQ(folded("matrixCompMult(mat2(2.0), mat2(3.0))[0][0]"), 6);
    CHECK_EQ(folded("ivec2(3, 4).y * 2"), 8);
    CHECK_EQ(folded("(ivec3(1, 2, 3) * 2 + ivec3(1)).z"), 7);
    CHECK_EQ(folded("int(any(bvec2(false, true))) + int(all(bvec2(false, true))) + 1"), 2);
    CHECK_EQ(folded("int(lessThan(vec2(1.0, 5.0), vec2(2.0, 3.0)).x) + int(not(bvec2(true, false)).y) + 1"), 3);
    CHECK_EQ(folded("int(equal(ivec2(1, 2), ivec2(1, 3)).x) + int(notEqual(ivec2(1, 2), ivec2(1, 3)).y) + int(greaterThanEqual(vec2(1.0), vec2(1.0)).x)"), 3);
    CHECK_EQ(folded("true ? 5 : 9"), 5);
    CHECK_EQ(folded("(3 > 2 && 2 >= 2 || false) ? 4 : 1"), 4);
    CHECK_EQ(folded("(true ^^ false) && !(1 == 2) && (vec2(1.0) == vec2(1.0)) && (mat2(1.0) != mat2(2.0)) ? 6 : 1"), 6);
    CHECK_EQ(folded("1.5e1"), 15);
    CHECK_EQ(folded(".5 * 10.0"), 5);
    CHECK_EQ(folded("0x10 + 010 + 10"), 34);
    CHECK_EQ(folded("(1, 2, 7)"), 7);
    CHECK_EQ(folded("gl_MaxDrawBuffers + 2"), 3);
    CHECK_EQ(folded("gl_MaxVertexAttribs"), 16);
    CHECK_EQ(folded("pair.a + int(pair.b.y) + other.a", false, "struct Pair { int a; vec2 b; };\nconst Pair pair = Pair(2, vec2(1.0, 3.0));\nconst Pair other = pair;"), 7);
    CHECK_EQ(folded("ADD(TWO, 3) * TWO", false, "#define TWO 2\n#define ADD(a, b) ((a) + (b))"), 10);
    CHECK_EQ(folded("__LINE__"), 4);
    // The line after #line is the line it names; a macro's own __LINE__ is
    // the line its call ends on, an argument's the line it is written on.
    CHECK_EQ(folded("__LINE__ - 230 + __FILE__", false, "#line 234 10"), 14);
    CHECK_EQ(folded("__LINE__", false, "#line (2 + 3) * 4"), 20);
    CHECK_EQ(folded("lines.x + lines.y * 3 + lines.z * 5 + lines.w * 7", false, "#define BBB __LINE__, /*\n*/ __LINE__\n#define AAA(a,b) BBB, a, b\nconst ivec4 lines = ivec4(AAA(__LINE__,\n__LINE__\n));"), 111);
    CHECK_EQ(folded("__VERSION__ / 10 + __FILE__ + GL_ES"), 11);

    // GLSL ES 3.00's own.
    CHECK_EQ(folded("7 % 3", true), 1);
    CHECK_EQ(folded("1 << 4 | 3", true), 19);
    CHECK_EQ(folded("0xFF & ~0xF0", true), 15);
    CHECK_EQ(folded("5 ^ 3", true), 6);
    CHECK_EQ(folded("(1 << 3) >> 1", true), 4);
    CHECK_EQ(folded("~0u >> 30u", true), 3);
    CHECK_EQ(folded("int(3u) + 1", true), 4);
    CHECK_EQ(folded("5u / 2u + 7u % 4u", true), 5);
    CHECK_EQ(folded("trunc(-2.7) + 5.0", true), 3);
    CHECK_EQ(folded("round(2.6)", true), 3);
    CHECK_EQ(folded("roundEven(2.5)", true), 2);
    CHECK_EQ(folded("roundEven(3.5)", true), 4);
    CHECK_EQ(folded("sinh(0.0) + cosh(0.0) + tanh(0.0) + asinh(0.0) + acosh(1.0) + atanh(0.0)", true), 1);
    CHECK_EQ(folded("determinant(mat2(1.0, 2.0, 3.0, 4.0)) + 5.0", true), 3);
    CHECK_EQ(folded("determinant(mat3(2.0)) + determinant(mat4(1.0, 0.0, 0.0, 0.0, 0.0, 2.0, 0.0, 0.0, 0.0, 0.0, 3.0, 0.0, 0.0, 0.0, 0.0, 1.0))", true), 14);
    CHECK_EQ(folded("inverse(mat2(2.0, 0.0, 0.0, 4.0))[1][1] * 8.0", true), 2);
    CHECK_EQ(folded("(inverse(mat3(1.0, 0.0, 0.0, 0.0, 2.0, 0.0, 3.0, 0.0, 4.0)) * vec3(3.0, 2.0, 8.0)).z + (inverse(mat4(2.0)) * vec4(4.0)).w", true), 4);
    CHECK_EQ(folded("transpose(mat2x3(1.0, 2.0, 3.0, 4.0, 5.0, 6.0))[2][1]", true), 6);
    CHECK_EQ(folded("outerProduct(vec2(2.0, 3.0), vec2(4.0, 5.0))[1][0]", true), 10);
    CHECK_EQ(folded("float[3](1.0, 2.0, 3.0).length()", true), 3);
    CHECK_EQ(folded("float[3](1.0, 2.0, 3.0)[2]", true), 3);
    CHECK_EQ(folded("table[3] + table.length()", true, "const int table[4] = int[](1, 2, 3, 4);"), 8);
    CHECK_EQ(folded("packUnorm2x16(vec2(1.0, 0.0)) >> 12u", true), 15);
    CHECK_EQ(folded("unpackUnorm2x16(65535u).x + unpackSnorm2x16(packSnorm2x16(vec2(-1.0, 1.0))).y", true), 2);
    CHECK_EQ(folded("unpackHalf2x16(packHalf2x16(vec2(3.0, 0.5))).x", true), 3);
    CHECK_EQ(folded("floatBitsToUint(1.0) >> 28u", true), 3);
    CHECK_EQ(folded("uintBitsToFloat(0x40400000u) + intBitsToFloat(floatBitsToInt(2.0))", true), 5);
    CHECK_EQ(folded("min(3, 9) + int(max(2u, 7u))", true), 10);
    CHECK_EQ(folded("clamp(-5, 0, 3) + 1 + int(clamp(9u, 1u, 4u))", true), 5);
    CHECK_EQ(folded("abs(-4) + sign(-9)", true), 3);
    CHECK_EQ(folded("mix(1.0, 9.0, true)", true), 9);
    CHECK_EQ(folded("int(isnan(0.0)) + int(isinf(1.0)) + 1", true), 1);
    CHECK_EQ(folded("mat3(mat2(5.0))[2][2] + mat3(mat2(5.0))[1][1]", true), 6);
    CHECK_EQ(folded("mat2x3(7.0)[1][1] + mat2(mat4(3.0))[0][0]", true), 10);
    CHECK_EQ(folded("1.5f * 2.0F", true), 3);
    CHECK_EQ(folded("(S(float[2](1.0, 2.0), 3) == S(float[2](1.0, 2.0), 3)) ? S(float[2](1.0, 4.0), 3).values[1] : 0.0", true, "struct S { float values[2]; int n; };"), 4);
    CHECK_EQ(folded("gl_MaxDrawBuffers + gl_MaxProgramTexelOffset - gl_MinProgramTexelOffset", true), 23);
}

void test_language()
{
    // What must compile.
    CHECK(compiles(Stage::Vertex, plain_vertex));
    CHECK(compiles(Stage::Fragment, plain_fragment));
    CHECK(compiles(Stage::Vertex, plain_vertex_300));
    CHECK(compiles(Stage::Fragment, plain_fragment_300));
    CHECK(compiles(Stage::Fragment, "#version 100\nprecision mediump float;\nvoid main() { gl_FragColor = vec4(0.0); }\n"));
    CHECK(compiles(Stage::Fragment, "\n// a comment\n/* another */ #version 100\nprecision mediump float;\nvoid main() { gl_FragColor = vec4(0.0); }\n"));
    CHECK(compiles(Stage::Vertex, "void main() { float , a; struct S { int n; }; S s, t; gl_Position = vec4(a); }\n"));
    CHECK(compiles(Stage::Vertex, "float f(float x);\nvoid main() { gl_Position = vec4(f(1.0)); }\nfloat f(float x) { return x; }\n"));
    CHECK(compiles(Stage::Vertex, "void main() { mat3 m = mat3(mat4(1.0)); gl_Position = vec4(m[0], 1.0); }\n"));
    CHECK(compiles(Stage::Vertex, "float sin(vec2 a, int b) { return 1.0; }\nvoid main() { gl_Position = vec4(sin(vec2(0.0), 1) + sin(0.5)); }\n"));
    CHECK(compiles(Stage::Vertex, "#define SPLIT 1.0 + \\\n 2.0\nvoid main() { gl_Position = vec4(SPLIT); }\n"));
    CHECK(compiles(Stage::Fragment, "precision mediump float;\nuniform float u;\nfloat g = u * 2.0;\nvoid main() { gl_FragColor = vec4(g); }\n"));
    CHECK(compiles(Stage::Fragment, "precision mediump float;\nvarying vec4 foo__bar;\nvoid main() { gl_FragColor = foo__bar; }\n"));
    CHECK(!compiled(Stage::Fragment, "precision mediump float;\n#define UNUSED $ @ ` \" '\nvoid main() { gl_FragColor = vec4(1.0); /* caf\xc3\xa9 */ }\n").ok());
    CHECK(compiles(Stage::Fragment, "precision mediump float;\nvoid main() { gl_FragColor = vec4(1.0); /* caf\xc3\xa9 \" $ */ }\n"));
    CHECK(compiles(Stage::Fragment, "#version 300 es\nprecision mediump float;\nout vec4 c;\nvoid main() { switch (1) { case 1: int; } c = vec4(1.0); }\n"));
    CHECK(compiles(Stage::Fragment, "#version 300 es\nprecision mediump float;\nlayout(location = 1) out vec4 a;\nlayout(location = 0) out vec4 b;\nvoid main() { a = b = vec4(1.0); }\n"));
    CHECK(compiles(Stage::Vertex, "#version 300 es\nlayout(std140, row_major) uniform;\nuniform B { mat4 m; } b[2];\nvoid main() { gl_Position = b[1].m[0]; }\n"));
    CHECK(compiles(Stage::Vertex, "#version 300 es\n#define JOIN(a, b) a ## b\nvoid main() { float JOIN(va, lue) = 1.0; gl_Position = vec4(value); }\n"));

    // The language's own rules, each with the line the log names.
    CHECK(fails_at(Stage::Vertex, "void main() {\n  gl_Position = vec4(1.0)\n}\n", 3));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  float x = 1;\n}\n", 2));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  int x = 1.0 + 2;\n}\n", 2));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  undeclared = 1.0;\n}\n", 2));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  vec3 v = vec3(1.0, 2.0);\n}\n", 2));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  vec2 v = vec2(1.0, 2.0, 3.0);\n}\n", 2));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  vec2 v = vec2(1.0).xyz;\n}\n", 2));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  vec2 v;\n  v.xx = vec2(1.0);\n}\n", 3));
    CHECK(fails_at(Stage::Vertex, "uniform float u;\nvoid main() {\n  u = 1.0;\n}\n", 3));
    CHECK(fails_at(Stage::Vertex, "attribute float a;\nvoid main() {\n  a += 1.0;\n}\n", 3));
    CHECK(fails_at(Stage::Vertex, "const float c = 1.0;\nvoid main() {\n  c++;\n}\n", 3));
    CHECK(fails_at(Stage::Vertex, "void f(const float x) {\n  x = 1.0;\n}\nvoid main() { }\n", 2));
    CHECK(fails_at(Stage::Vertex, "void f(out float x) { x = 1.0; }\nvoid main() {\n  f(2.0);\n}\n", 3));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  float a[3];\n  a[3] = 1.0;\n}\n", 3));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  float a[3];\n  a[-1] = 1.0;\n}\n", 3));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  float a[0];\n}\n", 2));
    CHECK(fails_at(Stage::Vertex, "uniform int n;\nvoid main() {\n  float a[n];\n}\n", 3));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  float a[2], b[2];\n  a = b;\n}\n", 3));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  float a[2], b[2];\n  bool c = a == b;\n}\n", 3));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  if (1) { }\n}\n", 2));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  float x = true ? 1.0 : 2;\n}\n", 2));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  bool b = 1.0 < vec2(2.0);\n}\n", 2));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  int i = 5 % 2;\n}\n", 2));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  int i = 5 << 2;\n}\n", 2));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  float f = 1.0f;\n}\n", 2));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  int i = 1u;\n}\n", 2));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  break;\n}\n", 2));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  discard;\n}\n", 2));
    CHECK(fails_at(Stage::Vertex, "float f() {\n  return;\n}\nvoid main() { }\n", 2));
    CHECK(fails_at(Stage::Vertex, "void f() {\n  return 1.0;\n}\nvoid main() { }\n", 2));
    CHECK(fails_at(Stage::Vertex, "float f() {\n}\nvoid main() { }\n", 1));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  float x;\n  float x;\n}\n", 3));
    CHECK(fails_at(Stage::Vertex, "void f(float x) {\n  float x;\n}\nvoid main() { }\n", 2));
    CHECK(fails_at(Stage::Vertex, "float f(float x) { return x; }\nint f(float x) { return 1; }\nvoid main() { }\n", 2));
    CHECK(fails_at(Stage::Vertex, "float f(float x) { return x; }\nfloat f(float y) { return y; }\nvoid main() { }\n", 2));
    CHECK(fails_at(Stage::Vertex, "float f(float x);\nfloat f(float x);\nvoid main() { }\n", 2));
    CHECK(fails_at(Stage::Vertex, "float f(float x);\nfloat f(const float x) { return x; }\nvoid main() { }\n", 2));
    CHECK(fails_at(Stage::Vertex, "float sin(float x) { return x; }\nvoid main() { }\n", 1));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  float y = f(1.0);\n}\nfloat f(float x) { return x; }\n", 2));
    CHECK(fails_at(Stage::Vertex, "float f(float x);\nvoid main() {\n  gl_Position = vec4(f(1.0));\n}\n", 2));
    CHECK(fails_at(Stage::Vertex, "void main(int x) { }\n", 1));
    CHECK(fails_at(Stage::Vertex, "int main() { return 1; }\n", 1));
    CHECK(fails_at(Stage::Vertex, "void f() { }\n", 2));
    CHECK(fails_at(Stage::Vertex, "struct S { float x; };\nstruct S { int y; };\nvoid main() { }\n", 2));
    CHECK(fails_at(Stage::Vertex, "struct S { float x; float x; };\nvoid main() { }\n", 1));
    CHECK(fails_at(Stage::Vertex, "struct S { struct T { int n; } t; };\nvoid main() { }\n", 1));
    CHECK(fails_at(Stage::Vertex, "struct S { };\nvoid main() { }\n", 1));
    CHECK(fails_at(Stage::Vertex, "struct S { float x; };\nvoid main() {\n  S s = S(1.0, 2.0);\n}\n", 3));
    CHECK(fails_at(Stage::Vertex, "struct S { float x; };\nvoid main() {\n  S s; float y = s.z;\n}\n", 3));
    CHECK(fails_at(Stage::Vertex, "uniform sampler2D s;\nvoid main() {\n  sampler2D t = s;\n}\n", 3));
    CHECK(fails_at(Stage::Vertex, "uniform sampler2D s;\nvoid main() {\n  gl_Position = vec4(s == s);\n}\n", 3));
    CHECK(fails_at(Stage::Vertex, "attribute int a;\nvoid main() { }\n", 1));
    CHECK(fails_at(Stage::Vertex, "attribute vec4 a[2];\nvoid main() { }\n", 1));
    CHECK(fails_at(Stage::Vertex, "varying int v;\nvoid main() { }\n", 1));
    CHECK(fails_at(Stage::Vertex, "uniform float u = 1.0;\nvoid main() { }\n", 1));
    CHECK(fails_at(Stage::Vertex, "const float c;\nvoid main() { }\n", 1));
    CHECK(fails_at(Stage::Vertex, "uniform float u;\nconst float c = u;\nvoid main() { }\n", 2));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  void v;\n}\n", 2));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  float for = 1.0;\n}\n", 2));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  float gl_Thing = 1.0;\n}\n", 2));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  float sizeof;\n}\n", 2));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  gl_FragColor = vec4(1.0);\n}\n", 2));
    CHECK(fails_at(Stage::Fragment, "precision mediump float;\nvoid main() {\n  gl_Position = vec4(1.0);\n}\n", 3));
    CHECK(fails_at(Stage::Fragment, "precision mediump float;\nvoid main() {\n  gl_FragCoord = vec4(1.0);\n}\n", 3));
    CHECK(fails_at(Stage::Fragment, "precision mediump float;\nvoid main() {\n  gl_FragColor = vec4(1.0);\n  gl_FragData[0] = vec4(1.0);\n}\n", 6));
    CHECK(fails_at(Stage::Fragment, "precision mediump float;\nvoid main() {\n  gl_FragData[1] = vec4(1.0);\n}\n", 3));
    CHECK(fails_at(Stage::Fragment, "precision mediump float;\nvoid main() {\n  float d = dFdx(1.0);\n}\n", 3));
    CHECK(fails_at(Stage::Fragment, "precision mediump float;\nuniform sampler2D s;\nvoid main() {\n  gl_FragColor = texture2DLod(s, vec2(0.0), 0.0);\n}\n", 4));
    CHECK(fails_at(Stage::Vertex, "uniform sampler2D s;\nvoid main() {\n  gl_Position = texture2D(s, vec2(0.0), 1.0);\n}\n", 3));
    CHECK(fails_at(Stage::Vertex, "uniform sampler2D s;\nvoid main() {\n  gl_Position = texture(s, vec2(0.0));\n}\n", 3));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  gl_Position = vec4(1.0;\n}\n", 2));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  gl_Position = vec4(1.0);\n", 3));
    CHECK(fails_at(Stage::Vertex, "void main() { }\n}\n", 2));
    CHECK(fails_at(Stage::Vertex, "void main() { }\n/* never closed\n", 2));

    // The preprocessor's.
    CHECK(fails_at(Stage::Vertex, "#error stop here\nvoid main() { }\n", 1));
    CHECK(fails_at(Stage::Vertex, "#if 1\nvoid main() { }\n", 3));
    CHECK(fails_at(Stage::Vertex, "#endif\nvoid main() { }\n", 1));
    CHECK(fails_at(Stage::Vertex, "#else\nvoid main() { }\n", 1));
    CHECK(fails_at(Stage::Vertex, "#if 1\n#else\n#else\n#endif\nvoid main() { }\n", 3));
    CHECK(fails_at(Stage::Vertex, "#if UNDEFINED\n#endif\nvoid main() { }\n", 1));
    CHECK(fails_at(Stage::Vertex, "#if 1 / 0\n#endif\nvoid main() { }\n", 1));
    CHECK(fails_at(Stage::Vertex, "#if 1 +\n#endif\nvoid main() { }\n", 1));
    CHECK(fails_at(Stage::Vertex, "#define A 1\n#define A 2\nvoid main() { }\n", 2));
    CHECK(fails_at(Stage::Vertex, "#define GL_THING 1\nvoid main() { }\n", 1));
    CHECK(fails_at(Stage::Vertex, "#define __LINE__ 1\nvoid main() { }\n", 1));
    CHECK(fails_at(Stage::Vertex, "#undef GL_ES\nvoid main() { }\n", 1));
    CHECK(fails_at(Stage::Vertex, "#define F(a, a) a\nvoid main() { }\n", 1));
    CHECK(fails_at(Stage::Vertex, "#define F(a) a\nvoid main() {\n  float x = F(1.0, 2.0);\n}\n", 3));
    CHECK(fails_at(Stage::Vertex, "#bogus\nvoid main() { }\n", 1));
    CHECK(fails_at(Stage::Vertex, "void main() { }\n#version 100\n", 2));
    CHECK(fails_at(Stage::Vertex, "#version 110\nvoid main() { }\n", 1));
    CHECK(fails_at(Stage::Vertex, "#version 300\nvoid main() { }\n", 1));
    {
        // GLSL ES 3.00 is a WebGL 2 context's.
        Options const one;
        CHECK(fails_at(Stage::Vertex, "#version 300 es\nvoid main() { }\n", 1, &one));
    }
    CHECK(fails_at(Stage::Vertex, "#extension GL_OES_standard_derivatives : require\nvoid main() { }\n", 1));
    CHECK(fails_at(Stage::Vertex, "#extension all : enable\nvoid main() { }\n", 1));
    CHECK(fails_at(Stage::Vertex, "#extension GL_NOT_REAL : bogus\nvoid main() { }\n", 1));
    CHECK(fails_at(Stage::Vertex, "#line 50\nvoid main() {\n  x;\n}\n", 51));
    CHECK(compiles(Stage::Vertex, "#extension GL_NOT_REAL : enable\n#extension all : warn\n#pragma anything at all\n#\nvoid main() { }\n"));
    CHECK(!compiled(Stage::Vertex, "#if 0\n#bogus\n#error skipped\n$ @\n#elif defined(GL_ES)\nvoid main() { }\n#endif\n").ok());
    CHECK(compiles(Stage::Vertex, "#if 0\n#bogus\n#error skipped\n#elif defined(GL_ES) && (2 * 3 == 6) && !defined NOT && (-1 < 0) && (~0 != 0) && (7 % 4 == 3) && (1 << 2 == 4) || UNDEFINED\nvoid main() { }\n#endif\n"));
    CHECK(compiles(Stage::Vertex, "#define OBJ (1.0)\n#define FN(x) (x * OBJ)\n#define FN2(a, b) FN(a) + FN(b)\n#define EMPTY()\nfloat value = FN2(1.0, FN(2.0)) EMPTY();\n#define value (value + 1.0)\nvoid main() { gl_Position = vec4(value); }\n"));
    {
        Compiled const warned = compiled(Stage::Vertex, "#extension GL_NOT_REAL : enable\nvoid main() { }\n");
        CHECK(warned.ok());
        CHECK(warned.log.find("WARNING: 0:1:") == 0);
    }

    // GLSL ES 3.00's.
    CHECK(fails_at(Stage::Vertex, "\n#version 300 es\nvoid main() { }\n", 2));
    CHECK(fails_at(Stage::Vertex, "#version 300 es\nattribute vec4 a;\nvoid main() { }\n", 2));
    CHECK(fails_at(Stage::Vertex, "#version 300 es\nvarying vec4 v;\nvoid main() { }\n", 2));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nvoid main() {\n  gl_FragColor = vec4(1.0);\n}\n", 4));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nout vec4 a;\nout vec4 b;\nvoid main() { a = b = vec4(1.0); }\n", 3));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nlayout(location = 0) out vec4 a;\nlayout(location = 0) out vec4 b;\nvoid main() { a = b = vec4(1.0); }\n", 4));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nlayout(location = 9) out vec4 a;\nvoid main() { a = vec4(1.0); }\n", 3));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nin int v;\nout vec4 c;\nvoid main() { c = vec4(v); }\n", 3));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nin bool v;\nout vec4 c;\nvoid main() { c = vec4(v); }\n", 3));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nout mat2 c;\nvoid main() { c = mat2(1.0); }\n", 3));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nuniform sampler3D s;\nout vec4 c;\nvoid main() { c = vec4(1.0); }\n", 3));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nuniform sampler2D s;\nuniform ivec2 o;\nout vec4 c;\nvoid main() {\n  c = textureOffset(s, vec2(0.0), o);\n}\n", 7));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nuniform sampler2D s;\nout vec4 c;\nvoid main() {\n  c = textureOffset(s, vec2(0.0), ivec2(8, 0));\n}\n", 6));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nuniform sampler2D s[2];\nuniform int i;\nout vec4 c;\nvoid main() {\n  c = texture(s[i], vec2(0.0));\n}\n", 7));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nout vec4 c;\nvoid main() {\n  switch (1.0) { }\n}\n", 5));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nout vec4 c;\nvoid main() {\n  switch (1) {\n    c = vec4(1.0);\n  }\n}\n", 6));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nout vec4 c;\nvoid main() {\n  switch (1) {\n  case 1:\n  }\n}\n", 7));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nout vec4 c;\nvoid main() {\n  switch (1) {\n  case 1: break;\n  case 1: break;\n  }\n}\n", 7));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nout vec4 c;\nuniform int n;\nvoid main() {\n  switch (1) {\n  case n: break;\n  }\n}\n", 7));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nout vec4 c;\nvoid main() {\n  switch (1u) {\n  case 1: break;\n  }\n}\n", 6));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nout vec4 c;\nvoid main() {\n  case 1: c = vec4(1.0);\n}\n", 5));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nout vec4 c;\nvoid main() {\n  int i = 1 + 1u;\n}\n", 5));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nout vec4 c;\nvoid main() {\n  float f = 1.0 % 2.0;\n}\n", 5));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nout vec4 c;\nvoid main() {\n  float f = 1f;\n}\n", 5));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nout vec4 c;\nvoid main() {\n  float a[2] = float[3](1.0, 2.0, 3.0);\n}\n", 5));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nout vec4 c;\nvoid main() {\n  float a[] = float[](1.0, 2);\n}\n", 5));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nout vec4 c;\nvoid main() {\n  int[];\n}\n", 5));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nout vec4 c;\nfloat sin(vec2 a, int b) { return 1.0; }\nvoid main() { }\n", 4));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nuniform float u;\nfloat g = u;\nout vec4 c;\nvoid main() { }\n", 4));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nuniform B { sampler2D s; };\nout vec4 c;\nvoid main() { }\n", 3));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nuniform B { float x; };\nuniform B { float y; };\nout vec4 c;\nvoid main() { }\n", 4));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nuniform B { float x; } b[2];\nuniform int i;\nout vec4 c;\nvoid main() {\n  c = vec4(b[i].x);\n}\n", 7));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nlayout(location = 0) uniform float u;\nout vec4 c;\nvoid main() { }\n", 3));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nuniform B { float x; } b;\nout vec4 c;\nvoid main() {\n  c = vec4(b == b);\n}\n", 6));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nuniform B { float x; } b[2];\nout vec4 c;\nvoid main() {\n  c = vec4(b[1] == b[0]);\n}\n", 6));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nuniform int i;\nout vec4 c[2];\nvoid main() {\n  c[i] = vec4(1.0);\n}\n", 6));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nout vec4 c;\nvoid main() {\n  float a[2];\n  float b = (a, 1.0);\n}\n", 6));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\nout vec4 c;\nvoid main() {\n  float a[2];\n  float b[2] = true ? a : a;\n}\n", 6));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\n#extension GL_OES_standard_derivatives : require\nprecision mediump float;\nout vec4 c;\nvoid main() { }\n", 2));
    CHECK(fails_at(Stage::Fragment, "#version 300 es\nprecision mediump float;\n#extension GL_NOT_REAL : enable\nout vec4 c;\nvoid main() { }\n", 3));
    CHECK(fails_at(Stage::Vertex, "#version 300 es\nin vec4 a[2];\nvoid main() { }\n", 2));
    CHECK(fails_at(Stage::Vertex, "#version 300 es\nout int v;\nvoid main() { }\n", 2));
    CHECK(fails_at(Stage::Vertex, "#version 300 es\nstruct S { float a[2]; };\nout S v;\nvoid main() { }\n", 3));
    CHECK(fails_at(Stage::Vertex, "#version 300 es\nlayout(location = 16) in vec4 a;\nvoid main() { }\n", 2));
    CHECK(fails_at(Stage::Vertex, "#version 300 es\nvoid main() {\n  const float x = gl_Position.x;\n}\n", 3));
}

void test_webgl_rules()
{
    // A fragment shader says how precise its floats are.
    CHECK(fails_at(Stage::Fragment, "void main() {\n  float x = 1.0;\n}\n", 2));
    CHECK(fails_at(Stage::Fragment, "uniform vec4 u;\nvoid main() { gl_FragColor = u; }\n", 1));
    CHECK(compiles(Stage::Fragment, "void main() { int i = 1; bool b = true; gl_FragColor = vec4(1, 0, 0, 1); }\n"));
    CHECK(compiles(Stage::Fragment, "uniform mediump vec4 u;\nvoid main() { gl_FragColor = u; }\n"));
    CHECK(fails_at(Stage::Fragment, "precision mediump float;\nvoid main() {\n  lowp bool b;\n}\n", 3));

    // Names: how long, and what they may not begin with.
    std::string const long_name(256, 'a');
    CHECK(compiles(Stage::Vertex, "void main() { float " + long_name + " = 1.0; }\n"));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  float " + long_name + "b = 1.0;\n}\n", 2));
    CHECK(fails_at(Stage::Vertex, "#define " + long_name + "b 1\nvoid main() { }\n", 1));
    std::string const longer_name(1024, 'a');
    CHECK(compiles(Stage::Vertex, "#version 300 es\nvoid main() { float " + longer_name + " = 1.0; }\n"));
    CHECK(fails_at(Stage::Vertex, "#version 300 es\nvoid main() {\n  float " + longer_name + "b = 1.0;\n}\n", 3));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  float webgl_x = 1.0;\n}\n", 2));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  float _webgl_x = 1.0;\n}\n", 2));
    CHECK(fails_at(Stage::Vertex, "struct webgl_S { float x; };\nvoid main() { }\n", 1));
    CHECK(fails_at(Stage::Vertex, "struct S { float _webgl_x; };\nvoid main() { }\n", 1));
    CHECK(fails_at(Stage::Vertex, "void webgl_f() { }\nvoid main() { }\n", 1));
    CHECK(fails_at(Stage::Vertex, "void f(float webgl_p) { }\nvoid main() { }\n", 1));
    CHECK(fails_at(Stage::Vertex, "uniform float gl_u;\nvoid main() { }\n", 1));

    // The characters a source is written in.
    CHECK(source_characters_allowed("void main() { } // caf\xc3\xa9 $ \" ' ` @\n/* \x01 */\n#define X \\\n 1\n"));
    CHECK(!source_characters_allowed("void main() { $ }"));
    CHECK(!source_characters_allowed("void main() { \" }"));
    CHECK(!source_characters_allowed("void main() { caf\xc3\xa9 }"));
    CHECK(!source_characters_allowed("void main() { \x7f }"));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  float a = 1.0 $ 2.0;\n}\n", 0));
    CHECK(fails_at(Stage::Vertex, "#version 300 es\nvoid main() {\n  float a = 1.0 @ 2.0;\n}\n", 0));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  float a = 1.0 \\ 2.0;\n}\n", 2));

    // Structures nest four deep and no deeper.
    char const* nest_four = "struct A { float x; };\nstruct B { A a; };\nstruct C { B b; };\nstruct D { C c; };\n";
    CHECK(compiles(Stage::Vertex, std::string(nest_four) + "void main() { }\n"));
    CHECK(fails_at(Stage::Vertex, std::string(nest_four) + "struct E { D d; };\nvoid main() { }\n", 5));

    // No function calls itself, however far round.
    CHECK(fails_at(Stage::Vertex, "void f() {\n  f();\n}\nvoid main() { }\n", 1));
    CHECK(fails_at(Stage::Vertex, "void g();\nvoid f() { g(); }\nvoid g() { f(); }\nvoid main() { f(); }\n", 3));
    CHECK(fails_at(Stage::Vertex, "void main() {\n  main();\n}\n", 1));
    CHECK(fails_at(Stage::Vertex, "#version 300 es\nint c(int n);\nint a(int n) { return c(n); }\nint b(int n) { return a(n); }\nint c(int n) { return n > 0 ? b(n - 1) : 0; }\nvoid main() { }\n", 5));

    // GLSL ES 1.00 loops: for alone, its index declared, compared and moved
    // by constants, and left alone in the body.
    CHECK(fails_at(Stage::Fragment, "precision mediump float;\nvoid main() {\n  int i = 0;\n  while (i < 3) i++;\n}\n", 4));
    CHECK(fails_at(Stage::Fragment, "precision mediump float;\nvoid main() {\n  int i = 0;\n  do { i++; } while (i < 3);\n}\n", 4));
    CHECK(fails_at(Stage::Fragment, "precision mediump float;\nuniform int n;\nvoid main() {\n  for (int i = 0; i < n; i++) { }\n}\n", 4));
    CHECK(fails_at(Stage::Fragment, "precision mediump float;\nuniform int n;\nvoid main() {\n  for (int i = n; i < 3; i++) { }\n}\n", 4));
    CHECK(fails_at(Stage::Fragment, "precision mediump float;\nvoid main() {\n  int i;\n  for (i = 0; i < 3; i++) { }\n}\n", 4));
    CHECK(fails_at(Stage::Fragment, "precision mediump float;\nvoid main() {\n  for (int i = 0; i < 3; i *= 2) { }\n}\n", 3));
    CHECK(fails_at(Stage::Fragment, "precision mediump float;\nvoid main() {\n  for (int i = 0; i < 3; ) { i++; }\n}\n", 3));
    CHECK(fails_at(Stage::Fragment, "precision mediump float;\nvoid main() {\n  for (int i = 0; ; i++) { break; }\n}\n", 3));
    CHECK(fails_at(Stage::Fragment, "precision mediump float;\nvoid main() {\n  for (int i = 0; i < 3; i++) {\n    i = 2;\n  }\n}\n", 4));
    CHECK(fails_at(Stage::Fragment, "precision mediump float;\nvoid set(out int n) { n = 0; }\nvoid main() {\n  for (int i = 0; i < 3; i++) {\n    set(i);\n  }\n}\n", 5));
    CHECK(fails_at(Stage::Fragment, "precision mediump float;\nvoid main() {\n  for (bool b = true; b != false; b = false) { }\n}\n", 3));
    CHECK(compiles(Stage::Fragment, "precision mediump float;\nconst int n = 4;\nvoid main() { for (float f = 1.0; f >= 0.0; f -= 0.25) { } for (int i = n * 2; i != 0; --i) { } for (int j = 0; j <= n; j += 2) { } }\n"));
    // While loops are GLSL ES 3.00's to have.
    CHECK(compiles(Stage::Fragment, "#version 300 es\nprecision mediump float;\nuniform int n;\nout vec4 c;\nvoid main() { int i = 0; while (i < n) i++; do { i--; } while (i > 0); for (;;) { break; } }\n"));

    // GLSL ES 1.00 indices: constants and loop indices, but for uniforms in
    // a vertex shader.
    CHECK(fails_at(Stage::Fragment, "precision mediump float;\nuniform int n;\nuniform float u[4];\nvoid main() {\n  gl_FragColor = vec4(u[n]);\n}\n", 5));
    CHECK(fails_at(Stage::Fragment, "precision mediump float;\nuniform int n;\nvoid main() {\n  vec4 v = vec4(1.0);\n  gl_FragColor = vec4(v[n]);\n}\n", 5));
    CHECK(fails_at(Stage::Vertex, "uniform int n;\nvoid main() {\n  float a[4];\n  a[n] = 1.0;\n}\n", 4));
    CHECK(fails_at(Stage::Vertex, "uniform int n;\nuniform sampler2D s[2];\nvoid main() {\n  gl_Position = texture2D(s[n], vec2(0.0));\n}\n", 4));
    CHECK(compiles(Stage::Vertex, "uniform int n;\nuniform float u[4];\nuniform mat4 m;\nvoid main() { gl_Position = vec4(u[n], m[n][n], m[n].xy); }\n"));
    CHECK(compiles(Stage::Fragment, "precision mediump float;\nuniform float u[4];\nuniform sampler2D s[4];\nconst int two = 2;\nvoid main() { float a[4]; for (int i = 0; i < 4; i++) { a[i] = u[3 - i] + u[two] + texture2D(s[i / 2 + 1], vec2(0.0)).x; } gl_FragColor = vec4(a[1]); }\n"));

    // What a global may be set from when that is not a constant.
    CHECK(compiles(Stage::Fragment, "precision mediump float;\nuniform float u;\nfloat a = 1.0;\nfloat b = a + u * sin(u);\nvoid main() { gl_FragColor = vec4(b); }\n"));
    CHECK(fails_at(Stage::Vertex, "attribute float a;\nfloat g = a;\nvoid main() { }\n", 2));
    CHECK(fails_at(Stage::Fragment, "precision mediump float;\nvarying float v;\nfloat g = v;\nvoid main() { }\n", 3));
    CHECK(fails_at(Stage::Fragment, "precision mediump float;\nfloat g = gl_FragCoord.x;\nvoid main() { }\n", 2));
    CHECK(fails_at(Stage::Fragment, "precision mediump float;\nuniform sampler2D s;\nvec4 g = texture2D(s, vec2(0.0));\nvoid main() { }\n", 3));
    CHECK(fails_at(Stage::Fragment, "precision mediump float;\nfloat f() { return 1.0; }\nfloat g = f();\nvoid main() { }\n", 3));
    CHECK(fails_at(Stage::Fragment, "precision mediump float;\nfloat a = 1.0;\nfloat g = (a = 2.0);\nvoid main() { }\n", 3));
    CHECK(fails_at(Stage::Fragment, "precision mediump float;\nfloat a = 1.0;\nfloat g = a++;\nvoid main() { }\n", 3));

    // An extension is asked for only when the context has it on.
    {
        std::string const derivative = "#extension GL_OES_standard_derivatives : require\nprecision mediump float;\nvarying vec2 v;\nvoid main() {\n  gl_FragColor = vec4(dFdx(v.x) + fwidth(v.y));\n}\n";
        CHECK(fails_at(Stage::Fragment, derivative, 1));
        Options with;
        with.extensions.standard_derivatives = true;
        CHECK(compiled(Stage::Fragment, derivative, with).ok());
        CHECK(fails_at(Stage::Fragment, "precision mediump float;\nvarying vec2 v;\nvoid main() {\n  gl_FragColor = vec4(dFdx(v.x));\n}\n", 4, &with));
        CHECK(fails_at(Stage::Fragment, "#extension GL_OES_standard_derivatives : enable\n#extension GL_OES_standard_derivatives : disable\nprecision mediump float;\nvarying vec2 v;\nvoid main() {\n  gl_FragColor = vec4(dFdx(v.x));\n}\n", 6, &with));
        CHECK(compiled(Stage::Fragment, "#ifdef GL_OES_standard_derivatives\n#extension GL_OES_standard_derivatives : enable\n#endif\nprecision mediump float;\nvarying vec2 v;\nvoid main() { gl_FragColor = vec4(dFdy(v.x)); }\n", with).ok());

        std::string const depth = "#extension GL_EXT_frag_depth : enable\nprecision mediump float;\nvoid main() {\n  gl_FragDepthEXT = 0.5;\n}\n";
        CHECK(fails_at(Stage::Fragment, depth, 4));
        with.extensions.frag_depth = true;
        CHECK(compiled(Stage::Fragment, depth, with).ok());

        std::string const buffers = "#extension GL_EXT_draw_buffers : require\nprecision mediump float;\nvoid main() {\n  gl_FragData[gl_MaxDrawBuffers - 1] = vec4(1.0);\n  gl_FragData[1] = vec4(1.0);\n}\n";
        CHECK(fails_at(Stage::Fragment, buffers, 1));
        with.extensions.draw_buffers = true;
        CHECK(compiled(Stage::Fragment, buffers, with).ok());

        std::string const lod = "#extension GL_EXT_shader_texture_lod : enable\nprecision mediump float;\nuniform sampler2D s;\nuniform samplerCube c;\nvoid main() {\n  gl_FragColor = texture2DLodEXT(s, vec2(0.0), 1.0) + texture2DGradEXT(s, vec2(0.0), vec2(0.0), vec2(0.0)) + textureCubeLodEXT(c, vec3(1.0), 0.0) + texture2DProjLodEXT(s, vec3(1.0), 0.0) + textureCubeGradEXT(c, vec3(1.0), vec3(0.0), vec3(0.0)) + texture2DProjGradEXT(s, vec4(1.0), vec2(0.0), vec2(0.0));\n}\n";
        CHECK(fails_at(Stage::Fragment, lod, 6));
        with.extensions.shader_texture_lod = true;
        CHECK(compiled(Stage::Fragment, lod, with).ok());
        Program const program = linked_ok(plain_vertex, lod, {}, &with);
        CHECK_EQ(program.sampler_bindings, 2);
    }

    // The uniforms a stage uses fit the context's vectors, packed as the
    // language's appendix has it.
    {
        Options small;
        small.limits.max_fragment_uniform_vectors = 16;
        small.limits.max_vertex_uniform_vectors = 16;
        CHECK(compiled(Stage::Fragment, "precision mediump float;\nuniform vec4 u[16];\nvoid main() { gl_FragColor = u[0]; }\n", small).ok());
        CHECK(fails_at(Stage::Fragment, "precision mediump float;\nuniform vec4 u[17];\nvoid main() { gl_FragColor = u[0]; }\n", 0, &small));
        CHECK(compiled(Stage::Fragment, "precision mediump float;\nuniform vec4 u[17];\nvoid main() { gl_FragColor = vec4(1.0); }\n", small).ok());
        // Sixteen rows take 16 vec3s with a float beside each.
        CHECK(compiled(Stage::Fragment, "precision mediump float;\nuniform vec3 a[16];\nuniform float b[16];\nvoid main() { gl_FragColor = vec4(a[0], b[0]); }\n", small).ok());
        CHECK(fails_at(Stage::Fragment, "precision mediump float;\nuniform vec3 a[16];\nuniform float b[17];\nvoid main() { gl_FragColor = vec4(a[0], b[0]); }\n", 0, &small));
        // Two arrays of vec2 stand side by side; a mat2 takes two whole rows.
        CHECK(compiled(Stage::Fragment, "precision mediump float;\nuniform vec2 a[16];\nuniform vec2 b[16];\nvoid main() { gl_FragColor = vec4(a[0], b[1]); }\n", small).ok());
        CHECK(fails_at(Stage::Fragment, "precision mediump float;\nuniform vec2 a[16];\nuniform vec2 b[16];\nuniform vec2 c;\nvoid main() { gl_FragColor = vec4(a[0], b[1] + c); }\n", 0, &small));
        CHECK(fails_at(Stage::Fragment, "precision mediump float;\nuniform vec2 a[17];\nvoid main() { gl_FragColor = vec4(a[0], a[1]); }\n", 0, &small));
        CHECK(compiled(Stage::Fragment, "precision mediump float;\nuniform mat2 a[8];\nvoid main() { gl_FragColor = vec4(a[0][0], a[1][1]); }\n", small).ok());
        CHECK(fails_at(Stage::Fragment, "precision mediump float;\nuniform mat2 a[8];\nuniform float b;\nvoid main() { gl_FragColor = vec4(a[0][0], a[1][1]) * b; }\n", 0, &small));
        CHECK(compiled(Stage::Fragment, "precision mediump float;\nuniform mat3 a[5];\nuniform float b[16];\nvoid main() { gl_FragColor = vec4(a[0][0], b[1]); }\n", small).ok());
        CHECK(compiled(Stage::Vertex, "uniform mat4 a[4];\nvoid main() { gl_Position = a[0][0]; }\n", small).ok());
        CHECK(fails_at(Stage::Vertex, "uniform mat4 a[4];\nuniform bool b;\nvoid main() { gl_Position = a[0][0] * float(b); }\n", 0, &small));
        CHECK(compiled(Stage::Fragment, "precision mediump float;\nuniform sampler2D s[40];\nuniform vec4 u[16];\nvoid main() { gl_FragColor = u[0] + texture2D(s[0], vec2(0.0)); }\n", small).ok());
    }
}

void test_link()
{
    // The default block, laid out by std140: every offset worked out by hand.
    {
        char const* vertex = R"(attribute vec2 a_position;
attribute mat3 a_basis;
attribute float a_weight;
attribute vec4 a_unused;
uniform float a;
uniform vec3 b;
uniform mat3 c;
uniform vec2 d[3];
uniform bool e;
struct S { vec3 p; float q; mat2 m; ivec2 r[2]; };
uniform S s;
uniform S t[2];
uniform float unused;
varying vec3 v_color;
void main() {
    v_color = b * a + c[0] + vec3(d[2], e ? 1.0 : 0.0) + s.p * s.q + t[1].p + a_basis[2] * a_weight;
    gl_Position = vec4(a_position, 0.0, 1.0);
}
)";
        char const* fragment = R"(precision highp float;
uniform sampler2D tex;
uniform samplerCube sky[2];
uniform vec4 f;
uniform vec3 b;
uniform mat4 never;
varying vec3 v_color;
void main() { gl_FragColor = texture2D(tex, v_color.xy) + f + vec4(b, 1.0) + textureCube(sky[1], v_color); }
)";
        Program const program = linked_ok(vertex, fragment);
        CHECK_EQ(program.uniforms.size(), 20u);
        CHECK(uniform_is(program, "a", gl_float, 1, 0));
        CHECK(uniform_is(program, "b", gl_vec3, 1, 16));
        CHECK(uniform_is(program, "c", gl_mat3, 1, 32, 0, 16));
        CHECK(uniform_is(program, "d[0]", gl_vec2, 3, 80, 16));
        CHECK(uniform_is(program, "e", gl_bool, 1, 128));
        CHECK(uniform_is(program, "s.p", gl_vec3, 1, 144));
        CHECK(uniform_is(program, "s.q", gl_float, 1, 156));
        CHECK(uniform_is(program, "s.m", gl_mat2, 1, 160, 0, 16));
        CHECK(uniform_is(program, "s.r[0]", gl_ivec2, 2, 192, 16));
        CHECK(uniform_is(program, "t[0].p", gl_vec3, 1, 224));
        CHECK(uniform_is(program, "t[0].q", gl_float, 1, 236));
        CHECK(uniform_is(program, "t[0].m", gl_mat2, 1, 240, 0, 16));
        CHECK(uniform_is(program, "t[0].r[0]", gl_ivec2, 2, 272, 16));
        CHECK(uniform_is(program, "t[1].p", gl_vec3, 1, 304));
        CHECK(uniform_is(program, "t[1].q", gl_float, 1, 316));
        CHECK(uniform_is(program, "t[1].m", gl_mat2, 1, 320, 0, 16));
        CHECK(uniform_is(program, "t[1].r[0]", gl_ivec2, 2, 352, 16));
        CHECK(uniform_is(program, "f", gl_vec4, 1, 384));
        CHECK(uniform_is(program, "tex", gl_sampler_2d, 1, -1));
        CHECK(uniform_is(program, "sky[0]", gl_sampler_cube, 2, -1));
        CHECK_EQ(program.default_block_size, 400);
        CHECK_EQ(program.sampler_bindings, 3);
        CHECK(uniform_named(program, "unused") == nullptr);
        CHECK(uniform_named(program, "never") == nullptr);
        if (Uniform const* tex = uniform_named(program, "tex")) {
            CHECK_EQ(tex->binding, 0);
            CHECK(tex->in_fragment && !tex->in_vertex);
        }
        if (Uniform const* sky = uniform_named(program, "sky[0]"))
            CHECK_EQ(sky->binding, 1);
        if (Uniform const* shared = uniform_named(program, "b"))
            CHECK(shared->in_vertex && shared->in_fragment && shared->block == -1 && shared->binding == -1);
        if (Uniform const* only = uniform_named(program, "a"))
            CHECK(only->in_vertex && !only->in_fragment);
        // The attributes main reaches, each at the lowest free place; a
        // matrix takes a place for each column.
        CHECK_EQ(program.attributes.size(), 3u);
        if (program.attributes.size() == 3) {
            CHECK_EQ(program.attributes[0].name, std::string("a_position"));
            CHECK_EQ(program.attributes[0].location, 0);
            CHECK_EQ(program.attributes[0].type, gl_vec2);
            CHECK_EQ(program.attributes[1].name, std::string("a_basis"));
            CHECK_EQ(program.attributes[1].location, 1);
            CHECK_EQ(program.attributes[2].name, std::string("a_weight"));
            CHECK_EQ(program.attributes[2].location, 4);
        }
        CHECK_EQ(program.outputs.size(), 1u);
        if (!program.outputs.empty()) {
            CHECK_EQ(program.outputs[0].name, std::string("gl_FragColor"));
            CHECK_EQ(program.outputs[0].type, gl_vec4);
            CHECK_EQ(program.outputs[0].location, 0);
        }
        CHECK(!program.discards && !program.writes_frag_depth && !program.reads_builtins);

        // The page's own bindings come first, the rest around them.
        LinkOptions bound;
        bound.attribute_locations = { { "a_weight", 0 }, { "a_basis", 5 }, { "a_missing", 3 } };
        Program const placed = linked_ok(vertex, fragment, bound);
        if (placed.attributes.size() == 3) {
            CHECK_EQ(placed.attributes[0].location, 1);
            CHECK_EQ(placed.attributes[1].location, 5);
            CHECK_EQ(placed.attributes[2].location, 0);
        }
        bound.attribute_locations = { { "a_weight", 6 }, { "a_basis", 4 } };
        CHECK(!linked(vertex, fragment, bound).ok);
        bound.attribute_locations = { { "a_basis", 14 } };
        CHECK(!linked(vertex, fragment, bound).ok);
        bound.attribute_locations = { { "a_unused", 0 }, { "a_position", 0 } };
        CHECK(linked(vertex, fragment, bound).ok);
    }

    // A structure's samplers are bound, the rest of it laid out without them.
    {
        char const* fragment = R"(precision highp float;
struct Material { sampler2D picture; vec3 tint; samplerCube sky[2]; float gain; };
struct Only { sampler2D a; sampler2D b; };
uniform Material u_materials[2];
uniform Only u_only;
uniform float u_after;
vec4 shade(Material m) { return texture2D(m.picture, vec2(0.0)) * m.gain + textureCube(m.sky[1], m.tint); }
void main() { gl_FragColor = shade(u_materials[1]) + texture2D(u_only.b, vec2(0.0)) * u_after; }
)";
        Program const program = linked_ok(plain_vertex, fragment);
        CHECK(uniform_is(program, "u_materials[0].picture", gl_sampler_2d, 1, -1));
        CHECK(uniform_is(program, "u_materials[0].tint", gl_vec3, 1, 0));
        CHECK(uniform_is(program, "u_materials[0].sky[0]", gl_sampler_cube, 2, -1));
        CHECK(uniform_is(program, "u_materials[0].gain", gl_float, 1, 12));
        CHECK(uniform_is(program, "u_materials[1].tint", gl_vec3, 1, 16));
        CHECK(uniform_is(program, "u_materials[1].gain", gl_float, 1, 28));
        CHECK(uniform_is(program, "u_after", gl_float, 1, 32));
        CHECK_EQ(program.default_block_size, 48);
        CHECK_EQ(program.sampler_bindings, 8);
        if (Uniform const* u = uniform_named(program, "u_materials[0].picture"))
            CHECK_EQ(u->binding, 0);
        if (Uniform const* u = uniform_named(program, "u_materials[0].sky[0]"))
            CHECK_EQ(u->binding, 1);
        if (Uniform const* u = uniform_named(program, "u_materials[1].picture"))
            CHECK_EQ(u->binding, 3);
        if (Uniform const* u = uniform_named(program, "u_materials[1].sky[0]"))
            CHECK_EQ(u->binding, 4);
        if (Uniform const* u = uniform_named(program, "u_only.a"))
            CHECK_EQ(u->binding, 6);
        if (Uniform const* u = uniform_named(program, "u_only.b"))
            CHECK_EQ(u->binding, 7);
    }

    // Named blocks: std140 by hand, row-major matrices, arrays of blocks.
    {
        char const* vertex = R"(#version 300 es
in vec2 a_position;
struct Inner { vec2 x; float y; };
layout(std140) uniform Block {
    float a;
    vec2 b;
    vec3 c;
    float d;
    mat2x3 e;
    layout(row_major) mat2x3 f;
    float g[2];
    bvec2 h;
    Inner i;
    uint j;
};
uniform Lights { vec3 color; float power; } lights[2];
layout(packed) uniform Unused { float nothing; };
uniform float plain;
void main() { gl_Position = vec4(a_position * a * plain, 0.0, 1.0); }
)";
        char const* fragment = R"(#version 300 es
precision highp float;
uniform Lights { vec3 color; float power; } lamps[2];
layout(shared) uniform Own { mat4 m; vec3 tail; };
out vec4 o_color;
void main() { o_color = vec4(lamps[1].color * lamps[0].power, 1.0) + m[3]; }
)";
        Program const program = linked_ok(vertex, fragment);
        CHECK_EQ(program.blocks.size(), 4u);
        if (program.blocks.size() == 4) {
            CHECK_EQ(program.blocks[0].name, std::string("Block"));
            CHECK_EQ(program.blocks[0].size, 192);
            CHECK_EQ(program.blocks[0].binding, 0);
            CHECK_EQ(program.blocks[0].uniforms.size(), 11u);
            CHECK(program.blocks[0].in_vertex && !program.blocks[0].in_fragment);
            CHECK_EQ(program.blocks[1].name, std::string("Lights[0]"));
            CHECK_EQ(program.blocks[2].name, std::string("Lights[1]"));
            CHECK_EQ(program.blocks[1].binding, 1);
            CHECK_EQ(program.blocks[2].binding, 2);
            CHECK_EQ(program.blocks[1].size, 16);
            CHECK(program.blocks[1].in_vertex && program.blocks[1].in_fragment);
            CHECK(program.blocks[1].uniforms == program.blocks[2].uniforms);
            CHECK_EQ(program.blocks[3].name, std::string("Own"));
            CHECK_EQ(program.blocks[3].size, 80);
            CHECK_EQ(program.blocks[3].binding, 3);
            CHECK(!program.blocks[3].in_vertex && program.blocks[3].in_fragment);
        }
        CHECK(uniform_is(program, "a", gl_float, 1, 0));
        CHECK(uniform_is(program, "b", gl_vec2, 1, 8));
        CHECK(uniform_is(program, "c", gl_vec3, 1, 16));
        CHECK(uniform_is(program, "d", gl_float, 1, 28));
        CHECK(uniform_is(program, "e", gl_mat2x3, 1, 32, 0, 16));
        CHECK(uniform_is(program, "f", gl_mat2x3, 1, 64, 0, 16));
        CHECK(uniform_is(program, "g[0]", gl_float, 2, 112, 16));
        CHECK(uniform_is(program, "h", gl_bvec2, 1, 144));
        CHECK(uniform_is(program, "i.x", gl_vec2, 1, 160));
        CHECK(uniform_is(program, "i.y", gl_float, 1, 168));
        CHECK(uniform_is(program, "j", gl_uint, 1, 176));
        CHECK(uniform_is(program, "Lights.color", gl_vec3, 1, 0));
        CHECK(uniform_is(program, "Lights.power", gl_float, 1, 12));
        CHECK(uniform_is(program, "m", gl_mat4, 1, 0, 0, 16));
        CHECK(uniform_is(program, "tail", gl_vec3, 1, 64));
        CHECK(uniform_is(program, "plain", gl_float, 1, 0));
        CHECK(uniform_named(program, "nothing") == nullptr);
        if (Uniform const* f = uniform_named(program, "f"))
            CHECK(f->row_major && f->block == 0);
        if (Uniform const* e = uniform_named(program, "e"))
            CHECK(!e->row_major);
        if (Uniform const* color = uniform_named(program, "Lights.color"))
            CHECK_EQ(color->block, 1);
        if (Uniform const* plain = uniform_named(program, "plain"))
            CHECK_EQ(plain->block, -1);
        CHECK_EQ(program.default_block_size, 16);
        CHECK_EQ(program.outputs.size(), 1u);
        if (!program.outputs.empty())
            CHECK_EQ(program.outputs[0].name, std::string("o_color"));
    }

    // Blocks of the same name are the same block or the link fails.
    {
        char const* vertex = "#version 300 es\nuniform B { vec3 a; float b; };\nvoid main() { gl_Position = vec4(a, b); }\n";
        CHECK(linked_ok(vertex, "#version 300 es\nprecision highp float;\nuniform B { vec3 a; float b; };\nout vec4 c;\nvoid main() { c = vec4(b); }\n").ok);
        CHECK(!linked(vertex, "#version 300 es\nprecision highp float;\nuniform B { vec3 a; int b; };\nout vec4 c;\nvoid main() { c = vec4(b); }\n").ok);
        CHECK(!linked(vertex, "#version 300 es\nprecision highp float;\nuniform B { vec3 a; float c; };\nout vec4 o;\nvoid main() { o = vec4(c); }\n").ok);
        CHECK(!linked(vertex, "#version 300 es\nprecision highp float;\nuniform B { vec3 a; };\nout vec4 o;\nvoid main() { o = vec4(a, 1.0); }\n").ok);
        CHECK(!linked(vertex, "#version 300 es\nprecision highp float;\nlayout(std140) uniform B { vec3 a; float b; };\nout vec4 o;\nvoid main() { o = vec4(b); }\n").ok);
        CHECK(!linked("#version 300 es\nuniform B { mat3 a; };\nvoid main() { gl_Position = vec4(a[0], 1.0); }\n",
            "#version 300 es\nprecision highp float;\nlayout(row_major) uniform B { mat3 a; };\nout vec4 o;\nvoid main() { o = vec4(a[0], 1.0); }\n").ok);
    }

    // Varyings: matched by name and type, and in 3.00 by interpolation.
    {
        char const* vertex = "attribute vec2 p;\nvarying vec3 v;\nvoid main() { v = vec3(p, 1.0); gl_Position = vec4(p, 0.0, 1.0); }\n";
        CHECK(linked_ok(vertex, "precision mediump float;\nvarying vec3 v;\nvoid main() { gl_FragColor = vec4(v, 1.0); }\n").ok);
        CHECK(!linked(vertex, "precision mediump float;\nvarying vec2 v;\nvoid main() { gl_FragColor = vec4(v, 0.0, 1.0); }\n").ok);
        CHECK(!linked(vertex, "precision mediump float;\nvarying vec2 v;\nvoid main() { gl_FragColor = vec4(1.0); }\n").ok);
        CHECK(!linked(vertex, "precision mediump float;\nvarying vec3 w;\nvoid main() { gl_FragColor = vec4(w, 1.0); }\n").ok);
        CHECK(linked_ok(vertex, "precision mediump float;\nvarying vec3 w;\nvoid main() { gl_FragColor = vec4(1.0); }\n").ok);
        CHECK(!linked(vertex, "precision mediump float;\ninvariant varying vec3 v;\nvoid main() { gl_FragColor = vec4(v, 1.0); }\n").ok);
        CHECK(linked_ok("attribute vec2 p;\ninvariant varying vec3 v;\ninvariant gl_Position;\nvoid main() { v = vec3(p, 1.0); gl_Position = vec4(p, 0.0, 1.0); }\n",
            "precision mediump float;\ninvariant varying vec3 v;\ninvariant gl_FragCoord;\nvoid main() { gl_FragColor = vec4(v, gl_FragCoord.x); }\n").ok);
        CHECK(!linked(vertex, "precision mediump float;\nvarying vec3 v;\ninvariant gl_FragCoord;\nvoid main() { gl_FragColor = vec4(v, gl_FragCoord.x); }\n").ok);

        char const* vertex_300 = "#version 300 es\nin vec2 p;\nflat out int id;\nout vec2 uv;\ncentroid out float c;\nvoid main() { id = 1; uv = p; c = 1.0; gl_Position = vec4(p, 0.0, 1.0); }\n";
        CHECK(linked_ok(vertex_300, "#version 300 es\nprecision mediump float;\nflat in int id;\nin vec2 uv;\ncentroid in float c;\nout vec4 o;\nvoid main() { o = vec4(uv, id, c); }\n").ok);
        CHECK(!linked(vertex_300, "#version 300 es\nprecision mediump float;\nflat in int id;\nflat in vec2 uv;\nout vec4 o;\nvoid main() { o = vec4(uv, id, 1.0); }\n").ok);
        CHECK(!linked(vertex_300, "#version 300 es\nprecision mediump float;\nin vec2 uv;\nin float c;\nout vec4 o;\nvoid main() { o = vec4(uv, c, 1.0); }\n").ok);
        CHECK(!linked(vertex_300, "#version 300 es\nprecision mediump float;\nflat in uint id;\nout vec4 o;\nvoid main() { o = vec4(id); }\n").ok);
        // The two stages are of one version.
        CHECK(!linked(vertex_300, plain_fragment).ok);
        Options two;
        two.language = Language::WebGL2;
        CHECK(!linked(plain_vertex, plain_fragment_300, {}, &two).ok);
        CHECK(linked_ok(plain_vertex, plain_fragment, {}, &two).ok);
    }

    // The varyings a program uses fit the context.
    {
        Options small;
        small.limits.max_varying_vectors = 4;
        char const* vertex = "attribute vec2 p;\nvarying vec4 a[4];\nvarying vec4 b;\nvoid main() { a[0] = vec4(p, p); b = a[0]; gl_Position = b; }\n";
        CHECK(linked_ok(vertex, "precision mediump float;\nvarying vec4 a[4];\nvarying vec4 b;\nvoid main() { gl_FragColor = a[3]; }\n", {}, &small).ok);
        CHECK(!linked(vertex, "precision mediump float;\nvarying vec4 a[4];\nvarying vec4 b;\nvoid main() { gl_FragColor = a[3] + b; }\n", {}, &small).ok);
    }

    // A uniform in both stages is one uniform: one type, one precision.
    {
        char const* fragment = "precision mediump float;\nuniform vec3 u;\nvoid main() { gl_FragColor = vec4(u, 1.0); }\n";
        CHECK(linked_ok("uniform mediump vec3 u;\nvoid main() { gl_Position = vec4(u, 1.0); }\n", fragment).ok);
        CHECK(!linked("uniform vec3 u;\nvoid main() { gl_Position = vec4(u, 1.0); }\n", fragment).ok);
        CHECK(!linked("uniform mediump vec4 u;\nvoid main() { gl_Position = u; }\n", fragment).ok);
        CHECK(!linked("uniform mediump vec4 u;\nvoid main() { gl_Position = vec4(1.0); }\n", fragment).ok);
        CHECK(!linked("struct S { mediump vec3 a; };\nuniform S u;\nvoid main() { gl_Position = vec4(u.a, 1.0); }\n",
            "precision mediump float;\nstruct S { vec3 b; };\nuniform S u;\nvoid main() { gl_FragColor = vec4(u.b, 1.0); }\n").ok);
        Program const program = linked_ok("struct S { mediump vec3 a; lowp float b[2]; };\nuniform S u;\nvoid main() { gl_Position = vec4(u.a, u.b[1]); }\n",
            "precision mediump float;\nstruct S { vec3 a; lowp float b[2]; };\nuniform S u;\nvoid main() { gl_FragColor = vec4(u.a, 1.0); }\n");
        CHECK_EQ(program.uniforms.size(), 2u);
        CHECK(uniform_is(program, "u.b[0]", gl_float, 2, 16, 16));
    }

    // Samplers against the context's texture units.
    {
        Options small;
        small.limits.max_vertex_texture_image_units = 1;
        small.limits.max_texture_image_units = 2;
        small.limits.max_combined_texture_image_units = 2;
        char const* vertex = "uniform sampler2D a;\nvoid main() { gl_Position = texture2D(a, vec2(0.0)); }\n";
        CHECK(linked_ok(vertex, "precision mediump float;\nuniform sampler2D a;\nuniform sampler2D b;\nvoid main() { gl_FragColor = texture2D(a, vec2(0.0)) + texture2D(b, vec2(0.0)); }\n", {}, &small).ok);
        CHECK(!linked(vertex, "precision mediump float;\nuniform sampler2D b[2];\nvoid main() { gl_FragColor = texture2D(b[0], vec2(0.0)) + texture2D(b[1], vec2(0.0)); }\n", {}, &small).ok);
        CHECK(!linked("uniform sampler2D a[2];\nvoid main() { gl_Position = texture2D(a[1], vec2(0.0)); }\n", plain_fragment, {}, &small).ok);
        CHECK(!linked(vertex, "precision mediump float;\nuniform sampler2D b[3];\nvoid main() { gl_FragColor = texture2D(b[0], vec2(0.0)); }\n", {}, &small).ok);
    }

    // More attributes than the context has places for.
    {
        Options small;
        small.limits.max_vertex_attribs = 4;
        CHECK(linked_ok("attribute mat4 m;\nvoid main() { gl_Position = m[0]; }\n", plain_fragment, {}, &small).ok);
        CHECK(!linked("attribute mat4 m;\nattribute float f;\nvoid main() { gl_Position = m[0] * f; }\n", plain_fragment, {}, &small).ok);
        Program const program = linked_ok("#version 300 es\nlayout(location = 2) in vec4 a;\nin vec4 b;\nin ivec2 c;\nvoid main() { gl_Position = a + b + vec4(c, gl_VertexID, gl_InstanceID); }\n", plain_fragment_300);
        CHECK_EQ(program.attributes.size(), 5u);
        if (program.attributes.size() == 5) {
            CHECK_EQ(program.attributes[0].location, 2);
            CHECK_EQ(program.attributes[1].location, 0);
            CHECK_EQ(program.attributes[2].location, 1);
            CHECK_EQ(program.attributes[2].type, gl_ivec2);
            CHECK_EQ(program.attributes[3].name, std::string("gl_VertexID"));
            CHECK_EQ(program.attributes[3].location, -1);
            CHECK_EQ(program.attributes[3].type, gl_int);
            CHECK_EQ(program.attributes[4].name, std::string("gl_InstanceID"));
        }
        LinkOptions bound;
        bound.attribute_locations = { { "b", 2 } };
        CHECK(!linked("#version 300 es\nlayout(location = 2) in vec4 a;\nin vec4 b;\nvoid main() { gl_Position = a + b; }\n", plain_fragment_300, bound).ok);
    }

    // What the fragment stage writes, and what the program is told to keep.
    {
        Options with;
        with.extensions.draw_buffers = true;
        with.extensions.frag_depth = true;
        Program const data = linked_ok(plain_vertex, "#extension GL_EXT_draw_buffers : require\n#extension GL_EXT_frag_depth : require\nprecision mediump float;\nvoid main() { gl_FragData[2] = vec4(1.0); gl_FragDepthEXT = gl_DepthRange.far; if (gl_FragCoord.x < 1.0) discard; }\n", {}, &with);
        CHECK_EQ(data.outputs.size(), 1u);
        if (!data.outputs.empty()) {
            CHECK_EQ(data.outputs[0].name, std::string("gl_FragData"));
            CHECK_EQ(data.outputs[0].size, 8);
        }
        CHECK(data.discards && data.writes_frag_depth && data.reads_builtins);
        Program const many = linked_ok(plain_vertex_300, "#version 300 es\nprecision mediump float;\nlayout(location = 3) out vec4 a;\nlayout(location = 0) out ivec2 b[2];\nlayout(location = 2) out uint c;\nvoid main() { a = vec4(1.0); b[1] = ivec2(1); c = 1u; gl_FragDepth = 0.5; }\n");
        CHECK_EQ(many.outputs.size(), 3u);
        if (many.outputs.size() == 3) {
            CHECK_EQ(many.outputs[0].name, std::string("a"));
            CHECK_EQ(many.outputs[0].location, 3);
            CHECK_EQ(many.outputs[1].location, 0);
            CHECK_EQ(many.outputs[1].size, 2);
            CHECK_EQ(many.outputs[1].type, gl_ivec2);
            CHECK_EQ(many.outputs[2].type, gl_uint);
        }
        CHECK(many.writes_frag_depth && !many.discards);
    }

    // Transform feedback: where each recorded varying is in a vertex's record.
    {
        char const* vertex = "#version 300 es\nin vec2 p;\nout vec3 a;\nout float b[3];\nflat out ivec2 c;\nout mat2 d;\nout vec4 unrecorded;\nvoid main() { a = vec3(p, 1.0); b[2] = p.x; c = ivec2(1); d = mat2(1.0); unrecorded = vec4(1.0); gl_Position = vec4(p, 0.0, 1.0); gl_PointSize = 2.0; }\n";
        char const* fragment = "#version 300 es\nprecision mediump float;\nin vec3 a;\nout vec4 o;\nvoid main() { o = vec4(a, 1.0); }\n";
        LinkOptions together;
        together.feedback_varyings = { "a", "b", "gl_Position", "c", "b[1]", "d", "gl_PointSize" };
        Program const interleaved = linked_ok(vertex, fragment, together);
        CHECK_EQ(interleaved.feedback.size(), 7u);
        if (interleaved.feedback.size() == 7) {
            int const offsets[] = { 0, 12, 24, 40, 48, 52, 68 };
            GlType const types[] = { gl_vec3, gl_float, gl_vec4, gl_ivec2, gl_float, gl_mat2, gl_float };
            int const sizes[] = { 1, 3, 1, 1, 1, 1, 1 };
            for (std::size_t i = 0; i < 7; ++i) {
                CHECK_EQ(interleaved.feedback[i].offset, offsets[i]);
                CHECK_EQ(interleaved.feedback[i].type, types[i]);
                CHECK_EQ(interleaved.feedback[i].size, sizes[i]);
                CHECK_EQ(interleaved.feedback[i].buffer, 0);
            }
            CHECK_EQ(interleaved.feedback[4].name, std::string("b[1]"));
        }
        CHECK_EQ(interleaved.feedback_strides.size(), 1u);
        if (!interleaved.feedback_strides.empty())
            CHECK_EQ(interleaved.feedback_strides[0], 72);
        LinkOptions apart = together;
        apart.feedback_separate = true;
        Program const separate = linked_ok(vertex, fragment, apart);
        CHECK_EQ(separate.feedback_strides.size(), 7u);
        if (separate.feedback.size() == 7 && separate.feedback_strides.size() == 7) {
            CHECK_EQ(separate.feedback[3].buffer, 3);
            CHECK_EQ(separate.feedback[3].offset, 0);
            CHECK_EQ(separate.feedback_strides[1], 12);
            CHECK_EQ(separate.feedback_strides[5], 16);
        }
        LinkOptions wrong;
        wrong.feedback_varyings = { "nothing" };
        CHECK(!linked(vertex, fragment, wrong).ok);
        wrong.feedback_varyings = { "a", "a" };
        CHECK(!linked(vertex, fragment, wrong).ok);
        wrong.feedback_varyings = { "b[3]" };
        CHECK(!linked(vertex, fragment, wrong).ok);
        wrong.feedback_varyings = { "a[0]" };
        CHECK(!linked(vertex, fragment, wrong).ok);
    }

    // gl_FragColor goes to every draw buffer where there is more than one
    // to go to; the program still lists it once.
    {
        Options two;
        two.language = Language::WebGL2;
        two.limits.max_draw_buffers = 4;
        Program const program = linked_ok(plain_vertex, plain_fragment, {}, &two);
        CHECK_EQ(program.outputs.size(), 1u);
        Program const one = linked_ok(plain_vertex, plain_fragment);
        CHECK(program.fragment.size() > one.fragment.size());
    }
}

// Shaders that use the language broadly: they must link, and their modules
// are among those tools/glsl-validate.sh hands to spirv-val.
void test_broad_programs()
{
    char const* vertex = R"(attribute vec3 a_position;
attribute vec3 a_normal;
attribute vec2 a_uv;
uniform mat4 u_model;
uniform mat4 u_view_projection;
uniform mat3 u_normal_matrix;
uniform float u_time;
uniform vec3 u_offsets[4];
uniform int u_which;
varying vec3 v_normal;
varying vec2 v_uv;
varying vec3 v_world;
varying float v_fog[2];
struct Wave { vec2 direction; float steepness; float length; };
uniform Wave u_waves[3];
vec3 wave(Wave w, vec3 p, inout vec3 tangent) {
    float k = 6.2831853 / w.length;
    float c = sqrt(9.8 / k);
    vec2 d = normalize(w.direction);
    float f = k * (dot(d, p.xz) - c * u_time);
    float a = w.steepness / k;
    tangent += vec3(-d.x * d.x * w.steepness * sin(f), d.x * w.steepness * cos(f), -d.x * d.y * w.steepness * sin(f));
    return vec3(d.x * a * cos(f), a * sin(f), d.y * a * cos(f));
}
void main() {
    vec3 p = a_position + u_offsets[u_which];
    vec3 tangent = vec3(1.0, 0.0, 0.0);
    for (int i = 0; i < 3; i++) p += wave(u_waves[i], a_position, tangent);
    vec4 world = u_model * vec4(p, 1.0);
    v_world = world.xyz;
    v_normal = normalize(u_normal_matrix * a_normal + tangent * 0.01);
    v_uv = a_uv;
    v_fog[0] = clamp(length(world.xyz) / 100.0, 0.0, 1.0);
    v_fog[1] = exp(-v_fog[0] * 2.0);
    gl_Position = u_view_projection * world;
    gl_PointSize = 2.0 + v_fog[1];
}
)";
    char const* fragment = R"(#extension GL_OES_standard_derivatives : enable
precision highp float;
varying vec3 v_normal;
varying vec2 v_uv;
varying vec3 v_world;
varying float v_fog[2];
struct Light { vec3 position; vec3 color; float range; bool enabled; };
uniform Light u_lights[4];
uniform sampler2D u_albedo;
uniform sampler2D u_layers[3];
uniform samplerCube u_environment;
uniform vec3 u_eye;
uniform bvec2 u_switches;
const float PI = 3.14159265;
#define SATURATE(x) clamp(x, 0.0, 1.0)
float fresnel(float cosine, float f0) { return f0 + (1.0 - f0) * pow(1.0 - cosine, 5.0); }
vec3 shade(Light light, vec3 n, vec3 v, vec3 albedo) {
    if (!light.enabled) return vec3(0.0);
    vec3 to_light = light.position - v_world;
    float distance_to = length(to_light);
    if (distance_to > light.range) return vec3(0.0);
    vec3 l = to_light / distance_to;
    vec3 h = normalize(l + v);
    float diffuse = max(dot(n, l), 0.0);
    float specular = pow(SATURATE(dot(n, h)), 32.0) * fresnel(SATURATE(dot(h, v)), 0.04);
    float falloff = 1.0 - smoothstep(0.0, light.range, distance_to);
    return (albedo * diffuse / PI + specular) * light.color * falloff;
}
void main() {
    vec3 n = normalize(v_normal);
    if (!gl_FrontFacing) n = -n;
    vec3 v = normalize(u_eye - v_world);
    vec4 albedo = texture2D(u_albedo, v_uv);
    if (albedo.a < 0.1) discard;
    vec3 detail = vec3(0.0);
    for (int i = 0; i < 3; i++) detail += texture2D(u_layers[i], v_uv * float(i + 2)).rgb / 3.0;
    vec3 color = vec3(0.0);
    for (int i = 0; i < 4; i++) color += shade(u_lights[i], n, v, albedo.rgb * detail);
    vec3 reflected = textureCube(u_environment, reflect(-v, n)).rgb;
    color = mix(color, reflected, fresnel(SATURATE(dot(n, v)), 0.04) * float(u_switches.x));
    float edge = fwidth(v_uv.x) + abs(dFdy(v_uv.y));
    color *= 1.0 - SATURATE(edge * 10.0) * float(u_switches.y);
    color = mix(vec3(0.5, 0.6, 0.7), color, v_fog[1]) + gl_FragCoord.z * 0.001 + gl_DepthRange.diff * 0.0;
    gl_FragColor = vec4(pow(color, vec3(1.0 / 2.2)), albedo.a);
}
)";
    Options options;
    options.extensions.standard_derivatives = true;
    Program const program = linked_ok(vertex, fragment, {}, &options);
    CHECK(program.reads_builtins && program.discards);
    CHECK_EQ(program.sampler_bindings, 5);
    CHECK_EQ(program.attributes.size(), 3u);

    char const* vertex_300 = R"(#version 300 es
precision highp sampler2DArray;
layout(location = 0) in vec3 a_position;
layout(location = 3) in ivec4 a_bones;
in vec4 a_weights;
in mat4 a_instance;
layout(std140) uniform Skin { mat4 bones[8]; mat3x4 rows[2]; } skin;
uniform Camera { mat4 view; mat4 projection; vec3 eye; float near_plane; uint flags; };
uniform sampler2DArray u_displacement;
out vec3 v_world;
flat out uint v_id;
out vec2 v_uv[2];
out struct Surface { vec3 normal; float height; } v_surface;
mat4 blend(ivec4 which, vec4 weights) {
    mat4 total = mat4(0.0);
    for (int i = 0; i < 4; ++i) total += skin.bones[which[i] & 7] * weights[i];
    return total;
}
void main() {
    mat4 pose = blend(a_bones, a_weights) * a_instance;
    float height = textureLod(u_displacement, vec3(a_position.xz, float(gl_InstanceID % 3)), 0.0).r;
    vec4 world = pose * vec4(a_position + vec3(0.0, height, 0.0), 1.0);
    v_world = world.xyz;
    v_id = uint(gl_VertexID) ^ (flags << 4);
    v_uv = vec2[2](a_position.xy, a_position.yz * mat2(skin.rows[1]));
    v_surface.normal = normalize(transpose(inverse(mat3(pose))) * vec3(0.0, 1.0, 0.0));
    v_surface.height = height;
    gl_Position = projection * view * world;
}
)";
    char const* fragment_300 = R"(#version 300 es
precision highp float;
precision highp int;
precision highp sampler3D;
precision highp sampler2DShadow;
precision highp usampler2D;
in vec3 v_world;
flat in uint v_id;
in vec2 v_uv[2];
in struct Surface { vec3 normal; float height; } v_surface;
uniform Camera { mat4 view; mat4 projection; vec3 eye; float near_plane; uint flags; };
uniform sampler3D u_noise;
uniform sampler2DShadow u_shadow;
uniform usampler2D u_ids;
uniform mat4 u_light_matrix;
layout(location = 0) out vec4 o_color;
layout(location = 1) out uvec2 o_ids;
layout(location = 2) out vec4 o_normal;
const vec3 palette[4] = vec3[](vec3(0.9, 0.1, 0.1), vec3(0.1, 0.9, 0.1), vec3(0.1, 0.1, 0.9), vec3(0.9, 0.9, 0.1));
uint hash(uint x) { x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16; return x; }
float noise(vec3 p, int octaves) {
    float total = 0.0;
    float scale = 1.0;
    int i = 0;
    do {
        total += texture(u_noise, p * scale).r / scale;
        scale *= 2.0;
    } while (++i < octaves);
    return total;
}
void main() {
    vec4 in_light = u_light_matrix * vec4(v_world, 1.0);
    float lit = textureProj(u_shadow, in_light) * 0.5 + textureProjOffset(u_shadow, in_light, ivec2(1, 0)) * 0.5;
    uint id = hash(v_id) + texelFetch(u_ids, ivec2(gl_FragCoord.xy) % textureSize(u_ids, 0), 0).r;
    vec3 base = palette[id % 4u];
    switch (flags & 3u) {
    case 0u:
        base *= noise(v_world, 3);
        break;
    case 1u:
        base = mix(base, vec3(v_uv[0], v_uv[1].x), 0.5);
    case 2u:
        base += float(bitCountish(id)) * 0.0;
        break;
    default:
        base = vec3(isnan(v_surface.height) ? 1.0 : 0.0);
    }
    o_color = vec4(base * lit, 1.0);
    o_ids = uvec2(id, uint(floatBitsToInt(v_surface.height)));
    o_normal = vec4(normalize(v_surface.normal) * 0.5 + 0.5, gl_FragCoord.z);
    gl_FragDepth = gl_FragCoord.z + dFdx(v_surface.height) * 0.0;
}
)";
    // bitCountish is not a function: the shader above is refused for it and
    // for nothing else.
    CHECK(fails_at(Stage::Fragment, fragment_300, 43));
    std::string fixed = fragment_300;
    fixed.replace(fixed.find("float(bitCountish(id))"), std::strlen("float(bitCountish(id))"), "float(id >> 30)");
    LinkOptions feedback;
    feedback.feedback_varyings = { "v_world", "v_uv", "gl_Position" };
    Program const second = linked_ok(vertex_300, fixed, feedback);
    CHECK_EQ(second.blocks.size(), 2u);
    CHECK_EQ(second.outputs.size(), 3u);
    CHECK_EQ(second.feedback.size(), 3u);
    CHECK(second.writes_frag_depth);
    CHECK(uniform_is(second, "Skin.bones[0]", gl_mat4, 8, 0, 64, 16));
    CHECK(uniform_is(second, "eye", gl_vec3, 1, 128));
    CHECK(uniform_is(second, "near_plane", gl_float, 1, 140));
    CHECK(uniform_is(second, "flags", gl_uint, 1, 144));
    if (Uniform const* noise = uniform_named(second, "u_noise"))
        CHECK_EQ(noise->type, gl_sampler_3d);
}

// Garbage in bounded time: every source the tests above compiled, cut
// short, spliced and scribbled on, and the shapes meant to exhaust a
// compiler. Nothing here may crash, hang or grow without bound.
void test_hostile_input()
{
    auto const started = std::chrono::steady_clock::now();
    std::vector<std::pair<Stage, std::string>> const seeds = g_sources;
    Options one;
    Options two;
    two.language = Language::WebGL2;
    Compiled const partner_vertex = compile(Stage::Vertex, plain_vertex, one);
    Compiled const partner_fragment = compile(Stage::Fragment, plain_fragment, one);
    Compiled const partner_vertex_300 = compile(Stage::Vertex, plain_vertex_300, two);
    Compiled const partner_fragment_300 = compile(Stage::Fragment, plain_fragment_300, two);
    int tried = 0;
    int accepted = 0;
    auto const attempt = [&](Stage stage, std::string const& source) {
        ++tried;
        bool const es3 = source.rfind("#version 300 es", 0) == 0;
        Compiled const result = compile(stage, source, es3 ? two : one);
        if (!result.ok())
            return;
        ++accepted;
        // What still compiles is linked too: the generator sees it.
        Shader const& vertex = stage == Stage::Vertex ? *result.shader : es3 ? *partner_vertex_300.shader
                                                                              : *partner_vertex.shader;
        Shader const& fragment = stage == Stage::Fragment ? *result.shader : es3 ? *partner_fragment_300.shader
                                                                                  : *partner_fragment.shader;
        Program const program = link(vertex, fragment, LinkOptions {});
        if (program.ok && (!well_formed(program.vertex) || !well_formed(program.fragment)))
            CHECK(false);
    };
    std::uint32_t state = 0x9e3779b9u;
    auto const random = [&]() {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return state;
    };
    char const* const scraps[] = { "(", ")", "{", "}", "[", "]", ";", ",", ".", "=", "+", "#", "\n", "\\\n", "/*", "//", "?", ":", "1e999", "0x", "struct", "for", "while",
        "switch", "case", "uniform", "in", "out", "void", "float", "[9999999]", "++", "<<", "#define A A A\n", "#if", "#else\n", "#endif\n", "layout(", "const", "return", "\x80", "$" };
    std::size_t at_seed = 0;
    for (auto const& seed : seeds) {
        std::string const& source = seed.second;
        if (source.size() > 6000 || source.empty())
            continue;
        ++at_seed;
        // Cut short at a few places.
        for (std::size_t cut = 1; cut <= 3; ++cut)
            attempt(seed.first, source.substr(0, source.size() * cut / 4 + random() % 7));
        // Scribbled on: bytes removed, doubled, swapped and replaced.
        for (int round = 0; round < 3; ++round) {
            std::string changed = source;
            int const edits = 1 + static_cast<int>(random() % 4);
            for (int edit = 0; edit < edits && !changed.empty(); ++edit) {
                std::size_t const where = random() % changed.size();
                switch (random() % 5) {
                case 0:
                    changed.erase(where, 1 + random() % 6);
                    break;
                case 1:
                    changed.insert(where, changed.substr(where, 1 + random() % 12));
                    break;
                case 2:
                    changed[where] = static_cast<char>(32 + random() % 95);
                    break;
                case 3:
                    changed.insert(where, scraps[random() % (sizeof scraps / sizeof scraps[0])]);
                    break;
                default:
                    std::swap(changed[where], changed[random() % changed.size()]);
                    break;
                }
            }
            attempt(seed.first, changed);
        }
        // Spliced with another source.
        if (at_seed % 4 == 0) {
            std::string const& other = seeds[random() % seeds.size()].second;
            if (!other.empty())
                attempt(seed.first, source.substr(0, random() % source.size()) + other.substr(random() % other.size()));
        }
    }

    // The shapes meant to exhaust a compiler.
    auto const repeat = [](std::string const& piece, int count) {
        std::string out;
        for (int i = 0; i < count; ++i)
            out += piece;
        return out;
    };
    std::string const head = "precision mediump float;\n";
    attempt(Stage::Fragment, head + "void main() { float x = " + repeat("(", 100000) + "1.0" + repeat(")", 100000) + "; }\n");
    attempt(Stage::Fragment, head + "void main() { float x = " + repeat("-", 100000) + "1.0; }\n");
    attempt(Stage::Fragment, head + "void main() { float x = 1.0" + repeat(" + 1.0", 100000) + "; }\n");
    attempt(Stage::Fragment, head + "void main() { float x = 1.0; x = " + repeat("x = ", 50000) + "1.0; }\n");
    attempt(Stage::Fragment, head + "void main() { float x = true ? 1.0 : " + repeat("true ? 1.0 : ", 50000) + "2.0; }\n");
    attempt(Stage::Fragment, head + "void main() " + repeat("{", 100000) + repeat("}", 100000) + "\n");
    attempt(Stage::Fragment, head + "void main() { " + repeat("if (true) ", 100000) + "; }\n");
    attempt(Stage::Fragment, head + "void main() { if (true) { } " + repeat("else if (true) { } ", 20000) + "}\n");
    attempt(Stage::Fragment, head + "void main() { " + repeat("for (int i = 0; i < 2; i++) ", 5000) + "; }\n");
    attempt(Stage::Fragment, head + "void main() { vec4 v = vec4(1.0)" + repeat(".xyzw", 100000) + "; }\n");
    attempt(Stage::Fragment, head + "void main() { float a[2]; float x = a" + repeat("[0]", 100000) + "; }\n");
    attempt(Stage::Fragment, head + "void main() { float x = " + repeat("sin(", 100000) + "1.0" + repeat(")", 100000) + "; }\n");
    attempt(Stage::Fragment, head + repeat("struct S { ", 100000) + "float x;" + repeat(" };", 100000) + "\nvoid main() { }\n");
    attempt(Stage::Fragment, head + "struct S { float a" + repeat(", a", 100000) + "; };\nvoid main() { }\n");
    attempt(Stage::Fragment, head + "void main() { float a[2147483647]; float b[2147483647]; a = b; }\n");
    attempt(Stage::Fragment, head + "uniform float u[2147483647];\nvoid main() { gl_FragColor = vec4(u[0]); }\n");
    attempt(Stage::Fragment, head + "struct A { float a[60000]; }; struct B { A a[60000]; }; struct C { B b[60000]; }; uniform C c[60000];\nvoid main() { gl_FragColor = vec4(c[1].b[2].a[3].a[4]); }\n");
    attempt(Stage::Fragment, head + "struct A { sampler2D s[60000]; }; struct B { A a[60000]; }; uniform B b;\nvoid f(B p) { }\nvoid main() { f(b); }\n");
    attempt(Stage::Fragment, head + "uniform sampler2D s[1000];\nvec4 f(sampler2D a, sampler2D b, sampler2D c, sampler2D d) { return texture2D(a, vec2(0.0)); }\nvoid main() { for (int i = 0; i < 1000; i++) gl_FragColor += f(s[i], s[i], s[i], s[i]); }\n");
    attempt(Stage::Fragment, head + "#define A B B B B B B B B\n#define B C C C C C C C C\n#define C D D D D D D D D\n#define D E E E E E E E E\n#define E F F F F F F F F\n#define F G G G G G G G G\n#define G H H H H H H H H\n#define H 1.0 +\nvoid main() { float x = A 1.0; }\n");
    attempt(Stage::Fragment, head + "#define F(x) F(x) F(x)\nvoid main() { float y = F(F(F(F(F(F(F(F(1.0)))))))); }\n");
    attempt(Stage::Fragment, head + "#define G(x) x x\nvoid main() { " + repeat("G(", 60) + "1.0;" + repeat(")", 60) + " }\n");
    attempt(Stage::Fragment, head + repeat("#if 1\n", 100000) + "void main() { }\n");
    attempt(Stage::Fragment, head + "#if " + repeat("(", 100000) + "1" + repeat(")", 100000) + "\n#endif\nvoid main() { }\n");
    attempt(Stage::Fragment, head + "#if " + repeat("!", 100000) + "1\n#endif\nvoid main() { }\n");
    attempt(Stage::Fragment, head + "#define X(" + repeat("a,", 50000) + "b) 1\nvoid main() { }\n");
    attempt(Stage::Fragment, head + "void main() { float " + std::string(1 << 20, 'a') + "; }\n");
    attempt(Stage::Fragment, std::string(5u << 20, ' '));
    attempt(Stage::Fragment, std::string(1 << 20, '\n') + "x");
    attempt(Stage::Fragment, repeat("x;", 1 << 19));
    attempt(Stage::Fragment, head + repeat("void f", 1) + repeat("() { } void f", 0) + "() { }\n" + repeat("float g(float x) { return x; }\n", 1) + "void main() { float y = " + repeat("g(", 250) + "1.0" + repeat(")", 250) + "; }\n");
    {
        std::string chain = head;
        for (int i = 0; i < 20000; ++i)
            chain += "float f" + std::to_string(i + 1) + "(float x) { return " + (i == 0 ? std::string("x") : "f" + std::to_string(i) + "(x)") + "; }\n";
        chain += "void main() { gl_FragColor = vec4(f20000(1.0)); }\n";
        attempt(Stage::Fragment, chain);
    }
    attempt(Stage::Fragment, "#version 300 es\nprecision mediump float;\nout vec4 c;\nvoid main() { switch (1) { " + repeat("case 1: ", 1) + [&] {
        std::string cases;
        for (int i = 2; i < 40000; ++i)
            cases += "case " + std::to_string(i) + ": ";
        return cases;
    }() + "c = vec4(1.0); } }\n");
    attempt(Stage::Fragment, "#version 300 es\nprecision mediump float;\nout vec4 c;\nuniform B { float a[40000]; };\nvoid main() { float b[40000] = a; c = vec4(b[1]) + vec4(a == b); }\n");
    attempt(Stage::Fragment, "#version 300 es\nprecision mediump float;\nout vec4 c;\nconst float a[4] = float[4](1.0, 2.0, 3.0, 4.0);\nvoid main() { c = vec4(float[40000](" + repeat("1.0, ", 39999) + "1.0)[3]); }\n");
    attempt(Stage::Fragment, "#version 300 es\nprecision mediump float;\nout vec4 c;\nstruct S { float a[30000]; };\nconst S s = S(float[30000](" + repeat("1.0, ", 29999) + "1.0));\nvoid main() { S t = s; S u = S(s.a); c = vec4(t == u ? S(S(s.a).a).a[5] : 0.0); }\n");
    attempt(Stage::Vertex, "#version 300 es\nin vec4 a;\n" + repeat("uniform B", 1) + " { mat4 m[1000]; } b[4000];\nvoid main() { gl_Position = b[3999].m[999] * a; }\n");
    attempt(Stage::Vertex, [&] {
        std::string many = "void main() { float x = 0.0;\n";
        for (int i = 0; i < 30000; ++i)
            many += "{ float y" + std::to_string(i) + " = x; x += y" + std::to_string(i) + "; }\n";
        return many + "gl_Position = vec4(x); }\n";
    }());

    double const seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    CHECK(tried > 500);
    CHECK(accepted > 20);
    CHECK(seconds < 60.0);
    std::cout << "     " << tried << " hostile sources, " << accepted << " of them still shaders, in " << seconds << " s\n";
}

}

int main()
{
    test_constant_folding();
    test_language();
    test_webgl_rules();
    test_link();
    test_broad_programs();
    test_hostile_input();
    std::cout << "     " << g_modules << " programs linked\n";
    return test::report("glsl");
}
