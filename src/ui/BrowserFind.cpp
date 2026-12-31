#include "ui/BrowserImpl.h"

namespace sashfold::ui {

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
