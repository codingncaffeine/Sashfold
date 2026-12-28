#include "js/Interpreter.h"

// The abstract operations of §7 — type conversion, testing and comparison,
// the operations on objects — plus the interpreter's makers and throwers.
// Everything that can run script returns std::optional; the pieces that
// cannot are static. The evaluator itself lives in Interpreter.cpp.

#include "js/Intl.h"
#include "js/MissCensus.h"
#include "js/Module.h"
#include "js/Object.h"
#include "js/Runtime.h"
#include "js/Strings.h"

#include <algorithm>
#include <cmath>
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

namespace {

constexpr double max_safe_integer = 9007199254740991.0; // 2^53 − 1
constexpr double two_to_the_32 = 4294967296.0;

std::size_t error_index(ErrorType type)
{
    return static_cast<std::size_t>(type);
}

// A data property's value found along the prototype chain without
// running script: an accessor stops the search, since reading it would.
std::optional<Value> data_property_up_chain(Object const& object, PropertyKey const& key)
{
    for (Object const* link = &object; link != nullptr; link = link->prototype()) {
        PropertyRef const property = link->find_own(key);
        if (property == nullptr)
            continue;
        if (property->accessor)
            return std::nullopt;
        return property->value;
    }
    return std::nullopt;
}

std::string class_name(Object const& object)
{
    switch (object.class_id()) {
    case Object::Class::Object: return "Object";
    case Object::Class::Array: return "Array";
    case Object::Class::Function: return "Function";
    case Object::Class::BoundFunction: return "Function";
    case Object::Class::Error: return "Error";
    case Object::Class::Boolean: return "Boolean";
    case Object::Class::Number: return "Number";
    case Object::Class::String: return "String";
    case Object::Class::Symbol: return "Symbol";
    case Object::Class::BigInt: return "BigInt";
    case Object::Class::Date: return "Date";
    case Object::Class::RegExp: return "RegExp";
    case Object::Class::Arguments: return "Arguments";
    case Object::Class::ArrayIterator: return "Array Iterator";
    case Object::Class::StringIterator: return "String Iterator";
    case Object::Class::RegExpStringIterator: return "RegExp String Iterator";
    case Object::Class::WeakRef: return "WeakRef";
    case Object::Class::FinalizationRegistry: return "FinalizationRegistry";
    case Object::Class::Map: return "Map";
    case Object::Class::Set: return "Set";
    case Object::Class::WeakMap: return "WeakMap";
    case Object::Class::WeakSet: return "WeakSet";
    case Object::Class::CollectionIterator: return "Collection Iterator";
    case Object::Class::Promise: return "Promise";
    case Object::Class::Generator: return "Generator";
    case Object::Class::AsyncGenerator: return "AsyncGenerator";
    case Object::Class::AsyncContext: return "Object";
    case Object::Class::AsyncFromSyncIterator: return "Async-from-Sync Iterator";
    case Object::Class::Math: return "Math";
    case Object::Class::Json: return "JSON";
    case Object::Class::Global: return "global";
    case Object::Class::Host: return "Object";
    case Object::Class::ArrayBuffer: return "ArrayBuffer";
    case Object::Class::TypedArray: return std::string(element_type_name(static_cast<TypedArrayObject const&>(object).element_type()));
    case Object::Class::DataView: return "DataView";
    case Object::Class::ModuleNamespace: return "Module";
    // A proxy's kind is its target's, but asking would run a trap and
    // this text is made without running script (it is what `describe`
    // reports in a message).
    case Object::Class::Proxy: return "Object";
    case Object::Class::Intl: return std::string(intl_kind_name(static_cast<IntlObject const&>(object).kind()));
    case Object::Class::DisposableStack: return "DisposableStack";
    case Object::Class::IteratorHelper: return "Iterator Helper";
    case Object::Class::WrappedIterator: return "Object";
    }
    return "Object";
}

} // namespace

// ------------------------------------------------------- shared helpers

std::string key_description(PropertyKey const& key)
{
    switch (key.kind()) {
    case PropertyKey::Kind::Atom:
        return key.as_atom()->to_utf8();
    case PropertyKey::Kind::Index:
        return std::to_string(key.as_index());
    case PropertyKey::Kind::Symbol: {
        JsString const* description = key.as_symbol()->description();
        return "Symbol(" + (description ? description->to_utf8() : std::string()) + ")";
    }
    }
    return "";
}

std::string value_description(Interpreter& interpreter, Value const& value)
{
    return interpreter.describe(value);
}

// ----------------------------------------------------------- throwing

std::nullopt_t Interpreter::throw_value(Value value)
{
    m_exception = value;
    m_has_exception = true;
    // Every exception the engine raises passes here, whether the page goes
    // on to catch it or not. A page that swallows what it cannot do leaves
    // no other trace, so this is the only place a count of them can be
    // taken (SASHFOLD_THROW_TRACE=1 prints each one).
    ++m_throws;
    if (m_throw_watcher)
        m_throw_watcher(value);
    return std::nullopt;
}

std::nullopt_t Interpreter::throw_error(ErrorType type, std::string_view message)
{
    return throw_value(Value::object(new_error(type, message)));
}

Value Interpreter::take_exception()
{
    Value const value = m_exception;
    clear_exception();
    return value;
}

void Interpreter::clear_exception()
{
    m_exception = Value::undefined();
    m_has_exception = false;
}

// ------------------------------------------------------------- makers

Object* Interpreter::new_object(Object* prototype, std::uint32_t slots)
{
    return m_heap->allocate_object(prototype ? prototype : m_realm->intrinsics.object_prototype, slots);
}

ArrayObject* Interpreter::new_array(std::span<Value const> elements)
{
    return m_heap->allocate<ArrayObject>(m_realm->intrinsics.array_prototype, elements);
}

NativeFunction* Interpreter::new_native(std::string_view name, int length, NativeFunction::Callback call,
    NativeFunction::ConstructCallback construct)
{
    // CreateBuiltinFunction (§10.3.3): `length` first, then `name`, both
    // read-only and hidden from enumeration — said to the function, which
    // gives each its room when one is first looked for. The atom for the
    // name may be new, so nothing may collect until the function holds it.
    Heap::NoCollect const guard(*m_heap);
    auto* function = m_heap->allocate<NativeFunction>(m_realm->intrinsics.function_prototype, std::move(call), std::move(construct));
    function->set_realm(m_realm);
    function->set_name_and_length(name.empty() ? atoms().empty : m_heap->atom(name), length);
    Heap::LazyCensus& census = m_heap->lazy_census();
    ++census.natives_made_at_once;
    if (Heap::lazy_census_asked()) [[unlikely]]
        ++census.at_once_names[std::string(name)];
    return function;
}

