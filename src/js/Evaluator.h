#pragma once

// The evaluator's core: the completion and reference records, the running
// context, and the declaration of Interpreter::Impl — the mechanisms every
// evaluator in this directory shares (name resolution, get/put through a
// reference, function and class instantiation, patterns, declaration
// instantiation, eval). The definitions live in Interpreter.cpp. Internal
// to the engine: nothing outside src/js includes this.

#include "js/Ast.h"
#include "js/Bytecode.h"
#include "js/Heap.h"
#include "js/Interpreter.h"
#include "js/Object.h"
#include "js/Value.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace sashfold::js {

class Frame;
class SavedFrame;
class ClassBuilder;
class GeneratorObject;
class AsyncContextObject;
class AsyncGeneratorObject;


// The running execution context (§9.4): the environment the code resolves
// names in, the one its `var`s land in, and what it is evaluating.
struct Context {
    Environment* lexical = nullptr;
    Environment* variable = nullptr;
    Program const* program = nullptr;
    ScriptFunction* function = nullptr; // null for global and eval code
    bool strict = false;
    PrivateEnvironment* private_environment = nullptr; // the class bodies' Private Names in scope (§9.2)
};

// A Reference Record (§6.2.5) in the shapes the evaluator produces: a
// binding in a declarative environment, a property of an object
// environment (the global object or a `with` target), a property of a
// value, an unresolvable name, or no reference at all — a plain value,
// which `delete` and `typeof` accept.
struct Reference {
    // Super: a property of the home object's prototype (the base), read
    // and written with `this` (this_value) as the receiver (§13.3.7.3).
    // Private: `o.#x` — the base and the Private Name as the key (§13.3.3),
    // read and written on the base alone, with `name` for the messages.
    // Local: a binding resolved to register `slot` of the running frame
    // (`immutable` for a const); Scoped: one resolved to `slot` of
    // `environment`. Neither is searched for by name, and neither can be
    // deleted.
    enum class Kind : std::uint8_t { Unresolvable, Binding, ObjectEnvironment, Property, Super, Private, Value, Local, Scoped };
    Kind kind = Kind::Value;
    bool immutable = false;
    std::uint32_t slot = 0;
    Environment* environment = nullptr;
    JsString* name = nullptr;
    Value base; // Property, Super: the base; Value: the value itself
    PropertyKey key; // Property, Super (once ready) and ObjectEnvironment
    Value key_value; // Property, Super: the key before ToPropertyKey, when not yet converted
    Value this_value; // Super: the receiver
    bool key_ready = false;
    // ObjectEnvironment, a global name's through its site's cache: the
    // global object's dictionary and the property's place in it when the
    // cache answered, the property a writable data one in `slot` — read
    // and written there while that place still holds it.
    Shape const* cached_shape = nullptr;
    std::uint32_t cached_version = 0;
};

inline bool is_anonymous_function_definition(Expression const* expression)
{
    // IsAnonymousFunctionDefinition (§8.4.3) for the forms this grammar
    // has: an arrow, a function expression or a class expression without
    // a name.
    if (expression->type == NodeType::ArrowFunction)
        return true;
    if (expression->type == NodeType::FunctionExpression)
        return static_cast<FunctionExpression const*>(expression)->function->name == nullptr;
    if (expression->type == NodeType::ClassExpression)
        return static_cast<ClassExpression const*>(expression)->node->name == nullptr;
    return false;
}

// ------------------------------------------------------------------ Impl

struct Interpreter::Impl {
    explicit Impl(Interpreter& interpreter)
        : self(interpreter)
    {
    }

    Interpreter& self;
    // Blocks that never move: the evaluator keeps references to running
    // contexts while nested calls push more, and a vector would move them.
    ChunkedStack<Context, 64> contexts;

    Heap& heap() { return self.heap(); }
    WellKnownAtoms const& atoms() { return self.atoms(); }
    // The current realm: its global environment's declarative record (in
    // front of the object record over the global object), its [[VarNames]]
    // — every var and function a script has declared, so a later `let` of
    // the same name is refused — and its [[TemplateMap]], one template
    // object per tagged-template site.
    RealmRecord& realm() { return *self.m_realm; }

    struct ContextScope {
        ContextScope(Impl& impl, Context context)
            : m_impl(impl)
        {
            m_impl.contexts.push_back(context);
        }
        ~ContextScope() { m_impl.contexts.pop_back(); }
        ContextScope(ContextScope const&) = delete;
        ContextScope& operator=(ContextScope const&) = delete;
        Context& context() { return m_impl.contexts.back(); }

