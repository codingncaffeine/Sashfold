#include "wasm/Instantiate.h"

#include <algorithm>

namespace sashfold::wasm {

namespace {

// Keeps cells under construction alive across allocations: instantiation
// allocates many, and a collection may come at any of them.
class Pins final : public js::RootProvider {
public:
    explicit Pins(js::Heap& heap)
        : m_heap(heap)
    {
        m_heap.add_root_provider(this);
    }
    ~Pins() override { m_heap.remove_root_provider(this); }
    Pins(Pins const&) = delete;
    Pins& operator=(Pins const&) = delete;
    void pin(js::Cell* c) { m_cells.push_back(c); }
    void pin_ref(Ref r) { m_refs.push_back(r); }
    void trace_roots(js::Tracer& t) override
    {
        for (js::Cell* c : m_cells)
            t.visit(c);
        for (Ref r : m_refs)
            trace_ref(t, r);
    }

private:
    js::Heap& m_heap;
    std::vector<js::Cell*> m_cells;
    std::vector<Ref> m_refs;
};

bool limits_match(std::uint64_t actual_min, std::optional<std::uint64_t> actual_max, Limits const& expected)
{
    if (actual_min < expected.min)
        return false;
    if (expected.max) {
        if (!actual_max || *actual_max > *expected.max)
            return false;
    }
    return true;
}

} // namespace

bool import_matches(Import const& import, ExternValue const& value, std::string& why)
{
    why = "incompatible import type";
    if (value.object == nullptr)
        return false;
    switch (import.kind) {
    case ExternKind::Func: {
        if (value.object->wasm_kind() != Kind::Function)
            return false;
        auto const* f = static_cast<FunctionInstance const*>(value.object);
        return TypeRegistry::the().is_subtype(f->type_id(), import.type_id);
    }
    case ExternKind::Table: {
        if (value.object->wasm_kind() != Kind::Table)
            return false;
        auto* t = static_cast<TableInstance*>(value.object);
        TableType const& a = t->type();
        if (a.limits.is64 != import.table.limits.is64)
            return false;
        if (!(a.element == import.table.element))
            return false;
        return limits_match(t->size(), a.limits.max, import.table.limits);
    }
    case ExternKind::Memory: {
        if (value.object->wasm_kind() != Kind::Memory)
            return false;
        auto* m = static_cast<MemoryInstance*>(value.object);
        Limits const& a = m->type().limits;
        Limits const& e = import.memory.limits;
        if (a.is64 != e.is64 || a.shared != e.shared || a.page_size_log2 != e.page_size_log2)
            return false;
        return limits_match(m->pages(), a.max, e);
    }
    case ExternKind::Global: {
        if (value.object->wasm_kind() != Kind::Global)
            return false;
        auto* g = static_cast<GlobalInstance*>(value.object);
        GlobalType const& a = g->type();
        if (a.mutable_ != import.global.mutable_)
            return false;
        if (a.mutable_)
            return a.type == import.global.type;
        return val_subtype(a.type, import.global.type);
    }
    case ExternKind::Tag: {
        if (value.object->wasm_kind() != Kind::Tag)
            return false;
        return static_cast<TagInstance*>(value.object)->type_id() == import.type_id;
    }
    }
    return false;
}

FunctionInstance* make_host_function(js::Heap& heap, std::uint32_t type_id, HostCall call, js::Cell* data)
{
    return heap.allocate<FunctionInstance>(type_id, call, data);
}

std::uint32_t function_type(std::vector<ValType> params, std::vector<ValType> results)
{
    TypeDef def;
    def.kind = CompositeKind::Func;
    def.final = true;
    def.params = std::move(params);
    def.results = std::move(results);
    return TypeRegistry::the().intern({ def });
}

std::optional<ExternValue> find_export(Instance& instance, std::string_view name)
{
    for (Export const& e : instance.module().exports) {
        if (e.name != name)
            continue;
        ExternValue v;
        v.kind = e.kind;
        switch (e.kind) {
        case ExternKind::Func:
            v.object = instance.functions[e.index];
            break;
        case ExternKind::Table:
            v.object = instance.tables[e.index];
            break;
        case ExternKind::Memory:
            v.object = instance.memories[e.index];
            break;
        case ExternKind::Global:
            v.object = instance.globals[e.index];
            break;
        case ExternKind::Tag:
            v.object = instance.tags[e.index];
            break;
        }
        return v;
    }
    return std::nullopt;
}

InstantiateResult instantiate(Machine& machine, std::shared_ptr<Module const> const& module_ptr, std::vector<ExternValue> const& imports)
{
    InstantiateResult result;
    Module const& module = *module_ptr;
    js::Heap& heap = machine.heap();
    if (imports.size() != module.imports.size()) {
        result.status = InstantiateResult::Status::LinkError;
        result.message = "wrong number of imports";
        return result;
    }
    for (std::size_t i = 0; i < imports.size(); ++i) {
        std::string why;
        if (imports[i].kind != module.imports[i].kind || !import_matches(module.imports[i], imports[i], why)) {
            result.status = InstantiateResult::Status::LinkError;
            result.message = why + " for import \"" + module.imports[i].module + "\" \"" + module.imports[i].name + "\"";
            return result;
        }
    }

    Pins pins(heap);
    for (ExternValue const& v : imports)
        pins.pin(v.object);
    Instance* const instance = heap.allocate<Instance>(module_ptr);
    pins.pin(instance);

    // Imports first, in each index space.
    for (ExternValue const& v : imports) {
        switch (v.kind) {
        case ExternKind::Func:
            instance->functions.push_back(static_cast<FunctionInstance*>(v.object));
            break;
        case ExternKind::Table:
            instance->tables.push_back(static_cast<TableInstance*>(v.object));
            break;
        case ExternKind::Memory:
            instance->memories.push_back(static_cast<MemoryInstance*>(v.object));
            break;
        case ExternKind::Global:
            instance->globals.push_back(static_cast<GlobalInstance*>(v.object));
            instance->global_values.push_back(static_cast<GlobalInstance*>(v.object)->value());
            break;
        case ExternKind::Tag:
            instance->tags.push_back(static_cast<TagInstance*>(v.object));
            break;
        }
    }
    for (std::size_t i = module.imported_functions; i < module.functions.size(); ++i)
        instance->functions.push_back(heap.allocate<FunctionInstance>(module.functions[i].type_id, instance, static_cast<std::uint32_t>(i)));
    for (std::size_t i = module.imported_tags; i < module.tags.size(); ++i)
        instance->tags.push_back(heap.allocate<TagInstance>(module.tags[i].type_id));
    for (std::size_t i = module.imported_memories; i < module.memories.size(); ++i) {
        auto* m = heap.allocate<MemoryInstance>(module.memories[i]);
        instance->memories.push_back(m);
        if (!m->ok()) {
            result.status = InstantiateResult::Status::LinkError;
            result.message = "could not allocate memory";
            return result;
        }
    }

    auto fail_eval = [&](Machine::Outcome outcome) {
        result.status = outcome == Machine::Outcome::Exception ? InstantiateResult::Status::Exception : InstantiateResult::Status::Trap;
        result.message = outcome == Machine::Outcome::Exception ? "uncaught exception" : trap_message(machine.trap());
        result.instance = instance;
        return result;
    };

    // Globals, each seeing the ones before it.
    for (std::size_t i = module.imported_globals; i < module.globals.size(); ++i) {
        std::uint64_t value[2] = { 0, 0 };
        if (auto outcome = machine.evaluate(*instance, module.globals[i].init, value); outcome != Machine::Outcome::Ok)
            return fail_eval(outcome);
        pins.pin_ref(module.globals[i].type.type.is_ref() ? value[0] : 0);
        auto* g = heap.allocate<GlobalInstance>(module.globals[i].type);
        g->value()[0] = value[0];
        g->value()[1] = value[1];
        instance->globals.push_back(g);
        instance->global_values.push_back(g->value());
    }
    // Tables, with their initial value.
    for (std::size_t i = module.imported_tables; i < module.tables.size(); ++i) {
        Table const& t = module.tables[i];
        Ref init = 0;
        if (t.init) {
            std::uint64_t value[2] = { 0, 0 };
            if (auto outcome = machine.evaluate(*instance, *t.init, value); outcome != Machine::Outcome::Ok)
                return fail_eval(outcome);
            init = value[0];
            pins.pin_ref(init);
        }
        if (t.type.limits.min > 10000000) {
            result.status = InstantiateResult::Status::LinkError;
            result.message = "table too large";
            return result;
        }
        instance->tables.push_back(heap.allocate<TableInstance>(t.type, init));
    }
    // Element segments' references.
    instance->elements.resize(module.elements.size());
    for (std::size_t i = 0; i < module.elements.size(); ++i) {
        ElementSegment const& seg = module.elements[i];
        std::vector<Ref>& refs = instance->elements[i];
        refs.reserve(seg.items.size());
        for (ConstExpr const& item : seg.items) {
            std::uint64_t value[2] = { 0, 0 };
            if (auto outcome = machine.evaluate(*instance, item, value); outcome != Machine::Outcome::Ok)
                return fail_eval(outcome);
            refs.push_back(value[0]);
        }
    }
    instance->data_dropped.assign(module.data.size(), false);

    // Active and declarative element segments, in order.
    for (std::size_t i = 0; i < module.elements.size(); ++i) {
        ElementSegment const& seg = module.elements[i];
        if (seg.mode == SegmentMode::Passive)
            continue;
        if (seg.mode == SegmentMode::Active) {
            std::uint64_t offset[2] = { 0, 0 };
            if (auto outcome = machine.evaluate(*instance, seg.offset, offset); outcome != Machine::Outcome::Ok)
                return fail_eval(outcome);
            TableInstance* const table = instance->tables[seg.table];
            std::vector<Ref> const& refs = instance->elements[i];
            std::uint64_t const d = offset[0];
            if (d > table->size() || refs.size() > table->size() - d) {
                result.status = InstantiateResult::Status::Trap;
                result.message = trap_message(Trap::TableOutOfBounds);
                result.instance = instance;
                return result;
            }
            std::copy(refs.begin(), refs.end(), table->data() + d);
        }
        std::vector<Ref>().swap(instance->elements[i]);
    }
    // Active data segments, in order.
    for (std::size_t i = 0; i < module.data.size(); ++i) {
        DataSegment const& seg = module.data[i];
        if (seg.mode != SegmentMode::Active)
            continue;
        std::uint64_t offset[2] = { 0, 0 };
        if (auto outcome = machine.evaluate(*instance, seg.offset, offset); outcome != Machine::Outcome::Ok)
            return fail_eval(outcome);
        if (!Machine::memory_init(*instance->memories[seg.memory], module, seg, offset[0], 0, seg.data_size)) {
            result.status = InstantiateResult::Status::Trap;
            result.message = trap_message(Trap::MemoryOutOfBounds);
            result.instance = instance;
            return result;
        }
        instance->data_dropped[i] = true;
    }
    // The start function.
    if (module.start) {
        auto const outcome = machine.call(*instance->functions[*module.start], {}, {});
        if (outcome != Machine::Outcome::Ok)
            return fail_eval(outcome);
    }
    result.instance = instance;
    return result;
}

} // namespace sashfold::wasm
