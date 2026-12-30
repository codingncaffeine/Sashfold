#include "ui/BrowserImpl.h"

namespace sashfold::ui {

void Browser::Impl::build_tree(dom::Node const& node, int depth, std::vector<TreeLine>& lines)
{
    for (dom::Node const* child : node.children()) {
        if (child->is_element()) {
            auto const& element = static_cast<dom::Element const&>(*child);
            std::string text = "<" + element.local_name();
            if (dom::Attr const* const id = element.find_attribute("id"))
                text += " id=\"" + id->value + "\"";
            if (dom::Attr const* const classes = element.find_attribute("class"))
                text += " class=\"" + classes->value + "\"";
            text += ">";
            lines.push_back(TreeLine { depth, child, std::move(text) });
            build_tree(*child, depth + 1, lines);
        } else if (child->is_text()) {
            std::string const snippet
                = collapse_whitespace(static_cast<dom::Text const*>(child)->data);
            if (snippet.empty())
                continue;
            lines.push_back(TreeLine { depth, child,
                "\"" + (snippet.size() > 60 ? snippet.substr(0, 57) + "..." : snippet) + "\"" });
        }
    }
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

layout::Fragment const* Browser::Impl::fragment_for(layout::Fragment const& fragment,
    dom::Element const* target)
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

std::string Browser::Impl::length_text(css::LengthPercent const& length)
{
    switch (length.kind) {
    case css::LengthPercent::Kind::Auto: return "auto";
    case css::LengthPercent::Kind::Px: return number_text(length.value) + "px";
    case css::LengthPercent::Kind::Percent: return number_text(length.value) + "%";
    case css::LengthPercent::Kind::Calc:
        return "calc(" + number_text(length.percent) + "% "
            + (length.value < 0 ? "- " + number_text(-length.value) : "+ " + number_text(length.value)) + "px)";
    case css::LengthPercent::Kind::Math:
        return css::expression_text(length.expression, [](float v) { return number_text(v) + "px"; }, [](float v) { return number_text(v); });
    case css::LengthPercent::Kind::MinContent: return "min-content";
    case css::LengthPercent::Kind::MaxContent: return "max-content";
    case css::LengthPercent::Kind::FitContent: return "fit-content";
    }
    return "?";
}

std::string Browser::Impl::color_text(Color color)
{
    char buffer[16];
    if (color.a == 255)
        std::snprintf(buffer, sizeof buffer, "#%02x%02x%02x", color.r, color.g, color.b);
    else
        std::snprintf(buffer, sizeof buffer, "#%02x%02x%02x%02x", color.r, color.g, color.b, color.a);
    return buffer;
}

char const* Browser::Impl::overflow_text(css::Overflow overflow)
{
    switch (overflow) {
    case css::Overflow::Visible: return "visible";
    case css::Overflow::Clip: return "clip";
    case css::Overflow::Hidden: return "hidden";
    case css::Overflow::Auto: return "auto";
    case css::Overflow::Scroll: return "scroll";
    }
    return "visible";
}

char const* Browser::Impl::display_text(css::Display display)
{
    switch (display) {
    case css::Display::Block: return "block";
    case css::Display::Inline: return "inline";
    case css::Display::ListItem: return "list-item";
    case css::Display::FlowRoot: return "flow-root";
    case css::Display::Flex: return "flex";
    case css::Display::Grid: return "grid";
    case css::Display::InlineBlock: return "inline-block";
    case css::Display::InlineFlex: return "inline-flex";
    case css::Display::InlineGrid: return "inline-grid";
    case css::Display::Table: return "table";
    case css::Display::InlineTable: return "inline-table";
    case css::Display::TableRowGroup: return "table-row-group";
    case css::Display::TableHeaderGroup: return "table-header-group";
    case css::Display::TableFooterGroup: return "table-footer-group";
    case css::Display::TableRow: return "table-row";
    case css::Display::TableCell: return "table-cell";
    case css::Display::TableCaption: return "table-caption";
    case css::Display::TableColumnGroup: return "table-column-group";
    case css::Display::TableColumn: return "table-column";
    case css::Display::Contents: return "contents";
    case css::Display::None: return "none";
    }
    return "?";
}

std::vector<std::string> Browser::Impl::style_lines(Tab const& tab) const
{
    std::vector<std::string> lines;
    dom::Element const* const element = element_of(tab.inspected);
    if (!element) {
        lines.push_back("Click the page, or a line of the tree, to inspect an element.");
        return lines;
    }
    lines.push_back(node_summary(element));
    if (layout::Fragment const* const box = fragment_for(tab.layout.root, element))
        lines.push_back("box " + number_text(box->x) + "," + number_text(box->y) + "  "
            + number_text(box->width) + " x " + number_text(box->height));
    else
        lines.push_back("box inline");
    auto const it = tab.styles.find(element);
    if (it == tab.styles.end())
        return lines;
    css::ComputedStyle const& s = it->second;
    std::string display = std::string("display ") + display_text(s.display);
    if (s.floating != css::Float::None)
        display += std::string("  float ") + (s.floating == css::Float::Left ? "left" : "right");
    if (s.overflow != css::Overflow::Visible) {
        display += std::string("  overflow ") + overflow_text(s.overflow_x);
        if (s.overflow_y != s.overflow_x)
            display += std::string(" ") + overflow_text(s.overflow_y);
    }
    lines.push_back(display);
    lines.push_back("width " + length_text(s.width) + "  height " + length_text(s.height));
    lines.push_back("margin " + length_text(s.margin_top) + " " + length_text(s.margin_right) + " "
        + length_text(s.margin_bottom) + " " + length_text(s.margin_left));
    lines.push_back("padding " + length_text(s.padding_top) + " " + length_text(s.padding_right) + " "
        + length_text(s.padding_bottom) + " " + length_text(s.padding_left));
    lines.push_back("border " + number_text(s.border_top.width) + " " + number_text(s.border_right.width)
        + " " + number_text(s.border_bottom.width) + " " + number_text(s.border_left.width));
    std::string const family
        = s.font_family && !s.font_family->empty() ? s.font_family->front() : "(default)";
    lines.push_back("font " + family + " " + number_text(s.font_size) + "px" + (s.bold() ? " bold" : "")
        + (s.font_style == css::FontStyle::Italic ? " italic" : "")
        + (s.font_style == css::FontStyle::Oblique ? " oblique" : "") + "  line-height "
        + number_text(s.line_height_px()));
    lines.push_back("color " + color_text(s.color) + "  background " + color_text(s.background_color));
    if (s.display == css::Display::Flex || s.display == css::Display::InlineFlex) {
        bool const row = s.flex_direction == css::FlexDirection::Row
            || s.flex_direction == css::FlexDirection::RowReverse;
        lines.push_back(std::string("flex ") + (row ? "row" : "column")
            + (s.flex_wrap != css::FlexWrap::NoWrap ? " wrap" : ""));
    }
    return lines;
}

void Browser::Impl::inspect(Tab& tab, dom::Node const* node)
{
    tab.inspected = node;
    std::vector<TreeLine> lines;
    if (tab.document)
        build_tree(*tab.document, 0, lines);
    ChromeLayout const c = layout_chrome();
    int const visible = std::max(1, c.devtools_tree.height / tree_line_height);
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].node != node)
            continue;
        int const index = static_cast<int>(i);
        if (index < tab.tree_scroll || index >= tab.tree_scroll + visible)
            tab.tree_scroll = std::max(0, index - visible / 2);
        break;
    }
    dirty.mark();
}

