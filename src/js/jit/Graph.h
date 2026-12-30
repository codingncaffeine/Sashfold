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

namespace sashfold::js::jit {

struct ArrayWalk;

}

namespace sashfold::js::jit::graph {

using NodeId = std::uint32_t;
using BlockId = std::uint32_t;
inline constexpr NodeId no_node = 0xFFFFFFFFu;
inline constexpr BlockId no_block = 0xFFFFFFFFu;
inline constexpr std::uint32_t no_state = 0xFFFFFFFFu;
inline constexpr std::uint32_t no_inline = 0xFFFFFFFFu;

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
    X(Float64Truncate) /* a double cut to its integer, as the bit operators take one; one too far from     \
                          zero for an int32, and one that is no number, leave */                             \
    X(Uint32ToFloat64) /* an int32's 32 bits read as unsigned (what `>>> 0` answers) */                       \
    X(ToBool) /* a tagged value's truth */ X(BoolNot)                                                          \
    /* arithmetic on int32s (the first three leave when the answer is no int32) and on doubles */             \
    X(Int32Add) X(Int32Sub) X(Int32Mul) X(Int32And) X(Int32Or) X(Int32Xor)                                      \
    X(Int32Mod) /* the remainder by a divisor above zero; any other divisor, and an answer of minus zero,   \
                   leave */                                                                                 \
    X(Int32Shl) X(Int32Sar) X(Int32Shr) /* the count is a constant: bits */                                     \
    X(Float64Add) X(Float64Sub) X(Float64Mul) X(Float64Div)                                                     \
    X(Int32Compare) X(Float64Compare) /* aux: the BinaryOp */                                                   \
    /* an equality of two values taken for strings (aux: the BinaryOp): one string, or two atoms, is         \
       answered at once; two of one length are the step's to read. bits: 1 the second input is a string    \
       the code names, 2 that string is an atom, 4 the first is a string the code names too */            \
    X(StringEqual)                                                                                             \
    /* a strict equality with undefined, null, true or false (bits: which; aux: the BinaryOp): the same    \
       value or not, whatever the input is */                                                               \
    X(SameValue)                                                                                               \
    X(CheckSame) /* input: a value, taken for the very value whose bits are `bits` (a function a call site  \
                    has always called): it leaves when it is another */                                     \
    /* the frame */                                                                                            \
    X(StoreFrameSlot) /* bits: the slot; input: the value */                                                   \
    /* a call of a function of numbers alone (Math.sqrt, Math.imul): the callee checked, then its sum */     \
    X(CheckKernel) /* input: a value, taken for the function whose kernel is `source`; aux: its arguments */  \
    X(Float64Sqrt) X(Float64Abs) X(Float64Floor) X(Float64Max) X(Float64Min) X(Float64Hypot) /* out for infinities and NaN */                                    \
    X(Int32Imul) /* the product's low 32 bits */                                                              \
    X(CallNumber) /* source: the kernel, called with its one or two doubles; every register is lost */        \
    /* a call of a built-in by its common case (Map.prototype.get): the callee checked, then that case      \
       called with the receiver and the arguments; its refusal leaves with nothing done */                   \
    X(CheckQuick) /* input: a value, taken for the function whose common case is `source` */                  \
    X(CallQuick) /* source: the common case; inputs: the receiver, then its one or two arguments (aux: how  \
                    many); every register is lost */                                                         \
    /* reads the sites answered (each leaves when the answer no longer holds) */                              \
    X(CheckShape) /* input: a value, taken for an object of the shape `source` */                             \
    X(LoadSlot) /* input: an object; bits: which slot of its own */                                           \
    X(LoadHeldSlot) /* source: an object the code names; bits: its slot, and above it the prototype epoch */ \
    X(CheckGetter) /* source: an object the code names; bits: its slot, and above it the prototype epoch: the    \
                      getter there still the one whose common case is a typed array's length, or with aux 1  \
                      the function that is the first input */                                                \
    X(TypedLength) /* input: a value, taken for a typed array of a fixed length that is not 0: that length */ \
    X(FindKey) /* inputs: a value, taken for a Map or a Set (bits: which class byte), then a key: an int32, or a      \
                  value taken for one, else out; aux 0: what the Map holds for it, 1: whether it is there */  \
    X(ArrayLength) /* input: a value, taken for an array: its length, an int32 */                             \
    X(CheckString) /* input: a value, taken for a string; with a `source`, that realm the current one too */  \
    X(StringLength) /* input: a string: its length, an int32 */                                               \
    X(LoadNamed) /* input: a value; the named read at `pc` by whatever its site knows, the step's the rest */ \
    X(LoadNamedOne) /* input: a value; the read by a site's one answer, read from the site: `source` the   \
                       site, bits the name */                                                                \
    X(CheckCallee) /* input: a value, taken for a function of this realm whose body is `source`; aux 1:    \
                      the value is a BindingValue's function, known to be one, and only the room for a     \
                      way out is checked */                                                                  \
    X(LoadScoped) /* bits: the slot, and above bit 24 how many environments out; input: the function     \
                     whose scope they are counted from (none: this frame's innermost) */                     \
    /* base[index], the index an int32: aux 0 for a plain array's element, else 1 + a typed array's element  \
       type. What the code has no test for (another base, an index outside it, a hole) is the step's. */     \
    X(LoadElement) /* inputs: the base, the index */                                                          \
    X(StoreScoped) /* a write of what LoadScoped reads: bits and the first input as there; the second     \
                      input the value */                                                                     \
    X(StoreElement) /* inputs: the base, the index, the value */                                              \
    X(LoadGlobal) /* a global name by its site's one answer: `source` the site, bits the name */              \
    /* a plain array walked in place by a for-of or an array pattern (the walk's three registers: the     \
       array, Empty where a real iterator's next method would be, the place) */                             \
    X(CheckPlainWalk) /* input: a value, taken for an array that is walked in place (one with no          \
                         properties of its own, of the realm's Array.prototype, while array iteration is   \
                         as the realm was born with it: `source` those facts); with no input, the facts    \
                         alone, which a walk that ends early has nothing to close under */                 \
    X(CheckEmpty) /* input: a value, taken for Empty (the walk's flag) */                                    \
    X(WalkIndex) /* input: a walk's place, false before its first step and then an int32: that index */     \
    X(WalkElement) /* inputs: a value, taken for an array, and an index: the element there; one that is   \
                      outside its storage or a hole leaves */                                               \
    /* a binding of a scope the code names (a module's function, class or constant read by a function     \
       of that module): its value as it was when the code was written */                                    \
    X(BindingValue) /* bits: the value, a cell the code keeps alive */                                         \
    X(CheckBinding) /* the binding still holds that value, else it leaves: `source` the environment,     \
                       `first` the slot, bits the value */                                                  \
    X(Generic) /* the baseline's code for the instruction at `pc`, the frame holding all it reads;          \
                  bits: how many operands the instruction finds */                                            \
    X(Step) /* a loop's turn counted against the interrupt budget */                                          \
    X(LoadConstant) /* a constant that is a cell (a string): read where the block keeps it, `source` */       \
    X(Leave) /* in a callee built in, an instruction that had never run when the graph was made: the way   \
                out, always (it ends its block, and nothing follows it) */                                   \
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
    // Made for an instruction of a callee built into this graph: which
    // one, in Graph::inlines (`pc` is then the callee's).
    std::uint32_t inlined = no_inline;
};

