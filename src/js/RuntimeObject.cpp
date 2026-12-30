#include "js/Runtime.h"

// The realm's birth and the object layer of the library: the intrinsic
// objects made in dependency order, then Object (§20.1), Function
// (§20.2), Error and the NativeErrors (§20.5), Symbol (§20.4), Reflect
// (§28.1), and the console the shell listens to. The helpers every
// installer shares are at the top.

#include "js/Ast.h"
#include "js/Object.h"
#include "js/Strings.h"

#include <algorithm>
#include <unordered_map>
#include <memory>
#include <cstdio>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sashfold::js {

using Args = std::span<Value const>;

// ------------------------------------------------------------ helpers

std::uint32_t keep_native_closure(Interpreter& in, NativeFunction::Callback callback)
{
    std::deque<NativeFunction::Callback>& closures = in.current_realm()->native_closures;
    closures.push_back(std::move(callback));
    return static_cast<std::uint32_t>(closures.size() - 1);
}

std::optional<Value> closure_native(Interpreter& in, Value const& this_value, std::span<Value const> arguments)
{
    // The function called says which closure, and its own realm keeps it:
    // the realm it was defined in, whatever realm the call runs in.
    NativeFunction const* const function = in.active_native();
    if (function == nullptr || function->spec() == nullptr || function->realm() == nullptr)
        return in.throw_type_error("not a function");
    std::deque<NativeFunction::Callback> const& closures = function->realm()->native_closures;
    std::uint32_t const index = function->spec()->datum;
    if (index >= closures.size() || !closures[index])
        return in.throw_type_error("not a function");
    return closures[index](in, this_value, arguments);
}

namespace {

NativeSpec const& closure_spec(Interpreter& in, NativeFunction::Callback callback, int length)
{
    NativeSpec spec;
    spec.call = closure_native;
    spec.datum = keep_native_closure(in, std::move(callback));
    spec.length = static_cast<std::uint8_t>(length);
    return NativeSpec::intern(spec);
}

}

DefinedMethod define_method(Interpreter& in, Object& target, std::string_view name, int length, NativeFunction::Callback callback)
{
    return define_method(in, target, name, length, std::move(callback), builtin_attributes);
}

DefinedMethod define_method(Interpreter& in, Object& target, std::string_view name, int length, NativeFunction::Callback callback,
    std::uint8_t attributes)
{
    PropertyKey const key = in.key(name);
    target.put_lazy(key, closure_spec(in, std::move(callback), length), *in.current_realm(), attributes);
    return DefinedMethod(target, key);
}

DefinedMethod define_number_method(Interpreter& in, Object& target, std::string_view name, int length, NativeFunction::Callback callback,
    Function::NumberUnary unary, Function::NumberBinary binary)
{
    NativeSpec spec = closure_spec(in, std::move(callback), length);
    spec.number_unary = unary;
    spec.number_binary = binary;
    PropertyKey const key = in.key(name);
    target.put_lazy(key, NativeSpec::intern(spec), *in.current_realm(), builtin_attributes);
    return DefinedMethod(target, key);
}

DefinedMethod define_quick_method(Interpreter& in, Object& target, std::string_view name, int length, NativeFunction::Callback callback,
    Function::Quick quick, std::uint8_t quick_arguments)
{
    NativeSpec spec = closure_spec(in, std::move(callback), length);
    spec.quick = quick;
    spec.quick_arguments = quick_arguments;
    PropertyKey const key = in.key(name);
    target.put_lazy(key, NativeSpec::intern(spec), *in.current_realm(), builtin_attributes);
    return DefinedMethod(target, key);
}

DefinedMethod define_marked_method(Interpreter& in, Object& target, std::string_view name, int length, NativeFunction::Entry entry,
    Function::Builtin mark)
{
    NativeSpec spec;
    spec.call = entry;
    spec.length = static_cast<std::uint8_t>(length);
    spec.builtin = mark;
    PropertyKey const key = in.key(name);
    target.put_lazy(key, NativeSpec::intern(spec), *in.current_realm(), builtin_attributes);
    return DefinedMethod(target, key);
}

void define_accessor(Interpreter& in, Object& target, std::string_view name, NativeFunction::Callback getter, NativeFunction::Callback setter)
{
    define_accessor(in, target, name, std::move(getter), std::move(setter), Configurable);
}

void define_accessor(Interpreter& in, Object& target, std::string_view name, NativeFunction::Callback getter, NativeFunction::Callback setter,
    std::uint8_t attributes)
{
    NativeSpec const* const get = getter ? &closure_spec(in, std::move(getter), 0) : nullptr;
    NativeSpec const* const set = setter ? &closure_spec(in, std::move(setter), 1) : nullptr;
    target.put_lazy_accessor(in.key(name), get, set, *in.current_realm(), attributes);
}

void define_quick_getter(Interpreter& in, Object& target, std::string_view name, NativeFunction::Callback getter, Function::Quick quick)
{
    NativeSpec spec = closure_spec(in, std::move(getter), 0);
    spec.quick = quick;
    spec.quick_arguments = 0;
    target.put_lazy_accessor(in.key(name), &NativeSpec::intern(spec), nullptr, *in.current_realm(), Configurable);
}

DefinedMethod define_plain_method(Interpreter& in, Object& target, std::string_view name, int length, NativeFunction::Entry entry,
    std::uint8_t attributes)
{
    NativeSpec spec;
    spec.call = entry;
    spec.length = static_cast<std::uint8_t>(length);
    PropertyKey const key = in.key(name);
    target.put_lazy(key, NativeSpec::intern(spec), *in.current_realm(), attributes);
    return DefinedMethod(target, key);
}

DefinedMethod define_plain_quick_method(Interpreter& in, Object& target, std::string_view name, int length, NativeFunction::Entry entry,
    Function::Quick quick, std::uint8_t quick_arguments)
{
    NativeSpec spec;
    spec.call = entry;
    spec.length = static_cast<std::uint8_t>(length);
    spec.quick = quick;
    spec.quick_arguments = quick_arguments;
    PropertyKey const key = in.key(name);
    target.put_lazy(key, NativeSpec::intern(spec), *in.current_realm(), builtin_attributes);
    return DefinedMethod(target, key);
}

void define_plain_accessor(Interpreter& in, Object& target, std::string_view name, NativeFunction::Entry getter, NativeFunction::Entry setter,
    std::uint8_t attributes)
{
    NativeSpec get;
    get.call = getter;
    NativeSpec const* set = nullptr;
    if (setter != nullptr) {
        NativeSpec description;
        description.call = setter;
        description.length = 1;
        set = &NativeSpec::intern(description);
    }
    target.put_lazy_accessor(in.key(name), &NativeSpec::intern(get), set, *in.current_realm(), attributes);
}

NativeFunction* DefinedMethod::function() const
{
    // The lookup makes it; made here, it is one its definer made at once.
    PropertyRef const before = m_target->peek_own(m_key);
    bool const made_now = before != nullptr && before->lazy;
    PropertyRef const property = m_target->find_own(m_key);
    if (made_now) {
        Heap::LazyCensus& census = m_target->heap()->lazy_census();
        --census.natives_made_later;
        ++census.natives_made_at_once;
        if (Heap::lazy_census_asked()) [[unlikely]]
            ++census.at_once_names[m_key.is_atom() ? m_key.as_atom()->to_utf8() : std::string("(symbol or index)")];
    }
    return static_cast<NativeFunction*>(property->value.as_object());
}

void define_value(Interpreter& in, Object& target, std::string_view name, Value value, std::uint8_t attributes)
{
    Heap::NoCollect const guard(in.heap());
    target.put(in.key(name), value, attributes);
}

std::optional<JsString*> this_string_value(Interpreter& in, Value const& this_value, std::string_view method)
{
    // RequireObjectCoercible then ToString, the way every
    // String.prototype method starts (§22.1.3).
    if (this_value.is_nullish())
        return in.throw_type_error("String.prototype." + std::string(method) + " called on null or undefined");
    return in.to_string(this_value);
}

std::optional<double> this_number_value(Interpreter& in, Value const& this_value, std::string_view method)
{
    // ThisNumberValue (§21.1.3.7.1).
    if (this_value.is_number())
        return this_value.as_number();
    if (this_value.is_object() && this_value.as_object()->class_id() == Object::Class::Number)
        return static_cast<PrimitiveObject*>(this_value.as_object())->primitive().as_number();
    return in.throw_type_error("Number.prototype." + std::string(method) + " requires that 'this' be a Number");
}

std::optional<bool> this_boolean_value(Interpreter& in, Value const& this_value, std::string_view method)
{
    // ThisBooleanValue (§20.3.3.3.1).
    if (this_value.is_boolean())
        return this_value.as_boolean();
    if (this_value.is_object() && this_value.as_object()->class_id() == Object::Class::Boolean)
        return static_cast<PrimitiveObject*>(this_value.as_object())->primitive().as_boolean();
    return in.throw_type_error("Boolean.prototype." + std::string(method) + " requires that 'this' be a Boolean");
}

namespace {

// A method keyed by a well-known symbol, named "[Symbol.x]" (§10.2.9).
NativeFunction* define_symbol_method(Interpreter& in, Object& target, Symbol* symbol, std::string_view name, int length,
    NativeFunction::Callback callback, std::uint8_t attributes = builtin_attributes)
{
    Heap::NoCollect const guard(in.heap());
    NativeFunction* function = in.new_native(name, length, std::move(callback));
    target.put(PropertyKey::symbol(symbol), Value::object(function), attributes);
    return function;
}

// A constructor: callable and constructable, with `prototype` pointing at
// its prototype object and `constructor` pointing back (§10.2.5 for the
// shape; the built-ins' prototype property is neither writable nor
// configurable).
NativeFunction* define_constructor(Interpreter& in, std::string_view name, int length, Object& prototype,
    NativeFunction::Callback call, NativeFunction::ConstructCallback construct)
{
    Heap::NoCollect const guard(in.heap());
    NativeFunction* function = in.new_native(name, length, std::move(call), std::move(construct));
    function->put(PropertyKey::atom(in.atoms().prototype), Value::object(&prototype), frozen_attributes);
    prototype.put(PropertyKey::atom(in.atoms().constructor), Value::object(function), builtin_attributes);
    in.global()->put(in.key(name), Value::object(function), builtin_attributes);
    return function;
}

std::optional<Object*> require_object(Interpreter& in, Value const& value, std::string_view what)
{
    if (!value.is_object())
        return in.throw_type_error(std::string(what) + " called on non-object");
    return value.as_object();
}

} // namespace

