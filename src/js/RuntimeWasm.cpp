// The WebAssembly JavaScript Interface (webassembly.github.io/spec/js-api):
// the WebAssembly namespace, its interfaces Module, Instance, Memory,
// Table, Global, Tag and Exception, the three error constructors,
// Exported Functions, and the conversions between JS values and wasm
// values (ToJSValue, ToWebAssemblyValue) with the GC proposal's rules for
// anyref and i31. The engine itself is src/wasm/.

#include "js/Runtime.h"

#include "js/BigInteger.h"
#include "wasm/Instantiate.h"
#include "wasm/Machine.h"

#include <cmath>
#include <cstring>

namespace sashfold::js {

namespace {

using Args = std::span<Value const>;

enum WasmKind : std::size_t {
    ModuleKind,
    InstanceKind,
    MemoryKind,
    TableKind,
    GlobalKind,
    TagKind,
    ExceptionKind,
    CompileErrorKind,
    LinkErrorKind,
    RuntimeErrorKind,
    SuspendErrorKind,
    SuspendingKind,
};

constexpr std::uint8_t idl_method = Writable | Enumerable | Configurable;

// --- The objects -----------------------------------------------------------

class WasmModuleObject final : public Object {
public:
    WasmModuleObject(Object* prototype, std::shared_ptr<wasm::Module const> compiled)
        : Object(prototype, Class::Host)
        , module(std::move(compiled))
    {
    }
    std::shared_ptr<wasm::Module const> module;
};

class WasmInstanceObject final : public Object {
public:
    WasmInstanceObject(Object* prototype, wasm::Instance* inner, Object* exports_object)
        : Object(prototype, Class::Host)
        , instance(inner)
        , exports(exports_object)
    {
    }
    void trace(Tracer& t) override
    {
        Object::trace(t);
        t.visit(instance);
        t.visit(exports);
    }
    wasm::Instance* instance;
    Object* exports;
};

// Memory, Table, Global, Tag and Exception: a JS object over one wasm object.
class WasmWrapper final : public Object {
public:
    WasmWrapper(Object* prototype, WasmKind which, wasm::Object* inner)
        : Object(prototype, Class::Host)
        , kind(which)
        , object(inner)
    {
    }
    void trace(Tracer& t) override
    {
        Object::trace(t);
        t.visit(object);
    }
    WasmKind kind;
    wasm::Object* object;
};

// A wasm struct or array seen from JS (the GC proposal's JS API,
// "Exported GC objects"): opaque — no properties, a null prototype that
// cannot change, not extensible — and every attempt to change it, an
// assignment in sloppy code included, a TypeError. It is routed as a proxy
// is, so that its internal methods may throw; the proxy's target and
// handler are an empty object no trap ever reads.
class WasmGCObject final : public ProxyObject {
public:
    WasmGCObject(Object& empty, wasm::Object* inner)
        : ProxyObject(&empty, &empty)
        , object(inner)
    {
    }
    std::optional<Object*> get_prototype_of(Interpreter&) override { return static_cast<Object*>(nullptr); }
    std::optional<bool> set_prototype_of(Interpreter& in, Object* prototype) override
    {
        if (prototype == nullptr)
            return true;
        return refuse(in);
    }
    std::optional<bool> is_extensible(Interpreter&) override { return false; }
    std::optional<bool> prevent_extensions(Interpreter& in) override { return refuse(in); }
    std::optional<std::optional<PropertyDescriptor>> get_own_property(Interpreter&, PropertyKey const&) override
    {
        return std::optional<PropertyDescriptor> {};
    }
    std::optional<bool> define_own_property(Interpreter& in, PropertyKey const&, PropertyDescriptor const&) override { return refuse(in); }
    std::optional<bool> has_property(Interpreter&, PropertyKey const&) override { return false; }
    std::optional<bool> delete_property(Interpreter& in, PropertyKey const&) override { return refuse(in); }
    std::optional<std::vector<PropertyKey>> own_keys(Interpreter&) override { return std::vector<PropertyKey> {}; }
    std::optional<Value> get(Interpreter&, PropertyKey const&, Value const&) override { return Value::undefined(); }
    std::optional<bool> set(Interpreter& in, PropertyKey const&, Value const&, Value const&) override { return refuse(in); }
    void trace(Tracer& t) override
    {
        ProxyObject::trace(t);
        t.visit(object);
    }
    wasm::Object* object;

private:
    static std::optional<bool> refuse(Interpreter& in)
    {
        in.throw_type_error("a WebAssembly struct or array cannot be changed from JavaScript");
        return std::nullopt;
    }
};

// An Exported Function (§ "Exported Functions"): a built-in function whose
// [[FunctionAddress]] is a wasm function.
class WasmExportedFunction final : public Function {
public:
    WasmExportedFunction(Object* prototype, wasm::FunctionInstance* inner)
        : Function(prototype)
        , function(inner)
    {
    }
    std::optional<Value> call(Interpreter&, Value const& this_value, Args arguments) override;
    void trace(Tracer& t) override
    {
        Function::trace(t);
        t.visit(function);
    }
    wasm::FunctionInstance* function;
};

// WebAssembly.Suspending: a JS function that, imported, suspends the
// promising wasm computation calling it until its result settles.
class WasmSuspendingObject final : public Object {
public:
    WasmSuspendingObject(Object* prototype, Value target_function)
        : Object(prototype, Class::Host)
        , target(target_function)
    {
    }
    void trace(Tracer& t) override
    {
        Object::trace(t);
        t.visit(target);
    }
    Value target;
};

// A suspended computation held by the JS objects that will resume it.
class WasmContinuationHolder final : public Object {
public:
    explicit WasmContinuationHolder(wasm::Continuation* k)
        : Object(nullptr, Class::Host)
        , continuation(k)
    {
    }
    void trace(Tracer& t) override
    {
        Object::trace(t);
        t.visit(continuation);
    }
    wasm::Continuation* continuation;
};

WasmWrapper* as_wrapper(Value const& v, WasmKind kind)
{
    if (!v.is_object())
        return nullptr;
    auto* w = dynamic_cast<WasmWrapper*>(v.as_object());
    return w != nullptr && w->kind == kind ? w : nullptr;
}

WasmModuleObject* as_module(Value const& v) { return v.is_object() ? dynamic_cast<WasmModuleObject*>(v.as_object()) : nullptr; }

Object* prototype_of(Interpreter& in, WasmKind kind) { return in.intrinsics().wasm_prototypes[kind]; }

// --- Errors ----------------------------------------------------------------

Object* make_wasm_error(Interpreter& in, WasmKind kind, std::string_view message)
{
    Heap::NoCollect const guard(in.heap());
    auto* error = in.heap().allocate<ErrorObject>(prototype_of(in, kind));
    error->put(PropertyKey::atom(in.atoms().message), Value::string(in.heap().string(message)), builtin_attributes);
    return error;
}

std::nullopt_t throw_wasm_error(Interpreter& in, WasmKind kind, std::string_view message)
{
    return in.throw_value(Value::object(make_wasm_error(in, kind, message)));
}

// --- Conversions -----------------------------------------------------------

wasm::Machine& machine_of(Interpreter& in)
{
    wasm::Machine& m = in.wasm_machine();
    return m;
}

wasm::TagInstance* js_tag(Interpreter& in)
{
    wasm::Machine& m = machine_of(in);
    if (m.js_tag == nullptr) {
        std::uint32_t const type = wasm::function_type({ wasm::ValType::ref(wasm::AbsHeap::Extern, true) }, {});
        m.js_tag = in.heap().allocate<wasm::TagInstance>(type);
    }
    return m.js_tag;
}

// [EnforceRange] unsigned long / unsigned long long as WebIDL converts them.
std::optional<double> enforce_range(Interpreter& in, Value const& v, double most, std::string_view what)
{
    std::optional<double> const n = in.to_number(v);
    if (!n)
        return std::nullopt;
    if (std::isnan(*n) || std::isinf(*n)) {
        in.throw_type_error(std::string(what) + " must be a finite number");
        return std::nullopt;
    }
    double const t = std::trunc(*n);
    if (t < 0 || t > most) {
        in.throw_type_error(std::string(what) + " is out of range");
        return std::nullopt;
    }
    return t;
}

// The address type's value of a descriptor or an argument: a Number for
// i32, a BigInt (ToBigInt, then [EnforceRange] unsigned long long) for i64.
std::optional<std::uint64_t> address_value(Interpreter& in, Value const& v, bool is64, std::string_view what)
{
    if (!is64) {
        std::optional<double> const d = enforce_range(in, v, 4294967295.0, what);
        if (!d)
            return std::nullopt;
        return static_cast<std::uint64_t>(*d);
    }
    std::optional<BigInt*> const b = in.to_bigint(v);
    if (!b)
        return std::nullopt;
    BigInteger const& value = (*b)->value();
    if (value.is_negative() || value != BigInteger::as_uint_n(64, value)) {
        in.throw_type_error(std::string(what) + " is out of range");
        return std::nullopt;
    }
    return value.to_uint64_wrapping();
}

Value address_result(Interpreter& in, std::uint64_t v, bool is64)
{
    if (is64)
        return Value::bigint(in.heap().bigint(BigInteger::from_uint64(v)));
    return Value::number(static_cast<double>(v));
}

Value wrap_function(Interpreter& in, wasm::FunctionInstance* f)
{
    if (f->js_wrapper != nullptr)
        return Value::object(static_cast<Object*>(f->js_wrapper));
    Heap::NoCollect const guard(in.heap());
    auto* fn = in.heap().allocate<WasmExportedFunction>(in.intrinsics().function_prototype, f);
    fn->set_realm(in.current_realm());
    // name: the function's index in decimal; length: its parameter count.
    std::uint32_t const index = f->is_host() ? 0 : f->index();
    std::size_t const params = wasm::TypeRegistry::the().get(f->type_id()).params.size();
    fn->put(PropertyKey::atom(in.atoms().length), Value::number(static_cast<double>(params)), Configurable);
    fn->put(PropertyKey::atom(in.atoms().name), Value::string(in.heap().string(std::to_string(index))), Configurable);
    f->js_wrapper = fn;
    return Value::object(fn);
}

Value wrap_gc(Interpreter& in, wasm::Object* o)
{
    if (o->js_wrapper == nullptr) {
        Heap::NoCollect const guard(in.heap());
        Object* empty = in.heap().allocate<Object>(nullptr);
        empty->prevent_extensions();
        // GCC guesses `empty` may be a ProxyObject when the proxy's
        // constructor asks it is_callable() (speculative devirtualization)
        // and warns of a read past its end; it is a plain Object.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Warray-bounds"
        o->js_wrapper = in.heap().allocate<WasmGCObject>(*empty, o);
#pragma GCC diagnostic pop
    }
    return Value::object(static_cast<Object*>(o->js_wrapper));
}

Value wrap_object(Interpreter& in, WasmKind kind, wasm::Object* o)
{
    if (o->js_wrapper == nullptr)
        o->js_wrapper = in.heap().allocate<WasmWrapper>(prototype_of(in, kind), kind, o);
    return Value::object(static_cast<Object*>(o->js_wrapper));
}

bool has_v128_or_exn(wasm::ValType t)
{
    return t.kind == wasm::ValKind::V128 || (t.is_ref() && wasm::heap_top(t.heap) == wasm::AbsHeap::Exn);
}

// ToJSValue: never runs script; may allocate (a BigInt, a wrapper).
std::optional<Value> to_js(Interpreter& in, std::uint64_t const* slots, wasm::ValType type)
{
    switch (type.kind) {
    case wasm::ValKind::I32:
        return Value::number(static_cast<double>(static_cast<std::int32_t>(static_cast<std::uint32_t>(slots[0]))));
    case wasm::ValKind::I64:
        return Value::bigint(in.heap().bigint(BigInteger::from_int64(static_cast<std::int64_t>(slots[0]))));
    case wasm::ValKind::F32:
        return Value::number(static_cast<double>(std::bit_cast<float>(static_cast<std::uint32_t>(slots[0]))));
    case wasm::ValKind::F64:
        return Value::number(std::bit_cast<double>(slots[0]));
    case wasm::ValKind::Ref: {
        wasm::Ref const r = slots[0];
        if (r == 0)
            return Value::null();
        if (wasm::ref_is_i31(r)) {
            std::uint32_t const v = static_cast<std::uint32_t>(r >> 1) & 0x7FFFFFFFu;
            return Value::number(static_cast<double>(static_cast<std::int32_t>(v << 1) >> 1));
        }
        wasm::Object* o = wasm::ref_object(r);
        switch (o->wasm_kind()) {
        case wasm::Kind::Function:
            return wrap_function(in, static_cast<wasm::FunctionInstance*>(o));
        case wasm::Kind::Struct:
        case wasm::Kind::Array:
            return wrap_gc(in, o);
        case wasm::Kind::Extern:
            return static_cast<wasm::ExternInstance*>(o)->value();
        default:
            return in.throw_type_error("a WebAssembly exception reference cannot be passed to JavaScript");
        }
    }
    default:
        return in.throw_type_error("a v128 value cannot be passed to JavaScript");
    }
}

// The script-free half of ToWebAssemblyValue for references: null, i31,
// wasm objects, exported functions, host values (boxed). Checks the
// value against the type. Allocates only a box.
std::optional<wasm::Ref> to_wasm_ref(Interpreter& in, Value const& v, wasm::ValType type)
{
    using wasm::AbsHeap;
    if (v.is_null()) {
        if (!type.nullable)
            return in.throw_type_error("null is not allowed for a non-nullable reference"), std::optional<wasm::Ref> {};
        return wasm::Ref { 0 };
    }
    AbsHeap const top = wasm::heap_top(type.heap);
    if (top == AbsHeap::Exn) {
        in.throw_type_error("an exception reference cannot come from JavaScript");
        return std::nullopt;
    }
    if (top == AbsHeap::Func) {
        auto* fn = v.is_object() ? dynamic_cast<WasmExportedFunction*>(v.as_object()) : nullptr;
        if (fn == nullptr) {
            in.throw_type_error("the value is not an exported WebAssembly function");
            return std::nullopt;
        }
        if (type.heap.is_index && !wasm::TypeRegistry::the().is_subtype(fn->function->type_id(), type.heap.id)) {
            in.throw_type_error("the function's type does not match");
            return std::nullopt;
        }
        if (!type.heap.is_index && type.heap.abs == AbsHeap::NoFunc) {
            in.throw_type_error("only null is a nofunc reference");
            return std::nullopt;
        }
        return wasm::ref_of(fn->function);
    }
    // The any hierarchy, and extern (externalize of the same).
    wasm::Ref r = 0;
    if (v.is_number()) {
        double const d = v.as_number();
        if (d == std::trunc(d) && d >= -1073741824.0 && d <= 1073741823.0)
            r = wasm::i31_ref(static_cast<std::uint32_t>(static_cast<std::int32_t>(d)));
    }
    if (r == 0 && v.is_object()) {
        if (auto* gc = dynamic_cast<WasmGCObject*>(v.as_object()))
            r = wasm::ref_of(gc->object);
    }
    if (r == 0)
        r = wasm::ref_of(in.heap().allocate<wasm::ExternInstance>(v));
    if (top == AbsHeap::Extern) {
        if (!type.heap.is_index && type.heap.abs == AbsHeap::NoExtern) {
            in.throw_type_error("only null is a noextern reference");
            return std::nullopt;
        }
        return r;
    }
    // Check the value against an any-hierarchy type.
    bool ok = false;
    if (!type.heap.is_index && type.heap.abs == AbsHeap::Any) {
        ok = true;
    } else if (wasm::ref_is_i31(r)) {
        ok = !type.heap.is_index && (type.heap.abs == AbsHeap::I31 || type.heap.abs == AbsHeap::Eq);
    } else {
        wasm::Object* o = wasm::ref_object(r);
        if (o->wasm_kind() == wasm::Kind::Struct || o->wasm_kind() == wasm::Kind::Array) {
            bool const is_struct = o->wasm_kind() == wasm::Kind::Struct;
            if (type.heap.is_index) {
                std::uint32_t const id = is_struct ? static_cast<wasm::StructInstance*>(o)->type_id() : static_cast<wasm::ArrayInstance*>(o)->type_id();
                ok = wasm::TypeRegistry::the().is_subtype(id, type.heap.id);
            } else {
                ok = type.heap.abs == AbsHeap::Eq || type.heap.abs == (is_struct ? AbsHeap::Struct : AbsHeap::Array);
            }
        }
    }
    if (!ok) {
        in.throw_type_error("the value does not match the reference type " + wasm::to_string(type));
        return std::nullopt;
    }
    return r;
}

// ToWebAssemblyValue: numbers convert (and may run script), references as above.
bool to_wasm(Interpreter& in, Value const& v, wasm::ValType type, std::uint64_t* out)
{
    switch (type.kind) {
    case wasm::ValKind::I32: {
        std::optional<std::int32_t> const i = in.to_int32(v);
        if (!i)
            return false;
        out[0] = static_cast<std::uint32_t>(*i);
        return true;
    }
    case wasm::ValKind::I64: {
        std::optional<BigInt*> const b = in.to_bigint(v);
        if (!b)
            return false;
        out[0] = (*b)->value().to_uint64_wrapping();
        return true;
    }
    case wasm::ValKind::F32: {
        std::optional<double> const d = in.to_number(v);
        if (!d)
            return false;
        out[0] = std::bit_cast<std::uint32_t>(static_cast<float>(*d));
        return true;
    }
    case wasm::ValKind::F64: {
        std::optional<double> const d = in.to_number(v);
        if (!d)
            return false;
        out[0] = std::bit_cast<std::uint64_t>(*d);
        return true;
    }
    case wasm::ValKind::Ref: {
        std::optional<wasm::Ref> const r = to_wasm_ref(in, v, type);
        if (!r)
            return false;
        out[0] = *r;
        return true;
    }
    default:
        in.throw_type_error("a v128 value cannot come from JavaScript");
        return false;
    }
}

// DefaultValue: what a table, a global or an exception slot holds when
// nothing is given — 0, null, or undefined for an externref.
bool default_value(Interpreter& in, wasm::ValType type, std::uint64_t* out)
{
    out[0] = 0;
    out[1] = 0;
    if (type.is_ref() && wasm::heap_top(type.heap) == wasm::AbsHeap::Extern && !(!type.heap.is_index && type.heap.abs == wasm::AbsHeap::NoExtern))
        return to_wasm(in, Value::undefined(), type, out);
    return true;
}

// A value type from its JS API name.
std::optional<wasm::ValType> value_type(std::string_view name)
{
    using wasm::AbsHeap;
    using wasm::ValType;
    if (name == "i32")
        return ValType::i32();
    if (name == "i64")
        return ValType::i64();
    if (name == "f32")
        return ValType::f32();
    if (name == "f64")
        return ValType::f64();
    if (name == "v128")
        return ValType::v128();
    if (name == "externref")
        return ValType::ref(AbsHeap::Extern, true);
    if (name == "anyfunc" || name == "funcref")
        return ValType::ref(AbsHeap::Func, true);
    if (name == "anyref")
        return ValType::ref(AbsHeap::Any, true);
    if (name == "eqref")
        return ValType::ref(AbsHeap::Eq, true);
    if (name == "i31ref")
        return ValType::ref(AbsHeap::I31, true);
    if (name == "structref")
        return ValType::ref(AbsHeap::Struct, true);
    if (name == "arrayref")
        return ValType::ref(AbsHeap::Array, true);
    if (name == "nullref")
        return ValType::ref(AbsHeap::None, true);
    if (name == "nullexternref")
        return ValType::ref(AbsHeap::NoExtern, true);
    if (name == "nullfuncref")
        return ValType::ref(AbsHeap::NoFunc, true);
    if (name == "exnref")
        return ValType::ref(AbsHeap::Exn, true);
    return std::nullopt;
}

std::optional<std::string> string_of(Interpreter& in, Value const& v)
{
    std::optional<JsString*> const s = in.to_string(v);
    if (!s)
        return std::nullopt;
    return (*s)->to_utf8();
}

// A dictionary member: undefined when absent.
std::optional<Value> member(Interpreter& in, Value const& dict, std::string_view name)
{
    if (dict.is_undefined() || dict.is_null())
        return Value::undefined();
    if (!dict.is_object()) {
        in.throw_type_error("the descriptor must be an object");
        return std::nullopt;
    }
    return in.get(dict, name);
}

// A BufferSource's bytes, copied (the API copies them before it compiles).
std::optional<std::vector<std::uint8_t>> buffer_source(Interpreter& in, Value const& v)
{
    if (v.is_object()) {
        Object* o = v.as_object();
        ArrayBufferObject const* backing = o->class_id() == Object::Class::ArrayBuffer ? static_cast<ArrayBufferObject*>(o)
            : o->class_id() == Object::Class::TypedArray                              ? static_cast<TypedArrayObject*>(o)->buffer()
            : o->class_id() == Object::Class::DataView                                ? static_cast<DataViewObject*>(o)->buffer()
                                                                                      : nullptr;
        if (backing != nullptr && backing->is_shared()) {
            in.throw_type_error("the argument must not be over a SharedArrayBuffer");
            return std::nullopt;
        }
        if (o->class_id() == Object::Class::ArrayBuffer) {
            auto* b = static_cast<ArrayBufferObject*>(o);
            return std::vector<std::uint8_t>(b->data(), b->data() + b->byte_length());
        }
        if (o->class_id() == Object::Class::TypedArray) {
            auto* t = static_cast<TypedArrayObject*>(o);
            ArrayBufferObject* b = t->buffer();
            std::size_t const n = t->byte_length();
            if (n == 0)
                return std::vector<std::uint8_t>();
            return std::vector<std::uint8_t>(b->data() + t->byte_offset(), b->data() + t->byte_offset() + n);
        }
        if (o->class_id() == Object::Class::DataView) {
            auto* d = static_cast<DataViewObject*>(o);
            ArrayBufferObject* b = d->buffer();
            std::size_t const n = d->view_byte_length();
            if (n == 0)
                return std::vector<std::uint8_t>();
            return std::vector<std::uint8_t>(b->data() + d->byte_offset(), b->data() + d->byte_offset() + n);
        }
    }
    in.throw_type_error("the argument must be an ArrayBuffer or an ArrayBuffer view");
    return std::nullopt;
}

// --- JS string builtins ------------------------------------------------------
// The JS API's "wasm:js-string" builtins (webassembly.github.io/js-string-builtins):
// functions a module imports by name, given by the host rather than the
// import object, over JS strings held as externref.

struct CompileOptions {
    bool js_string = false;
    bool duplicate = false; // a builtin set named twice: a CompileError
    std::optional<std::string> string_constants;
};

// WebAssemblyCompileOptions from a dictionary (undefined or null: none).
std::optional<CompileOptions> compile_options(Interpreter& in, Value const& v)
{
    CompileOptions out;
    std::optional<Value> builtins = member(in, v, "builtins");
    if (!builtins)
        return std::nullopt;
    if (!builtins->is_undefined()) {
        if (!builtins->is_object()) {
            in.throw_type_error("WebAssembly: the compile option \"builtins\" must be a sequence");
            return std::nullopt;
        }
        std::optional<std::vector<Value>> list = in.iterable_to_list(*builtins);
        if (!list)
            return std::nullopt;
        std::vector<std::string> seen;
        for (Value const& item : *list) {
            std::optional<std::string> name = string_of(in, item);
            if (!name)
                return std::nullopt;
            if (std::find(seen.begin(), seen.end(), *name) != seen.end())
                out.duplicate = true;
            if (*name == "js-string")
                out.js_string = true;
            seen.push_back(*name);
        }
    }
    std::optional<Value> constants = member(in, v, "importedStringConstants");
    if (!constants)
        return std::nullopt;
    if (!constants->is_undefined() && !constants->is_null()) {
        std::optional<std::string> name = string_of(in, *constants);
        if (!name)
            return std::nullopt;
        out.string_constants = std::move(*name);
    }
    return out;
}

Interpreter& interpreter_of(wasm::Machine& m) { return *static_cast<Interpreter*>(m.embedder); }

// The string an externref holds, or null (null, not a string, or not a host value).
JsString* string_in(wasm::Ref r)
{
    if (r == 0 || wasm::ref_is_i31(r))
        return nullptr;
    wasm::Object* o = wasm::ref_object(r);
    if (o->wasm_kind() != wasm::Kind::Extern)
        return nullptr;
    Value const v = static_cast<wasm::ExternInstance*>(o)->value();
    return v.is_string() ? v.as_string() : nullptr;
}

bool builtin_trap(wasm::Machine& m, wasm::Trap trap)
{
    m.set_trap(trap);
    return false;
}

// Puts a string in slot 0 as an externref (allocates: `s` is rooted here).
bool return_string(wasm::Machine& m, std::uint64_t* slots, JsString* s)
{
    Interpreter& in = interpreter_of(m);
    Interpreter::Roots const roots(in);
    in.root(Value::string(s));
    slots[0] = wasm::ref_of(in.heap().allocate<wasm::ExternInstance>(Value::string(s)));
    return true;
}

// An (array (mut i16)) argument's code units, or null for a null reference.
wasm::ArrayInstance* char_array(wasm::Ref r) { return r == 0 ? nullptr : static_cast<wasm::ArrayInstance*>(wasm::ref_object(r)); }

struct StringBuiltin {
    std::string_view name;
    wasm::HostCall call;
    std::uint32_t type_id;
};

std::span<StringBuiltin const> string_builtins()
{
    static std::vector<StringBuiltin> const table = [] {
        using wasm::ValType;
        wasm::TypeRegistry& types = wasm::TypeRegistry::the();
        wasm::TypeDef array16;
        array16.kind = wasm::CompositeKind::Array;
        array16.fields = { wasm::FieldType { ValType { wasm::ValKind::I16, false, {} }, true } };
        std::uint32_t const array_id = types.intern({ array16 });
        ValType const externref = ValType::ref(wasm::AbsHeap::Extern, true);
        ValType const string = ValType::ref(wasm::AbsHeap::Extern, false);
        ValType const array = ValType::ref(wasm::HeapType::defined(array_id), true);
        ValType const i32 = ValType::i32();
        auto func = [&](std::vector<ValType> params, std::vector<ValType> results) {
            wasm::TypeDef f;
            f.params = std::move(params);
            f.results = std::move(results);
            return types.intern({ f });
        };
        using M = wasm::Machine;
        using F = wasm::FunctionInstance;
        std::vector<StringBuiltin> b;
        b.push_back({ "cast", [](M& m, F&, std::uint64_t* s) {
                         return string_in(s[0]) != nullptr || builtin_trap(m, wasm::Trap::CastFailure);
                     },
            func({ externref }, { string }) });
        b.push_back({ "test", [](M&, F&, std::uint64_t* s) {
                         s[0] = string_in(s[0]) != nullptr ? 1 : 0;
                         return true;
                     },
            func({ externref }, { i32 }) });
        b.push_back({ "fromCharCodeArray", [](M& m, F&, std::uint64_t* s) {
                         wasm::ArrayInstance* a = char_array(s[0]);
                         if (a == nullptr)
                             return builtin_trap(m, wasm::Trap::NullArray);
                         std::uint32_t const start = static_cast<std::uint32_t>(s[1]);
                         std::uint32_t const end = static_cast<std::uint32_t>(s[2]);
                         if (start > end || end > a->length())
                             return builtin_trap(m, wasm::Trap::ArrayOutOfBounds);
                         std::u16string units(end - start, u'\0');
                         if (!units.empty())
                             std::memcpy(units.data(), a->data() + std::size_t { start } * 2, units.size() * 2);
                         return return_string(m, s, interpreter_of(m).heap().string(std::move(units)));
                     },
            func({ array, i32, i32 }, { string }) });
        b.push_back({ "intoCharCodeArray", [](M& m, F&, std::uint64_t* s) {
                         JsString* str = string_in(s[0]);
                         if (str == nullptr)
                             return builtin_trap(m, wasm::Trap::CastFailure);
                         wasm::ArrayInstance* a = char_array(s[1]);
                         if (a == nullptr)
                             return builtin_trap(m, wasm::Trap::NullArray);
                         std::uint64_t const start = static_cast<std::uint32_t>(s[2]);
                         std::u16string_view const units = str->view();
                         if (start + units.size() > a->length())
                             return builtin_trap(m, wasm::Trap::ArrayOutOfBounds);
                         if (!units.empty())
                             std::memcpy(a->data() + start * 2, units.data(), units.size() * 2);
                         s[0] = static_cast<std::uint32_t>(units.size());
                         return true;
                     },
            func({ externref, array, i32 }, { i32 }) });
        b.push_back({ "fromCharCode", [](M& m, F&, std::uint64_t* s) {
                         return return_string(m, s, interpreter_of(m).heap().string(static_cast<char16_t>(s[0] & 0xFFFF)));
                     },
            func({ i32 }, { string }) });
        b.push_back({ "fromCodePoint", [](M& m, F&, std::uint64_t* s) {
                         std::uint32_t const cp = static_cast<std::uint32_t>(s[0]);
                         if (cp > 0x10FFFF)
                             return builtin_trap(m, wasm::Trap::InvalidConversion);
                         std::u16string units;
                         if (cp < 0x10000) {
                             units.push_back(static_cast<char16_t>(cp));
                         } else {
                             units.push_back(static_cast<char16_t>(0xD800 + ((cp - 0x10000) >> 10)));
                             units.push_back(static_cast<char16_t>(0xDC00 + ((cp - 0x10000) & 0x3FF)));
                         }
                         return return_string(m, s, interpreter_of(m).heap().string(std::move(units)));
                     },
            func({ i32 }, { string }) });
        b.push_back({ "charCodeAt", [](M& m, F&, std::uint64_t* s) {
                         JsString* str = string_in(s[0]);
                         if (str == nullptr)
                             return builtin_trap(m, wasm::Trap::CastFailure);
                         std::uint32_t const i = static_cast<std::uint32_t>(s[1]);
                         if (i >= str->length())
                             return builtin_trap(m, wasm::Trap::ArrayOutOfBounds);
                         s[0] = str->view()[i];
                         return true;
                     },
            func({ externref, i32 }, { i32 }) });
        b.push_back({ "codePointAt", [](M& m, F&, std::uint64_t* s) {
                         JsString* str = string_in(s[0]);
                         if (str == nullptr)
                             return builtin_trap(m, wasm::Trap::CastFailure);
                         std::uint32_t const i = static_cast<std::uint32_t>(s[1]);
                         std::u16string_view const v = str->view();
                         if (i >= v.size())
                             return builtin_trap(m, wasm::Trap::ArrayOutOfBounds);
                         std::uint32_t cp = v[i];
                         if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < v.size() && v[i + 1] >= 0xDC00 && v[i + 1] < 0xE000)
                             cp = 0x10000 + ((cp - 0xD800) << 10) + (v[i + 1] - 0xDC00u);
                         s[0] = cp;
                         return true;
                     },
            func({ externref, i32 }, { i32 }) });
        b.push_back({ "length", [](M& m, F&, std::uint64_t* s) {
                         JsString* str = string_in(s[0]);
                         if (str == nullptr)
                             return builtin_trap(m, wasm::Trap::CastFailure);
                         s[0] = static_cast<std::uint32_t>(str->length());
                         return true;
                     },
            func({ externref }, { i32 }) });
        b.push_back({ "concat", [](M& m, F&, std::uint64_t* s) {
                         JsString* a = string_in(s[0]);
                         JsString* c = string_in(s[1]);
                         if (a == nullptr || c == nullptr)
                             return builtin_trap(m, wasm::Trap::CastFailure);
                         Interpreter& in = interpreter_of(m);
                         if (a->length() + c->length() > in.heap().max_string_length())
                             return builtin_trap(m, wasm::Trap::OutOfMemory);
                         Interpreter::Roots const roots(in);
                         in.root(Value::string(a));
                         in.root(Value::string(c));
                         return return_string(m, s, in.heap().concat(a, c));
                     },
            func({ externref, externref }, { string }) });
        b.push_back({ "substring", [](M& m, F&, std::uint64_t* s) {
                         JsString* str = string_in(s[0]);
                         if (str == nullptr)
                             return builtin_trap(m, wasm::Trap::CastFailure);
                         std::size_t const length = str->length();
                         std::size_t const start = static_cast<std::uint32_t>(s[1]);
                         std::size_t const end = std::min<std::size_t>(static_cast<std::uint32_t>(s[2]), length);
                         Interpreter& in = interpreter_of(m);
                         if (start >= end)
                             return return_string(m, s, in.heap().string(std::u16string_view {}));
                         Interpreter::Roots const roots(in);
                         in.root(Value::string(str));
                         return return_string(m, s, in.heap().string(str->view().substr(start, end - start)));
                     },
            func({ externref, i32, i32 }, { string }) });
        b.push_back({ "equals", [](M& m, F&, std::uint64_t* s) {
                         JsString* a = string_in(s[0]);
                         JsString* c = string_in(s[1]);
                         if ((a == nullptr && s[0] != 0) || (c == nullptr && s[1] != 0))
                             return builtin_trap(m, wasm::Trap::CastFailure);
                         s[0] = (a == nullptr || c == nullptr) ? (a == c ? 1 : 0) : (a->equals(*c) ? 1 : 0);
                         return true;
                     },
            func({ externref, externref }, { i32 }) });
        b.push_back({ "compare", [](M& m, F&, std::uint64_t* s) {
                         JsString* a = string_in(s[0]);
                         JsString* c = string_in(s[1]);
                         if (a == nullptr || c == nullptr)
                             return builtin_trap(m, wasm::Trap::CastFailure);
                         int const order = a->view().compare(c->view());
                         s[0] = static_cast<std::uint32_t>(order < 0 ? -1 : order > 0 ? 1 : 0);
                         return true;
                     },
            func({ externref, externref }, { i32 }) });
        return b;
    }();
    return table;
}

StringBuiltin const* string_builtin(std::string_view name)
{
    for (StringBuiltin const& b : string_builtins()) {
        if (b.name == name)
            return &b;
    }
    return nullptr;
}

bool is_builtin_import(wasm::Module const& module, wasm::Import const& im)
{
    return (module.js_string_builtins && im.module == "wasm:js-string")
        || (module.imported_string_constants && im.module == *module.imported_string_constants);
}

// "validate builtins and imported string": the reason an import cannot be
// one, or nothing.
std::optional<std::string> check_builtin_imports(wasm::Module const& module, CompileOptions const& options)
{
    if (options.duplicate)
        return "a builtin set is named twice";
    for (wasm::Import const& im : module.imports) {
        if (options.js_string && im.module == "wasm:js-string") {
            StringBuiltin const* b = string_builtin(im.name);
            if (b == nullptr)
                return "\"wasm:js-string\" has no builtin \"" + im.name + "\"";
            if (im.kind != wasm::ExternKind::Func || im.type_id != b->type_id)
                return "import \"wasm:js-string\" \"" + im.name + "\" does not have the builtin's type";
        } else if (options.string_constants && im.module == *options.string_constants) {
            wasm::ValType const t = im.global.type;
            if (im.kind != wasm::ExternKind::Global || im.global.mutable_ || !t.is_ref() || t.heap.is_index || t.heap.abs != wasm::AbsHeap::Extern)
                return "imported string constant \"" + im.name + "\" must be an immutable externref global";
        }
    }
    return std::nullopt;
}

// --- Calls between JS and wasm ----------------------------------------------

// A wasm failure as the JS exception it becomes.
std::nullopt_t throw_from_machine(Interpreter& in, wasm::Machine& m, wasm::Machine::Outcome outcome)
{
    if (outcome == wasm::Machine::Outcome::Exception) {
        // The machine holds the exception until its wrapper does.
        wasm::ExceptionInstance* e = m.exception();
        if (e->tag() == m.js_tag && !e->js_value.is_empty()) {
            Value const thrown = e->js_value;
            m.clear_failure();
            return in.throw_value(thrown);
        }
        Value const wrapper = wrap_object(in, ExceptionKind, e);
        m.clear_failure();
        return in.throw_value(wrapper);
    }
    wasm::Trap const trap = m.trap();
    std::string const detail = m.trap_detail();
    m.clear_failure();
    if (trap == wasm::Trap::StackExhausted)
        return in.throw_range_error("Maximum call stack size exceeded");
    if (trap == wasm::Trap::Host && !detail.empty())
        return in.throw_type_error(detail);
    if (trap == wasm::Trap::SuspendError)
        return throw_wasm_error(in, SuspendErrorKind, wasm::trap_message(trap));
    return throw_wasm_error(in, RuntimeErrorKind, wasm::trap_message(trap));
}

// Calls a wasm function with JS arguments (ToWebAssemblyValue each);
// nothing when a conversion threw. `results` is sized for its results.
std::optional<wasm::Machine::Outcome> invoke(Interpreter& in, wasm::FunctionInstance& function, Args arguments, std::vector<std::uint64_t>& results,
    bool promising)
{
    wasm::TypeDef const& type = wasm::TypeRegistry::the().get(function.type_id());
    for (wasm::ValType const& t : type.params) {
        if (has_v128_or_exn(t))
            return in.throw_type_error("the function takes a type JavaScript cannot give"), std::nullopt;
    }
    for (wasm::ValType const& t : type.results) {
        if (has_v128_or_exn(t))
            return in.throw_type_error("the function returns a type JavaScript cannot take"), std::nullopt;
    }
    Interpreter::Roots const roots(in);
    for (Value const& a : arguments)
        in.root(a);
    std::vector<std::uint64_t> args(type.param_slots, 0);
    // Numbers first (their conversions may run script), then references
    // (which run none) under one no-collect scope, so a box made for one
    // argument is not lost while the next is made.
    std::size_t slot = 0;
    for (std::size_t i = 0; i < type.params.size(); ++i) {
        Value const a = i < arguments.size() ? arguments[i] : Value::undefined();
        if (!type.params[i].is_ref() && !to_wasm(in, a, type.params[i], &args[slot]))
            return std::nullopt;
        slot += type.params[i].slots();
    }
    wasm::Machine& m = machine_of(in);
    results.assign(std::max<std::size_t>(type.result_slots, 1), 0);
    {
        Heap::NoCollect const guard(in.heap());
        slot = 0;
        for (std::size_t i = 0; i < type.params.size(); ++i) {
            Value const a = i < arguments.size() ? arguments[i] : Value::undefined();
            if (type.params[i].is_ref() && !to_wasm(in, a, type.params[i], &args[slot]))
                return std::nullopt;
            slot += type.params[i].slots();
        }
    }
    // The boxes made above are reachable only from `args` until the call
    // copies them: a collection between here and there would lose them, so
    // the call is made before anything else allocates.
    m.can_block = in.can_block;
    return m.call(function, args, std::span(results).first(type.result_slots), promising);
}

// A function's results (in slots) as the JS value a call answers.
std::optional<Value> results_to_js(Interpreter& in, wasm::TypeDef const& type, std::vector<std::uint64_t> const& results)
{
    Heap::NoCollect const guard(in.heap());
    if (type.results.empty())
        return Value::undefined();
    std::vector<Value> values;
    std::size_t slot = 0;
    for (wasm::ValType const& t : type.results) {
        std::optional<Value> v = to_js(in, &results[slot], t);
        if (!v)
            return std::nullopt;
        values.push_back(*v);
        slot += t.slots();
    }
    if (values.size() == 1)
        return values[0];
    return Value::object(in.new_array(values));
}

std::optional<Value> WasmExportedFunction::call(Interpreter& in, Value const&, Args arguments)
{
    std::vector<std::uint64_t> results;
    std::optional<wasm::Machine::Outcome> outcome = invoke(in, *function, arguments, results, false);
    if (!outcome)
        return std::nullopt;
    if (*outcome != wasm::Machine::Outcome::Ok)
        return throw_from_machine(in, machine_of(in), *outcome);
    return results_to_js(in, wasm::TypeRegistry::the().get(function->type_id()), results);
}

// A JS exception crossing into wasm (the JS API 3.0): a WebAssembly.Exception
// unwraps to its wasm exception, anything else is carried under the JS tag.
void throw_into_wasm(Interpreter& in, wasm::Machine& m)
{
    Value const thrown = in.take_exception();
    if (auto* w = as_wrapper(thrown, ExceptionKind)) {
        m.set_exception(static_cast<wasm::ExceptionInstance*>(w->object));
        return;
    }
    Interpreter::Roots const roots(in);
    in.root(thrown);
    wasm::TagInstance* tag = js_tag(in);
    std::vector<std::uint64_t> payload(1, 0);
    payload[0] = wasm::ref_of(in.heap().allocate<wasm::ExternInstance>(thrown));
    Heap::NoCollect const guard(in.heap());
    auto* e = in.heap().allocate<wasm::ExceptionInstance>(tag, std::move(payload));
    e->js_value = thrown;
    m.set_exception(e);
}

// A JS value as a function's results, into `slots` (one result, or an
// iterable of them); false with the JS exception pending.
bool js_to_results(Interpreter& in, wasm::TypeDef const& type, Value const& result, std::uint64_t* slots)
{
    Interpreter::Roots const roots(in);
    in.root(result);
    if (type.results.empty())
        return true;
    std::vector<Value> values;
    if (type.results.size() == 1) {
        values.push_back(result);
    } else {
        std::optional<std::vector<Value>> list = in.iterable_to_list(result);
        if (!list)
            return false;
        if (list->size() != type.results.size()) {
            in.throw_type_error("the function returned the wrong number of values");
            return false;
        }
        values = std::move(*list);
        for (Value const& v : values)
            in.root(v);
    }
    // Numbers (may run script) into a side buffer, then references.
    std::vector<std::uint64_t> out(type.result_slots, 0);
    std::size_t slot = 0;
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (!type.results[i].is_ref() && !to_wasm(in, values[i], type.results[i], &out[slot]))
            return false;
        slot += type.results[i].slots();
    }
    Heap::NoCollect const guard(in.heap());
    slot = 0;
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (type.results[i].is_ref() && !to_wasm(in, values[i], type.results[i], &out[slot]))
            return false;
        slot += type.results[i].slots();
    }
    std::copy(out.begin(), out.end(), slots);
    return true;
}

