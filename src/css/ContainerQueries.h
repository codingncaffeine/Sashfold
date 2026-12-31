#pragma once

// Container queries (css-conditional-5 §2): the @container prelude read
// into a tree once, and answered for an element against the query
// container its ancestors offer. The answers are three-valued like a media
// query's: a feature the container cannot answer is unknown, and a rule
// applies only when its condition is true.

#include "css/AnchorStyle.h"
#include "css/Parser.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace sashfold::dom {
class Element;
}

namespace sashfold::css {

// A query container's content box as the last layout left it, in device
// px. A container with no box (display: none, never laid out) has none.
struct ContainerSize {
    float width = 0;
    float height = 0;
    bool operator==(ContainerSize const&) const = default;
};
using ContainerSizes = std::unordered_map<dom::Element const*, ContainerSize>;

enum class QueryTruth : std::uint8_t { False, True, Unknown };

struct ContainerQuery {
    enum class Kind : std::uint8_t {
        Not,
        And,
        Or,
        Size, // a size feature: (width > 40em), (min-width: 300px), (orientation: portrait)
        Style, // a style feature inside style(): (--theme: dark), (--flag)
        ScrollState, // scroll-state(...): not answered
        Anchored, // inside anchored(): (fallback), (fallback: flip-block)
        Unknown, // <general-enclosed>: always unknown
    };
    enum class Op : std::uint8_t { Lt, Le, Gt, Ge, Eq };
    struct Comparison {
        Op op = Op::Eq; // feature op value
        std::vector<ComponentValue> value;
    };

    Kind kind = Kind::Unknown;
    std::vector<ContainerQuery> parts; // Not: one, And/Or: two or more
    // Size: the feature, lower case and without its min-/max- prefix (which
    // became a comparison), and up to two comparisons; none in a boolean
    // context. Style: the property, and its value (none in a boolean
    // context).
    std::string feature;
    std::vector<Comparison> comparisons;
    std::optional<std::vector<ComponentValue>> style_value;
    // Anchored: the fallback asked for; none in a boolean context.
    std::optional<FallbackQuery> fallback = std::nullopt;
};

// One <container-condition>: an optional name, then the query.
struct ContainerCondition {
    std::string name;
    std::optional<ContainerQuery> query;
    // What a container must be to be this condition's: a size container
    // when the query has any size feature, a scroll-state one when it asks
    // scroll-state(); and one that can answer every axis the size features
    // read (css-conditional-5 §3: valid for all the features of the query),
    // so a container of the inline axis alone is passed by when any reads
    // the other.
    bool needs_size = false;
    bool needs_scroll_state = false;
    bool needs_anchored = false;
    enum : std::uint8_t {
        reads_width = 1,
        reads_height = 2,
        reads_inline_size = 4,
        reads_block_size = 8,
        reads_both = 16, // aspect-ratio, orientation
    };
    std::uint8_t reads = 0;
    // Whether a size container of the inline axis alone, in a vertical
    // writing mode or not, answers all of it.
    bool inline_axis_answers(bool vertical) const
    {
        return (reads & (reads_both | reads_block_size | (vertical ? reads_width : reads_height))) == 0;
    }
};

// The prelude of an @container rule: one or more conditions, comma
// separated; nullopt when it does not parse, which drops the rule.
std::optional<std::vector<ContainerCondition>> parse_container_prelude(std::vector<ComponentValue> const& prelude);

// What a condition is answered against: the container chosen for it.
struct ContainerProbe {
    // Its content box, when it has one and is a size container; whether
    // only its inline axis may be asked (container-type: inline-size), and
    // whether that axis is vertical (a vertical writing mode).
    std::optional<ContainerSize> size;
    bool inline_only = false;
    bool vertical = false;
    // A length in a query, resolved against the container's own style
    // (its em, its root's rem), in device px; nullopt when the value is no
    // length.
    std::function<std::optional<double>(std::vector<ComponentValue> const&)> length;
    // A style feature: whether the container's computed value of the
    // property equals the value given, or, with none given, is not the
    // property's initial value.
    std::function<QueryTruth(std::string const& property, std::vector<ComponentValue> const* value)> style;
    // Whether the container is in the fallback asked for, or in any.
    std::function<QueryTruth(FallbackQuery const* query)> anchored = nullptr;
};

QueryTruth evaluate(ContainerQuery const& query, ContainerProbe const& probe);

}
