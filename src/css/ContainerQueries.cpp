#include "css/ContainerQueries.h"

#include <cmath>
#include <limits>
#include <span>
#include <string_view>

namespace sashfold::css {

namespace {

using Values = std::span<ComponentValue const>;
using Kind = ContainerQuery::Kind;
using Op = ContainerQuery::Op;

bool ascii_ci_equal(std::string_view a, std::string_view b)
{
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        char x = a[i];
        char y = b[i];
        if (x >= 'A' && x <= 'Z')
            x = static_cast<char>(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z')
            y = static_cast<char>(y - 'A' + 'a');
        if (x != y)
            return false;
    }
    return true;
}

std::string lower(std::string_view text)
{
    std::string out(text);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

bool is_ident(ComponentValue const& value, std::string_view word)
{
    return value.is_token(Token::Type::Ident) && ascii_ci_equal(value.token().value, word);
}

bool is_delim(ComponentValue const& value, char32_t delim)
{
    return value.is_token(Token::Type::Delim) && value.token().delim == delim;
}

// The values that are not whitespace (or comments, which the tokenizer
// already dropped).
std::vector<ComponentValue const*> significant(Values values)
{
    std::vector<ComponentValue const*> out;
    for (ComponentValue const& value : values) {
        if (!value.is_token(Token::Type::Whitespace))
            out.push_back(&value);
    }
    return out;
}

bool is_paren_block(ComponentValue const& value)
{
    return value.is_block() && value.block().open == Token::Type::OpenParen;
}

bool is_size_feature_name(std::string_view name)
{
    return name == "width" || name == "height" || name == "inline-size" || name == "block-size" || name == "aspect-ratio"
        || name == "orientation";
}

ContainerQuery unknown()
{
    return ContainerQuery { Kind::Unknown, {}, {}, {}, {} };
}

// A comparison read at the start of `rest` (<, <=, >, >=, =): the operator
// and how many values it took.
std::optional<std::pair<Op, std::size_t>> comparison_at(std::vector<ComponentValue const*> const& rest, std::size_t at)
{
    if (at >= rest.size())
        return std::nullopt;
    bool const equals_next = at + 1 < rest.size() && is_delim(*rest[at + 1], U'=');
    if (is_delim(*rest[at], U'<'))
        return equals_next ? std::pair { Op::Le, std::size_t { 2 } } : std::pair { Op::Lt, std::size_t { 1 } };
    if (is_delim(*rest[at], U'>'))
        return equals_next ? std::pair { Op::Ge, std::size_t { 2 } } : std::pair { Op::Gt, std::size_t { 1 } };
    if (is_delim(*rest[at], U'='))
        return std::pair { Op::Eq, std::size_t { 1 } };
    return std::nullopt;
}

Op flipped(Op op)
{
    switch (op) {
    case Op::Lt: return Op::Gt;
    case Op::Le: return Op::Ge;
    case Op::Gt: return Op::Lt;
    case Op::Ge: return Op::Le;
    case Op::Eq: return Op::Eq;
    }
    return op;
}

std::vector<ComponentValue> copied(std::vector<ComponentValue const*> const& values, std::size_t from, std::size_t to)
{
    std::vector<ComponentValue> out;
    for (std::size_t i = from; i < to; ++i)
        out.push_back(*values[i]);
    return out;
}

// <size-feature> (mediaqueries-4 §3's <mf-plain>, <mf-boolean>, <mf-range>
// with the container's features): nullopt when the parenthesized values
// are no feature at all, an Unknown node when they name one this level
// does not have.
std::optional<ContainerQuery> size_feature(Values inside)
{
    std::vector<ComponentValue const*> const items = significant(inside);
    if (items.empty())
        return std::nullopt;
    ContainerQuery query;
    query.kind = Kind::Size;
    // (name)
    if (items.size() == 1 && items[0]->is_token(Token::Type::Ident)) {
        query.feature = lower(items[0]->token().value);
        return is_size_feature_name(query.feature) ? query : unknown();
    }
    // (name: value)
    if (items.size() >= 3 && items[0]->is_token(Token::Type::Ident) && items[1]->is_token(Token::Type::Colon)) {
        std::string name = lower(items[0]->token().value);
        Op op = Op::Eq;
        if (name.starts_with("min-")) {
            name.erase(0, 4);
            op = Op::Ge;
        } else if (name.starts_with("max-")) {
            name.erase(0, 4);
            op = Op::Le;
        }
        if (!is_size_feature_name(name) || (op != Op::Eq && name == "orientation"))
            return unknown();
        query.feature = name;
        query.comparisons.push_back({ op, copied(items, 2, items.size()) });
        return query;
    }
    // (name op value), (value op name), (value op name op value)
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (!items[i]->is_token(Token::Type::Ident) || !is_size_feature_name(lower(items[i]->token().value)))
            continue;
        query.feature = lower(items[i]->token().value);
        if (query.feature == "orientation")
            return unknown();
        if (i == 0) {
            std::optional<std::pair<Op, std::size_t>> const op = comparison_at(items, 1);
            if (!op || 1 + op->second >= items.size())
                return unknown();
            query.comparisons.push_back({ op->first, copied(items, 1 + op->second, items.size()) });
            return query;
        }
        // value op name [op value]: the operator before the name ends at i.
        std::size_t op_start = i - 1;
        if (op_start > 0 && is_delim(*items[op_start], U'=') && !is_delim(*items[op_start - 1], U'=')
            && (is_delim(*items[op_start - 1], U'<') || is_delim(*items[op_start - 1], U'>')))
            --op_start;
        std::optional<std::pair<Op, std::size_t>> const before = comparison_at(items, op_start);
        if (!before || op_start == 0 || op_start + before->second != i)
            return unknown();
        query.comparisons.push_back({ flipped(before->first), copied(items, 0, op_start) });
        if (i + 1 == items.size())
            return query;
        std::optional<std::pair<Op, std::size_t>> const after = comparison_at(items, i + 1);
        if (!after || i + 1 + after->second >= items.size())
            return unknown();
        // Both sides point the same way, and neither is an equality.
        bool const less = before->first == Op::Lt || before->first == Op::Le;
        bool const less_after = after->first == Op::Lt || after->first == Op::Le;
        if (before->first == Op::Eq || after->first == Op::Eq || less != less_after)
            return unknown();
        query.comparisons.push_back({ after->first, copied(items, i + 1 + after->second, items.size()) });
        return query;
    }
    return std::nullopt;
}

bool holds_unknown(ContainerQuery const& query)
{
    if (query.kind == Kind::Unknown)
        return true;
    for (ContainerQuery const& part : query.parts) {
        if (holds_unknown(part))
            return true;
    }
    return false;
}

struct Reader {
    bool needs_size = false;
    bool needs_scroll_state = false;
    bool needs_anchored = false;
    std::uint8_t reads = 0;
    enum class In : std::uint8_t { Container, Style, Anchored };

