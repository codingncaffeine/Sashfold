#include "gpu/glsl/Compiler.h"

#include "gpu/glsl/Generator.h"
#include "gpu/glsl/Layout.h"
#include "gpu/glsl/Tree.h"

#include <algorithm>
#include <map>

namespace sashfold::gpu::glsl {

namespace {

// Whether two stages' types are the same type: structures by their names,
// their members' names and their members' types, since each stage has its
// own declaration of them.
bool types_match(Type const& a, Type const& b, bool with_precision)
{
    if (a.base != b.base || a.columns != b.columns || a.rows != b.rows || a.array != b.array)
        return false;
    if (a.base == Base::Sampler && a.sampler != b.sampler)
        return false;
    if (with_precision && a.precision != b.precision && a.base != Base::Struct && a.base != Base::Bool)
        return false;
    if (a.base != Base::Struct)
        return true;
    Structure const& first = *a.structure;
    Structure const& second = *b.structure;
    if (first.name != second.name || first.fields.size() != second.fields.size())
        return false;
    for (std::size_t i = 0; i < first.fields.size(); ++i) {
        if (first.fields[i].name != second.fields[i].name || !types_match(first.fields[i].type, second.fields[i].type, with_precision))
            return false;
    }
    return true;
}

// How many locations a varying takes: one for each vector, a matrix's
// columns each one.
int locations_of(Type const& type)
{
    int one = 0;
    if (type.base == Base::Struct) {
        for (Field const& field : type.structure->fields)
            one += locations_of(field.type);
    } else {
        one = type.columns;
    }
    return one * (type.is_array() ? type.array : 1);
}

Variable const* find_global(ShaderData const& shader, std::string_view name, Storage storage)
{
    for (Variable const* variable : shader.globals) {
        if (variable->storage == storage && variable->name == name)
            return variable;
    }
    return nullptr;
}

class Linker {
public:
    Linker(ShaderData const& vertex, ShaderData const& fragment, LinkOptions const& options, Program& program)
        : m_vertex(vertex)
        , m_fragment(fragment)
        , m_options(options)
        , m_program(program)
    {
        m_vertex_plan.slots.resize(vertex.variables.size());
        m_fragment_plan.slots.resize(fragment.variables.size());
        m_vertex_plan.block_bindings.assign(vertex.blocks.size(), -1);
        m_fragment_plan.block_bindings.assign(fragment.blocks.size(), -1);
    }

    void run();

private:
    bool fail(std::string const& what)
    {
        m_program.log += "ERROR: " + what + "\n";
        return false;
    }
    bool varyings();
    bool uniforms();
    bool blocks();
    bool attributes();
    bool outputs();
    bool feedback();