void Browser::Impl::inspect_at(Tab& tab, int x, int y)
{
    if (std::optional<std::pair<float, float>> const point = page_point(x, y))
        inspect_page_point(tab, point->first, point->second);
}

void Browser::Impl::inspect_page_point(Tab& tab, float px, float py)
{
    if (dom::Element const* const element = target_at(tab.layout.root, px, py, tab.styles))
        inspect(tab, element);
}

void Browser::Impl::inspect_tree_line(Tab& tab, int y)
{
    ChromeLayout const c = layout_chrome();
    std::vector<TreeLine> lines;
    if (tab.document)
        build_tree(*tab.document, 0, lines);
    int const index = tab.tree_scroll + (y - c.devtools_tree.y) / tree_line_height;
    if (index >= 0 && static_cast<std::size_t>(index) < lines.size())
        inspect(tab, lines[static_cast<std::size_t>(index)].node);
}

void Browser::Impl::set_devtools(bool open)
{
    if (devtools_open == open)
        return;
    devtools_open = open;
    if (pages_in_engines) {
        tell_pages([open](Browser& shell) { shell.m_impl->set_devtools(open); });
        dirty.mark();
        return;
    }
    if (engine_self)
        ask_shell([open](Impl& shell, std::size_t) { shell.set_devtools(open); });
    if (Tab* const tab = active_tab())
        set_scroll(*tab, tab->scroll_y); // the content is shorter or taller now
    dirty.mark();
}

