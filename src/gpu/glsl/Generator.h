#pragma once

// One stage's tree written out as a SPIR-V module, once the linker has
// given everything its place.

#include "gpu/glsl/Tree.h"

#include <string>
#include <vector>

namespace sashfold::gpu::glsl {

// A vertex output, or one element of one, recorded by transform feedback.
struct Capture {
    Variable const* variable = nullptr;
    // -1 for the whole of it.
    int element = -1;
    int buffer = 0;
    int offset = 0;
    int stride = 0;
};

// Where the linker put what a stage declares.
struct StagePlan {
    struct Slot {
        // An attribute's, a varying's or a fragment output's location; a
        // varying with none is not passed between the stages.
        int location = -1;
        // A uniform's bytes in the default block.
        int offset = -1;
        // A uniform's first sampler binding.
        int binding = -1;
    };
    // By Variable::index.
    std::vector<Slot> slots;
    // By place in ShaderData::blocks, -1 for a block not in the program.
    std::vector<int> block_bindings;
    std::vector<Capture> captures;
    // The first location no varying has.
    int free_location = 0;
    // gl_FragColor goes to every draw buffer, not the first alone.
    int frag_color_buffers = 1;
};

struct Generated {
    bool ok = false;
    std::string error;
    std::vector<std::uint32_t> words;
};

Generated generate(ShaderData const& shader, StagePlan const& plan);

}
