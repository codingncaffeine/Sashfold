// The baseline compiler's machine code (js/jit, _plans/js-JIT-DESIGN.md §5):
// its templates and its calls to the interpreter's own handlers together
// must compute what T0 computes, test by test, whatever path the frame
// takes through the code — calls the run loop makes inline
// and their returns (the code left and entered again at the next
// instruction), generators and async bodies suspended and resumed at any
// instruction, a throw caught by a handler of the frame or of a caller, a
// recursion as deep as T0 allows. And the path is reached: blocks are given
// machine code in `eager` mode, the hot ones in `tiered`, none when the
// tier is off.

#include "JsTest.h"

#include "js/Bytecode.h"
#include "js/jit/Baseline.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

// Where a backend exists its checks must run: a build that lost one would
// otherwise pass them all by skipping them.
#if ((defined(__x86_64__) || defined(_M_X64)) && (defined(__linux__) || defined(_WIN32))) || (defined(__aarch64__) && (defined(__linux__) || defined(__APPLE__)))
static_assert(sashfold::js::jit::available, "x86-64 Linux and Windows and AArch64 Linux and macOS have a backend");
#endif

using namespace sashfold;

namespace {

constexpr std::string_view script = R"JS(
(function () {
    var out = [];
    function add(a, b) { return a + b * 2; }
    var s = 0;
    for (var i = 0; i < 2000; i++)
        s = add(s, i);
    out.push(s);
    // Calls the loop makes inline, nested, and their returns.
    function fib(n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }
    out.push(fib(20));
    // A throw caught in the frame, and one caught by a caller two frames up.
    function thrower(depth) { if (depth === 0) throw new RangeError('deep'); return thrower(depth - 1); }
    try { thrower(5); } catch (e) { out.push(e.name + ':' + e.message); }
    function local() { try { null.x; } catch (e) { return 'caught ' + e.constructor.name; } finally { out.push('finally'); } }
    out.push(local());
    // Generators: resumed at the instruction after each yield.
    function* counter(n) { for (var k = 0; k < n; k++) { var got = yield k; if (got) k += got; } return 'done'; }
    var it = counter(10), seen = [];
    var step = it.next();
    while (!step.done) { seen.push(step.value); step = it.next(step.value === 2 ? 3 : 0); }
    out.push(seen.join('') + step.value);
    // Closures, arguments, this, getters, classes with super.
    function make(x) { return { get v() { return x; }, inc() { x++; return this; } }; }
    out.push(make(4).inc().inc().v);
    function args() { return Array.prototype.slice.call(arguments).reverse().join('-'); }
    out.push(args(1, 2, 3));
    class A { constructor(n) { this.n = n; } twice() { return this.n * 2; } }
    class B extends A { twice() { return super.twice() + 1; } }
    out.push(new B(10).twice());
    // Switch, labels, for-in, for-of, destructuring, spread, templates.
    var acc = '';
    outer: for (var p in { a: 1, b: 2, c: 3 }) {
        switch (p) { case 'b': continue outer; default: acc += p; }
    }
    for (var [k2, v2] of new Map([[1, 'x'], [2, 'y']])) acc += k2 + v2;
    out.push(acc + `${Math.max(...[3, 9, 4])}`);
    // A deep recursion ends in the RangeError T0 gives, and the engine goes on.
    function down(n) { return n === 0 ? 0 : 1 + down(n - 1); }
    try { down(1e6); out.push('no limit'); } catch (e) { out.push(e instanceof RangeError); }
    out.push(down(1000));
    return out.join(',');
})()
)JS";

