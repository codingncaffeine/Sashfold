#include "js/jit/Baseline.h"

#include "js/Bytecode.h"
#include "js/Feedback.h"
#include "js/Object.h"
#include "js/jit/AssemblerX64.h"

#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <type_traits>
#include <vector>

namespace sashfold::js::jit {

static_assert(std::is_standard_layout_v<Code>, "machine code reads a Code's instructions and table by offset");

namespace {

// The code's registers for its whole run (callee-saved, so the calls out
// keep them): the interpreter, the frame, the number tag (an int32 is a
// value at or above it, unsigned, and boxing one is an or with it), the
// frame's registers and the operand stack's top. The top is the code's own
// between call outs: written to the frame before each, read back after.
constexpr Reg interpreter_reg = Reg::rbx;
constexpr Reg frame_reg = Reg::r12;
constexpr Reg tag_reg = Reg::r13;
constexpr Reg registers_reg = Reg::r14;
constexpr Reg top_reg = Reg::r15;
// Where the next frame goes (Frame**): the first of the three words the
// prologue makes under rbp and the five registers it saves. The second is
// this run's token (the code's own calls, Frame::native_token); the third
// keeps the stack aligned.
constexpr std::int32_t next_slot = -48;
constexpr std::int32_t token_slot = -56;
constexpr std::int32_t frame_words = 24;
// What the five saved registers take under rbp: where the stack pointer
// stands before they are popped.
constexpr std::int32_t saved_under_rbp = 40;

// The calling convention: where the first four arguments go, and the room
// a callee may use above its return address (Win64's shadow space, under
// the slot above). The code keeps to registers both conventions let a
// callee clobber (rax, rcx, rdx, r8, r9) besides the ones it saves.
#if defined(_WIN32)
constexpr Reg arg0 = Reg::rcx;
constexpr Reg arg1 = Reg::rdx;
constexpr Reg arg2 = Reg::r8;
constexpr Reg arg3 = Reg::r9;
constexpr std::int32_t shadow_space = 32;
constexpr bool describes_frames = true;
#else
constexpr Reg arg0 = Reg::rdi;
constexpr Reg arg1 = Reg::rsi;
constexpr Reg arg2 = Reg::rdx;
constexpr Reg arg3 = Reg::rcx;
constexpr std::int32_t shadow_space = 0;
constexpr bool describes_frames = false;
#endif

// The operand `below` values under the top (0: the top itself).
Mem operand(std::uint32_t below)
{
    return Mem::at(top_reg, -8 * static_cast<std::int32_t>(below + 1));
}

Cond inverse(Cond condition)
{
    return static_cast<Cond>(static_cast<std::uint8_t>(condition) ^ 1);
}

// An immediate a page cannot choose more than sixteen bits of: wider
// numbers are loaded from the block's pools (§7, no page-chosen constant in
// executable bytes).
bool small(std::int32_t value)
{
    return value >= -0x8000 && value <= 0xFFFF;
}

class Writer {
public:
    Writer(CodeBlock const& block, FeedbackVector* feedback, Layout const& layout, Helpers const& helpers, CodeSpace& space)
        : m_block(block)
        , m_feedback(feedback)
        , m_layout(layout)
        , m_helpers(helpers)
        , m_space(space)
        , m_count(static_cast<std::uint32_t>(block.code.size()))
    {
        m_dispatch = a.label();
        m_exit = a.label();
        m_outside = a.label();
        m_table = a.label();
        m_step = a.label();
        m_global = a.label();
        m_named = a.label();
        m_keyed = a.label();
        m_keyed_store = a.label();
        m_call = a.label();
        m_ret = a.label();
        m_left = a.label();
        m_step_stub = a.label();
        m_enter = a.label();
        m_leave = a.label();
        m_native_entry = a.label();
        m_call_entry = a.label();
        m_named_lookup = a.label();
        m_global_lookup = a.label();
        m_own_dictionary = a.label();
        m_own_shared = a.label();
        m_lookup_hit = a.label();
        m_lookup_fail = a.label();
        // A block's code is some tens of bytes an instruction, and three
        // labels or fewer: room for that, taken once.
        a.reserve(static_cast<std::size_t>(m_count) * 64 + 512, static_cast<std::size_t>(m_count) * 3 + 16);
        m_at.resize(m_count);
        for (Label& label : m_at)
            label = a.label();
    }

    [[maybe_unused]] std::unique_ptr<Code> write(); // x86-64 only (AArch64: BaselineA64.cpp)

private:
    struct Cold {
        Label label;
        std::uint32_t pc = 0;
    };

    // The instruction at `pc` run by the interpreter's handler, through the
    // block's step stub; on after it only when the frame goes on.
    void call_step(std::uint32_t pc);
    // The step's one copy in the block: the pc and the top written to the
    // frame, the step called, the top read back, back to the caller when
    // the frame goes on, out (or to another frame) with any other status.
    void step_stub();
    // A path out of line to the step for the instruction at `pc`, taken
    // when a template's fast path does not apply — before the template has
    // changed anything, so the handler runs the instruction whole.
    Label cold(std::uint32_t pc)
    {
        Label const label = a.label();
        m_cold.push_back(Cold { label, pc });
        return label;
    }
    void push(Reg value)
    {
        a.mov(Mem::at(top_reg), value);
        a.add(top_reg, 8);
    }
    Mem reg(std::uint32_t index) const { return Mem::at(registers_reg, 8 * static_cast<std::int32_t>(index)); }
    // A place in the block's data that holds `function`'s address, for a
    // call through it: one place a function, written after the code.
    template<typename Function>
    Label address_of(Function function)
    {
        auto const address = reinterpret_cast<std::uint64_t>(function);
        for (auto const& [label, held] : m_addresses) {
            if (held == address)
                return label;
        }
        Label const label = a.label();
        m_addresses.emplace_back(label, address);
        return label;
    }
    // The frame's top written back, for a call that may collect.
    void sync_top() { a.mov(Mem::at(frame_reg, m_layout.frame_stack_top), top_reg); }
    // The template for the instruction at `pc`; false when it has none.
    bool instruction(std::uint32_t pc);
    bool binary(std::uint32_t pc, Instruction const&);
    bool unary(std::uint32_t pc, Instruction const&);
    bool truth_jump(std::uint32_t pc, Instruction const&, bool jump_if_true, bool pop);
    // ToBoolean of a `value` that is neither a boolean nor an int32: to
    // `falsy` for null, undefined, a zero and a NaN, to `truthy` for any
    // other double and for an object (but the one that stands for
    // undefined), to `miss` for the rest. rdx and two xmm registers are used.
    void other_truth(Reg value, Label truthy, Label falsy, Label miss);
    // A Binary whose operands are not two int32s, from `entry`: both read
    // again from the stack, arithmetic and comparisons done in doubles when
    // both are numbers, an equality answered for the plain kinds of other
    // operands, anything else to `miss`. It ends by going on at the next
    // instruction (falling into it when written `in_line`), or where a
    // conditional jump that follows the comparison goes.
    void numbers_path(std::uint32_t pc, Instruction const&, Label entry, Label miss, std::uint8_t const* seen, bool in_line);
    // `value` (kept) as a double in `into`: an int32 converted, a double's
    // bits decoded, anything else to `miss`; the kind met recorded in the
    // site's operand feedback (`seen`, when the site has any). rdx is used.
    void load_number(Reg value, Xmm into, std::uint8_t const* seen, Label miss);
    // The double in `value` as a value in rax, as Value::number makes one:
    // an int32 when it is integral, in range and not −0, else the double,
    // its NaN the canonical one. `scratch` and rdx are used.
    void box_number(Xmm value, Xmm scratch);
    // `object` (a value) an object of the one shape its site has seen, the
    // property an own data property of a shared shape — T0's hit test —
    // else to `miss`; on a hit the interpreter's count of them moved, rdx
    // the slot and `object` the object's slots.
    void property_hit(Reg object, PropertySite const&, Label miss);
    // `value` an object, else to `miss`; `scratch` is used.
    void require_object(Reg value, Reg scratch, Label miss);
    // The binding `hops` environments out from the frame's innermost, at
    // `slot`, reached as T0's scoped_binding reaches it: rcx the start of
    // the environment's bindings on the way on, a missing environment or
    // slot to `miss` (the step reports the engine's fault).
    void scoped_binding(std::uint32_t hops, std::uint32_t slot, Label miss);
    // A Call whose site has called one function of numbers alone (Math.floor,
    // Math.imul: Function::number_unary, number_binary), written out: the
    // callee still such a function with the same kernel and the arguments
    // numbers, the kernel called (or, for a square root and an integer
    // product, computed here) and its answer put in place of the call's
    // operands — what Interpreter::Impl::call_out does for such a call.
    // Anything else to `other`. False, with nothing written, when the site
    // has seen no such callee or the call is not of the kernel's shape.
    bool number_call(Instruction const&, Label other);
    // A Call whose site has called one built-in with a common case of its
    // own (Function::quick) and gives it as many arguments as that takes:
    // the callee still a function with that common case, which is called
    // with the receiver and the arguments where they lie and writes its
    // answer in place of the call's operands. Its refusal, and anything
    // else, to `other` with nothing changed.
    bool quick_call(Instruction const&, Label other);
    // The block's two lookup routines, written once after its instructions
    // when one of them uses them; each is called with a plain call and
    // calls nothing itself. They answer what T0's data_hit and global_hit
    // answer, by the same tests, for the sites they take: rax the value's
    // bits, or zero when the site's answer is not one they read (the
    // helper, then the step, decide then). rdx and r9 to r11 are used.
    //
    // The named one — rax the base, rcx the site, r8 the name: a site of
    // one shape or of several, whose answer for the object's shape is its
    // own data property (in a dictionary too: the place the answer names
    // still holding the key, the slot and a data property), a property of
    // a prototype or one no link has (the heap's prototype epoch standing
    // where the answer was made, the object no dictionary), or an array's
    // length.
    // The global one — rcx the site, r8 the name: a site of one answer, a
    // script's let or const (initialized, no import) or the global
    // object's own data property (the realm's scripts having declared
    // nothing since).
    void lookup_routines();
    // rax a value that is no description waiting to be made (a lazy
    // property's mark), else to `fail`; r10 is used.
    void require_made(Label fail);
    // A bit of a site's feedback set as T0 sets it, unless it already was
    // when the code was written (bits are only ever added).
    void record(std::uint8_t const* byte, std::uint8_t bit);

    AssemblerX64 a;
    CodeBlock const& m_block;
    FeedbackVector* m_feedback;
    Layout const& m_layout;
    Helpers const& m_helpers;
    CodeSpace& m_space;
    std::uint32_t m_count;
    std::vector<Label> m_at;
    std::vector<Cold> m_cold;
    std::vector<std::pair<Label, std::uint64_t>> m_addresses;
    // A template's second path, written after every instruction's first:
    // kept out of the way of the code that runs when operands are the
    // common kind, and far cheaper than the step when they are not.
    std::vector<std::function<void()>> m_warm;
    Label m_dispatch;
    Label m_exit;
    Label m_outside;
    Label m_table;
    Label m_step;
    Label m_global;
    Label m_named;
    Label m_keyed;
    Label m_keyed_store;
    Label m_call;
    Label m_ret;
    Label m_left; // a step's status other than Stepped: a switch made here, or out
    Label m_step_stub;
    Label m_enter;
    Label m_leave;
    Label m_native_entry;
    Label m_call_entry;
    Label m_named_lookup;
    Label m_global_lookup;
    Label m_own_dictionary; // inside the named routine: rax the object, rdx its shape, r9 the answer, r8 the name
    Label m_own_shared; // … of a shared shape
    Label m_lookup_hit;
    Label m_lookup_fail;
    bool m_uses_lookups = false;
    // The code's own calls (Code::native_entry): the engine's layout and
    // both helpers given.
    // The code's own frame push and pop (Code::call_entry): the engine's
    // layout given, on top of its own calls.
    bool pushes() const { return native_calls() && m_layout.pushes && m_layout.self != nullptr; }
    // Whether this block is a function's body that other code may enter
    // at its call entry, and that entry (written after the instructions).
    bool has_call_entry() const;
    void call_entry();
    bool native_calls() const { return m_layout.native_calls && m_layout.activation_serial != nullptr && m_helpers.enter != nullptr && m_helpers.leave != nullptr; }
    std::uint32_t m_stub_prologue = 0;
    std::uint32_t m_inline = 0;
};

void Writer::call_step(std::uint32_t pc)
{
    a.mov32(Reg::rax, pc);
    a.call_to(m_step_stub);
}

void Writer::step_stub()
{
    // Entered by a call with the pc in eax: its own frame (the return
    // address and the alignment, Win64's shadow space under them), so it
    // is a function of its own to an unwinder, its prologue the one sub.
    a.bind(m_step_stub);
    a.sub(Reg::rsp, 8 + shadow_space);
    m_stub_prologue = static_cast<std::uint32_t>(a.size() - a.offset_of(m_step_stub));
    a.mov32(Mem::at(frame_reg, m_layout.frame_pc), Reg::rax);
    a.mov(Mem::at(frame_reg, m_layout.frame_stack_top), top_reg);
    a.mov(arg0, interpreter_reg);
    a.mov(arg1, frame_reg);
    a.mov(arg2, Mem::at(Reg::rbp, next_slot));
    a.call(m_step);
    a.mov(top_reg, Mem::at(frame_reg, m_layout.frame_stack_top));
    a.cmp32(Reg::rax, static_cast<std::int32_t>(RunStatus::Stepped));
    Label const leave = a.label();
    a.j(Cond::NotEqual, leave);
    a.add(Reg::rsp, 8 + shadow_space);
    a.ret();
    // Any other status: the stub's frame and its return let go of, and on
    // as the block's own code would go.
    a.bind(leave);
    a.add(Reg::rsp, 16 + shadow_space);
    a.jmp(m_left);
}

void Writer::record(std::uint8_t const* byte, std::uint8_t bit)
{
    if ((*byte & bit) != 0)
        return;
    Label const done = a.label();
    a.mov_imm64(Reg::rdx, reinterpret_cast<std::uint64_t>(byte));
    a.test8(Mem::at(Reg::rdx), bit);
    a.j(Cond::NotEqual, done);
    a.or8(Mem::at(Reg::rdx), bit);
    a.bind(done);
}

void Writer::scoped_binding(std::uint32_t hops, std::uint32_t slot, Label miss)
{
    a.mov(Reg::rax, Mem::at(frame_reg, m_layout.frame_envs_base));
    a.mov32(Reg::rcx, Mem::at(frame_reg, m_layout.frame_envs_size));
    a.mov(Reg::rax, Mem::at_index(Reg::rax, Reg::rcx, 8, -8));
    for (std::uint32_t i = 0; i < hops; ++i) {
        a.test(Reg::rax, Reg::rax);
        a.j(Cond::Equal, miss);
        a.mov(Reg::rax, Mem::at(Reg::rax, m_layout.env_outer));
    }
    a.test(Reg::rax, Reg::rax);
    a.j(Cond::Equal, miss);
    a.mov(Reg::rcx, Mem::at(Reg::rax, m_layout.env_bindings_begin));
    a.mov(Reg::rdx, Mem::at(Reg::rax, m_layout.env_bindings_end));
    a.sub(Reg::rdx, Reg::rcx);
    a.cmp(Reg::rdx, static_cast<std::int32_t>((slot + 1) * static_cast<std::uint32_t>(m_layout.binding_size)));
    a.j(Cond::Below, miss);
}

bool Writer::number_call(Instruction const& ins, Label other)
{
    if (!m_layout.kernels || ins.site == no_site || m_feedback == nullptr)
        return false;
    CallSite const& site = m_feedback->call(ins.site);
    if (site.many || site.target == nullptr || site.target->class_id() != Object::Class::Function)
        return false;
    auto const& function = *static_cast<Function const*>(site.target);
    // The shapes call_out answers: one argument for a function of one
    // number, two for a function of two that is not also one of one.
    std::uint32_t const argc = ins.a;
    Function::NumberUnary const of_one = argc == 1 ? function.number_unary() : nullptr;
    Function::NumberBinary const of_two = argc == 2 && function.number_unary() == nullptr ? function.number_binary() : nullptr;
    if (of_one == nullptr && of_two == nullptr)
        return false;
    Mem const callee = operand(argc + 1);
    a.mov(Reg::rax, callee);
    require_object(Reg::rax, Reg::rcx, other);
    a.cmp8(Mem::at(Reg::rax, m_layout.object_class), m_layout.class_function);
    a.j(Cond::NotEqual, other);
    Label const store = a.label();
    if (of_one != nullptr) {
        a.mov_imm64(Reg::rcx, reinterpret_cast<std::uint64_t>(of_one));
        a.cmp(Reg::rcx, Mem::at(Reg::rax, m_layout.function_number_unary));
        a.j(Cond::NotEqual, other);
        a.mov(Reg::rax, operand(0));
        load_number(Reg::rax, Xmm::xmm0, nullptr, other);
        if (of_one == m_layout.kernel_sqrt) {
            a.sqrtsd(Xmm::xmm0, Xmm::xmm0);
        } else {
            a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(of_one));
            a.call(Reg::rax);
        }
    } else {
        a.mov_imm64(Reg::rcx, reinterpret_cast<std::uint64_t>(of_two));
        a.cmp(Reg::rcx, Mem::at(Reg::rax, m_layout.function_number_binary));
        a.j(Cond::NotEqual, other);
        a.mov(Reg::rcx, Mem::at(Reg::rax, m_layout.function_number_unary));
        a.test(Reg::rcx, Reg::rcx);
        a.j(Cond::NotEqual, other);
        Label const doubles = a.label();
        a.mov(Reg::rax, operand(1));
        a.mov(Reg::rcx, operand(0));
        if (of_two == m_layout.kernel_imul) {
            // Two int32s: the product's low 32 bits, an int32 whatever they are.
            a.cmp(Reg::rax, tag_reg);
            a.j(Cond::Below, doubles);
            a.cmp(Reg::rcx, tag_reg);
            a.j(Cond::Below, doubles);
            a.imul32(Reg::rax, Reg::rcx);
            a.or_(Reg::rax, tag_reg);
            a.jmp(store);
        }
        a.bind(doubles);
        load_number(Reg::rax, Xmm::xmm0, nullptr, other);
        load_number(Reg::rcx, Xmm::xmm1, nullptr, other);
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(of_two));
        a.call(Reg::rax);
    }
    box_number(Xmm::xmm0, Xmm::xmm1);
    a.bind(store);
    a.mov(callee, Reg::rax);
    a.sub(top_reg, 8 * static_cast<std::int32_t>(argc + 1));
    return true;
}

