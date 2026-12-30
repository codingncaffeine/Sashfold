#include "js/jit/Graph.h"

#include "js/Ast.h"
#include "js/Object.h"
#include "js/Shape.h"
#include "js/Value.h"
#include "js/jit/WriterX64.h"

#if !defined(_WIN32)
#include <unistd.h>
#endif
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <limits>
#include <optional>
#include <source_location>
#include <string>

// The optimizing compiler that works from the graph (_plans/js-JIT-DESIGN.md
// §13): registers for the graph's values, and machine code for its nodes.
//
// Registers are given going forward through the blocks, as the code is
// written. A value gets one where it is made and keeps it until its last
// use, unless the register is wanted for another first: then it is read
// back, where it is next used, from a slot of its own under the stack
// pointer, which was written once, where the value was made. Which values
// need such a slot is not known until the whole function has been written,
// so it is written twice: the first writing is thrown away and only says
// which values were read back from their slots.
//
// A block starts with the registers as the first way into it left them;
// every later way in, and a loop's jump back, moves its values to match
// before it jumps. A phi is a value like any other: each way in puts its
// input where the first way in put it.
//
// The code runs on the baseline's frame. A check that fails writes the
// values the frame does not yet hold to their places in it and goes on in
// the baseline's code at the instruction, as the one-pass optimizer's exits
// do; an instruction with no nodes (Generic) is the baseline's own code for
// it, after which every register is taken to be lost.

namespace sashfold::js::jit {

#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__linux__) || defined(_WIN32))

namespace {

using namespace x64;
using namespace graph;

constexpr std::uint32_t never = 0xFFFFFFFFu;

// A boolean is held as the value it is, so the two are moved alike.
bool same_bits(Rep a, Rep b)
{
    auto const word = [](Rep rep) { return rep == Rep::Tagged || rep == Rep::Bool; };
    return a == b || (word(a) && word(b));
}

// What the first writing finds out for the second: the values that are
// given a slot, and of those the ones stored there where they are made
// (the others are stored only by the code that wants them kept: a slow
// path around its call, a way into a join for a phi that has no register).
struct Spills {
    std::vector<bool> slot;
    std::vector<bool> at_definition;
};

// A site's answer over a dictionary's own data property, tried against the
// dictionary as it stands while the code is written. When it stands, the
// code names the object itself (a dictionary is one object's shape, and
// the code keeps that object alive, so neither goes while the code can
// run), holds the dictionary to the count of changes it has now
// (Shape::version: one compare where the answer's own tests are a dozen
// instructions), and reads the value where it lies. A dictionary that
// changes afterwards (a property added, removed or made another kind,
// which is also what moves its values) sends the code out, and an
// instruction that has left that way is not written like this again.
struct StandingAnswer {
    Object* owner;
    std::uint32_t const* version_place;
    std::uint32_t version;
    Value const* value_place;
};

std::optional<StandingAnswer> standing_answer(PropertyEntry const& answer, JsString const* name)
{
    Shape const* const shape = answer.shape;
    if (shape == nullptr || !shape->is_dictionary() || answer.version >= shape->count())
        return std::nullopt;
    Object* const owner = shape->owner();
    if (owner == nullptr || owner->shape() != shape)
        return std::nullopt;
    ShapeEntry const& entry = shape->at(answer.version);
    if (entry.is_hole() || !entry.key.is_atom() || entry.key.as_atom() != name || entry.accessor || entry.slot != answer.slot
        || entry.slot >= owner->slot_count())
        return std::nullopt;
    return StandingAnswer { owner, shape->version_place(), shape->version(), &owner->slot_value(entry.slot) };
}

// How many bytes an element of each kind takes, by the kind's number, for
// the code to read.
constexpr std::array<std::uint8_t, 12> element_sizes = [] {
    std::array<std::uint8_t, 12> sizes {};
    for (std::size_t i = 0; i < sizes.size(); ++i)
        sizes[i] = static_cast<std::uint8_t>(element_size(static_cast<ElementType>(i)));
    return sizes;
}();
static_assert(static_cast<std::size_t>(ElementType::BigUint64) + 1 == element_sizes.size());

class GraphWriter final : public Writer {
public:
    GraphWriter(CodeBlock const& block, FeedbackVector* feedback, Layout const& layout, Helpers const& helpers, CodeSpace& space, Graph const& graph,
        Spills const* spills)
        : Writer(block, feedback, layout, helpers, space)
        , m_graph(graph)
        , m_baseline(*block.jit)
        , m_known(spills)
    {
        m_fuse = false;
        m_exit_common = a.label();
        m_return_tail = a.label();
        m_trampoline = a.label();
        m_block_label.resize(graph.blocks.size());
        m_enter.resize(graph.blocks.size());
        for (std::size_t b = 0; b < graph.blocks.size(); ++b) {
            m_block_label[b] = a.label();
            m_enter[b] = a.label();
        }
        m_found.slot.assign(graph.nodes.size(), false);
        m_found.at_definition.assign(graph.nodes.size(), false);
    }

    // What is known of the graph before any code: where each node stands,
    // where each value is last used, which comparisons a jump takes at
    // once, and (the second writing) each kept value's slot. False for a
    // function this compiler does not take.
    bool prepare();
    std::unique_ptr<Code> write_graph()
    {
        std::unique_ptr<Code> code = write();
        if (code) {
            code->exit_counts = std::move(m_exit_counts);
            code->exit_names = std::move(m_exit_names);
            // (And the cells the graph names: the values of bindings, and
            // the environments those lie in.)
            for (void const* const cell : m_graph.kept)
                m_embedded.push_back(static_cast<Cell*>(const_cast<void*>(cell)));
            code->embedded = std::move(m_embedded);
        }
        return m_failed ? nullptr : std::move(code);
    }
    bool failed() const { return m_failed; }
    std::uint32_t failed_at() const { return m_failed_at; }
    Spills const& found() const { return m_found; }

protected:
    bool tiers() const override { return false; }
    bool own_body_labels() const override { return true; }
    Label function_entry() override { return m_enter[0]; }
    bool body_only() const override { return m_known == nullptr || m_failed; }
    void body() override;
    void tail() override;
    void placed(std::byte const* base, std::size_t size) override;
    std::uint64_t table_entry(std::uint32_t pc, std::byte const* base) override
    {
        // A block that takes everything from the frame is entered here
        // (through the code that makes its room); any other instruction in
        // the baseline's code.
        if (pc < m_entered_at.size() && m_entered_at[pc] != no_block)
            return reinterpret_cast<std::uint64_t>(base + a.offset_of(m_enter[m_entered_at[pc]]));
        return reinterpret_cast<std::uint64_t>(m_baseline.table[pc]);
    }

private:
    // Where a value is: a register, its slot, or nowhere because it is a
    // constant the code makes where it is wanted. `Scratch` is the place a
    // set of moves keeps one value while it turns a ring of them.
    struct Loc {
        enum Kind : std::uint8_t { Gpr, Xmm, Slot, Constant, Scratch };
        Kind kind = Gpr;
        std::uint8_t reg = 0;
        std::uint32_t slot = 0;
        NodeId node = no_node; // the value: its representation says how it is held
        bool operator==(Loc const& other) const
        {
            if (kind != other.kind)
                return false;
            return kind == Slot ? slot == other.slot : kind == Gpr || kind == Xmm ? reg == other.reg : kind == Scratch;
        }
    };
    struct Move {
        Loc to;
        Loc from;
    };
    struct Regs {
        NodeId gpr[16];
        NodeId xmm[16];
        Regs()
        {
            std::fill(std::begin(gpr), std::end(gpr), no_node);
            std::fill(std::begin(xmm), std::end(xmm), no_node);
        }
    };
    struct Write {
        std::uint32_t slot = 0; // of the frame
        Loc from;
    };
    // A way out of the instructions' code: the frame written as the
    // baseline has it before the instruction at `pc`, then on in the
    // baseline's code there. Or (`resume`) the engine's step for the
    // instruction and back, the registers that held values kept across it.
    //
    // Inside a callee built in, `frames` names the frames to be made: the
    // function's own first (as it stands at the call), then each callee's,
    // the last one the frame the instruction is in. `pc` and `operands`
    // are the function's own frame's.
    struct Exit {
        struct Frame {
            std::uint32_t inlined = no_inline;
            std::uint32_t pc = 0;
            std::uint32_t operands = 0;
        };
        Label label;
        std::uint32_t pc = 0;
        std::uint32_t operands = 0;
        std::vector<Write> writes;
        std::vector<Frame> frames;
        std::uint8_t flag = ExitLeft; // what the instruction is marked with
        // Out of a getter built in for a read, which is made anew: where
        // the getter's own instruction is marked, the read being only one
        // that was left inside.
        std::uint8_t* inside = nullptr;
        char const* what = ""; // the node that leaves by it (for SASHFOLD_OPT_TRACE)
        bool resume = false;
        Label back;
        std::vector<Loc> kept; // (each a register, its node the value)
        // … and what the step left on the frame's operands read into a
        // register (none: -1), from the frame's slot `result_slot`.
        int result = -1;
        std::uint32_t result_slot = 0;
        // … as it is, as an int32's 32 bits, or as a double in a
        // floating-point register (an answer that is neither goes on in
        // the baseline's code after the instruction, which is marked).
        enum class Result : std::uint8_t { Boxed, Int32, Double } result_kind = Result::Boxed;
    };
    struct Stub {
        Label label;
        std::vector<Move> moves;
        BlockId to = no_block;
    };

    static std::uint8_t number(Reg r) { return static_cast<std::uint8_t>(r); }
    static std::uint8_t number(Xmm x) { return static_cast<std::uint8_t>(x); }
    Node const& at(NodeId id) const { return m_graph[id]; }
    bool is_constant(NodeId id) const { return at(id).op == Op::Constant; }
    bool is_double(NodeId id) const { return at(id).rep == Rep::Float64; }
    bool dry() const { return m_known == nullptr; }
    bool fused_compare(NodeId id) const { return m_fused[id] && (at(id).op == Op::Int32Compare || at(id).op == Op::Float64Compare); }
    // The function is not this compiler's after all (SASHFOLD_OPT_TRACE
    // says at which line of this file that was found out).
    void fail(std::source_location const& where = std::source_location::current())
    {
        if (!m_failed)
            m_failed_at = where.line();
        m_failed = true;
    }

    // ---- slots
    // A value is read from its slot, or will be: it needs one, written
    // where the value is made.
    void need_slot(NodeId id, bool at_definition = true)
    {
        m_found.slot[id] = true;
        if (at_definition)
            m_found.at_definition[id] = true;
        if (!dry() && (m_slot[id] < 0 || (at_definition && !m_known->at_definition[id])))
            fail(); // (the two writings did not agree)
    }
    std::uint32_t slot_of(NodeId id) const { return dry() || m_slot[id] < 0 ? id : static_cast<std::uint32_t>(m_slot[id]); }
    Mem slot_mem(std::uint32_t slot) const { return Mem::at(Reg::rsp, shadow_space + 8 * static_cast<std::int32_t>(dry() ? 0 : slot)); }
    bool stored_at_definition(NodeId id) const { return !dry() && m_slot[id] >= 0 && m_known->at_definition[id]; }
    void store_to_slot(NodeId id)
    {
        if (m_reg[id] < 0)
            return;
        if (is_double(id))
            a.movsd(slot_mem(slot_of(id)), static_cast<Xmm>(m_reg[id]));
        else
            a.mov(slot_mem(slot_of(id)), static_cast<Reg>(m_reg[id]));
    }

    // ---- registers
    void place(NodeId id, Reg r)
    {
        m_regs.gpr[number(r)] = id;
        m_reg[id] = static_cast<std::int8_t>(number(r));
        m_locked_gpr |= 1u << number(r);
    }
    void place(NodeId id, Xmm x)
    {
        m_regs.xmm[number(x)] = id;
        m_reg[id] = static_cast<std::int8_t>(number(x));
        m_locked_xmm |= 1u << number(x);
    }
    void lose(NodeId id)
    {
        if (m_reg[id] < 0)
            return;
        if (is_double(id))
            m_regs.xmm[m_reg[id]] = no_node;
        else
            m_regs.gpr[m_reg[id]] = no_node;
        m_reg[id] = -1;
    }
    // The registers as `regs` has them, in place of the ones at hand.
    void take_up(Regs const& regs)
    {
        for (NodeId const id : m_regs.gpr) {
            if (id != no_node)
                m_reg[id] = -1;
        }
        for (NodeId const id : m_regs.xmm) {
            if (id != no_node)
                m_reg[id] = -1;
        }
        m_regs = regs;
        for (std::uint8_t r = 0; r < 16; ++r) {
            if (m_regs.gpr[r] != no_node)
                m_reg[m_regs.gpr[r]] = static_cast<std::int8_t>(r);
            if (m_regs.xmm[r] != no_node)
                m_reg[m_regs.xmm[r]] = static_cast<std::int8_t>(r);
        }
    }
    // A general register nothing is in: a free one, or the one whose value
    // is used again latest (which is read back from its slot then).
    Reg take_gpr()
    {
        for (Reg const r : value_gprs) {
            if (m_regs.gpr[number(r)] == no_node && (m_locked_gpr & (1u << number(r))) == 0) {
                m_locked_gpr |= 1u << number(r);
                return r;
            }
        }
        std::optional<Reg> victim;
        for (Reg const r : value_gprs) {
            if ((m_locked_gpr & (1u << number(r))) != 0)
                continue;
            if (!victim || m_last[m_regs.gpr[number(r)]] > m_last[m_regs.gpr[number(*victim)]])
                victim = r;
        }
        if (!victim) {
            fail();
            return value_gprs[0];
        }
        NodeId const held = m_regs.gpr[number(*victim)];
        need_slot(held);
        lose(held);
        m_locked_gpr |= 1u << number(*victim);
        return *victim;
    }
    Xmm take_xmm()
    {
        for (std::uint8_t x = 0; x < value_xmms; ++x) {
            if (m_regs.xmm[x] == no_node && (m_locked_xmm & (1u << x)) == 0) {
                m_locked_xmm |= 1u << x;
                return static_cast<Xmm>(x);
            }
        }
        int victim = -1;
        for (std::uint8_t x = 0; x < value_xmms; ++x) {
            if ((m_locked_xmm & (1u << x)) != 0)
                continue;
            if (victim < 0 || m_last[m_regs.xmm[x]] > m_last[m_regs.xmm[victim]])
                victim = x;
        }
        if (victim < 0) {
            fail();
            return Xmm::xmm0;
        }
        NodeId const held = m_regs.xmm[victim];
        need_slot(held);
        lose(held);
        m_locked_xmm |= 1u << victim;
        return static_cast<Xmm>(victim);
    }
    // A value that is no constant, in its register (read back from its
    // slot when it has none), kept there for the node being written.
    Reg gpr_of(NodeId id)
    {
        if (m_reg[id] < 0) {
            Reg const r = take_gpr();
            need_slot(id);
            if (at(id).rep == Rep::Int32)
                a.mov32(r, slot_mem(slot_of(id)));
            else
                a.mov(r, slot_mem(slot_of(id)));
            place(id, r);
        }
        m_locked_gpr |= 1u << m_reg[id];
        return static_cast<Reg>(m_reg[id]);
    }
    Xmm xmm_of(NodeId id)
    {
        if (m_reg[id] < 0) {
            Xmm const x = take_xmm();
            need_slot(id);
            a.movsd(x, slot_mem(slot_of(id)));
            place(id, x);
        }
        m_locked_xmm |= 1u << m_reg[id];
        return static_cast<Xmm>(m_reg[id]);
    }
    // The registers of values not used after the node at hand given up.
    void release_dead()
    {
        for (std::uint8_t r = 0; r < 16; ++r) {
            if (NodeId const id = m_regs.gpr[r]; id != no_node && m_last[id] <= m_now) {
                lose(id);
                m_locked_gpr &= ~(1u << r);
            }
            if (NodeId const id = m_regs.xmm[r]; id != no_node && m_last[id] <= m_now) {
                lose(id);
                m_locked_xmm &= ~(1u << r);
            }
        }
    }
    // The register the node's own value is made in: `like`'s, when that
    // value ends here, else any. It may be the register of an input that
    // ends here: the code for a node reads its inputs before it writes
    // this, or writes it last.
    Reg out_gpr(NodeId id, NodeId like = no_node)
    {
        int const hint = like != no_node && !is_constant(like) && !is_double(like) ? m_reg[like] : -1;
        release_dead();
        Reg r = Reg::rax;
        if (hint >= 0 && m_regs.gpr[hint] == no_node && (m_locked_gpr & (1u << hint)) == 0)
            r = static_cast<Reg>(hint);
        else
            r = take_gpr();
        place(id, r);
        return r;
    }
    Xmm out_xmm(NodeId id, NodeId like = no_node)
    {
        int const hint = like != no_node && !is_constant(like) && is_double(like) ? m_reg[like] : -1;
        release_dead();
        Xmm x = Xmm::xmm0;
        if (hint >= 0 && m_regs.xmm[hint] == no_node && (m_locked_xmm & (1u << hint)) == 0)
            x = static_cast<Xmm>(hint);
        else
            x = take_xmm();
        place(id, x);
        return x;
    }

    // ---- constants
    // A constant as a value in `into` (whatever way the node holds it).
    void constant_tagged(Reg into, Node const& node)
    {
        if (node.source != nullptr) {
            a.mov_imm64(into, reinterpret_cast<std::uint64_t>(node.source));
            if (node.source32) {
                a.mov32(into, Mem::at(into));
                a.or_(into, tag_reg);
            } else {
                a.mov(into, Mem::at(into));
            }
            return;
        }
        std::uint64_t bits = node.bits;
        if (node.rep == Rep::Int32) {
            bits = Value::NumberTag | (node.bits & 0xFFFFFFFFu);
        } else if (node.rep == Rep::Float64) {
            double held = 0;
            std::memcpy(&held, &node.bits, sizeof held);
            bits = Value::number(held).bits();
        }
        if ((bits & Value::NumberTag) == Value::NumberTag) {
            a.mov32(into, static_cast<std::uint32_t>(bits));
            a.or_(into, tag_reg);
        } else if (bits <= 0xFFFFFFFFu) {
            a.mov32(into, static_cast<std::uint32_t>(bits));
        } else {
            a.mov_imm64(into, bits);
        }
    }
    void constant_int32(Reg into, Node const& node)
    {
        if (node.source != nullptr) {
            a.mov_imm64(into, reinterpret_cast<std::uint64_t>(node.source));
            a.mov32(into, Mem::at(into));
        } else {
            a.mov32(into, static_cast<std::uint32_t>(node.bits));
        }
    }
    // (rax is used.)
    void constant_double(Xmm into, Node const& node)
    {
        if (node.source != nullptr) {
            bool const integer = node.source32 || static_cast<Value const*>(node.source)->is_int32();
            a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(node.source));
            if (integer) {
                a.mov32(Reg::rax, Mem::at(Reg::rax));
                a.xorpd(into, into);
                a.cvtsi2sd(into, Reg::rax);
            } else {
                a.mov(Reg::rax, Mem::at(Reg::rax));
                a.lea(Reg::rax, Mem::at_index(Reg::rax, tag_reg, 1));
                a.movq(into, Reg::rax);
            }
            return;
        }
        if (node.bits == 0) {
            a.xorpd(into, into);
            return;
        }
        a.mov_imm64(Reg::rax, node.bits);
        a.movq(into, Reg::rax);
    }
    // An int32 a 32-bit instruction can take as its immediate.
    bool immediate(NodeId id) const { return is_constant(id) && at(id).rep == Rep::Int32 && at(id).source == nullptr; }
    // An operand in a register: a value's own, a constant's one taken for
    // the node being written.
    Reg int32_in_reg(NodeId id)
    {
        if (!is_constant(id))
            return gpr_of(id);
        Reg const r = take_gpr();
        constant_int32(r, at(id));
        return r;
    }
    Xmm double_in_reg(NodeId id)
    {
        if (!is_constant(id))
            return xmm_of(id);
        Xmm const x = take_xmm();
        constant_double(x, at(id));
        return x;
    }
    // Any value as the engine boxes it: in its own register when it is
    // held that way, else made in rax (rdx and the spare double are used).
    Reg tagged_any(NodeId id)
    {
        Node const& node = at(id);
        if (node.op == Op::Constant) {
            constant_tagged(Reg::rax, node);
            return Reg::rax;
        }
        switch (node.rep) {
        case Rep::Int32:
            a.mov32(Reg::rax, gpr_of(id));
            a.or_(Reg::rax, tag_reg);
            return Reg::rax;
        case Rep::Float64:
            box_number(xmm_of(id), scratch_xmm);
            return Reg::rax;
        default:
            return gpr_of(id);
        }
    }

