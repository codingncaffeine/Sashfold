#include "wasm/Types.h"

#include <algorithm>

namespace sashfold::wasm {

TypeRegistry& TypeRegistry::the()
{
    static TypeRegistry registry;
    return registry;
}

namespace {

void key_heap(std::string& key, HeapType h)
{
    if (h.is_index) {
        key += (h.id & local_type_bit) != 0 ? 'L' : 'C';
        key += std::to_string(h.id & ~local_type_bit);
    } else {
        key += 'A';
        key += std::to_string(static_cast<int>(h.abs));
    }
    key += ',';
}

void key_val(std::string& key, ValType t)
{
    key += static_cast<char>('a' + static_cast<int>(t.kind));
    if (t.kind == ValKind::Ref) {
        key += t.nullable ? 'n' : 'r';
        key_heap(key, t.heap);
    }
}

std::uint32_t byte_size(ValType t)
{
    switch (t.kind) {
    case ValKind::I8:
        return 1;
    case ValKind::I16:
        return 2;
    case ValKind::I32:
    case ValKind::F32:
        return 4;
    case ValKind::V128:
        return 16;
    default:
        return 8;
    }
}

void resolve(ValType& t, std::uint32_t base)
{
    if (t.kind == ValKind::Ref && t.heap.is_index && (t.heap.id & local_type_bit) != 0)
        t.heap.id = base + (t.heap.id & ~local_type_bit);
}

} // namespace

std::uint32_t TypeRegistry::intern(std::vector<TypeDef> const& group)
{
    std::string key;
    key += std::to_string(group.size());
    key += ':';
    for (TypeDef const& t : group) {
        key += static_cast<char>('0' + static_cast<int>(t.kind));
        key += t.final ? 'f' : 'o';
        if (t.super) {
            key += 'S';
            key_heap(key, HeapType::defined(*t.super));
        }
        key += 'p';
        for (ValType const& v : t.params)
            key_val(key, v);
        key += 'r';
        for (ValType const& v : t.results)
            key_val(key, v);
        key += 'f';
        for (FieldType const& f : t.fields) {
            key += f.mutable_ ? 'm' : 'c';
            key_val(key, f.type);
        }
        key += ';';
    }

    std::lock_guard const hold(m_lock);
    if (auto found = m_groups.find(key); found != m_groups.end())
        return found->second;

    auto const base = static_cast<std::uint32_t>(m_types.size());
    for (std::uint32_t i = 0; i < group.size(); ++i) {
        auto def = std::make_unique<TypeDef>(group[i]);
        for (ValType& v : def->params)
            resolve(v, base);
        for (ValType& v : def->results)
            resolve(v, base);
        for (FieldType& f : def->fields)
            resolve(f.type, base);
        if (def->super && (*def->super & local_type_bit) != 0)
            def->super = base + (*def->super & ~local_type_bit);
        def->group = base;
        def->index_in_group = i;
        def->depth = 0;
        if (def->super) {
            // A supertype has a smaller index, so it is in the table already
            // (this group's earlier types were pushed above).
            def->depth = m_types[*def->super]->depth + 1;
        }
        def->param_slots = 0;
        for (ValType const& v : def->params)
            def->param_slots += v.slots();
        def->result_slots = 0;
        for (ValType const& v : def->results)
            def->result_slots += v.slots();
        if (def->kind == CompositeKind::Struct) {
            std::uint32_t offset = 0;
            def->field_offsets.clear();
            for (FieldType const& f : def->fields) {
                std::uint32_t const size = byte_size(f.type);
                offset = (offset + size - 1) / size * size;
                def->field_offsets.push_back(offset);
                offset += size;
            }
            def->struct_size = (offset + 7) / 8 * 8;
        }
        m_types.push_back(std::move(def));
    }
    m_groups.emplace(std::move(key), base);
    return base;
}

TypeDef const& TypeRegistry::get(std::uint32_t id) const
{
    std::lock_guard const hold(m_lock);
    return *m_types[id];
}

bool TypeRegistry::is_subtype(std::uint32_t sub, std::uint32_t super) const
{
    if (sub == super)
        return true;
    std::lock_guard const hold(m_lock);
    TypeDef const* t = m_types[sub].get();
    TypeDef const* const target = m_types[super].get();
    if (t->depth <= target->depth)
        return false;
    while (t->depth > target->depth)
        t = m_types[*t->super].get();
    return t == target;
}

AbsHeap heap_top(HeapType h)
{
    if (h.is_index) {
        switch (TypeRegistry::the().get(h.id).kind) {
        case CompositeKind::Func:
            return AbsHeap::Func;
        default:
            return AbsHeap::Any;
        }
    }
    switch (h.abs) {
    case AbsHeap::Func:
    case AbsHeap::NoFunc:
        return AbsHeap::Func;
    case AbsHeap::Extern:
    case AbsHeap::NoExtern:
        return AbsHeap::Extern;
    case AbsHeap::Exn:
    case AbsHeap::NoExn:
        return AbsHeap::Exn;
    case AbsHeap::Bot:
        return AbsHeap::Bot;
    default:
        return AbsHeap::Any;
    }
}

AbsHeap heap_bottom(HeapType h)
{
    switch (heap_top(h)) {
    case AbsHeap::Func:
        return AbsHeap::NoFunc;
    case AbsHeap::Extern:
        return AbsHeap::NoExtern;
    case AbsHeap::Exn:
        return AbsHeap::NoExn;
    case AbsHeap::Bot:
        return AbsHeap::Bot;
    default:
        return AbsHeap::None;
    }
}

bool heap_subtype(HeapType sub, HeapType super)
{
    if (sub == super)
        return true;
    if (!sub.is_index && sub.abs == AbsHeap::Bot)
        return true;
    if (super.is_index && !sub.is_index)
        return sub.abs == heap_bottom(super); // none <: $struct, nofunc <: $func
    if (sub.is_index && super.is_index)
        return TypeRegistry::the().is_subtype(sub.id, super.id);
    if (sub.is_index) {
        CompositeKind const kind = TypeRegistry::the().get(sub.id).kind;
        switch (super.abs) {
        case AbsHeap::Func:
            return kind == CompositeKind::Func;
        case AbsHeap::Struct:
            return kind == CompositeKind::Struct;
        case AbsHeap::Array:
            return kind == CompositeKind::Array;
        case AbsHeap::Eq:
        case AbsHeap::Any:
            return kind != CompositeKind::Func;
        default:
            return false;
        }
    }
    // Both abstract.
    switch (sub.abs) {
    case AbsHeap::None:
        return heap_top(super) == AbsHeap::Any;
    case AbsHeap::NoFunc:
        return heap_top(super) == AbsHeap::Func;
    case AbsHeap::NoExtern:
        return heap_top(super) == AbsHeap::Extern;
    case AbsHeap::NoExn:
        return heap_top(super) == AbsHeap::Exn;
    case AbsHeap::I31:
    case AbsHeap::Struct:
    case AbsHeap::Array:
        return super.abs == AbsHeap::Eq || super.abs == AbsHeap::Any;
    case AbsHeap::Eq:
        return super.abs == AbsHeap::Any;
    default:
        return false;
    }
}

bool val_subtype(ValType sub, ValType super)
{
    if (sub.kind == ValKind::Bot)
        return true;
    if (sub.kind != super.kind)
        return false;
    if (sub.kind != ValKind::Ref)
        return true;
    if (sub.nullable && !super.nullable)
        return false;
    return heap_subtype(sub.heap, super.heap);
}

bool field_subtype(FieldType const& sub, FieldType const& super)
{
    if (sub.mutable_ != super.mutable_)
        return false;
    if (sub.mutable_)
        return sub.type == super.type; // invariant
    if (sub.type.is_packed() || super.type.is_packed())
        return sub.type.kind == super.type.kind;
    return val_subtype(sub.type, super.type);
}

std::string to_string(HeapType h)
{
    if (h.is_index)
        return "$" + std::to_string(h.id);
    static char const* const names[] = { "noexn", "nofunc", "noextern", "none", "func", "extern", "any", "eq", "i31", "struct", "array", "exn", "bot" };
    return names[static_cast<int>(h.abs)];
}

std::string to_string(ValType t)
{
    switch (t.kind) {
    case ValKind::I32:
        return "i32";
    case ValKind::I64:
        return "i64";
    case ValKind::F32:
        return "f32";
    case ValKind::F64:
        return "f64";
    case ValKind::V128:
        return "v128";
    case ValKind::I8:
        return "i8";
    case ValKind::I16:
        return "i16";
    case ValKind::Bot:
        return "bot";
    case ValKind::Ref:
        return std::string(t.nullable ? "(ref null " : "(ref ") + to_string(t.heap) + ")";
    }
    return "?";
}

} // namespace sashfold::wasm