// The three descriptor helpers are shared with RuntimeProxy.cpp, whose
// traps hand a descriptor to script and take one back (Runtime.h).

// ToPropertyDescriptor (§6.2.6.5): the fields read through the chain,
// getters included, with the accessor/data conflict refused.
std::optional<PropertyDescriptor> to_property_descriptor(Interpreter& in, Value const& value)
{
    if (!value.is_object())
        return in.throw_type_error("Property description must be an object: " + in.describe(value));
    Interpreter::Roots const roots(in);
    in.root(value);
    Object& object = *value.as_object();
    PropertyDescriptor desc;
    auto const field = [&](JsString* name, auto&& apply) -> bool {
        PropertyKey const key = PropertyKey::atom(name);
        std::optional<bool> const has = in.has_property(object, key);
        if (!has)
            return false;
        if (!*has)
            return true;
        std::optional<Value> const field_value = in.get(object, key);
        if (!field_value)
            return false;
        in.root(*field_value);
        return apply(*field_value);
    };
    WellKnownAtoms const& atoms = in.atoms();
    if (!field(atoms.enumerable, [&](Value const& v) { desc.enumerable = Interpreter::to_boolean(v); return true; }))
        return std::nullopt;
    if (!field(atoms.configurable, [&](Value const& v) { desc.configurable = Interpreter::to_boolean(v); return true; }))
        return std::nullopt;
    if (!field(atoms.value, [&](Value const& v) { desc.value = v; return true; }))
        return std::nullopt;
    if (!field(atoms.writable, [&](Value const& v) { desc.writable = Interpreter::to_boolean(v); return true; }))
        return std::nullopt;
    bool bad_accessor = false;
    std::string bad_text;
    if (!field(atoms.get, [&](Value const& v) {
            if (v.is_undefined()) {
                desc.get = nullptr;
            } else if (Interpreter::is_callable(v)) {
                desc.get = v.as_object();
            } else {
                bad_accessor = true;
                bad_text = "Getter must be a function: " + in.describe(v);
            }
            return true;
        }))
        return std::nullopt;
    if (bad_accessor)
        return in.throw_type_error(bad_text);
    if (!field(atoms.set, [&](Value const& v) {
            if (v.is_undefined()) {
                desc.set = nullptr;
            } else if (Interpreter::is_callable(v)) {
                desc.set = v.as_object();
            } else {
                bad_accessor = true;
                bad_text = "Setter must be a function: " + in.describe(v);
            }
            return true;
        }))
        return std::nullopt;
    if (bad_accessor)
        return in.throw_type_error(bad_text);
    if (desc.is_accessor() && desc.is_data())
        return in.throw_type_error("Invalid property descriptor. Cannot both specify accessors and a value or writable attribute");
    return desc;
}

// FromPropertyDescriptor (§6.2.6.4).
Object* from_property_descriptor(Interpreter& in, PropertyDescriptor const& desc)
{
    Heap::NoCollect const guard(in.heap());
    Object* object = in.new_object();
    WellKnownAtoms const& atoms = in.atoms();
    if (desc.value)
        object->put(PropertyKey::atom(atoms.value), *desc.value);
    if (desc.writable)
        object->put(PropertyKey::atom(atoms.writable), Value::boolean(*desc.writable));
    if (desc.get)
        object->put(PropertyKey::atom(atoms.get), *desc.get ? Value::object(*desc.get) : Value::undefined());
    if (desc.set)
        object->put(PropertyKey::atom(atoms.set), *desc.set ? Value::object(*desc.set) : Value::undefined());
    if (desc.enumerable)
        object->put(PropertyKey::atom(atoms.enumerable), Value::boolean(*desc.enumerable));
    if (desc.configurable)
        object->put(PropertyKey::atom(atoms.configurable), Value::boolean(*desc.configurable));
    return object;
}

Value key_to_value(Interpreter& in, PropertyKey const& key)
{
    if (key.is_symbol())
        return Value::symbol(key.as_symbol());
    return Value::string(in.heap().key_to_string(key));
}

// SetIntegrityLevel (§7.3.15): sealed = nothing configurable, frozen =
// nothing writable either. Every step is an internal method a proxy traps.
std::optional<bool> set_integrity_level(Interpreter& in, Object& object, bool frozen)
{
    Interpreter::Roots const roots(in);
    in.root(Value::object(&object));
    if (!in.prevent_extensions(object))
        return std::nullopt;
    std::optional<std::vector<PropertyKey>> const keys = in.own_keys(object);
    if (!keys)
        return std::nullopt;
    for (PropertyKey const& key : *keys) {
        PropertyDescriptor desc;
        desc.configurable = false;
        if (frozen) {
            std::optional<std::optional<PropertyDescriptor>> const current = in.get_own_property(object, key);
            if (!current)
                return std::nullopt;
            if (!*current)
                continue;
            if ((*current)->is_data())
                desc.writable = false;
        }
        if (!in.define_property_or_throw(object, key, desc))
            return std::nullopt;
    }
    return true;
}

