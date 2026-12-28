#include "js/jit/Baseline.h"

#include "js/Bytecode.h"
#include "js/Feedback.h"
#include "js/Object.h"
#include "js/jit/AssemblerX64.h"

#if !defined(_WIN32)
#include <unistd.h>
#endif
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iterator>
#include <string>
#include <type_traits>
#include <unordered_map>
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

    virtual ~Writer() = default;
    [[maybe_unused]] std::unique_ptr<Code> write(); // x86-64 only (AArch64: BaselineA64.cpp)

protected:
    // What the optimizing compiler (below) writes differently: whether a
    // function's entry counts its calls toward optimized code and goes on
    // to that code once there is some; each instruction's code; what
    // follows the paths out of line; and where the table sends an entry at
    // an instruction.
    virtual bool tiers() const { return m_helpers.tier_up != nullptr; }
    virtual void body();
    virtual void tail() { }
    // Called with the code in its place, for an instrument to read it.
    virtual void placed(std::byte const*, std::size_t) { }
    virtual std::uint64_t table_entry(std::uint32_t pc, std::byte const* base)
    {
        return reinterpret_cast<std::uint64_t>(base + a.offset_of(m_at[pc]));
    }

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
    // Where each part after the instructions' code begins (for the perf map).
    std::vector<std::pair<std::uint32_t, char const*>> m_marks;
    void mark(char const* name) { m_marks.emplace_back(static_cast<std::uint32_t>(a.size()), name); }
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

void Writer::body()
{
    // Each instruction: its template, or the step and on — falling
    // through when the frame goes on at the next instruction, through the
    // table when it goes on elsewhere.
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
}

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
    if (tiers()) {
        // Optimized code, once the block has some, is entered instead (it
        // has an entry like this one). Until then the calls are counted,
        // and at the count the engine is asked for it: once, with the
        // registers the call came with kept across the asking.
        constexpr auto optimized_entry = static_cast<std::int32_t>(offsetof(Tier, optimized_entry));
        Label const counted = a.label();
        Label const go = a.label();
        a.mov_imm64(Reg::r8, reinterpret_cast<std::uint64_t>(&m_block.tier));
        a.mov(Reg::r9, Mem::at(Reg::r8, optimized_entry));
        a.test(Reg::r9, Reg::r9);
        a.j(Cond::Equal, counted);
        a.jmp(Reg::r9);
        a.bind(counted);
        a.sub32(Mem::at(Reg::r8), 1);
        a.j(Cond::NotEqual, go);
        a.push(Reg::rax);
        a.push(Reg::rcx);
        a.push(Reg::rdx);
        a.push(Reg::r11);
        a.sub(Reg::rsp, 8 + shadow_space);
        a.mov(arg0, interpreter_reg);
        a.mov_imm64(arg1, reinterpret_cast<std::uint64_t>(&m_block));
        a.call(address_of(m_helpers.tier_up));
        a.add(Reg::rsp, 8 + shadow_space);
        a.pop(Reg::r11);
        a.pop(Reg::rdx);
        a.pop(Reg::rcx);
        a.pop(Reg::rax);
        a.jmp(m_call_entry);
        a.bind(go);
    }
    // The limits, each with one to spare; every sixty-fourth level the
    // long way, which looks at the native stack.
    a.mov_imm64(Reg::r8, reinterpret_cast<std::uint64_t>(m_layout.self));
    a.mov32(Reg::r9, Mem::at(Reg::r8, m_layout.self_call_depth));
    a.mov32(Reg::r10, Mem::at(Reg::r8, m_layout.self_call_depth_limit));
    a.cmp32(Reg::r9, Reg::r10);
    a.j(Cond::GreaterOrEqual, decline);
    a.and_(Reg::r9, 63);
    a.cmp(Reg::r9, 63);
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
    if (m_layout.stub_slots != nullptr) {
        // A site of more shapes than it keeps: the answer for this shape
        // and name in the interpreter's cache for such sites, found as
        // StubCache::find finds it (the spot by the shape and the name,
        // then either of its two slots), and tested like any other.
        Label const few = a.label();
        Label const second = a.label();
        a.cmp8(Mem::at(Reg::rcx, site_state), PropertySite::Megamorphic);
        a.j(Cond::NotEqual, few);
        a.mov(Reg::r10, Reg::rdx);
        a.shr(Reg::r10, 3);
        a.mov_imm64(Reg::r11, StubCache::shape_multiplier);
        a.imul(Reg::r10, Reg::r11);
        a.mov_imm64(Reg::r11, StubCache::key_multiplier);
        a.imul(Reg::r11, Reg::r8);
        a.xor_(Reg::r10, Reg::r11);
        a.shr(Reg::r10, StubCache::spot_shift);
        a.and_(Reg::r10, static_cast<std::int32_t>(StubCache::size - 2));
        a.lea(Reg::r10, Mem::at_index(Reg::r10, Reg::r10, 2));
        a.shl(Reg::r10, 4);
        a.mov_imm64(Reg::r11, reinterpret_cast<std::uint64_t>(m_layout.stub_slots));
        a.add(Reg::r10, Reg::r11);
        for (int slot = 0; slot < 2; ++slot) {
            std::int32_t const at = 48 * slot;
            Label const next = slot == 0 ? second : m_lookup_fail;
            a.cmp(Reg::r8, Mem::at(Reg::r10, at + m_layout.stub_key));
            a.j(Cond::NotEqual, next);
            a.cmp(Reg::rdx, Mem::at(Reg::r10, at + m_layout.stub_entry + entry_shape));
            a.j(Cond::NotEqual, next);
            a.cmp8(Mem::at(Reg::r10, at + m_layout.stub_store), 0);
            a.j(Cond::NotEqual, next);
            a.lea(Reg::r9, Mem::at(Reg::r10, at + m_layout.stub_entry));
            a.jmp(found);
            if (slot == 0)
                a.bind(second);
        }
        a.bind(few);
    }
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
    body();
    // The templates' second paths (one may itself add a path to the step,
    // so they come before those).
    mark("warm");
    for (std::size_t i = 0; i < m_warm.size(); ++i)
        m_warm[i]();
    mark("cold");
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
    mark("exits");
    tail();
    mark("lookups");
    if (m_uses_lookups)
        lookup_routines();
    mark("native-entry");
    // Where the code's own calls enter the block (Code::native_entry).
    bool const has_native_entry = native_calls() && m_count != 0;
    if (has_native_entry) {
        a.bind(m_native_entry);
        a.sub(Reg::rsp, 8 + shadow_space);
        if (tiers()) {
            // Optimized code, once there is some, takes the frame from here.
            Label const stay = a.label();
            a.mov_imm64(Reg::r8, reinterpret_cast<std::uint64_t>(&m_block.tier));
            a.mov(Reg::r9, Mem::at(Reg::r8, static_cast<std::int32_t>(offsetof(Tier, optimized_native_entry))));
            a.test(Reg::r9, Reg::r9);
            a.j(Cond::Equal, stay);
            a.add(Reg::rsp, 8 + shadow_space);
            a.jmp(Reg::r9);
            a.bind(stay);
        }
        a.jmp(m_at[0]);
    }
    bool const with_call_entry = has_native_entry && has_call_entry();
    mark("call-entry");
    if (with_call_entry)
        call_entry();
    mark("step-stub");
    auto const stub_start = static_cast<std::uint32_t>(a.size());
    step_stub();
    auto const stub_end = static_cast<std::uint32_t>(a.size());
    mark("data");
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
        std::uint64_t const address = table_entry(pc, base);
        std::memcpy(base + table_offset + 8 * static_cast<std::size_t>(pc), &address, sizeof address);
    }
    if (!m_space.seal(base, a.size(), function_at))
        return nullptr;
    placed(base, a.size());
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

// ---- T2, the optimizing compiler ------------------------------------------
//
// The baseline's writer with a second way to write an instruction. Between
// instructions the baseline keeps every value in the frame; this keeps the
// operands and the locals an expression is working on in processor
// registers, each with what is known of it — an int32 held as 32 bits, a
// number held as a double, a value still boxed — so that arithmetic is
// arithmetic and a type is tested once. What it expects of a value comes
// from what the instruction's site has seen; a value that is not that
// leaves by an exit, which writes the frame as the baseline would have it
// before the instruction and goes on in the baseline's code there. An
// instruction it has no such way for is written by the baseline's own
// template, with everything put back in the frame first.
//
// A place of the frame — an operand's, a local's — is described by a Slot:
// where its value is now, and whether the frame's memory has it too. Two
// slots may share a register (a local and the copy just read of it).

// The registers it keeps values in: the ones a call may change (so nothing
// is live in one across a call), less rax and rdx, which every template
// uses as it likes, and less a floating-point register for the same.
#if defined(_WIN32)
constexpr Reg value_gprs[] = { Reg::rcx, Reg::r8, Reg::r9, Reg::r10, Reg::r11 };
constexpr std::uint8_t value_xmms = 5;
#else
constexpr Reg value_gprs[] = { Reg::rcx, Reg::rsi, Reg::rdi, Reg::r8, Reg::r9, Reg::r10, Reg::r11 };
constexpr std::uint8_t value_xmms = 15;
#endif
constexpr Xmm scratch_xmm = static_cast<Xmm>(value_xmms);
// How often a block's optimized code leaves through its guards before the
// engine is told (which has it written again from what is known by then).
constexpr std::int32_t exits_before_rewrite = 10;

class Optimizer final : public Writer {
public:
    Optimizer(CodeBlock const& block, FeedbackVector* feedback, Layout const& layout, Helpers const& helpers, CodeSpace& space)
        : Writer(block, feedback, layout, helpers, space)
        , m_baseline(*block.jit)
        , m_code(&block)
        , m_sites(feedback)
    {
        m_exit_common = a.label();
        m_trampoline = a.label();
    }

    std::unique_ptr<Code> write_optimized()
    {
        if (!analyze())
            return nullptr;
        std::unique_ptr<Code> code = write();
        if (code) {
            code->exit_counts = std::move(m_exit_counts);
            code->exit_names = std::move(m_exit_names);
            code->embedded = std::move(m_embedded);
        }
        return m_failed ? nullptr : std::move(code);
    }

protected:
    bool tiers() const override { return false; }
    void body() override;
    void placed(std::byte const* base, std::size_t size) override;
    void tail() override;
    std::uint64_t table_entry(std::uint32_t pc, std::byte const* base) override
    {
        // An instruction the code can be entered at with everything in the
        // frame is entered here; any other in the baseline's code.
        if (m_entered[pc])
            return reinterpret_cast<std::uint64_t>(base + a.offset_of(m_at[pc]));
        return reinterpret_cast<std::uint64_t>(m_baseline.table[pc]);
    }

private:
    enum : std::uint8_t { KnownInt32 = 1, KnownNumber = 2, KnownBoolean = 4, KnownNotHole = 8, KnownObject = 16 };
    // What the code after an instruction made by the step goes on with:
    // the step's answer as it is in a general register, as an int32's 32
    // bits there, or as a double in a floating-point one (an answer that
    // is neither leaves for the baseline, the instruction done); nothing;
    // or the instruction's last operand, kept where it was.
    enum class ResultKind : std::uint8_t { Boxed, Int32, Double, None, Kept };
    struct Slot {
        enum Where : std::uint8_t { InMemory, Constant, InGpr, InXmm };
        Where where = InMemory;
        std::uint8_t reg = 0;
        bool synced = true; // the frame's memory holds the value too
        std::uint8_t known = 0; // in memory: what the value is known to be
        std::uint64_t bits = 0; // a constant's
        void const* source = nullptr; // … read from here when the code may not hold them (§7)
        bool source32 = false; // … as an int32's 32 bits
    };
    struct GprState {
        std::uint16_t refs = 0;
        bool unboxed = false; // an int32's 32 bits, the upper half clear
        std::uint8_t known = 0;
        bool locked = false; // in use by the instruction being written
        bool held = false; // kept for a later read of the same name
        std::uint32_t stamp = 0; // when it was taken: what it holds is that taking's
        void const* unary = nullptr; // a function with this kernel of one number
        void const* binary = nullptr; // … of two
    };
    struct XmmState {
        std::uint16_t refs = 0;
        bool locked = false;
        std::uint32_t stamp = 0;
    };
    // A call being written into this code in place of the call: the
    // callee's instructions are written here as this block's are, its
    // locals and operands in registers like any others. Their homes are
    // the places its own frame would give them — the frame a call would
    // push next above this one — so that an exit in the middle of it has
    // only to write them there and have the frame made around them.
    struct Inlined {
        bool active = false;
        std::uint32_t call_pc = 0; // the Call, in this block
        std::uint32_t argc = 0;
        std::size_t split = 0; // m_stack below it is this block's operands, the call's last
        std::uint32_t base = 0; // the callee's first register, counted in this frame's
        std::uint32_t registers = 0; // how many it has
        Code const* baseline = nullptr; // the callee's baseline code
        std::uint32_t serial = 0; // which attempt this is: its jumps' targets are kept under it
        CodeBlock const* callee = nullptr;
        Instruction const* call = nullptr;
    };
    struct Exit {
        Label label;
        std::uint32_t pc = 0;
        std::uint64_t version = 0;
        std::vector<Slot> stack;
        std::vector<Slot> locals;
        std::vector<Slot> outer_locals; // this block's, when the exit is inside a call written into it
        Inlined inlined;
        bool unboxed[16] = {};
        // One that comes back: the instruction made by the engine's step
        // (it takes `operands` operands and leaves one value, which goes
        // to `result`), every register put back as it was, and on at `back`.
        bool resume = false;
        std::uint8_t result = 0;
        ResultKind kind = ResultKind::Boxed;
        std::uint32_t operands = 0;
        Label back;
    };
    // A name's value read before in this run of instructions, still in a register.
    struct Remembered {
        JsString const* name = nullptr;
        bool member = false; // of the object in `base`, else a global
        std::uint8_t base = 0;
        std::uint32_t base_stamp = 0;
        std::uint8_t reg = 0;
        std::uint32_t stamp = 0;
    };

    // Everything an attempt to write a call into its caller may change,
    // put back when the attempt is given up.
    struct Saved {
        AssemblerX64::Mark mark;
        std::vector<Slot> stack;
        std::vector<Slot> locals;
        GprState gpr[16];
        XmmState xmm[16];
        std::vector<Remembered> remembered;
        std::size_t exits = 0;
        std::size_t late = 0;
        std::uint32_t skip = None;
        std::uint64_t version = 0;
        std::uint32_t clock = 0;
        bool synced = false;
    };
    static std::uint8_t number(Reg r) { return static_cast<std::uint8_t>(r); }
    static std::uint8_t number(Xmm x) { return static_cast<std::uint8_t>(x); }
    std::size_t count() const { return m_code->code.size(); }
    bool left_at(std::uint32_t pc) const { return m_code->exit_flags && m_code->exit_flags[pc] != 0; }
    // Where the frame keeps an operand and a local: this block's in its
    // own frame, a written-in callee's where its frame would be.
    Mem outer_stack_home(std::size_t index) const { return reg(m_block.register_count + static_cast<std::uint32_t>(index)); }
    Mem stack_home(std::size_t index, Inlined const& in) const
    {
        if (!in.active || index < in.split)
            return outer_stack_home(index);
        return reg(in.base + in.registers + static_cast<std::uint32_t>(index - in.split));
    }
    Mem local_home(std::size_t index, Inlined const& in) const { return reg((in.active ? in.base : 0u) + static_cast<std::uint32_t>(index)); }
    Mem stack_home(std::size_t index) const { return stack_home(index, m_inlined); }
    Mem local_home(std::size_t index) const { return local_home(index, m_inlined); }
    void touch()
    {
        m_synced = false;
        ++m_version;
    }
    template<typename F>
    void each_slot(F&& f)
    {
        for (std::size_t i = 0; i < m_stack.size(); ++i)
            f(m_stack[i], stack_home(i));
        for (std::size_t i = 0; i < m_locals.size(); ++i)
            f(m_locals[i], local_home(i));
        for (std::size_t i = 0; i < m_outer_locals.size(); ++i)
            f(m_outer_locals[i], reg(static_cast<std::uint32_t>(i)));
    }
    static std::uint8_t known_of(std::uint64_t bits)
    {
        if ((bits & Value::NumberTag) == Value::NumberTag)
            return KnownInt32 | KnownNumber | KnownNotHole;
        if ((bits & Value::NumberTag) != 0)
            return KnownNumber | KnownNotHole;
        if (bits == Value::ValueTrue || bits == Value::ValueFalse)
            return KnownBoolean | KnownNotHole;
        return bits == Value::ValueEmpty ? 0 : KnownNotHole;
    }
    std::uint8_t known_of(Slot const& slot) const
    {
        switch (slot.where) {
        case Slot::InMemory:
            return slot.known;
        case Slot::Constant:
            return known_of(slot.bits);
        case Slot::InGpr:
            return m_gpr[slot.reg].known;
        case Slot::InXmm:
            break;
        }
        return KnownNumber | KnownNotHole;
    }

    // ---- registers
    void evict_gpr(std::uint8_t g);
    void evict_xmm(std::uint8_t x);
    Reg take_gpr();
    Xmm take_xmm();
    void unlock_all()
    {
        for (GprState& state : m_gpr)
            state.locked = false;
        for (XmmState& state : m_xmm)
            state.locked = false;
    }
    void retain(Slot const& slot)
    {
        if (slot.where == Slot::InGpr)
            ++m_gpr[slot.reg].refs;
        else if (slot.where == Slot::InXmm)
            ++m_xmm[slot.reg].refs;
    }
    void release(Slot const& slot)
    {
        if (slot.where == Slot::InGpr)
            --m_gpr[slot.reg].refs;
        else if (slot.where == Slot::InXmm)
            --m_xmm[slot.reg].refs;
    }
    // Every value in its home and no register in use: what a call of a
    // plain function leaves standing.
    void spill_all();
    // Everything back in the frame, the operand stack's top where the
    // baseline's templates want it, and no register in use.
    void sync_all();
    // The state of a point every way into which has done that.
    void start_synced(int depth);