    // ---- ways out
    Loc where(NodeId id)
    {
        Loc loc;
        loc.node = id;
        if (is_constant(id)) {
            loc.kind = Loc::Constant;
        } else if (m_reg[id] >= 0) {
            loc.kind = is_double(id) ? Loc::Xmm : Loc::Gpr;
            loc.reg = static_cast<std::uint8_t>(m_reg[id]);
        } else {
            need_slot(id);
            loc.kind = Loc::Slot;
            loc.slot = slot_of(id);
        }
        return loc;
    }
    Exit made_exit(std::uint32_t state)
    {
        Exit exit;
        exit.label = a.label();
        if (state == no_state) {
            fail();
            return exit;
        }
        // Each frame's values where that frame keeps them: a callee's
        // above the function's own, where its frame would lie.
        for (std::uint32_t s = state; s != no_state; s = m_graph.states[s].parent) {
            FrameState const& frame = m_graph.states[s];
            std::uint32_t const base = frame.inlined == no_inline ? 0u : m_graph.inlines[frame.inlined].base;
            for (std::uint32_t i = 0; i < frame.locals + frame.operands; ++i) {
                NodeId const value = m_graph.state_values[frame.first + i];
                if (value != no_node)
                    exit.writes.push_back(Write { base + i, where(value) });
            }
            exit.frames.insert(exit.frames.begin(), Exit::Frame { frame.inlined, frame.pc, frame.operands });
        }
        if (exit.frames.empty() || exit.frames.front().inlined != no_inline) {
            fail();
            return exit;
        }
        exit.pc = exit.frames.front().pc;
        exit.operands = exit.frames.front().operands;
        if (Node const& node = at(m_emitting); node.inlined != exit.frames.back().inlined && node.inlined != no_inline) {
            if (CodeBlock const& getter = code_of(node); getter.exit_flags && node.pc < getter.code.size())
                exit.inside = &getter.exit_flags[node.pc];
        }
        if (exit.frames.size() > 1 && (m_helpers.inline_frame == nullptr || !m_layout.scopes))
            fail();
        return exit;
    }
    // The code a node's instruction is of, and its sites: the function's
    // own, or those of the callee it was built in from.
    CodeBlock const& code_of(Node const& node) const { return node.inlined == no_inline ? m_block : *m_graph.inlines[node.inlined].callee; }
    FeedbackVector* sites_of(Node const& node) const { return node.inlined == no_inline ? m_feedback : m_graph.inlines[node.inlined].callee->feedback.get(); }
    // A place under the stack pointer for a built-in's common case to
    // read its operands from and write its answer to.
    Mem area(std::uint32_t index) const { return Mem::at(Reg::rsp, shadow_space + 8 * static_cast<std::int32_t>(m_area + index)); }
    // The way out for a check of the node at hand, as the registers stand.
    Label exit_for(Node const& node)
    {
        m_exits.push_back(made_exit(node.state));
        m_exits.back().what = op_name(node.op);
        return m_exits.back().label;
    }
    void write_frame(Exit const& exit);
    void leave_callee(Exit const& exit, bool trace);
    // The way round for an instruction of the node at hand that the
    // engine's step makes: the frame as before the instruction, every
    // register that holds a value used later kept across it.
    //
    // In a callee built in there is no frame for the step to run on: the
    // way round is a way out, which makes the frame and does not come back.
    Exit resumed(Node const& node)
    {
        Exit slow = made_exit(node.state);
        slow.back = a.label();
        if (slow.frames.size() > 1 || node.inlined != no_inline)
            return slow;
        slow.resume = true;
        for (std::uint8_t r = 0; r < 16; ++r) {
            for (NodeId const held : { m_regs.gpr[r], m_regs.xmm[r] }) {
                if (held == no_node || m_last[held] <= m_now)
                    continue;
                need_slot(held, false);
                Loc loc;
                loc.kind = is_double(held) ? Loc::Xmm : Loc::Gpr;
                loc.reg = r;
                loc.slot = slot_of(held);
                loc.node = held;
                slow.kept.push_back(loc);
            }
        }
        return slow;
    }
    // rax-free test that `value` is no description waiting to be made (a
    // lazy property's mark), else to `out`; rdx is used.
    void require_made_value(Reg value, Label out)
    {
        Label const made = a.label();
        a.lea(Reg::rdx, Mem::at(tag_reg, 1));
        a.test(value, Reg::rdx);
        a.j(Cond::NotEqual, made);
        a.mov(Reg::rdx, value);
        a.and_(Reg::rdx, static_cast<std::int32_t>(Value::OtherTag));
        a.j(Cond::Equal, made);
        a.cmp(value, 0xf);
        a.j(Cond::Above, out);
        a.bind(made);
    }
    bool embeddable(PropertyEntry const& entry) const
    {
        if (entry.shape == nullptr || entry.shape->is_dictionary())
            return false;
        if (entry.kind == CacheKind::OwnData)
            return true;
        return entry.kind == CacheKind::ProtoData && entry.other != nullptr && m_layout.prototype_epoch != nullptr;
    }
    // The value an answer names, of the object in `object` (whose shape
    // has been found to be the answer's), in `value`; an inherited one
    // whose prototypes have changed since goes to `stale`. rdx is used.
    void read_answer(PropertyEntry const& entry, Reg object, Reg value, Label stale)
    {
        m_embedded.push_back(entry.shape);
        auto const where_kept = static_cast<std::int32_t>(8 * entry.slot);
        if (entry.kind == CacheKind::OwnData) {
            a.mov(value, Mem::at(object, m_layout.object_slots));
            a.mov(value, Mem::at(value, where_kept));
            return;
        }
        m_embedded.push_back(entry.other);
        a.mov_imm64(Reg::rdx, reinterpret_cast<std::uint64_t>(m_layout.prototype_epoch));
        a.mov32(Reg::rdx, Mem::at(Reg::rdx));
        a.cmp32(Reg::rdx, static_cast<std::int32_t>(entry.stamp));
        a.j(Cond::NotEqual, stale);
        a.mov_imm64(value, reinterpret_cast<std::uint64_t>(entry.other));
        a.mov(value, Mem::at(value, m_layout.object_slots));
        a.mov(value, Mem::at(value, where_kept));
    }
    void load_named(NodeId id, Node const& node);
    void load_named_one(NodeId id, Node const& node);
    // The place (in rdx, used) of a dictionary's table (the shape in
    // `shape`, used) still holding `name` as a data property at the slot
    // the site's answer (rax) names, else out. `spare` is used.
    void require_place(Reg shape, Reg spare, JsString const* name, Label out)
    {
        constexpr auto entry_slot = static_cast<std::int32_t>(offsetof(PropertyEntry, slot));
        constexpr auto entry_version = static_cast<std::int32_t>(offsetof(PropertyEntry, version));
        a.mov(shape, Mem::at(shape, m_layout.shape_table));
        a.mov32(Reg::rdx, Mem::at(Reg::rax, entry_version));
        a.lea(Reg::rdx, Mem::at_index(Reg::rdx, Reg::rdx, 2));
        a.mov(spare, Mem::at(shape, m_layout.table_entries_begin));
        a.lea(spare, Mem::at_index(spare, Reg::rdx, 8));
        a.cmp(spare, Mem::at(shape, m_layout.table_entries_end));
        a.j(Cond::AboveOrEqual, out);
        a.cmp8(Mem::at(spare, m_layout.entry_key_kind), m_layout.key_kind_atom);
        a.j(Cond::NotEqual, out);
        a.mov_imm64(Reg::rdx, reinterpret_cast<std::uint64_t>(name));
        a.cmp(Reg::rdx, Mem::at(spare, m_layout.entry_key_cell));
        a.j(Cond::NotEqual, out);
        a.cmp8(Mem::at(spare, m_layout.entry_accessor), 0);
        a.j(Cond::NotEqual, out);
        a.mov32(Reg::rdx, Mem::at(spare, m_layout.entry_slot));
        a.cmp32(Reg::rdx, Mem::at(Reg::rax, entry_slot));
        a.j(Cond::NotEqual, out);
    }
    void load_element(NodeId id, Node const& node);
    void store_element(Node const& node);
    void string_equal(NodeId id, Node const& node);
    // rdx the address a typed array's bytes begin at, for the view in
    // `object` of the type `type` and the index in `index` inside it;
    // else on to `slow`. rax and `spare` are used.
    void typed_place(Reg object, Reg index, Reg spare, std::uint8_t type, Label slow)
    {
        auto const size = static_cast<std::int32_t>(element_size(static_cast<ElementType>(type)));
        require_object(object, Reg::rax, slow);
        a.cmp8(Mem::at(object, m_layout.object_class), m_layout.class_typed_array);
        a.j(Cond::NotEqual, slow);
        a.cmp8(Mem::at(object, m_layout.typed_type), type);
        a.j(Cond::NotEqual, slow);
        // Inside the view's fixed count (a negative index is a large one),
        // and the whole view inside what the buffer has now: a view whose
        // buffer has shrunk under its end is out of bounds at every index,
        // the ones still inside the buffer too.
        a.mov(Reg::rax, Mem::at(object, m_layout.typed_fixed_length));
        a.cmp(index, Reg::rax);
        a.j(Cond::AboveOrEqual, slow);
        a.mov(spare, Mem::at(object, m_layout.typed_buffer));
        a.mov(Reg::rdx, Mem::at(object, m_layout.typed_offset));
        a.lea(Reg::rax, Mem::at_index(Reg::rdx, Reg::rax, static_cast<std::uint8_t>(size), 0));
        a.cmp(Reg::rax, Mem::at(spare, m_layout.buffer_length));
        a.j(Cond::Above, slow);
        a.mov(spare, Mem::at(spare, m_layout.buffer_data));
        a.add(Reg::rdx, spare);
    }
    void load_global(NodeId id, Node const& node);

    // ---- blocks and the ways between them
    std::vector<NodeId> phis_of(BlockId b) const
    {
        std::vector<NodeId> phis;
        for (NodeId const id : m_graph.blocks[b].nodes) {
            if (at(id).op != Op::Phi)
                break;
            phis.push_back(id);
        }
        return phis;
    }
    BlockId next_reached(BlockId b) const
    {
        for (BlockId next = b + 1; next < m_graph.blocks.size(); ++next) {
            if (m_graph.blocks[next].reached)
                return next;
        }
        return no_block;
    }
    // The moves a way from the block at hand into `to` makes before it
    // gets there (`occurrence`: which of this block's ways into it). The
    // first way in decides where the block finds its values.
    std::vector<Move> edge(BlockId from, BlockId to, std::uint32_t occurrence);
    void emit_moves(std::vector<Move> moves);
    void emit_move(Move const& move);
    void begin(BlockId b);
    void emit(BlockId b, NodeId id);
    void jump(BlockId b);
    void branch(BlockId b, Node const& node);
    void finish(BlockId b, Node const& node);
    void truth_branch(Reg r, bool when_true, Label target, Label exit);
    void double_truth_branch(Xmm x, bool when_true, Label target);
    void arithmetic(NodeId id, Node const& node);
    void compare(NodeId id, Node const& node);
    // A comparison's operands in registers (a constant's one taken for the
    // node, unless the compare takes it as its immediate).
    struct Operands {
        Reg l = Reg::rax;
        Reg r = Reg::rax;
        Xmm lx = Xmm::xmm0;
        Xmm rx = Xmm::xmm0;
    };
    Operands compare_operands(Node const& node);
    // A comparison's flags set and the condition that holds when it is
    // true; for doubles `equality` says the answer is in zero and parity.
    struct Flags {
        Cond condition = Cond::Equal;
        bool doubles = false;
        bool equality = false;
        bool negated = false;
    };
    Flags compare_flags(Node const& node, Operands const& operands);
    void jump_on(Flags const& flags, bool when_true, Label target);
    // What a test of a constant answers; none for one the code cannot say.
    static std::optional<bool> constant_test(Node const& node, Test test);

