#pragma once

// The machine's code: what validation lowers a function body to (§3.3
// checked, then each instruction written for an interpreter whose operand
// stack heights are known ahead — every value at a fixed slot from the
// frame's start, as validation computes them).
//
// A frame is a run of 8-byte slots: the parameters, the other locals, then
// the operand stack. An i32 sits zero-extended in its slot, an f32 as its
// bits, a v128 in two slots (low half first), a reference as a pointer
// (null 0; an i31 as (value << 1) | 1). A call's arguments are the top of
// the caller's stack and become the first slots of the callee's frame
// where they lie, and its results land where its frame began.
//
// The code is a run of 32-bit words: an Op, then that op's immediates.
// Branch targets are word offsets; a branch that must move the values it
// carries names the slot they go to (counted from the frame's start) and
// how many slots they take, both known when the body is compiled.

#include "wasm/Types.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace sashfold::wasm {

namespace jit {
class Native;
}

enum class Op : std::uint32_t {
#define X(name, prefix, code, text) name,
#include "wasm/Opcodes.inc"
#undef X
    // Lowered forms with no instruction of their own (immediates after the op):
    Jump,          // target
    BrIfJump,      // target                      (pops i32)
    BrUnlessJump,  // target                      (pops i32; an `if`'s way to its else)
    BrMove,        // target dst keep             (moves the top `keep` slots to dst)
    BrIfMove,      // target dst keep             (pops i32)
    BrTableOp,     // count, then count+1 entries of (target dst keep)
    BrOnNullOp,    // target dst keep
    BrOnNonNullOp, // target dst keep
    BrOnCastOp,    // target dst keep fail(0/1) from_null to_null to_heap(kind, id)
    LocalGet1,     // slot
    LocalGet2,     // slot (v128)
    LocalSet1,     // slot
    LocalSet2,     // slot
    LocalTee1,     // slot
    LocalTee2,     // slot
    GlobalGet1,    // global
    GlobalGet2,    // global
    GlobalSet1,    // global
    GlobalSet2,    // global
    Drop1,
    Drop2,
    Select1,
    Select2,
    ReturnOp,      // result slots
    CallOp,        // function index
    CallIndirectOp, // table, canonical type id
    CallRefOp,     // canonical type id
    ReturnCallOp,  // function index
    ReturnCallIndirectOp, // table, canonical type id
    ReturnCallRefOp, // canonical type id
    ConstExprEnd,  // a constant expression's end: its value is the top of the stack
    Count,
};

inline constexpr std::uint32_t op_count = static_cast<std::uint32_t>(Op::Count);

// A try_table's handlers: in effect over [start, end) of the code; a
// throw at a pc in range is caught by the first matching clause. The
// table lists inner try_tables before the ones around them.
struct Handler {
    std::uint32_t start = 0;
    std::uint32_t end = 0;
    struct Catch {
        // try_table's four clauses, and the legacy try's: LegacyCatch and
        // LegacyCatchAll put the exception itself at `dst` (where rethrow
        // finds it) with the payload above it; Delegate hands the exception
        // on to the handlers around another label (`target` = that label's
        // depth, `tag` = 1 when it is a try whose own catches count), or out
        // of the function when `target` is no_label.
        enum class Kind : std::uint8_t { Catch = 0, CatchRef = 1, CatchAll = 2, CatchAllRef = 3, LegacyCatch, LegacyCatchAll, Delegate };
        Kind kind = Kind::Catch;
        std::uint32_t tag = 0;    // the instance's tag index (Catch, CatchRef, LegacyCatch)
        std::uint32_t target = 0; // where the label goes
        std::uint32_t dst = 0;    // the slot the label's values start at
    };
    static constexpr std::uint32_t no_label = 0xFFFFFFFFu;
    std::uint32_t depth = 0; // how deep in the body's blocks the try is
    std::vector<Catch> catches;
};

// Which slots of a frame hold references at a pc where the collector may
// run (a call, an allocation, a throw): `count` slots from the frame's
// start, one bit each in Code::map_bits from `bits`.
struct StackMap {
    std::uint32_t pc = 0;
    std::uint32_t count = 0;
    std::uint32_t bits = 0;
};

struct Code {
    std::vector<std::uint32_t> words;
    // Which words begin an instruction: how the compiled tier steps over
    // what it does not compile.
    std::vector<bool> starts;
    // The slot height each instruction begins at (unknown_height for an
    // instruction's second lowered op): how the compiled tier carries on
    // after one it leaves to the interpreter. Dropped once compiled.
    std::vector<std::uint32_t> heights;
    static constexpr std::uint32_t unknown_height = 0xFFFFFFFFu;
    std::uint32_t param_slots = 0;
    std::uint32_t local_slots = 0; // parameters included
    std::uint32_t max_slots = 0;   // locals plus the deepest operand stack
    std::uint32_t result_slots = 0;
    std::uint32_t function_index = 0xFFFFFFFFu; // none for a constant expression
    std::vector<Handler> handlers;
    std::vector<StackMap> maps; // in pc order
    std::vector<std::uint64_t> map_bits;

    StackMap const* map_at(std::uint32_t pc) const;

    // The compiled tier's machine code for it (wasm/Jit.h), when there is one.
    std::shared_ptr<jit::Native> native;
    // Its entry for a call from compiled code (wasm/Jit.cpp), or null.
    void const* native_call = nullptr;
};

} // namespace sashfold::wasm
