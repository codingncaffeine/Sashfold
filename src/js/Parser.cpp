#include "js/Parser.h"

#include "js/Heap.h"
#include "js/Lexer.h"
#include "js/Regex.h" // RegexFlags::parse, the flags' early error
#include "js/Strings.h" // number_to_string, number_to_utf8, utf8_from_utf16

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

// A recursive-descent parser for the grammar Ast.h covers (§13–§16). Two
// things shape it:
//
// 1. No exceptions. Every parse function returns null (or false) on the
//    first error, with the ParseError already recorded, and each caller
//    checks and unwinds. The first error is the one reported.
// 2. A script is input-controlled data, so recursion is capped: every
//    statement, expression, parenthesis and array/object literal level
//    counts against Parser::max_nesting_depth.
//
// The lexer cannot tell `/` division from a regular expression, so the
// parser lexes each lookahead with its best guess from the token before
// it and re-lexes the one position where the guess can be wrong: a `/`
// where a primary expression is wanted becomes a regular expression, and a
// regular expression where an operator is wanted becomes division.
//
// dump_ast writes the S-expression the tests assert against:
//
//   (program [strict] stmt…)
//   statements
//     (var (name init?)…) (let (name init?)…) (const (name init?)…)
//                                             name may be a pattern
//     (function name (params…) body…)        name omitted when anonymous
//                                             a param is name | pattern |
//                                             (= param init) | (... param);
//                                             (function name lazy) for a
//                                             body lazy parsing let go of
//     (expr e) (block s…) (if c then else?) (empty) (debugger)
//     (for init test update body)             an absent part prints as -
//     (for-in decl|target obj body)           decl is (var (x)) / (let (x)) / (const (x))
//     (while c b) (do b c) (return e?) (break label?) (continue label?) (throw e)
//     (try block (catch param? block)? (finally block)?)
//     (switch d (case test s…)… (default s…))
//     (label name s) (with o s)
//   expressions
//     (id x) (number 1) (string "x") true false null this (regex /p/f)
//     (template ("cooked"…) (exprs…))      a cooked span with a bad escape
//                                          prints as undefined
//     (tagged tag (template …))
//     (array e|hole …)
//     (object (init "key" v) (get "key" f) (set "key" f) (proto v)
//             (computed k v) (get computed k f) (set computed k f)…)
//     (function name (params…) body…) (arrow (params…) body-statements…|expr)
//     (unary op e) (update ++|-- prefix|postfix e)
//     (binary op l r) (logical op l r) (assign op target v) (cond t c a)
//     (call callee args…) (call? callee args…) (new callee args…)
//     (member obj name) (member? obj name) (index obj e) (index? obj e)
//     (seq e…) (spread e) (super-member name) (super-index e)
//     (super-call args…) new.target
//     (class name? (extends h)? (constructor f)? (method "k" f)…
//            (static method "k" f) (get "k" f) (set "k" f) (field "k" f?)
//            (static block f))                  a computed key prints (computed k)
//   patterns (a target is (id x), a member/index, or a nested pattern)
//     (array-pattern hole|target|(= target init)… (... target)?)
//     (object-pattern ("key" target|(= target init))…
//                     ((computed k) target|(= target init))… (... target)?)
//   Numbers print through number_to_utf8; strings through utf8_from_utf16
//   with " and \ escaped; nothing else is escaped.

namespace sashfold::js {

namespace {

constexpr std::u16string_view use_strict_directive = u"use strict";

char16_t const* punctuator_text(Punctuator p)
{
    switch (p) {
    case Punctuator::LeftBrace: return u"{";
    case Punctuator::RightBrace: return u"}";
    case Punctuator::LeftParen: return u"(";
    case Punctuator::RightParen: return u")";
    case Punctuator::LeftBracket: return u"[";
    case Punctuator::RightBracket: return u"]";
    case Punctuator::Dot: return u".";
    case Punctuator::Ellipsis: return u"...";
    case Punctuator::Semicolon: return u";";
    case Punctuator::Comma: return u",";
    case Punctuator::Less: return u"<";
    case Punctuator::Greater: return u">";
    case Punctuator::LessEqual: return u"<=";
    case Punctuator::GreaterEqual: return u">=";
    case Punctuator::Equal: return u"==";
    case Punctuator::NotEqual: return u"!=";
    case Punctuator::StrictEqual: return u"===";
    case Punctuator::StrictNotEqual: return u"!==";
    case Punctuator::Plus: return u"+";
    case Punctuator::Minus: return u"-";
    case Punctuator::Star: return u"*";
    case Punctuator::Slash: return u"/";
    case Punctuator::Percent: return u"%";
    case Punctuator::StarStar: return u"**";
    case Punctuator::PlusPlus: return u"++";
    case Punctuator::MinusMinus: return u"--";
    case Punctuator::LeftShift: return u"<<";
    case Punctuator::RightShift: return u">>";
    case Punctuator::UnsignedRightShift: return u">>>";
    case Punctuator::Ampersand: return u"&";
    case Punctuator::Pipe: return u"|";
    case Punctuator::Caret: return u"^";
    case Punctuator::Exclamation: return u"!";
    case Punctuator::Tilde: return u"~";
    case Punctuator::AmpersandAmpersand: return u"&&";
    case Punctuator::PipePipe: return u"||";
    case Punctuator::QuestionQuestion: return u"??";
    case Punctuator::Question: return u"?";
    case Punctuator::QuestionDot: return u"?.";
    case Punctuator::Colon: return u":";
    case Punctuator::Assign: return u"=";
    case Punctuator::PlusAssign: return u"+=";
    case Punctuator::MinusAssign: return u"-=";
    case Punctuator::StarAssign: return u"*=";
    case Punctuator::SlashAssign: return u"/=";
    case Punctuator::PercentAssign: return u"%=";
    case Punctuator::StarStarAssign: return u"**=";
    case Punctuator::LeftShiftAssign: return u"<<=";
    case Punctuator::RightShiftAssign: return u">>=";
    case Punctuator::UnsignedRightShiftAssign: return u">>>=";
    case Punctuator::AmpersandAssign: return u"&=";
    case Punctuator::PipeAssign: return u"|=";
    case Punctuator::CaretAssign: return u"^=";
    case Punctuator::AndAssign: return u"&&=";
    case Punctuator::OrAssign: return u"||=";
    case Punctuator::NullishAssign: return u"??" u"=";
    case Punctuator::Arrow: return u"=>";
    }
    return u"?";
}

// The words §12.7.2 reserves only in strict mode code; the lexer hands
// them over as identifiers.
bool is_strict_reserved_word(std::u16string_view name)
{
    return name == u"implements" || name == u"interface" || name == u"let" || name == u"package"
        || name == u"private" || name == u"protected" || name == u"public" || name == u"static" || name == u"yield";
}

bool is_eval_or_arguments(std::u16string_view name)
{
    return name == u"eval" || name == u"arguments";
}

// IsStringWellFormedUnicode (§6.1.4.1): no lone surrogate. A module
// export name spelled as a string must satisfy it (§16.2.2.1).
bool is_well_formed_unicode(std::u16string_view text)
{
    for (std::size_t i = 0; i < text.size(); ++i) {
        char16_t const unit = text[i];
        if (unit >= 0xD800 && unit <= 0xDBFF) {
            if (i + 1 >= text.size() || text[i + 1] < 0xDC00 || text[i + 1] > 0xDFFF)
                return false;
            ++i;
        } else if (unit >= 0xDC00 && unit <= 0xDFFF) {
            return false;
        }
    }
    return true;
}

// BoundNames of a binding target (§8.2.1): the name, or every name a
// pattern binds, in source order.
void bound_names_of(Expression const* target, std::vector<JsString*>& out)
{
    switch (target->type) {
    case NodeType::Identifier:
        out.push_back(static_cast<Identifier const*>(target)->name);
        break;
    case NodeType::ArrayPattern: {
        auto const* pattern = static_cast<ArrayPattern const*>(target);
        for (PatternElement const& element : pattern->elements) {
            if (element.target)
                bound_names_of(element.target, out);
        }
        if (pattern->rest)
            bound_names_of(pattern->rest, out);
        break;
    }
    case NodeType::ObjectPattern: {
        auto const* pattern = static_cast<ObjectPattern const*>(target);
        for (PatternProperty const& property : pattern->properties)
            bound_names_of(property.target, out);
        if (pattern->rest)
            bound_names_of(pattern->rest, out);
        break;
    }
    default:
        break;
    }
}

std::string describe_token(Token const& token)
{
    switch (token.type) {
    case TokenType::EndOfInput:
        return "Unexpected end of input";
    case TokenType::Identifier:
        // A reserved word spelled with an escape is no name and no keyword.
        if (token.has_escape && (Lexer::keyword_for(token.value) || token.value == u"yield" || token.value == u"await" || token.value == u"let"))
            return "Keyword must not contain escaped characters";
        return "Unexpected identifier '" + utf8_from_utf16(token.value) + "'";
    case TokenType::PrivateName:
        return "Unexpected identifier '" + utf8_from_utf16(token.value) + "'";
    case TokenType::Keyword:
        if (token.keyword == Keyword::Enum)
            return "Unexpected reserved word";
        return "Unexpected token '" + utf8_from_utf16(token.value) + "'";
    case TokenType::Punctuator:
        return "Unexpected token '" + utf8_from_utf16(punctuator_text(token.punctuator)) + "'";
    case TokenType::Number:
    case TokenType::BigInt:
        return "Unexpected number";
    case TokenType::String:
        return "Unexpected string";
    case TokenType::Template:
        return "Unexpected template string";
    case TokenType::RegExp:
        return "Unexpected regular expression";
    case TokenType::Invalid:
        return token.message;
    }
    return "Unexpected token";
}

// Whether a `/` after this token is division (the token can end an
// expression) rather than the start of a regular expression. The parser
// re-lexes the cases where the token alone cannot decide (see the file
// comment), so this only has to be right most of the time.
bool ends_expression(Token const& token)
{
    switch (token.type) {
    case TokenType::Identifier:
    case TokenType::PrivateName:
    case TokenType::Number:
    case TokenType::BigInt:
    case TokenType::String:
    case TokenType::RegExp:
    case TokenType::EndOfInput:
        return true;
    case TokenType::Keyword:
        return token.keyword == Keyword::This || token.keyword == Keyword::Null || token.keyword == Keyword::True
            || token.keyword == Keyword::False || token.keyword == Keyword::Super;
    case TokenType::Template:
        return token.template_tail;
    case TokenType::Punctuator:
        return token.punctuator == Punctuator::RightParen || token.punctuator == Punctuator::RightBracket
            || token.punctuator == Punctuator::RightBrace || token.punctuator == Punctuator::PlusPlus
            || token.punctuator == Punctuator::MinusMinus;
    case TokenType::Invalid:
        return false;
    }
    return false;
}

// Binary operator precedence (§13.6–§13.13); 0 means "not a binary
// operator here". `in` is excluded where a for-head forbids it.
struct BinaryOperator {
    int precedence = 0;
    bool logical = false;
    BinaryOp op = BinaryOp::Add;
    LogicalOp logical_op = LogicalOp::And;
};

BinaryOperator binary_operator_for(Token const& token, bool allow_in)
{
    BinaryOperator result;
    if (token.type == TokenType::Keyword) {
        if (token.keyword == Keyword::In && allow_in) {
            result.precedence = 8;
            result.op = BinaryOp::In;
        } else if (token.keyword == Keyword::Instanceof) {
            result.precedence = 8;
            result.op = BinaryOp::Instanceof;
        }
        return result;
    }
    if (token.type != TokenType::Punctuator)
        return result;
    auto binary = [&](int precedence, BinaryOp op) {
        result.precedence = precedence;
        result.op = op;
    };
    auto logical = [&](int precedence, LogicalOp op) {
        result.precedence = precedence;
        result.logical = true;
        result.logical_op = op;
    };
    switch (token.punctuator) {
    case Punctuator::QuestionQuestion: logical(1, LogicalOp::Nullish); break;
    case Punctuator::PipePipe: logical(2, LogicalOp::Or); break;
    case Punctuator::AmpersandAmpersand: logical(3, LogicalOp::And); break;
    case Punctuator::Pipe: binary(4, BinaryOp::BitwiseOr); break;
    case Punctuator::Caret: binary(5, BinaryOp::BitwiseXor); break;
    case Punctuator::Ampersand: binary(6, BinaryOp::BitwiseAnd); break;
    case Punctuator::Equal: binary(7, BinaryOp::Equal); break;
    case Punctuator::NotEqual: binary(7, BinaryOp::NotEqual); break;
    case Punctuator::StrictEqual: binary(7, BinaryOp::StrictEqual); break;
    case Punctuator::StrictNotEqual: binary(7, BinaryOp::StrictNotEqual); break;
    case Punctuator::Less: binary(8, BinaryOp::Less); break;
    case Punctuator::LessEqual: binary(8, BinaryOp::LessEqual); break;
    case Punctuator::Greater: binary(8, BinaryOp::Greater); break;
    case Punctuator::GreaterEqual: binary(8, BinaryOp::GreaterEqual); break;
    case Punctuator::LeftShift: binary(9, BinaryOp::LeftShift); break;
    case Punctuator::RightShift: binary(9, BinaryOp::RightShift); break;
    case Punctuator::UnsignedRightShift: binary(9, BinaryOp::UnsignedRightShift); break;
    case Punctuator::Plus: binary(10, BinaryOp::Add); break;
    case Punctuator::Minus: binary(10, BinaryOp::Subtract); break;
    case Punctuator::Star: binary(11, BinaryOp::Multiply); break;
    case Punctuator::Slash: binary(11, BinaryOp::Divide); break;
    case Punctuator::Percent: binary(11, BinaryOp::Remainder); break;
    case Punctuator::StarStar: binary(12, BinaryOp::Exponent); break;
    default: break;
    }
    return result;
}

constexpr int exponent_precedence = 12;

std::optional<AssignmentOp> assignment_operator_for(Token const& token)
{
    if (token.type != TokenType::Punctuator)
        return std::nullopt;
    switch (token.punctuator) {
    case Punctuator::Assign: return AssignmentOp::Assign;
    case Punctuator::PlusAssign: return AssignmentOp::Add;
    case Punctuator::MinusAssign: return AssignmentOp::Subtract;
    case Punctuator::StarAssign: return AssignmentOp::Multiply;
    case Punctuator::SlashAssign: return AssignmentOp::Divide;
    case Punctuator::PercentAssign: return AssignmentOp::Remainder;
    case Punctuator::StarStarAssign: return AssignmentOp::Exponent;
    case Punctuator::LeftShiftAssign: return AssignmentOp::LeftShift;
    case Punctuator::RightShiftAssign: return AssignmentOp::RightShift;
    case Punctuator::UnsignedRightShiftAssign: return AssignmentOp::UnsignedRightShift;
    case Punctuator::AmpersandAssign: return AssignmentOp::BitwiseAnd;
    case Punctuator::PipeAssign: return AssignmentOp::BitwiseOr;
    case Punctuator::CaretAssign: return AssignmentOp::BitwiseXor;
    case Punctuator::AndAssign: return AssignmentOp::LogicalAnd;
    case Punctuator::OrAssign: return AssignmentOp::LogicalOr;
    case Punctuator::NullishAssign: return AssignmentOp::Nullish;
    default: return std::nullopt;
    }
}

std::optional<UnaryOp> unary_operator_for(Token const& token)
{
    if (token.type == TokenType::Keyword) {
        switch (token.keyword) {
        case Keyword::Typeof: return UnaryOp::Typeof;
        case Keyword::Void: return UnaryOp::Void;
        case Keyword::Delete: return UnaryOp::Delete;
        default: return std::nullopt;
        }
    }
    if (token.type != TokenType::Punctuator)
        return std::nullopt;
    switch (token.punctuator) {
    case Punctuator::Minus: return UnaryOp::Minus;
    case Punctuator::Plus: return UnaryOp::Plus;
    case Punctuator::Exclamation: return UnaryOp::Not;
    case Punctuator::Tilde: return UnaryOp::BitwiseNot;
    default: return std::nullopt;
    }
}

using BindingKind = ScopeInfo::Binding::Kind;

// A reference on its way out through the scopes. It is resolved in the
// first scope that declares its name — or, for `this`, `new.target` and the
// home object, in the first non-arrow function, which has those as implicit
// bindings — and handed to the enclosing scope otherwise. Resolution waits
// for a scope to close because a reference may precede its declaration.
struct PendingReference {
    Expression* node = nullptr; // null for an implicit use with no node of its own (the `this` of `super.x`)
    JsString* name = nullptr; // null for an implicit binding
    ScopeInfo* from = nullptr; // the innermost ScopeInfo around the reference, set on the way out
    BindingKind implicit = BindingKind::Var; // This, NewTarget or HomeObject when name is null
    bool from_inner_function = false;
    bool through_with = false;
    // Out of a function or a scope a direct eval or a with can add names to.
    bool through_dynamic = false;
    bool in_parameters = false; // waiting at a function's top level from its parameter list
};

// A reference found in a scope of the function being parsed; its kind,
// hops and slot are settled when that function closes and every capture
// in it is known.
struct BoundReference {
    Expression* node = nullptr;
    ScopeInfo* from = nullptr;
    ScopeInfo* declaring = nullptr;
    std::uint32_t index = 0;
    bool through_with = false;
};

// A hash table keyed by atoms (compared by pointer), open addressing with
// linear probing in one array: a big scope's names go in without an
// allocation each, which a node-based set would make.
template<typename Value>
class AtomTable {
public:
    explicit AtomTable(std::size_t expected = 16)
    {
        std::size_t capacity = 16;
        while (capacity < expected * 2)
            capacity *= 2;
        m_slots.assign(capacity, Slot {});
    }
    Value const* find(JsString* key) const
    {
        for (std::size_t i = index_of(key);; i = (i + 1) & (m_slots.size() - 1)) {
            if (m_slots[i].key == key)
                return &m_slots[i].value;
            if (!m_slots[i].key)
                return nullptr;
        }
    }
    // False when the key was there already (its value is kept).
    bool insert(JsString* key, Value value)
    {
        if ((m_count + 1) * 2 > m_slots.size())
            grow();
        for (std::size_t i = index_of(key);; i = (i + 1) & (m_slots.size() - 1)) {
            if (m_slots[i].key == key)
                return false;
            if (!m_slots[i].key) {
                m_slots[i] = Slot { key, value };
                ++m_count;
                return true;
            }
        }
    }

private:
    struct Slot {
        JsString* key = nullptr;
        Value value {};
    };
    std::size_t index_of(JsString* key) const
    {
        // Fibonacci hashing of the address: atoms are aligned heap cells, so
        // the low bits alone would crowd.
        auto const bits = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(key));
        return static_cast<std::size_t>((bits * 0x9E3779B97F4A7C15ull) >> 32) & (m_slots.size() - 1);
    }
    void grow()
    {
        std::vector<Slot> old = std::move(m_slots);
        m_slots.assign(old.size() * 2, Slot {});
        m_count = 0;
        for (Slot const& slot : old) {
            if (slot.key)
                insert(slot.key, slot.value);
        }
    }
    std::vector<Slot> m_slots;
    std::size_t m_count = 0;
};

// A scope's bindings by name, built when many references meet many
// bindings (a bundle's top-level function) so that resolving stays linear.
using BindingIndex = AtomTable<std::uint32_t>;

std::optional<BindingIndex> index_bindings(ScopeInfo const& info, std::size_t references)
{
    if (info.bindings.size() <= 16 || references <= 16)
        return std::nullopt;
    BindingIndex index(info.bindings.size());
    for (std::size_t i = 0; i < info.bindings.size(); ++i) {
        if (info.bindings[i].name)
            index.insert(info.bindings[i].name, static_cast<std::uint32_t>(i));
    }
    return index;
}

// A set of binding names that stays in place while it is small, which is
// nearly every scope, and becomes a hash table once it is not.
class BindingNames {
public:
    bool contains(JsString* name) const
    {
        if (m_many)
            return m_many->find(name) != nullptr;
        return std::find(m_few.begin(), m_few.begin() + m_count, name) != m_few.begin() + m_count;
    }
    // False when the name was there already.
    bool insert(JsString* name)
    {
        if (m_many)
            return m_many->insert(name, true);
        if (std::find(m_few.begin(), m_few.begin() + m_count, name) != m_few.begin() + m_count)
            return false;
        if (m_count < m_few.size()) {
            m_few[m_count++] = name;
            return true;
        }
        m_many.emplace(m_few.size() * 4);
        for (JsString* few : m_few)
            m_many->insert(few, true);
        return m_many->insert(name, true);
    }

private:
    // Only the first m_count are ever read, so the array is left unfilled.
    std::array<JsString*, 12> m_few;
    std::size_t m_count = 0;
    std::optional<AtomTable<bool>> m_many;
};

// A lexical scope while it is open: what it declares, and every `var`
// name declared inside it (own or nested), which is what a lexical name
// must not collide with (§14.2.1).
struct Scope {
    Declarations* declarations = nullptr; // null for a catch parameter scope
    std::unordered_set<JsString*> lexical_names;
    std::unordered_set<JsString*> function_names; // block-level function declarations, for B.3.2.4
    std::unordered_set<JsString*> var_names;
    int id = 0;
    bool is_function_top = false;
    bool is_module_top = false; // §16.2.1.1: function declarations are lexical here, and imports bind here
    bool is_catch_parameter = false; // B.3.4: a `var` may redeclare the parameter
    bool is_catch_body = false; // its lexicals must not redeclare the parameter (§14.15.1)
    // The resolution: the scope's ScopeInfo — made at its first binding for
    // a block, a for head or a catch, at once for the other kinds — and
    // where its entries begin on the parser's three stacks: the bindings it
    // declares in order (lexicals, block functions, catch parameters,
    // imports, the own names of classes and function expressions; vars go
    // to the function), the references still looking for their binding, and
    // the ScopeInfos opened inside whose parent is not known yet. Scopes
    // nest, so everything above a scope's start is its own or was handed to
    // it by a scope that closed inside it.
    ScopeInfo::Kind kind = ScopeInfo::Kind::Block;
    std::uint32_t start = 0;
    ScopeInfo* info = nullptr;
    std::size_t declared_start = 0;
    std::size_t references_start = 0;
    std::size_t children_start = 0;
    // A direct eval was written while the scope was open, so its ScopeInfo
    // (which a block may not have yet) is told when the scope closes.
    bool eval_reaches = false;
};

// A ScopeInfo waiting for its parent, and whether it was opened in a
// parameter list (whose scope may be apart from the body's).
struct PendingChild {
    ScopeInfo* info = nullptr;
    bool in_parameters = false;
};

struct Label {
    JsString* name;
    bool is_iteration;
};

// A block-level function declaration in sloppy code becomes a `var` of the
// enclosing function (B.3.2.1) unless that would clash with a lexical
// declaration of a scope between them — including ones declared later —
// so the decision waits until the function body is finished.
struct AnnexBCandidate {
    JsString* name;
    FunctionDeclaration* declaration;
    std::vector<int> enclosing_scopes;
};

// The state of one function (or the program) being parsed.
struct FunctionContext {
    FunctionNode* node = nullptr; // null for the program
    Declarations* declarations = nullptr;
    std::vector<std::unique_ptr<Scope>> scopes; // scopes[0] is the function's top level
    std::unordered_map<int, std::unordered_set<JsString*>> retired_lexicals; // by scope id, for Annex B
    std::vector<Label> labels;
    std::unordered_set<JsString*> parameter_names;
    std::unordered_set<JsString*> var_set; // what declarations->vars holds
    std::vector<AnnexBCandidate> annex_b;
    int next_scope_id = 0;
    int iteration_depth = 0;
    int breakable_depth = 0;
    bool is_strict = false;
    bool is_arrow = false;
    bool use_strict_directive = false; // the body's own "use strict" (§15.2.1: not with a non-simple parameter list)
    // What `super` and `new.target` may do here (§15.7.1, §13.3.7.1); an
    // arrow inherits its enclosing function's answers.
    bool allow_super_property = false;
    bool allow_super_call = false;
    bool allow_new_target = false;
    bool in_field_initializer = false; // `arguments` is an early error (§15.7.1)
    bool in_static_block = false;
    // `await` may not be bound or referred to directly in a static block
    // (§15.7.1) — unlike the `arguments` rule above, an arrow is a function
    // boundary here, so arrows do not inherit this.
    bool await_reserved = false;
    // The grammar's [Yield] and [Await] parameters: inside a generator body
    // `yield` is an expression and never a name; inside an async body the
    // same for `await`. An arrow's parameters are parsed with the enclosing
    // function's answers, its body with its own (§15.3: ConciseBody is
    // [~Yield, ~Await]; an async arrow's is [+Await]).
    bool in_generator = false;
    bool in_async = false;
    // Between a function's `(` and `)`: a yield or await expression there
    // is an early error (§15.1.1, §15.5.1, §15.8.1).
    bool in_parameters = false;
    // The resolution. `info` is the function's (or the program's) scope;
    // what the parameter list refers to and opens is told apart from the
    // body's, since the two are separate scopes when the parameters have
    // expressions (§10.2.11 step 28). On the parser's stacks, from these
    // starts: the references found in this function's scopes, settled at
    // its end, and every ScopeInfo its frame runs.
    ScopeInfo* info = nullptr;
    std::size_t parameters_start = 0; // the parameter names, in order, each once
    std::size_t bound_start = 0;
    std::size_t infos_start = 0;
    std::vector<Expression const*> own_references; // with ParseOptions::record_references
    bool has_direct_eval = false; // written in this function itself
    // A direct eval here or in an arrow inside, whose code sees this
    // function's this, new.target, home object and arguments.
    bool eval_sees_this = false;
    bool contains_with = false; // a with statement directly in this function
};

// An error the cover grammar defers (§13.2.5.1): `{ a = 1 }` and a
// duplicate `__proto__` are fine in an object literal that turns out to
// be an assignment pattern, and errors in one that stays a literal.
struct CoverError {
    SourcePosition position;
    std::string message;
};

// A class body's private names (§15.7.1 AllPrivateIdentifiersValid): what
// it declares — with the kind, so a getter and a setter may share a name
// and nothing else may — and every `#x` its code refers to, checked when
// the body ends; a name the body does not declare is handed outward to the
// enclosing class, and is an error with no class left to take it.
struct PrivateScope {
    enum Kind : std::uint8_t { Field = 1, Method = 2, Getter = 4, Setter = 8, Static = 16 };
    std::unordered_map<JsString*, std::uint8_t> declared;
    std::vector<std::pair<JsString*, SourcePosition>> referenced;
};

// An export entry as it was parsed, before the module's end sorts it into
// the local, indirect and star tables (§16.2.1.6.1 ParseModule).
struct PendingExport {
    ExportEntryRecord entry;
    SourcePosition position;
};

} // namespace

struct Parser::Impl {
    Impl(Heap& heap, std::u16string source, ParseOptions options);
    // A second parse of a lazy stub's body, into the stub's own program.
    Impl(Heap& heap, FunctionNode& stub, ParseOptions options);

    // Tokens.
    void advance();
    void relex(bool regex_allowed);
    void relex_as_division();
    struct Snapshot {
        Lexer::State lexer_state;
        Token current;
        Lexer::State current_start;
        bool current_regex_allowed;
        std::uint32_t previous_end;
    };
    Snapshot snapshot() const;
    void rewind(Snapshot const& snapshot);
    Token peek();
    bool expect(Punctuator);
    bool consume_semicolon();
    bool fail(SourcePosition, std::string message);
    bool fail_unexpected();
    bool enter();
    void leave() { --m_depth; }

    // Scopes and declarations.
    FunctionContext& function() { return *m_functions.back(); }
    FunctionContext const& function() const { return *m_functions.back(); }
    bool is_strict() const { return function().is_strict; }
    Scope& scope() { return *function().scopes.back(); }
    void push_function(FunctionNode*, Declarations*, bool is_arrow);
    bool pop_function();
    Scope& push_scope(Declarations*, ScopeInfo::Kind = ScopeInfo::Kind::Block);
    ScopeInfo* pop_scope(); // the closed scope's ScopeInfo, null when it had none
    // Resolution (the scope tree on the Program): references go out
    // through the open scopes as those close; bindings are recorded on the
    // scope that declares them.
    ScopeInfo* make_scope_info(Scope&);
    void declare_binding(JsString* name, BindingKind);
    void add_reference(Expression* node, JsString* name, BindingKind implicit = BindingKind::Var);
    bool at_parameter_level() const; // the innermost open scope is a parameter list's
    bool bind(ScopeInfo&, PendingReference const&, BindingIndex const* by_name);
    void settle_function(FunctionContext&);
    // Lazy parsing: letting go of a checked body, and a free name of a body
    // parsed the second time resolved in the settled scopes around it, as
    // the first parse's closing scopes resolved it.
    void let_go_of_body(FunctionNode*, Program::Mark const&, std::size_t references_start);
    void resolve_outside(PendingReference const&, ScopeInfo* enclosing);
    bool declare_var(JsString* name, SourcePosition);
    bool declare_lexical(JsString* name, bool is_const, SourcePosition);
    // Private names (§15.7.1): declared by a class element, referred to by
    // `o.#x` and `#x in o`, settled when the class body ends.
    bool declare_private(ClassElement const&, SourcePosition);
    bool reference_private(JsString* name, SourcePosition);
    bool close_private_scope();
    bool declare_function(FunctionDeclaration*, SourcePosition);
    // Modules (§16.2): an import binding is a lexical name of the module
    // scope listed in no Declarations; an export name is claimed once;
    // finish_module checks every local export against the scope and sorts
    // the entries into the Program's tables.
    bool declare_module_binding(JsString* name, SourcePosition);
    bool add_export_name(JsString* name, SourcePosition);
    void request_module(JsString* specifier, std::vector<ImportAttribute> const&);
    bool finish_module();
    std::unordered_set<JsString*> const* lexicals_of(int scope_id) const;
    void note_this();
    bool note_arguments();
    void note_direct_eval();
    bool check_binding_identifier(Token const&, bool strict); // with the current function's yield/await answers
    bool check_binding_identifier(Token const&, bool strict, bool yield_reserved, bool await_reserved);
    bool check_reserved_reference(Token const&); // `yield` in a generator, `await` in async code or a static block
    bool check_simple_target(Expression const*, SourcePosition, std::string_view what);

    // Nodes.
    template<typename T>
    T* make(SourcePosition position)
    {
        T* node = m_program->make<T>();
        node->position = position;
        return node;
    }
    template<typename T>
    T* finish(T* node)
    {
        node->end_offset = m_previous_end;
        return node;
    }
    JsString* atom(std::u16string_view text)
    {
        if (!m_options.any_thread)
            return m_heap.atom(text);
        // Off the heap's thread each name crosses the heap's lock once per
        // parse: a bundle names the same few thousand identifiers a million
        // times. The keys view the atoms' own data, which never moves.
        if (auto const found = m_local_atoms.find(text); found != m_local_atoms.end())
            return found->second;
        JsString* const made = m_heap.atom_from_any_thread(text);
        m_local_atoms.emplace(made->view(), made);
        return made;
    }

