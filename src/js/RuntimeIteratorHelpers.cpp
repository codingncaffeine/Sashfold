#include "js/Runtime.h"

// Iterator (§27.1.3) and its helpers (§27.1.2, §27.1.4): the constructor,
// Iterator.from with the wrapper it puts around an iterator that is not
// one of ours, and the methods every iterator inherits — map, filter, take,
// drop and flatMap, which answer another iterator that pulls from the
// first as it is pulled from, and reduce, toArray, forEach, some, every and
// find, which run it to its end or as far as they need.

#include "js/Object.h"

#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace sashfold::js {

namespace {

using Args = std::span<Value const>;

// An iterator over another: what it pulls from, what it does to each
// value, and for flatMap the iterator it is in the middle of.
class IteratorHelperObject final : public Object {
public:
    enum class Kind : std::uint8_t { Map, Filter, Take, Drop, FlatMap };
    enum class State : std::uint8_t { Start, Yielded, Running, Done };

    IteratorHelperObject(Object* prototype, Kind the_kind, IteratorRecord const& the_source, Value const& the_function, double the_remaining)
        : Object(prototype, Class::IteratorHelper)
        , kind(the_kind)
        , source(the_source)
        , function(the_function)
        , remaining(the_remaining)
    {
    }
    Kind kind;
    State state = State::Start;
    IteratorRecord source;
    Value function;
    double remaining; // Take, Drop
    double counter = 0;
    std::optional<IteratorRecord> inner; // FlatMap

