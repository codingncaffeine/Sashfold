#pragma once

// A WebAssembly module as the binary format gives it (§5), decoded and
// validated (§3) into what instantiation and the machine need: every type
// canonical, every function body compiled to the machine's code.
//
//   auto module = wasm::compile(bytes, features, &error);
//
// A Module is immutable once made and shared (by shared_ptr) by every
// instance of it, on any thread.

#include "wasm/Types.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::wasm {

struct Code; // a compiled body: wasm/Code.h

// What a constant expression (§3.3.10) is compiled to: a body of its own,
// run by the machine at instantiation.
struct ConstExpr {
    std::shared_ptr<Code> code;
    ValType type;
    // The common forms, recognized so instantiation runs nothing for them.
    enum class Simple : std::uint8_t { None, I32, I64, F32, F64, V128, RefNull, RefFunc, GlobalGet };
    Simple simple = Simple::None;
    std::uint64_t bits[2] = { 0, 0 }; // the constant, the function index or the global index
};

struct Import {
    std::string module;
    std::string name;
    ExternKind kind = ExternKind::Func;
    std::uint32_t type_id = 0; // Func and Tag: the canonical function type
    TableType table;
    MemoryType memory;
    GlobalType global;
};

struct Export {
    std::string name;
    ExternKind kind = ExternKind::Func;
    std::uint32_t index = 0;
};

struct Function {
    std::uint32_t type_id = 0; // canonical
    bool imported = false;
    // A defined function's body: its bytes in the module (for names and
    // errors), its locals beyond the parameters, and the compiled code.
    std::uint32_t body_offset = 0;
    std::uint32_t body_size = 0;
    std::shared_ptr<Code> code;
};

struct Global {
    GlobalType type;
    bool imported = false;
    ConstExpr init;
};

struct Table {
    TableType type;
    bool imported = false;
    std::optional<ConstExpr> init; // a table of non-nullable references has one (§2.5.4)
};

struct Tag {
    std::uint32_t type_id = 0; // canonical function type; results empty
    bool imported = false;
};

enum class SegmentMode : std::uint8_t { Passive, Active, Declarative };

struct ElementSegment {
    SegmentMode mode = SegmentMode::Passive;
    ValType type = ValType::ref(AbsHeap::Func, true);
    std::uint32_t table = 0;
    ConstExpr offset;
    std::vector<ConstExpr> items;
};

struct DataSegment {
    SegmentMode mode = SegmentMode::Passive;
    std::uint32_t memory = 0;
    ConstExpr offset;
    std::uint32_t data_offset = 0; // into Module::bytes
    std::uint32_t data_size = 0;
};

struct CustomSection {
    std::string name;
    std::uint32_t offset = 0; // the payload, in Module::bytes
    std::uint32_t size = 0;
};

struct Module {
    std::vector<std::uint8_t> bytes; // the binary, kept for data segments and custom sections
    // The JS API's compile options (JS string builtins), set as the module
    // is made, before anything shares it: imports from "wasm:js-string" are
    // the builtins, and globals imported from `imported_string_constants`
    // are strings named by their import names.
    bool js_string_builtins = false;
    std::optional<std::string> imported_string_constants;
    std::vector<std::uint32_t> types; // module type index -> canonical id
    std::vector<Import> imports;
    std::vector<Function> functions; // imports first
    std::vector<Table> tables;
    std::vector<MemoryType> memories;
    std::vector<bool> memory_imported;
    std::vector<Global> globals;
    std::vector<Tag> tags;
    std::vector<Export> exports;
    std::optional<std::uint32_t> start;
    std::vector<ElementSegment> elements;
    std::vector<DataSegment> data;
    std::optional<std::uint32_t> data_count;
    std::vector<CustomSection> customs;
    // Functions a ref.func may name outside a function body (§3.4.10 C.refs).
    std::vector<bool> declared_refs;
    std::uint32_t imported_functions = 0;
    std::uint32_t imported_tables = 0;
    std::uint32_t imported_memories = 0;
    std::uint32_t imported_globals = 0;
    std::uint32_t imported_tags = 0;
    // The name section's function names, when there is one and it decodes.
    std::vector<std::pair<std::uint32_t, std::string>> function_names;
};

// The proposals beyond 3.0 a caller may turn on; 3.0 itself is always on.
struct Features {
    bool threads = true;
    bool wide_arithmetic = true;
    bool custom_page_sizes = true;
};

struct CompileError {
    enum class Kind { Malformed, Invalid };
    Kind kind = Kind::Invalid;
    std::string message;
    std::size_t offset = 0;
};

// Decodes (§5) and validates (§3) a binary, compiling every body.
std::shared_ptr<Module const> compile(std::span<std::uint8_t const> bytes, Features const& = {}, CompileError* = nullptr);

} // namespace sashfold::wasm