    Graph const& m_graph;
    Code const& m_baseline;
    Spills const* m_known; // null: the first writing
    Spills m_found;
    std::vector<std::uint32_t> m_pos;
    std::vector<std::uint32_t> m_last;
    std::vector<std::uint32_t> m_uses;
    std::vector<bool> m_fused;
    std::vector<std::uint32_t> m_start; // by block
    std::vector<std::uint32_t> m_end;
    std::vector<std::int32_t> m_slot;
    std::vector<std::int8_t> m_reg;
    std::vector<BlockId> m_entered_at; // by pc: the block entered from the table there
    std::uint32_t m_room = 0; // the slots' bytes
    std::uint32_t m_area = 0; // the first slot past the values' own: a common case's operands
    Label m_trampoline;
    Regs m_regs;
    std::uint32_t m_locked_gpr = 0;
    std::uint32_t m_locked_xmm = 0;
    std::uint32_t m_now = 0;
    NodeId m_emitting = 0; // the node whose code is being written
    std::vector<std::optional<Regs>> m_entry;
    std::vector<Label> m_block_label;
    std::vector<Label> m_enter;
    std::vector<Exit> m_exits;
    std::vector<Stub> m_stubs;
    std::vector<std::function<void()>> m_late;
    std::vector<std::uint64_t> m_exit_counts;
    std::vector<std::string> m_exit_names;
    std::vector<Cell*> m_embedded;
    bool m_walk_kept = false; // the cells a plain array's walk rests on are among them
    Label m_exit_common;
    Label m_return_tail;
    std::uint32_t m_body_start = 0;
    std::uint32_t m_body_end = 0;
    // Where each node's code begins (offsets, with the instruction it was
    // made for; the top bit for one left to the baseline), for the perf map.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> m_starts;
    // Where each node's code begins (kept for SASHFOLD_JIT_DUMP alone).
    std::vector<std::pair<std::uint32_t, NodeId>> m_node_starts;
    bool m_failed = false;
    std::uint32_t m_failed_at = 0;
};

bool GraphWriter::prepare()
{
    if (!pushes() || m_helpers.ret == nullptr || !has_call_entry() || !m_layout.arguments || m_layout.budget == nullptr)
        return false;
    std::size_t const count = m_graph.nodes.size();
    std::size_t const blocks = m_graph.blocks.size();
    m_pos.assign(count, never);
    m_last.assign(count, 0);
    m_uses.assign(count, 0);
    m_fused.assign(count, false);
    m_reg.assign(count, -1);
    m_slot.assign(count, -1);
    m_start.assign(blocks, 0);
    m_end.assign(blocks, 0);
    m_entry.resize(blocks);
    m_entered_at.assign(m_count, no_block);
    std::uint32_t pos = 1;
    for (BlockId b = 0; b < blocks; ++b) {
        Block const& block = m_graph.blocks[b];
        if (!block.reached)
            continue;
        if (block.nodes.empty() || (!block.inner && block.pc >= m_count) || (block.inner && block.from_frame))
            return false;
        if (!block.inner && (block.from_frame || block.pc == 0))
            m_entered_at[block.pc] = b;
        m_start[b] = pos;
        for (NodeId const id : block.nodes)
            m_pos[id] = pos++;
        m_end[b] = pos - 1;
    }
    if (m_graph.blocks.empty() || !m_graph.blocks[0].reached || m_graph.blocks[0].pc != 0)
        return false;
    bool sound = true;
    auto const counted = [&](NodeId value) {
        if (value == no_node)
            return;
        if (m_pos[value] == never)
            sound = false;
        else
            ++m_uses[value];
    };
    auto const each_use = [&](auto const& f) {
        for (BlockId b = 0; b < blocks; ++b) {
            Block const& block = m_graph.blocks[b];
            if (!block.reached)
                continue;
            for (NodeId const id : block.nodes) {
                Node const& node = at(id);
                if (node.op == Op::Phi) {
                    if (node.count != block.predecessors.size()) {
                        sound = false;
                        continue;
                    }
                    for (std::uint32_t i = 0; i < node.count; ++i)
                        f(id, m_graph.phi_inputs[node.first + i], m_end[block.predecessors[i]]);
                    continue;
                }
                for (NodeId const input : node.inputs)
                    f(id, input, m_pos[id]);
                // (The frame it leaves with, and the frames below that one
                // when it is inside a callee built in.)
                for (std::uint32_t at_state = node.state; at_state != no_state; at_state = m_graph.states[at_state].parent) {
                    FrameState const& state = m_graph.states[at_state];
                    for (std::uint32_t i = 0; i < state.locals + state.operands; ++i)
                        f(id, m_graph.state_values[state.first + i], m_pos[id]);
                }
            }
        }
    };
    each_use([&](NodeId, NodeId value, std::uint32_t) { counted(value); });
    if (!sound)
        return false;
    // A comparison only the jump that ends its block reads is made by that
    // jump, as one compare and one conditional jump; a `!` between them
    // turns the jump round.
    for (BlockId b = 0; b < blocks; ++b) {
        Block const& block = m_graph.blocks[b];
        if (!block.reached)
            continue;
        Node const& last = at(block.nodes.back());
        if (last.op != Op::Branch || static_cast<Test>(last.aux & 0x7F) != Test::Truthy)
            continue;
        NodeId value = last.inputs[0];
        auto const own = [&](NodeId id) { return id != no_node && at(id).block == b && m_uses[id] == 1; };
        if (own(value) && at(value).op == Op::BoolNot) {
            m_fused[value] = true;
            value = at(value).inputs[0];
        }
        if (own(value) && (at(value).op == Op::Int32Compare || at(value).op == Op::Float64Compare))
            m_fused[value] = true;
    }
    for (std::size_t id = 0; id < count; ++id)
        m_last[id] = m_pos[id] == never ? 0 : m_pos[id];
    each_use([&](NodeId user, NodeId value, std::uint32_t where_used) {
        if (value == no_node)
            return;
        // (What a comparison made by the jump reads is read at the jump.)
        if (m_fused[user])
            where_used = m_end[at(user).block];
        m_last[value] = std::max(m_last[value], where_used);
    });
    // A value made before a loop and used in it is used every time round:
    // until the loop's last jump back.
    struct Loop {
        std::uint32_t start = 0;
        std::uint32_t end = 0;
    };
    std::vector<Loop> loops;
    for (BlockId b = 0; b < blocks; ++b) {
        Block const& block = m_graph.blocks[b];
        if (!block.reached || !block.loop_header)
            continue;
        std::uint32_t end = 0;
        for (BlockId const from : block.predecessors) {
            if (from >= b && m_graph.blocks[from].reached)
                end = std::max(end, m_end[from]);
        }
        if (end != 0)
            loops.push_back(Loop { m_start[b], end });
    }
    for (bool changed = !loops.empty(); changed;) {
        changed = false;
        for (std::size_t id = 0; id < count; ++id) {
            if (m_pos[id] == never)
                continue;
            for (Loop const& loop : loops) {
                if (m_pos[id] < loop.start && m_last[id] >= loop.start && m_last[id] < loop.end) {
                    m_last[id] = loop.end;
                    changed = true;
                }
            }
        }
    }
    if (dry())
        return true;
    // Slots: each kept value its own from where it is made to its last
    // use, one slot serving values whose spans do not meet.
    std::vector<NodeId> kept;
    for (std::size_t id = 0; id < count; ++id) {
        if (m_known->slot[id] && m_pos[id] != never)
            kept.push_back(static_cast<NodeId>(id));
    }
    std::sort(kept.begin(), kept.end(), [&](NodeId x, NodeId y) { return m_pos[x] < m_pos[y]; });
    std::vector<std::pair<std::uint32_t, std::int32_t>> live; // (last use, slot)
    std::vector<std::int32_t> spare;
    std::int32_t slots = 0;
    for (NodeId const id : kept) {
        for (std::size_t i = 0; i < live.size();) {
            if (live[i].first < m_pos[id]) {
                spare.push_back(live[i].second);
                live[i] = live.back();
                live.pop_back();
            } else {
                ++i;
            }
        }
        std::int32_t slot = slots;
        if (spare.empty()) {
            ++slots;
        } else {
            slot = spare.back();
            spare.pop_back();
        }
        m_slot[id] = slot;
        live.emplace_back(m_last[id], slot);
    }
    if (slots > 4096)
        return false;
    // Above the values' slots, room for the operands and the answer of a
    // built-in's common case, when one is called.
    m_area = static_cast<std::uint32_t>(slots);
    for (Node const& node : m_graph.nodes) {
        if (node.op == Op::CallQuick) {
            slots += 4;
            break;
        }
    }
    m_room = static_cast<std::uint32_t>((slots * 8 + 15) & ~15);
    return true;
}

void GraphWriter::body()
{
    // A function whose body is built in is named by its code's address:
    // kept alive, so that no other body comes to lie there.
    for (InlinedCall const& in : m_graph.inlines) {
        if (in.target != nullptr)
            m_embedded.push_back(const_cast<Cell*>(static_cast<Cell const*>(in.target)));
    }
    m_body_start = static_cast<std::uint32_t>(a.size());
    for (BlockId b = 0; b < m_graph.blocks.size() && !m_failed; ++b) {
        Block const& block = m_graph.blocks[b];
        if (!block.reached)
            continue;
        begin(b);
        for (std::size_t i = 0; i < block.nodes.size() && !m_failed; ++i) {
            m_now = m_pos[block.nodes[i]];
            m_emitting = block.nodes[i];
            emit(b, block.nodes[i]);
            m_locked_gpr = 0;
            m_locked_xmm = 0;
        }
    }
    // (Nothing runs past the last block.)
    a.jmp(m_body_dispatch);
    m_body_end = static_cast<std::uint32_t>(a.size());
    for (std::size_t i = 0; i < m_late.size(); ++i)
        m_late[i]();
    mark("edges");
    for (std::size_t i = 0; i < m_stubs.size(); ++i) {
        a.bind(m_stubs[i].label);
        emit_moves(m_stubs[i].moves);
        a.jmp(m_block_label[m_stubs[i].to]);
    }
    std::uint32_t generic = 0;
    for (Block const& block : m_graph.blocks) {
        if (!block.reached)
            continue;
        for (NodeId const id : block.nodes)
            generic += at(id).op == Op::Generic ? 1 : 0;
    }
    m_inline = m_count > generic ? m_count - generic : 0;
}

void GraphWriter::begin(BlockId b)
{
    Block const& block = m_graph.blocks[b];
    m_locked_gpr = 0;
    m_locked_xmm = 0;
    m_now = m_start[b];
    if (block.from_frame || b == 0) {
        take_up(Regs {});
    } else if (m_entry[b]) {
        take_up(*m_entry[b]);
    } else {
        fail();
        return;
    }
    a.bind(m_block_label[b]);
    // (A loop's entry from the baseline's code is no instruction's place:
    // a template inside this code that jumps to the loop's head goes by
    // the frame's pc to the baseline's code, as before there were entries.)
    if (block.from_frame && !block.entry && !a.bound(m_at[block.pc]))
        a.bind(m_at[block.pc]);
    // What the way in left in a register and this block has no use for.
    for (std::uint8_t r = 0; r < 16; ++r) {
        if (NodeId const id = m_regs.gpr[r]; id != no_node && m_last[id] < m_start[b])
            lose(id);
        if (NodeId const id = m_regs.xmm[r]; id != no_node && m_last[id] < m_start[b])
            lose(id);
    }
    // A phi that is read back from its slot later is written there now.
    for (NodeId const phi : phis_of(b)) {
        if (stored_at_definition(phi))
            store_to_slot(phi);
    }
}

std::vector<GraphWriter::Move> GraphWriter::edge(BlockId from, BlockId to, std::uint32_t occurrence)
{
    std::vector<Move> moves;
    Block const& target = m_graph.blocks[to];
    if (target.from_frame)
        return moves; // (the builder stored everything before the block's end)
    // Which of the target's ways in this is.
    std::uint32_t index = never;
    for (std::uint32_t i = 0, seen = 0; i < target.predecessors.size(); ++i) {
        if (target.predecessors[i] != from)
            continue;
        if (seen++ == occurrence) {
            index = i;
            break;
        }
    }
    if (index == never) {
        fail();
        return moves;
    }
    std::vector<NodeId> const phis = phis_of(to);
    auto const input_of = [&](NodeId phi) {
        Node const& node = at(phi);
        NodeId const input = index < node.count ? m_graph.phi_inputs[node.first + index] : no_node;
        if (input == no_node || !same_bits(at(input).rep, node.rep))
            fail();
        return input;
    };
    if (!m_entry[to]) {
        // The first way in: the registers as they are, less what the block
        // has no use for; each phi in its input's register when that value
        // ends here, else in a free one, else in its slot.
        Regs want = m_regs;
        for (std::uint8_t r = 0; r < 16; ++r) {
            if (want.gpr[r] != no_node && m_last[want.gpr[r]] < m_start[to])
                want.gpr[r] = no_node;
            if (want.xmm[r] != no_node && m_last[want.xmm[r]] < m_start[to])
                want.xmm[r] = no_node;
        }
        std::vector<bool> settled(phis.size(), false);
        for (std::size_t i = 0; i < phis.size() && !m_failed; ++i) {
            NodeId const input = input_of(phis[i]);
            if (m_failed || is_constant(input) || m_reg[input] < 0)
                continue;
            NodeId* const held = is_double(input) ? want.xmm : want.gpr;
            if (held[m_reg[input]] == no_node) {
                held[m_reg[input]] = phis[i];
                settled[i] = true;
            }
        }
        for (std::size_t i = 0; i < phis.size() && !m_failed; ++i) {
            if (settled[i])
                continue;
            NodeId const phi = phis[i];
            NodeId const input = input_of(phi);
            if (m_failed)
                break;
            Move move;
            move.from = where(input);
            move.to.node = phi;
            bool found = false;
            if (is_double(phi)) {
                for (std::uint8_t x = 0; x < value_xmms && !found; ++x) {
                    if (want.xmm[x] == no_node) {
                        want.xmm[x] = phi;
                        move.to.kind = Loc::Xmm;
                        move.to.reg = x;
                        found = true;
                    }
                }
            } else {
                for (Reg const r : value_gprs) {
                    if (want.gpr[number(r)] == no_node) {
                        want.gpr[number(r)] = phi;
                        move.to.kind = Loc::Gpr;
                        move.to.reg = number(r);
                        found = true;
                        break;
                    }
                }
            }
            if (!found) {
                need_slot(phi, false);
                move.to.kind = Loc::Slot;
                move.to.slot = slot_of(phi);
            }
            moves.push_back(move);
        }
        m_entry[to] = want;
        return moves;
    }
    // A later way in (a loop's jump back among them): every value where
    // the first one left it.
    Regs const& want = *m_entry[to];
    std::vector<bool> in_register(phis.size(), false);
    auto const phi_index = [&](NodeId id) {
        for (std::size_t i = 0; i < phis.size(); ++i) {
            if (phis[i] == id)
                return static_cast<int>(i);
        }
        return -1;
    };
    auto const wanted = [&](NodeId value, Loc::Kind kind, std::uint8_t which) {
        if (value == no_node || m_failed)
            return;
        Move move;
        move.to.kind = kind;
        move.to.reg = which;
        move.to.node = value;
        NodeId source = value;
        if (int const phi = phi_index(value); phi >= 0) {
            in_register[static_cast<std::size_t>(phi)] = true;
            source = input_of(value);
            if (m_failed)
                return;
        }
        move.from = where(source);
        if (!(move.from == move.to))
            moves.push_back(move);
    };
    for (std::uint8_t r = 0; r < 16; ++r) {
        wanted(want.gpr[r], Loc::Gpr, r);
        wanted(want.xmm[r], Loc::Xmm, r);
    }
    for (std::size_t i = 0; i < phis.size() && !m_failed; ++i) {
        if (in_register[i])
            continue;
        NodeId const input = input_of(phis[i]);
        if (m_failed)
            break;
        need_slot(phis[i], false);
        Move move;
        move.to.kind = Loc::Slot;
        move.to.slot = slot_of(phis[i]);
        move.to.node = phis[i];
        move.from = where(input);
        if (!(move.from == move.to))
            moves.push_back(move);
    }
    return moves;
}

void GraphWriter::emit_move(Move const& move)
{
    Node const& value = at(move.from.node);
    bool const doubles = value.rep == Rep::Float64;
    Mem const to_slot = slot_mem(move.to.slot);
    Mem const from_slot = slot_mem(move.from.slot);
    switch (move.to.kind) {
    case Loc::Gpr: {
        Reg const to = static_cast<Reg>(move.to.reg);
        switch (move.from.kind) {
        case Loc::Gpr:
            a.mov(to, static_cast<Reg>(move.from.reg));
            break;
        case Loc::Slot:
            a.mov(to, from_slot);
            break;
        case Loc::Constant:
            if (value.rep == Rep::Int32)
                constant_int32(to, value);
            else
                constant_tagged(to, value);
            break;
        case Loc::Scratch:
            a.mov(to, Reg::rax);
            break;
        default:
            fail();
            break;
        }
        break;
    }
    case Loc::Xmm: {
        Xmm const to = static_cast<Xmm>(move.to.reg);
        switch (move.from.kind) {
        case Loc::Xmm:
            a.movsd(to, static_cast<Xmm>(move.from.reg));
            break;
        case Loc::Slot:
            a.movsd(to, from_slot);
            break;
        case Loc::Constant:
            constant_double(to, value);
            break;
        case Loc::Scratch:
            a.movsd(to, scratch_xmm);
            break;
        default:
            fail();
            break;
        }
        break;
    }
    case Loc::Slot:
        switch (move.from.kind) {
        case Loc::Gpr:
            a.mov(to_slot, static_cast<Reg>(move.from.reg));
            break;
        case Loc::Xmm:
            a.movsd(to_slot, static_cast<Xmm>(move.from.reg));
            break;
        case Loc::Slot:
            a.mov(Reg::rdx, from_slot);
            a.mov(to_slot, Reg::rdx);
            break;
        case Loc::Constant:
            if (doubles) {
                constant_double(scratch_xmm, value);
                a.movsd(to_slot, scratch_xmm);
            } else {
                if (value.rep == Rep::Int32)
                    constant_int32(Reg::rdx, value);
                else
                    constant_tagged(Reg::rdx, value);
                a.mov(to_slot, Reg::rdx);
            }
            break;
        case Loc::Scratch:
            if (doubles)
                a.movsd(to_slot, scratch_xmm);
            else
                a.mov(to_slot, Reg::rax);
            break;
        }
        break;
    default:
        fail();
        break;
    }
}

void GraphWriter::emit_moves(std::vector<Move> moves)
{
    // All at once, as far as the values go: a move is made when nothing
    // still to be moved reads the place it writes; a ring of them is
    // turned through a spare register. The constants last (they read
    // nothing, and making one uses the spare registers).
    std::vector<Move> constants;
    std::erase_if(moves, [&](Move const& move) {
        if (move.from.kind != Loc::Constant)
            return false;
        constants.push_back(move);
        return true;
    });
    while (!moves.empty() && !m_failed) {
        bool made = false;
        for (std::size_t i = 0; i < moves.size();) {
            bool read = false;
            for (std::size_t j = 0; j < moves.size() && !read; ++j)
                read = j != i && moves[j].from == moves[i].to;
            if (read) {
                ++i;
                continue;
            }
            emit_move(moves[i]);
            moves.erase(moves.begin() + static_cast<std::ptrdiff_t>(i));
            made = true;
        }
        if (made)
            continue;
        // Every place written is still read: the first one's value kept
        // aside, and read from there by the moves that wanted it. Which
        // spare register it is kept in goes by the value that lies there
        // now, the one those moves read: a slot is given to one value
        // after another, and the value about to be written to it may be
        // a double where the one lying in it is not.
        Loc const place = moves.front().to;
        NodeId lying = no_node;
        for (Move const& move : moves) {
            if (move.from == place) {
                lying = move.from.node;
                break;
            }
        }
        if (lying == no_node) {
            fail();
            return;
        }
        bool const doubles = at(lying).rep == Rep::Float64;
        Move aside;
        aside.from = place;
        aside.from.node = lying;
        aside.to.kind = doubles ? Loc::Xmm : Loc::Gpr;
        aside.to.reg = doubles ? number(scratch_xmm) : number(Reg::rax);
        aside.to.node = lying;
        emit_move(aside);
        bool turned = false;
        for (Move& move : moves) {
            if (move.from == place) {
                move.from.kind = Loc::Scratch;
                turned = true;
            }
        }
        if (!turned) {
            fail();
            return;
        }
    }
    for (Move const& move : constants)
        emit_move(move);
}

void GraphWriter::truth_branch(Reg r, bool when_true, Label target, Label exit)
{
    // The booleans and the int32s here; the rest after the instructions.
    Label const on = a.label();
    Label const truthy = when_true ? target : on;
    Label const falsy = when_true ? on : target;
    Label const other = a.label();
    a.cmp(r, static_cast<std::int32_t>(Value::ValueTrue));
    a.j(Cond::Equal, truthy);
    a.cmp(r, static_cast<std::int32_t>(Value::ValueFalse));
    a.j(Cond::Equal, falsy);
    a.cmp(r, tag_reg);
    a.j(Cond::Below, other);
    a.test32(r, r);
    a.j(when_true ? Cond::NotEqual : Cond::Equal, target);
    a.bind(on);
    m_late.push_back([this, r, truthy, falsy, other, exit] {
        a.bind(other);
        // null and undefined, which differ in the undefined tag alone.
        Label const not_a_number = a.label();
        a.mov(Reg::rdx, r);
        a.and_(Reg::rdx, ~static_cast<std::int32_t>(Value::UndefinedTag));
        a.cmp(Reg::rdx, static_cast<std::int32_t>(Value::ValueNull));
        a.j(Cond::Equal, falsy);
        a.test(r, tag_reg);
        a.j(Cond::Equal, not_a_number);
        // A double: false when it is zero (its bits but the sign all
        // clear) or a NaN (past the infinities with the sign shifted out).
        a.lea(Reg::rdx, Mem::at_index(r, tag_reg, 1));
        a.shl(Reg::rdx, 1);
        a.j(Cond::Equal, falsy);
        a.mov_imm64(Reg::rax, 0xFFE0000000000000ull);
        a.cmp(Reg::rdx, Reg::rax);
        a.j(Cond::Above, falsy);
        a.jmp(truthy);
        a.bind(not_a_number);
        // An object: true, but for the one that stands for undefined.
        // Strings and the rest are the baseline's.
        require_object(r, Reg::rdx, exit);
        a.cmp8(Mem::at(r, m_layout.object_html_dda), 0);
        a.j(Cond::NotEqual, exit);
        a.jmp(truthy);
    });
}

void GraphWriter::double_truth_branch(Xmm x, bool when_true, Label target)
{
    // False when it is zero (of either sign) or a NaN.
    a.xorpd(scratch_xmm, scratch_xmm);
    a.ucomisd(x, scratch_xmm);
    if (when_true) {
        Label const skip = a.label();
        a.j(Cond::Parity, skip);
        a.j(Cond::NotEqual, target);
        a.bind(skip);
    } else {
        a.j(Cond::Parity, target);
        a.j(Cond::Equal, target);
    }
}

GraphWriter::Flags GraphWriter::compare_flags(Node const& node, Operands const& operands)
{
    auto const op = static_cast<BinaryOp>(node.aux);
    Flags flags;
    flags.doubles = node.op == Op::Float64Compare;
    flags.equality = op == BinaryOp::Equal || op == BinaryOp::NotEqual || op == BinaryOp::StrictEqual || op == BinaryOp::StrictNotEqual;
    flags.negated = op == BinaryOp::NotEqual || op == BinaryOp::StrictNotEqual;
    bool swapped = false;
    switch (op) {
    case BinaryOp::Less:
        flags.condition = flags.doubles ? Cond::Above : Cond::Less;
        swapped = flags.doubles;
        break;
    case BinaryOp::LessEqual:
        flags.condition = flags.doubles ? Cond::AboveOrEqual : Cond::LessOrEqual;
        swapped = flags.doubles;
        break;
    case BinaryOp::Greater:
        flags.condition = flags.doubles ? Cond::Above : Cond::Greater;
        break;
    case BinaryOp::GreaterEqual:
        flags.condition = flags.doubles ? Cond::AboveOrEqual : Cond::GreaterOrEqual;
        break;
    default:
        flags.condition = flags.negated ? Cond::NotEqual : Cond::Equal;
        break;
    }
    if (flags.doubles) {
        if (swapped)
            a.ucomisd(operands.rx, operands.lx);
        else
            a.ucomisd(operands.lx, operands.rx);
        return flags;
    }
    if (immediate(node.inputs[1]))
        a.cmp32(operands.l, static_cast<std::int32_t>(at(node.inputs[1]).bits));
    else
        a.cmp32(operands.l, operands.r);
    return flags;
}

GraphWriter::Operands GraphWriter::compare_operands(Node const& node)
{
    Operands operands;
    if (node.op == Op::Float64Compare) {
        operands.lx = double_in_reg(node.inputs[0]);
        operands.rx = double_in_reg(node.inputs[1]);
        return operands;
    }
    operands.l = int32_in_reg(node.inputs[0]);
    if (!immediate(node.inputs[1]))
        operands.r = int32_in_reg(node.inputs[1]);
    return operands;
}

std::optional<bool> GraphWriter::constant_test(Node const& node, Test test)
{
    if (node.rep == Rep::Float64) {
        double held = 0;
        std::memcpy(&held, &node.bits, sizeof held);
        return test == Test::Truthy && held != 0 && held == held;
    }
    std::uint64_t const bits = node.rep == Rep::Int32 ? Value::NumberTag | (node.bits & 0xFFFFFFFFu) : node.bits;
    Value value;
    std::memcpy(static_cast<void*>(&value), &bits, sizeof value);
    switch (test) {
    case Test::Truthy:
        if (value.is_number())
            return value.as_number() != 0 && value.as_number() == value.as_number();
        if (bits == Value::ValueTrue)
            return true;
        if (bits == Value::ValueFalse || value.is_nullish())
            return false;
        return std::nullopt;
    case Test::Nullish:
        return value.is_nullish();
    case Test::Undefined:
        return bits == Value::ValueUndefined;
    case Test::Empty:
        return bits == Value::ValueEmpty;
    }
    return std::nullopt;
}

void GraphWriter::jump_on(Flags const& flags, bool when_true, Label target)
{
    if (flags.doubles && flags.equality) {
        // Equal: neither a NaN (parity) and the same.
        if (when_true != flags.negated) {
            Label const skip = a.label();
            a.j(Cond::Parity, skip);
            a.j(Cond::Equal, target);
            a.bind(skip);
        } else {
            a.j(Cond::Parity, target);
            a.j(Cond::NotEqual, target);
        }
        return;
    }
    a.j(when_true ? flags.condition : inverse(flags.condition), target);
}

void GraphWriter::compare(NodeId id, Node const& node)
{
    Operands const operands = compare_operands(node);
    Flags const flags = compare_flags(node, operands);
    // (The flags stand while the register is chosen: nothing is written.)
    Reg const out = out_gpr(id);
    if (flags.doubles && flags.equality) {
        Label const done = a.label();
        a.mov32(Reg::rax, static_cast<std::uint32_t>(flags.negated ? Value::ValueTrue : Value::ValueFalse));
        a.j(Cond::Parity, done);
        a.j(Cond::NotEqual, done);
        a.mov32(Reg::rax, static_cast<std::uint32_t>(flags.negated ? Value::ValueFalse : Value::ValueTrue));
        a.bind(done);
    } else {
        a.set(flags.condition, Reg::rax);
        a.movzx8(Reg::rax, Reg::rax);
        a.or_(Reg::rax, static_cast<std::int32_t>(Value::ValueFalse));
    }
    a.mov(out, Reg::rax);
}

void GraphWriter::arithmetic(NodeId id, Node const& node)
{
    switch (node.op) {
    case Op::Int32Add:
    case Op::Int32Sub: {
        // Made in rax, so that the operands stand when the answer is no
        // int32 and the way out writes them to the frame.
        Reg const l = int32_in_reg(node.inputs[0]);
        bool const direct = immediate(node.inputs[1]);
        Reg const r = direct ? Reg::rax : int32_in_reg(node.inputs[1]);
        Label const exit = exit_for(node);
        Reg const out = out_gpr(id, node.inputs[0]);
        a.mov32(Reg::rax, l);
        if (direct) {
            auto const value = static_cast<std::int32_t>(at(node.inputs[1]).bits);
            if (node.op == Op::Int32Add)
                a.add32(Reg::rax, value);
            else
                a.sub32(Reg::rax, value);
        } else if (node.op == Op::Int32Add) {
            a.add32(Reg::rax, r);
        } else {
            a.sub32(Reg::rax, r);
        }
        a.j(Cond::Overflow, exit);
        a.mov32(out, Reg::rax);
        break;
    }
    case Op::Int32Mul: {
        Reg const l = int32_in_reg(node.inputs[0]);
        Reg const r = int32_in_reg(node.inputs[1]);
        Label const exit = exit_for(node);
        Reg const out = out_gpr(id, node.inputs[0]);
        // A zero product with a negative factor is −0, a double.
        Label const done = a.label();
        a.mov32(Reg::rax, l);
        a.imul32(Reg::rax, r);
        a.j(Cond::Overflow, exit);
        a.test32(Reg::rax, Reg::rax);
        a.j(Cond::NotEqual, done);
        a.mov32(Reg::rdx, l);
        a.or32(Reg::rdx, r);
        a.j(Cond::Sign, exit);
        a.bind(done);
        a.mov32(out, Reg::rax);
        break;
    }
    case Op::Int32And:
    case Op::Int32Or:
    case Op::Int32Xor: {
        Reg const l = int32_in_reg(node.inputs[0]);
        Reg const r = int32_in_reg(node.inputs[1]);
        Reg const out = out_gpr(id, node.inputs[0]);
        Reg other = r;
        if (out == r)
            other = l; // (either order gives the same)
        else if (out != l)
            a.mov32(out, l);
        if (node.op == Op::Int32And)
            a.and32(out, other);
        else if (node.op == Op::Int32Or)
            a.or32(out, other);
        else
            a.xor32(out, other);
        break;
    }
    case Op::Int32Shl:
    case Op::Int32Sar:
    case Op::Int32Shr: {
        Reg const l = int32_in_reg(node.inputs[0]);
        Reg const out = out_gpr(id, node.inputs[0]);
        auto const count = static_cast<std::uint8_t>(node.bits & 31);
        if (out != l)
            a.mov32(out, l);
        if (count != 0) {
            if (node.op == Op::Int32Shl)
                a.shl32(out, count);
            else if (node.op == Op::Int32Sar)
                a.sar32(out, count);
            else
                a.shr32(out, count);
        }
        break;
    }
    default: {
        Xmm const l = double_in_reg(node.inputs[0]);
        Xmm const r = double_in_reg(node.inputs[1]);
        Xmm const out = out_xmm(id, node.inputs[0]);
        bool const either_order = node.op == Op::Float64Add || node.op == Op::Float64Mul;
        auto const apply = [&](Xmm to, Xmm with) {
            if (node.op == Op::Float64Add)
                a.addsd(to, with);
            else if (node.op == Op::Float64Sub)
                a.subsd(to, with);
            else if (node.op == Op::Float64Mul)
                a.mulsd(to, with);
            else
                a.divsd(to, with);
        };
        if (out == l) {
            apply(out, r);
        } else if (out == r && either_order) {
            apply(out, l);
        } else if (out == r) {
            a.movsd(scratch_xmm, l);
            apply(scratch_xmm, r);
            a.movsd(out, scratch_xmm);
        } else {
            a.movsd(out, l);
            apply(out, r);
        }
        break;
    }
    }
}

void GraphWriter::jump(BlockId b)
{
    Block const& block = m_graph.blocks[b];
    if (block.successors.size() != 1) {
        fail();
        return;
    }
    BlockId const to = block.successors[0];
    emit_moves(edge(b, to, 0));
    if (to != next_reached(b))
        a.jmp(m_block_label[to]);
}

void GraphWriter::branch(BlockId b, Node const& node)
{
    Block const& block = m_graph.blocks[b];
    if (block.successors.empty() || block.successors.size() > 2) {
        fail();
        return;
    }
    BlockId const taken = block.successors[0];
    BlockId const next = block.successors.size() > 1 ? block.successors[1] : no_block;
    auto const test = static_cast<Test>(node.aux & 0x7F);
    // The jump is taken when the test holds, or (bit 7) when it does not.
    bool when = (node.aux & 0x80) == 0;
    // What is tested, in its register, before the ways on are settled
    // (they go by the registers as the jump finds them).
    NodeId value = node.inputs[0];
    while (m_fused[value] && at(value).op == Op::BoolNot) {
        when = !when;
        value = at(value).inputs[0];
    }
    Node const& tested = at(value);
    enum class How { Never, Always, Compared, Boolean, Int32, Double, Tagged, Nullish, Undefined, Empty } how = How::Tagged;
    Reg r = Reg::rax;
    Xmm x = Xmm::xmm0;
    Flags flags;
    Label exit;
    if (!fused_compare(value) && tested.op != Op::Constant && tested.rep == Rep::None) {
        fail();
        return;
    }
    if (fused_compare(value)) {
        how = How::Compared;
    } else if (tested.op == Op::Constant) {
        // Known as the code is written.
        std::optional<bool> const holds = constant_test(tested, test);
        if (!holds) {
            fail();
            return;
        }
        how = *holds ? How::Always : How::Never;
    } else if (test != Test::Truthy) {
        if (tested.rep != Rep::Tagged) {
            how = How::Never; // a number or a boolean is none of these
        } else {
            how = test == Test::Nullish ? How::Nullish : test == Test::Undefined ? How::Undefined : How::Empty;
            r = gpr_of(value);
        }
    } else if (tested.rep == Rep::Float64) {
        how = How::Double;
        x = xmm_of(value);
    } else {
        how = tested.rep == Rep::Bool ? How::Boolean : tested.rep == Rep::Int32 ? How::Int32 : How::Tagged;
        r = gpr_of(value);
        if (how == How::Tagged)
            exit = exit_for(node);
    }
    // (A comparison's operands in their registers now; the compare itself
    // after the ways on are settled, the last thing before the jump.)
    Operands operands;
    if (how == How::Compared)
        operands = compare_operands(tested);
    if (m_failed)
        return;
    std::vector<Move> const moves = edge(b, taken, 0);
    Label target = m_block_label[taken];
    if (!moves.empty()) {
        Stub stub;
        stub.label = a.label();
        stub.moves = moves;
        stub.to = taken;
        target = stub.label;
        m_stubs.push_back(std::move(stub));
    }
    if (how == How::Never)
        when = !when, how = How::Always;
    switch (how) {
    case How::Always:
        if (when)
            a.jmp(target);
        break;
    case How::Compared:
        flags = compare_flags(tested, operands);
        jump_on(flags, when, target);
        break;
    case How::Boolean:
        a.cmp(r, static_cast<std::int32_t>(Value::ValueTrue));
        a.j(when ? Cond::Equal : Cond::NotEqual, target);
        break;
    case How::Int32:
        a.test32(r, r);
        a.j(when ? Cond::NotEqual : Cond::Equal, target);
        break;
    case How::Double:
        double_truth_branch(x, when, target);
        break;
    case How::Tagged:
        truth_branch(r, when, target, exit);
        break;
    case How::Nullish:
        a.mov(Reg::rax, r);
        a.and_(Reg::rax, ~static_cast<std::int32_t>(Value::UndefinedTag));
        a.cmp(Reg::rax, static_cast<std::int32_t>(Value::ValueNull));
        a.j(when ? Cond::Equal : Cond::NotEqual, target);
        break;
    case How::Undefined:
        a.cmp(r, static_cast<std::int32_t>(Value::ValueUndefined));
        a.j(when ? Cond::Equal : Cond::NotEqual, target);
        break;
    case How::Empty:
        a.test(r, r);
        a.j(when ? Cond::Equal : Cond::NotEqual, target);
        break;
    case How::Never:
        break;
    }
    if (next == no_block)
        return;
    emit_moves(edge(b, next, next == taken ? 1 : 0));
    if (next != next_reached(b))
        a.jmp(m_block_label[next]);
}

void GraphWriter::finish(BlockId b, Node const& node)
{
    // The value boxed in rax. A frame this run of the code called itself
    // is taken down here; any other returns as the baseline's does.
    Reg const value = tagged_any(node.inputs[0]);
    if (value != Reg::rax)
        a.mov(Reg::rax, value);
    static_cast<void>(b);
    Label const other = a.label();
    a.mov(Reg::rdx, Mem::at(frame_reg, m_layout.frame_native_token));
    a.cmp(Reg::rdx, Mem::at(Reg::rbp, token_slot));
    a.j(Cond::NotEqual, other);
    a.mov_imm64(Reg::r8, reinterpret_cast<std::uint64_t>(m_layout.self));
    a.sub32(Mem::at(Reg::r8, m_layout.self_call_depth), 1);
    a.mov(Reg::rdx, Mem::at(frame_reg, m_layout.frame_caller_realm));
    a.mov(Mem::at(Reg::r8, m_layout.self_realm), Reg::rdx);
    a.mov(Reg::rdx, Mem::at(frame_reg, m_layout.frame_caller_script_realm));
    a.mov(Mem::at(Reg::r8, m_layout.self_script_realm), Reg::rdx);
    a.add(Mem::at(interpreter_reg, m_layout.stacks_depth), -1);
    a.mov(frame_reg, Mem::at(frame_reg, m_layout.frame_below));
    a.mov(registers_reg, Mem::at(frame_reg, m_layout.frame_registers));
    a.jmp(m_return_tail);
    auto const depth = static_cast<std::uint32_t>(node.bits);
    std::uint32_t const pc = node.pc;
    if (depth == 0) {
        fail();
        return;
    }
    m_late.push_back([this, other, depth, pc] {
        a.bind(other);
        a.mov(reg(m_block.register_count + depth - 1), Reg::rax);
        a.lea(top_reg, reg(m_block.register_count + depth));
        a.mov32(Mem::at(frame_reg, m_layout.frame_pc), pc + 1);
        a.mov(Mem::at(frame_reg, m_layout.frame_stack_top), top_reg);
        a.mov(arg0, interpreter_reg);
        a.mov(arg1, frame_reg);
        a.mov(arg2, Mem::at(Reg::rbp, next_slot));
        a.call(m_ret);
        a.jmp(m_body_left);
    });
}

void GraphWriter::emit(BlockId b, NodeId id)
{
    Node const& node = at(id);
    Block const& block = m_graph.blocks[b];
    bool const last = block.nodes.back() == id;
    if (node.op != Op::Constant && node.op != Op::Phi && node.inlined == no_inline && node.pc < m_count)
        m_starts.emplace_back(static_cast<std::uint32_t>(a.size()), node.pc | (node.op == Op::Generic ? 0x80000000u : 0u));
    m_node_starts.emplace_back(static_cast<std::uint32_t>(a.size()), id);
    switch (node.op) {
    case Op::Constant:
    case Op::Phi:
        return;
    case Op::Argument: {
        // The call's argument, or undefined past the last.
        if (node.bits >= (1u << 24)) {
            fail();
            return;
        }
        Reg const out = out_gpr(id);
        Label const done = a.label();
        a.mov32(out, static_cast<std::uint32_t>(Value::ValueUndefined));
        a.mov(Reg::rdx, Mem::at(frame_reg, m_layout.frame_incoming_size));
        a.cmp(Reg::rdx, static_cast<std::int32_t>(node.bits));
        a.j(Cond::BelowOrEqual, done);
        a.mov(Reg::rdx, Mem::at(frame_reg, m_layout.frame_incoming_data));
        a.mov(out, Mem::at(Reg::rdx, 8 * static_cast<std::int32_t>(node.bits)));
        a.bind(done);
        break;
    }
    case Op::FrameSlot: {
        Reg const out = out_gpr(id);
        a.mov(out, reg(static_cast<std::uint32_t>(node.bits)));
        break;
    }
    case Op::StoreFrameSlot: {
        Reg const value = tagged_any(node.inputs[0]);
        a.mov(reg(static_cast<std::uint32_t>(node.bits)), value);
        return;
    }
    case Op::CheckInt32: {
        if (is_constant(node.inputs[0]) || at(node.inputs[0]).rep != Rep::Tagged) {
            fail();
            return;
        }
        Reg const in = gpr_of(node.inputs[0]);
        Label const exit = exit_for(node);
        a.cmp(in, tag_reg);
        a.j(Cond::Below, exit);
        Reg const out = out_gpr(id, node.inputs[0]);
        a.mov32(out, in);
        break;
    }
    case Op::CheckNumber: {
        if (is_constant(node.inputs[0]) || at(node.inputs[0]).rep != Rep::Tagged) {
            fail();
            return;
        }
        Reg const in = gpr_of(node.inputs[0]);
        Label const exit = exit_for(node);
        Xmm const out = out_xmm(id);
        Label const is_int = a.label();
        Label const done = a.label();
        a.cmp(in, tag_reg);
        a.j(Cond::AboveOrEqual, is_int);
        a.test(in, tag_reg);
        a.j(Cond::Equal, exit);
        a.lea(Reg::rax, Mem::at_index(in, tag_reg, 1));
        a.movq(out, Reg::rax);
        a.jmp(done);
        a.bind(is_int);
        a.xorpd(out, out);
        a.cvtsi2sd(out, in);
        a.bind(done);
        break;
    }
    case Op::CheckNotHole: {
        if (is_constant(node.inputs[0]) || at(node.inputs[0]).rep != Rep::Tagged) {
            fail();
            return;
        }
        Reg const in = gpr_of(node.inputs[0]);
        Label const exit = exit_for(node);
        a.test(in, in);
        a.j(Cond::Equal, exit);
        return;
    }
    case Op::Float64ToInt32: {
        // Its 32 bits when it is an int32's worth (and not −0, which is a
        // double); else out.
        if (is_constant(node.inputs[0]) || !is_double(node.inputs[0])) {
            fail();
            return;
        }
        Xmm const in = xmm_of(node.inputs[0]);
        Label const exit = exit_for(node);
        Reg const out = out_gpr(id);
        Label const whole = a.label();
        a.cvttsd2si(Reg::rax, in);
        a.xorpd(scratch_xmm, scratch_xmm);
        a.cvtsi2sd(scratch_xmm, Reg::rax);
        a.ucomisd(scratch_xmm, in);
        a.j(Cond::NotEqual, exit);
        a.j(Cond::Parity, exit);
        a.test32(Reg::rax, Reg::rax);
        a.j(Cond::NotEqual, whole);
        a.movq(Reg::rdx, in);
        a.test(Reg::rdx, Reg::rdx);
        a.j(Cond::NotEqual, exit);
        a.bind(whole);
        a.mov32(out, Reg::rax);
        break;
    }
    case Op::Float64Truncate: {
        // The double cut to its integer, as a bit operator takes it
        // (ToInt32, §7.1.6): the integer's low 32 bits, which is that
        // for every double the processor can make a 64-bit integer of (a
        // uint32 past the int32s among them: a hash's running value).
        // One too far from zero for that, or no number, leaves, and
        // marks the instruction as one that had such an operand.
        if (is_constant(node.inputs[0]) || !is_double(node.inputs[0])) {
            fail();
            return;
        }
        Xmm const in = xmm_of(node.inputs[0]);
        Exit wide = made_exit(node.state);
        wide.flag = ExitLeft | ExitWide;
        Label const exit = wide.label;
        m_exits.push_back(std::move(wide));
        Reg const out = out_gpr(id);
        a.cvttsd2si64(Reg::rax, in);
        a.mov_imm64(Reg::rdx, 0x8000000000000000ull);
        a.cmp(Reg::rax, Reg::rdx);
        a.j(Cond::Equal, exit);
        a.mov32(out, Reg::rax);
        break;
    }
    case Op::Int32ToFloat64: {
        Reg const in = int32_in_reg(node.inputs[0]);
        Xmm const out = out_xmm(id);
        a.xorpd(out, out);
        a.cvtsi2sd(out, in);
        break;
    }
    case Op::Uint32ToFloat64: {
        Reg const in = int32_in_reg(node.inputs[0]);
        Xmm const out = out_xmm(id);
        a.mov32(Reg::rax, in);
        a.xorpd(out, out);
        a.cvtsi2sd64(out, Reg::rax);
        break;
    }
    case Op::TagInt32: {
        Reg const in = int32_in_reg(node.inputs[0]);
        Reg const out = out_gpr(id, node.inputs[0]);
        if (out != in)
            a.mov32(out, in);
        a.or_(out, tag_reg);
        break;
    }
    case Op::TagFloat64: {
        Xmm const in = double_in_reg(node.inputs[0]);
        Reg const out = out_gpr(id);
        box_number(in, scratch_xmm);
        a.mov(out, Reg::rax);
        break;
    }
    case Op::TagBool: {
        if (is_constant(node.inputs[0])) {
            fail();
            return;
        }
        Reg const in = gpr_of(node.inputs[0]);
        Reg const out = out_gpr(id, node.inputs[0]);
        if (out != in)
            a.mov(out, in);
        break;
    }
    case Op::ToBool: {
        Node const& value = at(node.inputs[0]);
        if (value.op == Op::Constant) {
            fail();
            return;
        }
        Label const truthy = a.label();
        Label const done = a.label();
        if (value.rep == Rep::Float64) {
            Xmm const in = xmm_of(node.inputs[0]);
            double_truth_branch(in, true, truthy);
        } else {
            Reg const in = gpr_of(node.inputs[0]);
            if (value.rep == Rep::Int32) {
                a.test32(in, in);
                a.j(Cond::NotEqual, truthy);
            } else if (value.rep == Rep::Bool) {
                a.cmp(in, static_cast<std::int32_t>(Value::ValueTrue));
                a.j(Cond::Equal, truthy);
            } else {
                Label const exit = exit_for(node);
                truth_branch(in, true, truthy, exit);
            }
        }
        // (Made in rax: the register chosen may be the operand's own.)
        Reg const out = out_gpr(id);
        a.mov32(Reg::rax, static_cast<std::uint32_t>(Value::ValueFalse));
        a.jmp(done);
        a.bind(truthy);
        a.mov32(Reg::rax, static_cast<std::uint32_t>(Value::ValueTrue));
        a.bind(done);
        a.mov(out, Reg::rax);
        break;
    }
    case Op::BoolNot: {
        if (m_fused[id])
            return;
        if (is_constant(node.inputs[0]) || at(node.inputs[0]).rep != Rep::Bool) {
            fail();
            return;
        }
        Reg const in = gpr_of(node.inputs[0]);
        Reg const out = out_gpr(id, node.inputs[0]);
        // (true and false differ in their lowest bit alone.)
        a.mov32(Reg::rax, 1u);
        if (out != in)
            a.mov(out, in);
        a.xor_(out, Reg::rax);
        break;
    }
    case Op::Int32Mod: {
        if (at(node.inputs[0]).rep != Rep::Int32 || at(node.inputs[1]).rep != Rep::Int32) {
            fail();
            return;
        }
        Reg const l = int32_in_reg(node.inputs[0]);
        Reg const r = int32_in_reg(node.inputs[1]);
        Label const exit = exit_for(node);
        Label const fine = a.label();
        // (A divisor above zero: the division neither traps nor overflows.)
        a.test32(r, r);
        a.j(Cond::LessOrEqual, exit);
        a.mov32(Reg::rax, l);
        a.cdq();
        a.idiv32(r);
        // Zero from a dividend below zero is minus zero: no int32.
        a.test32(Reg::rdx, Reg::rdx);
        a.j(Cond::NotEqual, fine);
        a.test32(l, l);
        a.j(Cond::Sign, exit);
        a.bind(fine);
        Reg const out = out_gpr(id);
        a.mov32(out, Reg::rdx);
        break;
    }
    case Op::Int32Add:
    case Op::Int32Sub:
    case Op::Int32Mul:
    case Op::Int32And:
    case Op::Int32Or:
    case Op::Int32Xor:
    case Op::Int32Shl:
    case Op::Int32Sar:
    case Op::Int32Shr:
    case Op::Float64Add:
    case Op::Float64Sub:
    case Op::Float64Mul:
    case Op::Float64Div:
        arithmetic(id, node);
        break;
    case Op::Int32Compare:
    case Op::Float64Compare:
        if (m_fused[id])
            return;
        compare(id, node);
        break;
    case Op::This: {
        // The frame's own; one kept in the function's environment, and a
        // derived constructor's before super(), are the baseline's.
        Label const exit = exit_for(node);
        Reg const out = out_gpr(id);
        a.mov(Reg::rax, Mem::at(frame_reg, m_layout.frame_function_env));
        a.test(Reg::rax, Reg::rax);
        a.j(Cond::NotEqual, exit);
        a.mov(Reg::rax, Mem::at(frame_reg, m_layout.frame_this));
        a.test(Reg::rax, Reg::rax);
        a.j(Cond::Equal, exit);
        a.mov(out, Reg::rax);
        break;
    }
    case Op::LoadScoped: {
        // A binding of an environment out from this one, read as the
        // baseline reads it; its dead zone and a missing environment leave.
        if (!m_layout.scopes) {
            fail();
            return;
        }
        auto const hops = static_cast<std::uint32_t>(node.bits >> 24);
        auto const slot = static_cast<std::uint32_t>(node.bits & 0xFFFFFFu);
        Label const exit = exit_for(node);
        Reg const out = out_gpr(id);
        std::int32_t const where_kept = static_cast<std::int32_t>(slot) * m_layout.binding_size;
        if (node.inputs[0] != no_node) {
            // (Counted from a function's scope: a callee built in.)
            if (is_constant(node.inputs[0]) || at(node.inputs[0]).rep != Rep::Tagged) {
                fail();
                return;
            }
            a.mov(Reg::rax, Mem::at(gpr_of(node.inputs[0]), m_layout.function_scope));
        } else {
            a.mov(Reg::rax, Mem::at(frame_reg, m_layout.frame_envs_base));
            a.mov32(Reg::rdx, Mem::at(frame_reg, m_layout.frame_envs_size));
            a.mov(Reg::rax, Mem::at_index(Reg::rax, Reg::rdx, 8, -8));
        }
        for (std::uint32_t i = 0; i < hops; ++i) {
            a.test(Reg::rax, Reg::rax);
            a.j(Cond::Equal, exit);
            a.mov(Reg::rax, Mem::at(Reg::rax, m_layout.env_outer));
        }
        a.test(Reg::rax, Reg::rax);
        a.j(Cond::Equal, exit);
        a.mov(Reg::rdx, Mem::at(Reg::rax, m_layout.env_bindings_end));
        a.mov(Reg::rax, Mem::at(Reg::rax, m_layout.env_bindings_begin));
        a.sub(Reg::rdx, Reg::rax);
        a.cmp(Reg::rdx, static_cast<std::int32_t>((slot + 1) * static_cast<std::uint32_t>(m_layout.binding_size)));
        a.j(Cond::Below, exit);
        a.cmp8(Mem::at(Reg::rax, where_kept + m_layout.binding_initialized), 0);
        a.j(Cond::Equal, exit);
        a.mov(out, Mem::at(Reg::rax, where_kept + m_layout.binding_value));
        break;
    }
    case Op::StoreScoped: {
        // The binding LoadScoped reads, written: one in its dead zone,
        // a constant and a missing environment leave (the baseline's
        // step throws what they throw).
        if (!m_layout.scopes || is_constant(node.inputs[1]) || at(node.inputs[1]).rep != Rep::Tagged) {
            fail();
            return;
        }
        auto const hops = static_cast<std::uint32_t>(node.bits >> 24);
        auto const slot = static_cast<std::uint32_t>(node.bits & 0xFFFFFFu);
        Label const exit = exit_for(node);
        Reg const value = gpr_of(node.inputs[1]);
        std::int32_t const where_kept = static_cast<std::int32_t>(slot) * m_layout.binding_size;
        if (node.inputs[0] != no_node) {
            if (is_constant(node.inputs[0]) || at(node.inputs[0]).rep != Rep::Tagged) {
                fail();
                return;
            }
            a.mov(Reg::rax, Mem::at(gpr_of(node.inputs[0]), m_layout.function_scope));
        } else {
            a.mov(Reg::rax, Mem::at(frame_reg, m_layout.frame_envs_base));
            a.mov32(Reg::rdx, Mem::at(frame_reg, m_layout.frame_envs_size));
            a.mov(Reg::rax, Mem::at_index(Reg::rax, Reg::rdx, 8, -8));
        }
        for (std::uint32_t i = 0; i < hops; ++i) {
            a.test(Reg::rax, Reg::rax);
            a.j(Cond::Equal, exit);
            a.mov(Reg::rax, Mem::at(Reg::rax, m_layout.env_outer));
        }
        a.test(Reg::rax, Reg::rax);
        a.j(Cond::Equal, exit);
        a.mov(Reg::rdx, Mem::at(Reg::rax, m_layout.env_bindings_end));
        a.mov(Reg::rax, Mem::at(Reg::rax, m_layout.env_bindings_begin));
        a.sub(Reg::rdx, Reg::rax);
        a.cmp(Reg::rdx, static_cast<std::int32_t>((slot + 1) * static_cast<std::uint32_t>(m_layout.binding_size)));
        a.j(Cond::Below, exit);
        a.cmp8(Mem::at(Reg::rax, where_kept + m_layout.binding_initialized), 0);
        a.j(Cond::Equal, exit);
        a.cmp8(Mem::at(Reg::rax, where_kept + m_layout.binding_mutable), 0);
        a.j(Cond::Equal, exit);
        a.mov(Mem::at(Reg::rax, where_kept + m_layout.binding_value), value);
        return;
    }
    case Op::CheckCallee: {
        // The callee still a function of that body, of this realm.
        if (is_constant(node.inputs[0]) || at(node.inputs[0]).rep != Rep::Tagged || !m_layout.pushes || !m_layout.lookups || node.source == nullptr) {
            fail();
            return;
        }
        Label const exit = exit_for(node);
        if (node.aux == 0) {
            Reg const f = gpr_of(node.inputs[0]);
            Label const same_realm = a.label();
            require_object(f, Reg::rax, exit);
            a.cmp8(Mem::at(f, m_layout.object_class), m_layout.class_function);
            a.j(Cond::NotEqual, exit);
            a.cmp8(Mem::at(f, m_layout.function_script), 0);
            a.j(Cond::Equal, exit);
            a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(node.source));
            a.cmp(Reg::rax, Mem::at(f, m_layout.function_compiled));
            a.j(Cond::NotEqual, exit);
            a.mov(Reg::rax, Mem::at(f, m_layout.function_realm));
            a.test(Reg::rax, Reg::rax);
            a.j(Cond::Equal, same_realm);
            a.mov_imm64(Reg::rdx, reinterpret_cast<std::uint64_t>(m_layout.realm));
            a.cmp(Reg::rax, Mem::at(Reg::rdx));
            a.j(Cond::NotEqual, exit);
            a.bind(same_realm);
        }
        // Room above this frame for the frame a way out of the callee
        // would make (bits: where it would end), and for its environments.
        if (m_helpers.inline_frame == nullptr || !m_layout.scopes || node.bits == 0 || node.bits > 0xFFFFu) {
            fail();
            return;
        }
        a.lea(Reg::rax, reg(static_cast<std::uint32_t>(node.bits)));
        a.cmp(Reg::rax, Mem::at(interpreter_reg, m_layout.stacks_value_end));
        a.j(Cond::Above, exit);
        a.mov(Reg::rax, Mem::at(frame_reg, m_layout.frame_envs_base));
        a.mov32(Reg::rdx, Mem::at(frame_reg, m_layout.frame_envs_size));
        a.lea(Reg::rax, Mem::at_index(Reg::rax, Reg::rdx, 8));
        a.cmp(Reg::rax, Mem::at(interpreter_reg, m_layout.stacks_env_end));
        a.j(Cond::AboveOrEqual, exit);
        return;
    }
    case Op::BindingValue: {
        Reg const out = out_gpr(id);
        a.mov_imm64(out, node.bits);
        break;
    }
    case Op::CheckBinding: {
        // The binding the code named a value of still holds that value.
        if (!m_layout.scopes || node.source == nullptr) {
            fail();
            return;
        }
        Label const exit = exit_for(node);
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(node.source));
        a.mov(Reg::rax, Mem::at(Reg::rax, m_layout.env_bindings_begin));
        a.mov_imm64(Reg::rdx, node.bits);
        a.cmp(Reg::rdx, Mem::at(Reg::rax, static_cast<std::int32_t>(node.first) * m_layout.binding_size + m_layout.binding_value));
        a.j(Cond::NotEqual, exit);
        return;
    }
    case Op::CheckEmpty: {
        if (is_constant(node.inputs[0]) || at(node.inputs[0]).rep != Rep::Tagged) {
            fail();
            return;
        }
        Reg const value = gpr_of(node.inputs[0]);
        Label const exit = exit_for(node);
        a.test(value, value);
        a.j(Cond::NotEqual, exit);
        return;
    }
    case Op::CheckPlainWalk: {
        auto const* const walk = static_cast<ArrayWalk const*>(node.source);
        if (walk == nullptr || !m_layout.arrays || !m_layout.lookups || m_layout.realm == nullptr || m_layout.prototype_epoch == nullptr
            || (node.inputs[0] != no_node && (is_constant(node.inputs[0]) || at(node.inputs[0]).rep != Rep::Tagged))) {
            fail();
            return;
        }
        Label const exit = exit_for(node);
        if (node.inputs[0] != no_node) {
            // An array with no properties of its own, of that realm's
            // Array.prototype (one shape says both).
            Reg const value = gpr_of(node.inputs[0]);
            require_object(value, Reg::rax, exit);
            a.cmp8(Mem::at(value, m_layout.object_class), m_layout.class_array);
            a.j(Cond::NotEqual, exit);
            a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(walk->shape));
            a.cmp(Reg::rax, Mem::at(value, m_layout.object_shape));
            a.j(Cond::NotEqual, exit);
        }
        // That realm the one running, no prototype reshaped since the
        // facts were found, and the two methods still the ones born.
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(m_layout.realm));
        a.mov(Reg::rax, Mem::at(Reg::rax));
        a.mov_imm64(Reg::rdx, reinterpret_cast<std::uint64_t>(walk->realm));
        a.cmp(Reg::rax, Reg::rdx);
        a.j(Cond::NotEqual, exit);
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(m_layout.prototype_epoch));
        a.cmp32(Mem::at(Reg::rax), static_cast<std::int32_t>(walk->epoch));
        a.j(Cond::NotEqual, exit);
        struct Held {
            void* object;
            std::uint32_t slot;
            void* function;
        };
        for (Held const held : { Held { walk->array_prototype, walk->values_slot, walk->values }, Held { walk->iterator_prototype, walk->next_slot, walk->next } }) {
            a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(held.object));
            a.mov(Reg::rax, Mem::at(Reg::rax, m_layout.object_slots));
            a.mov_imm64(Reg::rdx, Value::object(static_cast<Object*>(held.function)).bits());
            a.cmp(Reg::rdx, Mem::at(Reg::rax, static_cast<std::int32_t>(8 * held.slot)));
            a.j(Cond::NotEqual, exit);
        }
        if (!m_walk_kept) {
            m_walk_kept = true;
            for (void* const cell : { walk->shape, walk->array_prototype, walk->iterator_prototype, walk->values, walk->next })
                m_embedded.push_back(static_cast<Cell*>(cell));
        }
        return;
    }
    case Op::WalkIndex: {
        if (is_constant(node.inputs[0]) || at(node.inputs[0]).rep != Rep::Tagged) {
            fail();
            return;
        }
        // false before the first step, then an int32.
        Reg const in = gpr_of(node.inputs[0]);
        Label const exit = exit_for(node);
        Label const first = a.label();
        a.xor32(Reg::rax, Reg::rax);
        a.cmp(in, static_cast<std::int32_t>(Value::ValueFalse));
        a.j(Cond::Equal, first);
        a.cmp(in, tag_reg);
        a.j(Cond::Below, exit);
        a.mov32(Reg::rax, in);
        a.bind(first);
        Reg const out = out_gpr(id, node.inputs[0]);
        a.mov32(out, Reg::rax);
        break;
    }
    case Op::WalkElement: {
        if (!m_layout.arrays || is_constant(node.inputs[0]) || at(node.inputs[0]).rep != Rep::Tagged || at(node.inputs[1]).rep != Rep::Int32) {
            fail();
            return;
        }
        Reg const object = gpr_of(node.inputs[0]);
        Reg const index = int32_in_reg(node.inputs[1]);
        Label const exit = exit_for(node);
        require_object(object, Reg::rax, exit);
        a.cmp8(Mem::at(object, m_layout.object_class), m_layout.class_array);
        a.j(Cond::NotEqual, exit);
        a.cmp32(index, Mem::at(object, m_layout.array_size));
        a.j(Cond::AboveOrEqual, exit);
        a.mov(Reg::rax, Mem::at(object, m_layout.array_data));
        a.mov(Reg::rax, Mem::at_index(Reg::rax, index, 8));
        a.test(Reg::rax, Reg::rax);
        a.j(Cond::Equal, exit);
        Reg const out = out_gpr(id);
        a.mov(out, Reg::rax);
        break;
    }
    case Op::CheckSame: {
        if (is_constant(node.inputs[0]) || at(node.inputs[0]).rep != Rep::Tagged || node.bits == 0) {
            fail();
            return;
        }
        Reg const value = gpr_of(node.inputs[0]);
        Label const exit = exit_for(node);
        // (aux 1: a callee taken for one function object. Another closure
        // of the same body is no reason to stop building the call in: the
        // baseline's call notes it at the site, and the next writing
        // checks the body instead.)
        if (node.aux == 1)
            m_exits.back().flag = 0;
        a.mov_imm64(Reg::rax, node.bits);
        a.cmp(value, Reg::rax);
        a.j(Cond::NotEqual, exit);
        return;
    }
    case Op::CheckQuick: {
        // The callee still the built-in whose common case that is.
        if (is_constant(node.inputs[0]) || at(node.inputs[0]).rep != Rep::Tagged || !m_layout.kernels || m_layout.function_quick == 0
            || node.source == nullptr) {
            fail();
            return;
        }
        Reg const f = gpr_of(node.inputs[0]);
        Label const exit = exit_for(node);
        require_object(f, Reg::rax, exit);
        a.cmp8(Mem::at(f, m_layout.object_class), m_layout.class_function);
        a.j(Cond::NotEqual, exit);
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(node.source));
        a.cmp(Reg::rax, Mem::at(f, m_layout.function_quick));
        a.j(Cond::NotEqual, exit);
        return;
    }
    case Op::CallQuick: {
        // The common case called: the receiver and the arguments where it
        // reads them, under the stack pointer. It neither throws nor
        // collects nor runs script, so nothing is written to the frame;
        // every register is lost to it. Its refusal leaves at the call,
        // nothing having been done.
        if (node.source == nullptr || node.aux > 2) {
            fail();
            return;
        }
        for (std::uint32_t i = 0; i <= node.aux; ++i) {
            Reg const value = tagged_any(node.inputs[i]);
            a.mov(area(1 + i), value);
        }
        for (std::uint8_t r = 0; r < 16; ++r) {
            for (NodeId const held : { m_regs.gpr[r], m_regs.xmm[r] }) {
                if (held == no_node)
                    continue;
                if (m_last[held] >= m_now)
                    need_slot(held);
                lose(held);
            }
        }
        m_locked_gpr = 0;
        m_locked_xmm = 0;
        // (The way out reads every value from its slot: made now.)
        Label const refused = exit_for(node);
        a.lea(arg0, area(1));
        a.lea(arg1, area(0));
        a.mov32(arg2, node.aux);
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(node.source));
        a.call(Reg::rax);
        a.movzx8(Reg::rax, Reg::rax);
        a.test32(Reg::rax, Reg::rax);
        a.j(Cond::Equal, refused);
        Reg const out = take_gpr();
        a.mov(out, area(0));
        place(id, out);
        break;
    }
    case Op::CheckShape: {
        if (is_constant(node.inputs[0]) || at(node.inputs[0]).rep != Rep::Tagged || !m_layout.lookups || node.source == nullptr) {
            fail();
            return;
        }
        Reg const object = gpr_of(node.inputs[0]);
        Label const exit = exit_for(node);
        // A cell (a value from sixteen up with nothing in its top sixteen
        // bits: the numbers have those, and null, undefined, the booleans
        // and the hole lie under sixteen), then the word an object keeps
        // its shape in: no other kind of value keeps a shape's address
        // there, and every cell is long enough to be read at it.
        static_assert(sizeof(Cell) >= 24);
        a.lea(Reg::rax, Mem::at(object, -16));
        a.shr(Reg::rax, 48);
        a.j(Cond::NotEqual, exit);
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(node.source));
        a.cmp(Reg::rax, Mem::at(object, m_layout.object_shape));
        a.j(Cond::NotEqual, exit);
        m_embedded.push_back(static_cast<Cell*>(const_cast<void*>(node.source)));
        return;
    }
    case Op::LoadSlot: {
        // (Made in rax: the object stands until the value is known to be
        // one, for the way out to write it to the frame.)
        if (is_constant(node.inputs[0]) || at(node.inputs[0]).rep != Rep::Tagged) {
            fail();
            return;
        }
        // (The object is of a shape the code named, which is no
        // dictionary's: only a dictionary holds a value still to be made,
        // Object::ready_for_lazy, so the slot's value is one.)
        Reg const object = gpr_of(node.inputs[0]);
        Reg const out = out_gpr(id, node.inputs[0]);
        a.mov(Reg::rax, Mem::at(object, m_layout.object_slots));
        a.mov(out, Mem::at(Reg::rax, 8 * static_cast<std::int32_t>(node.bits)));
        break;
    }
    case Op::LoadHeldSlot: {
        // A prototype's: good while the heap's prototype epoch stands
        // where the answer was made.
        if (m_layout.prototype_epoch == nullptr || node.source == nullptr) {
            fail();
            return;
        }
        Label const exit = exit_for(node);
        a.mov_imm64(Reg::rdx, reinterpret_cast<std::uint64_t>(m_layout.prototype_epoch));
        a.mov32(Reg::rdx, Mem::at(Reg::rdx));
        a.cmp32(Reg::rdx, static_cast<std::int32_t>(node.bits >> 32));
        a.j(Cond::NotEqual, exit);
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(node.source));
        a.mov(Reg::rax, Mem::at(Reg::rax, m_layout.object_slots));
        a.mov(Reg::rax, Mem::at(Reg::rax, 8 * static_cast<std::int32_t>(node.bits & 0xFFFFFFFFu)));
        require_made_value(Reg::rax, exit);
        m_embedded.push_back(static_cast<Cell*>(const_cast<void*>(node.source)));
        Reg const out = out_gpr(id);
        a.mov(out, Reg::rax);
        break;
    }
    case Op::CheckGetter: {
        // (The pair is changed in place when the accessor is defined anew,
        // which the epoch says nothing of: its getter is asked.) With aux 1
        // it is to be the function the first input names.
        bool const script = node.aux == 1;
        if (m_layout.prototype_epoch == nullptr || node.source == nullptr || (script ? !is_constant(node.inputs[0]) : m_layout.quick_typed_length == nullptr)) {
            fail();
            return;
        }
        Label const exit = exit_for(node);
        a.mov_imm64(Reg::rdx, reinterpret_cast<std::uint64_t>(m_layout.prototype_epoch));
        a.mov32(Reg::rdx, Mem::at(Reg::rdx));
        a.cmp32(Reg::rdx, static_cast<std::int32_t>(node.bits >> 32));
        a.j(Cond::NotEqual, exit);
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(node.source));
        a.mov(Reg::rax, Mem::at(Reg::rax, m_layout.object_slots));
        a.mov(Reg::rax, Mem::at(Reg::rax, 8 * static_cast<std::int32_t>(node.bits & 0xFFFFFFFFu)));
        require_made_value(Reg::rax, exit);
        a.mov(Reg::rax, Mem::at(Reg::rax, m_layout.pair_getter));
        if (script) {
            a.mov_imm64(Reg::rdx, at(node.inputs[0]).bits);
            a.cmp(Reg::rax, Reg::rdx);
            a.j(Cond::NotEqual, exit);
            m_embedded.push_back(static_cast<Cell*>(const_cast<void*>(node.source)));
            return;
        }
        a.test(Reg::rax, Reg::rax);
        a.j(Cond::Equal, exit);
        a.cmp8(Mem::at(Reg::rax, m_layout.object_class), m_layout.class_function);
        a.j(Cond::NotEqual, exit);
        a.mov_imm64(Reg::rdx, reinterpret_cast<std::uint64_t>(m_layout.quick_typed_length));
        a.cmp(Reg::rdx, Mem::at(Reg::rax, m_layout.function_quick));
        a.j(Cond::NotEqual, exit);
        m_embedded.push_back(static_cast<Cell*>(const_cast<void*>(node.source)));
        return;
    }
    case Op::TypedLength: {
        // The fixed count, while the whole view lies inside what its
        // buffer has now. (0 is also what a view that follows its buffer's
        // end says there: those are the lookup's.)
        if (is_constant(node.inputs[0]) || at(node.inputs[0]).rep != Rep::Tagged || !m_layout.typed) {
            fail();
            return;
        }
        Reg const object = gpr_of(node.inputs[0]);
        Reg const spare = take_gpr();
        Label const exit = exit_for(node);
        require_object(object, Reg::rax, exit);
        a.cmp8(Mem::at(object, m_layout.object_class), m_layout.class_typed_array);
        a.j(Cond::NotEqual, exit);
        a.movzx8(Reg::rdx, Mem::at(object, m_layout.typed_type));
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(element_sizes.data()));
        a.movzx8(spare, Mem::at_index(Reg::rax, Reg::rdx, 1));
        a.mov(Reg::rax, Mem::at(object, m_layout.typed_fixed_length));
        a.lea(Reg::rdx, Mem::at(Reg::rax, -1));
        a.cmp(Reg::rdx, 0x7FFFFFFE);
        a.j(Cond::AboveOrEqual, exit);
        a.imul(spare, Reg::rax);
        a.add(spare, Mem::at(object, m_layout.typed_offset));
        a.mov(Reg::rdx, Mem::at(object, m_layout.typed_buffer));
        a.cmp(spare, Mem::at(Reg::rdx, m_layout.buffer_length));
        a.j(Cond::Above, exit);
        Reg const out = out_gpr(id, node.inputs[0]);
        a.mov32(out, Reg::rax);
        break;
    }
    case Op::FindKey: {
        // An int32 looked for in a Map's or a Set's index, as
        // CollectionTable::find does it: the key's bits mixed, then slot
        // after slot until one was never used or its entry has the key.
        if (is_constant(node.inputs[0]) || at(node.inputs[0]).rep != Rep::Tagged || !m_layout.collections) {
            fail();
            return;
        }
        Reg const object = gpr_of(node.inputs[0]);
        Node const& asked = at(node.inputs[1]);
        bool const boxed = asked.rep != Rep::Int32 && asked.op != Op::Constant;
        // (Every register taken before the ways out are made: they name the
        // registers as they stand.)
        Reg key = Reg::rax;
        if (boxed)
            key = tagged_any(node.inputs[1]);
        if (key == Reg::rax) {
            // (Boxed in rax, or not yet: a register of its own.)
            key = take_gpr();
            a.mov(key, tagged_any(node.inputs[1]));
        }
        Reg const found = take_gpr();
        Reg const mask = take_gpr();
        if (asked.op == Op::Constant ? (asked.rep != Rep::Int32 && (asked.bits & Value::NumberTag) != Value::NumberTag) : boxed) {
            // (No int32: the way out marks the call as one to be made.)
            Exit other = made_exit(node.state);
            other.flag = ExitKey;
            other.what = "a key";
            Label const out = other.label;
            m_exits.push_back(std::move(other));
            a.cmp(key, tag_reg);
            a.j(Cond::Below, out);
        }
        Label const exit = exit_for(node);
        require_object(object, Reg::rax, exit);
        a.cmp8(Mem::at(object, m_layout.object_class), static_cast<std::uint8_t>(node.bits));
        a.j(Cond::NotEqual, exit);
        Label const look = a.label();
        Label const next = a.label();
        Label const missing = a.label();
        Label const done = a.label();
        a.mov_imm64(Reg::rax, m_layout.collection_mixing);
        a.imul(Reg::rax, key);
        a.mov(Reg::rdx, Reg::rax);
        a.shr(Reg::rdx, m_layout.collection_mixing_shift);
        a.xor_(Reg::rax, Reg::rdx);
        a.mov(found, Mem::at(object, m_layout.collection_index));
        a.mov(mask, Mem::at(object, m_layout.collection_mask));
        a.bind(look);
        a.and_(Reg::rax, mask);
        a.mov32(Reg::rdx, Mem::at_index(found, Reg::rax, 4));
        a.test32(Reg::rdx, Reg::rdx);
        a.j(Cond::Equal, missing);
        a.cmp32(Reg::rdx, -1);
        a.j(Cond::Equal, next);
        // (Entry `rdx - 1`, 24 bytes each.)
        a.lea(Reg::rdx, Mem::at_index(Reg::rdx, Reg::rdx, 2));
        a.shl(Reg::rdx, 3);
        a.add(Reg::rdx, Mem::at(object, m_layout.collection_entries));
        a.cmp(key, Mem::at(Reg::rdx, -24));
        a.j(Cond::NotEqual, next);
        if (node.aux == 0)
            a.mov(found, Mem::at(Reg::rdx, -24 + 8));
        else
            a.mov32(found, static_cast<std::uint32_t>(Value::ValueTrue)); // (a boolean is held as the value it is)
        a.jmp(done);
        a.bind(next);
        a.add(Reg::rax, 1);
        a.jmp(look);
        a.bind(missing);
        a.mov32(found, static_cast<std::uint32_t>(node.aux == 0 ? Value::ValueUndefined : Value::ValueFalse));
        a.bind(done);
        release_dead();
        place(id, found);
        break;
    }
    case Op::ArrayLength: {
        // An array's length: an int32 while it is in their range.
        if (is_constant(node.inputs[0]) || at(node.inputs[0]).rep != Rep::Tagged || !m_layout.arrays || !m_layout.lookups) {
            fail();
            return;
        }
        Reg const object = gpr_of(node.inputs[0]);
        Label const exit = exit_for(node);
        require_object(object, Reg::rax, exit);
        a.cmp8(Mem::at(object, m_layout.object_class), m_layout.class_array);
        a.j(Cond::NotEqual, exit);
        a.mov32(Reg::rax, Mem::at(object, m_layout.array_length));
        a.test32(Reg::rax, Reg::rax);
        a.j(Cond::Sign, exit);
        Reg const out = out_gpr(id, node.inputs[0]);
        a.mov32(out, Reg::rax);
        break;
    }
    case Op::CheckString: {
        if (is_constant(node.inputs[0]) || at(node.inputs[0]).rep != Rep::Tagged || m_layout.cell_kind == 0 || (node.source != nullptr && m_layout.realm == nullptr)) {
            fail();
            return;
        }
        Reg const value = gpr_of(node.inputs[0]);
        Label const exit = exit_for(node);
        a.lea(Reg::rax, Mem::at(tag_reg, static_cast<std::int32_t>(Value::OtherTag)));
        a.test(value, Reg::rax);
        a.j(Cond::NotEqual, exit);
        a.test(value, value);
        a.j(Cond::Equal, exit);
        a.cmp8(Mem::at(value, m_layout.cell_kind), m_layout.kind_string);
        a.j(Cond::NotEqual, exit);
        if (node.source != nullptr) {
            a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(node.source));
            a.mov_imm64(Reg::rdx, reinterpret_cast<std::uint64_t>(m_layout.realm));
            a.cmp(Reg::rax, Mem::at(Reg::rdx));
            a.j(Cond::NotEqual, exit);
            m_embedded.push_back(static_cast<Cell*>(const_cast<void*>(node.source)));
        }
        return;
    }
    case Op::StringLength: {
        if (is_constant(node.inputs[0]) || at(node.inputs[0]).rep != Rep::Tagged || m_layout.string_length == 0) {
            fail();
            return;
        }
        Reg const string = gpr_of(node.inputs[0]);
        Label const exit = exit_for(node);
        a.mov(Reg::rax, Mem::at(string, m_layout.string_length));
        a.cmp(Reg::rax, 0x7FFFFFFF);
        a.j(Cond::Above, exit);
        Reg const out = out_gpr(id, node.inputs[0]);
        a.mov32(out, Reg::rax);
        break;
    }
    case Op::LoadNamed:
        load_named(id, node);
        break;
    case Op::LoadNamedOne:
        load_named_one(id, node);
        break;
    case Op::LoadElement:
        load_element(id, node);
        break;
    case Op::StoreElement:
        store_element(node);
        return;
    case Op::StringEqual:
        string_equal(id, node);
        break;
    case Op::SameValue: {
        auto const op = static_cast<BinaryOp>(node.aux);
        if (is_constant(node.inputs[0]) || (at(node.inputs[0]).rep != Rep::Tagged && at(node.inputs[0]).rep != Rep::Bool) || node.bits > 0xF) {
            fail();
            return;
        }
        Reg const in = gpr_of(node.inputs[0]);
        a.cmp(in, static_cast<std::int32_t>(node.bits));
        // (The flags stand while the register is chosen: nothing is written.)
        Reg const out = out_gpr(id);
        a.set(op == BinaryOp::StrictNotEqual ? Cond::NotEqual : Cond::Equal, Reg::rax);
        a.movzx8(Reg::rax, Reg::rax);
        a.or_(Reg::rax, static_cast<std::int32_t>(Value::ValueFalse));
        a.mov(out, Reg::rax);
        break;
    }
    case Op::CheckKernel: {
        // The callee still the function with that kernel (a function of
        // two numbers has no kernel of one).
        if (is_constant(node.inputs[0]) || at(node.inputs[0]).rep != Rep::Tagged || !m_layout.kernels || node.source == nullptr) {
            fail();
            return;
        }
        Reg const f = gpr_of(node.inputs[0]);
        Label const exit = exit_for(node);
        require_object(f, Reg::rax, exit);
        a.cmp8(Mem::at(f, m_layout.object_class), m_layout.class_function);
        a.j(Cond::NotEqual, exit);
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(node.source));
        if (node.aux == 1) {
            a.cmp(Reg::rax, Mem::at(f, m_layout.function_number_unary));
            a.j(Cond::NotEqual, exit);
        } else {
            a.cmp(Reg::rax, Mem::at(f, m_layout.function_number_binary));
            a.j(Cond::NotEqual, exit);
            a.mov(Reg::rax, Mem::at(f, m_layout.function_number_unary));
            a.test(Reg::rax, Reg::rax);
            a.j(Cond::NotEqual, exit);
        }
        return;
    }
    case Op::Int32Imul: {
        Reg const l = int32_in_reg(node.inputs[0]);
        Reg const r = int32_in_reg(node.inputs[1]);
        Reg const out = out_gpr(id, node.inputs[0]);
        Reg other = r;
        if (out == r)
            other = l;
        else if (out != l)
            a.mov32(out, l);
        a.imul32(out, other);
        break;
    }
    case Op::Float64Sqrt:
    case Op::Float64Abs:
    case Op::Float64Floor: {
        Xmm const in = double_in_reg(node.inputs[0]);
        Xmm const out = out_xmm(id, node.inputs[0]);
        if (node.op == Op::Float64Sqrt) {
            a.sqrtsd(out, in);
        } else if (node.op == Op::Float64Floor) {
            a.roundsd(out, in, 1);
        } else {
            // The sign bit cleared (a NaN stays one, −0 becomes +0).
            a.mov_imm64(Reg::rax, 0x7FFFFFFFFFFFFFFFull);
            a.movq(scratch_xmm, Reg::rax);
            if (out != in)
                a.movsd(out, in);
            a.andpd(out, scratch_xmm);
        }
        break;
    }
    case Op::Float64Max:
    case Op::Float64Min: {
        // The larger (or the smaller) of the two; a NaN when either is
        // one; and of two zeros the positive one for max, the negative
        // one for min (their bits anded, or ored). Made in the spare
        // register: the one chosen may be either operand's own.
        bool const is_max = node.op == Op::Float64Max;
        Xmm const x = double_in_reg(node.inputs[0]);
        Xmm const y = double_in_reg(node.inputs[1]);
        Xmm const out = out_xmm(id, node.inputs[0]);
        Label const done = a.label();
        Label const first = a.label();
        Label const nan = a.label();
        a.ucomisd(x, y);
        a.j(Cond::Parity, nan);
        a.j(is_max ? Cond::Above : Cond::Below, first);
        a.movsd(scratch_xmm, y);
        a.j(Cond::NotEqual, done);
        if (is_max)
            a.andpd(scratch_xmm, x);
        else
            a.orpd(scratch_xmm, x);
        a.jmp(done);
        a.bind(nan);
        a.mov_imm64(Reg::rax, Value::CanonicalNaN);
        a.movq(scratch_xmm, Reg::rax);
        a.jmp(done);
        a.bind(first);
        a.movsd(scratch_xmm, x);
        a.bind(done);
        a.movsd(out, scratch_xmm);
        break;
    }
    case Op::Float64Hypot: {
        // The sum hypot_of makes, in its order: both by the larger of the
        // two, squared and added, the root times that one. An infinity or
        // a NaN goes out at the call.
        Xmm const x = double_in_reg(node.inputs[0]);
        Xmm const y = double_in_reg(node.inputs[1]);
        Xmm const first = take_xmm();
        Xmm const second = take_xmm();
        Label const exit = exit_for(node);
        Label const larger = a.label();
        Label const done = a.label();
        a.mov_imm64(Reg::rax, 0x7FFFFFFFFFFFFFFFull);
        a.movq(scratch_xmm, Reg::rax);
        a.movsd(first, x);
        a.andpd(first, scratch_xmm);
        a.movsd(second, y);
        a.andpd(second, scratch_xmm);
        a.movsd(scratch_xmm, first);
        a.ucomisd(first, second);
        a.j(Cond::Parity, exit);
        a.j(Cond::AboveOrEqual, larger);
        a.movsd(scratch_xmm, second);
        a.bind(larger);
        a.movq(Reg::rax, scratch_xmm);
        a.test(Reg::rax, Reg::rax);
        a.j(Cond::Equal, done); // (two zeros: `first` is the answer)
        a.shr(Reg::rax, 52);
        a.cmp32(Reg::rax, 0x7FF);
        a.j(Cond::Equal, exit);
        a.divsd(first, scratch_xmm);
        a.divsd(second, scratch_xmm);
        a.mulsd(first, first);
        a.mulsd(second, second);
        a.addsd(first, second);
        a.sqrtsd(first, first);
        a.mulsd(first, scratch_xmm);
        a.bind(done);
        release_dead();
        place(id, first);
        break;
    }
    case Op::CallNumber: {
        // The kernel called: it neither throws nor collects, so nothing
        // is written to the frame, but every register is lost to it.
        if (node.source == nullptr) {
            fail();
            return;
        }
        Xmm const x = double_in_reg(node.inputs[0]);
        Xmm const y = node.aux == 2 ? double_in_reg(node.inputs[1]) : Xmm::xmm1;
        if (node.aux == 2 && y == Xmm::xmm0) {
            a.movsd(scratch_xmm, y);
            if (x != Xmm::xmm0)
                a.movsd(Xmm::xmm0, x);
            a.movsd(Xmm::xmm1, scratch_xmm);
        } else {
            if (x != Xmm::xmm0)
                a.movsd(Xmm::xmm0, x);
            if (node.aux == 2 && y != Xmm::xmm1)
                a.movsd(Xmm::xmm1, y);
        }
        for (std::uint8_t r = 0; r < 16; ++r) {
            for (NodeId const held : { m_regs.gpr[r], m_regs.xmm[r] }) {
                if (held == no_node)
                    continue;
                if (m_last[held] > m_now)
                    need_slot(held);
                lose(held);
            }
        }
        m_locked_gpr = 0;
        m_locked_xmm = 0;
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(node.source));
        a.call(Reg::rax);
        place(id, Xmm::xmm0);
        break;
    }
    case Op::LoadGlobal:
        load_global(id, node);
        break;
    case Op::Generic: {
        // The baseline's code: every register is lost to it, so each value
        // used after it is one that is read back from its slot.
        for (std::uint8_t r = 0; r < 16; ++r) {
            for (NodeId const held : { m_regs.gpr[r], m_regs.xmm[r] }) {
                if (held == no_node)
                    continue;
                if (m_last[held] > m_now)
                    need_slot(held);
                lose(held);
            }
        }
        a.lea(top_reg, reg(m_block.register_count + static_cast<std::uint32_t>(node.bits)));
        std::uint32_t const pc = node.pc;
        if (!instruction(pc)) {
            call_step(pc);
            if (pc + 1 < m_count) {
                a.cmp32(Mem::at(frame_reg, m_layout.frame_pc), static_cast<std::int32_t>(pc + 1));
                a.j(Cond::NotEqual, m_body_dispatch);
            }
        }
        // Where its paths out of line come back to: the code after it.
        Opcode const op = m_block.code[pc].op;
        bool const goes_on = op != Opcode::Throw && op != Opcode::Switch;
        if (goes_on && pc + 1 < m_count && !a.bound(m_at[pc + 1]))
            a.bind(m_at[pc + 1]);
        if (last) {
            // It ends its block. Every block it goes to takes everything
            // from the frame: reached by its own jump, or by its going on
            // (which wants a jump when that block is not written next).
            for (BlockId const to : block.successors) {
                if (!m_graph.blocks[to].from_frame) {
                    fail();
                    return;
                }
                if (goes_on && m_graph.blocks[to].pc == pc + 1 && to != next_reached(b))
                    a.jmp(m_block_label[to]);
            }
        }
        return;
    }
    case Op::Step: {
        // The interrupt budget: spent here while more than one is left;
        // the last one, and the interrupt it brings, by the engine's step
        // with the frame written and every register kept.
        Exit slow = resumed(node);
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(m_layout.budget));
        a.cmp32(Mem::at(Reg::rax), 1);
        a.j(Cond::LessOrEqual, slow.label);
        a.sub32(Mem::at(Reg::rax), 1);
        a.bind(slow.back);
        m_exits.push_back(std::move(slow));
        return;
    }
    case Op::LoadConstant: {
        if (node.source == nullptr) {
            fail();
            return;
        }
        Reg const out = out_gpr(id);
        a.mov_imm64(out, reinterpret_cast<std::uint64_t>(node.source));
        a.mov(out, Mem::at(out));
        break;
    }
    case Op::Leave: {
        // Out, always: the instruction had never run. It is marked so,
        // and the next writing does not leave at it again.
        Exit cold = made_exit(node.state);
        cold.flag = ExitCold;
        if (cold.frames.size() < 2) {
            fail();
            return;
        }
        a.jmp(cold.label);
        m_exits.push_back(std::move(cold));
        return;
    }
    case Op::Jump:
        jump(b);
        return;
    case Op::Branch:
        branch(b, node);
        return;
    case Op::Return:
        finish(b, node);
        return;
    default:
        fail();
        return;
    }
    // The node's own value, in its register: written to its slot when it
    // is one that is read back from there.
    if (stored_at_definition(id))
        store_to_slot(id);
}