bool Writer::quick_call(Instruction const& ins, Label other)
{
    if (!m_layout.kernels || m_layout.function_quick == 0 || ins.site == no_site || m_feedback == nullptr)
        return false;
    CallSite const& site = m_feedback->call(ins.site);
    if (site.many || site.target == nullptr || site.target->class_id() != Object::Class::Function)
        return false;
    auto const& function = *static_cast<Function const*>(site.target);
    std::uint32_t const argc = ins.a;
    Function::Quick const quick = function.quick();
    if (quick == nullptr || argc != function.quick_arguments())
        return false;
    Mem const callee = operand(argc + 1);
    a.mov(Reg::rax, callee);
    require_object(Reg::rax, Reg::rcx, other);
    a.cmp8(Mem::at(Reg::rax, m_layout.object_class), m_layout.class_function);
    a.j(Cond::NotEqual, other);
    a.mov_imm64(Reg::r9, reinterpret_cast<std::uint64_t>(quick));
    a.cmp(Reg::r9, Mem::at(Reg::rax, m_layout.function_quick));
    a.j(Cond::NotEqual, other);
    a.lea(arg0, operand(argc));
    a.lea(arg1, callee);
    a.call(Reg::r9);
    a.movzx8(Reg::rax, Reg::rax);
    a.test32(Reg::rax, Reg::rax);
    a.j(Cond::Equal, other);
    a.sub(top_reg, 8 * static_cast<std::int32_t>(argc + 1));
    return true;
}

bool Writer::has_call_entry() const
{
    // A function's body, small enough for its registers to be set one by
    // one (a larger one is entered through the helper, as before).
    return pushes() && m_block.function != nullptr && m_block.register_count <= 48 && m_block.max_stack < 0x10000;
}

void Writer::call_entry()
{
    // Interpreter::Impl::enter_plain_call, written out for this block's
    // function (what that reads of the function's node and of its body is
    // known here): rax the function, ecx the arguments' count, rdx where
    // `this` lies with the arguments after it, r11 where to go when the
    // call is not made here. The caller's frame is the one running, its
    // pc and top written back. r8 to r10 are used, and rax, rcx, rdx and
    // r11 once what they held is stored.
    FunctionNode const& node = *m_block.function;
    auto const registers = static_cast<std::int32_t>(m_block.register_count);
    auto const slots = static_cast<std::int32_t>(m_block.register_count + m_block.max_stack + 1);
    auto const undefined = static_cast<std::int32_t>(Value::ValueUndefined);
    Label const decline = a.label();
    a.bind(decline);
    a.add(Reg::rsp, 8);
    a.jmp(Reg::r11);

    a.bind(m_call_entry);
    // The limits, each with one to spare; every sixty-fourth level the
    // long way, which looks at the native stack.
    a.mov_imm64(Reg::r8, reinterpret_cast<std::uint64_t>(m_layout.self));
    a.mov32(Reg::r9, Mem::at(Reg::r8, m_layout.self_call_depth));
    a.mov32(Reg::r10, Mem::at(Reg::r8, m_layout.self_call_depth_limit));
    a.cmp32(Reg::r9, Reg::r10);
    a.j(Cond::GreaterOrEqual, decline);
    a.and_(Reg::r9, 63);
    a.j(Cond::Equal, decline);
    a.cmp32(Mem::at(Reg::r8, m_layout.self_budget), 1);
    a.j(Cond::LessOrEqual, decline);
    // OrdinaryCallBindThis (§10.2.1.2) for sloppy code: an object as it
    // is, null and undefined the realm's global `this` (below); any other
    // value wants a wrapper, made the long way.
    bool const binds_this = !node.is_arrow;
    bool const sloppy_this = binds_this && !node.is_strict;
    if (sloppy_this) {
        Label const fine = a.label();
        a.mov(Reg::r8, Mem::at(Reg::rdx));
        a.mov(Reg::r9, Reg::r8);
        a.and_(Reg::r9, ~static_cast<std::int32_t>(Value::UndefinedTag));
        a.cmp(Reg::r9, static_cast<std::int32_t>(Value::ValueNull));
        a.j(Cond::Equal, fine);
        require_object(Reg::r8, Reg::r9, decline);
        a.bind(fine);
    }
    // The frame above the caller's, made before.
    a.mov(Reg::r10, Mem::at(frame_reg, m_layout.frame_above));
    a.test(Reg::r10, Reg::r10);
    a.j(Cond::Equal, decline);
    // Its values start above the caller's operand area (which the
    // caller's top has not passed) and fit under the stack's end.
    a.mov(Reg::r9, Mem::at(frame_reg, m_layout.frame_stack_base));
    a.mov32(Reg::r8, Mem::at(frame_reg, m_layout.frame_stack_capacity));
    a.lea(Reg::r9, Mem::at_index(Reg::r9, Reg::r8, 8));
    a.cmp(top_reg, Reg::r9);
    a.j(Cond::Above, decline);
    a.lea(Reg::r8, Mem::at(Reg::r9, 8 * slots));
    a.cmp(Reg::r8, Mem::at(interpreter_reg, m_layout.stacks_value_end));
    a.j(Cond::Above, decline);
    // The registers, undefined; the operand area above them, empty.
    a.mov(Mem::at(Reg::r10, m_layout.frame_registers), Reg::r9);
    a.mov32(Mem::at(Reg::r10, m_layout.frame_registers_count), static_cast<std::uint32_t>(registers));
    for (std::int32_t i = 0; i < registers; ++i)
        a.mov(Mem::at(Reg::r9, 8 * i), undefined);
    a.lea(Reg::r8, Mem::at(Reg::r9, 8 * registers));
    a.mov(Mem::at(Reg::r10, m_layout.frame_stack_base), Reg::r8);
    a.mov(Mem::at(Reg::r10, m_layout.frame_stack_top), Reg::r8);
    a.mov32(Mem::at(Reg::r10, m_layout.frame_stack_capacity), static_cast<std::uint32_t>(m_block.max_stack + 1));
    a.mov(Reg::r8, Mem::at(interpreter_reg, m_layout.stacks_value_end));
    a.mov(Mem::at(Reg::r10, m_layout.frame_stack_limit), Reg::r8);
    // Its environments: one, the function's scope, above the caller's.
    // (Nothing outside the frame has changed yet: a full stack still
    // leaves the call to the long way.)
    a.mov(Reg::r9, Mem::at(frame_reg, m_layout.frame_envs_base));
    a.mov32(Reg::r8, Mem::at(frame_reg, m_layout.frame_envs_size));
    a.lea(Reg::r9, Mem::at_index(Reg::r9, Reg::r8, 8));
    a.mov(Reg::r8, Mem::at(interpreter_reg, m_layout.stacks_env_end));
    a.cmp(Reg::r9, Reg::r8);
    a.j(Cond::AboveOrEqual, decline);
    a.mov(Mem::at(Reg::r10, m_layout.frame_envs_limit), Reg::r8);
    a.mov(Mem::at(Reg::r10, m_layout.frame_envs_base), Reg::r9);
    a.mov32(Mem::at(Reg::r10, m_layout.frame_envs_size), 1u);
    a.mov(Reg::r8, Mem::at(Reg::rax, m_layout.function_scope));
    a.mov(Mem::at(Reg::r9), Reg::r8);
    a.mov(Mem::at(Reg::r10, m_layout.frame_variable), Reg::r8);
    // The frame's state, every field (the slot holds what its last call left).
    a.mov(Mem::at(Reg::r10, m_layout.frame_function), Reg::rax);
    a.mov(Reg::r8, Mem::at(Reg::rax, m_layout.function_private));
    a.mov(Mem::at(Reg::r10, m_layout.frame_private), Reg::r8);
    a.mov_imm64(Reg::r8, reinterpret_cast<std::uint64_t>(&m_block));
    a.mov(Mem::at(Reg::r10, m_layout.frame_code), Reg::r8);
    a.mov_imm64(Reg::r8, reinterpret_cast<std::uint64_t>(node.program));
    a.mov(Mem::at(Reg::r10, m_layout.frame_program), Reg::r8);
    a.mov32(Mem::at(Reg::r10, m_layout.frame_pc), 0u);
    a.mov8(Mem::at(Reg::r10, m_layout.frame_strict), static_cast<std::uint8_t>(node.is_strict ? 1 : 0));
    a.lea(Reg::r8, Mem::at(Reg::rdx, 8));
    a.mov(Mem::at(Reg::r10, m_layout.frame_incoming_data), Reg::r8);
    a.mov(Mem::at(Reg::r10, m_layout.frame_incoming_size), Reg::rcx);
    if (binds_this) {
        a.mov(Reg::r8, Mem::at(Reg::rdx));
        a.mov(Mem::at(Reg::r10, m_layout.frame_this), Reg::r8);
    } else {
        a.mov(Mem::at(Reg::r10, m_layout.frame_this), undefined);
    }
    a.mov(Mem::at(Reg::r10, m_layout.frame_field_key), undefined);
    a.mov(Mem::at(Reg::r10, m_layout.frame_new_target), 0);
    a.mov(Mem::at(Reg::r10, m_layout.frame_function_env), 0);
    a.mov(Mem::at(Reg::r10, m_layout.frame_result), 0);
    a.mov8(Mem::at(Reg::r10, m_layout.frame_resume_kind), 0);
    a.mov(Mem::at(Reg::r10, m_layout.frame_resume_value), undefined);
    a.mov8(Mem::at(Reg::r10, m_layout.frame_resume_pending), 0);
    a.mov8(Mem::at(Reg::r10, m_layout.frame_result_is_iter_result), 0);
    a.mov(Reg::r8, Mem::at(Reg::r10, m_layout.frame_refs_begin));
    a.mov(Mem::at(Reg::r10, m_layout.frame_refs_end), Reg::r8);
    a.mov(Reg::r8, Mem::at(Reg::r10, m_layout.frame_builders_begin));
    a.mov(Mem::at(Reg::r10, m_layout.frame_builders_end), Reg::r8);
    a.mov8(Mem::at(Reg::r10, m_layout.frame_inlined), 1);
    a.mov(Reg::r8, Mem::at(Reg::rbp, token_slot));
    a.mov(Mem::at(Reg::r10, m_layout.frame_native_token), Reg::r8);
    // PrepareForOrdinaryCall (§10.2.1.1): the caller's realms kept, the
    // function's current for its script too.
    {
        Label const keep = a.label();
        a.mov_imm64(Reg::r8, reinterpret_cast<std::uint64_t>(m_layout.self));
        a.mov(Reg::r9, Mem::at(Reg::r8, m_layout.self_realm));
        a.mov(Mem::at(Reg::r10, m_layout.frame_caller_realm), Reg::r9);
        a.mov(Reg::rcx, Mem::at(Reg::r8, m_layout.self_script_realm));
        a.mov(Mem::at(Reg::r10, m_layout.frame_caller_script_realm), Reg::rcx);
        a.mov(Reg::rcx, Mem::at(Reg::rax, m_layout.function_realm));
        a.test(Reg::rcx, Reg::rcx);
        a.j(Cond::Equal, keep);
        a.mov(Reg::r9, Reg::rcx);
        a.bind(keep);
        a.mov(Mem::at(Reg::r8, m_layout.self_realm), Reg::r9);
        a.mov(Mem::at(Reg::r8, m_layout.self_script_realm), Reg::r9);
    }
    if (sloppy_this) {
        // Null or undefined: the realm's global `this` (its own, or the
        // global object).
        Label const bound = a.label();
        Label const have = a.label();
        a.mov(Reg::rcx, Mem::at(Reg::rdx));
        a.and_(Reg::rcx, ~static_cast<std::int32_t>(Value::UndefinedTag));
        a.cmp(Reg::rcx, static_cast<std::int32_t>(Value::ValueNull));
        a.j(Cond::NotEqual, bound);
        a.mov(Reg::rcx, Mem::at(Reg::r9, m_layout.realm_global_this));
        a.test(Reg::rcx, Reg::rcx);
        a.j(Cond::NotEqual, have);
        a.mov(Reg::rcx, Mem::at(Reg::r9, m_layout.realm_global));
        a.bind(have);
        a.mov(Mem::at(Reg::r10, m_layout.frame_this), Reg::rcx);
        a.bind(bound);
    }
    // The call counted, and the frame the one running.
    a.sub32(Mem::at(Reg::r8, m_layout.self_call_depth), -1);
    a.sub32(Mem::at(Reg::r8, m_layout.self_budget), 1);
    a.add(Mem::at(interpreter_reg, m_layout.stacks_depth), 1);
    a.mov(frame_reg, Reg::r10);
    a.mov(registers_reg, Mem::at(frame_reg, m_layout.frame_registers));
    a.mov(top_reg, Mem::at(frame_reg, m_layout.frame_stack_top));
    a.sub(Reg::rsp, 8 + shadow_space);
    a.jmp(m_at[0]);
}

