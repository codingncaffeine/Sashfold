// The vector instructions (§4.4.3 and the numerics of §4.3 lane by lane),
// in portable C++ over 16-byte values. Relaxed SIMD takes one of the
// results its specification allows, the same on every machine: swizzle as
// i8x16.swizzle, truncation as the saturating one, madd fused (one
// rounding, as x86's FMA and ARM's FMLA give), laneselect as bitselect,
// min/max as the deterministic min/max, the dot products with the second
// operand's lanes read as signed.

#include "wasm/Machine.h"

#include "wasm/Code.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>

namespace sashfold::wasm {

namespace {

struct V {
    std::uint8_t b[16];
};

template<typename T>
T get(V const& v, int i)
{
    T x;
    std::memcpy(&x, v.b + i * sizeof(T), sizeof(T));
    return x;
}

template<typename T>
void put(V& v, int i, T x)
{
    std::memcpy(v.b + i * sizeof(T), &x, sizeof(T));
}

template<typename T>
constexpr int lanes()
{
    return 16 / static_cast<int>(sizeof(T));
}

V pop(std::uint64_t*& sp)
{
    V v;
    sp -= 2;
    std::memcpy(v.b, sp, 16);
    return v;
}

void push(std::uint64_t*& sp, V const& v)
{
    std::memcpy(sp, v.b, 16);
    sp += 2;
}

template<typename T, typename F>
V map1(V const& a, F f)
{
    V r;
    for (int i = 0; i < lanes<T>(); ++i)
        put<T>(r, i, static_cast<T>(f(get<T>(a, i))));
    return r;
}

template<typename T, typename F>
V map2(V const& a, V const& b, F f)
{
    V r;
    for (int i = 0; i < lanes<T>(); ++i)
        put<T>(r, i, static_cast<T>(f(get<T>(a, i), get<T>(b, i))));
    return r;
}

// A comparison: all ones or all zeros per lane.
template<typename T, typename F>
V cmp(V const& a, V const& b, F f)
{
    using U = std::make_unsigned_t<std::conditional_t<std::is_floating_point_v<T>, std::conditional_t<sizeof(T) == 4, std::int32_t, std::int64_t>, T>>;
    V r;
    for (int i = 0; i < lanes<T>(); ++i)
        put<U>(r, i, f(get<T>(a, i), get<T>(b, i)) ? static_cast<U>(~U { 0 }) : U { 0 });
    return r;
}

template<typename T>
T sat(std::int64_t v)
{
    return static_cast<T>(std::clamp<std::int64_t>(v, std::numeric_limits<T>::min(), std::numeric_limits<T>::max()));
}

template<typename F>
F fmin_wasm(F a, F b)
{
    if (std::isnan(a) || std::isnan(b))
        return a + b;
    if (a == 0 && b == 0)
        return std::signbit(a) ? a : b;
    return a < b ? a : b;
}

template<typename F>
F fmax_wasm(F a, F b)
{
    if (std::isnan(a) || std::isnan(b))
        return a + b;
    if (a == 0 && b == 0)
        return std::signbit(a) ? b : a;
    return a > b ? a : b;
}

template<typename I, typename F>
I trunc_sat_lane(F x)
{
    if (std::isnan(x))
        return 0;
    F const t = std::trunc(x);
    F high;
    if constexpr (std::is_signed_v<I>)
        high = -static_cast<F>(std::numeric_limits<I>::min());
    else
        high = static_cast<F>(std::numeric_limits<I>::max() / 2 + 1) * 2;
    if (t >= high)
        return std::numeric_limits<I>::max();
    if constexpr (std::is_signed_v<I>) {
        if (t < static_cast<F>(std::numeric_limits<I>::min()))
            return std::numeric_limits<I>::min();
    } else if (t <= F(-1) || t < 0) {
        return 0;
    }
    return static_cast<I>(t);
}

// Narrow / extend / extmul / extadd: lanes of a wider or narrower type.
template<typename Wide, typename Narrow>
V narrow(V const& a, V const& b)
{
    V r;
    constexpr int n = lanes<Wide>();
    for (int i = 0; i < n; ++i) {
        put<Narrow>(r, i, sat<Narrow>(get<std::make_signed_t<Wide>>(a, i)));
        put<Narrow>(r, i + n, sat<Narrow>(get<std::make_signed_t<Wide>>(b, i)));
    }
    return r;
}

template<typename Wide, typename Narrow>
V extend(V const& a, bool high)
{
    V r;
    constexpr int n = lanes<Wide>();
    for (int i = 0; i < n; ++i)
        put<Wide>(r, i, static_cast<Wide>(get<Narrow>(a, i + (high ? n : 0))));
    return r;
}

template<typename Wide, typename Narrow>
V extmul(V const& a, V const& b, bool high)
{
    V r;
    constexpr int n = lanes<Wide>();
    for (int i = 0; i < n; ++i) {
        Wide const x = static_cast<Wide>(get<Narrow>(a, i + (high ? n : 0)));
        Wide const y = static_cast<Wide>(get<Narrow>(b, i + (high ? n : 0)));
        put<Wide>(r, i, static_cast<Wide>(x * y));
    }
    return r;
}

template<typename Wide, typename Narrow>
V extadd(V const& a)
{
    V r;
    constexpr int n = lanes<Wide>();
    for (int i = 0; i < n; ++i)
        put<Wide>(r, i, static_cast<Wide>(static_cast<Wide>(get<Narrow>(a, 2 * i)) + static_cast<Wide>(get<Narrow>(a, 2 * i + 1))));
    return r;
}

template<typename T>
std::uint32_t bitmask(V const& a)
{
    std::uint32_t m = 0;
    for (int i = 0; i < lanes<T>(); ++i) {
        if (get<std::make_signed_t<T>>(a, i) < 0)
            m |= 1u << i;
    }
    return m;
}

template<typename T>
std::uint32_t all_true(V const& a)
{
    for (int i = 0; i < lanes<T>(); ++i) {
        if (get<T>(a, i) == 0)
            return 0;
    }
    return 1;
}

template<typename T>
V shift(V const& a, std::uint32_t s, int kind) // 0 shl, 1 shr_s, 2 shr_u
{
    constexpr std::uint32_t bits = sizeof(T) * 8;
    s &= bits - 1;
    using S = std::make_signed_t<T>;
    using U = std::make_unsigned_t<T>;
    V r;
    for (int i = 0; i < lanes<T>(); ++i) {
        U const x = get<U>(a, i);
        U v;
        if (kind == 0)
            v = static_cast<U>(x << s);
        else if (kind == 1)
            v = static_cast<U>(static_cast<S>(x) >> s);
        else
            v = static_cast<U>(x >> s);
        put<U>(r, i, v);
    }
    return r;
}

template<typename T>
V splat(T x)
{
    V r;
    for (int i = 0; i < lanes<T>(); ++i)
        put<T>(r, i, x);
    return r;
}

std::uint8_t* address(MemoryInstance* m, std::uint64_t a, std::uint64_t offset, std::uint64_t size)
{
    std::uint64_t const length = m->byte_length();
    if (a > length || offset > length - a || size > length - a - offset)
        return nullptr;
    return m->data() + a + offset;
}

float f32_of(std::uint64_t s) { return std::bit_cast<float>(static_cast<std::uint32_t>(s)); }
double f64_of(std::uint64_t s) { return std::bit_cast<double>(s); }

template<typename T>
std::int64_t q15(T a, T b)
{
    return (std::int64_t { a } * b + 0x4000) >> 15;
}

} // namespace

bool execute_simd(Op op, std::uint32_t const*& pc, std::uint64_t*& sp, Instance* inst, Trap& trap)
{
    using i8 = std::int8_t;
    using u8 = std::uint8_t;
    using i16 = std::int16_t;
    using u16 = std::uint16_t;
    using i32 = std::int32_t;
    using u32 = std::uint32_t;
    using i64 = std::int64_t;
    using u64 = std::uint64_t;

    auto memarg = [&](MemoryInstance*& m, u64& offset) {
        m = inst->memories[pc[0]];
        offset = pc[1] | (u64 { pc[2] } << 32);
        pc += 3;
    };

    switch (op) {
    // --- Memory ---
    case Op::V128Load:
    case Op::V128Load8X8S:
    case Op::V128Load8X8U:
    case Op::V128Load16X4S:
    case Op::V128Load16X4U:
    case Op::V128Load32X2S:
    case Op::V128Load32X2U:
    case Op::V128Load8Splat:
    case Op::V128Load16Splat:
    case Op::V128Load32Splat:
    case Op::V128Load64Splat:
    case Op::V128Load32Zero:
    case Op::V128Load64Zero: {
        MemoryInstance* m = nullptr;
        u64 offset = 0;
        memarg(m, offset);
        u64 size = 16;
        switch (op) {
        case Op::V128Load8Splat:
            size = 1;
            break;
        case Op::V128Load16Splat:
            size = 2;
            break;
        case Op::V128Load32Splat:
        case Op::V128Load32Zero:
            size = 4;
            break;
        case Op::V128Load64Splat:
        case Op::V128Load64Zero:
        case Op::V128Load8X8S:
        case Op::V128Load8X8U:
        case Op::V128Load16X4S:
        case Op::V128Load16X4U:
        case Op::V128Load32X2S:
        case Op::V128Load32X2U:
            size = 8;
            break;
        default:
            break;
        }
        u8 const* p = address(m, sp[-1], offset, size);
        if (p == nullptr) {
            trap = Trap::MemoryOutOfBounds;
            return false;
        }
        V src {};
        std::memcpy(src.b, p, static_cast<std::size_t>(size));
        V r {};
        switch (op) {
        case Op::V128Load:
        case Op::V128Load32Zero:
        case Op::V128Load64Zero:
            r = src;
            break;
        case Op::V128Load8X8S:
            r = extend<i16, i8>(src, false);
            break;
        case Op::V128Load8X8U:
            r = extend<u16, u8>(src, false);
            break;
        case Op::V128Load16X4S:
            r = extend<i32, i16>(src, false);
            break;
        case Op::V128Load16X4U:
            r = extend<u32, u16>(src, false);
            break;
        case Op::V128Load32X2S:
            r = extend<i64, i32>(src, false);
            break;
        case Op::V128Load32X2U:
            r = extend<u64, u32>(src, false);
            break;
        case Op::V128Load8Splat:
            r = splat<u8>(get<u8>(src, 0));
            break;
        case Op::V128Load16Splat:
            r = splat<u16>(get<u16>(src, 0));
            break;
        case Op::V128Load32Splat:
            r = splat<u32>(get<u32>(src, 0));
            break;
        case Op::V128Load64Splat:
            r = splat<u64>(get<u64>(src, 0));
            break;
        default:
            break;
        }
        --sp;
        push(sp, r);
        return true;
    }
    case Op::V128Store: {
        MemoryInstance* m = nullptr;
        u64 offset = 0;
        memarg(m, offset);
        V const v = pop(sp);
        u8* p = address(m, sp[-1], offset, 16);
        if (p == nullptr) {
            trap = Trap::MemoryOutOfBounds;
            return false;
        }
        std::memcpy(p, v.b, 16);
        --sp;
        return true;
    }
    case Op::V128Load8Lane:
    case Op::V128Load16Lane:
    case Op::V128Load32Lane:
    case Op::V128Load64Lane:
    case Op::V128Store8Lane:
    case Op::V128Store16Lane:
    case Op::V128Store32Lane:
    case Op::V128Store64Lane: {
        MemoryInstance* m = nullptr;
        u64 offset = 0;
        memarg(m, offset);
        u32 const lane = pc[0];
        pc += 1;
        u64 size = 1;
        switch (op) {
        case Op::V128Load16Lane:
        case Op::V128Store16Lane:
            size = 2;
            break;
        case Op::V128Load32Lane:
        case Op::V128Store32Lane:
            size = 4;
            break;
        case Op::V128Load64Lane:
        case Op::V128Store64Lane:
            size = 8;
            break;
        default:
            break;
        }
        V v = pop(sp);
        u8* p = address(m, sp[-1], offset, size);
        if (p == nullptr) {
            trap = Trap::MemoryOutOfBounds;
            return false;
        }
        bool const is_store = op >= Op::V128Store8Lane && op <= Op::V128Store64Lane;
        if (is_store) {
            std::memcpy(p, v.b + lane * size, static_cast<std::size_t>(size));
            --sp;
        } else {
            std::memcpy(v.b + lane * size, p, static_cast<std::size_t>(size));
            --sp;
            push(sp, v);
        }
        return true;
    }
    case Op::V128Const: {
        V v;
        std::memcpy(v.b, pc, 16);
        pc += 4;
        push(sp, v);
        return true;
    }
    case Op::I8X16Shuffle: {
        u8 idx[16];
        std::memcpy(idx, pc, 16);
        pc += 4;
        V const b = pop(sp);
        V const a = pop(sp);
        V r;
        for (int i = 0; i < 16; ++i)
            r.b[i] = idx[i] < 16 ? a.b[idx[i]] : b.b[idx[i] - 16];
        push(sp, r);
        return true;
    }
    case Op::I8X16Swizzle:
    case Op::I8X16RelaxedSwizzle: {
        V const s = pop(sp);
        V const a = pop(sp);
        V r;
        for (int i = 0; i < 16; ++i)
            r.b[i] = s.b[i] < 16 ? a.b[s.b[i]] : 0;
        push(sp, r);
        return true;
    }
    case Op::I8X16Splat: {
        u8 const x = static_cast<u8>(*--sp);
        push(sp, splat<u8>(x));
        return true;
    }
    default:
        break;
    }

    // Splats and lanes need the scalar first.
    switch (op) {
    case Op::I16X8Splat: {
        u16 const x = static_cast<u16>(*--sp);
        push(sp, splat<u16>(x));
        return true;
    }
    case Op::I32X4Splat:
    case Op::F32X4Splat: {
        u32 const x = static_cast<u32>(*--sp);
        push(sp, splat<u32>(x));
        return true;
    }
    case Op::I64X2Splat:
    case Op::F64X2Splat: {
        u64 const x = *--sp;
        push(sp, splat<u64>(x));
        return true;
    }
    case Op::I8X16ExtractLaneS:
    case Op::I8X16ExtractLaneU:
    case Op::I16X8ExtractLaneS:
    case Op::I16X8ExtractLaneU:
    case Op::I32X4ExtractLane:
    case Op::I64X2ExtractLane:
    case Op::F32X4ExtractLane:
    case Op::F64X2ExtractLane: {
        int const lane = static_cast<int>(pc[0]);
        pc += 1;
        V const v = pop(sp);
        u64 out = 0;
        switch (op) {
        case Op::I8X16ExtractLaneS:
            out = static_cast<u32>(static_cast<i32>(get<i8>(v, lane)));
            break;
        case Op::I8X16ExtractLaneU:
            out = get<u8>(v, lane);
            break;
        case Op::I16X8ExtractLaneS:
            out = static_cast<u32>(static_cast<i32>(get<i16>(v, lane)));
            break;
        case Op::I16X8ExtractLaneU:
            out = get<u16>(v, lane);
            break;
        case Op::I32X4ExtractLane:
        case Op::F32X4ExtractLane:
            out = get<u32>(v, lane);
            break;
        default:
            out = get<u64>(v, lane);
            break;
        }
        *sp++ = out;
        return true;
    }
    case Op::I8X16ReplaceLane:
    case Op::I16X8ReplaceLane:
    case Op::I32X4ReplaceLane:
    case Op::I64X2ReplaceLane:
    case Op::F32X4ReplaceLane:
    case Op::F64X2ReplaceLane: {
        int const lane = static_cast<int>(pc[0]);
        pc += 1;
        u64 const x = *--sp;
        V v = pop(sp);
        switch (op) {
        case Op::I8X16ReplaceLane:
            put<u8>(v, lane, static_cast<u8>(x));
            break;
        case Op::I16X8ReplaceLane:
            put<u16>(v, lane, static_cast<u16>(x));
            break;
        case Op::I32X4ReplaceLane:
        case Op::F32X4ReplaceLane:
            put<u32>(v, lane, static_cast<u32>(x));
            break;
        default:
            put<u64>(v, lane, x);
            break;
        }
        push(sp, v);
        return true;
    }
    // Tests and bitmasks: a vector in, an i32 out.
    case Op::V128AnyTrue: {
        V const v = pop(sp);
        *sp++ = (get<u64>(v, 0) | get<u64>(v, 1)) != 0 ? 1u : 0u;
        return true;
    }
    case Op::I8X16AllTrue:
        { V const v = pop(sp); *sp++ = all_true<u8>(v); }
        return true;
    case Op::I16X8AllTrue:
        { V const v = pop(sp); *sp++ = all_true<u16>(v); }
        return true;
    case Op::I32X4AllTrue:
        { V const v = pop(sp); *sp++ = all_true<u32>(v); }
        return true;
    case Op::I64X2AllTrue:
        { V const v = pop(sp); *sp++ = all_true<u64>(v); }
        return true;
    case Op::I8X16Bitmask:
        { V const v = pop(sp); *sp++ = bitmask<u8>(v); }
        return true;
    case Op::I16X8Bitmask:
        { V const v = pop(sp); *sp++ = bitmask<u16>(v); }
        return true;
    case Op::I32X4Bitmask:
        { V const v = pop(sp); *sp++ = bitmask<u32>(v); }
        return true;
    case Op::I64X2Bitmask:
        { V const v = pop(sp); *sp++ = bitmask<u64>(v); }
        return true;
    // Shifts: a vector and an i32.
    case Op::I8X16Shl:
    case Op::I8X16ShrS:
    case Op::I8X16ShrU:
    case Op::I16X8Shl:
    case Op::I16X8ShrS:
    case Op::I16X8ShrU:
    case Op::I32X4Shl:
    case Op::I32X4ShrS:
    case Op::I32X4ShrU:
    case Op::I64X2Shl:
    case Op::I64X2ShrS:
    case Op::I64X2ShrU: {
        u32 const s = static_cast<u32>(*--sp);
        V const a = pop(sp);
        V r;
        switch (op) {
        case Op::I8X16Shl:
            r = shift<u8>(a, s, 0);
            break;
        case Op::I8X16ShrS:
            r = shift<u8>(a, s, 1);
            break;
        case Op::I8X16ShrU:
            r = shift<u8>(a, s, 2);
            break;
        case Op::I16X8Shl:
            r = shift<u16>(a, s, 0);
            break;
        case Op::I16X8ShrS:
            r = shift<u16>(a, s, 1);
            break;
        case Op::I16X8ShrU:
            r = shift<u16>(a, s, 2);
            break;
        case Op::I32X4Shl:
            r = shift<u32>(a, s, 0);
            break;
        case Op::I32X4ShrS:
            r = shift<u32>(a, s, 1);
            break;
        case Op::I32X4ShrU:
            r = shift<u32>(a, s, 2);
            break;
        case Op::I64X2Shl:
            r = shift<u64>(a, s, 0);
            break;
        case Op::I64X2ShrS:
            r = shift<u64>(a, s, 1);
            break;
        default:
            r = shift<u64>(a, s, 2);
            break;
        }
        push(sp, r);
        return true;
    }
    default:
        break;
    }

    // Ternary.
    switch (op) {
    case Op::V128Bitselect:
    case Op::I8X16RelaxedLaneselect:
    case Op::I16X8RelaxedLaneselect:
    case Op::I32X4RelaxedLaneselect:
    case Op::I64X2RelaxedLaneselect: {
        V const c = pop(sp);
        V const b = pop(sp);
        V const a = pop(sp);
        V r;
        for (int i = 0; i < 16; ++i)
            r.b[i] = static_cast<u8>((a.b[i] & c.b[i]) | (b.b[i] & ~c.b[i]));
        push(sp, r);
        return true;
    }
    case Op::F32X4RelaxedMadd:
    case Op::F32X4RelaxedNmadd: {
        V const c = pop(sp);
        V const b = pop(sp);
        V const a = pop(sp);
        V r;
        float const sign = op == Op::F32X4RelaxedNmadd ? -1.0f : 1.0f;
        for (int i = 0; i < 4; ++i)
            put<float>(r, i, std::fma(sign * get<float>(a, i), get<float>(b, i), get<float>(c, i)));
        push(sp, r);
        return true;
    }
    case Op::F64X2RelaxedMadd:
    case Op::F64X2RelaxedNmadd: {
        V const c = pop(sp);
        V const b = pop(sp);
        V const a = pop(sp);
        V r;
        double const sign = op == Op::F64X2RelaxedNmadd ? -1.0 : 1.0;
        for (int i = 0; i < 2; ++i)
            put<double>(r, i, std::fma(sign * get<double>(a, i), get<double>(b, i), get<double>(c, i)));
        push(sp, r);
        return true;
    }
    case Op::I32X4RelaxedDotI8X16I7X16AddS: {
        V const c = pop(sp);
        V const b = pop(sp);
        V const a = pop(sp);
        V r;
        for (int i = 0; i < 4; ++i) {
            i32 sum = get<i32>(c, i);
            for (int k = 0; k < 4; ++k)
                sum = static_cast<i32>(static_cast<u32>(sum) + static_cast<u32>(i32 { get<i8>(a, 4 * i + k) } * get<i8>(b, 4 * i + k)));
            put<i32>(r, i, sum);
        }
        push(sp, r);
        return true;
    }
    default:
        break;
    }

    // Unary.
    {
        bool unary = true;
        V const a0 = [&] {
            V v;
            std::memcpy(v.b, sp - 2, 16);
            return v;
        }();
        V r {};
        switch (op) {
        case Op::V128Not:
            for (int i = 0; i < 16; ++i)
                r.b[i] = static_cast<u8>(~a0.b[i]);
            break;
        case Op::I8X16Abs:
            r = map1<u8>(a0, [](u8 x) { return static_cast<u8>(static_cast<i8>(x) < 0 ? -static_cast<i8>(x) : x); });
            break;
        case Op::I8X16Neg:
            r = map1<u8>(a0, [](u8 x) { return static_cast<u8>(0u - x); });
            break;
        case Op::I8X16Popcnt:
            r = map1<u8>(a0, [](u8 x) { return static_cast<u8>(std::popcount(x)); });
            break;
        case Op::I16X8Abs:
            r = map1<u16>(a0, [](u16 x) { return static_cast<u16>(static_cast<i16>(x) < 0 ? 0u - x : x); });
            break;
        case Op::I16X8Neg:
            r = map1<u16>(a0, [](u16 x) { return static_cast<u16>(0u - x); });
            break;
        case Op::I32X4Abs:
            r = map1<u32>(a0, [](u32 x) { return static_cast<i32>(x) < 0 ? 0u - x : x; });
            break;
        case Op::I32X4Neg:
            r = map1<u32>(a0, [](u32 x) { return 0u - x; });
            break;
        case Op::I64X2Abs:
            r = map1<u64>(a0, [](u64 x) { return static_cast<i64>(x) < 0 ? 0u - x : x; });
            break;
        case Op::I64X2Neg:
            r = map1<u64>(a0, [](u64 x) { return 0u - x; });
            break;
        case Op::F32X4Abs:
            r = map1<u32>(a0, [](u32 x) { return x & 0x7FFFFFFFu; });
            break;
        case Op::F32X4Neg:
            r = map1<u32>(a0, [](u32 x) { return x ^ 0x80000000u; });
            break;
        case Op::F64X2Abs:
            r = map1<u64>(a0, [](u64 x) { return x & 0x7FFFFFFFFFFFFFFFull; });
            break;
        case Op::F64X2Neg:
            r = map1<u64>(a0, [](u64 x) { return x ^ 0x8000000000000000ull; });
            break;
        case Op::F32X4Sqrt:
            r = map1<float>(a0, [](float x) { return std::sqrt(x); });
            break;
        case Op::F64X2Sqrt:
            r = map1<double>(a0, [](double x) { return std::sqrt(x); });
            break;
        case Op::F32X4Ceil:
            r = map1<float>(a0, [](float x) { return std::isnan(x) ? x + x : std::ceil(x); });
            break;
        case Op::F32X4Floor:
            r = map1<float>(a0, [](float x) { return std::isnan(x) ? x + x : std::floor(x); });
            break;
        case Op::F32X4Trunc:
            r = map1<float>(a0, [](float x) { return std::isnan(x) ? x + x : std::trunc(x); });
            break;
        case Op::F32X4Nearest:
            r = map1<float>(a0, [](float x) { return std::isnan(x) ? x + x : std::nearbyint(x); });
            break;
        case Op::F64X2Ceil:
            r = map1<double>(a0, [](double x) { return std::isnan(x) ? x + x : std::ceil(x); });
            break;
        case Op::F64X2Floor:
            r = map1<double>(a0, [](double x) { return std::isnan(x) ? x + x : std::floor(x); });
            break;
        case Op::F64X2Trunc:
            r = map1<double>(a0, [](double x) { return std::isnan(x) ? x + x : std::trunc(x); });
            break;
        case Op::F64X2Nearest:
            r = map1<double>(a0, [](double x) { return std::isnan(x) ? x + x : std::nearbyint(x); });
            break;
        case Op::I16X8ExtaddPairwiseI8X16S:
            r = extadd<i16, i8>(a0);
            break;
        case Op::I16X8ExtaddPairwiseI8X16U:
            r = extadd<u16, u8>(a0);
            break;
        case Op::I32X4ExtaddPairwiseI16X8S:
            r = extadd<i32, i16>(a0);
            break;
        case Op::I32X4ExtaddPairwiseI16X8U:
            r = extadd<u32, u16>(a0);
            break;
        case Op::I16X8ExtendLowI8X16S:
            r = extend<i16, i8>(a0, false);
            break;
        case Op::I16X8ExtendHighI8X16S:
            r = extend<i16, i8>(a0, true);
            break;
        case Op::I16X8ExtendLowI8X16U:
            r = extend<u16, u8>(a0, false);
            break;
        case Op::I16X8ExtendHighI8X16U:
            r = extend<u16, u8>(a0, true);
            break;
        case Op::I32X4ExtendLowI16X8S:
            r = extend<i32, i16>(a0, false);
            break;
        case Op::I32X4ExtendHighI16X8S:
            r = extend<i32, i16>(a0, true);
            break;
        case Op::I32X4ExtendLowI16X8U:
            r = extend<u32, u16>(a0, false);
            break;
        case Op::I32X4ExtendHighI16X8U:
            r = extend<u32, u16>(a0, true);
            break;
        case Op::I64X2ExtendLowI32X4S:
            r = extend<i64, i32>(a0, false);
            break;
        case Op::I64X2ExtendHighI32X4S:
            r = extend<i64, i32>(a0, true);
            break;
        case Op::I64X2ExtendLowI32X4U:
            r = extend<u64, u32>(a0, false);
            break;
        case Op::I64X2ExtendHighI32X4U:
            r = extend<u64, u32>(a0, true);
            break;
        case Op::I32X4TruncSatF32X4S:
        case Op::I32X4RelaxedTruncF32X4S:
            for (int i = 0; i < 4; ++i)
                put<i32>(r, i, trunc_sat_lane<i32>(get<float>(a0, i)));
            break;
        case Op::I32X4TruncSatF32X4U:
        case Op::I32X4RelaxedTruncF32X4U:
            for (int i = 0; i < 4; ++i)
                put<u32>(r, i, trunc_sat_lane<u32>(get<float>(a0, i)));
            break;
        case Op::I32X4TruncSatF64X2SZero:
        case Op::I32X4RelaxedTruncF64X2S:
            for (int i = 0; i < 2; ++i)
                put<i32>(r, i, trunc_sat_lane<i32>(get<double>(a0, i)));
            break;
        case Op::I32X4TruncSatF64X2UZero:
        case Op::I32X4RelaxedTruncF64X2U:
            for (int i = 0; i < 2; ++i)
                put<u32>(r, i, trunc_sat_lane<u32>(get<double>(a0, i)));
            break;
        case Op::F32X4ConvertI32X4S:
            for (int i = 0; i < 4; ++i)
                put<float>(r, i, static_cast<float>(get<i32>(a0, i)));
            break;
        case Op::F32X4ConvertI32X4U:
            for (int i = 0; i < 4; ++i)
                put<float>(r, i, static_cast<float>(get<u32>(a0, i)));
            break;
        case Op::F64X2ConvertLowI32X4S:
            for (int i = 0; i < 2; ++i)
                put<double>(r, i, static_cast<double>(get<i32>(a0, i)));
            break;
        case Op::F64X2ConvertLowI32X4U:
            for (int i = 0; i < 2; ++i)
                put<double>(r, i, static_cast<double>(get<u32>(a0, i)));
            break;
        case Op::F32X4DemoteF64X2Zero:
            for (int i = 0; i < 2; ++i)
                put<float>(r, i, static_cast<float>(get<double>(a0, i)));
            break;
        case Op::F64X2PromoteLowF32X4:
            for (int i = 0; i < 2; ++i)
                put<double>(r, i, static_cast<double>(get<float>(a0, i)));
            break;
        default:
            unary = false;
            break;
        }
        if (unary) {
            std::memcpy(sp - 2, r.b, 16);
            return true;
        }
    }

    // Binary.
    V const b = pop(sp);
    V const a = pop(sp);
    V r {};
    switch (op) {
    case Op::V128And:
        for (int i = 0; i < 16; ++i)
            r.b[i] = a.b[i] & b.b[i];
        break;
    case Op::V128Andnot:
        for (int i = 0; i < 16; ++i)
            r.b[i] = static_cast<u8>(a.b[i] & ~b.b[i]);
        break;
    case Op::V128Or:
        for (int i = 0; i < 16; ++i)
            r.b[i] = a.b[i] | b.b[i];
        break;
    case Op::V128Xor:
        for (int i = 0; i < 16; ++i)
            r.b[i] = a.b[i] ^ b.b[i];
        break;
    // Comparisons.
    case Op::I8X16Eq:
        r = cmp<u8>(a, b, [](u8 x, u8 y) { return x == y; });
        break;
    case Op::I8X16Ne:
        r = cmp<u8>(a, b, [](u8 x, u8 y) { return x != y; });
        break;
    case Op::I8X16LtS:
        r = cmp<i8>(a, b, [](i8 x, i8 y) { return x < y; });
        break;
    case Op::I8X16LtU:
        r = cmp<u8>(a, b, [](u8 x, u8 y) { return x < y; });
        break;
    case Op::I8X16GtS:
        r = cmp<i8>(a, b, [](i8 x, i8 y) { return x > y; });
        break;
    case Op::I8X16GtU:
        r = cmp<u8>(a, b, [](u8 x, u8 y) { return x > y; });
        break;
    case Op::I8X16LeS:
        r = cmp<i8>(a, b, [](i8 x, i8 y) { return x <= y; });
        break;
    case Op::I8X16LeU:
        r = cmp<u8>(a, b, [](u8 x, u8 y) { return x <= y; });
        break;
    case Op::I8X16GeS:
        r = cmp<i8>(a, b, [](i8 x, i8 y) { return x >= y; });
        break;
    case Op::I8X16GeU:
        r = cmp<u8>(a, b, [](u8 x, u8 y) { return x >= y; });
        break;
    case Op::I16X8Eq:
        r = cmp<u16>(a, b, [](u16 x, u16 y) { return x == y; });
        break;
    case Op::I16X8Ne:
        r = cmp<u16>(a, b, [](u16 x, u16 y) { return x != y; });
        break;
    case Op::I16X8LtS:
        r = cmp<i16>(a, b, [](i16 x, i16 y) { return x < y; });
        break;
    case Op::I16X8LtU:
        r = cmp<u16>(a, b, [](u16 x, u16 y) { return x < y; });
        break;
    case Op::I16X8GtS:
        r = cmp<i16>(a, b, [](i16 x, i16 y) { return x > y; });
        break;
    case Op::I16X8GtU:
        r = cmp<u16>(a, b, [](u16 x, u16 y) { return x > y; });
        break;
    case Op::I16X8LeS:
        r = cmp<i16>(a, b, [](i16 x, i16 y) { return x <= y; });
        break;
    case Op::I16X8LeU:
        r = cmp<u16>(a, b, [](u16 x, u16 y) { return x <= y; });
        break;
    case Op::I16X8GeS:
        r = cmp<i16>(a, b, [](i16 x, i16 y) { return x >= y; });
        break;
    case Op::I16X8GeU:
        r = cmp<u16>(a, b, [](u16 x, u16 y) { return x >= y; });
        break;
    case Op::I32X4Eq:
        r = cmp<u32>(a, b, [](u32 x, u32 y) { return x == y; });
        break;
    case Op::I32X4Ne:
        r = cmp<u32>(a, b, [](u32 x, u32 y) { return x != y; });
        break;
    case Op::I32X4LtS:
        r = cmp<i32>(a, b, [](i32 x, i32 y) { return x < y; });
        break;
    case Op::I32X4LtU:
        r = cmp<u32>(a, b, [](u32 x, u32 y) { return x < y; });
        break;
    case Op::I32X4GtS:
        r = cmp<i32>(a, b, [](i32 x, i32 y) { return x > y; });
        break;
    case Op::I32X4GtU:
        r = cmp<u32>(a, b, [](u32 x, u32 y) { return x > y; });
        break;
    case Op::I32X4LeS:
        r = cmp<i32>(a, b, [](i32 x, i32 y) { return x <= y; });
        break;
    case Op::I32X4LeU:
        r = cmp<u32>(a, b, [](u32 x, u32 y) { return x <= y; });
        break;
    case Op::I32X4GeS:
        r = cmp<i32>(a, b, [](i32 x, i32 y) { return x >= y; });
        break;
    case Op::I32X4GeU:
        r = cmp<u32>(a, b, [](u32 x, u32 y) { return x >= y; });
        break;
    case Op::I64X2Eq:
        r = cmp<u64>(a, b, [](u64 x, u64 y) { return x == y; });
        break;
    case Op::I64X2Ne:
        r = cmp<u64>(a, b, [](u64 x, u64 y) { return x != y; });
        break;
    case Op::I64X2LtS:
        r = cmp<i64>(a, b, [](i64 x, i64 y) { return x < y; });
        break;
    case Op::I64X2GtS:
        r = cmp<i64>(a, b, [](i64 x, i64 y) { return x > y; });
        break;
    case Op::I64X2LeS:
        r = cmp<i64>(a, b, [](i64 x, i64 y) { return x <= y; });
        break;
    case Op::I64X2GeS:
        r = cmp<i64>(a, b, [](i64 x, i64 y) { return x >= y; });
        break;
    case Op::F32X4Eq:
        r = cmp<float>(a, b, [](float x, float y) { return x == y; });
        break;
    case Op::F32X4Ne:
        r = cmp<float>(a, b, [](float x, float y) { return x != y; });
        break;
    case Op::F32X4Lt:
        r = cmp<float>(a, b, [](float x, float y) { return x < y; });
        break;
    case Op::F32X4Gt:
        r = cmp<float>(a, b, [](float x, float y) { return x > y; });
        break;
    case Op::F32X4Le:
        r = cmp<float>(a, b, [](float x, float y) { return x <= y; });
        break;
    case Op::F32X4Ge:
        r = cmp<float>(a, b, [](float x, float y) { return x >= y; });
        break;
    case Op::F64X2Eq:
        r = cmp<double>(a, b, [](double x, double y) { return x == y; });
        break;
    case Op::F64X2Ne:
        r = cmp<double>(a, b, [](double x, double y) { return x != y; });
        break;
    case Op::F64X2Lt:
        r = cmp<double>(a, b, [](double x, double y) { return x < y; });
        break;
    case Op::F64X2Gt:
        r = cmp<double>(a, b, [](double x, double y) { return x > y; });
        break;
    case Op::F64X2Le:
        r = cmp<double>(a, b, [](double x, double y) { return x <= y; });
        break;
    case Op::F64X2Ge:
        r = cmp<double>(a, b, [](double x, double y) { return x >= y; });
        break;
    // Integer arithmetic.
    case Op::I8X16NarrowI16X8S:
        r = narrow<u16, i8>(a, b);
        break;
    case Op::I8X16NarrowI16X8U:
        r = narrow<u16, u8>(a, b);
        break;
    case Op::I16X8NarrowI32X4S:
        r = narrow<u32, i16>(a, b);
        break;
    case Op::I16X8NarrowI32X4U:
        r = narrow<u32, u16>(a, b);
        break;
    case Op::I8X16Add:
        r = map2<u8>(a, b, [](u8 x, u8 y) { return x + y; });
        break;
    case Op::I8X16AddSatS:
        r = map2<i8>(a, b, [](i8 x, i8 y) { return sat<i8>(std::int64_t { x } + y); });
        break;
    case Op::I8X16AddSatU:
        r = map2<u8>(a, b, [](u8 x, u8 y) { return sat<u8>(std::int64_t { x } + y); });
        break;
    case Op::I8X16Sub:
        r = map2<u8>(a, b, [](u8 x, u8 y) { return x - y; });
        break;
    case Op::I8X16SubSatS:
        r = map2<i8>(a, b, [](i8 x, i8 y) { return sat<i8>(std::int64_t { x } - y); });
        break;
    case Op::I8X16SubSatU:
        r = map2<u8>(a, b, [](u8 x, u8 y) { return sat<u8>(std::int64_t { x } - y); });
        break;
    case Op::I8X16MinS:
        r = map2<i8>(a, b, [](i8 x, i8 y) { return std::min(x, y); });
        break;
    case Op::I8X16MinU:
        r = map2<u8>(a, b, [](u8 x, u8 y) { return std::min(x, y); });
        break;
    case Op::I8X16MaxS:
        r = map2<i8>(a, b, [](i8 x, i8 y) { return std::max(x, y); });
        break;
    case Op::I8X16MaxU:
        r = map2<u8>(a, b, [](u8 x, u8 y) { return std::max(x, y); });
        break;
    case Op::I8X16AvgrU:
        r = map2<u8>(a, b, [](u8 x, u8 y) { return (u32 { x } + y + 1) / 2; });
        break;
    case Op::I16X8Add:
        r = map2<u16>(a, b, [](u16 x, u16 y) { return x + y; });
        break;
    case Op::I16X8AddSatS:
        r = map2<i16>(a, b, [](i16 x, i16 y) { return sat<i16>(std::int64_t { x } + y); });
        break;
    case Op::I16X8AddSatU:
        r = map2<u16>(a, b, [](u16 x, u16 y) { return sat<u16>(std::int64_t { x } + y); });
        break;
    case Op::I16X8Sub:
        r = map2<u16>(a, b, [](u16 x, u16 y) { return x - y; });
        break;
    case Op::I16X8SubSatS:
        r = map2<i16>(a, b, [](i16 x, i16 y) { return sat<i16>(std::int64_t { x } - y); });
        break;
    case Op::I16X8SubSatU:
        r = map2<u16>(a, b, [](u16 x, u16 y) { return sat<u16>(std::int64_t { x } - y); });
        break;
    case Op::I16X8Mul:
        r = map2<u16>(a, b, [](u16 x, u16 y) { return u32 { x } * y; });
        break;
    case Op::I16X8MinS:
        r = map2<i16>(a, b, [](i16 x, i16 y) { return std::min(x, y); });
        break;
    case Op::I16X8MinU:
        r = map2<u16>(a, b, [](u16 x, u16 y) { return std::min(x, y); });
        break;
    case Op::I16X8MaxS:
        r = map2<i16>(a, b, [](i16 x, i16 y) { return std::max(x, y); });
        break;
    case Op::I16X8MaxU:
        r = map2<u16>(a, b, [](u16 x, u16 y) { return std::max(x, y); });
        break;
    case Op::I16X8AvgrU:
        r = map2<u16>(a, b, [](u16 x, u16 y) { return (u32 { x } + y + 1) / 2; });
        break;
    case Op::I16X8Q15MulrSatS:
    case Op::I16X8RelaxedQ15MulrS:
        r = map2<i16>(a, b, [](i16 x, i16 y) { return sat<i16>(q15(x, y)); });
        break;
    case Op::I16X8ExtmulLowI8X16S:
        r = extmul<i16, i8>(a, b, false);
        break;
    case Op::I16X8ExtmulHighI8X16S:
        r = extmul<i16, i8>(a, b, true);
        break;
    case Op::I16X8ExtmulLowI8X16U:
        r = extmul<u16, u8>(a, b, false);
        break;
    case Op::I16X8ExtmulHighI8X16U:
        r = extmul<u16, u8>(a, b, true);
        break;
    case Op::I16X8RelaxedDotI8X16I7X16S:
        for (int i = 0; i < 8; ++i)
            put<i16>(r, i, static_cast<i16>(i32 { get<i8>(a, 2 * i) } * get<i8>(b, 2 * i) + i32 { get<i8>(a, 2 * i + 1) } * get<i8>(b, 2 * i + 1)));
        break;
    case Op::I32X4Add:
        r = map2<u32>(a, b, [](u32 x, u32 y) { return x + y; });
        break;
    case Op::I32X4Sub:
        r = map2<u32>(a, b, [](u32 x, u32 y) { return x - y; });
        break;
    case Op::I32X4Mul:
        r = map2<u32>(a, b, [](u32 x, u32 y) { return x * y; });
        break;
    case Op::I32X4MinS:
        r = map2<i32>(a, b, [](i32 x, i32 y) { return std::min(x, y); });
        break;
    case Op::I32X4MinU:
        r = map2<u32>(a, b, [](u32 x, u32 y) { return std::min(x, y); });
        break;
    case Op::I32X4MaxS:
        r = map2<i32>(a, b, [](i32 x, i32 y) { return std::max(x, y); });
        break;
    case Op::I32X4MaxU:
        r = map2<u32>(a, b, [](u32 x, u32 y) { return std::max(x, y); });
        break;
    case Op::I32X4DotI16X8S:
        for (int i = 0; i < 4; ++i) {
            u32 const lo = static_cast<u32>(i32 { get<i16>(a, 2 * i) } * get<i16>(b, 2 * i));
            u32 const hi = static_cast<u32>(i32 { get<i16>(a, 2 * i + 1) } * get<i16>(b, 2 * i + 1));
            put<u32>(r, i, lo + hi);
        }
        break;
    case Op::I32X4ExtmulLowI16X8S:
        r = extmul<i32, i16>(a, b, false);
        break;
    case Op::I32X4ExtmulHighI16X8S:
        r = extmul<i32, i16>(a, b, true);
        break;
    case Op::I32X4ExtmulLowI16X8U:
        r = extmul<u32, u16>(a, b, false);
        break;
    case Op::I32X4ExtmulHighI16X8U:
        r = extmul<u32, u16>(a, b, true);
        break;
    case Op::I64X2Add:
        r = map2<u64>(a, b, [](u64 x, u64 y) { return x + y; });
        break;
    case Op::I64X2Sub:
        r = map2<u64>(a, b, [](u64 x, u64 y) { return x - y; });
        break;
    case Op::I64X2Mul:
        r = map2<u64>(a, b, [](u64 x, u64 y) { return x * y; });
        break;
    case Op::I64X2ExtmulLowI32X4S:
        r = extmul<i64, i32>(a, b, false);
        break;
    case Op::I64X2ExtmulHighI32X4S:
        r = extmul<i64, i32>(a, b, true);
        break;
    case Op::I64X2ExtmulLowI32X4U:
        r = extmul<u64, u32>(a, b, false);
        break;
    case Op::I64X2ExtmulHighI32X4U:
        r = extmul<u64, u32>(a, b, true);
        break;
    // Float arithmetic.
    case Op::F32X4Add:
        r = map2<float>(a, b, [](float x, float y) { return x + y; });
        break;
    case Op::F32X4Sub:
        r = map2<float>(a, b, [](float x, float y) { return x - y; });
        break;
    case Op::F32X4Mul:
        r = map2<float>(a, b, [](float x, float y) { return x * y; });
        break;
    case Op::F32X4Div:
        r = map2<float>(a, b, [](float x, float y) { return x / y; });
        break;
    case Op::F32X4Min:
    case Op::F32X4RelaxedMin:
        r = map2<float>(a, b, [](float x, float y) { return fmin_wasm(x, y); });
        break;
    case Op::F32X4Max:
    case Op::F32X4RelaxedMax:
        r = map2<float>(a, b, [](float x, float y) { return fmax_wasm(x, y); });
        break;
    case Op::F32X4Pmin:
        r = map2<float>(a, b, [](float x, float y) { return y < x ? y : x; });
        break;
    case Op::F32X4Pmax:
        r = map2<float>(a, b, [](float x, float y) { return x < y ? y : x; });
        break;
    case Op::F64X2Add:
        r = map2<double>(a, b, [](double x, double y) { return x + y; });
        break;
    case Op::F64X2Sub:
        r = map2<double>(a, b, [](double x, double y) { return x - y; });
        break;
    case Op::F64X2Mul:
        r = map2<double>(a, b, [](double x, double y) { return x * y; });
        break;
    case Op::F64X2Div:
        r = map2<double>(a, b, [](double x, double y) { return x / y; });
        break;
    case Op::F64X2Min:
    case Op::F64X2RelaxedMin:
        r = map2<double>(a, b, [](double x, double y) { return fmin_wasm(x, y); });
        break;
    case Op::F64X2Max:
    case Op::F64X2RelaxedMax:
        r = map2<double>(a, b, [](double x, double y) { return fmax_wasm(x, y); });
        break;
    case Op::F64X2Pmin:
        r = map2<double>(a, b, [](double x, double y) { return y < x ? y : x; });
        break;
    case Op::F64X2Pmax:
        r = map2<double>(a, b, [](double x, double y) { return x < y ? y : x; });
        break;
    default:
        // Validation admits only the instructions above.
        trap = Trap::Unreachable;
        return false;
    }
    push(sp, r);
    (void)f32_of;
    (void)f64_of;
    return true;
}

} // namespace sashfold::wasm