    // Expressions. `cover` means the caller may still turn the result
    // into an assignment pattern, so the cover grammar's deferred errors
    // wait for its decision.
    Expression* parse_expression(bool allow_in, bool cover = false);
    Expression* parse_assignment(bool allow_in, bool cover = false);
    bool check_cover(std::size_t mark);
    Expression* parse_conditional(bool allow_in);
    Expression* parse_binary(int min_precedence, bool allow_in, bool nullish_operand = false);
    Expression* parse_unary();
    Expression* parse_left_hand_side();
    Expression* parse_new();
    Expression* parse_call_tail(Expression*, bool allow_call);
    bool parse_arguments(std::vector<Expression*>&);
    Expression* parse_primary();
    Expression* parse_identifier_reference();
    Expression* parse_parenthesised();
    Expression* parse_array_literal();
    Expression* parse_object_literal();
    bool parse_property_key(PropertyDefinition&, Token* key_token);
    Expression* parse_template(bool tagged = false);
    Expression* parse_function_expression(bool is_async);
    bool looks_like_arrow_head();
    // `async_start` set: an async arrow, `async` already consumed.
    Expression* parse_arrow(bool allow_in, std::optional<SourcePosition> async_start = std::nullopt);
    Expression* parse_yield(bool allow_in);
    bool expression_follows_yield() const;
    Expression* parse_super();
    Expression* parse_import_expression();

    // Classes (§15.7). `allow_anonymous`: `export default class {}`.
    ClassNode* parse_class(bool is_expression, bool allow_anonymous = false);
    Expression* parse_class_expression();
    Statement* parse_class_declaration(bool default_export = false);
    bool parse_class_element(ClassNode&);
    bool parse_static_block(ClassNode&, SourcePosition start);

    // Patterns (§14.3.3, §13.15.5). A binding pattern is parsed where a
    // declaration, a parameter or a catch clause says one stands, and the
    // tokens of the names it binds go to `bound` for the caller's
    // declarations and early errors; an assignment pattern is converted
    // from the literal that covered it.
    Expression* parse_binding_pattern(std::vector<Token>& bound);
    Expression* parse_binding_target(std::vector<Token>& bound);
    Expression* to_assignment_pattern(Expression* literal);
    Expression* to_assignment_target(Expression*, bool allow_pattern);

    // Functions.
    enum class FunctionKind { Declaration, Expression, Method, Getter, Setter, Arrow };
    // `likely_called`: a function expression in parentheses, whose body
    // lazy parsing keeps.
    bool parse_function_rest(FunctionNode*, FunctionKind, std::optional<Token> name_token, bool likely_called = false);
    bool lazy_candidate(FunctionNode const*, FunctionKind) const; // a body that may be let go of once parsed
    bool parse_formal_parameters(FunctionNode*, std::vector<Token>& bound);
    bool parse_function_body(FunctionNode*);
    bool parse_directive_prologue(std::vector<Statement*>& body);
    // `yield_reserved`/`await_reserved`: the parameters' [Yield]/[Await]
    // answers, captured where they were parsed (an arrow's differ from its
    // body's).
    bool finish_parameters(FunctionNode*, FunctionKind, std::vector<Token> const& parameter_tokens,
        std::optional<Token> const& name_token, bool yield_reserved, bool await_reserved);

    // Statements.
    bool parse_program_body();
    Statement* parse_statement_list_item();
    Statement* parse_statement(bool is_body);
    Statement* parse_statement_inner(bool is_body);
    Statement* parse_iteration_body();
    bool parse_statement_list(std::vector<Statement*>&, bool until_case);
    BlockStatement* parse_block(bool is_catch_body);
    Statement* parse_variable_statement();
    VariableDeclaration* parse_declaration_list(VariableDeclaration::Kind, bool allow_in, bool in_for_head);
    Statement* parse_function_declaration(bool is_async, bool default_export = false);
    // Modules (§16.2.2, §16.2.3).
    Statement* parse_import_declaration();
    bool parse_imported_binding(ImportDeclaration&, JsString* import_name);
    bool parse_named_imports(ImportDeclaration&);
    Statement* parse_export_declaration();
    bool parse_named_exports(ExportDeclaration&, std::vector<Token>& local_tokens);
    bool check_export_reference(Token const&);
    JsString* parse_module_export_name();
    bool parse_from_clause(JsString*& specifier);
    bool parse_with_clause(std::vector<ImportAttribute>&);
    Statement* parse_if();
    Statement* parse_for();
    Statement* parse_while();
    Statement* parse_do_while();
    Statement* parse_continue();
    Statement* parse_break();
    Statement* parse_return();
    Statement* parse_with();
    Statement* parse_switch();
    Statement* parse_throw();
    Statement* parse_try();
    Statement* parse_labelled(bool is_body);
    Statement* parse_expression_statement();
    bool is_let_declaration_start();

    Heap& m_heap;
    // The program being made, owned until parse_program hands it over; a
    // second parse of a lazy body writes into the stub's program instead.
    std::unique_ptr<Program> m_owned_program;
    Program* m_program = nullptr;
    // That second parse's function: its context is the outermost one, its
    // scope the stub's, and what its body leaves unresolved goes to
    // resolve_outside rather than to a program.
    FunctionNode* m_lazy_root = nullptr;
    // The function expression about to be parsed opens a parenthesized
    // expression (parse_parenthesised), so it is likely called at once.
    bool m_parenthesized_function = false;
    Lexer m_lexer;
    ParseOptions m_options;
    std::unordered_map<std::u16string_view, JsString*> m_local_atoms; // any_thread: what this parse interned
    Token m_current;
    Lexer::State m_current_start; // where m_current was lexed from, for relex()
    bool m_current_regex_allowed = false;
    std::uint32_t m_previous_end = 0;
    std::optional<ParseError> m_error;
    int m_depth = 0;
    std::vector<std::unique_ptr<FunctionContext>> m_functions;
    // The cover grammar's deferred errors, in source order: a literal
    // that becomes a pattern drops the ones inside it, one that stays a
    // literal reports the first (check_cover).
    std::vector<CoverError> m_cover_errors;
    // One per class body being parsed, innermost last; a direct eval inside
    // a class starts with a base scope holding the names in scope there.
    std::vector<PrivateScope> m_private_scopes;
    // Set by parse_binding_pattern when the pattern holds an initializer
    // or a computed key (ContainsExpression), for the parameter list.
    bool m_pattern_has_expression = false;
    // The module's export names so far (each once, §16.2.1.1) and its
    // export entries, sorted into the Program's tables by finish_module.
    std::unordered_set<JsString*> m_export_names;
    std::vector<PendingExport> m_export_entries;
    // The resolution's stacks, shared by every open scope and function
    // (each keeps where its entries begin), so that a scope costs no
    // allocation of its own.
    std::vector<std::pair<JsString*, BindingKind>> m_declared;
    std::vector<JsString*> m_parameters;
    std::vector<PendingReference> m_references;
    std::vector<PendingChild> m_children;
    std::vector<BoundReference> m_bound;
    std::vector<ScopeInfo*> m_infos;
};

Parser::Impl::Impl(Heap& heap, std::u16string source, ParseOptions options)
    : m_heap(heap)
    , m_owned_program(std::make_unique<Program>())
    , m_program(m_owned_program.get())
    , m_lexer(std::u16string_view())
    , m_options(options)
{
    m_program->source = std::move(source);
    m_lexer = Lexer(m_program->source, !m_options.module);
    m_current_start = m_lexer.save();
    m_current_regex_allowed = true;
    m_current = m_lexer.next(true);
    if (!m_options.private_names.empty()) {
        // Eval code inside a class body: the names the caller's classes
        // declared are in scope, as if a class around this program had them.
        m_private_scopes.emplace_back();
        for (std::u16string const& name : m_options.private_names)
            m_private_scopes.back().declared.emplace(atom(name), PrivateScope::Field);
    }
}

// The lexer starts at the stub's `(`, line and column as the first parse
// met it. The `#x`s the body names were checked against its classes then;
// a base scope that is never closed takes them now.
Parser::Impl::Impl(Heap& heap, FunctionNode& stub, ParseOptions options)
    : m_heap(heap)
    , m_program(const_cast<Program*>(stub.program))
    , m_lazy_root(&stub)
    , m_lexer(std::u16string_view())
    , m_options(options)
{
    m_options.module = m_program->is_module;
    m_options.lazy_functions = true;
    m_lexer = Lexer(m_program->source, !m_options.module);
    m_lexer.restore(Lexer::State { stub.parameters_position.offset, stub.parameters_position.line, stub.parameters_position.column });
    m_current_start = m_lexer.save();
    m_current_regex_allowed = false;
    m_current = m_lexer.next(false);
    m_private_scopes.emplace_back();
}

bool Parser::Impl::declare_private(ClassElement const& element, SourcePosition position)
{
    // §15.7.1: a private name is declared once — except that a getter and a
    // setter may share it, when both are static or both are not.
    std::uint8_t bits = element.is_static ? PrivateScope::Static : 0;
    switch (element.kind) {
    case ClassElement::Kind::Getter: bits |= PrivateScope::Getter; break;
    case ClassElement::Kind::Setter: bits |= PrivateScope::Setter; break;
    case ClassElement::Kind::Method: bits |= PrivateScope::Method; break;
    case ClassElement::Kind::Field: bits |= PrivateScope::Field; break;
    case ClassElement::Kind::StaticBlock: return true;
    }
    PrivateScope& scope = m_private_scopes.back();
    auto const existing = scope.declared.find(element.key);
    if (existing == scope.declared.end()) {
        scope.declared.emplace(element.key, bits);
        return true;
    }
    std::uint8_t const old_kind = existing->second & ~PrivateScope::Static;
    std::uint8_t const new_kind = bits & ~PrivateScope::Static;
    bool const pair = (old_kind == PrivateScope::Getter && new_kind == PrivateScope::Setter)
        || (old_kind == PrivateScope::Setter && new_kind == PrivateScope::Getter);
    if (pair && (existing->second & PrivateScope::Static) == (bits & PrivateScope::Static)) {
        existing->second = existing->second | bits;
        return true;
    }
    return fail(position, "Identifier '" + element.key->to_utf8() + "' has already been declared");
}

bool Parser::Impl::reference_private(JsString* name, SourcePosition position)
{
    if (m_private_scopes.empty())
        return fail(position, "Private field '" + name->to_utf8() + "' must be declared in an enclosing class");
    m_private_scopes.back().referenced.emplace_back(name, position);
    return true;
}

bool Parser::Impl::close_private_scope()
{
    // AllPrivateIdentifiersValid: what this body did not declare, the
    // enclosing class may; with none left, the first such name is the error.
    PrivateScope const scope = std::move(m_private_scopes.back());
    m_private_scopes.pop_back();
    for (auto const& [name, position] : scope.referenced) {
        if (scope.declared.contains(name))
            continue;
        if (m_private_scopes.empty())
            return fail(position, "Private field '" + name->to_utf8() + "' must be declared in an enclosing class");
        m_private_scopes.back().referenced.emplace_back(name, position);
    }
    return true;
}

// ---- tokens ---------------------------------------------------------------

void Parser::Impl::advance()
{
    m_previous_end = m_current.end_offset;
    bool const regex_allowed = !ends_expression(m_current);
    m_current_start = m_lexer.save();
    m_current_regex_allowed = regex_allowed;
    m_lexer.next_into(m_current, regex_allowed);
}

// Lexes the current token again with the other reading of `/`.
void Parser::Impl::relex(bool regex_allowed)
{
    m_lexer.restore(m_current_start);
    m_current_regex_allowed = regex_allowed;
    m_lexer.next_into(m_current, regex_allowed);
}

Parser::Impl::Snapshot Parser::Impl::snapshot() const
{
    return Snapshot { m_lexer.save(), m_current, m_current_start, m_current_regex_allowed, m_previous_end };
}

void Parser::Impl::rewind(Snapshot const& snapshot)
{
    m_lexer.restore(snapshot.lexer_state);
    m_current = snapshot.current;
    m_current_start = snapshot.current_start;
    m_current_regex_allowed = snapshot.current_regex_allowed;
    m_previous_end = snapshot.previous_end;
}

// The token after the current one, without consuming anything.
Token Parser::Impl::peek()
{
    Snapshot const saved = snapshot();
    advance();
    Token next = m_current;
    rewind(saved);
    return next;
}

bool Parser::Impl::fail(SourcePosition position, std::string message)
{
    if (!m_error)
        m_error = ParseError { position, std::move(message) };
    return false;
}

bool Parser::Impl::fail_unexpected()
{
    return fail(m_current.position, describe_token(m_current));
}

bool Parser::Impl::expect(Punctuator p)
{
    if (!m_current.is(p))
        return fail_unexpected();
    advance();
    return true;
}

// Automatic semicolon insertion (§12.10.1): a `;` is taken; otherwise one
// is inserted before a `}`, at the end of the input, or when the
// offending token sits on a new line.
bool Parser::Impl::consume_semicolon()
{
    if (m_current.is(Punctuator::Semicolon)) {
        advance();
        return true;
    }
    if (m_current.is(Punctuator::RightBrace) || m_current.type == TokenType::EndOfInput || m_current.newline_before)
        return true;
    // `await x` outside an async body reads as the name `await` followed by
    // something that cannot follow it; V8 says what was meant.
    std::u16string_view const source = m_program->source;
    if (m_current.type != TokenType::Invalid && m_previous_end >= 5 && m_previous_end <= source.size()
        && source.substr(m_previous_end - 5, 5) == u"await"
        && (m_previous_end == 5 || !Lexer::is_identifier_part(source[m_previous_end - 6]))
        && (m_functions.empty() || !function().in_async))
        return fail(m_current.position, "await is only valid in async functions and the top level bodies of modules");
    return fail_unexpected();
}

bool Parser::Impl::enter()
{
    if (++m_depth > Parser::max_nesting_depth) {
        --m_depth;
        return fail(m_current.position, "too much nesting");
    }
    return true;
}

// ---- scopes -----------------------------------------------------------------

void Parser::Impl::push_function(FunctionNode* node, Declarations* declarations, bool is_arrow)
{
    auto context = std::make_unique<FunctionContext>();
    context->node = node;
    context->declarations = declarations;
    context->is_arrow = is_arrow;
    // A lazy body's second parse starts at its own function, with the
    // strictness the code around it had.
    bool const lazy_root = m_functions.empty() && node != nullptr;
    context->is_strict = lazy_root ? node->enclosing_strict
        : m_functions.empty()      ? (m_options.strict || m_options.module)
                                   : function().is_strict;
    if (node)
        node->is_strict = context->is_strict;
    if (m_functions.empty() && !lazy_root) {
        context->allow_new_target = m_options.in_function;
        context->allow_super_property = m_options.allow_super_property;
        context->allow_super_call = m_options.allow_super_call;
        context->in_field_initializer = m_options.in_field_initializer;
        // Module code is [+Await] at its top level (§16.2.1 ModuleItem).
        context->in_async = m_options.module;
    } else if (is_arrow) {
        FunctionContext const& outer = function();
        context->allow_new_target = outer.allow_new_target;
        context->allow_super_property = outer.allow_super_property;
        context->allow_super_call = outer.allow_super_call;
        context->in_field_initializer = outer.in_field_initializer;
        context->in_static_block = outer.in_static_block;
        // The parameters take the enclosing [Yield]/[Await] (an async
        // arrow's are [~Yield, +Await]); parse_arrow resets both for the
        // body once `=>` is consumed.
        bool const async_arrow = node && node->is_async;
        context->in_generator = !async_arrow && outer.in_generator;
        context->in_async = async_arrow || outer.in_async || outer.await_reserved;
    } else {
        context->allow_new_target = true;
        context->allow_super_property = node && node->is_method;
        context->allow_super_call = node && node->is_derived_constructor;
        context->in_field_initializer = node && node->is_field_initializer;
        context->in_static_block = node && node->is_static_block;
        context->await_reserved = node && node->is_static_block;
        context->in_generator = node && node->is_generator;
        context->in_async = node && node->is_async;
    }
    context->parameters_start = m_parameters.size();
    context->bound_start = m_bound.size();
    context->infos_start = m_infos.size();
    m_functions.push_back(std::move(context));
    ScopeInfo::Kind const kind = node ? ScopeInfo::Kind::Function
        : m_options.module            ? ScopeInfo::Kind::Module
        : m_options.eval              ? ScopeInfo::Kind::Eval
                                      : ScopeInfo::Kind::Program;
    Scope& top = push_scope(declarations, kind);
    top.is_function_top = true;
    if (node)
        top.start = node->position.offset;
    FunctionContext& fn = function();
    if (lazy_root) {
        // The stub's scope becomes the function's again: its parent, set
        // when the scope around it closed, is where the free names go.
        top.info = node->scope;
        m_infos.push_back(node->scope);
        fn.info = node->scope;
        return;
    }
    fn.info = make_scope_info(top);
}

Scope& Parser::Impl::push_scope(Declarations* declarations, ScopeInfo::Kind kind)
{
    FunctionContext& fn = function();
    auto scope_ptr = std::make_unique<Scope>();
    scope_ptr->declarations = declarations;
    scope_ptr->id = fn.next_scope_id++;
    scope_ptr->kind = kind;
    scope_ptr->start = m_current.position.offset;
    scope_ptr->declared_start = m_declared.size();
    scope_ptr->references_start = m_references.size();
    scope_ptr->children_start = m_children.size();
    fn.scopes.push_back(std::move(scope_ptr));
    Scope& pushed = *fn.scopes.back();
    // A with, a class's name and a function expression's name are scopes
    // whatever they hold; a block, a for head and a catch only once they
    // declare something (declare_binding).
    if (kind == ScopeInfo::Kind::With || kind == ScopeInfo::Kind::ClassName || kind == ScopeInfo::Kind::FunctionName)
        make_scope_info(pushed);
    return pushed;
}

// Closes a scope below a function's top level: its bindings are recorded
// (block functions first, then the rest in declaration order), the
// references waiting in it are resolved against them or handed outward —
// marked as passing a with when this is one — and the ScopeInfos opened
// inside learn their parent.
ScopeInfo* Parser::Impl::pop_scope()
{
    FunctionContext& fn = function();
    std::unique_ptr<Scope> closing = std::move(fn.scopes.back());
    fn.scopes.pop_back();
    fn.retired_lexicals[closing->id] = std::move(closing->lexical_names);
    ScopeInfo* const info = closing->info;
    // What this scope does not settle now waits in the enclosing one, or
    // with the parameter list's when that is where the scope stood.
    bool const to_parameters = at_parameter_level();
    if (info) {
        info->eval_reaches = closing->eval_reaches;
        BindingNames names;
        info->bindings.reserve(m_declared.size() - closing->declared_start);
        for (int pass = 0; pass < 2; ++pass) {
            for (std::size_t i = closing->declared_start; i < m_declared.size(); ++i) {
                auto const [name, kind] = m_declared[i];
                if ((kind == BindingKind::Function) != (pass == 0) || !names.insert(name))
                    continue;
                info->bindings.push_back(ScopeInfo::Binding { name, kind, false, 0 });
            }
        }
        for (std::size_t i = closing->children_start; i < m_children.size(); ++i)
            m_children[i].info->parent = info;
        m_children.resize(closing->children_start);
        m_children.push_back(PendingChild { info, to_parameters });
    } else {
        for (std::size_t i = closing->children_start; i < m_children.size(); ++i)
            m_children[i].in_parameters = to_parameters;
    }
    m_declared.resize(closing->declared_start);
    std::optional<BindingIndex> const by_name
        = info ? index_bindings(*info, m_references.size() - closing->references_start) : std::nullopt;
    std::size_t kept = closing->references_start;
    for (std::size_t i = closing->references_start; i < m_references.size(); ++i) {
        PendingReference reference = m_references[i];
        if (info) {
            if (!reference.from)
                reference.from = info;
            if (bind(*info, reference, by_name ? &*by_name : nullptr))
                continue;
            if (info->kind == ScopeInfo::Kind::With)
                reference.through_with = true;
            if (info->dynamic)
                reference.through_dynamic = true;
        }
        reference.in_parameters = to_parameters;
        m_references[kept++] = reference;
    }
    m_references.resize(kept);
    return info;
}

ScopeInfo* Parser::Impl::make_scope_info(Scope& scope_to_describe)
{
    FunctionContext& fn = function();
    ScopeInfo* info = m_program->make_scope(scope_to_describe.kind, scope_to_describe.start);
    info->function = fn.node;
    m_infos.push_back(info);
    scope_to_describe.info = info;
    return info;
}

void Parser::Impl::declare_binding(JsString* name, BindingKind kind)
{
    Scope& s = scope();
    if (!s.info)
        make_scope_info(s);
    m_declared.emplace_back(name, kind);
}

// A reference waits in the innermost open scope, tagged when that is a
// parameter list, since the parameters may be a scope apart from the body.
void Parser::Impl::add_reference(Expression* node, JsString* name, BindingKind implicit)
{
    PendingReference reference;
    reference.node = node;
    reference.name = name;
    reference.implicit = implicit;
    reference.in_parameters = at_parameter_level();
    m_references.push_back(reference);
    if (node && m_options.record_references)
        function().own_references.push_back(node);
}

bool Parser::Impl::at_parameter_level() const
{
    FunctionContext const& fn = function();
    return fn.in_parameters && fn.scopes.size() == 1;
}

// Resolves a reference against one scope's bindings: a name by name, an
// implicit use by its kind. A use from an inner function, or one that
// passed a with (and so will look the name up by name at run time), makes
// the binding captured.
bool Parser::Impl::bind(ScopeInfo& info, PendingReference const& reference, BindingIndex const* by_name)
{
    std::size_t index = 0;
    std::size_t const count = info.bindings.size();
    if (reference.name && by_name) {
        std::uint32_t const* found = by_name->find(reference.name);
        index = found ? *found : count;
    } else if (reference.name) {
        while (index < count && info.bindings[index].name != reference.name)
            ++index;
    } else {
        while (index < count && (info.bindings[index].name || info.bindings[index].kind != reference.implicit))
            ++index;
    }
    if (index == count)
        return false;
    ScopeInfo::Binding& binding = info.bindings[index];
    if (reference.from_inner_function || reference.through_with)
        binding.captured = true;
    if (reference.node)
        m_bound.push_back(BoundReference { reference.node, reference.from, &info, static_cast<std::uint32_t>(index), reference.through_with });
    return true;
}

std::unordered_set<JsString*> const* Parser::Impl::lexicals_of(int scope_id) const
{
    FunctionContext const& fn = function();
    for (auto const& open : fn.scopes) {
        if (open->id == scope_id)
            return &open->lexical_names;
    }
    auto const retired = fn.retired_lexicals.find(scope_id);
    return retired == fn.retired_lexicals.end() ? nullptr : &retired->second;
}

namespace {

template<typename Node>
void resolve_as(Node& node, Resolution resolution, std::uint32_t hops, std::uint32_t slot, ScopeInfo const* scope)
{
    node.resolution = resolution;
    node.hops = static_cast<std::uint16_t>(hops);
    node.slot = slot;
    node.scope = scope;
}

void set_resolution(Expression& node, Resolution resolution, std::uint32_t hops, std::uint32_t slot, ScopeInfo const* scope)
{
    switch (node.type) {
    case NodeType::Identifier:
        resolve_as(static_cast<Identifier&>(node), resolution, hops, slot, scope);
        break;
    case NodeType::ThisExpression:
        resolve_as(static_cast<ThisExpression&>(node), resolution, hops, slot, scope);
        break;
    case NodeType::NewTargetExpression:
        resolve_as(static_cast<NewTargetExpression&>(node), resolution, hops, slot, scope);
        break;
    case NodeType::SuperMember:
        resolve_as(static_cast<SuperMember&>(node), resolution, hops, slot, scope);
        break;
    default:
        break;
    }
}

void settle_reference(BoundReference const&, bool eval_code);
void resolve_unbound(PendingReference const&, bool eval_code);

}

// Closes the function: settles the Annex B block-function hoisting,
// records the function scope's bindings — parameters, the implicit
// bindings, vars, hoisted functions, top-level lexicals, with the last
// three in a FunctionBody scope of their own when the parameters have
// expressions — resolves what reached its top level, settles the
// function's captures, slots and references, and hands every reference it
// could not resolve to the enclosing function as coming from inside one.
bool Parser::Impl::pop_function()
{
    FunctionContext& fn = function();
    for (AnnexBCandidate const& candidate : fn.annex_b) {
        bool clashes = false;
        for (int const id : candidate.enclosing_scopes) {
            std::unordered_set<JsString*> const* names = lexicals_of(id);
            if (names && names->contains(candidate.name)) {
                clashes = true;
                break;
            }
        }
        if (clashes || fn.parameter_names.contains(candidate.name))
            continue;
        candidate.declaration->annex_b_hoisted = true;
        if (fn.var_set.insert(candidate.name).second)
            fn.declarations->vars.push_back(candidate.name);
    }

    FunctionNode* const node = fn.node;
    Scope& top = *fn.scopes.front();
    ScopeInfo* const function_scope = fn.info;
    ScopeInfo* body_scope = function_scope;
    bool const split = node && node->has_parameter_expressions;
    if (split) {
        body_scope = m_program->make_scope(ScopeInfo::Kind::FunctionBody, function_scope->start);
        body_scope->function = node;
        body_scope->parent = function_scope;
        m_infos.push_back(body_scope);
    }
    function_scope->eval_reaches = top.eval_reaches;
    body_scope->eval_reaches = top.eval_reaches;
    // Everything above the top scope's starts is the function's own now:
    // its top-level declarations, what reached its top level unresolved,
    // and the ScopeInfos opened directly in it.
    std::size_t const declared_start = top.declared_start;
    std::size_t const references_start = top.references_start;
    std::size_t const children_start = top.children_start;
    auto const add = [](ScopeInfo* info, JsString* name, BindingKind kind) {
        info->bindings.push_back(ScopeInfo::Binding { name, kind, false, 0 });
    };
    // `this`, `new.target` and the home object are bindings of the nearest
    // non-arrow function when something uses them (a direct eval here or in
    // an arrow inside might; one behind an inner non-arrow function sees
    // that function's own); `arguments` when the object is made and can be
    // named (§10.2.11 steps 15-22).
    bool uses_this = false;
    bool uses_new_target = false;
    bool uses_home_object = false;
    bool makes_arguments = false;
    JsString* const arguments = m_heap.atoms().arguments;
    if (node && !node->is_arrow) {
        uses_this = fn.eval_sees_this;
        uses_new_target = fn.eval_sees_this;
        uses_home_object = fn.eval_sees_this && node->is_method;
        for (std::size_t i = references_start; i < m_references.size(); ++i) {
            PendingReference const& reference = m_references[i];
            if (reference.name)
                continue;
            uses_this |= reference.implicit == BindingKind::This;
            uses_new_target |= reference.implicit == BindingKind::NewTarget;
            uses_home_object |= reference.implicit == BindingKind::HomeObject;
        }
        if (node->uses_arguments || fn.eval_sees_this) {
            bool shadowed = fn.parameter_names.contains(arguments);
            if (!split) {
                for (FunctionDeclaration const* declaration : fn.declarations->functions)
                    shadowed |= declaration->function->name == arguments;
                for (std::size_t i = declared_start; i < m_declared.size(); ++i)
                    shadowed |= m_declared[i].second != BindingKind::Function && m_declared[i].first == arguments;
            }
            makes_arguments = !shadowed;
        }
    }
    // Each scope's bindings are sized once: they go into the Program's arena.
    std::size_t const own_count = (m_parameters.size() - fn.parameters_start) + (uses_this ? 1 : 0) + (uses_new_target ? 1 : 0)
        + (uses_home_object ? 1 : 0) + (makes_arguments ? 1 : 0);
    std::size_t const body_count = fn.declarations->vars.size() + fn.declarations->functions.size() + (m_declared.size() - declared_start);
    function_scope->bindings.reserve(own_count + (split ? 0 : body_count));
    if (split)
        body_scope->bindings.reserve(body_count);

    BindingNames function_names;
    BindingNames body_names_if_split;
    BindingNames& body_names = split ? body_names_if_split : function_names;
    for (std::size_t i = fn.parameters_start; i < m_parameters.size(); ++i) {
        function_names.insert(m_parameters[i]);
        add(function_scope, m_parameters[i], BindingKind::Parameter);
    }
    m_parameters.resize(fn.parameters_start);
    if (uses_this)
        add(function_scope, nullptr, BindingKind::This);
    if (uses_new_target)
        add(function_scope, nullptr, BindingKind::NewTarget);
    if (uses_home_object)
        add(function_scope, nullptr, BindingKind::HomeObject);
    if (makes_arguments) {
        function_names.insert(arguments);
        add(function_scope, arguments, BindingKind::Arguments);
    }
    // A name both a var and a hoisted function is one binding, listed with
    // the functions; without a split, a var or function named like a
    // parameter (or `arguments`) is that binding.
    BindingNames hoisted;
    auto const name_of = [this](FunctionDeclaration const* declaration) {
        return declaration->function->name ? declaration->function->name : atom(u"*default*");
    };
    for (FunctionDeclaration const* declaration : fn.declarations->functions)
        hoisted.insert(name_of(declaration));
    for (JsString* name : fn.declarations->vars) {
        if (!hoisted.contains(name) && body_names.insert(name))
            add(body_scope, name, BindingKind::Var);
    }
    for (FunctionDeclaration const* declaration : fn.declarations->functions) {
        JsString* const name = name_of(declaration);
        if (body_names.insert(name))
            add(body_scope, name, BindingKind::Function);
    }
    for (std::size_t i = declared_start; i < m_declared.size(); ++i) {
        auto const [name, kind] = m_declared[i];
        if (kind != BindingKind::Function && body_names.insert(name))
            add(body_scope, name, kind);
    }
    m_declared.resize(declared_start);

    for (std::size_t i = children_start; i < m_children.size(); ++i)
        m_children[i].info->parent = m_children[i].in_parameters ? function_scope : body_scope;
    m_children.resize(children_start);

    // The body's references look in the body, then (when split) in the
    // parameters; the parameter list's in the parameters alone. What stays
    // unresolved is compacted in place for the enclosing function.
    std::size_t kept = references_start;
    {
        std::size_t const count = m_references.size() - references_start;
        std::optional<BindingIndex> const body_index = index_bindings(*body_scope, count);
        std::optional<BindingIndex> const function_index = split ? index_bindings(*function_scope, count) : std::nullopt;
        BindingIndex const* const body_lookup = body_index ? &*body_index : nullptr;
        BindingIndex const* const function_lookup = split ? (function_index ? &*function_index : nullptr) : body_lookup;
        bool const leaves_dynamic = fn.has_direct_eval || fn.contains_with || function_scope->dynamic || body_scope->dynamic;
        for (std::size_t i = references_start; i < m_references.size(); ++i) {
            PendingReference reference = m_references[i];
            if (reference.in_parameters) {
                if (!reference.from)
                    reference.from = function_scope;
                if (bind(*function_scope, reference, function_lookup))
                    continue;
            } else {
                if (!reference.from)
                    reference.from = body_scope;
                if (bind(*body_scope, reference, body_lookup))
                    continue;
                if (split && bind(*function_scope, reference, function_lookup))
                    continue;
            }
            reference.through_dynamic |= leaves_dynamic;
            m_references[kept++] = reference;
        }
    }
    settle_function(fn);
    if (m_options.record_references)
        function_scope->references = std::move(fn.own_references);
    bool const fn_dynamic = fn.has_direct_eval || fn.contains_with;
    if (node) {
        node->scope = function_scope;
        node->body_scope = body_scope;
        node->dynamic = fn_dynamic;
    }

    m_functions.pop_back();
    if (m_functions.empty() && m_lazy_root) {
        // A lazy body's second parse: what it leaves unresolved is found in
        // the scopes around it, which are settled.
        for (std::size_t i = references_start; i < kept; ++i) {
            if (m_references[i].node)
                resolve_outside(m_references[i], function_scope->parent);
        }
        m_references.resize(references_start);
        return true;
    }
    if (m_functions.empty()) {
        // What reached the program unresolved is a global name.
        m_program->scope = function_scope;
        m_program->dynamic = fn_dynamic;
        for (std::size_t i = references_start; i < kept; ++i) {
            if (m_references[i].node)
                resolve_unbound(m_references[i], m_options.eval);
        }
        m_references.resize(references_start);
        return true;
    }
    bool const to_parameters = at_parameter_level();
    m_children.push_back(PendingChild { function_scope, to_parameters });
    for (std::size_t i = references_start; i < kept; ++i) {
        m_references[i].from_inner_function = true;
        m_references[i].in_parameters = to_parameters;
    }
    m_references.resize(kept);
    return true;
}