// Calls `callee` with a host function's arguments (slots) as JS values;
// on failure the exception is the machine's already.
std::optional<Value> call_with_slots(Interpreter& in, wasm::Machine& m, wasm::TypeDef const& type, Value const& callee, std::uint64_t const* slots)
{
    Interpreter::Roots const roots(in);
    in.root(callee);
    std::vector<Value> args;
    std::size_t slot = 0;
    for (wasm::ValType const& t : type.params) {
        std::optional<Value> v = to_js(in, slots + slot, t);
        if (!v) {
            throw_into_wasm(in, m);
            return std::nullopt;
        }
        args.push_back(*v);
        in.root(args.back());
        slot += t.slots();
    }
    std::optional<Value> result = in.call(callee, Value::undefined(), args);
    if (!result)
        throw_into_wasm(in, m);
    return result;
}

// An import made of a WebAssembly.Suspending (JSPI): its function's result,
// through Promise.resolve, is the promise the promising activation calling
// it waits on.
bool call_suspending(wasm::Machine& m, wasm::FunctionInstance& f, std::uint64_t* slots)
{
    Interpreter& in = *static_cast<Interpreter*>(m.embedder);
    wasm::TypeDef const& type = wasm::TypeRegistry::the().get(f.type_id());
    auto* suspending = static_cast<WasmSuspendingObject*>(static_cast<Object*>(f.host_data()));
    Interpreter::Roots const roots(in);
    if (!m.can_suspend()) {
        // Thrown into wasm, where a JSTag handler may catch it.
        throw_wasm_error(in, SuspendErrorKind, "trying to suspend without WebAssembly.promising, or across a JavaScript frame");
        throw_into_wasm(in, m);
        return false;
    }
    std::optional<Value> result = call_with_slots(in, m, type, suspending->target, slots);
    if (!result)
        return false;
    in.root(*result);
    std::optional<Value> promise = promise_resolve(in, Value::object(in.intrinsics().promise_constructor), *result);
    if (!promise) {
        throw_into_wasm(in, m);
        return false;
    }
    m.request_suspend(promise->as_object());
    return true;
}