NativeFunction* Interpreter::new_native(NativeSpec const& spec, PropertyKey const& key, NativeFunction::Role role, Object* home)
{
    Heap::NoCollect const guard(*m_heap);
    auto* function = m_heap->allocate<NativeFunction>(m_realm->intrinsics.function_prototype, spec, key, role, home);
    function->set_realm(m_realm);
    if (!lazy_natives())
        function->settle_pending();
    Heap::LazyCensus& census = m_heap->lazy_census();
    ++census.natives_made_at_once;
    if (Heap::lazy_census_asked()) [[unlikely]]
        ++census.at_once_names[key.is_atom() ? key.as_atom()->to_utf8() : std::string("(symbol or index)")];
    return function;
}

ClosureFunction* Interpreter::new_closure(std::string_view name, int length, std::vector<Value> slots, ClosureFunction::Callback callback)
{
    Heap::NoCollect const guard(*m_heap);
    auto* function = m_heap->allocate<ClosureFunction>(m_realm->intrinsics.function_prototype, std::move(slots), std::move(callback));
    function->set_realm(m_realm);
    function->set_name_and_length(name.empty() ? atoms().empty : m_heap->atom(name), length);
    return function;
}

Object* Interpreter::new_error(ErrorType type, std::string_view message)
{
    Heap::NoCollect const guard(*m_heap);
    return new_error(type, m_heap->string(message));
}

Object* Interpreter::new_error(ErrorType type, JsString* message)
{
    // The error's own `message` (§20.5.1.1 step 3) and the non-standard
    // `stack` every engine gives it: the "Name: message" line and the
    // functions running now (stack_text).
    Heap::NoCollect const guard(*m_heap);
    auto* error = m_heap->allocate<ErrorObject>(m_realm->intrinsics.error_prototypes[error_index(type)]);
    if (message)
        error->put(PropertyKey::atom(atoms().message), Value::string(message), builtin_attributes);
    std::string const line = stack_text(Value::object(error));
    error->set_stack(m_heap->string(std::string_view(line)));
    return error;
}

// -------------------------------------------------------------- typeof

JsString* Interpreter::type_of(Value const& value)
{
    // §13.5.3 table 41: a callable object is "function", every other
    // object — null among them — is "object".
    switch (value.type()) {
    case Value::Type::Undefined:
        return atoms().undefined;
    case Value::Type::Null:
        return atoms().object;
    case Value::Type::Boolean:
        return atoms().boolean;
    case Value::Type::Number:
        return atoms().number;
    case Value::Type::String:
        return atoms().string;
    case Value::Type::Symbol:
        return atoms().symbol;
    case Value::Type::BigInt:
        return atoms().bigint;
    case Value::Type::Object:
        // Annex B.3.7: typeof document.all is "undefined", the other half of
        // [[IsHTMLDDA]] alongside its ToBoolean and its loose equality.
        if (value.as_object()->is_html_dda())
            return atoms().undefined;
        return value.as_object()->is_callable() ? atoms().function : atoms().object;
    case Value::Type::Empty:
        break;
    }
    return atoms().undefined;
}

// --------------------------------------------------- type conversion §7.1

bool Interpreter::to_boolean(Value const& value)
{
    // §7.1.2: only the falsy set fails — undefined, null, false, ±0, NaN
    // and the empty string; every object and every symbol is true.
    switch (value.type()) {
    case Value::Type::Undefined:
    case Value::Type::Null:
    case Value::Type::Empty:
        return false;
    case Value::Type::Boolean:
        return value.as_boolean();
    case Value::Type::Number:
        return value.as_number() != 0 && !std::isnan(value.as_number());
    case Value::Type::String:
        return !value.as_string()->is_empty();
    case Value::Type::BigInt:
        return !value.as_bigint()->value().is_zero();
    case Value::Type::Symbol:
        return true;
    case Value::Type::Object:
        // Annex B.3.7: `document.all`'s [[IsHTMLDDA]] slot makes it the one
        // object in the language that is falsy.
        return !value.as_object()->is_html_dda();
    }
    return false;
}

std::optional<Value> Interpreter::to_primitive(Value const& input, PreferredType hint)
{
    // §7.1.1: an object asks its @@toPrimitive first, with the hint
    // spelled out; a method that answers with an object is a TypeError.
    // Without one, OrdinaryToPrimitive with "default" read as "number".
    if (!input.is_object())
        return input;
    Roots const roots(*this);
    root(input);
    std::optional<Value> const exotic = get_method(input, PropertyKey::symbol(atoms().symbol_to_primitive));
    if (!exotic)
        return std::nullopt;
    if (!exotic->is_undefined()) {
        root(*exotic);
        std::string_view const name = hint == PreferredType::Default ? "default" : hint == PreferredType::Number ? "number" : "string";
        Value const arguments[1] = { Value::string(m_heap->atom(name)) };
        std::optional<Value> const result = call(*exotic, input, arguments);
        if (!result)
            return std::nullopt;
        if (result->is_object())
            return throw_type_error("Cannot convert object to primitive value");
        return *result;
    }
    return ordinary_to_primitive(*input.as_object(), hint == PreferredType::Default ? PreferredType::Number : hint);
}

std::optional<Value> Interpreter::ordinary_to_primitive(Object& object, PreferredType hint)
{
    // §7.1.1.1: valueOf then toString, or the reverse for a string hint;
    // the first callable one whose answer is not an object wins.
    JsString* const order[2] = {
        hint == PreferredType::String ? atoms().to_string : atoms().value_of,
        hint == PreferredType::String ? atoms().value_of : atoms().to_string,
    };
    Roots const roots(*this);
    Value const self = Value::object(&object);
    root(self);
    for (JsString* name : order) {
        std::optional<Value> const method = get(self, PropertyKey::atom(name));
        if (!method)
            return std::nullopt;
        if (!is_callable(*method))
            continue;
        root(*method);
        std::optional<Value> const result = call(*method, self, {});
        if (!result)
            return std::nullopt;
        if (!result->is_object())
            return *result;
    }
    return throw_type_error("Cannot convert object to primitive value");
}