// The per-function pass, once every reference into this function's scopes
// is known: a direct eval or a with written here, or program code, makes
// every scope dynamic and captures every binding, a direct eval in a function
// inside captures the bindings of the scopes around it, a mapped arguments
// object captures the parameters it aliases; each scope materializes when
// it is dynamic or has a captured binding; captured bindings take
// environment slots per scope in declaration order and the others
// registers numbered across the function; then each reference found here
// becomes Dynamic, Local or Scoped, its hops counting the materialized
// scopes from where it stands out to (not including) the declaring one.
void Parser::Impl::settle_function(FunctionContext& fn)
{
    FunctionNode* const node = fn.node;
    bool const capture_all = fn.has_direct_eval || fn.contains_with;
    // A module's own code is resolved as a function's is: its environment
    // is made once, when the module is linked, with every top-level binding
    // at the place given here (all of them captured: the namespace object
    // and other modules' imports read them there by name), and nothing can
    // add a name to it afterwards, since module code is strict. Its blocks
    // and class scopes then keep registers and slots like a function's.
    bool const module_code = node == nullptr && m_options.module && !m_options.eval && !capture_all;
    bool const mapped_arguments = node && !node->is_strict && node->has_simple_parameter_list
        && std::any_of(fn.info->bindings.begin(), fn.info->bindings.end(),
            [](ScopeInfo::Binding const& binding) { return binding.kind == BindingKind::Arguments; });
    // In source order, stable (an insertion sort: the scopes come nearly
    // sorted, and a function has few).
    auto const infos_begin = m_infos.begin() + static_cast<std::ptrdiff_t>(fn.infos_start);
    for (auto it = infos_begin; it != m_infos.end(); ++it) {
        for (auto back = it; back != infos_begin && (*(back - 1))->start > (*back)->start; --back)
            std::iter_swap(back - 1, back);
    }
    std::uint32_t registers = 0;
    for (auto it = infos_begin; it != m_infos.end(); ++it) {
        ScopeInfo* const info = *it;
        // A function with a direct eval or a with keeps its prologue by
        // name and looks every name up by name, and so does a script's or
        // an eval's own code, whose environments are made by name: nothing
        // resolves into or through their scopes.
        info->dynamic = capture_all || (node == nullptr && !module_code) || info->kind == ScopeInfo::Kind::With;
        bool const module_top = module_code && info == fn.info;
        std::uint32_t environment = 0;
        for (ScopeInfo::Binding& binding : info->bindings) {
            if (capture_all || info->dynamic || info->eval_reaches || module_top
                || (mapped_arguments && info == fn.info && binding.kind == BindingKind::Parameter))
                binding.captured = true;
            binding.slot = binding.captured ? environment++ : registers++;
        }
        info->environment_size = environment;
        info->materializes = info->dynamic || module_top || environment > 0;
    }
    if (node) {
        node->register_count = registers;
        node->scopes.assign(infos_begin, m_infos.end());
    } else {
        m_program->register_count = registers;
        m_program->resolved = module_code;
        if (module_code)
            m_program->frame_scopes.assign(infos_begin, m_infos.end());
    }
    m_infos.resize(fn.infos_start);
    for (std::size_t i = fn.bound_start; i < m_bound.size(); ++i)
        settle_reference(m_bound[i], m_options.eval);
    m_bound.resize(fn.bound_start);
}

namespace {

// A reference whose binding was found, once the declaring function's
// captures are known: Dynamic through a with or into a dynamic scope,
// Local in a register, Scoped in an environment so many materialized
// scopes out.
void settle_reference(BoundReference const& reference, bool eval_code)
{
    ScopeInfo::Binding const& binding = reference.declaring->bindings[reference.index];
    if (reference.through_with || reference.declaring->dynamic) {
        set_resolution(*reference.node, Resolution::Dynamic, 0, 0, reference.declaring);
        // A script's own global declaration, reached through no with and
        // no scope a direct eval adds to, is the global environment's.
        if (!reference.through_with && reference.declaring->kind == ScopeInfo::Kind::Program && !eval_code
            && reference.node->type == NodeType::Identifier) {
            bool passes_dynamic = false;
            for (ScopeInfo const* walk = reference.from; walk != nullptr && walk != reference.declaring; walk = walk->parent)
                passes_dynamic |= walk->dynamic;
            if (!passes_dynamic)
                static_cast<Identifier*>(reference.node)->global = true;
        }
        return;
    }
    if (!binding.captured) {
        set_resolution(*reference.node, Resolution::Local, 0, binding.slot, reference.declaring);
        return;
    }
    // Passing a dynamic scope on the way (an inner function's, with a
    // direct eval of its own) means the name may be found there first.
    std::uint32_t hops = 0;
    bool passes_dynamic = false;
    ScopeInfo const* walk = reference.from;
    while (walk && walk != reference.declaring) {
        if (walk->materializes)
            ++hops;
        passes_dynamic |= walk->dynamic;
        walk = walk->parent;
    }
    if (!walk || passes_dynamic || hops > 0xFFFF)
        set_resolution(*reference.node, Resolution::Dynamic, 0, 0, reference.declaring);
    else
        set_resolution(*reference.node, Resolution::Scoped, hops, binding.slot, reference.declaring);
}

// A name no scope declared: the global environment's, unless eval code
// (whose names may be its caller's) or a with or a direct eval on the way
// may hold it first.
void resolve_unbound(PendingReference const& reference, bool eval_code)
{
    set_resolution(*reference.node, Resolution::Dynamic, 0, 0, nullptr);
    if (reference.node->type == NodeType::Identifier && !eval_code && !reference.through_with && !reference.through_dynamic)
        static_cast<Identifier*>(reference.node)->global = true;
}

}

// A free name of a lazy body's second parse, resolved as the first parse
// resolved it when the scopes around closed one by one — those scopes are
// settled now, so the same walk is made over them: outward from the scope
// the function stands in, the first that binds the name (or, for an
// implicit use, has the kind) declares it, and leaving a function with a
// direct eval or a with of its own — or the program, with one at its top
// level — makes the reference one through a dynamic scope. A with passed on
// the way needs no mark of its own here: its function is such a function,
// and its scope, settled, is dynamic for settle_reference's walk. The first
// parse made the binding captured, since the reference came from an inner
// function; a binding found uncaptured means the two parses disagree, which
// is the engine's fault.
void Parser::Impl::resolve_outside(PendingReference const& pending, ScopeInfo* enclosing)
{
    PendingReference reference = pending;
    for (ScopeInfo* scope = enclosing; scope != nullptr; scope = scope->parent) {
        std::size_t const count = scope->bindings.size();
        std::size_t index = count;
        if (reference.name && count > 16) {
            auto [names, made] = m_program->binding_indexes.try_emplace(scope);
            if (made) {
                for (std::size_t i = 0; i < count; ++i) {
                    if (scope->bindings[i].name)
                        names->second.try_emplace(scope->bindings[i].name, static_cast<std::uint32_t>(i));
                }
            }
            auto const found = names->second.find(reference.name);
            if (found != names->second.end())
                index = found->second;
        } else if (reference.name) {
            index = 0;
            while (index < count && scope->bindings[index].name != reference.name)
                ++index;
        } else {
            index = 0;
            while (index < count && (scope->bindings[index].name || scope->bindings[index].kind != reference.implicit))
                ++index;
        }
        if (index < count) {
            if (!scope->bindings[index].captured) {
                fail(reference.node->position, "internal error: a lazily parsed function's free name found a binding the first parse did not capture");
                return;
            }
            settle_reference(BoundReference { reference.node, reference.from, scope, static_cast<std::uint32_t>(index), reference.through_with }, false);
            return;
        }
        bool const leaves_function = scope->kind == ScopeInfo::Kind::Function && scope->function != nullptr;
        bool const leaves_program = scope->kind == ScopeInfo::Kind::Program || scope->kind == ScopeInfo::Kind::Module;
        if ((leaves_function && scope->function->dynamic) || (leaves_program && m_program->dynamic))
            reference.through_dynamic = true;
    }
    resolve_unbound(reference, false);
}

// VarDeclaredNames: the name is checked against the lexical names of
// every open scope of this function (§14.2.1, §15.2.1, §16.1.1) and
// recorded on each so a later lexical declaration finds it.
bool Parser::Impl::declare_var(JsString* name, SourcePosition position)
{
    FunctionContext& fn = function();
    for (auto it = fn.scopes.rbegin(); it != fn.scopes.rend(); ++it) {
        Scope& s = **it;
        if (!s.is_catch_parameter && s.lexical_names.contains(name))
            return fail(position, "Identifier '" + utf8_from_utf16(name->view()) + "' has already been declared");
        s.var_names.insert(name);
    }
    // A var of a parameter's name is listed too: it is the parameter's
    // binding unless the parameters have a scope of their own (§10.2.11
    // step 28), where it starts as a copy.
    if (fn.var_set.insert(name).second)
        fn.declarations->vars.push_back(name);
    return true;
}

bool Parser::Impl::declare_lexical(JsString* name, bool is_const, SourcePosition position)
{
    FunctionContext& fn = function();
    Scope& s = scope();
    std::string const text = utf8_from_utf16(name->view());
    if (name->view() == u"let")
        return fail(position, "let is disallowed as a lexically bound name");
    if (s.lexical_names.contains(name) || s.var_names.contains(name))
        return fail(position, "Identifier '" + text + "' has already been declared");
    if (s.is_function_top && fn.parameter_names.contains(name))
        return fail(position, "Identifier '" + text + "' has already been declared");
    if (s.is_catch_body && fn.scopes.size() >= 2 && fn.scopes[fn.scopes.size() - 2]->lexical_names.contains(name))
        return fail(position, "Identifier '" + text + "' has already been declared");
    s.lexical_names.insert(name);
    if (s.declarations)
        s.declarations->lexicals.emplace_back(name, is_const);
    declare_binding(name, is_const ? BindingKind::Const : BindingKind::Let);
    return true;
}

// A function declaration: var-like at a function's top level (§15.2.1),
// lexical in a block (§14.2.1), where sloppy code may also repeat it
// (B.3.2.4) and hoists it as a var (B.3.2.1).
bool Parser::Impl::declare_function(FunctionDeclaration* declaration, SourcePosition position)
{
    FunctionContext& fn = function();
    Scope& s = scope();
    // An anonymous `export default function` binds `*default*` (§16.2.3.2).
    JsString* name = declaration->function->name ? declaration->function->name : atom(u"*default*");
    std::string const text = utf8_from_utf16(name->view());
    // At a module's top level a function declaration is lexical
    // (§16.2.1.3 LexicallyDeclaredNames), so it takes the block rule below.
    if (s.is_function_top && !s.is_module_top) {
        if (s.lexical_names.contains(name))
            return fail(position, "Identifier '" + text + "' has already been declared");
        s.var_names.insert(name);
        fn.declarations->functions.push_back(declaration);
        return true;
    }
    if (s.lexical_names.contains(name)) {
        bool const sloppy_duplicate = !fn.is_strict && s.function_names.contains(name);
        if (!sloppy_duplicate)
            return fail(position, "Identifier '" + text + "' has already been declared");
    }
    if (s.var_names.contains(name))
        return fail(position, "Identifier '" + text + "' has already been declared");
    if (s.is_catch_body && fn.scopes.size() >= 2 && fn.scopes[fn.scopes.size() - 2]->lexical_names.contains(name))
        return fail(position, "Identifier '" + text + "' has already been declared");
    s.lexical_names.insert(name);
    s.function_names.insert(name);
    if (s.declarations)
        s.declarations->functions.push_back(declaration);
    declare_binding(name, BindingKind::Function);
    if (!fn.is_strict) {
        AnnexBCandidate candidate;
        candidate.name = name;
        candidate.declaration = declaration;
        // A catch parameter is no obstacle: B.3.4 lets a var redeclare it.
        for (std::size_t i = 0; i + 1 < fn.scopes.size(); ++i) {
            if (!fn.scopes[i]->is_catch_parameter)
                candidate.enclosing_scopes.push_back(fn.scopes[i]->id);
        }
        fn.annex_b.push_back(std::move(candidate));
    }
    return true;
}

// An import binding (§16.2.1.3: among the LexicallyDeclaredNames of the
// module) goes into the module scope's lexical names, so a later var,
// function, class or second import of the name is the early error, and
// into no Declarations list: instantiation makes it from import_entries.
bool Parser::Impl::declare_module_binding(JsString* name, SourcePosition position)
{
    Scope& s = scope();
    if (s.lexical_names.contains(name) || s.var_names.contains(name))
        return fail(position, "Identifier '" + utf8_from_utf16(name->view()) + "' has already been declared");
    s.lexical_names.insert(name);
    declare_binding(name, BindingKind::Import);
    return true;
}

// ExportedNames must not repeat (§16.2.1.1).
bool Parser::Impl::add_export_name(JsString* name, SourcePosition position)
{
    if (!m_export_names.insert(name).second)
        return fail(position, "Duplicate export of '" + utf8_from_utf16(name->view()) + "'");
    return true;
}

// ModuleRequests (§16.2.1.3): the specifier with its attributes, once.
void Parser::Impl::request_module(JsString* specifier, std::vector<ImportAttribute> const& attributes)
{
    auto const same_attributes = [&](std::vector<ImportAttribute> const& other) {
        if (other.size() != attributes.size())
            return false;
        // The keys are unique within a clause, so a set comparison is a
        // search per entry.
        for (ImportAttribute const& attribute : attributes) {
            auto const match = std::find_if(other.begin(), other.end(), [&](ImportAttribute const& candidate) {
                return candidate.key == attribute.key && candidate.value == attribute.value;
            });
            if (match == other.end())
                return false;
        }
        return true;
    };
    for (ModuleRequest const& request : m_program->requested_modules) {
        if (request.specifier == specifier && same_attributes(request.attributes))
            return;
    }
    m_program->requested_modules.push_back(ModuleRequest { specifier, attributes });
}

// The module's end (§16.2.1.6.1 ParseModule steps 8–10): every locally
// exported name must be declared — a var, a lexical, a function, a class
// or an import (§16.2.1.1) — and the export entries sort into the three
// tables: an export of an imported binding is an indirect export of the
// other module's name, or of its namespace.
bool Parser::Impl::finish_module()
{
    Scope const& top = *function().scopes.front();
    JsString* const star = atom(u"*");
    for (PendingExport const& pending : m_export_entries) {
        ExportEntryRecord const& entry = pending.entry;
        if (entry.module_request) {
            if (entry.import_name == star && !entry.export_name)
                m_program->star_export_entries.push_back(entry);
            else
                m_program->indirect_export_entries.push_back(entry);
            continue;
        }
        if (!top.lexical_names.contains(entry.local_name) && !top.var_names.contains(entry.local_name))
            return fail(pending.position, "Export '" + utf8_from_utf16(entry.local_name->view()) + "' is not defined in module");
        // An export of an imported binding is an indirect export of the
        // other module's name — of its whole namespace when the import was
        // `* as` (ParseModule step 10.a.ii, ES2025: so that `export * as
        // ns from 'm'` and `import * as ns from 'm'; export { ns }` are one
        // unambiguous export).
        auto const imported = std::find_if(m_program->import_entries.begin(), m_program->import_entries.end(),
            [&](ImportEntryRecord const& record) { return record.local_name == entry.local_name; });
        if (imported != m_program->import_entries.end()) {
            m_program->indirect_export_entries.push_back(
                ExportEntryRecord { entry.export_name, imported->module_request, imported->import_name, nullptr });
        } else {
            m_program->local_export_entries.push_back(entry);
        }
    }
    return true;
}

// `this` and `arguments` belong to the nearest non-arrow function; the
// arrows between are marked too, since they must carry them through.
void Parser::Impl::note_this()
{
    for (auto it = m_functions.rbegin(); it != m_functions.rend(); ++it) {
        FunctionContext& fn = **it;
        if (!fn.node)
            return;
        fn.node->uses_this = true;
        if (!fn.is_arrow)
            return;
    }
}

// `arguments` in a class field initializer or static block — directly or
// through arrows — is an early error (§15.7.1); a nested function of
// its own is fine.
bool Parser::Impl::note_arguments()
{
    for (auto it = m_functions.rbegin(); it != m_functions.rend(); ++it) {
        FunctionContext& fn = **it;
        // Eval code inside an initializer inherits the rule (its program
        // context carries the flag).
        if (!fn.is_arrow && (fn.in_field_initializer || fn.in_static_block))
            return fail(m_current.position, "'arguments' is not allowed in class field initializer or static initialization block");
        if (!fn.node)
            return true;
        fn.node->uses_arguments = true;
        if (!fn.is_arrow)
            return true;
    }
    return true;
}

// A direct eval can name a binding of every enclosing scope, so none of
// them may be optimised away, and the machine keeps every function around
// it whole. Only the function it is written in can gain a var from it,
// and only that function, or the nearest non-arrow one outside an arrow,
// lends it this, new.target, the home object and arguments.
void Parser::Impl::note_direct_eval()
{
    for (auto const& fn : m_functions) {
        if (fn->node)
            fn->node->has_direct_eval = true;
        for (auto const& open : fn->scopes)
            open->eval_reaches = true;
    }
    function().has_direct_eval = true;
    for (auto it = m_functions.rbegin(); it != m_functions.rend(); ++it) {
        (*it)->eval_sees_this = true;
        if (!(*it)->is_arrow)
            break;
    }
}

// BindingIdentifier (§13.1.1): a reserved word spelled with escapes is
// never an identifier; in strict code the strict reserved words and
// eval/arguments cannot be bound.
bool Parser::Impl::check_binding_identifier(Token const& token, bool strict)
{
    return check_binding_identifier(token, strict, function().in_generator, function().in_async || function().await_reserved);
}

bool Parser::Impl::check_binding_identifier(Token const& token, bool strict, bool yield_reserved, bool await_reserved)
{
    if (token.type != TokenType::Identifier)
        return fail(token.position, describe_token(token));
    if (token.has_escape && Lexer::keyword_for(token.value))
        return fail(token.position, "Keyword must not contain escaped characters");
    if (strict) {
        if (is_strict_reserved_word(token.value))
            return fail(token.position, "Unexpected strict mode reserved word");
        if (is_eval_or_arguments(token.value))
            return fail(token.position, "Unexpected eval or arguments in strict mode");
    }
    // `yield` binds nothing in a generator (§13.1.1: BindingIdentifier with
    // [Yield]); `await` binds nothing in async code, nor directly inside a
    // class static block (§15.7.1), nor anywhere in module code (§13.1.1:
    // the goal symbol is Module).
    if (token.value == u"yield" && yield_reserved)
        return fail(token.position, "Unexpected identifier 'yield'");
    if (token.value == u"await" && (await_reserved || m_options.module))
        return fail(token.position, "Unexpected reserved word");
    return true;
}

// IdentifierReference / LabelIdentifier (§13.1.1): the same two words are
// no names either where they are reserved.
bool Parser::Impl::check_reserved_reference(Token const& token)
{
    if (token.value == u"yield" && function().in_generator)
        return fail(token.position, "Unexpected identifier 'yield'");
    if (token.value == u"await" && (function().in_async || function().await_reserved || m_options.module))
        return fail(token.position, "Unexpected reserved word");
    return true;
}

// AssignmentTargetType must be simple (§13.15.1, §13.4.1): an identifier
// (not eval/arguments in strict code) or a property access that is not
// part of an optional chain.
bool Parser::Impl::check_simple_target(Expression const* target, SourcePosition position, std::string_view what)
{
    if (target->type == NodeType::SuperMember)
        return true;
    if (target->type == NodeType::Identifier) {
        if (is_strict() && is_eval_or_arguments(static_cast<Identifier const*>(target)->name->view()))
            return fail(position, "Unexpected eval or arguments in strict mode");
        return true;
    }
    if (target->type == NodeType::MemberExpression) {
        Expression const* link = target;
        while (link) {
            if (link->type == NodeType::MemberExpression) {
                auto const* member = static_cast<MemberExpression const*>(link);
                if (member->optional)
                    break;
                link = member->object;
            } else if (link->type == NodeType::CallExpression) {
                auto const* call = static_cast<CallExpression const*>(link);
                if (call->optional)
                    break;
                link = call->callee;
            } else {
                return true;
            }
        }
    }
    return fail(position, "Invalid left-hand side " + std::string(what));
}

// ---- expressions ------------------------------------------------------------

// Where an operator is wanted, a `/` the lexer read as a regular
// expression (or choked on as one) is division.
void Parser::Impl::relex_as_division()
{
    if (!m_current_regex_allowed)
        return;
    std::u16string const& source = m_program->source;
    if (m_current.position.offset < source.size() && source[m_current.position.offset] == u'/')
        relex(false);
}

// Expression (§13.16): a comma-separated sequence.
Expression* Parser::Impl::parse_expression(bool allow_in, bool cover)
{
    SourcePosition const start = m_current.position;
    std::size_t const cover_mark = m_cover_errors.size();
    Expression* first = parse_assignment(allow_in, cover);
    if (!first)
        return nullptr;
    if (!m_current.is(Punctuator::Comma))
        return first;
    // A sequence is never a pattern: whatever the first item deferred is
    // an error now.
    if (!check_cover(cover_mark))
        return nullptr;
    auto* sequence = make<SequenceExpression>(start);
    sequence->expressions.push_back(first);
    while (m_current.is(Punctuator::Comma)) {
        advance();
        Expression* next = parse_assignment(allow_in);
        if (!next)
            return nullptr;
        sequence->expressions.push_back(next);
    }
    return finish(sequence);
}

// Reports the first cover-grammar error deferred since `mark`, if any.
bool Parser::Impl::check_cover(std::size_t mark)
{
    if (m_cover_errors.size() <= mark)
        return true;
    CoverError const error = m_cover_errors[mark];
    m_cover_errors.resize(mark);
    return fail(error.position, error.message);
}

// AssignmentExpression (§13.15), which is also where an arrow function
// starts (§15.3): `x =>` and `( … ) =>` are recognised by looking ahead.
// An array or object literal followed by `=` was an assignment pattern
// all along (§13.15.5) and is converted; the cover grammar's deferred
// errors are dropped with it, or reported when no `=` comes.
Expression* Parser::Impl::parse_assignment(bool allow_in, bool cover)
{
    if (!enter())
        return nullptr;
    std::size_t const cover_mark = m_cover_errors.size();
    Expression* result = nullptr;
    bool arrow = false;
    if (m_current.type == TokenType::Identifier && !m_current.has_escape) {
        if (m_current.value == u"yield" && function().in_generator) {
            result = parse_yield(allow_in);
            leave();
            return result;
        }
        if (m_current.value == u"async") {
            // `async x => …` and `async (…) => …` (§15.9), each with no line
            // terminator after `async`. `async function …` is a
            // PrimaryExpression (§15.8) that parse_primary takes, so it can
            // carry a call or member tail; anything else leaves `async` an
            // ordinary name — `async(x)` is a call.
            SourcePosition const async_start = m_current.position;
            Snapshot const saved = snapshot();
            advance();
            bool const same_line = !m_current.newline_before;
            bool async_arrow = false;
            if (same_line && m_current.type == TokenType::Identifier) {
                Token const after = peek();
                async_arrow = after.is(Punctuator::Arrow) && !after.newline_before;
            } else if (same_line && m_current.is(Punctuator::LeftParen)) {
                async_arrow = looks_like_arrow_head();
            }
            if (async_arrow) {
                result = parse_arrow(allow_in, async_start);
                leave();
                return result;
            }
            rewind(saved);
        }
        Token const next = peek();
        arrow = next.is(Punctuator::Arrow) && !next.newline_before;
    } else if (m_current.is(Punctuator::LeftParen)) {
        arrow = looks_like_arrow_head();
    }
    if (arrow) {
        result = parse_arrow(allow_in);
        leave();
        return result;
    }

    SourcePosition const start = m_current.position;
    Expression* left = parse_conditional(allow_in);
    if (!left) {
        leave();
        return nullptr;
    }
    relex_as_division();
    std::optional<AssignmentOp> const op = assignment_operator_for(m_current);
    if (!op) {
        leave();
        if (!cover && !check_cover(cover_mark))
            return nullptr;
        return left;
    }
    if ((left->type == NodeType::ArrayLiteral || left->type == NodeType::ObjectLiteral) && !left->parenthesized) {
        // The literal was the cover of an assignment pattern (§13.15.5);
        // only a plain `=` may follow one.
        if (*op != AssignmentOp::Assign) {
            leave();
            fail(start, "Invalid left-hand side in assignment");
            return nullptr;
        }
        left = to_assignment_pattern(left);
        if (!left) {
            leave();
            return nullptr;
        }
        m_cover_errors.resize(cover_mark);
    } else if (!check_simple_target(left, start, "in assignment")) {
        leave();
        return nullptr;
    }
    advance();
    Expression* value = parse_assignment(allow_in);
    if (value) {
        auto* assignment = make<AssignmentExpression>(start);
        assignment->op = *op;
        assignment->target = left;
        assignment->value = value;
        result = finish(assignment);
    }
    leave();
    if (result && !cover && !check_cover(cover_mark))
        return nullptr;
    return result;
}

// YieldExpression (§15.5): `yield`, `yield AssignmentExpression` or
// `yield* AssignmentExpression`, inside a generator body only — the
// caller has checked — and never among its parameters. An operand follows
// unless the next token cannot begin an expression or sits on a new line
// (yield [no LineTerminator here] …).
Expression* Parser::Impl::parse_yield(bool allow_in)
{
    SourcePosition const start = m_current.position;
    if (function().in_parameters) {
        fail(start, "Yield expression not allowed in formal parameter");
        return nullptr;
    }
    advance(); // yield
    auto* yield = make<YieldExpression>(start);
    if (!m_current.newline_before) {
        if (m_current.is(Punctuator::Star)) {
            advance();
            yield->delegate = true;
            yield->argument = parse_assignment(allow_in);
            if (!yield->argument)
                return nullptr;
        } else if (expression_follows_yield()) {
            yield->argument = parse_assignment(allow_in);
            if (!yield->argument)
                return nullptr;
        }
    }
    return finish(yield);
}

bool Parser::Impl::expression_follows_yield() const
{
    Token const& token = m_current;
    if (token.type == TokenType::EndOfInput || token.is(Keyword::In))
        return false;
    return !(token.is(Punctuator::RightParen) || token.is(Punctuator::RightBracket) || token.is(Punctuator::RightBrace)
        || token.is(Punctuator::Comma) || token.is(Punctuator::Semicolon) || token.is(Punctuator::Colon)
        || token.is(Punctuator::Question) || token.is(Punctuator::Arrow));
}

// ConditionalExpression (§13.14). The middle operand always admits `in`.
Expression* Parser::Impl::parse_conditional(bool allow_in)
{
    SourcePosition const start = m_current.position;
    Expression* test = parse_binary(1, allow_in);
    if (!test)
        return nullptr;
    if (!m_current.is(Punctuator::Question))
        return test;
    advance();
    Expression* consequent = parse_assignment(true);
    if (!consequent)
        return nullptr;
    if (!expect(Punctuator::Colon))
        return nullptr;
    Expression* alternate = parse_assignment(allow_in);
    if (!alternate)
        return nullptr;
    auto* conditional = make<ConditionalExpression>(start);
    conditional->test = test;
    conditional->consequent = consequent;
    conditional->alternate = alternate;
    return finish(conditional);
}

