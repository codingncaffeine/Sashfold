#include "bindings/NodeSupport.h"

// Editing rich text (HTML §6.8 "Editing", Input Events Level 2, and the
// execCommand draft): the editing host a selection is in, the commands that
// change it — text typed or pasted, a character or a word deleted either
// way, a paragraph split, a line broken, the selection replaced — and the
// order a reader's edit is told to the page in: `beforeinput` at the host,
// which may cancel it, the change, then `input`. document.execCommand runs
// the same commands for a script, with `input` alone, as browsers do.
//
// The commands keep to what browsers make of a typed edit, so that an
// editor that reads the DOM back finds what it would find in them: a new
// paragraph is the block it was split from, or a <div> (the default
// paragraph separator); an empty block holds a <br> so it keeps a line; a
// typed space next to another or at a line's edge is a no-break space, made
// an ordinary one again when a letter follows.

#include "core/Unicode.h"
#include "dom/Dom.h"
#include "dom/Forms.h"
#include "css/StyleResolver.h"
#include "html/Serializer.h"

#include <algorithm>
#include <cstdio>
#include <functional>
#include <optional>
#include <chrono>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::bindings {

namespace {

struct Point {
    dom::Node* node = nullptr;
    std::uint32_t offset = 0;
};

std::string lowered_ascii(std::string text)
{
    for (char& c : text)
        c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return text;
}

constexpr char16_t no_break_space = 0x00A0;

dom::Element* parent_element_of(dom::Node const& node)
{
    dom::Node* const parent = node.parent();
    return parent && parent->is_element() ? static_cast<dom::Element*>(parent) : nullptr;
}

dom::Element* element_of(dom::Node& node)
{
    return node.is_element() ? static_cast<dom::Element*>(&node) : parent_element_of(node);
}

// The elements a paragraph is (the HTML elements whose default display is a
// block or a list item): what Enter splits and Backspace at a start joins.
bool is_block(dom::Node const& node)
{
    if (!node.is_element())
        return false;
    auto const& element = static_cast<dom::Element const&>(node);
    if (!element.is_html())
        return false;
    static constexpr std::string_view blocks[] = { "address", "article", "aside", "blockquote", "body", "center", "dd", "details",
        "dialog", "dir", "div", "dl", "dt", "fieldset", "figcaption", "figure", "footer", "form", "h1", "h2", "h3", "h4", "h5", "h6",
        "header", "hgroup", "hr", "li", "listing", "main", "menu", "nav", "ol", "p", "pre", "section", "summary", "table", "tbody",
        "td", "tfoot", "th", "thead", "tr", "ul", "xmp", "html" };
    return std::find(std::begin(blocks), std::end(blocks), element.local_name()) != std::end(blocks);
}

// A node with no text of its own that still takes room on a line: a
// picture, a field, a rule, a line break.
bool is_atomic(dom::Node const& node)
{
    if (!node.is_element())
        return false;
    auto const& element = static_cast<dom::Element const&>(node);
    static constexpr std::string_view atoms[] = { "br", "img", "input", "textarea", "select", "button", "video", "audio", "canvas",
        "iframe", "embed", "object", "hr", "svg", "math", "meter", "progress" };
    return std::find(std::begin(atoms), std::end(atoms), element.local_name()) != std::end(atoms);
}

bool is_br(dom::Node const& node)
{
    return node.is_element() && static_cast<dom::Element const&>(node).is_html("br");
}

bool is_list(dom::Node const& node)
{
    return node.is_element() && (static_cast<dom::Element const&>(node).is_html("ul") || static_cast<dom::Element const&>(node).is_html("ol"));
}

bool is_list_item(dom::Node const& node)
{
    if (!node.is_element())
        return false;
    auto const& element = static_cast<dom::Element const&>(node);
    return element.is_html("li") || element.is_html("dt") || element.is_html("dd");
}

// Whether a node may be changed by an edit: in designMode every node of
// the document, otherwise one inside an element contenteditable makes so.
bool is_editable(Realm::Internals& in, dom::Node& node)
{
    if (&node.document() != in.document)
        return false;
    if (in.design_mode)
        return true;
    dom::Element const* const element = element_of(node);
    if (!element)
        return false;
    // The host itself is not editable as a node (its parent is not), but
    // what it holds is.
    return dom::forms::editing_host_editable(*element);
}

// The editing host of a node: the outermost editable element around it, or
// the body in designMode; null for a node nothing makes editable.
dom::Element* editing_host_of(Realm::Internals& in, dom::Node& node)
{
    if (!is_editable(in, node))
        return nullptr;
    if (in.design_mode) {
        dom::Element* const body = body_element(*in.document);
        return body ? body : document_element(*in.document);
    }
    dom::Element* host = element_of(node);
    while (dom::Element* const parent = parent_element_of(*host)) {
        if (!dom::forms::editing_host_editable(*parent))
            break;
        host = parent;
    }
    return host;
}

bool plaintext_only(dom::Element const& host)
{
    dom::Attr const* const attribute = host.find_attribute("contenteditable");
    if (!attribute)
        return false;
    std::string value = attribute->value;
    for (char& c : value)
        c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return value == "plaintext-only";
}

// The block a point is in, inside the host: the host itself when no block
// stands between.
dom::Element* block_of(dom::Node& node, dom::Element& host)
{
    for (dom::Node* at = &node; at && at != &host; at = at->parent()) {
        if (is_block(*at))
            return static_cast<dom::Element*>(at);
    }
    return &host;
}

// The leaves of a block in tree order: its text with data and the atomic
// nodes, the descendants of the blocks inside it left out — they are their
// own paragraphs — and so are those of anything not editable.
void collect_leaves(dom::Node& node, std::vector<dom::Node*>& out, dom::Element const& block)
{
    for (dom::Node* child : node.children()) {
        if (child->is_text()) {
            if (!character_data(*child).empty())
                out.push_back(child);
            continue;
        }
        if (!child->is_element())
            continue;
        if (child != &block && is_block(*child))
            continue;
        if (is_atomic(*child) || !dom::forms::editing_host_editable(static_cast<dom::Element&>(*child))) {
            out.push_back(child);
            continue;
        }
        collect_leaves(*child, out, block);
    }
}

// What a block shows: true when it holds text or an atomic node other than
// a line break at its end.
bool block_has_content(dom::Element& block)
{
    std::vector<dom::Node*> leaves;
    collect_leaves(block, leaves, block);
    for (dom::Node* leaf : leaves) {
        if (!is_br(*leaf))
            return true;
    }
    return false;
}

dom::Element* make_element(Realm::Internals& in, std::string_view name)
{
    return in.document->create<dom::Element>(std::string(dom::ns::html), std::string(name));
}

// A block left with nothing on it keeps its line with a <br>, as one an
// edit emptied does in every browser.
void keep_line(Realm::Internals& in, dom::Element& block)
{
    std::vector<dom::Node*> leaves;
    collect_leaves(block, leaves, block);
    if (!leaves.empty())
        return;
    // A block that holds blocks has their lines, and none of its own.
    for (dom::Node* child : block.children()) {
        if (is_block(*child))
            return;
    }
    pre_insert(in, block, *make_element(in, "br"), nullptr);
}

std::u16string units_of(dom::Node const& node)
{
    return data_units(node);
}

std::uint32_t units_length(dom::Node const& node)
{
    return static_cast<std::uint32_t>(data_units(node).size());
}

// A point where text can be typed: in a Text node, made when the place is
// between nodes — the end of the text before, the start of the text after,
// or a new empty node.
Point text_point(Realm::Internals& in, Point point)
{
    if (point.node->is_text())
        return point;
    std::vector<dom::Node*> const& children = point.node->children();
    if (point.offset > 0 && point.offset <= children.size() && children[point.offset - 1]->is_text())
        return { children[point.offset - 1], units_length(*children[point.offset - 1]) };
    if (point.offset < children.size() && children[point.offset]->is_text())
        return { children[point.offset], 0 };
    dom::Text* const text = in.document->create<dom::Text>();
    dom::Node* const before = point.offset < children.size() ? children[point.offset] : nullptr;
    pre_insert(in, *point.node, *text, before);
    return { text, 0 };
}

// The selection's range, its anchor and focus.
struct Current {
    dom::Range* range = nullptr;
    bool backward = false;
    dom::Element* host = nullptr;
};

std::optional<Current> current_selection(Realm::Internals& in)
{
    Current current;
    if (!selection_range(in, current.range, current.backward))
        return std::nullopt;
    dom::Node* const focus = current.backward ? current.range->start_node : current.range->end_node;
    current.host = editing_host_of(in, *focus);
    if (!current.host)
        return std::nullopt;
    // Both ends must be in the one host.
    dom::Node* const other = current.backward ? current.range->end_node : current.range->start_node;
    if (editing_host_of(in, *other) != current.host)
        return std::nullopt;
    return current;
}

void place_caret(Realm::Internals& in, Point point)
{
    in.realm.set_selection(*point.node, point.offset, *point.node, point.offset);
}

bool collapsed(dom::Range const& range)
{
    return range.start_node == range.end_node && range.start_offset == range.end_offset;
}

// The child of `ancestor` that holds `node` (the node itself when it is one).
dom::Node* child_holding(dom::Node& ancestor, dom::Node& node)
{
    dom::Node* at = &node;
    while (at->parent() && at->parent() != &ancestor)
        at = at->parent();
    return at;
}

// Takes a block out when nothing is left in it, and the blocks around it
// that it leaves empty, below `stop`.
void remove_emptied(Realm::Internals& in, dom::Node& block, dom::Node const& stop, dom::Element const& keep)
{
    dom::Node* gone = &block;
    while (gone->parent() && gone->parent() != &stop && gone->parent()->children().size() == 1 && !is_inclusive_ancestor(*gone->parent(), keep))
        gone = gone->parent();
    if (gone->parent() && gone != &stop && !is_inclusive_ancestor(*gone, keep))
        remove_node(in, *gone);
}

// Two lines made one, where a delete ran from a block into another: what
// the second line holds comes to the end of the first. Two blocks apart
// become one — all that `second` holds moves to the end of `first`, and
// `second` is gone with any ancestor it leaves empty inside the host. A
// block inside the one its line follows gives up its first line alone, and
// stays when more is left in it; a line that follows a block it is not in
// moves into that block.
Point join_blocks(Realm::Internals& in, dom::Element& first, dom::Element& second, dom::Element& host,
    std::function<void(Point const&, bool)> const& unseen_spaces = {})
{
    // A <br> that only kept the second block's line is not wanted.
    std::vector<dom::Node*> second_leaves;
    collect_leaves(second, second_leaves, second);
    if (second_leaves.size() == 1 && is_br(*second_leaves.front()))
        remove_node(in, *second_leaves.front());
    Point join { &first, static_cast<std::uint32_t>(first.children().size()) };
    // One line's nodes, from a node on: up to a line break, which goes, or
    // a block.
    auto const move_line = [&](dom::Node* from, dom::Node& into, dom::Node* before) {
        while (from && !is_block(*from)) {
            dom::Node* const next = next_sibling_of(*from);
            if (is_br(*from)) {
                remove_node(in, *from);
                break;
            }
            pre_insert(in, into, *from, before);
            from = next;
        }
    };
    if (is_inclusive_ancestor(first, second)) {
        // A block inside the run of text it follows (`text<div>more</div>`):
        // its first line comes out, before what holds it.
        dom::Node* const holder = child_holding(first, second);
        join = { &first, holder->index() };
        // A block of one line goes altogether, and what follows it comes
        // onto the line: the spaces its edges hid are not to show there.
        bool one_line = true;
        for (dom::Node* child : second.children()) {
            if (is_block(*child) || (is_br(*child) && next_sibling_of(*child)))
                one_line = false;
        }
        if (one_line && unseen_spaces) {
            unseen_spaces(Point { &second, static_cast<std::uint32_t>(second.children().size()) }, false);
            unseen_spaces(Point { holder->parent(), holder->index() + 1 }, true);
        }
        move_line(second.children().empty() ? nullptr : second.children().front(), first, holder);
        bool empty = true;
        for (dom::Node* child : second.children()) {
            if (!(child->is_text() && character_data(*child).empty()))
                empty = false;
        }
        if (empty)
            remove_emptied(in, second, first, first);
        return join;
    }
    if (is_inclusive_ancestor(second, first)) {
        // The other way round (`<div>text</div>more`): the line that follows
        // is moved in.
        move_line(next_sibling_of(*child_holding(second, first)), first, nullptr);
        keep_line(in, first);
        return join;
    }
    // A list item of several lines gives its first line, and stays an item
    // with the rest.
    if (is_list_item(second)) {
        dom::Node* broken = nullptr;
        for (dom::Node* child : second.children()) {
            if (is_br(*child) && next_sibling_of(*child)) {
                broken = child;
                break;
            }
            if (is_block(*child))
                break;
        }
        if (broken) {
            move_line(second.children().front(), first, nullptr);
            keep_line(in, first);
            return join;
        }
    }
    std::vector<dom::Node*> const children = second.children();
    for (dom::Node* child : children)
        pre_insert(in, first, *child, nullptr);
    remove_emptied(in, second, host, first);
    keep_line(in, first);
    return join;
}

// --- Typing ---------------------------------------------------------------------

bool is_space_unit(char16_t c)
{
    return c == u' ' || c == no_break_space || c == u'\t' || c == u'\n';
}

// The character beside a Text node in its block, past its siblings of
// text (and empty inline elements' edges): a newline at the block's edge or
// at a line break, which is what a space next to it collapses against.
char16_t neighbor_unit(dom::Node& text, bool after)
{
    dom::Node* at = &text;
    while (true) {
        dom::Node* const sibling = after ? next_sibling_of(*at) : (at->index() > 0 ? at->parent()->children()[at->index() - 1] : nullptr);
        if (!sibling) {
            dom::Node* const parent = at->parent();
            if (!parent || is_block(*parent))
                return u'\n';
            at = parent;
            continue;
        }
        if (sibling->is_text()) {
            std::u16string const units = data_units(*sibling);
            if (units.empty()) {
                at = sibling;
                continue;
            }
            return after ? units.front() : units.back();
        }
        if (is_block(*sibling) || is_br(*sibling))
            return u'\n';
        if (is_atomic(*sibling))
            return u'x';
        // An inline element: its text nearest this side.
        std::vector<dom::Node*> inside;
        collect_descendants(*sibling, inside);
        if (!after)
            std::reverse(inside.begin(), inside.end());
        for (dom::Node* node : inside) {
            if (node->is_text() && !character_data(*node).empty()) {
                std::u16string const units = data_units(*node);
                return after ? units.front() : units.back();
            }
        }
        at = sibling;
    }
}

// Text typed at a point: a space where it would collapse away is a no-break
// space, and a no-break space typed before stops being one once a letter
// follows it.
Point insert_text(Realm::Internals& in, Point at, std::u16string_view text, bool preserve_spaces)
{
    dom::Element* const block = block_of(*at.node, *editing_host_of(in, *at.node));
    std::vector<dom::Node*> leaves;
    collect_leaves(*block, leaves, *block);
    dom::Node* const placeholder = leaves.size() == 1 && is_br(*leaves.front()) ? leaves.front() : nullptr;
    Point point = text_point(in, at);
    std::u16string const before = units_of(*point.node);
    std::u16string typed(text);
    if (!preserve_spaces) {
        for (std::size_t i = 0; i < typed.size(); ++i) {
            if (typed[i] != u' ')
                continue;
            char16_t const previous = i > 0 ? typed[i - 1] : point.offset > 0 ? before[point.offset - 1] : neighbor_unit(*point.node, false);
            char16_t const next = i + 1 < typed.size() ? typed[i + 1] : point.offset < before.size() ? before[point.offset] : neighbor_unit(*point.node, true);
            if (is_space_unit(previous) || next == u'\n' || is_space_unit(next))
                typed[i] = no_break_space;
        }
        // "a&nbsp;" + "b": the space before is an ordinary one now.
        if (!typed.empty() && !is_space_unit(typed.front()) && point.offset >= 2 && before[point.offset - 1] == no_break_space
            && !is_space_unit(before[point.offset - 2]))
            replace_data(in, *point.node, point.offset - 1, 1, u" ");
    }
    replace_data(in, *point.node, point.offset, 0, typed);
    Point const after { point.node, point.offset + static_cast<std::uint32_t>(typed.size()) };
    if (placeholder && placeholder->parent())
        remove_node(in, *placeholder);
    return after;
}

// --- Deleting -------------------------------------------------------------------

// The extent of one character before or after a point in a Text node, in
// code units: a surrogate pair together, and a base with the marks that
// combine with it.
std::uint32_t character_extent(std::u16string const& units, std::uint32_t offset, bool forward)
{
    auto const code_point_at = [&](std::uint32_t at, bool after) -> std::pair<char32_t, std::uint32_t> {
        if (after) {
            char16_t const unit = units[at];
            if (unit >= 0xD800 && unit <= 0xDBFF && at + 1 < units.size())
                return { 0x10000 + ((static_cast<char32_t>(unit) - 0xD800) << 10) + (units[at + 1] - 0xDC00u), 2 };
            return { unit, 1 };
        }
        char16_t const unit = units[at - 1];
        if (unit >= 0xDC00 && unit <= 0xDFFF && at >= 2)
            return { 0x10000 + ((static_cast<char32_t>(units[at - 2]) - 0xD800) << 10) + (unit - 0xDC00u), 2 };
        return { unit, 1 };
    };
    std::uint32_t extent = 0;
    if (forward) {
        auto [c, size] = code_point_at(offset, true);
        extent = size;
        while (offset + extent < units.size()) {
            auto const [next, next_size] = code_point_at(offset + extent, true);
            if (!is_combining_mark(next) && next != 0x200D && !(next >= 0xFE00 && next <= 0xFE0F))
                break;
            extent += next_size;
        }
        (void)c;
    } else {
        while (offset - extent > 0) {
            auto const [c, size] = code_point_at(offset - extent, false);
            extent += size;
            if (!is_combining_mark(c) && c != 0x200D && !(c >= 0xFE00 && c <= 0xFE0F))
                break;
        }
    }
    return extent;
}

bool is_word_unit(char16_t unit)
{
    return (unit >= u'0' && unit <= u'9') || (unit >= u'A' && unit <= u'Z') || (unit >= u'a' && unit <= u'z') || unit == u'_'
        || unit == u'\'' || (unit >= 0x00C0 && unit != 0x00D7 && unit != 0x00F7 && !(unit >= 0x2000 && unit <= 0x206F) && unit != 0x3000);
}

// --- What a delete takes --------------------------------------------------------

// The range a Backspace or a Delete with nothing selected takes away, found
// before anything changes so that beforeinput can name it (Input Events
// §4.1 getTargetRanges): a character, a picture or a line break next to the
// caret, or the edge between two blocks, which joins them. What is not
// seen between the caret and the thing deleted is part of the range — the
// spaces a line's edge collapses away, the <br> that only keeps a block's
// last line — so that none of it shows up once its line is gone.

// How a text's white space is laid out (css-text-3 §4.1).
enum class Spaces { Collapse, KeepNewlines, Keep };

Spaces spaces_of(Realm::Internals& in, dom::Node const& text)
{
    dom::Element const* const element = parent_element_of(text);
    if (!element)
        return Spaces::Collapse;
    if (in.hooks.computed_style) {
        if (css::ComputedStyle const* const style = in.hooks.computed_style(*element)) {
            switch (style->white_space) {
            case css::WhiteSpace::Normal:
            case css::WhiteSpace::NoWrap: return Spaces::Collapse;
            case css::WhiteSpace::PreLine: return Spaces::KeepNewlines;
            default: return Spaces::Keep;
            }
        }
    }
    for (dom::Node const* at = element; at && at->is_element(); at = at->parent()) {
        auto const& around = static_cast<dom::Element const&>(*at);
        if (around.is_html("pre") || around.is_html("textarea") || around.is_html("listing") || around.is_html("xmp"))
            return Spaces::Keep;
    }
    return Spaces::Collapse;
}

// One thing met while walking the host's content from a point.
struct Item {
    enum class Kind {
        Edge, // the host's own edge: nothing further
        Unit, // a character of a Text node (a surrogate pair together)
        Atom, // a node taken whole: a picture, a rule, a line break, anything not editable
        Open, // a block's start edge
        Close, // a block's end edge
    };
    Kind kind = Kind::Edge;
    dom::Node* node = nullptr;
    std::uint32_t offset = 0; // a Unit: where it starts in its node
    std::uint32_t size = 0; // a Unit: its code units
    char16_t unit = 0; // a Unit: its first code unit
    Spaces spaces = Spaces::Collapse; // a Unit: its text's white space
};

bool taken_whole(dom::Node const& node)
{
    if (!node.is_element())
        return false;
    return is_atomic(node) || !dom::forms::editing_host_editable(static_cast<dom::Element const&>(node));
}

// The item before a point, the point moved to before it; and after.
Item item_before(Realm::Internals& in, Point& at, dom::Element& host)
{
    while (true) {
        if (at.node->is_text()) {
            if (at.offset > 0) {
                std::u16string const units = units_of(*at.node);
                at.offset = std::min<std::uint32_t>(at.offset, static_cast<std::uint32_t>(units.size()));
                if (at.offset > 0) {
                    std::uint32_t const size = at.offset >= 2 && units[at.offset - 1] >= 0xDC00 && units[at.offset - 1] <= 0xDFFF ? 2 : 1;
                    at.offset -= size;
                    return { Item::Kind::Unit, at.node, at.offset, size, units[at.offset], spaces_of(in, *at.node) };
                }
            }
            at = { at.node->parent(), at.node->index() };
            continue;
        }
        if (at.offset == 0) {
            if (at.node == &host || !at.node->parent())
                return {};
            dom::Node* const left = at.node;
            at = { left->parent(), left->index() };
            if (is_block(*left))
                return { Item::Kind::Open, left };
            continue;
        }
        dom::Node* const child = at.node->children()[at.offset - 1];
        if (child->is_text()) {
            at = { child, units_length(*child) };
            if (at.offset == 0)
                at = { child->parent(), child->index() };
            continue;
        }
        if (!child->is_element()) {
            --at.offset;
            continue;
        }
        if (taken_whole(*child)) {
            --at.offset;
            return { Item::Kind::Atom, child };
        }
        at = { child, static_cast<std::uint32_t>(child->children().size()) };
        if (is_block(*child))
            return { Item::Kind::Close, child };
    }
}

Item item_after(Realm::Internals& in, Point& at, dom::Element& host)
{
    while (true) {
        if (at.node->is_text()) {
            std::u16string const units = units_of(*at.node);
            if (at.offset < units.size()) {
                std::uint32_t const size = at.offset + 1 < units.size() && units[at.offset] >= 0xD800 && units[at.offset] <= 0xDBFF ? 2 : 1;
                Item const item { Item::Kind::Unit, at.node, at.offset, size, units[at.offset], spaces_of(in, *at.node) };
                at.offset += size;
                return item;
            }
            at = { at.node->parent(), at.node->index() + 1 };
            continue;
        }
        if (at.offset >= at.node->children().size()) {
            if (at.node == &host || !at.node->parent())
                return {};
            dom::Node* const left = at.node;
            at = { left->parent(), left->index() + 1 };
            if (is_block(*left))
                return { Item::Kind::Close, left };
            continue;
        }
        dom::Node* const child = at.node->children()[at.offset];
        if (child->is_text()) {
            at = { child, 0 };
            if (units_length(*child) == 0)
                at = { child->parent(), child->index() + 1 };
            continue;
        }
        if (!child->is_element()) {
            ++at.offset;
            continue;
        }
        if (taken_whole(*child)) {
            ++at.offset;
            return { Item::Kind::Atom, child };
        }
        at = { child, 0 };
        if (is_block(*child))
            return { Item::Kind::Open, child };
    }
}

// White space that collapses, and a newline that is kept and breaks its line.
bool collapses(Item const& item)
{
    if (item.kind != Item::Kind::Unit || item.spaces == Spaces::Keep)
        return false;
    if (item.unit == u' ' || item.unit == u'\t' || item.unit == u'\r')
        return true;
    return item.unit == u'\n' && item.spaces == Spaces::Collapse;
}

bool kept_newline(Item const& item)
{
    return item.kind == Item::Kind::Unit && item.unit == u'\n' && item.spaces != Spaces::Collapse;
}

// An atom that ends the line it is on: a line break, a rule, a block that
// is not editable.
bool breaks_line(Item const& item)
{
    return item.kind == Item::Kind::Atom && (is_br(*item.node) || is_block(*item.node));
}

// Whether nothing more is on the line after a point: only white space that
// collapses before the line's end.
bool line_ends_after(Realm::Internals& in, Point at, dom::Element& host)
{
    while (true) {
        Item const item = item_after(in, at, host);
        if (collapses(item))
            continue;
        if (item.kind == Item::Kind::Unit)
            return kept_newline(item);
        if (item.kind == Item::Kind::Atom)
            return breaks_line(item);
        return true;
    }
}

// The same for a <br>: one with nothing after it in its block breaks no
// line, it only keeps the block's last line open.
bool block_ends_after(Realm::Internals& in, Point at, dom::Element& host)
{
    while (true) {
        Item const item = item_after(in, at, host);
        if (collapses(item))
            continue;
        if (item.kind == Item::Kind::Unit)
            return false;
        if (item.kind == Item::Kind::Atom)
            return !is_br(*item.node) && is_block(*item.node);
        return true;
    }
}

// Whether a collapsible white space is seen: not after another, and not at
// either end of its line.
bool space_shows(Realm::Internals& in, Item const& space, dom::Element& host)
{
    Point before { space.node, space.offset };
    Item const previous = item_before(in, before, host);
    if (previous.kind == Item::Kind::Unit) {
        if (collapses(previous) || kept_newline(previous))
            return false;
    } else if (previous.kind != Item::Kind::Atom || breaks_line(previous)) {
        return false;
    }
    return !line_ends_after(in, { space.node, space.offset + space.size }, host);
}

bool shows(Realm::Internals& in, Item const& item, dom::Element& host)
{
    if (collapses(item))
        return space_shows(in, item, host);
    if (item.kind == Item::Kind::Atom && is_br(*item.node))
        return !block_ends_after(in, { item.node->parent(), item.node->index() + 1 }, host);
    return true;
}

// A point moved back, or on, over what is not seen next to it.
Point back_over_unseen_spaces(Realm::Internals& in, Point at, dom::Element& host)
{
    while (true) {
        Point next = at;
        Item const item = item_before(in, next, host);
        if (!collapses(item) || space_shows(in, item, host))
            return at;
        at = next;
    }
}

// The same, over a <br> that breaks no line as well.
Point back_over_unseen(Realm::Internals& in, Point at, dom::Element& host)
{
    while (true) {
        Point next = at;
        Item const item = item_before(in, next, host);
        if (item.kind == Item::Kind::Edge || item.kind == Item::Kind::Open || item.kind == Item::Kind::Close || shows(in, item, host))
            return at;
        at = next;
    }
}

Point on_over_unseen_spaces(Realm::Internals& in, Point at, dom::Element& host)
{
    while (true) {
        Point next = at;
        Item const item = item_after(in, next, host);
        if (!collapses(item) || space_shows(in, item, host))
            return at;
        at = next;
    }
}

struct DeletePlan {
    Point start;
    Point end;
    bool nothing = true; // nothing to delete: the range is the caret
    bool with_unseen_spaces = false; // the spaces not seen at either end are deleted as well
    dom::Element* emptied_list = nullptr; // a list whose one item held nothing: the list is what goes
};


// A range inside one Text node that takes all its text: the inline
// elements that would be left empty go with it — the start out to before
// the outermost of them, the end to after it when the caret was inside.
void take_emptied_inlines(DeletePlan& plan, Point const& caret, dom::Element& host, bool forward)
{
    if (plan.start.node != plan.end.node || !plan.start.node->is_text() || plan.start.offset != 0
        || plan.end.offset != units_length(*plan.end.node))
        return;
    dom::Node* outer = plan.start.node;
    while (true) {
        dom::Node* const parent = outer->parent();
        if (!parent || parent == &host || is_block(*parent) || !parent->is_element())
            break;
        bool alone = true;
        for (dom::Node* sibling : parent->children()) {
            if (sibling != outer && !(sibling->is_text() && character_data(*sibling).empty()))
                alone = false;
        }
        if (!alone)
            break;
        outer = parent;
    }
    if (outer == plan.start.node)
        return;
    bool const caret_inside = is_inclusive_ancestor(*outer, *caret.node);
    plan.start = forward && !caret_inside ? caret : Point { outer->parent(), outer->index() };
    plan.end = !forward && !caret_inside ? caret : Point { outer->parent(), outer->index() + 1 };
}

bool is_table_part(dom::Node const& node)
{
    if (!node.is_element())
        return false;
    auto const& element = static_cast<dom::Element const&>(node);
    for (std::string_view const name : { "table", "caption", "colgroup", "thead", "tbody", "tfoot", "tr", "td", "th" }) {
        if (element.is_html(name))
            return true;
    }
    return false;
}

// Whether a line starts at a point: a block's edge or a line break is the
// last thing before it, past spaces that are not seen.
bool line_starts_before(Realm::Internals& in, Point at, dom::Element& host)
{
    while (true) {
        Item const item = item_before(in, at, host);
        if (collapses(item))
            continue;
        if (item.kind == Item::Kind::Unit)
            return kept_newline(item);
        if (item.kind == Item::Kind::Atom)
            return breaks_line(item);
        return true;
    }
}

// Whether nothing between two points of the host is seen.
bool shows_nothing_between(Realm::Internals& in, Point at, Point const& end, dom::Element& host)
{
    while (compare_points(*at.node, at.offset, *end.node, end.offset) < 0) {
        Item const item = item_after(in, at, host);
        if (item.kind == Item::Kind::Edge)
            return true;
        if (item.kind == Item::Kind::Unit || item.kind == Item::Kind::Atom) {
            Point const after = item.kind == Item::Kind::Unit ? Point { item.node, item.offset + item.size } : Point { item.node->parent(), item.node->index() + 1 };
            if (compare_points(*after.node, after.offset, *end.node, end.offset) <= 0 && shows(in, item, host))
                return false;
        }
    }
    return true;
}

// The list an item is the only one of, when the item holds nothing seen:
// a delete there takes the list away.
dom::Element* list_of_empty_only_item(Realm::Internals& in, dom::Node& inside, dom::Element& host)
{
    dom::Element* const item = block_of(inside, host);
    if (item == &host || !item->is_html("li") || !item->parent() || !is_list(*item->parent()) || item->parent() == &host)
        return nullptr;
    for (dom::Node* sibling : item->parent()->children()) {
        if (sibling != item && sibling->is_element())
            return nullptr;
    }
    if (!shows_nothing_between(in, { item, 0 }, { item, static_cast<std::uint32_t>(item->children().size()) }, host))
        return nullptr;
    for (dom::Node* child : item->children()) {
        if (is_block(*child))
            return nullptr;
    }
    return static_cast<dom::Element*>(item->parent());
}

DeletePlan plan_delete(Realm::Internals& in, Point const& caret, dom::Element& host, bool forward, bool word)
{
    DeletePlan plan { caret, caret, true };
    // In the one item of a list, the item holding nothing: the list goes.
    // (Delete: a list inside a list; one that stands in the host is joined
    // with what follows it, when something does.)
    dom::Element* const emptied_list = list_of_empty_only_item(in, *caret.node, host);
    auto const take_list = [&] {
        plan.nothing = false;
        plan.emptied_list = emptied_list;
        plan.start = { emptied_list->parent(), emptied_list->index() };
        plan.end = { emptied_list->parent(), emptied_list->index() + 1 };
        return plan;
    };
    if (emptied_list && (!forward || is_list(*emptied_list->parent()) || is_list_item(*emptied_list->parent())))
        return take_list();
    Point at = caret;
    bool crossed = false; // a block's edge lies between the caret and here
    std::vector<dom::Node*> entered; // the blocks walked into since
    // Two blocks joined: from the end of what the one shows to the start of
    // what the other shows.
    std::optional<Point> near_break; // Delete: such a <br> before the caret's block ends
    auto const join = [&](Point const& far) {
        // (Delete at a <br> that broke no line begins before the <br> when
        // one of the two blocks holds the other, and at the caret when they
        // stand apart: what the browsers the tests were written against do.)
        dom::Element* const near_block = block_of(*caret.node, host);
        dom::Element* const far_block = block_of(*far.node, host);
        bool const nested = is_inclusive_ancestor(*near_block, *far_block) || is_inclusive_ancestor(*far_block, *near_block);
        Point near = forward ? back_over_unseen_spaces(in, near_break && nested ? *near_break : caret, host) : on_over_unseen_spaces(in, caret, host);
        // An inline element the range would begin at the start of goes
        // with what it holds: the range begins before it.
        while (forward && !near.node->is_text() && near.offset == 0 && near.node != &host && !is_block(*near.node) && near.node->parent())
            near = { near.node->parent(), near.node->index() };
        // The caret on a line of its own that a <br> keeps: the <br> goes too.
        if (!forward) {
            Point after = near;
            Item const next = item_after(in, after, host);
            if (next.kind == Item::Kind::Atom && is_br(*next.node) && !shows(in, next, host) && line_starts_before(in, caret, host))
                near = after;
        }
        plan.nothing = false;
        plan.start = forward ? near : far;
        plan.end = forward ? far : near;
        return plan;
    };
    // A <br> that broke no line, passed on the way to what the other block
    // shows: the range begins before it.
    std::optional<Point> passed_break;
    // The edge of what an item shows that faces the caret.
    auto const facing = [&](Item const& item) {
        if (item.kind == Item::Kind::Unit)
            return Point { item.node, forward ? item.offset : item.offset + item.size };
        return Point { item.node->parent(), item.node->index() + (forward ? 0 : 1) };
    };
    while (true) {
        Point next = at;
        Item const item = forward ? item_after(in, next, host) : item_before(in, next, host);
        if (item.kind == Item::Kind::Edge)
            return emptied_list ? take_list() : plan;
        if (item.kind == Item::Kind::Open || item.kind == Item::Kind::Close) {
            bool const into = forward ? item.kind == Item::Kind::Open : item.kind == Item::Kind::Close;
            // A table and its parts are joined to nothing: the caret's own
            // line goes when it is empty and stands outside the table, and
            // nothing else does.
            if (is_table_part(*item.node)) {
                if (forward && near_break && !line_starts_before(in, caret, host)) {
                    // Delete before a <br> that only ended a line with
                    // something on it: it goes.
                    plan.nothing = false;
                    plan.start = *near_break;
                    plan.end = { near_break->node, near_break->offset + 1 };
                    return plan;
                }
                if (!into || !crossed || forward)
                    return plan;
                Point after = on_over_unseen_spaces(in, caret, host);
                Item const kept = item_after(in, after, host);
                bool const empty_line = line_starts_before(in, caret, host)
                    && (kept.kind != Item::Kind::Unit && (kept.kind != Item::Kind::Atom || (is_br(*kept.node) && !shows(in, kept, host))));
                return empty_line ? join(at) : plan;
            }
            if (into) {
                entered.push_back(item.node);
            } else if (!entered.empty() && entered.back() == item.node) {
                // Through a block with nothing in it: that block is what the
                // caret's is joined to.
                return join(at);
            }
            crossed = true;
            at = next;
            continue;
        }
        if (!shows(in, item, host)) {
            // A <br> alone on its line, in another block: an empty line,
            // which is what goes.
            if (crossed && item.kind == Item::Kind::Atom && is_br(*item.node)
                && line_starts_before(in, { item.node->parent(), item.node->index() }, host))
                return join(next);
            if (crossed && !forward && item.kind == Item::Kind::Atom && is_br(*item.node) && !passed_break)
                passed_break = back_over_unseen_spaces(in, next, host);
            if (!crossed && forward && item.kind == Item::Kind::Atom && is_br(*item.node) && !near_break)
                near_break = Point { item.node->parent(), item.node->index() };
            at = next;
            continue;
        }
        plan.nothing = false;
        bool const rule_ahead = item.kind == Item::Kind::Atom && item.node->is_element() && static_cast<dom::Element&>(*item.node).is_html("hr");
        if (crossed && !rule_ahead)
            return join(passed_break ? *passed_break : facing(item));
        if (item.kind == Item::Kind::Atom) {
            Point const before { item.node->parent(), item.node->index() };
            Point const after { item.node->parent(), item.node->index() + 1 };
            // A line break leaves the spaces before it, which are seen once
            // it is gone; a rule or a block takes what its line's end hid.
            // (Delete takes a rule alone, as the browsers the tests were
            // written against do.)
            bool const rule = breaks_line(item) && !is_br(*item.node);
            plan.start = !rule || forward ? before : back_over_unseen(in, before, host);
            plan.end = breaks_line(item) && !(rule && forward) ? on_over_unseen_spaces(in, after, host) : after;
            if (forward && rule) {
                // A <br> that broke no line before the rule goes with it; the
                // spaces its line's ends hid go too, though the range does
                // not name them.
                if (near_break)
                    plan.start = *near_break;
                plan.with_unseen_spaces = true;
            }
            return plan;
        }
        // A character. Backspace takes one code point, a mark without the
        // letter it sits on; Delete the letter with its marks.
        std::u16string const units = units_of(*item.node);
        std::uint32_t from = item.offset;
        std::uint32_t to = item.offset + item.size;
        if (forward)
            to = item.offset + character_extent(units, item.offset, true);
        if (collapses(item)) {
            // The spaces a line shows as one go together.
            while (to < units.size() && (units[to] == u' ' || units[to] == u'\t' || units[to] == u'\r' || (units[to] == u'\n' && item.spaces == Spaces::Collapse)))
                ++to;
        }
        plan.start = { item.node, from };
        plan.end = { item.node, to };
        if (word) {
            // A word: what is not a letter next to the point, then the
            // word's letters, through the inline elements they are in.
            Point edge = forward ? plan.end : plan.start;
            bool in_word = is_word_unit(item.unit);
            while (true) {
                Point further = edge;
                Item const beyond = forward ? item_after(in, further, host) : item_before(in, further, host);
                if (beyond.kind != Item::Kind::Unit || kept_newline(beyond))
                    break;
                bool const letter = is_word_unit(beyond.unit);
                if (in_word && !letter)
                    break;
                in_word = in_word || letter;
                edge = forward ? Point { beyond.node, beyond.offset + beyond.size } : Point { beyond.node, beyond.offset };
            }
            (forward ? plan.end : plan.start) = edge;
        }
        if (kept_newline(item)) {
            // A line break written as a newline: the spaces its line's
            // edges hid go with it.
            plan.start = back_over_unseen_spaces(in, plan.start, host);
            plan.end = on_over_unseen_spaces(in, plan.end, host);
        }
        // The caret's side of the range is the caret, past what was not
        // seen between the two.
        if (forward) {
            if (compare_points(*caret.node, caret.offset, *plan.start.node, plan.start.offset) < 0 && caret.node == plan.start.node)
                plan.start = caret;
        } else if (compare_points(*caret.node, caret.offset, *plan.end.node, plan.end.offset) > 0 && caret.node == plan.end.node) {
            plan.end = caret;
        }
        // (Not where only text may change: the elements stay as they are.)
        if (!plaintext_only(host))
            take_emptied_inlines(plan, caret, host, forward);
        return plan;
    }
}

// Deletes what the range holds, and joins the blocks it ran across: the
// caret is where it began.
Point delete_range(Realm::Internals& in, dom::Range& range, dom::Element& host, Point const* place = nullptr, bool backward = false)
{
    // Whole cells of a table row selected: the cells stay, emptied.
    if (range.start_node == range.end_node && range.start_node->is_element() && static_cast<dom::Element&>(*range.start_node).is_html("tr")
        && range.start_offset < range.end_offset) {
        Point caret { range.start_node, range.start_offset };
        std::vector<dom::Node*> const cells(range.start_node->children().begin() + range.start_offset, range.start_node->children().begin() + range.end_offset);
        bool first = true;
        for (dom::Node* cell : cells) {
            std::vector<dom::Node*> const inside = cell->children();
            for (dom::Node* child : inside)
                remove_node(in, *child);
            if (cell->is_element() && std::exchange(first, false)) {
                pre_insert(in, *cell, *make_element(in, "br"), nullptr);
                caret = { cell, 0 };
            }
        }
        return caret;
    }
    // From one cell of a table into another: each cell keeps what the range
    // left of it, the cells between are emptied, and nothing is joined.
    auto const cell_of = [&](dom::Node& node) -> dom::Node* {
        for (dom::Node* at = &node; at && at != &host; at = at->parent()) {
            if (at->is_element() && (static_cast<dom::Element&>(*at).is_html("td") || static_cast<dom::Element&>(*at).is_html("th")))
                return at;
        }
        return nullptr;
    };
    if (dom::Node* const first_cell = cell_of(*range.start_node), *const last_cell = cell_of(*range.end_node);
        first_cell != last_cell && (first_cell || last_cell)) {
        Point const start { range.start_node, range.start_offset };
        Point const end { range.end_node, range.end_offset };
        std::vector<dom::Node*> all;
        collect_descendants(host, all);
        std::vector<dom::Node*> whole;
        for (dom::Node* node : all) {
            bool const inside = compare_points(*node->parent(), node->index(), *start.node, start.offset) >= 0
                && compare_points(*node->parent(), node->index() + 1, *end.node, end.offset) <= 0;
            if (!inside)
                continue;
            // What is wholly in the range goes, but for a table's own parts,
            // which stay and are emptied.
            bool const kept = is_table_part(*node);
            bool under_taken = false;
            for (dom::Node* taken : whole)
                under_taken = under_taken || is_inclusive_ancestor(*taken, *node);
            if (!kept && !under_taken)
                whole.push_back(node);
        }
        js::Object* const head = first_cell ? make_live_range(in, *start.node, start.offset, *first_cell, boundary_length(*first_cell)) : nullptr;
        js::Object* const tail = last_cell ? make_live_range(in, *last_cell, 0, *end.node, end.offset) : nullptr;
        for (dom::Node* node : whole) {
            if (node->parent() && !(first_cell && is_inclusive_ancestor(*first_cell, *node)) && !(last_cell && is_inclusive_ancestor(*last_cell, *node)))
                remove_node(in, *node);
        }
        if (head)
            delete_range_contents(in, *live_range_of(js::Value::object(head)));
        if (tail)
            delete_range_contents(in, *live_range_of(js::Value::object(tail)));
        return is_inclusive_ancestor(host, *start.node) ? Point { start.node, std::min(start.offset, boundary_length(*start.node)) } : Point { &host, 0 };
    }
    dom::Element* const start_block = block_of(*range.start_node, host);
    dom::Element* const end_block = block_of(*range.end_node, host);
    // A <br> that only kept the first block's last line, the range starting
    // after it: it would break a line once more follows it.
    dom::Node* kept_line = nullptr;
    if (start_block != end_block && !range.start_node->is_text() && range.start_offset > 0
        && is_br(*range.start_node->children()[range.start_offset - 1])
        && (range.start_offset == range.start_node->children().size() || is_block(*range.start_node->children()[range.start_offset])))
        kept_line = range.start_node->children()[range.start_offset - 1];
    // Whether the range begins on a line with something on it: a line the
    // delete empties is kept, with a <br>; a place between blocks that held
    // no line gets none.
    Point began { range.start_node, range.start_offset };
    bool on_a_line = !line_starts_before(in, began, host);
    if (!on_a_line) {
        Point after = on_over_unseen_spaces(in, began, host);
        Item const next = item_after(in, after, host);
        on_a_line = next.kind == Item::Kind::Unit || (next.kind == Item::Kind::Atom && (is_br(*next.node) || !is_block(*next.node)));
    }
    // A range that leaves a link through its end: the caret is not in the
    // link afterwards, so that what is typed next is not part of it.
    // (A Delete's caret stays where it was, whatever the range begins with.)
    if (place)
        began = *place;
    dom::Node* left_link = nullptr;
    for (dom::Node* at = began.node; at && at != &host; at = at->parent()) {
        if (at->is_element() && static_cast<dom::Element&>(*at).is_html("a") && !is_inclusive_ancestor(*at, *range.end_node))
            left_link = at;
    }
    dom::Node* const ended_in = range.end_node;
    // The first character the range takes, when the range ends in the same
    // text: the formatting around it is what the next letter typed has, so
    // the elements it leaves empty stay, with the caret in them.
    dom::Node* styled_text = nullptr;
    {
        Point at { range.start_node, range.start_offset };
        Item const first = item_after(in, at, host);
        if (first.kind == Item::Kind::Unit && first.node == range.end_node && first.node != range.start_node && first.offset == 0
            && range.end_offset == units_length(*first.node) && first.node->parent() && !is_block(*first.node->parent()) && first.node->parent() != &host)
            styled_text = first.node;
    }
    // Whether the range takes something seen out of the block it begins in.
    bool const takes_from_start_block = start_block != &host
        && !shows_nothing_between(in, { range.start_node, range.start_offset }, { start_block, static_cast<std::uint32_t>(start_block->children().size()) }, host);
    delete_range_contents(in, range);
    // (The range itself is after the first block now when it ran across two.)
    Point caret { range.start_node, range.start_offset };
    bool item_gone = false;
    if (start_block != end_block && start_block != &host && is_list_item(*start_block) && start_block->parent() && end_block->parent()
        && !is_inclusive_ancestor(*start_block, *end_block) && !is_inclusive_ancestor(*end_block, *start_block)) {
        // A list item the range emptied from its start, the range ending in
        // another block: the item goes, and the other block stays what it is.
        std::vector<dom::Node*> leaves;
        collect_leaves(*start_block, leaves, *start_block);
        bool blocks = false;
        for (dom::Node* child : start_block->children())
            blocks = blocks || is_block(*child);
        // (Only for an item of a list deeper in than the emptied one's: two
        // items of lists side by side are joined like any two blocks.)
        auto const depth = [&](dom::Node const& node) {
            int lists = 0;
            for (dom::Node const* at = node.parent(); at && at != &host; at = at->parent())
                lists += is_list(*at) || (at->is_element() && static_cast<dom::Element const&>(*at).is_html("dl")) ? 1 : 0;
            return lists;
        };
        // (When the range emptied the other item too, Backspace keeps the
        // deeper one and Delete the first, as the browsers the tests were
        // written against do.)
        std::vector<dom::Node*> end_leaves;
        collect_leaves(*end_block, end_leaves, *end_block);
        // (And a term emptied before a description gives way to it.)
        bool const term_before_description = start_block->is_html("dt") && end_block->is_html("dd") && !end_leaves.empty();
        if (takes_from_start_block && leaves.empty() && !blocks && is_list_item(*end_block)
            && ((depth(*end_block) > depth(*start_block) && (backward || !end_leaves.empty())) || term_before_description)) {
            remove_emptied(in, *start_block, host, *end_block);
            // The caret goes to what is left of the other block: its start.
            caret = is_inclusive_ancestor(host, *ended_in) ? Point { ended_in, 0 } : Point { range.start_node, range.start_offset };
            item_gone = true;
        }
    }
    if (!item_gone && start_block != end_block && end_block->parent() && is_inclusive_ancestor(host, *end_block)) {
        // The spaces not seen at a point, before it or after: taken out.
        auto const drop_unseen_spaces = [&](Point const& at, bool after) {
            Point const other = after ? on_over_unseen_spaces(in, at, host) : back_over_unseen_spaces(in, at, host);
            if (!other.node->is_text())
                return;
            if (after && (at.node == other.node || !at.node->is_text()))
                replace_data(in, *other.node, at.node == other.node ? at.offset : 0, other.offset - (at.node == other.node ? at.offset : 0), u"");
            else if (!after && (at.node == other.node || !at.node->is_text())) {
                std::uint32_t const end = at.node == other.node ? at.offset : units_length(*other.node);
                replace_data(in, *other.node, other.offset, end - other.offset, u"");
            }
        };
        join_blocks(in, *start_block, *end_block, host, drop_unseen_spaces);
        if (kept_line && kept_line->parent() && next_sibling_of(*kept_line))
            remove_node(in, *kept_line);
        // The caret goes to where the range began, in the first block.
        if (is_inclusive_ancestor(host, *began.node))
            caret = { began.node, std::min(began.offset, boundary_length(*began.node)) };
        if (left_link && left_link->parent() && is_inclusive_ancestor(*left_link, *caret.node)) {
            Point end = caret;
            bool at_end = true;
            for (dom::Node* at = caret.node; at != left_link; at = at->parent()) {
                if (end.offset < boundary_length(*end.node))
                    at_end = false;
                end = { at->parent(), at->index() + 1 };
            }
            if (at_end && end.offset >= boundary_length(*end.node))
                caret = { left_link->parent(), left_link->index() + 1 };
        }
    }
    if (styled_text && styled_text->parent() && is_inclusive_ancestor(host, *styled_text) && units_length(*styled_text) == 0
        && start_block == end_block) {
        caret = { styled_text->parent(), styled_text->index() };
        remove_node(in, *styled_text);
        return caret;
    }
    // An inline element the range ended in and left with nothing goes.
    for (dom::Node* emptied = ended_in; emptied && emptied != &host && emptied->parent() && is_inclusive_ancestor(host, *emptied)
         && !is_inclusive_ancestor(*emptied, *caret.node) && !is_block(*emptied);) {
        bool const nothing = emptied->is_text() ? units_length(*emptied) == 0
                                                : emptied->is_element() && !taken_whole(*emptied) && emptied->children().empty();
        if (!nothing)
            break;
        dom::Node* const parent = emptied->parent();
        remove_node(in, *emptied);
        emptied = parent;
    }
    // Text the delete emptied is not kept as a node.
    if (caret.node->is_text() && units_length(*caret.node) == 0 && caret.node->parent()) {
        dom::Node* const emptied = caret.node;
        caret = { emptied->parent(), emptied->index() };
        remove_node(in, *emptied);
    }
    // (So does a block, or the host, left with nothing in it at all.)
    // An editing host that is not a block (a span that is edited) has the
    // line of the text around it, and gets none of its own.
    bool const inline_host = caret.node == &host && !is_block(host) && !host.is_html("body");
    bool const bare = !caret.node->is_text() && caret.node->children().empty() && (caret.node == &host || is_block(*caret.node))
        && !is_table_part(*caret.node) && !is_list(*caret.node);
    if ((on_a_line || bare) && !inline_host && !caret.node->is_text() && line_starts_before(in, caret, host) && block_ends_after(in, caret, host)) {
        dom::Node* const before = caret.offset < caret.node->children().size() ? caret.node->children()[caret.offset] : nullptr;
        if (!(before && is_br(*before)))
            pre_insert(in, *caret.node, *make_element(in, "br"), before);
    }
    return caret;
}

// A selection's range as a delete takes it: its ends moved in to the first
// and last things it holds, so that it names text where it can.
DeletePlan plan_selection(Realm::Internals& in, dom::Range const& range, dom::Element& host)
{
    DeletePlan plan { { range.start_node, range.start_offset }, { range.end_node, range.end_offset }, false };
    // Whole items of a list, more following them: the items are what goes,
    // and the range names them as it is.
    if (plan.start.node == plan.end.node && is_list(*plan.start.node) && plan.end.offset < plan.start.node->children().size()) {
        bool items = plan.start.offset < plan.end.offset;
        for (std::uint32_t i = plan.start.offset; i < plan.end.offset; ++i)
            items = items && plan.start.node->children()[i]->is_element() && static_cast<dom::Element&>(*plan.start.node->children()[i]).is_html("li");
        if (items)
            return plan;
    }
    // A list with one item that holds nothing, and nothing else seen: the
    // list goes.
    if (shows_nothing_between(in, plan.start, plan.end, host)) {
        Point at = plan.start;
        while (compare_points(*at.node, at.offset, *plan.end.node, plan.end.offset) < 0) {
            Item const item = item_after(in, at, host);
            if (item.kind == Item::Kind::Edge)
                break;
            if (item.kind != Item::Kind::Open || !item.node->is_element() || !static_cast<dom::Element&>(*item.node).is_html("li"))
                continue;
            if (dom::Element* const list = list_of_empty_only_item(in, *item.node, host);
                list && compare_points(*list->parent(), list->index(), *plan.start.node, plan.start.offset) >= 0
                && compare_points(*list->parent(), list->index() + 1, *plan.end.node, plan.end.offset) <= 0) {
                plan.emptied_list = list;
                return plan;
            }
            break;
        }
    }
    auto const before_end = [&](Point const& point) { return compare_points(*point.node, point.offset, *plan.end.node, plan.end.offset) < 0; };
    auto const after_start = [&](Point const& point) { return compare_points(*point.node, point.offset, *plan.start.node, plan.start.offset) > 0; };
    while (!plan.start.node->is_text() && plan.start.offset < plan.start.node->children().size()) {
        dom::Node* const child = plan.start.node->children()[plan.start.offset];
        if (child->is_text() && before_end({ child, 0 })) {
            plan.start = { child, 0 };
            break;
        }
        // (Into a list and its items, and no other element: a paragraph or
        // a span that is selected whole goes whole.)
        if (!(is_list(*child) || is_list_item(*child)) || taken_whole(*child) || !before_end({ child, 0 }))
            break;
        plan.start = { child, 0 };
    }
    while (!plan.end.node->is_text() && plan.end.offset > 0) {
        dom::Node* const child = plan.end.node->children()[plan.end.offset - 1];
        std::uint32_t const length = child->is_text() ? units_length(*child) : static_cast<std::uint32_t>(child->children().size());
        if (child->is_text() && after_start({ child, length })) {
            plan.end = { child, length };
            break;
        }
        if (!(is_list(*child) || is_list_item(*child)) || taken_whole(*child) || !after_start({ child, length }))
            break;
        plan.end = { child, length };
    }
    // A range that runs over the end of a line takes the spaces that end
    // hid, and those the next line's start hides: they would show once the
    // two lines are one. So does the <br> that only kept a last, empty line.
    bool over_a_line_end = block_of(*plan.start.node, host) != block_of(*plan.end.node, host);
    for (Point at = plan.start; !over_a_line_end && compare_points(*at.node, at.offset, *plan.end.node, plan.end.offset) < 0;) {
        Item const item = item_after(in, at, host);
        if (item.kind == Item::Kind::Edge)
            break;
        over_a_line_end = item.kind == Item::Kind::Open || item.kind == Item::Kind::Close || (breaks_line(item) && !is_br(*item.node));
    }
    if (over_a_line_end && !is_table_part(*plan.start.node) && !is_table_part(*plan.end.node)) {
        plan.start = back_over_unseen_spaces(in, plan.start, host);
        plan.end = on_over_unseen_spaces(in, plan.end, host);
        Point after = plan.end;
        Item const next = item_after(in, after, host);
        if (next.kind == Item::Kind::Atom && is_br(*next.node) && !shows(in, next, host) && line_starts_before(in, plan.end, host))
            plan.end = after;
    }
    // An end before the text of a list item, the range beginning in a list
    // deeper in: the end is the start of that text (as the browsers the
    // tests were written against name it).
    auto const depth = [&](dom::Node const& node) {
        int lists = 0;
        for (dom::Node const* at = &node; at && at != &host; at = at->parent())
            lists += is_list(*at) || (at->is_element() && static_cast<dom::Element const&>(*at).is_html("dl")) ? 1 : 0;
        return lists;
    };
    if (!plan.end.node->is_text() && plan.end.offset < plan.end.node->children().size() && plan.end.node->children()[plan.end.offset]->is_text()
        && depth(*plan.start.node) > depth(*plan.end.node))
        plan.end = { plan.end.node->children()[plan.end.offset], 0 };
    return plan;
}

// A space next to where something was deleted that would collapse away
// now, though it was seen before: it becomes a no-break space.
void keep_spaces_seen(Realm::Internals& in, Point const& caret, dom::Element& host)
{
    Point left_at = caret;
    Item const left = item_before(in, left_at, host);
    Point right_at = caret;
    Item const right = item_after(in, right_at, host);
    auto const content = [](Item const& item) {
        return (item.kind == Item::Kind::Unit && !collapses(item) && !kept_newline(item)) || (item.kind == Item::Kind::Atom && !breaks_line(item));
    };
    if (left.kind == Item::Kind::Unit && left.unit == u' ' && collapses(left)) {
        Point further = left_at;
        Item const beyond = item_before(in, further, host);
        if (content(beyond) && (collapses(right) || line_ends_after(in, caret, host))) {
            replace_data(in, *left.node, left.offset, 1, std::u16string(1, no_break_space));
            return;
        }
    }
    if (right.kind == Item::Kind::Unit && right.unit == u' ' && collapses(right)) {
        Point further = right_at;
        Item const beyond = item_after(in, further, host);
        bool const line_starts = left.kind != Item::Kind::Unit ? !(left.kind == Item::Kind::Atom && !breaks_line(left)) : kept_newline(left);
        if (content(beyond) && line_starts)
            replace_data(in, *right.node, right.offset, 1, std::u16string(1, no_break_space));
    }
}

// Deletes what a plan names; the caret goes to where it began.
Point delete_planned(Realm::Internals& in, DeletePlan plan, dom::Element& host, Point const* place = nullptr, bool backward = false)
{
    if (plan.with_unseen_spaces) {
        plan.start = back_over_unseen_spaces(in, plan.start, host);
        plan.end = on_over_unseen_spaces(in, plan.end, host);
    }
    js::Heap::NoCollect const no_collect(in.interpreter.heap());
    if (plan.emptied_list && plan.emptied_list->parent()) {
        // The list gives way to an empty line where it stood: an item of
        // the list around it, or a line of its own.
        dom::Node& parent = *plan.emptied_list->parent();
        dom::Element* const line = make_element(in, "br");
        if (is_list(parent)) {
            dom::Element* const item = make_element(in, "li");
            pre_insert(in, *item, *line, nullptr);
            pre_insert(in, parent, *item, plan.emptied_list);
        } else {
            pre_insert(in, parent, *line, plan.emptied_list);
        }
        remove_node(in, *plan.emptied_list);
        // What else the range held and nobody sees goes too (the spaces
        // around the list).
        if (!is_list(parent)) {
            for (dom::Node* sibling : std::vector<dom::Node*>(parent.children())) {
                if (sibling->is_text() && compare_points(*sibling, 0, *plan.start.node, plan.start.offset) >= 0
                    && sibling->parent() && compare_points(*sibling, units_length(*sibling), *plan.end.node, plan.end.offset) <= 0)
                    remove_node(in, *sibling);
            }
        }
        return { line->parent(), line->index() };
    }
    // From inside a block to just after it, nothing seen in between: the
    // block is an empty line, and goes whole.
    if (dom::Element* const block = block_of(*plan.start.node, host); block != &host && plan.end.node == block->parent()
        && plan.end.offset == block->index() + 1 && plan.start.node == block && plan.start.offset == 0) {
        Point const caret { block->parent(), block->index() };
        remove_node(in, *block);
        return caret;
    }
    js::Object* const object = make_live_range(in, *plan.start.node, plan.start.offset, *plan.end.node, plan.end.offset);
    dom::Range* const range = live_range_of(js::Value::object(object));
    Point caret = delete_range(in, *range, host, place, backward);
    // A list left with no item keeps one, empty.
    if (is_list(*caret.node) && caret.node != &host
        && std::none_of(caret.node->children().begin(), caret.node->children().end(), [](dom::Node* child) { return child->is_element(); })) {
        dom::Element* const item = make_element(in, "li");
        pre_insert(in, *item, *make_element(in, "br"), nullptr);
        pre_insert(in, *caret.node, *item, nullptr);
        return { item, 0 };
    }
    if (caret.node->is_text() || !caret.node->children().empty())
        keep_spaces_seen(in, caret, host);
    return caret;
}

// --- Paragraphs and line breaks -------------------------------------------------

bool is_heading(dom::Element const& element)
{
    std::string const& name = element.local_name();
    return element.is_html() && name.size() == 2 && name[0] == 'h' && name[1] >= '1' && name[1] <= '6';
}

// Enter: the block split at the caret. The part after it is a block of the
// same kind — a <div>, the default paragraph separator, where it would be
// a heading's empty tail or where the text sat in the host with no block
// of its own — and the caret goes to its start.
Point insert_paragraph(Realm::Internals& in, Point at, dom::Element& host)
{
    dom::Element* block = block_of(*at.node, host);
    // An empty list item ends the list: Enter in it leaves the list for a
    // paragraph after it.
    if (block->is_html("li") && !block_has_content(*block) && block->parent() && block->parent()->is_element() && block->parent() != &host
        && is_inclusive_ancestor(host, *block->parent()) && block->parent() != host.parent()) {
        dom::Node* const list = block->parent();
        if (block == list->children().back() && list->parent()) {
            remove_node(in, *block);
            dom::Element* const paragraph = make_element(in, in.default_paragraph_separator);
            pre_insert(in, *list->parent(), *paragraph, next_sibling_of(*list));
            keep_line(in, *paragraph);
            if (list->children().empty())
                remove_node(in, *list);
            return { paragraph, 0 };
        }
    }
    if (block == &host) {
        // Text straight in the host: the run of inline nodes the caret is in
        // is cut, and what follows the caret goes into a <div> of its own.
        // The run ends at the host's next block child.
        std::uint32_t run_end = 0;
        if (at.node == &host) {
            run_end = at.offset;
        } else {
            dom::Node* top = at.node;
            while (top->parent() != &host)
                top = top->parent();
            run_end = top->index() + 1;
        }
        while (run_end < host.children().size() && !is_block(*host.children()[run_end]))
            ++run_end;
        js::Interpreter::Roots const roots(in.interpreter);
        js::Heap::NoCollect const no_collect(in.interpreter.heap());
        js::Object* const range_object = make_live_range(in, *at.node, at.offset, host, run_end);
        dom::Range* const tail = live_range_of(js::Value::object(range_object));
        std::optional<dom::Node*> const fragment = extract_range_contents(in, *tail);
        dom::Element* const paragraph = make_element(in, in.default_paragraph_separator);
        if (fragment)
            pre_insert(in, *paragraph, **fragment, nullptr);
        // Where the run was cut: the extracted range collapsed there.
        dom::Node* after_run = nullptr;
        if (tail->start_node == &host) {
            after_run = tail->start_offset < host.children().size() ? host.children()[tail->start_offset] : nullptr;
        } else {
            dom::Node* top = tail->start_node;
            while (top->parent() && top->parent() != &host)
                top = top->parent();
            after_run = top->parent() == &host ? next_sibling_of(*top) : nullptr;
        }
        pre_insert(in, host, *paragraph, after_run);
        // The text before the caret, empty now, still takes its line.
        bool before_has_content = false;
        for (dom::Node* child : host.children()) {
            if (child == paragraph)
                break;
            if ((child->is_text() && !character_data(*child).empty()) || child->is_element())
                before_has_content = true;
        }
        if (!before_has_content)
            pre_insert(in, host, *make_element(in, "br"), paragraph);
        keep_line(in, *paragraph);
        return { paragraph, 0 };
    }
    // A block: the part from the caret to its end, extracted (the inline
    // elements around the caret cut in two), goes into a copy of it.
    js::Interpreter::Roots const roots(in.interpreter);
    js::Heap::NoCollect const no_collect(in.interpreter.heap());
    js::Object* const range_object = make_live_range(in, *at.node, at.offset, *block, static_cast<std::uint32_t>(block->children().size()));
    dom::Range* const tail = live_range_of(js::Value::object(range_object));
    std::optional<dom::Node*> const fragment = extract_range_contents(in, *tail);
    bool const tail_empty = !fragment || [&] {
        std::vector<dom::Node*> parts;
        collect_descendants(**fragment, parts);
        return std::none_of(parts.begin(), parts.end(), [](dom::Node* node) {
            return (node->is_text() && !character_data(*node).empty()) || (is_atomic(*node) && !is_br(*node));
        });
    }();
    dom::Element* next = nullptr;
    if (is_heading(*block) && tail_empty) {
        next = make_element(in, in.default_paragraph_separator);
    } else {
        next = in.document->create<dom::Element>(block->namespace_uri(), block->local_name());
        // The copy keeps the block's attributes but its id, which one element alone may have.
        for (dom::Attr const& attribute : block->attributes()) {
            if (attribute.local_name != "id")
                set_attribute(in, *next, attribute.local_name, attribute.value);
        }
    }
    if (fragment && !tail_empty)
        pre_insert(in, *next, **fragment, nullptr);
    pre_insert(in, *block->parent(), *next, next_sibling_of(*block));
    keep_line(in, *block);
    keep_line(in, *next);
    // The caret at the start of the new block's first text.
    dom::Node* first = next;
    while (!first->children().empty() && !first->children().front()->is_text() && !is_atomic(*first->children().front()))
        first = first->children().front();
    return { first, 0 };
}

// Shift+Enter, and Enter where only text may be typed: a <br> at the
// caret, and a second one when nothing follows it on its line, so that the
// new line shows.
Point insert_line_break(Realm::Internals& in, Point at, dom::Element& host)
{
    dom::Element* const block = block_of(*at.node, host);
    if (at.node->is_text()) {
        std::uint32_t const length = units_length(*at.node);
        if (at.offset == 0)
            at = { at.node->parent(), at.node->index() };
        else if (at.offset >= length)
            at = { at.node->parent(), at.node->index() + 1 };
        else {
            split_text(in, static_cast<dom::Text&>(*at.node), at.offset);
            at = { at.node->parent(), at.node->index() + 1 };
        }
    }
    dom::Node* const before = at.offset < at.node->children().size() ? at.node->children()[at.offset] : nullptr;
    dom::Element* const br = make_element(in, "br");
    pre_insert(in, *at.node, *br, before);
    Point const caret { br->parent(), br->index() + 1 };
    std::vector<dom::Node*> leaves;
    collect_leaves(*block, leaves, *block);
    if (!leaves.empty() && leaves.back() == br)
        pre_insert(in, *br->parent(), *make_element(in, "br"), next_sibling_of(*br));
    return caret;
}

// --- Formatting -----------------------------------------------------------------

// The nearest element of one of `names` around a node, inside the host.
dom::Element* formatting_ancestor(dom::Node& node, dom::Element& host, std::initializer_list<std::string_view> names)
{
    for (dom::Node* at = &node; at && at != &host; at = at->parent()) {
        if (!at->is_element())
            continue;
        auto* const element = static_cast<dom::Element*>(at);
        for (std::string_view const name : names) {
            if (element->is_html(name))
                return element;
        }
    }
    return nullptr;
}

struct InlineStyle {
    std::string_view command;
    std::string_view tag; // what wraps the selection
    std::initializer_list<std::string_view> names; // the elements that already give the style
};

constexpr InlineStyle inline_styles[] = {
    { "bold", "b", { "b", "strong" } },
    { "italic", "i", { "i", "em" } },
    { "underline", "u", { "u", "ins" } },
    { "strikethrough", "strike", { "s", "strike", "del" } },
    { "subscript", "sub", { "sub" } },
    { "superscript", "sup", { "sup" } },
};

InlineStyle const* inline_style(std::string_view command)
{
    for (InlineStyle const& style : inline_styles) {
        if (style.command == command)
            return &style;
    }
    return nullptr;
}

// Bold and the rest: off where the selection's start already has it (the
// element unwrapped), else the selection wrapped in the style's element.
bool toggle_inline(Realm::Internals& in, Current const& current, InlineStyle const& style)
{
    dom::Range& range = *current.range;
    if (collapsed(range))
        return false;
    if (dom::Element* const already = formatting_ancestor(*range.start_node, *current.host, style.names)) {
        dom::Node* const parent = already->parent();
        std::vector<dom::Node*> const children = already->children();
        for (dom::Node* child : children)
            pre_insert(in, *parent, *child, already);
        remove_node(in, *already);
        return true;
    }
    // Text is raised or lowered, never both: the one gives way to the other.
    std::string_view const opposite = style.tag == "sub" ? "sup" : style.tag == "sup" ? "sub" : "";
    if (dom::Element* const other = opposite.empty() ? nullptr : formatting_ancestor(*range.start_node, *current.host, { opposite })) {
        dom::Element* const wrapper = make_element(in, style.tag);
        std::vector<dom::Node*> const children = other->children();
        for (dom::Node* child : children)
            pre_insert(in, *wrapper, *child, nullptr);
        pre_insert(in, *other->parent(), *wrapper, other);
        remove_node(in, *other);
        in.realm.set_selection(*wrapper, 0, *wrapper, static_cast<std::uint32_t>(wrapper->children().size()));
        return true;
    }
    js::Interpreter::Roots const roots(in.interpreter);
    js::Heap::NoCollect const no_collect(in.interpreter.heap());
    std::optional<dom::Node*> const fragment = extract_range_contents(in, range);
    if (!fragment)
        return false;
    dom::Element* const wrapper = make_element(in, style.tag);
    pre_insert(in, *wrapper, **fragment, nullptr);
    insert_at_range(in, range, *wrapper);
    in.realm.set_selection(*wrapper, 0, *wrapper, static_cast<std::uint32_t>(wrapper->children().size()));
    return true;
}

// The caret put back where it was after its block's children moved to a
// new block: a Text node moves whole, so a point in one is still good; any
// other goes to the new block's start.
void restore_caret(Realm::Internals& in, Point caret, dom::Element& block)
{
    if (caret.node->is_text() && is_inclusive_ancestor(block, *caret.node))
        place_caret(in, caret);
    else
        place_caret(in, { &block, 0 });
}

// formatBlock: the block around the caret given another name ("h1",
// "<p>", "blockquote").
bool format_block(Realm::Internals& in, Current const& current, std::string value)
{
    if (value.size() > 2 && value.front() == '<' && value.back() == '>')
        value = value.substr(1, value.size() - 2);
    for (char& c : value)
        c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    static constexpr std::string_view allowed[] = { "address", "dd", "div", "dt", "h1", "h2", "h3", "h4", "h5", "h6", "p", "pre",
        "blockquote", "li" };
    if (std::find(std::begin(allowed), std::end(allowed), value) == std::end(allowed))
        return false;
    dom::Range& range = *current.range;
    Point const caret { range.start_node, range.start_offset };
    dom::Element* block = block_of(*range.start_node, *current.host);
    dom::Element* const renamed = make_element(in, value);
    if (block == current.host) {
        // Text straight in the host: wrapped whole.
        std::vector<dom::Node*> const children = block->children();
        for (dom::Node* child : children)
            pre_insert(in, *renamed, *child, nullptr);
        pre_insert(in, *block, *renamed, nullptr);
    } else {
        std::vector<dom::Node*> const children = block->children();
        for (dom::Node* child : children)
            pre_insert(in, *renamed, *child, nullptr);
        pre_insert(in, *block->parent(), *renamed, block);
        remove_node(in, *block);
    }
    keep_line(in, *renamed);
    restore_caret(in, caret, *renamed);
    return true;
}

// Lists: the block around the caret made an item of a new list of the kind,
// or, already in one, taken out of it.
bool toggle_list(Realm::Internals& in, Current const& current, std::string_view kind)
{
    dom::Element* const host = current.host;
    Point const caret { current.range->start_node, current.range->start_offset };
    dom::Element* const block = block_of(*current.range->start_node, *host);
    if (block->is_html("li") && block->parent() && block->parent()->is_element()
        && static_cast<dom::Element*>(block->parent())->is_html(kind)) {
        dom::Node* const list = block->parent();
        dom::Element* const paragraph = make_element(in, in.default_paragraph_separator);
        std::vector<dom::Node*> const children = block->children();
        for (dom::Node* child : children)
            pre_insert(in, *paragraph, *child, nullptr);
        pre_insert(in, *list->parent(), *paragraph, next_sibling_of(*list));
        remove_node(in, *block);
        if (list->children().empty())
            remove_node(in, *list);
        keep_line(in, *paragraph);
        restore_caret(in, caret, *paragraph);
        return true;
    }
    dom::Element* const list = make_element(in, kind);
    dom::Element* const item = make_element(in, "li");
    pre_insert(in, *list, *item, nullptr);
    if (block == host) {
        std::vector<dom::Node*> const children = host->children();
        for (dom::Node* child : children)
            pre_insert(in, *item, *child, nullptr);
        pre_insert(in, *host, *list, nullptr);
    } else {
        std::vector<dom::Node*> const children = block->children();
        for (dom::Node* child : children)
            pre_insert(in, *item, *child, nullptr);
        pre_insert(in, *block->parent(), *list, block);
        remove_node(in, *block);
    }
    keep_line(in, *item);
    restore_caret(in, caret, *item);
    return true;
}

// --- Alignment, indentation, links, colors and fonts ----------------------------

// The blocks a selection reaches into, in document order: each block that
// holds a leaf inside it, and the start's block at least.
std::vector<dom::Element*> blocks_in(Current const& current)
{
    dom::Range const& range = *current.range;
    dom::Element& host = *current.host;
    std::vector<dom::Element*> blocks { block_of(*range.start_node, host) };
    std::vector<dom::Node*> all;
    collect_descendants(host, all);
    for (dom::Node* node : all) {
        bool const leaf = (node->is_text() && !character_data(*node).empty()) || is_atomic(*node);
        if (!leaf)
            continue;
        if (compare_points(*node, 0, *range.end_node, range.end_offset) >= 0 && !(node == range.end_node))
            continue;
        if (compare_points(*node, boundary_length(*node), *range.start_node, range.start_offset) <= 0 && node != range.start_node)
            continue;
        dom::Element* const block = block_of(*node, host);
        if (std::find(blocks.begin(), blocks.end(), block) == blocks.end())
            blocks.push_back(block);
    }
    return blocks;
}

// The run of inline nodes straight in the host around a node, wrapped in a
// new element of the name: what alignment and indentation take as the
// paragraph when the text has no block of its own.
dom::Element* wrap_host_run(Realm::Internals& in, dom::Element& host, dom::Node& inside, std::string_view name)
{
    dom::Node* top = &inside;
    while (top->parent() && top->parent() != &host)
        top = top->parent();
    std::uint32_t from = top == &host ? 0 : top->index();
    std::uint32_t to = top == &host ? 0 : from + 1;
    while (from > 0 && !is_block(*host.children()[from - 1]))
        --from;
    while (to < host.children().size() && !is_block(*host.children()[to]))
        ++to;
    dom::Element* const wrapper = make_element(in, name);
    std::vector<dom::Node*> const run(host.children().begin() + from, host.children().begin() + to);
    dom::Node* const before = to < host.children().size() ? host.children()[to] : nullptr;
    pre_insert(in, host, *wrapper, before);
    for (dom::Node* node : run)
        pre_insert(in, *wrapper, *node, nullptr);
    keep_line(in, *wrapper);
    return wrapper;
}

// Sets one declaration of an element's style attribute, the rest kept.
void set_style_declaration(Realm::Internals& in, dom::Element& element, std::string_view property, std::string const& value)
{
    std::string kept;
    if (dom::Attr const* const style = element.find_attribute("style")) {
        std::size_t from = 0;
        std::string const& text = style->value;
        while (from < text.size()) {
            std::size_t const end = std::min(text.find(';', from), text.size());
            std::string declaration = text.substr(from, end - from);
            std::size_t const colon = declaration.find(':');
            std::string name = colon == std::string::npos ? declaration : declaration.substr(0, colon);
            std::erase_if(name, [](char c) { return c == ' ' || c == '\t'; });
            if (!name.empty() && lowered_ascii(name) != property) {
                while (!declaration.empty() && declaration.front() == ' ')
                    declaration.erase(0, 1);
                kept += declaration + "; ";
            }
            from = end + 1;
        }
    }
    // Written as a declaration block is serialized (CSSOM §6.7.2).
    set_attribute(in, element, "style", kept + std::string(property) + ": " + value + ";");
}

std::string_view alignment_name(std::string_view command)
{
    if (command == "justifycenter")
        return "center";
    if (command == "justifyright")
        return "right";
    if (command == "justifyfull")
        return "justify";
    return "left";
}

bool justify(Realm::Internals& in, Current const& current, std::string_view align)
{
    Point const caret { current.range->start_node, current.range->start_offset };
    Point const focus { current.range->end_node, current.range->end_offset };
    for (dom::Element* block : blocks_in(current)) {
        // A block that already shows the alignment is left as it is.
        if (css::ComputedStyle const* const style = in.hooks.computed_style ? in.hooks.computed_style(*block) : nullptr) {
            bool const rtl = style->direction == css::Direction::Rtl;
            std::string_view shown;
            switch (style->text_align) {
            case css::TextAlign::Center: shown = "center"; break;
            case css::TextAlign::Justify: shown = "justify"; break;
            case css::TextAlign::Right: shown = "right"; break;
            case css::TextAlign::Left: shown = "left"; break;
            case css::TextAlign::End: shown = rtl ? "left" : "right"; break;
            default: shown = rtl ? "right" : "left"; break;
            }
            if (shown == align)
                continue;
        }
        if (block == current.host)
            block = wrap_host_run(in, *current.host, *current.range->start_node, "div");
        set_style_declaration(in, *block, "text-align", std::string(align));
    }
    if (caret.node->parent() && focus.node->parent())
        in.realm.set_selection(*caret.node, caret.offset, *focus.node, focus.offset);
    return true;
}

// The alignment of the block the selection starts in, as queryCommandValue
// tells it: left, right, center or justify.
std::string alignment_of_block(Realm::Internals& in, dom::Element& block);

std::string alignment_of(Realm::Internals& in, Current const& current)
{
    return alignment_of_block(in, *block_of(*current.range->start_node, *current.host));
}

std::string alignment_of_block(Realm::Internals& in, dom::Element& block)
{
    css::ComputedStyle const* const style = in.hooks.computed_style ? in.hooks.computed_style(block) : nullptr;
    if (!style)
        return "left";
    bool const rtl = style->direction == css::Direction::Rtl;
    switch (style->text_align) {
    case css::TextAlign::Center: return "center";
    case css::TextAlign::Justify: return "justify";
    case css::TextAlign::Right: return "right";
    case css::TextAlign::Left: return "left";
    case css::TextAlign::End: return rtl ? "left" : "right";
    default: return rtl ? "right" : "left";
    }
}

// Indent: the blocks wrapped in a <blockquote> together. Outdent: a block
// in a <blockquote> taken out of it, the blockquote split around it.
bool indent(Realm::Internals& in, Current const& current)
{
    // A caret straight in the host between two blocks is in no paragraph.
    if (collapsed(*current.range) && current.range->start_node == current.host) {
        auto const& children = current.host->children();
        std::uint32_t const at = current.range->start_offset;
        auto const inline_at = [&](std::uint32_t index) {
            return index < children.size() && !is_block(*children[index]);
        };
        if (!inline_at(at) && (at == 0 || !inline_at(at - 1)))
            return true;
    }
    std::vector<dom::Element*> blocks = blocks_in(current);
    Point const caret { current.range->start_node, current.range->start_offset };
    Point const focus { current.range->end_node, current.range->end_offset };
    if (blocks.size() == 1 && blocks.front() == current.host) {
        wrap_host_run(in, *current.host, *current.range->start_node, "blockquote");
    } else {
        dom::Element* const quote = make_element(in, "blockquote");
        dom::Element* const first = blocks.front() == current.host ? wrap_host_run(in, *current.host, *current.range->start_node, in.default_paragraph_separator) : blocks.front();
        pre_insert(in, *first->parent(), *quote, first);
        for (dom::Element* block : blocks) {
            if (block == current.host)
                continue;
            pre_insert(in, *quote, block == blocks.front() ? *first : *block, nullptr);
        }
        if (blocks.front() == current.host)
            pre_insert(in, *quote, *first, quote->children().empty() ? nullptr : quote->children().front());
    }
    if (caret.node->parent() && focus.node->parent())
        in.realm.set_selection(*caret.node, caret.offset, *focus.node, focus.offset);
    return true;
}

bool outdent(Realm::Internals& in, Current const& current)
{
    Point const caret { current.range->start_node, current.range->start_offset };
    Point const focus { current.range->end_node, current.range->end_offset };
    bool done = false;
    for (dom::Element* block : blocks_in(current)) {
        dom::Node* quote = block;
        while (quote && quote != current.host && !(quote->is_element() && (static_cast<dom::Element*>(quote)->is_html("blockquote"))))
            quote = quote->parent();
        if (!quote || quote == current.host || !quote->parent() || !is_inclusive_ancestor(*current.host, *quote)
            || !is_inclusive_ancestor(*quote, *block) || quote == block)
            continue;
        // The child of the blockquote holding the block comes out after the
        // part of the blockquote before it; what follows goes into a copy.
        dom::Node* child = block;
        while (child->parent() != quote)
            child = child->parent();
        dom::Node* const parent = quote->parent();
        std::vector<dom::Node*> const after(quote->children().begin() + child->index() + 1, quote->children().end());
        if (!after.empty()) {
            dom::Element* const rest = make_element(in, "blockquote");
            pre_insert(in, *parent, *rest, next_sibling_of(*quote));
            for (dom::Node* node : after)
                pre_insert(in, *rest, *node, nullptr);
        }
        pre_insert(in, *parent, *child, next_sibling_of(*quote));
        if (quote->children().empty())
            remove_node(in, *quote);
        done = true;
    }
    if (done && caret.node->parent() && focus.node->parent())
        in.realm.set_selection(*caret.node, caret.offset, *focus.node, focus.offset);
    return done;
}

// The selection's contents wrapped in a new element, the selection kept on
// what is inside it.
dom::Element* wrap_selection(Realm::Internals& in, Current const& current, dom::Element* wrapper)
{
    dom::Range& range = *current.range;
    if (collapsed(range))
        return nullptr;
    js::Interpreter::Roots const roots(in.interpreter);
    js::Heap::NoCollect const no_collect(in.interpreter.heap());
    std::optional<dom::Node*> const fragment = extract_range_contents(in, range);
    if (!fragment)
        return nullptr;
    pre_insert(in, *wrapper, **fragment, nullptr);
    insert_at_range(in, range, *wrapper);
    std::vector<dom::Node*> const& children = wrapper->children();
    if (!children.empty() && children.front()->is_text() && children.back()->is_text())
        in.realm.set_selection(*children.front(), 0, *children.back(), boundary_length(*children.back()));
    else
        in.realm.set_selection(*wrapper, 0, *wrapper, static_cast<std::uint32_t>(children.size()));
    return wrapper;
}

std::string two_hex(int value)
{
    static constexpr char digits[] = "0123456789abcdef";
    return { digits[(value >> 4) & 15], digits[value & 15] };
}

// A color as the commands write it: rgb() in a style, #rrggbb in <font>.
std::optional<std::pair<std::string, std::string>> color_forms(std::string const& value)
{
    std::optional<Color> const color = css::parse_color_text(value);
    if (!color)
        return std::nullopt;
    std::string const css_form = color->a == 255
        ? "rgb(" + std::to_string(color->r) + ", " + std::to_string(color->g) + ", " + std::to_string(color->b) + ")"
        : "rgba(" + std::to_string(color->r) + ", " + std::to_string(color->g) + ", " + std::to_string(color->b) + ", "
            + std::to_string(static_cast<double>(color->a) / 255).substr(0, 4) + ")";
    return std::pair { css_form, "#" + two_hex(color->r) + two_hex(color->g) + two_hex(color->b) };
}

// fontSize's value, a legacy font size (HTML §15.3.4): an integer, or one
// signed relative to 3, held to 1 to 7.
std::optional<int> legacy_font_size(std::string const& value)
{
    std::size_t at = 0;
    while (at < value.size() && (value[at] == ' ' || value[at] == '\t' || value[at] == '\n'))
        ++at;
    int sign = 0;
    if (at < value.size() && (value[at] == '+' || value[at] == '-'))
        sign = value[at++] == '+' ? 1 : -1;
    if (at >= value.size() || value[at] < '0' || value[at] > '9')
        return std::nullopt;
    int number = 0;
    while (at < value.size() && value[at] >= '0' && value[at] <= '9' && number < 100)
        number = number * 10 + (value[at++] - '0');
    int const size = sign == 0 ? number : 3 + sign * number;
    return std::clamp(size, 1, 7);
}

// fontSize takes a valid floating-point number, a leading '+' allowed
// (the editing spec): "2em", "20pt" and "1." are refused.
bool valid_font_size_number(std::string_view value)
{
    if (!value.empty() && value.front() == '+')
        value.remove_prefix(1);
    std::size_t at = 0;
    if (at < value.size() && value[at] == '-')
        ++at;
    auto const digits = [&] {
        std::size_t const from = at;
        while (at < value.size() && value[at] >= '0' && value[at] <= '9')
            ++at;
        return at > from;
    };
    bool const whole = digits();
    if (at < value.size() && value[at] == '.') {
        ++at;
        if (!digits())
            return false;
    } else if (!whole) {
        return false;
    }
    if (at < value.size() && (value[at] == 'e' || value[at] == 'E')) {
        ++at;
        if (at < value.size() && (value[at] == '+' || value[at] == '-'))
            ++at;
        if (!digits())
            return false;
    }
    return at == value.size();
}

// The editing spec's "effective command value" test: does every piece of
// text the selection takes in already show the value? Then setting it
// changes nothing, as in every browser.
bool already_effective(Realm::Internals& in, Current const& current, std::string const& command, std::string const& value)
{
    if (!in.hooks.computed_style)
        return false;
    std::optional<Color> wanted_color;
    if (command == "forecolor" || command == "hilitecolor" || command == "backcolor") {
        wanted_color = css::parse_color_text(value);
        if (!wanted_color)
            return false;
    }
    std::vector<dom::Node*> all;
    collect_descendants(*current.host, all);
    for (dom::Node* node : all) {
        if (!node->is_text() || static_cast<dom::Text*>(node)->data.empty() || !range_contains_node(*current.range, *node, true))
            continue;
        dom::Element* element = node->parent() && node->parent()->is_element() ? static_cast<dom::Element*>(node->parent()) : nullptr;
        if (!element)
            return false;
        css::ComputedStyle const* style = in.hooks.computed_style(*element);
        if (!style)
            return false;
        if (command == "forecolor") {
            if (!(style->color == *wanted_color))
                return false;
        } else if (command == "hilitecolor" || command == "backcolor") {
            // The first background that is not transparent, up to the host
            // (backColor) or the document (hiliteColor reads inline ones).
            Color shown = Color::rgba(0, 0, 0, 0);
            for (dom::Node* at = element; at && at->is_element(); at = at->parent()) {
                css::ComputedStyle const* const there = in.hooks.computed_style(*static_cast<dom::Element*>(at));
                if (there && there->background_color.a != 0) {
                    shown = there->background_color;
                    break;
                }
            }
            if (!(shown == *wanted_color))
                return false;
        } else if (command == "fontname") {
            if (!style->font_family || style->font_family->empty())
                return false;
            std::string family = lowered_ascii(style->font_family->front());
            std::string asked = lowered_ascii(value);
            if (family != asked)
                return false;
        } else if (command == "fontsize") {
            std::optional<int> const size = legacy_font_size(value);
            // The engine's keyword sizes (CSS Fonts' ratios of medium).
            static constexpr float factors[] = { 3.0f / 4.0f, 8.0f / 9.0f, 1.0f, 6.0f / 5.0f, 3.0f / 2.0f, 2.0f, 3.0f };
            if (!size || std::abs(style->font_size - 16.0f * factors[*size - 1]) > 0.05f)
                return false;
        } else {
            return false;
        }
    }
    // A selection that takes in no text at all has nothing to change.
    return true;
}

bool style_text(Realm::Internals& in, Current const& current, std::string const& command, std::string const& value)
{
    if (command == "fontsize" && !valid_font_size_number(value))
        return false;
    // A caret alone changes no markup (the value waits for typed text in
    // the browsers that keep one), and text already showing the value is
    // left as it is.
    if (collapsed(*current.range))
        return true;
    if (already_effective(in, current, command, value))
        return true;
    bool const css = in.style_with_css;
    dom::Element* wrapper = nullptr;
    if (command == "forecolor") {
        std::optional<std::pair<std::string, std::string>> const forms = color_forms(value);
        if (!forms)
            return false;
        wrapper = make_element(in, css ? "span" : "font");
        if (css)
            set_attribute(in, *wrapper, "style", "color:" + forms->first);
        else
            set_attribute(in, *wrapper, "color", forms->second);
    } else if (command == "hilitecolor" || command == "backcolor") {
        std::optional<std::pair<std::string, std::string>> const forms = color_forms(value);
        if (!forms)
            return false;
        wrapper = make_element(in, "span");
        set_attribute(in, *wrapper, "style", "background-color:" + forms->first);
    } else if (command == "fontname") {
        wrapper = make_element(in, css ? "span" : "font");
        if (css)
            set_attribute(in, *wrapper, "style", "font-family:" + value);
        else
            set_attribute(in, *wrapper, "face", value);
    } else if (command == "fontsize") {
        std::optional<int> const size = legacy_font_size(value);
        if (!size)
            return false;
        static constexpr std::string_view keywords[] = { "x-small", "small", "medium", "large", "x-large", "xx-large", "xxx-large" };
        wrapper = make_element(in, css ? "span" : "font");
        if (css)
            set_attribute(in, *wrapper, "style", "font-size:" + std::string(keywords[*size - 1]));
        else
            set_attribute(in, *wrapper, "size", std::to_string(*size));
    } else {
        return false;
    }
    return wrap_selection(in, current, wrapper) != nullptr;
}

bool create_link(Realm::Internals& in, Current const& current, std::string const& url)
{
    if (url.empty())
        return false;
    dom::Range& range = *current.range;
    if (dom::Element* const link = formatting_ancestor(*range.start_node, *current.host, { "a" }); link && link == formatting_ancestor(*range.end_node, *current.host, { "a" })) {
        set_attribute(in, *link, "href", url);
        return true;
    }
    // Nothing selected: nothing to link (the editing spec and Firefox;
    // the WPT expectations hold the markup unchanged).
    if (collapsed(range))
        return true;
    // Links the selection reaches take the new address; text already all
    // inside links needs no new one.
    {
        std::vector<dom::Node*> all;
        collect_descendants(*current.host, all);
        bool every_text_linked = true;
        for (dom::Node* node : all) {
            if (node->is_element() && static_cast<dom::Element*>(node)->is_html("a") && static_cast<dom::Element*>(node)->has_attribute("href")
                && range_contains_node(range, *node, true)) {
                set_attribute(in, *static_cast<dom::Element*>(node), "href", url);
            }
            if (node->is_text() && !static_cast<dom::Text*>(node)->data.empty() && range_contains_node(range, *node, true)
                && !formatting_ancestor(*node, *current.host, { "a" }))
                every_text_linked = false;
        }
        if (every_text_linked)
            return true;
    }
    dom::Element* const link = make_element(in, "a");
    set_attribute(in, *link, "href", url);
    return wrap_selection(in, current, link) != nullptr;
}

// unlink and removeFormat: the elements of the names around and inside the
// selection unwrapped, their children left where they were.
bool unwrap_in_selection(Realm::Internals& in, Current const& current, std::initializer_list<std::string_view> names)
{
    dom::Range& range = *current.range;
    Point const caret { range.start_node, range.start_offset };
    Point const focus { range.end_node, range.end_offset };
    {
        // A selection that takes in no text changes nothing.
        std::vector<dom::Node*> all;
        collect_descendants(*current.host, all);
        if (std::none_of(all.begin(), all.end(), [&](dom::Node* node) {
                return node->is_text() && !static_cast<dom::Text*>(node)->data.empty() && range_contains_node(range, *node, true);
            }))
            return true;
    }
    // Only a link is unlinked: an <a> without an address is an anchor.
    auto const wanted = [](dom::Element const& element) { return !element.is_html("a") || element.has_attribute("href"); };
    std::vector<dom::Element*> found;
    for (dom::Node* end : { range.start_node, range.end_node }) {
        for (dom::Node* at = end; at && at != current.host; at = at->parent()) {
            if (!at->is_element())
                continue;
            auto* const element = static_cast<dom::Element*>(at);
            for (std::string_view const name : names) {
                if (element->is_html(name) && wanted(*element) && std::find(found.begin(), found.end(), element) == found.end())
                    found.push_back(element);
            }
        }
    }
    std::vector<dom::Node*> all;
    collect_descendants(*current.host, all);
    for (dom::Node* node : all) {
        if (!node->is_element() || !range_contains_node(range, *node, true))
            continue;
        auto* const element = static_cast<dom::Element*>(node);
        for (std::string_view const name : names) {
            if (element->is_html(name) && wanted(*element) && std::find(found.begin(), found.end(), element) == found.end())
                found.push_back(element);
        }
    }
    if (found.empty())
        return false;
    for (dom::Element* element : found) {
        // A link that is also something else (a named anchor, a styled
        // element) keeps being that: only its address goes.
        if (element->is_html("a") && element->attributes().size() > 1) {
            remove_attribute(in, *element, "href");
            continue;
        }
        dom::Node* const parent = element->parent();
        if (!parent)
            continue;
        std::vector<dom::Node*> const children = element->children();
        for (dom::Node* child : children)
            pre_insert(in, *parent, *child, element);
        remove_node(in, *element);
    }
    if (caret.node->parent() && focus.node->parent())
        in.realm.set_selection(*caret.node, caret.offset, *focus.node, focus.offset);
    return true;
}

// insertHorizontalRule: an <hr> at the caret; in a paragraph, the
// paragraph split around it.
bool insert_rule(Realm::Internals& in, Current const& current)
{
    dom::Element& host = *current.host;
    Point at { current.range->start_node, current.range->start_offset };
    if (!collapsed(*current.range))
        at = delete_range(in, *current.range, host);
    dom::Element* const block = block_of(*at.node, host);
    dom::Element* const rule = make_element(in, "hr");
    if (block != &host && !block->is_html("li") && !block->is_html("td") && !block->is_html("th")) {
        Point const next = insert_paragraph(in, at, host);
        dom::Element* const second = block_of(*next.node, host);
        pre_insert(in, *second->parent(), *rule, second);
        // A part the split left empty is not kept.
        for (dom::Element* part : { block, second }) {
            if (!block_has_content(*part) && part->parent())
                remove_node(in, *part);
        }
    } else {
        if (at.node->is_text()) {
            std::uint32_t const length = boundary_length(*at.node);
            if (at.offset == 0)
                at = { at.node->parent(), at.node->index() };
            else if (at.offset >= length)
                at = { at.node->parent(), at.node->index() + 1 };
            else {
                split_text(in, static_cast<dom::Text&>(*at.node), at.offset);
                at = { at.node->parent(), at.node->index() + 1 };
            }
        }
        dom::Node* const before = at.offset < at.node->children().size() ? at.node->children()[at.offset] : nullptr;
        pre_insert(in, *at.node, *rule, before);
    }
    place_caret(in, { rule->parent(), rule->index() + 1 });
    return true;
}

// --- Running a command ----------------------------------------------------------

// The commands an edit names, by its inputType (Input Events Level 2 §4).
enum class Command {
    InsertText,
    InsertParagraph,
    InsertLineBreak,
    DeleteBackward,
    DeleteForward,
    DeleteWordBackward,
    DeleteWordForward,
    DeleteSelection,
    InsertHtml,
    Unknown,
};

Command command_for(std::string_view input_type)
{
    if (input_type == "insertText" || input_type == "insertReplacementText" || input_type == "insertFromPaste"
        || input_type == "insertFromDrop" || input_type == "insertFromYank" || input_type == "insertCompositionText")
        return Command::InsertText;
    if (input_type == "insertParagraph")
        return Command::InsertParagraph;
    if (input_type == "insertLineBreak")
        return Command::InsertLineBreak;
    if (input_type == "deleteContentBackward")
        return Command::DeleteBackward;
    if (input_type == "deleteContentForward" || input_type == "deleteContent")
        return Command::DeleteForward;
    if (input_type == "deleteWordBackward" || input_type == "deleteSoftLineBackward" || input_type == "deleteHardLineBackward")
        return Command::DeleteWordBackward;
    if (input_type == "deleteWordForward" || input_type == "deleteSoftLineForward" || input_type == "deleteHardLineForward")
        return Command::DeleteWordForward;
    if (input_type == "deleteByCut" || input_type == "deleteByDrag")
        return Command::DeleteSelection;
    if (input_type == "insertHTML")
        return Command::InsertHtml;
    return Command::Unknown;
}

// The change an edit makes: false when there was nothing it could do.
// Markup pasted from elsewhere, made safe to keep as Chrome and Firefox
// make it: no scripts, styles, frames, plug-ins or document parts, no
// event handler attributes, no javascript: addresses, no comments.
void sanitize_pasted(Realm::Internals& in, std::vector<dom::Node*>& nodes)
{
    static constexpr std::string_view dropped[] = { "script", "style", "meta", "link", "title", "base", "head", "iframe", "frame", "frameset",
        "object", "embed", "applet", "noscript", "template", "svg", "math" };
    auto const drop = [](dom::Node const& node) {
        if (node.type() == dom::NodeType::Comment)
            return true;
        if (!node.is_element())
            return false;
        auto const& element = static_cast<dom::Element const&>(node);
        return std::any_of(std::begin(dropped), std::end(dropped), [&](std::string_view name) { return element.is_html(name); });
    };
    auto const clean = [&](dom::Element& element) {
        std::vector<std::string> doomed;
        for (auto const& attribute : element.attributes()) {
            std::string const name = lowered_ascii(attribute.local_name);
            bool bad = name.starts_with("on");
            if (name == "href" || name == "src" || name == "action" || name == "formaction" || name == "xlink:href") {
                std::string value;
                for (char const c : attribute.value) {
                    if (static_cast<unsigned char>(c) > 0x20)
                        value += static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
                }
                bad = bad || value.starts_with("javascript:") || value.starts_with("vbscript:");
            }
            if (bad)
                doomed.push_back(attribute.local_name);
        }
        for (std::string const& name : doomed)
            remove_attribute(in, element, name);
    };
    std::erase_if(nodes, [&](dom::Node* node) { return drop(*node); });
    for (dom::Node* node : nodes) {
        std::vector<dom::Node*> all { node };
        collect_descendants(*node, all);
        for (dom::Node* inner : all) {
            if (inner != node && inner->parent() && drop(*inner)) {
                remove_node(in, *inner);
                continue;
            }
            if (inner->is_element())
                clean(static_cast<dom::Element&>(*inner));
        }
    }
}

bool perform(Realm::Internals& in, Current const& current, Command command, std::string const& data, bool pasted = false)
{
    dom::Element& host = *current.host;
    dom::Range& range = *current.range;
    bool const plain = plaintext_only(host);
    Point caret { range.start_node, range.start_offset };
    bool const had_selection = !collapsed(range);
    if (had_selection && command != Command::Unknown)
        caret = delete_planned(in, plan_selection(in, range, host), host, nullptr, command == Command::DeleteBackward || command == Command::DeleteWordBackward);
    switch (command) {
    case Command::InsertText: {
        std::u16string text = js::utf16_from_utf8(data);
        if (text.empty())
            break;
        // Text with line breaks in it: a paragraph (a line break in
        // plaintext-only) for each.
        std::size_t from = 0;
        while (true) {
            std::size_t const newline = text.find(u'\n', from);
            std::u16string_view const line = std::u16string_view(text).substr(from, newline == std::u16string::npos ? std::u16string::npos : newline - from);
            std::u16string clean(line);
            std::erase(clean, u'\r');
            if (!clean.empty())
                caret = insert_text(in, caret, clean, false);
            if (newline == std::u16string::npos)
                break;
            caret = plain ? insert_line_break(in, caret, host) : insert_paragraph(in, caret, host);
            from = newline + 1;
        }
        break;
    }
    case Command::InsertParagraph:
        caret = plain ? insert_line_break(in, caret, host) : insert_paragraph(in, caret, host);
        break;
    case Command::InsertLineBreak:
        caret = insert_line_break(in, caret, host);
        break;
    case Command::DeleteBackward:
    case Command::DeleteForward:
    case Command::DeleteWordBackward:
    case Command::DeleteWordForward:
        if (!had_selection) {
            DeletePlan const plan = plan_delete(in, caret, host, command == Command::DeleteForward || command == Command::DeleteWordForward,
                command == Command::DeleteWordBackward || command == Command::DeleteWordForward);
            if (plan.nothing)
                return false;
            bool const forward = command == Command::DeleteForward || command == Command::DeleteWordForward;
            Point const was = caret;
            caret = delete_planned(in, plan, host, forward && compare_points(*was.node, was.offset, *plan.start.node, plan.start.offset) <= 0 ? &was : nullptr);
        }
        break;
    case Command::DeleteSelection:
        break;
    case Command::InsertHtml: {
        if (plain) {
            caret = insert_text(in, caret, js::utf16_from_utf8(data), false);
            break;
        }
        dom::Element* const context = element_of(*caret.node);
        std::vector<dom::Node*> parsed = parse_markup(in, context ? *context : host, data);
        if (pasted)
            sanitize_pasted(in, parsed);
        if (caret.node->is_text()) {
            if (caret.offset == 0)
                caret = { caret.node->parent(), caret.node->index() };
            else if (caret.offset >= units_length(*caret.node))
                caret = { caret.node->parent(), caret.node->index() + 1 };
            else {
                split_text(in, static_cast<dom::Text&>(*caret.node), caret.offset);
                caret = { caret.node->parent(), caret.node->index() + 1 };
            }
        }
        // Blocks put where only phrasing may be (a paragraph, a heading)
        // split it, as in every browser: what comes before the first block
        // joins it, the blocks follow it, and what was after the caret goes
        // on in a copy of it after them.
        dom::Element* const block = block_of(*caret.node, host);
        bool const phrasing_only = block != &host && (block->is_html("p") || is_heading(*block));
        auto const first_block = std::find_if(parsed.begin(), parsed.end(), [](dom::Node* node) { return is_block(*node); });
        if (phrasing_only && first_block != parsed.end() && block->parent()) {
            js::Interpreter::Roots const roots(in.interpreter);
            js::Heap::NoCollect const no_collect(in.interpreter.heap());
            js::Object* const range_object = make_live_range(in, *caret.node, caret.offset, *block, static_cast<std::uint32_t>(block->children().size()));
            dom::Range* const tail = live_range_of(js::Value::object(range_object));
            std::optional<dom::Node*> const rest = extract_range_contents(in, *tail);
            for (auto it = parsed.begin(); it != first_block; ++it)
                pre_insert(in, *block, **it, nullptr);
            dom::Node* const parent = block->parent();
            dom::Node* const after = next_sibling_of(*block);
            dom::Node* last = nullptr;
            for (auto it = first_block; it != parsed.end(); ++it) {
                pre_insert(in, *parent, **it, after);
                last = *it;
            }
            bool const rest_has_content = rest && [&] {
                std::vector<dom::Node*> parts;
                collect_descendants(**rest, parts);
                return std::any_of(parts.begin(), parts.end(), [](dom::Node* node) {
                    return (node->is_text() && !character_data(*node).empty()) || (is_atomic(*node) && !is_br(*node));
                });
            }();
            if (rest_has_content) {
                dom::Element* const copy = in.document->create<dom::Element>(block->namespace_uri(), block->local_name());
                for (dom::Attr const& attribute : block->attributes()) {
                    if (attribute.local_name != "id")
                        set_attribute(in, *copy, attribute.local_name, attribute.value);
                }
                pre_insert(in, *copy, **rest, nullptr);
                pre_insert(in, *parent, *copy, after);
            }
            // A paragraph the paste began at the start of, empty now, goes.
            if (!block_has_content(*block))
                remove_node(in, *block);
            caret = last ? Point { last->parent(), last->index() + 1 } : Point { parent, 0 };
            break;
        }
        for (dom::Node* node : parsed) {
            dom::Node* const before = caret.offset < caret.node->children().size() ? caret.node->children()[caret.offset] : nullptr;
            pre_insert(in, *caret.node, *node, before);
            caret = { node->parent(), node->index() + 1 };
        }
        break;
    }
    case Command::Unknown:
        return false;
    }
    if (caret.node && caret.node->parent() == nullptr && caret.node != in.document && !is_inclusive_ancestor(host, *caret.node))
        caret = { &host, 0 };
    place_caret(in, caret);
    return true;
}

// The StaticRange an edit is about to change, for getTargetRanges(): the
// selection when it holds something, else the character next to the caret.
js::Value target_ranges(Realm::Internals& in, Current const& current, Command command)
{
    js::ArrayObject* const array = in.interpreter.new_array();
    dom::Range const& range = *current.range;
    auto const push = [&](Point const& start, Point const& end) {
        array->push(js::Value::object(make_static_range(in, *start.node, start.offset, *end.node, end.offset)));
    };
    bool const deletes = command == Command::DeleteBackward || command == Command::DeleteForward || command == Command::DeleteWordBackward
        || command == Command::DeleteWordForward || command == Command::DeleteSelection;
    if (deletes && collapsed(range)) {
        DeletePlan const plan = plan_delete(in, { range.start_node, range.start_offset }, *current.host,
            command == Command::DeleteForward || command == Command::DeleteWordForward,
            command == Command::DeleteWordBackward || command == Command::DeleteWordForward);
        push(plan.start, plan.end);
    } else if (!collapsed(range)) {
        // Whatever replaces a selection deletes it first.
        DeletePlan const plan = plan_selection(in, range, *current.host);
        push(plan.start, plan.end);
    } else {
        push({ range.start_node, range.start_offset }, { range.end_node, range.end_offset });
    }
    return js::Value::object(array);
}

EventObject* input_event(Realm::Internals& in, std::string_view type, std::string_view input_type, std::optional<std::string> const& data)
{
    EventObject* const event = in.new_event("InputEvent", type, true, type == "beforeinput");
    in.interpreter.root(js::Value::object(event));
    event->is_trusted = true;
    event->composed = true;
    event->input_type = std::string(input_type);
    event->data = data.value_or(std::string());
    event->data_null = !data.has_value();
    return event;
}

std::optional<std::string> event_data(Command command, std::string const& data)
{
    if (command == Command::InsertText || command == Command::InsertHtml)
        return data;
    return std::nullopt;
}

std::string lowered(std::string text)
{
    for (char& c : text)
        c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return text;
}

// The commands execCommand knows (lowercased) and the inputType each is told as.
struct ExecCommand {
    std::string_view name;
    std::string_view input_type;
};

constexpr ExecCommand exec_commands[] = {
    { "inserttext", "insertText" },
    { "delete", "deleteContentBackward" },
    { "forwarddelete", "deleteContentForward" },
    { "insertparagraph", "insertParagraph" },
    { "insertlinebreak", "insertLineBreak" },
    { "inserthtml", "insertHTML" },
    { "bold", "formatBold" },
    { "italic", "formatItalic" },
    { "underline", "formatUnderline" },
    { "strikethrough", "formatStrikeThrough" },
    { "subscript", "formatSubscript" },
    { "superscript", "formatSuperscript" },
    { "formatblock", "" },
    { "insertorderedlist", "insertOrderedList" },
    { "insertunorderedlist", "insertUnorderedList" },
    { "selectall", "" },
    { "undo", "historyUndo" },
    { "redo", "historyRedo" },
    { "copy", "" },
    { "cut", "deleteByCut" },
    { "paste", "insertFromPaste" },
    { "styleWithCSS", "" },
    { "defaultparagraphseparator", "" },
    { "justifycenter", "formatJustifyCenter" },
    { "justifyleft", "formatJustifyLeft" },
    { "justifyright", "formatJustifyRight" },
    { "justifyfull", "formatJustifyFull" },
    { "indent", "formatIndent" },
    { "outdent", "formatOutdent" },
    { "createlink", "insertLink" },
    { "unlink", "" },
    { "removeformat", "formatRemove" },
    { "forecolor", "formatFontColor" },
    { "hilitecolor", "formatBackColor" },
    { "backcolor", "formatBackColor" },
    { "fontname", "formatFontName" },
    { "fontsize", "formatFontSize" },
    { "inserthorizontalrule", "insertHorizontalRule" },
    { "insertimage", "" },
};

// The commands a plaintext-only host still takes (lowered names).
bool plaintext_command(std::string_view lower)
{
    for (std::string_view const name : { "inserttext", "insertparagraph", "insertlinebreak", "delete", "forwarddelete", "selectall",
             "undo", "redo", "copy", "cut", "paste", "stylewithcss", "defaultparagraphseparator" }) {
        if (lower == name)
            return true;
    }
    return false;
}

ExecCommand const* exec_command(std::string const& name)
{
    std::string const lower = lowered(name);
    for (ExecCommand const& command : exec_commands) {
        if (lowered(std::string(command.name)) == lower)
            return &command;
    }
    return nullptr;
}

// --- The history of edits -------------------------------------------------------
//
// Each edit the reader makes is kept as the host's markup before and after
// it and where the caret was, so that Ctrl+Z (historyUndo) puts the markup
// and the caret back and Ctrl+Y or Ctrl+Shift+Z (historyRedo) makes the
// edit again. Typing runs together into one step, as in every browser. A
// host whose markup a script changed since is no longer what a step was
// made against: its history is let go of rather than undone over the
// script's work.

// A place in a host as the child indexes down to it and the offset there.
std::vector<std::uint32_t> path_of(dom::Node const& host, dom::Node const* node, std::uint32_t offset)
{
    std::vector<std::uint32_t> path;
    for (dom::Node const* at = node; at && at != &host; at = at->parent())
        path.push_back(at->index());
    std::reverse(path.begin(), path.end());
    path.push_back(offset);
    return path;
}

Point point_of(dom::Node& host, std::vector<std::uint32_t> const& path)
{
    dom::Node* node = &host;
    for (std::size_t i = 0; i + 1 < path.size(); ++i) {
        if (path[i] >= node->children().size())
            return { &host, 0 };
        node = node->children()[path[i]];
    }
    std::uint32_t const offset = path.empty() ? 0 : std::min(path.back(), boundary_length(*node));
    return { node, offset };
}

std::vector<std::uint32_t> caret_path(Realm::Internals& in, dom::Element& host)
{
    dom::Range* range = nullptr;
    bool backward = false;
    if (!selection_range(in, range, backward))
        return { 0 };
    dom::Node* const node = backward ? range->start_node : range->end_node;
    std::uint32_t const offset = backward ? range->start_offset : range->end_offset;
    if (!is_inclusive_ancestor(host, *node))
        return { 0 };
    return path_of(host, node, offset);
}

void record_edit(Realm::Internals& in, dom::Element& host, std::string_view input_type, std::string before,
    std::vector<std::uint32_t> caret_before)
{
    std::string after = html::serialize_children(host);
    if (after == before)
        return;
    std::vector<Realm::Internals::EditStep>& undo = in.undo_steps;
    in.redo_steps.clear();
    bool const typing = input_type == "insertText";
    if (typing && !undo.empty() && undo.back().host == &host && undo.back().typing && undo.back().after == before) {
        undo.back().after = std::move(after);
        undo.back().caret_after = caret_path(in, host);
        return;
    }
    undo.push_back(Realm::Internals::EditStep { &host, std::move(before), std::move(after), std::move(caret_before), caret_path(in, host), typing });
    constexpr std::size_t kept = 100;
    if (undo.size() > kept)
        undo.erase(undo.begin());
}

// Undoes (or redoes) the last step made in the host: false when there is
// none to take.
bool step_history(Realm::Internals& in, dom::Element& host, bool undo)
{
    std::vector<Realm::Internals::EditStep>& from = undo ? in.undo_steps : in.redo_steps;
    std::vector<Realm::Internals::EditStep>& to = undo ? in.redo_steps : in.undo_steps;
    auto const last = std::find_if(from.rbegin(), from.rend(), [&](auto const& step) { return step.host == &host; });
    if (last == from.rend())
        return false;
    std::string const now = html::serialize_children(host);
    if (now != (undo ? last->after : last->before)) {
        // A script changed the host since: nothing here can be put back.
        std::erase_if(in.undo_steps, [&](auto const& step) { return step.host == &host; });
        std::erase_if(in.redo_steps, [&](auto const& step) { return step.host == &host; });
        return false;
    }
    Realm::Internals::EditStep step = *last;
    from.erase(std::next(last).base());
    replace_children_with_markup(in, host, host, undo ? step.before : step.after);
    place_caret(in, point_of(host, undo ? step.caret_before : step.caret_after));
    step.typing = false; // a step undone is never typed on to
    to.push_back(std::move(step));
    return true;
}

bool is_format(std::string_view input_type)
{
    return input_type.starts_with("format");
}

InlineStyle const* style_for_input_type(std::string_view input_type)
{
    if (input_type == "formatBold")
        return inline_style("bold");
    if (input_type == "formatItalic")
        return inline_style("italic");
    if (input_type == "formatUnderline")
        return inline_style("underline");
    if (input_type == "formatStrikeThrough")
        return inline_style("strikethrough");
    if (input_type == "formatSubscript")
        return inline_style("subscript");
    if (input_type == "formatSuperscript")
        return inline_style("superscript");
    return nullptr;
}

} // namespace

