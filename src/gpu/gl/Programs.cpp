#include "gpu/gl/Context.h"

#include "gpu/gl/Internal.h"

#include <algorithm>
#include <cstring>

// Shaders and programs: the page's sources handed to the shading language
// compiler (gpu/glsl), what linking says of a program kept to answer the
// page's questions, and the values of its uniforms — the default block's
// bytes, laid out as the compiler says, and the texture units its samplers
// name.

namespace sashfold::gpu::gl {

using namespace vk;

namespace {

bool reserved_name(std::string_view name)
{
    return name.starts_with("gl_") || name.starts_with("webgl_") || name.starts_with("_webgl_");
}

bool is_sampler(GLenum type)
{
    return type_shape(type).base == 4;
}

}

std::shared_ptr<Shader> Context::create_shader(GLenum type)
{
    if (type != GL_VERTEX_SHADER && type != GL_FRAGMENT_SHADER) {
        error(GL_INVALID_ENUM, "createShader: not a shader type");
        return nullptr;
    }
    auto shader = std::make_shared<Shader>();
    shader->context = m_id;
    shader->type = type;
    return shader;
}

std::shared_ptr<Program> Context::create_program()
{
    auto program = std::make_shared<Program>();
    program->context = m_id;
    return program;
}

void Context::delete_shader(std::shared_ptr<Shader> const& shader)
{
    if (shader && shader->context == m_id)
        shader->deleted = true;
}

void Context::delete_program(std::shared_ptr<Program> const& program)
{
    if (!program || program->context != m_id || program->deleted)
        return;
    program->deleted = true;
    // One in use lives until it is not; any other lets its shaders go now.
    if (m_program != program)
        release_program(*program);
}

void Context::release_program(Program& program)
{
    for (std::shared_ptr<Shader>* slot : { &program.vertex, &program.fragment }) {
        if (*slot) {
            --(*slot)->attachments;
            slot->reset();
        }
    }
    program.linked = false;
    if (program.pipelines)
        keep_other(std::exchange(program.pipelines, nullptr));
}

glsl::Options Context::compiler_options() const
{
    glsl::Options options;
    options.language = webgl2() ? glsl::Language::WebGL2 : glsl::Language::WebGL1;
    options.limits.max_vertex_attribs = m_limits.max_vertex_attribs;
    options.limits.max_vertex_uniform_vectors = m_limits.max_vertex_uniform_vectors;
    options.limits.max_fragment_uniform_vectors = m_limits.max_fragment_uniform_vectors;
    options.limits.max_varying_vectors = m_limits.max_varying_vectors;
    options.limits.max_vertex_texture_image_units = m_limits.max_vertex_texture_units;
    options.limits.max_texture_image_units = m_limits.max_texture_units;
    options.limits.max_combined_texture_image_units = m_limits.max_combined_texture_units;
    options.limits.max_draw_buffers = webgl2() || enabled(Extension::WebglDrawBuffers) ? m_limits.max_draw_buffers : 1;
    options.extensions.standard_derivatives = enabled(Extension::OesStandardDerivatives);
    options.extensions.frag_depth = enabled(Extension::ExtFragDepth);
    options.extensions.draw_buffers = enabled(Extension::WebglDrawBuffers);
    options.extensions.shader_texture_lod = enabled(Extension::ExtShaderTextureLod);
    return options;
}

void Context::shader_source(Shader& shader, std::string source)
{
    // Any text is taken: a character the language has no use for is the
    // compiler's to refuse.
    shader.source = std::move(source);
}

void Context::compile_shader(Shader& shader)
{
    glsl::Compiled compiled
        = glsl::compile(shader.type == GL_VERTEX_SHADER ? glsl::Stage::Vertex : glsl::Stage::Fragment, shader.source, compiler_options());
    shader.compiled = compiled.ok();
    shader.shader = std::move(compiled.shader);
    shader.log = std::move(compiled.log);
    // An #extension line naming GL_EXT_draw_buffers (or all) with any
    // behavior but "disable".
    shader.asks_draw_buffers = false;
    std::string_view const source = shader.source;
    for (std::size_t at = source.find("#extension"); at != std::string_view::npos; at = source.find("#extension", at + 1)) {
        std::string_view const line = source.substr(at, source.find('\n', at) - at);
        if ((line.find("GL_EXT_draw_buffers") != std::string_view::npos || line.find(" all") != std::string_view::npos)
            && line.find("disable") == std::string_view::npos)
            shader.asks_draw_buffers = true;
    }
}

Param Context::get_shader_parameter(Shader& shader, GLenum name)
{
    switch (name) {
    case GL_SHADER_TYPE:
        return Param::of_uint(shader.type);
    case GL_DELETE_STATUS:
        return Param::of_bool(shader.deleted);
    case GL_COMPILE_STATUS:
        return Param::of_bool(shader.compiled);
    default:
        error(GL_INVALID_ENUM, "getShaderParameter: not a shader parameter");
        return Param::null();
    }
}

bool Context::shader_precision_format(GLenum shader_type, GLenum precision_type, int out[3])
{
    if (shader_type != GL_VERTEX_SHADER && shader_type != GL_FRAGMENT_SHADER) {
        error(GL_INVALID_ENUM, "getShaderPrecisionFormat: not a shader type");
        return false;
    }
    switch (precision_type) {
    case GL_LOW_FLOAT:
    case GL_MEDIUM_FLOAT:
    case GL_HIGH_FLOAT:
        // Every float is the device's 32 bits, whatever precision it asks for.
        out[0] = 127;
        out[1] = 127;
        out[2] = 23;
        return true;
    case GL_LOW_INT:
    case GL_MEDIUM_INT:
    case GL_HIGH_INT:
        out[0] = 31;
        out[1] = 30;
        out[2] = 0;
        return true;
    default:
        error(GL_INVALID_ENUM, "getShaderPrecisionFormat: not a precision");
        return false;
    }
}

void Context::attach_shader(Program& program, std::shared_ptr<Shader> shader)
{
    std::shared_ptr<Shader>& slot = shader->type == GL_VERTEX_SHADER ? program.vertex : program.fragment;
    if (slot)
        return error(GL_INVALID_OPERATION, "attachShader: the program has a shader of that type");
    ++shader->attachments;
    slot = std::move(shader);
}

void Context::detach_shader(Program& program, Shader& shader)
{
    std::shared_ptr<Shader>& slot = shader.type == GL_VERTEX_SHADER ? program.vertex : program.fragment;
    if (slot.get() != &shader)
        return error(GL_INVALID_OPERATION, "detachShader: the shader is not attached to the program");
    --shader.attachments;
    slot.reset();
}

void Context::bind_attrib_location(Program& program, std::uint32_t index, std::string_view name)
{
    if (index >= static_cast<std::uint32_t>(m_limits.max_vertex_attribs))
        return error(GL_INVALID_VALUE, "bindAttribLocation: no such attribute");
    if (name.size() > (webgl2() ? 1024u : 256u))
        return error(GL_INVALID_VALUE, "bindAttribLocation: the name is too long");
    if (reserved_name(name))
        return error(GL_INVALID_OPERATION, "bindAttribLocation: the name is reserved");
    for (auto& [bound, location] : program.bound_attributes) {
        if (bound == name) {
            location = static_cast<int>(index);
            return;
        }
    }
    program.bound_attributes.emplace_back(std::string(name), static_cast<int>(index));
}

void Context::transform_feedback_varyings(Program& program, std::vector<std::string> names, GLenum mode)
{
    if (mode != GL_INTERLEAVED_ATTRIBS && mode != GL_SEPARATE_ATTRIBS)
        return error(GL_INVALID_ENUM, "transformFeedbackVaryings: not a buffer mode");
    if (mode == GL_SEPARATE_ATTRIBS && names.size() > 4)
        return error(GL_INVALID_VALUE, "transformFeedbackVaryings: more varyings than buffers");
    program.feedback_varyings = std::move(names);
    program.feedback_mode = mode;
}

void Context::link_program(Program& program)
{
    if (m_feedback && m_feedback->active && m_feedback->program.get() == &program)
        return error(GL_INVALID_OPERATION, "linkProgram: transform feedback is running the program");
    ++program.link_serial;
    program.linked = false;
    program.validated = false;
    program.log.clear();
    if (!program.vertex || !program.fragment || !program.vertex->compiled || !program.fragment->compiled || !program.vertex->shader
        || !program.fragment->shader) {
        program.log = "The program needs a vertex shader and a fragment shader that compiled.\n";
        return;
    }
    glsl::LinkOptions options;
    options.attribute_locations = program.bound_attributes;
    options.feedback_varyings = program.feedback_varyings;
    options.feedback_separate = program.feedback_mode == GL_SEPARATE_ATTRIBS;
    glsl::Program linked = glsl::link(*program.vertex->shader, *program.fragment->shader, options);
    program.log = linked.log;
    if (!linked.ok)
        return;
    program.info = std::move(linked);
    program.broadcasts = program.fragment->asks_draw_buffers;
    program.linked_feedback_varyings = program.feedback_varyings;
    program.linked_feedback_mode = program.feedback_mode;
    build_program(program);
}

void Context::build_program(Program& program)
{
    glsl::Program const& info = program.info;
    // The page's side: locations, the block's bytes, what each sampler reads.
    program.locations.clear();
    program.first_location.assign(info.uniforms.size(), -1);
    for (std::size_t i = 0; i < info.uniforms.size(); ++i) {
        glsl::Uniform const& uniform = info.uniforms[i];
        if (uniform.block != -1)
            continue;
        program.first_location[i] = static_cast<int>(program.locations.size());
        for (int element = 0; element < std::max(1, uniform.size); ++element)
            program.locations.push_back({ static_cast<int>(i), element });
    }
    program.block.assign(static_cast<std::size_t>(std::max(0, info.default_block_size)), 0);
    program.sampler_units.assign(static_cast<std::size_t>(std::max(0, info.sampler_bindings)), 0);
    program.block_bindings.assign(info.blocks.size(), 0);
    program.attribute_mask = 0;
    program.attribute_base = {};
    program.attribute_type = {};
    for (glsl::Attribute const& attribute : info.attributes) {
        TypeShape const shape = type_shape(attribute.type);
        for (int column = 0; column < shape.columns; ++column) {
            int const location = attribute.location + column;
            if (location < 0 || location >= 16)
                continue;
            program.attribute_mask |= 1u << location;
            program.attribute_base[static_cast<std::size_t>(location)] = static_cast<std::uint8_t>(shape.base);
            program.attribute_type[static_cast<std::size_t>(location)] = attribute.type;
        }
    }
    ++program.block_version;
    ++program.sampler_version;

    // The device's side: the modules and the layouts they are drawn with.
    auto made = std::make_shared<ProgramPipelines>();
    made->gpu = m_gpu;
    DrawingFunctions const& f = m_gpu->vk();
    VkDevice const device = m_gpu->device();
    auto const module = [&](std::vector<std::uint32_t> const& words, VkShaderModule& into) {
        VkShaderModuleCreateInfo const create { st::shader_module_create_info, nullptr, 0, words.size() * sizeof(std::uint32_t), words.data() };
        return !words.empty() && f.create_shader_module(device, &create, nullptr, &into) == success;
    };
    bool ok = module(info.vertex, made->vertex) && module(info.fragment, made->fragment);
    constexpr VkFlags both = shader_stage_vertex | shader_stage_fragment;
    std::vector<VkDescriptorSetLayoutBinding> bindings[3];
    if (info.default_block_size > 0)
        bindings[0].push_back({ 0, descriptor_uniform_buffer_dynamic, 1, both, nullptr });
    if (info.reads_builtins)
        bindings[0].push_back({ 1, descriptor_uniform_buffer_dynamic, 1, both, nullptr });
    for (glsl::Uniform const& uniform : info.uniforms) {
        if (uniform.binding < 0 || !is_sampler(uniform.type))
            continue;
        VkFlags const stages = (uniform.in_vertex ? shader_stage_vertex : 0u) | (uniform.in_fragment ? shader_stage_fragment : 0u);
        for (int element = 0; element < std::max(1, uniform.size); ++element)
            bindings[1].push_back({ static_cast<std::uint32_t>(uniform.binding + element), descriptor_combined_image_sampler, 1,
                stages ? stages : both, nullptr });
    }
    for (glsl::UniformBlock const& block : info.blocks)
        bindings[2].push_back({ static_cast<std::uint32_t>(block.binding), descriptor_uniform_buffer_dynamic, 1, both, nullptr });
    for (int set = 0; ok && set < 3; ++set) {
        VkDescriptorSetLayoutCreateInfo const create { st::descriptor_set_layout_create_info, nullptr, 0,
            static_cast<std::uint32_t>(bindings[set].size()), bindings[set].data() };
        ok = f.create_descriptor_set_layout(device, &create, nullptr, &made->set_layouts[set]) == success;
    }
    if (ok) {
        VkPipelineLayoutCreateInfo const create { st::pipeline_layout_create_info, nullptr, 0, 3, made->set_layouts, 0, nullptr };
        ok = f.create_pipeline_layout(device, &create, nullptr, &made->layout) == success;
    }
    if (!ok) {
        program.log += "The device refused the program's shaders.\n";
        return;
    }
    // Pipelines of the last link may be in commands not yet sent.
    if (program.pipelines)
        keep_other(program.pipelines);
    program.pipelines = std::move(made);
    program.linked = true;
}

void Context::validate_program(Program& program)
{
    program.validated = program.linked;
}

void Context::use_program(std::shared_ptr<Program> program)
{
    if (!usable(program.get(), true, "useProgram"))
        return;
    if (program && !program->linked)
        return error(GL_INVALID_OPERATION, "useProgram: the program has not linked");
    if (m_feedback && m_feedback->active && !m_feedback->paused)
        return error(GL_INVALID_OPERATION, "useProgram: transform feedback is active");
    std::shared_ptr<Program> const before = std::exchange(m_program, std::move(program));
    // A deleted program that was only kept by being in use goes now.
    if (before && before != m_program && before->deleted)
        release_program(*before);
}

Param Context::get_program_parameter(Program& program, GLenum name)
{
    switch (name) {
    case GL_DELETE_STATUS:
        return Param::of_bool(program.deleted);
    case GL_LINK_STATUS:
        return Param::of_bool(program.linked);
    case GL_VALIDATE_STATUS:
        return Param::of_bool(program.validated);
    case GL_ATTACHED_SHADERS:
        return Param::of_int((program.vertex ? 1 : 0) + (program.fragment ? 1 : 0));
    case GL_ACTIVE_ATTRIBUTES:
        return Param::of_int(program.linked ? static_cast<std::int64_t>(program.info.attributes.size()) : 0);
    case GL_ACTIVE_UNIFORMS:
        // gl_DepthRange's three members count where the program reads it.
        return Param::of_int(program.linked ? static_cast<std::int64_t>(program.info.uniforms.size()) + (program.info.reads_builtins ? 3 : 0) : 0);
    default:
        break;
    }
    if (webgl2()) {
        switch (name) {
        case GL_TRANSFORM_FEEDBACK_BUFFER_MODE:
            return Param::of_uint(program.feedback_mode);
        case GL_TRANSFORM_FEEDBACK_VARYINGS:
            return Param::of_int(program.linked ? static_cast<std::int64_t>(program.info.feedback.size()) : 0);
        case GL_ACTIVE_UNIFORM_BLOCKS:
            return Param::of_int(program.linked ? static_cast<std::int64_t>(program.info.blocks.size()) : 0);
        default:
            break;
        }
    }
    error(GL_INVALID_ENUM, "getProgramParameter: not a program parameter");
    return Param::null();
}

int Context::get_attrib_location(Program& program, std::string_view name)
{
    if (!program.linked) {
        error(GL_INVALID_OPERATION, "getAttribLocation: the program has not linked");
        return -1;
    }
    if (reserved_name(name))
        return -1;
    for (glsl::Attribute const& attribute : program.info.attributes) {
        if (attribute.name == name)
            return attribute.location;
    }
    return -1;
}

int Context::get_frag_data_location(Program& program, std::string_view name)
{
    if (!program.linked) {
        error(GL_INVALID_OPERATION, "getFragDataLocation: the program has not linked");
        return -1;
    }
    for (glsl::Output const& output : program.info.outputs) {
        if (output.name == name)
            return output.location;
    }
    return -1;
}

int Context::get_uniform_location(Program& program, std::string_view name)
{
    if (!program.linked) {
        error(GL_INVALID_OPERATION, "getUniformLocation: the program has not linked");
        return -1;
    }
    if (reserved_name(name))
        return -1;
    // "name", "name[0]" and "name[3]" all name an array's uniform; only
    // the last names an element other than the first.
    std::string_view base = name;
    int element = 0;
    bool indexed = false;
    if (!name.empty() && name.back() == ']') {
        std::size_t const open = name.rfind('[');
        if (open == std::string_view::npos || open + 2 > name.size() - 1 + 1 || open + 1 == name.size() - 1)
            return -1;
        std::int64_t value = 0;
        for (std::size_t i = open + 1; i + 1 < name.size(); ++i) {
            if (name[i] < '0' || name[i] > '9')
                return -1;
            value = value * 10 + (name[i] - '0');
            if (value > 1000000)
                return -1;
        }
        base = name.substr(0, open);
        element = static_cast<int>(value);
        indexed = true;
    }
    for (std::size_t i = 0; i < program.info.uniforms.size(); ++i) {
        glsl::Uniform const& uniform = program.info.uniforms[i];
        if (uniform.block != -1)
            continue;
        std::string_view const known = uniform.name;
        bool const array = known.ends_with("[0]");
        std::string_view const known_base = array ? known.substr(0, known.size() - 3) : known;
        if (known_base != base)
            continue;
        if (indexed && !array)
            return -1;
        if (element >= std::max(1, uniform.size))
            return -1;
        return program.first_location[i] + element;
    }
    return -1;
}

bool Context::location_ok(Program* program, std::uint64_t serial, int location, char const* function, bool& silent)
{
    silent = false;
    if (!m_program) {
        error(GL_INVALID_OPERATION, std::string(function) + ": no program is in use");
        return false;
    }
    if (program != m_program.get() || serial != m_program->link_serial) {
        error(GL_INVALID_OPERATION, std::string(function) + ": the location is not of the program in use");
        return false;
    }
    if (location < 0 || static_cast<std::size_t>(location) >= m_program->locations.size()) {
        silent = true;
        return false;
    }
    return true;
}

void Context::uniform(Program* program, std::uint64_t serial, int location, int kind, int components, std::span<std::uint32_t const> values)
{
    bool silent = false;
    if (!location_ok(program, serial, location, "uniform", silent))
        return;
    Program& current = *m_program;
    UniformSlot const slot = current.locations[static_cast<std::size_t>(location)];
    glsl::Uniform const& info = current.info.uniforms[static_cast<std::size_t>(slot.uniform)];
    TypeShape const shape = type_shape(info.type);
    auto const per = static_cast<std::size_t>(components);
    if (values.size() < per || values.size() % per != 0)
        return error(GL_INVALID_VALUE, "uniform: the values are not a whole number of the uniform's type");
    std::size_t const count = values.size() / per;
    bool const sampler = shape.base == 4;
    // A bool takes floats, ints and unsigned; a sampler takes one int;
    // anything else its own kind and size.
    bool const fits = shape.columns == 1 && (sampler ? (kind == 1 && components == 1) : (shape.rows == components && (shape.base == 3 || shape.base == kind)));
    if (!fits)
        return error(GL_INVALID_OPERATION, "uniform: the uniform is not of this type");
    if (count > 1 && info.size <= 1 && !info.name.ends_with("[0]"))
        return error(GL_INVALID_OPERATION, "uniform: more than one value for a uniform that is not an array");
    std::size_t const room = static_cast<std::size_t>(std::max(1, info.size) - slot.element);
    std::size_t const written = std::min(count, room);
    if (sampler) {
        for (std::size_t i = 0; i < written; ++i) {
            auto const unit = static_cast<std::int32_t>(values[i]);
            if (unit < 0 || unit >= m_limits.max_combined_texture_units)
                return error(GL_INVALID_VALUE, "uniform: no such texture unit");
        }
        for (std::size_t i = 0; i < written; ++i) {
            std::size_t const at = static_cast<std::size_t>(info.binding + slot.element) + i;
            if (at < current.sampler_units.size())
                current.sampler_units[at] = static_cast<std::int32_t>(values[i]);
        }
        ++current.sampler_version;
        return;
    }
    std::size_t const stride = info.array_stride > 0 ? static_cast<std::size_t>(info.array_stride) : per * 4;
    for (std::size_t i = 0; i < written; ++i) {
        std::size_t const at = static_cast<std::size_t>(info.offset) + (static_cast<std::size_t>(slot.element) + i) * stride;
        if (info.offset < 0 || at + per * 4 > current.block.size())
            break;
        for (std::size_t c = 0; c < per; ++c) {
            std::uint32_t bits = values[i * per + c];
            if (shape.base == 3) {
                // A bool is kept as an unsigned 0 or 1.
                if (kind == 0) {
                    float number = 0;
                    std::memcpy(&number, &bits, 4);
                    bits = number != 0 ? 1 : 0;
                } else {
                    bits = bits != 0 ? 1 : 0;
                }
            }
            std::memcpy(current.block.data() + at + c * 4, &bits, 4);
        }
    }
    ++current.block_version;
}

void Context::uniform_matrix(Program* program, std::uint64_t serial, int location, int columns, int rows, bool transpose,
    std::span<float const> values)
{
    bool silent = false;
    if (!location_ok(program, serial, location, "uniformMatrix", silent))
        return;
    Program& current = *m_program;
    UniformSlot const slot = current.locations[static_cast<std::size_t>(location)];
    glsl::Uniform const& info = current.info.uniforms[static_cast<std::size_t>(slot.uniform)];
    TypeShape const shape = type_shape(info.type);
    auto const per = static_cast<std::size_t>(columns * rows);
    if (values.size() < per || values.size() % per != 0)
        return error(GL_INVALID_VALUE, "uniformMatrix: the values are not a whole number of matrices");
    if (transpose && !webgl2())
        return error(GL_INVALID_VALUE, "uniformMatrix: transpose is not false");
    if (shape.base != 0 || shape.columns != columns || shape.rows != rows || shape.columns == 1)
        return error(GL_INVALID_OPERATION, "uniformMatrix: the uniform is not a matrix of this size");
    std::size_t const count = values.size() / per;
    if (count > 1 && info.size <= 1 && !info.name.ends_with("[0]"))
        return error(GL_INVALID_OPERATION, "uniformMatrix: more than one matrix for a uniform that is not an array");
    std::size_t const room = static_cast<std::size_t>(std::max(1, info.size) - slot.element);
    std::size_t const column_stride = info.matrix_stride > 0 ? static_cast<std::size_t>(info.matrix_stride) : static_cast<std::size_t>(rows) * 4;
    std::size_t const stride = info.array_stride > 0 ? static_cast<std::size_t>(info.array_stride) : column_stride * static_cast<std::size_t>(columns);
    for (std::size_t i = 0; i < std::min(count, room); ++i) {
        std::size_t const at = static_cast<std::size_t>(info.offset) + (static_cast<std::size_t>(slot.element) + i) * stride;
        if (info.offset < 0 || at + column_stride * static_cast<std::size_t>(columns - 1) + static_cast<std::size_t>(rows) * 4 > current.block.size())
            break;
        for (int c = 0; c < columns; ++c) {
            for (int r = 0; r < rows; ++r) {
                // The page's values are column after column, or row after
                // row when transposed.
                float const value = transpose ? values[i * per + static_cast<std::size_t>(r * columns + c)]
                                              : values[i * per + static_cast<std::size_t>(c * rows + r)];
                std::memcpy(current.block.data() + at + static_cast<std::size_t>(c) * column_stride + static_cast<std::size_t>(r) * 4, &value, 4);
            }
        }
    }
    ++current.block_version;
}

Param Context::get_uniform(Program& program, std::uint64_t serial, int location)
{
    if (!program.linked || serial != program.link_serial || location < 0 || static_cast<std::size_t>(location) >= program.locations.size()) {
        error(GL_INVALID_OPERATION, "getUniform: the location is not of this program");
        return Param::null();
    }
    UniformSlot const slot = program.locations[static_cast<std::size_t>(location)];
    glsl::Uniform const& info = program.info.uniforms[static_cast<std::size_t>(slot.uniform)];
    TypeShape const shape = type_shape(info.type);
    if (shape.base == 4) {
        std::size_t const at = static_cast<std::size_t>(info.binding + slot.element);
        return Param::of_int(at < program.sampler_units.size() ? program.sampler_units[at] : 0);
    }
    std::size_t const column_stride = info.matrix_stride > 0 ? static_cast<std::size_t>(info.matrix_stride) : static_cast<std::size_t>(shape.rows) * 4;
    std::size_t const stride = info.array_stride > 0 ? static_cast<std::size_t>(info.array_stride)
                                                      : column_stride * static_cast<std::size_t>(shape.columns);
    std::size_t const at = static_cast<std::size_t>(std::max(0, info.offset)) + static_cast<std::size_t>(slot.element) * stride;
    std::vector<double> numbers;
    std::vector<bool> booleans;
    for (int c = 0; c < shape.columns; ++c) {
        for (int r = 0; r < shape.rows; ++r) {
            std::size_t const where = at + static_cast<std::size_t>(c) * column_stride + static_cast<std::size_t>(r) * 4;
            std::uint32_t bits = 0;
            if (where + 4 <= program.block.size())
                std::memcpy(&bits, program.block.data() + where, 4);
            if (shape.base == 0) {
                float value = 0;
                std::memcpy(&value, &bits, 4);
                numbers.push_back(static_cast<double>(value));
            } else if (shape.base == 1) {
                numbers.push_back(static_cast<std::int32_t>(bits));
            } else if (shape.base == 2) {
                numbers.push_back(bits);
            } else {
                booleans.push_back(bits != 0);
            }
        }
    }
    bool const single = shape.rows == 1 && shape.columns == 1;
    switch (shape.base) {
    case 0:
        return single ? Param::of_float(numbers[0]) : Param::of_floats(std::move(numbers));
    case 1:
        return single ? Param::of_int(static_cast<std::int64_t>(numbers[0])) : Param::of_ints(std::move(numbers));
    case 2:
        return single ? Param::of_uint(static_cast<std::uint64_t>(numbers[0])) : Param::of_uints(std::move(numbers));
    default:
        return single ? Param::of_bool(booleans[0]) : Param::of_bools(std::move(booleans));
    }
}

Param Context::get_active_uniforms(Program& program, std::span<std::uint32_t const> indices, GLenum name)
{
    switch (name) {
    case GL_UNIFORM_TYPE:
    case GL_UNIFORM_SIZE:
    case GL_UNIFORM_BLOCK_INDEX:
    case GL_UNIFORM_OFFSET:
    case GL_UNIFORM_ARRAY_STRIDE:
    case GL_UNIFORM_MATRIX_STRIDE:
    case GL_UNIFORM_IS_ROW_MAJOR:
        break;
    default:
        error(GL_INVALID_ENUM, "getActiveUniforms: not a uniform parameter");
        return Param::null();
    }
    std::size_t const count = program.linked ? program.info.uniforms.size() : 0;
    for (std::uint32_t const index : indices) {
        if (index >= count) {
            error(GL_INVALID_VALUE, "getActiveUniforms: no such uniform");
            return Param::null();
        }
    }
    std::vector<double> numbers;
    std::vector<bool> booleans;
    for (std::uint32_t const index : indices) {
        glsl::Uniform const& uniform = program.info.uniforms[index];
        bool const in_block = uniform.block != -1;
        switch (name) {
        case GL_UNIFORM_TYPE:
            numbers.push_back(uniform.type);
            break;
        case GL_UNIFORM_SIZE:
            numbers.push_back(uniform.size);
            break;
        case GL_UNIFORM_BLOCK_INDEX:
            numbers.push_back(uniform.block);
            break;
        case GL_UNIFORM_OFFSET:
            numbers.push_back(in_block ? uniform.offset : -1);
            break;
        case GL_UNIFORM_ARRAY_STRIDE:
            numbers.push_back(in_block ? uniform.array_stride : -1);
            break;
        case GL_UNIFORM_MATRIX_STRIDE:
            numbers.push_back(in_block ? uniform.matrix_stride : -1);
            break;
        default:
            booleans.push_back(uniform.row_major);
            break;
        }
    }
    if (name == GL_UNIFORM_IS_ROW_MAJOR)
        return Param::of_bools(std::move(booleans));
    return Param::of_numbers(std::move(numbers));
}

std::uint32_t Context::get_uniform_block_index(Program& program, std::string_view name)
{
    if (!program.linked) {
        error(GL_INVALID_OPERATION, "getUniformBlockIndex: the program has not linked");
        return GL_INVALID_INDEX;
    }
    for (std::size_t i = 0; i < program.info.blocks.size(); ++i) {
        if (program.info.blocks[i].name == name)
            return static_cast<std::uint32_t>(i);
    }
    return GL_INVALID_INDEX;
}

Param Context::get_active_uniform_block_parameter(Program& program, std::uint32_t index, GLenum name)
{
    if (!program.linked) {
        error(GL_INVALID_OPERATION, "getActiveUniformBlockParameter: the program has not linked");
        return Param::null();
    }
    if (index >= program.info.blocks.size()) {
        error(GL_INVALID_VALUE, "getActiveUniformBlockParameter: no such uniform block");
        return Param::null();
    }
    glsl::UniformBlock const& block = program.info.blocks[index];
    switch (name) {
    case GL_UNIFORM_BLOCK_BINDING:
        return Param::of_uint(static_cast<std::uint64_t>(program.block_bindings[index]));
    case GL_UNIFORM_BLOCK_DATA_SIZE:
        return Param::of_uint(static_cast<std::uint64_t>(block.size));
    case GL_UNIFORM_BLOCK_ACTIVE_UNIFORMS:
        return Param::of_uint(block.uniforms.size());
    case GL_UNIFORM_BLOCK_ACTIVE_UNIFORM_INDICES: {
        std::vector<double> indices(block.uniforms.begin(), block.uniforms.end());
        return Param::of_uints(std::move(indices));
    }
    case GL_UNIFORM_BLOCK_REFERENCED_BY_VERTEX_SHADER:
        return Param::of_bool(block.in_vertex);
    case GL_UNIFORM_BLOCK_REFERENCED_BY_FRAGMENT_SHADER:
        return Param::of_bool(block.in_fragment);
    default:
        error(GL_INVALID_ENUM, "getActiveUniformBlockParameter: not a uniform block parameter");
        return Param::null();
    }
}

std::optional<std::string> Context::get_active_uniform_block_name(Program& program, std::uint32_t index)
{
    if (!program.linked) {
        error(GL_INVALID_OPERATION, "getActiveUniformBlockName: the program has not linked");
        return std::nullopt;
    }
    if (index >= program.info.blocks.size()) {
        error(GL_INVALID_VALUE, "getActiveUniformBlockName: no such uniform block");
        return std::nullopt;
    }
    return program.info.blocks[index].name;
}

void Context::uniform_block_binding(Program& program, std::uint32_t index, std::uint32_t binding)
{
    if (binding >= static_cast<std::uint32_t>(m_limits.max_uniform_buffer_bindings))
        return error(GL_INVALID_VALUE, "uniformBlockBinding: no such binding point");
    if (!program.linked || index >= program.info.blocks.size())
        return error(GL_INVALID_VALUE, "uniformBlockBinding: no such uniform block");
    program.block_bindings[index] = static_cast<int>(binding);
}

}
