#include "js/Runtime.h"

// Array (§23.1): the constructor, isArray/of/from, and the prototype
// methods — every one written generically over an array-like `this`, the
// way the specification has them, so they serve arguments objects and
// plain objects with a length as well as arrays. The iterator-returning
// members (entries, keys, values, @@iterator) wait for the iterator
// protocol.

#include "js/Object.h"
#include "js/Vm.h"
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

using Args = std::span<Value const>;

namespace {

constexpr double max_safe_integer = 9007199254740991.0;
constexpr double max_array_length = 4294967295.0;

std::optional<Value> get_at(Interpreter& in, Object& object, double index)
{
    return in.get(object, in.heap().key(index));
}

std::optional<bool> set_at(Interpreter& in, Object& object, double index, Value const& value)
{
    return in.set(object, in.heap().key(index), value, true);
}

// HasProperty (§7.3.11) of an index. Through the wrapper, because over a
// proxy this is the handler's has trap (§10.5.7): it answers for itself,
// and it may throw — neither of which the non-throwing virtual can report.
std::optional<bool> has_at(Interpreter& in, Object& object, double index)
{
    return in.has_property(object, in.heap().key(index));
}

std::optional<bool> delete_at(Interpreter& in, Object& object, double index)
{
    return in.delete_property_or_throw(object, in.heap().key(index));
}

std::optional<bool> create_at(Interpreter& in, Object& object, double index, Value const& value)
{
    return in.create_data_property(object, in.heap().key(index), value);
}

std::optional<bool> set_length(Interpreter& in, Object& object, double length)
{
    return in.set(object, PropertyKey::atom(in.atoms().length), Value::number(length), true);
}

// A relative index argument (§23.1.3.28 step 5 and friends): negative
// counts from the end, and both ends clamp.
std::optional<double> relative_index(Interpreter& in, Value const& argument_value, double length, double fallback)
{
    if (argument_value.is_undefined())
        return fallback;
    std::optional<double> const relative = in.to_integer_or_infinity(argument_value);
    if (!relative)
        return std::nullopt;
    if (*relative < 0)
        return std::max(length + *relative, 0.0);
    return std::min(*relative, length);
}

// ArrayCreate (§10.4.2.2), with the length check the constructors share.
std::optional<ArrayObject*> array_create(Interpreter& in, double length)
{
    if (length > max_array_length)
        return in.throw_range_error("Invalid array length");
    ArrayObject* array = in.new_array();
    array->set_length(static_cast<std::uint32_t>(length));
    return array;
}

// ArraySpeciesCreate (§10.4.2.3): an array unless the original is one
// whose constructor names a species, which is then constructed.
std::optional<Value> array_species_create(Interpreter& in, Object& original, double length, bool* made_plain = nullptr)
{
    // (`made_plain`: the caller fills the engine's own array from the
    // front, and is told when the answer is one, made empty.)
    auto const plain = [&]() -> std::optional<Value> {
        std::optional<ArrayObject*> const array = array_create(in, made_plain != nullptr && length <= max_array_length ? 0 : length);
        if (!array)
            return std::nullopt;
        if (made_plain != nullptr)
            *made_plain = true;
        return Value::object(*array);
    };
    std::optional<bool> const array = in.is_array(original);
    if (!array)
        return std::nullopt;
    if (!*array)
        return plain();
    Interpreter::Roots const roots(in);
    std::optional<Value> constructor = in.get(original, PropertyKey::atom(in.atoms().constructor));
    if (!constructor)
        return std::nullopt;
    // Another realm's %Array% as the constructor makes an array of this
    // realm instead (step 5.c).
    if (Interpreter::is_constructor(*constructor)) {
        std::optional<RealmRecord*> const realm = in.get_function_realm(*constructor->as_object());
        if (!realm)
            return std::nullopt;
        if (*realm != in.current_realm() && constructor->as_object() == (*realm)->intrinsics.array_constructor)
            constructor = Value::undefined();
    }
    if (constructor->is_object()) {
        in.root(*constructor);
        constructor = in.get(*constructor->as_object(), PropertyKey::symbol(in.atoms().symbol_species));
        if (!constructor)
            return std::nullopt;
        if (constructor->is_null())
            constructor = Value::undefined();
    }
    if (constructor->is_undefined())
        return plain();
    // This realm's own %Array%, as an array's species is unless a page
    // has said otherwise: constructing it with the length is ArrayCreate
    // of that length (a length is an integer here, so the constructor's
    // one-number case makes exactly that array or that RangeError).
    if (constructor->is_object() && constructor->as_object() == in.intrinsics().array_constructor)
        return plain();
    if (!Interpreter::is_constructor(*constructor))
        return in.throw_type_error("object.constructor[Symbol.species] is not a constructor");
    in.root(*constructor);
    Value const arguments[1] = { Value::number(length) };
    return in.construct(*constructor, arguments);
}

std::optional<Value> require_callable(Interpreter& in, Value const& value)
{
    if (!Interpreter::is_callable(value))
        return in.throw_type_error(in.describe(value) + " is not a function");
    return value;
}

// The `this` of a prototype method as an object with its length read.
struct Subject {
    Object* object = nullptr;
    double length = 0;
};

std::optional<Subject> subject_of(Interpreter& in, Value const& this_value)
{
    std::optional<Object*> const object = in.to_object(this_value);
    if (!object)
        return std::nullopt;
    in.root(Value::object(*object));
    std::optional<double> const length = in.length_of_array_like(**object);
    if (!length)
        return std::nullopt;
    return Subject { *object, *length };
}

// IsConcatSpreadable (§23.1.3.2.1).
std::optional<bool> is_concat_spreadable(Interpreter& in, Value const& value)
{
    if (!value.is_object())
        return false;
    std::optional<Value> const spreadable = in.get(*value.as_object(), PropertyKey::symbol(in.atoms().symbol_is_concat_spreadable));
    if (!spreadable)
        return std::nullopt;
    if (!spreadable->is_undefined())
        return Interpreter::to_boolean(*spreadable);
    return in.is_array(*value.as_object());
}

// SortCompare (§23.1.3.30.2): undefined sorts last, a comparator's
// number decides, and otherwise strings compare by code units.
std::optional<int> sort_compare(Interpreter& in, Value const& x, Value const& y, Value const& comparefn)
{
    if (x.is_undefined() && y.is_undefined())
        return 0;
    if (x.is_undefined())
        return 1;
    if (y.is_undefined())
        return -1;
    if (!comparefn.is_undefined()) {
        Value const arguments[2] = { x, y };
        std::optional<Value> const result = in.call(comparefn, Value::undefined(), arguments);
        if (!result)
            return std::nullopt;
        std::optional<double> const number = in.to_number(*result);
        if (!number)
            return std::nullopt;
        if (std::isnan(*number) || *number == 0)
            return 0;
        return *number < 0 ? -1 : 1;
    }
    Interpreter::Roots const roots(in);
    std::optional<JsString*> const xs = in.to_string(x);
    if (!xs)
        return std::nullopt;
    in.root(Value::string(*xs));
    std::optional<JsString*> const ys = in.to_string(y);
    if (!ys)
        return std::nullopt;
    if ((*xs)->view() < (*ys)->view())
        return -1;
    if ((*ys)->view() < (*xs)->view())
        return 1;
    return 0;
}

// A stable merge sort whose comparator may throw; false = abandoned.
bool merge_sort(Interpreter& in, std::vector<Value>& values, std::vector<Value>& scratch, std::size_t begin, std::size_t end, Value const& comparefn)
{
    if (end - begin < 2)
        return true;
    std::size_t const middle = begin + (end - begin) / 2;
    if (!merge_sort(in, values, scratch, begin, middle, comparefn) || !merge_sort(in, values, scratch, middle, end, comparefn))
        return false;
    std::size_t left = begin;
    std::size_t right = middle;
    std::size_t out = begin;
    while (left < middle && right < end) {
        std::optional<int> const order = sort_compare(in, values[left], values[right], comparefn);
        if (!order)
            return false;
        scratch[out++] = *order <= 0 ? values[left++] : values[right++];
    }
    while (left < middle)
        scratch[out++] = values[left++];
    while (right < end)
        scratch[out++] = values[right++];
    for (std::size_t k = begin; k < end; ++k)
        values[k] = scratch[k];
    return true;
}

// SortIndexedProperties (§23.1.3.30.1) with holes skipped, the values
// rooted for the comparator's calls.
std::optional<std::vector<Value>> sorted_values(Interpreter& in, Object& object, double length, Value const& comparefn, bool skip_holes)
{
    std::vector<Value> values;
    for (double k = 0; k < length; ++k) {
        if (skip_holes) {
            std::optional<bool> const present = has_at(in, object, k);
            if (!present)
                return std::nullopt;
            if (!*present)
                continue;
        }
        std::optional<Value> const value = get_at(in, object, k);
        if (!value)
            return std::nullopt;
        in.root(*value);
        values.push_back(*value);
    }
    std::vector<Value> scratch(values.size());
    if (!merge_sort(in, values, scratch, 0, values.size(), comparefn))
        return std::nullopt;
    return values;
}

// FlattenIntoArray (§23.1.3.13.1).
std::optional<double> flatten_into(Interpreter& in, Object& target, Object& source, double source_length, double start, double depth,
    Value const& mapper, Value const& this_argument)
{
    double target_index = start;
    for (double source_index = 0; source_index < source_length; ++source_index) {
        std::optional<bool> const present = has_at(in, source, source_index);
        if (!present)
            return std::nullopt;
        if (!*present)
            continue;
        Interpreter::Roots const roots(in);
        std::optional<Value> element = get_at(in, source, source_index);
        if (!element)
            return std::nullopt;
        in.root(*element);
        if (!mapper.is_undefined()) {
            Value const arguments[3] = { *element, Value::number(source_index), Value::object(&source) };
            element = in.call(mapper, this_argument, arguments);
            if (!element)
                return std::nullopt;
            in.root(*element);
        }
        bool flatten = false;
        if (depth > 0) {
            flatten = Interpreter::is_array(*element);
        }
        if (flatten) {
            std::optional<double> const inner_length = in.length_of_array_like(*element->as_object());
            if (!inner_length)
                return std::nullopt;
            std::optional<double> const next = flatten_into(in, target, *element->as_object(), *inner_length, target_index, depth - 1, Value::undefined(), Value::undefined());
            if (!next)
                return std::nullopt;
            target_index = *next;
        } else {
            if (target_index >= max_safe_integer)
                return in.throw_type_error("array too long");
            if (!create_at(in, target, target_index, *element))
                return std::nullopt;
            ++target_index;
        }
    }
    return target_index;
}

// The shared shape of every/some/forEach/map/filter/find*: the callback
// over each present index, with (value, index, object).
enum class Visit { Every, Some, ForEach, Map, Filter, Find, FindIndex, FindLast, FindLastIndex };

std::optional<Value> visit_elements(Interpreter& in, Value const& this_value, Args args, Visit kind)
{
    Interpreter::Roots const roots(in);
    std::optional<Subject> const subject = subject_of(in, this_value);
    if (!subject)
        return std::nullopt;
    Object& object = *subject->object;
    double const length = subject->length;
    std::optional<Value> const callback = require_callable(in, argument(args, 0));
    if (!callback)
        return std::nullopt;
    Value const this_argument = argument(args, 1);
    in.root(this_argument);
    Object* result = nullptr;
    if (kind == Visit::Map) {
        std::optional<Value> const created = array_species_create(in, object, length);
        if (!created)
            return std::nullopt;
        result = created->as_object();
        in.root(*created);
    } else if (kind == Visit::Filter) {
        std::optional<Value> const created = array_species_create(in, object, 0);
        if (!created)
            return std::nullopt;
        result = created->as_object();
        in.root(*created);
    }
    bool const backwards = kind == Visit::FindLast || kind == Visit::FindLastIndex;
    bool const skip_holes = kind != Visit::Find && kind != Visit::FindIndex && !backwards;
    double filtered = 0;
    for (double step = 0; step < length; ++step) {
        double const k = backwards ? length - 1 - step : step;
        // An array's element in its dense storage is its own data property:
        // present, and read with nothing run. (Asked again at every step:
        // the callback may have changed the array.)
        std::optional<Value> element;
        if (object.class_id() == Object::Class::Array && k < 4294967295.0) {
            ElementBlock const& dense = static_cast<ArrayObject const&>(object).dense();
            auto const index = static_cast<std::uint32_t>(k);
            if (index < dense.size() && !dense[index].is_empty())
                element = dense[index];
        }
        if (!element && skip_holes) {
            std::optional<bool> const present = has_at(in, object, k);
            if (!present)
                return std::nullopt;
            if (!*present)
                continue;
        }
        Interpreter::Roots const element_roots(in);
        if (!element) {
            element = get_at(in, object, k);
            if (!element)
                return std::nullopt;
        }
        in.root(*element);
        Value const arguments[3] = { *element, Value::number(k), Value::object(&object) };
        std::optional<Value> const outcome = in.call_rooted(*callback, this_argument, arguments);
        if (!outcome)
            return std::nullopt;
        in.root(*outcome);
        bool const truthy = Interpreter::to_boolean(*outcome);
        switch (kind) {
        case Visit::Every:
            if (!truthy)
                return Value::boolean(false);
            break;
        case Visit::Some:
            if (truthy)
                return Value::boolean(true);
            break;
        case Visit::ForEach:
            break;
        case Visit::Map:
            if (!create_at(in, *result, k, *outcome))
                return std::nullopt;
            break;
        case Visit::Filter:
            if (truthy) {
                if (!create_at(in, *result, filtered, *element))
                    return std::nullopt;
                ++filtered;
            }
            break;
        case Visit::Find:
        case Visit::FindLast:
            if (truthy)
                return *element;
            break;
        case Visit::FindIndex:
        case Visit::FindLastIndex:
            if (truthy)
                return Value::number(k);
            break;
        }
    }
    switch (kind) {
    case Visit::Every:
        return Value::boolean(true);
    case Visit::Some:
        return Value::boolean(false);
    case Visit::Map:
    case Visit::Filter:
        return Value::object(result);
    case Visit::FindIndex:
    case Visit::FindLastIndex:
        return Value::number(-1);
    default:
        return Value::undefined();
    }
}

std::optional<Value> reduce_elements(Interpreter& in, Value const& this_value, Args args, bool from_right)
{
    // §23.1.3.24 / §23.1.3.25.
    Interpreter::Roots const roots(in);
    std::optional<Subject> const subject = subject_of(in, this_value);
    if (!subject)
        return std::nullopt;
    Object& object = *subject->object;
    double const length = subject->length;
    std::optional<Value> const callback = require_callable(in, argument(args, 0));
    if (!callback)
        return std::nullopt;
    if (length == 0 && args.size() < 2)
        return in.throw_type_error("Reduce of empty array with no initial value");
    double k = from_right ? length - 1 : 0;
    auto const in_range = [&] { return from_right ? k >= 0 : k < length; };
    auto const advance = [&] { k += from_right ? -1 : 1; };
    Value& accumulator = in.root(Value::undefined());
    if (args.size() >= 2) {
        accumulator = args[1];
    } else {
        bool present = false;
        while (!present && in_range()) {
            std::optional<bool> const found = has_at(in, object, k);
            if (!found)
                return std::nullopt;
            present = *found;
            if (present) {
                std::optional<Value> const value = get_at(in, object, k);
                if (!value)
                    return std::nullopt;
                accumulator = *value;
            }
            advance();
        }
        if (!present)
            return in.throw_type_error("Reduce of empty array with no initial value");
    }
    for (; in_range(); advance()) {
        std::optional<bool> const present = has_at(in, object, k);
        if (!present)
            return std::nullopt;
        if (!*present)
            continue;
        Interpreter::Roots const element_roots(in);
        std::optional<Value> const element = get_at(in, object, k);
        if (!element)
            return std::nullopt;
        in.root(*element);
        Value const arguments[4] = { accumulator, *element, Value::number(k), Value::object(&object) };
        std::optional<Value> const outcome = in.call(*callback, Value::undefined(), arguments);
        if (!outcome)
            return std::nullopt;
        accumulator = *outcome;
    }
    return accumulator;
}

std::optional<Value> join_elements(Interpreter& in, Object& object, double length, std::u16string_view separator, bool locale,
    std::span<Value const> locale_arguments = {})
{
    // §23.1.3.18 join, and the element loop of toLocaleString (§23.1.3.32)
    // as ECMA-402 §19.5.1 has it: each element's toLocaleString is handed
    // the locales and the options.
    std::u16string out;
    for (double k = 0; k < length; ++k) {
        if (k > 0) {
            // A long array of nothing joins into separators alone.
            if (out.size() + separator.size() > in.heap().max_string_length())
                return in.throw_range_error("Invalid string length");
            out += separator;
        }
        Interpreter::Roots const roots(in);
        std::optional<Value> const element = get_at(in, object, k);
        if (!element)
            return std::nullopt;
        if (element->is_nullish())
            continue;
        in.root(*element);
        std::optional<Value> value = *element;
        if (locale) {
            value = in.invoke(*element, in.key("toLocaleString"), locale_arguments);
            if (!value)
                return std::nullopt;
            in.root(*value);
        }
        std::optional<JsString*> const text = in.to_string(*value);
        if (!text)
            return std::nullopt;
        if (out.size() + (*text)->length() > in.heap().max_string_length())
            return in.throw_range_error("Invalid string length");
        out += (*text)->view();
    }
    return Value::string(in.string(std::u16string_view(out)));
}

// Where `wanted` is among an array's dense elements, from `start`: the
// index, or -1 when every element below the length was looked at and
// none is it. Nothing (and nothing done) when a hole or an index past
// the dense elements is met first: those are the long way's to ask of
// the object, which says where it stopped in `stopped_at`.
std::optional<double> dense_index_of(ArrayObject const& array, Value const& wanted, std::uint32_t start, bool same_value_zero, std::uint32_t& stopped_at)
{
    std::uint32_t const length = array.length();
    std::uint32_t const dense = std::min(length, array.dense_size());
    Value const* const elements = array.dense().data();
    for (std::uint32_t k = start; k < dense; ++k) {
        Value const& element = elements[k];
        if (element.is_empty()) {
            stopped_at = k;
            return std::nullopt;
        }
        if (same_value_zero ? Interpreter::same_value_zero(element, wanted) : Interpreter::strict_equals(element, wanted))
            return static_cast<double>(k);
    }
    if (dense < length) {
        stopped_at = std::max(start, dense);
        return std::nullopt;
    }
    return -1.0;
}

std::optional<Value> index_of(Interpreter& in, Value const& this_value, Args args, bool from_end, bool includes)
{
    // indexOf (§23.1.3.17), lastIndexOf (§23.1.3.20) and includes
    // (§23.1.3.16): strict equality for the first two, SameValueZero and
    // holes read as undefined for the last.
    Interpreter::Roots const roots(in);
    std::optional<Subject> const subject = subject_of(in, this_value);
    if (!subject)
        return std::nullopt;
    Object& object = *subject->object;
    double const length = subject->length;
    Value const not_found = includes ? Value::boolean(false) : Value::number(-1);
    if (length == 0)
        return not_found;
    Value const wanted = argument(args, 0);
    in.root(wanted);
    double start = 0;
    if (from_end) {
        double n = length - 1;
        if (args.size() > 1) {
            std::optional<double> const given = in.to_integer_or_infinity(args[1]);
            if (!given)
                return std::nullopt;
            n = *given;
        }
        if (n == -std::numeric_limits<double>::infinity())
            return not_found;
        start = n >= 0 ? std::min(n, length - 1) : length + n;
        for (double k = start; k >= 0; --k) {
            std::optional<bool> const present = has_at(in, object, k);
            if (!present)
                return std::nullopt;
            if (!*present)
                continue;
            std::optional<Value> const element = get_at(in, object, k);
            if (!element)
                return std::nullopt;
            if (Interpreter::strict_equals(*element, wanted))
                return Value::number(k);
        }
        return not_found;
    }
    if (args.size() > 1) {
        std::optional<double> const given = in.to_integer_or_infinity(args[1]);
        if (!given)
            return std::nullopt;
        if (*given == std::numeric_limits<double>::infinity())
            return not_found;
        start = *given >= 0 ? *given : std::max(length + *given, 0.0);
    }
    if (object.is_array() && start < length) {
        // An array's dense elements are read where they lie (each is an
        // own data property: nothing is asked of the chain and no script
        // runs), up to the first hole or the dense elements' end.
        std::uint32_t stopped_at = 0;
        std::optional<double> const found = dense_index_of(static_cast<ArrayObject const&>(object), wanted, static_cast<std::uint32_t>(start), includes, stopped_at);
        if (found)
            return *found < 0 ? not_found : includes ? Value::boolean(true) : Value::number(*found);
        start = stopped_at;
    }
    for (double k = start; k < length; ++k) {
        if (!includes) {
            std::optional<bool> const present = has_at(in, object, k);
            if (!present)
                return std::nullopt;
            if (!*present)
                continue;
        }
        std::optional<Value> const element = get_at(in, object, k);
        if (!element)
            return std::nullopt;
        if (includes ? Interpreter::same_value_zero(*element, wanted) : Interpreter::strict_equals(*element, wanted))
            return includes ? Value::boolean(true) : Value::number(k);
    }
    return not_found;
}

// What Array.from and Array.of fill (§23.1.2.1 steps 5.a and 9, §23.1.2.3
// step 4): `this` constructed — with the length, when there is one — if it
// is a constructor, an array otherwise. This realm's own Array is made
// directly, which nothing can tell from constructing it. The constructor
// is the caller's to root.
std::optional<Object*> construct_or_array(Interpreter& in, Value const& constructor, std::optional<double> length)
{
    if (!Interpreter::is_constructor(constructor) || constructor.as_object() == in.intrinsics().array_constructor) {
        std::optional<ArrayObject*> const array = array_create(in, length.value_or(0));
        if (!array)
            return std::nullopt;
        return *array;
    }
    Value const count[1] = { Value::number(length.value_or(0)) };
    std::optional<Value> const constructed = length ? in.construct(constructor, count) : in.construct(constructor, {});
    if (!constructed)
        return std::nullopt;
    return constructed->as_object();
}

// Array.fromAsync (§23.1.2.2): what is under way between its awaits. An
// async iterable is walked by its iterator, a sync one through the wrapper
// that awaits its values, and an array-like by index; each value, and each
// the mapper makes of it, is awaited before it is kept.
class FromAsyncState final : public Object {
public:
    explicit FromAsyncState(Object* prototype)
        : Object(prototype, Class::AsyncContext)
    {
    }
    enum class Wait : std::uint8_t { Result, Element, Mapped };
    PromiseCapability capability;
    std::optional<IteratorRecord> record;
    Value source; // the array-like
    double length = 0;
    Value target;
    Value mapper;
    Value this_argument;
    double k = 0;
    Wait wait = Wait::Result;
    void trace(Tracer& tracer) override
    {
        Object::trace(tracer);
        for (Value const* value : { &capability.promise, &capability.resolve, &capability.reject, &source, &target, &mapper, &this_argument })
            tracer.visit(*value);
        if (record) {
            tracer.visit(record->iterator);
            tracer.visit(record->next_method);
        }
    }
};

void from_async_settle(Interpreter& in, FromAsyncState& state, bool fulfilled, Value const& value)
{
    Value const given[1] = { value };
    in.call(fulfilled ? state.capability.resolve : state.capability.reject, Value::undefined(), given);
}

// What was thrown is the outcome; an iterator still open is closed first,
// what its return() gives awaited (AsyncIteratorClose, §7.4.13).
void from_async_fail(Interpreter& in, FromAsyncState& state, bool close)
{
    Value const thrown = in.take_exception();
    Interpreter::Roots const roots(in);
    in.root(thrown);
    if (close && state.record) {
        std::optional<Value> const method = in.get_method(state.record->iterator, in.key("return"));
        std::optional<Value> result;
        if (method && !method->is_undefined())
            result = in.call(*method, state.record->iterator, {});
        if (!result)
            in.take_exception();
        if (result) {
            in.root(*result);
            if (std::optional<Value> const promise = promise_resolve(in, Value::object(in.intrinsics().promise_constructor), *result)) {
                in.root(*promise);
                ClosureFunction* const after = in.new_closure("", 1, { Value::object(&state), thrown },
                    [](Interpreter& interp, ClosureFunction& self, Value const&, Args) -> std::optional<Value> {
                        from_async_settle(interp, *static_cast<FromAsyncState*>(self.slot(0).as_object()), false, self.slot(1));
                        return Value::undefined();
                    });
                in.root(Value::object(after));
                perform_then(in, *static_cast<PromiseObject*>(promise->as_object()), Value::object(after), Value::object(after), std::nullopt);
                return;
            }
            in.take_exception();
        }
    }
    from_async_settle(in, state, false, thrown);
}

void from_async_resume(Interpreter& in, FromAsyncState& state, Value const& settled);

void from_async_await(Interpreter& in, FromAsyncState& state, Value const& value, FromAsyncState::Wait wait)
{
    Interpreter::Roots const roots(in);
    in.root(value);
    state.wait = wait;
    // The iterator's own promise failing leaves nothing to close.
    bool const close = wait != FromAsyncState::Wait::Result;
    std::optional<Value> const promise = promise_resolve(in, Value::object(in.intrinsics().promise_constructor), value);
    if (!promise) {
        from_async_fail(in, state, close);
        return;
    }
    in.root(*promise);
    ClosureFunction* const fulfilled = in.new_closure("", 1, { Value::object(&state) },
        [](Interpreter& interp, ClosureFunction& self, Value const&, Args arguments) -> std::optional<Value> {
            from_async_resume(interp, *static_cast<FromAsyncState*>(self.slot(0).as_object()), argument(arguments, 0));
            return Value::undefined();
        });
    in.root(Value::object(fulfilled));
    ClosureFunction* const rejected = in.new_closure("", 1, { Value::object(&state), Value::boolean(close) },
        [](Interpreter& interp, ClosureFunction& self, Value const&, Args arguments) -> std::optional<Value> {
            interp.throw_value(argument(arguments, 0));
            from_async_fail(interp, *static_cast<FromAsyncState*>(self.slot(0).as_object()), self.slot(1).as_boolean());
            return Value::undefined();
        });
    in.root(Value::object(rejected));
    perform_then(in, *static_cast<PromiseObject*>(promise->as_object()), Value::object(fulfilled), Value::object(rejected), std::nullopt);
}

// Asks for the next value, or finishes.
void from_async_advance(Interpreter& in, FromAsyncState& state)
{
    Interpreter::Roots const roots(in);
    if (state.record) {
        std::optional<Value> const result = in.call(state.record->next_method, state.record->iterator, {});
        if (!result) {
            from_async_fail(in, state, false);
            return;
        }
        from_async_await(in, state, *result, FromAsyncState::Wait::Result);
        return;
    }
    if (state.k >= state.length) {
        if (!set_length(in, *state.target.as_object(), state.length))
            from_async_fail(in, state, false);
        else
            from_async_settle(in, state, true, state.target);
        return;
    }
    std::optional<Value> const element = get_at(in, *state.source.as_object(), state.k);
    if (!element) {
        from_async_fail(in, state, false);
        return;
    }
    from_async_await(in, state, *element, FromAsyncState::Wait::Element);
}

void from_async_resume(Interpreter& in, FromAsyncState& state, Value const& settled)
{
    Interpreter::Roots const roots(in);
    in.root(Value::object(&state));
    in.root(settled);
    Value value = settled;
    if (state.wait == FromAsyncState::Wait::Result) {
        if (!settled.is_object()) {
            in.throw_type_error("Iterator result " + in.describe(settled) + " is not an object");
            from_async_fail(in, state, false);
            return;
        }
        std::optional<Value> const done = in.get(*settled.as_object(), PropertyKey::atom(in.atoms().done));
        if (done && Interpreter::to_boolean(*done)) {
            if (!set_length(in, *state.target.as_object(), state.k))
                from_async_fail(in, state, false);
            else
                from_async_settle(in, state, true, state.target);
            return;
        }
        std::optional<Value> const next = done ? in.get(*settled.as_object(), PropertyKey::atom(in.atoms().value)) : std::nullopt;
        if (!next) {
            from_async_fail(in, state, false);
            return;
        }
        value = *next;
        in.root(value);
    }
    if (state.wait != FromAsyncState::Wait::Mapped && !state.mapper.is_undefined()) {
        Value const given[2] = { value, Value::number(state.k) };
        std::optional<Value> const mapped = in.call(state.mapper, state.this_argument, given);
        if (!mapped) {
            from_async_fail(in, state, true);
            return;
        }
        from_async_await(in, state, *mapped, FromAsyncState::Wait::Mapped);
        return;
    }
    if (!create_at(in, *state.target.as_object(), state.k, value)) {
        from_async_fail(in, state, true);
        return;
    }
    state.k += 1;
    from_async_advance(in, state);
}

// Everything before the first await; false with the exception pending.
bool from_async_start(Interpreter& in, FromAsyncState& state, Value const& constructor, Value const& items)
{
    if (!state.mapper.is_undefined() && !Interpreter::is_callable(state.mapper)) {
        in.throw_type_error(in.describe(state.mapper) + " is not a function");
        return false;
    }
    std::optional<Value> const async_method = in.get_method(items, PropertyKey::symbol(in.atoms().symbol_async_iterator));
    if (!async_method)
        return false;
    std::optional<Value> const sync_method = async_method->is_undefined() ? in.get_method(items, PropertyKey::symbol(in.atoms().symbol_iterator)) : async_method;
    if (!sync_method)
        return false;
    bool const iterable = !sync_method->is_undefined();
    if (iterable) {
        std::optional<Object*> const target = construct_or_array(in, constructor, std::nullopt);
        if (!target)
            return false;
        state.target = Value::object(*target);
        // The method read above is the one used: it is not asked for again.
        std::optional<IteratorRecord> const record = in.get_iterator_from_method(items, *sync_method);
        if (!record)
            return false;
        state.record = *record;
        if (async_method->is_undefined()) {
            Object* const wrapper = in.heap().allocate<AsyncFromSyncIteratorObject>(in.intrinsics().async_from_sync_iterator_prototype, *record);
            state.record->iterator = Value::object(wrapper);
            std::optional<Value> const next = in.get(*wrapper, PropertyKey::atom(in.atoms().next));
            if (!next)
                return false;
            state.record->next_method = *next;
        }
        return true;
    }
    std::optional<Object*> const source = in.to_object(items);
    if (!source)
        return false;
    state.source = Value::object(*source);
    std::optional<double> const length = in.length_of_array_like(**source);
    if (!length)
        return false;
    state.length = *length;
    std::optional<Object*> const target = construct_or_array(in, constructor, *length);
    if (!target)
        return false;
    state.target = Value::object(*target);
    return true;
}

std::optional<Value> array_from_async(Interpreter& in, Value const& this_value, Args args)
{
    Interpreter::Roots const roots(in);
    in.root(this_value);
    for (Value const& arg : args)
        in.root(arg);
    std::optional<PromiseCapability> const capability = new_promise_capability(in, Value::object(in.intrinsics().promise_constructor));
    if (!capability)
        return std::nullopt;
    in.root(capability->promise);
    in.root(capability->resolve);
    in.root(capability->reject);
    auto* const state = in.heap().allocate<FromAsyncState>(nullptr);
    in.root(Value::object(state));
    state->capability = *capability;
    state->mapper = argument(args, 1);
    state->this_argument = argument(args, 2);
    if (from_async_start(in, *state, this_value, argument(args, 0)))
        from_async_advance(in, *state);
    else
        from_async_fail(in, *state, false);
    return capability->promise;
}

// Array(...) called or constructed (§23.1.1.1).
std::optional<Value> construct_array(Interpreter& in, Args args, Object* new_target)
{
    Interpreter::Roots const roots(in);
    for (Value const& arg : args)
        in.root(arg);
    std::optional<Object*> const prototype = in.get_prototype_from_constructor(new_target, &Intrinsics::array_prototype);
    if (!prototype)
        return std::nullopt;
    ArrayObject* array = in.heap().allocate<ArrayObject>(*prototype);
    in.root(Value::object(array));
    if (args.size() == 1) {
        if (!args[0].is_number()) {
            array->set_element(0, args[0]);
            return Value::object(array);
        }
        double const length = args[0].as_number();
        if (length < 0 || length > max_array_length || std::trunc(length) != length)
            return in.throw_range_error("Invalid array length");
        array->set_length(static_cast<std::uint32_t>(length));
        return Value::object(array);
    }
    for (std::size_t k = 0; k < args.size(); ++k)
        array->set_element(static_cast<std::uint32_t>(k), args[k]);
    return Value::object(array);
}

// The methods that call a function for each element, written in the
// language itself: a call from script to script is one the machine code
// makes on its own (and can build into the caller), where a native in
// between pays for two crossings an element. Each follows its section of
// §23.1.3 step for step. For an array (which no script sees a Get or a
// HasProperty of) the element is read first and asked after only when it
// is undefined, so a dense array costs one read an element; any other
// object is asked HasProperty, then Get, as written.
//
// What the script is handed, none of it reachable from a page: whether a
// value is an array object, whether it is callable, the TypeError for one
// that is not, ToObject, LengthOfArrayLike, and Call with a `this`; and
// for the two that answer an array: ArraySpeciesCreate, whether what it
// just made is an array of the engine's own making that nothing else can
// reach yet (then the script fills it from the front: a value appended,
// or a hole left where the original had none, each step what
// CreateDataPropertyOrThrow at the next index would do), and that
// operation itself for any other object.
constexpr std::string_view scripted_array_source = R"js(
(function (isArray, callable, notCallable, toObject, lengthOf, callWith, create, plain, append, skip, define) {
    "use strict";
    return {
        filter(callbackfn, thisArg) {
            let O = this, len;
            if (isArray(O)) len = O.length; else { O = toObject(O); len = lengthOf(O); }
            if (!callable(callbackfn)) notCallable(callbackfn);
            const A = create(O, 0);
            if (!plain()) {
                let to = 0;
                for (let k = 0; k < len; k++) {
                    if (k in O) {
                        const v = O[k];
                        if (thisArg === void 0 ? callbackfn(v, k, O) : callWith(callbackfn, thisArg, v, k, O)) define(A, to++, v);
                    }
                }
            } else if (isArray(O)) {
                for (let k = 0; k < len; k++) {
                    const v = O[k];
                    if (v !== void 0 || k in O) {
                        if (thisArg === void 0 ? callbackfn(v, k, O) : callWith(callbackfn, thisArg, v, k, O)) append(A, v);
                    }
                }
            } else {
                for (let k = 0; k < len; k++) {
                    if (k in O) {
                        const v = O[k];
                        if (thisArg === void 0 ? callbackfn(v, k, O) : callWith(callbackfn, thisArg, v, k, O)) append(A, v);
                    }
                }
            }
            return A;
        },
        map(callbackfn, thisArg) {
            let O = this, len;
            if (isArray(O)) len = O.length; else { O = toObject(O); len = lengthOf(O); }
            if (!callable(callbackfn)) notCallable(callbackfn);
            const A = create(O, len);
            if (!plain()) {
                for (let k = 0; k < len; k++) {
                    if (k in O) {
                        const v = O[k];
                        define(A, k, thisArg === void 0 ? callbackfn(v, k, O) : callWith(callbackfn, thisArg, v, k, O));
                    }
                }
            } else if (isArray(O)) {
                for (let k = 0; k < len; k++) {
                    const v = O[k];
                    if (v !== void 0 || k in O) append(A, thisArg === void 0 ? callbackfn(v, k, O) : callWith(callbackfn, thisArg, v, k, O));
                    else skip(A);
                }
            } else {
                for (let k = 0; k < len; k++) {
                    if (k in O) {
                        const v = O[k];
                        append(A, thisArg === void 0 ? callbackfn(v, k, O) : callWith(callbackfn, thisArg, v, k, O));
                    } else {
                        skip(A);
                    }
                }
            }
            return A;
        },
        forEach(callbackfn, thisArg) {
            let O = this, len;
            if (isArray(O)) len = O.length; else { O = toObject(O); len = lengthOf(O); }
            if (!callable(callbackfn)) notCallable(callbackfn);
            if (isArray(O)) {
                for (let k = 0; k < len; k++) {
                    const v = O[k];
                    if (v !== void 0 || k in O) {
                        if (thisArg === void 0) callbackfn(v, k, O); else callWith(callbackfn, thisArg, v, k, O);
                    }
                }
            } else {
                for (let k = 0; k < len; k++) {
                    if (k in O) {
                        const v = O[k];
                        if (thisArg === void 0) callbackfn(v, k, O); else callWith(callbackfn, thisArg, v, k, O);
                    }
                }
            }
        },
        some(callbackfn, thisArg) {
            let O = this, len;
            if (isArray(O)) len = O.length; else { O = toObject(O); len = lengthOf(O); }
            if (!callable(callbackfn)) notCallable(callbackfn);
            if (isArray(O)) {
                for (let k = 0; k < len; k++) {
                    const v = O[k];
                    if (v !== void 0 || k in O) {
                        if (thisArg === void 0 ? callbackfn(v, k, O) : callWith(callbackfn, thisArg, v, k, O)) return true;
                    }
                }
            } else {
                for (let k = 0; k < len; k++) {
                    if (k in O) {
                        const v = O[k];
                        if (thisArg === void 0 ? callbackfn(v, k, O) : callWith(callbackfn, thisArg, v, k, O)) return true;
                    }
                }
            }
            return false;
        },
        every(callbackfn, thisArg) {
            let O = this, len;
            if (isArray(O)) len = O.length; else { O = toObject(O); len = lengthOf(O); }
            if (!callable(callbackfn)) notCallable(callbackfn);
            if (isArray(O)) {
                for (let k = 0; k < len; k++) {
                    const v = O[k];
                    if (v !== void 0 || k in O) {
                        if (!(thisArg === void 0 ? callbackfn(v, k, O) : callWith(callbackfn, thisArg, v, k, O))) return false;
                    }
                }
            } else {
                for (let k = 0; k < len; k++) {
                    if (k in O) {
                        const v = O[k];
                        if (!(thisArg === void 0 ? callbackfn(v, k, O) : callWith(callbackfn, thisArg, v, k, O))) return false;
                    }
                }
            }
            return true;
        },
        find(predicate, thisArg) {
            let O = this, len;
            if (isArray(O)) len = O.length; else { O = toObject(O); len = lengthOf(O); }
            if (!callable(predicate)) notCallable(predicate);
            for (let k = 0; k < len; k++) {
                const v = O[k];
                if (thisArg === void 0 ? predicate(v, k, O) : callWith(predicate, thisArg, v, k, O)) return v;
            }
            return void 0;
        },
        findIndex(predicate, thisArg) {
            let O = this, len;
            if (isArray(O)) len = O.length; else { O = toObject(O); len = lengthOf(O); }
            if (!callable(predicate)) notCallable(predicate);
            for (let k = 0; k < len; k++) {
                const v = O[k];
                if (thisArg === void 0 ? predicate(v, k, O) : callWith(predicate, thisArg, v, k, O)) return k;
            }
            return -1;
        },
    };
})
)js";

