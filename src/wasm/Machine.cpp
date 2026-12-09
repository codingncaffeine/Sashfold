// The machine's loop (§4.4, the execution of every instruction) over the
// code validation compiled (Code.h). Numbers follow the specification's
// numerics (§4.3): IEEE 754 with the NaN rules of §4.3.3 (an operation's
// NaN result is arithmetic, never trapping), integer traps for division
// and conversions, wrapping arithmetic everywhere else.

#include "wasm/Machine.h"

#include "platform/Memory.h"
#include "wasm/Code.h"
#include "wasm/Jit.h"
#include "wasm/Opcodes.h"
#include "js/Waiters.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <limits>

static_assert(std::endian::native == std::endian::little, "wasm memory is read in the host's byte order");

namespace sashfold::wasm {

bool execute_simd(Op op, std::uint32_t const*& pc, std::uint64_t*& sp, Instance* instance, Trap& trap); // Simd.cpp

void (*memory_grew_hook)(MemoryInstance&) = nullptr;

char const* op_name(Op op)
{
    static char const* const names[] = {
#define X(name, prefix, code, text) text,
#include "wasm/Opcodes.inc"
#undef X
        "jump", "br_if.jump", "br_unless.jump", "br.move", "br_if.move", "br_table", "br_on_null", "br_on_non_null", "br_on_cast",
        "local.get", "local.get.v128", "local.set", "local.set.v128", "local.tee", "local.tee.v128", "global.get", "global.get.v128",
        "global.set", "global.set.v128", "drop", "drop.v128", "select", "select.v128", "return", "call", "call_indirect", "call_ref",
        "return_call", "return_call_indirect", "return_call_ref", "const_expr.end",
    };
    static_assert(std::size(names) == op_count);
    return names[static_cast<std::uint32_t>(op)];
}

char const* trap_message(Trap trap)
{
    switch (trap) {
    case Trap::None:
        return "";
    case Trap::Unreachable:
        return "unreachable";
    case Trap::DivideByZero:
        return "integer divide by zero";
    case Trap::IntegerOverflow:
        return "integer overflow";
    case Trap::InvalidConversion:
        return "invalid conversion to integer";
    case Trap::MemoryOutOfBounds:
        return "out of bounds memory access";
    case Trap::TableOutOfBounds:
        return "out of bounds table access";
    case Trap::UndefinedElement:
        return "undefined element";
    case Trap::UninitializedElement:
        return "uninitialized element";
    case Trap::IndirectCallMismatch:
        return "indirect call type mismatch";
    case Trap::NullFunction:
        return "null function reference";
    case Trap::NullStruct:
        return "null structure reference";
    case Trap::NullArray:
        return "null array reference";
    case Trap::NullI31:
        return "null i31 reference";
    case Trap::NullReference:
        return "null reference";
    case Trap::CastFailure:
        return "cast failure";
    case Trap::ArrayOutOfBounds:
        return "out of bounds array access";
    case Trap::ArrayTooLarge:
        return "array too large";
    case Trap::StackExhausted:
        return "call stack exhausted";
    case Trap::UnalignedAtomic:
        return "unaligned atomic";
    case Trap::ExpectedSharedMemory:
        return "expected shared memory";
    case Trap::CannotBlock:
        return "atomics wait cannot be called in this context";
    case Trap::Interrupted:
        return "interrupted";
    case Trap::SuspendError:
        return "trying to suspend without WebAssembly.promising, or across a JavaScript frame";
    case Trap::OutOfMemory:
        return "out of memory";
    case Trap::Host:
        return "host function failed";
    }
    return "trap";
}

// --- Runtime objects ---------------------------------------------------

Code const* FunctionInstance::code() const
{
    if (m_instance == nullptr)
        return nullptr;
    return m_instance->module().functions[m_index].code.get();
}

void FunctionInstance::trace(js::Tracer& t)
{
    t.visit(m_instance);
    t.visit(m_host_data);
    t.visit(js_wrapper);
}

TableInstance::TableInstance(TableType type, Ref init)
    : Object(Kind::Table)
    , m_type(type)
    , m_elements(static_cast<std::size_t>(type.limits.min), init)
{
}

std::uint64_t TableInstance::grow(std::uint64_t delta, Ref init)
{
    std::uint64_t const old = m_elements.size();
    std::uint64_t const most = m_type.limits.max.value_or(m_type.limits.is64 ? ~std::uint64_t { 0 } : 0xFFFFFFFFull);
    // The JS API's ceiling on a table's size (10,000,000 elements).
    std::uint64_t const cap = std::min<std::uint64_t>(most, 10000000);
    if (delta > cap || old > cap - delta)
        return ~std::uint64_t { 0 };
    std::size_t const before = m_elements.capacity();
    m_elements.resize(static_cast<std::size_t>(old + delta), init);
    if (js::Heap* owner = heap(); owner != nullptr && m_elements.capacity() > before)
        owner->grew((m_elements.capacity() - before) * sizeof(Ref));
    return old;
}

void TableInstance::trace(js::Tracer& t)
{
    t.visit(js_wrapper);
    if (!m_type.element.is_ref())
        return;
    for (Ref r : m_elements)
        trace_ref(t, r);
}

namespace {

// The most a memory may grow to and how much address space it is given:
// 4 GiB for a 32-bit memory (all of it reserved, so the memory never
// moves), 16 GiB for a 64-bit one (Chrome's ceiling on memory64).
std::uint64_t memory_ceiling_bytes(MemoryType const& t)
{
    std::uint64_t const page = std::uint64_t { 1 } << t.limits.page_size_log2;
    std::uint64_t const cap = t.limits.is64 ? (std::uint64_t { 16 } << 30) : (std::uint64_t { 4 } << 30);
    if (t.limits.max) {
        std::uint64_t const max_pages = *t.limits.max;
        if (max_pages < cap / page)
            return max_pages * page;
    }
    return cap;
}

std::uint64_t round_to_os_page(std::uint64_t bytes)
{
    std::uint64_t const os_page = 65536;
    return (bytes + os_page - 1) / os_page * os_page;
}

} // namespace

MemoryInstance::MemoryInstance(MemoryType type)
    : Object(Kind::Memory)
    , m_type(type)
{
    std::uint64_t const page = page_bytes();
    std::uint64_t const ceiling = memory_ceiling_bytes(type);
    if (type.limits.min > ceiling / page)
        return; // ok() is false: too big to make
    m_bytes = type.limits.min * page;
    if (type.limits.shared) {
        // Reserved to the ceiling like any memory, so compiled bounds
        // checks hold, and growable to it from any agent.
        m_shared = js::SharedBlock::make(static_cast<std::size_t>(m_bytes), static_cast<std::size_t>(ceiling));
        if (m_shared == nullptr) {
            m_bytes = 0;
            return;
        }
        m_base = m_shared->data();
        m_reserved = round_to_os_page(std::max<std::uint64_t>(ceiling, 1));
        return;
    }
    m_reserved = round_to_os_page(std::max<std::uint64_t>(ceiling, 1));
    void* const block = platform::reserve_address_space(static_cast<std::size_t>(m_reserved));
    if (block == nullptr) {
        m_reserved = 0;
        m_bytes = 0;
        return;
    }
    m_base = static_cast<std::uint8_t*>(block);
    m_committed = round_to_os_page(m_bytes);
    if (!platform::commit_pages(m_base, static_cast<std::size_t>(m_committed))) {
        platform::release_address_space(m_base, static_cast<std::size_t>(m_reserved));
        m_base = nullptr;
        m_bytes = 0;
        m_reserved = 0;
        m_committed = 0;
    }
}

MemoryInstance::MemoryInstance(MemoryType type, std::shared_ptr<js::SharedBlock> block)
    : Object(Kind::Memory)
    , m_type(type)
    , m_shared(std::move(block))
{
    m_base = m_shared->data();
    m_reserved = round_to_os_page(std::max<std::uint64_t>(memory_ceiling_bytes(type), 1));
}

MemoryInstance::~MemoryInstance()
{
    if (m_base != nullptr && m_shared == nullptr)
        platform::release_address_space(m_base, static_cast<std::size_t>(m_reserved));
}

std::uint64_t MemoryInstance::grow(std::uint64_t delta)
{
    std::uint64_t const old_pages = pages();
    if (delta == 0)
        return old_pages;
    std::uint64_t const page = page_bytes();
    std::uint64_t const ceiling = std::min(memory_ceiling_bytes(m_type), m_reserved);
    if (delta > ceiling / page || old_pages + delta > ceiling / page)
        return ~std::uint64_t { 0 };
    std::uint64_t const bytes = (old_pages + delta) * page;
    if (m_shared) {
        // Agents race to grow: the block's lock settles it, and a loser
        // whose length was overtaken retries from the new length.
        for (;;) {
            std::uint64_t const now = byte_length();
            std::uint64_t const want = now + delta * page;
            if (delta > ceiling / page || want > ceiling)
                return ~std::uint64_t { 0 };
            if (m_shared->grow_from(static_cast<std::size_t>(now), static_cast<std::size_t>(want))) {
                if (memory_grew_hook != nullptr)
                    memory_grew_hook(*this);
                return now / page;
            }
            if (byte_length() == now)
                return ~std::uint64_t { 0 };
        }
    }
    std::uint64_t const committed = round_to_os_page(bytes);
    if (committed > m_committed) {
        if (!platform::commit_pages(m_base + m_committed, static_cast<std::size_t>(committed - m_committed)))
            return ~std::uint64_t { 0 };
        if (js::Heap* owner = heap())
            owner->grew(committed - m_committed);
        m_committed = committed;
    }
    m_bytes = bytes;
    if (memory_grew_hook != nullptr)
        memory_grew_hook(*this);
    return old_pages;
}

void MemoryInstance::trace(js::Tracer& t)
{
    t.visit(js_wrapper);
    t.visit(m_buffer_object);
}

void GlobalInstance::trace(js::Tracer& t)
{
    t.visit(js_wrapper);
    if (m_type.type.is_ref())
        trace_ref(t, m_value[0]);
}

void ExceptionInstance::trace(js::Tracer& t)
{
    t.visit(m_tag);
    t.visit(js_value);
    t.visit(js_wrapper);
    if (m_tag == nullptr)
        return;
    TypeDef const& type = TypeRegistry::the().get(m_tag->type_id());
    std::size_t slot = 0;
    for (ValType const& p : type.params) {
        if (p.is_ref() && slot < m_payload.size())
            trace_ref(t, m_payload[slot]);
        slot += p.slots();
    }
}

void StructInstance::trace(js::Tracer& t)
{
    t.visit(js_wrapper);
    TypeDef const& type = TypeRegistry::the().get(m_type_id);
    for (std::size_t i = 0; i < type.fields.size(); ++i) {
        if (!type.fields[i].type.is_ref())
            continue;
        Ref r = 0;
        std::memcpy(&r, m_fields.data() + type.field_offsets[i], sizeof r);
        trace_ref(t, r);
    }
}

void ArrayInstance::trace(js::Tracer& t)
{
    t.visit(js_wrapper);
    TypeDef const& type = TypeRegistry::the().get(m_type_id);
    if (!type.fields[0].type.is_ref())
        return;
    for (std::uint32_t i = 0; i < m_length; ++i) {
        Ref r = 0;
        std::memcpy(&r, m_data.data() + std::size_t { i } * sizeof(Ref), sizeof r);
        trace_ref(t, r);
    }
}

void Instance::trace(js::Tracer& t)
{
    t.visit(js_wrapper);
    for (auto* f : functions)
        t.visit(f);
    for (auto* x : tables)
        t.visit(x);
    for (auto* x : memories)
        t.visit(x);
    for (auto* x : globals)
        t.visit(x);
    for (auto* x : tags)
        t.visit(x);
    for (auto const& seg : elements) {
        for (Ref r : seg)
            trace_ref(t, r);
    }
    t.visit(exports_object);
}

// --- The machine -------------------------------------------------------

namespace {

constexpr std::size_t stack_slots = std::size_t { 1 } << 20; // 8 MiB of operand stack

inline std::uint32_t u32(std::uint64_t s) { return static_cast<std::uint32_t>(s); }
inline std::int32_t s32(std::uint64_t s) { return static_cast<std::int32_t>(static_cast<std::uint32_t>(s)); }
inline std::int64_t s64(std::uint64_t s) { return static_cast<std::int64_t>(s); }
inline float f32(std::uint64_t s) { return std::bit_cast<float>(static_cast<std::uint32_t>(s)); }
inline double f64(std::uint64_t s) { return std::bit_cast<double>(s); }
inline std::uint64_t of_f32(float f) { return std::bit_cast<std::uint32_t>(f); }
inline std::uint64_t of_f64(double d) { return std::bit_cast<std::uint64_t>(d); }
inline std::uint64_t of_i32(std::int32_t v) { return static_cast<std::uint32_t>(v); }

// §4.3.3: fmin/fmax — a NaN operand gives a NaN, −0 is below +0.
template<typename F>
F wasm_min(F a, F b)
{
    if (std::isnan(a) || std::isnan(b))
        return a + b; // an arithmetic NaN carrying an operand's payload
    if (a == 0 && b == 0)
        return std::signbit(a) ? a : b;
    return a < b ? a : b;
}

template<typename F>
F wasm_max(F a, F b)
{
    if (std::isnan(a) || std::isnan(b))
        return a + b;
    if (a == 0 && b == 0)
        return std::signbit(a) ? b : a;
    return a > b ? a : b;
}

// Rounding to an integer: a NaN comes out quiet (an arithmetic NaN, §4.3.3),
// which some C libraries' floor and ceil do not do for a signaling one.
template<typename F, typename R>
F wasm_round(F a, R round)
{
    if (std::isnan(a))
        return a + a;
    return round(a);
}

template<typename F>
F wasm_nearest(F a)
{
    return wasm_round(a, [](F x) { return std::nearbyint(x); }); // the default mode: to nearest, ties to even
}

// The byte address of an access of `size` bytes, or null when it is out of bounds.
inline std::uint8_t* effective(MemoryInstance* m, std::uint64_t address, std::uint64_t offset, std::uint64_t size)
{
    std::uint64_t const length = m->byte_length();
    if (address > length || offset > length - address || size > length - address - offset)
        return nullptr;
    return m->data() + address + offset;
}

template<typename T>
inline T load(std::uint8_t const* p)
{
    T v;
    std::memcpy(&v, p, sizeof v);
    return v;
}

template<typename T>
inline void store(std::uint8_t* p, T v)
{
    std::memcpy(p, &v, sizeof v);
}

// The exclusive upper bound of an integer type as a float: 2^(bits-1)
// signed, 2^bits unsigned, both exact.
template<typename I, typename F>
F integer_ceiling()
{
    if constexpr (std::is_signed_v<I>)
        return -static_cast<F>(std::numeric_limits<I>::min());
    else
        return static_cast<F>(std::numeric_limits<I>::max() / 2 + 1) * 2;
}

// Float to integer truncation (§4.3.3 trunc): the trap when NaN or out of range.
template<typename I, typename F>
bool trunc_checked(F x, I& out, Trap& trap)
{
    if (std::isnan(x)) {
        trap = Trap::InvalidConversion;
        return false;
    }
    F const t = std::trunc(x);
    bool in_range = t < integer_ceiling<I, F>();
    if constexpr (std::is_signed_v<I>)
        in_range = in_range && t >= static_cast<F>(std::numeric_limits<I>::min());
    else
        in_range = in_range && t > F(-1);
    if (!in_range) {
        trap = Trap::IntegerOverflow;
        return false;
    }
    out = static_cast<I>(t);
    return true;
}

// trunc_sat (§4.3.3): NaN is 0, out of range saturates.
template<typename I, typename F>
I trunc_sat(F x)
{
    if (std::isnan(x))
        return 0;
    F const t = std::trunc(x);
    if (t >= integer_ceiling<I, F>())
        return std::numeric_limits<I>::max();
    if constexpr (std::is_signed_v<I>) {
        if (t < static_cast<F>(std::numeric_limits<I>::min()))
            return std::numeric_limits<I>::min();
    } else {
        if (t <= F(-1) || t < 0)
            return 0;
    }
    return static_cast<I>(t);
}

// Runtime casts (§4.4.7 ref.test): whether a non-null reference's value
// matches a heap type.
bool ref_matches(Ref r, bool is_index, std::uint32_t heap)
{
    if (r == 0)
        return false;
    if (is_index) {
        if (ref_is_i31(r))
            return false;
        Object* o = ref_object(r);
        std::uint32_t id = 0;
        switch (o->wasm_kind()) {
        case Kind::Struct:
            id = static_cast<StructInstance*>(o)->type_id();
            break;
        case Kind::Array:
            id = static_cast<ArrayInstance*>(o)->type_id();
            break;
        case Kind::Function:
            id = static_cast<FunctionInstance*>(o)->type_id();
            break;
        default:
            return false;
        }
        return TypeRegistry::the().is_subtype(id, heap);
    }
    auto const abs = static_cast<AbsHeap>(heap);
    switch (abs) {
    case AbsHeap::Any:
    case AbsHeap::Extern:
    case AbsHeap::Func:
    case AbsHeap::Exn:
        return true;
    case AbsHeap::None:
    case AbsHeap::NoExtern:
    case AbsHeap::NoFunc:
    case AbsHeap::NoExn:
    case AbsHeap::Bot:
        return false;
    case AbsHeap::I31:
        return ref_is_i31(r);
    case AbsHeap::Eq:
        if (ref_is_i31(r))
            return true;
        return ref_object(r)->wasm_kind() == Kind::Struct || ref_object(r)->wasm_kind() == Kind::Array;
    case AbsHeap::Struct:
        return !ref_is_i31(r) && ref_object(r)->wasm_kind() == Kind::Struct;
    case AbsHeap::Array:
        return !ref_is_i31(r) && ref_object(r)->wasm_kind() == Kind::Array;
    }
    return false;
}

// Packed and unpacked field and element access: a value as a slot.
std::uint64_t read_field(std::uint8_t const* p, ValKind kind, int sign) // sign: 0 plain, 1 signed, 2 unsigned
{
    switch (kind) {
    case ValKind::I8:
        return sign == 1 ? of_i32(static_cast<std::int8_t>(*p)) : std::uint64_t { *p };
    case ValKind::I16: {
        std::uint16_t const v = load<std::uint16_t>(p);
        return sign == 1 ? of_i32(static_cast<std::int16_t>(v)) : std::uint64_t { v };
    }
    case ValKind::I32:
    case ValKind::F32:
        return load<std::uint32_t>(p);
    default:
        return load<std::uint64_t>(p);
    }
}

void write_field(std::uint8_t* p, ValKind kind, std::uint64_t const* value)
{
    switch (kind) {
    case ValKind::I8:
        *p = static_cast<std::uint8_t>(*value);
        break;
    case ValKind::I16:
        store<std::uint16_t>(p, static_cast<std::uint16_t>(*value));
        break;
    case ValKind::I32:
    case ValKind::F32:
        store<std::uint32_t>(p, static_cast<std::uint32_t>(*value));
        break;
    case ValKind::V128:
        std::memcpy(p, value, 16);
        break;
    default:
        store<std::uint64_t>(p, *value);
        break;
    }
}

std::uint32_t storage_bytes(ValKind k)
{
    switch (k) {
    case ValKind::I8:
        return 1;
    case ValKind::I16:
        return 2;
    case ValKind::I32:
    case ValKind::F32:
        return 4;
    case ValKind::V128:
        return 16;
    default:
        return 8;
    }
}

struct memcpy_tag { };
struct memmove_tag { };
// memcpy/memmove that take a zero length with null pointers (an empty
// array's or table's storage), which the C functions do not.
template<typename Tag>
void copy_bytes(void* dst, void const* src, std::size_t n)
{
    if (n == 0)
        return;
    if constexpr (std::is_same_v<Tag, memcpy_tag>)
        std::memcpy(dst, src, n);
    else
        std::memmove(dst, src, n);
}

std::uint32_t call_length(Op op)
{
    switch (op) {
    case Op::CallIndirectOp:
        return 3;
    default:
        return 2; // CallOp, CallRefOp
    }
}

} // namespace

bool Machine::memory_init(MemoryInstance& memory, Module const& module, DataSegment const& seg, std::uint64_t dst, std::uint64_t src, std::uint64_t n)
{
    std::uint64_t const length = memory.byte_length();
    if (src > seg.data_size || n > seg.data_size - src || dst > length || n > length - dst)
        return false;
    if (n != 0)
        std::memcpy(memory.data() + dst, module.bytes.data() + seg.data_offset + src, static_cast<std::size_t>(n));
    return true;
}

Machine::Machine(js::Heap& heap)
    : m_heap(heap)
{
    m_stack_bytes = stack_slots * sizeof(std::uint64_t);
    m_stack = static_cast<std::uint64_t*>(platform::reserve_zeroed(m_stack_bytes));
    m_stack_end = m_stack == nullptr ? nullptr : m_stack + stack_slots;
    m_sp = m_stack;
    m_frames.data = static_cast<Frame*>(platform::reserve_zeroed(FrameStack::capacity * sizeof(Frame)));
    static_assert(sizeof(Frame) == jit::frame_bytes && offsetof(Frame, code) == jit::frame_code && offsetof(Frame, instance) == jit::frame_instance
        && offsetof(Frame, fp) == jit::frame_fp && offsetof(Frame, pc) == jit::frame_pc);
    static_assert(offsetof(FrameStack, data) == 0 && offsetof(FrameStack, count) == 8);
    m_heap.add_root_provider(this);
}

Machine::~Machine()
{
    m_heap.remove_root_provider(this);
    platform::release_zeroed(m_stack, m_stack_bytes);
    platform::release_zeroed(m_frames.data, FrameStack::capacity * sizeof(Frame));
}

void Machine::FrameStack::push_back(Frame const& frame)
{
    // enter() keeps calls under max_frames; the margin is for the nested
    // activations that push without a call (constant expressions).
    if (count == capacity)
        std::abort();
    data[count++] = frame;
}

void Machine::trace_roots(js::Tracer& t)
{
    t.visit(m_exception);
    t.visit(js_tag);
    t.visit(m_suspend_on);
    t.visit(m_continuation);
    for (Frame const& f : m_frames) {
        t.visit(f.instance);
        StackMap const* map = f.code->map_at(f.pc);
        if (map == nullptr || map->count == 0)
            continue;
        for (std::uint32_t slot = 0; slot < map->count; ++slot) {
            if ((f.code->map_bits[map->bits + slot / 64] >> (slot % 64)) & 1)
                trace_ref(t, f.fp[slot]);
        }
    }
}

bool Machine::enter(FunctionInstance& function, std::uint64_t* args)
{
    Code const* code = function.code();
    if (m_frames.size() >= max_frames || args + code->max_slots > m_stack_end)
        return trap_with(Trap::StackExhausted);
    std::memset(args + code->param_slots, 0, (code->local_slots - code->param_slots) * sizeof(std::uint64_t));
    m_frames.push_back({ code, function.instance(), args, 0 });
    return true;
}

bool Machine::call_host(FunctionInstance& function, std::uint64_t* args)
{
    TypeDef const& t = TypeRegistry::the().get(function.type_id());
    std::uint64_t* const saved = m_sp;
    m_sp = args + std::max(t.param_slots, t.result_slots);
    bool const ok = function.host()(*this, function, args);
    m_sp = saved;
    if (!ok && m_trap == Trap::None && m_exception == nullptr)
        m_trap = Trap::Host;
    return ok;
}

Machine::Outcome Machine::call(FunctionInstance& function, std::span<std::uint64_t const> args, std::span<std::uint64_t> results, bool promising)
{
    clear_failure();
    if (m_stack == nullptr || m_frames.data == nullptr) {
        m_trap = Trap::OutOfMemory;
        return Outcome::Trap;
    }
    std::uint64_t* const base = m_sp;
    TypeDef const& t = TypeRegistry::the().get(function.type_id());
    if (base + std::max<std::size_t>(t.param_slots, t.result_slots) + 16 > m_stack_end) {
        m_trap = Trap::StackExhausted;
        return Outcome::Trap;
    }
    std::copy(args.begin(), args.end(), base);
    Outcome outcome = Outcome::Ok;
    if (function.is_host()) {
        if (!call_host(function, base)) {
            outcome = m_exception != nullptr ? Outcome::Exception : Outcome::Trap;
        } else if (m_suspend_on != nullptr) {
            // Called straight from JavaScript: no wasm computation to suspend.
            m_suspend_on = nullptr;
            m_trap = Trap::SuspendError;
            outcome = Outcome::Trap;
        }
    } else {
        std::size_t const depth = m_frames.size();
        if (!enter(function, base)) {
            outcome = Outcome::Trap;
        } else {
            m_sp = base + m_frames.back().code->max_slots;
            m_activations.push_back({ depth, base, promising });
            outcome = run(depth);
            m_activations.pop_back();
        }
        m_frames.resize(depth);
    }
    m_sp = base;
    if (outcome == Outcome::Ok)
        std::copy(base, base + results.size(), results.begin());
    return outcome;
}

void Machine::suspend(std::size_t entry_depth, std::uint64_t* args, FunctionInstance* callee)
{
    // Allocating may collect: the frames are still the machine's, the
    // promise its root (m_suspend_on), until the continuation holds them.
    auto* k = m_heap.allocate<Continuation>();
    std::uint64_t* const base = m_activations.back().base;
    for (std::size_t i = entry_depth; i < m_frames.size(); ++i) {
        Frame const& f = m_frames.data[i];
        k->frames.push_back({ f.code, f.instance, static_cast<std::uint32_t>(f.fp - base), f.pc });
    }
    k->stack.assign(base, args);
    k->args = static_cast<std::uint32_t>(args - base);
    k->callee = callee;
    k->awaited = m_suspend_on;
    m_suspend_on = nullptr;
    m_continuation = k;
}

Machine::Outcome Machine::resume(Continuation& k, std::span<std::uint64_t const> values, ExceptionInstance* exception, std::span<std::uint64_t> results)
{
    clear_failure();
    if (k.resumed || k.frames.empty()) {
        m_trap = Trap::SuspendError;
        return Outcome::Trap;
    }
    k.resumed = true;
    std::uint64_t* const base = m_sp;
    Continuation::SavedFrame const& inner = k.frames.back();
    if (m_frames.size() + k.frames.size() >= max_frames || base + inner.fp + inner.code->max_slots + 16 > m_stack_end) {
        m_trap = Trap::StackExhausted;
        return Outcome::Trap;
    }
    std::copy(k.stack.begin(), k.stack.end(), base);
    std::size_t const depth = m_frames.size();
    for (Continuation::SavedFrame const& f : k.frames)
        m_frames.push_back({ f.code, f.instance, base + f.fp, f.pc });
    std::uint64_t* const args = base + k.args;
    if (exception == nullptr) {
        std::copy(values.begin(), values.end(), args);
        m_resume = Resume::Return;
        m_resume_sp = args + values.size();
    } else {
        m_exception = exception;
        m_resume = Resume::Throw;
        m_resume_sp = args;
    }
    m_sp = base + inner.fp + inner.code->max_slots;
    m_activations.push_back({ depth, base, true });
    Outcome const outcome = run(depth);
    m_activations.pop_back();
    m_resume = Resume::None;
    m_frames.resize(depth);
    m_sp = base;
    if (outcome == Outcome::Ok)
        std::copy(base, base + results.size(), results.begin());
    return outcome;
}

void Continuation::trace(js::Tracer& t)
{
    t.visit(js_wrapper);
    t.visit(callee);
    t.visit(awaited);
    for (SavedFrame const& f : frames) {
        t.visit(f.instance);
        StackMap const* map = f.code->map_at(f.pc);
        if (map == nullptr)
            continue;
        for (std::uint32_t slot = 0; slot < map->count; ++slot) {
            if ((f.code->map_bits[map->bits + slot / 64] >> (slot % 64)) & 1 && f.fp + slot < stack.size())
                trace_ref(t, stack[f.fp + slot]);
        }
    }
}

Machine::Outcome Machine::evaluate(Instance& instance, ConstExpr const& expr, std::uint64_t out[2])
{
    clear_failure();
    switch (expr.simple) {
    case ConstExpr::Simple::I32:
    case ConstExpr::Simple::I64:
    case ConstExpr::Simple::F32:
    case ConstExpr::Simple::F64:
        out[0] = expr.bits[0];
        out[1] = 0;
        return Outcome::Ok;
    case ConstExpr::Simple::V128:
        out[0] = expr.bits[0];
        out[1] = expr.bits[1];
        return Outcome::Ok;
    case ConstExpr::Simple::RefNull:
        out[0] = 0;
        return Outcome::Ok;
    case ConstExpr::Simple::RefFunc:
        out[0] = ref_of(instance.functions[expr.bits[0]]);
        return Outcome::Ok;
    case ConstExpr::Simple::GlobalGet: {
        std::uint64_t const* v = instance.globals[expr.bits[0]]->value();
        out[0] = v[0];
        out[1] = v[1];
        return Outcome::Ok;
    }
    case ConstExpr::Simple::None:
        break;
    }
    if (m_stack == nullptr || m_frames.data == nullptr) {
        m_trap = Trap::OutOfMemory;
        return Outcome::Trap;
    }
    std::uint64_t* const base = m_sp;
    Code const* code = expr.code.get();
    if (base + code->max_slots > m_stack_end) {
        m_trap = Trap::StackExhausted;
        return Outcome::Trap;
    }
    std::size_t const depth = m_frames.size();
    m_frames.push_back({ code, &instance, base, 0 });
    m_sp = base + code->max_slots;
    Outcome const outcome = run(depth);
    m_frames.resize(depth);
    m_sp = base;
    if (outcome == Outcome::Ok) {
        out[0] = base[0];
        out[1] = base[1];
    }
    return outcome;
}

bool Machine::throw_exception(TagInstance* tag, std::uint64_t* payload)
{
    TypeDef const& t = TypeRegistry::the().get(tag->type_id());
    std::vector<std::uint64_t> values(payload, payload + t.param_slots);
    m_exception = m_heap.allocate<ExceptionInstance>(tag, std::move(values));
    return false;
}

bool Machine::unwind(std::size_t entry_depth, std::uint32_t const*& pc, std::uint64_t*& sp)
{
    ExceptionInstance* const exception = m_exception;
    while (m_frames.size() > entry_depth) {
        Frame const& f = m_frames.back();
        // Handlers deeper than this cannot take it (a legacy delegate lowers it).
        std::int64_t deepest = std::numeric_limits<std::int64_t>::max();
        bool to_caller = false;
    search:
        for (Handler const& h : f.code->handlers) {
            if (f.pc < h.start || f.pc >= h.end || static_cast<std::int64_t>(h.depth) > deepest)
                continue;
            for (Handler::Catch const& c : h.catches) {
                using K = Handler::Catch::Kind;
                if (c.kind == K::Delegate) {
                    if (c.target == Handler::no_label) {
                        to_caller = true;
                        break;
                    }
                    deepest = c.tag != 0 ? static_cast<std::int64_t>(c.target) : static_cast<std::int64_t>(c.target) - 1;
                    goto search;
                }
                bool const all = c.kind == K::CatchAll || c.kind == K::CatchAllRef || c.kind == K::LegacyCatchAll;
                if (!all && exception->tag() != f.instance->tags[c.tag])
                    continue;
                std::uint64_t* dst = f.fp + c.dst;
                std::size_t n = 0;
                if (c.kind == K::LegacyCatch || c.kind == K::LegacyCatchAll)
                    dst[n++] = ref_of(exception);
                if (!all) {
                    for (std::uint64_t v : exception->payload())
                        dst[n++] = v;
                }
                if (c.kind == K::CatchRef || c.kind == K::CatchAllRef)
                    dst[n++] = ref_of(exception);
                sp = dst + n;
                pc = f.code->words.data() + c.target;
                m_exception = nullptr;
                return true;
            }
            if (to_caller)
                break;
        }
        m_frames.pop_back();
    }
    return false;
}

// The reference, i31, struct and array instructions (§4.4.6, §4.4.7) that
// do not branch, the interpreter's and
// compiled code's (jit::detail::aggregate_step): on the operand stack at
// `sp`, immediates at `pc`. Before anything is allocated the frame says
// where it stands (`frame_pc`, for its stack map) and where its operands
// end. False, with `trap`, when it traps — having changed no slot, so that
// the interpreter can take the instruction again.
bool Machine::execute_aggregate(Op op, std::uint32_t const*& pc, std::uint64_t*& sp, Instance* inst, std::uint32_t frame_pc, Trap& trap)
{
    auto sync = [&] {
        m_frames.back().pc = frame_pc;
        m_sp = sp;
    };
    auto fail = [&](Trap t) {
        trap = t;
        return false;
    };
    switch (op) {
    case Op::RefNull:
        *sp++ = 0;
        break;
    case Op::RefIsNull:
        sp[-1] = sp[-1] == 0 ? 1u : 0u;
        break;
    case Op::RefFunc:
        *sp++ = ref_of(inst->functions[pc[0]]);
        pc += 1;
        break;
    case Op::RefEq: {
        Ref const b = sp[-1];
        Ref const a = sp[-2];
        --sp;
        sp[-1] = a == b ? 1u : 0u;
        break;
    }
    case Op::RefAsNonNull:
        if (sp[-1] == 0)
            return fail(Trap::NullReference);
        break;
    case Op::RefTest: {
        bool const null_ok = pc[0] != 0;
        Ref const r = sp[-1];
        sp[-1] = (r == 0 ? null_ok : ref_matches(r, pc[1] != 0, pc[2])) ? 1u : 0u;
        pc += 3;
        break;
    }
    case Op::RefCast: {
        bool const null_ok = pc[0] != 0;
        Ref const r = sp[-1];
        if (!(r == 0 ? null_ok : ref_matches(r, pc[1] != 0, pc[2])))
            return fail(Trap::CastFailure);
        pc += 3;
        break;
    }
    case Op::AnyConvertExtern:
    case Op::ExternConvertAny:
        break; // one representation for both hierarchies
    case Op::RefI31:
        sp[-1] = i31_ref(u32(sp[-1]));
        break;
    case Op::I31GetS: {
        Ref const r = sp[-1];
        if (r == 0)
            return fail(Trap::NullI31);
        std::uint32_t const v = static_cast<std::uint32_t>(r >> 1) & 0x7FFFFFFFu;
        sp[-1] = of_i32(static_cast<std::int32_t>(v << 1) >> 1);
        break;
    }
    case Op::I31GetU: {
        Ref const r = sp[-1];
        if (r == 0)
            return fail(Trap::NullI31);
        sp[-1] = static_cast<std::uint32_t>(r >> 1) & 0x7FFFFFFFu;
        break;
    }

    case Op::StructNew:
    case Op::StructNewDefault: {
        std::uint32_t const type_id = pc[0];
        pc += 1;
        TypeDef const& t = TypeRegistry::the().get(type_id);
        sync();
        auto* s = m_heap.allocate<StructInstance>(type_id, t.struct_size);
        if (op == Op::StructNew) {
            std::size_t slots = 0;
            for (FieldType const& f : t.fields)
                slots += f.type.slots();
            std::uint64_t const* v = sp - slots;
            for (std::size_t i = 0; i < t.fields.size(); ++i) {
                write_field(s->fields() + t.field_offsets[i], t.fields[i].type.kind, v);
                v += t.fields[i].type.slots();
            }
            sp -= slots;
        }
        *sp++ = ref_of(s);
        break;
    }
    case Op::StructGet:
    case Op::StructGetS:
    case Op::StructGetU: {
        TypeDef const& t = TypeRegistry::the().get(pc[0]);
        std::uint32_t const field = pc[1];
        pc += 2;
        Ref const r = sp[-1];
        if (r == 0)
            return fail(Trap::NullStruct);
        auto* s = static_cast<StructInstance*>(ref_object(r));
        FieldType const& f = t.fields[field];
        std::uint8_t const* p = s->fields() + t.field_offsets[field];
        if (f.type.kind == ValKind::V128) {
            sp[-1] = load<std::uint64_t>(p);
            *sp++ = load<std::uint64_t>(p + 8);
        } else {
            sp[-1] = read_field(p, f.type.kind, op == Op::StructGetS ? 1 : op == Op::StructGetU ? 2 : 0);
        }
        break;
    }
    case Op::StructSet: {
        TypeDef const& t = TypeRegistry::the().get(pc[0]);
        std::uint32_t const field = pc[1];
        pc += 2;
        FieldType const& f = t.fields[field];
        std::uint32_t const n = f.type.slots();
        Ref const r = sp[-1 - static_cast<std::ptrdiff_t>(n)];
        if (r == 0)
            return fail(Trap::NullStruct);
        auto* s = static_cast<StructInstance*>(ref_object(r));
        write_field(s->fields() + t.field_offsets[field], f.type.kind, sp - n);
        sp -= n + 1;
        break;
    }
    case Op::ArrayNew:
    case Op::ArrayNewDefault: {
        std::uint32_t const type_id = pc[0];
        pc += 1;
        TypeDef const& t = TypeRegistry::the().get(type_id);
        ValKind const kind = t.fields[0].type.kind;
        std::uint32_t const length = u32(sp[-1]);
        std::uint32_t const bytes = storage_bytes(kind);
        if (std::uint64_t { length } * bytes > (std::uint64_t { 1 } << 30))
            return fail(Trap::ArrayTooLarge);
        sync();
        auto* a = m_heap.allocate<ArrayInstance>(type_id, length, bytes);
        --sp;
        if (op == Op::ArrayNew) {
            std::uint32_t const n = t.fields[0].type.slots();
            std::uint64_t const* v = sp - n;
            for (std::uint32_t i = 0; i < length; ++i)
                write_field(a->data() + std::size_t { i } * bytes, kind, v);
            sp -= n;
        }
        *sp++ = ref_of(a);
        break;
    }
    case Op::ArrayNewFixed: {
        std::uint32_t const type_id = pc[0];
        std::uint32_t const length = pc[1];
        pc += 2;
        TypeDef const& t = TypeRegistry::the().get(type_id);
        ValKind const kind = t.fields[0].type.kind;
        std::uint32_t const bytes = storage_bytes(kind);
        std::uint32_t const n = t.fields[0].type.slots();
        sync();
        auto* a = m_heap.allocate<ArrayInstance>(type_id, length, bytes);
        std::uint64_t const* v = sp - std::size_t { length } * n;
        for (std::uint32_t i = 0; i < length; ++i, v += n)
            write_field(a->data() + std::size_t { i } * bytes, kind, v);
        sp -= std::size_t { length } * n;
        *sp++ = ref_of(a);
        break;
    }
    case Op::ArrayNewData:
    case Op::ArrayNewElem: {
        std::uint32_t const type_id = pc[0];
        std::uint32_t const segment = pc[1];
        pc += 2;
        TypeDef const& t = TypeRegistry::the().get(type_id);
        ValKind const kind = t.fields[0].type.kind;
        std::uint32_t const bytes = storage_bytes(kind);
        std::uint64_t const length = u32(sp[-1]);
        std::uint64_t const s = u32(sp[-2]);
        if (op == Op::ArrayNewData) {
            DataSegment const& seg = inst->module().data[segment];
            std::uint64_t const size = inst->data_dropped[segment] ? 0 : seg.data_size;
            if (s > size || length * bytes > size - s)
                return fail(Trap::MemoryOutOfBounds);
            sync();
            auto* a = m_heap.allocate<ArrayInstance>(type_id, static_cast<std::uint32_t>(length), bytes);
            copy_bytes<memcpy_tag>(a->data(), inst->module().bytes.data() + seg.data_offset + s, static_cast<std::size_t>(length * bytes));
            sp -= 2;
            *sp++ = ref_of(a);
        } else {
            std::vector<Ref> const& seg = inst->elements[segment];
            if (s > seg.size() || length > seg.size() - s)
                return fail(Trap::TableOutOfBounds);
            sync();
            auto* a = m_heap.allocate<ArrayInstance>(type_id, static_cast<std::uint32_t>(length), bytes);
            copy_bytes<memcpy_tag>(a->data(), seg.data() + s, static_cast<std::size_t>(length * sizeof(Ref)));
            sp -= 2;
            *sp++ = ref_of(a);
        }
        break;
    }
    case Op::ArrayGet:
    case Op::ArrayGetS:
    case Op::ArrayGetU: {
        TypeDef const& t = TypeRegistry::the().get(pc[0]);
        pc += 1;
        std::uint32_t const i = u32(sp[-1]);
        Ref const r = sp[-2];
        if (r == 0)
            return fail(Trap::NullArray);
        auto* a = static_cast<ArrayInstance*>(ref_object(r));
        if (i >= a->length())
            return fail(Trap::ArrayOutOfBounds);
        ValKind const kind = t.fields[0].type.kind;
        std::uint8_t const* p = a->data() + std::size_t { i } * a->element_bytes();
        --sp;
        if (kind == ValKind::V128) {
            sp[-1] = load<std::uint64_t>(p);
            *sp++ = load<std::uint64_t>(p + 8);
        } else {
            sp[-1] = read_field(p, kind, op == Op::ArrayGetS ? 1 : op == Op::ArrayGetU ? 2 : 0);
        }
        break;
    }
    case Op::ArraySet: {
        TypeDef const& t = TypeRegistry::the().get(pc[0]);
        pc += 1;
        ValKind const kind = t.fields[0].type.kind;
        std::uint32_t const n = t.fields[0].type.slots();
        std::uint32_t const i = u32(sp[-1 - static_cast<std::ptrdiff_t>(n)]);
        Ref const r = sp[-2 - static_cast<std::ptrdiff_t>(n)];
        if (r == 0)
            return fail(Trap::NullArray);
        auto* a = static_cast<ArrayInstance*>(ref_object(r));
        if (i >= a->length())
            return fail(Trap::ArrayOutOfBounds);
        write_field(a->data() + std::size_t { i } * a->element_bytes(), kind, sp - n);
        sp -= n + 2;
        break;
    }
    case Op::ArrayLen: {
        Ref const r = sp[-1];
        if (r == 0)
            return fail(Trap::NullArray);
        sp[-1] = static_cast<ArrayInstance*>(ref_object(r))->length();
        break;
    }
    case Op::ArrayFill: {
        TypeDef const& t = TypeRegistry::the().get(pc[0]);
        pc += 1;
        ValKind const kind = t.fields[0].type.kind;
        std::uint32_t const n = t.fields[0].type.slots();
        std::uint64_t const count = u32(sp[-1]);
        std::uint64_t const* value = sp - 1 - n;
        std::uint64_t const d = u32(sp[-2 - static_cast<std::ptrdiff_t>(n)]);
        Ref const r = sp[-3 - static_cast<std::ptrdiff_t>(n)];
        if (r == 0)
            return fail(Trap::NullArray);
        auto* a = static_cast<ArrayInstance*>(ref_object(r));
        if (d > a->length() || count > a->length() - d)
            return fail(Trap::ArrayOutOfBounds);
        for (std::uint64_t i = 0; i < count; ++i)
            write_field(a->data() + (d + i) * a->element_bytes(), kind, value);
        sp -= n + 3;
        break;
    }
    case Op::ArrayCopy: {
        pc += 2;
        std::uint64_t const count = u32(sp[-1]);
        std::uint64_t const s = u32(sp[-2]);
        Ref const sr = sp[-3];
        std::uint64_t const d = u32(sp[-4]);
        Ref const dr = sp[-5];
        if (dr == 0 || sr == 0)
            return fail(Trap::NullArray);
        auto* da = static_cast<ArrayInstance*>(ref_object(dr));
        auto* sa = static_cast<ArrayInstance*>(ref_object(sr));
        if (d > da->length() || count > da->length() - d || s > sa->length() || count > sa->length() - s)
            return fail(Trap::ArrayOutOfBounds);
        copy_bytes<memmove_tag>(da->data() + d * da->element_bytes(), sa->data() + s * sa->element_bytes(), static_cast<std::size_t>(count * da->element_bytes()));
        sp -= 5;
        break;
    }
    case Op::ArrayInitData:
    case Op::ArrayInitElem: {
        std::uint32_t const segment = pc[1];
        pc += 2;
        std::uint64_t const count = u32(sp[-1]);
        std::uint64_t const s = u32(sp[-2]);
        std::uint64_t const d = u32(sp[-3]);
        Ref const r = sp[-4];
        if (r == 0)
            return fail(Trap::NullArray);
        auto* a = static_cast<ArrayInstance*>(ref_object(r));
        if (d > a->length() || count > a->length() - d)
            return fail(Trap::ArrayOutOfBounds);
        std::uint64_t const bytes = a->element_bytes();
        if (op == Op::ArrayInitData) {
            DataSegment const& seg = inst->module().data[segment];
            std::uint64_t const size = inst->data_dropped[segment] ? 0 : seg.data_size;
            if (s > size || count * bytes > size - s)
                return fail(Trap::MemoryOutOfBounds);
            copy_bytes<memcpy_tag>(a->data() + d * bytes, inst->module().bytes.data() + seg.data_offset + s, static_cast<std::size_t>(count * bytes));
        } else {
            std::vector<Ref> const& seg = inst->elements[segment];
            if (s > seg.size() || count > seg.size() - s)
                return fail(Trap::TableOutOfBounds);
            copy_bytes<memcpy_tag>(a->data() + d * bytes, seg.data() + s, static_cast<std::size_t>(count * sizeof(Ref)));
        }
        sp -= 4;
        break;
    }

    default:
        break;
    }
    return true;
}


Machine::Outcome Machine::run(std::size_t entry_depth)
{
    struct RunDepth {
        std::size_t& depth;
        std::size_t const outer;
        ~RunDepth() { depth = outer; }
    } const run_depth { m_run_depth, m_run_depth };
    m_run_depth = entry_depth;
    Code const* code = nullptr;
    Instance* inst = nullptr;
    std::uint64_t* fp = nullptr;
    std::uint32_t const* base = nullptr;
    auto load_frame = [&] {
        Frame const& fr = m_frames.back();
        code = fr.code;
        inst = fr.instance;
        fp = fr.fp;
        base = code->words.data();
    };
    load_frame();
    std::uint32_t const* pc = base;
    std::uint64_t* sp = fp + code->local_slots;
    std::uint32_t const* op_pc = pc;
    FunctionInstance* callee = nullptr;
    Trap trap = Trap::None;

#define SYNC()                                                         \
    do {                                                               \
        m_frames.back().pc = static_cast<std::uint32_t>(op_pc - base); \
        m_sp = sp;                                                     \
    } while (0)
#define TRAP(t)          \
    do {                 \
        trap = (t);      \
        goto trapped;    \
    } while (0)
#define BIN32(expr)                       \
    {                                     \
        std::uint32_t const b = u32(sp[-1]); \
        std::uint32_t const a = u32(sp[-2]); \
        --sp;                             \
        sp[-1] = static_cast<std::uint32_t>(expr); \
        break;                            \
    }
#define BIN64(expr)                       \
    {                                     \
        std::uint64_t const b = sp[-1];   \
        std::uint64_t const a = sp[-2];   \
        --sp;                             \
        sp[-1] = static_cast<std::uint64_t>(expr); \
        break;                            \
    }
#define CMP32(expr) BIN32((expr) ? 1u : 0u)
#define CMP64(expr)                       \
    {                                     \
        std::uint64_t const b = sp[-1];   \
        std::uint64_t const a = sp[-2];   \
        --sp;                             \
        sp[-1] = (expr) ? 1u : 0u;        \
        break;                            \
    }
#define FBIN32(expr)                      \
    {                                     \
        float const b = f32(sp[-1]);      \
        float const a = f32(sp[-2]);      \
        --sp;                             \
        sp[-1] = of_f32(expr);            \
        break;                            \
    }
#define FBIN64(expr)                      \
    {                                     \
        double const b = f64(sp[-1]);     \
        double const a = f64(sp[-2]);     \
        --sp;                             \
        sp[-1] = of_f64(expr);            \
        break;                            \
    }
#define FCMP32(expr)                      \
    {                                     \
        float const b = f32(sp[-1]);      \
        float const a = f32(sp[-2]);      \
        --sp;                             \
        sp[-1] = (expr) ? 1u : 0u;        \
        break;                            \
    }
#define FCMP64(expr)                      \
    {                                     \
        double const b = f64(sp[-1]);     \
        double const a = f64(sp[-2]);     \
        --sp;                             \
        sp[-1] = (expr) ? 1u : 0u;        \
        break;                            \
    }
#define UN(expr)                          \
    {                                     \
        std::uint64_t const a = sp[-1];   \
        sp[-1] = (expr);                  \
        break;                            \
    }
#define MEMARG()                                                           \
    MemoryInstance* const mem = inst->memories[pc[0]];                    \
    std::uint64_t const offset = pc[1] | (std::uint64_t { pc[2] } << 32); \
    pc += 3
#define LOAD(T, convert)                                                 \
    {                                                                    \
        MEMARG();                                                        \
        std::uint8_t const* p = effective(mem, sp[-1], offset, sizeof(T)); \
        if (p == nullptr)                                                \
            TRAP(Trap::MemoryOutOfBounds);                               \
        T const v = load<T>(p);                                          \
        sp[-1] = convert;                                                \
        break;                                                           \
    }
#define STORE(T, value)                                                  \
    {                                                                    \
        MEMARG();                                                        \
        std::uint8_t* p = effective(mem, sp[-2], offset, sizeof(T));     \
        if (p == nullptr)                                                \
            TRAP(Trap::MemoryOutOfBounds);                               \
        std::uint64_t const raw = sp[-1];                                \
        store<T>(p, value);                                              \
        sp -= 2;                                                         \
        (void)raw;                                                       \
        break;                                                           \
    }


// Run compiled code from pc for as long as there is some: entered at any
// instruction it compiled (at the height the validator gave it), it either
// returns (its frame popped, its results in the frame's first slots), and
// the caller's compiled code takes over where the call returns to, or
// hands an instruction to the interpreter, in whatever frame compiled
// calls had reached, which does it and then comes back here
// (`reenter_after`).
#define RUN_NATIVE()                                                                                       \
    do {                                                                                                   \
        while (code->native) {                                                                             \
            void const* const native_at = code->native->entry_at(static_cast<std::uint32_t>(pc - base),   \
                static_cast<std::uint32_t>(sp - fp));                                                      \
            if (native_at == nullptr)                                                                      \
                break;                                                                                     \
            jit::Exit ex;                                                                                  \
            ex.interrupt = &m_interrupt;                                                                   \
            ex.enter_at = native_at;                                                                       \
            ex.globals = inst->global_values.data();                                                       \
            ex.frames = &m_frames;                                                                         \
            ex.stack_end = m_stack_end;                                                                    \
            ex.instance = inst;                                                                            \
            ex.machine = this;                                                                             \
            ex.stack_limit = static_cast<char const*>(__builtin_frame_address(0)) - jit::native_stack_budget; \
            MemoryInstance* const m0 = inst->memories.empty() ? nullptr : inst->memories[0];               \
            jit::call_native(code->native->entry(), fp, m0 != nullptr ? m0->data() : nullptr, m0 != nullptr ? m0->byte_length() : 0, &ex); \
            if (ex.kind == jit::exit_return) {                                                             \
                std::uint64_t* const native_end = fp + code->result_slots;                                 \
                if (m_frames.size() == entry_depth)                                                        \
                    return Outcome::Ok;                                                                    \
                load_frame();                                                                              \
                std::uint32_t const at_call = m_frames.back().pc;                                          \
                pc = base + at_call + call_length(static_cast<Op>(base[at_call]));                         \
                sp = native_end;                                                                           \
            } else {                                                                                       \
                load_frame();                                                                              \
                pc = base + ex.pc;                                                                         \
                sp = fp + ex.height;                                                                       \
                reenter_after = pc;                                                                        \
                break;                                                                                     \
            }                                                                                              \
        }                                                                                                  \
    } while (0)
    // The instruction compiled code last handed over: once the interpreter
    // has moved past it, compiled code is tried again.
    std::uint32_t const* reenter_after = nullptr;
    if (m_resume != Resume::None) {
        // resume(): the innermost frame stands at the call that suspended.
        Resume const how = m_resume;
        m_resume = Resume::None;
        std::uint32_t const at = m_frames.back().pc;
        sp = m_resume_sp;
        if (how == Resume::Return) {
            pc = base + at + call_length(static_cast<Op>(base[at]));
        } else {
            pc = base + at;
            if (!unwind(entry_depth, pc, sp))
                return Outcome::Exception;
            load_frame();
        }
        RUN_NATIVE();
    } else if (pc == base) {
        RUN_NATIVE();
    }
    for (;;) {
        if (reenter_after != nullptr) [[unlikely]] {
            if (pc != reenter_after) {
                reenter_after = nullptr;
                RUN_NATIVE();
            }
        }
        op_pc = pc;
        Op const op = static_cast<Op>(*pc++);
#ifdef SASHFOLD_WASM_TRACE_OPS
        std::fprintf(stderr, "  %u %s sp=%td\n", static_cast<unsigned>(op_pc - base), op_name(op), sp - fp);
#endif
        switch (op) {
        // --- Control ---
        case Op::Unreachable:
            TRAP(Trap::Unreachable);
        case Op::Nop:
            break;
        case Op::Jump:
            if (pc[0] <= static_cast<std::uint32_t>(op_pc - base) && m_interrupt.load(std::memory_order_relaxed))
                TRAP(Trap::Interrupted);
            pc = base + pc[0];
            break;
        case Op::BrIfJump:
            if (u32(*--sp) != 0) {
                if (pc[0] <= static_cast<std::uint32_t>(op_pc - base) && m_interrupt.load(std::memory_order_relaxed))
                    TRAP(Trap::Interrupted);
                pc = base + pc[0];
            } else
                pc += 1;
            break;
        case Op::BrUnlessJump:
            if (u32(*--sp) == 0)
                pc = base + pc[0];
            else
                pc += 1;
            break;
        case Op::BrMove: {
            if (pc[0] <= static_cast<std::uint32_t>(op_pc - base) && m_interrupt.load(std::memory_order_relaxed))
                TRAP(Trap::Interrupted);
            std::uint32_t const keep = pc[2];
            std::uint64_t* const dst = fp + pc[1];
            std::memmove(dst, sp - keep, keep * sizeof(std::uint64_t));
            sp = dst + keep;
            pc = base + pc[0];
            break;
        }
        case Op::BrIfMove:
            if (u32(*--sp) != 0) {
                if (pc[0] <= static_cast<std::uint32_t>(op_pc - base) && m_interrupt.load(std::memory_order_relaxed))
                    TRAP(Trap::Interrupted);
                std::uint32_t const keep = pc[2];
                std::uint64_t* const dst = fp + pc[1];
                std::memmove(dst, sp - keep, keep * sizeof(std::uint64_t));
                sp = dst + keep;
                pc = base + pc[0];
            } else {
                pc += 3;
            }
            break;
        case Op::BrTableOp: {
            std::uint32_t const count = pc[0];
            std::uint32_t index = u32(*--sp);
            if (index > count)
                index = count;
            std::uint32_t const* entry = pc + 1 + index * 3;
            if (entry[0] <= static_cast<std::uint32_t>(op_pc - base) && m_interrupt.load(std::memory_order_relaxed))
                TRAP(Trap::Interrupted);
            std::uint32_t const keep = entry[2];
            std::uint64_t* const dst = fp + entry[1];
            if (dst != sp - keep)
                std::memmove(dst, sp - keep, keep * sizeof(std::uint64_t));
            sp = dst + keep;
            pc = base + entry[0];
            break;
        }
        case Op::ReturnOp: {
            std::uint32_t const n = pc[0];
            if (fp != sp - n)
                std::memmove(fp, sp - n, n * sizeof(std::uint64_t));
            std::uint64_t* const result_end = fp + n;
            m_frames.pop_back();
            if (m_frames.size() == entry_depth)
                return Outcome::Ok;
            load_frame();
            std::uint32_t const at = m_frames.back().pc;
            pc = base + at + call_length(static_cast<Op>(base[at]));
            sp = result_end;
            RUN_NATIVE();
            break;
        }
        case Op::CallOp:
            callee = inst->functions[pc[0]];
            SYNC();
            goto do_call;
        case Op::CallIndirectOp: {
            TableInstance* const table = inst->tables[pc[0]];
            std::uint32_t const type_id = pc[1];
            std::uint64_t const index = *--sp;
            if (index >= table->size())
                TRAP(Trap::UndefinedElement);
            Ref const r = table->get(index);
            if (r == 0)
                TRAP(Trap::UninitializedElement);
            callee = static_cast<FunctionInstance*>(ref_object(r));
            if (callee->type_id() != type_id && !TypeRegistry::the().is_subtype(callee->type_id(), type_id))
                TRAP(Trap::IndirectCallMismatch);
            SYNC();
            goto do_call;
        }
        case Op::CallRefOp: {
            Ref const r = *--sp;
            if (r == 0)
                TRAP(Trap::NullFunction);
            callee = static_cast<FunctionInstance*>(ref_object(r));
            SYNC();
            goto do_call;
        }
        case Op::ReturnCallOp:
            callee = inst->functions[pc[0]];
            SYNC();
            goto do_tail_call;
        case Op::ReturnCallIndirectOp: {
            TableInstance* const table = inst->tables[pc[0]];
            std::uint32_t const type_id = pc[1];
            std::uint64_t const index = *--sp;
            if (index >= table->size())
                TRAP(Trap::UndefinedElement);
            Ref const r = table->get(index);
            if (r == 0)
                TRAP(Trap::UninitializedElement);
            callee = static_cast<FunctionInstance*>(ref_object(r));
            if (callee->type_id() != type_id && !TypeRegistry::the().is_subtype(callee->type_id(), type_id))
                TRAP(Trap::IndirectCallMismatch);
            SYNC();
            goto do_tail_call;
        }
        case Op::ReturnCallRefOp: {
            Ref const r = *--sp;
            if (r == 0)
                TRAP(Trap::NullFunction);
            callee = static_cast<FunctionInstance*>(ref_object(r));
            SYNC();
            goto do_tail_call;
        }
        case Op::Throw: {
            TagInstance* const tag = inst->tags[pc[0]];
            std::uint32_t const n = TypeRegistry::the().get(tag->type_id()).param_slots;
            SYNC();
            throw_exception(tag, sp - n);
            goto thrown;
        }
        case Op::ThrowRef: {
            Ref const r = *--sp;
            if (r == 0)
                TRAP(Trap::NullReference);
            SYNC();
            m_exception = static_cast<ExceptionInstance*>(ref_object(r));
            goto thrown;
        }

        // --- Parametric and variables ---
        case Op::Drop1:
            --sp;
            break;
        case Op::Drop2:
            sp -= 2;
            break;
        case Op::Select1: {
            std::uint32_t const c = u32(sp[-1]);
            sp -= 2;
            if (c == 0)
                sp[-1] = sp[0];
            break;
        }
        case Op::Select2: {
            std::uint32_t const c = u32(sp[-1]);
            sp -= 3;
            if (c == 0) {
                sp[-2] = sp[0];
                sp[-1] = sp[1];
            }
            break;
        }
        case Op::LocalGet1:
            *sp++ = fp[pc[0]];
            pc += 1;
            break;
        case Op::LocalGet2:
            sp[0] = fp[pc[0]];
            sp[1] = fp[pc[0] + 1];
            sp += 2;
            pc += 1;
            break;
        case Op::LocalSet1:
            fp[pc[0]] = *--sp;
            pc += 1;
            break;
        case Op::LocalSet2:
            sp -= 2;
            fp[pc[0]] = sp[0];
            fp[pc[0] + 1] = sp[1];
            pc += 1;
            break;
        case Op::LocalTee1:
            fp[pc[0]] = sp[-1];
            pc += 1;
            break;
        case Op::LocalTee2:
            fp[pc[0]] = sp[-2];
            fp[pc[0] + 1] = sp[-1];
            pc += 1;
            break;
        case Op::GlobalGet1:
            *sp++ = inst->globals[pc[0]]->value()[0];
            pc += 1;
            break;
        case Op::GlobalGet2: {
            std::uint64_t const* v = inst->globals[pc[0]]->value();
            sp[0] = v[0];
            sp[1] = v[1];
            sp += 2;
            pc += 1;
            break;
        }
        case Op::GlobalSet1:
            inst->globals[pc[0]]->value()[0] = *--sp;
            pc += 1;
            break;
        case Op::GlobalSet2: {
            std::uint64_t* v = inst->globals[pc[0]]->value();
            sp -= 2;
            v[0] = sp[0];
            v[1] = sp[1];
            pc += 1;
            break;
        }

        // --- Tables ---
        case Op::TableGet: {
            TableInstance* const t = inst->tables[pc[0]];
            pc += 1;
            std::uint64_t const i = sp[-1];
            if (i >= t->size())
                TRAP(Trap::TableOutOfBounds);
            sp[-1] = t->get(i);
            break;
        }
        case Op::TableSet: {
            TableInstance* const t = inst->tables[pc[0]];
            pc += 1;
            std::uint64_t const i = sp[-2];
            if (i >= t->size())
                TRAP(Trap::TableOutOfBounds);
            t->set(i, sp[-1]);
            sp -= 2;
            break;
        }
        case Op::TableSize: {
            TableInstance* const t = inst->tables[pc[0]];
            pc += 1;
            *sp++ = t->size();
            break;
        }
        case Op::TableGrow: {
            TableInstance* const t = inst->tables[pc[0]];
            pc += 1;
            std::uint64_t const delta = sp[-1];
            Ref const init = sp[-2];
            std::uint64_t const old = t->grow(delta, init);
            --sp;
            sp[-1] = t->type().limits.is64 ? old : (old == ~std::uint64_t { 0 } ? 0xFFFFFFFFull : old);
            break;
        }
        case Op::TableFill: {
            TableInstance* const t = inst->tables[pc[0]];
            pc += 1;
            std::uint64_t const n = sp[-1];
            Ref const value = sp[-2];
            std::uint64_t const i = sp[-3];
            sp -= 3;
            if (i > t->size() || n > t->size() - i)
                TRAP(Trap::TableOutOfBounds);
            std::fill(t->data() + i, t->data() + i + n, value);
            break;
        }
        case Op::TableCopy: {
            TableInstance* const dst_table = inst->tables[pc[0]];
            TableInstance* const src_table = inst->tables[pc[1]];
            pc += 2;
            std::uint64_t const n = sp[-1];
            std::uint64_t const s = sp[-2];
            std::uint64_t const d = sp[-3];
            sp -= 3;
            if (s > src_table->size() || n > src_table->size() - s || d > dst_table->size() || n > dst_table->size() - d)
                TRAP(Trap::TableOutOfBounds);
            copy_bytes<memmove_tag>(dst_table->data() + d, src_table->data() + s, n * sizeof(Ref));
            break;
        }
        case Op::TableInit: {
            TableInstance* const t = inst->tables[pc[0]];
            std::vector<Ref> const& seg = inst->elements[pc[1]];
            pc += 2;
            std::uint64_t const n = u32(sp[-1]);
            std::uint64_t const s = u32(sp[-2]);
            std::uint64_t const d = sp[-3];
            sp -= 3;
            if (s > seg.size() || n > seg.size() - s || d > t->size() || n > t->size() - d)
                TRAP(Trap::TableOutOfBounds);
            std::copy(seg.begin() + static_cast<std::ptrdiff_t>(s), seg.begin() + static_cast<std::ptrdiff_t>(s + n), t->data() + d);
            break;
        }
        case Op::ElemDrop:
            std::vector<Ref>().swap(inst->elements[pc[0]]);
            pc += 1;
            break;

        // --- Memory ---
        case Op::I32Load:
            LOAD(std::uint32_t, std::uint64_t { v })
        case Op::I64Load:
            LOAD(std::uint64_t, v)
        case Op::F32Load:
            LOAD(std::uint32_t, std::uint64_t { v })
        case Op::F64Load:
            LOAD(std::uint64_t, v)
        case Op::I32Load8S:
            LOAD(std::int8_t, of_i32(v))
        case Op::I32Load8U:
            LOAD(std::uint8_t, std::uint64_t { v })
        case Op::I32Load16S:
            LOAD(std::int16_t, of_i32(v))
        case Op::I32Load16U:
            LOAD(std::uint16_t, std::uint64_t { v })
        case Op::I64Load8S:
            LOAD(std::int8_t, static_cast<std::uint64_t>(static_cast<std::int64_t>(v)))
        case Op::I64Load8U:
            LOAD(std::uint8_t, std::uint64_t { v })
        case Op::I64Load16S:
            LOAD(std::int16_t, static_cast<std::uint64_t>(static_cast<std::int64_t>(v)))
        case Op::I64Load16U:
            LOAD(std::uint16_t, std::uint64_t { v })
        case Op::I64Load32S:
            LOAD(std::int32_t, static_cast<std::uint64_t>(static_cast<std::int64_t>(v)))
        case Op::I64Load32U:
            LOAD(std::uint32_t, std::uint64_t { v })
        case Op::I32Store:
        case Op::F32Store:
            STORE(std::uint32_t, static_cast<std::uint32_t>(raw))
        case Op::I64Store:
        case Op::F64Store:
            STORE(std::uint64_t, raw)
        case Op::I32Store8:
        case Op::I64Store8:
            STORE(std::uint8_t, static_cast<std::uint8_t>(raw))
        case Op::I32Store16:
        case Op::I64Store16:
            STORE(std::uint16_t, static_cast<std::uint16_t>(raw))
        case Op::I64Store32:
            STORE(std::uint32_t, static_cast<std::uint32_t>(raw))
        case Op::MemorySize: {
            MemoryInstance* const m = inst->memories[pc[0]];
            pc += 1;
            *sp++ = m->pages();
            break;
        }
        case Op::MemoryGrow: {
            MemoryInstance* const m = inst->memories[pc[0]];
            pc += 1;
            std::uint64_t const old = m->grow(sp[-1]);
            sp[-1] = m->type().limits.is64 ? old : (old == ~std::uint64_t { 0 } ? 0xFFFFFFFFull : old);
            break;
        }
        case Op::MemoryFill: {
            MemoryInstance* const m = inst->memories[pc[0]];
            pc += 1;
            std::uint64_t const n = sp[-1];
            std::uint8_t const value = static_cast<std::uint8_t>(sp[-2]);
            std::uint64_t const d = sp[-3];
            sp -= 3;
            std::uint64_t const length = m->byte_length();
            if (d > length || n > length - d)
                TRAP(Trap::MemoryOutOfBounds);
            std::memset(m->data() + d, value, static_cast<std::size_t>(n));
            break;
        }
        case Op::MemoryCopy: {
            MemoryInstance* const dm = inst->memories[pc[0]];
            MemoryInstance* const sm = inst->memories[pc[1]];
            pc += 2;
            std::uint64_t const n = sp[-1];
            std::uint64_t const s = sp[-2];
            std::uint64_t const d = sp[-3];
            sp -= 3;
            if (s > sm->byte_length() || n > sm->byte_length() - s || d > dm->byte_length() || n > dm->byte_length() - d)
                TRAP(Trap::MemoryOutOfBounds);
            std::memmove(dm->data() + d, sm->data() + s, static_cast<std::size_t>(n));
            break;
        }
        case Op::MemoryInit: {
            MemoryInstance* const m = inst->memories[pc[0]];
            std::uint32_t const d = pc[1];
            pc += 2;
            std::uint64_t const n = u32(sp[-1]);
            std::uint64_t const s = u32(sp[-2]);
            std::uint64_t const at = sp[-3];
            sp -= 3;
            DataSegment seg = inst->module().data[d];
            if (inst->data_dropped[d])
                seg.data_size = 0;
            if (!memory_init(*m, inst->module(), seg, at, s, n))
                TRAP(Trap::MemoryOutOfBounds);
            break;
        }
        case Op::DataDrop:
            inst->data_dropped[pc[0]] = true;
            pc += 1;
            break;

        // --- Constants and numbers ---
        case Op::I32Const:
            *sp++ = pc[0];
            pc += 1;
            break;
        case Op::F32Const:
            *sp++ = pc[0];
            pc += 1;
            break;
        case Op::I64Const:
        case Op::F64Const:
            *sp++ = pc[0] | (std::uint64_t { pc[1] } << 32);
            pc += 2;
            break;

        case Op::I32Eqz:
            UN(u32(a) == 0 ? 1u : 0u)
        case Op::I32Eq:
            CMP32(a == b)
        case Op::I32Ne:
            CMP32(a != b)
        case Op::I32LtS:
            CMP32(static_cast<std::int32_t>(a) < static_cast<std::int32_t>(b))
        case Op::I32LtU:
            CMP32(a < b)
        case Op::I32GtS:
            CMP32(static_cast<std::int32_t>(a) > static_cast<std::int32_t>(b))
        case Op::I32GtU:
            CMP32(a > b)
        case Op::I32LeS:
            CMP32(static_cast<std::int32_t>(a) <= static_cast<std::int32_t>(b))
        case Op::I32LeU:
            CMP32(a <= b)
        case Op::I32GeS:
            CMP32(static_cast<std::int32_t>(a) >= static_cast<std::int32_t>(b))
        case Op::I32GeU:
            CMP32(a >= b)
        case Op::I64Eqz:
            UN(a == 0 ? 1u : 0u)
        case Op::I64Eq:
            CMP64(a == b)
        case Op::I64Ne:
            CMP64(a != b)
        case Op::I64LtS:
            CMP64(s64(a) < s64(b))
        case Op::I64LtU:
            CMP64(a < b)
        case Op::I64GtS:
            CMP64(s64(a) > s64(b))
        case Op::I64GtU:
            CMP64(a > b)
        case Op::I64LeS:
            CMP64(s64(a) <= s64(b))
        case Op::I64LeU:
            CMP64(a <= b)
        case Op::I64GeS:
            CMP64(s64(a) >= s64(b))
        case Op::I64GeU:
            CMP64(a >= b)
        case Op::F32Eq:
            FCMP32(a == b)
        case Op::F32Ne:
            FCMP32(a != b)
        case Op::F32Lt:
            FCMP32(a < b)
        case Op::F32Gt:
            FCMP32(a > b)
        case Op::F32Le:
            FCMP32(a <= b)
        case Op::F32Ge:
            FCMP32(a >= b)
        case Op::F64Eq:
            FCMP64(a == b)
        case Op::F64Ne:
            FCMP64(a != b)
        case Op::F64Lt:
            FCMP64(a < b)
        case Op::F64Gt:
            FCMP64(a > b)
        case Op::F64Le:
            FCMP64(a <= b)
        case Op::F64Ge:
            FCMP64(a >= b)

        case Op::I32Clz:
            UN(static_cast<std::uint64_t>(std::countl_zero(u32(a))))
        case Op::I32Ctz:
            UN(static_cast<std::uint64_t>(std::countr_zero(u32(a))))
        case Op::I32Popcnt:
            UN(static_cast<std::uint64_t>(std::popcount(u32(a))))
        case Op::I32Add:
            BIN32(a + b)
        case Op::I32Sub:
            BIN32(a - b)
        case Op::I32Mul:
            BIN32(a * b)
        case Op::I32DivS: {
            std::int32_t const b = s32(sp[-1]);
            std::int32_t const a = s32(sp[-2]);
            if (b == 0)
                TRAP(Trap::DivideByZero);
            if (a == std::numeric_limits<std::int32_t>::min() && b == -1)
                TRAP(Trap::IntegerOverflow);
            --sp;
            sp[-1] = of_i32(a / b);
            break;
        }
        case Op::I32DivU: {
            std::uint32_t const b = u32(sp[-1]);
            std::uint32_t const a = u32(sp[-2]);
            if (b == 0)
                TRAP(Trap::DivideByZero);
            --sp;
            sp[-1] = a / b;
            break;
        }
        case Op::I32RemS: {
            std::int32_t const b = s32(sp[-1]);
            std::int32_t const a = s32(sp[-2]);
            if (b == 0)
                TRAP(Trap::DivideByZero);
            --sp;
            sp[-1] = b == -1 ? 0 : of_i32(a % b);
            break;
        }
        case Op::I32RemU: {
            std::uint32_t const b = u32(sp[-1]);
            std::uint32_t const a = u32(sp[-2]);
            if (b == 0)
                TRAP(Trap::DivideByZero);
            --sp;
            sp[-1] = a % b;
            break;
        }
        case Op::I32And:
            BIN32(a & b)
        case Op::I32Or:
            BIN32(a | b)
        case Op::I32Xor:
            BIN32(a ^ b)
        case Op::I32Shl:
            BIN32(a << (b & 31))
        case Op::I32ShrS:
            BIN32(static_cast<std::uint32_t>(static_cast<std::int32_t>(a) >> (b & 31)))
        case Op::I32ShrU:
            BIN32(a >> (b & 31))
        case Op::I32Rotl:
            BIN32(std::rotl(a, static_cast<int>(b & 31)))
        case Op::I32Rotr:
            BIN32(std::rotr(a, static_cast<int>(b & 31)))

        case Op::I64Clz:
            UN(static_cast<std::uint64_t>(std::countl_zero(a)))
        case Op::I64Ctz:
            UN(static_cast<std::uint64_t>(std::countr_zero(a)))
        case Op::I64Popcnt:
            UN(static_cast<std::uint64_t>(std::popcount(a)))
        case Op::I64Add:
            BIN64(a + b)
        case Op::I64Sub:
            BIN64(a - b)
        case Op::I64Mul:
            BIN64(a * b)
        case Op::I64DivS: {
            std::int64_t const b = s64(sp[-1]);
            std::int64_t const a = s64(sp[-2]);
            if (b == 0)
                TRAP(Trap::DivideByZero);
            if (a == std::numeric_limits<std::int64_t>::min() && b == -1)
                TRAP(Trap::IntegerOverflow);
            --sp;
            sp[-1] = static_cast<std::uint64_t>(a / b);
            break;
        }
        case Op::I64DivU: {
            std::uint64_t const b = sp[-1];
            std::uint64_t const a = sp[-2];
            if (b == 0)
                TRAP(Trap::DivideByZero);
            --sp;
            sp[-1] = a / b;
            break;
        }
        case Op::I64RemS: {
            std::int64_t const b = s64(sp[-1]);
            std::int64_t const a = s64(sp[-2]);
            if (b == 0)
                TRAP(Trap::DivideByZero);
            --sp;
            sp[-1] = b == -1 ? 0 : static_cast<std::uint64_t>(a % b);
            break;
        }
        case Op::I64RemU: {
            std::uint64_t const b = sp[-1];
            std::uint64_t const a = sp[-2];
            if (b == 0)
                TRAP(Trap::DivideByZero);
            --sp;
            sp[-1] = a % b;
            break;
        }
        case Op::I64And:
            BIN64(a & b)
        case Op::I64Or:
            BIN64(a | b)
        case Op::I64Xor:
            BIN64(a ^ b)
        case Op::I64Shl:
            BIN64(a << (b & 63))
        case Op::I64ShrS:
            BIN64(static_cast<std::uint64_t>(s64(a) >> (b & 63)))
        case Op::I64ShrU:
            BIN64(a >> (b & 63))
        case Op::I64Rotl:
            BIN64(std::rotl(a, static_cast<int>(b & 63)))
        case Op::I64Rotr:
            BIN64(std::rotr(a, static_cast<int>(b & 63)))

        case Op::F32Abs:
            UN(a & 0x7FFFFFFFu)
        case Op::F32Neg:
            UN((a ^ 0x80000000u) & 0xFFFFFFFFu)
        case Op::F32Ceil:
            UN(of_f32(wasm_round(f32(a), [](auto x) { return std::ceil(x); })))
        case Op::F32Floor:
            UN(of_f32(wasm_round(f32(a), [](auto x) { return std::floor(x); })))
        case Op::F32Trunc:
            UN(of_f32(wasm_round(f32(a), [](auto x) { return std::trunc(x); })))
        case Op::F32Nearest:
            UN(of_f32(wasm_nearest(f32(a))))
        case Op::F32Sqrt:
            UN(of_f32(std::sqrt(f32(a))))
        case Op::F32Add:
            FBIN32(a + b)
        case Op::F32Sub:
            FBIN32(a - b)
        case Op::F32Mul:
            FBIN32(a * b)
        case Op::F32Div:
            FBIN32(a / b)
        case Op::F32Min:
            FBIN32(wasm_min(a, b))
        case Op::F32Max:
            FBIN32(wasm_max(a, b))
        case Op::F32Copysign: {
            std::uint32_t const b = u32(sp[-1]);
            std::uint32_t const a = u32(sp[-2]);
            --sp;
            sp[-1] = (a & 0x7FFFFFFFu) | (b & 0x80000000u);
            break;
        }
        case Op::F64Abs:
            UN(a & 0x7FFFFFFFFFFFFFFFull)
        case Op::F64Neg:
            UN(a ^ 0x8000000000000000ull)
        case Op::F64Ceil:
            UN(of_f64(wasm_round(f64(a), [](auto x) { return std::ceil(x); })))
        case Op::F64Floor:
            UN(of_f64(wasm_round(f64(a), [](auto x) { return std::floor(x); })))
        case Op::F64Trunc:
            UN(of_f64(wasm_round(f64(a), [](auto x) { return std::trunc(x); })))
        case Op::F64Nearest:
            UN(of_f64(wasm_nearest(f64(a))))
        case Op::F64Sqrt:
            UN(of_f64(std::sqrt(f64(a))))
        case Op::F64Add:
            FBIN64(a + b)
        case Op::F64Sub:
            FBIN64(a - b)
        case Op::F64Mul:
            FBIN64(a * b)
        case Op::F64Div:
            FBIN64(a / b)
        case Op::F64Min:
            FBIN64(wasm_min(a, b))
        case Op::F64Max:
            FBIN64(wasm_max(a, b))
        case Op::F64Copysign: {
            std::uint64_t const b = sp[-1];
            std::uint64_t const a = sp[-2];
            --sp;
            sp[-1] = (a & 0x7FFFFFFFFFFFFFFFull) | (b & 0x8000000000000000ull);
            break;
        }

        case Op::I32WrapI64:
            UN(a & 0xFFFFFFFFu)
        case Op::I32TruncF32S: {
            std::int32_t v = 0;
            if (!trunc_checked(f32(sp[-1]), v, trap))
                goto trapped;
            sp[-1] = of_i32(v);
            break;
        }
        case Op::I32TruncF32U: {
            std::uint32_t v = 0;
            if (!trunc_checked(f32(sp[-1]), v, trap))
                goto trapped;
            sp[-1] = v;
            break;
        }
        case Op::I32TruncF64S: {
            std::int32_t v = 0;
            if (!trunc_checked(f64(sp[-1]), v, trap))
                goto trapped;
            sp[-1] = of_i32(v);
            break;
        }
        case Op::I32TruncF64U: {
            std::uint32_t v = 0;
            if (!trunc_checked(f64(sp[-1]), v, trap))
                goto trapped;
            sp[-1] = v;
            break;
        }
        case Op::I64ExtendI32S:
            UN(static_cast<std::uint64_t>(static_cast<std::int64_t>(s32(a))))
        case Op::I64ExtendI32U:
            UN(a & 0xFFFFFFFFu)
        case Op::I64TruncF32S: {
            std::int64_t v = 0;
            if (!trunc_checked(f32(sp[-1]), v, trap))
                goto trapped;
            sp[-1] = static_cast<std::uint64_t>(v);
            break;
        }
        case Op::I64TruncF32U: {
            std::uint64_t v = 0;
            if (!trunc_checked(f32(sp[-1]), v, trap))
                goto trapped;
            sp[-1] = v;
            break;
        }
        case Op::I64TruncF64S: {
            std::int64_t v = 0;
            if (!trunc_checked(f64(sp[-1]), v, trap))
                goto trapped;
            sp[-1] = static_cast<std::uint64_t>(v);
            break;
        }
        case Op::I64TruncF64U: {
            std::uint64_t v = 0;
            if (!trunc_checked(f64(sp[-1]), v, trap))
                goto trapped;
            sp[-1] = v;
            break;
        }
        case Op::F32ConvertI32S:
            UN(of_f32(static_cast<float>(s32(a))))
        case Op::F32ConvertI32U:
            UN(of_f32(static_cast<float>(u32(a))))
        case Op::F32ConvertI64S:
            UN(of_f32(static_cast<float>(s64(a))))
        case Op::F32ConvertI64U:
            UN(of_f32(static_cast<float>(a)))
        case Op::F32DemoteF64:
            UN(of_f32(static_cast<float>(f64(a))))
        case Op::F64ConvertI32S:
            UN(of_f64(static_cast<double>(s32(a))))
        case Op::F64ConvertI32U:
            UN(of_f64(static_cast<double>(u32(a))))
        case Op::F64ConvertI64S:
            UN(of_f64(static_cast<double>(s64(a))))
        case Op::F64ConvertI64U:
            UN(of_f64(static_cast<double>(a)))
        case Op::F64PromoteF32:
            UN(of_f64(static_cast<double>(f32(a))))
        case Op::I32ReinterpretF32:
        case Op::F32ReinterpretI32:
        case Op::I64ReinterpretF64:
        case Op::F64ReinterpretI64:
            break;
        case Op::I32Extend8S:
            UN(of_i32(static_cast<std::int8_t>(a)))
        case Op::I32Extend16S:
            UN(of_i32(static_cast<std::int16_t>(a)))
        case Op::I64Extend8S:
            UN(static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int8_t>(a))))
        case Op::I64Extend16S:
            UN(static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int16_t>(a))))
        case Op::I64Extend32S:
            UN(static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(a))))
        case Op::I32TruncSatF32S:
            UN(of_i32(trunc_sat<std::int32_t>(f32(a))))
        case Op::I32TruncSatF32U:
            UN(std::uint64_t { trunc_sat<std::uint32_t>(f32(a)) })
        case Op::I32TruncSatF64S:
            UN(of_i32(trunc_sat<std::int32_t>(f64(a))))
        case Op::I32TruncSatF64U:
            UN(std::uint64_t { trunc_sat<std::uint32_t>(f64(a)) })
        case Op::I64TruncSatF32S:
            UN(static_cast<std::uint64_t>(trunc_sat<std::int64_t>(f32(a))))
        case Op::I64TruncSatF32U:
            UN(trunc_sat<std::uint64_t>(f32(a)))
        case Op::I64TruncSatF64S:
            UN(static_cast<std::uint64_t>(trunc_sat<std::int64_t>(f64(a))))
        case Op::I64TruncSatF64U:
            UN(trunc_sat<std::uint64_t>(f64(a)))

        // --- Wide arithmetic ---
        case Op::I64Add128: {
            std::uint64_t const lo = sp[-4] + sp[-2];
            std::uint64_t const hi = sp[-3] + sp[-1] + (lo < sp[-4] ? 1u : 0u);
            sp -= 2;
            sp[-2] = lo;
            sp[-1] = hi;
            break;
        }
        case Op::I64Sub128: {
            std::uint64_t const lo = sp[-4] - sp[-2];
            std::uint64_t const hi = sp[-3] - sp[-1] - (sp[-4] < sp[-2] ? 1u : 0u);
            sp -= 2;
            sp[-2] = lo;
            sp[-1] = hi;
            break;
        }
        case Op::I64MulWideS:
        case Op::I64MulWideU: {
            std::uint64_t const a = sp[-2];
            std::uint64_t const b = sp[-1];
            // The unsigned 128-bit product from 32-bit halves.
            std::uint64_t const a0 = a & 0xFFFFFFFFu, a1 = a >> 32, b0 = b & 0xFFFFFFFFu, b1 = b >> 32;
            std::uint64_t const p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
            std::uint64_t const middle = (p00 >> 32) + (p01 & 0xFFFFFFFFu) + (p10 & 0xFFFFFFFFu);
            std::uint64_t const lo = (middle << 32) | (p00 & 0xFFFFFFFFu);
            std::uint64_t hi = p11 + (p01 >> 32) + (p10 >> 32) + (middle >> 32);
            if (op == Op::I64MulWideS) {
                // Two's complement: subtract the other operand for each negative one.
                if (s64(a) < 0)
                    hi -= b;
                if (s64(b) < 0)
                    hi -= a;
            }
            sp[-2] = lo;
            sp[-1] = hi;
            break;
        }

        // --- References ---
        case Op::BrOnNullOp:
            if (sp[-1] == 0) {
                --sp;
                std::uint32_t const keep = pc[2];
                std::uint64_t* const dst = fp + pc[1];
                if (dst != sp - keep)
                    std::memmove(dst, sp - keep, keep * sizeof(std::uint64_t));
                sp = dst + keep;
                pc = base + pc[0];
            } else {
                pc += 3;
            }
            break;
        case Op::BrOnNonNullOp:
            if (sp[-1] != 0) {
                std::uint32_t const keep = pc[2];
                std::uint64_t* const dst = fp + pc[1];
                if (dst != sp - keep)
                    std::memmove(dst, sp - keep, keep * sizeof(std::uint64_t));
                sp = dst + keep;
                pc = base + pc[0];
            } else {
                --sp;
                pc += 3;
            }
            break;
        case Op::BrOnCastOp: {
            // target dst keep fail null is_index heap
            Ref const r = sp[-1];
            bool const matches = r == 0 ? pc[4] != 0 : ref_matches(r, pc[5] != 0, pc[6]);
            bool const take = pc[3] != 0 ? !matches : matches;
            if (take) {
                std::uint32_t const keep = pc[2];
                std::uint64_t* const dst = fp + pc[1];
                if (dst != sp - keep)
                    std::memmove(dst, sp - keep, keep * sizeof(std::uint64_t));
                sp = dst + keep;
                pc = base + pc[0];
            } else {
                pc += 7;
            }
            break;
        }
        // --- References, i31, structs and arrays: execute_aggregate, which compiled code calls too ---
        case Op::RefNull:
        case Op::RefIsNull:
        case Op::RefFunc:
        case Op::RefEq:
        case Op::RefAsNonNull:
        case Op::RefTest:
        case Op::RefCast:
        case Op::AnyConvertExtern:
        case Op::ExternConvertAny:
        case Op::RefI31:
        case Op::I31GetS:
        case Op::I31GetU:
        case Op::StructNew:
        case Op::StructNewDefault:
        case Op::StructGet:
        case Op::StructGetS:
        case Op::StructGetU:
        case Op::StructSet:
        case Op::ArrayNew:
        case Op::ArrayNewDefault:
        case Op::ArrayNewFixed:
        case Op::ArrayNewData:
        case Op::ArrayNewElem:
        case Op::ArrayGet:
        case Op::ArrayGetS:
        case Op::ArrayGetU:
        case Op::ArraySet:
        case Op::ArrayLen:
        case Op::ArrayFill:
        case Op::ArrayCopy:
        case Op::ArrayInitData:
        case Op::ArrayInitElem:
            if (!execute_aggregate(op, pc, sp, inst, static_cast<std::uint32_t>(op_pc - base), trap))
                goto trapped;
            break;

        // --- Atomics (threads): sequentially consistent on any memory ---
        case Op::AtomicFence: {
#if defined(__SANITIZE_THREAD__)
            // ThreadSanitizer models no standalone fences (GCC refuses
            // them): a sequentially consistent read-modify-write orders
            // the same way and is one it sees.
            static std::atomic<int> fence_word { 0 };
            fence_word.fetch_add(0, std::memory_order_seq_cst);
#else
            std::atomic_thread_fence(std::memory_order_seq_cst);
#endif
            break;
        }
        case Op::MemoryAtomicNotify: {
            MEMARG();
            std::uint8_t* p = effective(mem, sp[-2], offset, 4);
            if (p == nullptr)
                TRAP(Trap::MemoryOutOfBounds);
            if (((sp[-2] + offset) & 3) != 0)
                TRAP(Trap::UnalignedAtomic);
            std::uint32_t const count = u32(sp[-1]);
            --sp;
            // An unshared memory has no waiters (threads proposal).
            sp[-1] = mem->type().limits.shared ? js::waiters::notify(p, count) : 0u;
            break;
        }
        case Op::MemoryAtomicWait32:
        case Op::MemoryAtomicWait64: {
            MEMARG();
            std::uint64_t const size = op == Op::MemoryAtomicWait32 ? 4 : 8;
            std::uint8_t* p = effective(mem, sp[-3], offset, size);
            if (p == nullptr)
                TRAP(Trap::MemoryOutOfBounds);
            if (((sp[-3] + offset) & (size - 1)) != 0)
                TRAP(Trap::UnalignedAtomic);
            if (!mem->type().limits.shared)
                TRAP(Trap::ExpectedSharedMemory);
            if (!can_block)
                TRAP(Trap::CannotBlock);
            std::uint64_t const expected = sp[-2];
            std::int64_t const timeout_ns = s64(sp[-1]);
            double const timeout_ms = timeout_ns < 0 ? std::numeric_limits<double>::infinity() : static_cast<double>(timeout_ns) / 1e6;
            js::waiters::WaitResult const r = js::waiters::wait(
                p,
                [&] {
                    return size == 4 ? std::atomic_ref<std::uint32_t>(*reinterpret_cast<std::uint32_t*>(p)).load() == u32(expected)
                                     : std::atomic_ref<std::uint64_t>(*reinterpret_cast<std::uint64_t*>(p)).load() == expected;
                },
                timeout_ms);
            sp -= 2;
            // 0 "ok", 1 "not-equal", 2 "timed-out".
            sp[-1] = r == js::waiters::WaitResult::Ok ? 0u : r == js::waiters::WaitResult::NotEqual ? 1u : 2u;
            break;
        }
        default:
            if (op >= Op::I32AtomicLoad && op <= Op::I64AtomicRmw32CmpxchgU) {
                MEMARG();
                auto const sub = static_cast<std::uint32_t>(op) - static_cast<std::uint32_t>(Op::I32AtomicLoad) + 0x10;
                static std::uint8_t const widths[] = { 4, 8, 1, 2, 1, 2, 4 };
                std::uint64_t size = 0;
                int shape = 0; // 0 load, 1 store, 2 rmw, 3 cmpxchg
                std::uint32_t rmw = 0;
                if (sub <= 0x16) {
                    size = widths[sub - 0x10];
                } else if (sub <= 0x1D) {
                    size = widths[sub - 0x17];
                    shape = 1;
                } else {
                    size = widths[(sub - 0x1E) % 7];
                    rmw = (sub - 0x1E) / 7; // add sub and or xor xchg cmpxchg
                    shape = rmw == 6 ? 3 : 2;
                }
                int const operands = shape == 0 ? 1 : shape == 3 ? 3 : 2;
                std::uint64_t const address = sp[-operands];
                std::uint8_t* p = effective(mem, address, offset, size);
                if (p == nullptr)
                    TRAP(Trap::MemoryOutOfBounds);
                if (((address + offset) & (size - 1)) != 0)
                    TRAP(Trap::UnalignedAtomic);
                auto rmw_op = [&]<typename T>(T* cell) -> std::uint64_t {
                    std::atomic_ref<T> a(*cell);
                    if (shape == 0)
                        return a.load();
                    T const v = static_cast<T>(sp[-1]);
                    if (shape == 1) {
                        a.store(v);
                        return 0;
                    }
                    if (shape == 3) {
                        T expected = static_cast<T>(sp[-2]);
                        a.compare_exchange_strong(expected, v);
                        return expected;
                    }
                    switch (rmw) {
                    case 0:
                        return a.fetch_add(v);
                    case 1:
                        return a.fetch_sub(v);
                    case 2:
                        return a.fetch_and(v);
                    case 3:
                        return a.fetch_or(v);
                    case 4:
                        return a.fetch_xor(v);
                    default:
                        return a.exchange(v);
                    }
                };
                std::uint64_t result = 0;
                switch (size) {
                case 1:
                    result = rmw_op(reinterpret_cast<std::uint8_t*>(p));
                    break;
                case 2:
                    result = rmw_op(reinterpret_cast<std::uint16_t*>(p));
                    break;
                case 4:
                    result = rmw_op(reinterpret_cast<std::uint32_t*>(p));
                    break;
                default:
                    result = rmw_op(reinterpret_cast<std::uint64_t*>(p));
                    break;
                }
                sp -= operands;
                if (shape != 1)
                    *sp++ = result;
                break;
            }
            if (!execute_simd(op, pc, sp, inst, trap))
                goto trapped;
            break;
        }
        continue;

    do_call: {
        TypeDef const& t = TypeRegistry::the().get(callee->type_id());
        std::uint64_t* const args = sp - t.param_slots;
        if (callee->is_host()) {
            if (!call_host(*callee, args)) {
                if (m_exception != nullptr)
                    goto thrown;
                trap = m_trap;
                goto trapped;
            }
            if (m_suspend_on != nullptr) {
                // Only the innermost activation, and a promising one, may
                // be suspended: anything else has JavaScript frames in between.
                if (m_activations.empty() || !m_activations.back().promising || m_activations.back().depth != entry_depth) {
                    m_suspend_on = nullptr;
                    trap = Trap::SuspendError;
                    goto trapped;
                }
                suspend(entry_depth, args, callee);
                return Outcome::Suspend;
            }
            sp = args + t.result_slots;
            pc = op_pc + call_length(static_cast<Op>(*op_pc));
            continue;
        }
        if (!enter(*callee, args)) {
            trap = m_trap;
            goto trapped;
        }
        load_frame();
        pc = base;
        sp = fp + code->local_slots;
        RUN_NATIVE();
        continue;
    }

    do_tail_call: {
        TypeDef const& t = TypeRegistry::the().get(callee->type_id());
        std::uint64_t* const args = sp - t.param_slots;
        if (callee->is_host()) {
            if (!call_host(*callee, args)) {
                if (m_exception != nullptr)
                    goto thrown;
                trap = m_trap;
                goto trapped;
            }
            // Return its results as this frame's.
            std::uint32_t const n = t.result_slots;
            std::memmove(fp, args, n * sizeof(std::uint64_t));
            std::uint64_t* const result_end = fp + n;
            m_frames.pop_back();
            if (m_frames.size() == entry_depth)
                return Outcome::Ok;
            load_frame();
            std::uint32_t const at = m_frames.back().pc;
            pc = base + at + call_length(static_cast<Op>(base[at]));
            sp = result_end;
            continue;
        }
        Code const* const next = callee->code();
        if (fp + next->max_slots > m_stack_end) {
            trap = Trap::StackExhausted;
            goto trapped;
        }
        std::memmove(fp, args, t.param_slots * sizeof(std::uint64_t));
        std::memset(fp + next->param_slots, 0, (next->local_slots - next->param_slots) * sizeof(std::uint64_t));
        m_frames.back() = { next, callee->instance(), fp, 0 };
        load_frame();
        pc = base;
        sp = fp + code->local_slots;
        RUN_NATIVE();
        continue;
    }


    thrown:
        if (unwind(entry_depth, pc, sp)) {
            load_frame();
            RUN_NATIVE();
            continue;
        }
        return Outcome::Exception;

    trapped:
        m_trap = trap;
        return Outcome::Trap;
    }
#undef SYNC
#undef RUN_NATIVE
#undef TRAP
#undef BIN32
#undef BIN64
#undef CMP32
#undef CMP64
#undef FBIN32
#undef FBIN64
#undef FCMP32
#undef FCMP64
#undef UN
#undef MEMARG
#undef LOAD
#undef STORE
}

} // namespace sashfold::wasm
