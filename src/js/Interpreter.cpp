#include "js/Interpreter.h"
#include "wasm/Machine.h"

// The evaluator: the mechanisms every script runs on — name resolution,
// references, environments, the function objects' [[Call]] and
// [[Construct]] (§10.2), classes in steps for the bytecode machine, declaration
// instantiation for scripts, functions, blocks and eval (§16.1.7,
// §10.2.11, §14.2.3, §19.2.1.3), and the realm's life cycle. The abstract
// operations it leans on are in Conversions.cpp; the library in the
// Runtime*.cpp files.
//
// Two conventions run through every function here. A throw is a return
// value — nullopt, or false — with the thrown value pending in the
// interpreter. And any Value a C++
// frame keeps across an allocation is rooted first, because the heap may
// collect inside any allocation (and does, at every one, under the tests'
// stress mode); environments are reached through the context stack, which
// is traced as a root.

#include "js/Ast.h"
#include "js/Evaluator.h"
#include "js/Module.h"
#include "js/Object.h"
#include "js/Parser.h"
#include "js/ScriptPreparer.h"
#include "js/Runtime.h"
#include "js/Strings.h"
#include "js/Vm.h"

#include <algorithm>
#include <cstdio>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace sashfold::js {

namespace {


// A mapped arguments object (§10.4.4): the indices that correspond to
// formal parameters read and write the parameters' bindings, until a
// delete or a redefinition unmaps them. Parameter i of a list that can be
// mapped (simple, no duplicates) is binding i of the function's
// environment, whether that was declared by name or laid out by slot, so
// the object aliases the binding by its place.
class ArgumentsObject : public Object {
public:
    static constexpr std::uint32_t unmapped = ~std::uint32_t(0);

    // slots[i] is the environment slot argument i aliases, or `unmapped`.
    ArgumentsObject(Object* prototype, Environment* environment, std::vector<std::uint32_t> slots)
        : Object(prototype, Class::Arguments)
        , m_environment(environment)
        , m_slots(std::move(slots))
    {
    }

    std::optional<PropertyDescriptor> get_own_property(PropertyKey const& key) const override
    {
        // §10.4.4.1: the ordinary descriptor with the live parameter value.
        std::optional<PropertyDescriptor> desc = Object::get_own_property(key);
        if (desc && is_mapped(key))
            desc->value = binding_value(key);
        return desc;
    }

    bool define_own_property(PropertyKey const& key, PropertyDescriptor const& desc) override
    {
        // §10.4.4.2: a value written through the descriptor reaches the
        // parameter; an accessor, or writable going false, ends the mapping.
        bool const mapped = is_mapped(key);
        PropertyDescriptor new_desc = desc;
        if (mapped && desc.is_data() && !desc.value && desc.writable && !*desc.writable)
            new_desc.value = binding_value(key);
        if (!Object::define_own_property(key, new_desc))
            return false;
        if (mapped) {
            if (desc.is_accessor()) {
                unmap(key);
            } else {
                if (desc.value)
                    set_binding_value(key, *desc.value);
                if (desc.writable && !*desc.writable)
                    unmap(key);
            }
        }
        return true;
    }

    std::optional<Value> get(Interpreter& interpreter, PropertyKey const& key, Value const& receiver) override
    {
        // §10.4.4.3.
        if (is_mapped(key))
            return binding_value(key);
        return Object::get(interpreter, key, receiver);
    }

    std::optional<bool> set(Interpreter& interpreter, PropertyKey const& key, Value const& value, Value const& receiver) override
    {
        // §10.4.4.4: a write through this object itself lands on the
        // parameter as well as on the property.
        if (receiver.is_object() && receiver.as_object() == this && is_mapped(key))
            set_binding_value(key, value);
        return Object::set(interpreter, key, value, receiver);
    }

    bool delete_property(PropertyKey const& key) override
    {
        // §10.4.4.5.
        bool const deleted = Object::delete_property(key);
        if (deleted && is_mapped(key))
            unmap(key);
        return deleted;
    }

    void trace(Tracer& tracer) override
    {
        Object::trace(tracer);
        tracer.visit(m_environment);
    }

private:
    bool is_mapped(PropertyKey const& key) const
    {
        return key.is_index() && key.as_index() < m_slots.size() && m_slots[key.as_index()] != unmapped;
    }
    Value binding_value(PropertyKey const& key) const { return m_environment->binding_at(m_slots[key.as_index()]).value; }
    void set_binding_value(PropertyKey const& key, Value const& value) { m_environment->binding_at(m_slots[key.as_index()]).value = value; }
    void unmap(PropertyKey const& key) { m_slots[key.as_index()] = unmapped; }

    Environment* m_environment;
    std::vector<std::uint32_t> m_slots;
};

// Where the C++ stack stands, for the budget check: the frame address of
// the caller, which every compiler this project builds with provides.
char const* stack_position()
{
    return static_cast<char const*>(__builtin_frame_address(0));
}


bool contains(std::vector<JsString*> const& names, JsString* name)
{
    return std::find(names.begin(), names.end(), name) != names.end();
}

} // namespace

// ------------------------------------------------------------------ Impl

// ---- limits
// The C++ stack against the budget, measured from where script was
// entered: a deep recursion is a RangeError before it is a crash.
void Interpreter::Impl::stack_base_here()
{
    self.m_stack_base = stack_position();
}

bool Interpreter::Impl::stack_ok()
{
    char const* here = stack_position();
    if (self.m_stack_base == nullptr)
        self.m_stack_base = here;
    std::ptrdiff_t const used = self.m_stack_base > here ? self.m_stack_base - here : here - self.m_stack_base;
    if (static_cast<std::size_t>(used) > self.m_stack_budget) {
        self.throw_range_error("Maximum call stack size exceeded");
        return false;
    }
    return true;
}


bool Interpreter::Impl::stack_half_free() const
{
    if (self.m_stack_base == nullptr)
        return true;
    char const* here = stack_position();
    std::ptrdiff_t const used = self.m_stack_base > here ? self.m_stack_base - here : here - self.m_stack_base;
    return static_cast<std::size_t>(used) <= self.m_stack_budget / 2;
}

bool Interpreter::stack_ok()
{
    return m_impl->stack_ok();
}


bool Interpreter::Impl::interrupt()
{
    // The look a spent budget brings: every interval of steps when the host
    // asked to be asked, else every heap_look_steps. What the cells have
    // grown to with nothing allocated — a loop pushing numbers onto one
    // array — is held against the ceiling.
    self.m_heap->poll_growth();
    // A heap over its ceiling (found here, or by a collection, which spent
    // the budget): the script ends here, as a runaway one does, and so does
    // every script after it at its first step, the budget left spent.
    if (self.m_heap->over_limit()) {
        self.m_budget = 0;
        self.m_terminated = true;
        self.throw_error(ErrorType::RangeError, "out of memory");
        return false;
    }
    self.m_budget = self.m_should_stop ? static_cast<std::int32_t>(self.m_interrupt_interval) : Interpreter::heap_look_steps;
    if (self.m_should_stop && self.m_should_stop()) {
        self.m_terminated = true;
        self.throw_error(ErrorType::RangeError, "script terminated");
        return false;
    }
    return true;
}


// ---- messages
std::string Interpreter::Impl::expression_text(Expression const* expression, Context const& cx)
{
    if (!cx.program || expression->end_offset <= expression->position.offset)
        return "expression";
    std::u16string_view const source = cx.program->source;
    std::size_t const start = expression->position.offset;
    std::size_t const end = std::min<std::size_t>(expression->end_offset, source.size());
    if (end <= start)
        return "expression";
    std::string text = utf8_from_utf16(source.substr(start, end - start));
    if (text.size() > 60)
        text = text.substr(0, 57) + "...";
    return text;
}


// ---- environments
Environment* Interpreter::Impl::new_environment(Environment* outer, Object* object)
{
    return heap().allocate<Environment>(outer, object);
}


// The nearest environment with a `this`; the global object's has one.
// A derived constructor's is a ReferenceError until super() has run.
std::optional<Value> Interpreter::Impl::resolve_this(Environment* environment)
{
    for (Environment* e = environment; e != nullptr; e = e->outer()) {
        if (e->has_this()) {
            if (!e->this_initialized())
                return self.throw_reference_error("Must call super constructor in derived class before accessing 'this' or returning from derived constructor");
            return e->this_value();
        }
    }
    return Value::object(self.global_this());
}


// GetThisEnvironment (§9.4.3): the record that owns `this`, or null
// when none does (global code).
Environment* Interpreter::Impl::this_environment(Environment* environment)
{
    for (Environment* e = environment; e != nullptr; e = e->outer()) {
        if (e->has_this())
            return e;
    }
    return nullptr;
}


// ResolveBinding (§9.4.2): outward through the chain. A `with`
// object's @@unscopables is not consulted yet.
Reference Interpreter::Impl::resolve(JsString* name, Environment* environment)
{
    Reference reference;
    reference.name = name;
    for (Environment* e = environment; e != nullptr; e = e->outer()) {
        if (e->is_object_environment()) {
            PropertyKey const key = PropertyKey::atom(name);
            // HasBinding (§9.1.1.2.1) is [[HasProperty]] on the object, so
            // a `with` over a proxy runs the handler's `has` trap and may
            // throw. The name then resolves to nothing with that exception
            // pending, and GetValue and PutValue hand it on rather than
            // reporting the name undefined.
            std::optional<bool> const has = self.has_property(*e->object(), key);
            if (!has)
                break;
            if (*has) {
                reference.kind = Reference::Kind::ObjectEnvironment;
                reference.environment = e;
                reference.key = key;
                return reference;
            }
        } else if (e->find(name)) {
            reference.kind = Reference::Kind::Binding;
            reference.environment = e;
            return reference;
        }
    }
    reference.kind = Reference::Kind::Unresolvable;
    return reference;
}


bool Interpreter::Impl::ensure_key(Reference& reference)
{
    if (reference.key_ready)
        return true;
    std::optional<PropertyKey> const key = self.to_property_key(reference.key_value);
    if (!key)
        return false;
    reference.key = *key;
    reference.key_ready = true;
    return true;
}


std::string Interpreter::Impl::reference_key_text(Reference const& reference)
{
    return reference.key_ready ? key_description(reference.key) : self.describe(reference.key_value);
}


Environment::Binding const* Interpreter::Impl::imported_binding(Environment::Binding const& import)
{
    Environment::Binding const* binding = &import;
    for (int hops = 0; binding->import_module != nullptr && hops < 64; ++hops) {
        Environment* target = binding->import_module->environment();
        binding = target != nullptr ? target->find(binding->import_name) : nullptr;
        if (binding == nullptr)
            return nullptr;
    }
    return binding;
}

// GetValue (§6.2.5.5).
std::optional<Value> Interpreter::Impl::get_value(Reference& reference, bool strict)
{
    switch (reference.kind) {
    case Reference::Kind::Value:
        return reference.base;
    case Reference::Kind::Unresolvable:
        // A `with` object's [[HasProperty]] may have thrown while the
        // reference was being resolved; that throw is the outcome, not a
        // ReferenceError about the name.
        if (self.has_exception())
            return std::nullopt;
        return self.throw_reference_error(reference.name->to_utf8() + " is not defined");
    case Reference::Kind::Scoped: {
        Environment::Binding const* binding = &reference.environment->binding_at(reference.slot);
        JsString* const name = binding->name;
        if (binding->import_module != nullptr)
            binding = imported_binding(*binding);
        if (binding == nullptr || !binding->initialized)
            return self.throw_reference_error("Cannot access '" + (name ? name->to_utf8() : std::string()) + "' before initialization");
        return binding->value;
    }
    case Reference::Kind::Local:
        // A register is the running frame's: the machine reads it itself.
        return self.throw_type_error("internal: a register read outside its frame");
    case Reference::Kind::Binding: {
        Environment::Binding const* binding = reference.environment->find(reference.name);
        if (binding == nullptr)
            return self.throw_reference_error(reference.name->to_utf8() + " is not defined");
        // An import binding reads the exporting module's binding, live
        // (§9.1.1.5.1 GetBindingValue): its dead zone crosses the import,
        // and a module whose environment does not exist yet is one too.
        if (binding->import_module != nullptr)
            binding = imported_binding(*binding);
        if (binding == nullptr || !binding->initialized)
            return self.throw_reference_error("Cannot access '" + reference.name->to_utf8() + "' before initialization");
        return binding->value;
    }
    case Reference::Kind::ObjectEnvironment: {
        // §9.1.1.2.6: the property may be gone by now; strict code
        // notices, sloppy code reads undefined.
        Object* object = reference.environment->object();
        std::optional<bool> const has = self.has_property(*object, reference.key);
        if (!has)
            return std::nullopt;
        if (!*has) {
            if (strict)
                return self.throw_reference_error(reference.name->to_utf8() + " is not defined");
            return Value::undefined();
        }
        return self.get(*object, reference.key);
    }
    case Reference::Kind::Property: {
        if (reference.base.is_nullish())
            return self.throw_type_error("Cannot read properties of " + std::string(reference.base.is_null() ? "null" : "undefined")
                + " (reading '" + reference_key_text(reference) + "')");
        if (!ensure_key(reference))
            return std::nullopt;
        return self.get(reference.base, reference.key);
    }
    case Reference::Kind::Super: {
        // §13.3.7.3: the home object's prototype, `this` receiving.
        if (reference.base.is_nullish())
            return self.throw_type_error("Cannot read properties of null (reading '" + reference_key_text(reference) + "')");
        if (!ensure_key(reference))
            return std::nullopt;
        return reference.base.as_object()->get(self, reference.key, reference.this_value);
    }
    case Reference::Kind::Private:
        return private_get(reference.base, reference.key);
    }
    return Value::undefined();
}


bool Interpreter::Impl::set_mutable_binding(Environment::Binding& binding, Value const& value, bool strict)
{
    if (!binding.initialized) {
        self.throw_reference_error("Cannot access '" + (binding.name ? binding.name->to_utf8() : std::string()) + "' before initialization");
        return false;
    }
    if (!binding.mutable_) {
        if (binding.strict || strict) {
            self.throw_type_error("Assignment to constant variable.");
            return false;
        }
        return true;
    }
    binding.value = value;
    return true;
}


// PutValue (§6.2.5.6).
bool Interpreter::Impl::put_value(Reference& reference, Value const& value, Context const& cx)
{
    switch (reference.kind) {
    case Reference::Kind::Value:
        self.throw_reference_error("Invalid left-hand side in assignment");
        return false;
    case Reference::Kind::Unresolvable: {
        // As in GetValue: a `with` object's `has` trap may already have
        // thrown while the name was being resolved.
        if (self.has_exception())
            return false;
        if (cx.strict) {
            self.throw_reference_error(reference.name->to_utf8() + " is not defined");
            return false;
        }
        return self.set(*self.global(), PropertyKey::atom(reference.name), value, false).has_value();
    }
    case Reference::Kind::Binding: {
        // SetMutableBinding (§9.1.1.1.5).
        Environment::Binding* binding = reference.environment->find(reference.name);
        if (binding == nullptr) {
            if (cx.strict) {
                self.throw_reference_error(reference.name->to_utf8() + " is not defined");
                return false;
            }
            reference.environment->declare(reference.name, value, true, true, true);
            return true;
        }
        return set_mutable_binding(*binding, value, cx.strict);
    }
    case Reference::Kind::Scoped:
        return set_mutable_binding(reference.environment->binding_at(reference.slot), value, cx.strict);
    case Reference::Kind::Local:
        self.throw_type_error("internal: a register written outside its frame");
        return false;
    case Reference::Kind::ObjectEnvironment: {
        // §9.1.1.2.5.
        Object* object = reference.environment->object();
        std::optional<bool> const has = self.has_property(*object, reference.key);
        if (!has)
            return false;
        if (!*has && cx.strict) {
            self.throw_reference_error(reference.name->to_utf8() + " is not defined");
            return false;
        }
        return self.set(*object, reference.key, value, cx.strict).has_value();
    }
    case Reference::Kind::Property: {
        if (reference.base.is_nullish()) {
            self.throw_type_error("Cannot set properties of " + std::string(reference.base.is_null() ? "null" : "undefined")
                + " (setting '" + reference_key_text(reference) + "')");
            return false;
        }
        if (!ensure_key(reference))
            return false;
        return self.set(reference.base, reference.key, value, cx.strict).has_value();
    }
    case Reference::Kind::Private:
        return private_set(reference.base, reference.key, value);
    case Reference::Kind::Super: {
        if (reference.base.is_nullish()) {
            self.throw_type_error("Cannot set properties of null (setting '" + reference_key_text(reference) + "')");
            return false;
        }
        if (!ensure_key(reference))
            return false;
        std::optional<bool> const stored = reference.base.as_object()->set(self, reference.key, value, reference.this_value);
        if (!stored)
            return false;
        if (!*stored && cx.strict) {
            self.throw_type_error("Cannot assign to read only property '" + key_description(reference.key) + "' of object");
            return false;
        }
        return true;
    }
    }
    return false;
}


// The `this` a call through this reference gets (§13.3.6.2).
Value Interpreter::Impl::this_for_call(Reference const& reference)
{
    if (reference.kind == Reference::Kind::Super)
        return reference.this_value;
    if (reference.kind == Reference::Kind::Property || reference.kind == Reference::Kind::Private)
        return reference.base;
    if (reference.kind == Reference::Kind::ObjectEnvironment && reference.environment->is_with_environment())
        return Value::object(reference.environment->object());
    return Value::undefined();
}


