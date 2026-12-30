#include "js/jit/Graph.h"

#include "js/Ast.h"
#include "js/Feedback.h"
#include "js/Object.h"
#include "js/Shape.h"
#include "js/Value.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>

namespace sashfold::js::jit::graph {

char const* op_name(Op op)
{
    switch (op) {
#define SASHFOLD_GRAPH_OP_NAME(name) \
    case Op::name:                  \
        return #name;
        SASHFOLD_GRAPH_OPS(SASHFOLD_GRAPH_OP_NAME)
#undef SASHFOLD_GRAPH_OP_NAME
    }
    return "?";
}

namespace {

// One local's or one operand's value as the builder follows it: the node
// that holds it (no_node: nothing but the frame's slot does), and whether
// the frame's slot holds it too.
struct Entry {
    NodeId node = no_node;
    bool synced = true;
};

struct Environment {
    std::vector<Entry> locals;
    std::vector<Entry> stack;
};

// Whether an instruction the builder leaves to the baseline may write a
// register of the frame. The ones known not to are named; any other is
// taken to.
bool writes_registers(Opcode op)
{
    switch (op) {
    case Opcode::GetName:
    case Opcode::TypeofName:
    case Opcode::GetMemberNamed:
    case Opcode::GetMember:
    case Opcode::PutMemberNamed:
    case Opcode::PutMemberNamedKeep:
    case Opcode::PutMember:
    case Opcode::PutMemberKeep:
    case Opcode::GetMemberUpdate:
    case Opcode::Binary:
    case Opcode::Unary:
    case Opcode::ToNumeric:
    case Opcode::Inc:
    case Opcode::Dec:
    case Opcode::ToPropertyKey:
    case Opcode::ToString:
    case Opcode::StringConcat:
    case Opcode::RequireObjectCoercible:
    case Opcode::Call:
    case Opcode::New:
    case Opcode::NewArrayLiteral:
    case Opcode::ArrayPush:
    case Opcode::ArrayHole:
    case Opcode::ArraySpread:
    case Opcode::NewObject:
    case Opcode::DefinePropertyNamed:
    case Opcode::DefinePropertyDyn:
    case Opcode::MakeClosure:
    case Opcode::NewRegExp:
    case Opcode::TemplateObject:
    case Opcode::GetScoped:
    case Opcode::SetScoped:
    case Opcode::InitScoped:
    case Opcode::LoadThis:
    case Opcode::LoadNewTarget:
    case Opcode::LoadArgument:
    case Opcode::RestArguments:
    case Opcode::PushEnv:
    case Opcode::PushBlockEnv:
    case Opcode::PopEnv:
    case Opcode::PushConstant:
    case Opcode::PushBigInt:
    case Opcode::PushInt:
    case Opcode::Step:
    case Opcode::Throw:
    case Opcode::Nop:
        return false;
    default:
        return true;
    }
}

// The instructions the builder has nodes of its own for (one of them may
// still be left to the baseline, case by case).
bool is_modeled(Opcode op)
{
    switch (op) {
    case Opcode::PushUndefined:
    case Opcode::PushNull:
    case Opcode::PushTrue:
    case Opcode::PushFalse:
    case Opcode::PushEmpty:
    case Opcode::PushInt:
    case Opcode::PushConstant:
    case Opcode::Pop:
    case Opcode::Dup:
    case Opcode::Over:
    case Opcode::Swap:
    case Opcode::LoadReg:
    case Opcode::StoreReg:
    case Opcode::StoreRegKeep:
    case Opcode::GetLocal:
    case Opcode::SetLocal:
    case Opcode::LoadArgument:
    case Opcode::Jump:
    case Opcode::JumpIfTrue:
    case Opcode::JumpIfFalse:
    case Opcode::JumpIfTrueKeep:
    case Opcode::JumpIfFalseKeep:
    case Opcode::JumpIfNullish:
    case Opcode::JumpIfNotNullishKeep:
    case Opcode::JumpIfNotUndefined:
    case Opcode::JumpIfEmpty:
    case Opcode::Return:
    case Opcode::Step:
    case Opcode::Nop:
    case Opcode::LoadThis:
    case Opcode::GetScoped:
    case Opcode::SetScoped:
    case Opcode::GetName:
    case Opcode::GetMemberNamed:
    case Opcode::Call:
    case Opcode::GetMember:
    case Opcode::PutMember:
    case Opcode::PutMemberKeep:
        return true;
    default:
        return false;
    }
}

bool is_truth_jump(Opcode op)
{
    return op == Opcode::JumpIfTrue || op == Opcode::JumpIfFalse || op == Opcode::JumpIfTrueKeep || op == Opcode::JumpIfFalseKeep;
}

bool is_conditional_jump(Opcode op)
{
    switch (op) {
    case Opcode::JumpIfTrue:
    case Opcode::JumpIfFalse:
    case Opcode::JumpIfTrueKeep:
    case Opcode::JumpIfFalseKeep:
    case Opcode::JumpIfNullish:
    case Opcode::JumpIfNotNullishKeep:
    case Opcode::JumpIfNotUndefined:
    case Opcode::JumpIfEmpty:
        return true;
    default:
        return false;
    }
}

// An instruction after which the next one starts a block of its own.
bool ends_block(Opcode op)
{
    return op == Opcode::Jump || op == Opcode::Return || op == Opcode::Throw || op == Opcode::Switch || op == Opcode::ForOfNext
        || is_conditional_jump(op);
}

class Builder {
public:
    Builder(CodeBlock const& code, FeedbackVector* feedback, Kernels const* kernels, bool loop_entries)
        : m_code(code)
        , m_feedback(feedback)
        , m_kernels(kernels)
        , m_count(static_cast<std::uint32_t>(code.code.size()))
        , m_loop_entries(loop_entries)
    {
    }

    std::optional<Graph> run()
    {
        if (m_code.is_generator || m_code.is_async || m_count == 0 || m_count > 4000 || m_code.register_count > 255 || !analyze(false))
            return std::nullopt;
        m_graph.locals = m_code.register_count;
        count_own_envs();
        for (BlockId b = 0; b < m_graph.blocks.size(); ++b)
            m_order.push_back(b);
        for (std::uint32_t pc = 0; pc < m_count; ++pc) {
            if (m_block_at[pc] == no_block)
                continue;
            m_block = m_block_at[pc];
            if (!enter(pc))
                continue; // nothing comes here
            for (std::uint32_t at = pc; at < m_count; ++at) {
                if (at != pc && m_block_at[at] != no_block) {
                    // The code runs on into the next block.
                    add(Op::Jump, Rep::None, at);
                    edge(at);
                    break;
                }
                if (!instruction(at))
                    return std::nullopt;
                if (m_ended)
                    break;
            }
        }
        reorder();
        return std::move(m_graph);
    }

private:
    // ---- what is known of the bytecode before the graph is made: of the
    // function's own, or (`inner`) of a callee's that is being built in,
    // which is given blocks for its jumps' targets alone and is refused
    // when it has a loop or anything entered from outside the graph.
    bool analyze(bool inner);
    // The blocks put in the order their code is written.
    void reorder();
    BlockId new_block(std::uint32_t pc, bool inner)
    {
        auto const id = static_cast<BlockId>(m_graph.blocks.size());
        Block block;
        block.pc = pc;
        block.inner = inner;
        m_graph.blocks.push_back(std::move(block));
        m_out.resize(m_graph.blocks.size());
        m_has_out.resize(m_graph.blocks.size(), false);
        m_loop_phis.resize(m_graph.blocks.size());
        m_out_reads.resize(m_graph.blocks.size());
        return id;
    }
    // The way into the loop whose header is being entered (m_block, at
    // `pc`, with `depth` operands) for a frame that is running the loop in
    // the baseline's code: a block that has everything in the frame and
    // jumps to the header. The header's phis read their values on that
    // way from the frame.
    BlockId entry_block(std::uint32_t pc, std::uint32_t depth)
    {
        BlockId const header = m_block;
        BlockId const id = new_block(pc, false);
        Block& block = m_graph.blocks[id];
        block.from_frame = true;
        block.reached = true;
        block.entry = true;
        block.successors.push_back(header);
        if (!left_at(pc)) {
            FrameState state;
            state.pc = pc;
            state.first = static_cast<std::uint32_t>(m_graph.state_values.size());
            state.locals = m_code.register_count;
            state.operands = depth;
            m_graph.state_values.insert(m_graph.state_values.end(), state.locals + state.operands, no_node);
            block.entry_state = static_cast<std::uint32_t>(m_graph.states.size());
            m_graph.states.push_back(state);
        }
        Node jump;
        jump.op = Op::Jump;
        jump.pc = pc;
        jump.block = id;
        block.nodes.push_back(static_cast<NodeId>(m_graph.nodes.size()));
        m_graph.nodes.push_back(jump);
        m_graph.blocks[header].predecessors.push_back(id);
        Environment env;
        env.locals.assign(m_code.register_count, Entry {});
        env.stack.assign(depth, Entry {});
        m_out[id] = std::move(env);
        m_has_out[id] = true;
        m_order.push_back(id);
        return id;
    }
    struct Loop {
        std::uint32_t end = 0; // the last jump back to the header
        std::vector<bool> assigned; // the registers written in it
        bool clobbered = false; // an instruction in it may write any register
    };

    // ---- nodes
    NodeId add(Op op, Rep rep, std::uint32_t pc, NodeId first = no_node, NodeId second = no_node, std::uint64_t bits = 0, std::uint8_t aux = 0)
    {
        return add_to(m_block, false, op, rep, pc, first, second, bits, aux);
    }
    // A node at the end of a block (before the node that ends it, when
    // `before_end`): what a join asks of the blocks that lead to it.
    NodeId add_to(BlockId block, bool before_end, Op op, Rep rep, std::uint32_t pc, NodeId first, NodeId second, std::uint64_t bits, std::uint8_t aux)
    {
        Node node;
        node.op = op;
        node.rep = rep;
        node.aux = aux;
        node.pc = pc;
        node.inputs[0] = first;
        node.inputs[1] = second;
        node.bits = bits;
        node.block = block;
        node.inlined = m_inline != nullptr ? m_inline->index : no_inline;
        auto const id = static_cast<NodeId>(m_graph.nodes.size());
        m_graph.nodes.push_back(node);
        std::vector<NodeId>& nodes = m_graph.blocks[block].nodes;
        if (before_end && !nodes.empty())
            nodes.insert(nodes.end() - 1, id);
        else
            nodes.push_back(id);
        return id;
    }
    NodeId constant(std::uint64_t bits, void const* source = nullptr, bool source32 = false)
    {
        NodeId const id = add(Op::Constant, Rep::Tagged, m_pc, no_node, no_node, bits);
        m_graph[id].source = source;
        m_graph[id].source32 = source32;
        return id;
    }
    // A constant made of another, held another way: read from the same place.
    NodeId constant_like(Node const& from, BlockId block, bool before_end, Rep rep, std::uint64_t bits)
    {
        NodeId const id = add_to(block, before_end, Op::Constant, rep, from.pc, no_node, no_node, bits, 0);
        m_graph[id].source = from.source;
        m_graph[id].source32 = from.source32;
        return id;
    }
    // The frame as the baseline has it before the instruction at hand, for
    // a node that may leave there.
    // Inside a callee built in it is the frame the callee would have had
    // (every value of it written on the way out: no frame holds any yet),
    // above the caller's as it stood at the call.
    std::uint32_t state()
    {
        if (m_inline != nullptr && m_inline->rereads)
            return m_inline->state;
        if (m_state != no_state && m_state_pc == m_pc && m_state_version == m_version)
            return m_state;
        FrameState made;
        made.pc = m_pc;
        if (m_inline != nullptr) {
            made.inlined = m_inline->index;
            made.parent = m_inline->state;
        }
        made.first = static_cast<std::uint32_t>(m_graph.state_values.size());
        made.locals = static_cast<std::uint32_t>(m_env.locals.size());
        made.operands = static_cast<std::uint32_t>(m_env.stack.size());
        for (Entry const& entry : m_env.locals)
            m_graph.state_values.push_back(entry.synced ? no_node : entry.node);
        for (Entry const& entry : m_env.stack)
            m_graph.state_values.push_back(entry.synced ? no_node : entry.node);
        m_graph.states.push_back(made);
        m_state = static_cast<std::uint32_t>(m_graph.states.size() - 1);
        m_state_pc = m_pc;
        m_state_version = m_version;
        return m_state;
    }
    NodeId checked(Op op, Rep rep, NodeId input, NodeId second = no_node, std::uint64_t bits = 0, std::uint8_t aux = 0)
    {
        std::uint32_t const before = state();
        NodeId const id = add(op, rep, m_pc, input, second, bits, aux);
        m_graph[id].state = before;
        return id;
    }

    // ---- values
    void touch() { ++m_version; }
    std::uint32_t slot_of_local(std::uint32_t index) const { return index; }
    std::uint32_t slot_of_operand(std::size_t index) const { return m_at->register_count + static_cast<std::uint32_t>(index); }
    // The node that holds an entry's value: read back from the frame when
    // only the frame has it.
    NodeId node_of(Entry& entry, std::uint32_t slot)
    {
        if (entry.node == no_node && m_inline != nullptr) {
            // (A callee built in has no frame to read from.)
            m_inline->failed = true;
            entry.node = constant(Value::ValueUndefined);
        }
        if (entry.node == no_node) {
            entry.node = add(Op::FrameSlot, Rep::Tagged, m_pc, no_node, no_node, slot);
            entry.synced = true;
            touch();
        }
        return entry.node;
    }
    NodeId top_node(std::size_t below = 0)
    {
        std::size_t const index = m_env.stack.size() - 1 - below;
        return node_of(m_env.stack[index], slot_of_operand(index));
    }
    void push(NodeId node)
    {
        m_env.stack.push_back(Entry { node, false });
        touch();
    }
    void pop(std::size_t count = 1)
    {
        m_env.stack.resize(m_env.stack.size() - count);
        touch();
    }
    bool is_constant(NodeId id) const { return m_graph[id].op == Op::Constant && m_graph[id].rep == Rep::Tagged; }
    static bool int32_bits(std::uint64_t bits) { return (bits & Value::NumberTag) == Value::NumberTag; }
    static bool number_bits(std::uint64_t bits) { return (bits & Value::NumberTag) != 0; }
    // A value as the engine boxes it, as an int32's 32 bits, as a double.
    // The last two answer no_node for a value that cannot be one, and
    // check a tagged one (leaving when it is not).
    NodeId tagged(NodeId id) { return tagged_in(m_block, false, id); }
    NodeId tagged_in(BlockId block, bool before_end, NodeId id)
    {
        Node const node = m_graph[id];
        switch (node.rep) {
        case Rep::Int32:
            if (node.op == Op::Constant)
                return constant_like(node, block, before_end, Rep::Tagged, Value::NumberTag | (node.bits & 0xFFFFFFFFu));
            return add_to(block, before_end, Op::TagInt32, Rep::Tagged, node.pc, id, no_node, 0, 0);
        case Rep::Float64:
            if (node.op == Op::Constant) {
                double number = 0;
                std::memcpy(&number, &node.bits, sizeof number);
                return constant_like(node, block, before_end, Rep::Tagged, Value::number(number).bits());
            }
            return add_to(block, before_end, Op::TagFloat64, Rep::Tagged, node.pc, id, no_node, 0, 0);
        case Rep::Bool:
            return add_to(block, before_end, Op::TagBool, Rep::Tagged, node.pc, id, no_node, 0, 0);
        default:
            return id;
        }
    }
    NodeId int32_of(NodeId id)
    {
        Node const node = m_graph[id];
        if (node.rep == Rep::Int32)
            return id;
        if (node.rep != Rep::Tagged)
            return no_node;
        if (node.op == Op::Constant)
            return int32_bits(node.bits) ? constant_like(node, m_block, false, Rep::Int32, node.bits & 0xFFFFFFFFu) : no_node;
        if (node.op == Op::TagInt32)
            return node.inputs[0];
        if (node.op == Op::TagFloat64 || node.op == Op::TagBool)
            return no_node;
        return checked(Op::CheckInt32, Rep::Int32, id);
    }
    NodeId float64_of(NodeId id)
    {
        Node const node = m_graph[id];
        if (node.rep == Rep::Float64)
            return id;
        if (node.rep == Rep::Int32) {
            if (node.op == Op::Constant) {
                double const number = static_cast<double>(static_cast<std::int32_t>(node.bits));
                std::uint64_t bits = 0;
                std::memcpy(&bits, &number, sizeof bits);
                return constant_like(node, m_block, false, Rep::Float64, bits);
            }
            return add(Op::Int32ToFloat64, Rep::Float64, m_pc, id);
        }
        if (node.rep != Rep::Tagged)
            return no_node;
        if (node.op == Op::Constant) {
            if (!number_bits(node.bits))
                return no_node;
            Value value;
            std::memcpy(static_cast<void*>(&value), &node.bits, sizeof value);
            double const number = value.as_number();
            std::uint64_t bits = 0;
            std::memcpy(&bits, &number, sizeof bits);
            return constant_like(node, m_block, false, Rep::Float64, bits);
        }
        if (node.op == Op::TagFloat64)
            return node.inputs[0];
        if (node.op == Op::TagInt32)
            return add(Op::Int32ToFloat64, Rep::Float64, m_pc, node.inputs[0]);
        if (node.op == Op::TagBool)
            return no_node;
        return checked(Op::CheckNumber, Rep::Float64, id);
    }
    // Every entry that names `from` names `to` from here on: a check's
    // answer stands for the value it checked.
    void rename(NodeId from, NodeId to)
    {
        if (from == to || to == no_node)
            return;
        for (Entry& entry : m_env.locals) {
            if (entry.node == from)
                entry.node = to;
        }
        for (Entry& entry : m_env.stack) {
            if (entry.node == from)
                entry.node = to;
        }
        touch();
    }
    // The value a node stands for, behind the checks and the boxings that
    // only say more of it or hold it another way.
    NodeId origin(NodeId id) const
    {
        while (id != no_node) {
            Node const& node = m_graph[id];
            if (node.op != Op::CheckInt32 && node.op != Op::CheckNumber && node.op != Op::CheckNotHole && node.op != Op::TagInt32
                && node.op != Op::TagFloat64 && node.op != Op::TagBool)
                break;
            id = node.inputs[0];
        }
        return id;
    }
    // Whether optimized code left at the instruction before (not inside a
    // call built in there, which marks the call another way), and whether
    // it left there with a double too far from zero to cut to an int32.
    bool left_at(std::uint32_t pc) const { return m_at->exit_flags && (m_at->exit_flags[pc] & (ExitLeft | ExitWide)) != 0; }
    bool key_at(std::uint32_t pc) const { return m_at->exit_flags && (m_at->exit_flags[pc] & ExitKey) != 0; }
    bool wide_at(std::uint32_t pc) const { return m_at->exit_flags && (m_at->exit_flags[pc] & ExitWide) != 0; }
    // Whether the instruction has a site that has seen nothing, and
    // optimized code has not been out at it: it has never run.
    bool never_ran(std::uint32_t pc, Instruction const& ins) const
    {
        if (m_sites == nullptr || ins.site == no_site || (m_at->exit_flags && m_at->exit_flags[pc] != 0))
            return false;
        switch (ins.op) {
        case Opcode::Binary:
            return m_sites->operands(ins.site) == 0;
        case Opcode::GetMemberNamed:
        case Opcode::GetName:
            return m_sites->property(ins.site).state == PropertySite::Empty && !m_sites->property(ins.site).on_string;
        case Opcode::Call: {
            CallSite const& site = m_sites->call(ins.site);
            return site.target == nullptr && !site.many;
        }
        case Opcode::GetMember:
        case Opcode::PutMember:
        case Opcode::PutMemberKeep:
            return m_sites->element(ins.site).kinds == 0;
        default:
            return false;
        }
    }
    // A value as the int32 the bit operators make of it: an int32 as it
    // is, a double cut to its integer (leaving when that is no int32), a
    // tagged value checked for an int32 or, where the site has had
    // doubles, taken for a number and cut.
    NodeId truncated_of(NodeId id, bool doubles_seen)
    {
        Node const node = m_graph[id];
        if (node.rep == Rep::Float64) {
            if (node.op == Op::Constant) {
                double number = 0;
                std::memcpy(&number, &node.bits, sizeof number);
                // (Its low 32 bits, as the code cuts one at run time.)
                if (!(number > -9007199254740992.0 && number < 9007199254740992.0))
                    return no_node;
                return add(Op::Constant, Rep::Int32, m_pc, no_node, no_node, static_cast<std::uint32_t>(static_cast<std::uint64_t>(static_cast<std::int64_t>(number))));
            }
            return checked(Op::Float64Truncate, Rep::Int32, id);
        }
        if (node.rep != Rep::Tagged)
            return int32_of(id);
        if (node.op == Op::TagFloat64)
            return checked(Op::Float64Truncate, Rep::Int32, node.inputs[0]);
        if (doubles_seen && node.op != Op::Constant && node.op != Op::TagInt32 && node.op != Op::TagBool) {
            NodeId const number = checked(Op::CheckNumber, Rep::Float64, id);
            return checked(Op::Float64Truncate, Rep::Int32, number);
        }
        return int32_of(id);
    }
    // Whether a node's value can be the hole a local holds before its
    // declaration has run.
    bool may_be_hole(NodeId id) const
    {
        Node const& node = m_graph[id];
        if (node.op == Op::Constant)
            return node.rep == Rep::Tagged && node.bits == Value::ValueEmpty;
        return node.op == Op::FrameSlot || node.op == Op::Phi;
    }