    // ---- slots
    Slot& top(std::size_t below = 0) { return m_stack[m_stack.size() - 1 - below]; }
    Mem top_home(std::size_t below = 0) const { return stack_home(m_stack.size() - 1 - below); }
    void push(Slot const& slot)
    {
        m_stack.push_back(slot);
        touch();
    }
    void drop()
    {
        release(m_stack.back());
        m_stack.pop_back();
        touch();
    }
    void push_gpr(Reg r, bool unboxed, std::uint8_t known)
    {
        GprState& state = m_gpr[number(r)];
        state.unboxed = unboxed;
        state.known = known;
        ++state.refs;
        Slot slot;
        slot.where = Slot::InGpr;
        slot.reg = number(r);
        slot.synced = false;
        push(slot);
    }
    void push_xmm(Xmm x)
    {
        ++m_xmm[number(x)].refs;
        Slot slot;
        slot.where = Slot::InXmm;
        slot.reg = number(x);
        slot.synced = false;
        push(slot);
    }
    void push_constant(std::uint64_t bits, void const* source = nullptr, bool source32 = false)
    {
        Slot slot;
        slot.where = Slot::Constant;
        slot.synced = false;
        slot.bits = bits;
        slot.source = source;
        slot.source32 = source32;
        push(slot);
    }
    // A constant's bits in `into` (a constant the page chose more than
    // sixteen bits of is read from where the block keeps it).
    void load_constant(Reg into, Slot const& slot);
    // The slot's value out of the frame's memory into a register of its own.
    void bind(Slot& slot, Mem home);
    // A copy of the slot for another place: the same register, or the
    // same constant; never the other place's memory.
    Slot copy_of(Slot& slot, Mem home)
    {
        if (slot.where == Slot::InMemory)
            bind(slot, home);
        Slot copy = slot;
        copy.synced = false;
        retain(copy);
        return copy;
    }
    // The slot's value as the instruction wants it, in a register locked
    // for the instruction: boxed; an int32's 32 bits (an exit when it is
    // not an int32); a number as a double (an exit when it is no number).
    // The first two may return a register of the instruction's own, which
    // the slot does not come to hold.
    Reg as_boxed(Slot& slot, Mem home);
    Reg as_int32(Slot& slot, Mem home, std::uint32_t pc);
    Xmm as_double(Slot& slot, Mem home, std::uint32_t pc);
    bool is_int32_constant(Slot const& slot) const { return slot.where == Slot::Constant && (slot.bits & Value::NumberTag) == Value::NumberTag; }

    // ---- exits
    Label exit_at(std::uint32_t pc);
    // The way out of line for an instruction whose own code met a case it
    // has no test for, which is no reason to leave the optimized code:
    // the frame written, the engine's step, the registers read back. The
    // step may run script, so nothing remembered outlives the instruction
    // (forget_remembered, called before any of its code is written). The
    // state must stay as it is from here to `back`.
    Label slow_at(std::uint32_t pc, Reg result, std::uint32_t operands, Label back, ResultKind kind = ResultKind::Boxed);
    // ---- elements
    static bool typed_way(std::uint8_t type);
    // The operand `key` as an element's index in `index` (32 bits, the
    // upper half clear), or on to `slow` when it is no int32.
    void index_in(Reg index, Slot const& key, bool unboxed, std::uint8_t known, Label slow);
    // rdx the address a typed array's bytes begin at, for the view in
    // `object` of the type `type` and the index in `index` inside it;
    // else on to `slow`. rax and `spare` are used.
    void typed_place(Reg object, bool is_object, Reg index, Reg spare, std::uint8_t type, Label slow);
    bool element_native(std::uint32_t pc, Instruction const& ins);
    bool element_store_native(std::uint32_t pc, Instruction const& ins);
    void forget_remembered();
    bool member_many_native(std::uint32_t pc, Instruction const& ins, PropertySite& site, JsString* name);
    // Whether a site's answer can be written into the code: an own or an
    // inherited data property of an object whose shape is shared.
    bool embeddable(PropertyEntry const& entry) const;
    // The value the answer names, of the object in `object` (whose shape
    // has been found to be the answer's), in `value`; an inherited one
    // whose prototypes have changed since goes to `stale`. rdx is used.
    void read_answer(PropertyEntry const& entry, Reg object, Reg value, Label stale);

    // ---- jumps
    // What is known of a block's instructions as places jumped to: which
    // ones are (`leader`), with how many operands (`depth`), by how many
    // jumps from before them (`edges`), and whether by anything else — a
    // jump from after them, a handler, a switch (`hard`).
    struct Flow {
        std::vector<bool> leader;
        std::vector<int> depth;
        std::vector<std::uint16_t> edges;
        std::vector<bool> hard;
    };
    // What the jumps written so far to one instruction knew of every slot
    // (in each_slot's order), and how many there were.
    struct Merge {
        std::vector<std::uint8_t> known;
        std::uint16_t noted = 0;
    };
    bool flow_of(CodeBlock const& block, Flow& flow) const;
    std::uint64_t merge_key(std::uint32_t pc) const { return static_cast<std::uint64_t>(m_inlined.active ? m_inlined.serial : 0u) << 32 | pc; }
    Label target_label(std::uint32_t pc) const { return m_inlined.active ? m_inline_at[pc] : m_at[pc]; }
    // Every value written to its home, each staying where it is as well:
    // what the frame holds is then what a jump's target expects, and the
    // code that goes on past the jump keeps its registers.
    void flush_all();
    // A jump to `target` is about to be written (after flush_all): what it
    // knows of the slots is kept for the target.
    void note_edge(std::uint32_t target) { note_edge_key(merge_key(target)); }
    void note_edge_key(std::uint64_t key);
    bool leader_at(std::uint32_t pc) const { return m_inlined.active ? m_inline_flow->leader[pc] : m_flow.leader[pc]; }
    // The state of an instruction reached by jumps alone, all of them
    // noted: everything in the frame, known as all of them knew it.
    void start_merged(std::uint32_t pc, int depth) { start_merged_key(merge_key(pc), depth); }
    void start_merged_key(std::uint64_t key, int depth);
    // Whether every jump to `pc` was written by this compiler and noted.
    bool merged(std::uint32_t pc, Flow const& flow) const;
    // The jump to `target` when the value in `r` is true as a condition
    // (or when it is not); a value this has no test for leaves by `exit`.
    void branch_on_truth(Reg r, bool unboxed, std::uint8_t known, bool when_true, Label target, Label exit);
    void branch_on_double(Xmm x, bool when_true, Label target);
    // A conditional jump on the operand on top (after a logical not when
    // `negated`, whose instruction is then `exit_pc`); false, with nothing
    // written, when it has no way.
    bool truth_jump_native(std::uint32_t exit_pc, Instruction const& jump, bool negated);
    bool nullish_jump_native(std::uint32_t pc, Instruction const& ins);

    // ---- the instructions it writes itself; false, with nothing
    // written, for one it leaves to the baseline's template
    bool analyze();
    bool native(std::uint32_t pc);
    bool binary_native(std::uint32_t pc, Instruction const& ins);
    bool call_native(std::uint32_t pc, Instruction const& ins);
    // A call of the one small plain function its site has called, written
    // here in the call's place; false, with nothing written, when the
    // callee is not one for that or any instruction of it has no way of
    // this compiler's own.
    bool inline_call(std::uint32_t pc, Instruction const& ins);
    // A call of the one built-in its site has called that has a common
    // case of its own (Function::quick), made as the baseline makes it.
    bool quick_native(std::uint32_t pc, Instruction const& ins);
    bool global_native(std::uint32_t pc, Instruction const& ins);
    bool member_native(std::uint32_t pc, Instruction const& ins);
    bool return_native(std::uint32_t pc);
    Remembered const* remembered(JsString const* name, bool member, std::uint8_t base);
    void remember(JsString const* name, bool member, std::uint8_t base, Reg value);
    // rax a slot's value that is no description waiting to be made, else out.
    void require_made_in(Reg value, Label exit);
    // The place `place` (in rdx, used) of a dictionary's table (the shape in
    // `shape`, used) still holding `name` as a data property at the slot the
    // site's answer (rax) names, else out. `spare` is used.
    void require_place(Reg shape, Reg spare, JsString const* name, Label exit);

    Code const& m_baseline;
    // The block whose instruction is being written, and its sites: this
    // one's, or those of a callee written into it.
    CodeBlock const* m_code;
    FeedbackVector* m_sites;
    Inlined m_inlined;
    std::vector<Slot> m_outer_locals;
    Label m_trampoline;
    Flow m_flow;
    std::vector<bool> m_entered;
    std::vector<bool> m_bound;
    std::unordered_map<std::uint64_t, Merge> m_merges;
    std::vector<Label> m_inline_at; // a written-in callee's instructions that are jumped to
    Flow const* m_inline_flow = nullptr;
    std::uint32_t m_inline_serial = 0;
    // Code written after the instructions' own: the seldom-taken halves of
    // tests (each a function of registers and labels alone).
    std::vector<std::function<void()>> m_late;
    std::vector<Slot> m_stack;
    std::vector<Slot> m_locals;
    GprState m_gpr[16] {};
    XmmState m_xmm[16] {};
    std::vector<Exit> m_exits;
    std::vector<Remembered> m_remembered;
    // Where each instruction's code begins (offsets, with the instruction),
    // for the perf map.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> m_starts;
    std::uint32_t m_body_end = 0;
    std::vector<std::uint64_t> m_exit_counts;
    std::vector<std::string> m_exit_names;
    std::vector<Cell*> m_embedded;
    Label m_exit_common;
    std::uint64_t m_version = 0;
    std::uint32_t m_clock = 0;
    std::uint32_t m_skip = None;
    bool m_synced = true;
    bool m_failed = false;
};

void Optimizer::load_constant(Reg into, Slot const& slot)
{
    if (slot.source != nullptr) {
        a.mov_imm64(into, reinterpret_cast<std::uint64_t>(slot.source));
        if (slot.source32) {
            a.mov32(into, Mem::at(into));
            a.or_(into, tag_reg);
        } else {
            a.mov(into, Mem::at(into));
        }
        return;
    }
    a.mov32(into, static_cast<std::uint32_t>(slot.bits));
    if ((slot.bits & Value::NumberTag) == Value::NumberTag)
        a.or_(into, tag_reg);
}

void Optimizer::evict_gpr(std::uint8_t g)
{
    GprState& state = m_gpr[g];
    each_slot([&](Slot& slot, Mem home) {
        if (slot.where != Slot::InGpr || slot.reg != g)
            return;
        if (!slot.synced) {
            if (state.unboxed) {
                a.or_(static_cast<Reg>(g), tag_reg);
                state.unboxed = false;
            }
            a.mov(home, static_cast<Reg>(g));
        }
        slot.where = Slot::InMemory;
        slot.synced = true;
        slot.known = state.known;
    });
    state.refs = 0;
    state.held = false;
    touch();
}

void Optimizer::evict_xmm(std::uint8_t x)
{
    each_slot([&](Slot& slot, Mem home) {
        if (slot.where != Slot::InXmm || slot.reg != x)
            return;
        if (!slot.synced) {
            box_number(static_cast<Xmm>(x), scratch_xmm);
            a.mov(home, Reg::rax);
        }
        slot.where = Slot::InMemory;
        slot.synced = true;
        slot.known = KnownNumber | KnownNotHole;
    });
    m_xmm[x].refs = 0;
    touch();
}

Reg Optimizer::take_gpr()
{
    int chosen = -1;
    for (Reg r : value_gprs) {
        GprState const& state = m_gpr[number(r)];
        if (state.refs == 0 && !state.locked && !state.held) {
            chosen = number(r);
            break;
        }
    }
    if (chosen < 0) {
        // One only remembered, the longest ago first; then one in use.
        std::uint32_t oldest = 0xFFFFFFFFu;
        for (Reg r : value_gprs) {
            GprState const& state = m_gpr[number(r)];
            if (state.refs == 0 && !state.locked && state.stamp < oldest) {
                oldest = state.stamp;
                chosen = number(r);
            }
        }
    }
    if (chosen < 0) {
        std::uint32_t oldest = 0xFFFFFFFFu;
        for (Reg r : value_gprs) {
            GprState const& state = m_gpr[number(r)];
            if (!state.locked && state.stamp < oldest) {
                oldest = state.stamp;
                chosen = number(r);
            }
        }
        if (chosen < 0) {
            // Every register is the instruction's own: more than any
            // instruction written here takes. No code is made.
            m_failed = true;
            return value_gprs[0];
        }
        evict_gpr(static_cast<std::uint8_t>(chosen));
    }
    GprState& state = m_gpr[chosen];
    state = GprState {};
    state.stamp = ++m_clock;
    state.locked = true;
    touch();
    return static_cast<Reg>(chosen);
}

Xmm Optimizer::take_xmm()
{
    int chosen = -1;
    for (std::uint8_t x = 0; x < value_xmms; ++x) {
        if (m_xmm[x].refs == 0 && !m_xmm[x].locked) {
            chosen = x;
            break;
        }
    }
    if (chosen < 0) {
        std::uint32_t oldest = 0xFFFFFFFFu;
        for (std::uint8_t x = 0; x < value_xmms; ++x) {
            if (!m_xmm[x].locked && m_xmm[x].stamp < oldest) {
                oldest = m_xmm[x].stamp;
                chosen = x;
            }
        }
        if (chosen < 0) {
            m_failed = true;
            return Xmm::xmm0;
        }
        evict_xmm(static_cast<std::uint8_t>(chosen));
    }
    XmmState& state = m_xmm[chosen];
    state = XmmState {};
    state.stamp = ++m_clock;
    state.locked = true;
    touch();
    return static_cast<Xmm>(chosen);
}

void Optimizer::spill_all()
{
    for (Reg r : value_gprs) {
        if (m_gpr[number(r)].refs != 0)
            evict_gpr(number(r));
    }
    for (std::uint8_t x = 0; x < value_xmms; ++x) {
        if (m_xmm[x].refs != 0)
            evict_xmm(x);
    }
    each_slot([&](Slot& slot, Mem home) {
        if (slot.where != Slot::Constant)
            return;
        if (!slot.synced) {
            load_constant(Reg::rax, slot);
            a.mov(home, Reg::rax);
        }
        slot.known = known_of(slot.bits);
        slot.where = Slot::InMemory;
        slot.synced = true;
    });
    for (GprState& state : m_gpr) {
        state.held = false;
        state.unary = nullptr;
        state.binary = nullptr;
    }
    m_remembered.clear();
    touch();
}

void Optimizer::sync_all()
{
    if (m_synced)
        return;
    spill_all();
    a.lea(top_reg, stack_home(m_stack.size()));
    ++m_version;
    m_synced = true;
}

void Optimizer::start_synced(int depth)
{
    m_stack.assign(static_cast<std::size_t>(depth < 0 ? 0 : depth), Slot {});
    m_locals.assign(m_block.register_count, Slot {});
    for (GprState& state : m_gpr) {
        std::uint32_t const stamp = state.stamp;
        state = GprState {};
        state.stamp = stamp;
    }
    for (XmmState& state : m_xmm) {
        std::uint32_t const stamp = state.stamp;
        state = XmmState {};
        state.stamp = stamp;
    }
    m_remembered.clear();
    ++m_version;
    m_synced = true;
}

void Optimizer::bind(Slot& slot, Mem home)
{
    Reg const r = take_gpr();
    a.mov(r, home);
    GprState& state = m_gpr[number(r)];
    state.known = slot.known;
    state.refs = 1;
    slot.where = Slot::InGpr;
    slot.reg = number(r);
    touch();
}

Reg Optimizer::as_boxed(Slot& slot, Mem home)
{
    if (slot.where == Slot::InMemory)
        bind(slot, home);
    switch (slot.where) {
    case Slot::InGpr: {
        GprState& state = m_gpr[slot.reg];
        if (state.unboxed) {
            a.or_(static_cast<Reg>(slot.reg), tag_reg);
            state.unboxed = false;
            touch();
        }
        state.locked = true;
        return static_cast<Reg>(slot.reg);
    }
    case Slot::Constant: {
        Reg const r = take_gpr();
        load_constant(r, slot);
        return r;
    }
    default:
        break;
    }
    Reg const r = take_gpr();
    box_number(static_cast<Xmm>(slot.reg), scratch_xmm);
    a.mov(r, Reg::rax);
    return r;
}

Reg Optimizer::as_int32(Slot& slot, Mem home, std::uint32_t pc)
{
    if (slot.where == Slot::InMemory)
        bind(slot, home);
    switch (slot.where) {
    case Slot::InGpr: {
        GprState& state = m_gpr[slot.reg];
        Reg const r = static_cast<Reg>(slot.reg);
        state.locked = true;
        if (state.unboxed)
            return r;
        if ((state.known & KnownInt32) == 0) {
            Label const exit = exit_at(pc);
            a.cmp(r, tag_reg);
            a.j(Cond::Below, exit);
        }
        a.mov32(r, r);
        state.unboxed = true;
        state.known |= KnownInt32 | KnownNumber | KnownNotHole;
        touch();
        return r;
    }
    case Slot::Constant: {
        Reg const r = take_gpr();
        if (slot.source != nullptr) {
            a.mov_imm64(r, reinterpret_cast<std::uint64_t>(slot.source));
            a.mov32(r, Mem::at(r));
        } else {
            a.mov32(r, static_cast<std::uint32_t>(slot.bits));
        }
        return r;
    }
    default:
        break;
    }
    // A double that is an int32's worth (what a floor leaves): its 32 bits.
    Xmm const x = static_cast<Xmm>(slot.reg);
    m_xmm[slot.reg].locked = true;
    Reg const r = take_gpr();
    Label const exit = exit_at(pc);
    a.cvttsd2si(r, x);
    a.xorpd(scratch_xmm, scratch_xmm);
    a.cvtsi2sd(scratch_xmm, r);
    a.ucomisd(scratch_xmm, x);
    a.j(Cond::NotEqual, exit);
    a.j(Cond::Parity, exit);
    return r;
}

