// Lexical layer of the text format (text/lexical.rst, text/values.rst):
// tokens, strings, identifiers and number literals.

#include "WastInternal.h"

#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace sashfold::wast::detail {

namespace {

bool is_idchar(unsigned char c)
{
    if (c < 0x21 || c > 0x7e)
        return false;
    switch (c) {
    case '"':
    case ',':
    case ';':
    case '(':
    case ')':
    case '[':
    case ']':
    case '{':
    case '}':
        return false;
    default:
        return true;
    }
}

bool is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

int hex_value(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

void append_utf8(std::string& out, std::uint32_t cp)
{
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xc0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3f));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xe0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3f));
        out += static_cast<char>(0x80 | (cp & 0x3f));
    } else {
        out += static_cast<char>(0xf0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3f));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3f));
        out += static_cast<char>(0x80 | (cp & 0x3f));
    }
}

// Length of the UTF-8 sequence at s[i], or 0 when it is not well-formed.
std::size_t utf8_length(std::string_view s, std::size_t i)
{
    auto b = [&](std::size_t k) -> unsigned { return k < s.size() ? static_cast<unsigned char>(s[k]) : 0u; };
    unsigned c = b(i);
    if (c < 0x80)
        return 1;
    auto cont = [&](std::size_t k) { return k < s.size() && (b(k) & 0xc0) == 0x80; };
    if (c >= 0xc2 && c <= 0xdf)
        return cont(i + 1) ? 2 : 0;
    if (c >= 0xe0 && c <= 0xef) {
        if (!cont(i + 1) || !cont(i + 2))
            return 0;
        unsigned c1 = b(i + 1);
        if (c == 0xe0 && c1 < 0xa0)
            return 0;
        if (c == 0xed && c1 >= 0xa0)
            return 0;
        return 3;
    }
    if (c >= 0xf0 && c <= 0xf4) {
        if (!cont(i + 1) || !cont(i + 2) || !cont(i + 3))
            return 0;
        unsigned c1 = b(i + 1);
        if (c == 0xf0 && c1 < 0x90)
            return 0;
        if (c == 0xf4 && c1 >= 0x90)
            return 0;
        return 4;
    }
    return 0;
}

class Lexer {
public:
    explicit Lexer(std::string_view src)
        : s_(src)
    {
    }

    Lexed run()
    {
        Lexed out;
        std::vector<std::uint32_t> stack;
        for (;;) {
            skip_space();
            if (i_ >= s_.size())
                break;
            Token tok;
            tok.line = line_;
            tok.column = column();
            char c = s_[i_];
            if (c == '(') {
                ++i_;
                tok.kind = Token::Kind::LParen;
                stack.push_back(static_cast<std::uint32_t>(out.tokens.size()));
                out.tokens.push_back(std::move(tok));
                out.match.push_back(0);
                continue;
            }
            if (c == ')') {
                ++i_;
                tok.kind = Token::Kind::RParen;
                if (stack.empty())
                    fail(tok.line, tok.column, "unexpected token");
                out.match[stack.back()] = static_cast<std::uint32_t>(out.tokens.size());
                stack.pop_back();
                out.tokens.push_back(std::move(tok));
                out.match.push_back(0);
                continue;
            }
            lex_run(tok);
            out.tokens.push_back(std::move(tok));
            out.match.push_back(0);
        }
        Token eof;
        eof.kind = Token::Kind::Eof;
        eof.line = line_;
        eof.column = column();
        if (!stack.empty()) {
            const Token& open = out.tokens[stack.back()];
            fail(open.line, open.column, "unclosed parenthesis");
        }
        out.tokens.push_back(std::move(eof));
        out.match.push_back(0);
        return out;
    }

private:
    [[noreturn]] void fail(int line, int col, std::string msg)
    {
        throw ParseError{ std::move(msg), line, col };
    }
    [[noreturn]] void fail_here(std::string msg)
    {
        fail(line_, column(), std::move(msg));
    }