    // ---- the frame
    // Every value the frame's slots do not hold stored there.
    void sync_all() { sync_in(m_block, false, m_env); }
    void sync_in(BlockId block, bool before_end, Environment& env)
    {
        for (std::size_t i = 0; i < env.locals.size(); ++i) {
            Entry& entry = env.locals[i];
            if (entry.node != no_node && !entry.synced)
                add_to(block, before_end, Op::StoreFrameSlot, Rep::None, m_graph.blocks[block].pc, entry.node, no_node, slot_of_local(static_cast<std::uint32_t>(i)), 0);
            entry.synced = true;
        }
        for (std::size_t i = 0; i < env.stack.size(); ++i) {
            Entry& entry = env.stack[i];
            if (entry.node != no_node && !entry.synced)
                add_to(block, before_end, Op::StoreFrameSlot, Rep::None, m_graph.blocks[block].pc, entry.node, no_node, slot_of_operand(i), 0);
            entry.synced = true;
        }
        if (block == m_block)
            touch();
    }
    // The baseline's code for the instruction: the frame holds everything
    // first; after it the operands are the frame's, and the locals too
    // when the instruction may have written one.
    void generic(std::uint32_t pc, int depth_after)
    {
        if (m_inline != nullptr) {
            m_inline->failed = true;
            return;
        }
        sync_all();
        clobber();
        add(Op::Generic, Rep::None, pc, no_node, no_node, m_env.stack.size());
        m_env.stack.assign(static_cast<std::size_t>(depth_after < 0 ? 0 : depth_after), Entry {});
        if (writes_registers(m_at->code[pc].op)) {
            for (Entry& entry : m_env.locals)
                entry = Entry {};
        }
        touch();
    }

    // ---- blocks
    // The state a block starts in, from the blocks that lead to it; false
    // when none does.
    bool enter(std::uint32_t pc);
    // An edge from the block at hand, with the state it ends in, to the
    // block at `target`.
    void edge(std::uint32_t target);
    bool instruction(std::uint32_t pc);
    bool binary(std::uint32_t pc, Instruction const& ins);
    bool string_equality(Instruction const& ins, std::uint8_t seen);
    bool named(std::uint32_t pc, Instruction const& ins);
    bool number_call(std::uint32_t pc, Instruction const& ins);
    bool quick_call(std::uint32_t pc, Instruction const& ins);
    void specialized_call(std::uint32_t pc, Instruction const& ins);
    bool element(std::uint32_t pc, Instruction const& ins);
    // Whether a value can be taken for a number (an int32, for
    // `integer`) without anything being added to find out it cannot.
    bool may_be_number(NodeId id, bool integer) const
    {
        Node const& given = m_graph[id];
        switch (given.rep) {
        case Rep::Int32:
            return true;
        case Rep::Float64:
            return !integer;
        case Rep::Tagged:
            if (given.op == Op::Constant)
                return integer ? int32_bits(given.bits) : number_bits(given.bits);
            if (given.op == Op::TagFloat64)
                return !integer;
            return given.op != Op::TagBool;
        default:
            return false;
        }
    }
    // What is known within a run of instructions that runs no script and
    // writes no property: the shape an object was found to have, and what
    // a read answered. Forgotten at anything that could change either.
    struct Read {
        enum Kind : std::uint8_t { Shape, Slot, Held, Scoped, Global, Kernel, Named, Callee, Getter, String } kind = Shape;
        NodeId object = no_node;
        void const* cell = nullptr;
        std::uint64_t key = 0;
        NodeId value = no_node;
    };
    NodeId known(Read::Kind kind, NodeId object, void const* cell, std::uint64_t key) const
    {
        for (Read const& read : m_reads) {
            if (read.kind == kind && read.object == object && read.cell == cell && read.key == key)
                return read.value;
        }
        return no_node;
    }
    void note(Read::Kind kind, NodeId object, void const* cell, std::uint64_t key, NodeId value)
    {
        m_reads.push_back(Read { kind, object, cell, key, value });
    }
    void forget() { m_reads.clear(); }
    // … because script may have run or a property been written (and not
    // only because another block begins).
    bool m_call_cold = false; // the call being looked at has a callee with no code of its own yet
    void clobber()
    {
        m_reads.clear();
        m_clobbered = true;
    }
    // (`before`: the frame with the jump's operand still on it.)
    void branch(std::uint32_t pc, Instruction const& ins, NodeId condition, Test test, bool on_false, std::uint32_t before);
    // Whether the instruction at `pc` of the function's own code (a
    // for-of's or an array pattern's GetIterator, a step, a close) is
    // built as a plain array's walk in place: while the realm's array
    // iteration is as it was born, and until the code has been left there.
    bool walks(std::uint32_t pc) const
    {
        if (m_kernels == nullptr || m_kernels->walk == nullptr || m_at != &m_code || left_at(pc))
            return false;
        Instruction const& ins = m_code.code[pc];
        std::uint32_t base = 0;
        switch (ins.op) {
        case Opcode::GetIterator:
            return (ins.flags & 1) != 0;
        case Opcode::ForOfNext:
            if (ins.b + 2 >= m_code.register_count || ins.a >= m_code.code.size() || pc + 1 >= m_code.code.size())
                return false;
            base = ins.b;
            break;
        case Opcode::IteratorStep:
        case Opcode::IteratorClose:
            if (ins.a + 2 >= m_code.register_count)
                return false;
            base = ins.a;
            break;
        default:
            return false;
        }
        // The walk's GetIterator (the nearest one before that stores into
        // these registers): where the code was left there, what it walked
        // was no plain array, and its steps are the baseline's too.
        for (std::uint32_t at = pc; at-- > 0;) {
            Instruction const& before = m_code.code[at];
            if (before.op != Opcode::GetIterator || at + 2 >= m_code.code.size())
                continue;
            Instruction const& flag = m_code.code[at + 1];
            Instruction const& walked = m_code.code[at + 2];
            if (flag.op == Opcode::StoreReg && flag.a == base + 1 && walked.op == Opcode::StoreReg && walked.a == base)
                return (before.flags & 1) != 0 && !left_at(at);
        }
        return true;
    }
    // The walk's flag taken for Empty (a real iterator leaves).
    void walk_flag(std::uint32_t base)
    {
        NodeId const flag = node_of(m_env.locals[base + 1], slot_of_local(base + 1));
        if (!(is_constant(flag) && m_graph[flag].bits == Value::ValueEmpty))
            checked(Op::CheckEmpty, Rep::None, flag);
    }
    bool walk(std::uint32_t pc, Instruction const& ins);
    // ---- bindings the code names
    // How many environments of its own the frame has pushed in front of
    // its function's scope at each instruction of the function's own code
    // (-1: not followed, and no binding is named there).
    std::vector<int> m_own_envs;
    void count_own_envs();
    // The function a value is, when it is a binding's value the code
    // names and a plain script function that runs in this code's realm.
    ScriptFunction const* named_function(NodeId id) const
    {
        if (id == no_node || m_graph[id].op != Op::BindingValue)
            return nullptr;
        Value value;
        std::memcpy(static_cast<void*>(&value), &m_graph[id].bits, sizeof value);
        if (!value.is_object() || value.as_object()->class_id() != Object::Class::Function || !static_cast<Function const*>(value.as_object())->is_script())
            return nullptr;
        auto const* const function = static_cast<ScriptFunction const*>(value.as_object());
        return runs_here(*function) ? function : nullptr;
    }
    // Whether a scope lies outside every function: a module's, a script's,
    // a block's at their top. (A block inside a function that makes no
    // environment of its own passes for one; whatever is concluded from
    // this is checked when the code runs.)
    static bool outside_functions(js::Environment const* scope)
    {
        for (js::Environment const* e = scope; e != nullptr; e = e->outer()) {
            if (!e->is_object_environment() && e->function() != nullptr)
                return false;
        }
        return true;
    }
    // Whether a function called from this code runs in the realm the code
    // runs in (it has none of its own, or the one the code was written
    // for): a call of it built in changes no realm.
    bool runs_here(ScriptFunction const& function) const
    {
        void const* const realm = function.realm();
        return realm == nullptr || (m_kernels != nullptr && m_kernels->realm != nullptr && realm == m_kernels->realm);
    }
    // A GetScoped whose binding lies in a scope the code can name (out
    // from the scope of the function the code is written for, past the
    // environments the frame itself pushes; or anywhere out from the
    // scope of a callee that is itself a named function): the binding's
    // value as a node, with a check that the binding still holds it when
    // it is one that can be assigned. No node when the binding is not
    // one to name: in its dead zone, an import, deletable, undefined or
    // null (a variable not yet given its value), or left at before.
    NodeId binding_value(std::uint32_t pc, Instruction const& ins);

