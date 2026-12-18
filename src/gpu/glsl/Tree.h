#pragma once

// What a shader is once it has been read: its types, variables, functions
// and statements, every expression with its type and — where it is a
// constant expression — its value. The parser makes it, the checker goes
// over it for the rules that need the whole of it, and the linker and the
// code generator read it; nothing in it changes after compile returns.

#include "gpu/glsl/Compiler.h"

#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::gpu::glsl {

enum class Base : std::uint8_t {
    Void,
    Float,
    Int,
    UInt,
    Bool,
    Sampler,
    Struct,
};

enum class Precision : std::uint8_t {
    None,
    Low,
    Medium,
    High,
};

enum class SamplerKind : std::uint8_t {
    Float2D,
    Float3D,
    FloatCube,
    Float2DArray,
    Shadow2D,
    ShadowCube,
    Shadow2DArray,
    Int2D,
    Int3D,
    IntCube,
    Int2DArray,
    UInt2D,
    UInt3D,
    UIntCube,
    UInt2DArray,
};

struct Structure;

// A scalar has one row and one column, a vector `rows` components in one
// column, a matrix `columns` columns of `rows` components. `array` is the
// number of elements, 0 for what is not an array (the language has no
// arrays of arrays).
struct Type {
    Base base = Base::Void;
    std::uint8_t columns = 1;
    std::uint8_t rows = 1;
    SamplerKind sampler = SamplerKind::Float2D;
    Precision precision = Precision::None;
    int array = 0;
    Structure const* structure = nullptr;

    bool is_array() const { return array != 0; }
    bool is_void() const { return base == Base::Void; }
    bool is_struct() const { return base == Base::Struct; }
    bool is_sampler() const { return base == Base::Sampler; }
    bool is_numeric() const { return base == Base::Float || base == Base::Int || base == Base::UInt; }
    bool is_arithmetic() const { return is_numeric() || base == Base::Bool; }
    bool is_scalar() const { return !is_array() && is_arithmetic() && columns == 1 && rows == 1; }
    bool is_vector() const { return !is_array() && is_arithmetic() && columns == 1 && rows > 1; }
    bool is_matrix() const { return !is_array() && columns > 1; }
    bool is_integer() const { return base == Base::Int || base == Base::UInt; }
    // The scalars in one element.
    int components() const { return columns * rows; }
    // The same type with another precision is the same type.
    bool same(Type const& other) const
    {
        return base == other.base && columns == other.columns && rows == other.rows && array == other.array
            && (base != Base::Sampler || sampler == other.sampler) && (base != Base::Struct || structure == other.structure);
    }
    // One element of an array.
    Type element() const
    {
        Type type = *this;
        type.array = 0;
        return type;
    }
    Type with_base(Base other) const
    {
        Type type = *this;
        type.base = other;
        return type;
    }
};

inline Type scalar_type(Base base)
{
    Type type;
    type.base = base;
    return type;
}

inline Type vector_type(Base base, int size)
{
    Type type;
    type.base = base;
    type.rows = static_cast<std::uint8_t>(size);
    return type;
}

inline Type matrix_type(int columns, int rows)
{
    Type type;
    type.base = Base::Float;
    type.columns = static_cast<std::uint8_t>(columns);
    type.rows = static_cast<std::uint8_t>(rows);
    return type;
}

inline Type sampler_type(SamplerKind kind)
{
    Type type;
    type.base = Base::Sampler;
    type.sampler = kind;
    return type;
}

struct Field {
    std::string name;
    Type type;
    // In a uniform block: how a matrix in it is stored.
    bool row_major = false;
};

struct Structure {
    std::string name;
    std::vector<Field> fields;
    // 1 for a structure with no structure in it.
    int nesting = 1;
    bool has_sampler = false;
    bool has_array = false;
    bool has_structure = false;
    bool has_bool = false;
    bool has_integer = false;
    bool has_matrix = false;
};

