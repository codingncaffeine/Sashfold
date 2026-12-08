#pragma once

// The WebAssembly text format (WAT) and the specification's script format
// (WAST), read into binary modules and a list of commands for the spec
// suite's runner (tests/wasm_spec.cpp). A test tool: browsers never accept
// the text format, so nothing in src/ links this.
//
// Text format: WebAssembly 3.0 (core spec, 2025), with the proposals the
// suite at tests/wasm-spec/REVISION carries under proposals/ that are
// listed in tests/wasm-spec/proposals.txt.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::wast {

// A module written in a script: as text (already encoded to binary here),
// as `binary "..."` strings, or as `quote "..."` strings whose text is
// parsed only when the command asks for it (assert_malformed / module quote).
struct ModuleSource {
    enum class Kind { Text, Binary, Quote };
    Kind kind = Kind::Text;
    std::vector<std::uint8_t> bytes; // Text and Binary: the binary module
    std::string quote;               // Quote: the concatenated text
    std::optional<std::string> name; // `$id` after `module`, if any
    bool is_definition = false;      // `(module definition ...)`
    int line = 0;                    // line of the command in the script
};

// One value an invoke passes or an assertion expects.
struct Value {
    enum class Kind {
        I32,
        I64,
        F32,
        F64,
        V128,
        RefNull,    // (ref.null <heaptype>); heap_type holds its text, e.g. "func", "extern", "any", "$t"
        RefFunc,    // (ref.func) expected: any non-null function reference
        RefExtern,  // (ref.extern N): host reference N; expected without N = any non-null extern
        RefHost,    // (ref.host N)
        RefAny,     // (ref.any) expected: any non-null reference of anyref hierarchy
        RefEq,      // (ref.eq) expected
        RefI31,     // (ref.i31) expected
        RefStruct,  // (ref.struct) expected
        RefArray,   // (ref.array) expected
        RefExn,     // (ref.exn) expected
        RefNullAny, // (ref.null) with no heap type, expected: any null
        Either,     // (either v1 v2 ...): alternatives
    };
    // For F32/F64 (and V128 float lanes): a NaN pattern instead of bits.
    enum class Nan { None, Canonical, Arithmetic };

    Kind kind = Kind::I32;
    std::uint64_t bits = 0;   // I32/F32 low 32 bits, I64/F64 all 64
    Nan nan = Nan::None;      // F32/F64 expectations
    // V128: the 16 bytes little-endian, the lane shape it was written in
    // ("i8", "i16", "i32", "i64", "f32", "f64") and a per-lane NaN pattern
    // (empty unless a float lane is a nan:canonical / nan:arithmetic).
    std::uint8_t v128[16] = {};
    std::string lane_shape;
    std::vector<Nan> lane_nans;
    bool has_payload = false; // RefExtern/RefHost: N was given
    std::uint32_t payload = 0;
    std::string heap_type;    // RefNull
    std::vector<Value> either;
};

// An action: (invoke $m? "name" args...) or (get $m? "name").
struct Action {
    enum class Kind { Invoke, Get };
    Kind kind = Kind::Invoke;
    std::optional<std::string> module; // `$id`, else the last module
    std::string field;                 // UTF-8 export name
    std::vector<Value> args;
};

struct Command {
    enum class Kind {
        Module,             // module: define (and instantiate unless is_definition)
        ModuleInstance,     // (module instance $i $m?): instantiate a definition
        Register,           // (register "name" $m?)
        Action,             // a bare action
        AssertReturn,       // action + expected (each may be an Either)
        AssertTrap,         // action or module + message
        AssertExhaustion,   // action + message
        AssertException,    // action
        AssertInvalid,      // module + message
        AssertMalformed,    // module + message
        AssertUnlinkable,   // module + message
        AssertUninstantiable, // module + message (trap during instantiation)
        AssertSuspension,   // action + message (stack switching)
        Thread,             // (thread $t (shared (module $m)*) cmds...) — kept, nested
        Wait,               // (wait $t)
        Unsupported,        // a form this parser knows but does not model; `text` says which
    };
    Kind kind = Kind::Module;
    int line = 0;
    ModuleSource module;               // Module, Assert{Invalid,Malformed,Unlinkable,Uninstantiable}, AssertTrap on a module
    bool action_is_module = false;     // AssertTrap: true = the module form
    Action action;
    std::vector<Value> expected;
    std::string text;                  // the message, or the register name, or the thread/instance name
    std::optional<std::string> name;   // Register: the module id; ModuleInstance: instance id; Thread/Wait: thread id
    std::optional<std::string> second; // ModuleInstance: the definition id
    std::vector<std::string> shared;   // Thread: shared module ids
    std::vector<Command> body;         // Thread: its commands
};

struct Script {
    std::vector<Command> commands;
};

struct Error {
    std::string message;
    int line = 0;
    int column = 0;
};

// Parses a .wast file. A text module inside is encoded to binary here; an
// error in a text module (not a quote one) fails the whole script, since
// the suite's own text modules are all well-formed.
std::optional<Script> parse_script(std::string_view source, Error* error = nullptr);

// Parses one module in the text format (a whole `(module ...)` or the
// abbreviated form of bare module fields) and encodes it. Used for
// `module quote` and assert_malformed's quote modules: nullopt = malformed.
std::optional<std::vector<std::uint8_t>> parse_module(std::string_view text, Error* error = nullptr);

} // namespace sashfold::wast
