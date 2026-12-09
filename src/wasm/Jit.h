#pragma once

// WebAssembly's compiled tier (design: _plans/WASM-JIT-DESIGN.md). A
// single pass over a function's validated, lowered code (Code.h) that
// writes x86-64 machine code over the interpreter's own frame: every value
// lives in its slot at fp + 8 * slot, so stack maps, exceptions and traps
// stay the interpreter's. An operation the compiler does not cover, and
// any slow or failing path (a bounds check that fails, a zero divisor, a
// conversion out of range), leaves the machine code for the interpreter at
// that very instruction, with every value in its slot: the interpreter then
// does it, traps included, and carries on from there.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace sashfold::wasm {

struct Code;
struct Module;
class Instance;
class Machine;

namespace jit {

// How compiled code is entered: at any instruction it compiled, with the
// frame's operand stack at the height the validator gave that instruction
// (Native::entry_at), so a function goes back to machine code when a call
// returns into it or after the interpreter did the one instruction it was
// handed.
//
// How compiled code ended: Return (the results in the frame's first slots)
// or Resume (the interpreter goes on at `pc` with `height` slots in use).
struct Exit {
    std::uint32_t kind = 0;
    std::uint32_t pc = 0;
    std::uint32_t height = 0;
    std::uint32_t pad = 0;
    // The machine's interrupt flag, read at every backward branch: set, the
    // code leaves for the interpreter at that branch, which then traps.
    std::atomic<bool> const* interrupt = nullptr;
    // Where to begin (in): an address entry_at() gave.
    void const* enter_at = nullptr;
    // The instance's global values (Instance::global_values).
    std::uint64_t* const* globals = nullptr;
    // Written by the code: the machine stack where it began, restored by
    // any exit, from however deep in compiled-to-compiled calls.
    void* saved_rsp = nullptr;
    // The machine's frames ({Frame* data; size_t count}, frame_* below),
    // the operand stack's end, and the lowest machine stack address a
    // compiled-to-compiled call may go to (past it the call goes through
    // the interpreter, which starts compiled code afresh).
    void* frames = nullptr;
    std::uint64_t* stack_end = nullptr;
    void const* stack_limit = nullptr;
    // The instance the code runs in (compiled calls stay within it).
    Instance* instance = nullptr;
    // The machine, for the instructions compiled code calls back into.
    wasm::Machine* machine = nullptr;
};
// The machine code reads these fields at fixed offsets.
static_assert(offsetof(Exit, kind) == 0 && offsetof(Exit, pc) == 4 && offsetof(Exit, height) == 8);
static_assert(offsetof(Exit, interrupt) == 16 && offsetof(Exit, enter_at) == 24 && offsetof(Exit, globals) == 32);
static_assert(offsetof(Exit, saved_rsp) == 40 && offsetof(Exit, frames) == 48 && offsetof(Exit, stack_end) == 56 && offsetof(Exit, stack_limit) == 64);
static_assert(offsetof(Exit, instance) == 72 && offsetof(Exit, machine) == 80);
// A machine frame as compiled code writes it (Machine::Frame).
inline constexpr std::int32_t frame_bytes = 32;
inline constexpr std::int32_t frame_code = 0;
inline constexpr std::int32_t frame_instance = 8;
inline constexpr std::int32_t frame_fp = 16;
inline constexpr std::int32_t frame_pc = 24;
// How much machine stack compiled-to-compiled calls may use.
inline constexpr std::size_t native_stack_budget = 128 * 1024;
inline constexpr std::uint32_t exit_return = 0;
inline constexpr std::uint32_t exit_resume = 1;

using Entry = void (*)(std::uint64_t* fp, std::uint8_t* memory, std::uint64_t memory_bytes, Exit* exit);

// Calls compiled code. Exempt from clang's -fsanitize=function, which reads
// a signature marker in front of an indirect call's target: generated code
// carries none (it begins a fresh page).
#if defined(__clang__)
__attribute__((no_sanitize("function")))
#endif
inline void call_native(Entry entry, std::uint64_t* fp, std::uint8_t* memory, std::uint64_t memory_bytes, Exit* exit)
{
    entry(fp, memory, memory_bytes, exit);
}

class Native {
public:
    virtual ~Native() = default;
    virtual Entry entry() const = 0;
    // The address to enter at for the instruction at `pc` when `height`
    // slots are in use there, or null (not compiled, or another height).
    virtual void const* entry_at(std::uint32_t pc, std::uint32_t height) const = 0;
};

// Whether this machine runs compiled wasm (x86-64 with SSE4.1; the
// environment's SASHFOLD_WASM_TIER=interp turns it off).
bool available();

// Compiles a function (sets Code::native, and Code::native_call when other
// compiled code may call it directly). The module's every body has been
// validated first: a call names its callee's Code.
void compile(Code&, Module const&);

} // namespace jit
} // namespace sashfold::wasm
