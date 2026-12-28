#pragma once

// The syntax tree the parser builds and the evaluator walks. A Program
// owns every node of its tree (an arena of unique_ptrs) and its own source
// text, and lives as long as the realm that ran it, since functions keep
// pointing into it. Names and string literals are heap atoms — permanent,
// so the tree holds them without rooting.
//
// Coverage: ES5 whole, plus the pieces of later editions an evaluator
// takes cheaply and real pages use everywhere — let/const with block
// scoping, arrow functions, template literals, `**`, `??`, `?.`, optional
// catch binding, shorthand and computed property names, the iterator
// protocol with for-of and spread, destructuring patterns, default and
// rest parameters, classes, generators and async functions, and the
// Module goal's import and export declarations with the record tables
// their linking reads.

#include "js/BigInteger.h"
#include "js/Value.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <memory_resource>
#include <new>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(__SANITIZE_ADDRESS__)
#define SASHFOLD_JS_ARENA_POISON 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define SASHFOLD_JS_ARENA_POISON 1
#endif
#endif
#ifdef SASHFOLD_JS_ARENA_POISON
#include <sanitizer/asan_interface.h>
#endif

namespace sashfold::js {

class JsString;
class Program;

struct SourcePosition {
    std::uint32_t offset = 0; // code units from the start
    std::uint32_t line = 1;
    std::uint32_t column = 1;
};

// An arena a Program keeps its tree in — the nodes, and the scopes'
// bindings: memory handed out by bumping a pointer through chunks and never
// freed one piece at a time, but cut back to an earlier mark when the
// parser lets go of a body, so that the next body reuses it. Under the
// address sanitizer what is cut back is poisoned, so a pointer kept into it
// is caught.
class TreeArena final : public std::pmr::memory_resource {
public:
    struct Mark {
        std::size_t chunk = 0;
        std::size_t used = 0;
    };
    TreeArena() = default;
    TreeArena(TreeArena const&) = delete;
    TreeArena& operator=(TreeArena const&) = delete;

    Mark mark() const { return Mark { m_current, m_used }; }
    void release_to(Mark mark)
    {
#ifdef SASHFOLD_JS_ARENA_POISON
        for (std::size_t i = mark.chunk; i < m_chunks.size() && i <= m_current; ++i) {
            std::size_t const from = i == mark.chunk ? mark.used : 0;
            std::size_t const to = i == m_current ? m_used : m_chunks[i].size;
            if (to > from)
                ASAN_POISON_MEMORY_REGION(m_chunks[i].bytes.get() + from, to - from);
        }
#endif
        m_current = mark.chunk;
        m_used = mark.used;
    }

private:
    struct Chunk {
        std::unique_ptr<std::byte[]> bytes;
        std::size_t size = 0;
    };
    static constexpr std::size_t chunk_size = 32 * 1024;

    void* do_allocate(std::size_t bytes, std::size_t alignment) override
    {
        if (m_chunks.empty())
            m_chunks.push_back(make_chunk(std::max(bytes + alignment, chunk_size)));
        while (true) {
            Chunk& chunk = m_chunks[m_current];
            std::size_t const start = (m_used + alignment - 1) & ~(alignment - 1);
            if (start + bytes <= chunk.size) {
                m_used = start + bytes;
                std::byte* const at = chunk.bytes.get() + start;
#ifdef SASHFOLD_JS_ARENA_POISON
                ASAN_UNPOISON_MEMORY_REGION(at, bytes);
#endif
                return at;
            }
            // The next chunk, kept from a body let go of when it is big
            // enough, else a new one in its place.
            ++m_current;
            m_used = 0;
            std::size_t const needed = bytes + alignment;
            if (m_current == m_chunks.size())
                m_chunks.push_back(make_chunk(std::max(needed, chunk_size)));
            else if (m_chunks[m_current].size < needed)
                m_chunks.insert(m_chunks.begin() + static_cast<std::ptrdiff_t>(m_current), make_chunk(std::max(needed, chunk_size)));
        }
    }
    void do_deallocate(void*, std::size_t, std::size_t) override { }
    bool do_is_equal(std::pmr::memory_resource const& other) const noexcept override
    {
        return static_cast<std::pmr::memory_resource const*>(this) == &other;
    }

    static Chunk make_chunk(std::size_t size)
    {
        Chunk chunk { std::make_unique_for_overwrite<std::byte[]>(size), size };
#ifdef SASHFOLD_JS_ARENA_POISON
        ASAN_POISON_MEMORY_REGION(chunk.bytes.get(), size);
#endif
        return chunk;
    }

    std::vector<Chunk> m_chunks;
    std::size_t m_current = 0;
    std::size_t m_used = 0;
};

enum class NodeType : std::uint8_t {
    // expressions
    Identifier,
    NumberLiteral,
    BigIntLiteral,
    StringLiteral,
    BooleanLiteral,
    NullLiteral,
    ThisExpression,
    RegExpLiteral,
    TemplateLiteral,
    TaggedTemplate,
    ArrayLiteral,
    ObjectLiteral,
    FunctionExpression,
    ArrowFunction,
    UnaryExpression,
    UpdateExpression,
    BinaryExpression,
    LogicalExpression,
    AssignmentExpression,
    ConditionalExpression,
    CallExpression,
    NewExpression,
    MemberExpression,
    SequenceExpression,
    SpreadElement,
    ArrayPattern,
    ObjectPattern,
    ClassExpression,
    SuperMember,
    SuperCall,
    NewTargetExpression,
    PrivateIn, // `#x in o`
    YieldExpression,
    AwaitExpression,
    ImportCall, // `import(specifier)`
    ImportMeta, // `import.meta`
    // statements
    VariableDeclaration,
    FunctionDeclaration,
    ClassDeclaration,
    ExpressionStatement,
    BlockStatement,
    EmptyStatement,
    IfStatement,
    ForStatement,
    ForInStatement,
    ForOfStatement,
    WhileStatement,
    DoWhileStatement,
    ReturnStatement,
    BreakStatement,
    ContinueStatement,
    ThrowStatement,
    TryStatement,
    SwitchStatement,
    LabeledStatement,
    WithStatement,
    DebuggerStatement,
    ImportDeclaration,
    ExportDeclaration,
};

struct Node {
    NodeType type;
    SourcePosition position;
    std::uint32_t end_offset = 0;