    int column() const { return static_cast<int>(i_ - line_start_) + 1; }

    void newline_at(std::size_t pos)
    {
        ++line_;
        line_start_ = pos + 1;
    }

    // White space, comments and annotations.
    void skip_space(bool annotations = true)
    {
        while (i_ < s_.size()) {
            char c = s_[i_];
            if (c == '\n') {
                newline_at(i_);
                ++i_;
            } else if (is_space(c)) {
                ++i_;
            } else if (c == ';' && peek(1) == ';') {
                // A line comment ends at a line feed or a carriage return.
                while (i_ < s_.size() && s_[i_] != '\n' && s_[i_] != '\r')
                    skip_comment_char();
            } else if (c == '(' && peek(1) == ';') {
                skip_block_comment();
            } else if (c == '(' && peek(1) == '@' && annotations) {
                skip_annotation();
            } else {
                break;
            }
        }
    }

    char peek(std::size_t k) const { return i_ + k < s_.size() ? s_[i_ + k] : '\0'; }

    void skip_block_comment()
    {
        int line = line_, col = column();
        i_ += 2;
        int depth = 1;
        while (depth > 0) {
            if (i_ >= s_.size())
                fail(line, col, "unclosed comment");
            char c = s_[i_];
            if (c == '(' && peek(1) == ';') {
                ++depth;
                i_ += 2;
            } else if (c == ';' && peek(1) == ')') {
                --depth;
                i_ += 2;
            } else {
                if (c == '\n') {
                    newline_at(i_);
                    ++i_;
                } else {
                    skip_comment_char();
                }
            }
        }
    }

    // One character of a comment, which must be valid UTF-8.
    void skip_comment_char()
    {
        if (static_cast<unsigned char>(s_[i_]) < 0x80) {
            ++i_;
            return;
        }
        std::size_t n = utf8_length(s_, i_);
        if (n == 0)
            fail_here("malformed UTF-8 encoding");
        i_ += n;
    }

    // `(@id ...)`: a bracketed token sequence treated as white space.
    void skip_annotation()
    {
        int line = line_, col = column();
        i_ += 2;
        // The annotation id: idchars or a string, with no space before it.
        if (i_ < s_.size() && s_[i_] == '"') {
            std::string id;
            lex_string(id);
            if (id.empty())
                fail(line, col, "empty annotation id");
            if (!valid_utf8(id))
                fail(line, col, "malformed UTF-8 encoding");
        } else {
            std::size_t start = i_;
            while (i_ < s_.size() && is_idchar(static_cast<unsigned char>(s_[i_])))
                ++i_;
            if (i_ == start)
                fail(line, col, "empty annotation id");
        }
        // The body: any well-nested token sequence; a nested `(@...` is just
        // a parenthesized sequence here.
        int depth = 1;
        while (depth > 0) {
            skip_space(false);
            if (i_ >= s_.size())
                fail(line, col, "unclosed annotation");
            char c = s_[i_];
            if (c == '(') {
                ++depth;
                ++i_;
            } else if (c == ')') {
                --depth;
                ++i_;
            } else {
                Token ignored;
                lex_run(ignored);
            }
        }
    }