// A host function made of a JS callable (§ "create a host function").
bool call_js(wasm::Machine& m, wasm::FunctionInstance& f, std::uint64_t* slots)
{
    Interpreter& in = *static_cast<Interpreter*>(m.embedder);
    wasm::TypeDef const& type = wasm::TypeRegistry::the().get(f.type_id());
    Interpreter::Roots const roots(in);
    Value const callee = Value::object(static_cast<Object*>(f.host_data()));
    in.root(callee);
    std::vector<Value> args;
    std::size_t slot = 0;
    for (wasm::ValType const& t : type.params) {
        std::optional<Value> v = to_js(in, slots + slot, t);
        if (!v) {
            throw_into_wasm(in, m);
            return false;
        }
        args.push_back(*v);
        in.root(args.back());
        slot += t.slots();
    }
    std::optional<Value> result = in.call(callee, Value::undefined(), args);
    if (!result) {
        throw_into_wasm(in, m);
        return false;
    }
    in.root(*result);
    if (!js_to_results(in, type, *result, slots)) {
        throw_into_wasm(in, m);
        return false;
    }
    return true;
}

// --- Instantiation ---------------------------------------------------------

// "read the imports": the import object's values, as externvals.
std::optional<std::vector<wasm::ExternValue>> read_imports(Interpreter& in, wasm::Module const& module, Value const& import_object,
    std::vector<Value>& keep)
{
    std::vector<wasm::ExternValue> out;
    bool const reads = std::any_of(module.imports.begin(), module.imports.end(), [&](wasm::Import const& im) { return !is_builtin_import(module, im); });
    if (reads && !import_object.is_object()) {
        in.throw_type_error("the module has imports, but no import object was given");
        return std::nullopt;
    }
    for (wasm::Import const& im : module.imports) {
        if (is_builtin_import(module, im)) {
            // Given by the host, the import object not read.
            Heap::NoCollect const guard(in.heap());
            wasm::ExternValue ev;
            ev.kind = im.kind;
            if (im.kind == wasm::ExternKind::Func) {
                StringBuiltin const* b = string_builtin(im.name);
                auto* f = wasm::make_host_function(in.heap(), b->type_id, b->call, nullptr);
                keep.push_back(wrap_function(in, f));
                ev.object = f;
            } else {
                auto* g = in.heap().allocate<wasm::GlobalInstance>(im.global);
                g->value()[0] = wasm::ref_of(in.heap().allocate<wasm::ExternInstance>(Value::string(in.heap().string(std::string_view(im.name)))));
                keep.push_back(wrap_object(in, GlobalKind, g));
                ev.object = g;
            }
            in.root(keep.back());
            out.push_back(ev);
            continue;
        }
        std::optional<Value> const o = in.get(import_object, im.module);
        if (!o)
            return std::nullopt;
        if (!o->is_object()) {
            in.throw_type_error("import module \"" + im.module + "\" is not an object");
            return std::nullopt;
        }
        std::optional<Value> const v = in.get(*o, im.name);
        if (!v)
            return std::nullopt;
        keep.push_back(*v);
        in.root(keep.back());
        std::string const where = "import \"" + im.module + "\" \"" + im.name + "\"";
        wasm::ExternValue ev;
        ev.kind = im.kind;
        switch (im.kind) {
        case wasm::ExternKind::Func:
            if (auto* fn = v->is_object() ? dynamic_cast<WasmExportedFunction*>(v->as_object()) : nullptr) {
                ev.object = fn->function;
            } else if (auto* suspending = v->is_object() ? dynamic_cast<WasmSuspendingObject*>(v->as_object()) : nullptr) {
                Heap::NoCollect const guard(in.heap());
                auto* host = wasm::make_host_function(in.heap(), im.type_id, call_suspending, suspending);
                keep.push_back(Value::object(wrap_function(in, host).as_object()));
                in.root(keep.back());
                ev.object = host;
            } else if (Interpreter::is_callable(*v)) {
                Heap::NoCollect const guard(in.heap());
                auto* host = wasm::make_host_function(in.heap(), im.type_id, call_js, v->as_object());
                keep.push_back(Value::object(wrap_function(in, host).as_object()));
                in.root(keep.back());
                ev.object = host;
            } else {
                throw_wasm_error(in, LinkErrorKind, where + " must be callable");
                return std::nullopt;
            }
            break;
        case wasm::ExternKind::Global: {
            if (auto* w = as_wrapper(*v, GlobalKind)) {
                ev.object = w->object;
                break;
            }
            wasm::ValType const t = im.global.type;
            bool const number_ok = v->is_number() && t.kind != wasm::ValKind::I64 && t.kind != wasm::ValKind::V128 && !t.is_ref();
            bool const bigint_ok = v->is_bigint() && t.kind == wasm::ValKind::I64;
            if (im.global.mutable_ || !(number_ok || bigint_ok || t.is_ref())) {
                throw_wasm_error(in, LinkErrorKind, where + " must be a WebAssembly.Global or a number of its type");
                return std::nullopt;
            }
            std::uint64_t value[2] = { 0, 0 };
            if (!to_wasm(in, *v, t, value))
                return std::nullopt;
            Heap::NoCollect const guard(in.heap());
            auto* g = in.heap().allocate<wasm::GlobalInstance>(im.global);
            g->value()[0] = value[0];
            keep.push_back(wrap_object(in, GlobalKind, g));
            in.root(keep.back());
            ev.object = g;
            break;
        }
        case wasm::ExternKind::Memory:
        case wasm::ExternKind::Table:
        case wasm::ExternKind::Tag: {
            WasmKind const kind = im.kind == wasm::ExternKind::Memory ? MemoryKind : im.kind == wasm::ExternKind::Table ? TableKind : TagKind;
            auto* w = as_wrapper(*v, kind);
            if (w == nullptr) {
                static char const* const names[] = { "", "", "WebAssembly.Memory", "WebAssembly.Table", "", "WebAssembly.Tag" };
                throw_wasm_error(in, LinkErrorKind, where + " must be a " + names[kind]);
                return std::nullopt;
            }
            ev.object = w->object;
            break;
        }
        }
        out.push_back(ev);
    }
    return out;
}

