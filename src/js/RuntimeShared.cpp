// SharedArrayBuffer (§25.2) and Atomics (§25.4). A SharedArrayBuffer is an
// ArrayBufferObject flagged shared: never detached, growable but never
// shrunk, refused by ArrayBuffer's own methods. Atomics' operations are
// sequentially consistent (std::atomic_ref) on any integer typed array, and
// wait/notify go through the process's waiter list (js/Waiters.h), the one
// WebAssembly's atomic instructions use too. Both globals are made at their
// first touch.

#include "js/Runtime.h"

#include "js/BigInteger.h"
#include "js/Waiters.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>

namespace sashfold::js {

namespace {

using Args = std::span<Value const>;

std::optional<ArrayBufferObject*> this_shared_buffer(Interpreter& in, Value const& this_value, std::string_view method)
{
    if (!this_value.is_object() || this_value.as_object()->class_id() != Object::Class::ArrayBuffer
        || !static_cast<ArrayBufferObject*>(this_value.as_object())->is_shared())
        return in.throw_type_error("Method SharedArrayBuffer.prototype." + std::string(method) + " called on incompatible receiver " + in.describe(this_value));
    return static_cast<ArrayBufferObject*>(this_value.as_object());
}

void build_shared_array_buffer(Interpreter& in);
void build_atomics(Interpreter& in);

Value make_shared_array_buffer(Object&, PropertyKey const&, RealmRecord& realm)
{
    Interpreter& in = *realm.interpreter;
    Interpreter::RealmScope const scope(in, &realm);
    if (in.intrinsics().shared_array_buffer_constructor == nullptr)
        build_shared_array_buffer(in);
    return Value::object(in.intrinsics().shared_array_buffer_constructor);
}

Value make_atomics(Object&, PropertyKey const&, RealmRecord& realm)
{
    Interpreter& in = *realm.interpreter;
    Interpreter::RealmScope const scope(in, &realm);
    if (in.intrinsics().atomics == nullptr)
        build_atomics(in);
    return Value::object(in.intrinsics().atomics);
}

// AllocateSharedArrayBuffer (§25.2.2.1).
std::optional<ArrayBufferObject*> allocate_shared(Interpreter& in, Object* new_target, double byte_length, std::optional<double> max_byte_length)
{
    if (max_byte_length && byte_length > *max_byte_length)
        return in.throw_range_error("SharedArrayBuffer byteLength exceeds its maxByteLength");
    Interpreter::Roots const roots(in);
    if (new_target != nullptr)
        in.root(Value::object(new_target));
    std::optional<Object*> prototype = in.get_prototype_from_constructor(new_target, &Intrinsics::shared_array_buffer_prototype);
    if (!prototype)
        return std::nullopt;
    if (*prototype == nullptr) {
        // new.target's realm has not made its SharedArrayBuffer yet.
        std::optional<RealmRecord*> realm = in.get_function_realm(*new_target);
        if (!realm)
            return std::nullopt;
        make_shared_array_buffer(*in.global(), in.key("SharedArrayBuffer"), **realm);
        prototype = (*realm)->intrinsics.shared_array_buffer_prototype;
    }
    in.root(Value::object(*prototype));
    constexpr double most = 2147483648.0; // the engine's allocation ceiling, as ArrayBuffer's
    if (byte_length > most || (max_byte_length && *max_byte_length > most))
        return in.throw_range_error("Array buffer allocation failed");
    std::optional<std::size_t> maximum;
    if (max_byte_length)
        maximum = static_cast<std::size_t>(*max_byte_length);
    std::shared_ptr<SharedBlock> block = SharedBlock::make(static_cast<std::size_t>(byte_length), maximum);
    if (!block)
        return in.throw_range_error("Array buffer allocation failed");
    auto* buffer = in.heap().allocate<ArrayBufferObject>(*prototype, 0, std::nullopt);
    buffer->set_shared_block(std::move(block));
    return buffer;
}

void build_shared_array_buffer(Interpreter& in)
{
    Intrinsics& i = in.intrinsics();
    WellKnownAtoms const& atoms = in.atoms();
    Heap::NoCollect const guard(in.heap());
    i.shared_array_buffer_prototype = in.new_object();
    Object& prototype = *i.shared_array_buffer_prototype;
    NativeFunction* constructor = in.new_native(
        "SharedArrayBuffer", 1,
        [](Interpreter& interp, Value const&, Args) -> std::optional<Value> {
            return interp.throw_type_error("Constructor SharedArrayBuffer requires 'new'");
        },
        [](Interpreter& interp, Args args, Object* new_target) -> std::optional<Value> {
            Interpreter::Roots const roots(interp);
            if (new_target != nullptr)
                interp.root(Value::object(new_target));
            Value const options = argument(args, 1);
            interp.root(options);
            std::optional<double> const byte_length = interp.to_index(argument(args, 0), "Invalid array buffer length");
            if (!byte_length)
                return std::nullopt;
            std::optional<double> max_byte_length;
            if (options.is_object()) {
                std::optional<Value> const requested = interp.get(*options.as_object(), interp.key("maxByteLength"));
                if (!requested)
                    return std::nullopt;
                if (!requested->is_undefined()) {
                    std::optional<double> const maximum = interp.to_index(*requested);
                    if (!maximum)
                        return std::nullopt;
                    max_byte_length = *maximum;
                }
            }
            std::optional<ArrayBufferObject*> buffer = allocate_shared(interp, new_target, *byte_length, max_byte_length);
            if (!buffer)
                return std::nullopt;
            return Value::object(*buffer);
        });
    constructor->put(PropertyKey::atom(atoms.prototype), Value::object(&prototype), frozen_attributes);
    prototype.put(PropertyKey::atom(atoms.constructor), Value::object(constructor), builtin_attributes);
    prototype.put(PropertyKey::symbol(atoms.symbol_to_string_tag), Value::string(in.atom("SharedArrayBuffer")), Configurable);
    i.shared_array_buffer_constructor = constructor;
    NativeFunction* species = in.new_native("get [Symbol.species]", 0, [](Interpreter&, Value const& this_value, Args) -> std::optional<Value> {
        return this_value;
    });
    constructor->put_accessor(PropertyKey::symbol(atoms.symbol_species), species, nullptr, Configurable);

    define_accessor(in, prototype, "byteLength", [](Interpreter& interp, Value const& this_value, Args) -> std::optional<Value> {
        std::optional<ArrayBufferObject*> b = this_shared_buffer(interp, this_value, "byteLength");
        if (!b)
            return std::nullopt;
        return Value::number(static_cast<double>((*b)->byte_length()));
    });
    define_accessor(in, prototype, "growable", [](Interpreter& interp, Value const& this_value, Args) -> std::optional<Value> {
        std::optional<ArrayBufferObject*> b = this_shared_buffer(interp, this_value, "growable");
        if (!b)
            return std::nullopt;
        return Value::boolean((*b)->is_resizable());
    });
    define_accessor(in, prototype, "maxByteLength", [](Interpreter& interp, Value const& this_value, Args) -> std::optional<Value> {
        std::optional<ArrayBufferObject*> b = this_shared_buffer(interp, this_value, "maxByteLength");
        if (!b)
            return std::nullopt;
        if ((*b)->is_resizable())
            return Value::number(static_cast<double>(*(*b)->max_byte_length()));
        return Value::number(static_cast<double>((*b)->byte_length()));
    });
    define_method(in, prototype, "grow", 1, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        // §25.2.5.3.
        std::optional<ArrayBufferObject*> b = this_shared_buffer(interp, this_value, "grow");
        if (!b)
            return std::nullopt;
        if (!(*b)->is_resizable())
            return interp.throw_type_error("SharedArrayBuffer.prototype.grow called on a fixed-length SharedArrayBuffer");
        Interpreter::Roots const roots(interp);
        interp.root(this_value);
        std::optional<double> const length = interp.to_index(argument(args, 0));
        if (!length)
            return std::nullopt;
        if (*length > static_cast<double>(*(*b)->max_byte_length()))
            return interp.throw_range_error("SharedArrayBuffer.prototype.grow: the new length exceeds the maxByteLength");
        if (*length < static_cast<double>((*b)->byte_length()))
            return interp.throw_range_error("SharedArrayBuffer.prototype.grow: a SharedArrayBuffer cannot shrink");
        if (!(*b)->resize(static_cast<std::size_t>(*length)))
            return interp.throw_range_error("SharedArrayBuffer.prototype.grow: the buffer cannot grow to that length");
        return Value::undefined();
    });
    define_method(in, prototype, "slice", 2, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        // §25.2.5.6.
        std::optional<ArrayBufferObject*> found = this_shared_buffer(interp, this_value, "slice");
        if (!found)
            return std::nullopt;
        ArrayBufferObject& source = **found;
        Interpreter::Roots const roots(interp);
        interp.root(this_value);
        double const length = static_cast<double>(source.byte_length());
        auto relative = [&](Value const& v, double fallback) -> std::optional<double> {
            if (v.is_undefined())
                return fallback;
            std::optional<double> r = interp.to_integer_or_infinity(v);
            if (!r)
                return std::nullopt;
            if (*r < 0)
                return std::max(length + *r, 0.0);
            return std::min(*r, length);
        };
        std::optional<double> const first = relative(argument(args, 0), 0);
        if (!first)
            return std::nullopt;
        std::optional<double> const last = relative(argument(args, 1), length);
        if (!last)
            return std::nullopt;
        double const new_length = std::max(*last - *first, 0.0);
        std::optional<Value> const ctor = interp.species_constructor(source, interp.intrinsics().shared_array_buffer_constructor);
        if (!ctor)
            return std::nullopt;
        interp.root(*ctor);
        Value const arguments[1] = { Value::number(new_length) };
        std::optional<Value> const made = interp.construct(*ctor, arguments);
        if (!made)
            return std::nullopt;
        if (!made->is_object() || made->as_object()->class_id() != Object::Class::ArrayBuffer
            || !static_cast<ArrayBufferObject*>(made->as_object())->is_shared())
            return interp.throw_type_error("SharedArrayBuffer species constructor did not return a SharedArrayBuffer");
        auto& target = *static_cast<ArrayBufferObject*>(made->as_object());
        if (&target == &source)
            return interp.throw_type_error("SharedArrayBuffer species constructor returned the same buffer");
        if (static_cast<double>(target.byte_length()) < new_length)
            return interp.throw_type_error("SharedArrayBuffer species constructor returned a buffer too small");
        if (new_length > 0)
            std::memcpy(target.data(), source.data() + static_cast<std::size_t>(*first), static_cast<std::size_t>(new_length));
        return *made;
    });
}