    private:
        Impl& m_impl;
    };

    // ---- limits
    bool stack_ok();
    // Whether less than half of the C++ stack's budget is used, asked with
    // nothing thrown: machine code's own calls stop deepening the native
    // stack there and are made the other way.
    bool stack_half_free() const;
    // The C++ stack measured from here on: what a call from outside every
    // other call does before it counts its depth (Interpreter::call).
    void stack_base_here();
    // At each loop back-edge and call: one decrement and a test (V8's
    // interrupt budget); a spent budget brings interrupt(), which looks at
    // the heap and asks should_stop.
    bool tick()
    {
        if (--self.m_budget > 0) [[likely]]
            return true;
        return interrupt();
    }
    bool interrupt();

    // ---- messages
    std::string expression_text(Expression const* expression, Context const& cx);

    // ---- environments
    Environment* new_environment(Environment* outer, Object* object = nullptr);
    std::optional<Value> resolve_this(Environment* environment);
    Environment* this_environment(Environment* environment);
    Reference resolve(JsString* name, Environment* environment);
    bool ensure_key(Reference& reference);
    std::string reference_key_text(Reference const& reference);
    // GetValue reads nothing of the running context but its strictness (a
    // name a `with` object lost), so the run loop passes only that.
    // The binding a module's import binding stands for: the exporting
    // module's own, found through as many imports as lie between; null
    // while that module has no environment or no such binding yet, which
    // to a read is the dead zone.
    static Environment::Binding const* imported_binding(Environment::Binding const& binding);
    // Whether GetIterator of `value` and every step after it would do
    // nothing a script can tell from reading an array's elements in order:
    // a plain array of this realm (Array.prototype its prototype, no
    // property of its own beside its elements and length) while the
    // realm's array iteration is as it was born (RealmRecord::ArrayIteration).
    // A for-of loop and an array pattern then walk the array in place,
    // with no iterator object and no result objects.
    bool iterates_as_plain_array(Value const& value);
    bool array_iteration_pristine(RealmRecord&);
    // One step of such a walk over the array in register `reg`, its place
    // kept in register `reg + 2` (a number; `true` once the walk is over,
    // as an iterator record's done flag has it): the element in `out` and
    // true, false at the end, nothing for a throw (a hole is read the long
    // way, through the chain, which may run a getter).
    std::optional<bool> array_walk_step(Frame& frame, std::uint32_t reg, Value& out);
    // What IteratorClose owes a walk that ends early: nothing while no
    // `return` can be found from an array iterator; otherwise the iterator
    // the walk stood for is made, at the walk's place, and closed.
    bool array_walk_close(Frame& frame, std::uint32_t reg, bool throwing);
    std::optional<Value> get_value(Reference& reference, bool strict);
    std::optional<Value> get_value(Reference& reference, Context const& cx) { return get_value(reference, cx.strict); }
    bool put_value(Reference& reference, Value const& value, Context const& cx);
    // SetMutableBinding (§9.1.1.1.5) on a binding in hand: its dead zone a
    // ReferenceError, an immutable one a TypeError from strict code or for
    // a const (and nothing, from sloppy code, for a function expression's
    // own name).
    bool set_mutable_binding(Environment::Binding& binding, Value const& value, bool strict);
    Value this_for_call(Reference const& reference);

    // ---- functions
    void set_function_name(Object& function, PropertyKey const& key, std::string_view prefix = {});
    // `own_name_environment` false: a named function expression whose own
    // name nothing inside reads gets no environment for it, and a hoisted
    // declaration made on the machine never has one.
    std::optional<Value> make_closure(FunctionNode const& node, Context& cx, PropertyKey const* name_key, bool own_name_environment = true);
    Object* make_arguments_object(ScriptFunction& function, Environment* environment, std::span<Value const> arguments, bool mapped);
    // [[Call]] and [[Construct]] of a script function: an async function
    // takes the promise path (call_async_function), everything else
    // run_script_function — the prologue, then the body on the machine.
    std::optional<Value> call_script_function(ScriptFunction& function, Value const& this_argument,
        std::span<Value const> arguments, Object* new_target, PropertyKey const* field_key = nullptr);
    // A derived constructor's result is judged back in the caller's context
    // (§10.2.2 steps 9–12), so its errors are made in `caller_realm`.
    std::optional<Value> run_script_function(ScriptFunction& function, Value const& this_argument,
        std::span<Value const> arguments, Object* new_target, PropertyKey const* field_key,
        PromiseCapability const* async_capability, RealmRecord* caller_realm = nullptr);
    // The same for a function compiled with its bindings resolved (one
    // with no direct eval and no with): `this`, new.target and the
    // arguments go on the frame, and the prologue is the body's own
    // bytecode, which makes an environment only for a scope that needs one.
    std::optional<Value> run_resolved_function(ScriptFunction& function, CodeBlock const& code, Value const& this_argument,
        std::span<Value const> arguments, Object* new_target, PropertyKey const* field_key,
        PromiseCapability const* async_capability, RealmRecord* caller_realm);