// The exports object: null prototype, frozen, in export order.
Object* exports_object(Interpreter& in, wasm::Instance& instance)
{
    if (instance.exports_object != nullptr)
        return static_cast<Object*>(instance.exports_object);
    Interpreter::Roots const roots(in);
    Object* exports = in.heap().allocate<Object>(nullptr);
    in.root(Value::object(exports));
    instance.exports_object = exports;
    for (wasm::Export const& e : instance.module().exports) {
        Value v;
        switch (e.kind) {
        case wasm::ExternKind::Func:
            v = wrap_function(in, instance.functions[e.index]);
            break;
        case wasm::ExternKind::Table:
            v = wrap_object(in, TableKind, instance.tables[e.index]);
            break;
        case wasm::ExternKind::Memory:
            v = wrap_object(in, MemoryKind, instance.memories[e.index]);
            break;
        case wasm::ExternKind::Global:
            v = wrap_object(in, GlobalKind, instance.globals[e.index]);
            break;
        case wasm::ExternKind::Tag:
            v = wrap_object(in, TagKind, instance.tags[e.index]);
            break;
        }
        exports->put(in.key(e.name), v, Enumerable);
    }
    exports->prevent_extensions();
    return exports;
}

// The compile proper — validation, the compiled code, the builtin imports
// checked — which touches no heap and so runs on any thread: the module,
// or why not.
struct Compiled {
    std::shared_ptr<wasm::Module const> module;
    std::string error;
};

Compiled compile_plain(std::vector<std::uint8_t> const& bytes, CompileOptions const& options)
{
    wasm::CompileError error;
    auto module = wasm::compile(bytes, {}, &error);
    if (!module)
        return { nullptr, error.message + " @+" + std::to_string(error.offset) };
    if (std::optional<std::string> wrong = check_builtin_imports(*module, options))
        return { nullptr, *wrong };
    // Only this compile holds the module yet.
    auto* own = const_cast<wasm::Module*>(module.get());
    own->js_string_builtins = options.js_string;
    own->imported_string_constants = options.string_constants;
    return { std::move(module), {} };
}

// The page's policy on compiling (CSP's wasm-unsafe-eval): asked on its thread, first.
bool compile_allowed(Interpreter& in)
{
    if (in.on_compile_wasm) {
        if (std::optional<std::string> refusal = in.on_compile_wasm()) {
            throw_wasm_error(in, CompileErrorKind, "WebAssembly.Module(): " + *refusal);
            return false;
        }
    }
    return true;
}

std::optional<std::shared_ptr<wasm::Module const>> compile_bytes(Interpreter& in, std::vector<std::uint8_t> const& bytes, CompileOptions const& options = {})
{
    if (!compile_allowed(in))
        return std::nullopt;
    Compiled compiled = compile_plain(bytes, options);
    if (!compiled.module) {
        throw_wasm_error(in, CompileErrorKind, "WebAssembly.Module(): " + compiled.error);
        return std::nullopt;
    }
    return std::move(compiled.module);
}

// "Asynchronously compile a WebAssembly module" (JS API §5.1): the bytes
// compiled off this thread where the host lets it (Interpreter::run_off_thread),
// then `finish` back on it, as a task, in the realm of the promise's resolve
// function — the first of `keep`, which stays alive meanwhile.
using CompiledThen = void (*)(Interpreter&, Compiled const&, std::vector<Value> const& kept);
void compile_async(Interpreter& interp, std::vector<std::uint8_t> bytes, CompileOptions const& options, std::vector<Value> keep, CompiledThen finish)
{
    auto result = std::make_shared<Compiled>();
    std::uint64_t const id = interp.keep_for_later(std::move(keep));
    auto work = [result, bytes = std::move(bytes), options] { *result = compile_plain(bytes, options); };
    auto done = [&interp, result, id, finish] {
        std::vector<Value> const kept = interp.take_kept(id);
        if (kept.empty() || !kept[0].is_object())
            return;
        Interpreter::Roots const roots(interp);
        for (Value const& value : kept)
            interp.root(value);
        std::optional<RealmRecord*> const realm = interp.get_function_realm(*kept[0].as_object());
        if (!realm) {
            interp.clear_exception();
            return;
        }
        Interpreter::RealmScope const scope(interp, *realm);
        finish(interp, *result, kept);
    };
    if (interp.run_off_thread) {
        interp.run_off_thread(std::move(work), std::move(done));
    } else {
        work();
        done();
    }
}

std::optional<Value> finish_instantiation(Interpreter& in, std::shared_ptr<wasm::Module const> const& module, std::vector<wasm::ExternValue> const* imports);

std::optional<Value> instantiate_module(Interpreter& in, std::shared_ptr<wasm::Module const> const& module, Value const& import_object)
{
    Interpreter::Roots const roots(in);
    in.root(import_object);
    std::vector<Value> keep;
    keep.reserve(module->imports.size() * 2);
    std::optional<std::vector<wasm::ExternValue>> imports = read_imports(in, *module, import_object, keep);
    if (!imports)
        return std::nullopt;
    return finish_instantiation(in, module, &*imports);
}

// An import's value as the JS object that stands for it (so a job can hold it).
Value import_wrapper(Interpreter& in, wasm::ExternValue const& v)
{
    switch (v.kind) {
    case wasm::ExternKind::Func:
        return wrap_function(in, static_cast<wasm::FunctionInstance*>(v.object));
    case wasm::ExternKind::Table:
        return wrap_object(in, TableKind, v.object);
    case wasm::ExternKind::Memory:
        return wrap_object(in, MemoryKind, v.object);
    case wasm::ExternKind::Global:
        return wrap_object(in, GlobalKind, v.object);
    case wasm::ExternKind::Tag:
        return wrap_object(in, TagKind, v.object);
    }
    return Value::undefined();
}

wasm::ExternValue import_from_wrapper(Value const& v, wasm::ExternKind kind)
{
    wasm::ExternValue out;
    out.kind = kind;
    if (auto* fn = dynamic_cast<WasmExportedFunction*>(v.as_object()))
        out.object = fn->function;
    else if (auto* w = dynamic_cast<WasmWrapper*>(v.as_object()))
        out.object = w->object;
    return out;
}

std::optional<Value> finish_instantiation(Interpreter& in, std::shared_ptr<wasm::Module const> const& module, std::vector<wasm::ExternValue> const* imports)
{
    wasm::Machine& m = machine_of(in);
    wasm::InstantiateResult r = wasm::instantiate(m, module, *imports);
    switch (r.status) {
    case wasm::InstantiateResult::Status::Ok:
        break;
    case wasm::InstantiateResult::Status::LinkError:
        return throw_wasm_error(in, LinkErrorKind, "WebAssembly.Instance(): " + r.message);
    case wasm::InstantiateResult::Status::Trap:
        if (m.trap() == wasm::Trap::None)
            return throw_wasm_error(in, RuntimeErrorKind, r.message);
        return throw_from_machine(in, m, wasm::Machine::Outcome::Trap);
    case wasm::InstantiateResult::Status::Exception:
        return throw_from_machine(in, m, wasm::Machine::Outcome::Exception);
    }
    // Nothing holds the instance but this frame until its object does.
    Heap::NoCollect const guard(in.heap());
    Object* exports = exports_object(in, *r.instance);
    auto* object = in.heap().allocate<WasmInstanceObject>(prototype_of(in, InstanceKind), r.instance, exports);
    return Value::object(object);
}

