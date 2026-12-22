// The compiled tier, x86-64 (Jit.h). One pass over Code's words: each
// instruction it covers becomes machine code that reads its operands from
// their frame slots and writes its result to its slot; each it does not,
// and each slow path, becomes an exit that hands the frame back to the
// interpreter at that instruction. Branch targets keep the slot heights the
// validator gave them, so code after an exit is compiled only where a
// branch reaches it.
//
// Registers: rbx the frame, r12 memory 0's bytes, r13 their length, r14
// the Exit record, r15 the interrupt flag, rbp the instance's global values
// (all callee-saved on both ABIs); rax, rcx, rdx and xmm0/xmm1 scratch.

#include "wasm/Jit.h"
#include "wasm/JitShared.h"

#include "platform/ExecutableMemory.h"
#include "wasm/Code.h"
#include "wasm/Machine.h"
#include "wasm/Module.h"
#include "wasm/Opcodes.h"
#include "wasm/Runtime.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <optional>
#include <cstring>
#include <unordered_map>
#include <vector>

#if defined(__x86_64__) || defined(_M_X64)
#    define SASHFOLD_WASM_JIT_X64 1
#    if defined(__GNUC__)
#        include <cpuid.h>
#    endif
#endif

namespace sashfold::wasm::jit {

namespace {

#if SASHFOLD_WASM_JIT_X64

using detail::EntryPoint;
using detail::NativeCode;
using detail::indirect_target;
using detail::instruction_after;
using detail::aggregate_step;
using detail::is_aggregate;
using detail::is_vector;
using detail::vector_step;

struct CpuFeatures {
    bool lzcnt = false;
    bool tzcnt = false;
    bool popcnt = false;
    bool sse41 = false;
};

CpuFeatures const& cpu()
{
    static CpuFeatures const features = [] {
        CpuFeatures f;
#    if defined(__GNUC__)
        unsigned a = 0, b = 0, c = 0, d = 0;
        if (__get_cpuid(1, &a, &b, &c, &d)) {
            f.popcnt = (c & bit_POPCNT) != 0;
            f.sse41 = (c & bit_SSE4_1) != 0;
        }
        if (__get_cpuid(0x80000001, &a, &b, &c, &d))
            f.lzcnt = (c & bit_LZCNT) != 0;
        if (__get_cpuid_count(7, 0, &a, &b, &c, &d))
            f.tzcnt = (b & bit_BMI) != 0;
#    endif
        return f;
    }();
    return features;
}

enum Reg : std::uint8_t { RAX = 0, RCX = 1, RDX = 2, RBX = 3, RSP = 4, RBP = 5, RSI = 6, RDI = 7, R8 = 8, R9 = 9, R10 = 10, R11 = 11, R12 = 12, R13 = 13, R14 = 14, R15 = 15 };
enum Cond : std::uint8_t { O = 0, B = 2, AE = 3, E = 4, NE = 5, BE = 6, A = 7, P = 0xA, NP = 0xB, L = 0xC, GE = 0xD, LE = 0xE, G = 0xF };

class Emitter {
public:
    std::vector<std::uint8_t> bytes;

    void b(std::uint8_t v) { bytes.push_back(v); }
    void d32(std::uint32_t v)
    {
        for (int i = 0; i < 4; ++i)
            b(static_cast<std::uint8_t>(v >> (8 * i)));
    }
    void d64(std::uint64_t v)
    {
        for (int i = 0; i < 8; ++i)
            b(static_cast<std::uint8_t>(v >> (8 * i)));
    }
    std::size_t here() const { return bytes.size(); }
    void patch32(std::size_t at, std::uint32_t v) { std::memcpy(bytes.data() + at, &v, 4); }

    // REX then the opcode bytes then ModRM for `reg` and a memory operand
    // [base + index + disp32] (index -1: none).
    void op_mem(bool w, std::initializer_list<std::uint8_t> prefix, std::initializer_list<std::uint8_t> opcode, int reg, int base, int index, std::int32_t disp,
        bool force_rex = false)
    {
        for (std::uint8_t p : prefix)
            b(p);
        std::uint8_t const rex = static_cast<std::uint8_t>(0x40 | (w ? 8 : 0) | ((reg & 8) ? 4 : 0) | ((index >= 0 && (index & 8)) ? 2 : 0) | ((base & 8) ? 1 : 0));
        if (rex != 0x40 || force_rex)
            b(rex);
        for (std::uint8_t o : opcode)
            b(o);
        if (index < 0 && (base & 7) != 4) {
            b(static_cast<std::uint8_t>(0x80 | ((reg & 7) << 3) | (base & 7)));
        } else {
            b(static_cast<std::uint8_t>(0x80 | ((reg & 7) << 3) | 4));
            int const ix = index < 0 ? 4 : index;
            b(static_cast<std::uint8_t>(((ix & 7) << 3) | (base & 7)));
        }
        d32(static_cast<std::uint32_t>(disp));
    }
    void op_reg(bool w, std::initializer_list<std::uint8_t> prefix, std::initializer_list<std::uint8_t> opcode, int reg, int rm, bool force_rex = false)
    {
        for (std::uint8_t p : prefix)
            b(p);
        std::uint8_t const rex = static_cast<std::uint8_t>(0x40 | (w ? 8 : 0) | ((reg & 8) ? 4 : 0) | ((rm & 8) ? 1 : 0));
        if (rex != 0x40 || force_rex)
            b(rex);
        for (std::uint8_t o : opcode)
            b(o);
        b(static_cast<std::uint8_t>(0xC0 | ((reg & 7) << 3) | (rm & 7)));
    }

    // Frame slots.
    static std::int32_t slot(std::uint32_t s) { return static_cast<std::int32_t>(s * 8); }
    void load(Reg r, std::uint32_t s) { op_mem(true, {}, { 0x8B }, r, RBX, -1, slot(s)); }
    void store(std::uint32_t s, Reg r) { op_mem(true, {}, { 0x89 }, r, RBX, -1, slot(s)); }
    void load_sd(int x, std::uint32_t s) { op_mem(false, { 0xF2 }, { 0x0F, 0x10 }, x, RBX, -1, slot(s)); }
    void store_sd(std::uint32_t s, int x) { op_mem(false, { 0xF2 }, { 0x0F, 0x11 }, x, RBX, -1, slot(s)); }
    void load_ss(int x, std::uint32_t s) { op_mem(false, { 0xF3 }, { 0x0F, 0x10 }, x, RBX, -1, slot(s)); }
    // A float's bits stored zero-extended (the slot convention).
    void store_ss(std::uint32_t s, int x)
    {
        op_reg(false, { 0x66 }, { 0x0F, 0x7E }, x, RAX); // movd eax, xmm
        store(s, RAX);
    }
    void mov_imm(Reg r, std::uint64_t v)
    {
        if (v <= 0xFFFFFFFFu) {
            if (r & 8)
                b(0x41);
            b(static_cast<std::uint8_t>(0xB8 + (r & 7)));
            d32(static_cast<std::uint32_t>(v));
        } else {
            b(static_cast<std::uint8_t>(0x48 | ((r & 8) ? 1 : 0)));
            b(static_cast<std::uint8_t>(0xB8 + (r & 7)));
            d64(v);
        }
    }
    void alu(bool w, std::uint8_t opcode, Reg dst, Reg src) { op_reg(w, {}, { opcode }, src, dst); } // add 01, or 09, and 21, sub 29, xor 31, cmp 39
    void shift_cl(bool w, int ext, Reg r) { op_reg(w, {}, { 0xD3 }, ext, r); } // rol 0, ror 1, shl 4, shr 5, sar 7
    void shift_imm(bool w, int ext, Reg r, std::uint8_t count) // shl 4, shr 5, sar 7
    {
        op_reg(w, {}, { 0xC1 }, ext, r);
        b(count);
    }
    void bit_imm(bool w, int ext, Reg r, std::uint8_t bit) // bt 4, bts 5, btr 6, btc 7
    {
        op_reg(w, {}, { 0x0F, 0xBA }, ext, r);
        b(bit);
    }
    void movq_to_xmm(int x, Reg r) { op_reg(true, { 0x66 }, { 0x0F, 0x6E }, x, r); }
    void movq_from_xmm(Reg r, int x) { op_reg(true, { 0x66 }, { 0x0F, 0x7E }, x, r); }
    void setcc(Cond c, Reg r)
    {
        op_reg(false, {}, { 0x0F, static_cast<std::uint8_t>(0x90 | c) }, 0, r, r >= 4);
        op_reg(false, {}, { 0x0F, 0xB6 }, r, r, r >= 4); // movzx r32, r8
    }
    std::size_t jcc(Cond c)
    {
        b(0x0F);
        b(static_cast<std::uint8_t>(0x80 | c));
        std::size_t const at = here();
        d32(0);
        return at;
    }
    std::size_t jmp()
    {
        b(0xE9);
        std::size_t const at = here();
        d32(0);
        return at;
    }
    void link(std::size_t at, std::size_t target) { patch32(at, static_cast<std::uint32_t>(static_cast<std::int64_t>(target) - static_cast<std::int64_t>(at + 4))); }
};

struct Pending {
    std::size_t at;  // the rel32 to patch
    std::uint32_t pc;     // the wasm target
    std::uint32_t height; // its slot height (for an exit if never compiled)
};

class Compiler {
public:
    Compiler(Code const& code, Module const& module)
        : m_code(code)
        , m_module(module)
    {
    }
    std::shared_ptr<Native> run();
    // Where compiled callers call it (run() done), or null.
    void const* native_call() const { return m_native_call; }

private:
    Code const& m_code;
    Module const& m_module;
    void const* m_native_call = nullptr;
    // SASHFOLD_WASM_JIT_REPORT: each function's ops left to the interpreter, on stderr.
    bool const m_report = std::getenv("SASHFOLD_WASM_JIT_REPORT") != nullptr;
    std::map<std::uint32_t, std::uint32_t> m_left;
    Emitter e;
    std::unordered_map<std::uint32_t, std::size_t> m_native_at; // wasm pc -> machine offset
    std::unordered_map<std::uint32_t, std::uint32_t> m_height_at; // wasm pc -> slot height there
    std::vector<Pending> m_pending;
    std::vector<std::size_t> m_to_epilogue;
    // --- The register cache ---
    // Where each slot's value is: in the slot (Mem), a constant not yet
    // written (Const), a copy of a local not yet made (Local, operands
    // only), or a register. A local's register or constant is its current
    // value (the slot is stale). Every value is in its slot at a branch
    // target, around a call, at an exit, before an op the cache does not
    // know, and wherever the interpreter may come in (entry_at).
    struct Loc {
        // Copy: a slow path's record of a pending copy of a local then in
        // its slot (`value`), whatever the cache holds by the time the
        // path's code is written.
        enum Kind : std::uint8_t { Mem, Const, Local, Gpr, Xmm, Copy };
        Kind kind = Mem;
        std::uint8_t reg = 0;
        bool single = false;     // an Xmm holding an f32
        std::uint64_t value = 0; // Const: the slot's bits; Local: the local's slot
    };
    std::vector<Loc> m_loc; // by slot
    static constexpr std::uint32_t no_owner = 0xFFFFFFFFu;
    std::array<std::uint32_t, 16> m_gpr_owner {};
    std::array<std::uint32_t, 16> m_xmm_owner {};
    std::vector<bool> m_target; // pcs a branch or a handler lands on

    struct SlowExit {
        std::size_t at;
        std::uint32_t pc;
        std::uint32_t height;
        std::vector<std::pair<std::uint32_t, Loc>> cached; // written back before leaving
    };
    std::vector<SlowExit> m_slow;