    void trace(Tracer& tracer) override
    {
        Object::trace(tracer);
        tracer.visit(source.iterator);
        tracer.visit(source.next_method);
        tracer.visit(function);
        if (inner) {
            tracer.visit(inner->iterator);
            tracer.visit(inner->next_method);
        }
    }
};

// What Iterator.from answers for an iterator that does not inherit from
// %Iterator.prototype% (§27.1.3.2.1.1).
class WrappedIteratorObject final : public Object {
public:
    WrappedIteratorObject(Object* prototype, IteratorRecord const& the_source)
        : Object(prototype, Class::WrappedIterator)
        , source(the_source)
    {
    }
    IteratorRecord source;
    void trace(Tracer& tracer) override
    {
        Object::trace(tracer);
        tracer.visit(source.iterator);
        tracer.visit(source.next_method);
    }
};

// GetIteratorDirect (§7.4.4): the object itself, its `next` read once.
std::optional<IteratorRecord> iterator_direct(Interpreter& in, Value const& object)
{
    std::optional<Value> const next = in.get(*object.as_object(), PropertyKey::atom(in.atoms().next));
    if (!next)
        return std::nullopt;
    IteratorRecord record;
    record.iterator = object;
    record.next_method = *next;
    return record;
}

// GetIteratorFlattenable (§7.4.5).
std::optional<IteratorRecord> iterator_flattenable(Interpreter& in, Value const& value, bool takes_strings)
{
    if (!value.is_object() && !(takes_strings && value.is_string()))
        return in.throw_type_error(in.describe(value) + " is not an object");
    Interpreter::Roots const roots(in);
    in.root(value);
    std::optional<Value> const method = in.get_method(value, PropertyKey::symbol(in.atoms().symbol_iterator));
    if (!method)
        return std::nullopt;
    Value iterator = value;
    if (!method->is_undefined()) {
        in.root(*method);
        std::optional<Value> const made = in.call(*method, value, {});
        if (!made)
            return std::nullopt;
        iterator = *made;
    }
    if (!iterator.is_object())
        return in.throw_type_error(in.describe(iterator) + " is not an object");
    in.root(iterator);
    return iterator_direct(in, iterator);
}

void root_record(Interpreter& in, IteratorRecord const& record)
{
    in.root(record.iterator);
    in.root(record.next_method);
}

// The receiver of a helper, before its `next` is read.
bool require_iterator(Interpreter& in, Value const& this_value, std::string_view method)
{
    if (this_value.is_object())
        return true;
    in.throw_type_error("Iterator.prototype." + std::string(method) + " called on non-object");
    return false;
}

// Throws what is wrong with an argument, with the iterator closed first.
std::nullopt_t refuse(Interpreter& in, Value const& iterator)
{
    IteratorRecord record;
    record.iterator = iterator;
    in.iterator_close(record, true);
    return std::nullopt;
}

std::optional<Value> require_function(Interpreter& in, Value const& iterator, Value const& function)
{
    if (Interpreter::is_callable(function))
        return function;
    in.throw_type_error(in.describe(function) + " is not a function");
    return refuse(in, iterator);
}

// One pull on a helper: the value it yields, or false at its end.
std::optional<bool> step(Interpreter& in, IteratorHelperObject& self, Value& out)
{
    using Kind = IteratorHelperObject::Kind;
    auto const call_with_count = [&](Value const& value) -> std::optional<Value> {
        Value const arguments[2] = { value, Value::number(self.counter) };
        std::optional<Value> const result = in.call(self.function, Value::undefined(), arguments);
        if (!result)
            in.iterator_close(self.source, true);
        self.counter += 1;
        return result;
    };
    switch (self.kind) {
    case Kind::Map: {
        Value value;
        std::optional<bool> const stepped = in.iterator_step(self.source, value);
        if (!stepped || !*stepped)
            return stepped;
        in.root(value);
        std::optional<Value> const mapped = call_with_count(value);
        if (!mapped)
            return std::nullopt;
        out = *mapped;
        return true;
    }
    case Kind::Filter:
        while (true) {
            Interpreter::Roots const roots(in);
            Value value;
            std::optional<bool> const stepped = in.iterator_step(self.source, value);
            if (!stepped || !*stepped)
                return stepped;
            in.root(value);
            std::optional<Value> const kept = call_with_count(value);
            if (!kept)
                return std::nullopt;
            if (Interpreter::to_boolean(*kept)) {
                out = value;
                return true;
            }
        }
    case Kind::Take:
        if (self.remaining <= 0) {
            if (!in.iterator_close(self.source, false))
                return std::nullopt;
            return false;
        }
        self.remaining -= 1; // of an infinity, none
        return in.iterator_step(self.source, out);
    case Kind::Drop:
        while (self.remaining > 0) {
            self.remaining -= 1;
            Value passed;
            std::optional<bool> const stepped = in.iterator_step(self.source, passed);
            if (!stepped || !*stepped)
                return stepped;
        }
        return in.iterator_step(self.source, out);
    case Kind::FlatMap:
        while (true) {
            Interpreter::Roots const roots(in);
            if (self.inner) {
                std::optional<bool> const stepped = in.iterator_step(*self.inner, out);
                if (!stepped) {
                    in.iterator_close(self.source, true);
                    return std::nullopt;
                }
                if (*stepped)
                    return true;
                self.inner.reset();
            }
            Value value;
            std::optional<bool> const stepped = in.iterator_step(self.source, value);
            if (!stepped || !*stepped)
                return stepped;
            in.root(value);
            std::optional<Value> const mapped = call_with_count(value);
            if (!mapped)
                return std::nullopt;
            in.root(*mapped);
            std::optional<IteratorRecord> const inner = iterator_flattenable(in, *mapped, false);
            if (!inner) {
                in.iterator_close(self.source, true);
                return std::nullopt;
            }
            self.inner = *inner;
        }
    }
    return false;
}

std::optional<IteratorHelperObject*> this_helper(Interpreter& in, Value const& this_value)
{
    if (this_value.is_object() && this_value.as_object()->class_id() == Object::Class::IteratorHelper)
        return static_cast<IteratorHelperObject*>(this_value.as_object());
    return in.throw_type_error("Iterator Helper method called on incompatible receiver " + in.describe(this_value));
}

std::optional<Value> helper_next(Interpreter& in, Value const& this_value, Args)
{
    using State = IteratorHelperObject::State;
    std::optional<IteratorHelperObject*> const found = this_helper(in, this_value);
    if (!found)
        return std::nullopt;
    IteratorHelperObject& self = **found;
    if (self.state == State::Running)
        return in.throw_type_error("Iterator Helper is already running");
    if (self.state == State::Done)
        return Value::object(in.create_iter_result(Value::undefined(), true));
    Interpreter::Roots const roots(in);
    in.root(this_value);
    self.state = State::Running;
    Value value;
    std::optional<bool> const stepped = step(in, self, value);
    self.state = stepped && *stepped ? State::Yielded : State::Done;
    if (!stepped)
        return std::nullopt;
    in.root(value);
    return Value::object(in.create_iter_result(*stepped ? value : Value::undefined(), !*stepped));
}

std::optional<Value> helper_return(Interpreter& in, Value const& this_value, Args)
{
    using State = IteratorHelperObject::State;
    std::optional<IteratorHelperObject*> const found = this_helper(in, this_value);
    if (!found)
        return std::nullopt;
    IteratorHelperObject& self = **found;
    if (self.state == State::Running)
        return in.throw_type_error("Iterator Helper is already running");
    Interpreter::Roots const roots(in);
    in.root(this_value);
    if (self.state != State::Done) {
        bool const started = self.state == State::Yielded;
        self.state = started ? State::Running : State::Done;
        bool closed = true;
        if (self.inner && !in.iterator_close(*self.inner, false)) {
            // The inner one's throw is the outcome; the outer is closed under it.
            in.iterator_close(self.source, true);
            closed = false;
        } else {
            closed = in.iterator_close(self.source, false);
        }
        self.state = State::Done;
        if (!closed)
            return std::nullopt;
    }
    return Value::object(in.create_iter_result(Value::undefined(), true));
}

std::optional<Value> make_helper(Interpreter& in, Value const& iterator, IteratorHelperObject::Kind kind, Value const& function, double remaining)
{
    std::optional<IteratorRecord> const source = iterator_direct(in, iterator);
    if (!source)
        return std::nullopt;
    root_record(in, *source);
    return Value::object(in.heap().allocate<IteratorHelperObject>(in.intrinsics().iterator_helper_prototype, kind, *source, function, remaining));
}

template<IteratorHelperObject::Kind kind>
std::optional<Value> with_function(Interpreter& in, Value const& this_value, Args arguments)
{
    using Kind = IteratorHelperObject::Kind;
    if (!require_iterator(in, this_value, kind == Kind::Map ? "map" : kind == Kind::Filter ? "filter" : "flatMap"))
        return std::nullopt;
    Interpreter::Roots const roots(in);
    in.root(this_value);
    std::optional<Value> const function = require_function(in, this_value, argument(arguments, 0));
    if (!function)
        return std::nullopt;
    in.root(*function);
    return make_helper(in, this_value, kind, *function, 0);
}

template<IteratorHelperObject::Kind kind>
std::optional<Value> with_limit(Interpreter& in, Value const& this_value, Args arguments)
{
    if (!require_iterator(in, this_value, kind == IteratorHelperObject::Kind::Take ? "take" : "drop"))
        return std::nullopt;
    Interpreter::Roots const roots(in);
    in.root(this_value);
    Value const given = argument(arguments, 0);
    in.root(given);
    std::optional<double> const number = in.to_number(given);
    if (!number)
        return refuse(in, this_value);
    if (std::isnan(*number) || std::trunc(*number) < 0 || (std::isfinite(*number) && *number > 9007199254740991.0)) {
        in.throw_range_error(in.describe(given) + " must be a positive count");
        return refuse(in, this_value);
    }
    return make_helper(in, this_value, kind, Value::undefined(), std::trunc(*number));
}

// The methods that run the iterator themselves. `visit` answers the result
// to stop at, nothing to go on, or throws.
enum class Visited : std::uint8_t { GoOn, Stop, Threw };
template<typename Visit>
std::optional<Value> run_to_end(Interpreter& in, IteratorRecord& record, Value const& at_end, Visit&& visit)
{
    double counter = 0;
    while (true) {
        Interpreter::Roots const roots(in);
        Value value;
        std::optional<bool> const stepped = in.iterator_step(record, value);
        if (!stepped)
            return std::nullopt;
        if (!*stepped)
            return at_end;
        in.root(value);
        Value result;
        Visited const visited = visit(value, counter, result);
        if (visited == Visited::Threw) {
            in.iterator_close(record, true);
            return std::nullopt;
        }
        if (visited == Visited::Stop) {
            in.root(result);
            if (!in.iterator_close(record, false))
                return std::nullopt;
            return result;
        }
        counter += 1;
    }
}

enum class Search : std::uint8_t { ForEach, Some, Every, Find };
template<Search search>
std::optional<Value> searching(Interpreter& in, Value const& this_value, Args arguments)
{
    static constexpr std::string_view names[] = { "forEach", "some", "every", "find" };
    if (!require_iterator(in, this_value, names[static_cast<std::size_t>(search)]))
        return std::nullopt;
    Interpreter::Roots const roots(in);
    in.root(this_value);
    std::optional<Value> const function = require_function(in, this_value, argument(arguments, 0));
    if (!function)
        return std::nullopt;
    in.root(*function);
    std::optional<IteratorRecord> record = iterator_direct(in, this_value);
    if (!record)
        return std::nullopt;
    root_record(in, *record);
    Value const at_end = search == Search::Some ? Value::boolean(false) : search == Search::Every ? Value::boolean(true) : Value::undefined();
    return run_to_end(in, *record, at_end, [&](Value const& value, double counter, Value& result) {
        Value const given[2] = { value, Value::number(counter) };
        std::optional<Value> const answer = in.call(*function, Value::undefined(), given);
        if (!answer)
            return Visited::Threw;
        if (search == Search::ForEach)
            return Visited::GoOn;
        bool const truth = Interpreter::to_boolean(*answer);
        if (truth == (search == Search::Every))
            return Visited::GoOn;
        result = search == Search::Find ? value : Value::boolean(search == Search::Some);
        return Visited::Stop;
    });
}

std::optional<Value> reduce(Interpreter& in, Value const& this_value, Args arguments)
{
    if (!require_iterator(in, this_value, "reduce"))
        return std::nullopt;
    Interpreter::Roots const roots(in);
    in.root(this_value);
    std::optional<Value> const function = require_function(in, this_value, argument(arguments, 0));
    if (!function)
        return std::nullopt;
    in.root(*function);
    std::optional<IteratorRecord> record = iterator_direct(in, this_value);
    if (!record)
        return std::nullopt;
    root_record(in, *record);
    // Kept on an array of one, which the heap sees through every step.
    ArrayObject* const kept = in.new_array();
    in.root(Value::object(kept));
    double counter = 0;
    Value first = argument(arguments, 1);
    if (arguments.size() < 2) {
        std::optional<bool> const stepped = in.iterator_step(*record, first);
        if (!stepped)
            return std::nullopt;
        if (!*stepped)
            return in.throw_type_error("Reduce of a done iterator with no initial value");
        counter = 1;
    }
    auto const keep = [&](Value const& value) { return in.create_data_property(*kept, PropertyKey::index(0), value).has_value(); };
    if (!keep(first))
        return std::nullopt;
    while (true) {
        Interpreter::Roots const step_roots(in);
        Value value;
        std::optional<bool> const stepped = in.iterator_step(*record, value);
        if (!stepped)
            return std::nullopt;
        std::optional<Value> const so_far = in.get(*kept, PropertyKey::index(0));
        if (!so_far)
            return std::nullopt;
        if (!*stepped)
            return *so_far;
        in.root(value);
        Value const given[3] = { *so_far, value, Value::number(counter) };
        std::optional<Value> const result = in.call(*function, Value::undefined(), given);
        if (!result) {
            in.iterator_close(*record, true);
            return std::nullopt;
        }
        if (!keep(*result))
            return std::nullopt;
        counter += 1;
    }
}

std::optional<Value> to_array(Interpreter& in, Value const& this_value, Args)
{
    if (!require_iterator(in, this_value, "toArray"))
        return std::nullopt;
    Interpreter::Roots const roots(in);
    in.root(this_value);
    std::optional<IteratorRecord> record = iterator_direct(in, this_value);
    if (!record)
        return std::nullopt;
    root_record(in, *record);
    ArrayObject* const array = in.new_array();
    in.root(Value::object(array));
    return run_to_end(in, *record, Value::object(array), [&](Value const& value, double counter, Value&) {
        return in.create_data_property(*array, PropertyKey::index(static_cast<std::uint32_t>(counter)), value) ? Visited::GoOn : Visited::Threw;
    });
}

std::optional<Value> iterator_from(Interpreter& in, Value const&, Args arguments)
{
    Interpreter::Roots const roots(in);
    std::optional<IteratorRecord> const record = iterator_flattenable(in, argument(arguments, 0), true);
    if (!record)
        return std::nullopt;
    root_record(in, *record);
    std::optional<bool> const ours = in.ordinary_has_instance(Value::object(in.intrinsics().iterator_constructor), record->iterator);
    if (!ours)
        return std::nullopt;
    if (*ours)
        return record->iterator;
    return Value::object(in.heap().allocate<WrappedIteratorObject>(in.intrinsics().wrapped_iterator_prototype, *record));
}

std::optional<WrappedIteratorObject*> this_wrapped(Interpreter& in, Value const& this_value)
{
    if (this_value.is_object() && this_value.as_object()->class_id() == Object::Class::WrappedIterator)
        return static_cast<WrappedIteratorObject*>(this_value.as_object());
    return in.throw_type_error("Wrapped iterator method called on incompatible receiver " + in.describe(this_value));
}

// A pair on %Iterator.prototype% that reads as a plain value and can be
// given to an object that inherits it, but not changed on the prototype
// (§27.1.4.1 and .14: SetterThatIgnoresPrototypeProperties).
void define_weird_accessor(Interpreter& in, Object& prototype, PropertyKey key, std::string_view name, NativeFunction::Callback getter)
{
    NativeFunction* const get = in.new_native("get " + std::string(name), 0, std::move(getter));
    NativeFunction* const set = in.new_native("set " + std::string(name), 1, [key](Interpreter& interp, Value const& this_value, Args arguments) -> std::optional<Value> {
        if (!this_value.is_object())
            return interp.throw_type_error("Iterator.prototype setter called on non-object");
        Object& target = *this_value.as_object();
        if (&target == interp.intrinsics().iterator_prototype)
            return interp.throw_type_error("Cannot assign to this property of Iterator.prototype");
        std::optional<std::optional<PropertyDescriptor>> const own = interp.get_own_property(target, key);
        if (!own)
            return std::nullopt;
        Value const value = argument(arguments, 0);
        if (*own ? !interp.set(target, key, value, true).has_value() : !interp.create_data_property(target, key, value).has_value())
            return std::nullopt;
        return Value::undefined();
    });
    prototype.put_accessor(key, get, set, Configurable);
}

} // namespace

