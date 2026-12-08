// The binary format's modules (§5.5), decoded section by section, with
// the module-level validation of §3.4 done as each part is read: types
// canonicalized and their subtyping checked, limits, imports and exports,
// segments; bodies are handed to the validator (Validator.cpp).

#include "wasm/Code.h"
#include "wasm/Jit.h"
#include "wasm/Module.h"
#include "wasm/Validator.h"

#include <algorithm>
#include <unordered_set>

namespace sashfold::wasm {

StackMap const* Code::map_at(std::uint32_t pc) const
{
    auto const at = std::lower_bound(maps.begin(), maps.end(), pc, [](StackMap const& m, std::uint32_t p) { return m.pc < p; });
    if (at == maps.end() || at->pc != pc)
        return nullptr;
    return &*at;
}

namespace {

class Decoder {
public:
    Decoder(std::span<std::uint8_t const> bytes, Features const& features, CompileError& error)
        : m_features(features)
        , m_error(error)
        , m_module(std::make_shared<Module>())
    {
        m_module->bytes.assign(bytes.begin(), bytes.end());
    }

    std::shared_ptr<Module const> run();

private:
    bool malformed(Reader& r, std::string message)
    {
        if (m_error.message.empty()) {
            m_error.kind = CompileError::Kind::Malformed;
            m_error.message = std::move(message);
            m_error.offset = r.offset();
        }
        r.fail("stopped");
        return false;
    }
    bool invalid(Reader& r, std::string message)
    {
        if (m_error.message.empty()) {
            m_error.kind = CompileError::Kind::Invalid;
            m_error.message = std::move(message);
            m_error.offset = r.offset();
        }
        r.fail("stopped");
        return false;
    }
    // A failed read of the reader's own (an end, a long LEB) is malformed.
    bool check(Reader& r)
    {
        if (!r.ok() && m_error.message.empty()) {
            m_error.kind = CompileError::Kind::Malformed;
            m_error.message = r.error();
            m_error.offset = r.error_offset();
        }
        return r.ok() && m_error.message.empty();
    }

    bool section(std::uint8_t id, Reader& r);
    bool types(Reader& r);
    bool imports(Reader& r);
    bool functions(Reader& r);
    bool tables(Reader& r);
    bool memories(Reader& r);
    bool tags(Reader& r);
    bool globals(Reader& r);
    bool exports(Reader& r);
    bool start(Reader& r);
    bool elements(Reader& r);
    bool data_count(Reader& r);
    bool code(Reader& r);
    bool data(Reader& r);
    bool custom(Reader& r, std::size_t size);

    // Type reading: inside a rec group (group_base = the module index of
    // its first type, group_end = one past its last), a reference to a
    // type of the group is local (Types.h).
    bool heap_type(Reader& r, HeapType& out);
    bool val_type(Reader& r, ValType& out);
    bool storage_type(Reader& r, ValType& out);
    bool ref_type(Reader& r, ValType& out);
    bool limits(Reader& r, Limits& out, bool memory);
    bool table_type(Reader& r, TableType& out);
    bool memory_type(Reader& r, MemoryType& out);
    bool global_type(Reader& r, GlobalType& out);
    bool type_index(Reader& r, std::uint32_t& canonical, bool must_be_func);
    bool sub_type_valid(Reader& r, TypeDef const& sub);

