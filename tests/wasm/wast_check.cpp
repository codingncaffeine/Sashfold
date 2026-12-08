// wast_check: parses spec-suite .wast scripts with tests/wasm/Wast.cpp and
// reports, per file, the commands by kind, the modules encoded and any
// parse error. A standalone test tool, not part of the browser.
//
//   wast_check [--emit DIR] FILE.wast...   parse; with --emit, write every
//                                          module as DIR/NNNNNN.wasm plus
//                                          DIR/manifest.tsv
//   wast_check --self-test                 compare encodings of small
//                                          modules with hand-derived bytes

#include "Wast.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace sashfold::wast;

namespace {

const char* kind_name(Command::Kind k)
{
    switch (k) {
    case Command::Kind::Module:
        return "module";
    case Command::Kind::ModuleInstance:
        return "module_instance";
    case Command::Kind::Register:
        return "register";
    case Command::Kind::Action:
        return "action";
    case Command::Kind::AssertReturn:
        return "assert_return";
    case Command::Kind::AssertTrap:
        return "assert_trap";
    case Command::Kind::AssertExhaustion:
        return "assert_exhaustion";
    case Command::Kind::AssertException:
        return "assert_exception";
    case Command::Kind::AssertInvalid:
        return "assert_invalid";
    case Command::Kind::AssertMalformed:
        return "assert_malformed";
    case Command::Kind::AssertUnlinkable:
        return "assert_unlinkable";
    case Command::Kind::AssertUninstantiable:
        return "assert_uninstantiable";
    case Command::Kind::AssertSuspension:
        return "assert_suspension";
    case Command::Kind::Thread:
        return "thread";
    case Command::Kind::Wait:
        return "wait";
    case Command::Kind::Unsupported:
        return "unsupported";
    }
    return "?";
}

struct Totals {
    int files = 0;
    int failed_files = 0;
    long text_modules = 0;
    long binary_modules = 0;
    long quote_modules = 0;
    long malformed_quotes = 0;
    long malformed_quotes_rejected = 0;
    long quote_parse_failures = 0; // quote modules expected to parse that did not
    long unsupported = 0;
    std::map<std::string, long> kinds;
};

struct Emitter {
    std::string dir;
    std::ofstream manifest;
    std::ofstream scripts;
    long next = 0;

    std::string emit(const std::vector<std::uint8_t>& bytes, const std::string& file, int line, const char* expectation, const char* source)
    {
        if (dir.empty())
            return {};
        char name[32];
        std::snprintf(name, sizeof name, "%06ld.wasm", next++);
        std::ofstream out(dir + "/" + name, std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        manifest << name << '\t' << file << '\t' << line << '\t' << expectation << '\t' << source << '\n';
        return name;
    }
};

// The commands as JSON lines for the Node execution oracle: one object per
// command, values with their bit patterns as decimal strings.
std::string json_str(const std::string& s)
{
    std::string out = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += static_cast<char>(c);
        } else if (c < 0x20 || c >= 0x7f) {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\u%04x", c);
            out += buf; // bytes as code units; names are compared the same way
        } else {
            out += static_cast<char>(c);
        }
    }
    return out + "\"";
}

const char* nan_name(Value::Nan n)
{
    return n == Value::Nan::Canonical ? "canonical" : n == Value::Nan::Arithmetic ? "arithmetic"
                                                                                  : "";
}