// ---- functions
// SetFunctionName (§10.2.9): the `name` own property, with the
// accessor prefix when there is one; a symbol names as [description].
void Interpreter::Impl::set_function_name(Object& function, PropertyKey const& key, std::string_view prefix)
{
    std::u16string name;
    if (key.is_symbol()) {
        JsString const* description = key.as_symbol()->description();
        if (key.as_symbol()->is_private())
            name = description->data(); // §10.2.9 step 2.a: a Private Name's description as it is, `#x`
        else if (description)
            name = u"[" + description->data() + u"]";
    } else {
        name = heap().key_to_string(key)->data();
    }
    if (!prefix.empty())
        name = utf16_from_utf8(prefix) + u" " + name;
    Heap::NoCollect const guard(heap());
    function.put(PropertyKey::atom(atoms().name), Value::string(heap().string(std::move(name))), Configurable);
}


// The closure for a function expression or arrow (§15.2.5, §15.3.4).
// A named function expression binds its own name, immutably, in an
// environment of its own between the closure and its scope; generator
// and async function expressions too (§15.5.5, §15.8.5). A method's
// name is its key, not a binding.
std::optional<Value> Interpreter::Impl::make_closure(FunctionNode const& node, Context& cx, PropertyKey const* name_key, bool own_name_environment)
{
    Heap::NoCollect const guard(heap());
    Environment* scope = cx.lexical;
    if (own_name_environment && !node.is_arrow && !node.is_method && node.name != nullptr) {
        scope = new_environment(cx.lexical);
        Environment::Binding& binding = scope->declare(node.name, Value::undefined(), false, true);
        binding.strict = false;
    }
    ScriptFunction* function = self.new_script_function(node, scope, cx.private_environment);
    if (scope != cx.lexical)
        scope->find(node.name)->value = Value::object(function);
    if (name_key && node.name == nullptr)
        set_function_name(*function, *name_key);
    return Value::object(function);
}


// CreateUnmappedArgumentsObject / CreateMappedArgumentsObject
// (§10.4.4.6, §10.4.4.7). The mapped form aliases the parameters for
// sloppy functions with simple, distinct parameter lists; both carry
// %Array.prototype.values% as their @@iterator.
Object* Interpreter::Impl::make_arguments_object(ScriptFunction& function, Environment* environment, std::span<Value const> arguments, bool mapped)
{
    Heap::NoCollect const guard(heap());
    FunctionNode const& node = function.node();
    Object* object = nullptr;
    if (mapped) {
        // A simple list is mapped: argument i aliases the binding of
        // parameter i's name — and when a name is given twice, its last
        // parameter is the one aliased (§10.4.4.7 walks the names from the
        // end), the earlier ones staying plain. A name the environment does
        // not hold where expected stays unmapped.
        std::size_t const count = std::min(node.parameters.size(), arguments.size());
        std::vector<std::uint32_t> slots(count, ArgumentsObject::unmapped);
        for (std::size_t i = 0; i < count; ++i) {
            JsString* const name = node.parameters[i].name;
            bool last = true;
            for (std::size_t later = i + 1; later < node.parameters.size() && last; ++later)
                last = node.parameters[later].name != name;
            if (!last)
                continue;
            std::size_t const slot = environment->place_of(name);
            if (slot < environment->binding_count())
                slots[i] = static_cast<std::uint32_t>(slot);
        }
        object = heap().allocate<ArgumentsObject>(self.intrinsics().object_prototype, environment, std::move(slots));
    } else {
        object = heap().allocate<Object>(self.intrinsics().object_prototype, Object::Class::Arguments);
    }
    object->reserve_properties(arguments.size() + 3);
    for (std::size_t i = 0; i < arguments.size(); ++i)
        object->put(PropertyKey::index(static_cast<std::uint32_t>(i)), arguments[i]);
    object->put(PropertyKey::atom(atoms().length), Value::number(static_cast<double>(arguments.size())), builtin_attributes);
    object->put(PropertyKey::symbol(atoms().symbol_iterator), Value::object(self.intrinsics().array_prototype_values), builtin_attributes);
    if (mapped)
        object->put(PropertyKey::atom(atoms().callee), Value::object(&function), builtin_attributes);
    else
        object->put_accessor(PropertyKey::atom(atoms().callee), self.intrinsics().throw_type_error, self.intrinsics().throw_type_error, 0);
    return object;
}


// [[Call]] and [[Construct]] of a script function share this:
// PrepareForOrdinaryCall, OrdinaryCallBindThis and
// FunctionDeclarationInstantiation (§10.2.1, §10.2.1.2, §10.2.11), then
// the body.
std::optional<Value> Interpreter::Impl::call_script_function(ScriptFunction& function, Value const& this_argument,
    std::span<Value const> arguments, Object* new_target, PropertyKey const* field_key)
{
    // PrepareForOrdinaryCall (§10.2.1.1): the callee's realm is current for
    // the call, and the caller's comes back however it ends.
    RealmRecord* const caller_realm = self.m_realm;
    RealmScope const realm_scope(self, function.realm(), RealmScope::Code::Script);
    FunctionNode const& node = function.node();
    if (node.is_async && !node.is_generator)
        return call_async_function(function, this_argument, arguments);
    return run_script_function(function, this_argument, arguments, new_target, field_key, nullptr, caller_realm);
}

std::optional<Value> Interpreter::Impl::run_script_function(ScriptFunction& function, Value const& this_argument,
    std::span<Value const> arguments, Object* new_target, PropertyKey const* field_key, PromiseCapability const* async_capability,
    RealmRecord* caller_realm)
{
    FunctionNode const& node = function.node();
    Roots const roots(self);
    self.root(Value::object(&function));
    self.root(this_argument);
    for (Value const& argument : arguments)
        self.root(argument);

    // A function the parser resolved, with no direct eval and no with: the
    // prologue is the body's own bytecode.
    if (node.scope != nullptr && !node.dynamic) {
        CodeBlock const* code = compiled_body(node);
        if (code == nullptr)
            return std::nullopt;
        return run_resolved_function(function, *code, this_argument, arguments, new_target, field_key, async_capability, caller_realm);
    }

    // A default constructor (§15.7.14 step 14) runs no code of its own: a
    // base class's defines the instance's fields, a derived class's hands
    // its arguments to the parent and binds what that makes, with no
    // environment for either.
    if (node.is_default_constructor) {
        if (!node.is_derived_constructor) {
            if (new_target != nullptr && this_argument.is_object() && !initialize_instance_elements(*this_argument.as_object(), function))
                return std::nullopt;
            return Value::undefined();
        }
        Object* parent = function.prototype();
        Value const parent_value = parent ? Value::object(parent) : Value::undefined();
        if (!Interpreter::is_constructor(parent_value))
            return self.throw_type_error("Super constructor " + self.describe(parent_value) + " of anonymous class is not a constructor");
        std::optional<Value> const result = self.construct(parent_value, arguments, new_target);
        if (!result)
            return std::nullopt;
        self.root(*result);
        if (!initialize_instance_elements(*result->as_object(), function))
            return std::nullopt;
        return new_target != nullptr ? *result : Value::undefined();
    }

    // A function with a direct eval or a with (or one the parser did not
    // resolve): the prologue here, by name, since eval code and a with find
    // every binding by its name.
    Environment* variable = new_environment(function.scope());
    variable->set_function(&function);
    ContextScope scope(*this, Context { variable, variable, node.program, &function, node.is_strict, function.private_environment() });
    Context& cx = scope.context();

    if (!node.is_arrow) {
        if (node.is_derived_constructor) {
            // A derived constructor's `this` waits for super() (§10.2.1.1).
            variable->set_this_uninitialized();
        } else {
            // OrdinaryCallBindThis: sloppy code sees its realm's global
            // `this` for a nullish `this` and a wrapper for a primitive one.
            Value this_value = this_argument;
            if (!node.is_strict) {
                if (this_value.is_nullish()) {
                    this_value = Value::object(self.global_this());
                } else if (!this_value.is_object()) {
                    std::optional<Object*> const boxed = self.to_object(this_value);
                    if (!boxed)
                        return std::nullopt;
                    this_value = Value::object(*boxed);
                }
            }
            variable->set_this(this_value);
        }
        variable->set_new_target(new_target);
        // A base class constructor defines its fields on the fresh
        // instance before anything else runs (§10.2.2 step 6.b).
        if (node.is_class_constructor && !node.is_derived_constructor && new_target != nullptr && this_argument.is_object()) {
            if (!initialize_instance_elements(*this_argument.as_object(), function))
                return std::nullopt;
        }
    }

    // Parameters (steps 21–26). A simple list binds each name to its
    // argument, the last occurrence of a duplicated name winning; any
    // other list declares every name uninitialised first, so that a
    // default reading a later parameter finds its dead zone, and
    // binds them in order once the arguments object exists.
    // A simple list's names are the parameters themselves; only a list
    // with patterns needs them gathered. The record is sized once for what
    // this prologue declares — the parameters, the vars, the functions and
    // the arguments object — rather than grown a binding at a time.
    std::vector<JsString*> parameter_names;
    if (!node.has_simple_parameter_list)
        collect_parameter_names(node, parameter_names);
    variable->reserve(node.parameters.size() + node.declarations.vars.size() + node.declarations.functions.size() + 1);
    // Sloppy code with parameter expressions binds them in a record of
    // their own (step 20), so that a direct eval in a default declares
    // its vars in the callee's record beneath and finds the parameters
    // in between — a var named like one is its SyntaxError
    // (EvalDeclarationInstantiation step 3.d).
    Environment* parameter_env = variable;
    if (node.has_parameter_expressions && !node.is_strict) {
        parameter_env = new_environment(variable);
        parameter_env->reserve(parameter_names.size() + 1);
        cx.lexical = parameter_env;
    }
    if (node.has_simple_parameter_list) {
        for (std::size_t i = 0; i < node.parameters.size(); ++i) {
            Value const value = i < arguments.size() ? arguments[i] : Value::undefined();
            if (Environment::Binding* existing = variable->find(node.parameters[i].name))
                existing->value = value;
            else
                variable->declare(node.parameters[i].name, value);
        }
    } else {
        for (JsString* name : parameter_names)
            parameter_env->declare(name, Value::undefined(), true, false);
    }

    // The arguments object, when the body can reach it and nothing of
    // its own shadows it — a body declaration only does so without
    // parameter expressions (step 18); mapped only for a sloppy simple list.
    if (!node.is_arrow && (node.uses_arguments || node.has_direct_eval)) {
        bool shadowed = contains(parameter_names, atoms().arguments);
        if (node.has_simple_parameter_list) {
            for (Parameter const& parameter : node.parameters) {
                if (parameter.name == atoms().arguments)
                    shadowed = true;
            }
        }
        if (!node.has_parameter_expressions) {
            for (FunctionDeclaration const* declaration : node.declarations.functions) {
                if (declaration->function->name == atoms().arguments)
                    shadowed = true;
            }
            for (auto const& [name, is_const] : node.declarations.lexicals) {
                if (name == atoms().arguments)
                    shadowed = true;
            }
        }
        if (!shadowed) {
            bool const mapped = !node.is_strict && node.has_simple_parameter_list;
            Object* arguments_object = make_arguments_object(function, parameter_env, arguments, mapped);
            parameter_env->declare(atoms().arguments, Value::object(arguments_object), !node.is_strict, true);
        }
    }

    if (!node.has_simple_parameter_list && !run_parameter_block(node, parameter_env, arguments, cx))
        return std::nullopt;

    // Vars (steps 27–28): in the parameters' record unless a default
    // or a computed key could have made a closure there, in which case
    // they get a record of their own that such a closure cannot see;
    // a var named like a parameter starts with the parameter's value.
    Environment* var_env = variable;
    if (node.has_parameter_expressions) {
        var_env = new_environment(parameter_env);
        var_env->set_var_scope();
        cx.variable = var_env;
        for (JsString* name : node.declarations.vars) {
            if (var_env->find(name))
                continue;
            Environment::Binding const* parameter = parameter_env->find(name);
            var_env->declare(name, parameter ? parameter->value : Value::undefined());
        }
    } else {
        for (JsString* name : node.declarations.vars) {
            if (!variable->find(name))
                variable->declare(name, Value::undefined());
        }
    }

    // Top-level lexicals live in their own record when there are any,
    // so a direct eval's `var` can tell them apart from the vars.
    Environment* lexical = var_env;
    if (!node.declarations.lexicals.empty()) {
        lexical = new_environment(var_env);
        lexical->reserve(node.declarations.lexicals.size());
    }
    cx.lexical = lexical;
    for (FunctionDeclaration const* declaration : node.declarations.functions) {
        ScriptFunction* closure = self.new_script_function(*declaration->function, lexical, cx.private_environment);
        JsString* name = declaration->function->name;
        if (Environment::Binding* existing = var_env->find(name))
            existing->value = Value::object(closure);
        else
            var_env->declare(name, Value::object(closure));
    }
    for (auto const& [name, is_const] : node.declarations.lexicals)
        lexical->declare(name, Value::undefined(), !is_const, false);

    // A body that can suspend gets a frame of its own: a generator's
    // waits for its first next() (§15.5.2, §15.6.2 for the async kind), an
    // async function's runs to its first await (§15.8.4) — each with this
    // call's environments.
    if (node.is_generator)
        return node.is_async ? start_async_generator(function, cx) : start_generator(function, cx);
    if (async_capability != nullptr)
        return start_async(node, cx, *async_capability);

    // The body compiled and run on the bytecode machine, on the
    // environments this call's prologue made; a field initializer's key
    // rides on the frame, to name an anonymous function after.
    std::optional<Value> const value = run_compiled_body(function, cx, field_key);
    if (!value)
        return std::nullopt;
    // [[Construct]] of a derived class (§10.2.2 steps 9–12), back in the
    // caller's context: an object returned is the result, anything else but
    // undefined a TypeError, and undefined yields the `this` that super()
    // bound — each error made in the caller's realm.
    if (new_target != nullptr && node.is_derived_constructor) {
        if (value->is_object())
            return *value;
        RealmScope const caller(self, caller_realm);
        if (!value->is_undefined())
            return self.throw_type_error("Derived constructors may only return object or undefined");
        if (!variable->this_initialized())
            return self.throw_reference_error("Must call super constructor in derived class before accessing 'this' or returning from derived constructor");
        return variable->this_value();
    }
    return *value;
}


// ---- classes
// The [[HomeObject]] of the running method: the nearest non-arrow
// function's, arrows looking outward for theirs (§9.4.3).
Object* Interpreter::Impl::home_object_of(Context const& cx)
{
    for (Environment* e = cx.lexical; e != nullptr; e = e->outer()) {
        Function* function = e->function();
        if (function == nullptr)
            continue;
        auto* script = static_cast<ScriptFunction*>(function);
        if (script->node().is_arrow)
            continue;
        return script->home_object();
    }
    return nullptr;
}


std::optional<Reference> Interpreter::Impl::super_reference(Context const& cx, Value const* key_value, JsString* name)
{
    std::optional<Value> const this_value = resolve_this(cx.lexical);
    if (!this_value)
        return std::nullopt;
    return super_reference_of(*this_value, home_object_of(cx), key_value, name);
}


std::optional<Reference> Interpreter::Impl::super_reference_of(Value const& this_value, Object* home, Value const* key_value, JsString* name)
{
    Roots const roots(self);
    self.root(this_value);
    if (home == nullptr)
        return self.throw_syntax_error("'super' keyword unexpected here");
    Reference reference;
    reference.kind = Reference::Kind::Super;
    reference.this_value = this_value;
    Object* base = home->prototype();
    reference.base = base ? Value::object(base) : Value::null();
    if (key_value) {
        reference.key_value = *key_value;
        if (!key_value->is_object()) {
            std::optional<PropertyKey> const key = self.to_property_key(*key_value);
            if (!key)
                return std::nullopt;
            reference.key = *key;
            reference.key_ready = true;
        }
    } else {
        reference.key = heap().key(name);
        reference.key_ready = true;
    }
    return reference;
}


std::optional<Value> Interpreter::Impl::super_call(Context& cx, std::span<Value const> arguments)
{
    Environment* this_env = this_environment(cx.lexical);
    if (this_env == nullptr || this_env->function() == nullptr)
        return self.throw_syntax_error("'super' keyword unexpected here");
    auto* active = static_cast<ScriptFunction*>(this_env->function());
    Roots const roots(self);
    std::optional<Value> const result = super_construct(*active, this_env->new_target(), arguments);
    if (!result)
        return std::nullopt;
    self.root(*result);
    if (this_env->this_initialized())
        return self.throw_reference_error("Super constructor may only be called once");
    this_env->set_this(*result);
    if (!initialize_instance_elements(*result->as_object(), *active))
        return std::nullopt;
    return *result;
}


// SuperCall (§13.3.7.1) steps 1–5: the parent constructor, checked, then
// constructed with the running constructor's new.target.
std::optional<Value> Interpreter::Impl::super_construct(ScriptFunction& active, Object* new_target, std::span<Value const> arguments)
{
    Roots const roots(self);
    Object* parent = active.prototype();
    Value const parent_value = parent ? Value::object(parent) : Value::undefined();
    self.root(parent_value);
    if (!Interpreter::is_constructor(parent_value))
        return self.throw_type_error("Super constructor " + self.describe(parent_value) + " of anonymous class is not a constructor");
    if (new_target == nullptr)
        return self.throw_syntax_error("'super' keyword unexpected here");
    return self.construct(parent_value, arguments, new_target);
}


