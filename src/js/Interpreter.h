#pragma once

// The evaluator: a bytecode machine over the Ast's compiled bodies, one realm per
// Interpreter (its heap, its global object, its intrinsics). Everything
// that can run script and therefore throw returns std::optional — nullopt
// means a value is pending in `exception()` — so a throw travels up C++
// frames as a return value, never as a C++ exception.
//
// Rooting: any Value a C++ frame holds across a call that may allocate
// must be rooted — push it with root() inside a Roots scope, which pops
// everything pushed since it opened when it closes. Natives that build a
// few cells at once can take a Heap::NoCollect instead. The tests run the
// heap in stress mode, where a missing root is a failure the first time.

#include "js/Ast.h"
#include "js/ChunkedStack.h"
#include "js/Heap.h"
#include "js/Object.h"
#include "js/Value.h"

#include <memory>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace sashfold::wasm {
class Machine;
}

namespace sashfold::js {

class Parser;
class ScriptPreparer;
class ModuleRecord;

enum class ErrorType : std::uint8_t {
    Error,
    EvalError,
    RangeError,
    ReferenceError,
    SyntaxError,
    TypeError,
    UriError,
};

// The prototypes and constructors a realm is born with (§9.3).
struct Intrinsics {
    Object* global = nullptr;
    Environment* global_environment = nullptr;

    Object* object_prototype = nullptr;
    Object* function_prototype = nullptr;
    Object* array_prototype = nullptr;
    Object* string_prototype = nullptr;
    Object* number_prototype = nullptr;
    Object* boolean_prototype = nullptr;
    Object* symbol_prototype = nullptr;
    Object* bigint_prototype = nullptr;
    Object* error_prototype = nullptr;
    Object* error_prototypes[7] = {}; // by ErrorType
    Object* date_prototype = nullptr;
    Object* regexp_prototype = nullptr;
    // %RegExp.prototype.exec% as the realm began with it: what a regexp's
    // own steps compare `exec` with before taking a shorter way round.
    Object* regexp_exec = nullptr;
    Object* arguments_prototype = nullptr; // Object.prototype; kept for clarity

    Function* object_constructor = nullptr;
    Function* function_constructor = nullptr;
    Function* array_constructor = nullptr;
    Function* string_constructor = nullptr;
    Function* number_constructor = nullptr;
    Function* boolean_constructor = nullptr;
    Function* symbol_constructor = nullptr;
    Function* bigint_constructor = nullptr;
    Function* error_constructor = nullptr;
    Function* error_constructors[7] = {};
    Function* date_constructor = nullptr;
    Function* regexp_constructor = nullptr;
    Function* eval = nullptr;
    Function* throw_type_error = nullptr; // %ThrowTypeError% (§10.2.4.1)
    Object* math = nullptr;
    Object* json = nullptr;
    // The iterator prototypes (§27.1.2, §23.1.5.2, §22.1.5.1), and
    // %Array.prototype.values%, which arguments objects carry as @@iterator.
    Object* iterator_prototype = nullptr;
    Object* iterator_constructor = nullptr;
    Object* iterator_helper_prototype = nullptr; // %IteratorHelperPrototype%
    Object* wrapped_iterator_prototype = nullptr; // %WrapForValidIteratorPrototype%
    Object* array_iterator_prototype = nullptr;
    Object* string_iterator_prototype = nullptr;
    Object* regexp_string_iterator_prototype = nullptr;
    Object* weak_ref_prototype = nullptr;
    Object* finalization_registry_prototype = nullptr;
    Function* array_prototype_values = nullptr;
    // The keyed collections (§24) and their iterators.
    Object* map_prototype = nullptr;
    Object* set_prototype = nullptr;
    Object* weak_map_prototype = nullptr;
    Object* weak_set_prototype = nullptr;
    Object* map_iterator_prototype = nullptr;
    Object* set_iterator_prototype = nullptr;
    // Promise (§27.2) and AggregateError (§20.5.7).
    Object* promise_prototype = nullptr;
    Function* promise_constructor = nullptr;
    Object* aggregate_error_prototype = nullptr;
    Function* aggregate_error_constructor = nullptr;
    // Explicit resource management (§20.5.9, §27.4, §27.5).
    Object* suppressed_error_prototype = nullptr;
    Function* suppressed_error_constructor = nullptr;
    Object* disposable_stack_prototype = nullptr;
    Object* async_disposable_stack_prototype = nullptr;
    // Generators and async functions (§27.3–§27.7): the function
    // prototypes each kind of function object hangs off, the constructors
    // that make one from source text, and the prototypes their instances
    // get. None is a global; scripts reach them through a function's chain.
    Object* generator_function_prototype = nullptr; // %GeneratorFunction.prototype%
    Function* generator_function = nullptr; // %GeneratorFunction%
    Object* generator_prototype = nullptr; // %GeneratorFunction.prototype.prototype%
    Object* async_function_prototype = nullptr; // %AsyncFunction.prototype%
    Function* async_function = nullptr; // %AsyncFunction%
    Object* async_iterator_prototype = nullptr; // %AsyncIteratorPrototype%
    Object* async_from_sync_iterator_prototype = nullptr; // %AsyncFromSyncIteratorPrototype%
    Object* async_generator_function_prototype = nullptr; // %AsyncGeneratorFunction.prototype%
    Function* async_generator_function = nullptr; // %AsyncGeneratorFunction%
    Object* async_generator_prototype = nullptr; // %AsyncGeneratorFunction.prototype.prototype%
    // ArrayBuffer (§25.1), the typed arrays (§23.2) — %TypedArray% and one
    // constructor and prototype per element type — and DataView (§25.3).
    Object* array_buffer_prototype = nullptr;
    Function* array_buffer_constructor = nullptr;
    Object* shared_array_buffer_prototype = nullptr; // RuntimeShared.cpp
    Function* shared_array_buffer_constructor = nullptr;
    Object* atomics = nullptr;
    // The array methods written in the language itself (RuntimeArray.cpp),
    // made at the first use of one.
    Object* scripted_array_methods = nullptr;
    Object* typed_array_prototype = nullptr; // %TypedArray.prototype%
    Function* typed_array_constructor = nullptr; // %TypedArray%
    Object* typed_array_prototypes[element_type_count] = {}; // by ElementType
    Function* typed_array_constructors[element_type_count] = {};
    Object* data_view_prototype = nullptr;
    Function* data_view_constructor = nullptr;
    // Proxy (§28.2). It has no prototype object: a proxy's prototype is
    // whatever its [[GetPrototypeOf]] answers, so there is nothing for a
    // %Proxy.prototype% to be.
    Function* proxy_constructor = nullptr;
    // ECMA-402: the Intl object, each constructor's prototype and the
    // constructor by IntlKind (js/Intl.h; the segments and segment iterator
    // kinds have a prototype and no constructor), and the symbol a legacy
    // NumberFormat or DateTimeFormat call hides its object behind.
    Object* intl = nullptr;
    Object* intl_prototypes[12] = {};
    Function* intl_constructors[12] = {};
    Symbol* intl_fallback_symbol = nullptr;
    // The WebAssembly namespace (RuntimeWasm.cpp): its interfaces'
    // prototypes and constructors by their order there, and WebAssembly.JSTag.
    Object* webassembly = nullptr;
    Object* wasm_prototypes[12] = {};
    Function* wasm_constructors[12] = {};
    Object* wasm_js_tag = nullptr;
};

// A Realm Record (§9.3): the intrinsics a realm is born with, the
// declarative part of its global environment and that environment's
// [[VarNames]] (§9.1.1.4), its [[TemplateMap]], its module map and its
// [[HostDefined]]. A cell, so a realm lives as long as something holds it;
// trace() visits every member but the host's object.
class RealmRecord : public Cell {
public:
    Intrinsics intrinsics;
    Environment* global_lexical = nullptr;
    std::unordered_set<JsString*> var_names;
    // Counts the scripts that declared a let, const or class here: a cache
    // of the global object's own properties is good for one count, since
    // such a binding stands in front of them.
    std::uint32_t lexical_generation = 0;
    std::unordered_map<TemplateLiteral const*, Object*> template_objects;
    // The module map (§16.2.1.7; HTML keeps one per environment settings
    // object), and each record by the tree it was parsed from, so that the
    // running code's module is known from its execution context. The records
    // own their trees, so no key here dangles.
    std::unordered_map<std::string, ModuleRecord*> modules;
    std::unordered_map<Program const*, ModuleRecord*> module_programs;
    // The embedder's object behind this realm (the bindings' Realm), for
    // natives to find their way back; untraced, unowned.
    void* host_defined = nullptr;
    // The interpreter the realm belongs to, for what is made at first touch.
    Interpreter* interpreter = nullptr;
    // What the embedder wants kept for as long as the realm is: an object
    // of its own that outlives its side of the realm.
    Object* host_kept = nullptr;
    // The global environment's [[GlobalThisValue]] (§9.1.1.4): what `this`
    // is in global code and in a sloppy function called with none, and what
    // `globalThis` names. The global object itself unless the host gives
    // another — a browser's WindowProxy, which stands for the window.
    Object* global_this = nullptr;
    // The natives of this realm that carry state of their own, kept here
    // while each is a description (define_method and its kin given a
    // closure): the description says which by its number, and the function,
    // if one is ever made, calls it from here. A deque: a closure running
    // may define another, and must not move under itself. Its captures are
    // not traced, as they never were.
    std::deque<NativeFunction::Callback> native_closures;
    // Whether iterating one of this realm's plain arrays by the language's
    // protocol is nothing but reading its elements in order: Array.prototype
    // [@@iterator] and %ArrayIteratorPrototype%.next are the built-ins they
    // were born as, and no link of an array iterator's chain has a `return`.
    // Worked out under one prototype epoch of the heap (which a prototype's
    // gaining, losing or reconfiguring any of those keys moves) and good for
    // it; a plain write over either function moves no epoch, so the two
    // slots are read again at every asking.
    struct ArrayIteration {
        bool known = false;
        bool pristine = false;
        std::uint32_t epoch = 0;
        std::uint32_t values_slot = 0; // Array.prototype's slot for @@iterator
        std::uint32_t next_slot = 0; // %ArrayIteratorPrototype%'s slot for next
        Object* values = nullptr; // what each held when asked (the realm's own built-ins, which its intrinsics keep alive)
        Object* next = nullptr;
    };
    ArrayIteration array_iteration;