std::string json_value(const Value& v)
{
    switch (v.kind) {
    case Value::Kind::I32:
        return "{\"t\":\"i32\",\"v\":\"" + std::to_string(v.bits) + "\"}";
    case Value::Kind::I64:
        return "{\"t\":\"i64\",\"v\":\"" + std::to_string(v.bits) + "\"}";
    case Value::Kind::F32:
    case Value::Kind::F64: {
        std::string t = v.kind == Value::Kind::F32 ? "f32" : "f64";
        if (v.nan != Value::Nan::None)
            return "{\"t\":\"" + t + "\",\"nan\":\"" + nan_name(v.nan) + "\"}";
        return "{\"t\":\"" + t + "\",\"v\":\"" + std::to_string(v.bits) + "\"}";
    }
    case Value::Kind::V128:
        return "{\"t\":\"v128\"}";
    case Value::Kind::RefNull:
        return "{\"t\":\"ref.null\",\"h\":" + json_str(v.heap_type) + "}";
    case Value::Kind::RefNullAny:
        return "{\"t\":\"ref.null\"}";
    case Value::Kind::RefExtern:
    case Value::Kind::RefHost: {
        std::string t = v.kind == Value::Kind::RefExtern ? "ref.extern" : "ref.host";
        if (v.has_payload)
            return "{\"t\":\"" + t + "\",\"n\":" + std::to_string(v.payload) + "}";
        return "{\"t\":\"" + t + "\"}";
    }
    case Value::Kind::RefFunc:
        return "{\"t\":\"ref.func\"}";
    case Value::Kind::RefAny:
        return "{\"t\":\"ref.any\"}";
    case Value::Kind::RefEq:
        return "{\"t\":\"ref.eq\"}";
    case Value::Kind::RefI31:
        return "{\"t\":\"ref.i31\"}";
    case Value::Kind::RefStruct:
        return "{\"t\":\"ref.struct\"}";
    case Value::Kind::RefArray:
        return "{\"t\":\"ref.array\"}";
    case Value::Kind::RefExn:
        return "{\"t\":\"ref.exn\"}";
    case Value::Kind::Either: {
        std::string out = "{\"t\":\"either\",\"alts\":[";
        for (std::size_t i = 0; i < v.either.size(); ++i)
            out += (i ? "," : "") + json_value(v.either[i]);
        return out + "]}";
    }
    }
    return "{}";
}

std::string json_action(const Action& a)
{
    std::string out = "{\"kind\":\"";
    out += a.kind == Action::Kind::Invoke ? "invoke" : "get";
    out += "\",\"field\":" + json_str(a.field);
    if (a.module)
        out += ",\"module\":" + json_str(*a.module);
    out += ",\"args\":[";
    for (std::size_t i = 0; i < a.args.size(); ++i)
        out += (i ? "," : "") + json_value(a.args[i]);
    return out + "]}";
}

const char* expectation_for(Command::Kind k)
{
    switch (k) {
    case Command::Kind::AssertInvalid:
        return "invalid";
    case Command::Kind::AssertMalformed:
        return "malformed";
    case Command::Kind::AssertUnlinkable:
        return "unlinkable";
    case Command::Kind::AssertUninstantiable:
    case Command::Kind::AssertTrap:
        return "uninstantiable";
    default:
        return "valid";
    }
}

void check_commands(const std::vector<Command>& cmds, const std::string& file, Totals& tot, std::map<std::string, long>& kinds, Emitter& em, std::vector<std::string>& problems, std::ofstream* json)
{
    for (const Command& c : cmds) {
        std::string wasm; // the file the command's module went to
        ++kinds[kind_name(c.kind)];
        if (c.kind == Command::Kind::Unsupported) {
            ++tot.unsupported;
            problems.push_back(file + ":" + std::to_string(c.line) + ": unsupported: " + c.text);
        }
        if (c.kind == Command::Kind::Thread)
            check_commands(c.body, file, tot, kinds, em, problems, nullptr);
        bool has_module = c.kind == Command::Kind::Module || c.kind == Command::Kind::AssertInvalid || c.kind == Command::Kind::AssertMalformed || c.kind == Command::Kind::AssertUnlinkable || c.kind == Command::Kind::AssertUninstantiable || (c.kind == Command::Kind::AssertTrap && c.action_is_module);
        if (has_module) {
            const ModuleSource& m = c.module;
            const char* expect = expectation_for(c.kind);
            switch (m.kind) {
            case ModuleSource::Kind::Text:
                ++tot.text_modules;
                wasm = em.emit(m.bytes, file, m.line, c.kind == Command::Kind::AssertMalformed ? "malformed-text" : expect, "text");
                break;
            case ModuleSource::Kind::Binary:
                ++tot.binary_modules;
                wasm = em.emit(m.bytes, file, m.line, c.kind == Command::Kind::AssertMalformed ? "malformed-binary" : expect, "binary");
                break;
            case ModuleSource::Kind::Quote: {
                ++tot.quote_modules;
                Error err;
                auto bytes = parse_module(m.quote, &err);
                if (c.kind == Command::Kind::AssertMalformed) {
                    ++tot.malformed_quotes;
                    if (!bytes) {
                        ++tot.malformed_quotes_rejected;
                    } else {
                        problems.push_back(file + ":" + std::to_string(m.line) + ": malformed quote module parsed: " + m.quote);
                    }
                } else if (!bytes) {
                    ++tot.quote_parse_failures;
                    problems.push_back(file + ":" + std::to_string(m.line) + ": quote module failed to parse at " + std::to_string(err.line) + ":" + std::to_string(err.column) + ": " + err.message);
                } else {
                    wasm = em.emit(*bytes, file, m.line, expect, "quote");
                }
                break;
            }
            }
        }
        if (json) {
            std::string o = "{\"cmd\":\"" + std::string(kind_name(c.kind)) + "\",\"line\":" + std::to_string(c.line);
            if (!wasm.empty())
                o += ",\"wasm\":" + json_str(wasm);
            if (has_module && c.module.name)
                o += ",\"name\":" + json_str(*c.module.name);
            if (has_module && c.module.is_definition)
                o += ",\"definition\":true";
            if (c.kind == Command::Kind::Register) {
                o += ",\"as\":" + json_str(c.text);
                if (c.name)
                    o += ",\"name\":" + json_str(*c.name);
            }
            if (c.kind == Command::Kind::ModuleInstance) {
                if (c.name)
                    o += ",\"name\":" + json_str(*c.name);
                if (c.second)
                    o += ",\"of\":" + json_str(*c.second);
            }
            bool has_action = c.kind == Command::Kind::Action || c.kind == Command::Kind::AssertReturn || c.kind == Command::Kind::AssertExhaustion || c.kind == Command::Kind::AssertException || c.kind == Command::Kind::AssertSuspension || (c.kind == Command::Kind::AssertTrap && !c.action_is_module);
            if (has_action)
                o += ",\"action\":" + json_action(c.action);
            if (c.kind == Command::Kind::AssertReturn) {
                o += ",\"expected\":[";
                for (std::size_t i = 0; i < c.expected.size(); ++i)
                    o += (i ? "," : "") + json_value(c.expected[i]);
                o += "]";
            }
            *json << o << "}\n";
        }
    }
}

