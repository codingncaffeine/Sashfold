// The WebAssembly specification's test suite (github.com/WebAssembly/testsuite,
// fetched by tools/wasm-testsuite-fetch.sh into wasm-testsuite/), run on
// Sashfold's own engine: every command of every script in the list, each
// assertion scored as "file:line". The baseline names every assertion that
// passes and only grows, as test262's does.
//
//   wasm_spec <suite> <files.txt> <passing.txt> [--update] [--only <substr>]
//             [--print N] [--stress] [--jobs N] [--deadline S] [--strict]
// --deadline: seconds before a script is interrupted (60); --strict: every
// assertion must pass, not just the baseline's (our own suites).
//
// Exit 0 when nothing in the baseline regressed, 1 when something did.

#include "wasm/Instantiate.h"
#include "wasm/Machine.h"
#include "wasm/Module.h"
#include "wasm/Wast.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <condition_variable>
#include <chrono>
#include <unordered_map>
#include <vector>

using namespace sashfold;
using wasm::ExternKind;
using wasm::ExternValue;
using wasm::Ref;

namespace {

struct Outcome {
    std::string id;
    bool pass = false;
    std::string why;
};

// One script's world: a heap, a machine, the spectest module, the
// registered modules, and the host values tests pass as externrefs.
class World final : public js::RootProvider {
public:
    explicit World(bool stress)
        : machine(heap)
    {
        heap.add_root_provider(this);
        heap.set_stress(stress);
        make_spectest();
    }
    ~World() override { heap.remove_root_provider(this); }
    World(World const&) = delete;
    World& operator=(World const&) = delete;

    void trace_roots(js::Tracer& t) override
    {
        for (auto const& [name, exports] : registry) {
            for (auto const& [field, v] : exports)
                t.visit(v.object);
        }
        for (auto const& [name, inst] : named)
            t.visit(inst);
        t.visit(last);
        for (auto const& [n, box] : externs)
            t.visit(box);
        for (auto const& [n, box] : hosts)
            t.visit(box);
    }

    js::Heap heap;
    wasm::Machine machine;
    std::map<std::string, std::map<std::string, ExternValue>> registry;
    std::map<std::string, wasm::Instance*> named;
    std::map<std::string, std::shared_ptr<wasm::Module const>> definitions;
    std::shared_ptr<wasm::Module const> last_definition;
    wasm::Instance* last = nullptr;
    std::map<std::uint32_t, wasm::ExternInstance*> externs;
    std::map<std::uint32_t, wasm::ExternInstance*> hosts;

    Ref host_ref(std::map<std::uint32_t, wasm::ExternInstance*>& boxes, std::uint32_t n)
    {
        auto it = boxes.find(n);
        if (it == boxes.end())
            it = boxes.emplace(n, heap.allocate<wasm::ExternInstance>(js::Value::number(static_cast<double>(n)))).first;
        return wasm::ref_of(it->second);
    }

private:
    static bool print(wasm::Machine&, wasm::FunctionInstance&, std::uint64_t*) { return true; }