// Each template at its edges (js/jit/Baseline.cpp): int32 arithmetic that
// overflows or makes -0, remainders and shifts, comparisons taken both ways
// and fused with their jumps, ToBoolean of every kind, the dead zone and a
// const in a register and in a closure's environment, `this` before super(),
// arguments past the last, element reads off holes and the end, a named
// property across shapes, a dictionary, a getter and a frozen object, and a
// loop taken into machine code at a back-edge. The answers are node's.
constexpr std::string_view edges_script = R"JS(
(function () {
    var out = [];
    function show(v) { return Object.is(v, -0) ? '-0' : String(v); }
    // int32 arithmetic at its edges: overflow to doubles, -0, remainders,
    // shifts past 31, every comparison taken and not.
    function arith(a, b) {
        return [a + b, a - b, a * b, a % b, a & b, a | b, a ^ b, a << b, a >> b, a < b, a <= b, a > b, a >= b, a == b, a === b, a != b, a !== b].map(show).join(' ');
    }
    var pairs = [[1, 2], [2147483647, 1], [-2147483648, 1], [-2147483648, -1], [65536, 65536], [0, -5], [-7, 3], [7, -3], [7, 0], [-8, 4], [5, 33], [-1, 31], [3, 3], [1.5, 2], [0, 0]];
    for (var p = 0; p < pairs.length; p++) out.push(arith(pairs[p][0], pairs[p][1]));
    // ++ and -- at the ends of the int32 range, and on non-numbers.
    var big = 2147483647, small = -2147483648, s = '5', u;
    big++; small--; s++; u++;
    out.push([big, small, s, u].map(show).join(' '));
    // Fused compare-and-jump in both directions, and ToBoolean of every kind.
    var taken = '';
    var values = [0, 1, -1, 2147483647, -0, 0.5, NaN, '', 'x', null, undefined, true, false, {}, []];
    for (var i = 0; i < values.length; i++) {
        var v = values[i];
        if (v) taken += 'T'; else taken += 'F';
        taken += v && 'a' || 'b';
        taken += (v ?? 'n') === 'n' ? 'N' : '-';
        if (i < 3) taken += '<'; else taken += '>';
        if (i >= 7 === false) taken += 'e';
    }
    out.push(taken);
    // Locals in their dead zone, a const written, closures over let.
    try { (function () { x; let x = 1; })(); } catch (e) { out.push(e.name); }
    try { (function () { const c = 1; c = 2; })(); } catch (e) { out.push(e.name); }
    try { (function () { var f = function () { return y; }; f(); let y; })(); } catch (e) { out.push('scoped ' + e.name); }
    try { (function () { const k = 1; var f = function () { k = 3; }; f(); })(); } catch (e) { out.push('scoped ' + e.name); }
    var counter = (function () { let n = 0; return function () { n = n + 1; return n; }; })();
    counter(); counter();
    out.push(counter());
    // this: a derived constructor before super(), a method, a plain call.
    class Base { constructor() { this.k = 1; } }
    class Derived extends Base { constructor() { try { this.k; } catch (e) { out.push('this ' + e.name); } super(); } }
    new Derived();
    out.push((function () { return this; }).call(7) + '');
    // Arguments past the last, and the arguments object beside them.
    function args(a, b, c) { return [a, b, c, arguments.length].map(show).join(','); }
    out.push(args(1) + ' ' + args(1, 2, 3, 4));
    // Element reads: holes, past the end, negative, strings and objects.
    var arr = [1, , 3];
    var reads = [];
    for (var j = -1; j < 5; j++) reads.push(show(arr[j]));
    Array.prototype[1] = 'proto';
    reads.push(arr[1]);
    delete Array.prototype[1];
    reads.push('abc'[1], ({ 0: 'o' })[0], new Uint8Array([9])[0]);
    out.push(reads.join(','));
    // A named property's cache across shapes, a dictionary, a getter, a
    // frozen object written, a prototype's property shadowed.
    function getx(o) { return o.x; }
    function setx(o, v) { o.x = v; return o.x; }
    var shapes = [{ x: 1 }, { y: 20, x: 2 }, Object.create({ x: 3 }), { get x() { return 4; } }];
    var dict = { x: 5 }; for (var d = 0; d < 100; d++) dict['k' + d] = d; delete dict.k0;
    shapes.push(dict);
    var got = [];
    for (var r = 0; r < 3; r++) for (var q = 0; q < shapes.length; q++) got.push(getx(shapes[q]));
    var frozen = Object.freeze({ x: 1 });
    got.push(setx({ x: 1 }, 2), setx(frozen, 9), setx(shapes[2], 6), Object.getPrototypeOf(shapes[2]).x);
    try { (function () { 'use strict'; frozen.x = 3; })(); } catch (e) { got.push(e.name); }
    out.push(got.join(','));
    // A long loop entered mid-way in machine code (the tier-up at a
    // back-edge), with a call in it.
    var total = 0;
    function addOne(t) { return t + 1; }
    for (var w = 0; w < 5000; w++) { total = addOne(total); if (w % 1000 === 999) total = total * 2 % 1000003; }
    out.push(total);
    // A call that throws as it is entered (the depth limit), caught by a
    // handler of the same frame.
    out.push((function deep(n) { try { return deep(n + 1); } catch (e) { return e instanceof RangeError && n > 100; } })(0));
    return out.join('\n');
})()
)JS";