bool read_file(const std::string& path, std::string& out)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    return true;
}

// ---- self-test: encodings checked against bytes derived by hand from the
// binary format (binary/modules.rst, binary/instructions.rst,
// binary/types.rst).

struct Case {
    const char* name;
    const char* text;
    std::vector<std::uint8_t> bytes; // everything after the 8-byte preamble
};

std::vector<Case> self_test_cases()
{
    return {
        // A SIMD constant: v128.const i32x4 1 2 3 4 is FD 0C then 16 bytes.
        { "simd const",
            "(module (func (result v128) (v128.const i32x4 1 2 3 0x80000000)))",
            {
                0x01,
                0x05,
                0x01,
                0x60,
                0x00,
                0x01,
                0x7B, // type: [] -> [v128]
                0x03,
                0x02,
                0x01,
                0x00, // function: type 0
                0x0A,
                0x16,
                0x01,
                0x14,
                0x00, // code: one body of 20 bytes, no locals
                0xFD,
                0x0C,
                1,
                0,
                0,
                0,
                2,
                0,
                0,
                0,
                3,
                0,
                0,
                0,
                0,
                0,
                0,
                0x80,
                0x0B,
            } },
        // A GC rec group: two struct types referring to each other, the
        // second a subtype of an open type.
        { "gc rec group",
            "(module (rec (type $a (sub (struct (field (ref null $b))))) (type $b (sub final $a (struct (field (ref null $b)) (field (mut i8)))))))",
            {
                0x01,
                0x14,
                0x01, // type section, 1 group
                0x4E,
                0x02, // rec of 2
                0x50,
                0x00,
                0x5F,
                0x01,
                0x63,
                0x01,
                0x00, // sub (no supers) struct [(ref null 1) const]
                0x4F,
                0x01,
                0x00,
                0x5F,
                0x02,
                0x63,
                0x01,
                0x00,
                0x78,
                0x01, // sub final 0 struct [.., (mut i8)]
            } },
        // try_table with catch and catch_all_ref; labels outside the block.
        { "try_table",
            "(module (tag $e (param i32)) (func (result i32) (block $h (result i32) (try_table (result i32) (catch $e $h) (catch_all_ref 1) (i32.const 7)))))",
            {
                0x01,
                0x09,
                0x02,
                0x60,
                0x01,
                0x7F,
                0x00,
                0x60,
                0x00,
                0x01,
                0x7F, // types: [i32]->[], []->[i32]
                0x03,
                0x02,
                0x01,
                0x01, // function: type 1
                0x0D,
                0x03,
                0x01,
                0x00,
                0x00, // tag section: tag type 0
                0x0A,
                0x12,
                0x01,
                0x10,
                0x00, // code
                0x02,
                0x7F, // block (result i32)
                0x1F,
                0x7F,
                0x02,
                0x00,
                0x00,
                0x00,
                0x03,
                0x01, // try_table (result i32) catch 0 0, catch_all_ref 1
                0x41,
                0x07,
                0x0B,
                0x0B,
                0x0B,
            } },
        // memory64 with an active data segment at an i64 offset.
        { "memory64 data",
            "(module (memory i64 1 2) (data (i64.const 0x10000) \"ab\"))",
            {
                0x05,
                0x04,
                0x01,
                0x05,
                0x01,
                0x02, // memory: flags 5 (max, i64), 1, 2
                0x0B,
                0x0A,
                0x01,
                0x00,
                0x42,
                0x80,
                0x80,
                0x04,
                0x0B,
                0x02,
                'a',
                'b', // data: mem 0, i64.const 65536
            } },
        // br_table with named labels.
        { "br_table",
            "(module (func (param i32) (block $a (block $b (br_table $b $a 0 (local.get 0))))))",
            {
                0x01,
                0x05,
                0x01,
                0x60,
                0x01,
                0x7F,
                0x00,
                0x03,
                0x02,
                0x01,
                0x00,
                0x0A,
                0x11,
                0x01,
                0x0F,
                0x00,
                0x02,
                0x40,
                0x02,
                0x40,
                0x20,
                0x00,
                0x0E,
                0x02,
                0x00,
                0x01,
                0x00,
                0x0B,
                0x0B,
                0x0B,
            } },
        // An inline import: its implicit type is appended after the explicit one.
        { "inline import implicit type",
            "(module (type (func)) (func (import \"m\" \"f\") (param i64) (result f32)) (func (type 0)))",
            {
                0x01,
                0x09,
                0x02,
                0x60,
                0x00,
                0x00,
                0x60,
                0x01,
                0x7E,
                0x01,
                0x7D, // types: []->[], [i64]->[f32]
                0x02,
                0x07,
                0x01,
                0x01,
                'm',
                0x01,
                'f',
                0x00,
                0x01, // import func type 1
                0x03,
                0x02,
                0x01,
                0x00,
                0x0A,
                0x04,
                0x01,
                0x02,
                0x00,
                0x0B,
            } },
        // A folded if/else with a multi-value block type (an implicit type).
        { "folded if/else",
            "(module (func (param i32) (result i32 i32) (if (param) (result i32 i32) (local.get 0) (then (i32.const 1) (i32.const 2)) (else (i32.const 3) (i32.const 4)))))",
            {
                0x01,
                0x0C,
                0x02,
                0x60,
                0x01,
                0x7F,
                0x02,
                0x7F,
                0x7F,
                0x60,
                0x00,
                0x02,
                0x7F,
                0x7F, // types
                0x03,
                0x02,
                0x01,
                0x00,
                0x0A,
                0x12,
                0x01,
                0x10,
                0x00,
                0x20,
                0x00,
                0x04,
                0x01,
                0x41,
                0x01,
                0x41,
                0x02,
                0x05,
                0x41,
                0x03,
                0x41,
                0x04,
                0x0B,
                0x0B,
            } },
        // An exported tag with an imported one before it.
        { "tag",
            "(module (tag $t (import \"m\" \"t\") (param f64)) (tag (export \"u\")) (func (throw $t (f64.const 0))))",
            {
                0x01,
                0x08,
                0x02,
                0x60,
                0x01,
                0x7C,
                0x00,
                0x60,
                0x00,
                0x00, // [f64]->[], []->[]
                0x02,
                0x08,
                0x01,
                0x01,
                'm',
                0x01,
                't',
                0x04,
                0x00,
                0x00, // import tag type 0
                0x03,
                0x02,
                0x01,
                0x01, // function type 1
                0x0D,
                0x03,
                0x01,
                0x00,
                0x01, // tag type 1
                0x07,
                0x05,
                0x01,
                0x01,
                'u',
                0x04,
                0x01, // export "u" tag 1
                0x0A,
                0x0F,
                0x01,
                0x0D,
                0x00,
                0x44,
                0,
                0,
                0,
                0,
                0,
                0,
                0,
                0,
                0x08,
                0x00,
                0x0B,
            } },
        // memory.init makes the data count section appear; a passive segment.
        { "data count",
            "(module (memory 1) (data $d \"x\") (func (memory.init $d (i32.const 0) (i32.const 0) (i32.const 1)) (data.drop 0)))",
            {
                0x01,
                0x04,
                0x01,
                0x60,
                0x00,
                0x00,
                0x03,
                0x02,
                0x01,
                0x00,
                0x05,
                0x03,
                0x01,
                0x00,
                0x01,
                0x0C,
                0x01,
                0x01, // data count 1
                0x0A,
                0x11,
                0x01,
                0x0F,
                0x00,
                0x41,
                0x00,
                0x41,
                0x00,
                0x41,
                0x01,
                0xFC,
                0x08,
                0x00,
                0x00,
                0xFC,
                0x09,
                0x00,
                0x0B,
                0x0B,
                0x04,
                0x01,
                0x01,
                0x01,
                'x',
            } },
        // Table with inline elements and a multi-memory load with memarg.
        { "table elem + memarg",
            "(module (memory 1) (memory $m 1) (table funcref (elem $f $f)) (func $f (drop (i64.load $m offset=8 align=4 (i32.const 0)))))",
            {
                0x01,
                0x04,
                0x01,
                0x60,
                0x00,
                0x00,
                0x03,
                0x02,
                0x01,
                0x00,
                0x04,
                0x05,
                0x01,
                0x70,
                0x01,
                0x02,
                0x02, // table funcref 2 2
                0x05,
                0x05,
                0x02,
                0x00,
                0x01,
                0x00,
                0x01,
                0x09,
                0x0C,
                0x01,
                0x04,
                0x41,
                0x00,
                0x0B,
                0x02,
                0xD2,
                0x00,
                0x0B,
                0xD2,
                0x00,
                0x0B, // elem 4: funcref exprs
                0x0A,
                0x0B,
                0x01,
                0x09,
                0x00,
                0x41,
                0x00,
                0x29,
                0x42,
                0x01,
                0x08,
                0x1A,
                0x0B,
            } },
        // GC instructions: struct.get with a field name, ref.cast nullable,
        // br_on_cast flags, and a numeric i32 written unsigned.
        { "gc instructions",
            "(module (type $s (struct (field $x i32))) (func (param anyref) (result i32) (block $l (result anyref) (br_on_cast $l anyref (ref $s) (local.get 0)) (ref.cast (ref null $s)) (struct.get $s $x) (i32.const 0xffffffff) (drop) (return)) (drop) (i32.const -1)))",
            {
                0x01,
                0x0A,
                0x02,
                0x5F,
                0x01,
                0x7F,
                0x00,
                0x60,
                0x01,
                0x6E,
                0x01,
                0x7F,
                0x03,
                0x02,
                0x01,
                0x01,
                0x0A,
                0x1D,
                0x01,
                0x1B,
                0x00,
                0x02,
                0x6E,
                0x20,
                0x00,
                0xFB,
                0x18,
                0x01,
                0x00,
                0x6E,
                0x00, // br_on_cast flags=1 l=0 any -> 0
                0xFB,
                0x17,
                0x00,
                0xFB,
                0x02,
                0x00,
                0x00,
                0x41,
                0x7F,
                0x1A,
                0x0F,
                0x0B,
                0x1A,
                0x41,
                0x7F,
                0x0B,
            } },
    };
}