    ShaderData const& m_vertex;
    ShaderData const& m_fragment;
    LinkOptions const& m_options;
    Program& m_program;
    StagePlan m_vertex_plan;
    StagePlan m_fragment_plan;
};

void Linker::run()
{
    if (m_vertex.m_stage != Stage::Vertex || m_fragment.m_stage != Stage::Fragment) {
        fail("a program is a vertex shader and a fragment shader");
        return;
    }
    if (m_vertex.m_version != m_fragment.m_version) {
        fail("the two shaders are of different versions of the language");
        return;
    }
    if (!varyings() || !uniforms() || !blocks() || !attributes() || !outputs() || !feedback())
        return;
    Generated vertex = generate(m_vertex, m_vertex_plan);
    if (!vertex.ok) {
        fail("the vertex shader: " + vertex.error);
        return;
    }
    Generated fragment = generate(m_fragment, m_fragment_plan);
    if (!fragment.ok) {
        fail("the fragment shader: " + fragment.error);
        return;
    }
    m_program.vertex = std::move(vertex.words);
    m_program.fragment = std::move(fragment.words);
    Variable const* vertex_range = m_vertex.builtin(BuiltinVariable::DepthRange);
    Variable const* fragment_range = m_fragment.builtin(BuiltinVariable::DepthRange);
    m_program.reads_builtins = (vertex_range && vertex_range->used) || (fragment_range && fragment_range->used);
    m_program.writes_frag_depth = m_fragment.writes_frag_depth;
    m_program.discards = m_fragment.discards;
    m_program.ok = true;
}

bool Linker::varyings()
{
    bool const es3 = m_vertex.m_version >= 300;
    int location = 0;
    std::vector<Leaf> active;
    for (Variable const* input : m_fragment.globals) {
        if (input->storage != Storage::VaryingIn)
            continue;
        Variable const* output = find_global(m_vertex, input->name, Storage::VaryingOut);
        if (!output) {
            if (input->used)
                return fail("the fragment shader reads '" + input->name + "', which the vertex shader does not declare");
            continue;
        }
        if (!types_match(input->type, output->type, false))
            return fail("'" + input->name + "' is " + type_name(output->type) + " in the vertex shader and " + type_name(input->type) + " in the fragment shader");
        if (es3 && (input->flat != output->flat || input->centroid != output->centroid))
            return fail("'" + input->name + "' is interpolated one way in the vertex shader and another in the fragment shader");
        if (!es3 && input->invariant != output->invariant)
            return fail("'" + input->name + "' is invariant in one shader and not in the other");
        if (!input->used)
            continue;
        int const count = locations_of(input->type);
        m_vertex_plan.slots[static_cast<std::size_t>(output->index)].location = location;
        m_fragment_plan.slots[static_cast<std::size_t>(input->index)].location = location;
        location += count;
        int samplers = 0;
        leaves_of(input->name, input->type, false, 0, samplers, active);
        if (active.size() > most_leaves)
            return fail("the program has too many varyings");
    }
    // GLSL ES 1.00 has gl_Position and gl_FragCoord agree on invariance too.
    if (!es3) {
        Variable const* position = m_vertex.builtin(BuiltinVariable::Position);
        Variable const* coordinate = m_fragment.builtin(BuiltinVariable::FragCoord);
        if (coordinate && coordinate->invariant && !(position && position->invariant))
            return fail("gl_FragCoord is invariant and gl_Position is not");
        Variable const* size = m_vertex.builtin(BuiltinVariable::PointSize);
        Variable const* point = m_fragment.builtin(BuiltinVariable::PointCoord);
        if (point && point->invariant && !(size && size->invariant))
            return fail("gl_PointCoord is invariant and gl_PointSize is not");
    }
    Limits const& limits = m_vertex.options.limits;
    int const vectors = es3 ? std::min(limits.max_vertex_output_vectors, limits.max_fragment_input_vectors) : limits.max_varying_vectors;
    if (!fits_in_vectors(active, vectors))
        return fail("the program has more varyings than the context has room for");
    m_vertex_plan.free_location = location;
    return true;
}

bool Linker::uniforms()
{
    // The same name in both stages is the same uniform, and must be.
    for (Variable const* in_fragment : m_fragment.globals) {
        if (in_fragment->storage != Storage::Uniform || in_fragment->block)
            continue;
        Variable const* in_vertex = find_global(m_vertex, in_fragment->name, Storage::Uniform);
        if (!in_vertex || in_vertex->block)
            continue;
        if (!types_match(in_vertex->type, in_fragment->type, false))
            return fail("the uniform '" + in_fragment->name + "' is " + type_name(in_vertex->type) + " in the vertex shader and " + type_name(in_fragment->type) + " in the fragment shader");
        if (!types_match(in_vertex->type, in_fragment->type, true))
            return fail("the uniform '" + in_fragment->name + "' has one precision in the vertex shader and another in the fragment shader");
    }
    int offset = 0;
    int binding = 0;
    int vertex_samplers = 0;
    int fragment_samplers = 0;
    auto const add = [&](Variable const* variable, bool in_vertex, bool in_fragment) -> bool {
        Std140 const layout = std140(variable->type, false);
        int at_offset = -1;
        if (layout.size > 0) {
            offset = (offset + layout.align - 1) / layout.align * layout.align;
            at_offset = offset;
            offset += layout.size;
        }
        int const count = static_cast<int>(sampler_count(variable->type, 4096));
        int const at_binding = count > 0 ? binding : -1;
        binding += count;
        if (in_vertex)
            vertex_samplers += count;
        if (in_fragment)
            fragment_samplers += count;
        int samplers = 0;
        std::vector<Leaf> leaves;
        leaves_of(variable->name, variable->type, false, at_offset < 0 ? 0 : at_offset, samplers, leaves);
        if (leaves.size() + m_program.uniforms.size() > most_leaves)
            return fail("the program has too many uniforms");
        for (Leaf const& leaf : leaves) {
            Uniform uniform;
            uniform.name = leaf.name;
            uniform.type = gl_type(leaf.type);
            uniform.size = leaf.type.is_array() ? leaf.type.array : 1;
            if (leaf.sampler >= 0) {
                uniform.binding = at_binding + leaf.sampler;
            } else {
                uniform.offset = leaf.offset;
                uniform.array_stride = leaf.array_stride;
                uniform.matrix_stride = leaf.matrix_stride;
                uniform.row_major = leaf.row_major;
            }
            uniform.in_vertex = in_vertex;
            uniform.in_fragment = in_fragment;
            m_program.uniforms.push_back(std::move(uniform));
        }
        StagePlan::Slot slot;
        slot.offset = at_offset;
        slot.binding = at_binding;
        if (Variable const* mine = find_global(m_vertex, variable->name, Storage::Uniform); mine && !mine->block)
            m_vertex_plan.slots[static_cast<std::size_t>(mine->index)] = slot;
        if (Variable const* mine = find_global(m_fragment, variable->name, Storage::Uniform); mine && !mine->block)
            m_fragment_plan.slots[static_cast<std::size_t>(mine->index)] = slot;
        return true;
    };
    for (Variable const* variable : m_vertex.globals) {
        if (variable->storage != Storage::Uniform || variable->block)
            continue;
        Variable const* other = find_global(m_fragment, variable->name, Storage::Uniform);
        bool const in_fragment = other && !other->block && other->used;
        if (!variable->used && !in_fragment)
            continue;
        if (!add(variable, variable->used, in_fragment))
            return false;
    }
    for (Variable const* variable : m_fragment.globals) {
        if (variable->storage != Storage::Uniform || variable->block || !variable->used)
            continue;
        Variable const* other = find_global(m_vertex, variable->name, Storage::Uniform);
        if (other && !other->block)
            continue;
        if (!add(variable, false, true))
            return false;
    }
    m_program.default_block_size = (offset + 15) / 16 * 16;
    m_program.sampler_bindings = binding;
    Limits const& limits = m_vertex.options.limits;
    if (vertex_samplers > limits.max_vertex_texture_image_units)
        return fail("the vertex shader uses more samplers than the context has texture units for it");
    if (fragment_samplers > limits.max_texture_image_units)
        return fail("the fragment shader uses more samplers than the context has texture units for it");
    if (binding > limits.max_combined_texture_image_units)
        return fail("the program uses more samplers than the context has texture units");
    return true;
}

bool Linker::blocks()
{
    int binding = 0;
    auto const active = [](Block const* block) { return block->layout != BlockLayout::Packed || block->used; };
    auto const add = [&](Block const* block, bool in_vertex, bool in_fragment) -> bool {
        Type whole;
        whole.base = Base::Struct;
        whole.structure = block->structure;
        std::vector<int> const offsets = std140_offsets(*block->structure, false, true);
        int end = 0;
        std::vector<int> members;
        for (std::size_t i = 0; i < block->structure->fields.size(); ++i) {
            Field const& field = block->structure->fields[i];
            Std140 const layout = std140(field.type, field.row_major);
            end = std::max(end, offsets[i] + layout.size);
            int samplers = 0;
            std::vector<Leaf> leaves;
            leaves_of(block->instance.empty() ? field.name : block->name + "." + field.name, field.type, field.row_major, offsets[i], samplers, leaves);
            if (leaves.size() + m_program.uniforms.size() > most_leaves)
                return fail("the program has too many uniforms");
            for (Leaf const& leaf : leaves) {
                Uniform uniform;
                uniform.name = leaf.name;
                uniform.type = gl_type(leaf.type);
                uniform.size = leaf.type.is_array() ? leaf.type.array : 1;
                uniform.block = static_cast<int>(m_program.blocks.size());
                uniform.offset = leaf.offset;
                uniform.array_stride = leaf.array_stride;
                uniform.matrix_stride = leaf.matrix_stride;
                uniform.row_major = leaf.row_major;
                uniform.in_vertex = in_vertex;
                uniform.in_fragment = in_fragment;
                members.push_back(static_cast<int>(m_program.uniforms.size()));
                m_program.uniforms.push_back(std::move(uniform));
            }
        }
        int const count = block->array > 0 ? block->array : 1;
        for (int element = 0; element < count; ++element) {
            UniformBlock out;
            out.name = block->array > 0 ? block->name + "[" + std::to_string(element) + "]" : block->name;
            out.binding = binding + element;
            out.size = (end + 15) / 16 * 16;
            out.uniforms = members;
            out.in_vertex = in_vertex;
            out.in_fragment = in_fragment;
            m_program.blocks.push_back(std::move(out));
        }
        binding += count;
        return true;
    };
    auto const find = [](ShaderData const& shader, std::string const& name) -> std::size_t {
        for (std::size_t i = 0; i < shader.blocks.size(); ++i) {
            if (shader.blocks[i]->name == name)
                return i;
        }
        return shader.blocks.size();
    };
    for (std::size_t i = 0; i < m_vertex.blocks.size(); ++i) {
        Block const* block = m_vertex.blocks[i];
        std::size_t const other_at = find(m_fragment, block->name);
        Block const* other = other_at < m_fragment.blocks.size() ? m_fragment.blocks[other_at] : nullptr;
        if (other) {
            Type a;
            a.base = Base::Struct;
            a.structure = block->structure;
            Type b = a;
            b.structure = other->structure;
            bool same = types_match(a, b, true) && block->array == other->array && block->layout == other->layout;
            for (std::size_t f = 0; same && f < block->structure->fields.size(); ++f)
                same = block->structure->fields[f].row_major == other->structure->fields[f].row_major;
            if (!same)
                return fail("the uniform block '" + block->name + "' is not the same in the two shaders");
        }
        bool const in_fragment = other && active(other);
        if (!active(block) && !in_fragment)
            continue;
        m_vertex_plan.block_bindings[i] = binding;
        if (other)
            m_fragment_plan.block_bindings[other_at] = binding;
        if (!add(block, active(block), in_fragment))
            return false;
    }
    for (std::size_t i = 0; i < m_fragment.blocks.size(); ++i) {
        Block const* block = m_fragment.blocks[i];
        if (find(m_vertex, block->name) < m_vertex.blocks.size() || !active(block))
            continue;
        m_fragment_plan.block_bindings[i] = binding;
        if (!add(block, false, true))
            return false;
    }
    return true;
}

bool Linker::attributes()
{
    int const most = m_vertex.options.limits.max_vertex_attribs;
    std::vector<bool> taken(static_cast<std::size_t>(std::max(most, 0)), false);
    std::vector<Variable const*> active;
    for (Variable const* variable : m_vertex.globals) {
        if (variable->storage == Storage::Attribute && variable->used)
            active.push_back(variable);
    }
    std::vector<int> locations(active.size(), -1);
    // The ones whose location is said, in the shader or by the page, first.
    for (std::size_t i = 0; i < active.size(); ++i) {
        Variable const* variable = active[i];
        int location = variable->location;
        if (location < 0) {
            for (auto const& bound : m_options.attribute_locations) {
                if (bound.first == variable->name)
                    location = bound.second;
            }
        }
        if (location < 0)
            continue;
        int const columns = variable->type.columns;
        if (location + columns > most)
            return fail("the attribute '" + variable->name + "' is bound past the last vertex attribute");
        for (int c = 0; c < columns; ++c) {
            if (taken[static_cast<std::size_t>(location + c)])
                return fail("the attribute '" + variable->name + "' is bound to a location another attribute has");
            taken[static_cast<std::size_t>(location + c)] = true;
        }
        locations[i] = location;
    }
    for (std::size_t i = 0; i < active.size(); ++i) {
        if (locations[i] >= 0)
            continue;
        int const columns = active[i]->type.columns;
        int found = -1;
        for (int at = 0; at + columns <= most && found < 0; ++at) {
            bool free = true;
            for (int c = 0; c < columns; ++c)
                free = free && !taken[static_cast<std::size_t>(at + c)];
            if (free)
                found = at;
        }
        if (found < 0)
            return fail("the program has more attributes than the context has room for");
        for (int c = 0; c < columns; ++c)
            taken[static_cast<std::size_t>(found + c)] = true;
        locations[i] = found;
    }
    for (std::size_t i = 0; i < active.size(); ++i) {
        Attribute attribute;
        attribute.name = active[i]->name;
        attribute.type = gl_type(active[i]->type);
        attribute.location = locations[i];
        m_program.attributes.push_back(std::move(attribute));
        m_vertex_plan.slots[static_cast<std::size_t>(active[i]->index)].location = locations[i];
    }
    // GLSL ES 3.00 counts the two built-in inputs among the attributes.
    for (BuiltinVariable const which : { BuiltinVariable::VertexId, BuiltinVariable::InstanceId }) {
        Variable const* variable = m_vertex.builtin(which);
        if (!variable || !variable->used)
            continue;
        Attribute attribute;
        attribute.name = variable->name;
        attribute.type = gl_type(variable->type);
        m_program.attributes.push_back(std::move(attribute));
    }
    return true;
}

bool Linker::outputs()
{
    Options const& options = m_fragment.options;
    for (Variable const* variable : m_fragment.builtins) {
        if (!variable->used || (variable->builtin != BuiltinVariable::FragColor && variable->builtin != BuiltinVariable::FragData))
            continue;
        Output output;
        output.name = variable->name;
        output.type = gl_type(variable->type);
        output.size = variable->type.is_array() ? variable->type.array : 1;
        m_program.outputs.push_back(std::move(output));
    }
    // Where there is more than one draw buffer — a WebGL 2 context, or a
    // WebGL 1 context with its draw buffers extension on — gl_FragColor is
    // written to every one of them.
    if (options.language == Language::WebGL2 || options.extensions.draw_buffers)
        m_fragment_plan.frag_color_buffers = std::max(1, options.limits.max_draw_buffers);
    for (Variable const* variable : m_fragment.globals) {
        if (variable->storage != Storage::FragmentOut)
            continue;
        int const location = variable->location < 0 ? 0 : variable->location;
        m_fragment_plan.slots[static_cast<std::size_t>(variable->index)].location = location;
        Output output;
        output.name = variable->name;
        output.type = gl_type(variable->type);
        output.size = variable->type.is_array() ? variable->type.array : 1;
        output.location = location;
        m_program.outputs.push_back(std::move(output));
    }
    return true;
}

bool Linker::feedback()
{
    int offset = 0;
    std::vector<std::string> seen;
    for (std::size_t i = 0; i < m_options.feedback_varyings.size(); ++i) {
        std::string const& wanted = m_options.feedback_varyings[i];
        if (std::find(seen.begin(), seen.end(), wanted) != seen.end())
            return fail("transform feedback records '" + wanted + "' twice");
        seen.push_back(wanted);
        std::string name = wanted;
        int element = -1;
        if (std::size_t const bracket = wanted.find('['); bracket != std::string::npos) {
            name = wanted.substr(0, bracket);
            std::string const digits = wanted.substr(bracket + 1, wanted.size() - bracket - 2);
            if (wanted.back() != ']' || digits.empty() || digits.size() > 6 || !std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; }))
                return fail("transform feedback has no varying '" + wanted + "'");
            element = std::stoi(digits);
        }
        Variable const* variable = find_global(m_vertex, name, Storage::VaryingOut);
        if (!variable && name == "gl_Position")
            variable = m_vertex.builtin(BuiltinVariable::Position);
        if (!variable && name == "gl_PointSize")
            variable = m_vertex.builtin(BuiltinVariable::PointSize);
        if (!variable || variable->type.is_struct() || (element >= 0 && (!variable->type.is_array() || element >= variable->type.array)))
            return fail("transform feedback has no varying '" + wanted + "'");
        Type type = variable->type;
        if (element >= 0)
            type.array = 0;
        int const count = type.is_array() ? type.array : 1;
        int const bytes = type.components() * count * 4;
        Capture capture;
        capture.variable = variable;
        capture.element = element;
        capture.buffer = m_options.feedback_separate ? static_cast<int>(i) : 0;
        capture.offset = m_options.feedback_separate ? 0 : offset;
        capture.stride = bytes;
        m_vertex_plan.captures.push_back(capture);
        FeedbackVarying out;
        out.name = wanted;
        out.type = gl_type(type);
        out.size = count;
        out.buffer = capture.buffer;
        out.offset = capture.offset;
        m_program.feedback.push_back(std::move(out));
        if (m_options.feedback_separate)
            m_program.feedback_strides.push_back(bytes);
        offset += bytes;
        // A recorded output is passed on whether or not the fragment
        // shader reads it.
        StagePlan::Slot& slot = m_vertex_plan.slots[static_cast<std::size_t>(variable->index)];
        if (variable->storage == Storage::VaryingOut && slot.location < 0 && element < 0) {
            slot.location = m_vertex_plan.free_location;
            m_vertex_plan.free_location += locations_of(variable->type);
        }
    }
    if (!m_options.feedback_separate && !m_options.feedback_varyings.empty()) {
        m_program.feedback_strides.push_back(offset);
        for (Capture& capture : m_vertex_plan.captures)
            capture.stride = offset;
    }
    return true;
}

}

Program link(Shader const& vertex, Shader const& fragment, LinkOptions const& options)
{
    Program program;
    Linker linker(static_cast<ShaderData const&>(vertex), static_cast<ShaderData const&>(fragment), options, program);
    linker.run();
    if (!program.ok) {
        program.vertex.clear();
        program.fragment.clear();
    }
    return program;
}

}
