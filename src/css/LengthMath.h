#pragma once

// Lengths that only layout can work out: min(), max(), clamp(), round() and
// the like with a percentage on one side and a length on the other
// (css-values-4 §10). Which is larger depends on what the percentage is of,
// so the expression is kept and worked when that is known.
//
// Expressions are kept once each in a table that only grows, named by
// number: a LengthPercent stays a few plain bytes, two equal expressions
// have equal numbers, and reading one takes no lock.

#include <cstdint>
#include <optional>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sashfold::css {

// The functions that work a value out of others: calc(), min(), round(),
// sin() and the rest, by a name in any case.
bool is_math_function(std::string_view name);

struct LengthExpression {
    enum class Op : std::uint8_t {
        Leaf, // px + percent of the base
        Sum,
        Scale, // the one argument times `factor`
        Min,
        Max,
        RoundNearest, // the first to a multiple of the second
        RoundUp,
        RoundDown,
        RoundToZero,
        Mod,
        Rem,
        Abs,
        Hypot,
        // anchor() and anchor-size() (css-anchor-position-1 §2.2, §3.1):
        // `query` names what is asked, the one argument (if any) the
        // fallback when the anchor cannot answer.
        Anchor,
        AnchorSize,
    };
    Op op = Op::Leaf;
    float px = 0;
    float percent = 0;
    float factor = 1;
    std::vector<std::uint32_t> arguments = {};
    std::uint32_t query = 0;
    bool operator==(LengthExpression const&) const = default;
};

// What an anchor() or anchor-size() asks: of which anchor (no name: the
// box's default anchor), which side or which size.
struct AnchorQuery {
    enum class Side : std::uint8_t { Top, Right, Bottom, Left, Start, End, SelfStart, SelfEnd, Center, Inside, Outside, Percent };
    enum class Size : std::uint8_t { None, Width, Height, Block, Inline, SelfBlock, SelfInline };
    std::string name;
    // The shadow root whose sheet named it, null for the document's: the
    // name is tree-scoped (css-scoping-1 §3.5).
    void const* tree = nullptr;
    Side side = Side::Top;
    float percent = 0;
    bool percent_in_calc = false; // the percentage was written calc(…), and is written so again
    Size size = Size::None;
    bool operator==(AnchorQuery const&) const = default;
};
std::optional<std::uint32_t> keep_anchor_query(AnchorQuery query);
AnchorQuery const& anchor_query(std::uint32_t id);
// The query as CSS writes it, in the function's own name.
std::string anchor_query_text(AnchorQuery const& query, bool size);

// Who answers the queries while a box is placed (layout, per thread): the
// distance in px, or nullopt when the anchor cannot answer. Unset, none can.
class AnchorAnswers {
public:
    virtual ~AnchorAnswers() = default;
    virtual std::optional<float> answer(AnchorQuery const& query, bool size) const = 0;
};
void set_anchor_answers(AnchorAnswers const* answers);
AnchorAnswers const* anchor_answers();
// Whether a query met since the last call had no answer and no fallback:
// the property that asked is then invalid (an inset is auto). Clears it.
bool anchor_failed();

// What the anchor functions of a placed box came to (css-anchor-position-1
// §2.2, §3.1), by property: top, right, bottom, left, width, height,
// min-width, max-width, min-height, max-height, then the four margins. A
// property that asked and failed is invalid at computed-value time.
struct AnchorSettled {
    std::uint16_t asked = 0;
    std::uint16_t failed = 0;
    // The ones an anchor answered; one that asked, was not answered and did
    // not fail is what its fallbacks say.
    std::uint16_t answered = 0;
    float px[14] = {};
    bool operator==(AnchorSettled const&) const = default;
};

// Whether an expression asks an anchor anything.
bool expression_reads_anchor(std::uint32_t expression);
// Each anchor query an expression asks, in the order written.
void expression_queries(std::uint32_t expression, std::function<void(AnchorQuery const&, bool size)> const& visit);
// The same expression with each query changed by `change` (a flip).
std::uint32_t expression_with_queries(std::uint32_t expression, std::function<AnchorQuery(AnchorQuery)> const& change);

// The same expression with each query replaced by its fallback, and whether
// what is left is a length and a percentage alone: those, in that order.
std::uint32_t expression_without_queries(std::uint32_t expression);
std::optional<std::pair<float, float>> plain_expression(std::uint32_t expression);
// `a` times `of_a` and `b` times `of_b`, added.
std::optional<std::uint32_t> mixed_expression(std::uint32_t a, float of_a, std::uint32_t b, float of_b);

// The number of an expression, never 0; nullopt when the table is full.
std::optional<std::uint32_t> keep_expression(LengthExpression expression);

// Its value in px, percentages taken of `base`.
float resolve_expression(std::uint32_t expression, float base);

// As CSS writes it, the px of a leaf written by `px`.
std::string expression_text(std::uint32_t expression, std::function<std::string(float)> const& px,
    std::function<std::string(float)> const& number);

// The same operators on two plain numbers.
float apply_rounding(LengthExpression::Op op, float value, float step);

}