std::optional<double> Interpreter::to_number(Value const& value)
{
    // §7.1.4.
    switch (value.type()) {
    case Value::Type::Undefined:
    case Value::Type::Empty:
        return std::numeric_limits<double>::quiet_NaN();
    case Value::Type::Null:
        return 0.0;
    case Value::Type::Boolean:
        return value.as_boolean() ? 1.0 : 0.0;
    case Value::Type::Number:
        return value.as_number();
    case Value::Type::String:
        return string_to_number(value.as_string()->view());
    case Value::Type::Symbol:
        return throw_type_error("Cannot convert a Symbol value to a number");
    case Value::Type::BigInt:
        return throw_type_error("Cannot convert a BigInt value to a number");
    case Value::Type::Object: {
        std::optional<Value> const primitive = to_primitive(value, PreferredType::Number);
        if (!primitive)
            return std::nullopt;
        return to_number(*primitive);
    }
    }
    return std::numeric_limits<double>::quiet_NaN();
}

std::optional<Value> Interpreter::to_numeric(Value const& value)
{
    // §7.1.3: the primitive, kept when it is a BigInt, a Number otherwise.
    std::optional<Value> const primitive = to_primitive(value, PreferredType::Number);
    if (!primitive)
        return std::nullopt;
    if (primitive->is_bigint())
        return *primitive;
    std::optional<double> const number = to_number(*primitive);
    if (!number)
        return std::nullopt;
    return Value::number(*number);
}

std::optional<BigInt*> Interpreter::to_bigint(Value const& value)
{
    // §7.1.13.
    std::optional<Value> const primitive = to_primitive(value, PreferredType::Number);
    if (!primitive)
        return std::nullopt;
    switch (primitive->type()) {
    case Value::Type::Undefined:
    case Value::Type::Null:
    case Value::Type::Empty:
        return throw_type_error("Cannot convert " + std::string(primitive->is_null() ? "null" : "undefined") + " to a BigInt");
    case Value::Type::Boolean:
        return m_heap->bigint(BigInteger::from_int64(primitive->as_boolean() ? 1 : 0));
    case Value::Type::BigInt:
        return primitive->as_bigint();
    case Value::Type::Number:
        return throw_type_error("Cannot convert " + number_to_utf8(primitive->as_number()) + " to a BigInt");
    case Value::Type::String: {
        std::optional<BigInteger> parsed = BigInteger::from_string(primitive->as_string()->view());
        if (!parsed)
            return throw_syntax_error("Cannot convert " + primitive->as_string()->to_utf8() + " to a BigInt");
        return m_heap->bigint(std::move(*parsed));
    }
    case Value::Type::Symbol:
        return throw_type_error("Cannot convert a Symbol value to a BigInt");
    case Value::Type::Object:
        break;
    }
    return throw_type_error("Cannot convert object to a BigInt");
}

Value Interpreter::bigint(BigInteger value)
{
    return Value::bigint(m_heap->bigint(std::move(value)));
}

double Interpreter::to_integer_or_infinity(double number)
{
    // §7.1.5: NaN becomes 0, the infinities stay, the rest truncate; −0
    // comes out as +0.
    if (std::isnan(number))
        return 0.0;
    if (std::isinf(number))
        return number;
    double const truncated = std::trunc(number);
    return truncated == 0 ? 0.0 : truncated;
}

std::optional<double> Interpreter::to_integer_or_infinity(Value const& value)
{
    std::optional<double> const number = to_number(value);
    if (!number)
        return std::nullopt;
    return to_integer_or_infinity(*number);
}

std::int32_t Interpreter::double_to_int32(double number)
{
    // §7.1.6: modulo 2^32 on the truncated value, then the high bit read
    // as a sign. The unsigned-to-signed step is the modular conversion
    // the language guarantees.
    // (A number a 64-bit integer holds — nearly every one a script hands
    // to a bitwise operator — truncates exactly, and its low 32 bits are
    // the value modulo 2^32. A NaN fails both comparisons.)
    if (number >= -9223372036854775808.0 && number < 9223372036854775808.0)
        return static_cast<std::int32_t>(static_cast<std::uint32_t>(static_cast<std::uint64_t>(static_cast<std::int64_t>(number))));
    if (std::isnan(number) || std::isinf(number))
        return 0;
    double modulo = std::fmod(std::trunc(number), two_to_the_32);
    if (modulo < 0)
        modulo += two_to_the_32;
    return static_cast<std::int32_t>(static_cast<std::uint32_t>(modulo));
}

std::uint32_t Interpreter::double_to_uint32(double number)
{
    // §7.1.7.
    if (number >= -9223372036854775808.0 && number < 9223372036854775808.0)
        return static_cast<std::uint32_t>(static_cast<std::uint64_t>(static_cast<std::int64_t>(number)));
    if (std::isnan(number) || std::isinf(number))
        return 0;
    double modulo = std::fmod(std::trunc(number), two_to_the_32);
    if (modulo < 0)
        modulo += two_to_the_32;
    return static_cast<std::uint32_t>(modulo);
}

std::optional<std::int32_t> Interpreter::to_int32(Value const& value)
{
    std::optional<double> const number = to_number(value);
    if (!number)
        return std::nullopt;
    return double_to_int32(*number);
}

std::optional<std::uint32_t> Interpreter::to_uint32(Value const& value)
{
    std::optional<double> const number = to_number(value);
    if (!number)
        return std::nullopt;
    return double_to_uint32(*number);
}

std::optional<double> Interpreter::to_length(Value const& value)
{
    // §7.1.20: clamped into 0 … 2^53 − 1.
    std::optional<double> const integer = to_integer_or_infinity(value);
    if (!integer)
        return std::nullopt;
    if (*integer <= 0)
        return 0.0;
    return std::min(*integer, max_safe_integer);
}

std::optional<double> Interpreter::to_index(Value const& value, std::string_view range_message)
{
    // §7.1.22: undefined is 0; anything outside 0 … 2^53 − 1 is a
    // RangeError rather than a clamp.
    if (value.is_undefined())
        return 0.0;
    std::optional<double> const integer = to_integer_or_infinity(value);
    if (!integer)
        return std::nullopt;
    if (*integer < 0 || *integer > max_safe_integer) {
        std::string message(range_message);
        if (std::size_t const at = message.find('%'); at != std::string::npos)
            message.replace(at, 1, number_to_utf8(*integer));
        return throw_range_error(message);
    }
    return *integer;
}