    void trace(Tracer&) override;
    std::size_t size_in_bytes() const override
    {
        return sizeof(*this) + var_names.size() * sizeof(JsString*)
            + (template_objects.size() + modules.size() + module_programs.size()) * 2 * sizeof(void*)
            + native_closures.size() * sizeof(NativeFunction::Callback);
    }
};

// A PromiseCapability Record (§27.2.1.1): a promise and the two functions
// that settle it.
struct PromiseCapability {
    Value promise;
    Value resolve;
    Value reject;
};

// A job (§9.5): what the host runs at its microtask checkpoints, in the
// order it was queued. A callback job is a queueMicrotask; a reaction job
// (§27.2.2.1) runs one PromiseReaction with the settled value; a
// resolve-thenable job (§27.2.2.2) calls a thenable's `then` with fresh
// resolving functions for the promise.
struct Job {
    enum class Kind : std::uint8_t { Callback, Reaction, ResolveThenable };
    Kind kind = Kind::Callback;
    PromiseReaction reaction; // Reaction
    Value argument; // Reaction: the value or reason; ResolveThenable: the thenable
    Value then; // Callback: the function; ResolveThenable: the thenable's then
    std::vector<Value> arguments; // Callback
    PromiseObject* promise = nullptr; // ResolveThenable
};

// An Iterator Record (§7.4.1): the iterator, its next method read once,
// and whether it has been stepped to its end or has thrown.
struct IteratorRecord {
    Value iterator;
    Value next_method;
    bool done = false;
};

// The outcome of running a script or calling into it from the outside.
struct Outcome {
    bool ok = true;
    Value value; // the completion value, or the thrown value
    bool parse_failed = false; // the thrown value is the SyntaxError of a script that did not parse
};

enum class PreferredType : std::uint8_t { Default, Number, String };

class Interpreter : public RootProvider {
public:
    Interpreter();
    ~Interpreter() override;
    Interpreter(Interpreter const&) = delete;
    Interpreter& operator=(Interpreter const&) = delete;

    Heap& heap() { return *m_heap; }
    // The current realm's (§9.4: the running execution context's Realm).
    Intrinsics const& intrinsics() const { return m_realm->intrinsics; }
    Intrinsics& intrinsics() { return m_realm->intrinsics; }
    Object* global() const { return m_realm->intrinsics.global; }
    // The current realm's [[GlobalThisValue]].
    Object* global_this() const { return m_realm->global_this ? m_realm->global_this : m_realm->intrinsics.global; }
    // Gives a realm its [[GlobalThisValue]], and `globalThis` on its global
    // object names it too.
    void set_global_this(RealmRecord&, Object*);
    RealmRecord* current_realm() const { return m_realm; }
    // The GlobalSymbolRegistry (§20.4.2.2), one for every realm here: an
    // ordinary object no script can reach, mapping each key to its symbol.
    Object* symbol_registry() const { return m_symbol_registry; }
    // CreateRealm with its intrinsics (§9.3.1, §9.3.2): a new realm record,
    // built with itself current and the previous current realm put back.
    // The interpreter keeps every realm it makes until its host lets it go.
    RealmRecord* create_realm();
    // Lets a realm go: the interpreter no longer keeps it, and it is
    // collected once nothing refers to it (a frame's, when the frame is
    // gone). The current realm is kept.
    void release_realm(RealmRecord*);
    // Makes a realm the current realm until the scope closes, and puts the
    // previous one back however the scope is left; a null realm leaves the
    // current one. How a call enters its function's realm
    // (PrepareForOrdinaryCall, §10.2.1.1) and how a host runs code in one.
    // A scope that enters script code makes its realm the incumbent one too.
    class RealmScope {
    public:
        enum class Code : std::uint8_t { Native, Script };
        RealmScope(Interpreter& interpreter, RealmRecord* realm, Code code = Code::Native)
            : m_interpreter(interpreter)
            , m_saved(interpreter.m_realm)
            , m_saved_script(interpreter.m_script_realm)
        {
            if (realm != nullptr)
                interpreter.m_realm = realm;
            if (code == Code::Script)
                interpreter.m_script_realm = interpreter.m_realm;
        }
        ~RealmScope()
        {
            m_interpreter.m_realm = m_saved;
            m_interpreter.m_script_realm = m_saved_script;
        }
        RealmScope(RealmScope const&) = delete;
        RealmScope& operator=(RealmScope const&) = delete;