// NewTarget (§13.3.12.1): the running function's, undefined when it
// was called rather than constructed, and in global code.
Value Interpreter::Impl::evaluate_new_target(Context& cx)
{
    Environment* this_env = this_environment(cx.lexical);
    if (this_env == nullptr || this_env->new_target() == nullptr)
        return Value::undefined();
    return Value::object(this_env->new_target());
}


// A field initializer runs as a call with the instance as `this`, the
// field's key naming an anonymous function it evaluates to.
std::optional<Value> Interpreter::Impl::call_field_initializer(ScriptFunction& initializer, Value const& this_value, PropertyKey const& key)
{
    if (self.m_call_depth >= self.m_call_depth_limit)
        return self.throw_range_error("Maximum call stack size exceeded");
    if (!tick() || !stack_ok())
        return std::nullopt;
    ++self.m_call_depth;
    std::optional<Value> const result = call_script_function(initializer, this_value, {}, nullptr, &key);
    --self.m_call_depth;
    return result;
}


// ---- private names (§7.3.30–§7.3.33)
//
// A private element is a property keyed by the class's Private Name,
// found on the object alone — never up the prototype chain — and never
// listed (Object::own_keys skips the key). A private method is a frozen
// data property, so a write to it is the TypeError the specification
// asks for; a private accessor is an accessor.
std::string Interpreter::Impl::private_name_text(PropertyKey const& key)
{
    JsString const* description = key.as_symbol()->description();
    return description ? description->to_utf8() : std::string("#");
}


// PrivateGet (§7.3.32).
std::optional<Value> Interpreter::Impl::private_get(Value const& base, PropertyKey const& key)
{
    PropertyRef const element = base.is_object() ? base.as_object()->find_own(key) : PropertyRef();
    if (element == nullptr)
        return self.throw_type_error("Cannot read private member " + private_name_text(key) + " from an object whose class did not declare it");
    if (!element->accessor)
        return element->value;
    if (element->getter == nullptr)
        return self.throw_type_error("'" + private_name_text(key) + "' was defined without a getter");
    return self.call(Value::object(element->getter), base, {});
}


// PrivateSet (§7.3.33).
bool Interpreter::Impl::private_set(Value const& base, PropertyKey const& key, Value const& value)
{
    PropertyRef const element = base.is_object() ? base.as_object()->find_own(key) : PropertyRef();
    if (element == nullptr) {
        self.throw_type_error("Cannot write private member " + private_name_text(key) + " to an object whose class did not declare it");
        return false;
    }
    if (element->accessor) {
        if (element->setter == nullptr) {
            self.throw_type_error("'" + private_name_text(key) + "' was defined without a setter");
            return false;
        }
        Value const arguments[1] = { value };
        return self.call(Value::object(element->setter), base, arguments).has_value();
    }
    if (!element->writable()) {
        self.throw_type_error("Private method '" + private_name_text(key) + "' is not writable");
        return false;
    }
    base.as_object()->write_own_value(key, value);
    return true;
}


// PrivateFieldAdd (§7.3.30): once per object, and never on an object
// that is no longer extensible (the 2025 rule) — a constructor that
// returns an object already carrying the field, or a sealed one, is
// refused.
bool Interpreter::Impl::private_field_add(Object& object, PropertyKey const& key, Value const& value)
{
    if (!object.is_extensible()) {
        self.throw_type_error("Cannot define private field " + private_name_text(key) + " on a non-extensible object");
        return false;
    }
    if (object.find_own(key) != nullptr) {
        self.throw_type_error("Cannot initialize " + private_name_text(key) + " twice on the same object");
        return false;
    }
    object.put(key, value, Writable);
    return true;
}


// PrivateMethodOrAccessorAdd (§7.3.31).
bool Interpreter::Impl::private_method_add(Object& object, PrivateMethod const& method)
{
    PropertyKey const key = PropertyKey::symbol(method.name);
    if (!object.is_extensible()) {
        self.throw_type_error("Cannot define private method " + private_name_text(key) + " on a non-extensible object");
        return false;
    }
    if (object.find_own(key) != nullptr) {
        self.throw_type_error("Cannot initialize private methods of class twice on the same object");
        return false;
    }
    if (method.method != nullptr)
        object.put(key, Value::object(method.method), frozen_attributes);
    else
        object.put_accessor(key, method.getter, method.setter, frozen_attributes);
    return true;
}


std::optional<Value> Interpreter::Impl::private_in(JsString* description, Value const& right, Context const& cx)
{
    if (!right.is_object())
        return self.throw_type_error("Cannot use 'in' operator to search for '" + description->to_utf8() + "' in " + self.describe(right));
    Symbol* name = cx.private_environment ? cx.private_environment->lookup(description) : nullptr;
    if (name == nullptr)
        return self.throw_syntax_error("Private field '" + description->to_utf8() + "' must be declared in an enclosing class");
    return Value::boolean(right.as_object()->find_own(PropertyKey::symbol(name)) != nullptr);
}


// DefineField (§7.3.33).
bool Interpreter::Impl::define_field(Object& receiver, ClassField const& field)
{
    Roots const roots(self);
    self.root(Value::object(&receiver));
    self.root(field.key.is_symbol() ? Value::symbol(field.key.as_symbol()) : Value::undefined());
    Value value = Value::undefined();
    if (field.initializer) {
        self.root(Value::object(field.initializer));
        std::optional<Value> const result = call_field_initializer(*field.initializer, Value::object(&receiver), field.key);
        if (!result)
            return false;
        value = *result;
    }
    self.root(value);
    if (field.key.is_symbol() && field.key.as_symbol()->is_private())
        return private_field_add(receiver, field.key, value);
    return self.create_data_property(receiver, field.key, value).has_value();
}


// InitializeInstanceElements (§7.3.34): the constructor's private
// methods and accessors, then its fields, in order.
bool Interpreter::Impl::initialize_instance_elements(Object& instance, ScriptFunction& constructor)
{
    Roots const roots(self);
    self.root(Value::object(&constructor));
    std::vector<PrivateMethod> const methods = constructor.private_methods();
    for (PrivateMethod const& method : methods) {
        if (!private_method_add(instance, method))
            return false;
    }
    std::vector<ClassField> const fields = constructor.fields();
    for (ClassField const& field : fields) {
        if (!define_field(instance, field))
            return false;
    }
    return true;
}


// The constructor function of a class (§15.7.14 steps 14–17): its
// [[Prototype]] is the parent class, its `prototype` the class's
// prototype object, immutable, and the two point at each other.
ScriptFunction* Interpreter::Impl::new_class_constructor(FunctionNode const& node, Environment* scope, Object* proto, Object* constructor_parent)
{
    Heap::NoCollect const guard(heap());
    auto* function = heap().allocate<ScriptFunction>(constructor_parent, node, scope, true);
    function->set_realm(self.current_realm());
    // `length` and `name` wait until looked for and then take their places
    // before `prototype`, which is the class's own object and is put now.
    function->defer_own_properties(false);
    function->put(PropertyKey::atom(atoms().prototype), Value::object(proto), frozen_attributes);
    proto->put(PropertyKey::atom(atoms().constructor), Value::object(function), builtin_attributes);
    function->set_home_object(proto);
    return function;
}


// ClassDefinitionEvaluation (§15.7.14): the heritage, the prototype
// object and the constructor, then every element in order — methods
// and accessors defined at once, instance fields recorded on the
// constructor, static fields and blocks run last with the class as
// `this` — the class's own name bound throughout its body.
// The class's scope (§15.7.14 steps 1–3): a record with the class name
// uninitialized, strict from here to the end; the private names come
// only with the heritage settled, since the heritage sees the outer ones.
ClassBuilder* Interpreter::Impl::class_scope(ClassNode const& node, Environment* outer, PrivateEnvironment* outer_private,
    bool outer_strict, PropertyKey const* name_key, bool make_environment)
{
    Heap::NoCollect const guard(heap());
    ClassBuilder* builder = heap().allocate<ClassBuilder>();
    builder->node = &node;
    builder->owns_class_env = make_environment;
    builder->class_env = make_environment ? new_environment(outer) : outer;
    if (node.name && make_environment)
        builder->class_env->declare(node.name, Value::undefined(), false, false);
    builder->outer_private = outer_private;
    builder->private_env = outer_private;
    builder->saved_strict = outer_strict;
    if (name_key) {
        builder->name_key = *name_key;
        builder->has_name_key = true;
    }
    return builder;
}

// Steps 4–14 with the heritage evaluated: the prototype's parent and the
// constructor's from it (null extends nothing), the class's Private
// Names — a fresh cell per declared `#x`, chained to the enclosing
// class's, in scope for everything the body makes — then the prototype
// and the constructor.
bool Interpreter::Impl::class_begin(ClassBuilder& builder, Value const* heritage)
{
    Roots const roots(self);
    ClassNode const& node = *builder.node;
    Object* proto_parent = self.intrinsics().object_prototype;
    Object* constructor_parent = self.intrinsics().function_prototype;
    if (node.has_heritage) {
        Value const superclass = heritage ? *heritage : Value::undefined();
        self.root(superclass);
        if (superclass.is_null()) {
            proto_parent = nullptr;
        } else if (!Interpreter::is_constructor(superclass)) {
            self.throw_type_error("Class extends value " + self.describe(superclass) + " is not a constructor or null");
            return false;
        } else {
            std::optional<Value> const parent_proto = self.get(superclass, PropertyKey::atom(atoms().prototype));
            if (!parent_proto)
                return false;
            if (parent_proto->is_object()) {
                proto_parent = parent_proto->as_object();
            } else if (parent_proto->is_null()) {
                proto_parent = nullptr;
            } else {
                self.throw_type_error("Class extends value does not have valid prototype property " + self.describe(*parent_proto));
                return false;
            }
            constructor_parent = superclass.as_object();
        }
    }
    bool has_private = false;
    for (ClassElement const& element : node.elements)
        has_private = has_private || element.is_private;
    if (has_private) {
        builder.private_env = heap().allocate<PrivateEnvironment>(builder.outer_private);
        for (ClassElement const& element : node.elements) {
            if (!element.is_private)
                continue;
            bool known = false;
            for (auto const& [description, name] : builder.private_env->names())
                known = known || description == element.key;
            if (!known)
                builder.private_env->add(element.key, heap().private_symbol(element.key));
        }
    }
    Object* proto = self.new_object();
    proto->set_prototype(proto_parent);
    builder.proto = proto;
    ScriptFunction* constructor = new_class_constructor(*node.constructor, builder.class_env, proto, constructor_parent);
    constructor->set_private_environment(builder.private_env);
    builder.constructor = constructor;
    if (!node.name && builder.has_name_key)
        set_function_name(*constructor, builder.name_key);
    return true;
}

// One element (steps 15–24), its computed key evaluated: a method or an
// accessor defined on the prototype or the class, a private one kept on
// the constructor's list, an instance field recorded for the
// constructor, a static field or block kept for the end.
bool Interpreter::Impl::class_element(ClassBuilder& builder, std::size_t index, Value const* key_value)
{
    Roots const roots(self);
    ClassElement const& element = builder.node->elements[index];
    Environment* const class_env = builder.class_env;
    PrivateEnvironment* const private_env = builder.private_env;
    ScriptFunction* const constructor = builder.constructor;
    Object* const proto = builder.proto;
    Object* target = element.is_static ? static_cast<Object*>(constructor) : proto;
    PropertyKey key;
    if (element.kind != ClassElement::Kind::StaticBlock) {
        if (element.computed_key) {
            Value const value = key_value ? *key_value : Value::undefined();
            self.root(value);
            std::optional<PropertyKey> const converted = self.to_property_key(value);
            if (!converted)
                return false;
            key = *converted;
            if (key.is_symbol())
                self.root(Value::symbol(key.as_symbol()));
        } else if (element.is_private) {
            key = PropertyKey::symbol(private_env->lookup(element.key));
        } else {
            key = heap().key(element.key);
        }
    }
    switch (element.kind) {
    case ClassElement::Kind::Method: {
        Heap::NoCollect const guard(heap());
        ScriptFunction* closure = self.new_script_function(*element.function, class_env, private_env);
        closure->set_home_object(target);
        set_function_name(*closure, key);
        if (element.is_private) {
            // A private method (§15.7.14 steps 22–23): a static one goes
            // on the class now; an instance one waits on the constructor
            // for each new object.
            PrivateMethod method;
            method.name = key.as_symbol();
            method.method = closure;
            if (!element.is_static)
                constructor->private_methods().push_back(method);
            else if (!private_method_add(*constructor, method))
                return false;
            return true;
        }
        // DefineMethodProperty: writable, configurable, not enumerable —
        // through validation, so a key the target already holds as
        // non-configurable (a static `['prototype']`) is a TypeError.
        return self.define_property_or_throw(*target, key, PropertyDescriptor::data(Value::object(closure), builtin_attributes)).has_value();
    }
    case ClassElement::Kind::Getter:
    case ClassElement::Kind::Setter: {
        Heap::NoCollect const guard(heap());
        ScriptFunction* accessor = self.new_script_function(*element.function, class_env, private_env);
        accessor->set_home_object(target);
        bool const is_getter = element.kind == ClassElement::Kind::Getter;
        set_function_name(*accessor, key, is_getter ? "get" : "set");
        if (element.is_private && !element.is_static) {
            // An instance private accessor joins its other half on the
            // constructor's list (§15.7.14 step 24).
            PrivateMethod* method = nullptr;
            for (PrivateMethod& candidate : constructor->private_methods()) {
                if (candidate.name == key.as_symbol())
                    method = &candidate;
            }
            if (method == nullptr) {
                constructor->private_methods().push_back(PrivateMethod {});
                method = &constructor->private_methods().back();
                method->name = key.as_symbol();
            }
            (is_getter ? method->getter : method->setter) = accessor;
            return true;
        }
        Object* getter = nullptr;
        Object* setter = nullptr;
        if (PropertyRef const existing = target->find_own(key); existing && existing->accessor) {
            getter = existing->getter;
            setter = existing->setter;
        }
        if (is_getter)
            getter = accessor;
        else
            setter = accessor;
        // A static private accessor is a frozen private element of the
        // class; a public one is configurable, and defined through
        // validation so a non-configurable key on the target throws.
        if (element.is_private) {
            target->put_accessor(key, getter, setter, frozen_attributes);
            return true;
        }
        return self.define_property_or_throw(*target, key, PropertyDescriptor::accessor(getter, setter, Configurable)).has_value();
    }
    case ClassElement::Kind::Field: {
        if (element.is_static) {
            builder.statics.push_back({ &element, key });
            return true;
        }
        Heap::NoCollect const guard(heap());
        ClassField field;
        field.key = key;
        if (element.function) {
            field.initializer = self.new_script_function(*element.function, class_env, private_env);
            field.initializer->set_home_object(proto);
        }
        constructor->fields().push_back(field);
        return true;
    }
    case ClassElement::Kind::StaticBlock:
        builder.statics.push_back({ &element, PropertyKey() });
        return true;
    }
    return true;
}

// Steps 25–31: the name bound in the class scope, then the static fields
// and blocks in order with the class as `this`; the constructor is the
// class's value.
std::optional<Value> Interpreter::Impl::class_finish(ClassBuilder& builder)
{
    Roots const roots(self);
    ClassNode const& node = *builder.node;
    ScriptFunction* const constructor = builder.constructor;
    if (node.name && builder.owns_class_env) {
        Environment::Binding* binding = builder.class_env->find(node.name);
        binding->value = Value::object(constructor);
        binding->initialized = true;
    }
    for (ClassBuilder::StaticElement const& item : builder.statics) {
        ScriptFunction* closure = nullptr;
        if (item.element->function) {
            Heap::NoCollect const guard(heap());
            closure = self.new_script_function(*item.element->function, builder.class_env, builder.private_env);
            closure->set_home_object(constructor);
        }
        if (closure)
            self.root(Value::object(closure));
        if (item.element->kind == ClassElement::Kind::StaticBlock) {
            if (!self.call(Value::object(closure), Value::object(constructor), {}))
                return std::nullopt;
            continue;
        }
        ClassField field;
        field.key = item.key;
        field.initializer = closure;
        if (!define_field(*constructor, field))
            return std::nullopt;
    }
    return Value::object(constructor);
}


// BoundNames (§8.2.1) of a target.
void Interpreter::Impl::collect_bound_names(Expression const* target, std::vector<JsString*>& out)
{
    if (target->type == NodeType::Identifier) {
        out.push_back(static_cast<Identifier const*>(target)->name);
    } else if (target->type == NodeType::ArrayPattern) {
        auto const& pattern = *static_cast<ArrayPattern const*>(target);
        for (PatternElement const& element : pattern.elements) {
            if (element.target)
                collect_bound_names(element.target, out);
        }
        if (pattern.rest)
            collect_bound_names(pattern.rest, out);
    } else if (target->type == NodeType::ObjectPattern) {
        auto const& pattern = *static_cast<ObjectPattern const*>(target);
        for (PatternProperty const& property : pattern.properties)
            collect_bound_names(property.target, out);
        if (pattern.rest)
            collect_bound_names(pattern.rest, out);
    }
    // A member expression binds nothing.
}