// --- Atomics -------------------------------------------------------------------

bool is_integer_kind(ElementType t)
{
    switch (t) {
    case ElementType::Int8:
    case ElementType::Uint8:
    case ElementType::Int16:
    case ElementType::Uint16:
    case ElementType::Int32:
    case ElementType::Uint32:
    case ElementType::BigInt64:
    case ElementType::BigUint64:
        return true;
    default:
        return false;
    }
}

// ValidateIntegerTypedArray (§25.4.3.1), then ValidateAtomicAccess (§25.4.3.2).
std::optional<TypedArrayObject*> integer_array(Interpreter& in, Value const& v, bool waitable)
{
    std::optional<TypedArrayObject*> t = validate_typed_array(in, v, "Atomics");
    if (!t)
        return std::nullopt;
    ElementType const kind = (*t)->element_type();
    if (waitable ? !(kind == ElementType::Int32 || kind == ElementType::BigInt64) : !is_integer_kind(kind)) {
        in.throw_type_error(waitable ? "Atomics.wait and notify take an Int32Array or a BigInt64Array" : "Atomics operations take an integer typed array");
        return std::nullopt;
    }
    return t;
}

std::optional<std::size_t> atomic_index(Interpreter& in, TypedArrayObject& t, Value const& index)
{
    // The length is read before the index is coerced (which may shrink it).
    std::size_t const length = t.length();
    std::optional<double> const i = in.to_index(index, "Invalid atomic access index");
    if (!i)
        return std::nullopt;
    if (*i >= static_cast<double>(length)) {
        in.throw_range_error("Invalid atomic access index");
        return std::nullopt;
    }
    return static_cast<std::size_t>(*i);
}

