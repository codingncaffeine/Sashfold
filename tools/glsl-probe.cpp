// A developer's probe for the shading language compiler: compiles shaders
// and links programs from files and says what came of it. Not part of the
// engine or its tests; tools/glsl-validate.sh and tools/glsl-corpus.py
// build and drive it.
//
//   glsl-probe compile <vert|frag> <file> [options]
//       Prints the log; exits 0 when the shader compiled.
//   glsl-probe batch [options]
//       Reads "<v|f> <path>" lines (V or F: as a WebGL 2 context's);
//       prints "<path>\t<1|0>\t<first log line>".
//   glsl-probe batch-link <out folder> [options]
//       Reads the same lines; links each shader that compiles with a
//       partner made for it and writes the two modules into the folder.
//   glsl-probe fuzz <rounds> [out folder] [options]
//       Reads the same lines; garbles each shader so many times and
//       compiles and links what comes of it, writing the modules of what
//       links into the folder. For a build with sanitizers.
//   glsl-probe export <out folder> <bundle>...
//       Writes the shader pairs of tests/glsl's bundles as .vert and .frag
//       files.
//   glsl-probe link <vertex file> <fragment file> <out prefix> [options]
//       Writes <prefix>.vert.spv and <prefix>.frag.spv and prints the
//       program's reflection; exits 0 when the program linked.
//
// Options: --webgl1, --webgl2 (the default is by the source's #version),
// --no-extensions (the default has every WebGL 1 extension enabled).

#include "glsl-bundle.h"
#include "gpu/glsl/Compiler.h"
#include "gpu/glsl/Tree.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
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