void Interpreter::Impl::collect_bound_names(JsString* name, Expression const* pattern, std::vector<JsString*>& out)
{
    if (name)
        out.push_back(name);
    else if (pattern)
        collect_bound_names(pattern, out);
}


void Interpreter::Impl::collect_parameter_names(FunctionNode const& node, std::vector<JsString*>& out)
{
    for (Parameter const& parameter : node.parameters)
        collect_bound_names(parameter.name, parameter.pattern, out);
}


// InitializeReferencedBinding for a name declared, uninitialised, in
// `env` or one of its outers.
bool Interpreter::Impl::initialize_binding(JsString* name, Value const& value, Environment* env)
{
    Environment::Binding* binding = nullptr;
    for (Environment* e = env; e != nullptr && binding == nullptr; e = e->outer())
        binding = e->find(name);
    if (binding == nullptr) {
        self.throw_reference_error(name->to_utf8() + " is not defined");
        return false;
    }
    binding->value = value;
    binding->initialized = true;
    return true;
}


// CopyDataProperties (§7.3.25): the source's own enumerable properties,
// read one by one into data properties of the target; null and
// undefined copy nothing; the excluded keys are skipped.
bool Interpreter::Impl::copy_data_properties(Object& target, Value const& source, std::span<PropertyKey const> excluded)
{
    if (source.is_nullish())
        return true;
    Roots const roots(self);
    self.root(source);
    std::optional<Object*> const from = self.to_object(source);
    if (!from)
        return false;
    self.root(Value::object(*from));
    std::optional<std::vector<PropertyKey>> const keys = self.own_keys(**from);
    if (!keys)
        return false;
    for (PropertyKey const& key : *keys) {
        if (std::find(excluded.begin(), excluded.end(), key) != excluded.end())
            continue;
        if (key.is_symbol())
            self.root(Value::symbol(key.as_symbol()));
        std::optional<Listed> const listed = self.own_enumerability(**from, key);
        if (!listed)
            return false;
        if (*listed != Listed::Enumerable)
            continue;
        std::optional<Value> const value = self.get(**from, key);
        if (!value)
            return false;
        self.root(*value);
        if (!self.create_data_property(target, key, *value))
            return false;
    }
    return true;
}


// ---- declaration instantiation
// GlobalDeclarationInstantiation (§16.1.7).
bool Interpreter::Impl::global_declaration_instantiation(Program const& program, Context& cx)
{
    Object* global = self.global();
    for (auto const& [name, is_const] : program.declarations.lexicals) {
        std::string const text = name->to_utf8();
        if (realm().var_names.contains(name) || realm().global_lexical->find(name))
            { self.throw_syntax_error("Identifier '" + text + "' has already been declared"); return false; }
        // HasRestrictedGlobalProperty: a non-configurable global
        // property (undefined, NaN, Infinity) cannot be shadowed.
        std::optional<PropertyDescriptor> const existing = global->get_own_property(PropertyKey::atom(name));
        if (existing && !existing->configurable.value_or(false))
            { self.throw_syntax_error("Identifier '" + text + "' has already been declared"); return false; }
    }
    std::vector<JsString*> var_names;
    for (JsString* name : program.declarations.vars) {
        if (realm().global_lexical->find(name))
            { self.throw_syntax_error("Identifier '" + name->to_utf8() + "' has already been declared"); return false; }
        var_names.push_back(name);
    }
    // Functions, last declaration of a name first; each must be
    // declarable on the global object (§9.1.1.4.16).
    std::vector<FunctionDeclaration const*> functions;
    std::vector<JsString*> function_names;
    for (auto it = program.declarations.functions.rbegin(); it != program.declarations.functions.rend(); ++it) {
        JsString* name = (*it)->function->name;
        if (contains(function_names, name))
            continue;
        if (realm().global_lexical->find(name))
            { self.throw_syntax_error("Identifier '" + name->to_utf8() + "' has already been declared"); return false; }
        std::optional<PropertyDescriptor> const existing = global->get_own_property(PropertyKey::atom(name));
        bool declarable = true;
        if (!existing)
            declarable = global->is_extensible();
        else if (!existing->configurable.value_or(false))
            declarable = existing->is_data() && existing->writable.value_or(false) && existing->enumerable.value_or(false);
        if (!declarable)
            { self.throw_type_error("Cannot redefine global function '" + name->to_utf8() + "'"); return false; }
        function_names.push_back(name);
        functions.push_back(*it);
    }
    for (JsString* name : var_names) {
        if (contains(function_names, name))
            continue;
        if (!global->get_own_property(PropertyKey::atom(name)) && !global->is_extensible())
            { self.throw_type_error("Cannot define global variable '" + name->to_utf8() + "'"); return false; }
    }
    // A lexical binding stands in front of the global object's property of
    // its name: what the caches answered from such a property is answered
    // no more (a name the global object has not is cached nowhere).
    bool shadows = false;
    for (auto const& [name, is_const] : program.declarations.lexicals) {
        realm().global_lexical->declare(name, Value::undefined(), !is_const, false);
        shadows = shadows || global->shape()->find(PropertyKey::atom(name)) != nullptr;
    }
    if (shadows) {
        global->shadowed();
        ++realm().lexical_generation;
    }
    for (FunctionDeclaration const* declaration : functions) {
        JsString* name = declaration->function->name;
        ScriptFunction* closure = self.new_script_function(*declaration->function, realm().global_lexical, cx.private_environment);
        Roots const roots(self);
        self.root(Value::object(closure));
        if (!create_global_function_binding(name, Value::object(closure), false))
            return false;
    }
    for (JsString* name : var_names) {
        if (!create_global_var_binding(name, false))
            return false;
    }
    (void)cx;
    return true;
}


// CreateGlobalFunctionBinding (§9.1.1.4.18).
bool Interpreter::Impl::create_global_function_binding(JsString* name, Value const& value, bool deletable)
{
    Object* global = self.global();
    PropertyKey const key = PropertyKey::atom(name);
    std::optional<PropertyDescriptor> const existing = global->get_own_property(key);
    PropertyDescriptor desc;
    if (!existing || existing->configurable.value_or(false)) {
        desc = PropertyDescriptor::data(value, static_cast<std::uint8_t>(Writable | Enumerable | (deletable ? Configurable : 0)));
    } else {
        desc.value = value;
    }
    if (!self.define_property_or_throw(*global, key, desc))
        return false;
    if (!self.set(*global, key, value, false))
        return false;
    realm().var_names.insert(name);
    return true;
}


// CreateGlobalVarBinding (§9.1.1.4.17).
bool Interpreter::Impl::create_global_var_binding(JsString* name, bool deletable)
{
    Object* global = self.global();
    PropertyKey const key = PropertyKey::atom(name);
    if (!global->get_own_property(key) && global->is_extensible()) {
        PropertyDescriptor const desc = PropertyDescriptor::data(Value::undefined(), static_cast<std::uint8_t>(Writable | Enumerable | (deletable ? Configurable : 0)));
        if (!self.define_property_or_throw(*global, key, desc))
            return false;
    }
    realm().var_names.insert(name);
    return true;
}


// BlockDeclarationInstantiation (§14.2.3), with B.3.2.1's hoisting
// already settled by the parser.
void Interpreter::Impl::instantiate_block(Declarations const& declarations, Environment* environment, PrivateEnvironment* private_environment)
{
    for (auto const& [name, is_const] : declarations.lexicals)
        environment->declare(name, Value::undefined(), !is_const, false);
    for (FunctionDeclaration const* declaration : declarations.functions) {
        JsString* name = declaration->function->name;
        ScriptFunction* closure = self.new_script_function(*declaration->function, environment, private_environment);
        if (Environment::Binding* existing = environment->find(name))
            existing->value = Value::object(closure);
        else
            environment->declare(name, Value::object(closure));
    }
}


// EvalDeclarationInstantiation (§19.2.1.3).
bool Interpreter::Impl::eval_declaration_instantiation(Program const& program, Environment* variable, Environment* lexical, bool strict,
    PrivateEnvironment* private_environment)
{
    bool const global_scope = variable->is_object_environment();
    if (!strict) {
        std::vector<JsString*> names = program.declarations.vars;
        for (FunctionDeclaration const* declaration : program.declarations.functions)
            names.push_back(declaration->function->name);
        if (global_scope) {
            for (JsString* name : names) {
                if (realm().global_lexical->find(name))
                    { self.throw_syntax_error("Identifier '" + name->to_utf8() + "' has already been declared"); return false; }
            }
        }
        // A var may not cross a lexical declaration of the same name
        // between here and the var scope.
        for (Environment* e = lexical->outer(); e != nullptr && e != variable; e = e->outer()) {
            if (e->is_object_environment())
                continue;
            for (JsString* name : names) {
                if (e->find(name))
                    { self.throw_syntax_error("Identifier '" + name->to_utf8() + "' has already been declared"); return false; }
            }
        }
    }
    std::vector<FunctionDeclaration const*> functions;
    std::vector<JsString*> function_names;
    for (auto it = program.declarations.functions.rbegin(); it != program.declarations.functions.rend(); ++it) {
        JsString* name = (*it)->function->name;
        if (contains(function_names, name))
            continue;
        if (global_scope) {
            std::optional<PropertyDescriptor> const existing = self.global()->get_own_property(PropertyKey::atom(name));
            bool declarable = true;
            if (!existing)
                declarable = self.global()->is_extensible();
            else if (!existing->configurable.value_or(false))
                declarable = existing->is_data() && existing->writable.value_or(false) && existing->enumerable.value_or(false);
            if (!declarable)
                { self.throw_type_error("Cannot redefine global function '" + name->to_utf8() + "'"); return false; }
        }
        function_names.push_back(name);
        functions.push_back(*it);
    }
    for (JsString* name : program.declarations.vars) {
        if (global_scope && !contains(function_names, name)) {
            if (!self.global()->get_own_property(PropertyKey::atom(name)) && !self.global()->is_extensible())
                { self.throw_type_error("Cannot define global variable '" + name->to_utf8() + "'"); return false; }
        }
    }
    for (auto const& [name, is_const] : program.declarations.lexicals)
        lexical->declare(name, Value::undefined(), !is_const, false);
    for (FunctionDeclaration const* declaration : functions) {
        JsString* name = declaration->function->name;
        ScriptFunction* closure = self.new_script_function(*declaration->function, lexical, private_environment);
        Roots const roots(self);
        self.root(Value::object(closure));
        if (global_scope) {
            if (!create_global_function_binding(name, Value::object(closure), true))
                return false;
        } else if (Environment::Binding* existing = variable->find(name)) {
            existing->value = Value::object(closure);
        } else {
            variable->declare(name, Value::object(closure), true, true, true);
        }
    }
    for (JsString* name : program.declarations.vars) {
        if (global_scope) {
            if (!create_global_var_binding(name, true))
                return false;
        } else if (!variable->find(name)) {
            variable->declare(name, Value::undefined(), true, true, true);
        }
    }
    return true;
}


// The var environment a direct eval declares into: the nearest
// function environment, or the global object's.
Environment* Interpreter::Impl::variable_environment_of(Environment* environment)
{
    for (Environment* e = environment; e != nullptr; e = e->outer()) {
        if (e->function() != nullptr || e->is_var_scope())
            return e;
        if (e->is_object_environment() && !e->is_with_environment())
            return e;
    }
    return self.intrinsics().global_environment;
}


// PerformEval (§19.2.1.1) for both the direct and the indirect form.
std::optional<Value> Interpreter::Impl::perform_eval(std::u16string_view source, Environment* scope, bool strict_caller, Value this_value, bool direct,
    PrivateEnvironment* private_environment, Program const* caller)
{
    // PerformEval step 2: HostEnsureCanCompileStrings.
    if (self.on_compile_strings) {
        if (std::optional<std::string> const refused = self.on_compile_strings())
            return self.throw_error(ErrorType::EvalError, *refused);
    }
    std::string program_name = "eval";
    if (self.on_compiled_string) {
        std::uint64_t const number = ++self.m_compiled_strings;
        program_name += "#" + std::to_string(number);
        self.on_compiled_string(number, direct ? u"eval" : u"eval (indirect)", u"", source);
    }
    ParseOptions options;
    options.eval = true;
    options.strict = direct && strict_caller;
    if (direct) {
        // §19.2.1.1 step 6: the eval code may name the private names of
        // every class body it runs inside.
        for (PrivateEnvironment const* env = private_environment; env != nullptr; env = env->outer()) {
            for (auto const& [description, name] : env->names())
                options.private_names.emplace_back(description->view());
        }
    }
    Environment* variable = direct ? variable_environment_of(scope) : self.intrinsics().global_environment;
    if (direct) {
        // §19.2.1.1 steps 8–10: what `new.target`, `super` and
        // `arguments` may do in the eval code follows from the function
        // whose `this` it sees — an arrow's eval at the top level is
        // not in function code at all.
        Environment* this_env = this_environment(scope);
        if (this_env && this_env->function()) {
            FunctionNode const& fn = static_cast<ScriptFunction*>(this_env->function())->node();
            options.in_function = true;
            options.allow_super_property = fn.is_method;
            options.allow_super_call = fn.is_derived_constructor;
            options.in_field_initializer = fn.is_field_initializer || fn.is_static_block;
        }
    }
    auto const parse_started = std::chrono::steady_clock::now();
    Parser parser(heap(), std::u16string(source), options);
    std::unique_ptr<Program> program = parser.parse_program(std::move(program_name));
    self.note_parsed(source.size(), parse_started);
    if (!program) {
        ParseError const error = parser.error().value_or(ParseError { {}, "parse failed" });
        return self.throw_syntax_error(error.message);
    }
    bool const strict = options.strict || program->is_strict;
    Program const* tree = program.get();
    FunctionNode const* body = program_body(*program, strict);
    self.keep(std::move(program));
    // §19.2.1.1: the eval execution context's [[ScriptOrModule]] is the
    // one the running context has, which for a direct eval is the caller's.
    // This program is neither, so what it inherits is recorded against it —
    // not held on the context, because a function made here outlives the
    // eval and resolves its own `import()` against the same script or
    // module. The indirect form runs from the `eval` function, whose
    // context carries no script or module (§10.3.3), and passes none.
    if (direct && caller != nullptr)
        self.note_eval_referrer(*tree, caller);

    Environment* outer = direct ? scope : realm().global_lexical;
    Environment* lexical = new_environment(outer);
    if (strict)
        variable = lexical;
    if (!this_value.is_empty())
        lexical->set_this(this_value);
    // Eval code owns its own declarations: the function field stays
    // null so a block function's Annex B copy reads the eval's var list.
    PrivateEnvironment* const private_env = direct ? private_environment : nullptr;
    ContextScope context_scope(*this, Context { lexical, variable, tree, nullptr, strict, private_env });
    Context& cx = context_scope.context();
    if (!eval_declaration_instantiation(*tree, variable, lexical, strict, private_env))
        return std::nullopt;
    return run_compiled_node(*body, cx);
}

// The statement list of a script or an eval as a body the machine can run:
// a synthetic function node of the program's own — no parameters, nothing
// to instantiate, since the program's declarations were made by the
// caller — marked so the compiler tracks its completion value.
FunctionNode const* Interpreter::Impl::program_body(Program& program, bool strict)
{
    FunctionNode* body = program.make_function();
    body->body = program.body;
    body->declarations = program.declarations;
    body->is_strict = strict;
    body->is_constructable = false;
    body->is_program_body = true;
    return body;
}


std::optional<Value> Interpreter::Impl::evaluate_regexp(RegExpLiteral const& literal)
{
    // §13.2.7.3: a fresh RegExp object each time the literal is
    // evaluated — RegExpCreate itself, not a call of whatever the page has
    // made of the constructor. The pattern was read when the script was
    // parsed, and every evaluation shares that reading.
    return create_regexp(self, Value::string(literal.pattern), Value::string(literal.flags));
}


// GetTemplateObject (§13.2.8.4): the site's cooked strings as a frozen
// array whose `raw` is the frozen array of raw strings, made once.
std::optional<Object*> Interpreter::Impl::template_object(TemplateLiteral const& literal)
{
    if (auto const found = realm().template_objects.find(&literal); found != realm().template_objects.end())
        return found->second;
    Roots const roots(self);
    auto freeze = [&](ArrayObject& array) -> bool {
        PropertyDescriptor fixed;
        fixed.writable = false;
        fixed.configurable = false;
        for (std::uint32_t i = 0; i < array.length(); ++i) {
            if (!self.define_property_or_throw(array, PropertyKey::index(i), fixed))
                return false;
        }
        PropertyDescriptor length;
        length.writable = false;
        if (!self.define_property_or_throw(array, PropertyKey::atom(atoms().length), length))
            return false;
        array.prevent_extensions();
        return true;
    };
    std::vector<Value> cooked;
    std::vector<Value> raw;
    for (std::size_t i = 0; i < literal.raw.size(); ++i) {
        cooked.push_back(literal.cooked[i] ? Value::string(literal.cooked[i]) : Value::undefined());
        raw.push_back(Value::string(literal.raw[i]));
    }
    ArrayObject* raw_array = self.new_array(raw);
    self.root(Value::object(raw_array));
    ArrayObject* cooked_array = self.new_array(cooked);
    self.root(Value::object(cooked_array));
    if (!freeze(*raw_array))
        return std::nullopt;
    cooked_array->put(PropertyKey::atom(atoms().raw), Value::object(raw_array), frozen_attributes);
    if (!freeze(*cooked_array))
        return std::nullopt;
    realm().template_objects.emplace(&literal, cooked_array);
    return cooked_array;
}