bool Realm::edit(std::string_view input_type, std::string const& data)
{
    Internals& in = *m_internals;
    Internals::Entry const entry(in);
    js::Interpreter::Roots const roots(in.interpreter);
    std::optional<Current> current = current_selection(in);
    if (!current)
        return false;
    Command const command = command_for(input_type);
    dom::Element* const host = current->host;
    in.interpreter.root(js::Value::object(in.wrap(*host)));
    // beforeinput: the page may take the edit as its own and cancel it.
    EventObject* const before = input_event(in, "beforeinput", input_type, event_data(command, data));
    before->target_ranges = target_ranges(in, *current, command);
    bool const proceed = in.dispatch(*before, in.wrap(*host));
    if (!proceed)
        return true;
    // What the listeners did may have moved the selection, or taken the
    // host away.
    current = current_selection(in);
    if (!current || current->host != host)
        return true;
    bool const history = input_type == "historyUndo" || input_type == "historyRedo";
    std::string markup_before;
    std::vector<std::uint32_t> caret_before;
    if (!history) {
        markup_before = html::serialize_children(*host);
        caret_before = caret_path(in, *host);
    }
    bool done = false;
    if (history)
        done = step_history(in, *host, input_type == "historyUndo");
    else if (is_format(input_type))
        done = !plaintext_only(*host) && style_for_input_type(input_type) && toggle_inline(in, *current, *style_for_input_type(input_type));
    else
        done = perform(in, *current, command, data);
    if (!done)
        return true;
    if (!history)
        record_edit(in, *host, input_type, std::move(markup_before), std::move(caret_before));
    EventObject* const after = input_event(in, "input", input_type, event_data(command, data));
    in.dispatch(*after, in.wrap(*host));
    return true;
}

