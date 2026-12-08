// The compiled tier, x86-64 (Jit.h). One pass over Code's words: each
// instruction it covers becomes machine code that reads its operands from
// their frame slots and writes its result to its slot; each it does not,
// and each slow path, becomes an exit that hands the frame back to the
// interpreter at that instruction. Branch targets keep the slot heights the
// validator gave them, so code after an exit is compiled only where a
// branch reaches it.
//
// Registers: rbx the frame, r12 memory 0's bytes, r13 their length, r14
// the Exit record (all callee-saved on both ABIs); rax, rcx, rdx and
// xmm0/xmm1 scratch.

#include "wasm/Jit.h"

#include "platform/ExecutableMemory.h"
#include "wasm/Code.h"
#include "wasm/Module.h"

#include <cstdlib>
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

class NativeCode final : public Native {
public:
    explicit NativeCode(platform::ExecutableMemory memory)
        : m_memory(std::move(memory))
    {
    }
    Entry entry() const override { return reinterpret_cast<Entry>(m_memory.base()); }

private:
    platform::ExecutableMemory m_memory;
};

#if SASHFOLD_WASM_JIT_X64

enum Reg : std::uint8_t { RAX = 0, RCX = 1, RDX = 2, RBX = 3, RSP = 4, RBP = 5, RSI = 6, RDI = 7, R8 = 8, R9 = 9, R12 = 12, R13 = 13, R14 = 14, R15 = 15 };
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

private:
    Code const& m_code;
    Module const& m_module;
    Emitter e;
    std::unordered_map<std::uint32_t, std::size_t> m_native_at; // wasm pc -> machine offset
    std::unordered_map<std::uint32_t, std::uint32_t> m_height_at; // wasm pc -> slot height there
    std::vector<Pending> m_pending;
    std::vector<std::size_t> m_to_epilogue;
    struct SlowExit {
        std::size_t at;
        std::uint32_t pc;
        std::uint32_t height;
    };
    std::vector<SlowExit> m_slow;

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
    void slow(Cond c, std::uint32_t pc, std::uint32_t height) { m_slow.push_back({ e.jcc(c), pc, height }); }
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
    // Move the top `keep` slots from `from` to `to` (to < from).
    void move_down(std::uint32_t to, std::uint32_t from, std::uint32_t keep)
    {
        for (std::uint32_t i = 0; i < keep; ++i) {
            e.load(RAX, from + i);
            e.store(to + i, RAX);
        }
    }
    bool instruction(std::uint32_t pc, std::uint32_t& height, std::uint32_t& next, bool& ends);
};

bool Compiler::instruction(std::uint32_t pc, std::uint32_t& h, std::uint32_t& next, bool& ends)
{
    Op const op = static_cast<Op>(w(pc));
    std::uint32_t const* imm = m_code.words.data() + pc + 1;
    ends = false;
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
        e.op_mem(false, {}, { 0xC7 }, 0, R14, -1, 0);
        e.d32(exit_return);
        m_to_epilogue.push_back(e.jmp());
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
    case Op::I32TruncF64S: {
        // In range iff -2147483649 < x < 2147483648 (NaN fails both): the
        // rest, and NaN, are the interpreter's to trap on.
        e.load_sd(0, h - 1);
        e.mov_imm(RAX, std::bit_cast<std::uint64_t>(2147483648.0));
        e.op_reg(true, { 0x66 }, { 0x0F, 0x6E }, 1, RAX); // movq xmm1, rax
        e.op_reg(false, { 0x66 }, { 0x0F, 0x2E }, 1, 0); // ucomisd xmm1, xmm0
        slow(BE, pc, h); // !(limit > x), NaN included
        e.mov_imm(RAX, std::bit_cast<std::uint64_t>(-2147483649.0));
        e.op_reg(true, { 0x66 }, { 0x0F, 0x6E }, 1, RAX);
        e.op_reg(false, { 0x66 }, { 0x0F, 0x2E }, 0, 1); // ucomisd xmm0, xmm1
        slow(BE, pc, h); // !(x > -2147483649)
        e.op_reg(false, { 0xF2 }, { 0x0F, 0x2C }, RAX, 0); // cvttsd2si eax, xmm0
        e.op_reg(false, {}, { 0x8B }, RAX, RAX);
        e.store(h - 1, RAX);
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
    std::uint32_t pc = 0;
    std::uint32_t h = m_code.local_slots;
    bool reachable = true;
    std::uint32_t compiled = 0;
    while (pc < length) {
        if (!m_code.starts[pc]) {
            ++pc;
            continue;
        }
        if (!reachable) {
            auto const known = m_height_at.find(pc);
            if (known == m_height_at.end()) {
                ++pc;
                continue;
            }
            h = known->second;
            reachable = true;
        } else if (auto const known = m_height_at.find(pc); known != m_height_at.end() && known->second != h) {
            return nullptr; // the validator and this pass disagree: decline
        }
        m_native_at.emplace(pc, e.here());
        std::uint32_t next = pc + 1;
        bool ends = false;
        std::uint32_t const before = h;
        if (instruction(pc, h, next, ends)) {
            ++compiled;
            if (ends)
                reachable = false;
        } else {
            h = before;
            leave(pc, h);
            reachable = false;
            next = pc + 1;
        }
        pc = next;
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
        leave(s.pc, s.height);
    }
    std::size_t const epilogue = e.here();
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
    for (std::size_t at : m_to_epilogue)
        e.link(at, epilogue);
    for (Pending const& p : m_pending)
        e.link(p.at, m_native_at.at(p.pc));

    std::optional<platform::ExecutableMemory> memory = platform::ExecutableMemory::allocate(e.bytes.size());
    if (!memory)
        return nullptr;
    std::memcpy(memory->base(), e.bytes.data(), e.bytes.size());
    if (!memory->seal(0, e.bytes.size()))
        return nullptr;
    return std::make_shared<NativeCode>(std::move(*memory));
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
#else
    return false;
#endif
}

std::shared_ptr<Native> compile(Code const& code, Module const& module)
{
#if SASHFOLD_WASM_JIT_X64
    if (!available() || code.function_index == 0xFFFFFFFFu)
        return nullptr;
    Compiler compiler(code, module);
    return compiler.run();
#else
    (void)code;
    (void)module;
    return nullptr;
#endif
}

} // namespace sashfold::wasm::jit
