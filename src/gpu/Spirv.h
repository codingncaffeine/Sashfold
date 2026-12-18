#pragma once

// A SPIR-V module, written word by word: the binary form of a shader that
// Vulkan takes as it is. No shader compiler is linked or run — the
// compositor's few shaders are put together through this at start
// (gpu/Shaders.cpp), and a shading language compiled here later writes its
// output through the same thing. The numbers are the SPIR-V
// specification's (version 1.0, the one every Vulkan takes).

#include <cstdint>
#include <initializer_list>
#include <map>
#include <span>
#include <string_view>
#include <vector>

namespace sashfold::gpu::spirv {

using Id = std::uint32_t;

enum class Op : std::uint16_t {
    ExtInstImport = 11,
    ExtInst = 12,
    MemoryModel = 14,
    EntryPoint = 15,
    ExecutionMode = 16,
    Capability = 17,
    TypeVoid = 19,
    TypeBool = 20,
    TypeInt = 21,
    TypeFloat = 22,
    TypeVector = 23,
    TypeMatrix = 24,
    TypeImage = 25,
    TypeSampler = 26,
    TypeSampledImage = 27,
    TypeArray = 28,
    TypeStruct = 30,
    TypePointer = 32,
    TypeFunction = 33,
    Constant = 43,
    ConstantComposite = 44,
    Function = 54,
    FunctionEnd = 56,
    Variable = 59,
    Load = 61,
    Store = 62,
    AccessChain = 65,
    Decorate = 71,
    MemberDecorate = 72,
    VectorShuffle = 79,
    CompositeConstruct = 80,
    CompositeExtract = 81,
    ImageSampleImplicitLod = 87,
    ConvertSToF = 111,
    FAdd = 129,
    FSub = 131,
    FMul = 133,
    VectorTimesScalar = 142,
    MatrixTimesVector = 145,
    Dot = 148,
    ShiftRightArithmetic = 195,
    BitwiseAnd = 199,
    Label = 248,
    Return = 253,

    // What a compiled shading language needs beyond the compositor's own
    // shaders.
    Name = 5,
    ConstantTrue = 41,
    ConstantFalse = 42,
    ConstantNull = 46,
    FunctionParameter = 55,
    FunctionCall = 57,
    VectorExtractDynamic = 77,
    Transpose = 84,
    ImageSampleExplicitLod = 88,
    ImageSampleDrefImplicitLod = 89,
    ImageSampleDrefExplicitLod = 90,
    ImageFetch = 95,
    Image = 100,
    ImageQuerySizeLod = 103,
    ImageQueryLevels = 106,
    ConvertFToU = 109,
    ConvertFToS = 110,
    ConvertUToF = 112,
    Bitcast = 124,
    SNegate = 126,
    FNegate = 127,
    IAdd = 128,
    ISub = 130,
    IMul = 132,
    UDiv = 134,
    SDiv = 135,
    FDiv = 136,
    UMod = 137,
    SRem = 138,
    FMod = 141,
    MatrixTimesScalar = 143,
    VectorTimesMatrix = 144,
    MatrixTimesMatrix = 146,
    OuterProduct = 147,
    Any = 154,
    All = 155,
    IsNan = 156,
    IsInf = 157,
    LogicalEqual = 164,
    LogicalNotEqual = 165,
    LogicalOr = 166,
    LogicalAnd = 167,
    LogicalNot = 168,
    Select = 169,
    IEqual = 170,
    INotEqual = 171,
    UGreaterThan = 172,
    SGreaterThan = 173,
    UGreaterThanEqual = 174,
    SGreaterThanEqual = 175,
    ULessThan = 176,
    SLessThan = 177,
    ULessThanEqual = 178,
    SLessThanEqual = 179,
    FOrdEqual = 180,
    FUnordNotEqual = 183,
    FOrdLessThan = 184,
    FOrdGreaterThan = 186,
    FOrdLessThanEqual = 188,
    FOrdGreaterThanEqual = 190,
    ShiftRightLogical = 194,
    ShiftLeftLogical = 196,
    BitwiseOr = 197,
    BitwiseXor = 198,
    Not = 200,
    DPdx = 207,
    DPdy = 208,
    Fwidth = 209,
    LoopMerge = 246,
    SelectionMerge = 247,
    Branch = 249,
    BranchConditional = 250,
    Switch = 251,
    Kill = 252,
    ReturnValue = 254,
    Unreachable = 255,
};

enum class StorageClass : std::uint32_t {
    UniformConstant = 0,
    Input = 1,
    Uniform = 2,
    Output = 3,
    PushConstant = 9,
    Function = 7,
    Private = 6,
};

enum class Decoration : std::uint32_t {
    Block = 2,
    BuiltIn = 11,
    Location = 30,
    Binding = 33,
    DescriptorSet = 34,
    Offset = 35,

    RowMajor = 4,
    ColMajor = 5,
    ArrayStride = 6,
    MatrixStride = 7,
    Flat = 14,
    Centroid = 16,
    Invariant = 18,
    XfbBuffer = 36,
    XfbStride = 37,
};

enum class BuiltIn : std::uint32_t {
    Position = 0,
    VertexIndex = 42,

    PointSize = 1,
    FragCoord = 15,
    PointCoord = 16,
    FrontFacing = 17,
    FragDepth = 22,
    InstanceIndex = 43,
};

enum class Capability : std::uint32_t {
    Shader = 1,
    ImageQuery = 50,
    TransformFeedback = 53,
};

enum class ExecutionMode : std::uint32_t {
    OriginUpperLeft = 7,
    Xfb = 11,
    DepthReplacing = 12,
};

// What a picture read through a sampler is shaped like.
enum class Dimension : std::uint32_t {
    Two = 1,
    Three = 2,
    Cube = 3,
};

enum class ExecutionModel : std::uint32_t {
    Vertex = 0,
    Fragment = 4,
};

// The extended instructions of GLSL.std.450 used here.
enum class Glsl : std::uint32_t {
    Floor = 8,
    Fract = 10,
    FClamp = 43,
    FMix = 46,
};

class Module {
public:
    Module();