    // Writes a value to slot `s` (no change to the cache).
    void write_back(std::uint32_t s, Loc const& l)
    {
        switch (l.kind) {
        case Loc::Mem:
            break;
        case Loc::Const:
            if (static_cast<std::int64_t>(l.value) == static_cast<std::int32_t>(l.value)) {
                e.op_mem(true, {}, { 0xC7 }, 0, RBX, -1, Emitter::slot(s));
                e.d32(static_cast<std::uint32_t>(l.value));
            } else {
                e.mov_imm(RAX, l.value);
                e.store(s, RAX);
            }
            break;
        case Loc::Local: {
            Loc const& source = m_loc[l.value];
            if (source.kind == Loc::Mem) {
                e.load(RAX, static_cast<std::uint32_t>(l.value));
                e.store(s, RAX);
            } else {
                write_back(s, source);
            }
            break;
        }
        case Loc::Copy:
            e.load(RAX, static_cast<std::uint32_t>(l.value));
            e.store(s, RAX);
            break;
        case Loc::Gpr:
            e.store(s, static_cast<Reg>(l.reg));
            break;
        case Loc::Xmm:
            if (l.single)
                e.store_ss(s, l.reg);
            else
                e.store_sd(s, l.reg);
            break;
        }
    }
    void release(Loc const& l)
    {
        if (l.kind == Loc::Gpr)
            m_gpr_owner[l.reg] = no_owner;
        else if (l.kind == Loc::Xmm)
            m_xmm_owner[l.reg] = no_owner;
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
    // Operands first: a pending copy of a local reads the local's register.
    void flush(std::uint32_t h, std::uint32_t from = 0)
    {
        for (std::uint32_t s = std::max(from, m_code.local_slots); s < h; ++s)
            spill(s);
        for (std::uint32_t s = from; s < m_code.local_slots && s < h; ++s)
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
        m_xmm_owner.fill(no_owner);
    }
    // A register for slot `owner`, writing back the lowest slot below
    // `keep` (the current op's operands) when none is free.
    Reg take_gpr(std::uint32_t owner, std::uint32_t keep)
    {
        static constexpr Reg pool[] = { RSI, RDI, R8, R9, R10, R11 };
        for (int pass = 0; pass < 2; ++pass) {
            for (Reg r : pool) {
                if (m_gpr_owner[r] == no_owner) {
                    m_gpr_owner[r] = owner;
                    return r;
                }
            }
            std::uint32_t victim = no_owner;
            for (Reg r : pool) {
                if (m_gpr_owner[r] < keep && (victim == no_owner || m_gpr_owner[r] < victim))
                    victim = m_gpr_owner[r];
            }
            spill(victim);
        }
        std::abort(); // never: an op keeps at most three operands
    }
    int take_xmm(std::uint32_t owner, std::uint32_t keep)
    {
        static constexpr int pool[] = { 2, 3, 4, 5 };
        for (int pass = 0; pass < 2; ++pass) {
            for (int x : pool) {
                if (m_xmm_owner[x] == no_owner) {
                    m_xmm_owner[x] = owner;
                    return x;
                }
            }
            std::uint32_t victim = no_owner;
            for (int x : pool) {
                if (m_xmm_owner[x] < keep && (victim == no_owner || m_xmm_owner[x] < victim))
                    victim = m_xmm_owner[x];
            }
            spill(victim);
        }
        std::abort();
    }
    // Slot `s`'s value in a general register it owns.
    Reg in_gpr(std::uint32_t s, std::uint32_t keep)
    {
        Loc const l = m_loc[s];
        if (l.kind == Loc::Gpr)
            return static_cast<Reg>(l.reg);
        Reg const r = take_gpr(s, keep);
        switch (l.kind) {
        case Loc::Mem:
            e.load(r, s);
            break;
        case Loc::Const:
            e.mov_imm(r, l.value);
            break;
        case Loc::Local: {
            // Where the local is now (taking r may have written it back).
            Loc const source = m_loc[l.value];
            if (source.kind == Loc::Gpr)
                e.op_reg(true, {}, { 0x8B }, r, source.reg);
            else if (source.kind == Loc::Xmm)
                e.op_reg(!source.single, { 0x66 }, { 0x0F, 0x7E }, source.reg, r);
            else if (source.kind == Loc::Const)
                e.mov_imm(r, source.value);
            else
                e.load(r, static_cast<std::uint32_t>(l.value));
            break;
        }
        case Loc::Xmm:
            e.op_reg(!l.single, { 0x66 }, { 0x0F, 0x7E }, l.reg, r); // movd / movq r, xmm
            m_xmm_owner[l.reg] = no_owner;
            break;
        case Loc::Gpr:
        case Loc::Copy: // only in a slow path's record
            break;
        }
        m_loc[s] = { Loc::Gpr, static_cast<std::uint8_t>(r), false, 0 };
        return r;
    }
    // Slot `s`'s value in an xmm register it owns.
    int in_xmm(std::uint32_t s, bool single, std::uint32_t keep)
    {
        Loc const l = m_loc[s];
        if (l.kind == Loc::Xmm)
            return l.reg;
        int const x = take_xmm(s, keep);
        Loc const source = l.kind == Loc::Local ? m_loc[l.value] : Loc {};
        switch (l.kind) {
        case Loc::Local:
            if (source.kind == Loc::Xmm) {
                e.op_reg(false, {}, { 0x0F, 0x28 }, x, source.reg); // movaps
                break;
            }
            if (source.kind == Loc::Gpr) {
                e.op_reg(!single, { 0x66 }, { 0x0F, 0x6E }, x, source.reg);
                break;
            }
            if (source.kind == Loc::Const) {
                e.mov_imm(RAX, source.value);
                e.movq_to_xmm(x, RAX);
                break;
            }
            [[fallthrough]];
        case Loc::Mem: {
            std::uint32_t const from = l.kind == Loc::Mem ? s : static_cast<std::uint32_t>(l.value);
            if (single)
                e.load_ss(x, from);
            else
                e.load_sd(x, from);
            break;
        }
        case Loc::Const:
            e.mov_imm(RAX, l.value);
            e.movq_to_xmm(x, RAX);
            break;
        case Loc::Gpr:
            e.op_reg(!single, { 0x66 }, { 0x0F, 0x6E }, x, l.reg); // movd / movq xmm, r
            m_gpr_owner[l.reg] = no_owner;
            break;
        case Loc::Xmm:
        case Loc::Copy: // only in a slow path's record
            break;
        }
        m_loc[s] = { Loc::Xmm, static_cast<std::uint8_t>(x), single, 0 };
        return x;
    }
    void set_gpr(std::uint32_t s, Reg r)
    {
        m_gpr_owner[r] = s;
        m_loc[s] = { Loc::Gpr, static_cast<std::uint8_t>(r), false, 0 };
    }
    void set_xmm(std::uint32_t s, int x, bool single)
    {
        m_xmm_owner[x] = s;
        m_loc[s] = { Loc::Xmm, static_cast<std::uint8_t>(x), single, 0 };
    }
    // Every pc a branch or an exception handler lands on (m_target).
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
                if (c.kind != Handler::Catch::Kind::Delegate) // a delegate's target is a depth
                    mark(c.target);
            }
        }
    }
    bool cached(std::uint32_t pc, std::uint32_t& h, std::uint32_t& next, bool& ends);
    bool generic(std::uint32_t pc, std::uint32_t& h, std::uint32_t& next, bool& ends);