// How many scalars a value of the type holds, never more than `limit + 1`.
std::uint64_t scalar_count(Type const& type, std::uint64_t limit = 1u << 30);
// How many samplers.
std::uint64_t sampler_count(Type const& type, std::uint64_t limit = 1u << 30);
bool contains_sampler(Type const& type);
bool contains_base(Type const& type, Base base);
// "vec3", "mat2x3", "sampler2D", a structure's name; with "[n]" for an array.
std::string type_name(Type const& type);
GlType gl_type(Type const& type);

// A constant's scalars in order, each in 32 bits as its type has it
// (a bool as 0 or 1), a matrix column by column, a structure field by
// field, an array element by element.
using Words = std::vector<std::uint32_t>;
using Value = std::shared_ptr<Words const>;

// No constant expression is folded past this many scalars.
constexpr std::size_t largest_constant = 65536;

enum class Storage : std::uint8_t {
    Local,
    Global,
    Constant,
    Parameter,
    Uniform,
    // A vertex shader's input.
    Attribute,
    // A vertex shader's output.
    VaryingOut,
    // A fragment shader's input.
    VaryingIn,
    // A fragment shader's own output (3.00).
    FragmentOut,
    Builtin,
};

enum class Direction : std::uint8_t {
    In,
    Out,
    InOut,
};

enum class BuiltinVariable : std::uint8_t {
    None,
    Position,
    PointSize,
    FragCoord,
    FrontFacing,
    PointCoord,
    FragColor,
    FragData,
    FragDepth,
    VertexId,
    InstanceId,
    DepthRange,
};

struct Expr;
struct Block;

struct Variable {
    std::string name;
    Type type;
    Storage storage = Storage::Local;
    Direction direction = Direction::In;
    BuiltinVariable builtin = BuiltinVariable::None;
    // Never assigned to: a constant, a uniform, an input, a const parameter.
    bool read_only = false;
    bool invariant = false;
    bool flat = false;
    bool centroid = false;
    int line = 0;
    // layout(location = n), -1 when not said.
    int location = -1;
    // A uniform block's instance, or a member of one that has no instance
    // name.
    Block const* block = nullptr;
    int member = -1;
    // A constant's value.
    Value value;
    // What a global or local starts at when that is not a constant.
    Expr const* initializer = nullptr;
    // A place in the shader's list of all its variables.
    int index = 0;
    // Read or written in a function that main reaches.
    bool used = false;
    bool written = false;
};

enum class BlockLayout : std::uint8_t {
    Shared,
    Packed,
    Std140,
};

struct Block {
    std::string name;
    // Empty when its members are named on their own.
    std::string instance;
    int array = 0;
    BlockLayout layout = BlockLayout::Shared;
    // The members, as a structure.
    Structure const* structure = nullptr;
    // With no instance name: a variable for each member.
    std::vector<Variable*> members;
    Variable* variable = nullptr;
    int line = 0;
    bool used = false;
};

enum class Operator : std::uint8_t {
    Add,
    Subtract,
    Multiply,
    Divide,
    Modulo,
    ShiftLeft,
    ShiftRight,
    BitAnd,
    BitOr,
    BitXor,
    LogicalAnd,
    LogicalOr,
    LogicalXor,
    Equal,
    NotEqual,
    Less,
    Greater,
    LessEqual,
    GreaterEqual,
    Negate,
    Plus,
    LogicalNot,
    BitNot,
    PreIncrement,
    PreDecrement,
    PostIncrement,
    PostDecrement,
    // Plain assignment; an Assign expression with any other operator is
    // that operator's compound assignment.
    Assign,
};

struct Function;
struct BuiltinFunction;

enum class ExprKind : std::uint8_t {
    // Its value says everything.
    Constant,
    Variable,
    Unary,
    Binary,
    Assign,
    Ternary,
    // args[0][args[1]]
    Index,
    // args[0].field, `member` the field's place in the structure.
    Field,
    Swizzle,
    Call,
    Builtin,
    // A constructor of `type` from the arguments.
    Construct,
    Comma,
};