    virtual ~Node() = default;

protected:
    explicit Node(NodeType t)
        : type(t)
    {
    }
};

struct Expression : Node {
    // Written inside parentheses. The tree keeps no node for them, but an
    // optional chain ends at a parenthesised expression (§13.3.9), and a
    // few early errors in the parser look through them.
    bool parenthesized = false;

protected:
    using Node::Node;
};

struct Statement : Node {
protected:
    using Node::Node;
};

struct FunctionDeclaration;

// What a scope declares, gathered while parsing so that instantiating it
// (§16.1.7, §10.2.11, §14.2.3) walks lists rather than the tree.
struct Declarations {
    // `var` names, first occurrence only; a parameter's name among them
    // is that parameter's binding unless the parameters have a scope of
    // their own.
    std::vector<JsString*> vars;
    // Hoisted function declarations in source order; for a name declared
    // twice the last one wins.
    std::vector<FunctionDeclaration const*> functions;
    // let/const at this level: the name and whether it is const.
    std::vector<std::pair<JsString*, bool>> lexicals;
};

struct FunctionNode;

// A scope as the parser resolved it, one per scope that can hold a
// binding: a function (its parameters, vars, hoisted functions and
// top-level lexicals, with the var part split off into a FunctionBody
// scope when the parameters have expressions), a block or case block with
// declarations, a for head with let/const (copied per iteration), a catch
// parameter, a class's own name, a named function expression's own name,
// a with, and the program (script, module or eval code). The Program owns
// them all.
//
// A binding is captured when an inner function refers to it, when a
// reference to it passes a with, when it belongs to a function containing
// a direct eval or a with, or when it is a parameter a mapped arguments
// object aliases. A captured binding lives in the scope's environment at
// `slot`; any other lives in a register of its function numbered by `slot`.
// A scope materializes an environment when it has a captured binding or is
// dynamic (a with, any scope of program code, or a scope of a function
// with a direct eval or a with, where names are looked up by name).
struct ScopeInfo {
    enum class Kind : std::uint8_t { Function, FunctionBody, Block, ForHead, Catch, ClassName, FunctionName, With, Program, Module, Eval };
    struct Binding {
        enum class Kind : std::uint8_t {
            Parameter,
            Var,
            Function,
            Let,
            Const,
            Class,
            CatchParameter,
            FunctionName,
            Import,
            This,
            NewTarget,
            HomeObject,
            Arguments,
        };
        JsString* name = nullptr; // null for this, new.target and the home object
        Kind kind = Kind::Var;
        bool captured = false;
        std::uint32_t slot = 0; // a register when not captured, an environment index when captured
    };
    // The bindings live in the Program's arena, with the scopes.
    explicit ScopeInfo(std::pmr::memory_resource* arena)
        : bindings(arena)
    {
    }