std::optional<JsString*> Interpreter::to_string(Value const& value)
{
    // §7.1.17.
    switch (value.type()) {
    case Value::Type::Undefined:
    case Value::Type::Empty:
        return atoms().undefined;
    case Value::Type::Null:
        return atoms().null;
    case Value::Type::Boolean:
        return value.as_boolean() ? atoms().true_ : atoms().false_;
    case Value::Type::Number: {
        double const number = value.as_number();
        if (std::isnan(number))
            return atoms().nan;
        if (number == 0)
            return atoms().zero;
        if (std::isinf(number))
            return number > 0 ? atoms().infinity : atoms().negative_infinity;
        return m_heap->string(number_to_string(number));
    }
    case Value::Type::String:
        return value.as_string();
    case Value::Type::Symbol:
        return throw_type_error("Cannot convert a Symbol value to a string");
    case Value::Type::BigInt:
        return m_heap->string(std::string_view(value.as_bigint()->value().to_string()));
    case Value::Type::Object: {
        std::optional<Value> const primitive = to_primitive(value, PreferredType::String);
        if (!primitive)
            return std::nullopt;
        return to_string(*primitive);
    }
    }
    return atoms().undefined;
}

std::optional<Object*> Interpreter::to_object(Value const& value)
{
    // §7.1.18: a primitive is boxed in a wrapper whose prototype is the
    // realm's; strings get the exotic wrapper with indexed code units.
    switch (value.type()) {
    case Value::Type::Undefined:
    case Value::Type::Null:
    case Value::Type::Empty:
        return throw_type_error("Cannot convert undefined or null to object");
    case Value::Type::Boolean:
        return m_heap->allocate<PrimitiveObject>(m_realm->intrinsics.boolean_prototype, Object::Class::Boolean, value);
    case Value::Type::Number:
        return m_heap->allocate<PrimitiveObject>(m_realm->intrinsics.number_prototype, Object::Class::Number, value);
    case Value::Type::String:
        return m_heap->allocate<StringObject>(m_realm->intrinsics.string_prototype, value.as_string());
    case Value::Type::Symbol:
        return m_heap->allocate<PrimitiveObject>(m_realm->intrinsics.symbol_prototype, Object::Class::Symbol, value);
    case Value::Type::BigInt:
        return m_heap->allocate<PrimitiveObject>(m_realm->intrinsics.bigint_prototype, Object::Class::BigInt, value);
    case Value::Type::Object:
        return value.as_object();
    }
    return throw_type_error("Cannot convert undefined or null to object");
}

std::optional<PropertyKey> Interpreter::to_property_key(Value const& value)
{
    // §7.1.19: a primitive with a string hint, a symbol kept as itself;
    // the heap decides between an atom and an array index.
    switch (value.type()) {
    case Value::Type::String:
        return m_heap->key(value.as_string());
    case Value::Type::Symbol:
        return PropertyKey::symbol(value.as_symbol());
    case Value::Type::Number:
        if (value.is_int32() && value.as_int32() >= 0)
            return PropertyKey::index(static_cast<std::uint32_t>(value.as_int32()));
        return m_heap->key(value.as_number());
    case Value::Type::BigInt:
        return m_heap->key(std::string_view(value.as_bigint()->value().to_string()));
    default:
        break;
    }
    std::optional<Value> const primitive = to_primitive(value, PreferredType::String);
    if (!primitive)
        return std::nullopt;
    if (primitive->is_symbol())
        return PropertyKey::symbol(primitive->as_symbol());
    std::optional<JsString*> const string = to_string(*primitive);
    if (!string)
        return std::nullopt;
    return m_heap->key(*string);
}

// ---------------------------------------------- operations on objects §7.3

std::optional<Value> Interpreter::get(Value const& base, PropertyKey const& key)
{
    // GetV (§7.3.3): a primitive reads through its wrapper's prototype
    // with itself as the receiver, so a getter sees the primitive. A
    // string's own code units and length are answered here without a
    // wrapper.
    switch (base.type()) {
    case Value::Type::Object:
        return base.as_object()->get(*this, key, base);
    case Value::Type::Undefined:
    case Value::Type::Null:
    case Value::Type::Empty:
        return throw_type_error("Cannot read properties of " + std::string(base.is_null() ? "null" : "undefined")
            + " (reading '" + key_description(key) + "')");
    case Value::Type::String: {
        JsString* string = base.as_string();
        if (key.is_index() && key.as_index() < string->length())
            return Value::string(m_heap->unit_string(string->view()[key.as_index()]));
        if (key.is_atom() && key.as_atom() == atoms().length)
            return Value::number(static_cast<double>(string->length()));
        return m_realm->intrinsics.string_prototype->get(*this, key, base);
    }
    case Value::Type::Number:
        return m_realm->intrinsics.number_prototype->get(*this, key, base);
    case Value::Type::Boolean:
        return m_realm->intrinsics.boolean_prototype->get(*this, key, base);
    case Value::Type::Symbol:
        return m_realm->intrinsics.symbol_prototype->get(*this, key, base);
    case Value::Type::BigInt:
        return m_realm->intrinsics.bigint_prototype->get(*this, key, base);
    }
    return Value::undefined();
}

std::optional<Value> Interpreter::get(Value const& base, std::string_view name)
{
    return get(base, m_heap->key(name));
}

std::optional<Value> Interpreter::get(Object& object, PropertyKey const& key)
{
    return object.get(*this, key, Value::object(&object));
}

std::optional<bool> Interpreter::set(Value const& base, PropertyKey const& key, Value const& value, bool strict)
{
    // PutValue on a property reference (§6.2.5.6): a primitive base is
    // boxed for the lookup but stays the receiver, so a setter on the
    // prototype runs and a plain write has nowhere to land — silently in
    // sloppy code, a TypeError in strict.
    if (base.is_nullish() || base.is_empty())
        return throw_type_error("Cannot set properties of " + std::string(base.is_null() ? "null" : "undefined")
            + " (setting '" + key_description(key) + "')");
    Roots const roots(*this);
    root(base);
    root(value);
    Object* target = nullptr;
    if (base.is_object()) {
        target = base.as_object();
    } else {
        std::optional<Object*> const boxed = to_object(base);
        if (!boxed)
            return std::nullopt;
        target = *boxed;
        root(Value::object(target));
    }
    std::optional<bool> const succeeded = target->set(*this, key, value, base);
    if (!succeeded)
        return std::nullopt;
    if (!*succeeded && strict) {
        if (base.is_object())
            return throw_type_error("Cannot assign to read only property '" + key_description(key) + "' of object");
        return throw_type_error("Cannot create property '" + key_description(key) + "' on " + type_of(base)->to_utf8() + " '" + describe(base) + "'");
    }
    return *succeeded;
}

