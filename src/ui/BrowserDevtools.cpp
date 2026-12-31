// The developer tools: the panel under the page. An inspector — the document's
// tree, the rules that style the inspected element, its box and its computed
// style — and the page's console, with a line to type into.
//
// One pass lays the panel out. It draws while it goes when it is given a
// picture to draw on, and always leaves a list of what can be pressed, so
// that a press and a picture can never disagree about where anything is.

#include "ui/BrowserImpl.h"

#include "css/StyleResolver.h"
#include "text/FontManager.h"

namespace sashfold::ui {

namespace {

text::FontStack const& code_fonts(bool bold = false)
{
    text::FontRequest request;
    request.families = { "monospace" };
    request.weight = bold ? 700 : 400;
    request.page_fonts = false;
    return text::FontManager::instance().resolve(request);
}

float code_width(std::u32string_view text, float size) { return code_fonts().measure(text, size); }

// Draws a string in the code face and answers with where it ends.
float draw_code(Bitmap* onto, std::u32string_view text, float x, Rect const& row, float size, Color color, bool struck = false)
{
    text::FontStack const& fonts = code_fonts();
    text::TextShaping shaping;
    shaping.size = size;
    shaping.paragraph = true;
    std::shared_ptr<text::ShapedText const> const shaped = fonts.shape(text, shaping);
    text::FaceMetrics const metrics = fonts.primary().metrics(size);
    float const baseline
        = static_cast<float>(row.y) + (static_cast<float>(row.height) - metrics.ascent - metrics.descent) / 2 + metrics.ascent;
    float const from = x;
    for (text::PlacedGlyph const& glyph : shaped->glyphs) {
        if (onto)
            glyph.face->draw_glyph(*onto, glyph.glyph, x + glyph.x_offset, baseline + glyph.y_offset, size, color, false, false);
        x += glyph.advance;
    }
    if (onto && struck)
        onto->fill_rect(Rect { static_cast<int>(from), row.y + row.height / 2, static_cast<int>(x - from + 0.5f), 1 }, color);
    return x;
}

std::string shortened(std::string text, std::size_t most)
{
    std::u32string const whole = decode_utf8(text);
    if (whole.size() <= most)
        return text;
    std::string out;
    for (char32_t const c : std::u32string_view(whole).substr(0, most))
        append_utf8(out, c);
    return out + "\xE2\x80\xA6";
}

std::string in_lower_case(std::string_view text)
{
    std::string out(text);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

// The elements whose tags are never closed.
bool is_void(dom::Element const& element)
{
    static constexpr std::string_view names[]
        = { "area", "base", "br", "col", "embed", "hr", "img", "input", "link", "meta", "source", "track", "wbr" };
    return element.is_html() && std::find(std::begin(names), std::end(names), element.local_name()) != std::end(names);
}

// What the tree shows of a node: elements, words, comments and the doctype;
// the space between tags is left out.
bool shown_in_tree(dom::Node const& node)
{
    if (node.is_text())
        return !collapse_whitespace(static_cast<dom::Text const&>(node).data).empty();
    return node.is_element() || node.type() == dom::NodeType::Comment || node.type() == dom::NodeType::DocumentType;
}

// An element that holds a few words and nothing else is one line.
std::optional<std::string> words_alone(dom::Element const& element)
{
    std::string words;
    for (dom::Node const* child : element.children()) {
        if (!child->is_text())
            return std::nullopt;
        words += static_cast<dom::Text const*>(child)->data;
    }
    words = collapse_whitespace(words);
    return words.size() <= 80 ? std::optional(words) : std::nullopt;
}

} // namespace

// --- The document as a tree ----------------------------------------------------------

bool Browser::Impl::tree_open(Tab const& tab, dom::Element const& element)
{
    bool const at_first = element.is_html("html") || element.is_html("body");
    return at_first != tab.tree_toggled.contains(&element);
}

void Browser::Impl::build_tree(Tab const& tab, dom::Node const& node, int depth, std::vector<TreeLine>& lines)
{
    for (dom::Node const* child : node.children()) {
        if (!shown_in_tree(*child))
            continue;
        TreeLine line { depth, child, {}, false, false, false };
        auto const say = [&line](std::string text, TreeInk ink) { line.parts.emplace_back(std::move(text), ink); };
        if (child->is_text()) {
            say(shortened(collapse_whitespace(static_cast<dom::Text const*>(child)->data), 200), TreeInk::Words);
            lines.push_back(std::move(line));
            continue;
        }
        if (child->type() == dom::NodeType::Comment) {
            say("<!--" + shortened(collapse_whitespace(static_cast<dom::Comment const*>(child)->data), 160) + "-->", TreeInk::Quiet);
            lines.push_back(std::move(line));
            continue;
        }
        if (child->type() == dom::NodeType::DocumentType) {
            say("<!DOCTYPE " + static_cast<dom::DocumentType const*>(child)->name + ">", TreeInk::Quiet);
            lines.push_back(std::move(line));
            continue;
        }
        auto const& element = static_cast<dom::Element const&>(*child);
        std::string const name = element.local_name();
        say("<", TreeInk::Mark);
        say(name, TreeInk::Tag);
        for (dom::Attr const& attribute : element.attributes()) {
            say(" " + attribute.qualified_name(), TreeInk::Attribute);
            if (!attribute.value.empty()) {
                say("=\"", TreeInk::Mark);
                say(shortened(attribute.value, 120), TreeInk::Value);
                say("\"", TreeInk::Mark);
            }
        }
        say(">", TreeInk::Mark);
        auto const close = [&] {
            say("</", TreeInk::Mark);
            say(name, TreeInk::Tag);
            say(">", TreeInk::Mark);
        };
        bool const holds = std::any_of(element.children().begin(), element.children().end(), [](dom::Node const* one) { return shown_in_tree(*one); });
        std::optional<std::string> const words = holds ? words_alone(element) : std::nullopt;
        if (!holds || words) {
            if (words)
                say(*words, TreeInk::Words);
            if (!is_void(element))
                close();
            lines.push_back(std::move(line));
            continue;
        }
        line.holds = true;
        line.open = tree_open(tab, element);
        if (!line.open) {
            say("\xE2\x80\xA6", TreeInk::Quiet);
            close();
            lines.push_back(std::move(line));
            continue;
        }
        lines.push_back(std::move(line));
        build_tree(tab, element, depth + 1, lines);
        TreeLine end { depth, child, {}, false, false, true };
        end.parts = { { "</", TreeInk::Mark }, { name, TreeInk::Tag }, { ">", TreeInk::Mark } };
        lines.push_back(std::move(end));
    }
}

std::vector<Browser::Impl::TreeLine> Browser::Impl::tree_lines(Tab const& tab) const
{
    std::vector<TreeLine> lines;
    if (tab.document)
        build_tree(tab, *tab.document, 0, lines);
    return lines;
}

dom::Element const* Browser::Impl::element_of(dom::Node const* node)
{
    for (dom::Node const* current = node; current; current = current->parent()) {
        if (current->is_element())
            return static_cast<dom::Element const*>(current);
    }
    return nullptr;
}

std::string Browser::Impl::node_summary(dom::Node const* node)
{
    dom::Element const* const element = element_of(node);
    if (!element)
        return {};
    std::string summary = element->local_name();
    if (dom::Attr const* const id = element->find_attribute("id"))
        summary += "#" + id->value;
    if (dom::Attr const* const classes = element->find_attribute("class")) {
        std::string name;
        for (char const c : classes->value + " ") {
            if (c == ' ' || c == '\t' || c == '\n') {
                if (!name.empty())
                    summary += "." + name;
                name.clear();
            } else {
                name += c;
            }
        }
    }
    return summary;
}

layout::Fragment const* Browser::Impl::fragment_for(layout::Fragment const& fragment, dom::Element const* target)
{
    if (fragment.element == target)
        return &fragment;
    for (layout::Fragment const& child : fragment.children) {
        if (layout::Fragment const* const found = fragment_for(child, target))
            return found;
    }
    return nullptr;
}

std::string Browser::Impl::number_text(float value)
{
    char buffer[32];
    std::snprintf(buffer, sizeof buffer, "%.2f", static_cast<double>(value));
    std::string text = buffer;
    while (text.size() > 1 && text.back() == '0')
        text.pop_back();
    if (!text.empty() && text.back() == '.')
        text.pop_back();
    return text;
}

// --- Inspecting --------------------------------------------------------------------

// With nothing picked yet, it is the page's body that is shown.
void Browser::Impl::inspect_body(Tab& tab)
{
    if (!tab.inspected && tab.document)
        tab.inspected = body_of(*tab.document);
}

void Browser::Impl::inspect(Tab& tab, dom::Node const* node)
{
    if (node != tab.inspected) {
        devtools.styles_scroll = 0;
        devtools.side_scroll = 0;
    }
    tab.inspected = node;
    if (!node) {
        dirty.mark();
        return;
    }
    // Everything it is in is opened, so that its line is there to be seen.
    for (dom::Node const* above = node->parent(); above; above = above->parent()) {
        if (above->is_element() && !tree_open(tab, static_cast<dom::Element const&>(*above))) {
            auto const& element = static_cast<dom::Element const&>(*above);
            if (!tab.tree_toggled.erase(&element))
                tab.tree_toggled.insert(&element);
        }
    }
    std::vector<TreeLine> const lines = tree_lines(tab);
    int const visible = std::max(1, layout_chrome().devtools_tree.height / devtools_row());
    // (The words of an element shown on one line have no line of their own.)
    dom::Node const* const wanted
        = std::any_of(lines.begin(), lines.end(), [node](TreeLine const& line) { return line.node == node; }) ? node : element_of(node);
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].node != wanted)
            continue;
        int const index = static_cast<int>(i);
        if (index < tab.tree_scroll || index >= tab.tree_scroll + visible)
            tab.tree_scroll = std::max(0, index - visible / 2);
        break;
    }
    dirty.mark();
}

