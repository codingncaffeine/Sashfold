#pragma once

// The bytecode a function body compiles to (Compiler.cpp) and the loop
// runs (Vm.cpp): a stack machine over Values with registers for state
// that outlives an expression, a reference stack for the assignment
// targets the specification evaluates before their values, and a static
// table of handlers for try/catch/finally. A body compiled this way runs
// on a Frame that is heap data, so a generator or an async function can
// suspend in the middle of anything and resume later.
//
// Every instruction is twelve bytes: the opcode, a flags byte, and two
// 32-bit operands whose meaning the opcode fixes — an index into one of
// the code block's pools, a jump target, a register, a count.

#include "js/Ast.h"
#include "js/Feedback.h"
#include "js/Object.h"
#include "js/Value.h"
#include "js/jit/Baseline.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace sashfold::js {

// The opcode list with each one's fixed stack effect (pushes minus pops),
// or Var for the ones whose effect depends on an operand (calls) and that
// the compiler accounts for by hand. The comments give the operands.
#define SASHFOLD_OPCODES(X)                                                                                        \
    /* stack */                                                                                                    \
    X(PushUndefined, 1) X(PushNull, 1) X(PushTrue, 1) X(PushFalse, 1) X(PushEmpty, 1)                              \
    X(PushConstant, 1) /* a: constant */ X(PushInt, 1) /* a: the number */ X(PushBigInt, 1) /* a: bigint */        \
    X(Pop, -1) X(Dup, 1) X(Over, 1) /* a copy of the second value */ X(Swap, 0)                                    \
    X(LoadReg, 1) /* a: register */ X(StoreReg, -1) /* a: register; pops */ X(StoreRegKeep, 0)                      \
    /* environments */                                                                                             \
    X(PushBlockEnv, 0) /* a: declarations */ X(PushNamesEnv, 0) /* a: name list; b: mutable */                      \
    X(PushWithEnv, -1) X(PopEnv, 0) X(CopyIterationEnv, 0) /* a: name list */                                      \
    X(InitializeBinding, -1) /* a: name */ X(AnnexBCopy, 0) /* a: name */ X(ResolveThis, 1) X(NewTarget, 1)        \
    X(LoadArgument, 1) /* a: index; the call's argument or undefined */ X(RestArguments, 1) /* a: index */          \
    /* bindings resolved when parsed: a register of the frame (the hole is the dead zone), or an environment */    \
    /* `hops` out from the current one at `slot`; the Set forms keep the value */                                  \
    X(GetLocal, 1) /* a: register */ X(SetLocal, 0) /* a: register; flags 1: immutable */                          \
    X(GetScoped, 1) /* a: hops; b: slot */ X(SetScoped, 0) /* a: hops; b: slot */ X(InitScoped, -1) /* a, b */      \
    X(PushEnv, 0) /* a: environment shape; flags 1: the function's own, 2: a var scope */                          \
    X(MakeArguments, 1) /* flags 1: mapped */ X(LoadThis, 1) X(LoadNewTarget, 1) /* the frame's, for a plain function */ \
    X(Suspend, 1) /* a generator's prologue done: back to the caller until the first next(), whose value it pushes */ \
    /* references (the reference stack is accounted separately) */                                                 \
    X(RefName, 0) /* a: name */ X(RefLocal, 0) /* a: register; flags 1: immutable */ X(RefScoped, 0) /* a, b */    \
    X(RefMember, -2) X(RefMemberNamed, -1) /* a: name */                                                           \
    X(RefSuper, -1) X(RefSuperNamed, 0) /* a: name */ X(RefPrivate, -1) /* a: name */                               \
    X(RefGet, 1) X(RefPut, -1) X(RefPutKeep, 0) X(RefThis, 1) X(RefDrop, 0) X(RefDelete, 1)                          \
    X(GetName, 1) /* a: name */ X(TypeofName, 1) /* a: name */ X(GetMemberNamed, 0) /* a: name */ X(GetMember, -1)  \
    /* member writes with no reference: [base, value] or [base, key, value]; the Keep forms leave the value; */     \
    /* GetMemberUpdate reads [base, key] for a compound write and leaves [base, key, value] */                      \
    X(PutMemberNamed, -2) /* a: name */ X(PutMemberNamedKeep, -1) /* a: name */ X(PutMember, -3)                     \
    X(PutMemberKeep, -2) X(GetMemberUpdate, 1)                                                                        \
    /* operators */                                                                                                \
    X(Binary, -1) /* a: BinaryOp */ X(Unary, 0) /* a: UnaryOp */ X(ToNumeric, 0) X(Inc, 0) X(Dec, 0)               \
    X(ToPropertyKey, 0) X(ToString, 0) X(StringConcat, -1) X(PrivateIn, 0) /* a: name */                            \
    X(RequireObjectCoercible, 0) X(ThrowTypeErrorConst, 0) /* a: constant (the message) */                         \
    /* control */                                                                                                  \
    X(Jump, 0) X(JumpIfTrue, -1) X(JumpIfFalse, -1) X(JumpIfTrueKeep, 0) X(JumpIfFalseKeep, 0)                      \
    X(JumpIfNullish, -1) X(JumpIfNotNullishKeep, 0) X(JumpIfNotUndefined, -1) X(JumpIfEmpty, -1)                    \
    X(Switch, 0) /* a: register; b: jump table */ X(JumpIfResumeNormal, 0) X(JumpIfResumeReturn, 0)                \
    X(Return, -1) X(Throw, -1) X(Step, 0)                                                                          \
    /* calls: [callee, this, args…] → result */                                                                    \
    X(Call, Var) /* a: argc; b: node */ X(CallArray, Var) /* b: node */ X(CallEval, Var) /* a: argc; b: node */     \
    X(CallEvalArray, Var) /* b: node */ X(New, Var) /* a: argc; b: node */ X(NewArray, Var) /* b: node */            \
    X(SuperCall, Var) /* a: argc */ X(SuperCallArray, Var)                                                         \
    /* literals */                                                                                                 \
    X(NewArrayLiteral, 1) X(ArrayPush, -1) X(ArrayHole, 0) X(ArraySpread, -1) X(NewObject, 1)                       \
    X(SetPrototype, -1) X(CopyDataProperties, -1) X(CopyDataPropertiesExcluding, -1) /* a: register (taken) */      \
    X(DefinePropertyNamed, -1) /* a: name */ X(DefinePropertyDyn, -2)                                              \
    X(DefineMethod, 0) /* a: function; b: name */ X(DefineMethodDyn, -1) /* a: function */                          \
    X(DefineAccessor, 0) /* a: function; b: name; flags 1 = setter */ X(DefineAccessorDyn, -1) /* a: function */    \
    X(NewRegExp, 1) /* a: regexp */ X(TemplateObject, 1) /* a: template */                                          \
    X(MakeClosure, 1) /* a: function; b: name or None */ X(MakeClosureNamedDyn, 0) /* a: function */                \
    X(LoadFieldKey, 1) /* a field initializer's key, to name an anonymous function after */                       \
    /* a class (§15.7.14), built in steps: its scope opened (the name on the stack for the Dyn form), the */       \
    /* heritage settled, each element defined in order (its computed key on the stack), the constructor left */   \
    X(ClassScope, 0) /* a: class; b: name or None */ X(ClassScopeNamedDyn, -1) /* a: class */                        \
    X(ClassBegin, 0) X(ClassBeginHeritage, -1) X(ClassElement, 0) /* a: element */ X(ClassElementKeyed, -1)        \
    X(ClassFinish, 1)                                                                                              \
    X(AppendToReg, -1) /* a: register holding an array */                                                          \
    /* iteration */                                                                                                \
    X(GetIterator, 1) /* flags 1: a for-of's or an array pattern's, which walk a plain array in place: the */     \
    /* array itself is left as the iterator and Empty as its next method; the place is in the third register */    \
    X(IteratorNext, 1) /* a: register */ X(IteratorResultDone, 0) X(IteratorResultValue, 0)                         \
    X(ForOfNext, 1) /* a for-of's whole step: the next value pushed, or on at `a` when done; b: register */        \
    X(IteratorStep, 1) /* a: register */ X(IteratorRestArray, 1) /* a: register */                                  \
    X(IteratorClose, 0) /* a: register */ X(IteratorCloseThrowing, 0) /* a: register */                             \
    X(ForInStart, 0) X(ForInNext, 1) /* a: register */                                                              \
    /* async iteration: the async iterator, next() called raw (its answer is awaited), return() called for a */    \
    /* close — the quiet form swallowing its own throw, since a pending one wins — and the awaited result checked */ \
    X(GetAsyncIterator, 1) X(IteratorNextCall, 1) /* a: register */ X(IteratorReturnCall, 1) /* a: register */    \
    X(IteratorReturnCallQuiet, 1) /* a: register */ X(RequireIterResult, 0)                                        \
    /* suspension */                                                                                               \
    X(Yield, 0) /* flags 1: the operand is already an iterator result */ X(Await, 0)                               \
    /* modules */                                                                                                  \
    X(ImportCall, -1) /* [specifier, options]: a promise of the namespace */ X(ImportMeta, 1)                       \
    X(Nop, 0)

