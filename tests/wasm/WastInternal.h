#pragma once

// Shared pieces of the WAT/WAST reader (tests/wasm/Wast*.cpp): the token
// stream, the number literal grammar and the module encoder's entry point.

#include "Wast.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::wast::detail {

struct Token {
    enum class Kind : std::uint8_t {
        LParen,
        RParen,
        Atom,     // keyword or number: a run of identifier characters
        Id,       // `$name` or `$"name"`; text holds the name without `$`
        String,   // text holds the decoded bytes
        Reserved, // any other run of characters: malformed wherever it is used
        Eof,
    };
    Kind kind = Kind::Eof;
    int line = 0;
    int column = 0;
    std::string text;
};

struct ParseError {
    std::string message;
    int line = 0;
    int column = 0;
};

// Tokens of a source text plus, for every `(`, the index of its `)`.
// Annotations `(@id ...)` and comments are white space and never appear.
struct Lexed {
    std::vector<Token> tokens; // ends with an Eof token
    std::vector<std::uint32_t> match;
};

// Throws ParseError on a lexical error or unbalanced parentheses.
Lexed lex(std::string_view source);

// Number literals (text/values.rst). Each returns nullopt when the text is
// not a literal of that kind or lies outside its range.
std::optional<std::uint64_t> parse_nat(std::string_view text, std::uint64_t max);
// An iN literal: signed or unsigned, the result is the N-bit pattern.
std::optional<std::uint64_t> parse_int(std::string_view text, int bits);
std::optional<std::uint32_t> parse_f32(std::string_view text);
std::optional<std::uint64_t> parse_f64(std::string_view text);

bool valid_utf8(std::string_view bytes);

// Encodes the module fields in tokens [begin, end) (each a parenthesized
// field) to a binary module. Throws ParseError when the text is malformed.
std::vector<std::uint8_t> encode_module(const Lexed& lexed, std::size_t begin, std::size_t end);

} // namespace sashfold::wast::detail