void Browser::Impl::inspect_page_point(Tab& tab, float px, float py)
{
    if (dom::Element const* const element = target_at(tab.layout.root, px, py, tab.styles)) {
        devtools.pane = DevtoolsPane::Inspector;
        inspect(tab, element);
        share_devtools();
    }
}

void Browser::Impl::pick_at(Tab& tab, int x, int y)
{
    devtools.picking = false;
    devtools.pointed = nullptr;
    if (std::optional<std::pair<float, float>> const point = page_point(x, y))
        inspect_page_point(tab, point->first, point->second);
    devtools.focus = DevtoolsFocus::Tree;
    dirty.mark();
}

void Browser::Impl::point_devtools(int x, int y)
{
    if (!devtools_open || pages_in_engines)
        return;
    Tab const* const tab = active_tab();
    dom::Node const* pointed = nullptr;
    if (tab && tab->document) {
        if (devtools.picking && hover == Hover::Content) {
            if (std::optional<std::pair<float, float>> const point = page_point(x, y))
                pointed = target_at(tab->layout.root, point->first, point->second, tab->styles);
        } else if (hover == Hover::DevtoolsTree) {
            if (std::optional<DevtoolsSpot> const spot = devtools_spot(x, y); spot && spot->what == DevtoolsSpot::What::Line)
                pointed = spot->node;
        }
    }
    if (pointed != devtools.pointed) {
        devtools.pointed = pointed;
        dirty.mark();
    }
}

void Browser::Impl::start_picking()
{
    if (pages_in_engines) {
        set_devtools(true);
        ask_front([](Browser& page) { page.m_impl->start_picking(); });
        return;
    }
    if (!devtools_open)
        set_devtools(true);
    devtools.picking = !devtools.picking;
    devtools.pointed = nullptr;
    devtools.pane = DevtoolsPane::Inspector;
    dirty.mark();
}

void Browser::Impl::set_devtools(bool open)
{
    if (devtools_open == open)
        return;
    devtools_open = open;
    if (!open) {
        devtools.picking = false;
        devtools.pointed = nullptr;
        devtools.focus = DevtoolsFocus::None;
        devtools.resizing = false;
    }
    if (pages_in_engines) {
        tell_pages([open](Browser& shell) { shell.m_impl->set_devtools(open); });
        dirty.mark();
        return;
    }
    if (engine_self)
        ask_shell([open](Impl& shell, std::size_t) { shell.set_devtools(open); });
    if (Tab* const tab = active_tab()) {
        if (open)
            inspect_body(*tab);
        set_scroll(*tab, tab->scroll_y); // the content is shorter or taller now
    }
    dirty.mark();
}

void Browser::Impl::share_devtools()
{
    if (!engine_self)
        return;
    ask_shell([pane = devtools.pane, side = devtools.side, height = devtools.height](Impl& shell, std::size_t) {
        shell.devtools.pane = pane;
        shell.devtools.side = side;
        if (shell.devtools.height == height)
            return;
        shell.devtools.height = height;
        shell.tell_pages([height](Browser& page) {
            if (page.m_impl->devtools.height == height)
                return;
            page.m_impl->devtools.height = height;
            page.m_impl->dirty.mark();
        });
    });
}

// --- What the panel is made of -------------------------------------------------------

int Browser::Impl::devtools_px(int css) const { return std::max(1, static_cast<int>(static_cast<float>(css) * scale + 0.5f)); }

int Browser::Impl::devtools_row() const { return devtools_px(18); }

int Browser::Impl::devtools_height_in(int content_height) const
{
    if (devtools.height > 0)
        return std::clamp(devtools_px(devtools.height), std::min(devtools_px(120), content_height), std::max(devtools_px(120), content_height - devtools_px(60)));
    return std::min(theme.devtools_height, content_height / 2);
}

Browser::Impl::DevtoolsPlaces Browser::Impl::devtools_places(Rect const& whole) const
{
    DevtoolsPlaces at;
    int const bar = devtools_px(30);
    int const line = theme.border_width;
    int const top = whole.y + line;
    auto const upto = [](int bottom, int y) { return std::max(0, bottom - y); };
    at.tabs = Rect { whole.x, top, whole.width, bar };
    int const body = at.tabs.bottom() + line;
    if (devtools.pane == DevtoolsPane::Console) {
        at.tools = Rect { whole.x, body, whole.width, bar };
        int const input_height = devtools_px(28);
        int const list_top = at.tools.bottom() + line;
        at.input = Rect { whole.x, std::max(list_top, whole.bottom() - input_height), whole.width, std::min(input_height, upto(whole.bottom(), list_top)) };
        at.list = Rect { whole.x, list_top, whole.width, upto(at.input.y - line, list_top) };
        return at;
    }
    // The tree, and beside it one column or two, by the room there is.
    at.wide = whole.width >= devtools_px(960);
    int const tree_width = whole.width * (at.wide ? 46 : 56) / 100;
    int const rest = whole.width - tree_width - line;
    int const first = at.wide ? rest * 54 / 100 : 0;
    at.tools = Rect { whole.x, body, tree_width, bar };
    int const crumbs = devtools_px(24);
    int const tree_top = at.tools.bottom() + line;
    at.crumbs = Rect { whole.x, std::max(tree_top, whole.bottom() - crumbs), tree_width, std::min(crumbs, upto(whole.bottom(), tree_top)) };
    at.tree = Rect { whole.x, tree_top, tree_width, upto(at.crumbs.y - line, tree_top) };
    int x = whole.x + tree_width + line;
    if (at.wide) {
        at.rules_head = Rect { x, body, first, bar };
        at.rules = Rect { x, body + bar + line, first, upto(whole.bottom(), body + bar + line) };
        x += first + line;
    }
    int const side = std::max(0, whole.right() - x);
    at.side_head = Rect { x, body, side, bar };
    at.side = Rect { x, body + bar + line, side, upto(whole.bottom(), body + bar + line) };
    if (!at.wide && devtools.side == DevtoolsSide::Styles)
        at.rules = at.side;
    return at;
}

std::optional<Browser::Impl::DevtoolsSpot> Browser::Impl::devtools_spot(int x, int y)
{
    lay_out_devtools(nullptr);
    for (auto spot = devtools_spots.rbegin(); spot != devtools_spots.rend(); ++spot) {
        if (spot->box.contains(x, y))
            return *spot;
    }
    return std::nullopt;
}