    Features const& m_features;
    CompileError& m_error;
    std::shared_ptr<Module> m_module;
    std::uint32_t m_group_base = 0;
    std::uint32_t m_group_end = 0;
    bool m_in_group = false;
    std::uint32_t m_declared_functions = 0;
    bool m_saw_code = false;
};

bool Decoder::heap_type(Reader& r, HeapType& out)
{
    std::int64_t const v = r.s33();
    if (!check(r))
        return false;
    if (v < 0) {
        // The abstract heap types are single bytes 0x69..0x74, -23..-12 as s33.
        switch (v) {
        case -0x0C:
            out = HeapType::of(AbsHeap::NoExn);
            return true;
        case -0x0D:
            out = HeapType::of(AbsHeap::NoFunc);
            return true;
        case -0x0E:
            out = HeapType::of(AbsHeap::NoExtern);
            return true;
        case -0x0F:
            out = HeapType::of(AbsHeap::None);
            return true;
        case -0x10:
            out = HeapType::of(AbsHeap::Func);
            return true;
        case -0x11:
            out = HeapType::of(AbsHeap::Extern);
            return true;
        case -0x12:
            out = HeapType::of(AbsHeap::Any);
            return true;
        case -0x13:
            out = HeapType::of(AbsHeap::Eq);
            return true;
        case -0x14:
            out = HeapType::of(AbsHeap::I31);
            return true;
        case -0x15:
            out = HeapType::of(AbsHeap::Struct);
            return true;
        case -0x16:
            out = HeapType::of(AbsHeap::Array);
            return true;
        case -0x17:
            out = HeapType::of(AbsHeap::Exn);
            return true;
        default:
            return malformed(r, "malformed heap type");
        }
    }
    auto const index = static_cast<std::uint64_t>(v);
    if (m_in_group) {
        if (index >= m_group_end)
            return invalid(r, "unknown type " + std::to_string(index));
        if (index >= m_group_base) {
            out = HeapType::defined(local_type_bit | static_cast<std::uint32_t>(index - m_group_base));
            return true;
        }
    } else if (index >= m_module->types.size()) {
        return invalid(r, "unknown type " + std::to_string(index));
    }
    out = HeapType::defined(m_module->types[index]);
    return true;
}

bool Decoder::ref_type(Reader& r, ValType& out)
{
    std::uint8_t const b = r.peek();
    if (b == 0x63 || b == 0x64) {
        r.byte();
        HeapType h;
        if (!heap_type(r, h))
            return false;
        out = ValType::ref(h, b == 0x63);
        return true;
    }
    if (b >= 0x69 && b <= 0x74) {
        HeapType h;
        if (!heap_type(r, h))
            return false;
        out = ValType::ref(h, true);
        return true;
    }
    r.byte();
    if (!check(r))
        return false;
    return malformed(r, "malformed reference type");
}

bool Decoder::val_type(Reader& r, ValType& out)
{
    std::uint8_t const b = r.peek();
    switch (b) {
    case 0x7F:
        r.byte();
        out = ValType::i32();
        return check(r);
    case 0x7E:
        r.byte();
        out = ValType::i64();
        return check(r);
    case 0x7D:
        r.byte();
        out = ValType::f32();
        return check(r);
    case 0x7C:
        r.byte();
        out = ValType::f64();
        return check(r);
    case 0x7B:
        r.byte();
        out = ValType::v128();
        return check(r);
    default:
        if (r.at_end()) {
            r.byte();
            return check(r);
        }
        if (b == 0x63 || b == 0x64 || (b >= 0x69 && b <= 0x74))
            return ref_type(r, out);
        r.byte();
        return malformed(r, "malformed value type");
    }
}

bool Decoder::storage_type(Reader& r, ValType& out)
{
    std::uint8_t const b = r.peek();
    if (b == 0x78) {
        r.byte();
        out = { ValKind::I8, false, {} };
        return true;
    }
    if (b == 0x77) {
        r.byte();
        out = { ValKind::I16, false, {} };
        return true;
    }
    return val_type(r, out);
}

bool Decoder::limits(Reader& r, Limits& out, bool memory)
{
    std::uint8_t const flags = r.byte();
    if (!check(r))
        return false;
    std::uint8_t const allowed = memory ? (m_features.custom_page_sizes ? 0x0F : 0x07) : 0x05;
    if ((flags & ~allowed) != 0 || (!memory && (flags & 0x02) != 0))
        return malformed(r, memory ? "malformed memory limits flags" : "malformed table limits flags");
    out.is64 = (flags & 0x04) != 0;
    out.shared = (flags & 0x02) != 0;
    if (out.shared && !m_features.threads)
        return malformed(r, "shared memories need threads");
    out.min = out.is64 ? r.u64() : r.u32();
    if ((flags & 0x01) != 0)
        out.max = out.is64 ? r.u64() : r.u32();
    if ((flags & 0x08) != 0) {
        std::uint32_t const log2 = r.u32();
        if (!check(r))
            return false;
        if (log2 != 0 && log2 != 16)
            return invalid(r, "invalid custom page size");
        out.page_size_log2 = static_cast<std::uint8_t>(log2);
    }
    return check(r);
}

bool Decoder::memory_type(Reader& r, MemoryType& out)
{
    if (!limits(r, out.limits, true))
        return false;
    Limits const& l = out.limits;
    // The most pages a memory may have (§3.2.8): 2^16 of 64 KiB (4 GiB) for
    // a 32-bit memory, 2^48 for a 64-bit one; with one-byte pages, 2^32 and 2^64.
    std::uint64_t const most = l.page_size_log2 == 0 ? (l.is64 ? ~std::uint64_t { 0 } : 0xFFFFFFFFull) : (l.is64 ? (std::uint64_t { 1 } << 48) : 65536);
    if (l.min > most)
        return invalid(r, "memory size must be at most 65536 pages (4GiB)");
    if (l.max && *l.max > most)
        return invalid(r, "memory size must be at most 65536 pages (4GiB)");
    if (l.max && l.min > *l.max)
        return invalid(r, "size minimum must not be greater than maximum");
    if (l.shared && !l.max)
        return invalid(r, "shared memory must have maximum");
    return true;
}

bool Decoder::table_type(Reader& r, TableType& out)
{
    if (!ref_type(r, out.element))
        return false;
    if (!limits(r, out.limits, false))
        return false;
    Limits const& l = out.limits;
    std::uint64_t const most = l.is64 ? ~std::uint64_t { 0 } : 0xFFFFFFFFull;
    if (l.min > most || (l.max && *l.max > most))
        return invalid(r, "table size must be at most 2^32-1");
    if (l.max && l.min > *l.max)
        return invalid(r, "size minimum must not be greater than maximum");
    return true;
}

bool Decoder::global_type(Reader& r, GlobalType& out)
{
    if (!val_type(r, out.type))
        return false;
    std::uint8_t const m = r.byte();
    if (!check(r))
        return false;
    if (m > 1)
        return malformed(r, "malformed mutability");
    out.mutable_ = m == 1;
    return true;
}

bool Decoder::type_index(Reader& r, std::uint32_t& canonical, bool must_be_func)
{
    std::uint32_t const index = r.u32();
    if (!check(r))
        return false;
    if (index >= m_module->types.size())
        return invalid(r, "unknown type " + std::to_string(index));
    canonical = m_module->types[index];
    if (must_be_func && TypeRegistry::the().get(canonical).kind != CompositeKind::Func)
        return invalid(r, "type mismatch: not a function type");
    return true;
}

// §3.2.10: a declared supertype is not final and the type matches it.
bool Decoder::sub_type_valid(Reader& r, TypeDef const& sub)
{
    if (!sub.super)
        return true;
    TypeDef const& super = TypeRegistry::the().get(*sub.super);
    if (super.final)
        return invalid(r, "sub type: type is final");
    if (super.kind != sub.kind)
        return invalid(r, "sub type: type does not match its supertype");
    if (sub.depth > max_subtyping_depth)
        return invalid(r, "subtyping hierarchy too deep");
    switch (sub.kind) {
    case CompositeKind::Func:
        if (sub.params.size() != super.params.size() || sub.results.size() != super.results.size())
            return invalid(r, "sub type: type does not match its supertype");
        for (std::size_t i = 0; i < sub.params.size(); ++i) {
            if (!val_subtype(super.params[i], sub.params[i]))
                return invalid(r, "sub type: type does not match its supertype");
        }
        for (std::size_t i = 0; i < sub.results.size(); ++i) {
            if (!val_subtype(sub.results[i], super.results[i]))
                return invalid(r, "sub type: type does not match its supertype");
        }
        return true;
    case CompositeKind::Struct:
        if (sub.fields.size() < super.fields.size())
            return invalid(r, "sub type: type does not match its supertype");
        for (std::size_t i = 0; i < super.fields.size(); ++i) {
            if (!field_subtype(sub.fields[i], super.fields[i]))
                return invalid(r, "sub type: type does not match its supertype");
        }
        return true;
    case CompositeKind::Array:
        if (!field_subtype(sub.fields[0], super.fields[0]))
            return invalid(r, "sub type: type does not match its supertype");
        return true;
    }
    return true;
}

bool Decoder::types(Reader& r)
{
    std::uint32_t const groups = r.u32();
    if (!check(r))
        return false;
    for (std::uint32_t g = 0; g < groups; ++g) {
        std::uint32_t count = 1;
        bool explicit_group = false;
        if (r.peek() == 0x4E) {
            r.byte();
            count = r.u32();
            explicit_group = true;
            if (!check(r))
                return false;
            if (count > max_rec_group_size)
                return invalid(r, "too many types in a rec group");
        }
        (void)explicit_group;
        auto const base = static_cast<std::uint32_t>(m_module->types.size());
        if (std::uint64_t { base } + count > max_types)
            return invalid(r, "too many types");
        m_group_base = base;
        m_group_end = base + count;
        m_in_group = true;
        std::vector<TypeDef> group;
        group.reserve(count);
        for (std::uint32_t i = 0; i < count; ++i) {
            TypeDef def;
            std::uint8_t form = r.byte();
            if (!check(r))
                return false;
            if (form == 0x50 || form == 0x4F) {
                def.final = form == 0x4F;
                std::uint32_t const supers = r.u32();
                if (!check(r))
                    return false;
                if (supers > 1)
                    return invalid(r, "multiple supertypes");
                if (supers == 1) {
                    std::uint32_t const index = r.u32();
                    if (!check(r))
                        return false;
                    if (index >= base + i)
                        return invalid(r, "unknown type " + std::to_string(index));
                    def.super = index >= base ? (local_type_bit | (index - base)) : m_module->types[index];
                }
                form = r.byte();
                if (!check(r))
                    return false;
            }
            switch (form) {
            case 0x60: {
                def.kind = CompositeKind::Func;
                std::uint32_t const np = r.u32();
                if (!check(r))
                    return false;
                if (np > max_function_params)
                    return invalid(r, "too many parameters");
                for (std::uint32_t k = 0; k < np; ++k) {
                    ValType t;
                    if (!val_type(r, t))
                        return false;
                    def.params.push_back(t);
                }
                std::uint32_t const nr = r.u32();
                if (!check(r))
                    return false;
                if (nr > max_function_results)
                    return invalid(r, "too many results");
                for (std::uint32_t k = 0; k < nr; ++k) {
                    ValType t;
                    if (!val_type(r, t))
                        return false;
                    def.results.push_back(t);
                }
                break;
            }
            case 0x5F: {
                def.kind = CompositeKind::Struct;
                std::uint32_t const n = r.u32();
                if (!check(r))
                    return false;
                if (n > max_struct_fields)
                    return invalid(r, "too many struct fields");
                for (std::uint32_t k = 0; k < n; ++k) {
                    FieldType f;
                    if (!storage_type(r, f.type))
                        return false;
                    std::uint8_t const m = r.byte();
                    if (!check(r))
                        return false;
                    if (m > 1)
                        return malformed(r, "malformed mutability");
                    f.mutable_ = m == 1;
                    def.fields.push_back(f);
                }
                break;
            }
            case 0x5E: {
                def.kind = CompositeKind::Array;
                FieldType f;
                if (!storage_type(r, f.type))
                    return false;
                std::uint8_t const m = r.byte();
                if (!check(r))
                    return false;
                if (m > 1)
                    return malformed(r, "malformed mutability");
                f.mutable_ = m == 1;
                def.fields.push_back(f);
                break;
            }
            default:
                return malformed(r, "malformed type");
            }
            group.push_back(std::move(def));
            // Later types of this group may be named only once they are
            // declared as supertypes; references are fine as they are.
            m_module->types.push_back(0); // placeholder, set below
        }
        m_in_group = false;
        std::uint32_t const first = TypeRegistry::the().intern(group);
        for (std::uint32_t i = 0; i < count; ++i)
            m_module->types[base + i] = first + i;
        for (std::uint32_t i = 0; i < count; ++i) {
            if (!sub_type_valid(r, TypeRegistry::the().get(first + i)))
                return false;
        }
    }
    return check(r);
}

bool Decoder::imports(Reader& r)
{
    std::uint32_t const n = r.u32();
    if (!check(r))
        return false;
    if (n > max_imports)
        return invalid(r, "too many imports");
    Module& m = *m_module;
    for (std::uint32_t i = 0; i < n; ++i) {
        Import im;
        im.module = r.name();
        if (!check(r))
            return false;
        im.name = r.name();
        if (!check(r))
            return false;
        std::uint8_t const kind = r.byte();
        if (!check(r))
            return false;
        switch (kind) {
        case 0x00: {
            im.kind = ExternKind::Func;
            if (!type_index(r, im.type_id, true))
                return false;
            Function f;
            f.type_id = im.type_id;
            f.imported = true;
            m.functions.push_back(std::move(f));
            ++m.imported_functions;
            break;
        }
        case 0x01: {
            im.kind = ExternKind::Table;
            if (!table_type(r, im.table))
                return false;
            Table t;
            t.type = im.table;
            t.imported = true;
            m.tables.push_back(std::move(t));
            ++m.imported_tables;
            break;
        }
        case 0x02:
            im.kind = ExternKind::Memory;
            if (!memory_type(r, im.memory))
                return false;
            m.memories.push_back(im.memory);
            m.memory_imported.push_back(true);
            ++m.imported_memories;
            break;
        case 0x03: {
            im.kind = ExternKind::Global;
            if (!global_type(r, im.global))
                return false;
            Global g;
            g.type = im.global;
            g.imported = true;
            m.globals.push_back(std::move(g));
            ++m.imported_globals;
            break;
        }
        case 0x04: {
            im.kind = ExternKind::Tag;
            std::uint8_t const attribute = r.byte();
            if (!check(r))
                return false;
            if (attribute != 0)
                return malformed(r, "malformed tag attribute");
            if (!type_index(r, im.type_id, true))
                return false;
            if (!TypeRegistry::the().get(im.type_id).results.empty())
                return invalid(r, "non-empty tag result type");
            Tag t;
            t.type_id = im.type_id;
            t.imported = true;
            m.tags.push_back(t);
            ++m.imported_tags;
            break;
        }
        default:
            return malformed(r, "malformed import kind");
        }
        m.imports.push_back(std::move(im));
    }
    return check(r);
}

bool Decoder::functions(Reader& r)
{
    std::uint32_t const n = r.u32();
    if (!check(r))
        return false;
    if (std::uint64_t { n } + m_module->functions.size() > max_functions)
        return invalid(r, "too many functions");
    for (std::uint32_t i = 0; i < n; ++i) {
        Function f;
        if (!type_index(r, f.type_id, true))
            return false;
        m_module->functions.push_back(std::move(f));
    }
    m_declared_functions = n;
    return check(r);
}

bool Decoder::tables(Reader& r)
{
    std::uint32_t const n = r.u32();
    if (!check(r))
        return false;
    if (std::uint64_t { n } + m_module->tables.size() > max_tables)
        return invalid(r, "too many tables");
    for (std::uint32_t i = 0; i < n; ++i) {
        Table t;
        bool with_init = false;
        if (r.peek() == 0x40) {
            r.byte();
            if (r.byte() != 0x00)
                return malformed(r, "malformed table");
            with_init = true;
        }
        if (!table_type(r, t.type))
            return false;
        if (with_init) {
            ConstExpr init;
            if (!compile_const(*m_module, m_features, r, t.type.element, static_cast<std::uint32_t>(m_module->globals.size()), init, m_error))
                return false;
            t.init = std::move(init);
        } else if (!t.type.element.nullable) {
            return invalid(r, "type mismatch: a table of non-nullable references needs an initializer");
        }
        m_module->tables.push_back(std::move(t));
    }
    return check(r);
}

bool Decoder::memories(Reader& r)
{
    std::uint32_t const n = r.u32();
    if (!check(r))
        return false;
    if (std::uint64_t { n } + m_module->memories.size() > max_memories)
        return invalid(r, "too many memories");
    for (std::uint32_t i = 0; i < n; ++i) {
        MemoryType t;
        if (!memory_type(r, t))
            return false;
        m_module->memories.push_back(t);
        m_module->memory_imported.push_back(false);
    }
    return check(r);
}

bool Decoder::tags(Reader& r)
{
    std::uint32_t const n = r.u32();
    if (!check(r))
        return false;
    for (std::uint32_t i = 0; i < n; ++i) {
        std::uint8_t const attribute = r.byte();
        if (!check(r))
            return false;
        if (attribute != 0)
            return malformed(r, "malformed tag attribute");
        Tag t;
        if (!type_index(r, t.type_id, true))
            return false;
        if (!TypeRegistry::the().get(t.type_id).results.empty())
            return invalid(r, "non-empty tag result type");
        m_module->tags.push_back(t);
    }
    return check(r);
}

bool Decoder::globals(Reader& r)
{
    std::uint32_t const n = r.u32();
    if (!check(r))
        return false;
    if (std::uint64_t { n } + m_module->globals.size() > max_globals)
        return invalid(r, "too many globals");
    for (std::uint32_t i = 0; i < n; ++i) {
        Global g;
        if (!global_type(r, g.type))
            return false;
        if (!compile_const(*m_module, m_features, r, g.type.type, static_cast<std::uint32_t>(m_module->globals.size()), g.init, m_error))
            return false;
        m_module->globals.push_back(std::move(g));
    }
    return check(r);
}

bool Decoder::exports(Reader& r)
{
    std::uint32_t const n = r.u32();
    if (!check(r))
        return false;
    if (n > max_exports)
        return invalid(r, "too many exports");
    std::unordered_set<std::string> names;
    Module& m = *m_module;
    for (std::uint32_t i = 0; i < n; ++i) {
        Export e;
        e.name = r.name();
        if (!check(r))
            return false;
        std::uint8_t const kind = r.byte();
        e.index = r.u32();
        if (!check(r))
            return false;
        std::size_t limit = 0;
        switch (kind) {
        case 0:
            limit = m.functions.size();
            break;
        case 1:
            limit = m.tables.size();
            break;
        case 2:
            limit = m.memories.size();
            break;
        case 3:
            limit = m.globals.size();
            break;
        case 4:
            limit = m.tags.size();
            break;
        default:
            return malformed(r, "malformed export kind");
        }
        e.kind = static_cast<ExternKind>(kind);
        if (e.index >= limit) {
            static char const* const what[] = { "function", "table", "memory", "global", "tag" };
            return invalid(r, std::string("unknown ") + what[kind] + " " + std::to_string(e.index));
        }
        if (!names.insert(e.name).second)
            return invalid(r, "duplicate export name");
        if (e.kind == ExternKind::Func)
            m.declared_refs[e.index] = true;
        m.exports.push_back(std::move(e));
    }
    return check(r);
}

bool Decoder::start(Reader& r)
{
    std::uint32_t const index = r.u32();
    if (!check(r))
        return false;
    if (index >= m_module->functions.size())
        return invalid(r, "unknown function " + std::to_string(index));
    TypeDef const& t = TypeRegistry::the().get(m_module->functions[index].type_id);
    if (!t.params.empty() || !t.results.empty())
        return invalid(r, "start function must have type [] -> []");
    m_module->start = index;
    return true;
}

bool Decoder::elements(Reader& r)
{
    std::uint32_t const n = r.u32();
    if (!check(r))
        return false;
    if (n > max_element_segments)
        return invalid(r, "too many element segments");
    Module& m = *m_module;
    for (std::uint32_t i = 0; i < n; ++i) {
        std::uint32_t const flags = r.u32();
        if (!check(r))
            return false;
        if (flags > 7)
            return malformed(r, "malformed elements segment kind");
        ElementSegment seg;
        bool const passive_or_declarative = (flags & 1) != 0;
        bool const explicit_table = (flags & 2) != 0;
        bool const expressions = (flags & 4) != 0;
        if (!passive_or_declarative) {
            seg.mode = SegmentMode::Active;
            if (explicit_table) {
                seg.table = r.u32();
                if (!check(r))
                    return false;
            }
            if (seg.table >= m.tables.size())
                return invalid(r, "unknown table " + std::to_string(seg.table));
            ValType const at = m.tables[seg.table].type.limits.is64 ? ValType::i64() : ValType::i32();
            if (!compile_const(m, m_features, r, at, static_cast<std::uint32_t>(m.globals.size()), seg.offset, m_error))
                return false;
        } else {
            seg.mode = explicit_table ? SegmentMode::Declarative : SegmentMode::Passive;
        }
        // The element kind or type: absent in flags 0 and 4 (funcref), a
        // kind byte (0x00 = funcref) for 1-3, a reference type for 5-7.
        if (flags == 0 || flags == 4) {
            seg.type = ValType::ref(AbsHeap::Func, flags == 4);
            if (flags == 0)
                seg.type = ValType::ref(AbsHeap::Func, false);
        } else if (!expressions) {
            std::uint8_t const kind = r.byte();
            if (!check(r))
                return false;
            if (kind != 0x00)
                return malformed(r, "malformed element kind");
            seg.type = ValType::ref(AbsHeap::Func, false);
        } else {
            if (!ref_type(r, seg.type))
                return false;
        }
        std::uint32_t const count = r.u32();
        if (!check(r))
            return false;
        if (count > max_table_init_size)
            return invalid(r, "too many elements");
        for (std::uint32_t k = 0; k < count; ++k) {
            ConstExpr item;
            if (!expressions) {
                std::uint32_t const f = r.u32();
                if (!check(r))
                    return false;
                if (f >= m.functions.size())
                    return invalid(r, "unknown function " + std::to_string(f));
                m.declared_refs[f] = true;
                item.simple = ConstExpr::Simple::RefFunc;
                item.bits[0] = f;
                item.type = ValType::ref(HeapType::defined(m.functions[f].type_id), false);
            } else if (!compile_const(m, m_features, r, seg.type, static_cast<std::uint32_t>(m.globals.size()), item, m_error)) {
                return false;
            }
            seg.items.push_back(std::move(item));
        }
        if (seg.mode == SegmentMode::Active) {
            ValType const element = m.tables[seg.table].type.element;
            if (!val_subtype(seg.type, element))
                return invalid(r, "type mismatch: element segment does not match its table");
        }
        m.elements.push_back(std::move(seg));
    }
    return check(r);
}

bool Decoder::data_count(Reader& r)
{
    m_module->data_count = r.u32();
    return check(r);
}

bool Decoder::code(Reader& r)
{
    std::uint32_t const n = r.u32();
    if (!check(r))
        return false;
    if (n != m_declared_functions)
        return malformed(r, "function and code section have inconsistent lengths");
    m_saw_code = true;
    Module& m = *m_module;
    for (std::uint32_t i = 0; i < n; ++i) {
        std::uint32_t const size = r.u32();
        if (!check(r))
            return false;
        if (size > max_function_size)
            return invalid(r, "function body too big");
        std::size_t const offset = r.offset();
        auto const body = r.take(size);
        if (!check(r))
            return false;
        std::uint32_t const index = m.imported_functions + i;
        Function& f = m.functions[index];
        f.body_offset = static_cast<std::uint32_t>(offset);
        f.body_size = size;
        auto code = std::make_shared<Code>();
        BodyInput const input { m, m_features, index, body, offset };
        if (!compile_body(input, *code, m_error))
            return false;
        f.code = std::move(code);
    }
    // Compiled code, once every body is known (a call names its callee's).
    for (std::uint32_t i = 0; i < n; ++i)
        jit::compile(*m.functions[m.imported_functions + i].code, m);
    return check(r);
}

bool Decoder::data(Reader& r)
{
    std::uint32_t const n = r.u32();
    if (!check(r))
        return false;
    if (n > max_data_segments)
        return invalid(r, "too many data segments");
    if (m_module->data_count && *m_module->data_count != n)
        return malformed(r, "data count and data section have inconsistent lengths");
    Module& m = *m_module;
    for (std::uint32_t i = 0; i < n; ++i) {
        std::uint32_t const flags = r.u32();
        if (!check(r))
            return false;
        DataSegment seg;
        if (flags == 1) {
            seg.mode = SegmentMode::Passive;
        } else if (flags == 0 || flags == 2) {
            seg.mode = SegmentMode::Active;
            if (flags == 2) {
                seg.memory = r.u32();
                if (!check(r))
                    return false;
            }
            if (seg.memory >= m.memories.size())
                return invalid(r, "unknown memory " + std::to_string(seg.memory));
            ValType const at = m.memories[seg.memory].limits.is64 ? ValType::i64() : ValType::i32();
            if (!compile_const(m, m_features, r, at, static_cast<std::uint32_t>(m.globals.size()), seg.offset, m_error))
                return false;
        } else {
            return malformed(r, "malformed data segment kind");
        }
        std::uint32_t const size = r.u32();
        if (!check(r))
            return false;
        seg.data_offset = static_cast<std::uint32_t>(r.offset());
        seg.data_size = size;
        r.take(size);
        if (!check(r))
            return false;
        m.data.push_back(seg);
    }
    return check(r);
}

bool Decoder::custom(Reader& r, std::size_t size)
{
    std::size_t const start = r.position();
    std::string name = r.name();
    if (!check(r))
        return false;
    std::size_t const used = r.position() - start;
    if (used > size)
        return malformed(r, "unexpected end");
    CustomSection c;
    c.name = std::move(name);
    c.offset = static_cast<std::uint32_t>(r.offset());
    c.size = static_cast<std::uint32_t>(size - used);
    r.take(c.size);
    if (!check(r))
        return false;
    m_module->customs.push_back(std::move(c));
    return true;
}

// The order sections must come in (§5.5.2), custom sections aside: the
// tag section sits between memory and global, data count before code.
int section_rank(std::uint8_t id)
{
    switch (id) {
    case 1:
        return 1; // type
    case 2:
        return 2; // import
    case 3:
        return 3; // function
    case 4:
        return 4; // table
    case 5:
        return 5; // memory
    case 13:
        return 6; // tag
    case 6:
        return 7; // global
    case 7:
        return 8; // export
    case 8:
        return 9; // start
    case 9:
        return 10; // element
    case 12:
        return 11; // data count
    case 10:
        return 12; // code
    case 11:
        return 13; // data
    default:
        return -1;
    }
}

bool Decoder::section(std::uint8_t id, Reader& r)
{
    switch (id) {
    case 1:
        return types(r);
    case 2:
        return imports(r);
    case 3:
        return functions(r);
    case 4:
        return tables(r);
    case 5:
        return memories(r);
    case 6:
        return globals(r);
    case 7:
        return exports(r);
    case 8:
        return start(r);
    case 9:
        return elements(r);
    case 10:
        return code(r);
    case 11:
        return data(r);
    case 12:
        return data_count(r);
    case 13:
        return tags(r);
    default:
        return malformed(r, "malformed section id");
    }
}

std::shared_ptr<Module const> Decoder::run()
{
    Module& m = *m_module;
    Reader r(m.bytes);
    if (r.remaining() < 4 || r.fixed32() != 0x6D736100u) {
        malformed(r, "magic header not detected");
        return nullptr;
    }
    if (r.remaining() < 4) {
        malformed(r, "unexpected end");
        return nullptr;
    }
    std::uint32_t const version = r.fixed32();
    if (version != 1) {
        malformed(r, "unknown binary version");
        return nullptr;
    }
    int last_rank = 0;
    bool declared_refs_sized = false;
    while (!r.at_end()) {
        std::uint8_t const id = r.byte();
        std::uint32_t const size = r.u32();
        if (!check(r))
            return nullptr;
        if (size > r.remaining()) {
            malformed(r, "section size mismatch: unexpected end");
            return nullptr;
        }
        std::size_t const section_start = r.offset();
        if (id == 0) {
            Reader body(r.take(size), section_start);
            if (!custom(body, size))
                return nullptr;
            continue;
        }
        int const rank = section_rank(id);
        if (rank < 0) {
            malformed(r, "malformed section id");
            return nullptr;
        }
        if (rank <= last_rank) {
            malformed(r, "unexpected content after last section");
            return nullptr;
        }
        last_rank = rank;
        // Exports and segments mark functions a ref.func may name; the
        // vector is sized once the function section is in.
        if (!declared_refs_sized && rank > 3) {
            m.declared_refs.assign(m.functions.size(), false);
            declared_refs_sized = true;
        }
        if (id == 10 || id == 11) {
            // Bodies and data segments need data.count, if the module uses
            // memory.init/data.drop; checked in the validator.
        }
        Reader body(r.take(size), section_start);
        if (!section(id, body))
            return nullptr;
        if (!body.at_end()) {
            malformed(body, "section size mismatch");
            return nullptr;
        }
    }
    if (!declared_refs_sized)
        m.declared_refs.assign(m.functions.size(), false);
    if (m_declared_functions != 0 && !m_saw_code) {
        malformed(r, "function and code section have inconsistent lengths");
        return nullptr;
    }
    if (m.data_count && m.data.size() != *m.data_count) {
        malformed(r, "data count and data section have inconsistent lengths");
        return nullptr;
    }
    // Names, best effort: a name section that does not decode is ignored (§7.4.1).
    for (CustomSection const& c : m.customs) {
        if (c.name != "name")
            continue;
        Reader nr(std::span(m.bytes).subspan(c.offset, c.size));
        while (!nr.at_end()) {
            std::uint8_t const sub = nr.byte();
            std::uint32_t const size = nr.u32();
            if (!nr.ok() || size > nr.remaining())
                break;
            Reader part(nr.take(size));
            if (sub != 1)
                continue;
            std::uint32_t const count = part.u32();
            for (std::uint32_t i = 0; i < count && part.ok(); ++i) {
                std::uint32_t const index = part.u32();
                std::string name = part.name();
                if (part.ok())
                    m.function_names.emplace_back(index, std::move(name));
            }
        }
        break;
    }
    return m_module;
}

} // namespace

std::shared_ptr<Module const> compile(std::span<std::uint8_t const> bytes, Features const& features, CompileError* error)
{
    CompileError local;
    CompileError& e = error != nullptr ? *error : local;
    e = {};
    Decoder decoder(bytes, features, e);
    auto module = decoder.run();
    if (!e.message.empty())
        return nullptr;
    return module;
}

} // namespace sashfold::wasm
