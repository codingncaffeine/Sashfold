#include "gpu/glsl/Parser.h"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <limits>

namespace sashfold::gpu::glsl {

namespace {

struct BinaryLevel {
    Punct punct;
    Operator op;
    int level;
};

// The binary operators by how tightly they bind, loosest first.
constexpr BinaryLevel binary_levels[] = {
    { Punct::OrOr, Operator::LogicalOr, 1 },
    { Punct::XorXor, Operator::LogicalXor, 2 },
    { Punct::AndAnd, Operator::LogicalAnd, 3 },
    { Punct::Pipe, Operator::BitOr, 4 },
    { Punct::Caret, Operator::BitXor, 5 },
    { Punct::Amp, Operator::BitAnd, 6 },
    { Punct::EqualEqual, Operator::Equal, 7 },
    { Punct::NotEqual, Operator::NotEqual, 7 },
    { Punct::Less, Operator::Less, 8 },
    { Punct::Greater, Operator::Greater, 8 },
    { Punct::LessEqual, Operator::LessEqual, 8 },
    { Punct::GreaterEqual, Operator::GreaterEqual, 8 },
    { Punct::ShiftLeft, Operator::ShiftLeft, 9 },
    { Punct::ShiftRight, Operator::ShiftRight, 9 },
    { Punct::Plus, Operator::Add, 10 },
    { Punct::Minus, Operator::Subtract, 10 },
    { Punct::Star, Operator::Multiply, 11 },
    { Punct::Slash, Operator::Divide, 11 },
    { Punct::Percent, Operator::Modulo, 11 },
};

struct AssignOp {
    Punct punct;
    Operator op;
};

constexpr AssignOp assign_ops[] = {
    { Punct::Equal, Operator::Assign },
    { Punct::PlusEqual, Operator::Add },
    { Punct::MinusEqual, Operator::Subtract },
    { Punct::StarEqual, Operator::Multiply },
    { Punct::SlashEqual, Operator::Divide },
    { Punct::PercentEqual, Operator::Modulo },
    { Punct::ShiftLeftEqual, Operator::ShiftLeft },
    { Punct::ShiftRightEqual, Operator::ShiftRight },
    { Punct::AmpEqual, Operator::BitAnd },
    { Punct::PipeEqual, Operator::BitOr },
    { Punct::CaretEqual, Operator::BitXor },
};

// Whether working the expression out assigns to something or calls a
// function that might.
bool changes_something(Expr const* expr)
{
    if (expr->kind == ExprKind::Assign || expr->kind == ExprKind::Call)
        return true;
    if (expr->kind == ExprKind::Unary && (expr->op == Operator::PreIncrement || expr->op == Operator::PreDecrement || expr->op == Operator::PostIncrement || expr->op == Operator::PostDecrement))
        return true;
    if (expr->kind == ExprKind::Builtin && expr->builtin->out_parameter != 0xff)
        return true;
    return std::any_of(expr->args.begin(), expr->args.end(), [](Expr const* arg) { return changes_something(arg); });
}

bool needs_300(Operator op)
{
    return op == Operator::Modulo || op == Operator::ShiftLeft || op == Operator::ShiftRight || op == Operator::BitAnd
        || op == Operator::BitOr || op == Operator::BitXor || op == Operator::BitNot;
}

}

Expr* Parser::new_expr(ExprKind kind, Type const& type, int line)
{
    Expr& expr = m_shader.exprs.emplace_back();
    expr.kind = kind;
    expr.type = type;
    expr.type.precision = Precision::None;
    expr.line = line;
    return &expr;
}

Expr* Parser::bad(int line)
{
    return new_expr(ExprKind::Constant, scalar_type(Base::Void), line);
}

Expr* Parser::constant(Type const& type, Words words, int line)
{
    Expr* expr = new_expr(ExprKind::Constant, type, line);
    expr->value = std::make_shared<Words const>(std::move(words));
    return expr;
}

Expr* Parser::constant_int(std::int32_t value, int line)
{
    return constant(scalar_type(Base::Int), { static_cast<std::uint32_t>(value) }, line);
}

// An expression's depth, held to what the rest of the compiler will walk.
Expr* Parser::finish(Expr* expr)
{
    int depth = 0;
    for (Expr const* arg : expr->args)
        depth = std::max(depth, arg->depth);
    expr->depth = depth + 1;
    if (expr->depth > deepest_expression) {
        fatal(expr->line, "an expression is too complex");
        return bad(expr->line);
    }
    // A value too large to keep is not kept, and the expression is then no
    // constant expression.
    if (expr->value && expr->value->size() > largest_constant)
        expr->value = nullptr;
    return expr;
}

bool Parser::no_sampler(Expr const* expr, int line, char const* where)
{
    if (!contains_sampler(expr->type))
        return true;
    error(line, std::string("a sampler is not an operand of ") + where);
    return false;
}

bool Parser::constant_integer(Expr const* expr, std::int64_t& value) const
{
    if (!expr->value || !expr->type.is_scalar() || !expr->type.is_integer())
        return false;
    std::uint32_t const bits = (*expr->value)[0];
    value = expr->type.base == Base::Int ? static_cast<std::int64_t>(static_cast<std::int32_t>(bits)) : static_cast<std::int64_t>(bits);
    return true;
}

Expr* Parser::parse_expression()
{
    Expr* left = parse_assignment();
    while (at(Punct::Comma) && !is_bad(left)) {
        int const line = next().line;
        Expr* right = parse_assignment();
        if (is_bad(right))
            return right;
        if (m_version >= 300 && (left->type.is_array() || right->type.is_array())) {
            error(line, "an array is not an operand of the comma");
            return bad(line);
        }
        Expr* expr = new_expr(ExprKind::Comma, right->type, line);
        expr->args = { left, right };
        if (m_version < 300 && left->value && right->value)
            expr->value = right->value;
        left = finish(expr);
    }
    return left;
}

Expr* Parser::parse_assignment()
{
    int const line = peek().line;
    if (!enter(line)) {
        leave();
        return bad(line);
    }
    Expr* expr = parse_assignment_inner();
    leave();
    return expr;
}

Expr* Parser::parse_assignment_inner()
{
    Expr* left = parse_ternary();
    if (is_bad(left) || peek().kind != TokenKind::Punctuator)
        return left;
    for (AssignOp const& entry : assign_ops) {
        if (peek().punct != entry.punct)
            continue;
        int const line = next().line;
        Expr* right = parse_assignment();
        if (is_bad(right))
            return right;
        return make_assign(entry.op, left, right, line);
    }
    return left;
}

Expr* Parser::parse_ternary()
{
    Expr* condition = parse_binary(0);
    if (is_bad(condition) || !at(Punct::Question))
        return condition;
    int const line = next().line;
    Expr* first = parse_expression();
    if (is_bad(first))
        return first;
    if (!expect(Punct::Colon, "':' in a conditional expression"))
        return bad(line);
    Expr* second = parse_assignment();
    if (is_bad(second))
        return second;
    condition = require_bool(condition, "a conditional expression");
    if (is_bad(condition))
        return condition;
    if (!first->type.same(second->type)) {
        error(line, "a conditional expression's two results are " + type_name(first->type) + " and " + type_name(second->type));
        return bad(line);
    }
    if (first->type.is_array() || first->type.is_struct() || first->type.is_void() || first->type.is_sampler()) {
        error(line, "a conditional expression gives no " + type_name(first->type));
        return bad(line);
    }
    Expr* expr = new_expr(ExprKind::Ternary, first->type, line);
    expr->args = { condition, first, second };
    if (condition->value && first->value && second->value)
        expr->value = (*condition->value)[0] ? first->value : second->value;
    return finish(expr);
}

Expr* Parser::parse_binary(int level)
{
    Expr* left = parse_unary();
    while (!is_bad(left) && peek().kind == TokenKind::Punctuator) {
        BinaryLevel const* found = nullptr;
        for (BinaryLevel const& entry : binary_levels) {
            if (entry.punct == peek().punct)
                found = &entry;
        }
        if (!found || found->level <= level)
            break;
        int const line = next().line;
        Expr* right = parse_binary(found->level);
        if (is_bad(right))
            return right;
        left = make_binary(found->op, left, right, line);
    }
    return left;
}

Expr* Parser::parse_unary()
{
    int const line = peek().line;
    if (!enter(line)) {
        leave();
        return bad(line);
    }
    Expr* expr = parse_unary_inner();
    leave();
    return expr;
}

Expr* Parser::parse_unary_inner()
{
    Token const& token = peek();
    if (token.kind == TokenKind::Punctuator) {
        Operator op = Operator::Assign;
        switch (token.punct) {
        case Punct::Increment:
            op = Operator::PreIncrement;
            break;
        case Punct::Decrement:
            op = Operator::PreDecrement;
            break;
        case Punct::Plus:
            op = Operator::Plus;
            break;
        case Punct::Minus:
            op = Operator::Negate;
            break;
        case Punct::Bang:
            op = Operator::LogicalNot;
            break;
        case Punct::Tilde:
            op = Operator::BitNot;
            break;
        default:
            break;
        }
        if (op != Operator::Assign) {
            int const line = next().line;
            Expr* operand = parse_unary();
            if (is_bad(operand))
                return operand;
            return make_unary(op, operand, line);
        }
    }
    return parse_postfix();
}

Expr* Parser::parse_postfix()
{
    Expr* expr = parse_primary();
    while (!is_bad(expr)) {
        int const line = peek().line;
        if (accept(Punct::LeftBracket)) {
            Expr* index = parse_expression();
            if (is_bad(index))
                return index;
            if (!expect(Punct::RightBracket, "']'"))
                return bad(line);
            expr = make_index(expr, index, line);
        } else if (accept(Punct::Dot)) {
            Token const& name = peek();
            if (name.kind != TokenKind::Identifier) {
                error(line, "expected a member's name after '.'");
                return bad(line);
            }
            next();
            if (name.text == "length" && at(Punct::LeftParen)) {
                next();
                if (!expect(Punct::RightParen, "')' after length("))
                    return bad(line);
                if (m_version < 300 || !expr->type.is_array()) {
                    error(line, "length() is an array's, in GLSL ES 3.00");
                    return bad(line);
                }
                // The array is still worked out when working it out does
                // something: its length is then no constant expression.
                Expr* length = constant_int(expr->type.array, line);
                if (changes_something(expr)) {
                    Expr* both = new_expr(ExprKind::Comma, length->type, line);
                    both->args = { expr, length };
                    length = finish(both);
                }
                expr = length;
            } else {
                expr = make_field(expr, name);
            }
        } else if (at(Punct::Increment) || at(Punct::Decrement)) {
            Operator const op = at(Punct::Increment) ? Operator::PostIncrement : Operator::PostDecrement;
            next();
            expr = make_unary(op, expr, line);
        } else {
            break;
        }
    }
    // A uniform block's instance is no value: only its members are.
    if (!is_bad(expr)) {
        Expr const* instance = expr->kind == ExprKind::Index ? expr->args[0] : expr;
        if (instance->kind == ExprKind::Variable && instance->variable->block && instance->variable->block->variable == instance->variable) {
            error(expr->line, "a uniform block is read through its members");
            return bad(expr->line);
        }
    }
    return expr;
}

Expr* Parser::parse_number(Token const& token)
{
    std::string_view text = token.text;
    int const line = token.line;
    bool const hex = text.size() > 1 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X');
    bool is_float = false;
    if (!hex) {
        for (char const c : text) {
            if (c == '.' || c == 'e' || c == 'E')
                is_float = true;
        }
        if (text.back() == 'f' || text.back() == 'F')
            is_float = true;
    }
    if (!is_float) {
        std::uint32_t value = 0;
        bool is_unsigned = false;
        if (!parse_integer(text, value, is_unsigned) || (is_unsigned && m_version < 300)) {
            error(line, "'" + std::string(text) + "' is not a number the language has");
            return bad(line);
        }
        return constant(scalar_type(is_unsigned ? Base::UInt : Base::Int), { value }, line);
    }
    if (text.back() == 'f' || text.back() == 'F') {
        if (m_version < 300) {
            error(line, "a number ends in f only in GLSL ES 3.00");
            return bad(line);
        }
        text.remove_suffix(1);
        if (text.find_first_of(".eE") == std::string_view::npos) {
            error(line, "a number that ends in f has a decimal point or an exponent");
            return bad(line);
        }
    }
    double value = 0;
    bool whole = false;
    bool out_of_range = false;
#if defined(__cpp_lib_to_chars)
    auto const result = std::from_chars(text.data(), text.data() + text.size(), value);
    whole = result.ptr == text.data() + text.size() && result.ec != std::errc::invalid_argument;
    out_of_range = result.ec == std::errc::result_out_of_range;
#else
    // A libc++ that prints doubles but does not parse them: strtod, which
    // rounds as well, under the "C" locale the engine never leaves.
    std::string const copy(text);
    errno = 0;
    char* end = nullptr;
    value = std::strtod(copy.c_str(), &end);
    whole = end == copy.c_str() + copy.size() && !copy.empty();
    out_of_range = errno == ERANGE && (value == 0 || std::isinf(value));
#endif
    if (!whole) {
        error(line, "'" + std::string(token.text) + "' is not a number the language has");
        return bad(line);
    }
    float narrowed = 0;
    if (out_of_range) {
        // Too large is infinity, too small is zero.
        std::size_t const exponent = text.find_first_of("eE");
        bool const small = exponent != std::string_view::npos && exponent + 1 < text.size() && text[exponent + 1] == '-';
        narrowed = small ? 0.0f : std::numeric_limits<float>::infinity();
    } else if (value > static_cast<double>(std::numeric_limits<float>::max())) {
        narrowed = std::numeric_limits<float>::infinity();
    } else {
        narrowed = static_cast<float>(value);
    }
    return constant(scalar_type(Base::Float), { float_bits(narrowed) }, line);
}

bool Parser::parse_arguments(std::vector<Expr*>& args)
{
    if (accept(Punct::RightParen))
        return true;
    if (at_word("void") && peek(1).is(Punct::RightParen)) {
        next();
        next();
        return true;
    }
    while (true) {
        Expr* arg = parse_assignment();
        if (is_bad(arg))
            return false;
        args.push_back(arg);
        if (args.size() > largest_constant) {
            error(arg->line, "a call has too many arguments");
            return false;
        }
        if (accept(Punct::Comma))
            continue;
        return expect(Punct::RightParen, "')' after the arguments");
    }
}

Expr* Parser::parse_constructor(Type type, int line)
{
    type.precision = Precision::None;
    if (at(Punct::LeftBracket)) {
        if (m_version < 300) {
            error(line, "an array is constructed only in GLSL ES 3.00");
            return bad(line);
        }
        int size = 0;
        if (!parse_array_size(size, true))
            return bad(line);
        type.array = size;
    }
    if (!expect(Punct::LeftParen, "'(' after a type"))
        return bad(line);
    std::vector<Expr*> args;
    if (!parse_arguments(args))
        return bad(line);
    return make_construct(type, std::move(args), line);
}

Expr* Parser::parse_call(Token const& name)
{
    std::vector<Expr*> args;
    if (!parse_arguments(args))
        return bad(name.line);
    Symbol const* symbol = find(name.text);
    if (symbol && symbol->structure) {
        Type type;
        type.base = Base::Struct;
        type.structure = symbol->structure;
        return make_construct(type, std::move(args), name.line);
    }
    return make_call(name, std::move(args));
}

Expr* Parser::parse_primary()
{
    Token const& token = peek();
    int const line = token.line;
    if (token.kind == TokenKind::Number) {
        next();
        return parse_number(token);
    }
    if (token.is(Punct::LeftParen)) {
        next();
        Expr* expr = parse_expression();
        if (is_bad(expr))
            return expr;
        if (!expect(Punct::RightParen, "')'"))
            return bad(line);
        return expr;
    }
    if (token.kind != TokenKind::Identifier) {
        error(line, at_end() ? "expected an expression at the end of the source" : "expected an expression before '" + std::string(token.text) + "'");
        return bad(line);
    }
    std::string_view const word = token.text;
    if (word == "true" || word == "false") {
        next();
        return constant(scalar_type(Base::Bool), { word == "true" ? 1u : 0u }, line);
    }
    Type type;
    if (basic_type(word, type)) {
        next();
        if (type.is_void() || type.is_sampler()) {
            error(line, "'" + std::string(word) + "' is not constructed");
            return bad(line);
        }
        return parse_constructor(type, line);
    }
    if (is_reserved_word(word)) {
        error(line, "expected an expression before '" + std::string(word) + "'");
        return bad(line);
    }
    next();
    if (at(Punct::LeftParen)) {
        next();
        return parse_call(token);
    }
    Symbol const* symbol = find(word);
    if (symbol && symbol->structure && at(Punct::LeftBracket)) {
        type.base = Base::Struct;
        type.structure = symbol->structure;
        return parse_constructor(type, line);
    }
    Variable* variable = symbol ? symbol->variable : nullptr;
    if (!symbol) {
        if (Expr* number = builtin_constant(word, line))
            return number;
        variable = builtin_variable(word, line);
    }
    if (!variable) {
        error(line, "'" + std::string(word) + "' is not a variable");
        return bad(line);
    }
    variable->used = true;
    Expr* expr = new_expr(ExprKind::Variable, variable->type, line);
    expr->variable = variable;
    if (variable->storage == Storage::Constant)
        expr->value = variable->value;
    return expr;
}

Expr* Parser::make_unary(Operator op, Expr* operand, int line)
{
    Type const& type = operand->type;
    bool const numeric = type.is_numeric() && !type.is_array();
    bool good = false;
    switch (op) {
    case Operator::Negate:
    case Operator::Plus:
        good = numeric;
        break;
    case Operator::LogicalNot:
        good = type.base == Base::Bool && type.is_scalar();
        break;
    case Operator::BitNot:
        good = m_version >= 300 && type.is_integer() && !type.is_array();
        break;
    default:
        good = numeric;
        break;
    }
    if (!good) {
        error(line, "this operator does not take " + type_name(type));
        return bad(line);
    }
    Expr* expr = new_expr(ExprKind::Unary, type, line);
    expr->op = op;
    expr->args = { operand };
    if (op == Operator::PreIncrement || op == Operator::PreDecrement || op == Operator::PostIncrement || op == Operator::PostDecrement) {
        if (!check_lvalue(operand, line, "what ++ or -- is applied to"))
            return bad(line);
    } else if (operand->value) {
        expr->value = fold_unary(op, type, *operand->value);
    }
    return finish(expr);
}

bool Parser::binary_type(Operator op, Type const& left, Type const& right, Type& result, std::string& why) const
{
    why = "this operator does not take " + type_name(left) + " and " + type_name(right);
    if (left.is_array() || right.is_array() || !left.is_arithmetic() || !right.is_arithmetic())
        return false;
    if (needs_300(op) && m_version < 300) {
        why = "this operator belongs to GLSL ES 3.00";
        return false;
    }
    Type const boolean = scalar_type(Base::Bool);
    switch (op) {
    case Operator::Add:
    case Operator::Subtract:
    case Operator::Multiply:
    case Operator::Divide:
        if (!left.is_numeric() || left.base != right.base)
            return false;
        if (left.is_scalar()) {
            result = right;
            return true;
        }
        if (right.is_scalar()) {
            result = left;
            return true;
        }
        if (op == Operator::Multiply && (left.is_matrix() || right.is_matrix())) {
            if (left.is_matrix() && right.is_matrix()) {
                if (left.columns != right.rows)
                    return false;
                result = matrix_type(right.columns, left.rows);
                return true;
            }
            if (left.is_matrix()) {
                if (left.columns != right.rows)
                    return false;
                result = vector_type(Base::Float, left.rows);
                return true;
            }
            if (left.rows != right.rows)
                return false;
            result = vector_type(Base::Float, right.columns);
            return true;
        }
        if (left.columns != right.columns || left.rows != right.rows)
            return false;
        result = left;
        return true;
    case Operator::Modulo:
    case Operator::BitAnd:
    case Operator::BitOr:
    case Operator::BitXor:
        if (!left.is_integer() || left.base != right.base)
            return false;
        if (left.is_scalar()) {
            result = right;
            return true;
        }
        if (right.is_scalar() || left.rows == right.rows) {
            result = left;
            return true;
        }
        return false;
    case Operator::ShiftLeft:
    case Operator::ShiftRight:
        if (!left.is_integer() || !right.is_integer())
            return false;
        if (!(right.is_scalar() || (left.is_vector() && left.rows == right.rows)))
            return false;
        result = left;
        return true;
    case Operator::Less:
    case Operator::Greater:
    case Operator::LessEqual:
    case Operator::GreaterEqual:
        if (!left.is_scalar() || !right.is_scalar() || !left.is_numeric() || left.base != right.base)
            return false;
        result = boolean;
        return true;
    case Operator::LogicalAnd:
    case Operator::LogicalOr:
    case Operator::LogicalXor:
        if (!left.is_scalar() || !right.is_scalar() || left.base != Base::Bool || right.base != Base::Bool)
            return false;
        result = boolean;
        return true;
    default:
        return false;
    }
}

Expr* Parser::make_binary(Operator op, Expr* left, Expr* right, int line)
{
    if (!no_sampler(left, line, "an operator") || !no_sampler(right, line, "an operator"))
        return bad(line);
    Type result;
    if (op == Operator::Equal || op == Operator::NotEqual) {
        Type const& type = left->type;
        if (!type.same(right->type) || type.is_void()) {
            error(line, "what is compared is " + type_name(left->type) + " and " + type_name(right->type));
            return bad(line);
        }
        if (m_version < 300 && (type.is_array() || (type.is_struct() && type.structure->has_array))) {
            error(line, "arrays are not compared in GLSL ES 1.00");
            return bad(line);
        }
        result = scalar_type(Base::Bool);
    } else {
        std::string why;
        if (!binary_type(op, left->type, right->type, result, why)) {
            error(line, why);
            return bad(line);
        }
    }
    Expr* expr = new_expr(ExprKind::Binary, result, line);
    expr->op = op;
    expr->args = { left, right };
    if (left->value && right->value)
        expr->value = fold_binary(op, left->type, *left->value, right->type, *right->value, result);
    return finish(expr);
}

bool Parser::check_lvalue(Expr* expr, int line, char const* what)
{
    Expr* at_expr = expr;
    while (true) {
        if (at_expr->kind == ExprKind::Index || at_expr->kind == ExprKind::Field) {
            at_expr = at_expr->args[0];
            continue;
        }
        if (at_expr->kind == ExprKind::Swizzle) {
            for (int i = 0; i < at_expr->swizzle_count; ++i) {
                for (int j = 0; j < i; ++j) {
                    if (at_expr->swizzle[i] == at_expr->swizzle[j]) {
                        error(line, std::string(what) + " names a component twice");
                        return false;
                    }
                }
            }
            at_expr = at_expr->args[0];
            continue;
        }
        break;
    }
    if (at_expr->kind != ExprKind::Variable) {
        error(line, std::string(what) + " is not something that can be assigned to");
        return false;
    }
    Variable* variable = at_expr->variable;
    if (variable->read_only) {
        char const* kind = "a variable that is only read";
        if (variable->storage == Storage::Constant)
            kind = "a constant";
        else if (variable->storage == Storage::Uniform)
            kind = "a uniform";
        else if (variable->storage == Storage::Attribute || variable->storage == Storage::VaryingIn)
            kind = "one of the shader's inputs";
        else if (variable->storage == Storage::Parameter)
            kind = "a const parameter";
        error(line, std::string(what) + " is " + kind + ": '" + variable->name + "'");
        return false;
    }
    variable->written = true;
    if (variable->builtin == BuiltinVariable::FragColor)
        m_frag_color_written = true;
    if (variable->builtin == BuiltinVariable::FragData)
        m_frag_data_written = true;
    if (variable->builtin == BuiltinVariable::FragDepth)
        m_shader.writes_frag_depth = true;
    return true;
}

Expr* Parser::make_assign(Operator op, Expr* left, Expr* right, int line)
{
    if (!no_sampler(left, line, "an assignment") || !no_sampler(right, line, "an assignment"))
        return bad(line);
    if (!check_lvalue(left, line, "what is assigned to"))
        return bad(line);
    Type const& type = left->type;
    if (op == Operator::Assign) {
        if (!type.same(right->type)) {
            error(line, type_name(right->type) + " is assigned to " + type_name(type));
            return bad(line);
        }
        if (m_version < 300 && (type.is_array() || (type.is_struct() && type.structure->has_array))) {
            error(line, "arrays are not assigned in GLSL ES 1.00");
            return bad(line);
        }
    } else {
        Type result;
        std::string why;
        if (!binary_type(op, type, right->type, result, why)) {
            error(line, why);
            return bad(line);
        }
        if (!result.same(type)) {
            error(line, "the result, " + type_name(result) + ", does not go back into " + type_name(type));
            return bad(line);
        }
    }
    Expr* expr = new_expr(ExprKind::Assign, type, line);
    expr->op = op;
    expr->args = { left, right };
    return finish(expr);
}

Expr* Parser::make_index(Expr* base, Expr* index, int line)
{
    Type const& type = base->type;
    if (!(index->type.is_scalar() && (index->type.base == Base::Int || (index->type.base == Base::UInt && m_version >= 300)))) {
        error(line, "an index is a whole number, not " + type_name(index->type));
        return bad(line);
    }
    Type result;
    int size = 0;
    if (type.is_array()) {
        result = type.element();
        size = type.array;
    } else if (type.is_matrix()) {
        result = vector_type(Base::Float, type.rows);
        size = type.columns;
    } else if (type.is_vector()) {
        result = scalar_type(type.base);
        size = type.rows;
    } else {
        error(line, type_name(type) + " is not indexed");
        return bad(line);
    }
    std::int64_t at_index = 0;
    bool const known = constant_integer(index, at_index);
    if (known && (at_index < 0 || at_index >= size)) {
        error(line, "the index " + std::to_string(at_index) + " is outside the " + std::to_string(size) + " there are");
        return bad(line);
    }
    if (!known && m_version >= 300 && type.is_array()) {
        bool const block_array = base->kind == ExprKind::Variable && base->variable->block && base->variable->block->variable == base->variable;
        if (block_array || contains_sampler(type)) {
            error(line, "a sampler array and a block array are indexed by constants only");
            return bad(line);
        }
        if (base->kind == ExprKind::Variable && base->variable->storage == Storage::FragmentOut) {
            error(line, "an array of fragment outputs is indexed by constants only");
            return bad(line);
        }
    }
    Expr* expr = new_expr(ExprKind::Index, result, line);
    expr->args = { base, index };
    if (known && base->value) {
        std::size_t const each = static_cast<std::size_t>(scalar_count(result));
        std::size_t const from = each * static_cast<std::size_t>(at_index);
        if (from + each <= base->value->size())
            expr->value = std::make_shared<Words const>(base->value->begin() + static_cast<std::ptrdiff_t>(from), base->value->begin() + static_cast<std::ptrdiff_t>(from + each));
    }
    return finish(expr);
}

Expr* Parser::make_field(Expr* base, Token const& name)
{
    Type const& type = base->type;
    int const line = name.line;
    if (type.is_struct() && !type.is_array()) {
        std::size_t offset = 0;
        for (std::size_t i = 0; i < type.structure->fields.size(); ++i) {
            Field const& field = type.structure->fields[i];
            if (field.name != name.text) {
                offset += static_cast<std::size_t>(scalar_count(field.type));
                continue;
            }
            Expr* expr = new_expr(ExprKind::Field, field.type, line);
            expr->member = static_cast<int>(i);
            expr->args = { base };
            if (base->value) {
                std::size_t const count = static_cast<std::size_t>(scalar_count(field.type));
                if (offset + count <= base->value->size())
                    expr->value = std::make_shared<Words const>(base->value->begin() + static_cast<std::ptrdiff_t>(offset), base->value->begin() + static_cast<std::ptrdiff_t>(offset + count));
            }
            return finish(expr);
        }
        error(line, "'" + std::string(name.text) + "' is not a member of " + type_name(type));
        return bad(line);
    }
    if (type.is_vector()) {
        std::string_view const text = name.text;
        constexpr std::string_view sets[] = { "xyzw", "rgba", "stpq" };
        if (text.size() > 4) {
            error(line, "'" + std::string(text) + "' names more than four components");
            return bad(line);
        }
        std::size_t which = 3;
        for (std::size_t s = 0; s < 3; ++s) {
            if (sets[s].find(text[0]) != std::string_view::npos)
                which = s;
        }
        Expr* expr = new_expr(ExprKind::Swizzle, text.size() == 1 ? scalar_type(type.base) : vector_type(type.base, static_cast<int>(text.size())), line);
        for (std::size_t i = 0; i < text.size(); ++i) {
            std::size_t const component = which < 3 ? sets[which].find(text[i]) : std::string_view::npos;
            if (component == std::string_view::npos || component >= type.rows) {
                error(line, "'" + std::string(text) + "' does not name components of " + type_name(type));
                return bad(line);
            }
            expr->swizzle[i] = static_cast<std::uint8_t>(component);
        }
        expr->swizzle_count = static_cast<std::uint8_t>(text.size());
        expr->args = { base };
        if (base->value) {
            Words words;
            for (std::size_t i = 0; i < text.size(); ++i)
                words.push_back((*base->value)[expr->swizzle[i]]);
            expr->value = std::make_shared<Words const>(std::move(words));
        }
        return finish(expr);
    }
    error(line, type_name(type) + " has no member '" + std::string(name.text) + "'");
    return bad(line);
}

Expr* Parser::make_construct(Type const& wanted, std::vector<Expr*> args, int line)
{
    Type type = wanted;
    for (Expr const* arg : args) {
        if (!no_sampler(arg, line, "a constructor"))
            return bad(line);
        if (arg->type.is_void()) {
            error(line, "a constructor is given void");
            return bad(line);
        }
    }
    Expr* expr = new_expr(ExprKind::Construct, type, line);
    bool all_constant = std::all_of(args.begin(), args.end(), [](Expr const* arg) { return arg->value != nullptr; });
    // Asked once the arguments are the expression's own.
    auto const joined = [&]() -> Value {
        Words words;
        for (Expr const* arg : expr->args) {
            if (words.size() + arg->value->size() > largest_constant)
                return nullptr;
            words.insert(words.end(), arg->value->begin(), arg->value->end());
        }
        return std::make_shared<Words const>(std::move(words));
    };
    if (type.is_array()) {
        if (type.array < 0)
            type.array = static_cast<int>(args.size());
        if (args.empty() || static_cast<std::size_t>(type.array) != args.size()) {
            error(line, "an array of " + std::to_string(type.array) + " is constructed from as many values");
            return bad(line);
        }
        for (Expr const* arg : args) {
            if (!arg->type.same(type.element())) {
                error(line, "an array of " + type_name(type.element()) + " is given " + type_name(arg->type));
                return bad(line);
            }
        }
        expr->type = type;
        expr->args = std::move(args);
        if (all_constant)
            expr->value = joined();
        return finish(expr);
    }
    if (type.is_struct()) {
        std::vector<Field> const& fields = type.structure->fields;
        if (fields.size() != args.size()) {
            error(line, type_name(type) + " is constructed from one value for each member");
            return bad(line);
        }
        for (std::size_t i = 0; i < args.size(); ++i) {
            if (!args[i]->type.same(fields[i].type)) {
                error(line, "the member '" + fields[i].name + "' is " + type_name(fields[i].type) + " and is given " + type_name(args[i]->type));
                return bad(line);
            }
        }
        expr->args = std::move(args);
        if (all_constant)
            expr->value = joined();
        return finish(expr);
    }
    if (args.empty()) {
        error(line, "a constructor is given at least one value");
        return bad(line);
    }
    int given = 0;
    bool overfull = false;
    bool matrix_argument = false;
    for (Expr const* arg : args) {
        if (arg->type.is_array() || !arg->type.is_arithmetic()) {
            error(line, type_name(type) + " is not constructed from " + type_name(arg->type));
            return bad(line);
        }
        // An argument that would add nothing is one too many.
        if (given >= type.components())
            overfull = true;
        given += arg->type.components();
        matrix_argument = matrix_argument || arg->type.is_matrix();
    }
    bool const single = args.size() == 1;
    if (type.is_scalar()) {
        if (!single) {
            error(line, type_name(type) + " is constructed from one value");
            return bad(line);
        }
    } else if (single && args[0]->type.is_scalar()) {
        // One scalar fills a vector, or a matrix's diagonal.
    } else if (type.is_matrix() && matrix_argument) {
        if (!single) {
            error(line, "a matrix is constructed from one matrix alone");
            return bad(line);
        }
    } else if (given < type.components()) {
        error(line, type_name(type) + " needs " + std::to_string(type.components()) + " components and is given " + std::to_string(given));
        return bad(line);
    } else if (overfull) {
        error(line, type_name(type) + " is given more values than it takes");
        return bad(line);
    }
    expr->args = std::move(args);
    if (all_constant)
        expr->value = fold_construct(type, expr->args);
    return finish(expr);
}

Expr* Parser::make_call(Token const& name, std::vector<Expr*> args)
{
    int const line = name.line;
    Symbol const* symbol = find(name.text);
    if (symbol && symbol->functions.empty()) {
        error(line, "'" + std::string(name.text) + "' is not a function");
        return bad(line);
    }
    for (Expr const* arg : args) {
        if (arg->type.is_void()) {
            error(line, "a function is given void");
            return bad(line);
        }
    }
    if (symbol) {
        for (Function* function : symbol->functions) {
            if (function->parameters.size() != args.size())
                continue;
            bool match = true;
            for (std::size_t i = 0; i < args.size(); ++i)
                match = match && function->parameters[i]->type.same(args[i]->type);
            if (!match)
                continue;
            for (std::size_t i = 0; i < args.size(); ++i) {
                if (function->parameters[i]->direction != Direction::In && !check_lvalue(args[i], line, "what an out parameter is given"))
                    return bad(line);
            }
            if (!m_function) {
                error(line, "a function is not called where a global is set");
                return bad(line);
            }
            if (std::find(m_function->calls.begin(), m_function->calls.end(), function) == m_function->calls.end())
                m_function->calls.push_back(function);
            Expr* expr = new_expr(ExprKind::Call, function->result, line);
            expr->function = function;
            expr->args = std::move(args);
            return finish(expr);
        }
    }
    std::uint8_t const version_bit = m_version >= 300 ? 2 : 1;
    std::uint8_t const stage_bit = m_shader.m_stage == Stage::Vertex ? 1 : 2;
    bool wrong_stage = false;
    bool needs_extension = false;
    for (BuiltinFunction const& builtin : find_builtins(name.text)) {
        if (!(builtin.versions & version_bit) || builtin.parameter_count != args.size())
            continue;
        bool match = true;
        for (std::size_t i = 0; i < args.size(); ++i)
            match = match && builtin.parameters[i].same(args[i]->type);
        if (!match)
            continue;
        if (builtin.extension == BuiltinExtension::StandardDerivatives && !m_source.standard_derivatives) {
            needs_extension = true;
            continue;
        }
        if (builtin.extension == BuiltinExtension::ShaderTextureLod && !m_source.shader_texture_lod) {
            needs_extension = true;
            continue;
        }
        if (!(builtin.stages & stage_bit)) {
            wrong_stage = true;
            continue;
        }
        if (builtin.out_parameter != 0xff && !check_lvalue(args[builtin.out_parameter], line, "what an out parameter is given"))
            return bad(line);
        if ((builtin.flags & TextureOffset)) {
            // The offset is a constant expression within the limits.
            std::size_t at_offset = builtin.op == BuiltinOp::TexelFetch ? 3 : 2 + ((builtin.flags & TextureLod) ? 1u : 0u) + ((builtin.flags & TextureGrad) ? 2u : 0u);
            Expr const* offset = args[at_offset];
            if (!offset->value) {
                error(line, "a texture offset is a constant expression");
                return bad(line);
            }
            for (std::uint32_t const bits : *offset->value) {
                std::int32_t const value = static_cast<std::int32_t>(bits);
                if (value < m_shader.options.limits.min_program_texel_offset || value > m_shader.options.limits.max_program_texel_offset) {
                    error(line, "a texture offset is outside what the context allows");
                    return bad(line);
                }
            }
        }
        Expr* expr = new_expr(ExprKind::Builtin, builtin.result, line);
        expr->builtin = &builtin;
        expr->args = std::move(args);
        expr->value = fold_builtin(builtin, expr->args);
        return finish(expr);
    }
    std::string message = "there is no '" + std::string(name.text) + "' that takes (";
    for (std::size_t i = 0; i < args.size() && i < 8; ++i)
        message += (i ? ", " : "") + type_name(args[i]->type);
    message += ")";
    if (needs_extension)
        message = "'" + std::string(name.text) + "' needs an extension that is not enabled";
    else if (wrong_stage)
        message = "'" + std::string(name.text) + "' does not belong to this stage";
    error(line, message);
    return bad(line);
}

}