// Script forms the suite does not use, and value encodings.
int script_self_test()
{
    const char* text = R"WAST((module definition $M (func (export "f") (result i32) (i32.const 1)))
(module instance $I $M)
(module instance $M)
(register "r" $I)
(thread $T (shared (module $M)) (assert_return (invoke $I "f") (i32.const 1)) (wait $U))
(wait $T)
(assert_return (invoke "g" (i64.const -1) (f32.const -0x1p-149) (ref.extern 7) (ref.null $t))
  (either (v128.const f32x4 nan:canonical 1 -0 nan:arithmetic) (ref.null)) (f64.const nan:arithmetic) (ref.extern) (ref.i31))
(assert_suspension (invoke "s") "unhandled")
(assert_trap (module binary "\00asm" "\01\00\00\00") "x")
(script $S (module))
(module quote "(func)" "(memory 1)")
)WAST";
    int failures = 0;
    auto check = [&](bool ok, const char* what) {
        if (!ok) {
            std::printf("FAIL script: %s\n", what);
            ++failures;
        }
    };
    Error err;
    auto s = parse_script(text, &err);
    if (!s) {
        std::printf("FAIL script: parse error %d:%d %s\n", err.line, err.column, err.message.c_str());
        return 1;
    }
    auto& c = s->commands;
    check(c.size() == 11, "command count");
    if (c.size() != 11)
        return failures;
    check(c[0].kind == Command::Kind::Module && c[0].module.is_definition && c[0].module.name == "M", "module definition");
    check(c[1].kind == Command::Kind::ModuleInstance && c[1].name == "I" && c[1].second == "M", "module instance with two names");
    check(c[2].kind == Command::Kind::ModuleInstance && !c[2].name && c[2].second == "M", "module instance with one name");
    check(c[3].kind == Command::Kind::Register && c[3].text == "r" && c[3].name == "I", "register");
    check(c[4].kind == Command::Kind::Thread && c[4].name == "T" && c[4].shared == std::vector<std::string>{ "M" } && c[4].body.size() == 2 && c[4].body[1].kind == Command::Kind::Wait,
        "thread");
    check(c[5].kind == Command::Kind::Wait && c[5].name == "T", "wait");
    const Command& r = c[6];
    check(r.kind == Command::Kind::AssertReturn && r.action.args.size() == 4 && r.expected.size() == 4, "assert_return shape");
    if (r.action.args.size() == 4 && r.expected.size() == 4) {
        check(r.action.args[0].bits == 0xffffffffffffffffull, "i64 -1");
        check(r.action.args[1].bits == 0x80000001u, "f32 -0x1p-149");
        check(r.action.args[2].kind == Value::Kind::RefExtern && r.action.args[2].has_payload && r.action.args[2].payload == 7, "ref.extern 7");
        check(r.action.args[3].kind == Value::Kind::RefNull && r.action.args[3].heap_type == "$t", "ref.null $t");
        const Value& e = r.expected[0];
        check(e.kind == Value::Kind::Either && e.either.size() == 2, "either");
        if (e.either.size() == 2) {
            const Value& v = e.either[0];
            check(v.kind == Value::Kind::V128 && v.lane_shape == "f32" && v.lane_nans.size() == 4 && v.lane_nans[0] == Value::Nan::Canonical && v.lane_nans[1] == Value::Nan::None && v.lane_nans[3] == Value::Nan::Arithmetic && v.v128[4] == 0x00 && v.v128[7] == 0x3f && v.v128[11] == 0x80,
                "v128 lanes");
            check(e.either[1].kind == Value::Kind::RefNullAny, "ref.null without a heap type");
        }
        check(r.expected[1].kind == Value::Kind::F64 && r.expected[1].nan == Value::Nan::Arithmetic, "nan:arithmetic");
        check(r.expected[2].kind == Value::Kind::RefExtern && !r.expected[2].has_payload, "ref.extern without payload");
        check(r.expected[3].kind == Value::Kind::RefI31, "ref.i31");
    }
    check(c[7].kind == Command::Kind::AssertSuspension && c[7].text == "unhandled", "assert_suspension");
    check(c[8].kind == Command::Kind::AssertTrap && c[8].action_is_module && c[8].module.kind == ModuleSource::Kind::Binary && c[8].module.bytes.size() == 8,
        "assert_trap module");
    check(c[9].kind == Command::Kind::Unsupported && c[9].text == "script", "script meta command");
    check(c[10].kind == Command::Kind::Module && c[10].module.kind == ModuleSource::Kind::Quote && c[10].module.quote == "(func)(memory 1)" && parse_module(c[10].module.quote).has_value(),
        "module quote");
    if (!failures)
        std::printf("ok   script forms\n");
    return failures;
}