// The frame at an instruction: for each local, then each operand, the node
// that holds its value (no_node: the frame's own slot holds it and no node
// does), from `first` in Graph::state_values.
//
// Inside a callee built into the graph the frame is the one the callee
// would have had: `inlined` says which callee's, and `parent` is the
// caller's frame at the call, the call's operands still on it. A way out
// there makes the callee's frame after all (and its caller's, when that
// is built in too) and goes on in the callee's baseline code.
struct FrameState {
    std::uint32_t pc = 0;
    std::uint32_t first = 0;
    std::uint32_t locals = 0;
    std::uint32_t operands = 0;
    std::uint32_t inlined = no_inline;
    std::uint32_t parent = no_state;
};

// A call built into the graph in the call's place.
struct InlinedCall {
    CodeBlock const* callee = nullptr;
    void const* target = nullptr; // the function the site had called (kept alive by the code: the body is its)
    Instruction const* call = nullptr; // in the caller's code
    std::uint32_t call_pc = 0;
    std::uint32_t argc = 0;
    std::uint32_t outer = no_inline; // the built-in call whose body the call is in (none: the function's own)
    // Where the callee's frame would lie, in slots from the function's own
    // first register: its registers, then its operands.
    std::uint32_t base = 0;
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
    // Not one of the function's own runs of instructions: a part of a
    // callee built in (`pc` is the callee's), or what follows such a call
    // in its caller. Nothing outside the graph's edges comes to it.
    bool inner = false;
    // A way into a loop from the baseline's code, for a frame that began
    // its loop there (`pc` is the loop's first instruction): it reads from
    // the frame what the loop's phis hold and jumps to the loop's header.
    // `entry_state` is the frame as it finds it, every value in its slot;
    // the checks of what it reads leave with that. Without one the reads
    // are taken as they come, boxed.
    bool entry = false;
    std::uint32_t entry_state = no_state;
};

