// The optimizing compiler's graph (js/jit/Graph): functions run until their
// sites have seen their operands, then built, and the graphs asked what the
// builder is there to get right — a loop's variables as phis at its header,
// arithmetic on the numbers the sites saw, a value that is the same on
// every way into a join left as it is, and an instruction with no nodes of
// its own left to the baseline with the frame written first.

#include "JsTest.h"
#include "js/Bytecode.h"
#include "js/Evaluator.h"
#include "js/jit/Graph.h"

#include <cstddef>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

using namespace sashfold;
namespace graph = sashfold::js::jit::graph;

namespace {

constexpr std::string_view script = R"JS(
function sum(n) { let s = 0; for (let i = 0; i < n; i++) { s += i; } return s; }
function half(n) { let s = 0; for (let i = 0; i < n; i++) { s += i > 5 ? i : 0.5; } return s; }
function clamp(v, lo, hi) { if (v < lo) return lo; if (v > hi) return hi; return v; }
function both(a, b) { return a > 0 && b > 0; }
function name(o) { return o.name; }
function area(o) { return o.w * o.h + o.w; }
var pack = (x, y) => x * 256 + y; // (an arrow: no `this` to wrap, so it can be built into a caller)
function packed(a, b) { return pack(a, b) + pack(b, a); }
function push(a, v) { a.push(v); return a.length; }
var mid = (x, lo, hi) => x < lo ? lo : x > hi ? hi : x;
var twice = (x) => mid(x, 1, 9) * 2;
function bounded(a) { return twice(a) + mid(a + 1, 2, 8); }
function inside(o, x) { return x >= o.lo && x <= o.hi && o.lo < o.hi; }
function again(a, b, c) { let x = a * b; if (c > 0) { x = x + b * a; } return x - a * b; }
function apart(a, b, c) { let x; if (c > 0) { x = a * b; } else { x = a * b + 1; } return x + a * b; }
function turns(a, n) { let s = 0; for (let i = 0; i < n; i++) { s = (s + a * 3) | 0; if (i > 2) { s = s ^ (a * 3); } } return s; }
var r = 0;
for (let k = 0; k < 300; k++) r += sum(k % 20) + half(k % 9) + clamp(k, 3, 100) + (both(k, k - 5) ? 1 : 0) + name({ name: 1 });
for (let k = 0; k < 300; k++) r += area({ w: k % 7, h: 2 }) + packed(k % 5, 3) + push([], k) + bounded(k % 13) + (inside({ lo: 1, hi: 5 }, k % 7) ? 1 : 0);
for (let k = 0; k < 300; k++) r += again(k % 7, 3, k % 2) + apart(k % 5, 2, k % 3) + turns(k % 4, k % 9);
String(r);
)JS";

std::optional<graph::Graph> graph_of(js::Interpreter& in, std::string_view name)
{
    for (auto const& [node, code] : in.impl().code_blocks) {
        if (node->name != nullptr && node->name->to_utf8() == name)
            return graph::build(*code, code->feedback.get());
    }
    return std::nullopt;
}

std::size_t count(graph::Graph const& g, graph::Op op)
{
    std::size_t found = 0;
    for (graph::Block const& block : g.blocks) {
        if (!block.reached)
            continue;
        for (graph::NodeId const id : block.nodes)
            found += g[id].op == op ? 1 : 0;
    }
    return found;
}

std::size_t count_held(graph::Graph const& g, graph::Op op, graph::Rep rep)
{
    std::size_t found = 0;
    for (graph::Block const& block : g.blocks) {
        if (!block.reached)
            continue;
        for (graph::NodeId const id : block.nodes)
            found += g[id].op == op && g[id].rep == rep ? 1 : 0;
    }
    return found;
}