constexpr std::string_view edges_expected = R"(
3 -1 2 1 0 3 3 4 0 true true false false false false true true
2147483648 2147483646 2147483647 0 1 2147483647 2147483646 -2 1073741823 false false true true false false true true
-2147483647 -2147483649 -2147483648 -0 0 -2147483647 -2147483647 0 -1073741824 true true false false false false true true
-2147483649 -2147483647 2147483648 -0 -2147483648 -1 2147483647 0 -1 true true false false false false true true
131072 0 4294967296 0 65536 65536 0 65536 65536 false true false true true true false false
-5 5 -0 0 0 -5 -5 0 0 false false true true false false true true
-4 -10 -21 -1 1 -5 -6 -56 -1 true true false false false false true true
4 10 -21 1 5 -1 -6 -536870912 0 false false true true false false true true
7 7 0 NaN 0 7 7 7 7 false false true true false false true true
-4 -12 -32 -0 0 -4 -4 -128 -1 true true false false false false true true
38 -28 165 5 1 37 36 10 2 true true false false false false true true
30 -32 -31 -1 31 -1 -32 -2147483648 -1 true true false false false false true true
6 0 9 0 3 3 0 24 0 false true false true true true false false
3.5 -0.5 3 1.5 0 3 3 4 0 true true false false false false true true
0 0 0 NaN 0 0 0 0 0 false true false true true true false false
2147483648 -2147483649 6 NaN
Fb-<eTa-<eTa-<eTa->eFb->eTa->eFb->eFb->Ta->FbN>FbN>Ta->Fb->Ta->Ta->
ReferenceError
TypeError
scoped ReferenceError
scoped TypeError
3
this ReferenceError
7
1,undefined,undefined,1 1,2,3,4
undefined,1,undefined,3,undefined,undefined,proto,b,o,9
1,2,3,4,5,1,2,3,4,5,1,2,3,4,5,2,1,6,3,TypeError
62000
true
)";

// An async body: awaited at several instructions and resumed from the job
// queue.
constexpr std::string_view async_script = R"JS(
var log = [];
async function inner(x) { await null; return x * 2; }
async function outer() { var a = await inner(1); var b = await inner(a); log.push(a, b); try { await Promise.reject(new Error('no')); } catch (e) { log.push(e.message); } return 'ok'; }
outer().then(function (v) { log.push(v); });
)JS";