std::optional<bool> Interpreter::set(Object& object, PropertyKey const& key, Value const& value, bool strict)
{
    return set(Value::object(&object), key, value, strict);
}

std::optional<bool> Interpreter::create_data_property(Object& object, PropertyKey const& key, Value const& value, bool or_throw)
{
    // CreateDataProperty (§7.3.5): a fresh writable, enumerable,
    // configurable property, or a TypeError when the object refuses it. A
    // typed array's element converts the value, which may run script.
    PropertyDescriptor const descriptor = PropertyDescriptor::data(value, default_attributes);
    std::optional<bool> defined;
    if (object.is_proxy()) {
        // A proxy's [[DefineOwnProperty]] is the handler's trap (§10.5.6).
        defined = static_cast<ProxyObject&>(object).define_own_property(*this, key, descriptor);
    } else if (object.class_id() == Object::Class::TypedArray) {
        if (std::optional<double> const index = TypedArrayObject::numeric_index(key))
            defined = static_cast<TypedArrayObject&>(object).define_numeric(*this, *index, descriptor);
        else
            defined = object.define_own_property(key, descriptor);
    } else {
        defined = object.define_own_property(key, descriptor);
    }
    if (!defined)
        return std::nullopt;
    bool const ok = *defined;
    if (!ok && or_throw)
        return throw_type_error("Cannot define property " + key_description(key) + ", object is not extensible");
    return ok;
}

std::optional<std::optional<PropertyDescriptor>> Interpreter::get_own_property(Object& object, PropertyKey const& key)
{
    // [[GetOwnProperty]] with the parts that throw: a module namespace's
    // export is read from its binding, which may be in its dead zone
    // (§10.4.6.4), and a proxy's is the handler's trap (§10.5.5).
    if (object.class_id() == Object::Class::ModuleNamespace)
        return static_cast<ModuleNamespaceObject&>(object).get_own_property(*this, key);
    if (object.is_proxy())
        return static_cast<ProxyObject&>(object).get_own_property(*this, key);
    return object.get_own_property(key);
}

std::optional<Interpreter::Listed> Interpreter::own_enumerability(Object& object, PropertyKey const& key)
{
    // A property still waiting for its value answers from the storage: the
    // attributes are there from the start. Only an object whose own
    // [[GetOwnProperty]] is the storage's is asked this way — a proxy runs
    // its trap, a module namespace reads its binding, a host's object may
    // answer a name before its storage does.
    if (object.is_proxy()) {
        if (Object* const behind = static_cast<ProxyObject&>(object).stands_for_own_property(*this, key))
            return own_enumerability(*behind, key);
    } else if (!object.is_host() && object.class_id() != Object::Class::ModuleNamespace) {
        if (PropertyRef const waiting = object.peek_own(key); waiting != nullptr && waiting->lazy != Property::NotLazy)
            return waiting->enumerable() ? Listed::Enumerable : Listed::Hidden;
    }
    std::optional<std::optional<PropertyDescriptor>> const descriptor = get_own_property(object, key);
    if (!descriptor)
        return std::nullopt;
    if (!*descriptor)
        return Listed::Absent;
    return (*descriptor)->enumerable.value_or(false) ? Listed::Enumerable : Listed::Hidden;
}

std::optional<bool> Interpreter::define_own_property(Object& object, PropertyKey const& key, PropertyDescriptor const& descriptor)
{
    // [[DefineOwnProperty]] with the parts that run script and throw: a
    // proxy's is the handler's trap (§10.5.6), a typed array's element
    // converts its value by ToNumber (§10.4.5.3), and ArraySetLength
    // (§10.4.2.4 steps 3–5) wants an array's new length to be the same
    // number as ToUint32 and ToNumber make of it.
    if (object.is_proxy())
        return static_cast<ProxyObject&>(object).define_own_property(*this, key, descriptor);
    if (object.class_id() == Object::Class::TypedArray) {
        if (std::optional<double> const index = TypedArrayObject::numeric_index(key))
            return static_cast<TypedArrayObject&>(object).define_numeric(*this, *index, descriptor);
    }
    if (object.is_array() && key.is_atom() && key.as_atom() == atoms().length && descriptor.value) {
        Roots const roots(*this);
        root(Value::object(&object));
        root(*descriptor.value);
        std::optional<std::uint32_t> const new_length = to_uint32(*descriptor.value);
        if (!new_length)
            return std::nullopt;
        std::optional<double> const number_length = to_number(*descriptor.value);
        if (!number_length)
            return std::nullopt;
        if (static_cast<double>(*new_length) != *number_length)
            return throw_range_error("Invalid array length");
        PropertyDescriptor converted = descriptor;
        converted.value = Value::number(static_cast<double>(*new_length));
        return object.define_own_property(key, converted);
    }
    return object.define_own_property(key, descriptor);
}

std::optional<bool> Interpreter::define_property_or_throw(Object& object, PropertyKey const& key, PropertyDescriptor const& descriptor)
{
    std::optional<bool> const defined = define_own_property(object, key, descriptor);
    if (!defined)
        return std::nullopt;
    if (!*defined)
        return throw_type_error("Cannot redefine property: " + key_description(key));
    return true;
}

// The remaining essential internal methods whose virtual on Object cannot
// throw, each routing a proxy to the method of its that runs the trap.
// Between them and the two wrappers above, every [[…]] a script can reach
// has one entry point that copes with an exotic object running script.

std::optional<Object*> Interpreter::get_prototype_of(Object& object)
{
    if (object.is_proxy())
        return static_cast<ProxyObject&>(object).get_prototype_of(*this);
    return object.prototype();
}

std::optional<bool> Interpreter::set_prototype_of(Object& object, Object* prototype)
{
    if (object.is_proxy())
        return static_cast<ProxyObject&>(object).set_prototype_of(*this, prototype);
    return object.set_prototype(prototype);
}

std::optional<bool> Interpreter::is_extensible(Object& object)
{
    if (object.is_proxy())
        return static_cast<ProxyObject&>(object).is_extensible(*this);
    return object.is_extensible();
}