Xmm Optimizer::as_double(Slot& slot, Mem home, std::uint32_t pc)
{
    if (slot.where == Slot::InMemory)
        bind(slot, home);
    switch (slot.where) {
    case Slot::InXmm:
        m_xmm[slot.reg].locked = true;
        return static_cast<Xmm>(slot.reg);
    case Slot::Constant: {
        Xmm const x = take_xmm();
        if ((slot.bits & Value::NumberTag) == Value::NumberTag) {
            if (slot.source != nullptr) {
                a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(slot.source));
                a.mov32(Reg::rax, Mem::at(Reg::rax));
            } else {
                a.mov32(Reg::rax, static_cast<std::uint32_t>(slot.bits));
            }
            a.xorpd(x, x);
            a.cvtsi2sd(x, Reg::rax);
        } else {
            a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(slot.source));
            a.mov(Reg::rax, Mem::at(Reg::rax));
            a.lea(Reg::rax, Mem::at_index(Reg::rax, tag_reg, 1));
            a.movq(x, Reg::rax);
        }
        return x;
    }
    default:
        break;
    }
    std::uint8_t const g = slot.reg;
    GprState& state = m_gpr[g];
    Reg const r = static_cast<Reg>(g);
    state.locked = true;
    Xmm const x = take_xmm();
    if (state.unboxed || (state.known & KnownInt32) != 0) {
        // An int32 stays one; the double is the instruction's own.
        a.xorpd(x, x);
        a.cvtsi2sd(x, r);
        return x;
    }
    Label const is_int = a.label();
    Label const done = a.label();
    Label const exit = exit_at(pc);
    a.cmp(r, tag_reg);
    a.j(Cond::AboveOrEqual, is_int);
    if ((state.known & KnownNumber) == 0) {
        a.test(r, tag_reg);
        a.j(Cond::Equal, exit);
    }
    a.lea(Reg::rax, Mem::at_index(r, tag_reg, 1));
    a.movq(x, Reg::rax);
    a.jmp(done);
    a.bind(is_int);
    a.xorpd(x, x);
    a.cvtsi2sd(x, r);
    a.bind(done);
    // Every slot that shared the register holds the double from here on.
    std::uint16_t moved = 0;
    each_slot([&](Slot& other, Mem) {
        if (other.where == Slot::InGpr && other.reg == g) {
            other.where = Slot::InXmm;
            other.reg = number(x);
            ++moved;
        }
    });
    m_xmm[number(x)].refs = moved;
    state.refs = 0;
    touch();
    return x;
}

Label Optimizer::exit_at(std::uint32_t pc)
{
    if (!m_exits.empty() && m_exits.back().pc == pc && m_exits.back().version == m_version)
        return m_exits.back().label;
    Exit exit;
    exit.label = a.label();
    exit.pc = pc;
    exit.version = m_version;
    exit.stack = m_stack;
    exit.locals = m_locals;
    exit.outer_locals = m_outer_locals;
    exit.inlined = m_inlined;
    for (std::size_t i = 0; i < 16; ++i)
        exit.unboxed[i] = m_gpr[i].unboxed;
    m_exits.push_back(std::move(exit));
    return m_exits.back().label;
}

Label Optimizer::slow_at(std::uint32_t pc, Reg result, std::uint32_t operands, Label back, ResultKind kind)
{
    Exit exit;
    exit.label = a.label();
    exit.pc = pc;
    exit.version = ~std::uint64_t { 0 }; // never taken for another's
    exit.stack = m_stack;
    exit.locals = m_locals;
    exit.outer_locals = m_outer_locals;
    exit.inlined = m_inlined;
    for (std::size_t i = 0; i < 16; ++i)
        exit.unboxed[i] = m_gpr[i].unboxed;
    exit.resume = true;
    exit.kind = kind;
    exit.result = number(result);
    exit.operands = operands;
    exit.back = back;
    m_exits.push_back(std::move(exit));
    return m_exits.back().label;
}

void Optimizer::forget_remembered()
{
    for (GprState& state : m_gpr)
        state.held = false;
    m_remembered.clear();
}

void Optimizer::placed(std::byte const* base, std::size_t size)
{
#if !defined(_WIN32)
    // SASHFOLD_JIT_PERF=1: a line for each instruction's code in the map
    // file perf reads, as the baseline's code has them, marked as optimized
    // (a call written into its caller counts as the Call).
    static bool const perf_map = std::getenv("SASHFOLD_JIT_PERF") != nullptr;
    if (!perf_map || m_starts.empty())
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
    std::fprintf(map, "%zx %zx %s|optimized-prologue\n", start, static_cast<std::size_t>(m_starts.front().first), name.c_str());
    for (std::size_t i = 0; i < m_starts.size(); ++i) {
        std::uint32_t const from = m_starts[i].first;
        std::uint32_t const to = i + 1 < m_starts.size() ? m_starts[i + 1].first : m_body_end;
        std::uint32_t const pc = m_starts[i].second & 0x7FFFFFFFu;
        if (to > from)
            std::fprintf(map, "%zx %zx %s|%u|%c%s\n", start + from, static_cast<std::size_t>(to - from), name.c_str(), pc,
                (m_starts[i].second & 0x80000000u) != 0 ? '~' : '+', opcode_name(m_block.code[pc].op));
    }
    std::uint32_t from = m_body_end;
    char const* part = "late";
    for (auto const& [offset, next] : m_marks) {
        if (offset > from)
            std::fprintf(map, "%zx %zx %s|optimized-%s\n", start + from, static_cast<std::size_t>(offset - from), name.c_str(), part);
        from = std::max(from, offset);
        part = next;
    }
    if (size > from)
        std::fprintf(map, "%zx %zx %s|optimized-%s\n", start + from, size - from, name.c_str(), part);
    std::fclose(map);
#else
    static_cast<void>(base);
    static_cast<void>(size);
#endif
}

void Optimizer::tail()
{
    if (m_exits.empty())
        return;
    // Each exit: the frame written as the baseline would have it before
    // the instruction — whatever was only in a register or known as a
    // constant put in its place, boxed — and on in the baseline's code at
    // that instruction, by way of the count kept of exits.
    static bool const trace = std::getenv("SASHFOLD_OPT_TRACE") != nullptr;
    if (trace)
        m_exit_counts.assign(m_exits.size(), 0);
    for (Exit const& exit : m_exits) {
        a.bind(exit.label);
        if (exit.resume) {
            // The frame as the baseline has it before the instruction, the
            // step, and back: each register that held a value the
            // instruction leaves where it was is read from the frame again
            // (the step runs C++, which keeps none of them).
            auto const put = [&](Slot const& slot, Mem home) {
                if (slot.synced)
                    return;
                switch (slot.where) {
                case Slot::Constant:
                    load_constant(Reg::rax, slot);
                    a.mov(home, Reg::rax);
                    break;
                case Slot::InGpr:
                    if (exit.unboxed[slot.reg]) {
                        a.mov32(Reg::rax, static_cast<Reg>(slot.reg));
                        a.or_(Reg::rax, tag_reg);
                        a.mov(home, Reg::rax);
                    } else {
                        a.mov(home, static_cast<Reg>(slot.reg));
                    }
                    break;
                case Slot::InXmm:
                    box_number(static_cast<Xmm>(slot.reg), scratch_xmm);
                    a.mov(home, Reg::rax);
                    break;
                case Slot::InMemory:
                    break;
                }
            };
            bool gpr_back[16] = {};
            bool xmm_back[16] = {};
            auto const take = [&](Slot const& slot, Mem home) {
                if (slot.where == Slot::InGpr && !gpr_back[slot.reg]) {
                    gpr_back[slot.reg] = true;
                    if (exit.unboxed[slot.reg])
                        a.mov32(static_cast<Reg>(slot.reg), home);
                    else
                        a.mov(static_cast<Reg>(slot.reg), home);
                } else if (slot.where == Slot::InXmm && !xmm_back[slot.reg]) {
                    xmm_back[slot.reg] = true;
                    Xmm const x = static_cast<Xmm>(slot.reg);
                    Label const is_int = a.label();
                    Label const done = a.label();
                    a.mov(Reg::rax, home);
                    a.cmp(Reg::rax, tag_reg);
                    a.j(Cond::AboveOrEqual, is_int);
                    a.lea(Reg::rax, Mem::at_index(Reg::rax, tag_reg, 1));
                    a.movq(x, Reg::rax);
                    a.jmp(done);
                    a.bind(is_int);
                    a.xorpd(x, x);
                    a.cvtsi2sd(x, Reg::rax);
                    a.bind(done);
                }
            };
            for (std::size_t i = 0; i < exit.stack.size(); ++i)
                put(exit.stack[i], outer_stack_home(i));
            for (std::size_t i = 0; i < exit.locals.size(); ++i)
                put(exit.locals[i], reg(static_cast<std::uint32_t>(i)));
            a.lea(top_reg, outer_stack_home(exit.stack.size()));
            a.mov32(Reg::rax, exit.pc);
            a.call_to(m_step_stub);
            a.cmp32(Mem::at(frame_reg, m_layout.frame_pc), static_cast<std::int32_t>(exit.pc + 1));
            a.j(Cond::NotEqual, m_dispatch);
            std::size_t const kept = exit.stack.size() - exit.operands;
            for (std::size_t i = 0; i < kept; ++i)
                take(exit.stack[i], outer_stack_home(i));
            for (std::size_t i = 0; i < exit.locals.size(); ++i)
                take(exit.locals[i], reg(static_cast<std::uint32_t>(i)));
            Label const leave = a.label();
            switch (exit.kind) {
            case ResultKind::Boxed:
                a.mov(static_cast<Reg>(exit.result), outer_stack_home(kept));
                break;
            case ResultKind::Int32:
                a.mov(Reg::rax, outer_stack_home(kept));
                a.cmp(Reg::rax, tag_reg);
                a.j(Cond::Below, leave);
                a.mov32(static_cast<Reg>(exit.result), Reg::rax);
                break;
            case ResultKind::Double: {
                Xmm const x = static_cast<Xmm>(exit.result);
                Label const is_int = a.label();
                Label const done = a.label();
                a.mov(Reg::rax, outer_stack_home(kept));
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
                break;
            }
            case ResultKind::None:
                break;
            case ResultKind::Kept:
                take(exit.stack.back(), outer_stack_home(kept));
                break;
            }
            a.jmp(exit.back);
            if (exit.kind == ResultKind::Int32 || exit.kind == ResultKind::Double) {
                // The step's answer is not what the code after it was
                // written for: on in the baseline at the next instruction
                // (the frame has everything), and the instruction marked,
                // so that the next writing leaves it to the baseline.
                a.bind(leave);
                if (m_block.exit_flags) {
                    a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(&m_block.exit_flags[exit.pc]));
                    a.or8(Mem::at(Reg::rax), 1);
                }
                a.jmp(m_exit_common);
            }
            if (trace)
                m_exit_names.push_back("(a step)");
            continue;
        }
        // The instruction marked as one this code left at (and the call
        // it was written into, as one left inside).
        if (exit.inlined.active && exit.inlined.callee != nullptr && exit.inlined.callee->exit_flags) {
            a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(&exit.inlined.callee->exit_flags[exit.pc]));
            a.or8(Mem::at(Reg::rax), 1);
        }
        if (m_block.exit_flags) {
            a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(&m_block.exit_flags[exit.inlined.active ? exit.inlined.call_pc : exit.pc]));
            a.or8(Mem::at(Reg::rax), exit.inlined.active ? 2 : 1);
        }
        if (trace) {
            auto const index = static_cast<std::size_t>(&exit - m_exits.data());
            a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(&m_exit_counts[index]));
            a.add(Mem::at(Reg::rax), 1);
            CodeBlock const& of = exit.inlined.active && exit.inlined.callee != nullptr ? *exit.inlined.callee : m_block;
            std::string name = "pc " + std::to_string(exit.pc) + " " + opcode_name(of.code[exit.pc].op);
            if (exit.inlined.active)
                name += " (in the call at pc " + std::to_string(exit.inlined.call_pc) + ")";
            m_exit_names.push_back(std::move(name));
        }
        auto const write = [&](Slot const& slot, Mem home) {
            if (slot.synced)
                return;
            switch (slot.where) {
            case Slot::Constant:
                load_constant(Reg::rax, slot);
                a.mov(home, Reg::rax);
                break;
            case Slot::InGpr:
                if (exit.unboxed[slot.reg]) {
                    a.mov32(Reg::rax, static_cast<Reg>(slot.reg));
                    a.or_(Reg::rax, tag_reg);
                    a.mov(home, Reg::rax);
                } else {
                    a.mov(home, static_cast<Reg>(slot.reg));
                }
                break;
            case Slot::InXmm:
                box_number(static_cast<Xmm>(slot.reg), scratch_xmm);
                a.mov(home, Reg::rax);
                break;
            case Slot::InMemory:
                break;
            }
        };
        Inlined const& in = exit.inlined;
        for (std::size_t i = 0; i < exit.stack.size(); ++i)
            write(exit.stack[i], stack_home(i, in));
        for (std::size_t i = 0; i < exit.locals.size(); ++i)
            write(exit.locals[i], local_home(i, in));
        for (std::size_t i = 0; i < exit.outer_locals.size(); ++i)
            write(exit.outer_locals[i], reg(static_cast<std::uint32_t>(i)));
        if (!in.active) {
            a.lea(top_reg, stack_home(exit.stack.size(), in));
            a.mov32(Mem::at(frame_reg, m_layout.frame_pc), exit.pc);
            a.jmp(m_exit_common);
            continue;
        }
        // Inside a call written into this code: this frame as it stands
        // after the Call's operands, the callee's frame made around what
        // was just written, and the callee's baseline code entered at the
        // instruction by a call, as the Call would have entered it. Its
        // Return comes back here with the result, which takes the place
        // of the call's operands; then on in this block's baseline code
        // after the Call.
        auto const operands = static_cast<std::int32_t>(in.argc + 2);
        a.lea(top_reg, outer_stack_home(in.split));
        a.mov32(Mem::at(frame_reg, m_layout.frame_pc), in.call_pc + 1);
        a.mov(Mem::at(frame_reg, m_layout.frame_stack_top), top_reg);
        a.mov(arg0, interpreter_reg);
        a.mov(arg1, frame_reg);
        a.mov_imm64(arg2, reinterpret_cast<std::uint64_t>(in.call));
        a.mov32(arg3, static_cast<std::uint32_t>(exit.stack.size() - in.split));
        a.call(address_of(m_helpers.inline_frame));
        a.mov32(Mem::at(Reg::rax, m_layout.frame_pc), exit.pc);
        a.mov(Reg::rdx, Mem::at(Reg::rbp, token_slot));
        a.mov(Mem::at(Reg::rax, m_layout.frame_native_token), Reg::rdx);
        a.mov(frame_reg, Reg::rax);
        a.mov(registers_reg, Mem::at(frame_reg, m_layout.frame_registers));
        a.mov(top_reg, Mem::at(frame_reg, m_layout.frame_stack_top));
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(in.baseline->table[exit.pc]));
        a.call_to(m_trampoline);
        a.mov(top_reg, Mem::at(frame_reg, m_layout.frame_stack_top));
        a.mov(Mem::at(top_reg, -8 * operands), Reg::rax);
        a.sub(top_reg, 8 * (operands - 1));
        a.mov32(Mem::at(frame_reg, m_layout.frame_pc), in.call_pc + 1);
        a.jmp(m_exit_common);
    }
    // The way into a callee's baseline code for the call above: the room
    // its Return gives back, then the instruction (rax).
    a.bind(m_trampoline);
    a.sub(Reg::rsp, 8 + shadow_space);
    a.jmp(Reg::rax);
    a.bind(m_exit_common);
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

bool Optimizer::analyze()
{
    // A block it cannot count (a generator's, one with a call form it does
    // not know the count of) is left to the baseline.
    if (m_block.is_generator || m_block.is_async || m_count == 0 || m_count > 4000 || !pushes() || m_block.register_count > 48)
        return false;
    m_entered.assign(m_count, false);
    m_bound.assign(m_count, false);
    return flow_of(m_block, m_flow);
}

bool Optimizer::flow_of(CodeBlock const& block, Flow& flow) const
{
    // Which instructions are jumped to — by a jump, a handler, a switch —
    // and how many operands each instruction finds, counted forward from
    // the first.
    auto const count = static_cast<std::uint32_t>(block.code.size());
    flow.leader.assign(count, false);
    flow.depth.assign(count, -1);
    flow.edges.assign(count, 0);
    flow.hard.assign(count, false);
    bool consistent = true;
    auto const lead = [&](std::uint32_t target, int depth, std::uint32_t from, bool soft) {
        if (target >= count || depth < 0) {
            consistent = false;
            return;
        }
        flow.leader[target] = true;
        if (soft && target > from && flow.edges[target] < 0xFFFF)
            ++flow.edges[target];
        else
            flow.hard[target] = true;
        if (flow.depth[target] == -1)
            flow.depth[target] = depth;
        else if (flow.depth[target] != depth)
            consistent = false;
    };
    auto const lead_unreached = [&](std::uint32_t target) {
        if (target < count) {
            flow.leader[target] = true;
            flow.hard[target] = true;
        }
    };
    for (Handler const& handler : block.handlers)
        lead(handler.target, static_cast<int>(handler.stack_depth) + 1, 0, false);
    flow.depth[0] = flow.depth[0] == -1 ? 0 : flow.depth[0];
    for (std::uint32_t pc = 0; pc < count && consistent; ++pc) {
        Instruction const& ins = block.code[pc];
        int const depth = flow.depth[pc];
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
                lead(ins.a, depth, pc, true);
            else
                lead_unreached(ins.a);
            falls = false;
            break;
        case Opcode::JumpIfTrue:
        case Opcode::JumpIfFalse:
        case Opcode::JumpIfTrueKeep:
        case Opcode::JumpIfFalseKeep:
        case Opcode::JumpIfNullish:
        case Opcode::JumpIfNotNullishKeep:
        case Opcode::JumpIfNotUndefined:
        case Opcode::JumpIfEmpty:
            if (depth >= 0)
                lead(ins.a, depth + effect, pc, true);
            else
                lead_unreached(ins.a);
            break;
        case Opcode::ForOfNext:
            if (depth >= 0)
                lead(ins.a, depth, pc, false);
            else
                lead_unreached(ins.a);
            break;
        case Opcode::Switch:
            if (ins.b >= block.jump_tables.size())
                return false;
            for (std::uint32_t const target : block.jump_tables[ins.b]) {
                if (target >= count)
                    continue; // a token no jump was made for
                if (depth >= 0)
                    lead(target, depth, pc, false);
                else
                    lead_unreached(target);
            }
            falls = false;
            break;
        case Opcode::Return:
        case Opcode::Throw:
            falls = false;
            break;
        default:
            break;
        }
        if (effect == Var)
            return false;
        if (pc + 1 < count && falls && depth >= 0) {
            int const next = depth + effect;
            if (next < 0 || (flow.depth[pc + 1] != -1 && flow.depth[pc + 1] != next))
                consistent = false;
            flow.depth[pc + 1] = next;
        }
    }
    return consistent;
}

