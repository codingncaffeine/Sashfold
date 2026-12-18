#include "gpu/glsl/Preprocessor.h"

#include <algorithm>
#include <unordered_map>

namespace sashfold::gpu::glsl {

namespace {

struct PunctText {
    std::string_view text;
    Punct punct;
};

// Longest first, so the first that matches is the one meant.
constexpr PunctText punctuators[] = {
    { "<<=", Punct::ShiftLeftEqual },
    { ">>=", Punct::ShiftRightEqual },
    { "++", Punct::Increment },
    { "--", Punct::Decrement },
    { "<=", Punct::LessEqual },
    { ">=", Punct::GreaterEqual },
    { "==", Punct::EqualEqual },
    { "!=", Punct::NotEqual },
    { "&&", Punct::AndAnd },
    { "||", Punct::OrOr },
    { "^^", Punct::XorXor },
    { "<<", Punct::ShiftLeft },
    { ">>", Punct::ShiftRight },
    { "+=", Punct::PlusEqual },
    { "-=", Punct::MinusEqual },
    { "*=", Punct::StarEqual },
    { "/=", Punct::SlashEqual },
    { "%=", Punct::PercentEqual },
    { "&=", Punct::AmpEqual },
    { "|=", Punct::PipeEqual },
    { "^=", Punct::CaretEqual },
    { "##", Punct::HashHash },
    { "(", Punct::LeftParen },
    { ")", Punct::RightParen },
    { "[", Punct::LeftBracket },
    { "]", Punct::RightBracket },
    { "{", Punct::LeftBrace },
    { "}", Punct::RightBrace },
    { ".", Punct::Dot },
    { ",", Punct::Comma },
    { ";", Punct::Semicolon },
    { ":", Punct::Colon },
    { "?", Punct::Question },
    { "+", Punct::Plus },
    { "-", Punct::Minus },
    { "*", Punct::Star },
    { "/", Punct::Slash },
    { "%", Punct::Percent },
    { "<", Punct::Less },
    { ">", Punct::Greater },
    { "!", Punct::Bang },
    { "~", Punct::Tilde },
    { "&", Punct::Amp },
    { "|", Punct::Pipe },
    { "^", Punct::Caret },
    { "=", Punct::Equal },
    { "#", Punct::Hash },
};

bool is_letter(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
bool is_digit(char c) { return c >= '0' && c <= '9'; }
bool is_hex_digit(char c) { return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

enum class Special : std::uint8_t {
    None,
    Line,
    File,
};

struct Macro {
    bool function_like = false;
    bool predefined = false;
    // In the middle of being replaced: its name is left alone.
    bool active = false;
    Special special = Special::None;
    std::vector<std::string_view> parameters;
    std::vector<Token> body;
};

struct Conditional {
    // The group around it is being read.
    bool parent_active = false;
    // One of its branches has been read already.
    bool taken = false;
    bool active = false;
    bool seen_else = false;
};

// Where an expansion reads from once nothing replaced is left to read.
struct Input {
    std::vector<Token> const* tokens = nullptr;
    std::size_t at = 0;
    std::size_t end = 0;
    // The source itself: lines end, and a directive stops the reading.
    bool lines = false;
};

struct Frame {
    std::vector<Token> tokens;
    std::size_t at = 0;
    Macro* macro = nullptr;
};

class Preprocessor {
public:
    Preprocessor(std::string_view source, Options const& options, Log& log, Preprocessed& out)
        : m_source(source)
        , m_options(options)
        , m_log(log)
        , m_out(out)
    {
    }

    bool run();

private:
    void scan();
    void define_number(std::string_view name, int value);
    std::string_view keep(std::string text);
    int line_of(Token const& token) const { return token.line + m_line_delta; }
    void error(int line, std::string_view what) { m_log.error(line + m_line_delta, what); }
    void warning(int line, std::string_view what) { m_log.warning(line + m_line_delta, what); }
    void fatal(int line, std::string_view what)
    {
        if (!m_fatal)
            error(line, what);
        m_fatal = true;
    }
    bool active() const { return m_conditionals.empty() || m_conditionals.back().active; }
    bool spend(std::size_t tokens, int line);

    void directive(std::size_t& at);
    void do_define(std::vector<Token> const& rest, int line);
    void do_undef(std::vector<Token> const& rest, int line);
    void do_extension(std::vector<Token> const& rest, int line);
    void do_version(std::vector<Token> const& rest, int line, bool first);
    void do_line(std::vector<Token> const& rest, int line);
    void do_pragma(std::vector<Token> const& rest);
    bool condition(std::vector<Token> const& rest, int line);

    void expand(Input& input, std::vector<Token>& out, int depth);
    bool paste(std::vector<Token>& body, int line);

    // The value of an #if's expression.
    struct Evaluation {
        std::vector<Token> const& tokens;
        std::size_t at = 0;
        int line = 0;
        bool failed = false;
    };
    std::int32_t evaluate(Evaluation& e, int level, bool skip, int depth);
    std::int32_t evaluate_unary(Evaluation& e, bool skip, int depth);

    std::string_view m_source;
    Options const& m_options;
    Log& m_log;
    Preprocessed& m_out;
    std::string_view m_text;
    std::vector<Token> m_input;
    std::unordered_map<std::string_view, Macro> m_macros;
    std::vector<Conditional> m_conditionals;
    int m_line_delta = 0;
    int m_file = 0;
    bool m_fatal = false;
    // A token that is not a directive's has been read.
    bool m_any_text = false;
    bool m_any_directive = false;
    std::size_t m_spent = 0;
};

std::string_view Preprocessor::keep(std::string text)
{
    m_out.strings.push_back(std::move(text));
    return m_out.strings.back();
}

bool Preprocessor::spend(std::size_t tokens, int line)
{
    m_spent += tokens;
    if (m_spent > 4 * most_tokens)
        fatal(line, "macro replacement makes too many tokens");
    return !m_fatal;
}

void Preprocessor::define_number(std::string_view name, int value)
{
    Macro macro;
    macro.predefined = true;
    Token token;
    token.kind = TokenKind::Number;
    token.text = keep(std::to_string(value));
    macro.body.push_back(token);
    m_macros[name] = std::move(macro);
}

void Preprocessor::scan()
{
    // Lines joined where one ends in a backslash; where a line end was
    // taken out is kept so that line numbers stay the source's.
    std::vector<std::size_t> joins;
    m_text = m_source;
    if (m_source.find('\\') != std::string_view::npos) {
        std::string& joined = m_out.joined;
        joined.reserve(m_source.size());
        for (std::size_t i = 0; i < m_source.size(); ++i) {
            if (m_source[i] == '\\' && i + 1 < m_source.size() && (m_source[i + 1] == '\n' || m_source[i + 1] == '\r')) {
                char const first = m_source[i + 1];
                i += 1;
                if (i + 1 < m_source.size() && (m_source[i + 1] == '\n' || m_source[i + 1] == '\r') && m_source[i + 1] != first)
                    i += 1;
                joins.push_back(joined.size());
                continue;
            }
            joined.push_back(m_source[i]);
        }
        m_text = joined;
    }

    std::string_view const text = m_text;
    std::size_t next_join = 0;
    int line = 1;
    bool space = false;
    bool too_long = false;
    std::size_t const longest_name = m_options.language == Language::WebGL1 ? 256 : 1024;
    std::size_t i = 0;
    auto const add = [&](TokenKind kind, std::size_t from, std::size_t to, Punct punct = Punct::LeftParen) {
        Token token;
        token.kind = kind;
        token.punct = punct;
        token.space_before = space;
        token.line = line;
        token.text = text.substr(from, to - from);
        m_input.push_back(token);
        space = false;
    };
    while (i < text.size() && !m_fatal) {
        while (next_join < joins.size() && joins[next_join] <= i) {
            ++line;
            ++next_join;
        }
        if (m_input.size() >= most_tokens) {
            fatal(line, "the source is too long");
            break;
        }
        char const c = text[i];
        if (c == '\n' || c == '\r') {
            std::size_t const from = i;
            ++i;
            if (i < text.size() && (text[i] == '\n' || text[i] == '\r') && text[i] != c)
                ++i;
            add(TokenKind::Newline, from, i);
            ++line;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\v' || c == '\f') {
            space = true;
            ++i;
            continue;
        }
        if (c == '/' && i + 1 < text.size() && text[i + 1] == '/') {
            while (i < text.size() && text[i] != '\n' && text[i] != '\r')
                ++i;
            space = true;
            continue;
        }
        if (c == '/' && i + 1 < text.size() && text[i + 1] == '*') {
            int const start = line;
            i += 2;
            bool closed = false;
            while (i < text.size()) {
                if (text[i] == '*' && i + 1 < text.size() && text[i + 1] == '/') {
                    i += 2;
                    closed = true;
                    break;
                }
                if (text[i] == '\n' || text[i] == '\r') {
                    char const first = text[i];
                    if (i + 1 < text.size() && (text[i + 1] == '\n' || text[i + 1] == '\r') && text[i + 1] != first)
                        ++i;
                    ++line;
                }
                ++i;
            }
            if (!closed)
                error(start, "a comment is never closed");
            space = true;
            continue;
        }
        if (is_letter(c)) {
            std::size_t const from = i;
            while (i < text.size() && (is_letter(text[i]) || is_digit(text[i])))
                ++i;
            // WebGL holds every name, a macro's too, to a length.
            if (i - from > longest_name && !too_long) {
                error(line, "a name is longer than " + std::to_string(longest_name) + " characters");
                too_long = true;
            }
            add(TokenKind::Identifier, from, i);
            continue;
        }
        if (is_digit(c) || (c == '.' && i + 1 < text.size() && is_digit(text[i + 1]))) {
            std::size_t const from = i;
            if (c == '0' && i + 1 < text.size() && (text[i + 1] == 'x' || text[i + 1] == 'X')) {
                i += 2;
                while (i < text.size() && is_hex_digit(text[i]))
                    ++i;
            } else {
                while (i < text.size() && is_digit(text[i]))
                    ++i;
                if (i < text.size() && text[i] == '.') {
                    ++i;
                    while (i < text.size() && is_digit(text[i]))
                        ++i;
                }
                if (i < text.size() && (text[i] == 'e' || text[i] == 'E')) {
                    std::size_t after = i + 1;
                    if (after < text.size() && (text[after] == '+' || text[after] == '-'))
                        ++after;
                    if (after < text.size() && is_digit(text[after])) {
                        i = after;
                        while (i < text.size() && is_digit(text[i]))
                            ++i;
                    }
                }
            }
            // Whatever letters follow are part of it, right or wrong.
            while (i < text.size() && (is_letter(text[i]) || is_digit(text[i])))
                ++i;
            add(TokenKind::Number, from, i);
            continue;
        }
        bool matched = false;
        for (PunctText const& entry : punctuators) {
            if (text.substr(i, entry.text.size()) == entry.text) {
                add(TokenKind::Punctuator, i, i + entry.text.size(), entry.punct);
                i += entry.text.size();
                matched = true;
                break;
            }
        }
        if (matched)
            continue;
        // A fault only where the parser meets it: a macro never used and a
        // group never read may hold anything.
        add(TokenKind::Stray, i, i + 1);
        ++i;
    }
    Token end;
    end.kind = TokenKind::End;
    end.line = line;
    m_input.push_back(end);
}

bool Preprocessor::run()
{
    if (m_source.size() > largest_source) {
        m_log.error(0, "the source is too long");
        return false;
    }
    scan();
    if (m_fatal)
        return false;

    Macro line_macro;
    line_macro.predefined = true;
    line_macro.special = Special::Line;
    m_macros["__LINE__"] = line_macro;
    Macro file_macro;
    file_macro.predefined = true;
    file_macro.special = Special::File;
    m_macros["__FILE__"] = file_macro;
    define_number("GL_ES", 1);
    define_number("GL_FRAGMENT_PRECISION_HIGH", 1);
    define_number("__VERSION__", 100);
    if (m_options.extensions.standard_derivatives)
        define_number("GL_OES_standard_derivatives", 1);
    if (m_options.extensions.frag_depth)
        define_number("GL_EXT_frag_depth", 1);
    if (m_options.extensions.draw_buffers)
        define_number("GL_EXT_draw_buffers", 1);
    if (m_options.extensions.shader_texture_lod)
        define_number("GL_EXT_shader_texture_lod", 1);

    std::size_t at = 0;
    while (!m_fatal) {
        Token const& token = m_input[at];
        if (token.kind == TokenKind::End)
            break;
        if (token.kind == TokenKind::Newline) {
            ++at;
            continue;
        }
        if (token.is(Punct::Hash)) {
            ++at;
            directive(at);
            continue;
        }
        if (!active()) {
            while (m_input[at].kind != TokenKind::End && m_input[at].kind != TokenKind::Newline)
                ++at;
            continue;
        }
        m_any_text = true;
        Input input { &m_input, at, m_input.size(), true };
        expand(input, m_out.tokens, 0);
        at = input.at;
    }
    if (!m_conditionals.empty() && !m_fatal)
        error(m_input.back().line, "an #if is never ended by #endif");
    Token end;
    end.kind = TokenKind::End;
    end.line = m_input.back().line + m_line_delta;
    m_out.tokens.push_back(end);
    return !m_fatal;
}

void Preprocessor::directive(std::size_t& at)
{
    int const line = m_input[at].line;
    std::string_view name;
    if (m_input[at].kind == TokenKind::Identifier) {
        name = m_input[at].text;
        ++at;
    } else if (m_input[at].kind != TokenKind::Newline && m_input[at].kind != TokenKind::End) {
        // Not a directive's name: the line is read past and, where lines
        // are being read, said to be wrong.
        name = "?";
    }
    std::vector<Token> rest;
    while (m_input[at].kind != TokenKind::Newline && m_input[at].kind != TokenKind::End) {
        rest.push_back(m_input[at]);
        ++at;
    }
    if (m_input[at].kind == TokenKind::Newline)
        ++at;
    bool const first = !m_any_directive && !m_any_text;
    if (!name.empty())
        m_any_directive = true;

    if (name == "if" || name == "ifdef" || name == "ifndef") {
        if (m_conditionals.size() >= static_cast<std::size_t>(deepest_nesting)) {
            fatal(line, "#if is nested too deep");
            return;
        }
        Conditional conditional;
        conditional.parent_active = active();
        if (conditional.parent_active) {
            bool truth = false;
            if (name == "if") {
                truth = condition(rest, line);
            } else {
                if (rest.size() != 1 || rest[0].kind != TokenKind::Identifier)
                    error(line, "#ifdef and #ifndef take one name");
                else
                    truth = (m_macros.find(rest[0].text) != m_macros.end()) == (name == "ifdef");
            }
            conditional.active = truth;
            conditional.taken = truth;
        }
        m_conditionals.push_back(conditional);
        return;
    }
    if (name == "elif" || name == "else" || name == "endif") {
        if (m_conditionals.empty()) {
            error(line, "this directive has no #if before it");
            return;
        }
        Conditional& conditional = m_conditionals.back();
        if (name == "endif") {
            if (!rest.empty() && conditional.parent_active)
                error(line, "#endif takes nothing after it");
            m_conditionals.pop_back();
            return;
        }
        if (conditional.seen_else) {
            error(line, "this directive comes after the #else of its #if");
            conditional.active = false;
            return;
        }
        if (name == "else") {
            if (!rest.empty() && conditional.parent_active)
                error(line, "#else takes nothing after it");
            conditional.seen_else = true;
            conditional.active = conditional.parent_active && !conditional.taken;
            conditional.taken = true;
            return;
        }
        if (conditional.parent_active && !conditional.taken) {
            conditional.active = condition(rest, line);
            conditional.taken = conditional.active;
        } else {
            conditional.active = false;
        }
        return;
    }
    if (!active() || name.empty())
        return;
    if (name == "define") {
        do_define(rest, line);
    } else if (name == "undef") {
        do_undef(rest, line);
    } else if (name == "error") {
        std::string message = "#error";
        for (Token const& token : rest) {
            message += ' ';
            message += token.text;
        }
        error(line, message);
    } else if (name == "pragma") {
        do_pragma(rest);
    } else if (name == "extension") {
        do_extension(rest, line);
    } else if (name == "version") {
        do_version(rest, line, first);
    } else if (name == "line") {
        do_line(rest, line);
    } else {
        error(line, "this is not a directive");
    }
}

void Preprocessor::do_define(std::vector<Token> const& rest, int line)
{
    if (rest.empty() || rest[0].kind != TokenKind::Identifier) {
        error(line, "#define takes a name");
        return;
    }
    std::string_view const name = rest[0].text;
    if (auto const found = m_macros.find(name); found != m_macros.end() && found->second.predefined) {
        error(line, "a predefined macro is not to be defined again");
        return;
    }
    if (name == "defined") {
        error(line, "'defined' is not a macro's name");
        return;
    }
    if (name.starts_with("GL_")) {
        error(line, "a macro's name may not begin with GL_");
        return;
    }
    if (name.find("__") != std::string_view::npos)
        warning(line, "a macro's name with two underscores in a row is reserved");
    Macro macro;
    std::size_t at = 1;
    if (rest.size() > 1 && rest[1].is(Punct::LeftParen) && !rest[1].space_before) {
        macro.function_like = true;
        at = 2;
        bool closed = false;
        if (at < rest.size() && rest[at].is(Punct::RightParen)) {
            closed = true;
            ++at;
        }
        while (!closed && at < rest.size()) {
            if (rest[at].kind != TokenKind::Identifier)
                break;
            if (std::find(macro.parameters.begin(), macro.parameters.end(), rest[at].text) != macro.parameters.end()) {
                error(line, "a macro's parameter is named twice");
                return;
            }
            macro.parameters.push_back(rest[at].text);
            ++at;
            if (at < rest.size() && rest[at].is(Punct::RightParen)) {
                closed = true;
                ++at;
                break;
            }
            if (at >= rest.size() || !rest[at].is(Punct::Comma))
                break;
            ++at;
        }
        if (!closed) {
            error(line, "a macro's parameters are not well formed");
            return;
        }
    }
    macro.body.assign(rest.begin() + static_cast<std::ptrdiff_t>(at), rest.end());
    if (!macro.body.empty() && (macro.body.front().is(Punct::HashHash) || macro.body.back().is(Punct::HashHash))) {
        error(line, "## has nothing on one side of it");
        return;
    }
    if (auto const found = m_macros.find(name); found != m_macros.end()) {
        Macro const& old = found->second;
        bool same = old.function_like == macro.function_like && old.parameters == macro.parameters && old.body.size() == macro.body.size();
        for (std::size_t i = 0; same && i < macro.body.size(); ++i)
            same = old.body[i].text == macro.body[i].text && (i == 0 || old.body[i].space_before == macro.body[i].space_before);
        if (!same)
            error(line, "a macro is defined again as something else");
        return;
    }
    m_macros.emplace(name, std::move(macro));
}

void Preprocessor::do_undef(std::vector<Token> const& rest, int line)
{
    if (rest.size() != 1 || rest[0].kind != TokenKind::Identifier) {
        error(line, "#undef takes one name");
        return;
    }
    auto const found = m_macros.find(rest[0].text);
    if (found != m_macros.end() && found->second.predefined) {
        error(line, "a predefined macro is not to be undefined");
        return;
    }
    if (rest[0].text.starts_with("GL_")) {
        error(line, "a macro's name may not begin with GL_");
        return;
    }
    if (found != m_macros.end())
        m_macros.erase(found);
}

void Preprocessor::do_pragma(std::vector<Token> const& rest)
{
    // #pragma STDGL invariant(all) is the one the language gives a meaning.
    if (rest.size() == 5 && rest[0].text == "STDGL" && rest[1].text == "invariant" && rest[2].is(Punct::LeftParen)
        && rest[3].text == "all" && rest[4].is(Punct::RightParen))
        m_out.invariant_all = true;
}

void Preprocessor::do_extension(std::vector<Token> const& rest, int line)
{
    if (rest.size() != 3 || rest[0].kind != TokenKind::Identifier || !rest[1].is(Punct::Colon) || rest[2].kind != TokenKind::Identifier) {
        error(line, "#extension takes a name, a colon and what to do");
        return;
    }
    std::string_view const name = rest[0].text;
    std::string_view const behavior = rest[2].text;
    if (behavior != "require" && behavior != "enable" && behavior != "warn" && behavior != "disable") {
        error(line, "#extension's behavior is require, enable, warn or disable");
        return;
    }
    if (m_any_text) {
        // GLSL ES 3.00 has it as an error; 1.00 shaders have long been let off.
        if (m_out.version >= 300) {
            error(line, "#extension comes after the shader's own text");
            return;
        }
        warning(line, "#extension comes after the shader's own text");
    }
    bool const on = behavior != "disable";
    if (name == "all") {
        if (behavior == "require" || behavior == "enable") {
            error(line, "'all' can be neither required nor enabled");
            return;
        }
        if (!on) {
            m_out.standard_derivatives = false;
            m_out.frag_depth = false;
            m_out.draw_buffers = false;
            m_out.shader_texture_lod = false;
        }
        return;
    }
    // The extensions are GLSL ES 1.00's: 3.00 has what they add in itself.
    bool known = false;
    if (m_out.version == 100) {
        if (name == "GL_OES_standard_derivatives" && m_options.extensions.standard_derivatives) {
            m_out.standard_derivatives = on;
            known = true;
        } else if (name == "GL_EXT_frag_depth" && m_options.extensions.frag_depth) {
            m_out.frag_depth = on;
            known = true;
        } else if (name == "GL_EXT_draw_buffers" && m_options.extensions.draw_buffers) {
            m_out.draw_buffers = on;
            known = true;
        } else if (name == "GL_EXT_shader_texture_lod" && m_options.extensions.shader_texture_lod) {
            m_out.shader_texture_lod = on;
            known = true;
        }
    }
    if (known)
        return;
    if (behavior == "require")
        error(line, std::string("the extension ") + std::string(name) + " is not supported");
    else
        warning(line, std::string("the extension ") + std::string(name) + " is not supported");
}

void Preprocessor::do_version(std::vector<Token> const& rest, int line, bool first)
{
    if (!first) {
        error(line, "#version comes before everything else");
        return;
    }
    std::uint32_t number = 0;
    bool is_unsigned = false;
    if (rest.empty() || rest[0].kind != TokenKind::Number || !parse_integer(rest[0].text, number, is_unsigned) || is_unsigned) {
        error(line, "#version takes a number");
        return;
    }
    if (number == 100 && rest.size() == 1) {
        m_out.version = 100;
        return;
    }
    if (number == 300 && rest.size() == 2 && rest[1].text == "es") {
        if (m_options.language != Language::WebGL2) {
            error(line, "GLSL ES 3.00 needs a WebGL 2 context");
            return;
        }
        if (line != 1) {
            error(line, "#version 300 es is on a shader's first line");
            return;
        }
        m_out.version = 300;
        define_number("__VERSION__", 300);
        return;
    }
    error(line, "the version is 100 or 300 es");
}

void Preprocessor::do_line(std::vector<Token> const& rest, int line)
{
    std::vector<Token> expanded;
    Input input { &rest, 0, rest.size(), false };
    expand(input, expanded, 0);
    // One expression for the line and, after it, one for the source.
    Evaluation e { expanded, 0, line, expanded.empty() };
    std::int32_t const number = e.failed ? 0 : evaluate(e, 0, false, 0);
    bool const has_file = !e.failed && e.at < expanded.size();
    std::int32_t const file = has_file ? evaluate(e, 0, false, 0) : 0;
    if (e.failed || e.at != expanded.size() || number < 0 || file < 0) {
        if (!e.failed || expanded.empty())
            error(line, "#line takes a line number and may take a source number");
        return;
    }
    // The line after the directive is `number`: what the conformance
    // suites hold both versions of the language to.
    m_line_delta = number - (line + 1);
    if (has_file)
        m_file = file;
}

bool Preprocessor::condition(std::vector<Token> const& rest, int line)
{
    // `defined name` and `defined(name)` are answered before any macro is
    // replaced.
    std::vector<Token> answered;
    for (std::size_t i = 0; i < rest.size(); ++i) {
        if (rest[i].kind == TokenKind::Identifier && rest[i].text == "defined") {
            std::size_t at = i + 1;
            bool const parens = at < rest.size() && rest[at].is(Punct::LeftParen);
            if (parens)
                ++at;
            if (at >= rest.size() || rest[at].kind != TokenKind::Identifier || (parens && (at + 1 >= rest.size() || !rest[at + 1].is(Punct::RightParen)))) {
                error(line, "'defined' takes a name");
                return false;
            }
            Token token = rest[i];
            token.kind = TokenKind::Number;
            token.text = m_macros.find(rest[at].text) != m_macros.end() ? "1" : "0";
            answered.push_back(token);
            i = parens ? at + 1 : at;
            continue;
        }
        answered.push_back(rest[i]);
    }
    std::vector<Token> expanded;
    Input input { &answered, 0, answered.size(), false };
    expand(input, expanded, 0);
    if (m_fatal)
        return false;
    if (expanded.empty()) {
        error(line, "#if takes an expression");
        return false;
    }
    Evaluation e { expanded, 0, line, false };
    std::int32_t const value = evaluate(e, 0, false, 0);
    if (!e.failed && e.at != expanded.size()) {
        error(line, "an #if's expression is not well formed");
        return false;
    }
    return !e.failed && value != 0;
}

// The binary operators of an #if by how tightly they bind, loosest first.
struct Level {
    Punct punct;
    int level;
};

constexpr Level levels[] = {
    { Punct::OrOr, 1 },
    { Punct::AndAnd, 2 },
    { Punct::Pipe, 3 },
    { Punct::Caret, 4 },
    { Punct::Amp, 5 },
    { Punct::EqualEqual, 6 },
    { Punct::NotEqual, 6 },
    { Punct::Less, 7 },
    { Punct::Greater, 7 },
    { Punct::LessEqual, 7 },
    { Punct::GreaterEqual, 7 },
    { Punct::ShiftLeft, 8 },
    { Punct::ShiftRight, 8 },
    { Punct::Plus, 9 },
    { Punct::Minus, 9 },
    { Punct::Star, 10 },
    { Punct::Slash, 10 },
    { Punct::Percent, 10 },
};

std::int32_t Preprocessor::evaluate_unary(Evaluation& e, bool skip, int depth)
{
    if (depth > deepest_nesting || e.at >= e.tokens.size()) {
        if (!e.failed)
            error(e.line, "an #if's expression is not well formed");
        e.failed = true;
        return 0;
    }
    Token const& token = e.tokens[e.at];
    if (token.kind == TokenKind::Number) {
        ++e.at;
        std::uint32_t value = 0;
        bool is_unsigned = false;
        if (!parse_integer(token.text, value, is_unsigned) || is_unsigned) {
            if (!e.failed)
                error(e.line, "an #if's expression takes whole numbers only");
            e.failed = true;
            return 0;
        }
        return static_cast<std::int32_t>(value);
    }
    if (token.kind == TokenKind::Identifier) {
        ++e.at;
        // A name that is no macro has no value, unless the part it is in
        // is never worked out.
        if (!skip) {
            if (!e.failed)
                error(e.line, std::string("'") + std::string(token.text) + "' is not defined in this #if");
            e.failed = true;
        }
        return 0;
    }
    if (token.is(Punct::LeftParen)) {
        ++e.at;
        std::int32_t const value = evaluate(e, 0, skip, depth + 1);
        if (e.at >= e.tokens.size() || !e.tokens[e.at].is(Punct::RightParen)) {
            if (!e.failed)
                error(e.line, "an #if's expression is not well formed");
            e.failed = true;
            return 0;
        }
        ++e.at;
        return value;
    }
    if (token.is(Punct::Plus) || token.is(Punct::Minus) || token.is(Punct::Tilde) || token.is(Punct::Bang)) {
        ++e.at;
        std::uint32_t const value = static_cast<std::uint32_t>(evaluate_unary(e, skip, depth + 1));
        if (token.is(Punct::Minus))
            return static_cast<std::int32_t>(0u - value);
        if (token.is(Punct::Tilde))
            return static_cast<std::int32_t>(~value);
        if (token.is(Punct::Bang))
            return value == 0 ? 1 : 0;
        return static_cast<std::int32_t>(value);
    }
    if (!e.failed)
        error(e.line, "an #if's expression is not well formed");
    e.failed = true;
    return 0;
}

std::int32_t Preprocessor::evaluate(Evaluation& e, int level, bool skip, int depth)
{
    std::int32_t left = evaluate_unary(e, skip, depth);
    while (!e.failed && e.at < e.tokens.size()) {
        Token const& token = e.tokens[e.at];
        int found = 0;
        if (token.kind == TokenKind::Punctuator) {
            for (Level const& entry : levels) {
                if (entry.punct == token.punct)
                    found = entry.level;
            }
        }
        if (found == 0 || found <= level)
            break;
        ++e.at;
        Punct const op = token.punct;
        bool const skip_right = skip || (op == Punct::OrOr && left != 0) || (op == Punct::AndAnd && left == 0);
        std::int32_t const right = evaluate(e, found, skip_right, depth + 1);
        std::uint32_t const a = static_cast<std::uint32_t>(left);
        std::uint32_t const b = static_cast<std::uint32_t>(right);
        switch (op) {
        case Punct::OrOr:
            left = (left != 0 || right != 0) ? 1 : 0;
            break;
        case Punct::AndAnd:
            left = (left != 0 && right != 0) ? 1 : 0;
            break;
        case Punct::Pipe:
            left = static_cast<std::int32_t>(a | b);
            break;
        case Punct::Caret:
            left = static_cast<std::int32_t>(a ^ b);
            break;
        case Punct::Amp:
            left = static_cast<std::int32_t>(a & b);
            break;
        case Punct::EqualEqual:
            left = left == right;
            break;
        case Punct::NotEqual:
            left = left != right;
            break;
        case Punct::Less:
            left = left < right;
            break;
        case Punct::Greater:
            left = left > right;
            break;
        case Punct::LessEqual:
            left = left <= right;
            break;
        case Punct::GreaterEqual:
            left = left >= right;
            break;
        case Punct::ShiftLeft:
            left = (b < 32) ? static_cast<std::int32_t>(a << b) : 0;
            break;
        case Punct::ShiftRight:
            left = (b < 32) ? (left >> b) : (left < 0 ? -1 : 0);
            break;
        case Punct::Plus:
            left = static_cast<std::int32_t>(a + b);
            break;
        case Punct::Minus:
            left = static_cast<std::int32_t>(a - b);
            break;
        case Punct::Star:
            left = static_cast<std::int32_t>(a * b);
            break;
        case Punct::Slash:
        case Punct::Percent:
            if (right == 0) {
                if (!skip) {
                    if (!e.failed)
                        error(e.line, "an #if's expression divides by zero");
                    e.failed = true;
                }
                left = 0;
            } else if (left == INT32_MIN && right == -1) {
                left = op == Punct::Slash ? INT32_MIN : 0;
            } else {
                left = op == Punct::Slash ? left / right : left % right;
            }
            break;
        default:
            break;
        }
    }
    return left;
}

// `left ## right` in a macro's replacement becomes the one token the two
// spell together.
bool Preprocessor::paste(std::vector<Token>& body, int line)
{
    std::vector<Token> out;
    for (std::size_t i = 0; i < body.size(); ++i) {
        if (body[i].is(Punct::HashHash) && !out.empty() && i + 1 < body.size()) {
            Token& left = out.back();
            std::string text(left.text);
            text += body[i + 1].text;
            ++i;
            Token token = left;
            token.no_expand = false;
            token.text = keep(std::move(text));
            std::string_view const joined = token.text;
            bool good = !joined.empty();
            if (good && is_letter(joined[0])) {
                token.kind = TokenKind::Identifier;
                good = std::all_of(joined.begin(), joined.end(), [](char c) { return is_letter(c) || is_digit(c); });
            } else if (good && (is_digit(joined[0]) || joined[0] == '.')) {
                token.kind = TokenKind::Number;
                good = std::all_of(joined.begin(), joined.end(), [](char c) { return is_letter(c) || is_digit(c) || c == '.' || c == '+' || c == '-'; });
                if (joined == ".")
                    good = false;
            } else if (good) {
                good = false;
            }
            if (!good) {
                for (PunctText const& entry : punctuators) {
                    if (entry.text == joined) {
                        token.kind = TokenKind::Punctuator;
                        token.punct = entry.punct;
                        good = true;
                        break;
                    }
                }
            }
            if (!good) {
                error(line, "## does not make one token of its two sides");
                return false;
            }
            left = token;
            continue;
        }
        out.push_back(body[i]);
    }
    body = std::move(out);
    return true;
}

void Preprocessor::expand(Input& input, std::vector<Token>& out, int depth)
{
    std::vector<Frame> frames;
    // The next token: of what is being replaced first, then of the input.
    auto const next = [&](Token& token) -> bool {
        while (!frames.empty()) {
            Frame& frame = frames.back();
            if (frame.at < frame.tokens.size()) {
                token = frame.tokens[frame.at++];
                return true;
            }
            if (frame.macro)
                frame.macro->active = false;
            frames.pop_back();
        }
        while (input.at < input.end) {
            Token const& from = (*input.tokens)[input.at];
            if (from.kind == TokenKind::End)
                return false;
            if (from.kind == TokenKind::Newline) {
                ++input.at;
                // A directive on the next line ends this run of text.
                if (input.lines && input.at < input.end && (*input.tokens)[input.at].is(Punct::Hash))
                    return false;
                continue;
            }
            token = from;
            ++input.at;
            return true;
        }
        return false;
    };
    auto const left_paren_follows = [&]() -> bool {
        for (std::size_t i = frames.size(); i-- > 0;) {
            if (frames[i].at < frames[i].tokens.size())
                return frames[i].tokens[frames[i].at].is(Punct::LeftParen);
        }
        for (std::size_t at = input.at; at < input.end; ++at) {
            Token const& from = (*input.tokens)[at];
            if (from.kind == TokenKind::Newline) {
                if (input.lines && at + 1 < input.end && (*input.tokens)[at + 1].is(Punct::Hash))
                    return false;
                continue;
            }
            return from.is(Punct::LeftParen);
        }
        return false;
    };

    Token token;
    while (!m_fatal && next(token)) {
        if (!spend(1, token.line))
            break;
        if (token.kind != TokenKind::Identifier || token.no_expand) {
            if (input.lines)
                token.line += m_line_delta;
            out.push_back(token);
            continue;
        }
        auto const found = m_macros.find(token.text);
        if (found == m_macros.end()) {
            if (input.lines)
                token.line += m_line_delta;
            out.push_back(token);
            continue;
        }
        Macro& macro = found->second;
        if (macro.active) {
            token.no_expand = true;
            if (input.lines)
                token.line += m_line_delta;
            out.push_back(token);
            continue;
        }
        if (macro.special != Special::None) {
            Token number = token;
            number.kind = TokenKind::Number;
            number.text = keep(std::to_string(macro.special == Special::Line ? token.line + m_line_delta : m_file));
            if (input.lines)
                number.line += m_line_delta;
            out.push_back(number);
            continue;
        }
        if (!macro.function_like) {
            Frame frame;
            frame.tokens = macro.body;
            for (Token& part : frame.tokens)
                part.line = token.line;
            if (!spend(frame.tokens.size(), token.line))
                break;
            if (!paste(frame.tokens, token.line))
                continue;
            frame.macro = &macro;
            macro.active = true;
            frames.push_back(std::move(frame));
            continue;
        }
        if (!left_paren_follows()) {
            if (input.lines)
                token.line += m_line_delta;
            out.push_back(token);
            continue;
        }
        Token part;
        next(part);
        std::vector<std::vector<Token>> arguments(1);
        int parens = 0;
        bool closed = false;
        while (next(part)) {
            if (!spend(1, token.line))
                break;
            if (part.is(Punct::LeftParen)) {
                ++parens;
            } else if (part.is(Punct::RightParen)) {
                if (parens == 0) {
                    closed = true;
                    break;
                }
                --parens;
            } else if (part.is(Punct::Comma) && parens == 0) {
                arguments.emplace_back();
                continue;
            }
            arguments.back().push_back(part);
        }
        if (m_fatal)
            break;
        if (!closed) {
            error(token.line, "a macro's arguments are never closed");
            break;
        }
        // What replaces the call is on the line the call ends on: what
        // __LINE__ in a macro's own text gives.
        int const end_line = part.line;
        if (macro.parameters.empty() && arguments.size() == 1 && arguments[0].empty())
            arguments.clear();
        if (arguments.size() != macro.parameters.size()) {
            error(token.line, "a macro is given the wrong number of arguments");
            continue;
        }
        if (depth >= 64) {
            fatal(token.line, "macros are nested too deep");
            break;
        }
        // Each argument has its own macros replaced before it is put in,
        // except beside a ##, where it goes in as written.
        std::vector<std::vector<Token>> replaced(arguments.size());
        std::vector<bool> done(arguments.size(), false);
        Frame frame;
        for (std::size_t i = 0; i < macro.body.size() && !m_fatal; ++i) {
            Token const& from = macro.body[i];
            std::size_t which = macro.parameters.size();
            if (from.kind == TokenKind::Identifier) {
                for (std::size_t p = 0; p < macro.parameters.size(); ++p) {
                    if (macro.parameters[p] == from.text)
                        which = p;
                }
            }
            if (which == macro.parameters.size()) {
                frame.tokens.push_back(from);
                frame.tokens.back().line = end_line;
                continue;
            }
            bool const beside_paste = (i > 0 && macro.body[i - 1].is(Punct::HashHash)) || (i + 1 < macro.body.size() && macro.body[i + 1].is(Punct::HashHash));
            std::vector<Token> const* source = &arguments[which];
            if (!beside_paste) {
                if (!done[which]) {
                    Input argument { &arguments[which], 0, arguments[which].size(), false };
                    expand(argument, replaced[which], depth + 1);
                    done[which] = true;
                }
                source = &replaced[which];
            }
            if (!spend(source->size(), token.line))
                break;
            if (beside_paste && source->empty()) {
                // Nothing to join: an empty name stands in and joins as nothing.
                Token empty;
                empty.kind = TokenKind::Identifier;
                empty.line = end_line;
                frame.tokens.push_back(empty);
                continue;
            }
            for (Token const& given : *source) {
                frame.tokens.push_back(given);
                frame.tokens.back().line = end_line;
            }
        }
        if (m_fatal)
            break;
        if (!paste(frame.tokens, token.line))
            continue;
        std::erase_if(frame.tokens, [](Token const& t) { return t.kind == TokenKind::Identifier && t.text.empty(); });
        frame.macro = &macro;
        macro.active = true;
        frames.push_back(std::move(frame));
    }
    for (Frame& frame : frames) {
        if (frame.macro)
            frame.macro->active = false;
    }
}

}

bool preprocess(std::string_view source, Options const& options, Log& log, Preprocessed& out)
{
    Preprocessor preprocessor(source, options, log, out);
    return preprocessor.run();
}

bool parse_integer(std::string_view text, std::uint32_t& value, bool& is_unsigned)
{
    is_unsigned = false;
    if (!text.empty() && (text.back() == 'u' || text.back() == 'U')) {
        is_unsigned = true;
        text.remove_suffix(1);
    }
    if (text.empty())
        return false;
    std::uint64_t result = 0;
    if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        for (char const c : text.substr(2)) {
            if (!is_hex_digit(c))
                return false;
            std::uint32_t const digit = is_digit(c) ? static_cast<std::uint32_t>(c - '0') : static_cast<std::uint32_t>((c | 0x20) - 'a' + 10);
            result = result * 16 + digit;
            if (result > 0xffffffffu)
                return false;
        }
    } else if (text[0] == '0') {
        for (char const c : text.substr(1)) {
            if (c < '0' || c > '7')
                return false;
            result = result * 8 + static_cast<std::uint32_t>(c - '0');
            if (result > 0xffffffffu)
                return false;
        }
    } else {
        for (char const c : text) {
            if (!is_digit(c))
                return false;
            result = result * 10 + static_cast<std::uint32_t>(c - '0');
            if (result > 0xffffffffu)
                return false;
        }
    }
    value = static_cast<std::uint32_t>(result);
    return true;
}

}
