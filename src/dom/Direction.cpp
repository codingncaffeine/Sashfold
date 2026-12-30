#include "dom/Direction.h"

#include "core/Bidi.h"
#include "core/Unicode.h"
#include "dom/Forms.h"

#include <optional>

namespace sashfold::dom {

namespace {

using Found = std::optional<Directionality>;

// The first character with a strong direction. (No isolate is stepped over,
// as a paragraph's own first character is found: the standard reads every
// character.)
Found text_direction(std::string_view text)
{
    for (char32_t const code_point : decode_utf8(text, true)) {
        switch (strong_direction(code_point)) {
        case StrongDirection::Ltr: return Directionality::Ltr;
        case StrongDirection::Rtl: return Directionality::Rtl;
        case StrongDirection::None: break;
        }
    }
    return std::nullopt;
}

// The controls whose value is what they show, and so what dir=auto reads.
bool reads_direction_from_value(Element const& element)
{
    if (element.is_html("textarea"))
        return true;
    if (!element.is_html("input"))
        return false;
    std::string const type = forms::input_type(element);
    for (std::string_view const one : { "hidden", "text", "search", "tel", "url", "email", "password", "submit", "reset", "button" }) {
        if (type == one)
            return true;
    }
    return false;
}

// What is inside an element but answers for itself: another direction's
// text, or text that is not the element's to show.
bool stands_apart(Element const& element)
{
    return element.is_html("bdi") || element.is_html("script") || element.is_html("style") || element.is_html("textarea")
        || dir_state(element) != DirState::None;
}

ShadowRoot const* shadow_tree_of(Element const& slot)
{
    Node const& root = slot.root();
    return slot.is_slot() && root.is_shadow_root() ? static_cast<ShadowRoot const*>(&root) : nullptr;
}

// "The contained text auto directionality".
Found contained_direction(Node const& node)
{
    for (Node const* const child : node.children()) {
        if (child->is_text()) {
            if (Found const found = text_direction(static_cast<Text const&>(*child).data))
                return found;
            continue;
        }
        if (!child->is_element())
            continue;
        auto const& element = static_cast<Element const&>(*child);
        if (stands_apart(element))
            continue;
        if (ShadowRoot const* const tree = shadow_tree_of(element))
            return directionality(tree->host());
        if (Found const found = contained_direction(element))
            return found;
    }
    return std::nullopt;
}

// "The auto directionality".
Found auto_direction(Element const& element)
{
    if (reads_direction_from_value(element)) {
        std::string const value = forms::control_value(element);
        if (Found const found = text_direction(value))
            return found;
        return value.empty() ? Found() : Directionality::Ltr;
    }
    if (shadow_tree_of(element) != nullptr && !element.assigned_nodes().empty()) {
        for (Node const* const node : element.assigned_nodes()) {
            Found found;
            if (node->is_text())
                found = text_direction(static_cast<Text const&>(*node).data);
            else if (node->is_element() && !stands_apart(static_cast<Element const&>(*node)))
                found = contained_direction(*node);
            if (found)
                return found;
        }
        return std::nullopt;
    }
    return contained_direction(element);
}

}

DirState dir_state(Element const& element)
{
    if (!element.is_html())
        return DirState::None;
    Attr const* const written = element.find_attribute("dir");
    if (!written)
        return DirState::None;
    std::string const value = forms::attribute_lower(element, "dir");
    return value == "ltr" ? DirState::Ltr : value == "rtl" ? DirState::Rtl : value == "auto" ? DirState::Auto : DirState::None;
}

bool reads_direction_from_content(Element const& element)
{
    DirState const state = dir_state(element);
    return state == DirState::Auto || (state == DirState::None && element.is_html("bdi"));
}

Directionality directionality(Element const& given)
{
    for (Element const* element = &given;;) {
        switch (dir_state(*element)) {
        case DirState::Ltr: return Directionality::Ltr;
        case DirState::Rtl: return Directionality::Rtl;
        case DirState::Auto: return auto_direction(*element).value_or(Directionality::Ltr);
        case DirState::None: break;
        }
        if (element->is_html("bdi"))
            return auto_direction(*element).value_or(Directionality::Ltr);
        if (element->is_html("input") && forms::input_type(*element) == "tel")
            return Directionality::Ltr;
        // (A shadow root's children take after its host, and a slotted
        // element after its parent, not the slot that shows it.)
        Node const* const above = element->parent();
        if (above == nullptr)
            return Directionality::Ltr;
        if (above->is_shadow_root())
            element = &static_cast<ShadowRoot const*>(above)->host();
        else if (above->is_element())
            element = static_cast<Element const*>(above);
        else
            return Directionality::Ltr;
    }
}

}
