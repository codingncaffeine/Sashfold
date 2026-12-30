// The text of an element as it is rendered (HTML §3.2.7, the "rendered text
// collection steps"): what innerText and outerText answer. Whitespace is
// collapsed as the element's lines collapse it, a <br> is a line break,
// a block starts a line of its own, a paragraph has a blank line around it,
// a table's cells are parted by tabs and its rows by line breaks, and what
// is not shown is left out.
#include "bindings/NodeSupport.h"
#include "core/Unicode.h"
#include "css/ComputedStyle.h"
#include "html/Serializer.h"
#include "layout/Layout.h"

#include <algorithm>
#include <string>

namespace sashfold::bindings {

namespace {

using css::Display;

bool is_collapsible(char32_t c)
{
    return c == U' ' || c == U'\t' || c == U'\n';
}

// An element whose box shows something other than its children: they are
// not rendered, whatever their style says.
bool shows_no_children(dom::Element const& element)
{
    if (element.is_html()) {
        static constexpr std::string_view names[] = { "audio", "canvas", "embed", "iframe", "img", "input", "meter", "noscript", "object",
            "progress", "textarea", "video" };
        return std::ranges::find(names, element.local_name()) != std::end(names);
    }
    if (element.namespace_uri() == dom::ns::svg) {
        static constexpr std::string_view names[] = { "a", "foreignObject", "g", "svg", "switch", "text", "textPath", "tspan" };
        return std::ranges::find(names, element.local_name()) == std::end(names);
    }
    return false;
}

// A closed <details> shows its first summary and nothing else.
bool folded_away(dom::Element const& parent, dom::Node const& child)
{
    if (!parent.is_html("details") || parent.has_attribute("open"))
        return false;
    for (dom::Node const* const one : parent.children()) {
        if (one->is_element() && static_cast<dom::Element const&>(*one).is_html("summary"))
            return one != &child;
    }
    return true;
}

class Collector {
public:
    explicit Collector(Realm::Internals& in)
        : m_in(in)
    {
    }

    css::ComputedStyle const* style_of(dom::Element const& element) const
    {
        Realm::Internals* const owner = realm_of_document(m_in, element.document());
        Realm::Internals& with = owner ? *owner : m_in;
        return with.hooks.computed_style ? with.hooks.computed_style(element) : nullptr;
    }

    // Whether the element is rendered, or its children are in its place.
    bool is_rendered(dom::Element const& element) const
    {
        if (!element.is_connected())
            return false;
        dom::Node const* below = nullptr;
        for (dom::Node const* at = &element; at && at->type() != dom::NodeType::Document; at = dom::flat_parent(*at)) {
            if (!at->is_element())
                return false;
            auto const& one = static_cast<dom::Element const&>(*at);
            css::ComputedStyle const* const style = style_of(one);
            if (!style || style->display == Display::None)
                return false;
            if (below && (shows_no_children(one) || folded_away(one, *below)))
                return false;
            if (!dom::flat_parent(*at))
                return false;
            below = at;
        }
        return true;
    }

    void children(dom::Element const& element, css::ComputedStyle const& style)
    {
        if (shows_no_children(element))
            return;
        bool const select = element.is_html("select");
        bool const was_in_select = m_in_select;
        m_in_select = select || (m_in_select && !element.is_html("option"));
        for (dom::Node const* const child : element.children()) {
            // A shadow host's child that no slot takes, and a slot's own
            // while it shows others, are shown nowhere.
            if (!dom::flat_parent(*child) || folded_away(element, *child))
                continue;
            if (child->is_text())
                text(static_cast<dom::Text const&>(*child), element, style);
            else if (child->is_element())
                node(static_cast<dom::Element const&>(*child));
        }
        m_in_select = was_in_select;
    }

    std::string take() { return std::move(m_out); }

private:
    // --- What is written ---

    void raw(std::string_view text)
    {
        // The line breaks blocks asked for: as many as the greediest of
        // them did, and none before the first text.
        if (!m_out.empty())
            m_out.append(static_cast<std::size_t>(m_breaks), '\n');
        m_breaks = 0;
        m_out += text;
    }

    // A block begins or ends: its line is over, whose last space hangs.
    void new_line()
    {
        m_space = Space::None;
        m_line_start = true;
    }

    void breaks(int count)
    {
        new_line();
        m_breaks = std::max(m_breaks, count);
    }

    // Something that stands on the line is next: the space before it shows.
    void on_the_line()
    {
        if (m_space == Space::Shown)
            raw(" ");
        m_space = Space::None;
        m_line_start = false;
    }

    // --- What is read ---