    // ---- classes
    Object* home_object_of(Context const& cx);
    // MakeSuperPropertyReference with the key already evaluated: a value
    // (`super[key]`) or a name (`super.name`).
    std::optional<Reference> super_reference(Context const& cx, Value const* key_value, JsString* name);
    // The same with `this` and the home object in hand (a method reading
    // them from its own frame).
    std::optional<Reference> super_reference_of(Value const& this_value, Object* home, Value const* key_value, JsString* name);
    // SuperCall with the arguments already evaluated.
    std::optional<Value> super_call(Context& cx, std::span<Value const> arguments);
    // Its middle, for a constructor that knows itself and its new.target:
    // the parent constructor checked and constructed; binding the result
    // as `this` is the caller's.
    std::optional<Value> super_construct(ScriptFunction& active, Object* new_target, std::span<Value const> arguments);
    Value evaluate_new_target(Context& cx);
    std::optional<Value> call_field_initializer(ScriptFunction& initializer, Value const& this_value, PropertyKey const& key);

    // ---- private names (§7.3.30–§7.3.33)
    std::string private_name_text(PropertyKey const& key);
    std::optional<Value> private_get(Value const& base, PropertyKey const& key);
    bool private_set(Value const& base, PropertyKey const& key, Value const& value);
    bool private_field_add(Object& object, PropertyKey const& key, Value const& value);
    bool private_method_add(Object& object, PrivateMethod const& method);
    // `#name in right` with the right side already evaluated.
    std::optional<Value> private_in(JsString* name, Value const& right, Context const& cx);
    bool define_field(Object& receiver, ClassField const& field);
    bool initialize_instance_elements(Object& instance, ScriptFunction& constructor);
    ScriptFunction* new_class_constructor(FunctionNode const& node, Environment* scope, Object* proto, Object* constructor_parent);

    // ---- patterns

    // How a pattern's leaves take their values: InitializeReferencedBinding
    // of a name declared in `env` (let/const, parameters, catch, a for
    // head's binding); PutValue through a resolved name (`var`); or
    // PutValue through any reference an assignment pattern names.
    enum class BindMode : std::uint8_t { Initialize, VarAssign, Assign };
    static void collect_bound_names(Expression const* target, std::vector<JsString*>& out);
    static void collect_bound_names(JsString* name, Expression const* pattern, std::vector<JsString*>& out);
    static void collect_parameter_names(FunctionNode const& node, std::vector<JsString*>& out);
    bool initialize_binding(JsString* name, Value const& value, Environment* env);
    bool copy_data_properties(Object& target, Value const& source, std::span<PropertyKey const> excluded);

    // ---- declaration instantiation
    bool global_declaration_instantiation(Program const& program, Context& cx);
    bool create_global_function_binding(JsString* name, Value const& value, bool deletable);
    bool create_global_var_binding(JsString* name, bool deletable);
    void instantiate_block(Declarations const& declarations, Environment* environment, PrivateEnvironment* private_environment);
    bool eval_declaration_instantiation(Program const& program, Environment* variable, Environment* lexical, bool strict,
        PrivateEnvironment* private_environment);
    Environment* variable_environment_of(Environment* environment);
    // `caller` is the program the direct eval was written in, whose script
    // or module the eval code inherits (PerformEval §19.2.1.1); the
    // indirect form runs from the `eval` function itself and passes none.
    std::optional<Value> perform_eval(std::u16string_view source, Environment* scope, bool strict_caller, Value this_value, bool direct,
        PrivateEnvironment* private_environment, Program const* caller = nullptr);

    // ---- expressions
    static bool to_boolean(Value const& value) { return Interpreter::to_boolean(value); }
    std::optional<Value> evaluate_regexp(RegExpLiteral const& literal);
    std::optional<Object*> template_object(TemplateLiteral const& literal);
    // `delete` of an evaluated reference (§13.5.1.2).
    std::optional<Value> delete_reference(Reference& reference, Context const& cx);
    std::optional<Value> apply_binary(BinaryOp op, Value const& left, Value const& right);
    // The same for two numbers, at once; nullopt for `in` and `instanceof`.
    std::optional<Value> number_binary(BinaryOp op, double left, double right);
    // The same for two int32s where the answer is exact in int32 arithmetic
    // (or a comparison); nullopt where it is not — an overflow, a −0, a
    // fraction, a NaN — and number_binary decides. Inline below, for the
    // machine's loop.
    static std::optional<Value> int32_binary(BinaryOp op, std::int32_t left, std::int32_t right);
    static std::optional<BinaryOp> binary_for(AssignmentOp op);

