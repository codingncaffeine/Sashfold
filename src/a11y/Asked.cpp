#include "a11y/Asked.h"

#include "a11y/Tree.h"
#include "css/ComputedStyle.h"

#include <cmath>
#include <cstdio>

namespace sashfold::a11y {

namespace {

Reply::Box box_of(std::size_t run, std::uint32_t from, std::uint32_t to, Rect const& at)
{
    return { static_cast<std::uint32_t>(run), from, to, at.x, at.y, at.width, at.height };
}

std::optional<Reply::Box> character_at(Tree& tree, Question const& question)
{
    for (std::size_t run = 0; run < question.runs.size(); ++run) {
        NodeId const leaf = question.runs[run].node;
        for (Tree::InlineTextBox const& box : tree.inline_text_boxes(leaf)) {
            Rect const& r = box.bounds;
            if (question.x < r.x || question.y < r.y || question.x >= r.x + r.width || question.y >= r.y + r.height)
                continue;
            for (std::uint32_t at = box.start; at < box.end; ++at) {
                for (Rect const& c : tree.text_bounds(leaf, at, at + 1)) {
                    if (question.x >= c.x && question.x < c.x + c.width)
                        return box_of(run, at, at + 1, c);
                }
            }
            return box_of(run, box.start, box.start, r);
        }
    }
    return std::nullopt;
}

// A run's element's style, under the names ATK has for text attributes.
std::vector<Reply::Said> style_of(Tree& tree, NodeId id)
{
    std::vector<Reply::Said> out;
    NodeData const* const node = tree.node(id);
    dom::Node const* const dom = node ? node->dom : nullptr;
    dom::Node const* const holder = dom && !dom->is_element() ? dom->parent() : dom;
    PageSource* const source = tree.semantics().source();
    if (!holder || !holder->is_element() || !source)
        return out;
    css::ComputedStyle const* const computed = source->style(static_cast<dom::Element const&>(*holder));
    if (!computed)
        return out;
    // The family the style names first; with none named, the engine's
    // default face is its serif (CSS Fonts §5.1).
    out.push_back({ "family-name", computed->font_family && !computed->font_family->empty() ? computed->font_family->front() : std::string("serif") });
    // Points (CSS px are 0.75 pt), to a hundredth: 13.333px is 10pt.
    char size[32];
    std::snprintf(size, sizeof size, "%gpt", std::round(static_cast<double>(computed->font_size) * 75.0) / 100.0);
    out.push_back({ "size", size });
    out.push_back({ "weight", std::to_string(computed->font_weight) });
    out.push_back({ "style",
        computed->font_style == css::FontStyle::Italic        ? "italic"
            : computed->font_style == css::FontStyle::Oblique ? "oblique"
                                                              : "normal" });
    auto const color = [](Color const& c) { return std::to_string(c.r) + "," + std::to_string(c.g) + "," + std::to_string(c.b); };
    out.push_back({ "fg-color", color(computed->color) });
    if (computed->background_color.a != 0)
        out.push_back({ "bg-color", color(computed->background_color) });
    // The lines on the text: its own and those its ancestors draw.
    std::uint8_t lines = computed->text_decoration_line;
    css::DecorationStyle underline_style = computed->text_decoration_style;
    if (computed->decorations)
        for (css::Decoration const& decoration : *computed->decorations) {
            if ((decoration.lines & css::DecorationLine::Underline) && !(lines & css::DecorationLine::Underline))
                underline_style = decoration.style;
            lines |= decoration.lines;
        }
    out.push_back({ "underline",
        !(lines & css::DecorationLine::Underline)            ? "none"
            : underline_style == css::DecorationStyle::Double ? "double"
            : underline_style == css::DecorationStyle::Wavy   ? "error"
                                                              : "single" });
    out.push_back({ "strikethrough", (lines & css::DecorationLine::LineThrough) ? "true" : "false" });
    return out;
}

}

Reply answered(Tree& tree, Question const& question)
{
    Reply reply;
    switch (question.kind) {
    case Question::Kind::Focus: tree.focus(question.node); break;
    case Question::Kind::Act: tree.do_action(question.node, question.text); break;
    case Question::Kind::SetValue: tree.set_value(question.node, question.text); break;
    case Question::Kind::Select: tree.set_text_selection(question.node, question.from, question.to); break;
    case Question::Kind::Lines:
        for (std::size_t run = 0; run < question.runs.size(); ++run) {
            for (Tree::InlineTextBox const& box : tree.inline_text_boxes(question.runs[run].node))
                reply.boxes.push_back(box_of(run, box.start, box.end, box.bounds));
        }
        break;
    case Question::Kind::Bounds:
        for (std::size_t run = 0; run < question.runs.size(); ++run) {
            Question::Run const& asked = question.runs[run];
            for (Rect const& box : tree.text_bounds(asked.node, asked.from, asked.to))
                reply.boxes.push_back(box_of(run, asked.from, asked.to, box));
        }
        break;
    case Question::Kind::Point:
        if (std::optional<Reply::Box> const at = character_at(tree, question))
            reply.boxes.push_back(*at);
        break;
    case Question::Kind::Style: reply.style = style_of(tree, question.node); break;
    }
    return reply;
}

}