std::optional<Value> Interpreter::Impl::delete_reference(Reference& reference, Context const& cx)
{
    switch (reference.kind) {
    case Reference::Kind::Value:
    case Reference::Kind::Unresolvable:
        return Value::boolean(true);
    case Reference::Kind::Local:
    case Reference::Kind::Scoped:
        // A declared binding (§9.1.1.1.7 DeleteBinding: not deletable).
        return Value::boolean(false);
    case Reference::Kind::Super:
        // §13.5.1.2 step 5.a: a super reference cannot be deleted.
        return self.throw_reference_error("Unsupported reference to 'super'");
    case Reference::Kind::Private:
        // §13.5.1.1: an early error the parser raises; nothing reaches here.
        return self.throw_syntax_error("Private fields can not be deleted");
    case Reference::Kind::Binding:
        return Value::boolean(reference.environment->remove(reference.name));
    case Reference::Kind::ObjectEnvironment: {
        std::optional<bool> const deleted = self.delete_property(*reference.environment->object(), reference.key);
        if (!deleted)
            return std::nullopt;
        return Value::boolean(*deleted);
    }
    case Reference::Kind::Property: {
        Roots const roots(self);
        self.root(reference.base);
        self.root(reference.key_value);
        if (reference.base.is_nullish())
            return self.throw_type_error("Cannot convert undefined or null to object");
        std::optional<Object*> const object = self.to_object(reference.base);
        if (!object)
            return std::nullopt;
        self.root(Value::object(*object));
        if (!ensure_key(reference))
            return std::nullopt;
        std::optional<bool> const deleted = self.delete_property(**object, reference.key);
        if (!deleted)
            return std::nullopt;
        if (!*deleted && cx.strict)
            return self.throw_type_error("Cannot delete property '" + key_description(reference.key) + "' of object");
        return Value::boolean(*deleted);
    }
    }
    return Value::boolean(true);
}


// The operator of a binary or compound-assignment expression applied
// to two evaluated operands (§13.6–§13.12, §13.15.3 ApplyStringOrNumericBinaryOperator).
// Two numbers under any operator but `in` and `instanceof`: the result
// the general path would reach after ToPrimitive and ToNumeric found
// nothing to do, computed at once — no conversion, no rooting, no
// allocation. The loop takes this path first; it answers nullopt for the
// two operators that need an object.
std::optional<Value> Interpreter::Impl::number_binary(BinaryOp op, double l, double r)
{
    switch (op) {
    case BinaryOp::Add:
        return Value::number(l + r);
    case BinaryOp::Subtract:
        return Value::number(l - r);
    case BinaryOp::Multiply:
        return Value::number(l * r);
    case BinaryOp::Divide:
        return Value::number(l / r);
    case BinaryOp::Remainder:
        return Value::number(std::fmod(l, r));
    case BinaryOp::Exponent:
        return Value::number(number_exponentiate(l, r));
    case BinaryOp::LeftShift:
    case BinaryOp::RightShift:
    case BinaryOp::UnsignedRightShift:
    case BinaryOp::BitwiseAnd:
    case BinaryOp::BitwiseOr:
    case BinaryOp::BitwiseXor: {
        std::int32_t const lnum = Interpreter::double_to_int32(l);
        std::uint32_t const rnum = Interpreter::double_to_uint32(r);
        auto const lbits = static_cast<std::uint32_t>(lnum);
        std::uint32_t const shift = rnum & 31u;
        switch (op) {
        case BinaryOp::LeftShift:
            return Value::int32(static_cast<std::int32_t>(lbits << shift));
        case BinaryOp::RightShift:
            return Value::int32(lnum >> shift);
        case BinaryOp::UnsignedRightShift:
            return Value::number(static_cast<double>(lbits >> shift));
        case BinaryOp::BitwiseAnd:
            return Value::int32(static_cast<std::int32_t>(lbits & rnum));
        case BinaryOp::BitwiseOr:
            return Value::int32(static_cast<std::int32_t>(lbits | rnum));
        default:
            return Value::int32(static_cast<std::int32_t>(lbits ^ rnum));
        }
    }
    // The comparisons: a NaN on either side makes every one of them false,
    // which is what the machine's own comparisons say of it too.
    case BinaryOp::Equal:
    case BinaryOp::StrictEqual:
        return Value::boolean(l == r);
    case BinaryOp::NotEqual:
    case BinaryOp::StrictNotEqual:
        return Value::boolean(!(l == r));
    case BinaryOp::Less:
        return Value::boolean(l < r);
    case BinaryOp::Greater:
        return Value::boolean(l > r);
    case BinaryOp::LessEqual:
        return Value::boolean(l <= r);
    case BinaryOp::GreaterEqual:
        return Value::boolean(l >= r);
    case BinaryOp::In:
    case BinaryOp::Instanceof:
        return std::nullopt;
    }
    return std::nullopt;
}

std::optional<Value> Interpreter::Impl::apply_binary(BinaryOp op, Value const& left, Value const& right)
{
    Roots const roots(self);
    self.root(left);
    self.root(right);
    switch (op) {
    case BinaryOp::Add: {
        // §13.15.3: primitives first, then a string on either side
        // concatenates, otherwise numbers add.
        std::optional<Value> const lprim = self.to_primitive(left);
        if (!lprim)
            return std::nullopt;
        self.root(*lprim);
        std::optional<Value> const rprim = self.to_primitive(right);
        if (!rprim)
            return std::nullopt;
        self.root(*rprim);
        if (lprim->is_string() || rprim->is_string()) {
            std::optional<JsString*> const lstr = self.to_string(*lprim);
            if (!lstr)
                return std::nullopt;
            self.root(Value::string(*lstr));
            std::optional<JsString*> const rstr = self.to_string(*rprim);
            if (!rstr)
                return std::nullopt;
            if ((*lstr)->is_empty())
                return Value::string(*rstr);
            if ((*rstr)->is_empty())
                return Value::string(*lstr);
            if ((*lstr)->length() + (*rstr)->length() > heap().max_string_length()) {
                self.throw_error(ErrorType::RangeError, "Invalid string length");
                return std::nullopt;
            }
            // The rope keeps both halves: the right one is rooted across
            // the allocation too.
            self.root(Value::string(*rstr));
            return Value::string(heap().concat(*lstr, *rstr));
        }
        std::optional<Value> const lnum = self.to_numeric(*lprim);
        if (!lnum)
            return std::nullopt;
        self.root(*lnum);
        std::optional<Value> const rnum = self.to_numeric(*rprim);
        if (!rnum)
            return std::nullopt;
        if (lnum->is_bigint() != rnum->is_bigint())
            return self.throw_type_error("Cannot mix BigInt and other types, use explicit conversions");
        if (lnum->is_bigint())
            return self.bigint(lnum->as_bigint()->value() + rnum->as_bigint()->value());
        return Value::number(lnum->as_number() + rnum->as_number());
    }
    case BinaryOp::Subtract:
    case BinaryOp::Multiply:
    case BinaryOp::Divide:
    case BinaryOp::Remainder:
    case BinaryOp::Exponent: {
        std::optional<Value> const lnum = self.to_numeric(left);
        if (!lnum)
            return std::nullopt;
        self.root(*lnum);
        std::optional<Value> const rnum = self.to_numeric(right);
        if (!rnum)
            return std::nullopt;
        if (lnum->is_bigint() != rnum->is_bigint())
            return self.throw_type_error("Cannot mix BigInt and other types, use explicit conversions");
        if (lnum->is_bigint()) {
            // §6.1.6.2: exact, with the two errors the integers can raise.
            BigInteger const& a = lnum->as_bigint()->value();
            BigInteger const& b = rnum->as_bigint()->value();
            switch (op) {
            case BinaryOp::Subtract:
                return self.bigint(a - b);
            case BinaryOp::Multiply:
                return self.bigint(a * b);
            case BinaryOp::Divide:
            case BinaryOp::Remainder: {
                std::optional<BigInteger> result
                    = op == BinaryOp::Divide ? BigInteger::divide(a, b) : BigInteger::remainder(a, b);
                if (!result)
                    return self.throw_range_error("Division by zero");
                return self.bigint(std::move(*result));
            }
            default: {
                BigInteger::Power power = BigInteger::power(a, b);
                if (power.negative_exponent)
                    return self.throw_range_error("Exponent must be positive");
                if (power.too_large)
                    return self.throw_range_error("Maximum BigInt size exceeded");
                return self.bigint(std::move(*power.value));
            }
            }
        }
        double const l = lnum->as_number();
        double const r = rnum->as_number();
        switch (op) {
        case BinaryOp::Subtract:
            return Value::number(l - r);
        case BinaryOp::Multiply:
            return Value::number(l * r);
        case BinaryOp::Divide:
            return Value::number(l / r);
        case BinaryOp::Remainder:
            return Value::number(std::fmod(l, r));
        default:
            return Value::number(number_exponentiate(l, r));
        }
    }
    case BinaryOp::LeftShift:
    case BinaryOp::RightShift:
    case BinaryOp::UnsignedRightShift:
    case BinaryOp::BitwiseAnd:
    case BinaryOp::BitwiseOr:
    case BinaryOp::BitwiseXor: {
        std::optional<Value> const lval = self.to_numeric(left);
        if (!lval)
            return std::nullopt;
        self.root(*lval);
        std::optional<Value> const rval = self.to_numeric(right);
        if (!rval)
            return std::nullopt;
        if (lval->is_bigint() != rval->is_bigint())
            return self.throw_type_error("Cannot mix BigInt and other types, use explicit conversions");
        if (lval->is_bigint()) {
            BigInteger const& a = lval->as_bigint()->value();
            BigInteger const& b = rval->as_bigint()->value();
            switch (op) {
            case BinaryOp::LeftShift:
            case BinaryOp::RightShift: {
                std::optional<BigInteger> result
                    = op == BinaryOp::LeftShift ? BigInteger::shift_left(a, b) : BigInteger::shift_right(a, b);
                if (!result)
                    return self.throw_range_error("Maximum BigInt size exceeded");
                return self.bigint(std::move(*result));
            }
            case BinaryOp::UnsignedRightShift:
                return self.throw_type_error("BigInts have no unsigned right shift, use >> instead");
            case BinaryOp::BitwiseAnd:
                return self.bigint(a & b);
            case BinaryOp::BitwiseOr:
                return self.bigint(a | b);
            default:
                return self.bigint(a ^ b);
            }
        }
        std::int32_t const lnum_value = Interpreter::double_to_int32(lval->as_number());
        std::uint32_t const rnum_value = Interpreter::double_to_uint32(rval->as_number());
        std::optional<std::int32_t> const lnum = lnum_value;
        std::optional<std::uint32_t> const rnum = rnum_value;
        auto const lbits = static_cast<std::uint32_t>(*lnum);
        std::uint32_t const shift = *rnum & 31u;
        switch (op) {
        case BinaryOp::LeftShift:
            return Value::number(static_cast<double>(static_cast<std::int32_t>(lbits << shift)));
        case BinaryOp::RightShift:
            return Value::number(static_cast<double>(*lnum >> shift));
        case BinaryOp::UnsignedRightShift:
            return Value::number(static_cast<double>(lbits >> shift));
        case BinaryOp::BitwiseAnd:
            return Value::number(static_cast<double>(static_cast<std::int32_t>(lbits & *rnum)));
        case BinaryOp::BitwiseOr:
            return Value::number(static_cast<double>(static_cast<std::int32_t>(lbits | *rnum)));
        default:
            return Value::number(static_cast<double>(static_cast<std::int32_t>(lbits ^ *rnum)));
        }
    }
    case BinaryOp::Equal:
    case BinaryOp::NotEqual: {
        std::optional<bool> const equal = self.loose_equals(left, right);
        if (!equal)
            return std::nullopt;
        return Value::boolean(op == BinaryOp::Equal ? *equal : !*equal);
    }
    case BinaryOp::StrictEqual:
        return Value::boolean(Interpreter::strict_equals(left, right));
    case BinaryOp::StrictNotEqual:
        return Value::boolean(!Interpreter::strict_equals(left, right));
    case BinaryOp::Less: {
        std::optional<std::optional<bool>> const r = self.less_than(left, right, true);
        if (!r)
            return std::nullopt;
        return Value::boolean(r->value_or(false));
    }
    case BinaryOp::Greater: {
        std::optional<std::optional<bool>> const r = self.less_than(right, left, false);
        if (!r)
            return std::nullopt;
        return Value::boolean(r->value_or(false));
    }
    case BinaryOp::LessEqual: {
        std::optional<std::optional<bool>> const r = self.less_than(right, left, false);
        if (!r)
            return std::nullopt;
        return Value::boolean(r->has_value() && !**r);
    }
    case BinaryOp::GreaterEqual: {
        std::optional<std::optional<bool>> const r = self.less_than(left, right, true);
        if (!r)
            return std::nullopt;
        return Value::boolean(r->has_value() && !**r);
    }
    case BinaryOp::In: {
        // §13.10.1: the right operand must be an object; then the
        // left becomes a key.
        if (!right.is_object())
            return self.throw_type_error("Cannot use 'in' operator to search for '" + self.describe(left) + "' in " + self.describe(right));
        std::optional<PropertyKey> const key = self.to_property_key(left);
        if (!key)
            return std::nullopt;
        std::optional<bool> const has = self.has_property(*right.as_object(), *key);
        if (!has)
            return std::nullopt;
        return Value::boolean(*has);
    }
    case BinaryOp::Instanceof: {
        std::optional<bool> const result = self.instance_of(left, right);
        if (!result)
            return std::nullopt;
        return Value::boolean(*result);
    }
    }
    return Value::undefined();
}


std::optional<BinaryOp> Interpreter::Impl::binary_for(AssignmentOp op)
{
    switch (op) {
    case AssignmentOp::Add: return BinaryOp::Add;
    case AssignmentOp::Subtract: return BinaryOp::Subtract;
    case AssignmentOp::Multiply: return BinaryOp::Multiply;
    case AssignmentOp::Divide: return BinaryOp::Divide;
    case AssignmentOp::Remainder: return BinaryOp::Remainder;
    case AssignmentOp::Exponent: return BinaryOp::Exponent;
    case AssignmentOp::LeftShift: return BinaryOp::LeftShift;
    case AssignmentOp::RightShift: return BinaryOp::RightShift;
    case AssignmentOp::UnsignedRightShift: return BinaryOp::UnsignedRightShift;
    case AssignmentOp::BitwiseAnd: return BinaryOp::BitwiseAnd;
    case AssignmentOp::BitwiseOr: return BinaryOp::BitwiseOr;
    case AssignmentOp::BitwiseXor: return BinaryOp::BitwiseXor;
    default: return std::nullopt;
    }
}


// CreatePerIterationEnvironment (§14.7.4.4): a fresh copy of the loop
// variables, so that closures made in one iteration keep its values.
void Interpreter::Impl::copy_iteration_environment(Context& cx, std::vector<JsString*> const& names)
{
    Environment* const previous = cx.lexical;
    Environment* copy = new_environment(previous->outer());
    for (JsString* name : names) {
        Environment::Binding const* binding = previous->find(name);
        copy->declare(name, binding ? binding->value : Value::undefined(), true, binding ? binding->initialized : true);
    }
    cx.lexical = copy;
}


bool Interpreter::Impl::enumerator_load(Enumerator& enumerator)
{
    enumerator.keys.clear();
    enumerator.next = 0;
    if (enumerator.object == nullptr)
        return true;
    // [[OwnPropertyKeys]] through the wrapper: a proxy's is the handler's
    // ownKeys trap (§10.5.11) and can throw. Only string keys are kept,
    // and those are atoms, so nothing here outlives its owner.
    std::optional<std::vector<PropertyKey>> const keys = self.own_keys(*enumerator.object);
    if (!keys)
        return false;
    for (PropertyKey const& key : *keys) {
        if (key.is_string())
            enumerator.keys.push_back(key);
    }
    return true;
}


// The next key as a string, or null when the chain is exhausted — or when
// an internal method threw: a module namespace's export read in its dead
// zone (§10.4.6.4), or one of a proxy's three traps this walk uses. The
// caller tells the cases apart by the exception pending.
JsString* Interpreter::Impl::enumerator_next(Enumerator& enumerator)
{
    while (enumerator.object != nullptr) {
        while (enumerator.next < enumerator.keys.size()) {
            PropertyKey const key = enumerator.keys[enumerator.next++];
            JsString* name = heap().key_to_string(key);
            if (enumerator.visited.contains(name))
                continue;
            std::optional<Listed> const listed = self.own_enumerability(*enumerator.object, key);
            if (!listed)
                return nullptr;
            if (*listed == Listed::Absent)
                continue;
            enumerator.visited.insert(name);
            if (*listed == Listed::Enumerable)
                return name;
        }
        // [[GetPrototypeOf]]: a proxy in the chain answers from its trap.
        std::optional<Object*> const next = self.get_prototype_of(*enumerator.object);
        if (!next)
            return nullptr;
        enumerator.object = *next;
        if (!enumerator_load(enumerator))
            return nullptr;
    }
    return nullptr;
}