void Writer::require_made(Label fail)
{
    // A mark has neither a number's tag nor the low bit, has the other
    // tag, and is above the few plain values that have it too.
    Label const made = a.label();
    a.lea(Reg::r10, Mem::at(tag_reg, 1));
    a.test(Reg::rax, Reg::r10);
    a.j(Cond::NotEqual, made);
    a.mov(Reg::r10, Reg::rax);
    a.and_(Reg::r10, static_cast<std::int32_t>(Value::OtherTag));
    a.j(Cond::Equal, made);
    a.cmp(Reg::rax, 0xf);
    a.j(Cond::Above, fail);
    a.bind(made);
}

void Writer::lookup_routines()
{
    constexpr auto entry_shape = static_cast<std::int32_t>(offsetof(PropertyEntry, shape));
    constexpr auto entry_other = static_cast<std::int32_t>(offsetof(PropertyEntry, other));
    constexpr auto entry_slot = static_cast<std::int32_t>(offsetof(PropertyEntry, slot));
    constexpr auto entry_stamp = static_cast<std::int32_t>(offsetof(PropertyEntry, stamp));
    constexpr auto entry_version = static_cast<std::int32_t>(offsetof(PropertyEntry, version));
    constexpr auto entry_kind = static_cast<std::int32_t>(offsetof(PropertyEntry, kind));
    constexpr auto site_more = static_cast<std::int32_t>(offsetof(PropertySite, more));
    constexpr auto site_state = static_cast<std::int32_t>(offsetof(PropertySite, state));
    constexpr auto site_count = static_cast<std::int32_t>(offsetof(PropertySite, count));
    static_assert(offsetof(PropertySite, first) == 0, "a site's one answer is read at the site's own address");
    auto const kind_is = [&](CacheKind kind, Label then) {
        a.cmp8(Mem::at(Reg::r9, entry_kind), static_cast<std::uint8_t>(kind));
        a.j(Cond::Equal, then);
    };
    // The heap's prototype epoch still the one the answer (r9) was made
    // under, else to the failure.
    auto const require_epoch = [&] {
        a.mov_imm64(Reg::r10, reinterpret_cast<std::uint64_t>(m_layout.prototype_epoch));
        a.mov32(Reg::r10, Mem::at(Reg::r10));
        a.mov32(Reg::r11, Mem::at(Reg::r9, entry_stamp));
        a.cmp32(Reg::r10, Reg::r11);
        a.j(Cond::NotEqual, m_lookup_fail);
    };
    Label const found = a.label();
    Label const several = a.label();
    Label const from_prototype = a.label();
    Label const absent = a.label();
    Label const length = a.label();
    Label const made = a.label();

    // ---- the named lookup
    a.bind(m_named_lookup);
    require_object(Reg::rax, Reg::rdx, m_lookup_fail);
    a.mov(Reg::rdx, Mem::at(Reg::rax, m_layout.object_shape));
    a.cmp8(Mem::at(Reg::rcx, site_state), PropertySite::Monomorphic);
    a.j(Cond::NotEqual, several);
    a.mov(Reg::r9, Reg::rcx);
    a.cmp(Reg::rdx, Mem::at(Reg::r9, entry_shape));
    a.j(Cond::Equal, found);
    a.jmp(m_lookup_fail);
    a.bind(several);
    a.cmp8(Mem::at(Reg::rcx, site_state), PropertySite::Polymorphic);
    a.j(Cond::NotEqual, m_lookup_fail);
    a.mov(Reg::r10, Mem::at(Reg::rcx, site_more));
    for (std::uint8_t i = 0; i < PropertySite::width; ++i) {
        // Only the answers the site counts are answers: what lies past
        // them is whatever an earlier one left.
        a.cmp8(Mem::at(Reg::rcx, site_count), i);
        a.j(Cond::BelowOrEqual, m_lookup_fail);
        a.lea(Reg::r9, Mem::at(Reg::r10, static_cast<std::int32_t>(i * sizeof(PropertyEntry))));
        a.cmp(Reg::rdx, Mem::at(Reg::r9, entry_shape));
        a.j(Cond::Equal, found);
    }
    a.jmp(m_lookup_fail);

    a.bind(found);
    kind_is(CacheKind::ProtoData, from_prototype);
    kind_is(CacheKind::ArrayLength, length);
    kind_is(CacheKind::Absent, absent);
    a.cmp8(Mem::at(Reg::r9, entry_kind), static_cast<std::uint8_t>(CacheKind::OwnData));
    a.j(Cond::NotEqual, m_lookup_fail);
    a.test8(Mem::at(Reg::rdx, m_layout.shape_flags), m_layout.shape_dictionary);
    a.j(Cond::Equal, m_own_shared);
    // A dictionary's own property (T0's own_holds): the place the answer
    // found it at still inside the table and still holding the key, the
    // slot and a data property.
    a.bind(m_own_dictionary);
    a.mov(Reg::r10, Mem::at(Reg::rdx, m_layout.shape_table));
    a.mov32(Reg::r11, Mem::at(Reg::r9, entry_version));
    a.lea(Reg::r11, Mem::at_index(Reg::r11, Reg::r11, 2));
    a.mov(Reg::rdx, Mem::at(Reg::r10, m_layout.table_entries_begin));
    a.lea(Reg::rdx, Mem::at_index(Reg::rdx, Reg::r11, 8));
    a.cmp(Reg::rdx, Mem::at(Reg::r10, m_layout.table_entries_end));
    a.j(Cond::AboveOrEqual, m_lookup_fail);
    a.cmp8(Mem::at(Reg::rdx, m_layout.entry_key_kind), m_layout.key_kind_atom);
    a.j(Cond::NotEqual, m_lookup_fail);
    a.cmp(Reg::r8, Mem::at(Reg::rdx, m_layout.entry_key_cell));
    a.j(Cond::NotEqual, m_lookup_fail);
    a.cmp8(Mem::at(Reg::rdx, m_layout.entry_accessor), 0);
    a.j(Cond::NotEqual, m_lookup_fail);
    a.mov32(Reg::r10, Mem::at(Reg::rdx, m_layout.entry_slot));
    a.mov32(Reg::r11, Mem::at(Reg::r9, entry_slot));
    a.cmp32(Reg::r10, Reg::r11);
    a.j(Cond::NotEqual, m_lookup_fail);
    a.bind(m_own_shared);
    a.mov32(Reg::r11, Mem::at(Reg::r9, entry_slot));
    a.mov(Reg::rax, Mem::at(Reg::rax, m_layout.object_slots));
    a.mov(Reg::rax, Mem::at_index(Reg::rax, Reg::r11, 8));
    a.bind(made);
    require_made(m_lookup_fail);
    a.bind(m_lookup_hit);
    a.add(Mem::at(interpreter_reg, m_layout.interpreter_ic_hits), 1);
    a.ret();
    a.bind(m_lookup_fail);
    a.mov32(Reg::rax, 0u);
    a.ret();

    // A prototype's property, and a property no link has: good while the
    // epoch stands; a dictionary receiver may have come by the key itself,
    // which the helper looks for.
    a.bind(from_prototype);
    a.test8(Mem::at(Reg::rdx, m_layout.shape_flags), m_layout.shape_dictionary);
    a.j(Cond::NotEqual, m_lookup_fail);
    require_epoch();
    a.mov(Reg::rax, Mem::at(Reg::r9, entry_other));
    a.mov32(Reg::r11, Mem::at(Reg::r9, entry_slot));
    a.mov(Reg::rax, Mem::at(Reg::rax, m_layout.object_slots));
    a.mov(Reg::rax, Mem::at_index(Reg::rax, Reg::r11, 8));
    a.jmp(made);
    a.bind(absent);
    a.test8(Mem::at(Reg::rdx, m_layout.shape_flags), m_layout.shape_dictionary);
    a.j(Cond::NotEqual, m_lookup_fail);
    require_epoch();
    a.mov32(Reg::rax, static_cast<std::uint32_t>(Value::ValueUndefined));
    a.jmp(m_lookup_hit);
    // An array's length, an int32 while it is in their range.
    a.bind(length);
    a.cmp8(Mem::at(Reg::rax, m_layout.object_class), m_layout.class_array);
    a.j(Cond::NotEqual, m_lookup_fail);
    a.mov32(Reg::rax, Mem::at(Reg::rax, m_layout.array_length));
    a.test32(Reg::rax, Reg::rax);
    a.j(Cond::Sign, m_lookup_fail);
    a.or_(Reg::rax, tag_reg);
    a.jmp(m_lookup_hit);

    // ---- the global lookup
    Label const lexical = a.label();
    a.bind(m_global_lookup);
    a.cmp8(Mem::at(Reg::rcx, site_state), PropertySite::Monomorphic);
    a.j(Cond::NotEqual, m_lookup_fail);
    a.mov_imm64(Reg::r10, reinterpret_cast<std::uint64_t>(m_layout.realm));
    a.mov(Reg::r10, Mem::at(Reg::r10));
    a.mov(Reg::rax, Mem::at(Reg::r10, m_layout.realm_global));
    a.mov(Reg::rdx, Mem::at(Reg::rax, m_layout.object_shape));
    a.mov(Reg::r9, Reg::rcx);
    a.cmp(Reg::rdx, Mem::at(Reg::r9, entry_shape));
    a.j(Cond::NotEqual, m_lookup_fail);
    kind_is(CacheKind::GlobalLexical, lexical);
    a.cmp8(Mem::at(Reg::r9, entry_kind), static_cast<std::uint8_t>(CacheKind::GlobalData));
    a.j(Cond::NotEqual, m_lookup_fail);
    a.mov32(Reg::r10, Mem::at(Reg::r10, m_layout.realm_lexical_generation));
    a.mov32(Reg::r11, Mem::at(Reg::r9, entry_stamp));
    a.cmp32(Reg::r10, Reg::r11);
    a.j(Cond::NotEqual, m_lookup_fail);
    a.test8(Mem::at(Reg::rdx, m_layout.shape_flags), m_layout.shape_dictionary);
    a.j(Cond::NotEqual, m_own_dictionary);
    a.jmp(m_own_shared);
    a.bind(lexical);
    a.mov(Reg::rax, Mem::at(Reg::r10, m_layout.realm_global_lexical));
    a.cmp(Reg::rax, Mem::at(Reg::r9, entry_other));
    a.j(Cond::NotEqual, m_lookup_fail);
    a.mov32(Reg::r11, Mem::at(Reg::r9, entry_slot));
    a.mov32(Reg::r10, static_cast<std::uint32_t>(m_layout.binding_size));
    a.imul32(Reg::r11, Reg::r10);
    a.mov(Reg::r10, Mem::at(Reg::rax, m_layout.env_bindings_begin));
    a.lea(Reg::r10, Mem::at_index(Reg::r10, Reg::r11, 1));
    a.cmp(Reg::r10, Mem::at(Reg::rax, m_layout.env_bindings_end));
    a.j(Cond::AboveOrEqual, m_lookup_fail);
    a.cmp8(Mem::at(Reg::r10, m_layout.binding_initialized), 0);
    a.j(Cond::Equal, m_lookup_fail);
    a.mov(Reg::rax, Mem::at(Reg::r10, m_layout.binding_import));
    a.test(Reg::rax, Reg::rax);
    a.j(Cond::NotEqual, m_lookup_fail);
    a.mov(Reg::rax, Mem::at(Reg::r10, m_layout.binding_value));
    a.test(Reg::rax, Reg::rax);
    a.j(Cond::NotEqual, m_lookup_hit);
    a.ret();
}

void Writer::require_object(Reg value, Reg scratch, Label miss)
{
    // A cell: no number tag, no other tag, not the empty value's zero.
    a.lea(scratch, Mem::at(tag_reg, static_cast<std::int32_t>(Value::OtherTag)));
    a.test(value, scratch);
    a.j(Cond::NotEqual, miss);
    a.test(value, value);
    a.j(Cond::Equal, miss);
    a.cmp8(Mem::at(value, m_layout.cell_kind), m_layout.kind_object);
    a.j(Cond::NotEqual, miss);
}

void Writer::property_hit(Reg object, PropertySite const& site, Label miss)
{
    constexpr auto first = static_cast<std::int32_t>(offsetof(PropertySite, first));
    require_object(object, Reg::rcx, miss);
    a.mov(Reg::rdx, Mem::at(object, m_layout.object_shape));
    a.mov_imm64(Reg::rcx, reinterpret_cast<std::uint64_t>(&site));
    a.cmp8(Mem::at(Reg::rcx, static_cast<std::int32_t>(offsetof(PropertySite, state))), PropertySite::Monomorphic);
    a.j(Cond::NotEqual, miss);
    a.cmp(Reg::rdx, Mem::at(Reg::rcx, first + static_cast<std::int32_t>(offsetof(PropertyEntry, shape))));
    a.j(Cond::NotEqual, miss);
    a.cmp8(Mem::at(Reg::rcx, first + static_cast<std::int32_t>(offsetof(PropertyEntry, kind))), static_cast<std::uint8_t>(CacheKind::OwnData));
    a.j(Cond::NotEqual, miss);
    a.test8(Mem::at(Reg::rdx, m_layout.shape_flags), m_layout.shape_dictionary);
    a.j(Cond::NotEqual, miss);
    a.add(Mem::at(interpreter_reg, m_layout.interpreter_ic_hits), 1);
    a.mov32(Reg::rdx, Mem::at(Reg::rcx, first + static_cast<std::int32_t>(offsetof(PropertyEntry, slot))));
    a.mov(object, Mem::at(object, m_layout.object_slots));
}