// After the passes: whatever a node of a block reads — an input, a phi's,
// a value of the frame it would leave with — is itself still in a block.
void check_closed(graph::Graph const& g)
{
    std::vector<bool> placed(g.nodes.size(), false);
    for (graph::Block const& block : g.blocks) {
        if (!block.reached)
            continue;
        for (graph::NodeId const id : block.nodes)
            placed[id] = true;
    }
    auto const there = [&](graph::NodeId id) { return id == graph::no_node || (id < g.nodes.size() && placed[id]); };
    for (graph::Block const& block : g.blocks) {
        if (!block.reached)
            continue;
        for (graph::NodeId const id : block.nodes) {
            graph::Node const& node = g[id];
            for (graph::NodeId const input : node.inputs)
                CHECK(there(input));
            if (node.op == graph::Op::Phi) {
                for (std::uint32_t i = 0; i < node.count; ++i)
                    CHECK(there(g.phi_inputs[node.first + i]));
            }
            // (… and of the frames below it, inside a callee built in.)
            for (std::uint32_t at = node.state; at != graph::no_state; at = g.states[at].parent) {
                graph::FrameState const& state = g.states[at];
                for (std::uint32_t i = 0; i < state.locals + state.operands; ++i)
                    CHECK(there(g.state_values[state.first + i]));
            }
        }
    }
}

std::size_t loops(graph::Graph const& g)
{
    std::size_t found = 0;
    for (graph::Block const& block : g.blocks)
        found += block.reached && block.loop_header ? 1 : 0;
    return found;
}

// Every node's inputs are nodes made before it or phis, every phi has an
// input for each way into its block, and every block ends.
void check_well_formed(graph::Graph const& g)
{
    for (graph::Block const& block : g.blocks) {
        if (!block.reached)
            continue;
        CHECK(!block.nodes.empty());
        for (graph::NodeId const id : block.nodes) {
            graph::Node const& node = g[id];
            if (node.op == graph::Op::Phi) {
                CHECK_EQ(static_cast<std::size_t>(node.count), block.predecessors.size());
                for (std::uint32_t i = 0; i < node.count; ++i)
                    CHECK(g.phi_inputs[node.first + i] < g.nodes.size());
                continue;
            }
            for (graph::NodeId const input : node.inputs)
                CHECK(input == graph::no_node || input < g.nodes.size());
        }
    }
}

}