    // A string literal starting at s_[i_] == '"'; appends the decoded bytes.
    void lex_string(std::string& out)
    {
        int line = line_, col = column();
        ++i_;
        for (;;) {
            if (i_ >= s_.size())
                fail(line, col, "unclosed string");
            unsigned char c = static_cast<unsigned char>(s_[i_]);
            if (c == '"') {
                ++i_;
                return;
            }
            if (c == '\n')
                fail(line, col, "unclosed string");
            if (c < 0x20 || c == 0x7f)
                fail_here("illegal control character");
            if (c == '\\') {
                char e = peek(1);
                switch (e) {
                case 't':
                    out += '\t';
                    i_ += 2;
                    continue;
                case 'n':
                    out += '\n';
                    i_ += 2;
                    continue;
                case 'r':
                    out += '\r';
                    i_ += 2;
                    continue;
                case '"':
                    out += '"';
                    i_ += 2;
                    continue;
                case '\'':
                    out += '\'';
                    i_ += 2;
                    continue;
                case '\\':
                    out += '\\';
                    i_ += 2;
                    continue;
                case 'u': {
                    if (peek(2) != '{')
                        fail_here("illegal escape");
                    std::size_t k = i_ + 3;
                    std::uint64_t cp = 0;
                    std::size_t digits = 0;
                    bool last_underscore = false;
                    while (k < s_.size() && s_[k] != '}') {
                        if (s_[k] == '_' && digits > 0 && !last_underscore) {
                            last_underscore = true;
                            ++k;
                            continue;
                        }
                        int h = hex_value(s_[k]);
                        if (h < 0)
                            fail_here("illegal escape");
                        cp = cp * 16 + static_cast<unsigned>(h);
                        if (cp > 0x10ffff)
                            fail_here("illegal escape");
                        ++digits;
                        last_underscore = false;
                        ++k;
                    }
                    if (k >= s_.size() || digits == 0 || last_underscore)
                        fail_here("illegal escape");
                    if (cp >= 0xd800 && cp < 0xe000)
                        fail_here("illegal escape");
                    append_utf8(out, static_cast<std::uint32_t>(cp));
                    i_ = k + 1;
                    continue;
                }
                default: {
                    int h1 = hex_value(e);
                    int h2 = hex_value(peek(2));
                    if (h1 < 0 || h2 < 0)
                        fail_here("illegal escape");
                    out += static_cast<char>(h1 * 16 + h2);
                    i_ += 3;
                    continue;
                }
                }
            }
            if (c >= 0x80) {
                std::size_t n = utf8_length(s_, i_);
                if (n == 0)
                    fail_here("malformed UTF-8 encoding");
                out.append(s_.substr(i_, n));
                i_ += n;
                continue;
            }
            out += static_cast<char>(c);
            ++i_;
        }
    }

    // A maximal run of non-space, non-parenthesis characters, strings
    // included; it ends at white space, a parenthesis or a line comment.
    void lex_run(Token& tok)
    {
        std::size_t start = i_;
        std::string decoded;
        int strings = 0;
        bool plain = true; // only idchars outside strings
        bool string_first = false;
        while (i_ < s_.size()) {
            char c = s_[i_];
            if (is_space(c) || c == '(' || c == ')')
                break;
            if (c == ';' && peek(1) == ';')
                break;
            if (c == '"') {
                if (i_ == start || (i_ == start + 1 && s_[start] == '$'))
                    string_first = true;
                ++strings;
                decoded.clear();
                lex_string(decoded);
                continue;
            }
            unsigned char u = static_cast<unsigned char>(c);
            if (!is_idchar(u)) {
                plain = false;
                // Outside strings and comments the source is ASCII.
                if (u >= 0x80) {
                    if (utf8_length(s_, i_) == 0)
                        fail_here("malformed UTF-8 encoding");
                    fail_here("illegal character");
                }
                if (u < 0x20 || u == 0x7f)
                    fail_here("illegal character");
            }
            ++i_;
        }
        std::string_view run = s_.substr(start, i_ - start);
        if (strings == 1 && string_first && run.front() == '"' && run.back() == '"' && plain) {
            tok.kind = Token::Kind::String;
            tok.text = std::move(decoded);
            return;
        }
        if (strings == 1 && string_first && run.size() >= 3 && run[0] == '$' && run[1] == '"' && run.back() == '"' && plain) {
            // `$"..."`: an identifier whose name is a string; it must be a
            // non-empty valid UTF-8 name.
            if (decoded.empty() || !valid_utf8(decoded)) {
                tok.kind = Token::Kind::Reserved;
                tok.text = std::string(run);
                return;
            }
            tok.kind = Token::Kind::Id;
            tok.text = std::move(decoded);
            return;
        }
        if (strings > 0 || !plain) {
            tok.kind = Token::Kind::Reserved;
            tok.text = std::string(run);
            return;
        }
        if (run[0] == '$') {
            if (run.size() == 1) {
                tok.kind = Token::Kind::Reserved;
                tok.text = std::string(run);
                return;
            }
            tok.kind = Token::Kind::Id;
            tok.text = std::string(run.substr(1));
            return;
        }
        tok.kind = Token::Kind::Atom;
        tok.text = std::string(run);
    }