void Writer::load_number(Reg value, Xmm into, std::uint8_t const* seen, Label miss)
{
    Label const is_int = a.label();
    Label const done = a.label();
    a.cmp(value, tag_reg);
    a.j(Cond::AboveOrEqual, is_int);
    a.test(value, tag_reg);
    a.j(Cond::Equal, miss);
    if (seen != nullptr)
        record(seen, OperandDouble);
    // A double's bits are the value's less the encoding's offset, which is
    // the number tag added (the tag is −2^49).
    a.lea(Reg::rdx, Mem::at_index(value, tag_reg, 1));
    a.movq(into, Reg::rdx);
    a.jmp(done);
    a.bind(is_int);
    if (seen != nullptr)
        record(seen, OperandInt32);
    a.xorpd(into, into);
    a.cvtsi2sd(into, value);
    a.bind(done);
}

void Writer::box_number(Xmm value, Xmm scratch)
{
    Label const as_double = a.label();
    Label const as_int = a.label();
    Label const nan = a.label();
    Label const done = a.label();
    // Truncated and converted back, an integral double in the int32s'
    // range compares equal with itself (out of range and a NaN truncate
    // to the least int32, which only −2^31 itself equals).
    a.cvttsd2si(Reg::rax, value);
    a.xorpd(scratch, scratch);
    a.cvtsi2sd(scratch, Reg::rax);
    a.ucomisd(value, scratch);
    a.j(Cond::Parity, nan);
    a.j(Cond::NotEqual, as_double);
    a.test32(Reg::rax, Reg::rax);
    a.j(Cond::NotEqual, as_int);
    a.movq(Reg::rdx, value);
    a.test(Reg::rdx, Reg::rdx);
    a.j(Cond::NotEqual, as_double); // −0: zero with its sign bit
    a.bind(as_int);
    a.or_(Reg::rax, tag_reg);
    a.jmp(done);
    a.bind(nan);
    a.mov_imm64(Reg::rax, Value::CanonicalNaN + Value::DoubleEncodeOffset);
    a.jmp(done);
    a.bind(as_double);
    a.movq(Reg::rax, value);
    a.sub(Reg::rax, tag_reg);
    a.bind(done);
}

void Writer::numbers_path(std::uint32_t pc, Instruction const& ins, Label entry, Label miss, std::uint8_t const* seen, bool in_line)
{
    auto const op = static_cast<BinaryOp>(ins.a);
    bool const strict = op == BinaryOp::StrictEqual || op == BinaryOp::StrictNotEqual;
    bool const equality = strict || op == BinaryOp::Equal || op == BinaryOp::NotEqual;
    // An equality has an answer for operands that are not numbers too.
    Label const others = equality ? a.label() : miss;
    a.bind(entry);
    a.mov(Reg::rax, operand(1));
    a.mov(Reg::rcx, operand(0));
    load_number(Reg::rax, Xmm::xmm0, seen, others);
    load_number(Reg::rcx, Xmm::xmm1, seen, others);
    bool arithmetic = true;
    switch (op) {
    case BinaryOp::Add:
        a.addsd(Xmm::xmm0, Xmm::xmm1);
        break;
    case BinaryOp::Subtract:
        a.subsd(Xmm::xmm0, Xmm::xmm1);
        break;
    case BinaryOp::Multiply:
        a.mulsd(Xmm::xmm0, Xmm::xmm1);
        break;
    case BinaryOp::Divide:
        a.divsd(Xmm::xmm0, Xmm::xmm1);
        break;
    default:
        arithmetic = false;
        break;
    }
    if (arithmetic) {
        box_number(Xmm::xmm0, Xmm::xmm2);
        a.mov(operand(1), Reg::rax);
        a.sub(top_reg, 8);
        if (!in_line)
            a.jmp(m_at[pc + 1]);
        return;
    }
    // A comparison: to `yes` or to `no`. The unordered compare sets the
    // flags of an unsigned one, with the carry set too when either operand
    // is a NaN — so "above" and "above or equal" are false for a NaN, and
    // the two that read "less" compare the other way round.
    Label const yes = a.label();
    Label const no = a.label();
    switch (op) {
    case BinaryOp::Less:
        a.ucomisd(Xmm::xmm1, Xmm::xmm0);
        a.j(Cond::Above, yes);
        a.jmp(no);
        break;
    case BinaryOp::LessEqual:
        a.ucomisd(Xmm::xmm1, Xmm::xmm0);
        a.j(Cond::AboveOrEqual, yes);
        a.jmp(no);
        break;
    case BinaryOp::Greater:
        a.ucomisd(Xmm::xmm0, Xmm::xmm1);
        a.j(Cond::Above, yes);
        a.jmp(no);
        break;
    case BinaryOp::GreaterEqual:
        a.ucomisd(Xmm::xmm0, Xmm::xmm1);
        a.j(Cond::AboveOrEqual, yes);
        a.jmp(no);
        break;
    case BinaryOp::Equal:
    case BinaryOp::StrictEqual:
        a.ucomisd(Xmm::xmm0, Xmm::xmm1);
        a.j(Cond::Parity, no);
        a.j(Cond::Equal, yes);
        a.jmp(no);
        break;
    default: // NotEqual, StrictNotEqual
        a.ucomisd(Xmm::xmm0, Xmm::xmm1);
        a.j(Cond::Parity, yes);
        a.j(Cond::NotEqual, yes);
        a.jmp(no);
        break;
    }
    if (equality) {
        // At least one operand is not a number (rax and rcx still hold
        // them). Answered here when each is a number, an object, or one of
        // undefined, null, true and false: such a pair is equal when it is
        // the same value, and a strict comparison of two that differ is
        // false. A string, a symbol or a BigInt, which compare by content
        // or convert, is the step's; so is a loose comparison of two that
        // differ, but for the two cases a page writes all day: null with
        // undefined, and either with something that is neither (false,
        // unless it is the one object that stands for undefined).
        bool const negated = op == BinaryOp::NotEqual || op == BinaryOp::StrictNotEqual;
        Label const equal = negated ? no : yes;
        Label const unequal = negated ? yes : no;
        a.bind(others);
        // Two strings: equal when they are one string; unequal when both
        // are atoms (an atom is the one string of its contents) or their
        // lengths differ; what is left is compared by the step.
        Label const not_strings = a.label();
        auto const string = [&](Reg value) {
            a.lea(Reg::rdx, Mem::at(tag_reg, static_cast<std::int32_t>(Value::OtherTag)));
            a.test(value, Reg::rdx);
            a.j(Cond::NotEqual, not_strings);
            a.test(value, value);
            a.j(Cond::Equal, not_strings);
            a.cmp8(Mem::at(value, m_layout.cell_kind), m_layout.kind_string);
            a.j(Cond::NotEqual, not_strings);
        };
        string(Reg::rax);
        string(Reg::rcx);
        if (seen != nullptr)
            record(seen, OperandString);
        {
            Label const by_length = a.label();
            a.cmp(Reg::rax, Reg::rcx);
            a.j(Cond::Equal, equal);
            a.cmp8(Mem::at(Reg::rax, m_layout.string_atom), 0);
            a.j(Cond::Equal, by_length);
            a.cmp8(Mem::at(Reg::rcx, m_layout.string_atom), 0);
            a.j(Cond::NotEqual, unequal);
            a.bind(by_length);
            a.mov(Reg::rdx, Mem::at(Reg::rax, m_layout.string_length));
            a.cmp(Reg::rdx, Mem::at(Reg::rcx, m_layout.string_length));
            a.j(Cond::NotEqual, unequal);
            a.jmp(miss);
        }
        a.bind(not_strings);
        // A strict comparison of two that are not both strings is one of
        // identity for a string and a symbol as well as for an object.
        auto const simple = [&](Reg value) {
            Label const fine = a.label();
            a.lea(Reg::rdx, Mem::at(tag_reg, static_cast<std::int32_t>(Value::OtherTag)));
            a.test(value, Reg::rdx);
            a.j(Cond::NotEqual, fine); // not a cell
            a.test(value, value);
            a.j(Cond::Equal, miss);
            a.cmp8(Mem::at(value, m_layout.cell_kind), m_layout.kind_object);
            if (strict) {
                a.j(Cond::Equal, fine);
                a.cmp8(Mem::at(value, m_layout.cell_kind), m_layout.kind_string);
                a.j(Cond::Equal, fine);
                a.cmp8(Mem::at(value, m_layout.cell_kind), m_layout.kind_symbol);
            }
            a.j(Cond::NotEqual, miss);
            a.bind(fine);
        };
        simple(Reg::rax);
        simple(Reg::rcx);
        if (seen != nullptr)
            record(seen, OperandOther);
        a.cmp(Reg::rax, Reg::rcx);
        a.j(Cond::Equal, equal);
        if (strict) {
            a.jmp(unequal);
        } else {
            // null and undefined differ in the undefined tag alone.
            auto const nullish = [&](Reg value, Label is) {
                a.mov(Reg::rdx, value);
                a.and_(Reg::rdx, ~static_cast<std::int32_t>(Value::UndefinedTag));
                a.cmp(Reg::rdx, static_cast<std::int32_t>(Value::ValueNull));
                a.j(Cond::Equal, is);
            };
            // `other` beside a null or an undefined: equal when it is one
            // too, unequal when it is a number or a boolean, and an object
            // unequal unless it stands for undefined.
            auto const beside_nullish = [&](Reg other) {
                nullish(other, equal);
                a.lea(Reg::rdx, Mem::at(tag_reg, static_cast<std::int32_t>(Value::OtherTag)));
                a.test(other, Reg::rdx);
                a.j(Cond::NotEqual, unequal);
                a.cmp8(Mem::at(other, m_layout.object_html_dda), 0);
                a.j(Cond::NotEqual, miss);
                a.jmp(unequal);
            };
            Label const left_nullish = a.label();
            Label const right_nullish = a.label();
            nullish(Reg::rax, left_nullish);
            nullish(Reg::rcx, right_nullish);
            a.jmp(miss);
            a.bind(left_nullish);
            beside_nullish(Reg::rcx);
            a.bind(right_nullish);
            beside_nullish(Reg::rax);
        }
    }
    // The answer: taken at once by a conditional jump that follows (as the
    // int32 comparison's is), else a boolean.
    Instruction const* const next = pc + 2 < m_count ? &m_block.code[pc + 1] : nullptr;
    if (next != nullptr && (next->op == Opcode::JumpIfFalse || next->op == Opcode::JumpIfTrue) && next->a < m_count) {
        bool const jump_if_true = next->op == Opcode::JumpIfTrue;
        a.bind(yes);
        a.sub(top_reg, 16);
        a.jmp(jump_if_true ? m_at[next->a] : m_at[pc + 2]);
        a.bind(no);
        a.sub(top_reg, 16);
        a.jmp(jump_if_true ? m_at[pc + 2] : m_at[next->a]);
        return;
    }
    Label const store = a.label();
    a.bind(yes);
    a.mov32(Reg::rax, static_cast<std::uint32_t>(Value::ValueTrue));
    a.jmp(store);
    a.bind(no);
    a.mov32(Reg::rax, static_cast<std::uint32_t>(Value::ValueFalse));
    a.bind(store);
    a.mov(operand(1), Reg::rax);
    a.sub(top_reg, 8);
    a.jmp(m_at[pc + 1]);
}