    // Types and constants: asked for again, the same one is given back.
    Id type_void();
    Id type_bool();
    Id type_int(bool is_signed);
    Id type_float();
    Id type_vector(Id component, std::uint32_t count);
    // A two-dimensional picture of floats, to be read through a sampler.
    Id type_image_2d();
    Id type_sampled_image(Id image);
    Id type_pointer(StorageClass storage, Id pointee);
    Id type_function(Id result, std::initializer_list<Id> parameters = {});
    // A structure is its own type each time.
    Id type_struct(std::initializer_list<Id> members);
    Id constant_float(float value);
    Id constant_int(std::int32_t value);
    Id constant_composite(Id type, std::initializer_list<Id> parts);

    // A variable outside any function: a stage's input or output, a
    // uniform, the push constants.
    Id variable(StorageClass storage, Id pointee_type);
    void decorate(Id target, Decoration decoration, std::initializer_list<std::uint32_t> operands = {});
    void decorate_member(Id structure, std::uint32_t member, Decoration decoration, std::initializer_list<std::uint32_t> operands = {});

    // A function with no parameters; its first block is opened.
    Id begin_function(Id result_type);
    void end_function();
    // An instruction with a result: the result's id.
    Id emit(Op op, Id result_type, std::initializer_list<std::uint32_t> operands);
    // One with none.
    void emit(Op op, std::initializer_list<std::uint32_t> operands);
    Id load(Id type, Id pointer) { return emit(Op::Load, type, { pointer }); }
    void store(Id pointer, Id value) { emit(Op::Store, { pointer, value }); }
    Id glsl(Glsl instruction, Id result_type, std::initializer_list<Id> operands);

    // The function a stage starts at, with every variable of its interface.
    void entry_point(ExecutionModel model, Id function, std::string_view name, std::initializer_list<Id> interface);
    // A fragment shader's pixel (0, 0) is the picture's top left corner.
    void origin_upper_left(Id function);

    // The module as Vulkan takes it.
    std::vector<std::uint32_t> words() const;

    // What a compiled shading language needs beyond the compositor's own
    // shaders: more types, functions with parameters and variables of
    // their own, blocks and branches by id, and operands given as a span
    // where their count is not known when the call is written.
    Id fresh_id() { return fresh(); }
    Id type_matrix(Id column, std::uint32_t columns);
    // A picture of `sampled` (a float or an integer type), to be read
    // through a sampler.
    Id type_image(Id sampled, Dimension dimension, bool depth, bool layered);
    // An array is the same type each time it is asked for; one laid out in
    // a block (`stride` bytes from element to element) is its own.
    Id type_array(Id element, std::uint32_t length);
    Id type_array_laid_out(Id element, std::uint32_t length, std::uint32_t stride);
    Id type_struct(std::span<Id const> members);
    Id type_function(Id result, std::span<Id const> parameters);
    Id constant_uint(std::uint32_t value);
    Id constant_bool(bool value);
    // Zero, in every part, of any type.
    Id constant_null(Id type);
    Id constant_composite(Id type, std::span<Id const> parts);
    // A variable outside any function that starts at `initializer`.
    Id variable(StorageClass storage, Id pointee_type, Id initializer);
    void decorate(Id target, Decoration decoration, std::uint32_t operand) { decorate(target, decoration, { operand }); }
    // A name for whoever reads the module's disassembly.
    void name(Id target, std::string_view text);
    void capability(Capability capability);
    void execution_mode(Id function, ExecutionMode mode);

    // A function with parameters; `parameters` is given their ids and the
    // first block is opened. It is ended by close_function, which adds no
    // return of its own: every block must have been ended by then.
    Id open_function(Id result_type, std::span<Id const> parameter_types, std::vector<Id>& parameters);
    // A variable of the open function: declared at the function's start
    // whenever it is asked for.
    Id local_variable(Id pointee_type);
    void close_function();
    Id emit(Op op, Id result_type, std::span<std::uint32_t const> operands);
    void emit(Op op, std::span<std::uint32_t const> operands);
    // Any extended instruction of GLSL.std.450, by its number.
    Id glsl(std::uint32_t instruction, Id result_type, std::span<Id const> operands);
    void entry_point(ExecutionModel model, Id function, std::string_view name, std::span<Id const> interface);
    // How many words of instructions the functions hold so far.
    std::size_t size() const { return m_functions.size() + m_declarations.size(); }

private:
    using Words = std::vector<std::uint32_t>;
    static void put(Words& section, Op op, std::span<std::uint32_t const> operands);
    static void put_string(Words& operands, std::string_view text);
    Id fresh() { return m_next++; }
    // The id of a type or constant declared with these words (the result id
    // goes at `result_at` of the operands), declared once.
    Id declared(Op op, Words operands, std::size_t result_at = 0);

    Id m_next = 1;
    Id m_glsl = 0;
    Words m_entry_points;
    Words m_execution_modes;
    Words m_decorations;
    Words m_declarations; // types, constants, variables outside functions
    Words m_functions;
    std::map<std::pair<Op, Words>, Id> m_known;

    // More capabilities than the first, names, and the open function's
    // variables with where in m_functions they go.
    Words m_capabilities;
    Words m_names;
    Words m_locals;
    std::size_t m_locals_at = 0;
};

}