std::vector<std::size_t> Browser::Impl::console_shown(Tab const& tab) const
{
    std::vector<std::size_t> shown;
    std::string const wanted = in_lower_case(devtools.filter.text);
    for (std::size_t i = 0; i < tab.console.size(); ++i) {
        if (wanted.empty() || in_lower_case(tab.console[i]).find(wanted) != std::string::npos)
            shown.push_back(i);
    }
    return shown;
}

void Browser::Impl::lay_out_devtools(Bitmap* onto)
{
    devtools_spots.clear();
    Tab* const tab = active_tab();
    if (!devtools_open || pages_in_engines || !tab)
        return;
    inspect_body(*tab);
    using What = DevtoolsSpot::What;
    Theme const& t = theme;
    Rect const tools = layout_chrome().devtools;
    DevtoolsPlaces const at = devtools_places(tools);
    float const size = t.status_font_size;
    float const code = t.status_font_size;
    int const pad = devtools_px(8);
    int const row_height = devtools_row();
    int const line = t.border_width;

    auto const spot = [&](Rect const& box, What what, std::size_t index = 0, dom::Node const* node = nullptr) {
        if (!box.is_empty())
            devtools_spots.push_back(DevtoolsSpot { box, what, index, node });
    };
    auto const under_pointer = [&](Rect const& box) { return box.contains(mouse_x, mouse_y) && !devtools.resizing; };
    auto const fill = [&](Rect const& box, Color color) {
        if (onto)
            onto->fill_rect(box, color);
    };
    auto const round = [&](Rect const& box, int radius, Color color) {
        if (onto)
            onto->fill_round_rect(box, radius, color);
    };
    auto const clip = [&](std::optional<Rect> const& box) {
        if (onto)
            onto->set_clip(box);
    };
    auto const words = [&](std::string_view text, Rect const& box, Color color, bool bold = false) {
        if (onto && box.width > 0)
            draw_text(*onto, ellipsize(decode_utf8(text), static_cast<float>(box.width), size), static_cast<float>(box.x),
                centered_baseline(box, size), size, color, bold);
    };
    auto const width_of = [&](std::string_view text) { return static_cast<int>(text_width(decode_utf8(text), size) + 0.5f); };
    auto const icon = [&](Icon which, Rect const& box, Color color) {
        if (onto)
            draw_icon(*onto, which, box, devtools_px(16), color);
    };
    auto const icon_button = [&](Icon which, Rect const& box, What what, bool on = false) {
        Rect const inner { box.x + line, box.y + devtools_px(3), box.width - 2 * line, box.height - devtools_px(6) };
        if (on || under_pointer(box))
            round(inner, devtools_px(4), t.devtools_hover);
        icon(which, box, on ? t.devtools_accent : t.devtools_text_muted);
        spot(box, what);
    };
    // A field to type in, its words over a hint while it is empty.
    auto const field = [&](DevtoolsField const& held, Rect const& box, std::string_view hint, bool focused, bool in_code) {
        Rect const inner { box.x, box.y, std::max(0, box.width), box.height };
        if (inner.is_empty() || !onto)
            return;
        onto->set_clip(inner);
        std::u32string const text = decode_utf8(held.text);
        std::size_t const typed_at = decode_utf8(held.text.substr(0, held.caret)).size();
        auto const reach = [&](std::size_t count) {
            std::u32string_view const part = std::u32string_view(text).substr(0, count);
            return in_code ? code_width(part, code) : text_width(part, size);
        };
        // The end being typed at stays in sight.
        float const slide = std::max(0.0f, reach(typed_at) - static_cast<float>(inner.width - devtools_px(4)));
        float const x = static_cast<float>(inner.x) - slide;
        if (text.empty()) {
            draw_text(*onto, decode_utf8(hint), x, centered_baseline(inner, size), size, t.devtools_text_muted);
        } else {
            if (focused && held.select_all)
                onto->fill_rect(Rect { static_cast<int>(x), inner.y + devtools_px(3), static_cast<int>(reach(text.size()) + 0.5f), inner.height - devtools_px(6) },
                    t.address_selection);
            if (in_code)
                draw_code(onto, text, x, inner, code, t.devtools_text);
            else
                draw_text(*onto, text, x, centered_baseline(inner, size), size, t.devtools_text);
        }
        if (focused && caret_shown())
            onto->fill_rect(Rect { static_cast<int>(x + reach(typed_at)), inner.y + devtools_px(5), 1, inner.height - devtools_px(10) }, t.devtools_accent);
        onto->set_clip(std::nullopt);
    };
    // A row of names, the one in use underlined. Answers with where it ends.
    auto const names = [&](Rect const& bar, int x, std::span<std::pair<std::string_view, bool> const> offered, What what) {
        for (std::size_t i = 0; i < offered.size(); ++i) {
            Rect const box { x, bar.y, width_of(offered[i].first) + 2 * pad, bar.height };
            if (box.right() > bar.right())
                break;
            if (!offered[i].second && under_pointer(box))
                fill(box, t.devtools_hover);
            words(offered[i].first, Rect { box.x + pad, box.y, box.width - pad, box.height }, offered[i].second ? t.devtools_text : t.devtools_text_muted);
            if (offered[i].second)
                fill(Rect { box.x, box.bottom() - devtools_px(2), box.width, devtools_px(2) }, t.devtools_accent);
            spot(box, what, i);
            x = box.right();
        }
        return x;
    };

    // (A theme may give a color some transparency; nothing is behind this one.)
    Color ground = t.devtools_background;
    ground.a = 0xff;
    fill(tools, ground);
    fill(Rect { tools.x, tools.y, tools.width, line }, t.devtools_border);

    // --- The bar of tools: the picker, the two panes, and closing.
    fill(at.tabs, t.devtools_toolbar);
    fill(Rect { tools.x, at.tabs.bottom(), tools.width, line }, t.devtools_border);
    int const button = at.tabs.height;
    icon_button(Icon::Pick, Rect { at.tabs.x + pad / 2, at.tabs.y, button, button }, What::Pick, devtools.picking);
    int tab_x = at.tabs.x + pad / 2 + button + pad / 2;
    fill(Rect { tab_x, at.tabs.y + devtools_px(7), line, button - devtools_px(14) }, t.devtools_border);
    tab_x += pad / 2;
    std::size_t const errors = static_cast<std::size_t>(
        std::count_if(tab->console.begin(), tab->console.end(), [](std::string const& said) { return said.starts_with("error: "); }));
    for (std::size_t i = 0; i < 2; ++i) {
        bool const here = (i == 0) == (devtools.pane == DevtoolsPane::Inspector);
        std::string_view const name = i == 0 ? "Inspector" : "Console";
        std::string const count = i == 1 && errors > 0 ? (errors > 99 ? std::string("99+") : std::to_string(errors)) : std::string();
        int const count_width = count.empty() ? 0 : std::max(devtools_px(16), width_of(count) + pad);
        Rect const box { tab_x, at.tabs.y, pad + devtools_px(16) + pad / 2 + width_of(name) + (count.empty() ? 0 : pad / 2 + count_width) + pad, button };
        if (here)
            fill(box, t.devtools_background);
        else if (under_pointer(box))
            fill(box, t.devtools_hover);
        if (here)
            fill(Rect { box.x, box.y, box.width, devtools_px(2) }, t.devtools_accent);
        Color const ink = here ? t.devtools_text : t.devtools_text_muted;
        icon(i == 0 ? Icon::Inspect : Icon::Prompt, Rect { box.x + pad, box.y, devtools_px(16), box.height }, here ? t.devtools_accent : ink);
        int const name_x = box.x + pad + devtools_px(16) + pad / 2;
        words(name, Rect { name_x, box.y, width_of(name) + 1, box.height }, ink);
        if (!count.empty()) {
            int const high = devtools_px(16);
            Rect const badge { name_x + width_of(name) + pad / 2, box.y + (box.height - high) / 2, count_width, high };
            round(badge, high / 2, t.devtools_error);
            words(count, Rect { badge.x + (badge.width - width_of(count)) / 2, badge.y, badge.width, badge.height }, t.devtools_background);
        }
        spot(box, What::Pane, i);
        tab_x = box.right();
    }
    icon_button(Icon::Close, Rect { at.tabs.right() - button - pad / 2, at.tabs.y, button, button }, What::Close);

    // --- The console.
    if (devtools.pane == DevtoolsPane::Console) {
        icon_button(Icon::Trash, Rect { at.tools.x + pad / 2, at.tools.y, button, button }, What::ClearConsole);
        icon(Icon::Search, Rect { at.tools.x + pad / 2 + button, at.tools.y, devtools_px(16), button }, t.devtools_text_muted);
        Rect const typed { at.tools.x + pad + button + devtools_px(16) + pad / 2, at.tools.y, at.tools.width - button - devtools_px(16) - 3 * pad, button };
        field(devtools.filter, typed, "Filter output", devtools.focus == DevtoolsFocus::Filter, false);
        spot(typed, What::Filter);
        fill(Rect { tools.x, at.tools.bottom(), tools.width, line }, t.devtools_border);

        std::vector<std::size_t> const shown = console_shown(*tab);
        // Each entry as tall as its lines; the last stands at the foot.
        struct Entry {
            std::string_view level;
            std::vector<std::u32string> lines;
        };
        int const text_x = at.list.x + pad + devtools_px(16) + pad;
        std::size_t const columns = static_cast<std::size_t>(
            std::max(8.0f, static_cast<float>(at.list.right() - pad - text_x) / std::max(1.0f, code_width(U"0", code))));
        std::vector<Entry> entries;
        int total = 0;
        for (std::size_t const index : shown) {
            std::string_view const said = tab->console[index];
            std::size_t const colon = said.find(": ");
            Entry entry;
            entry.level = said.substr(0, std::min(colon, said.size()));
            std::u32string const whole = decode_utf8(colon == std::string_view::npos ? said : said.substr(colon + 2));
            std::size_t from = 0;
            while (from <= whole.size() && entry.lines.size() < 200) {
                std::size_t const end = std::min(whole.find(U'\n', from), whole.size());
                for (std::size_t part = from; part == from || part < end; part += columns)
                    entry.lines.push_back(whole.substr(part, std::min(columns, end - part)));
                from = end + 1;
            }
            total += static_cast<int>(entry.lines.size()) * row_height + devtools_px(4) + line;
            entries.push_back(std::move(entry));
        }
        devtools.console_reach = std::max(0, total - at.list.height);
        devtools.console_back = std::clamp(devtools.console_back, 0, devtools.console_reach);
        clip(at.list);
        int y = total <= at.list.height ? at.list.y : at.list.bottom() - total + devtools.console_back;
        for (Entry const& entry : entries) {
            Rect const box { at.list.x, y, at.list.width, static_cast<int>(entry.lines.size()) * row_height + devtools_px(4) };
            y = box.bottom() + line;
            if (box.bottom() < at.list.y || box.y > at.list.bottom())
                continue;
            bool const failed = entry.level == "error";
            bool const warned = entry.level == "warn" || entry.level == "warning";
            Color const ink = failed ? t.devtools_error : warned ? t.devtools_warning : entry.level == "debug" ? t.devtools_text_muted : t.devtools_text;
            if (failed || warned) {
                Color wash = ink;
                wash.a = 0x1c;
                fill(box, wash);
            }
            Rect const mark { box.x + pad, box.y + devtools_px(2), devtools_px(16), row_height };
            if (failed || warned) {
                round(Rect { mark.x + devtools_px(4), mark.y + (mark.height - devtools_px(8)) / 2, devtools_px(8), devtools_px(8) }, devtools_px(4), ink);
            } else if (entry.level == "input") {
                icon(Icon::Forward, mark, t.devtools_text_muted);
            } else if (entry.level == "result") {
                icon(Icon::Back, mark, t.devtools_text_muted);
            }
            for (std::size_t i = 0; i < entry.lines.size(); ++i) {
                if (onto)
                    draw_code(onto, entry.lines[i], static_cast<float>(text_x), Rect { text_x, mark.y + static_cast<int>(i) * row_height, 1, row_height }, code,
                        entry.level == "result" ? t.devtools_value : ink);
            }
            fill(Rect { box.x, box.bottom(), box.width, line }, t.devtools_hover);
        }
        clip(std::nullopt);
        if (entries.empty() && at.list.height > row_height) {
            std::string const none = tab->console.empty() ? "Nothing logged yet" : "Nothing matches the filter";
            words(none, Rect { at.list.x + (at.list.width - width_of(none)) / 2, at.list.y, at.list.width, at.list.height }, t.devtools_text_muted);
        }
        spot(at.list, What::ConsoleList);
        fill(Rect { tools.x, at.input.y - line, tools.width, line }, t.devtools_border);
        icon(Icon::Forward, Rect { at.input.x + pad, at.input.y, devtools_px(16), at.input.height }, t.devtools_accent);
        field(devtools.input, Rect { text_x, at.input.y, at.input.right() - pad - text_x, at.input.height }, "Run JavaScript in this page",
            devtools.focus == DevtoolsFocus::Input, true);
        spot(at.input, What::Input);
        return;
    }

    // --- The tree, under a field that searches it and over where it stands.
    icon(Icon::Search, Rect { at.tools.x + pad, at.tools.y, devtools_px(16), at.tools.height }, t.devtools_text_muted);
    std::string found;
    if (!devtools.search.text.empty()) {
        std::vector<dom::Element const*> const hits = devtools_matches(*tab);
        auto const here = std::find(hits.begin(), hits.end(), element_of(tab->inspected));
        found = hits.empty() ? "No matches"
            : here == hits.end() ? std::to_string(hits.size()) + (hits.size() == 1 ? " match" : " matches")
                                 : std::to_string(here - hits.begin() + 1) + " of " + std::to_string(hits.size());
    }
    int const found_width = found.empty() ? 0 : width_of(found) + pad;
    Rect const query { at.tools.x + pad + devtools_px(16) + pad / 2, at.tools.y, at.tools.width - devtools_px(16) - 3 * pad - found_width, at.tools.height };
    field(devtools.search, query, "Search HTML", devtools.focus == DevtoolsFocus::Search, false);
    spot(query, What::Search);
    if (!found.empty())
        words(found, Rect { query.right() + pad / 2, query.y, found_width, query.height }, t.devtools_text_muted);
    fill(Rect { tools.x, at.tools.bottom(), tools.width, line }, t.devtools_border);

    auto const ink_of = [&t](TreeInk ink) {
        switch (ink) {
        case TreeInk::Mark: return t.devtools_text_muted;
        case TreeInk::Tag: return t.devtools_tag;
        case TreeInk::Attribute: return t.devtools_attribute;
        case TreeInk::Value: return t.devtools_value;
        case TreeInk::Words: return t.devtools_text;
        case TreeInk::Quiet: return t.devtools_text_muted;
        }
        return t.devtools_text;
    };
    auto const twisty = [&](Rect const& box, bool open) {
        if (!onto)
            return;
        // A triangle of whole rows or columns, the same on every machine.
        int const half = devtools_px(4);
        int const cx = box.x + box.width / 2;
        int const cy = box.y + box.height / 2;
        for (int i = 0; i < half; ++i) {
            if (open)
                onto->fill_rect(Rect { cx - half + 1 + i, cy - half / 2 + i, 2 * (half - i) - 1, 1 }, t.devtools_text_muted);
            else
                onto->fill_rect(Rect { cx - half / 2 + i, cy - half + 1 + i, 1, 2 * (half - i) - 1 }, t.devtools_text_muted);
        }
    };
    std::vector<TreeLine> const lines = tree_lines(*tab);
    int const visible = at.tree.height / row_height;
    tab->tree_scroll = std::clamp(tab->tree_scroll, 0, std::max(0, static_cast<int>(lines.size()) - visible));
    dom::Node const* const chosen = tab->inspected;
    bool const chosen_has_line = std::any_of(lines.begin(), lines.end(), [chosen](TreeLine const& one) { return one.node == chosen; });
    dom::Node const* const marked = chosen_has_line ? chosen : element_of(chosen);
    clip(at.tree);
    for (int i = 0; i <= visible; ++i) {
        std::size_t const index = static_cast<std::size_t>(tab->tree_scroll + i);
        if (index >= lines.size())
            break;
        TreeLine const& one = lines[index];
        Rect const row { at.tree.x, at.tree.y + i * row_height, at.tree.width, std::min(row_height, at.tree.bottom() - at.tree.y - i * row_height) };
        if (row.height <= 0)
            break;
        if (one.node == marked && !one.closes)
            fill(row, t.devtools_selection);
        else if (one.node == devtools.pointed && devtools.pointed)
            fill(row, t.devtools_hover);
        spot(row, What::Line, index, one.node);
        Rect const whole { row.x, row.y, row.width, row_height };
        float x = static_cast<float>(row.x + pad / 2 + one.depth * devtools_px(12));
        Rect const handle { static_cast<int>(x), row.y, devtools_px(14), row_height };
        if (one.holds) {
            twisty(handle, one.open);
            spot(Rect { handle.x, handle.y, handle.width, row.height }, What::Twisty, index, one.node);
        }
        x += static_cast<float>(devtools_px(14));
        for (auto const& [text, ink] : one.parts) {
            if (!onto || x > static_cast<float>(row.right()))
                break;
            x = draw_code(onto, decode_utf8(text), x, whole, code, ink_of(ink));
        }
    }
    clip(std::nullopt);

    // Where the inspected element is: its line of ancestors, the nearest at
    // the right end and as many before it as there is room for.
    fill(at.crumbs, t.devtools_toolbar);
    fill(Rect { at.crumbs.x, at.crumbs.y - line, at.crumbs.width, line }, t.devtools_border);
    std::vector<std::pair<dom::Element const*, int>> trail;
    int trail_width = pad;
    for (dom::Node const* node = element_of(chosen); node; node = node->parent()) {
        if (!node->is_element())
            continue;
        auto const& element = static_cast<dom::Element const&>(*node);
        int const wide = std::min(width_of(node_summary(&element)), devtools_px(220)) + 2 * pad;
        if (!trail.empty() && trail_width + wide > at.crumbs.width)
            break;
        trail.emplace_back(&element, wide);
        trail_width += wide;
    }
    int crumb_x = at.crumbs.x;
    for (auto step = trail.rbegin(); step != trail.rend(); ++step) {
        Rect const box { crumb_x, at.crumbs.y, std::min(step->second, at.crumbs.right() - crumb_x), at.crumbs.height };
        bool const last = step + 1 == trail.rend();
        if (!last && under_pointer(box))
            fill(box, t.devtools_hover);
        words(node_summary(step->first), Rect { box.x + pad, box.y, box.width - 2 * pad + 1, box.height }, last ? t.devtools_accent : t.devtools_text_muted);
        if (!last)
            words("\xE2\x80\xBA", Rect { box.right() - pad / 2, box.y, pad, box.height }, t.devtools_text_muted);
        spot(box, What::Crumb, 0, step->first);
        crumb_x = box.right();
    }

    // --- What styles it, and what it came to.
    fill(Rect { at.tools.right(), at.tools.y, line, tools.bottom() - at.tools.y }, t.devtools_border);
    if (at.wide) {
        words("Styles", Rect { at.rules_head.x + pad, at.rules_head.y, at.rules_head.width - pad, at.rules_head.height }, t.devtools_text);
        fill(Rect { at.rules_head.right(), at.tools.y, line, tools.bottom() - at.tools.y }, t.devtools_border);
        bool const computed = devtools.side == DevtoolsSide::Computed;
        std::pair<std::string_view, bool> const offered[] = { { "Layout", !computed }, { "Computed", computed } };
        names(at.side_head, at.side_head.x, offered, What::WideSide);
    } else {
        std::pair<std::string_view, bool> const offered[] = { { "Styles", devtools.side == DevtoolsSide::Styles },
            { "Layout", devtools.side == DevtoolsSide::Layout }, { "Computed", devtools.side == DevtoolsSide::Computed } };
        names(at.side_head, at.side_head.x, offered, What::Side);
    }

    dom::Element const* const element = element_of(chosen);
    auto const style = element ? tab->styles.find(element) : tab->styles.end();
    Rect const first = at.rules.is_empty() ? at.side : at.rules;
    if (!element) {
        words("Pick an element to see its styles", Rect { first.x + pad, first.y + pad / 2, first.width - 2 * pad, row_height }, t.devtools_text_muted);
        return;
    }
    if (style == tab->styles.end()) {
        words("This element is not styled", Rect { first.x + pad, first.y + pad / 2, first.width - 2 * pad, row_height }, t.devtools_text_muted);
        return;
    }
    // `name: value;`, a colored square before a value that is a color.
    auto const declaration = [&](float x, Rect const& row, std::string_view name, std::string const& value, bool important, bool beaten) {
        if (!onto)
            return;
        Color const quiet = t.devtools_text_muted;
        x = draw_code(onto, decode_utf8(name), x, row, code, beaten ? quiet : t.devtools_attribute, beaten);
        x = draw_code(onto, U": ", x, row, code, quiet, beaten);
        if (std::optional<Color> const color = value.size() <= 64 ? css::parse_color_text(value) : std::nullopt; color && !value.empty()) {
            int const side = devtools_px(10);
            Rect const swatch { static_cast<int>(x + 0.5f), row.y + (row.height - side) / 2, side, side };
            onto->fill_rect(swatch, t.devtools_text_muted);
            onto->fill_rect(Rect { swatch.x + 1, swatch.y + 1, side - 2, side - 2 }, Color::rgb(255, 255, 255));
            onto->fill_rect(Rect { swatch.x + 1, swatch.y + 1, side - 2, side - 2 }, *color);
            x += static_cast<float>(side + devtools_px(4));
        }
        x = draw_code(onto, decode_utf8(shortened(value, 200)), x, row, code, beaten ? quiet : t.devtools_value, beaten);
        if (important)
            x = draw_code(onto, U" !important", x, row, code, beaten ? quiet : t.devtools_warning, beaten);
        draw_code(onto, U";", x, row, code, quiet, beaten);
    };

    if (!at.rules.is_empty()) {
        struct Shown {
            std::string selector;
            std::string from;
            std::vector<css::Declaration> declarations;
        };
        std::vector<Shown> rules;
        if (dom::Attr const* const own = element->find_attribute("style"))
            rules.push_back({ "element", "inline", css::parse_declaration_list(own->value) });
        if (tab->style_set) {
            for (css::AppliedRule& rule : css::applied_rules(*element, *tab->style_set, tab->styles)) {
                std::string from = rule.user_agent ? "browser" : rule.user ? "user" : "page";
                if (!rule.user_agent && rule.sheet) {
                    std::string const path = rule.sheet->serialize_path();
                    HistoryEntry const* const entry = tab->current();
                    std::string const file = path.substr(path.rfind('/') + 1);
                    if (entry && rule.sheet->serialize() == entry->final_url.serialize())
                        from = "inline sheet";
                    else if (!file.empty() && rule.sheet->scheme != "data")
                        from = shortened(file, 32);
                }
                rules.push_back({ rule.selector.empty() ? std::string("&") : collapse_whitespace(bindings::Realm::css_text(rule.selector)), std::move(from),
                    std::move(rule.declarations) });
            }
        }
        // A declaration is beaten where every property it sets is set by a
        // stronger rule, or later in its own; an important one only by another
        // such.
        auto const sets = [&](std::string const& name) {
            std::vector<std::string> covered;
            std::vector<std::string_view> const* const longhands = css::shorthand_longhands(name);
            for (std::string_view const one : longhands ? *longhands : std::vector<std::string_view> { name }) {
                for (std::string& physical : css::physical_property_names(one, style->second))
                    covered.push_back(std::move(physical));
            }
            return covered;
        };
        std::map<std::string, std::pair<std::size_t, std::size_t>> standing;
        for (bool const important : { true, false }) {
            for (std::size_t r = 0; r < rules.size(); ++r) {
                for (std::size_t d = rules[r].declarations.size(); d-- > 0;) {
                    if (rules[r].declarations[d].important != important)
                        continue;
                    for (std::string const& name : sets(rules[r].declarations[d].name))
                        standing.try_emplace(name, r, d);
                }
            }
        }
        int tall = pad / 2;
        for (Shown const& rule : rules)
            tall += (static_cast<int>(rule.declarations.size()) + 2) * row_height + pad / 2 + line + pad / 2;
        devtools.styles_reach = std::max(0, tall - at.rules.height);
        devtools.styles_scroll = std::clamp(devtools.styles_scroll, 0, devtools.styles_reach);
        clip(at.rules);
        int y = at.rules.y + pad / 2 - devtools.styles_scroll;
        auto const next_row = [&] {
            Rect const row { at.rules.x + pad, y, at.rules.width - 2 * pad, row_height };
            y += row_height;
            return row;
        };
        auto const in_sight = [&](Rect const& row) { return onto && row.bottom() > at.rules.y && row.y < at.rules.bottom(); };
        for (std::size_t r = 0; r < rules.size(); ++r) {
            Shown const& rule = rules[r];
            Rect const head = next_row();
            if (in_sight(head)) {
                int const from_width = width_of(rule.from);
                int const room = std::max(0, head.width - from_width - pad);
                std::u32string selector = decode_utf8(rule.selector);
                std::size_t const fits = static_cast<std::size_t>(std::max(4.0f, static_cast<float>(room) / std::max(1.0f, code_width(U"0", code)) - 3));
                if (selector.size() > fits)
                    selector = selector.substr(0, fits) + U"\u2026";
                float const x = draw_code(onto, selector, static_cast<float>(head.x), head, code, t.devtools_tag);
                draw_code(onto, U" {", x, head, code, t.devtools_text_muted);
                words(rule.from, Rect { head.right() - from_width, head.y, from_width + 1, head.height }, t.devtools_text_muted);
            }
            for (std::size_t d = 0; d < rule.declarations.size(); ++d) {
                Rect const row = next_row();
                if (!in_sight(row))
                    continue;
                css::Declaration const& one = rule.declarations[d];
                std::vector<std::string> const names_set = sets(one.name);
                bool const beaten = std::none_of(names_set.begin(), names_set.end(), [&](std::string const& name) {
                    auto const stands = standing.find(name);
                    return stands == standing.end() || stands->second == std::pair(r, d);
                });
                declaration(static_cast<float>(row.x + devtools_px(16)), row, one.name, collapse_whitespace(bindings::Realm::css_text(one.value)), one.important, beaten);
            }
            Rect const foot = next_row();
            if (in_sight(foot))
                draw_code(onto, U"}", static_cast<float>(foot.x), foot, code, t.devtools_text_muted);
            y += pad / 2;
            fill(Rect { at.rules.x, y, at.rules.width, line }, t.devtools_hover);
            y += line + pad / 2;
        }
        clip(std::nullopt);
        spot(at.rules, What::Rules);
        if (!at.wide)
            return;
    }

    if (devtools.side == DevtoolsSide::Computed) {
        std::vector<std::pair<std::string, std::string>> const values
            = tab->realm ? tab->realm->computed_values(*element, style->second) : std::vector<std::pair<std::string, std::string>> {};
        devtools.side_reach = std::max(0, static_cast<int>(values.size()) * row_height + pad - at.side.height);
        devtools.side_scroll = std::clamp(devtools.side_scroll, 0, devtools.side_reach);
        clip(at.side);
        for (std::size_t i = 0; i < values.size(); ++i) {
            Rect const row { at.side.x + pad, at.side.y + pad / 2 + static_cast<int>(i) * row_height - devtools.side_scroll, at.side.width - 2 * pad, row_height };
            if (row.bottom() <= at.side.y || row.y >= at.side.bottom())
                continue;
            declaration(static_cast<float>(row.x), row, values[i].first, values[i].second, false, false);
        }
        clip(std::nullopt);
        spot(at.side, What::SideBody);
        return;
    }

    // --- The box: four rectangles, one inside the other, each with its four
    // widths, and the size of what is in the middle.
    css::ComputedStyle const& s = style->second;
    layout::Fragment const* const box = fragment_for(tab->layout.root, element);
    float const zoom = std::max(0.01f, page_scale(*tab));
    auto const length = [&](css::LengthPercent const& value) {
        return value.kind == css::LengthPercent::Kind::Px ? number_text(value.value / zoom)
            : value.kind == css::LengthPercent::Kind::Percent ? number_text(value.value) + "%"
            : value.kind == css::LengthPercent::Kind::Auto ? std::string("auto")
                                                           : std::string("calc");
    };
    auto const px = [&](css::LengthPercent const& value) { return value.kind == css::LengthPercent::Kind::Px ? value.value : 0.0f; };
    std::array<std::array<std::string, 4>, 3> const edges { {
        { length(s.margin_top), length(s.margin_right), length(s.margin_bottom), length(s.margin_left) },
        { number_text(s.border_top.width / zoom), number_text(s.border_right.width / zoom), number_text(s.border_bottom.width / zoom), number_text(s.border_left.width / zoom) },
        { length(s.padding_top), length(s.padding_right), length(s.padding_bottom), length(s.padding_left) },
    } };
    std::string middle = "inline";
    if (box) {
        float const wide = box->width - px(s.padding_left) - px(s.padding_right) - s.border_left.width - s.border_right.width;
        float const high = box->height - px(s.padding_top) - px(s.padding_bottom) - s.border_top.width - s.border_bottom.width;
        middle = number_text(std::max(0.0f, wide) / zoom) + " \xC3\x97 " + number_text(std::max(0.0f, high) / zoom);
    }
    std::vector<std::pair<std::string, std::string>> facts;
    if (box)
        facts = { { "x", number_text(box->x / zoom) + "px" }, { "y", number_text(box->y / zoom) + "px" } };
    if (tab->realm) {
        std::vector<std::pair<std::string, std::string>> const values = tab->realm->computed_values(*element, s);
        for (std::string_view const name : { "display", "position", "box-sizing", "float", "overflow", "z-index" }) {
            for (auto const& [known, value] : values) {
                if (known == name) {
                    facts.emplace_back(name, value);
                    break;
                }
            }
        }
    }
    int const ring = devtools_px(22);
    int const model_height = 6 * ring + devtools_px(26);
    int const all = pad + model_height + pad + static_cast<int>(facts.size()) * row_height + pad;
    devtools.side_reach = std::max(0, all - at.side.height);
    devtools.side_scroll = std::clamp(devtools.side_scroll, 0, devtools.side_reach);
    clip(at.side);
    int const model_width = std::min(at.side.width - 2 * pad, devtools_px(320));
    Rect model { at.side.x + (at.side.width - model_width) / 2, at.side.y + pad - devtools.side_scroll, model_width, model_height };
    static constexpr std::string_view ring_names[] = { "margin", "border", "padding" };
    Color const ring_colors[] = { devtools_margin, devtools_border, devtools_padding };
    // (The rings give way at the sides before the size in the middle does.)
    int const across = std::clamp((model.width - width_of(middle) - 2 * pad) / 6, devtools_px(20), devtools_px(38));
    if (onto) {
        for (std::size_t i = 0; i < 3; ++i) {
            onto->fill_rect(model, t.devtools_text_muted);
            Rect const inside { model.x + 1, model.y + 1, model.width - 2, model.height - 2 };
            onto->fill_rect(inside, t.devtools_background);
            Color wash = ring_colors[i];
            wash.a = 0x50;
            onto->fill_rect(inside, wash);
            auto const centered = [&](std::string const& text, Rect const& place) {
                words(text, Rect { place.x + (place.width - width_of(text)) / 2, place.y, place.width, place.height }, t.devtools_text);
            };
            draw_text(*onto, decode_utf8(ring_names[i]), static_cast<float>(model.x + devtools_px(5)),
                centered_baseline(Rect { model.x, model.y, model.width, ring }, size - 1), size - 1, t.devtools_text_muted);
            centered(edges[i][0], Rect { model.x, model.y, model.width, ring });
            centered(edges[i][1], Rect { model.right() - across, model.y, across, model.height });
            centered(edges[i][2], Rect { model.x, model.bottom() - ring, model.width, ring });
            centered(edges[i][3], Rect { model.x, model.y, across, model.height });
            model = Rect { model.x + across, model.y + ring, std::max(2, model.width - 2 * across), model.height - 2 * ring };
        }
        onto->fill_rect(model, t.devtools_text_muted);
        Rect const inside { model.x + 1, model.y + 1, model.width - 2, model.height - 2 };
        onto->fill_rect(inside, t.devtools_background);
        Color wash = devtools_content;
        wash.a = 0x50;
        onto->fill_rect(inside, wash);
        int const middle_width = std::min(width_of(middle), inside.width);
        words(middle, Rect { inside.x + (inside.width - middle_width) / 2, inside.y, middle_width + 1, inside.height }, t.devtools_text);
    }
    int y = at.side.y + pad + model_height + pad - devtools.side_scroll;
    for (auto const& [name, value] : facts) {
        declaration(static_cast<float>(at.side.x + pad), Rect { at.side.x + pad, y, at.side.width - 2 * pad, row_height }, name, value, false, false);
        y += row_height;
    }
    clip(std::nullopt);
    spot(at.side, What::SideBody);
}

