#include "js/jit/Graph.h"

#include "js/Ast.h"
#include "js/Feedback.h"
#include "js/Object.h"
#include "js/Shape.h"
#include "js/Value.h"

#include <algorithm>
#include <cstring>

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
    Builder(CodeBlock const& code, FeedbackVector* feedback, Kernels const* kernels)
        : m_code(code)
        , m_feedback(feedback)
        , m_kernels(kernels)
        , m_count(static_cast<std::uint32_t>(code.code.size()))
    {
    }

    std::optional<Graph> run()
    {
        if (m_code.is_generator || m_code.is_async || m_count == 0 || m_count > 4000 || m_code.register_count > 255 || !analyze())
            return std::nullopt;
        m_graph.locals = m_code.register_count;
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
        return std::move(m_graph);
    }

private:
    // ---- what is known of the bytecode before the graph is made
    bool analyze();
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
        node.inlined = m_inline != nullptr;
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
    std::uint32_t state()
    {
        if (m_inline != nullptr)
            return m_inline->state;
        if (m_state != no_state && m_state_pc == m_pc && m_state_version == m_version)
            return m_state;
        FrameState made;
        made.pc = m_pc;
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
    std::uint32_t slot_of_operand(std::size_t index) const { return m_code.register_count + static_cast<std::uint32_t>(index); }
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
    bool left_at(std::uint32_t pc) const { return m_at->exit_flags && m_at->exit_flags[pc] != 0; }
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
        forget();
        add(Op::Generic, Rep::None, pc, no_node, no_node, m_env.stack.size());
        m_env.stack.assign(static_cast<std::size_t>(depth_after < 0 ? 0 : depth_after), Entry {});
        if (writes_registers(m_code.code[pc].op)) {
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
    bool named(std::uint32_t pc, Instruction const& ins);
    bool number_call(std::uint32_t pc, Instruction const& ins);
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
        enum Kind : std::uint8_t { Shape, Slot, Held, Scoped, Global, Kernel, Named, Callee } kind = Shape;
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
    // (`before`: the frame with the jump's operand still on it.)
    void branch(std::uint32_t pc, Instruction const& ins, NodeId condition, Test test, bool on_false, std::uint32_t before);

    CodeBlock const& m_code;
    FeedbackVector* m_feedback;
    // The code whose instruction is being built, and its sites: the
    // function's own, or those of a callee built into it.
    CodeBlock const* m_at = &m_code;
    FeedbackVector* m_sites = m_feedback;
    // A call being built into this graph in the call's place: the nodes
    // for the callee's instructions go where the call's would. What the
    // callee is given, and the frame as it stands before the call, which
    // is where any check inside it leaves to (the call is then made
    // whole by the baseline, so nothing inside may have done anything
    // but read).
    struct Inline {
        NodeId function = no_node;
        NodeId receiver = no_node;
        std::vector<NodeId> arguments;
        std::uint32_t state = no_state;
        bool failed = false;
        NodeId result = no_node;
    };
    Inline* m_inline = nullptr;
    bool inline_call(std::uint32_t pc, Instruction const& ins);
    Kernels const* m_kernels;
    std::uint32_t m_count;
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

bool Builder::analyze()
{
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
    for (Handler const& handler : m_code.handlers)
        lead(handler.target, static_cast<int>(handler.stack_depth) + 1, true);
    starts[0] = true;
    if (m_depth[0] == -1)
        m_depth[0] = 0;
    for (std::uint32_t pc = 0; pc < m_count && consistent; ++pc) {
        Instruction const& ins = m_code.code[pc];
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
            // (Left to the baseline, which writes registers: both ways on
            // find everything in the frame.)
            if (depth >= 0)
                lead(ins.a, depth, true);
            if (pc + 1 < m_count)
                m_hard[pc + 1] = true;
            break;
        case Opcode::Switch:
            if (ins.b >= m_code.jump_tables.size())
                return false;
            for (std::uint32_t const target : m_code.jump_tables[ins.b]) {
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
                m_loops.push_back(Loop { pc, std::vector<bool>(m_code.register_count, false), false });
            }
            Loop& loop = m_loops[static_cast<std::size_t>(m_loop_at[ins.a])];
            loop.end = std::max(loop.end, pc);
        }
    }
    if (!consistent)
        return false;
    // The function's first instruction as a jump's target would need the
    // entry as an edge of its own: taken from the frame instead.
    for (std::uint32_t pc = 0; pc < m_count; ++pc) {
        if (m_loop_at[pc] < 0)
            continue;
        if (pc == 0)
            m_hard[0] = true;
        Loop& loop = m_loops[static_cast<std::size_t>(m_loop_at[pc])];
        for (std::uint32_t at = pc; at <= loop.end; ++at) {
            Instruction const& ins = m_code.code[at];
            switch (ins.op) {
            case Opcode::StoreReg:
            case Opcode::StoreRegKeep:
            case Opcode::SetLocal:
                if (ins.a < loop.assigned.size())
                    loop.assigned[ins.a] = true;
                break;
            default:
                if (!is_modeled(ins.op) && writes_registers(ins.op))
                    loop.clobbered = true;
                break;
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
    } else if (target <= from.pc && block.reached) {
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
    Environment env;
    env.locals.assign(m_code.register_count, Entry {});
    env.stack.assign(static_cast<std::size_t>(depth), Entry {});
    // The edges made so far all come from before it (a loop's jumps back
    // are made later).
    std::vector<BlockId> const before = block.predecessors;
    if (pc == 0 && !block.from_frame) {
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
        bool const wants_phi = loop != nullptr && (!local || loop->assigned[slot]);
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
        Entry& merged = entry_of(m_env);
        if (!wants_phi && same) {
            merged = Entry { first, first == no_node || all_synced };
            continue;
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
        merged = Entry { id, false };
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

bool Builder::inline_call(std::uint32_t pc, Instruction const& ins)
{
    // A call of the one small plain function its site has called, built
    // here in the call's place. The body is one run of instructions that
    // only read and compute, ending in its one Return: any check inside it
    // that fails leaves to the baseline's code AT THE CALL, which makes
    // the call whole, so nothing built for the body may do anything a
    // second run of it would repeat.
    if (m_inline != nullptr || m_sites == nullptr || ins.site == no_site || left_at(pc))
        return false;
    std::uint32_t const argc = ins.a;
    if (argc > 8 || m_env.stack.size() < static_cast<std::size_t>(argc) + 2)
        return false;
    CallSite const& site = m_sites->call(ins.site);
    if (site.many || site.target == nullptr || site.target->class_id() != Object::Class::Function
        || !static_cast<Function const*>(site.target)->is_script())
        return false;
    auto const& function = *static_cast<ScriptFunction const*>(site.target);
    CodeBlock const* const callee = function.compiled();
    FunctionNode const& made_from = function.node();
    if (callee == nullptr || callee == &m_code || !callee->jit || !(made_from.is_strict || made_from.is_arrow) || callee->is_generator
        || callee->is_async || !callee->handlers.empty() || callee->code.size() < 2 || callee->code.size() > 96 || callee->register_count > 24
        || callee->max_stack > 24)
        return false;
    auto const size = static_cast<std::uint32_t>(callee->code.size());
    for (std::uint32_t i = 0; i < size; ++i) {
        switch (callee->code[i].op) {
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
        case Opcode::GetScoped:
        case Opcode::ToNumeric:
        case Opcode::Inc:
        case Opcode::Dec:
        case Opcode::Binary:
        case Opcode::Call:
        case Opcode::GetName:
        case Opcode::GetMemberNamed:
        case Opcode::Nop:
            break;
        case Opcode::Unary:
            if (static_cast<UnaryOp>(callee->code[i].a) != UnaryOp::Not)
                return false;
            break;
        case Opcode::LoadThis:
            if (made_from.is_arrow || !made_from.is_strict)
                return false;
            break;
        case Opcode::Return:
            if (i + 1 != size)
                return false;
            break;
        default:
            return false;
        }
    }
    if (callee->code.back().op != Opcode::Return)
        return false;
    NodeId const target = top_node(argc + 1);
    if (m_graph[target].rep != Rep::Tagged || is_constant(target))
        return false;
    // From here nodes are added; given up, they are all taken back.
    std::size_t const nodes_before = m_graph.nodes.size();
    std::size_t const placed_before = m_graph.blocks[m_block].nodes.size();
    std::size_t const states_before = m_graph.states.size();
    std::size_t const values_before = m_graph.state_values.size();
    Environment const env_before = m_env;
    std::vector<Read> const reads_before = m_reads;
    std::uint32_t const state_before = m_state;
    std::uint32_t const state_pc_before = m_state_pc;
    std::uint64_t const state_version_before = m_state_version;
    Inline in;
    in.function = target;
    in.receiver = top_node(argc);
    for (std::uint32_t i = 0; i < argc; ++i)
        in.arguments.push_back(top_node(argc - 1 - i));
    in.state = state();
    // The callee still a function of that body, of this realm.
    if (known(Read::Callee, target, callee, 0) == no_node) {
        NodeId const check = checked(Op::CheckCallee, Rep::None, target);
        m_graph[check].source = callee;
        note(Read::Callee, target, callee, 0, check);
    }
    if (!callee->exit_flags)
        callee->exit_flags = std::make_unique<std::uint8_t[]>(callee->code.size());
    std::uint32_t const pc_before = m_pc;
    m_inline = &in;
    m_at = callee;
    m_sites = callee->feedback.get();
    // Its registers start undefined, as a pushed frame's do.
    m_pc = 0;
    NodeId const undefined = constant(Value::ValueUndefined);
    m_env.locals.assign(callee->register_count, Entry { undefined, false });
    m_env.stack.clear();
    for (std::uint32_t at = 0; at < size && !in.failed && in.result == no_node; ++at) {
        if (!instruction(at))
            in.failed = true;
    }
    m_inline = nullptr;
    m_at = &m_code;
    m_sites = m_feedback;
    m_pc = pc_before;
    m_env = env_before;
    if (in.failed || in.result == no_node) {
        m_graph.nodes.resize(nodes_before);
        m_graph.blocks[m_block].nodes.resize(placed_before);
        m_graph.states.resize(states_before);
        m_graph.state_values.resize(values_before);
        m_reads = reads_before;
        m_state = state_before;
        m_state_pc = state_pc_before;
        m_state_version = state_version_before;
        touch();
        return false;
    }
    pop(argc + 2);
    push(in.result);
    return true;
}

bool Builder::element(std::uint32_t pc, Instruction const& ins)
{
    // base[key], read or written, where the site has seen an array's dense
    // elements alone or one type of typed array's alone.
    bool const store = ins.op != Opcode::GetMember;
    std::size_t const operands = store ? 3 : 2;
    if (m_inline != nullptr || m_sites == nullptr || ins.site == no_site || left_at(pc) || m_env.stack.size() < operands)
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
        forget(); // (a hole's read may go up the prototypes and run script)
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
    forget();
    pop(3);
    if (ins.op == Opcode::PutMemberKeep)
        push(kept);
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
            can = !integers;
            break;
        case Rep::Tagged:
            if (given.op == Op::Constant)
                can = integers ? int32_bits(given.bits) : number_bits(given.bits);
            else if (given.op == Op::TagFloat64)
                can = !integers;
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
        NodeId const l = int32_of(left);
        NodeId const r = l == no_node ? no_node : right == left ? l : int32_of(right);
        if (l == no_node || r == no_node)
            return false;
        rename(left, l);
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
        result = add(made, Rep::Float64, pc, x, y, 0, static_cast<std::uint8_t>(argc));
        if (made == Op::CallNumber)
            m_graph[result].source = kernel;
    }
    pop(argc + 2);
    push(result);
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
        if (m_inline != nullptr)
            return false; // (its step would want the callee's frame)
        NodeId const value = checked(Op::LoadNamed, Rep::Tagged, object);
        forget();
        pop();
        push(value);
        return true;
    };
    if (left_at(pc))
        return site.state != PropertySite::Empty && many();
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

bool Builder::binary(std::uint32_t pc, Instruction const& ins)
{
    auto const op = static_cast<BinaryOp>(ins.a);
    enum class Kind { Arithmetic, Divide, Bits, Shift, Compare };
    Kind kind = Kind::Arithmetic;
    switch (op) {
    case BinaryOp::Add:
    case BinaryOp::Subtract:
    case BinaryOp::Multiply:
        break;
    case BinaryOp::Divide:
        kind = Kind::Divide;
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
    if (left_at(pc)) {
        // Optimized code left here before: with int32s alone seen since,
        // the answer was no int32.
        if (integers)
            return false;
        seen |= OperandDouble;
    }
    auto const is_double = [&](NodeId id, Rep rep) {
        return rep == Rep::Float64 || m_graph[id].op == Op::TagFloat64 || (is_constant(id) && number_bits(m_graph[id].bits) && !int32_bits(m_graph[id].bits));
    };
    bool const doubles = kind == Kind::Divide || (!integers && ((seen & OperandDouble) != 0 || is_double(left, left_rep) || is_double(right, right_rep)));
    if (kind == Kind::Shift && !(is_constant(right) && int32_bits(m_graph[right].bits)))
        return false;
    NodeId l = no_node;
    NodeId r = no_node;
    if (doubles) {
        l = float64_of(left);
        r = l == no_node ? no_node : right == left ? l : float64_of(right);
    } else {
        l = int32_of(left);
        r = l == no_node ? no_node : kind == Kind::Shift ? right : right == left ? l : int32_of(right);
    }
    if (l == no_node || r == no_node)
        return false;
    // A value found to be a number is that number wherever else it is kept.
    rename(left, l);
    if (kind != Kind::Shift)
        rename(right, r);
    NodeId result = no_node;
    if (kind == Kind::Compare) {
        result = add(doubles ? Op::Float64Compare : Op::Int32Compare, Rep::Bool, pc, l, r, 0, ins.a);
    } else if (doubles) {
        Op const made = op == BinaryOp::Add ? Op::Float64Add : op == BinaryOp::Subtract ? Op::Float64Sub : op == BinaryOp::Multiply ? Op::Float64Mul : Op::Float64Div;
        result = add(made, Rep::Float64, pc, l, r);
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
        if (ins.a >= m_at->constants.size() || !m_at->constants[ins.a].is_number())
            return leave_to_baseline(); // (a cell's address in the code wants keeping alive: a later slice)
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
        NodeId const value = tagged(top_node());
        if (m_inline != nullptr) {
            m_inline->result = value;
            return true;
        }
        add(Op::Return, Rep::None, pc, value, no_node, m_env.stack.size());
        m_ended = true;
        return true;
    }
    case Opcode::Step:
        // (Its last turn, and the interrupt that brings, are the engine's:
        // made with the frame written and every register kept.)
        forget();
        checked(Op::Step, Rep::None, no_node);
        return true;
    case Opcode::LoadThis:
        // The frame's own (one kept in the function's environment, and a
        // derived constructor's before super(), leave).
        if (left_at(pc))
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
            value = checked(Op::LoadScoped, Rep::Tagged, of, no_node, key);
            note(Read::Scoped, of, nullptr, key, value);
        }
        push(value);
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
        if (number_call(pc, ins) || inline_call(pc, ins))
            return true;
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
    case Opcode::ForOfNext:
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
        if (block.from_frame)
            out += " from the frame";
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

std::optional<Graph> build(CodeBlock const& block, FeedbackVector* feedback, Kernels const* kernels)
{
    return Builder(block, feedback, kernels).run();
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
    case Op::CheckCallee:
    case Op::CheckKernel:
    case Op::LoadNamed:
    case Op::LoadElement:
    case Op::StoreElement:
    case Op::StoreFrameSlot:
    case Op::Generic:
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
    for (bool changed = true; changed;) {
        changed = false;
        for (NodeId const id : phis) {
            Node const& phi = graph[id];
            Held all = held[id];
            for (std::uint32_t i = 0; i < phi.count; ++i)
                all = std::max(all, held_of(graph.phi_inputs[phi.first + i]));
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
            if (kind == Held::Tagged) {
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
            default:
                break;
            }
        }
    }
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
        if (node.state != no_state) {
            FrameState const& state = graph.states[node.state];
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
