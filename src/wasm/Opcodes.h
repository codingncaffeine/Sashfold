#pragma once

// The instruction table (Opcodes.inc, generated from the specification's
// index) looked up by binary opcode, and its text names.

#include "wasm/Code.h"

#include <array>
#include <cstdint>

namespace sashfold::wasm {

// The Op for an instruction's binary opcode: prefix 0 for a one-byte
// opcode, else 0xFB/0xFC/0xFD/0xFE and the u32 after it. Op::Count when
// there is no such instruction.
inline Op op_for(std::uint8_t prefix, std::uint32_t code)
{
    struct Tables {
        std::array<Op, 256> plain {};
        std::array<Op, 64> fb {};
        std::array<Op, 64> fc {};
        std::array<Op, 0x120> fd {};
        std::array<Op, 0x80> fe {};
        Tables()
        {
            plain.fill(Op::Count);
            fb.fill(Op::Count);
            fc.fill(Op::Count);
            fd.fill(Op::Count);
            fe.fill(Op::Count);
#define X(name, prefix, code, text) set(prefix, code, Op::name);
#include "wasm/Opcodes.inc"
#undef X
        }
        void set(std::uint32_t prefix, std::uint32_t code, Op op)
        {
            switch (prefix) {
            case 0:
                plain[code] = op;
                break;
            case 0xFB:
                fb[code] = op;
                break;
            case 0xFC:
                fc[code] = op;
                break;
            case 0xFD:
                fd[code] = op;
                break;
            case 0xFE:
                fe[code] = op;
                break;
            default:
                break;
            }
        }
    };
    static Tables const tables;
    switch (prefix) {
    case 0:
        return code < 256 ? tables.plain[code] : Op::Count;
    case 0xFB:
        return code < tables.fb.size() ? tables.fb[code] : Op::Count;
    case 0xFC:
        return code < tables.fc.size() ? tables.fc[code] : Op::Count;
    case 0xFD:
        return code < tables.fd.size() ? tables.fd[code] : Op::Count;
    case 0xFE:
        return code < tables.fe.size() ? tables.fe[code] : Op::Count;
    default:
        return Op::Count;
    }
}

char const* op_name(Op);

} // namespace sashfold::wasm
