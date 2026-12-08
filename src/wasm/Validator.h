#pragma once

// Validation of function bodies and constant expressions (§3.3, §3.4.10),
// done in one pass that also compiles them to the machine's code
// (wasm/Code.h), the way Liftoff and JavaScriptCore's in-place interpreter
// check a body as they translate it.

#include "wasm/Code.h"
#include "wasm/Module.h"
#include "wasm/Reader.h"

#include <span>

namespace sashfold::wasm {

// The JS API's implementation limits (WebAssembly JavaScript Interface,
// "Limits"), which every browser enforces alike.
inline constexpr std::uint32_t max_types = 1000000;
inline constexpr std::uint32_t max_functions = 1000000;
inline constexpr std::uint32_t max_imports = 100000;
inline constexpr std::uint32_t max_exports = 100000;
inline constexpr std::uint32_t max_globals = 1000000;
inline constexpr std::uint32_t max_data_segments = 100000;
inline constexpr std::uint32_t max_tables = 100000;
inline constexpr std::uint32_t max_memories = 100000;
inline constexpr std::uint32_t max_element_segments = 10000000;
inline constexpr std::uint32_t max_table_init_size = 10000000;
inline constexpr std::uint32_t max_function_size = 7654321;
inline constexpr std::uint32_t max_function_locals = 50000;
inline constexpr std::uint32_t max_function_params = 1000;
inline constexpr std::uint32_t max_function_results = 1000;
inline constexpr std::uint32_t max_struct_fields = 10000;
inline constexpr std::uint32_t max_rec_group_size = 1000000;
inline constexpr std::uint32_t max_subtyping_depth = 63;
inline constexpr std::uint32_t max_array_new_fixed = 10000;
inline constexpr std::uint32_t max_br_table_entries = 65520;

struct BodyInput {
    Module const& module;
    Features const& features;
    std::uint32_t function_index;
    std::span<std::uint8_t const> body; // the locals and the expression
    std::size_t body_offset;            // of `body` in the module
};

bool compile_body(BodyInput const&, Code& out, CompileError& error);

// A constant expression read from `reader` up to and including its `end`,
// of type `expected`; `globals_visible` = how many of the module's globals
// it may read (a global's initializer sees only those before it).
bool compile_const(Module const&, Features const&, Reader& reader, ValType expected, std::uint32_t globals_visible, ConstExpr& out, CompileError& error);

} // namespace sashfold::wasm
