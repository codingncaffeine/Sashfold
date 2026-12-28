#pragma once

// The optimizing compiler's graph (the design is _plans/js-JIT-DESIGN.md
// §13): a function's bytecode as basic blocks of nodes in single-assignment
// form, built in one forward pass with what the function's sites have seen.
// Each value the bytecode keeps in a local or on the operand stack is the
// node that made it; where control joins and the ways in disagree, a phi.
// An instruction the builder has no nodes for is a Generic node — the
// baseline's own code for it, with what it reads stored to the frame first
// — so every function has a graph.
//
// This file is the graph, its builder and the passes over it. The code for
// it is written by js/jit/GraphCode.cpp.

#include "js/Bytecode.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace sashfold::js {

class FeedbackVector;

}

namespace sashfold::js::jit::graph {

using NodeId = std::uint32_t;
using BlockId = std::uint32_t;
inline constexpr NodeId no_node = 0xFFFFFFFFu;
inline constexpr BlockId no_block = 0xFFFFFFFFu;
inline constexpr std::uint32_t no_state = 0xFFFFFFFFu;

// How a node's value is held: a value as the engine boxes it, an int32's
// 32 bits, a double, the outcome of a comparison; or the node has no value.
enum class Rep : std::uint8_t { None, Tagged, Int32, Float64, Bool };

#define SASHFOLD_GRAPH_OPS(X)                                                                                  \
    /* values with no inputs */                                                                              \
    X(Constant) /* bits: the value's */ X(Argument) /* bits: its index */ X(This)                              \
    X(FrameSlot) /* bits: the slot (locals first, then operands), read back from the frame */                 \
    X(Phi) /* inputs: one per predecessor, in the block's order of them */                                    \
    /* a value held another way; the checks leave when it is not that */                                      \
    X(CheckInt32) X(CheckNumber) X(CheckNotHole) X(Int32ToFloat64) X(TagInt32) X(TagFloat64) X(TagBool)        \
    X(Float64ToInt32) /* a double that is an int32's worth, else it leaves */                                 \
    X(Uint32ToFloat64) /* an int32's 32 bits read as unsigned (what `>>> 0` answers) */                       \
    X(ToBool) /* a tagged value's truth */ X(BoolNot)                                                          \
    /* arithmetic on int32s (the first three leave when the answer is no int32) and on doubles */             \
    X(Int32Add) X(Int32Sub) X(Int32Mul) X(Int32And) X(Int32Or) X(Int32Xor)                                      \
    X(Int32Shl) X(Int32Sar) X(Int32Shr) /* the count is a constant: bits */                                     \
    X(Float64Add) X(Float64Sub) X(Float64Mul) X(Float64Div)                                                     \
    X(Int32Compare) X(Float64Compare) /* aux: the BinaryOp */                                                   \
    /* the frame */                                                                                            \
    X(StoreFrameSlot) /* bits: the slot; input: the value */                                                   \
    /* a call of a function of numbers alone (Math.sqrt, Math.imul): the callee checked, then its sum */     \
    X(CheckKernel) /* input: a value, taken for the function whose kernel is `source`; aux: its arguments */  \
    X(Float64Sqrt) X(Float64Abs) X(Float64Floor) X(Float64Max) X(Float64Min)                                    \
    X(Int32Imul) /* the product's low 32 bits */                                                              \
    X(CallNumber) /* source: the kernel, called with its one or two doubles; every register is lost */        \
    /* reads the sites answered (each leaves when the answer no longer holds) */                              \
    X(CheckShape) /* input: a value, taken for an object of the shape `source` */                             \
    X(LoadSlot) /* input: an object; bits: which slot of its own */                                           \
    X(LoadHeldSlot) /* source: an object the code names; bits: its slot, and above it the prototype epoch */ \
    X(ArrayLength) /* input: a value, taken for an array: its length, an int32 */                             \
    X(LoadNamed) /* input: a value; the named read at `pc` by whatever its site knows, the step's the rest */ \
    X(LoadNamedOne) /* input: a value; the read by a site's one answer, read from the site: `source` the   \
                       site, bits the name */                                                                \
    X(CheckCallee) /* input: a value, taken for a function of this realm whose body is `source` */            \
    X(LoadScoped) /* bits: the slot, and above bit 24 how many environments out; input: the function     \
                     whose scope they are counted from (none: this frame's innermost) */                     \
    /* base[index], the index an int32: aux 0 for a plain array's element, else 1 + a typed array's element  \
       type. What the code has no test for (another base, an index outside it, a hole) is the step's. */     \
    X(LoadElement) /* inputs: the base, the index */                                                          \
    X(StoreElement) /* inputs: the base, the index, the value */                                              \
    X(LoadGlobal) /* a global name by its site's one answer: `source` the site, bits the name */              \
    X(Generic) /* the baseline's code for the instruction at `pc`, the frame holding all it reads;          \
                  bits: how many operands the instruction finds */                                            \
    X(Step) /* a loop's turn counted against the interrupt budget */                                          \
    /* the ends of blocks */                                                                                   \
    X(Jump) X(Branch) /* input: the condition; aux: a Test, bit 7 set when the jump is taken on false */       \
    X(Return) /* input: the value; bits: how many operands the frame has, the value among them */

enum class Op : std::uint8_t {
#define SASHFOLD_GRAPH_OP_ENUM(name) name,
    SASHFOLD_GRAPH_OPS(SASHFOLD_GRAPH_OP_ENUM)
#undef SASHFOLD_GRAPH_OP_ENUM
};

char const* op_name(Op);

// What a Branch asks of its input.
enum class Test : std::uint8_t { Truthy, Nullish, Undefined, Empty };

struct Node {
    Op op = Op::Constant;
    Rep rep = Rep::None;
    std::uint8_t aux = 0;
    std::uint32_t pc = 0; // the instruction it was made for
    NodeId inputs[3] = { no_node, no_node, no_node };
    std::uint64_t bits = 0;
    // A phi's inputs: `count` of them from `first` in Graph::phi_inputs.
    std::uint32_t first = 0;
    std::uint32_t count = 0;
    // For a node that can leave the optimized code: the frame as the
    // baseline has it before the node's instruction.
    std::uint32_t state = no_state;
    BlockId block = no_block;
    // A constant the page chose more than sixteen bits of: where the block
    // keeps it (the code reads it from there and holds none of it), as a
    // value's 64 bits or, `source32`, an int32's 32.
    void const* source = nullptr;
    bool source32 = false;
    // Made for an instruction of a callee built into this graph (`pc` is
    // then the callee's, and the frame it leaves with is the call's).
    bool inlined = false;
};

// The frame at an instruction: for each local, then each operand, the node
// that holds its value (no_node: the frame's own slot holds it and no node
// does), from `first` in Graph::state_values.
struct FrameState {
    std::uint32_t pc = 0;
    std::uint32_t first = 0;
    std::uint32_t locals = 0;
    std::uint32_t operands = 0;
};

struct Block {
    std::uint32_t pc = 0; // its first instruction
    // In order. The last one ends the block: a Jump, a Branch, a Return,
    // or a Generic that goes on by itself (a throw and a switch to no
    // successor named here, a for-of's step to two).
    std::vector<NodeId> nodes;
    std::vector<BlockId> predecessors;
    std::vector<BlockId> successors; // a Branch's: where it jumps, then where it goes on
    bool loop_header = false;
    // Reached from outside the graph's own edges as well (a handler, a
    // switch): every value is in the frame when it is entered.
    bool from_frame = false;
    bool reached = false;
};

struct Graph {
    std::vector<Node> nodes;
    std::vector<Block> blocks; // in the order of their first instructions
    std::vector<NodeId> phi_inputs;
    std::vector<FrameState> states;
    std::vector<NodeId> state_values;
    std::uint32_t locals = 0;