bool is_array_object(Value const& value)
{
    return value.is_object() && value.as_object()->class_id() == Object::Class::Array;
}

// The common cases of push, pop, indexOf and includes (Function::quick):
// the receiver an array whose elements in question are dense ones, so
// that the standard's steps come to a read or a write of the element
// block and nothing a script could watch.
bool array_push_quick(Value const* operands, Value* result, std::uint32_t argc)
{
    if (!is_array_object(operands[0]))
        return false;
    auto& array = static_cast<ArrayObject&>(*operands[0].as_object());
    std::uint32_t const length = array.length();
    if (!array.append_in_place(length, operands + 1, argc))
        return false;
    *result = Value::number(static_cast<double>(length) + argc);
    return true;
}

bool array_pop_quick(Value const* operands, Value* result, std::uint32_t)
{
    if (!is_array_object(operands[0]))
        return false;
    Value popped;
    if (!static_cast<ArrayObject&>(*operands[0].as_object()).pop_in_place(popped))
        return false;
    *result = popped;
    return true;
}

bool array_index_of_quick(Value const* operands, Value* result, std::uint32_t)
{
    if (!is_array_object(operands[0]))
        return false;
    std::uint32_t stopped_at = 0;
    std::optional<double> const found = dense_index_of(static_cast<ArrayObject const&>(*operands[0].as_object()), operands[1], 0, false, stopped_at);
    if (!found)
        return false;
    *result = Value::number(*found);
    return true;
}