// ---- tracing
void Interpreter::Impl::trace(Tracer& tracer)
{
    for (Cell* cell : optimized_cells)
        tracer.visit(cell);
    contexts.for_each([&tracer](Context const& context) {
        tracer.visit(context.lexical);
        tracer.visit(context.variable);
        tracer.visit(context.function);
        tracer.visit(context.private_environment);
    });
    for (std::size_t i = 0; i < vm_stacks.depth; ++i)
        vm_stacks.frames[i]->trace(tracer);
    for (ClassBuilder* builder : class_builders)
        tracer.visit(builder);
}


// ------------------------------------------------------- Interpreter

std::string Interpreter::stack_text(Value const& error, std::size_t most)
{
    std::string text = describe(error);
    Impl::VmStacks const& stacks = m_impl->vm_stacks;
    std::size_t listed = 0;
    for (std::size_t at = stacks.depth; at > 0 && listed < most; --at) {
        Frame const& frame = *stacks.frames[at - 1];
        // The engine's own code written in JS is native to a page: no frame.
        Program const* const program = frame.function != nullptr ? frame.function->node().program : frame.program;
        if (program != nullptr && program->internal)
            continue;
        ++listed;
        text += "\n    at ";
        // Where the frame is now, as the browsers give it: the statement
        // running (or the call it is waiting in); the function's own start
        // when the block kept no positions.
        std::optional<SourcePosition> now;
        if (frame.code != nullptr && frame.pc > 0)
            now = source_position_of(*frame.code, frame.pc - 1);
        if (frame.function == nullptr) {
            // A script's own statements, or an eval's.
            text += frame.program != nullptr && !frame.program->name.empty() ? frame.program->name : std::string("<script>");
            if (now)
                text += ":" + std::to_string(now->line) + ":" + std::to_string(now->column);
            continue;
        }
        FunctionNode const& node = frame.function->node();
        SourcePosition const position = now.value_or(node.position);
        std::string where = node.program != nullptr && !node.program->name.empty() ? node.program->name : std::string("<script>");
        where += ":" + std::to_string(position.line) + ":" + std::to_string(position.column);
        if (node.name != nullptr && node.name->length() > 0)
            text += node.name->to_utf8() + " (" + where + ")";
        else
            text += where;
    }
    return text;
}

std::string Interpreter::stack_lines_for_console(Value const& thrown)
{
    static bool const wanted = std::getenv("SASHFOLD_ERROR_STACKS") != nullptr;
    if (!wanted || !thrown.is_object() || !thrown.as_object()->is_error())
        return {};
    JsString const* const stack = static_cast<ErrorObject*>(thrown.as_object())->stack();
    if (stack == nullptr)
        return {};
    std::string const text = stack->to_utf8();
    std::size_t const first_line_end = text.find('\n');
    return first_line_end == std::string::npos ? std::string() : text.substr(first_line_end);
}

Interpreter::Interpreter()
    : m_heap(std::make_unique<Heap>())
    , m_impl(std::make_unique<Impl>(*this))
{
    m_heap->add_root_provider(this);
    m_heap->set_budget(&m_budget);
    m_symbol_registry = m_heap->allocate<Object>(nullptr);
    m_realm = create_realm();
    // SASHFOLD_VM_PROFILE=1: where the running goes, and what it runs.
    static bool const profile_asked = [] {
        char const* const value = std::getenv("SASHFOLD_VM_PROFILE");
        return value != nullptr && value[0] == '1';
    }();
    m_vm_profile = profile_asked;
    static bool const census_asked = [] {
        char const* const value = std::getenv("SASHFOLD_IC_CENSUS");
        return value != nullptr && value[0] == '1';
    }();
    if (census_asked)
        m_impl->cache_census = std::make_unique<Impl::CacheCensus>();
}

double* Interpreter::native_activity(Object const& function)
{
    ++m_account.native_calls;
    auto [entry, made] = m_account.natives.try_emplace(&function);
    Account::NativeTally& tally = entry->second;
    if (made) {
        // Its name as it was when first called: a data property no script
        // runs to read.
        if (PropertyRef const name = function.find_own(PropertyKey::atom(atoms().name)); name != nullptr && name->value.is_string())
            tally.name = name->value.as_string()->to_utf8();
        if (tally.name.empty())
            tally.name = "(anonymous)";
    }
    ++tally.calls;
    return &tally.ms;
}

RealmRecord* Interpreter::create_realm()
{
    // Nothing is collected while the realm is half built: its record is
    // reachable from no root until whoever asked for it keeps it.
    Heap::NoCollect const guard(*m_heap);
    RealmRecord* const previous = m_realm;
    RealmRecord* const realm = m_heap->allocate<RealmRecord>();
    realm->interpreter = this;
    m_realms.push_back(realm);
    m_realm = realm;
    install_intrinsics(*this);
    realm->global_lexical = m_heap->allocate<Environment>(realm->intrinsics.global_environment);
    m_realm = previous;
    return realm;
}

void Interpreter::release_realm(RealmRecord* realm)
{
    // The current realm stays: code runs in it, or a host has entered it.
    if (realm == m_realm)
        return;
    std::erase(m_realms, realm);
}

void Interpreter::set_global_this(RealmRecord& realm, Object* value)
{
    realm.global_this = value;
    Object* const global = realm.intrinsics.global;
    // The global environment record's binding for `this` in global code and
    // in an indirect eval, and the property.
    realm.intrinsics.global_environment->set_this(Value::object(value ? value : global));
    global->put(key("globalThis"), Value::object(value ? value : global), builtin_attributes);
}

void RealmRecord::trace(Tracer& tracer)
{
    Intrinsics const& i = intrinsics;
    tracer.visit(global_this);
    tracer.visit(host_kept);
    // Kept alive so that neither address can come to name another object.
    tracer.visit(array_iteration.values);
    tracer.visit(array_iteration.next);
    tracer.visit(i.global);
    tracer.visit(i.global_environment);
    tracer.visit(i.object_prototype);
    tracer.visit(i.function_prototype);
    tracer.visit(i.array_prototype);
    tracer.visit(i.string_prototype);
    tracer.visit(i.number_prototype);
    tracer.visit(i.boolean_prototype);
    tracer.visit(i.symbol_prototype);
    tracer.visit(i.bigint_prototype);
    tracer.visit(i.error_prototype);
    for (Object* prototype : i.error_prototypes)
        tracer.visit(prototype);
    tracer.visit(i.date_prototype);
    tracer.visit(i.regexp_prototype);
    tracer.visit(i.regexp_exec);
    tracer.visit(i.arguments_prototype);
    tracer.visit(i.object_constructor);
    tracer.visit(i.function_constructor);
    tracer.visit(i.array_constructor);
    tracer.visit(i.string_constructor);
    tracer.visit(i.number_constructor);
    tracer.visit(i.boolean_constructor);
    tracer.visit(i.symbol_constructor);
    tracer.visit(i.bigint_constructor);
    tracer.visit(i.error_constructor);
    for (Function* constructor : i.error_constructors)
        tracer.visit(constructor);
    tracer.visit(i.date_constructor);
    tracer.visit(i.regexp_constructor);
    tracer.visit(i.eval);
    tracer.visit(i.throw_type_error);
    tracer.visit(i.iterator_prototype);
    tracer.visit(i.iterator_constructor);
    tracer.visit(i.iterator_helper_prototype);
    tracer.visit(i.wrapped_iterator_prototype);
    tracer.visit(i.array_iterator_prototype);
    tracer.visit(i.string_iterator_prototype);
    tracer.visit(i.regexp_string_iterator_prototype);
    tracer.visit(i.weak_ref_prototype);
    tracer.visit(i.finalization_registry_prototype);
    tracer.visit(i.array_prototype_values);
    tracer.visit(i.map_prototype);
    tracer.visit(i.set_prototype);
    tracer.visit(i.weak_map_prototype);
    tracer.visit(i.weak_set_prototype);
    tracer.visit(i.map_iterator_prototype);
    tracer.visit(i.set_iterator_prototype);
    tracer.visit(i.promise_prototype);
    tracer.visit(i.promise_constructor);
    tracer.visit(i.aggregate_error_prototype);
    tracer.visit(i.aggregate_error_constructor);
    tracer.visit(i.suppressed_error_prototype);
    tracer.visit(i.suppressed_error_constructor);
    tracer.visit(i.disposable_stack_prototype);
    tracer.visit(i.async_disposable_stack_prototype);
    tracer.visit(i.generator_function_prototype);
    tracer.visit(i.generator_function);
    tracer.visit(i.generator_prototype);
    tracer.visit(i.async_function_prototype);
    tracer.visit(i.async_function);
    tracer.visit(i.async_iterator_prototype);
    tracer.visit(i.async_from_sync_iterator_prototype);
    tracer.visit(i.async_generator_function_prototype);
    tracer.visit(i.async_generator_function);
    tracer.visit(i.async_generator_prototype);
    tracer.visit(i.array_buffer_prototype);
    tracer.visit(i.array_buffer_constructor);
    tracer.visit(i.shared_array_buffer_prototype);
    tracer.visit(i.shared_array_buffer_constructor);
    tracer.visit(i.atomics);
    tracer.visit(i.scripted_array_methods);
    tracer.visit(i.typed_array_prototype);
    tracer.visit(i.typed_array_constructor);
    for (Object* prototype : i.typed_array_prototypes)
        tracer.visit(prototype);
    for (Function* constructor : i.typed_array_constructors)
        tracer.visit(constructor);
    tracer.visit(i.data_view_prototype);
    tracer.visit(i.data_view_constructor);
    tracer.visit(i.proxy_constructor);
    tracer.visit(i.intl);
    for (Object* prototype : i.intl_prototypes)
        tracer.visit(prototype);
    for (Function* constructor : i.intl_constructors)
        tracer.visit(constructor);
    tracer.visit(i.intl_fallback_symbol);
    tracer.visit(i.webassembly);
    for (Object* prototype : i.wasm_prototypes)
        tracer.visit(prototype);
    for (Function* constructor : i.wasm_constructors)
        tracer.visit(constructor);
    tracer.visit(i.wasm_js_tag);
    tracer.visit(i.math);
    tracer.visit(i.json);
    tracer.visit(global_lexical);
    for (JsString* name : var_names)
        tracer.visit(name);
    for (auto const& [site, object] : template_objects)
        tracer.visit(object);
    for (auto const& [key, record] : modules)
        tracer.visit(record);
}

Interpreter::~Interpreter()
{
    // No parse may intern into the heap past this point.
    if (m_script_preparer)
        m_script_preparer->detach();
    // The profile is said when the realm's interpreter ends, by every host.
    if (m_vm_profile && (m_account.vm_ms > 0 || m_account.natives_ms > 0))
        std::fputs(profile_text(25).c_str(), stderr);
    if (Heap::lazy_census_asked())
        std::fputs(lazy_census_text(std::getenv("SASHFOLD_LAZY_CENSUS_ALL") != nullptr ? 100000 : 40).c_str(), stderr);
    if (Impl::CacheCensus const* const census = m_impl->cache_census.get()) {
        std::fprintf(stderr, "prototype epoch: %u\n", m_heap->prototype_epoch());
        std::fprintf(stderr, "inline caches: %llu hits, %llu misses — a site's first run %llu, another shape %llu, megamorphic %llu, stale %llu; unrecorded %llu\n",
            static_cast<unsigned long long>(m_impl->ic_hits), static_cast<unsigned long long>(m_impl->ic_misses),
            static_cast<unsigned long long>(census->first), static_cast<unsigned long long>(census->other_shape),
            static_cast<unsigned long long>(census->megamorphic), static_cast<unsigned long long>(census->stale),
            static_cast<unsigned long long>(census->unrecorded));
        std::fprintf(stderr, "keyed caches: %llu lookups, %llu misses (answer kept %llu, none to keep %llu); %llu by the generic path\n",
            static_cast<unsigned long long>(m_impl->keyed_lookups), static_cast<unsigned long long>(m_impl->keyed_misses),
            static_cast<unsigned long long>(census->keyed_recorded), static_cast<unsigned long long>(census->keyed_unrecorded),
            static_cast<unsigned long long>(census->keyed_generic));
        std::vector<std::pair<std::uint64_t, std::string>> ranked;
        for (auto const& [name, count] : census->by_name)
            ranked.emplace_back(count, name);
        std::sort(ranked.rbegin(), ranked.rend());
        for (std::size_t i = 0; i < ranked.size() && i < 40; ++i)
            std::fprintf(stderr, "  %10llu  %s\n", static_cast<unsigned long long>(ranked[i].first), ranked[i].second.c_str());
    }
    m_heap->remove_root_provider(this);
}

std::string Interpreter::lazy_census_text(std::size_t rows) const
{
    // What was put off, what was asked for after all, and what was still
    // made at once, by name: the natives a definer made from closures or
    // asked for itself.
    Heap::LazyCensus const& census = m_heap->lazy_census();
    auto const percent = [](std::uint64_t part, std::uint64_t whole) {
        return whole == 0 ? 0.0 : 100.0 * static_cast<double>(part) / static_cast<double>(whole);
    };
    std::string text;
    char line[256];
    std::snprintf(line, sizeof line, "lazy: natives described %llu, made later %llu (%.1f%%), made at once %llu\n",
        static_cast<unsigned long long>(census.natives_described), static_cast<unsigned long long>(census.natives_made_later),
        percent(census.natives_made_later, census.natives_described), static_cast<unsigned long long>(census.natives_made_at_once));
    text += line;
    std::snprintf(line, sizeof line, "lazy: values described %llu, made %llu; groups of interfaces described %llu, run %llu\n",
        static_cast<unsigned long long>(census.values_described), static_cast<unsigned long long>(census.values_made),
        static_cast<unsigned long long>(census.groups_described), static_cast<unsigned long long>(census.groups_run));
    text += line;
    std::snprintf(line, sizeof line, "lazy: script functions %llu, prototype asked of %llu (%.1f%%), length or name asked %llu times\n",
        static_cast<unsigned long long>(census.script_functions), static_cast<unsigned long long>(census.prototypes_asked),
        percent(census.prototypes_asked, census.script_functions), static_cast<unsigned long long>(census.names_or_lengths_asked));
    text += line;
    std::vector<std::pair<std::string, std::uint32_t>> names(census.at_once_names.begin(), census.at_once_names.end());
    std::sort(names.begin(), names.end(), [](auto const& a, auto const& b) { return a.second != b.second ? a.second > b.second : a.first < b.first; });
    if (!names.empty())
        text += "lazy: made at once, by name:";
    for (std::size_t i = 0; i < names.size() && i < rows; ++i)
        text += " " + (names[i].first.empty() ? std::string("(anonymous)") : names[i].first) + "\xc3\x97" + std::to_string(names[i].second);
    if (names.size() > rows)
        text += " \xe2\x80\xa6 and " + std::to_string(names.size() - rows) + " more names";
    if (!names.empty())
        text += "\n";
    return text;
}

std::string Interpreter::profile_text(std::size_t rows) const
{
    // Where running went, the natives that took the most (each net of the
    // script it called back), and the instructions run most when the build
    // counts them.
    std::string text;
    char line[256];
    std::uint64_t instructions = 0;
    for (std::uint64_t count : m_account.executed)
        instructions += count;
    std::snprintf(line, sizeof line, "profile: run loop %.1f ms, natives %.1f ms in %zu calls, %llu instructions\n", m_account.vm_ms,
        m_account.natives_ms, m_account.native_calls, static_cast<unsigned long long>(instructions));
    text += line;
    std::vector<Account::NativeTally const*> natives;
    for (auto const& [function, tally] : m_account.natives)
        natives.push_back(&tally);
    std::sort(natives.begin(), natives.end(), [](auto const* a, auto const* b) { return a->ms > b->ms; });
    for (std::size_t i = 0; i < natives.size() && i < rows; ++i) {
        std::snprintf(line, sizeof line, "  native %-34s %9.2f ms %10zu calls\n", natives[i]->name.c_str(), natives[i]->ms, natives[i]->calls);
        text += line;
    }
    return text;
}

std::uint64_t Interpreter::cache_hits() const
{
    return m_impl->ic_hits;
}

std::uint64_t Interpreter::cache_misses() const
{
    return m_impl->ic_misses;
}

std::uint64_t Interpreter::keyed_cache_lookups() const
{
    return m_impl->keyed_lookups;
}

std::uint64_t Interpreter::keyed_cache_misses() const
{
    return m_impl->keyed_misses;
}

void Interpreter::clear_weak_roots()
{
    m_impl->clear_dead_feedback();
}

std::uint64_t Interpreter::keep_for_later(std::vector<Value> values)
{
    std::uint64_t const id = m_next_kept++;
    m_kept.emplace(id, std::move(values));
    return id;
}

std::vector<Value> Interpreter::take_kept(std::uint64_t id)
{
    auto const found = m_kept.find(id);
    if (found == m_kept.end())
        return {};
    std::vector<Value> values = std::move(found->second);
    m_kept.erase(found);
    return values;
}