namespace {

// TestIntegrityLevel (§7.3.16).
std::optional<bool> test_integrity_level(Interpreter& in, Object& object, bool frozen)
{
    Interpreter::Roots const roots(in);
    in.root(Value::object(&object));
    std::optional<bool> const extensible = in.is_extensible(object);
    if (!extensible)
        return std::nullopt;
    if (*extensible)
        return false;
    std::optional<std::vector<PropertyKey>> const keys = in.own_keys(object);
    if (!keys)
        return std::nullopt;
    for (PropertyKey const& key : *keys) {
        std::optional<std::optional<PropertyDescriptor>> const current = in.get_own_property(object, key);
        if (!current)
            return std::nullopt;
        if (!*current)
            continue;
        if ((*current)->configurable.value_or(false))
            return false;
        if (frozen && (*current)->is_data() && (*current)->writable.value_or(false))
            return false;
    }
    return true;
}

// ObjectDefineProperties (§20.1.2.3.1): every descriptor is read before
// any is applied.
std::optional<bool> object_define_properties(Interpreter& in, Object& object, Value const& properties)
{
    Interpreter::Roots const roots(in);
    std::optional<Object*> const props = in.to_object(properties);
    if (!props)
        return std::nullopt;
    in.root(Value::object(*props));
    std::vector<std::pair<PropertyKey, PropertyDescriptor>> descriptors;
    std::optional<std::vector<PropertyKey>> const keys = in.own_keys(**props);
    if (!keys)
        return std::nullopt;
    for (PropertyKey const& key : *keys) {
        std::optional<std::optional<PropertyDescriptor>> const own = in.get_own_property(**props, key);
        if (!own)
            return std::nullopt;
        if (!*own || !(*own)->enumerable.value_or(false))
            continue;
        std::optional<Value> const descriptor_object = in.get(**props, key);
        if (!descriptor_object)
            return std::nullopt;
        in.root(*descriptor_object);
        std::optional<PropertyDescriptor> const desc = to_property_descriptor(in, *descriptor_object);
        if (!desc)
            return std::nullopt;
        if (desc->value)
            in.root(*desc->value);
        if (desc->get && *desc->get)
            in.root(Value::object(*desc->get));
        if (desc->set && *desc->set)
            in.root(Value::object(*desc->set));
        if (key.is_symbol())
            in.root(Value::symbol(key.as_symbol()));
        descriptors.emplace_back(key, *desc);
    }
    for (auto const& [key, desc] : descriptors) {
        if (!in.define_property_or_throw(object, key, desc))
            return std::nullopt;
    }
    return true;
}

// EnumerableOwnProperties (§7.3.24) in its three flavours.
enum class OwnKind { Keys, Values, Entries };

std::optional<Value> enumerable_own_properties(Interpreter& in, Object& object, OwnKind kind)
{
    Interpreter::Roots const roots(in);
    in.root(Value::object(&object));
    ArrayObject* result = in.new_array();
    in.root(Value::object(result));
    std::optional<std::vector<PropertyKey>> const keys = in.own_keys(object);
    if (!keys)
        return std::nullopt;
    for (PropertyKey const& key : *keys) {
        if (key.is_symbol())
            continue;
        std::optional<Interpreter::Listed> const listed = in.own_enumerability(object, key);
        if (!listed)
            return std::nullopt;
        if (*listed != Interpreter::Listed::Enumerable)
            continue;
        Value const name = Value::string(in.heap().key_to_string(key));
        if (kind == OwnKind::Keys) {
            result->push(name);
            continue;
        }
        std::optional<Value> const value = in.get(object, key);
        if (!value)
            return std::nullopt;
        if (kind == OwnKind::Values) {
            result->push(*value);
            continue;
        }
        in.root(*value);
        Value const pair[2] = { name, *value };
        ArrayObject* entry = in.new_array(pair);
        result->push(Value::object(entry));
    }
    return Value::object(result);
}

template<typename Select>
Object* ordinary_create_from_constructor(Interpreter& in, Object* new_target, Select const& select, std::optional<Object*>& out)
{
    std::optional<Object*> const prototype = in.get_prototype_from_constructor(new_target, select);
    if (!prototype) {
        out = std::nullopt;
        return nullptr;
    }
    out = *prototype;
    return *prototype;
}

// --------------------------------------------------------------- Object

// Why a [[SetPrototypeOf]] refusal was a refusal, for the two places that
// turn a false answer into a TypeError: Object.setPrototypeOf (§20.1.2.21
// step 4) and the __proto__ setter (B.2.2.1.2 step 4). An ordinary object
// refuses for one of two reasons (§10.1.2.1): it is not extensible, or the
// chain offered runs back into it. A proxy's refusal is its trap's answer
// and neither of those, so it is named for what it is. Runs no script —
// the extensibility read here is the object's own flag, not a trap.
std::string prototype_refusal(Object& object)
{
    if (object.is_proxy())
        return "'setPrototypeOf' on proxy: trap returned falsish";
    if (!object.is_extensible())
        return "#<Object> is not extensible";
    return "Cyclic __proto__ value";
}

void install_object_statics(Interpreter& in, Object& constructor)
{
    define_method(in, constructor, "assign", 2, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        // §20.1.2.1: every enumerable own property of each source, read
        // through Get (so getters run) and written through Set.
        Interpreter::Roots const roots(interp);
        std::optional<Object*> const target = interp.to_object(argument(args, 0));
        if (!target)
            return std::nullopt;
        interp.root(Value::object(*target));
        for (std::size_t i = 1; i < args.size(); ++i) {
            if (args[i].is_nullish())
                continue;
            std::optional<Object*> const from = interp.to_object(args[i]);
            if (!from)
                return std::nullopt;
            interp.root(Value::object(*from));
            std::optional<std::vector<PropertyKey>> const keys = interp.own_keys(**from);
            if (!keys)
                return std::nullopt;
            for (PropertyKey const& key : *keys) {
                std::optional<Interpreter::Listed> const listed = interp.own_enumerability(**from, key);
                if (!listed)
                    return std::nullopt;
                if (*listed != Interpreter::Listed::Enumerable)
                    continue;
                std::optional<Value> const value = interp.get(**from, key);
                if (!value)
                    return std::nullopt;
                interp.root(*value);
                if (!interp.set(**target, key, *value, true))
                    return std::nullopt;
            }
        }
        return Value::object(*target);
    });
    define_method(in, constructor, "create", 2, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        Value const proto = argument(args, 0);
        if (!proto.is_object() && !proto.is_null())
            return interp.throw_type_error("Object prototype may only be an Object or null: " + interp.describe(proto));
        Interpreter::Roots const roots(interp);
        Object* object = interp.new_object(proto.is_null() ? nullptr : proto.as_object());
        if (proto.is_null())
            object->set_prototype(nullptr);
        interp.root(Value::object(object));
        Value const properties = argument(args, 1);
        if (!properties.is_undefined()) {
            if (!object_define_properties(interp, *object, properties))
                return std::nullopt;
        }
        return Value::object(object);
    });
    define_method(in, constructor, "defineProperties", 2, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        std::optional<Object*> const object = require_object(interp, argument(args, 0), "Object.defineProperties");
        if (!object)
            return std::nullopt;
        if (!object_define_properties(interp, **object, argument(args, 1)))
            return std::nullopt;
        return Value::object(*object);
    });
    define_method(in, constructor, "defineProperty", 3, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        std::optional<Object*> const object = require_object(interp, argument(args, 0), "Object.defineProperty");
        if (!object)
            return std::nullopt;
        Interpreter::Roots const roots(interp);
        std::optional<PropertyKey> const key = interp.to_property_key(argument(args, 1));
        if (!key)
            return std::nullopt;
        if (key->is_symbol())
            interp.root(Value::symbol(key->as_symbol()));
        std::optional<PropertyDescriptor> const desc = to_property_descriptor(interp, argument(args, 2));
        if (!desc)
            return std::nullopt;
        if (!interp.define_property_or_throw(**object, *key, *desc))
            return std::nullopt;
        return Value::object(*object);
    });
    define_method(in, constructor, "entries", 1, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        std::optional<Object*> const object = interp.to_object(argument(args, 0));
        if (!object)
            return std::nullopt;
        return enumerable_own_properties(interp, **object, OwnKind::Entries);
    });
    define_method(in, constructor, "freeze", 1, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        Value const value = argument(args, 0);
        if (!value.is_object())
            return value;
        if (!set_integrity_level(interp, *value.as_object(), true))
            return std::nullopt;
        return value;
    });
    define_method(in, constructor, "fromEntries", 1, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        // §20.1.2.7: AddEntriesFromIterable over the iterable's pairs. A
        // pair that is not an object, or a read that throws, closes the
        // iterator with that error as the outcome.
        Interpreter::Roots const roots(interp);
        Value const iterable = argument(args, 0);
        if (iterable.is_nullish())
            return interp.throw_type_error("Object.fromEntries requires an iterable");
        interp.root(iterable);
        Object* object = interp.new_object();
        interp.root(Value::object(object));
        std::optional<IteratorRecord> record = interp.get_iterator(iterable);
        if (!record)
            return std::nullopt;
        interp.root(record->iterator);
        interp.root(record->next_method);
        while (true) {
            Interpreter::Roots const entry_roots(interp);
            Value entry;
            std::optional<bool> const stepped = interp.iterator_step(*record, entry);
            if (!stepped)
                return std::nullopt;
            if (!*stepped)
                return Value::object(object);
            interp.root(entry);
            if (!entry.is_object()) {
                interp.throw_type_error("Iterator value " + interp.describe(entry) + " is not an entry object");
                interp.iterator_close(*record, true);
                return std::nullopt;
            }
            std::optional<Value> const k = interp.get(*entry.as_object(), PropertyKey::index(0));
            if (!k) {
                interp.iterator_close(*record, true);
                return std::nullopt;
            }
            interp.root(*k);
            std::optional<Value> const v = interp.get(*entry.as_object(), PropertyKey::index(1));
            if (!v) {
                interp.iterator_close(*record, true);
                return std::nullopt;
            }
            interp.root(*v);
            std::optional<PropertyKey> const key = interp.to_property_key(*k);
            if (!key) {
                interp.iterator_close(*record, true);
                return std::nullopt;
            }
            if (!interp.create_data_property(*object, *key, *v)) {
                interp.iterator_close(*record, true);
                return std::nullopt;
            }
        }
    });
    define_method(in, constructor, "getOwnPropertyDescriptor", 2, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        Interpreter::Roots const roots(interp);
        std::optional<Object*> const object = interp.to_object(argument(args, 0));
        if (!object)
            return std::nullopt;
        interp.root(Value::object(*object));
        std::optional<PropertyKey> const key = interp.to_property_key(argument(args, 1));
        if (!key)
            return std::nullopt;
        std::optional<std::optional<PropertyDescriptor>> const desc = interp.get_own_property(**object, *key);
        if (!desc)
            return std::nullopt;
        if (!*desc)
            return Value::undefined();
        return Value::object(from_property_descriptor(interp, **desc));
    });
    define_method(in, constructor, "getOwnPropertyDescriptors", 1, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        Interpreter::Roots const roots(interp);
        std::optional<Object*> const object = interp.to_object(argument(args, 0));
        if (!object)
            return std::nullopt;
        interp.root(Value::object(*object));
        Object* result = interp.new_object();
        interp.root(Value::object(result));
        std::optional<std::vector<PropertyKey>> const keys = interp.own_keys(**object);
        if (!keys)
            return std::nullopt;
        for (PropertyKey const& key : *keys) {
            std::optional<std::optional<PropertyDescriptor>> const desc = interp.get_own_property(**object, key);
            if (!desc)
                return std::nullopt;
            if (!*desc)
                continue;
            Object* descriptor = from_property_descriptor(interp, **desc);
            if (!interp.create_data_property(*result, key, Value::object(descriptor)))
                return std::nullopt;
        }
        return Value::object(result);
    });
    define_method(in, constructor, "getOwnPropertyNames", 1, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        Interpreter::Roots const roots(interp);
        std::optional<Object*> const object = interp.to_object(argument(args, 0));
        if (!object)
            return std::nullopt;
        interp.root(Value::object(*object));
        ArrayObject* result = interp.new_array();
        interp.root(Value::object(result));
        std::optional<std::vector<PropertyKey>> const keys = interp.own_keys(**object);
        if (!keys)
            return std::nullopt;
        for (PropertyKey const& key : *keys) {
            if (!key.is_symbol())
                result->push(key_to_value(interp, key));
        }
        return Value::object(result);
    });
    define_method(in, constructor, "getOwnPropertySymbols", 1, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        Interpreter::Roots const roots(interp);
        std::optional<Object*> const object = interp.to_object(argument(args, 0));
        if (!object)
            return std::nullopt;
        interp.root(Value::object(*object));
        ArrayObject* result = interp.new_array();
        interp.root(Value::object(result));
        std::optional<std::vector<PropertyKey>> const keys = interp.own_keys(**object);
        if (!keys)
            return std::nullopt;
        for (PropertyKey const& key : *keys) {
            if (key.is_symbol())
                result->push(key_to_value(interp, key));
        }
        return Value::object(result);
    });
    define_method(in, constructor, "getPrototypeOf", 1, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        std::optional<Object*> const object = interp.to_object(argument(args, 0));
        if (!object)
            return std::nullopt;
        std::optional<Object*> const prototype = interp.get_prototype_of(**object);
        if (!prototype)
            return std::nullopt;
        return *prototype ? Value::object(*prototype) : Value::null();
    });
    define_method(in, constructor, "hasOwn", 2, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        Interpreter::Roots const roots(interp);
        std::optional<Object*> const object = interp.to_object(argument(args, 0));
        if (!object)
            return std::nullopt;
        interp.root(Value::object(*object));
        std::optional<PropertyKey> const key = interp.to_property_key(argument(args, 1));
        if (!key)
            return std::nullopt;
        std::optional<std::optional<PropertyDescriptor>> const desc = interp.get_own_property(**object, *key);
        if (!desc)
            return std::nullopt;
        return Value::boolean(desc->has_value());
    });
    define_method(in, constructor, "is", 2, [](Interpreter&, Value const&, Args args) -> std::optional<Value> {
        return Value::boolean(Interpreter::same_value(argument(args, 0), argument(args, 1)));
    });
    define_method(in, constructor, "isExtensible", 1, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        Value const value = argument(args, 0);
        if (!value.is_object())
            return Value::boolean(false);
        std::optional<bool> const extensible = interp.is_extensible(*value.as_object());
        if (!extensible)
            return std::nullopt;
        return Value::boolean(*extensible);
    });
    define_method(in, constructor, "isFrozen", 1, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        Value const value = argument(args, 0);
        if (!value.is_object())
            return Value::boolean(true);
        std::optional<bool> const frozen = test_integrity_level(interp, *value.as_object(), true);
        if (!frozen)
            return std::nullopt;
        return Value::boolean(*frozen);
    });
    define_method(in, constructor, "isSealed", 1, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        Value const value = argument(args, 0);
        if (!value.is_object())
            return Value::boolean(true);
        std::optional<bool> const sealed = test_integrity_level(interp, *value.as_object(), false);
        if (!sealed)
            return std::nullopt;
        return Value::boolean(*sealed);
    });
    define_method(in, constructor, "keys", 1, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        std::optional<Object*> const object = interp.to_object(argument(args, 0));
        if (!object)
            return std::nullopt;
        return enumerable_own_properties(interp, **object, OwnKind::Keys);
    });
    define_method(in, constructor, "preventExtensions", 1, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        // §20.1.2.18: a proxy whose trap refuses is a TypeError here, where
        // Reflect.preventExtensions answers false instead.
        Value const value = argument(args, 0);
        if (!value.is_object())
            return value;
        std::optional<bool> const prevented = interp.prevent_extensions(*value.as_object());
        if (!prevented)
            return std::nullopt;
        if (!*prevented)
            return interp.throw_type_error("Cannot prevent extensions");
        return value;
    });
    define_method(in, constructor, "seal", 1, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        Value const value = argument(args, 0);
        if (!value.is_object())
            return value;
        if (!set_integrity_level(interp, *value.as_object(), false))
            return std::nullopt;
        return value;
    });
    define_method(in, constructor, "setPrototypeOf", 2, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        Value const value = argument(args, 0);
        Value const proto = argument(args, 1);
        if (value.is_nullish())
            return interp.throw_type_error("Object.setPrototypeOf called on null or undefined");
        if (!proto.is_object() && !proto.is_null())
            return interp.throw_type_error("Object prototype may only be an Object or null: " + interp.describe(proto));
        if (!value.is_object())
            return value;
        std::optional<bool> const set = interp.set_prototype_of(*value.as_object(), proto.is_null() ? nullptr : proto.as_object());
        if (!set)
            return std::nullopt;
        if (!*set)
            return interp.throw_type_error(prototype_refusal(*value.as_object()));
        return value;
    });
    define_method(in, constructor, "values", 1, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        std::optional<Object*> const object = interp.to_object(argument(args, 0));
        if (!object)
            return std::nullopt;
        return enumerable_own_properties(interp, **object, OwnKind::Values);
    });
}

