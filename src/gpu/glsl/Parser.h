#pragma once

// The tokens of one shader read into its tree, every expression given its
// type as it is read and every rule that can be judged where it stands
// judged there.

#include "gpu/glsl/Builtins.h"
#include "gpu/glsl/Preprocessor.h"
#include "gpu/glsl/Tree.h"

#include <string>
#include <unordered_map>
#include <vector>

namespace sashfold::gpu::glsl {

struct Symbol {
    Variable* variable = nullptr;
    Structure* structure = nullptr;
    std::vector<Function*> functions;
};

// What stands before a type in a declaration.
struct Qualifiers {
    enum class Storage : std::uint8_t {
        None,
        Const,
        Attribute,
        Varying,
        Uniform,
        In,
        Out,
        InOut,
    };
    Storage storage = Storage::None;
    bool invariant = false;
    bool flat = false;
    bool smooth = false;
    bool centroid = false;
    bool has_layout = false;
    int location = -1;
    bool has_block_layout = false;
    BlockLayout block_layout = BlockLayout::Shared;
    // -1 when not said, 0 for column_major, 1 for row_major.
    int matrix_order = -1;
    int line = 0;
    bool any() const { return storage != Storage::None || invariant || flat || smooth || centroid || has_layout; }
};

// The precisions in force where no declaration says one.
struct Defaults {
    Precision of_float = Precision::None;
    Precision of_int = Precision::None;
    Precision of_sampler[15] = {};
};

class Parser {
public:
    Parser(ShaderData& shader, Preprocessed const& source, Log& log);
    void run();

private:
    // Tokens.
    Token const& peek(std::size_t ahead = 0) const
    {
        std::size_t const at = m_at + ahead;
        return m_tokens[at < m_tokens.size() ? at : m_tokens.size() - 1];
    }
    Token const& next()
    {
        Token const& token = m_tokens[m_at];
        if (m_at + 1 < m_tokens.size())
            ++m_at;
        return token;
    }
    bool at_end() const { return peek().kind == TokenKind::End; }
    bool at(Punct punct) const { return peek().is(punct); }
    bool at_word(std::string_view word) const { return peek().kind == TokenKind::Identifier && peek().text == word; }
    bool accept(Punct punct)
    {
        if (!at(punct))
            return false;
        next();
        return true;
    }
    bool accept_word(std::string_view word)
    {
        if (!at_word(word))
            return false;
        next();
        return true;
    }
    bool expect(Punct punct, char const* what);
    void error(int line, std::string_view what);
    // A fault after which nothing more is read.
    void fatal(int line, std::string_view what);
    // Past the end of the statement or declaration a fault was found in.
    void recover();
    bool enter(int line);
    void leave() { --m_depth; }

    // Names.
    void push_scope();
    void pop_scope();
    Symbol* find(std::string_view name);
    Symbol* find_here(std::string_view name);
    bool is_type_name(Token const& token);
    bool check_name(Token const& token, char const* what);
    bool is_reserved_word(std::string_view word) const;
    Variable* new_variable(std::string_view name, Type const& type, Storage storage, int line);
    bool declare(Variable* variable);
    Variable* builtin_variable(std::string_view name, int line);
    Expr* builtin_constant(std::string_view name, int line);

    // Types and declarations.
    bool at_type();
    bool at_declaration();
    bool basic_type(std::string_view word, Type& type) const;
    bool parse_qualifiers(Qualifiers& qualifiers);
    bool parse_layout(Qualifiers& qualifiers);
    bool parse_type(Type& type, bool& defined_structure);
    Structure* parse_structure();
    bool parse_array_size(int& size, bool allow_unsized);
    bool apply_precision(Type& type, int line, bool explicit_given);
    void parse_external();
    void parse_precision();
    void parse_block(Qualifiers const& qualifiers);
    void parse_invariant_redeclaration();
    void parse_function(Type const& result, Token const& name, Qualifiers const& qualifiers);
    // The variables a declaration makes, as statements (in a function) or
    // globals (`into` null).
    void parse_declarators(Qualifiers const& qualifiers, Type const& type, bool defined_structure, Stmt* into);
    bool check_variable(Variable& variable, Qualifiers const& qualifiers);

    // Statements.
    Stmt* new_stmt(StmtKind kind, int line);
    Stmt* parse_statement();
    Stmt* parse_statement_inner();
    Stmt* parse_body();
    Stmt* parse_compound(bool own_scope);
    Stmt* parse_simple();
    Stmt* parse_if();
    Stmt* parse_for();
    Stmt* parse_while();
    Stmt* parse_do();
    Stmt* parse_switch();
    Expr* parse_condition(Stmt*& declaration);
    Expr* require_bool(Expr* expr, char const* where);

    // Expressions.
    Expr* new_expr(ExprKind kind, Type const& type, int line);
    Expr* bad(int line);
    static bool is_bad(Expr const* expr) { return expr->kind == ExprKind::Constant && expr->type.is_void(); }
    Expr* constant(Type const& type, Words words, int line);
    Expr* constant_int(std::int32_t value, int line);
    Expr* finish(Expr* expr);
    Expr* parse_expression();
    Expr* parse_assignment();
    Expr* parse_assignment_inner();
    Expr* parse_ternary();
    Expr* parse_binary(int level);
    Expr* parse_unary();
    Expr* parse_unary_inner();
    Expr* parse_postfix();
    Expr* parse_primary();
    Expr* parse_number(Token const& token);
    Expr* parse_call(Token const& name);
    Expr* parse_constructor(Type type, int line);
    bool parse_arguments(std::vector<Expr*>& args);
    Expr* make_unary(Operator op, Expr* operand, int line);
    Expr* make_binary(Operator op, Expr* left, Expr* right, int line);
    Expr* make_assign(Operator op, Expr* left, Expr* right, int line);
    Expr* make_index(Expr* base, Expr* index, int line);
    Expr* make_field(Expr* base, Token const& name);
    Expr* make_construct(Type const& type, std::vector<Expr*> args, int line);
    Expr* make_call(Token const& name, std::vector<Expr*> args);
    bool binary_type(Operator op, Type const& left, Type const& right, Type& result, std::string& why) const;
    // Whether it can be assigned to; `why` says why not.
    bool check_lvalue(Expr* expr, int line, char const* what);
    bool no_sampler(Expr const* expr, int line, char const* where);
    // The value of a constant expression that is a whole number.
    bool constant_integer(Expr const* expr, std::int64_t& value) const;

    ShaderData& m_shader;
    Preprocessed const& m_source;
    Log& m_log;
    std::vector<Token> const& m_tokens;
    std::size_t m_at = 0;
    int m_depth = 0;
    bool m_fatal = false;
    bool m_webgl1 = false;
    int m_version = 100;
    std::size_t m_longest_name = 256;

    std::vector<std::unordered_map<std::string, Symbol>> m_scopes;
    std::vector<Defaults> m_defaults;
    Function* m_function = nullptr;
    // The function being read has returned a value somewhere.
    bool m_returned = false;
    int m_loops = 0;
    int m_switches = 0;
    // A uniform block's matrices and layout when the block does not say.
    bool m_default_row_major = false;
    BlockLayout m_default_block_layout = BlockLayout::Shared;
    bool m_frag_color_written = false;
    bool m_frag_data_written = false;
    Structure* m_depth_range = nullptr;
    int m_anonymous = 0;
};

}