// --- The clipboard events -----------------------------------------------------------

Realm::ClipboardOutcome Realm::clipboard_event(std::string_view type, ClipboardItems const* pasted)
{
    Internals& in = *m_internals;
    Internals::Entry const entry(in);
    js::Interpreter::Roots const roots(in.interpreter);
    if (!in.document)
        return {};
    // The target (Clipboard API §5.2 "fire a clipboard event"): the focused
    // element when it is editable, else where the selection starts, else
    // the body.
    dom::Node* target = nullptr;
    if (dom::Element* const focused = const_cast<dom::Element*>(focused_element(in));
        focused && (focused->is_html("input") || focused->is_html("textarea") || editing_host_of(in, *focused)))
        target = focused;
    dom::Range* range = nullptr;
    bool backward = false;
    if (!target && selection_range(in, range, backward)) {
        dom::Node* start = range->start_node;
        if (!start->is_element())
            start = start->parent();
        target = start;
    }
    if (!target || &target->root() != in.document)
        target = body_element(*in.document);
    if (!target)
        target = in.document;
    std::vector<std::pair<std::string, std::string>> data;
    if (pasted) {
        if (!pasted->text.empty())
            data.emplace_back("text/plain", pasted->text);
        if (!pasted->html.empty())
            data.emplace_back("text/html", pasted->html);
    }
    js::Object* const transfer = new_data_transfer(in, std::move(data), pasted != nullptr);
    in.interpreter.root(js::Value::object(transfer));
    // A pasted picture is a file of the paste's, named as Chrome names it.
    if (pasted && !pasted->png.empty()) {
        dom::forms::ChosenFile picture;
        picture.name = "image.png";
        picture.type = "image/png";
        picture.size = pasted->png.size();
        picture.modified = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
        picture.bytes = std::make_shared<std::vector<std::uint8_t> const>(pasted->png);
        set_data_transfer_files(in, *transfer, { std::move(picture) });
    }
    EventObject* const event = in.new_event("ClipboardEvent", type, true, true);
    in.interpreter.root(js::Value::object(event));
    event->is_trusted = true;
    event->composed = true;
    event->members.push_back(js::Value::object(transfer));
    ClipboardOutcome outcome;
    outcome.cancelled = !in.dispatch(*event, in.wrap(*target));
    if (outcome.cancelled && !pasted) {
        std::vector<std::pair<std::string, std::string>> const set = data_transfer_data(*transfer);
        if (!set.empty()) {
            ClipboardItems items;
            for (auto const& [format, value] : set) {
                if (format == "text/plain")
                    items.text = value;
                else if (format == "text/html")
                    items.html = value;
            }
            outcome.items = std::move(items);
        }
    }
    return outcome;
}