    void text(dom::Text const& node, dom::Element const& parent, css::ComputedStyle const& style)
    {
        if (m_in_select)
            return;
        if (parent.namespace_uri() == dom::ns::svg && !parent.is_svg("text") && !parent.is_svg("tspan") && !parent.is_svg("textPath")
            && !in_svg_text(parent))
            return;
        std::u32string const data = decode_utf8(node.data, true);
        // Between a table's rows and cells there is no line for a space.
        if (css::is_table_display(style.display) || (css::is_table_internal(style.display) && style.display != Display::TableCell && style.display != Display::TableCaption)) {
            if (std::ranges::all_of(data, is_collapsible))
                return;
        }
        bool const shown = style.visibility == css::Visibility::Visible;
        bool const keeps_spaces = style.white_space == css::WhiteSpace::Pre || style.white_space == css::WhiteSpace::PreWrap
            || style.white_space == css::WhiteSpace::BreakSpaces;
        bool const keeps_lines = keeps_spaces || style.white_space == css::WhiteSpace::PreLine;
        std::u32string const changed = style.text_transform == css::TextTransform::None ? data : layout::transformed_text(data, style.text_transform);
        std::string run;
        auto const write_run = [&] {
            if (!run.empty())
                raw(run);
            run.clear();
        };
        for (char32_t const c : changed) {
            if (c == U'\n' && keeps_lines) {
                write_run();
                new_line();
                if (shown)
                    raw("\n");
                continue;
            }
            if (is_collapsible(c) && !keeps_spaces) {
                if (!m_line_start && m_space == Space::None) {
                    write_run();
                    m_space = shown ? Space::Shown : Space::Hidden;
                }
                continue;
            }
            if (m_space != Space::None || m_line_start)
                on_the_line();
            if (!shown)
                continue;
            // The one capital that is two letters.
            if (c == 0x00DF && style.text_transform == css::TextTransform::Uppercase)
                run += "SS";
            else
                append_utf8(run, c);
        }
        write_run();
    }

    static bool in_svg_text(dom::Element const& element)
    {
        for (dom::Node const* at = element.parent(); at && at->is_element(); at = at->parent()) {
            auto const& one = static_cast<dom::Element const&>(*at);
            if (one.is_svg("text"))
                return true;
            if (one.namespace_uri() != dom::ns::svg)
                return false;
        }
        return false;
    }

    // The display of the element's box: a float, or an item of a flex or
    // grid container, is a block whatever it says (CSS Display 3 §2.7).
    Display box_display(dom::Element const& element, css::ComputedStyle const& style) const
    {
        if (style.display != Display::Inline && style.display != Display::InlineBlock && style.display != Display::InlineTable
            && style.display != Display::InlineFlex && style.display != Display::InlineGrid)
            return style.display;
        if (style.floating != css::Float::None)
            return Display::Block;
        for (dom::Node const* at = dom::flat_parent(element); at && at->is_element(); at = dom::flat_parent(*at)) {
            Display const around = display_of(static_cast<dom::Element const&>(*at));
            if (around == Display::Contents)
                continue;
            bool const items = around == Display::Flex || around == Display::Grid || around == Display::InlineFlex || around == Display::InlineGrid;
            return items ? Display::Block : style.display;
        }
        return style.display;
    }

    void node(dom::Element const& element)
    {
        css::ComputedStyle const* const style = style_of(element);
        if (!style || style->display == Display::None)
            return;
        // A <select> shows its options, each on a line of its own, and the
        // groups they are in; nothing else inside it is shown.
        bool const option = element.is_html("option") || element.is_html("optgroup");
        if (m_in_select && !option) {
            children(element, *style);
            return;
        }
        bool const shown = style->visibility == css::Visibility::Visible;
        Display const display = box_display(element, *style);
        if (element.is_html("br")) {
            new_line();
            if (shown)
                raw("\n");
            return;
        }
        if (display == Display::Contents) {
            children(element, *style);
            return;
        }
        bool const block = css::is_block_level_display(display) || display == Display::TableCaption || (m_in_select && option);
        int const around = !shown ? 0 : element.is_html("p") ? 2 : block ? 1 : 0;
        if (around > 0)
            breaks(around);
        // Its contents have lines of their own: the space at either end of
        // them goes.
        bool const own_lines = block || css::is_table_internal(display);
        bool const atom = !own_lines
            && (display != Display::Inline || element.is_svg("svg") || element.is_html("select") || (element.is_html() && shows_no_children(element)));
        if (atom)
            on_the_line();
        if (own_lines || (atom && !shows_no_children(element)))
            new_line();
        children(element, *style);
        if (own_lines)
            new_line();
        if (atom) {
            m_space = Space::None;
            m_line_start = false;
        }
        if (shown && display == Display::TableCell && cell_follows(element))
            raw("\t");
        if (shown && display == Display::TableRow && row_follows(element))
            raw("\n");
        if (around > 0)
            breaks(around);
    }

