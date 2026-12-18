#pragma once

// The language's built-in functions, each form of each one, and the values
// of constant expressions: what an operator, a constructor or a built-in
// function gives when everything it is given is known.

#include "gpu/glsl/Tree.h"

#include <bit>
#include <span>

namespace sashfold::gpu::glsl {

enum class BuiltinOp : std::uint8_t {
    Radians,
    Degrees,
    Sin,
    Cos,
    Tan,
    Asin,
    Acos,
    Atan,
    Atan2,
    Sinh,
    Cosh,
    Tanh,
    Asinh,
    Acosh,
    Atanh,
    Pow,
    Exp,
    Log,
    Exp2,
    Log2,
    Sqrt,
    InverseSqrt,
    Abs,
    Sign,
    Floor,
    Trunc,
    Round,
    RoundEven,
    Ceil,
    Fract,
    Mod,
    Modf,
    Min,
    Max,
    Clamp,
    Mix,
    Step,
    SmoothStep,
    IsNan,
    IsInf,
    FloatBitsToInt,
    FloatBitsToUint,
    IntBitsToFloat,
    UintBitsToFloat,
    PackSnorm2x16,
    UnpackSnorm2x16,
    PackUnorm2x16,
    UnpackUnorm2x16,
    PackHalf2x16,
    UnpackHalf2x16,
    Length,
    Distance,
    Dot,
    Cross,
    Normalize,
    FaceForward,
    Reflect,
    Refract,
    MatrixCompMult,
    OuterProduct,
    Transpose,
    Determinant,
    Inverse,
    LessThan,
    LessThanEqual,
    GreaterThan,
    GreaterThanEqual,
    Equal,
    NotEqual,
    Any,
    All,
    Not,
    DFdx,
    DFdy,
    Fwidth,
    // A texture read through its sampler; `flags` say which of the forms.
    Texture,
    TexelFetch,
    TextureSize,
};

// What a texture function's arguments are after the sampler and the
// coordinate, in this order: the level or the two derivatives, the offset,
// the bias.
enum TextureFlag : std::uint8_t {
    TextureProj = 1,
    TextureLod = 2,
    TextureGrad = 4,
    TextureOffset = 8,
    TextureBias = 16,
};

enum class BuiltinExtension : std::uint8_t {
    None,
    StandardDerivatives,
    ShaderTextureLod,
};

struct BuiltinFunction {
    std::string_view name;
    BuiltinOp op = BuiltinOp::Sin;
    Type result;
    Type parameters[5];
    std::uint8_t parameter_count = 0;
    // Which parameter is `out`, 0xff for none.
    std::uint8_t out_parameter = 0xff;
    std::uint8_t flags = 0;
    // Bit 0 for GLSL ES 1.00, bit 1 for 3.00.
    std::uint8_t versions = 3;
    // Bit 0 for the vertex stage, bit 1 for the fragment stage.
    std::uint8_t stages = 3;
    BuiltinExtension extension = BuiltinExtension::None;
};

// Every form of the function of that name, whatever version or stage it
// belongs to; empty when the name is no built-in function's.
std::span<BuiltinFunction const> find_builtins(std::string_view name);

// Null from each of these when the value is not to be had (a texture
// function, a value too large to keep).
Value fold_builtin(BuiltinFunction const& function, std::vector<Expr*> const& args);
Value fold_unary(Operator op, Type const& type, Words const& operand);
Value fold_binary(Operator op, Type const& left_type, Words const& left, Type const& right_type, Words const& right, Type const& result);
// A constructor of anything but a structure or an array, whose value is
// its arguments' in a row.
Value fold_construct(Type const& type, std::vector<Expr*> const& args);

inline float as_float(std::uint32_t bits) { return std::bit_cast<float>(bits); }
inline std::uint32_t float_bits(float value) { return std::bit_cast<std::uint32_t>(value); }

}