    // <anchored-feature> (css-anchor-position-2 §2.3): fallback, alone or
    // with what it is to be.
    static std::optional<ContainerQuery> anchored_feature(Values inside)
    {
        std::vector<ComponentValue const*> const items = significant(inside);
        if (items.empty() || !is_ident(*items[0], "fallback"))
            return std::nullopt;
        ContainerQuery query;
        query.kind = Kind::Anchored;
        query.feature = "fallback";
        if (items.size() == 1)
            return query;
        if (!items[1]->is_token(Token::Type::Colon))
            return std::nullopt;
        query.fallback = parse_fallback_query({ items.begin() + 2, items.end() });
        if (!query.fallback)
            return std::nullopt;
        return query;
    }

    // <style-feature>: a declaration, or a property's name alone.
    static std::optional<ContainerQuery> style_feature(Values inside)
    {
        std::vector<ComponentValue const*> const items = significant(inside);
        if (items.empty() || !items[0]->is_token(Token::Type::Ident))
            return std::nullopt;
        ContainerQuery query;
        query.kind = Kind::Style;
        query.feature = items[0]->token().value;
        if (!query.feature.starts_with("--"))
            query.feature = lower(query.feature);
        if (items.size() == 1)
            return query;
        if (!items[1]->is_token(Token::Type::Colon))
            return std::nullopt;
        // The value as written, without the whitespace around it.
        std::size_t from = 0;
        while (from < inside.size() && !inside[from].is_token(Token::Type::Colon))
            ++from;
        ++from;
        std::size_t to = inside.size();
        while (from < to && inside[from].is_token(Token::Type::Whitespace))
            ++from;
        while (to > from && inside[to - 1].is_token(Token::Type::Whitespace))
            --to;
        query.style_value = std::vector<ComponentValue>(inside.begin() + static_cast<std::ptrdiff_t>(from),
            inside.begin() + static_cast<std::ptrdiff_t>(to));
        return query;
    }