void Optimizer::body()
{
    start_synced(0);
    bool dead = false; // nothing falls into the instruction at hand
    bool tracking = false; // the operand stack is known, slot by slot
    for (std::uint32_t pc = 0; pc < m_count && !m_failed; ++pc) {
        Instruction const& ins = m_block.code[pc];
        if (pc == m_skip) {
            // A jump written with the instruction before it (the code
            // goes on past it as it stands): entered only in the
            // baseline's code.
            continue;
        }
        int const depth = m_flow.depth[pc];
        bool merge = false;
        if (dead) {
            // Reached by jumps alone.
            merge = depth >= 0 && merged(pc, m_flow);
            if (merge)
                start_merged(pc, depth);
            else
                start_synced(depth);
            dead = false;
        } else if (m_flow.leader[pc] && tracking && depth >= 0 && merged(pc, m_flow)) {
            // Reached by jumps this compiler wrote and by the code before
            // it: everything in the frame, as the jumps left it, and known
            // as all of them know it.
            merge = true;
            spill_all();
            note_edge(pc);
            start_merged(pc, depth);
        } else if (m_flow.leader[pc] || !tracking) {
            sync_all();
        }
        m_starts.emplace_back(static_cast<std::uint32_t>(a.size()), pc);
        if (merge) {
            // (Not a place the code is entered at from outside: what the
            // jumps knew is no more than this code's own guards made so.)
            a.bind(m_at[pc]);
            m_bound[pc] = true;
            tracking = true;
        } else if (m_synced) {
            a.bind(m_at[pc]);
            m_bound[pc] = true;
            m_entered[pc] = true;
            start_synced(depth);
            tracking = depth >= 0;
        }
        bool written = false;
        if (tracking) {
            written = native(pc);
            unlock_all();
        }
        if (written) {
            ++m_inline;
        } else {
            m_starts.back().second |= 0x80000000u; // (the perf map marks it as the baseline's template)
            sync_all();
            if (!m_bound[pc]) {
                a.bind(m_at[pc]);
                m_bound[pc] = true;
                m_entered[pc] = true;
            }
            if (instruction(pc)) {
                ++m_inline;
            } else {
                call_step(pc);
                if (pc + 1 < m_count) {
                    a.cmp32(Mem::at(frame_reg, m_layout.frame_pc), static_cast<std::int32_t>(pc + 1));
                    a.j(Cond::NotEqual, m_dispatch);
                }
            }
            // The frame has everything, the top is where the template
            // left it, and the count of operands is the next instruction's.
            m_synced = true;
            tracking = false;
        }
        switch (ins.op) {
        case Opcode::Jump:
        case Opcode::Return:
        case Opcode::Throw:
        case Opcode::Switch:
            dead = true;
            break;
        default:
            break;
        }
    }
    a.jmp(m_dispatch);
    m_body_end = static_cast<std::uint32_t>(a.size());
    for (auto const& late : m_late)
        late();
}

void Optimizer::flush_all()
{
    each_slot([&](Slot& slot, Mem home) {
        if (slot.synced)
            return;
        switch (slot.where) {
        case Slot::Constant:
            load_constant(Reg::rax, slot);
            a.mov(home, Reg::rax);
            break;
        case Slot::InGpr:
            if (m_gpr[slot.reg].unboxed) {
                a.mov32(Reg::rax, static_cast<Reg>(slot.reg));
                a.or_(Reg::rax, tag_reg);
                a.mov(home, Reg::rax);
            } else {
                a.mov(home, static_cast<Reg>(slot.reg));
            }
            break;
        case Slot::InXmm:
            box_number(static_cast<Xmm>(slot.reg), scratch_xmm);
            a.mov(home, Reg::rax);
            break;
        case Slot::InMemory:
            break;
        }
        slot.synced = true;
    });
    a.lea(top_reg, stack_home(m_stack.size()));
    touch();
}

void Optimizer::note_edge_key(std::uint64_t key)
{
    Merge& merge = m_merges[key];
    std::vector<std::uint8_t> now;
    now.reserve(m_stack.size() + m_locals.size() + m_outer_locals.size());
    each_slot([&](Slot& slot, Mem) { now.push_back(known_of(slot)); });
    if (merge.noted == 0) {
        merge.known = std::move(now);
    } else if (merge.known.size() != now.size()) {
        std::fill(merge.known.begin(), merge.known.end(), std::uint8_t { 0 });
    } else {
        for (std::size_t i = 0; i < now.size(); ++i)
            merge.known[i] &= now[i];
    }
    ++merge.noted;
}

bool Optimizer::merged(std::uint32_t pc, Flow const& flow) const
{
    if (flow.hard[pc] || flow.edges[pc] == 0)
        return false;
    auto const found = m_merges.find(merge_key(pc));
    return found != m_merges.end() && found->second.noted >= flow.edges[pc];
}

void Optimizer::start_merged_key(std::uint64_t key, int depth)
{
    Inlined const in = m_inlined;
    std::size_t const outer = m_outer_locals.size();
    std::size_t const locals = m_locals.size();
    start_synced(0);
    m_stack.assign((in.active ? in.split : 0u) + static_cast<std::size_t>(depth), Slot {});
    m_locals.assign(locals, Slot {});
    m_outer_locals.assign(outer, Slot {});
    m_synced = false; // the top is wherever the jumps left it
    auto const found = m_merges.find(key);
    if (found == m_merges.end())
        return;
    std::vector<std::uint8_t> const& known = found->second.known;
    if (known.size() != m_stack.size() + m_locals.size() + m_outer_locals.size())
        return;
    std::size_t i = 0;
    each_slot([&](Slot& slot, Mem) { slot.known = known[i++]; });
}

void Optimizer::branch_on_double(Xmm x, bool when_true, Label target)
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

void Optimizer::branch_on_truth(Reg r, bool unboxed, std::uint8_t known, bool when_true, Label target, Label exit)
{
    if (unboxed || (known & KnownInt32) != 0) {
        a.test32(r, r);
        a.j(when_true ? Cond::NotEqual : Cond::Equal, target);
        return;
    }
    if ((known & KnownBoolean) != 0) {
        a.cmp(r, static_cast<std::int32_t>(Value::ValueTrue));
        a.j(when_true ? Cond::Equal : Cond::NotEqual, target);
        return;
    }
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

bool Optimizer::truth_jump_native(std::uint32_t exit_pc, Instruction const& jump, bool negated)
{
    bool const keep = jump.op == Opcode::JumpIfTrueKeep || jump.op == Opcode::JumpIfFalseKeep;
    bool const jump_if_true = jump.op == Opcode::JumpIfTrue || jump.op == Opcode::JumpIfTrueKeep;
    // Taken when the operand itself is this:
    bool const when_true = jump_if_true != negated;
    if (m_stack.empty() || jump.a >= count())
        return false;
    std::uint32_t const jump_pc = static_cast<std::uint32_t>(&jump - m_code->code.data());
    if (m_inlined.active && jump.a <= jump_pc)
        return false;
    Slot& condition = top();
    if (condition.where == Slot::Constant) {
        // One the code knows: the jump taken always, or never.
        std::uint64_t const bits = condition.bits;
        bool truthy = false;
        if (bits == Value::ValueTrue)
            truthy = true;
        else if (bits == Value::ValueFalse || bits == Value::ValueUndefined || bits == Value::ValueNull)
            truthy = false;
        else if ((bits & Value::NumberTag) == Value::NumberTag)
            truthy = static_cast<std::uint32_t>(bits) != 0;
        else
            return false;
        if (negated || !keep) {
            drop();
            if (keep)
                push_constant(truthy != negated ? Value::ValueTrue : Value::ValueFalse);
        }
        if (truthy == when_true) {
            flush_all();
            note_edge(jump.a);
            a.jmp(target_label(jump.a));
        }
        return true;
    }
    Label const target = target_label(jump.a);
    if (condition.where == Slot::InXmm) {
        Xmm const x = as_double(condition, top_home(), exit_pc);
        if (negated || !keep) {
            drop();
            // (After a not, the value kept where the jump is taken is the
            // boolean the not made: true for JumpIfTrueKeep, else false.)
            if (keep)
                push_constant(jump_if_true ? Value::ValueTrue : Value::ValueFalse);
        }
        flush_all();
        branch_on_double(x, when_true, target);
        note_edge(jump.a);
        if (keep && negated) {
            top().bits = jump_if_true ? Value::ValueFalse : Value::ValueTrue;
            top().synced = false;
            touch();
        }
        return true;
    }
    if (condition.where == Slot::InMemory)
        bind(condition, top_home());
    std::uint8_t const g = condition.reg;
    Reg const r = static_cast<Reg>(g);
    m_gpr[g].locked = true;
    bool const unboxed = m_gpr[g].unboxed;
    std::uint8_t const known = m_gpr[g].known;
    bool const simple = unboxed || (known & (KnownInt32 | KnownBoolean)) != 0;
    // (Made before the operand is taken off: the baseline starts the
    // instruction over with it.)
    Label const exit = simple ? Label {} : exit_at(exit_pc);
    if (negated || !keep) {
        drop();
        if (keep)
            push_constant(jump_if_true ? Value::ValueTrue : Value::ValueFalse);
    }
    flush_all();
    branch_on_truth(r, unboxed, known, when_true, target, exit);
    note_edge(jump.a);
    if (keep && negated) {
        top().bits = jump_if_true ? Value::ValueFalse : Value::ValueTrue;
        top().synced = false;
        touch();
    }
    return true;
}

bool Optimizer::nullish_jump_native(std::uint32_t pc, Instruction const& ins)
{
    // JumpIfNullish, JumpIfNotUndefined and JumpIfEmpty take their operand
    // off; JumpIfNotNullishKeep leaves it.
    if (m_stack.empty() || ins.a >= count() || (m_inlined.active && ins.a <= pc))
        return false;
    Slot& value = top();
    bool const keep = ins.op == Opcode::JumpIfNotNullishKeep;
    Label const target = target_label(ins.a);
    std::uint8_t const known = known_of(value);
    bool plain = value.where == Slot::InXmm || (known & (KnownNumber | KnownBoolean | KnownObject)) != 0;
    bool taken = false; // (when `plain`: a value that is none of null, undefined and the hole)
    if (value.where == Slot::Constant) {
        std::uint64_t const bits = value.bits;
        plain = true;
        switch (ins.op) {
        case Opcode::JumpIfNullish:
            taken = bits == Value::ValueUndefined || bits == Value::ValueNull;
            break;
        case Opcode::JumpIfNotNullishKeep:
            taken = !(bits == Value::ValueUndefined || bits == Value::ValueNull);
            break;
        case Opcode::JumpIfNotUndefined:
            taken = bits != Value::ValueUndefined;
            break;
        default:
            taken = bits == Value::ValueEmpty;
            break;
        }
    } else if (plain) {
        taken = ins.op == Opcode::JumpIfNotNullishKeep || ins.op == Opcode::JumpIfNotUndefined;
    }
    if (plain) {
        if (!keep)
            drop();
        if (taken) {
            flush_all();
            note_edge(ins.a);
            a.jmp(target);
        }
        return true;
    }
    if (value.where == Slot::InMemory)
        bind(value, top_home());
    Reg const r = static_cast<Reg>(value.reg);
    m_gpr[value.reg].locked = true;
    if (!keep)
        drop();
    flush_all();
    if (ins.op == Opcode::JumpIfNullish || ins.op == Opcode::JumpIfNotNullishKeep) {
        a.mov(Reg::rax, r);
        a.and_(Reg::rax, ~static_cast<std::int32_t>(Value::UndefinedTag));
        a.cmp(Reg::rax, static_cast<std::int32_t>(Value::ValueNull));
        a.j(ins.op == Opcode::JumpIfNullish ? Cond::Equal : Cond::NotEqual, target);
    } else if (ins.op == Opcode::JumpIfNotUndefined) {
        a.cmp(r, static_cast<std::int32_t>(Value::ValueUndefined));
        a.j(Cond::NotEqual, target);
    } else {
        a.test(r, r);
        a.j(Cond::Equal, target);
    }
    note_edge(ins.a);
    return true;
}

Optimizer::Remembered const* Optimizer::remembered(JsString const* name, bool member, std::uint8_t base)
{
    for (Remembered const& entry : m_remembered) {
        if (entry.name != name || entry.member != member)
            continue;
        if (member && (entry.base != base || m_gpr[base].stamp != entry.base_stamp))
            continue;
        GprState const& state = m_gpr[entry.reg];
        if (state.stamp == entry.stamp && state.held && !state.unboxed)
            return &entry;
    }
    return nullptr;
}

void Optimizer::remember(JsString const* name, bool member, std::uint8_t base, Reg value)
{
    if (m_remembered.size() >= 16)
        return;
    Remembered entry;
    entry.name = name;
    entry.member = member;
    entry.base = base;
    entry.base_stamp = m_gpr[base].stamp;
    entry.reg = number(value);
    entry.stamp = m_gpr[number(value)].stamp;
    m_gpr[number(value)].held = true;
    m_remembered.push_back(entry);
}

void Optimizer::require_made_in(Reg value, Label exit)
{
    // A mark has neither a number's tag nor the low bit, has the other
    // tag, and is above the few plain values that have it too.
    Label const made = a.label();
    a.lea(Reg::rdx, Mem::at(tag_reg, 1));
    a.test(value, Reg::rdx);
    a.j(Cond::NotEqual, made);
    a.mov(Reg::rdx, value);
    a.and_(Reg::rdx, static_cast<std::int32_t>(Value::OtherTag));
    a.j(Cond::Equal, made);
    a.cmp(value, 0xf);
    a.j(Cond::Above, exit);
    a.bind(made);
}

void Optimizer::require_place(Reg shape, Reg spare, JsString const* name, Label exit)
{
    constexpr auto entry_slot = static_cast<std::int32_t>(offsetof(PropertyEntry, slot));
    constexpr auto entry_version = static_cast<std::int32_t>(offsetof(PropertyEntry, version));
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
}

bool Optimizer::global_native(std::uint32_t pc, Instruction const& ins)
{
    // A global name whose site has one answer: the answer's own tests, in
    // line; anything they do not pass leaves for the baseline. The value
    // is remembered, so that the next read of the name in this run of
    // instructions (which runs nothing that could change it) is no read.
    if (!m_layout.lookups || ins.site == no_site || m_sites == nullptr || ins.a >= m_code->names.size())
        return false;
    PropertySite& site = m_sites->property(ins.site);
    JsString* const name = m_code->names[ins.a];
    if (site.state != PropertySite::Monomorphic)
        return false;
    CacheKind const kind = site.first.kind;
    if (kind != CacheKind::GlobalData && kind != CacheKind::GlobalLexical)
        return false;
    if (Remembered const* const known = remembered(name, false, 0)) {
        GprState const& state = m_gpr[known->reg];
        push_gpr(static_cast<Reg>(known->reg), state.unboxed, state.known);
        return true;
    }
    constexpr auto entry_shape = static_cast<std::int32_t>(offsetof(PropertyEntry, shape));
    constexpr auto entry_other = static_cast<std::int32_t>(offsetof(PropertyEntry, other));
    constexpr auto entry_slot = static_cast<std::int32_t>(offsetof(PropertyEntry, slot));
    constexpr auto entry_stamp = static_cast<std::int32_t>(offsetof(PropertyEntry, stamp));
    constexpr auto entry_kind = static_cast<std::int32_t>(offsetof(PropertyEntry, kind));
    constexpr auto site_state = static_cast<std::int32_t>(offsetof(PropertySite, state));
    Reg const value = take_gpr();
    Reg const shape = take_gpr();
    Reg const spare = take_gpr();
    Label const exit = exit_at(pc);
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
        require_place(shape, spare, name, exit);
        a.bind(shared);
        a.mov32(Reg::rdx, Mem::at(Reg::rax, entry_slot));
        a.mov(value, Mem::at(value, m_layout.object_slots));
        a.mov(value, Mem::at_index(value, Reg::rdx, 8));
        require_made_in(value, exit);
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
    push_gpr(value, false, KnownNotHole);
    remember(name, false, 0, value);
    return true;
}

bool Optimizer::member_native(std::uint32_t pc, Instruction const& ins)
{
    // A named read whose site has one answer, the object's own data
    // property (of a shared shape, or at its place in a dictionary's).
    if (!m_layout.lookups || ins.site == no_site || m_sites == nullptr || ins.a >= m_code->names.size())
        return false;
    PropertySite& site = m_sites->property(ins.site);
    JsString* const name = m_code->names[ins.a];
    if (left_at(pc)) {
        // Left here before: the way that looks further and takes what it
        // does not find to the step (which a call written in cannot).
        return !m_inlined.active && site.state != PropertySite::Empty && member_many_native(pc, ins, site, name);
    }
    if (site.state == PropertySite::Monomorphic && site.first.kind == CacheKind::ArrayLength && m_layout.arrays) {
        // An array's length: an int32 while it is in their range.
        Slot& array = top();
        if (array.where == Slot::Constant || array.where == Slot::InXmm || (array.where == Slot::InGpr && m_gpr[array.reg].unboxed))
            return false;
        if (array.where == Slot::InMemory)
            bind(array, top_home());
        std::uint8_t const g = array.reg;
        Reg const object = static_cast<Reg>(g);
        m_gpr[g].locked = true;
        Reg const length = take_gpr();
        Label const exit = exit_at(pc);
        if ((m_gpr[g].known & KnownObject) == 0)
            require_object(object, Reg::rax, exit);
        a.cmp8(Mem::at(object, m_layout.object_class), m_layout.class_array);
        a.j(Cond::NotEqual, exit);
        a.mov32(length, Mem::at(object, m_layout.array_length));
        a.test32(length, length);
        a.j(Cond::Sign, exit);
        m_gpr[g].known |= KnownObject | KnownNotHole;
        drop();
        push_gpr(length, true, KnownInt32 | KnownNumber | KnownNotHole);
        return true;
    }
    if (site.state == PropertySite::Polymorphic || site.state == PropertySite::Megamorphic)
        return member_many_native(pc, ins, site, name);
    if (site.state != PropertySite::Monomorphic || (site.first.kind != CacheKind::OwnData && site.first.kind != CacheKind::ProtoData)) {
        static bool const trace = std::getenv("SASHFOLD_OPT_TRACE") != nullptr;
        if (trace)
            std::fprintf(stderr, "opt: read of %s at %u of the function at %u is the baseline's: state %u, kind %u, count %u\n",
                name->to_utf8().c_str(), pc, m_code->function != nullptr ? m_code->function->source_start : 0u, site.state,
                static_cast<unsigned>(site.first.kind), site.count);
        return false;
    }
    bool const inherited = site.first.kind == CacheKind::ProtoData;
    if (inherited && m_layout.prototype_epoch == nullptr)
        return false;
    Slot& base = top();
    if (base.where == Slot::Constant || base.where == Slot::InXmm || (base.where == Slot::InGpr && m_gpr[base.reg].unboxed))
        return false;
    if (base.where == Slot::InMemory)
        bind(base, top_home());
    std::uint8_t const b = base.reg;
    if (Remembered const* const known = remembered(name, true, b)) {
        std::uint8_t const v = known->reg;
        bool const unboxed = m_gpr[v].unboxed;
        std::uint8_t const what = m_gpr[v].known;
        drop();
        push_gpr(static_cast<Reg>(v), unboxed, what);
        return true;
    }
    if (embeddable(site.first)) {
        // The one shape the site has seen, compared by its address, and
        // the property read from where that shape keeps it.
        Reg const object = static_cast<Reg>(b);
        m_gpr[b].locked = true;
        Reg const value = take_gpr();
        Label const exit = exit_at(pc);
        if ((m_gpr[b].known & KnownObject) == 0)
            require_object(object, Reg::rax, exit);
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(site.first.shape));
        a.cmp(Reg::rax, Mem::at(object, m_layout.object_shape));
        a.j(Cond::NotEqual, exit);
        read_answer(site.first, object, value, exit);
        require_made_in(value, exit);
        m_gpr[b].known |= KnownObject | KnownNotHole;
        drop();
        push_gpr(value, false, KnownNotHole);
        remember(name, true, b, value);
        return true;
    }
    constexpr auto entry_shape = static_cast<std::int32_t>(offsetof(PropertyEntry, shape));
    constexpr auto entry_slot = static_cast<std::int32_t>(offsetof(PropertyEntry, slot));
    constexpr auto entry_kind = static_cast<std::int32_t>(offsetof(PropertyEntry, kind));
    constexpr auto site_state = static_cast<std::int32_t>(offsetof(PropertySite, state));
    Reg const object = static_cast<Reg>(b);
    m_gpr[b].locked = true;
    Reg const value = take_gpr();
    Reg const shape = take_gpr();
    Reg const spare = take_gpr();
    Label const exit = exit_at(pc);
    Label const shared = a.label();
    if ((m_gpr[b].known & KnownObject) == 0)
        require_object(object, Reg::rax, exit);
    a.mov(shape, Mem::at(object, m_layout.object_shape));
    a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(&site));
    a.cmp8(Mem::at(Reg::rax, site_state), PropertySite::Monomorphic);
    a.j(Cond::NotEqual, exit);
    a.cmp(shape, Mem::at(Reg::rax, entry_shape));
    a.j(Cond::NotEqual, exit);
    a.cmp8(Mem::at(Reg::rax, entry_kind), static_cast<std::uint8_t>(site.first.kind));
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
    require_made_in(value, exit);
    m_gpr[b].known |= KnownObject | KnownNotHole;
    drop();
    push_gpr(value, false, KnownNotHole);
    remember(name, true, b, value);
    return true;
}