std::optional<bool> Interpreter::prevent_extensions(Object& object)
{
    if (object.is_proxy())
        return static_cast<ProxyObject&>(object).prevent_extensions(*this);
    object.prevent_extensions();
    return true;
}

std::optional<bool> Interpreter::has_property(Object& object, PropertyKey const& key)
{
    // OrdinaryHasProperty's walk (§10.1.7.1), with the two exotic objects
    // whose [[HasProperty]] is not that walk handed the question instead.
    // A proxy's runs the handler's trap, which no other object can do for
    // it, and it continues the chain itself. A typed array's settles a
    // numeric key alone and answers false without looking further up
    // (§10.4.5.2) — an index past the end is absent however the prototype
    // chain is furnished. Every other exotic object's [[HasProperty]]
    // agrees with its own [[GetOwnProperty]], which is what the walk asks.
    for (Object* link = &object; link != nullptr; link = link->prototype()) {
        if (link->is_proxy())
            return static_cast<ProxyObject*>(link)->has_property(*this, key);
        if (link->class_id() == Object::Class::TypedArray && TypedArrayObject::numeric_index(key))
            return link->has_property(key);
        if (link->get_own_property(key))
            return true;
    }
    if (miss_census_on())
        note_miss(object, key, true);
    return false;
}

std::optional<bool> Interpreter::delete_property(Object& object, PropertyKey const& key)
{
    if (object.is_proxy())
        return static_cast<ProxyObject&>(object).delete_property(*this, key);
    return object.delete_property(key);
}

std::optional<std::vector<PropertyKey>> Interpreter::own_keys(Object& object)
{
    if (object.is_proxy())
        return static_cast<ProxyObject&>(object).own_keys(*this);
    return object.own_keys();
}

std::optional<bool> Interpreter::is_array(Object& object)
{
    // IsArray (§7.2.2): a proxy answers for its target, and so on inward.
    // A proxy's target is fixed when the proxy is made, so the chain was
    // built from the inside out and cannot be circular.
    for (Object* link = &object;;) {
        if (link->is_array())
            return true;
        if (!link->is_proxy())
            return false;
        auto& proxy = static_cast<ProxyObject&>(*link);
        if (proxy.is_revoked())
            return throw_type_error("Cannot perform 'IsArray' on a proxy that has been revoked");
        link = proxy.target();
    }
}

std::optional<bool> Interpreter::delete_property_or_throw(Object& object, PropertyKey const& key)
{
    std::optional<bool> const deleted = delete_property(object, key);
    if (!deleted)
        return std::nullopt;
    if (!*deleted)
        return throw_type_error("Cannot delete property '" + key_description(key) + "' of #<" + class_name(object) + ">");
    return true;
}

std::optional<bool> Interpreter::has_property(Value const& base, PropertyKey const& key)
{
    if (!base.is_object())
        return throw_type_error("Cannot use 'in' operator to search for '" + key_description(key) + "' in " + describe(base));
    return has_property(*base.as_object(), key);
}

std::optional<Value> Interpreter::get_method(Value const& base, PropertyKey const& key)
{
    // §7.3.11: undefined and null both read as "no method"; anything
    // else present must be callable.
    std::optional<Value> const function = get(base, key);
    if (!function)
        return std::nullopt;
    if (function->is_nullish())
        return Value::undefined();
    if (!is_callable(*function))
        return throw_type_error(key_description(key) + " is not a function");
    return *function;
}

std::optional<Function*> Interpreter::get_function(Value const& base, PropertyKey const& key)
{
    std::optional<Value> const function = get_method(base, key);
    if (!function)
        return std::nullopt;
    if (function->is_undefined())
        return nullptr;
    return static_cast<Function*>(function->as_object());
}

std::optional<Value> Interpreter::invoke(Value const& base, PropertyKey const& key, std::span<Value const> arguments)
{
    // §7.3.20: the method is read from the value itself, which then
    // serves as `this`.
    Roots const roots(*this);
    root(base);
    std::optional<Value> const function = get(base, key);
    if (!function)
        return std::nullopt;
    root(*function);
    if (!is_callable(*function))
        return throw_type_error(key_description(key) + " is not a function");
    return call(*function, base, arguments);
}

std::optional<bool> Interpreter::instance_of(Value const& value, Value const& target)
{
    // InstanceofOperator (§13.10.2): a @@hasInstance on the right-hand
    // side decides; without one the target must be callable and
    // OrdinaryHasInstance walks the chain.
    if (!target.is_object())
        return throw_type_error("Right-hand side of 'instanceof' is not an object");
    Roots const roots(*this);
    root(value);
    root(target);
    std::optional<Value> const handler = get_method(target, PropertyKey::symbol(atoms().symbol_has_instance));
    if (!handler)
        return std::nullopt;
    if (!handler->is_undefined()) {
        root(*handler);
        Value const arguments[1] = { value };
        std::optional<Value> const result = call(*handler, target, arguments);
        if (!result)
            return std::nullopt;
        return to_boolean(*result);
    }
    if (!is_callable(target))
        return throw_type_error("Right-hand side of 'instanceof' is not callable");
    return ordinary_has_instance(target, value);
}

std::optional<bool> Interpreter::ordinary_has_instance(Value const& constructor, Value const& value)
{
    // §7.3.22: a bound function defers to its target; otherwise the
    // constructor's `prototype` must appear on the value's chain.
    if (!is_callable(constructor))
        return false;
    Object* function = constructor.as_object();
    if (function->class_id() == Object::Class::BoundFunction)
        return instance_of(value, Value::object(static_cast<BoundFunction*>(function)->target()));
    if (!value.is_object())
        return false;
    Roots const roots(*this);
    root(constructor);
    root(value);
    std::optional<Value> const prototype = get(constructor, PropertyKey::atom(atoms().prototype));
    if (!prototype)
        return std::nullopt;
    if (!prototype->is_object())
        return throw_type_error("Function has non-object prototype '" + describe(*prototype) + "' in instanceof check");
    root(*prototype);
    Object const* wanted = prototype->as_object();
    // Step 5's loop over [[GetPrototypeOf]]: a proxy along the chain answers
    // from its trap, which may hand back an object nothing else holds, so
    // the link being walked is kept alive in one root reused each hop. A
    // chain of traps that never ends is the specification's own "Repeat";
    // the host's interrupt is what stops it, as it stops any endless loop.
    Object* link = value.as_object();
    Value& held = root(Value::object(link));
    while (true) {
        std::optional<Object*> const next = get_prototype_of(*link);
        if (!next)
            return std::nullopt;
        if (*next == nullptr)
            return false;
        if (*next == wanted)
            return true;
        link = *next;
        held = Value::object(link);
    }
}

