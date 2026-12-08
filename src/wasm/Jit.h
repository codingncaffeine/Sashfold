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
#include <cstdint>
#include <memory>

namespace sashfold::wasm {

struct Code;
struct Module;

namespace jit {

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
};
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
};

// Whether this machine runs compiled wasm (x86-64 with SSE4.1; the
// environment's SASHFOLD_WASM_TIER=interp turns it off).
bool available();

// Compiled code for a function, or null when the compiler declines it.
std::shared_ptr<Native> compile(Code const&, Module const&);

} // namespace jit
} // namespace sashfold::wasm