// The scripts kept as files beside their answers (tests/fixtures/jit, the
// folder named on the command line): `numbers.js`, every operator over
// every pairing of numbers at their edges — int32s that overflow, doubles,
// −0, NaN, the infinities — and of the other kinds, as values and as
// conditions; `walks.js`, for-of loops and array patterns over plain arrays
// (walked in place) and over everything else, with the iteration protocol
// left alone, replaced, and changed in the middle of a loop; and the ones
// in `more_fixtures`, each a kind of hot site the code answers itself, run
// while what the site found changes under it. Each `.txt` is the answer its
// script must give.
std::string fixtures;
constexpr std::string_view more_fixtures[] = {
    "calls", // Math functions called with numbers, and with everything else
    "lookups", // inherited, dictionary, absent and global names; an array's length
    "equality", // strings and the other kinds compared
    "loops", // plain arrays walked in place, and what is not one
    "callbacks", // every, some, forEach, map, filter and the finds
    "functions", // calls between script functions, in every shape a call takes
    "collections", // Map and Set by every kind of key, literals, array patterns, template literals
    "keyed", // Map.get, Map.has and Set.has by int32s, found by the code itself, and by every other key; Math.hypot of two numbers
    "getters", // a typed array's length and a Map's and a Set's size read without a call, buffers that shrink, and the getters replaced under warm code
    "readers", // getters that only read and methods of strings built into their callers, and every way what they rest on changes: the getter, the prototype, the receiver, the field
    "inlining", // small functions written into their callers, and every way such a call turns out otherwise
    "branches", // conditions of every kind of value, in loops and in functions written into their callers
    "shapes", // one property read from objects of many shapes, and lengths
    "elements", // arrays and every kind of typed array read and written by index
    "invocations", // functions called by built-ins, in every way such a call can end
    "graph", // loop variables, joins, more values than registers, values kept across calls, and the ways out
    "callees", // callees built into the graph: their branches, their own calls, built-ins, and the ways out of each level
    "entries", // optimized code entered from outside its flow: at a catch after a callee threw, at a switch's cases, in mid-run
    "strings", // equality with a string the code names, with strings made at run time, and with undefined, null, true and false
    "hosted", // the array methods written in script: holes, arrays changed under them, species, proxies, `this`, what they are as functions
    "copies", // hot callers of those methods: the copy each call site calls, callbacks built into it, a method replaced under a caller
    "remainder", // the remainder of int32s, and where it is no int32: a zero or negative divisor, minus zero
    "kernels", // push, pop, indexOf, includes and Math.max and min by their common cases, and every array and argument those refuse
    "rooms", // objects with their values in themselves: literals of every size, constructors and classes whose instances grow, objects that outgrow their room
    "registers", // a function of more locals than fit the machine's registers many times over, optimized and called deep
    "dictionaries", // the global object and Math read by their count of changes: names replaced, added and deleted under optimized code
    "scopes", // closures' variables written from optimized code and from callees built in, constants and dead zones among them; doubles past the int32s under the bit operators; a callee built in around a call it seldom makes
    "splices", // splice and fill where an array's elements lie, and every array that wants the steps one by one: holes, frozen and non-extensible arrays, a species, a constructor getter that shortens the array
    "loopheads", // loops a frame is taken up in at their heads by optimized code: every kind of value on the way in, loops inside loops, handlers, more values than registers
    "arraywalks", // for-of and array patterns over plain arrays, and over everything that is not one; the realm's array iteration changed while such code exists
    "coldcallers", // functions called a few times whose time goes in an array method's loop, with callbacks that read objects of many shapes
    "shrinking", // the callback methods over typed arrays whose buffers shrink under them mid-walk
};

// The fixtures that are modules (`.mjs`): a module's own names are read by
// slot from its environment, which is where optimized code names their
// values. Each leaves its answer in globalThis.answer.
constexpr std::string_view module_fixtures[] = {
    "names", // a module's functions, classes, constants and variables read by its functions: values that never change, and every way one changes after its readers are optimized
};

std::string fixture(std::string const& name)
{
    std::string text;
    if (std::FILE* const file = std::fopen((fixtures + "/" + name).c_str(), "rb")) {
        char buffer[4096];
        for (std::size_t got; (got = std::fread(buffer, 1, sizeof buffer, file)) > 0;)
            text.append(buffer, got);
        std::fclose(file);
    } else {
        test::fail("cannot read the fixture " + name, __FILE__, __LINE__);
    }
    // A checkout may have turned the line ends; the last one is not part of
    // an answer.
    std::erase(text, '\r');
    while (!text.empty() && text.back() == '\n')
        text.pop_back();
    return text;
}

struct Run {
    std::string main;
    std::string edges;
    std::string numbers;
    std::string walks;
    std::string more[std::size(more_fixtures)];
    std::string modules[std::size(module_fixtures)];
    std::size_t blocks = 0;
};

// The two scripts written in this file, in one interpreter.
void run_own(js::jit::Mode mode, Run& ran)
{
    js::jit::set_mode(mode);
    js::Interpreter in;
    in.heap().set_stress(true);
    ran.main = test::eval_string(in, script);
    test::run_js(in, async_script);
    in.run_jobs([&in](js::Value const& thrown) {
        test::fail("a job threw: " + in.describe(thrown), __FILE__, __LINE__);
    });
    ran.main += "|" + test::eval_string(in, "log.join(',')");
    ran.edges = test::eval_string(in, edges_script);
    ran.blocks = in.account().blocks_compiled_to_machine;
}