std::uint8_t* element_at(TypedArrayObject& t, std::size_t index)
{
    return t.buffer()->data() + t.byte_offset() + index * t.element_size();
}

// The operand as the element's raw bits, and as the value the operation
// answers for a store (ToIntegerOrInfinity, or the BigInt).
struct Operand {
    std::uint64_t bits = 0;
    Value value;
};

std::optional<Operand> operand(Interpreter& in, ElementType kind, Value const& v)
{
    Operand out;
    if (kind == ElementType::BigInt64 || kind == ElementType::BigUint64) {
        std::optional<BigInt*> b = in.to_bigint(v);
        if (!b)
            return std::nullopt;
        out.bits = (*b)->value().to_uint64_wrapping();
        out.value = Value::bigint(*b);
        return out;
    }
    std::optional<double> d = in.to_integer_or_infinity(v);
    if (!d)
        return std::nullopt;
    double const n = *d == 0 ? 0.0 : *d; // -0 is +0
    out.value = Value::number(n);
    // The modular conversion of ToInt32/ToUint32 and their narrower kin.
    std::int64_t const wrapped = std::isfinite(n) ? static_cast<std::int64_t>(static_cast<std::uint32_t>(Interpreter::double_to_int32(n))) : 0;
    out.bits = static_cast<std::uint64_t>(wrapped);
    return out;
}

