#pragma once

// ::selection (css-pseudo-4 §3): the selected text of a laid-out page drawn
// as the page's own rules ask. The runs the selection covers are cut at its
// ends, and the selected parts take the highlight's color, background,
// decorations and shadow. A page with no such rule is left as it is: the
// window draws its own selection over it.

#include "css/StyleResolver.h"
#include "layout/Layout.h"

#include <cstdint>
#include <functional>
#include <optional>

namespace sashfold::layout {

// A place in the document: a node, and an offset in it in UTF-16 units for
// text, in children for anything else.
struct SelectionEnd {
    dom::Node const* node = nullptr;
    std::uint32_t offset = 0;
};

using HighlightStyleOf = std::function<std::optional<css::HighlightStyle>(dom::Element const&)>;

// The two ends come in either order. Returns whether anything was restyled.
bool style_selection(LayoutResult& page, SelectionEnd a, SelectionEnd b, HighlightStyleOf const& style_of);

}