bool Optimizer::embeddable(PropertyEntry const& entry) const
{
    if (entry.shape == nullptr || entry.shape->is_dictionary())
        return false;
    if (entry.kind == CacheKind::OwnData)
        return true;
    return entry.kind == CacheKind::ProtoData && entry.other != nullptr && m_layout.prototype_epoch != nullptr;
}

void Optimizer::read_answer(PropertyEntry const& entry, Reg object, Reg value, Label stale)
{
    m_embedded.push_back(entry.shape);
    auto const at = static_cast<std::int32_t>(8 * entry.slot);
    if (entry.kind == CacheKind::OwnData) {
        a.mov(value, Mem::at(object, m_layout.object_slots));
        a.mov(value, Mem::at(value, at));
        return;
    }
    // A prototype's: good while the heap's prototype epoch stands where
    // the answer was made.
    m_embedded.push_back(entry.other);
    a.mov_imm64(Reg::rdx, reinterpret_cast<std::uint64_t>(m_layout.prototype_epoch));
    a.mov32(Reg::rdx, Mem::at(Reg::rdx));
    a.cmp32(Reg::rdx, static_cast<std::int32_t>(entry.stamp));
    a.j(Cond::NotEqual, stale);
    a.mov_imm64(value, reinterpret_cast<std::uint64_t>(entry.other));
    a.mov(value, Mem::at(value, m_layout.object_slots));
    a.mov(value, Mem::at(value, at));
}

bool Optimizer::member_many_native(std::uint32_t pc, Instruction const& ins, PropertySite& site, JsString* name)
{
    // A named read whose site has seen several shapes, or whose one shape
    // turned out not to be the only one: the answers the site has now
    // compared by their shapes' addresses, then the ones it has come by
    // since, then the interpreter's cache for sites of many shapes (as
    // the baseline's lookup routine looks); an own or an inherited data
    // property read here, anything else by the step.
    static_cast<void>(ins);
    if (m_inlined.active || m_layout.stub_slots == nullptr || m_layout.prototype_epoch == nullptr)
        return false;
    Slot& base = top();
    if (base.where == Slot::Constant || base.where == Slot::InXmm || (base.where == Slot::InGpr && m_gpr[base.reg].unboxed))
        return false;
    if (base.where == Slot::InMemory)
        bind(base, top_home());
    std::uint8_t const b = base.reg;
    Reg const object = static_cast<Reg>(b);
    m_gpr[b].locked = true;
    Reg const value = take_gpr();
    Reg const shape = take_gpr();
    Reg const spare = take_gpr();
    forget_remembered();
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
    // (A site of many keeps the few it had, each emptied when its shape dies.)
    if (site.state == PropertySite::Monomorphic) {
        now[had++] = site.first;
    } else if (site.more != nullptr) {
        for (std::uint8_t i = 0; i < site.count && i < PropertySite::width; ++i)
            now[had++] = site.more[i];
    }
    Label const back = a.label();
    Label const slow = slow_at(pc, value, 1, back);
    Label const found = a.label();
    Label const probe = a.label();
    Label const second = a.label();
    Label const other_kind = a.label();
    Label const made = a.label();
    if ((m_gpr[b].known & KnownObject) == 0)
        require_object(object, Reg::rax, slow);
    a.mov(shape, Mem::at(object, m_layout.object_shape));
    for (std::uint8_t i = 0; i < had; ++i) {
        if (!embeddable(now[i]))
            continue;
        Label const next = a.label();
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(now[i].shape));
        a.cmp(shape, Reg::rax);
        a.j(Cond::NotEqual, next);
        read_answer(now[i], object, value, slow);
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
        a.jmp(slow);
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
        std::int32_t const at = 48 * slot;
        Label const next = slot == 0 ? second : slow;
        a.cmp(Reg::rdx, Mem::at(spare, at + m_layout.stub_key));
        a.j(Cond::NotEqual, next);
        a.cmp(shape, Mem::at(spare, at + m_layout.stub_entry + entry_shape));
        a.j(Cond::NotEqual, next);
        a.cmp8(Mem::at(spare, at + m_layout.stub_store), 0);
        a.j(Cond::NotEqual, next);
        a.lea(spare, Mem::at(spare, at + m_layout.stub_entry));
        if (slot == 0) {
            a.jmp(found);
            a.bind(second);
        }
    }
    a.bind(found);
    // The answer (spare): a property of the object's own, of a shared shape.
    a.test8(Mem::at(shape, m_layout.shape_flags), m_layout.shape_dictionary);
    a.j(Cond::NotEqual, slow);
    a.cmp8(Mem::at(spare, entry_kind), static_cast<std::uint8_t>(CacheKind::OwnData));
    a.j(Cond::NotEqual, other_kind);
    a.mov32(Reg::rdx, Mem::at(spare, entry_slot));
    a.mov(value, Mem::at(object, m_layout.object_slots));
    a.mov(value, Mem::at_index(value, Reg::rdx, 8));
    a.bind(made);
    require_made_in(value, slow);
    a.bind(back);
    void const* const epoch = m_layout.prototype_epoch;
    std::int32_t const slots = m_layout.object_slots;
    m_late.push_back([this, other_kind, slow, made, value, spare, epoch, slots] {
        // A prototype's: good while the heap's prototype epoch stands
        // where the answer was made.
        a.bind(other_kind);
        a.cmp8(Mem::at(spare, entry_kind), static_cast<std::uint8_t>(CacheKind::ProtoData));
        a.j(Cond::NotEqual, slow);
        a.mov_imm64(Reg::rdx, reinterpret_cast<std::uint64_t>(epoch));
        a.mov32(Reg::rdx, Mem::at(Reg::rdx));
        a.cmp32(Reg::rdx, Mem::at(spare, entry_stamp));
        a.j(Cond::NotEqual, slow);
        a.mov(value, Mem::at(spare, entry_other));
        a.mov32(Reg::rdx, Mem::at(spare, entry_slot));
        a.mov(value, Mem::at(value, slots));
        a.mov(value, Mem::at_index(value, Reg::rdx, 8));
        a.jmp(made);
    });
    // (Nothing more is known of the base: the step may have read a string's.)
    drop();
    push_gpr(value, false, KnownNotHole);
    return true;
}

bool Optimizer::typed_way(std::uint8_t type)
{
    switch (static_cast<ElementType>(type)) {
    case ElementType::Int8:
    case ElementType::Uint8:
    case ElementType::Uint8Clamped:
    case ElementType::Int16:
    case ElementType::Uint16:
    case ElementType::Int32:
    case ElementType::Uint32:
    case ElementType::Float32:
    case ElementType::Float64:
        return true;
    default:
        return false;
    }
}

void Optimizer::index_in(Reg index, Slot const& key, bool unboxed, std::uint8_t known, Label slow)
{
    switch (key.where) {
    case Slot::Constant:
        a.mov32(index, static_cast<std::uint32_t>(key.bits));
        break;
    case Slot::InGpr:
        if (unboxed) {
            if (index != static_cast<Reg>(key.reg))
                a.mov32(index, static_cast<Reg>(key.reg));
            break;
        }
        if ((known & KnownInt32) == 0) {
            a.cmp(static_cast<Reg>(key.reg), tag_reg);
            a.j(Cond::Below, slow);
        }
        a.mov32(index, static_cast<Reg>(key.reg));
        break;
    case Slot::InXmm:
        // A double that is an int32's worth (what a floor leaves).
        a.cvttsd2si(index, static_cast<Xmm>(key.reg));
        a.xorpd(scratch_xmm, scratch_xmm);
        a.cvtsi2sd(scratch_xmm, index);
        a.ucomisd(scratch_xmm, static_cast<Xmm>(key.reg));
        a.j(Cond::NotEqual, slow);
        a.j(Cond::Parity, slow);
        break;
    case Slot::InMemory:
        break; // (bound before)
    }
}

void Optimizer::typed_place(Reg object, bool is_object, Reg index, Reg spare, std::uint8_t type, Label slow)
{
    auto const size = static_cast<std::int32_t>(element_size(static_cast<ElementType>(type)));
    if (!is_object)
        require_object(object, Reg::rax, slow);
    a.cmp8(Mem::at(object, m_layout.object_class), m_layout.class_typed_array);
    a.j(Cond::NotEqual, slow);
    a.cmp8(Mem::at(object, m_layout.typed_type), type);
    a.j(Cond::NotEqual, slow);
    // Inside the view's fixed count (a negative index is a large one),
    // and the element's last byte inside what the buffer has now.
    a.mov(Reg::rax, Mem::at(object, m_layout.typed_fixed_length));
    a.cmp(index, Reg::rax);
    a.j(Cond::AboveOrEqual, slow);
    a.mov(spare, Mem::at(object, m_layout.typed_buffer));
    a.mov(Reg::rdx, Mem::at(object, m_layout.typed_offset));
    a.lea(Reg::rax, Mem::at_index(Reg::rdx, index, static_cast<std::uint8_t>(size), size));
    a.cmp(Reg::rax, Mem::at(spare, m_layout.buffer_length));
    a.j(Cond::Above, slow);
    a.mov(spare, Mem::at(spare, m_layout.buffer_data));
    a.add(Reg::rdx, spare);
}

bool Optimizer::element_native(std::uint32_t pc, Instruction const& ins)
{
    // base[key] where the site has read an array's dense elements alone,
    // or one type of typed array's alone: the element read here, an int32
    // or a double as its type has it. Anything else — another base, a
    // key that is no index inside it, a hole — by the step.
    if (m_inlined.active || !m_layout.arrays || ins.site == no_site || m_sites == nullptr || m_stack.size() < 2)
        return false;
    ElementSite const& site = m_sites->element(ins.site);
    bool const typed = site.kinds == ElementTyped && m_layout.typed && typed_way(site.typed);
    if (!typed && site.kinds != ElementDense)
        return false;
    {
        Slot const& base = top(1);
        if (base.where == Slot::Constant || base.where == Slot::InXmm || (base.where == Slot::InGpr && m_gpr[base.reg].unboxed))
            return false;
        if (top(0).where == Slot::Constant && !is_int32_constant(top(0)))
            return false;
    }
    if (top(1).where == Slot::InMemory)
        bind(top(1), top_home(1));
    m_gpr[top(1).reg].locked = true;
    if (top(0).where == Slot::InMemory)
        bind(top(0), top_home(0));
    Slot const key = top(0);
    bool key_unboxed = false;
    std::uint8_t key_known = 0;
    if (key.where == Slot::InGpr) {
        m_gpr[key.reg].locked = true;
        key_unboxed = m_gpr[key.reg].unboxed;
        key_known = m_gpr[key.reg].known;
    } else if (key.where == Slot::InXmm) {
        m_xmm[key.reg].locked = true;
    }
    Reg const index = key.where == Slot::InGpr && key_unboxed ? static_cast<Reg>(key.reg) : take_gpr();
    auto const type = static_cast<ElementType>(site.typed);
    bool const as_double = typed && (type == ElementType::Uint32 || type == ElementType::Float32 || type == ElementType::Float64);
    Reg const value = as_double ? Reg::rax : take_gpr();
    Xmm const wide = as_double ? take_xmm() : Xmm::xmm0;
    Reg const spare = typed ? take_gpr() : Reg::rax;
    forget_remembered();
    std::uint8_t const b = top(1).reg;
    Reg const object = static_cast<Reg>(b);
    bool const is_object = (m_gpr[b].known & KnownObject) != 0;
    Label const back = a.label();
    Label const slow = as_double ? slow_at(pc, static_cast<Reg>(number(wide)), 2, back, ResultKind::Double)
                                 : slow_at(pc, value, 2, back, typed ? ResultKind::Int32 : ResultKind::Boxed);
    index_in(index, key, key_unboxed, key_known, slow);
    if (!typed) {
        if (!is_object)
            require_object(object, Reg::rax, slow);
        a.cmp8(Mem::at(object, m_layout.object_class), m_layout.class_array);
        a.j(Cond::NotEqual, slow);
        a.cmp32(index, Mem::at(object, m_layout.array_size));
        a.j(Cond::AboveOrEqual, slow);
        a.mov(Reg::rax, Mem::at(object, m_layout.array_data));
        a.mov(value, Mem::at_index(Reg::rax, index, 8));
        a.test(value, value);
        a.j(Cond::Equal, slow);
        a.bind(back);
        drop();
        drop();
        push_gpr(value, false, KnownNotHole);
        return true;
    }
    typed_place(object, is_object, index, spare, site.typed, slow);
    Mem const place = Mem::at_index(Reg::rdx, index, static_cast<std::uint8_t>(element_size(type)));
    switch (type) {
    case ElementType::Int8:
        a.movsx8(value, place);
        break;
    case ElementType::Uint8:
    case ElementType::Uint8Clamped:
        a.movzx8(value, place);
        break;
    case ElementType::Int16:
        a.movsx16(value, place);
        break;
    case ElementType::Uint16:
        a.movzx16(value, place);
        break;
    case ElementType::Int32:
        a.mov32(value, place);
        break;
    case ElementType::Uint32:
        a.mov32(Reg::rax, place);
        a.xorpd(wide, wide);
        a.cvtsi2sd64(wide, Reg::rax);
        break;
    case ElementType::Float32:
        a.movss(wide, place);
        a.cvtss2sd(wide, wide);
        break;
    default:
        a.movsd(wide, place);
        break;
    }
    a.bind(back);
    drop();
    drop();
    if (as_double)
        push_xmm(wide);
    else
        push_gpr(value, true, KnownInt32 | KnownNumber | KnownNotHole);
    return true;
}

