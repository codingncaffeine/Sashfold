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
};

enum class StorageClass : std::uint32_t {
    UniformConstant = 0,
    Input = 1,
    Uniform = 2,
    Output = 3,
    PushConstant = 9,
    Function = 7,
};

enum class Decoration : std::uint32_t {
    Block = 2,
    BuiltIn = 11,
    Location = 30,
    Binding = 33,
    DescriptorSet = 34,
    Offset = 35,
};

enum class BuiltIn : std::uint32_t {
    Position = 0,
    VertexIndex = 42,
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
};

}