void install_object_prototype(Interpreter& in, Object& prototype)
{
    define_method(in, prototype, "hasOwnProperty", 1, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        // §20.1.3.2: the key converts before `this` does.
        Interpreter::Roots const roots(interp);
        std::optional<PropertyKey> const key = interp.to_property_key(argument(args, 0));
        if (!key)
            return std::nullopt;
        if (key->is_symbol())
            interp.root(Value::symbol(key->as_symbol()));
        std::optional<Object*> const object = interp.to_object(this_value);
        if (!object)
            return std::nullopt;
        std::optional<std::optional<PropertyDescriptor>> const desc = interp.get_own_property(**object, *key);
        if (!desc)
            return std::nullopt;
        return Value::boolean(desc->has_value());
    });
    define_method(in, prototype, "isPrototypeOf", 1, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        Value const value = argument(args, 0);
        if (!value.is_object())
            return Value::boolean(false);
        Interpreter::Roots const roots(interp);
        interp.root(value);
        std::optional<Object*> const object = interp.to_object(this_value);
        if (!object)
            return std::nullopt;
        interp.root(Value::object(*object));
        // §20.1.3.4 walks with [[GetPrototypeOf]], so a proxy in the chain
        // answers from its trap; the link being walked is held in one root
        // reused each hop.
        Object* link = value.as_object();
        Value& held = interp.root(Value::object(link));
        while (true) {
            std::optional<Object*> const next = interp.get_prototype_of(*link);
            if (!next)
                return std::nullopt;
            if (*next == nullptr)
                return Value::boolean(false);
            if (*next == *object)
                return Value::boolean(true);
            link = *next;
            held = Value::object(link);
        }
    });
    define_method(in, prototype, "propertyIsEnumerable", 1, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        Interpreter::Roots const roots(interp);
        std::optional<PropertyKey> const key = interp.to_property_key(argument(args, 0));
        if (!key)
            return std::nullopt;
        if (key->is_symbol())
            interp.root(Value::symbol(key->as_symbol()));
        std::optional<Object*> const object = interp.to_object(this_value);
        if (!object)
            return std::nullopt;
        std::optional<Interpreter::Listed> const listed = interp.own_enumerability(**object, *key);
        if (!listed)
            return std::nullopt;
        return Value::boolean(*listed == Interpreter::Listed::Enumerable);
    });
    define_method(in, prototype, "toLocaleString", 0, [](Interpreter& interp, Value const& this_value, Args) -> std::optional<Value> {
        return interp.invoke(this_value, PropertyKey::atom(interp.atoms().to_string), {});
    });
    define_method(in, prototype, "toString", 0, [](Interpreter& interp, Value const& this_value, Args) -> std::optional<Value> {
        // §20.1.3.6: the builtin tag from the class, overridden by a
        // string @@toStringTag.
        if (this_value.is_undefined())
            return Value::string(interp.atom("[object Undefined]"));
        if (this_value.is_null())
            return Value::string(interp.atom("[object Null]"));
        Interpreter::Roots const roots(interp);
        std::optional<Object*> const object = interp.to_object(this_value);
        if (!object)
            return std::nullopt;
        interp.root(Value::object(*object));
        // Step 4 asks IsArray, which sees through a proxy to its target.
        std::optional<bool> const array = interp.is_array(**object);
        if (!array)
            return std::nullopt;
        std::string tag = "Array";
        if (!*array) {
            switch ((*object)->class_id()) {
            case Object::Class::Arguments: tag = "Arguments"; break;
            case Object::Class::Error: tag = "Error"; break;
            case Object::Class::Boolean: tag = "Boolean"; break;
            case Object::Class::Number: tag = "Number"; break;
            case Object::Class::String: tag = "String"; break;
            case Object::Class::Date: tag = "Date"; break;
            case Object::Class::RegExp: tag = "RegExp"; break;
            default: tag = (*object)->is_callable() ? "Function" : "Object"; break;
            }
        }
        std::optional<Value> const explicit_tag = interp.get(**object, PropertyKey::symbol(interp.atoms().symbol_to_string_tag));
        if (!explicit_tag)
            return std::nullopt;
        if (explicit_tag->is_string())
            tag = explicit_tag->as_string()->to_utf8();
        return Value::string(interp.string(std::string_view("[object " + tag + "]")));
    });
    define_method(in, prototype, "valueOf", 0, [](Interpreter& interp, Value const& this_value, Args) -> std::optional<Value> {
        std::optional<Object*> const object = interp.to_object(this_value);
        if (!object)
            return std::nullopt;
        return Value::object(*object);
    });
    // Annex B.2.2.1: the __proto__ accessor.
    define_accessor(
        in, prototype, "__proto__",
        [](Interpreter& interp, Value const& this_value, Args) -> std::optional<Value> {
            std::optional<Object*> const object = interp.to_object(this_value);
            if (!object)
                return std::nullopt;
            std::optional<Object*> const proto = interp.get_prototype_of(**object);
            if (!proto)
                return std::nullopt;
            return *proto ? Value::object(*proto) : Value::null();
        },
        [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
            if (this_value.is_nullish())
                return interp.throw_type_error("Object.prototype.__proto__ called on null or undefined");
            Value const proto = argument(args, 0);
            if (!proto.is_object() && !proto.is_null())
                return Value::undefined();
            if (!this_value.is_object())
                return Value::undefined();
            std::optional<bool> const set = interp.set_prototype_of(*this_value.as_object(), proto.is_null() ? nullptr : proto.as_object());
            if (!set)
                return std::nullopt;
            if (!*set)
                return interp.throw_type_error(prototype_refusal(*this_value.as_object()));
            return Value::undefined();
        });
    // Annex B.2.2.2–5: the legacy accessor definers and lookups.
    auto const define_legacy = [&](std::string_view name, bool getter) {
        define_method(in, prototype, name, 2, [getter](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
            Interpreter::Roots const roots(interp);
            std::optional<Object*> const object = interp.to_object(this_value);
            if (!object)
                return std::nullopt;
            interp.root(Value::object(*object));
            Value const function = argument(args, 1);
            if (!Interpreter::is_callable(function))
                return interp.throw_type_error(std::string(getter ? "Getter" : "Setter") + " must be a function: " + interp.describe(function));
            PropertyDescriptor desc;
            if (getter)
                desc.get = function.as_object();
            else
                desc.set = function.as_object();
            desc.enumerable = true;
            desc.configurable = true;
            std::optional<PropertyKey> const key = interp.to_property_key(argument(args, 0));
            if (!key)
                return std::nullopt;
            if (!interp.define_property_or_throw(**object, *key, desc))
                return std::nullopt;
            return Value::undefined();
        });
    };
    define_legacy("__defineGetter__", true);
    define_legacy("__defineSetter__", false);
    auto const lookup_legacy = [&](std::string_view name, bool getter) {
        define_method(in, prototype, name, 1, [getter](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
            Interpreter::Roots const roots(interp);
            std::optional<Object*> const object = interp.to_object(this_value);
            if (!object)
                return std::nullopt;
            interp.root(Value::object(*object));
            std::optional<PropertyKey> const key = interp.to_property_key(argument(args, 0));
            if (!key)
                return std::nullopt;
            for (Object const* link = *object; link != nullptr; link = link->prototype()) {
                std::optional<PropertyDescriptor> const desc = link->get_own_property(*key);
                if (!desc)
                    continue;
                if (!desc->is_accessor())
                    return Value::undefined();
                Object* function = getter ? desc->get.value_or(nullptr) : desc->set.value_or(nullptr);
                return function ? Value::object(function) : Value::undefined();
            }
            return Value::undefined();
        });
    };
    lookup_legacy("__lookupGetter__", true);
    lookup_legacy("__lookupSetter__", false);
}