int main()
{
    js::Interpreter in;
    CHECK_EQ(test::eval_string(in, script), std::string("447708"));

    std::optional<graph::Graph> const sum = graph_of(in, "sum");
    CHECK(sum.has_value());
    if (sum) {
        check_well_formed(*sum);
        // One loop, its counter and its total as phis, both added as int32s.
        CHECK_EQ(loops(*sum), std::size_t { 1 });
        CHECK_EQ(count(*sum, graph::Op::Phi), std::size_t { 2 });
        CHECK_EQ(count(*sum, graph::Op::Int32Add), std::size_t { 2 });
        CHECK_EQ(count(*sum, graph::Op::Float64Add), std::size_t { 0 });
        CHECK_EQ(count(*sum, graph::Op::Return), std::size_t { 1 });
    }
    std::optional<graph::Graph> const half = graph_of(in, "half");
    CHECK(half.has_value());
    if (half) {
        check_well_formed(*half);
        // The total has been a fraction: added as doubles; the counter stays an int32.
        CHECK_EQ(loops(*half), std::size_t { 1 });
        CHECK_EQ(count(*half, graph::Op::Float64Add), std::size_t { 1 });
        CHECK_EQ(count(*half, graph::Op::Int32Add), std::size_t { 1 });
        // (the loop's two, and the one where ?: joins)
        CHECK_EQ(count(*half, graph::Op::Phi), std::size_t { 3 });
    }
    std::optional<graph::Graph> const clamp = graph_of(in, "clamp");
    CHECK(clamp.has_value());
    if (clamp) {
        check_well_formed(*clamp);
        // Three ways out and no join: each argument checked once, nothing left to the baseline.
        CHECK_EQ(count(*clamp, graph::Op::Return), std::size_t { 3 });
        CHECK_EQ(count(*clamp, graph::Op::CheckInt32), std::size_t { 3 });
        CHECK_EQ(count(*clamp, graph::Op::Phi), std::size_t { 0 });
        CHECK_EQ(count(*clamp, graph::Op::Generic), std::size_t { 0 });
    }
    std::optional<graph::Graph> const both = graph_of(in, "both");
    CHECK(both.has_value());
    if (both) {
        check_well_formed(*both);
        // The && joins two booleans; `b`, checked on one way in alone, is still `b`.
        CHECK_EQ(count(*both, graph::Op::Phi), std::size_t { 1 });
        CHECK_EQ(count(*both, graph::Op::Int32Compare), std::size_t { 2 });
    }
    std::optional<graph::Graph> const named = graph_of(in, "name");
    CHECK(named.has_value());
    if (named) {
        check_well_formed(*named);
        // A named read at a site of one shape: the shape checked, the slot read, nothing left to the baseline.
        CHECK_EQ(count(*named, graph::Op::Generic), std::size_t { 0 });
        CHECK_EQ(count(*named, graph::Op::CheckShape), std::size_t { 1 });
        CHECK_EQ(count(*named, graph::Op::LoadSlot), std::size_t { 1 });
        CHECK(sum->print().find("loop") != std::string::npos);
    }

    std::optional<graph::Graph> const area = graph_of(in, "area");
    CHECK(area.has_value());
    if (area) {
        check_well_formed(*area);
        // Three reads of one object in a row: its shape checked once, `w` read once.
        CHECK_EQ(count(*area, graph::Op::CheckShape), std::size_t { 1 });
        CHECK_EQ(count(*area, graph::Op::LoadSlot), std::size_t { 2 });
        CHECK_EQ(count(*area, graph::Op::Generic), std::size_t { 0 });
    }
    std::optional<graph::Graph> const packed = graph_of(in, "packed");
    CHECK(packed.has_value());
    if (packed) {
        check_well_formed(*packed);
        // Both calls of the small function are built in: the callee checked once, its two
        // multiplications and four additions here, no call left to the baseline.
        CHECK_EQ(count(*packed, graph::Op::CheckCallee), std::size_t { 1 });
        CHECK_EQ(count(*packed, graph::Op::Int32Mul), std::size_t { 2 });
        CHECK_EQ(count(*packed, graph::Op::Generic), std::size_t { 0 });
        CHECK_EQ(count(*packed, graph::Op::Return), std::size_t { 1 });
    }
    std::optional<graph::Graph> const bounded = graph_of(in, "bounded");
    CHECK(bounded.has_value());
    if (bounded) {
        check_well_formed(*bounded);
        // A callee that jumps, built in twice, once inside another callee
        // built in: blocks of its own for its branches, its three Returns
        // joined by a phi after each call, the frames a way out would make
        // named in order, and no call left to the baseline.
        CHECK_EQ(bounded->inlines.size(), std::size_t { 3 });
        if (bounded->inlines.size() == 3) {
            CHECK_EQ(bounded->inlines[0].outer, graph::no_inline);
            CHECK_EQ(bounded->inlines[1].outer, std::uint32_t { 0 });
            CHECK_EQ(bounded->inlines[2].outer, graph::no_inline);
            CHECK(bounded->inlines[1].base > bounded->inlines[0].base);
        }
        CHECK_EQ(count(*bounded, graph::Op::CheckCallee), std::size_t { 3 });
        CHECK_EQ(count(*bounded, graph::Op::Generic), std::size_t { 0 });
        CHECK_EQ(count(*bounded, graph::Op::Phi), std::size_t { 2 });
        CHECK_EQ(count(*bounded, graph::Op::Return), std::size_t { 1 });
        std::size_t inner = 0;
        std::size_t chained = 0;
        for (graph::Block const& block : bounded->blocks)
            inner += block.reached && block.inner ? 1 : 0;
        for (graph::FrameState const& state : bounded->states)
            chained += state.inlined != graph::no_inline && state.parent != graph::no_state ? 1 : 0;
        CHECK(inner >= 6);
        CHECK(chained >= 2);
        graph::Graph passed = *bounded;
        graph::optimize(passed);
        check_well_formed(passed);
        check_closed(passed);
        // The joined values are int32s on every way in: the phis hold them so.
        CHECK_EQ(count_held(passed, graph::Op::Phi, graph::Rep::Int32), std::size_t { 2 });
    }
    std::optional<graph::Graph> const inside = graph_of(in, "inside");
    CHECK(inside.has_value());
    if (inside) {
        check_well_formed(*inside);
        // What one block found out the blocks after it know: the object's
        // shape is checked once for the three blocks that read it, and
        // each of its two properties is read once.
        CHECK_EQ(count(*inside, graph::Op::CheckShape), std::size_t { 1 });
        CHECK_EQ(count(*inside, graph::Op::LoadSlot), std::size_t { 2 });
        CHECK_EQ(count(*inside, graph::Op::Generic), std::size_t { 0 });
    }
    std::optional<graph::Graph> const pushed = graph_of(in, "push");
    CHECK(pushed.has_value());
    if (pushed) {
        check_well_formed(*pushed);
        // A call of a built-in stays the baseline's, and nothing read before it is known after it.
        CHECK(count(*pushed, graph::Op::Generic) >= 1);
        CHECK_EQ(count(*pushed, graph::Op::CheckCallee), std::size_t { 0 });
    }

    // The passes between the builder and the code.
    if (sum) {
        graph::Graph passed = *sum;
        graph::optimize(passed);
        check_well_formed(passed);
        check_closed(passed);
        // The counter and the total are int32s round the loop: the phis
        // hold them so, nothing boxes them for the jump back, and the one
        // check left is of the argument. The loop's turn is a node.
        CHECK_EQ(count(passed, graph::Op::Phi), std::size_t { 2 });
        CHECK_EQ(count_held(passed, graph::Op::Phi, graph::Rep::Int32), std::size_t { 2 });
        CHECK_EQ(count(passed, graph::Op::TagInt32), std::size_t { 0 });
        CHECK_EQ(count(passed, graph::Op::CheckInt32), std::size_t { 1 });
        CHECK_EQ(count(passed, graph::Op::Int32Add), std::size_t { 2 });
        CHECK_EQ(count(passed, graph::Op::Step), std::size_t { 1 });
        CHECK_EQ(count(passed, graph::Op::Generic), std::size_t { 0 });
        CHECK_EQ(count(passed, graph::Op::StoreFrameSlot), std::size_t { 0 });
    }
    if (half) {
        graph::Graph passed = *half;
        graph::optimize(passed);
        check_well_formed(passed);
        check_closed(passed);
        // The total is a double round the loop and the counter an int32;
        // where ?: joins an int32 and a fraction the value is a double.
        CHECK_EQ(count_held(passed, graph::Op::Phi, graph::Rep::Int32), std::size_t { 1 });
        CHECK_EQ(count_held(passed, graph::Op::Phi, graph::Rep::Float64), std::size_t { 2 });
        CHECK_EQ(count(passed, graph::Op::CheckNumber), std::size_t { 0 });
        CHECK_EQ(count(passed, graph::Op::TagFloat64), std::size_t { 0 });
    }
    if (clamp) {
        graph::Graph passed = *clamp;
        graph::optimize(passed);
        check_well_formed(passed);
        check_closed(passed);
        // Nothing to take out: the three checks are what the comparisons were written against.
        CHECK_EQ(count(passed, graph::Op::CheckInt32), std::size_t { 3 });
        CHECK_EQ(count(passed, graph::Op::Return), std::size_t { 3 });
    }
    if (both) {
        graph::Graph passed = *both;
        graph::optimize(passed);
        check_well_formed(passed);
        check_closed(passed);
        // A boolean is held as the value it is: none is boxed for the join.
        CHECK_EQ(count(passed, graph::Op::TagBool), std::size_t { 0 });
        CHECK_EQ(count(passed, graph::Op::Phi), std::size_t { 1 });
    }
    // The same number made twice: where it has always been made before it is
    // that one (the second way round of a product too), and where only some
    // of the ways there made it, it is made again.
    for (auto const& [name, before, after] : { std::tuple { "again", std::size_t { 3 }, std::size_t { 1 } },
             std::tuple { "apart", std::size_t { 3 }, std::size_t { 3 } }, std::tuple { "turns", std::size_t { 2 }, std::size_t { 1 } } }) {
        std::optional<graph::Graph> const made = graph_of(in, name);
        CHECK(made.has_value());
        if (!made)
            continue;
        check_well_formed(*made);
        CHECK_EQ(count(*made, graph::Op::Int32Mul), before);
        graph::Graph passed = *made;
        graph::optimize(passed);
        check_well_formed(passed);
        check_closed(passed);
        CHECK_EQ(count(passed, graph::Op::Int32Mul), after);
    }
    if (named) {
        graph::Graph passed = *named;
        graph::optimize(passed);
        check_well_formed(passed);
        check_closed(passed);
        // The check and the read stay: the check is what the read was written against.
        CHECK_EQ(count(passed, graph::Op::CheckShape), std::size_t { 1 });
        CHECK_EQ(count(passed, graph::Op::LoadSlot), std::size_t { 1 });
        CHECK_EQ(count(passed, graph::Op::StoreFrameSlot), std::size_t { 0 });
    }
    return test::report("js_graph");
}
