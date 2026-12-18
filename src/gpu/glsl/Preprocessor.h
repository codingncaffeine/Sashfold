#pragma once

// A shader's source turned into the tokens the parser reads: comments
// gone, lines joined at a backslash, the directives obeyed and every macro
// replaced by what it stands for.

#include "gpu/glsl/Tree.h"

#include <deque>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::gpu::glsl {

enum class TokenKind : std::uint8_t {
    End,
    Identifier,
    Number,
    Punctuator,
    // The end of a line: only the preprocessor sees these.
    Newline,
    // A character the language has no use for.
    Stray,
};

enum class Punct : std::uint8_t {
    LeftParen,
    RightParen,
    LeftBracket,
    RightBracket,
    LeftBrace,
    RightBrace,
    Dot,
    Comma,
    Semicolon,
    Colon,
    Question,
    Plus,
    Minus,
    Star,
    Slash,
    Percent,
    Increment,
    Decrement,
    Less,
    Greater,
    LessEqual,
    GreaterEqual,
    EqualEqual,
    NotEqual,
    AndAnd,
    OrOr,
    XorXor,
    Bang,
    Tilde,
    Amp,
    Pipe,
    Caret,
    ShiftLeft,
    ShiftRight,
    Equal,
    PlusEqual,
    MinusEqual,
    StarEqual,
    SlashEqual,
    PercentEqual,
    ShiftLeftEqual,
    ShiftRightEqual,
    AmpEqual,
    PipeEqual,
    CaretEqual,
    Hash,
    HashHash,
};

struct Token {
    TokenKind kind = TokenKind::End;
    Punct punct = Punct::LeftParen;
    // White space came before it on its line.
    bool space_before = false;
    // The name of a macro met inside its own replacement: never replaced.
    bool no_expand = false;
    int line = 0;
    std::string_view text;

    bool is(Punct which) const { return kind == TokenKind::Punctuator && punct == which; }
};

struct Preprocessed {
    // Ends with an End token.
    std::vector<Token> tokens;
    int version = 100;
    bool invariant_all = false;
    // What #extension has turned on.
    bool standard_derivatives = false;
    bool frag_depth = false;
    bool draw_buffers = false;
    bool shader_texture_lod = false;
    // What the tokens' text is kept in when it is not the source's own.
    std::deque<std::string> strings;
    std::string joined;
};

// The source is the caller's and must outlive `out`. False when reading on
// is pointless; faults are in the log either way.
bool preprocess(std::string_view source, Stage stage, Options const& options, Log& log, Preprocessed& out);

// A number as an integer constant has it: decimal, octal (a leading 0) or
// hexadecimal. `is_unsigned` when it ends in u or U. False when it is not
// one or does not fit in 32 bits.
bool parse_integer(std::string_view text, std::uint32_t& value, bool& is_unsigned);

}