// A promise settled now with a value or the pending exception.
Value settled_promise(Interpreter& in, std::optional<Value> const& value)
{
    Interpreter::Roots const roots(in);
    Value error = Value::undefined();
    bool const failed = !value.has_value();
    if (failed)
        error = in.take_exception();
    in.root(error);
    if (value)
        in.root(*value);
    std::optional<PromiseCapability> cap = new_promise_capability(in, Value::object(in.intrinsics().promise_constructor));
    if (!cap)
        return Value::undefined();
    in.root(cap->promise);
    in.root(cap->resolve);
    in.root(cap->reject);
    Value const arg = failed ? error : *value;
    std::optional<Value> const done = in.call(failed ? cap->reject : cap->resolve, Value::undefined(), std::span(&arg, 1));
    (void)done;
    return cap->promise;
}

// --- JS Promise Integration --------------------------------------------------

void resume_promising(Interpreter& in, ClosureFunction& self, Value const& value, bool rejected);

// Settles a promising call's promise from its outcome; when the computation
// suspended, waits on what it awaits and resumes it then.
void settle_promising(Interpreter& in, wasm::FunctionInstance& function, wasm::Machine::Outcome outcome, std::vector<std::uint64_t> const& results,
    Value const& resolve, Value const& reject)
{
    Interpreter::Roots const roots(in);
    in.root(resolve);
    in.root(reject);
    wasm::Machine& m = machine_of(in);
    auto fail = [&] {
        Value const error = in.take_exception();
        in.root(error);
        in.call(reject, Value::undefined(), std::span(&error, 1));
    };
    wasm::TypeDef const& type = wasm::TypeRegistry::the().get(function.type_id());
    switch (outcome) {
    case wasm::Machine::Outcome::Ok: {
        std::optional<Value> v = results_to_js(in, type, results);
        if (!v) {
            fail();
            return;
        }
        in.root(*v);
        in.call(resolve, Value::undefined(), std::span(&*v, 1));
        return;
    }
    case wasm::Machine::Outcome::Trap:
    case wasm::Machine::Outcome::Exception:
        throw_from_machine(in, m, outcome);
        fail();
        return;
    case wasm::Machine::Outcome::Suspend:
        break;
    }
    // The holder is made first: the continuation is the machine's root until taken.
    auto* holder = in.heap().allocate<WasmContinuationHolder>(nullptr);
    Value const held = Value::object(holder);
    in.root(held);
    holder->continuation = m.take_continuation();
    Value const fn = wrap_function(in, &function);
    in.root(fn);
    auto make = [&](bool rejected) {
        ClosureFunction* c = in.new_closure("", 1, { held, fn, resolve, reject }, rejected
                ? [](Interpreter& in2, ClosureFunction& self, Value const&, Args got) -> std::optional<Value> {
                      resume_promising(in2, self, argument(got, 0), true);
                      return Value::undefined();
                  }
                : [](Interpreter& in2, ClosureFunction& self, Value const&, Args got) -> std::optional<Value> {
                      resume_promising(in2, self, argument(got, 0), false);
                      return Value::undefined();
                  });
        in.root(Value::object(c));
        return Value::object(c);
    };
    Value const on_fulfilled = make(false);
    Value const on_rejected = make(true);
    auto* awaited = static_cast<PromiseObject*>(static_cast<Object*>(holder->continuation->awaited));
    perform_then(in, *awaited, on_fulfilled, on_rejected, std::nullopt);
}

// The awaited promise settled: the import returns its value (converted to
// its results) or throws its reason, and the computation goes on.
void resume_promising(Interpreter& in, ClosureFunction& self, Value const& value, bool rejected)
{
    Interpreter::Roots const roots(in);
    in.root(value);
    auto* holder = static_cast<WasmContinuationHolder*>(self.slot(0).as_object());
    auto* exported = static_cast<WasmExportedFunction*>(self.slot(1).as_object());
    Value const resolve = self.slot(2);
    Value const reject = self.slot(3);
    wasm::Continuation* k = holder->continuation;
    wasm::Machine& m = machine_of(in);
    wasm::TypeDef const& awaited = wasm::TypeRegistry::the().get(k->callee->type_id());
    std::vector<std::uint64_t> values(awaited.result_slots, 0);
    bool throws = rejected;
    if (rejected)
        in.throw_value(value);
    else if (!js_to_results(in, awaited, value, values.data()))
        throws = true;
    wasm::ExceptionInstance* exception = nullptr;
    if (throws) {
        throw_into_wasm(in, m);
        exception = m.exception();
        m.clear_failure();
    }
    wasm::TypeDef const& type = wasm::TypeRegistry::the().get(exported->function->type_id());
    std::vector<std::uint64_t> results(std::max<std::size_t>(type.result_slots, 1), 0);
    m.can_block = in.can_block;
    wasm::Machine::Outcome const outcome = m.resume(*k, values, exception, std::span(results).first(type.result_slots));
    settle_promising(in, *exported->function, outcome, results, resolve, reject);
}

// --- Memory -----------------------------------------------------------------

Value refresh_buffer(Interpreter& in, wasm::MemoryInstance& memory)
{
    if (memory.type().limits.shared) {
        // A SharedArrayBuffer, frozen; after a growth a new one over the
        // longer memory, the old one keeping the length it had.
        if (auto* existing = static_cast<ArrayBufferObject*>(memory.buffer_object());
            existing != nullptr && existing->byte_length() == memory.byte_length())
            return Value::object(existing);
        Heap::NoCollect const guard(in.heap());
        ArrayBufferObject* buffer = new_shared_array_buffer_on(in, memory.shared_block(), static_cast<std::size_t>(memory.byte_length()));
        buffer->prevent_extensions();
        memory.set_buffer_object(buffer);
        return Value::object(buffer);
    }
    if (auto* existing = static_cast<ArrayBufferObject*>(memory.buffer_object()); existing != nullptr && !existing->is_detached())
        return Value::object(existing);
    auto* buffer = in.heap().allocate<ArrayBufferObject>(in.intrinsics().array_buffer_prototype, 0, std::nullopt);
    buffer->set_external(&memory, memory.data(), static_cast<std::size_t>(memory.byte_length()));
    memory.set_buffer_object(buffer);
    return Value::object(buffer);
}

// The memory grew: its old ArrayBuffer is detached (the JS API's "refresh
// the memory buffer"), and the next read of `buffer` makes another.
void memory_grew(wasm::MemoryInstance& memory)
{
    if (auto* buffer = static_cast<ArrayBufferObject*>(memory.buffer_object())) {
        if (buffer->is_shared() && !buffer->is_resizable()) {
            // A shared memory's buffers are never detached: the next read
            // of `buffer` makes one over the longer memory.
            memory.set_buffer_object(nullptr);
            return;
        }
        if (buffer->is_resizable()) {
            buffer->set_external_length(static_cast<std::size_t>(memory.byte_length()));
            return;
        }
        buffer->detach();
        memory.set_buffer_object(nullptr);
    }
}

bool resize_memory_buffer(ArrayBufferObject& buffer, std::size_t length)
{
    auto* memory = dynamic_cast<wasm::MemoryInstance*>(buffer.external_owner());
    if (memory == nullptr)
        return false;
    std::uint64_t const page = memory->page_bytes();
    if (length % page != 0 || length < memory->byte_length())
        return false;
    std::uint64_t const delta = (length - memory->byte_length()) / page;
    return memory->grow(delta) != ~std::uint64_t { 0 };
}

std::optional<wasm::MemoryInstance*> this_memory(Interpreter& in, Value const& this_value, std::string_view method)
{
    auto* w = as_wrapper(this_value, MemoryKind);
    if (w == nullptr) {
        in.throw_type_error("WebAssembly.Memory.prototype." + std::string(method) + " called on an object that is not a WebAssembly.Memory");
        return std::nullopt;
    }
    return static_cast<wasm::MemoryInstance*>(w->object);
}

std::optional<wasm::TableInstance*> this_table(Interpreter& in, Value const& this_value, std::string_view method)
{
    auto* w = as_wrapper(this_value, TableKind);
    if (w == nullptr) {
        in.throw_type_error("WebAssembly.Table.prototype." + std::string(method) + " called on an object that is not a WebAssembly.Table");
        return std::nullopt;
    }
    return static_cast<wasm::TableInstance*>(w->object);
}

std::optional<wasm::GlobalInstance*> this_global(Interpreter& in, Value const& this_value, std::string_view method)
{
    auto* w = as_wrapper(this_value, GlobalKind);
    if (w == nullptr) {
        in.throw_type_error("WebAssembly.Global.prototype." + std::string(method) + " called on an object that is not a WebAssembly.Global");
        return std::nullopt;
    }
    return static_cast<wasm::GlobalInstance*>(w->object);
}

// --- Installation ------------------------------------------------------------

NativeFunction* define_interface(Interpreter& in, Object& ns, WasmKind kind, std::string_view name, int length, NativeFunction::ConstructCallback construct,
    Object* parent_prototype = nullptr)
{
    Intrinsics& i = in.intrinsics();
    Object* prototype = in.new_object(parent_prototype);
    std::string const label(name);
    NativeFunction* constructor = in.new_native(
        name, length,
        [label](Interpreter& interp, Value const&, Args) -> std::optional<Value> {
            return interp.throw_type_error("WebAssembly." + label + " must be called with 'new'");
        },
        std::move(construct));
    constructor->put(PropertyKey::atom(in.atoms().prototype), Value::object(prototype), frozen_attributes);
    prototype->put(PropertyKey::atom(in.atoms().constructor), Value::object(constructor), builtin_attributes);
    prototype->put(PropertyKey::symbol(in.atoms().symbol_to_string_tag), Value::string(in.heap().string("WebAssembly." + label)), Configurable);
    ns.put(in.key(name), Value::object(constructor), builtin_attributes);
    i.wasm_prototypes[kind] = prototype;
    i.wasm_constructors[kind] = constructor;
    return constructor;
}

Value make_webassembly(Object&, PropertyKey const&, RealmRecord& realm);

std::optional<Object*> prototype_for(Interpreter& in, Object* new_target, WasmKind kind)
{
    std::optional<Object*> found = in.get_prototype_from_constructor(new_target, [kind](Intrinsics const& i) { return i.wasm_prototypes[kind]; });
    if (!found || *found != nullptr)
        return found;
    // new.target's realm has not made its WebAssembly namespace yet: make it.
    std::optional<RealmRecord*> realm = in.get_function_realm(*new_target);
    if (!realm)
        return std::nullopt;
    make_webassembly(*in.global(), in.key("WebAssembly"), **realm);
    return (*realm)->intrinsics.wasm_prototypes[kind];
}

void install_errors(Interpreter& in, Object& ns)
{
    struct Spec {
        WasmKind kind;
        std::string_view name;
    };
    constexpr Spec specs[] = { { CompileErrorKind, "CompileError" }, { LinkErrorKind, "LinkError" }, { RuntimeErrorKind, "RuntimeError" },
        { SuspendErrorKind, "SuspendError" } };
    for (Spec const& spec : specs) {
        WasmKind const kind = spec.kind;
        auto construct = [kind](Interpreter& interp, Args args, Object* new_target) -> std::optional<Value> {
            Interpreter::Roots const roots(interp);
            for (Value const& a : args)
                interp.root(a);
            std::optional<Object*> prototype = prototype_for(interp, new_target, kind);
            if (!prototype)
                return std::nullopt;
            auto* error = interp.heap().allocate<ErrorObject>(*prototype);
            interp.root(Value::object(error));
            Value const message = argument(args, 0);
            if (!message.is_undefined()) {
                std::optional<JsString*> const text = interp.to_string(message);
                if (!text)
                    return std::nullopt;
                error->put(PropertyKey::atom(interp.atoms().message), Value::string(*text), builtin_attributes);
            }
            Value const options = argument(args, 1);
            if (options.is_object()) {
                std::optional<bool> const has = interp.has_property(*options.as_object(), interp.key("cause"));
                if (!has)
                    return std::nullopt;
                if (*has) {
                    std::optional<Value> const cause = interp.get(options, "cause");
                    if (!cause)
                        return std::nullopt;
                    error->put(interp.key("cause"), *cause, builtin_attributes);
                }
            }
            return Value::object(error);
        };
        NativeFunction* constructor = define_interface(in, ns, kind, spec.name, 1, construct, in.intrinsics().error_prototype);
        // Called as a function, an error constructor makes an error too.
        constructor->set_prototype(in.intrinsics().error_constructor);
        Object* prototype = in.intrinsics().wasm_prototypes[kind];
        prototype->put(PropertyKey::atom(in.atoms().name), Value::string(in.atom(spec.name)), builtin_attributes);
        prototype->put(PropertyKey::atom(in.atoms().message), Value::string(in.atoms().empty), builtin_attributes);
        // Errors carry no @@toStringTag of their own.
        prototype->delete_property(PropertyKey::symbol(in.atoms().symbol_to_string_tag));
    }
}

void enqueue_instantiation(Interpreter& interp, Value const& module_value, Value const& import_values, Value const& resolve_function,
    Value const& reject_function, bool pair, bool imports_read);