    Kind kind = Kind::Block;
    // A with, any scope of program code (a script's, a module's or an
    // eval's), or any scope of a function with a direct eval (a var the
    // eval declares may shadow an outer name) or a with written in it:
    // every name that reaches the scope is looked up by name, since the
    // environments there are made by name.
    bool dynamic = false;
    // A direct eval inside the scope, in its own function or a nested one,
    // may name any of its bindings, so all of them are captured.
    bool eval_reaches = false;
    bool materializes = false;
    std::uint32_t start = 0; // where the scope opens in the source, which orders siblings
    std::uint32_t environment_size = 0; // the captured bindings, in slot order
    ScopeInfo* parent = nullptr; // null at the program
    FunctionNode* function = nullptr; // the function whose frame runs this scope; null for program code
    std::pmr::vector<Binding> bindings; // parameters, implicit bindings, vars, functions, lexicals
    // Every reference written directly in this function or program, in
    // source order, when the parse was asked to keep them (a function or
    // program scope only; for the instrument and the tests).
    std::vector<Expression const*> references;
};

// Where a reference's binding was found when its scopes closed: a register
// of the running function, an environment `hops` materialized scopes out at
// `slot`, or by name at run time (through a with, into a function with a
// direct eval, or into program code).
enum class Resolution : std::uint8_t { Unresolved, Local, Scoped, Dynamic };

struct Identifier : Expression {
    Identifier()
        : Expression(NodeType::Identifier)
    {
    }
    // The resolution first, so it sits in the padding at the end of
    // Expression rather than adding to the node.
    Resolution resolution = Resolution::Unresolved;
    // A Dynamic name that can only be the global environment's: no with
    // and no direct eval comes between it and the program, and it is not
    // eval code's. What a cache of the global's properties may answer.
    bool global = false;
    std::uint16_t hops = 0;
    JsString* name = nullptr;
    std::uint32_t slot = 0;
    ScopeInfo const* scope = nullptr; // the declaring scope, when one was found
};

struct NumberLiteral : Expression {
    NumberLiteral()
        : Expression(NodeType::NumberLiteral)
    {
    }
    double value = 0;
};

struct BigIntLiteral : Expression {
    BigIntLiteral()
        : Expression(NodeType::BigIntLiteral)
    {
    }
    BigInteger value;
};

struct StringLiteral : Expression {
    StringLiteral()
        : Expression(NodeType::StringLiteral)
    {
    }
    JsString* value = nullptr;
};

struct BooleanLiteral : Expression {
    BooleanLiteral()
        : Expression(NodeType::BooleanLiteral)
    {
    }
    bool value = false;
};

struct NullLiteral : Expression {
    NullLiteral()
        : Expression(NodeType::NullLiteral)
    {
    }
};

// `this`: resolved to the This binding of the nearest non-arrow function.
struct ThisExpression : Expression {
    ThisExpression()
        : Expression(NodeType::ThisExpression)
    {
    }
    Resolution resolution = Resolution::Unresolved;
    std::uint16_t hops = 0;
    std::uint32_t slot = 0;
    ScopeInfo const* scope = nullptr;
};

struct RegExpLiteral : Expression {
    RegExpLiteral()
        : Expression(NodeType::RegExpLiteral)
    {
    }
    JsString* pattern = nullptr;
    JsString* flags = nullptr;
};

// `a${b}c`: quasis.size() == expressions.size() + 1. A cooked span is
// null where its escapes were invalid, which only a tagged template may
// carry (§12.9.6.1).
struct TemplateLiteral : Expression {
    TemplateLiteral()
        : Expression(NodeType::TemplateLiteral)
    {
    }
    std::vector<JsString*> cooked;
    std::vector<JsString*> raw;
    std::vector<Expression*> expressions;
};

// tag`a${b}c` (§13.3.11): the tag called with the site's template object
// — the cooked strings, frozen, with the raw ones on its `raw`, made once
// per site — and the substitutions.
struct TaggedTemplate : Expression {
    TaggedTemplate()
        : Expression(NodeType::TaggedTemplate)
    {
    }
    Expression* tag = nullptr;
    TemplateLiteral* quasi = nullptr;
};

struct ArrayLiteral : Expression {
    ArrayLiteral()
        : Expression(NodeType::ArrayLiteral)
    {
    }
    std::vector<Expression*> elements; // nullptr = a hole
    bool trailing_comma = false; // `[a, b,]`: fine in a literal, not after a pattern's rest element
};

struct PropertyDefinition {
    enum class Kind : std::uint8_t { Init, Get, Set, Spread };
    Kind kind = Kind::Init;
    JsString* key = nullptr; // a numeric key is stored as its canonical string
    Expression* computed_key = nullptr; // `[expr]: value`; key is null then
    Expression* value = nullptr; // a FunctionExpression for Get/Set; the source object for Spread (`...source`, no key)
    bool is_proto = false; // `__proto__: value` sets the prototype (§13.2.5.5)
    bool is_anonymous_function = false; // the value takes the key as its name
};

struct ObjectLiteral : Expression {
    ObjectLiteral()
        : Expression(NodeType::ObjectLiteral)
    {
    }
    std::vector<PropertyDefinition> properties;
    bool trailing_comma = false; // `{ a, }`: fine in a literal, not after a pattern's rest property
};

// The binding and assignment patterns of §14.3.3 and §13.15.5: an array
// pattern takes its values from an iterator, an object pattern reads them
// by key. A target is a name (an Identifier), a nested pattern, or in an
// assignment pattern any simple assignment target (a member expression);
// an element may carry a default, taken when its value is undefined.
// Binding patterns (declarations, parameters, catch) are parsed as such;
// an assignment pattern begins life as an array or object literal — the
// cover grammar — and is converted when the `=` or the for-in/of head
// after it says what it was.
struct PatternElement {
    Expression* target = nullptr; // null = an elision
    Expression* initializer = nullptr;
};

struct ArrayPattern : Expression {
    ArrayPattern()
        : Expression(NodeType::ArrayPattern)
    {
    }
    std::vector<PatternElement> elements;
    Expression* rest = nullptr; // `...target`: the remaining values, as an array
};

struct PatternProperty {
    JsString* key = nullptr; // a numeric key is stored as its canonical string
    Expression* computed_key = nullptr; // `[expr]: target`; key is null then
    Expression* target = nullptr;
    Expression* initializer = nullptr;
};

struct ObjectPattern : Expression {
    ObjectPattern()
        : Expression(NodeType::ObjectPattern)
    {
    }
    std::vector<PatternProperty> properties;
    Expression* rest = nullptr; // `...target`: the properties not named above, copied into a fresh object
};

inline bool is_pattern(Expression const* expression)
{
    return expression->type == NodeType::ArrayPattern || expression->type == NodeType::ObjectPattern;
}

// A formal parameter (§15.1): a name or a binding pattern, an optional
// default, and whether it is the rest parameter that takes the remaining
// arguments as an array.
struct Parameter {
    JsString* name = nullptr; // null when pattern is set
    Expression* pattern = nullptr; // an ArrayPattern or ObjectPattern
    Expression* initializer = nullptr;
    bool is_rest = false;
};

struct ClassNode;

// The four kinds CreateDynamicFunction (§20.2.1.1.1) makes: `Function`,
// `GeneratorFunction`, `AsyncFunction`, `AsyncGeneratorFunction`.
enum class DynamicFunctionKind : std::uint8_t { Normal, Generator, Async, AsyncGenerator };

struct FunctionNode {
    JsString* name = nullptr; // null when anonymous
    std::vector<Parameter> parameters;
    // Class machinery (§15.7). A class constructor cannot be called
    // without `new`; a derived one has no `this` until `super()` has
    // run; a default one is synthesized when the class writes none.
    // Methods, accessors, field initializers and static blocks carry a
    // home object, which is what `super.x` resolves against.
    bool is_class_constructor = false;
    bool is_derived_constructor = false;
    bool is_default_constructor = false;
    bool is_method = false;
    bool is_field_initializer = false; // the initializer is expression_body; `arguments` is an early error
    bool is_static_block = false; // `static { … }`: a body, no `return`
    // A synthetic node the runner makes for a script's or an eval's
    // statement list, so the bytecode machine can run it as a body: the
    // compiler tracks its completion value, which is what the run returns.
    bool is_program_body = false;
    // The synthetic node of a module's statement list when the module's
    // code is resolved (Program::resolved): its function scope is the
    // module's, whose environment exists before the body runs — made, and
    // its functions instantiated, when the module was linked.
    bool is_module_body = false;
    ClassNode const* class_node = nullptr; // for a class constructor, the class whose fields it initialises
    // `function*` / `async function` / `async function*` (§15.5, §15.8,
    // §15.6): a body that can suspend — at a `yield`, at an `await` —
    // and so runs on the bytecode VM. Neither kind is a constructor.
    bool is_generator = false;
    bool is_async = false;
    // IsSimpleParameterList: names only — no default, rest or pattern.
    // Anything else means an unmapped arguments object, no duplicate
    // names, and no "use strict" directive of the function's own.
    bool has_simple_parameter_list = true;
    // ContainsExpression: a default or a computed key somewhere in the
    // list, which puts the parameters in a scope of their own so that
    // closures made there cannot see the body's declarations (§10.2.11
    // step 28).
    bool has_parameter_expressions = false;
    // ExpectedArgumentCount (§15.1.5), the function's `length`: the
    // parameters before the first default or the rest.
    std::uint32_t expected_argument_count = 0;
    std::vector<Statement*> body; // empty when expression_body is set
    Expression* expression_body = nullptr; // an arrow's concise body
    Declarations declarations; // the function's own var scope
    SourcePosition position;
    Program const* program = nullptr; // the tree this node belongs to; its source holds the text
    std::uint32_t source_start = 0; // for Function.prototype.toString, into program->source
    std::uint32_t source_end = 0;
    bool is_arrow = false;
    bool is_strict = false;
    bool is_constructable = true; // false for arrows, getters, setters
    bool is_getter = false;
    bool is_setter = false;
    // The body compiled, once it has been (by the one engine the tree
    // belongs to, which keeps the code as long as the tree): what a new
    // closure of the function is given at once.
    mutable struct CodeBlock const* compiled_code = nullptr;
    // For a constructor: the most property values an object it made was
    // seen to hold once the construction was over (none seen: 0). The
    // next object it makes has that much room in itself.
    mutable std::uint8_t instance_slots = 0;
    bool uses_arguments = false; // `arguments` appears in the body (not in a nested non-arrow function)
    bool uses_this = false;
    bool has_direct_eval = false; // a direct `eval(...)` call inside; everything must stay in scope
    bool has_duplicate_parameters = false;
    // A direct eval written in the function itself or a with inside it:
    // every binding of the function is captured, and names are looked up
    // by name (all of them after the eval, those inside the with).
    bool dynamic = false;
    // A body the parser checked and then let go of (lazy parsing): the
    // flags above, the name and the source range are kept; the parameters,
    // the body, the declarations and the scopes inside are not, until the
    // first call parses the body again from `parameters_position` (its
    // `(`), resolving its free names in the scope it stands in —
    // `scope->parent`, settled by then. Meanwhile `scope` is a function
    // scope of no bindings, which the second parse fills. `enclosing_strict`:
    // the code around it was strict.
    bool lazy = false;
    bool enclosing_strict = false;
    SourcePosition parameters_position;
    std::uint32_t register_count = 0; // one per uncaptured binding of the function's scopes
    ScopeInfo* scope = nullptr; // the function scope; the FunctionBody scope, when split, is its child
    ScopeInfo* body_scope = nullptr; // the vars' scope: the FunctionBody scope when split, else the function scope
    std::vector<ScopeInfo const*> scopes; // every scope this function's frame runs, in source order
};

struct FunctionExpression : Expression {
    FunctionExpression()
        : Expression(NodeType::FunctionExpression)
    {
    }
    FunctionNode* function = nullptr;
    ScopeInfo* scope = nullptr; // the own-name scope of a named function expression
};

struct ArrowFunction : Expression {
    ArrowFunction()
        : Expression(NodeType::ArrowFunction)
    {
    }
    FunctionNode* function = nullptr;
};

// A class body's member (§15.7): a method or accessor (its function), a
// field (its initializer as a body-less function, or none), or a static
// block (its body as a function). The constructor is not among them.
struct ClassElement {
    enum class Kind : std::uint8_t { Method, Getter, Setter, Field, StaticBlock };
    Kind kind = Kind::Method;
    bool is_static = false;
    bool is_private = false; // `#x`: key is the private name, # included (§15.7.1)
    JsString* key = nullptr; // a numeric key is stored as its canonical string
    Expression* computed_key = nullptr; // `[expr]`; key is null then
    FunctionNode* function = nullptr; // null for a field without an initializer
};

// A class (§15.7): its name binding, its heritage, its constructor —
// written or synthesized — and its elements in source order. The class
// spans source_start … source_end for Function.prototype.toString.
struct ClassNode {
    JsString* name = nullptr; // null for an anonymous class expression
    Expression* heritage = nullptr; // `extends heritage`
    bool has_heritage = false;
    FunctionNode* constructor = nullptr;
    std::vector<ClassElement> elements;
    SourcePosition position;
    std::uint32_t source_start = 0;
    std::uint32_t source_end = 0;
    ScopeInfo* scope = nullptr; // the scope binding a named class's own name over its heritage and body
};

struct ClassExpression : Expression {
    ClassExpression()
        : Expression(NodeType::ClassExpression)
    {
    }
    ClassNode* node = nullptr;
};

// `super.name` / `super[property]` (§13.3.7): a property of the home
// object's prototype, read and written with `this` as the receiver.
struct SuperMember : Expression {
    SuperMember()
        : Expression(NodeType::SuperMember)
    {
    }
    // The resolution of the home object binding.
    Resolution resolution = Resolution::Unresolved;
    std::uint16_t hops = 0;
    JsString* name = nullptr;
    Expression* property = nullptr; // `super[expr]`; name is null then
    std::uint32_t slot = 0;
    ScopeInfo const* scope = nullptr;
};

// `super(arguments)` in a derived constructor: constructs the parent
// class with the same new.target and binds the result as `this`.
struct SuperCall : Expression {
    SuperCall()
        : Expression(NodeType::SuperCall)
    {
    }
    std::vector<Expression*> arguments;
};

struct NewTargetExpression : Expression {
    NewTargetExpression()
        : Expression(NodeType::NewTargetExpression)
    {
    }
    Resolution resolution = Resolution::Unresolved;
    std::uint16_t hops = 0;
    std::uint32_t slot = 0;
    ScopeInfo const* scope = nullptr;
};

enum class UnaryOp : std::uint8_t { Minus, Plus, Not, BitwiseNot, Typeof, Void, Delete };

struct UnaryExpression : Expression {
    UnaryExpression()
        : Expression(NodeType::UnaryExpression)
    {
    }
    UnaryOp op = UnaryOp::Minus;
    Expression* operand = nullptr;
};

struct UpdateExpression : Expression {
    UpdateExpression()
        : Expression(NodeType::UpdateExpression)
    {
    }
    bool increment = true;
    bool prefix = true;
    Expression* target = nullptr; // Identifier or MemberExpression
};

enum class BinaryOp : std::uint8_t {
    Add,
    Subtract,
    Multiply,
    Divide,
    Remainder,
    Exponent,
    LeftShift,
    RightShift,
    UnsignedRightShift,
    BitwiseAnd,
    BitwiseOr,
    BitwiseXor,
    Equal,
    NotEqual,
    StrictEqual,
    StrictNotEqual,
    Less,
    LessEqual,
    Greater,
    GreaterEqual,
    In,
    Instanceof,
};

struct BinaryExpression : Expression {
    BinaryExpression()
        : Expression(NodeType::BinaryExpression)
    {
    }
    BinaryOp op = BinaryOp::Add;
    Expression* left = nullptr;
    Expression* right = nullptr;
};

enum class LogicalOp : std::uint8_t { And, Or, Nullish };

struct LogicalExpression : Expression {
    LogicalExpression()
        : Expression(NodeType::LogicalExpression)
    {
    }
    LogicalOp op = LogicalOp::And;
    Expression* left = nullptr;
    Expression* right = nullptr;
};

enum class AssignmentOp : std::uint8_t {
    Assign,
    Add,
    Subtract,
    Multiply,
    Divide,
    Remainder,
    Exponent,
    LeftShift,
    RightShift,
    UnsignedRightShift,
    BitwiseAnd,
    BitwiseOr,
    BitwiseXor,
    LogicalAnd,
    LogicalOr,
    Nullish,
};

struct AssignmentExpression : Expression {
    AssignmentExpression()
        : Expression(NodeType::AssignmentExpression)
    {
    }
    AssignmentOp op = AssignmentOp::Assign;
    Expression* target = nullptr; // Identifier or MemberExpression; for `=` also a pattern
    Expression* value = nullptr;
};

struct ConditionalExpression : Expression {
    ConditionalExpression()
        : Expression(NodeType::ConditionalExpression)
    {
    }
    Expression* test = nullptr;
    Expression* consequent = nullptr;
    Expression* alternate = nullptr;
};

struct CallExpression : Expression {
    CallExpression()
        : Expression(NodeType::CallExpression)
    {
    }
    Expression* callee = nullptr;
    std::vector<Expression*> arguments;
    bool is_direct_eval = false; // the callee is the plain identifier `eval`
    bool optional = false; // `a?.()`
};

struct NewExpression : Expression {
    NewExpression()
        : Expression(NodeType::NewExpression)
    {
    }
    Expression* callee = nullptr;
    std::vector<Expression*> arguments;
};

struct MemberExpression : Expression {
    MemberExpression()
        : Expression(NodeType::MemberExpression)
    {
    }
    Expression* object = nullptr;
    JsString* name = nullptr; // `a.b`
    Expression* property = nullptr; // `a[b]`; name is null then
    bool optional = false; // `a?.b`
    bool is_private = false; // `a.#b`: name is the private name, # included
};

// `#x in o` (§13.10): whether the object has the class's private
// element — a RelationalExpression that may only begin with the name.
struct PrivateInExpression : Expression {
    PrivateInExpression()
        : Expression(NodeType::PrivateIn)
    {
    }
    JsString* name = nullptr; // # included
    Expression* right = nullptr;
};

struct SequenceExpression : Expression {
    SequenceExpression()
        : Expression(NodeType::SequenceExpression)
    {
    }
    std::vector<Expression*> expressions;
};

// `yield` / `yield argument` / `yield* iterable` (§15.5.5, §27.5.3.8):
// the generator hands the value out and suspends until it is resumed;
// with `*` it delegates to the iterable's iterator until that one ends.
struct YieldExpression : Expression {
    YieldExpression()
        : Expression(NodeType::YieldExpression)
    {
    }
    Expression* argument = nullptr; // null: yields undefined
    bool delegate = false; // `yield*`
};

// `await argument` (§27.7.5.3): the async body suspends until the
// operand, resolved as a promise, settles; a rejection is a throw here.
struct AwaitExpression : Expression {
    AwaitExpression()
        : Expression(NodeType::AwaitExpression)
    {
    }
    Expression* argument = nullptr;
};

// `import(specifier)` / `import(specifier, options)` (§13.3.10): a
// promise of the module's namespace, in script and module code alike.
// The options are the import attributes of §13.3.10.1, read at the call.
struct ImportCall : Expression {
    ImportCall()
        : Expression(NodeType::ImportCall)
    {
    }
    Expression* specifier = nullptr;
    Expression* options = nullptr;
};

// `import.meta` (§13.3.12): the running module's meta object, made once
// by the host; a parse error outside module code.
struct ImportMeta : Expression {
    ImportMeta()
        : Expression(NodeType::ImportMeta)
    {
    }
};

// `...iterable` in an array literal or an argument list (§13.2.4.1,
// §13.3.8.1): the values the iterable yields take its place.
struct SpreadElement : Expression {
    SpreadElement()
        : Expression(NodeType::SpreadElement)
    {
    }
    Expression* argument = nullptr;
};

struct VariableDeclarator {
    JsString* name = nullptr; // null when pattern is set
    Expression* pattern = nullptr; // `var [a, b] = …`, `let { x } = …`
    Expression* init = nullptr;
};

struct VariableDeclaration : Statement {
    VariableDeclaration()
        : Statement(NodeType::VariableDeclaration)
    {
    }
    enum class Kind : std::uint8_t { Var, Let, Const };
    Kind kind = Kind::Var;
    std::vector<VariableDeclarator> declarations;
};

struct FunctionDeclaration : Statement {
    FunctionDeclaration()
        : Statement(NodeType::FunctionDeclaration)
    {
    }
    FunctionNode* function = nullptr;
    // B.3.2.1: a block-level declaration in sloppy code that the parser
    // also hoisted as a var; evaluating it copies the block binding out.
    bool annex_b_hoisted = false;
    // `export default function () {}` (§16.2.3): the function may be
    // anonymous, in which case it binds the module's `*default*` and its
    // own name is "default".
    bool is_default_export = false;
};

struct ClassDeclaration : Statement {
    ClassDeclaration()
        : Statement(NodeType::ClassDeclaration)
    {
    }
    ClassNode* node = nullptr; // its name is a lexical binding of the enclosing scope
    bool is_default_export = false; // `export default class {}`: as for a function, `*default*` and "default"
};

// An import attribute (§16.2.2 WithClause): `with { type: "json" }`.
struct ImportAttribute {
    JsString* key = nullptr;
    JsString* value = nullptr;
};

// One name an ImportDeclaration binds: the exporter's name — "default"
// for `import d from`, "*" for `import * as ns from`, else the export's
// own name — and the local binding it becomes.
struct ImportEntry {
    JsString* import_name = nullptr;
    JsString* local_name = nullptr;
};

// ImportDeclaration (§16.2.2): `import 'm'`, `import d from 'm'`, `import
// * as ns from 'm'`, `import { a, b as c } from 'm'`, with or without a
// WithClause. Instantiation reads the Program's tables, not this node;
// evaluating it does nothing.
struct ImportDeclaration : Statement {
    ImportDeclaration()
        : Statement(NodeType::ImportDeclaration)
    {
    }
    JsString* specifier = nullptr;
    std::vector<ImportEntry> entries; // empty for a bare `import 'm'`
    std::vector<ImportAttribute> attributes;
};

// `a as b` in an export list: the local binding (or, after `from`, the
// other module's export) and the name it is exported under.
struct ExportSpecifier {
    JsString* local_name = nullptr;
    JsString* export_name = nullptr;
};

// ExportDeclaration (§16.2.3) in its four shapes: a declaration (`export
// var/let/const/function/class`), a default (`export default expr`, or a
// function or class declaration that may be anonymous), a named list
// (`export { a as b }`, with `from 'm'` a re-export), and a star
// re-export (`export * from 'm'`, `export * as ns from 'm'`). The
// exported names went into the Program's tables as they were parsed;
// evaluating the node evaluates the declaration or the default expression
// and nothing for the other two.
struct ExportDeclaration : Statement {
    ExportDeclaration()
        : Statement(NodeType::ExportDeclaration)
    {
    }
    enum class Kind : std::uint8_t { Declaration, Default, Named, Star };
    Kind kind = Kind::Declaration;
    Statement* declaration = nullptr; // Declaration; Default when a function or class declaration follows
    Expression* expression = nullptr; // Default otherwise: the AssignmentExpression, bound to `*default*`
    std::vector<ExportSpecifier> specifiers; // Named
    JsString* specifier = nullptr; // Named with `from`, and Star: the module specifier
    JsString* star_as = nullptr; // Star: the name of `export * as name from`; null for `export *`
    std::vector<ImportAttribute> attributes;
};

struct ExpressionStatement : Statement {
    ExpressionStatement()
        : Statement(NodeType::ExpressionStatement)
    {
    }
    Expression* expression = nullptr;
};

struct BlockStatement : Statement {
    BlockStatement()
        : Statement(NodeType::BlockStatement)
    {
    }
    std::vector<Statement*> body;
    Declarations declarations; // lexicals and block-level functions only
    ScopeInfo* scope = nullptr; // null when the block declares nothing
};

struct EmptyStatement : Statement {
    EmptyStatement()
        : Statement(NodeType::EmptyStatement)
    {
    }
};

struct DebuggerStatement : Statement {
    DebuggerStatement()
        : Statement(NodeType::DebuggerStatement)
    {
    }
};

struct IfStatement : Statement {
    IfStatement()
        : Statement(NodeType::IfStatement)
    {
    }
    Expression* test = nullptr;
    Statement* consequent = nullptr;
    Statement* alternate = nullptr;
};

struct ForStatement : Statement {
    ForStatement()
        : Statement(NodeType::ForStatement)
    {
    }
    Statement* init = nullptr; // a VariableDeclaration or an ExpressionStatement
    Expression* test = nullptr;
    Expression* update = nullptr;
    Statement* body = nullptr;
    Declarations declarations; // a let/const in the head, copied per iteration (§14.7.4.4)
    ScopeInfo* scope = nullptr; // the head's scope, for a let/const head
};

struct ForInStatement : Statement {
    ForInStatement()
        : Statement(NodeType::ForInStatement)
    {
    }
    VariableDeclaration* declaration = nullptr; // `for (var x in …)`
    Expression* target = nullptr; // `for (x in …)`; declaration is null then
    Expression* object = nullptr;
    Statement* body = nullptr;
    ScopeInfo* scope = nullptr; // the head's scope, for a let/const head
};

struct ForOfStatement : Statement {
    ForOfStatement()
        : Statement(NodeType::ForOfStatement)
    {
    }
    VariableDeclaration* declaration = nullptr; // `for (const x of …)`
    Expression* target = nullptr; // `for (x of …)`; declaration is null then
    Expression* iterable = nullptr;
    Statement* body = nullptr;
    bool is_await = false; // `for await (… of …)` (§14.7.5): the async iteration protocol, awaiting each step
    ScopeInfo* scope = nullptr; // the head's scope, for a let/const head
};

struct WhileStatement : Statement {
    WhileStatement()
        : Statement(NodeType::WhileStatement)
    {
    }
    Expression* test = nullptr;
    Statement* body = nullptr;
};

struct DoWhileStatement : Statement {
    DoWhileStatement()
        : Statement(NodeType::DoWhileStatement)
    {
    }
    Statement* body = nullptr;
    Expression* test = nullptr;
};

struct ReturnStatement : Statement {
    ReturnStatement()
        : Statement(NodeType::ReturnStatement)
    {
    }
    Expression* argument = nullptr;
};

struct BreakStatement : Statement {
    BreakStatement()
        : Statement(NodeType::BreakStatement)
    {
    }
    JsString* label = nullptr;
};

struct ContinueStatement : Statement {
    ContinueStatement()
        : Statement(NodeType::ContinueStatement)
    {
    }
    JsString* label = nullptr;
};

struct ThrowStatement : Statement {
    ThrowStatement()
        : Statement(NodeType::ThrowStatement)
    {
    }
    Expression* argument = nullptr;
};

struct TryStatement : Statement {
    TryStatement()
        : Statement(NodeType::TryStatement)
    {
    }
    BlockStatement* block = nullptr;
    JsString* catch_parameter = nullptr; // null for `catch {`, for a pattern, and when there is no handler
    Expression* catch_pattern = nullptr; // `catch ([a]) {`, `catch ({ message }) {`
    BlockStatement* handler = nullptr;
    BlockStatement* finalizer = nullptr;
    ScopeInfo* scope = nullptr; // the catch parameter's scope
};

struct SwitchCase {
    Expression* test = nullptr; // null for `default:`
    std::vector<Statement*> consequent;
};

struct SwitchStatement : Statement {
    SwitchStatement()
        : Statement(NodeType::SwitchStatement)
    {
    }
    Expression* discriminant = nullptr;
    std::vector<SwitchCase> cases;
    Declarations declarations; // the case block's lexicals
    ScopeInfo* scope = nullptr; // null when the case block declares nothing
};

struct LabeledStatement : Statement {
    LabeledStatement()
        : Statement(NodeType::LabeledStatement)
    {
    }
    JsString* label = nullptr;
    Statement* body = nullptr;
};

struct WithStatement : Statement {
    WithStatement()
        : Statement(NodeType::WithStatement)
    {
    }
    Expression* object = nullptr;
    Statement* body = nullptr;
    ScopeInfo* scope = nullptr; // the object scope around the body
};

// What a module asks of another (§16.2.1.3 ModuleRequest Record): the
// specifier and its import attributes. Two requests with the same
// specifier and the same attributes are one request.
struct ModuleRequest {
    JsString* specifier = nullptr;
    std::vector<ImportAttribute> attributes;
};

// The import and export records of §16.2.1.6.1 (Tables 45 and 46), filled
// by the parser at a module's end; `module_request` names the specifier,
// `import_name` is "default", "*" (the whole namespace — a star export
// leaves `export_name` null, `export * as ns` sets it) or a name, and a
// null field is the specification's null.
struct ImportEntryRecord {
    JsString* module_request = nullptr;
    JsString* import_name = nullptr;
    JsString* local_name = nullptr;
};

struct ExportEntryRecord {
    JsString* export_name = nullptr;
    JsString* module_request = nullptr;
    JsString* import_name = nullptr;
    JsString* local_name = nullptr;
};

class Program {
public:
    std::vector<Statement*> body;
    Declarations declarations;
    bool is_strict = false;
    std::u16string source;
    std::string name; // where it came from, for error messages
    // The engine's own code written in JS (the Streams interfaces): to a
    // page its functions are native — their text is "[native code]" and
    // no stack trace shows their frames.
    bool internal = false;
    // Its functions take a function to call for each element of something
    // (the array methods written in script): optimized code calls a copy
    // of such a function per call site, so that the copy's own sites see
    // one caller's callback.
    bool specialize_calls = false;
    // The Module goal (§16.2): strict throughout, its own environment,
    // and the tables below for the module record built over it. Top-level
    // function declarations are lexical here and sit in
    // `declarations.functions` all the same; an import binding is in no
    // list but `import_entries`.
    bool is_module = false;
    bool has_top_level_await = false; // an `await` outside every function: the body runs as an async one
    std::vector<ModuleRequest> requested_modules; // in source order, each once
    std::vector<ImportEntryRecord> import_entries;
    std::vector<ExportEntryRecord> local_export_entries;
    std::vector<ExportEntryRecord> indirect_export_entries;
    std::vector<ExportEntryRecord> star_export_entries;
    // The program's scope (Program, Module or Eval) and the registers its
    // own code needs for the uncaptured bindings of its blocks.
    ScopeInfo* scope = nullptr;
    std::uint32_t register_count = 0;
    // A module whose own code is resolved to registers and slots as a
    // function's is (one with no direct eval at its top level): `scope`
    // lays its environment out, each top-level binding at its index, and
    // `frame_scopes` are the scopes its body's frame runs, in source order.
    bool resolved = false;
    std::vector<ScopeInfo const*> frame_scopes;
    // A direct eval or a with written at the program's own top level: a name
    // that leaves the program's scope unresolved may then be found by name
    // there first, so it is not certainly the global's.
    bool dynamic = false;
    // The binding names of the big scopes a lazily parsed body has resolved
    // its free names in, by name, built the first time one is looked in.
    std::unordered_map<ScopeInfo const*, std::unordered_map<JsString const*, std::uint32_t>> binding_indexes;