void GraphWriter::load_named(NodeId id, Node const& node)
{
    // A named read whose site has seen several shapes, or whose one shape
    // turned out not to be the only one: the answers the site has now
    // compared by their shapes' addresses, then the ones it has come by
    // since, then the interpreter's cache for sites of many shapes; an own
    // or an inherited data property read here, anything else by the step.
    CodeBlock const& code = code_of(node);
    FeedbackVector* const sites = sites_of(node);
    if (node.pc >= code.code.size()) {
        fail();
        return;
    }
    Instruction const& ins = code.code[node.pc];
    if (sites == nullptr || ins.site == no_site || ins.a >= code.names.size() || !m_layout.lookups || m_layout.stub_slots == nullptr
        || m_layout.prototype_epoch == nullptr || is_constant(node.inputs[0]) || at(node.inputs[0]).rep != Rep::Tagged) {
        fail();
        return;
    }
    PropertySite& site = sites->property(ins.site);
    JsString* const name = code.names[ins.a];
    Reg const object = gpr_of(node.inputs[0]);
    // (The value in a register of its own, not the object's: the object
    // stands for the step to read.)
    Reg const value = take_gpr();
    Reg const shape = take_gpr();
    Reg const spare = take_gpr();
    Exit slow = resumed(node);
    slow.result = number(value);
    slow.result_slot = m_block.register_count + slow.operands - 1;
    Label const slow_label = slow.label;
    Label const back = slow.back;
    if (slow.operands == 0) {
        fail();
        return;
    }
    m_exits.push_back(std::move(slow));
    constexpr auto entry_shape = static_cast<std::int32_t>(offsetof(PropertyEntry, shape));
    constexpr auto entry_other = static_cast<std::int32_t>(offsetof(PropertyEntry, other));
    constexpr auto entry_slot = static_cast<std::int32_t>(offsetof(PropertyEntry, slot));
    constexpr auto entry_stamp = static_cast<std::int32_t>(offsetof(PropertyEntry, stamp));
    constexpr auto entry_kind = static_cast<std::int32_t>(offsetof(PropertyEntry, kind));
    constexpr auto site_more = static_cast<std::int32_t>(offsetof(PropertySite, more));
    constexpr auto site_state = static_cast<std::int32_t>(offsetof(PropertySite, state));
    constexpr auto site_count = static_cast<std::int32_t>(offsetof(PropertySite, count));
    // The site's answers as it stands.
    PropertyEntry now[PropertySite::width];
    std::uint8_t had = 0;
    if (site.state == PropertySite::Monomorphic) {
        now[had++] = site.first;
    } else if (site.more != nullptr) {
        for (std::uint8_t i = 0; i < site.count && i < PropertySite::width; ++i)
            now[had++] = site.more[i];
    }
    Label const found = a.label();
    Label const probe = a.label();
    Label const second = a.label();
    Label const other_kind = a.label();
    Label const made = a.label();
    require_object(object, Reg::rax, slow_label);
    a.mov(shape, Mem::at(object, m_layout.object_shape));
    for (std::uint8_t i = 0; i < had; ++i) {
        if (!embeddable(now[i]))
            continue;
        Label const next = a.label();
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(now[i].shape));
        a.cmp(shape, Reg::rax);
        a.j(Cond::NotEqual, next);
        read_answer(now[i], object, value, slow_label);
        a.jmp(made);
        a.bind(next);
    }
    // The answers the site has come by since (past the ones above; only
    // the ones it counts are answers).
    a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(&site));
    if (site.state == PropertySite::Monomorphic || had == 0) {
        Label const several = a.label();
        a.cmp8(Mem::at(Reg::rax, site_state), PropertySite::Monomorphic);
        a.j(Cond::NotEqual, several);
        a.mov(spare, Reg::rax);
        a.cmp(shape, Mem::at(spare, entry_shape));
        a.j(Cond::Equal, found);
        a.jmp(slow_label);
        a.bind(several);
    }
    a.cmp8(Mem::at(Reg::rax, site_state), PropertySite::Polymorphic);
    a.j(Cond::NotEqual, probe);
    a.mov(spare, Mem::at(Reg::rax, site_more));
    std::uint8_t const from = site.state == PropertySite::Polymorphic ? had : std::uint8_t { 0 };
    if (from != 0 && from < PropertySite::width)
        a.add(spare, static_cast<std::int32_t>(from * sizeof(PropertyEntry)));
    for (std::uint8_t i = from; i < PropertySite::width; ++i) {
        a.cmp8(Mem::at(Reg::rax, site_count), i);
        a.j(Cond::BelowOrEqual, probe);
        if (i != from)
            a.add(spare, static_cast<std::int32_t>(sizeof(PropertyEntry)));
        a.cmp(shape, Mem::at(spare, entry_shape));
        a.j(Cond::Equal, found);
    }
    a.bind(probe);
    // StubCache::find: the spot by the shape and the name, then either of
    // its two slots.
    a.mov(spare, shape);
    a.shr(spare, 3);
    a.mov_imm64(Reg::rax, StubCache::shape_multiplier);
    a.imul(spare, Reg::rax);
    a.mov_imm64(Reg::rax, StubCache::key_multiplier * static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(name)));
    a.xor_(spare, Reg::rax);
    a.shr(spare, StubCache::spot_shift);
    a.and_(spare, static_cast<std::int32_t>(StubCache::size - 2));
    a.lea(spare, Mem::at_index(spare, spare, 2));
    a.shl(spare, 4);
    a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(m_layout.stub_slots));
    a.add(spare, Reg::rax);
    a.mov_imm64(Reg::rdx, reinterpret_cast<std::uint64_t>(name));
    for (int slot = 0; slot < 2; ++slot) {
        std::int32_t const where_kept = 48 * slot;
        Label const next = slot == 0 ? second : slow_label;
        a.cmp(Reg::rdx, Mem::at(spare, where_kept + m_layout.stub_key));
        a.j(Cond::NotEqual, next);
        a.cmp(shape, Mem::at(spare, where_kept + m_layout.stub_entry + entry_shape));
        a.j(Cond::NotEqual, next);
        a.cmp8(Mem::at(spare, where_kept + m_layout.stub_store), 0);
        a.j(Cond::NotEqual, next);
        a.lea(spare, Mem::at(spare, where_kept + m_layout.stub_entry));
        if (slot == 0) {
            a.jmp(found);
            a.bind(second);
        }
    }
    a.bind(found);
    // The answer (spare): a property of the object's own, of a shared shape.
    a.test8(Mem::at(shape, m_layout.shape_flags), m_layout.shape_dictionary);
    a.j(Cond::NotEqual, slow_label);
    a.cmp8(Mem::at(spare, entry_kind), static_cast<std::uint8_t>(CacheKind::OwnData));
    a.j(Cond::NotEqual, other_kind);
    a.mov32(Reg::rdx, Mem::at(spare, entry_slot));
    a.mov(value, Mem::at(object, m_layout.object_slots));
    a.mov(value, Mem::at_index(value, Reg::rdx, 8));
    a.bind(made);
    require_made_value(value, slow_label);
    a.bind(back);
    void const* const epoch = m_layout.prototype_epoch;
    std::int32_t const slots = m_layout.object_slots;
    m_late.push_back([this, other_kind, slow_label, made, value, spare, epoch, slots] {
        // A prototype's: good while the heap's prototype epoch stands
        // where the answer was made.
        a.bind(other_kind);
        a.cmp8(Mem::at(spare, entry_kind), static_cast<std::uint8_t>(CacheKind::ProtoData));
        a.j(Cond::NotEqual, slow_label);
        a.mov_imm64(Reg::rdx, reinterpret_cast<std::uint64_t>(epoch));
        a.mov32(Reg::rdx, Mem::at(Reg::rdx));
        a.cmp32(Reg::rdx, Mem::at(spare, entry_stamp));
        a.j(Cond::NotEqual, slow_label);
        a.mov(value, Mem::at(spare, entry_other));
        a.mov32(Reg::rdx, Mem::at(spare, entry_slot));
        a.mov(value, Mem::at(value, slots));
        a.mov(value, Mem::at_index(value, Reg::rdx, 8));
        a.jmp(made);
    });
    // The node's value is in `value`, which was taken as a spare: the
    // registers of what ends here given up, then it is the node's.
    release_dead();
    place(id, value);
}

