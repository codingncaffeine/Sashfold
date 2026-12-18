#include "gpu/glsl/Parser.h"

#include <algorithm>
#include <unordered_set>

namespace sashfold::gpu::glsl {

namespace {

using Words100 = std::unordered_set<std::string_view>;

// Every word GLSL ES 1.00 keeps for itself: its keywords and the ones
// reserved for later.
Words100 const& reserved_100()
{
    static Words100 const words {
        "attribute", "const", "uniform", "varying", "break", "continue", "do", "for", "while", "if", "else", "in", "out", "inout",
        "float", "int", "void", "bool", "true", "false", "lowp", "mediump", "highp", "precision", "invariant", "discard", "return",
        "mat2", "mat3", "mat4", "vec2", "vec3", "vec4", "ivec2", "ivec3", "ivec4", "bvec2", "bvec3", "bvec4", "sampler2D",
        "samplerCube", "struct", "asm", "class", "union", "enum", "typedef", "template", "this", "packed", "goto", "switch",
        "default", "inline", "noinline", "volatile", "public", "static", "extern", "external", "interface", "flat", "long", "short",
        "double", "half", "fixed", "unsigned", "superp", "input", "output", "hvec2", "hvec3", "hvec4", "dvec2", "dvec3", "dvec4",
        "fvec2", "fvec3", "fvec4", "sampler1D", "sampler3D", "sampler1DShadow", "sampler2DShadow", "sampler2DRect",
        "sampler3DRect", "sampler2DRectShadow", "sizeof", "cast", "namespace", "using"
    };
    return words;
}

Words100 const& reserved_300()
{
    static Words100 const words {
        "const", "uniform", "layout", "centroid", "flat", "smooth", "break", "continue", "do", "for", "while", "switch", "case",
        "default", "if", "else", "in", "out", "inout", "float", "int", "void", "bool", "true", "false", "invariant", "discard",
        "return", "mat2", "mat3", "mat4", "mat2x2", "mat2x3", "mat2x4", "mat3x2", "mat3x3", "mat3x4", "mat4x2", "mat4x3", "mat4x4",
        "vec2", "vec3", "vec4", "ivec2", "ivec3", "ivec4", "bvec2", "bvec3", "bvec4", "uint", "uvec2", "uvec3", "uvec4", "lowp",
        "mediump", "highp", "precision", "sampler2D", "sampler3D", "samplerCube", "sampler2DShadow", "samplerCubeShadow",
        "sampler2DArray", "sampler2DArrayShadow", "isampler2D", "isampler3D", "isamplerCube", "isampler2DArray", "usampler2D",
        "usampler3D", "usamplerCube", "usampler2DArray", "struct", "attribute", "varying", "coherent", "volatile", "restrict",
        "readonly", "writeonly", "resource", "atomic_uint", "noperspective", "patch", "sample", "subroutine", "common", "partition",
        "active", "asm", "class", "union", "enum", "typedef", "template", "this", "packed", "goto", "inline", "noinline", "public",
        "static", "extern", "external", "interface", "long", "short", "double", "half", "fixed", "unsigned", "superp", "input",
        "output", "hvec2", "hvec3", "hvec4", "dvec2", "dvec3", "dvec4", "fvec2", "fvec3", "fvec4", "sampler3DRect", "filter",
        "image1D", "image2D", "image3D", "imageCube", "iimage1D", "iimage2D", "iimage3D", "iimageCube", "uimage1D", "uimage2D",
        "uimage3D", "uimageCube", "image1DArray", "image2DArray", "iimage1DArray", "iimage2DArray", "uimage1DArray",
        "uimage2DArray", "image1DShadow", "image2DShadow", "image1DArrayShadow", "image2DArrayShadow", "imageBuffer", "iimageBuffer", "uimageBuffer", "sampler1D", "sampler1DShadow", "sampler1DArray",
        "sampler1DArrayShadow", "isampler1D", "isampler1DArray", "usampler1D", "usampler1DArray", "sampler2DRect",
        "sampler2DRectShadow", "isampler2DRect", "usampler2DRect", "samplerBuffer", "isamplerBuffer", "usamplerBuffer",
        "sampler2DMS", "isampler2DMS", "usampler2DMS", "sampler2DMSArray", "isampler2DMSArray", "usampler2DMSArray", "sizeof",
        "cast", "namespace", "using"
    };
    return words;
}

struct SamplerName {
    std::string_view name;
    SamplerKind kind;
    bool in_100;
};

constexpr SamplerName sampler_names[] = {
    { "sampler2D", SamplerKind::Float2D, true },
    { "samplerCube", SamplerKind::FloatCube, true },
    { "sampler3D", SamplerKind::Float3D, false },
    { "sampler2DArray", SamplerKind::Float2DArray, false },
    { "sampler2DShadow", SamplerKind::Shadow2D, false },
    { "samplerCubeShadow", SamplerKind::ShadowCube, false },
    { "sampler2DArrayShadow", SamplerKind::Shadow2DArray, false },
    { "isampler2D", SamplerKind::Int2D, false },
    { "isampler3D", SamplerKind::Int3D, false },
    { "isamplerCube", SamplerKind::IntCube, false },
    { "isampler2DArray", SamplerKind::Int2DArray, false },
    { "usampler2D", SamplerKind::UInt2D, false },
    { "usampler3D", SamplerKind::UInt3D, false },
    { "usamplerCube", SamplerKind::UIntCube, false },
    { "usampler2DArray", SamplerKind::UInt2DArray, false },
};

// What WebGL lets a GLSL ES 1.00 global be set from when it is not a
// constant expression: constants, uniforms, other globals and the built-in
// functions that are not texture reads, none of them assigned to.
bool allowed_in_global(Expr const* expr)
{
    switch (expr->kind) {
    case ExprKind::Variable:
        if (expr->variable->storage != Storage::Constant && expr->variable->storage != Storage::Global && expr->variable->storage != Storage::Uniform)
            return false;
        break;
    case ExprKind::Assign:
    case ExprKind::Call:
        return false;
    case ExprKind::Unary:
        if (expr->op == Operator::PreIncrement || expr->op == Operator::PreDecrement || expr->op == Operator::PostIncrement || expr->op == Operator::PostDecrement)
            return false;
        break;
    case ExprKind::Builtin:
        if (expr->builtin->op == BuiltinOp::Texture || expr->builtin->op == BuiltinOp::TexelFetch || expr->builtin->op == BuiltinOp::TextureSize)
            return false;
        break;
    default:
        break;
    }
    return std::all_of(expr->args.begin(), expr->args.end(), [](Expr const* arg) { return allowed_in_global(arg); });
}

bool precision_word(std::string_view word, Precision& precision)
{
    if (word == "lowp")
        precision = Precision::Low;
    else if (word == "mediump")
        precision = Precision::Medium;
    else if (word == "highp")
        precision = Precision::High;
    else
        return false;
    return true;
}

}

Parser::Parser(ShaderData& shader, Preprocessed const& source, Log& log)
    : m_shader(shader)
    , m_source(source)
    , m_log(log)
    , m_tokens(source.tokens)
{
    m_version = source.version;
    m_shader.m_version = m_version;
    m_shader.invariant_all = source.invariant_all;
    m_webgl1 = shader.options.language == Language::WebGL1;
    m_scopes.emplace_back();
    Defaults defaults;
    if (shader.m_stage == Stage::Vertex) {
        defaults.of_float = Precision::High;
        defaults.of_int = Precision::High;
    } else {
        defaults.of_int = Precision::Medium;
    }
    defaults.of_sampler[static_cast<std::size_t>(SamplerKind::Float2D)] = Precision::Low;
    defaults.of_sampler[static_cast<std::size_t>(SamplerKind::FloatCube)] = Precision::Low;
    m_defaults.push_back(defaults);
}

void Parser::error(int line, std::string_view what)
{
    if (m_fatal)
        return;
    m_log.error(line, what);
    if (m_log.full()) {
        m_fatal = true;
        m_at = m_tokens.size() - 1;
    }
}

void Parser::fatal(int line, std::string_view what)
{
    if (m_fatal)
        return;
    m_log.error(line, what);
    m_fatal = true;
    m_at = m_tokens.size() - 1;
}

bool Parser::expect(Punct punct, char const* what)
{
    if (accept(punct))
        return true;
    std::string message = "expected ";
    message += what;
    if (!at_end()) {
        message += " before '";
        message += peek().text;
        message += "'";
    }
    error(peek().line, message);
    return false;
}

void Parser::recover()
{
    int braces = 0;
    while (!at_end()) {
        if (at(Punct::Semicolon) && braces == 0) {
            next();
            return;
        }
        if (at(Punct::LeftBrace)) {
            ++braces;
        } else if (at(Punct::RightBrace)) {
            if (braces == 0)
                return;
            if (--braces == 0) {
                next();
                return;
            }
        }
        next();
    }
}

bool Parser::enter(int line)
{
    if (++m_depth > deepest_nesting) {
        fatal(line, "the shader is nested too deep");
        return false;
    }
    return true;
}

void Parser::push_scope()
{
    m_scopes.emplace_back();
    m_defaults.push_back(m_defaults.back());
}

void Parser::pop_scope()
{
    m_scopes.pop_back();
    m_defaults.pop_back();
}

Symbol* Parser::find(std::string_view name)
{
    std::string const key(name);
    for (std::size_t i = m_scopes.size(); i-- > 0;) {
        auto const found = m_scopes[i].find(key);
        if (found != m_scopes[i].end())
            return &found->second;
    }
    return nullptr;
}

Symbol* Parser::find_here(std::string_view name)
{
    auto const found = m_scopes.back().find(std::string(name));
    return found != m_scopes.back().end() ? &found->second : nullptr;
}

bool Parser::is_reserved_word(std::string_view word) const
{
    Words100 const& words = m_version >= 300 ? reserved_300() : reserved_100();
    return words.find(word) != words.end();
}

bool Parser::basic_type(std::string_view word, Type& type) const
{
    if (word.size() < 3)
        return false;
    bool const es3 = m_version >= 300;
    if (word == "void") {
        type = scalar_type(Base::Void);
        return true;
    }
    if (word == "float") {
        type = scalar_type(Base::Float);
        return true;
    }
    if (word == "int") {
        type = scalar_type(Base::Int);
        return true;
    }
    if (word == "bool") {
        type = scalar_type(Base::Bool);
        return true;
    }
    if (word == "uint" && es3) {
        type = scalar_type(Base::UInt);
        return true;
    }
    auto const digit = [](char c) { return c >= '2' && c <= '4'; };
    if (word.size() == 4 && word.starts_with("vec") && digit(word[3])) {
        type = vector_type(Base::Float, word[3] - '0');
        return true;
    }
    if (word.size() == 5 && word.substr(1, 3) == "vec" && digit(word[4])) {
        Base base = Base::Void;
        if (word[0] == 'i')
            base = Base::Int;
        else if (word[0] == 'b')
            base = Base::Bool;
        else if (word[0] == 'u' && es3)
            base = Base::UInt;
        if (base == Base::Void)
            return false;
        type = vector_type(base, word[4] - '0');
        return true;
    }
    if (word.size() == 4 && word.starts_with("mat") && digit(word[3])) {
        type = matrix_type(word[3] - '0', word[3] - '0');
        return true;
    }
    if (es3 && word.size() == 6 && word.starts_with("mat") && digit(word[3]) && word[4] == 'x' && digit(word[5])) {
        type = matrix_type(word[3] - '0', word[5] - '0');
        return true;
    }
    for (SamplerName const& entry : sampler_names) {
        if (entry.name == word && (es3 || entry.in_100)) {
            type = sampler_type(entry.kind);
            return true;
        }
    }
    return false;
}

bool Parser::is_type_name(Token const& token)
{
    if (token.kind != TokenKind::Identifier)
        return false;
    Type type;
    if (basic_type(token.text, type))
        return true;
    Symbol const* symbol = find(token.text);
    return symbol && symbol->structure;
}

bool Parser::at_type()
{
    Token const& token = peek();
    if (token.kind != TokenKind::Identifier)
        return false;
    Precision precision;
    return token.text == "struct" || precision_word(token.text, precision) || is_type_name(token);
}

bool Parser::at_declaration()
{
    Token const& token = peek();
    if (token.kind != TokenKind::Identifier)
        return false;
    static Words100 const starters { "const", "struct", "lowp", "mediump", "highp", "invariant", "uniform", "attribute", "varying", "in", "out", "inout", "centroid", "flat", "smooth", "layout" };
    if (starters.find(token.text) != starters.end()) {
        if (m_version < 300 && (token.text == "centroid" || token.text == "flat" || token.text == "smooth" || token.text == "layout"))
            return false;
        return true;
    }
    if (!is_type_name(token))
        return false;
    // A type's name begins a declaration unless it is being called as a
    // constructor, with or without an array's brackets before the call.
    std::size_t ahead = 1;
    if (peek(ahead).is(Punct::LeftBracket)) {
        int open = 0;
        for (; peek(ahead).kind != TokenKind::End; ++ahead) {
            if (peek(ahead).is(Punct::LeftBracket))
                ++open;
            else if (peek(ahead).is(Punct::RightBracket) && --open == 0) {
                ++ahead;
                break;
            }
        }
    }
    return !peek(ahead).is(Punct::LeftParen);
}

bool Parser::check_name(Token const& token, char const* what)
{
    std::string_view const name = token.text;
    std::string message;
    if (is_reserved_word(name))
        message = "is a word the language keeps for itself";
    else if (name.starts_with("gl_"))
        message = "begins with gl_, which only the language's own names do";
    else if (name.starts_with("webgl_") || name.starts_with("_webgl_"))
        message = "begins with a prefix WebGL keeps for itself";
    // Two underscores in a row are the language's to use later; WebGL takes
    // such a name all the same.
    if (message.empty() && name.find("__") != std::string_view::npos)
        m_log.warning(token.line, std::string(what) + " '" + std::string(name) + "' has two underscores in a row, which the language keeps for itself");
    if (message.empty())
        return true;
    error(token.line, std::string(what) + " '" + std::string(name) + "' " + message);
    return false;
}

Variable* Parser::new_variable(std::string_view name, Type const& type, Storage storage, int line)
{
    Variable& variable = m_shader.variables.emplace_back();
    variable.name = std::string(name);
    variable.type = type;
    variable.storage = storage;
    variable.line = line;
    variable.index = static_cast<int>(m_shader.variables.size()) - 1;
    return &variable;
}

bool Parser::declare(Variable* variable)
{
    if (find_here(variable->name)) {
        error(variable->line, "'" + variable->name + "' is declared twice");
        return false;
    }
    m_scopes.back()[variable->name].variable = variable;
    return true;
}

Variable* Parser::builtin_variable(std::string_view name, int line)
{
    bool const vertex = m_shader.m_stage == Stage::Vertex;
    bool const es3 = m_version >= 300;
    BuiltinVariable which = BuiltinVariable::None;
    Type type;
    bool read_only = true;
    Extensions const& extensions = m_shader.options.extensions;
    if (name == "gl_Position" && vertex) {
        which = BuiltinVariable::Position;
        type = vector_type(Base::Float, 4);
        type.precision = Precision::High;
        read_only = false;
    } else if (name == "gl_PointSize" && vertex) {
        which = BuiltinVariable::PointSize;
        type = scalar_type(Base::Float);
        type.precision = Precision::Medium;
        read_only = false;
    } else if (name == "gl_VertexID" && vertex && es3) {
        which = BuiltinVariable::VertexId;
        type = scalar_type(Base::Int);
        type.precision = Precision::High;
    } else if (name == "gl_InstanceID" && vertex && es3) {
        which = BuiltinVariable::InstanceId;
        type = scalar_type(Base::Int);
        type.precision = Precision::High;
    } else if (name == "gl_FragCoord" && !vertex) {
        which = BuiltinVariable::FragCoord;
        type = vector_type(Base::Float, 4);
        type.precision = Precision::Medium;
    } else if (name == "gl_FrontFacing" && !vertex) {
        which = BuiltinVariable::FrontFacing;
        type = scalar_type(Base::Bool);
    } else if (name == "gl_PointCoord" && !vertex) {
        which = BuiltinVariable::PointCoord;
        type = vector_type(Base::Float, 2);
        type.precision = Precision::Medium;
    } else if (name == "gl_FragColor" && !vertex && !es3) {
        which = BuiltinVariable::FragColor;
        type = vector_type(Base::Float, 4);
        type.precision = Precision::Medium;
        read_only = false;
    } else if (name == "gl_FragData" && !vertex && !es3) {
        which = BuiltinVariable::FragData;
        type = vector_type(Base::Float, 4);
        type.precision = Precision::Medium;
        type.array = (!m_webgl1 || m_source.draw_buffers) ? std::max(1, m_shader.options.limits.max_draw_buffers) : 1;
        read_only = false;
    } else if (!vertex && ((name == "gl_FragDepth" && es3) || (name == "gl_FragDepthEXT" && !es3 && extensions.frag_depth && m_source.frag_depth))) {
        which = BuiltinVariable::FragDepth;
        type = scalar_type(Base::Float);
        type.precision = Precision::High;
        read_only = false;
    } else if (name == "gl_DepthRange") {
        which = BuiltinVariable::DepthRange;
        if (!m_depth_range) {
            Structure& structure = m_shader.structures.emplace_back();
            structure.name = "gl_DepthRangeParameters";
            Type field = scalar_type(Base::Float);
            field.precision = Precision::High;
            structure.fields = { { "near", field, false }, { "far", field, false }, { "diff", field, false } };
            m_depth_range = &structure;
        }
        type.base = Base::Struct;
        type.structure = m_depth_range;
    } else {
        return nullptr;
    }
    if (Variable* known = m_shader.builtin(which))
        return known;
    Variable* variable = new_variable(name, type, Storage::Builtin, line);
    variable->builtin = which;
    variable->read_only = read_only;
    variable->invariant = m_shader.invariant_all && (which == BuiltinVariable::Position || which == BuiltinVariable::PointSize);
    m_shader.builtins.push_back(variable);
    return variable;
}

Expr* Parser::builtin_constant(std::string_view name, int line)
{
    Limits const& limits = m_shader.options.limits;
    bool const es3 = m_version >= 300;
    int value = 0;
    if (name == "gl_MaxVertexAttribs")
        value = limits.max_vertex_attribs;
    else if (name == "gl_MaxVertexUniformVectors")
        value = limits.max_vertex_uniform_vectors;
    else if (name == "gl_MaxVaryingVectors")
        value = limits.max_varying_vectors;
    else if (name == "gl_MaxVertexTextureImageUnits")
        value = limits.max_vertex_texture_image_units;
    else if (name == "gl_MaxCombinedTextureImageUnits")
        value = limits.max_combined_texture_image_units;
    else if (name == "gl_MaxTextureImageUnits")
        value = limits.max_texture_image_units;
    else if (name == "gl_MaxFragmentUniformVectors")
        value = limits.max_fragment_uniform_vectors;
    else if (name == "gl_MaxDrawBuffers")
        value = (!m_webgl1 || m_source.draw_buffers) ? limits.max_draw_buffers : 1;
    else if (name == "gl_MaxVertexOutputVectors" && es3)
        value = limits.max_vertex_output_vectors;
    else if (name == "gl_MaxFragmentInputVectors" && es3)
        value = limits.max_fragment_input_vectors;
    else if (name == "gl_MinProgramTexelOffset" && es3)
        value = limits.min_program_texel_offset;
    else if (name == "gl_MaxProgramTexelOffset" && es3)
        value = limits.max_program_texel_offset;
    else
        return nullptr;
    return constant_int(value, line);
}

void Parser::run()
{
    while (!at_end() && !m_fatal) {
        std::size_t const before = m_at;
        parse_external();
        if (m_at == before)
            next();
    }
    if (m_fatal)
        return;
    // A fragment shader with more than one output says where each goes.
    std::vector<Variable*> outputs;
    for (Variable* variable : m_shader.globals) {
        if (variable->storage == Storage::FragmentOut)
            outputs.push_back(variable);
    }
    std::vector<bool> taken(static_cast<std::size_t>(std::max(1, m_shader.options.limits.max_draw_buffers)), false);
    for (Variable* variable : outputs) {
        if (variable->location < 0) {
            if (outputs.size() > 1) {
                error(variable->line, "with more than one output, each says its location");
                break;
            }
            continue;
        }
        int const count = variable->type.array > 0 ? variable->type.array : 1;
        for (int i = 0; i < count; ++i) {
            std::size_t const at_location = static_cast<std::size_t>(variable->location + i);
            if (at_location >= taken.size()) {
                error(variable->line, "an output's location is past the last draw buffer");
                break;
            }
            if (taken[at_location]) {
                error(variable->line, "two outputs have the same location");
                break;
            }
            taken[at_location] = true;
        }
    }
    if (m_frag_color_written && m_frag_data_written)
        error(m_tokens.back().line, "gl_FragColor and gl_FragData are not both written");
    if (!m_shader.main && m_log.errors() == 0)
        error(m_tokens.back().line, "the shader has no main function");
}

bool Parser::parse_layout(Qualifiers& qualifiers)
{
    int const line = peek().line;
    if (!expect(Punct::LeftParen, "'(' after layout"))
        return false;
    while (true) {
        Token const& name = peek();
        if (name.kind != TokenKind::Identifier) {
            error(name.line, "expected a layout qualifier's name");
            return false;
        }
        next();
        qualifiers.has_layout = true;
        if (name.text == "location") {
            if (!expect(Punct::Equal, "'=' after location"))
                return false;
            // The language takes a plain number here and nothing else.
            Token const& number = peek();
            std::uint32_t value = 0;
            bool is_unsigned = false;
            if (number.kind != TokenKind::Number || !parse_integer(number.text, value, is_unsigned) || value > 0x7fffffffu) {
                error(number.line, "a location is a whole number");
                return false;
            }
            next();
            qualifiers.location = static_cast<int>(value);
        } else if (name.text == "shared" || name.text == "packed" || name.text == "std140") {
            qualifiers.has_block_layout = true;
            qualifiers.block_layout = name.text == "shared" ? BlockLayout::Shared : name.text == "packed" ? BlockLayout::Packed
                                                                                                         : BlockLayout::Std140;
        } else if (name.text == "row_major") {
            qualifiers.matrix_order = 1;
        } else if (name.text == "column_major") {
            qualifiers.matrix_order = 0;
        } else {
            error(name.line, "'" + std::string(name.text) + "' is not a layout qualifier");
            return false;
        }
        if (accept(Punct::Comma))
            continue;
        break;
    }
    (void)line;
    return expect(Punct::RightParen, "')' after the layout qualifiers");
}

bool Parser::parse_qualifiers(Qualifiers& qualifiers)
{
    qualifiers.line = peek().line;
    bool const es3 = m_version >= 300;
    while (peek().kind == TokenKind::Identifier) {
        std::string_view const word = peek().text;
        int const line = peek().line;
        Qualifiers::Storage storage = Qualifiers::Storage::None;
        if (word == "invariant") {
            if (qualifiers.invariant || qualifiers.any()) {
                error(line, "invariant comes first and once");
                return false;
            }
            qualifiers.invariant = true;
        } else if (es3 && (word == "flat" || word == "smooth")) {
            if (qualifiers.flat || qualifiers.smooth || qualifiers.storage != Qualifiers::Storage::None || qualifiers.centroid) {
                error(line, "an interpolation qualifier comes once, before the storage qualifier");
                return false;
            }
            (word == "flat" ? qualifiers.flat : qualifiers.smooth) = true;
        } else if (es3 && word == "centroid") {
            if (qualifiers.centroid || qualifiers.storage != Qualifiers::Storage::None) {
                error(line, "centroid comes once, before in or out");
                return false;
            }
            qualifiers.centroid = true;
        } else if (es3 && word == "layout") {
            next();
            if (qualifiers.storage != Qualifiers::Storage::None) {
                error(line, "layout comes before the storage qualifier");
                return false;
            }
            if (!parse_layout(qualifiers))
                return false;
            continue;
        } else if (word == "const") {
            storage = Qualifiers::Storage::Const;
        } else if (word == "attribute" && !es3) {
            storage = Qualifiers::Storage::Attribute;
        } else if (word == "varying" && !es3) {
            storage = Qualifiers::Storage::Varying;
        } else if (word == "uniform") {
            storage = Qualifiers::Storage::Uniform;
        } else if (word == "in") {
            storage = Qualifiers::Storage::In;
        } else if (word == "out") {
            storage = Qualifiers::Storage::Out;
        } else if (word == "inout") {
            storage = Qualifiers::Storage::InOut;
        } else {
            break;
        }
        if (storage != Qualifiers::Storage::None) {
            if (qualifiers.storage != Qualifiers::Storage::None) {
                error(line, "a declaration has one storage qualifier");
                return false;
            }
            qualifiers.storage = storage;
        }
        next();
    }
    return true;
}

bool Parser::apply_precision(Type& type, int line, bool explicit_given)
{
    bool const takes = type.base == Base::Float || type.base == Base::Int || type.base == Base::UInt || type.base == Base::Sampler;
    if (explicit_given) {
        if (!takes) {
            error(line, "a precision qualifier goes with float, int and sampler types only");
            return false;
        }
        return true;
    }
    if (!takes)
        return true;
    Defaults const& defaults = m_defaults.back();
    if (type.base == Base::Float)
        type.precision = defaults.of_float;
    else if (type.base == Base::Sampler)
        type.precision = defaults.of_sampler[static_cast<std::size_t>(type.sampler)];
    else
        type.precision = defaults.of_int;
    if (type.precision == Precision::None) {
        error(line, "no precision is given for " + type_name(type.element()) + " and there is no default");
        return false;
    }
    return true;
}

bool Parser::parse_array_size(int& size, bool allow_unsized)
{
    int const line = peek().line;
    if (!expect(Punct::LeftBracket, "'['"))
        return false;
    if (at(Punct::RightBracket)) {
        next();
        if (!allow_unsized) {
            error(line, "an array's size is missing");
            return false;
        }
        size = -1;
        return true;
    }
    Expr* expr = parse_expression();
    if (!expect(Punct::RightBracket, "']'"))
        return false;
    if (is_bad(expr))
        return false;
    std::int64_t value = 0;
    if (!constant_integer(expr, value)) {
        error(line, "an array's size is a constant whole number");
        return false;
    }
    if (value <= 0) {
        error(line, "an array's size is more than zero");
        return false;
    }
    if (value > 0x7fffffff) {
        error(line, "an array is too large");
        return false;
    }
    size = static_cast<int>(value);
    return true;
}

bool Parser::parse_type(Type& type, bool& defined_structure)
{
    defined_structure = false;
    Precision precision = Precision::None;
    int const line = peek().line;
    bool explicit_precision = false;
    if (peek().kind == TokenKind::Identifier && precision_word(peek().text, precision)) {
        explicit_precision = true;
        next();
    }
    Token const& token = peek();
    if (token.kind != TokenKind::Identifier) {
        error(token.line, at_end() ? "expected a type at the end of the source" : "expected a type before '" + std::string(token.text) + "'");
        return false;
    }
    if (token.text == "struct") {
        next();
        Structure* structure = parse_structure();
        if (!structure)
            return false;
        type = Type {};
        type.base = Base::Struct;
        type.structure = structure;
        defined_structure = true;
    } else if (basic_type(token.text, type)) {
        next();
    } else {
        Symbol const* symbol = find(token.text);
        if (!symbol || !symbol->structure) {
            error(token.line, "'" + std::string(token.text) + "' is not a type");
            return false;
        }
        next();
        type = Type {};
        type.base = Base::Struct;
        type.structure = symbol->structure;
    }
    type.precision = precision;
    if (!apply_precision(type, line, explicit_precision))
        return false;
    if (at(Punct::LeftBracket) && m_version >= 300) {
        int size = 0;
        if (!parse_array_size(size, true))
            return false;
        type.array = size;
    }
    return true;
}

Structure* Parser::parse_structure()
{
    int const line = peek().line;
    if (!enter(line)) {
        leave();
        return nullptr;
    }
    std::string name;
    if (peek().kind == TokenKind::Identifier && !at(Punct::LeftBrace)) {
        Token const& token = next();
        if (!check_name(token, "the structure")) {
            leave();
            return nullptr;
        }
        name = std::string(token.text);
    }
    if (!expect(Punct::LeftBrace, "'{' after struct")) {
        leave();
        return nullptr;
    }
    Structure structure;
    structure.name = name;
    bool good = true;
    while (!at(Punct::RightBrace) && !at_end() && good) {
        Qualifiers qualifiers;
        if (!parse_qualifiers(qualifiers)) {
            good = false;
            break;
        }
        if (qualifiers.any()) {
            error(qualifiers.line, "a structure's member takes no qualifier but a precision");
            good = false;
            break;
        }
        if (at_word("struct")) {
            error(peek().line, "a structure is not defined inside another");
            good = false;
            break;
        }
        Type type;
        bool defined = false;
        if (!parse_type(type, defined)) {
            good = false;
            break;
        }
        if (type.is_void()) {
            error(peek().line, "a structure's member is not void");
            good = false;
            break;
        }
        while (good) {
            Token const& member = peek();
            if (member.kind != TokenKind::Identifier) {
                error(member.line, "expected a member's name");
                good = false;
                break;
            }
            next();
            if (!check_name(member, "the member")) {
                good = false;
                break;
            }
            Field field;
            field.name = std::string(member.text);
            field.type = type;
            if (at(Punct::LeftBracket)) {
                if (type.array != 0) {
                    error(member.line, "there are no arrays of arrays");
                    good = false;
                    break;
                }
                int size = 0;
                if (!parse_array_size(size, false)) {
                    good = false;
                    break;
                }
                field.type.array = size;
            }
            if (field.type.array < 0) {
                error(member.line, "an array's size is missing");
                good = false;
                break;
            }
            for (Field const& other : structure.fields) {
                if (other.name == field.name) {
                    error(member.line, "the member '" + field.name + "' is declared twice");
                    good = false;
                }
            }
            if (at(Punct::Equal)) {
                error(member.line, "a structure's member has no initializer");
                good = false;
            }
            structure.fields.push_back(std::move(field));
            if (!accept(Punct::Comma))
                break;
        }
        if (good && !expect(Punct::Semicolon, "';' after a member"))
            good = false;
    }
    leave();
    if (!good)
        return nullptr;
    if (!expect(Punct::RightBrace, "'}' at the end of the structure"))
        return nullptr;
    if (structure.fields.empty()) {
        error(line, "a structure has at least one member");
        return nullptr;
    }
    for (Field const& field : structure.fields) {
        Type const& type = field.type;
        if (type.is_array())
            structure.has_array = true;
        if (type.base == Base::Struct) {
            structure.has_structure = true;
            structure.nesting = std::max(structure.nesting, type.structure->nesting + 1);
            structure.has_sampler = structure.has_sampler || type.structure->has_sampler;
            structure.has_array = structure.has_array || type.structure->has_array;
            structure.has_bool = structure.has_bool || type.structure->has_bool;
            structure.has_integer = structure.has_integer || type.structure->has_integer;
            structure.has_matrix = structure.has_matrix || type.structure->has_matrix;
        }
        structure.has_sampler = structure.has_sampler || type.base == Base::Sampler;
        structure.has_bool = structure.has_bool || type.base == Base::Bool;
        structure.has_integer = structure.has_integer || type.base == Base::Int || type.base == Base::UInt;
        structure.has_matrix = structure.has_matrix || type.columns > 1;
    }
    // WebGL lets structures be nested four deep and no deeper.
    if (structure.nesting > 4) {
        error(line, "structures are nested more than four deep");
        return nullptr;
    }
    if (scalar_count(Type { Base::Struct, 1, 1, SamplerKind::Float2D, Precision::None, 0, &structure }, 1u << 28) > (1u << 28)) {
        error(line, "a structure is too large");
        return nullptr;
    }
    if (!name.empty() && find_here(name)) {
        error(line, "'" + name + "' is declared twice");
        return nullptr;
    }
    Structure& kept = m_shader.structures.emplace_back(std::move(structure));
    if (!name.empty())
        m_scopes.back()[name].structure = &kept;
    return &kept;
}

void Parser::parse_precision()
{
    int const line = next().line;
    Precision precision = Precision::None;
    if (peek().kind != TokenKind::Identifier || !precision_word(peek().text, precision)) {
        error(line, "expected lowp, mediump or highp after precision");
        recover();
        return;
    }
    next();
    Type type;
    if (peek().kind != TokenKind::Identifier || !basic_type(peek().text, type)
        || (!((type.base == Base::Float || type.base == Base::Int) && type.is_scalar()) && type.base != Base::Sampler)) {
        error(line, "a default precision is for float, int or a sampler type");
        recover();
        return;
    }
    next();
    if (!expect(Punct::Semicolon, "';' after the precision")) {
        recover();
        return;
    }
    Defaults& defaults = m_defaults.back();
    if (type.base == Base::Float)
        defaults.of_float = precision;
    else if (type.base == Base::Int)
        defaults.of_int = precision;
    else
        defaults.of_sampler[static_cast<std::size_t>(type.sampler)] = precision;
}

void Parser::parse_invariant_redeclaration()
{
    while (true) {
        Token const& name = peek();
        if (name.kind != TokenKind::Identifier) {
            error(name.line, "expected a name after invariant");
            recover();
            return;
        }
        next();
        Symbol const* symbol = m_scopes.size() == 1 ? find(name.text) : nullptr;
        Variable* variable = symbol ? symbol->variable : nullptr;
        if (!variable && m_scopes.size() == 1)
            variable = builtin_variable(name.text, name.line);
        bool allowed = variable != nullptr;
        if (variable) {
            if (variable->storage == Storage::VaryingOut || variable->storage == Storage::FragmentOut)
                allowed = true;
            else if (variable->storage == Storage::VaryingIn)
                allowed = m_version < 300;
            else if (variable->storage == Storage::Builtin)
                allowed = variable->builtin != BuiltinVariable::DepthRange && (m_version < 300 || !variable->read_only);
            else
                allowed = false;
        }
        if (!allowed) {
            error(name.line, "'" + std::string(name.text) + "' is not something invariant applies to");
            recover();
            return;
        }
        if (variable->used) {
            error(name.line, "'" + std::string(name.text) + "' is made invariant after it is used");
            recover();
            return;
        }
        variable->invariant = true;
        if (!accept(Punct::Comma))
            break;
    }
    if (!expect(Punct::Semicolon, "';' after invariant's names"))
        recover();
}

void Parser::parse_block(Qualifiers const& qualifiers)
{
    Token const& name = next();
    int const line = name.line;
    if (m_version < 300) {
        error(line, "uniform blocks belong to GLSL ES 3.00");
        recover();
        return;
    }
    if (!check_name(name, "the block")) {
        recover();
        return;
    }
    if (qualifiers.invariant || qualifiers.flat || qualifiers.smooth || qualifiers.centroid || qualifiers.location >= 0) {
        error(line, "a uniform block takes no qualifier but its layout");
        recover();
        return;
    }
    next();
    Structure structure;
    structure.name = std::string(name.text);
    bool const block_row_major = qualifiers.matrix_order >= 0 ? qualifiers.matrix_order == 1 : m_default_row_major;
    bool good = true;
    while (!at(Punct::RightBrace) && !at_end() && good) {
        Qualifiers member;
        if (!parse_qualifiers(member)) {
            good = false;
            break;
        }
        if ((member.storage != Qualifiers::Storage::None && member.storage != Qualifiers::Storage::Uniform) || member.invariant || member.flat
            || member.smooth || member.centroid || member.location >= 0 || member.has_block_layout) {
            error(member.line, "a block's member takes no qualifier but a matrix layout and a precision");
            good = false;
            break;
        }
        if (at_word("struct")) {
            error(peek().line, "a structure is not defined inside a block");
            good = false;
            break;
        }
        Type type;
        bool defined = false;
        if (!parse_type(type, defined)) {
            good = false;
            break;
        }
        if (type.is_void() || contains_sampler(type)) {
            error(peek().line, "a block's member is neither void nor a sampler");
            good = false;
            break;
        }
        while (good) {
            Token const& token = peek();
            if (token.kind != TokenKind::Identifier) {
                error(token.line, "expected a member's name");
                good = false;
                break;
            }
            next();
            if (!check_name(token, "the member")) {
                good = false;
                break;
            }
            Field field;
            field.name = std::string(token.text);
            field.type = type;
            field.row_major = member.matrix_order >= 0 ? member.matrix_order == 1 : block_row_major;
            if (at(Punct::LeftBracket)) {
                int size = 0;
                if (type.array != 0) {
                    error(token.line, "there are no arrays of arrays");
                    good = false;
                    break;
                }
                if (!parse_array_size(size, false)) {
                    good = false;
                    break;
                }
                field.type.array = size;
            }
            if (field.type.array < 0) {
                error(token.line, "an array's size is missing");
                good = false;
                break;
            }
            for (Field const& other : structure.fields) {
                if (other.name == field.name) {
                    error(token.line, "the member '" + field.name + "' is declared twice");
                    good = false;
                }
            }
            if (at(Punct::Equal)) {
                error(token.line, "a block's member has no initializer");
                good = false;
            }
            structure.fields.push_back(std::move(field));
            if (!accept(Punct::Comma))
                break;
        }
        if (good && !expect(Punct::Semicolon, "';' after a member"))
            good = false;
    }
    if (good && !expect(Punct::RightBrace, "'}' at the end of the block"))
        good = false;
    if (good && structure.fields.empty()) {
        error(line, "a uniform block has at least one member");
        good = false;
    }
    if (!good) {
        recover();
        return;
    }
    if (find_here(name.text)) {
        error(line, "'" + std::string(name.text) + "' is declared twice");
        recover();
        return;
    }
    for (Field const& field : structure.fields) {
        structure.has_array = structure.has_array || field.type.is_array();
        structure.has_bool = structure.has_bool || contains_base(field.type, Base::Bool);
    }
    Type whole;
    whole.base = Base::Struct;
    whole.structure = &structure;
    if (scalar_count(whole, 1u << 24) > (1u << 24)) {
        error(line, "a uniform block is too large");
        recover();
        return;
    }
    Structure& kept = m_shader.structures.emplace_back(std::move(structure));
    Block& block = m_shader.block_store.emplace_back();
    block.name = kept.name;
    block.structure = &kept;
    block.layout = qualifiers.has_block_layout ? qualifiers.block_layout : m_default_block_layout;
    block.line = line;
    m_shader.blocks.push_back(&block);
    // The block's name is taken, though nothing is found by it.
    m_scopes.back()[block.name];
    if (peek().kind == TokenKind::Identifier) {
        Token const& instance = next();
        if (!check_name(instance, "the block's instance")) {
            recover();
            return;
        }
        Type type;
        type.base = Base::Struct;
        type.structure = &kept;
        if (at(Punct::LeftBracket)) {
            int size = 0;
            if (!parse_array_size(size, false)) {
                recover();
                return;
            }
            type.array = size;
            block.array = size;
            if (size > 4096) {
                error(line, "a uniform block's array is too large");
                recover();
                return;
            }
        }
        block.instance = std::string(instance.text);
        Variable* variable = new_variable(instance.text, type, Storage::Uniform, instance.line);
        variable->read_only = true;
        variable->block = &block;
        block.variable = variable;
        if (declare(variable))
            m_shader.globals.push_back(variable);
    } else {
        for (std::size_t i = 0; i < kept.fields.size(); ++i) {
            Variable* variable = new_variable(kept.fields[i].name, kept.fields[i].type, Storage::Uniform, line);
            variable->read_only = true;
            variable->block = &block;
            variable->member = static_cast<int>(i);
            block.members.push_back(variable);
            if (declare(variable))
                m_shader.globals.push_back(variable);
        }
    }
    if (!expect(Punct::Semicolon, "';' after the block"))
        recover();
}

void Parser::parse_external()
{
    if (accept(Punct::Semicolon))
        return;
    if (at_word("precision")) {
        parse_precision();
        return;
    }
    Qualifiers qualifiers;
    if (!parse_qualifiers(qualifiers)) {
        recover();
        return;
    }
    if (qualifiers.invariant && qualifiers.storage == Qualifiers::Storage::None && !qualifiers.flat && !qualifiers.smooth && !qualifiers.centroid
        && peek().kind == TokenKind::Identifier && !at_type()) {
        parse_invariant_redeclaration();
        return;
    }
    if (qualifiers.storage == Qualifiers::Storage::Uniform && at(Punct::Semicolon) && qualifiers.has_layout && qualifiers.location < 0) {
        // layout(...) uniform; sets what later blocks start from.
        next();
        if (qualifiers.has_block_layout)
            m_default_block_layout = qualifiers.block_layout;
        if (qualifiers.matrix_order >= 0)
            m_default_row_major = qualifiers.matrix_order == 1;
        return;
    }
    if (peek().kind == TokenKind::Identifier && peek(1).is(Punct::LeftBrace) && !at_word("struct")
        && (qualifiers.storage == Qualifiers::Storage::Uniform || qualifiers.storage == Qualifiers::Storage::In || qualifiers.storage == Qualifiers::Storage::Out)) {
        if (qualifiers.storage != Qualifiers::Storage::Uniform) {
            error(peek().line, "only uniforms come in blocks");
            recover();
            return;
        }
        parse_block(qualifiers);
        return;
    }
    Type type;
    bool defined = false;
    if (!parse_type(type, defined)) {
        recover();
        return;
    }
    if (peek().kind == TokenKind::Identifier && peek(1).is(Punct::LeftParen)) {
        Token const& name = next();
        parse_function(type, name, qualifiers);
        return;
    }
    parse_declarators(qualifiers, type, defined, nullptr);
}

void Parser::parse_function(Type const& result, Token const& name, Qualifiers const& qualifiers)
{
    int const line = name.line;
    next();
    if (qualifiers.any()) {
        error(line, "a function's result takes no qualifier but a precision");
        recover();
        return;
    }
    if (contains_sampler(result) || result.array < 0 || (result.is_array() && m_version < 300)) {
        error(line, "a function gives back neither a sampler nor, in GLSL ES 1.00, an array");
        recover();
        return;
    }
    std::vector<Variable*> parameters;
    bool good = true;
    if (at_word("void") && peek(1).is(Punct::RightParen)) {
        next();
    } else if (!at(Punct::RightParen)) {
        while (good) {
            bool is_const = false;
            Direction direction = Direction::In;
            int const parameter_line = peek().line;
            if (accept_word("const"))
                is_const = true;
            if (accept_word("in"))
                direction = Direction::In;
            else if (accept_word("out"))
                direction = Direction::Out;
            else if (accept_word("inout"))
                direction = Direction::InOut;
            Type type;
            bool defined = false;
            if (at_word("struct")) {
                error(parameter_line, "a structure is not defined in a function's parameters");
                good = false;
                break;
            }
            if (!parse_type(type, defined)) {
                good = false;
                break;
            }
            std::string_view parameter_name;
            if (peek().kind == TokenKind::Identifier) {
                Token const& token = next();
                if (!check_name(token, "the parameter")) {
                    good = false;
                    break;
                }
                parameter_name = token.text;
            }
            if (at(Punct::LeftBracket)) {
                int size = 0;
                if (type.array != 0) {
                    error(parameter_line, "there are no arrays of arrays");
                    good = false;
                    break;
                }
                if (!parse_array_size(size, false)) {
                    good = false;
                    break;
                }
                type.array = size;
            }
            if (type.is_void() || type.array < 0) {
                error(parameter_line, "a parameter is neither void nor an array without a size");
                good = false;
                break;
            }
            if (is_const && direction != Direction::In) {
                error(parameter_line, "a const parameter is not out or inout");
                good = false;
                break;
            }
            if (contains_sampler(type) && direction != Direction::In) {
                error(parameter_line, "a sampler is not passed out of a function");
                good = false;
                break;
            }
            Variable* parameter = new_variable(parameter_name, type, Storage::Parameter, parameter_line);
            parameter->direction = direction;
            parameter->read_only = is_const || contains_sampler(type);
            parameters.push_back(parameter);
            if (parameters.size() > 256) {
                error(parameter_line, "a function has too many parameters");
                good = false;
                break;
            }
            if (!accept(Punct::Comma))
                break;
        }
    }
    if (good && !expect(Punct::RightParen, "')' after the parameters"))
        good = false;
    if (good && !check_name(name, "the function"))
        good = false;
    if (!good) {
        recover();
        return;
    }
    if (m_scopes.size() != 1) {
        error(line, "a function is declared outside every other");
        recover();
        return;
    }
    Symbol& symbol = m_scopes[0][std::string(name.text)];
    if (symbol.variable || symbol.structure) {
        error(line, "'" + std::string(name.text) + "' is declared twice");
        recover();
        return;
    }
    // GLSL ES 3.00 keeps a built-in function's name to itself; 1.00 lets a
    // shader add forms to one but not replace a form it has.
    for (BuiltinFunction const& builtin : find_builtins(name.text)) {
        bool taken = m_version >= 300 && (builtin.versions & 2);
        if (m_version < 300 && (builtin.versions & 1) && builtin.parameter_count == parameters.size()) {
            taken = true;
            for (std::size_t i = 0; i < parameters.size(); ++i)
                taken = taken && builtin.parameters[i].same(parameters[i]->type);
        }
        if (taken) {
            error(line, "'" + std::string(name.text) + "' is a built-in function");
            recover();
            return;
        }
    }
    if (m_version < 300 && result.is_struct() && result.structure->has_array) {
        error(line, "a function gives back no array in GLSL ES 1.00, in a structure or out of one");
        recover();
        return;
    }
    Function* function = nullptr;
    for (Function* other : symbol.functions) {
        if (other->parameters.size() != parameters.size())
            continue;
        bool same = true;
        for (std::size_t i = 0; i < parameters.size(); ++i)
            same = same && other->parameters[i]->type.same(parameters[i]->type);
        if (!same)
            continue;
        function = other;
        bool agree = other->result.same(result);
        for (std::size_t i = 0; i < parameters.size(); ++i)
            agree = agree && other->parameters[i]->direction == parameters[i]->direction && other->parameters[i]->read_only == parameters[i]->read_only;
        if (!agree) {
            error(line, "'" + std::string(name.text) + "' is declared again with another result or other parameter qualifiers");
            recover();
            return;
        }
    }
    if (name.text == "main" && (!result.is_void() || !parameters.empty())) {
        error(line, "main takes nothing and gives nothing back");
        recover();
        return;
    }
    if (!function) {
        function = &m_shader.function_store.emplace_back();
        function->name = std::string(name.text);
        function->result = result;
        function->parameters = parameters;
        function->line = line;
        function->index = static_cast<int>(m_shader.function_store.size()) - 1;
        symbol.functions.push_back(function);
        m_shader.functions.push_back(function);
    }
    if (accept(Punct::Semicolon)) {
        if (function->prototyped && m_version < 300)
            error(line, "'" + std::string(name.text) + "' is declared twice, which GLSL ES 1.00 does not take");
        function->prototyped = true;
        return;
    }
    if (!at(Punct::LeftBrace)) {
        error(peek().line, "expected ';' or the function's body");
        recover();
        return;
    }
    if (function->body) {
        error(line, "'" + std::string(name.text) + "' is defined twice");
        recover();
        return;
    }
    function->parameters = parameters;
    function->line = line;
    if (name.text == "main")
        m_shader.main = function;
    m_function = function;
    m_returned = false;
    push_scope();
    for (Variable* parameter : parameters) {
        if (!parameter->name.empty())
            declare(parameter);
    }
    // Known by its name inside its own body, so that calling itself is
    // seen and refused.
    Stmt* body = parse_compound(false);
    pop_scope();
    function->body = body;
    if (!result.is_void() && !m_returned)
        error(line, "'" + std::string(name.text) + "' never returns a value");
    m_function = nullptr;
}

bool Parser::check_variable(Variable& variable, Qualifiers const& qualifiers)
{
    Type const& type = variable.type;
    int const line = variable.line;
    bool const vertex = m_shader.m_stage == Stage::Vertex;
    bool const es3 = m_version >= 300;
    auto const fail = [&](std::string_view what) {
        error(line, "'" + variable.name + "' " + std::string(what));
        return false;
    };
    if (type.is_void())
        return fail("is void, which no variable is");
    bool const interpolated = variable.storage == Storage::VaryingIn || variable.storage == Storage::VaryingOut;
    if ((qualifiers.flat || qualifiers.smooth || qualifiers.centroid) && !interpolated)
        return fail("takes no interpolation qualifier");
    if (qualifiers.invariant) {
        bool const allowed = variable.storage == Storage::VaryingOut || variable.storage == Storage::FragmentOut || (variable.storage == Storage::VaryingIn && !es3);
        if (!allowed)
            return fail("is not an output, and only outputs are invariant");
    }
    if (qualifiers.has_block_layout || qualifiers.matrix_order >= 0)
        return fail("takes no layout but a location: the others are a uniform block's");
    if (qualifiers.location >= 0 && variable.storage != Storage::Attribute && variable.storage != Storage::FragmentOut)
        return fail("takes no location: only a vertex shader's inputs and a fragment shader's outputs do");
    if (contains_sampler(type) && variable.storage != Storage::Uniform)
        return fail("holds a sampler, which only a uniform or a parameter does");
    switch (variable.storage) {
    case Storage::Attribute:
        if (!vertex)
            return fail("is an attribute, which only a vertex shader has");
        if (type.is_array() || type.is_struct() || type.base == Base::Bool || (!es3 && type.base != Base::Float))
            return fail("is of a type no vertex input has");
        if (qualifiers.location >= 0) {
            int const columns = type.columns;
            if (qualifiers.location + columns > m_shader.options.limits.max_vertex_attribs)
                return fail("has a location past the last vertex attribute");
        }
        break;
    case Storage::VaryingIn:
    case Storage::VaryingOut:
        if (!es3) {
            if (type.base != Base::Float)
                return fail("is of a type no varying has: a varying is made of floats");
        } else {
            if (contains_base(type, Base::Bool))
                return fail("holds a bool, which nothing passed between the stages does");
            if (type.is_struct() && (type.is_array() || type.structure->has_array || type.structure->has_structure))
                return fail("is a structure of a kind that is not passed between the stages");
            bool const integer = type.is_integer() || (type.is_struct() && type.structure->has_integer);
            if (integer && !qualifiers.flat)
                return fail("holds integers and is not flat");
        }
        break;
    case Storage::FragmentOut:
        if (type.is_struct() || type.base == Base::Bool || type.is_matrix())
            return fail("is of a type no fragment output has");
        if (qualifiers.location >= 0) {
            int const count = type.array > 0 ? type.array : 1;
            if (qualifiers.location + count > m_shader.options.limits.max_draw_buffers)
                return fail("has a location past the last draw buffer");
        }
        break;
    default:
        break;
    }
    return true;
}

void Parser::parse_declarators(Qualifiers const& qualifiers, Type const& type, bool defined_structure, Stmt* into)
{
    bool const local = into != nullptr;
    bool const vertex = m_shader.m_stage == Stage::Vertex;
    if (at(Punct::Semicolon)) {
        next();
        if (type.array < 0)
            error(qualifiers.line, "an array's size is missing");
        else if (!defined_structure && qualifiers.any() && !type.is_struct())
            error(qualifiers.line, "a declaration names what it declares");
        return;
    }
    // `float, a;` is a declaration: the first of its names is left out.
    accept(Punct::Comma);
    Storage storage = local ? Storage::Local : Storage::Global;
    bool read_only = false;
    switch (qualifiers.storage) {
    case Qualifiers::Storage::None:
        break;
    case Qualifiers::Storage::Const:
        storage = Storage::Constant;
        read_only = true;
        break;
    case Qualifiers::Storage::Attribute:
        storage = Storage::Attribute;
        read_only = true;
        break;
    case Qualifiers::Storage::Varying:
        storage = vertex ? Storage::VaryingOut : Storage::VaryingIn;
        read_only = !vertex;
        break;
    case Qualifiers::Storage::Uniform:
        storage = Storage::Uniform;
        read_only = true;
        break;
    case Qualifiers::Storage::In:
        storage = vertex ? Storage::Attribute : Storage::VaryingIn;
        read_only = true;
        break;
    case Qualifiers::Storage::Out:
        storage = vertex ? Storage::VaryingOut : Storage::FragmentOut;
        break;
    case Qualifiers::Storage::InOut:
        error(qualifiers.line, "inout is a parameter's qualifier");
        recover();
        return;
    }
    bool const interface = storage != Storage::Local && storage != Storage::Global && storage != Storage::Constant;
    if (interface && (local || (m_version < 300 && (qualifiers.storage == Qualifiers::Storage::In || qualifiers.storage == Qualifiers::Storage::Out)))) {
        error(qualifiers.line, local ? "this is declared outside every function" : "in and out belong to GLSL ES 3.00 here");
        recover();
        return;
    }
    if (local && (qualifiers.invariant || qualifiers.flat || qualifiers.smooth || qualifiers.centroid || qualifiers.has_layout)) {
        error(qualifiers.line, "a variable of a function takes no qualifier but const and a precision");
        recover();
        return;
    }
    while (true) {
        Token const& name = peek();
        if (name.kind != TokenKind::Identifier) {
            error(name.line, at_end() ? "expected a name at the end of the source" : "expected a name before '" + std::string(name.text) + "'");
            recover();
            return;
        }
        next();
        if (!check_name(name, "the variable")) {
            recover();
            return;
        }
        Type declared = type;
        if (at(Punct::LeftBracket)) {
            if (declared.array != 0) {
                error(name.line, "there are no arrays of arrays");
                recover();
                return;
            }
            int size = 0;
            if (!parse_array_size(size, m_version >= 300)) {
                recover();
                return;
            }
            declared.array = size;
        }
        Expr* initializer = nullptr;
        if (accept(Punct::Equal)) {
            initializer = parse_assignment();
            if (is_bad(initializer)) {
                recover();
                return;
            }
        }
        Variable* variable = new_variable(name.text, declared, storage, name.line);
        variable->read_only = read_only;
        // #pragma STDGL invariant(all): every output, and in GLSL ES 1.00
        // the fragment shader's inputs with them, since the two must agree.
        variable->invariant = qualifiers.invariant
            || (m_shader.invariant_all && (storage == Storage::VaryingOut || (storage == Storage::VaryingIn && m_version < 300)));
        variable->flat = qualifiers.flat;
        variable->centroid = qualifiers.centroid;
        variable->location = qualifiers.location;
        bool good = true;
        if (initializer) {
            if (interface) {
                error(name.line, "'" + variable->name + "' takes no initializer");
                good = false;
            } else if (declared.array < 0 && initializer->type.is_array() && initializer->type.element().same(declared.element())) {
                variable->type.array = initializer->type.array;
            } else if (!initializer->type.same(declared)) {
                error(name.line, "'" + variable->name + "' is " + type_name(declared) + " and is set to " + type_name(initializer->type));
                good = false;
            }
            if (good && !no_sampler(initializer, name.line, "an initializer"))
                good = false;
            if (good && m_version < 300 && (declared.is_array() || (declared.is_struct() && declared.structure->has_array))) {
                error(name.line, "an array has no initializer in GLSL ES 1.00");
                good = false;
            }
        }
        if (good && variable->type.array < 0) {
            error(name.line, "an array's size is missing");
            good = false;
        }
        if (good && storage == Storage::Constant) {
            if (!initializer) {
                error(name.line, "the constant '" + variable->name + "' is given no value");
                good = false;
            } else if (!initializer->value) {
                error(name.line, "the constant '" + variable->name + "' is set to what is not a constant expression");
                good = false;
            } else {
                variable->value = initializer->value;
            }
        } else if (good && initializer) {
            if (!local && !initializer->value) {
                // GLSL ES 1.00 shaders have long been let off with a global
                // set from a uniform or another global; 3.00 is held to it.
                if (m_version >= 300) {
                    error(name.line, "'" + variable->name + "' is set to what is not a constant expression");
                    good = false;
                } else if (!allowed_in_global(initializer)) {
                    error(name.line, "'" + variable->name + "' is set from more than constants, uniforms and other globals");
                    good = false;
                } else {
                    m_log.warning(name.line, "'" + variable->name + "' is set to what is not a constant expression");
                }
            }
            variable->initializer = initializer;
        }
        if (good)
            good = check_variable(*variable, qualifiers);
        if (good && storage != Storage::Uniform && scalar_count(variable->type, largest_variable) > largest_variable) {
            error(name.line, "'" + variable->name + "' is too large");
            good = false;
        }
        if (good && storage == Storage::Uniform && (scalar_count(variable->type, 1u << 24) > (1u << 24) || sampler_count(variable->type, 1024) > 1024)) {
            error(name.line, "'" + variable->name + "' is too large");
            good = false;
        }
        if (!good) {
            recover();
            return;
        }
        if (!declare(variable)) {
            recover();
            return;
        }
        if (local) {
            Stmt* statement = new_stmt(StmtKind::Declaration, name.line);
            statement->variable = variable;
            statement->expr = variable->storage == Storage::Constant ? nullptr : initializer;
            into->children.push_back(statement);
        } else {
            m_shader.globals.push_back(variable);
        }
        if (accept(Punct::Comma))
            continue;
        if (!expect(Punct::Semicolon, "';' after the declaration"))
            recover();
        return;
    }
}

Stmt* Parser::new_stmt(StmtKind kind, int line)
{
    Stmt& statement = m_shader.stmts.emplace_back();
    statement.kind = kind;
    statement.line = line;
    return &statement;
}

Stmt* Parser::parse_statement()
{
    int const line = peek().line;
    if (!enter(line)) {
        leave();
        return new_stmt(StmtKind::Empty, line);
    }
    Stmt* statement = parse_statement_inner();
    leave();
    return statement;
}

// The statement an if, a while or a do governs: in a scope of its own
// whether or not it is in braces.
Stmt* Parser::parse_body()
{
    push_scope();
    Stmt* body = at(Punct::LeftBrace) ? parse_compound(false) : parse_statement();
    pop_scope();
    return body;
}

Stmt* Parser::parse_compound(bool own_scope)
{
    int const line = peek().line;
    Stmt* block = new_stmt(StmtKind::Block, line);
    if (!expect(Punct::LeftBrace, "'{'"))
        return block;
    if (!enter(line)) {
        leave();
        return block;
    }
    if (own_scope)
        push_scope();
    while (!at(Punct::RightBrace) && !at_end()) {
        std::size_t const before = m_at;
        block->children.push_back(parse_statement());
        if (m_at == before)
            next();
    }
    if (own_scope)
        pop_scope();
    leave();
    expect(Punct::RightBrace, "'}'");
    return block;
}

Stmt* Parser::parse_statement_inner()
{
    Token const& token = peek();
    int const line = token.line;
    if (at(Punct::LeftBrace))
        return parse_compound(true);
    if (token.kind == TokenKind::Identifier) {
        std::string_view const word = token.text;
        if (word == "if")
            return parse_if();
        if (word == "for")
            return parse_for();
        if (word == "while")
            return parse_while();
        if (word == "do")
            return parse_do();
        if (word == "switch" && m_version >= 300)
            return parse_switch();
        if ((word == "case" || word == "default") && m_version >= 300) {
            error(line, "a case label stands in a switch's own braces");
            recover();
            return new_stmt(StmtKind::Empty, line);
        }
        if (word == "break" || word == "continue" || word == "discard") {
            next();
            Stmt* statement = new_stmt(word == "break" ? StmtKind::Break : word == "continue" ? StmtKind::Continue
                                                                                             : StmtKind::Discard,
                line);
            if (word == "break" && m_loops == 0 && m_switches == 0)
                error(line, "break is not in a loop or a switch");
            if (word == "continue" && m_loops == 0)
                error(line, "continue is not in a loop");
            if (word == "discard") {
                if (m_shader.m_stage != Stage::Fragment)
                    error(line, "discard belongs to the fragment shader");
                m_shader.discards = true;
            }
            if (!expect(Punct::Semicolon, "';'"))
                recover();
            return statement;
        }
        if (word == "return") {
            next();
            Stmt* statement = new_stmt(StmtKind::Return, line);
            Type const result = m_function ? m_function->result : scalar_type(Base::Void);
            if (!at(Punct::Semicolon)) {
                Expr* value = parse_expression();
                if (!is_bad(value)) {
                    if (result.is_void())
                        error(line, "a function of void returns no value");
                    else if (!value->type.same(result))
                        error(line, "the function returns " + type_name(result) + ", not " + type_name(value->type));
                    else
                        statement->expr = value;
                }
                m_returned = true;
            } else if (!result.is_void()) {
                error(line, "the function returns a value and this return gives none");
            }
            if (!expect(Punct::Semicolon, "';'"))
                recover();
            return statement;
        }
    }
    return parse_simple();
}

Stmt* Parser::parse_simple()
{
    int const line = peek().line;
    if (accept(Punct::Semicolon))
        return new_stmt(StmtKind::Empty, line);
    if (at_word("precision")) {
        parse_precision();
        return new_stmt(StmtKind::Empty, line);
    }
    if (at_declaration()) {
        Stmt* sequence = new_stmt(StmtKind::Sequence, line);
        Qualifiers qualifiers;
        Type type;
        bool defined = false;
        if (!parse_qualifiers(qualifiers) || !parse_type(type, defined)) {
            recover();
            return sequence;
        }
        if (peek().kind == TokenKind::Identifier && peek(1).is(Punct::LeftParen)) {
            error(line, "a function is declared outside every other");
            recover();
            return sequence;
        }
        parse_declarators(qualifiers, type, defined, sequence);
        return sequence;
    }
    Stmt* statement = new_stmt(StmtKind::Expression, line);
    Expr* expr = parse_expression();
    if (is_bad(expr)) {
        recover();
        return statement;
    }
    statement->expr = expr;
    if (!expect(Punct::Semicolon, "';'"))
        recover();
    return statement;
}

Expr* Parser::require_bool(Expr* expr, char const* where)
{
    if (is_bad(expr))
        return expr;
    if (!(expr->type.base == Base::Bool && expr->type.is_scalar())) {
        error(expr->line, std::string(where) + " takes a bool, not " + type_name(expr->type));
        return bad(expr->line);
    }
    return expr;
}

// A condition: an expression, or a variable declared and set there.
Expr* Parser::parse_condition(Stmt*& declaration)
{
    declaration = nullptr;
    int const line = peek().line;
    if (!at_declaration())
        return require_bool(parse_expression(), "a condition");
    Qualifiers qualifiers;
    Type type;
    bool defined = false;
    if (!parse_qualifiers(qualifiers) || !parse_type(type, defined))
        return bad(line);
    Token const& name = peek();
    if (name.kind != TokenKind::Identifier || !check_name(name, "the variable")) {
        if (name.kind != TokenKind::Identifier)
            error(line, "expected a name in the condition");
        return bad(line);
    }
    next();
    if (!expect(Punct::Equal, "'=' in a condition's declaration"))
        return bad(line);
    Expr* initializer = parse_assignment();
    if (is_bad(initializer))
        return initializer;
    if (!(type.base == Base::Bool && type.is_scalar()) || !initializer->type.same(type) || qualifiers.any()) {
        error(line, "a condition's declaration is a bool set to a bool");
        return bad(line);
    }
    Variable* variable = new_variable(name.text, type, Storage::Local, line);
    if (!declare(variable))
        return bad(line);
    declaration = new_stmt(StmtKind::Declaration, line);
    declaration->variable = variable;
    declaration->expr = initializer;
    Expr* read = new_expr(ExprKind::Variable, type, line);
    read->variable = variable;
    return read;
}

Stmt* Parser::parse_if()
{
    // A chain of else-ifs is read in a loop, so that a long one does not
    // nest the reading as deep as it is long.
    Stmt* first = nullptr;
    Stmt* last = nullptr;
    while (true) {
        int const line = next().line;
        Stmt* statement = new_stmt(StmtKind::If, line);
        if (last)
            last->otherwise = statement;
        else
            first = statement;
        last = statement;
        if (!expect(Punct::LeftParen, "'(' after if")) {
            recover();
            return first;
        }
        Expr* condition = require_bool(parse_expression(), "an if");
        if (!expect(Punct::RightParen, "')' after the condition")) {
            recover();
            return first;
        }
        statement->expr = is_bad(condition) ? nullptr : condition;
        statement->body = parse_body();
        if (!accept_word("else"))
            return first;
        if (at_word("if"))
            continue;
        statement->otherwise = parse_body();
        return first;
    }
}

Stmt* Parser::parse_for()
{
    int const line = next().line;
    Stmt* statement = new_stmt(StmtKind::For, line);
    if (!expect(Punct::LeftParen, "'(' after for")) {
        recover();
        return statement;
    }
    push_scope();
    statement->init = parse_simple();
    if (!at(Punct::Semicolon)) {
        Expr* condition = parse_condition(statement->condition_declaration);
        statement->expr = is_bad(condition) ? nullptr : condition;
        if (is_bad(condition)) {
            pop_scope();
            recover();
            return statement;
        }
    }
    if (!expect(Punct::Semicolon, "';' after the loop's condition")) {
        pop_scope();
        recover();
        return statement;
    }
    if (!at(Punct::RightParen)) {
        Expr* step = parse_expression();
        statement->step = is_bad(step) ? nullptr : step;
    }
    if (!expect(Punct::RightParen, "')' after the loop's clauses")) {
        pop_scope();
        recover();
        return statement;
    }
    ++m_loops;
    statement->body = at(Punct::LeftBrace) ? parse_compound(false) : parse_statement();
    --m_loops;
    pop_scope();
    return statement;
}

Stmt* Parser::parse_while()
{
    int const line = next().line;
    Stmt* statement = new_stmt(StmtKind::While, line);
    if (!expect(Punct::LeftParen, "'(' after while")) {
        recover();
        return statement;
    }
    push_scope();
    Expr* condition = parse_condition(statement->condition_declaration);
    statement->expr = is_bad(condition) ? nullptr : condition;
    if (!expect(Punct::RightParen, "')' after the condition")) {
        pop_scope();
        recover();
        return statement;
    }
    ++m_loops;
    statement->body = at(Punct::LeftBrace) ? parse_compound(false) : parse_statement();
    --m_loops;
    pop_scope();
    return statement;
}

Stmt* Parser::parse_do()
{
    int const line = next().line;
    Stmt* statement = new_stmt(StmtKind::DoWhile, line);
    ++m_loops;
    statement->body = parse_body();
    --m_loops;
    if (!accept_word("while")) {
        error(peek().line, "expected while after a do's statement");
        recover();
        return statement;
    }
    if (!expect(Punct::LeftParen, "'(' after while")) {
        recover();
        return statement;
    }
    Expr* condition = require_bool(parse_expression(), "a condition");
    statement->expr = is_bad(condition) ? nullptr : condition;
    if (!expect(Punct::RightParen, "')' after the condition") || !expect(Punct::Semicolon, "';'"))
        recover();
    return statement;
}

Stmt* Parser::parse_switch()
{
    int const line = next().line;
    Stmt* statement = new_stmt(StmtKind::Switch, line);
    if (!expect(Punct::LeftParen, "'(' after switch")) {
        recover();
        return statement;
    }
    Expr* subject = parse_expression();
    if (!expect(Punct::RightParen, "')' after a switch's expression")) {
        recover();
        return statement;
    }
    if (!is_bad(subject) && !(subject->type.is_scalar() && subject->type.is_integer())) {
        error(line, "a switch is on a whole number, not " + type_name(subject->type));
        subject = bad(line);
    }
    statement->expr = is_bad(subject) ? nullptr : subject;
    if (!expect(Punct::LeftBrace, "'{' after switch")) {
        recover();
        return statement;
    }
    push_scope();
    ++m_switches;
    // Inside a switch a loop's count starts over: break belongs to the
    // switch, and continue still to the loop around it.
    std::vector<std::uint32_t> seen;
    bool has_default = false;
    bool last_is_label = false;
    while (!at(Punct::RightBrace) && !at_end()) {
        std::size_t const before = m_at;
        int const label_line = peek().line;
        if (at_word("case")) {
            next();
            Expr* label = parse_expression();
            Stmt* mark = new_stmt(StmtKind::Case, label_line);
            if (!expect(Punct::Colon, "':' after a case's value")) {
                recover();
                continue;
            }
            if (!is_bad(label)) {
                if (!label->value || !(label->type.is_scalar() && label->type.is_integer())) {
                    error(label_line, "a case's value is a constant whole number");
                } else if (statement->expr && label->type.base != statement->expr->type.base) {
                    error(label_line, "a case's value is of the switch's own type");
                } else {
                    std::uint32_t const value = (*label->value)[0];
                    if (std::find(seen.begin(), seen.end(), value) != seen.end())
                        error(label_line, "two cases have the same value");
                    seen.push_back(value);
                    mark->expr = label;
                }
            }
            statement->children.push_back(mark);
            last_is_label = true;
            continue;
        }
        if (at_word("default")) {
            next();
            if (!expect(Punct::Colon, "':' after default")) {
                recover();
                continue;
            }
            if (has_default)
                error(label_line, "a switch has one default");
            has_default = true;
            statement->children.push_back(new_stmt(StmtKind::Default, label_line));
            last_is_label = true;
            continue;
        }
        if (statement->children.empty())
            error(label_line, "a switch's first statement comes after a case");
        statement->children.push_back(parse_statement());
        last_is_label = false;
        if (m_at == before)
            next();
    }
    if (last_is_label)
        error(peek().line, "a switch's last case has no statement after it");
    --m_switches;
    pop_scope();
    expect(Punct::RightBrace, "'}' at the end of the switch");
    return statement;
}

}