void Interpreter::trace_roots(Tracer& tracer)
{
    m_roots.for_each([&tracer](Value const& value) { tracer.visit(value); });
    for (auto const& [id, values] : m_kept) {
        for (Value const& value : values)
            tracer.visit(value);
    }
    tracer.visit(m_exception);
    tracer.visit(m_realm);
    for (RealmRecord* realm : m_realms)
        tracer.visit(realm);
    tracer.visit(m_symbol_registry);
    for (Job const& job : m_jobs) {
        tracer.visit(job.argument);
        tracer.visit(job.then);
        tracer.visit(job.reaction.handler);
        tracer.visit(job.reaction.capability_promise);
        tracer.visit(job.reaction.capability_resolve);
        tracer.visit(job.reaction.capability_reject);
        tracer.visit(job.promise);
        for (Value const& argument : job.arguments)
            tracer.visit(argument);
    }
    for (TrackedRejection const& tracked : m_unhandled_rejections) {
        tracer.visit(tracked.promise);
        tracer.visit(tracked.realm);
    }
    for (std::vector<TrackedRejection> const& batch : m_rejection_batches) {
        for (TrackedRejection const& tracked : batch) {
            tracer.visit(tracked.promise);
            tracer.visit(tracked.realm);
        }
    }
    for (TrackedRejection const& tracked : m_reported_rejections) {
        tracer.visit(tracked.promise);
        tracer.visit(tracked.realm);
    }
    m_impl->trace(tracer);
}

void Interpreter::keep(std::unique_ptr<Program> program)
{
    m_programs.push_back(std::move(program));
}

Outcome Interpreter::run_script(std::u16string_view source, std::string name, bool internal)
{
    // ScriptEvaluation (§16.1.6): parse, instantiate the global
    // declarations, evaluate; a parse error is a thrown SyntaxError.
    if (m_call_depth == 0)
        m_stack_base = stack_position();
    if (internal) {
        if (auto const found = m_internal_programs.find(name); found != m_internal_programs.end() && found->second.utf16_units == source.size())
            return evaluate_script(*found->second.program, *found->second.body);
    }
    // A function's body is parsed at its first call (SASHFOLD_LAZY=0: all
    // of it now, the differential mode).
    ParseOptions options;
    options.lazy_functions = lazy_natives();
    auto const parse_started = std::chrono::steady_clock::now();
    Parser parser(*m_heap, std::u16string(source), options);
    std::unique_ptr<Program> program = parser.parse_program(name);
    note_parsed(source.size(), parse_started);
    if (!program) {
        ParseError const error = parser.error().value_or(ParseError { {}, "parse failed" });
        std::string message = error.message;
        if (!name.empty())
            message += " (" + name + ":" + std::to_string(error.position.line) + ":" + std::to_string(error.position.column) + ")";
        throw_syntax_error(message);
        Outcome outcome;
        outcome.ok = false;
        outcome.value = take_exception();
        outcome.parse_failed = true;
        return outcome;
    }
    program->internal = internal;
    Program const* tree = program.get();
    // The script's statement list is a synthetic body of the program's own
    // (kept with it for the realm's life), whose completion value the
    // compiler tracks.
    FunctionNode const* body = m_impl->program_body(*program, tree->is_strict);
    keep(std::move(program));
    if (internal) {
        InternalProgram& kept = m_internal_programs[name];
        kept.program = tree;
        kept.body = body;
        kept.utf16_units = source.size();
    }
    return evaluate_script(*tree, *body);
}

Outcome Interpreter::evaluate_script(Program const& tree, FunctionNode const& body)
{
    Outcome outcome;
    // The script's code is the incumbent realm's while it runs.
    RealmScope const script_realm(*this, nullptr, RealmScope::Code::Script);
    Impl::ContextScope scope(*m_impl, Context { m_realm->global_lexical, m_realm->intrinsics.global_environment, &tree, nullptr, tree.is_strict, nullptr });
    Context& cx = scope.context();
    if (!m_impl->global_declaration_instantiation(tree, cx)) {
        outcome.ok = false;
        outcome.value = take_exception();
        return outcome;
    }
    std::optional<Value> const value = m_impl->run_compiled_node(body, cx);
    if (!value) {
        outcome.ok = false;
        outcome.value = take_exception();
        return outcome;
    }
    outcome.ok = true;
    outcome.value = *value;
    return outcome;
}

bool Interpreter::set_script_preparer(std::shared_ptr<ScriptPreparer> preparer)
{
    if (m_script_preparer)
        m_script_preparer->detach();
    m_script_preparer = std::move(preparer);
    if (m_script_preparer) {
        // The options run_script parses with, so a program parsed ahead is
        // the program the page would have parsed.
        ParseOptions options;
        options.lazy_functions = lazy_natives();
        if (!m_script_preparer->attach(*m_heap, options)) {
            m_script_preparer = nullptr;
            return false;
        }
    }
    return true;
}

Outcome Interpreter::run_script(std::string_view utf8_source, std::string name, bool internal)
{
    // A script parsed off this thread as it arrived, from these bytes:
    // no parse here, and no UTF-16 copy of the text either.
    if (!internal && m_script_preparer) {
        if (std::optional<ScriptPreparer::Taken> taken = m_script_preparer->take(*m_heap, name, utf8_source)) {
            if (m_call_depth == 0)
                m_stack_base = stack_position();
            ++m_account.programs_parsed;
            m_account.source_code_units += taken->code_units;
            ++m_account.programs_parsed_ahead;
            m_account.parse_ahead_ms += taken->parse_ms;
            m_account.parse_ahead_wait_ms += taken->waited_ms;
            Program const* tree = taken->program.get();
            FunctionNode const* body = m_impl->program_body(*taken->program, tree->is_strict);
            keep(std::move(taken->program));
            return evaluate_script(*tree, *body);
        }
    }
    // An internal script already parsed needs no UTF-16 copy of its text.
    if (internal) {
        if (auto const found = m_internal_programs.find(name); found != m_internal_programs.end() && found->second.utf8_bytes == utf8_source.size()) {
            if (m_call_depth == 0)
                m_stack_base = stack_position();
            return evaluate_script(*found->second.program, *found->second.body);
        }
    }
    Outcome outcome = run_script(std::u16string_view(utf16_from_utf8(utf8_source)), name, internal);
    if (internal) {
        if (auto const found = m_internal_programs.find(name); found != m_internal_programs.end())
            found->second.utf8_bytes = utf8_source.size();
    }
    return outcome;
}

// ---- modules (§16.2)

void Interpreter::set_module_hooks(ModuleResolver resolver, ModuleFetcher fetcher)
{
    m_module_resolver = std::move(resolver);
    m_module_fetcher = std::move(fetcher);
}

void Interpreter::set_module_prefetcher(ModulePrefetcher prefetcher)
{
    m_module_prefetcher = std::move(prefetcher);
}

ModuleRecord* Interpreter::find_module(std::string_view key) const
{
    auto const found = m_realm->modules.find(std::string(key));
    return found == m_realm->modules.end() ? nullptr : found->second;
}

// ParseModule (§16.2.1.6.1): the Module goal's parse, then a record in
// the map — which roots it. The tree is kept with every other program's:
// a record goes with its realm, when a frame moves on, and the interpreter
// and what it compiled from the tree outlive it.
ModuleRecord* Interpreter::parse_module(std::u16string_view source, std::string key)
{
    if (ModuleRecord* existing = find_module(key))
        return existing;
    ParseOptions options;
    options.module = true;
    options.lazy_functions = lazy_natives();
    auto const parse_started = std::chrono::steady_clock::now();
    Parser parser(*m_heap, std::u16string(source), options);
    std::unique_ptr<Program> program = parser.parse_program(key);
    note_parsed(source.size(), parse_started);
    if (!program) {
        ParseError const error = parser.error().value_or(ParseError { {}, "parse failed" });
        std::string message = error.message;
        if (!key.empty())
            message += " (" + key + ":" + std::to_string(error.position.line) + ":" + std::to_string(error.position.column) + ")";
        throw_syntax_error(message);
        return nullptr;
    }
    ModuleRecord* record = m_heap->allocate<ModuleRecord>(key, *program);
    keep(std::move(program));
    m_realm->modules.emplace(std::move(key), record);
    // The tree is how the running code finds its own record: a function
    // carries the program it was written in, so `import()` in a function
    // of one module called from another resolves against the first.
    m_realm->module_programs.emplace(&record->program(), record);
    return record;
}

// GetActiveScriptOrModule (§9.4.1) as this engine keeps it.
ModuleRecord* Interpreter::module_of(Program const& program) const
{
    auto const found = m_realm->module_programs.find(&program);
    return found == m_realm->module_programs.end() ? nullptr : found->second;
}

// GetActiveScriptOrModule for code that may be eval code: an eval Program
// is not a script and not a module, so the answer is the program it
// inherited from the context the eval ran in (§19.2.1.1), which is where
// its relative specifiers resolve against. The loop costs nothing and
// spells out that a chain cannot go round: note_eval_referrer flattens one
// eval within another to the script or module at the end of it.
Program const* Interpreter::referrer_program(Program const* program) const
{
    while (program != nullptr) {
        auto const found = m_eval_referrers.find(program);
        if (found == m_eval_referrers.end())
            break;
        program = found->second;
    }
    return program;
}

void Interpreter::note_eval_referrer(Program const& eval_program, Program const* caller)
{
    Program const* const inherited = referrer_program(caller);
    if (inherited != nullptr && inherited != &eval_program)
        m_eval_referrers.emplace(&eval_program, inherited);
}

// HostLoadImportedModule (§16.2.1.8) for every request of the record and of
// what it brings in: the resolver names the module, the map answers one
// already parsed, the fetcher and the parser make the rest. The graph is
// walked a level at a time, as HTML's "fetch the descendants of a module
// script" does in parallel: each module, once parsed, tells the prefetcher
// every module it asks for that is not in the map yet, so that a level's
// fetches are all on their way before the first of them is waited for. A
// resolution or fetch failure is a TypeError, a parse failure the
// SyntaxError, either pending on return.
bool Interpreter::load_module(ModuleRecord& root)
{
    // The keys of a parsed module's requests that are still to be fetched,
    // handed to the prefetcher; a specifier that does not resolve is left
    // for the walk below to report.
    std::unordered_set<std::string> announced;
    auto const announce = [&](ModuleRecord& record) {
        if (!m_module_prefetcher || !m_module_resolver)
            return;
        for (ModuleRequest const& request : record.program().requested_modules) {
            if (record.imported_module(request.specifier) != nullptr || !request.attributes.empty())
                continue;
            std::string error;
            std::optional<std::string> const key = m_module_resolver(record.key(), request.specifier->to_utf8(), error);
            if (key && find_module(*key) == nullptr && announced.insert(*key).second)
                m_module_prefetcher(*key);
        }
    };
    std::deque<ModuleRecord*> waiting { &root };
    std::unordered_set<ModuleRecord*> walked { &root };
    announce(root);
    while (!waiting.empty()) {
        ModuleRecord& record = *waiting.front();
        waiting.pop_front();
        for (ModuleRequest const& request : record.program().requested_modules) {
            if (ModuleRecord* const known = record.imported_module(request.specifier)) {
                if (walked.insert(known).second)
                    waiting.push_back(known);
                continue;
            }
            std::string const specifier = request.specifier->to_utf8();
            if (!m_module_resolver || !m_module_fetcher) {
                throw_type_error("Cannot load module '" + specifier + "': this host loads no modules");
                return false;
            }
            // The only attribute a host understands is `type`, and no type
            // but JavaScript is written (JSON, CSS, text and bytes modules
            // are proposals or other items): refused by name, at load, as
            // the host's HostLoadImportedModule would.
            for (ImportAttribute const& attribute : request.attributes) {
                if (attribute.key->view() == u"type") {
                    throw_type_error("Cannot import '" + specifier + "' as a module of type '"
                        + attribute.value->to_utf8() + "': modules of that type are not supported yet");
                    return false;
                }
            }
            std::string error;
            std::optional<std::string> const key = m_module_resolver(record.key(), specifier, error);
            if (!key) {
                throw_type_error(error.empty() ? "Failed to resolve module specifier '" + specifier + "'" : error);
                return false;
            }
            ModuleRecord* dependency = find_module(*key);
            if (dependency == nullptr) {
                std::optional<std::u16string> const source = m_module_fetcher(*key, error);
                if (!source) {
                    throw_type_error(error.empty() ? "Failed to fetch module '" + *key + "'" : error);
                    return false;
                }
                dependency = parse_module(*source, *key);
                if (dependency == nullptr)
                    return false;
                announce(*dependency);
            }
            record.add_loaded_module(request.specifier, dependency);
            if (walked.insert(dependency).second)
                waiting.push_back(dependency);
        }
    }
    return true;
}

bool Interpreter::link_module(ModuleRecord& record)
{
    return record.link(*this);
}

std::optional<Value> Interpreter::evaluate_module(ModuleRecord& record)
{
    if (m_call_depth == 0)
        m_stack_base = stack_position();
    // The module's code is the incumbent realm's while it runs.
    RealmScope const script_realm(*this, nullptr, RealmScope::Code::Script);
    return record.evaluate(*this);
}

// AllImportAttributesSupported (§13.3.10.1): HostGetSupportedImportAttributes
// answers one key here, `type`, so a request carrying any other key is not
// supported and the request fails — there is no latitude to ignore it. What
// a `type` it does carry names is a separate question, asked at load: no
// module type but JavaScript is written here.
bool Interpreter::all_import_attributes_supported(std::span<ImportAttribute const> attributes, std::string const& specifier)
{
    for (ImportAttribute const& attribute : attributes) {
        if (attribute.key->view() == u"type")
            continue;
        throw_type_error("Cannot import '" + specifier + "' with the import attribute '" + attribute.key->to_utf8()
            + "': that attribute is not supported");
        return false;
    }
    return true;
}

// EvaluateImportCall (§13.3.10.1) from its fourth step on: the capability
// is made before anything else can fail, so the specifier's ToString, the
// options, the resolution, the fetch, the parse, the link and the
// evaluation all reject the promise this answers instead of throwing out
// of the expression. The operands were evaluated by the caller, which is
// where a throw still propagates.
std::optional<Value> Interpreter::perform_import_call(Program const* referrer, Value const& specifier, Value const& options)
{
    Roots const roots(*this);
    root(specifier);
    root(options);
    std::optional<PromiseCapability> const capability = new_promise_capability(*this, Value::object(m_realm->intrinsics.promise_constructor));
    if (!capability)
        return std::nullopt;
    root(capability->promise);
    root(capability->resolve);
    root(capability->reject);
    // IfAbruptRejectPromise, for every step below.
    auto reject_pending = [&]() -> std::optional<Value> {
        if (m_terminated)
            return std::nullopt;
        Value const thrown = take_exception();
        root(thrown);
        Value const arguments[1] = { thrown };
        if (!call(capability->reject, Value::undefined(), arguments))
            return std::nullopt;
        return capability->promise;
    };
    std::optional<JsString*> const specifier_string = to_string(specifier);
    if (!specifier_string)
        return reject_pending();
    root(Value::string(*specifier_string));
    std::string const specifier_text = (*specifier_string)->to_utf8();
    // The import attributes of the second argument: the own enumerable
    // string-keyed properties of its `with`, each value a string.
    std::vector<ImportAttribute> attributes;
    if (!options.is_undefined()) {
        if (!options.is_object()) {
            throw_type_error("The options of import('" + specifier_text + "') must be an object");
            return reject_pending();
        }
        std::optional<Value> const with = get(options, "with");
        if (!with)
            return reject_pending();
        root(*with);
        if (!with->is_undefined()) {
            if (!with->is_object()) {
                throw_type_error("The 'with' option of import('" + specifier_text + "') must be an object");
                return reject_pending();
            }
            Object& source = *with->as_object();
            for (PropertyKey const& key : source.own_keys()) {
                if (key.is_symbol())
                    continue;
                std::optional<Listed> const listed = own_enumerability(source, key);
                if (!listed)
                    return reject_pending();
                if (*listed != Listed::Enumerable)
                    continue;
                std::optional<Value> const value = get(*with, key);
                if (!value)
                    return reject_pending();
                JsString* name = m_heap->key_to_string(key);
                root(Value::string(name));
                if (!value->is_string()) {
                    throw_type_error("The import attribute '" + name->to_utf8() + "' must be a string");
                    return reject_pending();
                }
                root(*value);
                attributes.push_back(ImportAttribute { name, value->as_string() });
            }
        }
    }
    // AllImportAttributesSupported: an unsupported key is refused with a
    // TypeError of the capability's own, before the module is named to the
    // host at all. The values were checked as they were collected, which is
    // the order §13.3.10.1 reads them in.
    if (!all_import_attributes_supported(attributes, specifier_text))
        return reject_pending();
    // The referrer: the running module's key, or the name the host gave the
    // script. Eval code has neither of its own and answers with the script
    // or module it inherited, so a specifier in it resolves against the
    // same base as one written beside the eval.
    std::string referrer_key;
    if (Program const* const origin = referrer_program(referrer); origin != nullptr) {
        ModuleRecord* const record = module_of(*origin);
        referrer_key = record != nullptr ? record->key() : origin->name;
    }
    if (!load_imported_module(referrer_key, specifier_text, attributes, *capability))
        return std::nullopt;
    return capability->promise;
}