void GraphWriter::load_named_one(NodeId id, Node const& node)
{
    // A named read whose site has one answer, the object's own data
    // property (of a shared shape, or at its place in a dictionary's) or
    // a prototype's: the site still saying so, and the answer's tests.
    if (node.source == nullptr || node.bits == 0 || !m_layout.lookups || is_constant(node.inputs[0]) || at(node.inputs[0]).rep != Rep::Tagged) {
        fail();
        return;
    }
    auto const& site = *static_cast<PropertySite const*>(node.source);
    auto const* const name = reinterpret_cast<JsString const*>(static_cast<std::uintptr_t>(node.bits));
    CacheKind const kind = site.first.kind;
    bool const inherited = kind == CacheKind::ProtoData;
    if (site.state != PropertySite::Monomorphic || (kind != CacheKind::OwnData && !inherited) || (inherited && m_layout.prototype_epoch == nullptr)) {
        fail();
        return;
    }
    constexpr auto entry_shape = static_cast<std::int32_t>(offsetof(PropertyEntry, shape));
    constexpr auto entry_slot = static_cast<std::int32_t>(offsetof(PropertyEntry, slot));
    constexpr auto entry_kind = static_cast<std::int32_t>(offsetof(PropertyEntry, kind));
    constexpr auto site_state = static_cast<std::int32_t>(offsetof(PropertySite, state));
    Reg const object = gpr_of(node.inputs[0]);
    Reg const value = take_gpr();
    Reg const shape = take_gpr();
    Label const exit = exit_for(node);
    Reg const spare = take_gpr();
    Label const made = a.label();
    Label const full = a.label();
    if (std::optional<StandingAnswer> const standing = inherited ? std::nullopt : standing_answer(site.first, name)) {
        // A dictionary's own property (Math's `abs`): that very object,
        // nothing about its properties changed since this was written.
        // Any other object, or that one changed, takes the site's own
        // tests below.
        m_embedded.push_back(standing->owner);
        a.mov_imm64(Reg::rax, Value::object(standing->owner).bits());
        a.cmp(object, Reg::rax);
        a.j(Cond::NotEqual, full);
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(standing->version_place));
        a.cmp32(Mem::at(Reg::rax), static_cast<std::int32_t>(standing->version));
        a.j(Cond::NotEqual, full);
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(standing->value_place));
        a.mov(value, Mem::at(Reg::rax));
        a.jmp(made);
    }
    a.bind(full);
    Label const shared = a.label();
    require_object(object, Reg::rax, exit);
    a.mov(shape, Mem::at(object, m_layout.object_shape));
    a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(&site));
    a.cmp8(Mem::at(Reg::rax, site_state), PropertySite::Monomorphic);
    a.j(Cond::NotEqual, exit);
    a.cmp(shape, Mem::at(Reg::rax, entry_shape));
    a.j(Cond::NotEqual, exit);
    a.cmp8(Mem::at(Reg::rax, entry_kind), static_cast<std::uint8_t>(kind));
    a.j(Cond::NotEqual, exit);
    if (inherited) {
        // A prototype's property: good while the heap's prototype epoch
        // stands where the answer was made and the object is no
        // dictionary (which may have come by the name itself).
        a.test8(Mem::at(shape, m_layout.shape_flags), m_layout.shape_dictionary);
        a.j(Cond::NotEqual, exit);
        a.mov_imm64(Reg::rdx, reinterpret_cast<std::uint64_t>(m_layout.prototype_epoch));
        a.mov32(Reg::rdx, Mem::at(Reg::rdx));
        a.cmp32(Reg::rdx, Mem::at(Reg::rax, static_cast<std::int32_t>(offsetof(PropertyEntry, stamp))));
        a.j(Cond::NotEqual, exit);
        a.mov(value, Mem::at(Reg::rax, static_cast<std::int32_t>(offsetof(PropertyEntry, other))));
        a.mov32(Reg::rdx, Mem::at(Reg::rax, entry_slot));
        a.mov(value, Mem::at(value, m_layout.object_slots));
        a.mov(value, Mem::at_index(value, Reg::rdx, 8));
    } else {
        a.test8(Mem::at(shape, m_layout.shape_flags), m_layout.shape_dictionary);
        a.j(Cond::Equal, shared);
        require_place(shape, spare, name, exit);
        a.bind(shared);
        a.mov32(Reg::rdx, Mem::at(Reg::rax, entry_slot));
        a.mov(value, Mem::at(object, m_layout.object_slots));
        a.mov(value, Mem::at_index(value, Reg::rdx, 8));
    }
    a.bind(made);
    require_made_value(value, exit);
    release_dead();
    place(id, value);
}