void Browser::Impl::start_hints(Tab& tab)
{
    hints.clear();
    hint_typed.clear();
    HistoryEntry const* const entry = tab.current();
    if (!entry)
        return;
    ChromeLayout const c = layout_chrome();
    float const top = static_cast<float>(tab.scroll_y);
    float const bottom = top + static_cast<float>(c.content.height);
    net::Url const base = base_of(tab, *entry);
    std::vector<dom::Element const*> seen;
    for (layout::TextRun const* const run : tab.runs) {
        if (run->text.empty())
            continue;
        text::FaceMetrics const metrics = run_metrics(*run);
        if (run->baseline_y + metrics.descent < top || run->baseline_y - metrics.ascent > bottom)
            continue;
        dom::Element const* anchor = nullptr;
        for (dom::Node const* node = run->element; node; node = node->parent()) {
            if (!node->is_element())
                continue;
            auto const& element = static_cast<dom::Element const&>(*node);
            if (element.is_html("a") && element.find_attribute("href")) {
                anchor = &element;
                break;
            }
        }
        if (!anchor || std::find(seen.begin(), seen.end(), anchor) != seen.end())
            continue;
        std::optional<net::Url> const url
            = net::parse_url(anchor->find_attribute("href")->value, &base);
        if (!url)
            continue;
        seen.push_back(anchor);
        hints.push_back(Hint { {}, *url, run->x, run->baseline_y - metrics.ascent });
    }
    if (hints.empty())
        return;
    static constexpr char alphabet[] = "asdfghjkl";
    std::size_t length = 1;
    std::size_t room = 9;
    while (room < hints.size()) {
        room *= 9;
        ++length;
    }
    for (std::size_t i = 0; i < hints.size(); ++i) {
        std::string label(length, 'a');
        std::size_t value = i;
        for (std::size_t k = length; k > 0; --k) {
            label[k - 1] = alphabet[value % 9];
            value /= 9;
        }
        hints[i].label = label;
    }
    hints_active = true;
    dirty.mark();
}

void Browser::Impl::stop_hints()
{
    if (!hints_active && hints.empty())
        return;
    hints_active = false;
    hints.clear();
    hint_typed.clear();
    dirty.mark();
}

void Browser::Impl::hint_key(KeyEvent const& key)
{
    if (key.key == Key::Escape) {
        stop_hints();
        return;
    }
    if (key.key == Key::Backspace) {
        if (!hint_typed.empty())
            hint_typed.pop_back();
        dirty.mark();
        return;
    }
    if (key.key != Key::Letter || key.ctrl || key.alt)
        return;
    hint_typed += static_cast<char>(to_ascii_lowercase(key.letter));
    bool any = false;
    for (Hint const& hint : hints) {
        if (hint.label == hint_typed) {
            net::Url const url = hint.url;
            stop_hints();
            open(url, active_tab() ? sender_of(*active_tab()) : SentBy {});
            return;
        }
        if (hint.label.compare(0, hint_typed.size(), hint_typed) == 0)
            any = true;
    }
    if (!any)
        hint_typed.clear();
    dirty.mark();
}