struct Graph {
    std::vector<Node> nodes;
    // In the order their code is written: the function's own in the order
    // of their first instructions, a built-in callee's after the block
    // its call is in.
    std::vector<Block> blocks;
    std::vector<InlinedCall> inlines;
    std::vector<NodeId> phi_inputs;
    std::vector<FrameState> states;
    std::vector<NodeId> state_values;
    std::uint32_t locals = 0;
    // The scope whose bindings' values the function's own code names
    // (BindingValue): the environment `pin_hops` out from the scope of
    // the function the code was written for. A frame of another closure,
    // whose scope leads elsewhere, is not taken up by the code. And the
    // cells the code names that nothing else is sure to keep alive.
    void const* pin = nullptr;
    std::uint32_t pin_hops = 0;
    std::vector<void const*> kept;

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
    void const* hypot = nullptr;
    // The common cases of Map.prototype.get and has and Set.prototype.has,
    // whose lookup of an int32 the code makes itself; and the class bytes.
    void const* map_get = nullptr;
    void const* map_has = nullptr;
    void const* set_has = nullptr;
    void const* typed_length = nullptr; // … and of a typed array's `length`
    std::uint32_t const* prototype_epoch = nullptr;
    std::uint8_t class_map = 0;
    std::uint8_t class_set = 0;
    bool rounds = false;
    // Whether a built-in's common case (Function::quick) can be called.
    bool quick = false;
    // What a walk of a plain array in place rests on, when the realm's
    // array iteration is as it was born (null: every walk is the
    // baseline's).
    ArrayWalk const* walk = nullptr;
    // The scope and the realm of the function the code is written for
    // (an Environment and a RealmRecord; null: not known, and no binding
    // is named in the code).
    void const* scope = nullptr;
    void const* realm = nullptr;
    // Layout::string_member, for the realm that is the current one now
    // (`string_realm`), and the name of a string's length.
    void* (*string_member)(void* of, void const* name, std::uint32_t* slot, std::uint32_t* epoch) = nullptr;
    void* string_member_of = nullptr;
    void const* string_realm = nullptr;
    void const* length_name = nullptr;
};

// The graph of a block's code, or none for a block the builder does not
// take (a generator's or an async function's, one whose operand counts it
// cannot follow). `feedback` may be null: nothing is then speculated.
// Without `kernels` a call of a function of numbers is the baseline's.
// With `loop_entries` every loop that keeps its values in phis gets a way
// in from the baseline's code (Block::entry).
std::optional<Graph> build(CodeBlock const& block, FeedbackVector* feedback, Kernels const* kernels = nullptr, bool loop_entries = false);

// The passes between the builder and the code: a phi every input of which
// is an int32 (or a double) made one itself, with the checks of it gone; a
// check that only says more of a value it leaves as it is read through; and
// the nodes nothing uses taken out of their blocks.
void optimize(Graph&);

// Whether a node's value is the same however often it is made and making
// it changes nothing: one that nothing uses is taken out.
bool removable(Op);

}