struct Expr {
    ExprKind kind = ExprKind::Constant;
    Operator op = Operator::Add;
    Type type;
    int line = 0;
    // How many levels of operands are under it.
    int depth = 1;
    // Set when it is a constant expression.
    Value value;
    Variable* variable = nullptr;
    Function* function = nullptr;
    BuiltinFunction const* builtin = nullptr;
    std::vector<Expr*> args;
    int member = 0;
    std::uint8_t swizzle[4] = { 0, 0, 0, 0 };
    std::uint8_t swizzle_count = 0;
};

enum class StmtKind : std::uint8_t {
    Empty,
    // Statements in a scope of their own.
    Block,
    // Statements in the scope around them: one declaration's variables.
    Sequence,
    Expression,
    // A variable comes to be, set to `expr` when there is one.
    Declaration,
    If,
    For,
    While,
    DoWhile,
    Switch,
    Case,
    Default,
    Break,
    Continue,
    Return,
    Discard,
};

struct Stmt {
    StmtKind kind = StmtKind::Empty;
    int line = 0;
    // The condition, the returned value, the expression, a declaration's
    // initializer, a case's label.
    Expr* expr = nullptr;
    // A for loop's step.
    Expr* step = nullptr;
    // A for loop's first clause.
    Stmt* init = nullptr;
    Stmt* body = nullptr;
    Stmt* otherwise = nullptr;
    Variable* variable = nullptr;
    std::vector<Stmt*> children;
    // A loop's condition declares a variable (`while (bool b = ...)`).
    Stmt* condition_declaration = nullptr;
};

struct Function {
    std::string name;
    Type result;
    std::vector<Variable*> parameters;
    Stmt* body = nullptr;
    int line = 0;
    int index = 0;
    // The functions it calls.
    std::vector<Function*> calls;
    // main reaches it.
    bool reached = false;
    // Declared without a body somewhere.
    bool prototyped = false;
};

// One stage's source, read and checked.
class ShaderData final : public Shader {
public:
    Stage stage() const override { return m_stage; }
    int version() const override { return m_version; }

    Stage m_stage = Stage::Vertex;
    int m_version = 100;
    Options options;

    std::deque<Expr> exprs;
    std::deque<Stmt> stmts;
    std::deque<Variable> variables;
    std::deque<Function> function_store;
    std::deque<Structure> structures;
    std::deque<Block> block_store;

    // Outside any function, in the order declared.
    std::vector<Variable*> globals;
    std::vector<Function*> functions;
    std::vector<Block*> blocks;
    Function* main = nullptr;
    // The built-in variables the source names.
    std::vector<Variable*> builtins;

    bool discards = false;
    bool writes_frag_depth = false;
    // #pragma STDGL invariant(all)
    bool invariant_all = false;
    // The fragment shader's default precision for float, what a uniform
    // declared without one in both stages is compared by.
    std::string warnings;

    Variable* builtin(BuiltinVariable which) const
    {
        for (Variable* variable : builtins) {
            if (variable->builtin == which)
                return variable;
        }
        return nullptr;
    }
};

// The faults found in a source, as the info log has them.
class Log {
public:
    void error(int line, std::string_view what);
    void warning(int line, std::string_view what);
    int errors() const { return m_errors; }
    // So many faults that reading on is pointless.
    bool full() const { return m_errors >= 64; }
    std::string const& text() const { return m_text; }

private:
    std::string m_text;
    int m_errors = 0;
    int m_warnings = 0;
};

// The limits a hostile source is held to. What is kept of a source is
// about a hundred times its size at the worst, which is what the first of
// them answers for.
constexpr std::size_t largest_source = 1u << 20;
constexpr std::size_t most_tokens = 1u << 20;
constexpr int deepest_nesting = 200;
constexpr int deepest_expression = 256;
// The scalars a variable that is not a uniform may hold.
constexpr std::uint64_t largest_variable = 1u << 22;

}
