#include "gpu/glsl/Builtins.h"

#include <algorithm>
#include <cmath>
#include <initializer_list>

namespace sashfold::gpu::glsl {

namespace {

constexpr std::uint8_t v100 = 1;
constexpr std::uint8_t v300 = 2;
constexpr std::uint8_t both = 3;
constexpr std::uint8_t vertex_only = 1;
constexpr std::uint8_t fragment_only = 2;

Type gen(Base base, int size) { return size == 1 ? scalar_type(base) : vector_type(base, size); }

class Table {
public:
    Table();
    std::vector<BuiltinFunction> functions;

private:
    BuiltinFunction& add(std::string_view name, BuiltinOp op, Type result, std::initializer_list<Type> parameters, std::uint8_t versions = both)
    {
        BuiltinFunction function;
        function.name = name;
        function.op = op;
        function.result = result;
        for (Type const& parameter : parameters)
            function.parameters[function.parameter_count++] = parameter;
        function.versions = versions;
        functions.push_back(function);
        return functions.back();
    }
    void texture(std::string_view name, SamplerKind kind, Type coordinate, std::uint8_t flags, std::uint8_t versions = v300, std::uint8_t stages = both, BuiltinExtension extension = BuiltinExtension::None);
    void texture_family(std::string_view name, std::uint8_t flags);
};

// A texture function's forms: with a bias as well where it may take one,
// that form for the fragment stage alone.
void Table::texture(std::string_view name, SamplerKind kind, Type coordinate, std::uint8_t flags, std::uint8_t versions, std::uint8_t stages, BuiltinExtension extension)
{
    bool const shadow = kind == SamplerKind::Shadow2D || kind == SamplerKind::ShadowCube || kind == SamplerKind::Shadow2DArray;
    bool const cube = kind == SamplerKind::FloatCube || kind == SamplerKind::IntCube || kind == SamplerKind::UIntCube || kind == SamplerKind::ShadowCube;
    bool const three = kind == SamplerKind::Float3D || kind == SamplerKind::Int3D || kind == SamplerKind::UInt3D;
    Base base = Base::Float;
    if (kind >= SamplerKind::Int2D && kind <= SamplerKind::Int2DArray)
        base = Base::Int;
    if (kind >= SamplerKind::UInt2D)
        base = Base::UInt;
    Type const result = shadow ? scalar_type(Base::Float) : vector_type(base, 4);
    Type const derivative = vector_type(Base::Float, cube || three ? 3 : 2);
    Type const offset = vector_type(Base::Int, three ? 3 : 2);
    for (int with_bias = 0; with_bias < 2; ++with_bias) {
        if (with_bias && !(flags & TextureBias))
            break;
        BuiltinFunction function;
        function.name = name;
        function.op = BuiltinOp::Texture;
        function.result = result;
        function.parameters[function.parameter_count++] = sampler_type(kind);
        function.parameters[function.parameter_count++] = coordinate;
        if (flags & TextureLod)
            function.parameters[function.parameter_count++] = scalar_type(Base::Float);
        if (flags & TextureGrad) {
            function.parameters[function.parameter_count++] = derivative;
            function.parameters[function.parameter_count++] = derivative;
        }
        if (flags & TextureOffset)
            function.parameters[function.parameter_count++] = offset;
        function.flags = static_cast<std::uint8_t>(flags & ~TextureBias);
        function.stages = stages;
        if (with_bias) {
            function.parameters[function.parameter_count++] = scalar_type(Base::Float);
            function.flags |= TextureBias;
            function.stages = fragment_only;
        }
        function.versions = versions;
        function.extension = extension;
        functions.push_back(function);
    }
}

// One of GLSL ES 3.00's texture functions over the samplers it takes.
// `flags` say what follows the coordinate.
void Table::texture_family(std::string_view name, std::uint8_t flags)
{
    bool const proj = flags & TextureProj;
    bool const offset = flags & TextureOffset;
    bool const lod = flags & TextureLod;
    bool const grad = flags & TextureGrad;
    Type const vec2 = vector_type(Base::Float, 2);
    Type const vec3 = vector_type(Base::Float, 3);
    Type const vec4 = vector_type(Base::Float, 4);
    constexpr SamplerKind two[] = { SamplerKind::Float2D, SamplerKind::Int2D, SamplerKind::UInt2D };
    constexpr SamplerKind three[] = { SamplerKind::Float3D, SamplerKind::Int3D, SamplerKind::UInt3D };
    constexpr SamplerKind cube[] = { SamplerKind::FloatCube, SamplerKind::IntCube, SamplerKind::UIntCube };
    constexpr SamplerKind layered[] = { SamplerKind::Float2DArray, SamplerKind::Int2DArray, SamplerKind::UInt2DArray };
    for (int g = 0; g < 3; ++g) {
        if (proj) {
            texture(name, two[g], vec3, flags);
            texture(name, two[g], vec4, flags);
            texture(name, three[g], vec4, flags);
            continue;
        }
        texture(name, two[g], vec2, flags);
        texture(name, three[g], vec3, flags);
        if (!offset)
            texture(name, cube[g], vec3, flags);
        texture(name, layered[g], vec3, flags);
    }
    if (proj) {
        texture(name, SamplerKind::Shadow2D, vec4, flags);
        return;
    }
    texture(name, SamplerKind::Shadow2D, vec3, flags);
    // The cube and the layered shadow samplers have no level-of-detail
    // forms, and of the two only the layered one takes an offset (with
    // derivatives).
    if (!lod && !offset)
        texture(name, SamplerKind::ShadowCube, vec4, flags);
    if (!lod && (!offset || grad))
        texture(name, SamplerKind::Shadow2DArray, vec4, static_cast<std::uint8_t>(flags & ~TextureBias));
}

Table::Table()
{
    Type const float_type = scalar_type(Base::Float);
    Type const int_type = scalar_type(Base::Int);
    Type const uint_type = scalar_type(Base::UInt);
    Type const bool_type = scalar_type(Base::Bool);
    Type const vec2 = vector_type(Base::Float, 2);
    Type const vec3 = vector_type(Base::Float, 3);
    Type const vec4 = vector_type(Base::Float, 4);

    struct Named {
        std::string_view name;
        BuiltinOp op;
        std::uint8_t versions;
    };
    constexpr Named unary[] = {
        { "radians", BuiltinOp::Radians, both },
        { "degrees", BuiltinOp::Degrees, both },
        { "sin", BuiltinOp::Sin, both },
        { "cos", BuiltinOp::Cos, both },
        { "tan", BuiltinOp::Tan, both },
        { "asin", BuiltinOp::Asin, both },
        { "acos", BuiltinOp::Acos, both },
        { "atan", BuiltinOp::Atan, both },
        { "sinh", BuiltinOp::Sinh, v300 },
        { "cosh", BuiltinOp::Cosh, v300 },
        { "tanh", BuiltinOp::Tanh, v300 },
        { "asinh", BuiltinOp::Asinh, v300 },
        { "acosh", BuiltinOp::Acosh, v300 },
        { "atanh", BuiltinOp::Atanh, v300 },
        { "exp", BuiltinOp::Exp, both },
        { "log", BuiltinOp::Log, both },
        { "exp2", BuiltinOp::Exp2, both },
        { "log2", BuiltinOp::Log2, both },
        { "sqrt", BuiltinOp::Sqrt, both },
        { "inversesqrt", BuiltinOp::InverseSqrt, both },
        { "abs", BuiltinOp::Abs, both },
        { "sign", BuiltinOp::Sign, both },
        { "floor", BuiltinOp::Floor, both },
        { "trunc", BuiltinOp::Trunc, v300 },
        { "round", BuiltinOp::Round, v300 },
        { "roundEven", BuiltinOp::RoundEven, v300 },
        { "ceil", BuiltinOp::Ceil, both },
        { "fract", BuiltinOp::Fract, both },
        { "normalize", BuiltinOp::Normalize, both },
    };
    constexpr Named binary[] = {
        { "atan", BuiltinOp::Atan2, both },
        { "pow", BuiltinOp::Pow, both },
        { "mod", BuiltinOp::Mod, both },
        { "min", BuiltinOp::Min, both },
        { "max", BuiltinOp::Max, both },
        { "step", BuiltinOp::Step, both },
        { "reflect", BuiltinOp::Reflect, both },
    };
    for (int n = 1; n <= 4; ++n) {
        Type const f = gen(Base::Float, n);
        Type const i = gen(Base::Int, n);
        Type const u = gen(Base::UInt, n);
        Type const b = gen(Base::Bool, n);
        for (Named const& entry : unary)
            add(entry.name, entry.op, f, { f }, entry.versions);
        for (Named const& entry : binary)
            add(entry.name, entry.op, f, { f, f }, entry.versions);
        add("clamp", BuiltinOp::Clamp, f, { f, f, f });
        add("mix", BuiltinOp::Mix, f, { f, f, f });
        add("smoothstep", BuiltinOp::SmoothStep, f, { f, f, f });
        add("faceforward", BuiltinOp::FaceForward, f, { f, f, f });
        add("refract", BuiltinOp::Refract, f, { f, f, float_type });
        add("length", BuiltinOp::Length, float_type, { f });
        add("distance", BuiltinOp::Distance, float_type, { f, f });
        add("dot", BuiltinOp::Dot, float_type, { f, f });
        if (n > 1) {
            add("mod", BuiltinOp::Mod, f, { f, float_type });
            add("min", BuiltinOp::Min, f, { f, float_type });
            add("max", BuiltinOp::Max, f, { f, float_type });
            add("clamp", BuiltinOp::Clamp, f, { f, float_type, float_type });
            add("mix", BuiltinOp::Mix, f, { f, f, float_type });
            add("step", BuiltinOp::Step, f, { float_type, f });
            add("smoothstep", BuiltinOp::SmoothStep, f, { float_type, float_type, f });
        }
        // What GLSL ES 3.00 adds for integers and bits.
        add("abs", BuiltinOp::Abs, i, { i }, v300);
        add("sign", BuiltinOp::Sign, i, { i }, v300);
        for (Type const& t : { i, u }) {
            Type const one = scalar_type(t.base);
            add("min", BuiltinOp::Min, t, { t, t }, v300);
            add("max", BuiltinOp::Max, t, { t, t }, v300);
            add("clamp", BuiltinOp::Clamp, t, { t, t, t }, v300);
            if (n > 1) {
                add("min", BuiltinOp::Min, t, { t, one }, v300);
                add("max", BuiltinOp::Max, t, { t, one }, v300);
                add("clamp", BuiltinOp::Clamp, t, { t, one, one }, v300);
            }
        }
        add("mix", BuiltinOp::Mix, f, { f, f, b }, v300);
        add("modf", BuiltinOp::Modf, f, { f, f }, v300).out_parameter = 1;
        add("isnan", BuiltinOp::IsNan, b, { f }, v300);
        add("isinf", BuiltinOp::IsInf, b, { f }, v300);
        add("floatBitsToInt", BuiltinOp::FloatBitsToInt, i, { f }, v300);
        add("floatBitsToUint", BuiltinOp::FloatBitsToUint, u, { f }, v300);
        add("intBitsToFloat", BuiltinOp::IntBitsToFloat, f, { i }, v300);
        add("uintBitsToFloat", BuiltinOp::UintBitsToFloat, f, { u }, v300);
        for (Named const& entry : { Named { "dFdx", BuiltinOp::DFdx, both }, Named { "dFdy", BuiltinOp::DFdy, both }, Named { "fwidth", BuiltinOp::Fwidth, both } }) {
            BuiltinFunction& old = add(entry.name, entry.op, f, { f }, v100);
            old.stages = fragment_only;
            old.extension = BuiltinExtension::StandardDerivatives;
            add(entry.name, entry.op, f, { f }, v300).stages = fragment_only;
        }
        if (n > 1) {
            constexpr Named relational[] = {
                { "lessThan", BuiltinOp::LessThan, both },
                { "lessThanEqual", BuiltinOp::LessThanEqual, both },
                { "greaterThan", BuiltinOp::GreaterThan, both },
                { "greaterThanEqual", BuiltinOp::GreaterThanEqual, both },
                { "equal", BuiltinOp::Equal, both },
                { "notEqual", BuiltinOp::NotEqual, both },
            };
            for (Named const& entry : relational) {
                add(entry.name, entry.op, b, { f, f });
                add(entry.name, entry.op, b, { i, i });
                add(entry.name, entry.op, b, { u, u }, v300);
            }
            add("equal", BuiltinOp::Equal, b, { b, b });
            add("notEqual", BuiltinOp::NotEqual, b, { b, b });
            add("any", BuiltinOp::Any, bool_type, { b });
            add("all", BuiltinOp::All, bool_type, { b });
            add("not", BuiltinOp::Not, b, { b });
        }
    }
    add("cross", BuiltinOp::Cross, vec3, { vec3, vec3 });
    for (int columns = 2; columns <= 4; ++columns) {
        for (int rows = 2; rows <= 4; ++rows) {
            Type const m = matrix_type(columns, rows);
            add("matrixCompMult", BuiltinOp::MatrixCompMult, m, { m, m }, columns == rows ? both : v300);
            add("outerProduct", BuiltinOp::OuterProduct, m, { vector_type(Base::Float, rows), vector_type(Base::Float, columns) }, v300);
            add("transpose", BuiltinOp::Transpose, matrix_type(rows, columns), { m }, v300);
        }
        Type const square = matrix_type(columns, columns);
        add("determinant", BuiltinOp::Determinant, float_type, { square }, v300);
        add("inverse", BuiltinOp::Inverse, square, { square }, v300);
    }
    add("packSnorm2x16", BuiltinOp::PackSnorm2x16, uint_type, { vec2 }, v300);
    add("unpackSnorm2x16", BuiltinOp::UnpackSnorm2x16, vec2, { uint_type }, v300);
    add("packUnorm2x16", BuiltinOp::PackUnorm2x16, uint_type, { vec2 }, v300);
    add("unpackUnorm2x16", BuiltinOp::UnpackUnorm2x16, vec2, { uint_type }, v300);
    add("packHalf2x16", BuiltinOp::PackHalf2x16, uint_type, { vec2 }, v300);
    add("unpackHalf2x16", BuiltinOp::UnpackHalf2x16, vec2, { uint_type }, v300);

    // GLSL ES 1.00's texture functions: the ones that name a level belong
    // to the vertex stage, unless they are the extension's.
    texture("texture2D", SamplerKind::Float2D, vec2, TextureBias, v100);
    texture("texture2DProj", SamplerKind::Float2D, vec3, TextureProj | TextureBias, v100);
    texture("texture2DProj", SamplerKind::Float2D, vec4, TextureProj | TextureBias, v100);
    texture("textureCube", SamplerKind::FloatCube, vec3, TextureBias, v100);
    texture("texture2DLod", SamplerKind::Float2D, vec2, TextureLod, v100, vertex_only);
    texture("texture2DProjLod", SamplerKind::Float2D, vec3, TextureProj | TextureLod, v100, vertex_only);
    texture("texture2DProjLod", SamplerKind::Float2D, vec4, TextureProj | TextureLod, v100, vertex_only);
    texture("textureCubeLod", SamplerKind::FloatCube, vec3, TextureLod, v100, vertex_only);
    BuiltinExtension const lod = BuiltinExtension::ShaderTextureLod;
    texture("texture2DLodEXT", SamplerKind::Float2D, vec2, TextureLod, v100, fragment_only, lod);
    texture("texture2DProjLodEXT", SamplerKind::Float2D, vec3, TextureProj | TextureLod, v100, fragment_only, lod);
    texture("texture2DProjLodEXT", SamplerKind::Float2D, vec4, TextureProj | TextureLod, v100, fragment_only, lod);
    texture("textureCubeLodEXT", SamplerKind::FloatCube, vec3, TextureLod, v100, fragment_only, lod);
    texture("texture2DGradEXT", SamplerKind::Float2D, vec2, TextureGrad, v100, both, lod);
    texture("texture2DProjGradEXT", SamplerKind::Float2D, vec3, TextureProj | TextureGrad, v100, both, lod);
    texture("texture2DProjGradEXT", SamplerKind::Float2D, vec4, TextureProj | TextureGrad, v100, both, lod);
    texture("textureCubeGradEXT", SamplerKind::FloatCube, vec3, TextureGrad, v100, both, lod);

    texture_family("texture", TextureBias);
    texture_family("textureProj", TextureProj | TextureBias);
    texture_family("textureLod", TextureLod);
    texture_family("textureOffset", TextureOffset | TextureBias);
    texture_family("textureProjOffset", TextureProj | TextureOffset | TextureBias);
    texture_family("textureLodOffset", TextureLod | TextureOffset);
    texture_family("textureProjLod", TextureProj | TextureLod);
    texture_family("textureProjLodOffset", TextureProj | TextureLod | TextureOffset);
    texture_family("textureGrad", TextureGrad);
    texture_family("textureGradOffset", TextureGrad | TextureOffset);
    texture_family("textureProjGrad", TextureProj | TextureGrad);
    texture_family("textureProjGradOffset", TextureProj | TextureGrad | TextureOffset);

    Type const ivec2 = vector_type(Base::Int, 2);
    Type const ivec3 = vector_type(Base::Int, 3);
    struct Fetch {
        SamplerKind kind;
        Type coordinate;
        Type offset;
    };
    Fetch const fetches[] = {
        { SamplerKind::Float2D, ivec2, ivec2 },
        { SamplerKind::Int2D, ivec2, ivec2 },
        { SamplerKind::UInt2D, ivec2, ivec2 },
        { SamplerKind::Float3D, ivec3, ivec3 },
        { SamplerKind::Int3D, ivec3, ivec3 },
        { SamplerKind::UInt3D, ivec3, ivec3 },
        { SamplerKind::Float2DArray, ivec3, ivec2 },
        { SamplerKind::Int2DArray, ivec3, ivec2 },
        { SamplerKind::UInt2DArray, ivec3, ivec2 },
    };
    for (Fetch const& fetch : fetches) {
        Base const base = fetch.kind >= SamplerKind::UInt2D ? Base::UInt : fetch.kind >= SamplerKind::Int2D ? Base::Int
                                                                                                           : Base::Float;
        add("texelFetch", BuiltinOp::TexelFetch, vector_type(base, 4), { sampler_type(fetch.kind), fetch.coordinate, int_type }, v300);
        add("texelFetchOffset", BuiltinOp::TexelFetch, vector_type(base, 4), { sampler_type(fetch.kind), fetch.coordinate, int_type, fetch.offset }, v300).flags = TextureOffset;
    }
    for (int kind = 0; kind <= static_cast<int>(SamplerKind::UInt2DArray); ++kind) {
        SamplerKind const sampler = static_cast<SamplerKind>(kind);
        bool const three = sampler == SamplerKind::Float3D || sampler == SamplerKind::Int3D || sampler == SamplerKind::UInt3D
            || sampler == SamplerKind::Float2DArray || sampler == SamplerKind::Int2DArray || sampler == SamplerKind::UInt2DArray
            || sampler == SamplerKind::Shadow2DArray;
        add("textureSize", BuiltinOp::TextureSize, three ? ivec3 : ivec2, { sampler_type(sampler), int_type }, v300);
    }

    std::stable_sort(functions.begin(), functions.end(), [](BuiltinFunction const& a, BuiltinFunction const& b) { return a.name < b.name; });
}

Table const& table()
{
    static Table const instance;
    return instance;
}

// A constant's scalars as numbers.
float f(std::uint32_t bits) { return as_float(bits); }
std::int32_t s(std::uint32_t bits) { return static_cast<std::int32_t>(bits); }

Value make(Words words) { return std::make_shared<Words const>(std::move(words)); }

std::uint32_t at(Words const& words, std::size_t i) { return words.size() == 1 ? words[0] : words[i]; }

float round_even(float x)
{
    float const down = std::floor(x);
    float const part = x - down;
    if (part < 0.5f)
        return down;
    if (part > 0.5f)
        return down + 1.0f;
    return std::fmod(down, 2.0f) == 0.0f ? down : down + 1.0f;
}

std::uint32_t float_to_half(float value)
{
    std::uint32_t const bits = float_bits(value);
    std::uint32_t const sign = (bits >> 16) & 0x8000u;
    std::int32_t const exponent = static_cast<std::int32_t>((bits >> 23) & 0xff) - 127 + 15;
    std::uint32_t mantissa = bits & 0x7fffffu;
    if (((bits >> 23) & 0xff) == 0xff)
        return sign | 0x7c00u | (mantissa ? 0x200u : 0u);
    if (exponent >= 31)
        return sign | 0x7c00u;
    if (exponent <= 0) {
        if (exponent < -10)
            return sign;
        mantissa |= 0x800000u;
        std::uint32_t const shift = static_cast<std::uint32_t>(14 - exponent);
        std::uint32_t half = mantissa >> shift;
        std::uint32_t const rest = mantissa & ((1u << shift) - 1);
        std::uint32_t const middle = 1u << (shift - 1);
        if (rest > middle || (rest == middle && (half & 1)))
            ++half;
        return sign | half;
    }
    std::uint32_t half = (static_cast<std::uint32_t>(exponent) << 10) | (mantissa >> 13);
    std::uint32_t const rest = mantissa & 0x1fffu;
    if (rest > 0x1000u || (rest == 0x1000u && (half & 1)))
        ++half;
    return sign | half;
}

float half_to_float(std::uint32_t half)
{
    std::uint32_t const sign = (half & 0x8000u) << 16;
    std::uint32_t exponent = (half >> 10) & 0x1f;
    std::uint32_t mantissa = half & 0x3ffu;
    if (exponent == 31)
        return as_float(sign | 0x7f800000u | (mantissa << 13));
    if (exponent == 0) {
        if (mantissa == 0)
            return as_float(sign);
        exponent = 1;
        while (!(mantissa & 0x400u)) {
            mantissa <<= 1;
            --exponent;
        }
        mantissa &= 0x3ffu;
        return as_float(sign | ((exponent + 127 - 15) << 23) | (mantissa << 13));
    }
    return as_float(sign | ((exponent + 127 - 15) << 23) | (mantissa << 13));
}

// The determinant of the n by n matrix at `m` (column by column).
float determinant(float const* m, int n)
{
    if (n == 1)
        return m[0];
    if (n == 2)
        return m[0] * m[3] - m[2] * m[1];
    float total = 0;
    for (int column = 0; column < n; ++column) {
        float minor[9];
        int at_minor = 0;
        for (int c = 0; c < n; ++c) {
            if (c == column)
                continue;
            for (int r = 1; r < n; ++r)
                minor[at_minor++] = m[c * n + r];
        }
        float const part = m[column * n] * determinant(minor, n - 1);
        total += (column % 2 == 0) ? part : -part;
    }
    return total;
}

std::int32_t float_to_int(float value)
{
    if (!(value == value))
        return 0;
    if (value >= 2147483648.0f)
        return INT32_MAX;
    if (value <= -2147483648.0f)
        return INT32_MIN;
    return static_cast<std::int32_t>(value);
}

std::uint32_t float_to_uint(float value)
{
    if (!(value == value))
        return 0;
    if (value >= 4294967296.0f)
        return UINT32_MAX;
    if (value < 0.0f)
        return static_cast<std::uint32_t>(float_to_int(value));
    return static_cast<std::uint32_t>(value);
}

std::uint32_t convert(std::uint32_t bits, Base from, Base to)
{
    if (from == to)
        return bits;
    switch (to) {
    case Base::Float:
        if (from == Base::Int)
            return float_bits(static_cast<float>(s(bits)));
        if (from == Base::UInt)
            return float_bits(static_cast<float>(bits));
        return float_bits(bits ? 1.0f : 0.0f);
    case Base::Int:
        if (from == Base::Float)
            return static_cast<std::uint32_t>(float_to_int(f(bits)));
        return bits;
    case Base::UInt:
        if (from == Base::Float)
            return float_to_uint(f(bits));
        return bits;
    case Base::Bool:
        if (from == Base::Float)
            return f(bits) != 0.0f ? 1 : 0;
        return bits != 0 ? 1 : 0;
    default:
        return bits;
    }
}

// Whether two values of the type are equal, each walked from `at`.
bool equal_values(Type const& type, Words const& a, Words const& b, std::size_t& at_word)
{
    bool equal = true;
    int const count = type.array > 0 ? type.array : 1;
    for (int element = 0; element < count; ++element) {
        if (type.base == Base::Struct) {
            for (Field const& field : type.structure->fields)
                equal = equal_values(field.type, a, b, at_word) && equal;
        } else if (type.base == Base::Float) {
            for (int i = 0; i < type.components(); ++i, ++at_word)
                equal = (f(a[at_word]) == f(b[at_word])) && equal;
        } else {
            for (int i = 0; i < type.components(); ++i, ++at_word)
                equal = (a[at_word] == b[at_word]) && equal;
        }
    }
    return equal;
}

}

std::span<BuiltinFunction const> find_builtins(std::string_view name)
{
    std::vector<BuiltinFunction> const& functions = table().functions;
    auto const first = std::lower_bound(functions.begin(), functions.end(), name, [](BuiltinFunction const& function, std::string_view wanted) { return function.name < wanted; });
    auto last = first;
    while (last != functions.end() && last->name == name)
        ++last;
    return { functions.data() + (first - functions.begin()), static_cast<std::size_t>(last - first) };
}

Value fold_unary(Operator op, Type const& type, Words const& operand)
{
    Words out(operand.size());
    for (std::size_t i = 0; i < operand.size(); ++i) {
        switch (op) {
        case Operator::Negate:
            out[i] = type.base == Base::Float ? float_bits(-f(operand[i])) : 0u - operand[i];
            break;
        case Operator::Plus:
            out[i] = operand[i];
            break;
        case Operator::LogicalNot:
            out[i] = operand[i] ? 0 : 1;
            break;
        case Operator::BitNot:
            out[i] = ~operand[i];
            break;
        default:
            return nullptr;
        }
    }
    return make(std::move(out));
}

Value fold_binary(Operator op, Type const& left_type, Words const& left, Type const& right_type, Words const& right, Type const& result)
{
    if (op == Operator::Equal || op == Operator::NotEqual) {
        std::size_t at_word = 0;
        bool const equal = left.size() == right.size() && equal_values(left_type, left, right, at_word);
        return make({ (equal == (op == Operator::Equal)) ? 1u : 0u });
    }
    if (op == Operator::Multiply && (left_type.is_matrix() || right_type.is_matrix()) && !left_type.is_scalar() && !right_type.is_scalar()) {
        // The linear-algebra products.
        int const left_columns = left_type.is_matrix() ? left_type.columns : left_type.rows;
        int const left_rows = left_type.is_matrix() ? left_type.rows : 1;
        int const right_columns = right_type.is_matrix() ? right_type.columns : 1;
        int const right_rows = right_type.is_matrix() ? right_type.rows : right_type.rows;
        if (left_columns != right_rows)
            return nullptr;
        Words out(static_cast<std::size_t>(right_columns * left_rows));
        for (int c = 0; c < right_columns; ++c) {
            for (int r = 0; r < left_rows; ++r) {
                float sum = 0;
                for (int k = 0; k < left_columns; ++k)
                    sum += f(left[static_cast<std::size_t>(k * left_rows + r)]) * f(right[static_cast<std::size_t>(c * right_rows + k)]);
                out[static_cast<std::size_t>(c * left_rows + r)] = float_bits(sum);
            }
        }
        return make(std::move(out));
    }
    std::size_t const count = std::max(left.size(), right.size());
    Words out(result.base == Base::Bool && result.is_scalar() ? 1 : count);
    Base const base = left_type.base;
    for (std::size_t i = 0; i < out.size(); ++i) {
        std::uint32_t const a = at(left, i);
        std::uint32_t const b = at(right, i);
        std::uint32_t value = 0;
        switch (op) {
        case Operator::Add:
            value = base == Base::Float ? float_bits(f(a) + f(b)) : a + b;
            break;
        case Operator::Subtract:
            value = base == Base::Float ? float_bits(f(a) - f(b)) : a - b;
            break;
        case Operator::Multiply:
            value = base == Base::Float ? float_bits(f(a) * f(b)) : a * b;
            break;
        case Operator::Divide:
            if (base == Base::Float)
                value = float_bits(f(a) / f(b));
            else if (base == Base::UInt)
                value = b == 0 ? UINT32_MAX : a / b;
            else if (b == 0)
                value = static_cast<std::uint32_t>(INT32_MAX);
            else if (s(a) == INT32_MIN && s(b) == -1)
                value = a;
            else
                value = static_cast<std::uint32_t>(s(a) / s(b));
            break;
        case Operator::Modulo:
            if (base == Base::UInt)
                value = b == 0 ? 0 : a % b;
            else if (b == 0 || (s(a) == INT32_MIN && s(b) == -1))
                value = 0;
            else
                value = static_cast<std::uint32_t>(s(a) % s(b));
            break;
        case Operator::ShiftLeft:
            value = (b & 31u) == b ? a << b : 0;
            break;
        case Operator::ShiftRight:
            if (base == Base::UInt)
                value = (b & 31u) == b ? a >> b : 0;
            else
                value = static_cast<std::uint32_t>(s(a) >> ((b & 31u) == b ? b : 31u));
            break;
        case Operator::BitAnd:
            value = a & b;
            break;
        case Operator::BitOr:
            value = a | b;
            break;
        case Operator::BitXor:
            value = a ^ b;
            break;
        case Operator::LogicalAnd:
            value = (a && b) ? 1 : 0;
            break;
        case Operator::LogicalOr:
            value = (a || b) ? 1 : 0;
            break;
        case Operator::LogicalXor:
            value = ((a != 0) != (b != 0)) ? 1 : 0;
            break;
        case Operator::Less:
            value = base == Base::Float ? f(a) < f(b) : base == Base::UInt ? a < b
                                                                          : s(a) < s(b);
            break;
        case Operator::Greater:
            value = base == Base::Float ? f(a) > f(b) : base == Base::UInt ? a > b
                                                                          : s(a) > s(b);
            break;
        case Operator::LessEqual:
            value = base == Base::Float ? f(a) <= f(b) : base == Base::UInt ? a <= b
                                                                           : s(a) <= s(b);
            break;
        case Operator::GreaterEqual:
            value = base == Base::Float ? f(a) >= f(b) : base == Base::UInt ? a >= b
                                                                           : s(a) >= s(b);
            break;
        default:
            return nullptr;
        }
        out[i] = value;
    }
    return make(std::move(out));
}

Value fold_construct(Type const& type, std::vector<Expr*> const& args)
{
    // Every scalar given, as the type's own kind of scalar.
    Words given;
    for (Expr const* arg : args) {
        if (!arg->value)
            return nullptr;
        for (std::uint32_t const bits : *arg->value)
            given.push_back(convert(bits, arg->type.base, type.base));
    }
    std::size_t const wanted = static_cast<std::size_t>(type.components());
    Words out(wanted, type.base == Base::Float ? float_bits(0.0f) : 0u);
    if (args.size() == 1 && args[0]->type.is_scalar()) {
        if (type.is_matrix()) {
            for (int i = 0; i < std::min<int>(type.columns, type.rows); ++i)
                out[static_cast<std::size_t>(i * type.rows + i)] = given[0];
        } else {
            std::fill(out.begin(), out.end(), given[0]);
        }
        return make(std::move(out));
    }
    if (args.size() == 1 && args[0]->type.is_matrix() && type.is_matrix()) {
        Type const& from = args[0]->type;
        for (int c = 0; c < type.columns; ++c) {
            for (int r = 0; r < type.rows; ++r) {
                std::uint32_t value = float_bits(c == r ? 1.0f : 0.0f);
                if (c < from.columns && r < from.rows)
                    value = given[static_cast<std::size_t>(c * from.rows + r)];
                out[static_cast<std::size_t>(c * type.rows + r)] = value;
            }
        }
        return make(std::move(out));
    }
    if (given.size() < wanted)
        return nullptr;
    std::copy(given.begin(), given.begin() + static_cast<std::ptrdiff_t>(wanted), out.begin());
    return make(std::move(out));
}

Value fold_builtin(BuiltinFunction const& function, std::vector<Expr*> const& args)
{
    if (function.op == BuiltinOp::Texture || function.op == BuiltinOp::TexelFetch || function.op == BuiltinOp::TextureSize
        || function.op == BuiltinOp::DFdx || function.op == BuiltinOp::DFdy || function.op == BuiltinOp::Fwidth || function.op == BuiltinOp::Modf)
        return nullptr;
    for (Expr const* arg : args) {
        if (!arg->value)
            return nullptr;
    }
    Words const& a = *args[0]->value;
    static Words const none;
    Words const& b = args.size() > 1 ? *args[1]->value : none;
    Words const& c = args.size() > 2 ? *args[2]->value : none;
    Base const base = args[0]->type.base;
    std::size_t const count = static_cast<std::size_t>(function.result.components());
    Words out(count);
    auto const each = [&](auto const& compute) {
        for (std::size_t i = 0; i < count; ++i)
            out[i] = float_bits(compute(f(at(a, i))));
        return make(std::move(out));
    };
    auto const each2 = [&](auto const& compute) {
        for (std::size_t i = 0; i < count; ++i)
            out[i] = float_bits(compute(f(at(a, i)), f(at(b, i))));
        return make(std::move(out));
    };
    auto const dot = [](Words const& x, Words const& y) {
        float sum = 0;
        for (std::size_t i = 0; i < x.size(); ++i)
            sum += f(x[i]) * f(y[i]);
        return sum;
    };
    constexpr float pi = 3.14159265358979323846f;
    switch (function.op) {
    case BuiltinOp::Radians:
        return each([](float x) { return x * (pi / 180.0f); });
    case BuiltinOp::Degrees:
        return each([](float x) { return x * (180.0f / pi); });
    case BuiltinOp::Sin:
        return each([](float x) { return std::sin(x); });
    case BuiltinOp::Cos:
        return each([](float x) { return std::cos(x); });
    case BuiltinOp::Tan:
        return each([](float x) { return std::tan(x); });
    case BuiltinOp::Asin:
        return each([](float x) { return std::asin(x); });
    case BuiltinOp::Acos:
        return each([](float x) { return std::acos(x); });
    case BuiltinOp::Atan:
        return each([](float x) { return std::atan(x); });
    case BuiltinOp::Atan2:
        return each2([](float y, float x) { return std::atan2(y, x); });
    case BuiltinOp::Sinh:
        return each([](float x) { return std::sinh(x); });
    case BuiltinOp::Cosh:
        return each([](float x) { return std::cosh(x); });
    case BuiltinOp::Tanh:
        return each([](float x) { return std::tanh(x); });
    case BuiltinOp::Asinh:
        return each([](float x) { return std::asinh(x); });
    case BuiltinOp::Acosh:
        return each([](float x) { return std::acosh(x); });
    case BuiltinOp::Atanh:
        return each([](float x) { return std::atanh(x); });
    case BuiltinOp::Pow:
        return each2([](float x, float y) { return std::pow(x, y); });
    case BuiltinOp::Exp:
        return each([](float x) { return std::exp(x); });
    case BuiltinOp::Log:
        return each([](float x) { return std::log(x); });
    case BuiltinOp::Exp2:
        return each([](float x) { return std::exp2(x); });
    case BuiltinOp::Log2:
        return each([](float x) { return std::log2(x); });
    case BuiltinOp::Sqrt:
        return each([](float x) { return std::sqrt(x); });
    case BuiltinOp::InverseSqrt:
        return each([](float x) { return 1.0f / std::sqrt(x); });
    case BuiltinOp::Abs:
        if (base == Base::Int) {
            for (std::size_t i = 0; i < count; ++i)
                out[i] = s(a[i]) < 0 ? 0u - a[i] : a[i];
            return make(std::move(out));
        }
        return each([](float x) { return std::fabs(x); });
    case BuiltinOp::Sign:
        if (base == Base::Int) {
            for (std::size_t i = 0; i < count; ++i)
                out[i] = static_cast<std::uint32_t>(s(a[i]) > 0 ? 1 : s(a[i]) < 0 ? -1
                                                                                  : 0);
            return make(std::move(out));
        }
        return each([](float x) { return x > 0.0f ? 1.0f : x < 0.0f ? -1.0f
                                                                    : 0.0f; });
    case BuiltinOp::Floor:
        return each([](float x) { return std::floor(x); });
    case BuiltinOp::Trunc:
        return each([](float x) { return std::trunc(x); });
    case BuiltinOp::Round:
        return each([](float x) { return std::round(x); });
    case BuiltinOp::RoundEven:
        return each([](float x) { return round_even(x); });
    case BuiltinOp::Ceil:
        return each([](float x) { return std::ceil(x); });
    case BuiltinOp::Fract:
        return each([](float x) { return x - std::floor(x); });
    case BuiltinOp::Mod:
        return each2([](float x, float y) { return x - y * std::floor(x / y); });
    case BuiltinOp::Min:
    case BuiltinOp::Max: {
        bool const smaller = function.op == BuiltinOp::Min;
        for (std::size_t i = 0; i < count; ++i) {
            std::uint32_t const x = at(a, i);
            std::uint32_t const y = at(b, i);
            bool const y_less = base == Base::Float ? f(y) < f(x) : base == Base::Int ? s(y) < s(x)
                                                                                      : y < x;
            bool const x_less = base == Base::Float ? f(x) < f(y) : base == Base::Int ? s(x) < s(y)
                                                                                      : x < y;
            out[i] = smaller ? (y_less ? y : x) : (x_less ? y : x);
        }
        return make(std::move(out));
    }
    case BuiltinOp::Clamp:
        for (std::size_t i = 0; i < count; ++i) {
            std::uint32_t const x = at(a, i);
            std::uint32_t const low = at(b, i);
            std::uint32_t const high = at(c, i);
            if (base == Base::Float)
                out[i] = float_bits(std::min(std::max(f(x), f(low)), f(high)));
            else if (base == Base::Int)
                out[i] = static_cast<std::uint32_t>(std::min(std::max(s(x), s(low)), s(high)));
            else
                out[i] = std::min(std::max(x, low), high);
        }
        return make(std::move(out));
    case BuiltinOp::Mix:
        for (std::size_t i = 0; i < count; ++i) {
            if (args[2]->type.base == Base::Bool)
                out[i] = at(c, i) ? at(b, i) : at(a, i);
            else
                out[i] = float_bits(f(at(a, i)) * (1.0f - f(at(c, i))) + f(at(b, i)) * f(at(c, i)));
        }
        return make(std::move(out));
    case BuiltinOp::Step:
        for (std::size_t i = 0; i < count; ++i)
            out[i] = float_bits(f(at(b, i)) < f(at(a, i)) ? 0.0f : 1.0f);
        return make(std::move(out));
    case BuiltinOp::SmoothStep:
        for (std::size_t i = 0; i < count; ++i) {
            float const low = f(at(a, i));
            float const high = f(at(b, i));
            float const t = std::min(std::max((f(at(c, i)) - low) / (high - low), 0.0f), 1.0f);
            out[i] = float_bits(t * t * (3.0f - 2.0f * t));
        }
        return make(std::move(out));
    case BuiltinOp::IsNan:
        for (std::size_t i = 0; i < count; ++i)
            out[i] = std::isnan(f(a[i])) ? 1 : 0;
        return make(std::move(out));
    case BuiltinOp::IsInf:
        for (std::size_t i = 0; i < count; ++i)
            out[i] = std::isinf(f(a[i])) ? 1 : 0;
        return make(std::move(out));
    case BuiltinOp::FloatBitsToInt:
    case BuiltinOp::FloatBitsToUint:
    case BuiltinOp::IntBitsToFloat:
    case BuiltinOp::UintBitsToFloat:
        return make(Words(a));
    case BuiltinOp::PackSnorm2x16: {
        std::uint32_t packed = 0;
        for (std::size_t i = 0; i < 2; ++i) {
            float const clamped = std::min(std::max(f(a[i]), -1.0f), 1.0f);
            std::int32_t const fixed = static_cast<std::int32_t>(std::round(clamped * 32767.0f));
            packed |= (static_cast<std::uint32_t>(fixed) & 0xffffu) << (16 * i);
        }
        return make({ packed });
    }
    case BuiltinOp::UnpackSnorm2x16:
        for (std::size_t i = 0; i < 2; ++i) {
            std::int16_t const fixed = static_cast<std::int16_t>((a[0] >> (16 * i)) & 0xffffu);
            out[i] = float_bits(std::min(std::max(static_cast<float>(fixed) / 32767.0f, -1.0f), 1.0f));
        }
        return make(std::move(out));
    case BuiltinOp::PackUnorm2x16: {
        std::uint32_t packed = 0;
        for (std::size_t i = 0; i < 2; ++i) {
            float const clamped = std::min(std::max(f(a[i]), 0.0f), 1.0f);
            packed |= (static_cast<std::uint32_t>(std::round(clamped * 65535.0f)) & 0xffffu) << (16 * i);
        }
        return make({ packed });
    }
    case BuiltinOp::UnpackUnorm2x16:
        for (std::size_t i = 0; i < 2; ++i)
            out[i] = float_bits(static_cast<float>((a[0] >> (16 * i)) & 0xffffu) / 65535.0f);
        return make(std::move(out));
    case BuiltinOp::PackHalf2x16:
        return make({ float_to_half(f(a[0])) | (float_to_half(f(a[1])) << 16) });
    case BuiltinOp::UnpackHalf2x16:
        out[0] = float_bits(half_to_float(a[0] & 0xffffu));
        out[1] = float_bits(half_to_float(a[0] >> 16));
        return make(std::move(out));
    case BuiltinOp::Length:
        return make({ float_bits(std::sqrt(dot(a, a))) });
    case BuiltinOp::Distance: {
        float sum = 0;
        for (std::size_t i = 0; i < a.size(); ++i)
            sum += (f(a[i]) - f(b[i])) * (f(a[i]) - f(b[i]));
        return make({ float_bits(std::sqrt(sum)) });
    }
    case BuiltinOp::Dot:
        return make({ float_bits(dot(a, b)) });
    case BuiltinOp::Cross:
        out[0] = float_bits(f(a[1]) * f(b[2]) - f(b[1]) * f(a[2]));
        out[1] = float_bits(f(a[2]) * f(b[0]) - f(b[2]) * f(a[0]));
        out[2] = float_bits(f(a[0]) * f(b[1]) - f(b[0]) * f(a[1]));
        return make(std::move(out));
    case BuiltinOp::Normalize: {
        float const length = std::sqrt(dot(a, a));
        for (std::size_t i = 0; i < count; ++i)
            out[i] = float_bits(f(a[i]) / length);
        return make(std::move(out));
    }
    case BuiltinOp::FaceForward: {
        bool const keep = dot(c, b) < 0.0f;
        for (std::size_t i = 0; i < count; ++i)
            out[i] = keep ? a[i] : float_bits(-f(a[i]));
        return make(std::move(out));
    }
    case BuiltinOp::Reflect: {
        float const d = dot(b, a);
        for (std::size_t i = 0; i < count; ++i)
            out[i] = float_bits(f(a[i]) - 2.0f * d * f(b[i]));
        return make(std::move(out));
    }
    case BuiltinOp::Refract: {
        float const eta = f(c[0]);
        float const d = dot(b, a);
        float const k = 1.0f - eta * eta * (1.0f - d * d);
        for (std::size_t i = 0; i < count; ++i)
            out[i] = float_bits(k < 0.0f ? 0.0f : eta * f(a[i]) - (eta * d + std::sqrt(k)) * f(b[i]));
        return make(std::move(out));
    }
    case BuiltinOp::MatrixCompMult:
        return each2([](float x, float y) { return x * y; });
    case BuiltinOp::OuterProduct: {
        // The first vector is a column, the second a row.
        std::size_t const rows = a.size();
        for (std::size_t column = 0; column < b.size(); ++column) {
            for (std::size_t row = 0; row < rows; ++row)
                out[column * rows + row] = float_bits(f(a[row]) * f(b[column]));
        }
        return make(std::move(out));
    }
    case BuiltinOp::Transpose: {
        std::size_t const columns = args[0]->type.columns;
        std::size_t const rows = args[0]->type.rows;
        for (std::size_t column = 0; column < columns; ++column) {
            for (std::size_t row = 0; row < rows; ++row)
                out[row * columns + column] = a[column * rows + row];
        }
        return make(std::move(out));
    }
    case BuiltinOp::Determinant:
    case BuiltinOp::Inverse: {
        int const n = args[0]->type.columns;
        float m[16];
        for (std::size_t i = 0; i < a.size(); ++i)
            m[i] = f(a[i]);
        float const whole = determinant(m, n);
        if (function.op == BuiltinOp::Determinant)
            return make({ float_bits(whole) });
        for (int column = 0; column < n; ++column) {
            for (int row = 0; row < n; ++row) {
                // The cofactor of (column, row) goes to (row, column).
                float minor[9];
                int at_minor = 0;
                for (int cc = 0; cc < n; ++cc) {
                    if (cc == column)
                        continue;
                    for (int rr = 0; rr < n; ++rr) {
                        if (rr != row)
                            minor[at_minor++] = m[cc * n + rr];
                    }
                }
                float cofactor = n == 2 ? minor[0] : determinant(minor, n - 1);
                if ((column + row) % 2 != 0)
                    cofactor = -cofactor;
                out[static_cast<std::size_t>(row * n + column)] = float_bits(cofactor / whole);
            }
        }
        return make(std::move(out));
    }
    case BuiltinOp::LessThan:
    case BuiltinOp::LessThanEqual:
    case BuiltinOp::GreaterThan:
    case BuiltinOp::GreaterThanEqual:
    case BuiltinOp::Equal:
    case BuiltinOp::NotEqual:
        for (std::size_t i = 0; i < count; ++i) {
            int order = 0;
            bool unordered = false;
            if (base == Base::Float) {
                float const x = f(a[i]);
                float const y = f(b[i]);
                unordered = std::isnan(x) || std::isnan(y);
                order = x < y ? -1 : x > y ? 1
                                           : 0;
            } else if (base == Base::Int) {
                order = s(a[i]) < s(b[i]) ? -1 : s(a[i]) > s(b[i]) ? 1
                                                                   : 0;
            } else {
                order = a[i] < b[i] ? -1 : a[i] > b[i] ? 1
                                                       : 0;
            }
            bool truth = false;
            switch (function.op) {
            case BuiltinOp::LessThan:
                truth = !unordered && order < 0;
                break;
            case BuiltinOp::LessThanEqual:
                truth = !unordered && order <= 0;
                break;
            case BuiltinOp::GreaterThan:
                truth = !unordered && order > 0;
                break;
            case BuiltinOp::GreaterThanEqual:
                truth = !unordered && order >= 0;
                break;
            case BuiltinOp::Equal:
                truth = !unordered && order == 0;
                break;
            default:
                truth = unordered || order != 0;
                break;
            }
            out[i] = truth ? 1 : 0;
        }
        return make(std::move(out));
    case BuiltinOp::Any:
        return make({ std::any_of(a.begin(), a.end(), [](std::uint32_t x) { return x != 0; }) ? 1u : 0u });
    case BuiltinOp::All:
        return make({ std::all_of(a.begin(), a.end(), [](std::uint32_t x) { return x != 0; }) ? 1u : 0u });
    case BuiltinOp::Not:
        for (std::size_t i = 0; i < count; ++i)
            out[i] = a[i] ? 0 : 1;
        return make(std::move(out));
    default:
        return nullptr;
    }
}

}
