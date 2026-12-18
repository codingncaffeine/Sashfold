#pragma once

// The rules that need a whole shader to judge: no function calls itself,
// every function called is defined, GLSL ES 1.00's loops and indices stay
// within what WebGL takes, and the uniforms used fit the context. It also
// marks what main reaches and what that uses.

#include "gpu/glsl/Tree.h"

namespace sashfold::gpu::glsl {

void check(ShaderData& shader, Log& log);

}
