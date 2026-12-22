// The compiled tier, AArch64 (Jit.h; the x86-64 one is Jit.cpp, whose
// design this follows): one pass over Code's words, each instruction it
// covers becoming machine code over the interpreter's frame slots, each it
// does not, and each slow path, an exit to the interpreter at that
// instruction. Entered at any compiled instruction (Native::entry_at);
// compiled functions of a module call each other directly, their frame
// records pushed as the machine's own; any exit unwinds the machine stack
// to the entry trampoline.
//
// Registers: x19 the frame, x20 memory 0's bytes, x21 their length, x22
// the Exit record, x23 the interrupt flag, x24 the global values (all
// callee-saved, AAPCS64); x9–x12 and x16/x17, v0/v1 scratch. Every value
// lives in its slot between instructions (no register cache yet).
//
// Instructions the JS JIT's assembler has come from it; the others are
// encoded here from the Arm Architecture Reference Manual (A64).

#if defined(__aarch64__)

#    include "js/jit/AssemblerA64.h"
#    include "wasm/JitShared.h"
#    include "wasm/Machine.h"
#    include "wasm/Module.h"
#    include "wasm/Opcodes.h"

#    include <algorithm>
#    include <array>
#    include <bit>
#    include <cstdio>
#    include <cstdlib>
#    include <cstring>
#    include <map>
#    include <optional>
#    include <string>
#    include <unordered_map>
#    include <vector>

namespace sashfold::wasm::jit {

namespace {

using detail::EntryPoint;
using detail::indirect_target;
using detail::instruction_after;
using detail::aggregate_step;
using detail::is_aggregate;
using detail::is_vector;
using detail::vector_step;
using detail::NativeCode;
using js::jit::ACond;
using js::jit::ALabel;
using js::jit::AssemblerA64;
using X = js::jit::XReg;

constexpr X FP = X::x19;
constexpr X MEM = X::x20;
constexpr X LEN = X::x21;
constexpr X EXIT = X::x22;
constexpr X IRQ = X::x23;
constexpr X GLOBALS = X::x24;
constexpr X A = X::x9;
constexpr X B = X::x10;
constexpr X C = X::x11;
constexpr X D = X::x12;
constexpr X T0 = X::x16;
constexpr X T1 = X::x17;

constexpr std::uint32_t r(X x) { return static_cast<std::uint32_t>(x); }
constexpr std::uint32_t cond(ACond c) { return static_cast<std::uint32_t>(c); }
constexpr std::uint32_t wide_bit(bool wide) { return wide ? 0x80000000u : 0; }
constexpr std::uint32_t double_bit(bool dbl) { return dbl ? 0x00400000u : 0; }

// The slots this pass reaches with a scaled 12-bit offset.
constexpr std::uint32_t max_slots = 4095;

// Where a slot's value is (Jit.cpp's register cache, in A64): in the slot,
// a constant not yet written, a copy of a local not yet made, a general or
// a float register; Copy: a slow path's record of a copy from a slot.
struct Loc {
    enum Kind : std::uint8_t { Mem, Const, Local, Gpr, Fpr, Copy };
    Kind kind = Mem;
    std::uint8_t reg = 0;
    bool single = false;     // an Fpr holding an f32
    std::uint64_t value = 0; // Const: the bits; Local, Copy: the local's slot
};

struct SlowExit {
    ALabel label;
    std::uint32_t pc;
    std::uint32_t height;
    std::vector<std::pair<std::uint32_t, Loc>> cached; // written back before leaving
};

class Compiler {
public:
    Compiler(Code const& code, Module const& module)
        : m_code(code)
        , m_module(module)
    {
    }
    std::shared_ptr<Native> run();
    void const* native_call() const { return m_native_call; }

private:
    Code const& m_code;
    Module const& m_module;
    AssemblerA64 a;
    void const* m_native_call = nullptr;
    ALabel m_epilogue;
    std::unordered_map<std::uint32_t, ALabel> m_labels; // wasm pc -> its label
    std::unordered_map<std::uint32_t, std::uint32_t> m_height_at;
    std::unordered_map<std::uint32_t, bool> m_bound;
    std::vector<SlowExit> m_slow;
    bool const m_report = std::getenv("SASHFOLD_WASM_JIT_REPORT") != nullptr;
    std::map<std::uint32_t, std::uint32_t> m_left;

    std::uint32_t w(std::uint32_t pc) const { return m_code.words[pc]; }
    void emit(std::uint32_t word) { a.emit_u32(word); }
    ALabel label_at(std::uint32_t pc)
    {
        auto [it, made] = m_labels.try_emplace(pc);
        if (made)
            it->second = a.label();
        return it->second;
    }
    void branch_to(std::uint32_t target, std::uint32_t height)
    {
        m_height_at.emplace(target, height);
        a.b(label_at(target));
    }
    void branch_to(ACond c, std::uint32_t target, std::uint32_t height)
    {
        m_height_at.emplace(target, height);
        a.b(c, label_at(target));
    }
    ALabel slow_label(std::uint32_t pc, std::uint32_t height)
    {
        ALabel const l = a.label();
        SlowExit exit { l, pc, height, {} };
        for (std::uint32_t s = m_code.local_slots; s < height; ++s) {
            Loc const& c = m_loc[s];
            if (c.kind == Loc::Local) {
                Loc const& source = m_loc[c.value]; // the local's value as it is now
                exit.cached.push_back({ s, source.kind == Loc::Mem ? Loc { Loc::Copy, 0, false, c.value } : source });
            } else if (c.kind != Loc::Mem) {
                exit.cached.push_back({ s, c });
            }
        }
        for (std::uint32_t s = 0; s < m_code.local_slots && s < height; ++s) {
            if (m_loc[s].kind != Loc::Mem)
                exit.cached.push_back({ s, m_loc[s] });
        }
        m_slow.push_back(std::move(exit));
        return l;
    }

    // --- The register cache ---
    std::vector<Loc> m_loc; // by slot
    static constexpr std::uint32_t no_owner = 0xFFFFFFFFu;
    std::array<std::uint32_t, 32> m_gpr_owner {};
    std::array<std::uint32_t, 32> m_fpr_owner {};
    std::vector<bool> m_target;