bool Writer::binary(std::uint32_t pc, Instruction const& ins)
{
    auto const op = static_cast<BinaryOp>(ins.a);
    bool compare = true;
    bool integers_only = false;
    Cond condition = Cond::Equal;
    switch (op) {
    case BinaryOp::Less:
        condition = Cond::Less;
        break;
    case BinaryOp::LessEqual:
        condition = Cond::LessOrEqual;
        break;
    case BinaryOp::Greater:
        condition = Cond::Greater;
        break;
    case BinaryOp::GreaterEqual:
        condition = Cond::GreaterOrEqual;
        break;
    case BinaryOp::Equal:
    case BinaryOp::StrictEqual:
        condition = Cond::Equal;
        break;
    case BinaryOp::NotEqual:
    case BinaryOp::StrictNotEqual:
        condition = Cond::NotEqual;
        break;
    case BinaryOp::Add:
    case BinaryOp::Subtract:
    case BinaryOp::Multiply:
    case BinaryOp::Divide:
        compare = false;
        break;
    case BinaryOp::Remainder:
    case BinaryOp::BitwiseAnd:
    case BinaryOp::BitwiseOr:
    case BinaryOp::BitwiseXor:
    case BinaryOp::LeftShift:
    case BinaryOp::RightShift:
    case BinaryOp::UnsignedRightShift:
        compare = false;
        integers_only = true;
        break;
    default:
        return false;
    }
    if (pc + 1 >= m_count)
        return false;
    Label const miss = cold(pc);
    std::uint8_t const* const seen = ins.site != no_site && m_feedback != nullptr ? &m_feedback->operands(ins.site) : nullptr;
    // Operands that are not two int32s, and int32 arithmetic whose answer
    // is not one: the same operation on doubles, out of line (a division's
    // answer is seldom an int32, so it has that path alone, in line).
    Label const numbers = integers_only ? miss : a.label();
    if (op == BinaryOp::Divide) {
        numbers_path(pc, ins, numbers, miss, seen, true);
        return true;
    }
    if (!integers_only)
        m_warm.push_back([this, pc, &ins, numbers, miss, seen] { numbers_path(pc, ins, numbers, miss, seen, false); });
    a.mov(Reg::rax, operand(1));
    a.mov(Reg::rcx, operand(0));
    a.cmp(Reg::rax, tag_reg);
    a.j(Cond::Below, numbers);
    a.cmp(Reg::rcx, tag_reg);
    a.j(Cond::Below, numbers);
    if (seen != nullptr)
        record(seen, OperandInt32);
    if (compare) {
        // A comparison a conditional jump takes at once: the jump made
        // here, with no boolean between them (the operands popped first,
        // since the pop sets the flags). The jump's own code is still there
        // for an entry at it (after this one's step).
        if (Instruction const* const next = pc + 2 < m_count ? &m_block.code[pc + 1] : nullptr;
            next != nullptr && (next->op == Opcode::JumpIfFalse || next->op == Opcode::JumpIfTrue) && next->a < m_count) {
            a.sub(top_reg, 16);
            a.cmp32(Reg::rax, Reg::rcx);
            a.j(next->op == Opcode::JumpIfTrue ? condition : inverse(condition), m_at[next->a]);
            a.jmp(m_at[pc + 2]);
            return true;
        }
        a.cmp32(Reg::rax, Reg::rcx);
        a.set(condition, Reg::rax);
        a.movzx8(Reg::rax, Reg::rax);
        a.or_(Reg::rax, static_cast<std::int32_t>(Value::ValueFalse)); // false | 1 is true
        a.mov(operand(1), Reg::rax);
        a.sub(top_reg, 8);
        return true;
    }
    // int32 arithmetic as Interpreter::Impl::int32_binary does it: what is
    // not exactly an int32 (an overflow, a −0) is worked out in doubles,
    // from the operands as they still stand on the stack.
    switch (op) {
    case BinaryOp::Add:
        a.add32(Reg::rax, Reg::rcx);
        a.j(Cond::Overflow, numbers);
        break;
    case BinaryOp::Subtract:
        a.sub32(Reg::rax, Reg::rcx);
        a.j(Cond::Overflow, numbers);
        break;
    case BinaryOp::Multiply: {
        // A zero product with a negative factor is −0, a double.
        Label const done = a.label();
        a.mov32(Reg::rdx, Reg::rax);
        a.imul32(Reg::rax, Reg::rcx);
        a.j(Cond::Overflow, numbers);
        a.test32(Reg::rax, Reg::rax);
        a.j(Cond::NotEqual, done);
        a.or32(Reg::rdx, Reg::rcx);
        a.j(Cond::Sign, numbers);
        a.bind(done);
        break;
    }
    case BinaryOp::Remainder:
        // A non-negative dividend by a positive divisor; the rest (a zero
        // divisor's NaN, a negative dividend's −0) by the step.
        a.test32(Reg::rcx, Reg::rcx);
        a.j(Cond::LessOrEqual, miss);
        a.test32(Reg::rax, Reg::rax);
        a.j(Cond::Sign, miss);
        a.cdq();
        a.idiv32(Reg::rcx);
        a.mov32(Reg::rax, Reg::rdx);
        break;
    case BinaryOp::BitwiseAnd:
        a.and32(Reg::rax, Reg::rcx);
        break;
    case BinaryOp::BitwiseOr:
        a.or32(Reg::rax, Reg::rcx);
        break;
    case BinaryOp::BitwiseXor:
        a.xor32(Reg::rax, Reg::rcx);
        break;
    case BinaryOp::LeftShift:
        a.shl32_cl(Reg::rax); // the count masked to five bits, as §13.9.1 masks it
        break;
    case BinaryOp::RightShift:
        a.sar32_cl(Reg::rax);
        break;
    case BinaryOp::UnsignedRightShift: {
        // The answer is a uint32: one past the int32s (a negative number
        // shifted by nothing, as `x >>> 0` does) is a double, never an
        // int32 and never a NaN, so it is boxed as it is.
        Label const big = a.label();
        a.shr32_cl(Reg::rax);
        a.test32(Reg::rax, Reg::rax);
        a.j(Cond::Sign, big);
        m_warm.push_back([this, pc, big] {
            a.bind(big);
            a.xorpd(Xmm::xmm0, Xmm::xmm0);
            a.cvtsi2sd64(Xmm::xmm0, Reg::rax);
            a.movq(Reg::rax, Xmm::xmm0);
            a.sub(Reg::rax, tag_reg);
            a.mov(operand(1), Reg::rax);
            a.sub(top_reg, 8);
            a.jmp(m_at[pc + 1]);
        });
        break;
    }
    default:
        break;
    }
    // A 32-bit result leaves the register's upper half clear: the tag
    // makes it a value.
    a.or_(Reg::rax, tag_reg);
    a.mov(operand(1), Reg::rax);
    a.sub(top_reg, 8);
    return true;
}

void Writer::other_truth(Reg value, Label truthy, Label falsy, Label miss)
{
    // null and undefined, which differ in the undefined tag alone.
    a.mov(Reg::rdx, value);
    a.and_(Reg::rdx, ~static_cast<std::int32_t>(Value::UndefinedTag));
    a.cmp(Reg::rdx, static_cast<std::int32_t>(Value::ValueNull));
    a.j(Cond::Equal, falsy);
    // A double: false when it is zero (of either sign) or a NaN.
    Label const not_a_number = a.label();
    a.test(value, tag_reg);
    a.j(Cond::Equal, not_a_number);
    a.lea(Reg::rdx, Mem::at_index(value, tag_reg, 1));
    a.movq(Xmm::xmm0, Reg::rdx);
    a.xorpd(Xmm::xmm1, Xmm::xmm1);
    a.ucomisd(Xmm::xmm0, Xmm::xmm1);
    a.j(Cond::Parity, falsy);
    a.j(Cond::Equal, falsy);
    a.jmp(truthy);
    a.bind(not_a_number);
    // An object: true, but for the one that stands for undefined.
    require_object(value, Reg::rdx, miss);
    a.cmp8(Mem::at(value, m_layout.object_html_dda), 0);
    a.j(Cond::NotEqual, miss);
    a.jmp(truthy);
}

bool Writer::unary(std::uint32_t pc, Instruction const& ins)
{
    if (pc + 1 >= m_count)
        return false;
    switch (static_cast<UnaryOp>(ins.a)) {
    case UnaryOp::Not: {
        // ToBoolean as a conditional jump takes it, the answer turned round.
        Label const miss = cold(pc);
        Label const truthy = a.label();
        Label const falsy = a.label();
        Label const other = a.label();
        Label const done = a.label();
        a.mov(Reg::rax, operand(0));
        a.cmp(Reg::rax, static_cast<std::int32_t>(Value::ValueTrue));
        a.j(Cond::Equal, truthy);
        a.cmp(Reg::rax, static_cast<std::int32_t>(Value::ValueFalse));
        a.j(Cond::Equal, falsy);
        a.cmp(Reg::rax, tag_reg);
        a.j(Cond::Below, other);
        a.test32(Reg::rax, Reg::rax);
        a.j(Cond::Equal, falsy);
        a.bind(truthy);
        a.mov(operand(0), static_cast<std::int32_t>(Value::ValueFalse));
        a.jmp(done);
        a.bind(falsy);
        a.mov(operand(0), static_cast<std::int32_t>(Value::ValueTrue));
        a.bind(done);
        m_warm.push_back([this, other, truthy, falsy, miss] {
            a.bind(other);
            other_truth(Reg::rax, truthy, falsy, miss);
        });
        return true;
    }
    case UnaryOp::Minus: {
        // An int32 negated in place; zero (whose negative is −0), the least
        // int32 (whose negative is no int32) and a double through doubles;
        // a BigInt and anything to convert by the step.
        Label const miss = cold(pc);
        Label const doubles = a.label();
        a.mov(Reg::rax, operand(0));
        a.cmp(Reg::rax, tag_reg);
        a.j(Cond::Below, doubles);
        a.test32(Reg::rax, Reg::rax);
        a.j(Cond::Equal, doubles);
        a.neg32(Reg::rax);
        a.j(Cond::Overflow, doubles);
        a.or_(Reg::rax, tag_reg);
        a.mov(operand(0), Reg::rax);
        m_warm.push_back([this, pc, doubles, miss] {
            a.bind(doubles);
            a.mov(Reg::rax, operand(0));
            load_number(Reg::rax, Xmm::xmm0, nullptr, miss);
            a.mov_imm64(Reg::rdx, 0x8000000000000000ull);
            a.movq(Xmm::xmm1, Reg::rdx);
            a.xorpd(Xmm::xmm0, Xmm::xmm1);
            box_number(Xmm::xmm0, Xmm::xmm2);
            a.mov(operand(0), Reg::rax);
            a.jmp(m_at[pc + 1]);
        });
        return true;
    }
    default:
        return false;
    }
}

bool Writer::truth_jump(std::uint32_t pc, Instruction const& ins, bool jump_if_true, bool pop)
{
    if (ins.a >= m_count || pc + 1 >= m_count)
        return false;
    // ToBoolean of a boolean or an int32 here; of null, undefined, a double
    // and an object out of line; a string's and anything else's by the step.
    Label const miss = cold(pc);
    Label const truthy = a.label();
    Label const falsy = a.label();
    a.mov(Reg::rax, operand(0));
    a.cmp(Reg::rax, static_cast<std::int32_t>(Value::ValueTrue));
    a.j(Cond::Equal, truthy);
    a.cmp(Reg::rax, static_cast<std::int32_t>(Value::ValueFalse));
    a.j(Cond::Equal, falsy);
    Label const other = a.label();
    a.cmp(Reg::rax, tag_reg);
    a.j(Cond::Below, other);
    a.test32(Reg::rax, Reg::rax);
    a.j(Cond::Equal, falsy);
    a.jmp(truthy);
    m_warm.push_back([this, other, truthy, falsy, miss] {
        a.bind(other);
        other_truth(Reg::rax, truthy, falsy, miss);
    });
    // The side that jumps, then the side that goes on into the next
    // instruction's code.
    a.bind(jump_if_true ? truthy : falsy);
    if (pop)
        a.sub(top_reg, 8);
    a.jmp(m_at[ins.a]);
    a.bind(jump_if_true ? falsy : truthy);
    if (pop)
        a.sub(top_reg, 8);
    return true;
}