// HostLoadImportedModule (§16.2.1.8) for a dynamic request, and the
// continuation the specification hands it: load, link, evaluate, and then
// settle the capability with the module's namespace when the module's own
// evaluation promise fulfils — as a reaction on that promise, since a
// module may be waiting on something, not because it has already settled
// — or with the error of whichever phase failed.
bool Interpreter::load_imported_module(std::string const& referrer_key, std::string const& specifier,
    std::span<ImportAttribute const> attributes, PromiseCapability const& capability)
{
    Roots const roots(*this);
    root(capability.promise);
    root(capability.resolve);
    root(capability.reject);
    auto reject_pending = [&]() -> bool {
        if (m_terminated)
            return false;
        Value const thrown = take_exception();
        root(thrown);
        Value const arguments[1] = { thrown };
        return call(capability.reject, Value::undefined(), arguments).has_value();
    };
    // The only attribute a host here understands is `type`, and no type
    // but JavaScript is written: refused by name, as a static import of
    // the same attribute is refused at load.
    for (ImportAttribute const& attribute : attributes) {
        if (attribute.key->view() == u"type") {
            throw_type_error("Cannot import '" + specifier + "' as a module of type '" + attribute.value->to_utf8()
                + "': modules of that type are not supported yet");
            return reject_pending();
        }
    }
    if (!m_module_resolver || !m_module_fetcher) {
        throw_type_error("Cannot load module '" + specifier + "': this host loads no modules");
        return reject_pending();
    }
    std::string error;
    std::optional<std::string> const key = m_module_resolver(referrer_key, specifier, error);
    if (!key) {
        throw_type_error(error.empty() ? "Failed to resolve module specifier '" + specifier + "'" : error);
        return reject_pending();
    }
    ModuleRecord* record = find_module(*key);
    bool const fetched = record == nullptr;
    if (fetched) {
        std::optional<std::u16string> const source = m_module_fetcher(*key, error);
        if (!source) {
            throw_type_error(error.empty() ? "Failed to fetch module '" + *key + "'" : error);
            return reject_pending();
        }
        record = parse_module(*source, *key);
        if (record == nullptr)
            return reject_pending();
    }
    if (!load_module(*record))
        return reject_pending();
    // The module never runs inside the call that asks for it: the rest is a
    // reaction on the promise of its loading. (The map answers for the
    // record by its key, so the callback has no record to keep alive.)
    JsString* const name = m_heap->string(*key);
    root(Value::string(name));
    ClosureFunction* const rest = new_closure("", 0, { capability.promise, capability.resolve, capability.reject, Value::string(name) },
        [](Interpreter& in, ClosureFunction& self, Value const&, std::span<Value const>) -> std::optional<Value> {
            ModuleRecord* const loaded = in.find_module(self.slot(3).as_string()->to_utf8());
            if (loaded != nullptr && !in.finish_import(*loaded, PromiseCapability { self.slot(0), self.slot(1), self.slot(2) }))
                return std::nullopt;
            return Value::undefined();
        });
    root(Value::object(rest));
    if (fetched && m_import_task)
        m_import_task(Value::object(rest));
    else
        enqueue_microtask(Value::object(rest), {});
    return true;
}

bool Interpreter::finish_import(ModuleRecord& loaded, PromiseCapability const& capability)
{
    ModuleRecord* const record = &loaded;
    Roots const roots(*this);
    root(capability.promise);
    root(capability.resolve);
    root(capability.reject);
    auto reject_pending = [&]() -> bool {
        if (m_terminated)
            return false;
        Value const thrown = take_exception();
        root(thrown);
        Value const arguments[1] = { thrown };
        return call(capability.reject, Value::undefined(), arguments).has_value();
    };
    // Only a module that has never been linked is linked here. Running
    // InitializeEnvironment a second time would give the record a fresh
    // environment and leave the old one holding every value the module
    // had already initialised — and every importer's indirect bindings
    // pointing into a dead zone that never ends. A module importing
    // itself while its own body runs is exactly that case.
    if (record->status() == ModuleRecord::Status::Unlinked && !link_module(*record))
        return reject_pending();
    // The map is keyed, so a module already evaluated is not evaluated
    // again and one that threw answers its remembered error. A module
    // whose evaluation is under way already has the promise that will say
    // how it ended, and must not be started a second time.
    Value promise = record->evaluation_promise();
    if (promise.is_empty()) {
        std::optional<Value> const evaluated = evaluate_module(*record);
        if (!evaluated)
            return reject_pending();
        promise = *evaluated;
    }
    root(promise);
    // GetModuleNamespace: one object per record, whatever the evaluation
    // does next, so the reaction below has only to hand it over.
    Object* namespace_object = record->get_namespace(*this);
    root(Value::object(namespace_object));
    ClosureFunction* on_fulfilled = new_closure("", 1, { capability.resolve, Value::object(namespace_object) },
        [](Interpreter& in, ClosureFunction& self, Value const&, std::span<Value const>) -> std::optional<Value> {
            Value const arguments[1] = { self.slot(1) };
            if (!in.call(self.slot(0), Value::undefined(), arguments))
                return std::nullopt;
            return Value::undefined();
        });
    root(Value::object(on_fulfilled));
    ClosureFunction* on_rejected = new_closure("", 1, { capability.reject },
        [](Interpreter& in, ClosureFunction& self, Value const&, std::span<Value const> arguments) -> std::optional<Value> {
            Value const reason[1] = { arguments.empty() ? Value::undefined() : arguments[0] };
            if (!in.call(self.slot(0), Value::undefined(), reason))
                return std::nullopt;
            return Value::undefined();
        });
    root(Value::object(on_rejected));
    perform_then(*this, *static_cast<PromiseObject*>(promise.as_object()), Value::object(on_fulfilled),
        Value::object(on_rejected), std::nullopt);
    return true;
}

// ImportMeta : import.meta (§13.3.12): an ordinary object with no
// prototype, one per module record, made when the expression is first
// evaluated and given whatever properties the host adds then. The
// SyntaxError below is unreachable through the parser, which refuses
// `import.meta` outside module code; it is here so that a caller without
// a record cannot get an object that belongs to no module.
std::optional<Value> Interpreter::import_meta_for(Program const* referrer)
{
    Program const* const origin = referrer_program(referrer);
    ModuleRecord* const record = origin != nullptr ? module_of(*origin) : nullptr;
    if (record == nullptr)
        return throw_syntax_error("Cannot use 'import.meta' outside a module");
    if (Object* const existing = record->import_meta())
        return Value::object(existing);
    Roots const roots(*this);
    Object* meta = m_heap->allocate<Object>(nullptr);
    root(Value::object(meta));
    record->set_import_meta(meta);
    if (m_module_meta_hook)
        m_module_meta_hook(*this, *record, *meta);
    return Value::object(meta);
}

std::optional<Value> Interpreter::call(Value const& callee, Value const& this_value, std::span<Value const> arguments)
{
    if (!is_callable(callee))
        return throw_type_error(describe(callee) + " is not a function");
    // A function of numbers alone called with numbers: its answer. Nothing
    // in it can run script, make anything or throw, so there is nothing to
    // root, no realm to enter and no depth to count.
    {
        Function const& function = *static_cast<Function const*>(callee.as_object());
        if (Function::NumberUnary const unary = function.number_unary();
            unary != nullptr && !arguments.empty() && arguments[0].is_number())
            return Value::number(unary(arguments[0].as_number()));
        if (Function::NumberBinary const binary = function.number_binary();
            binary != nullptr && arguments.size() == 2 && arguments[0].is_number() && arguments[1].is_number())
            return Value::number(binary(arguments[0].as_number(), arguments[1].as_number()));
    }
    if (m_call_depth == 0)
        m_stack_base = stack_position();
    if (m_call_depth >= m_call_depth_limit)
        return throw_range_error("Maximum call stack size exceeded");
    Roots const roots(*this);
    root(callee);
    root(this_value);
    for (Value const& argument : arguments)
        root(argument);
    if (!m_impl->tick() || !m_impl->stack_ok())
        return std::nullopt;
    ++m_call_depth;
    std::optional<Value> const result = static_cast<Function*>(callee.as_object())->call(*this, this_value, arguments);
    --m_call_depth;
    return result;
}

std::optional<Value> Interpreter::call_rooted(Value const& callee, Value const& this_value, std::span<Value const> arguments)
{
    if (callee.is_object() && callee.as_object()->class_id() == Object::Class::Function && static_cast<Function*>(callee.as_object())->is_script()) {
        std::optional<Value> result;
        if (m_impl->call_plain(*static_cast<ScriptFunction*>(callee.as_object()), this_value, arguments, result))
            return result;
    }
    return call(callee, this_value, arguments);
}

std::optional<Value> Interpreter::construct(Value const& callee, std::span<Value const> arguments)
{
    return construct(callee, arguments, nullptr);
}

std::optional<Value> Interpreter::construct(Value const& callee, std::span<Value const> arguments, Object* new_target)
{
    if (!is_constructor(callee))
        return throw_type_error(describe(callee) + " is not a constructor");
    if (m_call_depth == 0)
        m_stack_base = stack_position();
    if (m_call_depth >= m_call_depth_limit)
        return throw_range_error("Maximum call stack size exceeded");
    Roots const roots(*this);
    root(callee);
    if (new_target)
        root(Value::object(new_target));
    for (Value const& argument : arguments)
        root(argument);
    if (!m_impl->tick() || !m_impl->stack_ok())
        return std::nullopt;
    ++m_call_depth;
    Object* constructor = callee.as_object();
    std::optional<Value> const result = static_cast<Function*>(constructor)->construct(*this, arguments, new_target ? new_target : constructor);
    --m_call_depth;
    return result;
}

Outcome Interpreter::call_outcome(Value const& callee, Value const& this_value, std::span<Value const> arguments)
{
    Outcome outcome;
    std::optional<Value> const result = call(callee, this_value, arguments);
    if (!result) {
        outcome.ok = false;
        outcome.value = take_exception();
        return outcome;
    }
    outcome.ok = true;
    outcome.value = *result;
    return outcome;
}

std::optional<Value> Interpreter::eval_in(std::u16string_view source, Environment* scope, bool strict, Value this_value,
    PrivateEnvironment* private_environment)
{
    // No caller program: the `eval` function's own context has no script or
    // module, so eval code reached this way inherits none either.
    return m_impl->perform_eval(source, scope ? scope : m_realm->global_lexical, strict, this_value, true, private_environment, nullptr);
}

std::optional<Value> Interpreter::create_dynamic_function(std::u16string_view parameters, std::u16string_view body,
    DynamicFunctionKind kind, Object* new_target)
{
    // CreateDynamicFunction step 3: HostEnsureCanCompileStrings.
    if (on_compile_strings) {
        if (std::optional<std::string> const refused = on_compile_strings())
            return throw_error(ErrorType::EvalError, *refused);
    }
    if (on_compiled_string)
        on_compiled_string(++m_compiled_strings, u"Function", parameters, body);
    Roots const roots(*this);
    if (new_target != nullptr)
        root(Value::object(new_target));
    std::optional<Value> const function = compile_function(parameters, body, nullptr, kind);
    if (!function)
        return std::nullopt;
    root(*function);
    // Step 28, once the text has parsed: the [[Prototype]] from new.target,
    // else the kind's function prototype of new.target's realm.
    std::optional<Object*> const prototype = get_prototype_from_constructor(new_target, [kind](Intrinsics const& intrinsics) {
        switch (kind) {
        case DynamicFunctionKind::Generator:
            return intrinsics.generator_function_prototype;
        case DynamicFunctionKind::Async:
            return intrinsics.async_function_prototype;
        case DynamicFunctionKind::AsyncGenerator:
            return intrinsics.async_generator_function_prototype;
        case DynamicFunctionKind::Normal:
            break;
        }
        return intrinsics.function_prototype;
    });
    if (!prototype)
        return std::nullopt;
    function->as_object()->set_prototype(*prototype);
    return function;
}

std::optional<Value> Interpreter::compile_function(std::u16string_view parameters, std::u16string_view body, Environment* scope,
    DynamicFunctionKind kind)
{
    // CreateDynamicFunction (§20.2.1.1.1): the parser assembles and checks
    // the wrapper; the function closes over the global environment.
    ParseError error;
    std::unique_ptr<Program> program = Parser::parse_function_constructor(*m_heap, parameters, body, &error, kind);
    if (!program)
        return throw_syntax_error(error.message);
    auto const* statement = static_cast<ExpressionStatement const*>(program->body[0]);
    FunctionNode const& node = *static_cast<FunctionExpression const*>(statement->expression)->function;
    keep(std::move(program));
    return Value::object(new_script_function(node, scope ? scope : m_realm->global_lexical));
}

ScriptFunction* Interpreter::new_script_function(FunctionNode const& node, Environment* scope, PrivateEnvironment* private_environment)
{
    // OrdinaryFunctionCreate + MakeConstructor (§10.2.3, §10.2.5):
    // `length` then `name`, and for a constructor a fresh `prototype`
    // pointing back. Arrows take their `this` from the scope chain, so
    // there is no lexical this to record; the Private Names in scope are.
    Heap::NoCollect const guard(*m_heap);
    // A generator or async function hangs off its kind's function
    // prototype (§27.3.3, §27.7.3, §27.4.3), and a generator's instances
    // off a fresh object that inherits from the kind's %…Prototype%.
    Object* function_prototype = m_realm->intrinsics.function_prototype;
    if (node.is_generator && node.is_async) {
        if (m_realm->intrinsics.async_generator_function_prototype)
            function_prototype = m_realm->intrinsics.async_generator_function_prototype;
    } else if (node.is_generator) {
        if (m_realm->intrinsics.generator_function_prototype)
            function_prototype = m_realm->intrinsics.generator_function_prototype;
    } else if (node.is_async && m_realm->intrinsics.async_function_prototype) {
        function_prototype = m_realm->intrinsics.async_function_prototype;
    }
    auto* function = m_heap->allocate<ScriptFunction>(function_prototype, node, scope, node.is_constructable);
    function->set_realm(m_realm);
    function->set_private_environment(private_environment);
    // No own `caller` or `arguments`, sloppy or not: §17.1 leaves them to
    // the implementation, and V8 (Chrome, Node) gives a function only
    // `length`, `name` and `prototype` of its own, so a script that lists
    // a function's own properties sees what it sees there. Reads of
    // `caller` and `arguments` reach Function.prototype's accessors.
    // None of the three is made here: the function owes them to itself and
    // makes each when it is first looked for (ScriptFunction::make_pending),
    // as every shipping engine does, since a closure is made far more often
    // than it is asked its length, its name or for the object `new` reads.
    function->defer_own_properties(true);
    m_impl->prepare_closure(*function);
    return function;
}

// ---------------------------------------------------- ScriptFunction

std::optional<Value> ScriptFunction::call(Interpreter& interpreter, Value const& this_value, std::span<Value const> arguments)
{
    // §10.2.1 steps 2–4: a class constructor is only for `new`, and the
    // TypeError is made in the callee's context, with the class's realm.
    if (m_node->is_class_constructor) {
        Interpreter::RealmScope const realm_scope(interpreter, realm());
        return interpreter.throw_type_error("Class constructor " + (m_node->name ? m_node->name->to_utf8() : std::string()) + " cannot be invoked without 'new'");
    }
    return interpreter.m_impl->call_script_function(*this, this_value, arguments, nullptr);
}

std::optional<Value> ScriptFunction::construct(Interpreter& interpreter, std::span<Value const> arguments, Object* new_target)
{
    // [[Construct]] (§10.2.2): for a base constructor a fresh object from
    // new.target's prototype is `this`, and stays the result unless the
    // body returns an object of its own; a derived one gets its `this`
    // from super(), and the evaluator settles its result.
    if (!m_constructable)
        return interpreter.throw_type_error("not a constructor");
    Interpreter::Roots const roots(interpreter);
    interpreter.root(Value::object(this));
    if (new_target)
        interpreter.root(Value::object(new_target));
    // The room an instance gets in itself is what earlier ones came to
    // hold: the most seen by this constructor, or by the class `new` was
    // applied to when that is a class derived from it (whose own fields
    // come after this constructor's).
    auto const learn = [](FunctionNode const& node, Value const& made) {
        if (!made.is_object() || made.as_object()->class_id() != Class::Object)
            return;
        std::uint32_t const held = std::min(made.as_object()->slot_count(), most_inline_slots);
        if (held > node.instance_slots)
            node.instance_slots = static_cast<std::uint8_t>(held);
    };
    if (m_node->is_derived_constructor) {
        std::optional<Value> const made = interpreter.m_impl->call_script_function(*this, Value::undefined(), arguments, new_target);
        if (made && new_target == this)
            learn(*m_node, *made);
        return made;
    }
    std::optional<Object*> const prototype = interpreter.get_prototype_from_constructor(new_target, &Intrinsics::object_prototype);
    if (!prototype)
        return std::nullopt;
    std::uint32_t expected = m_node->instance_slots;
    if (new_target != nullptr && new_target != this && new_target->class_id() == Class::Function && static_cast<Function*>(new_target)->is_script())
        expected = std::max<std::uint32_t>(expected, static_cast<ScriptFunction*>(new_target)->m_node->instance_slots);
    Object* this_object = interpreter.new_object(*prototype, expected != 0 ? expected : usual_inline_slots);
    interpreter.root(Value::object(this_object));
    std::optional<Value> const result = interpreter.m_impl->call_script_function(*this, Value::object(this_object), arguments, new_target);
    if (!result)
        return std::nullopt;
    if (result->is_object())
        return *result;
    learn(*m_node, Value::object(this_object));
    return Value::object(this_object);
}

}