    void write_back(std::uint32_t s, Loc const& l)
    {
        switch (l.kind) {
        case Loc::Mem:
            break;
        case Loc::Const:
            if (l.value == 0) {
                a.str(X::zr, FP, static_cast<std::int32_t>(s * 8));
            } else {
                a.mov_imm64(T0, l.value);
                st(s, T0);
            }
            break;
        case Loc::Local: {
            Loc const& source = m_loc[l.value];
            if (source.kind == Loc::Mem) {
                ld(T0, static_cast<std::uint32_t>(l.value));
                st(s, T0);
            } else {
                write_back(s, source);
            }
            break;
        }
        case Loc::Copy:
            ld(T0, static_cast<std::uint32_t>(l.value));
            st(s, T0);
            break;
        case Loc::Gpr:
            st(s, static_cast<X>(l.reg));
            break;
        case Loc::Fpr:
            if (l.single) {
                emit(0x1E260000u | std::uint32_t { l.reg } << 5 | r(T0)); // fmov w16, s<reg>
                st(s, T0);
            } else {
                std_slot(s, l.reg);
            }
            break;
        }
    }
    void release(Loc const& l)
    {
        if (l.kind == Loc::Gpr)
            m_gpr_owner[l.reg] = no_owner;
        else if (l.kind == Loc::Fpr)
            m_fpr_owner[l.reg] = no_owner;
    }
    void forget(std::uint32_t s)
    {
        release(m_loc[s]);
        m_loc[s] = {};
    }
    void spill(std::uint32_t s)
    {
        write_back(s, m_loc[s]);
        forget(s);
    }
    void flush(std::uint32_t h)
    {
        for (std::uint32_t s = m_code.local_slots; s < h; ++s)
            spill(s);
        for (std::uint32_t s = 0; s < m_code.local_slots && s < h; ++s)
            spill(s);
    }
    bool cache_empty(std::uint32_t h) const
    {
        for (std::uint32_t s = 0; s < h; ++s) {
            if (m_loc[s].kind != Loc::Mem)
                return false;
        }
        return true;
    }
    void reset_cache()
    {
        std::fill(m_loc.begin(), m_loc.end(), Loc {});
        m_gpr_owner.fill(no_owner);
        m_fpr_owner.fill(no_owner);
    }
    // A register for slot `owner`, writing back the lowest slot below
    // `keep` (the current op's operands) when none is free. Never x18
    // (Apple's platform register) nor the scratch ones.
    X take_gpr(std::uint32_t owner, std::uint32_t keep)
    {
        static constexpr X pool[] = { X::x1, X::x2, X::x3, X::x4, X::x5, X::x6, X::x7, X::x13, X::x14, X::x15 };
        for (int pass = 0; pass < 2; ++pass) {
            for (X x : pool) {
                if (m_gpr_owner[r(x)] == no_owner) {
                    m_gpr_owner[r(x)] = owner;
                    return x;
                }
            }
            std::uint32_t victim = no_owner;
            for (X x : pool) {
                if (m_gpr_owner[r(x)] < keep && (victim == no_owner || m_gpr_owner[r(x)] < victim))
                    victim = m_gpr_owner[r(x)];
            }
            spill(victim);
        }
        std::abort();
    }
    std::uint32_t take_fpr(std::uint32_t owner, std::uint32_t keep)
    {
        static constexpr std::uint32_t pool[] = { 2, 3, 4, 5, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23 };
        for (int pass = 0; pass < 2; ++pass) {
            for (std::uint32_t v : pool) {
                if (m_fpr_owner[v] == no_owner) {
                    m_fpr_owner[v] = owner;
                    return v;
                }
            }
            std::uint32_t victim = no_owner;
            for (std::uint32_t v : pool) {
                if (m_fpr_owner[v] < keep && (victim == no_owner || m_fpr_owner[v] < victim))
                    victim = m_fpr_owner[v];
            }
            spill(victim);
        }
        std::abort();
    }
    X in_gpr(std::uint32_t s, std::uint32_t keep)
    {
        Loc const l = m_loc[s];
        if (l.kind == Loc::Gpr)
            return static_cast<X>(l.reg);
        X const x = take_gpr(s, keep);
        switch (l.kind) {
        case Loc::Mem:
            ld(x, s);
            break;
        case Loc::Const:
            a.mov_imm64(x, l.value);
            break;
        case Loc::Local: {
            Loc const source = m_loc[l.value]; // where the local is now (taking x may have moved it)
            if (source.kind == Loc::Gpr)
                a.mov(x, static_cast<X>(source.reg));
            else if (source.kind == Loc::Fpr)
                emit((source.single ? 0x1E260000u : 0x9E660000u) | std::uint32_t { source.reg } << 5 | r(x)); // fmov w/x, s/d
            else if (source.kind == Loc::Const)
                a.mov_imm64(x, source.value);
            else
                ld(x, static_cast<std::uint32_t>(l.value));
            break;
        }
        case Loc::Fpr:
            emit((l.single ? 0x1E260000u : 0x9E660000u) | std::uint32_t { l.reg } << 5 | r(x));
            m_fpr_owner[l.reg] = no_owner;
            break;
        case Loc::Gpr:
        case Loc::Copy:
            break;
        }
        m_loc[s] = { Loc::Gpr, static_cast<std::uint8_t>(r(x)), false, 0 };
        return x;
    }
    std::uint32_t in_fpr(std::uint32_t s, bool single, std::uint32_t keep)
    {
        Loc const l = m_loc[s];
        if (l.kind == Loc::Fpr)
            return l.reg;
        std::uint32_t const v = take_fpr(s, keep);
        Loc const source = l.kind == Loc::Local ? m_loc[l.value] : Loc {};
        switch (l.kind) {
        case Loc::Local:
            if (source.kind == Loc::Fpr) {
                emit(0x1E604000u | std::uint32_t { source.reg } << 5 | v); // fmov d<v>, d<src>
                break;
            }
            if (source.kind == Loc::Gpr) {
                fmov_to_d(v, static_cast<X>(source.reg));
                break;
            }
            if (source.kind == Loc::Const) {
                a.mov_imm64(T0, source.value);
                fmov_to_d(v, T0);
                break;
            }
            ldd(v, static_cast<std::uint32_t>(l.value));
            break;
        case Loc::Mem:
            ldd(v, s); // an f32 is the low half
            break;
        case Loc::Const:
            a.mov_imm64(T0, l.value);
            fmov_to_d(v, T0);
            break;
        case Loc::Gpr:
            fmov_to_d(v, static_cast<X>(l.reg));
            m_gpr_owner[l.reg] = no_owner;
            break;
        case Loc::Fpr:
        case Loc::Copy:
            break;
        }
        m_loc[s] = { Loc::Fpr, static_cast<std::uint8_t>(v), single, 0 };
        return v;
    }
    void set_gpr(std::uint32_t s, X x)
    {
        m_gpr_owner[r(x)] = s;
        m_loc[s] = { Loc::Gpr, static_cast<std::uint8_t>(r(x)), false, 0 };
    }
    void set_fpr(std::uint32_t s, std::uint32_t v, bool single)
    {
        m_fpr_owner[v] = s;
        m_loc[s] = { Loc::Fpr, static_cast<std::uint8_t>(v), single, 0 };
    }
    // Every pc a branch or an exception handler lands on.
    void find_targets()
    {
        std::uint32_t const length = static_cast<std::uint32_t>(m_code.words.size());
        m_target.assign(length + 1, false);
        auto mark = [&](std::uint32_t target) {
            if (target < length)
                m_target[target] = true;
        };
        for (std::uint32_t pc = 0; pc < length; ++pc) {
            if (!m_code.starts[pc])
                continue;
            switch (static_cast<Op>(w(pc))) {
            case Op::Jump:
            case Op::BrIfJump:
            case Op::BrUnlessJump:
            case Op::BrMove:
            case Op::BrIfMove:
            case Op::BrOnNullOp:
            case Op::BrOnNonNullOp:
            case Op::BrOnCastOp:
                mark(w(pc + 1));
                break;
            case Op::BrTableOp: {
                std::uint32_t const count = w(pc + 1);
                for (std::uint32_t i = 0; i <= count; ++i)
                    mark(w(pc + 2 + i * 3));
                break;
            }
            default:
                break;
            }
        }
        for (Handler const& handler : m_code.handlers) {
            for (Handler::Catch const& c : handler.catches) {
                if (c.kind != Handler::Catch::Kind::Delegate)
                    mark(c.target);
            }
        }
    }
    bool cached(std::uint32_t pc, std::uint32_t& h, std::uint32_t& next);
    bool generic(std::uint32_t pc, std::uint32_t& h, std::uint32_t& next, bool& ends);
    void slow(ACond c, std::uint32_t pc, std::uint32_t height) { a.b(c, slow_label(pc, height)); }

    // Frame slots.
    void ld(X x, std::uint32_t s) { a.ldr(x, FP, static_cast<std::int32_t>(s * 8)); }
    void st(std::uint32_t s, X x) { a.str(x, FP, static_cast<std::int32_t>(s * 8)); }
    void ldd(std::uint32_t v, std::uint32_t s) { emit(0xFD400000u | s << 10 | r(FP) << 5 | v); } // ldr d<v>, [x19, #s*8]
    void std_slot(std::uint32_t s, std::uint32_t v) { emit(0xFD000000u | s << 10 | r(FP) << 5 | v); }
    // A float's bits stored zero-extended (the slot convention).
    void st_single(std::uint32_t s, std::uint32_t v)
    {
        emit(0x1E260000u | v << 5 | r(A)); // fmov w9, s<v>
        st(s, A);
    }

    // Encodings beyond the assembler's.
    void alu(std::uint32_t base, bool wide, X d, X n, X m) { emit(base | wide_bit(wide) | r(m) << 16 | r(n) << 5 | r(d)); }
    void add_lsl(X d, X n, X m, std::uint32_t shift) { emit(0x8B000000u | r(m) << 16 | shift << 10 | r(n) << 5 | r(d)); }
    // q<t> to or from [FP + 8 * slot], and [MEM + T0] (LDR/STR Q, register offset).
    void vld(std::uint32_t q, std::uint32_t s)
    {
        a.mov_imm64(T1, static_cast<std::uint64_t>(s) * 8);
        emit(0x3CE06800u | r(T1) << 16 | r(FP) << 5 | q);
    }
    void vst(std::uint32_t s, std::uint32_t q)
    {
        a.mov_imm64(T1, static_cast<std::uint64_t>(s) * 8);
        emit(0x3CA06800u | r(T1) << 16 | r(FP) << 5 | q);
    }
    bool vector_inline(Op op, std::uint32_t const* imm, std::uint32_t pc, std::uint32_t& h, std::uint32_t& next);
    void mul(bool wide, X d, X n, X m) { emit(0x1B007C00u | wide_bit(wide) | r(m) << 16 | r(n) << 5 | r(d)); }
    void msub(bool wide, X d, X n, X m, X ra) { emit(0x1B008000u | wide_bit(wide) | r(m) << 16 | r(ra) << 10 | r(n) << 5 | r(d)); }
    void cmp(bool wide, X n, X m) { emit(0x6B00001Fu | wide_bit(wide) | r(m) << 16 | r(n) << 5); }
    void cmp_zero(bool wide, X n) { emit(0x7100001Fu | wide_bit(wide) | r(n) << 5); }
    void cset(X d, ACond c) { emit(0x1A9F07E0u | (cond(c) ^ 1) << 12 | r(d)); }
    void csel(bool wide, X d, X n, X m, ACond c) { emit(0x1A800000u | wide_bit(wide) | r(m) << 16 | cond(c) << 12 | r(n) << 5 | r(d)); }
    void unary(std::uint32_t base, bool wide, X d, X n) { emit(base | wide_bit(wide) | r(n) << 5 | r(d)); }
    void mov32(X d, X m) { emit(0x2A0003E0u | r(m) << 16 | r(d)); }
    void lsr_imm(X d, X n, std::uint32_t shift) { emit(0xD340FC00u | shift << 16 | r(n) << 5 | r(d)); }
    void fmov_to_d(std::uint32_t v, X x) { emit(0x9E670000u | r(x) << 5 | v); }
    void fop2(std::uint32_t base, bool dbl, std::uint32_t d, std::uint32_t n, std::uint32_t m) { emit(base | double_bit(dbl) | m << 16 | n << 5 | d); }
    void fop1(std::uint32_t base, bool dbl, std::uint32_t d, std::uint32_t n) { emit(base | double_bit(dbl) | n << 5 | d); }
    void fcmp(bool dbl, std::uint32_t n, std::uint32_t m) { emit(0x1E202000u | double_bit(dbl) | m << 16 | n << 5); }
    // [x20, x16]: memory 0 at the checked address.
    void mem(std::uint32_t base, X t) { emit(base | r(T0) << 16 | r(MEM) << 5 | r(t)); }

    // Leave for the interpreter at `pc`, `height` slots in use.
    void leave(std::uint32_t pc, std::uint32_t height)
    {
        a.mov_imm32(A, exit_resume);
        a.str32(A, EXIT, 0);
        a.mov_imm32(A, pc);
        a.str32(A, EXIT, 4);
        a.mov_imm32(A, height);
        a.str32(A, EXIT, 8);
        a.b(m_epilogue);
    }
    void poll_interrupt(std::uint32_t target, std::uint32_t pc, std::uint32_t height)
    {
        if (target > pc)
            return;
        a.ldrb(A, IRQ, 0);
        a.cbnz32(A, slow_label(pc, height));
    }
    void move_down(std::uint32_t to, std::uint32_t from, std::uint32_t keep)
    {
        for (std::uint32_t i = 0; i < keep; ++i) {
            ld(A, from + i);
            st(to + i, A);
        }
    }
    // Calls compiled code at x9 (Code::native_call), the arguments at slot
    // `args`: this frame's record first says where it stands; a refusal
    // leaves the call to the interpreter at `height`.
    void call_compiled(std::uint32_t pc, std::uint32_t height, std::uint32_t args)
    {
        a.ldr(B, EXIT, 48);
        a.ldr(C, B, 8);
        a.ldr(D, B, 0);
        add_lsl(D, D, C, 5);
        a.mov_imm32(C, pc);
        a.str32(C, D, frame_pc - frame_bytes);
        a.stp_pre(FP, X::x30, X::sp, -16);
        if (args * 8 <= 4095) {
            a.add(FP, FP, args * 8);
        } else {
            a.mov_imm64(C, std::uint64_t { args } * 8);
            a.add(FP, FP, C);
        }
        a.blr(A);
        a.ldp_post(FP, X::x30, X::sp, 16);
        a.cbnz32(X::x0, slow_label(pc, height));
    }