    std::uint32_t w(std::uint32_t pc) const { return m_code.words[pc]; }
    void note_target(std::uint32_t pc, std::uint32_t height) { m_height_at.emplace(pc, height); }
    void branch(std::size_t at, std::uint32_t pc, std::uint32_t height)
    {
        note_target(pc, height);
        m_pending.push_back({ at, pc, height });
    }
    // Leave for the interpreter, now.
    void leave(std::uint32_t pc, std::uint32_t height)
    {
        e.op_mem(false, {}, { 0xC7 }, 0, R14, -1, 0);
        e.d32(exit_resume);
        e.op_mem(false, {}, { 0xC7 }, 0, R14, -1, 4);
        e.d32(pc);
        e.op_mem(false, {}, { 0xC7 }, 0, R14, -1, 8);
        e.d32(height);
        m_to_epilogue.push_back(e.jmp());
    }
    // A conditional exit at `pc`, `height` slots in use: what the cache
    // holds then is written back in the exit's own code.
    void slow(Cond c, std::uint32_t pc, std::uint32_t height)
    {
        SlowExit exit { e.jcc(c), pc, height, {} };
        for (std::uint32_t s = m_code.local_slots; s < height; ++s) {
            Loc const& l = m_loc[s];
            if (l.kind == Loc::Local) {
                Loc const& source = m_loc[l.value]; // the local's value as it is now
                exit.cached.push_back({ s, source.kind == Loc::Mem ? Loc { Loc::Copy, 0, false, l.value } : source });
            } else if (l.kind != Loc::Mem) {
                exit.cached.push_back({ s, l });
            }
        }
        for (std::uint32_t s = 0; s < m_code.local_slots && s < height; ++s) {
            if (m_loc[s].kind != Loc::Mem)
                exit.cached.push_back({ s, m_loc[s] });
        }
        m_slow.push_back(std::move(exit));
    }
    // Before a branch back: the interrupt flag set, leave at the branch
    // (with its operands still in their slots) for the interpreter to trap.
    void poll_interrupt(std::uint32_t target, std::uint32_t pc, std::uint32_t height)
    {
        if (target > pc)
            return;
        e.op_mem(false, {}, { 0x80 }, 7, R15, -1, 0); // cmp byte [r15], 0
        e.b(0);
        slow(NE, pc, height);
    }
    // Calls compiled code at rax (a callee's Code::native_call) for a
    // call at `pc` whose arguments begin at slot `args`: this frame's record
    // first says where it stands (stack maps, the interpreter's return). A
    // refusal leaves the call to the interpreter, at `height`.
    void call_compiled(std::uint32_t pc, std::uint32_t height, std::uint32_t args)
    {
        e.op_mem(true, {}, { 0x8B }, RCX, R14, -1, 48);
        e.op_mem(true, {}, { 0x8B }, RDX, RCX, -1, 8);
        e.shift_imm(true, 4, RDX, 5);
        e.op_mem(true, {}, { 0x03 }, RDX, RCX, -1, 0);
        e.op_mem(false, {}, { 0xC7 }, 0, RDX, -1, frame_pc - frame_bytes);
        e.d32(pc);
        e.b(0x53);                                                   // push rbx
        e.op_mem(true, {}, { 0x8D }, RBX, RBX, -1, Emitter::slot(args)); // the callee's frame
        e.b(0xFF);
        e.b(0xD0);                                                   // call rax
        e.b(0x5B);                                                   // pop rbx
        e.op_reg(false, {}, { 0x85 }, RAX, RAX);
        slow(NE, pc, height);
    }
    // Calls the C++ function at rax, its arguments in place. In compiled
    // code rsp is 16-byte aligned and nothing lives in a register the call
    // may change; Windows wants 32 bytes of shadow space.
    void call_c()
    {
        e.op_reg(true, {}, { 0x83 }, 5, RSP);
        e.b(32); // sub rsp, 32
        e.b(0xFF);
        e.b(0xD0); // call rax
        e.op_reg(true, {}, { 0x83 }, 0, RSP);
        e.b(32); // add rsp, 32
    }
    // Move the top `keep` slots from `from` to `to` (to < from).
    void move_down(std::uint32_t to, std::uint32_t from, std::uint32_t keep)
    {
        for (std::uint32_t i = 0; i < keep; ++i) {
            e.load(RAX, from + i);
            e.store(to + i, RAX);
        }
    }
    bool instruction(std::uint32_t pc, std::uint32_t& height, std::uint32_t& next, bool& ends);
    bool vector_inline(Op op, std::uint32_t const* imm, std::uint32_t pc, std::uint32_t& h, std::uint32_t& next);
    // The validator and this pass disagree on a height: decline the
    // function (SASHFOLD_WASM_JIT_STRICT=1, as the tests run: abort).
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
bool Compiler::cached(std::uint32_t pc, std::uint32_t& h, std::uint32_t& next, bool& ends)
{
    ends = false;
    Op const op = static_cast<Op>(w(pc));
    std::uint32_t const* imm = m_code.words.data() + pc + 1;
    auto fits32 = [](std::uint64_t v, bool wide) { return !wide || static_cast<std::int64_t>(v) == static_cast<std::int32_t>(v); };
    // a OP= b: ALU ops (add 0, or 1, and 4, sub 5, xor 6) and imul.
    auto int_binary = [&](bool wide, int ext, bool mul) {
        Reg const a = in_gpr(h - 2, h - 2);
        Loc const b = m_loc[h - 1];
        if (b.kind == Loc::Const && fits32(b.value, wide)) {
            if (mul) {
                e.op_reg(wide, {}, { 0x69 }, a, a); // imul a, a, imm32
            } else {
                e.op_reg(wide, {}, { 0x81 }, ext, a);
            }
            e.d32(static_cast<std::uint32_t>(b.value));
        } else {
            Reg const rb = in_gpr(h - 1, h - 2);
            if (mul)
                e.op_reg(wide, {}, { 0x0F, 0xAF }, a, rb);
            else
                e.op_reg(wide, {}, { static_cast<std::uint8_t>(ext * 8 + 1) }, rb, a);
        }
        forget(h - 1);
        h -= 1;
    };
    auto int_shift = [&](bool wide, int ext) {
        Reg const a = in_gpr(h - 2, h - 2);
        Loc const b = m_loc[h - 1];
        if (b.kind == Loc::Const) {
            e.shift_imm(wide, ext, a, static_cast<std::uint8_t>(b.value & (wide ? 63 : 31)));
        } else {
            Reg const rb = in_gpr(h - 1, h - 2);
            e.op_reg(false, {}, { 0x8B }, RCX, rb); // ecx = count
            e.shift_cl(wide, ext, a);
        }
        forget(h - 1);
        h -= 1;
    };
    auto int_compare = [&](bool wide, Cond c) {
        Reg const a = in_gpr(h - 2, h - 2);
        Loc const b = m_loc[h - 1];
        if (b.kind == Loc::Const && fits32(b.value, wide)) {
            e.op_reg(wide, {}, { 0x81 }, 7, a);
            e.d32(static_cast<std::uint32_t>(b.value));
        } else {
            Reg const rb = in_gpr(h - 1, h - 2);
            e.alu(wide, 0x39, a, rb);
        }
        e.setcc(c, a);
        forget(h - 1);
        h -= 1;
    };
    auto float_binary = [&](bool dbl, std::uint8_t opcode) {
        int const a = in_xmm(h - 2, !dbl, h - 2);
        int const b = in_xmm(h - 1, !dbl, h - 2);
        e.op_reg(false, { static_cast<std::uint8_t>(dbl ? 0xF2 : 0xF3) }, { 0x0F, opcode }, a, b);
        forget(h - 1);
        h -= 1;
    };
    auto float_compare = [&](bool dbl, int kind) { // 0 eq 1 ne 2 lt 3 gt 4 le 5 ge
        int const a = in_xmm(h - 2, !dbl, h - 2);
        int const b = in_xmm(h - 1, !dbl, h - 2);
        bool const swap = kind == 2 || kind == 4;
        if (dbl)
            e.op_reg(false, { 0x66 }, { 0x0F, 0x2E }, swap ? b : a, swap ? a : b);
        else
            e.op_reg(false, {}, { 0x0F, 0x2E }, swap ? b : a, swap ? a : b);
        forget(h - 1);
        forget(h - 2);
        Reg const r = take_gpr(h - 2, h - 2);
        switch (kind) {
        case 0:
            e.setcc(E, r);
            e.setcc(NP, RCX);
            e.alu(false, 0x21, r, RCX);
            break;
        case 1:
            e.setcc(NE, r);
            e.setcc(P, RCX);
            e.alu(false, 0x09, r, RCX);
            break;
        case 2:
        case 3:
            e.setcc(A, r);
            break;
        default:
            e.setcc(AE, r);
            break;
        }
        set_gpr(h - 2, r);
        h -= 1;
    };
    // Memory 0 with 32-bit addresses: rcx = address + offset, checked
    // against r13 (a failed check leaves for the interpreter's trap).
    auto address = [&](std::uint32_t at, std::uint64_t offset, std::uint32_t size) {
        Reg const a = in_gpr(at, at);
        e.op_reg(true, {}, { 0x8B }, RCX, a);
        if (offset != 0) {
            e.mov_imm(RDX, offset);
            e.alu(true, 0x01, RCX, RDX);
        }
        e.op_mem(true, {}, { 0x8D }, RAX, RCX, -1, static_cast<std::int32_t>(size));
        e.alu(true, 0x39, RAX, R13);
        slow(A, pc, h);
    };
    bool const memory0 = !m_module.memories.empty() && !m_module.memories[0].limits.is64;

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
            case Loc::Xmm:
                // The register becomes the local's; a tee leaves a pending copy.
                forget(local);
                m_loc[local] = v;
                if (v.kind == Loc::Gpr)
                    m_gpr_owner[v.reg] = local;
                else
                    m_xmm_owner[v.reg] = local;
                m_loc[h - 1] = tee ? Loc { Loc::Local, 0, false, local } : Loc {};
                break;
            case Loc::Const:
                forget(local);
                m_loc[local] = v;
                break;
            case Loc::Local: {
                // A copy of another local, in a register of its own.
                forget(local);
                Reg const r = in_gpr(h - 1, h - 1);
                m_gpr_owner[r] = local;
                m_loc[local] = { Loc::Gpr, static_cast<std::uint8_t>(r), false, 0 };
                m_loc[h - 1] = tee ? Loc { Loc::Local, 0, false, local } : Loc {};
                break;
            }
            case Loc::Mem:
            case Loc::Copy: // only in a slow path's record
                forget(local);
                e.load(RAX, h - 1);
                e.store(local, RAX);
                break;
            }
        }
        if (!tee) {
            if (m_loc[h - 1].kind != Loc::Mem && !(m_loc[h - 1].kind == Loc::Gpr || m_loc[h - 1].kind == Loc::Xmm))
                m_loc[h - 1] = {};
            else if (m_loc[h - 1].kind == Loc::Gpr || m_loc[h - 1].kind == Loc::Xmm)
                forget(h - 1);
            h -= 1;
        }
        next = pc + 2;
        return true;
    }
    case Op::Drop1:
        forget(h - 1);
        h -= 1;
        next = pc + 1;
        return true;

    case Op::I32Add:
        int_binary(false, 0, false);
        break;
    case Op::I32Sub:
        int_binary(false, 5, false);
        break;
    case Op::I32And:
        int_binary(false, 4, false);
        break;
    case Op::I32Or:
        int_binary(false, 1, false);
        break;
    case Op::I32Xor:
        int_binary(false, 6, false);
        break;
    case Op::I32Mul:
        int_binary(false, 0, true);
        break;
    case Op::I64Add:
        int_binary(true, 0, false);
        break;
    case Op::I64Sub:
        int_binary(true, 5, false);
        break;
    case Op::I64And:
        int_binary(true, 4, false);
        break;
    case Op::I64Or:
        int_binary(true, 1, false);
        break;
    case Op::I64Xor:
        int_binary(true, 6, false);
        break;
    case Op::I64Mul:
        int_binary(true, 0, true);
        break;
    case Op::I32Shl:
        int_shift(false, 4);
        break;
    case Op::I32ShrS:
        int_shift(false, 7);
        break;
    case Op::I32ShrU:
        int_shift(false, 5);
        break;
    case Op::I32Rotl:
        int_shift(false, 0);
        break;
    case Op::I32Rotr:
        int_shift(false, 1);
        break;
    case Op::I64Shl:
        int_shift(true, 4);
        break;
    case Op::I64ShrS:
        int_shift(true, 7);
        break;
    case Op::I64ShrU:
        int_shift(true, 5);
        break;
    case Op::I64Rotl:
        int_shift(true, 0);
        break;
    case Op::I64Rotr:
        int_shift(true, 1);
        break;
    case Op::I32Eq:
        int_compare(false, E);
        break;
    case Op::I32Ne:
        int_compare(false, NE);
        break;
    case Op::I32LtS:
        int_compare(false, L);
        break;
    case Op::I32LtU:
        int_compare(false, B);
        break;
    case Op::I32GtS:
        int_compare(false, G);
        break;
    case Op::I32GtU:
        int_compare(false, A);
        break;
    case Op::I32LeS:
        int_compare(false, LE);
        break;
    case Op::I32LeU:
        int_compare(false, BE);
        break;
    case Op::I32GeS:
        int_compare(false, GE);
        break;
    case Op::I32GeU:
        int_compare(false, AE);
        break;
    case Op::I64Eq:
        int_compare(true, E);
        break;
    case Op::I64Ne:
        int_compare(true, NE);
        break;
    case Op::I64LtS:
        int_compare(true, L);
        break;
    case Op::I64LtU:
        int_compare(true, B);
        break;
    case Op::I64GtS:
        int_compare(true, G);
        break;
    case Op::I64GtU:
        int_compare(true, A);
        break;
    case Op::I64LeS:
        int_compare(true, LE);
        break;
    case Op::I64LeU:
        int_compare(true, BE);
        break;
    case Op::I64GeS:
        int_compare(true, GE);
        break;
    case Op::I64GeU:
        int_compare(true, AE);
        break;
    case Op::I32Eqz:
    case Op::I64Eqz: {
        Reg const a = in_gpr(h - 1, h - 1);
        e.op_reg(op == Op::I64Eqz, {}, { 0x85 }, a, a);
        e.setcc(E, a);
        break;
    }
    case Op::I32WrapI64: {
        Reg const a = in_gpr(h - 1, h - 1);
        e.op_reg(false, {}, { 0x8B }, a, a);
        break;
    }
    case Op::I64ExtendI32S: {
        Reg const a = in_gpr(h - 1, h - 1);
        e.op_reg(true, {}, { 0x63 }, a, a);
        break;
    }
    case Op::I64ExtendI32U: // already zero-extended, in a slot or a register
    case Op::I32ReinterpretF32:
    case Op::F32ReinterpretI32:
    case Op::I64ReinterpretF64:
    case Op::F64ReinterpretI64: // the same bits: the cache moves them between register kinds as used
        break;

    case Op::F64Add:
        float_binary(true, 0x58);
        break;
    case Op::F64Sub:
        float_binary(true, 0x5C);
        break;
    case Op::F64Mul:
        float_binary(true, 0x59);
        break;
    case Op::F64Div:
        float_binary(true, 0x5E);
        break;
    case Op::F32Add:
        float_binary(false, 0x58);
        break;
    case Op::F32Sub:
        float_binary(false, 0x5C);
        break;
    case Op::F32Mul:
        float_binary(false, 0x59);
        break;
    case Op::F32Div:
        float_binary(false, 0x5E);
        break;
    case Op::F64Sqrt:
    case Op::F32Sqrt: {
        bool const dbl = op == Op::F64Sqrt;
        int const a = in_xmm(h - 1, !dbl, h - 1);
        e.op_reg(false, { static_cast<std::uint8_t>(dbl ? 0xF2 : 0xF3) }, { 0x0F, 0x51 }, a, a);
        break;
    }
    case Op::F64Eq:
        float_compare(true, 0);
        break;
    case Op::F64Ne:
        float_compare(true, 1);
        break;
    case Op::F64Lt:
        float_compare(true, 2);
        break;
    case Op::F64Gt:
        float_compare(true, 3);
        break;
    case Op::F64Le:
        float_compare(true, 4);
        break;
    case Op::F64Ge:
        float_compare(true, 5);
        break;
    case Op::F32Eq:
        float_compare(false, 0);
        break;
    case Op::F32Ne:
        float_compare(false, 1);
        break;
    case Op::F32Lt:
        float_compare(false, 2);
        break;
    case Op::F32Gt:
        float_compare(false, 3);
        break;
    case Op::F32Le:
        float_compare(false, 4);
        break;
    case Op::F32Ge:
        float_compare(false, 5);
        break;
    case Op::F64ConvertI32S:
    case Op::F64ConvertI32U:
    case Op::F64ConvertI64S:
    case Op::F32ConvertI32S:
    case Op::F32ConvertI32U:
    case Op::F32ConvertI64S: {
        bool const dbl = op == Op::F64ConvertI32S || op == Op::F64ConvertI32U || op == Op::F64ConvertI64S;
        // An unsigned i32 is zero-extended: exact as a signed 64-bit value.
        bool const wide = op != Op::F64ConvertI32S && op != Op::F32ConvertI32S;
        Reg const a = in_gpr(h - 1, h - 1);
        forget(h - 1);
        int const x = take_xmm(h - 1, h - 1);
        e.op_reg(wide, { static_cast<std::uint8_t>(dbl ? 0xF2 : 0xF3) }, { 0x0F, 0x2A }, x, a);
        set_xmm(h - 1, x, !dbl);
        break;
    }
    case Op::F64PromoteF32:
    case Op::F32DemoteF64: {
        bool const promote = op == Op::F64PromoteF32;
        int const x = in_xmm(h - 1, promote, h - 1);
        e.op_reg(false, { static_cast<std::uint8_t>(promote ? 0xF3 : 0xF2) }, { 0x0F, 0x5A }, x, x);
        set_xmm(h - 1, x, !promote);
        break;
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
        std::uint32_t const size = (op == Op::I32Load || op == Op::F32Load || op == Op::I64Load32U || op == Op::I64Load32S) ? 4
            : (op == Op::I64Load || op == Op::F64Load)                                                                       ? 8
            : (op == Op::I32Load16U || op == Op::I32Load16S || op == Op::I64Load16U || op == Op::I64Load16S)                 ? 2
                                                                                                                             : 1;
        address(h - 1, imm[1] | (std::uint64_t { imm[2] } << 32), size);
        forget(h - 1);
        if (op == Op::F32Load || op == Op::F64Load) {
            int const x = take_xmm(h - 1, h - 1);
            e.op_mem(false, { static_cast<std::uint8_t>(op == Op::F64Load ? 0xF2 : 0xF3) }, { 0x0F, 0x10 }, x, R12, RCX, 0);
            set_xmm(h - 1, x, op == Op::F32Load);
        } else {
            Reg const r = take_gpr(h - 1, h - 1);
            switch (op) {
            case Op::I32Load:
            case Op::I64Load32U:
                e.op_mem(false, {}, { 0x8B }, r, R12, RCX, 0);
                break;
            case Op::I64Load:
                e.op_mem(true, {}, { 0x8B }, r, R12, RCX, 0);
                break;
            case Op::I32Load8U:
            case Op::I64Load8U:
                e.op_mem(false, {}, { 0x0F, 0xB6 }, r, R12, RCX, 0);
                break;
            case Op::I32Load8S:
                e.op_mem(false, {}, { 0x0F, 0xBE }, r, R12, RCX, 0);
                break;
            case Op::I64Load8S:
                e.op_mem(true, {}, { 0x0F, 0xBE }, r, R12, RCX, 0);
                break;
            case Op::I32Load16U:
            case Op::I64Load16U:
                e.op_mem(false, {}, { 0x0F, 0xB7 }, r, R12, RCX, 0);
                break;
            case Op::I32Load16S:
                e.op_mem(false, {}, { 0x0F, 0xBF }, r, R12, RCX, 0);
                break;
            case Op::I64Load16S:
                e.op_mem(true, {}, { 0x0F, 0xBF }, r, R12, RCX, 0);
                break;
            default: // I64Load32S
                e.op_mem(true, {}, { 0x63 }, r, R12, RCX, 0);
                break;
            }
            set_gpr(h - 1, r);
        }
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
        // The value in a register first (an xmm one only for a float store).
        bool const in_float = m_loc[h - 1].kind == Loc::Xmm && (op == Op::F32Store || op == Op::F64Store);
        int value = 0;
        if (in_float)
            value = in_xmm(h - 1, op == Op::F32Store, h - 2);
        else
            value = in_gpr(h - 1, h - 2);
        address(h - 2, imm[1] | (std::uint64_t { imm[2] } << 32), size);
        if (in_float) {
            e.op_mem(false, { static_cast<std::uint8_t>(size == 8 ? 0xF2 : 0xF3) }, { 0x0F, 0x11 }, value, R12, RCX, 0);
        } else {
            switch (size) {
            case 1:
                e.op_mem(false, {}, { 0x88 }, value, R12, RCX, 0, value >= 4); // REX for sil/dil
                break;
            case 2:
                e.op_mem(false, { 0x66 }, { 0x89 }, value, R12, RCX, 0);
                break;
            case 4:
                e.op_mem(false, {}, { 0x89 }, value, R12, RCX, 0);
                break;
            default:
                e.op_mem(true, {}, { 0x89 }, value, R12, RCX, 0);
                break;
            }
        }
        forget(h - 1);
        forget(h - 2);
        h -= 2;
        next = pc + 4;
        return true;
    }

    // --- branches on a value: the rest written back, the condition tested ---
    case Op::BrIfJump:
    case Op::BrUnlessJump: {
        Reg const c = in_gpr(h - 1, h - 1);
        flush(h - 1);
        poll_interrupt(imm[0], pc, h);
        e.op_reg(false, {}, { 0x85 }, c, c);
        forget(h - 1);
        h -= 1;
        branch(e.jcc(op == Op::BrIfJump ? NE : E), imm[0], h);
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
    if (cached(pc, h, next, ends))
        return true;
    flush(h);
    return generic(pc, h, next, ends);
}