// What the panel points at, drawn over the page: the element's box in its
// parts, and a label with its name and its size.
void Browser::Impl::paint_devtools_overlay(Bitmap& page, Tab const& tab)
{
    dom::Element const* const element = devtools_open ? element_of(devtools.pointed) : nullptr;
    if (!element)
        return;
    Theme const& t = theme;
    layout::Fragment const* const box = fragment_for(tab.layout.root, element);
    auto const style = tab.styles.find(element);
    if (!box || style == tab.styles.end()) {
        for (std::size_t i = 0; i < tab.runs.size(); ++i) {
            layout::TextRun const& run = *tab.runs[i];
            for (dom::Node const* node = run.element; node; node = node->parent()) {
                if (node == element) {
                    paint_bands(page, tab, TextPosition { i, 0 }, TextPosition { i, run.text.size() }, devtools_content);
                    break;
                }
            }
        }
        return;
    }
    css::ComputedStyle const& s = style->second;
    auto const px = [](css::LengthPercent const& value) { return value.kind == css::LengthPercent::Kind::Px ? std::max(0.0f, value.value) : 0.0f; };
    auto const whole = [](float left, float top, float right, float bottom) {
        int const x = static_cast<int>(std::lround(left));
        int const y = static_cast<int>(std::lround(top));
        return Rect { x, y, std::max(0, static_cast<int>(std::lround(right)) - x), std::max(0, static_cast<int>(std::lround(bottom)) - y) };
    };
    float left = box->x;
    float top = box->y - static_cast<float>(tab.scroll_y);
    float right = left + box->width;
    float bottom = top + box->height;
    Rect const outer = whole(left - px(s.margin_left), top - px(s.margin_top), right + px(s.margin_right), bottom + px(s.margin_bottom));
    Rect const border = whole(left, top, right, bottom);
    left += s.border_left.width;
    top += s.border_top.width;
    right -= s.border_right.width;
    bottom -= s.border_bottom.width;
    Rect const padding = whole(left, top, right, bottom);
    Rect const content = whole(left + px(s.padding_left), top + px(s.padding_top), right - px(s.padding_right), bottom - px(s.padding_bottom));
    auto const ring = [&page](Rect const& out, Rect const& in, Color color) {
        page.fill_rect(Rect { out.x, out.y, out.width, in.y - out.y }, color);
        page.fill_rect(Rect { out.x, in.bottom(), out.width, out.bottom() - in.bottom() }, color);
        page.fill_rect(Rect { out.x, in.y, in.x - out.x, in.height }, color);
        page.fill_rect(Rect { in.right(), in.y, out.right() - in.right(), in.height }, color);
    };
    ring(outer, border, devtools_margin);
    ring(border, padding, devtools_border);
    ring(padding, content, devtools_padding);
    page.fill_rect(content, devtools_content);

    float const zoom = std::max(0.01f, page_scale(tab));
    float const size = t.status_font_size;
    std::u32string const name = decode_utf8(shortened(node_summary(element), 60));
    std::u32string const measure = decode_utf8(number_text(box->width / zoom) + " \xC3\x97 " + number_text(box->height / zoom));
    int const pad = devtools_px(8);
    int const name_width = static_cast<int>(text_width(name, size) + 0.5f);
    int const wide = name_width + pad + static_cast<int>(text_width(measure, size) + 0.5f) + 2 * pad;
    int const high = devtools_px(24);
    int const gap = devtools_px(4);
    int y = border.y - high - gap;
    if (y < 0)
        y = border.bottom() + gap + high <= page.height() ? border.bottom() + gap : std::max(0, page.height() - high - gap);
    Rect const label { std::clamp(border.x, 0, std::max(0, page.width() - wide)), y, wide, high };
    page.fill_round_box(label, devtools_px(5), t.border_width, t.popup_border, t.popup_background);
    draw_text(page, name, static_cast<float>(label.x + pad), centered_baseline(label, size), size, t.popup_text);
    draw_text(page, measure, static_cast<float>(label.x + 2 * pad + name_width), centered_baseline(label, size), size, t.popup_text_muted);
}