// The binary levels (§13.6–§13.13) by precedence climbing. `**` is
// right-associative and its left operand may not be a bare unary
// expression (§13.6: UpdateExpression ** ExponentiationExpression).
// `??` may not mix with `||` or `&&` without parentheses (§13.13:
// CoalesceExpression's operands are BitwiseORExpressions): the `||` or `&&`
// (or the `??` after them) that breaks the rule is the unexpected token,
// as V8 words it. `nullish_operand` says this is the right operand of `??`.
Expression* Parser::Impl::parse_binary(int min_precedence, bool allow_in, bool nullish_operand)
{
    SourcePosition const start = m_current.position;
    Expression* left = nullptr;
    if (m_current.type == TokenType::PrivateName) {
        // RelationalExpression : PrivateIdentifier in ShiftExpression
        // (§13.10): `#x in o`, only where a relational expression may begin
        // and only with `in` next; a private name anywhere else is an error.
        constexpr int relational_precedence = 8;
        Token const next = peek();
        if (!allow_in || min_precedence > relational_precedence || !next.is(Keyword::In)) {
            // V8 names a private name no enclosing class declares as that;
            // one that is declared is merely somewhere it cannot be.
            JsString* const name = atom(m_current.value);
            bool declared = false;
            for (PrivateScope const& scope : m_private_scopes)
                declared = declared || scope.declared.contains(name);
            if (declared)
                fail_unexpected();
            else
                fail(m_current.position, "Private field '" + utf8_from_utf16(m_current.value) + "' must be declared in an enclosing class");
            return nullptr;
        }
        auto* private_in = make<PrivateInExpression>(start);
        private_in->name = atom(m_current.value);
        if (!reference_private(private_in->name, m_current.position))
            return nullptr;
        advance(); // #x
        advance(); // in
        if (!enter())
            return nullptr;
        private_in->right = parse_binary(relational_precedence + 1, allow_in);
        leave();
        if (!private_in->right)
            return nullptr;
        left = finish(private_in);
    } else {
        left = parse_unary();
        if (!left)
            return nullptr;
    }
    while (true) {
        relex_as_division();
        BinaryOperator const op = binary_operator_for(m_current, allow_in);
        if (op.precedence == 0 || op.precedence < min_precedence)
            break;
        SourcePosition const operator_position = m_current.position;
        if (op.logical) {
            bool const nullish = op.logical_op == LogicalOp::Nullish;
            bool const mixes_left = left->type == NodeType::LogicalExpression && !left->parenthesized
                && (static_cast<LogicalExpression const*>(left)->op == LogicalOp::Nullish) != nullish;
            if (mixes_left || (nullish_operand && !nullish)) {
                fail_unexpected();
                return nullptr;
            }
        }
        if (op.precedence == exponent_precedence && left->type == NodeType::UnaryExpression
            && !left->parenthesized) {
            fail(operator_position, "Unary operator used immediately before exponentiation expression. Parenthesis must be used to disambiguate operator precedence");
            return nullptr;
        }
        advance();
        int const next_precedence = op.precedence == exponent_precedence ? op.precedence : op.precedence + 1;
        // The right operand recurses (deeply, for a right-associative
        // chain), so it counts as a nesting level.
        if (!enter())
            return nullptr;
        Expression* right = parse_binary(next_precedence, allow_in, op.logical && op.logical_op == LogicalOp::Nullish);
        leave();
        if (!right)
            return nullptr;
        if (op.logical) {
            auto* logical = make<LogicalExpression>(start);
            logical->op = op.logical_op;
            logical->left = left;
            logical->right = right;
            left = finish(logical);
        } else {
            auto* binary = make<BinaryExpression>(start);
            binary->op = op.op;
            binary->left = left;
            binary->right = right;
            left = finish(binary);
        }
    }
    return left;
}

// UnaryExpression and UpdateExpression (§13.4, §13.5). A postfix ++/--
// on a new line belongs to the next statement (§12.10.1 restricted
// production).
Expression* Parser::Impl::parse_unary()
{
    SourcePosition const start = m_current.position;
    if (std::optional<UnaryOp> const op = unary_operator_for(m_current)) {
        if (!enter())
            return nullptr;
        advance();
        Expression* operand = parse_unary();
        leave();
        if (!operand)
            return nullptr;
        // §13.5.1.1: in strict code `delete x` is an early error, and so is
        // `delete (x)` — the rule looks through the parentheses.
        if (*op == UnaryOp::Delete && is_strict() && operand->type == NodeType::Identifier) {
            fail(start, "Delete of an unqualified identifier in strict mode.");
            return nullptr;
        }
        // §13.5.1.1: a private element cannot be deleted, parenthesised or not.
        if (*op == UnaryOp::Delete && operand->type == NodeType::MemberExpression
            && static_cast<MemberExpression const*>(operand)->is_private) {
            fail(start, "Private fields can not be deleted");
            return nullptr;
        }
        auto* unary = make<UnaryExpression>(start);
        unary->op = *op;
        unary->operand = operand;
        return finish(unary);
    }
    if (m_current.is(Punctuator::PlusPlus) || m_current.is(Punctuator::MinusMinus)) {
        bool const increment = m_current.is(Punctuator::PlusPlus);
        if (!enter())
            return nullptr;
        advance();
        Expression* operand = parse_unary();
        leave();
        if (!operand)
            return nullptr;
        if (!check_simple_target(operand, start, "expression in prefix operation"))
            return nullptr;
        auto* update = make<UpdateExpression>(start);
        update->increment = increment;
        update->prefix = true;
        update->target = operand;
        return finish(update);
    }
    // AwaitExpression (§15.8): `await UnaryExpression`, in an async body
    // and never among its parameters. Directly in a class static block
    // `await` is reserved but no expression (§15.7.1).
    if (m_current.is_identifier(u"await") && !m_current.has_escape) {
        if (function().in_async) {
            if (function().in_parameters) {
                fail(start, "Illegal await-expression in formal parameters of async function");
                return nullptr;
            }
            if (!enter())
                return nullptr;
            advance(); // await
            // Top-level await (§16.2.1.5): the module's body will run as
            // an async function body.
            if (m_options.module && m_functions.size() == 1)
                m_program->has_top_level_await = true;
            Expression* operand = parse_unary();
            leave();
            if (!operand)
                return nullptr;
            auto* await = make<AwaitExpression>(start);
            await->argument = operand;
            return finish(await);
        }
        if (function().await_reserved || m_options.module) {
            fail(start, "Unexpected reserved word");
            return nullptr;
        }
    }
    Expression* expression = parse_left_hand_side();
    if (!expression)
        return nullptr;
    if ((m_current.is(Punctuator::PlusPlus) || m_current.is(Punctuator::MinusMinus)) && !m_current.newline_before) {
        if (!check_simple_target(expression, start, "expression in postfix operation"))
            return nullptr;
        auto* update = make<UpdateExpression>(start);
        update->increment = m_current.is(Punctuator::PlusPlus);
        update->prefix = false;
        update->target = expression;
        advance();
        return finish(update);
    }
    return expression;
}

Expression* Parser::Impl::parse_left_hand_side()
{
    Expression* base = m_current.is(Keyword::New) ? parse_new() : parse_primary();
    if (!base)
        return nullptr;
    return parse_call_tail(base, true);
}

// NewExpression / MemberExpression: new … (§13.3.5). `new a.b.c()` takes
// the member chain as the constructor and the arguments that follow;
// `new new X()()` nests; `new X` without arguments is allowed; a call in
// the chain stops it (`new a()()` calls the result).
Expression* Parser::Impl::parse_new()
{
    SourcePosition const start = m_current.position;
    if (!enter())
        return nullptr;
    advance(); // new
    if (m_current.is(Punctuator::Dot)) {
        // NewTarget (§13.3.12): only inside a function, arrows looking
        // outward for theirs.
        advance();
        if (!m_current.is_identifier(u"target") || m_current.has_escape) {
            leave();
            fail_unexpected();
            return nullptr;
        }
        if (!function().allow_new_target) {
            leave();
            fail(start, "new.target expression is not allowed here");
            return nullptr;
        }
        advance();
        leave();
        auto* expression = make<NewTargetExpression>(start);
        add_reference(expression, nullptr, BindingKind::NewTarget);
        return finish(expression);
    }
    // An ImportCall is a CallExpression, never a MemberExpression
    // (§13.3.10): `new import(x)` is a parse error; `new import.meta` is
    // an ordinary NewExpression.
    if (m_current.is(Keyword::Import) && peek().is(Punctuator::LeftParen)) {
        leave();
        fail(m_current.position, "Cannot use new with import");
        return nullptr;
    }
    Expression* callee = m_current.is(Keyword::New) ? parse_new() : parse_primary();
    if (callee)
        callee = parse_call_tail(callee, false);
    leave();
    if (!callee)
        return nullptr;
    auto* expression = make<NewExpression>(start);
    expression->callee = callee;
    if (m_current.is(Punctuator::LeftParen) && !parse_arguments(expression->arguments))
        return nullptr;
    return finish(expression);
}

// The accessors and calls after a primary (§13.3): `.name`, `[expr]`,
// `(args)`, and the optional forms behind `?.`.
Expression* Parser::Impl::parse_call_tail(Expression* expression, bool allow_call)
{
    SourcePosition const start = expression->position;
    bool chained = false; // a `?.` has been seen: no template may follow (§13.3.1.1)
    while (true) {
        if (m_current.is(Punctuator::Dot)) {
            advance();
            bool const is_private = m_current.type == TokenType::PrivateName;
            if (!is_private && m_current.type != TokenType::Identifier && m_current.type != TokenType::Keyword) {
                fail_unexpected();
                return nullptr;
            }
            auto* member = make<MemberExpression>(start);
            member->object = expression;
            member->name = atom(m_current.value);
            member->is_private = is_private;
            if (is_private && !reference_private(member->name, m_current.position))
                return nullptr;
            advance();
            expression = finish(member);
        } else if (m_current.is(Punctuator::QuestionDot)) {
            if (!allow_call) {
                fail(m_current.position, "Invalid optional chain from new expression");
                return nullptr;
            }
            chained = true;
            advance();
            if (m_current.is(Punctuator::LeftParen)) {
                auto* call = make<CallExpression>(start);
                call->callee = expression;
                call->optional = true;
                if (!parse_arguments(call->arguments))
                    return nullptr;
                expression = finish(call);
            } else if (m_current.is(Punctuator::LeftBracket)) {
                advance();
                if (!enter())
                    return nullptr;
                Expression* property = parse_expression(true);
                leave();
                if (!property || !expect(Punctuator::RightBracket))
                    return nullptr;
                auto* member = make<MemberExpression>(start);
                member->object = expression;
                member->property = property;
                member->optional = true;
                expression = finish(member);
            } else if (m_current.type == TokenType::Identifier || m_current.type == TokenType::Keyword
                || m_current.type == TokenType::PrivateName) {
                auto* member = make<MemberExpression>(start);
                member->object = expression;
                member->name = atom(m_current.value);
                member->optional = true;
                member->is_private = m_current.type == TokenType::PrivateName;
                if (member->is_private && !reference_private(member->name, m_current.position))
                    return nullptr;
                advance();
                expression = finish(member);
            } else if (m_current.type == TokenType::Template) {
                // §13.3.1.1: no template on an optional chain.
                fail(m_current.position, "Invalid tagged template on optional chain");
                return nullptr;
            } else {
                fail_unexpected();
                return nullptr;
            }
        } else if (m_current.is(Punctuator::LeftBracket)) {
            advance();
            if (!enter())
                return nullptr;
            Expression* property = parse_expression(true);
            leave();
            if (!property || !expect(Punctuator::RightBracket))
                return nullptr;
            auto* member = make<MemberExpression>(start);
            member->object = expression;
            member->property = property;
            expression = finish(member);
        } else if (m_current.is(Punctuator::LeftParen)) {
            if (!allow_call)
                break;
            auto* call = make<CallExpression>(start);
            call->callee = expression;
            // §13.3.6.1: a call whose callee evaluates to the reference
            // named `eval` is a direct eval — parentheses do not change
            // that, an optional call does.
            if (expression->type == NodeType::Identifier
                && static_cast<Identifier const*>(expression)->name == m_heap.atoms().eval) {
                call->is_direct_eval = true;
                note_direct_eval();
            }
            if (!parse_arguments(call->arguments))
                return nullptr;
            expression = finish(call);
        } else if (m_current.type == TokenType::Template) {
            // TaggedTemplate (§13.3.11): the expression so far is the tag —
            // never one reached through `?.`.
            if (chained) {
                fail(m_current.position, "Invalid tagged template on optional chain");
                return nullptr;
            }
            Expression* quasi = parse_template(true);
            if (!quasi)
                return nullptr;
            auto* tagged = make<TaggedTemplate>(start);
            tagged->tag = expression;
            tagged->quasi = static_cast<TemplateLiteral*>(quasi);
            expression = finish(tagged);
        } else {
            break;
        }
    }
    return expression;
}

bool Parser::Impl::parse_arguments(std::vector<Expression*>& arguments)
{
    if (!enter())
        return false;
    advance(); // (
    while (!m_current.is(Punctuator::RightParen)) {
        Expression* argument = nullptr;
        if (m_current.is(Punctuator::Ellipsis)) {
            // §13.3.8.1: `...iterable` spreads into the list.
            SourcePosition const spread_start = m_current.position;
            advance();
            Expression* iterable = parse_assignment(true);
            if (!iterable) {
                leave();
                return false;
            }
            auto* spread = make<SpreadElement>(spread_start);
            spread->argument = iterable;
            argument = finish(spread);
        } else {
            argument = parse_assignment(true);
            if (!argument) {
                leave();
                return false;
            }
        }
        arguments.push_back(argument);
        if (m_current.is(Punctuator::Comma)) {
            advance(); // a trailing comma is allowed (§13.3.8)
            continue;
        }
        if (!m_current.is(Punctuator::RightParen)) {
            leave();
            return fail(m_current.position, "missing ) after argument list");
        }
    }
    advance();
    leave();
    return true;
}

// PrimaryExpression (§13.2).
Expression* Parser::Impl::parse_primary()
{
    // A `/` here starts a regular expression whatever the lexer guessed.
    if (!m_current_regex_allowed && (m_current.is(Punctuator::Slash) || m_current.is(Punctuator::SlashAssign)))
        relex(true);
    SourcePosition const start = m_current.position;
    switch (m_current.type) {
    case TokenType::Identifier:
        // AsyncFunctionExpression (§15.8): `async function …` with no line
        // terminator between the two, in any expression position; `async`
        // followed by anything else is a name.
        if (m_current.value == u"async" && !m_current.has_escape) {
            Token const next = peek();
            if (next.is(Keyword::Function) && !next.newline_before)
                return parse_function_expression(true);
        }
        return parse_identifier_reference();
    case TokenType::PrivateName:
        // A private name stands alone nowhere: §13.10 allows it only as the
        // left side of `in`, which parse_binary takes before coming here.
        fail_unexpected();
        return nullptr;
    case TokenType::Keyword:
        switch (m_current.keyword) {
        case Keyword::This: {
            note_this();
            advance();
            auto* expression = make<ThisExpression>(start);
            add_reference(expression, nullptr, BindingKind::This);
            return finish(expression);
        }
        case Keyword::Null: {
            advance();
            return finish(make<NullLiteral>(start));
        }
        case Keyword::True:
        case Keyword::False: {
            auto* literal = make<BooleanLiteral>(start);
            literal->value = m_current.keyword == Keyword::True;
            advance();
            return finish(literal);
        }
        case Keyword::Function:
            return parse_function_expression(false);
        case Keyword::Class:
            return parse_class_expression();
        case Keyword::Super:
            return parse_super();
        case Keyword::Import:
            return parse_import_expression();
        default:
            fail_unexpected();
            return nullptr;
        }
    case TokenType::Number: {
        if (m_current.legacy_octal && is_strict()) {
            fail(start, m_current.message);
            return nullptr;
        }
        auto* literal = make<NumberLiteral>(start);
        literal->value = m_current.number;
        advance();
        return finish(literal);
    }
    case TokenType::BigInt: {
        auto* literal = make<BigIntLiteral>(start);
        std::optional<BigInteger> value = BigInteger::parse_digits(utf8_from_utf16(m_current.value), m_current.radix);
        literal->value = value ? std::move(*value) : BigInteger();
        advance();
        return finish(literal);
    }
    case TokenType::String: {
        if (m_current.legacy_octal && is_strict()) {
            fail(start, m_current.message);
            return nullptr;
        }
        auto* literal = make<StringLiteral>(start);
        literal->value = atom(m_current.value);
        advance();
        return finish(literal);
    }
    case TokenType::Template:
        return parse_template();
    case TokenType::RegExp: {
        // §13.2.7.1: the flags must be a valid combination and the pattern
        // must parse — both are early errors, so the pattern is compiled
        // here once for its verdict and again, for its program, when the
        // literal is evaluated.
        std::optional<RegexFlags> const flags = RegexFlags::parse(m_current.raw);
        if (!flags) {
            fail(start, "Invalid regular expression flags");
            return nullptr;
        }
        Regex::CompileError compile_error;
        if (!Regex::compile(m_current.value, *flags, &compile_error)) {
            fail(start, "Invalid regular expression: /" + utf8_from_utf16(m_current.value) + "/" + utf8_from_utf16(m_current.raw) + ": " + compile_error.message);
            return nullptr;
        }
        auto* literal = make<RegExpLiteral>(start);
        literal->pattern = atom(m_current.value);
        literal->flags = atom(m_current.raw);
        advance();
        return finish(literal);
    }
    case TokenType::Punctuator:
        if (m_current.is(Punctuator::LeftParen))
            return parse_parenthesised();
        if (m_current.is(Punctuator::LeftBracket))
            return parse_array_literal();
        if (m_current.is(Punctuator::LeftBrace))
            return parse_object_literal();
        fail_unexpected();
        return nullptr;
    case TokenType::Invalid:
    case TokenType::EndOfInput:
        break;
    }
    fail_unexpected();
    return nullptr;
}

// IdentifierReference (§13.1.1).
Expression* Parser::Impl::parse_identifier_reference()
{
    SourcePosition const start = m_current.position;
    if (m_current.has_escape && Lexer::keyword_for(m_current.value)) {
        fail(start, "Keyword must not contain escaped characters");
        return nullptr;
    }
    if (is_strict() && is_strict_reserved_word(m_current.value)) {
        fail(start, "Unexpected strict mode reserved word");
        return nullptr;
    }
    if (!check_reserved_reference(m_current))
        return nullptr;
    auto* identifier = make<Identifier>(start);
    identifier->name = atom(m_current.value);
    if (identifier->name == m_heap.atoms().arguments && !note_arguments())
        return nullptr;
    add_reference(identifier, identifier->name);
    advance();
    return finish(identifier);
}

// ( Expression ) — the tree keeps no node for the parentheses, only the
// expression's `parenthesized` mark that a few early errors consult.
Expression* Parser::Impl::parse_parenthesised()
{
    if (!enter())
        return nullptr;
    SourcePosition const open = m_current.position;
    advance(); // (
    if (m_current.is(Punctuator::RightParen)) {
        leave();
        fail_unexpected();
        return nullptr;
    }
    // A function expression right after the `(` is, as a rule, called at
    // once: `(function () { … })()` (lazy parsing keeps its body).
    m_parenthesized_function = m_current.is(Keyword::Function)
        || (m_current.is_identifier(u"async") && !m_current.has_escape && peek().is(Keyword::Function));
    // The list is parsed by hand rather than as an Expression so that a
    // trailing comma, legal only in an arrow head, is told apart.
    std::vector<Expression*> items;
    bool trailing_comma = false;
    while (true) {
        Expression* item = parse_assignment(true);
        m_parenthesized_function = false;
        if (!item) {
            leave();
            return nullptr;
        }
        items.push_back(item);
        if (!m_current.is(Punctuator::Comma))
            break;
        advance();
        if (m_current.is(Punctuator::RightParen)) {
            trailing_comma = true;
            break;
        }
    }
    leave();
    SourcePosition const close = m_current.position;
    if (!expect(Punctuator::RightParen))
        return nullptr;
    Expression* inner = items[0];
    if (items.size() > 1) {
        auto* sequence = make<SequenceExpression>(items[0]->position);
        sequence->end_offset = items.back()->end_offset;
        sequence->expressions = std::move(items);
        inner = sequence;
    }
    bool const arrow_follows = m_current.is(Punctuator::Arrow) && !m_current.newline_before;
    if (trailing_comma && !arrow_follows) {
        fail(close, "Unexpected token ')'");
        return nullptr;
    }
    inner->parenthesized = true;
    // The expression's span takes in its parentheses, so a message that
    // quotes it quotes what was written.
    inner->position = open;
    inner->end_offset = m_previous_end;
    // An arrow head the lookahead did not recognise (a template inside
    // it can mislead the scan): it cannot be parsed as one from here.
    if (arrow_follows) {
        fail(m_current.position, "Malformed arrow function parameter list");
        return nullptr;
    }
    return inner;
}

// ArrayLiteral (§13.2.4): an elision is a hole; a trailing comma is not.
// Elements are parsed as possible pattern elements, since the literal
// may turn out to be an assignment pattern.
Expression* Parser::Impl::parse_array_literal()
{
    SourcePosition const start = m_current.position;
    if (!enter())
        return nullptr;
    advance(); // [
    auto* array = make<ArrayLiteral>(start);
    while (!m_current.is(Punctuator::RightBracket)) {
        array->trailing_comma = false;
        if (m_current.is(Punctuator::Comma)) {
            advance();
            array->elements.push_back(nullptr);
            continue;
        }
        Expression* element = nullptr;
        if (m_current.is(Punctuator::Ellipsis)) {
            // §13.2.4.1: `...iterable` contributes the values it yields.
            SourcePosition const spread_start = m_current.position;
            advance();
            Expression* iterable = parse_assignment(true, true);
            if (!iterable) {
                leave();
                return nullptr;
            }
            auto* spread = make<SpreadElement>(spread_start);
            spread->argument = iterable;
            element = finish(spread);
        } else {
            element = parse_assignment(true, true);
        }
        if (!element) {
            leave();
            return nullptr;
        }
        array->elements.push_back(element);
        if (m_current.is(Punctuator::Comma)) {
            advance();
            array->trailing_comma = true;
            continue;
        }
        if (!m_current.is(Punctuator::RightBracket)) {
            leave();
            fail_unexpected();
            return nullptr;
        }
    }
    advance();
    leave();
    return finish(array);
}

// PropertyName (§13.2.5): an IdentifierName, a string, a number (stored
// as its canonical string, §13.2.5.4) or a computed [expr].
bool Parser::Impl::parse_property_key(PropertyDefinition& property, Token* key_token)
{
    *key_token = m_current;
    switch (m_current.type) {
    case TokenType::Identifier:
    case TokenType::Keyword:
        property.key = atom(m_current.value);
        advance();
        return true;
    case TokenType::String:
        if (m_current.legacy_octal && is_strict())
            return fail(m_current.position, m_current.message);
        property.key = atom(m_current.value);
        advance();
        return true;
    case TokenType::BigInt: {
        // A BigInt literal names the property its decimal spelling does (§13.2.5.4).
        std::optional<BigInteger> const value = BigInteger::parse_digits(utf8_from_utf16(m_current.value), m_current.radix);
        std::string const text = value ? value->to_string() : std::string("0");
        property.key = atom(std::u16string(text.begin(), text.end()));
        advance();
        return true;
    }
    case TokenType::Number:
        if (m_current.legacy_octal && is_strict())
            return fail(m_current.position, m_current.message);
        property.key = atom(number_to_string(m_current.number));
        advance();
        return true;
    case TokenType::Punctuator:
        if (m_current.is(Punctuator::LeftBracket)) {
            advance();
            property.computed_key = parse_assignment(true);
            if (!property.computed_key)
                return false;
            return expect(Punctuator::RightBracket);
        }
        break;
    default:
        break;
    }
    return fail_unexpected();
}

// ObjectLiteral (§13.2.5): `key: value`, shorthand `key`, method
// shorthand `key() {}`, `get key() {}` / `set key(v) {}`, computed keys,
// and `__proto__: value` (at most once, §13.2.5.1).
Expression* Parser::Impl::parse_object_literal()
{
    SourcePosition const start = m_current.position;
    if (!enter())
        return nullptr;
    advance(); // {
    auto* object = make<ObjectLiteral>(start);
    bool has_proto = false;
    while (!m_current.is(Punctuator::RightBrace)) {
        PropertyDefinition property;
        SourcePosition const property_start = m_current.position;
        object->trailing_comma = false;
        if (m_current.is(Punctuator::Ellipsis)) {
            // §13.2.5.5: `...source` copies the source's own enumerable
            // properties in — a definition with no key of its own.
            advance();
            property.kind = PropertyDefinition::Kind::Spread;
            property.value = parse_assignment(true);
            if (!property.value) {
                leave();
                return nullptr;
            }
            object->properties.push_back(property);
            if (m_current.is(Punctuator::Comma)) {
                advance();
                object->trailing_comma = true;
                continue;
            }
            if (!m_current.is(Punctuator::RightBrace)) {
                leave();
                fail_unexpected();
                return nullptr;
            }
            continue;
        }
        // `async` is a method prefix when a key follows on the same line
        // (§15.8: async [no LineTerminator here]), `*` a generator's, and
        // `get`/`set` an accessor's — the last two never together.
        bool is_async = false;
        bool is_generator = false;
        if (m_current.is_identifier(u"async") && !m_current.has_escape) {
            Token const next = peek();
            bool const key_follows = !next.newline_before
                && (next.type == TokenType::Identifier || next.type == TokenType::Keyword || next.type == TokenType::String
                    || next.type == TokenType::Number || next.type == TokenType::BigInt || next.is(Punctuator::LeftBracket)
                    || next.is(Punctuator::Star));
            if (key_follows) {
                is_async = true;
                advance();
            }
        }
        if (m_current.is(Punctuator::Star)) {
            is_generator = true;
            advance();
        }
        bool accessor = false;
        if (!is_async && !is_generator && m_current.type == TokenType::Identifier && !m_current.has_escape
            && (m_current.value == u"get" || m_current.value == u"set")) {
            Token const next = peek();
            bool const key_follows = next.type == TokenType::Identifier || next.type == TokenType::Keyword
                || next.type == TokenType::String || next.type == TokenType::Number || next.type == TokenType::BigInt
                || next.is(Punctuator::LeftBracket);
            if (key_follows) {
                accessor = true;
                property.kind = m_current.value == u"get" ? PropertyDefinition::Kind::Get : PropertyDefinition::Kind::Set;
                advance();
            }
        }
        Token key_token;
        if (!parse_property_key(property, &key_token)) {
            leave();
            return nullptr;
        }
        if (accessor || is_async || is_generator || m_current.is(Punctuator::LeftParen)) {
            if (!m_current.is(Punctuator::LeftParen)) {
                leave();
                fail_unexpected();
                return nullptr;
            }
            FunctionNode* fn = m_program->make_function();
            fn->position = property_start;
            fn->source_start = property_start.offset;
            fn->name = property.computed_key ? nullptr : property.key;
            fn->is_constructable = false; // §15.4: methods and accessors have no [[Construct]]
            fn->is_method = true; // the object is its home: `super.x` resolves against it
            fn->is_async = is_async;
            fn->is_generator = is_generator;
            fn->is_getter = property.kind == PropertyDefinition::Kind::Get;
            fn->is_setter = property.kind == PropertyDefinition::Kind::Set;
            FunctionKind const kind = fn->is_getter ? FunctionKind::Getter : fn->is_setter ? FunctionKind::Setter : FunctionKind::Method;
            if (!parse_function_rest(fn, kind, std::nullopt)) {
                leave();
                return nullptr;
            }
            auto* expression = make<FunctionExpression>(property_start);
            expression->function = fn;
            property.value = finish(expression);
        } else if (m_current.is(Punctuator::Colon)) {
            advance();
            // The value may be an element of the pattern this literal
            // turns out to be.
            Expression* value = parse_assignment(true, true);
            if (!value) {
                leave();
                return nullptr;
            }
            property.value = value;
            bool const proto_key = !property.computed_key && property.key == m_heap.atoms().proto
                && (key_token.type == TokenType::Identifier || key_token.type == TokenType::String);
            if (proto_key) {
                // §13.2.5.1: a duplicate is an error in a literal and
                // nothing in a pattern, where both are ordinary keys.
                if (has_proto)
                    m_cover_errors.push_back({ property_start, "Duplicate __proto__ fields are not allowed in object literals" });
                has_proto = true;
                property.is_proto = true;
            } else if (value->type == NodeType::ArrowFunction
                || (value->type == NodeType::FunctionExpression && !static_cast<FunctionExpression const*>(value)->function->name)) {
                property.is_anonymous_function = true; // §13.2.5.5: the value takes the key as its name
            }
        } else if (key_token.type == TokenType::Identifier && !property.computed_key) {
            // Shorthand `{ x }` is the reference `x`; `{ x = 1 }` is a
            // CoverInitializedName (§13.2.5.1), valid only once the
            // literal is known to be a pattern: kept as the assignment
            // `x = 1`, with the error deferred.
            if (key_token.has_escape && Lexer::keyword_for(key_token.value)) {
                leave();
                fail(key_token.position, "Keyword must not contain escaped characters");
                return nullptr;
            }
            if (is_strict() && is_strict_reserved_word(key_token.value)) {
                leave();
                fail(key_token.position, "Unexpected strict mode reserved word");
                return nullptr;
            }
            if (!check_reserved_reference(key_token)) {
                leave();
                return nullptr;
            }
            auto* identifier = make<Identifier>(key_token.position);
            identifier->name = property.key;
            identifier->end_offset = key_token.end_offset;
            if (identifier->name == m_heap.atoms().arguments && !note_arguments()) {
                leave();
                return nullptr;
            }
            add_reference(identifier, identifier->name);
            property.value = identifier;
            if (m_current.is(Punctuator::Assign)) {
                m_cover_errors.push_back({ m_current.position, "Invalid shorthand property initializer" });
                advance();
                Expression* initializer = parse_assignment(true);
                if (!initializer) {
                    leave();
                    return nullptr;
                }
                auto* assignment = make<AssignmentExpression>(key_token.position);
                assignment->op = AssignmentOp::Assign;
                assignment->target = identifier;
                assignment->value = initializer;
                property.value = finish(assignment);
            }
        } else {
            leave();
            // A key that cannot be a name is the token V8 names.
            if (!property.computed_key)
                fail(key_token.position, describe_token(key_token));
            else
                fail_unexpected();
            return nullptr;
        }
        object->properties.push_back(property);
        if (m_current.is(Punctuator::Comma)) {
            advance();
            object->trailing_comma = true;
            continue;
        }
        if (!m_current.is(Punctuator::RightBrace)) {
            leave();
            fail_unexpected();
            return nullptr;
        }
    }
    advance();
    leave();
    return finish(object);
}

// TemplateLiteral (§13.2.8). After the `}` that closes a substitution the
// lexer is asked for the next span directly, since a `}` read as a
// punctuator would be followed by ordinary tokens. A tagged template
// keeps a span with an invalid escape as a null cooked value; an untagged
// one makes it an early error (§12.9.6.1).
Expression* Parser::Impl::parse_template(bool tagged)
{
    SourcePosition const start = m_current.position;
    if (!enter())
        return nullptr;
    auto* literal = make<TemplateLiteral>(start);
    while (true) {
        if (m_current.type != TokenType::Template) {
            leave();
            fail_unexpected();
            return nullptr;
        }
        if (!m_current.cooked_valid && !tagged) {
            leave();
            fail(m_current.position, m_current.message);
            return nullptr;
        }
        literal->cooked.push_back(m_current.cooked_valid ? atom(m_current.value) : nullptr);
        literal->raw.push_back(atom(m_current.raw));
        if (m_current.template_tail) {
            advance();
            break;
        }
        advance();
        Expression* expression = parse_expression(true);
        if (!expression) {
            leave();
            return nullptr;
        }
        literal->expressions.push_back(expression);
        if (!m_current.is(Punctuator::RightBrace)) {
            leave();
            if (m_current.type == TokenType::Invalid)
                fail_unexpected();
            else
                fail(m_current.position, "Missing } in template expression");
            return nullptr;
        }
        m_previous_end = m_current.end_offset;
        m_current_start = m_lexer.save();
        m_current_regex_allowed = false;
        m_lexer.next_template_continuation_into(m_current);
    }
    leave();
    return finish(literal);
}

