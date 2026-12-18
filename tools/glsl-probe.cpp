// A developer's probe for the shading language compiler: compiles shaders
// and links programs from files and says what came of it. Not part of the
// engine or its tests; tools/glsl-validate.sh and tools/glsl-corpus.py
// build and drive it.
//
//   glsl-probe compile <vert|frag> <file> [options]
//       Prints the log; exits 0 when the shader compiled.
//   glsl-probe batch [options]
//       Reads "<v|f> <path>" lines; prints "<path>\t<1|0>\t<first log line>".
//   glsl-probe link <vertex file> <fragment file> <out prefix> [options]
//       Writes <prefix>.vert.spv and <prefix>.frag.spv and prints the
//       program's reflection; exits 0 when the program linked.
//
// Options: --webgl1, --webgl2 (the default is by the source's #version),
// --no-extensions (the default has every WebGL 1 extension enabled).

#include "gpu/glsl/Compiler.h"

#include <cstdio>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

using namespace sashfold::gpu::glsl;

namespace {

bool read_file(std::string const& path, std::string& out)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return false;
    std::ostringstream buffer;
    buffer << file.rdbuf();
    out = buffer.str();
    return true;
}

struct Settings {
    int forced = 0;
    bool extensions = true;
};

Options options_for(std::string const& source, Settings const& settings)
{
    Options options;
    bool const es3 = source.find("#version 300 es") != std::string::npos;
    options.language = settings.forced == 1 ? Language::WebGL1 : settings.forced == 2 ? Language::WebGL2
        : es3 ? Language::WebGL2
              : Language::WebGL1;
    if (settings.extensions) {
        options.extensions.standard_derivatives = true;
        options.extensions.frag_depth = true;
        options.extensions.draw_buffers = true;
        options.extensions.shader_texture_lod = true;
    }
    return options;
}

bool write_words(std::string const& path, std::vector<std::uint32_t> const& words)
{
    std::ofstream file(path, std::ios::binary);
    file.write(reinterpret_cast<char const*>(words.data()), static_cast<std::streamsize>(words.size() * sizeof(std::uint32_t)));
    return file.good();
}

}

int main(int argc, char** argv)
{
    std::vector<std::string> args;
    Settings settings;
    for (int i = 1; i < argc; ++i) {
        std::string const arg = argv[i];
        if (arg == "--webgl1")
            settings.forced = 1;
        else if (arg == "--webgl2")
            settings.forced = 2;
        else if (arg == "--no-extensions")
            settings.extensions = false;
        else
            args.push_back(arg);
    }
    if (args.size() == 3 && args[0] == "compile") {
        std::string source;
        if (!read_file(args[2], source)) {
            std::fprintf(stderr, "cannot read %s\n", args[2].c_str());
            return 2;
        }
        Compiled const compiled = compile(args[1] == "vert" ? Stage::Vertex : Stage::Fragment, source, options_for(source, settings));
        std::fputs(compiled.log.c_str(), stdout);
        return compiled.ok() ? 0 : 1;
    }
    if (args.size() == 1 && args[0] == "batch") {
        std::string line;
        while (std::getline(std::cin, line)) {
            if (line.size() < 3)
                continue;
            std::string const path = line.substr(2);
            std::string source;
            if (!read_file(path, source)) {
                std::printf("%s\t-\tunreadable\n", path.c_str());
                continue;
            }
            Compiled const compiled = compile(line[0] == 'v' ? Stage::Vertex : Stage::Fragment, source, options_for(source, settings));
            std::string first = compiled.log.substr(0, compiled.log.find('\n'));
            std::printf("%s\t%d\t%s\n", path.c_str(), compiled.ok() ? 1 : 0, first.c_str());
            std::fflush(stdout);
        }
        return 0;
    }
    if (args.size() == 4 && args[0] == "link") {
        std::string vertex_source;
        std::string fragment_source;
        if (!read_file(args[1], vertex_source) || !read_file(args[2], fragment_source)) {
            std::fprintf(stderr, "cannot read the sources\n");
            return 2;
        }
        Options const options = options_for(vertex_source, settings);
        Compiled const vertex = compile(Stage::Vertex, vertex_source, options);
        Compiled const fragment = compile(Stage::Fragment, fragment_source, options);
        std::fputs(vertex.log.c_str(), stdout);
        std::fputs(fragment.log.c_str(), stdout);
        if (!vertex.ok() || !fragment.ok())
            return 1;
        Program const program = link(*vertex.shader, *fragment.shader, LinkOptions {});
        std::fputs(program.log.c_str(), stdout);
        if (!program.ok)
            return 1;
        write_words(args[3] + ".vert.spv", program.vertex);
        write_words(args[3] + ".frag.spv", program.fragment);
        for (Attribute const& attribute : program.attributes)
            std::printf("attribute %s type 0x%04X location %d\n", attribute.name.c_str(), attribute.type, attribute.location);
        for (Uniform const& uniform : program.uniforms)
            std::printf("uniform %s type 0x%04X size %d block %d offset %d array_stride %d matrix_stride %d binding %d\n", uniform.name.c_str(),
                uniform.type, uniform.size, uniform.block, uniform.offset, uniform.array_stride, uniform.matrix_stride, uniform.binding);
        for (UniformBlock const& block : program.blocks)
            std::printf("block %s binding %d size %d\n", block.name.c_str(), block.binding, block.size);
        for (Output const& output : program.outputs)
            std::printf("output %s type 0x%04X size %d location %d\n", output.name.c_str(), output.type, output.size, output.location);
        std::printf("default block %d bytes, %d sampler bindings\n", program.default_block_size, program.sampler_bindings);
        return 0;
    }
    std::fprintf(stderr, "usage: glsl-probe compile <vert|frag> <file> | batch | link <vertex> <fragment> <prefix>\n");
    return 2;
}