std::string Realm::selection_markup()
{
    Internals& in = *m_internals;
    Internals::Entry const entry(in);
    js::Interpreter::Roots const roots(in.interpreter);
    dom::Range* range = nullptr;
    bool backward = false;
    if (!selection_range(in, range, backward) || collapsed(*range))
        return {};
    js::Heap::NoCollect const no_collect(in.interpreter.heap());
    std::optional<dom::Node*> const fragment = clone_range_contents(in, *range);
    if (!fragment)
        return {};
    std::string markup = html::serialize_children(**fragment);
    // The inline formatting the selection sits inside goes with it (a word
    // copied out of a bold link pastes bold and linked), as in Chrome.
    dom::Node* common = range->start_node;
    while (common && !is_inclusive_ancestor(*common, *range->end_node))
        common = common->parent();
    for (dom::Node* at = common; at && at->is_element(); at = at->parent()) {
        auto* const element = static_cast<dom::Element*>(at);
        if (is_block(*element) || element->is_html("body") || element->is_html("html"))
            break;
        std::string const outer = html::serialize_node(*element);
        std::string const inner = html::serialize_children(*element);
        std::size_t const open_end = outer.find('>');
        std::size_t const close_start = outer.rfind("</");
        if (open_end == std::string::npos || close_start == std::string::npos || close_start <= open_end || inner.size() > outer.size())
            break;
        markup = outer.substr(0, open_end + 1) + markup + outer.substr(close_start);
    }
    return markup;
}

