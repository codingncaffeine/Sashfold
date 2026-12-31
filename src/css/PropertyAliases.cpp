#include "css/PropertyAliases.h"

#include <utility>

namespace sashfold::css {

std::optional<std::string_view> property_alias_of(std::string_view name)
{
    // The WHATWG Compatibility Standard's -webkit- aliases (§4), and
    // -webkit-writing-mode and -webkit-text-orientation, which Chrome and
    // Safari read too, for properties this engine reads. The -webkit- names with behavior of their own
    // (line-clamp, box-orient, the mask longhands, appearance) are read
    // where those are.
    static constexpr std::pair<std::string_view, std::string_view> aliases[] = {
        // The gutters' first names, from when only grids had them (css-align-3 §8.4).
        { "grid-column-gap", "column-gap" },
        { "grid-gap", "gap" },
        { "grid-row-gap", "row-gap" },
        { "-webkit-align-content", "align-content" },
        { "-webkit-align-items", "align-items" },
        { "-webkit-align-self", "align-self" },
        { "-webkit-animation", "animation" },
        { "-webkit-animation-delay", "animation-delay" },
        { "-webkit-animation-direction", "animation-direction" },
        { "-webkit-animation-duration", "animation-duration" },
        { "-webkit-animation-fill-mode", "animation-fill-mode" },
        { "-webkit-animation-iteration-count", "animation-iteration-count" },
        { "-webkit-animation-name", "animation-name" },
        { "-webkit-animation-play-state", "animation-play-state" },
        { "-webkit-animation-timing-function", "animation-timing-function" },
        { "-webkit-background-clip", "background-clip" },
        { "-webkit-background-origin", "background-origin" },
        { "-webkit-background-size", "background-size" },
        { "-webkit-border-bottom-left-radius", "border-bottom-left-radius" },
        { "-webkit-border-bottom-right-radius", "border-bottom-right-radius" },
        { "-webkit-border-image", "border-image" },
        { "-webkit-border-radius", "border-radius" },
        { "-webkit-border-top-left-radius", "border-top-left-radius" },
        { "-webkit-border-top-right-radius", "border-top-right-radius" },
        { "-webkit-box-shadow", "box-shadow" },
        { "-webkit-box-sizing", "box-sizing" },
        { "-webkit-column-count", "column-count" },
        { "-webkit-column-gap", "column-gap" },
        { "-webkit-column-rule", "column-rule" },
        { "-webkit-column-rule-color", "column-rule-color" },
        { "-webkit-column-rule-style", "column-rule-style" },
        { "-webkit-column-rule-width", "column-rule-width" },
        { "-webkit-column-span", "column-span" },
        { "-webkit-column-width", "column-width" },
        { "-webkit-columns", "columns" },
        { "-webkit-flex", "flex" },
        { "-webkit-flex-basis", "flex-basis" },
        { "-webkit-flex-direction", "flex-direction" },
        { "-webkit-flex-flow", "flex-flow" },
        { "-webkit-flex-grow", "flex-grow" },
        { "-webkit-flex-shrink", "flex-shrink" },
        { "-webkit-flex-wrap", "flex-wrap" },
        { "-webkit-justify-content", "justify-content" },
        { "-webkit-order", "order" },
        { "-webkit-perspective", "perspective" },
        { "-webkit-ruby-position", "ruby-position" },
        { "-webkit-text-emphasis", "text-emphasis" },
        { "-webkit-text-emphasis-color", "text-emphasis-color" },
        { "-webkit-text-emphasis-position", "text-emphasis-position" },
        { "-webkit-text-emphasis-style", "text-emphasis-style" },
        { "-webkit-text-orientation", "text-orientation" },
        { "-webkit-transition", "transition" },
        { "-webkit-transition-delay", "transition-delay" },
        { "-webkit-transition-duration", "transition-duration" },
        { "-webkit-transition-property", "transition-property" },
        { "-webkit-transition-timing-function", "transition-timing-function" },
        { "-webkit-writing-mode", "writing-mode" },
    };
    for (auto const& [alias, standard] : aliases) {
        if (alias == name)
            return standard;
    }
    return std::nullopt;
}

}