// --- Pressing, scrolling and typing ----------------------------------------------------

std::vector<dom::Element const*> Browser::Impl::devtools_matches(Tab const& tab) const
{
    std::vector<dom::Element const*> hits;
    std::string const wanted = in_lower_case(devtools.search.text);
    if (wanted.empty() || !tab.document)
        return hits;
    std::vector<dom::Node const*> waiting { tab.document.get() };
    while (!waiting.empty()) {
        dom::Node const* const node = waiting.back();
        waiting.pop_back();
        if (node->is_element()) {
            auto const& element = static_cast<dom::Element const&>(*node);
            bool hit = in_lower_case(element.local_name()).find(wanted) != std::string::npos || in_lower_case(node_summary(&element)).find(wanted) != std::string::npos;
            for (dom::Attr const& attribute : element.attributes())
                hit = hit || in_lower_case(attribute.local_name).find(wanted) != std::string::npos || in_lower_case(attribute.value).find(wanted) != std::string::npos;
            for (dom::Node const* child : element.children())
                hit = hit || (child->is_text() && in_lower_case(static_cast<dom::Text const*>(child)->data).find(wanted) != std::string::npos);
            if (hit)
                hits.push_back(&element);
        }
        auto const& children = node->children();
        for (auto child = children.rbegin(); child != children.rend(); ++child)
            waiting.push_back(*child);
    }
    return hits;
}

