#include "gpu/glsl/Compiler.h"

// What stands for the shading language compiler in a build that has none:
// every shader fails to compile, saying why, so the GL state links and a
// page is told rather than left with a context that draws nothing silently.

namespace sashfold::gpu::glsl {

Compiled compile(Stage, std::string_view, Options const&)
{
    Compiled compiled;
    compiled.log = "ERROR: 0:1: this build has no shading language compiler\n";
    return compiled;
}

Program link(Shader const&, Shader const&, LinkOptions const&)
{
    Program program;
    program.log = "This build has no shading language compiler.\n";
    return program;
}

}