bool Browser::Impl::reader_available() const
{
    Tab const* const tab = active_tab();
    HistoryEntry const* const entry = tab ? tab->current() : nullptr;
    if (!entry)
        return false;
    if (entry->url.scheme == "reader")
        return true;
    std::string const& scheme = entry->final_url.scheme;
    return !entry->internal
        && (is_web_scheme(scheme) || scheme == "file" || scheme == "data");
}

void Browser::Impl::toggle_reader()
{
    Tab* const tab = active_tab();
    HistoryEntry const* const entry = tab ? tab->current() : nullptr;
    if (!entry || !reader_available())
        return;
    if (entry->url.scheme == "reader") {
        if (std::optional<net::Url> const inner = net::parse_url(entry->url.serialize_path()))
            queue(active, *inner, Mode::Push);
        return;
    }
    if (std::optional<net::Url> const url = net::parse_url("reader:" + entry->final_url.serialize()))
        queue(active, *url, Mode::Push);
}

void Browser::Impl::paint_bands(Bitmap& content, std::vector<layout::TextRun const*> const& runs, TextPosition start,
    TextPosition end, Color color, float scroll_y, bool selection)
{
    for (std::size_t i = start.run; i <= end.run && i < runs.size(); ++i) {
        layout::TextRun const& run = *runs[i];
        if (selection && !selectable(run))
            continue;
        std::size_t const from = i == start.run ? std::min(start.offset, run.text.size()) : 0;
        std::size_t const to = i == end.run ? std::min(end.offset, run.text.size()) : run.text.size();
        if (to <= from)
            continue;
        text::FaceMetrics const metrics = run_metrics(run);
        float const x1 = run.x + prefix_width(run, from);
        float const x2 = run.x + prefix_width(run, to);
        float const top = run.baseline_y - metrics.ascent - scroll_y;
        content.fill_rect(Rect { static_cast<int>(x1 + 0.5f), static_cast<int>(top + 0.5f),
                              static_cast<int>(x2 - x1 + 0.5f),
                              static_cast<int>(metrics.ascent + metrics.descent + 0.5f) },
            color);
    }
}

void Browser::Impl::paint_underlines(Bitmap& content, std::vector<layout::TextRun const*> const& runs, TextPosition start, TextPosition end,
    Color color, float offset_x, float scroll_y, int thickness)
{
    for (std::size_t i = start.run; i <= end.run && i < runs.size(); ++i) {
        layout::TextRun const& run = *runs[i];
        std::size_t const from = i == start.run ? std::min(start.offset, run.text.size()) : 0;
        std::size_t const to = i == end.run ? std::min(end.offset, run.text.size()) : run.text.size();
        if (to <= from)
            continue;
        text::FaceMetrics const metrics = run_metrics(run);
        float const x1 = offset_x + run.x + prefix_width(run, from);
        float const x2 = offset_x + run.x + prefix_width(run, to);
        float const y = run.baseline_y + std::max(1.0f, metrics.descent * 0.4f) - scroll_y;
        content.fill_rect(Rect { static_cast<int>(x1 + 0.5f), static_cast<int>(y + 0.5f), static_cast<int>(x2 - x1 + 0.5f), thickness }, color);
    }
}

void Browser::Impl::paint_bands(Bitmap& content, Tab const& tab, TextPosition start, TextPosition end, Color color,
    bool selection)
{
    paint_bands(content, tab.runs, start, end, color, static_cast<float>(tab.scroll_y), selection);
}