bool array_includes_quick(Value const* operands, Value* result, std::uint32_t)
{
    if (!is_array_object(operands[0]))
        return false;
    std::uint32_t stopped_at = 0;
    std::optional<double> const found = dense_index_of(static_cast<ArrayObject const&>(*operands[0].as_object()), operands[1], 0, true, stopped_at);
    if (!found)
        return false;
    *result = Value::boolean(*found >= 0);
    return true;
}

bool scripted_is_array_quick(Value const* operands, Value* result, std::uint32_t)
{
    *result = Value::boolean(is_array_object(operands[1]));
    return true;
}

bool scripted_callable_quick(Value const* operands, Value* result, std::uint32_t)
{
    *result = Value::boolean(Interpreter::is_callable(operands[1]));
    return true;
}

// Whether the array ArraySpeciesCreate answered last was its own plain one
// (read by the script at once, before anything else can run).
thread_local bool scripted_made_plain = false;

bool scripted_append_quick(Value const* operands, Value* result, std::uint32_t)
{
    if (!is_array_object(operands[1]))
        return false;
    auto& array = static_cast<ArrayObject&>(*operands[1].as_object());
    // (Only where the write is one into the dense storage's end: no cell is made.)
    if (array.length() != array.dense_size() || array.length() == 0xFFFFFFFFu)
        return false;
    array.push(operands[2]);
    *result = Value::undefined();
    return true;
}

