#include "ui/BrowserImpl.h"

namespace sashfold::ui {

void Browser::Impl::gather_runs(layout::Fragment const& fragment, std::vector<layout::TextRun const*>& out)
{
    for (layout::TextRun const& run : fragment.runs)
        out.push_back(&run);
    for (layout::Fragment const& child : fragment.children)
        gather_runs(child, out);
}

std::size_t Browser::Impl::offset_at(layout::TextRun const& run, float px)
{
    std::size_t best = 0;
    float best_distance = std::fabs(run.x - px);
    for (std::size_t i = 1; i <= run.text.size(); ++i) {
        float const distance = std::fabs(run.x + prefix_width(run, i) - px);
        if (distance < best_distance) {
            best = i;
            best_distance = distance;
        }
    }
    return best;
}

std::optional<Browser::Impl::TextPosition> Browser::Impl::position_at(std::vector<layout::TextRun const*> const& runs, float px, float py)
{
    if (runs.empty())
        return std::nullopt;
    std::optional<std::size_t> same_line;
    float same_line_distance = 0;
    std::optional<std::size_t> above;
    float above_bottom = 0;
    for (std::size_t i = 0; i < runs.size(); ++i) {
        layout::TextRun const& run = *runs[i];
        // Inert text cannot be selected: a press or a drag finds the text around it.
        if (run.text.empty() || (run.style && run.style->inert))
            continue;
        text::FaceMetrics const metrics = run_metrics(run);
        float const top = run.baseline_y - metrics.ascent;
        float const bottom = run.baseline_y + metrics.descent;
        if (py >= top && py < bottom) {
            if (px >= run.x && px < run.x + run.width)
                return TextPosition { i, offset_at(run, px) };
            float const distance = px < run.x ? run.x - px : px - (run.x + run.width);
            if (!same_line || distance < same_line_distance) {
                same_line = i;
                same_line_distance = distance;
            }
        } else if (bottom <= py && (!above || bottom >= above_bottom)) {
            above = i;
            above_bottom = bottom;
        }
    }
    if (same_line) {
        layout::TextRun const& run = *runs[*same_line];
        return TextPosition { *same_line, px < run.x ? 0 : run.text.size() };
    }
    if (above)
        return TextPosition { *above, runs[*above]->text.size() };
    return TextPosition { 0, 0 };
}

std::optional<Browser::Impl::Selection> Browser::Impl::whole_element_selection(std::vector<layout::TextRun const*> const& runs,
    css::StyleMap const& styles, std::size_t index)
{
    if (index >= runs.size() || !runs[index]->style || runs[index]->style->user_select_used != css::UserSelect::All)
        return std::nullopt;
    auto const all = [&styles](dom::Node const* node) {
        if (!node || !node->is_element())
            return false;
        auto const it = styles.find(static_cast<dom::Element const*>(node));
        return it != styles.end() && it->second.user_select_used == css::UserSelect::All;
    };
    dom::Node const* root = runs[index]->element;
    while (root && all(root->parent()))
        root = root->parent();
    if (!root)
        return std::nullopt;
    auto const inside = [root](layout::TextRun const& run) {
        for (dom::Node const* node = run.element; node; node = node->parent()) {
            if (node == root)
                return true;
        }
        return false;
    };
    std::size_t first = index;
    while (first > 0 && inside(*runs[first - 1]))
        --first;
    std::size_t last = index;
    while (last + 1 < runs.size() && inside(*runs[last + 1]))
        ++last;
    return Selection { TextPosition { first, 0 }, TextPosition { last, runs[last]->text.size() } };
}

Browser::Impl::Selection Browser::Impl::word_selection(std::vector<layout::TextRun const*> const& runs, TextPosition at)
{
    if (at.run >= runs.size())
        return Selection { at, at };
    float const baseline = runs[at.run]->baseline_y;
    std::size_t first = at.run;
    while (first > 0 && runs[first - 1]->baseline_y == baseline)
        --first;
    std::size_t last = at.run;
    while (last + 1 < runs.size() && runs[last + 1]->baseline_y == baseline)
        ++last;
    std::u32string line;
    std::vector<std::size_t> starts;
    for (std::size_t i = first; i <= last; ++i) {
        starts.push_back(line.size());
        line += runs[i]->text;
    }
    std::size_t const offset = starts[at.run - first] + std::min(at.offset, runs[at.run]->text.size());
    auto const [from, to] = field_edit::word_at(line, offset);
    // Back from an index of the joined line to a run and an offset in it.
    auto const place = [&](std::size_t index, bool is_end) {
        for (std::size_t i = last + 1; i-- > first;) {
            std::size_t const start = starts[i - first];
            if (index > start || (index == start && !is_end) || i == first)
                return TextPosition { i, std::min(index - start, runs[i]->text.size()) };
        }
        return TextPosition { first, 0 };
    };
    return Selection { place(from, false), place(to, true) };
}

Browser::Impl::Selection Browser::Impl::paragraph_selection(std::vector<layout::TextRun const*> const& runs, css::StyleMap const& styles,
    std::size_t index)
{
    if (index >= runs.size())
        return Selection {};
    dom::Node const* block = runs[index]->element;
    while (block && block->is_element()) {
        auto const it = styles.find(static_cast<dom::Element const*>(block));
        if (it != styles.end() && it->second.display != css::Display::Inline && it->second.display != css::Display::Contents)
            break;
        block = block->parent();
    }
    auto const inside = [block](layout::TextRun const& run) {
        for (dom::Node const* node = run.element; node; node = node->parent()) {
            if (node == block)
                return true;
        }
        return false;
    };
    std::size_t first = index;
    while (first > 0 && inside(*runs[first - 1]))
        --first;
    std::size_t last = index;
    while (last + 1 < runs.size() && inside(*runs[last + 1]))
        ++last;
    return Selection { TextPosition { first, 0 }, TextPosition { last, runs[last]->text.size() } };
}

std::pair<Browser::Impl::TextPosition, Browser::Impl::TextPosition> Browser::Impl::ordered(Selection const& selection)
{
    if (selection.focus < selection.anchor)
        return { selection.focus, selection.anchor };
    return { selection.anchor, selection.focus };
}

std::vector<layout::TextRun const*> const& Browser::Impl::runs_of(Tab const& tab)
{
    if (tab.selection_frame) {
        if (FrameView const* const view = view_of(tab, tab.selection_frame))
            return view->runs;
    }
    return tab.runs;
}

std::string Browser::Impl::selected_text(Tab const& tab)
{
    std::vector<layout::TextRun const*> const& runs = runs_of(tab);
    if (!tab.selection || runs.empty())
        return {};
    auto const [start, end] = ordered(*tab.selection);
    std::string out;
    std::optional<float> last_baseline;
    for (std::size_t i = start.run; i <= end.run && i < runs.size(); ++i) {
        layout::TextRun const& run = *runs[i];
        if (!selectable(run))
            continue; // user-select: none: neither shown selected nor copied
        std::size_t const from = i == start.run ? std::min(start.offset, run.text.size()) : 0;
        std::size_t const to = i == end.run ? std::min(end.offset, run.text.size()) : run.text.size();
        if (to <= from)
            continue;
        if (last_baseline && run.baseline_y != *last_baseline)
            out += '\n';
        last_baseline = run.baseline_y;
        out += to_utf8(std::u32string_view(run.text).substr(from, to - from));
    }
    return out;
}

Browser::Impl::TextPosition Browser::Impl::step(std::vector<layout::TextRun const*> const& runs, TextPosition position, int direction)
{
    std::size_t const size = runs[position.run]->text.size();
    if (direction > 0) {
        if (position.offset < size) {
            ++position.offset;
        } else if (position.run + 1 < runs.size()) {
            ++position.run;
            position.offset = std::min<std::size_t>(1, runs[position.run]->text.size());
        }
    } else {
        if (position.offset > 0) {
            --position.offset;
        } else if (position.run > 0) {
            --position.run;
            std::size_t const previous = runs[position.run]->text.size();
            position.offset = previous > 0 ? previous - 1 : 0;
        }
    }
    return position;
}

std::optional<Browser::Impl::TextPosition> Browser::Impl::line_step(std::vector<layout::TextRun const*> const& runs, TextPosition position, int direction)
{
    layout::TextRun const& run = *runs[position.run];
    float const x = run.x + prefix_width(run, position.offset);
    std::optional<float> target;
    for (layout::TextRun const* const other : runs) {
        if (other->text.empty())
            continue;
        float const baseline = other->baseline_y;
        bool const candidate = direction > 0 ? baseline > run.baseline_y : baseline < run.baseline_y;
        if (!candidate)
            continue;
        if (!target || (direction > 0 ? baseline < *target : baseline > *target))
            target = baseline;
    }
    if (!target)
        return std::nullopt;
    return position_at(runs, x, *target);
}

Browser::Impl::TextPosition Browser::Impl::line_end(std::vector<layout::TextRun const*> const& runs, TextPosition position, bool end)
{
    float const baseline = runs[position.run]->baseline_y;
    std::size_t index = position.run;
    if (end) {
        while (index + 1 < runs.size() && runs[index + 1]->baseline_y == baseline)
            ++index;
        return TextPosition { index, runs[index]->text.size() };
    }
    while (index > 0 && runs[index - 1]->baseline_y == baseline)
        --index;
    return TextPosition { index, 0 };
}

void Browser::Impl::clear_selection(Tab& tab)
{
    dom::Element const* const previous = tab.selection_frame;
    tab.selection.reset();
    tab.selection_frame = nullptr;
    tab.selection_view.reset();
    selecting = false;
    if (previous)
        repaint_frames(tab, frames_to(tab, previous));
    dirty.mark();
}

void Browser::Impl::start_selection(Tab& tab, int x, int y)
{
    clear_selection(tab);
    std::optional<std::pair<float, float>> const point = page_point(x, y);
    if (!point)
        return;
    std::vector<FrameStep> const chain = frames_at(tab, point->first, point->second);
    bool const in_frame = !chain.empty();
    std::vector<layout::TextRun const*> const& runs = in_frame ? chain.back().view->runs : tab.runs;
    float const at_x = in_frame ? chain.back().x : point->first;
    float const at_y = in_frame ? chain.back().y : point->second;
    if (unselectable_at(in_frame ? chain.back().view->layout.root : tab.layout.root,
            in_frame ? chain.back().view->styles : tab.styles, at_x, at_y))
        return;
    std::optional<TextPosition> const position = position_at(runs, at_x, at_y);
    if (!position)
        return;
    tab.selection = Selection { *position, *position };
    // A second press in a short while, where the first was, selects the
    // word there; a third, the paragraph (as every engine does).
    auto const now = std::chrono::steady_clock::now();
    int const slop = static_cast<int>(std::lround(4 * scale));
    bool const again = page_press && now - page_press->at < std::chrono::milliseconds(500)
        && std::abs(x - page_press->x) <= slop && std::abs(y - page_press->y) <= slop;
    int const count = again ? std::min(page_press->count + 1, 3) : 1;
    page_press = PagePress { now, x, y, count };
    css::StyleMap const& styles = in_frame ? chain.back().view->styles : tab.styles;
    bool unit = false;
    if (count == 2) {
        tab.selection = word_selection(runs, *position);
        unit = true;
    } else if (count == 3) {
        tab.selection = paragraph_selection(runs, styles, position->run);
        unit = true;
    }
    // In an element whose text is selected as a whole (user-select: all),
    // a press selects all of it: the outermost such element's runs.
    if (std::optional<Selection> const whole = whole_element_selection(runs, styles, position->run)) {
        tab.selection = *whole;
        unit = true;
    }
    if (!in_frame)
        push_selection(tab);
    if (in_frame) {
        FrameStep const& step = chain.back();
        tab.selection_frame = step.container;
        if (auto const it = step.holder->find(step.container); it != step.holder->end())
            tab.selection_view = it->second.view;
    }
    // A word, a paragraph or a whole element stays selected: the press is
    // not the start of a drag that would put the focus under the pointer.
    selecting = !unit;
    dirty.mark();
}

void Browser::Impl::release_on_page(int button)
{
    if (pages_in_engines || pressed_realm == nullptr)
        return;
    bindings::Realm* const realm = pressed_realm;
    pressed_realm = nullptr;
    Tab* const tab = active_tab();
    if (!tab || !tab->document || !realm_alive(*tab, realm))
        return;
    std::optional<PageHit> const hit = hover == Hover::Content ? page_hit(mouse_x, mouse_y) : std::nullopt;
    bool const same_document = hit && hit->realm == realm;
    bindings::MouseInit init = same_document ? hit->init : drag_point(*tab, mouse_x, mouse_y);
    init.button = button == 1 ? 0 : button == 2 ? 1 : 2;
    init.ctrl = press_modifiers.ctrl;
    init.shift = press_modifiers.shift;
    init.alt = press_modifiers.alt;
    script_started = std::chrono::steady_clock::now();
    clicked_link.reset();
    realm->pointer_released(same_document ? hit->element : realm->document_root(), init, true);
    ensure_fresh(*tab);
    dirty.mark();
    if (tab->document)
        update_hover(mouse_x, mouse_y); // the page may have changed under the pointer
    follow_clicked_link();
}

void Browser::Impl::follow_clicked_link()
{
    if (!clicked_link)
        return;
    ClickedLink const link = std::move(*clicked_link);
    clicked_link.reset();
    if ((link.ctrl || link.shift) && is_navigable_scheme(link.url.scheme)) {
        SentBy const by = active_tab() ? sender_of(*active_tab()) : SentBy {};
        if (link.shift)
            open_in_front(link.url, by);
        else
            open_in_new_tab(link.url, by);
        return;
    }
    follow_link_to(link.url, link.target, link.frame);
}

void Browser::Impl::select_all_text(Tab& tab)
{
    if (tab.runs.empty())
        return;
    clear_selection(tab); // the page's text, whatever frame held one
    tab.selection = Selection { TextPosition { 0, 0 },
        TextPosition { tab.runs.size() - 1, tab.runs.back()->text.size() } };
    dirty.mark();
}

bool Browser::Impl::extend_selection(Tab& tab, KeyEvent const& key)
{
    if (!tab.selection || tab.runs.empty())
        return false;
    TextPosition const focus = tab.selection->focus;
    std::optional<TextPosition> next;
    switch (key.key) {
    case Key::Left: next = step(runs_of(tab), focus, -1); break;
    case Key::Right: next = step(runs_of(tab), focus, +1); break;
    case Key::Up: next = line_step(runs_of(tab), focus, -1); break;
    case Key::Down: next = line_step(runs_of(tab), focus, +1); break;
    case Key::Home: next = line_end(runs_of(tab), focus, false); break;
    case Key::End: next = line_end(runs_of(tab), focus, true); break;
    default: return false;
    }
    if (next && !(*next == focus)) {
        tab.selection->focus = *next;
        if (tab.selection_frame)
            repaint_frames(tab, frames_to(tab, tab.selection_frame));
        dirty.mark();
    }
    return true;
}

std::optional<Browser::Impl::EditingSurface> Browser::Impl::surface_of(Tab& tab, dom::Element const* container)
{
    if (!container)
        return EditingSurface { &tab.runs, &tab.layout.root, 0, 0, nullptr };
    FrameView* const view = view_of(tab, container);
    std::vector<FrameStep> const chain = frames_to(tab, container);
    if (!view || chain.empty())
        return std::nullopt;
    auto const [x, y] = origin_of(chain);
    return EditingSurface { &view->runs, &view->layout.root, x, y, view };
}

bool Browser::Impl::reserved_chord(KeyEvent const& key)
{
    if (key.key == Key::Tab || key.key == Key::PageUp || key.key == Key::PageDown)
        return true;
    if (key.key != Key::Letter)
        return false;
    char32_t const letter = key.letter >= U'a' && key.letter <= U'z' ? key.letter - 32 : key.letter;
    return letter == U'T' || letter == U'W' || letter == U'N' || (key.shift && letter == U'Q');
}

std::optional<Browser::Impl::EditingFocus> Browser::Impl::editing_focus(Tab& tab)
{
    if (!tab.controls.focused || !tab.realm)
        return std::nullopt;
    auto& focused = const_cast<dom::Element&>(*tab.controls.focused);
    bindings::Realm* realm = tab.realm.get();
    dom::Element const* container = nullptr;
    if (&focused.document() != tab.document.get()) {
        // In a frame's document: that frame's realm edits it.
        container = frame_holding_in(tab.frames, focused.document());
        FrameView* const view = container ? view_of(tab, container) : nullptr;
        if (!view || !view->realm)
            return std::nullopt;
        realm = view->realm;
    }
    dom::Element* const host = realm->editing_host(focused);
    if (host != &focused)
        return std::nullopt;
    return EditingFocus { realm, host, container };
}

std::uint32_t Browser::Impl::code_points_in(std::string const& utf8, std::uint32_t units)
{
    std::uint32_t seen = 0;
    std::uint32_t points = 0;
    for (std::size_t i = 0; i < utf8.size() && seen < units; ++i) {
        auto const byte = static_cast<unsigned char>(utf8[i]);
        if ((byte & 0xC0) == 0x80)
            continue;
        seen += byte >= 0xF0 ? 2 : 1;
        ++points;
    }
    return points;
}

std::uint32_t Browser::Impl::units_in(std::string const& utf8, std::uint32_t points)
{
    std::uint32_t seen = 0;
    std::uint32_t units = 0;
    for (std::size_t i = 0; i < utf8.size() && seen < points; ++i) {
        auto const byte = static_cast<unsigned char>(utf8[i]);
        if ((byte & 0xC0) == 0x80)
            continue;
        units += byte >= 0xF0 ? 2 : 1;
        ++seen;
    }
    return units;
}

std::optional<std::pair<dom::Node*, std::uint32_t>> Browser::Impl::dom_point_of(std::vector<layout::TextRun const*> const& runs,
    TextPosition position)
{
    if (position.run >= runs.size())
        return std::nullopt;
    layout::TextRun const& run = *runs[position.run];
    if (!run.source || !run.source->is_text()) {
        // Text no node holds (a marker, generated content): the next
        // run that has one, at its start.
        for (std::size_t i = position.run + 1; i < runs.size(); ++i) {
            if (runs[i]->source && runs[i]->source->is_text() && !runs[i]->source_reversed)
                return std::pair { const_cast<dom::Node*>(runs[i]->source),
                    units_in(data_of(*runs[i]->source), runs[i]->source_from) };
        }
        return std::nullopt;
    }
    std::uint32_t const length = static_cast<std::uint32_t>(run.text.size());
    std::uint32_t const offset = std::min<std::uint32_t>(static_cast<std::uint32_t>(position.offset), length);
    std::uint32_t const point = run.source_reversed ? run.source_from + (length - offset) : run.source_from + offset;
    return std::pair { const_cast<dom::Node*>(run.source), units_in(data_of(*run.source), point) };
}

std::optional<Browser::Impl::TextPosition> Browser::Impl::text_position_of(std::vector<layout::TextRun const*> const& runs, dom::Node const& node,
    std::uint32_t offset)
{
    if (node.is_text()) {
        std::uint32_t const point = code_points_in(data_of(node), offset);
        std::optional<TextPosition> best;
        for (std::size_t i = 0; i < runs.size(); ++i) {
            layout::TextRun const& run = *runs[i];
            if (run.source != &node)
                continue;
            std::uint32_t const length = static_cast<std::uint32_t>(run.text.size());
            if (point < run.source_from) {
                if (!best)
                    best = TextPosition { i, run.source_reversed ? length : 0 };
                break;
            }
            std::uint32_t const into = std::min(point - run.source_from, length);
            best = TextPosition { i, run.source_reversed ? length - into : into };
            if (point < run.source_from + length)
                break;
        }
        if (best)
            return best;
        // A node drawn nowhere (all of it collapsed away): as the place
        // before it.
        if (!node.parent())
            return std::nullopt;
        return text_position_of(runs, *node.parent(), node.index());
    }
    // Between nodes: the first run whose node is at or after the place.
    std::vector<dom::Node*> const& children = node.children();
    dom::Node const* const after = offset < children.size() ? children[offset] : nullptr;
    auto const is_at_or_after = [&](dom::Node const& source) {
        if (after) {
            for (dom::Node const* at = &source; at; at = at->parent()) {
                if (at == after)
                    return true;
            }
            // After `after` in tree order: an ancestor chain that meets
            // the node's children past it.
            for (dom::Node const* at = &source; at && at->parent(); at = at->parent()) {
                if (at->parent() == &node)
                    return at->index() >= offset;
            }
            return false;
        }
        for (dom::Node const* at = &source; at && at->parent(); at = at->parent()) {
            if (at->parent() == &node)
                return false;
        }
        return false;
    };
    std::optional<TextPosition> before;
    bool inside = false;
    for (std::size_t i = 0; i < runs.size(); ++i) {
        layout::TextRun const& run = *runs[i];
        if (!run.source)
            continue;
        bool within = false;
        for (dom::Node const* at = run.source; at; at = at->parent()) {
            if (at == &node) {
                within = true;
                break;
            }
        }
        if (!within) {
            if (inside)
                break;
            continue;
        }
        inside = true;
        if (is_at_or_after(*run.source))
            return TextPosition { i, run.source_reversed ? run.text.size() : 0 };
        before = TextPosition { i, run.source_reversed ? 0 : run.text.size() };
    }
    return before;
}

float Browser::Impl::resolved(css::LengthPercent const& length, float basis)
{
    switch (length.kind) {
    case css::LengthPercent::Kind::Px: return length.value;
    case css::LengthPercent::Kind::Percent: return length.value / 100 * basis;
    case css::LengthPercent::Kind::Calc: return length.value + length.percent / 100 * basis;
    case css::LengthPercent::Kind::Math: return css::resolve_expression(length.expression, basis);
    default: return 0;
    }
}

std::optional<Browser::Impl::CaretBox> Browser::Impl::caret_box(EditingSurface const& surface, dom::Node& node, std::uint32_t offset)
{
    std::vector<layout::TextRun const*> const& runs = *surface.runs;
    bool after_break = false;
    if (!node.is_text() && offset > 0 && offset <= node.children().size()) {
        dom::Node const* const before = node.children()[offset - 1];
        after_break = before->is_element() && static_cast<dom::Element const*>(before)->is_html("br");
    }
    std::optional<TextPosition> position = after_break ? std::nullopt : text_position_of(runs, node, offset);
    // A place before a node of the same block only: a run found in
    // another block is not where an empty line's caret goes.
    if (position && !node.is_text()) {
        dom::Node const* const source = runs[position->run]->source;
        dom::Node const* block = &node;
        while (block && block->is_element() && !fragment_for(*surface.root, static_cast<dom::Element const*>(block)))
            block = block->parent();
        bool same = false;
        for (dom::Node const* at = source; at; at = at->parent()) {
            if (at == &node) {
                same = true;
                break;
            }
        }
        if (!same)
            position.reset();
    }
    if (position) {
        layout::TextRun const& run = *runs[position->run];
        text::FaceMetrics const metrics = run_metrics(run);
        float const x = run.x + prefix_width(run, position->offset);
        return CaretBox { x, run.baseline_y - metrics.ascent, metrics.ascent + metrics.descent, run.style->color };
    }
    // No text at the place: the line's start in the nearest box.
    dom::Element const* box_element = node.is_element() ? static_cast<dom::Element const*>(&node) : nullptr;
    if (!box_element && node.parent() && node.parent()->is_element())
        box_element = static_cast<dom::Element const*>(node.parent());
    layout::Fragment const* box = nullptr;
    for (dom::Element const* at = box_element; at && !box; at = at->parent() && at->parent()->is_element() ? static_cast<dom::Element const*>(at->parent()) : nullptr)
        box = fragment_for(*surface.root, at);
    if (!box || !box->style)
        return std::nullopt;
    css::ComputedStyle const& style = *box->style;
    float const size = style.font_size;
    float const line = size * 1.2f;
    float x = box->x + style.border_left.width + resolved(style.padding_left, box->width);
    float top = box->y + style.border_top.width + resolved(style.padding_top, box->width);
    if (after_break) {
        // The line after a <br>: below the last text before it in the box.
        dom::Node const* const br = node.children()[offset - 1];
        float bottom = -1;
        for (layout::TextRun const* run : runs) {
            if (!run->source)
                continue;
            bool within = false;
            for (dom::Node const* at = run->source; at; at = at->parent()) {
                if (at == box_element) {
                    within = true;
                    break;
                }
            }
            if (!within)
                continue;
            // Only text before the <br>.
            dom::Node const* top_child = run->source;
            while (top_child && top_child->parent() != br->parent())
                top_child = top_child->parent();
            if (!top_child || top_child->index() > br->index())
                continue;
            text::FaceMetrics const metrics = run_metrics(*run);
            bottom = std::max(bottom, run->baseline_y + metrics.descent);
        }
        // Each <br> before this one with no text after it adds a line.
        int empty_lines = 0;
        for (std::uint32_t i = offset; i-- > 0;) {
            dom::Node const* const child = node.children()[i];
            if (child->is_element() && static_cast<dom::Element const*>(child)->is_html("br"))
                ++empty_lines;
            else if (!child->is_text() || !data_of(*child).empty())
                break;
        }
        if (bottom >= 0)
            top = bottom + static_cast<float>(empty_lines - 1) * line;
        else
            top += static_cast<float>(empty_lines) * line;
    }
    return CaretBox { x, top + (line - size * 1.15f) / 2, size * 1.15f, style.color };
}

void Browser::Impl::pull_selection(Tab& tab)
{
    if (std::optional<EditingFocus> const in_frame = editing_focus(tab); in_frame && in_frame->frame) {
        pull_frame_selection(tab, *in_frame);
        return;
    }
    if (!tab.realm || tab.selection_frame)
        return;
    // A drag selecting in an editor is the window's to draw while it
    // goes; it is pushed to the document as it moves.
    if (selecting && editing_drag && tab.selection)
        return;
    std::uint64_t const version = tab.realm->selection_version();
    bool const editing = editing_focus(tab).has_value();
    if (!editing && version == tab.selection_seen)
        return;
    tab.selection_seen = version;
    std::optional<bindings::Realm::SelectionPoints> points = tab.realm->selection();
    if (std::optional<EditingFocus> const focused = editing_focus(tab)) {
        // A host given the focus with the selection elsewhere: the caret
        // at the start of its text (HTML §6.6.3's focusing steps).
        bool inside = false;
        for (dom::Node const* at = points ? points->focus : nullptr; at; at = at->parent()) {
            if (at == focused->host) {
                inside = true;
                break;
            }
        }
        if (!inside) {
            dom::Node* first = focused->host;
            while (!first->children().empty() && !first->is_text())
                first = first->children().front();
            if (!first->is_text())
                first = focused->host;
            focused->realm->set_selection(*first, 0, *first, 0);
            tab.selection_seen = focused->realm->selection_version();
            points = focused->realm->selection();
        }
    }
    if (!points) {
        if (editing)
            tab.selection.reset();
        return;
    }
    std::optional<TextPosition> const anchor = text_position_of(tab.runs, *points->anchor, points->anchor_offset);
    std::optional<TextPosition> const focus = text_position_of(tab.runs, *points->focus, points->focus_offset);
    if (anchor && focus && !(points->anchor == points->focus && points->anchor_offset == points->focus_offset))
        tab.selection = Selection { *anchor, *focus };
    else if (editing || (anchor && focus))
        tab.selection.reset();
}

void Browser::Impl::pull_frame_selection(Tab& tab, EditingFocus const& editing)
{
    // A drag under way is the window's to draw; it is pushed as it goes.
    if (selecting && editing_drag && tab.selection_frame == editing.frame)
        return;
    std::optional<EditingSurface> const surface = surface_of(tab, editing.frame);
    if (!surface)
        return;
    std::optional<bindings::Realm::SelectionPoints> points = editing.realm->selection();
    bool inside = false;
    for (dom::Node const* at = points ? points->focus : nullptr; at; at = at->parent()) {
        if (at == editing.host) {
            inside = true;
            break;
        }
    }
    if (!inside) {
        dom::Node* first = editing.host;
        while (!first->children().empty() && !first->is_text())
            first = first->children().front();
        if (!first->is_text())
            first = editing.host;
        editing.realm->set_selection(*first, 0, *first, 0);
        points = editing.realm->selection();
    }
    std::optional<Selection> const before = tab.selection;
    dom::Element const* const before_frame = tab.selection_frame;
    tab.selection.reset();
    tab.selection_frame = editing.frame;
    tab.selection_view = shared_view_in(tab.frames, editing.frame);
    if (points && !(points->anchor == points->focus && points->anchor_offset == points->focus_offset)) {
        std::optional<TextPosition> const anchor = text_position_of(*surface->runs, *points->anchor, points->anchor_offset);
        std::optional<TextPosition> const focus = text_position_of(*surface->runs, *points->focus, points->focus_offset);
        if (anchor && focus)
            tab.selection = Selection { *anchor, *focus };
    }
    bool const same = before_frame == tab.selection_frame && before.has_value() == tab.selection.has_value()
        && (!before || (before->anchor == tab.selection->anchor && before->focus == tab.selection->focus));
    if (!same)
        repaint_frames(tab, frames_to(tab, editing.frame));
}

void Browser::Impl::push_selection(Tab& tab)
{
    if (std::optional<EditingFocus> const in_frame = editing_focus(tab); in_frame && in_frame->frame) {
        // A selection dragged in a frame's editor is its document's.
        FrameView const* const view = tab.selection && tab.selection_frame == in_frame->frame ? view_of(tab, in_frame->frame) : nullptr;
        if (!view)
            return;
        std::optional<std::pair<dom::Node*, std::uint32_t>> const anchor = dom_point_of(view->runs, tab.selection->anchor);
        std::optional<std::pair<dom::Node*, std::uint32_t>> const focus = dom_point_of(view->runs, tab.selection->focus);
        if (!anchor || !focus)
            return;
        script_started = std::chrono::steady_clock::now();
        in_frame->realm->set_selection(*anchor->first, anchor->second, *focus->first, focus->second);
        return;
    }
    if (!tab.realm || tab.selection_frame || !tab.selection)
        return;
    std::optional<std::pair<dom::Node*, std::uint32_t>> const anchor = dom_point_of(tab.runs, tab.selection->anchor);
    std::optional<std::pair<dom::Node*, std::uint32_t>> const focus = dom_point_of(tab.runs, tab.selection->focus);
    if (!anchor || !focus)
        return;
    script_started = std::chrono::steady_clock::now();
    tab.realm->set_selection(*anchor->first, anchor->second, *focus->first, focus->second);
    tab.selection_seen = tab.realm->selection_version();
}

bool Browser::Impl::press_in_editing_host(Tab& tab, dom::Element const& target, int x, int y, bool shift)
{
    if (!tab.realm)
        return false;
    if (&target.document() != tab.document.get())
        return press_in_frame_editing_host(tab, target, x, y, shift);
    dom::Element* const host = tab.realm->editing_host(const_cast<dom::Element&>(target));
    if (!host)
        return false;
    bool const was_focused = tab.controls.focused == host;
    focus_control(tab, host, false);
    std::optional<std::pair<float, float>> const point = page_point(x, y);
    // The runs of the host alone, so that a press in its padding lands
    // on its own text.
    std::vector<layout::TextRun const*> host_runs;
    std::vector<std::size_t> indexes;
    for (std::size_t i = 0; i < tab.runs.size(); ++i) {
        for (dom::Node const* at = tab.runs[i]->source; at; at = at->parent()) {
            if (at == host) {
                host_runs.push_back(tab.runs[i]);
                indexes.push_back(i);
                break;
            }
        }
    }
    std::optional<std::pair<dom::Node*, std::uint32_t>> place;
    if (point && !host_runs.empty()) {
        if (std::optional<TextPosition> const local = position_at(host_runs, point->first, point->second))
            place = dom_point_of(tab.runs, TextPosition { indexes[local->run], local->offset });
    }
    if (!place)
        place = std::pair<dom::Node*, std::uint32_t> { host, 0 };
    std::optional<bindings::Realm::SelectionPoints> const now = tab.realm->selection();
    script_started = std::chrono::steady_clock::now();
    if (shift && was_focused && now)
        tab.realm->set_selection(*now->anchor, now->anchor_offset, *place->first, place->second);
    else
        tab.realm->set_selection(*place->first, place->second, *place->first, place->second);
    ensure_fresh(tab);
    tab.selection_seen = tab.realm->selection_version();
    tab.selection.reset();
    pull_selection(tab);
    // A drag goes on from here as a selection of the page's text does.
    TextPosition const start = tab.selection ? tab.selection->anchor : TextPosition {};
    if (std::optional<std::pair<float, float>> const at = page_point(x, y)) {
        if (std::optional<TextPosition> const p = position_at(tab.runs, at->first, at->second)) {
            tab.selection = Selection { shift && tab.selection ? start : *p, *p };
            editing_drag = true;
            selecting = true;
        }
    }
    // (A selection that is only a caret stays for the drag to extend;
    // the next look at the document's selection lets it go.)
    dirty.mark();
    return true;
}

bool Browser::Impl::press_in_frame_editing_host(Tab& tab, dom::Element const& target, int x, int y, bool shift)
{
    dom::Element const* const container = frame_holding_in(tab.frames, target.document());
    FrameView* const view = container ? view_of(tab, container) : nullptr;
    if (!view || !view->realm)
        return false;
    dom::Element* const host = view->realm->editing_host(const_cast<dom::Element&>(target));
    if (!host)
        return false;
    std::optional<std::pair<float, float>> const point = page_point(x, y);
    std::vector<FrameStep> const chain = point ? frames_at(tab, point->first, point->second) : std::vector<FrameStep> {};
    if (chain.empty() || chain.back().view != view)
        return false;
    bool const was_focused = tab.controls.focused == host;
    focus_control(tab, host, false);
    std::vector<layout::TextRun const*> host_runs;
    std::vector<std::size_t> indexes;
    for (std::size_t i = 0; i < view->runs.size(); ++i) {
        for (dom::Node const* at = view->runs[i]->source; at; at = at->parent()) {
            if (at == host) {
                host_runs.push_back(view->runs[i]);
                indexes.push_back(i);
                break;
            }
        }
    }
    std::optional<std::pair<dom::Node*, std::uint32_t>> place;
    if (!host_runs.empty()) {
        if (std::optional<TextPosition> const local = position_at(host_runs, chain.back().x, chain.back().y))
            place = dom_point_of(view->runs, TextPosition { indexes[local->run], local->offset });
    }
    if (!place)
        place = std::pair<dom::Node*, std::uint32_t> { host, 0 };
    std::optional<bindings::Realm::SelectionPoints> const now = view->realm->selection();
    script_started = std::chrono::steady_clock::now();
    if (shift && was_focused && now)
        view->realm->set_selection(*now->anchor, now->anchor_offset, *place->first, place->second);
    else
        view->realm->set_selection(*place->first, place->second, *place->first, place->second);
    ensure_fresh(tab);
    if (std::optional<EditingFocus> const editing = editing_focus(tab))
        pull_frame_selection(tab, *editing);
    // A drag goes on from here as a selection of the container's text does.
    if (FrameView const* const fresh = view_of(tab, container)) {
        std::optional<std::pair<float, float>> const again = page_point(x, y);
        std::vector<FrameStep> const steps = again ? frames_at(tab, again->first, again->second) : std::vector<FrameStep> {};
        if (!steps.empty() && steps.back().view == fresh) {
            if (std::optional<TextPosition> const p = position_at(fresh->runs, steps.back().x, steps.back().y)) {
                TextPosition const start = shift && tab.selection ? tab.selection->anchor : *p;
                tab.selection = Selection { start, *p };
                tab.selection_frame = container;
                tab.selection_view = shared_view_in(tab.frames, container);
                editing_drag = true;
                selecting = true;
            }
        }
    }
    dirty.mark();
    return true;
}

bool Browser::Impl::move_in_editing_host(Tab& tab, EditingFocus const& editing, KeyEvent const& key)
{
    std::optional<EditingSurface> const surface = surface_of(tab, editing.frame);
    if (!surface)
        return true;
    std::vector<layout::TextRun const*> const& runs = *surface->runs;
    std::optional<bindings::Realm::SelectionPoints> const points = editing.realm->selection();
    if (!points)
        return false;
    std::optional<TextPosition> const anchor = text_position_of(runs, *points->anchor, points->anchor_offset);
    std::optional<TextPosition> focus = text_position_of(runs, *points->focus, points->focus_offset);
    if (!focus || runs.empty())
        return true;
    bool const collapsed = points->anchor == points->focus && points->anchor_offset == points->focus_offset;
    std::optional<TextPosition> next;
    auto const word_step = [&](TextPosition at, int direction) {
        // Past the spaces, then the letters, as Ctrl with an arrow does.
        auto const char_at = [&](TextPosition p) -> std::optional<char32_t> {
            layout::TextRun const& run = *runs[p.run];
            if (direction > 0)
                return p.offset < run.text.size() ? std::optional<char32_t>(run.text[p.offset]) : std::nullopt;
            return p.offset > 0 ? std::optional<char32_t>(run.text[p.offset - 1]) : std::nullopt;
        };
        auto const letter = [](char32_t c) { return c != U' ' && c != 0xA0 && c != U'\t' && !(c < 0x80 && std::ispunct(static_cast<int>(c))); };
        for (int guard = 0; guard < 4096; ++guard) {
            std::optional<char32_t> const c = char_at(at);
            if (c && letter(*c))
                break;
            TextPosition const moved = step(runs, at, direction);
            if (moved == at)
                return at;
            at = moved;
        }
        for (int guard = 0; guard < 4096; ++guard) {
            std::optional<char32_t> const c = char_at(at);
            if (!c || !letter(*c))
                break;
            TextPosition const moved = step(runs, at, direction);
            if (moved == at)
                break;
            at = moved;
        }
        return at;
    };
    switch (key.key) {
    case Key::Left:
    case Key::Right: {
        int const direction = key.key == Key::Left ? -1 : +1;
        if (!collapsed && !key.shift && anchor) {
            // A selection collapses to its side first.
            bool const focus_first = *focus < *anchor;
            next = (direction < 0) == focus_first ? *focus : *anchor;
        } else {
            next = key.ctrl ? word_step(*focus, direction) : step(runs, *focus, direction);
        }
        break;
    }
    case Key::Up: next = line_step(runs, *focus, -1); break;
    case Key::Down: next = line_step(runs, *focus, +1); break;
    case Key::Home: next = key.ctrl ? TextPosition { 0, 0 } : line_end(runs, *focus, false); break;
    case Key::End: next = key.ctrl ? TextPosition { runs.size() - 1, runs.back()->text.size() } : line_end(runs, *focus, true); break;
    default: return false;
    }
    if (!next)
        return true;
    std::optional<std::pair<dom::Node*, std::uint32_t>> const place = dom_point_of(runs, *next);
    if (!place)
        return true;
    // The caret stays in its host.
    bool inside = false;
    for (dom::Node const* at = place->first; at; at = at->parent()) {
        if (at == editing.host) {
            inside = true;
            break;
        }
    }
    if (!inside)
        return true;
    script_started = std::chrono::steady_clock::now();
    if (key.shift)
        editing.realm->set_selection(*points->anchor, points->anchor_offset, *place->first, place->second);
    else
        editing.realm->set_selection(*place->first, place->second, *place->first, place->second);
    pull_selection(tab);
    reveal_caret(tab, editing);
    dirty.mark();
    return true;
}

void Browser::Impl::reveal_caret(Tab& tab, EditingFocus const& editing)
{
    std::optional<bindings::Realm::SelectionPoints> const points = editing.realm->selection();
    if (!points)
        return;
    if (editing.frame) {
        // An editor in a frame: the page brought to where the caret is.
        std::optional<EditingSurface> const surface = surface_of(tab, editing.frame);
        std::optional<CaretBox> const box = surface ? caret_box(*surface, *points->focus, points->focus_offset) : std::nullopt;
        if (!box || !reader_scrolls(tab.layout))
            return;
        int const top = static_cast<int>(surface->y + box->top);
        int const bottom = static_cast<int>(surface->y + box->top + box->height) + 1;
        ChromeLayout const c = layout_chrome();
        int const margin = std::min(c.content.height / 8, bottom - top);
        if (top < tab.scroll_y)
            set_scroll(tab, top - margin);
        else if (bottom > tab.scroll_y + c.content.height)
            set_scroll(tab, bottom - c.content.height + margin);
        return;
    }
    auto const caret_rect = [&]() -> std::optional<Rect> {
        std::optional<CaretBox> const box = caret_box(tab, *points->focus, points->focus_offset);
        if (!box)
            return std::nullopt;
        return Rect { static_cast<int>(box->x), static_cast<int>(box->top), 1, static_cast<int>(box->height) + 1 };
    };
    if (!caret_rect())
        return;
    if (layout::Fragment const* const host_box = fragment_for(tab.layout.root, editing.host)) {
        std::vector<layout::Fragment const*> chain;
        if (scroll_chain(tab.layout.root, host_box, nullptr, chain)) {
            if (layout::is_scroll_container(*host_box))
                chain.push_back(host_box);
            if (!chain.empty()) {
                reveal_within_boxes(tab, chain, [&] { return caret_rect().value_or(Rect {}); });
                ensure_fresh(tab);
            }
        }
    }
    std::optional<Rect> const at = caret_rect();
    if (!at || !reader_scrolls(tab.layout))
        return;
    ChromeLayout const c = layout_chrome();
    int const margin = std::min(c.content.height / 8, static_cast<int>(at->height));
    if (at->y < tab.scroll_y)
        set_scroll(tab, at->y - margin);
    else if (at->bottom() > tab.scroll_y + c.content.height)
        set_scroll(tab, at->bottom() - c.content.height + margin);
}

bool Browser::Impl::type_into_editing_host(char32_t code_point)
{
    Tab* const tab = active_tab();
    std::optional<EditingFocus> const editing = tab ? editing_focus(*tab) : std::nullopt;
    if (!editing)
        return false;
    std::string utf8;
    append_utf8(utf8, code_point);
    script_started = std::chrono::steady_clock::now();
    editing->realm->edit("insertText", utf8);
    edited(*tab);
    return true;
}

void Browser::Impl::copy_selection()
{
    if (address_focus) {
        // What is selected; with nothing selected, all of it.
        auto const [from, to] = address_range();
        if (from != to)
            platform::write_clipboard_text(address.substr(from, to - from));
        else if (!address.empty())
            platform::write_clipboard_text(address);
        return;
    }
    if (pages_in_engines) {
        ask_front([](Browser& shell) { shell.m_impl->copy_selection(); });
        return;
    }
    // A field's own selection; with the focus on a button or a checkbox
    // it is the page's that is copied.
    if (Tab* const with_control = tab_with_focused_control(); with_control && !editing_focus(*with_control)
        && layout::is_text_kind(layout::control_kind(*with_control->controls.focused))) {
        if (page_took_clipboard(*with_control, "copy"))
            return;
        if (std::optional<std::string> const value = selected_in_control(*with_control); value && !value->empty())
            write_clipboard(*value);
        return;
    }
    Tab* const tab = active_tab();
    if (!tab)
        return;
    if (page_took_clipboard(*tab, "copy"))
        return;
    platform::ClipboardContent const content = page_selection_content(*tab);
    if (!content.text.empty())
        write_clipboard_content(content);
}

void Browser::Impl::paste()
{
    if (pages_in_engines && !address_focus) {
        // Into the page's field, by the page's engine.
        if (!find_focus && !palette_open) {
            if (page_threads) {
                with_clipboard([this](std::optional<platform::ClipboardContent> clip) {
                    ask_front_now([clip](Browser& shell) {
                        shell.m_impl->clipboard_told = clip;
                        shell.m_impl->clipboard_fresh = true;
                        shell.m_impl->paste();
                    });
                });
            } else {
                ask_front([](Browser& shell) { shell.m_impl->paste(); });
            }
        }
        return;
    }
    // A page's engine of its own thread: the shell reads, and hands it
    // what it read.
    if (engine_self && engine_self->threaded && !std::exchange(clipboard_fresh, false)) {
        ask_shell([](Impl& shell, std::size_t tab) { shell.paste_into_page(tab); });
        return;
    }
    // The window's own fields (the address, find, the palette), in a
    // window whose pages have threads: read without waiting, then typed.
    if (page_threads && !engine_self) {
        with_clipboard([this](std::optional<platform::ClipboardContent> clip) {
            if (clip)
                paste_content(*clip);
        });
        return;
    }
    std::optional<platform::ClipboardContent> const content = read_clipboard_content();
    if (content)
        paste_content(*content);
}

void Browser::Impl::paste_content(platform::ClipboardContent const& pasted)
{
    std::optional<platform::ClipboardContent> const content = pasted;
    if (content->text.empty() && content->html.empty() && content->png.empty())
        return;
    if (!address_focus && type_into_devtools(content->text))
        return;
    if (!address_focus) {
        // Into a rich editor: what the reader's Ctrl+V does, by the menu.
        Tab* const tab = active_tab();
        if (std::optional<EditingFocus> const editing = tab ? editing_focus(*tab) : std::nullopt) {
            if (page_took_clipboard(*tab, "paste", &*content))
                return;
            script_started = std::chrono::steady_clock::now();
            editing->realm->paste_into_editing_host({ content->text, content->html });
            edited(*tab);
            return;
        }
    }
    std::string const* const text = &content->text;
    Tab* const with_control = address_focus ? nullptr : tab_with_focused_control();
    bool const into_control = with_control != nullptr;
    if (!address_focus && !into_control)
        return;
    // The field's page hears the paste whatever it holds (a picture
    // alone, too), and may take it.
    if (into_control && page_took_clipboard(*with_control, "paste", &*content))
        return;
    if (text->empty())
        return;
    if (into_control) {
        dom::Element const& control = *with_control->controls.focused;
        if (layout::is_text_kind(layout::control_kind(control)))
            field_insert(*with_control, control, decode_utf8(*text), "insertFromPaste");
        return;
    }
    for (char32_t const c : decode_utf8(*text)) {
        if (c >= 0x20 && c != 0x7F)
            text_input(c);
    }
}

}