void GraphWriter::load_element(NodeId id, Node const& node)
{
    bool const typed = node.aux != 0;
    auto const type = static_cast<ElementType>(typed ? node.aux - 1 : 0);
    if (!m_layout.arrays || !m_layout.lookups || (typed && !m_layout.typed) || is_constant(node.inputs[0]) || at(node.inputs[0]).rep != Rep::Tagged
        || at(node.inputs[1]).rep != Rep::Int32) {
        fail();
        return;
    }
    bool const wide = typed && (type == ElementType::Uint32 || type == ElementType::Float32 || type == ElementType::Float64);
    Reg const object = gpr_of(node.inputs[0]);
    Reg const index = int32_in_reg(node.inputs[1]);
    // (The value in a register of its own: the base and the index stand
    // for the step to read.)
    Reg const value = wide ? Reg::rax : take_gpr();
    Xmm const number_in = wide ? take_xmm() : Xmm::xmm0;
    Reg const spare = typed ? take_gpr() : Reg::rax;
    Exit slow = resumed(node);
    if (slow.operands < 2) {
        fail();
        return;
    }
    slow.result = wide ? number(number_in) : number(value);
    slow.result_kind = wide ? Exit::Result::Double : typed ? Exit::Result::Int32 : Exit::Result::Boxed;
    slow.result_slot = m_block.register_count + slow.operands - 2;
    Label const out = slow.label;
    Label const back = slow.back;
    m_exits.push_back(std::move(slow));
    if (!typed) {
        require_object(object, Reg::rax, out);
        a.cmp8(Mem::at(object, m_layout.object_class), m_layout.class_array);
        a.j(Cond::NotEqual, out);
        a.cmp32(index, Mem::at(object, m_layout.array_size));
        a.j(Cond::AboveOrEqual, out);
        a.mov(Reg::rax, Mem::at(object, m_layout.array_data));
        a.mov(value, Mem::at_index(Reg::rax, index, 8));
        a.test(value, value);
        a.j(Cond::Equal, out);
        a.bind(back);
        release_dead();
        place(id, value);
        return;
    }
    typed_place(object, index, spare, static_cast<std::uint8_t>(type), out);
    Mem const place_of = Mem::at_index(Reg::rdx, index, static_cast<std::uint8_t>(element_size(type)));
    switch (type) {
    case ElementType::Int8:
        a.movsx8(value, place_of);
        break;
    case ElementType::Uint8:
    case ElementType::Uint8Clamped:
        a.movzx8(value, place_of);
        break;
    case ElementType::Int16:
        a.movsx16(value, place_of);
        break;
    case ElementType::Uint16:
        a.movzx16(value, place_of);
        break;
    case ElementType::Int32:
        a.mov32(value, place_of);
        break;
    case ElementType::Uint32:
        a.mov32(Reg::rax, place_of);
        a.xorpd(number_in, number_in);
        a.cvtsi2sd64(number_in, Reg::rax);
        break;
    case ElementType::Float32:
        a.movss(number_in, place_of);
        a.cvtss2sd(number_in, number_in);
        break;
    default:
        a.movsd(number_in, place_of);
        break;
    }
    a.bind(back);
    release_dead();
    if (wide)
        place(id, number_in);
    else
        place(id, value);
}

