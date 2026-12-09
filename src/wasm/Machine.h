#pragma once

// The machine that runs compiled WebAssembly code (Code.h): one per thread
// that runs wasm, holding the operand stack and the call frames of every
// wasm activation on that thread (a wasm call that calls into JavaScript
// that calls wasm again stacks on the same machine). It is a root of the
// JS heap: every reference on its stack is traced through the stack maps
// validation recorded.
//
// Calls are not recursive in C++: a wasm call pushes a frame and the loop
// carries on, so a tail call replaces its frame and deep recursion ends in
// the "call stack exhausted" trap at the machine's limit, never in a C++
// stack overflow.

#include "wasm/Runtime.h"

#include <atomic>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace sashfold::wasm {

enum class Op : std::uint32_t; // Code.h

enum class Trap : std::uint8_t {
    None,
    Unreachable,
    DivideByZero,
    IntegerOverflow,
    InvalidConversion,
    MemoryOutOfBounds,
    TableOutOfBounds,
    UndefinedElement,
    UninitializedElement,
    IndirectCallMismatch,
    NullFunction,
    NullStruct,
    NullArray,
    NullI31,
    NullReference,
    CastFailure,
    ArrayOutOfBounds,
    ArrayTooLarge,
    StackExhausted,
    UnalignedAtomic,
    ExpectedSharedMemory,
    CannotBlock,
    Interrupted,
    SuspendError, // JSPI: a suspension with no promising activation, or a JS frame, in the way
    OutOfMemory,
    Host, // a host function's failure that is not an exception (its message is the machine's)
};

// The specification's own words for each trap (its reference interpreter's).
char const* trap_message(Trap);

class Machine final : public js::RootProvider {
public:
    explicit Machine(js::Heap&);
    ~Machine() override;
    Machine(Machine const&) = delete;
    Machine& operator=(Machine const&) = delete;

    js::Heap& heap() { return m_heap; }
    // The embedder's own state (the JS API keeps its Interpreter here), and
    // the JS API's WebAssembly.JSTag: one per agent, as the JS API has it.
    void* embedder = nullptr;
    TagInstance* js_tag = nullptr;
    // Whether memory.atomic.wait may block this thread (a window's may not).
    bool can_block = true;
    // Asked from any thread: the running wasm stops at its next backward
    // branch with the "interrupted" trap (a hung page, a test's deadline).
    void interrupt() { m_interrupt.store(true, std::memory_order_relaxed); }
    void clear_interrupt() { m_interrupt.store(false, std::memory_order_relaxed); }
    std::atomic<bool> const* interrupt_flag() const { return &m_interrupt; }

    // Suspend: a promising call's computation waits on a promise
    // (take_continuation()); resume() carries it on.
    enum class Outcome : std::uint8_t { Ok, Trap, Exception, Suspend };

    // Invokes a function (§4.5.5): `args` and `results` as slots (a v128
    // takes two). On Trap, trap() says which; on Exception, exception()
    // holds it (a wasm exception, or a JS one carried in one).
    Outcome call(FunctionInstance& function, std::span<std::uint64_t const> args, std::span<std::uint64_t> results, bool promising = false);

    // JS Promise Integration. A host function asks, before it returns, that
    // the promising activation it was called from be suspended until
    // `promise` settles; the call that made the activation then answers
    // Suspend and take_continuation() hands over what was suspended.
    void request_suspend(js::Cell* promise) { m_suspend_on = promise; }
    // Whether the host function being called may ask that: the innermost
    // activation is promising and no JavaScript frame stands between.
    bool can_suspend() const
    {
        return !m_activations.empty() && m_activations.back().promising && m_activations.back().depth == m_run_depth;
    }
    Continuation* take_continuation()
    {
        Continuation* k = m_continuation;
        m_continuation = nullptr;
        return k;
    }
    // Carries a suspended computation on: the awaited import returns
    // `values` (its result slots), or throws `exception`. Answers as call() does.
    Outcome resume(Continuation&, std::span<std::uint64_t const> values, ExceptionInstance* exception, std::span<std::uint64_t> results);
    // A struct or array instruction on the operand stack (Machine.cpp),
    // for the interpreter and for compiled code.
    bool execute_aggregate(Op op, std::uint32_t const*& pc, std::uint64_t*& sp, Instance* inst, std::uint32_t frame_pc, Trap& trap);