bool Browser::Impl::edit_text(std::string& text, std::size_t& caret, bool& select_all, KeyEvent const& key)
{
    switch (key.key) {
    case Key::Backspace:
        if (select_all) {
            text.clear();
            caret = 0;
            select_all = false;
        } else if (caret > 0) {
            std::size_t const previous = previous_code_point(text, caret);
            text.erase(previous, caret - previous);
            caret = previous;
        }
        return true;
    case Key::Delete:
        if (select_all) {
            text.clear();
            caret = 0;
            select_all = false;
        } else if (caret < text.size()) {
            text.erase(caret, next_code_point(text, caret) - caret);
        }
        return true;
    case Key::Left:
        if (select_all) {
            select_all = false;
            caret = 0;
        } else {
            caret = previous_code_point(text, caret);
        }
        return true;
    case Key::Right:
        if (select_all) {
            select_all = false;
            caret = text.size();
        } else {
            caret = next_code_point(text, caret);
        }
        return true;
    case Key::Home:
        select_all = false;
        caret = 0;
        return true;
    case Key::End:
        select_all = false;
        caret = text.size();
        return true;
    default:
        return false;
    }
}

std::u32string Browser::Impl::folded(std::u32string_view text)
{
    std::u32string out;
    out.reserve(text.size());
    for (char32_t const c : text)
        out.push_back(c < 0x80 ? to_ascii_lowercase(c) : c);
    return out;
}

void Browser::Impl::update_matches(Tab& tab)
{
    if (pages_in_engines) {
        // The bar and its words are the shell's; what they match is the
        // page's to find, in its engine.
        if (tab.engine) {
            ask(tab, [open = find_open, query = find_query](Browser& shell) {
                Impl& page = *shell.m_impl;
                page.find_open = open;
                page.find_query = query;
                page.update_matches(page.tabs.front());
                page.dirty.mark();
            });
        }
        return;
    }
    tab.matches.clear();
    if (!find_open || find_query.empty()) {
        tab.current_match = 0;
        return;
    }
    std::u32string const needle = folded(decode_utf8(find_query));
    std::size_t line_start = 0;
    while (line_start < tab.runs.size()) {
        std::size_t line_end = line_start + 1;
        while (line_end < tab.runs.size()
            && tab.runs[line_end]->baseline_y == tab.runs[line_start]->baseline_y)
            ++line_end;
        std::u32string line;
        std::vector<std::size_t> starts;
        for (std::size_t i = line_start; i < line_end; ++i) {
            starts.push_back(line.size());
            // Inert text is not found (HTML §6.3): kept as filler no
            // query matches, so the places after it stay where they are.
            layout::TextRun const& run = *tab.runs[i];
            if (run.style && run.style->inert)
                line += std::u32string(run.text.size(), U'\uFFFF');
            else
                line += folded(run.text);
        }
        auto const locate = [&](std::size_t index) {
            std::size_t run = 0;
            for (std::size_t k = 0; k < starts.size(); ++k) {
                if (starts[k] <= index)
                    run = k;
            }
            return TextPosition { line_start + run, index - starts[run] };
        };
        for (std::size_t at = line.find(needle); at != std::u32string::npos;
             at = line.find(needle, at + needle.size()))
            tab.matches.push_back(Match { locate(at), locate(at + needle.size()) });
        line_start = line_end;
    }
    if (tab.current_match >= tab.matches.size())
        tab.current_match = 0;
}

