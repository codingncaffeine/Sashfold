// Function bodies and constant expressions validated (§3.3, with the
// algorithm of the specification's appendix A.3: an operand stack of
// types, a control stack of frames, unreachable code typed by a bottom
// value) and compiled in the same pass to the machine's code (Code.h).

#include "wasm/Validator.h"

#include "wasm/Jit.h"
#include "wasm/Opcodes.h"

#include <algorithm>
#include <cstring>

namespace sashfold::wasm {

namespace {

TypeDef const& type_of(std::uint32_t canonical) { return TypeRegistry::the().get(canonical); }

// What the memory instructions read and write: the natural alignment's log2.
struct MemShape {
    std::uint8_t align;
    ValKind value;
};

ValType unpacked(ValType t)
{
    if (t.is_packed())
        return ValType::i32();
    return t;
}

class Compiler {
public:
    Compiler(Module const& module, Features const& features, Reader& reader, Code& code, CompileError& error, bool constant)
        : m_module(module)
        , m_features(features)
        , m_r(reader)
        , m_code(code)
        , m_error(error)
        , m_constant(constant)
    {
    }

    bool function(std::uint32_t function_index);
    bool constant_expression(ValType expected, std::uint32_t globals_visible, ConstExpr& out);

private:
    struct Ctl {
        enum class Kind : std::uint8_t { Block, Loop, If, Else, TryTable, Function, LegacyTry, LegacyCatch };
        Kind kind = Kind::Block;
        std::vector<ValType> params;
        std::vector<ValType> results;
        std::uint32_t height = 0;      // operand values below the frame
        std::uint32_t slot_height = 0; // their slots
        bool unreachable = false;
        bool dead = false;             // inside unreachable code: nothing is emitted
        std::uint32_t loop_pc = 0;
        std::vector<std::uint32_t> patches; // words to set to the end's pc
        std::uint32_t else_patch = 0;
        std::size_t init_mark = 0;          // the locals-initialized log's length at entry
        std::uint32_t try_start = 0;
        std::vector<Handler::Catch> catches;
        std::vector<std::uint32_t> catch_patches; // index in catches whose target is a forward label's end
        std::vector<std::size_t> catch_ctl;       // the control frame each catch's label is
        // Catches of try_tables inside that go to this frame's end: (handler, catch).
        std::vector<std::pair<std::uint32_t, std::uint32_t>> handler_patches;
        // A legacy try: its handler once its first catch is seen, whether a
        // catch_all came, and the height below the caught exception's slot.
        std::int64_t legacy_handler = -1;
        bool caught_all = false;
        std::uint32_t base_height = 0;
    };

    // Failures.
    bool invalid(std::string message)
    {
        if (m_error.message.empty()) {
            m_error.kind = CompileError::Kind::Invalid;
            m_error.message = std::move(message);
            m_error.offset = m_r.offset();
        }
        m_r.fail("stopped");
        return false;
    }
    bool malformed(std::string message)
    {
        if (m_error.message.empty()) {
            m_error.kind = CompileError::Kind::Malformed;
            m_error.message = std::move(message);
            m_error.offset = m_r.offset();
        }
        m_r.fail("stopped");
        return false;
    }
    bool check()
    {
        if (!m_r.ok() && m_error.message.empty()) {
            m_error.kind = CompileError::Kind::Malformed;
            m_error.message = m_r.error();
            m_error.offset = m_r.error_offset();
        }
        return m_r.ok() && m_error.message.empty();
    }
    bool mismatch(ValType expected, ValType got)
    {
        return invalid("type mismatch: expected " + to_string(expected) + ", got " + to_string(got));
    }

    // Emission.
    bool live() const { return !m_ctl.back().dead && !m_ctl.back().unreachable; }
    std::uint32_t pc() const { return static_cast<std::uint32_t>(m_code.words.size()); }
    void emit(Op op)
    {
        if (live()) {
            m_code.words.push_back(static_cast<std::uint32_t>(op));
            m_code.starts.push_back(true);
            if (m_record_heights) {
                // The first op an instruction lowers to runs at the height
                // the instruction began at; a second one's is not known here.
                m_code.heights.push_back(m_instruction_emits++ == 0 ? m_instruction_height : Code::unknown_height);
            }
        }
    }
    void word(std::uint32_t w)
    {
        if (live()) {
            m_code.words.push_back(w);
            m_code.starts.push_back(false);
            if (m_record_heights)
                m_code.heights.push_back(Code::unknown_height);
        }
    }
    void word64(std::uint64_t w)
    {
        word(static_cast<std::uint32_t>(w));
        word(static_cast<std::uint32_t>(w >> 32));
    }
    std::uint32_t frame_slot(std::uint32_t operand_slot) const { return m_local_slots + operand_slot; }
    // Records which slots hold references at the instruction about to be
    // emitted (at pc()), counting the operand stack as it stands.
    void stack_map();

    // The operand stack.
    void push(ValType t)
    {
        m_stack.push_back(t);
        m_slots += t.kind == ValKind::Bot ? 1 : t.slots();
        m_max_slots = std::max(m_max_slots, m_slots);
    }
    bool pop_any(ValType& out);
    bool pop(ValType expected, ValType& out);
    bool pop(ValType expected)
    {
        ValType ignored;
        return pop(expected, ignored);
    }
    bool pop_ref(ValType& out); // any reference, or bottom
    bool pop_values(std::vector<ValType> const& types);
    void push_values(std::vector<ValType> const& types)
    {
        for (ValType const& t : types)
            push(t);
    }
    std::uint32_t slots_of(std::vector<ValType> const& types) const
    {
        std::uint32_t n = 0;
        for (ValType const& t : types)
            n += t.slots();
        return n;
    }
    void set_unreachable()
    {
        Ctl& c = m_ctl.back();
        while (m_stack.size() > c.height) {
            ValType const t = m_stack.back();
            m_slots -= t.kind == ValKind::Bot ? 1 : t.slots();
            m_stack.pop_back();
        }
        m_slots = c.slot_height;
        c.unreachable = true;
    }

    // Control.
    bool block_type(std::vector<ValType>& params, std::vector<ValType>& results);
    void push_ctl(Ctl::Kind kind, std::vector<ValType> params, std::vector<ValType> results);
    bool label(std::uint32_t depth, Ctl*& out);
    std::vector<ValType> const& label_types(Ctl const& c) const { return c.kind == Ctl::Kind::Loop ? c.params : c.results; }
    // A branch to `c` taken now with its label's values on top: the jump
    // and, when they are not already where the label wants them, the move.
    void emit_branch(Op plain, Op moving, Ctl& c);
    void branch_target(Ctl& c);
    bool end_ctl();

    // Pieces.
    bool read_index(std::uint32_t& out, std::size_t limit, char const* what)
    {
        out = m_r.u32();
        if (!check())
            return false;
        if (out >= limit)
            return invalid(std::string("unknown ") + what + " " + std::to_string(out));
        return true;
    }
    bool read_type_index(std::uint32_t& canonical, CompositeKind const* kind)
    {
        std::uint32_t index = 0;
        if (!read_index(index, m_module.types.size(), "type"))
            return false;
        canonical = m_module.types[index];
        if (kind != nullptr && type_of(canonical).kind != *kind)
            return invalid("type mismatch: wrong kind of type");
        return true;
    }
    bool heap_type(HeapType& out);
    bool ref_type(std::uint8_t first, ValType& out);
    bool val_type(ValType& out);
    bool memarg(std::uint8_t natural, std::uint32_t& memory, std::uint64_t& offset, bool atomic = false);
    ValType addr_type(std::uint32_t memory) const { return m_module.memories[memory].limits.is64 ? ValType::i64() : ValType::i32(); }
    ValType table_addr(std::uint32_t table) const { return m_module.tables[table].type.limits.is64 ? ValType::i64() : ValType::i32(); }
    bool need_data_count()
    {
        if (!m_module.data_count)
            return malformed("data count section required");
        return true;
    }
    bool local_index(std::uint32_t& index)
    {
        index = m_r.u32();
        if (!check())
            return false;
        if (index >= m_locals.size())
            return invalid("unknown local " + std::to_string(index));
        return true;
    }
    void set_local_initialized(std::uint32_t index)
    {
        if (!m_local_init[index]) {
            m_local_init[index] = true;
            m_init_log.push_back(index);
        }
    }

    bool instruction(std::uint8_t opcode);
    bool legacy_catch(bool all);
    bool legacy_delegate();
    bool end_legacy_catch();
    // A legacy try's body or catch ends: its results go to the try's end.
    bool leave_legacy_part(Ctl& c);
    bool prefixed_fb(std::uint32_t code);
    bool prefixed_fc(std::uint32_t code);
    bool prefixed_fd(std::uint32_t code);
    bool prefixed_fe(std::uint32_t code);
    bool simple(Op op, std::initializer_list<ValType> in, std::initializer_list<ValType> out);
    bool call(std::uint32_t type_id, bool tail);
    bool return_types_match(std::uint32_t type_id);

    Module const& m_module;
    Features const& m_features;
    Reader& m_r;
    Code& m_code;
    CompileError& m_error;
    bool m_constant = false;
    std::uint32_t m_globals_visible = 0;

    std::vector<ValType> m_locals;
    std::vector<std::uint32_t> m_local_slot;
    std::vector<bool> m_local_init;
    std::vector<std::uint32_t> m_init_log;
    std::uint32_t m_local_slots = 0;