    void make_spectest()
    {
        using wasm::ValType;
        auto& s = registry["spectest"];
        auto func = [&](char const* name, std::vector<ValType> params) {
            std::uint32_t const type = wasm::function_type(std::move(params), {});
            s[name] = { ExternKind::Func, wasm::make_host_function(heap, type, print, nullptr) };
        };
        func("print", {});
        func("print_i32", { ValType::i32() });
        func("print_i64", { ValType::i64() });
        func("print_f32", { ValType::f32() });
        func("print_f64", { ValType::f64() });
        func("print_i32_f32", { ValType::i32(), ValType::f32() });
        func("print_f64_f64", { ValType::f64(), ValType::f64() });
        auto global = [&](char const* name, ValType type, std::uint64_t bits) {
            auto* g = heap.allocate<wasm::GlobalInstance>(wasm::GlobalType { type, false });
            g->value()[0] = bits;
            s[name] = { ExternKind::Global, g };
        };
        global("global_i32", ValType::i32(), 666);
        global("global_i64", ValType::i64(), 666);
        global("global_f32", ValType::f32(), std::bit_cast<std::uint32_t>(666.6f));
        global("global_f64", ValType::f64(), std::bit_cast<std::uint64_t>(666.6));
        wasm::TableType table;
        table.element = ValType::ref(wasm::AbsHeap::Func, true);
        table.limits.min = 10;
        table.limits.max = 20;
        s["table"] = { ExternKind::Table, heap.allocate<wasm::TableInstance>(table, 0) };
        wasm::TableType table64 = table;
        table64.limits.is64 = true;
        s["table64"] = { ExternKind::Table, heap.allocate<wasm::TableInstance>(table64, 0) };
        wasm::MemoryType memory;
        memory.limits.min = 1;
        memory.limits.max = 2;
        s["memory"] = { ExternKind::Memory, heap.allocate<wasm::MemoryInstance>(memory) };
        wasm::MemoryType shared = memory;
        shared.limits.shared = true;
        s["shared_memory"] = { ExternKind::Memory, heap.allocate<wasm::MemoryInstance>(shared) };
    }
};

std::string read_file(std::string const& path)
{
    std::ifstream in(path, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::vector<std::string> read_lines(std::string const& path)
{
    std::vector<std::string> out;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.empty() || line[0] == '#')
            continue;
        out.push_back(line);
    }
    return out;
}

// --- Values -----------------------------------------------------------------

bool arg_slots(World& w, wast::Value const& v, std::vector<std::uint64_t>& out)
{
    using K = wast::Value::Kind;
    switch (v.kind) {
    case K::I32:
    case K::F32:
        out.push_back(v.bits & 0xFFFFFFFFu);
        return true;
    case K::I64:
    case K::F64:
        out.push_back(v.bits);
        return true;
    case K::V128: {
        std::uint64_t lo = 0, hi = 0;
        std::memcpy(&lo, v.v128, 8);
        std::memcpy(&hi, v.v128 + 8, 8);
        out.push_back(lo);
        out.push_back(hi);
        return true;
    }
    case K::RefNull:
    case K::RefNullAny:
        out.push_back(0);
        return true;
    case K::RefExtern:
        out.push_back(w.host_ref(w.externs, v.payload));
        return true;
    case K::RefHost:
        out.push_back(w.host_ref(w.externs, v.payload));
        return true;
    default:
        return false;
    }
}

bool float_matches(std::uint64_t bits, wast::Value::Nan nan, std::uint64_t want, bool wide)
{
    std::uint64_t const quiet = wide ? 0x0008000000000000ull : 0x00400000ull;
    std::uint64_t const exp_mask = wide ? 0x7FF0000000000000ull : 0x7F800000ull;
    std::uint64_t const payload_mask = wide ? 0x000FFFFFFFFFFFFFull : 0x007FFFFFull;
    switch (nan) {
    case wast::Value::Nan::Canonical:
        return (bits & exp_mask) == exp_mask && (bits & payload_mask) == quiet;
    case wast::Value::Nan::Arithmetic:
        return (bits & exp_mask) == exp_mask && (bits & quiet) != 0;
    case wast::Value::Nan::None:
        return bits == want;
    }
    return false;
}

bool value_matches(World& w, wast::Value const& want, std::uint64_t const* slots, wasm::ValType type)
{
    using K = wast::Value::Kind;
    Ref const r = slots[0];
    wasm::Object* const o = type.is_ref() ? wasm::ref_object(r) : nullptr;
    switch (want.kind) {
    case K::I32:
        return (slots[0] & 0xFFFFFFFFu) == (want.bits & 0xFFFFFFFFu);
    case K::I64:
        return slots[0] == want.bits;
    case K::F32:
        return float_matches(slots[0] & 0xFFFFFFFFu, want.nan, want.bits & 0xFFFFFFFFu, false);
    case K::F64:
        return float_matches(slots[0], want.nan, want.bits, true);
    case K::V128: {
        std::uint8_t got[16];
        std::memcpy(got, slots, 16);
        std::string const& shape = want.lane_shape;
        if (shape == "f32" || shape == "f64") {
            bool const wide = shape == "f64";
            int const size = wide ? 8 : 4;
            for (int i = 0; i < 16 / size; ++i) {
                std::uint64_t g = 0, x = 0;
                std::memcpy(&g, got + i * size, static_cast<std::size_t>(size));
                std::memcpy(&x, want.v128 + i * size, static_cast<std::size_t>(size));
                wast::Value::Nan const nan = static_cast<std::size_t>(i) < want.lane_nans.size() ? want.lane_nans[static_cast<std::size_t>(i)] : wast::Value::Nan::None;
                if (!float_matches(g, nan, x, wide))
                    return false;
            }
            return true;
        }
        return std::memcmp(got, want.v128, 16) == 0;
    }
    case K::RefNull:
    case K::RefNullAny:
        return r == 0;
    case K::RefFunc:
        return o != nullptr && o->wasm_kind() == wasm::Kind::Function;
    case K::RefExtern:
    case K::RefHost: {
        if (r == 0)
            return false;
        if (!want.has_payload)
            return true;
        // ref.extern N and ref.host N name the same host value N.
        return r == w.host_ref(w.externs, want.payload);
    }
    case K::RefAny:
        return r != 0;
    case K::RefEq:
        return wasm::ref_is_i31(r) || (o != nullptr && (o->wasm_kind() == wasm::Kind::Struct || o->wasm_kind() == wasm::Kind::Array));
    case K::RefI31:
        return wasm::ref_is_i31(r);
    case K::RefStruct:
        return o != nullptr && o->wasm_kind() == wasm::Kind::Struct;
    case K::RefArray:
        return o != nullptr && o->wasm_kind() == wasm::Kind::Array;
    case K::RefExn:
        return o != nullptr && o->wasm_kind() == wasm::Kind::Exception;
    case K::Either:
        for (wast::Value const& alt : want.either) {
            if (value_matches(w, alt, slots, type))
                return true;
        }
        return false;
    }
    return false;
}

// --- Commands ---------------------------------------------------------------

struct ActionResult {
    enum class Kind { Ok, Trap, Exception, Missing };
    Kind kind = Kind::Ok;
    wasm::Trap trap = wasm::Trap::None;
    std::vector<std::uint64_t> slots;
    std::vector<wasm::ValType> types;
    std::string why;
};

wasm::Instance* instance_for(World& w, std::optional<std::string> const& name)
{
    if (!name)
        return w.last;
    auto it = w.named.find(*name);
    return it == w.named.end() ? nullptr : it->second;
}

ActionResult perform(World& w, wast::Action const& a)
{
    ActionResult out;
    wasm::Instance* inst = instance_for(w, a.module);
    if (inst == nullptr) {
        out.kind = ActionResult::Kind::Missing;
        out.why = "no module";
        return out;
    }
    auto exported = wasm::find_export(*inst, a.field);
    if (!exported) {
        out.kind = ActionResult::Kind::Missing;
        out.why = "no export " + a.field;
        return out;
    }
    if (a.kind == wast::Action::Kind::Get) {
        if (exported->kind != ExternKind::Global) {
            out.kind = ActionResult::Kind::Missing;
            out.why = "not a global";
            return out;
        }
        auto* g = static_cast<wasm::GlobalInstance*>(exported->object);
        out.types = { g->type().type };
        out.slots = { g->value()[0], g->value()[1] };
        return out;
    }
    if (exported->kind != ExternKind::Func) {
        out.kind = ActionResult::Kind::Missing;
        out.why = "not a function";
        return out;
    }
    auto* f = static_cast<wasm::FunctionInstance*>(exported->object);
    wasm::TypeDef const& t = wasm::TypeRegistry::the().get(f->type_id());
    std::vector<std::uint64_t> args;
    for (wast::Value const& v : a.args) {
        if (!arg_slots(w, v, args)) {
            out.kind = ActionResult::Kind::Missing;
            out.why = "unsupported argument";
            return out;
        }
    }
    if (args.size() != t.param_slots) {
        out.kind = ActionResult::Kind::Missing;
        out.why = "argument count";
        return out;
    }
    out.slots.assign(std::max<std::size_t>(t.result_slots, 2), 0);
    out.types = t.results;
    auto const outcome = w.machine.call(*f, args, std::span(out.slots).first(t.result_slots));
    if (outcome == wasm::Machine::Outcome::Trap) {
        out.kind = ActionResult::Kind::Trap;
        out.trap = w.machine.trap();
    } else if (outcome == wasm::Machine::Outcome::Exception) {
        out.kind = ActionResult::Kind::Exception;
    }
    return out;
}

// Compiles a module command's source. A quote module is parsed here.
std::shared_ptr<wasm::Module const> compile(wast::ModuleSource const& src, std::string& why, bool& text_failed)
{
    text_failed = false;
    std::vector<std::uint8_t> bytes = src.bytes;
    if (src.kind == wast::ModuleSource::Kind::Quote) {
        wast::Error e;
        auto parsed = wast::parse_module(src.quote, &e);
        if (!parsed) {
            text_failed = true;
            why = "text: " + e.message;
            return nullptr;
        }
        bytes = std::move(*parsed);
    }
    wasm::CompileError error;
    auto m = wasm::compile(bytes, {}, &error);
    if (!m)
        why = error.message;
    return m;
}

wasm::InstantiateResult link_and_instantiate(World& w, std::shared_ptr<wasm::Module const> const& m)
{
    std::vector<ExternValue> imports;
    for (wasm::Import const& im : m->imports) {
        auto mod = w.registry.find(im.module);
        if (mod == w.registry.end()) {
            wasm::InstantiateResult r;
            r.status = wasm::InstantiateResult::Status::LinkError;
            r.message = "unknown import module " + im.module;
            return r;
        }
        auto field = mod->second.find(im.name);
        if (field == mod->second.end() || field->second.kind != im.kind) {
            wasm::InstantiateResult r;
            r.status = wasm::InstantiateResult::Status::LinkError;
            r.message = "unknown import " + im.module + "." + im.name;
            return r;
        }
        imports.push_back(field->second);
    }
    return wasm::instantiate(w.machine, m, imports);
}

void run_script(std::string const& name, std::string const& path, bool stress, int deadline, std::vector<Outcome>& results)
{
    std::string const source = read_file(path);
    wast::Error error;
    auto script = wast::parse_script(source, &error);
    if (!script) {
        results.push_back({ name + ":0", false, "script does not parse: " + error.message });
        return;
    }
    World w(stress);
    auto id = [&](int line) { return name + ":" + std::to_string(line); };
    // A script that runs away (a loop that never ends) is stopped after
    // `deadline` seconds: its remaining commands fail with "interrupted".
    std::mutex watch_lock;
    std::condition_variable watch_done;
    bool finished = false;
    std::thread watchdog([&] {
        std::unique_lock held(watch_lock);
        if (!watch_done.wait_for(held, std::chrono::seconds(deadline), [&] { return finished; }))
            w.machine.interrupt();
    });
    struct Join {
        std::mutex& lock;
        std::condition_variable& done;
        bool& flag;
        std::thread& thread;
        ~Join()
        {
            {
                std::lock_guard held(lock);
                flag = true;
            }
            done.notify_all();
            thread.join();
        }
    } const join { watch_lock, watch_done, finished, watchdog };

    for (wast::Command const& c : script->commands) {
        using K = wast::Command::Kind;
        Outcome o;
        o.id = id(c.line);
        switch (c.kind) {
        case K::Module: {
            std::string why;
            bool text_failed = false;
            auto m = compile(c.module, why, text_failed);
            if (!m) {
                o.why = "module does not compile: " + why;
                w.last = nullptr;
                break;
            }
            if (c.module.is_definition) {
                w.last_definition = m;
                if (c.module.name)
                    w.definitions[*c.module.name] = m;
                o.pass = true;
                break;
            }
            auto r = link_and_instantiate(w, m);
            if (r.status != wasm::InstantiateResult::Status::Ok) {
                o.why = "module does not instantiate: " + r.message;
                w.last = nullptr;
                break;
            }
            w.last = r.instance;
            if (c.module.name)
                w.named[*c.module.name] = r.instance;
            o.pass = true;
            break;
        }
        case K::ModuleInstance: {
            std::shared_ptr<wasm::Module const> m = w.last_definition;
            if (c.second) {
                auto it = w.definitions.find(*c.second);
                m = it == w.definitions.end() ? nullptr : it->second;
            }
            if (!m) {
                o.why = "no definition";
                break;
            }
            auto r = link_and_instantiate(w, m);
            if (r.status != wasm::InstantiateResult::Status::Ok) {
                o.why = "instance: " + r.message;
                break;
            }
            w.last = r.instance;
            if (c.name)
                w.named[*c.name] = r.instance;
            o.pass = true;
            break;
        }
        case K::Register: {
            wasm::Instance* inst = instance_for(w, c.name);
            if (inst == nullptr) {
                o.why = "nothing to register";
                break;
            }
            auto& exports = w.registry[c.text];
            exports.clear();
            for (wasm::Export const& e : inst->module().exports)
                exports[e.name] = *wasm::find_export(*inst, e.name);
            continue; // not scored
        }
        case K::Action: {
            auto r = perform(w, c.action);
            o.pass = r.kind == ActionResult::Kind::Ok;
            o.why = r.kind == ActionResult::Kind::Trap ? std::string("trap: ") + wasm::trap_message(r.trap) : r.why;
            break;
        }
        case K::AssertReturn: {
            auto r = perform(w, c.action);
            if (r.kind != ActionResult::Kind::Ok) {
                o.why = r.kind == ActionResult::Kind::Trap ? std::string("trap: ") + wasm::trap_message(r.trap) : r.kind == ActionResult::Kind::Exception ? "exception" : r.why;
                break;
            }
            if (r.types.size() != c.expected.size()) {
                o.why = "result count";
                break;
            }
            std::size_t slot = 0;
            o.pass = true;
            for (std::size_t i = 0; i < c.expected.size(); ++i) {
                if (!value_matches(w, c.expected[i], r.slots.data() + slot, r.types[i])) {
                    o.pass = false;
                    char buf[96];
                    std::snprintf(buf, sizeof buf, "result %zu: got 0x%llx", i, static_cast<unsigned long long>(r.slots[slot]));
                    o.why = buf;
                    break;
                }
                slot += r.types[i].slots();
            }
            break;
        }
        case K::AssertTrap:
        case K::AssertExhaustion: {
            if (c.kind == K::AssertTrap && c.action_is_module) {
                std::string why;
                bool text_failed = false;
                auto m = compile(c.module, why, text_failed);
                if (!m) {
                    o.why = "module does not compile: " + why;
                    break;
                }
                auto r = link_and_instantiate(w, m);
                o.pass = r.status == wasm::InstantiateResult::Status::Trap;
                o.why = o.pass ? "" : "expected a trap at instantiation: " + r.message;
                break;
            }
            auto r = perform(w, c.action);
            o.pass = r.kind == ActionResult::Kind::Trap;
            if (o.pass && c.kind == K::AssertExhaustion)
                o.pass = r.trap == wasm::Trap::StackExhausted;
            if (o.pass && c.kind == K::AssertTrap && std::string(wasm::trap_message(r.trap)).rfind(c.text.substr(0, 12), 0) != 0)
                o.why = std::string("trap message: ") + wasm::trap_message(r.trap) + " vs " + c.text; // informational
            if (!o.pass)
                o.why = r.kind == ActionResult::Kind::Ok ? "no trap" : r.why;
            break;
        }
        case K::AssertException: {
            auto r = perform(w, c.action);
            o.pass = r.kind == ActionResult::Kind::Exception;
            o.why = o.pass ? "" : "no exception";
            break;
        }
        case K::AssertInvalid:
        case K::AssertMalformed: {
            std::string why;
            bool text_failed = false;
            auto m = compile(c.module, why, text_failed);
            o.pass = m == nullptr;
            o.why = o.pass ? "" : "compiled; expected: " + c.text;
            break;
        }
        case K::AssertUnlinkable:
        case K::AssertUninstantiable: {
            std::string why;
            bool text_failed = false;
            auto m = compile(c.module, why, text_failed);
            if (!m) {
                o.why = "module does not compile: " + why;
                break;
            }
            auto r = link_and_instantiate(w, m);
            auto const want = c.kind == K::AssertUnlinkable ? wasm::InstantiateResult::Status::LinkError : wasm::InstantiateResult::Status::Trap;
            o.pass = r.status == want || (c.kind == K::AssertUninstantiable && r.status == wasm::InstantiateResult::Status::Exception);
            o.why = o.pass ? "" : "expected " + c.text + ", got: " + (r.status == wasm::InstantiateResult::Status::Ok ? std::string("success") : r.message);
            break;
        }
        default:
            o.why = "command not run here";
            break;
        }
        results.push_back(std::move(o));
    }
}

} // namespace