    private:
        Interpreter& m_interpreter;
        RealmRecord* m_saved;
        RealmRecord* m_saved_script;
    };
    // The incumbent realm (HTML §8.1.3.5): the realm of the script code
    // running, which a native it calls leaves as it was, or the current realm
    // when no script code runs.
    RealmRecord* incumbent_realm() const { return m_script_realm ? m_script_realm : m_realm; }
    WellKnownAtoms const& atoms() const { return m_heap->atoms(); }

    // Runs a script as global code (§16.1.6). A parse error is a thrown
    // SyntaxError. `name` is for messages: a URL, "<inline>", a test path.
    // An `internal` script is one of the engine's own, named by `name`: it
    // is parsed once for the interpreter and run again in each realm that
    // asks, since every realm of a page (its frames') shares the
    // interpreter, which keeps each program it parses for its life.
    Outcome run_script(std::u16string_view source, std::string name = "", bool internal = false);
    Outcome run_script(std::string_view utf8_source, std::string name = "", bool internal = false);
    // Scripts parsed off this thread as they arrive (js/ScriptPreparer.h):
    // attached to this interpreter's heap now and detached before the heap
    // goes; a script run by its address takes the program parsed from the
    // same bytes instead of parsing.
    // False when the preparer is another heap's already: it is not kept.
    bool set_script_preparer(std::shared_ptr<ScriptPreparer>);

    // Modules (§16.2). The host names a module by a key — a URL, a path —
    // and supplies two hooks: one resolves a specifier against the
    // requesting module's key into a key (or fills `error`), the other
    // fetches a key's source text. parse_module makes the record over the
    // Module goal's parse (null with a SyntaxError pending; a key already
    // in the module map answers its record unparsed), load_module walks a
    // record's requests through the hooks parsing each new module into
    // the map, and link_module / evaluate_module are Link and Evaluate —
    // the latter answers the top-level promise, settled once the job
    // queue has drained. The map keeps every record for the realm's life.
    using ModuleResolver = std::function<std::optional<std::string>(std::string_view referrer_key, std::string_view specifier, std::string& error)>;
    using ModuleFetcher = std::function<std::optional<std::u16string>(std::string_view key, std::string& error)>;
    void set_module_hooks(ModuleResolver, ModuleFetcher);
    // Optional: told every key a module graph is about to fetch as soon as
    // the module asking for it is parsed, so the host can have the whole
    // level on its way at once; the fetcher above still answers each, in
    // order. A hint only: what it is told may be refused, or never asked.
    using ModulePrefetcher = std::function<void(std::string_view key)>;
    void set_module_prefetcher(ModulePrefetcher);
    // Optional: a function to be called in a task of the current realm's.
    // The module an import() had to fetch runs in one, as it would once the
    // network had answered; without this hook it runs in a microtask.
    using ImportTask = std::function<void(Value const& callback)>;
    void set_import_task(ImportTask task) { m_import_task = std::move(task); }
    ModuleRecord* parse_module(std::u16string_view source, std::string key);
    ModuleRecord* find_module(std::string_view key) const;
    bool load_module(ModuleRecord&);
    bool link_module(ModuleRecord&);
    std::optional<Value> evaluate_module(ModuleRecord&);

    // `import(specifier, options)` (§13.3.10) and `import.meta` (§13.3.12),
    // for the machine's two opcodes, which call these with the operands
    // already evaluated.
    // `referrer` is the program the running code was parsed from — it
    // names the module, or the script, the specifier is resolved against.
    // perform_import_call answers a promise whatever happens: from the
    // specifier's ToString onwards every failure rejects it rather than
    // propagating, and nullopt means only that the capability itself
    // could not be made. import_meta_for answers the running module's
    // meta object, made on the first request and kept on its record.
    std::optional<Value> perform_import_call(Program const* referrer, Value const& specifier, Value const& options);
    std::optional<Value> import_meta_for(Program const* referrer);
    // GetActiveScriptOrModule's answer for a program: the record it was
    // parsed into, or null for a classic script.
    ModuleRecord* module_of(Program const&) const;
    // Eval code is neither a script nor a module, and PerformEval
    // (§19.2.1.1) gives the eval execution context the caller's
    // [[ScriptOrModule]]: this walks a program out to the script or module
    // whose it is, which for eval code is the one the eval was written in —
    // and for a function made in eval code, which outlives the eval, the
    // same one. Every other program answers itself.
    Program const* referrer_program(Program const* program) const;
    // HostGetImportMetaProperties: the properties the host puts on a
    // fresh `import.meta` — `url` for a document. Without it the object
    // is empty, which is what a bare engine's meta object has.
    using ModuleMetaHook = std::function<void(Interpreter&, ModuleRecord&, Object& meta)>;
    void set_module_meta_hook(ModuleMetaHook hook) { m_module_meta_hook = std::move(hook); }

    // Calling into script from C++ (bindings, the event loop).
    std::optional<Value> call(Value const& callee, Value const& this_value, std::span<Value const> arguments);
    // The same call, for a caller that keeps the callee, `this` and the
    // arguments rooted itself until it returns (a built-in calling its
    // callback once per element): nothing is rooted again on the way.
    std::optional<Value> call_rooted(Value const& callee, Value const& this_value, std::span<Value const> arguments);
    std::optional<Value> construct(Value const& callee, std::span<Value const> arguments);
    // Construct with a new.target other than the callee (`super()`).
    std::optional<Value> construct(Value const& callee, std::span<Value const> arguments, Object* new_target);
    // Wraps call(): the thrown value becomes an Outcome instead of a
    // pending exception.
    Outcome call_outcome(Value const& callee, Value const& this_value, std::span<Value const> arguments);