// FunctionExpression, GeneratorExpression, AsyncFunctionExpression and
// AsyncGeneratorExpression (§15.2, §15.5, §15.8, §15.6): `is_async` means
// the current token is the `async` before `function`.
Expression* Parser::Impl::parse_function_expression(bool is_async)
{
    bool const parenthesized = std::exchange(m_parenthesized_function, false);
    SourcePosition const start = m_current.position;
    if (is_async)
        advance(); // async
    advance(); // function
    bool is_generator = false;
    if (m_current.is(Punctuator::Star)) {
        is_generator = true;
        advance();
    }
    std::optional<Token> name_token;
    if (m_current.type == TokenType::Identifier) {
        name_token = m_current;
        advance();
    }
    FunctionNode* fn = m_program->make_function();
    fn->position = start;
    fn->source_start = start.offset;
    fn->is_generator = is_generator;
    fn->is_async = is_async;
    if (is_generator || is_async)
        fn->is_constructable = false; // §15.5.4, §15.8.4: neither kind has [[Construct]]
    if (name_token)
        fn->name = atom(name_token->value);
    // A named function expression binds its own name in a scope between
    // the function and its surroundings (§15.2.5) — except the one
    // `new Function` wraps its texts in, whose `anonymous` binds nothing.
    bool const own_name_scope = name_token && !(m_options.function_constructor && m_functions.size() == 1);
    if (own_name_scope) {
        push_scope(nullptr, ScopeInfo::Kind::FunctionName);
        scope().info->start = start.offset;
        declare_binding(fn->name, BindingKind::FunctionName);
    }
    if (!parse_function_rest(fn, FunctionKind::Expression, name_token, parenthesized))
        return nullptr;
    auto* expression = make<FunctionExpression>(start);
    expression->function = fn;
    if (own_name_scope)
        expression->scope = pop_scope();
    return finish(expression);
}

// Is the `(` at the current token the head of an arrow function? The
// group is scanned to its matching `)` on a saved lexer state — a
// template substitution's closing `}` is lexed as the template's
// continuation, as the parser would — and `=>` must follow on the same
// line (§15.3, =>[no LineTerminator here]). The scan gives up at once on
// a first token no parameter list can start with, which is most groups.
bool Parser::Impl::looks_like_arrow_head()
{
    Snapshot const saved = snapshot();
    advance(); // (
    bool matches = false;
    bool const can_start = m_current.type == TokenType::Identifier || m_current.is(Punctuator::LeftBracket)
        || m_current.is(Punctuator::LeftBrace) || m_current.is(Punctuator::Ellipsis) || m_current.is(Punctuator::RightParen);
    if (can_start) {
        int depth = 1;
        int braces = 0;
        std::vector<int> template_braces; // the brace depth at each open substitution
        while (true) {
            if (m_current.type == TokenType::EndOfInput || m_current.type == TokenType::Invalid)
                break;
            if (m_current.type == TokenType::Template && !m_current.template_tail) {
                template_braces.push_back(braces);
                advance();
                continue;
            }
            if (m_current.is(Punctuator::RightBrace) && !template_braces.empty() && template_braces.back() == braces) {
                template_braces.pop_back();
                m_previous_end = m_current.end_offset;
                m_current_start = m_lexer.save();
                m_current_regex_allowed = false;
                m_lexer.next_template_continuation_into(m_current);
                continue;
            }
            if (m_current.is(Punctuator::LeftBrace)) {
                ++braces;
            } else if (m_current.is(Punctuator::RightBrace)) {
                --braces;
            } else if (m_current.is(Punctuator::LeftParen)) {
                ++depth;
            } else if (m_current.is(Punctuator::RightParen)) {
                if (--depth == 0) {
                    advance();
                    matches = m_current.is(Punctuator::Arrow) && !m_current.newline_before;
                    break;
                }
            }
            advance();
        }
    }
    rewind(saved);
    return matches;
}

// ArrowFunction and AsyncArrowFunction (§15.3, §15.9), the lookahead
// having confirmed the shape. The head is parsed as a formal parameter
// list in the arrow's own context, so a default sees the parameters
// before it; `this` and `arguments` in it belong to the enclosing
// function, as note_this arranges.
Expression* Parser::Impl::parse_arrow(bool allow_in, std::optional<SourcePosition> async_start)
{
    SourcePosition const start = async_start.value_or(m_current.position);
    FunctionNode* fn = m_program->make_function();
    fn->position = start;
    fn->source_start = start.offset;
    fn->is_arrow = true;
    fn->is_constructable = false;
    fn->is_async = async_start.has_value();
    if (!enter())
        return nullptr;
    push_function(fn, &fn->declarations, true);
    std::vector<Token> parameter_tokens;
    if (m_current.type == TokenType::Identifier) {
        parameter_tokens.push_back(m_current);
        Parameter parameter;
        parameter.name = atom(m_current.value);
        fn->parameters.push_back(parameter);
        fn->expected_argument_count = 1;
        function().parameter_names.insert(parameter.name);
        m_parameters.push_back(parameter.name);
        advance();
    } else {
        advance(); // (
        if (!parse_formal_parameters(fn, parameter_tokens))
            return nullptr;
    }
    if (!m_current.is(Punctuator::Arrow) || m_current.newline_before) {
        fail_unexpected();
        return nullptr;
    }
    // The parameters were [?Yield, ?Await] of the enclosing function; the
    // body is [~Yield, ~Await], or [+Await] for an async arrow (§15.3, §15.9).
    bool const parameters_yield = function().in_generator;
    bool const parameters_await = function().in_async;
    function().in_generator = false;
    function().in_async = fn->is_async;
    advance(); // =>
    if (m_current.is(Punctuator::LeftBrace)) {
        if (!parse_function_body(fn))
            return nullptr;
        if (function().use_strict_directive && !fn->has_simple_parameter_list) {
            fail(fn->position, "Illegal 'use strict' directive in function with non-simple parameter list");
            return nullptr;
        }
    } else {
        Expression* body = parse_assignment(allow_in);
        if (!body)
            return nullptr;
        fn->expression_body = body;
        fn->source_end = m_previous_end;
    }
    if (!finish_parameters(fn, FunctionKind::Arrow, parameter_tokens, std::nullopt, parameters_yield, parameters_await))
        return nullptr;
    pop_function();
    leave();
    auto* expression = make<ArrowFunction>(start);
    expression->function = fn;
    return finish(expression);
}

// SuperProperty and SuperCall (§13.3.7), each only where a method or a
// derived constructor makes it meaningful (§15.7.1 early errors).
Expression* Parser::Impl::parse_super()
{
    SourcePosition const start = m_current.position;
    advance(); // super
    if (m_current.is(Punctuator::LeftParen)) {
        if (!function().allow_super_call) {
            fail(start, "'super' keyword unexpected here");
            return nullptr;
        }
        auto* call = make<SuperCall>(start);
        // super() binds `this`, passes new.target on, and finds the parent
        // constructor from the function (§13.3.7.1).
        add_reference(nullptr, nullptr, BindingKind::This);
        add_reference(nullptr, nullptr, BindingKind::NewTarget);
        add_reference(nullptr, nullptr, BindingKind::HomeObject);
        if (!parse_arguments(call->arguments))
            return nullptr;
        return finish(call);
    }
    if (!function().allow_super_property || !(m_current.is(Punctuator::Dot) || m_current.is(Punctuator::LeftBracket))) {
        fail(start, "'super' keyword unexpected here");
        return nullptr;
    }
    auto* member = make<SuperMember>(start);
    add_reference(member, nullptr, BindingKind::HomeObject);
    add_reference(nullptr, nullptr, BindingKind::This); // the receiver
    if (m_current.is(Punctuator::Dot)) {
        advance();
        if (m_current.type == TokenType::PrivateName) {
            // §13.3.7: no `super.#x` — a private name belongs to one object.
            fail(m_current.position, "Unexpected private field");
            return nullptr;
        }
        if (m_current.type != TokenType::Identifier && m_current.type != TokenType::Keyword) {
            fail_unexpected();
            return nullptr;
        }
        member->name = atom(m_current.value);
        advance();
    } else {
        advance(); // [
        if (!enter())
            return nullptr;
        member->property = parse_expression(true);
        leave();
        if (!member->property || !expect(Punctuator::RightBracket))
            return nullptr;
    }
    return finish(member);
}

// ---- classes ----------------------------------------------------------------

// The two expressions that begin with `import` (§13.3.10, §13.3.12):
// `import(specifier)` with an optional second argument of import
// attributes and a trailing comma after either, in script and module code
// alike; and `import.meta`, in a module only. The keyword spelled with an
// escape never reaches here — it lexes as an identifier and fails there.
// `import.source` and `import.defer` are proposals this parser does not
// know, so they are the unexpected token they look like.
Expression* Parser::Impl::parse_import_expression()
{
    SourcePosition const start = m_current.position;
    advance(); // import
    if (m_current.is(Punctuator::Dot)) {
        advance();
        if (!m_current.is_identifier(u"meta") || m_current.has_escape) {
            fail_unexpected();
            return nullptr;
        }
        if (!m_options.module) {
            fail(start, "Cannot use 'import.meta' outside a module");
            return nullptr;
        }
        advance();
        return finish(make<ImportMeta>(start));
    }
    if (!m_current.is(Punctuator::LeftParen)) {
        fail_unexpected();
        return nullptr;
    }
    if (!enter())
        return nullptr;
    advance(); // (
    auto* call = make<ImportCall>(start);
    if (m_current.is(Punctuator::RightParen) || m_current.is(Punctuator::Ellipsis)) {
        leave();
        fail_unexpected();
        return nullptr;
    }
    call->specifier = parse_assignment(true);
    if (!call->specifier) {
        leave();
        return nullptr;
    }
    if (m_current.is(Punctuator::Comma)) {
        advance();
        if (!m_current.is(Punctuator::RightParen)) {
            if (m_current.is(Punctuator::Ellipsis)) {
                leave();
                fail_unexpected();
                return nullptr;
            }
            call->options = parse_assignment(true);
            if (!call->options) {
                leave();
                return nullptr;
            }
            if (m_current.is(Punctuator::Comma))
                advance();
        }
    }
    leave();
    if (!expect(Punctuator::RightParen))
        return nullptr;
    return finish(call);
}

// ClassDeclaration / ClassExpression (§15.7): the name, the heritage, and
// the body's elements — every part strict code (§15.7.1). The constructor
// keeps the class's own source span for Function.prototype.toString; a
// class that writes none gets the default one synthesized.
ClassNode* Parser::Impl::parse_class(bool is_expression, bool allow_anonymous)
{
    SourcePosition const start = m_current.position;
    advance(); // class
    FunctionContext& context = function();
    bool const was_strict = context.is_strict;
    context.is_strict = true;
    auto abandon = [&]() -> ClassNode* {
        context.is_strict = was_strict;
        return nullptr;
    };
    ClassNode* node = m_program->make_class();
    node->position = start;
    node->source_start = start.offset;
    if (m_current.type == TokenType::Identifier) {
        if (!check_binding_identifier(m_current, true))
            return abandon();
        node->name = atom(m_current.value);
        advance();
    } else if (!is_expression && !allow_anonymous) {
        fail_unexpected();
        return abandon();
    }
    // A named class binds its name, immutably, in a scope of its own
    // around the heritage and the body (§15.7.14 steps 1-4).
    if (node->name) {
        push_scope(nullptr, ScopeInfo::Kind::ClassName);
        scope().info->start = start.offset;
        declare_binding(node->name, BindingKind::Class);
    }
    if (m_current.is(Keyword::Extends)) {
        advance();
        node->has_heritage = true;
        if (!enter())
            return abandon();
        node->heritage = parse_left_hand_side();
        leave();
        if (!node->heritage)
            return abandon();
    }
    if (!m_current.is(Punctuator::LeftBrace)) {
        fail_unexpected();
        return abandon();
    }
    if (!enter())
        return abandon();
    advance(); // {
    m_private_scopes.emplace_back();
    while (!m_current.is(Punctuator::RightBrace)) {
        if (m_current.is(Punctuator::Semicolon)) {
            advance();
            continue;
        }
        if (!parse_class_element(*node)) {
            leave();
            m_private_scopes.pop_back();
            return abandon();
        }
    }
    advance(); // }
    leave();
    if (!close_private_scope())
        return abandon();
    node->source_end = m_previous_end;
    if (!node->constructor) {
        // The default constructor (§15.7.14 step 14): a base class's does
        // nothing, a derived class's hands its arguments to the parent.
        FunctionNode* fn = m_program->make_function();
        fn->position = start;
        fn->is_strict = true;
        fn->is_class_constructor = true;
        fn->is_derived_constructor = node->has_heritage;
        fn->is_default_constructor = true;
        fn->is_method = true;
        fn->class_node = node;
        node->constructor = fn;
    }
    node->constructor->source_start = node->source_start;
    node->constructor->source_end = node->source_end;
    node->constructor->name = node->name;
    if (node->name)
        node->scope = pop_scope();
    context.is_strict = was_strict;
    return node;
}

Expression* Parser::Impl::parse_class_expression()
{
    SourcePosition const start = m_current.position;
    ClassNode* node = parse_class(true);
    if (!node)
        return nullptr;
    auto* expression = make<ClassExpression>(start);
    expression->node = node;
    return finish(expression);
}

// A class declaration binds its name like `let` in the enclosing scope
// (§14.2.1, §15.7.16); an anonymous default export binds `*default*`.
Statement* Parser::Impl::parse_class_declaration(bool default_export)
{
    SourcePosition const start = m_current.position;
    ClassNode* node = parse_class(false, default_export);
    if (!node)
        return nullptr;
    auto* declaration = make<ClassDeclaration>(start);
    declaration->node = node;
    declaration->is_default_export = default_export;
    if (!declare_lexical(node->name ? node->name : atom(u"*default*"), false, node->position))
        return nullptr;
    m_declared.back().second = BindingKind::Class;
    return finish(declaration);
}

// ClassElement (§15.7): `static`, then a method, an accessor, a field or
// a static block; the constructor is recognised by its name.
bool Parser::Impl::parse_class_element(ClassNode& node)
{
    SourcePosition const element_start = m_current.position;
    ClassElement element;
    // `static` is the modifier unless it is the member's own name.
    if (m_current.is_identifier(u"static") && !m_current.has_escape) {
        Token const next = peek();
        bool const is_name = next.is(Punctuator::LeftParen) || next.is(Punctuator::Assign) || next.is(Punctuator::Semicolon)
            || next.is(Punctuator::RightBrace);
        if (!is_name) {
            element.is_static = true;
            advance();
            if (m_current.is(Punctuator::LeftBrace))
                return parse_static_block(node, element_start);
        }
    }
    // `async` (no line terminator after it), `*`, `async *`, or `get`/`set`
    // are method prefixes when a key follows; a field takes none of them.
    bool is_async = false;
    bool is_generator = false;
    if (m_current.is_identifier(u"async") && !m_current.has_escape) {
        Token const next = peek();
        bool const key_follows = !next.newline_before
            && (next.type == TokenType::Identifier || next.type == TokenType::Keyword || next.type == TokenType::PrivateName
                || next.type == TokenType::String || next.type == TokenType::Number || next.type == TokenType::BigInt
                || next.is(Punctuator::LeftBracket) || next.is(Punctuator::Star) || next.type == TokenType::Invalid);
        if (key_follows) {
            is_async = true;
            advance();
        }
    }
    if (m_current.is(Punctuator::Star)) {
        is_generator = true;
        advance();
    }
    bool accessor = false;
    if (!is_async && !is_generator && m_current.type == TokenType::Identifier && !m_current.has_escape
        && (m_current.value == u"get" || m_current.value == u"set")) {
        Token const next = peek();
        bool const key_follows = next.type == TokenType::Identifier || next.type == TokenType::Keyword
            || next.type == TokenType::PrivateName
            || next.type == TokenType::String || next.type == TokenType::Number || next.type == TokenType::BigInt
            || next.is(Punctuator::LeftBracket) || next.type == TokenType::Invalid;
        if (key_follows) {
            accessor = true;
            element.kind = m_current.value == u"get" ? ClassElement::Kind::Getter : ClassElement::Kind::Setter;
            advance();
        }
    }
    PropertyDefinition definition;
    Token key_token;
    if (m_current.type == TokenType::PrivateName) {
        // A private element (§15.7.1): the name, # included, is the key;
        // `#constructor` is refused; the declaration is checked once the
        // element's kind is known.
        key_token = m_current;
        element.is_private = true;
        element.key = atom(m_current.value);
        if (m_current.value == u"#constructor") {
            bool const method = element.kind == ClassElement::Kind::Getter || element.kind == ClassElement::Kind::Setter || peek().is(Punctuator::LeftParen);
            return fail(m_current.position, method ? "Class constructor may not be a private method" : "Classes may not have a field named 'constructor'");
        }
        advance();
    } else {
        if (!parse_property_key(definition, &key_token))
            return false;
        element.key = definition.key;
        element.computed_key = definition.computed_key;
    }
    bool const plain_key = !element.computed_key
        && (key_token.type == TokenType::Identifier || key_token.type == TokenType::Keyword || key_token.type == TokenType::String);
    bool const constructor_name = plain_key && element.key->equals(u"constructor");
    if (plain_key && element.is_static && element.key->equals(u"prototype"))
        return fail(key_token.position, "Classes may not have a static property named 'prototype'");
    if (accessor || is_async || is_generator || m_current.is(Punctuator::LeftParen)) {
        if (!m_current.is(Punctuator::LeftParen))
            return fail_unexpected();
        bool const is_constructor = constructor_name && !element.is_static;
        if (is_constructor && accessor)
            return fail(key_token.position, "Class constructor may not be an accessor");
        if (is_constructor && is_generator)
            return fail(key_token.position, "Class constructor may not be a generator");
        if (is_constructor && is_async)
            return fail(key_token.position, "Class constructor may not be an async method");
        FunctionNode* fn = m_program->make_function();
        fn->position = element_start;
        fn->source_start = element_start.offset;
        fn->name = element.computed_key ? nullptr : element.key;
        fn->is_method = true;
        fn->is_getter = element.kind == ClassElement::Kind::Getter;
        fn->is_setter = element.kind == ClassElement::Kind::Setter;
        fn->is_async = is_async;
        fn->is_generator = is_generator;
        if (is_constructor) {
            if (node.constructor)
                return fail(key_token.position, "A class may only have one constructor");
            fn->is_class_constructor = true;
            fn->is_derived_constructor = node.has_heritage;
            fn->class_node = &node;
        } else {
            fn->is_constructable = false;
        }
        FunctionKind const kind = fn->is_getter ? FunctionKind::Getter : fn->is_setter ? FunctionKind::Setter : FunctionKind::Method;
        if (!parse_function_rest(fn, kind, std::nullopt))
            return false;
        if (is_constructor) {
            node.constructor = fn;
            return true;
        }
        if (!accessor)
            element.kind = ClassElement::Kind::Method;
        element.function = fn;
        if (element.is_private && !declare_private(element, key_token.position))
            return false;
        node.elements.push_back(element);
        return true;
    }
    // A field: `key`, or `key = initializer`, ended by a semicolon or ASI.
    // The initializer is a function of its own, called with the instance
    // as `this` (§15.7.10).
    if (constructor_name)
        return fail(key_token.position, "Classes may not have a field named 'constructor'");
    element.kind = ClassElement::Kind::Field;
    if (m_current.is(Punctuator::Assign)) {
        advance();
        FunctionNode* fn = m_program->make_function();
        fn->position = m_current.position;
        fn->source_start = m_current.position.offset;
        fn->name = element.computed_key ? nullptr : element.key;
        fn->is_method = true;
        fn->is_field_initializer = true;
        fn->is_constructable = false;
        if (!enter())
            return false;
        push_function(fn, &fn->declarations, false);
        Expression* initializer = parse_assignment(true);
        if (!initializer)
            return false;
        fn->expression_body = initializer;
        fn->source_end = m_previous_end;
        leave();
        if (!pop_function())
            return false;
        element.function = fn;
    }
    if (!consume_semicolon())
        return false;
    if (element.is_private && !declare_private(element, key_token.position))
        return false;
    node.elements.push_back(element);
    return true;
}

// `static { … }` (§15.7): a body run once with the class as `this` when
// the class is defined; `return` and `arguments` are early errors.
bool Parser::Impl::parse_static_block(ClassNode& node, SourcePosition start)
{
    FunctionNode* fn = m_program->make_function();
    fn->position = start;
    fn->source_start = start.offset;
    fn->is_method = true;
    fn->is_static_block = true;
    fn->is_constructable = false;
    if (!enter())
        return false;
    push_function(fn, &fn->declarations, false);
    advance(); // {
    if (!parse_statement_list(fn->body, false))
        return false;
    if (!m_current.is(Punctuator::RightBrace))
        return fail_unexpected();
    advance();
    fn->source_end = m_previous_end;
    leave();
    if (!pop_function())
        return false;
    ClassElement element;
    element.kind = ClassElement::Kind::StaticBlock;
    element.is_static = true;
    element.function = fn;
    node.elements.push_back(element);
    return true;
}

// ---- patterns ---------------------------------------------------------------

// BindingPattern (§14.3.3): `[ elements ]` or `{ properties }`, each leaf
// a BindingIdentifier or a nested pattern, each element with an optional
// default. Names are only collected here; the caller declares them, and
// the strict-mode checks on them wait for the function's final
// strictness where that is not settled yet.
Expression* Parser::Impl::parse_binding_pattern(std::vector<Token>& bound)
{
    SourcePosition const start = m_current.position;
    if (!enter())
        return nullptr;
    if (m_current.is(Punctuator::LeftBracket)) {
        advance(); // [
        auto* pattern = make<ArrayPattern>(start);
        while (!m_current.is(Punctuator::RightBracket)) {
            if (m_current.is(Punctuator::Comma)) {
                advance();
                pattern->elements.push_back({});
                continue;
            }
            if (m_current.is(Punctuator::Ellipsis)) {
                // BindingRestElement: a target, no default, nothing after it.
                advance();
                pattern->rest = parse_binding_target(bound);
                if (!pattern->rest) {
                    leave();
                    return nullptr;
                }
                if (m_current.is(Punctuator::Assign)) {
                    leave();
                    fail(m_current.position, "Rest element may not have a default initializer");
                    return nullptr;
                }
                if (!m_current.is(Punctuator::RightBracket)) {
                    leave();
                    fail(m_current.position, "Rest element must be last element");
                    return nullptr;
                }
                break;
            }
            PatternElement element;
            element.target = parse_binding_target(bound);
            if (!element.target) {
                leave();
                return nullptr;
            }
            if (m_current.is(Punctuator::Assign)) {
                advance();
                element.initializer = parse_assignment(true);
                if (!element.initializer) {
                    leave();
                    return nullptr;
                }
                m_pattern_has_expression = true;
            }
            pattern->elements.push_back(element);
            if (m_current.is(Punctuator::Comma)) {
                advance();
                continue;
            }
            if (!m_current.is(Punctuator::RightBracket)) {
                leave();
                fail_unexpected();
                return nullptr;
            }
        }
        advance(); // ]
        leave();
        return finish(pattern);
    }
    advance(); // {
    auto* pattern = make<ObjectPattern>(start);
    while (!m_current.is(Punctuator::RightBrace)) {
        if (m_current.is(Punctuator::Ellipsis)) {
            // BindingRestProperty is a BindingIdentifier, and the last thing.
            advance();
            if (m_current.type != TokenType::Identifier) {
                leave();
                if (m_current.is(Punctuator::LeftBrace) || m_current.is(Punctuator::LeftBracket))
                    fail(m_current.position, "`...` must be followed by an identifier in declaration contexts");
                else
                    fail_unexpected();
                return nullptr;
            }
            bound.push_back(m_current);
            auto* identifier = make<Identifier>(m_current.position);
            identifier->name = atom(m_current.value);
            add_reference(identifier, identifier->name);
            advance();
            pattern->rest = finish(identifier);
            if (!m_current.is(Punctuator::RightBrace)) {
                leave();
                fail(m_current.position, "Rest element must be last element");
                return nullptr;
            }
            break;
        }
        PropertyDefinition definition;
        Token key_token;
        if (!parse_property_key(definition, &key_token)) {
            leave();
            return nullptr;
        }
        PatternProperty property;
        property.key = definition.key;
        property.computed_key = definition.computed_key;
        if (property.computed_key)
            m_pattern_has_expression = true;
        if (m_current.is(Punctuator::Colon)) {
            advance();
            property.target = parse_binding_target(bound);
            if (!property.target) {
                leave();
                return nullptr;
            }
        } else {
            // SingleNameBinding: the key is the name, and must be one.
            if (key_token.type != TokenType::Identifier || property.computed_key) {
                leave();
                fail(key_token.position, describe_token(key_token));
                return nullptr;
            }
            bound.push_back(key_token);
            auto* identifier = make<Identifier>(key_token.position);
            identifier->name = property.key;
            identifier->end_offset = key_token.end_offset;
            add_reference(identifier, identifier->name);
            property.target = identifier;
        }
        if (m_current.is(Punctuator::Assign)) {
            advance();
            property.initializer = parse_assignment(true);
            if (!property.initializer) {
                leave();
                return nullptr;
            }
            m_pattern_has_expression = true;
        }
        pattern->properties.push_back(property);
        if (m_current.is(Punctuator::Comma)) {
            advance();
            continue;
        }
        if (!m_current.is(Punctuator::RightBrace)) {
            leave();
            fail_unexpected();
            return nullptr;
        }
    }
    advance(); // }
    leave();
    return finish(pattern);
}

// A BindingIdentifier or a BindingPattern.
Expression* Parser::Impl::parse_binding_target(std::vector<Token>& bound)
{
    if (m_current.is(Punctuator::LeftBracket) || m_current.is(Punctuator::LeftBrace))
        return parse_binding_pattern(bound);
    if (m_current.type != TokenType::Identifier) {
        // What could start an expression is a target that is not one, as
        // V8 says it; anything else is simply not expected here.
        bool const expression_start = m_current.type == TokenType::Number || m_current.type == TokenType::BigInt
            || m_current.type == TokenType::String || m_current.type == TokenType::Template || m_current.type == TokenType::RegExp
            || (m_current.type == TokenType::Keyword
                && (m_current.keyword == Keyword::True || m_current.keyword == Keyword::False || m_current.keyword == Keyword::Null
                    || m_current.keyword == Keyword::This || m_current.keyword == Keyword::New || m_current.keyword == Keyword::Typeof
                    || m_current.keyword == Keyword::Void || m_current.keyword == Keyword::Delete || m_current.keyword == Keyword::Function
                    || m_current.keyword == Keyword::Class || m_current.keyword == Keyword::Super))
            || m_current.is(Punctuator::LeftParen) || m_current.is(Punctuator::Plus) || m_current.is(Punctuator::Minus)
            || m_current.is(Punctuator::Exclamation) || m_current.is(Punctuator::Tilde);
        if (expression_start)
            fail(m_current.position, "Invalid destructuring assignment target");
        else
            fail_unexpected();
        return nullptr;
    }
    bound.push_back(m_current);
    auto* identifier = make<Identifier>(m_current.position);
    identifier->name = atom(m_current.value);
    add_reference(identifier, identifier->name);
    advance();
    if (m_current.is(Punctuator::Dot)) {
        fail(m_current.position, "Illegal property in declaration context");
        return nullptr;
    }
    if (m_current.is(Punctuator::LeftBracket) || m_current.is(Punctuator::LeftParen)) {
        fail(m_current.position, "Invalid destructuring assignment target");
        return nullptr;
    }
    return finish(identifier);
}

// The cover grammar's other half (§13.15.5): an array or object literal
// that an `=` or a for-in/of head has just revealed to be an assignment
// pattern. Every element must be a target — a name, a member expression,
// a nested literal — or one with a `= default`; a rest element must be
// last with nothing after it, and a rest property's target must be simple.
Expression* Parser::Impl::to_assignment_pattern(Expression* literal)
{
    if (literal->type == NodeType::ArrayLiteral) {
        auto const* array = static_cast<ArrayLiteral const*>(literal);
        auto* pattern = make<ArrayPattern>(literal->position);
        pattern->end_offset = literal->end_offset;
        for (std::size_t i = 0; i < array->elements.size(); ++i) {
            Expression* element = array->elements[i];
            if (element == nullptr) {
                pattern->elements.push_back({});
                continue;
            }
            if (element->type == NodeType::SpreadElement) {
                if (i + 1 != array->elements.size() || array->trailing_comma) {
                    fail(element->position, "Rest element must be last element");
                    return nullptr;
                }
                Expression* target = static_cast<SpreadElement const*>(element)->argument;
                if (target->type == NodeType::AssignmentExpression && !target->parenthesized) {
                    fail(target->position, "Rest element may not have a default initializer");
                    return nullptr;
                }
                pattern->rest = to_assignment_target(target, true);
                if (!pattern->rest)
                    return nullptr;
                continue;
            }
            PatternElement converted;
            if (element->type == NodeType::AssignmentExpression && !element->parenthesized) {
                auto const* assignment = static_cast<AssignmentExpression const*>(element);
                if (assignment->op != AssignmentOp::Assign) {
                    fail(element->position, "Invalid destructuring assignment target");
                    return nullptr;
                }
                converted.target = to_assignment_target(assignment->target, true);
                converted.initializer = assignment->value;
            } else {
                converted.target = to_assignment_target(element, true);
            }
            if (!converted.target)
                return nullptr;
            pattern->elements.push_back(converted);
        }
        return pattern;
    }
    auto const* object = static_cast<ObjectLiteral const*>(literal);
    auto* pattern = make<ObjectPattern>(literal->position);
    pattern->end_offset = literal->end_offset;
    for (std::size_t i = 0; i < object->properties.size(); ++i) {
        PropertyDefinition const& property = object->properties[i];
        if (property.kind == PropertyDefinition::Kind::Spread) {
            if (i + 1 != object->properties.size() || object->trailing_comma) {
                fail(property.value->position, "Rest element must be last element");
                return nullptr;
            }
            // §13.15.5.1: the rest property's target is never a pattern.
            pattern->rest = to_assignment_target(property.value, false);
            if (!pattern->rest)
                return nullptr;
            continue;
        }
        if (property.kind != PropertyDefinition::Kind::Init) {
            fail(property.value->position, "Invalid destructuring assignment target");
            return nullptr;
        }
        PatternProperty converted;
        converted.key = property.key;
        converted.computed_key = property.computed_key;
        Expression* value = property.value;
        if (value->type == NodeType::AssignmentExpression && !value->parenthesized) {
            auto const* assignment = static_cast<AssignmentExpression const*>(value);
            if (assignment->op != AssignmentOp::Assign) {
                fail(value->position, "Invalid destructuring assignment target");
                return nullptr;
            }
            converted.target = to_assignment_target(assignment->target, true);
            converted.initializer = assignment->value;
        } else {
            converted.target = to_assignment_target(value, true);
        }
        if (!converted.target)
            return nullptr;
        pattern->properties.push_back(converted);
    }
    return pattern;
}