Run run(js::jit::Mode mode)
{
    Run ran;
    run_own(mode, ran);
    // (A realm of its own each: the second script changes the built-ins.)
    {
        js::Interpreter numbers;
        numbers.heap().set_stress(true);
        ran.numbers = test::eval_string(numbers, fixture("numbers.js"));
    }
    {
        js::Interpreter walks;
        walks.heap().set_stress(true);
        ran.walks = test::eval_string(walks, fixture("walks.js"));
    }
    for (std::size_t i = 0; i < std::size(more_fixtures); ++i) {
        js::Interpreter in_its_own;
        in_its_own.heap().set_stress(true);
        ran.more[i] = test::eval_string(in_its_own, fixture(std::string(more_fixtures[i]) + ".js"));
    }
    for (std::size_t i = 0; i < std::size(module_fixtures); ++i) {
        js::Interpreter in_its_own;
        in_its_own.heap().set_stress(true);
        std::string const name(module_fixtures[i]);
        js::ModuleRecord* const record = in_its_own.parse_module(js::utf16_from_utf8(fixture(name + ".mjs")), name);
        if (record == nullptr || !in_its_own.load_module(*record) || !in_its_own.link_module(*record) || !in_its_own.evaluate_module(*record)) {
            test::fail("the module fixture " + name + " did not run", __FILE__, __LINE__);
            continue;
        }
        in_its_own.run_jobs([&](js::Value const& thrown) {
            test::fail("a job of the module fixture " + name + " threw: " + in_its_own.describe(thrown), __FILE__, __LINE__);
        });
        ran.modules[i] = test::eval_string(in_its_own, "globalThis.answer");
    }
    return ran;
}

// A global name a hot site has read as the global object's property, then
// declared by a later script as a let: the site reads the let from then on
// (the answer it kept is good for one generation of the realm's scripts).
void check_lexical_shadow(js::jit::Mode mode)
{
    js::jit::set_mode(mode);
    js::Interpreter in;
    test::run_js(in, "globalThis.shadowed = 'property'; function readShadowed() { return shadowed; }"
                     " var seenBefore = ''; for (var i = 0; i < 50; i++) seenBefore = readShadowed();");
    test::run_js(in, "let shadowed = 'lexical';");
    CHECK_EQ(test::eval_string(in, "var seenAfter = ''; for (var j = 0; j < 50; j++) seenAfter = readShadowed(); seenBefore + ',' + seenAfter"),
        "property,lexical");
}

// A function called only a few times whose loop runs long gets optimized
// code all the same: a loop's turn counts toward it as a call does. One
// whose loop is short, called as often, gets none.
[[maybe_unused]] void check_loops_count_toward_optimizing() // only where the graph compiler is
{
    js::jit::set_mode(js::jit::Mode::Tiered);
    js::jit::set_threshold(2);
    js::jit::set_optimize_threshold(500);
    js::jit::set_optimizing(js::jit::Optimizing::Graph);
    {
        js::Interpreter in;
        std::uint64_t const before = js::jit::graph_blocks_written();
        CHECK_EQ(test::eval_string(in, "function spin(n) { let s = 0; for (let i = 0; i < n; i++) s += i & 3; return s; }"
                                       " var r = 0; for (var k = 0; k < 6; k++) r += spin(8); String(r)"),
            "72");
        CHECK_EQ(js::jit::graph_blocks_written(), before);
        // The fourth call's loop takes the count to its end; the calls
        // after it run the optimized code, and answer the same.
        CHECK_EQ(test::eval_string(in, "r = spin(3000); for (var k = 0; k < 6; k++) r += spin(8); String(r)"), "4572");
        CHECK(js::jit::graph_blocks_written() > before);
    }
    js::jit::set_optimizing(js::jit::Optimizing::OnePass);
}

// A block past the baseline compiler's size stays in T0, even in eager mode:
// it runs, and none of its instructions are compiled.
[[maybe_unused]] void check_size_cap() // only where a backend is
{
    js::jit::set_mode(js::jit::Mode::Eager);
    js::Interpreter in;
    std::string body = "var x = 0;";
    for (std::size_t i = 0; i < js::jit::max_instructions / 4; ++i)
        body += "x = x + 1;";
    std::string const source = "(function () { " + body + " return '' + x; })()";
    CHECK_EQ(test::eval_string(in, source), std::to_string(js::jit::max_instructions / 4));
    CHECK(in.account().machine_instructions < js::jit::max_instructions);
    CHECK(in.account().blocks_compiled_to_machine >= 1); // the program around it was
}