int main(int argc, char** argv)
{
    if (argc < 4) {
        std::fprintf(stderr, "usage: wasm_spec <suite> <files.txt> <passing.txt> [--update] [--only s] [--print N] [--stress] [--jobs N] [--deadline S] [--strict]\n");
        return 2;
    }
    std::string const suite = argv[1];
    std::string const list = argv[2];
    std::string const passing_path = argv[3];
    bool update = false;
    bool stress = false;
    bool strict = false;
    int deadline = 60;
    std::string only;
    int print = 20;
    unsigned jobs = std::max(1u, std::thread::hardware_concurrency() / 4);
    for (int i = 4; i < argc; ++i) {
        std::string const a = argv[i];
        if (a == "--update")
            update = true;
        else if (a == "--stress")
            stress = true;
        else if (a == "--only" && i + 1 < argc)
            only = argv[++i];
        else if (a == "--print" && i + 1 < argc)
            print = std::atoi(argv[++i]);
        else if (a == "--strict")
            strict = true;
        else if (a == "--deadline" && i + 1 < argc)
            deadline = std::max(1, std::atoi(argv[++i]));
        else if (a == "--jobs" && i + 1 < argc)
            jobs = static_cast<unsigned>(std::max(1, std::atoi(argv[++i])));
    }

    std::vector<std::string> files;
    for (std::string const& f : read_lines(list)) {
        if (only.empty() || f.find(only) != std::string::npos)
            files.push_back(f);
    }
    std::vector<std::vector<Outcome>> per_file(files.size());
    std::atomic<std::size_t> next { 0 };
    std::vector<std::thread> threads;
    for (unsigned j = 0; j < jobs; ++j) {
        threads.emplace_back([&] {
            for (std::size_t i = next++; i < files.size(); i = next++) {
                if (std::getenv("SASHFOLD_WASM_TRACE") != nullptr)
                    std::fprintf(stderr, "run %s\n", files[i].c_str());
                run_script(files[i], suite + "/" + files[i], stress, deadline, per_file[i]);
            }
        });
    }
    for (auto& t : threads)
        t.join();

    std::set<std::string> baseline;
    for (std::string const& line : read_lines(passing_path))
        baseline.insert(line);
    std::set<std::string> passing;
    std::size_t total = 0, printed = 0, passed = 0, message_mismatches = 0;
    std::map<std::string, std::pair<std::size_t, std::size_t>> by_file;
    for (std::size_t i = 0; i < files.size(); ++i) {
        for (Outcome const& o : per_file[i]) {
            ++total;
            auto& counts = by_file[files[i]];
            ++counts.second;
            if (o.pass) {
                ++passed;
                if (!o.why.empty())
                    ++message_mismatches;
                passing.insert(o.id);
                ++counts.first;
            } else if (static_cast<int>(printed) < print) {
                std::printf("FAIL %s: %s\n", o.id.c_str(), o.why.c_str());
                ++printed;
            }
        }
    }
    for (auto const& [file, counts] : by_file) {
        if (counts.first != counts.second)
            std::printf("  %-40s %zu/%zu\n", file.c_str(), counts.first, counts.second);
    }
    std::vector<std::string> lost;
    for (std::string const& id : baseline) {
        std::string const file = id.substr(0, id.rfind(':'));
        if (std::find(files.begin(), files.end(), file) == files.end())
            continue;
        if (!passing.contains(id))
            lost.push_back(id);
    }
    for (std::string const& id : lost)
        std::printf("REGRESSION %s\n", id.c_str());
    std::printf("wasm spec: %zu / %zu assertions pass (%.2f%%), %zu traps with another message, %zu ids in the baseline, %zu lost\n", passed, total,
        total == 0 ? 0.0 : 100.0 * static_cast<double>(passed) / static_cast<double>(total), message_mismatches, baseline.size(), lost.size());
    if (update && only.empty()) {
        std::ofstream out(passing_path);
        out << "# The WebAssembly spec suite's assertions that pass (tests/wasm_spec.cpp --update).\n";
        for (std::string const& id : passing)
            out << id << '\n';
    }
    if (strict && passed != total)
        return 1;
    return lost.empty() ? 0 : 1;
}
