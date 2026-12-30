#pragma once

// T1, the baseline compiler (_plans/js-JIT-DESIGN.md §5 and §5.1): a code
// block's bytecode turned into machine code in one pass. The code is
// T0's frame's own: between instructions everything it has is in the
// frame (but the operand stack's top, which it keeps in a register and
// writes back before any call out), so it can be entered at any
// instruction — its entry jumps on `frame.pc` through a table of every
// instruction's address — and left at any instruction for the run loop.
// The hot instructions are written out inline (locals, constants, int32
// arithmetic and comparisons, jumps on booleans, the named-property cache,
// dense array reads), each with its fast path only; everything else, and
// every fast path's miss, is a call to the interpreter's own handler for
// the instruction (Interpreter::Impl::vm_step), so T1 computes what T0
// computes by construction.

#include "platform/ExecutableMemory.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <string>
#include <vector>

namespace sashfold::js {

class Cell;
struct CodeBlock;
struct ElementSite;
class FeedbackVector;
class Frame;
class JsString;
struct PropertySite;
class Value;
struct Instruction;

}

namespace sashfold::js::jit {

// Whether this build can run machine code it writes: x86-64 on Linux (the
// System V convention) and on Windows (Win64's, with its unwind data), and
// AArch64 on Linux and macOS (AAPCS64; Apple silicon's MAP_JIT).
#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__linux__) || defined(_WIN32))
inline constexpr bool available = true;
#elif defined(__aarch64__) && (defined(__linux__) || defined(__APPLE__))
inline constexpr bool available = true;
#else
inline constexpr bool available = false;
#endif

// What a walk of a plain array in place rests on (a for-of's, an array
// pattern's: Interpreter::Impl::iterates_as_plain_array), for code that
// makes the walk itself: the realm, the shape of its arrays that have no
// properties of their own, and where its Array.prototype keeps its
// iterator method and its array iterators' prototype their `next`, with
// the functions those were born as and the heap's prototype epoch at which
// they were found so. The five cells are kept alive by the code.
struct ArrayWalk {
    void const* realm = nullptr; // RealmRecord*
    void* shape = nullptr; // Shape*
    void* array_prototype = nullptr; // Object*
    void* iterator_prototype = nullptr; // Object*
    void* values = nullptr; // Object*
    void* next = nullptr; // Object*
    std::uint32_t values_slot = 0;
    std::uint32_t next_slot = 0;
    std::uint32_t epoch = 0;
};

// The function optimized code is being written for, when the engine knows
// it: its scope (an Environment; the code may name the values of bindings
// that lie outward from it) and its realm (a RealmRecord, null when the
// function runs in its caller's).
struct ScopeFacts {
    void const* scope = nullptr;
    void const* realm = nullptr;
};

// What the code calls for an instruction it has no template for, or whose
// fast path missed: runs the instruction at frame.pc and answers its
// RunStatus, zero-extended.
using StepHelper = std::uint32_t (*)(void* interpreter, Frame* frame, Frame** next);

// The calls the code makes into the engine. Besides the step, each is a
// plain function that neither throws nor collects, so the code calls it
// with nothing written back to the frame.
struct Helpers {
    StepHelper step = nullptr;
    // A global name's value as its site's answer gives it (a data property
    // of the global object, a script's let or const), or 0 — the empty
    // value — when the site has no answer that holds.
    std::uint64_t (*global)(void* interpreter, PropertySite* site, JsString* name) = nullptr;
    // A named read of an object (the value's bits) as its site's answer
    // gives it when the answer calls nothing — an own or inherited data
    // property, an absent one, an array's length — or 0 when it has none
    // that holds.
    std::uint64_t (*named)(void* interpreter, PropertySite* site, Value const* base, JsString* name) = nullptr;
    // A Call (the frame's pc already past it, its top written back): the
    // site recorded and a plain script function entered (Switched, `next`
    // the callee), or any other callee called and its result in place
    // (Stepped); Threw, or Stepped at a handler that caught the throw.
    std::uint32_t (*call)(void* interpreter, Frame* frame, Frame** next, Instruction const* call) = nullptr;
    // A Return (the top written back): Switched to the caller (`next`), or
    // Completed.
    std::uint32_t (*ret)(void* interpreter, Frame* frame, Frame** next) = nullptr;
    // A read base[key] (`operands` the two, in that order) as the run loop
    // answers it when nothing is made and nothing runs: a typed array's
    // element of a Number kind, a dense element, or the stub cache's answer
    // that calls nothing for a key the engine already knows (a string that
    // has been a key before, a symbol, an index of an ordinary object). The
    // value's bits, or 0 for the step to take it. `site` may be null.
    std::uint64_t (*keyed)(void* interpreter, ElementSite* site, Value const* operands) = nullptr;
    // A write base[key] = value (`operands` the three) made the same way:
    // a dense element that is there, a typed array's element of a Number
    // kind given a Number, an own writable data property the stub cache
    // knows. 1 when it was made, 0 for the step to make it.
    std::uint32_t (*keyed_store)(void* interpreter, ElementSite* site, Value* operands) = nullptr;
    // The code's own call (`call` the Call at hand, the frame's pc past it
    // and its top written back): the callee's frame pushed and entered as
    // the interpreter enters a plain script function it has entered
    // before, or null with nothing done, for the call helper to make the
    // call. And that call's end: the frame popped, the caller's frame
    // answered. Neither throws.
    Frame* (*enter)(void* interpreter, Frame* frame, Instruction const* call) = nullptr;
    Frame* (*leave)(void* interpreter, Frame* frame) = nullptr;
    // The ones below may make a cell, so the code writes the frame's top
    // back before it calls them (a collection traces the operands); none
    // throws.
    // GetIterator's question for a for-of or an array pattern: whether
    // `value` is a plain array that is walked in place (1) or wants a real
    // iterator (0, the step's).
    std::uint32_t (*plain_iteration)(void* interpreter, Value const* value) = nullptr;
    // Whether array iteration is still as the realm was born with it: a
    // walk in place that ends early then has nothing to close.
    std::uint32_t (*walk_pristine)(void* interpreter) = nullptr;
    // A new empty array with room for `capacity` elements, and a new
    // empty object with room for as many properties: the value's bits.
    std::uint64_t (*new_array)(void* interpreter, std::uint32_t capacity) = nullptr;
    std::uint64_t (*new_object)(void* interpreter, std::uint32_t capacity) = nullptr;
    // DefinePropertyNamed over `operands` (the object, the value): made
    // when the object's shape has been given that name before (1), else
    // left to the step (0).
    std::uint32_t (*define_named)(void* interpreter, Value* operands, JsString* name) = nullptr;
    // ToString of a number, in place (1); anything else left as it is (0).
    std::uint32_t (*number_to_string)(void* interpreter, Value* operand) = nullptr;
    // StringConcat over `operands` (two strings): the joined string's
    // bits, or 0 when it would be too long (the step's RangeError).
    std::uint64_t (*concat)(void* interpreter, Value const* operands) = nullptr;
    // A block whose function has been called often enough (Tier::countdown
    // ran out): the engine may give it optimized code and say where that
    // is entered (Tier::optimized_entry). And optimized code that has left
    // through its guards too often: the engine stops entering it.
    // The frame of a call that optimized code had written into its caller
    // (the callee's registers and `depth` operands already lie where its
    // frame's go, the caller's pc and top written back as after the Call):
    // pushed as Interpreter::Impl::enter_plain_call pushes one, but for
    // those values, which stay.
    Frame* (*inline_frame)(void* interpreter, Frame* caller, Instruction const* call, std::uint32_t depth) = nullptr;
    void (*tier_up)(void* interpreter, CodeBlock const* block) = nullptr;
    void (*drop_optimized)(void* interpreter, CodeBlock const* block) = nullptr;
    // A loop's turn in the baseline's code that ran the block's count out
    // (`frame` the one running, its top written back; `pc` the Step): the
    // engine may give the block optimized code, as tier_up does, and
    // answers where that code takes up this frame at the loop's head
    // (everything it reads is in the frame, as it is here), or null for
    // the baseline's code to go on.
    void const* (*loop_turn)(void* interpreter, Frame* frame, CodeBlock const* block, std::uint32_t pc) = nullptr;
    // tier_up for a call that is being entered: `function` is the callee
    // (the engine reads its scope for the code it writes).
    void (*tier_up_call)(void* interpreter, CodeBlock const* block, void* function) = nullptr;
};

// What a block's baseline code reads and moves each time its function is
// called with the code's own call: how many more calls until the engine
// is asked for optimized code, where that code is entered once there is
// some (its Code::call_entry), and how often it has been left by a guard.
struct Tier {
    std::int32_t countdown = 0;
    std::uint32_t unused = 0;
    void const* optimized_entry = nullptr;
    std::uint64_t exits = 0;
    // The optimized code's entry for a frame already pushed (its
    // Code::native_entry).
    void const* optimized_native_entry = nullptr;
};
static_assert(offsetof(Tier, countdown) == 0 && offsetof(Tier, optimized_entry) == 8 && offsetof(Tier, exits) == 16
    && offsetof(Tier, optimized_native_entry) == 24);

// A status no RunStatus has: the code was entered at, or jumped to, a pc
// outside the block — the engine's fault, reported as one.
inline constexpr std::uint32_t bad_pc = 0xFF;

// Where the code finds what it reads of the engine's structures: offsets
// inside them as this build lays them out, measured by the engine
// (MachineLayout in Vm.cpp), and where the interpreter keeps the two
// counters the code moves. An offset the engine could not vouch for
// leaves its template out (`arrays` false: dense reads go to the step).
struct Layout {
    std::int32_t frame_code = 0; // the frame's CodeBlock
    std::int32_t frame_pc = 0;
    std::int32_t frame_stack_top = 0; // the operand stack's top (Value*)
    std::int32_t frame_registers = 0; // the registers' base (Value*)
    std::int32_t frame_this = 0; // a plain function's `this` (a Value)
    // The code's own calls: a frame's token (uint64), and where the
    // interpreter counts the runs of machine code, each run's token.
    bool native_calls = false;
    std::int32_t frame_native_token = 0;
    std::uint64_t* activation_serial = nullptr;
    std::int32_t frame_function_env = 0; // the function's own environment, when made (a pointer)
    std::int32_t frame_envs_base = 0; // the environments (Environment**)
    std::int32_t frame_envs_size = 0; // how many (uint32)
    // The code's own frame push (Code::call_entry) and pop: a function's
    // entry, realm, body, scope and private names; the frame's every
    // field a push writes; the frame stack's depth and the two stacks'
    // ends, from the interpreter the code is given; and the calls' depth
    // and limit, the budget and the two realms, each from `self`. False
    // leaves the push and the pop to the helpers.
    bool pushes = false;
    std::int32_t function_entry = 0; // void const*
    std::int32_t function_script = 0; // a byte: a script function
    std::int32_t function_realm = 0; // RealmRecord*
    std::int32_t function_compiled = 0; // CodeBlock const*
    std::int32_t function_scope = 0; // Environment*
    std::int32_t function_private = 0; // PrivateEnvironment*
    std::int32_t frame_above = 0;
    std::int32_t frame_below = 0;
    std::int32_t frame_field_key = 0;
    std::int32_t frame_variable = 0;
    std::int32_t frame_function = 0;
    std::int32_t frame_program = 0;
    std::int32_t frame_private = 0;
    std::int32_t frame_strict = 0; // a byte
    std::int32_t frame_new_target = 0;
    std::int32_t frame_result = 0;
    std::int32_t frame_resume_kind = 0; // a byte
    std::int32_t frame_resume_value = 0;
    std::int32_t frame_resume_pending = 0; // a byte
    std::int32_t frame_result_is_iter_result = 0; // a byte
    std::int32_t frame_registers_count = 0; // uint32
    std::int32_t frame_stack_base = 0;
    std::int32_t frame_stack_limit = 0;
    std::int32_t frame_stack_capacity = 0; // uint32
    std::int32_t frame_envs_limit = 0;
    std::int32_t frame_refs_begin = 0; // the two vectors, emptied: each one's end made its beginning
    std::int32_t frame_refs_end = 0;
    std::int32_t frame_builders_begin = 0;
    std::int32_t frame_builders_end = 0;
    std::int32_t frame_inlined = 0; // a byte
    std::int32_t frame_caller_realm = 0;
    std::int32_t frame_caller_script_realm = 0;
    std::int32_t stacks_depth = 0; // size_t
    std::int32_t stacks_value_end = 0; // Value const*
    std::int32_t stacks_env_end = 0; // Environment* const*
    void* self = nullptr;
    std::int32_t self_call_depth = 0; // int32
    std::int32_t self_call_depth_limit = 0; // int32
    std::int32_t self_budget = 0; // int32
    std::int32_t self_realm = 0; // RealmRecord*
    std::int32_t self_script_realm = 0; // RealmRecord*
    std::int32_t realm_global_this = 0; // Object*, null when the global object is its own `this`
    bool arguments = false; // the call's arguments, a span as this library lays it out:
    std::int32_t frame_incoming_data = 0; // Value const*
    std::int32_t frame_incoming_size = 0; // size_t
    std::int32_t cell_kind = 0; // the kind byte
    std::uint8_t kind_object = 0;
    std::uint8_t kind_string = 0;
    std::uint8_t kind_symbol = 0;
    std::int32_t string_atom = 0; // a string's being an atom (a bool): two atoms are equal only when they are one
    std::int32_t string_length = 0; // its length in code units (size_t)
    std::int32_t object_shape = 0;
    std::int32_t object_slots = 0; // Value*
    std::int32_t object_class = 0; // the class byte
    std::uint8_t class_array = 0;
    std::int32_t object_html_dda = 0; // the [[IsHTMLDDA]] byte: an object that is falsy and loosely equal to null
    std::int32_t shape_flags = 0; // the flags byte
    std::uint8_t shape_dictionary = 0;
    // A function of numbers alone (Function::number_unary, number_binary):
    // where a function keeps the two, and the two the code computes itself
    // (Math.sqrt's and Math.imul's) rather than call.
    bool kernels = false;
    std::uint8_t class_function = 0;
    std::int32_t function_number_unary = 0;
    std::int32_t function_number_binary = 0;
    std::int32_t function_quick = 0; // a built-in's common case (Function::quick), under `kernels` too
    std::int32_t function_quick_arguments = 0; // and how many arguments it takes (Function::quick_any: however many)
    double (*kernel_sqrt)(double) = nullptr;
    double (*kernel_imul)(double, double) = nullptr;
    double (*kernel_floor)(double) = nullptr;
    double (*kernel_abs)(double) = nullptr;
    double (*kernel_max)(double, double) = nullptr;
    double (*kernel_min)(double, double) = nullptr;
    double (*kernel_hypot)(double, double) = nullptr;
    // A Map's or a Set's table (CollectionTable): its index (uint32 slots,
    // each an entry's place plus one, 0 for none, all ones for one taken
    // out), the index's mask (uint64) and the entries (a key, a value and a
    // flag each); the common cases that look a key up in it; the classes.
    // False: every lookup is a call.
    bool collections = false;
    std::int32_t collection_index = 0;
    std::int32_t collection_mask = 0;
    std::int32_t collection_entries = 0;
    std::uint64_t collection_mixing = 0;
    std::uint8_t collection_mixing_shift = 0;
    void const* quick_map_get = nullptr;
    void const* quick_map_has = nullptr;
    void const* quick_set_has = nullptr;
    // An accessor's pair: where its getter is; and the common case of a
    // typed array's `length` getter, which the code reads itself.
    std::int32_t pair_getter = 0;
    void const* quick_typed_length = nullptr;
    std::uint8_t class_map = 0;
    std::uint8_t class_set = 0;
    bool rounds = false; // the processor rounds a double in one instruction (SSE4.1)
    bool arrays = false;
    std::int32_t array_data = 0; // the dense storage (Value*)
    std::int32_t array_size = 0; // its length (uint32)
    std::int32_t array_capacity = 0; // the room it has (uint32); 0 when not vouched for
    // What the code's own lookups read (a site's answer over a dictionary,
    // up a prototype chain, of an array's length; a global name's): a
    // dictionary's table and its entries (a vector as this library lays
    // it out, a key as the engine does), an array's length, where the
    // heap keeps its prototype epoch and the interpreter its current
    // realm, and the realm's global object, its scripts' environment and
    // their generation. False leaves those lookups to the helpers.
    bool lookups = false;
    std::int32_t shape_table = 0; // ShapeTable*
    std::int32_t table_entries_begin = 0; // ShapeEntry*
    std::int32_t table_entries_end = 0;
    std::int32_t entry_size = 0;
    std::int32_t entry_key_kind = 0; // a byte
    std::uint8_t key_kind_atom = 0;
    std::int32_t entry_key_cell = 0; // a pointer
    std::int32_t entry_slot = 0; // uint32
    std::int32_t entry_accessor = 0; // a bool
    std::int32_t array_length = 0; // uint32
    // A typed array: its element type (a byte), its buffer, its offset
    // into it and its fixed count of elements (0 when it has none), and a
    // buffer's bytes and how many there are now (null and 0 when the code
    // is not to touch them).
    bool typed = false;
    std::uint8_t class_typed_array = 0;
    std::int32_t typed_type = 0;
    std::int32_t typed_buffer = 0;
    std::int32_t typed_offset = 0;
    std::int32_t typed_fixed_length = 0;
    std::int32_t buffer_data = 0;
    std::int32_t buffer_length = 0;
    std::uint32_t const* prototype_epoch = nullptr;
    // The interpreter's cache for sites of many shapes (StubCache): where
    // its slots lie, and in a slot its key, its answer and its being a
    // write's (the slot's size is 48: the code multiplies by it). Null
    // leaves such sites to the helper.
    void const* stub_slots = nullptr;
    std::int32_t stub_key = 0;
    std::int32_t stub_entry = 0;
    std::int32_t stub_store = 0;
    void const* realm = nullptr; // RealmRecord* const*
    // The realm's String.prototype and the slot it keeps a data property
    // of that name (a JsString) in, with the prototype epoch that holds
    // for; null when it has none. Asked while code is written.
    void* (*string_member)(void* of, void const* name, std::uint32_t* slot, std::uint32_t* epoch) = nullptr;
    void* string_member_of = nullptr;
    void const* length_name = nullptr; // the atom "length"
    std::int32_t realm_global = 0; // Object*
    std::int32_t realm_global_lexical = 0; // Environment*
    std::int32_t realm_lexical_generation = 0; // uint32
    std::int32_t binding_import = 0; // a pointer: the module an import binding reads from
    bool scopes = false; // an environment's bindings, a vector as this library lays it out:
    std::int32_t env_outer = 0; // Environment*
    std::int32_t env_bindings_begin = 0; // Binding*
    std::int32_t env_bindings_end = 0; // Binding*
    std::int32_t binding_size = 0;
    std::int32_t binding_value = 0; // a Value
    std::int32_t binding_mutable = 0; // a bool
    std::int32_t binding_initialized = 0; // a bool
    bool switches = false; // a CodeBlock's machine code, a unique_ptr as this library lays it out:
    std::int32_t block_code = 0; // jit::Code*
    std::int32_t interpreter_ic_hits = 0; // from the interpreter the code is given (uint64)
    std::int32_t* budget = nullptr; // the interrupt budget, decremented at each back-edge
};

struct Code {
    // RunStatus run(interpreter, frame, &next): from the instruction at
    // frame.pc until the frame ends, suspends, throws past its handlers or
    // switches to a frame whose block has no machine code (`next`). A
    // switch to one that has some — a call the run loop makes inline, its
    // return — the code makes itself, so the frame it leaves in need not be
    // the one it was entered with: `next` names the frame it was running
    // when it leaves (the last frame a step switched to, which it took up),
    // or stays null when it never switched.
    using Entry = std::uint32_t (*)(void* interpreter, Frame* frame, Frame** next);