    // Evaluates a constant expression for an instance under construction.
    Outcome evaluate(Instance& instance, ConstExpr const& expr, std::uint64_t out[2]);

    Trap trap() const { return m_trap; }
    std::string const& trap_detail() const { return m_trap_detail; }
    ExceptionInstance* exception() const { return m_exception; }
    void clear_failure()
    {
        m_trap = Trap::None;
        m_trap_detail.clear();
        m_exception = nullptr;
    }

    // For host functions: fail the call with a trap or throw an exception.
    void set_trap(Trap trap, std::string detail = {})
    {
        m_trap = trap;
        m_trap_detail = std::move(detail);
    }
    void set_exception(ExceptionInstance* exception) { m_exception = exception; }

    // The deepest the machine's calls may go, in frames, before "call
    // stack exhausted" (V8's own limit is about this on a 1 MB stack).
    static constexpr std::size_t max_frames = 60000;

    void trace_roots(js::Tracer&) override;

    // Instantiation's helpers that the machine also uses.
    static bool memory_init(MemoryInstance&, Module const&, DataSegment const&, std::uint64_t dst, std::uint64_t src, std::uint64_t n);

private:
    struct Frame {
        Code const* code = nullptr;
        Instance* instance = nullptr;
        std::uint64_t* fp = nullptr;
        std::uint32_t pc = 0; // the word offset of the call (or the GC point) it stands at
    };
    // The frames, innermost last: a fixed block (max_frames and a margin,
    // its pages committed as they are touched) that compiled code pushes
    // to and pops from directly (wasm/Jit.h names the layout).
    class FrameStack {
    public:
        Frame* data = nullptr;
        std::size_t count = 0;
        static constexpr std::size_t capacity = max_frames + 64;

        std::size_t size() const { return count; }
        bool empty() const { return count == 0; }
        Frame& back() { return data[count - 1]; }
        Frame const& back() const { return data[count - 1]; }
        void push_back(Frame const& frame);
        void pop_back() { --count; }
        void resize(std::size_t n) { count = n < count ? n : count; }
        Frame const* begin() const { return data; }
        Frame const* end() const { return data + count; }
    };

    Outcome run(std::size_t entry_depth);
    // Enters a module's function whose arguments are the top of the stack
    // at `args`; false (a trap set) when the stack is exhausted.
    bool enter(FunctionInstance& function, std::uint64_t* args);
    bool call_host(FunctionInstance& function, std::uint64_t* args);
    // Unwinds to the innermost handler for the pending exception among the
    // frames above `entry_depth`: true when one caught it (the frame and pc
    // to go on at are set), false when it leaves this activation.
    bool unwind(std::size_t entry_depth, std::uint32_t const*& pc, std::uint64_t*& sp);
    bool throw_exception(TagInstance* tag, std::uint64_t* payload);
    bool trap_with(Trap trap)
    {
        m_trap = trap;
        return false;
    }

    js::Heap& m_heap;
    std::uint64_t* m_stack = nullptr;
    std::uint64_t* m_stack_end = nullptr;
    std::size_t m_stack_bytes = 0;
    FrameStack m_frames;
    Trap m_trap = Trap::None;
    std::string m_trap_detail;
    ExceptionInstance* m_exception = nullptr;
    // A run of frames one call() or resume() began, innermost last.
    struct Activation {
        std::size_t depth = 0;
        std::uint64_t* base = nullptr;
        bool promising = false;
    };
    std::vector<Activation> m_activations;
    js::Cell* m_suspend_on = nullptr;
    std::size_t m_run_depth = static_cast<std::size_t>(-1); // the innermost run()'s entry depth
    Continuation* m_continuation = nullptr;
    // How run() starts when resume() calls it.
    enum class Resume : std::uint8_t { None, Return, Throw };
    Resume m_resume = Resume::None;
    std::uint64_t* m_resume_sp = nullptr;
    // A promising activation's frames, saved at an import that asked to suspend.
    void suspend(std::size_t entry_depth, std::uint64_t* args, FunctionInstance* callee);
    std::atomic<bool> m_interrupt { false };
    // The top of the stack when control left the loop for a host call or a
    // nested activation: a nested call's arguments go above it.
    std::uint64_t* m_sp = nullptr;
    friend struct Exec;
};

// A JS-API hook told after a memory grows (it detaches the old ArrayBuffer).
extern void (*memory_grew_hook)(MemoryInstance&);

} // namespace sashfold::wasm