    // A query-in-parens (or a style-in-parens, inside style()).
    std::optional<ContainerQuery> in_parens(ComponentValue const& value, In in)
    {
        if (value.is_function()) {
            FunctionValue const& function = value.function();
            if (in == In::Container && ascii_ci_equal(function.name, "anchored")) {
                std::optional<ContainerQuery> inner = query(function.values, In::Anchored);
                if (!inner || holds_unknown(*inner))
                    return unknown();
                needs_anchored = true;
                return inner;
            }
            if (in == In::Container && ascii_ci_equal(function.name, "style")) {
                // A style() with anything in it that is no style feature is
                // <general-enclosed> whole, as the shipping engines read it:
                // unknown, whatever an `or` beside the stranger says.
                std::optional<ContainerQuery> inner = query(function.values, In::Style);
                if (inner && !holds_unknown(*inner))
                    return inner;
                return unknown();
            }
            if (in == In::Container && ascii_ci_equal(function.name, "scroll-state")) {
                needs_scroll_state = true;
                return ContainerQuery { Kind::ScrollState, {}, {}, {}, {} };
            }
            return unknown(); // <general-enclosed>
        }
        if (!is_paren_block(value))
            return std::nullopt;
        Values const inside(value.block().values);
        // A condition in parentheses, or (inside style()) a bare feature;
        // else a feature of its own.
        if (std::optional<ContainerQuery> nested = query(inside, in))
            return nested;
        if (in == In::Anchored) {
            if (std::optional<ContainerQuery> feature = anchored_feature(inside))
                return feature;
            return unknown();
        }
        if (in == In::Style) {
            if (std::optional<ContainerQuery> feature = style_feature(inside))
                return feature;
            return unknown();
        }
        if (std::optional<ContainerQuery> feature = size_feature(inside)) {
            if (feature->kind == Kind::Size) {
                needs_size = true;
                std::string const& name = feature->feature;
                reads |= name == "width" ? ContainerCondition::reads_width
                    : name == "height"      ? ContainerCondition::reads_height
                    : name == "inline-size" ? ContainerCondition::reads_inline_size
                    : name == "block-size"  ? ContainerCondition::reads_block_size
                                            : ContainerCondition::reads_both;
            }
            return feature;
        }
        return unknown();
    }