    Node const& operator[](NodeId id) const { return nodes[id]; }
    Node& operator[](NodeId id) { return nodes[id]; }
    // The graph as text, a block and a node per line: what the tests read.
    std::string print() const;
};

// The functions of numbers the code computes itself rather than call, by
// the addresses of their kernels, and whether the processor rounds a
// double in one instruction (else a floor is called like any other).
struct Kernels {
    void const* sqrt = nullptr;
    void const* abs = nullptr;
    void const* floor = nullptr;
    void const* imul = nullptr;
    void const* max = nullptr;
    void const* min = nullptr;
    bool rounds = false;
};

// The graph of a block's code, or none for a block the builder does not
// take (a generator's or an async function's, one whose operand counts it
// cannot follow). `feedback` may be null: nothing is then speculated.
// Without `kernels` a call of a function of numbers is the baseline's.
std::optional<Graph> build(CodeBlock const& block, FeedbackVector* feedback, Kernels const* kernels = nullptr);

// The passes between the builder and the code: a phi every input of which
// is an int32 (or a double) made one itself, with the checks of it gone; a
// check that only says more of a value it leaves as it is read through; and
// the nodes nothing uses taken out of their blocks.
void optimize(Graph&);

// Whether a node's value is the same however often it is made and making
// it changes nothing: one that nothing uses is taken out.
bool removable(Op);

}