std::optional<Value> instantiate_promise(Interpreter& interp, Value const& source, Value const& imports, Value const& options_value = Value::undefined())
{
    Interpreter::Roots const roots(interp);
    interp.root(source);
    interp.root(imports);
    std::optional<PromiseCapability> cap = new_promise_capability(interp, Value::object(interp.intrinsics().promise_constructor));
    if (!cap)
        return std::nullopt;
    interp.root(cap->promise);
    interp.root(cap->resolve);
    interp.root(cap->reject);
    auto reject_now = [&]() -> std::optional<Value> {
        Value const error = interp.take_exception();
        interp.root(error);
        if (!interp.call(cap->reject, Value::undefined(), std::span(&error, 1)))
            return std::nullopt;
        return cap->promise;
    };
    if (!imports.is_undefined() && !imports.is_object()) {
        interp.throw_type_error("WebAssembly.instantiate(): argument 2 must be an object");
        return reject_now();
    }
    Value module_value = Value::undefined();
    Value import_values = imports;
    bool pair = false;
    bool imports_read = false;
    if (WasmModuleObject* given = as_module(source)) {
        module_value = source;
        // A module given: its imports are read now, its instance made later.
        std::vector<Value> keep;
        std::optional<std::vector<wasm::ExternValue>> read = read_imports(interp, *given->module, imports, keep);
        if (!read)
            return reject_now();
        std::vector<Value> wrappers;
        for (wasm::ExternValue const& v : *read) {
            wrappers.push_back(import_wrapper(interp, v));
            interp.root(wrappers.back());
        }
        import_values = Value::object(interp.new_array(wrappers));
        interp.root(import_values);
        imports_read = true;
    } else {
        std::optional<std::vector<std::uint8_t>> bytes = buffer_source(interp, source);
        if (!bytes)
            return reject_now();
        std::optional<CompileOptions> options = compile_options(interp, options_value);
        if (!options)
            return reject_now();
        if (!compile_allowed(interp))
            return reject_now();
        // Compiled off the thread; then, in a task, the module made and the
        // import object read in a job, as the asynchronous instantiation has it.
        compile_async(interp, std::move(*bytes), *options, { cap->resolve, cap->reject, imports },
            [](Interpreter& in, Compiled const& compiled, std::vector<Value> const& kept) {
                if (!compiled.module) {
                    throw_wasm_error(in, CompileErrorKind, "WebAssembly.instantiate(): " + compiled.error);
                    Value const error = in.take_exception();
                    in.root(error);
                    (void)in.call(kept[1], Value::undefined(), std::span(&error, 1));
                    return;
                }
                Value const module = Value::object(in.heap().allocate<WasmModuleObject>(prototype_of(in, ModuleKind), compiled.module));
                in.root(module);
                enqueue_instantiation(in, module, kept[2], kept[0], kept[1], true, false);
            });
        return cap->promise;
    }
    enqueue_instantiation(interp, module_value, import_values, cap->resolve, cap->reject, pair, imports_read);
    return cap->promise;
}

// The job that instantiates `module_value` with the imports and settles
// the promise: with the instance, or {module, instance} as a pair.
void enqueue_instantiation(Interpreter& interp, Value const& module_value, Value const& import_values, Value const& resolve_function,
    Value const& reject_function, bool pair, bool imports_read)
{
    ClosureFunction* job = interp.new_closure("", 0, { module_value, import_values, resolve_function, reject_function, Value::boolean(pair), Value::boolean(imports_read) },
        [](Interpreter& in2, ClosureFunction& self, Value const&, Args) -> std::optional<Value> {
            Interpreter::Roots const job_roots(in2);
            Value const module_object = self.slot(0);
            Value const resolve = self.slot(2);
            Value const reject = self.slot(3);
            bool const as_pair = self.slot(4).as_boolean();
            std::shared_ptr<wasm::Module const> const& module = as_module(module_object)->module;
            std::optional<Value> instance;
            if (self.slot(5).as_boolean()) {
                std::vector<wasm::ExternValue> externs;
                for (std::size_t k = 0; k < module->imports.size(); ++k) {
                    std::optional<Value> v = in2.get(self.slot(1), in2.heap().key(static_cast<std::uint32_t>(k)));
                    externs.push_back(import_from_wrapper(*v, module->imports[k].kind));
                }
                instance = finish_instantiation(in2, module, &externs);
            } else {
                instance = instantiate_module(in2, module, self.slot(1));
            }
            if (!instance) {
                Value const error = in2.take_exception();
                in2.root(error);
                in2.call(reject, Value::undefined(), std::span(&error, 1));
                return Value::undefined();
            }
            in2.root(*instance);
            Value result = *instance;
            if (as_pair) {
                Object* object = in2.new_object();
                object->put(in2.key("module"), module_object, default_attributes);
                object->put(in2.key("instance"), *instance, default_attributes);
                result = Value::object(object);
            }
            in2.root(result);
            in2.call(resolve, Value::undefined(), std::span(&result, 1));
            return Value::undefined();
        });
    interp.enqueue_microtask(Value::object(job), {});
}

// WebAssembly.compile's steps after its argument is read: the bytes copied
// and the policy asked now, the compile off the thread, the promise settled
// in a task.
Value compile_promise(Interpreter& interp, Value const& source, Value const& options_value = Value::undefined())
{
    std::optional<std::vector<std::uint8_t>> bytes = buffer_source(interp, source);
    std::optional<CompileOptions> options;
    if (bytes)
        options = compile_options(interp, options_value);
    if (!bytes || !options || !compile_allowed(interp))
        return settled_promise(interp, std::nullopt);
    Interpreter::Roots const roots(interp);
    std::optional<PromiseCapability> cap = new_promise_capability(interp, Value::object(interp.intrinsics().promise_constructor));
    if (!cap)
        return Value::undefined();
    interp.root(cap->promise);
    compile_async(interp, std::move(*bytes), *options, { cap->resolve, cap->reject },
        [](Interpreter& in, Compiled const& compiled, std::vector<Value> const& kept) {
            if (!compiled.module) {
                throw_wasm_error(in, CompileErrorKind, "WebAssembly.compile(): " + compiled.error);
                Value const error = in.take_exception();
                in.root(error);
                (void)in.call(kept[1], Value::undefined(), std::span(&error, 1));
                return;
            }
            Value const module = Value::object(in.heap().allocate<WasmModuleObject>(prototype_of(in, ModuleKind), compiled.module));
            in.root(module);
            (void)in.call(kept[0], Value::undefined(), std::span(&module, 1));
        });
    return cap->promise;
}

} // namespace

wasm::Machine& Interpreter::wasm_machine()
{
    if (!m_wasm_machine) {
        m_wasm_machine = std::make_unique<wasm::Machine>(*m_heap);
        m_wasm_machine->embedder = this;
    }
    return *m_wasm_machine;
}

namespace {

void build_webassembly(Interpreter& in, Object* ns);

// The WebAssembly global, made the first time anything looks at it: a
// realm a page never asks for it costs nothing for it.
Value make_webassembly(Object&, PropertyKey const&, RealmRecord& realm)
{
    Interpreter& in = *realm.interpreter;
    Interpreter::RealmScope const scope(in, &realm);
    Intrinsics& i = in.intrinsics();
    if (i.webassembly != nullptr)
        return Value::object(i.webassembly);
    Heap::NoCollect const install_guard(in.heap());
    Object* ns = in.new_object();
    i.webassembly = ns;
    build_webassembly(in, ns);
    if (in.on_webassembly_namespace)
        in.on_webassembly_namespace(*ns);
    return Value::object(ns);
}

} // namespace

void install_webassembly(Interpreter& in)
{
    // Process-wide, set once: interpreters are made on many threads.
    static bool const hooked = [] {
        wasm::memory_grew_hook = memory_grew;
        ArrayBufferObject::external_resize_hook = resize_memory_buffer;
        return true;
    }();
    (void)hooked;
    in.global()->put_lazy_value(in.key("WebAssembly"), make_webassembly, *in.current_realm(), builtin_attributes);
}