Value result_value(Interpreter& in, ElementType kind, std::uint64_t bits)
{
    switch (kind) {
    case ElementType::Int8:
        return Value::number(static_cast<std::int8_t>(bits));
    case ElementType::Uint8:
        return Value::number(static_cast<std::uint8_t>(bits));
    case ElementType::Int16:
        return Value::number(static_cast<std::int16_t>(bits));
    case ElementType::Uint16:
        return Value::number(static_cast<std::uint16_t>(bits));
    case ElementType::Int32:
        return Value::number(static_cast<std::int32_t>(bits));
    case ElementType::Uint32:
        return Value::number(static_cast<std::uint32_t>(bits));
    case ElementType::BigInt64:
        return Value::bigint(in.heap().bigint(BigInteger::from_int64(static_cast<std::int64_t>(bits))));
    default:
        return Value::bigint(in.heap().bigint(BigInteger::from_uint64(bits)));
    }
}

enum class Rmw : std::uint8_t { Add, Sub, And, Or, Xor, Exchange, Load, Store };

template<typename T>
std::uint64_t apply(std::uint8_t* p, Rmw op, std::uint64_t value)
{
    std::atomic_ref<T> a(*reinterpret_cast<T*>(p));
    T const v = static_cast<T>(value);
    switch (op) {
    case Rmw::Add:
        return static_cast<std::uint64_t>(a.fetch_add(v));
    case Rmw::Sub:
        return static_cast<std::uint64_t>(a.fetch_sub(v));
    case Rmw::And:
        return static_cast<std::uint64_t>(a.fetch_and(v));
    case Rmw::Or:
        return static_cast<std::uint64_t>(a.fetch_or(v));
    case Rmw::Xor:
        return static_cast<std::uint64_t>(a.fetch_xor(v));
    case Rmw::Exchange:
        return static_cast<std::uint64_t>(a.exchange(v));
    case Rmw::Load:
        return static_cast<std::uint64_t>(a.load());
    case Rmw::Store:
        a.store(v);
        return value;
    }
    return 0;
}

