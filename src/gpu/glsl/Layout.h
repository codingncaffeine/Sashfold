#pragma once

// Where things are: a uniform's bytes in its block as std140 lays them
// out, the names a program's uniforms are known by, and how many of the
// context's vectors a set of uniforms or varyings takes.

#include "gpu/glsl/Tree.h"

#include <string>
#include <vector>

namespace sashfold::gpu::glsl {

struct Std140 {
    int align = 4;
    int size = 0;
    // From one element of an array to the next, 0 for what is not an array.
    int stride = 0;
};

// A sampler, and a structure of nothing but samplers, has size 0: it is not
// in a block at all.
Std140 std140(Type const& type, bool row_major);
// Where each field starts from the structure's own start, -1 for a field
// with no bytes. A block's fields each say how their matrices are stored;
// a structure's take it from what holds the structure.
std::vector<int> std140_offsets(Structure const& structure, bool row_major, bool is_block);

// One uniform as getActiveUniform lists it: a structure's member, an array
// of structures' member in one element, an array of anything else whole.
struct Leaf {
    std::string name;
    Type type;
    int offset = -1;
    int array_stride = 0;
    int matrix_stride = 0;
    bool row_major = false;
    // For a sampler: which of the variable's samplers its first element
    // is, counted element by element in this same order.
    int sampler = -1;
};

// No program has more uniforms than this: past it the listing stops, and
// whoever asked says the program has too many.
constexpr std::size_t most_leaves = 16384;

// The leaves of a variable of `type` at `offset` in its block, added to
// `out`. `samplers` counts the samplers met.
void leaves_of(std::string const& name, Type const& type, bool row_major, int offset, int& samplers, std::vector<Leaf>& out);

// Whether the leaves fit in so many four-component vectors, packed as the
// language's appendix on counting uniforms and varyings has it.
bool fits_in_vectors(std::vector<Leaf> const& leaves, int vectors);

}