    // Throwing. Each returns nullopt so a native can `return throw_…(…)`.
    std::nullopt_t throw_value(Value);
    std::nullopt_t throw_error(ErrorType, std::string_view message);
    std::nullopt_t throw_type_error(std::string_view message) { return throw_error(ErrorType::TypeError, message); }
    std::nullopt_t throw_range_error(std::string_view message) { return throw_error(ErrorType::RangeError, message); }
    std::nullopt_t throw_reference_error(std::string_view message) { return throw_error(ErrorType::ReferenceError, message); }
    std::nullopt_t throw_syntax_error(std::string_view message) { return throw_error(ErrorType::SyntaxError, message); }
    bool has_exception() const { return m_has_exception; }
    // [[CanBlock]] (§9.7): whether Atomics.wait may suspend this agent. A
    // window's may not (its event loop must not stall); a worker's may.
    bool can_block = true;
    // Whether realms show the SharedArrayBuffer constructor: a browser does
    // only when the page is cross-origin isolated (HTML §8.1.3.2), which no
    // page is yet. Atomics, and the SharedArrayBuffer a shared wasm memory
    // hands out, are there either way. hide_shared_array_buffer() also
    // takes it off the current realm's global.
    bool expose_shared_array_buffer = true;
    void hide_shared_array_buffer();
    // WebAssembly's machine for this interpreter's thread (RuntimeWasm.cpp).
    wasm::Machine& wasm_machine();
    Value const& exception() const { return m_exception; }
    Value take_exception();
    void clear_exception();
    // How many exceptions have been raised in this interpreter, caught or
    // not, and a watcher called with each as it is raised. What a page
    // catches and swallows is invisible everywhere else.
    std::uint64_t throws() const { return m_throws; }
    void watch_throws(std::function<void(Value const&)> watcher) { m_throw_watcher = std::move(watcher); }

    // Abstract operations (§7.1–§7.3). The ones that cannot throw are static.
    static bool to_boolean(Value const&);
    std::optional<Value> to_primitive(Value const&, PreferredType = PreferredType::Default);
    std::optional<double> to_number(Value const&);
    std::optional<double> to_integer_or_infinity(Value const&);
    std::optional<std::int32_t> to_int32(Value const&);
    std::optional<std::uint32_t> to_uint32(Value const&);
    std::optional<double> to_length(Value const&); // 0 … 2^53 − 1
    // RangeError past 2^53 − 1; `range_message` words it as V8 does for the
    // caller, a `%` in it standing for the integer that was out of range.
    std::optional<double> to_index(Value const&, std::string_view range_message = "Invalid index");
    std::optional<JsString*> to_string(Value const&);
    std::optional<Object*> to_object(Value const&);
    std::optional<PropertyKey> to_property_key(Value const&);
    static double to_number(double d) { return d; }
    static std::int32_t double_to_int32(double);
    static std::uint32_t double_to_uint32(double);
    static double to_integer_or_infinity(double);

    // Property access on any value (GetV boxes primitives through their
    // prototypes; a nullish base is a TypeError).
    std::optional<Value> get(Value const& base, PropertyKey const&);
    std::optional<Value> get(Value const& base, std::string_view name); // name interned on the way
    std::optional<Value> get(Object&, PropertyKey const&);
    // Set; in strict code a failure is a TypeError, otherwise silent.
    std::optional<bool> set(Value const& base, PropertyKey const&, Value const&, bool strict);
    std::optional<bool> set(Object&, PropertyKey const&, Value const&, bool strict);
    // CreateDataProperty(OrThrow) and DefinePropertyOrThrow.
    std::optional<bool> create_data_property(Object&, PropertyKey const&, Value const&, bool or_throw = true);
    // The essential internal methods as script sees them. Each of these
    // has a virtual on Object that cannot throw, and an exotic object
    // whose version runs script — a module namespace reading a binding in
    // its dead zone, a proxy running a trap — is routed from here to the
    // throwing method beside it. Every reflective built-in, every operator
    // and the machine go through these wrappers; a new site that
    // calls the virtual instead silently skips the trap.
    // Outer nullopt = a throw; inner = absent.
    std::optional<std::optional<PropertyDescriptor>> get_own_property(Object&, PropertyKey const&);
    // What the listing operations ask of [[GetOwnProperty]] — is there such
    // an own property, and is it enumerable (for-in, Object.keys and its
    // kin, spread, JSON) — answered for a property whose value is not made
    // yet without making it: listing an object's keys builds none of its
    // functions. nullopt = a throw.
    enum class Listed : std::uint8_t { Absent, Hidden, Enumerable };
    std::optional<Listed> own_enumerability(Object&, PropertyKey const&);
    // [[DefineOwnProperty]]: the array-length conversion of ArraySetLength
    // and a typed array's ToNumber happen here too. false = rejected.
    std::optional<bool> define_own_property(Object&, PropertyKey const&, PropertyDescriptor const&);
    std::optional<bool> define_property_or_throw(Object&, PropertyKey const&, PropertyDescriptor const&);
    std::optional<bool> delete_property_or_throw(Object&, PropertyKey const&);
    // [[GetPrototypeOf]]: nullopt is the throw, a contained null the null
    // prototype. Any walk up a prototype chain that a script can observe
    // takes this, since a proxy in the chain answers from a trap.
    std::optional<Object*> get_prototype_of(Object&);
    std::optional<bool> set_prototype_of(Object&, Object* prototype); // false = refused
    std::optional<bool> is_extensible(Object&);
    std::optional<bool> prevent_extensions(Object&); // false = refused
    std::optional<bool> has_property(Object&, PropertyKey const&);
    std::optional<bool> delete_property(Object&, PropertyKey const&); // false = non-configurable
    std::optional<std::vector<PropertyKey>> own_keys(Object&);
    std::optional<bool> has_property(Value const& base, PropertyKey const&);
    std::optional<Value> get_method(Value const& base, PropertyKey const&); // undefined when absent; TypeError when not callable
    std::optional<Function*> get_function(Value const& base, PropertyKey const&); // nullptr when absent

    std::optional<Value> invoke(Value const& base, PropertyKey const&, std::span<Value const> arguments);
    std::optional<Value> ordinary_to_primitive(Object&, PreferredType);
    std::optional<bool> instance_of(Value const&, Value const& target);
    std::optional<bool> ordinary_has_instance(Value const& constructor, Value const&);
    std::optional<Value> species_constructor(Object&, Function* default_constructor);
    // GetPrototypeFromConstructor (§10.1.14): `prototype` read from the
    // constructor `new` was applied to, or — when that is not an object —
    // the intrinsic `select` names, taken from the constructor's own realm
    // (GetFunctionRealm) rather than the caller's; with no new.target, the
    // current realm's. `select` is a pointer to an Intrinsics member, or a
    // callable taking the Intrinsics.
    template<typename Select>
    std::optional<Object*> get_prototype_from_constructor(Object* new_target, Select const& select)
    {
        RealmRecord* realm = m_realm;
        if (new_target != nullptr) {
            std::optional<Value> const prototype = get(*new_target, PropertyKey::atom(atoms().prototype));
            if (!prototype)
                return std::nullopt;
            if (prototype->is_object())
                return prototype->as_object();
            std::optional<RealmRecord*> const constructor_realm = get_function_realm(*new_target);
            if (!constructor_realm)
                return std::nullopt;
            realm = *constructor_realm;
        }
        return std::invoke(select, realm->intrinsics);
    }
    // GetFunctionRealm (§7.3.24): a function's own realm; a bound function's
    // and a proxy's are their target's, and a revoked proxy has none to give,
    // which is a TypeError. Anything that records no realm answers with the
    // current one.
    std::optional<RealmRecord*> get_function_realm(Object&);

