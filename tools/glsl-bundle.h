#pragma once

// The bundles of shader pairs under tests/glsl, as the developer's tools
// read them (glsl-exec.cpp draws them, glsl-probe.cpp writes them out as
// files). A bundle is a text file of pairs:
//
//   ### name
//   --- vertex            (left out: the bundle's plain vertex shader)
//   ...
//   --- fragment          (left out: the bundle's plain fragment shader)
//   ...
//   --- points            (drawn as points, not triangles)
//   --- expect-green      (not compared: our own picture must be green)
//
// A bundle whose file name has "300" in it is GLSL ES 3.00 and each of its
// shaders is given the #version line and default precisions; the others
// are GLSL ES 1.00 and given default precisions. The plain vertex shader
// passes v_uv, the position in [0, 1]; the plain fragment shader shows
// v_color.

#include <fstream>
#include <string>
#include <vector>

namespace glsl_bundle {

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

inline char const* const prelude_300 = "#version 300 es\nprecision highp float;\nprecision highp int;\nprecision highp sampler3D;\nprecision highp sampler2DArray;\n"
                                       "precision highp sampler2DShadow;\nprecision highp samplerCubeShadow;\nprecision highp sampler2DArrayShadow;\n"
                                       "precision highp isampler2D;\nprecision highp isampler3D;\nprecision highp isamplerCube;\nprecision highp isampler2DArray;\n"
                                       "precision highp usampler2D;\nprecision highp usampler3D;\nprecision highp usamplerCube;\nprecision highp usampler2DArray;\n";
inline char const* const prelude_100 = "precision highp float;\nprecision highp int;\n";

inline std::vector<Pair> read_bundle(std::string const& path)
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
            into = nullptr;
        } else if (line.rfind("--- expect-green", 0) == 0 && !pairs.empty()) {
            pairs.back().expect_green = true;
            into = nullptr;
        } else if (into) {
            *into += line + "\n";
        }
    }
    finish();
    return pairs;
}

}
