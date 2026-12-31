#include "css/LengthMath.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <memory>
#include <mutex>
#include <cstdio>
#include <unordered_map>

namespace sashfold::css {

namespace {

using Op = LengthExpression::Op;

constexpr std::size_t chunk_size = 256;
constexpr std::size_t chunk_count = 4096;
using Chunk = std::array<LengthExpression, chunk_size>;

struct Table {
    // Written under the lock, each slot before its number is given out.
    std::array<std::atomic<Chunk*>, chunk_count> chunks {};
    std::mutex mutex;
    std::unordered_multimap<std::size_t, std::uint32_t> by_hash;
    std::uint32_t count = 1; // 0 names none
};

// Never taken down: a page's thread may still read it as the program ends.
Table& table()
{
    static Table* const kept = new Table;
    return *kept;
}

LengthExpression const& expression_at(std::uint32_t id)
{
    return (*table().chunks[id / chunk_size].load(std::memory_order_acquire))[id % chunk_size];
}

std::size_t hash_of(LengthExpression const& e)
{
    std::size_t seed = static_cast<std::size_t>(e.op);
    auto const add = [&seed](std::size_t value) { seed ^= value + 0x9E3779B9u + (seed << 6) + (seed >> 2); };
    for (float const value : { e.px, e.percent, e.factor })
        add(std::bit_cast<std::uint32_t>(value));
    for (std::uint32_t const argument : e.arguments)
        add(argument);
    add(e.query);
    return seed;
}

}

bool is_math_function(std::string_view name)
{
    static constexpr std::string_view names[] = { "calc", "min", "max", "clamp", "round", "mod", "rem", "sin", "cos", "tan", "asin",
        "acos", "atan", "atan2", "pow", "sqrt", "hypot", "log", "exp", "abs", "sign", "progress" };
    auto const same = [](char a, char b) { return (a >= 'A' && a <= 'Z' ? a + 32 : a) == b; };
    return std::any_of(std::begin(names), std::end(names),
        [&](std::string_view known) { return std::equal(name.begin(), name.end(), known.begin(), known.end(), same); });
}

std::optional<std::uint32_t> keep_expression(LengthExpression expression)
{
    Table& kept = table();
    std::size_t const hash = hash_of(expression);
    std::lock_guard const lock(kept.mutex);
    auto const [first, last] = kept.by_hash.equal_range(hash);
    for (auto it = first; it != last; ++it) {
        if (expression_at(it->second) == expression)
            return it->second;
    }
    std::uint32_t const id = kept.count;
    if (id >= chunk_size * chunk_count)
        return std::nullopt;
    std::atomic<Chunk*>& chunk = kept.chunks[id / chunk_size];
    if (!chunk.load(std::memory_order_relaxed))
        chunk.store(new Chunk, std::memory_order_release);
    (*chunk.load(std::memory_order_relaxed))[id % chunk_size] = std::move(expression);
    kept.by_hash.emplace(hash, id);
    ++kept.count;
    return id;
}

float apply_rounding(Op op, float value, float step)
{
    if (op == Op::Mod || op == Op::Rem) {
        if (step == 0 || std::isinf(value))
            return std::nanf("");
        if (std::isinf(step))
            return op == Op::Mod && value != 0 && std::signbit(value) != std::signbit(step) ? std::nanf("") : value;
        float const left = std::fmod(value, step);
        return op == Op::Mod && left != 0 && std::signbit(left) != std::signbit(step) ? left + step : left;
    }
    step = std::fabs(step);
    if (step == 0)
        return std::nanf("");
    float const ratio = value / step;
    switch (op) {
    case Op::RoundUp: return std::ceil(ratio) * step;
    case Op::RoundDown: return std::floor(ratio) * step;
    case Op::RoundToZero: return std::trunc(ratio) * step;
    default: return std::floor(ratio + 0.5f) * step;
    }
}

namespace {

struct Queries {
    std::mutex mutex;
    std::vector<AnchorQuery> kept;
};

Queries& queries()
{
    static Queries* const made = new Queries;
    return *made;
}

thread_local AnchorAnswers const* t_answers = nullptr;
thread_local bool t_failed = false;

}

std::optional<std::uint32_t> keep_anchor_query(AnchorQuery query)
{
    Queries& all = queries();
    std::lock_guard const lock(all.mutex);
    for (std::size_t i = 0; i < all.kept.size(); ++i) {
        if (all.kept[i] == query)
            return static_cast<std::uint32_t>(i);
    }
    if (all.kept.size() >= 1u << 20)
        return std::nullopt;
    all.kept.push_back(std::move(query));
    return static_cast<std::uint32_t>(all.kept.size() - 1);
}

AnchorQuery const& anchor_query(std::uint32_t id)
{
    Queries& all = queries();
    std::lock_guard const lock(all.mutex);
    return all.kept[id];
}

std::string anchor_query_text(AnchorQuery const& query, bool size)
{
    std::string out = query.name;
    auto const add = [&out](std::string const& word) { out += (out.empty() ? "" : " ") + word; };
    if (size) {
        static constexpr char const* sizes[] = { "", "width", "height", "block", "inline", "self-block", "self-inline" };
        if (query.size != AnchorQuery::Size::None)
            add(sizes[static_cast<std::size_t>(query.size)]);
        return out;
    }
    static constexpr char const* sides[] = { "top", "right", "bottom", "left", "start", "end", "self-start", "self-end", "center", "inside", "outside" };
    if (query.side == AnchorQuery::Side::Percent) {
        char text[32];
        std::snprintf(text, sizeof text, query.percent_in_calc ? "calc(%g%%)" : "%g%%", static_cast<double>(query.percent));
        add(text);
    } else {
        add(sides[static_cast<std::size_t>(query.side)]);
    }
    return out;
}

void set_anchor_answers(AnchorAnswers const* answers) { t_answers = answers; }
AnchorAnswers const* anchor_answers() { return t_answers; }

bool anchor_failed()
{
    bool const failed = t_failed;
    t_failed = false;
    return failed;
}

bool expression_reads_anchor(std::uint32_t id)
{
    if (id == 0)
        return false;
    LengthExpression const& e = expression_at(id);
    if (e.op == Op::Anchor || e.op == Op::AnchorSize)
        return true;
    return std::any_of(e.arguments.begin(), e.arguments.end(), [](std::uint32_t argument) { return expression_reads_anchor(argument); });
}

void expression_queries(std::uint32_t id, std::function<void(AnchorQuery const&, bool size)> const& visit)
{
    if (id == 0)
        return;
    LengthExpression const& e = expression_at(id);
    if (e.op == Op::Anchor || e.op == Op::AnchorSize)
        visit(anchor_query(e.query), e.op == Op::AnchorSize);
    // Copied: a visit may keep an expression and move the table.
    std::vector<std::uint32_t> const arguments(e.arguments.begin(), e.arguments.end());
    for (std::uint32_t const argument : arguments)
        expression_queries(argument, visit);
}

std::uint32_t expression_with_queries(std::uint32_t id, std::function<AnchorQuery(AnchorQuery)> const& change)
{
    if (id == 0 || !expression_reads_anchor(id))
        return id;
    LengthExpression e = expression_at(id);
    for (std::uint32_t& argument : e.arguments)
        argument = expression_with_queries(argument, change);
    if (e.op == Op::Anchor || e.op == Op::AnchorSize) {
        if (std::optional<std::uint32_t> const query = keep_anchor_query(change(anchor_query(e.query))))
            e.query = *query;
    }
    return keep_expression(std::move(e)).value_or(id);
}

std::uint32_t expression_without_queries(std::uint32_t id)
{
    if (id == 0 || !expression_reads_anchor(id))
        return id;
    LengthExpression e = expression_at(id);
    if (e.op == Op::Anchor || e.op == Op::AnchorSize)
        return e.arguments.empty() ? 0 : expression_without_queries(e.arguments[0]);
    for (std::uint32_t& argument : e.arguments)
        argument = expression_without_queries(argument);
    return keep_expression(std::move(e)).value_or(id);
}

std::optional<std::pair<float, float>> plain_expression(std::uint32_t id)
{
    if (id == 0)
        return std::pair { 0.0f, 0.0f };
    LengthExpression const& e = expression_at(id);
    if (e.op == Op::Leaf)
        return std::pair { e.px, e.percent };
    if (e.op != Op::Sum && e.op != Op::Scale)
        return std::nullopt;
    std::pair<float, float> all { 0.0f, 0.0f };
    for (std::uint32_t const argument : e.arguments) {
        std::optional<std::pair<float, float>> const one = plain_expression(argument);
        if (!one)
            return std::nullopt;
        float const times = e.op == Op::Scale ? e.factor : 1.0f;
        all.first += one->first * times;
        all.second += one->second * times;
    }
    return all;
}

std::optional<std::uint32_t> mixed_expression(std::uint32_t a, float of_a, std::uint32_t b, float of_b)
{
    // In steps fine enough that none is seen, so that a value which goes
    // from one to the other makes only so many expressions.
    auto const stepped = [](float factor) { return std::round(factor * 4096.0f) / 4096.0f; };
    auto const times = [&](std::uint32_t id, float factor) -> std::optional<std::uint32_t> {
        if (factor == 1)
            return id;
        return keep_expression({ Op::Scale, 0, 0, factor, { id } });
    };
    of_a = stepped(of_a);
    of_b = stepped(of_b);
    if (of_a == 0)
        return times(b, of_b);
    if (of_b == 0)
        return times(a, of_a);
    std::optional<std::uint32_t> const left = times(a, of_a);
    std::optional<std::uint32_t> const right = times(b, of_b);
    return left && right ? keep_expression({ Op::Sum, 0, 0, 1, { *left, *right } }) : std::nullopt;
}

float resolve_expression(std::uint32_t id, float base)
{
    if (id == 0)
        return 0;
    LengthExpression const& e = expression_at(id);
    auto const argument = [&](std::size_t i) { return resolve_expression(e.arguments[i], base); };
    switch (e.op) {
    case Op::Anchor:
    case Op::AnchorSize: {
        if (t_answers) {
            if (std::optional<float> const answer = t_answers->answer(anchor_query(e.query), e.op == Op::AnchorSize))
                return *answer;
        }
        if (!e.arguments.empty())
            return argument(0);
        t_failed = true;
        return 0;
    }
    case Op::Leaf: return e.px + base * e.percent / 100.0f;
    case Op::Sum: {
        float sum = 0;
        for (std::size_t i = 0; i < e.arguments.size(); ++i)
            sum += argument(i);
        return sum;
    }
    case Op::Scale: return argument(0) * e.factor;
    case Op::Min: {
        float least = argument(0);
        for (std::size_t i = 1; i < e.arguments.size(); ++i)
            least = std::min(least, argument(i));
        return least;
    }
    case Op::Max: {
        float most = argument(0);
        for (std::size_t i = 1; i < e.arguments.size(); ++i)
            most = std::max(most, argument(i));
        return most;
    }
    case Op::Abs: return std::fabs(argument(0));
    case Op::Hypot: {
        float sum = 0;
        for (std::size_t i = 0; i < e.arguments.size(); ++i)
            sum += argument(i) * argument(i);
        return std::sqrt(sum);
    }
    default: {
        // A step of nothing rounds to no number, which is 0 to a length.
        float const value = apply_rounding(e.op, argument(0), argument(1));
        return std::isnan(value) ? 0 : value;
    }
    }
}

std::string expression_text(std::uint32_t id, std::function<std::string(float)> const& px,
    std::function<std::string(float)> const& number)
{
    if (id == 0)
        return px(0);
    // `inner` writes a sum without calc() around it: within a function's
    // arguments it needs none.
    std::function<std::string(std::uint32_t, bool)> write = [&](std::uint32_t at, bool inner) -> std::string {
        LengthExpression const& e = expression_at(at);
        auto const sum = [&](std::string const& text) { return inner ? text : "calc(" + text + ")"; };
        auto const call = [&](std::string const& name) {
            std::string out = name;
            for (std::size_t i = 0; i < e.arguments.size(); ++i)
                out += (i ? ", " : "") + write(e.arguments[i], true);
            return out + ")";
        };
        switch (e.op) {
        case Op::Leaf:
            if (e.percent == 0)
                return px(e.px);
            if (e.px == 0)
                return number(e.percent) + "%";
            return sum(number(e.percent) + "% " + (e.px < 0 ? "- " + px(-e.px) : "+ " + px(e.px)));
        case Op::Sum: {
            // Percentages and lengths first, then the rest as written
            // (css-values-4 §10.13's order of a sum's terms).
            std::string out;
            for (bool const leaves : { true, false }) {
                for (std::uint32_t const argument : e.arguments) {
                    if ((expression_at(argument).op == Op::Leaf) == leaves)
                        out += (out.empty() ? "" : " + ") + write(argument, true);
                }
            }
            return sum(out);
        }
        case Op::Scale: {
            LengthExpression const& scaled = expression_at(e.arguments[0]);
            std::string const text = write(e.arguments[0], true);
            bool const wrap = scaled.op == Op::Sum || (scaled.op == Op::Leaf && scaled.px != 0 && scaled.percent != 0);
            return sum(number(e.factor) + " * " + (wrap ? "(" + text + ")" : text));
        }
        case Op::Min: return call("min(");
        case Op::Max: return call("max(");
        case Op::RoundNearest: return call("round(");
        case Op::RoundUp: return call("round(up, ");
        case Op::RoundDown: return call("round(down, ");
        case Op::RoundToZero: return call("round(to-zero, ");
        case Op::Mod: return call("mod(");
        case Op::Rem: return call("rem(");
        case Op::Abs: return call("abs(");
        case Op::Hypot: return call("hypot(");
        case Op::Anchor:
        case Op::AnchorSize: {
            std::string out = std::string(e.op == Op::Anchor ? "anchor(" : "anchor-size(") + anchor_query_text(anchor_query(e.query), e.op == Op::AnchorSize);
            if (!e.arguments.empty())
                out += std::string(out.back() == '(' ? "" : ", ") + write(e.arguments[0], false);
            return out + ")";
        }
        }
        return {};
    };
    return write(id, false);
}

}