std::optional<Value> Interpreter::species_constructor(Object& object, Function* default_constructor)
{
    // SpeciesConstructor (§7.3.23): the object's constructor, then its
    // @@species; either absent falls back to the default.
    Roots const roots(*this);
    root(Value::object(&object));
    std::optional<Value> const constructor = get(object, PropertyKey::atom(atoms().constructor));
    if (!constructor)
        return std::nullopt;
    if (constructor->is_undefined())
        return Value::object(default_constructor);
    if (!constructor->is_object())
        return throw_type_error("object.constructor is not an object");
    root(*constructor);
    std::optional<Value> const species = get(*constructor->as_object(), PropertyKey::symbol(atoms().symbol_species));
    if (!species)
        return std::nullopt;
    if (species->is_nullish())
        return Value::object(default_constructor);
    if (!is_constructor(*species))
        return throw_type_error("object.constructor[Symbol.species] is not a constructor");
    return *species;
}

std::optional<RealmRecord*> Interpreter::get_function_realm(Object& object)
{
    Object* current = &object;
    while (true) {
        if (current->is_proxy()) {
            auto const& proxy = static_cast<ProxyObject const&>(*current);
            if (proxy.is_revoked())
                return throw_type_error("Cannot perform 'GetFunctionRealm' on a proxy that has been revoked");
            current = proxy.target();
            continue;
        }
        if (current->class_id() == Object::Class::BoundFunction) {
            current = static_cast<BoundFunction const&>(*current).target();
            continue;
        }
        if (current->is_callable()) {
            if (RealmRecord* const realm = static_cast<Function const&>(*current).realm())
                return realm;
        }
        return m_realm;
    }
}

// ---------------------------------------------- testing and comparison §7.2

bool Interpreter::strict_equals(Value const& a, Value const& b)
{
    // IsStrictlyEqual (§7.2.15): NaN is unequal to itself, +0 and −0 are
    // equal, strings compare by contents, the rest by identity.
    if (a.type() != b.type())
        return false;
    if (a.is_number())
        return a.as_number() == b.as_number();
    if (a.is_string())
        return a.as_string()->equals(*b.as_string());
    if (a.is_bigint())
        return a.as_bigint()->value() == b.as_bigint()->value();
    return a == b;
}

bool Interpreter::same_value(Value const& a, Value const& b)
{
    // SameValue (§7.2.10): NaN equals itself, +0 and −0 differ.
    if (a.type() != b.type())
        return false;
    if (a.is_number()) {
        double const x = a.as_number();
        double const y = b.as_number();
        if (std::isnan(x) && std::isnan(y))
            return true;
        return x == y && std::signbit(x) == std::signbit(y);
    }
    if (a.is_string())
        return a.as_string()->equals(*b.as_string());
    if (a.is_bigint())
        return a.as_bigint()->value() == b.as_bigint()->value();
    return a == b;
}

bool Interpreter::same_value_zero(Value const& a, Value const& b)
{
    // SameValueZero (§7.2.11): as SameValue, but +0 equals −0.
    if (a.is_number() && b.is_number()) {
        double const x = a.as_number();
        double const y = b.as_number();
        if (std::isnan(x) && std::isnan(y))
            return true;
        return x == y;
    }
    return same_value(a, b);
}

std::optional<bool> Interpreter::loose_equals(Value const& x, Value const& y)
{
    // IsLooselyEqual (§7.2.14), rule by rule: same types compare
    // strictly; null and undefined match each other only; a number and a
    // string compare as numbers; a boolean becomes a number; a primitive
    // against an object compares with the object's primitive.
    if (x.type() == y.type())
        return strict_equals(x, y);
    if (x.is_nullish() && y.is_nullish())
        return true;
    if (x.is_nullish() || y.is_nullish()) {
        // Annex B.3.7: null and undefined also match document.all, the one
        // object [[IsHTMLDDA]] makes loosely equal to them.
        Value const& other = x.is_nullish() ? y : x;
        return other.is_object() && other.as_object()->is_html_dda();
    }
    if (x.is_number() && y.is_string())
        return x.as_number() == string_to_number(y.as_string()->view());
    if (x.is_string() && y.is_number())
        return string_to_number(x.as_string()->view()) == y.as_number();
    // A BigInt against a string spells the string as an integer; against a
    // number, the two compare as mathematical values (a NaN or an infinity
    // equals no integer).
    if (x.is_bigint() && y.is_string()) {
        std::optional<BigInteger> const parsed = BigInteger::from_string(y.as_string()->view());
        return parsed && *parsed == x.as_bigint()->value();
    }
    if (x.is_string() && y.is_bigint())
        return loose_equals(y, x);
    if (x.is_boolean())
        return loose_equals(Value::number(x.as_boolean() ? 1.0 : 0.0), y);
    if (y.is_boolean())
        return loose_equals(x, Value::number(y.as_boolean() ? 1.0 : 0.0));
    if (x.is_bigint() && y.is_number())
        return std::isfinite(y.as_number()) && x.as_bigint()->value().compare_double(y.as_number()) == 0;
    if (x.is_number() && y.is_bigint())
        return loose_equals(y, x);
    if ((x.is_string() || x.is_number() || x.is_symbol() || x.is_bigint()) && y.is_object()) {
        Roots const roots(*this);
        root(x);
        std::optional<Value> const primitive = to_primitive(y);
        if (!primitive)
            return std::nullopt;
        return loose_equals(x, *primitive);
    }
    if (x.is_object() && (y.is_string() || y.is_number() || y.is_symbol() || y.is_bigint())) {
        Roots const roots(*this);
        root(y);
        std::optional<Value> const primitive = to_primitive(x);
        if (!primitive)
            return std::nullopt;
        return loose_equals(*primitive, y);
    }
    return false;
}

