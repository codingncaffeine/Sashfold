#include "js/Vm.h"

// The run loop over a Frame, and the drivers that start and resume the
// bodies that need one: a generator's, resumed by next/return/throw; an
// async function's, resumed by the reaction jobs of the promise it
// awaits. Every instruction calls the evaluator's mechanisms
// (Interpreter::Impl): the machine is the one tier, since the tree-walking
// interpreter it grew beside was proved to agree with it and deleted.
//
// Rooting: an instruction's inputs stay on the frame's operand stack —
// traced through the frame stack — until the operation has finished; only then
// are they popped and the result pushed. A value that must be held in a
// local across an allocation is rooted explicitly.

#include "js/Compiler.h"
#include "js/Evaluator.h"
#include "js/Parser.h"
#include "js/Runtime.h"
#include "js/Strings.h"
#include "platform/Memory.h"

#if !defined(_WIN32)
#include <unistd.h>
#endif
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace sashfold::js {

using Args = std::span<Value const>;

void ClassBuilder::trace(Tracer& tracer)
{
    tracer.visit(class_env);
    tracer.visit(outer_private);
    tracer.visit(private_env);
    if (has_name_key)
        tracer.visit(name_key);
    tracer.visit(proto);
    tracer.visit(constructor);
    for (StaticElement const& item : statics)
        tracer.visit(item.key);
}

namespace {

void trace_references(Tracer& tracer, std::vector<Reference> const& refs)
{
    for (Reference const& reference : refs) {
        tracer.visit(reference.environment);
        tracer.visit(reference.name);
        tracer.visit(reference.base);
        tracer.visit(reference.key);
        tracer.visit(reference.key_value);
        tracer.visit(reference.this_value);
    }
}

}

void FrameState::trace_state(Tracer& tracer) const
{
    tracer.visit(field_key);
    tracer.visit(variable);
    tracer.visit(function);
    tracer.visit(private_environment);
    tracer.visit(this_value);
    tracer.visit(new_target);
    tracer.visit(function_env);
    tracer.visit(result);
    tracer.visit(resume_value);
}

void Frame::trace(Tracer& tracer) const
{
    trace_state(tracer);
    for (std::size_t i = 0; i < registers.size(); ++i)
        tracer.visit(registers[i]);
    // The operand stack to its depth, which the frame keeps current: the
    // slots above it are not read before they are pushed to again.
    for (std::size_t i = 0; i < stack.size(); ++i)
        tracer.visit(stack[i]);
    for (std::size_t i = 0; i < envs.size(); ++i)
        tracer.visit(envs[i]);
    trace_references(tracer, refs);
    for (ClassBuilder* builder : builders)
        tracer.visit(builder);
}

void SavedFrame::trace(Tracer& tracer)
{
    state.trace_state(tracer);
    for (Value const& value : registers)
        tracer.visit(value);
    for (Value const& value : stack)
        tracer.visit(value);
    for (Environment* env : envs)
        tracer.visit(env);
    trace_references(tracer, refs);
    for (ClassBuilder* builder : builders)
        tracer.visit(builder);
}

void OperandStack::overflow()
{
    // The compiler counts every frame's deepest operand stack, and a frame
    // is pushed only when that much room is free: a push past the end of
    // the whole value stack is the compiler's miscount, not the page's.
    std::fprintf(stderr, "internal: the machine's value stack overflowed its end\n");
    std::abort();
}

namespace {

// A key that went through ToPropertyKey and back onto the stack: a symbol,
// or a string whose canonical form Heap::key tells apart from an index.
PropertyKey key_from_value(Heap& heap, Value const& value)
{
    if (value.is_symbol())
        return PropertyKey::symbol(value.as_symbol());
    return heap.key(value.as_string());
}

Value key_to_value(Heap& heap, PropertyKey const& key)
{
    if (key.is_symbol())
        return Value::symbol(key.as_symbol());
    return Value::string(heap.key_to_string(key));
}

// The elements of an argument array built by the compiler for a spread
// call: dense, no holes.
std::vector<Value> array_arguments(Value const& array_value)
{
    auto* array = static_cast<ArrayObject*>(array_value.as_object());
    std::vector<Value> arguments;
    arguments.reserve(array->length());
    for (std::uint32_t i = 0; i < array->length(); ++i) {
        Value const element = array->element(i);
        arguments.push_back(element.is_empty() ? Value::undefined() : element);
    }
    return arguments;
}

} // namespace

// ---- compiling and framing ------------------------------------------------

CodeBlock const* Interpreter::Impl::compiled_body(FunctionNode const& node)
{
    if (auto const found = code_blocks.find(&node); found != code_blocks.end())
        return found->second.get();
    if (node.lazy) {
        // A body the parse let go of (lazy parsing), parsed now in place:
        // the node is the function's identity, which closures hold.
        auto const parse_started = std::chrono::steady_clock::now();
        ParseError parse_error;
        bool const parsed = Parser::parse_lazy_function(heap(), const_cast<FunctionNode&>(node), &parse_error);
        self.note_parsed_late(parse_started);
        if (!parsed) {
            self.throw_syntax_error(parse_error.message);
            return nullptr;
        }
    }
    std::string error;
    auto const compile_started = std::chrono::steady_clock::now();
    std::unique_ptr<CodeBlock> code = compile_function_body(node, heap(), &error);
    self.note_compiled(compile_started);
    if (!code) {
        self.throw_syntax_error(error);
        return nullptr;
    }
    CodeBlock const* raw = code.get();
    node.compiled_code = raw;
    code_blocks.emplace(&node, std::move(code));
    return raw;
}

// A plain body on the machine: compiled at its first call, run on a frame
// over the call's environments until it returns or throws. It cannot
// yield or await — the compiler refuses those outside a generator or an
// async body — so the run ends Completed with the return value in the
// frame's result, or Threw with the exception pending.
std::optional<Value> Interpreter::Impl::run_compiled_body(ScriptFunction& function, Context const& cx, PropertyKey const* field_key)
{
    return run_compiled_node(function.node(), cx, field_key);
}

// A parameter list that is not simple — a default, a pattern, a rest —
// bound on the machine (IteratorBindingInitialization of the formals,
// §10.2.11 step 24–26): the block reads the call's arguments by index and
// initializes each parameter in the environment the prologue made for
// them, with the defaults evaluated there in order.
CodeBlock const* Interpreter::Impl::compiled_parameters(FunctionNode const& node)
{
    if (auto const found = parameter_blocks.find(&node); found != parameter_blocks.end())
        return found->second.get();
    std::string error;
    std::unique_ptr<CodeBlock> code = compile_parameter_list(node, heap(), &error);
    if (!code) {
        self.throw_syntax_error(error);
        return nullptr;
    }
    CodeBlock const* raw = code.get();
    parameter_blocks.emplace(&node, std::move(code));
    return raw;
}

// ---- the inline caches (js/Feedback.h) -------------------------------------

FeedbackVector* Interpreter::Impl::make_feedback(CodeBlock const& code)
{
    if ((code.property_sites | code.call_sites | code.operand_sites | code.element_sites) != 0) {
        code.feedback = std::make_unique<FeedbackVector>(code.property_sites, code.call_sites, code.operand_sites, code.element_sites);
        feedback_vectors.push_back(code.feedback.get());
    }
    return code.feedback.get();
}

void Interpreter::Impl::clear_dead_feedback()
{
    Heap const& h = heap();
    for (FeedbackVector* vector : feedback_vectors)
        vector->clear_dead(h);
    if (stub_cache)
        stub_cache->clear();
    // The two small caches below hold their cells no more strongly.
    define_cache.fill(DefineEntry {});
    number_texts.fill(NumberText {});
}

// A literal's property made by the transition its object's shape took the
// last time it was given the name: the shape and the slot written, with no
// lookup. CreateDataProperty on an ordinary extensible object that lacks
// the key asks nothing of its prototype chain, so an entry is good for as
// long as its shapes live.
bool Interpreter::Impl::define_named_hit(Object& object, JsString* name, Value const& value)
{
    DefineEntry const& entry = define_cache[define_spot(object.shape(), name)];
    if (entry.before != object.shape() || entry.name != name)
        return false;
    ++ic_hits;
    object.cache_add(entry.after, entry.slot, value);
    return true;
}

void Interpreter::Impl::note_define(Object const& object, Shape* before, JsString* name, PropertyKey const& key)
{
    Shape* const after = object.shape();
    if (object.class_id() != Object::Class::Object || before == nullptr || before == after || before->is_dictionary() || after->is_dictionary()
        || !before->is_extensible() || before->pending() != 0 || before->is_uncacheable() || before->is_indexed() || !key.is_atom()
        || after->parent() != before || after->count() != before->count() + 1)
        return;
    ShapeEntry const& added = after->at(before->count());
    if (!(added.key == key) || added.accessor || added.attributes != default_attributes || added.slot != before->count())
        return;
    define_cache[define_spot(before, name)] = DefineEntry { before, name, after, added.slot };
}

// A number as a string, the small non-negative integers' kept from one
// asking to the next (a key made from two coordinates asks for the same
// few again and again).
JsString* Interpreter::Impl::number_text(Value const& number)
{
    if (number.is_int32() && number.as_int32() > 0) {
        std::int32_t const value = number.as_int32();
        NumberText& kept = number_texts[static_cast<std::uint32_t>(value) % number_texts.size()];
        if (kept.text == nullptr || kept.value != value) {
            kept.text = *self.to_string(number);
            kept.value = value;
        }
        return kept.text;
    }
    return *self.to_string(number);
}

void Interpreter::Impl::note_miss(PropertySite const& site, PropertyEntry const* found, std::string_view label, char const* where, bool recorded)
{
    CacheCensus& census = *cache_census;
    if (&site == &keyed_site) {
        ++(recorded ? census.keyed_recorded : census.keyed_unrecorded);
    } else {
        if (found != nullptr)
            ++census.stale;
        else if (site.state == PropertySite::Megamorphic)
            ++census.megamorphic;
        else if (site.state == PropertySite::Empty)
            ++census.first;
        else
            ++census.other_shape;
        if (!recorded)
            ++census.unrecorded;
    }
    ++census.by_name[std::string(where) + (recorded ? " " : " unrecorded ") + std::string(label)];
}

namespace {

// A named access's census line: its name (a destructuring's may be an index).
std::string key_text(PropertyKey const& key)
{
    if (key.is_index())
        return std::to_string(key.as_index());
    return key.is_atom() ? key.as_atom()->to_utf8() : std::string("(symbol)");
}

// What a keyed access's census line names: the kind of key and of the
// receiver, never the key itself (a table's keys are many and each is rare).
std::string keyed_label(Object const& receiver, PropertyKey const& key)
{
    std::string label = key.is_index() ? "index on " : key.is_symbol() ? "symbol on " : "name on ";
    Shape const& shape = *receiver.shape();
    if (receiver.class_id() == Object::Class::Array)
        label += "an array";
    else if (receiver.class_id() == Object::Class::TypedArray)
        label += "a typed array";
    else if (receiver.is_callable())
        label += "a function";
    else if (shape.is_indexed())
        label += "an exotic object";
    else
        label += "an object";
    if (shape.is_dictionary()) {
        std::uint32_t const count = shape.count();
        label += count <= 8 ? " (a dictionary, up to 8 properties)" : count <= 64 ? " (a dictionary, up to 64 properties)"
            : count <= 1024                                         ? " (a dictionary, up to 1024 properties)"
                                                                    : " (a dictionary, over 1024 properties)";
    }
    return label;
}

// The answer a site has for this shape, if it has one.
PropertyEntry const* entry_for(PropertySite const& site, Shape const* shape, StubCache* stubs, StubKey key, bool store)
{
    switch (site.state) {
    case PropertySite::Monomorphic:
        return site.first.shape == shape ? &site.first : nullptr;
    case PropertySite::Polymorphic:
        for (std::uint8_t i = 0; i < site.count; ++i) {
            if (site.more[i].shape == shape)
                return &site.more[i];
        }
        return nullptr;
    case PropertySite::Megamorphic:
        return stubs != nullptr ? stubs->find(shape, key, store) : nullptr;
    default:
        return nullptr;
    }
}

// Whether an answer over the receiver's own property still holds: a shared
// shape's always; a dictionary's while the place the answer found the
// property at still holds its key, its slot and its kind (and, for a
// write, its being writable) — whatever else the dictionary did.
bool own_holds(PropertyEntry const& entry, Shape const& shape, PropertyKey const& key, bool accessor, bool for_write = false)
{
    if (!shape.is_dictionary())
        return true;
    ShapeTable const& table = *shape.table();
    if (entry.version >= table.size())
        return false;
    ShapeEntry const& there = table[entry.version];
    return there.key == key && there.slot == entry.slot && there.accessor == accessor && (!for_write || (there.attributes & Writable) != 0);
}

// Whether an answer from up the chain still holds: the prototype epoch
// stands, and a dictionary receiver has not come by the key itself (what
// it inherits does not change without the epoch moving).
bool chain_holds(PropertyEntry const& entry, Shape const& shape, Heap const& heap, PropertyKey const& key)
{
    return entry.stamp == heap.prototype_epoch() && (!shape.is_dictionary() || shape.position_of(key) == ShapeTable::npos);
}

// An answer that rests on a chain: its key goes into the heap's filter.
bool rests_on_chain(CacheKind kind)
{
    return kind == CacheKind::ProtoData || kind == CacheKind::ProtoAccessor || kind == CacheKind::Absent || kind == CacheKind::StoreAdd;
}

// An accessor's pair, as a slot holds it once made.
AccessorPair const* pair_in(Value const& held)
{
    return held.is_lazy_mark() ? nullptr : static_cast<AccessorPair const*>(held.as_cell());
}

// A call site's target: the one it has called, or that it has called many.
void note_call(CallSite& site, Value const& callee)
{
    if (site.many)
        return;
    Object* const target = callee.is_object() ? callee.as_object() : nullptr;
    // (The site's own copy of its target, called in the target's place.)
    if (target != nullptr && target == site.clone)
        return;
    if (site.target == nullptr) {
        site.target = target;
    } else if (site.target != target) {
        // Another closure of the same function is the same callee: what
        // is built in is the body, and the check made of it is the body's
        // (a callback written where it is passed is a new closure each
        // time). The newer one is kept: the older is likely dead.
        auto const body = [](Object* object) -> CodeBlock const* {
            if (object == nullptr || object->class_id() != Object::Class::Function || !static_cast<Function*>(object)->is_script())
                return nullptr;
            return static_cast<ScriptFunction*>(object)->compiled();
        };
        if (CodeBlock const* const had = body(site.target); had != nullptr && had == body(target)) {
            site.target = target;
            site.rebound = true;
        } else {
            site.many = true;
        }
    }
}

// An element site's base and key, past the dense read the loop answers.
void note_element(ElementSite& site, Value const& base, Value const& key)
{
    if (base.is_object() && key.is_number()) {
        Object const& object = *base.as_object();
        if (object.class_id() == Object::Class::Array && key.is_int32()) {
            site.kinds |= ElementDense;
            return;
        }
        if (object.class_id() == Object::Class::TypedArray) {
            auto const type = static_cast<std::uint8_t>(static_cast<TypedArrayObject const&>(object).element_type());
            site.kinds |= ElementTyped;
            site.typed = site.typed == 0xff || site.typed == type ? type : 0xfe;
            return;
        }
    }
    site.kinds |= ElementGeneric;
}

}

// The object a named read or write of `object` is answered from: the
// object itself, the window a same-origin window proxy stands for, or none
// (any other proxy, whose handler answers).
Object* Interpreter::Impl::named_access_target(Object& object)
{
    if (!object.is_proxy())
        return &object;
    return static_cast<ProxyObject&>(object).forwards_named_access(self);
}

// What an answer that calls nothing gives — an own or inherited data
// property, a name the chain lacks, an array's length, an inherited getter
// by its common case (Function::quick) — while it holds;
// empty when it is another kind or no longer holds.
Value Interpreter::Impl::data_hit(PropertyEntry const& entry, Object const& object, Shape const& shape, PropertyKey const& key)
{
    switch (entry.kind) {
    case CacheKind::OwnData:
        if (own_holds(entry, shape, key, false)) {
            if (Value const& value = object.slot_value(entry.slot); !value.is_lazy_mark()) {
                ++ic_hits;
                return value;
            }
        }
        break;
    case CacheKind::ProtoData:
        if (chain_holds(entry, shape, heap(), key)) {
            if (Value const& value = static_cast<Object*>(entry.other)->slot_value(entry.slot); !value.is_lazy_mark()) {
                ++ic_hits;
                return value;
            }
        }
        break;
    case CacheKind::Absent:
        if (chain_holds(entry, shape, heap(), key)) {
            ++ic_hits;
            return Value::undefined();
        }
        break;
    case CacheKind::ProtoAccessor:
        // A getter whose common case is a plain function (a typed array's
        // `length`): that, with nothing called.
        if (chain_holds(entry, shape, heap(), key)) {
            AccessorPair const* const pair = pair_in(static_cast<Object*>(entry.other)->slot_value(entry.slot));
            if (pair == nullptr || pair->getter == nullptr || pair->getter->class_id() != Object::Class::Function)
                break;
            auto const& getter = *static_cast<Function const*>(pair->getter);
            Value const receiver = Value::object(const_cast<Object*>(&object));
            if (Value value; getter.quick_takes(0) && getter.quick()(&receiver, &value, 0)) {
                ++ic_hits;
                return value;
            }
        }
        break;
    case CacheKind::ArrayLength:
        if (object.class_id() == Object::Class::Array) {
            ++ic_hits;
            return Value::number(static_cast<double>(static_cast<ArrayObject const&>(object).length()));
        }
        break;
    default:
        break;
    }
    return Value::empty();
}

// A named read of an object through its site's answer, when the answer
// calls nothing (data_hit), else empty: get_named's hit without the
// accessors and the miss path, which the machine code calls with nothing
// written back to the frame, since it neither throws nor allocates.
Value Interpreter::Impl::named_hit(PropertySite& site, Value const& base, JsString* name)
{
    if (base.is_string()) {
        site.on_string = true;
        if (name == self.atoms().length)
            return Value::number(static_cast<double>(base.as_string()->length()));
        PropertyKey const key = heap().key(name);
        Object const& prototype = *self.intrinsics().string_prototype;
        PropertyEntry const* const entry = key.is_index() ? nullptr : entry_for(keyed_site, prototype.shape(), stub_cache.get(), stub_key(key), false);
        return entry == nullptr ? Value::empty() : data_hit(*entry, prototype, *prototype.shape(), key);
    }
    Object* const target = base.is_object() ? named_access_target(*base.as_object()) : nullptr;
    if (target == nullptr)
        return Value::empty();
    Shape const* const shape = target->shape();
    PropertyEntry const* const entry = entry_for(site, shape, stub_cache.get(), stub_key(name), false);
    if (entry == nullptr)
        return Value::empty();
    return data_hit(*entry, *target, *shape, heap().key(name));
}

std::optional<Value> Interpreter::Impl::get_named(PropertySite* site, Value const& base, JsString* name)
{
    Heap& h = heap();
    if (site != nullptr && base.is_string()) {
        // A string's length, or a method of its prototype: found as an
        // object's is, in the cache for sites of many shapes.
        site->on_string = true;
        if (name == self.atoms().length)
            return Value::number(static_cast<double>(base.as_string()->length()));
        PropertyKey const key = h.key(name);
        return key.is_index() ? self.get(base, key) : get_cached(keyed_site, base, *self.intrinsics().string_prototype, key);
    }
    Object* const target = site != nullptr && base.is_object() ? named_access_target(*base.as_object()) : nullptr;
    if (target == nullptr)
        return self.get(base, h.key(name));
    return get_cached(*site, base, *target, h.key(name));
}

void Interpreter::Impl::note_keyed_generic(Object const* target, PropertyKey const& key, char const* where)
{
    ++cache_census->keyed_generic;
    ++cache_census->by_name[where + (target != nullptr ? keyed_label(*target, key) : std::string("a primitive or a proxy"))];
}

// A read of base[key], the key made: an object's through the stub cache,
// by its shape and the key, as a megamorphic named site's is; an index of
// an array, a typed array or another object whose indices are not its
// storage's, and every other base, the generic way.
std::optional<Value> Interpreter::Impl::get_keyed(Value const& base, PropertyKey const& key)
{
    Object* const target = base.is_object() ? named_access_target(*base.as_object()) : nullptr;
    if (target == nullptr || (key.is_index() && target->shape()->is_indexed())) {
        if (cache_census) [[unlikely]]
            note_keyed_generic(target, key, "keyed get generic ");
        return self.get(base, key);
    }
    ++keyed_lookups;
    return get_cached(keyed_site, base, *target, key);
}

// A getter or setter found through a site: a call like any other, by the
// short way a built-in has to its callback. Both are rooted here, since the
// accessor may replace itself and what it is read from as it runs.
std::optional<Value> Interpreter::Impl::call_accessor(Object& accessor, Value const& receiver, std::span<Value const> arguments)
{
    Interpreter::Roots const roots(self);
    self.root(Value::object(&accessor));
    self.root(receiver);
    for (Value const& argument : arguments)
        self.root(argument);
    return self.call_rooted(Value::object(&accessor), receiver, arguments);
}

std::optional<Value> Interpreter::Impl::get_cached(PropertySite& site_ref, Value const& base, Object& object, PropertyKey const& key)
{
    Heap& h = heap();
    PropertySite* const site = &site_ref;
    bool const keyed = site == &keyed_site;
    Shape const* const shape = object.shape();
    PropertyEntry const* const entry = entry_for(*site, shape, stub_cache.get(), stub_key(key), false);
    if (entry != nullptr) {
        if (Value const value = data_hit(*entry, object, *shape, key); !value.is_empty())
            return value;
        switch (entry->kind) {
        case CacheKind::OwnAccessor:
            if (own_holds(*entry, *shape, key, true)) {
                if (AccessorPair const* const pair = pair_in(object.slot_value(entry->slot))) {
                    ++ic_hits;
                    if (pair->getter == nullptr)
                        return Value::undefined();
                    return call_accessor(*pair->getter, base, {});
                }
            }
            break;
        case CacheKind::ProtoAccessor:
            if (chain_holds(*entry, *shape, h, key)) {
                if (AccessorPair const* const pair = pair_in(static_cast<Object*>(entry->other)->slot_value(entry->slot))) {
                    ++ic_hits;
                    if (pair->getter == nullptr)
                        return Value::undefined();
                    return call_accessor(*pair->getter, base, {});
                }
            }
            break;
        default:
            break;
        }
    }
    ++(keyed ? keyed_misses : ic_misses);
    PropertyEntry const answer = answer_for_load(object, key, h.prototype_epoch());
    if (rests_on_chain(answer.kind))
        h.note_cached_key(key);
    if (cache_census) [[unlikely]]
        note_miss(*site, entry, keyed ? keyed_label(object, key) : key_text(key), keyed ? "keyed get" : "get", answer.kind != CacheKind::None);
    std::optional<Value> const value = self.get(base, key);
    if (answer.kind != CacheKind::None)
        record(*site, answer, stubs(), stub_key(key), false);
    return value;
}

bool Interpreter::Impl::put_named(PropertySite* site, Value const& base, JsString* name, Value const& value, bool strict)
{
    Heap& h = heap();
    Object* const target = named_access_target(*base.as_object());
    if (target == nullptr)
        return self.set(base, h.key(name), value, strict).has_value();
    return put_cached(*site, base, *target, h.key(name), value, strict);
}

// A write of base[key] = value for an object base, the key made: through
// the stub cache as get_keyed reads, with the same exceptions.
bool Interpreter::Impl::put_keyed(Value const& base, PropertyKey const& key, Value const& value, bool strict)
{
    Object* const target = named_access_target(*base.as_object());
    if (target == nullptr || (key.is_index() && target->shape()->is_indexed())) {
        if (cache_census) [[unlikely]]
            note_keyed_generic(target, key, "keyed put generic ");
        return self.set(base, key, value, strict).has_value();
    }
    ++keyed_lookups;
    return put_cached(keyed_site, base, *target, key, value, strict);
}

bool Interpreter::Impl::put_cached(PropertySite& site_ref, Value const& base, Object& object, PropertyKey const& key, Value const& value, bool strict)
{
    Heap& h = heap();
    PropertySite* const site = &site_ref;
    bool const keyed = site == &keyed_site;
    Object* const target = &object;
    Shape* const shape = object.shape();
    PropertyEntry const* const entry = entry_for(*site, shape, stub_cache.get(), stub_key(key), true);
    if (entry != nullptr) {
        switch (entry->kind) {
        case CacheKind::StoreAdd:
            if (entry->stamp == h.prototype_epoch()) {
                ++ic_hits;
                object.cache_add(static_cast<Shape*>(entry->other), entry->slot, value);
                return true;
            }
            break;
        case CacheKind::OwnData:
            if (own_holds(*entry, *shape, key, false, true) && !object.slot_value(entry->slot).is_lazy_mark()) {
                ++ic_hits;
                object.cache_store(entry->slot, value);
                return true;
            }
            break;
        case CacheKind::OwnAccessor:
        case CacheKind::ProtoAccessor: {
            bool const own = entry->kind == CacheKind::OwnAccessor;
            if (!(own ? own_holds(*entry, *shape, key, true) : chain_holds(*entry, *shape, h, key)))
                break;
            Object const& holder = own ? object : *static_cast<Object*>(entry->other);
            AccessorPair const* const pair = pair_in(holder.slot_value(entry->slot));
            // No setter: the slow path says what that is (a TypeError in
            // strict code).
            if (pair == nullptr || pair->setter == nullptr)
                break;
            ++ic_hits;
            Value const arguments[1] = { value };
            return call_accessor(*pair->setter, base, arguments).has_value();
        }
        default:
            break;
        }
    }
    ++(keyed ? keyed_misses : ic_misses);
    std::uint32_t const epoch = h.prototype_epoch();
    PropertyEntry answer = answer_for_store(object, key, epoch);
    std::optional<bool> const stored = self.set(base, key, value, strict);
    if (!stored)
        return false;
    if (answer.kind == CacheKind::None && target == base.as_object())
        answer = answer_for_add(object, shape, key, epoch);
    if (rests_on_chain(answer.kind))
        h.note_cached_key(key);
    if (cache_census) [[unlikely]]
        note_miss(*site, entry, keyed ? keyed_label(object, key) : key_text(key), keyed ? "keyed put" : "put", answer.kind != CacheKind::None);
    if (answer.kind != CacheKind::None)
        record(*site, answer, stubs(), stub_key(key), true);
    return true;
}

namespace {

// A global's answer over the global object's own property still holds
// while the realm's scripts have declared no let, const or class since
// (one could stand in front of it) and the property is still at its place.
bool global_holds(PropertyEntry const& entry, Shape const& shape, RealmRecord const& realm, PropertyKey const& key, bool accessor, bool for_write = false)
{
    return entry.stamp == realm.lexical_generation && own_holds(entry, shape, key, accessor, for_write);
}

}

// A global name's value as its site's answer gives it — a script's lexical
// binding, or the global object's own data property — or empty when the
// site has no such answer that still holds: get_global's hit, and the
// machine code's (js/jit), which calls it with nothing written back to the
// frame, since it neither throws nor allocates.
Value Interpreter::Impl::global_hit(PropertySite& site, JsString* name)
{
    RealmRecord& current = realm();
    Object& global = *current.intrinsics.global;
    Shape const* const shape = global.shape();
    PropertyEntry const* const entry = entry_for(site, shape, nullptr, stub_key(name), false);
    if (entry == nullptr)
        return Value::empty();
    if (entry->kind == CacheKind::GlobalLexical) {
        if (entry->other == current.global_lexical) {
            Environment::Binding const& binding = current.global_lexical->binding_at(entry->slot);
            if (binding.initialized && binding.import_module == nullptr) {
                ++ic_hits;
                return binding.value;
            }
        }
    } else if (entry->kind == CacheKind::GlobalData && global_holds(*entry, *shape, current, PropertyKey::atom(name), false)) {
        if (Value const& value = global.slot_value(entry->slot); !value.is_lazy_mark()) {
            ++ic_hits;
            return value;
        }
    }
    return Value::empty();
}

// A global name (Identifier::global): a script's lexical binding, or the
// global object's own property, through the site's cache; anything else —
// a property the global inherits, a name nothing binds — by the slow path.
std::optional<Value> Interpreter::Impl::get_global(PropertySite& site, JsString* name, Environment* environment, bool strict,
    bool typeof_name)
{
    if (Value const hit = global_hit(site, name); !hit.is_empty())
        return hit;
    RealmRecord& current = realm();
    Object& global = *current.intrinsics.global;
    Shape const* const shape = global.shape();
    PropertyKey const key = PropertyKey::atom(name);
    PropertyEntry const* const entry = entry_for(site, shape, nullptr, stub_key(name), false);
    if (entry != nullptr && entry->kind == CacheKind::GlobalAccessor && global_holds(*entry, *shape, current, key, true)) {
        if (AccessorPair const* const pair = pair_in(global.slot_value(entry->slot))) {
            ++ic_hits;
            if (pair->getter == nullptr)
                return Value::undefined();
            return self.call(Value::object(pair->getter), Value::object(&global), {});
        }
    }
    ++ic_misses;
    Reference reference = resolve(name, environment);
    if (typeof_name && reference.kind == Reference::Kind::Unresolvable)
        return Value::empty();
    // What the name was found as, before its value is read (a getter may
    // change what the global has).
    PropertyEntry answer;
    if (reference.kind == Reference::Kind::Binding && reference.environment == current.global_lexical) {
        std::size_t const place = current.global_lexical->place_of(name);
        if (place < current.global_lexical->binding_count())
            answer = { const_cast<Shape*>(shape), current.global_lexical, static_cast<std::uint32_t>(place), 0, 0, CacheKind::GlobalLexical };
    } else if (reference.kind == Reference::Kind::ObjectEnvironment && reference.environment->object() == &global) {
        std::uint32_t const place = shape->position_of(reference.key);
        if (place != ShapeTable::npos && !global.slot_value(shape->at(place).slot).is_lazy_mark())
            answer = { const_cast<Shape*>(shape), &global, shape->at(place).slot, current.lexical_generation, place,
                shape->at(place).accessor ? CacheKind::GlobalAccessor : CacheKind::GlobalData };
    }
    if (cache_census) [[unlikely]]
        note_miss(site, entry, name->to_utf8(), "global", answer.kind != CacheKind::None);
    std::optional<Value> const value = get_value(reference, strict);
    if (answer.kind != CacheKind::None && shape->is_dictionary())
        record(site, answer, stubs(), stub_key(name), false);
    return value;
}

// A global name's reference (RefName): from the site's cache when it knows
// the name — a script's lexical binding, or the global object's own
// writable data property, which the reference then reads and writes in its
// slot while the property is still at its place — else resolved by name.
Reference Interpreter::Impl::global_reference(PropertySite& site, JsString* name, Environment* environment)
{
    RealmRecord& current = realm();
    Object& global = *current.intrinsics.global;
    Shape const* const shape = global.shape();
    PropertyKey const key = PropertyKey::atom(name);
    if (PropertyEntry const* const entry = entry_for(site, shape, nullptr, stub_key(name), false)) {
        if (entry->kind == CacheKind::GlobalLexical && entry->other == current.global_lexical) {
            ++ic_hits;
            Reference reference;
            reference.name = name;
            reference.kind = Reference::Kind::Binding;
            reference.environment = current.global_lexical;
            return reference;
        }
        if (entry->kind == CacheKind::GlobalData && global_holds(*entry, *shape, current, key, false, true)) {
            ++ic_hits;
            Reference reference;
            reference.name = name;
            reference.kind = Reference::Kind::ObjectEnvironment;
            reference.environment = current.intrinsics.global_environment;
            reference.key = key;
            reference.slot = entry->slot;
            reference.cached_shape = shape;
            reference.cached_version = entry->version;
            return reference;
        }
    }
    ++ic_misses;
    Reference reference = resolve(name, environment);
    if (!shape->is_dictionary())
        return reference;
    if (reference.kind == Reference::Kind::Binding && reference.environment == current.global_lexical) {
        std::size_t const place = current.global_lexical->place_of(name);
        if (place < current.global_lexical->binding_count())
            record(site, { const_cast<Shape*>(shape), current.global_lexical, static_cast<std::uint32_t>(place), 0, 0, CacheKind::GlobalLexical }, stubs(), stub_key(name), false);
    } else if (reference.kind == Reference::Kind::ObjectEnvironment && reference.environment->object() == &global
        && reference.environment == current.intrinsics.global_environment) {
        std::uint32_t const place = shape->position_of(reference.key);
        if (place != ShapeTable::npos) {
            ShapeEntry const& own = shape->at(place);
            if (!own.accessor && (own.attributes & Writable) != 0 && !global.slot_value(own.slot).is_lazy_mark()) {
                record(site, { const_cast<Shape*>(shape), &global, own.slot, current.lexical_generation, place, CacheKind::GlobalData }, stubs(), stub_key(name), false);
                reference.slot = own.slot;
                reference.cached_shape = shape;
                reference.cached_version = place;
            }
        }
    }
    return reference;
}

// Whether a global reference's cached place still holds its property, a
// writable data one, as it did when the name was resolved.
bool Interpreter::Impl::cached_reference_holds(Reference const& reference) const
{
    Object const& global = *reference.environment->object();
    if (global.shape() != reference.cached_shape)
        return false;
    ShapeTable const& table = *reference.cached_shape->table();
    if (reference.cached_version >= table.size())
        return false;
    ShapeEntry const& there = table[reference.cached_version];
    return there.key == reference.key && there.slot == reference.slot && !there.accessor && (there.attributes & Writable) != 0;
}

bool Interpreter::Impl::run_parameter_block(FunctionNode const& node, Environment* env, std::span<Value const> arguments, Context const& cx)
{
    CodeBlock const* code = compiled_parameters(node);
    if (code == nullptr)
        return false;
    Roots const roots(self);
    Context binding_context = cx;
    binding_context.lexical = env;
    Frame* frame = push_frame(*code, binding_context);
    if (frame == nullptr)
        return false;
    frame->incoming = arguments;
    RunStatus const status = vm_run(*frame);
    pop_frame(*frame);
    return status == RunStatus::Completed;
}

// The same for a body that is no function's: a script's or an eval's
// statement list, compiled as a function body that tracks its completion
// value and returns it.
std::optional<Value> Interpreter::Impl::run_compiled_node(FunctionNode const& node, Context const& cx, PropertyKey const* field_key)
{
    CodeBlock const* code = compiled_body(node);
    if (code == nullptr)
        return std::nullopt;
    Roots const roots(self);
    Frame* frame = push_frame(*code, cx);
    if (frame == nullptr)
        return std::nullopt;
    if (field_key != nullptr)
        frame->field_key = key_to_value(heap(), *field_key);
    RunStatus const status = vm_run(*frame);
    Value const result = frame->result.is_empty() ? Value::undefined() : frame->result;
    // Rooted by the caller's scope before the frame that held it is emptied.
    self.root(result);
    pop_frame(*frame);
    if (status == RunStatus::Threw)
        return std::nullopt;
    if (status != RunStatus::Completed)
        return self.throw_syntax_error("a plain function body suspended");
    return result;
}

// [[Call]] and [[Construct]] of a function compiled with its bindings
// resolved: PrepareForOrdinaryCall and OrdinaryCallBindThis here (`this`
// and new.target onto the frame, a base constructor's fields defined
// first), FunctionDeclarationInstantiation as the body's own first
// instructions, then the body. The caller rooted the function, `this` and
// the arguments; the frame reads the arguments where they are until its
// prologue is done.
std::optional<Value> Interpreter::Impl::run_resolved_function(ScriptFunction& function, CodeBlock const& code, Value const& this_argument,
    std::span<Value const> arguments, Object* new_target, PropertyKey const* field_key, PromiseCapability const* async_capability,
    RealmRecord* caller_realm)
{
    FunctionNode const& node = function.node();
    Roots const roots(self);
    Value this_value = Value::undefined();
    if (!node.is_arrow) {
        if (node.is_derived_constructor) {
            // A derived constructor's `this` waits for super() (§10.2.1.1).
            this_value = Value::empty();
        } else {
            // OrdinaryCallBindThis: sloppy code sees its realm's global
            // `this` for a nullish `this` and a wrapper for a primitive one.
            this_value = this_argument;
            if (!node.is_strict) {
                if (this_value.is_nullish()) {
                    this_value = Value::object(self.global_this());
                } else if (!this_value.is_object()) {
                    std::optional<Object*> const boxed = self.to_object(this_value);
                    if (!boxed)
                        return std::nullopt;
                    this_value = Value::object(*boxed);
                    self.root(this_value);
                }
            }
        }
        // A base class constructor defines its fields on the fresh
        // instance before anything else runs (§10.2.2 step 6.b).
        if (node.is_class_constructor && !node.is_derived_constructor && new_target != nullptr && this_argument.is_object()) {
            if (!initialize_instance_elements(*this_argument.as_object(), function))
                return std::nullopt;
        }
    }

    Context const cx { function.scope(), function.scope(), node.program, &function, node.is_strict, function.private_environment() };
    // Every body starts on the stacks; one that suspends is copied out when
    // it does (start_generator and the rest take the frame from here).
    Frame* frame = push_frame(code, cx);
    if (frame == nullptr)
        return std::nullopt;
    frame->incoming = arguments;
    frame->this_value = this_value;
    frame->new_target = new_target;
    if (field_key != nullptr)
        frame->field_key = key_to_value(heap(), *field_key);
    // A generator's prologue runs now and its body at the first next()
    // (§15.5.2, §15.6.2 for the async kind); an async function's body runs
    // to its first await (§15.8.4).
    if (node.is_generator)
        return node.is_async ? start_async_generator(function, cx, frame) : start_generator(function, cx, frame);
    if (async_capability != nullptr)
        return start_async(node, cx, *async_capability, frame);

    RunStatus const status = vm_run(*frame);
    Value const result = frame->result.is_empty() ? Value::undefined() : frame->result;
    self.root(result);
    // The `this` super() bound, read before the frame is given back.
    Value bound_this = frame->this_value;
    if (frame->function_env != nullptr)
        bound_this = frame->function_env->this_initialized() ? frame->function_env->this_value() : Value::empty();
    self.root(bound_this);
    pop_frame(*frame);
    if (status == RunStatus::Threw)
        return std::nullopt;
    if (status != RunStatus::Completed)
        return self.throw_syntax_error("a plain function body suspended");
    // [[Construct]] of a derived class (§10.2.2 steps 9–12), back in the
    // caller's context: an object returned is the result, anything else but
    // undefined a TypeError, and undefined yields the `this` that super()
    // bound — each error made in the caller's realm.
    if (new_target != nullptr && node.is_derived_constructor) {
        if (result.is_object())
            return result;
        RealmScope const caller(self, caller_realm);
        if (!result.is_undefined())
            return self.throw_type_error("Derived constructors may only return object or undefined");
        if (bound_this.is_empty())
            return self.throw_reference_error("Must call super constructor in derived class before accessing 'this' or returning from derived constructor");
        return bound_this;
    }
    return result;
}

// The stacks' sizes: values for a recursion as deep as the call-depth limit
// allows at a few dozen values a frame, environments a few to a frame. The
// blocks come zeroed from the OS (all-zero bits are the empty value), so
// their pages cost nothing until a frame reaches them.
namespace {
constexpr std::size_t value_stack_slots = std::size_t { 1 } << 21; // 16 MB of address space
constexpr std::size_t env_stack_slots = std::size_t { 1 } << 20; // 8 MB
}

Interpreter::Impl::VmStacks::~VmStacks()
{
    for (Frame* frame : frames)
        delete frame;
    platform::release_zeroed(values, value_stack_slots * sizeof(Value));
    platform::release_zeroed(static_cast<void*>(envs), env_stack_slots * sizeof(Environment*));
}

Frame* Interpreter::Impl::push_frame(CodeBlock const& code, Context const& cx)
{
    Frame* const frame = try_push_frame(code, cx);
    if (frame == nullptr)
        self.throw_range_error("Maximum call stack size exceeded");
    return frame;
}

namespace {

// A frame's every field written once for a body about to run, its registers
// and operand area at `value_base` and its environments at `env_base`: the
// slot holds whatever its last call left, which nothing traced since it was
// popped. Written into both pushes, so that a call's stays one stretch of
// stores.
#if defined(__GNUC__)
[[gnu::always_inline]]
#endif
inline void begin_frame(Frame& frame, CodeBlock const& code, Environment* lexical, Environment* variable, Program const* program,
    ScriptFunction* function, bool strict, PrivateEnvironment* private_environment, Value* value_base, Environment** env_base,
    Value const* value_end, Environment* const* env_end, bool keep_registers = false)
{
    frame.code = &code;
    frame.pc = 0;
    frame.incoming = {};
    frame.field_key = Value();
    frame.variable = variable;
    frame.function = function;
    frame.program = program;
    frame.private_environment = private_environment;
    frame.strict = strict;
    frame.this_value = Value();
    frame.new_target = nullptr;
    frame.function_env = nullptr;
    frame.result = Value::empty();
    frame.resume_kind = ResumeKind::Normal;
    frame.resume_value = Value();
    frame.resume_pending = false;
    frame.result_is_iter_result = false;
    // The registers start undefined; the operand area is read only where it
    // has been pushed to, and traced to its depth. It is the area the
    // compiler counted, and one more for the value a resumed body is handed.
    frame.registers.reset(value_base, code.register_count);
    for (std::size_t i = 0; i < code.register_count && !keep_registers; ++i)
        value_base[i] = Value::undefined();
    frame.stack.reset(value_base + code.register_count, static_cast<std::uint32_t>(code.max_stack) + 1, value_end);
    frame.envs.reset(env_base, env_end);
    frame.envs.push_back(lexical);
    frame.refs.clear();
    frame.builders.clear();
    frame.inlined = false;
    frame.native_token = 0;
}

}

Frame* Interpreter::Impl::try_push_frame(CodeBlock const& code, Context const& cx)
{
    VmStacks& stacks = vm_stacks;
    if (stacks.values == nullptr) {
        stacks.values = static_cast<Value*>(platform::reserve_zeroed(value_stack_slots * sizeof(Value)));
        stacks.envs = static_cast<Environment**>(platform::reserve_zeroed(env_stack_slots * sizeof(Environment*)));
        if (stacks.values == nullptr || stacks.envs == nullptr) {
            std::fprintf(stderr, "internal: the machine's stacks could not be allocated\n");
            std::abort();
        }
        stacks.value_capacity = value_stack_slots;
        stacks.env_capacity = env_stack_slots;
        stacks.value_end = stacks.values + stacks.value_capacity;
        stacks.env_end = stacks.envs + stacks.env_capacity;
    }
    // Where the new frame begins: above the top frame's extent (its
    // registers and operand area, or more if it pushed past the area) and
    // its environments.
    Value* value_base = stacks.values;
    Environment** env_base = stacks.envs;
    if (stacks.depth > 0) {
        Frame& below = *stacks.frames[stacks.depth - 1];
        value_base = below.stack.data() + below.stack.extent();
        env_base = below.envs.data() + below.envs.size();
    }
    Value const* const value_end = stacks.values + stacks.value_capacity;
    Environment* const* const env_end = stacks.envs + stacks.env_capacity;
    // Its registers, its operand area and its first environment.
    std::size_t const slots = std::size_t { code.register_count } + std::size_t { code.max_stack } + 1;
    if (static_cast<std::size_t>(value_end - value_base) < slots || env_base >= env_end)
        return nullptr;
    if (stacks.depth == stacks.frames.size()) {
        Frame* const made = new Frame();
        if (!stacks.frames.empty()) {
            made->lower = stacks.frames.back();
            stacks.frames.back()->upper = made;
        }
        stacks.frames.push_back(made);
    }
    Frame& frame = *stacks.frames[stacks.depth];
    ++stacks.depth;
    begin_frame(frame, code, cx.lexical, cx.variable, cx.program, cx.function, cx.strict, cx.private_environment, value_base, env_base,
        value_end, env_end);
    return &frame;
}

void Interpreter::Impl::pop_frame(Frame& frame)
{
    VmStacks& stacks = vm_stacks;
    if (stacks.depth == 0 || stacks.frames[stacks.depth - 1] != &frame) {
        std::fprintf(stderr, "internal: a frame popped that is not the machine's top one\n");
        std::abort();
    }
    // The slot keeps what the call left: nothing traces a frame above the
    // depth, and the next push writes every field (and empties the vectors,
    // whose room it keeps).
    --stacks.depth;
}

SavedFrame* Interpreter::Impl::save_and_pop(Frame& frame, SavedFrame* into)
{
    SavedFrame* saved = into;
    if (saved == nullptr) {
        Heap::NoCollect const guard(heap());
        saved = heap().allocate<SavedFrame>();
    }
    std::size_t const before = saved->size_in_bytes();
    // The caller's arguments are not kept past the call (a suspended body
    // has run its prologue, which is all that reads them).
    saved->state = frame;
    saved->state.incoming = {};
    saved->registers.assign(frame.registers.data(), frame.registers.data() + frame.registers.size());
    saved->stack.assign(frame.stack.data(), frame.stack.data() + frame.stack.size());
    saved->envs.assign(frame.envs.data(), frame.envs.data() + frame.envs.size());
    saved->refs = frame.refs;
    saved->builders = frame.builders;
    pop_frame(frame);
    // What the copy grew by, told to the heap as every growing cell tells it.
    if (std::size_t const after = saved->size_in_bytes(); after > before)
        heap().grew(after - before);
    return saved;
}

Frame* Interpreter::Impl::restore_frame(SavedFrame& saved)
{
    CodeBlock const& code = *saved.state.code;
    Context const cx { saved.envs.empty() ? nullptr : saved.envs.front(), saved.state.variable, saved.state.program,
        saved.state.function, saved.state.strict, saved.state.private_environment };
    Frame* frame = push_frame(code, cx);
    if (frame == nullptr)
        return nullptr;
    static_cast<FrameState&>(*frame) = saved.state;
    for (std::size_t i = 0; i < saved.registers.size() && i < frame->registers.size(); ++i)
        frame->registers[i] = saved.registers[i];
    for (Value const& value : saved.stack)
        frame->stack.push_back(value);
    frame->envs.clear();
    for (Environment* env : saved.envs) {
        if (!frame->envs.has_room()) {
            pop_frame(*frame);
            self.throw_range_error("Maximum call stack size exceeded");
            return nullptr;
        }
        frame->envs.push_back(env);
    }
    frame->refs = saved.refs;
    frame->builders = saved.builders;
    return frame;
}

SavedFrame* Interpreter::Impl::fresh_saved_frame(CodeBlock const& code, Context const& cx)
{
    Heap::NoCollect const guard(heap());
    auto* saved = heap().allocate<SavedFrame>();
    saved->state.code = &code;
    saved->state.variable = cx.variable;
    saved->state.function = cx.function;
    saved->state.program = cx.program;
    saved->state.private_environment = cx.private_environment;
    saved->state.strict = cx.strict;
    saved->registers.assign(code.register_count, Value::undefined());
    saved->envs.push_back(cx.lexical);
    return saved;
}

Frame* Interpreter::Impl::enter_call(Value const& callee, Value const& this_argument, std::span<Value const> arguments, bool& threw)
{
    threw = false;
    if (!callee.is_object())
        return nullptr;
    Object* const object = callee.as_object();
    if (object->class_id() != Object::Class::Function || !static_cast<Function*>(object)->is_script())
        return nullptr;
    auto& function = *static_cast<ScriptFunction*>(object);
    FunctionNode const& node = function.node();
    // What the loop leaves to the generic path: a class constructor (its
    // TypeError), a generator or async body (their drivers), a body that
    // finds its names by name (a with, a direct eval), a default
    // constructor.
    if (node.is_class_constructor || node.is_generator || node.is_async || node.scope == nullptr || node.dynamic
        || node.is_default_constructor)
        return nullptr;
    // Interpreter::call's limits: the depth, and the interrupt's poll.
    if (self.m_call_depth >= self.m_call_depth_limit) {
        self.throw_range_error("Maximum call stack size exceeded");
        threw = true;
        return nullptr;
    }
    if (!tick()) {
        threw = true;
        return nullptr;
    }
    CodeBlock const* code = function.compiled();
    if (code == nullptr) {
        code = compiled_body(node);
        if (code == nullptr) {
            threw = true;
            return nullptr;
        }
        function.set_compiled(code);
    }
    // PrepareForOrdinaryCall (§10.2.1.1): the callee's realm is current, for
    // its script too, until the call ends.
    RealmRecord* const caller_realm = self.m_realm;
    RealmRecord* const caller_script_realm = self.m_script_realm;
    if (RealmRecord* const realm = function.realm())
        self.m_realm = realm;
    self.m_script_realm = self.m_realm;
    Context const cx { function.scope(), function.scope(), node.program, &function, node.is_strict, function.private_environment() };
    Frame* frame = push_frame(*code, cx);
    if (frame == nullptr) {
        self.m_realm = caller_realm;
        self.m_script_realm = caller_script_realm;
        threw = true;
        return nullptr;
    }
    frame->inlined = true;
    frame->caller_realm = caller_realm;
    frame->caller_script_realm = caller_script_realm;
    // The arguments stay where the caller left them, on its operand stack.
    frame->incoming = arguments;
    // OrdinaryCallBindThis (§10.2.1.2): sloppy code sees its realm's global
    // `this` for a nullish one and a wrapper for a primitive; an arrow has
    // none of its own.
    if (!node.is_arrow) {
        Value this_value = this_argument;
        if (!node.is_strict) {
            if (this_value.is_nullish()) {
                this_value = Value::object(self.global_this());
            } else if (!this_value.is_object()) {
                std::optional<Object*> const boxed = self.to_object(this_value);
                if (!boxed) {
                    pop_frame(*frame);
                    self.m_realm = caller_realm;
                    self.m_script_realm = caller_script_realm;
                    threw = true;
                    return nullptr;
                }
                this_value = Value::object(*boxed);
            }
        }
        frame->this_value = this_value;
    }
    ++self.m_call_depth;
    return frame;
}

void Interpreter::Impl::specialize_calls(CodeBlock const& code)
{
    // A method that calls a function for each element has one call site
    // for that function, which sees every callback any caller passes: no
    // one callee to build in. A copy of the method per call site (its own
    // code block, so its own sites and its own machine code) sees one
    // caller's callback there. Made when the caller is hot enough to be
    // optimized; the caller's optimized code calls the copy after checking
    // that the callee is still the method.
    FeedbackVector* const sites = feedback_for(code);
    if (sites == nullptr)
        return;
    for (Instruction const& ins : code.code) {
        if (ins.op != Opcode::Call || ins.site == no_site)
            continue;
        CallSite& site = sites->call(ins.site);
        if (site.many || site.target == nullptr || site.clone != nullptr || site.target->class_id() != Object::Class::Function
            || !static_cast<Function*>(site.target)->is_script())
            continue;
        auto& function = *static_cast<ScriptFunction*>(site.target);
        FunctionNode const& node = function.node();
        // (Only the method itself: a copy is never copied.)
        if (node.program == nullptr || !node.program->specialize_calls || node.compiled_code == nullptr || function.compiled() != node.compiled_code)
            continue;
        Heap::NoCollect const guard(heap());
        std::string error;
        std::unique_ptr<CodeBlock> block = compile_function_body(node, heap(), &error);
        if (!block)
            continue;
        // (Its first call compiles it: the method it stands in for is hot.)
        if (std::uint32_t const at = jit::threshold(); at > 1)
            block->hotness = at - 1;
        auto* const clone = heap().allocate<ScriptFunction>(function.prototype(), node, function.scope(), false);
        clone->set_realm(function.realm());
        clone->set_private_environment(function.private_environment());
        clone->set_home_object(function.home_object());
        clone->defer_own_properties(true);
        clone->set_compiled(block.get());
        cloned_blocks.push_back(std::move(block));
        optimized_cells.push_back(clone);
        site.clone = clone;
    }
}

void Interpreter::Impl::heat_caller(Frame const& frame)
{
    auto const has_copies = [](CodeBlock const* code) {
        return code != nullptr && code->function != nullptr && code->function->program != nullptr && code->function->program->specialize_calls;
    };
    if (!has_copies(frame.code) || frame.lower == nullptr || frame.lower->code == nullptr || has_copies(frame.lower->code))
        return;
    CodeBlock const& caller = *frame.lower->code;
    if (caller.jit_refused || caller.optimize_refused || caller.jit_optimized || jit::mode() != jit::Mode::Tiered)
        return;
    // A call of the caller's for every 64 steps: the look that comes when
    // nobody asked for one sooner is enough by itself.
    std::uint32_t const spent = self.m_should_stop ? static_cast<std::uint32_t>(self.m_interrupt_interval) : Interpreter::heap_look_steps;
    std::uint32_t const calls = std::max(spent / 64, 1u);
    if (!caller.jit) {
        // (Its next call or turn still has to be the one that brings it.)
        if (std::uint32_t const most = jit::threshold(); most > 1 && caller.hotness < most - 1)
            caller.hotness = std::min(caller.hotness + calls, most - 1);
        return;
    }
    if (jit::optimize_threshold() != 0 && caller.tier.countdown > 1)
        caller.tier.countdown = static_cast<std::int32_t>(std::max<std::int64_t>(static_cast<std::int64_t>(caller.tier.countdown) - calls, 1));
}

void Interpreter::Impl::prepare_closure(ScriptFunction& function)
{
    // A closure of a function whose body is compiled already (another
    // closure of it was called): the body, after enter_call's tests, and
    // the machine code's entry for a call, so that its first call is made
    // like any later one and code that had the callee built in finds it
    // to be the function it was written for. A callback written where it
    // is passed is a new closure at every call of the function around it.
    FunctionNode const& node = function.node();
    CodeBlock const* const code = node.compiled_code;
    if (code == nullptr || node.is_class_constructor || node.is_generator || node.is_async || node.scope == nullptr || node.dynamic
        || node.is_default_constructor)
        return;
    function.set_compiled(code);
    if (code->jit && code->jit->call_entry != nullptr)
        function.set_call_entry(code->jit->call_entry);
}

Frame* Interpreter::Impl::enter_plain_call(Frame& caller, Instruction const& call)
{
    std::uint32_t const argc = call.a;
    Value const* const operands = caller.stack.data() + caller.stack.size() - argc - 2;
    Value const callee = operands[0];
    if (!callee.is_object())
        return nullptr;
    Object* const object = callee.as_object();
    if (object->class_id() != Object::Class::Function || !static_cast<Function*>(object)->is_script())
        return nullptr;
    auto& function = *static_cast<ScriptFunction*>(object);
    // Its body compiled is enter_call's doing, after its tests: no class
    // constructor, generator or async body, no names found by name. A
    // closure made a moment ago has not been through there, but its body
    // has when another closure of the same function was called: taken
    // from there, after the same tests. (Else the first call of every new
    // closure went the long way, which hands the callee to the run loop
    // and leaves the caller's optimized code for the rest of its run: a
    // callback written where it is passed is a new closure each time.)
    FunctionNode const& node = function.node();
    CodeBlock const* code = function.compiled();
    if (code == nullptr) {
        if (node.compiled_code == nullptr || node.is_class_constructor || node.is_generator || node.is_async || node.scope == nullptr || node.dynamic
            || node.is_default_constructor)
            return nullptr;
        code = node.compiled_code;
        function.set_compiled(code);
    }
    // OrdinaryCallBindThis (§10.2.1.2), but a primitive's wrapper.
    Value this_value;
    bool global_this = false;
    if (!node.is_arrow) {
        this_value = operands[1];
        if (!node.is_strict && !this_value.is_object()) {
            if (!this_value.is_nullish())
                return nullptr;
            global_this = true;
        }
    }
    // enter_call's limits, each with one to spare (the long way reports
    // the one that is reached), and the native stack's, looked at every
    // sixty-fourth level (a level of the code's own calls is a few words).
    if (self.m_call_depth >= self.m_call_depth_limit || self.m_budget <= 1)
        return nullptr;
    if ((self.m_call_depth & 63) == 63 && !stack_half_free())
        return nullptr;
    // try_push_frame's own steps, with the caller the frame below: a slot
    // there already (the long way makes a new one) and room above it.
    VmStacks& stacks = vm_stacks;
    if (stacks.depth == stacks.frames.size() || stacks.frames[stacks.depth - 1] != &caller)
        return nullptr;
    Value* const value_base = caller.stack.data() + caller.stack.extent();
    Environment** const env_base = caller.envs.data() + caller.envs.size();
    Value const* const value_end = stacks.values + stacks.value_capacity;
    Environment* const* const env_end = stacks.envs + stacks.env_capacity;
    std::size_t const slots = std::size_t { code->register_count } + std::size_t { code->max_stack } + 1;
    if (static_cast<std::size_t>(value_end - value_base) < slots || env_base >= env_end)
        return nullptr;
    Frame& frame = *stacks.frames[stacks.depth];
    ++stacks.depth;
    Environment* const scope = function.scope();
    begin_frame(frame, *code, scope, scope, node.program, &function, node.is_strict, function.private_environment(), value_base, env_base,
        value_end, env_end);
    --self.m_budget;
    frame.inlined = true;
    frame.caller_realm = self.m_realm;
    frame.caller_script_realm = self.m_script_realm;
    if (RealmRecord* const realm = function.realm())
        self.m_realm = realm;
    self.m_script_realm = self.m_realm;
    frame.incoming = Args(operands + 2, argc);
    if (!node.is_arrow)
        frame.this_value = global_this ? Value::object(self.global_this()) : this_value;
    ++self.m_call_depth;
    return &frame;
}

bool Interpreter::Impl::call_plain(ScriptFunction& function, Value const& this_argument, std::span<Value const> arguments,
    std::optional<Value>& result)
{
    FunctionNode const& node = function.node();
    CodeBlock const* code = function.compiled();
    if (code == nullptr) {
        // enter_call's tests, made once for a function: what is left is a
        // plain body with its names resolved.
        if (node.is_class_constructor || node.is_generator || node.is_async || node.scope == nullptr || node.dynamic
            || node.is_default_constructor)
            return false;
        code = compiled_body(node);
        if (code == nullptr) {
            result = std::nullopt;
            return true;
        }
        function.set_compiled(code);
    }
    // OrdinaryCallBindThis (§10.2.1.2), but a primitive's wrapper.
    Value this_value;
    if (!node.is_arrow) {
        this_value = this_argument;
        if (!node.is_strict && !this_value.is_object()) {
            if (!this_value.is_nullish())
                return false;
            this_value = Value::object(self.global_this());
        }
    }
    // Interpreter::call's limits; the one that is reached is reported the
    // long way.
    if (self.m_call_depth == 0 || self.m_call_depth >= self.m_call_depth_limit || self.m_budget <= 1)
        return false;
    // A body with machine code is called at that code's own entry for
    // calls, which pushes the frame itself and comes back by the
    // processor's return: what a call between two compiled functions
    // costs, in place of a run of the loop for each call a built-in makes
    // of its callback. The frame on top is the caller's, as there.
    constexpr std::size_t most_arguments = 6;
    if (code->jit && code->jit->call_entry != nullptr && arguments.size() <= most_arguments && vm_stacks.depth != 0) {
        if (!invoke_tried) {
            invoke_tried = true;
            invoke = jit::write_invoke(machine_layout(), code_space);
        }
        if (invoke != nullptr) {
            if (function.call_entry() == nullptr)
                function.set_call_entry(code->jit->call_entry);
            Value operands[most_arguments + 1];
            operands[0] = this_argument;
            std::copy(arguments.begin(), arguments.end(), operands + 1);
            jit::Invocation invocation { function.call_entry(), &function, arguments.size(), operands, 0 };
            Frame* const top = vm_stacks.frames[vm_stacks.depth - 1];
            Frame* next = nullptr;
            std::uint32_t const answer = invoke(this, top, &next, &invocation);
            if (answer == jit::invoked) {
                static_assert(sizeof(Value) == sizeof invocation.result, "a value is its 64 bits");
                Value returned;
                std::memcpy(static_cast<void*>(&returned), &invocation.result, sizeof returned);
                result = returned;
                return true;
            }
            if (answer != jit::invoke_declined) {
                // The callee's code left some other way than by returning
                // (a throw with no handler in the frame, a switch to a
                // frame the loop runs): its frame, pushed above the
                // caller's, is where this call ends, and the loop takes
                // it from the status the code left with.
                Frame* const frame = top->upper;
                frame->inlined = false;
                RunStatus status = RunStatus::Threw;
                if (answer >= static_cast<std::uint32_t>(RunStatus::Stepped) || next == nullptr) {
                    self.throw_type_error("internal: machine code left by an instruction it does not have");
                    while (vm_stacks.depth != 0 && vm_stacks.frames[vm_stacks.depth - 1] != frame)
                        leave_call(*vm_stacks.frames[vm_stacks.depth - 1]);
                } else {
                    ContextScope const context_scope(*this, frame_context(*frame));
                    status = vm_loop(next, static_cast<RunStatus>(answer), true, nullptr);
                }
                --self.m_call_depth;
                Value const value = frame->result.is_empty() ? Value::undefined() : frame->result;
                self.m_realm = frame->caller_realm;
                self.m_script_realm = frame->caller_script_realm;
                pop_frame(*frame);
                if (status == RunStatus::Completed)
                    result = value;
                else if (status == RunStatus::Threw)
                    result = std::nullopt;
                else
                    result = self.throw_syntax_error("a plain function body suspended");
                return true;
            }
        }
    }
    --self.m_budget;
    RealmRecord* const caller_realm = self.m_realm;
    RealmRecord* const caller_script_realm = self.m_script_realm;
    Environment* const scope = function.scope();
    Context const cx { scope, scope, node.program, &function, node.is_strict, function.private_environment() };
    Frame* const frame = try_push_frame(*code, cx);
    if (frame == nullptr)
        return false;
    if (RealmRecord* const realm = function.realm())
        self.m_realm = realm;
    self.m_script_realm = self.m_realm;
    frame->incoming = arguments;
    frame->this_value = this_value;
    ++self.m_call_depth;
    RunStatus const status = vm_run(*frame);
    --self.m_call_depth;
    Value const value = frame->result.is_empty() ? Value::undefined() : frame->result;
    pop_frame(*frame);
    self.m_realm = caller_realm;
    self.m_script_realm = caller_script_realm;
    if (status == RunStatus::Completed)
        result = value;
    else if (status == RunStatus::Threw)
        result = std::nullopt;
    else
        result = self.throw_syntax_error("a plain function body suspended");
    return true;
}

Frame* Interpreter::Impl::inline_frame(Frame& caller, Instruction const& call, std::uint32_t depth)
{
    // The call optimized code made without a frame, given one after all:
    // what the code checked before it began (the callee a plain strict or
    // arrow function with its body compiled, room on both stacks) is not
    // asked again, and what could not be checked then is the engine's
    // fault if it fails now.
    std::uint32_t const argc = call.a;
    Value const* const operands = caller.stack.data() + caller.stack.size() - argc - 2;
    auto& function = *static_cast<ScriptFunction*>(operands[0].as_object());
    CodeBlock const* const code = function.compiled();
    FunctionNode const& node = function.node();
    VmStacks& stacks = vm_stacks;
    if (stacks.depth == stacks.frames.size()) {
        Frame* const made = new Frame();
        made->lower = stacks.frames.back();
        stacks.frames.back()->upper = made;
        stacks.frames.push_back(made);
    }
    Value* const value_base = caller.stack.data() + caller.stack.extent();
    Environment** const env_base = caller.envs.data() + caller.envs.size();
    Value const* const value_end = stacks.values + stacks.value_capacity;
    Environment* const* const env_end = stacks.envs + stacks.env_capacity;
    std::size_t const slots = std::size_t { code->register_count } + std::size_t { code->max_stack } + 1;
    if (code == nullptr || stacks.frames[stacks.depth - 1] != &caller || static_cast<std::size_t>(value_end - value_base) < slots
        || env_base >= env_end) {
        std::fprintf(stderr, "internal: a call written into its caller has no frame to go back to\n");
        std::abort();
    }
    Frame& frame = *stacks.frames[stacks.depth];
    ++stacks.depth;
    Environment* const scope = function.scope();
    begin_frame(frame, *code, scope, scope, node.program, &function, node.is_strict, function.private_environment(), value_base, env_base,
        value_end, env_end, true);
    frame.stack.assume(depth);
    frame.inlined = true;
    frame.caller_realm = self.m_realm;
    frame.caller_script_realm = self.m_script_realm;
    if (RealmRecord* const realm = function.realm())
        self.m_realm = realm;
    self.m_script_realm = self.m_realm;
    frame.incoming = Args(operands + 2, argc);
    if (!node.is_arrow)
        frame.this_value = operands[1];
    ++self.m_call_depth;
    return &frame;
}

Frame* Interpreter::Impl::leave_call(Frame& frame)
{
    --self.m_call_depth;
    self.m_realm = frame.caller_realm;
    self.m_script_realm = frame.caller_script_realm;
    pop_frame(frame);
    return vm_stacks.frames[vm_stacks.depth - 1];
}

// The Call at hand (its operands [callee, this, args…] on the frame's
// stack): a plain script function entered on a frame above, `next` — the
// run loop's inline call, T0's and the machine code's. Declined, it is
// another kind of call, for the generic path (nothing done); Threw,
// enter_call's depth or interrupt, nothing pushed.
Interpreter::Impl::InlineCall Interpreter::Impl::inline_call(Frame& frame, std::uint32_t argc, Frame*& next)
{
    std::size_t const size = frame.stack.size();
    Value const& target = frame.stack[size - argc - 2];
    if (!target.is_object() || target.as_object()->class_id() != Object::Class::Function || !static_cast<Function*>(target.as_object())->is_script())
        return InlineCall::Declined;
    bool threw = false;
    count_for_caller(frame);
    Args const arguments(frame.stack.data() + size - argc, argc);
    if (Frame* callee = enter_call(target, frame.stack[size - argc - 1], arguments, threw)) {
        next = callee;
        return InlineCall::Entered;
    }
    return threw ? InlineCall::Threw : InlineCall::Declined;
}

// A Call whose callee the loop does not enter (a native, a bound function,
// a proxy, the TypeError of what is not callable): called the C++ way and
// its result put in place of the operands — T0's and the machine code's.
// False with the exception pending.
bool Interpreter::Impl::call_out(Frame& frame, Instruction const& call)
{
    std::size_t const argc = call.a;
    std::size_t const size = frame.stack.size();
    Value const& callee = frame.stack[size - argc - 2];
    if (callee.is_object() && callee.as_object()->class_id() == Object::Class::Function) [[likely]] {
        auto& function = *static_cast<Function*>(callee.as_object());
        Value const* const arguments = frame.stack.data() + size - argc;
        // A function of numbers alone called with numbers (Interpreter::call
        // says why nothing more is owed): its answer, at once.
        if (Function::NumberUnary const unary = function.number_unary(); unary != nullptr && argc != 0 && arguments[0].is_number()) {
            Value const result = Value::number(unary(arguments[0].as_number()));
            frame.stack.resize(size - argc - 2);
            frame.push(result);
            return true;
        }
        if (Function::NumberBinary const binary = function.number_binary();
            binary != nullptr && argc == 2 && arguments[0].is_number() && arguments[1].is_number()) {
            Value const result = Value::number(binary(arguments[0].as_number(), arguments[1].as_number()));
            frame.stack.resize(size - argc - 2);
            frame.push(result);
            return true;
        }
        // A built-in's common case, which is a plain function too.
        if (Function::Quick const quick = function.quick(); function.quick_takes(argc)) {
            Value result;
            if (quick(arguments - 1, &result, argc)) {
                frame.stack.resize(size - argc - 2);
                frame.push(result);
                return true;
            }
        }
        // A native: Interpreter::call's limits, and none of its rooting —
        // the callee, `this` and the arguments stay on this frame's stack
        // for the call, which is traced to its depth.
        if (!function.is_script()) {
            if (self.m_call_depth == 0)
                stack_base_here();
            if (self.m_call_depth >= self.m_call_depth_limit) {
                self.throw_range_error("Maximum call stack size exceeded");
                return false;
            }
            if (!tick() || !stack_ok())
                return false;
            ++self.m_call_depth;
            std::optional<Value> const result = function.call(self, frame.stack[size - argc - 1], Args(arguments, argc));
            --self.m_call_depth;
            if (!result)
                return false;
            frame.stack.resize(size - argc - 2);
            frame.push(*result);
            return true;
        }
    }
    if (!Interpreter::is_callable(callee)) {
        self.throw_type_error(expression_text(frame.code->nodes[call.b], frame_context(frame)) + " is not a function");
        return false;
    }
    std::optional<Value> const result = self.call(callee, frame.stack[size - argc - 1], Args(frame.stack.data() + size - argc, argc));
    if (!result)
        return false;
    frame.stack.resize(size - argc - 2);
    frame.push(*result);
    return true;
}

// A frame's Return: an inline call's back to its caller, which takes the
// call's operands off its stack and the result on (Switched, `next` the
// caller); anything else the run's end, the value in the frame's result.
RunStatus Interpreter::Impl::frame_return(Frame& frame, Frame*& next)
{
    if (frame.inlined) {
        Value const result = frame.pop();
        Frame* caller = leave_call(frame);
        std::size_t const argc = caller->code->code[caller->pc - 1].a;
        caller->stack.resize(caller->stack.size() - argc - 2);
        caller->push(result);
        next = caller;
        return RunStatus::Switched;
    }
    frame.result = frame.pop();
    return RunStatus::Completed;
}

// A key the engine has made before, with nothing made now: an int32
// index, a symbol, or a string that has been a key (Heap::known_key).
std::optional<PropertyKey> Interpreter::Impl::known_key(Value const& key)
{
    if (key.is_int32() && key.as_int32() >= 0)
        return PropertyKey::index(static_cast<std::uint32_t>(key.as_int32()));
    if (key.is_string())
        return heap().known_key(key.as_string());
    if (key.is_symbol())
        return PropertyKey::symbol(key.as_symbol());
    return std::nullopt;
}

// The machine code's keyed read (jit::Helpers::keyed): what the run loop's
// element paths and get_keyed answer when nothing is made and nothing runs,
// else empty for the step. A BigInt element would be made, a string's code
// unit may be, a key seen for the first time is.
Value Interpreter::Impl::keyed_hit(ElementSite* site, Value const* operands)
{
    Value const& base = operands[0];
    Value const& key = operands[1];
    if (!base.is_object())
        return Value::empty();
    Object& object = *base.as_object();
    if (key.is_int32() && key.as_int32() >= 0) {
        auto const index = static_cast<std::uint32_t>(key.as_int32());
        if (object.class_id() == Object::Class::TypedArray) {
            auto const& typed = static_cast<TypedArrayObject const&>(object);
            if (is_bigint_element(typed.element_type()))
                return Value::empty();
            if (site != nullptr)
                note_element(*site, base, key);
            return index < typed.length() ? typed.get_element(index) : Value::undefined();
        }
        if (object.class_id() == Object::Class::Array) {
            ElementBlock const& elements = static_cast<ArrayObject const&>(object).dense();
            if (index >= elements.size() || elements[index].is_empty())
                return Value::empty();
            if (site != nullptr)
                note_element(*site, base, key);
            return elements[index];
        }
    }
    std::optional<PropertyKey> const property_key = known_key(key);
    Object* const target = property_key ? named_access_target(object) : nullptr;
    if (target == nullptr || (property_key->is_index() && target->shape()->is_indexed()) || !stub_cache)
        return Value::empty();
    Shape const* const shape = target->shape();
    PropertyEntry const* const entry = stub_cache->find(shape, stub_key(*property_key), false);
    if (entry == nullptr)
        return Value::empty();
    Value const value = data_hit(*entry, *target, *shape, *property_key);
    if (!value.is_empty()) {
        ++keyed_lookups;
        if (site != nullptr)
            note_element(*site, base, key);
    }
    return value;
}

// The machine code's keyed write (jit::Helpers::keyed_store): false for
// anything that could add, call, convert or allocate, which the step makes.
bool Interpreter::Impl::keyed_store_hit(ElementSite* site, Value* operands)
{
    Value const& base = operands[0];
    Value const& key = operands[1];
    Value const& value = operands[2];
    if (!base.is_object())
        return false;
    Object& object = *base.as_object();
    if (key.is_int32() && key.as_int32() >= 0) {
        auto const index = static_cast<std::uint32_t>(key.as_int32());
        if (object.class_id() == Object::Class::Array) {
            ElementBlock& elements = static_cast<ArrayObject&>(object).dense();
            if (index >= elements.size() || elements[index].is_empty())
                return false;
            elements[index] = value;
            if (site != nullptr)
                note_element(*site, base, key);
            return true;
        }
        if (object.class_id() == Object::Class::TypedArray) {
            if (!value.is_number() || !put_element_fast(object, index, value))
                return false;
            if (site != nullptr)
                note_element(*site, base, key);
            return true;
        }
    }
    std::optional<PropertyKey> const property_key = known_key(key);
    Object* const target = property_key ? named_access_target(object) : nullptr;
    if (target == nullptr || (property_key->is_index() && target->shape()->is_indexed()) || !stub_cache)
        return false;
    Shape const* const shape = target->shape();
    PropertyEntry const* const entry = stub_cache->find(shape, stub_key(*property_key), true);
    if (entry == nullptr || entry->kind != CacheKind::OwnData || !own_holds(*entry, *shape, *property_key, false, true)
        || target->slot_value(entry->slot).is_lazy_mark())
        return false;
    ++ic_hits;
    ++keyed_lookups;
    target->cache_store(entry->slot, value);
    if (site != nullptr)
        note_element(*site, base, key);
    return true;
}

// base[index] = value where nothing can run: an array's dense element
// that is there (a dense element is always a plain writable one) or the
// one just past its end (ArrayObject::append_in_place), or a typed array's
// element of a Number kind given a Number, stored when the index is inside
// the view and dropped past its end as [[Set]] drops it. False: the write
// is the generic path's.
bool Interpreter::Impl::put_element_fast(Object& base, std::uint32_t index, Value const& value)
{
    if (base.class_id() == Object::Class::Array) {
        auto& array = static_cast<ArrayObject&>(base);
        ElementBlock& elements = array.dense();
        if (index >= elements.size())
            return array.append_in_place(index, value);
        if (elements[index].is_empty())
            return false;
        elements[index] = value;
        return true;
    }
    if (base.class_id() == Object::Class::TypedArray && value.is_number()) {
        auto& typed = static_cast<TypedArrayObject&>(base);
        if (is_bigint_element(typed.element_type()))
            return false;
        if (index < typed.length())
            typed.set_element(index, value);
        return true;
    }
    return false;
}

bool Interpreter::Impl::put_member_named_slow(Frame& frame, Value const& base, JsString* name, Value const& value)
{
    // PutValue of a reference to base.name: a primitive base, or the
    // TypeError of a nullish one.
    Reference reference;
    reference.kind = Reference::Kind::Property;
    reference.base = base;
    reference.key = heap().key(name);
    reference.key_ready = true;
    return put_value(reference, value, frame_context(frame));
}

bool Interpreter::Impl::put_member_slow(Frame& frame, Value const& base, Value const& key, Value const& value)
{
    // As a reference to base[key] is put: the key converted at once unless
    // it is an object, which waits for the base's check.
    Reference reference;
    reference.kind = Reference::Kind::Property;
    reference.base = base;
    reference.key_value = key;
    if (!key.is_object()) {
        std::optional<PropertyKey> const converted = self.to_property_key(key);
        if (!converted)
            return false;
        reference.key = *converted;
        reference.key_ready = true;
    }
    return put_value(reference, value, frame_context(frame));
}

bool Interpreter::Impl::get_member_slow(Frame& frame)
{
    // GetValue of base[key] with an object key: the base checked first
    // (a nullish one's TypeError describes the key unconverted), then the
    // key made a property key, then [[Get]]; [base, key] to [value].
    Reference reference;
    reference.kind = Reference::Kind::Property;
    reference.base = frame.peek(1);
    reference.key_value = frame.peek(0);
    std::optional<Value> const value = get_value(reference, frame.strict);
    if (!value)
        return false;
    frame.stack.pop_back();
    frame.top() = *value;
    return true;
}

bool Interpreter::Impl::get_member_update(Frame& frame)
{
    // A compound write's read of base[key] (§13.15.2): the base checked and
    // the key made a property key once, here, before the right-hand side;
    // the key stays on the stack for the write, as made.
    if (!frame.peek(0).is_object() && frame.peek(1).is_object()) {
        // An object base and a primitive key, the common case: no
        // reference to make, the read through the keyed cache.
        std::optional<PropertyKey> const converted = self.to_property_key(frame.peek(0));
        if (!converted)
            return false;
        std::optional<Value> const value = get_keyed(frame.peek(1), *converted);
        if (!value)
            return false;
        frame.push(*value);
        return true;
    }
    Reference reference;
    reference.kind = Reference::Kind::Property;
    reference.base = frame.peek(1);
    reference.key_value = frame.peek(0);
    if (!frame.peek(0).is_object()) {
        std::optional<PropertyKey> const converted = self.to_property_key(frame.peek(0));
        if (!converted)
            return false;
        reference.key = *converted;
        reference.key_ready = true;
    }
    std::optional<Value> const value = get_value(reference, frame.strict);
    if (!value)
        return false;
    if (frame.peek(0).is_object())
        frame.peek(0) = key_to_value(heap(), reference.key);
    frame.push(*value);
    return true;
}

Context Interpreter::Impl::frame_context(Frame const& frame) const
{
    return Context { frame.envs.back(), frame.variable, frame.program, frame.function, frame.strict, frame.private_environment };
}

// A throw at the instruction just executed: the innermost handler whose
// range covers it takes over with the stacks cut back to its depths and
// the thrown value pushed. A termination (the interrupt) is uncatchable.
bool Interpreter::Impl::vm_unwind(Frame& frame)
{
    if (self.m_terminated)
        return false;
    std::uint32_t const at = frame.pc - 1;
    for (Handler const& handler : frame.code->handlers) {
        if (at < handler.start || at >= handler.end)
            continue;
        Value const thrown = self.take_exception();
        frame.stack.resize(handler.stack_depth);
        frame.refs.resize(handler.ref_depth);
        frame.envs.resize(1 + handler.env_depth);
        if (frame.builders.size() > handler.class_depth) {
            // A throw out of a class body: the classes it left half-made
            // are dropped, and the private names and strictness of the
            // outermost one's outside come back.
            ClassBuilder const& outermost = *frame.builders[handler.class_depth];
            frame.private_environment = outermost.outer_private;
            frame.strict = outermost.saved_strict;
            frame.builders.resize(handler.class_depth);
        }
        frame.stack.push_back(thrown);
        frame.pc = handler.target;
        return true;
    }
    return false;
}

// ---- the loop -------------------------------------------------------------

RunStatus Interpreter::Impl::vm_run(Frame& entry)
{
    if (!stack_ok())
        return RunStatus::Threw;
    // The frame is the top one of the stacks (push_frame or restore_frame
    // put it there), and everything it calls is pushed above it.
    ContextScope const context_scope(*this, frame_context(entry));
    // The profile (SASHFOLD_VM_PROFILE=1): the loop's own time, a test per
    // entry when it is off. Each instruction counted by its opcode only in a
    // build made for it (-DSASHFOLD_VM_COUNTS=ON), since a test on every
    // instruction costs every page two per cent.
    Interpreter::ActivityScope const activity(self, self.vm_activity());
    std::uint64_t* executed = nullptr;
#ifdef SASHFOLD_VM_COUNTS
    if (self.vm_profiling()) {
        std::vector<std::uint64_t>& counts = self.account_for_update().executed;
        if (counts.size() < opcode_count)
            counts.resize(opcode_count);
        executed = counts.data();
    }
#endif
    if (entry.resume_pending) {
        entry.push(entry.resume_value);
        entry.resume_pending = false;
        entry.resume_value = Value::undefined();
    }
    return vm_loop(&entry, RunStatus::Completed, false, executed);
}

RunStatus Interpreter::Impl::vm_loop(Frame* current, RunStatus status, bool have, std::uint64_t* executed)
{
    // The frame running: the one this run began with, or a call it made
    // itself (enter_call), pushed above it.
    for (;;) {
        // The frame to run next (Switched), else the one the run ended in,
        // which machine code that switched frames itself may have changed.
        if (!have) {
            Frame* next = nullptr;
            status = run_frame(*current, next, executed);
            current = next;
        }
        have = false;
        if (status == RunStatus::Switched)
            continue;
        if (status == RunStatus::Threw) {
            // No handler in the frame that threw: a call the loop made ends by
            // the throw, and its caller looks for one from its call.
            bool handled = false;
            while (current->inlined) {
                current = leave_call(*current);
                if (vm_unwind(*current)) {
                    handled = true;
                    break;
                }
            }
            if (handled)
                continue;
        }
        return status;
    }
}

// The run loop dispatches through label addresses where the compiler has
// them (gcc and clang, GNU extensions both: allowed in this function alone)
// and by a switch elsewhere, or when built with -DSASHFOLD_VM_SWITCH.
#if defined(__GNUC__) && !defined(SASHFOLD_VM_SWITCH)
#define SASHFOLD_VM_THREADED 1
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#else
#define SASHFOLD_VM_THREADED 0
#endif
template<bool SingleStep>
RunStatus Interpreter::Impl::vm_run_frame_impl(Frame& frame, Frame*& next, std::uint64_t* executed)
{
    static_cast<void>(executed);
    CodeBlock const& code = *frame.code;
    Heap& h = heap();
    WellKnownAtoms const& well_known = atoms();
    // What this block's sites have seen (js/Feedback.h): made at its first
    // run; an instruction with a site reads it only when the block has one.
    FeedbackVector* const feedback = feedback_for(code);

    // A property reference to `base[key]` with the key converted at once
    // unless it is an object, which waits for the base check (the order
    // evaluate_member_reference keeps).
    auto member_reference = [&](Value const& base, Value const& key, Reference& reference) -> bool {
        reference.kind = Reference::Kind::Property;
        reference.base = base;
        reference.key_value = key;
        if (key.is_object())
            return true;
        std::optional<PropertyKey> const converted = self.to_property_key(key);
        if (!converted)
            return false;
        reference.key = *converted;
        reference.key_ready = true;
        return true;
    };
    auto named_reference = [&](Value const& base, JsString* name) {
        Reference reference;
        reference.kind = Reference::Kind::Property;
        reference.base = base;
        reference.key = h.key(name);
        reference.key_ready = true;
        return reference;
    };
    auto iterator_record = [&](std::uint32_t reg) {
        IteratorRecord record;
        record.iterator = frame.registers[reg];
        record.next_method = frame.registers[reg + 1];
        record.done = false;
        return record;
    };
    auto iterator_done = [&](std::uint32_t reg) {
        Value const& done = frame.registers[reg + 2];
        return done.is_boolean() && done.as_boolean();
    };
    auto iter_result_field = [&](Value const& result, JsString* field) -> std::optional<Value> {
        if (!result.is_object())
            return self.throw_type_error("Iterator result " + self.describe(result) + " is not an object");
        return self.get(result, PropertyKey::atom(field));
    };
    auto direct_eval = [&](Args arguments) -> std::optional<Value> {
        // §13.3.6.1 step 6: a direct eval of a string runs in this scope;
        // anything else is returned as it is — unless the host reads code
        // out of it (HostGetCodeForEval: a TrustedScript).
        if (arguments.empty())
            return Value::undefined();
        Value source = arguments[0];
        if (!source.is_string()) {
            std::optional<JsString*> const host_code = self.on_code_for_eval ? self.on_code_for_eval(source) : std::nullopt;
            if (!host_code)
                return source;
            source = Value::string(*host_code);
        }
        Interpreter::Roots const roots(self);
        self.root(source);
        if (!tick())
            return std::nullopt;
        return perform_eval(source.as_string()->view(), frame.envs.back(), frame.strict, Value::empty(), true, frame.private_environment,
            frame.program);
    };
    // Resolved bindings. The environment `hops` out from the current one:
    // the parser counted the scopes that materialize, which are exactly the
    // environments on the chain, so the walk needs no names; a slot past
    // the end would be a compiler's fault, reported rather than read.
    auto scoped_environment = [&](std::uint32_t hops) -> Environment* {
        Environment* env = frame.envs.back();
        for (std::uint32_t i = 0; i < hops && env != nullptr; ++i)
            env = env->outer();
        return env;
    };
    auto scoped_binding = [&](std::uint32_t hops, std::uint32_t slot) -> Environment::Binding* {
        Environment* env = scoped_environment(hops);
        if (env == nullptr || slot >= env->binding_count()) {
            self.throw_type_error("internal: a resolved binding outside its environment");
            return nullptr;
        }
        return &env->binding_at(slot);
    };
    // One more environment for this frame: its region grows at the top of
    // the environment stack, and a full stack is the RangeError a deep
    // recursion gets.
    auto env_room = [&]() -> bool {
        if (frame.envs.has_room())
            return true;
        self.throw_range_error("Maximum call stack size exceeded");
        return false;
    };
    auto dead_zone = [&](JsString* name) {
        self.throw_reference_error("Cannot access '" + (name ? name->to_utf8() : std::string()) + "' before initialization");
    };
    auto register_name = [&](std::uint32_t reg) -> JsString* {
        return reg < code.register_names.size() ? code.register_names[reg] : nullptr;
    };
    // PutValue to a register: its dead zone first, then a const's TypeError.
    auto write_local = [&](std::uint32_t reg, bool immutable, Value const& value) -> bool {
        Value& held = frame.registers[reg];
        if (held.is_empty()) {
            dead_zone(register_name(reg));
            return false;
        }
        if (immutable) {
            self.throw_type_error("Assignment to constant variable.");
            return false;
        }
        held = value;
        return true;
    };
    // `this` of the running plain function: its own environment's when it
    // has one, else the frame's; the hole is a derived constructor's before
    // super().
    auto frame_this = [&]() -> std::optional<Value> {
        Value value = frame.this_value;
        if (frame.function_env != nullptr)
            value = frame.function_env->this_initialized() ? frame.function_env->this_value() : Value::empty();
        if (value.is_empty())
            return self.throw_reference_error("Must call super constructor in derived class before accessing 'this' or returning from derived constructor");
        return value;
    };
    auto call_with = [&](Instruction const& ins, Value const& callee, Value const& this_value, Args arguments, bool eval) -> std::optional<Value> {
        if (eval && callee.is_object() && callee.as_object() == self.intrinsics().eval)
            return direct_eval(arguments);
        if (!Interpreter::is_callable(callee)) {
            Context const cx = frame_context(frame);
            return self.throw_type_error(expression_text(code.nodes[ins.b], cx) + " is not a function");
        }
        return self.call(callee, this_value, arguments);
    };

    // Dispatch. Every handler ends in VM_NEXT, back to the head of the loop
    // for the next instruction, or VM_FAIL, with the exception pending, to
    // the unwinder at its foot. Under gcc and clang the head jumps through a
    // table of the handlers' label addresses, with none of a switch's range
    // check; elsewhere the same handlers are the cases of a switch. The jump
    // is not copied into every handler (SpiderMonkey's threaded form): on
    // this machine's predictor that measured no faster (the kernels 0.89x
    // against 0.90x) and made this function's frame 880 bytes larger, which
    // a recursion through natives pays at every level; and a computed goto
    // may not leave a scope holding a destructor, which a few handlers have.
#if SASHFOLD_VM_THREADED
    static void* const dispatch[] = {
#define SASHFOLD_VM_LABEL(name, effect) &&op_##name,
        SASHFOLD_OPCODES(SASHFOLD_VM_LABEL)
#undef SASHFOLD_VM_LABEL
    };
#define VM_CASE(name) case Opcode::name: op_##name
#else
#define VM_CASE(name) case Opcode::name
#endif
// Single-stepping, a handler that goes on returns instead, at the pc it left.
#define VM_NEXT                         \
    if constexpr (SingleStep)           \
        return RunStatus::Stepped;      \
    else                                \
        continue
#define VM_FAIL goto vm_fail
    Instruction const* ins;
    for (;;) {
        ins = &code.code[frame.pc++];
#ifdef SASHFOLD_VM_COUNTS
        if (executed != nullptr) [[unlikely]]
            ++executed[static_cast<std::size_t>(ins->op)];
#endif
#if SASHFOLD_VM_THREADED
        goto* dispatch[static_cast<std::size_t>(ins->op)];
#endif
        switch (ins->op) {
        // ---- stack
        VM_CASE(PushUndefined):
            frame.push(Value::undefined());
            VM_NEXT;
        VM_CASE(PushNull):
            frame.push(Value::null());
            VM_NEXT;
        VM_CASE(PushTrue):
            frame.push(Value::boolean(true));
            VM_NEXT;
        VM_CASE(PushFalse):
            frame.push(Value::boolean(false));
            VM_NEXT;
        VM_CASE(PushEmpty):
            frame.push(Value::empty());
            VM_NEXT;
        VM_CASE(PushConstant):
            frame.push(code.constants[ins->a]);
            VM_NEXT;
        VM_CASE(PushBigInt):
            frame.push(self.bigint(code.bigints[ins->a]));
            VM_NEXT;
        VM_CASE(PushInt):
            frame.push(ins->a <= 0x7FFFFFFFu ? Value::int32(static_cast<std::int32_t>(ins->a)) : Value::number(static_cast<double>(ins->a)));
            VM_NEXT;
        VM_CASE(Pop):
            frame.stack.pop_back();
            VM_NEXT;
        VM_CASE(Dup): {
            Value const copy = frame.top();
            frame.push(copy);
            VM_NEXT;
        }
        VM_CASE(Over): {
            Value const copy = frame.peek(1);
            frame.push(copy);
            VM_NEXT;
        }
        VM_CASE(Swap):
            std::swap(frame.peek(0), frame.peek(1));
            VM_NEXT;
        VM_CASE(LoadReg):
            frame.push(frame.registers[ins->a]);
            VM_NEXT;
        VM_CASE(StoreReg):
            frame.registers[ins->a] = frame.pop();
            VM_NEXT;
        VM_CASE(StoreRegKeep):
            frame.registers[ins->a] = frame.top();
            VM_NEXT;

        // ---- environments
        VM_CASE(PushBlockEnv): {
            if (!env_room()) {
                VM_FAIL;
            }
            Environment* env = new_environment(frame.envs.back());
            frame.envs.push_back(env);
            instantiate_block(*code.declarations[ins->a], env, frame.private_environment);
            VM_NEXT;
        }
        VM_CASE(PushNamesEnv): {
            if (!env_room()) {
                VM_FAIL;
            }
            Environment* env = new_environment(frame.envs.back());
            frame.envs.push_back(env);
            for (JsString* name : code.name_lists[ins->a])
                env->declare(name, Value::undefined(), ins->b != 0, false);
            VM_NEXT;
        }
        VM_CASE(PushWithEnv): {
            if (!env_room()) {
                VM_FAIL;
            }
            // §14.11.2: an object environment marked as a with's, so calls
            // through it get the object as `this`.
            std::optional<Object*> const object = self.to_object(frame.top());
            if (!object) {
                VM_FAIL;
            }
            Roots const roots(self);
            self.root(Value::object(*object));
            Environment* env = new_environment(frame.envs.back(), *object);
            env->set_with_environment(true);
            frame.stack.pop_back();
            frame.envs.push_back(env);
            VM_NEXT;
        }
        VM_CASE(PopEnv):
            frame.envs.pop_back();
            VM_NEXT;
        VM_CASE(CopyIterationEnv): {
            // CreatePerIterationEnvironment (§14.7.4.4); a resolved head's
            // environment is copied whole, slot for slot.
            Environment* previous = frame.envs.back();
            Environment* copy = new_environment(previous->outer());
            if (ins->flags & 1) {
                copy->assign_bindings(previous->bindings());
                frame.envs.back() = copy;
                VM_NEXT;
            }
            for (JsString* name : code.name_lists[ins->a]) {
                Environment::Binding const* binding = previous->find(name);
                copy->declare(name, binding ? binding->value : Value::undefined(), true, binding ? binding->initialized : true);
            }
            frame.envs.back() = copy;
            VM_NEXT;
        }
        VM_CASE(InitializeBinding):
            if (!initialize_binding(code.names[ins->a], frame.top(), frame.envs.back())) {
                VM_FAIL;
            }
            frame.stack.pop_back();
            VM_NEXT;
        VM_CASE(LoadArgument):
            frame.push(ins->a < frame.incoming.size() ? frame.incoming[ins->a] : Value::undefined());
            VM_NEXT;
        VM_CASE(RestArguments): {
            std::span<Value const> const rest = ins->a < frame.incoming.size() ? frame.incoming.subspan(ins->a) : std::span<Value const>();
            frame.push(Value::object(self.new_array(rest)));
            VM_NEXT;
        }

        // ---- resolved bindings
        VM_CASE(GetLocal): {
            Value const value = frame.registers[ins->a];
            if (value.is_empty()) {
                dead_zone(register_name(ins->a));
                VM_FAIL;
            }
            frame.push(value);
            VM_NEXT;
        }
        VM_CASE(SetLocal):
            if (!write_local(ins->a, (ins->flags & 1) != 0, frame.top()))
                VM_FAIL;
            VM_NEXT;
        VM_CASE(GetScoped): {
            Environment::Binding const* binding = scoped_binding(ins->a, ins->b);
            if (binding == nullptr) {
                VM_FAIL;
            }
            if (binding->import_module != nullptr) [[unlikely]] {
                // A module's import: the exporting module's binding, live.
                JsString* const name = binding->name;
                binding = imported_binding(*binding);
                if (binding == nullptr) {
                    dead_zone(name);
                    VM_FAIL;
                }
            }
            if (!binding->initialized) {
                dead_zone(binding->name);
                VM_FAIL;
            }
            Value const value = binding->value;
            frame.push(value);
            VM_NEXT;
        }
        VM_CASE(SetScoped): {
            Environment::Binding* binding = scoped_binding(ins->a, ins->b);
            if (binding == nullptr || !set_mutable_binding(*binding, frame.top(), frame.strict))
                VM_FAIL;
            VM_NEXT;
        }
        VM_CASE(InitScoped): {
            Environment::Binding* binding = scoped_binding(ins->a, ins->b);
            if (binding == nullptr) {
                VM_FAIL;
            }
            binding->value = frame.top();
            binding->initialized = true;
            frame.stack.pop_back();
            VM_NEXT;
        }
        VM_CASE(PushEnv): {
            if (!env_room()) {
                VM_FAIL;
            }
            // A scope that materializes: its environment with every binding
            // laid out at once. The function's own also holds what the
            // chain is searched for by arrows and eval code: the function,
            // `this` (none yet in a derived constructor) and new.target.
            Environment* env = new_environment(frame.envs.back());
            env->assign_bindings(code.environments[ins->a].bindings);
            if (ins->flags & 1) {
                env->set_function(frame.function);
                if (frame.function != nullptr && !frame.function->node().is_arrow) {
                    if (frame.this_value.is_empty())
                        env->set_this_uninitialized();
                    else
                        env->set_this(frame.this_value);
                    env->set_new_target(frame.new_target);
                }
                frame.function_env = env;
            }
            if (ins->flags & 2)
                env->set_var_scope();
            frame.envs.push_back(env);
            VM_NEXT;
        }
        VM_CASE(MakeArguments): {
            bool const mapped = (ins->flags & 1) != 0;
            Object* arguments_object = make_arguments_object(*frame.function, mapped ? frame.function_env : nullptr, frame.incoming, mapped);
            frame.push(Value::object(arguments_object));
            VM_NEXT;
        }
        VM_CASE(LoadThis): {
            std::optional<Value> const value = frame_this();
            if (!value) {
                VM_FAIL;
            }
            frame.push(*value);
            VM_NEXT;
        }
        VM_CASE(LoadNewTarget):
            frame.push(frame.new_target ? Value::object(frame.new_target) : Value::undefined());
            VM_NEXT;
        VM_CASE(Suspend):
            // FunctionDeclarationInstantiation done at the call (§15.5.2);
            // the arguments are the caller's and are not kept past it.
            frame.incoming = {};
            frame.result = Value::empty();
            frame.resume_pending = true;
            return RunStatus::Yielded;
        VM_CASE(AnnexBCopy): {
            // B.3.2.1 step 2.b: a sloppy block-level function's current value
            // to the var binding the parser hoisted for it.
            JsString* name = code.names[ins->a];
            if (frame.strict || frame.envs.back() == frame.variable) {
                VM_NEXT;
            }
            Environment::Binding const* block_binding = frame.envs.back()->find(name);
            if (block_binding == nullptr) {
                VM_NEXT;
            }
            Value const value = block_binding->value;
            if (frame.variable->is_object_environment()) {
                if (!self.set(*frame.variable->object(), PropertyKey::atom(name), value, false))
                    VM_FAIL;
            } else if (Environment::Binding* var_binding = frame.variable->find(name)) {
                var_binding->value = value;
            }
            VM_NEXT;
        }
        VM_CASE(ResolveThis): {
            std::optional<Value> const value = resolve_this(frame.envs.back());
            if (!value) {
                VM_FAIL;
            }
            frame.push(*value);
            VM_NEXT;
        }
        VM_CASE(NewTarget): {
            Context cx = frame_context(frame);
            frame.push(evaluate_new_target(cx));
            VM_NEXT;
        }

        // ---- references
        VM_CASE(RefName):
            if (ins->site != no_site)
                frame.refs.push_back(global_reference(feedback->property(ins->site), code.names[ins->a], frame.envs.back()));
            else
                frame.refs.push_back(resolve(code.names[ins->a], frame.envs.back()));
            VM_NEXT;
        VM_CASE(RefLocal): {
            Reference reference;
            reference.kind = Reference::Kind::Local;
            reference.slot = ins->a;
            reference.immutable = (ins->flags & 1) != 0;
            frame.refs.push_back(reference);
            VM_NEXT;
        }
        VM_CASE(RefScoped): {
            Environment* env = scoped_environment(ins->a);
            if (env == nullptr || ins->b >= env->binding_count()) {
                self.throw_type_error("internal: a resolved binding outside its environment");
                VM_FAIL;
            }
            Reference reference;
            reference.kind = Reference::Kind::Scoped;
            reference.environment = env;
            reference.slot = ins->b;
            frame.refs.push_back(reference);
            VM_NEXT;
        }
        VM_CASE(RefMember): {
            Reference reference;
            if (!member_reference(frame.peek(1), frame.peek(0), reference)) {
                VM_FAIL;
            }
            frame.stack.pop_back();
            frame.stack.pop_back();
            frame.refs.push_back(reference);
            VM_NEXT;
        }
        VM_CASE(RefMemberNamed):
            frame.refs.push_back(named_reference(frame.top(), code.names[ins->a]));
            frame.stack.pop_back();
            VM_NEXT;
        VM_CASE(RefSuper): {
            // Flag 1: in the method itself, whose frame has `this` and the
            // function with its home object.
            std::optional<Reference> reference;
            if (ins->flags & 1) {
                std::optional<Value> const this_value = frame_this();
                if (this_value)
                    reference = super_reference_of(*this_value, frame.function ? frame.function->home_object() : nullptr, &frame.top(), nullptr);
            } else {
                reference = super_reference(frame_context(frame), &frame.top(), nullptr);
            }
            if (!reference) {
                VM_FAIL;
            }
            frame.stack.pop_back();
            frame.refs.push_back(*reference);
            VM_NEXT;
        }
        VM_CASE(RefSuperNamed): {
            std::optional<Reference> reference;
            if (ins->flags & 1) {
                std::optional<Value> const this_value = frame_this();
                if (this_value)
                    reference = super_reference_of(*this_value, frame.function ? frame.function->home_object() : nullptr, nullptr, code.names[ins->a]);
            } else {
                reference = super_reference(frame_context(frame), nullptr, code.names[ins->a]);
            }
            if (!reference) {
                VM_FAIL;
            }
            frame.refs.push_back(*reference);
            VM_NEXT;
        }
        VM_CASE(RefPrivate): {
            // MakePrivateReference (§13.3.3).
            JsString* name = code.names[ins->a];
            Symbol* private_name = frame.private_environment ? frame.private_environment->lookup(name) : nullptr;
            if (private_name == nullptr) {
                self.throw_syntax_error("Private field '" + name->to_utf8() + "' must be declared in an enclosing class");
                VM_FAIL;
            }
            Reference reference;
            reference.kind = Reference::Kind::Private;
            reference.base = frame.top();
            reference.name = name;
            reference.key = PropertyKey::symbol(private_name);
            reference.key_ready = true;
            frame.stack.pop_back();
            frame.refs.push_back(reference);
            VM_NEXT;
        }
        VM_CASE(RefGet): {
            if (Reference const& reference = frame.refs.back(); reference.kind == Reference::Kind::Local) {
                Value const value = frame.registers[reference.slot];
                if (value.is_empty()) {
                    dead_zone(register_name(reference.slot));
                    VM_FAIL;
                }
                frame.push(value);
                VM_NEXT;
            } else if (reference.cached_shape != nullptr && cached_reference_holds(reference)) {
                frame.push(reference.environment->object()->slot_value(reference.slot));
                VM_NEXT;
            }
            Context const cx = frame_context(frame);
            std::optional<Value> const value = get_value(frame.refs.back(), cx);
            if (!value) {
                VM_FAIL;
            }
            frame.push(*value);
            VM_NEXT;
        }
        VM_CASE(RefPut):
        VM_CASE(RefPutKeep): {
            Reference& reference = frame.refs.back();
            bool stored = false;
            if (reference.cached_shape != nullptr && cached_reference_holds(reference)) {
                // A global's own writable data property, still there as the
                // cache found it when the name was resolved: SetMutableBinding
                // finds it (§9.1.1.2.5) and OrdinarySet writes its value.
                reference.environment->object()->cache_store(reference.slot, frame.top());
                stored = true;
            } else {
                stored = reference.kind == Reference::Kind::Local
                    ? write_local(reference.slot, reference.immutable, frame.top())
                    : put_value(reference, frame.top(), frame_context(frame));
            }
            if (!stored) {
                VM_FAIL;
            }
            frame.refs.pop_back();
            if (ins->op == Opcode::RefPut)
                frame.stack.pop_back();
            VM_NEXT;
        }
        VM_CASE(RefThis):
            frame.push(this_for_call(frame.refs.back()));
            VM_NEXT;
        VM_CASE(RefDrop):
            frame.refs.pop_back();
            VM_NEXT;
        VM_CASE(RefDelete): {
            Context const cx = frame_context(frame);
            std::optional<Value> const value = delete_reference(frame.refs.back(), cx);
            frame.refs.pop_back();
            if (!value) {
                VM_FAIL;
            }
            frame.push(*value);
            VM_NEXT;
        }
        VM_CASE(GetName): {
            // A name that can only be the global environment's goes through
            // its site's cache; any other is resolved by name.
            if (ins->site != no_site) {
                std::optional<Value> const value = get_global(feedback->property(ins->site), code.names[ins->a], frame.envs.back(), frame.strict, false);
                if (!value) {
                    VM_FAIL;
                }
                frame.push(*value);
                VM_NEXT;
            }
            Reference reference = resolve(code.names[ins->a], frame.envs.back());
            std::optional<Value> const value = get_value(reference, frame.strict);
            if (!value) {
                VM_FAIL;
            }
            frame.push(*value);
            VM_NEXT;
        }
        VM_CASE(TypeofName): {
            // §13.5.3: an unresolvable name is "undefined", not an error
            // (the cache's path answers empty for one).
            if (ins->site != no_site) {
                std::optional<Value> const value = get_global(feedback->property(ins->site), code.names[ins->a], frame.envs.back(), frame.strict, true);
                if (!value) {
                    VM_FAIL;
                }
                frame.push(Value::string(value->is_empty() ? well_known.undefined : self.type_of(*value)));
                VM_NEXT;
            }
            Reference reference = resolve(code.names[ins->a], frame.envs.back());
            if (reference.kind == Reference::Kind::Unresolvable) {
                frame.push(Value::string(well_known.undefined));
                VM_NEXT;
            }
            std::optional<Value> const value = get_value(reference, frame.strict);
            if (!value) {
                VM_FAIL;
            }
            frame.push(Value::string(self.type_of(*value)));
            VM_NEXT;
        }
        VM_CASE(GetMemberNamed): {
            // GetValue of base.name (§6.2.5.5): [[Get]] with the base as the
            // receiver, a primitive's through its wrapper's prototype, a
            // nullish one's TypeError naming the key. An object's read goes
            // through the site's cache: an own data property of a shared
            // shape is a compare and a load here, the rest out of the loop.
            Value const base = frame.top();
            if (ins->site != no_site && base.is_string()) {
                std::optional<Value> const found = get_named(&feedback->property(ins->site), base, code.names[ins->a]);
                if (!found) {
                    VM_FAIL;
                }
                frame.top() = *found;
                VM_NEXT;
            }
            if (ins->site != no_site && base.is_object()) {
                PropertySite& site = feedback->property(ins->site);
                Object const& object = *base.as_object();
                Shape const* const shape = object.shape();
                if (site.state == PropertySite::Monomorphic && site.first.shape == shape && site.first.kind == CacheKind::OwnData && !shape->is_dictionary()) {
                    ++ic_hits;
                    frame.top() = object.slot_value(site.first.slot);
                    VM_NEXT;
                }
                std::optional<Value> const cached = get_named(&site, base, code.names[ins->a]);
                if (!cached) {
                    VM_FAIL;
                }
                frame.top() = *cached;
                VM_NEXT;
            }
            std::optional<Value> const value = self.get(base, h.key(code.names[ins->a]));
            if (!value) {
                VM_FAIL;
            }
            frame.top() = *value;
            VM_NEXT;
        }
        // ---- member writes, with no reference made
        VM_CASE(PutMemberNamed):
        VM_CASE(PutMemberNamedKeep): {
            // PutValue (§6.2.5.6) of base.name: an object base is set at
            // once; any other (a primitive, or the TypeError of a nullish
            // one) the way a reference to it is put.
            Value const& base = frame.peek(1);
            Value const& value = frame.peek(0);
            if (base.is_object() && ins->site != no_site) {
                PropertySite& site = feedback->property(ins->site);
                Object& object = *base.as_object();
                Shape const* const shape = object.shape();
                if (site.state == PropertySite::Monomorphic && site.first.shape == shape && site.first.kind == CacheKind::OwnData && !shape->is_dictionary()) {
                    ++ic_hits;
                    object.cache_store(site.first.slot, value);
                } else if (!put_named(&site, base, code.names[ins->a], value, frame.strict)) {
                    VM_FAIL;
                }
            } else if (base.is_object()) {
                if (!self.set(base, h.key(code.names[ins->a]), value, frame.strict)) {
                    VM_FAIL;
                }
            } else if (!put_member_named_slow(frame, base, code.names[ins->a], value)) {
                VM_FAIL;
            }
            if (ins->op == Opcode::PutMemberNamedKeep)
                frame.peek(1) = value;
            else
                frame.stack.pop_back();
            frame.stack.pop_back();
            VM_NEXT;
        }
        VM_CASE(PutMember):
        VM_CASE(PutMemberKeep): {
            // PutValue of base[key], the key made a property key now, after
            // the value (§13.3.3 note): a primitive key at once (nothing to
            // observe), an object one where the reference would.
            Value const& base = frame.peek(2);
            Value const& key = frame.peek(1);
            Value const& value = frame.peek(0);
            if (ins->site != no_site)
                note_element(feedback->element(ins->site), base, key);
            if (base.is_object() && key.is_int32() && key.as_int32() >= 0 && put_element_fast(*base.as_object(), static_cast<std::uint32_t>(key.as_int32()), value)) {
                // An element written in place.
            } else if (base.is_object() && !key.is_object()) {
                std::optional<PropertyKey> const converted = self.to_property_key(key);
                if (!converted || !put_keyed(base, *converted, value, frame.strict)) {
                    VM_FAIL;
                }
            } else if (!put_member_slow(frame, base, key, value)) {
                VM_FAIL;
            }
            if (ins->op == Opcode::PutMemberKeep) {
                frame.peek(2) = value;
                frame.stack.pop_back();
                frame.stack.pop_back();
            } else {
                frame.stack.resize(frame.stack.size() - 3);
            }
            VM_NEXT;
        }
        VM_CASE(GetMemberUpdate):
            if (!get_member_update(frame))
                VM_FAIL;
            VM_NEXT;
        VM_CASE(GetMember): {
            // An array read at an int32 index inside the dense storage:
            // the element itself, which is what [[Get]] would answer. A
            // hole, an index past the storage and every other base take
            // the reference path.
            if (Value const& key = frame.peek(0); key.is_int32() && key.as_int32() >= 0) {
                Value const& base = frame.peek(1);
                if (base.is_object() && base.as_object()->class_id() == Object::Class::Array) {
                    auto const& elements = static_cast<ArrayObject const*>(base.as_object())->dense();
                    auto const index = static_cast<std::uint32_t>(key.as_int32());
                    if (index < elements.size() && !elements[index].is_empty()) {
                        if (ins->site != no_site) {
                            if (ElementSite& seen = feedback->element(ins->site); (seen.kinds & ElementDense) == 0)
                                seen.kinds |= ElementDense;
                        }
                        Value const element = elements[index];
                        frame.stack.pop_back();
                        frame.top() = element;
                        VM_NEXT;
                    }
                } else if (base.is_object() && base.as_object()->class_id() == Object::Class::TypedArray) {
                    // A typed array's element, or undefined past its end
                    // (or once its buffer is detached): TypedArrayGetElement
                    // with no key made and no look up the chain.
                    if (ins->site != no_site)
                        note_element(feedback->element(ins->site), base, key);
                    auto const& typed = static_cast<TypedArrayObject const&>(*base.as_object());
                    auto const index = static_cast<std::size_t>(key.as_int32());
                    Value const element = index < typed.length() ? typed.get_element(index) : Value::undefined();
                    frame.stack.pop_back();
                    frame.top() = element;
                    VM_NEXT;
                } else if (base.is_string() && static_cast<std::size_t>(key.as_int32()) < base.as_string()->length()) {
                    // A string's code unit (§10.4.3.5), as a one-unit string.
                    if (ins->site != no_site)
                        note_element(feedback->element(ins->site), base, key);
                    char16_t const unit = base.as_string()->view()[static_cast<std::size_t>(key.as_int32())];
                    Value const element = Value::string(h.unit_string(unit));
                    frame.stack.pop_back();
                    frame.top() = element;
                    VM_NEXT;
                }
            }
            if (ins->site != no_site)
                note_element(feedback->element(ins->site), frame.peek(1), frame.peek(0));
            // GetValue of base[key]: a primitive key made a property key at
            // once (nothing to observe), then [[Get]]; an object key waits
            // for the base's check, out of the loop.
            Value const key = frame.peek(0);
            if (key.is_object()) [[unlikely]] {
                if (!get_member_slow(frame))
                    VM_FAIL;
                VM_NEXT;
            }
            std::optional<PropertyKey> const converted = self.to_property_key(key);
            if (!converted) {
                VM_FAIL;
            }
            Value const base = frame.peek(1);
            std::optional<Value> const value = get_keyed(base, *converted);
            if (!value) {
                VM_FAIL;
            }
            frame.stack.pop_back();
            frame.top() = *value;
            VM_NEXT;
        }

        // ---- operators
        VM_CASE(Binary): {
            auto const op = static_cast<BinaryOp>(ins->a);
            Value const& left = frame.peek(1);
            Value const& right = frame.peek(0);
#ifdef SASHFOLD_VM_COUNTS
            if (executed != nullptr) [[unlikely]] {
                std::vector<std::uint64_t>& kinds = self.account_for_update().binary_kinds;
                if (kinds.size() < 32 * 3)
                    kinds.resize(32 * 3);
                ++kinds[ins->a % 32 * 3 + (left.is_int32() && right.is_int32() ? 0 : left.is_number() && right.is_number() ? 1 : 2)];
            }
#endif
            // Two numbers, which most operands are: answered here without
            // the conversions and the rooting the general path needs —
            // in int32 arithmetic when both are int32s and the answer is
            // exact there, else in doubles.
            if (left.is_int32() && right.is_int32()) {
                // Recorded once: a store at every run would cost more
                // than the operation it records.
                if (ins->site != no_site) {
                    if (std::uint8_t& seen = feedback->operands(ins->site); (seen & OperandInt32) == 0)
                        seen |= OperandInt32;
                }
                if (std::optional<Value> const fast = int32_binary(op, left.as_int32(), right.as_int32())) {
                    frame.stack.pop_back();
                    frame.top() = *fast;
                    VM_NEXT;
                }
            } else if (ins->site != no_site) {
                auto const kinds = static_cast<std::uint8_t>(operand_kind(left) | operand_kind(right));
                if (std::uint8_t& seen = feedback->operands(ins->site); (seen & kinds) != kinds)
                    seen |= kinds;
            }
            if (left.is_number() && right.is_number()) {
                if (std::optional<Value> const fast = number_binary(op, left.as_number(), right.as_number())) {
                    frame.stack.pop_back();
                    frame.top() = *fast;
                    VM_NEXT;
                }
            }
            std::optional<Value> const result = apply_binary(op, left, right);
            if (!result) {
                VM_FAIL;
            }
            frame.stack.pop_back();
            frame.top() = *result;
            VM_NEXT;
        }
        VM_CASE(Unary): {
            Value& operand = frame.top();
#ifdef SASHFOLD_VM_COUNTS
            if (executed != nullptr) [[unlikely]] {
                std::vector<std::uint64_t>& ops = self.account_for_update().unary_ops;
                if (ops.size() < 8)
                    ops.resize(8);
                ++ops[ins->a % 8];
            }
#endif
            switch (static_cast<UnaryOp>(ins->a)) {
            case UnaryOp::Not:
                operand = Value::boolean(!to_boolean(operand));
                break;
            case UnaryOp::Minus: {
                std::optional<Value> const numeric = self.to_numeric(operand);
                if (!numeric) {
                    VM_FAIL;
                }
                operand = numeric->is_bigint() ? self.bigint(numeric->as_bigint()->value().negated())
                                               : Value::number(-numeric->as_number());
                break;
            }
            case UnaryOp::Plus: {
                std::optional<double> const number = self.to_number(operand);
                if (!number) {
                    VM_FAIL;
                }
                operand = Value::number(*number);
                VM_NEXT;
            }
            case UnaryOp::BitwiseNot: {
                std::optional<Value> const numeric = self.to_numeric(operand);
                if (!numeric) {
                    VM_FAIL;
                }
                operand = numeric->is_bigint()
                    ? self.bigint(numeric->as_bigint()->value().bitwise_not())
                    : Value::int32(~Interpreter::double_to_int32(numeric->as_number()));
                VM_NEXT;
            }
            case UnaryOp::Typeof:
                operand = Value::string(self.type_of(operand));
                VM_NEXT;
            default:
                VM_NEXT;
            }
            VM_NEXT;
        }
        VM_CASE(ToNumeric): {
            if (frame.top().is_number()) {
                VM_NEXT; // a number is its own ToNumeric
            }
            std::optional<Value> const numeric = self.to_numeric(frame.top());
            if (!numeric) {
                VM_FAIL;
            }
            frame.top() = *numeric;
            VM_NEXT;
        }
        VM_CASE(Inc):
        VM_CASE(Dec): {
            // The operand is numeric already (ToNumeric went before).
            Value const& operand = frame.top();
            if (operand.is_bigint()) {
                BigInteger const one = BigInteger::from_int64(1);
                BigInteger const& old = operand.as_bigint()->value();
                frame.top() = self.bigint(ins->op == Opcode::Inc ? old + one : old - one);
            } else if (operand.is_int32() && operand.as_int32() != (ins->op == Opcode::Inc ? INT32_MAX : INT32_MIN)) {
                frame.top() = Value::int32(operand.as_int32() + (ins->op == Opcode::Inc ? 1 : -1));
            } else {
                frame.top() = Value::number(operand.as_number() + (ins->op == Opcode::Inc ? 1 : -1));
            }
            VM_NEXT;
        }
        VM_CASE(ToPropertyKey): {
            std::optional<PropertyKey> const key = self.to_property_key(frame.top());
            if (!key) {
                VM_FAIL;
            }
            frame.top() = key_to_value(h, *key);
            VM_NEXT;
        }
        VM_CASE(ToString): {
            std::optional<JsString*> const text = self.to_string(frame.top());
            if (!text) {
                VM_FAIL;
            }
            frame.top() = Value::string(*text);
            VM_NEXT;
        }
        VM_CASE(StringConcat): {
            if (frame.peek(1).as_string()->length() + frame.peek(0).as_string()->length() > h.max_string_length()) {
                self.throw_range_error("Invalid string length");
                VM_FAIL;
            }
            // Both halves are on the stack, rooted, through the allocation.
            JsString* joined = h.concat(frame.peek(1).as_string(), frame.peek(0).as_string());
            frame.stack.pop_back();
            frame.top() = Value::string(joined);
            VM_NEXT;
        }
        VM_CASE(PrivateIn): {
            Context const cx = frame_context(frame);
            std::optional<Value> const value = private_in(code.names[ins->a], frame.top(), cx);
            if (!value) {
                VM_FAIL;
            }
            frame.top() = *value;
            VM_NEXT;
        }
        VM_CASE(RequireObjectCoercible): {
            Value const& value = frame.top();
            if (value.is_nullish()) {
                self.throw_type_error("Cannot destructure '" + self.describe(value) + "' as it is " + (value.is_null() ? "null" : "undefined") + ".");
                VM_FAIL;
            }
            VM_NEXT;
        }
        VM_CASE(ThrowTypeErrorConst):
            self.throw_type_error(code.constants[ins->a].as_string()->to_utf8());
            VM_FAIL;

        // ---- control
        VM_CASE(Jump):
            frame.pc = ins->a;
            VM_NEXT;
        VM_CASE(JumpIfTrue):
            if (to_boolean(frame.pop()))
                frame.pc = ins->a;
            VM_NEXT;
        VM_CASE(JumpIfFalse):
            if (!to_boolean(frame.pop()))
                frame.pc = ins->a;
            VM_NEXT;
        VM_CASE(JumpIfTrueKeep):
            if (to_boolean(frame.top()))
                frame.pc = ins->a;
            VM_NEXT;
        VM_CASE(JumpIfFalseKeep):
            if (!to_boolean(frame.top()))
                frame.pc = ins->a;
            VM_NEXT;
        VM_CASE(JumpIfNullish):
            if (frame.pop().is_nullish())
                frame.pc = ins->a;
            VM_NEXT;
        VM_CASE(JumpIfNotNullishKeep):
            if (!frame.top().is_nullish())
                frame.pc = ins->a;
            VM_NEXT;
        VM_CASE(JumpIfNotUndefined):
            if (!frame.pop().is_undefined())
                frame.pc = ins->a;
            VM_NEXT;
        VM_CASE(JumpIfEmpty):
            if (frame.pop().is_empty())
                frame.pc = ins->a;
            VM_NEXT;
        VM_CASE(Switch): {
            Value const& token = frame.registers[ins->a];
            std::vector<std::uint32_t> const& table = code.jump_tables[ins->b];
            std::size_t const index = token.is_number() ? static_cast<std::size_t>(token.as_number()) : table.size();
            if (index >= table.size()) {
                self.throw_type_error("internal: a finally block was entered with no token");
                VM_FAIL;
            }
            frame.pc = table[index];
            VM_NEXT;
        }
        VM_CASE(JumpIfResumeNormal):
            if (frame.resume_kind == ResumeKind::Normal)
                frame.pc = ins->a;
            VM_NEXT;
        VM_CASE(JumpIfResumeReturn):
            if (frame.resume_kind == ResumeKind::Return)
                frame.pc = ins->a;
            VM_NEXT;
        VM_CASE(Return):
            return frame_return(frame, next);
        VM_CASE(Throw):
            self.throw_value(frame.pop());
            VM_FAIL;
        VM_CASE(Step):
            count_for_caller(frame);
            if (!tick())
                VM_FAIL;
            // A loop hot enough for machine code (tiered) goes on in it from
            // here: the frame handed back to vm_run, which enters the block's
            // code at the next instruction, made now if it was not yet.
            if constexpr (!SingleStep) {
                if (++code.hotness >= tier_up_at && !code.jit_refused) [[unlikely]] {
                    next = &frame;
                    return RunStatus::Switched;
                }
            }
            VM_NEXT;

        // ---- calls
        VM_CASE(Call):
        VM_CASE(CallEval): {
            std::size_t const argc = ins->a;
            std::size_t const size = frame.stack.size();
            Args const arguments(frame.stack.data() + size - argc, argc);
            if (ins->site != no_site)
                note_call(feedback->call(ins->site), frame.stack[size - argc - 2]);
            // A plain script function runs here, on a frame pushed above this
            // one: no C++ call, no second run loop; any other callee is called
            // the C++ way.
            if (ins->op == Opcode::Call) {
                InlineCall const called = inline_call(frame, ins->a, next);
                if (called == InlineCall::Entered)
                    return RunStatus::Switched;
                if (called == InlineCall::Threw || !call_out(frame, *ins)) {
                    VM_FAIL;
                }
                VM_NEXT;
            }
            std::optional<Value> const result = call_with(*ins, frame.stack[size - argc - 2], frame.stack[size - argc - 1], arguments,
                ins->op == Opcode::CallEval);
            if (!result) {
                VM_FAIL;
            }
            frame.stack.resize(size - argc - 2);
            frame.push(*result);
            VM_NEXT;
        }
        VM_CASE(CallArray):
        VM_CASE(CallEvalArray): {
            std::size_t const size = frame.stack.size();
            std::vector<Value> const arguments = array_arguments(frame.stack[size - 1]);
            std::optional<Value> const result = call_with(*ins, frame.stack[size - 3], frame.stack[size - 2], arguments,
                ins->op == Opcode::CallEvalArray);
            if (!result) {
                VM_FAIL;
            }
            frame.stack.resize(size - 3);
            frame.push(*result);
            VM_NEXT;
        }
        VM_CASE(New):
        VM_CASE(NewArray): {
            std::size_t const size = frame.stack.size();
            std::vector<Value> spread_arguments;
            Args arguments;
            std::size_t consumed = 0;
            if (ins->op == Opcode::NewArray) {
                spread_arguments = array_arguments(frame.stack[size - 1]);
                arguments = spread_arguments;
                consumed = 2;
            } else {
                arguments = Args(frame.stack.data() + size - ins->a, ins->a);
                consumed = ins->a + 1;
            }
            Value const& constructor = frame.stack[size - consumed];
            if (ins->site != no_site)
                note_call(feedback->call(ins->site), constructor);
            if (!Interpreter::is_constructor(constructor)) {
                Context const cx = frame_context(frame);
                self.throw_type_error(expression_text(code.nodes[ins->b], cx) + " is not a constructor");
                VM_FAIL;
            }
            std::optional<Value> const result = self.construct(constructor, arguments);
            if (!result) {
                VM_FAIL;
            }
            frame.stack.resize(size - consumed);
            frame.push(*result);
            VM_NEXT;
        }
        VM_CASE(SuperCall):
        VM_CASE(SuperCallArray): {
            std::size_t const size = frame.stack.size();
            std::vector<Value> spread_arguments;
            Args arguments;
            std::size_t consumed = 0;
            if (ins->op == Opcode::SuperCallArray) {
                spread_arguments = array_arguments(frame.stack[size - 1]);
                arguments = spread_arguments;
                consumed = 1;
            } else {
                arguments = Args(frame.stack.data() + size - ins->a, ins->a);
                consumed = ins->a;
            }
            std::optional<Value> result;
            if (code.slots && frame.function != nullptr && !frame.function->node().is_arrow && frame.function_env == nullptr) {
                // A derived constructor with no environment of its own
                // keeps `this` on its frame: super() binds it there
                // (§13.3.7.1 steps 6–7 with the frame as the this binding).
                result = super_construct(*frame.function, frame.new_target, arguments);
                if (result && !frame.this_value.is_empty()) {
                    self.throw_reference_error("Super constructor may only be called once");
                    result.reset();
                }
                if (result) {
                    frame.this_value = *result;
                    if (!initialize_instance_elements(*result->as_object(), *frame.function))
                        result.reset();
                }
            } else {
                Context cx = frame_context(frame);
                result = super_call(cx, arguments);
            }
            if (!result) {
                VM_FAIL;
            }
            frame.stack.resize(size - consumed);
            frame.push(*result);
            VM_NEXT;
        }

        // ---- literals
        VM_CASE(NewArrayLiteral): {
            auto* array = static_cast<ArrayObject*>(self.new_array());
            if (ins->a != 0)
                array->reserve_elements(ins->a);
            frame.push(Value::object(array));
            VM_NEXT;
        }
        VM_CASE(ArrayPush): {
            auto* array = static_cast<ArrayObject*>(frame.peek(1).as_object());
            array->push(frame.top());
            frame.stack.pop_back();
            VM_NEXT;
        }
        VM_CASE(ArrayHole): {
            auto* array = static_cast<ArrayObject*>(frame.top().as_object());
            array->set_length(array->length() + 1);
            VM_NEXT;
        }
        VM_CASE(ArraySpread): {
            // §13.2.4.1: the iterable's values, each an element of its own.
            std::optional<std::vector<Value>> const values = self.iterable_to_list(frame.top());
            if (!values) {
                VM_FAIL;
            }
            frame.stack.pop_back();
            auto* array = static_cast<ArrayObject*>(frame.top().as_object());
            for (Value const& value : *values)
                array->push(value);
            VM_NEXT;
        }
        VM_CASE(NewObject): {
            // (A literal's properties have room in the object itself.)
            Object* object = self.new_object(nullptr, ins->a != 0 ? ins->a : Object::usual_inline_slots);
            if (ins->a > Object::most_inline_slots)
                object->reserve_properties(ins->a);
            frame.push(Value::object(object));
            VM_NEXT;
        }
        VM_CASE(SetPrototype): {
            Value const value = frame.pop();
            Object* object = frame.top().as_object();
            if (value.is_object())
                object->set_prototype(value.as_object());
            else if (value.is_null())
                object->set_prototype(nullptr);
            VM_NEXT;
        }
        VM_CASE(CopyDataProperties): {
            Object* target = frame.peek(1).as_object();
            if (!copy_data_properties(*target, frame.top(), {})) {
                VM_FAIL;
            }
            frame.stack.pop_back();
            VM_NEXT;
        }
        VM_CASE(CopyDataPropertiesExcluding): {
            auto* taken = static_cast<ArrayObject*>(frame.registers[ins->a].as_object());
            std::vector<PropertyKey> excluded;
            for (std::uint32_t i = 0; i < taken->length(); ++i)
                excluded.push_back(key_from_value(h, taken->element(i)));
            Object* target = frame.peek(1).as_object();
            if (!copy_data_properties(*target, frame.top(), excluded)) {
                VM_FAIL;
            }
            frame.stack.pop_back();
            VM_NEXT;
        }
        VM_CASE(DefinePropertyNamed): {
            Object* object = frame.peek(1).as_object();
            JsString* const name = code.names[ins->a];
            if (!define_named_hit(*object, name, frame.top())) {
                PropertyKey const key = h.key(name);
                Shape* const before = object->shape();
                if (!self.create_data_property(*object, key, frame.top())) {
                    VM_FAIL;
                }
                note_define(*object, before, name, key);
            }
            frame.stack.pop_back();
            VM_NEXT;
        }
        VM_CASE(DefinePropertyDyn): {
            Object* object = frame.peek(2).as_object();
            PropertyKey const key = key_from_value(h, frame.peek(1));
            if (!self.create_data_property(*object, key, frame.top())) {
                VM_FAIL;
            }
            frame.stack.pop_back();
            frame.stack.pop_back();
            VM_NEXT;
        }
        VM_CASE(DefineMethod):
        VM_CASE(DefineMethodDyn): {
            // A method shorthand (§15.4.5): named after its key, with the
            // object as its home for `super.x`.
            bool const dynamic = ins->op == Opcode::DefineMethodDyn;
            Object* object = dynamic ? frame.peek(1).as_object() : frame.top().as_object();
            PropertyKey const key = dynamic ? key_from_value(h, frame.top()) : h.key(code.names[ins->b]);
            Context cx = frame_context(frame);
            std::optional<Value> const value = make_closure(*code.functions[ins->a], cx, &key);
            if (!value) {
                VM_FAIL;
            }
            Roots const roots(self);
            self.root(*value);
            static_cast<ScriptFunction*>(value->as_object())->set_home_object(object);
            if (!self.create_data_property(*object, key, *value)) {
                VM_FAIL;
            }
            if (dynamic)
                frame.stack.pop_back();
            VM_NEXT;
        }
        VM_CASE(DefineAccessor):
        VM_CASE(DefineAccessorDyn): {
            // A getter or setter joins an existing accessor's other half.
            bool const dynamic = ins->op == Opcode::DefineAccessorDyn;
            bool const is_setter = (ins->flags & 1) != 0;
            Object* object = dynamic ? frame.peek(1).as_object() : frame.top().as_object();
            PropertyKey const key = dynamic ? key_from_value(h, frame.top()) : h.key(code.names[ins->b]);
            Heap::NoCollect const no_collect(h);
            ScriptFunction* accessor = self.new_script_function(*code.functions[ins->a], frame.envs.back(), frame.private_environment);
            accessor->set_home_object(object);
            set_function_name(*accessor, key, is_setter ? "set" : "get");
            Object* getter = nullptr;
            Object* setter = nullptr;
            if (PropertyRef const existing = object->find_own(key); existing && existing->accessor) {
                getter = existing->getter;
                setter = existing->setter;
            }
            (is_setter ? setter : getter) = accessor;
            object->put_accessor(key, getter, setter, Enumerable | Configurable);
            if (dynamic)
                frame.stack.pop_back();
            VM_NEXT;
        }
        VM_CASE(NewRegExp): {
            std::optional<Value> const value = evaluate_regexp(*code.regexps[ins->a]);
            if (!value) {
                VM_FAIL;
            }
            frame.push(*value);
            VM_NEXT;
        }
        VM_CASE(TemplateObject): {
            std::optional<Object*> const site = template_object(*code.templates[ins->a]);
            if (!site) {
                VM_FAIL;
            }
            frame.push(Value::object(*site));
            VM_NEXT;
        }
        VM_CASE(MakeClosure):
        VM_CASE(MakeClosureNamedDyn): {
            bool const dynamic = ins->op == Opcode::MakeClosureNamedDyn;
            PropertyKey key;
            PropertyKey const* name_key = nullptr;
            if (dynamic) {
                key = key_from_value(h, frame.top());
                name_key = &key;
            } else if (ins->b != None) {
                key = h.key(code.names[ins->b]);
                name_key = &key;
            }
            Context cx = frame_context(frame);
            std::optional<Value> const value = make_closure(*code.functions[ins->a], cx, name_key, (ins->flags & 1) == 0);
            if (!value) {
                VM_FAIL;
            }
            if (dynamic)
                frame.stack.pop_back();
            frame.push(*value);
            VM_NEXT;
        }
        VM_CASE(LoadFieldKey):
            frame.push(frame.field_key);
            VM_NEXT;
        VM_CASE(ClassScope):
        VM_CASE(ClassScopeNamedDyn): {
            if (!env_room()) {
                VM_FAIL;
            }
            // The class's scope goes on the frame: its environment is the
            // lexical one until ClassFinish, its body strict.
            bool const dynamic = ins->op == Opcode::ClassScopeNamedDyn;
            PropertyKey key;
            PropertyKey const* name_key = nullptr;
            if (dynamic) {
                key = key_from_value(h, frame.top());
                name_key = &key;
            } else if (ins->b != None) {
                key = h.key(code.names[ins->b]);
                name_key = &key;
            }
            ClassBuilder* builder
                = class_scope(*code.classes[ins->a], frame.envs.back(), frame.private_environment, frame.strict, name_key, (ins->flags & 1) == 0);
            if (dynamic)
                frame.stack.pop_back();
            frame.builders.push_back(builder);
            frame.envs.push_back(builder->class_env);
            frame.strict = true;
            VM_NEXT;
        }
        VM_CASE(ClassBegin):
        VM_CASE(ClassBeginHeritage): {
            ClassBuilder& builder = *frame.builders.back();
            Value heritage;
            if (ins->op == Opcode::ClassBeginHeritage)
                heritage = frame.pop();
            if (!class_begin(builder, ins->op == Opcode::ClassBeginHeritage ? &heritage : nullptr)) {
                VM_FAIL;
            }
            frame.private_environment = builder.private_env; // the class's names, for its keys and bodies
            VM_NEXT;
        }
        VM_CASE(ClassElement):
        VM_CASE(ClassElementKeyed): {
            ClassBuilder& builder = *frame.builders.back();
            Value key_value;
            if (ins->op == Opcode::ClassElementKeyed)
                key_value = frame.pop();
            if (!class_element(builder, ins->a, ins->op == Opcode::ClassElementKeyed ? &key_value : nullptr))
                VM_FAIL;
            VM_NEXT;
        }
        VM_CASE(ClassFinish): {
            ClassBuilder& builder = *frame.builders.back();
            std::optional<Value> const value = class_finish(builder);
            frame.envs.pop_back();
            frame.private_environment = builder.outer_private;
            frame.strict = builder.saved_strict;
            frame.builders.pop_back();
            if (!value) {
                VM_FAIL;
            }
            frame.push(*value);
            VM_NEXT;
        }
        VM_CASE(AppendToReg): {
            auto* array = static_cast<ArrayObject*>(frame.registers[ins->a].as_object());
            array->push(frame.top());
            frame.stack.pop_back();
            VM_NEXT;
        }

        // ---- iteration
        VM_CASE(GetIterator):
        VM_CASE(GetAsyncIterator): {
            // A plain array a for-of or a pattern is about to walk stays as
            // it is: no iterator is made, and Empty in the next method's
            // place says so to the steps and the close that follow.
            if ((ins->flags & 1) != 0 && iterates_as_plain_array(frame.top())) {
                frame.push(Value::empty());
                VM_NEXT;
            }
            if ((ins->flags & 1) != 0) {
                // Something else is walked here (a Map's values, a string,
                // a generator): said to the optimizing compiler, which
                // then leaves this walk's steps to the baseline rather
                // than write them for a plain array.
                if (!code.exit_flags)
                    code.exit_flags = std::make_unique<std::uint8_t[]>(code.code.size());
                code.exit_flags[static_cast<std::size_t>(ins - code.code.data())] |= ExitLeft;
            }
            std::optional<IteratorRecord> const record
                = ins->op == Opcode::GetIterator ? self.get_iterator(frame.top()) : self.get_async_iterator(frame.top());
            if (!record) {
                VM_FAIL;
            }
            frame.top() = record->iterator;
            frame.push(record->next_method);
            VM_NEXT;
        }
        VM_CASE(IteratorNextCall): {
            // The async protocol's step: next() called, its answer pushed
            // for the Await that follows; the object check comes after.
            std::optional<Value> const result = self.call(frame.registers[ins->a + 1], frame.registers[ins->a], {});
            if (!result) {
                VM_FAIL;
            }
            frame.push(*result);
            VM_NEXT;
        }
        VM_CASE(IteratorReturnCall):
        VM_CASE(IteratorReturnCallQuiet): {
            // AsyncIteratorClose's first half: return() called when there
            // is one, its answer pushed for an Await; Empty when there is
            // none. The quiet form runs under a pending throw, which wins
            // over anything return() does.
            Value const iterator = frame.registers[ins->a];
            bool const quiet = ins->op == Opcode::IteratorReturnCallQuiet;
            Value pending;
            if (quiet)
                pending = frame.top();
            std::optional<Value> const method = self.get_method(iterator, self.key("return"));
            std::optional<Value> result;
            if (method && !method->is_undefined())
                result = self.call(*method, iterator, {});
            if ((!method || (!method->is_undefined() && !result))) {
                if (!quiet || self.m_terminated) {
                    VM_FAIL;
                }
                self.take_exception();
                frame.push(Value::empty());
                VM_NEXT;
            }
            frame.push(method->is_undefined() ? Value::empty() : *result);
            VM_NEXT;
        }
        VM_CASE(RequireIterResult): {
            if (!frame.top().is_object()) {
                self.throw_type_error("Iterator result " + self.describe(frame.top()) + " is not an object");
                VM_FAIL;
            }
            VM_NEXT;
        }
        VM_CASE(IteratorNext): {
            std::optional<Value> const result = self.call(frame.registers[ins->a + 1], frame.registers[ins->a], {});
            if (!result) {
                VM_FAIL;
            }
            if (!result->is_object()) {
                self.throw_type_error("Iterator result " + self.describe(*result) + " is not an object");
                VM_FAIL;
            }
            frame.push(*result);
            VM_NEXT;
        }
        VM_CASE(ForOfNext): {
            // A for-of's step in one: next() called, its answer checked and
            // read — done first, then the value — or, for a plain array
            // walked in place, its next element.
            std::uint32_t const reg = ins->b;
            if (frame.registers[reg + 1].is_empty()) {
                Value out;
                std::optional<bool> const stepped = array_walk_step(frame, reg, out);
                if (!stepped) {
                    VM_FAIL;
                }
                if (*stepped)
                    frame.push(out);
                else
                    frame.pc = ins->a;
                VM_NEXT;
            }
            std::optional<Value> const result = self.call(frame.registers[reg + 1], frame.registers[reg], {});
            if (!result) {
                VM_FAIL;
            }
            if (!result->is_object()) {
                self.throw_type_error("Iterator result " + self.describe(*result) + " is not an object");
                VM_FAIL;
            }
            // On the stack while its two fields are read, as the separate
            // instructions kept it: a getter may collect.
            frame.push(*result);
            std::optional<Value> const done = iter_result_field(frame.top(), well_known.done);
            if (!done) {
                VM_FAIL;
            }
            if (to_boolean(*done)) {
                frame.stack.pop_back();
                frame.pc = ins->a;
                VM_NEXT;
            }
            std::optional<Value> const value = iter_result_field(frame.top(), well_known.value);
            if (!value) {
                VM_FAIL;
            }
            frame.top() = *value;
            VM_NEXT;
        }
        VM_CASE(IteratorResultDone): {
            std::optional<Value> const done = iter_result_field(frame.top(), well_known.done);
            if (!done) {
                VM_FAIL;
            }
            frame.top() = Value::boolean(to_boolean(*done));
            VM_NEXT;
        }
        VM_CASE(IteratorResultValue): {
            std::optional<Value> const value = iter_result_field(frame.top(), well_known.value);
            if (!value) {
                VM_FAIL;
            }
            frame.top() = *value;
            VM_NEXT;
        }
        VM_CASE(IteratorStep): {
            // IteratorStepValue for a pattern: undefined once the iterator
            // is done; the iterator's own throw marks it done unclosed.
            if (iterator_done(ins->a)) {
                frame.push(Value::undefined());
                VM_NEXT;
            }
            Value out;
            if (frame.registers[ins->a + 1].is_empty()) {
                // A plain array walked in place (GetIterator's flag).
                std::optional<bool> const stepped = array_walk_step(frame, ins->a, out);
                if (!stepped) {
                    VM_FAIL;
                }
                frame.push(*stepped ? out : Value::undefined());
                VM_NEXT;
            }
            IteratorRecord record = iterator_record(ins->a);
            std::optional<bool> const stepped = self.iterator_step(record, out);
            if (!stepped) {
                frame.registers[ins->a + 2] = Value::boolean(true);
                VM_FAIL;
            }
            if (!*stepped) {
                frame.registers[ins->a + 2] = Value::boolean(true);
                frame.push(Value::undefined());
                VM_NEXT;
            }
            frame.push(out);
            VM_NEXT;
        }
        VM_CASE(IteratorRestArray): {
            ArrayObject* rest = self.new_array();
            Roots const roots(self);
            self.root(Value::object(rest));
            while (!iterator_done(ins->a)) {
                Value out;
                std::optional<bool> stepped;
                if (frame.registers[ins->a + 1].is_empty()) {
                    stepped = array_walk_step(frame, ins->a, out);
                } else {
                    IteratorRecord record = iterator_record(ins->a);
                    stepped = self.iterator_step(record, out);
                    if (!stepped || !*stepped)
                        frame.registers[ins->a + 2] = Value::boolean(true);
                }
                if (!stepped) {
                    VM_FAIL;
                }
                if (!*stepped)
                    break;
                rest->push(out);
            }
            frame.push(Value::object(rest));
            VM_NEXT;
        }
        VM_CASE(IteratorClose): {
            // IteratorClose on a normal exit: return() runs, and its own
            // failure is the outcome.
            if (iterator_done(ins->a)) {
                VM_NEXT;
            }
            if (frame.registers[ins->a + 1].is_empty()) {
                if (!array_walk_close(frame, ins->a, false))
                    VM_FAIL;
                VM_NEXT;
            }
            IteratorRecord const record = iterator_record(ins->a);
            if (!self.iterator_close(record, false))
                VM_FAIL;
            VM_NEXT;
        }
        VM_CASE(IteratorCloseThrowing): {
            // IteratorClose with a throw pending — the thrown value is on the
            // stack for the Throw that follows; it stays the outcome whatever
            // return() does.
            if (iterator_done(ins->a)) {
                VM_NEXT;
            }
            if (frame.registers[ins->a + 1].is_empty()) {
                // A plain array walked in place has nothing to close while
                // array iteration is as it was born.
                if (!array_iteration_pristine(realm())) {
                    self.throw_value(frame.top());
                    array_walk_close(frame, ins->a, true);
                    self.throw_value(frame.top());
                }
                VM_NEXT;
            }
            self.throw_value(frame.top());
            IteratorRecord const record = iterator_record(ins->a);
            self.iterator_close(record, true);
            self.throw_value(frame.top());
            VM_NEXT;
        }
        VM_CASE(ForInStart): {
            // §14.7.5.6 enumerate: nothing to walk for null or undefined.
            Value const& subject = frame.top();
            Object* object = nullptr;
            if (!subject.is_nullish()) {
                std::optional<Object*> const boxed = self.to_object(subject);
                if (!boxed) {
                    VM_FAIL;
                }
                object = *boxed;
            }
            Roots const roots(self);
            if (object)
                self.root(Value::object(object));
            auto* enumerator = h.allocate<ForInIteratorObject>(object);
            frame.top() = Value::object(enumerator);
            if (!enumerator_load(enumerator->enumerator()))
                VM_FAIL;
            VM_NEXT;
        }
        VM_CASE(ForInNext): {
            auto* enumerator = static_cast<ForInIteratorObject*>(frame.registers[ins->a].as_object());
            JsString* key = enumerator_next(enumerator->enumerator());
            if (key == nullptr && self.has_exception()) {
                VM_FAIL;
            }
            frame.push(key ? Value::string(key) : Value::empty());
            VM_NEXT;
        }

        // ---- suspension
        VM_CASE(Yield):
            frame.result = frame.pop();
            frame.result_is_iter_result = (ins->flags & 1) != 0;
            frame.resume_pending = true;
            return RunStatus::Yielded;
        VM_CASE(Await):
            frame.result = frame.pop();
            frame.resume_pending = true;
            return RunStatus::Awaiting;

        // ---- modules
        VM_CASE(ImportCall): {
            // The specifier sits below the options; both stay on the
            // stack — and so traced — until the promise replaces them.
            Value const specifier = frame.peek(1);
            Value const options = frame.peek(0);
            std::optional<Value> const promise = self.perform_import_call(frame.program, specifier, options);
            if (!promise) {
                VM_FAIL;
            }
            frame.pop();
            frame.top() = *promise;
            VM_NEXT;
        }
        VM_CASE(ImportMeta): {
            std::optional<Value> const meta = self.import_meta_for(frame.program);
            if (!meta) {
                VM_FAIL;
            }
            frame.push(*meta);
            VM_NEXT;
        }
        VM_CASE(Nop):
            VM_NEXT;
        }
        VM_NEXT;
    vm_fail:
        if (!vm_unwind(frame))
            return RunStatus::Threw;
        if constexpr (SingleStep)
            return RunStatus::Stepped; // at the handler
    }
#undef VM_CASE
#undef VM_NEXT
#undef VM_FAIL
}
#if SASHFOLD_VM_THREADED
#pragma GCC diagnostic pop
#endif

RunStatus Interpreter::Impl::vm_run_frame(Frame& frame, Frame*& next, std::uint64_t* executed)
{
    return vm_run_frame_impl<false>(frame, next, executed);
}

// ---- a plain array walked in place (Evaluator.h) ---------------------------

bool Interpreter::Impl::array_iteration_pristine(RealmRecord& in_realm)
{
    RealmRecord::ArrayIteration& state = in_realm.array_iteration;
    Intrinsics const& i = in_realm.intrinsics;
    Heap& h = heap();
    if (state.known && state.epoch == h.prototype_epoch()) {
        return state.pristine && i.array_prototype->slot_value(state.values_slot) == Value::object(state.values)
            && i.array_iterator_prototype->slot_value(state.next_slot) == Value::object(state.next);
    }
    state.known = true;
    state.pristine = false;
    Object* const array_prototype = i.array_prototype;
    Object* const iterator_prototype = i.array_iterator_prototype;
    if (array_prototype != nullptr && iterator_prototype != nullptr) {
        PropertyKey const iterator_key = PropertyKey::symbol(self.atoms().symbol_iterator);
        PropertyKey const next_key = PropertyKey::atom(self.atoms().next);
        PropertyKey const return_key = self.key("return");
        // From here on a prototype that gains, loses or reconfigures one of
        // the three moves the epoch — each object asked here being marked
        // as the prototype it is.
        h.note_cached_key(iterator_key);
        h.note_cached_key(next_key);
        h.note_cached_key(return_key);
        array_prototype->become_prototype();
        // An array iterator's chain, up which a `return` is looked for when
        // a walk ends early: ordinary objects, none with one.
        bool plain_chain = true;
        int links = 0;
        for (Object* link = iterator_prototype; link != nullptr && plain_chain; link = link->prototype()) {
            link->become_prototype();
            plain_chain = ++links <= 8 && link->class_id() == Object::Class::Object && !link->find_own(return_key);
        }
        auto const built_in = [](PropertyRef const& property, Function::Builtin which) {
            return property && !property->accessor && property->value.is_object()
                && property->value.as_object()->class_id() == Object::Class::Function
                && static_cast<Function const*>(property->value.as_object())->builtin() == which;
        };
        PropertyRef const values = array_prototype->find_own(iterator_key);
        PropertyRef const next = iterator_prototype->find_own(next_key);
        ShapeEntry const* const values_entry = array_prototype->shape()->find(iterator_key);
        ShapeEntry const* const next_entry = iterator_prototype->shape()->find(next_key);
        if (plain_chain && values_entry != nullptr && next_entry != nullptr && built_in(values, Function::Builtin::ArrayValues)
            && built_in(next, Function::Builtin::ArrayIteratorNext)) {
            state.pristine = true;
            state.values_slot = values_entry->slot;
            state.next_slot = next_entry->slot;
            state.values = values->value.as_object();
            state.next = next->value.as_object();
        }
    }
    // Taken last: asking may itself have moved it (a native made at its
    // first look, an object marked as a prototype).
    state.epoch = h.prototype_epoch();
    return state.pristine;
}

bool Interpreter::Impl::iterates_as_plain_array(Value const& value)
{
    if (!value.is_object())
        return false;
    Object const& object = *value.as_object();
    if (object.class_id() != Object::Class::Array)
        return false;
    RealmRecord& current = realm();
    Shape const* const shape = object.shape();
    if (shape->is_dictionary() || shape->count() != 0 || shape->prototype() != current.intrinsics.array_prototype)
        return false;
    return array_iteration_pristine(current);
}

std::optional<bool> Interpreter::Impl::array_walk_step(Frame& frame, std::uint32_t reg, Value& out)
{
    // %ArrayIteratorPrototype%.next's own step (§23.1.5.2.1) for a values
    // walk of an array: its length read now, then the element.
    Value& place = frame.registers[reg + 2];
    auto& array = static_cast<ArrayObject&>(*frame.registers[reg].as_object());
    std::uint32_t const index = place.is_int32() ? static_cast<std::uint32_t>(place.as_int32())
        : place.is_number()                      ? static_cast<std::uint32_t>(place.as_number())
                                                 : 0;
    if (index >= array.length()) {
        place = Value::boolean(true);
        return false;
    }
    place = Value::number(static_cast<double>(index) + 1);
    Value const element = array.element(index);
    if (!element.is_empty()) [[likely]] {
        out = element;
        return true;
    }
    // A hole, or an element that is an accessor: read as Get reads it, up
    // the chain, which may run a getter. Its throw is the iterator's own,
    // which leaves the walk over and unclosed.
    std::optional<Value> const read = array.get(self, PropertyKey::index(index), frame.registers[reg]);
    if (!read) {
        place = Value::boolean(true);
        return std::nullopt;
    }
    out = *read;
    return true;
}

bool Interpreter::Impl::array_walk_close(Frame& frame, std::uint32_t reg, bool throwing)
{
    if (array_iteration_pristine(realm()))
        return true;
    // Something changed while the walk ran: the iterator it stood for, at
    // the walk's place, closed the long way.
    Value const& place = frame.registers[reg + 2];
    double const index = place.is_number() ? place.as_number() : 0;
    Roots const roots(self);
    auto* const iterator = heap().allocate<ArrayIteratorObject>(realm().intrinsics.array_iterator_prototype, frame.registers[reg].as_object(),
        ArrayIteratorObject::Kind::Values);
    iterator->set_next_index(index);
    IteratorRecord record;
    record.iterator = Value::object(iterator);
    record.next_method = Value::undefined();
    record.done = false;
    self.root(record.iterator);
    return self.iterator_close(record, throwing);
}

RunStatus Interpreter::Impl::vm_step(Frame& frame, Frame*& next)
{
#ifdef SASHFOLD_VM_COUNTS
    // In the counting build an instruction the machine code hands to the
    // step is counted like one the loop ran, so a profile taken with the
    // machine code on lists what the code has no template for.
    if (self.vm_profiling()) {
        std::vector<std::uint64_t>& counts = self.account_for_update().executed;
        if (counts.size() < opcode_count)
            counts.resize(opcode_count);
        return vm_run_frame_impl<true>(frame, next, counts.data());
    }
#endif
    return vm_run_frame_impl<true>(frame, next, nullptr);
}

namespace {

// The machine code's way to an instruction it has no template for, or
// whose fast path missed.
std::uint32_t machine_step(void* interpreter, Frame* frame, Frame** next)
{
    return static_cast<std::uint32_t>(static_cast<Interpreter::Impl*>(interpreter)->vm_step(*frame, *next));
}

// Its way to a global name's value through the site's answer.
std::uint64_t machine_global(void* interpreter, PropertySite* site, JsString* name)
{
    return static_cast<Interpreter::Impl*>(interpreter)->global_hit(*site, name).bits();
}

// Its Call and Return: the run loop's inline call and its return, and a
// call the C++ way, T0's own, with a throw unwound as T0's Call unwinds it.
std::uint32_t machine_call(void* interpreter, Frame* frame, Frame** next, Instruction const* call)
{
    auto& impl = *static_cast<Interpreter::Impl*>(interpreter);
    if (call->site != no_site)
        note_call(impl.feedback_for(*frame->code)->call(call->site), frame->stack[frame->stack.size() - call->a - 2]);
    switch (impl.inline_call(*frame, call->a, *next)) {
    case Interpreter::Impl::InlineCall::Entered:
        return static_cast<std::uint32_t>(RunStatus::Switched);
    case Interpreter::Impl::InlineCall::Threw:
        return static_cast<std::uint32_t>(impl.vm_unwind(*frame) ? RunStatus::Stepped : RunStatus::Threw);
    case Interpreter::Impl::InlineCall::Declined:
        break;
    }
    if (!impl.call_out(*frame, *call))
        return static_cast<std::uint32_t>(impl.vm_unwind(*frame) ? RunStatus::Stepped : RunStatus::Threw);
    return static_cast<std::uint32_t>(RunStatus::Stepped);
}

// Its own call and that call's return (jit::Helpers::enter and leave).
Frame* machine_enter(void* interpreter, Frame* frame, Instruction const* call)
{
    auto& impl = *static_cast<Interpreter::Impl*>(interpreter);
    Frame* const callee = impl.enter_plain_call(*frame, *call);
    if (callee != nullptr) {
        if (call->site != no_site)
            note_call(impl.feedback_for(*frame->code)->call(call->site), frame->stack[frame->stack.size() - call->a - 2]);
        // From its next call on the code enters this function itself, once
        // its body has machine code with an entry for that.
        if (callee->code->jit && callee->code->jit->call_entry != nullptr && callee->function->call_entry() == nullptr)
            callee->function->set_call_entry(callee->code->jit->call_entry);
        // A call made this way counts toward optimized code like any other.
        if (CodeBlock const& entered = *callee->code; entered.jit && entered.tier.optimized_entry == nullptr && entered.tier.countdown > 0 && --entered.tier.countdown == 0)
            impl.optimize(entered, callee->function);
    }
    return callee;
}

Frame* machine_leave(void* interpreter, Frame* frame)
{
    return static_cast<Interpreter::Impl*>(interpreter)->leave_call(*frame);
}

std::uint32_t machine_return(void* interpreter, Frame* frame, Frame** next)
{
    return static_cast<std::uint32_t>(static_cast<Interpreter::Impl*>(interpreter)->frame_return(*frame, *next));
}

// And to a named read's.
std::uint64_t machine_named(void* interpreter, PropertySite* site, Value const* base, JsString* name)
{
    return static_cast<Interpreter::Impl*>(interpreter)->named_hit(*site, *base, name).bits();
}

// For code about to be written: the realm's String.prototype and where it
// keeps the data property `name`, or null when it has none. From here on a
// change to that property moves the prototype epoch, which is `epoch` now.
void* machine_string_member(void* interpreter, void const* name, std::uint32_t* slot, std::uint32_t* epoch)
{
    auto& impl = *static_cast<Interpreter::Impl*>(interpreter);
    Heap& heap = impl.heap();
    PropertyKey const key = heap.key(const_cast<JsString*>(static_cast<JsString const*>(name)));
    Object* const prototype = impl.self.intrinsics().string_prototype;
    if (key.is_index() || prototype == nullptr)
        return nullptr;
    ShapeEntry const* const entry = prototype->shape()->find(key);
    if (entry == nullptr || entry->accessor)
        return nullptr;
    prototype->become_prototype();
    heap.note_cached_key(key);
    *slot = prototype->shape()->find(key)->slot;
    *epoch = heap.prototype_epoch();
    return prototype;
}

// Its way to a read and a write by a computed key that nothing else sees.
std::uint64_t machine_keyed(void* interpreter, ElementSite* site, Value const* operands)
{
    return static_cast<Interpreter::Impl*>(interpreter)->keyed_hit(site, operands).bits();
}

std::uint32_t machine_keyed_store(void* interpreter, ElementSite* site, Value* operands)
{
    return static_cast<Interpreter::Impl*>(interpreter)->keyed_store_hit(site, operands) ? 1u : 0u;
}

// What it asks, and has made, with the frame's top written back first.
std::uint32_t machine_plain_iteration(void* interpreter, Value const* value)
{
    return static_cast<Interpreter::Impl*>(interpreter)->iterates_as_plain_array(*value) ? 1u : 0u;
}

std::uint32_t machine_walk_pristine(void* interpreter)
{
    auto& impl = *static_cast<Interpreter::Impl*>(interpreter);
    return impl.array_iteration_pristine(impl.realm()) ? 1u : 0u;
}

std::uint64_t machine_new_array(void* interpreter, std::uint32_t capacity)
{
    auto* const array = static_cast<ArrayObject*>(static_cast<Interpreter::Impl*>(interpreter)->self.new_array());
    if (capacity != 0)
        array->reserve_elements(capacity);
    return Value::object(array).bits();
}

std::uint64_t machine_new_object(void* interpreter, std::uint32_t capacity)
{
    Object* const object = static_cast<Interpreter::Impl*>(interpreter)->self.new_object(nullptr, capacity != 0 ? capacity : Object::usual_inline_slots);
    if (capacity > Object::most_inline_slots)
        object->reserve_properties(capacity);
    return Value::object(object).bits();
}

std::uint32_t machine_define_named(void* interpreter, Value* operands, JsString* name)
{
    return static_cast<Interpreter::Impl*>(interpreter)->define_named_hit(*operands[0].as_object(), name, operands[1]) ? 1u : 0u;
}

std::uint32_t machine_number_to_string(void* interpreter, Value* operand)
{
    if (!operand->is_number())
        return 0;
    *operand = Value::string(static_cast<Interpreter::Impl*>(interpreter)->number_text(*operand));
    return 1;
}

std::uint64_t machine_concat(void* interpreter, Value const* operands)
{
    Heap& h = static_cast<Interpreter::Impl*>(interpreter)->heap();
    JsString* const left = operands[0].as_string();
    JsString* const right = operands[1].as_string();
    if (left->length() + right->length() > h.max_string_length())
        return 0;
    return Value::string(h.concat(left, right)).bits();
}

// A block whose baseline code has been called often enough: optimized code
// made for it, if it is a block the optimizing compiler takes, and said to
// the baseline's entry. Asked once per block.
Frame* machine_inline_frame(void* interpreter, Frame* caller, Instruction const* call, std::uint32_t depth)
{
    return static_cast<Interpreter::Impl*>(interpreter)->inline_frame(*caller, *call, depth);
}

void machine_tier_up(void* interpreter, CodeBlock const* block)
{
    static_cast<Interpreter::Impl*>(interpreter)->optimize(*block);
}

void machine_tier_up_call(void* interpreter, CodeBlock const* block, void* function)
{
    static_cast<Interpreter::Impl*>(interpreter)->optimize(*block, static_cast<ScriptFunction*>(function));
}

// A loop's turn in the baseline's code that ran the block's count out.
// The count runs out once before there is optimized code (which is then
// made), and after that at every turn a frame makes in the baseline's
// code: one that was in its loop while the code was made, or one the
// optimized code was left by. Such a frame goes on in the optimized code
// at the loop's head when the code has a way in there.
void const* machine_loop_turn(void* interpreter, Frame* frame, CodeBlock const* block, std::uint32_t pc)
{
    CodeBlock const& code = *block;
    static bool const trace = std::getenv("SASHFOLD_OPT_TRACE") != nullptr;
    auto const stays = [&](char const* why) -> void const* {
        if (trace)
            std::fprintf(stderr, "opt: a loop's turn at %u of the function at %u (%p) stays in the baseline's code: %s\n", pc,
                code.function != nullptr ? code.function->source_start : 0u, static_cast<void const*>(block), why);
        return nullptr;
    };
    if (!code.jit_optimized || code.tier.optimized_entry == nullptr)
        static_cast<Interpreter::Impl*>(interpreter)->optimize(code, frame->function);
    if (!code.jit || !code.jit_optimized || code.tier.optimized_entry == nullptr || code.jit_optimized->table == nullptr || code.jit->table == nullptr)
        return stays("no optimized code");
    // The loop: the one the jump after the Step goes back to the head of.
    constexpr std::int32_t ask_seldom = 4096;
    code.tier.countdown = ask_seldom;
    if (pc + 1 >= code.code.size() || !jit::loop_entries())
        return stays("no loop entries");
    Instruction const& back = code.code[pc + 1];
    if (back.op != Opcode::Jump || back.a > pc)
        return stays("no jump back after the Step");
    void const* const entry = code.jit_optimized->table[back.a];
    if (entry == code.jit->table[back.a])
        return stays("the optimized code has no way in at the loop's head");
    code.tier.countdown = 1;
    if (trace) {
        // (Every entry counted; said at each power of two, with how often
        // the code has been left since it was written.)
        static std::unordered_map<CodeBlock const*, std::uint64_t> entries;
        std::uint64_t const count = ++entries[block];
        if ((count & (count - 1)) == 0)
            std::fprintf(stderr, "opt: the function at %u taken up at pc %u for the %lluth time (left %llu times since it was written); called from the function at %u, pc %u, token %llu\n",
                code.function != nullptr ? code.function->source_start : 0u, back.a, static_cast<unsigned long long>(count),
                static_cast<unsigned long long>(code.tier.exits),
                frame->lower != nullptr && frame->lower->code != nullptr && frame->lower->code->function != nullptr ? frame->lower->code->function->source_start : 0u,
                frame->lower != nullptr ? frame->lower->pc : 0u, static_cast<unsigned long long>(frame->native_token));
    }
    static_cast<void>(frame);
    return entry;
}

// What a plain array's walk in place rests on in the realm now running,
// for code about to be written: false when its array iteration is no
// longer as it was born.
bool array_walk_facts(Interpreter::Impl& impl, jit::ArrayWalk* out)
{
    RealmRecord& current = impl.realm();
    if (!impl.array_iteration_pristine(current))
        return false;
    RealmRecord::ArrayIteration const& state = current.array_iteration;
    Intrinsics const& i = current.intrinsics;
    if (!state.known || !state.pristine || state.epoch != impl.heap().prototype_epoch() || i.array_prototype == nullptr
        || i.array_iterator_prototype == nullptr || state.values == nullptr || state.next == nullptr)
        return false;
    // The shape an array of this realm has while it has no property of
    // its own: the one a new array is given (ArrayObject's constructor
    // asks for the same root).
    Shape* const shape = Shape::root(impl.heap(), i.array_prototype, Shape::IndexedWithLength);
    if (shape == nullptr || shape->is_dictionary() || shape->count() != 0 || shape->prototype() != i.array_prototype)
        return false;
    out->realm = &current;
    out->shape = shape;
    out->array_prototype = i.array_prototype;
    out->iterator_prototype = i.array_iterator_prototype;
    out->values = state.values;
    out->next = state.next;
    out->values_slot = state.values_slot;
    out->next_slot = state.next_slot;
    // (Taken last: the array made above may itself have moved it.)
    out->epoch = impl.heap().prototype_epoch();
    return impl.array_iteration_pristine(current) && current.array_iteration.epoch == out->epoch;
}

void machine_drop_optimized(void*, CodeBlock const* block)
{
    // Frames running the code go on running it (it stays where it is);
    // no call enters it again.
    block->tier.optimized_entry = nullptr;
    block->tier.optimized_native_entry = nullptr;
    // The baseline's sites have since seen what the code guessed wrong, and
    // the instructions it left at are marked: after some more calls it is
    // written again. A block that keeps leaving however often it is
    // rewritten stays with the baseline's code.
    constexpr std::uint8_t most_rewrites = 12;
    if (block->reoptimized < most_rewrites) {
        ++block->reoptimized;
        block->tier.exits = 0;
        std::uint32_t const calls = jit::mode() == jit::Mode::Eager ? 2 : std::min<std::uint32_t>(jit::optimize_threshold(), 100);
        block->tier.countdown = static_cast<std::int32_t>(calls == 0 ? 1 : calls);
    } else {
        block->optimize_refused = true;
    }
    static bool const trace = std::getenv("SASHFOLD_OPT_TRACE") != nullptr;
    if (trace) {
        std::fprintf(stderr, "opt: the optimized code of the function at %u is dropped (left too often)\n",
            block->function != nullptr ? block->function->source_start : 0u);
        if (block->jit_optimized) {
            for (std::size_t i = 0; i < block->jit_optimized->exit_counts.size(); ++i) {
                if (block->jit_optimized->exit_counts[i] != 0)
                    std::fprintf(stderr, "opt:     %llu at %s\n", static_cast<unsigned long long>(block->jit_optimized->exit_counts[i]),
                        block->jit_optimized->exit_names[i].c_str());
            }
        }
    }
}

}

// The offsets the machine code reads (js/jit/Baseline.h), as this build
// lays the structures out. offsetof on a class with virtual functions is
// conditionally supported, and gcc, clang and MSVC all support it for a
// class with no virtual base (the engines that write machine code rely on
// it); the frame's own fields are measured on a frame instead, since its
// state is a base class.
struct MachineLayout {
    static void stubs(jit::Layout& layout, StubCache const& cache)
    {
        static_assert(sizeof(StubCache::Slot) == 48 && StubCache::size == 4096 && sizeof(StubCache::Slot::store) == 1,
            "the machine code finds a slot of the stub cache by these");
        layout.stub_slots = cache.slots();
        layout.stub_key = static_cast<std::int32_t>(offsetof(StubCache::Slot, key));
        layout.stub_entry = static_cast<std::int32_t>(offsetof(StubCache::Slot, entry));
        layout.stub_store = static_cast<std::int32_t>(offsetof(StubCache::Slot, store));
    }
    static jit::Layout measure()
    {
        static_assert(sizeof(Cell::m_kind) == 1 && sizeof(Object::m_class) == 1 && sizeof(Shape::m_flags) == 1
                && sizeof(ElementBlock::m_length) == 4 && sizeof(FrameState::pc) == 4 && sizeof(EnvStack::m_size) == 4
                && sizeof(Environment::Binding::mutable_) == 1 && sizeof(Environment::Binding::initialized) == 1,
            "the machine code reads these as bytes and 32-bit words");
        jit::Layout layout;
        Frame probe;
        auto const within = [&probe](void const* field) {
            return static_cast<std::int32_t>(static_cast<std::byte const*>(field) - reinterpret_cast<std::byte const*>(&probe));
        };
        layout.frame_code = within(&probe.code);
        layout.frame_pc = within(&probe.pc);
        layout.frame_stack_top = within(&probe.stack) + static_cast<std::int32_t>(offsetof(OperandStack, m_top));
        layout.frame_registers = within(&probe.registers) + static_cast<std::int32_t>(offsetof(RegisterFile, m_base));
        layout.frame_this = within(&probe.this_value);
        layout.frame_native_token = within(&probe.native_token);
        layout.frame_function_env = within(&probe.function_env);
        layout.frame_envs_base = within(&probe.envs) + static_cast<std::int32_t>(offsetof(EnvStack, m_base));
        layout.frame_envs_size = within(&probe.envs) + static_cast<std::int32_t>(offsetof(EnvStack, m_size));
        layout.frame_above = within(&probe.upper);
        layout.frame_below = within(&probe.lower);
        layout.frame_field_key = within(&probe.field_key);
        layout.frame_variable = within(&probe.variable);
        layout.frame_function = within(&probe.function);
        layout.frame_program = within(&probe.program);
        layout.frame_private = within(&probe.private_environment);
        layout.frame_strict = within(&probe.strict);
        layout.frame_new_target = within(&probe.new_target);
        layout.frame_result = within(&probe.result);
        layout.frame_resume_kind = within(&probe.resume_kind);
        layout.frame_resume_value = within(&probe.resume_value);
        layout.frame_resume_pending = within(&probe.resume_pending);
        layout.frame_result_is_iter_result = within(&probe.result_is_iter_result);
        layout.frame_registers_count = within(&probe.registers) + static_cast<std::int32_t>(offsetof(RegisterFile, m_count));
        layout.frame_stack_base = within(&probe.stack) + static_cast<std::int32_t>(offsetof(OperandStack, m_base));
        layout.frame_stack_limit = within(&probe.stack) + static_cast<std::int32_t>(offsetof(OperandStack, m_limit));
        layout.frame_stack_capacity = within(&probe.stack) + static_cast<std::int32_t>(offsetof(OperandStack, m_capacity));
        layout.frame_envs_limit = within(&probe.envs) + static_cast<std::int32_t>(offsetof(EnvStack, m_limit));
        layout.frame_inlined = within(&probe.inlined);
        layout.frame_caller_realm = within(&probe.caller_realm);
        layout.frame_caller_script_realm = within(&probe.caller_script_realm);
        static_assert(sizeof(RegisterFile::m_count) == 4 && sizeof(OperandStack::m_capacity) == 4 && sizeof(probe.strict) == 1
                && sizeof(probe.resume_kind) == 1 && sizeof(probe.resume_pending) == 1 && sizeof(probe.result_is_iter_result) == 1
                && sizeof(probe.inlined) == 1 && static_cast<int>(ResumeKind::Normal) == 0,
            "the machine code writes these as bytes and 32-bit words");
        // The frame's two vectors, emptied by making each one's end its
        // beginning: read off instances, as below.
        bool vectors_as_expected = false;
        {
            std::vector<Reference> const refs(3);
            std::vector<ClassBuilder*> const builders(3);
            std::uintptr_t refs_words[2] = {};
            std::uintptr_t builders_words[2] = {};
            if constexpr (sizeof refs >= sizeof refs_words && sizeof builders >= sizeof builders_words) {
                std::memcpy(refs_words, &refs, sizeof refs_words);
                std::memcpy(builders_words, &builders, sizeof builders_words);
            }
            vectors_as_expected = refs_words[0] == reinterpret_cast<std::uintptr_t>(refs.data())
                && refs_words[1] == reinterpret_cast<std::uintptr_t>(refs.data() + 3)
                && builders_words[0] == reinterpret_cast<std::uintptr_t>(builders.data())
                && builders_words[1] == reinterpret_cast<std::uintptr_t>(builders.data() + 3);
            layout.frame_refs_begin = within(&probe.refs);
            layout.frame_refs_end = within(&probe.refs) + 8;
            layout.frame_builders_begin = within(&probe.builders);
            layout.frame_builders_end = within(&probe.builders) + 8;
        }
        // A span and a vector are the library's: their words read off
        // instances, and a template that needs one is left out when they
        // are not (pointer, size) and (begin, end, …) as expected.
        {
            Value values[3];
            std::span<Value const> const span(values, 3);
            std::uintptr_t words[2] = {};
            if constexpr (sizeof span == sizeof words)
                std::memcpy(words, &span, sizeof words);
            if (words[0] == reinterpret_cast<std::uintptr_t>(&values[0]) && words[1] == 3) {
                layout.arguments = true;
                layout.frame_incoming_data = within(&probe.incoming);
                layout.frame_incoming_size = within(&probe.incoming) + 8;
            }
        }
        {
            std::vector<Environment::Binding> const bindings(3);
            std::uintptr_t words[2] = {};
            if constexpr (sizeof bindings >= sizeof words)
                std::memcpy(words, &bindings, sizeof words);
            layout.scopes = words[0] == reinterpret_cast<std::uintptr_t>(bindings.data())
                && words[1] == reinterpret_cast<std::uintptr_t>(bindings.data() + 3);
        }
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
#endif
        layout.cell_kind = static_cast<std::int32_t>(offsetof(Cell, m_kind));
        layout.object_shape = static_cast<std::int32_t>(offsetof(Object, m_shape));
        layout.object_slots = static_cast<std::int32_t>(offsetof(Object, m_slots));
        layout.object_class = static_cast<std::int32_t>(offsetof(Object, m_class));
        layout.object_html_dda = static_cast<std::int32_t>(offsetof(Object, m_is_html_dda));
        layout.shape_flags = static_cast<std::int32_t>(offsetof(Shape, m_flags));
        auto const elements = static_cast<std::int32_t>(offsetof(ArrayObject, m_elements));
        auto const bindings = static_cast<std::int32_t>(offsetof(Environment, m_bindings));
        auto const block_code = static_cast<std::int32_t>(offsetof(CodeBlock, jit));
        layout.env_outer = static_cast<std::int32_t>(offsetof(Environment, m_outer));
        auto const table_entries = static_cast<std::int32_t>(offsetof(ShapeTable, m_entries));
        layout.shape_table = static_cast<std::int32_t>(offsetof(Shape, m_table));
        layout.entry_slot = static_cast<std::int32_t>(offsetof(ShapeEntry, slot));
        layout.entry_accessor = static_cast<std::int32_t>(offsetof(ShapeEntry, accessor));
        auto const entry_key = static_cast<std::int32_t>(offsetof(ShapeEntry, key));
        layout.array_length = static_cast<std::int32_t>(offsetof(ArrayObject, m_length));
        layout.realm_global = static_cast<std::int32_t>(offsetof(RealmRecord, intrinsics) + offsetof(Intrinsics, global));
        layout.realm_global_lexical = static_cast<std::int32_t>(offsetof(RealmRecord, global_lexical));
        layout.realm_lexical_generation = static_cast<std::int32_t>(offsetof(RealmRecord, lexical_generation));
        static_assert(sizeof(JsString::m_atom) == 1 && sizeof(JsString::m_length) == 8, "the machine code reads these as a byte and a 64-bit word");
        layout.string_atom = static_cast<std::int32_t>(offsetof(JsString, m_atom));
        layout.string_length = static_cast<std::int32_t>(offsetof(JsString, m_length));
        layout.function_number_unary = static_cast<std::int32_t>(offsetof(Function, m_number_unary));
        layout.function_number_binary = static_cast<std::int32_t>(offsetof(Function, m_number_binary));
        layout.function_quick = static_cast<std::int32_t>(offsetof(Function, m_quick));
        layout.function_quick_arguments = static_cast<std::int32_t>(offsetof(Function, m_quick_arguments));
        layout.function_entry = static_cast<std::int32_t>(offsetof(Function, m_call_entry));
        layout.function_script = static_cast<std::int32_t>(offsetof(Function, m_script));
        layout.function_realm = static_cast<std::int32_t>(offsetof(Function, m_realm));
        layout.function_compiled = static_cast<std::int32_t>(offsetof(ScriptFunction, m_compiled));
        layout.function_scope = static_cast<std::int32_t>(offsetof(ScriptFunction, m_scope));
        layout.function_private = static_cast<std::int32_t>(offsetof(ScriptFunction, m_private_environment));
        layout.realm_global_this = static_cast<std::int32_t>(offsetof(RealmRecord, global_this));
        static_assert(sizeof(ElementType) == 1 && sizeof(std::size_t) == 8, "the machine code reads a typed array's fields as these");
        layout.typed = true;
        layout.class_typed_array = static_cast<std::uint8_t>(Object::Class::TypedArray);
        layout.typed_type = static_cast<std::int32_t>(offsetof(TypedArrayObject, m_type));
        layout.typed_buffer = static_cast<std::int32_t>(offsetof(TypedArrayObject, m_buffer));
        layout.typed_offset = static_cast<std::int32_t>(offsetof(TypedArrayObject, m_byte_offset));
        layout.typed_fixed_length = static_cast<std::int32_t>(offsetof(TypedArrayObject, m_fixed_length));
        layout.buffer_data = static_cast<std::int32_t>(offsetof(ArrayBufferObject, m_data_now));
        layout.buffer_length = static_cast<std::int32_t>(offsetof(ArrayBufferObject, m_length_now));
        {
            auto const table = static_cast<std::int32_t>(offsetof(CollectionObject, m_table));
            static_assert(sizeof(CollectionTable::Entry) == 24 && offsetof(CollectionTable::Entry, key) == 0 && offsetof(CollectionTable::Entry, value) == 8,
                "the machine code reads a collection's entries as these");
            static_assert(CollectionTable::no_entry == 0 && CollectionTable::removed_entry == 0xffffffffu, "and its index's marks as these");
            layout.collections = true;
            layout.collection_index = table + static_cast<std::int32_t>(offsetof(CollectionTable, m_index));
            layout.collection_mask = table + static_cast<std::int32_t>(offsetof(CollectionTable, m_mask));
            layout.collection_entries = table + static_cast<std::int32_t>(offsetof(CollectionTable, m_places));
            layout.collection_mixing = CollectionTable::mixing;
            layout.collection_mixing_shift = CollectionTable::mixing_shift;
            layout.class_map = static_cast<std::uint8_t>(Object::Class::Map);
            layout.class_set = static_cast<std::uint8_t>(Object::Class::Set);
        }
        layout.pair_getter = static_cast<std::int32_t>(offsetof(AccessorPair, getter));
        layout.quick_typed_length = reinterpret_cast<void const*>(&typed_length_quick);
        layout.pushes = vectors_as_expected && layout.arguments;
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
        layout.kind_object = static_cast<std::uint8_t>(CellKind::Object);
        layout.kind_string = static_cast<std::uint8_t>(CellKind::String);
        layout.kind_symbol = static_cast<std::uint8_t>(CellKind::Symbol);
        layout.class_array = static_cast<std::uint8_t>(Object::Class::Array);
        layout.class_function = static_cast<std::uint8_t>(Object::Class::Function);
        layout.kernels = true;
        layout.kernel_sqrt = &math_sqrt_of;
        layout.kernel_imul = &math_imul_of;
        layout.kernel_floor = &math_floor_of;
        layout.kernel_abs = &math_abs_of;
        layout.kernel_max = &math_max_of;
        layout.kernel_min = &math_min_of;
        layout.kernel_hypot = &math_hypot_of;
        layout.quick_map_get = reinterpret_cast<void const*>(&map_get_quick);
        layout.quick_map_has = reinterpret_cast<void const*>(&map_has_quick);
        layout.quick_set_has = reinterpret_cast<void const*>(&set_has_quick);
#if defined(__GNUC__) && defined(__x86_64__)
        layout.rounds = __builtin_cpu_supports("sse4.1") != 0;
#endif
        layout.shape_dictionary = Shape::Dictionary;
        layout.arrays = true;
        layout.array_data = elements + static_cast<std::int32_t>(offsetof(ElementBlock, m_data));
        layout.array_size = elements + static_cast<std::int32_t>(offsetof(ElementBlock, m_length));
        layout.array_capacity = elements + static_cast<std::int32_t>(offsetof(ElementBlock, m_capacity));
        // A block's machine code, read by code that switches to a frame of
        // it: a unique_ptr with the default deleter is one word, the pointer
        // (read off one of its kind).
        {
            auto held = std::make_unique<int>(0);
            int const* const raw = held.get();
            std::uintptr_t word = 0;
            if constexpr (sizeof held == sizeof word)
                std::memcpy(&word, &held, sizeof word);
            layout.switches = word == reinterpret_cast<std::uintptr_t>(raw);
            layout.block_code = block_code;
        }
        layout.env_bindings_begin = bindings;
        layout.env_bindings_end = bindings + 8;
        layout.binding_size = static_cast<std::int32_t>(sizeof(Environment::Binding));
        layout.binding_value = static_cast<std::int32_t>(offsetof(Environment::Binding, value));
        layout.binding_mutable = static_cast<std::int32_t>(offsetof(Environment::Binding, mutable_));
        layout.binding_initialized = static_cast<std::int32_t>(offsetof(Environment::Binding, initialized));
        layout.binding_import = static_cast<std::int32_t>(offsetof(Environment::Binding, import_module));
        // A dictionary's entries and a key in one, read off instances: a
        // vector's first two words its begin and end, a key's kind in its
        // first byte and its cell in its second word.
        {
            static_assert(sizeof(ShapeEntry::accessor) == 1 && sizeof(ShapeEntry::slot) == 4 && sizeof(ArrayObject::m_length) == 4
                    && sizeof(RealmRecord::lexical_generation) == 4 && sizeof(PropertyEntry::slot) == 4,
                "the machine code reads these as bytes and 32-bit words");
            std::vector<ShapeEntry> const entries(3);
            std::uintptr_t words[2] = {};
            if constexpr (sizeof entries >= sizeof words)
                std::memcpy(words, &entries, sizeof words);
            bool const vector_as_expected = words[0] == reinterpret_cast<std::uintptr_t>(entries.data())
                && words[1] == reinterpret_cast<std::uintptr_t>(entries.data() + 3);
            alignas(8) static constinit char cell_stand_in[8] = {};
            auto* const name = reinterpret_cast<JsString*>(&cell_stand_in[0]);
            PropertyKey const atom = PropertyKey::atom(name);
            PropertyKey const symbol = PropertyKey::symbol(reinterpret_cast<Symbol*>(&cell_stand_in[0]));
            std::uintptr_t key_words[2] = {};
            std::uint8_t atom_kind = 0;
            std::uint8_t symbol_kind = 0;
            if constexpr (sizeof atom == sizeof key_words) {
                std::memcpy(key_words, &atom, sizeof key_words);
                std::memcpy(&atom_kind, &atom, 1);
                std::memcpy(&symbol_kind, &symbol, 1);
            }
            bool const key_as_expected = key_words[1] == reinterpret_cast<std::uintptr_t>(name) && atom_kind != symbol_kind
                && atom_kind == static_cast<std::uint8_t>(PropertyKey::Kind::Atom);
            layout.table_entries_begin = table_entries;
            layout.table_entries_end = table_entries + 8;
            layout.entry_size = static_cast<std::int32_t>(sizeof(ShapeEntry));
            layout.entry_key_kind = entry_key;
            layout.key_kind_atom = atom_kind;
            layout.entry_key_cell = entry_key + 8;
            // (The routines multiply a place by the entry's size as 3 x 8.)
            layout.lookups = vector_as_expected && key_as_expected && layout.scopes && sizeof(ShapeEntry) == 24;
        }
        return layout;
    }
};

jit::Layout const& Interpreter::Impl::machine_layout()
{
    if (!measured_layout) {
        jit::Layout layout = MachineLayout::measure();
        layout.interpreter_ic_hits = static_cast<std::int32_t>(reinterpret_cast<std::byte const*>(&ic_hits) - reinterpret_cast<std::byte const*>(this));
        layout.budget = &self.m_budget;
        layout.prototype_epoch = heap().prototype_epoch_place();
        layout.activation_serial = &activation_serial;
        layout.native_calls = layout.switches;
        layout.realm = &self.m_realm;
        layout.string_member = &machine_string_member;
        layout.string_member_of = this;
        layout.length_name = self.atoms().length;
        MachineLayout::stubs(layout, stubs());
        auto const from_this = [this](void const* field) {
            return static_cast<std::int32_t>(static_cast<std::byte const*>(field) - reinterpret_cast<std::byte const*>(this));
        };
        auto const from_self = [this](void const* field) {
            return static_cast<std::int32_t>(static_cast<std::byte const*>(field) - reinterpret_cast<std::byte const*>(&self));
        };
        layout.stacks_depth = from_this(&vm_stacks.depth);
        layout.stacks_value_end = from_this(&vm_stacks.value_end);
        layout.stacks_env_end = from_this(&vm_stacks.env_end);
        layout.self = &self;
        layout.self_call_depth = from_self(&self.m_call_depth);
        layout.self_call_depth_limit = from_self(&self.m_call_depth_limit);
        layout.self_budget = from_self(&self.m_budget);
        layout.self_realm = from_self(&self.m_realm);
        layout.self_script_realm = from_self(&self.m_script_realm);
        static_assert(sizeof(self.m_call_depth) == 4 && sizeof(self.m_call_depth_limit) == 4 && sizeof(self.m_budget) == 4 && sizeof(vm_stacks.depth) == 8,
            "the machine code moves these as 32-bit and 64-bit words");
        layout.pushes = layout.pushes && layout.native_calls && layout.kernels && layout.lookups;
        measured_layout = layout;
    }
    return *measured_layout;
}

namespace {

constexpr jit::Helpers machine_helpers { &machine_step, &machine_global, &machine_named, &machine_call, &machine_return, &machine_keyed,
    &machine_keyed_store, &machine_enter, &machine_leave, &machine_plain_iteration, &machine_walk_pristine, &machine_new_array,
    &machine_new_object, &machine_define_named, &machine_number_to_string, &machine_concat, &machine_inline_frame, &machine_tier_up,
    &machine_drop_optimized, &machine_loop_turn, &machine_tier_up_call };

}

void Interpreter::Impl::optimize(CodeBlock const& code, ScriptFunction* function)
{
    // Asked once: the count does not run out again.
    code.tier.countdown = std::numeric_limits<std::int32_t>::max();
    if (code.jit_optimized && code.tier.optimized_entry == nullptr && !code.optimize_refused) {
        // Dropped, to be written again: frames may still be running the old code.
        code.jit_retired.push_back(std::move(code.jit_optimized));
    }
    if (code.optimize_refused || code.jit_optimized || !code.jit || jit::optimize_threshold() == 0)
        return;
    if (!code.exit_flags)
        code.exit_flags = std::make_unique<std::uint8_t[]>(code.code.size());
    specialize_calls(code);
    auto const started = std::chrono::steady_clock::now();
    // (Asked only for code that has a walk in it: the asking makes the
    // realm's two iterator methods, which are otherwise made at their
    // first use.)
    jit::ArrayWalk walk;
    bool walks = false;
    for (Instruction const& ins : code.code) {
        if (ins.op == Opcode::GetIterator && (ins.flags & 1) != 0) {
            walks = array_walk_facts(*this, &walk);
            break;
        }
    }
    // The function the code is written for, when the caller knows it and
    // the block is its body: the code may then name the values of the
    // bindings of its module.
    jit::ScopeFacts scope;
    if (function != nullptr && function->compiled() == &code) {
        scope.scope = function->scope();
        scope.realm = function->realm();
    }
    code.jit_optimized = jit::compile_optimized(code, feedback_for(code), machine_layout(), machine_helpers, code_space, walks ? &walk : nullptr,
        scope.scope != nullptr ? &scope : nullptr);
    static bool const trace = std::getenv("SASHFOLD_OPT_TRACE") != nullptr;
    if (!code.jit_optimized || code.jit_optimized->call_entry == nullptr) {
        code.jit_optimized.reset();
        code.optimize_refused = true;
        if (trace)
            std::fprintf(stderr, "opt: the function at %u is refused\n", code.function != nullptr ? code.function->source_start : 0u);
        return;
    }
    if (trace)
        std::fprintf(stderr, "opt: the function at %u is optimized (%u of %u instructions its own)\n",
            code.function != nullptr ? code.function->source_start : 0u, code.jit_optimized->inline_instructions, code.jit_optimized->instructions);
    self.note_machine_code(code.jit_optimized->size, code.jit_optimized->inline_instructions, code.jit_optimized->instructions, started);
    optimized_cells.insert(optimized_cells.end(), code.jit_optimized->embedded.begin(), code.jit_optimized->embedded.end());
    code.tier.optimized_entry = code.jit_optimized->call_entry;
    code.tier.optimized_native_entry = code.jit_optimized->native_entry;
    // Calls enter the optimized code from now on and count no more. A
    // frame still turning in a loop of the baseline's code asks at its
    // next turn to be taken up (machine_loop_turn).
    if (jit::loop_entries())
        code.tier.countdown = 1;
}

jit::Code const* Interpreter::Impl::machine_code(CodeBlock const& code)
{
    if (code.jit) {
        // Its optimized code, while that is still to be entered (it takes
        // an entry at any instruction, as the baseline's does).
        if (code.jit_optimized && code.tier.optimized_entry != nullptr)
            return code.jit_optimized.get();
        return code.jit.get();
    }
    if (!jit::available || code.jit_refused)
        return nullptr;
    // A block past the size the baseline compiler takes stays in T0: a
    // bundle's module function (hundreds of thousands of instructions) runs
    // once, and its loops would otherwise bring it megabytes of code
    // (SpiderMonkey's baseline refuses scripts past a length the same way).
    if (code.code.size() > jit::max_instructions) {
        code.jit_refused = true;
        return nullptr;
    }
    switch (jit::mode()) {
    case jit::Mode::Off:
        return nullptr;
    case jit::Mode::Tiered:
        if (++code.hotness < jit::threshold())
            return nullptr;
        break;
    case jit::Mode::Eager:
        break;
    }
    auto const started = std::chrono::steady_clock::now();
    jit::Helpers const& helpers = machine_helpers;
    code.jit = jit::compile(code, feedback_for(code), machine_layout(), helpers, code_space);
    code.jit_refused = code.jit == nullptr;
    // How many calls of the code's own until optimized code is asked for:
    // the second in the eager mode, which every suite runs in as well.
    if (std::uint32_t const calls = jit::mode() == jit::Mode::Eager ? 2 : jit::optimize_threshold(); calls != 0)
        code.tier.countdown = static_cast<std::int32_t>(calls);
    else
        code.tier.countdown = std::numeric_limits<std::int32_t>::max();
    if (code.jit)
        self.note_machine_code(code.jit->size, code.jit->inline_instructions, code.jit->instructions, started);
    // SASHFOLD_JIT_A64_SHADOW=1, an instrument for the AArch64 backend on
    // a machine that cannot run it: each block given code is written for
    // AArch64 as well, into a space of its own, and one that backend
    // refuses is said on stderr.
    static bool const a64_shadow = std::getenv("SASHFOLD_JIT_A64_SHADOW") != nullptr;
    if (a64_shadow && code.jit && !jit::compile_a64(code, feedback_for(code), machine_layout(), helpers, a64_shadow_space))
        std::fprintf(stderr, "a64 shadow: a block of %zu instructions refused\n", code.code.size());
    // SASHFOLD_JIT_PERF=1: a line for each instruction's code in the map
    // file perf reads for this process (/tmp/perf-<pid>.map), named by the
    // function, the instruction and its opcode, so that a profile says
    // which instructions of which functions the time goes to; the code
    // before the first instruction and after the last (the paths out of
    // line, the entries) as two lines more.
#if !defined(_WIN32)
    static bool const perf_map = std::getenv("SASHFOLD_JIT_PERF") != nullptr;
    if (perf_map && code.jit) {
        static std::FILE* const map = [] {
            char path[64];
            std::snprintf(path, sizeof path, "/tmp/perf-%ld.map", static_cast<long>(::getpid()));
            return std::fopen(path, "a");
        }();
        if (map != nullptr) {
            std::string name = "anonymous";
            if (code.function != nullptr && code.function->name != nullptr)
                name = code.function->name->to_utf8();
            name += "@" + std::to_string(code.function != nullptr ? code.function->source_start : 0u);
            auto const start = reinterpret_cast<std::uintptr_t>(code.jit->start);
            auto const at = [&](std::uint32_t pc) { return reinterpret_cast<std::uintptr_t>(code.jit->table[pc]); };
            std::uint32_t const count = code.jit->instructions;
            if (count != 0) {
                std::fprintf(map, "%zx %zx %s|prologue\n", start, at(0) - start, name.c_str());
                for (std::uint32_t pc = 0; pc + 1 < count; ++pc) {
                    if (at(pc + 1) > at(pc))
                        std::fprintf(map, "%zx %zx %s|%u|%s\n", at(pc), at(pc + 1) - at(pc), name.c_str(), pc, opcode_name(code.code[pc].op));
                }
                std::uintptr_t const body_end = start + (at(0) - start) + code.jit->code_bytes;
                std::uintptr_t const last = at(count - 1);
                std::uintptr_t const entries = code.jit->native_entry != nullptr ? reinterpret_cast<std::uintptr_t>(code.jit->native_entry) : body_end;
                // The last instruction's own code is short; what follows it
                // to the entries is the out-of-line paths.
                std::fprintf(map, "%zx %zx %s|%u|%s\n", last, std::size_t { 16 }, name.c_str(), count - 1, opcode_name(code.code[count - 1].op));
                if (entries > last + 16)
                    std::fprintf(map, "%zx %zx %s|outofline\n", last + 16, entries - last - 16, name.c_str());
                if (body_end > entries)
                    std::fprintf(map, "%zx %zx %s|entries\n", entries, body_end - entries, name.c_str());
                std::fflush(map);
            }
        }
    }
#endif
    // SASHFOLD_JIT_DUMP=<dir>: each block's machine code and bytecode
    // written there as it is made, for `objdump -D -b binary -m i386:x86-64`.
    static char const* const dump = std::getenv("SASHFOLD_JIT_DUMP");
    if (dump != nullptr && code.jit) {
        // Named by where the code lies: unique in the process, and a
        // second process of the browser writing to the same folder lies
        // elsewhere.
        char name[32];
        std::snprintf(name, sizeof name, "/block-%p", static_cast<void const*>(code.jit->start));
        std::string const stem = std::string(dump) + name;
        if (std::FILE* out = std::fopen((stem + ".bin").c_str(), "wb")) {
            std::fwrite(code.jit->start, 1, code.jit->size, out);
            std::fclose(out);
        }
        if (std::FILE* out = std::fopen((stem + ".txt").c_str(), "w")) {
            std::string const listing = disassemble(code);
            std::fprintf(out, "entry %p\n", static_cast<void const*>(code.jit->start));
            std::fwrite(listing.data(), 1, listing.size(), out); // whole: a constant may hold a NUL
            std::fclose(out);
        }
    }
    return code.jit.get();
}

// The machine code is entered through a plain function pointer: clang's
// function sanitizer would read a type signature before its first byte,
// which written code does not carry.
#if defined(__clang__)
__attribute__((no_sanitize("function")))
#endif
RunStatus Interpreter::Impl::run_frame(Frame& frame, Frame*& next, std::uint64_t* executed)
{
    // A body entered from here (a callback a built-in calls, an event's
    // listener) counts toward optimized code as one the code calls does.
    if (CodeBlock const& entered = *frame.code; frame.pc == 0 && entered.jit && entered.tier.optimized_entry == nullptr && entered.tier.countdown > 0 && --entered.tier.countdown == 0)
        optimize(entered, frame.function);
    if (jit::Code const* compiled = machine_code(*frame.code)) {
        // The code may switch frames itself (a call, a return): `switched`
        // then names the frame it ended in; null, it never switched.
        Frame* switched = nullptr;
        std::uint32_t const status = compiled->entry(this, &frame, &switched);
        next = switched != nullptr ? switched : &frame;
        if (status >= static_cast<std::uint32_t>(RunStatus::Stepped)) {
            self.throw_type_error("internal: machine code left by an instruction it does not have");
            return RunStatus::Threw;
        }
        return static_cast<RunStatus>(status);
    }
    RunStatus const status = vm_run_frame(frame, next, executed);
    if (status != RunStatus::Switched)
        next = &frame;
    return status;
}

// ---- generators -------------------------------------------------------------

// EvaluateGeneratorBody (§15.5.2): the arguments are bound (the caller
// did that), the generator object is made with the function's own
// `prototype` — or the intrinsic when that is not an object — and
// nothing of the body runs until the first next().
std::optional<Value> Interpreter::Impl::start_generator(ScriptFunction& function, Context const& cx, Frame* prepared)
{
    if (prepared != nullptr) {
        // The prologue runs first (EvaluateGeneratorBody step 1), to the
        // Suspend that ends it, on the frame the call pushed; the frame is
        // then copied out and kept by the object, made with the intrinsic
        // prototype at once and given the function's own `prototype` after
        // (step 2 may run a getter).
        if (vm_run(*prepared) != RunStatus::Yielded) {
            pop_frame(*prepared);
            return std::nullopt;
        }
        Roots const roots(self);
        GeneratorObject* generator = nullptr;
        {
            Heap::NoCollect const guard(heap());
            SavedFrame* saved = save_and_pop(*prepared, nullptr);
            generator = heap().allocate<GeneratorObject>(self.intrinsics().generator_prototype, saved);
        }
        self.root(Value::object(generator));
        std::optional<Object*> const prototype = self.get_prototype_from_constructor(&function, &Intrinsics::generator_prototype);
        if (!prototype)
            return std::nullopt;
        generator->set_prototype(*prototype);
        return Value::object(generator);
    }
    CodeBlock const* code = compiled_body(function.node());
    if (code == nullptr)
        return std::nullopt;
    Roots const roots(self);
    std::optional<Object*> const prototype = self.get_prototype_from_constructor(&function, &Intrinsics::generator_prototype);
    if (!prototype)
        return std::nullopt;
    self.root(Value::object(*prototype));
    Heap::NoCollect const guard(heap());
    SavedFrame* saved = fresh_saved_frame(*code, cx);
    GeneratorObject* generator = heap().allocate<GeneratorObject>(*prototype, saved);
    return Value::object(generator);
}

// GeneratorResume and GeneratorResumeAbrupt (§27.5.3.3, §27.5.3.4): the
// body runs to its next yield, its end or a throw; what it produces is
// wrapped as an iterator result unless a yield* handed one through.
std::optional<Value> Interpreter::Impl::generator_resume(GeneratorObject& generator, ResumeKind kind, Value const& value)
{
    Roots const roots(self);
    self.root(Value::object(&generator));
    self.root(value);
    switch (generator.state()) {
    case GeneratorObject::State::Executing:
        return self.throw_type_error("Generator is already running");
    case GeneratorObject::State::Completed:
        if (kind == ResumeKind::Throw)
            return self.throw_value(value);
        return Value::object(self.create_iter_result(kind == ResumeKind::Return ? value : Value::undefined(), true));
    case GeneratorObject::State::SuspendedStart:
        if (kind == ResumeKind::Return) {
            generator.set_state(GeneratorObject::State::Completed);
            generator.release_frame();
            return Value::object(self.create_iter_result(value, true));
        }
        if (kind == ResumeKind::Throw) {
            generator.set_state(GeneratorObject::State::Completed);
            generator.release_frame();
            return self.throw_value(value);
        }
        break;
    case GeneratorObject::State::SuspendedYield:
        break;
    }
    // The body runs in its function's realm, and so is the result it
    // yields made (GeneratorResume enters the generator's own context).
    SavedFrame& saved = *generator.frame();
    RealmScope const realm_scope(self, saved.state.function ? saved.state.function->realm() : nullptr, RealmScope::Code::Script);
    saved.state.resume_kind = kind;
    saved.state.resume_value = value;
    // Back on the stacks to run; a full stack is the RangeError of a deep
    // recursion, and the generator stays as it was.
    Frame* frame = restore_frame(saved);
    if (frame == nullptr)
        return std::nullopt;
    generator.set_state(GeneratorObject::State::Executing);
    RunStatus const status = vm_run(*frame);
    switch (status) {
    case RunStatus::Yielded: {
        generator.set_state(GeneratorObject::State::SuspendedYield);
        Value const result = frame->result;
        bool const iter_result = frame->result_is_iter_result;
        frame->result = Value::empty();
        self.root(result);
        save_and_pop(*frame, &saved);
        if (iter_result)
            return result;
        return Value::object(self.create_iter_result(result, false));
    }
    case RunStatus::Completed: {
        generator.set_state(GeneratorObject::State::Completed);
        Value const result = frame->result;
        self.root(result);
        pop_frame(*frame);
        generator.release_frame();
        return Value::object(self.create_iter_result(result, true));
    }
    case RunStatus::Threw:
        generator.set_state(GeneratorObject::State::Completed);
        pop_frame(*frame);
        generator.release_frame();
        return std::nullopt;
    case RunStatus::Awaiting:
    case RunStatus::Switched: // never leaves vm_run
    case RunStatus::Stepped: // never leaves vm_step
        break;
    }
    pop_frame(*frame);
    generator.set_state(GeneratorObject::State::Completed);
    generator.release_frame();
    return self.throw_syntax_error("await inside a generator body");
}

// ---- async functions ----------------------------------------------------------

// [[Call]] of an async function (§15.8.4 EvaluateAsyncFunctionBody): the
// promise capability comes first, so a throw while the parameters are
// bound rejects the promise rather than propagating.
std::optional<Value> Interpreter::Impl::call_async_function(ScriptFunction& function, Value const& this_argument, std::span<Value const> arguments)
{
    Roots const roots(self);
    std::optional<PromiseCapability> const capability = new_promise_capability(self, Value::object(self.intrinsics().promise_constructor));
    if (!capability)
        return std::nullopt;
    self.root(capability->promise);
    self.root(capability->resolve);
    self.root(capability->reject);
    std::optional<Value> const result = run_script_function(function, this_argument, arguments, nullptr, nullptr, &*capability);
    if (result)
        return *result;
    if (self.m_terminated)
        return std::nullopt;
    Value const thrown = self.take_exception();
    self.root(thrown);
    Value const reject_arguments[1] = { thrown };
    if (!self.call(capability->reject, Value::undefined(), reject_arguments))
        return std::nullopt;
    return capability->promise;
}

// AsyncFunctionStart (§27.7.5.1) and AsyncBlockStart (§27.7.5.2): the body
// runs to its first await, its end or a throw.
std::optional<Value> Interpreter::Impl::start_async(FunctionNode const& node, Context const& cx, PromiseCapability const& capability, Frame* prepared)
{
    CodeBlock const* code = prepared ? prepared->code : compiled_body(node);
    if (code == nullptr)
        return std::nullopt;
    Roots const roots(self);
    AsyncContextObject* context = nullptr;
    {
        Heap::NoCollect const guard(heap());
        // A body the call put on the stacks runs there first; one that never
        // ran (a module's) is saved from the start and restored.
        SavedFrame* saved = prepared ? nullptr : fresh_saved_frame(*code, cx);
        context = heap().allocate<AsyncContextObject>(nullptr, saved, capability.promise, capability.resolve, capability.reject);
    }
    self.root(Value::object(context));
    // A prologue of the body's own runs in this first step, before the
    // first await.
    async_step(*context, prepared);
    return capability.promise;
}

// One run of an async body (§27.7.5.1 step 4's closure, and §27.7.5.3
// Await): a completion settles the promise; an await hooks the frame's
// resumption onto the awaited value's promise with reactions that carry
// no capability of their own, and returns to the caller.
void Interpreter::Impl::async_step(AsyncContextObject& context, Frame* running)
{
    Roots const roots(self);
    self.root(Value::object(&context));
    // The settlement of the async body's promise: a throw rejects it.
    auto reject_with_pending = [&] {
        if (self.m_terminated)
            return;
        Value const thrown = self.take_exception();
        self.root(thrown);
        Value const reject_arguments[1] = { thrown };
        self.call(context.reject(), Value::undefined(), reject_arguments);
    };
    Frame* frame = running;
    if (frame == nullptr) {
        SavedFrame* saved = context.frame();
        if (saved == nullptr)
            return;
        frame = restore_frame(*saved);
        if (frame == nullptr) {
            context.release_frame();
            reject_with_pending();
            return;
        }
    }
    RealmScope const realm_scope(self, frame->function ? frame->function->realm() : nullptr, RealmScope::Code::Script);
    while (true) {
        RunStatus const status = vm_run(*frame);
        // The call's arguments were for its prologue, which has run: they
        // are the caller's, and the caller has returned by the next step.
        frame->incoming = {};
        if (status == RunStatus::Completed || status == RunStatus::Yielded) {
            Value const result = frame->result;
            self.root(result);
            pop_frame(*frame);
            context.release_frame();
            if (status == RunStatus::Yielded) {
                self.throw_syntax_error("yield inside an async function body");
                reject_with_pending();
                return;
            }
            Value const resolve_arguments[1] = { result };
            self.call(context.resolve(), Value::undefined(), resolve_arguments);
            return;
        }
        if (status == RunStatus::Threw) {
            pop_frame(*frame);
            context.release_frame();
            reject_with_pending();
            return;
        }
        // Awaiting.
        Value const awaited = frame->result;
        frame->result = Value::empty();
        self.root(awaited);
        std::optional<Value> const promise = promise_resolve(self, Value::object(self.intrinsics().promise_constructor), awaited);
        if (!promise) {
            // PromiseResolve threw (a `constructor` getter): that is the
            // await's own throw.
            if (self.m_terminated) {
                pop_frame(*frame);
                context.release_frame();
                return;
            }
            frame->resume_kind = ResumeKind::Throw;
            frame->resume_value = self.take_exception();
            continue;
        }
        self.root(*promise);
        auto resume = [](ResumeKind kind) {
            return [kind](Interpreter& in, ClosureFunction& self_function, Value const&, Args arguments) -> std::optional<Value> {
                auto* async_context = static_cast<AsyncContextObject*>(self_function.slot(0).as_object());
                if (SavedFrame* resumed = async_context->frame()) {
                    resumed->state.resume_kind = kind;
                    resumed->state.resume_value = argument(arguments, 0);
                    in.impl().async_step(*async_context);
                }
                return Value::undefined();
            };
        };
        ClosureFunction* on_fulfilled = self.new_closure("", 1, { Value::object(&context) }, resume(ResumeKind::Normal));
        self.root(Value::object(on_fulfilled));
        ClosureFunction* on_rejected = self.new_closure("", 1, { Value::object(&context) }, resume(ResumeKind::Throw));
        self.root(Value::object(on_rejected));
        perform_then(self, *static_cast<PromiseObject*>(promise->as_object()), Value::object(on_fulfilled), Value::object(on_rejected), std::nullopt);
        // Off the stacks until a reaction resumes it.
        Heap::NoCollect const guard(heap());
        context.set_frame(save_and_pop(*frame, context.frame()));
        return;
    }
}

// ---- async generators (§27.6) ------------------------------------------------

std::optional<Value> Interpreter::Impl::start_async_generator(ScriptFunction& function, Context const& cx, Frame* prepared)
{
    // §27.6.3.2 AsyncGeneratorStart: the frame waits for the first request,
    // once a prologue of the body's own has run to its Suspend on the frame
    // the call pushed.
    if (prepared != nullptr) {
        if (vm_run(*prepared) != RunStatus::Yielded) {
            pop_frame(*prepared);
            return std::nullopt;
        }
        Roots const roots(self);
        AsyncGeneratorObject* generator = nullptr;
        {
            Heap::NoCollect const guard(heap());
            SavedFrame* saved = save_and_pop(*prepared, nullptr);
            generator = heap().allocate<AsyncGeneratorObject>(self.intrinsics().async_generator_prototype, saved);
        }
        self.root(Value::object(generator));
        std::optional<Object*> const prototype = self.get_prototype_from_constructor(&function, &Intrinsics::async_generator_prototype);
        if (!prototype)
            return std::nullopt;
        generator->set_prototype(*prototype);
        return Value::object(generator);
    }
    CodeBlock const* code = compiled_body(function.node());
    if (code == nullptr)
        return std::nullopt;
    Roots const roots(self);
    std::optional<Object*> const prototype = self.get_prototype_from_constructor(&function, &Intrinsics::async_generator_prototype);
    if (!prototype)
        return std::nullopt;
    self.root(Value::object(*prototype));
    Heap::NoCollect const guard(heap());
    SavedFrame* saved = fresh_saved_frame(*code, cx);
    auto* generator = heap().allocate<AsyncGeneratorObject>(*prototype, saved);
    return Value::object(generator);
}

// AsyncGeneratorCompleteStep (§27.6.3.3): the front request settled, with
// an iterator result or the throw.
void Interpreter::Impl::async_generator_complete_step(AsyncGeneratorObject& generator, ResumeKind kind, Value const& value, bool done)
{
    Roots const roots(self);
    self.root(Value::object(&generator));
    self.root(value);
    AsyncGeneratorObject::Request const request = generator.queue().front();
    generator.queue().pop_front();
    self.root(request.capability.promise);
    self.root(request.capability.resolve);
    self.root(request.capability.reject);
    if (kind == ResumeKind::Throw) {
        Value const arguments[1] = { value };
        self.call(request.capability.reject, Value::undefined(), arguments);
        return;
    }
    Object* result = self.create_iter_result(value, done);
    Value const arguments[1] = { Value::object(result) };
    self.call(request.capability.resolve, Value::undefined(), arguments);
}

// AsyncGeneratorAwaitReturn (§27.6.3.7): a return request's value is
// awaited, then the generator completes with it — or with its rejection.
void Interpreter::Impl::async_generator_await_return(AsyncGeneratorObject& generator)
{
    Roots const roots(self);
    self.root(Value::object(&generator));
    Value const value = generator.queue().front().value;
    self.root(value);
    std::optional<Value> const promise = promise_resolve(self, Value::object(self.intrinsics().promise_constructor), value);
    if (!promise) {
        if (self.m_terminated)
            return;
        generator.set_state(AsyncGeneratorObject::State::Completed);
        Value const thrown = self.take_exception();
        self.root(thrown);
        async_generator_complete_step(generator, ResumeKind::Throw, thrown, true);
        async_generator_drain_queue(generator);
        return;
    }
    self.root(*promise);
    auto settle = [](ResumeKind kind) {
        return [kind](Interpreter& in, ClosureFunction& self_function, Value const&, Args arguments) -> std::optional<Value> {
            auto* target = static_cast<AsyncGeneratorObject*>(self_function.slot(0).as_object());
            target->set_state(AsyncGeneratorObject::State::Completed);
            in.impl().async_generator_complete_step(*target, kind, argument(arguments, 0), true);
            in.impl().async_generator_drain_queue(*target);
            return Value::undefined();
        };
    };
    ClosureFunction* on_fulfilled = self.new_closure("", 1, { Value::object(&generator) }, settle(ResumeKind::Normal));
    self.root(Value::object(on_fulfilled));
    ClosureFunction* on_rejected = self.new_closure("", 1, { Value::object(&generator) }, settle(ResumeKind::Throw));
    self.root(Value::object(on_rejected));
    perform_then(self, *static_cast<PromiseObject*>(promise->as_object()), Value::object(on_fulfilled), Value::object(on_rejected), std::nullopt);
}

// AsyncGeneratorDrainQueue (§27.6.3.8): once the body is done, every
// waiting request is answered — done, with its throw, or, for a return,
// after its value has been awaited (which stops the drain until then).
void Interpreter::Impl::async_generator_drain_queue(AsyncGeneratorObject& generator)
{
    Roots const roots(self);
    self.root(Value::object(&generator));
    while (!generator.queue().empty()) {
        AsyncGeneratorObject::Request const& request = generator.queue().front();
        if (request.kind == ResumeKind::Return) {
            generator.set_state(AsyncGeneratorObject::State::AwaitingReturn);
            async_generator_await_return(generator);
            return;
        }
        ResumeKind const kind = request.kind;
        Value const value = request.value;
        self.root(value);
        async_generator_complete_step(generator, kind, kind == ResumeKind::Throw ? value : Value::undefined(), true);
    }
}

// The body run to its next yield, its end, a throw or an await
// (AsyncGeneratorStart's closure, §27.6.3.2; AsyncGeneratorYield's
// completing and immediate resumption, §27.6.3.8; Await, §27.7.5.3).
void Interpreter::Impl::async_generator_step(AsyncGeneratorObject& generator)
{
    Roots const roots(self);
    self.root(Value::object(&generator));
    SavedFrame* saved = generator.frame();
    if (saved == nullptr)
        return;
    // A completion of the body by a throw: the front request is answered
    // with it, and the rest drained.
    auto complete_with_pending = [&] {
        if (self.m_terminated)
            return;
        Value const thrown = self.take_exception();
        self.root(thrown);
        async_generator_complete_step(generator, ResumeKind::Throw, thrown, true);
        async_generator_drain_queue(generator);
    };
    Frame* frame = restore_frame(*saved);
    if (frame == nullptr) {
        generator.set_state(AsyncGeneratorObject::State::Completed);
        generator.release_frame();
        complete_with_pending();
        return;
    }
    RealmScope const realm_scope(self, frame->function ? frame->function->realm() : nullptr, RealmScope::Code::Script);
    while (true) {
        RunStatus const status = vm_run(*frame);
        if (status == RunStatus::Yielded) {
            Value const value = frame->result;
            frame->result = Value::empty();
            self.root(value);
            async_generator_complete_step(generator, ResumeKind::Normal, value, false);
            if (generator.queue().empty()) {
                generator.set_state(AsyncGeneratorObject::State::SuspendedYield);
                save_and_pop(*frame, saved);
                return;
            }
            // A request that arrived while the body ran resumes it at once
            // (the resumption's return value is awaited by the body itself).
            AsyncGeneratorObject::Request const& next = generator.queue().front();
            frame->resume_kind = next.kind;
            frame->resume_value = next.value;
            continue;
        }
        if (status == RunStatus::Completed) {
            generator.set_state(AsyncGeneratorObject::State::Completed);
            Value const result = frame->result;
            self.root(result);
            pop_frame(*frame);
            generator.release_frame();
            async_generator_complete_step(generator, ResumeKind::Normal, result, true);
            async_generator_drain_queue(generator);
            return;
        }
        if (status == RunStatus::Threw) {
            generator.set_state(AsyncGeneratorObject::State::Completed);
            pop_frame(*frame);
            generator.release_frame();
            complete_with_pending();
            return;
        }
        // Awaiting, as an async function does.
        Value const awaited = frame->result;
        frame->result = Value::empty();
        self.root(awaited);
        std::optional<Value> const promise = promise_resolve(self, Value::object(self.intrinsics().promise_constructor), awaited);
        if (!promise) {
            if (self.m_terminated) {
                generator.set_state(AsyncGeneratorObject::State::Completed);
                pop_frame(*frame);
                generator.release_frame();
                return;
            }
            frame->resume_kind = ResumeKind::Throw;
            frame->resume_value = self.take_exception();
            continue;
        }
        self.root(*promise);
        auto resume = [](ResumeKind kind) {
            return [kind](Interpreter& in, ClosureFunction& self_function, Value const&, Args arguments) -> std::optional<Value> {
                auto* target = static_cast<AsyncGeneratorObject*>(self_function.slot(0).as_object());
                if (SavedFrame* resumed = target->frame()) {
                    resumed->state.resume_kind = kind;
                    resumed->state.resume_value = argument(arguments, 0);
                    in.impl().async_generator_step(*target);
                }
                return Value::undefined();
            };
        };
        ClosureFunction* on_fulfilled = self.new_closure("", 1, { Value::object(&generator) }, resume(ResumeKind::Normal));
        self.root(Value::object(on_fulfilled));
        ClosureFunction* on_rejected = self.new_closure("", 1, { Value::object(&generator) }, resume(ResumeKind::Throw));
        self.root(Value::object(on_rejected));
        perform_then(self, *static_cast<PromiseObject*>(promise->as_object()), Value::object(on_fulfilled), Value::object(on_rejected), std::nullopt);
        // Off the stacks until a reaction resumes it.
        save_and_pop(*frame, saved);
        return;
    }
}

// AsyncGeneratorResume (§27.6.3.4).
void Interpreter::Impl::async_generator_resume(AsyncGeneratorObject& generator, ResumeKind kind, Value const& value)
{
    SavedFrame* saved = generator.frame();
    if (saved == nullptr)
        return;
    generator.set_state(AsyncGeneratorObject::State::Executing);
    saved->state.resume_kind = kind;
    saved->state.resume_value = value;
    async_generator_step(generator);
}

// %AsyncGeneratorPrototype%.next, return and throw past their validation
// (§27.6.1.2–.4): a generator that is done answers at once; otherwise the
// request is queued and, by the generator's state, run now, awaited now
// (a return before the body ever ran), or left for its turn.
std::optional<Value> Interpreter::Impl::async_generator_enqueue(AsyncGeneratorObject& generator, ResumeKind kind, Value const& value,
    PromiseCapability const& capability)
{
    using State = AsyncGeneratorObject::State;
    Roots const roots(self);
    self.root(Value::object(&generator));
    self.root(value);
    self.root(capability.promise);
    self.root(capability.resolve);
    self.root(capability.reject);
    State state = generator.state();
    if (kind == ResumeKind::Normal && state == State::Completed) {
        Object* result = self.create_iter_result(Value::undefined(), true);
        Value const arguments[1] = { Value::object(result) };
        if (!self.call(capability.resolve, Value::undefined(), arguments))
            return std::nullopt;
        return capability.promise;
    }
    if (kind == ResumeKind::Throw && state == State::SuspendedStart) {
        generator.set_state(State::Completed);
        generator.release_frame();
        state = State::Completed;
    }
    if (kind == ResumeKind::Throw && state == State::Completed) {
        Value const arguments[1] = { value };
        if (!self.call(capability.reject, Value::undefined(), arguments))
            return std::nullopt;
        return capability.promise;
    }
    generator.queue().push_back(AsyncGeneratorObject::Request { kind, value, capability });
    if (kind == ResumeKind::Return && (state == State::SuspendedStart || state == State::Completed)) {
        generator.set_state(State::AwaitingReturn);
        generator.release_frame();
        async_generator_await_return(generator);
    } else if (state == State::SuspendedStart || state == State::SuspendedYield) {
        async_generator_resume(generator, kind, value);
    }
    return capability.promise;
}

}