void Browser::Impl::devtools_search_step(Tab& tab, int by)
{
    std::vector<dom::Element const*> const hits = devtools_matches(tab);
    if (hits.empty())
        return;
    auto const here = std::find(hits.begin(), hits.end(), element_of(tab.inspected));
    std::ptrdiff_t const count = std::ssize(hits);
    std::ptrdiff_t const next = here == hits.end() ? (by > 0 ? 0 : count - 1) : (here - hits.begin() + by + count) % count;
    inspect(tab, hits[static_cast<std::size_t>(next)]);
}

void Browser::Impl::press_devtools(int x, int y)
{
    Tab* const tab = active_tab();
    std::optional<DevtoolsSpot> const spot = devtools_spot(x, y);
    devtools.focus = DevtoolsFocus::None;
    dirty.mark();
    if (!tab || !spot)
        return;
    using What = DevtoolsSpot::What;
    auto const turn = [](Tab& of, dom::Node const* node) {
        dom::Element const* const element = static_cast<dom::Element const*>(node);
        if (!of.tree_toggled.erase(element))
            of.tree_toggled.insert(element);
    };
    switch (spot->what) {
    case What::Pick: start_picking(); break;
    case What::Close: set_devtools(false); break;
    case What::Pane:
        devtools.pane = spot->index == 0 ? DevtoolsPane::Inspector : DevtoolsPane::Console;
        if (devtools.pane == DevtoolsPane::Console) {
            devtools.focus = DevtoolsFocus::Input;
            devtools.picking = false;
        }
        share_devtools();
        break;
    case What::Side:
        devtools.side = spot->index == 0 ? DevtoolsSide::Styles : spot->index == 1 ? DevtoolsSide::Layout : DevtoolsSide::Computed;
        devtools.side_scroll = 0;
        share_devtools();
        break;
    case What::WideSide:
        devtools.side = spot->index == 0 ? DevtoolsSide::Layout : DevtoolsSide::Computed;
        devtools.side_scroll = 0;
        share_devtools();
        break;
    case What::Search: devtools.focus = DevtoolsFocus::Search; break;
    case What::Filter: devtools.focus = DevtoolsFocus::Filter; break;
    case What::Input:
    case What::ConsoleList: devtools.focus = DevtoolsFocus::Input; break;
    case What::ClearConsole:
        tab->console.clear();
        devtools.console_back = 0;
        break;
    case What::Twisty:
        turn(*tab, spot->node);
        devtools.focus = DevtoolsFocus::Tree;
        break;
    case What::Line:
    case What::Crumb:
        inspect(*tab, spot->node);
        devtools.focus = DevtoolsFocus::Tree;
        break;
    case What::Rules:
    case What::SideBody: break;
    }
}