    bool instruction(std::uint32_t pc, std::uint32_t& h, std::uint32_t& next, bool& ends);
    std::shared_ptr<Native> disagree(std::uint32_t pc, std::uint32_t expected, std::uint32_t got)
    {
        if (std::getenv("SASHFOLD_WASM_JIT_STRICT") != nullptr) {
            std::fprintf(stderr, "wasm jit: function %u pc %u: height %u, compiled at %u\n", m_code.function_index, pc, expected, got);
            std::abort();
        }
        return nullptr;
    }
};

// An instruction through the register cache, or false (nothing emitted)
// for one it does not take.
bool Compiler::cached(std::uint32_t pc, std::uint32_t& h, std::uint32_t& next)
{
    Op const op = static_cast<Op>(w(pc));
    std::uint32_t const* imm = m_code.words.data() + pc + 1;
    auto int_binary = [&](std::uint32_t base, bool wide) {
        X const x = in_gpr(h - 2, h - 2);
        X const y = in_gpr(h - 1, h - 2);
        alu(base, wide, x, x, y);
        forget(h - 1);
        h -= 1;
    };
    auto int_mul = [&](bool wide) {
        X const x = in_gpr(h - 2, h - 2);
        X const y = in_gpr(h - 1, h - 2);
        mul(wide, x, x, y);
        forget(h - 1);
        h -= 1;
    };
    auto int_shift = [&](std::uint32_t base, bool wide, bool left_rotate) {
        X const x = in_gpr(h - 2, h - 2);
        X const y = in_gpr(h - 1, h - 2);
        if (left_rotate)
            alu(0x4B000000u, wide, y, X::zr, y);
        alu(base, wide, x, x, y);
        forget(h - 1);
        h -= 1;
    };
    auto int_compare = [&](bool wide, ACond c) {
        X const x = in_gpr(h - 2, h - 2);
        X const y = in_gpr(h - 1, h - 2);
        cmp(wide, x, y);
        cset(x, c);
        forget(h - 1);
        h -= 1;
    };
    auto float_binary = [&](std::uint32_t base, bool dbl) {
        std::uint32_t const x = in_fpr(h - 2, !dbl, h - 2);
        std::uint32_t const y = in_fpr(h - 1, !dbl, h - 2);
        fop2(base, dbl, x, x, y);
        forget(h - 1);
        h -= 1;
    };
    auto float_unary = [&](std::uint32_t base, bool dbl) {
        std::uint32_t const x = in_fpr(h - 1, !dbl, h - 1);
        fop1(base, dbl, x, x);
    };
    auto float_compare = [&](bool dbl, ACond c) {
        std::uint32_t const x = in_fpr(h - 2, !dbl, h - 2);
        std::uint32_t const y = in_fpr(h - 1, !dbl, h - 2);
        fcmp(dbl, x, y);
        forget(h - 1);
        forget(h - 2);
        X const t = take_gpr(h - 2, h - 2);
        cset(t, c);
        set_gpr(h - 2, t);
        h -= 1;
    };
    bool const memory0 = !m_module.memories.empty() && !m_module.memories[0].limits.is64;
    // x16 = address + offset, checked; a failed check leaves with the cache written back.
    auto address = [&](std::uint32_t at, std::uint32_t size) {
        std::uint64_t const offset = imm[1] | (std::uint64_t { imm[2] } << 32);
        X const x = in_gpr(at, at);
        if (offset == 0) {
            a.mov(T0, x);
        } else {
            a.mov_imm64(T0, offset);
            a.add(T0, x, T0);
        }
        a.add(T1, T0, size);
        a.cmp(T1, LEN);
        slow(ACond::hi, pc, h);
    };

    switch (op) {
    case Op::LocalGet1:
        m_loc[h] = { Loc::Local, 0, false, imm[0] };
        h += 1;
        next = pc + 2;
        return true;
    case Op::I32Const:
    case Op::F32Const:
        m_loc[h] = { Loc::Const, 0, false, imm[0] };
        h += 1;
        next = pc + 2;
        return true;
    case Op::I64Const:
    case Op::F64Const:
        m_loc[h] = { Loc::Const, 0, false, imm[0] | (std::uint64_t { imm[1] } << 32) };
        h += 1;
        next = pc + 3;
        return true;
    case Op::LocalSet1:
    case Op::LocalTee1: {
        std::uint32_t const local = imm[0];
        bool const tee = op == Op::LocalTee1;
        Loc const v = m_loc[h - 1];
        if (!(v.kind == Loc::Local && v.value == local)) {
            // Copies of the local's old value still pending are made first.
            for (std::uint32_t s = m_code.local_slots; s + 1 < h; ++s) {
                if (m_loc[s].kind == Loc::Local && m_loc[s].value == local)
                    spill(s);
            }
            switch (v.kind) {
            case Loc::Gpr:
            case Loc::Fpr:
                // The register becomes the local's; a tee leaves a pending copy.
                forget(local);
                m_loc[local] = v;
                if (v.kind == Loc::Gpr)
                    m_gpr_owner[v.reg] = local;
                else
                    m_fpr_owner[v.reg] = local;
                m_loc[h - 1] = tee ? Loc { Loc::Local, 0, false, local } : Loc {};
                break;
            case Loc::Const:
                forget(local);
                m_loc[local] = v;
                if (!tee)
                    m_loc[h - 1] = {};
                break;
            case Loc::Local: {
                forget(local);
                X const x = in_gpr(h - 1, h - 1);
                m_gpr_owner[r(x)] = local;
                m_loc[local] = { Loc::Gpr, static_cast<std::uint8_t>(r(x)), false, 0 };
                m_loc[h - 1] = tee ? Loc { Loc::Local, 0, false, local } : Loc {};
                break;
            }
            case Loc::Mem:
            case Loc::Copy:
                forget(local);
                ld(T0, h - 1);
                st(local, T0);
                break;
            }
        } else if (!tee) {
            m_loc[h - 1] = {};
        }
        if (!tee)
            h -= 1;
        next = pc + 2;
        return true;
    }
    case Op::Drop1:
        forget(h - 1);
        h -= 1;
        next = pc + 1;
        return true;

    case Op::I32Add:
        int_binary(0x0B000000u, false);
        break;
    case Op::I32Sub:
        int_binary(0x4B000000u, false);
        break;
    case Op::I32And:
        int_binary(0x0A000000u, false);
        break;
    case Op::I32Or:
        int_binary(0x2A000000u, false);
        break;
    case Op::I32Xor:
        int_binary(0x4A000000u, false);
        break;
    case Op::I64Add:
        int_binary(0x0B000000u, true);
        break;
    case Op::I64Sub:
        int_binary(0x4B000000u, true);
        break;
    case Op::I64And:
        int_binary(0x0A000000u, true);
        break;
    case Op::I64Or:
        int_binary(0x2A000000u, true);
        break;
    case Op::I64Xor:
        int_binary(0x4A000000u, true);
        break;
    case Op::I32Mul:
    case Op::I64Mul:
        int_mul(op == Op::I64Mul);
        break;
    case Op::I32Shl:
        int_shift(0x1AC02000u, false, false);
        break;
    case Op::I32ShrU:
        int_shift(0x1AC02400u, false, false);
        break;
    case Op::I32ShrS:
        int_shift(0x1AC02800u, false, false);
        break;
    case Op::I32Rotr:
        int_shift(0x1AC02C00u, false, false);
        break;
    case Op::I32Rotl:
        int_shift(0x1AC02C00u, false, true);
        break;
    case Op::I64Shl:
        int_shift(0x1AC02000u, true, false);
        break;
    case Op::I64ShrU:
        int_shift(0x1AC02400u, true, false);
        break;
    case Op::I64ShrS:
        int_shift(0x1AC02800u, true, false);
        break;
    case Op::I64Rotr:
        int_shift(0x1AC02C00u, true, false);
        break;
    case Op::I64Rotl:
        int_shift(0x1AC02C00u, true, true);
        break;
    case Op::I32Eq:
        int_compare(false, ACond::eq);
        break;
    case Op::I32Ne:
        int_compare(false, ACond::ne);
        break;
    case Op::I32LtS:
        int_compare(false, ACond::lt);
        break;
    case Op::I32LtU:
        int_compare(false, ACond::lo);
        break;
    case Op::I32GtS:
        int_compare(false, ACond::gt);
        break;
    case Op::I32GtU:
        int_compare(false, ACond::hi);
        break;
    case Op::I32LeS:
        int_compare(false, ACond::le);
        break;
    case Op::I32LeU:
        int_compare(false, ACond::ls);
        break;
    case Op::I32GeS:
        int_compare(false, ACond::ge);
        break;
    case Op::I32GeU:
        int_compare(false, ACond::hs);
        break;
    case Op::I64Eq:
        int_compare(true, ACond::eq);
        break;
    case Op::I64Ne:
        int_compare(true, ACond::ne);
        break;
    case Op::I64LtS:
        int_compare(true, ACond::lt);
        break;
    case Op::I64LtU:
        int_compare(true, ACond::lo);
        break;
    case Op::I64GtS:
        int_compare(true, ACond::gt);
        break;
    case Op::I64GtU:
        int_compare(true, ACond::hi);
        break;
    case Op::I64LeS:
        int_compare(true, ACond::le);
        break;
    case Op::I64LeU:
        int_compare(true, ACond::ls);
        break;
    case Op::I64GeS:
        int_compare(true, ACond::ge);
        break;
    case Op::I64GeU:
        int_compare(true, ACond::hs);
        break;
    case Op::I32Eqz:
    case Op::I64Eqz: {
        X const x = in_gpr(h - 1, h - 1);
        cmp_zero(op == Op::I64Eqz, x);
        cset(x, ACond::eq);
        break;
    }
    case Op::I32WrapI64: {
        X const x = in_gpr(h - 1, h - 1);
        mov32(x, x);
        break;
    }
    case Op::I64ExtendI32S: {
        X const x = in_gpr(h - 1, h - 1);
        emit(0x93407C00u | r(x) << 5 | r(x)); // sxtw
        break;
    }
    case Op::I64ExtendI32U:
    case Op::I32ReinterpretF32:
    case Op::F32ReinterpretI32:
    case Op::I64ReinterpretF64:
    case Op::F64ReinterpretI64:
        break; // the same bits: the cache moves them between register kinds as used

    case Op::F32Add:
    case Op::F64Add:
        float_binary(0x1E202800u, op == Op::F64Add);
        break;
    case Op::F32Sub:
    case Op::F64Sub:
        float_binary(0x1E203800u, op == Op::F64Sub);
        break;
    case Op::F32Mul:
    case Op::F64Mul:
        float_binary(0x1E200800u, op == Op::F64Mul);
        break;
    case Op::F32Div:
    case Op::F64Div:
        float_binary(0x1E201800u, op == Op::F64Div);
        break;
    case Op::F32Min:
    case Op::F64Min:
        float_binary(0x1E205800u, op == Op::F64Min);
        break;
    case Op::F32Max:
    case Op::F64Max:
        float_binary(0x1E204800u, op == Op::F64Max);
        break;
    case Op::F32Sqrt:
    case Op::F64Sqrt:
        float_unary(0x1E21C000u, op == Op::F64Sqrt);
        break;
    case Op::F32Abs:
    case Op::F64Abs:
        float_unary(0x1E20C000u, op == Op::F64Abs);
        break;
    case Op::F32Neg:
    case Op::F64Neg:
        float_unary(0x1E214000u, op == Op::F64Neg);
        break;
    case Op::F32Eq:
    case Op::F64Eq:
        float_compare(op == Op::F64Eq, ACond::eq);
        break;
    case Op::F32Ne:
    case Op::F64Ne:
        float_compare(op == Op::F64Ne, ACond::ne);
        break;
    case Op::F32Lt:
    case Op::F64Lt:
        float_compare(op == Op::F64Lt, ACond::mi);
        break;
    case Op::F32Gt:
    case Op::F64Gt:
        float_compare(op == Op::F64Gt, ACond::gt);
        break;
    case Op::F32Le:
    case Op::F64Le:
        float_compare(op == Op::F64Le, ACond::ls);
        break;
    case Op::F32Ge:
    case Op::F64Ge:
        float_compare(op == Op::F64Ge, ACond::ge);
        break;
    case Op::F32ConvertI32S:
    case Op::F32ConvertI32U:
    case Op::F32ConvertI64S:
    case Op::F32ConvertI64U:
    case Op::F64ConvertI32S:
    case Op::F64ConvertI32U:
    case Op::F64ConvertI64S:
    case Op::F64ConvertI64U: {
        bool const dbl = op == Op::F64ConvertI32S || op == Op::F64ConvertI32U || op == Op::F64ConvertI64S || op == Op::F64ConvertI64U;
        bool const from_wide = op == Op::F32ConvertI64S || op == Op::F32ConvertI64U || op == Op::F64ConvertI64S || op == Op::F64ConvertI64U;
        bool const is_signed = op == Op::F32ConvertI32S || op == Op::F32ConvertI64S || op == Op::F64ConvertI32S || op == Op::F64ConvertI64S;
        X const x = in_gpr(h - 1, h - 1);
        forget(h - 1);
        std::uint32_t const v = take_fpr(h - 1, h - 1);
        emit((is_signed ? 0x1E220000u : 0x1E230000u) | double_bit(dbl) | wide_bit(from_wide) | r(x) << 5 | v);
        set_fpr(h - 1, v, !dbl);
        break;
    }
    case Op::F64PromoteF32:
    case Op::F32DemoteF64: {
        bool const promote = op == Op::F64PromoteF32;
        std::uint32_t const v = in_fpr(h - 1, promote, h - 1);
        emit((promote ? 0x1E22C000u : 0x1E624000u) | v << 5 | v);
        set_fpr(h - 1, v, !promote);
        break;
    }

    // --- memory 0: loads into a general register (a float's bits too) ---
    case Op::I32Load:
    case Op::F32Load:
    case Op::I64Load:
    case Op::F64Load:
    case Op::I32Load8U:
    case Op::I32Load8S:
    case Op::I32Load16U:
    case Op::I32Load16S:
    case Op::I64Load8U:
    case Op::I64Load8S:
    case Op::I64Load16U:
    case Op::I64Load16S:
    case Op::I64Load32U:
    case Op::I64Load32S: {
        if (imm[0] != 0 || !memory0)
            return false;
        std::uint32_t load = 0;
        std::uint32_t size = 0;
        switch (op) {
        case Op::I32Load:
        case Op::F32Load:
        case Op::I64Load32U:
            load = 0xB8606800u;
            size = 4;
            break;
        case Op::I64Load:
        case Op::F64Load:
            load = 0xF8606800u;
            size = 8;
            break;
        case Op::I32Load8U:
        case Op::I64Load8U:
            load = 0x38606800u;
            size = 1;
            break;
        case Op::I32Load8S:
            load = 0x38E06800u;
            size = 1;
            break;
        case Op::I64Load8S:
            load = 0x38A06800u;
            size = 1;
            break;
        case Op::I32Load16U:
        case Op::I64Load16U:
            load = 0x78606800u;
            size = 2;
            break;
        case Op::I32Load16S:
            load = 0x78E06800u;
            size = 2;
            break;
        case Op::I64Load16S:
            load = 0x78A06800u;
            size = 2;
            break;
        default:
            load = 0xB8A06800u;
            size = 4;
            break;
        }
        address(h - 1, size);
        forget(h - 1);
        X const t = take_gpr(h - 1, h - 1);
        mem(load, t);
        set_gpr(h - 1, t);
        next = pc + 4;
        return true;
    }
    case Op::I32Store:
    case Op::F32Store:
    case Op::I64Store:
    case Op::F64Store:
    case Op::I32Store8:
    case Op::I64Store8:
    case Op::I32Store16:
    case Op::I64Store16:
    case Op::I64Store32: {
        if (imm[0] != 0 || !memory0)
            return false;
        std::uint32_t const size = (op == Op::I32Store || op == Op::F32Store || op == Op::I64Store32) ? 4
            : (op == Op::I64Store || op == Op::F64Store)                                            ? 8
            : (op == Op::I32Store16 || op == Op::I64Store16)                                        ? 2
                                                                                                    : 1;
        X const value = in_gpr(h - 1, h - 2);
        address(h - 2, size);
        mem(size == 1 ? 0x38206800u : size == 2 ? 0x78206800u : size == 4 ? 0xB8206800u : 0xF8206800u, value);
        forget(h - 1);
        forget(h - 2);
        h -= 2;
        next = pc + 4;
        return true;
    }

    // --- branches on a value: the rest written back, the condition tested ---
    case Op::BrIfJump:
    case Op::BrUnlessJump: {
        X const c = in_gpr(h - 1, h - 1);
        // Operands below, then the locals, to their slots (not the condition).
        for (std::uint32_t s = m_code.local_slots; s + 1 < h; ++s)
            spill(s);
        for (std::uint32_t s = 0; s < m_code.local_slots; ++s)
            spill(s);
        poll_interrupt(imm[0], pc, h);
        forget(h - 1);
        h -= 1;
        m_height_at.emplace(imm[0], h);
        if (op == Op::BrIfJump)
            a.cbnz32(c, label_at(imm[0]));
        else
            a.cbz32(c, label_at(imm[0]));
        next = pc + 2;
        return true;
    }
    default:
        return false;
    }
    next = pc + 1;
    return true;
}

bool Compiler::instruction(std::uint32_t pc, std::uint32_t& h, std::uint32_t& next, bool& ends)
{
    ends = false;
    if (cached(pc, h, next))
        return true;
    flush(h);
    return generic(pc, h, next, ends);
}

// A vector instruction in NEON on its slots (a v128 takes two); false for
// one left to vector_step.
bool Compiler::vector_inline(Op op, std::uint32_t const* imm, std::uint32_t pc, std::uint32_t& h, std::uint32_t& next)
{
    // v0 = v0 <op> v1, for an encoding with Rd = Rn = 0, Rm = 1.
    auto binary = [&](std::uint32_t word, bool swap = false) {
        vld(0, swap ? h - 2 : h - 4);
        vld(1, swap ? h - 4 : h - 2);
        emit(word | 1u << 16);
        vst(h - 4, 0);
        h -= 2;
        next = pc + 1;
        return true;
    };
    // T0 = the i32 address at `at` + offset, checked against LEN.
    auto address = [&](std::uint32_t at) {
        std::uint64_t const offset = imm[1] | (std::uint64_t { imm[2] } << 32);
        ld(A, at);
        if (offset == 0) {
            a.mov(T0, A);
        } else {
            a.mov_imm64(T0, offset);
            a.add(T0, A, T0);
        }
        a.add(T1, T0, 16);
        a.cmp(T1, LEN);
        slow(ACond::hi, pc, h);
    };
    bool const memory0 = !m_module.memories.empty() && !m_module.memories[0].limits.is64;
    switch (op) {
    case Op::V128Load:
        if (imm[0] != 0 || !memory0)
            return false;
        address(h - 1);
        emit(0x3CE06800u | r(T0) << 16 | r(MEM) << 5 | 0);
        vst(h - 1, 0);
        h += 1;
        next = pc + 4;
        return true;
    case Op::V128Store:
        if (imm[0] != 0 || !memory0)
            return false;
        address(h - 3);
        vld(0, h - 2);
        emit(0x3CA06800u | r(T0) << 16 | r(MEM) << 5 | 0);
        h -= 3;
        next = pc + 4;
        return true;
    case Op::V128Const:
        a.mov_imm64(A, imm[0] | (std::uint64_t { imm[1] } << 32));
        st(h, A);
        a.mov_imm64(A, imm[2] | (std::uint64_t { imm[3] } << 32));
        st(h + 1, A);
        h += 2;
        next = pc + 5;
        return true;
    case Op::F32X4Add: return binary(0x4E20D400u);
    case Op::F32X4Sub: return binary(0x4EA0D400u);
    case Op::F32X4Mul: return binary(0x6E20DC00u);
    case Op::F32X4Div: return binary(0x6E20FC00u);
    case Op::F64X2Add: return binary(0x4E60D400u);
    case Op::F64X2Sub: return binary(0x4EE0D400u);
    case Op::F64X2Mul: return binary(0x6E60DC00u);
    case Op::F64X2Div: return binary(0x6E60FC00u);
    case Op::I8X16Add: return binary(0x4E208400u);
    case Op::I16X8Add: return binary(0x4E208400u | 1u << 22);
    case Op::I32X4Add: return binary(0x4E208400u | 2u << 22);
    case Op::I64X2Add: return binary(0x4E208400u | 3u << 22);
    case Op::I8X16Sub: return binary(0x6E208400u);
    case Op::I16X8Sub: return binary(0x6E208400u | 1u << 22);
    case Op::I32X4Sub: return binary(0x6E208400u | 2u << 22);
    case Op::I64X2Sub: return binary(0x6E208400u | 3u << 22);
    case Op::I16X8Mul: return binary(0x4E209C00u | 1u << 22);
    case Op::I32X4Mul: return binary(0x4E209C00u | 2u << 22);
    case Op::V128And: return binary(0x4E201C00u);
    case Op::V128Or: return binary(0x4EA01C00u);
    case Op::V128Xor: return binary(0x6E201C00u);
    case Op::V128Andnot: return binary(0x4E601C00u); // BIC: n & ~m
    case Op::I32X4ExtractLane:
    case Op::F32X4ExtractLane:
        if (imm[0] > 3)
            return false;
        ld(A, h - 2 + imm[0] / 2);
        if (imm[0] % 2 != 0)
            emit(0xD360FC00u | r(A) << 5 | r(A)); // lsr x, x, #32
        else
            emit(0x2A0003E0u | r(A) << 16 | r(A)); // mov w, w: the upper half zero
        st(h - 2, A);
        h -= 1;
        next = pc + 2;
        return true;
    case Op::I64X2ExtractLane:
    case Op::F64X2ExtractLane:
        if (imm[0] > 1)
            return false;
        ld(A, h - 2 + imm[0]);
        st(h - 2, A);
        h -= 1;
        next = pc + 2;
        return true;
    case Op::I32X4Splat:
    case Op::F32X4Splat:
        ld(A, h - 1);
        emit(0x2A0003E0u | r(A) << 16 | r(A));                 // mov w, w
        emit(0xAA008000u | r(A) << 16 | r(A) << 5 | r(B));     // orr b, a, a, lsl #32
        st(h - 1, B);
        st(h, B);
        h += 1;
        next = pc + 1;
        return true;
    case Op::I64X2Splat:
    case Op::F64X2Splat:
        ld(A, h - 1);
        st(h, A);
        h += 1;
        next = pc + 1;
        return true;
    default:
        return false;
    }
}

// An instruction on values in their slots.
bool Compiler::generic(std::uint32_t pc, std::uint32_t& h, std::uint32_t& next, bool& ends)
{
    Op const op = static_cast<Op>(w(pc));
    std::uint32_t const* imm = m_code.words.data() + pc + 1;
    ends = false;
    next = pc + 1;
    // The vector instructions loops spend their time in, in NEON on the
    // slots; the rest through the interpreter's own steps (vector_step).
    if (is_vector(op) && vector_inline(op, imm, pc, h, next))
        return true;
    // A struct or array instruction: the interpreter's own steps on the
    // slots (aggregate_step), which tell the frame record where it stands.
    if (is_aggregate(op)) {
        std::uint32_t after = 0;
        std::uint32_t out = 0;
        if (!instruction_after(m_code, pc, after, out))
            return false;
        a.mov_imm32(X::x0, static_cast<std::uint32_t>(op));
        a.mov_imm64(X::x1, reinterpret_cast<std::uint64_t>(imm));
        a.mov_imm64(X::x2, static_cast<std::uint64_t>(h) * 8);
        add_lsl(X::x2, FP, X::x2, 0);
        a.mov(X::x3, EXIT);
        a.mov_imm32(X::x4, pc);
        a.str_pre(X::x30, X::sp, -16);
        a.mov_imm64(A, reinterpret_cast<std::uint64_t>(&aggregate_step));
        a.blr(A);
        a.ldr_post(X::x30, X::sp, 16);
        a.cbz(X::x0, slow_label(pc, h));
        h = out;
        next = after;
        return true;
    }
    if (is_vector(op)) {
        std::uint32_t after = 0;
        std::uint32_t out = 0;
        if (!instruction_after(m_code, pc, after, out))
            return false;
        a.mov_imm32(X::x0, static_cast<std::uint32_t>(op));
        a.mov_imm64(X::x1, reinterpret_cast<std::uint64_t>(imm));
        a.mov_imm64(X::x2, static_cast<std::uint64_t>(h) * 8);
        add_lsl(X::x2, FP, X::x2, 0);
        a.ldr(X::x3, EXIT, 72);
        a.str_pre(X::x30, X::sp, -16);
        a.mov_imm64(A, reinterpret_cast<std::uint64_t>(&vector_step));
        a.blr(A);
        a.ldr_post(X::x30, X::sp, 16);
        a.cbz(X::x0, slow_label(pc, h));
        h = out;
        next = after;
        return true;
    }
    auto bin = [&](std::uint32_t base, bool wide) {
        ld(A, h - 2);
        ld(B, h - 1);
        alu(base, wide, A, A, B);
        st(h - 2, A);
        h -= 1;
    };
    auto shift = [&](std::uint32_t base, bool wide, bool left_rotate) {
        ld(A, h - 2);
        ld(B, h - 1);
        if (left_rotate)
            alu(0x4B000000u, wide, B, X::zr, B); // neg: rotl n = rotr -n
        alu(base, wide, A, A, B);
        st(h - 2, A);
        h -= 1;
    };
    auto compare = [&](bool wide, ACond c) {
        ld(A, h - 2);
        ld(B, h - 1);
        cmp(wide, A, B);
        cset(A, c);
        st(h - 2, A);
        h -= 1;
    };
    auto load_float = [&](std::uint32_t v, std::uint32_t s) { ldd(v, s); }; // an f32 is the low half
    auto store_float = [&](bool dbl, std::uint32_t s, std::uint32_t v) {
        if (dbl)
            std_slot(s, v);
        else
            st_single(s, v);
    };
    auto fbin = [&](std::uint32_t base, bool dbl) {
        load_float(0, h - 2);
        load_float(1, h - 1);
        fop2(base, dbl, 0, 0, 1);
        store_float(dbl, h - 2, 0);
        h -= 1;
    };
    auto fun = [&](std::uint32_t base, bool dbl) {
        load_float(0, h - 1);
        fop1(base, dbl, 0, 0);
        store_float(dbl, h - 1, 0);
    };
    // wasm's float compares on FCMP's flags (unordered sets C and V):
    // eq EQ, ne NE, lt MI, gt GT, le LS, ge GE — false on NaN but for ne.
    auto fcompare = [&](bool dbl, ACond c) {
        load_float(0, h - 2);
        load_float(1, h - 1);
        fcmp(dbl, 0, 1);
        cset(A, c);
        st(h - 2, A);
        h -= 1;
    };
    // The operand as a double in d0.
    auto as_double = [&](bool dbl) {
        load_float(0, h - 1);
        if (!dbl)
            emit(0x1E22C000u); // fcvt d0, s0
    };
    // lo < d0 < hi, or the interpreter traps (NaN fails both).
    auto in_range = [&](double lo, double hi) {
        a.mov_imm64(T0, std::bit_cast<std::uint64_t>(hi));
        fmov_to_d(1, T0);
        fcmp(true, 0, 1);
        slow(ACond::pl, pc, h);
        a.mov_imm64(T0, std::bit_cast<std::uint64_t>(lo));
        fmov_to_d(1, T0);
        fcmp(true, 0, 1);
        slow(ACond::le, pc, h);
    };
    // fcvtzs / fcvtzu from d0 (or s0) into w9 / x9: saturating, NaN to 0.
    auto convert_to_int = [&](bool is_signed, bool from_double, bool to_wide) {
        emit((is_signed ? 0x1E380000u : 0x1E390000u) | double_bit(from_double) | wide_bit(to_wide) | r(A));
        st(h - 1, A);
    };
    auto divide = [&](bool wide, bool is_signed, bool rem) {
        ld(A, h - 2);
        ld(B, h - 1);
        a.cbz(B, slow_label(pc, h)); // a zero divisor: the interpreter traps
        if (is_signed && !rem) {
            // The one quotient that overflows: MIN / -1.
            ALabel const fine = a.label();
            a.mov_imm64(C, wide ? ~std::uint64_t { 0 } : 0xFFFFFFFFu);
            cmp(wide, B, C);
            a.b(ACond::ne, fine);
            a.mov_imm64(C, wide ? 0x8000000000000000u : 0x80000000u);
            cmp(wide, A, C);
            slow(ACond::eq, pc, h);
            a.bind(fine);
        }
        std::uint32_t const div = is_signed ? 0x1AC00C00u : 0x1AC00800u;
        if (rem) {
            alu(div, wide, C, A, B);
            msub(wide, A, C, B, A); // a - (a / b) * b; MIN % -1 is 0
        } else {
            alu(div, wide, A, A, B);
        }
        if (!wide)
            mov32(A, A);
        st(h - 2, A);
        h -= 1;
    };
    bool const memory0 = !m_module.memories.empty() && !m_module.memories[0].limits.is64;
    // x16 = address + offset, checked: past the length is the interpreter's trap.
    auto address = [&](std::uint32_t at, std::uint32_t size) {
        std::uint64_t const offset = imm[1] | (std::uint64_t { imm[2] } << 32);
        ld(A, at);
        if (offset == 0) {
            a.mov(T0, A);
        } else {
            a.mov_imm64(T0, offset);
            a.add(T0, A, T0);
        }
        a.add(T1, T0, size);
        a.cmp(T1, LEN);
        slow(ACond::hi, pc, h);
    };

    switch (op) {
    case Op::Nop:
        return true;
    case Op::Unreachable:
        return false;
    case Op::LocalGet1:
        ld(A, imm[0]);
        st(h, A);
        h += 1;
        next = pc + 2;
        return true;
    case Op::LocalSet1:
        ld(A, h - 1);
        st(imm[0], A);
        h -= 1;
        next = pc + 2;
        return true;
    case Op::LocalTee1:
        ld(A, h - 1);
        st(imm[0], A);
        next = pc + 2;
        return true;
    case Op::LocalGet2:
        ld(A, imm[0]);
        ld(B, imm[0] + 1);
        st(h, A);
        st(h + 1, B);
        h += 2;
        next = pc + 2;
        return true;
    case Op::LocalSet2:
    case Op::LocalTee2:
        ld(A, h - 2);
        ld(B, h - 1);
        st(imm[0], A);
        st(imm[0] + 1, B);
        if (op == Op::LocalSet2)
            h -= 2;
        next = pc + 2;
        return true;
    case Op::Drop1:
        h -= 1;
        return true;
    case Op::Drop2:
        h -= 2;
        return true;
    case Op::Select1:
        ld(C, h - 1);
        ld(A, h - 3);
        ld(B, h - 2);
        cmp_zero(false, C);
        csel(true, A, A, B, ACond::ne);
        st(h - 3, A);
        h -= 2;
        return true;
    case Op::Select2:
        // Two v128s and a condition: the second where it is zero.
        ld(C, h - 1);
        cmp_zero(false, C);
        for (std::uint32_t half = 0; half < 2; ++half) {
            ld(A, h - 5 + half);
            ld(B, h - 3 + half);
            csel(true, A, A, B, ACond::ne);
            st(h - 5 + half, A);
        }
        h -= 3;
        return true;
    case Op::GlobalGet1:
    case Op::GlobalGet2:
    case Op::GlobalSet1:
    case Op::GlobalSet2: {
        if (imm[0] >= 4096)
            return false;
        a.ldr(D, GLOBALS, static_cast<std::int32_t>(imm[0] * 8));
        bool const two = op == Op::GlobalGet2 || op == Op::GlobalSet2;
        if (op == Op::GlobalGet1 || op == Op::GlobalGet2) {
            a.ldr(A, D, 0);
            st(h, A);
            if (two) {
                a.ldr(B, D, 8);
                st(h + 1, B);
            }
            h += two ? 2 : 1;
        } else {
            h -= two ? 2 : 1;
            ld(A, h);
            a.str(A, D, 0);
            if (two) {
                ld(B, h + 1);
                a.str(B, D, 8);
            }
        }
        next = pc + 2;
        return true;
    }
    case Op::I32Const:
    case Op::F32Const:
        a.mov_imm64(A, imm[0]);
        st(h, A);
        h += 1;
        next = pc + 2;
        return true;
    case Op::I64Const:
    case Op::F64Const:
        a.mov_imm64(A, imm[0] | (std::uint64_t { imm[1] } << 32));
        st(h, A);
        h += 1;
        next = pc + 3;
        return true;

    // --- Control ---
    case Op::Jump:
        poll_interrupt(imm[0], pc, h);
        branch_to(imm[0], h);
        ends = true;
        next = pc + 2;
        return true;
    case Op::BrIfJump:
    case Op::BrUnlessJump:
        poll_interrupt(imm[0], pc, h);
        ld(A, h - 1);
        h -= 1;
        m_height_at.emplace(imm[0], h);
        if (op == Op::BrIfJump)
            a.cbnz32(A, label_at(imm[0]));
        else
            a.cbz32(A, label_at(imm[0]));
        next = pc + 2;
        return true;
    case Op::BrMove:
        poll_interrupt(imm[0], pc, h);
        move_down(imm[1], h - imm[2], imm[2]);
        branch_to(imm[0], imm[1] + imm[2]);
        ends = true;
        next = pc + 4;
        return true;
    case Op::BrIfMove: {
        poll_interrupt(imm[0], pc, h);
        ld(A, h - 1);
        h -= 1;
        ALabel const skip = a.label();
        a.cbz32(A, skip);
        move_down(imm[1], h - imm[2], imm[2]);
        branch_to(imm[0], imm[1] + imm[2]);
        a.bind(skip);
        next = pc + 4;
        return true;
    }
    case Op::BrTableOp: {
        std::uint32_t const count = imm[0];
        std::uint32_t const* entry = imm + 1;
        bool back = false;
        for (std::uint32_t i = 0; i <= count; ++i)
            back = back || entry[i * 3] <= pc;
        if (back)
            poll_interrupt(0, pc, h);
        ld(A, h - 1);
        h -= 1;
        a.mov_imm32(C, count);
        a.cmp32(A, C);
        csel(false, A, A, C, ACond::lo); // past the end: the default
        ALabel const table = a.label();
        a.adr(B, table);
        emit(0xB8A07800u | r(A) << 16 | r(B) << 5 | r(C)); // ldrsw x11, [x10, x9, lsl #2]
        a.add(B, B, C);
        a.br(B);
        // One way out per distinct (target, dst, keep), then the table of their distances.
        std::vector<std::uint32_t> offsets(count + 1);
        std::vector<std::pair<std::array<std::uint32_t, 3>, std::uint32_t>> stubs;
        for (std::uint32_t i = 0; i <= count; ++i) {
            std::array<std::uint32_t, 3> const key { entry[i * 3], entry[i * 3 + 1], entry[i * 3 + 2] };
            std::optional<std::uint32_t> found;
            for (auto const& [k, at] : stubs) {
                if (k == key)
                    found = at;
            }
            if (!found) {
                found = static_cast<std::uint32_t>(a.size());
                stubs.push_back({ key, *found });
                if (key[1] != h - key[2])
                    move_down(key[1], h - key[2], key[2]);
                branch_to(key[0], key[1] + key[2]);
            }
            offsets[i] = *found;
        }
        a.bind(table);
        std::uint32_t const table_at = a.offset_of(table);
        for (std::uint32_t offset : offsets)
            emit(offset - table_at);
        ends = true;
        next = pc + 2 + (count + 1) * 3;
        return true;
    }
    case Op::ReturnOp: {
        std::uint32_t const n = imm[0];
        move_down(0, h - n, n);
        a.ldr(A, EXIT, 48);
        a.ldr(B, A, 8);
        a.sub(B, B, 1);
        a.str(B, A, 8); // --frames.count: this frame is done
        a.mov_imm32(X::x0, 0);
        a.ret(); // to the caller, or the trampoline
        ends = true;
        next = pc + 2;
        return true;
    }
    case Op::CallOp: {
        std::uint32_t const index = imm[0];
        if (index < m_module.imported_functions || index >= m_module.functions.size() || !m_module.functions[index].code)
            return false;
        Code const& callee = *m_module.functions[index].code;
        if (callee.param_slots > h)
            return false;
        a.mov_imm64(A, reinterpret_cast<std::uint64_t>(&callee.native_call));
        a.ldr(A, A, 0);
        a.cbz(A, slow_label(pc, h));
        call_compiled(pc, h, h - callee.param_slots);
        h = h - callee.param_slots + callee.result_slots;
        next = pc + 2;
        return true;
    }
    case Op::CallIndirectOp: {
        TypeDef const& type = TypeRegistry::the().get(imm[1]);
        if (type.param_slots + 1 > h)
            return false;
        a.ldr(X::x0, EXIT, 72);
        a.mov_imm32(X::x1, imm[0]);
        a.mov_imm32(X::x2, imm[1]);
        ld(X::x3, h - 1);
        a.str_pre(X::x30, X::sp, -16);
        a.mov_imm64(A, reinterpret_cast<std::uint64_t>(&indirect_target));
        a.blr(A);
        a.ldr_post(X::x30, X::sp, 16);
        a.mov(A, X::x0);
        a.cbz(A, slow_label(pc, h));
        call_compiled(pc, h, h - 1 - type.param_slots);
        h = h - 1 - type.param_slots + type.result_slots;
        next = pc + 3;
        return true;
    }
    case Op::MemorySize: {
        if (imm[0] != 0 || m_module.memories.empty() || m_module.memories[0].limits.is64 || m_module.memories[0].limits.shared)
            return false;
        lsr_imm(A, LEN, m_module.memories[0].limits.page_size_log2);
        st(h, A);
        h += 1;
        next = pc + 2;
        return true;
    }

    // --- integer ---
    case Op::I32Add:
        bin(0x0B000000u, false);
        return true;
    case Op::I32Sub:
        bin(0x4B000000u, false);
        return true;
    case Op::I32And:
        bin(0x0A000000u, false);
        return true;
    case Op::I32Or:
        bin(0x2A000000u, false);
        return true;
    case Op::I32Xor:
        bin(0x4A000000u, false);
        return true;
    case Op::I64Add:
        bin(0x0B000000u, true);
        return true;
    case Op::I64Sub:
        bin(0x4B000000u, true);
        return true;
    case Op::I64And:
        bin(0x0A000000u, true);
        return true;
    case Op::I64Or:
        bin(0x2A000000u, true);
        return true;
    case Op::I64Xor:
        bin(0x4A000000u, true);
        return true;
    case Op::I32Mul:
    case Op::I64Mul:
        ld(A, h - 2);
        ld(B, h - 1);
        mul(op == Op::I64Mul, A, A, B);
        st(h - 2, A);
        h -= 1;
        return true;
    case Op::I32Shl:
        shift(0x1AC02000u, false, false);
        return true;
    case Op::I32ShrU:
        shift(0x1AC02400u, false, false);
        return true;
    case Op::I32ShrS:
        shift(0x1AC02800u, false, false);
        return true;
    case Op::I32Rotr:
        shift(0x1AC02C00u, false, false);
        return true;
    case Op::I32Rotl:
        shift(0x1AC02C00u, false, true);
        return true;
    case Op::I64Shl:
        shift(0x1AC02000u, true, false);
        return true;
    case Op::I64ShrU:
        shift(0x1AC02400u, true, false);
        return true;
    case Op::I64ShrS:
        shift(0x1AC02800u, true, false);
        return true;
    case Op::I64Rotr:
        shift(0x1AC02C00u, true, false);
        return true;
    case Op::I64Rotl:
        shift(0x1AC02C00u, true, true);
        return true;
    case Op::I32DivS:
        divide(false, true, false);
        return true;
    case Op::I32DivU:
        divide(false, false, false);
        return true;
    case Op::I32RemS:
        divide(false, true, true);
        return true;
    case Op::I32RemU:
        divide(false, false, true);
        return true;
    case Op::I64DivS:
        divide(true, true, false);
        return true;
    case Op::I64DivU:
        divide(true, false, false);
        return true;
    case Op::I64RemS:
        divide(true, true, true);
        return true;
    case Op::I64RemU:
        divide(true, false, true);
        return true;
    case Op::I32Eqz:
    case Op::I64Eqz:
        ld(A, h - 1);
        cmp_zero(op == Op::I64Eqz, A);
        cset(A, ACond::eq);
        st(h - 1, A);
        return true;
    case Op::I32Eq:
        compare(false, ACond::eq);
        return true;
    case Op::I32Ne:
        compare(false, ACond::ne);
        return true;
    case Op::I32LtS:
        compare(false, ACond::lt);
        return true;
    case Op::I32LtU:
        compare(false, ACond::lo);
        return true;
    case Op::I32GtS:
        compare(false, ACond::gt);
        return true;
    case Op::I32GtU:
        compare(false, ACond::hi);
        return true;
    case Op::I32LeS:
        compare(false, ACond::le);
        return true;
    case Op::I32LeU:
        compare(false, ACond::ls);
        return true;
    case Op::I32GeS:
        compare(false, ACond::ge);
        return true;
    case Op::I32GeU:
        compare(false, ACond::hs);
        return true;
    case Op::I64Eq:
        compare(true, ACond::eq);
        return true;
    case Op::I64Ne:
        compare(true, ACond::ne);
        return true;
    case Op::I64LtS:
        compare(true, ACond::lt);
        return true;
    case Op::I64LtU:
        compare(true, ACond::lo);
        return true;
    case Op::I64GtS:
        compare(true, ACond::gt);
        return true;
    case Op::I64GtU:
        compare(true, ACond::hi);
        return true;
    case Op::I64LeS:
        compare(true, ACond::le);
        return true;
    case Op::I64LeU:
        compare(true, ACond::ls);
        return true;
    case Op::I64GeS:
        compare(true, ACond::ge);
        return true;
    case Op::I64GeU:
        compare(true, ACond::hs);
        return true;
    case Op::I32Clz:
    case Op::I64Clz:
        ld(A, h - 1);
        unary(0x5AC01000u, op == Op::I64Clz, A, A);
        st(h - 1, A);
        return true;
    case Op::I32Ctz:
    case Op::I64Ctz:
        ld(A, h - 1);
        unary(0x5AC00000u, op == Op::I64Ctz, A, A); // rbit
        unary(0x5AC01000u, op == Op::I64Ctz, A, A); // clz
        st(h - 1, A);
        return true;
    case Op::I32Popcnt:
    case Op::I64Popcnt:
        ld(A, h - 1);
        fmov_to_d(0, A);
        emit(0x0E205800u); // cnt v0.8b, v0.8b
        emit(0x0E31B800u); // addv b0, v0.8b
        emit(0x1E260000u | r(A)); // fmov w9, s0
        st(h - 1, A);
        return true;
    case Op::I32Extend8S:
        ld(A, h - 1);
        unary(0x13001C00u, false, A, A);
        st(h - 1, A);
        return true;
    case Op::I32Extend16S:
        ld(A, h - 1);
        unary(0x13003C00u, false, A, A);
        st(h - 1, A);
        return true;
    case Op::I64Extend8S:
        ld(A, h - 1);
        emit(0x93401C00u | r(A) << 5 | r(A));
        st(h - 1, A);
        return true;
    case Op::I64Extend16S:
        ld(A, h - 1);
        emit(0x93403C00u | r(A) << 5 | r(A));
        st(h - 1, A);
        return true;
    case Op::I64Extend32S:
    case Op::I64ExtendI32S:
        ld(A, h - 1);
        emit(0x93407C00u | r(A) << 5 | r(A)); // sxtw
        st(h - 1, A);
        return true;
    case Op::I32WrapI64:
        ld(A, h - 1);
        mov32(A, A);
        st(h - 1, A);
        return true;
    case Op::I64ExtendI32U:
    case Op::I32ReinterpretF32:
    case Op::F32ReinterpretI32:
    case Op::I64ReinterpretF64:
    case Op::F64ReinterpretI64:
        return true; // the same bits, already zero-extended in the slot

    // --- floats ---
    case Op::F32Add:
    case Op::F64Add:
        fbin(0x1E202800u, op == Op::F64Add);
        return true;
    case Op::F32Sub:
    case Op::F64Sub:
        fbin(0x1E203800u, op == Op::F64Sub);
        return true;
    case Op::F32Mul:
    case Op::F64Mul:
        fbin(0x1E200800u, op == Op::F64Mul);
        return true;
    case Op::F32Div:
    case Op::F64Div:
        fbin(0x1E201800u, op == Op::F64Div);
        return true;
    case Op::F32Min:
    case Op::F64Min:
        fbin(0x1E205800u, op == Op::F64Min); // NaN in, NaN out; -0 below +0: wasm's min
        return true;
    case Op::F32Max:
    case Op::F64Max:
        fbin(0x1E204800u, op == Op::F64Max);
        return true;
    case Op::F32Sqrt:
    case Op::F64Sqrt:
        fun(0x1E21C000u, op == Op::F64Sqrt);
        return true;
    case Op::F32Abs:
    case Op::F64Abs:
        fun(0x1E20C000u, op == Op::F64Abs);
        return true;
    case Op::F32Neg:
    case Op::F64Neg:
        fun(0x1E214000u, op == Op::F64Neg);
        return true;
    case Op::F32Nearest:
    case Op::F64Nearest:
        fun(0x1E244000u, op == Op::F64Nearest);
        return true;
    case Op::F32Floor:
    case Op::F64Floor:
        fun(0x1E254000u, op == Op::F64Floor);
        return true;
    case Op::F32Ceil:
    case Op::F64Ceil:
        fun(0x1E24C000u, op == Op::F64Ceil);
        return true;
    case Op::F32Trunc:
    case Op::F64Trunc:
        fun(0x1E25C000u, op == Op::F64Trunc);
        return true;
    case Op::F32Copysign:
    case Op::F64Copysign: {
        bool const wide = op == Op::F64Copysign;
        ld(A, h - 2);
        ld(B, h - 1);
        bool ok = a.and_(A, A, wide ? 0x7FFFFFFFFFFFFFFFull : 0x7FFFFFFFull);
        ok = ok && a.and_(B, B, wide ? 0x8000000000000000ull : 0x80000000ull);
        if (!ok)
            return false; // never: both are bitmask immediates
        a.orr(A, A, B);
        st(h - 2, A);
        h -= 1;
        return true;
    }
    case Op::F32Eq:
    case Op::F64Eq:
        fcompare(op == Op::F64Eq, ACond::eq);
        return true;
    case Op::F32Ne:
    case Op::F64Ne:
        fcompare(op == Op::F64Ne, ACond::ne);
        return true;
    case Op::F32Lt:
    case Op::F64Lt:
        fcompare(op == Op::F64Lt, ACond::mi);
        return true;
    case Op::F32Gt:
    case Op::F64Gt:
        fcompare(op == Op::F64Gt, ACond::gt);
        return true;
    case Op::F32Le:
    case Op::F64Le:
        fcompare(op == Op::F64Le, ACond::ls);
        return true;
    case Op::F32Ge:
    case Op::F64Ge:
        fcompare(op == Op::F64Ge, ACond::ge);
        return true;

    // --- conversions ---
    case Op::F32ConvertI32S:
    case Op::F32ConvertI32U:
    case Op::F32ConvertI64S:
    case Op::F32ConvertI64U:
    case Op::F64ConvertI32S:
    case Op::F64ConvertI32U:
    case Op::F64ConvertI64S:
    case Op::F64ConvertI64U: {
        bool const dbl = op == Op::F64ConvertI32S || op == Op::F64ConvertI32U || op == Op::F64ConvertI64S || op == Op::F64ConvertI64U;
        bool const from_wide = op == Op::F32ConvertI64S || op == Op::F32ConvertI64U || op == Op::F64ConvertI64S || op == Op::F64ConvertI64U;
        bool const is_signed = op == Op::F32ConvertI32S || op == Op::F32ConvertI64S || op == Op::F64ConvertI32S || op == Op::F64ConvertI64S;
        ld(A, h - 1);
        emit((is_signed ? 0x1E220000u : 0x1E230000u) | double_bit(dbl) | wide_bit(from_wide) | r(A) << 5); // scvtf / ucvtf to v0
        store_float(dbl, h - 1, 0);
        return true;
    }
    case Op::F64PromoteF32:
        load_float(0, h - 1);
        emit(0x1E22C000u); // fcvt d0, s0
        std_slot(h - 1, 0);
        return true;
    case Op::F32DemoteF64:
        load_float(0, h - 1);
        emit(0x1E624000u); // fcvt s0, d0
        st_single(h - 1, 0);
        return true;
    case Op::I32TruncF32S:
    case Op::I32TruncF64S:
        as_double(op == Op::I32TruncF64S);
        in_range(-2147483649.0, 2147483648.0);
        convert_to_int(true, true, false);
        return true;
    case Op::I32TruncF32U:
    case Op::I32TruncF64U:
        as_double(op == Op::I32TruncF64U);
        in_range(-1.0, 4294967296.0);
        convert_to_int(false, true, false);
        return true;
    case Op::I64TruncF32S:
    case Op::I64TruncF64S:
        as_double(op == Op::I64TruncF64S);
        in_range(-9223372036854777856.0, 9223372036854775808.0);
        convert_to_int(true, true, true);
        return true;
    case Op::I64TruncF32U:
    case Op::I64TruncF64U:
        as_double(op == Op::I64TruncF64U);
        in_range(-1.0, 18446744073709551616.0);
        convert_to_int(false, true, true);
        return true;
    case Op::I32TruncSatF32S:
    case Op::I32TruncSatF64S:
    case Op::I32TruncSatF32U:
    case Op::I32TruncSatF64U:
    case Op::I64TruncSatF32S:
    case Op::I64TruncSatF64S:
    case Op::I64TruncSatF32U:
    case Op::I64TruncSatF64U: {
        // fcvtz* saturate, and take NaN to 0: trunc_sat exactly.
        bool const from_double = op == Op::I32TruncSatF64S || op == Op::I32TruncSatF64U || op == Op::I64TruncSatF64S || op == Op::I64TruncSatF64U;
        bool const is_signed = op == Op::I32TruncSatF32S || op == Op::I32TruncSatF64S || op == Op::I64TruncSatF32S || op == Op::I64TruncSatF64S;
        bool const to_wide = op == Op::I64TruncSatF32S || op == Op::I64TruncSatF64S || op == Op::I64TruncSatF32U || op == Op::I64TruncSatF64U;
        load_float(0, h - 1);
        convert_to_int(is_signed, from_double, to_wide);
        if (!to_wide) {
            ld(A, h - 1);
            mov32(A, A);
            st(h - 1, A);
        }
        return true;
    }

    // --- memory 0 ---
    case Op::I32Load:
    case Op::F32Load:
    case Op::I64Load:
    case Op::F64Load:
    case Op::I32Load8U:
    case Op::I32Load8S:
    case Op::I32Load16U:
    case Op::I32Load16S:
    case Op::I64Load8U:
    case Op::I64Load8S:
    case Op::I64Load16U:
    case Op::I64Load16S:
    case Op::I64Load32U:
    case Op::I64Load32S: {
        if (imm[0] != 0 || !memory0)
            return false;
        std::uint32_t load = 0;
        std::uint32_t size = 0;
        switch (op) {
        case Op::I32Load:
        case Op::F32Load:
        case Op::I64Load32U:
            load = 0xB8606800u; // ldr w
            size = 4;
            break;
        case Op::I64Load:
        case Op::F64Load:
            load = 0xF8606800u; // ldr x
            size = 8;
            break;
        case Op::I32Load8U:
        case Op::I64Load8U:
            load = 0x38606800u; // ldrb
            size = 1;
            break;
        case Op::I32Load8S:
            load = 0x38E06800u; // ldrsb w
            size = 1;
            break;
        case Op::I64Load8S:
            load = 0x38A06800u; // ldrsb x
            size = 1;
            break;
        case Op::I32Load16U:
        case Op::I64Load16U:
            load = 0x78606800u; // ldrh
            size = 2;
            break;
        case Op::I32Load16S:
            load = 0x78E06800u; // ldrsh w
            size = 2;
            break;
        case Op::I64Load16S:
            load = 0x78A06800u; // ldrsh x
            size = 2;
            break;
        default: // I64Load32S
            load = 0xB8A06800u; // ldrsw
            size = 4;
            break;
        }
        address(h - 1, size);
        mem(load, A);
        st(h - 1, A);
        next = pc + 4;
        return true;
    }
    case Op::I32Store:
    case Op::F32Store:
    case Op::I64Store:
    case Op::F64Store:
    case Op::I32Store8:
    case Op::I64Store8:
    case Op::I32Store16:
    case Op::I64Store16:
    case Op::I64Store32: {
        if (imm[0] != 0 || !memory0)
            return false;
        std::uint32_t const size = (op == Op::I32Store || op == Op::F32Store || op == Op::I64Store32) ? 4
            : (op == Op::I64Store || op == Op::F64Store)                                            ? 8
            : (op == Op::I32Store16 || op == Op::I64Store16)                                        ? 2
                                                                                                    : 1;
        address(h - 2, size);
        ld(B, h - 1);
        mem(size == 1 ? 0x38206800u : size == 2 ? 0x78206800u : size == 4 ? 0xB8206800u : 0xF8206800u, B);
        h -= 2;
        next = pc + 4;
        return true;
    }
    default:
        return false;
    }
}

std::shared_ptr<Native> Compiler::run()
{
    std::uint32_t const length = static_cast<std::uint32_t>(m_code.words.size());
    if (length == 0 || m_code.starts.size() != length || m_code.max_slots >= max_slots)
        return nullptr;
    m_epilogue = a.label();
    // The trampoline: keep x19–x24 and the frame record, take the
    // arguments (frame, memory, length, exit), keep sp, enter at exit->enter_at.
    a.stp_pre(X::x29, X::x30, X::sp, -64);
    a.mov(X::x29, X::sp);
    emit(0xA9010000u | r(X::x20) << 10 | r(X::sp) << 5 | r(X::x19)); // stp x19, x20, [sp, #16]
    emit(0xA9020000u | r(X::x22) << 10 | r(X::sp) << 5 | r(X::x21)); // stp x21, x22, [sp, #32]
    emit(0xA9030000u | r(X::x24) << 10 | r(X::sp) << 5 | r(X::x23)); // stp x23, x24, [sp, #48]
    a.mov(FP, X::x0);
    a.mov(MEM, X::x1);
    a.mov(LEN, X::x2);
    a.mov(EXIT, X::x3);
    a.ldr(IRQ, EXIT, 16);
    a.ldr(GLOBALS, EXIT, 32);
    a.mov(A, X::sp);
    a.str(A, EXIT, 40);
    a.ldr(A, EXIT, 24);
    a.blr(A);
    // Returned: the function's ReturnOp popped its frame.
    a.mov_imm32(A, exit_return);
    a.str32(A, EXIT, 0);
    // Every way out, from however deep in compiled calls.
    a.bind(m_epilogue);
    a.ldr(A, EXIT, 40);
    a.mov(X::sp, A);
    emit(0xA9410000u | r(X::x20) << 10 | r(X::sp) << 5 | r(X::x19)); // ldp x19, x20, [sp, #16]
    emit(0xA9420000u | r(X::x22) << 10 | r(X::sp) << 5 | r(X::x21));
    emit(0xA9430000u | r(X::x24) << 10 | r(X::sp) << 5 | r(X::x23));
    a.ldp_post(X::x29, X::x30, X::sp, 64);
    a.ret();

    std::vector<EntryPoint> entries(length);
    m_loc.assign(m_code.max_slots + 8, Loc {});
    reset_cache();
    find_targets();
    std::uint32_t pc = 0;
    std::uint32_t h = m_code.local_slots;
    bool reachable = true;
    std::uint32_t compiled = 0;
    while (pc < length) {
        if (!m_code.starts[pc]) {
            ++pc;
            continue;
        }
        std::uint32_t const given = pc < m_code.heights.size() ? m_code.heights[pc] : Code::unknown_height;
        if (!reachable) {
            if (given != Code::unknown_height) {
                h = given;
            } else if (auto const known = m_height_at.find(pc); known != m_height_at.end()) {
                h = known->second;
            } else {
                ++pc;
                continue;
            }
            reachable = true;
            reset_cache();
        } else if (m_target[pc]) {
            flush(h); // a branch lands here with every value in its slot
        }
        if (given != Code::unknown_height && given != h)
            return disagree(pc, given, h);
        if (auto const known = m_height_at.find(pc); known != m_height_at.end() && known->second != h)
            return disagree(pc, known->second, h);
        a.bind(label_at(pc));
        m_bound[pc] = true;
        std::uint32_t const at = static_cast<std::uint32_t>(a.size());
        std::uint32_t next = pc + 1;
        bool ends = false;
        std::uint32_t const before = h;
        bool const clean = cache_empty(h);
        if (instruction(pc, h, next, ends)) {
            if (clean) // the interpreter comes in only where every value is in its slot
                entries[pc] = { at, before };
            ++compiled;
            if (ends)
                reachable = false;
        } else {
            h = before;
            leave(pc, h);
            reachable = false;
            next = pc + 1;
            if (m_report)
                ++m_left[w(pc)];
        }
        pc = next;
    }
    if (m_report) {
        std::string line;
        for (auto const& [o, n] : m_left)
            line += std::string(" ") + op_name(static_cast<Op>(o)) + (n > 1 ? "x" + std::to_string(n) : "");
        std::fprintf(stderr, "wasm jit (a64): function %u: %u compiled;%s%s\n", m_code.function_index, compiled, m_left.empty() ? "" : " left:", line.c_str());
    }
    if (compiled == 0)
        return nullptr;
    // Targets never compiled: exits there.
    for (auto const& [target, label] : m_labels) {
        if (m_bound.contains(target))
            continue;
        a.bind(label);
        auto const height = m_height_at.find(target);
        leave(target, height == m_height_at.end() ? 0 : height->second);
    }
    for (SlowExit const& s : m_slow) {
        a.bind(s.label);
        for (auto const& [slot, loc] : s.cached)
            write_back(slot, loc);
        leave(s.pc, s.height);
    }
    // The entry for a call from compiled code (Jit.cpp's, in A64): push
    // this frame's record, clear the locals, run; w0 = 1 back, nothing
    // done, when the frames, the operand stack or the machine stack would
    // run out.
    std::optional<std::uint32_t> call_entry;
    if (entries[0].offset != EntryPoint::none) {
        call_entry = static_cast<std::uint32_t>(a.size());
        ALabel const refuse = a.label();
        a.ldr(A, EXIT, 48);
        a.ldr(B, A, 8);
        a.mov_imm64(C, Machine::max_frames);
        a.cmp(B, C);
        a.b(ACond::hs, refuse);
        a.mov_imm64(C, std::uint64_t { m_code.max_slots } * 8);
        a.add(C, FP, C);
        a.ldr(D, EXIT, 56);
        a.cmp(C, D);
        a.b(ACond::hi, refuse);
        a.mov(C, X::sp);
        a.ldr(D, EXIT, 64);
        a.cmp(C, D);
        a.b(ACond::lo, refuse);
        a.ldr(C, A, 0);
        add_lsl(C, C, B, 5); // &frames[count]
        a.ldr(D, C, frame_instance - frame_bytes);
        a.str(D, C, frame_instance);
        a.mov_imm64(D, reinterpret_cast<std::uint64_t>(&m_code));
        a.str(D, C, frame_code);
        a.str(FP, C, frame_fp);
        a.str32(X::zr, C, frame_pc);
        a.add(B, B, 1);
        a.str(B, A, 8);
        for (std::uint32_t s = m_code.param_slots; s < m_code.local_slots; ++s)
            a.str(X::zr, FP, static_cast<std::int32_t>(s * 8));
        a.b(label_at(0));
        a.bind(refuse);
        a.mov_imm32(X::x0, 1);
        a.ret();
    }
    if (!a.finish())
        return nullptr; // a branch past its field's reach: stay interpreted
    std::vector<std::uint32_t> const& words = a.words();
    std::size_t const bytes = words.size() * 4;
    if (char const* dump = std::getenv("SASHFOLD_WASM_JIT_DUMP")) {
        std::string const path = std::string(dump) + "/f" + std::to_string(m_code.function_index) + ".bin";
        if (std::FILE* f = std::fopen(path.c_str(), "wb")) {
            std::fwrite(words.data(), 1, bytes, f);
            std::fclose(f);
        }
    }
    std::optional<platform::ExecutableMemory> memory = platform::ExecutableMemory::allocate(bytes);
    if (!memory)
        return nullptr;
    // Fresh code memory is not writable everywhere: on Apple silicon a
    // thread sees the region executable until it unseals it.
    if (!memory->unseal(0, bytes))
        return nullptr;
    std::memcpy(memory->base(), words.data(), bytes);
    if (!memory->seal(0, bytes))
        return nullptr;
    if (call_entry)
        m_native_call = memory->base() + *call_entry;
    return std::make_shared<NativeCode>(std::move(*memory), std::move(entries));
}

} // namespace

std::shared_ptr<Native> compile_a64(Code& code, Module const& module)
{
    Compiler compiler(code, module);
    std::shared_ptr<Native> native = compiler.run();
    if (native)
        code.native_call = compiler.native_call();
    return native;
}

} // namespace sashfold::wasm::jit

#endif