// DestructuringAssignmentTarget: a nested literal becomes a pattern (not
// in parentheses, and not where `allow_pattern` says a name or member is
// wanted); otherwise a simple assignment target.
Expression* Parser::Impl::to_assignment_target(Expression* target, bool allow_pattern)
{
    if (target->type == NodeType::ArrayPattern || target->type == NodeType::ObjectPattern)
        return target; // converted already, by the `=` inside the literal
    if (target->type == NodeType::SuperMember)
        return target;
    if ((target->type == NodeType::ArrayLiteral || target->type == NodeType::ObjectLiteral) && !target->parenthesized) {
        if (!allow_pattern) {
            fail(target->position, "`...` must be followed by an assignable reference in assignment contexts");
            return nullptr;
        }
        return to_assignment_pattern(target);
    }
    if (target->type == NodeType::Identifier) {
        if (is_strict() && is_eval_or_arguments(static_cast<Identifier const*>(target)->name->view())) {
            fail(target->position, "Unexpected eval or arguments in strict mode");
            return nullptr;
        }
        return target;
    }
    if (target->type == NodeType::MemberExpression) {
        // A literal inside the member expression stays a literal, so an
        // error deferred inside it is an error after all.
        for (CoverError const& error : m_cover_errors) {
            if (error.position.offset >= target->position.offset && error.position.offset < target->end_offset) {
                fail(error.position, error.message);
                return nullptr;
            }
        }
        if (!check_simple_target(target, target->position, "in assignment"))
            return nullptr;
        return target;
    }
    fail(target->position, "Invalid destructuring assignment target");
    return nullptr;
}

// ---- functions --------------------------------------------------------------

// From the `(` of the parameter list to the `}` of the body. The
// parameter names are recorded before the body so that its declarations
// can be checked against them; their own early errors wait until the
// body's directive prologue has settled the function's strictness
// (§15.2.1: "use strict" applies to the parameters too).
bool Parser::Impl::parse_function_rest(FunctionNode* fn, FunctionKind kind, std::optional<Token> name_token, bool likely_called)
{
    if (!enter())
        return false;
    bool const lazy = !likely_called && lazy_candidate(fn, kind);
    if (lazy) {
        fn->enclosing_strict = function().is_strict;
        fn->parameters_position = m_current.position;
    }
    push_function(fn, &fn->declarations, false);
    // Everything made from here on is the body's, and goes if it is let go of.
    Program::Mark const mark = m_program->mark();
    std::size_t const references_start = m_references.size();
    if (!expect(Punctuator::LeftParen))
        return false;
    std::vector<Token> parameter_tokens;
    if (!parse_formal_parameters(fn, parameter_tokens))
        return false;
    if (!parse_function_body(fn))
        return false;
    // §15.2.1: a function with defaults, a rest or a pattern cannot make
    // itself strict — its parameters would have been parsed sloppily.
    if (function().use_strict_directive && !fn->has_simple_parameter_list)
        return fail(fn->position, "Illegal 'use strict' directive in function with non-simple parameter list");
    if (!finish_parameters(fn, kind, parameter_tokens, name_token, function().in_generator, function().in_async || function().await_reserved))
        return false;
    leave();
    if (!pop_function())
        return false;
    // Kept after all: a body a direct eval may look into, one with a with,
    // and an expression called where it is written (`function () {}()`).
    bool const called_at_once = kind == FunctionKind::Expression && m_current.is(Punctuator::LeftParen);
    if (lazy && !fn->has_direct_eval && !fn->dynamic && !called_at_once)
        let_go_of_body(fn, mark, references_start);
    return true;
}

// Whether a body may be let go of once parsed: under lazy_functions, any
// function but an arrow, a class constructor (its fields and source span
// are the class's) and the one being parsed again. A function expression
// in parentheses, which as a rule runs at once — `(function () { … })()`,
// `(function () { … }).call(this)`, V8's heuristic — is not asked about.
// Bodies inside a candidate are candidates too: one kept keeps its inner
// bodies' stubs, one let go of takes them with it.
bool Parser::Impl::lazy_candidate(FunctionNode const* fn, FunctionKind kind) const
{
    return m_options.lazy_functions && fn != m_lazy_root && !m_functions.empty() && !fn->is_class_constructor && kind != FunctionKind::Arrow;
}

// The body is checked and its free names are on their way out: they still
// make the bindings they name captured as the scopes around close, but
// have no node left to settle nor a scope of the body to start from. The
// function keeps its flags, name and source range, and its scope as an
// empty one for the scopes around to set the parent of; everything made
// since the mark goes.
void Parser::Impl::let_go_of_body(FunctionNode* fn, Program::Mark const& mark, std::size_t references_start)
{
    for (std::size_t i = references_start; i < m_references.size(); ++i) {
        m_references[i].node = nullptr;
        m_references[i].from = nullptr;
    }
    ScopeInfo* const scope = fn->scope;
    std::pmr::vector<ScopeInfo::Binding>(scope->bindings.get_allocator()).swap(scope->bindings);
    std::vector<Expression const*>().swap(scope->references);
    scope->dynamic = false;
    scope->eval_reaches = false;
    scope->materializes = false;
    scope->environment_size = 0;
    std::vector<Parameter>().swap(fn->parameters);
    std::vector<Statement*>().swap(fn->body);
    fn->expression_body = nullptr;
    fn->declarations = Declarations {};
    fn->body_scope = nullptr;
    std::vector<ScopeInfo const*>().swap(fn->scopes);
    fn->register_count = 0;
    fn->lazy = true;
    m_program->release_to(mark);
}

// FormalParameters (§15.1), from after the `(` through the `)`: names,
// patterns, defaults and a rest parameter, each name recorded on the
// function context so the body's declarations see it.
bool Parser::Impl::parse_formal_parameters(FunctionNode* fn, std::vector<Token>& bound)
{
    FunctionContext& context = function();
    context.in_parameters = true;
    bool counting = true; // still before the first default or the rest
    while (!m_current.is(Punctuator::RightParen)) {
        Parameter parameter;
        std::vector<Token> names;
        if (m_current.is(Punctuator::Ellipsis)) {
            advance();
            parameter.is_rest = true;
            fn->has_simple_parameter_list = false;
            counting = false;
        }
        if (m_current.is(Punctuator::LeftBracket) || m_current.is(Punctuator::LeftBrace)) {
            m_pattern_has_expression = false;
            parameter.pattern = parse_binding_pattern(names);
            if (!parameter.pattern)
                return false;
            fn->has_simple_parameter_list = false;
            if (m_pattern_has_expression)
                fn->has_parameter_expressions = true;
        } else {
            if (m_current.type != TokenType::Identifier)
                return fail_unexpected();
            names.push_back(m_current);
            parameter.name = atom(m_current.value);
            advance();
        }
        if (m_current.is(Punctuator::Assign)) {
            if (parameter.is_rest)
                return fail(m_current.position, "Rest parameter may not have a default initializer");
            advance();
            parameter.initializer = parse_assignment(true);
            if (!parameter.initializer)
                return false;
            fn->has_simple_parameter_list = false;
            fn->has_parameter_expressions = true;
            counting = false;
        }
        if (counting)
            ++fn->expected_argument_count;
        for (Token const& token : names) {
            JsString* const name = atom(token.value);
            if (!context.parameter_names.insert(name).second)
                fn->has_duplicate_parameters = true;
            else
                m_parameters.push_back(name);
            bound.push_back(token);
        }
        fn->parameters.push_back(parameter);
        if (parameter.is_rest) {
            if (!m_current.is(Punctuator::RightParen))
                return fail(m_current.position, m_current.is(Punctuator::Comma) ? "Rest parameter must be last formal parameter" : describe_token(m_current));
            break;
        }
        if (m_current.is(Punctuator::Comma)) {
            advance();
            continue;
        }
        if (!m_current.is(Punctuator::RightParen))
            return fail_unexpected();
    }
    context.in_parameters = false;
    advance(); // )
    return true;
}

bool Parser::Impl::parse_function_body(FunctionNode* fn)
{
    if (!expect(Punctuator::LeftBrace))
        return false;
    if (!parse_directive_prologue(fn->body))
        return false;
    if (!parse_statement_list(fn->body, false))
        return false;
    if (!m_current.is(Punctuator::RightBrace))
        return fail_unexpected();
    advance();
    fn->source_end = m_previous_end;
    return true;
}

// The Directive Prologue (§11.2.1): the leading ExpressionStatements
// that are nothing but a string literal. The exact "use strict" (no
// escapes) makes the scope strict; an earlier directive with a legacy
// octal escape is then an error after the fact.
bool Parser::Impl::parse_directive_prologue(std::vector<Statement*>& body)
{
    std::vector<SourcePosition> octal_positions;
    std::string octal_message; // the first one's wording
    FunctionContext& fn = function();
    while (m_current.type == TokenType::String) {
        Token const directive = m_current;
        Statement* statement = parse_statement(false);
        if (!statement)
            return false;
        body.push_back(statement);
        if (statement->type != NodeType::ExpressionStatement)
            break;
        Expression const* expression = static_cast<ExpressionStatement const*>(statement)->expression;
        if (expression->type != NodeType::StringLiteral || expression->parenthesized
            || expression->end_offset != directive.end_offset)
            break;
        if (directive.value == use_strict_directive && !directive.has_escape) {
            fn.is_strict = true;
            fn.use_strict_directive = true;
            if (fn.node)
                fn.node->is_strict = true;
            else
                m_program->is_strict = true;
        }
        if (directive.legacy_octal) {
            if (octal_positions.empty())
                octal_message = directive.message;
            octal_positions.push_back(directive.position);
        }
    }
    if (fn.is_strict && !octal_positions.empty())
        return fail(octal_positions.front(), octal_message);
    return true;
}

// The early errors on a function's name and parameters (§15.2.1, §15.3.1,
// §15.4.1) with the function's final strictness.
bool Parser::Impl::finish_parameters(FunctionNode* fn, FunctionKind kind, std::vector<Token> const& parameter_tokens,
    std::optional<Token> const& name_token, bool yield_reserved, bool await_reserved)
{
    bool const strict = fn->is_strict;
    for (Token const& token : parameter_tokens) {
        if (!check_binding_identifier(token, strict, yield_reserved, await_reserved))
            return false;
    }
    // Duplicates are allowed only in a sloppy plain function with a simple
    // list (§15.2.1); arrows, methods and accessors use
    // UniqueFormalParameters, and a default, rest or pattern forbids them.
    bool const plain = kind == FunctionKind::Declaration || kind == FunctionKind::Expression;
    if (fn->has_duplicate_parameters && (strict || !plain || !fn->has_simple_parameter_list)) {
        std::unordered_set<JsString*> seen;
        for (Token const& token : parameter_tokens) {
            if (!seen.insert(atom(token.value)).second)
                return fail(token.position, "Duplicate parameter name not allowed in this context");
        }
    }
    // The name: a declaration's binds in the enclosing scope, with that
    // scope's [Yield]/[Await] (§15.2, §15.5: BindingIdentifier[?Yield,
    // ?Await]); an expression's is its own function's — a generator
    // expression cannot be named `yield`, an async one `await`.
    if (name_token) {
        bool name_yield = fn->is_generator;
        bool name_await = fn->is_async;
        if (kind == FunctionKind::Declaration && m_functions.size() >= 2) {
            FunctionContext const& enclosing = *m_functions[m_functions.size() - 2];
            name_yield = enclosing.in_generator;
            name_await = enclosing.in_async || enclosing.await_reserved;
        }
        if (!check_binding_identifier(*name_token, strict, name_yield, name_await))
            return false;
    }
    if (kind == FunctionKind::Getter && !fn->parameters.empty())
        return fail(fn->position, "Getter must not have any formal parameters.");
    if (kind == FunctionKind::Setter && fn->parameters.size() == 1 && fn->parameters[0].is_rest)
        return fail(fn->position, "Setter function argument must not be a rest parameter");
    if (kind == FunctionKind::Setter && fn->parameters.size() != 1)
        return fail(fn->position, "Setter must have exactly one formal parameter.");
    return true;
}

// FunctionDeclaration and its generator and async forms (§15.2, §15.5,
// §15.8, §15.6): `is_async` means the current token is the `async`. A
// default export's may have no name (§16.2.3: HoistableDeclaration with
// [+Default]); it binds `*default*` then.
Statement* Parser::Impl::parse_function_declaration(bool is_async, bool default_export)
{
    SourcePosition const start = m_current.position;
    if (is_async)
        advance(); // async
    advance(); // function
    bool is_generator = false;
    if (m_current.is(Punctuator::Star)) {
        is_generator = true;
        advance();
    }
    std::optional<Token> name_token;
    if (m_current.type == TokenType::Identifier) {
        name_token = m_current;
        advance();
    } else if (!default_export || !m_current.is(Punctuator::LeftParen)) {
        if (m_current.is(Punctuator::LeftParen))
            fail(m_current.position, "Function statements require a function name");
        else
            fail_unexpected();
        return nullptr;
    }
    FunctionNode* fn = m_program->make_function();
    fn->position = start;
    fn->source_start = start.offset;
    fn->name = name_token ? atom(name_token->value) : nullptr;
    fn->is_generator = is_generator;
    fn->is_async = is_async;
    if (is_generator || is_async)
        fn->is_constructable = false;
    auto* declaration = make<FunctionDeclaration>(start);
    declaration->function = fn;
    declaration->is_default_export = default_export;
    // The name binds in the enclosing scope, which is still the current
    // one here.
    if (!declare_function(declaration, name_token ? name_token->position : start))
        return nullptr;
    if (!parse_function_rest(fn, FunctionKind::Declaration, name_token))
        return nullptr;
    return finish(declaration);
}

// ---- modules ----------------------------------------------------------------

// ModuleExportName (§16.2.2): an IdentifierName — any word, reserved or
// not, escapes decoded — or a string literal that is well-formed Unicode.
JsString* Parser::Impl::parse_module_export_name()
{
    if (m_current.type == TokenType::String) {
        if (!is_well_formed_unicode(m_current.value)) {
            fail(m_current.position, "An export name must be well-formed Unicode");
            return nullptr;
        }
    } else if (m_current.type != TokenType::Identifier && m_current.type != TokenType::Keyword) {
        fail_unexpected();
        return nullptr;
    }
    JsString* name = atom(m_current.value);
    advance();
    return name;
}

// FromClause: the contextual `from` (no escape) and the module specifier,
// a string literal.
bool Parser::Impl::parse_from_clause(JsString*& specifier)
{
    if (!m_current.is_identifier(u"from") || m_current.has_escape)
        return fail_unexpected();
    advance();
    if (m_current.type != TokenType::String)
        return fail_unexpected();
    specifier = atom(m_current.value);
    advance();
    return true;
}

// WithClause (§16.2.2): `with { key: "value", … }`, the keys IdentifierNames
// or strings, each once (§16.2.2.1), the values strings. A line terminator
// before `with` is fine: `with` cannot begin a statement in module code.
bool Parser::Impl::parse_with_clause(std::vector<ImportAttribute>& attributes)
{
    if (!m_current.is(Keyword::With))
        return true;
    advance(); // with
    if (!expect(Punctuator::LeftBrace))
        return false;
    while (!m_current.is(Punctuator::RightBrace)) {
        SourcePosition const key_position = m_current.position;
        if (m_current.type != TokenType::Identifier && m_current.type != TokenType::Keyword && m_current.type != TokenType::String)
            return fail_unexpected();
        ImportAttribute attribute;
        attribute.key = atom(m_current.value);
        advance();
        if (!expect(Punctuator::Colon))
            return false;
        if (m_current.type != TokenType::String)
            return fail_unexpected();
        attribute.value = atom(m_current.value);
        advance();
        for (ImportAttribute const& earlier : attributes) {
            if (earlier.key == attribute.key)
                return fail(key_position, "Import attribute '" + utf8_from_utf16(attribute.key->view()) + "' is repeated");
        }
        attributes.push_back(attribute);
        if (m_current.is(Punctuator::Comma)) {
            advance();
            continue;
        }
        if (!m_current.is(Punctuator::RightBrace))
            return fail_unexpected();
    }
    advance(); // }
    return true;
}

// ImportedBinding: a BindingIdentifier of strict code, declared in the
// module scope, recorded with the name it imports.
bool Parser::Impl::parse_imported_binding(ImportDeclaration& declaration, JsString* import_name)
{
    if (!check_binding_identifier(m_current, true))
        return false;
    JsString* local = atom(m_current.value);
    if (!declare_module_binding(local, m_current.position))
        return false;
    declaration.entries.push_back(ImportEntry { import_name, local });
    advance();
    return true;
}

// NamedImports (§16.2.2): `{ a, b as c, "d" as e, default as f, }` — a
// bare entry is a BindingIdentifier, so a reserved word or a string must
// be renamed with `as`.
bool Parser::Impl::parse_named_imports(ImportDeclaration& declaration)
{
    advance(); // {
    while (!m_current.is(Punctuator::RightBrace)) {
        Token const first = m_current;
        if (first.type == TokenType::String && !is_well_formed_unicode(first.value))
            return fail(first.position, "An export name must be well-formed Unicode");
        bool const renamed = (first.type == TokenType::Identifier || first.type == TokenType::Keyword || first.type == TokenType::String)
            && peek().is_identifier(u"as") && !peek().has_escape;
        if (renamed) {
            advance(); // the exporter's name
            advance(); // as
        }
        if (!parse_imported_binding(declaration, atom(first.value)))
            return false;
        if (m_current.is(Punctuator::Comma)) {
            advance();
            continue;
        }
        if (!m_current.is(Punctuator::RightBrace))
            return fail_unexpected();
    }
    advance(); // }
    return true;
}

// ImportDeclaration (§16.2.2): `import 'm'`, or an ImportClause — a
// default binding, a namespace `* as ns`, a named list, or the default
// followed by one of the other two — then `from 'm'`, an optional
// WithClause, and `;`. The entries go to the Program's table with the
// specifier once it is known.
Statement* Parser::Impl::parse_import_declaration()
{
    SourcePosition const start = m_current.position;
    advance(); // import
    auto* declaration = make<ImportDeclaration>(start);
    if (m_current.type == TokenType::String) {
        declaration->specifier = atom(m_current.value);
        advance();
    } else {
        bool have_clause = false;
        bool more_clause = true; // a namespace or a named list may follow: at the start, or after `default,`
        if (m_current.type == TokenType::Identifier) {
            if (!parse_imported_binding(*declaration, atom(u"default")))
                return nullptr;
            have_clause = true;
            more_clause = m_current.is(Punctuator::Comma);
            if (more_clause) {
                advance();
                if (!m_current.is(Punctuator::Star) && !m_current.is(Punctuator::LeftBrace)) {
                    fail_unexpected();
                    return nullptr;
                }
            }
        }
        if (more_clause && m_current.is(Punctuator::Star)) {
            advance();
            if (!m_current.is_identifier(u"as") || m_current.has_escape) {
                fail_unexpected();
                return nullptr;
            }
            advance(); // as
            if (!parse_imported_binding(*declaration, atom(u"*")))
                return nullptr;
            have_clause = true;
        } else if (more_clause && m_current.is(Punctuator::LeftBrace)) {
            if (!parse_named_imports(*declaration))
                return nullptr;
            have_clause = true;
        }
        if (!have_clause) {
            fail_unexpected();
            return nullptr;
        }
        if (!parse_from_clause(declaration->specifier))
            return nullptr;
    }
    if (!parse_with_clause(declaration->attributes) || !consume_semicolon())
        return nullptr;
    request_module(declaration->specifier, declaration->attributes);
    for (ImportEntry const& entry : declaration->entries)
        m_program->import_entries.push_back(ImportEntryRecord { declaration->specifier, entry.import_name, entry.local_name });
    return finish(declaration);
}

// The local side of `export { a }` and `export { a as b }` with no `from`
// is an IdentifierReference of the module (§16.2.3.1 ReferencedBindings):
// no string, and no reserved word — the strict ones included.
bool Parser::Impl::check_export_reference(Token const& token)
{
    if (token.type == TokenType::String)
        return fail(token.position, "A string export name needs a from clause");
    if (token.type != TokenType::Identifier)
        return fail(token.position, describe_token(token));
    if (token.has_escape && Lexer::keyword_for(token.value))
        return fail(token.position, "Keyword must not contain escaped characters");
    if (token.value == u"await" || is_strict_reserved_word(token.value))
        return fail(token.position, "Unexpected reserved word");
    return true;
}

// NamedExports (§16.2.3): `{ a, b as c, "d" as "e", }`; both names are
// ModuleExportNames here, and the caller judges the local side once it
// knows whether a `from` follows.
bool Parser::Impl::parse_named_exports(ExportDeclaration& node, std::vector<Token>& local_tokens)
{
    advance(); // {
    while (!m_current.is(Punctuator::RightBrace)) {
        Token const local_token = m_current;
        JsString* local = parse_module_export_name();
        if (!local)
            return false;
        JsString* exported = local;
        if (m_current.is_identifier(u"as") && !m_current.has_escape) {
            advance();
            exported = parse_module_export_name();
            if (!exported)
                return false;
        }
        node.specifiers.push_back(ExportSpecifier { local, exported });
        local_tokens.push_back(local_token);
        if (m_current.is(Punctuator::Comma)) {
            advance();
            continue;
        }
        if (!m_current.is(Punctuator::RightBrace))
            return fail_unexpected();
    }
    advance(); // }
    return true;
}

// ExportDeclaration (§16.2.3): the star re-exports, the default in its
// three shapes, the named list with or without `from`, and a declaration.
// Each exported name is claimed as it is met (§16.2.1.1 forbids a second)
// and each entry is queued for finish_module.
Statement* Parser::Impl::parse_export_declaration()
{
    SourcePosition const start = m_current.position;
    advance(); // export
    auto* node = make<ExportDeclaration>(start);
    JsString* const star = atom(u"*");
    if (m_current.is(Punctuator::Star)) {
        // export * from 'm'; export * as ns from 'm';
        node->kind = ExportDeclaration::Kind::Star;
        advance();
        SourcePosition name_position = m_current.position;
        if (m_current.is_identifier(u"as") && !m_current.has_escape) {
            advance();
            name_position = m_current.position;
            node->star_as = parse_module_export_name();
            if (!node->star_as)
                return nullptr;
        }
        if (!parse_from_clause(node->specifier) || !parse_with_clause(node->attributes) || !consume_semicolon())
            return nullptr;
        request_module(node->specifier, node->attributes);
        if (node->star_as && !add_export_name(node->star_as, name_position))
            return nullptr;
        m_export_entries.push_back({ ExportEntryRecord { node->star_as, node->specifier, star, nullptr }, name_position });
        return finish(node);
    }
    if (m_current.is(Keyword::Default)) {
        SourcePosition const default_position = m_current.position;
        advance(); // default
        node->kind = ExportDeclaration::Kind::Default;
        JsString* const default_name = atom(u"default");
        if (!add_export_name(default_name, default_position))
            return nullptr;
        JsString* local = nullptr;
        bool const async_function = m_current.is_identifier(u"async") && !m_current.has_escape
            && peek().is(Keyword::Function) && !peek().newline_before;
        if (m_current.is(Keyword::Function) || async_function) {
            node->declaration = parse_function_declaration(async_function, true);
            if (!node->declaration)
                return nullptr;
            local = static_cast<FunctionDeclaration const*>(node->declaration)->function->name;
        } else if (m_current.is(Keyword::Class)) {
            node->declaration = parse_class_declaration(true);
            if (!node->declaration)
                return nullptr;
            local = static_cast<ClassDeclaration const*>(node->declaration)->node->name;
        } else {
            // export default AssignmentExpression ; — bound to `*default*`
            // when the module runs (§16.2.3.7).
            node->expression = parse_assignment(true);
            if (!node->expression || !consume_semicolon())
                return nullptr;
            if (!declare_lexical(atom(u"*default*"), false, default_position))
                return nullptr;
        }
        m_export_entries.push_back({ ExportEntryRecord { default_name, nullptr, nullptr, local ? local : atom(u"*default*") }, default_position });
        return finish(node);
    }
    if (m_current.is(Punctuator::LeftBrace)) {
        node->kind = ExportDeclaration::Kind::Named;
        std::vector<Token> local_tokens;
        if (!parse_named_exports(*node, local_tokens))
            return nullptr;
        if (m_current.is_identifier(u"from") && !m_current.has_escape) {
            if (!parse_from_clause(node->specifier) || !parse_with_clause(node->attributes))
                return nullptr;
            request_module(node->specifier, node->attributes);
        }
        if (!consume_semicolon())
            return nullptr;
        for (std::size_t i = 0; i < node->specifiers.size(); ++i) {
            ExportSpecifier const& specifier = node->specifiers[i];
            SourcePosition const position = local_tokens[i].position;
            if (!add_export_name(specifier.export_name, position))
                return nullptr;
            if (node->specifier) {
                m_export_entries.push_back({ ExportEntryRecord { specifier.export_name, node->specifier, specifier.local_name, nullptr }, position });
            } else {
                if (!check_export_reference(local_tokens[i]))
                    return nullptr;
                m_export_entries.push_back({ ExportEntryRecord { specifier.export_name, nullptr, nullptr, specifier.local_name }, position });
            }
        }
        return finish(node);
    }
    // export VariableStatement / export Declaration: every bound name is
    // exported under itself.
    node->kind = ExportDeclaration::Kind::Declaration;
    SourcePosition const declaration_position = m_current.position;
    std::vector<JsString*> bound;
    if (m_current.is(Keyword::Var) || m_current.is(Keyword::Const) || is_let_declaration_start()) {
        VariableDeclaration::Kind const kind = m_current.is(Keyword::Var) ? VariableDeclaration::Kind::Var
            : m_current.is(Keyword::Const)                                ? VariableDeclaration::Kind::Const
                                                                          : VariableDeclaration::Kind::Let;
        VariableDeclaration* declaration = parse_declaration_list(kind, true, false);
        if (!declaration || !consume_semicolon())
            return nullptr;
        node->declaration = finish(declaration);
        for (VariableDeclarator const& declarator : declaration->declarations) {
            if (declarator.pattern)
                bound_names_of(declarator.pattern, bound);
            else
                bound.push_back(declarator.name);
        }
    } else {
        bool const async_function = m_current.is_identifier(u"async") && !m_current.has_escape
            && peek().is(Keyword::Function) && !peek().newline_before;
        if (m_current.is(Keyword::Function) || async_function) {
            node->declaration = parse_function_declaration(async_function);
            if (!node->declaration)
                return nullptr;
            bound.push_back(static_cast<FunctionDeclaration const*>(node->declaration)->function->name);
        } else if (m_current.is(Keyword::Class)) {
            node->declaration = parse_class_declaration();
            if (!node->declaration)
                return nullptr;
            bound.push_back(static_cast<ClassDeclaration const*>(node->declaration)->node->name);
        } else {
            fail_unexpected();
            return nullptr;
        }
    }
    for (JsString* name : bound) {
        if (!add_export_name(name, declaration_position))
            return nullptr;
        m_export_entries.push_back({ ExportEntryRecord { name, nullptr, nullptr, name }, declaration_position });
    }
    return finish(node);
}

// ---- statements -------------------------------------------------------------

bool Parser::Impl::parse_program_body()
{
    push_function(nullptr, &m_program->declarations, false);
    m_program->is_strict = function().is_strict;
    if (m_options.module) {
        m_program->is_module = true;
        scope().is_module_top = true;
    }
    if (!parse_directive_prologue(m_program->body))
        return false;
    if (!parse_statement_list(m_program->body, false))
        return false;
    if (m_current.type != TokenType::EndOfInput)
        return fail_unexpected();
    if (m_options.module && !finish_module())
        return false;
    // Eval code inside a class: what its `#x`s referred to must be among
    // the names the caller's classes declared.
    if (!m_private_scopes.empty() && !close_private_scope())
        return false;
    return pop_function();
}

bool Parser::Impl::parse_statement_list(std::vector<Statement*>& body, bool until_case)
{
    while (m_current.type != TokenType::EndOfInput && !m_current.is(Punctuator::RightBrace)) {
        if (until_case && (m_current.is(Keyword::Case) || m_current.is(Keyword::Default)))
            break;
        Statement* statement = parse_statement_list_item();
        if (!statement)
            return false;
        body.push_back(statement);
    }
    return true;
}

// `let` starts a declaration when an identifier or a pattern follows
// (§14.3.1 and the ExpressionStatement lookahead of §14.5); otherwise it
// is an identifier in sloppy code.
bool Parser::Impl::is_let_declaration_start()
{
    if (m_current.type != TokenType::Identifier || m_current.has_escape || m_current.value != u"let")
        return false;
    Token const next = peek();
    return next.type == TokenType::Identifier || next.is(Punctuator::LeftBracket) || next.is(Punctuator::LeftBrace);
}

// StatementListItem: a Statement or a Declaration (§14), or at a module's
// top level a ModuleItem (§16.2.1): an import or export declaration.
Statement* Parser::Impl::parse_statement_list_item()
{
    if (m_options.module && m_functions.size() == 1 && function().scopes.size() == 1) {
        if (m_current.is(Keyword::Export))
            return parse_export_declaration();
        // `import(` and `import.` begin expressions, in modules too.
        if (m_current.is(Keyword::Import)) {
            Token const next = peek();
            if (!next.is(Punctuator::LeftParen) && !next.is(Punctuator::Dot))
                return parse_import_declaration();
        }
    }
    if (m_current.is(Keyword::Function))
        return parse_function_declaration(false);
    if (m_current.is_identifier(u"async") && !m_current.has_escape) {
        // `async function` with no line terminator between (§15.8).
        Token const next = peek();
        if (next.is(Keyword::Function) && !next.newline_before)
            return parse_function_declaration(true);
    }
    if (m_current.is(Keyword::Class))
        return parse_class_declaration();
    if (m_current.is(Keyword::Const) || is_let_declaration_start()) {
        VariableDeclaration::Kind const kind = m_current.is(Keyword::Const) ? VariableDeclaration::Kind::Const : VariableDeclaration::Kind::Let;
        VariableDeclaration* declaration = parse_declaration_list(kind, true, false);
        if (!declaration || !consume_semicolon())
            return nullptr;
        return finish(declaration);
    }
    return parse_statement(false);
}

Statement* Parser::Impl::parse_statement(bool is_body)
{
    if (!enter())
        return nullptr;
    Statement* statement = parse_statement_inner(is_body);
    leave();
    return statement;
}