    void copy_iteration_environment(Context& cx, std::vector<JsString*> const& names);

    // EnumerateObjectProperties (§14.7.5.9): the own string keys of each
    // object up the chain, snapshotted on arrival, each visited once and
    // only if still present and enumerable when its turn comes.
    struct Enumerator {
        Object* object = nullptr;
        std::vector<PropertyKey> keys;
        std::size_t next = 0;
        std::unordered_set<JsString*> visited;
    };
    // false with an exception pending: a proxy's ownKeys or getPrototypeOf
    // trap threw while the object's keys were being taken.
    bool enumerator_load(Enumerator& enumerator);
    JsString* enumerator_next(Enumerator& enumerator);

    // Where the code blocks' machine code lies (js/jit): declared before
    // them, so it is let go of after them.
    jit::CodeSpace code_space;
    // SASHFOLD_JIT_A64_SHADOW=1's: the AArch64 code written beside each
    // block's, never run (Vm.cpp, machine_code).
    jit::CodeSpace a64_shadow_space;
    // ---- the bytecode machine (Compiler.cpp, Vm.cpp): every body
    // One compiled body per function node, made at the first call; the
    // programs are the realm's for life, so the keys never dangle.
    std::unordered_map<FunctionNode const*, std::unique_ptr<CodeBlock>> code_blocks;
    std::vector<ClassBuilder*> class_builders; // the classes under construction outside a frame; traced
    CodeBlock const* compiled_body(FunctionNode const& node); // null with a SyntaxError pending
    // ---- the inline caches (js/Feedback.h): each block's vector, made at
    // its first run and kept with the block; every one of them, for the
    // collector's weak pass; the megamorphic sites' stub cache, made when a
    // site first goes megamorphic; and what the caches answered.
    FeedbackVector* feedback_for(CodeBlock const& code)
    {
        if (code.feedback != nullptr) [[likely]]
            return code.feedback.get();
        return make_feedback(code);
    }
    FeedbackVector* make_feedback(CodeBlock const&);
    std::vector<FeedbackVector*> feedback_vectors;
    std::unique_ptr<StubCache> stub_cache;
    StubCache& stubs()
    {
        if (!stub_cache)
            stub_cache = std::make_unique<StubCache>();
        return *stub_cache;
    }
    std::uint64_t ic_hits = 0;
    std::uint64_t ic_misses = 0;
    // Accesses by a computed key that went through the stub cache, and how
    // many of them missed (their hits are counted in ic_hits as well).
    std::uint64_t keyed_lookups = 0;
    std::uint64_t keyed_misses = 0;
    // The site every keyed access answers through: megamorphic from the
    // start, so that its answers are the stub cache's, by shape and key.
    PropertySite keyed_site { {}, nullptr, PropertySite::Megamorphic, 0 };
    // SASHFOLD_IC_CENSUS=1: why the caches missed — a site's first run, a
    // shape it had not seen, the stub cache, an answer no longer good —
    // and what could not be recorded, by name; said when the interpreter
    // ends. Off, the miss path tests one flag.
    struct CacheCensus {
        std::uint64_t first = 0;
        std::uint64_t other_shape = 0;
        std::uint64_t megamorphic = 0;
        std::uint64_t stale = 0;
        std::uint64_t unrecorded = 0;
        std::uint64_t keyed_recorded = 0; // a keyed miss whose answer was kept
        std::uint64_t keyed_unrecorded = 0;
        std::uint64_t keyed_generic = 0; // a keyed access the cache does not take
        std::unordered_map<std::string, std::uint64_t> by_name;
    };
    std::unique_ptr<CacheCensus> cache_census;
    void note_miss(PropertySite const&, PropertyEntry const* found, std::string_view label, char const* where, bool recorded);
    void note_keyed_generic(Object const* target, PropertyKey const& key, char const* where);
    void clear_dead_feedback();
    // The cells optimized code names by address (jit::Code::embedded),
    // kept alive: the code stays where it is, and a frame may be running it.
    std::vector<Cell*> optimized_cells;
    // A literal's properties by the transitions their shapes took before
    // (DefinePropertyNamed), and the strings of small integers: two small
    // caches, each emptied at every collection.
    struct DefineEntry {
        Shape* before = nullptr;
        JsString* name = nullptr;
        Shape* after = nullptr;
        std::uint32_t slot = 0;
    };
    std::array<DefineEntry, 1024> define_cache {};
    static std::size_t define_spot(Shape const* shape, JsString const* name)
    {
        auto const mixed = (reinterpret_cast<std::uintptr_t>(shape) >> 4) * 0x9e3779b97f4a7c15ull ^ (reinterpret_cast<std::uintptr_t>(name) >> 4) * 0x2545f4914f6cdd1dull;
        return static_cast<std::size_t>(mixed >> 40) & 1023;
    }
    bool define_named_hit(Object& object, JsString* name, Value const& value);
    void note_define(Object const& object, Shape* before, JsString* name, PropertyKey const& key);
    struct NumberText {
        std::int32_t value = 0;
        JsString* text = nullptr;
    };
    std::array<NumberText, 1024> number_texts {};
    JsString* number_text(Value const& number);
    // A named read, write or global read through its site's cache (null
    // for an instruction with none): the slow path on a miss, with the
    // answer it took recorded.
    Value data_hit(PropertyEntry const&, Object const&, Shape const&, PropertyKey const&); // empty: no hit
    Value named_hit(PropertySite&, Value const& base, JsString* name); // empty: no hit
    std::optional<Value> get_named(PropertySite*, Value const& base, JsString* name);
    bool put_named(PropertySite*, Value const& base, JsString* name, Value const& value, bool strict);
    // The same by a key computed at run time (base[key]), through the stub
    // cache; put_keyed's base is an object.
    std::optional<Value> get_keyed(Value const& base, PropertyKey const& key);
    bool put_keyed(Value const& base, PropertyKey const& key, Value const& value, bool strict);
    // What both share: the read or write of an object's property through a
    // site, the object the one the access is answered from.
    std::optional<Value> call_accessor(Object& accessor, Value const& receiver, std::span<Value const> arguments);
    std::optional<Value> get_cached(PropertySite&, Value const& base, Object& object, PropertyKey const& key);
    bool put_cached(PropertySite&, Value const& base, Object& object, PropertyKey const& key, Value const& value, bool strict);
    Value global_hit(PropertySite&, JsString* name); // empty: no answer that holds
    std::optional<Value> get_global(PropertySite&, JsString* name, Environment* environment, bool strict, bool typeof_name);
    Reference global_reference(PropertySite&, JsString* name, Environment* environment);
    bool cached_reference_holds(Reference const&) const;
    Object* named_access_target(Object&);
    // The machine's stacks: values (every frame's registers and operand
    // stack, one extent after another), environments (every frame's region,
    // one after another) and the frames themselves (slots used again, each
    // keeping its vectors' room). Each is allocated at the first call and
    // never moved — natives hold spans of arguments into the values, the
    // run loop holds its frame — and a page that fills one gets the
    // RangeError a deep recursion gets. Traced: every frame running now.
    struct VmStacks {
        Value* values = nullptr;
        std::size_t value_capacity = 0;
        Environment** envs = nullptr;
        std::size_t env_capacity = 0;
        std::vector<Frame*> frames; // owned: made by push_frame, deleted with the stacks
        std::size_t depth = 0; // frames[0 .. depth) are running, innermost last
        // Where the two stacks end, as the machine code compares against.
        Value const* value_end = nullptr;
        Environment* const* env_end = nullptr;
        VmStacks() = default;
        VmStacks(VmStacks const&) = delete;
        VmStacks& operator=(VmStacks const&) = delete;
        ~VmStacks();
    };
    VmStacks vm_stacks;
    // A frame for a body, pushed on the stacks with its registers undefined
    // and its operand area empty: null, with the stack's RangeError pending,
    // when the stacks are full. The frame popped must be the top one.
    Frame* push_frame(CodeBlock const& code, Context const& cx);
    // The same with nothing thrown: null when the stacks are full.
    Frame* try_push_frame(CodeBlock const& code, Context const& cx);
    void pop_frame(Frame& frame);
    // Copy on suspend: a frame copied out into a saved frame (a new one when
    // `into` is null) and popped; a saved frame put back on the stacks to
    // run; and a body that has never run, saved from the start.
    SavedFrame* save_and_pop(Frame& frame, SavedFrame* into);
    Frame* restore_frame(SavedFrame& saved);
    SavedFrame* fresh_saved_frame(CodeBlock const& code, Context const& cx);
    Context frame_context(Frame const& frame) const;
    // A call the run loop makes itself: a plain script function's frame
    // pushed above the caller's, its realm and context entered, as
    // Interpreter::call and run_resolved_function would; null when the
    // callee is not one the loop runs itself (the generic path takes it),
    // or when entering threw (`threw` set, the exception pending).
    Frame* enter_call(Value const& callee, Value const& this_argument, std::span<Value const> arguments, bool& threw);
    // Its end, by a return or a throw: the frame popped and the caller's
    // realm, context and call depth back; the caller's frame.
    Frame* leave_call(Frame& frame);
    // The call machine code makes itself (js/jit, `call` the Call at hand,
    // its operands on the caller's stack): enter_call for a function it has
    // entered before — so a plain one, compiled — whose `this` needs no
    // wrapper, with depth, budget and room to spare. Null with nothing
    // done and nothing thrown for any other call, which goes the long way.
    Frame* enter_plain_call(Frame& caller, Instruction const& call);
    void prepare_closure(ScriptFunction& function);
    // The copies optimized code calls in place of a function whose
    // program asks for one per call site, made for `code`'s sites before
    // its optimized code is written.
    void specialize_calls(CodeBlock const& code);
    // Asked before a step or a call that may spend the interrupt budget:
    // when it does inside a method whose copies are per call site, the
    // steps it was spent on count toward optimized code for the function
    // that called the method. Its own calls and loops say little of it: one
    // that calls such a method on a long array is called seldom, has no
    // loop of its own, and is where the time goes.
    void count_for_caller(Frame const& frame)
    {
        if (self.m_budget <= 1) [[unlikely]]
            heat_caller(frame);
    }
    void heat_caller(Frame const& frame);
    std::vector<std::unique_ptr<CodeBlock>> cloned_blocks;
    // A call from C++ of a plain script function that has run before (its
    // body compiled, no class constructor, generator or async body), whose
    // caller keeps the function, `this` and the arguments rooted while it
    // runs: the frame pushed and run with none of Interpreter::call's
    // rooting. False with nothing done when the call is not that kind;
    // true with the result, or with none and the exception pending.
    // The frame of a call optimized code wrote into its caller, made when
    // that code leaves in the middle of it (jit::Helpers::inline_frame).
    Frame* inline_frame(Frame& caller, Instruction const& call, std::uint32_t depth);
    bool call_plain(ScriptFunction& function, Value const& this_argument, std::span<Value const> arguments, std::optional<Value>& result);
    // Counts the runs of machine code: each takes the next number as its
    // token (Frame::native_token).
    std::uint64_t activation_serial = 0;
    // The run loop's inline call and its return, shared by T0's Call and
    // Return and the machine code's (Vm.cpp).
    enum class InlineCall : std::uint8_t { Entered, Threw, Declined };
    InlineCall inline_call(Frame& frame, std::uint32_t argc, Frame*& next);
    bool call_out(Frame& frame, Instruction const& call);
    RunStatus frame_return(Frame& frame, Frame*& next);
    // The member writes' slow paths (a base that is no object, a key that
    // is one, the compound read), out of the run loop so that it stays small.
    bool put_member_slow(Frame& frame, Value const& base, Value const& key, Value const& value);
    bool put_member_named_slow(Frame& frame, Value const& base, JsString* name, Value const& value);
    bool get_member_slow(Frame& frame);
    bool get_member_update(Frame& frame);
    bool put_element_fast(Object& base, std::uint32_t index, Value const& value);
    // The machine code's keyed read and write (jit::Helpers::keyed and
    // keyed_store), and the key they take: one made before, nothing made now.
    std::optional<PropertyKey> known_key(Value const& key);
    Value keyed_hit(ElementSite* site, Value const* operands);
    bool keyed_store_hit(ElementSite* site, Value* operands);
    RunStatus vm_run(Frame& frame);
    // vm_run's loop from a frame to run, or (`have`) from the status a
    // run of `current` just ended with.
    RunStatus vm_loop(Frame* current, RunStatus status, bool have, std::uint64_t* executed);
    // The code that calls a function's compiled code from C++
    // (jit::write_invoke), written at the first call that wants it.
    jit::Invoke invoke = nullptr;
    bool invoke_tried = false;
    // One frame's instructions, until it ends, suspends, throws past its own
    // handlers, or switches to another frame (`next`): a call the loop
    // makes itself, or such a call's return. vm_run goes from one to the
    // next; this function's body is the loop the compiler optimizes.
    RunStatus vm_run_frame(Frame& frame, Frame*& next, std::uint64_t* executed);
    // The one instruction at frame.pc, by the same handlers: Stepped when
    // the frame goes on (at the next instruction, a jump's target or a
    // handler that caught a throw), else what the instruction ended in. The
    // compiled code's way to every opcode it has no template for.
    RunStatus vm_step(Frame& frame, Frame*& next);
    // One frame's run as vm_run_frame does it, in the block's machine code
    // when it has some (js/jit) — made here when the tier-up asks: at the
    // block's first run (eager), or once its calls and back-edges reach the
    // threshold (tiered) — else in the run loop.
    RunStatus run_frame(Frame& frame, Frame*& next, std::uint64_t* executed);
    jit::Code const* machine_code(CodeBlock const& code);
    // Optimized code for a block whose baseline code has run enough
    // (js/jit, compile_optimized), made once and said to the baseline's
    // entry; a block the optimizing compiler does not take is marked so.
    void optimize(CodeBlock const& code, ScriptFunction* function = nullptr);
    // Where the machine code finds the engine's fields, measured once.
    jit::Layout const& machine_layout();
    std::optional<jit::Layout> measured_layout;
    // The count of a block's calls and back-edges at which T0 hands its
    // loop to the block's machine code: the threshold when tiered, never
    // otherwise. Read when the interpreter is made.
    std::uint32_t tier_up_at = jit::available && jit::mode() == jit::Mode::Tiered ? jit::threshold() : UINT32_MAX;
    template<bool SingleStep>
    RunStatus vm_run_frame_impl(Frame& frame, Frame*& next, std::uint64_t* executed);
    bool vm_unwind(Frame& frame);
    // A plain body run on the machine,
    // and a script's or an eval's statement list as a synthetic body.
    std::optional<Value> run_compiled_body(ScriptFunction& function, Context const& cx, PropertyKey const* field_key = nullptr);
    std::optional<Value> run_compiled_node(FunctionNode const& node, Context const& cx, PropertyKey const* field_key = nullptr);
    FunctionNode const* program_body(Program& program, bool strict);
    // A non-simple parameter list bound on the machine: one block per
    // function node, made at the first call.
    std::unordered_map<FunctionNode const*, std::unique_ptr<CodeBlock>> parameter_blocks;
    CodeBlock const* compiled_parameters(FunctionNode const& node);
    bool run_parameter_block(FunctionNode const& node, Environment* env, std::span<Value const> arguments, Context const& cx);
    // ClassDefinitionEvaluation (§15.7.14) in the steps the machine takes,
    // with the heritage and the computed keys handed in already evaluated:
    // the scope (the class binding uninitialized, strict), the heritage
    // settled into a prototype and a constructor with the private names in
    // scope from here, each element defined in order, then the name bound
    // and the static elements run. evaluate_class (the whole, with the
    // tree of a class handed in) is the same four calls.
    // `make_environment` false: the class's own scope makes no environment
    // (no function inside reads its name), so the class's functions close
    // over `outer` and the name is the compiler's to keep.
    ClassBuilder* class_scope(ClassNode const& node, Environment* outer, PrivateEnvironment* outer_private, bool outer_strict,
        PropertyKey const* name_key, bool make_environment = true);
    bool class_begin(ClassBuilder& builder, Value const* heritage);
    bool class_element(ClassBuilder& builder, std::size_t index, Value const* key_value);
    std::optional<Value> class_finish(ClassBuilder& builder);
    // A generator's start (and an async generator's, and an async
    // function's): with `prepared`, the frame of a body whose prologue is
    // its own bytecode, which runs here before anything else — to its
    // Suspend for a generator, to its first await or its end for an async
    // function; without, the frame is made for a body whose prologue ran
    // in C++ over the environments in `cx`.
    std::optional<Value> start_generator(ScriptFunction& function, Context const& cx, Frame* prepared = nullptr);
    std::optional<Value> generator_resume(GeneratorObject& generator, ResumeKind kind, Value const& value);
    std::optional<Value> call_async_function(ScriptFunction& function, Value const& this_argument, std::span<Value const> arguments);
    // AsyncFunctionStart / AsyncBlockStart over `node`'s body: a call's
    // prologue has already made the environments in `cx`, or a module's
    // InitializeEnvironment has — the body is all that runs here.
    std::optional<Value> start_async(FunctionNode const& node, Context const& cx, PromiseCapability const& capability, Frame* prepared = nullptr);
    // `running`: the body's frame when it is already on the stacks (its first
    // step, from the call); otherwise its saved frame is restored.
    void async_step(AsyncContextObject& context, Frame* running = nullptr);
    // Async generators (§27.6): the object, the request queue's operations
    // — next/return/throw past validation, AsyncGeneratorCompleteStep,
    // AsyncGeneratorAwaitReturn, AsyncGeneratorDrainQueue — and the body's
    // driver, which is AsyncGeneratorStart's closure, AsyncGeneratorYield's
    // completing-and-resuming, and Await in one loop.
    std::optional<Value> start_async_generator(ScriptFunction& function, Context const& cx, Frame* prepared = nullptr);
    std::optional<Value> async_generator_enqueue(AsyncGeneratorObject& generator, ResumeKind kind, Value const& value,
        PromiseCapability const& capability);
    void async_generator_resume(AsyncGeneratorObject& generator, ResumeKind kind, Value const& value);
    void async_generator_step(AsyncGeneratorObject& generator);
    void async_generator_complete_step(AsyncGeneratorObject& generator, ResumeKind kind, Value const& value, bool done);
    void async_generator_await_return(AsyncGeneratorObject& generator);
    void async_generator_drain_queue(AsyncGeneratorObject& generator);
    // [[ModuleAsyncEvaluationCount]] (§16.2.1.5.3.1 step 12): the order
    // in which pending modules were found to evaluate asynchronously,
    // which is the order their importers run in once they finish.
    std::uint64_t module_async_evaluation_count = 0;

