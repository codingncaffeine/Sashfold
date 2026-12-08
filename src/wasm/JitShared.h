#pragma once

// What both compiled tiers (Jit.cpp for x86-64, JitA64.cpp for AArch64)
// share: the machine code with its table of ways in, and call_indirect's
// lookup that compiled code calls.

#include "platform/ExecutableMemory.h"
#include "wasm/Code.h"
#include "wasm/Jit.h"
#include "wasm/Runtime.h"
#include "wasm/Types.h"

#include <cstdint>
#include <memory>
#include <vector>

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


} // namespace sashfold::wasm::jit::detail

namespace sashfold::wasm::jit {
// The AArch64 tier (JitA64.cpp): the code, and Code::native_call set.
std::shared_ptr<Native> compile_a64(Code& code, Module const& module);
}