bool scripted_skip_quick(Value const* operands, Value* result, std::uint32_t)
{
    if (!is_array_object(operands[1]))
        return false;
    auto& array = static_cast<ArrayObject&>(*operands[1].as_object());
    if (array.length() == 0xFFFFFFFFu)
        return false;
    array.set_length(array.length() + 1);
    *result = Value::undefined();
    return true;
}

// The realm's object of those methods, made by running the script with
// what it is handed; null when that fails (the natives serve then).
Object* scripted_array_methods(Interpreter& in)
{
    if (Object* const made = in.intrinsics().scripted_array_methods)
        return made;
    Interpreter::Roots const roots(in);
    Outcome const outcome = in.run_script(scripted_array_source, "array-methods", true);
    if (!outcome.ok || !Interpreter::is_callable(outcome.value))
        return nullptr;
    in.root(outcome.value);
    // (Each of them is copied per call site by optimized callers.)
    if (auto* const made = dynamic_cast<ScriptFunction*>(outcome.value.as_object()); made != nullptr && made->node().program != nullptr)
        const_cast<Program*>(made->node().program)->specialize_calls = true;
    NativeFunction* const is_array = in.new_native("", 1, [](Interpreter&, Value const&, Args args) -> std::optional<Value> {
        return Value::boolean(is_array_object(argument(args, 0)));
    });
    is_array->set_quick(scripted_is_array_quick, 1);
    in.root(Value::object(is_array));
    NativeFunction* const callable = in.new_native("", 1, [](Interpreter&, Value const&, Args args) -> std::optional<Value> {
        return Value::boolean(Interpreter::is_callable(argument(args, 0)));
    });
    callable->set_quick(scripted_callable_quick, 1);
    in.root(Value::object(callable));
    NativeFunction* const not_callable = in.new_native("", 1, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        return interp.throw_type_error(interp.describe(argument(args, 0)) + " is not a function");
    });
    in.root(Value::object(not_callable));
    NativeFunction* const to_object = in.new_native("", 1, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        std::optional<Object*> const object = interp.to_object(argument(args, 0));
        if (!object)
            return std::nullopt;
        return Value::object(*object);
    });
    in.root(Value::object(to_object));
    NativeFunction* const length_of = in.new_native("", 1, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        std::optional<double> const length = interp.length_of_array_like(*argument(args, 0).as_object());
        if (!length)
            return std::nullopt;
        return Value::number(*length);
    });
    in.root(Value::object(length_of));
    NativeFunction* const call_with = in.new_native("", 5, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        Value const passed[3] = { argument(args, 2), argument(args, 3), argument(args, 4) };
        return interp.call(argument(args, 0), argument(args, 1), passed);
    });
    in.root(Value::object(call_with));
    NativeFunction* const create = in.new_native("", 2, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        // ArraySpeciesCreate, with its answer noted as plain when it is
        // the array of step 2 or 6: made empty then, whatever length was
        // asked for, since the script fills it from the front (a length
        // no array can have is still that step's RangeError).
        scripted_made_plain = false;
        Object& original = *argument(args, 0).as_object();
        std::optional<double> const length = interp.to_number(argument(args, 1));
        if (!length)
            return std::nullopt;
        bool plain = false;
        std::optional<Value> const created = array_species_create(interp, original, *length, &plain);
        if (!created)
            return std::nullopt;
        scripted_made_plain = plain;
        return created;
    });
    in.root(Value::object(create));
    NativeFunction* const plain = in.new_native("", 0, [](Interpreter&, Value const&, Args) -> std::optional<Value> {
        bool const was = scripted_made_plain;
        scripted_made_plain = false;
        return Value::boolean(was);
    });
    in.root(Value::object(plain));
    NativeFunction* const append = in.new_native("", 2, [](Interpreter&, Value const&, Args args) -> std::optional<Value> {
        if (is_array_object(argument(args, 0)))
            static_cast<ArrayObject&>(*argument(args, 0).as_object()).push(argument(args, 1));
        return Value::undefined();
    });
    append->set_quick(scripted_append_quick, 2);
    in.root(Value::object(append));
    NativeFunction* const skip = in.new_native("", 1, [](Interpreter&, Value const&, Args args) -> std::optional<Value> {
        if (is_array_object(argument(args, 0))) {
            auto& array = static_cast<ArrayObject&>(*argument(args, 0).as_object());
            if (array.length() != 0xFFFFFFFFu)
                array.set_length(array.length() + 1);
        }
        return Value::undefined();
    });
    skip->set_quick(scripted_skip_quick, 1);
    in.root(Value::object(skip));
    NativeFunction* const define = in.new_native("", 3, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        // CreateDataPropertyOrThrow (§7.3.7).
        std::optional<double> const index = interp.to_number(argument(args, 1));
        if (!index)
            return std::nullopt;
        std::optional<bool> const made = create_at(interp, *argument(args, 0).as_object(), *index, argument(args, 2));
        if (!made)
            return std::nullopt;
        if (!*made)
            return interp.throw_type_error("Cannot define a property on the object: it is not extensible, or the property cannot be redefined");
        return Value::undefined();
    });
    in.root(Value::object(define));
    Value const handed[11] = { Value::object(is_array), Value::object(callable), Value::object(not_callable), Value::object(to_object),
        Value::object(length_of), Value::object(call_with), Value::object(create), Value::object(plain), Value::object(append),
        Value::object(skip), Value::object(define) };
    std::optional<Value> const methods = in.call(outcome.value, Value::undefined(), handed);
    if (!methods || !methods->is_object()) {
        if (!methods)
            in.take_exception();
        return nullptr;
    }
    in.root(*methods);
    // Each takes one argument as §23.1.3 counts them (`thisArg` is optional).
    for (std::string_view const name : { "forEach", "some", "every", "find", "findIndex", "filter", "map" }) {
        std::optional<Value> const method = methods->as_object()->get(in, in.key(name), *methods);
        if (!method || !method->is_object()) {
            if (!method)
                in.take_exception();
            return nullptr;
        }
        if (!method->as_object()->define_own_property(PropertyKey::atom(in.atoms().length), PropertyDescriptor::data(Value::int32(1), Configurable)))
            return nullptr;
    }
    in.intrinsics().scripted_array_methods = methods->as_object();
    return methods->as_object();
}