    Program() = default;
    Program(Program const&) = delete;
    Program& operator=(Program const&) = delete;
    ~Program() { destroy_nodes_from(0); }

    ScopeInfo* make_scope(ScopeInfo::Kind kind, std::uint32_t start)
    {
        ScopeInfo& scope_info = m_scopes.emplace_back(&m_arena);
        scope_info.kind = kind;
        scope_info.start = start;
        return &scope_info;
    }
    std::deque<ScopeInfo> const& scopes() const { return m_scopes; }

    // A node lives in the arena; the list is what its destructor is run
    // from, for the lists a node holds.
    template<typename T>
    T* make()
    {
        T* node = new (m_arena.allocate(sizeof(T), alignof(T))) T();
        m_nodes.push_back(node);
        return node;
    }
    FunctionNode* make_function()
    {
        auto node = std::make_unique<FunctionNode>();
        FunctionNode* raw = node.get();
        raw->program = this;
        m_functions.push_back(std::move(node));
        return raw;
    }
    ClassNode* make_class()
    {
        auto node = std::make_unique<ClassNode>();
        ClassNode* raw = node.get();
        m_classes.push_back(std::move(node));
        return raw;
    }
    std::size_t node_count() const { return m_nodes.size(); }
    std::size_t function_count() const { return m_functions.size(); }
    FunctionNode* function_at(std::size_t index) const { return m_functions[index].get(); }