    // ToNumeric (§7.1.3): a Number or a BigInt. ToBigInt (§7.1.13): a
    // TypeError for a Number, undefined, null or a symbol, a SyntaxError
    // for a string that spells no integer.
    std::optional<Value> to_numeric(Value const&);
    std::optional<BigInt*> to_bigint(Value const&);
    // A BigInt cell for an integer; the arithmetic's results come through here.
    Value bigint(BigInteger value);

    // Equality (§7.2.13–§7.2.16).
    static bool strict_equals(Value const&, Value const&);
    static bool same_value(Value const&, Value const&);
    static bool same_value_zero(Value const&, Value const&);
    std::optional<bool> loose_equals(Value const&, Value const&);
    // Abstract relational comparison; nullopt-inner = undefined (NaN).
    std::optional<std::optional<bool>> less_than(Value const& left, Value const& right, bool left_first);

    static bool is_callable(Value const& v) { return v.is_object() && v.as_object()->is_callable(); }
    static bool is_constructor(Value const& v) { return v.is_object() && v.as_object()->is_constructor(); }
    static bool is_array(Value const& v) { return v.is_object() && v.as_object()->is_array(); }
    // IsArray (§7.2.2) in full: a proxy answers for its target, however
    // deep the nesting, and a revoked one is a TypeError — so this can
    // throw where the static test above, which knows only an Array exotic
    // object, cannot. Every script-visible IsArray takes this one.
    std::optional<bool> is_array(Object&);
    std::optional<bool> is_regexp(Value const&);
    std::optional<double> length_of_array_like(Object&);
    std::optional<std::vector<Value>> create_list_from_array_like(Value const&);
    // The iterator protocol (§7.4). A record's two values are the caller's
    // to root across the loop; every step may run script.
    std::optional<IteratorRecord> get_iterator(Value const& iterable); // TypeError when not iterable
    std::optional<IteratorRecord> get_iterator_from_method(Value const& iterable, Value const& method);
    // GetIterator with the async hint (§7.4.3): @@asyncIterator, or the
    // sync iterator wrapped so that each result comes through a promise.
    std::optional<IteratorRecord> get_async_iterator(Value const& iterable);
    // IteratorStepValue: true with the value in `out`; false at the end;
    // nullopt on a throw. Either of the last two marks the record done.
    std::optional<bool> iterator_step(IteratorRecord&, Value& out);
    // IteratorClose. With `throwing` an exception is pending and stays the
    // outcome whatever return() does; otherwise false means return() threw
    // or answered a non-object, and that error is now the pending one.
    bool iterator_close(IteratorRecord const&, bool throwing);
    std::optional<std::vector<Value>> iterable_to_list(Value const& iterable);
    Object* create_iter_result(Value const& value, bool done); // { value, done }
    // The typeof string (§13.5.3).
    JsString* type_of(Value const&);

    // Making things.
    // null = Object.prototype; `slots`: how many property values it is expected to hold (it has room for them in itself).
    Object* new_object(Object* prototype = nullptr, std::uint32_t slots = Object::usual_inline_slots);
    ArrayObject* new_array(std::span<Value const> elements = {});
    JsString* string(std::u16string_view s) { return m_heap->string(s); }
    JsString* string(std::string_view utf8) { return m_heap->string(utf8); }
    JsString* atom(std::string_view utf8) { return m_heap->atom(utf8); }
    PropertyKey key(std::string_view utf8) { return m_heap->key(utf8); }
    PropertyKey key(std::u16string_view s) { return m_heap->key(s); }
    // A native function with `name` and `length` set as §10.3.3 has them.
    NativeFunction* new_native(std::string_view name, int length, NativeFunction::Callback,
        NativeFunction::ConstructCallback = {});
    // The same from a description (a plain function, no closure), named by
    // the key it is defined as; `home` is the object it is defined on.
    NativeFunction* new_native(NativeSpec const&, PropertyKey const& key, NativeFunction::Role = NativeFunction::Role::Method,
        Object* home = nullptr);
    // The described native running now, innermost: how an entry that serves
    // several properties reads which one it was called as (its key, its
    // role, its description's datum). Null outside one.
    NativeFunction* active_native() const { return m_active_native; }
    class ActiveNative {
    public:
        ActiveNative(Interpreter& interpreter, NativeFunction* function)
            : m_interpreter(interpreter)
            , m_saved(interpreter.m_active_native)
        {
            interpreter.m_active_native = function;
        }
        ~ActiveNative() { m_interpreter.m_active_native = m_saved; }
        ActiveNative(ActiveNative const&) = delete;
        ActiveNative& operator=(ActiveNative const&) = delete;

    private:
        Interpreter& m_interpreter;
        NativeFunction* m_saved;
    };
    // A native function carrying traced slots (see ClosureFunction).
    ClosureFunction* new_closure(std::string_view name, int length, std::vector<Value> slots, ClosureFunction::Callback);
    // An AggregateError with `errors` as given (an array) and a message.
    Object* new_aggregate_error(Value const& errors, std::string_view message);
    Object* new_error(ErrorType, std::string_view message);
    Object* new_error(ErrorType, JsString* message);
    // ScriptFunction from an AST node, closed over `scope` (§10.2.3 +
    // MakeConstructor), keeping the class body's Private Names it was
    // made in, when it was.
    ScriptFunction* new_script_function(FunctionNode const&, Environment* scope, PrivateEnvironment* private_environment = nullptr);

    // Rooting.
    class Roots {
    public:
        explicit Roots(Interpreter& interpreter)
            : m_interpreter(interpreter)
            , m_mark(interpreter.m_roots.size())
        {
        }
        ~Roots() { m_interpreter.m_roots.resize(m_mark); }
        Roots(Roots const&) = delete;
        Roots& operator=(Roots const&) = delete;

    private:
        Interpreter& m_interpreter;
        std::size_t m_mark;
    };
    // Keeps `value` alive until the enclosing Roots closes. Returns a
    // reference into the root stack, stable until that scope closes, so
    // a native can update it in place.
    Value& root(Value value) { return m_roots.push_back(value); }
    void trace_roots(Tracer&) override;
    void clear_weak_roots() override;