void GraphWriter::string_equal(NodeId id, Node const& node)
{
    auto const op = static_cast<BinaryOp>(node.aux);
    bool const strict = op == BinaryOp::StrictEqual || op == BinaryOp::StrictNotEqual;
    bool const negated = op == BinaryOp::NotEqual || op == BinaryOp::StrictNotEqual;
    bool const right_string = (node.bits & 1) != 0;
    bool const right_atom = (node.bits & 2) != 0;
    bool const left_string = (node.bits & 4) != 0;
    if (is_constant(node.inputs[0]) || is_constant(node.inputs[1]) || at(node.inputs[0]).rep != Rep::Tagged || at(node.inputs[1]).rep != Rep::Tagged
        || m_layout.string_length == 0 || m_layout.cell_kind == 0) {
        fail();
        return;
    }
    Reg const l = gpr_of(node.inputs[0]);
    Reg const r = gpr_of(node.inputs[1]);
    // (The answer in a register of its own: the operands stand for the step.)
    Reg const out = take_gpr();
    Exit slow = resumed(node);
    if (slow.operands < 2) {
        fail();
        return;
    }
    slow.result = number(out);
    slow.result_kind = Exit::Result::Boxed;
    slow.result_slot = m_block.register_count + slow.operands - 2;
    Label const step = slow.label;
    Label const back = slow.back;
    m_exits.push_back(std::move(slow));
    Label const equal = a.label();
    Label const unequal = a.label();
    auto const string = [&](Reg value, Label other) {
        a.lea(Reg::rax, Mem::at(tag_reg, static_cast<std::int32_t>(Value::OtherTag)));
        a.test(value, Reg::rax);
        a.j(Cond::NotEqual, other);
        a.test(value, value);
        a.j(Cond::Equal, other);
        a.cmp8(Mem::at(value, m_layout.cell_kind), m_layout.kind_string);
        a.j(Cond::NotEqual, other);
    };
    if (right_string) {
        // One value: that string. Otherwise the other operand is a string
        // too, or (strictly) unequal to one.
        a.cmp(l, r);
        a.j(Cond::Equal, equal);
        if (!left_string)
            string(l, strict ? unequal : step);
    } else {
        string(r, step);
        string(l, step);
        a.cmp(l, r);
        a.j(Cond::Equal, equal);
    }
    // Two strings that are not one string: unequal when both are atoms (an
    // atom is the one string of its contents) or their lengths differ.
    Label const by_length = a.label();
    if (!right_atom) {
        a.cmp8(Mem::at(r, m_layout.string_atom), 0);
        a.j(Cond::Equal, by_length);
    }
    a.cmp8(Mem::at(l, m_layout.string_atom), 0);
    a.j(Cond::NotEqual, unequal);
    a.bind(by_length);
    a.mov(Reg::rax, Mem::at(l, m_layout.string_length));
    a.cmp(Reg::rax, Mem::at(r, m_layout.string_length));
    a.j(Cond::Equal, step);
    a.bind(unequal);
    a.mov32(out, static_cast<std::uint32_t>(negated ? Value::ValueTrue : Value::ValueFalse));
    a.bind(back);
    m_late.push_back([this, equal, back, out, negated] {
        a.bind(equal);
        a.mov32(out, static_cast<std::uint32_t>(negated ? Value::ValueFalse : Value::ValueTrue));
        a.jmp(back);
    });
    release_dead();
    place(id, out);
}

void GraphWriter::store_element(Node const& node)
{
    bool const typed = node.aux != 0;
    auto const type = static_cast<ElementType>(typed ? node.aux - 1 : 0);
    NodeId const given = node.inputs[2];
    if (!m_layout.arrays || !m_layout.lookups || (typed && !m_layout.typed) || is_constant(node.inputs[0]) || at(node.inputs[0]).rep != Rep::Tagged
        || at(node.inputs[1]).rep != Rep::Int32 || given == no_node) {
        fail();
        return;
    }
    bool const floats = typed && (type == ElementType::Float32 || type == ElementType::Float64);
    Rep const rep = at(given).rep;
    Reg const object = gpr_of(node.inputs[0]);
    Reg const index = int32_in_reg(node.inputs[1]);
    // The value as the store wants it, made before anything can go to the
    // step (which finds the operands as the frame state has them).
    Reg stored = Reg::rax;
    Xmm stored_number = Xmm::xmm0;
    bool cut = false; // a double, cut to its integer once the way is clear
    if (!typed) {
        if (!is_constant(given) && (rep == Rep::Tagged || rep == Rep::Bool)) {
            stored = gpr_of(given);
        } else {
            stored = take_gpr();
            Reg const boxed = tagged_any(given);
            a.mov(stored, boxed);
        }
    } else if (floats) {
        if (rep != Rep::Float64) {
            fail();
            return;
        }
        stored_number = double_in_reg(given);
    } else if (rep == Rep::Float64) {
        if (type == ElementType::Uint8Clamped) {
            fail();
            return;
        }
        stored_number = double_in_reg(given);
        stored = take_gpr();
        cut = true;
    } else if (rep == Rep::Int32) {
        stored = int32_in_reg(given);
    } else {
        fail();
        return;
    }
    Reg const spare = typed ? take_gpr() : Reg::rax;
    Exit slow = resumed(node);
    if (slow.operands < 3) {
        fail();
        return;
    }
    Label const out = slow.label;
    Label const back = slow.back;
    m_exits.push_back(std::move(slow));
    if (cut) {
        // ToInt32 and its kin keep the low bits of the integer part,
        // which a 64-bit truncation has for every double it can hold.
        a.cvttsd2si64(stored, stored_number);
        a.mov_imm64(Reg::rax, 0x8000000000000000ull);
        a.cmp(stored, Reg::rax);
        a.j(Cond::Equal, out);
    }
    if (!typed) {
        require_object(object, Reg::rax, out);
        a.cmp8(Mem::at(object, m_layout.object_class), m_layout.class_array);
        a.j(Cond::NotEqual, out);
        a.cmp32(index, Mem::at(object, m_layout.array_size));
        a.j(Cond::AboveOrEqual, out);
        a.mov(Reg::rax, Mem::at(object, m_layout.array_data));
        a.mov(Reg::rdx, Mem::at_index(Reg::rax, index, 8));
        a.test(Reg::rdx, Reg::rdx);
        a.j(Cond::Equal, out);
        a.mov(Mem::at_index(Reg::rax, index, 8), stored);
    } else {
        typed_place(object, index, spare, static_cast<std::uint8_t>(type), out);
        Mem const place_of = Mem::at_index(Reg::rdx, index, static_cast<std::uint8_t>(element_size(type)));
        switch (type) {
        case ElementType::Int8:
        case ElementType::Uint8:
            a.mov8(place_of, stored);
            break;
        case ElementType::Uint8Clamped: {
            Label const store = a.label();
            a.mov32(Reg::rax, stored);
            a.cmp32(Reg::rax, 255);
            a.j(Cond::BelowOrEqual, store);
            a.test32(stored, stored);
            a.mov32(Reg::rax, 0u);
            a.j(Cond::Sign, store);
            a.mov32(Reg::rax, 255u);
            a.bind(store);
            a.mov8(place_of, Reg::rax);
            break;
        }
        case ElementType::Int16:
        case ElementType::Uint16:
            a.mov16(place_of, stored);
            break;
        case ElementType::Int32:
        case ElementType::Uint32:
            a.mov32(place_of, stored);
            break;
        case ElementType::Float32:
            a.cvtsd2ss(scratch_xmm, stored_number);
            a.movss(place_of, scratch_xmm);
            break;
        default:
            a.movsd(place_of, stored_number);
            break;
        }
    }
    a.bind(back);
}

void GraphWriter::load_global(NodeId id, Node const& node)
{
    // A global name whose site has one answer: the answer's own tests, in
    // line; anything they do not pass leaves for the baseline.
    if (node.source == nullptr || node.bits == 0 || !m_layout.lookups) {
        fail();
        return;
    }
    auto const& site = *static_cast<PropertySite const*>(node.source);
    auto const* const name = reinterpret_cast<JsString const*>(static_cast<std::uintptr_t>(node.bits));
    CacheKind const kind = site.first.kind;
    if (site.state != PropertySite::Monomorphic || (kind != CacheKind::GlobalData && kind != CacheKind::GlobalLexical)) {
        fail();
        return;
    }
    constexpr auto entry_shape = static_cast<std::int32_t>(offsetof(PropertyEntry, shape));
    constexpr auto entry_other = static_cast<std::int32_t>(offsetof(PropertyEntry, other));
    constexpr auto entry_slot = static_cast<std::int32_t>(offsetof(PropertyEntry, slot));
    constexpr auto entry_stamp = static_cast<std::int32_t>(offsetof(PropertyEntry, stamp));
    constexpr auto entry_version = static_cast<std::int32_t>(offsetof(PropertyEntry, version));
    constexpr auto entry_kind = static_cast<std::int32_t>(offsetof(PropertyEntry, kind));
    constexpr auto site_state = static_cast<std::int32_t>(offsetof(PropertySite, state));
    Reg const value = take_gpr();
    Reg const shape = take_gpr();
    Label const exit = exit_for(node);
    Reg const spare = take_gpr();
    Label const made = a.label();
    Label const full = a.label();
    if (std::optional<StandingAnswer> const standing = kind != CacheKind::GlobalData ? std::nullopt : standing_answer(site.first, name)) {
        // The global object's own property (`Math`): the realm's global
        // that very object, no lexical declaration made since the answer
        // (one could stand in front of the name), and nothing about the
        // global's properties changed since this was written. Anything
        // else takes the site's own tests below.
        m_embedded.push_back(standing->owner);
        a.mov_imm64(Reg::rdx, reinterpret_cast<std::uint64_t>(m_layout.realm));
        a.mov(Reg::rdx, Mem::at(Reg::rdx));
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(standing->owner));
        a.cmp(Reg::rax, Mem::at(Reg::rdx, m_layout.realm_global));
        a.j(Cond::NotEqual, full);
        a.cmp32(Mem::at(Reg::rdx, m_layout.realm_lexical_generation), static_cast<std::int32_t>(site.first.stamp));
        a.j(Cond::NotEqual, full);
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(standing->version_place));
        a.cmp32(Mem::at(Reg::rax), static_cast<std::int32_t>(standing->version));
        a.j(Cond::NotEqual, full);
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(standing->value_place));
        a.mov(value, Mem::at(Reg::rax));
        a.jmp(made);
    }
    a.bind(full);
    a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(&site));
    a.cmp8(Mem::at(Reg::rax, site_state), PropertySite::Monomorphic);
    a.j(Cond::NotEqual, exit);
    a.cmp8(Mem::at(Reg::rax, entry_kind), static_cast<std::uint8_t>(kind));
    a.j(Cond::NotEqual, exit);
    a.mov_imm64(Reg::rdx, reinterpret_cast<std::uint64_t>(m_layout.realm));
    a.mov(Reg::rdx, Mem::at(Reg::rdx));
    a.mov(value, Mem::at(Reg::rdx, m_layout.realm_global));
    a.mov(shape, Mem::at(value, m_layout.object_shape));
    a.cmp(shape, Mem::at(Reg::rax, entry_shape));
    a.j(Cond::NotEqual, exit);
    if (kind == CacheKind::GlobalData) {
        Label const shared = a.label();
        a.mov32(Reg::rdx, Mem::at(Reg::rdx, m_layout.realm_lexical_generation));
        a.cmp32(Reg::rdx, Mem::at(Reg::rax, entry_stamp));
        a.j(Cond::NotEqual, exit);
        a.test8(Mem::at(shape, m_layout.shape_flags), m_layout.shape_dictionary);
        a.j(Cond::Equal, shared);
        // A dictionary's: the place the answer names still holding the
        // name as a data property at the answer's slot.
        a.mov(shape, Mem::at(shape, m_layout.shape_table));
        a.mov32(Reg::rdx, Mem::at(Reg::rax, entry_version));
        a.lea(Reg::rdx, Mem::at_index(Reg::rdx, Reg::rdx, 2));
        a.mov(spare, Mem::at(shape, m_layout.table_entries_begin));
        a.lea(spare, Mem::at_index(spare, Reg::rdx, 8));
        a.cmp(spare, Mem::at(shape, m_layout.table_entries_end));
        a.j(Cond::AboveOrEqual, exit);
        a.cmp8(Mem::at(spare, m_layout.entry_key_kind), m_layout.key_kind_atom);
        a.j(Cond::NotEqual, exit);
        a.mov_imm64(Reg::rdx, reinterpret_cast<std::uint64_t>(name));
        a.cmp(Reg::rdx, Mem::at(spare, m_layout.entry_key_cell));
        a.j(Cond::NotEqual, exit);
        a.cmp8(Mem::at(spare, m_layout.entry_accessor), 0);
        a.j(Cond::NotEqual, exit);
        a.mov32(Reg::rdx, Mem::at(spare, m_layout.entry_slot));
        a.cmp32(Reg::rdx, Mem::at(Reg::rax, entry_slot));
        a.j(Cond::NotEqual, exit);
        a.bind(shared);
        a.mov32(Reg::rdx, Mem::at(Reg::rax, entry_slot));
        a.mov(value, Mem::at(value, m_layout.object_slots));
        a.mov(value, Mem::at_index(value, Reg::rdx, 8));
        a.bind(made);
        require_made_value(value, exit);
    } else {
        a.mov(value, Mem::at(Reg::rdx, m_layout.realm_global_lexical));
        a.cmp(value, Mem::at(Reg::rax, entry_other));
        a.j(Cond::NotEqual, exit);
        a.mov32(Reg::rdx, Mem::at(Reg::rax, entry_slot));
        a.mov32(spare, static_cast<std::uint32_t>(m_layout.binding_size));
        a.imul32(Reg::rdx, spare);
        a.mov(spare, Mem::at(value, m_layout.env_bindings_begin));
        a.lea(spare, Mem::at_index(spare, Reg::rdx, 1));
        a.cmp(spare, Mem::at(value, m_layout.env_bindings_end));
        a.j(Cond::AboveOrEqual, exit);
        a.cmp8(Mem::at(spare, m_layout.binding_initialized), 0);
        a.j(Cond::Equal, exit);
        a.mov(value, Mem::at(spare, m_layout.binding_import));
        a.test(value, value);
        a.j(Cond::NotEqual, exit);
        a.mov(value, Mem::at(spare, m_layout.binding_value));
        a.test(value, value);
        a.j(Cond::Equal, exit);
    }
    release_dead();
    place(id, value);
}

void GraphWriter::write_frame(Exit const& exit)
{
    // The values in registers first, then the ones in slots (a double
    // from its slot is boxed through a register of its own, which by then
    // nothing else is read from).
    for (int pass = 0; pass < 2; ++pass) {
        for (Write const& write : exit.writes) {
            Node const& value = at(write.from.node);
            Mem const home = reg(write.slot);
            bool const from_slot = write.from.kind == Loc::Slot;
            if (from_slot != (pass == 1))
                continue;
            switch (write.from.kind) {
            case Loc::Constant:
                constant_tagged(Reg::rax, value);
                a.mov(home, Reg::rax);
                break;
            case Loc::Gpr:
                if (value.rep == Rep::Int32) {
                    a.mov32(Reg::rax, static_cast<Reg>(write.from.reg));
                    a.or_(Reg::rax, tag_reg);
                    a.mov(home, Reg::rax);
                } else {
                    a.mov(home, static_cast<Reg>(write.from.reg));
                }
                break;
            case Loc::Xmm:
                box_number(static_cast<Xmm>(write.from.reg), scratch_xmm);
                a.mov(home, Reg::rax);
                break;
            case Loc::Slot:
                if (value.rep == Rep::Float64) {
                    a.movsd(Xmm::xmm0, slot_mem(write.from.slot));
                    box_number(Xmm::xmm0, scratch_xmm);
                } else if (value.rep == Rep::Int32) {
                    a.mov32(Reg::rax, slot_mem(write.from.slot));
                    a.or_(Reg::rax, tag_reg);
                } else {
                    a.mov(Reg::rax, slot_mem(write.from.slot));
                }
                a.mov(home, Reg::rax);
                break;
            default:
                fail();
                break;
            }
        }
    }
}