// Statement (§14): `is_body` means the single-statement position of an
// if, loop, with or label, where declarations are not allowed.
Statement* Parser::Impl::parse_statement_inner(bool is_body)
{
    SourcePosition const start = m_current.position;
    if (m_current.is(Punctuator::LeftBrace))
        return parse_block(false);
    if (m_current.is_identifier(u"async") && !m_current.has_escape) {
        // §14.5: an ExpressionStatement may not begin `async function`; the
        // declaration belongs in a statement list, not a single-statement
        // position.
        Token const next = peek();
        if (next.is(Keyword::Function) && !next.newline_before) {
            fail(start, "Async functions can only be declared at the top level or inside a block.");
            return nullptr;
        }
    }
    if (m_current.is(Punctuator::Semicolon)) {
        advance();
        return finish(make<EmptyStatement>(start));
    }
    if (m_current.type == TokenType::Keyword) {
        switch (m_current.keyword) {
        case Keyword::Var:
            return parse_variable_statement();
        case Keyword::If:
            return parse_if();
        case Keyword::For:
            return parse_for();
        case Keyword::While:
            return parse_while();
        case Keyword::Do:
            return parse_do_while();
        case Keyword::Continue:
            return parse_continue();
        case Keyword::Break:
            return parse_break();
        case Keyword::Return:
            return parse_return();
        case Keyword::With:
            return parse_with();
        case Keyword::Switch:
            return parse_switch();
        case Keyword::Throw:
            return parse_throw();
        case Keyword::Try:
            return parse_try();
        case Keyword::Debugger: {
            advance();
            if (!consume_semicolon())
                return nullptr;
            return finish(make<DebuggerStatement>(start));
        }
        case Keyword::Function:
            // A declaration is a StatementListItem, never a Statement
            // (§14.1.1); Annex B.3.3's if-body exception is handled by
            // parse_if before it gets here.
            fail(start, is_strict()
                    ? "In strict mode code, functions can only be declared at top level or inside a block."
                    : "In non-strict mode code, functions can only be declared at top level, inside a block, or as the body of an if statement.");
            return nullptr;
        case Keyword::Class:
        case Keyword::Const:
            fail_unexpected();
            return nullptr;
        case Keyword::Import: {
            // `import(…)` and `import.meta` are expressions (§13.3.10,
            // §13.3.12); the declaration stands at a module's top level
            // only (§16.2.1), which parse_statement_list_item took.
            Token const next = peek();
            if (next.is(Punctuator::LeftParen) || next.is(Punctuator::Dot))
                break;
            fail(start, m_options.module ? "An import declaration can only be used at the top level of a module"
                                         : "Cannot use import statement outside a module");
            return nullptr;
        }
        case Keyword::Export:
            fail(start, m_options.module ? "An export declaration can only be used at the top level of a module"
                                         : "Unexpected token 'export'");
            return nullptr;
        default:
            break;
        }
    } else if (m_current.type == TokenType::Identifier) {
        if (is_body && !m_current.has_escape && m_current.value == u"let") {
            // A declaration is not a Statement, and §14.5 forbids an
            // ExpressionStatement from starting with `let [` at all. `let`
            // alone on its line before an identifier or block is the
            // identifier, and ASI ends the statement after it.
            Token const next = peek();
            bool const declaration_shape = next.is(Punctuator::LeftBracket)
                || ((next.type == TokenType::Identifier || next.is(Punctuator::LeftBrace)) && !next.newline_before);
            if (declaration_shape) {
                fail(start, "Lexical declaration cannot appear in a single-statement context");
                return nullptr;
            }
        }
        if (peek().is(Punctuator::Colon))
            return parse_labelled(is_body);
    }
    return parse_expression_statement();
}

Statement* Parser::Impl::parse_iteration_body()
{
    FunctionContext& fn = function();
    ++fn.iteration_depth;
    ++fn.breakable_depth;
    Statement* body = parse_statement(true);
    --fn.iteration_depth;
    --fn.breakable_depth;
    return body;
}

Statement* Parser::Impl::parse_expression_statement()
{
    SourcePosition const start = m_current.position;
    Expression* expression = parse_expression(true);
    if (!expression || !consume_semicolon())
        return nullptr;
    auto* statement = make<ExpressionStatement>(start);
    statement->expression = expression;
    return finish(statement);
}

BlockStatement* Parser::Impl::parse_block(bool is_catch_body)
{
    SourcePosition const start = m_current.position;
    if (!enter())
        return nullptr;
    advance(); // {
    auto* block = make<BlockStatement>(start);
    Scope& block_scope = push_scope(&block->declarations);
    block_scope.is_catch_body = is_catch_body;
    if (!parse_statement_list(block->body, false)) {
        leave();
        return nullptr;
    }
    if (!m_current.is(Punctuator::RightBrace)) {
        leave();
        fail_unexpected();
        return nullptr;
    }
    advance();
    block->scope = pop_scope();
    leave();
    return finish(block);
}

Statement* Parser::Impl::parse_variable_statement()
{
    VariableDeclaration* declaration = parse_declaration_list(VariableDeclaration::Kind::Var, true, false);
    if (!declaration || !consume_semicolon())
        return nullptr;
    return finish(declaration);
}

// The declarator list of var/let/const (§14.3). A const without an
// initializer is an error except in a for-in head, which the caller
// checks once it knows.
VariableDeclaration* Parser::Impl::parse_declaration_list(VariableDeclaration::Kind kind, bool allow_in, bool in_for_head)
{
    SourcePosition const start = m_current.position;
    advance(); // var, let or const
    auto* declaration = make<VariableDeclaration>(start);
    declaration->kind = kind;
    while (true) {
        VariableDeclarator declarator;
        std::vector<Token> bound;
        if (m_current.is(Punctuator::LeftBracket) || m_current.is(Punctuator::LeftBrace)) {
            declarator.pattern = parse_binding_pattern(bound);
            if (!declarator.pattern)
                return nullptr;
        } else {
            if (!check_binding_identifier(m_current, is_strict()))
                return nullptr;
            bound.push_back(m_current);
            declarator.name = atom(m_current.value);
            advance();
        }
        if (m_current.is(Punctuator::Assign)) {
            advance();
            declarator.init = parse_assignment(allow_in);
            if (!declarator.init)
                return nullptr;
        } else if ((kind == VariableDeclaration::Kind::Const || declarator.pattern) && !in_for_head) {
            fail(m_current.position, declarator.pattern ? "Missing initializer in destructuring declaration" : "Missing initializer in const declaration");
            return nullptr;
        }
        for (Token const& token : bound) {
            if (declarator.pattern && !check_binding_identifier(token, is_strict()))
                return nullptr;
            JsString* name = atom(token.value);
            bool const declared = kind == VariableDeclaration::Kind::Var
                ? declare_var(name, token.position)
                : declare_lexical(name, kind == VariableDeclaration::Kind::Const, token.position);
            if (!declared)
                return nullptr;
        }
        declaration->declarations.push_back(declarator);
        if (!m_current.is(Punctuator::Comma))
            break;
        advance();
    }
    return declaration;
}

Statement* Parser::Impl::parse_if()
{
    SourcePosition const start = m_current.position;
    advance(); // if
    if (!expect(Punctuator::LeftParen))
        return nullptr;
    Expression* test = parse_expression(true);
    if (!test || !expect(Punctuator::RightParen))
        return nullptr;
    // B.3.3: sloppy code may put a function declaration straight in an
    // if branch; it behaves as the sole item of a block.
    auto parse_branch = [&]() -> Statement* {
        if (m_current.is(Keyword::Function) && !is_strict()) {
            if (peek().is(Punctuator::Star)) {
                fail(m_current.position, "Generators can only be declared at the top level or inside a block.");
                return nullptr;
            }
            SourcePosition const branch_start = m_current.position;
            auto* block = make<BlockStatement>(branch_start);
            push_scope(&block->declarations);
            Statement* declaration = parse_function_declaration(false);
            if (!declaration)
                return nullptr;
            block->body.push_back(declaration);
            block->scope = pop_scope();
            return finish(block);
        }
        return parse_statement(true);
    };
    auto* statement = make<IfStatement>(start);
    statement->test = test;
    statement->consequent = parse_branch();
    if (!statement->consequent)
        return nullptr;
    if (m_current.is(Keyword::Else)) {
        advance();
        statement->alternate = parse_branch();
        if (!statement->alternate)
            return nullptr;
    }
    return finish(statement);
}

// for (init; test; update) and for (x in obj) (§14.7.4, §14.7.5). The
// head's `in` is excluded from its expressions so the loop kind can be
// told apart; a let/const head gets a scope of its own around the whole
// statement.
Statement* Parser::Impl::parse_for()
{
    SourcePosition const start = m_current.position;
    advance(); // for
    bool is_await = false;
    if (m_current.is_identifier(u"await") && !m_current.has_escape) {
        // `for await (… of …)` (§14.7.5), in an async body only — a
        // module's top level is one.
        if (!function().in_async) {
            fail(m_current.position, "Unexpected reserved word");
            return nullptr;
        }
        if (m_options.module && m_functions.size() == 1)
            m_program->has_top_level_await = true;
        is_await = true;
        advance();
    }
    if (!expect(Punctuator::LeftParen))
        return nullptr;
    Declarations head_declarations;
    bool lexical_scope = false;
    VariableDeclaration* declaration = nullptr;
    Expression* target = nullptr;
    SourcePosition const head_start = m_current.position;
    if (m_current.is(Keyword::Var)) {
        declaration = parse_declaration_list(VariableDeclaration::Kind::Var, false, true);
        if (!declaration)
            return nullptr;
    } else if (m_current.is(Keyword::Const) || is_let_declaration_start()) {
        lexical_scope = true;
        push_scope(&head_declarations, ScopeInfo::Kind::ForHead);
        VariableDeclaration::Kind const kind = m_current.is(Keyword::Const) ? VariableDeclaration::Kind::Const : VariableDeclaration::Kind::Let;
        declaration = parse_declaration_list(kind, false, true);
        if (!declaration)
            return nullptr;
    } else if (!m_current.is(Punctuator::Semicolon)) {
        // The head may be the cover of an assignment pattern: `for ([a, b]
        // of pairs)`, decided by what follows it.
        std::size_t const cover_mark = m_cover_errors.size();
        target = parse_expression(false, true);
        if (!target)
            return nullptr;
        bool const loop_head = m_current.is(Keyword::In) || (m_current.is_identifier(u"of") && !m_current.has_escape);
        if (loop_head && (target->type == NodeType::ArrayLiteral || target->type == NodeType::ObjectLiteral) && !target->parenthesized) {
            target = to_assignment_pattern(target);
            if (!target)
                return nullptr;
            m_cover_errors.resize(cover_mark);
        } else if (!check_cover(cover_mark)) {
            return nullptr;
        }
    }

    if (m_current.is(Keyword::In) || (m_current.is_identifier(u"of") && !m_current.has_escape)) {
        bool const is_of = !m_current.is(Keyword::In);
        if (is_await && !is_of) {
            fail(head_start, "for await loops must iterate with of");
            return nullptr;
        }
        std::string_view const loop_name = is_of ? "in for-of loop" : "in for-in loop";
        if (declaration) {
            if (declaration->declarations.size() != 1) {
                fail(head_start, "Invalid left-hand side " + std::string(loop_name) + ": Must have a single binding.");
                return nullptr;
            }
            // B.3.5: `for (var x = 1 in o)` survives in sloppy code only, and
            // only for a plain name; a for-of head never takes an initializer.
            if (declaration->declarations[0].init
                && (is_of || declaration->kind != VariableDeclaration::Kind::Var || is_strict() || declaration->declarations[0].pattern)) {
                fail(head_start, std::string(is_await ? "for-await-of" : is_of ? "for-of" : "for-in") + " loop variable declaration may not have an initializer.");
                return nullptr;
            }
            finish(declaration);
        } else if (is_pattern(target)) {
            // Converted above.
        } else if (is_of && !is_await && target->type == NodeType::Identifier && !target->parenthesized
            && static_cast<Identifier const*>(target)->name->equals(u"async")) {
            // §14.7.5.1: `for (async of …)` is kept apart from an async
            // arrow's head; in parentheses the name is a name again.
            fail(head_start, "The left-hand side of a for-of loop may not be 'async'.");
            return nullptr;
        } else if (!check_simple_target(target, head_start, "in for-loop")) {
            return nullptr;
        }
        advance(); // in, or of
        if (is_of) {
            auto* statement = make<ForOfStatement>(start);
            statement->declaration = declaration;
            statement->target = target;
            statement->is_await = is_await;
            statement->iterable = parse_assignment(true);
            if (!statement->iterable || !expect(Punctuator::RightParen))
                return nullptr;
            statement->body = parse_iteration_body();
            if (!statement->body)
                return nullptr;
            if (lexical_scope)
                statement->scope = pop_scope();
            return finish(statement);
        }
        auto* statement = make<ForInStatement>(start);
        statement->declaration = declaration;
        statement->target = target;
        statement->object = parse_expression(true);
        if (!statement->object || !expect(Punctuator::RightParen))
            return nullptr;
        statement->body = parse_iteration_body();
        if (!statement->body)
            return nullptr;
        if (lexical_scope)
            statement->scope = pop_scope();
        return finish(statement);
    }

    if (is_await) {
        fail(head_start, "for await loops must iterate with of");
        return nullptr;
    }
    auto* statement = make<ForStatement>(start);
    if (declaration) {
        if (declaration->kind == VariableDeclaration::Kind::Const) {
            for (VariableDeclarator const& declarator : declaration->declarations) {
                if (!declarator.init) {
                    fail(head_start, "Missing initializer in const declaration");
                    return nullptr;
                }
            }
        }
        statement->init = finish(declaration);
    } else if (target) {
        auto* init = make<ExpressionStatement>(head_start);
        init->expression = target;
        statement->init = finish(init);
    }
    if (!expect(Punctuator::Semicolon))
        return nullptr;
    if (!m_current.is(Punctuator::Semicolon)) {
        statement->test = parse_expression(true);
        if (!statement->test)
            return nullptr;
    }
    if (!expect(Punctuator::Semicolon))
        return nullptr;
    if (!m_current.is(Punctuator::RightParen)) {
        statement->update = parse_expression(true);
        if (!statement->update)
            return nullptr;
    }
    if (!expect(Punctuator::RightParen))
        return nullptr;
    statement->body = parse_iteration_body();
    if (!statement->body)
        return nullptr;
    if (lexical_scope) {
        statement->scope = pop_scope();
        statement->declarations = std::move(head_declarations);
    }
    return finish(statement);
}

Statement* Parser::Impl::parse_while()
{
    SourcePosition const start = m_current.position;
    advance(); // while
    if (!expect(Punctuator::LeftParen))
        return nullptr;
    auto* statement = make<WhileStatement>(start);
    statement->test = parse_expression(true);
    if (!statement->test || !expect(Punctuator::RightParen))
        return nullptr;
    statement->body = parse_iteration_body();
    if (!statement->body)
        return nullptr;
    return finish(statement);
}

Statement* Parser::Impl::parse_do_while()
{
    SourcePosition const start = m_current.position;
    advance(); // do
    auto* statement = make<DoWhileStatement>(start);
    statement->body = parse_iteration_body();
    if (!statement->body)
        return nullptr;
    if (!m_current.is(Keyword::While)) {
        fail_unexpected();
        return nullptr;
    }
    advance();
    if (!expect(Punctuator::LeftParen))
        return nullptr;
    statement->test = parse_expression(true);
    if (!statement->test || !expect(Punctuator::RightParen))
        return nullptr;
    // §12.10.1: a semicolon is inserted after the `)` of a do-while even
    // on the same line as what follows.
    if (m_current.is(Punctuator::Semicolon))
        advance();
    return finish(statement);
}

Statement* Parser::Impl::parse_continue()
{
    SourcePosition const start = m_current.position;
    advance(); // continue
    auto* statement = make<ContinueStatement>(start);
    FunctionContext const& fn = function();
    if (m_current.type == TokenType::Identifier && !m_current.newline_before) {
        if (m_current.has_escape && Lexer::keyword_for(m_current.value)) {
            fail(m_current.position, "Keyword must not contain escaped characters");
            return nullptr;
        }
        statement->label = atom(m_current.value);
        std::string const text = utf8_from_utf16(m_current.value);
        auto const label = std::find_if(fn.labels.begin(), fn.labels.end(), [&](Label const& l) { return l.name == statement->label; });
        if (label == fn.labels.end()) {
            fail(m_current.position, "Undefined label '" + text + "'");
            return nullptr;
        }
        if (!label->is_iteration) {
            fail(m_current.position, "Illegal continue statement: '" + text + "' does not denote an iteration statement");
            return nullptr;
        }
        advance();
    } else if (fn.iteration_depth == 0) {
        fail(start, "Illegal continue statement: no surrounding iteration statement");
        return nullptr;
    }
    if (!consume_semicolon())
        return nullptr;
    return finish(statement);
}

Statement* Parser::Impl::parse_break()
{
    SourcePosition const start = m_current.position;
    advance(); // break
    auto* statement = make<BreakStatement>(start);
    FunctionContext const& fn = function();
    if (m_current.type == TokenType::Identifier && !m_current.newline_before) {
        if (m_current.has_escape && Lexer::keyword_for(m_current.value)) {
            fail(m_current.position, "Keyword must not contain escaped characters");
            return nullptr;
        }
        statement->label = atom(m_current.value);
        bool const known = std::any_of(fn.labels.begin(), fn.labels.end(), [&](Label const& l) { return l.name == statement->label; });
        if (!known) {
            fail(m_current.position, "Undefined label '" + utf8_from_utf16(m_current.value) + "'");
            return nullptr;
        }
        advance();
    } else if (fn.breakable_depth == 0) {
        fail(start, "Illegal break statement");
        return nullptr;
    }
    if (!consume_semicolon())
        return nullptr;
    return finish(statement);
}

Statement* Parser::Impl::parse_return()
{
    SourcePosition const start = m_current.position;
    bool const in_function = function().node && !function().node->is_static_block;
    if (!in_function && !(function().node == nullptr && m_options.allow_return)) {
        fail(start, "Illegal return statement");
        return nullptr;
    }
    advance(); // return
    auto* statement = make<ReturnStatement>(start);
    // [no LineTerminator here] before the argument (§14.10).
    if (!m_current.newline_before && !m_current.is(Punctuator::Semicolon) && !m_current.is(Punctuator::RightBrace)
        && m_current.type != TokenType::EndOfInput) {
        statement->argument = parse_expression(true);
        if (!statement->argument)
            return nullptr;
    }
    if (!consume_semicolon())
        return nullptr;
    return finish(statement);
}

Statement* Parser::Impl::parse_with()
{
    SourcePosition const start = m_current.position;
    if (is_strict()) {
        fail(start, "Strict mode code may not include a with statement");
        return nullptr;
    }
    advance(); // with
    if (!expect(Punctuator::LeftParen))
        return nullptr;
    auto* statement = make<WithStatement>(start);
    statement->object = parse_expression(true);
    if (!statement->object || !expect(Punctuator::RightParen))
        return nullptr;
    // The body runs in the object's scope: a name reference inside that
    // is not declared inside is looked up by name (the object may have it).
    function().contains_with = true;
    push_scope(nullptr, ScopeInfo::Kind::With);
    statement->body = parse_statement(true);
    if (!statement->body)
        return nullptr;
    statement->scope = pop_scope();
    return finish(statement);
}

Statement* Parser::Impl::parse_switch()
{
    SourcePosition const start = m_current.position;
    advance(); // switch
    if (!expect(Punctuator::LeftParen))
        return nullptr;
    auto* statement = make<SwitchStatement>(start);
    statement->discriminant = parse_expression(true);
    if (!statement->discriminant || !expect(Punctuator::RightParen) || !expect(Punctuator::LeftBrace))
        return nullptr;
    push_scope(&statement->declarations);
    FunctionContext& fn = function();
    ++fn.breakable_depth;
    bool has_default = false;
    while (!m_current.is(Punctuator::RightBrace)) {
        SwitchCase clause;
        if (m_current.is(Keyword::Case)) {
            advance();
            clause.test = parse_expression(true);
            if (!clause.test)
                return nullptr;
        } else if (m_current.is(Keyword::Default)) {
            if (has_default) {
                fail(m_current.position, "More than one default clause in switch statement");
                return nullptr;
            }
            has_default = true;
            advance();
        } else {
            fail_unexpected();
            return nullptr;
        }
        if (!expect(Punctuator::Colon))
            return nullptr;
        if (!parse_statement_list(clause.consequent, true))
            return nullptr;
        statement->cases.push_back(std::move(clause));
    }
    advance(); // }
    --fn.breakable_depth;
    statement->scope = pop_scope();
    return finish(statement);
}

Statement* Parser::Impl::parse_throw()
{
    SourcePosition const start = m_current.position;
    advance(); // throw
    if (m_current.newline_before) {
        fail(m_current.position, "Illegal newline after throw");
        return nullptr;
    }
    auto* statement = make<ThrowStatement>(start);
    statement->argument = parse_expression(true);
    if (!statement->argument || !consume_semicolon())
        return nullptr;
    return finish(statement);
}

Statement* Parser::Impl::parse_try()
{
    SourcePosition const start = m_current.position;
    advance(); // try
    if (!m_current.is(Punctuator::LeftBrace)) {
        fail_unexpected();
        return nullptr;
    }
    auto* statement = make<TryStatement>(start);
    statement->block = parse_block(false);
    if (!statement->block)
        return nullptr;
    if (m_current.is(Keyword::Catch)) {
        advance();
        if (m_current.is(Punctuator::LeftParen)) {
            advance();
            // The parameter's own scope (§14.15.1), opened before the
            // parameter so that the names and defaults of a pattern
            // resolve in it.
            Scope& parameter_scope = push_scope(nullptr, ScopeInfo::Kind::Catch);
            std::vector<Token> bound;
            if (m_current.is(Punctuator::LeftBracket) || m_current.is(Punctuator::LeftBrace)) {
                statement->catch_pattern = parse_binding_pattern(bound);
                if (!statement->catch_pattern)
                    return nullptr;
            } else {
                if (!check_binding_identifier(m_current, is_strict()))
                    return nullptr;
                bound.push_back(m_current);
                statement->catch_parameter = atom(m_current.value);
                advance();
            }
            if (!expect(Punctuator::RightParen))
                return nullptr;
            // The body's lexicals may not redeclare the parameter's names,
            // nor may they repeat; a `var` may redeclare a plain name
            // (B.3.4), never a pattern's.
            parameter_scope.is_catch_parameter = statement->catch_parameter != nullptr;
            for (Token const& token : bound) {
                if (statement->catch_pattern && !check_binding_identifier(token, is_strict()))
                    return nullptr;
                if (!parameter_scope.lexical_names.insert(atom(token.value)).second) {
                    fail(token.position, "Identifier '" + utf8_from_utf16(token.value) + "' has already been declared");
                    return nullptr;
                }
                declare_binding(atom(token.value), BindingKind::CatchParameter);
            }
            if (!m_current.is(Punctuator::LeftBrace)) {
                fail_unexpected();
                return nullptr;
            }
            statement->handler = parse_block(true);
            if (!statement->handler)
                return nullptr;
            statement->scope = pop_scope();
        } else {
            // Optional catch binding (ES2019).
            if (!m_current.is(Punctuator::LeftBrace)) {
                fail_unexpected();
                return nullptr;
            }
            statement->handler = parse_block(false);
            if (!statement->handler)
                return nullptr;
        }
    }
    if (m_current.is(Keyword::Finally)) {
        advance();
        if (!m_current.is(Punctuator::LeftBrace)) {
            fail_unexpected();
            return nullptr;
        }
        statement->finalizer = parse_block(false);
        if (!statement->finalizer)
            return nullptr;
    }
    if (!statement->handler && !statement->finalizer) {
        fail(m_current.position, "Missing catch or finally after try");
        return nullptr;
    }
    return finish(statement);
}

// LabelledStatement (§14.13): `a: b: stmt` nests one node per label. The
// labels name an iteration statement — a `continue` target — when a
// loop follows them directly.
Statement* Parser::Impl::parse_labelled(bool is_body)
{
    FunctionContext& fn = function();
    struct Pending {
        JsString* name;
        SourcePosition position;
    };
    std::vector<Pending> pending;
    while (m_current.type == TokenType::Identifier && peek().is(Punctuator::Colon)) {
        if (m_current.has_escape && Lexer::keyword_for(m_current.value)) {
            fail(m_current.position, "Keyword must not contain escaped characters");
            return nullptr;
        }
        if (is_strict() && is_strict_reserved_word(m_current.value)) {
            fail(m_current.position, "Unexpected strict mode reserved word");
            return nullptr;
        }
        if (!check_reserved_reference(m_current))
            return nullptr;
        JsString* name = atom(m_current.value);
        bool const duplicate = std::any_of(fn.labels.begin(), fn.labels.end(), [&](Label const& l) { return l.name == name; });
        if (duplicate) {
            fail(m_current.position, "Label '" + utf8_from_utf16(m_current.value) + "' has already been declared");
            return nullptr;
        }
        pending.push_back({ name, m_current.position });
        fn.labels.push_back({ name, false });
        advance(); // the name
        advance(); // :
    }
    bool const iteration = m_current.is(Keyword::For) || m_current.is(Keyword::While) || m_current.is(Keyword::Do);
    for (std::size_t i = 0; i < pending.size(); ++i)
        fn.labels[fn.labels.size() - pending.size() + i].is_iteration = iteration;
    Statement* body = nullptr;
    if (m_current.is(Keyword::Function)) {
        // B.3.2 allows a labelled function declaration in sloppy code, but
        // never as the body of an if, loop or with (§14.1.1).
        if (is_strict()) {
            fail(m_current.position, "In strict mode code, functions can only be declared at top level or inside a block.");
            return nullptr;
        }
        if (is_body) {
            fail(m_current.position, "In non-strict mode code, functions can only be declared at top level, inside a block, or as the body of an if statement.");
            return nullptr;
        }
        if (peek().is(Punctuator::Star)) {
            fail(m_current.position, "Generators can only be declared at the top level or inside a block.");
            return nullptr;
        }
        body = parse_function_declaration(false);
    } else {
        body = parse_statement(true);
    }
    if (!body)
        return nullptr;
    fn.labels.resize(fn.labels.size() - pending.size());
    for (std::size_t i = pending.size(); i > 0; --i) {
        auto* labelled = make<LabeledStatement>(pending[i - 1].position);
        labelled->label = pending[i - 1].name;
        labelled->body = body;
        body = finish(labelled);
    }
    return body;
}

// ---- the public face ----------------------------------------------------------

Parser::Parser(Heap& heap, std::u16string source, ParseOptions options)
    : m_impl(std::make_unique<Impl>(heap, std::move(source), options))
{
}

Parser::~Parser() = default;

std::unique_ptr<Program> Parser::parse_program(std::string name)
{
    Impl& impl = *m_impl;
    if (!impl.m_owned_program) {
        if (!m_error)
            m_error = ParseError { SourcePosition {}, "the parser has already produced its program" };
        return nullptr;
    }
    impl.m_program->name = std::move(name);
    if (!impl.parse_program_body()) {
        m_error = impl.m_error ? *impl.m_error : ParseError { impl.m_current.position, "parse failed" };
        impl.m_owned_program.reset();
        impl.m_program = nullptr;
        return nullptr;
    }
    impl.m_program = nullptr;
    return std::move(impl.m_owned_program);
}

// The second parse of a stub. The flags its first parse derived from the
// body are derived again from scratch, so that the two cannot differ by
// what was left over; the parse must end where the first one did.
bool Parser::parse_lazy_function(Heap& heap, FunctionNode& stub, ParseError* error, bool record_references)
{
    ParseOptions options;
    options.record_references = record_references;
    Impl impl(heap, stub, options);
    std::uint32_t const source_end = stub.source_end;
    stub.lazy = false;
    stub.expected_argument_count = 0;
    stub.has_simple_parameter_list = true;
    stub.has_parameter_expressions = false;
    stub.has_duplicate_parameters = false;
    stub.uses_arguments = false;
    stub.uses_this = false;
    using Kind = Impl::FunctionKind;
    Kind const kind = stub.is_getter ? Kind::Getter
        : stub.is_setter             ? Kind::Setter
        : stub.is_method             ? Kind::Method
                                     : Kind::Expression;
    bool const parsed = impl.parse_function_rest(&stub, kind, std::nullopt);
    if (parsed && !impl.m_error && stub.source_end == source_end)
        return true;
    if (error) {
        *error = impl.m_error ? *impl.m_error : ParseError { stub.parameters_position, "parse failed" };
        error->message = "internal error: a lazily parsed function did not parse again as it first did: " + error->message;
    }
    return false;
}

// CreateDynamicFunction (§20.2.1.1.1): the texts are wrapped as the
// specification lays them out and parsed as a script. The function must
// span the whole wrapper — a body text that closes the function early
// and smuggles statements after it is rejected, as the specification's
// separate parse of the body would reject it.
std::unique_ptr<Program> Parser::parse_function_constructor(Heap& heap, std::u16string_view parameters,
    std::u16string_view body, ParseError* error, DynamicFunctionKind kind, bool record_references)
{
    ParseOptions options;
    options.function_constructor = true;
    options.record_references = record_references;
    // The wrapper's head names the kind (§20.2.1.1.1 CreateDynamicFunction
    // step 6): the source text the function will show is exactly this.
    std::u16string_view const prefix = kind == DynamicFunctionKind::Generator ? u"(function* anonymous("
        : kind == DynamicFunctionKind::Async                                      ? u"(async function anonymous("
        : kind == DynamicFunctionKind::AsyncGenerator                             ? u"(async function* anonymous("
                                                                                  : u"(function anonymous(";
    // The parameter text must be FormalParameters on its own (step 17 of
    // §20.2.1.1.1): parsed first with an empty body, so that a comment or
    // bracket left open in it cannot borrow its closing from the body.
    {
        std::u16string head(prefix);
        head += parameters;
        head += u"\n) {\n})";
        std::size_t const head_end = head.size();
        Parser head_parser(heap, std::move(head), options);
        std::unique_ptr<Program> const head_program = head_parser.parse_program("<Function>");
        bool head_well_formed = head_program && head_program->body.size() == 1 && head_program->body[0]->type == NodeType::ExpressionStatement;
        if (head_well_formed) {
            Expression const* expression = static_cast<ExpressionStatement const*>(head_program->body[0])->expression;
            head_well_formed = expression->type == NodeType::FunctionExpression
                && static_cast<FunctionExpression const*>(expression)->function->source_end + 1 == head_end;
        }
        if (!head_well_formed) {
            if (error) {
                *error = head_parser.error() ? *head_parser.error() : ParseError { SourcePosition {}, "Unexpected token in function parameters" };
                // A parameter list that ends where it should not — text after
                // a parameter that is neither a comma nor the closing
                // parenthesis, or one that closes early — is V8's own case.
                bool const ended_early = head_program || error->message.starts_with("Unexpected identifier") || error->message == "Unexpected token ';'";
                if (ended_early)
                    error->message = "Arg string terminates parameters early";
            }
            return nullptr;
        }
    }
    std::u16string source(prefix);
    source += parameters;
    source += u"\n) {\n";
    source += body;
    source += u"\n})";
    std::size_t const wrapper_end = source.size();
    Parser parser(heap, std::move(source), options);
    std::unique_ptr<Program> program = parser.parse_program("<Function>");
    if (!program) {
        if (error)
            *error = parser.error() ? *parser.error() : ParseError { SourcePosition {}, "parse failed" };
        return nullptr;
    }
    bool well_formed = program->body.size() == 1 && program->body[0]->type == NodeType::ExpressionStatement;
    if (well_formed) {
        Expression const* expression = static_cast<ExpressionStatement const*>(program->body[0])->expression;
        well_formed = expression->type == NodeType::FunctionExpression
            && static_cast<FunctionExpression const*>(expression)->function->source_end + 1 == wrapper_end;
    }
    if (!well_formed) {
        if (error)
            *error = ParseError { SourcePosition {}, "Unexpected token in function body" };
        return nullptr;
    }
    return program;
}

