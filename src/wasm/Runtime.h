#pragma once

// WebAssembly's runtime structure (§4.2): function, table, memory, global,
// tag, exception, struct and array instances, and module instances. Each
// is a cell of the JavaScript engine's heap, as in V8 and SpiderMonkey, so
// one collector keeps everything a page holds alive — a JS object holding
// a table holding a function holding its instance holding a memory.
//
// A reference value (funcref, externref, anyref, exnref …) is one word: 0
// for null, (n << 1) | 1 for an i31, otherwise a Cell*.

#include "js/Heap.h"
#include "js/SharedBlock.h"
#include "js/Value.h"
#include "wasm/Module.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace sashfold::wasm {

using Ref = std::uintptr_t;

inline js::Cell* ref_cell(Ref r) { return (r == 0 || (r & 1) != 0) ? nullptr : reinterpret_cast<js::Cell*>(r); }
inline bool ref_is_i31(Ref r) { return (r & 1) != 0; }
inline Ref ref_of(js::Cell const* c) { return reinterpret_cast<Ref>(c); }
inline Ref i31_ref(std::uint32_t value) { return (static_cast<Ref>(value & 0x7FFFFFFFu) << 1) | 1; }
inline void trace_ref(js::Tracer& t, Ref r)
{
    if (js::Cell* c = ref_cell(r))
        t.visit(c);
}

// What each wasm cell is, so a Ref can be told apart without RTTI.
enum class Kind : std::uint8_t { Function, Table, Memory, Global, Tag, Exception, Struct, Array, Instance, Extern, Continuation };

class Object : public js::Cell {
public:
    explicit Object(Kind kind)
        : m_wasm_kind(kind)
    {
    }
    Kind wasm_kind() const { return m_wasm_kind; }
    // The JS API's object for it (an Exported Function, a WebAssembly.Memory
    // …), made once so it keeps its identity; traced by every subclass.
    js::Cell* js_wrapper = nullptr;

private:
    Kind m_wasm_kind;
};

// Only a wasm cell is ever a Ref; this asks which.
inline Object* ref_object(Ref r) { return static_cast<Object*>(ref_cell(r)); }

class Instance;
class Machine;

// A host function's body: arguments in `slots` (as the stack holds them),
// results written to the same slots from the start. Returns false for a
// trap or an exception, which it has handed to the machine.
using HostCall = bool (*)(Machine&, class FunctionInstance&, std::uint64_t* slots);

class FunctionInstance final : public Object {
public:
    // A module's function.
    FunctionInstance(std::uint32_t type_id, Instance* instance, std::uint32_t index)
        : Object(Kind::Function)
        , m_type_id(type_id)
        , m_instance(instance)
        , m_index(index)
    {
    }
    // A host function: `data` is whatever cell the host needs (a JS
    // function), traced.
    FunctionInstance(std::uint32_t type_id, HostCall host_call, js::Cell* data)
        : Object(Kind::Function)
        , m_type_id(type_id)
        , m_host(host_call)
        , m_host_data(data)
    {
    }
    std::uint32_t type_id() const { return m_type_id; }
    Instance* instance() const { return m_instance; }
    std::uint32_t index() const { return m_index; }
    bool is_host() const { return m_host != nullptr; }
    HostCall host() const { return m_host; }
    js::Cell* host_data() const { return m_host_data; }
    // Code of a module's function (null for a host one).
    Code const* code() const;

    void trace(js::Tracer&) override;

private:
    std::uint32_t m_type_id;
    Instance* m_instance = nullptr;
    std::uint32_t m_index = 0;
    HostCall m_host = nullptr;
    js::Cell* m_host_data = nullptr;
};