    std::string_view s_;
    std::size_t i_ = 0;
    int line_ = 1;
    std::size_t line_start_ = 0;
};

// digit (_? digit)* in base 10 or 16; returns the digits without underscores.
std::optional<std::string> clean_digits(std::string_view s, bool hex)
{
    if (s.empty())
        return std::nullopt;
    std::string out;
    bool prev_digit = false;
    for (char c : s) {
        if (c == '_') {
            if (!prev_digit)
                return std::nullopt;
            prev_digit = false;
            continue;
        }
        bool ok = hex ? hex_value(c) >= 0 : (c >= '0' && c <= '9');
        if (!ok)
            return std::nullopt;
        out += c;
        prev_digit = true;
    }
    if (!prev_digit)
        return std::nullopt;
    return out;
}

// An unsigned magnitude in decimal or 0x hex; nullopt on overflow past 2^64-1.
std::optional<std::uint64_t> parse_magnitude(std::string_view s)
{
    bool hex = s.size() > 2 && s[0] == '0' && s[1] == 'x';
    if (hex)
        s.remove_prefix(2);
    auto digits = clean_digits(s, hex);
    if (!digits)
        return std::nullopt;
    std::uint64_t v = 0;
    std::uint64_t base = hex ? 16 : 10;
    for (char c : *digits) {
        std::uint64_t d = static_cast<std::uint64_t>(hex_value(c));
        if (v > (UINT64_MAX - d) / base)
            return std::nullopt;
        v = v * base + d;
    }
    return v;
}

template<typename F>
std::optional<F> parse_float_value(std::string_view text, bool& negative, bool& is_nan, std::uint64_t& payload, bool& has_payload)
{
    negative = false;
    is_nan = false;
    has_payload = false;
    payload = 0;
    std::string_view s = text;
    if (!s.empty() && (s[0] == '+' || s[0] == '-')) {
        negative = s[0] == '-';
        s.remove_prefix(1);
    }
    if (s == "inf")
        return std::numeric_limits<F>::infinity();
    if (s == "nan") {
        is_nan = true;
        return F{};
    }
    if (s.starts_with("nan:0x")) {
        auto digits = clean_digits(s.substr(6), true);
        if (!digits || digits->size() > 16)
            return std::nullopt;
        std::uint64_t v = 0;
        for (char c : *digits)
            v = v * 16 + static_cast<std::uint64_t>(hex_value(c));
        is_nan = true;
        has_payload = true;
        payload = v;
        return F{};
    }
    std::string clean;
    bool hex = s.size() > 2 && s[0] == '0' && s[1] == 'x';
    if (hex) {
        clean = "0x";
        s.remove_prefix(2);
    }
    // mantissa: digits ('.' digits?)?
    std::size_t k = 0;
    auto is_digit = [&](char c) { return hex ? hex_value(c) >= 0 : (c >= '0' && c <= '9'); };
    auto take_digits = [&](std::string& out) -> bool {
        std::size_t start = k;
        while (k < s.size() && (is_digit(s[k]) || s[k] == '_'))
            ++k;
        auto d = clean_digits(s.substr(start, k - start), hex);
        if (!d)
            return false;
        out += *d;
        return true;
    };
    if (!take_digits(clean))
        return std::nullopt;
    if (k < s.size() && s[k] == '.') {
        clean += '.';
        ++k;
        if (k < s.size() && is_digit(s[k])) {
            if (!take_digits(clean))
                return std::nullopt;
        }
    }
    if (k < s.size()) {
        char e = s[k];
        bool exp = hex ? (e == 'p' || e == 'P') : (e == 'e' || e == 'E');
        if (!exp)
            return std::nullopt;
        clean += hex ? 'p' : 'e';
        ++k;
        if (k < s.size() && (s[k] == '+' || s[k] == '-')) {
            clean += s[k];
            ++k;
        }
        std::size_t start = k;
        while (k < s.size() && ((s[k] >= '0' && s[k] <= '9') || s[k] == '_'))
            ++k;
        if (k != s.size())
            return std::nullopt;
        auto d = clean_digits(s.substr(start, k - start), false);
        if (!d)
            return std::nullopt;
        // Clamp absurd exponents so strtod sees a finite digit string; the
        // result saturates the same way.
        if (d->size() > 9)
            *d = "999999999";
        clean += *d;
    }
    errno = 0;
    F v;
    if constexpr (sizeof(F) == 4)
        v = std::strtof(clean.c_str(), nullptr);
    else
        v = std::strtod(clean.c_str(), nullptr);
    if (std::isinf(v))
        return std::nullopt; // overflow: out of range
    return v;
}

} // namespace