enum class Opcode : std::uint8_t {
#define SASHFOLD_OPCODE_ENUM(name, effect) name,
    SASHFOLD_OPCODES(SASHFOLD_OPCODE_ENUM)
#undef SASHFOLD_OPCODE_ENUM
};

inline constexpr int Var = -1000; // "the compiler accounts for this one by hand"

#define SASHFOLD_OPCODE_COUNT(name, effect) +1
inline constexpr std::size_t opcode_count = 0 SASHFOLD_OPCODES(SASHFOLD_OPCODE_COUNT);
#undef SASHFOLD_OPCODE_COUNT

inline constexpr int stack_effect(Opcode op)
{
    switch (op) {
#define SASHFOLD_OPCODE_EFFECT(name, effect) \
    case Opcode::name:                      \
        return effect;
        SASHFOLD_OPCODES(SASHFOLD_OPCODE_EFFECT)
#undef SASHFOLD_OPCODE_EFFECT
    }
    return 0;
}

inline constexpr char const* opcode_name(Opcode op)
{
    switch (op) {
#define SASHFOLD_OPCODE_NAME(name, effect) \
    case Opcode::name:                    \
        return #name;
        SASHFOLD_OPCODES(SASHFOLD_OPCODE_NAME)
#undef SASHFOLD_OPCODE_NAME
    }
    return "?";
}