    CodeBlock const& m_code;
    FeedbackVector* m_feedback;
    // The code whose instruction is being built, and its sites: the
    // function's own, or those of a callee built into it.
    CodeBlock const* m_at = &m_code;
    FeedbackVector* m_sites = m_feedback;
    // A call being built into this graph in the call's place: the nodes
    // for the callee's instructions go where the call's would, in blocks
    // of their own where the callee jumps. What the callee is given, and
    // the caller's frame as it stands before the call: a check inside the
    // callee that fails makes the callee's frame above that one.
    struct Inline {
        Inline* outer = nullptr; // the call this one's caller is itself built in by
        CodeBlock const* callee = nullptr;
        std::uint32_t index = no_inline; // in Graph::inlines
        std::uint32_t depth = 1;
        NodeId function = no_node;
        // The callee's scope, when the callee is a binding's value the
        // code names (the very function, whose scope never changes).
        js::Environment const* scope = nullptr;
        NodeId receiver = no_node;
        bool has_this = false; // strict code that is no arrow: `this` is what the call gave
        std::vector<NodeId> arguments;
        std::uint32_t state = no_state;
        // A getter's body, which only reads: a way out goes back to before
        // the read of the property in the caller (`state` itself), which
        // the baseline then makes anew, and no frame is made for it.
        bool rereads = false;
        bool failed = false;
        // Its Returns: the block each ends, and the value.
        std::vector<std::pair<BlockId, NodeId>> returns;
    };
    Inline* m_inline = nullptr;
    // How many calls deep a body may be built in.
    static constexpr std::uint32_t deepest_built_in = 5;
    // How many instructions of callees the graph has had built in.
    std::uint32_t m_built_in = 0;
    bool m_clobbered = false;
    std::vector<BlockId> m_order;
    char const* m_call_why = "";
    bool inline_call(std::uint32_t pc, Instruction const& ins);
    bool inline_getter(std::uint32_t pc, Instruction const& ins, PropertyEntry const& answer, ScriptFunction const& getter);
    char const* unfit(ScriptFunction const& function) const;
    template<typename Checks>
    bool build_in(std::uint32_t pc, Instruction const& ins, Inline& in, ScriptFunction const& function, std::uint32_t operands, Checks const& checks);
    bool only_reads(std::size_t first) const;
    bool string_member(Instruction const& ins);
    Kernels const* m_kernels;
    std::uint32_t m_count;
    bool m_loop_entries = false;
    Graph m_graph;
    // By pc: the block that starts there, how many operands the
    // instruction finds, whether it is entered from outside the graph's
    // edges, and the loop it heads.
    std::vector<BlockId> m_block_at;
    std::vector<int> m_depth;
    std::vector<bool> m_hard;
    std::vector<int> m_loop_at;
    std::vector<Loop> m_loops;
    // By block: the state it ends in (once it has ended), and for a loop's
    // header the phis that wait for the jumps back: the slot and the node.
    std::vector<Environment> m_out;
    std::vector<bool> m_has_out;
    std::vector<std::vector<Read>> m_out_reads; // … and what it knew of reads and checks then
    std::vector<std::vector<std::pair<std::uint32_t, NodeId>>> m_loop_phis;
    BlockId m_block = 0;
    Environment m_env;
    std::uint32_t m_pc = 0;
    bool m_ended = false;
    std::vector<Read> m_reads;
    std::uint32_t m_state = no_state;
    std::uint32_t m_state_pc = 0;
    std::uint64_t m_state_version = 0;
    std::uint64_t m_version = 1;
};

bool Builder::analyze(bool inner)
{
    CodeBlock const& code = *m_at;
    m_loops.clear();
    m_depth.assign(m_count, -1);
    m_hard.assign(m_count, false);
    m_loop_at.assign(m_count, -1);
    std::vector<bool> starts(m_count, false);
    bool consistent = true;
    auto const lead = [&](std::uint32_t target, int depth, bool hard) {
        if (target >= m_count || depth < 0) {
            consistent = false;
            return;
        }
        starts[target] = true;
        if (hard)
            m_hard[target] = true;
        if (m_depth[target] == -1)
            m_depth[target] = depth;
        else if (m_depth[target] != depth)
            consistent = false;
    };
    for (Handler const& handler : code.handlers)
        lead(handler.target, static_cast<int>(handler.stack_depth) + 1, true);
    starts[0] = true;
    if (m_depth[0] == -1)
        m_depth[0] = 0;
    for (std::uint32_t pc = 0; pc < m_count && consistent; ++pc) {
        Instruction const& ins = code.code[pc];
        int const depth = m_depth[pc];
        int effect = stack_effect(ins.op);
        bool falls = true;
        switch (ins.op) {
        case Opcode::Call:
        case Opcode::CallEval:
            effect = -static_cast<int>(ins.a) - 1;
            break;
        case Opcode::CallArray:
        case Opcode::CallEvalArray:
            effect = -2;
            break;
        case Opcode::New:
            effect = -static_cast<int>(ins.a);
            break;
        case Opcode::NewArray:
            effect = -1;
            break;
        case Opcode::SuperCall:
        case Opcode::SuperCallArray:
        case Opcode::JumpIfResumeNormal:
        case Opcode::JumpIfResumeReturn:
        case Opcode::Yield:
        case Opcode::Await:
        case Opcode::Suspend:
            return false;
        case Opcode::Jump:
            if (depth >= 0)
                lead(ins.a, depth, false);
            falls = false;
            break;
        case Opcode::ForOfNext:
            // A plain array's walk is the graph's own. Any other is left
            // to the baseline, which writes registers: both ways on find
            // everything in the frame.
            if (!inner && walks(pc)) {
                if (depth >= 0)
                    lead(ins.a, depth, false);
                break;
            }
            if (depth >= 0)
                lead(ins.a, depth, true);
            if (pc + 1 < m_count)
                m_hard[pc + 1] = true;
            break;
        case Opcode::Switch:
            if (ins.b >= code.jump_tables.size())
                return false;
            for (std::uint32_t const target : code.jump_tables[ins.b]) {
                if (target < m_count && depth >= 0)
                    lead(target, depth, true);
            }
            falls = false;
            break;
        case Opcode::Return:
        case Opcode::Throw:
            falls = false;
            break;
        default:
            if (is_conditional_jump(ins.op) && depth >= 0) {
                // One optimized code left at is the baseline's own jump,
                // which goes either way with everything in the frame.
                bool const baseline = is_truth_jump(ins.op) && left_at(pc);
                lead(ins.a, depth + effect, baseline);
                if (baseline && pc + 1 < m_count)
                    m_hard[pc + 1] = true;
            }
            break;
        }
        if (effect == Var)
            return false;
        if (pc + 1 < m_count) {
            if (ends_block(ins.op))
                starts[pc + 1] = true;
            if (falls && depth >= 0) {
                int const next = depth + effect;
                if (next < 0 || (m_depth[pc + 1] != -1 && m_depth[pc + 1] != next))
                    consistent = false;
                m_depth[pc + 1] = next;
            }
        }
        // A jump back: its target heads a loop that runs to here.
        if ((ins.op == Opcode::Jump || is_conditional_jump(ins.op)) && ins.a <= pc && ins.a < m_count) {
            if (m_loop_at[ins.a] < 0) {
                m_loop_at[ins.a] = static_cast<int>(m_loops.size());
                m_loops.push_back(Loop { pc, std::vector<bool>(code.register_count, false), false });
            }
            Loop& loop = m_loops[static_cast<std::size_t>(m_loop_at[ins.a])];
            loop.end = std::max(loop.end, pc);
        }
    }
    if (!consistent)
        return false;
    if (inner) {
        // A callee built in: no loop, nothing that takes its values from
        // a frame; a block for each place a jump leads to (its first
        // instruction goes on in the block the call is in).
        if (!m_loops.empty())
            return false;
        for (std::uint32_t pc = 0; pc < m_count; ++pc) {
            if (m_hard[pc])
                return false;
        }
        m_block_at.assign(m_count, no_block);
        for (std::uint32_t pc = 1; pc < m_count; ++pc) {
            if (starts[pc] && m_depth[pc] >= 0)
                m_block_at[pc] = new_block(pc, true);
        }
        return true;
    }
    // The function's first instruction as a jump's target would need the
    // entry as an edge of its own: taken from the frame instead.
    for (std::uint32_t pc = 0; pc < m_count; ++pc) {
        if (m_loop_at[pc] < 0)
            continue;
        if (pc == 0)
            m_hard[0] = true;
        Loop& loop = m_loops[static_cast<std::size_t>(m_loop_at[pc])];
        for (std::uint32_t at = pc; at <= loop.end; ++at) {
            Instruction const& ins = code.code[at];
            switch (ins.op) {
            case Opcode::StoreReg:
            case Opcode::StoreRegKeep:
            case Opcode::SetLocal:
                if (ins.a < loop.assigned.size())
                    loop.assigned[ins.a] = true;
                break;
            case Opcode::ForOfNext:
            case Opcode::IteratorStep:
                // (A walk the graph makes itself writes its place alone.)
                if (std::uint32_t const base = ins.op == Opcode::ForOfNext ? ins.b : ins.a; walks(at) && base + 2 < loop.assigned.size())
                    loop.assigned[base + 2] = true;
                else
                    loop.clobbered = true;
                break;
            case Opcode::GetIterator:
            case Opcode::IteratorClose:
                if (!walks(at))
                    loop.clobbered = true;
                break;
            default:
                if (!is_modeled(ins.op) && writes_registers(ins.op))
                    loop.clobbered = true;
                break;
            }
        }
    }
    // A block that takes its values from the frame is a place the code is
    // entered at from outside (the engine goes on there after a throw is
    // caught, or with a frame that began in the baseline's code), and then
    // nothing made earlier in the function has been made in this run of
    // the code. Where ways meet, the builder settles that slot by slot;
    // a loop's header alone goes by the ways into the loop and takes its
    // jumps back to agree. So a loop with such a block inside it takes
    // everything from the frame at its header too.
    for (bool changed = true; changed;) {
        changed = false;
        for (std::uint32_t pc = 0; pc < m_count; ++pc) {
            if (m_loop_at[pc] < 0)
                continue;
            Loop& loop = m_loops[static_cast<std::size_t>(m_loop_at[pc])];
            if (m_hard[pc] || loop.clobbered)
                continue;
            for (std::uint32_t at = pc + 1; at <= loop.end && at < m_count; ++at) {
                bool const entered = m_hard[at] || (m_loop_at[at] >= 0 && m_loops[static_cast<std::size_t>(m_loop_at[at])].clobbered);
                if (entered && starts[at]) {
                    m_hard[pc] = true;
                    changed = true;
                    break;
                }
            }
        }
    }
    m_block_at.assign(m_count, no_block);
    for (std::uint32_t pc = 0; pc < m_count; ++pc) {
        if (!starts[pc])
            continue;
        m_block_at[pc] = static_cast<BlockId>(m_graph.blocks.size());
        Block block;
        block.pc = pc;
        block.loop_header = m_loop_at[pc] >= 0;
        block.from_frame = m_hard[pc] || (block.loop_header && m_loops[static_cast<std::size_t>(m_loop_at[pc])].clobbered);
        m_graph.blocks.push_back(std::move(block));
    }
    m_out.resize(m_graph.blocks.size());
    m_has_out.assign(m_graph.blocks.size(), false);
    m_loop_phis.resize(m_graph.blocks.size());
    m_out_reads.resize(m_graph.blocks.size());
    return true;
}

void Builder::edge(std::uint32_t target)
{
    BlockId const to = m_block_at[target];
    Block& from = m_graph.blocks[m_block];
    from.successors.push_back(to);
    Block& block = m_graph.blocks[to];
    if (block.from_frame) {
        // It takes everything from the frame, by whatever way it is reached.
        sync_in(m_block, true, m_env);
    } else if (block.reached) {
        // A jump back to a loop's header, already made: its phis get this
        // edge's values.
        for (auto const& [slot, phi] : m_loop_phis[to]) {
            Entry& entry = slot < m_code.register_count ? m_env.locals[slot] : m_env.stack[slot - m_code.register_count];
            NodeId value = entry.node;
            if (value == no_node)
                value = add_to(m_block, true, Op::FrameSlot, Rep::Tagged, from.pc, no_node, no_node, slot, 0);
            value = tagged_in(m_block, true, value);
            // A phi's inputs lie together: this one is the next after the
            // ones it has (the header's phis were given room for every edge).
            Node& node = m_graph[phi];
            m_graph.phi_inputs[node.first + node.count] = value;
            ++node.count;
        }
    }
    block.predecessors.push_back(m_block);
    m_out[m_block] = m_env;
    m_has_out[m_block] = true;
    m_out_reads[m_block] = m_reads;
}

bool Builder::enter(std::uint32_t pc)
{
    Block& block = m_graph.blocks[m_block];
    int const depth = m_depth[pc];
    m_ended = false;
    m_state = no_state;
    forget();
    if (depth < 0)
        return false;
    // What is known as the block begins: what every way into it knew as
    // it ended (the same answer, by the same node, which was then made
    // before all of them). Nothing at a loop's header, whose jumps back
    // are not made yet, nor at a block entered from outside the graph.
    if (!block.loop_header && !block.from_frame && !block.predecessors.empty()) {
        m_reads = m_out_reads[block.predecessors.front()];
        for (std::size_t i = 1; i < block.predecessors.size() && !m_reads.empty(); ++i) {
            std::vector<Read> const& other = m_out_reads[block.predecessors[i]];
            std::erase_if(m_reads, [&](Read const& read) {
                for (Read const& held : other) {
                    if (held.kind == read.kind && held.object == read.object && held.cell == read.cell && held.key == read.key)
                        return held.value != read.value;
                }
                return true;
            });
        }
    }
    Environment env;
    env.locals.assign(m_at->register_count, Entry {});
    env.stack.assign(static_cast<std::size_t>(depth), Entry {});
    // The edges made so far all come from before it (a loop's jumps back
    // are made later).
    std::vector<BlockId> before = block.predecessors;
    if (pc == 0 && !block.from_frame && m_inline == nullptr) {
        // The function's entry: every register undefined, as the frame
        // was pushed.
        m_env = env;
        m_pc = 0;
        NodeId const undefined = constant(Value::ValueUndefined);
        for (Entry& entry : m_env.locals)
            entry = Entry { undefined, true };
        block.reached = true;
        return true;
    }
    if (block.from_frame) {
        m_env = env;
        block.reached = true;
        return true;
    }
    if (before.empty())
        return false;
    block.reached = true;
    m_env = env;
    m_pc = pc;
    Loop const* const loop = block.loop_header ? &m_loops[static_cast<std::size_t>(m_loop_at[pc])] : nullptr;
    // A loop is entered from the baseline's code as well, by a frame that
    // has been turning in it there: one more way in, on which every value
    // is in the frame. (`block` is not to be read after this.)
    bool const entered = loop != nullptr && m_inline == nullptr && m_loop_entries;
    if (entered)
        before.push_back(entry_block(pc, static_cast<std::uint32_t>(depth)));
    // How many jumps back the loop's header still expects: its phis are
    // given room for them.
    std::uint32_t back = 0;
    if (loop != nullptr) {
        for (std::uint32_t at = pc; at <= loop->end; ++at) {
            Instruction const& ins = m_code.code[at];
            if ((ins.op == Opcode::Jump || is_conditional_jump(ins.op)) && ins.a == pc)
                ++back;
        }
    }
    std::size_t const slots = env.locals.size() + env.stack.size();
    for (std::size_t slot = 0; slot < slots; ++slot) {
        bool const local = slot < env.locals.size();
        auto const entry_of = [&](Environment& in) -> Entry& { return local ? in.locals[slot] : in.stack[slot - in.locals.size()]; };
        bool wants_phi = loop != nullptr && (!local || loop->assigned[slot]);
        bool same = true;
        bool any_frame = false;
        bool all_synced = true;
        NodeId const first = entry_of(m_out[before.front()]).node;
        bool same_origin = true;
        for (BlockId const from : before) {
            Entry const& entry = entry_of(m_out[from]);
            same = same && entry.node == first;
            same_origin = same_origin && entry.node != no_node && first != no_node && origin(entry.node) == origin(first);
            any_frame = any_frame || entry.node == no_node;
            all_synced = all_synced && entry.synced;
        }
        // With a way in from the baseline's code, a value made before the
        // loop is not made on that way: a phi, which the jumps back give
        // its own value again. The frame holds that value on the way in
        // from the baseline's code; on the other ways in it is stored
        // there too (once, before the loop), so that the phi stands for
        // what the frame's slot holds and nothing in the loop has to
        // store it again before each instruction left to the baseline.
        bool kept_in_frame = false;
        if (entered && !same && !wants_phi) {
            wants_phi = true;
            kept_in_frame = true;
            for (BlockId const from : before) {
                Entry& entry = entry_of(m_out[from]);
                if (entry.node != no_node && !entry.synced)
                    add_to(from, true, Op::StoreFrameSlot, Rep::None, m_graph.blocks[from].pc, entry.node, no_node, static_cast<std::uint32_t>(slot), 0);
                entry.synced = true;
            }
        } else if (entered && !same) {
            wants_phi = true;
        }
        Entry& merged = entry_of(m_env);
        if (!wants_phi && same) {
            merged = Entry { first, first == no_node || all_synced };
            continue;
        }
        if (m_inline != nullptr && any_frame) {
            // (A callee built in has no frame a value could be left in.)
            m_inline->failed = true;
            return false;
        }
        if (!wants_phi && same_origin) {
            // One value on every way in, checked on some of them alone:
            // the value itself, of which no more is known here.
            merged = Entry { origin(first), all_synced };
            continue;
        }
        if (!wants_phi && any_frame) {
            // One way in has it only in the frame: the others store it.
            for (BlockId const from : before) {
                Entry& entry = entry_of(m_out[from]);
                if (entry.node != no_node && !entry.synced)
                    add_to(from, true, Op::StoreFrameSlot, Rep::None, m_graph.blocks[from].pc, entry.node, no_node, static_cast<std::uint32_t>(slot), 0);
                entry.synced = true;
            }
            merged = Entry {};
            continue;
        }
        // A phi: tagged, with each way in giving it the value boxed. (The
        // pass after the builder makes it an int32's or a double's when
        // every input is one.)
        Node phi;
        phi.op = Op::Phi;
        phi.rep = Rep::Tagged;
        phi.pc = pc;
        phi.bits = slot;
        phi.block = m_block;
        phi.first = static_cast<std::uint32_t>(m_graph.phi_inputs.size());
        for (BlockId const from : before) {
            Entry& entry = entry_of(m_out[from]);
            NodeId value = entry.node;
            if (value == no_node)
                value = add_to(from, true, Op::FrameSlot, Rep::Tagged, m_graph.blocks[from].pc, no_node, no_node, static_cast<std::uint32_t>(slot), 0);
            m_graph.phi_inputs.push_back(tagged_in(from, true, value));
            ++phi.count;
        }
        for (std::uint32_t i = 0; i < (wants_phi ? back : 0u); ++i)
            m_graph.phi_inputs.push_back(no_node);
        auto const id = static_cast<NodeId>(m_graph.nodes.size());
        m_graph.nodes.push_back(phi);
        m_graph.blocks[m_block].nodes.push_back(id);
        if (wants_phi)
            m_loop_phis[m_block].emplace_back(static_cast<std::uint32_t>(slot), id);
        merged = Entry { id, kept_in_frame };
    }
    touch();
    return true;
}

void Builder::branch(std::uint32_t pc, Instruction const& ins, NodeId condition, Test test, bool on_false, std::uint32_t before)
{
    NodeId const id = add(Op::Branch, Rep::None, pc, condition, no_node, 0, static_cast<std::uint8_t>(static_cast<std::uint8_t>(test) | (on_false ? 0x80 : 0)));
    m_graph[id].state = before;
    edge(ins.a);
    if (pc + 1 < m_count)
        edge(pc + 1);
    m_ended = true;
}

void Builder::reorder()
{
    // m_order names the blocks in the order their code is to be written;
    // the graph's own list is put in that order and every name of a block
    // changed to match.
    std::vector<BlockId> place(m_graph.blocks.size(), no_block);
    for (std::size_t i = 0; i < m_order.size(); ++i)
        place[m_order[i]] = static_cast<BlockId>(i);
    std::vector<Block> ordered;
    ordered.reserve(m_order.size());
    for (BlockId const b : m_order) {
        Block& block = m_graph.blocks[b];
        for (BlockId& from : block.predecessors)
            from = place[from];
        for (BlockId& to : block.successors)
            to = place[to];
        ordered.push_back(std::move(block));
    }
    m_graph.blocks = std::move(ordered);
    for (Node& node : m_graph.nodes) {
        if (node.block != no_block && node.block < place.size())
            node.block = place[node.block];
    }
}

bool Builder::inline_call(std::uint32_t pc, Instruction const& ins)
{
    // A call of the one small plain function its site has called, built
    // here in the call's place: the callee's instructions as nodes of this
    // graph, in blocks of their own where it jumps, its Returns leading to
    // what follows the call. A check inside it that fails makes the
    // callee's frame after all, above this one as it stood at the call,
    // and goes on in the callee's baseline code; so whatever the builder
    // has nodes for may be built in, a call built into the callee too.
    // What it has none for (the baseline's own code wants a frame) leaves
    // the call a call.
    // (Why a call stays a call, for SASHFOLD_OPT_TRACE.)
    auto const no = [&](char const* why) {
        m_call_why = why;
        static bool const trace = std::getenv("SASHFOLD_OPT_TRACE") != nullptr;
        if (trace) {
            // (The callee by where its source begins, when the site has one.)
            long callee_at = -1;
            if (m_sites != nullptr && ins.site != no_site) {
                CallSite const& seen = m_sites->call(ins.site);
                if (!seen.many && seen.target != nullptr && seen.target->class_id() == Object::Class::Function
                    && static_cast<Function const*>(seen.target)->is_script())
                    callee_at = static_cast<long>(static_cast<ScriptFunction const*>(seen.target)->node().source_start);
            }
            std::fprintf(stderr, "graph: the call at %u of the function at %u is not built in: %s (callee %ld, level %u)\n", pc,
                m_at->function != nullptr ? m_at->function->source_start : 0u, why, callee_at, m_inline != nullptr ? m_inline->depth + 1 : 1u);
        }
        return false;
    };
    if (left_at(pc))
        return no("left at before");
    std::uint32_t const depth = m_inline != nullptr ? m_inline->depth + 1 : 1;
    std::uint32_t const argc = ins.a;
    if (depth > deepest_built_in)
        return no("too deep");
    for (Inline const* in = m_inline; in != nullptr; in = in->outer) {
        if (in->rereads)
            return no("in a getter");
    }
    if (argc > 8 || m_env.stack.size() < static_cast<std::size_t>(argc) + 2)
        return no("too many arguments");
    // The callee: the function a binding the code names holds (known
    // whatever the site has seen), else the one function the site has
    // called.
    ScriptFunction const* const named = named_function(m_env.stack[m_env.stack.size() - argc - 2].node);
    // … which is taken for that very function while the site has never
    // had another closure of the same body (a method, a function of the
    // module: one object for good), and for a function of that body
    // otherwise (a callback, made anew each time it is passed).
    bool itself = false;
    if (named == nullptr) {
        if (m_sites == nullptr || ins.site == no_site)
            return no("no site");
        CallSite const& site = m_sites->call(ins.site);
        if (site.many)
            return no("several callees");
        if (site.target == nullptr)
            return no("no callee seen");
        if (site.target->class_id() != Object::Class::Function)
            return no("no function");
        if (!static_cast<Function const*>(site.target)->is_script())
            return no("a built-in");
        // (An arrow, and a function made inside another function, is a
        // new object each time its expression runs: taken by its body.)
        auto const& seen = *static_cast<ScriptFunction const*>(site.target);
        itself = !site.rebound && runs_here(seen) && !seen.node().is_arrow && outside_functions(seen.scope());
    }
    auto const& function = named != nullptr ? *named : *static_cast<ScriptFunction const*>(m_sites->call(ins.site).target);
    CodeBlock const* const callee = function.compiled();
    FunctionNode const& made_from = function.node();
    if (callee == nullptr || !callee->jit || !callee->feedback) {
        // (Cold, unless it is one that never gets code however often it runs.)
        m_call_cold = callee == nullptr || !callee->jit_refused;
        return no("no code yet");
    }
    // (Sloppy code that reads `this` would want it made an object.)
    if (!(made_from.is_strict || made_from.is_arrow) && made_from.uses_this)
        return no("sloppy, and reads this");
    if (char const* const why = unfit(function))
        return no(why);
    NodeId const target = top_node(argc + 1);
    if (m_graph[target].rep != Rep::Tagged || is_constant(target))
        return no("the callee is no object");
    Inline in;
    in.outer = m_inline;
    in.callee = callee;
    in.depth = depth;
    in.function = target;
    in.scope = named != nullptr || itself ? function.scope() : nullptr;
    in.receiver = top_node(argc);
    in.has_this = made_from.is_strict && !made_from.is_arrow;
    for (std::uint32_t i = 0; i < argc; ++i)
        in.arguments.push_back(top_node(argc - 1 - i));
    return build_in(pc, ins, in, function, argc + 2, [&](InlinedCall const& record) {
        // The callee still a function of that body, of this realm, with room
        // above this frame for the frame a way out would make: up to `end`.
        std::uint64_t const end = record.base + callee->register_count + callee->max_stack + 1;
        if (known(Read::Callee, target, callee, end) != no_node)
            return;
        // (A function known as itself is checked to be that object, or
        // not at all when a binding named it: then only the room is.)
        if (itself)
            checked(Op::CheckSame, Rep::None, target, no_node, Value::object(const_cast<ScriptFunction*>(&function)).bits(), 1);
        NodeId const check = checked(Op::CheckCallee, Rep::None, target, no_node, end, named != nullptr || itself ? 1 : 0);
        m_graph[check].source = callee;
        note(Read::Callee, target, callee, end, check);
    });
}

// Why a function whose body has code is not built into this graph: null
// when it may be.
char const* Builder::unfit(ScriptFunction const& function) const
{
    constexpr std::uint32_t most_built_in = 1200;
    constexpr std::uint32_t largest = 150;
    CodeBlock const* const callee = function.compiled();
    FunctionNode const& made_from = function.node();
    if (callee == &m_code)
        return "itself";
    // (What a plain call does not enter either: a class constructor called
    // without new throws, a body with a `with` or a direct eval finds its
    // names by name.)
    if (made_from.is_class_constructor || made_from.is_default_constructor || made_from.dynamic || made_from.scope == nullptr)
        return "no plain body";
    if (callee->is_generator || callee->is_async || !callee->handlers.empty())
        return "a generator, async or with handlers";
    if (callee->code.size() < 2 || callee->code.size() > largest || callee->register_count > 24 || callee->max_stack > 24
        || callee->code.back().op != Opcode::Return)
        return "too large";
    for (Inline const* in = m_inline; in != nullptr; in = in->outer) {
        if (in->callee == callee)
            return "itself"; // (a function that calls itself stays a call)
    }
    if (m_built_in + callee->code.size() > most_built_in)
        return "the graph has enough built in";
    return nullptr;
}

// Whether the nodes from `first` on may be made a second time from the
// start: they only read, and what may do more than that (a built-in's
// common case) has nothing after it that could leave.
bool Builder::only_reads(std::size_t first) const
{
    bool done = false;
    for (std::size_t id = first; id < m_graph.nodes.size(); ++id) {
        Node const& node = m_graph.nodes[id];
        if (done && node.state != no_state)
            return false;
        switch (node.op) {
        case Op::StoreFrameSlot:
        case Op::StoreElement:
        case Op::StoreScoped:
        case Op::Generic:
        case Op::Step:
        case Op::FindKey: // (its way out for a key that is no int32 is marked where the key was)
        case Op::This:
        case Op::FrameSlot:
        case Op::Argument:
        case Op::Return:
            return false;
        case Op::CallQuick:
            done = true;
            break;
        default:
            break;
        }
    }
    return true;
}

// A read of a property that a small getter up the chain answers: the
// getter's body built in place of the read. (`answer` is the site's; the
// holder's pair is asked for the getter each time, since an accessor
// defined anew is changed in place.)
bool Builder::inline_getter(std::uint32_t pc, Instruction const& ins, PropertyEntry const& answer, ScriptFunction const& getter)
{
    CodeBlock const* const callee = getter.compiled();
    if (callee == nullptr || !callee->jit || !callee->feedback || !runs_here(getter) || unfit(getter) != nullptr)
        return false;
    Inline in;
    in.outer = m_inline;
    in.callee = callee;
    in.depth = m_inline != nullptr ? m_inline->depth + 1 : 1;
    if (in.depth > deepest_built_in)
        return false;
    NodeId const object = top_node();
    std::uint64_t const itself = Value::object(const_cast<ScriptFunction*>(&getter)).bits();
    in.function = constant(itself);
    in.scope = getter.scope();
    in.receiver = object;
    in.has_this = !getter.node().is_arrow; // (an object, by its shape: sloppy code takes it as it is too)
    in.rereads = true;
    return build_in(pc, ins, in, getter, 1, [&](InlinedCall const&) {
        if (known(Read::Shape, object, answer.shape, 0) == no_node) {
            NodeId const check = checked(Op::CheckShape, Rep::None, object);
            m_graph[check].source = answer.shape;
            note(Read::Shape, object, answer.shape, 0, check);
        }
        if (known(Read::Getter, no_node, answer.other, answer.slot) == no_node) {
            NodeId const check = checked(Op::CheckGetter, Rep::None, in.function, no_node, static_cast<std::uint64_t>(answer.stamp) << 32 | answer.slot, 1);
            m_graph[check].source = answer.other;
            note(Read::Getter, no_node, answer.other, answer.slot, check);
        }
    });
}

// The body of `function` in place of the instruction at `pc`, whose
// `operands` its value replaces; `checks` adds what has to hold for it.
template<typename Checks>
bool Builder::build_in(std::uint32_t pc, Instruction const& ins, Inline& in, ScriptFunction const& function, std::uint32_t operands, Checks const& checks)
{
    CodeBlock const* const callee = in.callee;
    std::uint32_t const depth = in.depth;
    auto const size = static_cast<std::uint32_t>(callee->code.size());
    // From here things are added to the graph; given up, they are all
    // taken back.
    struct Mark {
        std::size_t nodes, placed, successors, blocks, phi_inputs, states, values, inlines;
        std::vector<BlockId> order;
        Environment env;
        std::vector<Read> reads;
        std::uint32_t state, state_pc;
        std::uint64_t state_version;
        std::uint32_t built_in;
        bool clobbered;
    };
    BlockId const call_block = m_block;
    Mark const mark { m_graph.nodes.size(), m_graph.blocks[call_block].nodes.size(), m_graph.blocks[call_block].successors.size(),
        m_graph.blocks.size(), m_graph.phi_inputs.size(), m_graph.states.size(), m_graph.state_values.size(), m_graph.inlines.size(),
        m_order, m_env, m_reads, m_state, m_state_pc, m_state_version, m_built_in, m_clobbered };
    in.state = state();
    InlinedCall record;
    record.callee = callee;
    record.target = static_cast<Cell const*>(&function);
    record.call = &ins;
    record.call_pc = pc;
    record.argc = in.rereads ? 0 : operands - 2;
    record.outer = m_inline != nullptr ? m_inline->index : no_inline;
    {
        CodeBlock const& outer = *m_at;
        std::uint32_t const below = m_inline != nullptr ? m_graph.inlines[m_inline->index].base : 0u;
        record.base = below + outer.register_count + outer.max_stack + 1;
    }
    in.index = static_cast<std::uint32_t>(m_graph.inlines.size());
    m_graph.inlines.push_back(record);
    checks(record);
    std::vector<Read> const reads_at_call = m_reads;
    if (!callee->exit_flags)
        callee->exit_flags = std::make_unique<std::uint8_t[]>(callee->code.size());
    // The callee's code in place of the caller's, until its last instruction.
    struct Flow {
        std::vector<BlockId> block_at;
        std::vector<int> depth;
        std::vector<bool> hard;
        std::vector<int> loop_at;
        std::vector<Loop> loops;
        std::uint32_t count;
        CodeBlock const* at;
        FeedbackVector* sites;
        std::uint32_t pc;
    };
    Flow outer { std::move(m_block_at), std::move(m_depth), std::move(m_hard), std::move(m_loop_at), std::move(m_loops), m_count, m_at, m_sites, m_pc };
    Environment const env_at_call = m_env;
    bool const clobbered_before = m_clobbered;
    m_clobbered = false;
    m_inline = &in;
    m_at = callee;
    m_sites = callee->feedback.get();
    m_count = size;
    m_built_in += size;
    std::size_t const first_block = m_graph.blocks.size();
    // Where its blocks are written: after the block the call is in, and
    // before whatever came after that one.
    std::size_t const at_in_order = static_cast<std::size_t>(std::find(m_order.begin(), m_order.end(), call_block) - m_order.begin()) + 1;
    BlockId const after = at_in_order < m_order.size() ? m_order[at_in_order] : no_block;
    bool built = analyze(true);
    std::uint32_t stopped_at = no_node;
    if (built) {
        std::vector<BlockId> made;
        for (std::size_t b = first_block; b < m_graph.blocks.size(); ++b)
            made.push_back(static_cast<BlockId>(b));
        m_order.insert(m_order.begin() + static_cast<std::ptrdiff_t>(at_in_order), made.begin(), made.end());
        // Its registers start undefined, as a pushed frame's do.
        m_pc = 0;
        m_state = no_state;
        NodeId const undefined = constant(Value::ValueUndefined);
        m_env.locals.assign(callee->register_count, Entry { undefined, false });
        m_env.stack.clear();
        touch();
        m_ended = false;
        bool live = true;
        for (std::uint32_t at = 0; at < size && !in.failed; ++at) {
            if (at != 0 && m_block_at[at] != no_block) {
                if (live) {
                    add(Op::Jump, Rep::None, at);
                    edge(at);
                }
                m_block = m_block_at[at];
                live = enter(at);
            }
            if (!live)
                continue;
            if (!instruction(at))
                in.failed = true;
            if (in.failed)
                stopped_at = at;
            if (m_ended) {
                live = false;
                m_ended = false;
            }
        }
        built = !in.failed && !in.returns.empty() && (!in.rereads || only_reads(mark.nodes));
    }
    // SASHFOLD_OPT_TRACE=1: each call built into its caller, and each
    // attempt given up with the instruction that had no nodes, on stderr.
    static bool const trace = std::getenv("SASHFOLD_OPT_TRACE") != nullptr;
    if (trace) {
        auto const where = [](CodeBlock const& block) { return block.function != nullptr ? block.function->source_start : 0u; };
        if (built)
            std::fprintf(stderr, "graph: the call at %u of the function at %u has the function at %u built in (level %u)\n", pc, where(*outer.at),
                where(*callee), depth);
        else if (stopped_at != no_node)
            std::fprintf(stderr, "graph: the call at %u of the function at %u is not built in: instruction %u (%s%s%s) of the function at %u\n", pc,
                where(*outer.at), stopped_at, opcode_name(callee->code[stopped_at].op), callee->code[stopped_at].op == Opcode::Call ? ": " : "",
                callee->code[stopped_at].op == Opcode::Call ? m_call_why : "", where(*callee));
        else
            std::fprintf(stderr, "graph: the call at %u of the function at %u is not built in: the function at %u has a loop or no return\n", pc,
                where(*outer.at), where(*callee));
    }
    bool const clobbered_inside = m_clobbered;
    m_inline = in.outer;
    m_block_at = std::move(outer.block_at);
    m_depth = std::move(outer.depth);
    m_hard = std::move(outer.hard);
    m_loop_at = std::move(outer.loop_at);
    m_loops = std::move(outer.loops);
    m_count = outer.count;
    m_at = outer.at;
    m_sites = outer.sites;
    m_pc = outer.pc;
    m_ended = false;
    m_state = no_state;
    m_call_why = built ? "" : "a callee not built in";
    if (!built) {
        m_graph.nodes.resize(mark.nodes);
        m_graph.blocks.resize(mark.blocks);
        m_out.resize(mark.blocks);
        m_has_out.resize(mark.blocks);
        m_loop_phis.resize(mark.blocks);
        m_out_reads.resize(mark.blocks);
        m_graph.blocks[call_block].nodes.resize(mark.placed);
        m_graph.blocks[call_block].successors.resize(mark.successors);
        m_has_out[call_block] = false;
        m_graph.phi_inputs.resize(mark.phi_inputs);
        m_graph.states.resize(mark.states);
        m_graph.state_values.resize(mark.values);
        m_graph.inlines.resize(mark.inlines);
        m_order = mark.order;
        m_block = call_block;
        m_env = mark.env;
        m_reads = mark.reads;
        m_state = mark.state;
        m_state_pc = mark.state_pc;
        m_state_version = mark.state_version;
        m_built_in = mark.built_in;
        m_clobbered = mark.clobbered;
        touch();
        return false;
    }
    m_clobbered = clobbered_before || clobbered_inside;
    NodeId result = no_node;
    if (in.returns.size() == 1) {
        // One Return: what follows the call goes on in the block that
        // ended with it (the jump made for it is not wanted).
        m_block = in.returns.front().first;
        m_graph.blocks[m_block].nodes.pop_back();
        result = in.returns.front().second;
        if (m_block != call_block || clobbered_inside)
            m_reads.clear();
    } else {
        // Several: a block for what follows the call, each Return a way
        // into it, and the call's value what each gives.
        BlockId const join = new_block(pc + 1, true);
        m_graph.blocks[join].reached = true;
        auto const where = after == no_block ? m_order.end() : std::find(m_order.begin(), m_order.end(), after);
        m_order.insert(where, join);
        bool same = true;
        for (auto const& [from, value] : in.returns) {
            m_graph.blocks[from].successors.push_back(join);
            m_graph.blocks[join].predecessors.push_back(from);
            same = same && value == in.returns.front().second;
        }
        m_block = join;
        if (same) {
            result = in.returns.front().second;
        } else {
            Node phi;
            phi.op = Op::Phi;
            phi.rep = Rep::Tagged;
            phi.pc = pc;
            phi.bits = m_at->register_count + mark.env.stack.size() - operands;
            phi.block = join;
            phi.inlined = m_inline != nullptr ? m_inline->index : no_inline;
            phi.first = static_cast<std::uint32_t>(m_graph.phi_inputs.size());
            // (Each input boxed at the end of the block it comes from; the
            // pass after the builder makes the phi a number's when all are.)
            std::vector<NodeId> inputs;
            for (auto const& [from, value] : in.returns)
                inputs.push_back(tagged_in(from, true, value));
            for (NodeId const input : inputs) {
                m_graph.phi_inputs.push_back(input);
                ++phi.count;
            }
            result = static_cast<NodeId>(m_graph.nodes.size());
            m_graph.nodes.push_back(phi);
            m_graph.blocks[join].nodes.push_back(result);
        }
        // What was known at the call still is, unless the callee did
        // something that could change it.
        if (clobbered_inside)
            m_reads.clear();
        else
            m_reads = reads_at_call;
    }
    m_env = env_at_call;
    pop(operands);
    push(result);
    return true;
}

void Builder::specialized_call(std::uint32_t pc, Instruction const& ins)
{
    // A call that stays a call, of the one function its site has called,
    // when the engine has made the site a copy of that function to call
    // instead (CallSite::clone: the methods that take a callback, whose
    // own sites then see this caller's callback alone): the callee is
    // checked to be that function still, and the copy is put in its place
    // for the baseline's call to find.
    if (m_inline != nullptr || m_sites == nullptr || ins.site == no_site || left_at(pc))
        return;
    CallSite const& site = m_sites->call(ins.site);
    std::size_t const argc = ins.a;
    if (site.many || site.target == nullptr || site.clone == nullptr || m_env.stack.size() < argc + 2)
        return;
    NodeId const callee = top_node(argc + 1);
    if (m_graph[callee].rep != Rep::Tagged || is_constant(callee))
        return;
    checked(Op::CheckSame, Rep::None, callee, no_node, Value::object(site.target).bits());
    NodeId const copy = add(Op::Constant, Rep::Tagged, pc, no_node, no_node, Value::object(site.clone).bits());
    m_env.stack[m_env.stack.size() - argc - 2] = Entry { copy, false };
    touch();
}

bool Builder::quick_call(std::uint32_t pc, Instruction const& ins)
{
    // A call of the one built-in its site has called, when that has a
    // common case of its own (Function::quick) and is given as many
    // arguments as the case takes: the callee checked to be that function
    // still, then the case called with the receiver and the arguments. It
    // runs no script and makes no cell; when it refuses, nothing has been
    // done and the code leaves at the call.
    if (m_kernels == nullptr || !m_kernels->quick || m_sites == nullptr || ins.site == no_site || left_at(pc))
        return false;
    std::uint32_t const argc = ins.a;
    if (argc > 2 || m_env.stack.size() < static_cast<std::size_t>(argc) + 2)
        return false;
    CallSite const& site = m_sites->call(ins.site);
    if (site.many || site.target == nullptr || site.target->class_id() != Object::Class::Function)
        return false;
    auto const& function = *static_cast<Function const*>(site.target);
    auto const quick = reinterpret_cast<void const*>(function.quick());
    if (!function.quick_takes(argc))
        return false;
    NodeId const callee = top_node(argc + 1);
    if (m_graph[callee].rep != Rep::Tagged || is_constant(callee))
        return false;
    if (known(Read::Kernel, callee, quick, argc) == no_node) {
        NodeId const check = checked(Op::CheckQuick, Rep::None, callee);
        m_graph[check].source = quick;
        note(Read::Kernel, callee, quick, argc, check);
    }
    if (bool const gets = quick == m_kernels->map_get; quick != nullptr && argc == 1 && !key_at(pc)
        && (gets || quick == m_kernels->map_has || quick == m_kernels->set_has) && m_graph[top_node(1)].rep == Rep::Tagged
        && !is_constant(top_node(1)) && (m_graph[top_node(0)].rep == Rep::Float64 || may_be_number(top_node(0), true))) {
        // A Map or a Set asked for a key that may be an int32: found
        // here, in the table itself. (A sum made in doubles often is
        // one: boxed, it is an int32 or it is not.)
        NodeId const key = top_node(0);
        NodeId const looked = m_graph[key].rep == Rep::Int32 ? key : tagged(key);
        std::uint8_t const of = quick == m_kernels->set_has ? m_kernels->class_set : m_kernels->class_map;
        NodeId const found = checked(Op::FindKey, gets ? Rep::Tagged : Rep::Bool, top_node(1), looked, of, gets ? 0 : 1);
        pop(3);
        push(found);
        return true;
    }
    NodeId const receiver = tagged(top_node(argc));
    NodeId const first = argc >= 1 ? tagged(top_node(argc - 1)) : no_node;
    NodeId const second = argc == 2 ? tagged(top_node(0)) : no_node;
    NodeId const result = checked(Op::CallQuick, Rep::Tagged, receiver, first, 0, static_cast<std::uint8_t>(argc));
    m_graph[result].inputs[2] = second;
    m_graph[result].source = quick;
    pop(argc + 2);
    push(result);
    return true;
}

bool Builder::element(std::uint32_t pc, Instruction const& ins)
{
    // base[key], read or written, where the site has seen an array's dense
    // elements alone or one type of typed array's alone.
    bool const store = ins.op != Opcode::GetMember;
    std::size_t const operands = store ? 3 : 2;
    if (m_sites == nullptr || ins.site == no_site || left_at(pc) || m_env.stack.size() < operands)
        return false;
    ElementSite const& site = m_sites->element(ins.site);
    auto const type = static_cast<ElementType>(site.typed);
    bool typed = false;
    if (site.kinds == ElementTyped) {
        switch (type) {
        case ElementType::Int8:
        case ElementType::Uint8:
        case ElementType::Uint8Clamped:
        case ElementType::Int16:
        case ElementType::Uint16:
        case ElementType::Int32:
        case ElementType::Uint32:
        case ElementType::Float32:
        case ElementType::Float64:
            typed = true;
            break;
        default:
            return false;
        }
    } else if (site.kinds != ElementDense) {
        return false;
    }
    bool const floats = typed && (type == ElementType::Float32 || type == ElementType::Float64);
    NodeId const object = top_node(operands - 1);
    NodeId const key = top_node(operands - 2);
    if (m_graph[object].rep != Rep::Tagged || is_constant(object))
        return false;
    // Everything asked first, so that nothing is added for an access
    // that turns out the baseline's.
    Rep const key_rep = m_graph[key].rep;
    if (key_rep != Rep::Float64 && !may_be_number(key, true))
        return false;
    NodeId stored = no_node;
    if (store) {
        stored = top_node(0);
        Rep const rep = m_graph[stored].rep;
        if (floats && !may_be_number(stored, false))
            return false;
        // An integer element takes an int32 as it is and a double cut to
        // its integer; a clamped one the int32 alone.
        if (typed && !floats && !(rep == Rep::Float64 && type != ElementType::Uint8Clamped) && !may_be_number(stored, true))
            return false;
    }
    NodeId index = no_node;
    if (key_rep == Rep::Float64) {
        index = checked(Op::Float64ToInt32, Rep::Int32, key);
    } else {
        index = int32_of(key);
        if (index == no_node)
            return false;
        rename(key, index);
    }
    auto const aux = static_cast<std::uint8_t>(typed ? 1 + site.typed : 0);
    if (!store) {
        bool const wide = typed && (type == ElementType::Uint32 || floats);
        NodeId const value = checked(Op::LoadElement, typed ? (wide ? Rep::Float64 : Rep::Int32) : Rep::Tagged, object, index, 0, aux);
        clobber(); // (a hole's read may go up the prototypes and run script)
        pop(2);
        push(value);
        return true;
    }
    NodeId value = stored;
    if (floats) {
        value = float64_of(stored);
    } else if (typed && m_graph[stored].rep != Rep::Float64) {
        value = int32_of(stored);
    }
    if (value == no_node)
        return false;
    if (value != stored)
        rename(stored, value);
    NodeId const kept = top_node(0);
    NodeId const made = checked(Op::StoreElement, Rep::None, object, index, 0, aux);
    m_graph[made].inputs[2] = value;
    clobber();
    pop(3);
    if (ins.op == Opcode::PutMemberKeep)
        push(kept);
    return true;
}

void Builder::count_own_envs()
{
    // Each instruction's count is what the one before left, or what a
    // jump to it brought (a handler is entered with the count it was
    // made under); where two ways disagree, or the function has a `with`,
    // nothing is counted.
    m_own_envs.assign(m_code.code.size(), -1);
    if (m_kernels == nullptr || m_kernels->scope == nullptr || m_code.code.empty())
        return;
    std::vector<int> counts(m_code.code.size(), -1);
    bool sound = true;
    auto const lead = [&](std::uint32_t to, int count) {
        if (to >= counts.size() || count < 0)
            sound = false;
        else if (counts[to] == -1)
            counts[to] = count;
        else if (counts[to] != count)
            sound = false;
    };
    counts[0] = 0;
    for (Handler const& handler : m_code.handlers)
        lead(handler.target, static_cast<int>(handler.env_depth));
    for (std::uint32_t pc = 0; pc < counts.size() && sound; ++pc) {
        Instruction const& ins = m_code.code[pc];
        int const count = counts[pc];
        if (count < 0)
            continue; // (reached by a jump back alone, or not at all)
        int after = count;
        bool falls = true;
        switch (ins.op) {
        case Opcode::PushEnv:
        case Opcode::PushBlockEnv:
        case Opcode::PushNamesEnv:
        case Opcode::ClassScope:
        case Opcode::ClassScopeNamedDyn:
            after = count + 1;
            break;
        case Opcode::PopEnv:
        case Opcode::ClassFinish:
            after = count - 1;
            break;
        case Opcode::PushWithEnv:
            sound = false;
            break;
        case Opcode::Jump:
            lead(ins.a, count);
            falls = false;
            break;
        case Opcode::ForOfNext:
            lead(ins.a, count);
            break;
        case Opcode::Switch:
            if (ins.b >= m_code.jump_tables.size()) {
                sound = false;
                break;
            }
            for (std::uint32_t const target : m_code.jump_tables[ins.b])
                lead(target, count);
            falls = false;
            break;
        case Opcode::Return:
        case Opcode::Throw:
            falls = false;
            break;
        default:
            if (is_conditional_jump(ins.op))
                lead(ins.a, count);
            break;
        }
        if (falls && pc + 1 < counts.size())
            lead(pc + 1, after);
    }
    if (sound)
        m_own_envs = std::move(counts);
}

NodeId Builder::binding_value(std::uint32_t pc, Instruction const& ins)
{
    js::Environment const* scope = nullptr;
    std::uint32_t hops = ins.a;
    bool const own = m_inline == nullptr;
    static bool const trace = std::getenv("SASHFOLD_OPT_TRACE") != nullptr;
    auto const why = [&](char const* text) {
        if (trace)
            std::fprintf(stderr, "graph: the binding %u out, slot %u, read at %u of the function at %u is not named: %s\n", ins.a, ins.b, pc,
                m_at->function != nullptr ? m_at->function->source_start : 0u, text);
        return no_node;
    };
    if (own) {
        if (m_kernels == nullptr || m_kernels->scope == nullptr)
            return why("no scope given");
        if (pc >= m_own_envs.size() || m_own_envs[pc] < 0)
            return why("the frame's environments are not followed");
        if (hops < static_cast<std::uint32_t>(m_own_envs[pc]))
            return why("the frame's own environment");
        if (false)
            return no_node;
        scope = static_cast<js::Environment const*>(m_kernels->scope);
        hops -= static_cast<std::uint32_t>(m_own_envs[pc]);
    } else {
        scope = m_inline->scope;
    }
    js::Environment const* env = scope;
    for (std::uint32_t i = 0; i < hops && env != nullptr; ++i)
        env = env->outer();
    if (env == nullptr || env->is_object_environment() || ins.b >= env->binding_count())
        return why(scope == nullptr ? "a callee that is no named function" : env == nullptr ? "no environment that far out" : "no slot there");
    if (own) {
        // The function's own code runs for every closure of the function.
        // A scope outside every function (a module's, a script's) is one
        // they are taken to share, and the code checks on the way in that
        // the frame's closure leads to it. Once one such scope is named,
        // the ones outward from it are as good; one inward of it is not.
        if (!outside_functions(env))
            return why("a function's own scope");
        if (m_graph.pin != nullptr && hops < m_graph.pin_hops)
            return why("inward of the scope named already");
    }
    js::Environment::Binding const& binding = env->binding_at(ins.b);
    if (binding.import_module != nullptr || !binding.initialized || binding.deletable)
        return why("an import, in its dead zone or deletable");
    Value const held = binding.value;
    if (held.is_undefined() || held.is_null() || held.is_empty())
        return why("undefined or null");
    if (own && m_graph.pin == nullptr) {
        m_graph.pin = env;
        m_graph.pin_hops = hops;
        m_graph.kept.push_back(env);
    }
    NodeId value = no_node;
    if (held.is_object() || held.is_string() || held.is_symbol() || held.is_bigint()) {
        value = add(Op::BindingValue, Rep::Tagged, pc, no_node, no_node, held.bits());
        m_graph.kept.push_back(held.as_cell());
    } else {
        value = constant(held.bits());
    }
    if (binding.mutable_) {
        NodeId const check = checked(Op::CheckBinding, Rep::None, no_node, no_node, held.bits());
        m_graph[check].source = env;
        m_graph[check].first = ins.b;
        m_graph.kept.push_back(env);
    }
    return value;
}

bool Builder::walk(std::uint32_t pc, Instruction const& ins)
{
    // A plain array walked in place (Interpreter::Impl::array_walk_step
    // and the functions beside it): the walk's three registers hold the array,
    // Empty, and the place. Every check leaves with the frame as the
    // instruction found it, for the baseline to make the step.
    void const* const facts = m_kernels->walk;
    if (ins.op == Opcode::GetIterator) {
        if (m_env.stack.empty())
            return false;
        NodeId const value = top_node(0);
        if (m_graph[value].rep != Rep::Tagged || is_constant(value))
            return false;
        NodeId const check = checked(Op::CheckPlainWalk, Rep::None, value);
        m_graph[check].source = facts;
        push(constant(Value::ValueEmpty));
        return true;
    }
    std::uint32_t const base = ins.op == Opcode::ForOfNext ? ins.b : ins.a;
    if (ins.op == Opcode::IteratorClose) {
        // Nothing to close while array iteration is as it was born.
        walk_flag(base);
        NodeId const check = checked(Op::CheckPlainWalk, Rep::None, no_node);
        m_graph[check].source = facts;
        return true;
    }
    NodeId const array = node_of(m_env.locals[base], slot_of_local(base));
    if (m_graph[array].rep != Rep::Tagged || is_constant(array))
        return false;
    walk_flag(base);
    NodeId const place = node_of(m_env.locals[base + 2], slot_of_local(base + 2));
    NodeId index = no_node;
    if (m_graph[place].rep == Rep::Int32) {
        index = place;
    } else if (m_graph[place].op == Op::TagInt32) {
        index = m_graph[place].inputs[0];
    } else if (is_constant(place)) {
        if (m_graph[place].bits != Value::ValueFalse)
            return false;
        index = add(Op::Constant, Rep::Int32, pc, no_node, no_node, 0);
    } else if (m_graph[place].rep == Rep::Tagged) {
        index = checked(Op::WalkIndex, Rep::Int32, place);
    } else {
        return false;
    }
    auto const stepped = [&](NodeId at) {
        // The element, and the place moved on by one (an index is below
        // the array's length, so the sum is an int32).
        NodeId const element = checked(Op::WalkElement, Rep::Tagged, array, at);
        NodeId next = no_node;
        if (m_graph[at].op == Op::Constant) {
            // (A pattern's first steps: the place is known.)
            next = add(Op::Constant, Rep::Int32, pc, no_node, no_node, (m_graph[at].bits & 0xFFFFFFFFu) + 1);
        } else {
            NodeId const one = add(Op::Constant, Rep::Int32, pc, no_node, no_node, 1);
            next = checked(Op::Int32Add, Rep::Int32, at, one);
        }
        m_env.locals[base + 2] = Entry { tagged(next), false };
        push(element);
    };
    if (ins.op == Opcode::IteratorStep) {
        // A pattern's step: the element when there is one (a walk at its
        // end, or over, is the baseline's to answer undefined for).
        stepped(index);
        return true;
    }
    // A for-of's step: on at the next instruction with the element, or
    // at `a` with the walk over. Each way is a block of its own, since
    // the two leave the frame differently.
    NodeId const length = checked(Op::ArrayLength, Rep::Int32, array);
    NodeId const more = add(Op::Int32Compare, Rep::Bool, pc, index, length, 0, static_cast<std::uint8_t>(BinaryOp::Less));
    add(Op::Branch, Rep::None, pc, more, no_node, 0, static_cast<std::uint8_t>(static_cast<std::uint8_t>(Test::Truthy) | 0x80));
    BlockId const here = m_block;
    m_out[here] = m_env;
    m_has_out[here] = true;
    m_out_reads[here] = m_reads;
    BlockId const over = new_block(pc, true);
    BlockId const on = new_block(pc, true);
    for (BlockId const made : { over, on }) {
        m_graph.blocks[made].reached = true;
        m_graph.blocks[made].predecessors.push_back(here);
        m_graph.blocks[here].successors.push_back(made);
    }
    auto const where = std::find(m_order.begin(), m_order.end(), here);
    m_order.insert(where == m_order.end() ? where : where + 1, { on, over });
    Environment const before = m_env;
    std::vector<Read> const reads = m_reads;
    m_block = over;
    m_env.locals[base + 2] = Entry { constant(Value::ValueTrue), false };
    touch();
    add(Op::Jump, Rep::None, pc);
    edge(ins.a);
    m_block = on;
    m_env = before;
    m_reads = reads;
    touch();
    stepped(index);
    return true;
}

bool Builder::number_call(std::uint32_t pc, Instruction const& ins)
{
    // A call of the one function its site has called, when that is a
    // function of numbers alone: the callee checked to be that function
    // still (once in a run of calls of it), its arguments taken for
    // numbers, and the sum done here or by a plain call of its kernel.
    if (m_kernels == nullptr || m_sites == nullptr || ins.site == no_site || left_at(pc))
        return false;
    std::uint32_t const argc = ins.a;
    if (argc < 1 || argc > 2 || m_env.stack.size() < static_cast<std::size_t>(argc) + 2)
        return false;
    CallSite const& site = m_sites->call(ins.site);
    if (site.many || site.target == nullptr || site.target->class_id() != Object::Class::Function)
        return false;
    auto const& function = *static_cast<Function const*>(site.target);
    void const* kernel = nullptr;
    if (argc == 1 && function.number_unary() != nullptr)
        kernel = reinterpret_cast<void const*>(function.number_unary());
    else if (argc == 2 && function.number_unary() == nullptr && function.number_binary() != nullptr)
        kernel = reinterpret_cast<void const*>(function.number_binary());
    if (kernel == nullptr)
        return false;
    NodeId const callee = top_node(argc + 1);
    if (m_graph[callee].rep != Rep::Tagged || is_constant(callee))
        return false;
    // Whether every argument can be the number the kernel takes, before
    // anything is added (a value that cannot is the baseline's call).
    bool const integers = kernel == m_kernels->imul;
    for (std::uint32_t i = 0; i < argc; ++i) {
        Node const& given = m_graph[top_node(i)];
        bool can = false;
        switch (given.rep) {
        case Rep::Int32:
            can = true;
            break;
        case Rep::Float64:
            can = given.op != Op::Constant || !integers;
            break;
        case Rep::Tagged:
            if (given.op == Op::Constant)
                can = integers ? int32_bits(given.bits) : number_bits(given.bits);
            else
                can = given.op != Op::TagBool;
            break;
        default:
            break;
        }
        if (!can)
            return false;
    }
    if (known(Read::Kernel, callee, kernel, argc) == no_node) {
        NodeId const check = checked(Op::CheckKernel, Rep::None, callee, no_node, 0, static_cast<std::uint8_t>(argc));
        m_graph[check].source = kernel;
        note(Read::Kernel, callee, kernel, argc, check);
    }
    NodeId result = no_node;
    if (integers) {
        NodeId const left = top_node(1);
        NodeId const right = top_node(0);
        // (Each cut to an int32 as the bit operators cut one.)
        NodeId const l = truncated_of(left, false);
        NodeId const r = l == no_node ? no_node : right == left ? l : truncated_of(right, false);
        if (l == no_node || r == no_node)
            return false;
        if (m_graph[l].op != Op::Float64Truncate)
            rename(left, l);
        if (m_graph[r].op != Op::Float64Truncate)
            rename(right, r);
        result = add(Op::Int32Imul, Rep::Int32, pc, l, r);
    } else {
        NodeId const first = top_node(argc - 1);
        NodeId const x = float64_of(first);
        if (x == no_node)
            return false;
        rename(first, x);
        NodeId y = no_node;
        if (argc == 2) {
            NodeId const second = top_node(0);
            y = second == first ? x : float64_of(second);
            if (y == no_node)
                return false;
            rename(second, y);
        }
        Op made = Op::CallNumber;
        if (kernel == m_kernels->sqrt)
            made = Op::Float64Sqrt;
        else if (kernel == m_kernels->abs)
            made = Op::Float64Abs;
        else if (kernel == m_kernels->floor && m_kernels->rounds)
            made = Op::Float64Floor;
        else if (kernel == m_kernels->max)
            made = Op::Float64Max;
        else if (kernel == m_kernels->min)
            made = Op::Float64Min;
        else if (kernel == m_kernels->hypot && argc == 2)
            made = Op::Float64Hypot;
        result = made == Op::Float64Hypot ? checked(made, Rep::Float64, x, y)
                                          : add(made, Rep::Float64, pc, x, y, 0, static_cast<std::uint8_t>(argc));
        if (made == Op::CallNumber)
            m_graph[result].source = kernel;
    }
    pop(argc + 2);
    push(result);
    return true;
}

// A named read whose base has been a string each time: its length, or a
// method of the realm's String.prototype, read from where that keeps it.
bool Builder::string_member(Instruction const& ins)
{
    if (m_kernels == nullptr || m_kernels->string_member == nullptr)
        return false;
    NodeId const string = top_node();
    void const* const name = m_at->names[ins.a];
    bool const length = name == m_kernels->length_name;
    std::uint32_t slot = 0;
    std::uint32_t epoch = 0;
    void* const prototype = length ? nullptr : m_kernels->string_member(m_kernels->string_member_of, name, &slot, &epoch);
    if (!length && prototype == nullptr)
        return false;
    void const* const realm = length ? nullptr : m_kernels->string_realm;
    if (known(Read::String, string, realm, 0) == no_node) {
        NodeId const check = checked(Op::CheckString, Rep::None, string);
        m_graph[check].source = realm;
        note(Read::String, string, realm, 0, check);
    }
    NodeId value = no_node;
    if (length) {
        value = checked(Op::StringLength, Rep::Int32, string);
    } else {
        value = known(Read::Held, no_node, prototype, slot);
        if (value == no_node) {
            value = checked(Op::LoadHeldSlot, Rep::Tagged, no_node, no_node, static_cast<std::uint64_t>(epoch) << 32 | slot);
            m_graph[value].source = prototype;
            note(Read::Held, no_node, prototype, slot, value);
        }
    }
    pop();
    push(value);
    return true;
}

bool Builder::named(std::uint32_t pc, Instruction const& ins)
{
    if (m_sites == nullptr || ins.site == no_site || ins.a >= m_at->names.size())
        return false;
    PropertySite const& site = m_sites->property(ins.site);
    NodeId const object = top_node();
    if (m_graph[object].rep != Rep::Tagged || is_constant(object))
        return false;
    // A site of several shapes, or one whose one shape turned out not to
    // be the only one (optimized code left here): the read that looks
    // through all the site knows and takes the rest to the step. That may
    // run script, so nothing read before it is known after it.
    auto const many = [&] {
        // (In a callee built in, what neither the site nor the cache for
        // sites of many shapes knows leaves and makes the frame: once it
        // has, the call stays a call.)
        if (m_inline != nullptr && (left_at(pc) || (site.state != PropertySite::Polymorphic && site.state != PropertySite::Megamorphic)))
            return false;
        NodeId const value = checked(Op::LoadNamed, Rep::Tagged, object);
        clobber();
        pop();
        push(value);
        return true;
    };
    if (left_at(pc))
        return site.state != PropertySite::Empty && many();
    if (site.state == PropertySite::Empty && site.on_string)
        return string_member(ins);
    if (site.state == PropertySite::Polymorphic || site.state == PropertySite::Megamorphic)
        return many();
    if (site.state != PropertySite::Monomorphic)
        return false;
    PropertyEntry const& answer = site.first;
    if (answer.kind == CacheKind::ArrayLength) {
        NodeId const length = checked(Op::ArrayLength, Rep::Int32, object);
        pop();
        push(length);
        return true;
    }
    if (answer.kind == CacheKind::ProtoAccessor && m_kernels != nullptr && m_kernels->prototype_epoch != nullptr && answer.other != nullptr
        && answer.shape != nullptr && !answer.shape->is_dictionary() && answer.stamp == *m_kernels->prototype_epoch) {
        // A getter up the chain whose common case is a plain function: a
        // typed array's length is read here, another's by the lookup that
        // knows of such getters.
        Value const held = static_cast<Object const*>(answer.other)->slot_value(answer.slot);
        Object const* const getter = held.is_lazy_mark() ? nullptr : static_cast<AccessorPair const*>(held.as_cell())->getter;
        if (getter == nullptr || getter->class_id() != Object::Class::Function)
            return false;
        if (static_cast<Function const*>(getter)->is_script())
            return inline_getter(pc, ins, answer, *static_cast<ScriptFunction const*>(getter));
        if (!static_cast<Function const*>(getter)->quick_takes(0))
            return false;
        if (reinterpret_cast<void const*>(static_cast<Function const*>(getter)->quick()) != m_kernels->typed_length)
            return many();
        if (known(Read::Shape, object, answer.shape, 0) == no_node) {
            NodeId const check = checked(Op::CheckShape, Rep::None, object);
            m_graph[check].source = answer.shape;
            note(Read::Shape, object, answer.shape, 0, check);
        }
        if (known(Read::Getter, no_node, answer.other, answer.slot) == no_node) {
            NodeId const check = checked(Op::CheckGetter, Rep::None, no_node, no_node, static_cast<std::uint64_t>(answer.stamp) << 32 | answer.slot);
            m_graph[check].source = answer.other;
            note(Read::Getter, no_node, answer.other, answer.slot, check);
        }
        NodeId const length = checked(Op::TypedLength, Rep::Int32, object);
        pop();
        push(length);
        return true;
    }
    // One shape, the property its own or a prototype's: the shape
    // compared by its address (once in a run of reads of the object), the
    // value read from where that shape keeps it (once too).
    bool const own = answer.kind == CacheKind::OwnData;
    if (!own && answer.kind != CacheKind::ProtoData)
        return false;
    if (answer.shape == nullptr || answer.shape->is_dictionary() || (!own && answer.other == nullptr)) {
        // An object that keeps its properties in a table of its own (one
        // with many, as Math has): the site's answer read where the site
        // keeps it, with the tests the answer wants.
        void const* const name = m_at->names[ins.a];
        NodeId value = known(Read::Named, object, name, 0);
        if (value == no_node) {
            value = checked(Op::LoadNamedOne, Rep::Tagged, object, no_node, reinterpret_cast<std::uint64_t>(name));
            m_graph[value].source = &site;
            note(Read::Named, object, name, 0, value);
        }
        pop();
        push(value);
        return true;
    }
    if (known(Read::Shape, object, answer.shape, 0) == no_node) {
        NodeId const check = checked(Op::CheckShape, Rep::None, object);
        m_graph[check].source = answer.shape;
        note(Read::Shape, object, answer.shape, 0, check);
    }
    NodeId value = own ? known(Read::Slot, object, nullptr, answer.slot) : known(Read::Held, no_node, answer.other, answer.slot);
    if (value == no_node) {
        if (own) {
            value = checked(Op::LoadSlot, Rep::Tagged, object, no_node, answer.slot);
            note(Read::Slot, object, nullptr, answer.slot, value);
        } else {
            value = checked(Op::LoadHeldSlot, Rep::Tagged, no_node, no_node, static_cast<std::uint64_t>(answer.stamp) << 32 | answer.slot);
            m_graph[value].source = answer.other;
            note(Read::Held, no_node, answer.other, answer.slot, value);
        }
    }
    pop();
    push(value);
    return true;
}

bool Builder::string_equality(Instruction const& ins, std::uint8_t seen)
{
    // `x.kind === "door"`: a strict comparison with a string the code
    // names is a comparison of strings whatever the other operand is (a
    // value that is no string is unequal to one). Without such a string,
    // the site must have seen strings alone; anything else is the step's.
    auto const op = static_cast<BinaryOp>(ins.a);
    bool const strict = op == BinaryOp::StrictEqual || op == BinaryOp::StrictNotEqual;
    NodeId left = top_node(1);
    NodeId right = top_node(0);
    // `x === undefined`, `x !== null`: such a value is strictly equal to
    // itself alone, so the comparison is one of the values' bits.
    auto const plain = [&](NodeId id) {
        Node const& node = m_graph[id];
        return node.op == Op::Constant && node.rep == Rep::Tagged && node.source == nullptr
            && (node.bits == Value::ValueUndefined || node.bits == Value::ValueNull || node.bits == Value::ValueTrue || node.bits == Value::ValueFalse);
    };
    if (strict && (plain(left) || plain(right))) {
        NodeId const value = plain(right) ? left : right;
        NodeId const named = plain(right) ? right : left;
        Rep const rep = m_graph[value].rep;
        if (is_constant(value) || (rep != Rep::Tagged && rep != Rep::Bool))
            return false;
        NodeId const result = add(Op::SameValue, Rep::Bool, m_pc, value, no_node, m_graph[named].bits, static_cast<std::uint8_t>(ins.a));
        pop(2);
        push(result);
        return true;
    }
    if (m_graph[left].rep != Rep::Tagged || m_graph[right].rep != Rep::Tagged || is_constant(left) || is_constant(right))
        return false;
    auto const named = [&](NodeId id) -> JsString const* {
        Node const& node = m_graph[id];
        if (node.op != Op::LoadConstant || node.source == nullptr)
            return nullptr;
        Value const& value = *static_cast<Value const*>(node.source);
        return value.is_string() ? value.as_string() : nullptr;
    };
    JsString const* l = named(left);
    JsString const* r = named(right);
    if (!(strict && (l != nullptr || r != nullptr)) && seen != OperandString)
        return false;
    if (l != nullptr && r == nullptr) {
        std::swap(left, right);
        std::swap(l, r);
    }
    std::uint64_t const bits = (r != nullptr ? 1u : 0u) | (r != nullptr && r->is_atom() ? 2u : 0u) | (l != nullptr ? 4u : 0u);
    NodeId const result = checked(Op::StringEqual, Rep::Bool, left, right, bits, static_cast<std::uint8_t>(ins.a));
    // (A loose comparison's step converts an operand that is no string,
    // which can run script.)
    if (!strict)
        clobber();
    pop(2);
    push(result);
    return true;
}

bool Builder::binary(std::uint32_t pc, Instruction const& ins)
{
    auto const op = static_cast<BinaryOp>(ins.a);
    enum class Kind { Arithmetic, Divide, Remainder, Bits, Shift, Compare };
    Kind kind = Kind::Arithmetic;
    switch (op) {
    case BinaryOp::Add:
    case BinaryOp::Subtract:
    case BinaryOp::Multiply:
        break;
    case BinaryOp::Divide:
        kind = Kind::Divide;
        break;
    case BinaryOp::Remainder:
        kind = Kind::Remainder;
        break;
    case BinaryOp::BitwiseAnd:
    case BinaryOp::BitwiseOr:
    case BinaryOp::BitwiseXor:
        kind = Kind::Bits;
        break;
    case BinaryOp::LeftShift:
    case BinaryOp::RightShift:
    case BinaryOp::UnsignedRightShift:
        kind = Kind::Shift;
        break;
    case BinaryOp::Less:
    case BinaryOp::LessEqual:
    case BinaryOp::Greater:
    case BinaryOp::GreaterEqual:
    case BinaryOp::StrictEqual:
    case BinaryOp::StrictNotEqual:
    case BinaryOp::Equal:
    case BinaryOp::NotEqual:
        kind = Kind::Compare;
        break;
    default:
        return false;
    }
    std::uint8_t seen = ins.site != no_site && m_sites != nullptr ? m_sites->operands(ins.site) : 0;
    if ((op == BinaryOp::StrictEqual || op == BinaryOp::StrictNotEqual || op == BinaryOp::Equal || op == BinaryOp::NotEqual) && string_equality(ins, seen))
        return true;
    if ((seen & ~(OperandInt32 | OperandDouble)) != 0)
        return false;
    NodeId const left = top_node(1);
    NodeId const right = top_node(0);
    Rep const left_rep = m_graph[left].rep;
    Rep const right_rep = m_graph[right].rep;
    auto const numeric = [&](NodeId id, Rep rep) {
        return rep == Rep::Int32 || rep == Rep::Float64 || (is_constant(id) && number_bits(m_graph[id].bits))
            || m_graph[id].op == Op::TagInt32 || m_graph[id].op == Op::TagFloat64;
    };
    // Never run and the operands not known to be numbers: nothing to go by.
    if (seen == 0 && !(numeric(left, left_rep) && numeric(right, right_rep)))
        return false;
    bool const integers = kind == Kind::Bits || kind == Kind::Shift;
    // A remainder of int32s alone (a double's is the baseline's), and one
    // the optimized code has not left at: by a divisor of zero or below,
    // or with minus zero for its answer.
    if (kind == Kind::Remainder && (seen != OperandInt32 || left_at(pc) || left_rep == Rep::Float64 || right_rep == Rep::Float64))
        return false;
    if (left_at(pc)) {
        // Optimized code left here before: with int32s alone seen since,
        // the answer was no int32. A bit operator that left takes its
        // operands for numbers to cut, where doubles have been seen since
        // and none of them was too far from zero to cut.
        if (integers && (wide_at(pc) || (seen & OperandDouble) == 0))
            return false;
        seen |= OperandDouble;
    }
    auto const is_double = [&](NodeId id, Rep rep) {
        return rep == Rep::Float64 || m_graph[id].op == Op::TagFloat64 || (is_constant(id) && number_bits(m_graph[id].bits) && !int32_bits(m_graph[id].bits));
    };
    bool const doubles = kind == Kind::Divide || (!integers && ((seen & OperandDouble) != 0 || is_double(left, left_rep) || is_double(right, right_rep)));
    if (kind == Kind::Remainder && doubles)
        return false;
    if (kind == Kind::Shift && !(is_constant(right) && int32_bits(m_graph[right].bits)))
        return false;
    NodeId l = no_node;
    NodeId r = no_node;
    if (doubles) {
        l = float64_of(left);
        r = l == no_node ? no_node : right == left ? l : float64_of(right);
    } else if (integers) {
        bool const cut = (seen & OperandDouble) != 0;
        l = truncated_of(left, cut);
        r = l == no_node ? no_node : kind == Kind::Shift ? right : right == left ? l : truncated_of(right, cut);
    } else {
        l = int32_of(left);
        r = l == no_node ? no_node : right == left ? l : int32_of(right);
    }
    if (l == no_node || r == no_node)
        return false;
    // A value found to be a number is that number wherever else it is
    // kept (one cut to an int32 is not the value it was cut from).
    auto const stands_for = [&](NodeId value) { return m_graph[value].op != Op::Float64Truncate && !(m_graph[value].op == Op::Constant && m_graph[value].rep == Rep::Int32); };
    if (stands_for(l))
        rename(left, l);
    if (kind != Kind::Shift && stands_for(r))
        rename(right, r);
    NodeId result = no_node;
    if (kind == Kind::Compare) {
        result = add(doubles ? Op::Float64Compare : Op::Int32Compare, Rep::Bool, pc, l, r, 0, ins.a);
    } else if (doubles) {
        Op made = op == BinaryOp::Add ? Op::Float64Add : op == BinaryOp::Subtract ? Op::Float64Sub : op == BinaryOp::Multiply ? Op::Float64Mul : Op::Float64Div;
        if (made == Op::Float64Div && m_graph[r].op == Op::Constant && m_graph[r].rep == Rep::Float64) {
            // A division by a power of two is a multiplication by its
            // inverse, to the last bit (the inverse is exact), and the
            // processor multiplies several times as fast as it divides.
            double divisor = 0;
            std::memcpy(&divisor, &m_graph[r].bits, sizeof divisor);
            int exponent = 0;
            double const fraction = std::frexp(divisor, &exponent);
            if ((fraction == 0.5 || fraction == -0.5) && exponent > -1000 && exponent < 1000) {
                double const inverse = 1.0 / divisor;
                std::uint64_t bits = 0;
                std::memcpy(&bits, &inverse, sizeof bits);
                r = add(Op::Constant, Rep::Float64, pc, no_node, no_node, bits);
                made = Op::Float64Mul;
            }
        }
        result = add(made, Rep::Float64, pc, l, r);
    } else if (kind == Kind::Remainder) {
        result = checked(Op::Int32Mod, Rep::Int32, l, r);
    } else if (kind == Kind::Arithmetic) {
        Op const made = op == BinaryOp::Add ? Op::Int32Add : op == BinaryOp::Subtract ? Op::Int32Sub : Op::Int32Mul;
        result = checked(made, Rep::Int32, l, r);
    } else if (kind == Kind::Bits) {
        Op const made = op == BinaryOp::BitwiseAnd ? Op::Int32And : op == BinaryOp::BitwiseOr ? Op::Int32Or : Op::Int32Xor;
        result = add(made, Rep::Int32, pc, l, r);
    } else {
        std::uint64_t const count = m_graph[right].bits & 31;
        if (op == BinaryOp::UnsignedRightShift && count == 0) {
            // A uint32, which may be past the int32s: kept as a double.
            result = add(Op::Uint32ToFloat64, Rep::Float64, pc, l);
            pop(2);
            push(result);
            return true;
        }
        Op const made = op == BinaryOp::LeftShift ? Op::Int32Shl : op == BinaryOp::RightShift ? Op::Int32Sar : Op::Int32Shr;
        result = add(made, Rep::Int32, pc, l, no_node, count);
    }
    pop(2);
    push(result);
    return true;
}

bool Builder::instruction(std::uint32_t pc)
{
    Instruction const& ins = m_at->code[pc];
    m_pc = pc;
    int const after = m_inline == nullptr && pc + 1 < m_count ? m_depth[pc + 1] : 0;
    auto const leave_to_baseline = [&] {
        if (m_inline != nullptr && never_ran(pc, ins)) {
            // In a callee built in, an instruction that has not run yet
            // (a branch the callee has not taken): the way out, which
            // makes the callee's frame; nothing follows it. Once it has
            // been taken, the next graph goes by what the instruction
            // has seen since.
            checked(Op::Leave, Rep::None, no_node);
            m_ended = true;
            return true;
        }
        generic(pc, after);
        return true;
    };
    switch (ins.op) {
    case Opcode::Nop:
        return true;
    case Opcode::PushUndefined:
        push(constant(Value::ValueUndefined));
        return true;
    case Opcode::PushNull:
        push(constant(Value::ValueNull));
        return true;
    case Opcode::PushTrue:
        push(constant(Value::ValueTrue));
        return true;
    case Opcode::PushFalse:
        push(constant(Value::ValueFalse));
        return true;
    case Opcode::PushEmpty:
        push(constant(Value::ValueEmpty));
        return true;
    case Opcode::PushInt:
        if (ins.a > 0x7FFFFFFFu)
            return leave_to_baseline();
        if (ins.a <= 0xFFFFu)
            push(constant(Value::NumberTag | ins.a));
        else
            push(constant(Value::NumberTag | ins.a, &ins.a, true));
        return true;
    case Opcode::PushConstant:
        if (ins.a >= m_at->constants.size())
            return leave_to_baseline();
        if (Value const& value = m_at->constants[ins.a]; value.is_string()) {
            // (Read where the block keeps it: the code names no cell.)
            NodeId const id = add(Op::LoadConstant, Rep::Tagged, pc);
            m_graph[id].source = &value;
            push(id);
            return true;
        }
        if (!m_at->constants[ins.a].is_number())
            return leave_to_baseline();
        if (Value const& value = m_at->constants[ins.a]; value.is_int32() && value.as_int32() >= -0x8000 && value.as_int32() <= 0xFFFF)
            push(constant(value.bits()));
        else
            push(constant(value.bits(), &value, false));
        return true;
    case Opcode::Pop:
        pop();
        return true;
    case Opcode::Dup:
        push(top_node());
        return true;
    case Opcode::Over:
        push(top_node(1));
        return true;
    case Opcode::Swap: {
        NodeId const upper = top_node(0);
        NodeId const lower = top_node(1);
        m_env.stack[m_env.stack.size() - 1] = Entry { lower, false };
        m_env.stack[m_env.stack.size() - 2] = Entry { upper, false };
        touch();
        return true;
    }
    case Opcode::LoadReg:
        if (ins.a >= m_env.locals.size())
            return false;
        push(node_of(m_env.locals[ins.a], slot_of_local(ins.a)));
        return true;
    case Opcode::GetLocal:
    case Opcode::SetLocal: {
        if (ins.a >= m_env.locals.size())
            return false;
        if (ins.op == Opcode::SetLocal && (ins.flags & 1) != 0)
            return leave_to_baseline();
        NodeId held = node_of(m_env.locals[ins.a], slot_of_local(ins.a));
        if (is_constant(held) && m_graph[held].bits == Value::ValueEmpty)
            return leave_to_baseline(); // the dead zone is the baseline's to report
        if (may_be_hole(held)) {
            if (left_at(pc))
                return leave_to_baseline();
            NodeId const sure = checked(Op::CheckNotHole, Rep::Tagged, held);
            rename(held, sure);
            held = sure;
        }
        if (ins.op == Opcode::GetLocal) {
            push(held);
            return true;
        }
        m_env.locals[ins.a] = Entry { top_node(), false };
        touch();
        return true;
    }
    case Opcode::StoreReg:
        if (ins.a >= m_env.locals.size())
            return false;
        m_env.locals[ins.a] = Entry { top_node(), false };
        pop();
        return true;
    case Opcode::StoreRegKeep:
        if (ins.a >= m_env.locals.size())
            return false;
        m_env.locals[ins.a] = Entry { top_node(), false };
        touch();
        return true;
    case Opcode::LoadArgument:
        if (m_inline != nullptr)
            push(ins.a < m_inline->arguments.size() ? m_inline->arguments[ins.a] : constant(Value::ValueUndefined));
        else
            push(add(Op::Argument, Rep::Tagged, pc, no_node, no_node, ins.a));
        return true;
    case Opcode::ToNumeric: {
        NodeId const held = top_node();
        Node const value = m_graph[held];
        if (value.rep == Rep::Int32 || value.rep == Rep::Float64 || value.op == Op::TagInt32 || value.op == Op::TagFloat64
            || (is_constant(held) && number_bits(value.bits)))
            return true;
        return leave_to_baseline();
    }
    case Opcode::Inc:
    case Opcode::Dec: {
        NodeId const value = top_node();
        Rep const rep = m_graph[value].rep;
        if (left_at(pc) || rep == Rep::Bool)
            return leave_to_baseline();
        if (rep == Rep::Float64 || m_graph[value].op == Op::TagFloat64) {
            NodeId const number = float64_of(value);
            double const one = 1.0;
            std::uint64_t bits = 0;
            std::memcpy(&bits, &one, sizeof bits);
            NodeId const step = add(Op::Constant, Rep::Float64, pc, no_node, no_node, bits);
            NodeId const result = add(ins.op == Opcode::Inc ? Op::Float64Add : Op::Float64Sub, Rep::Float64, pc, number, step);
            pop();
            push(result);
            return true;
        }
        // (A counter, most often: taken for an int32 until it is seen not to be.)
        NodeId const number = int32_of(value);
        if (number == no_node)
            return leave_to_baseline();
        rename(value, number);
        NodeId const step = add(Op::Constant, Rep::Int32, pc, no_node, no_node, 1);
        NodeId const result = checked(ins.op == Opcode::Inc ? Op::Int32Add : Op::Int32Sub, Rep::Int32, number, step);
        pop();
        push(result);
        return true;
    }
    case Opcode::Binary:
        if (m_env.stack.size() >= 2 && binary(pc, ins))
            return true;
        return leave_to_baseline();
    case Opcode::Unary: {
        if (static_cast<UnaryOp>(ins.a) == UnaryOp::Minus && !left_at(pc) && !m_env.stack.empty()) {
            // A number's negative: a constant's known now, any other
            // taken away from −0 as a double (which gives 0 its sign).
            NodeId const value = top_node();
            if (is_constant(value)) {
                if (!number_bits(m_graph[value].bits))
                    return leave_to_baseline();
                Value held;
                std::uint64_t const bits = m_graph[value].bits;
                std::memcpy(static_cast<void*>(&held), &bits, sizeof held);
                Value const made = Value::number(-held.as_number());
                // (More than sixteen bits of it would be the page's choice
                // in the code: such a one is the baseline's.)
                if (!made.is_int32() || made.as_int32() < -0x8000 || made.as_int32() > 0xFFFF)
                    return leave_to_baseline();
                pop();
                push(constant(made.bits()));
                return true;
            }
            if (!may_be_number(value, false))
                return leave_to_baseline();
            NodeId const number = float64_of(value);
            if (number == no_node)
                return leave_to_baseline();
            rename(value, number);
            double const zero = -0.0;
            std::uint64_t bits = 0;
            std::memcpy(&bits, &zero, sizeof bits);
            NodeId const from = add(Op::Constant, Rep::Float64, pc, no_node, no_node, bits);
            NodeId const result = add(Op::Float64Sub, Rep::Float64, pc, from, number);
            pop();
            push(result);
            return true;
        }
        if (static_cast<UnaryOp>(ins.a) != UnaryOp::Not || left_at(pc))
            return leave_to_baseline();
        NodeId const value = top_node();
        if (is_constant(value)) {
            // `!0` and `!1`, as shortened code writes true and false:
            // known as the graph is made.
            Value held;
            std::uint64_t const bits = m_graph[value].bits;
            std::memcpy(static_cast<void*>(&held), &bits, sizeof held);
            bool truthy = false;
            if (held.is_number())
                truthy = held.as_number() != 0 && held.as_number() == held.as_number();
            else if (bits == Value::ValueTrue)
                truthy = true;
            else if (bits != Value::ValueFalse && !held.is_nullish())
                return leave_to_baseline();
            pop();
            push(constant(truthy ? Value::ValueFalse : Value::ValueTrue));
            return true;
        }
        NodeId const truth = m_graph[value].rep == Rep::Bool ? value : checked(Op::ToBool, Rep::Bool, value);
        NodeId const result = add(Op::BoolNot, Rep::Bool, pc, truth);
        pop();
        push(result);
        return true;
    }
    case Opcode::Jump:
        add(Op::Jump, Rep::None, pc);
        edge(ins.a);
        m_ended = true;
        return true;
    case Opcode::JumpIfTrue:
    case Opcode::JumpIfFalse:
    case Opcode::JumpIfTrueKeep:
    case Opcode::JumpIfFalseKeep: {
        if (left_at(pc)) {
            // (The baseline's own jump, which takes either way.)
            generic(pc, after);
            edge(ins.a);
            if (pc + 1 < m_count)
                edge(pc + 1);
            m_ended = true;
            return true;
        }
        bool const keep = ins.op == Opcode::JumpIfTrueKeep || ins.op == Opcode::JumpIfFalseKeep;
        bool const on_false = ins.op == Opcode::JumpIfFalse || ins.op == Opcode::JumpIfFalseKeep;
        NodeId const value = top_node();
        std::uint32_t const before = state();
        if (!keep)
            pop();
        branch(pc, ins, value, Test::Truthy, on_false, before);
        return true;
    }
    case Opcode::JumpIfNullish:
    case Opcode::JumpIfNotNullishKeep:
    case Opcode::JumpIfNotUndefined:
    case Opcode::JumpIfEmpty: {
        NodeId const value = tagged(top_node());
        std::uint32_t const before = state();
        if (ins.op != Opcode::JumpIfNotNullishKeep)
            pop();
        Test const test = ins.op == Opcode::JumpIfEmpty ? Test::Empty : ins.op == Opcode::JumpIfNotUndefined ? Test::Undefined : Test::Nullish;
        branch(pc, ins, value, test, ins.op == Opcode::JumpIfNotNullishKeep || ins.op == Opcode::JumpIfNotUndefined, before);
        return true;
    }
    case Opcode::Return: {
        if (m_inline != nullptr) {
            // (On to what follows the call: where, the call's builder
            // says. The value as it is held: a number goes on to the
            // caller's sums unboxed.)
            NodeId const value = top_node();
            add(Op::Jump, Rep::None, pc);
            m_inline->returns.emplace_back(m_block, value);
            m_ended = true;
            return true;
        }
        NodeId const value = tagged(top_node());
        add(Op::Return, Rep::None, pc, value, no_node, m_env.stack.size());
        m_ended = true;
        return true;
    }
    case Opcode::Step:
        // (Its last turn, and the interrupt that brings, are the engine's:
        // made with the frame written and every register kept.)
        if (m_inline != nullptr) {
            m_inline->failed = true;
            return true;
        }
        clobber();
        checked(Op::Step, Rep::None, no_node);
        return true;
    case Opcode::LoadThis:
        // The frame's own (one kept in the function's environment, and a
        // derived constructor's before super(), leave).
        if (left_at(pc))
            return leave_to_baseline();
        if (m_inline != nullptr && !m_inline->has_this)
            return leave_to_baseline();
        if (m_inline != nullptr)
            push(m_inline->receiver); // (strict code: taken as the call gave it)
        else
            push(checked(Op::This, Rep::Tagged, no_node));
        return true;
    case Opcode::GetScoped: {
        if (left_at(pc) || ins.a > 16 || ins.b >= (1u << 20) || ins.flags != 0)
            return leave_to_baseline();
        std::uint64_t const key = static_cast<std::uint64_t>(ins.a) << 24 | ins.b;
        // (A callee built in makes no environment: its innermost is its
        // function's scope.)
        NodeId const of = m_inline != nullptr ? m_inline->function : no_node;
        NodeId value = known(Read::Scoped, of, nullptr, key);
        if (value == no_node) {
            value = binding_value(pc, ins);
            if (value != no_node)
                note(Read::Scoped, of, nullptr, key, value);
        }
        if (value == no_node) {
            value = checked(Op::LoadScoped, Rep::Tagged, of, no_node, key);
            note(Read::Scoped, of, nullptr, key, value);
        }
        push(value);
        return true;
    }
    case Opcode::SetScoped: {
        // A closure's variable written (the value stays on the stack):
        // the binding found as a read finds it, written when it has been
        // initialized and is no constant; anything else leaves. Another
        // name of this graph may be the same binding (a callee built in
        // counts its environments from its own function), so nothing
        // read from an environment before is known after, but this.
        if (left_at(pc) || ins.a > 16 || ins.b >= (1u << 20) || ins.flags != 0 || m_env.stack.empty())
            return leave_to_baseline();
        std::uint64_t const key = static_cast<std::uint64_t>(ins.a) << 24 | ins.b;
        NodeId const of = m_inline != nullptr ? m_inline->function : no_node;
        NodeId const value = tagged(top_node());
        checked(Op::StoreScoped, Rep::None, of, value, key);
        std::erase_if(m_reads, [](Read const& read) { return read.kind == Read::Scoped; });
        note(Read::Scoped, of, nullptr, key, value);
        return true;
    }
    case Opcode::GetName: {
        if (left_at(pc) || m_sites == nullptr || ins.site == no_site || ins.a >= m_at->names.size())
            return leave_to_baseline();
        PropertySite const& site = m_sites->property(ins.site);
        if (site.state != PropertySite::Monomorphic || (site.first.kind != CacheKind::GlobalData && site.first.kind != CacheKind::GlobalLexical))
            return leave_to_baseline();
        void const* const name = m_at->names[ins.a];
        NodeId value = known(Read::Global, no_node, name, 0);
        if (value == no_node) {
            value = checked(Op::LoadGlobal, Rep::Tagged, no_node, no_node, reinterpret_cast<std::uint64_t>(name));
            m_graph[value].source = &site;
            note(Read::Global, no_node, name, 0, value);
        }
        push(value);
        return true;
    }
    case Opcode::GetMemberNamed:
        if (!m_env.stack.empty() && named(pc, ins))
            return true;
        return leave_to_baseline();
    case Opcode::Call:
        m_call_cold = false;
        if (number_call(pc, ins) || quick_call(pc, ins) || inline_call(pc, ins))
            return true;
        if (m_inline != nullptr && m_call_cold) {
            // In a callee built in, a call of a function that has no
            // code of its own yet: one called a time or two, down a path
            // the callee seldom takes (the making of what a getter keeps).
            // The way out, as for an instruction that never ran. Each
            // time it is taken the function is called once more, so a
            // path taken often after all soon has a callee with code,
            // and the next writing sees a call like any other.
            checked(Op::Leave, Rep::None, no_node);
            m_ended = true;
            return true;
        }
        specialized_call(pc, ins);
        return leave_to_baseline();
    case Opcode::GetMember:
    case Opcode::PutMember:
    case Opcode::PutMemberKeep:
        if (element(pc, ins))
            return true;
        return leave_to_baseline();
    case Opcode::Throw:
    case Opcode::Switch:
        generic(pc, 0);
        m_ended = true;
        return true;
    case Opcode::GetIterator:
    case Opcode::IteratorStep:
    case Opcode::IteratorClose:
        if (m_inline == nullptr && walks(pc) && walk(pc, ins))
            return true;
        return leave_to_baseline();
    case Opcode::ForOfNext:
        if (m_inline == nullptr && walks(pc) && walk(pc, ins))
            return true;
        // The baseline's step of the walk, which goes on at the next
        // instruction with the value or leaves the loop at `a`.
        generic(pc, m_depth[pc] + 1);
        {
            Environment const on = m_env;
            m_env.stack.resize(static_cast<std::size_t>(m_depth[pc]));
            edge(ins.a);
            m_env = on;
        }
        if (pc + 1 < m_count)
            edge(pc + 1);
        m_ended = true;
        return true;
    default:
        return leave_to_baseline();
    }
}

void print_node(Graph const& graph, NodeId id, std::string& out)
{
    Node const& node = graph[id];
    out += "  ";
    if (node.rep != Rep::None) {
        out += "n" + std::to_string(id) + ":";
        out += node.rep == Rep::Tagged ? "t" : node.rep == Rep::Int32 ? "i" : node.rep == Rep::Float64 ? "d" : "b";
        out += " = ";
    }
    out += op_name(node.op);
    if (node.op == Op::Phi) {
        for (std::uint32_t i = 0; i < node.count; ++i) {
            NodeId const input = graph.phi_inputs[node.first + i];
            out += input == no_node ? " ?" : " n" + std::to_string(input);
        }
        out += " (slot " + std::to_string(node.bits) + ")";
    } else {
        for (NodeId const input : node.inputs) {
            if (input != no_node)
                out += " n" + std::to_string(input);
        }
        switch (node.op) {
        case Op::Constant:
            if (node.rep == Rep::Int32) {
                out += " " + std::to_string(static_cast<std::int32_t>(node.bits));
            } else if (node.rep == Rep::Float64) {
                double number = 0;
                std::memcpy(&number, &node.bits, sizeof number);
                out += " " + std::to_string(number);
            } else if ((node.bits & Value::NumberTag) == Value::NumberTag) {
                out += " int " + std::to_string(static_cast<std::int32_t>(node.bits));
            } else if (node.bits == Value::ValueUndefined) {
                out += " undefined";
            } else if (node.bits == Value::ValueNull) {
                out += " null";
            } else if (node.bits == Value::ValueTrue) {
                out += " true";
            } else if (node.bits == Value::ValueFalse) {
                out += " false";
            } else if (node.bits == Value::ValueEmpty) {
                out += " (the hole)";
            } else {
                out += " (a number)";
            }
            break;
        case Op::Argument:
        case Op::FrameSlot:
        case Op::StoreFrameSlot:
        case Op::Int32Shl:
        case Op::Int32Sar:
        case Op::Int32Shr:
            out += " #" + std::to_string(node.bits);
            break;
        case Op::Int32Compare:
        case Op::Float64Compare:
            out += " op " + std::to_string(node.aux);
            break;
        case Op::Branch:
            out += (node.aux & 0x80) != 0 ? " if not" : " if";
            out += (node.aux & 0x7F) == 0 ? " true" : (node.aux & 0x7F) == 1 ? " nullish" : (node.aux & 0x7F) == 2 ? " undefined" : " the hole";
            break;
        case Op::Generic:
        case Op::Step:
        case Op::LoadNamed:
            out += " pc " + std::to_string(node.pc);
            break;
        case Op::LoadSlot:
            out += " #" + std::to_string(node.bits);
            break;
        case Op::LoadHeldSlot:
        case Op::CheckGetter:
            out += " #" + std::to_string(node.bits & 0xFFFFFFFFu);
            break;
        case Op::LoadScoped:
            out += " #" + std::to_string(node.bits & 0xFFFFFFu) + " out " + std::to_string(node.bits >> 24);
            break;
        default:
            break;
        }
    }
    if (node.state != no_state)
        out += " [leaves to pc " + std::to_string(graph.states[node.state].pc) + "]";
    out += "\n";
}

}

std::string Graph::print() const
{
    std::string out;
    for (std::size_t b = 0; b < blocks.size(); ++b) {
        Block const& block = blocks[b];
        if (!block.reached)
            continue;
        out += "b" + std::to_string(b) + " (pc " + std::to_string(block.pc) + ")";
        if (block.loop_header)
            out += " loop";
        if (block.entry)
            out += " entry";
        else if (block.from_frame)
            out += " from the frame";
        if (block.inner)
            out += " built in";
        if (!block.predecessors.empty()) {
            out += " <-";
            for (BlockId const from : block.predecessors)
                out += " b" + std::to_string(from);
        }
        out += "\n";
        for (NodeId const id : block.nodes)
            print_node(*this, id, out);
        if (!block.successors.empty()) {
            out += "  ->";
            for (BlockId const to : block.successors)
                out += " b" + std::to_string(to);
            out += "\n";
        }
    }
    return out;
}

std::optional<Graph> build(CodeBlock const& block, FeedbackVector* feedback, Kernels const* kernels, bool loop_entries)
{
    return Builder(block, feedback, kernels, loop_entries).run();
}

bool removable(Op op)
{
    switch (op) {
    // What a value is taken for is part of what the code after it was
    // written against, and a local's hole is the baseline's to report:
    // these are made whether or not anything reads their answers.
    case Op::CheckInt32:
    case Op::CheckNumber:
    case Op::CheckNotHole:
    case Op::CheckShape:
    case Op::CheckSame:
    case Op::CheckString:
    case Op::CheckBinding:
    case Op::CheckPlainWalk:
    case Op::CheckEmpty:
    case Op::WalkIndex:
    case Op::WalkElement:
    case Op::CheckCallee:
    case Op::CheckKernel:
    case Op::CheckQuick:
    case Op::CallQuick:
    case Op::FindKey:
    case Op::CheckGetter:
    case Op::TypedLength:
    case Op::Float64Hypot:
    case Op::LoadNamed:
    case Op::LoadElement:
    case Op::StoreElement:
    case Op::StoreScoped:
    case Op::StoreFrameSlot:
    case Op::Generic:
    case Op::Leave:
    case Op::Step:
    case Op::Jump:
    case Op::Branch:
    case Op::Return:
        return false;
    default:
        return true;
    }
}

namespace {

// How a phi's value can be held, from how every way into it holds its own:
// the least of these that takes them all.
enum class Held : std::uint8_t { Int32, Float64, Tagged };

NodeId insert_before_end(Graph& graph, BlockId block, Node node)
{
    node.block = block;
    auto const id = static_cast<NodeId>(graph.nodes.size());
    graph.nodes.push_back(node);
    std::vector<NodeId>& nodes = graph.blocks[block].nodes;
    if (nodes.empty())
        nodes.push_back(id);
    else
        nodes.insert(nodes.end() - 1, id);
    return id;
}

NodeId conversion(Graph& graph, BlockId block, Op op, Rep rep, NodeId input)
{
    Node node;
    node.op = op;
    node.rep = rep;
    node.pc = graph[input].pc;
    node.inputs[0] = input;
    return insert_before_end(graph, block, node);
}

NodeId constant_as(Graph& graph, BlockId block, Node const& from, Rep rep)
{
    Value value;
    std::memcpy(static_cast<void*>(&value), &from.bits, sizeof value);
    Node node;
    node.op = Op::Constant;
    node.rep = rep;
    node.pc = from.pc;
    node.source = from.source;
    node.source32 = from.source32;
    if (rep == Rep::Int32) {
        node.bits = from.bits & 0xFFFFFFFFu;
    } else {
        double const number = value.as_number();
        std::memcpy(&node.bits, &number, sizeof number);
    }
    return insert_before_end(graph, block, node);
}

// The block each block is always come to by way of, the nearest one
// (no_block: none, for a block that can be entered from outside), and the
// blocks in an order that has each after that one.
struct Dominators {
    std::vector<BlockId> over;
    std::vector<BlockId> order;
};

Dominators dominators(Graph const& graph)
{
    std::size_t const count = graph.blocks.size();
    auto const entered = [&](BlockId b) { return b == 0 || graph.blocks[b].from_frame || graph.blocks[b].entry || graph.blocks[b].predecessors.empty(); };
    // Every block after all it leads to, but for the ways back round loops.
    std::vector<BlockId> finished;
    std::vector<bool> seen(count, false);
    std::vector<std::pair<BlockId, std::size_t>> path;
    for (BlockId root = 0; root < count; ++root) {
        if (!graph.blocks[root].reached || seen[root] || !entered(root))
            continue;
        seen[root] = true;
        path.emplace_back(root, 0);
        while (!path.empty()) {
            auto& [at, next] = path.back();
            std::vector<BlockId> const& successors = graph.blocks[at].successors;
            if (next == successors.size()) {
                finished.push_back(at);
                path.pop_back();
                continue;
            }
            BlockId const to = successors[next++];
            if (to != no_block && graph.blocks[to].reached && !seen[to]) {
                seen[to] = true;
                path.emplace_back(to, 0);
            }
        }
    }
    Dominators found;
    found.over.assign(count, no_block);
    found.order.assign(finished.rbegin(), finished.rend());
    std::vector<std::uint32_t> place(count, 0); // from 1; 0 for the outside, over every block
    for (std::size_t i = 0; i < found.order.size(); ++i)
        place[found.order[i]] = static_cast<std::uint32_t>(i + 1);
    std::vector<bool> known(count, false);
    auto const place_of = [&](BlockId b) { return b == no_block ? 0u : place[b]; };
    for (bool changed = true; changed;) {
        changed = false;
        for (BlockId const b : found.order) {
            BlockId over = no_block;
            if (!entered(b)) {
                bool first = true;
                for (BlockId const from : graph.blocks[b].predecessors) {
                    if (place[from] == 0 || !known[from])
                        continue;
                    if (first) {
                        over = from;
                        first = false;
                        continue;
                    }
                    BlockId other = from;
                    while (over != other) {
                        if (place_of(over) > place_of(other))
                            over = found.over[over];
                        else
                            other = found.over[other];
                    }
                }
            }
            if (!known[b] || found.over[b] != over) {
                known[b] = true;
                found.over[b] = over;
                changed = true;
            }
        }
    }
    return found;
}

// Whether two nodes of this kind with the same inputs are the same number
// or boolean, however far apart: what a value is, never what an object
// holds. (Not the comparisons: a jump makes its own, in one instruction
// with it. Nor anything whose value is a cell: it would be kept where the
// collector does not look.)
bool numbered(Op op)
{
    switch (op) {
    case Op::CheckInt32:
    case Op::CheckNumber:
    case Op::Int32ToFloat64:
    case Op::TagInt32:
    case Op::TagFloat64:
    case Op::Float64ToInt32:
    case Op::Float64Truncate:
    case Op::Uint32ToFloat64:
    case Op::ToBool:
    case Op::Int32Add:
    case Op::Int32Sub:
    case Op::Int32Mul:
    case Op::Int32And:
    case Op::Int32Or:
    case Op::Int32Xor:
    case Op::Int32Mod:
    case Op::Int32Shl:
    case Op::Int32Sar:
    case Op::Int32Shr:
    case Op::Int32Imul:
    case Op::Float64Add:
    case Op::Float64Sub:
    case Op::Float64Mul:
    case Op::Float64Div:
    case Op::Float64Sqrt:
    case Op::Float64Abs:
    case Op::Float64Floor:
    case Op::Float64Max:
    case Op::Float64Min:
    case Op::Float64Hypot:
        return true;
    default:
        return false;
    }
}

// A number made a second time where it has always been made before is the
// first one: `forward` says so of each such node, and `gone` that it is
// not made.
void number_values(Graph const& graph, std::vector<NodeId>& forward, std::vector<bool>& gone)
{
    Dominators const tree = dominators(graph);
    auto const resolved = [&](NodeId id) {
        while (id != no_node && forward[id] != no_node)
            id = forward[id];
        return id;
    };
    // One of each constant stands for all that are equal.
    std::map<std::tuple<Rep, std::uint64_t, void const*, bool>, NodeId> constants;
    auto const named = [&](NodeId id) {
        id = resolved(id);
        if (id == no_node || graph[id].op != Op::Constant)
            return id;
        Node const& node = graph[id];
        return constants.try_emplace({ node.rep, node.bits, node.source, node.source32 }, id).first->second;
    };
    using Key = std::tuple<Op, Rep, std::uint8_t, NodeId, NodeId, std::uint64_t>;
    std::map<Key, std::vector<NodeId>> made;
    auto const over = [&](BlockId above, BlockId below) {
        while (below != no_block && below != above)
            below = tree.over[below];
        return below == above;
    };
    for (BlockId const b : tree.order) {
        for (NodeId const id : graph.blocks[b].nodes) {
            Node const& node = graph[id];
            if (gone[id] || !numbered(node.op))
                continue;
            NodeId left = named(node.inputs[0]);
            NodeId right = named(node.inputs[1]);
            bool const either_way = node.op == Op::Int32Add || node.op == Op::Int32Mul || node.op == Op::Int32And || node.op == Op::Int32Or
                || node.op == Op::Int32Xor || node.op == Op::Int32Imul || node.op == Op::Float64Add || node.op == Op::Float64Mul;
            if (either_way && right < left)
                std::swap(left, right);
            std::vector<NodeId>& same = made[{ node.op, node.rep, node.aux, left, right, node.bits }];
            // (The code is written in the order of the blocks: a value is
            // made before it is used in that order as well.)
            auto const first = std::find_if(same.begin(), same.end(), [&](NodeId other) {
                return (graph[other].block == b || (graph[other].block < b && over(graph[other].block, b)));
            });
            if (first == same.end()) {
                same.push_back(id);
            } else {
                forward[id] = *first;
                gone[id] = true;
            }
        }
    }
}

}

void optimize(Graph& graph)
{
    std::size_t const before = graph.nodes.size();
    // ---- phis: how each can be held. Every phi starts as an int32 and is
    // widened by its inputs until nothing changes (a loop's counter is an
    // input of itself, by way of the add).
    std::vector<Held> held(before, Held::Tagged);
    std::vector<NodeId> phis;
    for (Block const& block : graph.blocks) {
        if (!block.reached)
            continue;
        for (NodeId const id : block.nodes) {
            if (graph[id].op == Op::Phi && graph[id].rep == Rep::Tagged) {
                phis.push_back(id);
                held[id] = Held::Int32;
            }
        }
    }
    // (A check for the hole says nothing of how its value is held.)
    auto const behind = [&](NodeId id) {
        while (id != no_node && graph[id].op == Op::CheckNotHole)
            id = graph[id].inputs[0];
        return id;
    };
    auto const held_of = [&](NodeId given) {
        NodeId const id = behind(given);
        if (id == no_node)
            return Held::Tagged;
        Node const& node = graph[id];
        switch (node.op) {
        case Op::TagInt32:
            return Held::Int32;
        case Op::TagFloat64:
            return Held::Float64;
        case Op::Phi:
            return held[id];
        case Op::Constant:
            if (node.rep != Rep::Tagged)
                return Held::Tagged;
            if ((node.bits & Value::NumberTag) == Value::NumberTag)
                return Held::Int32;
            return (node.bits & Value::NumberTag) != 0 ? Held::Float64 : Held::Tagged;
        default:
            return Held::Tagged;
        }
    };
    // What a loop's entry from the baseline's code reads from the frame
    // says nothing by itself of how its phi is held: the phi goes by its
    // other inputs, and the entry checks that the frame's value is one
    // such (and leaves, with nothing done, when it is not). A phi with
    // nothing but such reads behind it stays boxed.
    auto const entry_read = [&](NodeId id) {
        if (id == no_node)
            return false;
        Node const& node = graph[id];
        return node.op == Op::FrameSlot && node.block != no_block && graph.blocks[node.block].entry_state != no_state;
    };
    {
        std::vector<bool> grounded(before, false);
        std::vector<bool> read(before, false);
        for (bool changed = true; changed;) {
            changed = false;
            for (NodeId const id : phis) {
                if (grounded[id])
                    continue;
                Node const& phi = graph[id];
                for (std::uint32_t i = 0; i < phi.count; ++i) {
                    NodeId const input = behind(graph.phi_inputs[phi.first + i]);
                    if (entry_read(input)) {
                        read[id] = true;
                        continue;
                    }
                    if (input == no_node || input == id)
                        continue;
                    if (graph[input].op == Op::Phi && graph[input].rep == Rep::Tagged && input < before && !grounded[input])
                        continue;
                    grounded[id] = true;
                    changed = true;
                    break;
                }
            }
        }
        for (NodeId const id : phis) {
            if (read[id] && !grounded[id])
                held[id] = Held::Tagged;
        }
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (NodeId const id : phis) {
            Node const& phi = graph[id];
            Held all = held[id];
            for (std::uint32_t i = 0; i < phi.count; ++i) {
                if (entry_read(behind(graph.phi_inputs[phi.first + i])))
                    continue;
                all = std::max(all, held_of(graph.phi_inputs[phi.first + i]));
            }
            if (phi.count != graph.blocks[phi.block].predecessors.size())
                all = Held::Tagged; // (a way in the builder gave it nothing for)
            if (all != held[id]) {
                held[id] = all;
                changed = true;
            }
        }
    }
    // Each input as the phi holds its value, made at the end of the block
    // it comes from where it is not already at hand.
    for (NodeId const id : phis) {
        Held const kind = held[id];
        for (std::uint32_t i = 0; i < graph[id].count; ++i) {
            std::uint32_t const at = graph[id].first + i;
            BlockId const from = graph.blocks[graph[id].block].predecessors[i];
            NodeId input = graph.phi_inputs[at];
            if (NodeId const past = behind(input); past != input && (kind != Held::Tagged || (graph[past].op == Op::Phi && held[past] != Held::Tagged)))
                input = past; // (no number is the hole)
            Node const value = graph[input];
            NodeId made = input;
            if (kind != Held::Tagged && entry_read(input)) {
                made = conversion(graph, from, kind == Held::Int32 ? Op::CheckInt32 : Op::CheckNumber, kind == Held::Int32 ? Rep::Int32 : Rep::Float64, input);
                graph[made].state = graph.blocks[from].entry_state;
            } else if (kind == Held::Tagged) {
                if (value.op == Op::Phi && input < before && held[input] != Held::Tagged)
                    made = conversion(graph, from, held[input] == Held::Int32 ? Op::TagInt32 : Op::TagFloat64, Rep::Tagged, input);
            } else if (kind == Held::Int32) {
                if (value.op == Op::TagInt32)
                    made = value.inputs[0];
                else if (value.op == Op::Constant)
                    made = constant_as(graph, from, value, Rep::Int32);
            } else {
                if (value.op == Op::TagFloat64)
                    made = value.inputs[0];
                else if (value.op == Op::TagInt32)
                    made = conversion(graph, from, Op::Int32ToFloat64, Rep::Float64, value.inputs[0]);
                else if (value.op == Op::Constant)
                    made = constant_as(graph, from, value, Rep::Float64);
                else if (value.op == Op::Phi && held[input] == Held::Int32)
                    made = conversion(graph, from, Op::Int32ToFloat64, Rep::Float64, input);
            }
            graph.phi_inputs[at] = made;
        }
    }
    for (NodeId const id : phis)
        graph[id].rep = held[id] == Held::Int32 ? Rep::Int32 : held[id] == Held::Float64 ? Rep::Float64 : Rep::Tagged;

    // ---- nodes that stand for another: a check of what is now known
    // without it, a check that leaves its value as it was, a boolean boxed
    // (held as the value it is already).
    std::vector<NodeId> forward(graph.nodes.size(), no_node);
    std::vector<bool> gone(graph.nodes.size(), false);
    auto const resolved = [&](NodeId id) {
        while (id != no_node && forward[id] != no_node)
            id = forward[id];
        return id;
    };
    for (Block const& block : graph.blocks) {
        if (!block.reached)
            continue;
        for (NodeId const id : block.nodes) {
            Node& node = graph[id];
            NodeId const input = resolved(node.inputs[0]);
            Rep const of = input == no_node ? Rep::None : graph[input].rep;
            switch (node.op) {
            case Op::CheckInt32:
                if (of == Rep::Int32) {
                    forward[id] = input;
                    gone[id] = true;
                } else if (of == Rep::Float64) {
                    node.op = Op::Float64ToInt32;
                }
                break;
            case Op::CheckNumber:
                if (of == Rep::Float64) {
                    forward[id] = input;
                    gone[id] = true;
                } else if (of == Rep::Int32) {
                    node.op = Op::Int32ToFloat64;
                    node.state = no_state;
                }
                break;
            case Op::WalkIndex:
                // (A place that turned out an int32's is its own index.)
                if (of == Rep::Int32) {
                    forward[id] = input;
                    gone[id] = true;
                }
                break;
            case Op::CheckNotHole:
                forward[id] = input;
                if (of != Rep::Tagged)
                    gone[id] = true;
                else
                    node.rep = Rep::None;
                break;
            case Op::TagBool:
                forward[id] = input;
                gone[id] = true;
                break;
            case Op::Float64Truncate:
                // (An int32 made a double to be cut again is that int32.)
                if (input != no_node && graph[input].op == Op::Int32ToFloat64) {
                    forward[id] = resolved(graph[input].inputs[0]);
                    gone[id] = true;
                }
                break;
            default:
                break;
            }
        }
    }
    // ---- the same number made twice
    number_values(graph, forward, gone);
    for (Node& node : graph.nodes) {
        for (NodeId& input : node.inputs)
            input = resolved(input);
        // A jump that has a test of its own for whatever it is given
        // never leaves: it keeps no frame.
        if (node.op == Op::Branch && node.inputs[0] != no_node
            && (graph[node.inputs[0]].rep != Rep::Tagged || static_cast<Test>(node.aux & 0x7F) != Test::Truthy))
            node.state = no_state;
    }
    for (NodeId& id : graph.phi_inputs)
        id = resolved(id);
    for (NodeId& id : graph.state_values)
        id = resolved(id);

    // ---- what nothing uses: everything reached from the nodes that are
    // made for what they do stays, the rest goes.
    std::vector<bool> used(graph.nodes.size(), false);
    std::vector<NodeId> work;
    auto const use = [&](NodeId id) {
        if (id != no_node && !used[id]) {
            used[id] = true;
            work.push_back(id);
        }
    };
    for (Block const& block : graph.blocks) {
        if (!block.reached)
            continue;
        for (NodeId const id : block.nodes) {
            // (A loop's entry checks what it reads for the phis alone: a
            // check for a phi nothing uses goes with it.)
            if (block.entry && (graph[id].op == Op::CheckInt32 || graph[id].op == Op::CheckNumber))
                continue;
            if (!gone[id] && !removable(graph[id].op))
                use(id);
        }
    }
    while (!work.empty()) {
        Node const& node = graph[work.back()];
        work.pop_back();
        for (NodeId const input : node.inputs)
            use(input);
        if (node.op == Op::Phi) {
            for (std::uint32_t i = 0; i < node.count; ++i)
                use(graph.phi_inputs[node.first + i]);
        }
        for (std::uint32_t at = node.state; at != no_state; at = graph.states[at].parent) {
            FrameState const& state = graph.states[at];
            for (std::uint32_t i = 0; i < state.locals + state.operands; ++i)
                use(graph.state_values[state.first + i]);
        }
    }
    for (Block& block : graph.blocks) {
        if (!block.reached)
            continue;
        std::erase_if(block.nodes, [&](NodeId id) { return gone[id] || !used[id]; });
    }
}

}