void Browser::Impl::drag_devtools(int y)
{
    ChromeLayout const c = layout_chrome();
    int const asked = std::max(1, c.devtools.bottom() - (y - devtools.held));
    int const room = c.devtools.bottom() - c.content.y;
    int const kept = std::clamp(asked, std::min(devtools_px(120), room), std::max(devtools_px(120), room - devtools_px(60)));
    int const css = std::max(1, static_cast<int>(static_cast<float>(kept) / scale + 0.5f));
    if (css == devtools.height)
        return;
    devtools.height = css;
    if (Tab* const tab = active_tab())
        set_scroll(*tab, tab->scroll_y);
    dirty.mark();
}

void Browser::Impl::scroll_devtools(int x, int y, int delta)
{
    Tab* const tab = active_tab();
    if (!tab)
        return;
    DevtoolsPlaces const at = devtools_places(layout_chrome().devtools);
    if (at.tree.contains(x, y)) {
        // (Whole lines, what is left over kept for the next turn.)
        devtools.tree_travel = (delta > 0) == (devtools.tree_travel > 0) ? devtools.tree_travel + delta : delta;
        int const rows = devtools.tree_travel / devtools_row();
        devtools.tree_travel -= rows * devtools_row();
        tab->tree_scroll = std::max(0, tab->tree_scroll + rows);
    } else if (at.list.contains(x, y)) {
        devtools.console_back = std::clamp(devtools.console_back - delta, 0, devtools.console_reach);
    } else if (at.rules.contains(x, y)) {
        devtools.styles_scroll = std::clamp(devtools.styles_scroll + delta, 0, devtools.styles_reach);
    } else if (at.side.contains(x, y)) {
        devtools.side_scroll = std::clamp(devtools.side_scroll + delta, 0, devtools.side_reach);
    }
    dirty.mark();
}

