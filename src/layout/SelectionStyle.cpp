#include "layout/SelectionStyle.h"

#include "dom/Dom.h"
#include "layout/RunGlyphs.h"

#include <algorithm>
#include <limits>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

namespace sashfold::layout {

namespace {

// The characters (code points) of each text node that are selected.
using SelectedText = std::unordered_map<dom::Node const*, std::pair<std::uint32_t, std::uint32_t>>;

constexpr std::uint32_t to_the_end = std::numeric_limits<std::uint32_t>::max();

// How many code points the first `units` UTF-16 units of a text come to.
std::uint32_t code_points_in(std::string const& data, std::uint32_t units)
{
    std::uint32_t points = 0;
    std::uint32_t seen = 0;
    for (char const c : data) {
        auto const byte = static_cast<unsigned char>(c);
        if ((byte & 0xC0) == 0x80)
            continue; // inside a character
        if (seen >= units)
            break;
        seen += byte >= 0xF0 ? 2 : 1;
        ++points;
    }
    return points;
}

dom::Node const* after_subtree(dom::Node const* node)
{
    for (; node; node = node->parent()) {
        dom::Node const* const parent = node->parent();
        if (parent && node->index() + 1 < parent->children().size())
            return parent->children()[node->index() + 1];
    }
    return nullptr;
}

dom::Node const* following(dom::Node const* node)
{
    return node->children().empty() ? after_subtree(node) : node->children().front();
}

// The first node at or past a place between nodes.
dom::Node const* node_at(SelectionEnd const& end)
{
    std::vector<dom::Node*> const& children = end.node->children();
    return end.offset < children.size() ? children[end.offset] : after_subtree(end.node);
}

// The text from one place to another; nothing when the second is not after
// the first in the tree.
std::optional<SelectedText> text_between(SelectionEnd const& from, SelectionEnd const& to)
{
    SelectedText out;
    bool const from_text = from.node->is_text();
    bool const to_text = to.node->is_text();
    if (from.node == to.node && from.offset > to.offset)
        return std::nullopt;
    dom::Node const* const stop = to_text ? to.node : node_at(to);
    dom::Node const* at = from_text ? from.node : node_at(from);
    for (; at && at != stop; at = following(at)) {
        if (at->is_text())
            out.insert_or_assign(at, std::pair { 0u, to_the_end });
    }
    if (at != stop)
        return std::nullopt;
    if (to_text)
        out.insert_or_assign(to.node, std::pair { 0u, code_points_in(static_cast<dom::Text const&>(*to.node).data, to.offset) });
    if (from_text) {
        if (auto const it = out.find(from.node); it != out.end())
            it->second.first = code_points_in(static_cast<dom::Text const&>(*from.node).data, from.offset);
    }
    return out;
}

struct Highlighter {
    LayoutResult& page;
    SelectedText const& selected;
    HighlightStyleOf const& style_of;
    std::unordered_map<dom::Element const*, std::optional<css::HighlightStyle>> highlights;
    std::unordered_map<css::ComputedStyle const*, css::ComputedStyle const*> worn;
    bool changed = false;

    std::optional<css::HighlightStyle> const& highlight_of(dom::Element const& element)
    {
        auto const [it, added] = highlights.try_emplace(&element);
        if (added)
            it->second = style_of(element);
        return it->second;
    }

    // A text's style under the highlight (§3.6.3): its own decorations are
    // drawn in the highlight's color where that sets one, and the
    // highlight's decorations go over them in their own.
    css::ComputedStyle const* worn_by(css::ComputedStyle const& style, css::HighlightStyle const& highlight)
    {
        css::ComputedStyle const*& made = worn[&style];
        if (made)
            return made;
        auto const own = std::make_shared<css::ComputedStyle>(style);
        css::ComputedStyle const& asked = highlight.style;
        std::vector<css::Decoration> lines = style.all_decorations();
        if (highlight.sets_color) {
            own->color = asked.color;
            own->text_fill_color = asked.text_fill_color;
            for (css::Decoration& line : lines)
                line.color = own->text_ink();
        }
        own->decorations = lines.empty() ? nullptr : std::make_shared<std::vector<css::Decoration> const>(std::move(lines));
        own->text_decoration_line = asked.text_decoration_line;
        own->text_decoration_style = asked.text_decoration_style;
        own->text_decoration_color = asked.text_decoration_color;
        own->text_decoration_current_color = asked.text_decoration_current_color;
        own->text_decoration_thickness = asked.text_decoration_thickness;
        own->text_underline_offset = asked.text_underline_offset;
        own->text_decoration_inset = nullptr;
        if (highlight.sets_shadow)
            own->text_shadow = asked.text_shadow;
        made = own.get();
        page.owned_styles.push_back(own);
        return made;
    }

    void restyle(Fragment& box)
    {
        for (Fragment& child : box.children)
            restyle(child);
        if (std::none_of(box.runs.begin(), box.runs.end(), [&](TextRun const& run) { return run.source && selected.contains(run.source); }))
            return;
        std::vector<TextRun> runs;
        runs.reserve(box.runs.size() + 2);
        for (TextRun& run : box.runs) {
            auto const found = run.source ? selected.find(run.source) : selected.end();
            if (found == selected.end() || !run.element || !run.style || !run.fonts) {
                runs.push_back(std::move(run));
                continue;
            }
            std::size_t const length = run.text.size();
            auto const inside = [&](std::uint32_t point) {
                return point <= run.source_from ? std::size_t { 0 } : std::min<std::size_t>(point - run.source_from, length);
            };
            std::size_t from = inside(found->second.first);
            std::size_t to = inside(found->second.second);
            std::optional<css::HighlightStyle> const& highlight = highlight_of(*run.element);
            if (from >= to || !highlight) {
                runs.push_back(std::move(run));
                continue;
            }
            if (run.source_reversed) {
                std::size_t const first = length - to;
                to = length - from;
                from = first;
            }
            // Never inside what is drawn as one: a ligature is selected whole.
            while (from > 0 && !run_cut_allowed(run, from))
                --from;
            while (to < length && !run_cut_allowed(run, to))
                ++to;
            if (from > 0)
                runs.push_back(part_of_run(run, 0, from));
            TextRun part = from == 0 && to == length ? run : part_of_run(run, from, to);
            auto const decor = std::make_shared<RunDecor>(part.decor ? *part.decor : RunDecor {});
            decor->behind = highlight->style.background_color;
            decor->behind_under_shadows = highlight->sets_shadow;
            part.decor = decor;
            part.style = worn_by(*run.style, *highlight);
            runs.push_back(std::move(part));
            if (to < length)
                runs.push_back(part_of_run(run, to, length));
            changed = true;
        }
        box.runs = std::move(runs);
    }
};

}

bool style_selection(LayoutResult& page, SelectionEnd a, SelectionEnd b, HighlightStyleOf const& style_of)
{
    if (!a.node || !b.node || (a.node == b.node && a.offset == b.offset))
        return false;
    std::optional<SelectedText> selected = text_between(a, b);
    if (!selected)
        selected = text_between(b, a);
    if (!selected || selected->empty())
        return false;
    Highlighter highlighter { page, *selected, style_of, {}, {}, false };
    highlighter.restyle(page.root);
    return highlighter.changed;
}

}