#if defined(_WIN32)
// Win64 unwinds a frame of the code by the data written beside it: from an
// address in the body, over a frame laid out as the prologue lays it out —
// the shadow space and the code's three words under the five pushes, then
// rbp and the return address — the system finds the caller's return address and stack
// pointer and every register the prologue saved. (The code is never run:
// its layout of the engine is left at zero.)
void check_unwind_data()
{
    js::CodeBlock block;
    block.code.push_back(js::Instruction { js::Opcode::Nop });
    block.code.push_back(js::Instruction { js::Opcode::Return });
    js::jit::CodeSpace space;
    std::unique_ptr<js::jit::Code> const code = js::jit::compile(block, nullptr, js::jit::Layout {}, js::jit::Helpers {}, space);
    CHECK(code != nullptr);
    if (code == nullptr)
        return;
    auto const body = reinterpret_cast<DWORD64>(code->table[0]);
    DWORD64 image = 0;
    PRUNTIME_FUNCTION const function = RtlLookupFunctionEntry(body, &image, nullptr);
    CHECK(function != nullptr);
    if (function == nullptr)
        return;
    DWORD64 stack[18] = {};
    stack[7] = 0x1515; // r15
    stack[8] = 0x1414; // r14
    stack[9] = 0x1313; // r13
    stack[10] = 0x1212; // r12
    stack[11] = 0xb0b0; // rbx
    stack[12] = 0xbbbb; // rbp
    stack[13] = 0x401234; // the return address
    CONTEXT context = {};
    context.Rip = body;
    context.Rsp = reinterpret_cast<DWORD64>(&stack[0]);
    PVOID handler_data = nullptr;
    DWORD64 establisher = 0;
    RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, body, function, &context, &handler_data, &establisher, nullptr);
    CHECK_EQ(static_cast<std::uint64_t>(context.Rip), std::uint64_t { 0x401234 });
    CHECK_EQ(static_cast<std::uint64_t>(context.Rsp), static_cast<std::uint64_t>(reinterpret_cast<DWORD64>(&stack[14])));
    CHECK_EQ(static_cast<std::uint64_t>(context.R15), std::uint64_t { 0x1515 });
    CHECK_EQ(static_cast<std::uint64_t>(context.R14), std::uint64_t { 0x1414 });
    CHECK_EQ(static_cast<std::uint64_t>(context.R13), std::uint64_t { 0x1313 });
    CHECK_EQ(static_cast<std::uint64_t>(context.R12), std::uint64_t { 0x1212 });
    CHECK_EQ(static_cast<std::uint64_t>(context.Rbx), std::uint64_t { 0xb0b0 });
    CHECK_EQ(static_cast<std::uint64_t>(context.Rbp), std::uint64_t { 0xbbbb });
}
#endif

// A loop with no end but the host's: each back-edge spends a step of the
// interrupt budget in machine code as in T0, so asked every thousand steps
// and saying yes the third time, the loop is stopped at 3,000.
void check_interrupt(js::jit::Mode mode)
{
    js::jit::set_mode(mode);
    js::Interpreter in;
    int polls = 0;
    in.set_interrupt([&polls] { return ++polls >= 3; }, 1000);
    test::JsRun const ran = test::run_js(in, "var i = 0; try { for (; i < 10000000; i++) {} } catch (e) { 'caught' }");
    CHECK(!ran.ok);
    CHECK(in.terminated());
    CHECK_EQ(polls, 3);
    in.clear_termination();
    CHECK_JS_NUMBER(in, "i", 3000);
}

}