class TableInstance final : public Object {
public:
    TableInstance(TableType type, Ref init);
    TableType const& type() const { return m_type; }
    std::uint64_t size() const { return m_elements.size(); }
    Ref get(std::uint64_t i) const { return m_elements[i]; }
    void set(std::uint64_t i, Ref r) { m_elements[i] = r; }
    Ref* data() { return m_elements.data(); }
    // §4.5.3.8: −1 (all ones) when it cannot grow, else the old size.
    std::uint64_t grow(std::uint64_t delta, Ref init);
    void trace(js::Tracer&) override;
    std::size_t size_in_bytes() const override { return sizeof(*this) + m_elements.capacity() * sizeof(Ref); }

private:
    TableType m_type;
    std::vector<Ref> m_elements;
};

class MemoryInstance final : public Object {
public:
    // Reserves the most the memory may grow to and commits `type.min`
    // pages; null data() when the system refuses.
    // A shared memory's bytes are a js::SharedBlock, which other agents'
    // memories (posted to workers) and SharedArrayBuffers hold too.
    explicit MemoryInstance(MemoryType type);
    MemoryInstance(MemoryType type, std::shared_ptr<js::SharedBlock> block);
    ~MemoryInstance() override;
    MemoryType const& type() const { return m_type; }
    std::uint8_t* data() const { return m_base; }
    // Another agent may grow a shared memory: its length is the block's.
    std::uint64_t byte_length() const { return m_shared ? m_shared->length() : m_bytes; }
    std::shared_ptr<js::SharedBlock> const& shared_block() const { return m_shared; }
    std::uint64_t page_bytes() const { return std::uint64_t { 1 } << m_type.limits.page_size_log2; }
    std::uint64_t pages() const { return byte_length() >> m_type.limits.page_size_log2; }
    bool ok() const { return m_base != nullptr || m_type.limits.min == 0; }
    // §4.5.3.9: the old size in pages, or −1 (all ones) when it cannot grow.
    std::uint64_t grow(std::uint64_t delta);
    // The JS API's view of it: an ArrayBuffer the API makes and detaches on growth.
    js::Cell* buffer_object() const { return m_buffer_object; }
    void set_buffer_object(js::Cell* c) { m_buffer_object = c; }
    void trace(js::Tracer&) override;
    std::size_t size_in_bytes() const override { return sizeof(*this) + (m_shared ? 0 : m_bytes); }

private:
    MemoryType m_type;
    std::shared_ptr<js::SharedBlock> m_shared;
    std::uint8_t* m_base = nullptr;
    std::uint64_t m_bytes = 0;
    std::uint64_t m_reserved = 0;
    std::uint64_t m_committed = 0;
    js::Cell* m_buffer_object = nullptr;
};

class GlobalInstance final : public Object {
public:
    GlobalInstance(GlobalType type)
        : Object(Kind::Global)
        , m_type(type)
    {
    }
    GlobalType const& type() const { return m_type; }
    std::uint64_t* value() { return m_value; } // two slots for a v128
    void trace(js::Tracer&) override;

private:
    GlobalType m_type;
    std::uint64_t m_value[2] = { 0, 0 };
};

class TagInstance final : public Object {
public:
    explicit TagInstance(std::uint32_t type_id)
        : Object(Kind::Tag)
        , m_type_id(type_id)
    {
    }
    std::uint32_t type_id() const { return m_type_id; }
    void trace(js::Tracer& t) override { t.visit(js_wrapper); }

private:
    std::uint32_t m_type_id;
};

class ExceptionInstance final : public Object {
public:
    ExceptionInstance(TagInstance* tag, std::vector<std::uint64_t> payload)
        : Object(Kind::Exception)
        , m_tag(tag)
        , m_payload(std::move(payload))
    {
    }
    TagInstance* tag() const { return m_tag; }
    std::vector<std::uint64_t> const& payload() const { return m_payload; }
    // A JavaScript exception crossing into wasm carries the thrown value.
    js::Value js_value = js::Value::empty();
    void trace(js::Tracer&) override;

private:
    TagInstance* m_tag;
    std::vector<std::uint64_t> m_payload;
};

// A host value in an externref or anyref (a JS value that is not a wasm
// cell): what externref of a number or a string is.
class ExternInstance final : public Object {
public:
    explicit ExternInstance(js::Value value)
        : Object(Kind::Extern)
        , m_value(value)
    {
    }
    js::Value value() const { return m_value; }
    void trace(js::Tracer& t) override
    {
        t.visit(m_value);
        t.visit(js_wrapper);
    }

private:
    js::Value m_value;
};