std::string Realm::selection_text()
{
    Internals& in = *m_internals;
    dom::Range* range = nullptr;
    bool backward = false;
    if (!selection_range(in, range, backward) || collapsed(*range))
        return {};
    return selected_text(in, *range);
}

bool Realm::paste_into_editing_host(ClipboardItems const& items)
{
    Internals& in = *m_internals;
    Internals::Entry const entry(in);
    js::Interpreter::Roots const roots(in.interpreter);
    std::optional<Current> current = current_selection(in);
    if (!current)
        return false;
    dom::Element* const host = current->host;
    in.interpreter.root(js::Value::object(in.wrap(*host)));
    bool const rich = !items.html.empty() && !plaintext_only(*host);
    if (!rich && items.text.empty())
        return true;
    std::vector<std::pair<std::string, std::string>> data;
    if (!items.text.empty())
        data.emplace_back("text/plain", items.text);
    if (!items.html.empty())
        data.emplace_back("text/html", items.html);
    js::Object* const transfer = new_data_transfer(in, data, true);
    in.interpreter.root(js::Value::object(transfer));
    // beforeinput for a paste carries the data on dataTransfer, its data
    // null (Input Events §5.1), and the page may take it as its own.
    EventObject* const before = input_event(in, "beforeinput", "insertFromPaste", std::nullopt);
    before->members.push_back(js::Value::object(transfer));
    before->target_ranges = target_ranges(in, *current, Command::InsertText);
    if (!in.dispatch(*before, in.wrap(*host)))
        return true;
    current = current_selection(in);
    if (!current || current->host != host)
        return true;
    std::string markup_before = html::serialize_children(*host);
    std::vector<std::uint32_t> caret_before = caret_path(in, *host);
    bool const done = rich ? perform(in, *current, Command::InsertHtml, items.html, true) : perform(in, *current, Command::InsertText, items.text);
    if (!done)
        return true;
    record_edit(in, *host, "insertFromPaste", std::move(markup_before), std::move(caret_before));
    EventObject* const after = input_event(in, "input", "insertFromPaste", std::nullopt);
    after->members.push_back(js::Value::object(new_data_transfer(in, std::move(data), true)));
    in.dispatch(*after, in.wrap(*host));
    return true;
}