    // not <in-parens> | <in-parens> [ and <in-parens> ]* | <in-parens> [ or <in-parens> ]*;
    // inside style(), a lone <style-feature> too.
    std::optional<ContainerQuery> query(Values values, In in)
    {
        std::vector<ComponentValue const*> const items = significant(values);
        if (items.empty())
            return std::nullopt;
        if (is_ident(*items[0], "not")) {
            if (items.size() != 2)
                return std::nullopt;
            std::optional<ContainerQuery> inner = in_parens(*items[1], in);
            if (!inner)
                return std::nullopt;
            ContainerQuery query;
            query.kind = Kind::Not;
            query.parts.push_back(std::move(*inner));
            return query;
        }
        if (!items[0]->is_function() && !is_paren_block(*items[0]))
            return in == In::Style ? style_feature(values) : in == In::Anchored ? anchored_feature(values) : std::nullopt;
        std::optional<ContainerQuery> first = in_parens(*items[0], in);
        if (!first)
            return std::nullopt;
        if (items.size() == 1)
            return first;
        if (items.size() % 2 == 0)
            return std::nullopt;
        bool const all_and = is_ident(*items[1], "and");
        if (!all_and && !is_ident(*items[1], "or"))
            return std::nullopt;
        ContainerQuery joined;
        joined.kind = all_and ? Kind::And : Kind::Or;
        joined.parts.push_back(std::move(*first));
        for (std::size_t i = 1; i < items.size(); i += 2) {
            if (!is_ident(*items[i], all_and ? "and" : "or"))
                return std::nullopt;
            std::optional<ContainerQuery> next = in_parens(*items[i + 1], in);
            if (!next)
                return std::nullopt;
            joined.parts.push_back(std::move(*next));
        }
        return joined;
    }
};

std::optional<ContainerCondition> condition(Values values)
{
    std::vector<ComponentValue const*> const items = significant(values);
    if (items.empty())
        return std::nullopt;
    ContainerCondition condition;
    std::size_t start = 0;
    if (items[0]->is_token(Token::Type::Ident) && !is_ident(*items[0], "not")) {
        std::string_view const name = items[0]->token().value;
        for (std::string_view const reserved :
            { "none", "and", "or", "default", "initial", "inherit", "unset", "revert", "revert-layer" }) {
            if (ascii_ci_equal(name, reserved))
                return std::nullopt;
        }
        condition.name = name;
        start = 1;
        // A name alone asks nothing: the shipping engines and the tests
        // read the query as required.
        if (items.size() == 1)
            return std::nullopt;
    }
    // The query: everything after the name, whitespace and all.
    std::size_t from = 0;
    if (start == 1) {
        while (&values[from] != items[0])
            ++from;
        ++from;
    }
    Reader reader;
    std::optional<ContainerQuery> query = reader.query(values.subspan(from), Reader::In::Container);
    if (!query)
        return std::nullopt;
    condition.query = std::move(*query);
    condition.needs_size = reader.needs_size;
    condition.needs_scroll_state = reader.needs_scroll_state;
    condition.needs_anchored = reader.needs_anchored;
    condition.reads = reader.reads;
    return condition;
}

QueryTruth truth(bool value)
{
    return value ? QueryTruth::True : QueryTruth::False;
}

std::optional<double> ratio_of(std::vector<ComponentValue> const& values)
{
    std::vector<ComponentValue const*> const items = significant(values);
    auto const number = [](ComponentValue const& value) -> std::optional<double> {
        if (!value.is_token(Token::Type::Number) || value.token().numeric_value < 0)
            return std::nullopt;
        return value.token().numeric_value;
    };
    if (items.size() == 1)
        return number(*items[0]);
    if (items.size() == 3 && is_delim(*items[1], U'/')) {
        std::optional<double> const a = number(*items[0]);
        std::optional<double> const b = number(*items[2]);
        if (!a || !b)
            return std::nullopt;
        if (*b == 0)
            return *a == 0 ? std::optional<double>() : std::numeric_limits<double>::infinity();
        return *a / *b;
    }
    return std::nullopt;
}

QueryTruth compare(double have, Op op, double want)
{
    // A query's lengths come out of arithmetic in floats; a hair's
    // difference is no difference.
    double const epsilon = 1e-3;
    switch (op) {
    case Op::Lt: return truth(have < want - epsilon);
    case Op::Le: return truth(have <= want + epsilon);
    case Op::Gt: return truth(have > want + epsilon);
    case Op::Ge: return truth(have >= want - epsilon);
    case Op::Eq: return truth(std::fabs(have - want) <= epsilon);
    }
    return QueryTruth::Unknown;
}

QueryTruth size(ContainerQuery const& query, ContainerProbe const& probe)
{
    if (!probe.size)
        return QueryTruth::Unknown;
    double const width = static_cast<double>(probe.size->width);
    double const height = static_cast<double>(probe.size->height);
    std::string const& name = query.feature;
    // Which axis a feature reads, and whether the container answers it: an
    // inline-size container has no block size to give.
    bool const reads_width = name == "width" || (name == "inline-size" && !probe.vertical) || (name == "block-size" && probe.vertical);
    bool const reads_height = name == "height" || (name == "inline-size" && probe.vertical) || (name == "block-size" && !probe.vertical);
    if (probe.inline_only) {
        bool const inline_axis = (reads_width && !probe.vertical) || (reads_height && probe.vertical);
        if (!inline_axis)
            return QueryTruth::Unknown;
    }
    if (name == "orientation") {
        if (query.comparisons.empty())
            return QueryTruth::True;
        std::vector<ComponentValue const*> const items = significant(query.comparisons.front().value);
        if (items.size() != 1)
            return QueryTruth::Unknown;
        if (is_ident(*items[0], "portrait"))
            return truth(height >= width);
        if (is_ident(*items[0], "landscape"))
            return truth(width > height);
        return QueryTruth::Unknown;
    }
    bool const ratio = name == "aspect-ratio";
    double const have = ratio ? (height == 0 ? std::numeric_limits<double>::infinity() : width / height)
        : reads_width ? width
                      : height;
    if (query.comparisons.empty())
        return truth(ratio ? width != 0 && height != 0 : have != 0);
    QueryTruth result = QueryTruth::True;
    for (ContainerQuery::Comparison const& comparison : query.comparisons) {
        std::optional<double> const want = ratio ? ratio_of(comparison.value) : probe.length ? probe.length(comparison.value) : std::nullopt;
        if (!want)
            return QueryTruth::Unknown;
        QueryTruth const one = compare(have, comparison.op, *want);
        if (one == QueryTruth::False)
            result = QueryTruth::False;
    }
    return result;
}

}

std::optional<std::vector<ContainerCondition>> parse_container_prelude(std::vector<ComponentValue> const& prelude)
{
    std::vector<ContainerCondition> conditions;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= prelude.size(); ++i) {
        if (i < prelude.size() && !prelude[i].is_token(Token::Type::Comma))
            continue;
        std::optional<ContainerCondition> one = condition(Values(prelude).subspan(start, i - start));
        if (!one)
            return std::nullopt;
        conditions.push_back(std::move(*one));
        start = i + 1;
    }
    if (conditions.empty())
        return std::nullopt;
    return conditions;
}