std::uint64_t apply_sized(std::uint8_t* p, std::size_t size, Rmw op, std::uint64_t value)
{
    switch (size) {
    case 1:
        return apply<std::uint8_t>(p, op, value);
    case 2:
        return apply<std::uint16_t>(p, op, value);
    case 4:
        return apply<std::uint32_t>(p, op, value);
    default:
        return apply<std::uint64_t>(p, op, value);
    }
}

// AtomicReadModifyWrite (§25.4.3.17) and its load/store kin.
std::optional<Value> read_modify_write(Interpreter& in, Args args, Rmw op)
{
    Interpreter::Roots const roots(in);
    for (Value const& a : args)
        in.root(a);
    std::optional<TypedArrayObject*> t = integer_array(in, argument(args, 0), false);
    if (!t)
        return std::nullopt;
    std::optional<std::size_t> index = atomic_index(in, **t, argument(args, 1));
    if (!index)
        return std::nullopt;
    Operand v;
    if (op != Rmw::Load) {
        std::optional<Operand> o = operand(in, (*t)->element_type(), argument(args, 2));
        if (!o)
            return std::nullopt;
        v = *o;
        in.root(v.value);
    }
    // Revalidate: the conversion may have detached or shrunk the buffer.
    if ((*t)->is_out_of_bounds() || *index >= (*t)->length())
        return in.throw_type_error("Atomics: the typed array was detached or shrunk");
    std::uint64_t const old = apply_sized(element_at(**t, *index), (*t)->element_size(), op, v.bits);
    if (op == Rmw::Store)
        return v.value;
    return result_value(in, (*t)->element_type(), old);
}

// Atomics.waitAsync's waits of one interpreter: each promise's resolve
// function held (traced) until a notify or the time settles it.
struct AsyncWaits final : RootProvider {
    explicit AsyncWaits(Heap& heap)
        : m_heap(heap)
    {
        m_heap.add_root_provider(this);
    }
    ~AsyncWaits() override { m_heap.remove_root_provider(this); }
    AsyncWaits(AsyncWaits const&) = delete;
    AsyncWaits& operator=(AsyncWaits const&) = delete;
    struct Pending {
        std::shared_ptr<waiters::AsyncWait> wait;
        Value resolve;
        std::chrono::steady_clock::time_point deadline;
        bool forever = false;
    };
    std::vector<Pending> pending;
    void trace_roots(Tracer& t) override
    {
        for (Pending const& p : pending)
            t.visit(p.resolve);
    }

private:
    Heap& m_heap;
};

AsyncWaits& async_waits_of(Interpreter& in)
{
    if (!in.async_waits)
        in.async_waits = std::make_unique<AsyncWaits>(in.heap());
    return static_cast<AsyncWaits&>(*in.async_waits);
}

Value wait_result(Interpreter& in, bool async, Value value)
{
    Interpreter::Roots const roots(in);
    in.root(value);
    Object* result = in.new_object();
    in.root(Value::object(result));
    in.create_data_property(*result, in.key("async"), Value::boolean(async));
    in.create_data_property(*result, in.key("value"), value);
    return Value::object(result);
}

