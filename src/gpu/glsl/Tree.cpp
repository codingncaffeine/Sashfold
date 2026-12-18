#include "gpu/glsl/Tree.h"

#include <algorithm>

namespace sashfold::gpu::glsl {

void Log::error(int line, std::string_view what)
{
    ++m_errors;
    if (m_errors > 64)
        return;
    m_text += "ERROR: 0:";
    m_text += std::to_string(line);
    m_text += ": ";
    m_text += what;
    m_text += '\n';
}

void Log::warning(int line, std::string_view what)
{
    ++m_warnings;
    if (m_warnings > 64)
        return;
    m_text += "WARNING: 0:";
    m_text += std::to_string(line);
    m_text += ": ";
    m_text += what;
    m_text += '\n';
}

std::uint64_t scalar_count(Type const& type, std::uint64_t limit)
{
    std::uint64_t one = 0;
    if (type.base == Base::Struct) {
        if (type.structure) {
            for (Field const& field : type.structure->fields) {
                one += scalar_count(field.type, limit);
                if (one > limit)
                    return limit + 1;
            }
        }
    } else if (type.base == Base::Sampler || type.base == Base::Void) {
        one = 0;
    } else {
        one = static_cast<std::uint64_t>(type.components());
    }
    std::uint64_t const count = type.array > 0 ? static_cast<std::uint64_t>(type.array) : 1;
    if (one != 0 && count > limit / one)
        return limit + 1;
    return std::min(one * count, limit + 1);
}

std::uint64_t sampler_count(Type const& type, std::uint64_t limit)
{
    std::uint64_t one = 0;
    if (type.base == Base::Struct) {
        if (type.structure && type.structure->has_sampler) {
            for (Field const& field : type.structure->fields) {
                one += sampler_count(field.type, limit);
                if (one > limit)
                    return limit + 1;
            }
        }
    } else if (type.base == Base::Sampler) {
        one = 1;
    }
    std::uint64_t const count = type.array > 0 ? static_cast<std::uint64_t>(type.array) : 1;
    if (one != 0 && count > limit / one)
        return limit + 1;
    return std::min(one * count, limit + 1);
}

bool contains_sampler(Type const& type)
{
    return type.base == Base::Sampler || (type.base == Base::Struct && type.structure && type.structure->has_sampler);
}

bool contains_base(Type const& type, Base base)
{
    if (type.base == base)
        return true;
    if (type.base != Base::Struct || !type.structure)
        return false;
    if (base == Base::Bool)
        return type.structure->has_bool;
    if (base == Base::Sampler)
        return type.structure->has_sampler;
    return std::any_of(type.structure->fields.begin(), type.structure->fields.end(), [&](Field const& field) { return contains_base(field.type, base); });
}

namespace {

constexpr char const* sampler_names[] = {
    "sampler2D", "sampler3D", "samplerCube", "sampler2DArray", "sampler2DShadow", "samplerCubeShadow", "sampler2DArrayShadow",
    "isampler2D", "isampler3D", "isamplerCube", "isampler2DArray", "usampler2D", "usampler3D", "usamplerCube", "usampler2DArray"
};

constexpr GlType sampler_types[] = {
    0x8B5E, 0x8B5F, 0x8B60, 0x8DC1, 0x8B62, 0x8DC5, 0x8DC4,
    0x8DCA, 0x8DCB, 0x8DCC, 0x8DCF, 0x8DD2, 0x8DD3, 0x8DD4, 0x8DD7
};

}

std::string type_name(Type const& type)
{
    std::string name;
    switch (type.base) {
    case Base::Void:
        name = "void";
        break;
    case Base::Sampler:
        name = sampler_names[static_cast<std::size_t>(type.sampler)];
        break;
    case Base::Struct:
        name = type.structure && !type.structure->name.empty() ? type.structure->name : "struct";
        break;
    default:
        if (type.columns > 1) {
            name = "mat" + std::to_string(type.columns);
            if (type.rows != type.columns)
                name += "x" + std::to_string(type.rows);
        } else if (type.rows > 1) {
            name = type.base == Base::Float ? "vec" : type.base == Base::Int ? "ivec"
                : type.base == Base::UInt ? "uvec"
                                          : "bvec";
            name += std::to_string(type.rows);
        } else {
            name = type.base == Base::Float ? "float" : type.base == Base::Int ? "int"
                : type.base == Base::UInt ? "uint"
                                          : "bool";
        }
        break;
    }
    if (type.array != 0)
        name += "[" + std::to_string(type.array) + "]";
    return name;
}

GlType gl_type(Type const& type)
{
    switch (type.base) {
    case Base::Sampler:
        return sampler_types[static_cast<std::size_t>(type.sampler)];
    case Base::Float:
        if (type.columns > 1) {
            constexpr GlType matrices[3][3] = {
                { 0x8B5A, 0x8B65, 0x8B66 },
                { 0x8B67, 0x8B5B, 0x8B68 },
                { 0x8B69, 0x8B6A, 0x8B5C },
            };
            return matrices[type.columns - 2][type.rows - 2];
        }
        return type.rows == 1 ? 0x1406u : 0x8B50u + static_cast<GlType>(type.rows - 2);
    case Base::Int:
        return type.rows == 1 ? 0x1404u : 0x8B53u + static_cast<GlType>(type.rows - 2);
    case Base::UInt:
        return type.rows == 1 ? 0x1405u : 0x8DC6u + static_cast<GlType>(type.rows - 2);
    case Base::Bool:
        return type.rows == 1 ? 0x8B56u : 0x8B57u + static_cast<GlType>(type.rows - 2);
    default:
        return 0;
    }
}

}