// ------------------------------------------------------------- Function

namespace {

// Whether `caller` and `arguments` answer for a function rather than
// throw: a plain function of sloppy code — not strict, not an arrow, a
// method, an accessor, a class, a generator or an async function (none of
// those constructs), not bound, not built in.
bool has_legacy_reflection(Value const& value)
{
    if (!value.is_object() || value.as_object()->class_id() != Object::Class::Function)
        return false;
    auto const* function = dynamic_cast<ScriptFunction const*>(value.as_object());
    if (function == nullptr)
        return false;
    FunctionNode const& node = function->node();
    return !node.is_strict && !node.is_arrow && node.is_constructable;
}

constexpr std::string_view legacy_reflection_refusal
    = "'caller', 'callee', and 'arguments' properties may not be accessed on strict mode functions or the arguments objects for calls to them";

}

std::optional<Value> function_to_string(Interpreter& interp, Value const& this_value)
{
    // §20.2.3.5: a script function's own source text; a native's shape.
    if (!Interpreter::is_callable(this_value))
        return interp.throw_type_error("Function.prototype.toString requires that 'this' be a Function");
    Object* function = this_value.as_object();
    if (function->class_id() == Object::Class::Function && dynamic_cast<ScriptFunction*>(function)) {
        FunctionNode const& node = static_cast<ScriptFunction*>(function)->node();
        if (node.program && !node.program->internal && node.source_end > node.source_start
            && node.source_end <= node.program->source.size()) {
            std::u16string_view const source = node.program->source;
            return Value::string(interp.string(source.substr(node.source_start, node.source_end - node.source_start)));
        }
    }
    std::string name;
    if (PropertyRef const property = function->find_own(PropertyKey::atom(interp.atoms().name)); property && !property->accessor && property->value.is_string())
        name = property->value.as_string()->to_utf8();
    if (function->class_id() == Object::Class::BoundFunction)
        name.clear();
    return Value::string(interp.string(std::string_view("function " + name + "() { [native code] }")));
}

// ------------------------------------------------------------- Error

std::size_t error_index(ErrorType type)
{
    return static_cast<std::size_t>(type);
}

// The shared body of Error and the NativeErrors (§20.5.1.1, §20.5.6.1.1):
// the object from new.target's prototype, `message` when given, `cause`
// from the options object, and the non-standard `stack`.
std::optional<Value> construct_error(Interpreter& interp, ErrorType type, Args args, Object* new_target)
{
    Interpreter::Roots const roots(interp);
    if (new_target)
        interp.root(Value::object(new_target));
    for (Value const& arg : args)
        interp.root(arg);
    std::optional<Object*> prototype;
    ordinary_create_from_constructor(interp, new_target,
        [type](Intrinsics const& intrinsics) { return intrinsics.error_prototypes[error_index(type)]; }, prototype);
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
        // InstallErrorCause (§20.5.8.1) asks HasProperty, which a proxy traps.
        std::optional<bool> const has = interp.has_property(*options.as_object(), PropertyKey::atom(interp.atoms().cause));
        if (!has)
            return std::nullopt;
        if (*has) {
            std::optional<Value> const cause = interp.get(*options.as_object(), PropertyKey::atom(interp.atoms().cause));
            if (!cause)
                return std::nullopt;
            error->put(PropertyKey::atom(interp.atoms().cause), *cause, builtin_attributes);
        }
    }
    std::string const line = interp.stack_text(Value::object(error));
    error->set_stack(interp.string(std::string_view(line)));
    return Value::object(error);
}

// ------------------------------------------------------------- Symbol

std::optional<Symbol*> this_symbol_value(Interpreter& interp, Value const& this_value, std::string_view method)
{
    if (this_value.is_symbol())
        return this_value.as_symbol();
    if (this_value.is_object() && this_value.as_object()->class_id() == Object::Class::Symbol)
        return static_cast<PrimitiveObject*>(this_value.as_object())->primitive().as_symbol();
    return interp.throw_type_error("Symbol.prototype." + std::string(method) + " requires that 'this' be a Symbol");
}

JsString* symbol_descriptive_string(Interpreter& interp, Symbol const& symbol)
{
    std::u16string text = u"Symbol(";
    if (symbol.description())
        text += symbol.description()->view();
    text += u")";
    return interp.string(std::u16string_view(text));
}

// ------------------------------------------------------------ Reflect

void install_reflect(Interpreter& in)
{
    Heap::NoCollect const guard(in.heap());
    Object* reflect = in.new_object();
    in.global()->put(in.key("Reflect"), Value::object(reflect), builtin_attributes);
    reflect->put(PropertyKey::symbol(in.atoms().symbol_to_string_tag), Value::string(in.atom("Reflect")), Configurable);
    define_method(in, *reflect, "apply", 3, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        Value const target = argument(args, 0);
        if (!Interpreter::is_callable(target))
            return interp.throw_type_error("Reflect.apply requires a callable target");
        std::optional<std::vector<Value>> const list = interp.create_list_from_array_like(argument(args, 2));
        if (!list)
            return std::nullopt;
        return interp.call(target, argument(args, 1), *list);
    });
    define_method(in, *reflect, "construct", 2, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        Value const target = argument(args, 0);
        if (!Interpreter::is_constructor(target))
            return interp.throw_type_error("Reflect.construct requires a constructor target");
        Value const new_target = args.size() > 2 ? args[2] : target;
        if (!Interpreter::is_constructor(new_target))
            return interp.throw_type_error("Reflect.construct requires a constructor newTarget");
        Interpreter::Roots const roots(interp);
        interp.root(target);
        interp.root(new_target);
        std::optional<std::vector<Value>> const list = interp.create_list_from_array_like(argument(args, 1));
        if (!list)
            return std::nullopt;
        for (Value const& value : *list)
            interp.root(value);
        return static_cast<Function*>(target.as_object())->construct(interp, *list, new_target.as_object());
    });
    define_method(in, *reflect, "defineProperty", 3, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        std::optional<Object*> const object = require_object(interp, argument(args, 0), "Reflect.defineProperty");
        if (!object)
            return std::nullopt;
        Interpreter::Roots const roots(interp);
        std::optional<PropertyKey> const key = interp.to_property_key(argument(args, 1));
        if (!key)
            return std::nullopt;
        if (key->is_symbol())
            interp.root(Value::symbol(key->as_symbol()));
        std::optional<PropertyDescriptor> const desc = to_property_descriptor(interp, argument(args, 2));
        if (!desc)
            return std::nullopt;
        std::optional<bool> const defined = interp.define_own_property(**object, *key, *desc);
        if (!defined)
            return std::nullopt;
        return Value::boolean(*defined);
    });
    define_method(in, *reflect, "deleteProperty", 2, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        std::optional<Object*> const object = require_object(interp, argument(args, 0), "Reflect.deleteProperty");
        if (!object)
            return std::nullopt;
        std::optional<PropertyKey> const key = interp.to_property_key(argument(args, 1));
        if (!key)
            return std::nullopt;
        std::optional<bool> const deleted = interp.delete_property(**object, *key);
        if (!deleted)
            return std::nullopt;
        return Value::boolean(*deleted);
    });
    define_method(in, *reflect, "get", 2, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        std::optional<Object*> const object = require_object(interp, argument(args, 0), "Reflect.get");
        if (!object)
            return std::nullopt;
        Interpreter::Roots const roots(interp);
        std::optional<PropertyKey> const key = interp.to_property_key(argument(args, 1));
        if (!key)
            return std::nullopt;
        if (key->is_symbol())
            interp.root(Value::symbol(key->as_symbol()));
        Value const receiver = args.size() > 2 ? args[2] : argument(args, 0);
        return (*object)->get(interp, *key, receiver);
    });
    define_method(in, *reflect, "getOwnPropertyDescriptor", 2, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        std::optional<Object*> const object = require_object(interp, argument(args, 0), "Reflect.getOwnPropertyDescriptor");
        if (!object)
            return std::nullopt;
        Interpreter::Roots const roots(interp);
        std::optional<PropertyKey> const key = interp.to_property_key(argument(args, 1));
        if (!key)
            return std::nullopt;
        std::optional<std::optional<PropertyDescriptor>> const desc = interp.get_own_property(**object, *key);
        if (!desc)
            return std::nullopt;
        if (!*desc)
            return Value::undefined();
        return Value::object(from_property_descriptor(interp, **desc));
    });
    define_method(in, *reflect, "getPrototypeOf", 1, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        std::optional<Object*> const object = require_object(interp, argument(args, 0), "Reflect.getPrototypeOf");
        if (!object)
            return std::nullopt;
        std::optional<Object*> const prototype = interp.get_prototype_of(**object);
        if (!prototype)
            return std::nullopt;
        return *prototype ? Value::object(*prototype) : Value::null();
    });
    define_method(in, *reflect, "has", 2, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        std::optional<Object*> const object = require_object(interp, argument(args, 0), "Reflect.has");
        if (!object)
            return std::nullopt;
        std::optional<PropertyKey> const key = interp.to_property_key(argument(args, 1));
        if (!key)
            return std::nullopt;
        std::optional<bool> const has = interp.has_property(**object, *key);
        if (!has)
            return std::nullopt;
        return Value::boolean(*has);
    });
    define_method(in, *reflect, "isExtensible", 1, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        std::optional<Object*> const object = require_object(interp, argument(args, 0), "Reflect.isExtensible");
        if (!object)
            return std::nullopt;
        std::optional<bool> const extensible = interp.is_extensible(**object);
        if (!extensible)
            return std::nullopt;
        return Value::boolean(*extensible);
    });
    define_method(in, *reflect, "ownKeys", 1, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        std::optional<Object*> const object = require_object(interp, argument(args, 0), "Reflect.ownKeys");
        if (!object)
            return std::nullopt;
        Interpreter::Roots const roots(interp);
        std::optional<std::vector<PropertyKey>> const keys = interp.own_keys(**object);
        if (!keys)
            return std::nullopt;
        ArrayObject* result = interp.new_array();
        interp.root(Value::object(result));
        for (PropertyKey const& key : *keys)
            result->push(key_to_value(interp, key));
        return Value::object(result);
    });
    define_method(in, *reflect, "preventExtensions", 1, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        std::optional<Object*> const object = require_object(interp, argument(args, 0), "Reflect.preventExtensions");
        if (!object)
            return std::nullopt;
        std::optional<bool> const prevented = interp.prevent_extensions(**object);
        if (!prevented)
            return std::nullopt;
        return Value::boolean(*prevented);
    });
    define_method(in, *reflect, "set", 3, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        std::optional<Object*> const object = require_object(interp, argument(args, 0), "Reflect.set");
        if (!object)
            return std::nullopt;
        Interpreter::Roots const roots(interp);
        std::optional<PropertyKey> const key = interp.to_property_key(argument(args, 1));
        if (!key)
            return std::nullopt;
        if (key->is_symbol())
            interp.root(Value::symbol(key->as_symbol()));
        Value const receiver = args.size() > 3 ? args[3] : argument(args, 0);
        std::optional<bool> const result = (*object)->set(interp, *key, argument(args, 2), receiver);
        if (!result)
            return std::nullopt;
        return Value::boolean(*result);
    });
    define_method(in, *reflect, "setPrototypeOf", 2, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        std::optional<Object*> const object = require_object(interp, argument(args, 0), "Reflect.setPrototypeOf");
        if (!object)
            return std::nullopt;
        Value const proto = argument(args, 1);
        if (!proto.is_object() && !proto.is_null())
            return interp.throw_type_error("Object prototype may only be an Object or null: " + interp.describe(proto));
        std::optional<bool> const set = interp.set_prototype_of(**object, proto.is_null() ? nullptr : proto.as_object());
        if (!set)
            return std::nullopt;
        return Value::boolean(*set);
    });
}