QueryTruth evaluate(ContainerQuery const& query, ContainerProbe const& probe)
{
    switch (query.kind) {
    case Kind::Not: {
        QueryTruth const inner = evaluate(query.parts.front(), probe);
        return inner == QueryTruth::Unknown ? inner : truth(inner == QueryTruth::False);
    }
    case Kind::And: {
        QueryTruth result = QueryTruth::True;
        for (ContainerQuery const& part : query.parts) {
            QueryTruth const one = evaluate(part, probe);
            if (one == QueryTruth::False)
                return one;
            if (one == QueryTruth::Unknown)
                result = one;
        }
        return result;
    }
    case Kind::Or: {
        QueryTruth result = QueryTruth::False;
        for (ContainerQuery const& part : query.parts) {
            QueryTruth const one = evaluate(part, probe);
            if (one == QueryTruth::True)
                return one;
            if (one == QueryTruth::Unknown)
                result = one;
        }
        return result;
    }
    case Kind::Size:
        return size(query, probe);
    case Kind::Style:
        return probe.style ? probe.style(query.feature, query.style_value ? &*query.style_value : nullptr) : QueryTruth::Unknown;
    case Kind::Anchored:
        return probe.anchored ? probe.anchored(query.fallback ? &*query.fallback : nullptr) : QueryTruth::Unknown;
    case Kind::ScrollState:
    case Kind::Unknown:
        return QueryTruth::Unknown;
    }
    return QueryTruth::Unknown;
}

}