void build_atomics(Interpreter& in)
{
    Heap::NoCollect const guard(in.heap());
    Object* atomics = in.new_object();
    in.intrinsics().atomics = atomics;
    atomics->put(PropertyKey::symbol(in.atoms().symbol_to_string_tag), Value::string(in.atom("Atomics")), Configurable);
    define_method(in, *atomics, "add", 3, [](Interpreter& interp, Value const&, Args args) { return read_modify_write(interp, args, Rmw::Add); });
    define_method(in, *atomics, "sub", 3, [](Interpreter& interp, Value const&, Args args) { return read_modify_write(interp, args, Rmw::Sub); });
    define_method(in, *atomics, "and", 3, [](Interpreter& interp, Value const&, Args args) { return read_modify_write(interp, args, Rmw::And); });
    define_method(in, *atomics, "or", 3, [](Interpreter& interp, Value const&, Args args) { return read_modify_write(interp, args, Rmw::Or); });
    define_method(in, *atomics, "xor", 3, [](Interpreter& interp, Value const&, Args args) { return read_modify_write(interp, args, Rmw::Xor); });
    define_method(in, *atomics, "exchange", 3, [](Interpreter& interp, Value const&, Args args) { return read_modify_write(interp, args, Rmw::Exchange); });
    define_method(in, *atomics, "load", 2, [](Interpreter& interp, Value const&, Args args) { return read_modify_write(interp, args, Rmw::Load); });
    define_method(in, *atomics, "store", 3, [](Interpreter& interp, Value const&, Args args) { return read_modify_write(interp, args, Rmw::Store); });
    define_method(in, *atomics, "compareExchange", 4, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        // §25.4.5.
        Interpreter::Roots const roots(interp);
        for (Value const& a : args)
            interp.root(a);
        std::optional<TypedArrayObject*> t = integer_array(interp, argument(args, 0), false);
        if (!t)
            return std::nullopt;
        std::optional<std::size_t> index = atomic_index(interp, **t, argument(args, 1));
        if (!index)
            return std::nullopt;
        ElementType const kind = (*t)->element_type();
        std::optional<Operand> expected = operand(interp, kind, argument(args, 2));
        if (!expected)
            return std::nullopt;
        interp.root(expected->value);
        std::optional<Operand> replacement = operand(interp, kind, argument(args, 3));
        if (!replacement)
            return std::nullopt;
        if ((*t)->is_out_of_bounds() || *index >= (*t)->length())
            return interp.throw_type_error("Atomics: the typed array was detached or shrunk");
        std::uint8_t* p = element_at(**t, *index);
        std::uint64_t old = 0;
        switch ((*t)->element_size()) {
        case 1: {
            auto e = static_cast<std::uint8_t>(expected->bits);
            std::atomic_ref<std::uint8_t>(*p).compare_exchange_strong(e, static_cast<std::uint8_t>(replacement->bits));
            old = e;
            break;
        }
        case 2: {
            auto e = static_cast<std::uint16_t>(expected->bits);
            std::atomic_ref<std::uint16_t>(*reinterpret_cast<std::uint16_t*>(p)).compare_exchange_strong(e, static_cast<std::uint16_t>(replacement->bits));
            old = e;
            break;
        }
        case 4: {
            auto e = static_cast<std::uint32_t>(expected->bits);
            std::atomic_ref<std::uint32_t>(*reinterpret_cast<std::uint32_t*>(p)).compare_exchange_strong(e, static_cast<std::uint32_t>(replacement->bits));
            old = e;
            break;
        }
        default: {
            std::uint64_t e = expected->bits;
            std::atomic_ref<std::uint64_t>(*reinterpret_cast<std::uint64_t*>(p)).compare_exchange_strong(e, replacement->bits);
            old = e;
            break;
        }
        }
        return result_value(interp, kind, old);
    });
    define_method(in, *atomics, "isLockFree", 1, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        std::optional<double> n = interp.to_integer_or_infinity(argument(args, 0));
        if (!n)
            return std::nullopt;
        return Value::boolean(*n == 1 || *n == 2 || *n == 4 || *n == 8);
    });
    define_method(in, *atomics, "pause", 0, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        // ES2025 Atomics.pause: an optional integral Number, a hint only.
        Value const n = argument(args, 0);
        if (!n.is_undefined() && !(n.is_number() && std::isfinite(n.as_number()) && std::trunc(n.as_number()) == n.as_number()))
            return interp.throw_type_error("Atomics.pause takes an integral Number");
        return Value::undefined();
    });
    define_method(in, *atomics, "wait", 4, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        // DoWait (§25.4.3.14), synchronous.
        Interpreter::Roots const roots(interp);
        for (Value const& a : args)
            interp.root(a);
        std::optional<TypedArrayObject*> t = integer_array(interp, argument(args, 0), true);
        if (!t)
            return std::nullopt;
        if (!(*t)->buffer()->is_shared())
            return interp.throw_type_error("Atomics.wait takes a typed array over a SharedArrayBuffer");
        std::optional<std::size_t> index = atomic_index(interp, **t, argument(args, 1));
        if (!index)
            return std::nullopt;
        ElementType const kind = (*t)->element_type();
        std::optional<Operand> expected = operand(interp, kind, argument(args, 2));
        if (!expected)
            return std::nullopt;
        std::optional<double> q = interp.to_number(argument(args, 3));
        if (!q)
            return std::nullopt;
        double const timeout = std::isnan(*q) ? std::numeric_limits<double>::infinity() : std::max(*q, 0.0);
        if (!interp.can_block)
            return interp.throw_type_error("Atomics.wait cannot be called in this context");
        std::uint8_t* p = element_at(**t, *index);
        bool const wide = kind == ElementType::BigInt64;
        std::uint64_t const want = expected->bits;
        waiters::WaitResult const r = waiters::wait(
            p,
            [&] {
                return wide ? std::atomic_ref<std::uint64_t>(*reinterpret_cast<std::uint64_t*>(p)).load() == want
                            : std::atomic_ref<std::uint32_t>(*reinterpret_cast<std::uint32_t*>(p)).load() == static_cast<std::uint32_t>(want);
            },
            timeout);
        char const* const text = r == waiters::WaitResult::NotEqual ? "not-equal" : r == waiters::WaitResult::Ok ? "ok" : "timed-out";
        return Value::string(interp.atom(text));
    });
    define_method(in, *atomics, "waitAsync", 4, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        // DoWait (§25.4.3.14), asynchronous.
        Interpreter::Roots const roots(interp);
        for (Value const& a : args)
            interp.root(a);
        std::optional<TypedArrayObject*> t = integer_array(interp, argument(args, 0), true);
        if (!t)
            return std::nullopt;
        if (!(*t)->buffer()->is_shared())
            return interp.throw_type_error("Atomics.waitAsync takes a typed array over a SharedArrayBuffer");
        std::optional<std::size_t> index = atomic_index(interp, **t, argument(args, 1));
        if (!index)
            return std::nullopt;
        ElementType const kind = (*t)->element_type();
        std::optional<Operand> expected = operand(interp, kind, argument(args, 2));
        if (!expected)
            return std::nullopt;
        std::optional<double> q = interp.to_number(argument(args, 3));
        if (!q)
            return std::nullopt;
        double const timeout = std::isnan(*q) ? std::numeric_limits<double>::infinity() : std::max(*q, 0.0);
        std::optional<PromiseCapability> cap = new_promise_capability(interp, Value::object(interp.intrinsics().promise_constructor));
        if (!cap)
            return std::nullopt;
        interp.root(cap->promise);
        interp.root(cap->resolve);
        std::uint8_t* p = element_at(**t, *index);
        bool const wide = kind == ElementType::BigInt64;
        std::uint64_t const want = expected->bits;
        auto still_equal = [&] {
            return wide ? std::atomic_ref<std::uint64_t>(*reinterpret_cast<std::uint64_t*>(p)).load() == want
                        : std::atomic_ref<std::uint32_t>(*reinterpret_cast<std::uint32_t*>(p)).load() == static_cast<std::uint32_t>(want);
        };
        if (timeout == 0) {
            bool const equal = still_equal();
            return wait_result(interp, false, Value::string(interp.atom(equal ? "timed-out" : "not-equal")));
        }
        std::shared_ptr<waiters::AsyncWait> wait = waiters::enqueue_async(p, still_equal);
        if (!wait)
            return wait_result(interp, false, Value::string(interp.atom("not-equal")));
        AsyncWaits::Pending pending;
        pending.wait = std::move(wait);
        pending.resolve = cap->resolve;
        pending.forever = std::isinf(timeout);
        if (!pending.forever)
            pending.deadline = std::chrono::steady_clock::now() + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double, std::milli>(timeout));
        async_waits_of(interp).pending.push_back(std::move(pending));
        return wait_result(interp, true, cap->promise);
    });
    define_method(in, *atomics, "notify", 3, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        // §25.4.15.
        Interpreter::Roots const roots(interp);
        for (Value const& a : args)
            interp.root(a);
        std::optional<TypedArrayObject*> t = integer_array(interp, argument(args, 0), true);
        if (!t)
            return std::nullopt;
        std::optional<std::size_t> index = atomic_index(interp, **t, argument(args, 1));
        if (!index)
            return std::nullopt;
        double count = std::numeric_limits<double>::infinity();
        if (!argument(args, 2).is_undefined()) {
            std::optional<double> c = interp.to_integer_or_infinity(argument(args, 2));
            if (!c)
                return std::nullopt;
            count = std::max(*c, 0.0);
        }
        // A buffer that is not shared has no waiters.
        if (!(*t)->buffer()->is_shared())
            return Value::number(0);
        if ((*t)->is_out_of_bounds() || *index >= (*t)->length())
            return interp.throw_type_error("Atomics: the typed array was detached or shrunk");
        std::uint32_t const n = count >= 4294967295.0 ? 0xFFFFFFFFu : static_cast<std::uint32_t>(count);
        return Value::number(waiters::notify(element_at(**t, *index), n));
    });
}

} // namespace

