#include "gpu/glsl/GeneratorParts.h"

#include <algorithm>

namespace sashfold::gpu::glsl {

using spirv::BuiltIn;
using spirv::Decoration;
using spirv::StorageClass;

namespace {

// The kinds of a type's samplers, element by element.
void sampler_kinds(Type const& type, std::vector<SamplerKind>& out)
{
    int const count = type.is_array() ? type.array : 1;
    for (int element = 0; element < count; ++element) {
        if (type.base == Base::Sampler) {
            out.push_back(type.sampler);
        } else if (type.base == Base::Struct && type.structure->has_sampler) {
            for (Field const& field : type.structure->fields)
                sampler_kinds(field.type, out);
        }
    }
}

std::uint32_t builtin_number(BuiltIn builtin) { return static_cast<std::uint32_t>(builtin); }

}

bool Generator::failed()
{
    if (!m_failed && m.size() > largest_module)
        fail("the program is too large");
    return m_failed;
}

void Generator::fail(std::string const& what)
{
    if (!m_failed)
        m_error = what;
    m_failed = true;
}

Id Generator::scalar_id(Base base)
{
    switch (base) {
    case Base::Float:
        return m.type_float();
    case Base::Int:
        return m.type_int(true);
    case Base::UInt:
        return m.type_int(false);
    case Base::Bool:
        return m.type_bool();
    default:
        return m.type_void();
    }
}

Id Generator::numeric_id(Base base, int rows, int columns)
{
    Id const scalar = scalar_id(base);
    if (rows == 1)
        return scalar;
    Id const vector = m.type_vector(scalar, static_cast<std::uint32_t>(rows));
    if (columns == 1)
        return vector;
    return m.type_matrix(vector, static_cast<std::uint32_t>(columns));
}

Id Generator::type_id(Type const& type)
{
    if (type.is_array())
        return m.type_array(type_id(type.element()), static_cast<std::uint32_t>(type.array));
    switch (type.base) {
    case Base::Struct:
        return struct_id(type.structure);
    case Base::Sampler:
        return sampled_id(type.sampler);
    case Base::Void:
        return m.type_void();
    default:
        return numeric_id(type.base, type.rows, type.columns);
    }
}

// A structure as a value: its samplers are not in it.
Id Generator::struct_id(Structure const* structure)
{
    if (auto const found = m_structs.find(structure); found != m_structs.end())
        return found->second;
    std::vector<Id> members;
    for (Field const& field : structure->fields) {
        if (scalar_count(field.type, 1) > 0)
            members.push_back(type_id(field.type));
    }
    Id const id = m.type_struct(members);
    if (!structure->name.empty())
        m.name(id, structure->name);
    m_structs.emplace(structure, id);
    return id;
}

int Generator::field_slot(Structure const& structure, int member) const
{
    int slot = 0;
    for (int i = 0; i < member; ++i) {
        if (scalar_count(structure.fields[static_cast<std::size_t>(i)].type, 1) > 0)
            ++slot;
    }
    return slot;
}

Id Generator::image_id(SamplerKind kind)
{
    Base sampled = Base::Float;
    if (kind >= SamplerKind::Int2D && kind <= SamplerKind::Int2DArray)
        sampled = Base::Int;
    else if (kind >= SamplerKind::UInt2D)
        sampled = Base::UInt;
    spirv::Dimension dimension = spirv::Dimension::Two;
    bool layered = false;
    bool depth = false;
    switch (kind) {
    case SamplerKind::Float3D:
    case SamplerKind::Int3D:
    case SamplerKind::UInt3D:
        dimension = spirv::Dimension::Three;
        break;
    case SamplerKind::FloatCube:
    case SamplerKind::IntCube:
    case SamplerKind::UIntCube:
        dimension = spirv::Dimension::Cube;
        break;
    case SamplerKind::ShadowCube:
        dimension = spirv::Dimension::Cube;
        depth = true;
        break;
    case SamplerKind::Float2DArray:
    case SamplerKind::Int2DArray:
    case SamplerKind::UInt2DArray:
        layered = true;
        break;
    case SamplerKind::Shadow2DArray:
        layered = true;
        depth = true;
        break;
    case SamplerKind::Shadow2D:
        depth = true;
        break;
    default:
        break;
    }
    return m.type_image(scalar_id(sampled), dimension, depth, layered);
}

Id Generator::sampled_id(SamplerKind kind)
{
    return m.type_sampled_image(image_id(kind));
}

// A type as a uniform block holds it: a bool as an unsigned integer, an
// array with its stride, a structure with each member's offset.
Id Generator::block_type_id(Type const& type, bool row_major)
{
    if (type.is_array()) {
        Id const element = block_type_id(type.element(), row_major);
        int const stride = std140(type, row_major).stride;
        auto const key = std::make_tuple(element, type.array, stride);
        if (auto const found = m_block_arrays.find(key); found != m_block_arrays.end())
            return found->second;
        Id const id = m.type_array_laid_out(element, static_cast<std::uint32_t>(type.array), static_cast<std::uint32_t>(stride));
        m_block_arrays.emplace(key, id);
        return id;
    }
    if (type.base == Base::Struct)
        return block_struct_id(type.structure, row_major, false);
    if (type.base == Base::Bool)
        return numeric_id(Base::UInt, type.rows, 1);
    return numeric_id(type.base, type.rows, type.columns);
}

Id Generator::block_struct_id(Structure const* structure, bool row_major, bool is_block)
{
    auto const key = std::make_tuple(structure, row_major, is_block);
    if (auto const found = m_block_structs.find(key); found != m_block_structs.end())
        return found->second;
    std::vector<int> const offsets = std140_offsets(*structure, row_major, is_block);
    std::vector<Id> members;
    for (std::size_t i = 0; i < structure->fields.size(); ++i) {
        if (offsets[i] >= 0)
            members.push_back(block_type_id(structure->fields[i].type, is_block ? structure->fields[i].row_major : row_major));
    }
    Id const id = m.type_struct(members);
    std::uint32_t slot = 0;
    for (std::size_t i = 0; i < structure->fields.size(); ++i) {
        if (offsets[i] < 0)
            continue;
        Field const& field = structure->fields[i];
        m.decorate_member(id, slot, Decoration::Offset, { static_cast<std::uint32_t>(offsets[i]) });
        if (field.type.columns > 1) {
            m.decorate_member(id, slot, Decoration::MatrixStride, { 16 });
            m.decorate_member(id, slot, (is_block ? field.row_major : row_major) ? Decoration::RowMajor : Decoration::ColMajor);
        }
        ++slot;
    }
    if (is_block)
        m.decorate(id, Decoration::Block);
    m_block_structs.emplace(key, id);
    return id;
}

Id Generator::null_of(Type const& type)
{
    return m.constant_null(type_id(type));
}

Id Generator::constant_of(Type const& type, Words const& words, std::size_t& at)
{
    if (type.is_array()) {
        std::vector<Id> parts;
        for (int i = 0; i < type.array; ++i)
            parts.push_back(constant_of(type.element(), words, at));
        return m.constant_composite(type_id(type), parts);
    }
    if (type.base == Base::Struct) {
        std::vector<Id> parts;
        for (Field const& field : type.structure->fields) {
            if (scalar_count(field.type, 1) > 0)
                parts.push_back(constant_of(field.type, words, at));
        }
        return m.constant_composite(type_id(type), parts);
    }
    auto const scalar = [&]() -> Id {
        std::uint32_t const bits = at < words.size() ? words[at] : 0;
        ++at;
        switch (type.base) {
        case Base::Float:
            return m.constant_float(as_float(bits));
        case Base::Int:
            return m.constant_int(static_cast<std::int32_t>(bits));
        case Base::UInt:
            return m.constant_uint(bits);
        default:
            return m.constant_bool(bits != 0);
        }
    };
    if (type.rows == 1)
        return scalar();
    Id const vector = numeric_id(type.base, type.rows, 1);
    std::vector<Id> columns;
    for (int c = 0; c < type.columns; ++c) {
        std::vector<Id> parts;
        for (int r = 0; r < type.rows; ++r)
            parts.push_back(scalar());
        columns.push_back(m.constant_composite(vector, parts));
    }
    if (type.columns == 1)
        return columns[0];
    return m.constant_composite(type_id(type), columns);
}

Id Generator::splat(Type const& vector, Id scalar)
{
    std::vector<std::uint32_t> parts(vector.rows, scalar);
    return m.emit(Op::CompositeConstruct, numeric_id(vector.base, vector.rows, 1), parts);
}

Id Generator::ext(std::uint32_t instruction, Id type, std::initializer_list<Id> operands)
{
    std::vector<Id> const list(operands);
    return m.glsl(instruction, type, list);
}

void Generator::begin_block(Id label)
{
    if (!m_terminated)
        m.emit(Op::Branch, { label });
    m.emit(Op::Label, { label });
    m_terminated = false;
}

void Generator::branch(Id target)
{
    if (!m_terminated)
        m.emit(Op::Branch, { target });
    m_terminated = true;
}

// Code after a return, a break or a discard still has to be in a block.
void Generator::ensure_open()
{
    if (m_terminated)
        begin_block(m.fresh_id());
}

Generated Generator::run()
{
    m_variables.resize(m_shader.variables.size());
    m_function_ids.assign(m_shader.function_store.size(), 0);
    make_default_block();
    make_blocks();
    make_globals();
    make_functions();
    make_entry();
    Generated out;
    if (failed()) {
        out.error = m_error;
        return out;
    }
    out.ok = true;
    out.words = m.words();
    return out;
}

void Generator::make_default_block()
{
    std::vector<std::pair<int, Variable const*>> members;
    for (Variable const* variable : m_shader.globals) {
        if (variable->storage != Storage::Uniform || variable->block || !variable->used)
            continue;
        int const offset = m_plan.slots[static_cast<std::size_t>(variable->index)].offset;
        if (offset >= 0)
            members.emplace_back(offset, variable);
    }
    if (members.empty())
        return;
    std::sort(members.begin(), members.end(), [](auto const& a, auto const& b) { return a.first < b.first; });
    std::vector<Id> types;
    for (auto const& member : members)
        types.push_back(block_type_id(member.second->type, false));
    Id const block = m.type_struct(types);
    m.decorate(block, Decoration::Block);
    for (std::size_t i = 0; i < members.size(); ++i) {
        std::uint32_t const slot = static_cast<std::uint32_t>(i);
        m.decorate_member(block, slot, Decoration::Offset, { static_cast<std::uint32_t>(members[i].first) });
        if (members[i].second->type.columns > 1) {
            m.decorate_member(block, slot, Decoration::MatrixStride, { 16 });
            m.decorate_member(block, slot, Decoration::ColMajor);
        }
        m_default_members.emplace(members[i].second, static_cast<int>(i));
    }
    m_default_block = m.variable(StorageClass::Uniform, block);
    m.decorate(m_default_block, Decoration::DescriptorSet, 0);
    m.decorate(m_default_block, Decoration::Binding, 0);
}

void Generator::make_blocks()
{
    m_block_variables.resize(m_shader.blocks.size());
    for (std::size_t i = 0; i < m_shader.blocks.size(); ++i) {
        Block const* block = m_shader.blocks[i];
        int const binding = m_plan.block_bindings[i];
        if (binding < 0 || !block->used)
            continue;
        Id const type = block_struct_id(block->structure, false, true);
        int const count = block->array > 0 ? block->array : 1;
        for (int element = 0; element < count; ++element) {
            Id const variable = m.variable(StorageClass::Uniform, type);
            m.decorate(variable, Decoration::DescriptorSet, 2);
            m.decorate(variable, Decoration::Binding, static_cast<std::uint32_t>(binding + element));
            m_block_variables[i].push_back(variable);
        }
    }
}

Id Generator::interface_variable(StorageClass storage, Type const& type, Variable const* variable, int location)
{
    Id const id = m.variable(storage, type_id(type));
    m.decorate(id, Decoration::Location, static_cast<std::uint32_t>(location));
    bool const varying = variable->storage == Storage::VaryingIn || variable->storage == Storage::VaryingOut;
    bool const integers = type.is_integer() || (type.is_struct() && type.structure->has_integer);
    if (varying && (variable->flat || integers))
        m.decorate(id, Decoration::Flat);
    if (varying && variable->centroid)
        m.decorate(id, Decoration::Centroid);
    if (variable->invariant && storage == StorageClass::Output)
        m.decorate(id, Decoration::Invariant);
    if (!variable->name.empty())
        m.name(id, variable->name);
    m_interface.push_back(id);
    return id;
}

void Generator::make_global(Variable const* variable)
{
    VariableInfo& made = m_variables[static_cast<std::size_t>(variable->index)];
    made.made = true;
    Place& place = made.place;
    place.type = variable->type;
    StagePlan::Slot const& slot = m_plan.slots[static_cast<std::size_t>(variable->index)];
    auto const make_private = [&]() {
        std::size_t at = 0;
        Id const start = variable->initializer && variable->initializer->value ? constant_of(variable->type, *variable->initializer->value, at) : null_of(variable->type);
        place.base = m.variable(StorageClass::Private, type_id(variable->type), start);
        place.storage = StorageClass::Private;
    };
    switch (variable->storage) {
    case Storage::Uniform: {
        place.storage = StorageClass::Uniform;
        place.laid_out = true;
        if (variable->block) {
            std::size_t at_block = 0;
            while (at_block < m_shader.blocks.size() && m_shader.blocks[at_block] != variable->block)
                ++at_block;
            std::vector<Id> const* instances = at_block < m_block_variables.size() ? &m_block_variables[at_block] : nullptr;
            if (!instances || instances->empty()) {
                place.laid_out = false;
                make_private();
                break;
            }
            place.base = (*instances)[0];
            if (variable->block->variable == variable) {
                place.block = variable->block;
                place.element = variable->block->array > 0 ? -1 : 0;
            } else {
                place.chain.push_back(int_constant(variable->member));
                place.row_major = variable->block->structure->fields[static_cast<std::size_t>(variable->member)].row_major;
            }
            break;
        }
        if (auto const found = m_default_members.find(variable); found != m_default_members.end()) {
            place.base = m_default_block;
            place.chain.push_back(int_constant(found->second));
        }
        if (slot.binding >= 0) {
            std::vector<SamplerKind> kinds;
            sampler_kinds(variable->type, kinds);
            for (std::size_t i = 0; i < kinds.size(); ++i) {
                Id const sampler = m.variable(StorageClass::UniformConstant, sampled_id(kinds[i]));
                m.decorate(sampler, Decoration::DescriptorSet, 1);
                m.decorate(sampler, Decoration::Binding, static_cast<std::uint32_t>(slot.binding) + static_cast<std::uint32_t>(i));
                made.samplers.push_back(sampler);
            }
        }
        break;
    }
    case Storage::Attribute:
        if (slot.location < 0) {
            make_private();
            break;
        }
        place.base = interface_variable(StorageClass::Input, variable->type, variable, slot.location);
        place.storage = StorageClass::Input;
        break;
    case Storage::VaryingIn:
        if (slot.location < 0) {
            make_private();
            break;
        }
        place.base = interface_variable(StorageClass::Input, variable->type, variable, slot.location);
        place.storage = StorageClass::Input;
        break;
    case Storage::VaryingOut:
    case Storage::FragmentOut:
        if (slot.location < 0) {
            make_private();
            break;
        }
        place.base = interface_variable(StorageClass::Output, variable->type, variable, slot.location);
        place.storage = StorageClass::Output;
        m_zeroed.emplace_back(place.base, variable->type);
        break;
    default:
        make_private();
        break;
    }
}

void Generator::make_builtin(Variable const* variable)
{
    VariableInfo& made = m_variables[static_cast<std::size_t>(variable->index)];
    made.made = true;
    Place& place = made.place;
    place.type = variable->type;
    Id const type = type_id(variable->type);
    auto const input = [&](BuiltIn which) {
        Id const id = m.variable(StorageClass::Input, type);
        m.decorate(id, Decoration::BuiltIn, builtin_number(which));
        if (variable->type.is_integer())
            m.decorate(id, Decoration::Flat);
        m_interface.push_back(id);
        return id;
    };
    auto const make_private = [&]() {
        place.base = m.variable(StorageClass::Private, type, m.constant_null(type));
        place.storage = StorageClass::Private;
    };
    switch (variable->builtin) {
    case BuiltinVariable::FragCoord:
        if (!m_frag_coord_input)
            m_frag_coord_input = input(BuiltIn::FragCoord);
        place.base = m_frag_coord_input;
        place.storage = StorageClass::Input;
        break;
    case BuiltinVariable::FrontFacing:
        place.base = input(BuiltIn::FrontFacing);
        place.storage = StorageClass::Input;
        break;
    case BuiltinVariable::PointCoord:
        m_point_coord_input = input(BuiltIn::PointCoord);
        make_private();
        break;
    case BuiltinVariable::VertexId:
        place.base = m.variable(StorageClass::Input, type);
        m.decorate(place.base, Decoration::BuiltIn, builtin_number(BuiltIn::VertexIndex));
        m_interface.push_back(place.base);
        place.storage = StorageClass::Input;
        break;
    case BuiltinVariable::InstanceId:
        place.base = m.variable(StorageClass::Input, type);
        m.decorate(place.base, Decoration::BuiltIn, builtin_number(BuiltIn::InstanceIndex));
        m_interface.push_back(place.base);
        place.storage = StorageClass::Input;
        break;
    case BuiltinVariable::FragDepth:
        place.base = m.variable(StorageClass::Output, type);
        m.decorate(place.base, Decoration::BuiltIn, builtin_number(BuiltIn::FragDepth));
        m_interface.push_back(place.base);
        place.storage = StorageClass::Output;
        if (!m_frag_coord_input) {
            Id const vec4 = numeric_id(Base::Float, 4, 1);
            m_frag_coord_input = m.variable(StorageClass::Input, vec4);
            m.decorate(m_frag_coord_input, Decoration::BuiltIn, builtin_number(BuiltIn::FragCoord));
            m_interface.push_back(m_frag_coord_input);
        }
        break;
    case BuiltinVariable::DepthRange: {
        // What GL keeps for a shader: near, far and their difference in
        // one vector at set 0, binding 1.
        Id const vec4 = numeric_id(Base::Float, 4, 1);
        std::vector<Id> const members { vec4 };
        Id const block = m.type_struct(members);
        m.decorate(block, Decoration::Block);
        m.decorate_member(block, 0, Decoration::Offset, { 0 });
        m_depth_range_block = m.variable(StorageClass::Uniform, block);
        m.decorate(m_depth_range_block, Decoration::DescriptorSet, 0);
        m.decorate(m_depth_range_block, Decoration::Binding, 1);
        make_private();
        break;
    }
    default:
        // gl_Position, gl_PointSize, gl_FragColor and gl_FragData are the
        // shader's to read and write; the entry copies them out.
        make_private();
        break;
    }
}

void Generator::make_globals()
{
    for (Variable const* variable : m_shader.globals) {
        bool wanted = variable->used;
        int const location = m_plan.slots[static_cast<std::size_t>(variable->index)].location;
        if (variable->storage == Storage::Constant)
            wanted = false;
        if (variable->storage == Storage::VaryingOut && location >= 0)
            wanted = true;
        if (variable->storage == Storage::FragmentOut)
            wanted = true;
        if (wanted)
            make_global(variable);
    }
    for (Variable const* variable : m_shader.builtins) {
        if (variable->used)
            make_builtin(variable);
    }
    int free_location = m_plan.free_location;
    for (Capture const& capture : m_plan.captures) {
        VariableInfo& made = info(capture.variable);
        Id target = 0;
        if (capture.element < 0 && made.place.storage == StorageClass::Output && capture.variable->storage == Storage::VaryingOut) {
            target = made.place.base;
        } else {
            // One element, or a built-in output: recorded through an
            // output of its own that the entry copies it into.
            Type type = capture.variable->type;
            if (capture.element >= 0)
                type.array = 0;
            target = m.variable(StorageClass::Output, type_id(type));
            m.decorate(target, Decoration::Location, static_cast<std::uint32_t>(free_location));
            free_location += type.columns * (type.is_array() ? type.array : 1);
            m_interface.push_back(target);
            m_shadows.push_back({ capture, target });
        }
        m.decorate(target, Decoration::XfbBuffer, static_cast<std::uint32_t>(capture.buffer));
        m.decorate(target, Decoration::XfbStride, static_cast<std::uint32_t>(capture.stride));
        m.decorate(target, Decoration::Offset, static_cast<std::uint32_t>(capture.offset));
    }
}

// A variable's place in the module. One never made — nothing main reaches
// uses it — is given a place of its own so that whatever asks is answered.
VariableInfo& Generator::info(Variable const* variable)
{
    VariableInfo& made = m_variables[static_cast<std::size_t>(variable->index)];
    if (made.made)
        return made;
    if (variable->storage == Storage::Builtin) {
        make_builtin(variable);
        return made;
    }
    made.made = true;
    made.place.type = variable->type;
    if (scalar_count(variable->type, 1) == 0)
        return made;
    std::size_t at = 0;
    Id const start = variable->value ? constant_of(variable->type, *variable->value, at) : null_of(variable->type);
    made.place.base = m.variable(StorageClass::Private, type_id(variable->type), start);
    made.place.storage = StorageClass::Private;
    return made;
}

Place Generator::temp_place(Id value, Type const& type)
{
    Place place;
    place.type = type;
    place.base = m.local_variable(type_id(type));
    place.storage = StorageClass::Function;
    m.store(place.base, value);
    return place;
}

// The functions main reaches, each after the ones it calls.
void Generator::make_functions()
{
    if (!m_shader.main)
        return;
    struct Frame {
        Function const* function;
        std::size_t next;
    };
    std::vector<bool> seen(m_shader.function_store.size(), false);
    std::vector<Frame> stack { { m_shader.main, 0 } };
    seen[static_cast<std::size_t>(m_shader.main->index)] = true;
    while (!stack.empty() && !failed()) {
        Frame& frame = stack.back();
        if (frame.next < frame.function->calls.size()) {
            Function const* callee = frame.function->calls[frame.next++];
            if (!seen[static_cast<std::size_t>(callee->index)]) {
                seen[static_cast<std::size_t>(callee->index)] = true;
                stack.push_back({ callee, 0 });
            }
            continue;
        }
        Function const* function = frame.function;
        stack.pop_back();
        make_function(function);
    }
}

void Generator::make_function(Function const* function)
{
    std::vector<Id> types;
    for (Variable const* parameter : function->parameters) {
        Type const& type = parameter->type;
        if (parameter->direction != Direction::In) {
            types.push_back(pointer_type(StorageClass::Function, type_id(type)));
            continue;
        }
        if (scalar_count(type, 1) > 0)
            types.push_back(type_id(type));
        std::vector<SamplerKind> kinds;
        sampler_kinds(type, kinds);
        for (SamplerKind const kind : kinds)
            types.push_back(pointer_type(StorageClass::UniformConstant, sampled_id(kind)));
        if (types.size() > 16384) {
            fail("a function has too many parameters");
            return;
        }
    }
    std::vector<Id> ids;
    Id const id = m.open_function(type_id(function->result), types, ids);
    m_function_ids[static_cast<std::size_t>(function->index)] = id;
    if (!function->name.empty() && function->name != "main")
        m.name(id, function->name);
    m_function = function;
    m_terminated = false;
    std::size_t at = 0;
    for (Variable const* parameter : function->parameters) {
        VariableInfo& made = m_variables[static_cast<std::size_t>(parameter->index)];
        made.made = true;
        made.place = Place {};
        made.samplers.clear();
        made.place.type = parameter->type;
        made.place.storage = StorageClass::Function;
        if (parameter->direction != Direction::In) {
            made.place.base = ids[at++];
            continue;
        }
        if (scalar_count(parameter->type, 1) > 0) {
            // A parameter is the function's own to change.
            made.place.base = m.local_variable(type_id(parameter->type));
            m.store(made.place.base, ids[at++]);
        }
        std::size_t const samplers = static_cast<std::size_t>(sampler_count(parameter->type, 16384));
        for (std::size_t i = 0; i < samplers; ++i)
            made.samplers.push_back(ids[at++]);
    }
    statement(function->body);
    if (!m_terminated) {
        if (function->result.is_void())
            m.emit(Op::Return, {});
        else
            m.emit(Op::ReturnValue, { null_of(function->result) });
        m_terminated = true;
    }
    m.close_function();
    m_function = nullptr;
}

void Generator::make_entry()
{
    bool const vertex = m_shader.m_stage == Stage::Vertex;
    Id const float_type = m.type_float();
    Id const vec4 = numeric_id(Base::Float, 4, 1);
    // The real outputs the shader's own are copied into.
    Variable const* position = m_shader.builtin(BuiltinVariable::Position);
    Variable const* point_size = m_shader.builtin(BuiltinVariable::PointSize);
    Variable const* frag_color = m_shader.builtin(BuiltinVariable::FragColor);
    Variable const* frag_data = m_shader.builtin(BuiltinVariable::FragData);
    Variable const* frag_depth = m_shader.builtin(BuiltinVariable::FragDepth);
    if (vertex) {
        m_position_output = m.variable(StorageClass::Output, vec4);
        m.decorate(m_position_output, Decoration::BuiltIn, builtin_number(BuiltIn::Position));
        if (position && position->invariant)
            m.decorate(m_position_output, Decoration::Invariant);
        m_interface.push_back(m_position_output);
        m_point_size_output = m.variable(StorageClass::Output, float_type);
        m.decorate(m_point_size_output, Decoration::BuiltIn, builtin_number(BuiltIn::PointSize));
        m_interface.push_back(m_point_size_output);
    } else {
        int count = 0;
        if (frag_color && frag_color->used)
            count = std::max(1, m_plan.frag_color_buffers);
        if (frag_data && frag_data->used)
            count = frag_data->type.array;
        for (int i = 0; i < count; ++i) {
            Id const output = m.variable(StorageClass::Output, vec4);
            m.decorate(output, Decoration::Location, static_cast<std::uint32_t>(i));
            m_interface.push_back(output);
            m_color_outputs.push_back(output);
        }
    }

    std::vector<Id> parameters;
    Id const entry = m.open_function(m.type_void(), {}, parameters);
    m_function = nullptr;
    m_terminated = false;
    for (auto const& zeroed : m_zeroed)
        m.store(zeroed.first, null_of(zeroed.second));
    if (Variable const* point = m_shader.builtin(BuiltinVariable::PointCoord); point && m_point_coord_input) {
        // GL's point coordinate has its origin at the other corner.
        Id const vec2 = numeric_id(Base::Float, 2, 1);
        Id const raw = m.load(vec2, m_point_coord_input);
        Id const x = m.emit(Op::CompositeExtract, float_type, { raw, 0 });
        Id const y = m.emit(Op::CompositeExtract, float_type, { raw, 1 });
        Id const turned = m.emit(Op::FSub, float_type, { m.constant_float(1.0f), y });
        m.store(info(point).place.base, m.emit(Op::CompositeConstruct, vec2, { x, turned }));
    }
    if (Variable const* range = m_shader.builtin(BuiltinVariable::DepthRange); range && m_depth_range_block) {
        Id const pointer = m.emit(Op::AccessChain, pointer_type(StorageClass::Uniform, vec4), { m_depth_range_block, int_constant(0) });
        Id const kept = m.load(vec4, pointer);
        std::vector<std::uint32_t> parts;
        for (std::uint32_t i = 0; i < 3; ++i)
            parts.push_back(m.emit(Op::CompositeExtract, float_type, { kept, i }));
        m.store(info(range).place.base, m.emit(Op::CompositeConstruct, type_id(range->type), parts));
    }
    if (frag_depth && m_variables[static_cast<std::size_t>(frag_depth->index)].made && m_frag_coord_input) {
        // A depth the shader does not get round to writing is the
        // fragment's own.
        Id const coordinate = m.load(vec4, m_frag_coord_input);
        m.store(info(frag_depth).place.base, m.emit(Op::CompositeExtract, float_type, { coordinate, 2 }));
    }
    // Globals set from what is not a constant, in the order declared.
    for (Variable const* variable : m_shader.globals) {
        if (variable->storage != Storage::Global || !variable->used || !variable->initializer || variable->initializer->value)
            continue;
        Id const value = rvalue(variable->initializer);
        ensure_open();
        if (value)
            store(info(variable).place, value);
    }
    ensure_open();
    if (m_shader.main && m_function_ids[static_cast<std::size_t>(m_shader.main->index)])
        m.emit(Op::FunctionCall, m.type_void(), { m_function_ids[static_cast<std::size_t>(m_shader.main->index)] });

    if (vertex) {
        // GL's clip space going in, Vulkan's coming out: z from [-w, w]
        // to [0, w].
        Id value = m.constant_null(vec4);
        if (position && m_variables[static_cast<std::size_t>(position->index)].made)
            value = m.load(vec4, info(position).place.base);
        Id const x = m.emit(Op::CompositeExtract, float_type, { value, 0 });
        Id const y = m.emit(Op::CompositeExtract, float_type, { value, 1 });
        Id const z = m.emit(Op::CompositeExtract, float_type, { value, 2 });
        Id const w = m.emit(Op::CompositeExtract, float_type, { value, 3 });
        Id const halved = m.emit(Op::FMul, float_type, { m.emit(Op::FAdd, float_type, { z, w }), m.constant_float(0.5f) });
        m.store(m_position_output, m.emit(Op::CompositeConstruct, vec4, { x, y, halved, w }));
        Id size = m.constant_float(1.0f);
        if (point_size && point_size->written && m_variables[static_cast<std::size_t>(point_size->index)].made)
            size = m.load(float_type, info(point_size).place.base);
        m.store(m_point_size_output, size);
        for (Shadow const& shadow : m_shadows) {
            Place place = info(shadow.capture.variable).place;
            if (!place.base)
                continue;
            if (shadow.capture.element >= 0) {
                place.chain.push_back(int_constant(shadow.capture.element));
                place.type.array = 0;
            }
            m.store(shadow.output, load(place));
        }
    } else {
        if (frag_color && frag_color->used) {
            Id const value = m.load(vec4, info(frag_color).place.base);
            for (Id const output : m_color_outputs)
                m.store(output, value);
        }
        if (frag_data && frag_data->used) {
            Place const& all = info(frag_data).place;
            for (std::size_t i = 0; i < m_color_outputs.size(); ++i) {
                Id const pointer = m.emit(Op::AccessChain, pointer_type(all.storage, vec4), { all.base, int_constant(static_cast<int>(i)) });
                m.store(m_color_outputs[i], m.load(vec4, pointer));
            }
        }
    }
    m.emit(Op::Return, {});
    m.close_function();
    m.entry_point(vertex ? spirv::ExecutionModel::Vertex : spirv::ExecutionModel::Fragment, entry, "main", m_interface);
    if (!vertex) {
        m.origin_upper_left(entry);
        if (frag_depth && m_variables[static_cast<std::size_t>(frag_depth->index)].made)
            m.execution_mode(entry, spirv::ExecutionMode::DepthReplacing);
    } else if (!m_plan.captures.empty()) {
        m.capability(spirv::Capability::TransformFeedback);
        m.execution_mode(entry, spirv::ExecutionMode::Xfb);
    }
}

void Generator::declaration(Stmt const* statement)
{
    Variable const* variable = statement->variable;
    if (variable->storage == Storage::Constant)
        return;
    ensure_open();
    VariableInfo& made = m_variables[static_cast<std::size_t>(variable->index)];
    if (!made.made) {
        made.made = true;
        made.place.type = variable->type;
        made.place.storage = StorageClass::Function;
        made.place.base = m.local_variable(type_id(variable->type));
        if (!variable->name.empty())
            m.name(made.place.base, variable->name);
    }
    // Declared without a value, it starts at zero.
    Id const value = statement->expr ? rvalue(statement->expr) : null_of(variable->type);
    ensure_open();
    m.store(made.place.base, value);
}

void Generator::if_chain(Stmt const* statement)
{
    // if / else if / else if ... is walked along, so that a long chain
    // does not nest the walking as deep as it is long.
    std::vector<Id> merges;
    Stmt const* link = statement;
    while (link && !failed()) {
        ensure_open();
        Id const condition = link->expr ? rvalue(link->expr) : m.constant_bool(false);
        ensure_open();
        Id const then_label = m.fresh_id();
        Id const merge_label = m.fresh_id();
        Id const else_label = link->otherwise ? m.fresh_id() : merge_label;
        m.emit(Op::SelectionMerge, { merge_label, 0 });
        m.emit(Op::BranchConditional, { condition, then_label, else_label });
        m_terminated = true;
        merges.push_back(merge_label);
        begin_block(then_label);
        this->statement(link->body);
        branch(merge_label);
        if (!link->otherwise)
            break;
        begin_block(else_label);
        if (link->otherwise->kind == StmtKind::If) {
            link = link->otherwise;
            continue;
        }
        this->statement(link->otherwise);
        branch(merge_label);
        break;
    }
    for (std::size_t i = merges.size(); i-- > 0;)
        begin_block(merges[i]);
}

void Generator::loop(Stmt const* statement)
{
    if (statement->kind == StmtKind::For && statement->init)
        this->statement(statement->init);
    ensure_open();
    Id const header = m.fresh_id();
    Id const body = m.fresh_id();
    Id const continue_label = m.fresh_id();
    Id const merge_label = m.fresh_id();
    begin_block(header);
    m.emit(Op::LoopMerge, { merge_label, continue_label, 0 });
    m_break_targets.push_back(merge_label);
    m_continue_targets.push_back(continue_label);
    if (statement->kind == StmtKind::DoWhile) {
        m.emit(Op::Branch, { body });
        m_terminated = true;
        begin_block(body);
        this->statement(statement->body);
        begin_block(continue_label);
        Id const condition = statement->expr ? rvalue(statement->expr) : m.constant_bool(false);
        ensure_open();
        m.emit(Op::BranchConditional, { condition, header, merge_label });
        m_terminated = true;
    } else {
        Id const test = m.fresh_id();
        m.emit(Op::Branch, { test });
        m_terminated = true;
        begin_block(test);
        if (statement->condition_declaration)
            this->statement(statement->condition_declaration);
        Id const condition = statement->expr ? rvalue(statement->expr) : m.constant_bool(true);
        ensure_open();
        m.emit(Op::BranchConditional, { condition, body, merge_label });
        m_terminated = true;
        begin_block(body);
        this->statement(statement->body);
        begin_block(continue_label);
        if (statement->step)
            rvalue(statement->step);
        branch(header);
    }
    m_break_targets.pop_back();
    m_continue_targets.pop_back();
    begin_block(merge_label);
}

void Generator::switch_statement(Stmt const* statement)
{
    ensure_open();
    Id const selector = statement->expr ? rvalue(statement->expr) : int_constant(0);
    ensure_open();
    Id const merge_label = m.fresh_id();
    Id default_label = merge_label;
    // Labels that stand together share a block.
    std::vector<Id> labels(statement->children.size(), 0);
    std::vector<std::uint32_t> operands { selector, 0 };
    Id current = 0;
    for (std::size_t i = 0; i < statement->children.size(); ++i) {
        Stmt const* child = statement->children[i];
        if (child->kind != StmtKind::Case && child->kind != StmtKind::Default) {
            current = 0;
            continue;
        }
        if (!current) {
            current = m.fresh_id();
            labels[i] = current;
        }
        if (child->kind == StmtKind::Default) {
            default_label = current;
        } else if (child->expr && child->expr->value) {
            operands.push_back((*child->expr->value)[0]);
            operands.push_back(current);
        }
    }
    if (operands.size() > 32768) {
        fail("a switch has too many cases");
        return;
    }
    operands[1] = default_label;
    m.emit(Op::SelectionMerge, { merge_label, 0 });
    m.emit(Op::Switch, operands);
    m_terminated = true;
    m_break_targets.push_back(merge_label);
    for (std::size_t i = 0; i < statement->children.size(); ++i) {
        Stmt const* child = statement->children[i];
        if (child->kind == StmtKind::Case || child->kind == StmtKind::Default) {
            if (labels[i])
                begin_block(labels[i]);
            continue;
        }
        this->statement(child);
    }
    m_break_targets.pop_back();
    begin_block(merge_label);
}

void Generator::statement(Stmt const* statement)
{
    if (!statement || failed())
        return;
    switch (statement->kind) {
    case StmtKind::Block:
    case StmtKind::Sequence:
        for (Stmt const* child : statement->children)
            this->statement(child);
        break;
    case StmtKind::Expression:
        if (statement->expr) {
            ensure_open();
            rvalue(statement->expr);
        }
        break;
    case StmtKind::Declaration:
        declaration(statement);
        break;
    case StmtKind::If:
        if_chain(statement);
        break;
    case StmtKind::For:
    case StmtKind::While:
    case StmtKind::DoWhile:
        loop(statement);
        break;
    case StmtKind::Switch:
        switch_statement(statement);
        break;
    case StmtKind::Break:
        if (!m_break_targets.empty()) {
            ensure_open();
            branch(m_break_targets.back());
        }
        break;
    case StmtKind::Continue:
        if (!m_continue_targets.empty()) {
            ensure_open();
            branch(m_continue_targets.back());
        }
        break;
    case StmtKind::Return: {
        ensure_open();
        Type const result = m_function ? m_function->result : scalar_type(Base::Void);
        Id value = statement->expr ? rvalue(statement->expr) : 0;
        ensure_open();
        if (result.is_void()) {
            m.emit(Op::Return, {});
        } else {
            if (!value)
                value = null_of(result);
            m.emit(Op::ReturnValue, { value });
        }
        m_terminated = true;
        break;
    }
    case StmtKind::Discard:
        ensure_open();
        m.emit(Op::Kill, {});
        m_terminated = true;
        break;
    default:
        break;
    }
}

Generated generate(ShaderData const& shader, StagePlan const& plan)
{
    Generator generator(shader, plan);
    return generator.run();
}

}