// ------------------------------------------------------------ console

// The Console Standard's namespace (console.spec.whatwg.org): every line goes
// to the shell's listener at its level, indented two spaces for each group
// it is inside. The counters, timers and groups are this realm's own.
struct ConsoleState {
    std::unordered_map<std::string, std::uint64_t> counts;
    std::unordered_map<std::string, std::chrono::steady_clock::time_point> timers;
    std::size_t depth = 0;
};

// The arguments from `from` on, each its ToString — or its description, for
// what cannot say one — separated by spaces.
std::string console_message(Interpreter& interp, Args args, std::size_t from = 0)
{
    std::string message;
    for (std::size_t i = from; i < args.size(); ++i) {
        if (i > from)
            message += ' ';
        if (args[i].is_object() && !args[i].as_object()->is_error()) {
            std::optional<JsString*> const text = interp.to_string(args[i]);
            if (!text) {
                interp.clear_exception();
                message += interp.describe(args[i]);
            } else {
                message += (*text)->to_utf8();
            }
        } else {
            message += interp.describe(args[i]);
        }
    }
    return message;
}

void install_console(Interpreter& in)
{
    Heap::NoCollect const guard(in.heap());
    Object* console = in.new_object();
    in.global()->put(in.key("console"), Value::object(console), builtin_attributes);
    auto const state = std::make_shared<ConsoleState>();
    auto const say = [state](Interpreter& interp, std::string_view level, std::string const& message) {
        if (interp.on_console)
            interp.on_console(level, std::string(state->depth * 2, ' ') + message);
    };
    // A label is its argument's ToString, "default" when none is given.
    auto const label_of = [](Interpreter& interp, Args args) -> std::optional<std::string> {
        if (args.empty() || args[0].is_undefined())
            return std::string("default");
        std::optional<JsString*> const text = interp.to_string(args[0]);
        if (!text)
            return std::nullopt;
        return (*text)->to_utf8();
    };
    // Logger(level, data). table, dir and dirxml print what they are given
    // as log does, which the standard allows where the data is not drawn.
    for (std::string_view level : { "log", "info", "warn", "error", "debug", "trace", "table", "dir", "dirxml" }) {
        std::string_view const said = level == "table" || level == "dir" || level == "dirxml" ? "log" : level;
        define_method(in, *console, level, 0, [said, say](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
            say(interp, said, console_message(interp, args));
            return Value::undefined();
        });
    }
    // assert(condition, ...data): nothing when it holds; otherwise an error
    // line, "Assertion failed" ahead of the data.
    define_method(in, *console, "assert", 0, [say](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        if (!args.empty() && Interpreter::to_boolean(args[0]))
            return Value::undefined();
        std::string const data = console_message(interp, args, 1);
        say(interp, "error", data.empty() ? std::string("Assertion failed") : "Assertion failed: " + data);
        return Value::undefined();
    });
    define_method(in, *console, "count", 0, [state, say, label_of](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        std::optional<std::string> const label = label_of(interp, args);
        if (!label)
            return std::nullopt;
        say(interp, "info", *label + ": " + std::to_string(++state->counts[*label]));
        return Value::undefined();
    });
    define_method(in, *console, "countReset", 0, [state, say, label_of](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        std::optional<std::string> const label = label_of(interp, args);
        if (!label)
            return std::nullopt;
        if (auto const it = state->counts.find(*label); it != state->counts.end())
            it->second = 0;
        else
            say(interp, "warn", "Count for '" + *label + "' does not exist");
        return Value::undefined();
    });
    // group / groupCollapsed: the label, if any, then everything after it
    // indented until groupEnd. A shell without a folded view shows both open.
    for (std::string_view name : { "group", "groupCollapsed" }) {
        define_method(in, *console, name, 0, [state, say](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
            std::string const label = console_message(interp, args);
            if (!label.empty())
                say(interp, "log", label);
            ++state->depth;
            return Value::undefined();
        });
    }
    define_method(in, *console, "groupEnd", 0, [state](Interpreter&, Value const&, Args) -> std::optional<Value> {
        if (state->depth > 0)
            --state->depth;
        return Value::undefined();
    });
    define_method(in, *console, "clear", 0, [state](Interpreter&, Value const&, Args) -> std::optional<Value> {
        state->depth = 0;
        return Value::undefined();
    });
    // timeStamp, profile and profileEnd are a developer tool's to act on
    // (a mark on its timeline, a profile begun and ended). Every browser
    // has them whether or not such a tool is open, and scripts call them
    // without asking: here they are there and do nothing.
    for (std::string_view name : { "timeStamp", "profile", "profileEnd" }) {
        define_method(in, *console, name, 0, [](Interpreter&, Value const&, Args) -> std::optional<Value> { return Value::undefined(); });
    }
    // time / timeLog / timeEnd: milliseconds since the label's time(), the
    // timer kept until timeEnd; a label already timing, or not timing, is a
    // warning.
    define_method(in, *console, "time", 0, [state, say, label_of](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        std::optional<std::string> const label = label_of(interp, args);
        if (!label)
            return std::nullopt;
        if (!state->timers.try_emplace(*label, std::chrono::steady_clock::now()).second)
            say(interp, "warn", "Timer '" + *label + "' already exists");
        return Value::undefined();
    });
    for (std::string_view name : { "timeLog", "timeEnd" }) {
        bool const ends = name == "timeEnd";
        define_method(in, *console, name, 0, [state, say, label_of, ends](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
            std::optional<std::string> const label = label_of(interp, args);
            if (!label)
                return std::nullopt;
            auto const it = state->timers.find(*label);
            if (it == state->timers.end()) {
                say(interp, "warn", "Timer '" + *label + "' does not exist");
                return Value::undefined();
            }
            double const ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - it->second).count();
            char elapsed[32];
            std::snprintf(elapsed, sizeof elapsed, "%.3f ms", ms);
            std::string message = *label + ": " + elapsed;
            if (!ends) {
                std::string const data = console_message(interp, args, 1);
                if (!data.empty())
                    message += " " + data;
            } else {
                state->timers.erase(it);
            }
            say(interp, ends ? "info" : "log", message);
            return Value::undefined();
        });
    }
}

} // namespace

// -------------------------------------------------------------- Object

void install_object(Interpreter& in)
{
    Intrinsics& i = in.intrinsics();
    Heap::NoCollect const guard(in.heap());
    NativeFunction* constructor = define_constructor(
        in, "Object", 1, *i.object_prototype,
        [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
            // §20.1.1.1 called as a function: a wrapper or a new object.
            Value const value = argument(args, 0);
            if (value.is_nullish())
                return Value::object(interp.new_object());
            std::optional<Object*> const object = interp.to_object(value);
            if (!object)
                return std::nullopt;
            return Value::object(*object);
        },
        [](Interpreter& interp, Args args, Object* new_target) -> std::optional<Value> {
            if (new_target != nullptr && new_target != interp.intrinsics().object_constructor) {
                std::optional<Object*> prototype;
                ordinary_create_from_constructor(interp, new_target, &Intrinsics::object_prototype, prototype);
                if (!prototype)
                    return std::nullopt;
                return Value::object(interp.new_object(*prototype));
            }
            Value const value = argument(args, 0);
            if (value.is_nullish())
                return Value::object(interp.new_object());
            std::optional<Object*> const object = interp.to_object(value);
            if (!object)
                return std::nullopt;
            return Value::object(*object);
        });
    i.object_constructor = constructor;
    install_object_statics(in, *constructor);
    install_object_prototype(in, *i.object_prototype);
}

// ------------------------------------------------------------ Function