    // A point in the making of the tree, and going back to it: everything
    // made since — nodes, functions, classes, scopes and their bindings —
    // is let go of, which is how the parser drops a body it has checked.
    // Marks are released in the reverse order they were taken.
    struct Mark {
        std::size_t nodes = 0;
        std::size_t functions = 0;
        std::size_t classes = 0;
        std::size_t scopes = 0;
        TreeArena::Mark arena;
    };
    Mark mark() const { return Mark { m_nodes.size(), m_functions.size(), m_classes.size(), m_scopes.size(), m_arena.mark() }; }
    void release_to(Mark const& mark)
    {
        destroy_nodes_from(mark.nodes);
        m_functions.resize(mark.functions);
        m_classes.resize(mark.classes);
        while (m_scopes.size() > mark.scopes)
            m_scopes.pop_back();
        m_arena.release_to(mark.arena);
    }

private:
    void destroy_nodes_from(std::size_t first)
    {
        for (std::size_t i = m_nodes.size(); i > first; --i)
            m_nodes[i - 1]->~Node();
        m_nodes.resize(first);
    }

    // The nodes and the scopes' bindings, allocated from one arena that goes
    // with the Program (they live exactly as long) and is cut back with them;
    // the scopes in a deque, since the parser keeps pointers while it adds
    // more. Declared first, so it is the last to go.
    TreeArena m_arena;
    std::vector<Node*> m_nodes;
    std::vector<std::unique_ptr<FunctionNode>> m_functions;
    std::vector<std::unique_ptr<ClassNode>> m_classes;
    std::deque<ScopeInfo> m_scopes;
};

}