int main(int argc, char** argv)
{
    CHECK(argc > 1); // the fixtures' folder
    fixtures = argc > 1 ? argv[1] : ".";
    // Which part to run (`off`, `eager`, `tiered`, `onepass`, `graph`), each
    // a test of its own so that they run side by side; all of them without.
    std::string const part = argc > 2 ? argv[2] : "";
    auto const wanted = [&part](std::string_view name) { return part.empty() || part == name; };
    CHECK(wanted("off") || wanted("eager") || wanted("tiered") || wanted("onepass") || wanted("graph"));
    // What every mode must answer.
    Run t0;
    t0.main = "3998000,6765,RangeError:deep,finally,caught TypeError,0126789done,6,3-2-1,21,ac1x2y9,true,1000|2,4,no,ok";
    // (The one written below begins and ends with a line end of its own.)
    t0.edges = std::string(edges_expected).substr(1, std::string_view(edges_expected).size() - 2);
    t0.numbers = fixture("numbers.txt");
    t0.walks = fixture("walks.txt");
    for (std::size_t i = 0; i < std::size(more_fixtures); ++i)
        t0.more[i] = fixture(std::string(more_fixtures[i]) + ".txt");
    for (std::size_t i = 0; i < std::size(module_fixtures); ++i)
        t0.modules[i] = fixture(std::string(module_fixtures[i]) + ".txt");
    auto const same = [&t0](Run const& ran) {
        CHECK_EQ(ran.main, t0.main);
        CHECK_EQ(ran.edges, t0.edges);
        CHECK_EQ(ran.numbers, t0.numbers);
        CHECK_EQ(ran.walks, t0.walks);
        for (std::size_t i = 0; i < std::size(more_fixtures); ++i)
            CHECK_EQ(ran.more[i], t0.more[i]);
        for (std::size_t i = 0; i < std::size(module_fixtures); ++i)
            CHECK_EQ(ran.modules[i], t0.modules[i]);
    };
    if (wanted("off")) {
        Run const off = run(js::jit::Mode::Off);
        CHECK_EQ(off.blocks, std::size_t { 0 });
        same(off);
        check_interrupt(js::jit::Mode::Off);
        check_lexical_shadow(js::jit::Mode::Off);
    }
    if constexpr (js::jit::available) {
        // Every block compiled at its first run; then compiled once hot,
        // at a threshold low enough that loops are taken in mid-run.
        if (wanted("eager")) {
            Run const eager = run(js::jit::Mode::Eager);
            same(eager);
            CHECK(eager.blocks > 10); // the path is reached
        }
        if (wanted("tiered")) {
            Run eager;
            run_own(js::jit::Mode::Eager, eager);
            js::jit::set_threshold(2);
            Run const tiered = run(js::jit::Mode::Tiered);
            same(tiered);
            CHECK(tiered.blocks > 10);
            CHECK(tiered.blocks < eager.blocks); // a block run once is never compiled
            check_interrupt(js::jit::Mode::Tiered);
            check_lexical_shadow(js::jit::Mode::Tiered);
        }
        js::jit::set_threshold(2);
        // The optimizing compilers asked after a few calls, so that nearly
        // every function of the fixtures gets optimized code and is taken
        // out of it again when what its sites saw stops holding: the
        // one-pass one, then the one that works from a graph.
        std::uint32_t const asked_after = js::jit::optimize_threshold();
        js::jit::set_optimize_threshold(3);
        for (js::jit::Optimizing const which : { js::jit::Optimizing::OnePass, js::jit::Optimizing::Graph }) {
            if (!wanted(which == js::jit::Optimizing::Graph ? "graph" : "onepass"))
                continue;
            js::jit::set_optimizing(which);
            std::uint64_t const written_before = js::jit::graph_blocks_written();
            Run const optimized = run(js::jit::Mode::Tiered);
            same(optimized);
            check_interrupt(js::jit::Mode::Tiered);
            // (The graph compiler is reached, where this build has it.)
            if (which == js::jit::Optimizing::Graph && js::jit::graph_available)
                CHECK(js::jit::graph_blocks_written() - written_before > 100);
            else
                CHECK_EQ(js::jit::graph_blocks_written(), written_before);
        }
        // The moves between blocks when more values are held in slots than
        // the processor has registers, and a slot goes from a boxed value
        // to a double: a script that random testing found, run at the
        // counts it was found with (which loops are taken up when decides
        // which values come to share a slot).
        if (js::jit::graph_available && wanted("graph")) {
            js::jit::set_optimizing(js::jit::Optimizing::Graph);
            js::jit::set_mode(js::jit::Mode::Tiered);
            js::jit::set_threshold(3);
            js::jit::set_optimize_threshold(5);
            js::Interpreter in;
            CHECK_EQ(test::eval_string(in, fixture("rings.js")), fixture("rings.txt"));
        }
        js::jit::set_optimizing(js::jit::Optimizing::OnePass);
        if (js::jit::graph_available && wanted("graph"))
            check_loops_count_toward_optimizing();
        js::jit::set_optimize_threshold(asked_after);
        js::jit::set_threshold(0);
        if (wanted("eager")) {
            check_interrupt(js::jit::Mode::Eager);
            check_lexical_shadow(js::jit::Mode::Eager);
            check_size_cap();
#if defined(_WIN32)
            check_unwind_data();
#endif
        }
    }
    js::jit::set_mode(js::jit::Mode::Off);
    return ::sashfold::test::report("test_js_jit");
}