// --- The input method's composition -------------------------------------------------

namespace {

EventObject* composition_event(Realm::Internals& in, std::string_view type, std::string const& data)
{
    EventObject* const event = in.new_event("CompositionEvent", type, true, type == "compositionstart");
    in.interpreter.root(js::Value::object(event));
    event->is_trusted = true;
    event->composed = true;
    event->members.push_back(in.string(data));
    return event;
}

// The composing text replaced by `text`: compositionupdate, beforeinput
// (which cannot be cancelled: the method's text is not the page's to
// refuse), the change, input.
void update_composition(Realm::Internals& in, std::string const& text)
{
    Realm::Internals::Composition& composition = *in.composition;
    dom::Element* const host = composition.host;
    in.dispatch(*composition_event(in, "compositionupdate", text), in.wrap(*host));
    EventObject* const before = input_event(in, "beforeinput", "insertCompositionText", text);
    before->cancelable = false;
    before->is_composing = true;
    if (std::optional<Current> const current = current_selection(in); current && current->host == host)
        before->target_ranges = target_ranges(in, *current, Command::InsertText);
    in.dispatch(*before, in.wrap(*host));
    if (!in.composition)
        return; // a listener ended it
    // Select what was composed, where it still stands, so the new text
    // takes its place: where it was put, else (a listener drew the editor
    // again) just before the caret, else nowhere and the text goes in at
    // the caret.
    std::u16string const old_units = js::utf16_from_utf8(composition.text);
    auto const holds_at = [&](dom::Node const* node, std::uint32_t start) {
        if (!node || !node->is_text() || !node->is_connected() || editing_host_of(in, const_cast<dom::Node&>(*node)) != host)
            return false;
        std::u16string const units = units_of(*node);
        return start + old_units.size() <= units.size() && units.compare(start, old_units.size(), old_units) == 0;
    };
    if (!old_units.empty()) {
        if (holds_at(composition.node, composition.start)) {
            in.realm.set_selection(*composition.node, composition.start, *composition.node,
                composition.start + static_cast<std::uint32_t>(old_units.size()));
        } else if (std::optional<Current> const current = current_selection(in); current && collapsed(*current->range)
                   && current->range->start_offset >= old_units.size()
                   && holds_at(current->range->start_node, current->range->start_offset - static_cast<std::uint32_t>(old_units.size()))) {
            std::uint32_t const end = current->range->start_offset;
            in.realm.set_selection(*current->range->start_node, end - static_cast<std::uint32_t>(old_units.size()), *current->range->start_node, end);
        }
    }
    std::optional<Current> const current = current_selection(in);
    if (!current || current->host != host) {
        in.composition.reset();
        return;
    }
    js::Heap::NoCollect const no_collect(in.interpreter.heap());
    Point caret { current->range->start_node, current->range->start_offset };
    if (!collapsed(*current->range))
        caret = delete_range(in, *current->range, *host);
    composition.node = nullptr;
    composition.start = 0;
    composition.text.clear();
    if (!text.empty()) {
        std::u16string const units = js::utf16_from_utf8(text);
        caret = insert_text(in, caret, units, false);
        auto const length = static_cast<std::uint32_t>(units.size());
        composition.node = caret.node;
        composition.start = caret.offset >= length ? caret.offset - length : 0;
        // As it stands in the DOM (a space may have become a no-break one).
        composition.text = js::utf8_from_utf16(units_of(*caret.node).substr(composition.start, length));
    }
    place_caret(in, caret);
    EventObject* const after = input_event(in, "input", "insertCompositionText", text);
    after->is_composing = true;
    in.dispatch(*after, in.wrap(*host));
}

}