void install_function(Interpreter& in)
{
    Intrinsics& i = in.intrinsics();
    Heap::NoCollect const guard(in.heap());
    Object& prototype = *i.function_prototype;
    NativeFunction* constructor = define_constructor(
        in, "Function", 1, prototype,
        [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
            return interp.intrinsics().function_constructor->construct(interp, args, nullptr);
        },
        [](Interpreter& interp, Args args, Object* new_target) -> std::optional<Value> {
            // CreateDynamicFunction (§20.2.1.1.1): the last argument is
            // the body, the rest join as the parameter list.
            Interpreter::Roots const roots(interp);
            std::u16string parameters;
            std::u16string body;
            for (std::size_t k = 0; k < args.size(); ++k) {
                std::optional<JsString*> const text = interp.to_string(args[k]);
                if (!text)
                    return std::nullopt;
                interp.root(Value::string(*text));
                if (k + 1 == args.size()) {
                    body = (*text)->data();
                } else {
                    if (k > 0)
                        parameters += u",";
                    parameters += (*text)->data();
                }
            }
            return interp.create_dynamic_function(parameters, body, DynamicFunctionKind::Normal, new_target);
        });
    i.function_constructor = constructor;

    define_method(in, prototype, "apply", 2, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        // §20.2.3.1.
        if (!Interpreter::is_callable(this_value))
            return interp.throw_type_error("Function.prototype.apply was called on " + interp.describe(this_value) + ", which is not a function");
        Value const arguments_value = argument(args, 1);
        if (arguments_value.is_nullish())
            return interp.call(this_value, argument(args, 0), {});
        std::optional<std::vector<Value>> const list = interp.create_list_from_array_like(arguments_value);
        if (!list)
            return std::nullopt;
        return interp.call(this_value, argument(args, 0), *list);
    });
    define_method(in, prototype, "bind", 1, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        // §20.2.3.2 with BoundFunctionCreate (§10.4.1.3): the bound
        // function's length is what remains of the target's, its name
        // the target's with "bound " in front.
        if (!Interpreter::is_callable(this_value))
            return interp.throw_type_error("Bind must be called on a function");
        Interpreter::Roots const roots(interp);
        interp.root(this_value);
        auto* target = static_cast<Function*>(this_value.as_object());
        // BoundFunctionCreate (§10.4.1.3 step 1) takes the new function's
        // [[Prototype]] from the target's [[GetPrototypeOf]], which over a
        // proxy is the trap — the Function base of a proxy is built with a
        // null prototype, so the virtual would answer null here.
        std::optional<Object*> const proto = interp.get_prototype_of(*target);
        if (!proto)
            return std::nullopt;
        if (*proto != nullptr)
            interp.root(Value::object(*proto));
        std::vector<Value> bound_arguments;
        for (std::size_t k = 1; k < args.size(); ++k) {
            interp.root(args[k]);
            bound_arguments.push_back(args[k]);
        }
        auto* bound = interp.heap().allocate<BoundFunction>(*proto, target, argument(args, 0), std::move(bound_arguments));
        interp.root(Value::object(bound));
        double length = 0;
        // HasOwnProperty (§20.2.3.2 step 5) — a proxy target traps it.
        std::optional<std::optional<PropertyDescriptor>> const own_length
            = interp.get_own_property(*target, PropertyKey::atom(interp.atoms().length));
        if (!own_length)
            return std::nullopt;
        if (own_length->has_value()) {
            std::optional<Value> const target_length = interp.get(*target, PropertyKey::atom(interp.atoms().length));
            if (!target_length)
                return std::nullopt;
            if (target_length->is_number()) {
                double const number = target_length->as_number();
                if (number == std::numeric_limits<double>::infinity())
                    length = number;
                else if (number == -std::numeric_limits<double>::infinity())
                    length = 0;
                else
                    length = std::max(0.0, Interpreter::to_integer_or_infinity(number) - static_cast<double>(args.empty() ? 0 : args.size() - 1));
            }
        }
        bound->put(PropertyKey::atom(interp.atoms().length), Value::number(length), Configurable);
        std::optional<Value> const target_name = interp.get(*target, PropertyKey::atom(interp.atoms().name));
        if (!target_name)
            return std::nullopt;
        std::u16string name = u"bound ";
        if (target_name->is_string())
            name += target_name->as_string()->view();
        bound->put(PropertyKey::atom(interp.atoms().name), Value::string(interp.string(std::u16string_view(name))), Configurable);
        return Value::object(bound);
    });
    define_method(in, prototype, "call", 1, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        if (!Interpreter::is_callable(this_value))
            return interp.throw_type_error("Function.prototype.call was called on " + interp.describe(this_value) + ", which is not a function");
        std::span<Value const> const rest = args.size() > 1 ? args.subspan(1) : std::span<Value const>();
        return interp.call(this_value, argument(args, 0), rest);
    });
    define_method(in, prototype, "toString", 0, [](Interpreter& interp, Value const& this_value, Args) -> std::optional<Value> {
        return function_to_string(interp, this_value);
    });
    define_symbol_method(
        in, prototype, in.atoms().symbol_has_instance, "[Symbol.hasInstance]", 1,
        [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
            std::optional<bool> const result = interp.ordinary_has_instance(this_value, argument(args, 0));
            if (!result)
                return std::nullopt;
            return Value::boolean(*result);
        },
        frozen_attributes);
    // `arguments` and `caller`: §10.2.4 puts %ThrowTypeError% here, and
    // leaves a sloppy function's own pair to the implementation (§17.1).
    // V8 (Chrome, Node) gives a function neither of its own and answers
    // both here instead, with a getter and a setter of their own: a plain
    // function of sloppy code reads null, anything else throws. The same
    // shape, the same answers, in the order V8 lists them. (Three test262
    // tests ask for %ThrowTypeError% itself here; V8 fails them too.)
    for (std::string_view const name : { std::string_view("arguments"), std::string_view("caller") }) {
        define_accessor(
            in, prototype, name,
            [](Interpreter& interp, Value const& this_value, Args) -> std::optional<Value> {
                if (!has_legacy_reflection(this_value))
                    return interp.throw_type_error(legacy_reflection_refusal);
                return Value::null();
            },
            [](Interpreter& interp, Value const& this_value, Args) -> std::optional<Value> {
                if (!has_legacy_reflection(this_value))
                    return interp.throw_type_error(legacy_reflection_refusal);
                return Value::undefined();
            });
    }
}

// --------------------------------------------------------------- Error

void install_error(Interpreter& in)
{
    Intrinsics& i = in.intrinsics();
    Heap::NoCollect const guard(in.heap());
    struct Spec {
        ErrorType type;
        std::string_view name;
    };
    constexpr Spec specs[] = {
        { ErrorType::Error, "Error" },
        { ErrorType::EvalError, "EvalError" },
        { ErrorType::RangeError, "RangeError" },
        { ErrorType::ReferenceError, "ReferenceError" },
        { ErrorType::SyntaxError, "SyntaxError" },
        { ErrorType::TypeError, "TypeError" },
        { ErrorType::UriError, "URIError" },
    };
    for (Spec const& spec : specs) {
        ErrorType const type = spec.type;
        Object& prototype = *i.error_prototypes[error_index(type)];
        NativeFunction* constructor = define_constructor(
            in, spec.name, 1, prototype,
            [type](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
                // §20.5.1.1 step 1: called as a function, new.target is
                // the constructor itself.
                return construct_error(interp, type, args, interp.intrinsics().error_constructors[error_index(type)]);
            },
            [type](Interpreter& interp, Args args, Object* new_target) -> std::optional<Value> {
                return construct_error(interp, type, args, new_target);
            });
        i.error_constructors[error_index(type)] = constructor;
        if (type == ErrorType::Error) {
            i.error_constructor = constructor;
            // Error.isError (ES2026, §20.5.2.1): whether the value carries [[ErrorData]].
            define_method(in, *constructor, "isError", 1, [](Interpreter&, Value const&, Args args) -> std::optional<Value> {
                Value const v = argument(args, 0);
                return Value::boolean(v.is_object() && v.as_object()->is_error());
            });
        } else {
            // §20.5.6.2: a NativeError constructor inherits from %Error%.
            constructor->set_prototype(i.error_constructor);
        }
        prototype.put(PropertyKey::atom(in.atoms().name), Value::string(in.atom(spec.name)), builtin_attributes);
        prototype.put(PropertyKey::atom(in.atoms().message), Value::string(in.atoms().empty), builtin_attributes);
    }
    // The error-stack accessor: `stack` reads the text captured at
    // construction, and a write lands as an own data property of the
    // receiver (SetterThatIgnoresPrototypeProperties), never on the
    // prototype itself.
    define_accessor(
        in, *i.error_prototype, "stack",
        [](Interpreter& interp, Value const& this_value, Args) -> std::optional<Value> {
            if (!this_value.is_object())
                return interp.throw_type_error("Error.prototype.stack getter called on non-object");
            Object* object = this_value.as_object();
            if (!object->is_error())
                return Value::undefined();
            JsString* stack = static_cast<ErrorObject*>(object)->stack();
            return Value::string(stack ? stack : interp.atoms().empty);
        },
        [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
            if (!this_value.is_object())
                return interp.throw_type_error("Error.prototype.stack setter called on non-object");
            Value const value = argument(args, 0);
            if (!value.is_string())
                return interp.throw_type_error("Error.prototype.stack setter called with a non-string value");
            Object* object = this_value.as_object();
            if (object == interp.intrinsics().error_prototype)
                return interp.throw_type_error("Error.prototype.stack setter called on Error.prototype itself");
            Interpreter::Roots const roots(interp);
            interp.root(this_value);
            interp.root(value);
            PropertyKey const key = PropertyKey::atom(interp.atoms().stack);
            if (!object->get_own_property(key)) {
                if (!interp.create_data_property(*object, key, value))
                    return std::nullopt;
            } else if (!interp.set(*object, key, value, true)) {
                return std::nullopt;
            }
            return Value::undefined();
        });
    define_method(in, *i.error_prototype, "toString", 0, [](Interpreter& interp, Value const& this_value, Args) -> std::optional<Value> {
        // §20.5.3.4.
        if (!this_value.is_object())
            return interp.throw_type_error("Error.prototype.toString requires that 'this' be an Object");
        Interpreter::Roots const roots(interp);
        interp.root(this_value);
        std::optional<Value> const name_value = interp.get(this_value, PropertyKey::atom(interp.atoms().name));
        if (!name_value)
            return std::nullopt;
        interp.root(*name_value);
        std::u16string name = u"Error";
        if (!name_value->is_undefined()) {
            std::optional<JsString*> const text = interp.to_string(*name_value);
            if (!text)
                return std::nullopt;
            name = (*text)->data();
        }
        std::optional<Value> const message_value = interp.get(this_value, PropertyKey::atom(interp.atoms().message));
        if (!message_value)
            return std::nullopt;
        interp.root(*message_value);
        std::u16string message;
        if (!message_value->is_undefined()) {
            std::optional<JsString*> const text = interp.to_string(*message_value);
            if (!text)
                return std::nullopt;
            message = (*text)->data();
        }
        if (name.empty())
            return Value::string(interp.string(std::u16string_view(message)));
        if (message.empty())
            return Value::string(interp.string(std::u16string_view(name)));
        return Value::string(interp.string(std::u16string_view(name + u": " + message)));
    });
}