void Browser::Impl::scroll_to_match(Tab& tab)
{
    if (pages_in_engines) {
        if (tab.engine)
            ask(tab, [](Browser& shell) { shell.m_impl->scroll_to_match(shell.m_impl->tabs.front()); });
        return;
    }
    if (tab.matches.empty())
        return;
    Match const& match = tab.matches[std::min(tab.current_match, tab.matches.size() - 1)];
    if (match.start.run >= tab.runs.size())
        return;
    layout::TextRun const& run = *tab.runs[match.start.run];
    text::FaceMetrics const metrics = run_metrics(run);
    // A match inside a box that scrolls is out of sight until that box
    // is moved, and moving the page alone would never show it. The
    // rectangle is read again after each box moves, since the ones
    // inside it travelled along.
    auto const box_of_run = [&] {
        return Rect { static_cast<int>(run.x),
            static_cast<int>(run.baseline_y - metrics.ascent), static_cast<int>(run.width) + 1,
            static_cast<int>(metrics.ascent + metrics.descent) + 1 };
    };
    std::vector<layout::Fragment const*> chain;
    if (scroll_chain(tab.layout.root, nullptr, &run, chain) && !chain.empty())
        reveal_within_boxes(tab, chain, box_of_run);
    Rect const at = box_of_run();
    ChromeLayout const c = layout_chrome();
    if (at.y >= tab.scroll_y && at.bottom() <= tab.scroll_y + c.content.height)
        return;
    set_scroll(tab, at.y - c.content.height / 3);
}

void Browser::Impl::focus_find(bool select_everything)
{
    find_focus = true;
    find_select_all = select_everything && !find_query.empty();
    find_caret = find_query.size();
    dirty.mark();
}

void Browser::Impl::blur_find()
{
    if (!find_focus)
        return;
    find_focus = false;
    find_select_all = false;
    dirty.mark();
}

void Browser::Impl::open_find()
{
    find_open = true;
    blur_address();
    focus_find(true);
    if (Tab* const tab = active_tab()) {
        update_matches(*tab);
        scroll_to_match(*tab);
    }
    dirty.mark();
}

void Browser::Impl::close_find()
{
    find_open = false;
    find_focus = false;
    find_select_all = false;
    for (Tab& tab : tabs)
        update_matches(tab);
    dirty.mark();
}

void Browser::Impl::find_step(int direction)
{
    Tab* const tab = active_tab();
    if (tab && pages_in_engines) {
        ask(*tab, [direction](Browser& shell) { shell.m_impl->find_step(direction); });
        dirty.mark();
        return;
    }
    if (!tab || tab->matches.empty())
        return;
    std::size_t const count = tab->matches.size();
    tab->current_match = (tab->current_match + (direction > 0 ? 1 : count - 1)) % count;
    scroll_to_match(*tab);
    dirty.mark();
}

void Browser::Impl::refind()
{
    if (Tab* const tab = active_tab(); tab && pages_in_engines) {
        ask(*tab, [open = find_open, query = find_query](Browser& shell) {
            Impl& page = *shell.m_impl;
            page.find_open = open;
            page.find_query = query;
            page.refind();
        });
        dirty.mark();
        return;
    }
    if (Tab* const tab = active_tab()) {
        tab->current_match = 0;
        update_matches(*tab);
        scroll_to_match(*tab);
    }
    dirty.mark();
}

void Browser::Impl::edit_find(KeyEvent const& key)
{
    if (key.key == Key::Enter) {
        find_step(key.shift ? -1 : +1);
        return;
    }
    if (key.key == Key::Escape) {
        close_find();
        return;
    }
    if (edit_text(find_query, find_caret, find_select_all, key))
        refind();
}

void Browser::Impl::type_into_find(char32_t code_point)
{
    if (find_select_all) {
        find_query.clear();
        find_caret = 0;
        find_select_all = false;
    }
    std::string utf8;
    append_utf8(utf8, code_point);
    find_query.insert(find_caret, utf8);
    find_caret += utf8.size();
    refind();
}

std::string Browser::Impl::find_status(Tab const& tab) const
{
    if (pages_in_engines)
        return find_open && !find_query.empty() ? tab.page_find_status : std::string();
    if (!find_open || find_query.empty())
        return {};
    if (tab.matches.empty())
        return "No matches";
    return std::to_string(tab.current_match + 1) + " of " + std::to_string(tab.matches.size());
}

Browser::Impl::Tab* Browser::Impl::tab_with_focused_control()
{
    Tab* const tab = active_tab();
    return tab && tab->document && tab->controls.focused ? tab : nullptr;
}

}