// One of those methods, for the property of the array prototype it is the
// value of; the native in its place when the script could not be run.
Value scripted_array_method(Object&, PropertyKey const& key, RealmRecord& realm)
{
    Interpreter& in = *realm.interpreter;
    Interpreter::RealmScope const scope(in, &realm);
    std::string const name = key.is_string() && key.as_cell() != nullptr ? key.as_atom()->to_utf8() : std::string();
    if (Object* const methods = scripted_array_methods(in)) {
        if (std::optional<Value> const method = methods->get(in, key, Value::object(methods)); method && method->is_object())
            return *method;
        if (in.has_exception())
            in.take_exception();
    }
    Visit const kind = name == "forEach" ? Visit::ForEach : name == "some" ? Visit::Some : name == "every" ? Visit::Every : name == "find" ? Visit::Find
        : name == "filter" ? Visit::Filter : name == "map" ? Visit::Map : Visit::FindIndex;
    return Value::object(in.new_native(name, 1, [kind](Interpreter& interp, Value const& this_value, Args args) { return visit_elements(interp, this_value, args, kind); }));
}

void install_prototype(Interpreter& in, Object& prototype)
{
    define_method(in, prototype, "at", 1, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        Interpreter::Roots const roots(interp);
        std::optional<Subject> const subject = subject_of(interp, this_value);
        if (!subject)
            return std::nullopt;
        std::optional<double> const relative = interp.to_integer_or_infinity(argument(args, 0));
        if (!relative)
            return std::nullopt;
        double const k = *relative >= 0 ? *relative : subject->length + *relative;
        if (k < 0 || k >= subject->length)
            return Value::undefined();
        return get_at(interp, *subject->object, k);
    });
    define_method(in, prototype, "concat", 1, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        // §23.1.3.2: spreadable arguments contribute their elements,
        // holes included as holes; the rest are appended whole.
        Interpreter::Roots const roots(interp);
        std::optional<Object*> const object = interp.to_object(this_value);
        if (!object)
            return std::nullopt;
        interp.root(Value::object(*object));
        std::optional<Value> const created = array_species_create(interp, **object, 0);
        if (!created)
            return std::nullopt;
        interp.root(*created);
        Object& result = *created->as_object();
        double n = 0;
        std::vector<Value> items;
        items.push_back(Value::object(*object));
        for (Value const& arg : args) {
            interp.root(arg);
            items.push_back(arg);
        }
        for (Value const& item : items) {
            std::optional<bool> const spreadable = is_concat_spreadable(interp, item);
            if (!spreadable)
                return std::nullopt;
            if (*spreadable) {
                Object& source = *item.as_object();
                std::optional<double> const length = interp.length_of_array_like(source);
                if (!length)
                    return std::nullopt;
                if (n + *length > max_safe_integer)
                    return interp.throw_type_error("array too long");
                for (double k = 0; k < *length; ++k, ++n) {
                    std::optional<bool> const present = has_at(interp, source, k);
                    if (!present)
                        return std::nullopt;
                    if (!*present)
                        continue;
                    std::optional<Value> const element = get_at(interp, source, k);
                    if (!element)
                        return std::nullopt;
                    if (!create_at(interp, result, n, *element))
                        return std::nullopt;
                }
            } else {
                if (n >= max_safe_integer)
                    return interp.throw_type_error("array too long");
                if (!create_at(interp, result, n, item))
                    return std::nullopt;
                ++n;
            }
        }
        if (!set_length(interp, result, n))
            return std::nullopt;
        return Value::object(&result);
    });
    define_method(in, prototype, "copyWithin", 2, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        // §23.1.3.4.
        Interpreter::Roots const roots(interp);
        std::optional<Subject> const subject = subject_of(interp, this_value);
        if (!subject)
            return std::nullopt;
        Object& object = *subject->object;
        double const length = subject->length;
        std::optional<double> const to = relative_index(interp, argument(args, 0), length, 0);
        if (!to)
            return std::nullopt;
        std::optional<double> const from = relative_index(interp, argument(args, 1), length, 0);
        if (!from)
            return std::nullopt;
        std::optional<double> const final = relative_index(interp, argument(args, 2), length, length);
        if (!final)
            return std::nullopt;
        double count = std::min(*final - *from, length - *to);
        double source = *from;
        double target = *to;
        double direction = 1;
        if (source < target && target < source + count) {
            direction = -1;
            source += count - 1;
            target += count - 1;
        }
        while (count > 0) {
            std::optional<bool> const present = has_at(interp, object, source);
            if (!present)
                return std::nullopt;
            if (*present) {
                std::optional<Value> const element = get_at(interp, object, source);
                if (!element)
                    return std::nullopt;
                if (!set_at(interp, object, target, *element))
                    return std::nullopt;
            } else if (!delete_at(interp, object, target)) {
                return std::nullopt;
            }
            source += direction;
            target += direction;
            --count;
        }
        return Value::object(&object);
    });
    prototype.put_lazy_value(in.key("every"), scripted_array_method, *in.current_realm(), builtin_attributes);
    define_method(in, prototype, "fill", 1, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        // §23.1.3.7.
        Interpreter::Roots const roots(interp);
        std::optional<Subject> const subject = subject_of(interp, this_value);
        if (!subject)
            return std::nullopt;
        double const length = subject->length;
        std::optional<double> const start = relative_index(interp, argument(args, 1), length, 0);
        if (!start)
            return std::nullopt;
        std::optional<double> const end = relative_index(interp, argument(args, 2), length, length);
        if (!end)
            return std::nullopt;
        Value const value = argument(args, 0);
        interp.root(value);
        // An array whose elements in question are dense ones or holes at
        // their end is filled where they lie (the conversions above may
        // have run script: the array is looked at as it is now).
        if (subject->object->is_array() && *start < *end) {
            auto& array = static_cast<ArrayObject&>(*subject->object);
            if (array.length() == length && array.fill_in_place(static_cast<std::uint32_t>(*start), static_cast<std::uint32_t>(*end), value))
                return Value::object(subject->object);
        }
        for (double k = *start; k < *end; ++k) {
            if (!set_at(interp, *subject->object, k, value))
                return std::nullopt;
        }
        return Value::object(subject->object);
    });
    prototype.put_lazy_value(in.key("filter"), scripted_array_method, *in.current_realm(), builtin_attributes);
    prototype.put_lazy_value(in.key("find"), scripted_array_method, *in.current_realm(), builtin_attributes);
    prototype.put_lazy_value(in.key("findIndex"), scripted_array_method, *in.current_realm(), builtin_attributes);
    define_method(in, prototype, "findLast", 1, [](Interpreter& interp, Value const& this_value, Args args) { return visit_elements(interp, this_value, args, Visit::FindLast); });
    define_method(in, prototype, "findLastIndex", 1, [](Interpreter& interp, Value const& this_value, Args args) { return visit_elements(interp, this_value, args, Visit::FindLastIndex); });
    define_method(in, prototype, "flat", 0, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        // §23.1.3.13.
        Interpreter::Roots const roots(interp);
        std::optional<Subject> const subject = subject_of(interp, this_value);
        if (!subject)
            return std::nullopt;
        double depth = 1;
        if (!argument(args, 0).is_undefined()) {
            std::optional<double> const given = interp.to_integer_or_infinity(argument(args, 0));
            if (!given)
                return std::nullopt;
            depth = *given < 0 ? 0 : *given;
        }
        std::optional<Value> const created = array_species_create(interp, *subject->object, 0);
        if (!created)
            return std::nullopt;
        interp.root(*created);
        if (!flatten_into(interp, *created->as_object(), *subject->object, subject->length, 0, depth, Value::undefined(), Value::undefined()))
            return std::nullopt;
        return *created;
    });
    define_method(in, prototype, "flatMap", 1, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        // §23.1.3.14.
        Interpreter::Roots const roots(interp);
        std::optional<Subject> const subject = subject_of(interp, this_value);
        if (!subject)
            return std::nullopt;
        std::optional<Value> const mapper = require_callable(interp, argument(args, 0));
        if (!mapper)
            return std::nullopt;
        std::optional<Value> const created = array_species_create(interp, *subject->object, 0);
        if (!created)
            return std::nullopt;
        interp.root(*created);
        if (!flatten_into(interp, *created->as_object(), *subject->object, subject->length, 0, 1, *mapper, argument(args, 1)))
            return std::nullopt;
        return *created;
    });
    prototype.put_lazy_value(in.key("forEach"), scripted_array_method, *in.current_realm(), builtin_attributes);
    define_quick_method(in, prototype, "includes", 1, [](Interpreter& interp, Value const& this_value, Args args) { return index_of(interp, this_value, args, false, true); }, &array_includes_quick, 1);
    define_quick_method(in, prototype, "indexOf", 1, [](Interpreter& interp, Value const& this_value, Args args) { return index_of(interp, this_value, args, false, false); }, &array_index_of_quick, 1);
    define_method(in, prototype, "join", 1, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        Interpreter::Roots const roots(interp);
        std::optional<Subject> const subject = subject_of(interp, this_value);
        if (!subject)
            return std::nullopt;
        std::u16string separator = u",";
        if (!argument(args, 0).is_undefined()) {
            std::optional<JsString*> const text = interp.to_string(argument(args, 0));
            if (!text)
                return std::nullopt;
            separator = (*text)->data();
        }
        return join_elements(interp, *subject->object, subject->length, separator, false);
    });
    define_method(in, prototype, "lastIndexOf", 1, [](Interpreter& interp, Value const& this_value, Args args) { return index_of(interp, this_value, args, true, false); });
    prototype.put_lazy_value(in.key("map"), scripted_array_method, *in.current_realm(), builtin_attributes);
    define_quick_method(in, prototype, "pop", 0, [](Interpreter& interp, Value const& this_value, Args) -> std::optional<Value> {
        // §23.1.3.22.
        Interpreter::Roots const roots(interp);
        std::optional<Subject> const subject = subject_of(interp, this_value);
        if (!subject)
            return std::nullopt;
        Object& object = *subject->object;
        if (subject->length == 0) {
            if (!set_length(interp, object, 0))
                return std::nullopt;
            return Value::undefined();
        }
        double const last = subject->length - 1;
        std::optional<Value> const element = get_at(interp, object, last);
        if (!element)
            return std::nullopt;
        interp.root(*element);
        if (!delete_at(interp, object, last))
            return std::nullopt;
        if (!set_length(interp, object, last))
            return std::nullopt;
        return *element;
    }, &array_pop_quick, 0);
    define_quick_method(in, prototype, "push", 1, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        // §23.1.3.23.
        Interpreter::Roots const roots(interp);
        std::optional<Subject> const subject = subject_of(interp, this_value);
        if (!subject)
            return std::nullopt;
        Object& object = *subject->object;
        double length = subject->length;
        if (length + static_cast<double>(args.size()) > max_safe_integer)
            return interp.throw_type_error("Pushing " + std::to_string(args.size()) + " elements on an array-like of length " + number_to_utf8(length) + " is disallowed, as the total surpasses 2**53-1");
        for (Value const& arg : args) {
            if (!set_at(interp, object, length, arg))
                return std::nullopt;
            ++length;
        }
        if (!set_length(interp, object, length))
            return std::nullopt;
        return Value::number(length);
    }, &array_push_quick, Function::quick_any);
    define_method(in, prototype, "reduce", 1, [](Interpreter& interp, Value const& this_value, Args args) { return reduce_elements(interp, this_value, args, false); });
    define_method(in, prototype, "reduceRight", 1, [](Interpreter& interp, Value const& this_value, Args args) { return reduce_elements(interp, this_value, args, true); });
    define_method(in, prototype, "reverse", 0, [](Interpreter& interp, Value const& this_value, Args) -> std::optional<Value> {
        // §23.1.3.26: pairs swap from both ends, holes staying holes.
        Interpreter::Roots const roots(interp);
        std::optional<Subject> const subject = subject_of(interp, this_value);
        if (!subject)
            return std::nullopt;
        Object& object = *subject->object;
        double const length = subject->length;
        double const middle = std::floor(length / 2);
        for (double lower = 0; lower != middle; ++lower) {
            Interpreter::Roots const pair_roots(interp);
            double const upper = length - lower - 1;
            std::optional<bool> const lower_exists = has_at(interp, object, lower);
            if (!lower_exists)
                return std::nullopt;
            Value lower_value;
            if (*lower_exists) {
                std::optional<Value> const value = get_at(interp, object, lower);
                if (!value)
                    return std::nullopt;
                lower_value = *value;
                interp.root(lower_value);
            }
            std::optional<bool> const upper_exists = has_at(interp, object, upper);
            if (!upper_exists)
                return std::nullopt;
            Value upper_value;
            if (*upper_exists) {
                std::optional<Value> const value = get_at(interp, object, upper);
                if (!value)
                    return std::nullopt;
                upper_value = *value;
                interp.root(upper_value);
            }
            if (*lower_exists && *upper_exists) {
                if (!set_at(interp, object, lower, upper_value) || !set_at(interp, object, upper, lower_value))
                    return std::nullopt;
            } else if (*upper_exists) {
                if (!set_at(interp, object, lower, upper_value) || !delete_at(interp, object, upper))
                    return std::nullopt;
            } else if (*lower_exists) {
                if (!delete_at(interp, object, lower) || !set_at(interp, object, upper, lower_value))
                    return std::nullopt;
            }
        }
        return Value::object(&object);
    });
    define_method(in, prototype, "shift", 0, [](Interpreter& interp, Value const& this_value, Args) -> std::optional<Value> {
        // §23.1.3.27.
        Interpreter::Roots const roots(interp);
        std::optional<Subject> const subject = subject_of(interp, this_value);
        if (!subject)
            return std::nullopt;
        Object& object = *subject->object;
        double const length = subject->length;
        if (length == 0) {
            if (!set_length(interp, object, 0))
                return std::nullopt;
            return Value::undefined();
        }
        std::optional<Value> const first = get_at(interp, object, 0);
        if (!first)
            return std::nullopt;
        interp.root(*first);
        for (double k = 1; k < length; ++k) {
            std::optional<bool> const present = has_at(interp, object, k);
            if (!present)
                return std::nullopt;
            if (*present) {
                std::optional<Value> const element = get_at(interp, object, k);
                if (!element)
                    return std::nullopt;
                if (!set_at(interp, object, k - 1, *element))
                    return std::nullopt;
            } else if (!delete_at(interp, object, k - 1)) {
                return std::nullopt;
            }
        }
        if (!delete_at(interp, object, length - 1))
            return std::nullopt;
        if (!set_length(interp, object, length - 1))
            return std::nullopt;
        return *first;
    });
    define_method(in, prototype, "slice", 2, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        // §23.1.3.28.
        Interpreter::Roots const roots(interp);
        std::optional<Subject> const subject = subject_of(interp, this_value);
        if (!subject)
            return std::nullopt;
        Object& object = *subject->object;
        double const length = subject->length;
        std::optional<double> const start = relative_index(interp, argument(args, 0), length, 0);
        if (!start)
            return std::nullopt;
        std::optional<double> const end = relative_index(interp, argument(args, 1), length, length);
        if (!end)
            return std::nullopt;
        double const count = std::max(*end - *start, 0.0);
        std::optional<Value> const created = array_species_create(interp, object, count);
        if (!created)
            return std::nullopt;
        interp.root(*created);
        Object& result = *created->as_object();
        double n = 0;
        for (double k = *start; k < *end; ++k, ++n) {
            std::optional<bool> const present = has_at(interp, object, k);
            if (!present)
                return std::nullopt;
            if (!*present)
                continue;
            std::optional<Value> const element = get_at(interp, object, k);
            if (!element)
                return std::nullopt;
            if (!create_at(interp, result, n, *element))
                return std::nullopt;
        }
        if (!set_length(interp, result, n))
            return std::nullopt;
        return *created;
    });
    prototype.put_lazy_value(in.key("some"), scripted_array_method, *in.current_realm(), builtin_attributes);
    define_method(in, prototype, "sort", 1, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        // §23.1.3.30: the comparator is checked before `this` is touched.
        Value const comparefn = argument(args, 0);
        if (!comparefn.is_undefined() && !Interpreter::is_callable(comparefn))
            return interp.throw_type_error("The comparison function must be either a function or undefined");
        Interpreter::Roots const roots(interp);
        interp.root(comparefn);
        std::optional<Subject> const subject = subject_of(interp, this_value);
        if (!subject)
            return std::nullopt;
        Object& object = *subject->object;
        double const length = subject->length;
        std::optional<std::vector<Value>> const sorted = sorted_values(interp, object, length, comparefn, true);
        if (!sorted)
            return std::nullopt;
        double k = 0;
        for (Value const& value : *sorted) {
            if (!set_at(interp, object, k, value))
                return std::nullopt;
            ++k;
        }
        for (; k < length; ++k) {
            if (!delete_at(interp, object, k))
                return std::nullopt;
        }
        return Value::object(&object);
    });
    define_method(in, prototype, "splice", 2, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        // §23.1.3.31.
        Interpreter::Roots const roots(interp);
        std::optional<Subject> const subject = subject_of(interp, this_value);
        if (!subject)
            return std::nullopt;
        Object& object = *subject->object;
        double const length = subject->length;
        std::optional<double> const start = relative_index(interp, argument(args, 0), length, 0);
        if (!start)
            return std::nullopt;
        double insert_count = 0;
        double delete_count = 0;
        if (args.size() == 1) {
            delete_count = length - *start;
        } else if (args.size() > 1) {
            insert_count = static_cast<double>(args.size() - 2);
            std::optional<double> const requested = interp.to_integer_or_infinity(args[1]);
            if (!requested)
                return std::nullopt;
            delete_count = std::min(std::max(*requested, 0.0), length - *start);
        }
        if (length + insert_count - delete_count > max_safe_integer)
            return interp.throw_type_error("array too long");
        bool plain = false;
        std::optional<Value> const created = array_species_create(interp, object, delete_count, &plain);
        if (!created)
            return std::nullopt;
        interp.root(*created);
        Object& removed = *created->as_object();
        // An array of dense elements alone, and the engine's own array
        // for what is taken out: spliced where the elements lie (making
        // the answer may have run script, so the array is looked at as
        // it is now).
        if (plain && object.is_array() && removed.is_array()) {
            auto& array = static_cast<ArrayObject&>(object);
            if (array.length() == length
                && array.splice_in_place(static_cast<std::uint32_t>(*start), static_cast<std::uint32_t>(delete_count),
                    args.size() > 2 ? args.subspan(2) : Args {}, static_cast<ArrayObject&>(removed)))
                return *created;
        }
        for (double k = 0; k < delete_count; ++k) {
            double const from = *start + k;
            std::optional<bool> const present = has_at(interp, object, from);
            if (!present)
                return std::nullopt;
            if (!*present)
                continue;
            std::optional<Value> const element = get_at(interp, object, from);
            if (!element)
                return std::nullopt;
            if (!create_at(interp, removed, k, *element))
                return std::nullopt;
        }
        if (!set_length(interp, removed, delete_count))
            return std::nullopt;
        if (insert_count < delete_count) {
            for (double k = *start; k < length - delete_count; ++k) {
                double const from = k + delete_count;
                double const to = k + insert_count;
                std::optional<bool> const present = has_at(interp, object, from);
                if (!present)
                    return std::nullopt;
                if (*present) {
                    std::optional<Value> const element = get_at(interp, object, from);
                    if (!element)
                        return std::nullopt;
                    if (!set_at(interp, object, to, *element))
                        return std::nullopt;
                } else if (!delete_at(interp, object, to)) {
                    return std::nullopt;
                }
            }
            for (double k = length; k > length - delete_count + insert_count; --k) {
                if (!delete_at(interp, object, k - 1))
                    return std::nullopt;
            }
        } else if (insert_count > delete_count) {
            for (double k = length - delete_count; k > *start; --k) {
                double const from = k + delete_count - 1;
                double const to = k + insert_count - 1;
                std::optional<bool> const present = has_at(interp, object, from);
                if (!present)
                    return std::nullopt;
                if (*present) {
                    std::optional<Value> const element = get_at(interp, object, from);
                    if (!element)
                        return std::nullopt;
                    if (!set_at(interp, object, to, *element))
                        return std::nullopt;
                } else if (!delete_at(interp, object, to)) {
                    return std::nullopt;
                }
            }
        }
        for (std::size_t k = 2; k < args.size(); ++k) {
            if (!set_at(interp, object, *start + static_cast<double>(k - 2), args[k]))
                return std::nullopt;
        }
        if (!set_length(interp, object, length - delete_count + insert_count))
            return std::nullopt;
        return *created;
    });
    define_method(in, prototype, "toLocaleString", 0, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        Interpreter::Roots const roots(interp);
        std::optional<Subject> const subject = subject_of(interp, this_value);
        if (!subject)
            return std::nullopt;
        Value const locale_arguments[] = { argument(args, 0), argument(args, 1) };
        return join_elements(interp, *subject->object, subject->length, u",", true, locale_arguments);
    });
    define_method(in, prototype, "toReversed", 0, [](Interpreter& interp, Value const& this_value, Args) -> std::optional<Value> {
        // §23.1.3.33.
        Interpreter::Roots const roots(interp);
        std::optional<Subject> const subject = subject_of(interp, this_value);
        if (!subject)
            return std::nullopt;
        std::optional<ArrayObject*> const array = array_create(interp, subject->length);
        if (!array)
            return std::nullopt;
        interp.root(Value::object(*array));
        for (double k = 0; k < subject->length; ++k) {
            std::optional<Value> const element = get_at(interp, *subject->object, subject->length - k - 1);
            if (!element)
                return std::nullopt;
            if (!create_at(interp, **array, k, *element))
                return std::nullopt;
        }
        return Value::object(*array);
    });
    define_method(in, prototype, "toSorted", 1, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        // §23.1.3.34: holes read as undefined and sort to the end.
        Value const comparefn = argument(args, 0);
        if (!comparefn.is_undefined() && !Interpreter::is_callable(comparefn))
            return interp.throw_type_error("The comparison function must be either a function or undefined");
        Interpreter::Roots const roots(interp);
        interp.root(comparefn);
        std::optional<Subject> const subject = subject_of(interp, this_value);
        if (!subject)
            return std::nullopt;
        std::optional<ArrayObject*> const array = array_create(interp, subject->length);
        if (!array)
            return std::nullopt;
        interp.root(Value::object(*array));
        std::optional<std::vector<Value>> const sorted = sorted_values(interp, *subject->object, subject->length, comparefn, false);
        if (!sorted)
            return std::nullopt;
        for (std::size_t k = 0; k < sorted->size(); ++k) {
            if (!create_at(interp, **array, static_cast<double>(k), (*sorted)[k]))
                return std::nullopt;
        }
        return Value::object(*array);
    });
    define_method(in, prototype, "toSpliced", 2, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        // §23.1.3.35.
        Interpreter::Roots const roots(interp);
        std::optional<Subject> const subject = subject_of(interp, this_value);
        if (!subject)
            return std::nullopt;
        Object& object = *subject->object;
        double const length = subject->length;
        std::optional<double> const start = relative_index(interp, argument(args, 0), length, 0);
        if (!start)
            return std::nullopt;
        double insert_count = 0;
        double skip_count = 0;
        if (args.size() == 1) {
            skip_count = length - *start;
        } else if (args.size() > 1) {
            insert_count = static_cast<double>(args.size() - 2);
            std::optional<double> const requested = interp.to_integer_or_infinity(args[1]);
            if (!requested)
                return std::nullopt;
            skip_count = std::min(std::max(*requested, 0.0), length - *start);
        }
        double const new_length = length + insert_count - skip_count;
        if (new_length > max_safe_integer)
            return interp.throw_type_error("array too long");
        std::optional<ArrayObject*> const array = array_create(interp, new_length);
        if (!array)
            return std::nullopt;
        interp.root(Value::object(*array));
        double k = 0;
        for (; k < *start; ++k) {
            std::optional<Value> const element = get_at(interp, object, k);
            if (!element)
                return std::nullopt;
            if (!create_at(interp, **array, k, *element))
                return std::nullopt;
        }
        for (std::size_t j = 2; j < args.size(); ++j, ++k) {
            if (!create_at(interp, **array, k, args[j]))
                return std::nullopt;
        }
        for (double from = *start + skip_count; k < new_length; ++k, ++from) {
            std::optional<Value> const element = get_at(interp, object, from);
            if (!element)
                return std::nullopt;
            if (!create_at(interp, **array, k, *element))
                return std::nullopt;
        }
        return Value::object(*array);
    });
    define_method(in, prototype, "toString", 0, [](Interpreter& interp, Value const& this_value, Args) -> std::optional<Value> {
        // §23.1.3.36: join when there is one, Object.prototype.toString
        // otherwise.
        Interpreter::Roots const roots(interp);
        std::optional<Object*> const object = interp.to_object(this_value);
        if (!object)
            return std::nullopt;
        interp.root(Value::object(*object));
        std::optional<Value> const join = interp.get(**object, interp.key("join"));
        if (!join)
            return std::nullopt;
        if (Interpreter::is_callable(*join))
            return interp.call(*join, Value::object(*object), {});
        std::optional<Value> const to_string = interp.get(*interp.intrinsics().object_prototype, PropertyKey::atom(interp.atoms().to_string));
        if (!to_string)
            return std::nullopt;
        return interp.call(*to_string, Value::object(*object), {});
    });
    define_method(in, prototype, "unshift", 1, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        // §23.1.3.37.
        Interpreter::Roots const roots(interp);
        std::optional<Subject> const subject = subject_of(interp, this_value);
        if (!subject)
            return std::nullopt;
        Object& object = *subject->object;
        double const length = subject->length;
        auto const count = static_cast<double>(args.size());
        if (count > 0) {
            if (length + count > max_safe_integer)
                return interp.throw_type_error("array too long");
            for (double k = length; k > 0; --k) {
                double const from = k - 1;
                double const to = k + count - 1;
                std::optional<bool> const present = has_at(interp, object, from);
                if (!present)
                    return std::nullopt;
                if (*present) {
                    std::optional<Value> const element = get_at(interp, object, from);
                    if (!element)
                        return std::nullopt;
                    if (!set_at(interp, object, to, *element))
                        return std::nullopt;
                } else if (!delete_at(interp, object, to)) {
                    return std::nullopt;
                }
            }
            for (std::size_t j = 0; j < args.size(); ++j) {
                if (!set_at(interp, object, static_cast<double>(j), args[j]))
                    return std::nullopt;
            }
        }
        if (!set_length(interp, object, length + count))
            return std::nullopt;
        return Value::number(length + count);
    });
    define_method(in, prototype, "with", 2, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        // §23.1.3.39.
        Interpreter::Roots const roots(interp);
        std::optional<Subject> const subject = subject_of(interp, this_value);
        if (!subject)
            return std::nullopt;
        double const length = subject->length;
        std::optional<double> const relative = interp.to_integer_or_infinity(argument(args, 0));
        if (!relative)
            return std::nullopt;
        double const actual = *relative >= 0 ? *relative : length + *relative;
        if (actual >= length || actual < 0)
            return interp.throw_range_error("Invalid index : " + number_to_utf8(*relative));
        Value const value = argument(args, 1);
        interp.root(value);
        std::optional<ArrayObject*> const array = array_create(interp, length);
        if (!array)
            return std::nullopt;
        interp.root(Value::object(*array));
        for (double k = 0; k < length; ++k) {
            Value element = value;
            if (k != actual) {
                std::optional<Value> const read = get_at(interp, *subject->object, k);
                if (!read)
                    return std::nullopt;
                element = *read;
            }
            if (!create_at(interp, **array, k, element))
                return std::nullopt;
        }
        return Value::object(*array);
    });
}

} // namespace