bool Writer::instruction(std::uint32_t pc)
{
    Instruction const& ins = m_block.code[pc];
    auto const push_bits = [&](std::uint64_t bits) {
        a.mov(Mem::at(top_reg), static_cast<std::int32_t>(bits));
        a.add(top_reg, 8);
    };
    switch (ins.op) {
    // ---- the stack
    case Opcode::PushUndefined:
        push_bits(Value::ValueUndefined);
        return true;
    case Opcode::PushNull:
        push_bits(Value::ValueNull);
        return true;
    case Opcode::PushTrue:
        push_bits(Value::ValueTrue);
        return true;
    case Opcode::PushFalse:
        push_bits(Value::ValueFalse);
        return true;
    case Opcode::PushEmpty:
        push_bits(Value::ValueEmpty);
        return true;
    case Opcode::PushInt:
        if (ins.a > 0x7FFFFFFFu)
            return false; // a double
        if (ins.a <= 0xFFFFu) {
            a.mov32(Reg::rax, ins.a);
        } else {
            a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(&ins.a));
            a.mov32(Reg::rax, Mem::at(Reg::rax));
        }
        a.or_(Reg::rax, tag_reg);
        push(Reg::rax);
        return true;
    case Opcode::PushConstant: {
        if (ins.a >= m_block.constants.size())
            return false;
        Value const& constant = m_block.constants[ins.a];
        if (constant.is_int32() && small(constant.as_int32())) {
            a.mov32(Reg::rax, static_cast<std::uint32_t>(constant.as_int32()));
            a.or_(Reg::rax, tag_reg);
        } else {
            a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(&constant));
            a.mov(Reg::rax, Mem::at(Reg::rax));
        }
        push(Reg::rax);
        return true;
    }
    case Opcode::Pop:
        a.sub(top_reg, 8);
        return true;
    case Opcode::Dup:
        a.mov(Reg::rax, operand(0));
        push(Reg::rax);
        return true;
    case Opcode::Over:
        a.mov(Reg::rax, operand(1));
        push(Reg::rax);
        return true;
    case Opcode::Swap:
        a.mov(Reg::rax, operand(0));
        a.mov(Reg::rcx, operand(1));
        a.mov(operand(0), Reg::rcx);
        a.mov(operand(1), Reg::rax);
        return true;
    case Opcode::LoadReg:
        if (ins.a >= m_block.register_count)
            return false;
        a.mov(Reg::rax, reg(ins.a));
        push(Reg::rax);
        return true;
    case Opcode::StoreReg:
        if (ins.a >= m_block.register_count)
            return false;
        a.mov(Reg::rax, operand(0));
        a.sub(top_reg, 8);
        a.mov(reg(ins.a), Reg::rax);
        return true;
    case Opcode::StoreRegKeep:
        if (ins.a >= m_block.register_count)
            return false;
        a.mov(Reg::rax, operand(0));
        a.mov(reg(ins.a), Reg::rax);
        return true;

    // ---- resolved bindings: the dead zone (the hole) by the step
    case Opcode::GetLocal: {
        if (ins.a >= m_block.register_count)
            return false;
        Label const miss = cold(pc);
        a.mov(Reg::rax, reg(ins.a));
        a.test(Reg::rax, Reg::rax);
        a.j(Cond::Equal, miss);
        push(Reg::rax);
        return true;
    }
    case Opcode::SetLocal: {
        if (ins.a >= m_block.register_count || (ins.flags & 1) != 0)
            return false; // a const's TypeError by the step
        Label const miss = cold(pc);
        a.mov(Reg::rax, reg(ins.a));
        a.test(Reg::rax, Reg::rax);
        a.j(Cond::Equal, miss);
        a.mov(Reg::rax, operand(0));
        a.mov(reg(ins.a), Reg::rax);
        return true;
    }

    case Opcode::GetScoped:
    case Opcode::SetScoped: {
        // A binding of an environment out from this one (a closure's): its
        // dead zone, and a const's or a function name's refusal, by the step.
        // (A module's import, flagged by the compiler, has its value in
        // another module's environment: the step's.)
        if (!m_layout.scopes || ins.a > 16 || ins.b >= (1u << 20) || (ins.op == Opcode::GetScoped && ins.flags != 0))
            return false;
        Label const miss = cold(pc);
        scoped_binding(ins.a, ins.b, miss);
        std::int32_t const at = static_cast<std::int32_t>(ins.b) * m_layout.binding_size;
        a.cmp8(Mem::at(Reg::rcx, at + m_layout.binding_initialized), 0);
        a.j(Cond::Equal, miss);
        if (ins.op == Opcode::GetScoped) {
            a.mov(Reg::rax, Mem::at(Reg::rcx, at + m_layout.binding_value));
            push(Reg::rax);
        } else {
            a.cmp8(Mem::at(Reg::rcx, at + m_layout.binding_mutable), 0);
            a.j(Cond::Equal, miss);
            a.mov(Reg::rax, operand(0));
            a.mov(Mem::at(Reg::rcx, at + m_layout.binding_value), Reg::rax);
        }
        return true;
    }
    case Opcode::LoadThis: {
        // The frame's own `this`; one kept in the function's environment,
        // and a derived constructor's before super(), by the step.
        Label const miss = cold(pc);
        a.mov(Reg::rax, Mem::at(frame_reg, m_layout.frame_function_env));
        a.test(Reg::rax, Reg::rax);
        a.j(Cond::NotEqual, miss);
        a.mov(Reg::rax, Mem::at(frame_reg, m_layout.frame_this));
        a.test(Reg::rax, Reg::rax);
        a.j(Cond::Equal, miss);
        push(Reg::rax);
        return true;
    }
    case Opcode::LoadArgument: {
        // The call's argument, or undefined past the last.
        if (!m_layout.arguments || ins.a >= (1u << 24))
            return false;
        Label const done = a.label();
        a.mov32(Reg::rax, static_cast<std::uint32_t>(Value::ValueUndefined));
        a.mov(Reg::rcx, Mem::at(frame_reg, m_layout.frame_incoming_size));
        a.cmp(Reg::rcx, static_cast<std::int32_t>(ins.a));
        a.j(Cond::BelowOrEqual, done);
        a.mov(Reg::rcx, Mem::at(frame_reg, m_layout.frame_incoming_data));
        a.mov(Reg::rax, Mem::at(Reg::rcx, 8 * static_cast<std::int32_t>(ins.a)));
        a.bind(done);
        push(Reg::rax);
        return true;
    }

    // ---- operators
    case Opcode::Binary:
        return binary(pc, ins);
    case Opcode::Unary:
        return unary(pc, ins);
    case Opcode::Inc:
    case Opcode::Dec: {
        Label const miss = cold(pc);
        a.mov(Reg::rax, operand(0));
        a.cmp(Reg::rax, tag_reg);
        a.j(Cond::Below, miss);
        if (ins.op == Opcode::Inc)
            a.add32(Reg::rax, 1);
        else
            a.sub32(Reg::rax, 1);
        a.j(Cond::Overflow, miss);
        a.or_(Reg::rax, tag_reg);
        a.mov(operand(0), Reg::rax);
        return true;
    }
    case Opcode::ToNumeric: {
        Label const miss = cold(pc);
        a.mov(Reg::rax, operand(0));
        a.test(Reg::rax, tag_reg); // a number is its own
        a.j(Cond::Equal, miss);
        return true;
    }

    // ---- control
    case Opcode::Jump:
        if (ins.a >= m_count)
            return false;
        a.jmp(m_at[ins.a]);
        return true;
    case Opcode::JumpIfTrue:
        return truth_jump(pc, ins, true, true);
    case Opcode::JumpIfFalse:
        return truth_jump(pc, ins, false, true);
    case Opcode::JumpIfTrueKeep:
        return truth_jump(pc, ins, true, false);
    case Opcode::JumpIfFalseKeep:
        return truth_jump(pc, ins, false, false);
    case Opcode::JumpIfNullish:
    case Opcode::JumpIfNotNullishKeep:
    case Opcode::JumpIfNotUndefined:
    case Opcode::JumpIfEmpty: {
        if (ins.a >= m_count)
            return false;
        a.mov(Reg::rax, operand(0));
        if (ins.op != Opcode::JumpIfNotNullishKeep)
            a.sub(top_reg, 8);
        if (ins.op == Opcode::JumpIfNullish || ins.op == Opcode::JumpIfNotNullishKeep) {
            // null and undefined differ in the undefined tag alone
            a.and_(Reg::rax, ~static_cast<std::int32_t>(Value::UndefinedTag));
            a.cmp(Reg::rax, static_cast<std::int32_t>(Value::ValueNull));
            a.j(ins.op == Opcode::JumpIfNullish ? Cond::Equal : Cond::NotEqual, m_at[ins.a]);
        } else if (ins.op == Opcode::JumpIfNotUndefined) {
            a.cmp(Reg::rax, static_cast<std::int32_t>(Value::ValueUndefined));
            a.j(Cond::NotEqual, m_at[ins.a]);
        } else {
            a.test(Reg::rax, Reg::rax);
            a.j(Cond::Equal, m_at[ins.a]);
        }
        return true;
    }
    case Opcode::Step: {
        // The interrupt budget: spent here while more than one is left;
        // the last one, and the interrupt it brings, by the step.
        if (m_layout.budget == nullptr)
            return false;
        Label const miss = cold(pc);
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(m_layout.budget));
        a.cmp32(Mem::at(Reg::rax), 1);
        a.j(Cond::LessOrEqual, miss);
        a.sub32(Mem::at(Reg::rax), 1);
        return true;
    }

    // ---- a plain array walked in place (GetIterator's flag: Empty where
    // the next method would be): its next element, an int32 place inside
    // its dense storage, not a hole. The walk's end, a hole, a real
    // iterator and a pattern's finished one by the step.
    case Opcode::ForOfNext:
    case Opcode::IteratorStep: {
        std::uint32_t const base = ins.op == Opcode::ForOfNext ? ins.b : ins.a;
        if (!m_layout.arrays || !m_layout.lookups || m_block.register_count < 3 || base > m_block.register_count - 3)
            return false;
        Label const miss = cold(pc);
        Label const placed = a.label();
        Label const begun = a.label();
        a.mov(Reg::rax, reg(base + 1));
        a.test(Reg::rax, Reg::rax);
        a.j(Cond::NotEqual, miss);
        // The place: an int32, or false before the walk's first step.
        a.mov(Reg::rcx, reg(base + 2));
        a.cmp(Reg::rcx, static_cast<std::int32_t>(Value::ValueFalse));
        a.j(Cond::NotEqual, begun);
        a.mov32(Reg::rcx, 0u);
        a.jmp(placed);
        a.bind(begun);
        a.cmp(Reg::rcx, tag_reg);
        a.j(Cond::Below, miss);
        a.mov32(Reg::rcx, Reg::rcx);
        a.bind(placed);
        a.mov(Reg::rax, reg(base));
        a.mov32(Reg::rdx, Mem::at(Reg::rax, m_layout.array_length));
        a.cmp32(Reg::rcx, Reg::rdx);
        a.j(Cond::AboveOrEqual, miss);
        a.mov32(Reg::rdx, Mem::at(Reg::rax, m_layout.array_size));
        a.cmp32(Reg::rcx, Reg::rdx);
        a.j(Cond::AboveOrEqual, miss);
        a.mov(Reg::rdx, Mem::at(Reg::rax, m_layout.array_data));
        a.mov(Reg::rax, Mem::at_index(Reg::rdx, Reg::rcx, 8));
        a.test(Reg::rax, Reg::rax);
        a.j(Cond::Equal, miss);
        a.add32(Reg::rcx, 1);
        a.j(Cond::Sign, miss);
        a.or_(Reg::rcx, tag_reg);
        a.mov(reg(base + 2), Reg::rcx);
        push(Reg::rax);
        return true;
    }

    case Opcode::IteratorClose: {
        // Nothing to close once the iterator is done (true in its third
        // register), nor for a plain array walked in place while array
        // iteration is as it was born; any other close by the step.
        if (m_block.register_count < 3 || ins.a > m_block.register_count - 3)
            return false;
        Label const miss = cold(pc);
        Label const done = a.label();
        a.mov(Reg::rax, reg(ins.a + 2));
        a.cmp(Reg::rax, static_cast<std::int32_t>(Value::ValueTrue));
        if (m_helpers.walk_pristine == nullptr) {
            a.j(Cond::NotEqual, miss);
            return true;
        }
        a.j(Cond::Equal, done);
        a.mov(Reg::rax, reg(ins.a + 1));
        a.test(Reg::rax, Reg::rax);
        a.j(Cond::NotEqual, miss);
        sync_top();
        a.mov(arg0, interpreter_reg);
        a.call(address_of(m_helpers.walk_pristine));
        a.test32(Reg::rax, Reg::rax);
        a.j(Cond::Equal, miss);
        a.bind(done);
        return true;
    }
    case Opcode::GetIterator: {
        // A for-of's or an array pattern's over a plain array: the array
        // stays as it is, with Empty where the next method would be. A
        // real iterator by the step.
        if ((ins.flags & 1) == 0 || m_helpers.plain_iteration == nullptr)
            return false;
        Label const miss = cold(pc);
        sync_top();
        a.mov(arg0, interpreter_reg);
        a.lea(arg1, operand(0));
        a.call(address_of(m_helpers.plain_iteration));
        a.test32(Reg::rax, Reg::rax);
        a.j(Cond::Equal, miss);
        push_bits(Value::ValueEmpty);
        return true;
    }

    // ---- literals: a new array or object from the helper, an element
    // pushed where the array has room, a property the object's shape has
    // been given before.
    case Opcode::NewArrayLiteral:
    case Opcode::NewObject: {
        auto const make = ins.op == Opcode::NewArrayLiteral ? m_helpers.new_array : m_helpers.new_object;
        if (make == nullptr || ins.a > 0xFFFFu)
            return false;
        sync_top();
        a.mov(arg0, interpreter_reg);
        a.mov32(arg1, ins.a);
        a.call(address_of(make));
        push(Reg::rax);
        return true;
    }
    case Opcode::ArrayPush: {
        // The literal's array (nothing else is pushed to this way) with
        // room left in its dense storage, which reaches its length.
        if (!m_layout.arrays || !m_layout.lookups || m_layout.array_capacity == 0)
            return false;
        Label const miss = cold(pc);
        a.mov(Reg::rax, operand(1));
        a.mov32(Reg::rcx, Mem::at(Reg::rax, m_layout.array_size));
        a.mov32(Reg::rdx, Mem::at(Reg::rax, m_layout.array_capacity));
        a.cmp32(Reg::rcx, Reg::rdx);
        a.j(Cond::AboveOrEqual, miss);
        a.mov32(Reg::rdx, Mem::at(Reg::rax, m_layout.array_length));
        a.cmp32(Reg::rcx, Reg::rdx);
        a.j(Cond::NotEqual, miss);
        a.mov(Reg::rdx, Mem::at(Reg::rax, m_layout.array_data));
        a.mov(Reg::r8, operand(0));
        a.mov(Mem::at_index(Reg::rdx, Reg::rcx, 8), Reg::r8);
        a.add32(Reg::rcx, 1);
        a.mov32(Mem::at(Reg::rax, m_layout.array_size), Reg::rcx);
        a.mov32(Mem::at(Reg::rax, m_layout.array_length), Reg::rcx);
        a.sub(top_reg, 8);
        return true;
    }
    case Opcode::DefinePropertyNamed: {
        if (m_helpers.define_named == nullptr || ins.a >= m_block.names.size())
            return false;
        Label const miss = cold(pc);
        a.mov(arg0, interpreter_reg);
        a.lea(arg1, operand(1));
        a.mov_imm64(arg2, reinterpret_cast<std::uint64_t>(m_block.names[ins.a]));
        a.call(address_of(m_helpers.define_named));
        a.test32(Reg::rax, Reg::rax);
        a.j(Cond::Equal, miss);
        a.sub(top_reg, 8);
        return true;
    }

    // ---- a template literal's steps: a string stays, a number is made
    // one by the helper, and two strings are joined by it.
    case Opcode::ToString: {
        if (m_helpers.number_to_string == nullptr)
            return false;
        Label const miss = cold(pc);
        Label const done = a.label();
        Label const other = a.label();
        a.mov(Reg::rax, operand(0));
        a.lea(Reg::rcx, Mem::at(tag_reg, static_cast<std::int32_t>(Value::OtherTag)));
        a.test(Reg::rax, Reg::rcx);
        a.j(Cond::NotEqual, other);
        a.test(Reg::rax, Reg::rax);
        a.j(Cond::Equal, miss);
        a.cmp8(Mem::at(Reg::rax, m_layout.cell_kind), m_layout.kind_string);
        a.j(Cond::Equal, done);
        a.jmp(miss);
        a.bind(other);
        sync_top();
        a.mov(arg0, interpreter_reg);
        a.lea(arg1, operand(0));
        a.call(address_of(m_helpers.number_to_string));
        a.test32(Reg::rax, Reg::rax);
        a.j(Cond::Equal, miss);
        a.bind(done);
        return true;
    }
    case Opcode::StringConcat: {
        if (m_helpers.concat == nullptr)
            return false;
        Label const miss = cold(pc);
        sync_top();
        a.mov(arg0, interpreter_reg);
        a.lea(arg1, operand(1));
        a.call(address_of(m_helpers.concat));
        a.test(Reg::rax, Reg::rax);
        a.j(Cond::Equal, miss);
        a.mov(operand(1), Reg::rax);
        a.sub(top_reg, 8);
        return true;
    }
    case Opcode::RequireObjectCoercible: {
        // Anything but null and undefined (which differ in the undefined
        // tag alone) passes; their TypeError by the step.
        Label const miss = cold(pc);
        a.mov(Reg::rax, operand(0));
        a.and_(Reg::rax, ~static_cast<std::int32_t>(Value::UndefinedTag));
        a.cmp(Reg::rax, static_cast<std::int32_t>(Value::ValueNull));
        a.j(Cond::Equal, miss);
        return true;
    }

    // ---- a call and a return, through the interpreter's own functions for
    // them (the step's way to them is long): a script callee's frame
    // switched to from here, any other callee called the C++ way, a throw
    // unwound.
    case Opcode::Call: {
        if (m_helpers.call == nullptr || pc + 1 >= m_count)
            return false;
        auto const through_helper = [this, pc, &ins] {
            Label const done = a.label();
            a.mov32(Mem::at(frame_reg, m_layout.frame_pc), pc + 1);
            a.mov(Mem::at(frame_reg, m_layout.frame_stack_top), top_reg);
            if (native_calls()) {
                // The code's own call: the callee's frame pushed by the
                // helper, then its block called with the processor's call
                // instruction, so that its Return comes back here by a
                // return the processor predicts. Whatever the helper does
                // not enter, the call helper below.
                Label const other = a.label();
                Label const no_code = a.label();
                Label const through_enter = a.label();
                Label const returned = a.label();
                auto const operands = static_cast<std::int32_t>(ins.a + 2);
                if (pushes()) {
                    // A function that has been entered this way before
                    // pushes its own frame: called at once, with what its
                    // entry wants (Code::call_entry).
                    a.mov(Reg::rax, operand(ins.a + 1));
                    require_object(Reg::rax, Reg::rcx, through_enter);
                    a.cmp8(Mem::at(Reg::rax, m_layout.object_class), m_layout.class_function);
                    a.j(Cond::NotEqual, through_enter);
                    a.mov(Reg::r8, Mem::at(Reg::rax, m_layout.function_entry));
                    a.test(Reg::r8, Reg::r8);
                    a.j(Cond::Equal, through_enter);
                    a.mov32(Reg::rcx, ins.a);
                    a.lea(Reg::rdx, operand(ins.a));
                    a.lea(Reg::r11, through_enter);
                    a.call(Reg::r8);
                    a.bind(returned);
                    a.mov(top_reg, Mem::at(frame_reg, m_layout.frame_stack_top));
                    a.mov(Mem::at(top_reg, -8 * operands), Reg::rax);
                    a.sub(top_reg, 8 * (operands - 1));
                    a.jmp(done);
                }
                a.bind(through_enter);
                a.mov(arg0, interpreter_reg);
                a.mov(arg1, frame_reg);
                a.mov_imm64(arg2, reinterpret_cast<std::uint64_t>(&ins));
                a.call(m_enter);
                a.test(Reg::rax, Reg::rax);
                a.j(Cond::Equal, other);
                a.mov(Reg::rdx, Mem::at(Reg::rax, m_layout.frame_code));
                a.mov(Reg::rdx, Mem::at(Reg::rdx, m_layout.block_code));
                a.test(Reg::rdx, Reg::rdx);
                a.j(Cond::Equal, no_code);
                a.mov(Reg::rdx, Mem::at(Reg::rdx, static_cast<std::int32_t>(offsetof(Code, native_entry))));
                a.test(Reg::rdx, Reg::rdx);
                a.j(Cond::Equal, no_code);
                a.mov(Reg::rcx, Mem::at(Reg::rbp, token_slot));
                a.mov(Mem::at(Reg::rax, m_layout.frame_native_token), Reg::rcx);
                a.mov(frame_reg, Reg::rax);
                a.mov(registers_reg, Mem::at(frame_reg, m_layout.frame_registers));
                a.mov(top_reg, Mem::at(frame_reg, m_layout.frame_stack_top));
                a.call(Reg::rdx);
                // Back: the frame and its registers this one's again (the
                // callee's Return saw to that), the result in rax, which
                // takes the place of the call's operands.
                if (pushes()) {
                    a.jmp(returned);
                } else {
                    a.mov(top_reg, Mem::at(frame_reg, m_layout.frame_stack_top));
                    a.mov(Mem::at(top_reg, -8 * operands), Reg::rax);
                    a.sub(top_reg, 8 * (operands - 1));
                    a.jmp(done);
                }
                // A callee whose block has no machine code: its frame is
                // pushed, and the run loop takes it up as after any switch.
                a.bind(no_code);
                a.mov(Reg::rcx, Mem::at(Reg::rbp, next_slot));
                a.mov(Mem::at(Reg::rcx), Reg::rax);
                a.mov32(Reg::rax, static_cast<std::uint32_t>(RunStatus::Switched));
                a.jmp(m_exit);
                a.bind(other);
            }
            a.mov(arg0, interpreter_reg);
            a.mov(arg1, frame_reg);
            a.mov(arg2, Mem::at(Reg::rbp, next_slot));
            a.mov_imm64(arg3, reinterpret_cast<std::uint64_t>(&ins));
            a.call(m_call);
            a.mov(top_reg, Mem::at(frame_reg, m_layout.frame_stack_top));
            a.cmp32(Reg::rax, static_cast<std::int32_t>(RunStatus::Stepped));
            a.j(Cond::NotEqual, m_left); // the callee's frame, or out
            a.cmp32(Mem::at(frame_reg, m_layout.frame_pc), static_cast<std::int32_t>(pc + 1));
            a.j(Cond::NotEqual, m_dispatch); // a handler caught the call's throw
            a.bind(done);
        };
        // A function of numbers the site has called, written out here; the
        // call itself out of line, for when it is not that.
        Label const other = a.label();
        if (number_call(ins, other) || quick_call(ins, other)) {
            m_warm.push_back([this, pc, other, through_helper] {
                a.bind(other);
                through_helper();
                a.jmp(m_at[pc + 1]);
            });
            return true;
        }
        a.bind(other);
        through_helper();
        return true;
    }
    case Opcode::Return:
        if (m_helpers.ret == nullptr)
            return false;
        if (native_calls()) {
            // A frame this run of the code called itself: popped by the
            // helper, and back to the call by the processor's return, the
            // result in rax (read where the callee left it: the pop leaves
            // its storage as it is) and the caller's frame and registers
            // taken up again. Any other frame the long way.
            Label const other = a.label();
            a.mov(Reg::rax, Mem::at(frame_reg, m_layout.frame_native_token));
            a.cmp(Reg::rax, Mem::at(Reg::rbp, token_slot));
            a.j(Cond::NotEqual, other);
            if (pushes()) {
                // Interpreter::Impl::leave_call, written out: the calls
                // one shallower, the caller's realms back, the frame
                // stack one shorter, and the frame below this one's.
                a.mov_imm64(Reg::r8, reinterpret_cast<std::uint64_t>(m_layout.self));
                a.sub32(Mem::at(Reg::r8, m_layout.self_call_depth), 1);
                a.mov(Reg::rax, Mem::at(frame_reg, m_layout.frame_caller_realm));
                a.mov(Mem::at(Reg::r8, m_layout.self_realm), Reg::rax);
                a.mov(Reg::rax, Mem::at(frame_reg, m_layout.frame_caller_script_realm));
                a.mov(Mem::at(Reg::r8, m_layout.self_script_realm), Reg::rax);
                a.add(Mem::at(interpreter_reg, m_layout.stacks_depth), -1);
                a.mov(frame_reg, Mem::at(frame_reg, m_layout.frame_below));
            } else {
                a.mov(arg0, interpreter_reg);
                a.mov(arg1, frame_reg);
                a.call(m_leave);
                a.mov(frame_reg, Reg::rax);
            }
            a.mov(registers_reg, Mem::at(frame_reg, m_layout.frame_registers));
            a.mov(Reg::rax, operand(0));
            a.add(Reg::rsp, 8 + shadow_space);
            a.ret();
            a.bind(other);
        }
        a.mov32(Mem::at(frame_reg, m_layout.frame_pc), pc + 1);
        a.mov(Mem::at(frame_reg, m_layout.frame_stack_top), top_reg);
        a.mov(arg0, interpreter_reg);
        a.mov(arg1, frame_reg);
        a.mov(arg2, Mem::at(Reg::rbp, next_slot));
        a.call(m_ret);
        a.jmp(m_left); // to the caller, or out
        return true;

    // ---- a name only the global environment can have: its site's answer
    // read by the helper (a data property of the global object, a
    // script's let or const); an accessor, a miss and the dead zone by
    // the step.
    case Opcode::GetName: {
        if (ins.site == no_site || m_feedback == nullptr || m_helpers.global == nullptr || ins.a >= m_block.names.size())
            return false;
        Label const miss = cold(pc);
        PropertySite* const site = &m_feedback->property(ins.site);
        JsString* const name = m_block.names[ins.a];
        auto const through_helper = [this, site, name, miss] {
            a.mov(arg0, interpreter_reg);
            a.mov_imm64(arg1, reinterpret_cast<std::uint64_t>(site));
            a.mov_imm64(arg2, reinterpret_cast<std::uint64_t>(name));
            a.call(m_global);
            a.test(Reg::rax, Reg::rax);
            a.j(Cond::Equal, miss);
        };
        if (m_layout.lookups) {
            // The block's own lookup first; what it does not read, the helper.
            m_uses_lookups = true;
            Label const other = a.label();
            Label const have = a.label();
            a.mov_imm64(Reg::rcx, reinterpret_cast<std::uint64_t>(site));
            a.mov_imm64(Reg::r8, reinterpret_cast<std::uint64_t>(name));
            a.call_to(m_global_lookup);
            a.test(Reg::rax, Reg::rax);
            a.j(Cond::Equal, other);
            a.bind(have);
            push(Reg::rax);
            m_warm.push_back([this, other, have, through_helper] {
                a.bind(other);
                through_helper();
                a.jmp(have);
            });
            return true;
        }
        through_helper();
        push(Reg::rax);
        return true;
    }

    // ---- members: the site's one answer, an own data property
    case Opcode::GetMemberNamed: {
        // The site's one own-data answer inline; any other answer that
        // calls nothing (inherited, absent, a length, a site of several
        // shapes) through the helper; an accessor and a miss by the step.
        if (ins.site == no_site || m_feedback == nullptr || ins.a >= m_block.names.size())
            return false;
        PropertySite& site = m_feedback->property(ins.site);
        JsString* const name = m_block.names[ins.a];
        Label const miss = cold(pc);
        Label const other = a.label();
        Label const store = a.label();
        a.mov(Reg::rax, operand(0));
        property_hit(Reg::rax, site, other);
        a.mov(Reg::rax, Mem::at_index(Reg::rax, Reg::rdx, 8));
        a.bind(store);
        a.mov(operand(0), Reg::rax);
        // Any other answer, out of line: the block's own lookup (inherited,
        // a dictionary's, absent, a length, a site of several shapes), then
        // the helper for what that does not read.
        if (m_layout.lookups)
            m_uses_lookups = true;
        m_warm.push_back([this, &site, name, miss, other, store] {
            a.bind(other);
            if (m_layout.lookups) {
                a.mov(Reg::rax, operand(0));
                a.mov_imm64(Reg::rcx, reinterpret_cast<std::uint64_t>(&site));
                a.mov_imm64(Reg::r8, reinterpret_cast<std::uint64_t>(name));
                a.call_to(m_named_lookup);
                a.test(Reg::rax, Reg::rax);
                a.j(Cond::NotEqual, store);
            }
            if (m_helpers.named != nullptr) {
                a.mov(arg0, interpreter_reg);
                a.mov_imm64(arg1, reinterpret_cast<std::uint64_t>(&site));
                a.lea(arg2, operand(0));
                a.mov_imm64(arg3, reinterpret_cast<std::uint64_t>(name));
                a.call(m_named);
                a.test(Reg::rax, Reg::rax);
                a.j(Cond::NotEqual, store);
            }
            a.jmp(miss);
        });
        return true;
    }
    case Opcode::PutMemberNamed:
    case Opcode::PutMemberNamedKeep: {
        if (ins.site == no_site || m_feedback == nullptr)
            return false;
        Label const miss = cold(pc);
        a.mov(Reg::rax, operand(1));
        property_hit(Reg::rax, m_feedback->property(ins.site), miss);
        a.mov(Reg::rcx, operand(0));
        a.mov(Mem::at_index(Reg::rax, Reg::rdx, 8), Reg::rcx);
        if (ins.op == Opcode::PutMemberNamedKeep) {
            a.mov(operand(1), Reg::rcx);
            a.sub(top_reg, 8);
        } else {
            a.sub(top_reg, 16);
        }
        return true;
    }
    case Opcode::GetMember: {
        // An array read at an int32 index inside its dense storage, not a
        // hole: the element, as T0's fast path answers it. Any other read
        // the keyed helper answers when it can, else the step.
        if (!m_layout.arrays && m_helpers.keyed == nullptr)
            return false;
        Label const miss = cold(pc);
        Label const other = a.label();
        Label const done = a.label();
        if (m_layout.arrays) {
            a.mov(Reg::rcx, operand(0));
            a.cmp(Reg::rcx, tag_reg);
            a.j(Cond::Below, other);
            a.test32(Reg::rcx, Reg::rcx);
            a.j(Cond::Sign, other);
            a.mov(Reg::rax, operand(1));
            require_object(Reg::rax, Reg::rdx, other);
            a.cmp8(Mem::at(Reg::rax, m_layout.object_class), m_layout.class_array);
            a.j(Cond::NotEqual, other);
            a.mov32(Reg::rcx, Reg::rcx);
            a.mov32(Reg::rdx, Mem::at(Reg::rax, m_layout.array_size));
            a.cmp32(Reg::rcx, Reg::rdx);
            a.j(Cond::AboveOrEqual, other);
            a.mov(Reg::rdx, Mem::at(Reg::rax, m_layout.array_data));
            a.mov(Reg::rax, Mem::at_index(Reg::rdx, Reg::rcx, 8));
            a.test(Reg::rax, Reg::rax);
            a.j(Cond::Equal, other);
            if (ins.site != no_site && m_feedback != nullptr)
                record(&m_feedback->element(ins.site).kinds, ElementDense);
            a.mov(operand(1), Reg::rax);
            a.sub(top_reg, 8);
            a.jmp(done);
        }
        a.bind(other);
        if (m_helpers.keyed != nullptr) {
            a.mov(arg0, interpreter_reg);
            a.mov_imm64(arg1, ins.site != no_site && m_feedback != nullptr ? reinterpret_cast<std::uint64_t>(&m_feedback->element(ins.site)) : 0);
            a.lea(arg2, operand(1));
            a.call(m_keyed);
            a.test(Reg::rax, Reg::rax);
            a.j(Cond::Equal, miss);
            a.mov(operand(1), Reg::rax);
            a.sub(top_reg, 8);
        } else {
            a.jmp(miss);
        }
        a.bind(done);
        return true;
    }
    case Opcode::PutMember:
    case Opcode::PutMemberKeep: {
        // The write the keyed helper can make, else the step.
        if (m_helpers.keyed_store == nullptr)
            return false;
        Label const miss = cold(pc);
        a.mov(arg0, interpreter_reg);
        a.mov_imm64(arg1, ins.site != no_site && m_feedback != nullptr ? reinterpret_cast<std::uint64_t>(&m_feedback->element(ins.site)) : 0);
        a.lea(arg2, operand(2));
        a.call(m_keyed_store);
        a.test32(Reg::rax, Reg::rax);
        a.j(Cond::Equal, miss);
        if (ins.op == Opcode::PutMemberKeep) {
            a.mov(Reg::rcx, operand(0));
            a.mov(operand(2), Reg::rcx);
            a.sub(top_reg, 16);
        } else {
            a.sub(top_reg, 24);
        }
        return true;
    }
    default:
        return false;
    }
}