// A vector instruction in SSE, its operands and result 16 bytes at their
// slots (a v128 takes two); false for one left to vector_step.
bool Compiler::vector_inline(Op op, std::uint32_t const* imm, std::uint32_t pc, std::uint32_t& h, std::uint32_t& next)
{
    auto vload = [&](int x, std::uint32_t s) { e.op_mem(false, { 0xF3 }, { 0x0F, 0x6F }, x, RBX, -1, Emitter::slot(s)); };   // movdqu
    auto vstore = [&](std::uint32_t s, int x) { e.op_mem(false, { 0xF3 }, { 0x0F, 0x7F }, x, RBX, -1, Emitter::slot(s)); }; // movdqu
    auto binary = [&](std::initializer_list<std::uint8_t> prefix, std::initializer_list<std::uint8_t> opcode) {
        vload(0, h - 4);
        vload(1, h - 2);
        e.op_reg(false, prefix, opcode, 0, 1);
        vstore(h - 4, 0);
        h -= 2;
        next = pc + 1;
        return true;
    };
    // Memory 0, 32-bit: rcx = the address at `at` + offset, checked
    // against r13; a failed check leaves for the interpreter's trap.
    auto address = [&](std::uint32_t at, std::uint64_t offset) {
        e.op_mem(false, {}, { 0x8B }, RCX, RBX, -1, Emitter::slot(at)); // mov ecx, the i32
        if (offset != 0) {
            e.mov_imm(RDX, offset);
            e.alu(true, 0x01, RCX, RDX);
        }
        e.op_mem(true, {}, { 0x8D }, RAX, RCX, -1, 16);
        e.alu(true, 0x39, RAX, R13);
        slow(A, pc, h);
    };
    bool const memory0 = !m_module.memories.empty() && !m_module.memories[0].limits.is64;
    switch (op) {
    case Op::V128Load:
        if (imm[0] != 0 || !memory0)
            return false;
        address(h - 1, imm[1] | (std::uint64_t { imm[2] } << 32));
        e.op_mem(false, { 0xF3 }, { 0x0F, 0x6F }, 0, R12, RCX, 0);
        vstore(h - 1, 0);
        h += 1;
        next = pc + 4;
        return true;
    case Op::V128Store:
        if (imm[0] != 0 || !memory0)
            return false;
        address(h - 3, imm[1] | (std::uint64_t { imm[2] } << 32));
        vload(0, h - 2);
        e.op_mem(false, { 0xF3 }, { 0x0F, 0x7F }, 0, R12, RCX, 0);
        h -= 3;
        next = pc + 4;
        return true;
    case Op::V128Const:
        e.mov_imm(RAX, imm[0] | (std::uint64_t { imm[1] } << 32));
        e.store(h, RAX);
        e.mov_imm(RAX, imm[2] | (std::uint64_t { imm[3] } << 32));
        e.store(h + 1, RAX);
        h += 2;
        next = pc + 5;
        return true;
    case Op::F32X4Add: return binary({}, { 0x0F, 0x58 });
    case Op::F32X4Sub: return binary({}, { 0x0F, 0x5C });
    case Op::F32X4Mul: return binary({}, { 0x0F, 0x59 });
    case Op::F32X4Div: return binary({}, { 0x0F, 0x5E });
    case Op::F64X2Add: return binary({ 0x66 }, { 0x0F, 0x58 });
    case Op::F64X2Sub: return binary({ 0x66 }, { 0x0F, 0x5C });
    case Op::F64X2Mul: return binary({ 0x66 }, { 0x0F, 0x59 });
    case Op::F64X2Div: return binary({ 0x66 }, { 0x0F, 0x5E });
    case Op::I8X16Add: return binary({ 0x66 }, { 0x0F, 0xFC });
    case Op::I16X8Add: return binary({ 0x66 }, { 0x0F, 0xFD });
    case Op::I32X4Add: return binary({ 0x66 }, { 0x0F, 0xFE });
    case Op::I64X2Add: return binary({ 0x66 }, { 0x0F, 0xD4 });
    case Op::I8X16Sub: return binary({ 0x66 }, { 0x0F, 0xF8 });
    case Op::I16X8Sub: return binary({ 0x66 }, { 0x0F, 0xF9 });
    case Op::I32X4Sub: return binary({ 0x66 }, { 0x0F, 0xFA });
    case Op::I64X2Sub: return binary({ 0x66 }, { 0x0F, 0xFB });
    case Op::I16X8Mul: return binary({ 0x66 }, { 0x0F, 0xD5 });
    case Op::I32X4Mul:
        if (!cpu().sse41)
            return false;
        return binary({ 0x66 }, { 0x0F, 0x38, 0x40 });
    case Op::V128And: return binary({ 0x66 }, { 0x0F, 0xDB });
    case Op::V128Or: return binary({ 0x66 }, { 0x0F, 0xEB });
    case Op::V128Xor: return binary({ 0x66 }, { 0x0F, 0xEF });
    case Op::V128Andnot:
        // a & ~b: pandn complements its destination, so b goes there.
        vload(0, h - 2);
        vload(1, h - 4);
        e.op_reg(false, { 0x66 }, { 0x0F, 0xDF }, 0, 1);
        vstore(h - 4, 0);
        h -= 2;
        next = pc + 1;
        return true;
    case Op::I32X4ExtractLane:
    case Op::F32X4ExtractLane:
        if (imm[0] > 3)
            return false;
        e.op_mem(false, {}, { 0x8B }, RAX, RBX, -1, Emitter::slot(h - 2) + static_cast<std::int32_t>(imm[0] * 4)); // mov eax: the upper half zero
        e.store(h - 2, RAX);
        h -= 1;
        next = pc + 2;
        return true;
    case Op::I64X2ExtractLane:
    case Op::F64X2ExtractLane:
        if (imm[0] > 1)
            return false;
        e.op_mem(true, {}, { 0x8B }, RAX, RBX, -1, Emitter::slot(h - 2) + static_cast<std::int32_t>(imm[0] * 8));
        e.store(h - 2, RAX);
        h -= 1;
        next = pc + 2;
        return true;
    case Op::I32X4Splat:
    case Op::F32X4Splat:
        e.op_mem(false, {}, { 0x8B }, RAX, RBX, -1, Emitter::slot(h - 1));
        for (std::int32_t at = 0; at < 16; at += 4)
            e.op_mem(false, {}, { 0x89 }, RAX, RBX, -1, Emitter::slot(h - 1) + at); // mov dword
        h += 1;
        next = pc + 1;
        return true;
    case Op::I64X2Splat:
    case Op::F64X2Splat:
        e.load(RAX, h - 1);
        e.store(h, RAX);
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
    // The vector instructions a loop spends its time in, in SSE on the
    // slots: loads and stores of memory 0, constants, lane arithmetic,
    // bitwise operations, lanes read and splatted.
    if (is_vector(op) && vector_inline(op, imm, pc, h, next))
        return true;
    // A struct or array instruction: the interpreter's own steps on the
    // slots (aggregate_step), which may allocate and so collect: every value
    // is in its slot, and the step tells the frame record where it stands.
    if (is_aggregate(op)) {
        std::uint32_t after = 0;
        std::uint32_t out = 0;
        if (!instruction_after(m_code, pc, after, out))
            return false;
#    if defined(_WIN32)
        e.mov_imm(RCX, static_cast<std::uint64_t>(op));
        e.mov_imm(RDX, reinterpret_cast<std::uint64_t>(imm));
        e.op_mem(true, {}, { 0x8D }, R8, RBX, -1, Emitter::slot(h));
        e.op_reg(true, {}, { 0x8B }, R9, R14);
        // The fifth goes on the stack, above the shadow space call_c makes:
        // 16 bytes of its own, so rsp stays aligned.
        e.op_reg(true, {}, { 0x83 }, 5, RSP);
        e.b(16); // sub rsp, 16
        e.mov_imm(RAX, pc);
        e.op_mem(true, {}, { 0x89 }, RAX, RSP, -1, 0);
#    else
        e.mov_imm(RDI, static_cast<std::uint64_t>(op));
        e.mov_imm(RSI, reinterpret_cast<std::uint64_t>(imm));
        e.op_mem(true, {}, { 0x8D }, RDX, RBX, -1, Emitter::slot(h));
        e.op_reg(true, {}, { 0x8B }, RCX, R14);
        e.mov_imm(R8, pc);
#    endif
        e.mov_imm(RAX, reinterpret_cast<std::uint64_t>(&aggregate_step));
        call_c();
#    if defined(_WIN32)
        e.op_reg(true, {}, { 0x83 }, 0, RSP);
        e.b(16); // add rsp, 16
#    endif
        e.op_reg(false, {}, { 0x85 }, RAX, RAX);
        slow(E, pc, h);
        h = out;
        next = after;
        return true;
    }
    // Any other vector instruction: a call to the interpreter's own steps
    // on the slots (vector_step), every value already in its slot; a trap
    // leaves for the interpreter at the instruction.
    if (is_vector(op)) {
        std::uint32_t after = 0;
        std::uint32_t out = 0;
        if (!instruction_after(m_code, pc, after, out))
            return false;
#    if defined(_WIN32)
        e.mov_imm(RCX, static_cast<std::uint64_t>(op));
        e.mov_imm(RDX, reinterpret_cast<std::uint64_t>(imm));
        e.op_mem(true, {}, { 0x8D }, R8, RBX, -1, Emitter::slot(h));
        e.op_mem(true, {}, { 0x8B }, R9, R14, -1, 72);
#    else
        e.mov_imm(RDI, static_cast<std::uint64_t>(op));
        e.mov_imm(RSI, reinterpret_cast<std::uint64_t>(imm));
        e.op_mem(true, {}, { 0x8D }, RDX, RBX, -1, Emitter::slot(h));
        e.op_mem(true, {}, { 0x8B }, RCX, R14, -1, 72);
#    endif
        e.mov_imm(RAX, reinterpret_cast<std::uint64_t>(&vector_step));
        call_c();
        e.op_reg(false, {}, { 0x85 }, RAX, RAX);
        slow(E, pc, h);
        h = out;
        next = after;
        return true;
    }
    auto bin32 = [&](std::uint8_t opcode) {
        e.load(RAX, h - 2);
        e.load(RCX, h - 1);
        e.alu(false, opcode, RAX, RCX);
        e.store(h - 2, RAX);
        h -= 1;
    };
    auto bin64 = [&](std::uint8_t opcode) {
        e.load(RAX, h - 2);
        e.load(RCX, h - 1);
        e.alu(true, opcode, RAX, RCX);
        e.store(h - 2, RAX);
        h -= 1;
    };
    auto shift = [&](bool wide, int ext) {
        e.load(RAX, h - 2);
        e.load(RCX, h - 1);
        e.shift_cl(wide, ext, RAX); // the CPU masks the count as wasm does
        if (!wide)
            e.op_reg(false, {}, { 0x8B }, RAX, RAX); // zero-extend
        e.store(h - 2, RAX);
        h -= 1;
    };
    auto cmp = [&](bool wide, Cond c) {
        e.load(RAX, h - 2);
        e.load(RCX, h - 1);
        e.alu(wide, 0x39, RAX, RCX);
        e.setcc(c, RAX);
        e.store(h - 2, RAX);
        h -= 1;
    };
    auto eqz = [&](bool wide) {
        e.load(RAX, h - 1);
        e.op_reg(wide, {}, { 0x85 }, RAX, RAX);
        e.setcc(E, RAX);
        e.store(h - 1, RAX);
    };
    // Floats: sd (double) or ss (single).
    auto fbin = [&](bool dbl, std::uint8_t opcode) {
        if (dbl) {
            e.load_sd(0, h - 2);
            e.load_sd(1, h - 1);
            e.op_reg(false, { 0xF2 }, { 0x0F, opcode }, 0, 1);
            e.store_sd(h - 2, 0);
        } else {
            e.load_ss(0, h - 2);
            e.load_ss(1, h - 1);
            e.op_reg(false, { 0xF3 }, { 0x0F, opcode }, 0, 1);
            e.store_ss(h - 2, 0);
        }
        h -= 1;
    };
    // a OP b for floats: ucomis then the flags (NaN: unordered sets ZF PF CF).
    auto fcmp = [&](bool dbl, int kind) { // 0 eq 1 ne 2 lt 3 gt 4 le 5 ge
        bool const swap = kind == 2 || kind == 4;
        int const first = swap ? 1 : 0;
        if (dbl) {
            e.load_sd(0, h - 2);
            e.load_sd(1, h - 1);
            e.op_reg(false, { 0x66 }, { 0x0F, 0x2E }, first, first == 0 ? 1 : 0);
        } else {
            e.load_ss(0, h - 2);
            e.load_ss(1, h - 1);
            e.op_reg(false, {}, { 0x0F, 0x2E }, first, first == 0 ? 1 : 0);
        }
        switch (kind) {
        case 0: // equal and ordered
            e.setcc(E, RAX);
            e.setcc(NP, RCX);
            e.alu(false, 0x21, RAX, RCX);
            break;
        case 1:
            e.setcc(NE, RAX);
            e.setcc(P, RCX);
            e.alu(false, 0x09, RAX, RCX);
            break;
        case 2:
        case 3:
            e.setcc(A, RAX);
            break;
        default:
            e.setcc(AE, RAX);
            break;
        }
        e.store(h - 2, RAX);
        h -= 1;
    };
    auto unary = [&](bool wide, std::initializer_list<std::uint8_t> prefix, std::initializer_list<std::uint8_t> opcode) {
        e.load(RAX, h - 1);
        e.op_reg(wide, prefix, opcode, RAX, RAX);
        e.store(h - 1, RAX);
    };
    // A zero divisor, and the one quotient that overflows, are the
    // interpreter's to trap on; x % -1 is 0 (x86 would fault on INT_MIN).
    auto divide = [&](bool wide, bool is_signed, bool rem) {
        e.load(RAX, h - 2);
        e.load(RCX, h - 1);
        e.op_reg(wide, {}, { 0x85 }, RCX, RCX);
        slow(E, pc, h);
        std::size_t minus_one_done = 0;
        if (is_signed) {
            e.op_reg(wide, {}, { 0x83 }, 7, RCX);
            e.b(0xFF); // cmp rcx, -1
            std::size_t const general = e.jcc(NE);
            if (rem) {
                e.alu(false, 0x31, RDX, RDX);
            } else {
                e.op_reg(wide, {}, { 0xF7 }, 3, RAX); // neg: overflows for INT_MIN alone
                slow(O, pc, h);
            }
            minus_one_done = e.jmp();
            e.link(general, e.here());
            if (wide)
                e.b(0x48);
            e.b(0x99);                            // cdq / cqo
            e.op_reg(wide, {}, { 0xF7 }, 7, RCX); // idiv
        } else {
            e.alu(false, 0x31, RDX, RDX);
            e.op_reg(wide, {}, { 0xF7 }, 6, RCX); // div
        }
        if (minus_one_done != 0)
            e.link(minus_one_done, e.here());
        e.store(h - 2, rem ? RDX : RAX);
        h -= 1;
    };
    // min/max (§4.3.3): NaN in, NaN out; -0 below +0.
    auto fminmax = [&](bool dbl, bool is_max) {
        std::uint8_t const p = dbl ? 0xF2 : 0xF3;
        if (dbl) {
            e.load_sd(0, h - 2);
            e.load_sd(1, h - 1);
            e.op_reg(false, { 0x66 }, { 0x0F, 0x2E }, 0, 1);
        } else {
            e.load_ss(0, h - 2);
            e.load_ss(1, h - 1);
            e.op_reg(false, {}, { 0x0F, 0x2E }, 0, 1);
        }
        std::size_t const nan = e.jcc(P);
        std::size_t const differ = e.jcc(NE);
        // Equal: the same value, or zeros of either sign: or (min) / and (max) the bits.
        if (dbl)
            e.op_reg(false, { 0x66 }, { 0x0F, static_cast<std::uint8_t>(is_max ? 0x54 : 0x56) }, 0, 1);
        else
            e.op_reg(false, {}, { 0x0F, static_cast<std::uint8_t>(is_max ? 0x54 : 0x56) }, 0, 1);
        std::size_t const done1 = e.jmp();
        e.link(differ, e.here());
        e.op_reg(false, { p }, { 0x0F, static_cast<std::uint8_t>(is_max ? 0x5F : 0x5D) }, 0, 1);
        std::size_t const done2 = e.jmp();
        e.link(nan, e.here());
        e.op_reg(false, { p }, { 0x0F, 0x58 }, 0, 1); // a + b: a NaN carrying an operand's payload
        e.link(done1, e.here());
        e.link(done2, e.here());
        if (dbl)
            e.store_sd(h - 2, 0);
        else
            e.store_ss(h - 2, 0);
        h -= 1;
    };
    // roundsd / roundss (SSE4.1): 0 nearest-even, 1 floor, 2 ceil, 3 trunc.
    auto fround = [&](bool dbl, std::uint8_t mode) {
        if (dbl)
            e.load_sd(0, h - 1);
        else
            e.load_ss(0, h - 1);
        e.op_reg(false, { 0x66 }, { 0x0F, 0x3A, static_cast<std::uint8_t>(dbl ? 0x0B : 0x0A) }, 0, 0);
        e.b(static_cast<std::uint8_t>(mode | 8)); // 8: no precision exception
        if (dbl)
            e.store_sd(h - 1, 0);
        else
            e.store_ss(h - 1, 0);
    };
    // The operand as a double in xmm0 (a float widens exactly).
    auto as_double = [&](bool dbl) {
        if (dbl) {
            e.load_sd(0, h - 1);
        } else {
            e.load_ss(0, h - 1);
            e.op_reg(false, { 0xF3 }, { 0x0F, 0x5A }, 0, 0); // cvtss2sd
        }
    };
    // trunc_sat: a NaN in xmm0 goes to the result 0 (sat_done stores rax).
    auto nan_check = [&] {
        e.op_reg(false, { 0x66 }, { 0x0F, 0x2E }, 0, 0); // ucomisd xmm0, xmm0
        return e.jcc(P);
    };
    auto sat_done = [&](std::size_t nan) {
        std::size_t const over = e.jmp();
        e.link(nan, e.here());
        e.alu(false, 0x31, RAX, RAX);
        e.link(over, e.here());
        e.store(h - 1, RAX);
    };
    // lo < xmm0 < hi, or the interpreter traps (NaN fails both).
    auto in_range = [&](double lo, double hi) {
        e.mov_imm(RAX, std::bit_cast<std::uint64_t>(hi));
        e.movq_to_xmm(1, RAX);
        e.op_reg(false, { 0x66 }, { 0x0F, 0x2E }, 1, 0); // ucomisd xmm1, xmm0
        slow(BE, pc, h);
        e.mov_imm(RAX, std::bit_cast<std::uint64_t>(lo));
        e.movq_to_xmm(1, RAX);
        e.op_reg(false, { 0x66 }, { 0x0F, 0x2E }, 0, 1); // ucomisd xmm0, xmm1
        slow(BE, pc, h);
    };
    auto memory_access = [&](std::uint32_t size, auto&& access) -> bool {
        // memory 0, 32-bit addresses; others are the interpreter's.
        if (imm[0] != 0 || m_module.memories.empty() || m_module.memories[0].limits.is64)
            return false;
        std::uint64_t const offset = imm[1] | (std::uint64_t { imm[2] } << 32);
        return access(offset, size);
    };

    switch (op) {
    case Op::Nop:
        next = pc + 1;
        return true;
    case Op::LocalGet1:
        e.load(RAX, imm[0]);
        e.store(h, RAX);
        h += 1;
        next = pc + 2;
        return true;
    case Op::LocalSet1:
        e.load(RAX, h - 1);
        e.store(imm[0], RAX);
        h -= 1;
        next = pc + 2;
        return true;
    case Op::LocalTee1:
        e.load(RAX, h - 1);
        e.store(imm[0], RAX);
        next = pc + 2;
        return true;
    case Op::Drop1:
        h -= 1;
        next = pc + 1;
        return true;
    case Op::Select1: {
        e.load(RCX, h - 1);
        e.op_reg(false, {}, { 0x85 }, RCX, RCX);
        e.load(RAX, h - 3);
        e.load(RDX, h - 2);
        e.op_reg(true, {}, { 0x0F, 0x44 }, RAX, RDX); // cmove rax, rdx (c == 0: the second)
        e.store(h - 3, RAX);
        h -= 2;
        next = pc + 1;
        return true;
    }
    case Op::Select2: {
        // Two v128s and a condition: the second where it is zero.
        e.load(RCX, h - 1);
        e.op_reg(false, {}, { 0x85 }, RCX, RCX);
        for (std::uint32_t half = 0; half < 2; ++half) {
            e.load(RAX, h - 5 + half);
            e.load(RDX, h - 3 + half);
            e.op_reg(true, {}, { 0x0F, 0x44 }, RAX, RDX); // cmove rax, rdx
            e.store(h - 5 + half, RAX);
        }
        h -= 3;
        next = pc + 1;
        return true;
    }
    case Op::I32Const:
    case Op::F32Const:
        e.mov_imm(RAX, imm[0]);
        e.store(h, RAX);
        h += 1;
        next = pc + 2;
        return true;
    case Op::I64Const:
    case Op::F64Const:
        e.mov_imm(RAX, imm[0] | (std::uint64_t { imm[1] } << 32));
        e.store(h, RAX);
        h += 1;
        next = pc + 3;
        return true;

    // --- Control ---
    case Op::Jump:
        poll_interrupt(imm[0], pc, h);
        branch(e.jmp(), imm[0], h);
        ends = true;
        next = pc + 2;
        return true;
    case Op::BrIfJump:
    case Op::BrUnlessJump:
        poll_interrupt(imm[0], pc, h);
        e.load(RAX, h - 1);
        e.op_reg(false, {}, { 0x85 }, RAX, RAX);
        h -= 1;
        branch(e.jcc(op == Op::BrIfJump ? NE : E), imm[0], h);
        next = pc + 2;
        return true;
    case Op::BrMove:
        poll_interrupt(imm[0], pc, h);
        move_down(imm[1], h - imm[2], imm[2]);
        branch(e.jmp(), imm[0], imm[1] + imm[2]);
        ends = true;
        next = pc + 4;
        return true;
    case Op::BrIfMove: {
        poll_interrupt(imm[0], pc, h);
        e.load(RAX, h - 1);
        e.op_reg(false, {}, { 0x85 }, RAX, RAX);
        h -= 1;
        std::size_t const skip = e.jcc(E);
        move_down(imm[1], h - imm[2], imm[2]);
        branch(e.jmp(), imm[0], imm[1] + imm[2]);
        e.link(skip, e.here());
        next = pc + 4;
        return true;
    }
    case Op::ReturnOp: {
        std::uint32_t const n = imm[0];
        move_down(0, h - n, n);
        e.op_mem(true, {}, { 0x8B }, RAX, R14, -1, 48);
        e.op_mem(true, {}, { 0xFF }, 1, RAX, -1, 8); // --frames.count: this frame is done
        e.alu(false, 0x31, RAX, RAX);
        e.b(0xC3);                                   // ret, to the caller or the trampoline
        ends = true;
        next = pc + 2;
        return true;
    }

    // --- i32 / i64 ---
    case Op::I32Add:
        bin32(0x01);
        break;
    case Op::I32Sub:
        bin32(0x29);
        break;
    case Op::I32And:
        bin32(0x21);
        break;
    case Op::I32Or:
        bin32(0x09);
        break;
    case Op::I32Xor:
        bin32(0x31);
        break;
    case Op::I32Mul:
        e.load(RAX, h - 2);
        e.load(RCX, h - 1);
        e.op_reg(false, {}, { 0x0F, 0xAF }, RAX, RCX);
        e.store(h - 2, RAX);
        h -= 1;
        break;
    case Op::I64Add:
        bin64(0x01);
        break;
    case Op::I64Sub:
        bin64(0x29);
        break;
    case Op::I64And:
        bin64(0x21);
        break;
    case Op::I64Or:
        bin64(0x09);
        break;
    case Op::I64Xor:
        bin64(0x31);
        break;
    case Op::I64Mul:
        e.load(RAX, h - 2);
        e.load(RCX, h - 1);
        e.op_reg(true, {}, { 0x0F, 0xAF }, RAX, RCX);
        e.store(h - 2, RAX);
        h -= 1;
        break;
    case Op::I32Shl:
        shift(false, 4);
        break;
    case Op::I32ShrS:
        shift(false, 7);
        break;
    case Op::I32ShrU:
        shift(false, 5);
        break;
    case Op::I32Rotl:
        shift(false, 0);
        break;
    case Op::I32Rotr:
        shift(false, 1);
        break;
    case Op::I64Shl:
        shift(true, 4);
        break;
    case Op::I64ShrS:
        shift(true, 7);
        break;
    case Op::I64ShrU:
        shift(true, 5);
        break;
    case Op::I64Rotl:
        shift(true, 0);
        break;
    case Op::I64Rotr:
        shift(true, 1);
        break;
    case Op::I32Eqz:
        eqz(false);
        break;
    case Op::I64Eqz:
        eqz(true);
        break;
    case Op::I32Eq:
        cmp(false, E);
        break;
    case Op::I32Ne:
        cmp(false, NE);
        break;
    case Op::I32LtS:
        cmp(false, L);
        break;
    case Op::I32LtU:
        cmp(false, B);
        break;
    case Op::I32GtS:
        cmp(false, G);
        break;
    case Op::I32GtU:
        cmp(false, A);
        break;
    case Op::I32LeS:
        cmp(false, LE);
        break;
    case Op::I32LeU:
        cmp(false, BE);
        break;
    case Op::I32GeS:
        cmp(false, GE);
        break;
    case Op::I32GeU:
        cmp(false, AE);
        break;
    case Op::I64Eq:
        cmp(true, E);
        break;
    case Op::I64Ne:
        cmp(true, NE);
        break;
    case Op::I64LtS:
        cmp(true, L);
        break;
    case Op::I64LtU:
        cmp(true, B);
        break;
    case Op::I64GtS:
        cmp(true, G);
        break;
    case Op::I64GtU:
        cmp(true, A);
        break;
    case Op::I64LeS:
        cmp(true, LE);
        break;
    case Op::I64LeU:
        cmp(true, BE);
        break;
    case Op::I64GeS:
        cmp(true, GE);
        break;
    case Op::I64GeU:
        cmp(true, AE);
        break;
    case Op::I32WrapI64:
        e.load(RAX, h - 1);
        e.op_reg(false, {}, { 0x8B }, RAX, RAX);
        e.store(h - 1, RAX);
        break;
    case Op::I64ExtendI32S:
        e.load(RAX, h - 1);
        e.op_reg(true, {}, { 0x63 }, RAX, RAX); // movsxd
        e.store(h - 1, RAX);
        break;
    case Op::I64ExtendI32U:
        break; // already zero-extended in its slot
    case Op::I32ReinterpretF32:
    case Op::F32ReinterpretI32:
    case Op::I64ReinterpretF64:
    case Op::F64ReinterpretI64:
        break;

    // --- floats ---
    case Op::F64Add:
        fbin(true, 0x58);
        break;
    case Op::F64Sub:
        fbin(true, 0x5C);
        break;
    case Op::F64Mul:
        fbin(true, 0x59);
        break;
    case Op::F64Div:
        fbin(true, 0x5E);
        break;
    case Op::F32Add:
        fbin(false, 0x58);
        break;
    case Op::F32Sub:
        fbin(false, 0x5C);
        break;
    case Op::F32Mul:
        fbin(false, 0x59);
        break;
    case Op::F32Div:
        fbin(false, 0x5E);
        break;
    case Op::F64Sqrt:
        e.load_sd(0, h - 1);
        e.op_reg(false, { 0xF2 }, { 0x0F, 0x51 }, 0, 0);
        e.store_sd(h - 1, 0);
        break;
    case Op::F32Sqrt:
        e.load_ss(0, h - 1);
        e.op_reg(false, { 0xF3 }, { 0x0F, 0x51 }, 0, 0);
        e.store_ss(h - 1, 0);
        break;
    case Op::F64Eq:
        fcmp(true, 0);
        break;
    case Op::F64Ne:
        fcmp(true, 1);
        break;
    case Op::F64Lt:
        fcmp(true, 2);
        break;
    case Op::F64Gt:
        fcmp(true, 3);
        break;
    case Op::F64Le:
        fcmp(true, 4);
        break;
    case Op::F64Ge:
        fcmp(true, 5);
        break;
    case Op::F32Eq:
        fcmp(false, 0);
        break;
    case Op::F32Ne:
        fcmp(false, 1);
        break;
    case Op::F32Lt:
        fcmp(false, 2);
        break;
    case Op::F32Gt:
        fcmp(false, 3);
        break;
    case Op::F32Le:
        fcmp(false, 4);
        break;
    case Op::F32Ge:
        fcmp(false, 5);
        break;
    case Op::F64ConvertI32S:
        e.load(RAX, h - 1);
        e.op_reg(false, { 0xF2 }, { 0x0F, 0x2A }, 0, RAX); // cvtsi2sd xmm0, eax
        e.store_sd(h - 1, 0);
        break;
    case Op::F64ConvertI64S:
        e.load(RAX, h - 1);
        e.op_reg(true, { 0xF2 }, { 0x0F, 0x2A }, 0, RAX);
        e.store_sd(h - 1, 0);
        break;
    case Op::F64ConvertI32U:
        e.load(RAX, h - 1); // zero-extended: exact as a signed 64-bit value
        e.op_reg(true, { 0xF2 }, { 0x0F, 0x2A }, 0, RAX);
        e.store_sd(h - 1, 0);
        break;
    case Op::F32ConvertI32S:
        e.load(RAX, h - 1);
        e.op_reg(false, { 0xF3 }, { 0x0F, 0x2A }, 0, RAX);
        e.store_ss(h - 1, 0);
        break;
    case Op::F64PromoteF32:
        e.load_ss(0, h - 1);
        e.op_reg(false, { 0xF3 }, { 0x0F, 0x5A }, 0, 0);
        e.store_sd(h - 1, 0);
        break;
    case Op::F32DemoteF64:
        e.load_sd(0, h - 1);
        e.op_reg(false, { 0xF2 }, { 0x0F, 0x5A }, 0, 0);
        e.store_ss(h - 1, 0);
        break;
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
        std::uint32_t const size = (op == Op::I32Load || op == Op::F32Load || op == Op::I64Load32U || op == Op::I64Load32S) ? 4
            : (op == Op::I64Load || op == Op::F64Load)                                                                       ? 8
            : (op == Op::I32Load16U || op == Op::I32Load16S || op == Op::I64Load16U || op == Op::I64Load16S)                 ? 2
                                                                                                                             : 1;
        bool const ok = memory_access(size, [&](std::uint64_t offset, std::uint32_t bytes) {
            // rcx = address + offset; rax = rcx + size; rax > length: the interpreter's trap.
            e.load(RCX, h - 1);
            e.mov_imm(RDX, offset);
            e.alu(true, 0x01, RCX, RDX);
            e.op_mem(true, {}, { 0x8D }, RAX, RCX, -1, static_cast<std::int32_t>(bytes)); // lea rax, [rcx + size]
            e.alu(true, 0x39, RAX, R13);
            slow(A, pc, h);
            switch (op) {
            case Op::I32Load:
            case Op::F32Load:
            case Op::I64Load32U:
                e.op_mem(false, {}, { 0x8B }, RAX, R12, RCX, 0);
                break;
            case Op::I64Load:
            case Op::F64Load:
                e.op_mem(true, {}, { 0x8B }, RAX, R12, RCX, 0);
                break;
            case Op::I32Load8U:
            case Op::I64Load8U:
                e.op_mem(false, {}, { 0x0F, 0xB6 }, RAX, R12, RCX, 0);
                break;
            case Op::I32Load8S:
                e.op_mem(false, {}, { 0x0F, 0xBE }, RAX, R12, RCX, 0);
                break;
            case Op::I64Load8S:
                e.op_mem(true, {}, { 0x0F, 0xBE }, RAX, R12, RCX, 0);
                break;
            case Op::I32Load16U:
            case Op::I64Load16U:
                e.op_mem(false, {}, { 0x0F, 0xB7 }, RAX, R12, RCX, 0);
                break;
            case Op::I32Load16S:
                e.op_mem(false, {}, { 0x0F, 0xBF }, RAX, R12, RCX, 0);
                break;
            case Op::I64Load16S:
                e.op_mem(true, {}, { 0x0F, 0xBF }, RAX, R12, RCX, 0);
                break;
            default: // I64Load32S
                e.op_mem(true, {}, { 0x63 }, RAX, R12, RCX, 0);
                break;
            }
            e.store(h - 1, RAX);
            return true;
        });
        if (!ok)
            return false;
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
        std::uint32_t const size = (op == Op::I32Store || op == Op::F32Store || op == Op::I64Store32) ? 4
            : (op == Op::I64Store || op == Op::F64Store)                                            ? 8
            : (op == Op::I32Store16 || op == Op::I64Store16)                                        ? 2
                                                                                                    : 1;
        bool const ok = memory_access(size, [&](std::uint64_t offset, std::uint32_t bytes) {
            e.load(RCX, h - 2);
            e.mov_imm(RDX, offset);
            e.alu(true, 0x01, RCX, RDX);
            e.op_mem(true, {}, { 0x8D }, RAX, RCX, -1, static_cast<std::int32_t>(bytes));
            e.alu(true, 0x39, RAX, R13);
            slow(A, pc, h);
            e.load(RAX, h - 1);
            switch (bytes) {
            case 1:
                e.op_mem(false, {}, { 0x88 }, RAX, R12, RCX, 0);
                break;
            case 2:
                e.op_mem(false, { 0x66 }, { 0x89 }, RAX, R12, RCX, 0);
                break;
            case 4:
                e.op_mem(false, {}, { 0x89 }, RAX, R12, RCX, 0);
                break;
            default:
                e.op_mem(true, {}, { 0x89 }, RAX, R12, RCX, 0);
                break;
            }
            return true;
        });
        if (!ok)
            return false;
        h -= 2;
        next = pc + 4;
        return true;
    }
    case Op::CallOp: {
        // A function of this module: called directly once compiled (its
        // Code::native_call), else, or when it refuses, the interpreter's.
        std::uint32_t const index = imm[0];
        if (index < m_module.imported_functions || index >= m_module.functions.size() || !m_module.functions[index].code)
            return false;
        Code const& callee = *m_module.functions[index].code;
        if (callee.param_slots > h)
            return false;
        e.mov_imm(RAX, reinterpret_cast<std::uint64_t>(&callee.native_call));
        e.op_mem(true, {}, { 0x8B }, RAX, RAX, -1, 0);
        e.op_reg(true, {}, { 0x85 }, RAX, RAX);
        slow(E, pc, h);
        call_compiled(pc, h, h - callee.param_slots);
        h = h - callee.param_slots + callee.result_slots;
        next = pc + 2;
        return true;
    }
    case Op::CallIndirectOp: {
        // The element's compiled entry when it is a function of this
        // instance, of the type, compiled (indirect_target); anything
        // else, traps included, is the interpreter's.
        TypeDef const& type = TypeRegistry::the().get(imm[1]);
        if (type.param_slots + 1 > h)
            return false;
#    if defined(_WIN32)
        e.op_mem(true, {}, { 0x8B }, RCX, R14, -1, 72);
        e.mov_imm(RDX, imm[0]);
        e.mov_imm(R8, imm[1]);
        e.load(R9, h - 1);
#    else
        e.op_mem(true, {}, { 0x8B }, RDI, R14, -1, 72);
        e.mov_imm(RSI, imm[0]);
        e.mov_imm(RDX, imm[1]);
        e.load(RCX, h - 1);
#    endif
        e.mov_imm(RAX, reinterpret_cast<std::uint64_t>(&indirect_target));
        call_c();
        e.op_reg(true, {}, { 0x85 }, RAX, RAX);
        slow(E, pc, h);
        call_compiled(pc, h, h - 1 - type.param_slots);
        h = h - 1 - type.param_slots + type.result_slots;
        next = pc + 3;
        return true;
    }
    // --- locals, globals and stack, two-slot (v128) forms ---
    case Op::LocalGet2:
        e.load(RAX, imm[0]);
        e.load(RCX, imm[0] + 1);
        e.store(h, RAX);
        e.store(h + 1, RCX);
        h += 2;
        next = pc + 2;
        return true;
    case Op::LocalSet2:
    case Op::LocalTee2:
        e.load(RAX, h - 2);
        e.load(RCX, h - 1);
        e.store(imm[0], RAX);
        e.store(imm[0] + 1, RCX);
        if (op == Op::LocalSet2)
            h -= 2;
        next = pc + 2;
        return true;
    case Op::Drop2:
        h -= 2;
        next = pc + 1;
        return true;
    case Op::GlobalGet1:
        e.op_mem(true, {}, { 0x8B }, RAX, RBP, -1, Emitter::slot(imm[0])); // rax = values[g]
        e.op_mem(true, {}, { 0x8B }, RAX, RAX, -1, 0);
        e.store(h, RAX);
        h += 1;
        next = pc + 2;
        return true;
    case Op::GlobalSet1:
        e.op_mem(true, {}, { 0x8B }, RCX, RBP, -1, Emitter::slot(imm[0]));
        e.load(RAX, h - 1);
        e.op_mem(true, {}, { 0x89 }, RAX, RCX, -1, 0);
        h -= 1;
        next = pc + 2;
        return true;
    case Op::GlobalGet2:
        e.op_mem(true, {}, { 0x8B }, RDX, RBP, -1, Emitter::slot(imm[0]));
        e.op_mem(true, {}, { 0x8B }, RAX, RDX, -1, 0);
        e.op_mem(true, {}, { 0x8B }, RCX, RDX, -1, 8);
        e.store(h, RAX);
        e.store(h + 1, RCX);
        h += 2;
        next = pc + 2;
        return true;
    case Op::GlobalSet2:
        e.op_mem(true, {}, { 0x8B }, RDX, RBP, -1, Emitter::slot(imm[0]));
        e.load(RAX, h - 2);
        e.load(RCX, h - 1);
        e.op_mem(true, {}, { 0x89 }, RAX, RDX, -1, 0);
        e.op_mem(true, {}, { 0x89 }, RCX, RDX, -1, 8);
        h -= 2;
        next = pc + 2;
        return true;
    case Op::MemorySize: {
        // Memory 0's length is in r13 for as long as the code runs: growth
        // leaves for the interpreter, so it is current unless another
        // thread grows a shared memory, which is the interpreter's.
        if (imm[0] != 0 || m_module.memories.empty() || m_module.memories[0].limits.is64 || m_module.memories[0].limits.shared)
            return false;
        e.op_reg(true, {}, { 0x8B }, RAX, R13);
        e.shift_imm(true, 5, RAX, m_module.memories[0].limits.page_size_log2);
        e.store(h, RAX);
        h += 1;
        next = pc + 2;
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
        e.load(RAX, h - 1);
        h -= 1;
        e.mov_imm(RCX, count);
        e.alu(false, 0x39, RAX, RCX);                   // cmp eax, ecx
        e.op_reg(false, {}, { 0x0F, 0x47 }, RAX, RCX);  // cmova eax, ecx: past the end is the default
        e.b(0x48);
        e.b(0x8D);
        e.b(0x0D);                                       // lea rcx, [rip + table]
        std::size_t const table_ref = e.here();
        e.d32(0);
        e.b(0x48);
        e.b(0x63);
        e.b(0x14);
        e.b(0x81);                                       // movsxd rdx, [rcx + rax * 4]
        e.alu(true, 0x01, RDX, RCX);                     // add rdx, rcx
        e.b(0xFF);
        e.b(0xE2);                                       // jmp rdx
        std::size_t const table = e.here();
        e.link(table_ref, table);
        for (std::uint32_t i = 0; i <= count; ++i)
            e.d32(0);
        // One way out per distinct (target, dst, keep).
        std::vector<std::pair<std::array<std::uint32_t, 3>, std::size_t>> stubs;
        for (std::uint32_t i = 0; i <= count; ++i) {
            std::array<std::uint32_t, 3> const key { entry[i * 3], entry[i * 3 + 1], entry[i * 3 + 2] };
            std::size_t stub = 0;
            bool found = false;
            for (auto const& [k, at] : stubs) {
                if (k == key) {
                    stub = at;
                    found = true;
                    break;
                }
            }
            if (!found) {
                stub = e.here();
                stubs.push_back({ key, stub });
                if (key[1] != h - key[2])
                    move_down(key[1], h - key[2], key[2]);
                branch(e.jmp(), key[0], key[1] + key[2]);
            }
            e.patch32(table + 4 * i, static_cast<std::uint32_t>(static_cast<std::int64_t>(stub) - static_cast<std::int64_t>(table)));
        }
        ends = true;
        next = pc + 2 + (count + 1) * 3;
        return true;
    }

    // --- integer ---
    case Op::I32DivS:
        divide(false, true, false);
        break;
    case Op::I32DivU:
        divide(false, false, false);
        break;
    case Op::I32RemS:
        divide(false, true, true);
        break;
    case Op::I32RemU:
        divide(false, false, true);
        break;
    case Op::I64DivS:
        divide(true, true, false);
        break;
    case Op::I64DivU:
        divide(true, false, false);
        break;
    case Op::I64RemS:
        divide(true, true, true);
        break;
    case Op::I64RemU:
        divide(true, false, true);
        break;
    case Op::I32Clz:
    case Op::I64Clz:
        if (!cpu().lzcnt)
            return false;
        unary(op == Op::I64Clz, { 0xF3 }, { 0x0F, 0xBD });
        break;
    case Op::I32Ctz:
    case Op::I64Ctz:
        if (!cpu().tzcnt)
            return false;
        unary(op == Op::I64Ctz, { 0xF3 }, { 0x0F, 0xBC });
        break;
    case Op::I32Popcnt:
    case Op::I64Popcnt:
        if (!cpu().popcnt)
            return false;
        unary(op == Op::I64Popcnt, { 0xF3 }, { 0x0F, 0xB8 });
        break;
    case Op::I32Extend8S:
        unary(false, {}, { 0x0F, 0xBE });
        break;
    case Op::I32Extend16S:
        unary(false, {}, { 0x0F, 0xBF });
        break;
    case Op::I64Extend8S:
        unary(true, {}, { 0x0F, 0xBE });
        break;
    case Op::I64Extend16S:
        unary(true, {}, { 0x0F, 0xBF });
        break;
    case Op::I64Extend32S:
        unary(true, {}, { 0x63 });
        break;

    // --- float bits: abs, neg, copysign ---
    case Op::F32Abs:
    case Op::F64Abs:
    case Op::F32Neg:
    case Op::F64Neg: {
        bool const wide = op == Op::F64Abs || op == Op::F64Neg;
        bool const neg = op == Op::F32Neg || op == Op::F64Neg;
        e.load(RAX, h - 1);
        e.bit_imm(wide, neg ? 7 : 6, RAX, wide ? 63 : 31); // btc / btr the sign
        e.store(h - 1, RAX);
        break;
    }
    case Op::F32Copysign:
    case Op::F64Copysign: {
        bool const wide = op == Op::F64Copysign;
        std::uint8_t const sign = wide ? 63 : 31;
        e.load(RAX, h - 2);
        e.load(RCX, h - 1);
        e.bit_imm(wide, 6, RAX, sign);
        e.shift_imm(wide, 5, RCX, sign);
        e.shift_imm(wide, 4, RCX, sign);
        e.alu(wide, 0x09, RAX, RCX);
        e.store(h - 2, RAX);
        h -= 1;
        break;
    }
    case Op::F32Min:
        fminmax(false, false);
        break;
    case Op::F32Max:
        fminmax(false, true);
        break;
    case Op::F64Min:
        fminmax(true, false);
        break;
    case Op::F64Max:
        fminmax(true, true);
        break;
    case Op::F32Nearest:
        fround(false, 0);
        break;
    case Op::F32Floor:
        fround(false, 1);
        break;
    case Op::F32Ceil:
        fround(false, 2);
        break;
    case Op::F32Trunc:
        fround(false, 3);
        break;
    case Op::F64Nearest:
        fround(true, 0);
        break;
    case Op::F64Floor:
        fround(true, 1);
        break;
    case Op::F64Ceil:
        fround(true, 2);
        break;
    case Op::F64Trunc:
        fround(true, 3);
        break;

    // --- conversions ---
    case Op::I32TruncF32S:
    case Op::I32TruncF64S:
        as_double(op == Op::I32TruncF64S);
        in_range(-2147483649.0, 2147483648.0);
        e.op_reg(false, { 0xF2 }, { 0x0F, 0x2C }, RAX, 0); // cvttsd2si eax, xmm0
        e.store(h - 1, RAX);
        break;
    case Op::I32TruncF32U:
    case Op::I32TruncF64U:
        as_double(op == Op::I32TruncF64U);
        in_range(-1.0, 4294967296.0);
        e.op_reg(true, { 0xF2 }, { 0x0F, 0x2C }, RAX, 0); // cvttsd2si rax, xmm0
        e.op_reg(false, {}, { 0x8B }, RAX, RAX);
        e.store(h - 1, RAX);
        break;
    case Op::I64TruncF32S:
    case Op::I64TruncF64S:
        as_double(op == Op::I64TruncF64S);
        in_range(-9223372036854777856.0, 9223372036854775808.0);
        e.op_reg(true, { 0xF2 }, { 0x0F, 0x2C }, RAX, 0);
        e.store(h - 1, RAX);
        break;
    case Op::I64TruncF32U:
    case Op::I64TruncF64U: {
        as_double(op == Op::I64TruncF64U);
        in_range(-1.0, 18446744073709551616.0);
        // At or past 2^63: take 2^63 off, convert, put the top bit back.
        e.mov_imm(RAX, std::bit_cast<std::uint64_t>(9223372036854775808.0));
        e.movq_to_xmm(1, RAX);
        e.op_reg(false, { 0x66 }, { 0x0F, 0x2E }, 0, 1); // ucomisd xmm0, xmm1
        std::size_t const big = e.jcc(AE);
        e.op_reg(true, { 0xF2 }, { 0x0F, 0x2C }, RAX, 0);
        std::size_t const done = e.jmp();
        e.link(big, e.here());
        e.op_reg(false, { 0xF2 }, { 0x0F, 0x5C }, 0, 1); // subsd xmm0, xmm1
        e.op_reg(true, { 0xF2 }, { 0x0F, 0x2C }, RAX, 0);
        e.bit_imm(true, 7, RAX, 63);
        e.link(done, e.here());
        e.store(h - 1, RAX);
        break;
    }
    case Op::F32ConvertI32U:
        e.load(RAX, h - 1); // zero-extended: exact as a signed 64-bit value
        e.op_reg(true, { 0xF3 }, { 0x0F, 0x2A }, 0, RAX);
        e.store_ss(h - 1, 0);
        break;
    case Op::F32ConvertI64S:
        e.load(RAX, h - 1);
        e.op_reg(true, { 0xF3 }, { 0x0F, 0x2A }, 0, RAX);
        e.store_ss(h - 1, 0);
        break;
    case Op::F32ConvertI64U:
    case Op::F64ConvertI64U: {
        bool const dbl = op == Op::F64ConvertI64U;
        std::uint8_t const p = dbl ? 0xF2 : 0xF3;
        e.load(RAX, h - 1);
        e.op_reg(true, {}, { 0x85 }, RAX, RAX);
        std::size_t const big = e.jcc(static_cast<Cond>(0x8)); // js
        e.op_reg(true, { p }, { 0x0F, 0x2A }, 0, RAX);
        std::size_t const done = e.jmp();
        // Top bit set: halve, keeping the lost bit as a sticky bit so the
        // rounding comes out the same, convert, double.
        e.link(big, e.here());
        e.op_reg(true, {}, { 0x8B }, RCX, RAX);
        e.shift_imm(true, 5, RCX, 1);
        e.op_reg(false, {}, { 0x83 }, 4, RAX);
        e.b(1);                                          // and eax, 1
        e.alu(true, 0x09, RCX, RAX);
        e.op_reg(true, { p }, { 0x0F, 0x2A }, 0, RCX);
        e.op_reg(false, { p }, { 0x0F, 0x58 }, 0, 0);    // add xmm0, xmm0
        e.link(done, e.here());
        if (dbl)
            e.store_sd(h - 1, 0);
        else
            e.store_ss(h - 1, 0);
        break;
    }
    // --- saturating truncation (§4.3.4 trunc_sat): NaN is 0, the rest clamped ---
    case Op::I32TruncSatF32S:
    case Op::I32TruncSatF64S:
    case Op::I32TruncSatF32U:
    case Op::I32TruncSatF64U: {
        bool const is_signed = op == Op::I32TruncSatF32S || op == Op::I32TruncSatF64S;
        as_double(op == Op::I32TruncSatF64S || op == Op::I32TruncSatF64U);
        std::size_t const nan = nan_check();
        // Clamped as a double, then exact: max/min with the bounds.
        e.mov_imm(RAX, std::bit_cast<std::uint64_t>(is_signed ? -2147483648.0 : 0.0));
        e.movq_to_xmm(1, RAX);
        e.op_reg(false, { 0xF2 }, { 0x0F, 0x5F }, 0, 1); // maxsd
        e.mov_imm(RAX, std::bit_cast<std::uint64_t>(is_signed ? 2147483647.0 : 4294967295.0));
        e.movq_to_xmm(1, RAX);
        e.op_reg(false, { 0xF2 }, { 0x0F, 0x5D }, 0, 1); // minsd
        e.op_reg(true, { 0xF2 }, { 0x0F, 0x2C }, RAX, 0); // cvttsd2si rax
        e.op_reg(false, {}, { 0x8B }, RAX, RAX);
        sat_done(nan);
        break;
    }
    case Op::I64TruncSatF32S:
    case Op::I64TruncSatF64S: {
        as_double(op == Op::I64TruncSatF64S);
        std::size_t const nan = nan_check();
        // 2^63 and above: the largest; below -2^63 cvttsd2si gives the
        // smallest already (its "indefinite" value is INT64_MIN).
        e.mov_imm(RAX, std::bit_cast<std::uint64_t>(9223372036854775808.0));
        e.movq_to_xmm(1, RAX);
        e.op_reg(false, { 0x66 }, { 0x0F, 0x2E }, 0, 1); // ucomisd xmm0, xmm1
        e.mov_imm(RCX, 0x7FFFFFFFFFFFFFFFull);
        e.op_reg(true, { 0xF2 }, { 0x0F, 0x2C }, RAX, 0);
        e.op_reg(true, {}, { 0x0F, 0x43 }, RAX, RCX); // cmovae rax, rcx
        sat_done(nan);
        break;
    }
    case Op::I64TruncSatF32U:
    case Op::I64TruncSatF64U: {
        as_double(op == Op::I64TruncSatF64U);
        std::size_t const nan = nan_check();
        e.alu(false, 0x31, RAX, RAX);
        e.movq_to_xmm(1, RAX);
        e.op_reg(false, { 0xF2 }, { 0x0F, 0x5F }, 0, 1); // maxsd xmm0, 0: negatives are 0
        e.mov_imm(RAX, std::bit_cast<std::uint64_t>(18446744073709551616.0));
        e.movq_to_xmm(1, RAX);
        e.op_reg(false, { 0x66 }, { 0x0F, 0x2E }, 0, 1);
        e.mov_imm(RAX, ~std::uint64_t { 0 });
        std::size_t const top = e.jcc(AE); // 2^64 and above: the largest
        e.mov_imm(RAX, std::bit_cast<std::uint64_t>(9223372036854775808.0));
        e.movq_to_xmm(1, RAX);
        e.op_reg(false, { 0x66 }, { 0x0F, 0x2E }, 0, 1);
        std::size_t const big = e.jcc(AE);
        e.op_reg(true, { 0xF2 }, { 0x0F, 0x2C }, RAX, 0);
        std::size_t const done = e.jmp();
        e.link(big, e.here());
        e.op_reg(false, { 0xF2 }, { 0x0F, 0x5C }, 0, 1); // subsd
        e.op_reg(true, { 0xF2 }, { 0x0F, 0x2C }, RAX, 0);
        e.bit_imm(true, 7, RAX, 63);
        e.link(done, e.here());
        e.link(top, e.here());
        sat_done(nan);
        break;
    }
    default:
        return false;
    }
    next = pc + 1;
    return true;
}

