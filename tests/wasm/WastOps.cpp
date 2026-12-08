// The instruction table of the text format: every plain instruction's
// mnemonic with its binary opcode (appendix/index-instructions.py), the
// kind of immediates it takes and, for memory accesses, the natural
// alignment. Also the threads proposal's atomics (prefix 0xFE) and the
// wide-arithmetic proposal's four instructions (0xFC 19..22).

#include "WastOps.h"

#include <deque>
#include <initializer_list>
#include <string>

namespace sashfold::wast::detail {

namespace {

struct Builder {
    std::unordered_map<std::string_view, OpInfo> map;

    void add(std::string_view name, std::uint8_t prefix, std::uint32_t code, Imm imm = Imm::None, std::uint8_t align = 0)
    {
        map.emplace(name, OpInfo{ prefix, code, imm, align });
    }
    // Consecutive opcodes with no immediates.
    void seq(std::uint8_t prefix, std::uint32_t first, std::initializer_list<std::string_view> names)
    {
        std::uint32_t c = first;
        for (auto n : names)
            add(n, prefix, c++);
    }
};

Builder build()
{
    Builder b;
    // Control.
    b.add("unreachable", 0, 0x00);
    b.add("nop", 0, 0x01);
    b.add("block", 0, 0x02, Imm::Block);
    b.add("loop", 0, 0x03, Imm::Block);
    b.add("if", 0, 0x04, Imm::Block);
    b.add("throw", 0, 0x08, Imm::Tag);
    b.add("throw_ref", 0, 0x0A);
    b.add("br", 0, 0x0C, Imm::Label);
    b.add("br_if", 0, 0x0D, Imm::Label);
    b.add("br_table", 0, 0x0E, Imm::BrTable);
    b.add("return", 0, 0x0F);
    b.add("call", 0, 0x10, Imm::Func);
    b.add("call_indirect", 0, 0x11, Imm::CallIndirect);
    b.add("return_call", 0, 0x12, Imm::Func);
    b.add("return_call_indirect", 0, 0x13, Imm::CallIndirect);
    b.add("call_ref", 0, 0x14, Imm::Type);
    b.add("return_call_ref", 0, 0x15, Imm::Type);
    b.add("drop", 0, 0x1A);
    b.add("select", 0, 0x1B, Imm::Select);
    b.add("try_table", 0, 0x1F, Imm::Block);
    // Legacy exception handling (the suite's legacy/ scripts): try with
    // catch/catch_all/delegate is handled structurally like a block.
    b.add("try", 0, 0x06, Imm::Block);
    b.add("rethrow", 0, 0x09, Imm::Label);
    b.add("local.get", 0, 0x20, Imm::Local);
    b.add("local.set", 0, 0x21, Imm::Local);
    b.add("local.tee", 0, 0x22, Imm::Local);
    b.add("global.get", 0, 0x23, Imm::Global);
    b.add("global.set", 0, 0x24, Imm::Global);
    b.add("table.get", 0, 0x25, Imm::Table);
    b.add("table.set", 0, 0x26, Imm::Table);

    // Memory.
    const std::pair<std::string_view, std::uint8_t> mem[] = {
        { "i32.load", 2 },
        { "i64.load", 3 },
        { "f32.load", 2 },
        { "f64.load", 3 },
        { "i32.load8_s", 0 },
        { "i32.load8_u", 0 },
        { "i32.load16_s", 1 },
        { "i32.load16_u", 1 },
        { "i64.load8_s", 0 },
        { "i64.load8_u", 0 },
        { "i64.load16_s", 1 },
        { "i64.load16_u", 1 },
        { "i64.load32_s", 2 },
        { "i64.load32_u", 2 },
        { "i32.store", 2 },
        { "i64.store", 3 },
        { "f32.store", 2 },
        { "f64.store", 3 },
        { "i32.store8", 0 },
        { "i32.store16", 1 },
        { "i64.store8", 0 },
        { "i64.store16", 1 },
        { "i64.store32", 2 },
    };
    std::uint32_t c = 0x28;
    for (auto& [n, a] : mem)
        b.add(n, 0, c++, Imm::MemArg, a);
    b.add("memory.size", 0, 0x3F, Imm::Mem);
    b.add("memory.grow", 0, 0x40, Imm::Mem);

    b.add("i32.const", 0, 0x41, Imm::I32);
    b.add("i64.const", 0, 0x42, Imm::I64);
    b.add("f32.const", 0, 0x43, Imm::F32);
    b.add("f64.const", 0, 0x44, Imm::F64);

    // Numeric.
    b.seq(0, 0x45, { "i32.eqz", "i32.eq", "i32.ne", "i32.lt_s", "i32.lt_u", "i32.gt_s", "i32.gt_u", "i32.le_s", "i32.le_u", "i32.ge_s", "i32.ge_u" });
    b.seq(0, 0x50, { "i64.eqz", "i64.eq", "i64.ne", "i64.lt_s", "i64.lt_u", "i64.gt_s", "i64.gt_u", "i64.le_s", "i64.le_u", "i64.ge_s", "i64.ge_u" });
    b.seq(0, 0x5B, { "f32.eq", "f32.ne", "f32.lt", "f32.gt", "f32.le", "f32.ge" });
    b.seq(0, 0x61, { "f64.eq", "f64.ne", "f64.lt", "f64.gt", "f64.le", "f64.ge" });
    b.seq(0, 0x67, { "i32.clz", "i32.ctz", "i32.popcnt", "i32.add", "i32.sub", "i32.mul", "i32.div_s", "i32.div_u", "i32.rem_s", "i32.rem_u", "i32.and", "i32.or", "i32.xor", "i32.shl", "i32.shr_s", "i32.shr_u", "i32.rotl", "i32.rotr" });
    b.seq(0, 0x79, { "i64.clz", "i64.ctz", "i64.popcnt", "i64.add", "i64.sub", "i64.mul", "i64.div_s", "i64.div_u", "i64.rem_s", "i64.rem_u", "i64.and", "i64.or", "i64.xor", "i64.shl", "i64.shr_s", "i64.shr_u", "i64.rotl", "i64.rotr" });
    b.seq(0, 0x8B, { "f32.abs", "f32.neg", "f32.ceil", "f32.floor", "f32.trunc", "f32.nearest", "f32.sqrt", "f32.add", "f32.sub", "f32.mul", "f32.div", "f32.min", "f32.max", "f32.copysign" });
    b.seq(0, 0x99, { "f64.abs", "f64.neg", "f64.ceil", "f64.floor", "f64.trunc", "f64.nearest", "f64.sqrt", "f64.add", "f64.sub", "f64.mul", "f64.div", "f64.min", "f64.max", "f64.copysign" });
    b.seq(0, 0xA7, { "i32.wrap_i64", "i32.trunc_f32_s", "i32.trunc_f32_u", "i32.trunc_f64_s", "i32.trunc_f64_u", "i64.extend_i32_s", "i64.extend_i32_u", "i64.trunc_f32_s", "i64.trunc_f32_u", "i64.trunc_f64_s", "i64.trunc_f64_u", "f32.convert_i32_s", "f32.convert_i32_u", "f32.convert_i64_s", "f32.convert_i64_u", "f32.demote_f64", "f64.convert_i32_s", "f64.convert_i32_u", "f64.convert_i64_s", "f64.convert_i64_u", "f64.promote_f32", "i32.reinterpret_f32", "i64.reinterpret_f64", "f32.reinterpret_i32", "f64.reinterpret_i64" });
    b.seq(0, 0xC0, { "i32.extend8_s", "i32.extend16_s", "i64.extend8_s", "i64.extend16_s", "i64.extend32_s" });

    // References.
    b.add("ref.null", 0, 0xD0, Imm::RefNull);
    b.add("ref.is_null", 0, 0xD1);
    b.add("ref.func", 0, 0xD2, Imm::Func);
    b.add("ref.eq", 0, 0xD3);
    b.add("ref.as_non_null", 0, 0xD4);
    b.add("br_on_null", 0, 0xD5, Imm::Label);
    b.add("br_on_non_null", 0, 0xD6, Imm::Label);

    // GC (0xFB).
    b.add("struct.new", 0xFB, 0, Imm::Type);
    b.add("struct.new_default", 0xFB, 1, Imm::Type);
    b.add("struct.get", 0xFB, 2, Imm::TypeField);
    b.add("struct.get_s", 0xFB, 3, Imm::TypeField);
    b.add("struct.get_u", 0xFB, 4, Imm::TypeField);
    b.add("struct.set", 0xFB, 5, Imm::TypeField);
    b.add("array.new", 0xFB, 6, Imm::Type);
    b.add("array.new_default", 0xFB, 7, Imm::Type);
    b.add("array.new_fixed", 0xFB, 8, Imm::ArrayNewFixed);
    b.add("array.new_data", 0xFB, 9, Imm::TypeData);
    b.add("array.new_elem", 0xFB, 10, Imm::TypeElem);
    b.add("array.get", 0xFB, 11, Imm::Type);
    b.add("array.get_s", 0xFB, 12, Imm::Type);
    b.add("array.get_u", 0xFB, 13, Imm::Type);
    b.add("array.set", 0xFB, 14, Imm::Type);
    b.add("array.len", 0xFB, 15);
    b.add("array.fill", 0xFB, 16, Imm::Type);
    b.add("array.copy", 0xFB, 17, Imm::TypeType);
    b.add("array.init_data", 0xFB, 18, Imm::TypeData);
    b.add("array.init_elem", 0xFB, 19, Imm::TypeElem);
    b.add("ref.test", 0xFB, 20, Imm::RefTest); // 21 when nullable
    b.add("ref.cast", 0xFB, 22, Imm::RefTest); // 23 when nullable
    b.add("br_on_cast", 0xFB, 24, Imm::BrOnCast);
    b.add("br_on_cast_fail", 0xFB, 25, Imm::BrOnCast);
    b.add("any.convert_extern", 0xFB, 26);
    b.add("extern.convert_any", 0xFB, 27);
    b.add("ref.i31", 0xFB, 28);
    b.add("i31.get_s", 0xFB, 29);
    b.add("i31.get_u", 0xFB, 30);

    // 0xFC.
    b.seq(0xFC, 0, { "i32.trunc_sat_f32_s", "i32.trunc_sat_f32_u", "i32.trunc_sat_f64_s", "i32.trunc_sat_f64_u", "i64.trunc_sat_f32_s", "i64.trunc_sat_f32_u", "i64.trunc_sat_f64_s", "i64.trunc_sat_f64_u" });
    b.add("memory.init", 0xFC, 8, Imm::MemInit);
    b.add("data.drop", 0xFC, 9, Imm::Data);
    b.add("memory.copy", 0xFC, 10, Imm::MemMem);
    b.add("memory.fill", 0xFC, 11, Imm::Mem);
    b.add("table.init", 0xFC, 12, Imm::TableInit);
    b.add("elem.drop", 0xFC, 13, Imm::Elem);
    b.add("table.copy", 0xFC, 14, Imm::TableTable);
    b.add("table.grow", 0xFC, 15, Imm::Table);
    b.add("table.size", 0xFC, 16, Imm::Table);
    b.add("table.fill", 0xFC, 17, Imm::Table);
    // Wide arithmetic.
    b.seq(0xFC, 19, { "i64.add128", "i64.sub128", "i64.mul_wide_s", "i64.mul_wide_u" });

    // SIMD (0xFD).
    const std::pair<std::string_view, std::uint8_t> vmem[] = {
        { "v128.load", 4 },
        { "v128.load8x8_s", 3 },
        { "v128.load8x8_u", 3 },
        { "v128.load16x4_s", 3 },
        { "v128.load16x4_u", 3 },
        { "v128.load32x2_s", 3 },
        { "v128.load32x2_u", 3 },
        { "v128.load8_splat", 0 },
        { "v128.load16_splat", 1 },
        { "v128.load32_splat", 2 },
        { "v128.load64_splat", 3 },
        { "v128.store", 4 },
    };
    c = 0;
    for (auto& [n, a] : vmem)
        b.add(n, 0xFD, c++, Imm::MemArg, a);
    b.add("v128.const", 0xFD, 0x0C, Imm::V128);
    b.add("i8x16.shuffle", 0xFD, 0x0D, Imm::Shuffle);
    b.seq(0xFD, 0x0E, { "i8x16.swizzle", "i8x16.splat", "i16x8.splat", "i32x4.splat", "i64x2.splat", "f32x4.splat", "f64x2.splat" });
    const std::string_view lanes[] = {
        "i8x16.extract_lane_s",
        "i8x16.extract_lane_u",
        "i8x16.replace_lane",
        "i16x8.extract_lane_s",
        "i16x8.extract_lane_u",
        "i16x8.replace_lane",
        "i32x4.extract_lane",
        "i32x4.replace_lane",
        "i64x2.extract_lane",
        "i64x2.replace_lane",
        "f32x4.extract_lane",
        "f32x4.replace_lane",
        "f64x2.extract_lane",
        "f64x2.replace_lane",
    };
    c = 0x15;
    for (auto n : lanes)
        b.add(n, 0xFD, c++, Imm::Lane);
    b.seq(0xFD, 0x23, { "i8x16.eq", "i8x16.ne", "i8x16.lt_s", "i8x16.lt_u", "i8x16.gt_s", "i8x16.gt_u", "i8x16.le_s", "i8x16.le_u", "i8x16.ge_s", "i8x16.ge_u" });
    b.seq(0xFD, 0x2D, { "i16x8.eq", "i16x8.ne", "i16x8.lt_s", "i16x8.lt_u", "i16x8.gt_s", "i16x8.gt_u", "i16x8.le_s", "i16x8.le_u", "i16x8.ge_s", "i16x8.ge_u" });
    b.seq(0xFD, 0x37, { "i32x4.eq", "i32x4.ne", "i32x4.lt_s", "i32x4.lt_u", "i32x4.gt_s", "i32x4.gt_u", "i32x4.le_s", "i32x4.le_u", "i32x4.ge_s", "i32x4.ge_u" });
    b.seq(0xFD, 0x41, { "f32x4.eq", "f32x4.ne", "f32x4.lt", "f32x4.gt", "f32x4.le", "f32x4.ge" });
    b.seq(0xFD, 0x47, { "f64x2.eq", "f64x2.ne", "f64x2.lt", "f64x2.gt", "f64x2.le", "f64x2.ge" });
    b.seq(0xFD, 0x4D, { "v128.not", "v128.and", "v128.andnot", "v128.or", "v128.xor", "v128.bitselect", "v128.any_true" });
    const std::pair<std::string_view, std::uint8_t> lane_mem[] = {
        { "v128.load8_lane", 0 },
        { "v128.load16_lane", 1 },
        { "v128.load32_lane", 2 },
        { "v128.load64_lane", 3 },
        { "v128.store8_lane", 0 },
        { "v128.store16_lane", 1 },
        { "v128.store32_lane", 2 },
        { "v128.store64_lane", 3 },
    };
    c = 0x54;
    for (auto& [n, a] : lane_mem)
        b.add(n, 0xFD, c++, Imm::MemArgLane, a);
    b.add("v128.load32_zero", 0xFD, 0x5C, Imm::MemArg, 2);
    b.add("v128.load64_zero", 0xFD, 0x5D, Imm::MemArg, 3);
    b.seq(0xFD, 0x5E, { "f32x4.demote_f64x2_zero", "f64x2.promote_low_f32x4", "i8x16.abs", "i8x16.neg", "i8x16.popcnt", "i8x16.all_true", "i8x16.bitmask", "i8x16.narrow_i16x8_s", "i8x16.narrow_i16x8_u", "f32x4.ceil", "f32x4.floor", "f32x4.trunc", "f32x4.nearest", "i8x16.shl", "i8x16.shr_s", "i8x16.shr_u", "i8x16.add", "i8x16.add_sat_s", "i8x16.add_sat_u", "i8x16.sub", "i8x16.sub_sat_s", "i8x16.sub_sat_u", "f64x2.ceil", "f64x2.floor", "i8x16.min_s", "i8x16.min_u", "i8x16.max_s", "i8x16.max_u", "f64x2.trunc", "i8x16.avgr_u", "i16x8.extadd_pairwise_i8x16_s", "i16x8.extadd_pairwise_i8x16_u", "i32x4.extadd_pairwise_i16x8_s", "i32x4.extadd_pairwise_i16x8_u", "i16x8.abs", "i16x8.neg", "i16x8.q15mulr_sat_s", "i16x8.all_true", "i16x8.bitmask", "i16x8.narrow_i32x4_s", "i16x8.narrow_i32x4_u", "i16x8.extend_low_i8x16_s", "i16x8.extend_high_i8x16_s", "i16x8.extend_low_i8x16_u", "i16x8.extend_high_i8x16_u", "i16x8.shl", "i16x8.shr_s", "i16x8.shr_u", "i16x8.add", "i16x8.add_sat_s", "i16x8.add_sat_u", "i16x8.sub", "i16x8.sub_sat_s", "i16x8.sub_sat_u", "f64x2.nearest", "i16x8.mul", "i16x8.min_s", "i16x8.min_u", "i16x8.max_s", "i16x8.max_u" });
    // 0x9A is unassigned.
    b.seq(0xFD, 0x9B, { "i16x8.avgr_u", "i16x8.extmul_low_i8x16_s", "i16x8.extmul_high_i8x16_s", "i16x8.extmul_low_i8x16_u", "i16x8.extmul_high_i8x16_u", "i32x4.abs", "i32x4.neg" });
    b.seq(0xFD, 0xA3, { "i32x4.all_true", "i32x4.bitmask" });
    b.seq(0xFD, 0xA7, { "i32x4.extend_low_i16x8_s", "i32x4.extend_high_i16x8_s", "i32x4.extend_low_i16x8_u", "i32x4.extend_high_i16x8_u", "i32x4.shl", "i32x4.shr_s", "i32x4.shr_u", "i32x4.add" });
    b.add("i32x4.sub", 0xFD, 0xB1);
    b.seq(0xFD, 0xB5, { "i32x4.mul", "i32x4.min_s", "i32x4.min_u", "i32x4.max_s", "i32x4.max_u", "i32x4.dot_i16x8_s" });
    b.seq(0xFD, 0xBC, { "i32x4.extmul_low_i16x8_s", "i32x4.extmul_high_i16x8_s", "i32x4.extmul_low_i16x8_u", "i32x4.extmul_high_i16x8_u", "i64x2.abs", "i64x2.neg" });
    b.seq(0xFD, 0xC3, { "i64x2.all_true", "i64x2.bitmask" });
    b.seq(0xFD, 0xC7, { "i64x2.extend_low_i32x4_s", "i64x2.extend_high_i32x4_s", "i64x2.extend_low_i32x4_u", "i64x2.extend_high_i32x4_u", "i64x2.shl", "i64x2.shr_s", "i64x2.shr_u", "i64x2.add" });
    b.add("i64x2.sub", 0xFD, 0xD1);
    b.seq(0xFD, 0xD5, { "i64x2.mul", "i64x2.eq", "i64x2.ne", "i64x2.lt_s", "i64x2.gt_s", "i64x2.le_s", "i64x2.ge_s", "i64x2.extmul_low_i32x4_s", "i64x2.extmul_high_i32x4_s", "i64x2.extmul_low_i32x4_u", "i64x2.extmul_high_i32x4_u", "f32x4.abs", "f32x4.neg" });
    b.seq(0xFD, 0xE3, { "f32x4.sqrt", "f32x4.add", "f32x4.sub", "f32x4.mul", "f32x4.div", "f32x4.min", "f32x4.max", "f32x4.pmin", "f32x4.pmax", "f64x2.abs", "f64x2.neg" });
    b.seq(0xFD, 0xEF, { "f64x2.sqrt", "f64x2.add", "f64x2.sub", "f64x2.mul", "f64x2.div", "f64x2.min", "f64x2.max", "f64x2.pmin", "f64x2.pmax", "i32x4.trunc_sat_f32x4_s", "i32x4.trunc_sat_f32x4_u", "f32x4.convert_i32x4_s", "f32x4.convert_i32x4_u", "i32x4.trunc_sat_f64x2_s_zero", "i32x4.trunc_sat_f64x2_u_zero", "f64x2.convert_low_i32x4_s", "f64x2.convert_low_i32x4_u" });
    // Relaxed SIMD.
    b.seq(0xFD, 0x100, { "i8x16.relaxed_swizzle", "i32x4.relaxed_trunc_f32x4_s", "i32x4.relaxed_trunc_f32x4_u", "i32x4.relaxed_trunc_f64x2_s_zero", "i32x4.relaxed_trunc_f64x2_u_zero", "f32x4.relaxed_madd", "f32x4.relaxed_nmadd", "f64x2.relaxed_madd", "f64x2.relaxed_nmadd", "i8x16.relaxed_laneselect", "i16x8.relaxed_laneselect", "i32x4.relaxed_laneselect", "i64x2.relaxed_laneselect", "f32x4.relaxed_min", "f32x4.relaxed_max", "f64x2.relaxed_min", "f64x2.relaxed_max", "i16x8.relaxed_q15mulr_s", "i16x8.relaxed_dot_i8x16_i7x16_s", "i32x4.relaxed_dot_i8x16_i7x16_add_s" });

    // Threads (0xFE).
    b.add("memory.atomic.notify", 0xFE, 0x00, Imm::MemArg, 2);
    b.add("memory.atomic.wait32", 0xFE, 0x01, Imm::MemArg, 2);
    b.add("memory.atomic.wait64", 0xFE, 0x02, Imm::MemArg, 3);
    b.add("atomic.fence", 0xFE, 0x03, Imm::Fence);
    const std::pair<std::string_view, std::uint8_t> atomics[] = {
        { "i32.atomic.load", 2 },
        { "i64.atomic.load", 3 },
        { "i32.atomic.load8_u", 0 },
        { "i32.atomic.load16_u", 1 },
        { "i64.atomic.load8_u", 0 },
        { "i64.atomic.load16_u", 1 },
        { "i64.atomic.load32_u", 2 },
        { "i32.atomic.store", 2 },
        { "i64.atomic.store", 3 },
        { "i32.atomic.store8", 0 },
        { "i32.atomic.store16", 1 },
        { "i64.atomic.store8", 0 },
        { "i64.atomic.store16", 1 },
        { "i64.atomic.store32", 2 },
    };
    c = 0x10;
    for (auto& [n, a] : atomics)
        b.add(n, 0xFE, c++, Imm::MemArg, a);
    static const char* const rmw_ops[] = { "add", "sub", "and", "or", "xor", "xchg", "cmpxchg" };
    static std::deque<std::string> rmw_names; // owns the composed mnemonics; a deque keeps them in place
    for (const char* op : rmw_ops) {
        const std::pair<std::string, std::uint8_t> forms[] = {
            { std::string("i32.atomic.rmw.") + op, 2 },
            { std::string("i64.atomic.rmw.") + op, 3 },
            { std::string("i32.atomic.rmw8.") + op + "_u", 0 },
            { std::string("i32.atomic.rmw16.") + op + "_u", 1 },
            { std::string("i64.atomic.rmw8.") + op + "_u", 0 },
            { std::string("i64.atomic.rmw16.") + op + "_u", 1 },
            { std::string("i64.atomic.rmw32.") + op + "_u", 2 },
        };
        for (auto& [n, a] : forms) {
            rmw_names.push_back(n);
            b.add(rmw_names.back(), 0xFE, c++, Imm::MemArg, a);
        }
    }
    return b;
}

} // namespace

const OpInfo* find_op(std::string_view name)
{
    static const Builder table = build();
    auto it = table.map.find(name);
    return it == table.map.end() ? nullptr : &it->second;
}

} // namespace sashfold::wast::detail