class StructInstance final : public Object {
public:
    StructInstance(std::uint32_t type_id, std::size_t bytes)
        : Object(Kind::Struct)
        , m_type_id(type_id)
        , m_fields(bytes, 0)
    {
    }
    std::uint32_t type_id() const { return m_type_id; }
    std::uint8_t* fields() { return m_fields.data(); }
    void trace(js::Tracer&) override;
    std::size_t size_in_bytes() const override { return sizeof(*this) + m_fields.capacity(); }

private:
    std::uint32_t m_type_id;
    std::vector<std::uint8_t> m_fields;
};

class ArrayInstance final : public Object {
public:
    ArrayInstance(std::uint32_t type_id, std::uint32_t length, std::uint32_t element_bytes)
        : Object(Kind::Array)
        , m_type_id(type_id)
        , m_length(length)
        , m_element_bytes(element_bytes)
        , m_data(std::size_t { length } * element_bytes, 0)
    {
    }
    std::uint32_t type_id() const { return m_type_id; }
    std::uint32_t length() const { return m_length; }
    std::uint32_t element_bytes() const { return m_element_bytes; }
    std::uint8_t* data() { return m_data.data(); }
    void trace(js::Tracer&) override;
    std::size_t size_in_bytes() const override { return sizeof(*this) + m_data.capacity(); }

private:
    std::uint32_t m_type_id;
    std::uint32_t m_length;
    std::uint32_t m_element_bytes;
    std::vector<std::uint8_t> m_data;
};

struct Code;

// A wasm computation suspended by JS Promise Integration (the JS API's
// WebAssembly.Suspending / promising): the frames of a promising
// activation and the stack slots they used, taken off the machine when an
// import asked to wait for a promise, put back (anywhere on the stack: a
// frame's start is kept as an offset) when it settles.
class Continuation final : public Object {
public:
    Continuation()
        : Object(Kind::Continuation)
    {
    }
    struct SavedFrame {
        Code const* code = nullptr;
        Instance* instance = nullptr;
        std::uint32_t fp = 0; // slots from the activation's start
        std::uint32_t pc = 0;
    };
    std::vector<SavedFrame> frames;
    std::vector<std::uint64_t> stack;
    std::uint32_t args = 0;              // where the suspending call's arguments began
    FunctionInstance* callee = nullptr;  // the import that suspended: its results are awaited
    js::Cell* awaited = nullptr;         // the promise
    bool resumed = false;
    void trace(js::Tracer&) override;
    std::size_t size_in_bytes() const override { return sizeof(*this) + stack.capacity() * 8 + frames.capacity() * sizeof(SavedFrame); }
};

class Instance final : public Object {
public:
    explicit Instance(std::shared_ptr<Module const> module)
        : Object(Kind::Instance)
        , m_module(std::move(module))
    {
    }
    Module const& module() const { return *m_module; }
    std::shared_ptr<Module const> const& module_ptr() const { return m_module; }

    std::vector<FunctionInstance*> functions;
    std::vector<TableInstance*> tables;
    std::vector<MemoryInstance*> memories;
    std::vector<GlobalInstance*> globals;
    // Each global's value, in the order of `globals`: what compiled code reads.
    std::vector<std::uint64_t*> global_values;
    std::vector<TagInstance*> tags;
    // Element segments as instantiated (§4.5.4): their references, empty once dropped.
    std::vector<std::vector<Ref>> elements;
    std::vector<bool> data_dropped;
    // The exports object the JS API made, cached.
    js::Cell* exports_object = nullptr;

    void trace(js::Tracer&) override;

private:
    std::shared_ptr<Module const> m_module;
};

// An import's value, as instantiation is handed it (§4.5.4 externval).
struct ExternValue {
    ExternKind kind = ExternKind::Func;
    Object* object = nullptr;
};

} // namespace sashfold::wasm