    // The job queue (§9.5). Promise reactions and queueMicrotask callbacks
    // share one FIFO; the host drains it at every microtask checkpoint
    // with run_jobs, or one job at a time with run_next_job. A rejection
    // nobody has handled by the end of a drain is reported to on_console
    // once, as "Uncaught (in promise) …".
    void enqueue_job(Job);
    void enqueue_microtask(Value const& callback, std::span<Value const> arguments);
    bool has_pending_jobs() const { return !m_jobs.empty(); }
    void clear_jobs();
    // Runs the oldest job; false when there was none. A throw the job could
    // not turn into a rejection (a callback job's, or a broken capability)
    // lands in *thrown when given, else is dropped.
    bool run_next_job(Value* thrown);
    // Runs jobs until the queue is empty (or the script is terminated),
    // reporting each throw, then the unhandled rejections.
    void run_jobs(std::function<void(Value const&)> const& report);
    // HostPromiseRejectionTracker (§27.2.1.9): `rejected` = the "reject"
    // operation, else "handle". A rejection is remembered with the realm
    // that was running when it happened (HTML §8.1.7.3: the current
    // settings object), which is where it is reported.
    void track_rejection(PromiseObject&, bool rejected);
    // Reports the oldest batch of rejections left without a handler by a
    // drain (one batch per drain, HTML's "about-to-be-notified" list):
    // each to on_unhandled_rejection first, when the host gave one, then
    // to on_console unless the host said it took it; the promise is then
    // outstanding, and a handler coming to it later is on_rejection_handled.
    void report_unhandled_rejections();
    // The host's part of the tracker. on_rejections_pending is told at the
    // end of each drain that left rejections unhandled, and then decides
    // when report_unhandled_rejections runs for that batch (HTML queues a
    // task per batch, which report one batch each, oldest first); without
    // it the drain reports at once. on_unhandled_rejection answers whether
    // the host took the rejection — an unhandledrejection event canceled —
    // so that nothing is printed; on_rejection_handled is a handler coming
    // to a promise already reported (rejectionhandled).
    std::function<void()> on_rejections_pending;
    std::function<bool(PromiseObject&, RealmRecord*)> on_unhandled_rejection;
    std::function<void(PromiseObject&, RealmRecord*)> on_rejection_handled;

    // Direct eval (§19.2.1.1) from the evaluator; `eval` the function is
    // the indirect form. Exposed for the bindings' inline event handlers.
    std::optional<Value> eval_in(std::u16string_view source, Environment* scope, bool strict, Value this_value,
        PrivateEnvironment* private_environment = nullptr);
    // Compiles a function from parameter and body texts (`new Function`
    // and its generator/async kin, and an `onclick="…"` attribute).
    std::optional<Value> compile_function(std::u16string_view parameters, std::u16string_view body,
        Environment* scope = nullptr, DynamicFunctionKind kind = DynamicFunctionKind::Normal);
    // CreateDynamicFunction (§20.2.1.1.1) proper — `Function` and its kin —
    // which asks the host first: HostEnsureCanCompileStrings, below. The
    // function's [[Prototype]] comes from new.target (null when called),
    // and the function itself belongs to the running realm.
    std::optional<Value> create_dynamic_function(std::u16string_view parameters, std::u16string_view body,
        DynamicFunctionKind kind, Object* new_target);
    // HostEnsureCanCompileStrings (§19.2.1.2): asked before eval, direct
    // or indirect, and before Function and its kin compile a string; a
    // message back is the EvalError thrown instead. Unset, every string
    // compiles. The page's Content Security Policy answers it.
    std::function<std::optional<std::string>()> on_compile_strings;
    // The same for WebAssembly's byte compilation (CSP's wasm-unsafe-eval):
    // a message back is the CompileError the compilation becomes.
    std::function<std::optional<std::string>()> on_compile_wasm;
    // Work the engine hands off this thread — a WebAssembly module's
    // validation and compile: `work` on another thread, then `done` back on
    // this one as a task of its loop. Unset, or when the host has no way to
    // be woken, both run here and now (Realm sets it).
    std::function<void(std::function<void()> work, std::function<void()> done)> run_off_thread;
    // Values kept alive while work is off the thread, under the id keep_for_later gives.
    std::uint64_t keep_for_later(std::vector<Value> values);
    std::vector<Value> take_kept(std::uint64_t id);
    // Told when a realm's WebAssembly namespace is made (at its first
    // touch): the Web API adds its streaming pair to it.
    std::function<void(Object& webassembly)> on_webassembly_namespace;
    // HostGetCodeForEval (§19.2.1.1 step 2, as Trusted Types has it): a
    // value handed to eval that is not a string is the host's to turn into
    // code — a TrustedScript's text — or eval answers it unchanged.
    std::function<std::optional<JsString*>(Value const&)> on_code_for_eval;
    // Every string that becomes code — eval's, direct or indirect, and the
    // parameters and body a Function constructor is given — handed to a
    // watcher as it is compiled, numbered from 1. While a watcher is set, an
    // eval's program is named `eval#<number>` instead of `eval`, so a stack
    // says which of them a frame is in. What a program builds at run time
    // shows nowhere else.
    std::function<void(std::uint64_t number, std::u16string_view kind, std::u16string_view parameters, std::u16string_view body)>
        on_compiled_string;