namespace {

void build_webassembly(Interpreter& in, Object* ns)
{
    Intrinsics& i = in.intrinsics();
    ns->put(PropertyKey::symbol(in.atoms().symbol_to_string_tag), Value::string(in.atom("WebAssembly")), Configurable);

    install_errors(in, *ns);

    // --- Module ---
    NativeFunction* module_ctor = define_interface(in, *ns, ModuleKind, "Module", 1, [](Interpreter& interp, Args args, Object* new_target) -> std::optional<Value> {
        if (args.empty())
            return interp.throw_type_error("WebAssembly.Module(): argument 1 must be a buffer source");
        std::optional<std::vector<std::uint8_t>> bytes = buffer_source(interp, args[0]);
        if (!bytes)
            return std::nullopt;
        std::optional<CompileOptions> options = compile_options(interp, argument(args, 1));
        if (!options)
            return std::nullopt;
        std::optional<Object*> prototype = prototype_for(interp, new_target, ModuleKind);
        if (!prototype)
            return std::nullopt;
        auto module = compile_bytes(interp, *bytes, *options);
        if (!module)
            return std::nullopt;
        return Value::object(interp.heap().allocate<WasmModuleObject>(*prototype, std::move(*module)));
    });
    auto kind_name = [](wasm::ExternKind k) {
        static char const* const names[] = { "function", "table", "memory", "global", "tag" };
        return names[static_cast<int>(k)];
    };
    (void)kind_name;
    define_method(in, *module_ctor, "exports", 1, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        WasmModuleObject* m = as_module(argument(args, 0));
        if (m == nullptr)
            return interp.throw_type_error("WebAssembly.Module.exports(): argument must be a WebAssembly.Module");
        static char const* const names[] = { "function", "table", "memory", "global", "tag" };
        Interpreter::Roots const roots(interp);
        std::vector<Value> list;
        for (wasm::Export const& e : m->module->exports) {
            Object* d = interp.new_object();
            interp.root(Value::object(d));
            d->put(interp.key("name"), Value::string(interp.heap().string(e.name)), default_attributes);
            d->put(interp.key("kind"), Value::string(interp.atom(names[static_cast<int>(e.kind)])), default_attributes);
            list.push_back(Value::object(d));
        }
        return Value::object(interp.new_array(list));
    }, idl_method);
    define_method(in, *module_ctor, "imports", 1, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        WasmModuleObject* m = as_module(argument(args, 0));
        if (m == nullptr)
            return interp.throw_type_error("WebAssembly.Module.imports(): argument must be a WebAssembly.Module");
        static char const* const names[] = { "function", "table", "memory", "global", "tag" };
        Interpreter::Roots const roots(interp);
        std::vector<Value> list;
        for (wasm::Import const& im : m->module->imports) {
            if (is_builtin_import(*m->module, im))
                continue;
            Object* d = interp.new_object();
            interp.root(Value::object(d));
            d->put(interp.key("module"), Value::string(interp.heap().string(im.module)), default_attributes);
            d->put(interp.key("name"), Value::string(interp.heap().string(im.name)), default_attributes);
            d->put(interp.key("kind"), Value::string(interp.atom(names[static_cast<int>(im.kind)])), default_attributes);
            list.push_back(Value::object(d));
        }
        return Value::object(interp.new_array(list));
    }, idl_method);
    define_method(in, *module_ctor, "customSections", 2, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        WasmModuleObject* m = as_module(argument(args, 0));
        if (m == nullptr)
            return interp.throw_type_error("WebAssembly.Module.customSections(): argument must be a WebAssembly.Module");
        if (args.size() < 2)
            return interp.throw_type_error("WebAssembly.Module.customSections(): argument 2 is required");
        std::optional<std::string> name = string_of(interp, args[1]);
        if (!name)
            return std::nullopt;
        Interpreter::Roots const roots(interp);
        std::vector<Value> list;
        for (wasm::CustomSection const& c : m->module->customs) {
            if (c.name != *name)
                continue;
            std::optional<ArrayBufferObject*> b = allocate_array_buffer(interp, nullptr, c.size, std::nullopt);
            if (!b)
                return std::nullopt;
            if (c.size != 0)
                std::memcpy((*b)->data(), m->module->bytes.data() + c.offset, c.size);
            list.push_back(Value::object(*b));
            interp.root(list.back());
        }
        return Value::object(interp.new_array(list));
    }, idl_method);

    // --- Instance ---
    Object* instance_proto = nullptr;
    define_interface(in, *ns, InstanceKind, "Instance", 1, [](Interpreter& interp, Args args, Object* new_target) -> std::optional<Value> {
        WasmModuleObject* m = as_module(argument(args, 0));
        if (m == nullptr)
            return interp.throw_type_error("WebAssembly.Instance(): argument 1 must be a WebAssembly.Module");
        Value const imports = argument(args, 1);
        if (!imports.is_undefined() && !imports.is_object())
            return interp.throw_type_error("WebAssembly.Instance(): argument 2 must be an object");
        std::optional<Object*> prototype = prototype_for(interp, new_target, InstanceKind);
        if (!prototype)
            return std::nullopt;
        std::optional<Value> made = instantiate_module(interp, m->module, imports);
        if (!made)
            return std::nullopt;
        made->as_object()->set_prototype(*prototype);
        return made;
    });
    instance_proto = i.wasm_prototypes[InstanceKind];
    define_accessor(in, *instance_proto, "exports", [](Interpreter& interp, Value const& this_value, Args) -> std::optional<Value> {
        auto* inst = this_value.is_object() ? dynamic_cast<WasmInstanceObject*>(this_value.as_object()) : nullptr;
        if (inst == nullptr)
            return interp.throw_type_error("WebAssembly.Instance.prototype.exports called on an object that is not a WebAssembly.Instance");
        return Value::object(inst->exports);
    }, {}, Enumerable | Configurable);

    // --- Memory ---
    define_interface(in, *ns, MemoryKind, "Memory", 1, [](Interpreter& interp, Args args, Object* new_target) -> std::optional<Value> {
        Value const d = argument(args, 0);
        if (!d.is_object())
            return interp.throw_type_error("WebAssembly.Memory(): argument 1 must be a memory descriptor");
        Interpreter::Roots const roots(interp);
        interp.root(d);
        // Dictionary members in lexicographic order: address, initial, maximum, shared.
        std::optional<Value> address = member(interp, d, "address");
        if (!address)
            return std::nullopt;
        if (address->is_undefined()) {
            address = member(interp, d, "index"); // the earlier name
            if (!address)
                return std::nullopt;
        }
        bool is64 = false;
        if (!address->is_undefined()) {
            std::optional<std::string> a = string_of(interp, *address);
            if (!a)
                return std::nullopt;
            if (*a != "i32" && *a != "i64")
                return interp.throw_type_error("WebAssembly.Memory(): address must be \"i32\" or \"i64\"");
            is64 = *a == "i64";
        }
        std::optional<Value> initial = member(interp, d, "initial");
        if (!initial)
            return std::nullopt;
        if (initial->is_undefined())
            return interp.throw_type_error("WebAssembly.Memory(): the descriptor's initial is required");
        std::optional<std::uint64_t> min = address_value(interp, *initial, is64, "WebAssembly.Memory(): initial");
        if (!min)
            return std::nullopt;
        std::optional<Value> maximum = member(interp, d, "maximum");
        if (!maximum)
            return std::nullopt;
        std::optional<std::uint64_t> max;
        if (!maximum->is_undefined()) {
            max = address_value(interp, *maximum, is64, "WebAssembly.Memory(): maximum");
            if (!max)
                return std::nullopt;
        }
        std::optional<Value> shared = member(interp, d, "shared");
        if (!shared)
            return std::nullopt;
        bool const is_shared = shared->is_undefined() ? false : interp.to_boolean(*shared);
        std::uint64_t const limit = is64 ? (std::uint64_t { 1 } << 48) : 65536;
        if (*min > limit)
            return interp.throw_range_error("WebAssembly.Memory(): initial is above the most pages a memory may have");
        if (max && *max > limit)
            return interp.throw_range_error("WebAssembly.Memory(): maximum is above the most pages a memory may have");
        if (max && *min > *max)
            return interp.throw_range_error("WebAssembly.Memory(): initial is above maximum");
        if (is_shared && !max)
            return interp.throw_type_error("WebAssembly.Memory(): a shared memory needs a maximum");

        std::optional<Object*> prototype = prototype_for(interp, new_target, MemoryKind);
        if (!prototype)
            return std::nullopt;
        wasm::MemoryType type;
        type.limits.min = *min;
        type.limits.max = max;
        type.limits.is64 = is64;
        type.limits.shared = is_shared;
        Heap::NoCollect const guard(interp.heap());
        auto* memory = interp.heap().allocate<wasm::MemoryInstance>(type);
        if (!memory->ok())
            return interp.throw_range_error("WebAssembly.Memory(): could not allocate memory");
        auto* w = interp.heap().allocate<WasmWrapper>(*prototype, MemoryKind, memory);
        memory->js_wrapper = w;
        return Value::object(w);
    });
    Object& memory_proto = *i.wasm_prototypes[MemoryKind];
    define_accessor(in, memory_proto, "buffer", [](Interpreter& interp, Value const& this_value, Args) -> std::optional<Value> {
        std::optional<wasm::MemoryInstance*> m = this_memory(interp, this_value, "buffer");
        if (!m)
            return std::nullopt;
        return refresh_buffer(interp, **m);
    }, {}, Enumerable | Configurable);
    define_method(in, memory_proto, "grow", 1, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        std::optional<wasm::MemoryInstance*> m = this_memory(interp, this_value, "grow");
        if (!m)
            return std::nullopt;
        bool const is64 = (*m)->type().limits.is64;
        std::optional<std::uint64_t> delta = address_value(interp, argument(args, 0), is64, "WebAssembly.Memory.grow(): delta");
        if (!delta)
            return std::nullopt;
        std::uint64_t const old = (*m)->grow(*delta);
        if (old == ~std::uint64_t { 0 })
            return interp.throw_range_error("WebAssembly.Memory.grow(): the memory cannot grow that far");
        // Growth by zero still refreshes the buffer.
        if (*delta == 0)
            memory_grew(**m);
        return address_result(interp, old, is64);
    }, idl_method);
    define_method(in, memory_proto, "toFixedLengthBuffer", 0, [](Interpreter& interp, Value const& this_value, Args) -> std::optional<Value> {
        std::optional<wasm::MemoryInstance*> m = this_memory(interp, this_value, "toFixedLengthBuffer");
        if (!m)
            return std::nullopt;
        if (auto* b = static_cast<ArrayBufferObject*>((*m)->buffer_object()); b != nullptr && !b->is_resizable())
            return Value::object(b);
        if (auto* b = static_cast<ArrayBufferObject*>((*m)->buffer_object()))
            b->detach();
        (*m)->set_buffer_object(nullptr);
        return refresh_buffer(interp, **m);
    }, idl_method);
    define_method(in, memory_proto, "toResizableBuffer", 0, [](Interpreter& interp, Value const& this_value, Args) -> std::optional<Value> {
        std::optional<wasm::MemoryInstance*> m = this_memory(interp, this_value, "toResizableBuffer");
        if (!m)
            return std::nullopt;
        if (!(*m)->type().limits.max)
            return interp.throw_type_error("WebAssembly.Memory.toResizableBuffer(): the memory has no maximum");
        if (auto* b = static_cast<ArrayBufferObject*>((*m)->buffer_object()); b != nullptr && b->is_resizable())
            return Value::object(b);
        if ((*m)->shared_block()) {
            // A growable SharedArrayBuffer over the block; the fixed one
            // before it stays as it was (shared buffers never detach).
            Heap::NoCollect const guard(interp.heap());
            ArrayBufferObject* buffer = new_shared_array_buffer_on(interp, (*m)->shared_block());
            (*m)->set_buffer_object(buffer);
            return Value::object(buffer);
        }
        if (auto* b = static_cast<ArrayBufferObject*>((*m)->buffer_object()))
            b->detach();
        std::uint64_t const max_bytes = *(*m)->type().limits.max * (*m)->page_bytes();
        auto* buffer = interp.heap().allocate<ArrayBufferObject>(interp.intrinsics().array_buffer_prototype, 0, static_cast<std::size_t>(max_bytes));
        buffer->set_external(*m, (*m)->data(), static_cast<std::size_t>((*m)->byte_length()));
        (*m)->set_buffer_object(buffer);
        return Value::object(buffer);
    }, idl_method);

    // --- Table ---
    define_interface(in, *ns, TableKind, "Table", 1, [](Interpreter& interp, Args args, Object* new_target) -> std::optional<Value> {
        Value const d = argument(args, 0);
        if (!d.is_object())
            return interp.throw_type_error("WebAssembly.Table(): argument 1 must be a table descriptor");
        Interpreter::Roots const roots(interp);
        interp.root(d);
        std::optional<Value> address = member(interp, d, "address");
        if (!address)
            return std::nullopt;
        if (address->is_undefined()) {
            address = member(interp, d, "index");
            if (!address)
                return std::nullopt;
        }
        bool is64 = false;
        if (!address->is_undefined()) {
            std::optional<std::string> a = string_of(interp, *address);
            if (!a)
                return std::nullopt;
            if (*a != "i32" && *a != "i64")
                return interp.throw_type_error("WebAssembly.Table(): address must be \"i32\" or \"i64\"");
            is64 = *a == "i64";
        }
        std::optional<Value> element = member(interp, d, "element");
        if (!element)
            return std::nullopt;
        std::optional<std::string> element_name = string_of(interp, *element);
        if (!element_name)
            return std::nullopt;
        std::optional<wasm::ValType> type = value_type(*element_name);
        if (!type || !type->is_ref())
            return interp.throw_type_error("WebAssembly.Table(): element must be a reference type");
        std::optional<Value> initial = member(interp, d, "initial");
        if (!initial)
            return std::nullopt;
        if (initial->is_undefined())
            return interp.throw_type_error("WebAssembly.Table(): the descriptor's initial is required");
        std::optional<std::uint64_t> min = address_value(interp, *initial, is64, "WebAssembly.Table(): initial");
        if (!min)
            return std::nullopt;
        std::optional<Value> maximum = member(interp, d, "maximum");
        if (!maximum)
            return std::nullopt;
        std::optional<std::uint64_t> max;
        if (!maximum->is_undefined()) {
            max = address_value(interp, *maximum, is64, "WebAssembly.Table(): maximum");
            if (!max)
                return std::nullopt;
        }
        if (max && *min > *max)
            return interp.throw_range_error("WebAssembly.Table(): initial is above maximum");
        if (*min > 10000000)
            return interp.throw_range_error("WebAssembly.Table(): initial is above the most elements a table may have");
        std::optional<Object*> prototype = prototype_for(interp, new_target, TableKind);
        if (!prototype)
            return std::nullopt;
        interp.root(Value::object(*prototype));
        // A reference converts without running script: a box it makes is
        // held by the guard until the table holds it.
        Heap::NoCollect const guard(interp.heap());
        std::uint64_t init[2] = { 0, 0 };
        if (args.size() < 2) {
            if (!default_value(interp, *type, init))
                return std::nullopt;
        } else if (!to_wasm(interp, args[1], *type, init)) {
            return std::nullopt;
        }
        wasm::TableType tt;
        tt.element = *type;
        tt.limits.min = *min;
        tt.limits.max = max;
        tt.limits.is64 = is64;
        auto* table = interp.heap().allocate<wasm::TableInstance>(tt, init[0]);
        auto* w = interp.heap().allocate<WasmWrapper>(*prototype, TableKind, table);
        table->js_wrapper = w;
        return Value::object(w);
    });
    Object& table_proto = *i.wasm_prototypes[TableKind];
    define_accessor(in, table_proto, "length", [](Interpreter& interp, Value const& this_value, Args) -> std::optional<Value> {
        std::optional<wasm::TableInstance*> t = this_table(interp, this_value, "length");
        if (!t)
            return std::nullopt;
        return address_result(interp, (*t)->size(), (*t)->type().limits.is64);
    }, {}, Enumerable | Configurable);
    define_method(in, table_proto, "get", 1, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        std::optional<wasm::TableInstance*> t = this_table(interp, this_value, "get");
        if (!t)
            return std::nullopt;
        std::optional<std::uint64_t> index = address_value(interp, argument(args, 0), (*t)->type().limits.is64, "WebAssembly.Table.get(): index");
        if (!index)
            return std::nullopt;
        if (*index >= (*t)->size())
            return interp.throw_range_error("WebAssembly.Table.get(): index out of bounds");
        std::uint64_t slot = (*t)->get(*index);
        return to_js(interp, &slot, (*t)->type().element);
    }, idl_method);
    define_method(in, table_proto, "set", 1, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        std::optional<wasm::TableInstance*> t = this_table(interp, this_value, "set");
        if (!t)
            return std::nullopt;
        std::optional<std::uint64_t> index = address_value(interp, argument(args, 0), (*t)->type().limits.is64, "WebAssembly.Table.set(): index");
        if (!index)
            return std::nullopt;
        if (*index >= (*t)->size())
            return interp.throw_range_error("WebAssembly.Table.set(): index out of bounds");
        std::uint64_t value[2] = { 0, 0 };
        if (args.size() < 2) {
            if (!default_value(interp, (*t)->type().element, value))
                return std::nullopt;
        } else if (!to_wasm(interp, args[1], (*t)->type().element, value)) {
            return std::nullopt;
        }
        (*t)->set(*index, value[0]);
        return Value::undefined();
    }, idl_method);
    define_method(in, table_proto, "grow", 1, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        std::optional<wasm::TableInstance*> t = this_table(interp, this_value, "grow");
        if (!t)
            return std::nullopt;
        bool const is64 = (*t)->type().limits.is64;
        std::optional<std::uint64_t> delta = address_value(interp, argument(args, 0), is64, "WebAssembly.Table.grow(): delta");
        if (!delta)
            return std::nullopt;
        std::uint64_t value[2] = { 0, 0 };
        if (args.size() < 2) {
            if (!default_value(interp, (*t)->type().element, value))
                return std::nullopt;
        } else if (!to_wasm(interp, args[1], (*t)->type().element, value)) {
            return std::nullopt;
        }
        std::uint64_t const old = (*t)->grow(*delta, value[0]);
        if (old == ~std::uint64_t { 0 })
            return interp.throw_range_error("WebAssembly.Table.grow(): the table cannot grow that far");
        return address_result(interp, old, is64);
    }, idl_method);

    // --- Global ---
    define_interface(in, *ns, GlobalKind, "Global", 1, [](Interpreter& interp, Args args, Object* new_target) -> std::optional<Value> {
        Value const d = argument(args, 0);
        if (!d.is_object())
            return interp.throw_type_error("WebAssembly.Global(): argument 1 must be a global descriptor");
        Interpreter::Roots const roots(interp);
        interp.root(d);
        std::optional<Value> mutable_value = member(interp, d, "mutable");
        if (!mutable_value)
            return std::nullopt;
        bool const is_mutable = interp.to_boolean(*mutable_value);
        std::optional<Value> value_name = member(interp, d, "value");
        if (!value_name)
            return std::nullopt;
        std::optional<std::string> name = string_of(interp, *value_name);
        if (!name)
            return std::nullopt;
        std::optional<wasm::ValType> type = value_type(*name);
        if (!type || type->kind == wasm::ValKind::V128 || (type->is_ref() && wasm::heap_top(type->heap) == wasm::AbsHeap::Exn))
            return interp.throw_type_error("WebAssembly.Global(): value must be a value type JavaScript can hold");
        std::uint64_t value[2] = { 0, 0 };
        Value const v = argument(args, 1);
        bool const use_default = v.is_undefined() && !(type->is_ref() && wasm::heap_top(type->heap) == wasm::AbsHeap::Extern && args.size() >= 2);
        // A number converts first (it may run script); a reference last,
        // under the guard, with the global's allocation.
        if (!type->is_ref()) {
            if (use_default ? !default_value(interp, *type, value) : !to_wasm(interp, v, *type, value))
                return std::nullopt;
        }
        std::optional<Object*> prototype = prototype_for(interp, new_target, GlobalKind);
        if (!prototype)
            return std::nullopt;
        interp.root(Value::object(*prototype));
        Heap::NoCollect const guard(interp.heap());
        if (type->is_ref()) {
            if (use_default ? !default_value(interp, *type, value) : !to_wasm(interp, v, *type, value))
                return std::nullopt;
        }
        auto* g = interp.heap().allocate<wasm::GlobalInstance>(wasm::GlobalType { *type, is_mutable });
        g->value()[0] = value[0];
        auto* w = interp.heap().allocate<WasmWrapper>(*prototype, GlobalKind, g);
        g->js_wrapper = w;
        return Value::object(w);
    });
    Object& global_proto = *i.wasm_prototypes[GlobalKind];
    define_accessor(
        in, global_proto, "value",
        [](Interpreter& interp, Value const& this_value, Args) -> std::optional<Value> {
            std::optional<wasm::GlobalInstance*> g = this_global(interp, this_value, "value");
            if (!g)
                return std::nullopt;
            return to_js(interp, (*g)->value(), (*g)->type().type);
        },
        [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
            std::optional<wasm::GlobalInstance*> g = this_global(interp, this_value, "value");
            if (!g)
                return std::nullopt;
            if (!(*g)->type().mutable_)
                return interp.throw_type_error("WebAssembly.Global: cannot set the value of an immutable global");
            std::uint64_t value[2] = { 0, 0 };
            if (!to_wasm(interp, argument(args, 0), (*g)->type().type, value))
                return std::nullopt;
            (*g)->value()[0] = value[0];
            return Value::undefined();
        },
        Enumerable | Configurable);
    define_method(in, global_proto, "valueOf", 0, [](Interpreter& interp, Value const& this_value, Args) -> std::optional<Value> {
        std::optional<wasm::GlobalInstance*> g = this_global(interp, this_value, "valueOf");
        if (!g)
            return std::nullopt;
        return to_js(interp, (*g)->value(), (*g)->type().type);
    }, idl_method);

    // --- Tag ---
    define_interface(in, *ns, TagKind, "Tag", 1, [](Interpreter& interp, Args args, Object* new_target) -> std::optional<Value> {
        Value const d = argument(args, 0);
        if (!d.is_object())
            return interp.throw_type_error("WebAssembly.Tag(): argument 1 must be a tag type");
        Interpreter::Roots const roots(interp);
        interp.root(d);
        std::optional<Value> parameters = interp.get(d, "parameters");
        if (!parameters)
            return std::nullopt;
        if (parameters->is_undefined())
            return interp.throw_type_error("WebAssembly.Tag(): parameters is required");
        std::optional<std::vector<Value>> list = interp.iterable_to_list(*parameters);
        if (!list)
            return std::nullopt;
        for (Value const& p : *list)
            interp.root(p);
        std::vector<wasm::ValType> types;
        for (Value const& p : *list) {
            std::optional<std::string> name = string_of(interp, p);
            if (!name)
                return std::nullopt;
            std::optional<wasm::ValType> t = value_type(*name);
            if (!t)
                return interp.throw_type_error("WebAssembly.Tag(): \"" + *name + "\" is not a value type");
            types.push_back(*t);
        }
        std::optional<Object*> prototype = prototype_for(interp, new_target, TagKind);
        if (!prototype)
            return std::nullopt;
        Heap::NoCollect const guard(interp.heap());
        auto* tag = interp.heap().allocate<wasm::TagInstance>(wasm::function_type(std::move(types), {}));
        auto* w = interp.heap().allocate<WasmWrapper>(*prototype, TagKind, tag);
        tag->js_wrapper = w;
        return Value::object(w);
    });

    // --- Exception ---
    define_interface(in, *ns, ExceptionKind, "Exception", 2, [](Interpreter& interp, Args args, Object* new_target) -> std::optional<Value> {
        WasmWrapper* tag_object = as_wrapper(argument(args, 0), TagKind);
        if (tag_object == nullptr)
            return interp.throw_type_error("WebAssembly.Exception(): argument 1 must be a WebAssembly.Tag");
        auto* tag = static_cast<wasm::TagInstance*>(tag_object->object);
        if (tag == machine_of(interp).js_tag)
            return interp.throw_type_error("WebAssembly.Exception(): the JS tag cannot be used to make an exception");
        Interpreter::Roots const roots(interp);
        interp.root(argument(args, 0));
        std::optional<std::vector<Value>> payload = interp.iterable_to_list(argument(args, 1));
        if (!payload)
            return std::nullopt;
        for (Value const& p : *payload)
            interp.root(p);
        wasm::TypeDef const& type = wasm::TypeRegistry::the().get(tag->type_id());
        if (payload->size() != type.params.size())
            return interp.throw_type_error("WebAssembly.Exception(): the payload's length does not match the tag");
        std::vector<std::uint64_t> slots(type.param_slots, 0);
        std::size_t slot = 0;
        for (std::size_t k = 0; k < type.params.size(); ++k) {
            if (!type.params[k].is_ref() && !to_wasm(interp, (*payload)[k], type.params[k], &slots[slot]))
                return std::nullopt;
            slot += type.params[k].slots();
        }
        Value const options = argument(args, 2);
        bool trace_stack = false;
        if (options.is_object()) {
            std::optional<Value> t = interp.get(options, "traceStack");
            if (!t)
                return std::nullopt;
            trace_stack = interp.to_boolean(*t);
        }
        std::optional<Object*> prototype = prototype_for(interp, new_target, ExceptionKind);
        if (!prototype)
            return std::nullopt;
        Heap::NoCollect const guard(interp.heap());
        slot = 0;
        for (std::size_t k = 0; k < type.params.size(); ++k) {
            if (type.params[k].is_ref() && !to_wasm(interp, (*payload)[k], type.params[k], &slots[slot]))
                return std::nullopt;
            slot += type.params[k].slots();
        }
        auto* e = interp.heap().allocate<wasm::ExceptionInstance>(tag, std::move(slots));
        auto* w = interp.heap().allocate<WasmWrapper>(*prototype, ExceptionKind, e);
        e->js_wrapper = w;
        if (trace_stack)
            w->put(interp.key("stack"), Value::string(interp.heap().string(interp.stack_text(Value::object(w)))), Writable | Configurable);
        return Value::object(w);
    });
    Object& exception_proto = *i.wasm_prototypes[ExceptionKind];
    define_method(in, exception_proto, "getArg", 2, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        WasmWrapper* self = as_wrapper(this_value, ExceptionKind);
        if (self == nullptr)
            return interp.throw_type_error("WebAssembly.Exception.prototype.getArg called on an object that is not a WebAssembly.Exception");
        WasmWrapper* tag_object = as_wrapper(argument(args, 0), TagKind);
        if (tag_object == nullptr)
            return interp.throw_type_error("WebAssembly.Exception.getArg(): argument 1 must be a WebAssembly.Tag");
        std::optional<double> number = interp.to_number(argument(args, 1));
        if (!number)
            return std::nullopt;
        // WebIDL's unsigned long: ToUint32.
        std::optional<double> const index = static_cast<double>(static_cast<std::uint32_t>(Interpreter::double_to_int32(*number)));
        auto* e = static_cast<wasm::ExceptionInstance*>(self->object);
        if (e->tag() != tag_object->object)
            return interp.throw_type_error("WebAssembly.Exception.getArg(): the tag does not match the exception's");
        wasm::TypeDef const& type = wasm::TypeRegistry::the().get(e->tag()->type_id());
        if (*index >= static_cast<double>(type.params.size()))
            return interp.throw_range_error("WebAssembly.Exception.getArg(): index out of range");
        std::size_t slot = 0;
        for (std::size_t k = 0; k < static_cast<std::size_t>(*index); ++k)
            slot += type.params[k].slots();
        if (e->tag() == machine_of(interp).js_tag && !e->js_value.is_empty())
            return e->js_value;
        return to_js(interp, e->payload().data() + slot, type.params[static_cast<std::size_t>(*index)]);
    }, idl_method);
    define_accessor(in, exception_proto, "stack", [](Interpreter& interp, Value const& this_value, Args) -> std::optional<Value> {
        WasmWrapper* self = as_wrapper(this_value, ExceptionKind);
        if (self == nullptr)
            return interp.throw_type_error("WebAssembly.Exception.prototype.stack called on an object that is not a WebAssembly.Exception");
        return Value::undefined();
    }, {}, Enumerable | Configurable);
    define_method(in, exception_proto, "is", 1, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        WasmWrapper* self = as_wrapper(this_value, ExceptionKind);
        if (self == nullptr)
            return interp.throw_type_error("WebAssembly.Exception.prototype.is called on an object that is not a WebAssembly.Exception");
        WasmWrapper* tag_object = as_wrapper(argument(args, 0), TagKind);
        if (tag_object == nullptr)
            return interp.throw_type_error("WebAssembly.Exception.is(): argument 1 must be a WebAssembly.Tag");
        return Value::boolean(static_cast<wasm::ExceptionInstance*>(self->object)->tag() == tag_object->object);
    }, idl_method);

    // --- JSTag ---
    i.wasm_js_tag = wrap_object(in, TagKind, js_tag(in)).as_object();
    ns->put(in.key("JSTag"), Value::object(i.wasm_js_tag), Enumerable | Configurable);
    // A JSTag object of this realm, made at first use of the machine's tag.
    if (Object* existing = static_cast<Object*>(js_tag(in)->js_wrapper); existing != i.wasm_js_tag)
        i.wasm_js_tag = existing;

    // --- The namespace's operations ---
    define_method(in, *ns, "validate", 1, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        if (args.empty())
            return interp.throw_type_error("WebAssembly.validate(): argument 1 must be a buffer source");
        std::optional<std::vector<std::uint8_t>> bytes = buffer_source(interp, args[0]);
        if (!bytes)
            return std::nullopt;
        std::optional<CompileOptions> options = compile_options(interp, argument(args, 1));
        if (!options)
            return std::nullopt;
        auto module = wasm::compile(*bytes);
        return Value::boolean(module != nullptr && !check_builtin_imports(*module, *options));
    }, idl_method);
    define_method(in, *ns, "compile", 1, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        if (args.empty()) {
            interp.throw_type_error("WebAssembly.compile(): argument 1 must be a buffer source");
            return settled_promise(interp, std::nullopt);
        }
        return compile_promise(interp, args[0], argument(args, 1));
    }, idl_method);
    define_method(in, *ns, "instantiate", 1, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        return instantiate_promise(interp, argument(args, 0), argument(args, 1), argument(args, 2));
    }, idl_method);

    // --- JS Promise Integration ---
    define_interface(in, *ns, SuspendingKind, "Suspending", 1, [](Interpreter& interp, Args args, Object* new_target) -> std::optional<Value> {
        Value const target = argument(args, 0);
        if (!Interpreter::is_callable(target))
            return interp.throw_type_error("WebAssembly.Suspending(): argument 1 must be a function");
        std::optional<Object*> prototype = prototype_for(interp, new_target, SuspendingKind);
        if (!prototype)
            return std::nullopt;
        return Value::object(interp.heap().allocate<WasmSuspendingObject>(*prototype, target));
    });
    define_method(in, *ns, "promising", 1, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        Value const f = argument(args, 0);
        auto* exported = f.is_object() ? dynamic_cast<WasmExportedFunction*>(f.as_object()) : nullptr;
        if (exported == nullptr)
            return interp.throw_type_error("WebAssembly.promising(): argument 1 must be a WebAssembly exported function");
        wasm::TypeDef const& type = wasm::TypeRegistry::the().get(exported->function->type_id());
        return Value::object(interp.new_closure("", static_cast<int>(type.params.size()), { f },
            [](Interpreter& in2, ClosureFunction& self, Value const&, Args call_args) -> std::optional<Value> {
                Interpreter::Roots const roots(in2);
                std::optional<PromiseCapability> cap = new_promise_capability(in2, Value::object(in2.intrinsics().promise_constructor));
                if (!cap)
                    return std::nullopt;
                in2.root(cap->promise);
                in2.root(cap->resolve);
                in2.root(cap->reject);
                auto* fn = static_cast<WasmExportedFunction*>(self.slot(0).as_object());
                std::vector<std::uint64_t> results;
                std::optional<wasm::Machine::Outcome> outcome = invoke(in2, *fn->function, call_args, results, true);
                if (!outcome) {
                    Value const error = in2.take_exception();
                    in2.root(error);
                    in2.call(cap->reject, Value::undefined(), std::span(&error, 1));
                } else {
                    settle_promising(in2, *fn->function, *outcome, results, cap->resolve, cap->reject);
                }
                return cap->promise;
            }));
    }, idl_method);
}

} // namespace