    Display display_of(dom::Element const& element) const
    {
        css::ComputedStyle const* const style = style_of(element);
        return style ? style->display : Display::None;
    }

    // Whether another cell of the same row comes after this one.
    bool cell_follows(dom::Element const& cell) const
    {
        for (dom::Element const* at = next_element_sibling(cell); at; at = next_element_sibling(*at)) {
            Display const display = display_of(*at);
            if (display == Display::TableCell)
                return true;
            if (display != Display::None)
                return false;
        }
        return false;
    }

    // Whether another row of the same table comes after this one.
    bool row_follows(dom::Element const& row) const
    {
        auto const is_group = [](Display display) {
            return display == Display::TableRowGroup || display == Display::TableHeaderGroup || display == Display::TableFooterGroup;
        };
        for (dom::Element const* from = &row; from;) {
            for (dom::Element const* at = next_element_sibling(*from); at; at = next_element_sibling(*at)) {
                Display const display = display_of(*at);
                if (display == Display::TableRow)
                    return true;
                if (!is_group(display))
                    continue;
                for (dom::Node const* const child : at->children()) {
                    if (child->is_element() && display_of(static_cast<dom::Element const&>(*child)) == Display::TableRow)
                        return true;
                }
            }
            dom::Node const* const parent = from->parent();
            from = parent && parent->is_element() && is_group(display_of(static_cast<dom::Element const&>(*parent)))
                ? static_cast<dom::Element const*>(parent)
                : nullptr;
        }
        return false;
    }

    Realm::Internals& m_in;
    std::string m_out;
    int m_breaks = 0;
    // A collapsible space not written yet, which shows only if something
    // follows it on its line; and whether the line has nothing on it.
    enum class Space { None, Shown, Hidden } m_space = Space::None;
    bool m_line_start = true;
    bool m_in_select = false;
};

}

std::string rendered_text(Realm::Internals& in, dom::Element const& element)
{
    Collector collector(in);
    if (!collector.is_rendered(element))
        return html::text_content(element);
    collector.children(element, *collector.style_of(element));
    return collector.take();
}

namespace {

// HTML §3.2.7 "the rendered text fragment": the text's lines as text nodes,
// a <br> between each two. A carriage return and line feed are one break.
std::vector<dom::Node*> text_with_breaks(dom::Document& document, std::string_view text)
{
    std::vector<dom::Node*> nodes;
    std::size_t from = 0;
    for (;;) {
        std::size_t const end = text.find_first_of("\r\n", from);
        std::string_view const line = text.substr(from, end == std::string_view::npos ? end : end - from);
        if (!line.empty()) {
            dom::Text* const node = document.create<dom::Text>();
            node->data = std::string(line);
            nodes.push_back(node);
        }
        if (end == std::string_view::npos)
            return nodes;
        nodes.push_back(document.create<dom::Element>(std::string(dom::ns::html), "br"));
        from = end + (text.substr(end, 2) == "\r\n" ? 2 : 1);
    }
}

// "Merge with the next text node": a text node takes the data of the one
// right after it, which goes.
void merge_with_next(Realm::Internals& in, dom::Node& node)
{
    dom::Node* const next = next_sibling_of(node);
    if (!next || !next->is_text())
        return;
    replace_data(in, node, data_units(node).size(), 0, data_units(*next));
    remove_node(in, *next);
}

}

Native set_inner_text(Realm::Internals& in, dom::Element& element, std::string_view text)
{
    replace_children_with(in, element, text_with_breaks(element.document(), text));
    return js::Value::undefined();
}

Native set_outer_text(Realm::Internals& in, dom::Element& element, std::string_view text)
{
    dom::Node* const parent = element.parent();
    if (!parent)
        return in.throw_dom_exception("NoModificationAllowedError", "The element has no parent to put the text in.");
    dom::Node* const next = next_sibling_of(element);
    dom::Node* const previous = element.previous_sibling();
    dom::Node* const fragment = element.document().create<dom::DocumentFragment>();
    for (dom::Node* const node : text_with_breaks(element.document(), text))
        fragment->append_child(*node);
    if (fragment->children().empty())
        fragment->append_child(*element.document().create<dom::Text>());
    if (!pre_insert(in, *parent, *fragment, &element))
        return std::nullopt;
    remove_node(in, element);
    if (next && next->previous_sibling() && next->previous_sibling()->is_text())
        merge_with_next(in, *next->previous_sibling());
    if (previous && previous->is_text())
        merge_with_next(in, *previous);
    return js::Value::undefined();
}

}