void settle_async_waits(Interpreter& in)
{
    if (!in.async_waits)
        return;
    auto& waits = static_cast<AsyncWaits&>(*in.async_waits);
    if (waits.pending.empty())
        return;
    auto const now = std::chrono::steady_clock::now();
    std::vector<std::pair<Value, char const*>> settled;
    std::erase_if(waits.pending, [&](AsyncWaits::Pending const& p) {
        if (p.wait->notified.load()) {
            settled.emplace_back(p.resolve, "ok");
            return true;
        }
        if (!p.forever && now >= p.deadline) {
            settled.emplace_back(p.resolve, waiters::cancel_async(p.wait) ? "timed-out" : "ok");
            return true;
        }
        return false;
    });
    Interpreter::Roots const roots(in);
    for (auto const& [resolve, text] : settled)
        in.root(resolve);
    for (auto const& [resolve, text] : settled) {
        Value const v = Value::string(in.atom(text));
        in.call(resolve, Value::undefined(), std::span(&v, 1));
    }
}

bool Interpreter::has_pending_async_waits() const
{
    return async_waits && !static_cast<AsyncWaits const&>(*async_waits).pending.empty();
}

void Interpreter::hide_shared_array_buffer()
{
    expose_shared_array_buffer = false;
    // Taken off unmade: deleting it would make it first.
    global()->remove_own(key("SharedArrayBuffer"));
}

