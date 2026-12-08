#pragma once

// WebAssembly's types (core specification 3.0, §2.3 and §3.2): value
// types, the heap types references point at, and the defined types a
// module's type section declares in recursive groups.
//
// A defined type is known by a canonical id the process's TypeRegistry
// hands out: two rec groups that are the same structure (the iso-recursive
// equivalence of §3.2.5, references inside a group counted from the
// group's start and references out of it by the canonical id they name)
// get the same ids, so type equality anywhere — across modules, across
// instances, in call_indirect's check — is one comparison, and subtyping
// walks the declared supertypes by id. A ValType or HeapType that names a
// defined type carries that canonical id once its module is decoded.

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace sashfold::wasm {

// The abstract heap types (§2.3.4), in their binary order (0x74 … 0x6A as
// the binary's negative s33 numbers), plus the ones only validation uses.
enum class AbsHeap : std::uint8_t {
    NoExn,    // 0x74
    NoFunc,   // 0x73
    NoExtern, // 0x72
    None,     // 0x71
    Func,     // 0x70
    Extern,   // 0x6F
    Any,      // 0x6E
    Eq,       // 0x6D
    I31,      // 0x6C
    Struct,   // 0x6B
    Array,    // 0x6A
    Exn,      // 0x69
    Bot,      // validation's bottom heap type
};

struct HeapType {
    bool is_index = false; // a defined type: `id` is its canonical id
    AbsHeap abs = AbsHeap::Bot;
    std::uint32_t id = 0;

    static HeapType of(AbsHeap a) { return { false, a, 0 }; }
    static HeapType defined(std::uint32_t canonical) { return { true, AbsHeap::Bot, canonical }; }
    bool operator==(HeapType const& o) const { return is_index == o.is_index && (is_index ? id == o.id : abs == o.abs); }
};

enum class ValKind : std::uint8_t {
    I32,
    I64,
    F32,
    F64,
    V128,
    Ref,
    I8,  // packed: a struct field or array element only
    I16, // packed
    Bot, // validation's unknown operand in unreachable code
};

struct ValType {
    ValKind kind = ValKind::I32;
    bool nullable = false; // Ref
    HeapType heap {};      // Ref

    static ValType i32() { return { ValKind::I32, false, {} }; }
    static ValType i64() { return { ValKind::I64, false, {} }; }
    static ValType f32() { return { ValKind::F32, false, {} }; }
    static ValType f64() { return { ValKind::F64, false, {} }; }
    static ValType v128() { return { ValKind::V128, false, {} }; }
    static ValType bot() { return { ValKind::Bot, false, {} }; }
    static ValType ref(HeapType h, bool null) { return { ValKind::Ref, null, h }; }
    static ValType ref(AbsHeap h, bool null) { return { ValKind::Ref, null, HeapType::of(h) }; }

    bool is_ref() const { return kind == ValKind::Ref; }
    bool is_num() const { return kind == ValKind::I32 || kind == ValKind::I64 || kind == ValKind::F32 || kind == ValKind::F64; }
    bool is_packed() const { return kind == ValKind::I8 || kind == ValKind::I16; }
    // How many 8-byte slots a value of this type takes on the machine's stack.
    std::uint32_t slots() const { return kind == ValKind::V128 ? 2 : 1; }
    // A local of this type starts as its default: false for a non-null reference (§3.4.1).
    bool defaultable() const { return !(kind == ValKind::Ref && !nullable); }
    bool operator==(ValType const& o) const { return kind == o.kind && (kind != ValKind::Ref || (nullable == o.nullable && heap == o.heap)); }
};

enum class CompositeKind : std::uint8_t { Func, Struct, Array };

struct FieldType {
    ValType type; // may be packed
    bool mutable_ = false;
    bool operator==(FieldType const& o) const { return type == o.type && mutable_ == o.mutable_; }
};

// A defined type as the registry keeps it: every reference in it is a
// canonical id (references inside its own group included).
struct TypeDef {
    CompositeKind kind = CompositeKind::Func;
    bool final = true;
    std::optional<std::uint32_t> super; // canonical id of the declared supertype
    std::uint32_t depth = 0;            // supertypes above it: what a cast compares
    std::vector<ValType> params;        // Func
    std::vector<ValType> results;       // Func
    std::vector<FieldType> fields;      // Struct; Array has exactly one
    std::uint32_t group = 0;            // the canonical rec group it belongs to
    std::uint32_t index_in_group = 0;
    // Slot layout, for Func: how many 8-byte stack slots the parameters and
    // results take (a v128 is two).
    std::uint32_t param_slots = 0;
    std::uint32_t result_slots = 0;
    // Struct: each field's byte offset in the object, and the object's size.
    std::vector<std::uint32_t> field_offsets;
    std::uint32_t struct_size = 0;
};

// A rec group as the type section wrote it: a reference to a type of the
// same group carries its index from the group's start with local_type_bit
// set (in a HeapType's id, and in `super`); every other reference is a
// canonical id already.
inline constexpr std::uint32_t local_type_bit = 0x80000000u;

// The process's canonical types. Thread-safe: a worker's module and the
// page's share ids, as postMessage of a module across them needs.
class TypeRegistry {
public:
    static TypeRegistry& the();

    // Canonicalizes one rec group; answers the canonical id of its first
    // type (the others follow it in order). Two calls with the same
    // structure answer the same id.
    std::uint32_t intern(std::vector<TypeDef> const& group);

    TypeDef const& get(std::uint32_t id) const;

    // `sub` matches `super` (§3.3.2 on defined types): equal, or `super`
    // is on sub's declared supertype chain.
    bool is_subtype(std::uint32_t sub, std::uint32_t super) const;

private:
    mutable std::mutex m_lock;
    // Stable addresses: a TypeDef reference handed out outlives later interning.
    std::vector<std::unique_ptr<TypeDef>> m_types;
    std::unordered_map<std::string, std::uint32_t> m_groups; // structural key -> first id
};

// §3.3: the subtype relations validation and runtime casts use.
bool heap_subtype(HeapType sub, HeapType super);
bool val_subtype(ValType sub, ValType super);
bool field_subtype(FieldType const& sub, FieldType const& super);
// The top of a heap type's hierarchy (any, func, extern, exn) and its bottom (none, nofunc, ...).
AbsHeap heap_top(HeapType);
AbsHeap heap_bottom(HeapType);

std::string to_string(ValType);
std::string to_string(HeapType);

// Limits (§2.3.11), for memories and tables, with the 64-bit address type
// (memory64 / table64), shared memories (threads) and the page size of
// the custom-page-sizes proposal (log2 of the bytes per page: 16 or 0).
struct Limits {
    std::uint64_t min = 0;
    std::optional<std::uint64_t> max;
    bool is64 = false;
    bool shared = false;
    std::uint8_t page_size_log2 = 16;
};

struct TableType {
    ValType element = ValType::ref(AbsHeap::Func, true);
    Limits limits;
};

struct MemoryType {
    Limits limits;
};

struct GlobalType {
    ValType type;
    bool mutable_ = false;
};

enum class ExternKind : std::uint8_t { Func = 0, Table = 1, Memory = 2, Global = 3, Tag = 4 };

} // namespace sashfold::wasm