bool Realm::compose(std::string const& text)
{
    Internals& in = *m_internals;
    Internals::Entry const entry(in);
    js::Interpreter::Roots const roots(in.interpreter);
    std::optional<Current> current = current_selection(in);
    if (!current)
        return false;
    dom::Element* const host = current->host;
    in.interpreter.root(js::Value::object(in.wrap(*host)));
    if (in.composition && in.composition->host != host)
        end_composition(std::nullopt);
    if (!in.composition) {
        if (text.empty())
            return true;
        Internals::Composition composition;
        composition.host = host;
        composition.markup_before = html::serialize_children(*host);
        composition.caret_before = caret_path(in, *host);
        in.composition = std::move(composition);
        in.dispatch(*composition_event(in, "compositionstart", std::string()), in.wrap(*host));
        current = current_selection(in);
        if (!in.composition || !current || current->host != host) {
            in.composition.reset();
            return true;
        }
    }
    update_composition(in, text);
    return true;
}

bool Realm::end_composition(std::optional<std::string> const& committed)
{
    Internals& in = *m_internals;
    if (!in.composition)
        return false;
    Internals::Entry const entry(in);
    js::Interpreter::Roots const roots(in.interpreter);
    dom::Element* const host = in.composition->host;
    in.interpreter.root(js::Value::object(in.wrap(*host)));
    if (committed && *committed != in.composition->text)
        update_composition(in, *committed);
    std::string const final_text = committed ? *committed : in.composition ? in.composition->text : std::string();
    if (in.composition) {
        Internals::Composition const done = std::move(*in.composition);
        in.composition.reset();
        if (host->is_connected())
            record_edit(in, *host, "insertCompositionText", done.markup_before, done.caret_before);
    }
    in.dispatch(*composition_event(in, "compositionend", final_text), in.wrap(*host));
    return true;
}