    // Limits and instrumentation.
    void set_call_depth_limit(int depth) { m_call_depth_limit = depth; }
    int call_depth() const { return m_call_depth; }
    // How much of the C++ stack a script may use before a RangeError. A
    // depth count alone cannot know a frame's size; the evaluator also
    // measures the stack against where it was entered. The default assumes
    // an 8 MB stack; a host on a bigger one says so here
    // (platform::js_stack_budget_for), and gets the depth a page written
    // against V8 expects.
    void set_stack_budget(std::size_t bytes) { m_stack_budget = bytes; }
    std::size_t stack_budget() const { return m_stack_budget; }
    // The stack so far against that budget: false with a RangeError
    // pending. Every entry to the run loop from C++ (a native calling back,
    // a getter, a constructor) is held to it, but not a script's call to a
    // script function, which takes no C++ stack; a native that recurses
    // once per level of a structure the script built — a chain of proxies
    // falling through to one another's targets — asks before descending.
    bool stack_ok();
    // Stopping a runaway script. The evaluator counts steps (a loop's
    // back-edge, a call) and every `interval` of them asks should_stop; a
    // yes ends the script with an uncatchable termination — no catch or
    // finally runs — which run_script reports as a thrown RangeError
    // "script terminated" and terminated() remembers. The shell's
    // slow-script stop and the test runners' deadlines use it.
    void set_interrupt(std::function<bool()> should_stop, std::uint32_t interval = 10000)
    {
        m_should_stop = std::move(should_stop);
        m_interrupt_interval = std::clamp<std::uint32_t>(interval, 1, 0x7FFFFFFF);
        m_budget = std::min(m_budget, static_cast<std::int32_t>(m_interrupt_interval));
    }
    bool terminated() const { return m_terminated; }
    void clear_termination() { m_terminated = false; }
    // What turning source into code has cost, for the host's account of a
    // page: the programs parsed (scripts, modules and evals) and the code
    // units they came to, what parsing took on the steady clock, and the
    // function bodies compiled — each at its first call, so this goes on
    // for as long as the page runs — and what compiling took.
    struct Account {
        std::size_t programs_parsed = 0;
        std::size_t source_code_units = 0;
        double parse_ms = 0; // with the late parses below
        // Function bodies the first parse checked and let go of, parsed at
        // their first call (lazy parsing): how many, and their share of
        // parse_ms.
        std::size_t bodies_parsed_late = 0;
        double late_parse_ms = 0;
        // Scripts parsed off the page's thread as they arrived
        // (js/ScriptPreparer.h), taken when the page ran them: how many,
        // what parsing them took on the pool's thread (not in parse_ms),
        // and what the page's thread waited for one still parsing.
        std::size_t programs_parsed_ahead = 0;
        double parse_ahead_ms = 0;
        double parse_ahead_wait_ms = 0;
        std::size_t functions_compiled = 0;
        double compile_ms = 0;
        // Code blocks given machine code (js/jit), the memory it takes and
        // what making it took; their instructions, and how many of those
        // have a template of their own rather than the step.
        std::size_t blocks_compiled_to_machine = 0;
        std::size_t machine_code_bytes = 0;
        std::size_t machine_instructions = 0;
        std::size_t machine_inline_instructions = 0;
        double machine_compile_ms = 0;
        // Under SASHFOLD_VM_PROFILE=1 alone: where running went — the run
        // loop's own work, and the natives it called (built-ins and the
        // host's bindings), each net of the other — the natives called, and
        // each instruction's count, by opcode.
        double vm_ms = 0;
        double natives_ms = 0;
        std::size_t native_calls = 0;
        std::vector<std::uint64_t> executed;
        // The counting build's finer view of the two operator instructions:
        // each Binary by its operator and what its operands were (index
        // operator × 3 + 0 two int32s, 1 two numbers, 2 anything else), and
        // each Unary by its operator.
        std::vector<std::uint64_t> binary_kinds;
        std::vector<std::uint64_t> unary_ops;
        // Each native's own share (net of the script it calls back), by the
        // function, with the name it had when first called.
        struct NativeTally {
            std::string name;
            std::size_t calls = 0;
            double ms = 0;
        };
        std::unordered_map<void const*, NativeTally> natives;
    };
    Account const& account() const { return m_account; }
    Account& account_for_update() { return m_account; }
    // The profile (SASHFOLD_VM_PROFILE=1 in the environment, or turned on
    // here): off, it costs the run loop one test per entry.
    bool vm_profiling() const { return m_vm_profile; }
    void set_vm_profiling(bool on) { m_vm_profile = on; }
    // While one lives, the time passes to `into` (the run loop's figure, or
    // a native's tally), and back to what had it before when it ends: so a
    // native's time is its own, and the script it calls back is the run
    // loop's. A null `into`, or the profile off, and it does nothing.
    class ActivityScope {
    public:
        ActivityScope(Interpreter& interpreter, double* into)
            : m_interpreter(interpreter.m_vm_profile && into != nullptr ? &interpreter : nullptr)
        {
            if (m_interpreter != nullptr)
                m_was = m_interpreter->switch_activity(into);
        }
        ~ActivityScope()
        {
            if (m_interpreter != nullptr)
                m_interpreter->switch_activity(m_was);
        }
        ActivityScope(ActivityScope const&) = delete;
        ActivityScope& operator=(ActivityScope const&) = delete;

    private:
        Interpreter* m_interpreter;
        double* m_was = nullptr;
    };
    // The run loop's figure, and a native's tally (counted as called), for
    // an ActivityScope; null with the profile off.
    double* vm_activity() { return m_vm_profile ? &m_account.vm_ms : nullptr; }
    // The profile as text: the split, and the `rows` natives that took most.
    std::string profile_text(std::size_t rows) const;
    // What the inline caches (js/Feedback.h) answered, and what they had to
    // look up: always counted.
    std::uint64_t cache_hits() const;
    std::uint64_t cache_misses() const;
    // The reads and writes by a computed key on an object that went through
    // the cache (base[key] with a name, a symbol, or an index of an object
    // whose indices are ordinary properties), and how many of them missed.
    std::uint64_t keyed_cache_lookups() const;
    std::uint64_t keyed_cache_misses() const;
    // The heap's lazy census as text (Heap::LazyCensus): what was put off,
    // what was asked for after all, and the `rows` names made at once most.
    std::string lazy_census_text(std::size_t rows) const;
    double* native_activity(Object const& function);
    // A program was parsed from this many code units, from that moment on.
    void note_parsed(std::size_t code_units, std::chrono::steady_clock::time_point started)
    {
        ++m_account.programs_parsed;
        m_account.source_code_units += code_units;
        m_account.parse_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    }
    // A body let go of at the first parse was parsed at its first call.
    void note_parsed_late(std::chrono::steady_clock::time_point started)
    {
        double const ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        ++m_account.bodies_parsed_late;
        m_account.late_parse_ms += ms;
        m_account.parse_ms += ms;
    }
    void note_machine_code(std::size_t bytes, std::size_t inline_instructions, std::size_t instructions, std::chrono::steady_clock::time_point started)
    {
        ++m_account.blocks_compiled_to_machine;
        m_account.machine_code_bytes += bytes;
        m_account.machine_inline_instructions += inline_instructions;
        m_account.machine_instructions += instructions;
        m_account.machine_compile_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    }
    void note_compiled(std::chrono::steady_clock::time_point started)
    {
        ++m_account.functions_compiled;
        m_account.compile_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    }
    // A heap over its ceiling (Heap::set_limit) ends the script at its next
    // step the same way, and every script after it at its first: the page
    // has what it has and gets no more.
    bool out_of_memory() const { return m_heap->over_limit(); }
    // Every console.* call and every uncaught error ends up here.
    std::function<void(std::string_view level, std::string_view message)> on_console;
    // A description of a thrown value: "TypeError: x is not a function".
    std::string describe(Value const&);
    // What an error's `stack` holds: the "Name: message" line, then a line
    // for each function running now, innermost first — its name, the script
    // it was written in and where in that script it begins (the engine keeps
    // no position for the instruction itself). Never runs script. Twelve
    // functions at most, as an error keeps; a trace may ask for more.
    std::string stack_text(Value const& error, std::size_t most = 12);
    // The lines of an error's captured stack after its first, each on a line
    // of its own and led by one, when SASHFOLD_ERROR_STACKS is set in the
    // environment; empty otherwise, and for a value that is no error. What a
    // host appends to the console's line for an uncaught error when someone
    // is looking for where it came from.
    std::string stack_lines_for_console(Value const& thrown);
    // The realm keeps every program it ran: functions point into them.
    void keep(std::unique_ptr<Program>);