void GraphWriter::leave_callee(Exit const& exit, bool trace)
{
    // A way out inside a callee built in. The instruction is marked in the
    // callee's code as one optimized code left at, and each call around it
    // as one left inside. Then every frame's values are written where
    // that frame keeps them, the frames the calls would have pushed are
    // made, innermost last, and the innermost goes on in its baseline
    // code at the instruction, entered by a call as the Call would have
    // entered it. Its Return comes back here with the value, which takes
    // the place of the call's operands in the frame below; that frame
    // goes on after its Call the same way, down to the function's own,
    // which goes on in its baseline code like any way out.
    std::size_t const last = exit.frames.size() - 1;
    auto const code_at = [&](std::size_t level) -> CodeBlock const& {
        return level == 0 ? m_block : *m_graph.inlines[exit.frames[level].inlined].callee;
    };
    if (exit.inside != nullptr) {
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(exit.inside));
        a.or8(Mem::at(Reg::rax), exit.flag);
    }
    if (CodeBlock const& innermost = code_at(last); innermost.exit_flags) {
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(&innermost.exit_flags[exit.frames[last].pc]));
        a.or8(Mem::at(Reg::rax), exit.inside != nullptr ? ExitInside : exit.flag);
    }
    for (std::size_t level = 0; level < last; ++level) {
        if (CodeBlock const& code = code_at(level); code.exit_flags) {
            a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(&code.exit_flags[exit.frames[level].pc]));
            a.or8(Mem::at(Reg::rax), ExitInside);
        }
    }
    if (trace) {
        auto const index = static_cast<std::size_t>(&exit - m_exits.data());
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(&m_exit_counts[index]));
        a.add(Mem::at(Reg::rax), 1);
        std::string name = "pc " + std::to_string(exit.frames[last].pc) + " " + opcode_name(code_at(last).code[exit.frames[last].pc].op);
        for (std::size_t level = last; level-- > 0;)
            name += " (in the call at pc " + std::to_string(exit.frames[level].pc) + ")";
        m_exit_names[index] = std::move(name);
    }
    write_frame(exit);
    // The function's own frame as it stands at its call.
    a.lea(top_reg, reg(m_block.register_count + exit.frames[0].operands));
    a.mov32(Mem::at(frame_reg, m_layout.frame_pc), exit.frames[0].pc + 1);
    a.mov(Mem::at(frame_reg, m_layout.frame_stack_top), top_reg);
    for (std::size_t level = 1; level <= last; ++level) {
        InlinedCall const& in = m_graph.inlines[exit.frames[level].inlined];
        a.mov(arg0, interpreter_reg);
        a.mov(arg1, frame_reg);
        a.mov_imm64(arg2, reinterpret_cast<std::uint64_t>(in.call));
        a.mov32(arg3, exit.frames[level].operands);
        a.call(address_of(m_helpers.inline_frame));
        // (A frame that has a call of its own built in goes on after it.)
        a.mov32(Mem::at(Reg::rax, m_layout.frame_pc), level == last ? exit.frames[level].pc : exit.frames[level].pc + 1);
        a.mov(Reg::rdx, Mem::at(Reg::rbp, token_slot));
        a.mov(Mem::at(Reg::rax, m_layout.frame_native_token), Reg::rdx);
        a.mov(frame_reg, Reg::rax);
    }
    for (std::size_t level = last; level >= 1; --level) {
        InlinedCall const& in = m_graph.inlines[exit.frames[level].inlined];
        a.mov(registers_reg, Mem::at(frame_reg, m_layout.frame_registers));
        a.mov(top_reg, Mem::at(frame_reg, m_layout.frame_stack_top));
        std::uint32_t pc = exit.frames[level].pc;
        if (level != last) {
            // The value of the call that was built in here, in place of
            // its operands.
            auto const operands = static_cast<std::int32_t>(m_graph.inlines[exit.frames[level + 1].inlined].argc + 2);
            a.mov(Mem::at(top_reg, -8 * operands), Reg::rax);
            a.sub(top_reg, 8 * (operands - 1));
            ++pc;
        }
        if (!in.callee->jit || pc >= in.callee->code.size()) {
            fail();
            return;
        }
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(in.callee->jit->table[pc]));
        a.call_to(m_trampoline);
    }
    auto const operands = static_cast<std::int32_t>(m_graph.inlines[exit.frames[1].inlined].argc + 2);
    a.mov(top_reg, Mem::at(frame_reg, m_layout.frame_stack_top));
    a.mov(Mem::at(top_reg, -8 * operands), Reg::rax);
    a.sub(top_reg, 8 * (operands - 1));
    a.mov32(Mem::at(frame_reg, m_layout.frame_pc), exit.frames[0].pc + 1);
    a.jmp(m_exit_common);
}

void GraphWriter::tail()
{
    static bool const trace = std::getenv("SASHFOLD_OPT_TRACE") != nullptr;
    if (trace) {
        // (The names by the exits' own order, as the counts are: the
        // exits are written in two passes.)
        m_exit_counts.assign(m_exits.size(), 0);
        m_exit_names.assign(m_exits.size(), std::string());
    }
    auto const room = static_cast<std::int32_t>(m_room);
    for (int pass = 0; pass < 2; ++pass) {
    if (pass == 1)
        mark("steps");
    for (Exit const& exit : m_exits) {
        if (exit.resume != (pass == 1))
            continue;
        a.bind(exit.label);
        if (exit.resume) {
            // The registers that hold values kept in their slots (the ones
            // not written there where they were made), the frame written,
            // the step, and the registers read back.
            for (Loc const& kept : exit.kept) {
                if (m_known != nullptr && m_known->at_definition[kept.node])
                    continue;
                if (kept.kind == Loc::Xmm)
                    a.movsd(slot_mem(kept.slot), static_cast<Xmm>(kept.reg));
                else
                    a.mov(slot_mem(kept.slot), static_cast<Reg>(kept.reg));
            }
            write_frame(exit);
            a.lea(top_reg, reg(m_block.register_count + exit.operands));
            a.mov32(Reg::rax, exit.pc);
            a.call_to(m_step_stub);
            a.cmp32(Mem::at(frame_reg, m_layout.frame_pc), static_cast<std::int32_t>(exit.pc + 1));
            a.j(Cond::NotEqual, m_body_dispatch);
            for (Loc const& kept : exit.kept) {
                if (kept.kind == Loc::Xmm)
                    a.movsd(static_cast<Xmm>(kept.reg), slot_mem(kept.slot));
                else
                    a.mov(static_cast<Reg>(kept.reg), slot_mem(kept.slot));
            }
            Label const leave = a.label();
            if (exit.result >= 0 && exit.result_kind == Exit::Result::Boxed) {
                a.mov(static_cast<Reg>(exit.result), reg(exit.result_slot));
            } else if (exit.result >= 0 && exit.result_kind == Exit::Result::Int32) {
                a.mov(Reg::rax, reg(exit.result_slot));
                a.cmp(Reg::rax, tag_reg);
                a.j(Cond::Below, leave);
                a.mov32(static_cast<Reg>(exit.result), Reg::rax);
            } else if (exit.result >= 0) {
                Xmm const x = static_cast<Xmm>(exit.result);
                Label const is_int = a.label();
                Label const done = a.label();
                a.mov(Reg::rax, reg(exit.result_slot));
                a.cmp(Reg::rax, tag_reg);
                a.j(Cond::AboveOrEqual, is_int);
                a.test(Reg::rax, tag_reg);
                a.j(Cond::Equal, leave);
                a.lea(Reg::rax, Mem::at_index(Reg::rax, tag_reg, 1));
                a.movq(x, Reg::rax);
                a.jmp(done);
                a.bind(is_int);
                a.xorpd(x, x);
                a.cvtsi2sd(x, Reg::rax);
                a.bind(done);
            }
            a.jmp(exit.back);
            if (exit.result >= 0 && exit.result_kind != Exit::Result::Boxed) {
                // (The frame has everything and stands after the
                // instruction: the step left it so.)
                a.bind(leave);
                if (m_block.exit_flags) {
                    a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(&m_block.exit_flags[exit.pc]));
                    a.or8(Mem::at(Reg::rax), 1);
                }
                a.jmp(m_exit_common);
            }
            if (trace)
                m_exit_names[static_cast<std::size_t>(&exit - m_exits.data())] = std::string("pc ") + std::to_string(exit.pc) + " (a step)";
            continue;
        }
        if (exit.frames.size() > 1) {
            leave_callee(exit, trace);
            continue;
        }
        // The instruction marked as one this code left at.
        if (exit.inside != nullptr) {
            a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(exit.inside));
            a.or8(Mem::at(Reg::rax), exit.flag);
        }
        if (m_block.exit_flags) {
            a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(&m_block.exit_flags[exit.pc]));
            a.or8(Mem::at(Reg::rax), exit.inside != nullptr ? ExitInside : exit.flag);
        }
        if (trace) {
            auto const index = static_cast<std::size_t>(&exit - m_exits.data());
            a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(&m_exit_counts[index]));
            a.add(Mem::at(Reg::rax), 1);
            m_exit_names[index] = "pc " + std::to_string(exit.pc) + " " + opcode_name(m_block.code[exit.pc].op) + " by " + exit.what;
        }
        write_frame(exit);
        a.lea(top_reg, reg(m_block.register_count + exit.operands));
        a.mov32(Mem::at(frame_reg, m_layout.frame_pc), exit.pc);
        a.jmp(m_exit_common);
    }
    }
    // The way into a callee's baseline code for a way out inside a callee
    // built in: the room its Return gives back, then the instruction (rax).
    a.bind(m_trampoline);
    a.sub(Reg::rsp, 8 + shadow_space);
    a.jmp(Reg::rax);
    // A Return of a frame this run of the code called: the room given
    // back, with what the call's entry took under the return address.
    mark("ways");
    a.bind(m_return_tail);
    a.add(Reg::rsp, 8 + shadow_space + room);
    a.ret();
    // The ways in: the room made under the stack pointer, then the block.
    for (BlockId b = 0; b < m_graph.blocks.size(); ++b) {
        Block const& block = m_graph.blocks[b];
        if (!block.reached || block.inner || !(block.from_frame || block.pc == 0))
            continue;
        a.bind(m_enter[b]);
        if (room != 0)
            a.sub(Reg::rsp, room);
        if (m_graph.pin != nullptr) {
            // The code names values of bindings of one scope: a frame of
            // a closure whose scope leads elsewhere goes on in the
            // baseline's code, and the block is marked, so that the next
            // writing names none.
            Label const ours = a.label();
            a.mov(Reg::rax, Mem::at(frame_reg, m_layout.frame_function));
            a.mov(Reg::rax, Mem::at(Reg::rax, m_layout.function_scope));
            for (std::uint32_t i = 0; i < m_graph.pin_hops; ++i)
                a.mov(Reg::rax, Mem::at(Reg::rax, m_layout.env_outer));
            a.mov_imm64(Reg::rdx, reinterpret_cast<std::uint64_t>(m_graph.pin));
            a.cmp(Reg::rax, Reg::rdx);
            a.j(Cond::Equal, ours);
            a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(&m_block.scope_varies));
            a.mov8(Mem::at(Reg::rax), 1);
            a.mov32(Mem::at(frame_reg, m_layout.frame_pc), block.pc);
            a.jmp(m_exit_common);
            a.bind(ours);
        }
        a.jmp(m_block_label[b]);
    }
    // And the ways out the baseline's templates take: the room given back
    // first, since what they go to is written for the stack without it.
    a.bind(m_body_dispatch);
    if (room != 0)
        a.add(Reg::rsp, room);
    a.jmp(m_dispatch);
    a.bind(m_body_left);
    if (room != 0)
        a.add(Reg::rsp, room);
    a.jmp(m_left);
    // An instruction's place a template names and this code has none for
    // (it is never gone to: the template's own test says so).
    bool unplaced = false;
    for (std::uint32_t pc = 0; pc < m_count; ++pc) {
        if (!a.bound(m_at[pc])) {
            a.bind(m_at[pc]);
            unplaced = true;
        }
    }
    if (unplaced)
        a.jmp(m_body_dispatch);
    // On in the baseline's code at the frame's instruction, by way of the
    // count kept of exits.
    a.bind(m_exit_common);
    if (room != 0)
        a.add(Reg::rsp, room);
    constexpr auto exits = static_cast<std::int32_t>(offsetof(Tier, exits));
    Label const go = a.label();
    a.mov_imm64(Reg::rdx, reinterpret_cast<std::uint64_t>(&m_block.tier));
    a.add(Mem::at(Reg::rdx, exits), 1);
    if (m_helpers.drop_optimized != nullptr) {
        // Left this way too often, the code was written against what no
        // longer holds: the engine stops entering it.
        a.cmp32(Mem::at(Reg::rdx, exits), exits_before_rewrite);
        a.j(Cond::NotEqual, go);
        a.mov(arg0, interpreter_reg);
        a.mov_imm64(arg1, reinterpret_cast<std::uint64_t>(&m_block));
        a.call(address_of(m_helpers.drop_optimized));
    }
    a.bind(go);
    a.mov32(Reg::rax, Mem::at(frame_reg, m_layout.frame_pc));
    a.mov_imm64(Reg::rdx, reinterpret_cast<std::uint64_t>(m_baseline.table));
    a.jmp(Mem::at_index(Reg::rdx, Reg::rax, 8));
}

void GraphWriter::placed(std::byte const* base, std::size_t size)
{
#if !defined(_WIN32)
    // SASHFOLD_JIT_DUMP=<dir>: the function's code written there as it is
    // made (`objdump -D -b binary -m i386:x86-64`), and beside it where
    // each instruction's code begins.
    static char const* const dump = std::getenv("SASHFOLD_JIT_DUMP");
    if (dump != nullptr) {
        char stem[96];
        std::snprintf(stem, sizeof stem, "/graph-%u-%p", m_block.function != nullptr ? m_block.function->source_start : 0u, static_cast<void const*>(base));
        if (std::FILE* out = std::fopen((std::string(dump) + stem + ".bin").c_str(), "wb")) {
            std::fwrite(base, 1, size, out);
            std::fclose(out);
        }
        if (std::FILE* out = std::fopen((std::string(dump) + stem + ".map").c_str(), "w")) {
            std::fprintf(out, "0 prologue\n");
            for (auto const& [offset, id] : m_node_starts) {
                Node const& node = at(id);
                std::fprintf(out, "%x n%u %s pc %u%s %s\n", offset, id, op_name(node.op), node.pc, node.inlined == no_inline ? "" : " (built in)",
                    opcode_name(code_of(node).code[node.pc].op));
            }
            std::fprintf(out, "%x late\n", m_body_end);
            for (auto const& [offset, next] : m_marks)
                std::fprintf(out, "%x %s\n", offset, next);
            std::fclose(out);
        }
    }
    // SASHFOLD_JIT_PERF=1: the function's code in the map file perf reads.
    static bool const perf_map = std::getenv("SASHFOLD_JIT_PERF") != nullptr;
    if (!perf_map)
        return;
    char path[64];
    std::snprintf(path, sizeof path, "/tmp/perf-%ld.map", static_cast<long>(::getpid()));
    std::FILE* const map = std::fopen(path, "a");
    if (map == nullptr)
        return;
    std::string name = "anonymous";
    if (m_block.function != nullptr && m_block.function->name != nullptr)
        name = m_block.function->name->to_utf8();
    name += "@" + std::to_string(m_block.function != nullptr ? m_block.function->source_start : 0u);
    auto const start = reinterpret_cast<std::uintptr_t>(base);
    std::fprintf(map, "%zx %zx %s|graph-prologue\n", start, static_cast<std::size_t>(m_body_start), name.c_str());
    // A line per node: the instruction it was made for ('+' the graph's
    // own code, '~' the baseline's code for an instruction the graph has
    // no node for, '>' an instruction of a callee built in, whose pc that
    // is), then the node's own name.
    for (std::size_t i = 0; i < m_node_starts.size(); ++i) {
        std::uint32_t const from = m_node_starts[i].first;
        std::uint32_t const to = i + 1 < m_node_starts.size() ? m_node_starts[i + 1].first : m_body_end;
        Node const& node = at(m_node_starts[i].second);
        if (to <= from || from < m_body_start)
            continue;
        CodeBlock const& code = code_of(node);
        char const* const instruction = node.pc < code.code.size() ? opcode_name(code.code[node.pc].op) : "?";
        std::fprintf(map, "%zx %zx %s|%u|%c%s:%s\n", start + from, static_cast<std::size_t>(to - from), name.c_str(), node.pc,
            node.inlined != no_inline ? '>' : node.op == Op::Generic ? '~' : '+', instruction, graph::op_name(node.op));
    }
    // What follows the instructions' code, part by part.
    std::uint32_t from = m_body_end;
    char const* part = "late";
    for (auto const& [offset, next] : m_marks) {
        if (offset > from)
            std::fprintf(map, "%zx %zx %s|graph-%s\n", start + from, static_cast<std::size_t>(offset - from), name.c_str(), part);
        from = std::max(from, offset);
        part = next;
    }
    if (size > from)
        std::fprintf(map, "%zx %zx %s|graph-%s\n", start + from, size - from, name.c_str(), part);
    std::fclose(map);
#else
    static_cast<void>(base);
    static_cast<void>(size);
#endif
}

}

namespace {

// SASHFOLD_NAMED_BINDINGS=0: every binding read where it lies, as before
// the code named any.
bool named_bindings()
{
    static bool const on = [] {
        char const* const asked = std::getenv("SASHFOLD_NAMED_BINDINGS");
        return asked == nullptr || asked[0] != '0';
    }();
    return on;
}

// SASHFOLD_WALK_NODES=0: a for-of's and an array pattern's walk of a plain
// array left to the baseline's code, as before there were nodes for it.
bool walk_nodes()
{
    static bool const on = [] {
        char const* const asked = std::getenv("SASHFOLD_WALK_NODES");
        return asked == nullptr || asked[0] != '0';
    }();
    return on;
}

}

std::unique_ptr<Code> compile_graph(CodeBlock const& block, FeedbackVector* feedback, Layout const& layout, Helpers const& helpers, CodeSpace& space,
    ArrayWalk const* walk, ScopeFacts const* scope)
{
    if (!block.jit || block.register_count > 255)
        return nullptr;
    graph::Kernels kernels;
    if (layout.kernels) {
        kernels.sqrt = reinterpret_cast<void const*>(layout.kernel_sqrt);
        kernels.abs = reinterpret_cast<void const*>(layout.kernel_abs);
        kernels.floor = reinterpret_cast<void const*>(layout.kernel_floor);
        kernels.imul = reinterpret_cast<void const*>(layout.kernel_imul);
        kernels.max = reinterpret_cast<void const*>(layout.kernel_max);
        kernels.hypot = reinterpret_cast<void const*>(layout.kernel_hypot);
        if (layout.typed && layout.lookups && layout.function_quick != 0 && layout.quick_typed_length != nullptr) {
            kernels.typed_length = layout.quick_typed_length;
            kernels.prototype_epoch = layout.prototype_epoch;
        }
        if (layout.collections) {
            kernels.map_get = layout.quick_map_get;
            kernels.map_has = layout.quick_map_has;
            kernels.set_has = layout.quick_set_has;
            kernels.class_map = layout.class_map;
            kernels.class_set = layout.class_set;
        }
        kernels.min = reinterpret_cast<void const*>(layout.kernel_min);
        kernels.rounds = layout.rounds;
        kernels.quick = layout.function_quick != 0;
        if (layout.lookups && layout.cell_kind != 0 && layout.string_length != 0 && layout.realm != nullptr && layout.prototype_epoch != nullptr) {
            kernels.string_member = layout.string_member;
            kernels.string_member_of = layout.string_member_of;
            kernels.string_realm = *static_cast<void const* const*>(layout.realm);
            kernels.length_name = layout.length_name;
        }
    }
    // A plain array's walk in place, while the realm's array iteration is
    // as it was born.
    if (walk != nullptr && layout.arrays && layout.lookups && layout.realm != nullptr && layout.prototype_epoch != nullptr && walk_nodes())
        kernels.walk = walk;
    // The values of a module's bindings named in the code, when the
    // engine says whose scope the code is written for.
    if (scope != nullptr && scope->scope != nullptr && layout.scopes && layout.pushes && !block.scope_varies && named_bindings()) {
        kernels.scope = scope->scope;
        kernels.realm = scope->realm;
    }
    if (block.scope_varies && std::getenv("SASHFOLD_OPT_TRACE") != nullptr)
        std::fprintf(stderr, "opt: the function at %u names no bindings: closures of several scopes run it\n",
            block.function != nullptr ? block.function->source_start : 0u);
    static bool const trace = std::getenv("SASHFOLD_OPT_TRACE") != nullptr;
    auto const refused = [&](char const* why, std::uint32_t line) {
        if (trace)
            std::fprintf(stderr, "opt: the graph compiler does not take the function at %u: %s (%u)\n",
                block.function != nullptr ? block.function->source_start : 0u, why, line);
        return nullptr;
    };
    std::optional<graph::Graph> graph = graph::build(block, feedback, layout.kernels ? &kernels : nullptr, loop_entries());
    if (!graph)
        return refused("no graph", 0);
    graph::optimize(*graph);
    // SASHFOLD_GRAPH_PRINT=<where a function's source begins>: its graph
    // as text, each time code is written for it.
    static char const* const print_at = std::getenv("SASHFOLD_GRAPH_PRINT");
    if (print_at != nullptr && block.function != nullptr && std::strtoul(print_at, nullptr, 10) == block.function->source_start)
        std::fprintf(stderr, "graph of the function at %u:\n%s", block.function->source_start, graph->print().c_str());
    if (trace) {
        // What the graph has no nodes for, by instruction: each is the
        // baseline's code with every value stored to the frame around it.
        std::string left;
        for (graph::Block const& b : graph->blocks) {
            if (!b.reached)
                continue;
            for (graph::NodeId const id : b.nodes) {
                graph::Node const& node = (*graph)[id];
                if (node.op != graph::Op::Generic && node.op != graph::Op::Leave)
                    continue;
                CodeBlock const& code = node.inlined == graph::no_inline ? block : *graph->inlines[node.inlined].callee;
                Instruction const& ins = code.code[node.pc];
                left += ' ';
                left += node.op == graph::Op::Leave ? "leave:" : "";
                left += opcode_name(ins.op);
                if (ins.op == Opcode::Binary || ins.op == Opcode::Unary)
                    left += "." + std::to_string(ins.a);
                left += node.inlined == graph::no_inline ? "@" : "@in:";
                left += std::to_string(node.pc);
            }
        }
        std::fprintf(stderr, "graph: the function at %u has no nodes for:%s\n", block.function != nullptr ? block.function->source_start : 0u, left.c_str());
        static bool const whole = std::strcmp(std::getenv("SASHFOLD_OPT_TRACE"), "2") == 0;
        if (whole)
            std::fputs(graph->print().c_str(), stderr);
    }
    // Written once to learn which values are read back from slots, then
    // for good with those values stored where they are made.
    GraphWriter first(block, feedback, layout, helpers, space, *graph, nullptr);
    if (!first.prepare())
        return refused("not prepared", 0);
    first.write();
    if (first.failed())
        return refused("the first writing", first.failed_at());
    Spills const spills = first.found();
    GraphWriter second(block, feedback, layout, helpers, space, *graph, &spills);
    if (!second.prepare())
        return refused("not prepared again", 0);
    std::unique_ptr<Code> code = second.write_graph();
    if (!code)
        return refused("the second writing", second.failed_at());
    return code;
}

#else

std::unique_ptr<Code> compile_graph(CodeBlock const&, FeedbackVector*, Layout const&, Helpers const&, CodeSpace&, ArrayWalk const*, ScopeFacts const*)
{
    return nullptr;
}

#endif

}