    std::vector<ValType> m_stack;
    std::uint32_t m_slots = 0;
    // A function body's every instruction's slot height as it begins (Code::heights).
    bool m_record_heights = false;
    std::uint32_t m_instruction_height = 0;
    std::uint32_t m_instruction_emits = 0;
    std::uint32_t m_max_slots = 0;
    std::vector<Ctl> m_ctl;
    std::vector<ValType> m_results; // the function's
    // For constant expressions: whether it is one of the simple forms.
    std::uint32_t m_instruction_count = 0;
};

bool Compiler::pop_any(ValType& out)
{
    Ctl& c = m_ctl.back();
    if (m_stack.size() == c.height) {
        if (c.unreachable) {
            out = ValType::bot();
            return true;
        }
        return invalid("type mismatch: operand stack underflow");
    }
    out = m_stack.back();
    m_slots -= out.kind == ValKind::Bot ? 1 : out.slots();
    m_stack.pop_back();
    return true;
}

bool Compiler::pop(ValType expected, ValType& out)
{
    if (!pop_any(out))
        return false;
    if (out.kind == ValKind::Bot) {
        out = expected;
        return true;
    }
    if (!val_subtype(out, expected))
        return mismatch(expected, out);
    return true;
}

bool Compiler::pop_ref(ValType& out)
{
    if (!pop_any(out))
        return false;
    if (out.kind == ValKind::Bot) {
        out = ValType::ref(AbsHeap::Bot, false);
        return true;
    }
    if (!out.is_ref())
        return invalid("type mismatch: expected a reference, got " + to_string(out));
    return true;
}

bool Compiler::pop_values(std::vector<ValType> const& types)
{
    for (std::size_t i = types.size(); i-- > 0;) {
        if (!pop(types[i]))
            return false;
    }
    return true;
}

void Compiler::stack_map()
{
    if (!live() || m_constant)
        return;
    StackMap map;
    map.pc = pc();
    map.count = m_local_slots + m_slots;
    map.bits = static_cast<std::uint32_t>(m_code.map_bits.size());
    m_code.map_bits.resize(m_code.map_bits.size() + (map.count + 63) / 64, 0);
    bool any = false;
    auto set = [&](std::uint32_t slot) {
        m_code.map_bits[map.bits + slot / 64] |= std::uint64_t { 1 } << (slot % 64);
        any = true;
    };
    for (std::size_t i = 0; i < m_locals.size(); ++i) {
        if (m_locals[i].is_ref())
            set(m_local_slot[i]);
    }
    std::uint32_t slot = m_local_slots;
    for (ValType const& t : m_stack) {
        if (t.is_ref())
            set(slot);
        slot += t.kind == ValKind::Bot ? 1 : t.slots();
    }
    if (!any) {
        m_code.map_bits.resize(map.bits);
        map.count = 0;
    }
    if (!m_code.maps.empty() && m_code.maps.back().pc == map.pc)
        m_code.maps.back() = map;
    else
        m_code.maps.push_back(map);
}

bool Compiler::heap_type(HeapType& out)
{
    std::int64_t const v = m_r.s33();
    if (!check())
        return false;
    if (v < 0) {
        static AbsHeap const table[] = { AbsHeap::NoExn, AbsHeap::NoFunc, AbsHeap::NoExtern, AbsHeap::None, AbsHeap::Func, AbsHeap::Extern,
            AbsHeap::Any, AbsHeap::Eq, AbsHeap::I31, AbsHeap::Struct, AbsHeap::Array, AbsHeap::Exn };
        std::int64_t const i = -v - 0x0C; // -0x0C (0x74) .. -0x17 (0x69)
        if (i < 0 || i > 11)
            return malformed("malformed heap type");
        out = HeapType::of(table[i]);
        return true;
    }
    if (static_cast<std::uint64_t>(v) >= m_module.types.size())
        return invalid("unknown type " + std::to_string(v));
    out = HeapType::defined(m_module.types[static_cast<std::size_t>(v)]);
    return true;
}

bool Compiler::ref_type(std::uint8_t first, ValType& out)
{
    if (first == 0x63 || first == 0x64) {
        HeapType h;
        if (!heap_type(h))
            return false;
        out = ValType::ref(h, first == 0x63);
        return true;
    }
    if (first >= 0x69 && first <= 0x74) {
        static AbsHeap const table[] = { AbsHeap::Exn, AbsHeap::Array, AbsHeap::Struct, AbsHeap::I31, AbsHeap::Eq, AbsHeap::Any, AbsHeap::Extern,
            AbsHeap::Func, AbsHeap::None, AbsHeap::NoExtern, AbsHeap::NoFunc, AbsHeap::NoExn };
        out = ValType::ref(table[first - 0x69], true);
        return true;
    }
    return malformed("malformed value type");
}

bool Compiler::val_type(ValType& out)
{
    std::uint8_t const b = m_r.byte();
    if (!check())
        return false;
    switch (b) {
    case 0x7F:
        out = ValType::i32();
        return true;
    case 0x7E:
        out = ValType::i64();
        return true;
    case 0x7D:
        out = ValType::f32();
        return true;
    case 0x7C:
        out = ValType::f64();
        return true;
    case 0x7B:
        out = ValType::v128();
        return true;
    default:
        return ref_type(b, out);
    }
}

bool Compiler::block_type(std::vector<ValType>& params, std::vector<ValType>& results)
{
    std::uint8_t const b = m_r.peek();
    if (b == 0x40) {
        m_r.byte();
        return check();
    }
    if (b == 0x7F || b == 0x7E || b == 0x7D || b == 0x7C || b == 0x7B || b == 0x63 || b == 0x64 || (b >= 0x69 && b <= 0x74)) {
        ValType t;
        if (!val_type(t))
            return false;
        results.push_back(t);
        return true;
    }
    std::int64_t const index = m_r.s33();
    if (!check())
        return false;
    if (index < 0)
        return malformed("malformed block type");
    if (static_cast<std::uint64_t>(index) >= m_module.types.size())
        return invalid("unknown type " + std::to_string(index));
    TypeDef const& t = type_of(m_module.types[static_cast<std::size_t>(index)]);
    if (t.kind != CompositeKind::Func)
        return invalid("type mismatch: block type is not a function type");
    params = t.params;
    results = t.results;
    return true;
}

void Compiler::push_ctl(Ctl::Kind kind, std::vector<ValType> params, std::vector<ValType> results)
{
    Ctl c;
    c.kind = kind;
    c.dead = m_ctl.empty() ? false : (m_ctl.back().dead || m_ctl.back().unreachable);
    c.height = static_cast<std::uint32_t>(m_stack.size());
    c.slot_height = m_slots;
    c.params = std::move(params);
    c.results = std::move(results);
    c.init_mark = m_init_log.size();
    c.loop_pc = pc();
    m_ctl.push_back(std::move(c));
    push_values(m_ctl.back().params);
}

bool Compiler::label(std::uint32_t depth, Ctl*& out)
{
    if (depth >= m_ctl.size())
        return invalid("unknown label " + std::to_string(depth));
    out = &m_ctl[m_ctl.size() - 1 - depth];
    return true;
}

void Compiler::branch_target(Ctl& c)
{
    if (c.kind == Ctl::Kind::Loop) {
        word(c.loop_pc);
    } else {
        if (live())
            c.patches.push_back(pc());
        word(0);
    }
}

void Compiler::emit_branch(Op plain, Op moving, Ctl& c)
{
    if (!live())
        return;
    std::uint32_t const keep = slots_of(label_types(c));
    std::uint32_t const dst = frame_slot(c.slot_height);
    std::uint32_t const src = frame_slot(m_slots) - keep;
    if (src == dst) {
        emit(plain);
        branch_target(c);
    } else {
        emit(moving);
        branch_target(c);
        word(dst);
        word(keep);
    }
}

bool Compiler::end_ctl()
{
    Ctl& c = m_ctl.back();
    if (c.kind == Ctl::Kind::If && c.params.size() != c.results.size())
        return invalid("type mismatch: if without else must leave its parameters as its results");
    if (c.kind == Ctl::Kind::If) {
        for (std::size_t i = 0; i < c.params.size(); ++i) {
            if (!val_subtype(c.params[i], c.results[i]))
                return invalid("type mismatch: if without else must leave its parameters as its results");
        }
    }
    if (!pop_values(c.results))
        return false;
    if (m_stack.size() != c.height)
        return invalid("type mismatch: values remain on the stack at the end of a block");
    // The ends of whatever jumps here.
    std::uint32_t const end_pc = pc();
    bool const was_dead = c.dead;
    if (!was_dead) {
        for (std::uint32_t at : c.patches)
            m_code.words[at] = end_pc;
        if (c.kind == Ctl::Kind::If)
            m_code.words[c.else_patch] = end_pc;
        for (auto const& [handler, clause] : c.handler_patches)
            m_code.handlers[handler].catches[clause].target = end_pc;
        if (c.kind == Ctl::Kind::TryTable) {
            Handler h;
            h.start = c.try_start;
            h.end = end_pc;
            h.catches = c.catches;
            h.depth = static_cast<std::uint32_t>(m_ctl.size() - 1);
            auto const index = static_cast<std::uint32_t>(m_code.handlers.size());
            for (std::size_t i = 0; i < c.catch_patches.size(); ++i)
                m_ctl[c.catch_ctl[i]].handler_patches.emplace_back(index, c.catch_patches[i]);
            m_code.handlers.push_back(std::move(h));
        }
    }
    // Locals a non-defaultable type initialized inside are not initialized after it.
    while (m_init_log.size() > c.init_mark) {
        m_local_init[m_init_log.back()] = false;
        m_init_log.pop_back();
    }
    std::vector<ValType> results = std::move(c.results);
    Ctl::Kind const kind = c.kind;
    m_ctl.pop_back();
    if (kind == Ctl::Kind::Function) {
        // The function's end: return its values.
        m_ctl.push_back({});
        m_ctl.back().dead = was_dead;
        push_values(results);
        if (!was_dead) {
            emit(Op::ReturnOp);
            word(slots_of(results));
        }
        m_ctl.pop_back();
        return true;
    }
    push_values(results);
    return true;
}

bool Compiler::memarg(std::uint8_t natural, std::uint32_t& memory, std::uint64_t& offset, bool atomic)
{
    std::uint32_t align = m_r.u32();
    if (!check())
        return false;
    memory = 0;
    if (align >= 64 && align < 128) {
        align -= 64;
        memory = m_r.u32();
        if (!check())
            return false;
    } else if (align >= 64) {
        return malformed("malformed memop flags");
    }
    offset = m_r.u64();
    if (!check())
        return false;
    if (memory >= m_module.memories.size())
        return invalid("unknown memory " + std::to_string(memory));
    if (atomic ? align != natural : align > natural)
        return invalid(atomic ? "alignment must be exactly natural" : "alignment must not be larger than natural");
    if (!m_module.memories[memory].limits.is64 && offset > 0xFFFFFFFFull)
        return invalid("offset out of range");
    return true;
}

bool Compiler::simple(Op op, std::initializer_list<ValType> in, std::initializer_list<ValType> out)
{
    for (auto it = std::rbegin(in); it != std::rend(in); ++it) {
        if (!pop(*it))
            return false;
    }
    emit(op);
    for (ValType const& t : out)
        push(t);
    return true;
}

bool Compiler::return_types_match(std::uint32_t type_id)
{
    TypeDef const& t = type_of(type_id);
    if (t.results.size() != m_results.size())
        return invalid("type mismatch: tail call's results differ from the caller's");
    for (std::size_t i = 0; i < t.results.size(); ++i) {
        if (!val_subtype(t.results[i], m_results[i]))
            return invalid("type mismatch: tail call's results differ from the caller's");
    }
    return true;
}

bool Compiler::call(std::uint32_t type_id, bool tail)
{
    TypeDef const& t = type_of(type_id);
    if (!pop_values(t.params))
        return false;
    if (tail) {
        if (!return_types_match(type_id))
            return false;
        set_unreachable();
        return true;
    }
    push_values(t.results);
    return true;
}

bool Compiler::function(std::uint32_t function_index)
{
    Function const& f = m_module.functions[function_index];
    TypeDef const& type = type_of(f.type_id);
    m_locals = type.params;
    m_results = type.results;
    // Locals: a vector of (count, type).
    std::uint32_t const groups = m_r.u32();
    if (!check())
        return false;
    std::uint64_t total = m_locals.size();
    for (std::uint32_t g = 0; g < groups; ++g) {
        std::uint32_t const count = m_r.u32();
        if (!check())
            return false;
        total += count;
        if (total > 0xFFFFFFFFull)
            return malformed("too many locals");
        if (total > max_function_locals + type.params.size())
            return invalid("too many locals");
        ValType t;
        if (!val_type(t))
            return false;
        for (std::uint32_t i = 0; i < count; ++i)
            m_locals.push_back(t);
    }
    m_local_init.assign(m_locals.size(), true);
    for (std::size_t i = type.params.size(); i < m_locals.size(); ++i)
        m_local_init[i] = m_locals[i].defaultable();
    std::uint32_t slot = 0;
    for (ValType const& t : m_locals) {
        m_local_slot.push_back(slot);
        slot += t.slots();
    }
    m_local_slots = slot;
    m_code.param_slots = type.param_slots;
    m_code.local_slots = m_local_slots;
    m_code.result_slots = type.result_slots;
    m_code.function_index = function_index;

    push_ctl(Ctl::Kind::Function, {}, type.results);
    m_record_heights = jit::available();
    while (!m_ctl.empty()) {
        if (m_r.at_end())
            return malformed("unexpected end of section or function");
        std::uint8_t const op = m_r.byte();
        if (!check())
            return false;
        // Begun in unreachable code (an `end` there, reached only by
        // branches): the height is the polymorphic stack's, not known.
        m_instruction_height = live() ? frame_slot(m_slots) : Code::unknown_height;
        m_instruction_emits = 0;
        if (!instruction(op))
            return false;
    }
    if (!m_r.at_end())
        return malformed("section size mismatch");
    m_code.max_slots = m_local_slots + m_max_slots + 4;
    return check();
}

bool Compiler::constant_expression(ValType expected, std::uint32_t globals_visible, ConstExpr& out)
{
    m_globals_visible = globals_visible;
    m_local_slots = 0;
    push_ctl(Ctl::Kind::Function, {}, { expected });
    std::size_t const start = m_r.position();
    std::uint8_t const* const first = m_r.here();
    while (!m_ctl.empty()) {
        if (m_r.at_end())
            return malformed("unexpected end of section or function");
        std::uint8_t const op = m_r.byte();
        if (!check())
            return false;
        // Only the constant instructions (§3.3.10).
        bool allowed = false;
        switch (op) {
        case 0x0B: // end
        case 0x41: // i32.const
        case 0x42:
        case 0x43:
        case 0x44:
        case 0x23: // global.get
        case 0xD0: // ref.null
        case 0xD2: // ref.func
        case 0x6A: // i32.add, sub, mul
        case 0x6B:
        case 0x6C:
        case 0x7C: // i64.add, sub, mul
        case 0x7D:
        case 0x7E:
            allowed = true;
            break;
        case 0xFD:
            allowed = m_r.peek() == 0x0C; // v128.const
            break;
        case 0xFB: {
            std::uint8_t const sub = m_r.peek();
            allowed = sub == 0x00 || sub == 0x01 || sub == 0x06 || sub == 0x07 || sub == 0x08 || sub == 0x1A || sub == 0x1B || sub == 0x1C;
            break;
        }
        default:
            break;
        }
        if (!allowed)
            return invalid("constant expression required");
        if (op != 0x0B)
            ++m_instruction_count;
        if (!instruction(op))
            return false;
    }
    m_code.max_slots = m_max_slots + 4;
    out.type = expected;
    // Recognize the one-instruction forms so instantiation need not run them.
    std::size_t const length = m_r.position() - start;
    out.simple = ConstExpr::Simple::None;
    if (m_instruction_count == 1) {
        Reader again(std::span(first, length));
        std::uint8_t const op = again.byte();
        switch (op) {
        case 0x41:
            out.simple = ConstExpr::Simple::I32;
            out.bits[0] = static_cast<std::uint32_t>(again.s32());
            break;
        case 0x42:
            out.simple = ConstExpr::Simple::I64;
            out.bits[0] = static_cast<std::uint64_t>(again.s64());
            break;
        case 0x43:
            out.simple = ConstExpr::Simple::F32;
            out.bits[0] = again.fixed32();
            break;
        case 0x44:
            out.simple = ConstExpr::Simple::F64;
            out.bits[0] = again.fixed64();
            break;
        case 0x23:
            out.simple = ConstExpr::Simple::GlobalGet;
            out.bits[0] = again.u32();
            break;
        case 0xD0:
            out.simple = ConstExpr::Simple::RefNull;
            break;
        case 0xD2:
            out.simple = ConstExpr::Simple::RefFunc;
            out.bits[0] = again.u32();
            break;
        case 0xFD:
            again.u32();
            out.simple = ConstExpr::Simple::V128;
            out.bits[0] = again.fixed64();
            out.bits[1] = again.fixed64();
            break;
        default:
            break;
        }
    }
    return check();
}

bool Compiler::instruction(std::uint8_t opcode)
{
    switch (opcode) {
    case 0x00: // unreachable
        emit(Op::Unreachable);
        set_unreachable();
        return true;
    case 0x01: // nop
        return true;
    case 0x02: // block
    case 0x03: // loop
    {
        std::vector<ValType> params, results;
        if (!block_type(params, results))
            return false;
        if (!pop_values(params))
            return false;
        push_ctl(opcode == 0x02 ? Ctl::Kind::Block : Ctl::Kind::Loop, std::move(params), std::move(results));
        return true;
    }
    case 0x04: // if
    {
        std::vector<ValType> params, results;
        if (!block_type(params, results))
            return false;
        if (!pop(ValType::i32()))
            return false;
        if (!pop_values(params))
            return false;
        bool const was_live = live();
        emit(Op::BrUnlessJump);
        std::uint32_t const patch = pc();
        word(0);
        push_ctl(Ctl::Kind::If, std::move(params), std::move(results));
        m_ctl.back().else_patch = was_live ? patch : 0;
        return true;
    }
    case 0x05: // else
    {
        Ctl& c = m_ctl.back();
        if (c.kind != Ctl::Kind::If)
            return invalid("else without if");
        if (!pop_values(c.results))
            return false;
        if (m_stack.size() != c.height)
            return invalid("type mismatch: values remain on the stack at the end of a block");
        // The then-branch jumps over the else-branch to the end.
        if (live()) {
            emit(Op::Jump);
            c.patches.push_back(pc());
            word(0);
        }
        if (!c.dead)
            m_code.words[c.else_patch] = pc();
        c.kind = Ctl::Kind::Else;
        c.unreachable = false;
        while (m_init_log.size() > c.init_mark) {
            m_local_init[m_init_log.back()] = false;
            m_init_log.pop_back();
        }
        m_slots = c.slot_height;
        push_values(c.params);
        return true;
    }
    case 0x08: // throw
    {
        std::uint32_t tag = 0;
        if (!read_index(tag, m_module.tags.size(), "tag"))
            return false;
        TypeDef const& t = type_of(m_module.tags[tag].type_id);
        if (!pop_values(t.params))
            return false;
        // The payload is still on the stack while the exception is made.
        for (ValType const& p : t.params)
            m_slots += p.slots(), m_stack.push_back(p);
        stack_map();
        for (std::size_t i = 0; i < t.params.size(); ++i)
            m_slots -= m_stack.back().slots(), m_stack.pop_back();
        emit(Op::Throw);
        word(tag);
        set_unreachable();
        return true;
    }
    case 0x0A: // throw_ref
        if (!pop(ValType::ref(AbsHeap::Exn, true)))
            return false;
        emit(Op::ThrowRef);
        set_unreachable();
        return true;
    case 0x0B: // end
        if (m_ctl.back().kind == Ctl::Kind::LegacyCatch && !end_legacy_catch())
            return false;
        return end_ctl();
    case 0x06: // try (legacy exception handling)
    {
        std::vector<ValType> params, results;
        if (!block_type(params, results))
            return false;
        if (!pop_values(params))
            return false;
        push_ctl(Ctl::Kind::LegacyTry, std::move(params), std::move(results));
        m_ctl.back().try_start = pc();
        m_ctl.back().base_height = m_ctl.back().height;
        return true;
    }
    case 0x07: // catch
    case 0x19: // catch_all
        return legacy_catch(opcode == 0x19);
    case 0x18: // delegate
        return legacy_delegate();
    case 0x09: // rethrow
    {
        std::uint32_t const depth = m_r.u32();
        if (!check())
            return false;
        Ctl* c = nullptr;
        if (!label(depth, c))
            return false;
        if (c->kind != Ctl::Kind::LegacyCatch)
            return invalid("invalid rethrow label");
        emit(Op::LocalGet1);
        word(frame_slot(c->slot_height));
        emit(Op::ThrowRef);
        set_unreachable();
        return true;
    }
    case 0x0C: // br
    {
        std::uint32_t const depth = m_r.u32();
        if (!check())
            return false;
        Ctl* c = nullptr;
        if (!label(depth, c))
            return false;
        if (!pop_values(label_types(*c)))
            return false;
        push_values(label_types(*c));
        emit_branch(Op::Jump, Op::BrMove, *c);
        set_unreachable();
        return true;
    }
    case 0x0D: // br_if
    {
        std::uint32_t const depth = m_r.u32();
        if (!check())
            return false;
        Ctl* c = nullptr;
        if (!label(depth, c))
            return false;
        if (!pop(ValType::i32()))
            return false;
        std::vector<ValType> const& types = label_types(*c);
        // The values pass on typed as the label's (§3.3.8, as 3.0 has it).
        if (!pop_values(types))
            return false;
        push_values(types);
        emit_branch(Op::BrIfJump, Op::BrIfMove, *c);
        return true;
    }
    case 0x0E: // br_table
    {
        std::uint32_t const count = m_r.u32();
        if (!check())
            return false;
        if (count > max_br_table_entries)
            return invalid("too many br_table entries");
        std::vector<std::uint32_t> depths(count + 1);
        for (std::uint32_t i = 0; i <= count; ++i) {
            depths[i] = m_r.u32();
            if (!check())
                return false;
        }
        if (!pop(ValType::i32()))
            return false;
        Ctl* fallback = nullptr;
        if (!label(depths[count], fallback))
            return false;
        std::size_t const arity = label_types(*fallback).size();
        for (std::uint32_t i = 0; i <= count; ++i) {
            Ctl* c = nullptr;
            if (!label(depths[i], c))
                return false;
            std::vector<ValType> const& types = label_types(*c);
            if (types.size() != arity)
                return invalid("type mismatch: br_table labels have different arities");
            // Each label must accept the values: check without consuming.
            std::vector<ValType> taken;
            for (std::size_t k = types.size(); k-- > 0;) {
                ValType got;
                if (!pop_any(got))
                    return false;
                if (!val_subtype(got, types[k]))
                    return mismatch(types[k], got);
                taken.push_back(got);
            }
            for (std::size_t k = taken.size(); k-- > 0;)
                push(taken[k]);
        }
        if (live()) {
            std::uint32_t const keep = slots_of(label_types(*fallback));
            emit(Op::BrTableOp);
            word(count);
            for (std::uint32_t i = 0; i <= count; ++i) {
                Ctl* c = nullptr;
                label(depths[i], c);
                branch_target(*c);
                word(frame_slot(c->slot_height));
                word(keep);
            }
        }
        set_unreachable();
        return true;
    }
    case 0x0F: // return
        if (!pop_values(m_results))
            return false;
        if (live()) {
            emit(Op::ReturnOp);
            word(slots_of(m_results));
        }
        set_unreachable();
        return true;
    case 0x10: // call
    case 0x12: // return_call
    {
        std::uint32_t index = 0;
        if (!read_index(index, m_module.functions.size(), "function"))
            return false;
        std::uint32_t const type_id = m_module.functions[index].type_id;
        bool const tail = opcode == 0x12;
        stack_map();
        emit(tail ? Op::ReturnCallOp : Op::CallOp);
        word(index);
        return call(type_id, tail);
    }
    case 0x11: // call_indirect
    case 0x13: // return_call_indirect
    {
        std::uint32_t type_id = 0;
        CompositeKind const func = CompositeKind::Func;
        if (!read_type_index(type_id, &func))
            return false;
        std::uint32_t table = 0;
        if (!read_index(table, m_module.tables.size(), "table"))
            return false;
        if (!val_subtype(m_module.tables[table].type.element, ValType::ref(AbsHeap::Func, true)))
            return invalid("type mismatch: call_indirect on a table that is not of functions");
        if (!pop(table_addr(table)))
            return false;
        bool const tail = opcode == 0x13;
        // The index is popped before the call: the map counts the arguments only.
        stack_map();
        emit(tail ? Op::ReturnCallIndirectOp : Op::CallIndirectOp);
        word(table);
        word(type_id);
        return call(type_id, tail);
    }
    case 0x14: // call_ref
    case 0x15: // return_call_ref
    {
        std::uint32_t type_id = 0;
        CompositeKind const func = CompositeKind::Func;
        if (!read_type_index(type_id, &func))
            return false;
        if (!pop(ValType::ref(HeapType::defined(type_id), true)))
            return false;
        bool const tail = opcode == 0x15;
        stack_map();
        emit(tail ? Op::ReturnCallRefOp : Op::CallRefOp);
        word(type_id);
        return call(type_id, tail);
    }
    case 0x1A: // drop
    {
        ValType t;
        if (!pop_any(t))
            return false;
        emit(t.kind == ValKind::V128 ? Op::Drop2 : Op::Drop1);
        return true;
    }
    case 0x1B: // select
    case 0x1C: // select t
    {
        ValType chosen = ValType::bot();
        if (opcode == 0x1C) {
            std::uint32_t const n = m_r.u32();
            if (!check())
                return false;
            if (n != 1)
                return invalid("invalid result arity");
            if (!val_type(chosen))
                return false;
            if (!pop(ValType::i32()) || !pop(chosen) || !pop(chosen))
                return false;
        } else {
            if (!pop(ValType::i32()))
                return false;
            ValType a, b;
            if (!pop_any(b) || !pop_any(a))
                return false;
            if (a.is_ref() || b.is_ref())
                return invalid("type mismatch: select without a type on references");
            if (a.kind != ValKind::Bot && b.kind != ValKind::Bot && !(a == b))
                return invalid("type mismatch: select operands differ");
            chosen = a.kind == ValKind::Bot ? b : a;
        }
        emit(chosen.kind == ValKind::V128 ? Op::Select2 : Op::Select1);
        push(chosen);
        return true;
    }
    case 0x1F: // try_table
    {
        std::vector<ValType> params, results;
        if (!block_type(params, results))
            return false;
        std::uint32_t const n = m_r.u32();
        if (!check())
            return false;
        struct Clause {
            Handler::Catch::Kind kind;
            std::uint32_t tag;
            std::uint32_t depth;
        };
        std::vector<Clause> clauses;
        for (std::uint32_t i = 0; i < n; ++i) {
            std::uint8_t const kind = m_r.byte();
            if (!check())
                return false;
            if (kind > 3)
                return malformed("malformed catch clause");
            Clause cl { static_cast<Handler::Catch::Kind>(kind), 0, 0 };
            if (kind <= 1 && !read_index(cl.tag, m_module.tags.size(), "tag"))
                return false;
            cl.depth = m_r.u32();
            if (!check())
                return false;
            // Labels count from outside the try_table.
            Ctl* c = nullptr;
            if (!label(cl.depth, c))
                return false;
            std::vector<ValType> sent;
            if (kind <= 1)
                sent = type_of(m_module.tags[cl.tag].type_id).params;
            if (kind == 1 || kind == 3)
                sent.push_back(ValType::ref(AbsHeap::Exn, false));
            std::vector<ValType> const& want = label_types(*c);
            if (sent.size() != want.size())
                return invalid("type mismatch: catch's values do not match its label");
            for (std::size_t k = 0; k < sent.size(); ++k) {
                if (!val_subtype(sent[k], want[k]))
                    return invalid("type mismatch: catch's values do not match its label");
            }
            clauses.push_back(cl);
        }
        if (!pop_values(params))
            return false;
        // The catches' labels are resolved now, against the frames outside.
        std::vector<Handler::Catch> catches;
        std::vector<std::pair<std::size_t, std::size_t>> forward; // (catch, ctl index)
        for (Clause const& cl : clauses) {
            Ctl* c = nullptr;
            label(cl.depth, c);
            Handler::Catch h;
            h.kind = cl.kind;
            h.tag = cl.tag;
            h.dst = frame_slot(c->slot_height);
            if (c->kind == Ctl::Kind::Loop)
                h.target = c->loop_pc;
            else
                forward.emplace_back(catches.size(), static_cast<std::size_t>(c - m_ctl.data()));
            catches.push_back(h);
        }
        push_ctl(Ctl::Kind::TryTable, std::move(params), std::move(results));
        Ctl& me = m_ctl.back();
        me.try_start = pc();
        me.catches = std::move(catches);
        // A catch that goes to an enclosing block's end learns that end
        // from the block: the handler is patched when its block ends.
        for (auto const& [index, ctl] : forward) {
            me.catch_patches.push_back(static_cast<std::uint32_t>(index));
            me.catch_ctl.push_back(ctl);
        }
        return true;
    }
    case 0x20: // local.get
    {
        std::uint32_t index = 0;
        if (!local_index(index))
            return false;
        if (!m_local_init[index])
            return invalid("uninitialized local " + std::to_string(index));
        ValType const t = m_locals[index];
        emit(t.kind == ValKind::V128 ? Op::LocalGet2 : Op::LocalGet1);
        word(m_local_slot[index]);
        push(t);
        return true;
    }
    case 0x21: // local.set
    case 0x22: // local.tee
    {
        std::uint32_t index = 0;
        if (!local_index(index))
            return false;
        ValType const t = m_locals[index];
        ValType got;
        if (!pop(t, got))
            return false;
        bool const tee = opcode == 0x22;
        if (t.kind == ValKind::V128)
            emit(tee ? Op::LocalTee2 : Op::LocalSet2);
        else
            emit(tee ? Op::LocalTee1 : Op::LocalSet1);
        word(m_local_slot[index]);
        set_local_initialized(index);
        if (tee)
            push(t);
        return true;
    }
    case 0x23: // global.get
    {
        std::uint32_t index = 0;
        std::size_t const limit = m_constant ? m_globals_visible : m_module.globals.size();
        if (!read_index(index, m_module.globals.size(), "global"))
            return false;
        if (index >= limit)
            return invalid("unknown global " + std::to_string(index));
        Global const& g = m_module.globals[index];
        if (m_constant && g.type.mutable_)
            return invalid("constant expression required");
        emit(g.type.type.kind == ValKind::V128 ? Op::GlobalGet2 : Op::GlobalGet1);
        word(index);
        push(g.type.type);
        return true;
    }
    case 0x24: // global.set
    {
        std::uint32_t index = 0;
        if (!read_index(index, m_module.globals.size(), "global"))
            return false;
        Global const& g = m_module.globals[index];
        if (!g.type.mutable_)
            return invalid("global is immutable");
        if (!pop(g.type.type))
            return false;
        emit(g.type.type.kind == ValKind::V128 ? Op::GlobalSet2 : Op::GlobalSet1);
        word(index);
        return true;
    }
    case 0x25: // table.get
    {
        std::uint32_t table = 0;
        if (!read_index(table, m_module.tables.size(), "table"))
            return false;
        if (!pop(table_addr(table)))
            return false;
        emit(Op::TableGet);
        word(table);
        push(m_module.tables[table].type.element);
        return true;
    }
    case 0x26: // table.set
    {
        std::uint32_t table = 0;
        if (!read_index(table, m_module.tables.size(), "table"))
            return false;
        if (!pop(m_module.tables[table].type.element) || !pop(table_addr(table)))
            return false;
        emit(Op::TableSet);
        word(table);
        return true;
    }
    case 0x41: // i32.const
    {
        std::int32_t const v = m_r.s32();
        if (!check())
            return false;
        emit(Op::I32Const);
        word(static_cast<std::uint32_t>(v));
        push(ValType::i32());
        return true;
    }
    case 0x42: // i64.const
    {
        std::int64_t const v = m_r.s64();
        if (!check())
            return false;
        emit(Op::I64Const);
        word64(static_cast<std::uint64_t>(v));
        push(ValType::i64());
        return true;
    }
    case 0x43: // f32.const
    {
        std::uint32_t const v = m_r.fixed32();
        if (!check())
            return false;
        emit(Op::F32Const);
        word(v);
        push(ValType::f32());
        return true;
    }
    case 0x44: // f64.const
    {
        std::uint64_t const v = m_r.fixed64();
        if (!check())
            return false;
        emit(Op::F64Const);
        word64(v);
        push(ValType::f64());
        return true;
    }
    case 0xD0: // ref.null
    {
        HeapType h;
        if (!heap_type(h))
            return false;
        emit(Op::RefNull);
        push(ValType::ref(h, true));
        return true;
    }
    case 0xD1: // ref.is_null
    {
        ValType t;
        if (!pop_ref(t))
            return false;
        emit(Op::RefIsNull);
        push(ValType::i32());
        return true;
    }
    case 0xD2: // ref.func
    {
        std::uint32_t index = 0;
        if (!read_index(index, m_module.functions.size(), "function"))
            return false;
        if (!m_constant && !m_module.declared_refs[index])
            return invalid("undeclared function reference");
        if (m_constant)
            const_cast<Module&>(m_module).declared_refs.size() > index ? (void)(const_cast<Module&>(m_module).declared_refs[index] = true) : (void)0;
        emit(Op::RefFunc);
        word(index);
        push(ValType::ref(HeapType::defined(m_module.functions[index].type_id), false));
        return true;
    }
    case 0xD3: // ref.eq
        return simple(Op::RefEq, { ValType::ref(AbsHeap::Eq, true), ValType::ref(AbsHeap::Eq, true) }, { ValType::i32() });
    case 0xD4: // ref.as_non_null
    {
        ValType t;
        if (!pop_ref(t))
            return false;
        emit(Op::RefAsNonNull);
        push(ValType::ref(t.heap, false));
        return true;
    }
    case 0xD5: // br_on_null
    case 0xD6: // br_on_non_null
    {
        std::uint32_t const depth = m_r.u32();
        if (!check())
            return false;
        Ctl* c = nullptr;
        if (!label(depth, c))
            return false;
        ValType t;
        if (!pop_ref(t))
            return false;
        std::vector<ValType> types = label_types(*c);
        if (opcode == 0xD5) {
            // Branch (without the reference) on null; fall through with it non-null.
            if (!pop_values(types))
                return false;
            push_values(types);
            if (live()) {
                // The reference sits above the label's values: the branch
                // drops it, which the move handles (keep excludes it).
                std::uint32_t const keep = slots_of(types);
                std::uint32_t const dst = frame_slot(c->slot_height);
                emit(Op::BrOnNullOp);
                branch_target(*c);
                word(dst);
                word(keep);
            }
            push(ValType::ref(t.heap, false));
            return true;
        }
        // br_on_non_null: the label takes [t* (ref ht)].
        if (types.empty() || !types.back().is_ref())
            return invalid("type mismatch: br_on_non_null's label must take a reference");
        if (!val_subtype(ValType::ref(t.heap, false), types.back()))
            return mismatch(types.back(), ValType::ref(t.heap, false));
        std::vector<ValType> rest(types.begin(), types.end() - 1);
        if (!pop_values(rest))
            return false;
        push_values(rest);
        push(ValType::ref(t.heap, false));
        if (live()) {
            std::uint32_t const keep = slots_of(types);
            std::uint32_t const dst = frame_slot(c->slot_height);
            emit(Op::BrOnNonNullOp);
            branch_target(*c);
            word(dst);
            word(keep);
        }
        // Falls through without the reference (it was null).
        m_slots -= 1;
        m_stack.pop_back();
        return true;
    }
    case 0xFB: {
        std::uint32_t const code = m_r.u32();
        if (!check())
            return false;
        return prefixed_fb(code);
    }
    case 0xFC: {
        std::uint32_t const code = m_r.u32();
        if (!check())
            return false;
        return prefixed_fc(code);
    }
    case 0xFD: {
        std::uint32_t const code = m_r.u32();
        if (!check())
            return false;
        return prefixed_fd(code);
    }
    case 0xFE: {
        std::uint32_t const code = m_r.u32();
        if (!check())
            return false;
        if (!m_features.threads)
            return malformed("illegal opcode");
        return prefixed_fe(code);
    }
    default:
        break;
    }

    // Memory instructions 0x28 … 0x40.
    if (opcode >= 0x28 && opcode <= 0x3E) {
        static MemShape const shapes[] = {
            { 2, ValKind::I32 }, { 3, ValKind::I64 }, { 2, ValKind::F32 }, { 3, ValKind::F64 }, // loads
            { 0, ValKind::I32 }, { 0, ValKind::I32 }, { 1, ValKind::I32 }, { 1, ValKind::I32 },
            { 0, ValKind::I64 }, { 0, ValKind::I64 }, { 1, ValKind::I64 }, { 1, ValKind::I64 }, { 2, ValKind::I64 }, { 2, ValKind::I64 },
            { 2, ValKind::I32 }, { 3, ValKind::I64 }, { 2, ValKind::F32 }, { 3, ValKind::F64 }, // stores
            { 0, ValKind::I32 }, { 1, ValKind::I32 }, { 0, ValKind::I64 }, { 1, ValKind::I64 }, { 2, ValKind::I64 },
        };
        MemShape const s = shapes[opcode - 0x28];
        std::uint32_t memory = 0;
        std::uint64_t offset = 0;
        if (!memarg(s.align, memory, offset))
            return false;
        ValType const value { s.value, false, {} };
        bool const store = opcode >= 0x36;
        if (store) {
            if (!pop(value) || !pop(addr_type(memory)))
                return false;
        } else if (!pop(addr_type(memory))) {
            return false;
        }
        Op const op = op_for(0, opcode);
        emit(op);
        word(memory);
        word64(offset);
        if (!store)
            push(value);
        return true;
    }
    if (opcode == 0x3F || opcode == 0x40) { // memory.size, memory.grow
        std::uint32_t memory = 0;
        if (!read_index(memory, m_module.memories.size(), "memory"))
            return false;
        ValType const at = addr_type(memory);
        if (opcode == 0x40 && !pop(at))
            return false;
        emit(opcode == 0x3F ? Op::MemorySize : Op::MemoryGrow);
        word(memory);
        push(at);
        return true;
    }

    // Numeric instructions.
    ValType const i32 = ValType::i32(), i64 = ValType::i64(), f32 = ValType::f32(), f64 = ValType::f64();
    Op const op = op_for(0, opcode);
    if (op == Op::Count)
        return malformed("illegal opcode " + std::to_string(opcode));
    if (opcode == 0x45)
        return simple(op, { i32 }, { i32 });
    if (opcode >= 0x46 && opcode <= 0x4F)
        return simple(op, { i32, i32 }, { i32 });
    if (opcode == 0x50)
        return simple(op, { i64 }, { i32 });
    if (opcode >= 0x51 && opcode <= 0x5A)
        return simple(op, { i64, i64 }, { i32 });
    if (opcode >= 0x5B && opcode <= 0x60)
        return simple(op, { f32, f32 }, { i32 });
    if (opcode >= 0x61 && opcode <= 0x66)
        return simple(op, { f64, f64 }, { i32 });
    if (opcode >= 0x67 && opcode <= 0x69)
        return simple(op, { i32 }, { i32 });
    if (opcode >= 0x6A && opcode <= 0x78)
        return simple(op, { i32, i32 }, { i32 });
    if (opcode >= 0x79 && opcode <= 0x7B)
        return simple(op, { i64 }, { i64 });
    if (opcode >= 0x7C && opcode <= 0x8A)
        return simple(op, { i64, i64 }, { i64 });
    if (opcode >= 0x8B && opcode <= 0x91)
        return simple(op, { f32 }, { f32 });
    if (opcode >= 0x92 && opcode <= 0x98)
        return simple(op, { f32, f32 }, { f32 });
    if (opcode >= 0x99 && opcode <= 0x9F)
        return simple(op, { f64 }, { f64 });
    if (opcode >= 0xA0 && opcode <= 0xA6)
        return simple(op, { f64, f64 }, { f64 });
    switch (opcode) {
    case 0xA7:
        return simple(op, { i64 }, { i32 });
    case 0xA8:
    case 0xA9:
        return simple(op, { f32 }, { i32 });
    case 0xAA:
    case 0xAB:
        return simple(op, { f64 }, { i32 });
    case 0xAC:
    case 0xAD:
        return simple(op, { i32 }, { i64 });
    case 0xAE:
    case 0xAF:
        return simple(op, { f32 }, { i64 });
    case 0xB0:
    case 0xB1:
        return simple(op, { f64 }, { i64 });
    case 0xB2:
    case 0xB3:
        return simple(op, { i32 }, { f32 });
    case 0xB4:
    case 0xB5:
        return simple(op, { i64 }, { f32 });
    case 0xB6:
        return simple(op, { f64 }, { f32 });
    case 0xB7:
    case 0xB8:
        return simple(op, { i32 }, { f64 });
    case 0xB9:
    case 0xBA:
        return simple(op, { i64 }, { f64 });
    case 0xBB:
        return simple(op, { f32 }, { f64 });
    case 0xBC:
        return simple(op, { f32 }, { i32 });
    case 0xBD:
        return simple(op, { f64 }, { i64 });
    case 0xBE:
        return simple(op, { i32 }, { f32 });
    case 0xBF:
        return simple(op, { i64 }, { f64 });
    case 0xC0:
    case 0xC1:
        return simple(op, { i32 }, { i32 });
    case 0xC2:
    case 0xC3:
    case 0xC4:
        return simple(op, { i64 }, { i64 });
    default:
        return malformed("illegal opcode " + std::to_string(opcode));
    }
}

bool Compiler::leave_legacy_part(Ctl& c)
{
    if (!pop_values(c.results))
        return false;
    if (m_stack.size() != c.height)
        return invalid("type mismatch: values remain on the stack at the end of a block");
    if (live()) {
        std::uint32_t const keep = slots_of(c.results);
        std::uint32_t const dst = frame_slot(c.slot_height);
        std::uint32_t const src = frame_slot(m_slots);
        emit(src == dst ? Op::Jump : Op::BrMove);
        c.patches.push_back(pc());
        word(0);
        if (src != dst) {
            word(dst);
            word(keep);
        }
    }
    return true;
}

bool Compiler::legacy_catch(bool all)
{
    Ctl& c = m_ctl.back();
    if (c.kind != Ctl::Kind::LegacyTry && c.kind != Ctl::Kind::LegacyCatch)
        return invalid(all ? "catch_all without try" : "catch without try");
    if (c.caught_all)
        return invalid("catch after catch_all");
    std::uint32_t tag = 0;
    if (!all && !read_index(tag, m_module.tags.size(), "tag"))
        return false;
    bool const first = c.kind == Ctl::Kind::LegacyTry;
    if (!leave_legacy_part(c))
        return false;
    if (first && !c.dead) {
        Handler h;
        h.start = c.try_start;
        h.end = pc();
        h.depth = static_cast<std::uint32_t>(m_ctl.size() - 1);
        c.legacy_handler = static_cast<std::int64_t>(m_code.handlers.size());
        m_code.handlers.push_back(std::move(h));
    }
    if (c.legacy_handler >= 0) {
        Handler::Catch clause;
        clause.kind = all ? Handler::Catch::Kind::LegacyCatchAll : Handler::Catch::Kind::LegacyCatch;
        clause.tag = tag;
        clause.target = pc();
        clause.dst = frame_slot(c.slot_height);
        m_code.handlers[static_cast<std::size_t>(c.legacy_handler)].catches.push_back(clause);
    }
    // The catch body: the caught exception in a slot of its own under the payload.
    c.kind = Ctl::Kind::LegacyCatch;
    c.caught_all = all;
    c.unreachable = false;
    while (m_init_log.size() > c.init_mark) {
        m_local_init[m_init_log.back()] = false;
        m_init_log.pop_back();
    }
    while (m_stack.size() > c.base_height)
        m_stack.pop_back();
    m_slots = c.slot_height;
    c.height = c.base_height;
    push(ValType::ref(AbsHeap::Exn, false));
    c.height = c.base_height + 1;
    if (!all)
        push_values(type_of(m_module.tags[tag].type_id).params);
    return true;
}

bool Compiler::end_legacy_catch()
{
    Ctl& c = m_ctl.back();
    // Validate the results above the caught exception, then move them down over it.
    std::vector<ValType> got(c.results.size());
    for (std::size_t i = c.results.size(); i-- > 0;) {
        if (!pop(c.results[i], got[i]))
            return false;
    }
    if (m_stack.size() != c.height)
        return invalid("type mismatch: values remain on the stack at the end of a block");
    if (live()) {
        std::uint32_t const keep = slots_of(c.results);
        emit(Op::BrMove);
        word(pc() + 3);
        word(frame_slot(c.slot_height));
        word(keep);
    }
    m_stack.pop_back(); // the caught exception
    m_slots = c.slot_height;
    c.height = c.base_height;
    push_values(c.results);
    return true;
}

bool Compiler::legacy_delegate()
{
    Ctl& c = m_ctl.back();
    if (c.kind != Ctl::Kind::LegacyTry)
        return invalid("delegate without try");
    std::uint32_t const depth = m_r.u32();
    if (!check())
        return false;
    // The label counts from outside the try.
    if (std::uint64_t { depth } + 1 >= m_ctl.size())
        return invalid("unknown label " + std::to_string(depth));
    std::size_t const target = m_ctl.size() - 2 - depth;
    if (!c.dead) {
        Handler h;
        h.start = c.try_start;
        h.end = pc();
        h.depth = static_cast<std::uint32_t>(m_ctl.size() - 1);
        Handler::Catch clause;
        clause.kind = Handler::Catch::Kind::Delegate;
        if (m_ctl[target].kind == Ctl::Kind::Function) {
            clause.target = Handler::no_label;
        } else {
            clause.target = static_cast<std::uint32_t>(target);
            clause.tag = m_ctl[target].kind == Ctl::Kind::LegacyTry ? 1 : 0;
        }
        h.catches.push_back(clause);
        m_code.handlers.push_back(std::move(h));
    }
    return end_ctl();
}

bool Compiler::prefixed_fc(std::uint32_t code)
{
    ValType const i32 = ValType::i32(), i64 = ValType::i64(), f32 = ValType::f32(), f64 = ValType::f64();
    switch (code) {
    case 0:
        return simple(Op::I32TruncSatF32S, { f32 }, { i32 });
    case 1:
        return simple(Op::I32TruncSatF32U, { f32 }, { i32 });
    case 2:
        return simple(Op::I32TruncSatF64S, { f64 }, { i32 });
    case 3:
        return simple(Op::I32TruncSatF64U, { f64 }, { i32 });
    case 4:
        return simple(Op::I64TruncSatF32S, { f32 }, { i64 });
    case 5:
        return simple(Op::I64TruncSatF32U, { f32 }, { i64 });
    case 6:
        return simple(Op::I64TruncSatF64S, { f64 }, { i64 });
    case 7:
        return simple(Op::I64TruncSatF64U, { f64 }, { i64 });
    case 8: { // memory.init
        std::uint32_t data = m_r.u32();
        if (!check() || !need_data_count())
            return false;
        if (data >= *m_module.data_count)
            return invalid("unknown data segment " + std::to_string(data));
        std::uint32_t memory = 0;
        if (!read_index(memory, m_module.memories.size(), "memory"))
            return false;
        if (!pop(i32) || !pop(i32) || !pop(addr_type(memory)))
            return false;
        emit(Op::MemoryInit);
        word(memory);
        word(data);
        return true;
    }
    case 9: { // data.drop
        std::uint32_t data = m_r.u32();
        if (!check() || !need_data_count())
            return false;
        if (data >= *m_module.data_count)
            return invalid("unknown data segment " + std::to_string(data));
        emit(Op::DataDrop);
        word(data);
        return true;
    }
    case 10: { // memory.copy
        std::uint32_t dst = 0, src = 0;
        if (!read_index(dst, m_module.memories.size(), "memory") || !read_index(src, m_module.memories.size(), "memory"))
            return false;
        ValType const a = addr_type(dst), b = addr_type(src);
        ValType const n = (a.kind == ValKind::I64 && b.kind == ValKind::I64) ? i64 : i32;
        if (!pop(n) || !pop(b) || !pop(a))
            return false;
        emit(Op::MemoryCopy);
        word(dst);
        word(src);
        return true;
    }
    case 11: { // memory.fill
        std::uint32_t memory = 0;
        if (!read_index(memory, m_module.memories.size(), "memory"))
            return false;
        ValType const at = addr_type(memory);
        if (!pop(at) || !pop(i32) || !pop(at))
            return false;
        emit(Op::MemoryFill);
        word(memory);
        return true;
    }
    case 12: { // table.init
        std::uint32_t elem = 0, table = 0;
        if (!read_index(elem, m_module.elements.size(), "elem segment") || !read_index(table, m_module.tables.size(), "table"))
            return false;
        if (!val_subtype(m_module.elements[elem].type, m_module.tables[table].type.element))
            return invalid("type mismatch: element segment does not match the table");
        if (!pop(i32) || !pop(i32) || !pop(table_addr(table)))
            return false;
        stack_map();
        emit(Op::TableInit);
        word(table);
        word(elem);
        return true;
    }
    case 13: { // elem.drop
        std::uint32_t elem = 0;
        if (!read_index(elem, m_module.elements.size(), "elem segment"))
            return false;
        emit(Op::ElemDrop);
        word(elem);
        return true;
    }
    case 14: { // table.copy
        std::uint32_t dst = 0, src = 0;
        if (!read_index(dst, m_module.tables.size(), "table") || !read_index(src, m_module.tables.size(), "table"))
            return false;
        if (!val_subtype(m_module.tables[src].type.element, m_module.tables[dst].type.element))
            return invalid("type mismatch: table.copy between tables of unrelated types");
        ValType const a = table_addr(dst), b = table_addr(src);
        ValType const n = (a.kind == ValKind::I64 && b.kind == ValKind::I64) ? i64 : i32;
        if (!pop(n) || !pop(b) || !pop(a))
            return false;
        emit(Op::TableCopy);
        word(dst);
        word(src);
        return true;
    }
    case 15: { // table.grow
        std::uint32_t table = 0;
        if (!read_index(table, m_module.tables.size(), "table"))
            return false;
        ValType const at = table_addr(table);
        if (!pop(at) || !pop(m_module.tables[table].type.element))
            return false;
        emit(Op::TableGrow);
        word(table);
        push(at);
        return true;
    }
    case 16: { // table.size
        std::uint32_t table = 0;
        if (!read_index(table, m_module.tables.size(), "table"))
            return false;
        emit(Op::TableSize);
        word(table);
        push(table_addr(table));
        return true;
    }
    case 17: { // table.fill
        std::uint32_t table = 0;
        if (!read_index(table, m_module.tables.size(), "table"))
            return false;
        ValType const at = table_addr(table);
        if (!pop(at) || !pop(m_module.tables[table].type.element) || !pop(at))
            return false;
        emit(Op::TableFill);
        word(table);
        return true;
    }
    case 0x13:
    case 0x14:
        if (!m_features.wide_arithmetic)
            break;
        return simple(code == 0x13 ? Op::I64Add128 : Op::I64Sub128, { i64, i64, i64, i64 }, { i64, i64 });
    case 0x15:
    case 0x16:
        if (!m_features.wide_arithmetic)
            break;
        return simple(code == 0x15 ? Op::I64MulWideS : Op::I64MulWideU, { i64, i64 }, { i64, i64 });
    default:
        break;
    }
    return malformed("illegal opcode 0xfc " + std::to_string(code));
}

bool Compiler::prefixed_fb(std::uint32_t code)
{
    ValType const i32 = ValType::i32();
    CompositeKind const kstruct = CompositeKind::Struct, karray = CompositeKind::Array;
    switch (code) {
    case 0: // struct.new
    case 1: // struct.new_default
    {
        std::uint32_t t = 0;
        if (!read_type_index(t, &kstruct))
            return false;
        TypeDef const& def = type_of(t);
        if (code == 0) {
            for (std::size_t i = def.fields.size(); i-- > 0;) {
                if (!pop(unpacked(def.fields[i].type)))
                    return false;
            }
            for (FieldType const& f : def.fields)
                push(unpacked(f.type));
            stack_map();
            for (std::size_t i = 0; i < def.fields.size(); ++i) {
                ValType x;
                pop_any(x);
            }
        } else {
            for (FieldType const& f : def.fields) {
                if (!f.type.defaultable())
                    return invalid("type mismatch: field is not defaultable");
            }
            stack_map();
        }
        emit(code == 0 ? Op::StructNew : Op::StructNewDefault);
        word(t);
        push(ValType::ref(HeapType::defined(t), false));
        return true;
    }
    case 2: // struct.get
    case 3: // struct.get_s
    case 4: // struct.get_u
    case 5: // struct.set
    {
        std::uint32_t t = 0;
        if (!read_type_index(t, &kstruct))
            return false;
        TypeDef const& def = type_of(t);
        std::uint32_t field = 0;
        if (!read_index(field, def.fields.size(), "field"))
            return false;
        FieldType const& f = def.fields[field];
        if (code == 2 && f.type.is_packed())
            return invalid("type mismatch: struct.get of a packed field needs _s or _u");
        if ((code == 3 || code == 4) && !f.type.is_packed())
            return invalid("type mismatch: struct.get_s/u of a field that is not packed");
        if (code == 5) {
            if (!f.mutable_)
                return invalid("field is immutable");
            if (!pop(unpacked(f.type)))
                return false;
        }
        if (!pop(ValType::ref(HeapType::defined(t), true)))
            return false;
        static Op const ops[] = { Op::StructGet, Op::StructGetS, Op::StructGetU, Op::StructSet };
        emit(ops[code - 2]);
        word(t);
        word(field);
        if (code != 5)
            push(unpacked(f.type));
        return true;
    }
    case 6: // array.new
    case 7: // array.new_default
    {
        std::uint32_t t = 0;
        if (!read_type_index(t, &karray))
            return false;
        FieldType const& f = type_of(t).fields[0];
        if (!pop(i32))
            return false;
        if (code == 6) {
            if (!pop(unpacked(f.type)))
                return false;
            push(unpacked(f.type));
        } else if (!f.type.defaultable()) {
            return invalid("type mismatch: array element is not defaultable");
        }
        push(i32);
        stack_map();
        pop(i32);
        if (code == 6)
            pop(unpacked(f.type));
        emit(code == 6 ? Op::ArrayNew : Op::ArrayNewDefault);
        word(t);
        push(ValType::ref(HeapType::defined(t), false));
        return true;
    }
    case 8: // array.new_fixed
    {
        std::uint32_t t = 0;
        if (!read_type_index(t, &karray))
            return false;
        std::uint32_t const n = m_r.u32();
        if (!check())
            return false;
        if (n > max_array_new_fixed)
            return invalid("too many array.new_fixed operands");
        FieldType const& f = type_of(t).fields[0];
        for (std::uint32_t i = 0; i < n; ++i) {
            if (!pop(unpacked(f.type)))
                return false;
        }
        for (std::uint32_t i = 0; i < n; ++i)
            push(unpacked(f.type));
        stack_map();
        for (std::uint32_t i = 0; i < n; ++i)
            pop(unpacked(f.type));
        emit(Op::ArrayNewFixed);
        word(t);
        word(n);
        push(ValType::ref(HeapType::defined(t), false));
        return true;
    }
    case 9: // array.new_data
    case 18: // array.init_data
    {
        std::uint32_t t = 0;
        if (!read_type_index(t, &karray))
            return false;
        std::uint32_t const data = m_r.u32();
        if (!check() || !need_data_count())
            return false;
        if (data >= *m_module.data_count)
            return invalid("unknown data segment " + std::to_string(data));
        FieldType const& f = type_of(t).fields[0];
        if (!(f.type.is_num() || f.type.is_packed() || f.type.kind == ValKind::V128))
            return invalid("type mismatch: array.new_data of an array of references");
        if (code == 18) {
            if (!f.mutable_)
                return invalid("array is immutable");
            if (!pop(i32) || !pop(i32) || !pop(i32) || !pop(ValType::ref(HeapType::defined(t), true)))
                return false;
            emit(Op::ArrayInitData);
            word(t);
            word(data);
            return true;
        }
        if (!pop(i32) || !pop(i32))
            return false;
        stack_map();
        emit(Op::ArrayNewData);
        word(t);
        word(data);
        push(ValType::ref(HeapType::defined(t), false));
        return true;
    }
    case 10: // array.new_elem
    case 19: // array.init_elem
    {
        std::uint32_t t = 0;
        if (!read_type_index(t, &karray))
            return false;
        std::uint32_t elem = 0;
        if (!read_index(elem, m_module.elements.size(), "elem segment"))
            return false;
        FieldType const& f = type_of(t).fields[0];
        if (!val_subtype(m_module.elements[elem].type, f.type))
            return invalid("type mismatch: element segment does not match the array");
        if (code == 19) {
            if (!f.mutable_)
                return invalid("array is immutable");
            if (!pop(i32) || !pop(i32) || !pop(i32) || !pop(ValType::ref(HeapType::defined(t), true)))
                return false;
            stack_map();
            emit(Op::ArrayInitElem);
            word(t);
            word(elem);
            return true;
        }
        if (!pop(i32) || !pop(i32))
            return false;
        stack_map();
        emit(Op::ArrayNewElem);
        word(t);
        word(elem);
        push(ValType::ref(HeapType::defined(t), false));
        return true;
    }
    case 11: // array.get
    case 12: // array.get_s
    case 13: // array.get_u
    {
        std::uint32_t t = 0;
        if (!read_type_index(t, &karray))
            return false;
        FieldType const& f = type_of(t).fields[0];
        if (code == 11 && f.type.is_packed())
            return invalid("type mismatch: array.get of packed elements needs _s or _u");
        if (code != 11 && !f.type.is_packed())
            return invalid("type mismatch: array.get_s/u of elements that are not packed");
        if (!pop(i32) || !pop(ValType::ref(HeapType::defined(t), true)))
            return false;
        static Op const ops[] = { Op::ArrayGet, Op::ArrayGetS, Op::ArrayGetU };
        emit(ops[code - 11]);
        word(t);
        push(unpacked(f.type));
        return true;
    }
    case 14: // array.set
    {
        std::uint32_t t = 0;
        if (!read_type_index(t, &karray))
            return false;
        FieldType const& f = type_of(t).fields[0];
        if (!f.mutable_)
            return invalid("array is immutable");
        if (!pop(unpacked(f.type)) || !pop(i32) || !pop(ValType::ref(HeapType::defined(t), true)))
            return false;
        emit(Op::ArraySet);
        word(t);
        return true;
    }
    case 15: // array.len
        return simple(Op::ArrayLen, { ValType::ref(AbsHeap::Array, true) }, { i32 });
    case 16: // array.fill
    {
        std::uint32_t t = 0;
        if (!read_type_index(t, &karray))
            return false;
        FieldType const& f = type_of(t).fields[0];
        if (!f.mutable_)
            return invalid("array is immutable");
        if (!pop(i32) || !pop(unpacked(f.type)) || !pop(i32) || !pop(ValType::ref(HeapType::defined(t), true)))
            return false;
        emit(Op::ArrayFill);
        word(t);
        return true;
    }
    case 17: // array.copy
    {
        std::uint32_t dst = 0, src = 0;
        if (!read_type_index(dst, &karray) || !read_type_index(src, &karray))
            return false;
        FieldType const& fd = type_of(dst).fields[0];
        FieldType const& fs = type_of(src).fields[0];
        if (!fd.mutable_)
            return invalid("array is immutable");
        bool const ok = (fd.type.is_packed() || fs.type.is_packed()) ? fd.type.kind == fs.type.kind : val_subtype(fs.type, fd.type);
        if (!ok)
            return invalid("type mismatch: array.copy between arrays of unrelated element types");
        if (!pop(i32) || !pop(i32) || !pop(ValType::ref(HeapType::defined(src), true)) || !pop(i32) || !pop(ValType::ref(HeapType::defined(dst), true)))
            return false;
        emit(Op::ArrayCopy);
        word(dst);
        word(src);
        return true;
    }
    case 20: // ref.test
    case 21: // ref.test null
    case 22: // ref.cast
    case 23: // ref.cast null
    {
        HeapType h;
        if (!heap_type(h))
            return false;
        bool const null = code == 21 || code == 23;
        ValType got;
        if (!pop_ref(got))
            return false;
        if (got.heap.is_index || got.heap.abs != AbsHeap::Bot) {
            if (heap_top(got.heap) != heap_top(h))
                return invalid("type mismatch: cast across type hierarchies");
        }
        bool const test = code <= 21;
        emit(test ? Op::RefTest : Op::RefCast);
        word(null ? 1 : 0);
        word(h.is_index ? 1 : 0);
        word(h.is_index ? h.id : static_cast<std::uint32_t>(h.abs));
        if (test)
            push(i32);
        else
            push(ValType::ref(h, null));
        return true;
    }
    case 24: // br_on_cast
    case 25: // br_on_cast_fail
    {
        std::uint8_t const flags = m_r.byte();
        if (!check())
            return false;
        if (flags > 3)
            return malformed("malformed br_on_cast flags");
        std::uint32_t const depth = m_r.u32();
        if (!check())
            return false;
        HeapType h1, h2;
        if (!heap_type(h1) || !heap_type(h2))
            return false;
        ValType const rt1 = ValType::ref(h1, (flags & 1) != 0);
        ValType const rt2 = ValType::ref(h2, (flags & 2) != 0);
        if (!val_subtype(rt2, rt1))
            return invalid("type mismatch: br_on_cast's target type is not a subtype of its source");
        Ctl* c = nullptr;
        if (!label(depth, c))
            return false;
        std::vector<ValType> const types = label_types(*c);
        if (types.empty() || !types.back().is_ref())
            return invalid("type mismatch: br_on_cast's label must take a reference");
        ValType const diff = ValType::ref(h1, rt1.nullable && !rt2.nullable);
        ValType const sent = code == 24 ? rt2 : diff;
        ValType const kept = code == 24 ? diff : rt2;
        if (!val_subtype(sent, types.back()))
            return mismatch(types.back(), sent);
        if (!pop(rt1))
            return false;
        std::vector<ValType> rest(types.begin(), types.end() - 1);
        if (!pop_values(rest))
            return false;
        push_values(rest);
        push(kept);
        if (live()) {
            std::uint32_t const keep = slots_of(types);
            emit(Op::BrOnCastOp);
            branch_target(*c);
            word(frame_slot(c->slot_height));
            word(keep);
            word(code == 25 ? 1 : 0);
            word(rt2.nullable ? 1 : 0);
            word(h2.is_index ? 1 : 0);
            word(h2.is_index ? h2.id : static_cast<std::uint32_t>(h2.abs));
        }
        return true;
    }
    case 26: // any.convert_extern
    case 27: // extern.convert_any
    {
        bool const to_any = code == 26;
        ValType got;
        if (!pop_any(got))
            return false;
        if (got.kind == ValKind::Bot)
            got = ValType::ref(to_any ? AbsHeap::NoExtern : AbsHeap::None, false);
        else if (!val_subtype(got, ValType::ref(to_any ? AbsHeap::Extern : AbsHeap::Any, true)))
            return mismatch(ValType::ref(to_any ? AbsHeap::Extern : AbsHeap::Any, true), got);
        emit(to_any ? Op::AnyConvertExtern : Op::ExternConvertAny);
        push(ValType::ref(to_any ? AbsHeap::Any : AbsHeap::Extern, got.nullable));
        return true;
    }
    case 28: // ref.i31
        return simple(Op::RefI31, { i32 }, { ValType::ref(AbsHeap::I31, false) });
    case 29:
        return simple(Op::I31GetS, { ValType::ref(AbsHeap::I31, true) }, { i32 });
    case 30:
        return simple(Op::I31GetU, { ValType::ref(AbsHeap::I31, true) }, { i32 });
    default:
        return malformed("illegal opcode 0xfb " + std::to_string(code));
    }
}

bool Compiler::prefixed_fd(std::uint32_t code)
{
    ValType const v = ValType::v128(), i32 = ValType::i32(), i64 = ValType::i64(), f32 = ValType::f32(), f64 = ValType::f64();
    Op const op = op_for(0xFD, code);
    if (op == Op::Count)
        return malformed("illegal opcode 0xfd " + std::to_string(code));

    // Loads and stores.
    auto load = [&](std::uint8_t natural) {
        std::uint32_t memory = 0;
        std::uint64_t offset = 0;
        if (!memarg(natural, memory, offset) || !pop(addr_type(memory)))
            return false;
        emit(op);
        word(memory);
        word64(offset);
        push(v);
        return true;
    };
    auto lane_op = [&](std::uint8_t natural, std::uint32_t lanes, bool store) {
        std::uint32_t memory = 0;
        std::uint64_t offset = 0;
        if (!memarg(natural, memory, offset))
            return false;
        std::uint8_t const lane = m_r.byte();
        if (!check())
            return false;
        if (lane >= lanes)
            return invalid("invalid lane index");
        if (!pop(v) || !pop(addr_type(memory)))
            return false;
        emit(op);
        word(memory);
        word64(offset);
        word(lane);
        if (!store)
            push(v);
        return true;
    };
    switch (code) {
    case 0x00:
        return load(4);
    case 0x01:
    case 0x02:
    case 0x03:
    case 0x04:
    case 0x05:
    case 0x06:
        return load(3);
    case 0x07:
        return load(0);
    case 0x08:
        return load(1);
    case 0x09:
        return load(2);
    case 0x0A:
        return load(3);
    case 0x5C:
        return load(2);
    case 0x5D:
        return load(3);
    case 0x0B: { // v128.store
        std::uint32_t memory = 0;
        std::uint64_t offset = 0;
        if (!memarg(4, memory, offset) || !pop(v) || !pop(addr_type(memory)))
            return false;
        emit(op);
        word(memory);
        word64(offset);
        return true;
    }
    case 0x54:
        return lane_op(0, 16, false);
    case 0x55:
        return lane_op(1, 8, false);
    case 0x56:
        return lane_op(2, 4, false);
    case 0x57:
        return lane_op(3, 2, false);
    case 0x58:
        return lane_op(0, 16, true);
    case 0x59:
        return lane_op(1, 8, true);
    case 0x5A:
        return lane_op(2, 4, true);
    case 0x5B:
        return lane_op(3, 2, true);
    case 0x0C: { // v128.const
        std::uint64_t const lo = m_r.fixed64();
        std::uint64_t const hi = m_r.fixed64();
        if (!check())
            return false;
        emit(op);
        word64(lo);
        word64(hi);
        push(v);
        return true;
    }
    case 0x0D: { // i8x16.shuffle
        std::uint8_t lanes[16];
        for (auto& l : lanes) {
            l = m_r.byte();
            if (!check())
                return false;
            if (l >= 32)
                return invalid("invalid lane index");
        }
        if (!pop(v) || !pop(v))
            return false;
        emit(op);
        for (int i = 0; i < 16; i += 4)
            word(lanes[i] | (lanes[i + 1] << 8) | (lanes[i + 2] << 16) | (std::uint32_t { lanes[i + 3] } << 24));
        push(v);
        return true;
    }
    case 0x0F:
    case 0x10:
    case 0x11:
        return simple(op, { i32 }, { v });
    case 0x12:
        return simple(op, { i64 }, { v });
    case 0x13:
        return simple(op, { f32 }, { v });
    case 0x14:
        return simple(op, { f64 }, { v });
    default:
        break;
    }
    // Lanes.
    if (code >= 0x15 && code <= 0x22) {
        struct LaneShape {
            std::uint8_t lanes;
            ValKind scalar;
            bool replace;
        };
        static LaneShape const shapes[] = {
            { 16, ValKind::I32, false }, { 16, ValKind::I32, false }, { 16, ValKind::I32, true }, // 15 16 17
            { 8, ValKind::I32, false }, { 8, ValKind::I32, false }, { 8, ValKind::I32, true },    // 18 19 1A
            { 4, ValKind::I32, false }, { 4, ValKind::I32, true },                                // 1B 1C
            { 2, ValKind::I64, false }, { 2, ValKind::I64, true },                                // 1D 1E
            { 4, ValKind::F32, false }, { 4, ValKind::F32, true },                                // 1F 20
            { 2, ValKind::F64, false }, { 2, ValKind::F64, true },                                // 21 22
        };
        LaneShape const s = shapes[code - 0x15];
        std::uint8_t const lane = m_r.byte();
        if (!check())
            return false;
        if (lane >= s.lanes)
            return invalid("invalid lane index");
        ValType const scalar { s.scalar, false, {} };
        if (s.replace) {
            if (!pop(scalar) || !pop(v))
                return false;
        } else if (!pop(v)) {
            return false;
        }
        emit(op);
        word(lane);
        push(s.replace ? v : scalar);
        return true;
    }
    // Everything else is a unary, binary or ternary op on vectors, a test, a shift.
    switch (code) {
    case 0x53: // any_true
    case 0x63:
    case 0x64: // i8x16 all_true, bitmask
    case 0x83:
    case 0x84:
    case 0xA3:
    case 0xA4:
    case 0xC3:
    case 0xC4:
        return simple(op, { v }, { i32 });
    case 0x6B:
    case 0x6C:
    case 0x6D: // shifts
    case 0x8B:
    case 0x8C:
    case 0x8D:
    case 0xAB:
    case 0xAC:
    case 0xAD:
    case 0xCB:
    case 0xCC:
    case 0xCD:
        return simple(op, { v, i32 }, { v });
    case 0x52: // bitselect
    case 0x105:
    case 0x106:
    case 0x107:
    case 0x108: // relaxed madd/nmadd
    case 0x109:
    case 0x10A:
    case 0x10B:
    case 0x10C: // relaxed laneselect
    case 0x113: // relaxed dot add
        return simple(op, { v, v, v }, { v });
    case 0x4D: // not
    case 0x5E:
    case 0x5F:
    case 0x60:
    case 0x61:
    case 0x62:
    case 0x67:
    case 0x68:
    case 0x69:
    case 0x6A:
    case 0x74:
    case 0x75:
    case 0x7A:
    case 0x7C:
    case 0x7D:
    case 0x7E:
    case 0x7F:
    case 0x80:
    case 0x81:
    case 0x87:
    case 0x88:
    case 0x89:
    case 0x8A:
    case 0x94:
    case 0xA0:
    case 0xA1:
    case 0xA7:
    case 0xA8:
    case 0xA9:
    case 0xAA:
    case 0xC0:
    case 0xC1:
    case 0xC7:
    case 0xC8:
    case 0xC9:
    case 0xCA:
    case 0xE0:
    case 0xE1:
    case 0xE3:
    case 0xEC:
    case 0xED:
    case 0xEF:
    case 0xF8:
    case 0xF9:
    case 0xFA:
    case 0xFB:
    case 0xFC:
    case 0xFD:
    case 0xFE:
    case 0xFF:
    case 0x101:
    case 0x102:
    case 0x103:
    case 0x104: // relaxed trunc
        return simple(op, { v }, { v });
    default:
        return simple(op, { v, v }, { v });
    }
}

bool Compiler::prefixed_fe(std::uint32_t code)
{
    ValType const i32 = ValType::i32(), i64 = ValType::i64();
    Op const op = op_for(0xFE, code);
    if (op == Op::Count)
        return malformed("illegal opcode 0xfe " + std::to_string(code));
    if (code == 0x03) { // atomic.fence
        std::uint8_t const zero = m_r.byte();
        if (!check())
            return false;
        if (zero != 0)
            return malformed("malformed atomic.fence");
        emit(op);
        return true;
    }
    // Width (log2 bytes) and value type of each.
    std::uint8_t natural = 0;
    ValType t = i32;
    enum class Shape { Notify, Wait32, Wait64, Load, Store, Rmw, Cmpxchg } shape {};
    if (code == 0x00) {
        natural = 2;
        shape = Shape::Notify;
    } else if (code == 0x01) {
        natural = 2;
        shape = Shape::Wait32;
    } else if (code == 0x02) {
        natural = 3;
        shape = Shape::Wait64;
    } else if (code >= 0x10 && code <= 0x16) {
        static std::uint8_t const widths[] = { 2, 3, 0, 1, 0, 1, 2 };
        static bool const wide[] = { false, true, false, false, true, true, true };
        natural = widths[code - 0x10];
        t = wide[code - 0x10] ? i64 : i32;
        shape = Shape::Load;
    } else if (code >= 0x17 && code <= 0x1D) {
        static std::uint8_t const widths[] = { 2, 3, 0, 1, 0, 1, 2 };
        static bool const wide[] = { false, true, false, false, true, true, true };
        natural = widths[code - 0x17];
        t = wide[code - 0x17] ? i64 : i32;
        shape = Shape::Store;
    } else if (code >= 0x1E && code <= 0x4E) {
        static std::uint8_t const widths[] = { 2, 3, 0, 1, 0, 1, 2 };
        static bool const wide[] = { false, true, false, false, true, true, true };
        std::uint32_t const k = (code - 0x1E) % 7;
        natural = widths[k];
        t = wide[k] ? i64 : i32;
        shape = code >= 0x48 ? Shape::Cmpxchg : Shape::Rmw;
    } else {
        return malformed("illegal opcode 0xfe " + std::to_string(code));
    }
    std::uint32_t memory = 0;
    std::uint64_t offset = 0;
    if (!memarg(natural, memory, offset, true))
        return false;
    ValType const at = addr_type(memory);
    switch (shape) {
    case Shape::Notify:
        if (!pop(i32) || !pop(at))
            return false;
        t = i32;
        break;
    case Shape::Wait32:
        if (!pop(i64) || !pop(i32) || !pop(at))
            return false;
        t = i32;
        break;
    case Shape::Wait64:
        if (!pop(i64) || !pop(i64) || !pop(at))
            return false;
        t = i32;
        break;
    case Shape::Load:
        if (!pop(at))
            return false;
        break;
    case Shape::Store:
        if (!pop(ValType(t)) || !pop(at))
            return false;
        break;
    case Shape::Rmw:
        if (!pop(ValType(t)) || !pop(at))
            return false;
        break;
    case Shape::Cmpxchg:
        if (!pop(ValType(t)) || !pop(ValType(t)) || !pop(at))
            return false;
        break;
    }
    emit(op);
    word(memory);
    word64(offset);
    if (shape != Shape::Store)
        push(t);
    return true;
}

} // namespace

bool compile_body(BodyInput const& input, Code& out, CompileError& error)
{
    Reader reader(input.body, input.body_offset);
    Compiler compiler(input.module, input.features, reader, out, error, false);
    if (!compiler.function(input.function_index) || !error.message.empty())
        return false;
    return true;
}

bool compile_const(Module const& module, Features const& features, Reader& reader, ValType expected, std::uint32_t globals_visible, ConstExpr& out, CompileError& error)
{
    auto code = std::make_shared<Code>();
    Compiler compiler(module, features, reader, *code, error, true);
    if (!compiler.constant_expression(expected, globals_visible, out) || !error.message.empty())
        return false;
    out.code = std::move(code);
    return true;
}

} // namespace sashfold::wasm