bool Optimizer::element_store_native(std::uint32_t pc, Instruction const& ins)
{
    // base[key] = value the same way: an array's element that is there
    // overwritten, a typed array's given a number. PutMemberKeep leaves
    // the value where the three operands began.
    // (The base, the key, the value, its integer, the index and a spare:
    // one more register than Win64 leaves this code.)
    if (m_inlined.active || !m_layout.arrays || ins.site == no_site || m_sites == nullptr || m_stack.size() < 3 || std::size(value_gprs) < 6)
        return false;
    ElementSite const& site = m_sites->element(ins.site);
    bool const typed = site.kinds == ElementTyped && m_layout.typed && typed_way(site.typed);
    if (!typed && site.kinds != ElementDense)
        return false;
    auto const type = static_cast<ElementType>(site.typed);
    bool const floats = typed && (type == ElementType::Float32 || type == ElementType::Float64);
    bool const keep = ins.op == Opcode::PutMemberKeep;
    {
        Slot const& base = top(2);
        if (base.where == Slot::Constant || base.where == Slot::InXmm || (base.where == Slot::InGpr && m_gpr[base.reg].unboxed))
            return false;
        if (top(1).where == Slot::Constant && !is_int32_constant(top(1)))
            return false;
        Slot const& stored = top(0);
        std::uint8_t const known = known_of(stored);
        if (typed && stored.where == Slot::Constant && (known & KnownNumber) == 0)
            return false;
        // An integer element takes an int32 as it is and a double cut to
        // its integer; a clamped one the int32 alone.
        if (typed && !floats && type == ElementType::Uint8Clamped && (stored.where == Slot::InXmm || (known & KnownInt32) == 0))
            return false;
        if (typed && !floats && stored.where == Slot::Constant && (known & KnownInt32) == 0)
            return false;
    }
    if (top(2).where == Slot::InMemory)
        bind(top(2), top_home(2));
    m_gpr[top(2).reg].locked = true;
    if (top(1).where == Slot::InMemory)
        bind(top(1), top_home(1));
    if (top(0).where == Slot::InMemory)
        bind(top(0), top_home(0));
    // The value as the store wants it (made before anything can go to
    // the step, which finds the operands as they are then).
    Reg stored = Reg::rax;
    Xmm stored_wide = Xmm::xmm0;
    bool cut = false; // a double, cut to its integer in `stored` once the way is clear
    bool check_int = false; // not known to be an int32: tested, the step's when it is none
    if (!typed) {
        stored = as_boxed(top(0), top_home(0));
    } else if (floats) {
        stored_wide = as_double(top(0), top_home(0), pc);
    } else if (top(0).where == Slot::InXmm) {
        stored_wide = static_cast<Xmm>(top(0).reg);
        m_xmm[top(0).reg].locked = true;
        stored = take_gpr();
        cut = true;
    } else if (top(0).where == Slot::Constant || m_gpr[top(0).reg].unboxed || (m_gpr[top(0).reg].known & KnownInt32) != 0) {
        stored = as_int32(top(0), top_home(0), pc);
    } else {
        m_gpr[top(0).reg].locked = true;
        stored = take_gpr();
        check_int = true;
    }
    // (The key read after that: a value that shares its register may have
    // changed how the register holds it.)
    Slot const key = top(1);
    bool key_unboxed = false;
    std::uint8_t key_known = 0;
    if (key.where == Slot::InGpr) {
        m_gpr[key.reg].locked = true;
        key_unboxed = m_gpr[key.reg].unboxed;
        key_known = m_gpr[key.reg].known;
    } else if (key.where == Slot::InXmm) {
        m_xmm[key.reg].locked = true;
    }
    Reg const index = key.where == Slot::InGpr && key_unboxed ? static_cast<Reg>(key.reg) : take_gpr();
    Reg const spare = typed ? take_gpr() : Reg::rax;
    forget_remembered();
    std::uint8_t const b = top(2).reg;
    Reg const object = static_cast<Reg>(b);
    bool const is_object = (m_gpr[b].known & KnownObject) != 0;
    Label const back = a.label();
    Label const slow = slow_at(pc, Reg::rax, 3, back, keep ? ResultKind::Kept : ResultKind::None);
    index_in(index, key, key_unboxed, key_known, slow);
    if (check_int) {
        a.cmp(static_cast<Reg>(top(0).reg), tag_reg);
        a.j(Cond::Below, slow);
        a.mov32(stored, static_cast<Reg>(top(0).reg));
    }
    if (cut) {
        // ToInt32 and its kin keep the low bits of the integer part,
        // which a 64-bit truncation has for every double it can hold.
        a.cvttsd2si64(stored, stored_wide);
        a.mov_imm64(Reg::rax, 0x8000000000000000ull);
        a.cmp(stored, Reg::rax);
        a.j(Cond::Equal, slow);
    }
    if (!typed) {
        if (!is_object)
            require_object(object, Reg::rax, slow);
        a.cmp8(Mem::at(object, m_layout.object_class), m_layout.class_array);
        a.j(Cond::NotEqual, slow);
        a.cmp32(index, Mem::at(object, m_layout.array_size));
        a.j(Cond::AboveOrEqual, slow);
        a.mov(Reg::rax, Mem::at(object, m_layout.array_data));
        a.mov(Reg::rdx, Mem::at_index(Reg::rax, index, 8));
        a.test(Reg::rdx, Reg::rdx);
        a.j(Cond::Equal, slow);
        a.mov(Mem::at_index(Reg::rax, index, 8), stored);
    } else {
        typed_place(object, is_object, index, spare, site.typed, slow);
        Mem const place = Mem::at_index(Reg::rdx, index, static_cast<std::uint8_t>(element_size(type)));
        switch (type) {
        case ElementType::Int8:
        case ElementType::Uint8:
            a.mov8(place, stored);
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
            a.mov8(place, Reg::rax);
            break;
        }
        case ElementType::Int16:
        case ElementType::Uint16:
            a.mov16(place, stored);
            break;
        case ElementType::Int32:
        case ElementType::Uint32:
            a.mov32(place, stored);
            break;
        case ElementType::Float32:
            a.cvtsd2ss(scratch_xmm, stored_wide);
            a.movss(place, scratch_xmm);
            break;
        default:
            a.movsd(place, stored_wide);
            break;
        }
    }
    a.bind(back);
    if (keep) {
        Slot kept = top();
        m_stack.pop_back(); // its register goes with it
        drop();
        drop();
        kept.synced = false;
        m_stack.push_back(kept);
        touch();
    } else {
        drop();
        drop();
        drop();
    }
    return true;
}

bool Optimizer::call_native(std::uint32_t pc, Instruction const& ins)
{
    // A call of a function of numbers alone (the site's one callee), as
    // the baseline writes it, with the arguments where they already are.
    if (!m_layout.kernels || ins.site == no_site || m_sites == nullptr)
        return false;
    std::uint32_t const argc = ins.a;
    if (m_stack.size() < static_cast<std::size_t>(argc) + 2)
        return false;
    CallSite const& site = m_sites->call(ins.site);
    if (site.many || site.target == nullptr || site.target->class_id() != Object::Class::Function)
        return false;
    auto const& function = *static_cast<Function const*>(site.target);
    Function::NumberUnary const of_one = argc == 1 ? function.number_unary() : nullptr;
    Function::NumberBinary const of_two = argc == 2 && function.number_unary() == nullptr ? function.number_binary() : nullptr;
    if (of_one == nullptr && of_two == nullptr)
        return false;
    for (std::uint32_t i = 0; i < argc; ++i) {
        // A constant that is no number is not this path's, nor is one
        // that is no int32 where the kernel works on int32s.
        if (top(i).where == Slot::Constant
            && (known_of(top(i)) & (of_two != nullptr && of_two == m_layout.kernel_imul ? KnownInt32 : KnownNumber)) == 0)
            return false;
    }
    bool const in_place = of_one != nullptr
        ? (of_one == m_layout.kernel_sqrt || of_one == m_layout.kernel_abs || (of_one == m_layout.kernel_floor && m_layout.rounds))
        : (of_two == m_layout.kernel_imul || of_two == m_layout.kernel_max || of_two == m_layout.kernel_min);
    if (m_inlined.active && !in_place)
        return false; // a kernel that is called puts everything back in the frame first
    void const* const kernel = of_one != nullptr ? reinterpret_cast<void const*>(of_one) : reinterpret_cast<void const*>(of_two);
    Reg const f = as_boxed(top(argc + 1), top_home(argc + 1));
    GprState& fs = m_gpr[number(f)];
    if ((of_one != nullptr ? fs.unary : fs.binary) != kernel) {
        Label const exit = exit_at(pc);
        if ((fs.known & KnownObject) == 0)
            require_object(f, Reg::rax, exit);
        a.cmp8(Mem::at(f, m_layout.object_class), m_layout.class_function);
        a.j(Cond::NotEqual, exit);
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(kernel));
        if (of_one != nullptr) {
            a.cmp(Reg::rax, Mem::at(f, m_layout.function_number_unary));
            a.j(Cond::NotEqual, exit);
            fs.unary = kernel;
        } else {
            a.cmp(Reg::rax, Mem::at(f, m_layout.function_number_binary));
            a.j(Cond::NotEqual, exit);
            a.mov(Reg::rax, Mem::at(f, m_layout.function_number_unary));
            a.test(Reg::rax, Reg::rax);
            a.j(Cond::NotEqual, exit);
            fs.binary = kernel;
        }
        fs.known |= KnownObject | KnownNotHole;
    }
    auto const pop_call = [&] {
        for (std::uint32_t i = 0; i < argc + 2; ++i)
            drop();
    };
    if (of_one != nullptr) {
        Xmm const x = as_double(top(0), top_home(0), pc);
        if (of_one == m_layout.kernel_sqrt || of_one == m_layout.kernel_abs || (of_one == m_layout.kernel_floor && m_layout.rounds)) {
            Xmm const result = take_xmm();
            if (of_one == m_layout.kernel_sqrt) {
                a.sqrtsd(result, x);
            } else if (of_one == m_layout.kernel_abs) {
                // The sign bit cleared (a NaN stays one, −0 becomes +0).
                a.mov_imm64(Reg::rax, 0x7FFFFFFFFFFFFFFFull);
                a.movq(scratch_xmm, Reg::rax);
                a.movsd(result, x);
                a.andpd(result, scratch_xmm);
            } else {
                a.roundsd(result, x, 1);
            }
            pop_call();
            push_xmm(result);
            return true;
        }
        // The kernel called: nothing lives in a register across it.
        pop_call();
        sync_all();
        if (x != Xmm::xmm0)
            a.movsd(Xmm::xmm0, x);
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(of_one));
        a.call(Reg::rax);
        m_xmm[0].stamp = ++m_clock;
        push_xmm(Xmm::xmm0);
        return true;
    }
    if (of_two == m_layout.kernel_imul) {
        Reg const l = as_int32(top(1), top_home(1), pc);
        Reg const r = as_int32(top(0), top_home(0), pc);
        Reg const result = take_gpr();
        a.mov32(result, l);
        a.imul32(result, r);
        pop_call();
        push_gpr(result, true, KnownInt32 | KnownNumber | KnownNotHole);
        return true;
    }
    Xmm const x = as_double(top(1), top_home(1), pc);
    Xmm const y = as_double(top(0), top_home(0), pc);
    if (of_two == m_layout.kernel_max || of_two == m_layout.kernel_min) {
        // The larger (or the smaller) of the two; a NaN when either is
        // one; and of two zeros the positive one for max, the negative
        // one for min (their bits anded, or ored).
        bool const is_max = of_two == m_layout.kernel_max;
        Xmm const result = take_xmm();
        Label const done = a.label();
        Label const first = a.label();
        Label const nan = a.label();
        a.ucomisd(x, y);
        a.j(Cond::Parity, nan);
        a.j(is_max ? Cond::Above : Cond::Below, first);
        a.movsd(result, y);
        a.j(Cond::NotEqual, done);
        if (is_max)
            a.andpd(result, x);
        else
            a.orpd(result, x);
        a.jmp(done);
        a.bind(nan);
        a.mov_imm64(Reg::rax, Value::CanonicalNaN);
        a.movq(result, Reg::rax);
        a.jmp(done);
        a.bind(first);
        a.movsd(result, x);
        a.bind(done);
        pop_call();
        push_xmm(result);
        return true;
    }
    pop_call();
    sync_all();
    if (y == Xmm::xmm0) {
        a.movsd(scratch_xmm, y);
        if (x != Xmm::xmm0)
            a.movsd(Xmm::xmm0, x);
        a.movsd(Xmm::xmm1, scratch_xmm);
    } else {
        if (x != Xmm::xmm0)
            a.movsd(Xmm::xmm0, x);
        if (y != Xmm::xmm1)
            a.movsd(Xmm::xmm1, y);
    }
    a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(of_two));
    a.call(Reg::rax);
    m_xmm[0].stamp = ++m_clock;
    push_xmm(Xmm::xmm0);
    return true;
}

bool Optimizer::quick_native(std::uint32_t pc, Instruction const& ins)
{
    if (!m_layout.kernels || m_layout.function_quick == 0 || ins.site == no_site || m_sites == nullptr)
        return false;
    std::uint32_t const argc = ins.a;
    if (m_stack.size() < static_cast<std::size_t>(argc) + 2)
        return false;
    CallSite const& site = m_sites->call(ins.site);
    if (site.many || site.target == nullptr || site.target->class_id() != Object::Class::Function)
        return false;
    Function::Quick const quick = static_cast<Function const*>(site.target)->quick();
    if (quick == nullptr || argc != static_cast<Function const*>(site.target)->quick_arguments())
        return false;
    {
        Reg const f = as_boxed(top(argc + 1), top_home(argc + 1));
        Label const exit = exit_at(pc);
        if ((m_gpr[number(f)].known & KnownObject) == 0)
            require_object(f, Reg::rax, exit);
        a.cmp8(Mem::at(f, m_layout.object_class), m_layout.class_function);
        a.j(Cond::NotEqual, exit);
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(quick));
        a.cmp(Reg::rax, Mem::at(f, m_layout.function_quick));
        a.j(Cond::NotEqual, exit);
    }
    // The receiver and the arguments where the kernel reads them, and
    // nothing in a register across it. Its refusal leaves, with all as it
    // was; its answer lies where the callee did.
    spill_all();
    Label const refused = exit_at(pc);
    a.lea(arg0, stack_home(m_stack.size() - argc - 1));
    a.lea(arg1, stack_home(m_stack.size() - argc - 2));
    a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(quick));
    a.call(Reg::rax);
    a.movzx8(Reg::rax, Reg::rax);
    a.test32(Reg::rax, Reg::rax);
    a.j(Cond::Equal, refused);
    for (std::uint32_t i = 0; i < argc + 1; ++i)
        drop();
    top() = Slot {};
    touch();
    return true;
}