std::shared_ptr<Native> Compiler::run()
{
    std::uint32_t const length = static_cast<std::uint32_t>(m_code.words.size());
    if (length == 0 || m_code.starts.size() != length)
        return nullptr;
    // Prologue: keep rbx, r12, r13, r14; take the arguments.
    e.b(0x53);              // push rbx
    e.b(0x41);
    e.b(0x54);              // push r12
    e.b(0x41);
    e.b(0x55);              // push r13
    e.b(0x41);
    e.b(0x56);              // push r14
    e.b(0x41);
    e.b(0x57);              // push r15
    e.b(0x55);              // push rbp
    e.b(0x56);              // push rsi (callee-saved on Windows; the cache uses it)
    e.b(0x57);              // push rdi
#if defined(_WIN32)
    e.op_reg(true, {}, { 0x8B }, RBX, RCX); // mov rbx, rcx
    e.op_reg(true, {}, { 0x8B }, R12, RDX);
    e.op_reg(true, {}, { 0x8B }, R13, R8);
    e.op_reg(true, {}, { 0x8B }, R14, R9);
#else
    e.op_reg(true, {}, { 0x8B }, RBX, RDI);
    e.op_reg(true, {}, { 0x8B }, R12, RSI);
    e.op_reg(true, {}, { 0x8B }, R13, RDX);
    e.op_reg(true, {}, { 0x8B }, R14, RCX);
#endif
    e.op_mem(true, {}, { 0x8B }, R15, R14, -1, 16); // r15 = exit->interrupt
    e.op_mem(true, {}, { 0x8B }, RBP, R14, -1, 32); // rbp = exit->globals
    e.op_mem(true, {}, { 0x89 }, RSP, R14, -1, 40); // exit->saved_rsp = rsp
    e.op_mem(false, {}, { 0xFF }, 2, R14, -1, 24);  // call [exit->enter_at]
    // Returned: the function's own ReturnOp popped its frame.
    e.op_mem(false, {}, { 0xC7 }, 0, R14, -1, 0);
    e.d32(exit_return);
    // Every way out: from however deep in compiled calls, back to where the
    // trampoline began.
    std::size_t const epilogue = e.here();
    e.op_mem(true, {}, { 0x8B }, RSP, R14, -1, 40); // rsp = exit->saved_rsp
    e.b(0x5F); // pop rdi
    e.b(0x5E); // pop rsi
    e.b(0x5D); // pop rbp
    e.b(0x41);
    e.b(0x5F); // pop r15
    e.b(0x41);
    e.b(0x5E); // pop r14
    e.b(0x41);
    e.b(0x5D); // pop r13
    e.b(0x41);
    e.b(0x5C); // pop r12
    e.b(0x5B); // pop rbx
    e.b(0xC3); // ret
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
            // After an instruction left to the interpreter (which comes back
            // at the next one), or where a branch lands.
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
        m_native_at.emplace(pc, e.here());
        std::uint32_t next = pc + 1;
        bool ends = false;
        std::uint32_t const before = h;
        bool const clean = cache_empty(h);
        if (instruction(pc, h, next, ends)) {
            // The interpreter may come in only where every value is in its slot.
            if (clean)
                entries[pc] = { static_cast<std::uint32_t>(m_native_at.at(pc)), before };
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
        for (auto const& [op, n] : m_left)
            line += std::string(" ") + op_name(static_cast<Op>(op)) + (n > 1 ? "x" + std::to_string(n) : "");
        std::fprintf(stderr, "wasm jit: function %u: %u compiled;%s%s\n", m_code.function_index, compiled, m_left.empty() ? "" : " left:", line.c_str());
    }
    if (compiled == 0)
        return nullptr;
    // Targets never compiled (after an exit, never reached in this pass's
    // order): exits there.
    for (Pending const& p : m_pending) {
        if (m_native_at.find(p.pc) == m_native_at.end()) {
            m_native_at.emplace(p.pc, e.here());
            leave(p.pc, p.height);
        }
    }
    for (SlowExit const& s : m_slow) {
        e.link(s.at, e.here());
        for (auto const& [slot, loc] : s.cached)
            write_back(slot, loc);
        leave(s.pc, s.height);
    }
    // The entry for a call from compiled code: the caller has put this
    // frame's start in rbx (its arguments are there) and said where it
    // stands in its own frame record. Push this frame's record, clear the
    // locals, run. eax = 1 back to the caller, with nothing done, when the
    // frames, the operand stack or the machine stack would run out: the
    // caller then leaves the call to the interpreter.
    std::optional<std::size_t> call_entry;
    if (entries[0].offset != EntryPoint::none) {
        call_entry = e.here();
        std::vector<std::size_t> refuse;
        e.op_mem(true, {}, { 0x8B }, RAX, R14, -1, 48);              // rax = frames
        e.op_mem(true, {}, { 0x8B }, RCX, RAX, -1, 8);               // rcx = count
        e.op_reg(true, {}, { 0x81 }, 7, RCX);
        e.d32(static_cast<std::uint32_t>(Machine::max_frames));     // cmp rcx, max_frames
        refuse.push_back(e.jcc(AE));
        e.op_mem(true, {}, { 0x8D }, RDX, RBX, -1, Emitter::slot(m_code.max_slots));
        e.op_mem(true, {}, { 0x3B }, RDX, R14, -1, 56);              // cmp rdx, stack_end
        refuse.push_back(e.jcc(A));
        e.op_mem(true, {}, { 0x3B }, RSP, R14, -1, 64);              // cmp rsp, stack_limit
        refuse.push_back(e.jcc(B));
        e.shift_imm(true, 4, RCX, 5);
        e.op_mem(true, {}, { 0x03 }, RCX, RAX, -1, 0);               // rcx = &frames[count]
        e.op_mem(true, {}, { 0x8B }, RDX, RCX, -1, frame_instance - frame_bytes);
        e.op_mem(true, {}, { 0x89 }, RDX, RCX, -1, frame_instance);  // the caller's instance
        e.mov_imm(RDX, reinterpret_cast<std::uint64_t>(&m_code));
        e.op_mem(true, {}, { 0x89 }, RDX, RCX, -1, frame_code);
        e.op_mem(true, {}, { 0x89 }, RBX, RCX, -1, frame_fp);
        e.op_mem(false, {}, { 0xC7 }, 0, RCX, -1, frame_pc);
        e.d32(0);
        e.op_mem(true, {}, { 0xFF }, 0, RAX, -1, 8);                 // ++count
        std::uint32_t const zeros = m_code.local_slots - m_code.param_slots;
        e.alu(false, 0x31, RDX, RDX);
        if (zeros <= 16) {
            for (std::uint32_t i = 0; i < zeros; ++i)
                e.store(m_code.param_slots + i, RDX);
        } else {
            e.op_mem(true, {}, { 0x8D }, RAX, RBX, -1, Emitter::slot(m_code.param_slots));
            e.mov_imm(RCX, zeros);
            std::size_t const loop = e.here();
            e.op_mem(true, {}, { 0x89 }, RDX, RAX, -1, 0);
            e.op_reg(true, {}, { 0x83 }, 0, RAX);
            e.b(8);                                       // add rax, 8
            e.op_reg(true, {}, { 0xFF }, 1, RCX);         // dec rcx
            e.link(e.jcc(NE), loop);
        }
        e.link(e.jmp(), entries[0].offset);
        std::size_t const refused = e.here();
        e.mov_imm(RAX, 1);
        e.b(0xC3);
        for (std::size_t at : refuse)
            e.link(at, refused);
    }
    for (std::size_t at : m_to_epilogue)
        e.link(at, epilogue);
    for (Pending const& p : m_pending)
        e.link(p.at, m_native_at.at(p.pc));

    std::optional<platform::ExecutableMemory> memory = platform::ExecutableMemory::allocate(e.bytes.size());
    if (!memory)
        return nullptr;
    if (!memory->unseal(0, e.bytes.size()))
        return nullptr;
    std::memcpy(memory->base(), e.bytes.data(), e.bytes.size());
    if (call_entry)
        m_native_call = memory->base() + *call_entry;
    if (!memory->seal(0, e.bytes.size()))
        return nullptr;
    return std::make_shared<NativeCode>(std::move(*memory), std::move(entries));
}