bool valid_utf8(std::string_view bytes)
{
    for (std::size_t i = 0; i < bytes.size();) {
        std::size_t n = utf8_length(bytes, i);
        if (n == 0)
            return false;
        i += n;
    }
    return true;
}

Lexed lex(std::string_view source)
{
    return Lexer(source).run();
}

std::optional<std::uint64_t> parse_nat(std::string_view text, std::uint64_t max)
{
    if (text.empty() || text[0] == '+' || text[0] == '-')
        return std::nullopt;
    auto v = parse_magnitude(text);
    if (!v || *v > max)
        return std::nullopt;
    return v;
}

std::optional<std::uint64_t> parse_int(std::string_view text, int bits)
{
    bool negative = false;
    bool sign = false;
    if (!text.empty() && (text[0] == '+' || text[0] == '-')) {
        negative = text[0] == '-';
        sign = true;
        text.remove_prefix(1);
    }
    auto v = parse_magnitude(text);
    if (!v)
        return std::nullopt;
    std::uint64_t umax = bits == 64 ? UINT64_MAX : ((std::uint64_t{ 1 } << bits) - 1);
    std::uint64_t smin_mag = std::uint64_t{ 1 } << (bits - 1);
    if (negative) {
        if (*v > smin_mag)
            return std::nullopt;
        std::uint64_t r = (~*v + 1) & umax;
        return r;
    }
    if (sign && *v > smin_mag - 1)
        return std::nullopt; // `+n` is a signed literal
    if (*v > umax)
        return std::nullopt;
    return *v;
}

std::optional<std::uint32_t> parse_f32(std::string_view text)
{
    bool negative, is_nan, has_payload;
    std::uint64_t payload;
    auto v = parse_float_value<float>(text, negative, is_nan, payload, has_payload);
    if (!v)
        return std::nullopt;
    std::uint32_t bits;
    if (is_nan) {
        if (has_payload && (payload == 0 || payload > 0x7fffff))
            return std::nullopt;
        bits = 0x7f800000u | static_cast<std::uint32_t>(has_payload ? payload : 0x400000u);
    } else {
        std::memcpy(&bits, &*v, 4);
    }
    if (negative)
        bits |= 0x80000000u;
    return bits;
}

std::optional<std::uint64_t> parse_f64(std::string_view text)
{
    bool negative, is_nan, has_payload;
    std::uint64_t payload;
    auto v = parse_float_value<double>(text, negative, is_nan, payload, has_payload);
    if (!v)
        return std::nullopt;
    std::uint64_t bits;
    if (is_nan) {
        if (has_payload && (payload == 0 || payload > 0xfffffffffffffull))
            return std::nullopt;
        bits = 0x7ff0000000000000ull | (has_payload ? payload : 0x8000000000000ull);
    } else {
        std::memcpy(&bits, &*v, 8);
    }
    if (negative)
        bits |= 0x8000000000000000ull;
    return bits;
}

} // namespace sashfold::wast::detail