bool Optimizer::inline_call(std::uint32_t pc, Instruction const& ins)
{
    if (m_inlined.active || !pushes() || m_helpers.inline_frame == nullptr || !m_layout.scopes || ins.site == no_site || m_sites == nullptr)
        return false;
    std::uint32_t const argc = ins.a;
    if (m_stack.size() < static_cast<std::size_t>(argc) + 2 || argc > 8)
        return false;
    CallSite const& site = m_sites->call(ins.site);
    if (site.many || site.target == nullptr || site.target->class_id() != Object::Class::Function
        || !static_cast<Function const*>(site.target)->is_script())
        return false;
    auto const& function = *static_cast<ScriptFunction const*>(site.target);
    CodeBlock const* const callee = function.compiled();
    FunctionNode const& node = function.node();
    // A small plain body that has baseline code and sites of its own, of
    // strict code or an arrow (no `this` to wrap), every instruction of
    // which is one this compiler writes with nothing put back in the
    // frame, and which ends in its one Return.
    if (callee == nullptr || callee == &m_block || !callee->jit || !callee->feedback || !(node.is_strict || node.is_arrow)
        || callee->is_generator || callee->is_async || !callee->handlers.empty() || callee->code.size() < 2 || callee->code.size() > 96
        || callee->register_count > 24 || callee->max_stack > 24)
        return false;
    for (std::size_t i = 0; i < callee->code.size(); ++i) {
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
        case Opcode::Return:
            break;
        case Opcode::Unary:
            if (static_cast<UnaryOp>(callee->code[i].a) != UnaryOp::Not)
                return false;
            break;
        case Opcode::Jump:
        case Opcode::JumpIfTrue:
        case Opcode::JumpIfFalse:
        case Opcode::JumpIfTrueKeep:
        case Opcode::JumpIfFalseKeep:
        case Opcode::JumpIfNullish:
        case Opcode::JumpIfNotNullishKeep:
        case Opcode::JumpIfNotUndefined:
        case Opcode::JumpIfEmpty:
            // Forward alone: a loop stays a call.
            if (callee->code[i].a <= i || callee->code[i].a >= callee->code.size())
                return false;
            break;
        case Opcode::LoadThis:
            if (node.is_arrow || !node.is_strict)
                return false;
            break;
        default:
            return false;
        }
    }
    if (callee->code.back().op != Opcode::Return)
        return false;
    Flow flow;
    if (!flow_of(*callee, flow))
        return false;
    Slot const& target = top(argc + 1);
    if (target.where != Slot::InMemory && !(target.where == Slot::InGpr && !m_gpr[target.reg].unboxed))
        return false;

    // From here the attempt writes code; given up, it is all taken back.
    Saved saved;
    saved.mark = a.mark();
    saved.stack = m_stack;
    saved.locals = m_locals;
    std::copy(std::begin(m_gpr), std::end(m_gpr), std::begin(saved.gpr));
    std::copy(std::begin(m_xmm), std::end(m_xmm), std::begin(saved.xmm));
    saved.remembered = m_remembered;
    saved.exits = m_exits.size();
    saved.late = m_late.size();
    saved.skip = m_skip;
    saved.version = m_version;
    saved.clock = m_clock;
    saved.synced = m_synced;
    auto const give_up = [&] {
        a.rewind(saved.mark);
        m_stack = saved.stack;
        m_locals = saved.locals;
        m_outer_locals.clear();
        std::copy(std::begin(saved.gpr), std::end(saved.gpr), std::begin(m_gpr));
        std::copy(std::begin(saved.xmm), std::end(saved.xmm), std::begin(m_xmm));
        m_remembered = saved.remembered;
        m_exits.resize(saved.exits);
        m_late.resize(saved.late);
        m_skip = saved.skip;
        m_inline_flow = nullptr;
        m_version = saved.version + 1;
        m_clock = saved.clock;
        m_synced = saved.synced;
        m_inlined = Inlined {};
        m_code = &m_block;
        m_sites = m_feedback;
        return false;
    };

    // The callee still the function of that body, of this realm; and room
    // above this frame for the frame an exit would have made.
    std::uint32_t const base = m_block.register_count + m_block.max_stack + 1;
    {
        Reg const f = as_boxed(top(argc + 1), top_home(argc + 1));
        Label const exit = exit_at(pc);
        Label const same_realm = a.label();
        if ((m_gpr[number(f)].known & KnownObject) == 0)
            require_object(f, Reg::rax, exit);
        a.cmp8(Mem::at(f, m_layout.object_class), m_layout.class_function);
        a.j(Cond::NotEqual, exit);
        a.cmp8(Mem::at(f, m_layout.function_script), 0);
        a.j(Cond::Equal, exit);
        a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(callee));
        a.cmp(Reg::rax, Mem::at(f, m_layout.function_compiled));
        a.j(Cond::NotEqual, exit);
        a.mov(Reg::rax, Mem::at(f, m_layout.function_realm));
        a.test(Reg::rax, Reg::rax);
        a.j(Cond::Equal, same_realm);
        a.mov_imm64(Reg::rdx, reinterpret_cast<std::uint64_t>(m_layout.realm));
        a.cmp(Reg::rax, Mem::at(Reg::rdx));
        a.j(Cond::NotEqual, exit);
        a.bind(same_realm);
        a.lea(Reg::rax, reg(base + callee->register_count + callee->max_stack + 1));
        a.cmp(Reg::rax, Mem::at(interpreter_reg, m_layout.stacks_value_end));
        a.j(Cond::Above, exit);
        a.mov(Reg::rax, Mem::at(frame_reg, m_layout.frame_envs_base));
        a.mov32(Reg::rdx, Mem::at(frame_reg, m_layout.frame_envs_size));
        a.lea(Reg::rax, Mem::at_index(Reg::rax, Reg::rdx, 8));
        a.cmp(Reg::rax, Mem::at(interpreter_reg, m_layout.stacks_env_end));
        a.j(Cond::AboveOrEqual, exit);
        m_gpr[number(f)].known |= KnownObject | KnownNotHole;
        unlock_all();
    }

    m_inlined.active = true;
    m_inlined.call_pc = pc;
    m_inlined.argc = argc;
    m_inlined.split = m_stack.size();
    m_inlined.base = base;
    m_inlined.registers = callee->register_count;
    m_inlined.baseline = callee->jit.get();
    m_inlined.callee = callee;
    if (!callee->exit_flags)
        callee->exit_flags = std::make_unique<std::uint8_t[]>(callee->code.size());
    m_inlined.call = &ins;
    m_outer_locals = std::move(m_locals);
    // Its registers start undefined, as a pushed frame's do.
    Slot fresh;
    fresh.where = Slot::Constant;
    fresh.synced = false;
    fresh.bits = Value::ValueUndefined;
    m_locals.assign(callee->register_count, fresh);
    m_code = callee;
    m_sites = callee->feedback.get();
    touch();
    // SASHFOLD_OPT_TRACE=1: each call written into its caller, and each
    // attempt given up with the instruction that had no way, on stderr.
    static bool const trace = std::getenv("SASHFOLD_OPT_TRACE") != nullptr;
    auto const where = [](CodeBlock const& block) { return block.function != nullptr ? block.function->source_start : 0u; };
    auto const count_of = static_cast<std::uint32_t>(callee->code.size());
    m_inlined.serial = ++m_inline_serial;
    m_inline_flow = &flow;
    m_inline_at.assign(count_of, Label {});
    for (std::uint32_t at = 0; at < count_of; ++at) {
        if (flow.leader[at])
            m_inline_at[at] = a.label();
    }
    m_skip = None;
    // Where a Return that is not the body's last instruction goes, and
    // any Return once there has been one of those: the instruction after
    // the call, with the result in the frame where the call leaves it.
    Label const end = a.label();
    std::uint64_t const end_key = static_cast<std::uint64_t>(m_inlined.serial) << 32 | 0xFFFFFFFFu;
    std::uint32_t returns = 0;
    bool finished = false; // the last Return reached with no other written: its value stays where it is
    bool dead = false;
    auto const reached = [&](std::uint32_t at) {
        auto const found = m_merges.find(merge_key(at));
        return found != m_merges.end() && found->second.noted != 0;
    };
    for (std::uint32_t at = 0; at < count_of; ++at) {
        if (at == m_skip)
            continue;
        Instruction const& its = callee->code[at];
        if (dead) {
            if (!flow.leader[at] || !reached(at))
                continue; // nothing comes here
            start_merged(at, flow.depth[at]);
            a.bind(m_inline_at[at]);
            dead = false;
        } else if (flow.leader[at] && reached(at)) {
            spill_all();
            note_edge(at);
            start_merged(at, flow.depth[at]);
            a.bind(m_inline_at[at]);
        }
        if (its.op == Opcode::Return) {
            if (m_stack.size() != m_inlined.split + 1) {
                m_failed = false;
                return give_up();
            }
            if (at + 1 == count_of && returns == 0) {
                finished = true;
                break;
            }
            // The value where the call's operands began, everything in
            // the frame, and on to the end.
            if (top().where == Slot::InMemory)
                bind(top(), top_home());
            Slot result = top();
            m_stack.pop_back();
            result.synced = false;
            for (Slot const& local : m_locals)
                release(local);
            Inlined const in = m_inlined;
            m_locals = std::move(m_outer_locals);
            m_outer_locals.clear();
            m_inlined = Inlined {};
            for (std::uint32_t i = 0; i < argc + 2; ++i)
                drop();
            m_stack.push_back(result);
            touch();
            spill_all();
            note_edge_key(end_key);
            a.jmp(end);
            // (The callee's layout again; the state itself starts over at
            // the next instruction a jump leads to.)
            m_inlined = in;
            m_outer_locals.assign(m_block.register_count, Slot {});
            m_locals.assign(callee->register_count, Slot {});
            m_stack.assign(in.split, Slot {});
            ++returns;
            dead = true;
            continue;
        }
        bool const written = native(at);
        unlock_all();
        if (!written || m_failed || m_stack.size() < m_inlined.split) {
            if (trace)
                std::fprintf(stderr, "opt: the call at %u of the function at %u is not written in: instruction %u (%s) of the function at %u\n", pc,
                    where(m_block), at, opcode_name(its.op), where(*callee));
            m_failed = false;
            return give_up();
        }
        if (its.op == Opcode::Jump)
            dead = true;
    }
    if (!finished && returns == 0)
        return give_up();
    if (trace)
        std::fprintf(stderr, "opt: the call at %u of the function at %u has the function at %u written in\n", pc, where(m_block), where(*callee));
    m_skip = saved.skip;
    m_inline_flow = nullptr;
    if (!finished) {
        // Every way out was a jump to the end.
        m_inlined = Inlined {};
        m_code = &m_block;
        m_sites = m_feedback;
        m_outer_locals.clear();
        m_locals.assign(m_block.register_count, Slot {});
        start_merged_key(end_key, static_cast<int>(saved.stack.size() - argc - 1));
        a.bind(end);
        return true;
    }
    // Its Return: the value takes the place of the call's operands.
    if (top().where == Slot::InMemory)
        bind(top(), top_home());
    Slot result = top();
    m_stack.pop_back();
    result.synced = false;
    for (Slot const& local : m_locals)
        release(local);
    m_locals = std::move(m_outer_locals);
    m_outer_locals.clear();
    m_inlined = Inlined {};
    m_code = &m_block;
    m_sites = m_feedback;
    for (std::uint32_t i = 0; i < argc + 2; ++i)
        drop();
    m_stack.push_back(result);
    touch();
    return true;
}

bool Optimizer::return_native(std::uint32_t pc)
{
    if (m_helpers.ret == nullptr || !pushes() || m_stack.empty())
        return false;
    // The value boxed in rax. A frame this run of the code called itself
    // is taken down here (its locals are not written back: it is gone);
    // any other returns as the baseline's does, from the frame.
    Slot& value = top();
    switch (value.where) {
    case Slot::InMemory:
        a.mov(Reg::rax, top_home());
        break;
    case Slot::Constant:
        load_constant(Reg::rax, value);
        break;
    case Slot::InGpr:
        if (m_gpr[value.reg].unboxed) {
            a.mov32(Reg::rax, static_cast<Reg>(value.reg));
            a.or_(Reg::rax, tag_reg);
        } else {
            a.mov(Reg::rax, static_cast<Reg>(value.reg));
        }
        break;
    case Slot::InXmm:
        box_number(static_cast<Xmm>(value.reg), scratch_xmm);
        break;
    }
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
    a.add(Reg::rsp, 8 + shadow_space);
    a.ret();
    a.bind(other);
    a.mov(top_home(), Reg::rax);
    a.lea(top_reg, stack_home(m_stack.size()));
    a.mov32(Mem::at(frame_reg, m_layout.frame_pc), pc + 1);
    a.mov(Mem::at(frame_reg, m_layout.frame_stack_top), top_reg);
    a.mov(arg0, interpreter_reg);
    a.mov(arg1, frame_reg);
    a.mov(arg2, Mem::at(Reg::rbp, next_slot));
    a.call(m_ret);
    a.jmp(m_left);
    drop();
    return true;
}

bool Optimizer::binary_native(std::uint32_t pc, Instruction const& ins)
{
    auto const op = static_cast<BinaryOp>(ins.a);
    enum class Kind { Arithmetic, Divide, Bits, Shift, Order, Equality };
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
        kind = Kind::Order;
        break;
    case BinaryOp::Equal:
    case BinaryOp::NotEqual:
    case BinaryOp::StrictEqual:
    case BinaryOp::StrictNotEqual:
        kind = Kind::Equality;
        break;
    default:
        return false;
    }
    if (pc + 1 >= count() || m_stack.size() < 2)
        return false;
    std::uint8_t seen = ins.site != no_site && m_sites != nullptr ? m_sites->operands(ins.site) : 0;
    if ((seen & ~(OperandInt32 | OperandDouble)) != 0)
        return false;
    if (left_at(pc)) {
        // Optimized code left here before. With int32s alone seen since,
        // it was the answer that was no int32: doubles from now on.
        if (kind == Kind::Bits || kind == Kind::Shift)
            return false;
        seen |= OperandDouble;
    }
    Slot& left = top(1);
    Slot& right = top(0);
    std::uint8_t const kl = known_of(left);
    std::uint8_t const kr = known_of(right);
    bool const both_numbers = (kl & KnownNumber) != 0 && (kr & KnownNumber) != 0;
    // Never run, and the operands not known to be numbers: nothing to go by.
    if (seen == 0 && !both_numbers)
        return false;
    if ((left.where == Slot::Constant && (kl & KnownNumber) == 0) || (right.where == Slot::Constant && (kr & KnownNumber) == 0))
        return false;
    bool const integers = kind == Kind::Bits || kind == Kind::Shift;
    if (integers
        && ((left.where == Slot::Constant && (kl & KnownInt32) == 0) || (right.where == Slot::Constant && (kr & KnownInt32) == 0)))
        return false;
    if (kind == Kind::Shift && !is_int32_constant(right))
        return false;
    auto const is_double = [](Slot const& slot, std::uint8_t known) {
        return slot.where == Slot::InXmm || (slot.where == Slot::Constant && (known & KnownInt32) == 0);
    };
    bool const doubles = kind == Kind::Divide
        || (!integers && ((seen & OperandDouble) != 0 || is_double(left, kl) || is_double(right, kr)));
    std::uint8_t const int_known = KnownInt32 | KnownNumber | KnownNotHole;

    if (kind == Kind::Arithmetic || kind == Kind::Divide) {
        if (doubles) {
            Xmm const l = as_double(left, top_home(1), pc);
            Xmm const r = as_double(right, top_home(0), pc);
            Xmm const result = take_xmm();
            a.movsd(result, l);
            switch (op) {
            case BinaryOp::Add:
                a.addsd(result, r);
                break;
            case BinaryOp::Subtract:
                a.subsd(result, r);
                break;
            case BinaryOp::Multiply:
                a.mulsd(result, r);
                break;
            default:
                a.divsd(result, r);
                break;
            }
            drop();
            drop();
            push_xmm(result);
            return true;
        }
        Reg const l = as_int32(left, top_home(1), pc);
        Reg const r = as_int32(right, top_home(0), pc);
        Reg const result = take_gpr();
        Label const exit = exit_at(pc);
        a.mov32(result, l);
        if (op == BinaryOp::Add) {
            a.add32(result, r);
            a.j(Cond::Overflow, exit);
        } else if (op == BinaryOp::Subtract) {
            a.sub32(result, r);
            a.j(Cond::Overflow, exit);
        } else {
            // A zero product with a negative factor is −0, a double.
            Label const done = a.label();
            a.imul32(result, r);
            a.j(Cond::Overflow, exit);
            a.test32(result, result);
            a.j(Cond::NotEqual, done);
            a.mov32(Reg::rax, l);
            a.or32(Reg::rax, r);
            a.j(Cond::Sign, exit);
            a.bind(done);
        }
        drop();
        drop();
        push_gpr(result, true, int_known);
        return true;
    }
    if (kind == Kind::Bits) {
        Reg const l = as_int32(left, top_home(1), pc);
        Reg const r = as_int32(right, top_home(0), pc);
        Reg const result = take_gpr();
        a.mov32(result, l);
        if (op == BinaryOp::BitwiseAnd)
            a.and32(result, r);
        else if (op == BinaryOp::BitwiseOr)
            a.or32(result, r);
        else
            a.xor32(result, r);
        drop();
        drop();
        push_gpr(result, true, int_known);
        return true;
    }
    if (kind == Kind::Shift) {
        // The count is the code's own, masked to five bits (§13.9.1).
        auto const count = static_cast<std::uint8_t>(right.bits & 31);
        Reg const l = as_int32(left, top_home(1), pc);
        Reg const result = take_gpr();
        a.mov32(result, l);
        if (count != 0) {
            if (op == BinaryOp::LeftShift)
                a.shl32(result, count);
            else if (op == BinaryOp::RightShift)
                a.sar32(result, count);
            else
                a.shr32(result, count);
        }
        if (op == BinaryOp::UnsignedRightShift && count == 0) {
            // A uint32, which may be past the int32s: kept as a double.
            Xmm const wide = take_xmm();
            a.xorpd(wide, wide);
            a.cvtsi2sd64(wide, result);
            drop();
            drop();
            push_xmm(wide);
            return true;
        }
        drop();
        drop();
        push_gpr(result, true, int_known);
        return true;
    }

    // A comparison: the flags set by one compare, then either the jump
    // that follows taken on them, or the boolean made.
    bool const equality = kind == Kind::Equality;
    bool const negated = op == BinaryOp::NotEqual || op == BinaryOp::StrictNotEqual;
    Reg li = Reg::rax;
    Reg ri = Reg::rax;
    Xmm ld = Xmm::xmm0;
    Xmm rd = Xmm::xmm0;
    if (doubles) {
        ld = as_double(left, top_home(1), pc);
        rd = as_double(right, top_home(0), pc);
    } else {
        li = as_int32(left, top_home(1), pc);
        ri = as_int32(right, top_home(0), pc);
    }
    // The condition that holds when the comparison is true (for doubles,
    // after the compare below: never true of a NaN).
    Cond condition = Cond::Equal;
    bool swapped = false;
    switch (op) {
    case BinaryOp::Less:
        condition = doubles ? Cond::Above : Cond::Less;
        swapped = doubles;
        break;
    case BinaryOp::LessEqual:
        condition = doubles ? Cond::AboveOrEqual : Cond::LessOrEqual;
        swapped = doubles;
        break;
    case BinaryOp::Greater:
        condition = doubles ? Cond::Above : Cond::Greater;
        break;
    case BinaryOp::GreaterEqual:
        condition = doubles ? Cond::AboveOrEqual : Cond::GreaterOrEqual;
        break;
    default:
        break;
    }
    auto const compare = [&] {
        if (!doubles)
            a.cmp32(li, ri);
        else if (swapped)
            a.ucomisd(rd, ld);
        else
            a.ucomisd(ld, rd);
    };
    Instruction const* const next = pc + 2 < count() ? &m_code->code[pc + 1] : nullptr;
    bool const jump_keeps = next != nullptr && (next->op == Opcode::JumpIfFalseKeep || next->op == Opcode::JumpIfTrueKeep);
    bool const jump_if_true = next != nullptr && (next->op == Opcode::JumpIfTrue || next->op == Opcode::JumpIfTrueKeep);
    if (next != nullptr && (jump_keeps || next->op == Opcode::JumpIfFalse || next->op == Opcode::JumpIfTrue) && next->a < count()
        && !leader_at(pc + 1) && !(m_inlined.active && next->a <= pc + 1)) {
        // The jump that follows, taken on the flags. One that keeps its
        // operand finds the boolean it is taken on in the frame (true for
        // JumpIfTrueKeep, false for JumpIfFalseKeep); the code that goes
        // on has the other one.
        bool const when_true = jump_if_true != (equality && negated);
        Label const target = target_label(next->a);
        drop();
        drop();
        if (jump_keeps)
            push_constant(jump_if_true ? Value::ValueTrue : Value::ValueFalse);
        flush_all();
        compare();
        if (equality && doubles) {
            // Equal: neither a NaN (parity) and the same.
            if (when_true) {
                Label const skip = a.label();
                a.j(Cond::Parity, skip);
                a.j(Cond::Equal, target);
                a.bind(skip);
            } else {
                a.j(Cond::Parity, target);
                a.j(Cond::NotEqual, target);
            }
        } else if (equality) {
            a.j(when_true ? Cond::Equal : Cond::NotEqual, target);
        } else {
            a.j(when_true ? condition : inverse(condition), target);
        }
        note_edge(next->a);
        if (jump_keeps) {
            top().bits = jump_if_true ? Value::ValueFalse : Value::ValueTrue;
            top().synced = false;
            touch();
        }
        m_skip = pc + 1;
        return true;
    }
    Reg const result = take_gpr();
    if (equality && doubles) {
        Label const done = a.label();
        a.mov32(result, static_cast<std::uint32_t>(negated ? Value::ValueTrue : Value::ValueFalse));
        compare();
        a.j(Cond::Parity, done);
        a.j(Cond::NotEqual, done);
        a.mov32(result, static_cast<std::uint32_t>(negated ? Value::ValueFalse : Value::ValueTrue));
        a.bind(done);
    } else {
        compare();
        a.set(equality ? (negated ? Cond::NotEqual : Cond::Equal) : condition, Reg::rax);
        a.movzx8(Reg::rax, Reg::rax);
        a.or_(Reg::rax, static_cast<std::int32_t>(Value::ValueFalse));
        a.mov(result, Reg::rax);
    }
    drop();
    drop();
    push_gpr(result, false, KnownBoolean | KnownNotHole);
    return true;
}

