#pragma once

// The instruction table of the text format (tests/wasm/WastOps.cpp).

#include <cstdint>
#include <string_view>
#include <unordered_map>

namespace sashfold::wast::detail {

// The immediates an instruction takes in the text format.
enum class Imm : std::uint8_t {
    None,
    Block,      // block, loop, if, try_table: handled structurally
    MemArg,     // memidx? offset=? align=?
    MemArgLane, // memidx? memarg laneidx
    Lane,       // laneidx
    Shuffle,    // 16 lane indices
    I32,
    I64,
    F32,
    F64,
    V128,
    Label,
    BrTable,
    Func,
    CallIndirect, // tableidx? typeuse
    Type,
    TypeField, // typeidx fieldidx
    TypeType,  // typeidx typeidx
    TypeData,  // typeidx dataidx
    TypeElem,  // typeidx elemidx
    ArrayNewFixed,
    Local,
    Global,
    Table,      // tableidx?
    TableTable, // (tableidx tableidx)?
    TableInit,  // tableidx? elemidx
    Elem,
    Data,
    Mem,      // memidx?
    MemMem,   // (memidx memidx)?
    MemInit,  // memidx? dataidx
    Select,   // (result t*)*
    RefNull,  // heaptype
    RefTest,  // reftype; the opcode + 1 when it is nullable
    BrOnCast, // labelidx reftype reftype
    Tag,
    Fence, // a reserved zero byte
};

struct OpInfo {
    std::uint8_t prefix = 0; // 0 for a one-byte opcode
    std::uint32_t code = 0;
    Imm imm = Imm::None;
    std::uint8_t align = 0; // natural alignment, log2 bytes
};

const OpInfo* find_op(std::string_view name);

} // namespace sashfold::wast::detail