void install_iterator_helpers(Interpreter& in)
{
    Intrinsics& i = in.intrinsics();
    WellKnownAtoms const& atoms = in.atoms();
    Heap::NoCollect const guard(in.heap());
    Object& prototype = *i.iterator_prototype;

    NativeFunction* constructor = in.new_native(
        "Iterator", 0,
        [](Interpreter& interp, Value const&, Args) -> std::optional<Value> { return interp.throw_type_error("Constructor Iterator requires 'new'"); },
        [](Interpreter& interp, Args, Object* new_target) -> std::optional<Value> {
            if (new_target == nullptr || new_target == interp.intrinsics().iterator_constructor)
                return interp.throw_type_error("Abstract class Iterator not directly constructable");
            std::optional<Object*> const made_from = interp.get_prototype_from_constructor(new_target, &Intrinsics::iterator_prototype);
            if (!made_from)
                return std::nullopt;
            return Value::object(interp.new_object(*made_from));
        });
    i.iterator_constructor = constructor;
    constructor->put(PropertyKey::atom(atoms.prototype), Value::object(&prototype), frozen_attributes);
    in.global()->put(in.key("Iterator"), Value::object(constructor), builtin_attributes);
    define_method(in, *constructor, "from", 1, iterator_from);

    using Kind = IteratorHelperObject::Kind;
    define_method(in, prototype, "map", 1, with_function<Kind::Map>);
    define_method(in, prototype, "filter", 1, with_function<Kind::Filter>);
    define_method(in, prototype, "flatMap", 1, with_function<Kind::FlatMap>);
    define_method(in, prototype, "take", 1, with_limit<Kind::Take>);
    define_method(in, prototype, "drop", 1, with_limit<Kind::Drop>);
    define_method(in, prototype, "reduce", 1, reduce);
    define_method(in, prototype, "toArray", 0, to_array);
    define_method(in, prototype, "forEach", 1, searching<Search::ForEach>);
    define_method(in, prototype, "some", 1, searching<Search::Some>);
    define_method(in, prototype, "every", 1, searching<Search::Every>);
    define_method(in, prototype, "find", 1, searching<Search::Find>);
    define_weird_accessor(in, prototype, PropertyKey::atom(atoms.constructor), "constructor",
        [](Interpreter& interp, Value const&, Args) -> std::optional<Value> { return Value::object(interp.intrinsics().iterator_constructor); });
    define_weird_accessor(in, prototype, PropertyKey::symbol(atoms.symbol_to_string_tag), "[Symbol.toStringTag]",
        [](Interpreter& interp, Value const&, Args) -> std::optional<Value> { return Value::string(interp.atom("Iterator")); });

    i.iterator_helper_prototype = in.new_object(&prototype);
    define_method(in, *i.iterator_helper_prototype, "next", 0, helper_next);
    define_method(in, *i.iterator_helper_prototype, "return", 0, helper_return);
    i.iterator_helper_prototype->put(PropertyKey::symbol(atoms.symbol_to_string_tag), Value::string(in.atom("Iterator Helper")), Configurable);

    i.wrapped_iterator_prototype = in.new_object(&prototype);
    define_method(in, *i.wrapped_iterator_prototype, "next", 0, [](Interpreter& interp, Value const& this_value, Args) -> std::optional<Value> {
        std::optional<WrappedIteratorObject*> const self = this_wrapped(interp, this_value);
        if (!self)
            return std::nullopt;
        return interp.call((*self)->source.next_method, (*self)->source.iterator, {});
    });
    define_method(in, *i.wrapped_iterator_prototype, "return", 0, [](Interpreter& interp, Value const& this_value, Args) -> std::optional<Value> {
        std::optional<WrappedIteratorObject*> const self = this_wrapped(interp, this_value);
        if (!self)
            return std::nullopt;
        Interpreter::Roots const roots(interp);
        interp.root(this_value);
        Value const iterator = (*self)->source.iterator;
        std::optional<Value> const method = interp.get_method(iterator, interp.key("return"));
        if (!method)
            return std::nullopt;
        if (method->is_undefined())
            return Value::object(interp.create_iter_result(Value::undefined(), true));
        interp.root(*method);
        return interp.call(*method, iterator, {});
    });
}

}
