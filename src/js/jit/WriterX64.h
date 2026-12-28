#pragma once

// The x86-64 code writers' shared part: the registers a block's code keeps
// for its whole run, the calling convention, and the baseline compiler's
// Writer, which the optimizing compilers derive from (Baseline.cpp holds
// its members; GraphCode.cpp the compiler that works from the graph).

#include "js/Bytecode.h"
#include "js/Feedback.h"
#include "js/Object.h"
#include "js/jit/AssemblerX64.h"
#include "js/jit/Baseline.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

namespace sashfold::js::jit::x64 {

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
inline Mem operand(std::uint32_t below)
{
    return Mem::at(top_reg, -8 * static_cast<std::int32_t>(below + 1));
}

inline Cond inverse(Cond condition)
{
    return static_cast<Cond>(static_cast<std::uint8_t>(condition) ^ 1);
}

// An immediate a page cannot choose more than sixteen bits of: wider
// numbers are loaded from the block's pools (§7, no page-chosen constant in
// executable bytes).
inline bool small(std::int32_t value)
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
        m_body_dispatch = a.label();
        m_body_left = a.label();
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

    // A compiler whose instructions run with the stack pointer somewhere
    // other than where the prologue leaves it (room of its own under it)
    // binds the two labels the templates leave by — to the table, and
    // after a step that did not go on — itself, and puts the stack pointer
    // back there. And where a call of the function begins, the frame
    // pushed, when that is not the first instruction's code.
    virtual bool own_body_labels() const { return false; }
    virtual Label function_entry() { return m_at[0]; }
    // Written for what the writing finds out alone: nothing is placed.
    virtual bool body_only() const { return false; }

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
    Label m_body_dispatch; // m_dispatch and m_left as the instructions' code reaches them
    Label m_body_left;
    // A comparison's template takes the conditional jump after it at once.
    bool m_fuse = true;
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

}