// The site an instruction records what it sees in (js/Feedback.h): an
// index into its block's feedback vector, of the kind the opcode keeps — a
// property site (GetMemberNamed, PutMemberNamed, a global GetName or
// TypeofName), a call site (Call, New), an operand site (Binary) or an
// element site (GetMember, PutMember) — or none.
inline constexpr std::uint16_t no_site = 0xFFFF;

struct Instruction {
    Opcode op = Opcode::Nop;
    std::uint8_t flags = 0;
    std::uint16_t site = no_site;
    std::uint32_t a = 0;
    std::uint32_t b = 0;
};

static_assert(sizeof(Instruction) == 12);

inline constexpr std::uint32_t None = 0xFFFFFFFFu; // "no name" and "no target" in an operand

// A protected range of instructions and where a throw inside it lands:
// the unwinder cuts the operand, reference and environment stacks back to
// the depths the range started at, pushes the thrown value, and jumps.
// Inner ranges come before the outer ones that contain them.
struct Handler {
    std::uint32_t start = 0; // first instruction covered
    std::uint32_t end = 0; // one past the last
    std::uint32_t target = 0;
    std::uint32_t stack_depth = 0;
    std::uint32_t ref_depth = 0;
    std::uint32_t env_depth = 0; // environments pushed above the frame's first
    std::uint32_t class_depth = 0; // classes under construction when the handler was entered
};