    // ---- tracing
    void trace(Tracer& tracer);
};

inline std::optional<Value> Interpreter::Impl::int32_binary(BinaryOp op, std::int32_t l, std::int32_t r)
{
    // Sums, differences and products are taken in 64 bits, where two int32s
    // cannot overflow, and kept when the result is an int32 again.
    auto const fits = [](std::int64_t wide) { return wide >= INT32_MIN && wide <= INT32_MAX; };
    switch (op) {
    case BinaryOp::Add: {
        std::int64_t const sum = std::int64_t { l } + r;
        if (!fits(sum))
            return std::nullopt;
        return Value::int32(static_cast<std::int32_t>(sum));
    }
    case BinaryOp::Subtract: {
        std::int64_t const difference = std::int64_t { l } - r;
        if (!fits(difference))
            return std::nullopt;
        return Value::int32(static_cast<std::int32_t>(difference));
    }
    case BinaryOp::Multiply: {
        // A zero product with a negative factor is −0, a double.
        std::int64_t const product = std::int64_t { l } * r;
        if (!fits(product) || (product == 0 && (l < 0 || r < 0)))
            return std::nullopt;
        return Value::int32(static_cast<std::int32_t>(product));
    }
    case BinaryOp::Remainder: {
        // x % 0 is NaN; a zero remainder of a negative dividend is −0
        // (INT32_MIN % -1 among them, which C++ may not even compute).
        if (r == 0 || (l < 0 && (r == -1 || l % r == 0)))
            return std::nullopt;
        return Value::int32(l % r);
    }
    case BinaryOp::LeftShift:
        return Value::int32(static_cast<std::int32_t>(static_cast<std::uint32_t>(l) << (static_cast<std::uint32_t>(r) & 31u)));
    case BinaryOp::RightShift:
        return Value::int32(l >> (static_cast<std::uint32_t>(r) & 31u));
    case BinaryOp::UnsignedRightShift:
        // May pass INT32_MAX: Value::number decides.
        return Value::number(static_cast<double>(static_cast<std::uint32_t>(l) >> (static_cast<std::uint32_t>(r) & 31u)));
    case BinaryOp::BitwiseAnd:
        return Value::int32(l & r);
    case BinaryOp::BitwiseOr:
        return Value::int32(l | r);
    case BinaryOp::BitwiseXor:
        return Value::int32(l ^ r);
    case BinaryOp::Equal:
    case BinaryOp::StrictEqual:
        return Value::boolean(l == r);
    case BinaryOp::NotEqual:
    case BinaryOp::StrictNotEqual:
        return Value::boolean(l != r);
    case BinaryOp::Less:
        return Value::boolean(l < r);
    case BinaryOp::Greater:
        return Value::boolean(l > r);
    case BinaryOp::LessEqual:
        return Value::boolean(l <= r);
    case BinaryOp::GreaterEqual:
        return Value::boolean(l >= r);
    case BinaryOp::Divide: // through the double: most quotients are fractions
    case BinaryOp::Exponent:
    case BinaryOp::In:
    case BinaryOp::Instanceof:
        return std::nullopt;
    }
    return std::nullopt;
}

}