std::unique_ptr<Code> Writer::write()
{
    // The prologue: a frame-pointer frame, the five callee-saved registers
    // the code keeps, and the stack 16-aligned for its calls (the return
    // address and six pushes are 56 bytes; the 8 more hold `next`, and
    // Win64's shadow space goes under them). Where each push ends is what
    // Win64's unwind data says of it.
    constexpr Reg saved[] = { interpreter_reg, frame_reg, tag_reg, registers_reg, top_reg };
    std::uint32_t pushed_at[std::size(saved)] = {};
    a.push(Reg::rbp);
    auto const rbp_pushed_at = static_cast<std::uint32_t>(a.size());
    a.mov(Reg::rbp, Reg::rsp);
    for (std::size_t i = 0; i < std::size(saved); ++i) {
        a.push(saved[i]);
        pushed_at[i] = static_cast<std::uint32_t>(a.size());
    }
    a.sub(Reg::rsp, frame_words + shadow_space);
    auto const prologue_end = static_cast<std::uint32_t>(a.size());
    a.mov(interpreter_reg, arg0);
    a.mov(frame_reg, arg1);
    a.mov(Mem::at(Reg::rbp, next_slot), arg2);
    if (native_calls()) {
        // This run's token: the next number, never zero.
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(m_layout.activation_serial));
        a.mov(Reg::rcx, Mem::at(Reg::rax));
        a.add(Reg::rcx, 1);
        a.mov(Mem::at(Reg::rax), Reg::rcx);
        a.mov(Mem::at(Reg::rbp, token_slot), Reg::rcx);
    }
    a.mov_imm64(tag_reg, Value::NumberTag);
    a.mov(registers_reg, Mem::at(frame_reg, m_layout.frame_registers));
    a.mov(top_reg, Mem::at(frame_reg, m_layout.frame_stack_top));

    // frame.pc to its instruction's code, or out when it names none.
    a.bind(m_dispatch);
    a.mov32(Reg::rax, Mem::at(frame_reg, m_layout.frame_pc));
    a.cmp32(Reg::rax, static_cast<std::int32_t>(m_count));
    a.j(Cond::AboveOrEqual, m_outside);
    a.lea(Reg::rcx, m_table);
    a.jmp(Mem::at_index(Reg::rcx, Reg::rax, 8));
    a.bind(m_outside);
    a.mov32(Reg::rax, bad_pc);
    a.jmp(m_exit);

    // A step that ended other than Stepped. A switch to a frame whose block
    // has machine code — a call the run loop made inline, its return — is
    // made here: that frame's registers and top taken up and its code
    // entered through its own table at its pc, as the run loop would enter
    // it, with no return to the loop between them. Anything else leaves.
    a.bind(m_left);
    if (m_layout.switches) {
        a.cmp32(Reg::rax, static_cast<std::int32_t>(RunStatus::Switched));
        a.j(Cond::NotEqual, m_exit);
        a.mov(Reg::rcx, Mem::at(Reg::rbp, next_slot));
        a.mov(Reg::r8, Mem::at(Reg::rcx));
        a.mov(Reg::rdx, Mem::at(Reg::r8, m_layout.frame_code));
        a.mov(Reg::rdx, Mem::at(Reg::rdx, m_layout.block_code));
        a.test(Reg::rdx, Reg::rdx);
        a.j(Cond::Equal, m_exit);
        a.mov(frame_reg, Reg::r8);
        a.mov(registers_reg, Mem::at(frame_reg, m_layout.frame_registers));
        a.mov(top_reg, Mem::at(frame_reg, m_layout.frame_stack_top));
        a.mov32(Reg::rax, Mem::at(frame_reg, m_layout.frame_pc));
        a.mov32(Reg::rcx, Mem::at(Reg::rdx, static_cast<std::int32_t>(offsetof(Code, instructions))));
        a.cmp32(Reg::rax, Reg::rcx);
        a.j(Cond::AboveOrEqual, m_outside);
        a.mov(Reg::rcx, Mem::at(Reg::rdx, static_cast<std::int32_t>(offsetof(Code, table))));
        a.jmp(Mem::at_index(Reg::rcx, Reg::rax, 8));
    }
    // Out. (A switch made here was to the frame the step wrote into `next`,
    // so `next` names the frame the code was running, as the entry says.)
    a.bind(m_exit);
    if (native_calls()) {
        // The code's own calls and returns change the frame with no word
        // to `next`: it names the frame running now, unless the status
        // says it names the one to switch to. And whatever calls of its
        // own this run still had open are let go of with it: the stack
        // pointer is put back from rbp.
        Label const named = a.label();
        a.cmp32(Reg::rax, static_cast<std::int32_t>(RunStatus::Switched));
        a.j(Cond::Equal, named);
        a.mov(Reg::rcx, Mem::at(Reg::rbp, next_slot));
        a.mov(Mem::at(Reg::rcx), frame_reg);
        a.bind(named);
        a.lea(Reg::rsp, Mem::at(Reg::rbp, -saved_under_rbp));
    } else {
        a.add(Reg::rsp, frame_words + shadow_space);
    }
    a.pop(top_reg);
    a.pop(registers_reg);
    a.pop(tag_reg);
    a.pop(frame_reg);
    a.pop(interpreter_reg);
    a.pop(Reg::rbp);
    a.ret();

    // Each instruction: its template, or the step and on — falling
    // through when the frame goes on at the next instruction, through the
    // table when it goes on elsewhere.
    std::size_t const start = a.size();
    for (std::uint32_t pc = 0; pc < m_count; ++pc) {
        a.bind(m_at[pc]);
        if (instruction(pc)) {
            ++m_inline;
            continue;
        }
        call_step(pc);
        if (pc + 1 < m_count) {
            a.cmp32(Mem::at(frame_reg, m_layout.frame_pc), static_cast<std::int32_t>(pc + 1));
            a.j(Cond::NotEqual, m_dispatch);
        }
    }
    // Nothing runs past the last instruction: the table says so.
    a.jmp(m_dispatch);
    // The templates' second paths (one may itself add a path to the step,
    // so they come before those).
    for (std::size_t i = 0; i < m_warm.size(); ++i)
        m_warm[i]();
    // The paths out of line, each back at the next instruction's code or
    // through the table.
    for (std::size_t i = 0; i < m_cold.size(); ++i) {
        Cold const path = m_cold[i];
        a.bind(path.label);
        call_step(path.pc);
        if (path.pc + 1 < m_count) {
            a.cmp32(Mem::at(frame_reg, m_layout.frame_pc), static_cast<std::int32_t>(path.pc + 1));
            a.j(Cond::Equal, m_at[path.pc + 1]);
        }
        a.jmp(m_dispatch);
    }
    if (m_uses_lookups)
        lookup_routines();
    // Where the code's own calls enter the block (Code::native_entry).
    bool const has_native_entry = native_calls() && m_count != 0;
    if (has_native_entry) {
        a.bind(m_native_entry);
        a.sub(Reg::rsp, 8 + shadow_space);
        a.jmp(m_at[0]);
    }
    bool const with_call_entry = has_native_entry && has_call_entry();
    if (with_call_entry)
        call_entry();
    auto const stub_start = static_cast<std::uint32_t>(a.size());
    step_stub();
    auto const stub_end = static_cast<std::uint32_t>(a.size());
    std::size_t const code_bytes = a.size() - start;

    // The data: the step's address, and each instruction's absolute
    // address, written once the code's place is known.
    a.align(8);
    a.bind(m_step);
    a.emit_u64(reinterpret_cast<std::uint64_t>(m_helpers.step));
    a.bind(m_global);
    a.emit_u64(reinterpret_cast<std::uint64_t>(m_helpers.global));
    a.bind(m_named);
    a.emit_u64(reinterpret_cast<std::uint64_t>(m_helpers.named));
    a.bind(m_keyed);
    a.emit_u64(reinterpret_cast<std::uint64_t>(m_helpers.keyed));
    a.bind(m_keyed_store);
    a.emit_u64(reinterpret_cast<std::uint64_t>(m_helpers.keyed_store));
    a.bind(m_call);
    a.emit_u64(reinterpret_cast<std::uint64_t>(m_helpers.call));
    a.bind(m_ret);
    a.emit_u64(reinterpret_cast<std::uint64_t>(m_helpers.ret));
    a.bind(m_enter);
    a.emit_u64(reinterpret_cast<std::uint64_t>(m_helpers.enter));
    a.bind(m_leave);
    a.emit_u64(reinterpret_cast<std::uint64_t>(m_helpers.leave));
    for (auto const& [label, address] : m_addresses) {
        a.bind(label);
        a.emit_u64(address);
    }
    a.bind(m_table);
    for (std::uint32_t pc = 0; pc < m_count; ++pc)
        a.emit_u64(0);
    // On Windows, how to unwind a frame of this code (x64 exception
    // handling's UNWIND_INFO and one RUNTIME_FUNCTION over the code): the
    // fixed allocation, then the pushes, latest first, each at the offset
    // where it ends. rbp is a saved register to the system, not the frame
    // register — the stack pointer never moves in the body, so the
    // allocations alone find the return address.
    std::uint32_t function_at = 0;
    if constexpr (describes_frames) {
        a.align(4);
        auto const unwind_at = static_cast<std::uint32_t>(a.size());
        constexpr std::uint8_t push_nonvolatile = 0;
        constexpr std::uint8_t allocate_small = 2;
        std::uint8_t const codes = static_cast<std::uint8_t>(2 + std::size(saved));
        a.emit_u8(1); // version 1, no handler
        a.emit_u8(static_cast<std::uint8_t>(prologue_end));
        a.emit_u8(codes);
        a.emit_u8(0); // no frame register
        a.emit_u8(static_cast<std::uint8_t>(prologue_end));
        a.emit_u8(static_cast<std::uint8_t>(allocate_small | (((frame_words + shadow_space) / 8 - 1) << 4)));
        for (std::size_t i = std::size(saved); i-- > 0;) {
            a.emit_u8(static_cast<std::uint8_t>(pushed_at[i]));
            a.emit_u8(static_cast<std::uint8_t>(push_nonvolatile | (static_cast<std::uint8_t>(saved[i]) << 4)));
        }
        a.emit_u8(static_cast<std::uint8_t>(rbp_pushed_at));
        a.emit_u8(static_cast<std::uint8_t>(push_nonvolatile | (static_cast<std::uint8_t>(Reg::rbp) << 4)));
        if (codes % 2 != 0) {
            a.emit_u8(0); // the codes padded to an even count
            a.emit_u8(0);
        }
        // The step stub's: its one allocation (the return address under it).
        auto const stub_unwind_at = static_cast<std::uint32_t>(a.size());
        a.emit_u8(1);
        a.emit_u8(static_cast<std::uint8_t>(m_stub_prologue));
        a.emit_u8(1);
        a.emit_u8(0);
        a.emit_u8(static_cast<std::uint8_t>(m_stub_prologue));
        a.emit_u8(static_cast<std::uint8_t>(allocate_small | (((8 + shadow_space) / 8 - 1) << 4)));
        a.emit_u8(0); // padded to an even count
        a.emit_u8(0);
        // The function table, in address order: the block's code up to the
        // stub, then the stub.
        a.align(4);
        function_at = static_cast<std::uint32_t>(a.size());
        a.emit_u32(0);
        a.emit_u32(stub_start);
        a.emit_u32(unwind_at);
        a.emit_u32(stub_start);
        a.emit_u32(stub_end);
        a.emit_u32(stub_unwind_at);
    } else {
        static_cast<void>(rbp_pushed_at);
        static_cast<void>(pushed_at);
        static_cast<void>(stub_end);
    }
    if (!a.finish())
        return nullptr;

    std::byte* const base = m_space.reserve(a.size());
    if (base == nullptr)
        return nullptr;
    std::memcpy(base, a.bytes().data(), a.size());
    std::uint32_t const table_offset = a.offset_of(m_table);
    for (std::uint32_t pc = 0; pc < m_count; ++pc) {
        auto const address = reinterpret_cast<std::uint64_t>(base + a.offset_of(m_at[pc]));
        std::memcpy(base + table_offset + 8 * static_cast<std::size_t>(pc), &address, sizeof address);
    }
    if (!m_space.seal(base, a.size(), function_at))
        return nullptr;
    auto code = std::make_unique<Code>();
    code->step_stub = base + stub_start;
    if (has_native_entry)
        code->native_entry = base + a.offset_of(m_native_entry);
    if (with_call_entry)
        code->call_entry = base + a.offset_of(m_call_entry);
    code->start = base;
    code->size = a.size();
    code->entry = reinterpret_cast<Code::Entry>(base);
    code->instructions = m_count;
    code->inline_instructions = m_inline;
    code->code_bytes = code_bytes;
    code->table = reinterpret_cast<void const* const*>(base + table_offset);
    return code;
}

}