// One compiled function body. The pools hold what instructions refer to
// by index; the constants are atoms and numbers, which need no tracing,
// and the BigInt literals are kept as integers and made cells when pushed.
struct CodeBlock {
    FunctionNode const* function = nullptr;
    std::vector<Instruction> code;
    std::vector<Value> constants;
    std::vector<BigInteger> bigints;
    std::vector<JsString*> names;
    std::vector<FunctionNode const*> functions;
    std::vector<ClassNode const*> classes;
    std::vector<TemplateLiteral const*> templates;
    std::vector<RegExpLiteral const*> regexps;
    std::vector<Declarations const*> declarations;
    std::vector<std::vector<JsString*>> name_lists;
    std::vector<Expression const*> nodes; // for messages: "x is not a function"
    // A body compiled with its bindings resolved (every function but one
    // with a direct eval or a with, and program code): the first registers
    // are the bindings that live there, named here for the messages, and
    // each scope that materializes is an environment laid out once, its
    // bindings in slot order with the names and the dead zones they start
    // with, which PushEnv copies. The names are atoms and need no tracing.
    bool slots = false;
    std::vector<JsString*> register_names;
    struct EnvironmentShape {
        ScopeInfo const* scope = nullptr;
        std::vector<Environment::Binding> bindings;
    };
    std::vector<EnvironmentShape> environments;
    // Where in the source each statement's instructions begin, in the order
    // they were emitted: the first instruction of the statement and the
    // statement's position. A stack's lines are read from it, so an error
    // names the statement that raised it rather than the function it is in.
    struct Position {
        std::uint32_t instruction = 0;
        SourcePosition position;
    };
    std::vector<Position> positions;
    std::vector<Handler> handlers;
    std::vector<std::vector<std::uint32_t>> jump_tables;
    std::uint32_t register_count = 0;
    std::uint32_t max_stack = 0;
    bool strict = false;
    bool is_generator = false;
    bool is_async = false;
    // Its sites, by kind, and what they have seen: made at the block's
    // first run (Interpreter::Impl::feedback_for).
    std::uint32_t property_sites = 0;
    std::uint32_t call_sites = 0;
    std::uint32_t operand_sites = 0;
    std::uint32_t element_sites = 0;
    mutable std::unique_ptr<FeedbackVector> feedback;
    // Its machine code (js/jit), made when the tier-up asks for it: null
    // until then, and for good when it could not be made.
    mutable std::unique_ptr<jit::Code> jit;
    mutable bool jit_refused = false;
    // Its calls and loop back-edges in T0, counted toward the tier-up.
    mutable std::uint32_t hotness = 0;
    // Its optimized code (js/jit, compile_optimized), made when its
    // baseline code has been called often enough, and what that code and
    // the baseline's move as they run. Refused: none is to be made.
    mutable std::unique_ptr<jit::Code> jit_optimized;
    mutable jit::Tier tier;
    mutable bool optimize_refused = false;
    // Optimized code written against the bindings of one scope (a
    // module's functions and constants named in the code) was entered by
    // a closure of another scope: the next writing reads every binding
    // where it lies.
    mutable bool scope_varies = false;
    // Optimized code that left through its guards too often is made again
    // from what the sites have seen since: how many times that has been
    // done, the code it replaced (frames may still be running it), and for
    // each instruction whether optimized code has left at it (ExitLeft),
    // inside a call written in at it (ExitInside), at it with a double
    // too far from zero for the int32 it was to be cut to (ExitWide), or
    // at it because it had never run (ExitCold), which the next writing
    // does not guess the same way again.
    mutable std::uint8_t reoptimized = 0;
    mutable std::vector<std::unique_ptr<jit::Code>> jit_retired;
    mutable std::unique_ptr<std::uint8_t[]> exit_flags;
};

// CodeBlock::exit_flags, by instruction.
inline constexpr std::uint8_t ExitLeft = 1;
inline constexpr std::uint8_t ExitInside = 2;
inline constexpr std::uint8_t ExitWide = 4;
inline constexpr std::uint8_t ExitKey = 16; // … a Map's or a Set's lookup by a key that is no int32 (the next writing calls it)
inline constexpr std::uint8_t ExitCold = 8; // … it had never run when the code was written (a callee built in)

// How a run of a frame ended.
enum class RunStatus : std::uint8_t {
    Completed, // `return`, or the body's end: the value is in the frame's result
    Yielded, // a `yield`: the value is in the frame's result
    Awaiting, // an `await`: the operand is in the frame's result
    Threw, // an exception is pending in the interpreter
    Switched, // (inside vm_run alone) a call the loop made, or its return: run the next frame
    Stepped, // (vm_step alone) the one instruction ran and the frame goes on at its pc
};

// What a suspended frame is resumed with (§27.5.3.3 GeneratorResume and
// §27.5.3.4 GeneratorResumeAbrupt): a value, a throw at the suspension
// point, or a return from it — which runs the enclosing finally blocks.
enum class ResumeKind : std::uint8_t { Normal, Throw, Return };

// A listing for the tests and the probe: one instruction per line, the
// pools, the handlers.
std::string disassemble(CodeBlock const&);

// The source position of an instruction: a call's own node when it is one,
// otherwise the start of the statement it belongs to; none for a block
// that recorded no statements.
std::optional<SourcePosition> source_position_of(CodeBlock const&, std::uint32_t instruction);

}