bool Optimizer::native(std::uint32_t pc)
{
    Instruction const& ins = m_code->code[pc];
    // An instruction optimized code has left at is the baseline's from
    // then on (arithmetic widens instead, in binary_native, and a named
    // read takes the way that never leaves, in member_native).
    if (ins.op != Opcode::Binary && ins.op != Opcode::GetMemberNamed && left_at(pc))
        return false;
    switch (ins.op) {
    case Opcode::PushUndefined:
        push_constant(Value::ValueUndefined);
        return true;
    case Opcode::PushNull:
        push_constant(Value::ValueNull);
        return true;
    case Opcode::PushTrue:
        push_constant(Value::ValueTrue);
        return true;
    case Opcode::PushFalse:
        push_constant(Value::ValueFalse);
        return true;
    case Opcode::PushEmpty:
        push_constant(Value::ValueEmpty);
        return true;
    case Opcode::PushInt:
        if (ins.a > 0x7FFFFFFFu)
            return false;
        if (ins.a <= 0xFFFFu)
            push_constant(Value::NumberTag | ins.a);
        else
            push_constant(Value::NumberTag | ins.a, &ins.a, true);
        return true;
    case Opcode::PushConstant: {
        if (ins.a >= m_code->constants.size())
            return false;
        Value const& constant = m_code->constants[ins.a];
        if (constant.is_int32() && small(constant.as_int32()))
            push_constant(constant.bits());
        else
            push_constant(constant.bits(), &constant, false);
        return true;
    }
    case Opcode::Pop:
        if (m_stack.empty())
            return false;
        drop();
        return true;
    case Opcode::Dup:
        if (m_stack.empty())
            return false;
        push(copy_of(top(), top_home()));
        return true;
    case Opcode::Over:
        if (m_stack.size() < 2)
            return false;
        push(copy_of(top(1), top_home(1)));
        return true;
    case Opcode::Swap:
        if (m_stack.size() < 2)
            return false;
        if (top().where == Slot::InMemory)
            bind(top(), top_home());
        if (top(1).where == Slot::InMemory)
            bind(top(1), top_home(1));
        std::swap(top(), top(1));
        top().synced = false;
        top(1).synced = false;
        touch();
        return true;
    case Opcode::LoadReg:
        if (ins.a >= m_locals.size())
            return false;
        push(copy_of(m_locals[ins.a], local_home(ins.a)));
        return true;
    case Opcode::GetLocal:
    case Opcode::SetLocal: {
        // The dead zone (the hole) is the baseline's to report.
        if (ins.a >= m_locals.size() || (ins.op == Opcode::SetLocal && ((ins.flags & 1) != 0 || m_stack.empty())))
            return false;
        Slot& local = m_locals[ins.a];
        if (local.where == Slot::Constant && local.bits == Value::ValueEmpty)
            return false;
        if ((known_of(local) & KnownNotHole) == 0) {
            if (local.where == Slot::InMemory)
                bind(local, local_home(ins.a));
            Label const exit = exit_at(pc);
            a.test(static_cast<Reg>(local.reg), static_cast<Reg>(local.reg));
            a.j(Cond::Equal, exit);
            m_gpr[local.reg].known |= KnownNotHole;
            touch();
        }
        if (ins.op == Opcode::GetLocal) {
            push(copy_of(local, local_home(ins.a)));
            return true;
        }
        Slot const copy = copy_of(top(), top_home());
        release(local);
        local = copy;
        touch();
        return true;
    }
    case Opcode::StoreReg: {
        if (ins.a >= m_locals.size() || m_stack.empty())
            return false;
        if (top().where == Slot::InMemory)
            bind(top(), top_home());
        Slot value = top();
        m_stack.pop_back(); // its register is the local's now
        value.synced = false;
        release(m_locals[ins.a]);
        m_locals[ins.a] = value;
        touch();
        return true;
    }
    case Opcode::StoreRegKeep: {
        if (ins.a >= m_locals.size() || m_stack.empty())
            return false;
        Slot const copy = copy_of(top(), top_home());
        release(m_locals[ins.a]);
        m_locals[ins.a] = copy;
        touch();
        return true;
    }
    case Opcode::LoadArgument: {
        if (m_inlined.active) {
            // The call's own operand, where this code already has it.
            if (ins.a >= m_inlined.argc) {
                push_constant(Value::ValueUndefined);
                return true;
            }
            std::size_t const at = m_inlined.split - m_inlined.argc + ins.a;
            push(copy_of(m_stack[at], stack_home(at)));
            return true;
        }
        if (!m_layout.arguments || ins.a >= (1u << 24))
            return false;
        Reg const value = take_gpr();
        Label const done = a.label();
        a.mov32(value, static_cast<std::uint32_t>(Value::ValueUndefined));
        a.mov(Reg::rax, Mem::at(frame_reg, m_layout.frame_incoming_size));
        a.cmp(Reg::rax, static_cast<std::int32_t>(ins.a));
        a.j(Cond::BelowOrEqual, done);
        a.mov(Reg::rax, Mem::at(frame_reg, m_layout.frame_incoming_data));
        a.mov(value, Mem::at(Reg::rax, 8 * static_cast<std::int32_t>(ins.a)));
        a.bind(done);
        push_gpr(value, false, KnownNotHole);
        return true;
    }
    case Opcode::LoadThis: {
        if (m_inlined.active) {
            // A written-in callee's `this` is the call's own operand (the
            // callee is strict code, which takes it as it is).
            std::size_t const at = m_inlined.split - m_inlined.argc - 1;
            push(copy_of(m_stack[at], stack_home(at)));
            return true;
        }
        // The frame's own; one kept in the function's environment, and a
        // derived constructor's before super(), are the baseline's.
        Reg const value = take_gpr();
        Label const exit = exit_at(pc);
        a.mov(Reg::rax, Mem::at(frame_reg, m_layout.frame_function_env));
        a.test(Reg::rax, Reg::rax);
        a.j(Cond::NotEqual, exit);
        a.mov(value, Mem::at(frame_reg, m_layout.frame_this));
        a.test(value, value);
        a.j(Cond::Equal, exit);
        push_gpr(value, false, KnownNotHole);
        return true;
    }
    case Opcode::GetScoped: {
        // A binding of an environment out from this one, read as the
        // baseline reads it; its dead zone and a missing environment leave.
        // Read once in a run of instructions (which writes no binding).
        if (!m_layout.scopes || ins.a > 16 || ins.b >= (1u << 20) || ins.flags != 0)
            return false;
        // (Remembered under a key no name has: the hops and the slot, with
        // the low bit set; for a written-in callee, as a member of its
        // function, whose scope the hops start from.)
        JsString const* const scoped_key
            = reinterpret_cast<JsString const*>(static_cast<std::uintptr_t>((static_cast<std::uint64_t>(ins.a) << 24 | ins.b) << 1 | 1u));
        Reg function = Reg::rax;
        if (m_inlined.active) {
            // A written-in callee's innermost environment is its
            // function's scope (it makes none of its own).
            std::size_t const at = m_inlined.split - m_inlined.argc - 2;
            function = as_boxed(m_stack[at], stack_home(at));
        }
        std::uint8_t const scoped_base = m_inlined.active ? number(function) : std::uint8_t { 0 };
        if (Remembered const* const known = remembered(scoped_key, m_inlined.active, scoped_base)) {
            GprState const& state = m_gpr[known->reg];
            push_gpr(static_cast<Reg>(known->reg), state.unboxed, state.known);
            return true;
        }
        Reg const value = take_gpr();
        Label const exit = exit_at(pc);
        std::int32_t const at = static_cast<std::int32_t>(ins.b) * m_layout.binding_size;
        if (m_inlined.active) {
            a.mov(Reg::rax, Mem::at(function, m_layout.function_scope));
        } else {
            a.mov(Reg::rax, Mem::at(frame_reg, m_layout.frame_envs_base));
            a.mov32(Reg::rdx, Mem::at(frame_reg, m_layout.frame_envs_size));
            a.mov(Reg::rax, Mem::at_index(Reg::rax, Reg::rdx, 8, -8));
        }
        for (std::uint32_t i = 0; i < ins.a; ++i) {
            a.test(Reg::rax, Reg::rax);
            a.j(Cond::Equal, exit);
            a.mov(Reg::rax, Mem::at(Reg::rax, m_layout.env_outer));
        }
        a.test(Reg::rax, Reg::rax);
        a.j(Cond::Equal, exit);
        a.mov(value, Mem::at(Reg::rax, m_layout.env_bindings_begin));
        a.mov(Reg::rdx, Mem::at(Reg::rax, m_layout.env_bindings_end));
        a.sub(Reg::rdx, value);
        a.cmp(Reg::rdx, static_cast<std::int32_t>((ins.b + 1) * static_cast<std::uint32_t>(m_layout.binding_size)));
        a.j(Cond::Below, exit);
        a.cmp8(Mem::at(value, at + m_layout.binding_initialized), 0);
        a.j(Cond::Equal, exit);
        a.mov(value, Mem::at(value, at + m_layout.binding_value));
        push_gpr(value, false, 0);
        remember(scoped_key, m_inlined.active, scoped_base, value);
        return true;
    }
    case Opcode::ToNumeric:
        return !m_stack.empty() && (known_of(top()) & KnownNumber) != 0;
    case Opcode::Inc:
    case Opcode::Dec: {
        if (m_stack.empty())
            return false;
        Slot& value = top();
        if (value.where == Slot::InXmm) {
            Xmm const x = as_double(value, top_home(), pc);
            Xmm const result = take_xmm();
            a.mov32(Reg::rax, 1u);
            a.xorpd(scratch_xmm, scratch_xmm);
            a.cvtsi2sd(scratch_xmm, Reg::rax);
            a.movsd(result, x);
            if (ins.op == Opcode::Inc)
                a.addsd(result, scratch_xmm);
            else
                a.subsd(result, scratch_xmm);
            drop();
            push_xmm(result);
            return true;
        }
        if ((known_of(value) & KnownInt32) == 0 || value.where == Slot::Constant)
            return false;
        Reg const r = as_int32(value, top_home(), pc);
        Reg const result = take_gpr();
        Label const exit = exit_at(pc);
        a.mov32(result, r);
        if (ins.op == Opcode::Inc)
            a.add32(result, 1);
        else
            a.sub32(result, 1);
        a.j(Cond::Overflow, exit);
        drop();
        push_gpr(result, true, KnownInt32 | KnownNumber | KnownNotHole);
        return true;
    }
    case Opcode::Binary:
        return binary_native(pc, ins);
    case Opcode::Nop:
        return true;
    case Opcode::Jump:
        if (ins.a >= count() || (m_inlined.active && ins.a <= pc))
            return false;
        flush_all();
        note_edge(ins.a);
        a.jmp(target_label(ins.a));
        return true;
    case Opcode::JumpIfFalse:
    case Opcode::JumpIfTrue:
    case Opcode::JumpIfFalseKeep:
    case Opcode::JumpIfTrueKeep:
        return truth_jump_native(pc, ins, false);
    case Opcode::JumpIfNullish:
    case Opcode::JumpIfNotNullishKeep:
    case Opcode::JumpIfNotUndefined:
    case Opcode::JumpIfEmpty:
        return nullish_jump_native(pc, ins);
    case Opcode::Unary: {
        if (static_cast<UnaryOp>(ins.a) != UnaryOp::Not || m_stack.empty() || pc + 1 >= count())
            return false;
        Instruction const& next = m_code->code[pc + 1];
        if ((next.op == Opcode::JumpIfFalse || next.op == Opcode::JumpIfTrue || next.op == Opcode::JumpIfFalseKeep
                || next.op == Opcode::JumpIfTrueKeep)
            && !leader_at(pc + 1)) {
            // A not and the jump on it: the jump, the other way round.
            if (!truth_jump_native(pc, next, true))
                return false;
            m_skip = pc + 1;
            return true;
        }
        // A boolean turned round (true and false differ in the low bit).
        Slot& value = top();
        if (value.where != Slot::InGpr || m_gpr[value.reg].unboxed || (m_gpr[value.reg].known & KnownBoolean) == 0)
            return false;
        Reg const r = static_cast<Reg>(value.reg);
        m_gpr[value.reg].locked = true;
        Reg const result = take_gpr();
        a.mov32(Reg::rax, 1u);
        a.mov(result, r);
        a.xor_(result, Reg::rax);
        drop();
        push_gpr(result, false, KnownBoolean | KnownNotHole);
        return true;
    }
    case Opcode::Return:
        return !m_inlined.active && return_native(pc);
    case Opcode::Call:
        return call_native(pc, ins) || quick_native(pc, ins) || inline_call(pc, ins);
    case Opcode::GetName:
        return global_native(pc, ins);
    case Opcode::GetMemberNamed:
        return m_stack.empty() ? false : member_native(pc, ins);
    case Opcode::GetMember:
        return element_native(pc, ins);
    case Opcode::PutMember:
    case Opcode::PutMemberKeep:
        return element_store_native(pc, ins);
    default:
        return false;
    }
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

Invoke write_invoke(Layout const& layout, CodeSpace& space)
{
#if defined(__x86_64__) && defined(__linux__)
    // The prologue of a block's code (Writer::write), so that a callee
    // that leaves its code some other way than by returning leaves through
    // this frame, as it would through its caller's; then the call, as a
    // Call's template makes it.
    if (!layout.pushes || layout.activation_serial == nullptr)
        return nullptr;
    constexpr std::int32_t kept_slot = -64; // the third word under the saved registers: the invocation
    AssemblerX64 a;
    a.reserve(256, 4);
    Label const declined = a.label();
    Label const out = a.label();
    a.push(Reg::rbp);
    a.mov(Reg::rbp, Reg::rsp);
    a.push(interpreter_reg);
    a.push(frame_reg);
    a.push(tag_reg);
    a.push(registers_reg);
    a.push(top_reg);
    a.sub(Reg::rsp, frame_words + shadow_space);
    a.mov(interpreter_reg, arg0);
    a.mov(frame_reg, arg1);
    a.mov(Mem::at(Reg::rbp, next_slot), arg2);
    a.mov(Mem::at(Reg::rbp, kept_slot), arg3);
    a.mov(Reg::r10, arg3);
    a.mov_imm64(Reg::rax, reinterpret_cast<std::uint64_t>(layout.activation_serial));
    a.mov(Reg::rcx, Mem::at(Reg::rax));
    a.add(Reg::rcx, 1);
    a.mov(Mem::at(Reg::rax), Reg::rcx);
    a.mov(Mem::at(Reg::rbp, token_slot), Reg::rcx);
    a.mov_imm64(tag_reg, Value::NumberTag);
    a.mov(registers_reg, Mem::at(frame_reg, layout.frame_registers));
    a.mov(top_reg, Mem::at(frame_reg, layout.frame_stack_top));
    a.mov(Reg::r8, Mem::at(Reg::r10, static_cast<std::int32_t>(offsetof(Invocation, entry))));
    a.mov(Reg::rax, Mem::at(Reg::r10, static_cast<std::int32_t>(offsetof(Invocation, function))));
    a.mov(Reg::rcx, Mem::at(Reg::r10, static_cast<std::int32_t>(offsetof(Invocation, argc))));
    a.mov(Reg::rdx, Mem::at(Reg::r10, static_cast<std::int32_t>(offsetof(Invocation, this_and_arguments))));
    a.lea(Reg::r11, declined);
    a.call(Reg::r8);
    // Returned to: the result in rax, the caller's frame the one running.
    a.mov(Reg::rcx, Mem::at(Reg::rbp, kept_slot));
    a.mov(Mem::at(Reg::rcx, static_cast<std::int32_t>(offsetof(Invocation, result))), Reg::rax);
    a.mov32(Reg::rax, invoked);
    a.bind(out);
    a.lea(Reg::rsp, Mem::at(Reg::rbp, -saved_under_rbp));
    a.pop(top_reg);
    a.pop(registers_reg);
    a.pop(tag_reg);
    a.pop(frame_reg);
    a.pop(interpreter_reg);
    a.pop(Reg::rbp);
    a.ret();
    a.bind(declined);
    a.mov32(Reg::rax, invoke_declined);
    a.jmp(out);
    if (!a.finish())
        return nullptr;
    std::byte* const base = space.reserve(a.size());
    if (base == nullptr)
        return nullptr;
    std::memcpy(base, a.bytes().data(), a.size());
    if (!space.seal(base, a.size(), 0))
        return nullptr;
    return reinterpret_cast<Invoke>(base);
#else
    static_cast<void>(layout);
    static_cast<void>(space);
    return nullptr;
#endif
}

std::unique_ptr<Code> compile_optimized(CodeBlock const& block, FeedbackVector* feedback, Layout const& layout, Helpers const& helpers, CodeSpace& space)
{
#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__linux__) || defined(_WIN32))
    if (!block.jit || feedback == nullptr)
        return nullptr;
    return Optimizer(block, feedback, layout, helpers, space).write_optimized();
#else
    static_cast<void>(block);
    static_cast<void>(feedback);
    static_cast<void>(layout);
    static_cast<void>(helpers);
    static_cast<void>(space);
    return nullptr;
#endif
}

}

namespace sashfold::js::jit {

namespace {

std::atomic<int> chosen_mode { -1 };
std::atomic<std::uint32_t> chosen_threshold { 0 };
std::atomic<std::int64_t> chosen_optimize_threshold { -1 };
// Calls of the code's own a function's baseline code takes before it is
// given optimized code: enough for its sites to have seen what they see.
constexpr std::uint32_t default_optimize_threshold = 1000;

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

std::uint32_t optimize_threshold()
{
    std::int64_t value = chosen_optimize_threshold.load(std::memory_order_relaxed);
    if (value < 0) {
        value = default_optimize_threshold;
        if (char const* const asked = std::getenv("SASHFOLD_OPT_THRESHOLD")) {
            long const parsed = std::strtol(asked, nullptr, 10);
            if (parsed >= 0 && parsed < 1000000000)
                value = parsed;
        }
        chosen_optimize_threshold.store(value, std::memory_order_relaxed);
    }
    return static_cast<std::uint32_t>(value);
}

void set_optimize_threshold(std::uint32_t count)
{
    chosen_optimize_threshold.store(count, std::memory_order_relaxed);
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