std::byte* CodeSpace::reserve(std::size_t bytes)
{
    m_used = (m_used + 15) / 16 * 16;
    if (m_chunks.empty() || m_used + bytes > m_chunks.back().size()) {
        std::optional<platform::ExecutableMemory> chunk = platform::ExecutableMemory::allocate(bytes > chunk_bytes ? bytes : chunk_bytes);
        if (!chunk)
            return nullptr;
        m_chunks.push_back(std::move(*chunk));
        m_used = 0;
    }
    // Writable for this block: the page the last block ends in again, and
    // on Apple silicon the region itself for this thread.
    if (!m_chunks.back().unseal(m_used, bytes))
        return nullptr;
    std::byte* const place = m_chunks.back().base() + m_used;
    m_used += bytes;
    return place;
}

bool CodeSpace::seal(std::byte* place, std::size_t bytes, std::size_t entry)
{
    platform::ExecutableMemory& chunk = m_chunks.back();
    auto const offset = static_cast<std::size_t>(place - chunk.base());
    return chunk.seal(offset, bytes) && chunk.describe_frames(offset, entry, 2);
}

std::unique_ptr<Code> compile(CodeBlock const& block, FeedbackVector* feedback, Layout const& layout, Helpers const& helpers, CodeSpace& space)
{
    if constexpr (!available) {
        static_cast<void>(block);
        static_cast<void>(feedback);
        static_cast<void>(layout);
        static_cast<void>(helpers);
        static_cast<void>(space);
        return nullptr;
    } else {
#if defined(__aarch64__)
        return compile_a64(block, feedback, layout, helpers, space);
#else
        return Writer(block, feedback, layout, helpers, space).write();
#endif
    }
}

}

namespace sashfold::js::jit {

namespace {

std::atomic<int> chosen_mode { -1 };
std::atomic<std::uint32_t> chosen_threshold { 0 };

// Calls and back-edges a block takes in T0 before it is given machine
// code (§5 "Tier-up": measured, not assumed; SpiderMonkey's baseline
// takes 100, JavaScriptCore's about 500).
constexpr std::uint32_t default_threshold = 200;

}

Mode mode()
{
    int value = chosen_mode.load(std::memory_order_relaxed);
    if (value < 0) {
        // Tiered unless asked otherwise: 0 (or off) for T0 alone, eager for
        // every block at its first run.
        char const* const asked = std::getenv("SASHFOLD_JIT");
        Mode chosen = Mode::Tiered;
        if (asked != nullptr && std::strcmp(asked, "eager") == 0)
            chosen = Mode::Eager;
        else if (asked != nullptr && (std::strcmp(asked, "0") == 0 || std::strcmp(asked, "off") == 0))
            chosen = Mode::Off;
        value = static_cast<int>(chosen);
        chosen_mode.store(value, std::memory_order_relaxed);
    }
    return static_cast<Mode>(value);
}

void set_mode(Mode chosen)
{
    chosen_mode.store(static_cast<int>(chosen), std::memory_order_relaxed);
}

std::uint32_t threshold()
{
    std::uint32_t value = chosen_threshold.load(std::memory_order_relaxed);
    if (value == 0) {
        value = default_threshold;
        if (char const* const asked = std::getenv("SASHFOLD_JIT_THRESHOLD")) {
            long const parsed = std::strtol(asked, nullptr, 10);
            if (parsed > 0 && parsed < 1000000000)
                value = static_cast<std::uint32_t>(parsed);
        }
        chosen_threshold.store(value, std::memory_order_relaxed);
    }
    return value;
}

void set_threshold(std::uint32_t count)
{
    chosen_threshold.store(count, std::memory_order_relaxed);
}

}