void install_shared_memory(Interpreter& in)
{
    if (in.expose_shared_array_buffer)
        in.global()->put_lazy_value(in.key("SharedArrayBuffer"), make_shared_array_buffer, *in.current_realm(), builtin_attributes);
    in.global()->put_lazy_value(in.key("Atomics"), make_atomics, *in.current_realm(), builtin_attributes);
}

ArrayBufferObject* new_shared_array_buffer_on(Interpreter& in, std::shared_ptr<SharedBlock> block, std::optional<std::size_t> fixed_length)
{
    if (in.intrinsics().shared_array_buffer_prototype == nullptr)
        build_shared_array_buffer(in);
    auto* buffer = in.heap().allocate<ArrayBufferObject>(in.intrinsics().shared_array_buffer_prototype, 0, std::nullopt);
    buffer->set_shared_block(std::move(block), fixed_length);
    return buffer;
}

ArrayBufferObject* new_shared_array_buffer_over(Interpreter& in, Cell* owner, std::uint8_t* bytes, std::size_t length)
{
    if (in.intrinsics().shared_array_buffer_prototype == nullptr)
        build_shared_array_buffer(in);
    auto* buffer = in.heap().allocate<ArrayBufferObject>(in.intrinsics().shared_array_buffer_prototype, 0, std::nullopt);
    buffer->set_shared();
    buffer->set_external(owner, bytes, length);
    return buffer;
}

} // namespace sashfold::js