bool Realm::composing() const
{
    return m_internals->composition.has_value();
}

std::optional<Realm::CompositionSpan> Realm::composition_span() const
{
    Internals const& in = *m_internals;
    if (!in.composition || !in.composition->node || !in.composition->node->is_connected() || in.composition->text.empty())
        return std::nullopt;
    auto const length = static_cast<std::uint32_t>(js::utf16_from_utf8(in.composition->text).size());
    return CompositionSpan { in.composition->node, in.composition->start, in.composition->start + length };
}

bool Realm::drop_into_editing_host(std::vector<std::pair<std::string, std::string>> const& data, bool move_from_selection,
    std::optional<SelectionPoints> const& dragged)
{
    Internals& in = *m_internals;
    Internals::Entry const entry(in);
    js::Interpreter::Roots const roots(in.interpreter);
    std::optional<Current> current = current_selection(in);
    if (!current)
        return false;
    dom::Element* const host = current->host;
    in.interpreter.root(js::Value::object(in.wrap(*host)));
    std::string text;
    std::string html;
    for (auto const& [format, value] : data) {
        if (format == "text/plain")
            text = value;
        else if (format == "text/html")
            html = value;
        else if (format == "text/uri-list" && text.empty())
            text = value;
    }
    bool const rich = !html.empty() && !plaintext_only(*host);
    if (!rich && text.empty())
        return true;
    // Where the drop goes, kept by a live range while the dragged text
    // leaves its place (which may be before it in the same text).
    js::Object* const drop_object = make_live_range(in, *current->range->start_node, current->range->start_offset, *current->range->start_node,
        current->range->start_offset);
    in.interpreter.root(js::Value::object(drop_object));
    dom::Range* const drop_at = live_range_of(js::Value::object(drop_object));
    if (move_from_selection && dragged && dragged->anchor->is_connected() && dragged->focus->is_connected()) {
        set_selection(*dragged->anchor, dragged->anchor_offset, *dragged->focus, dragged->focus_offset);
        edit("deleteByDrag");
        if (!drop_at->start_node->is_connected())
            return true;
        set_selection(*drop_at->start_node, drop_at->start_offset, *drop_at->start_node, drop_at->start_offset);
    }
    current = current_selection(in);
    if (!current || current->host != host)
        return true;
    js::Object* const transfer = new_data_transfer(in, data, true);
    in.interpreter.root(js::Value::object(transfer));
    EventObject* const before = input_event(in, "beforeinput", "insertFromDrop", std::nullopt);
    before->members.push_back(js::Value::object(transfer));
    before->target_ranges = target_ranges(in, *current, Command::InsertText);
    if (!in.dispatch(*before, in.wrap(*host)))
        return true;
    current = current_selection(in);
    if (!current || current->host != host)
        return true;
    std::string markup_before = html::serialize_children(*host);
    std::vector<std::uint32_t> caret_before = caret_path(in, *host);
    bool const done = rich ? perform(in, *current, Command::InsertHtml, html, true) : perform(in, *current, Command::InsertText, text);
    if (!done)
        return true;
    record_edit(in, *host, "insertFromDrop", std::move(markup_before), std::move(caret_before));
    EventObject* const after = input_event(in, "input", "insertFromDrop", std::nullopt);
    after->members.push_back(js::Value::object(new_data_transfer(in, data, true)));
    in.dispatch(*after, in.wrap(*host));
    return true;
}

dom::Element* Realm::editing_host(dom::Node& node)
{
    return editing_host_of(*m_internals, node);
}

void install_editing(Realm::Internals& in, js::Object& document)
{
    // execCommand(command, showUI, value): the command run on the selection
    // in its editing host, `input` told after (no beforeinput: Input Events
    // §4.2); false when the command is unknown, not enabled, or changed
    // nothing.
    document_method(in, document, "execCommand", 1, [](Realm::Internals& internals, dom::Document& d, Args args) -> Native {
        std::optional<std::string> const name = internals.to_utf8(js::argument(args, 0));
        if (!name)
            return std::nullopt;
        std::optional<std::string> value = std::string();
        if (args.size() > 2) {
            value = internals.to_utf8(args[2]);
            if (!value)
                return std::nullopt;
        }
        ExecCommand const* const command = exec_command(*name);
        if (!command || &d != internals.document)
            return js::Value::boolean(false);
        std::string const lower = lowered(*name);
        js::Interpreter::Roots const roots(internals.interpreter);
        std::optional<Current> const current = current_selection(internals);
        // The document-wide flags are set only while the selection is in
        // an editing host, as in Chrome: a page that sets them at load,
        // before anything is editable, is refused and keeps the defaults.
        if (lower == "defaultparagraphseparator" || lower == "stylewithcss") {
            if (!current)
                return js::Value::boolean(false);
            if (lower == "stylewithcss") {
                internals.style_with_css = lowered(*value) != "false";
                return js::Value::boolean(true);
            }
            std::string const separator = lowered(*value);
            if (separator != "p" && separator != "div")
                return js::Value::boolean(false);
            internals.default_paragraph_separator = separator;
            return js::Value::boolean(true);
        }
        if (lower == "selectall") {
            if (current)
                internals.realm.set_selection(*current->host, 0, *current->host, static_cast<std::uint32_t>(current->host->children().size()));
            else if (dom::Element* const body = body_element(d))
                internals.realm.set_selection(*body, 0, *body, static_cast<std::uint32_t>(body->children().size()));
            return js::Value::boolean(true);
        }
        // copy and cut are the reader's own key's, while the reader is
        // acting on the page; a paste is never a script's to make.
        if (lower == "copy" || lower == "cut") {
            bool const acted = !internals.hooks.user_activation || internals.hooks.user_activation();
            return js::Value::boolean(acted && internals.hooks.copy_selection && internals.hooks.copy_selection(lower == "cut"));
        }
        if (!current || lower == "paste")
            return js::Value::boolean(false);
        dom::Element* const host = current->host;
        if (lower == "undo" || lower == "redo") {
            internals.interpreter.root(js::Value::object(internals.wrap(*host)));
            if (!step_history(internals, *host, lower == "undo"))
                return js::Value::boolean(false);
            EventObject* const told = input_event(internals, "input", lower == "undo" ? "historyUndo" : "historyRedo", std::nullopt);
            internals.dispatch(*told, internals.wrap(*host));
            return js::Value::boolean(true);
        }
        internals.interpreter.root(js::Value::object(internals.wrap(*host)));
        bool done = false;
        if (InlineStyle const* const style = inline_style(lower))
            done = !plaintext_only(*host) && toggle_inline(internals, *current, *style);
        else if (lower == "formatblock")
            done = !plaintext_only(*host) && format_block(internals, *current, *value);
        else if (lower == "insertorderedlist" || lower == "insertunorderedlist")
            done = !plaintext_only(*host) && toggle_list(internals, *current, lower == "insertorderedlist" ? "ol" : "ul");
        else if (lower.starts_with("justify"))
            done = !plaintext_only(*host) && justify(internals, *current, alignment_name(lower));
        else if (lower == "indent")
            done = !plaintext_only(*host) && indent(internals, *current);
        else if (lower == "outdent")
            done = !plaintext_only(*host) && outdent(internals, *current);
        else if (lower == "createlink")
            done = !plaintext_only(*host) && create_link(internals, *current, *value);
        else if (lower == "unlink")
            done = !plaintext_only(*host) && unwrap_in_selection(internals, *current, { "a" });
        else if (lower == "removeformat")
            done = !plaintext_only(*host) && unwrap_in_selection(internals, *current,
                { "b", "strong", "i", "em", "u", "s", "strike", "ins", "sub", "sup", "font", "span", "small", "big", "mark", "tt",
                    "code", "kbd", "samp", "var", "dfn", "abbr", "acronym", "cite", "q", "blink", "nobr", "bdi", "bdo" });
        else if (lower == "forecolor" || lower == "hilitecolor" || lower == "backcolor" || lower == "fontname" || lower == "fontsize")
            done = !plaintext_only(*host) && style_text(internals, *current, lower, *value);
        else if (lower == "inserthorizontalrule")
            done = !plaintext_only(*host) && insert_rule(internals, *current);
        else if (lower == "insertimage") {
            if (!plaintext_only(*host) && !value->empty()) {
                std::string markup = "<img src=\"";
                for (char const c : *value)
                    markup += c == '"' ? std::string("&quot;") : c == '&' ? std::string("&amp;") : std::string(1, c);
                done = perform(internals, *current, Command::InsertHtml, markup + "\">");
            }
        } else {
            Command const kind = command_for(command->input_type);
            done = perform(internals, *current, kind, *value);
        }
        // A delete with nothing next to the caret to take is still the
        // command carried out, as every browser answers; no input follows.
        // A color or a removal of formats that changed nothing is told.
        bool const colors = lower == "forecolor" || lower == "hilitecolor" || lower == "backcolor";
        if (!done && !((colors || lower == "removeformat") && !plaintext_only(*host)))
            return js::Value::boolean(lower == "delete" || lower == "forwarddelete");
        Command const kind = command_for(command->input_type);
        // What the command was given rides the event: a color as it
        // computes, a font's name or a link's address as written.
        std::optional<std::string> data = event_data(kind, *value);
        if (colors) {
            if (std::optional<Color> const color = css::parse_color_text(*value)) {
                std::string text = (color->a == 255 ? "rgb(" : "rgba(") + std::to_string(color->r) + ", " + std::to_string(color->g) + ", " + std::to_string(color->b);
                if (color->a != 255) {
                    char alpha[16];
                    std::snprintf(alpha, sizeof alpha, "%.3f", static_cast<double>(color->a) / 255);
                    std::string written = alpha;
                    while (written.size() > 1 && (written.back() == '0' || written.back() == '.')) {
                        bool const point = written.back() == '.';
                        written.pop_back();
                        if (point)
                            break;
                    }
                    text += ", " + written;
                }
                data = text + ")";
            } else {
                // A keyword is told in lowercase; anything else as given.
                bool const word = !value->empty() && std::all_of(value->begin(), value->end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); });
                data = word ? lowered(*value) : *value;
            }
        } else if (lower == "fontname" || lower == "createlink") {
            data = *value;
        }
        EventObject* const after = input_event(internals, "input", command->input_type, data);
        internals.dispatch(*after, internals.wrap(*host));
        // (A color that is none changed nothing, and says so.)
        return js::Value::boolean(done || !colors
            || (lowered(*value) != "currentcolor" && (css::parse_color_text(*value) || css::parse_color_text("#" + *value))));
    });
    document_method(in, document, "queryCommandSupported", 1, [](Realm::Internals& internals, dom::Document&, Args args) -> Native {
        std::optional<std::string> const name = internals.to_utf8(js::argument(args, 0));
        if (!name)
            return std::nullopt;
        return js::Value::boolean(exec_command(*name) != nullptr);
    });
    document_method(in, document, "queryCommandEnabled", 1, [](Realm::Internals& internals, dom::Document&, Args args) -> Native {
        std::optional<std::string> const name = internals.to_utf8(js::argument(args, 0));
        if (!name)
            return std::nullopt;
        ExecCommand const* const command = exec_command(*name);
        if (!command)
            return js::Value::boolean(false);
        std::string const lower = lowered(*name);
        if (lower == "selectall")
            return js::Value::boolean(true);
        if (lower == "copy" || lower == "cut")
            return js::Value::boolean(internals.hooks.copy_selection && (!internals.hooks.user_activation || internals.hooks.user_activation()));
        if (lower == "paste")
            return js::Value::boolean(false);
        if (lower == "undo" || lower == "redo") {
            std::optional<Current> const current = current_selection(internals);
            auto const& steps = lower == "undo" ? internals.undo_steps : internals.redo_steps;
            return js::Value::boolean(current && std::any_of(steps.begin(), steps.end(), [&](auto const& step) { return step.host == current->host; }));
        }
        std::optional<Current> const current = current_selection(internals);
        if (!current)
            return js::Value::boolean(false);
        // A plaintext-only host takes text, paragraphs and deletions; every
        // command that would add markup is disabled there.
        if (plaintext_only(*current->host) && !plaintext_command(lower))
            return js::Value::boolean(false);
        return js::Value::boolean(true);
    });
    document_method(in, document, "queryCommandState", 1, [](Realm::Internals& internals, dom::Document&, Args args) -> Native {
        std::optional<std::string> const name = internals.to_utf8(js::argument(args, 0));
        if (!name)
            return std::nullopt;
        std::string const lower = lowered(*name);
        if (lower == "stylewithcss")
            return js::Value::boolean(internals.style_with_css);
        std::optional<Current> const current = current_selection(internals);
        if (current && lower.starts_with("justify")) {
            // True only when every block the selection reaches is aligned so.
            std::string_view const wanted = alignment_name(lower);
            for (dom::Element* block : blocks_in(*current)) {
                if (alignment_of_block(internals, *block) != wanted)
                    return js::Value::boolean(false);
            }
            return js::Value::boolean(true);
        }
        InlineStyle const* const style = inline_style(lower);
        if (!current || !style)
            return js::Value::boolean(false);
        return js::Value::boolean(formatting_ancestor(*current->range->start_node, *current->host, style->names) != nullptr);
    });
    document_method(in, document, "queryCommandIndeterm", 1, [](Realm::Internals&, dom::Document&, Args) -> Native {
        return js::Value::boolean(false);
    });
    document_method(in, document, "queryCommandValue", 1, [](Realm::Internals& internals, dom::Document&, Args args) -> Native {
        std::optional<std::string> const name = internals.to_utf8(js::argument(args, 0));
        if (!name)
            return std::nullopt;
        std::string const lower = lowered(*name);
        if (lower == "defaultparagraphseparator")
            return internals.string(internals.default_paragraph_separator);
        if (lower.starts_with("justify")) {
            if (std::optional<Current> const current = current_selection(internals))
                return internals.string(alignment_of(internals, *current));
            return internals.string("left");
        }
        if (lower == "formatblock") {
            if (std::optional<Current> const current = current_selection(internals)) {
                dom::Element* const block = block_of(*current->range->start_node, *current->host);
                if (block != current->host)
                    return internals.string(block->local_name());
            }
        }
        return internals.string("");
    });
}

}