int self_test()
{
    int failures = 0;
    for (const Case& c : self_test_cases()) {
        Error err;
        auto bytes = parse_module(c.text, &err);
        std::vector<std::uint8_t> want = { 0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00 };
        want.insert(want.end(), c.bytes.begin(), c.bytes.end());
        if (!bytes) {
            std::printf("FAIL %s: parse error %d:%d %s\n", c.name, err.line, err.column, err.message.c_str());
            ++failures;
            continue;
        }
        if (*bytes != want) {
            std::printf("FAIL %s\n  got: ", c.name);
            for (auto b : *bytes)
                std::printf("%02x ", b);
            std::printf("\n want: ");
            for (auto b : want)
                std::printf("%02x ", b);
            std::printf("\n");
            ++failures;
            continue;
        }
        std::printf("ok   %s\n", c.name);
    }
    // Lexical and literal edge cases that must be rejected.
    const char* malformed[] = {
        "(func (drop (i32.const0)))",
        "(func (i32.const 0x1_0000_0000) drop)",
        "(func (i32.const 1__0) drop)",
        "(func (f32.const 0x1p128) drop)",
        "(func (f32.const nan:0x80_0000) drop)",
        "(data \"\\q\")",
        "(func $f) (func $f)",
        "(func) (import \"a\" \"b\" (func))",
        "(func (i32.load align=3 (i32.const 0)) drop)",
        "(func (block $a end $b))",
    };
    for (const char* m : malformed) {
        if (parse_module(m)) {
            std::printf("FAIL malformed text accepted: %s\n", m);
            ++failures;
        }
    }
    failures += script_self_test();
    std::printf("%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}

} // namespace

int main(int argc, char** argv)
{
    Emitter em;
    std::vector<std::string> files;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--self-test") == 0)
            return self_test();
        if (std::strcmp(argv[i], "--emit") == 0 && i + 1 < argc) {
            em.dir = argv[++i];
            continue;
        }
        files.push_back(argv[i]);
    }
    if (files.empty()) {
        std::fprintf(stderr, "usage: wast_check [--emit DIR] FILE.wast... | --self-test\n");
        return 2;
    }
    if (!em.dir.empty()) {
        em.manifest.open(em.dir + "/manifest.tsv");
        em.scripts.open(em.dir + "/scripts.tsv");
        if (!em.manifest) {
            std::fprintf(stderr, "cannot write %s/manifest.tsv\n", em.dir.c_str());
            return 2;
        }
    }
    Totals tot;
    std::vector<std::string> all_problems;
    for (const std::string& f : files) {
        ++tot.files;
        std::string src;
        if (!read_file(f, src)) {
            std::printf("%s: cannot read\n", f.c_str());
            ++tot.failed_files;
            continue;
        }
        Error err;
        auto script = parse_script(src, &err);
        if (!script) {
            std::printf("%s: ERROR %d:%d: %s\n", f.c_str(), err.line, err.column, err.message.c_str());
            ++tot.failed_files;
            continue;
        }
        std::map<std::string, long> kinds;
        std::vector<std::string> problems;
        std::ofstream json;
        if (!em.dir.empty()) {
            char name[32];
            std::snprintf(name, sizeof name, "script%04d.jsonl", tot.files);
            json.open(em.dir + "/" + name);
            em.scripts << name << '\t' << f << '\n';
        }
        check_commands(script->commands, f, tot, kinds, em, problems, em.dir.empty() ? nullptr : &json);
        std::printf("%s:", f.c_str());
        for (auto& [k, n] : kinds) {
            std::printf(" %s=%ld", k.c_str(), n);
            tot.kinds[k] += n;
        }
        std::printf("\n");
        for (auto& p : problems) {
            std::printf("  %s\n", p.c_str());
            all_problems.push_back(p);
        }
    }
    std::printf("\nfiles: %d, failed to parse: %d\n", tot.files, tot.failed_files);
    std::printf("modules: text %ld, binary %ld, quote %ld\n", tot.text_modules, tot.binary_modules, tot.quote_modules);
    std::printf("malformed quotes rejected: %ld/%ld; quote modules that failed to parse: %ld; unsupported commands: %ld\n",
        tot.malformed_quotes_rejected, tot.malformed_quotes, tot.quote_parse_failures, tot.unsupported);
    std::printf("commands:");
    for (auto& [k, n] : tot.kinds)
        std::printf(" %s=%ld", k.c_str(), n);
    std::printf("\n");
    bool ok = tot.failed_files == 0 && tot.malformed_quotes_rejected == tot.malformed_quotes && tot.quote_parse_failures == 0;
    return ok ? 0 : 1;
}