    // The evaluator's mechanisms (Evaluator.h), which the bytecode machine
    // and the library call. Internal to src/js.
    struct Impl;
    Impl& impl() { return *m_impl; }

private:
    friend struct Impl;
    friend class ScriptFunction;
    // HostLoadImportedModule for a dynamic request, and the continuation
    // after it: the graph is loaded, linked and evaluated, and the
    // capability settles with the namespace or with the error of
    // whichever phase failed. False means the realm was terminated or a
    // settling call itself failed; every other failure is a rejection.
    bool load_imported_module(std::string const& referrer_key, std::string const& specifier,
        std::span<ImportAttribute const> attributes, PromiseCapability const& capability);
    // ContinueDynamicImport's link and evaluation (§13.3.10.3).
    bool finish_import(ModuleRecord& record, PromiseCapability const& capability);
    // AllImportAttributesSupported (§13.3.10.1): HostGetSupportedImportAttributes
    // answers one key here, `type`, so a request carrying any other key is
    // not supported at all. False with the TypeError pending then.
    bool all_import_attributes_supported(std::span<ImportAttribute const> attributes, std::string const& specifier);
    // Records what an eval Program inherited its [[ScriptOrModule]] from.
    void note_eval_referrer(Program const& eval_program, Program const* caller);
    std::unique_ptr<Heap> m_heap;
    std::unique_ptr<Impl> m_impl;
    // The machine this interpreter's thread runs WebAssembly on, made at
    // first use; after the heap, so it goes first (it is one of the heap's roots).
    std::unique_ptr<wasm::Machine> m_wasm_machine;
public:
    // Atomics.waitAsync's waits not yet settled (RuntimeShared.cpp), settled
    // at the start of every run_jobs; before the heap goes, like the machine.
    std::unique_ptr<RootProvider> async_waits;
    bool has_pending_async_waits() const;
private:
    // The current realm (§9.4): the running function's, or the one a host
    // entered.
    RealmRecord* m_realm = nullptr;
    // The realm of the script code running, while any runs: what
    // incumbent_realm() answers before the current realm.
    RealmRecord* m_script_realm = nullptr;
    // Every realm made here and not let go, traced.
    std::vector<RealmRecord*> m_realms;
    NativeFunction* m_active_native = nullptr;
    Object* m_symbol_registry = nullptr;
    // Blocks that never move, so that the reference root() hands out
    // survives every later push, and that stay once made: a deque gave a
    // block back the moment a call's roots left it and asked for it again
    // on the next call, two allocations a call for a stack that sits at a
    // block's edge.
    ChunkedStack<Value> m_roots;
    std::unordered_map<std::uint64_t, std::vector<Value>> m_kept; // keep_for_later
    std::uint64_t m_next_kept = 1;
    std::vector<std::unique_ptr<Program>> m_programs;
    // The engine's own scripts already parsed, by name: the tree (kept in
    // m_programs), its statement list as a body, and the source's length in
    // each encoding it arrived in, which a later run must match.
    struct InternalProgram {
        Program const* program = nullptr;
        FunctionNode const* body = nullptr;
        std::size_t utf16_units = 0;
        std::size_t utf8_bytes = 0;
    };
    std::unordered_map<std::string, InternalProgram> m_internal_programs;
    std::shared_ptr<ScriptPreparer> m_script_preparer;
    // ScriptEvaluation's steps after the parse: the global declarations, then
    // the statement list, in the current realm.
    Outcome evaluate_script(Program const& tree, FunctionNode const& body);
    // An eval Program against the program it takes its script or module
    // from: the program of the context the direct eval ran in, already
    // walked out of any eval of its own, so no chain here is longer than
    // one hop. Every program is kept for the life of the realm, in
    // m_programs or on a record, so neither a key nor a value dangles.
    std::unordered_map<Program const*, Program const*> m_eval_referrers;
    ModuleResolver m_module_resolver;
    ModuleFetcher m_module_fetcher;
    ModulePrefetcher m_module_prefetcher;
    ImportTask m_import_task;
    ModuleMetaHook m_module_meta_hook;
    std::deque<Job> m_jobs; // traced
    // A rejection and the realm it is reported in: the ones of the drain
    // under way, the batches earlier drains left (each HTML's
    // about-to-be-notified list of one checkpoint, awaiting its report),
    // and the ones reported whose handler, should one come, is news (the
    // outstanding set; a weak set in HTML, strong and bounded here).
    struct TrackedRejection {
        PromiseObject* promise = nullptr;
        RealmRecord* realm = nullptr;
    };
    std::vector<TrackedRejection> m_unhandled_rejections; // traced
    std::deque<std::vector<TrackedRejection>> m_rejection_batches; // traced
    std::vector<TrackedRejection> m_reported_rejections; // traced
    Value m_exception;
    bool m_has_exception = false;
    // Every exception raised, caught or not, and a watcher for whoever
    // counts them: a page that catches what it cannot do leaves no other
    // trace of having tried.
    std::uint64_t m_throws = 0;
    std::function<void(Value const&)> m_throw_watcher;
    std::uint64_t m_compiled_strings = 0; // numbers what on_compiled_string is handed
    int m_call_depth = 0;
    // The ceiling on calls in progress, above what V8 reaches on the
    // megabyte of frames it gives a page (12,517 calls of a function with
    // nothing in it, measured on Node 26, 2026-09-24), so a page written
    // against Chrome never meets a RangeError here that it does not meet
    // there. A script's call to a script function takes no C++ stack (the
    // run loop pushes its frame and goes on), so for a plain recursion this
    // is the guard; one through natives is held to the stack budget first.
    int m_call_depth_limit = 20000;
    char const* m_stack_base = nullptr; // recorded whenever script is entered from outside
    std::size_t m_stack_budget = 4u * 1024u * 1024u; // about 1,100 levels of a recursion through a native; hosts set theirs
    std::function<bool()> m_should_stop;
    std::uint32_t m_interrupt_interval = 10000;
    // Steps left before the next look at the heap and should_stop
    // (Impl::tick): one spent at each loop back-edge and call, all of them
    // by the heap when it passes its ceiling. With no should_stop the
    // looks come every heap_look_steps.
    static constexpr std::int32_t heap_look_steps = 0x10000;
    std::int32_t m_budget = heap_look_steps;
    bool m_terminated = false;
    Account m_account;
    // The profile's clock: which of the account's figures the time now
    // passing goes to (none outside script), and since when.
    bool m_vm_profile = false;
    double* m_activity = nullptr;
    std::chrono::steady_clock::time_point m_activity_since;
    double* switch_activity(double* into)
    {
        auto const now = std::chrono::steady_clock::now();
        if (m_activity != nullptr) {
            double const spent = std::chrono::duration<double, std::milli>(now - m_activity_since).count();
            *m_activity += spent;
            if (m_activity != &m_account.vm_ms)
                m_account.natives_ms += spent; // a native's tally: the natives' whole too
        }
        double* const was = m_activity;
        m_activity = into;
        m_activity_since = now;
        return was;
    }
};

}