Value array_method_in_script(Object& holder, PropertyKey const& key, RealmRecord& realm)
{
    return scripted_array_method(holder, key, realm);
}

void install_array(Interpreter& in)
{
    Intrinsics& i = in.intrinsics();
    Heap::NoCollect const guard(in.heap());
    Object& prototype = *i.array_prototype;
    NativeFunction* constructor = in.new_native(
        "Array", 1,
        [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
            return construct_array(interp, args, interp.intrinsics().array_constructor);
        },
        [](Interpreter& interp, Args args, Object* new_target) -> std::optional<Value> {
            return construct_array(interp, args, new_target);
        });
    i.array_constructor = constructor;
    constructor->put(PropertyKey::atom(in.atoms().prototype), Value::object(&prototype), frozen_attributes);
    prototype.put(PropertyKey::atom(in.atoms().constructor), Value::object(constructor), builtin_attributes);
    in.global()->put(in.key("Array"), Value::object(constructor), builtin_attributes);

    // §23.1.2.5: Array[@@species] answers the constructor itself.
    {
        Heap::NoCollect const species_guard(in.heap());
        NativeFunction* getter = in.new_native("get [Symbol.species]", 0, [](Interpreter&, Value const& this_value, Args) -> std::optional<Value> { return this_value; });
        constructor->put_accessor(PropertyKey::symbol(in.atoms().symbol_species), getter, nullptr, Configurable);
    }
    define_method(in, *constructor, "isArray", 1, [](Interpreter& interp, Value const&, Args args) -> std::optional<Value> {
        // §23.1.2.2 is IsArray, which answers for a proxy's target.
        Value const value = argument(args, 0);
        if (!value.is_object())
            return Value::boolean(false);
        std::optional<bool> const array = interp.is_array(*value.as_object());
        if (!array)
            return std::nullopt;
        return Value::boolean(*array);
    });
    define_method(in, *constructor, "of", 0, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        // §23.1.2.3: `this` constructed with the count when it is a
        // constructor, an array otherwise; the values defined in order,
        // then the length set.
        Interpreter::Roots const roots(interp);
        std::vector<Value> values(args.begin(), args.end());
        for (Value const& value : values)
            interp.root(value);
        interp.root(this_value);
        auto const length = static_cast<double>(values.size());
        std::optional<Object*> const array = construct_or_array(interp, this_value, length);
        if (!array)
            return std::nullopt;
        interp.root(Value::object(*array));
        for (std::size_t k = 0; k < values.size(); ++k) {
            if (!create_at(interp, **array, static_cast<double>(k), values[k]))
                return std::nullopt;
        }
        if (!set_length(interp, **array, length))
            return std::nullopt;
        return Value::object(*array);
    });
    define_method(in, *constructor, "from", 1, [](Interpreter& interp, Value const& this_value, Args args) -> std::optional<Value> {
        // §23.1.2.1: an iterable is walked with its @@iterator, read once;
        // anything else is read as an array-like by its length. Both fill
        // `this` constructed when it is a constructor, an array otherwise —
        // for an iterable, before the iterator is asked for.
        Interpreter::Roots const roots(interp);
        Value const items = argument(args, 0);
        Value const mapper = argument(args, 1);
        if (!mapper.is_undefined() && !Interpreter::is_callable(mapper))
            return interp.throw_type_error(interp.describe(mapper) + " is not a function");
        Value const this_argument = argument(args, 2);
        interp.root(this_value);
        interp.root(items);
        interp.root(mapper);
        interp.root(this_argument);
        std::optional<Value> const using_iterator = interp.get_method(items, PropertyKey::symbol(interp.atoms().symbol_iterator));
        if (!using_iterator)
            return std::nullopt;
        if (!using_iterator->is_undefined()) {
            interp.root(*using_iterator);
            std::optional<Object*> const constructed = construct_or_array(interp, this_value, std::nullopt);
            if (!constructed)
                return std::nullopt;
            Object* array = *constructed;
            interp.root(Value::object(array));
            std::optional<IteratorRecord> record = interp.get_iterator_from_method(items, *using_iterator);
            if (!record)
                return std::nullopt;
            interp.root(record->iterator);
            interp.root(record->next_method);
            double k = 0;
            while (true) {
                Interpreter::Roots const element_roots(interp);
                Value next;
                std::optional<bool> const stepped = interp.iterator_step(*record, next);
                if (!stepped)
                    return std::nullopt;
                if (!*stepped) {
                    if (!set_length(interp, *array, k))
                        return std::nullopt;
                    return Value::object(array);
                }
                interp.root(next);
                Value mapped = next;
                if (!mapper.is_undefined()) {
                    Value const arguments[2] = { next, Value::number(k) };
                    std::optional<Value> const result = interp.call(mapper, this_argument, arguments);
                    if (!result) {
                        interp.iterator_close(*record, true);
                        return std::nullopt;
                    }
                    mapped = *result;
                    interp.root(mapped);
                }
                if (!create_at(interp, *array, k, mapped)) {
                    interp.iterator_close(*record, true);
                    return std::nullopt;
                }
                k += 1;
            }
        }
        std::optional<Object*> const array_like = interp.to_object(items);
        if (!array_like)
            return std::nullopt;
        interp.root(Value::object(*array_like));
        std::optional<double> const length = interp.length_of_array_like(**array_like);
        if (!length)
            return std::nullopt;
        std::optional<Object*> const array = construct_or_array(interp, this_value, *length);
        if (!array)
            return std::nullopt;
        interp.root(Value::object(*array));
        for (double k = 0; k < *length; ++k) {
            Interpreter::Roots const element_roots(interp);
            std::optional<Value> element = get_at(interp, **array_like, k);
            if (!element)
                return std::nullopt;
            if (!mapper.is_undefined()) {
                interp.root(*element);
                Value const arguments[2] = { *element, Value::number(k) };
                element = interp.call(mapper, this_argument, arguments);
                if (!element)
                    return std::nullopt;
            }
            if (!create_at(interp, **array, k, *element))
                return std::nullopt;
        }
        if (!set_length(interp, **array, *length))
            return std::nullopt;
        return Value::object(*array);
    });
    define_method(in, *constructor, "fromAsync", 1, array_from_async);
    install_prototype(in, prototype);
    {
        // §23.1.3.41: the names a `with` over an array must not see.
        Heap::NoCollect const unscopables_guard(in.heap());
        Object* unscopables = in.new_object(nullptr);
        unscopables->set_prototype(nullptr);
        for (std::string_view name : { "at", "copyWithin", "entries", "fill", "find", "findIndex", "findLast", "findLastIndex", "flat", "flatMap", "includes", "keys", "toReversed", "toSorted", "toSpliced", "values" })
            unscopables->put(in.key(name), Value::boolean(true));
        prototype.put(PropertyKey::symbol(in.atoms().symbol_unscopables), Value::object(unscopables), Configurable);
    }
}

}
