#include "gpu/Spirv.h"

#include <cstring>

namespace sashfold::gpu::spirv {

namespace {

constexpr std::uint32_t magic = 0x07230203;
constexpr std::uint32_t version_1_0 = 0x00010000;
constexpr std::uint32_t capability_shader = 1;
constexpr std::uint32_t addressing_logical = 0;
constexpr std::uint32_t memory_glsl450 = 1;
constexpr std::uint32_t execution_mode_origin_upper_left = 7;
constexpr std::uint32_t dimension_2d = 1;
constexpr std::uint32_t image_format_unknown = 0;

}

Module::Module() = default;

void Module::put(Words& section, Op op, std::span<std::uint32_t const> operands)
{
    section.push_back((static_cast<std::uint32_t>(operands.size() + 1) << 16) | static_cast<std::uint32_t>(op));
    section.insert(section.end(), operands.begin(), operands.end());
}

// A string's bytes in words, low byte first, ended by a zero byte.
void Module::put_string(Words& operands, std::string_view text)
{
    std::uint32_t word = 0;
    std::size_t in_word = 0;
    for (char const c : text) {
        word |= static_cast<std::uint32_t>(static_cast<unsigned char>(c)) << (8 * in_word);
        if (++in_word == 4) {
            operands.push_back(word);
            word = 0;
            in_word = 0;
        }
    }
    operands.push_back(word);
}

Id Module::declared(Op op, Words operands, std::size_t result_at)
{
    auto const key = std::make_pair(op, operands);
    if (auto const found = m_known.find(key); found != m_known.end())
        return found->second;
    Id const id = fresh();
    operands.insert(operands.begin() + static_cast<std::ptrdiff_t>(result_at), id);
    put(m_declarations, op, operands);
    m_known.emplace(key, id);
    return id;
}

Id Module::type_void() { return declared(Op::TypeVoid, {}); }
Id Module::type_bool() { return declared(Op::TypeBool, {}); }
Id Module::type_int(bool is_signed) { return declared(Op::TypeInt, { 32, is_signed ? 1u : 0u }); }
Id Module::type_float() { return declared(Op::TypeFloat, { 32 }); }
Id Module::type_vector(Id component, std::uint32_t count) { return declared(Op::TypeVector, { component, count }); }

Id Module::type_image_2d()
{
    // Sampled type, dimension, not a depth picture, not an array, one
    // sample, read with a sampler, no format said.
    return declared(Op::TypeImage, { type_float(), dimension_2d, 0, 0, 0, 1, image_format_unknown });
}

Id Module::type_sampled_image(Id image) { return declared(Op::TypeSampledImage, { image }); }

Id Module::type_pointer(StorageClass storage, Id pointee)
{
    return declared(Op::TypePointer, { static_cast<std::uint32_t>(storage), pointee });
}

Id Module::type_function(Id result, std::initializer_list<Id> parameters)
{
    Words operands { result };
    operands.insert(operands.end(), parameters.begin(), parameters.end());
    return declared(Op::TypeFunction, std::move(operands));
}

Id Module::type_struct(std::initializer_list<Id> members)
{
    Id const id = fresh();
    Words operands { id };
    operands.insert(operands.end(), members.begin(), members.end());
    put(m_declarations, Op::TypeStruct, operands);
    return id;
}

Id Module::constant_float(float value)
{
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof bits);
    return declared(Op::Constant, { type_float(), bits }, 1);
}

Id Module::constant_int(std::int32_t value)
{
    return declared(Op::Constant, { type_int(true), static_cast<std::uint32_t>(value) }, 1);
}

Id Module::constant_composite(Id type, std::initializer_list<Id> parts)
{
    Words operands { type };
    operands.insert(operands.end(), parts.begin(), parts.end());
    return declared(Op::ConstantComposite, std::move(operands), 1);
}

Id Module::variable(StorageClass storage, Id pointee_type)
{
    Id const id = fresh();
    Words const operands { type_pointer(storage, pointee_type), id, static_cast<std::uint32_t>(storage) };
    put(m_declarations, Op::Variable, operands);
    return id;
}

void Module::decorate(Id target, Decoration decoration, std::initializer_list<std::uint32_t> operands)
{
    Words words { target, static_cast<std::uint32_t>(decoration) };
    words.insert(words.end(), operands.begin(), operands.end());
    put(m_decorations, Op::Decorate, words);
}

void Module::decorate_member(Id structure, std::uint32_t member, Decoration decoration, std::initializer_list<std::uint32_t> operands)
{
    Words words { structure, member, static_cast<std::uint32_t>(decoration) };
    words.insert(words.end(), operands.begin(), operands.end());
    put(m_decorations, Op::MemberDecorate, words);
}

Id Module::begin_function(Id result_type)
{
    Id const type = type_function(result_type);
    Id const id = fresh();
    Words const function { result_type, id, 0, type }; // no function control
    put(m_functions, Op::Function, function);
    Words const label { fresh() };
    put(m_functions, Op::Label, label);
    return id;
}

void Module::end_function()
{
    put(m_functions, Op::Return, {});
    put(m_functions, Op::FunctionEnd, {});
}

Id Module::emit(Op op, Id result_type, std::initializer_list<std::uint32_t> operands)
{
    Id const id = fresh();
    Words words { result_type, id };
    words.insert(words.end(), operands.begin(), operands.end());
    put(m_functions, op, words);
    return id;
}

void Module::emit(Op op, std::initializer_list<std::uint32_t> operands)
{
    put(m_functions, op, std::span<std::uint32_t const>(operands.begin(), operands.size()));
}

Id Module::glsl(Glsl instruction, Id result_type, std::initializer_list<Id> operands)
{
    if (!m_glsl)
        m_glsl = fresh();
    Id const id = fresh();
    Words words { result_type, id, m_glsl, static_cast<std::uint32_t>(instruction) };
    words.insert(words.end(), operands.begin(), operands.end());
    put(m_functions, Op::ExtInst, words);
    return id;
}

void Module::entry_point(ExecutionModel model, Id function, std::string_view name, std::initializer_list<Id> interface)
{
    Words words { static_cast<std::uint32_t>(model), function };
    put_string(words, name);
    words.insert(words.end(), interface.begin(), interface.end());
    put(m_entry_points, Op::EntryPoint, words);
}

void Module::origin_upper_left(Id function)
{
    Words const words { function, execution_mode_origin_upper_left };
    put(m_execution_modes, Op::ExecutionMode, words);
}

std::vector<std::uint32_t> Module::words() const
{
    // The header, then the sections in the order the specification gives.
    Words out { magic, version_1_0, 0, m_next, 0 };
    Words const capability { capability_shader };
    put(out, Op::Capability, capability);
    if (m_glsl) {
        Words import { m_glsl };
        put_string(import, "GLSL.std.450");
        put(out, Op::ExtInstImport, import);
    }
    Words const model { addressing_logical, memory_glsl450 };
    put(out, Op::MemoryModel, model);
    for (Words const* section : { &m_entry_points, &m_execution_modes, &m_decorations, &m_declarations, &m_functions })
        out.insert(out.end(), section->begin(), section->end());
    return out;
}

}