Value webassembly_compile_bytes(Interpreter& in, Value const& buffer, Value const& options) { return compile_promise(in, buffer, options); }

std::optional<Value> webassembly_compile_options(Interpreter& in, Value const& options)
{
    // Read now (the streaming operations convert their arguments at the
    // call), kept as a plain dictionary that reading again runs no script.
    std::optional<CompileOptions> read = compile_options(in, options);
    if (!read)
        return std::nullopt;
    Interpreter::Roots const roots(in);
    Object* out = in.new_object();
    in.root(Value::object(out));
    std::vector<Value> names;
    if (read->js_string)
        names.push_back(Value::string(in.atom("js-string")));
    if (read->duplicate) { // kept so that the compile still refuses it
        names.push_back(Value::string(in.atom("duplicate")));
        names.push_back(Value::string(in.atom("duplicate")));
    }
    out->put(in.key("builtins"), Value::object(in.new_array(names)), default_attributes);
    if (read->string_constants)
        out->put(in.key("importedStringConstants"), Value::string(in.heap().string(std::string_view(*read->string_constants))), default_attributes);
    return Value::object(out);
}

std::shared_ptr<void const> webassembly_module_of(Value const& value)
{
    WasmModuleObject* m = as_module(value);
    if (m == nullptr)
        return nullptr;
    return m->module;
}

bool is_webassembly_memory(Value const& value)
{
    return as_wrapper(value, MemoryKind) != nullptr;
}

std::optional<WasmSharedMemory> webassembly_shared_memory_of(Value const& value)
{
    auto* w = as_wrapper(value, MemoryKind);
    if (w == nullptr)
        return std::nullopt;
    auto const* memory = static_cast<wasm::MemoryInstance const*>(w->object);
    if (!memory->shared_block())
        return std::nullopt;
    WasmSharedMemory out;
    out.block = memory->shared_block();
    out.max_pages = memory->type().limits.max.value_or(0);
    out.is64 = memory->type().limits.is64;
    out.page_size_log2 = static_cast<std::uint8_t>(memory->type().limits.page_size_log2);
    return out;
}

Value webassembly_memory_object(Interpreter& in, WasmSharedMemory const& shared)
{
    if (in.intrinsics().wasm_prototypes[MemoryKind] == nullptr)
        make_webassembly(*in.global(), in.key("WebAssembly"), *in.current_realm());
    wasm::MemoryType type;
    type.limits.page_size_log2 = shared.page_size_log2;
    type.limits.min = (std::uint64_t { shared.block->length() }) >> shared.page_size_log2;
    type.limits.max = shared.max_pages;
    type.limits.is64 = shared.is64;
    type.limits.shared = true;
    Heap::NoCollect const guard(in.heap());
    auto* memory = in.heap().allocate<wasm::MemoryInstance>(type, shared.block);
    auto* w = in.heap().allocate<WasmWrapper>(prototype_of(in, MemoryKind), MemoryKind, memory);
    memory->js_wrapper = w;
    return Value::object(w);
}

Value webassembly_module_object(Interpreter& in, std::shared_ptr<void const> const& module)
{
    if (in.intrinsics().wasm_prototypes[ModuleKind] == nullptr)
        make_webassembly(*in.global(), in.key("WebAssembly"), *in.current_realm());
    return Value::object(in.heap().allocate<WasmModuleObject>(prototype_of(in, ModuleKind), std::static_pointer_cast<wasm::Module const>(module)));
}

std::optional<Value> webassembly_instantiate_bytes(Interpreter& in, Value const& buffer, Value const& import_object, Value const& options)
{
    return instantiate_promise(in, buffer, import_object, options);
}

} // namespace sashfold::js