#endif

} // namespace

bool available()
{
#if SASHFOLD_WASM_JIT_X64
    static bool const yes = [] {
        char const* tier = std::getenv("SASHFOLD_WASM_TIER");
        if (tier != nullptr && std::string_view(tier) == "interp")
            return false;
#    if defined(__GNUC__)
        unsigned a = 0, b = 0, c = 0, d = 0;
        if (!__get_cpuid(1, &a, &b, &c, &d))
            return false;
        return (c & bit_SSE4_1) != 0;
#    else
        return true;
#    endif
    }();
    return yes;
#elif defined(__aarch64__)
    static bool const yes = [] {
        char const* tier = std::getenv("SASHFOLD_WASM_TIER");
        return !(tier != nullptr && std::string_view(tier) == "interp");
    }();
    return yes;
#else
    return false;
#endif
}

void compile(Code& code, Module const& module)
{
#if SASHFOLD_WASM_JIT_X64
    if (!available() || code.function_index == 0xFFFFFFFFu)
        return;
    Compiler compiler(code, module);
    code.native = compiler.run();
    code.heights = {};
    if (code.native)
        code.native_call = compiler.native_call();
#elif defined(__aarch64__)
    if (!available() || code.function_index == 0xFFFFFFFFu)
        return;
    code.native = compile_a64(code, module);
    code.heights = {};
#else
    (void)code;
    (void)module;
#endif
}

} // namespace sashfold::wasm::jit