// ---- dump_ast ---------------------------------------------------------------------

namespace {

// A tree can be deeper than the parser's nesting cap along a left-nested
// operator chain, which the parser builds iteratively; the dump stops
// descending past this and prints # in place of the subtree.
constexpr int dump_depth_limit = 4 * Parser::max_nesting_depth;

char const* unary_text(UnaryOp op)
{
    switch (op) {
    case UnaryOp::Minus: return "-";
    case UnaryOp::Plus: return "+";
    case UnaryOp::Not: return "!";
    case UnaryOp::BitwiseNot: return "~";
    case UnaryOp::Typeof: return "typeof";
    case UnaryOp::Void: return "void";
    case UnaryOp::Delete: return "delete";
    }
    return "?";
}

char const* binary_text(BinaryOp op)
{
    switch (op) {
    case BinaryOp::Add: return "+";
    case BinaryOp::Subtract: return "-";
    case BinaryOp::Multiply: return "*";
    case BinaryOp::Divide: return "/";
    case BinaryOp::Remainder: return "%";
    case BinaryOp::Exponent: return "**";
    case BinaryOp::LeftShift: return "<<";
    case BinaryOp::RightShift: return ">>";
    case BinaryOp::UnsignedRightShift: return ">>>";
    case BinaryOp::BitwiseAnd: return "&";
    case BinaryOp::BitwiseOr: return "|";
    case BinaryOp::BitwiseXor: return "^";
    case BinaryOp::Equal: return "==";
    case BinaryOp::NotEqual: return "!=";
    case BinaryOp::StrictEqual: return "===";
    case BinaryOp::StrictNotEqual: return "!==";
    case BinaryOp::Less: return "<";
    case BinaryOp::LessEqual: return "<=";
    case BinaryOp::Greater: return ">";
    case BinaryOp::GreaterEqual: return ">=";
    case BinaryOp::In: return "in";
    case BinaryOp::Instanceof: return "instanceof";
    }
    return "?";
}

char const* logical_text(LogicalOp op)
{
    switch (op) {
    case LogicalOp::And: return "&&";
    case LogicalOp::Or: return "||";
    case LogicalOp::Nullish: return "??";
    }
    return "?";
}

char const* assignment_text(AssignmentOp op)
{
    switch (op) {
    case AssignmentOp::Assign: return "=";
    case AssignmentOp::Add: return "+=";
    case AssignmentOp::Subtract: return "-=";
    case AssignmentOp::Multiply: return "*=";
    case AssignmentOp::Divide: return "/=";
    case AssignmentOp::Remainder: return "%=";
    case AssignmentOp::Exponent: return "**=";
    case AssignmentOp::LeftShift: return "<<=";
    case AssignmentOp::RightShift: return ">>=";
    case AssignmentOp::UnsignedRightShift: return ">>>=";
    case AssignmentOp::BitwiseAnd: return "&=";
    case AssignmentOp::BitwiseOr: return "|=";
    case AssignmentOp::BitwiseXor: return "^=";
    case AssignmentOp::LogicalAnd: return "&&=";
    case AssignmentOp::LogicalOr: return "||=";
    case AssignmentOp::Nullish: return "??" "=";
    }
    return "?";
}

struct Dumper {
    std::string out;
    int depth = 0;

    void quoted(std::u16string_view text)
    {
        out += '"';
        for (char const c : utf8_from_utf16(text)) {
            if (c == '"' || c == '\\')
                out += '\\';
            out += c;
        }
        out += '"';
    }

    void name(JsString const* atom)
    {
        out += atom ? utf8_from_utf16(atom->view()) : std::string("-");
    }

    // True when the walk may go deeper; otherwise a marker was written.
    bool descend()
    {
        if (depth >= dump_depth_limit) {
            out += '#';
            return false;
        }
        ++depth;
        return true;
    }

    void function(FunctionNode const& fn)
    {
        if (fn.is_arrow) {
            out += fn.is_async ? "(async arrow (" : "(arrow (";
        } else {
            out += fn.is_async ? "(async function" : "(function";
            if (fn.is_generator)
                out += '*';
            out += ' ';
            if (fn.name) {
                name(fn.name);
                out += ' ';
            }
            // A body lazy parsing let go of: nothing to show until it is
            // parsed again.
            if (fn.lazy) {
                out += "lazy)";
                return;
            }
            out += '(';
        }
        for (std::size_t i = 0; i < fn.parameters.size(); ++i) {
            if (i > 0)
                out += ' ';
            parameter(fn.parameters[i]);
        }
        out += ')';
        if (fn.expression_body) {
            out += ' ';
            expression(fn.expression_body);
        } else {
            for (Statement const* s : fn.body) {
                out += ' ';
                statement(s);
            }
        }
        out += ')';
    }

    // A parameter: name | pattern | (= param init) | (... param).
    void parameter(Parameter const& p)
    {
        if (p.is_rest)
            out += "(... ";
        if (p.initializer)
            out += "(= ";
        if (p.pattern)
            expression(p.pattern);
        else
            name(p.name);
        if (p.initializer) {
            out += ' ';
            expression(p.initializer);
            out += ')';
        }
        if (p.is_rest)
            out += ')';
    }

    // (class name? (extends h)? (constructor f)? elements…) where an
    // element is (method|get|set "key"|(computed k) f), (field "key" f?)
    // or (static-block f), each with `static` before its kind when static.
    void class_node(ClassNode const& node)
    {
        out += "(class";
        if (node.name) {
            out += ' ';
            name(node.name);
        }
        if (node.has_heritage) {
            out += " (extends ";
            expression(node.heritage);
            out += ')';
        }
        if (!node.constructor->is_default_constructor) {
            out += " (constructor ";
            function(*node.constructor);
            out += ')';
        }
        for (ClassElement const& element : node.elements) {
            out += " (";
            if (element.is_static)
                out += "static ";
            switch (element.kind) {
            case ClassElement::Kind::Method: out += "method"; break;
            case ClassElement::Kind::Getter: out += "get"; break;
            case ClassElement::Kind::Setter: out += "set"; break;
            case ClassElement::Kind::Field: out += "field"; break;
            case ClassElement::Kind::StaticBlock: out += "block"; break;
            }
            if (element.kind != ClassElement::Kind::StaticBlock) {
                out += ' ';
                if (element.computed_key) {
                    out += "(computed ";
                    expression(element.computed_key);
                    out += ')';
                } else {
                    quoted(element.key->view());
                }
            }
            if (element.function) {
                out += ' ';
                function(*element.function);
            }
            out += ')';
        }
        out += ')';
    }

    // A pattern element's target with its default: target | (= target init).
    void target(Expression const* t, Expression const* initializer)
    {
        if (initializer)
            out += "(= ";
        expression(t);
        if (initializer) {
            out += ' ';
            expression(initializer);
            out += ')';
        }
    }

    void declarators(VariableDeclaration const& declaration)
    {
        switch (declaration.kind) {
        case VariableDeclaration::Kind::Var: out += "(var"; break;
        case VariableDeclaration::Kind::Let: out += "(let"; break;
        case VariableDeclaration::Kind::Const: out += "(const"; break;
        }
        for (VariableDeclarator const& declarator : declaration.declarations) {
            out += " (";
            if (declarator.pattern)
                expression(declarator.pattern);
            else
                name(declarator.name);
            if (declarator.init) {
                out += ' ';
                expression(declarator.init);
            }
            out += ')';
        }
        out += ')';
    }

    void optional_expression(Expression const* e)
    {
        if (e) {
            out += ' ';
            expression(e);
        }
    }

    // (with (key "value") …) after a module specifier, when there are any.
    void attributes(std::vector<ImportAttribute> const& list)
    {
        if (list.empty())
            return;
        out += " (with";
        for (ImportAttribute const& attribute : list) {
            out += " (";
            name(attribute.key);
            out += ' ';
            quoted(attribute.value->view());
            out += ')';
        }
        out += ')';
    }

    void expression(Expression const* e)
    {
        if (!descend())
            return;
        switch (e->type) {
        case NodeType::Identifier:
            out += "(id ";
            name(static_cast<Identifier const*>(e)->name);
            out += ')';
            break;
        case NodeType::NumberLiteral:
            out += "(number " + number_to_utf8(static_cast<NumberLiteral const*>(e)->value) + ")";
            break;
        case NodeType::BigIntLiteral:
            out += "(bigint " + static_cast<BigIntLiteral const*>(e)->value.to_string() + "n)";
            break;
        case NodeType::StringLiteral:
            out += "(string ";
            quoted(static_cast<StringLiteral const*>(e)->value->view());
            out += ')';
            break;
        case NodeType::BooleanLiteral:
            out += static_cast<BooleanLiteral const*>(e)->value ? "true" : "false";
            break;
        case NodeType::NullLiteral:
            out += "null";
            break;
        case NodeType::ThisExpression:
            out += "this";
            break;
        case NodeType::RegExpLiteral: {
            auto const* regex = static_cast<RegExpLiteral const*>(e);
            out += "(regex /" + utf8_from_utf16(regex->pattern->view()) + "/" + utf8_from_utf16(regex->flags->view()) + ")";
            break;
        }
        case NodeType::TaggedTemplate: {
            auto const* tagged = static_cast<TaggedTemplate const*>(e);
            out += "(tagged ";
            expression(tagged->tag);
            out += ' ';
            expression(tagged->quasi);
            out += ')';
            break;
        }
        case NodeType::TemplateLiteral: {
            auto const* literal = static_cast<TemplateLiteral const*>(e);
            out += "(template (";
            for (std::size_t i = 0; i < literal->cooked.size(); ++i) {
                if (i > 0)
                    out += ' ';
                if (literal->cooked[i])
                    quoted(literal->cooked[i]->view());
                else
                    out += "undefined";
            }
            out += ") (";
            for (std::size_t i = 0; i < literal->expressions.size(); ++i) {
                if (i > 0)
                    out += ' ';
                expression(literal->expressions[i]);
            }
            out += "))";
            break;
        }
        case NodeType::ArrayLiteral:
            out += "(array";
            for (Expression const* element : static_cast<ArrayLiteral const*>(e)->elements) {
                out += ' ';
                if (element)
                    expression(element);
                else
                    out += "hole";
            }
            out += ')';
            break;
        case NodeType::ObjectLiteral:
            out += "(object";
            for (PropertyDefinition const& property : static_cast<ObjectLiteral const*>(e)->properties) {
                out += " (";
                if (property.kind == PropertyDefinition::Kind::Spread) {
                    out += "spread";
                } else if (property.computed_key) {
                    out += property.kind == PropertyDefinition::Kind::Get ? "get computed " : property.kind == PropertyDefinition::Kind::Set ? "set computed " : "computed ";
                    expression(property.computed_key);
                } else if (property.is_proto) {
                    out += "proto";
                } else {
                    out += property.kind == PropertyDefinition::Kind::Get ? "get " : property.kind == PropertyDefinition::Kind::Set ? "set " : "init ";
                    quoted(property.key->view());
                }
                out += ' ';
                expression(property.value);
                out += ')';
            }
            out += ')';
            break;
        case NodeType::FunctionExpression:
            function(*static_cast<FunctionExpression const*>(e)->function);
            break;
        case NodeType::ArrowFunction:
            function(*static_cast<ArrowFunction const*>(e)->function);
            break;
        case NodeType::YieldExpression: {
            auto const* yield = static_cast<YieldExpression const*>(e);
            out += yield->delegate ? "(yield*" : "(yield";
            if (yield->argument) {
                out += ' ';
                expression(yield->argument);
            }
            out += ')';
            break;
        }
        case NodeType::AwaitExpression:
            out += "(await ";
            expression(static_cast<AwaitExpression const*>(e)->argument);
            out += ')';
            break;
        case NodeType::ImportCall: {
            auto const* call = static_cast<ImportCall const*>(e);
            out += "(import-call ";
            expression(call->specifier);
            optional_expression(call->options);
            out += ')';
            break;
        }
        case NodeType::ImportMeta:
            out += "import.meta";
            break;
        case NodeType::UnaryExpression: {
            auto const* unary = static_cast<UnaryExpression const*>(e);
            out += std::string("(unary ") + unary_text(unary->op) + " ";
            expression(unary->operand);
            out += ')';
            break;
        }
        case NodeType::UpdateExpression: {
            auto const* update = static_cast<UpdateExpression const*>(e);
            out += std::string("(update ") + (update->increment ? "++" : "--") + (update->prefix ? " prefix " : " postfix ");
            expression(update->target);
            out += ')';
            break;
        }
        case NodeType::BinaryExpression: {
            auto const* binary = static_cast<BinaryExpression const*>(e);
            out += std::string("(binary ") + binary_text(binary->op) + " ";
            expression(binary->left);
            out += ' ';
            expression(binary->right);
            out += ')';
            break;
        }
        case NodeType::LogicalExpression: {
            auto const* logical = static_cast<LogicalExpression const*>(e);
            out += std::string("(logical ") + logical_text(logical->op) + " ";
            expression(logical->left);
            out += ' ';
            expression(logical->right);
            out += ')';
            break;
        }
        case NodeType::AssignmentExpression: {
            auto const* assignment = static_cast<AssignmentExpression const*>(e);
            out += std::string("(assign ") + assignment_text(assignment->op) + " ";
            expression(assignment->target);
            out += ' ';
            expression(assignment->value);
            out += ')';
            break;
        }
        case NodeType::ConditionalExpression: {
            auto const* conditional = static_cast<ConditionalExpression const*>(e);
            out += "(cond ";
            expression(conditional->test);
            out += ' ';
            expression(conditional->consequent);
            out += ' ';
            expression(conditional->alternate);
            out += ')';
            break;
        }
        case NodeType::CallExpression: {
            auto const* call = static_cast<CallExpression const*>(e);
            out += call->optional ? "(call? " : "(call ";
            expression(call->callee);
            for (Expression const* argument : call->arguments) {
                out += ' ';
                expression(argument);
            }
            out += ')';
            break;
        }
        case NodeType::NewExpression: {
            auto const* construct = static_cast<NewExpression const*>(e);
            out += "(new ";
            expression(construct->callee);
            for (Expression const* argument : construct->arguments) {
                out += ' ';
                expression(argument);
            }
            out += ')';
            break;
        }
        case NodeType::PrivateIn: {
            auto const* private_in = static_cast<PrivateInExpression const*>(e);
            out += "(private-in ";
            out += private_in->name->to_utf8();
            out += ' ';
            expression(private_in->right);
            out += ')';
            break;
        }
        case NodeType::MemberExpression: {
            auto const* member = static_cast<MemberExpression const*>(e);
            if (member->property) {
                out += member->optional ? "(index? " : "(index ";
                expression(member->object);
                out += ' ';
                expression(member->property);
            } else if (member->is_private) {
                out += member->optional ? "(private? " : "(private ";
                expression(member->object);
                out += ' ';
                out += member->name->to_utf8();
            } else {
                out += member->optional ? "(member? " : "(member ";
                expression(member->object);
                out += ' ';
                name(member->name);
            }
            out += ')';
            break;
        }
        case NodeType::SequenceExpression:
            out += "(seq";
            for (Expression const* part : static_cast<SequenceExpression const*>(e)->expressions) {
                out += ' ';
                expression(part);
            }
            out += ')';
            break;
        case NodeType::SpreadElement:
            out += "(spread ";
            expression(static_cast<SpreadElement const*>(e)->argument);
            out += ')';
            break;
        case NodeType::ClassExpression:
            class_node(*static_cast<ClassExpression const*>(e)->node);
            break;
        case NodeType::SuperMember: {
            auto const* member = static_cast<SuperMember const*>(e);
            if (member->property) {
                out += "(super-index ";
                expression(member->property);
            } else {
                out += "(super-member ";
                name(member->name);
            }
            out += ')';
            break;
        }
        case NodeType::SuperCall:
            out += "(super-call";
            for (Expression const* argument : static_cast<SuperCall const*>(e)->arguments) {
                out += ' ';
                expression(argument);
            }
            out += ')';
            break;
        case NodeType::NewTargetExpression:
            out += "new.target";
            break;
        case NodeType::ArrayPattern: {
            auto const* pattern = static_cast<ArrayPattern const*>(e);
            out += "(array-pattern";
            for (PatternElement const& element : pattern->elements) {
                out += ' ';
                if (element.target)
                    target(element.target, element.initializer);
                else
                    out += "hole";
            }
            if (pattern->rest) {
                out += " (... ";
                expression(pattern->rest);
                out += ')';
            }
            out += ')';
            break;
        }
        case NodeType::ObjectPattern: {
            auto const* pattern = static_cast<ObjectPattern const*>(e);
            out += "(object-pattern";
            for (PatternProperty const& property : pattern->properties) {
                out += " (";
                if (property.computed_key) {
                    out += "(computed ";
                    expression(property.computed_key);
                    out += ')';
                } else {
                    quoted(property.key->view());
                }
                out += ' ';
                target(property.target, property.initializer);
                out += ')';
            }
            if (pattern->rest) {
                out += " (... ";
                expression(pattern->rest);
                out += ')';
            }
            out += ')';
            break;
        }
        default:
            out += "(?)";
            break;
        }
        --depth;
    }

    void statements(std::vector<Statement*> const& list)
    {
        for (Statement const* s : list) {
            out += ' ';
            statement(s);
        }
    }

    void statement(Statement const* s)
    {
        if (!descend())
            return;
        switch (s->type) {
        case NodeType::VariableDeclaration:
            declarators(*static_cast<VariableDeclaration const*>(s));
            break;
        case NodeType::FunctionDeclaration:
            function(*static_cast<FunctionDeclaration const*>(s)->function);
            break;
        case NodeType::ClassDeclaration:
            class_node(*static_cast<ClassDeclaration const*>(s)->node);
            break;
        case NodeType::ExpressionStatement:
            out += "(expr ";
            expression(static_cast<ExpressionStatement const*>(s)->expression);
            out += ')';
            break;
        case NodeType::BlockStatement:
            out += "(block";
            statements(static_cast<BlockStatement const*>(s)->body);
            out += ')';
            break;
        case NodeType::EmptyStatement:
            out += "(empty)";
            break;
        case NodeType::DebuggerStatement:
            out += "(debugger)";
            break;
        case NodeType::IfStatement: {
            auto const* branch = static_cast<IfStatement const*>(s);
            out += "(if ";
            expression(branch->test);
            out += ' ';
            statement(branch->consequent);
            if (branch->alternate) {
                out += ' ';
                statement(branch->alternate);
            }
            out += ')';
            break;
        }
        case NodeType::ForStatement: {
            auto const* loop = static_cast<ForStatement const*>(s);
            out += "(for ";
            if (loop->init)
                statement(loop->init);
            else
                out += '-';
            out += ' ';
            if (loop->test)
                expression(loop->test);
            else
                out += '-';
            out += ' ';
            if (loop->update)
                expression(loop->update);
            else
                out += '-';
            out += ' ';
            statement(loop->body);
            out += ')';
            break;
        }
        case NodeType::ForInStatement: {
            auto const* loop = static_cast<ForInStatement const*>(s);
            out += "(for-in ";
            if (loop->declaration)
                declarators(*loop->declaration);
            else
                expression(loop->target);
            out += ' ';
            expression(loop->object);
            out += ' ';
            statement(loop->body);
            out += ')';
            break;
        }
        case NodeType::ForOfStatement: {
            auto const* loop = static_cast<ForOfStatement const*>(s);
            out += loop->is_await ? "(for-await-of " : "(for-of ";
            if (loop->declaration)
                declarators(*loop->declaration);
            else
                expression(loop->target);
            out += ' ';
            expression(loop->iterable);
            out += ' ';
            statement(loop->body);
            out += ')';
            break;
        }
        case NodeType::WhileStatement: {
            auto const* loop = static_cast<WhileStatement const*>(s);
            out += "(while ";
            expression(loop->test);
            out += ' ';
            statement(loop->body);
            out += ')';
            break;
        }
        case NodeType::DoWhileStatement: {
            auto const* loop = static_cast<DoWhileStatement const*>(s);
            out += "(do ";
            statement(loop->body);
            out += ' ';
            expression(loop->test);
            out += ')';
            break;
        }
        case NodeType::ReturnStatement:
            out += "(return";
            optional_expression(static_cast<ReturnStatement const*>(s)->argument);
            out += ')';
            break;
        case NodeType::BreakStatement: {
            auto const* jump = static_cast<BreakStatement const*>(s);
            out += "(break";
            if (jump->label) {
                out += ' ';
                name(jump->label);
            }
            out += ')';
            break;
        }
        case NodeType::ContinueStatement: {
            auto const* jump = static_cast<ContinueStatement const*>(s);
            out += "(continue";
            if (jump->label) {
                out += ' ';
                name(jump->label);
            }
            out += ')';
            break;
        }
        case NodeType::ThrowStatement:
            out += "(throw ";
            expression(static_cast<ThrowStatement const*>(s)->argument);
            out += ')';
            break;
        case NodeType::TryStatement: {
            auto const* guard = static_cast<TryStatement const*>(s);
            out += "(try ";
            statement(guard->block);
            if (guard->handler) {
                out += " (catch ";
                if (guard->catch_pattern) {
                    expression(guard->catch_pattern);
                    out += ' ';
                } else if (guard->catch_parameter) {
                    name(guard->catch_parameter);
                    out += ' ';
                }
                statement(guard->handler);
                out += ')';
            }
            if (guard->finalizer) {
                out += " (finally ";
                statement(guard->finalizer);
                out += ')';
            }
            out += ')';
            break;
        }
        case NodeType::SwitchStatement: {
            auto const* dispatch = static_cast<SwitchStatement const*>(s);
            out += "(switch ";
            expression(dispatch->discriminant);
            for (SwitchCase const& clause : dispatch->cases) {
                if (clause.test) {
                    out += " (case ";
                    expression(clause.test);
                } else {
                    out += " (default";
                }
                statements(clause.consequent);
                out += ')';
            }
            out += ')';
            break;
        }
        case NodeType::LabeledStatement: {
            auto const* labelled = static_cast<LabeledStatement const*>(s);
            out += "(label ";
            name(labelled->label);
            out += ' ';
            statement(labelled->body);
            out += ')';
            break;
        }
        case NodeType::WithStatement: {
            auto const* scope = static_cast<WithStatement const*>(s);
            out += "(with ";
            expression(scope->object);
            out += ' ';
            statement(scope->body);
            out += ')';
            break;
        }
        case NodeType::ImportDeclaration: {
            // (import "m" (import-name local)… (with …)?): the import name
            // is default, * or the exporter's own.
            auto const* import = static_cast<ImportDeclaration const*>(s);
            out += "(import ";
            quoted(import->specifier->view());
            for (ImportEntry const& entry : import->entries) {
                out += " (";
                name(entry.import_name);
                out += ' ';
                name(entry.local_name);
                out += ')';
            }
            attributes(import->attributes);
            out += ')';
            break;
        }
        case NodeType::ExportDeclaration: {
            // (export decl) | (export-default expr-or-decl) |
            // (export-names (local exported)…) | (export-from "m" (name
            // exported)…) | (export-star "m" as?).
            auto const* node = static_cast<ExportDeclaration const*>(s);
            switch (node->kind) {
            case ExportDeclaration::Kind::Declaration:
                out += "(export ";
                statement(node->declaration);
                break;
            case ExportDeclaration::Kind::Default:
                out += "(export-default ";
                if (node->declaration)
                    statement(node->declaration);
                else
                    expression(node->expression);
                break;
            case ExportDeclaration::Kind::Named:
                if (node->specifier) {
                    out += "(export-from ";
                    quoted(node->specifier->view());
                } else {
                    out += "(export-names";
                }
                for (ExportSpecifier const& specifier : node->specifiers) {
                    out += " (";
                    name(specifier.local_name);
                    out += ' ';
                    name(specifier.export_name);
                    out += ')';
                }
                attributes(node->attributes);
                break;
            case ExportDeclaration::Kind::Star:
                out += "(export-star ";
                quoted(node->specifier->view());
                if (node->star_as) {
                    out += ' ';
                    name(node->star_as);
                }
                attributes(node->attributes);
                break;
            }
            out += ')';
            break;
        }
        default:
            out += "(?)";
            break;
        }
        --depth;
    }
};

} // namespace

std::string dump_ast(Program const& program)
{
    Dumper dumper;
    if (program.is_module) {
        dumper.out += "(module";
    } else {
        dumper.out += "(program";
        if (program.is_strict)
            dumper.out += " strict";
    }
    dumper.statements(program.body);
    dumper.out += ')';
    std::string out = std::move(dumper.out);
    return out;
}

// ---- dump_scopes ------------------------------------------------------------------

namespace {

char const* scope_kind_name(ScopeInfo::Kind kind)
{
    switch (kind) {
    case ScopeInfo::Kind::Function: return "function";
    case ScopeInfo::Kind::FunctionBody: return "body";
    case ScopeInfo::Kind::Block: return "block";
    case ScopeInfo::Kind::ForHead: return "for-head";
    case ScopeInfo::Kind::Catch: return "catch";
    case ScopeInfo::Kind::ClassName: return "class-name";
    case ScopeInfo::Kind::FunctionName: return "function-name";
    case ScopeInfo::Kind::With: return "with";
    case ScopeInfo::Kind::Program: return "program";
    case ScopeInfo::Kind::Module: return "module";
    case ScopeInfo::Kind::Eval: return "eval";
    }
    return "?";
}

char const* binding_kind_name(BindingKind kind)
{
    switch (kind) {
    case BindingKind::Parameter: return "parameter";
    case BindingKind::Var: return "var";
    case BindingKind::Function: return "function";
    case BindingKind::Let: return "let";
    case BindingKind::Const: return "const";
    case BindingKind::Class: return "class";
    case BindingKind::CatchParameter: return "catch-parameter";
    case BindingKind::FunctionName: return "function-name";
    case BindingKind::Import: return "import";
    case BindingKind::This: return "this";
    case BindingKind::NewTarget: return "new.target";
    case BindingKind::HomeObject: return "home-object";
    case BindingKind::Arguments: return "arguments";
    }
    return "?";
}

struct ScopeDumper {
    std::unordered_map<ScopeInfo const*, std::vector<ScopeInfo const*>> children;
    std::string out;

    void indent(int depth) { out.append(static_cast<std::size_t>(depth) * 2, ' '); }

    template<typename Node>
    void resolution(Node const& node)
    {
        switch (node.resolution) {
        case Resolution::Unresolved:
            out += " unresolved";
            break;
        case Resolution::Local:
            out += " local slot " + std::to_string(node.slot);
            break;
        case Resolution::Scoped:
            out += " scoped hops " + std::to_string(node.hops) + " slot " + std::to_string(node.slot);
            break;
        case Resolution::Dynamic:
            out += " dynamic";
            break;
        }
    }

    void reference(Expression const& node, int depth)
    {
        indent(depth);
        out += "reference ";
        switch (node.type) {
        case NodeType::Identifier: {
            auto const& identifier = static_cast<Identifier const&>(node);
            out += utf8_from_utf16(identifier.name->view());
            resolution(identifier);
            break;
        }
        case NodeType::ThisExpression:
            out += "this";
            resolution(static_cast<ThisExpression const&>(node));
            break;
        case NodeType::NewTargetExpression:
            out += "new.target";
            resolution(static_cast<NewTargetExpression const&>(node));
            break;
        case NodeType::SuperMember:
            out += "super";
            resolution(static_cast<SuperMember const&>(node));
            break;
        default:
            out += "?";
            break;
        }
        out += '\n';
    }

    void scope(ScopeInfo const& info, int depth)
    {
        indent(depth);
        bool const is_function = info.kind == ScopeInfo::Kind::Function && info.function;
        if (is_function && info.function->is_arrow) {
            out += "arrow";
        } else {
            out += scope_kind_name(info.kind);
            if (is_function)
                out += ' ' + (info.function->name ? utf8_from_utf16(info.function->name->view()) : std::string("(anonymous)"));
        }
        if (is_function && info.function->lazy)
            out += " lazy";
        if (info.dynamic)
            out += " dynamic";
        if (info.materializes)
            out += " materializes";
        if (info.environment_size)
            out += " env " + std::to_string(info.environment_size);
        out += '\n';
        for (ScopeInfo::Binding const& binding : info.bindings) {
            indent(depth + 1);
            out += binding_kind_name(binding.kind);
            if (binding.name && binding.kind != BindingKind::Arguments)
                out += ' ' + utf8_from_utf16(binding.name->view());
            if (binding.captured)
                out += " captured";
            out += " slot " + std::to_string(binding.slot) + '\n';
        }
        for (Expression const* node : info.references)
            reference(*node, depth + 1);
        auto const found = children.find(&info);
        if (found == children.end())
            return;
        for (ScopeInfo const* child : found->second)
            scope(*child, depth + 1);
    }
};

}

std::string dump_scopes(Program const& program)
{
    ScopeDumper dumper;
    std::vector<ScopeInfo const*> detached;
    for (ScopeInfo const& info : program.scopes()) {
        if (info.parent)
            dumper.children[info.parent].push_back(&info);
        else if (&info != program.scope)
            detached.push_back(&info);
    }
    for (auto& [parent, list] : dumper.children)
        std::stable_sort(list.begin(), list.end(), [](ScopeInfo const* a, ScopeInfo const* b) { return a->start < b->start; });
    if (program.scope)
        dumper.scope(*program.scope, 0);
    // A scope the tree lost its parent for is a fault in the resolution;
    // shown, so that a test sees it.
    for (ScopeInfo const* info : detached) {
        dumper.out += "detached ";
        dumper.scope(*info, 0);
    }
    return std::move(dumper.out);
}

}