// -------------------------------------------------------------- Symbol

void install_symbol(Interpreter& in)
{
    Intrinsics& i = in.intrinsics();
    Heap::NoCollect const guard(in.heap());
    Object& prototype = *i.symbol_prototype;
    NativeFunction* constructor = define_constructor(
        in, "Symbol", 0, prototype,
        [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
            // §20.4.1.1: a fresh symbol with the description's string.
            Value const description = argument(args, 0);
            JsString* text = nullptr;
            if (!description.is_undefined()) {
                std::optional<JsString*> const converted = interp.to_string(description);
                if (!converted)
                    return std::nullopt;
                text = *converted;
            }
            return Value::symbol(interp.heap().symbol(text));
        },
        [](Interpreter& interp, Args, Object*) -> std::optional<Value> {
            return interp.throw_type_error("Symbol is not a constructor");
        });
    i.symbol_constructor = constructor;
    define_method(in, *constructor, "for", 1, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        // §20.4.2.2: one symbol per key, in the registry every realm shares.
        std::optional<JsString*> const key_string = interp.to_string(argument(args, 0));
        if (!key_string)
            return std::nullopt;
        Object& registry = *interp.symbol_registry();
        PropertyKey const key = interp.heap().key(*key_string);
        if (PropertyRef const existing = registry.find_own(key))
            return existing->value;
        Heap::NoCollect const no_collect(interp.heap());
        Symbol* symbol = interp.heap().symbol(interp.heap().atom(*key_string));
        registry.put(key, Value::symbol(symbol));
        return Value::symbol(symbol);
    });
    define_method(in, *constructor, "keyFor", 1, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        Value const symbol = argument(args, 0);
        if (!symbol.is_symbol())
            return interp.throw_type_error(interp.describe(symbol) + " is not a symbol");
        for (Property const& property : interp.symbol_registry()->properties()) {
            if (property.value == symbol)
                return Value::string(interp.heap().key_to_string(property.key));
        }
        return Value::undefined();
    });
    struct WellKnown {
        std::string_view name;
        Symbol* symbol;
    };
    WellKnownAtoms const& atoms = in.atoms();
    WellKnown const well_known[] = {
        { "iterator", atoms.symbol_iterator },
        { "toPrimitive", atoms.symbol_to_primitive },
        { "toStringTag", atoms.symbol_to_string_tag },
        { "hasInstance", atoms.symbol_has_instance },
        { "isConcatSpreadable", atoms.symbol_is_concat_spreadable },
        { "match", atoms.symbol_match },
        { "matchAll", atoms.symbol_match_all },
        { "replace", atoms.symbol_replace },
        { "search", atoms.symbol_search },
        { "split", atoms.symbol_split },
        { "species", atoms.symbol_species },
        { "unscopables", atoms.symbol_unscopables },
        { "asyncIterator", atoms.symbol_async_iterator },
        { "dispose", atoms.symbol_dispose },
        { "asyncDispose", atoms.symbol_async_dispose },
    };
    for (WellKnown const& entry : well_known)
        constructor->put(in.key(entry.name), Value::symbol(entry.symbol), frozen_attributes);

    define_method(in, prototype, "toString", 0, [](Interpreter& interp, Value const& this_value, Args) -> std::optional<Value> {
        std::optional<Symbol*> const symbol = this_symbol_value(interp, this_value, "toString");
        if (!symbol)
            return std::nullopt;
        return Value::string(symbol_descriptive_string(interp, **symbol));
    });
    define_method(in, prototype, "valueOf", 0, [](Interpreter& interp, Value const& this_value, Args) -> std::optional<Value> {
        std::optional<Symbol*> const symbol = this_symbol_value(interp, this_value, "valueOf");
        if (!symbol)
            return std::nullopt;
        return Value::symbol(*symbol);
    });
    define_accessor(in, prototype, "description", [](Interpreter& interp, Value const& this_value, Args) -> std::optional<Value> {
        std::optional<Symbol*> const symbol = this_symbol_value(interp, this_value, "description");
        if (!symbol)
            return std::nullopt;
        JsString* description = (*symbol)->description();
        return description ? Value::string(description) : Value::undefined();
    });
    define_symbol_method(
        in, prototype, atoms.symbol_to_primitive, "[Symbol.toPrimitive]", 1,
        [](Interpreter& interp, Value const& this_value, Args) -> std::optional<Value> {
            std::optional<Symbol*> const symbol = this_symbol_value(interp, this_value, "[Symbol.toPrimitive]");
            if (!symbol)
                return std::nullopt;
            return Value::symbol(*symbol);
        },
        Configurable);
    prototype.put(PropertyKey::symbol(atoms.symbol_to_string_tag), Value::string(in.atom("Symbol")), Configurable);
}

// ----------------------------------------------------------- the realm

void install_intrinsics(Interpreter& in)
{
    // §9.3.2 CreateIntrinsics, in dependency order: every prototype
    // exists before any constructor or method, since the makers reach
    // for them, and the whole build defers collection — nothing made
    // here is garbage, and rooting each of a few hundred cells by hand
    // would only be a way to forget one.
    Heap& heap = in.heap();
    Heap::NoCollect const guard(heap);
    Intrinsics& i = in.intrinsics();
    WellKnownAtoms const& atoms = in.atoms();

    i.object_prototype = heap.allocate<Object>(nullptr);
    auto* const function_prototype = heap.allocate<NativeFunction>(i.object_prototype, [](Interpreter&, Value const&, Args) -> std::optional<Value> {
        return Value::undefined();
    });
    function_prototype->set_realm(in.current_realm());
    i.function_prototype = function_prototype;
    i.function_prototype->put(PropertyKey::atom(atoms.length), Value::number(0), Configurable);
    i.function_prototype->put(PropertyKey::atom(atoms.name), Value::string(atoms.empty), Configurable);
    // §23.1.3: Array.prototype is itself an Array exotic object; §22.1.3:
    // String.prototype a String one, wrapping the empty string.
    i.array_prototype = heap.allocate<ArrayObject>(i.object_prototype);
    i.string_prototype = heap.allocate<StringObject>(i.object_prototype, atoms.empty);
    i.number_prototype = heap.allocate<PrimitiveObject>(i.object_prototype, Object::Class::Number, Value::number(0));
    i.boolean_prototype = heap.allocate<PrimitiveObject>(i.object_prototype, Object::Class::Boolean, Value::boolean(false));
    i.symbol_prototype = heap.allocate<Object>(i.object_prototype);
    i.error_prototype = heap.allocate<Object>(i.object_prototype);
    for (std::size_t k = 0; k < 7; ++k)
        i.error_prototypes[k] = k == 0 ? i.error_prototype : heap.allocate<Object>(i.error_prototype);
    i.date_prototype = heap.allocate<Object>(i.object_prototype);
    i.regexp_prototype = heap.allocate<Object>(i.object_prototype);
    i.arguments_prototype = i.object_prototype;

    // The global object and the object environment over it (§9.1.1.4);
    // the evaluator adds the declarative record for lexicals in front.
    i.global = heap.allocate<Object>(i.object_prototype, Object::Class::Global);
    i.global_environment = heap.allocate<Environment>(nullptr, i.global);
    i.global_environment->set_this(Value::object(i.global));

    // %ThrowTypeError% (§10.2.4.1): frozen, and its length and name are
    // not even configurable.
    i.throw_type_error = in.new_native("", 0, [](Interpreter& interp, Value const&, Args) -> std::optional<Value> {
        return interp.throw_type_error("'caller', 'callee', and 'arguments' properties may not be accessed on strict mode functions or the arguments objects for calls to them");
    });
    i.throw_type_error->put(PropertyKey::atom(atoms.length), Value::number(0), frozen_attributes);
    i.throw_type_error->put(PropertyKey::atom(atoms.name), Value::string(atoms.empty), frozen_attributes);
    i.throw_type_error->prevent_extensions();

    install_object(in);
    install_function(in);
    install_error(in);
    install_symbol(in);
    install_boolean(in);
    install_number(in);
    install_bigint(in);
    install_math(in);
    install_global_functions(in);
    install_array(in);
    install_string(in);
    install_regexp(in);
    install_json(in);
    install_date(in);
    install_iterators(in);
    install_iterator_helpers(in);
    install_collections(in);
    install_array_buffer(in);
    install_typed_arrays(in);
    install_data_view(in);
    install_shared_memory(in);
    install_promise(in);
    install_disposable(in);
    install_generators(in);
    install_reflect(in);
    install_proxy(in);
    install_intl(in);
    install_webassembly(in);
    install_console(in);
}

}