// The other stage for a shader to be linked with: a vertex shader that
// declares what the fragment shader reads, or a fragment shader that writes
// one color.
std::string partner_for(Shader const& shader, bool& possible)
{
    ShaderData const& data = static_cast<ShaderData const&>(shader);
    bool const es3 = data.version() >= 300;
    std::string source = es3 ? "#version 300 es\n" : "";
    if (data.stage() == Stage::Vertex) {
        source += "precision mediump float;\n";
        source += es3 ? "out vec4 color;\nvoid main() { color = vec4(1.0); }\n" : "void main() { gl_FragColor = vec4(1.0); }\n";
        return source;
    }
    for (Variable const* variable : data.globals) {
        if (variable->storage != Storage::VaryingIn)
            continue;
        if (variable->type.is_struct()) {
            possible = false;
            continue;
        }
        if (variable->invariant)
            source += "invariant ";
        if (variable->flat)
            source += "flat ";
        if (variable->centroid)
            source += "centroid ";
        source += es3 ? "out " : "varying ";
        source += type_name(variable->type.element()) + " " + variable->name;
        if (variable->type.is_array())
            source += "[" + std::to_string(variable->type.array) + "]";
        source += ";\n";
    }
    source += "void main() { gl_Position = vec4(0.0); }\n";
    return source;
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
            // A capital letter: for a WebGL 2 context whatever the version.
            Settings for_line = settings;
            if (line[0] == 'V' || line[0] == 'F')
                for_line.forced = 2;
            Compiled const compiled = compile(line[0] == 'v' || line[0] == 'V' ? Stage::Vertex : Stage::Fragment, source, options_for(source, for_line));
            std::string first = compiled.log.substr(0, compiled.log.find('\n'));
            std::printf("%s\t%d\t%s\n", path.c_str(), compiled.ok() ? 1 : 0, first.c_str());
            std::fflush(stdout);
        }
        return 0;
    }
    if (args.size() == 2 && args[0] == "batch-link") {
        // Every shader that compiles is linked with a partner made for it
        // and its two modules are written out, for spirv-val to judge.
        std::string line;
        int linked = 0;
        int failed = 0;
        int skipped = 0;
        while (std::getline(std::cin, line)) {
            if (line.size() < 3)
                continue;
            std::string const path = line.substr(2);
            std::string source;
            if (!read_file(path, source))
                continue;
            Settings for_line = settings;
            if (line[0] == 'V' || line[0] == 'F')
                for_line.forced = 2;
            bool const is_vertex = line[0] == 'v' || line[0] == 'V';
            Options const options = options_for(source, for_line);
            Compiled const compiled = compile(is_vertex ? Stage::Vertex : Stage::Fragment, source, options);
            if (!compiled.ok())
                continue;
            bool possible = true;
            std::string const partner_source = partner_for(*compiled.shader, possible);
            Compiled const partner = compile(is_vertex ? Stage::Fragment : Stage::Vertex, partner_source, options);
            if (!possible || !partner.ok()) {
                ++skipped;
                continue;
            }
            Program const program = is_vertex ? link(*compiled.shader, *partner.shader, LinkOptions {}) : link(*partner.shader, *compiled.shader, LinkOptions {});
            std::string const name = path.substr(path.find_last_of('/') + 1);
            if (!program.ok) {
                ++failed;
                std::printf("%s\tLINK\t%s", name.c_str(), program.log.c_str());
                continue;
            }
            ++linked;
            write_words(args[1] + "/" + name + ".vert.spv", program.vertex);
            write_words(args[1] + "/" + name + ".frag.spv", program.fragment);
        }
        std::printf("%d linked, %d did not link, %d had no partner\n", linked, failed, skipped);
        return 0;
    }
    if ((args.size() == 2 || args.size() == 3) && args[0] == "fuzz") {
        // Every shader of the list cut short, scribbled on and spliced
        // with its neighbor, so many times each; what still compiles is
        // linked. Nothing may crash or hang: run it under the sanitizers.
        int const rounds = std::atoi(args[1].c_str());
        std::uint32_t state = 0x2545f491u;
        auto const random = [&]() {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            return state;
        };
        char const* const scraps[] = { "(", ")", "{", "}", "[", "]", ";", ",", ".", "=", "+", "#", "\n", "\\\n", "/*", "//", "?", ":", "1e999", "0x", "struct", "for",
            "while", "switch", "case", "uniform", "in", "out", "void", "float", "[9999999]", "++", "<<", "#define A A A\n", "#if", "#else\n", "#endif\n", "layout(", "const",
            "return", "\x80", "$", "sampler2D", "mat4", "inout", "discard", "gl_Position", "gl_FragColor", "%", "~", "u", "f", "e", "0", "-", "*", "/", "!", "&&", "||" };
        std::string line;
        std::string previous;
        long tried = 0;
        long compiled_count = 0;
        long linked = 0;
        double slowest = 0;
        std::string slowest_path;
        auto const started = std::chrono::steady_clock::now();
        while (std::getline(std::cin, line)) {
            if (line.size() < 3)
                continue;
            std::string const path = line.substr(2);
            std::string source;
            if (!read_file(path, source) || source.empty())
                continue;
            Settings for_line = settings;
            if (line[0] == 'V' || line[0] == 'F')
                for_line.forced = 2;
            bool const is_vertex = line[0] == 'v' || line[0] == 'V';
            for (int round = 0; round < rounds; ++round) {
                std::string changed = source;
                switch (round % 4) {
                case 0:
                    changed.resize(random() % changed.size());
                    break;
                case 3:
                    // Gentler: digits and operators become other digits
                    // and operators, so that most of these still compile
                    // and the code generator sees them.
                    for (int edit = 0; edit < 40; ++edit) {
                        char& c = changed[random() % changed.size()];
                        if (c >= '0' && c <= '9')
                            c = static_cast<char>('0' + random() % 10);
                        else if (c == '+' || c == '-' || c == '*' || c == '/')
                            c = "+-*/"[random() % 4];
                        else if (c == '<' || c == '>')
                            c = "<>"[random() % 2];
                        else if (c == 'x' || c == 'y' || c == 'z' || c == 'w')
                            c = "xyzw"[random() % 4];
                    }
                    break;
                case 1:
                    for (int edit = 0, edits = 1 + static_cast<int>(random() % 5); edit < edits && !changed.empty(); ++edit) {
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
                    break;
                default:
                    if (!previous.empty())
                        changed = changed.substr(0, random() % changed.size()) + previous.substr(random() % previous.size());
                    break;
                }
                auto const before = std::chrono::steady_clock::now();
                Options const options = options_for(changed, for_line);
                Compiled const compiled = compile(is_vertex ? Stage::Vertex : Stage::Fragment, changed, options);
                ++tried;
                if (compiled.ok()) {
                    ++compiled_count;
                    bool possible = true;
                    Compiled const partner = compile(is_vertex ? Stage::Fragment : Stage::Vertex, partner_for(*compiled.shader, possible), options);
                    if (possible && partner.ok()) {
                        Program const program = is_vertex ? link(*compiled.shader, *partner.shader, LinkOptions {}) : link(*partner.shader, *compiled.shader, LinkOptions {});
                        linked += program.ok ? 1 : 0;
                        if (program.ok && args.size() == 3) {
                            write_words(args[2] + "/garbled-" + std::to_string(linked) + ".vert.spv", program.vertex);
                            write_words(args[2] + "/garbled-" + std::to_string(linked) + ".frag.spv", program.fragment);
                        }
                    }
                }
                double const took = std::chrono::duration<double>(std::chrono::steady_clock::now() - before).count();
                if (took > slowest) {
                    slowest = took;
                    slowest_path = path;
                }
            }
            previous = source;
        }
        double const total = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        std::printf("%ld garbled shaders in %.1f s: %ld still compiled, %ld of those linked; the slowest took %.3f s (%s)\n", tried, total, compiled_count, linked, slowest,
            slowest_path.c_str());
        return 0;
    }
    if (args.size() >= 3 && args[0] == "export") {
        // The pairs of tests/glsl's bundles as files: <bundle>.<pair>.vert
        // and .frag.
        std::size_t written = 0;
        for (std::size_t i = 2; i < args.size(); ++i) {
            std::string stem = args[i].substr(args[i].find_last_of('/') + 1);
            stem = stem.substr(0, stem.find_last_of('.'));
            for (glsl_bundle::Pair const& pair : glsl_bundle::read_bundle(args[i])) {
                std::ofstream(args[1] + "/" + stem + "." + pair.name + ".vert") << pair.vertex;
                std::ofstream(args[1] + "/" + stem + "." + pair.name + ".frag") << pair.fragment;
                ++written;
            }
        }
        std::printf("%zu pairs written\n", written);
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