    // Where it lies in the interpreter's code space (which owns the memory),
    // its data after its instructions.
    std::byte const* start = nullptr;
    std::size_t size = 0;
    Entry entry = nullptr;
    std::uint32_t instructions = 0;
    std::uint32_t inline_instructions = 0; // the ones with a template
    // SASHFOLD_OPT_TRACE: how often optimized code left by each of its
    // guards, and which instruction each guard is of.
    std::vector<std::uint64_t> exit_counts;
    std::vector<std::string> exit_names;
    // The cells optimized code names by address (the shapes it compares an
    // object's with, the prototypes it reads from): the engine keeps them
    // alive for as long as the code may run.
    std::vector<Cell*> embedded;
    std::size_t code_bytes = 0; // the instructions' code, without the table
    // Each instruction's address, by pc: where other code that switches to
    // a frame of this block jumps.
    void const* const* table = nullptr;
    // The block's one copy of the step: a function of its own to Win64's
    // unwinder (its frame is the return address and one allocation).
    std::byte const* step_stub = nullptr;
    // Where other code calls this block with the processor's own call
    // instruction, a frame of it at pc 0 already the one running: room
    // made under the return address as the step stub makes it (so the
    // stack stays aligned, and on Win64 a callee's shadow space is not the
    // return address), then the first instruction. A Return of such a
    // frame gives the room back and returns. Null when the block has none.
    std::byte const* native_entry = nullptr;
    // Where other code calls this block's function with nothing pushed
    // yet: rax the function, ecx how many arguments, rdx where `this`
    // lies (the arguments after it), r11 where to go on when the call is
    // not made here — a limit reached, no frame above, a `this` to wrap —
    // with nothing changed and the return address taken off. Made, the
    // callee's frame is pushed as Interpreter::Impl::enter_plain_call
    // pushes it and the body run; its Return pops the frame and returns
    // with the result in rax. Null when the block has none.
    std::byte const* call_entry = nullptr;
};

// Where machine code is written: chunks of executable memory an interpreter
// owns, each block's code after the last one's and sealed once written —
// no mapping per block, and small blocks share pages. Let go of with every
// block's code, so it must outlive the code blocks (the interpreter declares
// it before them).
class CodeSpace {
public:
    // A writable place for `bytes` of code, 16-aligned; null when the OS
    // refuses memory.
    std::byte* reserve(std::size_t bytes);
    // The code just written at the last place reserved sealed executable,
    // and on Windows its frames described: its function table, two entries
    // (the block's code, its step stub), `entry` bytes in. False when the
    // OS refuses.
    bool seal(std::byte* place, std::size_t bytes, std::size_t entry);
    std::size_t chunks() const { return m_chunks.size(); }

private:
    static constexpr std::size_t chunk_bytes = 256 * 1024;
    std::vector<platform::ExecutableMemory> m_chunks;
    std::size_t m_used = 0; // of the last chunk
};

// A call the engine makes of a function's compiled code from C++ (a
// built-in calling the function it was handed): the function's own entry
// for calls (Function::call_entry), the function, how many arguments, and
// where `this` lies with the arguments after it. `invoke` is the code that
// makes it, written once per interpreter (null where there is none): the
// frame on top of the machine's stacks is the caller, as for a call from
// machine code. It answers `invoked` with the result's bits in `result`
// when the function returned to it; `invoke_declined`, with nothing done,
// when the entry does not take the call; else the RunStatus the callee's
// code left with (`next` as Code::Entry gives it), its frame still pushed.
struct Invocation {
    void const* entry = nullptr;
    void* function = nullptr;
    std::uint64_t argc = 0;
    Value const* this_and_arguments = nullptr;
    std::uint64_t result = 0;
};
inline constexpr std::uint32_t invoked = 0xFD;
inline constexpr std::uint32_t invoke_declined = 0xFC;
using Invoke = std::uint32_t (*)(void* interpreter, Frame* top, Frame** next, Invocation* invocation);
Invoke write_invoke(Layout const&, CodeSpace&);

// The block's machine code; null when this build has no backend, the OS
// refuses the memory or the assembler fails. `feedback` is the block's
// vector (null when it has no sites): the code reads its records as they
// change, by address.
std::unique_ptr<Code> compile(CodeBlock const&, FeedbackVector*, Layout const&, Helpers const&, CodeSpace&);
// T2, the optimizing compiler: code for a block that has baseline code and
// has run enough for its sites to have seen what they will see. It is the
// baseline's code with the common cases written against what the sites
// saw: values kept in processor registers between instructions, numbers
// as int32s and doubles rather than values, the type tests made once. A
// case it did not expect leaves it for the baseline's code at the same
// instruction (the frame is the same one, brought up to date on the way
// out). Null when the block is not one it takes, or as compile.
std::unique_ptr<Code> compile_optimized(CodeBlock const&, FeedbackVector*, Layout const&, Helpers const&, CodeSpace&, ArrayWalk const* walk = nullptr,
    ScopeFacts const* scope = nullptr);
// The optimizing compiler that works from a graph of the function
// (js/jit/Graph, GraphCode.cpp), as compile_optimized: null for a block it
// does not take.
std::unique_ptr<Code> compile_graph(CodeBlock const&, FeedbackVector*, Layout const&, Helpers const&, CodeSpace&, ArrayWalk const* walk = nullptr,
    ScopeFacts const* scope = nullptr);
// Which of the two writes a function's optimized code: the graph one,
// with the one-pass one for the functions it does not take, or the
// one-pass one alone. SASHFOLD_OPT=onepass in the environment chooses the
// second, read once; a test sets it.
enum class Optimizing : std::uint8_t { OnePass, Graph };
Optimizing optimizing();
void set_optimizing(Optimizing);
// Whether this build has the graph compiler (x86-64 for now), and how many
// blocks it has written code for in this process: what a test reads to
// know it was reached.
#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__linux__) || defined(_WIN32))
inline constexpr bool graph_available = true;
#else
inline constexpr bool graph_available = false;
#endif
std::uint64_t graph_blocks_written();
// How many calls of the code's own a function's baseline code takes
// before the engine is asked for optimized code: SASHFOLD_OPT_THRESHOLD
// (0: never), read once.
std::uint32_t optimize_threshold();
// Whether optimized code takes up a frame that is turning in a loop of the
// baseline's code (SASHFOLD_LOOP_ENTRY=0 says no: such a frame then stays
// where it is until its function returns).
bool loop_entries();
void set_optimize_threshold(std::uint32_t);
// The AArch64 code generator's (BaselineA64.cpp), which compile uses on
// that architecture; built and callable everywhere, so its output can be
// written and checked on any machine (it runs only on AArch64).
std::unique_ptr<Code> compile_a64(CodeBlock const&, FeedbackVector*, Layout const&, Helpers const&, CodeSpace&);

// When code blocks get machine code: never (T0 alone), at a block's first
// run (`eager`, the differential mode every suite runs in as well), or
// when it is hot (`tiered`): `threshold()` calls and loop back-edges
// counted together, a loop taken into the code at its next back-edge.
// The default is tiered; SASHFOLD_JIT=0 (or off) and =eager in the
// environment choose the others, read once (SASHFOLD_JIT_THRESHOLD for the
// count); a test sets them to run each way.
// The most instructions a block may have and be compiled: a larger one
// stays in T0 (SpiderMonkey's baseline caps a script's length the same
// way; a bundle's run-once module function is what it keeps out).
inline constexpr std::size_t max_instructions = 50000;

enum class Mode : std::uint8_t { Off, Eager, Tiered };
Mode mode();
void set_mode(Mode);
std::uint32_t threshold();
void set_threshold(std::uint32_t);

}