Browser::Impl::DevtoolsField* Browser::Impl::devtools_field()
{
    if (!devtools_open || pages_in_engines)
        return nullptr;
    switch (devtools.focus) {
    case DevtoolsFocus::Search: return &devtools.search;
    case DevtoolsFocus::Filter: return &devtools.filter;
    case DevtoolsFocus::Input: return &devtools.input;
    case DevtoolsFocus::Tree:
    case DevtoolsFocus::None: break;
    }
    return nullptr;
}

bool Browser::Impl::type_into_devtools(std::string_view text)
{
    DevtoolsField* const field = devtools_field();
    if (!field)
        return false;
    if (field->select_all) {
        field->text.clear();
        field->caret = 0;
        field->select_all = false;
    }
    std::string plain;
    for (char const c : text) {
        if (c == '\n' || c == '\t')
            plain += ' ';
        else if (static_cast<unsigned char>(c) >= 0x20)
            plain += c;
    }
    field->text.insert(field->caret, plain);
    field->caret += plain.size();
    dirty.mark();
    return true;
}

void Browser::Impl::run_console_input(Tab& tab)
{
    std::string const source = devtools.input.text;
    if (source.find_first_not_of(' ') == std::string::npos || !tab.realm)
        return;
    if (devtools.said.empty() || devtools.said.back() != source)
        devtools.said.push_back(source);
    devtools.said_at = devtools.said.size();
    devtools.input = {};
    devtools.console_back = 0;
    tab.console.push_back("input: " + source);
    std::uint64_t const id = tab_id(tab);
    script_started = std::chrono::steady_clock::now();
    auto const [ran, words] = tab.realm->run_console_line(source);
    // (The line may have closed the tab it ran in.)
    Tab* const after = active_tab();
    if (!after || tab_id(*after) != id)
        return;
    after->console.push_back((ran ? "result: " : "error: ") + words);
    ensure_fresh(*after);
    dirty.mark();
}

bool Browser::Impl::devtools_key(KeyEvent const& key)
{
    Tab* const tab = active_tab();
    if (!devtools_open || pages_in_engines || !tab)
        return false;
    if (key.key == Key::Escape && devtools.picking) {
        devtools.picking = false;
        devtools.pointed = nullptr;
        dirty.mark();
        return true;
    }
    if (devtools.focus == DevtoolsFocus::None)
        return false;
    if (key.key == Key::Escape) {
        devtools.focus = DevtoolsFocus::None;
        dirty.mark();
        return true;
    }
    if (DevtoolsField* const field = devtools_field()) {
        if (key.ctrl && key.key == Key::Letter && key.letter == U'A') {
            field->select_all = !field->text.empty();
            dirty.mark();
            return true;
        }
        if (key.ctrl || key.alt)
            return false;
        if (key.key == Key::Enter) {
            if (devtools.focus == DevtoolsFocus::Search)
                devtools_search_step(*tab, key.shift ? -1 : 1);
            else if (devtools.focus == DevtoolsFocus::Input)
                run_console_input(*tab);
            return true;
        }
        if (devtools.focus == DevtoolsFocus::Input && (key.key == Key::Up || key.key == Key::Down)) {
            // Through what was run before, the newest first.
            if (key.key == Key::Up && devtools.said_at > 0)
                --devtools.said_at;
            else if (key.key == Key::Down && devtools.said_at < devtools.said.size())
                ++devtools.said_at;
            field->text = devtools.said_at < devtools.said.size() ? devtools.said[devtools.said_at] : std::string();
            field->caret = field->text.size();
            field->select_all = false;
            dirty.mark();
            return true;
        }
        edit_text(field->text, field->caret, field->select_all, key);
        dirty.mark();
        return true;
    }
    // The tree: up and down its lines, right into an element and left out.
    if (key.ctrl || key.alt || !tab->inspected)
        return false;
    std::vector<TreeLine> const lines = tree_lines(*tab);
    auto const here = std::find_if(lines.begin(), lines.end(), [tab](TreeLine const& line) { return line.node == tab->inspected && !line.closes; });
    if (here == lines.end())
        return false;
    auto const turn = [&] {
        auto const& element = static_cast<dom::Element const&>(*here->node);
        if (!tab->tree_toggled.erase(&element))
            tab->tree_toggled.insert(&element);
        dirty.mark();
    };
    switch (key.key) {
    case Key::Down:
        for (auto next = here + 1; next != lines.end(); ++next) {
            if (!next->closes) {
                inspect(*tab, next->node);
                break;
            }
        }
        return true;
    case Key::Up:
        for (auto next = here; next != lines.begin();) {
            if (!(--next)->closes) {
                inspect(*tab, next->node);
                break;
            }
        }
        return true;
    case Key::Right:
        if (here->holds && !here->open)
            turn();
        else if (here->holds && here + 1 != lines.end())
            inspect(*tab, (here + 1)->node);
        return true;
    case Key::Left:
        if (here->holds && here->open)
            turn();
        else if (dom::Element const* const above = element_of(here->node->parent()))
            inspect(*tab, above);
        return true;
    default: return false;
    }
}

}
