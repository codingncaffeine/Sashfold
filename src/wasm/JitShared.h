#pragma once

// What both compiled tiers (Jit.cpp for x86-64, JitA64.cpp for AArch64)
// share: the machine code with its table of ways in, and call_indirect's
// lookup that compiled code calls.

#include "platform/ExecutableMemory.h"
#include "wasm/Code.h"
#include "wasm/Jit.h"
#include "wasm/Machine.h"
#include "wasm/Runtime.h"
#include "wasm/Types.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace sashfold::wasm {
bool execute_simd(Op op, std::uint32_t const*& pc, std::uint64_t*& sp, Instance* instance, Trap& trap); // Simd.cpp
}

namespace sashfold::wasm::jit::detail {

// An instruction's way in: its offset in the machine code, and the slot
// height it was compiled for.
struct EntryPoint {
    std::uint32_t offset = none;
    std::uint32_t height = 0;
    static constexpr std::uint32_t none = 0xFFFFFFFFu;
};

class NativeCode final : public Native {
public:
    NativeCode(platform::ExecutableMemory memory, std::vector<EntryPoint> entries)
        : m_memory(std::move(memory))
        , m_entries(std::move(entries))
    {
    }
    Entry entry() const override { return reinterpret_cast<Entry>(m_memory.base()); }
    void const* entry_at(std::uint32_t pc, std::uint32_t height) const override
    {
        if (pc >= m_entries.size())
            return nullptr;
        EntryPoint const& point = m_entries[pc];
        if (point.offset == EntryPoint::none || point.height != height)
            return nullptr;
        return m_memory.base() + point.offset;
    }

private:
    platform::ExecutableMemory m_memory;
    std::vector<EntryPoint> m_entries; // by wasm pc
};

// call_indirect's lookup for compiled code: the callee's compiled entry
// (Code::native_call) when element `index` of `table` is a function of
// this same instance of type `type_id` (or a subtype) that has one; null
// for anything else, which the interpreter then does, traps included.
inline void const* indirect_target(Instance* instance, std::uint32_t table, std::uint32_t type_id, std::uint64_t index)
{
    TableInstance* const t = instance->tables[table];
    if (index >= t->size())
        return nullptr;
    Ref const r = t->get(index);
    if (r == 0 || (r & 1) != 0)
        return nullptr;
    auto* const callee = static_cast<FunctionInstance*>(ref_object(r));
    if (callee->is_host() || callee->instance() != instance)
        return nullptr;
    if (callee->type_id() != type_id && !TypeRegistry::the().is_subtype(callee->type_id(), type_id))
        return nullptr;
    Code const* const code = callee->code();
    return code != nullptr ? code->native_call : nullptr;
}


// Whether `op` is a vector instruction (the 0xFD prefix): one range of the
// enumeration, as the specification's index lists them.
inline bool is_vector(Op op)
{
    return op >= Op::V128Load && op <= Op::I32X4RelaxedDotI8X16I7X16AddS;
}

// A vector instruction from compiled code: the interpreter's own steps over
// 16-byte values (Simd.cpp), on the frame's slots from `sp` (the
// instruction's height) and its immediates. 0 when it traps; a trapping
// one has changed no slot, so the interpreter takes the instruction again
// and raises the trap itself.
inline std::uint64_t vector_step(std::uint32_t op, std::uint32_t const* immediates, std::uint64_t* sp, Instance* instance)
{
    std::uint32_t const* pc = immediates;
    Trap trap {};
    return execute_simd(static_cast<Op>(op), pc, sp, instance, trap) ? 1 : 0;
}

// Whether `op` is one of Machine::execute_aggregate's: a reference, i31,
// struct or array instruction that does not branch.
inline bool is_aggregate(Op op)
{
    switch (op) {
    case Op::RefNull: case Op::RefIsNull: case Op::RefFunc: case Op::RefEq: case Op::RefAsNonNull: case Op::RefTest: case Op::RefCast:
    case Op::AnyConvertExtern: case Op::ExternConvertAny: case Op::RefI31: case Op::I31GetS: case Op::I31GetU:
    case Op::StructNew: case Op::StructNewDefault: case Op::StructGet: case Op::StructGetS: case Op::StructGetU: case Op::StructSet:
    case Op::ArrayNew: case Op::ArrayNewDefault: case Op::ArrayNewFixed: case Op::ArrayNewData: case Op::ArrayNewElem:
    case Op::ArrayGet: case Op::ArrayGetS: case Op::ArrayGetU: case Op::ArraySet: case Op::ArrayLen: case Op::ArrayFill:
    case Op::ArrayCopy: case Op::ArrayInitData: case Op::ArrayInitElem:
        return true;
    default:
        return false;
    }
}

// A struct or array instruction from compiled code: the interpreter's own
// steps (Machine::execute_aggregate) on the frame's slots from `sp`, the
// frame record told the instruction's place first (a collection may run).
// 0 when it traps, which the interpreter then raises at the instruction.
inline std::uint64_t aggregate_step(std::uint32_t op, std::uint32_t const* immediates, std::uint64_t* sp, Exit* exit, std::uint32_t frame_pc)
{
    std::uint32_t const* pc = immediates;
    Trap trap {};
    return exit->machine->execute_aggregate(static_cast<Op>(op), pc, sp, exit->instance, frame_pc, trap) ? 1 : 0;
}

// Where the instruction after the one at `pc` begins, and the height there;
// false where the validator could not say (the compiler then leaves it).
inline bool instruction_after(Code const& code, std::uint32_t pc, std::uint32_t& next, std::uint32_t& height)
{
    std::uint32_t after = pc + 1;
    while (after < code.starts.size() && !code.starts[after])
        ++after;
    if (after >= code.heights.size() || code.heights[after] == Code::unknown_height)
        return false;
    next = after;
    height = code.heights[after];
    return true;
}

} // namespace sashfold::wasm::jit::detail

namespace sashfold::wasm::jit {
// The AArch64 tier (JitA64.cpp): the code, and Code::native_call set.
std::shared_ptr<Native> compile_a64(Code& code, Module const& module);
}