std::optional<std::optional<bool>> Interpreter::less_than(Value const& left, Value const& right, bool left_first)
{
    // IsLessThan (§7.2.13): the operands become primitives in source
    // order; two strings compare by code units, anything else as
    // numbers, where a NaN makes the answer undefined.
    Roots const roots(*this);
    root(left);
    root(right);
    Value px;
    Value py;
    if (left_first) {
        std::optional<Value> const x = to_primitive(left, PreferredType::Number);
        if (!x)
            return std::nullopt;
        root(*x);
        std::optional<Value> const y = to_primitive(right, PreferredType::Number);
        if (!y)
            return std::nullopt;
        px = *x;
        py = *y;
    } else {
        std::optional<Value> const y = to_primitive(right, PreferredType::Number);
        if (!y)
            return std::nullopt;
        root(*y);
        std::optional<Value> const x = to_primitive(left, PreferredType::Number);
        if (!x)
            return std::nullopt;
        px = *x;
        py = *y;
    }
    if (px.is_string() && py.is_string())
        return std::optional<bool>(px.as_string()->view() < py.as_string()->view());
    // A BigInt against a string: the string as an integer, or no answer.
    if (px.is_bigint() && py.is_string()) {
        std::optional<BigInteger> const parsed = BigInteger::from_string(py.as_string()->view());
        if (!parsed)
            return std::optional<bool>();
        return std::optional<bool>(compare(px.as_bigint()->value(), *parsed) < 0);
    }
    if (px.is_string() && py.is_bigint()) {
        std::optional<BigInteger> const parsed = BigInteger::from_string(px.as_string()->view());
        if (!parsed)
            return std::optional<bool>();
        return std::optional<bool>(compare(*parsed, py.as_bigint()->value()) < 0);
    }
    std::optional<Value> const nx = to_numeric(px);
    if (!nx)
        return std::nullopt;
    root(*nx);
    std::optional<Value> const ny = to_numeric(py);
    if (!ny)
        return std::nullopt;
    if (nx->is_bigint() && ny->is_bigint())
        return std::optional<bool>(compare(nx->as_bigint()->value(), ny->as_bigint()->value()) < 0);
    if (nx->is_bigint() || ny->is_bigint()) {
        // One of each: no answer against a NaN; an infinity is beyond every integer.
        double const number = nx->is_bigint() ? ny->as_number() : nx->as_number();
        if (std::isnan(number))
            return std::optional<bool>();
        int const c = std::isinf(number) ? (number > 0 ? -1 : 1) : (nx->is_bigint() ? nx : ny)->as_bigint()->value().compare_double(number);
        // c is the integer's standing against the number: below (-1), equal, above.
        return std::optional<bool>(nx->is_bigint() ? c < 0 : c > 0);
    }
    if (std::isnan(nx->as_number()) || std::isnan(ny->as_number()))
        return std::optional<bool>();
    return std::optional<bool>(nx->as_number() < ny->as_number());
}

std::optional<bool> Interpreter::is_regexp(Value const& value)
{
    // IsRegExp (§7.2.8): a @ property decides when there is one;
    // otherwise the internal class.
    if (!value.is_object())
        return false;
    std::optional<Value> const matcher = get(*value.as_object(), PropertyKey::symbol(atoms().symbol_match));
    if (!matcher)
        return std::nullopt;
    if (!matcher->is_undefined())
        return to_boolean(*matcher);
    return value.as_object()->class_id() == Object::Class::RegExp;
}

std::optional<double> Interpreter::length_of_array_like(Object& object)
{
    std::optional<Value> const length = get(object, PropertyKey::atom(atoms().length));
    if (!length)
        return std::nullopt;
    return to_length(*length);
}

std::optional<std::vector<Value>> Interpreter::create_list_from_array_like(Value const& value)
{
    // §7.3.19. The values are rooted while the list is built, since each
    // Get may run script; the caller takes over from the return.
    if (!value.is_object())
        return throw_type_error("CreateListFromArrayLike called on non-object");
    Roots const roots(*this);
    root(value);
    Object& object = *value.as_object();
    std::optional<double> const length = length_of_array_like(object);
    if (!length)
        return std::nullopt;
    std::vector<Value> list;
    list.reserve(static_cast<std::size_t>(std::min(*length, 65536.0)));
    for (double index = 0; index < *length; ++index) {
        std::optional<Value> const element = get(object, m_heap->key(index));
        if (!element)
            return std::nullopt;
        root(*element);
        list.push_back(*element);
    }
    return list;
}

// -------------------------------------------------------------- describe

std::string Interpreter::describe(Value const& value)
{
    // Never runs script and never allocates: an error is "Name: message"
    // from the data properties along its chain, any other object is its
    // class in brackets, a primitive its own spelling.
    switch (value.type()) {
    case Value::Type::Undefined:
    case Value::Type::Empty:
        return "undefined";
    case Value::Type::Null:
        return "null";
    case Value::Type::Boolean:
        return value.as_boolean() ? "true" : "false";
    case Value::Type::Number:
        return number_to_utf8(value.as_number());
    case Value::Type::String:
        return value.as_string()->to_utf8();
    case Value::Type::Symbol: {
        JsString const* description = value.as_symbol()->description();
        return "Symbol(" + (description ? description->to_utf8() : std::string()) + ")";
    }
    case Value::Type::BigInt:
        return value.as_bigint()->value().to_string() + "n";
    case Value::Type::Object:
        break;
    }
    Object const& object = *value.as_object();
    if (object.is_error() || data_property_up_chain(object, PropertyKey::atom(atoms().message))) {
        std::string name = "Error";
        std::string message;
        if (std::optional<Value> const n = data_property_up_chain(object, PropertyKey::atom(atoms().name)); n && n->is_string()) {
            name = n->as_string()->to_utf8();
        } else if (std::optional<Value> const c = data_property_up_chain(object, PropertyKey::atom(atoms().constructor)); c && is_callable(*c)) {
            // An error-shaped object of a class that never set `name`
            // (test262's Test262Error is one): its constructor's.
            if (std::optional<Value> const cn = data_property_up_chain(*c->as_object(), PropertyKey::atom(atoms().name)); cn && cn->is_string() && !cn->as_string()->view().empty())
                name = cn->as_string()->to_utf8();
        }
        if (std::optional<Value> const m = data_property_up_chain(object, PropertyKey::atom(atoms().message)); m && m->is_string())
            message = m->as_string()->to_utf8();
        if (name.empty())
            return message;
        if (message.empty())
            return name;
        return name + ": " + message;
    }
    if (object.is_callable()) {
        std::string name;
        if (std::optional<Value> const n = data_property_up_chain(object, PropertyKey::atom(atoms().name)); n && n->is_string())
            name = n->as_string()->to_utf8();
        return "function " + name + "() { [native code] }";
    }
    return "[object " + class_name(object) + "]";
}

}
