#include "ui/BrowserImpl.h"

namespace sashfold::ui {

void Browser::Impl::edited(Tab& tab)
{
    ensure_fresh(tab);
    tab.selection.reset();
    pull_selection(tab);
    if (std::optional<EditingFocus> const editing = editing_focus(tab))
        reveal_caret(tab, *editing);
    dirty.mark();
}

std::optional<Browser::Impl::DragCandidate> Browser::Impl::drag_candidate_at(Tab& tab, int x, int y)
{
    std::optional<PageHit> const hit = page_hit(x, y);
    if (!hit || !hit->realm || !hit->element)
        return std::nullopt;
    DragCandidate candidate;
    candidate.realm = hit->realm;
    candidate.x = x;
    candidate.y = y;
    candidate.init = hit->init;
    candidate.init.buttons = 1;
    // In a focused field's selected text: that text (a password's never
    // leaves its field).
    if (dom::Element const* const control = tab.controls.focused;
        control && layout::is_text_kind(layout::control_kind(*control)) && layout::control_kind(*control) != layout::ControlKind::Password
        && control_at(x, y) == control && on_field_selection(tab, *control, x, y)) {
        dom::forms::TextSelection const selection = field_selection(tab, *control);
        std::u32string const text = field_text(tab, *control);
        std::string const part = utf8_of(text.substr(selection.start, selection.end - selection.start));
        candidate.kind = "selection";
        candidate.source = const_cast<dom::Element*>(control);
        candidate.data.emplace_back("text/plain", part);
        candidate.label = part;
        candidate.field = control;
        candidate.field_range = { selection.start, selection.end };
        return candidate;
    }
    // In the selection: the selected text and its markup.
    if (tab.selection && !(tab.selection->anchor == tab.selection->focus)) {
        std::optional<std::pair<float, float>> const point = page_point(x, y);
        std::vector<layout::TextRun const*> const& runs = runs_of(tab);
        float px = point ? point->first : 0;
        float py = point ? point->second : 0;
        bool inside_frame = true;
        if (tab.selection_frame) {
            std::vector<FrameStep> const chain = frames_to(tab, tab.selection_frame);
            inside_frame = !chain.empty() && hit->view == chain.back().view;
            if (!chain.empty()) {
                auto const [ox, oy] = origin_of(chain);
                px -= ox;
                py -= oy;
            }
        } else {
            inside_frame = hit->view == nullptr;
        }
        auto const [from, to] = ordered(*tab.selection);
        std::optional<TextPosition> const at = point && inside_frame ? position_at(runs, px, py) : std::nullopt;
        // The letter under the pointer, not the caret place nearest it:
        // a press on the selection's last letter is in the selection.
        std::optional<TextPosition> letter = at;
        if (letter && letter->run < runs.size() && letter->offset > 0
            && runs[letter->run]->x + prefix_width(*runs[letter->run], letter->offset) > px)
            --letter->offset;
        bool const within = letter && !(*letter < from) && *letter < to && run_contains(runs, *letter, px, py);
        if (within) {
            std::string const text = selected_text(tab);
            push_selection(tab);
            candidate.kind = "selection";
            candidate.source = hit->element;
            candidate.data.emplace_back("text/plain", text);
            if (std::string const markup = hit->realm->selection_markup(); !markup.empty())
                candidate.data.emplace_back("text/html", markup);
            candidate.label = text;
            candidate.dragged = hit->realm->selection();
            return candidate;
        }
    }
    // An element made draggable, a link, a picture — draggable="false"
    // on the way up keeps any of them still.
    for (dom::Node* at = hit->element; at && at->is_element(); at = at->parent()) {
        auto* const element = static_cast<dom::Element*>(at);
        if (dom::Attr const* const draggable = element->find_attribute("draggable")) {
            if (draggable->value == "false")
                return std::nullopt;
            if (draggable->value == "true") {
                candidate.kind = "element";
                candidate.source = element;
                candidate.label = html::text_content(*element).substr(0, 60);
                return candidate;
            }
        }
        if (element->is_html("a") && element->has_attribute("href")) {
            std::optional<net::Url> const url = link_at(x, y);
            if (!url)
                return std::nullopt;
            std::string const link_address = url->serialize();
            std::string text = html::text_content(*element);
            candidate.kind = "link";
            candidate.source = element;
            candidate.data.emplace_back("text/uri-list", link_address);
            candidate.data.emplace_back("text/plain", link_address);
            candidate.data.emplace_back("text/html", "<a href=\"" + link_address + "\">" + (text.empty() ? link_address : text) + "</a>");
            // A bookmark's own link on the page that manages them says
            // which bookmark it is (the shell believes it of that page alone).
            if (dom::Attr const* const which = element->find_attribute("data-bookmark"); which && on_bookmarks_page(tab))
                candidate.data.emplace_back(own_bookmark_format, which->value);
            candidate.label = text.empty() ? link_address : text;
            return candidate;
        }
        if (element->is_html("img") && element->has_attribute("src")) {
            candidate.kind = "element";
            candidate.source = element;
            std::string const src = element->find_attribute("src")->value;
            candidate.data.emplace_back("text/uri-list", src);
            candidate.data.emplace_back("text/html", "<img src=\"" + src + "\">");
            candidate.label = src;
            return candidate;
        }
    }
    return std::nullopt;
}

dom::Element* Browser::Impl::body_of(dom::Document& document)
{
    for (dom::Node* html : document.children()) {
        if (!html->is_element() || !static_cast<dom::Element*>(html)->is_html("html"))
            continue;
        for (dom::Node* child : html->children()) {
            if (child->is_element() && static_cast<dom::Element*>(child)->is_html("body"))
                return static_cast<dom::Element*>(child);
        }
    }
    return nullptr;
}

bool Browser::Impl::run_contains(std::vector<layout::TextRun const*> const& runs, TextPosition at, float x, float y)
{
    if (at.run >= runs.size())
        return false;
    layout::TextRun const& run = *runs[at.run];
    text::FaceMetrics const metrics = run_metrics(run);
    float const right = run.x + prefix_width(run, run.text.size());
    return y >= run.baseline_y - metrics.ascent && y <= run.baseline_y + metrics.descent && x >= run.x && x <= right;
}

bool Browser::Impl::begin_drag()
{
    DragCandidate candidate = std::move(*drag_candidate);
    drag_candidate.reset();
    Tab* const tab = active_tab();
    if (!tab || !candidate.realm || !candidate.source || !candidate.source->is_connected() || !realm_alive(*tab, candidate.realm))
        return false;
    script_started = std::chrono::steady_clock::now();
    if (!candidate.realm->drag_start(*candidate.source, candidate.init, candidate.data, candidate.kind)) {
        ensure_fresh(*tab);
        dirty.mark();
        return false;
    }
    // A drag under way: the press is over for the page (pointercancel,
    // and no mouseup or click to come), and no text is selected by it.
    candidate.realm->pointer_cancelled(candidate.init);
    pressed_realm = nullptr;
    selecting = false;
    editing_drag = false;
    if (candidate.kind != "selection")
        clear_selection(*tab);
    field_drag.reset();
    DragOperation operation;
    operation.realm = candidate.realm;
    operation.label = candidate.label;
    operation.dragged = candidate.dragged;
    operation.from_selection = candidate.kind == "selection";
    operation.init = candidate.init;
    operation.field = candidate.field;
    operation.field_range = candidate.field_range;
    drag_op = std::move(operation);
    if (engine_self) {
        asks::DragData told;
        for (auto const& [type, data] : candidate.realm->drag_data())
            told.items.push_back({ type, data });
        ask_shell(std::move(told));
    }
    ensure_fresh(*tab);
    dirty.mark();
    return true;
}

void Browser::Impl::drag_moved(int x, int y)
{
    Tab* const tab = active_tab();
    DragOperation& op = *drag_op;
    bindings::Realm* const realm = op.realm;
    if (!tab || !realm_alive(*tab, realm) || !realm->dragging()) {
        drag_op.reset();
        if (engine_self)
            ask_shell(asks::DragData {});
        return;
    }
    script_started = std::chrono::steady_clock::now();
    std::optional<PageHit> const hit = hover == Hover::Content ? page_hit(x, y) : std::nullopt;
    bindings::MouseInit init = hit ? hit->init : op.init;
    init.buttons = 1;
    op.init = init;
    dom::Element* const source = realm->drag_source();
    if (source && source->is_connected() && !realm->drag_event(*source, "drag", init)) {
        cancel_drag();
        return;
    }
    dom::Element* const immediate = hit && hit->realm == realm ? hit->element : nullptr;
    if (immediate != op.immediate) {
        op.immediate = immediate;
        dom::Element* next = nullptr;
        if (immediate) {
            bool const taken = !realm->drag_event(*immediate, "dragenter", init);
            if (taken || realm->editing_host(*immediate) || droppable_field(*immediate))
                next = immediate;
            else if (dom::Element* const body = body_of(immediate->document())) {
                if (body != op.current)
                    realm->drag_event(*body, "dragenter", init);
                next = body;
            }
        }
        if (op.current && op.current != next && op.current->is_connected()) {
            bindings::MouseInit left = init;
            left.related_target = next;
            realm->drag_event(*op.current, "dragleave", left);
        }
        op.current = next;
    }
    op.operation = "none";
    op.drop_host = nullptr;
    op.drop_point.reset();
    op.drop_field = nullptr;
    if (op.current && op.current->is_connected()) {
        bool const taken = !realm->drag_event(*op.current, "dragover", init);
        std::string const allowed = realm->drag_effect_allowed();
        auto const allows = [&](std::string const& effect) {
            return allowed == "uninitialized" || allowed == "all" || allowed == effect || (allowed == "copyLink" && (effect == "copy" || effect == "link"))
                || (allowed == "copyMove" && (effect == "copy" || effect == "move")) || (allowed == "linkMove" && (effect == "link" || effect == "move"));
        };
        if (taken) {
            std::string const effect = realm->drag_drop_effect();
            op.operation = effect != "none" && allows(effect) ? effect : "none";
        } else if (op.external && !op.files.empty()) {
            // Files from another program: a file input takes them; anywhere
            // else a drop opens the first in the tab, as every engine does.
            op.operation = "copy";
            if (hit && hit->realm == realm && hit->element && layout::is_control(*hit->element)
                && layout::control_kind(*hit->element) == layout::ControlKind::File && !dom::forms::actually_disabled(*hit->element))
                op.drop_file_input = hit->element;
            else
                op.drop_file_input = nullptr;
        } else if (dom::Element const* const field = hit && hit->realm == realm ? droppable_field(*op.current) : nullptr) {
            // A text field takes text by default, as an editor does: moved
            // when it is a selection's from this document, else copied.
            bool has_text = false;
            for (auto const& [format, value] : realm->drag_data())
                has_text = has_text || format == "text/plain";
            if (has_text) {
                std::string const wanted = op.from_selection && allows("move") ? "move" : "copy";
                op.operation = allows(wanted) ? wanted : allows("copy") ? "copy" : "none";
                if (op.operation != "none") {
                    op.drop_field = field;
                    op.drop_index = field_index_at(*tab, *field, x, y).value_or(field_text(*tab, *field).size());
                    // Not into the dragged text itself.
                    if (op.field == field && op.drop_index > op.field_range.first && op.drop_index < op.field_range.second)
                        op.operation = "none", op.drop_field = nullptr;
                }
            }
        } else if (dom::Element* const host = hit && hit->realm == realm ? realm->editing_host(*op.current) : nullptr) {
            // An editor takes text by default: moved within the
            // document it came from, copied otherwise.
            bool has_text = false;
            for (auto const& [format, value] : realm->drag_data())
                has_text = has_text || format == "text/plain" || format == "text/html" || format == "text/uri-list";
            if (has_text) {
                std::string const wanted = op.from_selection && allows("move") ? "move" : "copy";
                op.operation = allows(wanted) ? wanted : allows("copy") ? "copy" : "none";
                if (op.operation != "none") {
                    op.drop_host = host;
                    op.drop_point = drop_point_at(*tab, *host, hit->view, x, y);
                }
            }
        }
    }
    dirty.mark();
}

std::optional<std::pair<dom::Node*, std::uint32_t>> Browser::Impl::drop_point_at(Tab& tab, dom::Element& host, FrameView* view, int x, int y)
{
    std::optional<std::pair<float, float>> point = page_point(x, y);
    if (!point)
        return std::nullopt;
    std::vector<layout::TextRun const*> const* runs = &tab.runs;
    if (view) {
        std::vector<FrameStep> const chain = frames_at(tab, point->first, point->second);
        if (chain.empty() || chain.back().view != view)
            return std::nullopt;
        point = std::pair { chain.back().x, chain.back().y };
        runs = &view->runs;
    }
    std::vector<layout::TextRun const*> host_runs;
    std::vector<std::size_t> indexes;
    for (std::size_t i = 0; i < runs->size(); ++i) {
        for (dom::Node const* at = (*runs)[i]->source; at; at = at->parent()) {
            if (at == &host) {
                host_runs.push_back((*runs)[i]);
                indexes.push_back(i);
                break;
            }
        }
    }
    if (host_runs.empty())
        return std::pair<dom::Node*, std::uint32_t> { &host, static_cast<std::uint32_t>(host.children().size()) };
    std::optional<TextPosition> const local = position_at(host_runs, point->first, point->second);
    if (!local)
        return std::nullopt;
    return dom_point_of(*runs, TextPosition { indexes[local->run], local->offset });
}

std::vector<dom::forms::ChosenFile> Browser::Impl::files_of_uri_list(std::string const& list)
{
    std::vector<dom::forms::ChosenFile> files;
    std::size_t start = 0;
    while (start < list.size()) {
        std::size_t end = list.find('\n', start);
        if (end == std::string::npos)
            end = list.size();
        std::string line = list.substr(start, end - start);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();
        start = end + 1;
        if (line.empty() || line[0] == '#')
            continue;
        if (std::optional<std::string> const path = platform::path_of_file_uri(line)) {
            std::error_code error;
            if (std::filesystem::is_regular_file(*path, error) && can_be_read(*path))
                files.push_back(chosen_file(*path));
        }
    }
    return files;
}

void Browser::Impl::os_drag_enter(int x, int y, std::vector<std::string> const& offered, Browser::DragReader read, Browser::DragAnswer answer)
{
    // Our own drag, out on the desktop, passing back over the window:
    // not a drag from another program (the page that began it is waiting
    // for its end).
    if (drag_out_open) {
        if (answer)
            answer(platform::Window::DragAction::None, {});
        return;
    }
    OsDrag drag;
    drag.read = std::move(read);
    drag.answer = std::move(answer);
    auto const offers = [&](std::string_view format) { return std::find(offered.begin(), offered.end(), format) != offered.end(); };
    for (char const* text : { "text/plain;charset=utf-8", "UTF8_STRING", "text/plain", "TEXT", "STRING" }) {
        if (offers(text)) {
            drag.formats.emplace_back("text/plain", text);
            break;
        }
    }
    if (offers("text/html"))
        drag.formats.emplace_back("text/html", "text/html");
    if (offers("text/uri-list")) {
        std::optional<std::string> const list = drag.read ? drag.read("text/uri-list") : std::nullopt;
        if (list)
            drag.files = files_of_uri_list(*list);
        if (drag.files.empty())
            drag.formats.emplace_back("text/uri-list", "text/uri-list");
    }
    // A drag of files is files alone, as the engines show it.
    if (!drag.files.empty())
        drag.formats.clear();
    else if (offers("text/uri-list") && drag.read) {
        if (std::optional<std::string> list = drag.read("text/uri-list"))
            drag.link.emplace_back("text/uri-list", std::move(*list));
        if (std::optional<std::string> markup = offers("text/html") ? drag.read("text/html") : std::nullopt)
            drag.link.emplace_back("text/html", std::move(*markup));
    }
    std::vector<std::string> names;
    for (auto const& [name, offer] : drag.formats)
        names.push_back(name);
    std::vector<dom::forms::ChosenFile> files = drag.files;
    os_drag = std::move(drag);
    if (pages_in_engines) {
        auto const [px, py] = to_page(x, y);
        news::DragEntered told { px, py, names, {} };
        if (Tab* const front = active_tab(); front && engine_of(*front)) {
            for (dom::forms::ChosenFile const& file : files)
                told.files.push_back(front->engine->given->give(file, chosen::Given::By::Drop));
        }
        tell_front(told);
    } else {
        page_drag_enter(x, y, names, files);
    }
    os_link_over_bookmarks(x, y);
}

bool Browser::Impl::os_link_over_bookmarks(int x, int y)
{
    if (!os_drag || os_drag->link.empty() || !page_link_over_bookmarks(x, y, os_drag->link))
        return false;
    if (os_drag->answer && os_drag->answered != "bookmark") {
        os_drag->answered = "bookmark";
        os_drag->answer(carry->over == BookmarkCarry::Over::Folder ? platform::Window::DragAction::Copy : platform::Window::DragAction::None,
            "text/uri-list");
    }
    return true;
}

void Browser::Impl::page_drag_enter(int x, int y, std::vector<std::string> const& formats, std::vector<dom::forms::ChosenFile> const& files)
{
    Tab* const tab = active_tab();
    if (!tab || !tab->document || drag_op)
        return;
    update_hover(x, y);
    std::optional<PageHit> const hit = page_hit(x, y);
    bindings::Realm* const realm = hit && hit->realm ? hit->realm : tab->realm.get();
    if (!realm)
        return;
    script_started = std::chrono::steady_clock::now();
    realm->external_drag_start(formats, files);
    DragOperation operation;
    operation.realm = realm;
    operation.external = true;
    operation.files = files;
    if (hit)
        operation.init = hit->init;
    drag_op = std::move(operation);
    drag_moved(x, y);
    tell_drag_answer();
}

void Browser::Impl::page_drag_move(int x, int y)
{
    if (!drag_op || !drag_op->external)
        return;
    update_hover(x, y);
    drag_moved(x, y);
    tell_drag_answer();
}

void Browser::Impl::page_drag_leave()
{
    if (!drag_op || !drag_op->external)
        return;
    cancel_drag();
}

void Browser::Impl::tell_drag_answer()
{
    std::string const operation = drag_op ? drag_op->operation : std::string("none");
    if (engine_self) {
        ask_shell(asks::DragAnswer { operation });
        return;
    }
    os_drag_answer(operation);
}

void Browser::Impl::os_drag_answer(std::string const& operation)
{
    if (!os_drag || !os_drag->answer || os_drag->answered == operation)
        return;
    os_drag->answered = operation;
    using Action = platform::Window::DragAction;
    Action const action = operation == "move" ? Action::Move : operation == "copy" ? Action::Copy : operation == "link" ? Action::Link : Action::None;
    std::string const format = !os_drag->files.empty() ? std::string("text/uri-list") : os_drag->formats.empty() ? std::string() : os_drag->formats.front().second;
    os_drag->answer(action, format);
}

bool Browser::Impl::os_drag_drop(int x, int y)
{
    if (!os_drag)
        return false;
    if (os_link_over_bookmarks(x, y)) {
        // Let go over the bookmarks: a bookmark is made where the mark
        // stood, and the page hears no more of the drag.
        bool const taken = carry->over == BookmarkCarry::Over::Folder;
        drop_carry();
        os_drag_leave();
        return taken;
    }
    OsDrag drag = std::move(*os_drag);
    os_drag.reset();
    std::vector<std::pair<std::string, std::string>> data;
    if (drag.read) {
        for (auto const& [name, offer] : drag.formats) {
            if (std::optional<std::string> value = drag.read(offer))
                data.emplace_back(name, std::move(*value));
        }
    }
    if (pages_in_engines) {
        auto const [px, py] = to_page(x, y);
        news::DragDropped told { px, py, {} };
        for (auto& [type, text] : data)
            told.data.push_back({ type, std::move(text) });
        tell_front(told);
        // A page with a thread of its own has not got to it yet: what it
        // last said it would do with a drop is what there is to go by.
        Tab* const front = active_tab();
        Engine* const engine = front ? engine_of(*front) : nullptr;
        return drag.answered != "none" || (engine && !engine->threaded && engine->page().last_drop_taken);
    }
    return page_drag_drop(x, y, std::move(data));
}

bool Browser::Impl::page_drag_drop(int x, int y, std::vector<std::pair<std::string, std::string>> data)
{
    if (!drag_op || !drag_op->external)
        return false;
    page_drag_move(x, y);
    if (!drag_op)
        return false;
    Tab* const tab = active_tab();
    if (tab && realm_alive(*tab, drag_op->realm))
        drag_op->realm->external_drag_data(std::move(data));
    finish_drag();
    if (std::shared_ptr<platform::FileAtHand const> const file = std::exchange(dropped_file_to_open, nullptr)) {
        std::string const path = file->path();
        if (path.empty())
            ask_shell(asks::ShowDropped { chosen::number_of(*file) });
        else if (std::optional<net::Url> const url = net::parse_url("file://" + percent_encode_path(path)))
            open(*url);
    }
    return last_drop_operation != "none";
}

std::string Browser::Impl::percent_encode_path(std::string const& path)
{
    std::string out;
    for (unsigned char const c : path) {
        if (std::isalnum(c) || c == '/' || c == '-' || c == '.' || c == '_' || c == '~')
            out += static_cast<char>(c);
        else {
            char buffer[4];
            std::snprintf(buffer, sizeof buffer, "%%%02X", c);
            out += buffer;
        }
    }
    return out;
}

void Browser::Impl::os_drag_leave()
{
    os_drag.reset();
    if (carry && carry->from == BookmarkCarry::From::Page)
        end_carry();
    if (pages_in_engines) {
        tell_front(news::Act { news::Act::What::DragLeft });
        return;
    }
    page_drag_leave();
}

void Browser::Impl::os_drag_move(int x, int y)
{
    if (!os_drag)
        return;
    if (os_link_over_bookmarks(x, y))
        return;
    if (pages_in_engines) {
        auto const [px, py] = to_page(x, y);
        tell_front(news::DragMoved { px, py });
        return;
    }
    page_drag_move(x, y);
}

dom::Element const* Browser::Impl::droppable_field(dom::Element const& element)
{
    if (!layout::is_control(element) || !layout::is_text_kind(layout::control_kind(element)) || element.has_attribute("disabled")
        || element.has_attribute("readonly"))
        return nullptr;
    return &element;
}

void Browser::Impl::drop_into_field(Tab& tab, DragOperation const& op, std::vector<std::pair<std::string, std::string>> const& data, bool move)
{
    std::string text;
    for (auto const& [format, value] : data) {
        if (format == "text/plain") {
            text = value;
            break;
        }
    }
    if (text.empty())
        return;
    dom::Element const& field = *op.drop_field;
    std::size_t at = op.drop_index;
    if (move && op.field && op.field->is_connected()) {
        if (field_edit(tab, *op.field, "deleteByDrag", op.field_range.first, op.field_range.second, {}) && op.field == &field
            && at >= op.field_range.second)
            at -= op.field_range.second - op.field_range.first;
    } else if (move && op.dragged && op.realm && op.dragged->anchor && op.dragged->focus) {
        op.realm->set_selection(*op.dragged->anchor, op.dragged->anchor_offset, *op.dragged->focus, op.dragged->focus_offset);
        op.realm->edit("deleteByDrag");
    }
    focus_control(tab, &field, false);
    dom::forms::TextSelection drop_at;
    drop_at.start = drop_at.end = at;
    state_of(tab, field).selection = drop_at;
    std::u32string inserted = decode_utf8(text);
    if (layout::control_kind(field) != layout::ControlKind::TextArea)
        std::replace_if(inserted.begin(), inserted.end(), [](char32_t c) { return c == U'\n' || c == U'\r'; }, U' ');
    field_edit(tab, field, "insertFromDrop", at, at, std::move(inserted), true);
}

void Browser::Impl::finish_drag()
{
    DragOperation op = std::move(*drag_op);
    drag_op.reset();
    if (engine_self)
        ask_shell(asks::DragData {});
    Tab* const tab = active_tab();
    bindings::Realm* const realm = op.realm;
    if (!tab || !realm_alive(*tab, realm) || !realm->dragging())
        return;
    script_started = std::chrono::steady_clock::now();
    std::string operation = op.operation;
    if (op.current && op.current->is_connected() && operation != "none") {
        std::vector<std::pair<std::string, std::string>> const data = realm->drag_data();
        if (!realm->drag_event(*op.current, "drop", op.init, operation)) {
            // The page took the drop as its own; what it said it did stands.
            std::string const effect = realm->drag_drop_effect();
            operation = effect;
        } else if (op.external && !op.files.empty()) {
            if (op.drop_file_input && op.drop_file_input->is_connected()) {
                FilesFound found { op.files, {} };
                if (!op.drop_file_input->has_attribute("multiple") && found.files.size() > 1)
                    found.files.resize(1);
                files_chosen(op.drop_file_input, std::move(found));
            } else {
                dropped_file_to_open = op.files.front().file;
            }
        } else if (op.drop_field && op.drop_field->is_connected()) {
            drop_into_field(*tab, op, data, operation == "move" && op.from_selection);
        } else if (op.drop_host && op.drop_point && op.drop_point->first->is_connected()) {
            // Into the editor: the caret at the drop point, the text in
            // (the dragged selection out of its place first, when moved).
            focus_control(*tab, op.drop_host, false);
            realm->set_selection(*op.drop_point->first, op.drop_point->second, *op.drop_point->first, op.drop_point->second);
            realm->drop_into_editing_host(data, operation == "move" && op.from_selection, op.dragged);
        } else {
            operation = "none";
        }
    } else if (op.current && op.current->is_connected()) {
        realm->drag_event(*op.current, "dragleave", op.init);
    }
    if (dom::Element* const source = realm->drag_source(); source && source->is_connected())
        realm->drag_event(*source, "dragend", op.init, operation);
    realm->drag_finished();
    last_drop_operation = operation;
    if (std::optional<EditingFocus> const editing = editing_focus(*tab))
        edited(*tab);
    else
        ensure_fresh(*tab);
    dirty.mark();
}

void Browser::Impl::drag_left_window()
{
    if (!drag_op || drag_op->external)
        return;
    DragOperation op = std::move(*drag_op);
    drag_op.reset();
    if (engine_self)
        ask_shell(asks::DragData {});
    Tab* const tab = active_tab();
    bindings::Realm* const realm = op.realm;
    if (!tab || !realm_alive(*tab, realm) || !realm->dragging())
        return;
    script_started = std::chrono::steady_clock::now();
    if (op.current && op.current->is_connected())
        realm->drag_event(*op.current, "dragleave", op.init);
    platform::Window::DragOut out;
    out.data = realm->drag_data();
    std::string const allowed = realm->drag_effect_allowed();
    bool const editable_source = op.field != nullptr || (op.from_selection && op.dragged && op.dragged->anchor
        && realm->editing_host(*op.dragged->anchor) != nullptr);
    out.copy = allowed == "uninitialized" || allowed == "all" || allowed.starts_with("copy");
    out.move = allowed == "move" || allowed == "all" || allowed == "copyMove" || allowed == "linkMove"
        || (allowed == "uninitialized" && editable_source);
    out_drag = OutDrag { realm, op.init, op.field, op.field_range, op.dragged, op.from_selection };
    ensure_fresh(*tab);
    dirty.mark();
    if (engine_self) {
        asks::StartDragOut told;
        for (auto const& [type, data] : out.data)
            told.data.items.push_back({ type, data });
        told.copy = out.copy;
        told.move = out.move;
        ask_shell(told);
    } else {
        start_drag_out(out);
    }
}

void Browser::Impl::start_drag_out(platform::Window::DragOut const& out)
{
    if (drag_out_starter && !out.data.empty() && drag_out_starter(out)) {
        drag_out_open = true;
        return;
    }
    drag_out_ended("none");
}

void Browser::Impl::drag_out_ended(std::string const& effect)
{
    drag_out_open = false;
    if (pages_in_engines) {
        tell_front(news::DragOutEnded { effect });
        return;
    }
    drag_out_finished(effect);
}

void Browser::Impl::drag_out_finished(std::string const& effect)
{
    if (!out_drag)
        return;
    OutDrag out = std::move(*out_drag);
    out_drag.reset();
    Tab* const tab = active_tab();
    bindings::Realm* const realm = out.realm;
    if (!tab || !realm_alive(*tab, realm) || !realm->dragging())
        return;
    script_started = std::chrono::steady_clock::now();
    if (effect == "move") {
        if (out.field && out.field->is_connected()) {
            field_edit(*tab, *out.field, "deleteByDrag", out.field_range.first, out.field_range.second, {});
        } else if (out.from_selection && out.dragged && out.dragged->anchor && out.dragged->focus
            && out.dragged->anchor->is_connected() && out.dragged->focus->is_connected()) {
            realm->set_selection(*out.dragged->anchor, out.dragged->anchor_offset, *out.dragged->focus, out.dragged->focus_offset);
            realm->edit("deleteByDrag");
        }
    }
    if (dom::Element* const source = realm->drag_source(); source && source->is_connected())
        realm->drag_event(*source, "dragend", out.init, effect);
    realm->drag_finished();
    last_drop_operation = effect;
    if (std::optional<EditingFocus> const editing = editing_focus(*tab))
        edited(*tab);
    else
        ensure_fresh(*tab);
    dirty.mark();
}

void Browser::Impl::cancel_drag()
{
    DragOperation op = std::move(*drag_op);
    drag_op.reset();
    if (engine_self)
        ask_shell(asks::DragData {});
    Tab* const tab = active_tab();
    bindings::Realm* const realm = op.realm;
    if (!tab || !realm_alive(*tab, realm) || !realm->dragging())
        return;
    script_started = std::chrono::steady_clock::now();
    if (op.current && op.current->is_connected())
        realm->drag_event(*op.current, "dragleave", op.init);
    if (dom::Element* const source = realm->drag_source(); source && source->is_connected())
        realm->drag_event(*source, "dragend", op.init, "none");
    realm->drag_finished();
    ensure_fresh(*tab);
    dirty.mark();
}

bool Browser::Impl::editing_key(Tab& tab, KeyEvent const& key)
{
    std::optional<EditingFocus> const editing = editing_focus(tab);
    if (!editing || key.alt)
        return false;
    bindings::Realm& realm = *editing->realm;
    auto const run_edit = [&](std::string_view input_type, std::string const& data = {}) {
        script_started = std::chrono::steady_clock::now();
        realm.edit(input_type, data);
        edited(tab);
        return true;
    };
    if (key.ctrl && key.key == Key::Letter) {
        switch (key.letter) {
        case U'A': {
            script_started = std::chrono::steady_clock::now();
            realm.set_selection(*editing->host, 0, *editing->host, static_cast<std::uint32_t>(editing->host->children().size()));
            pull_selection(tab);
            dirty.mark();
            return true;
        }
        case U'B': return run_edit("formatBold");
        case U'I': return run_edit("formatItalic");
        case U'Z': return run_edit(key.shift ? "historyRedo" : "historyUndo");
        case U'Y': return run_edit("historyRedo");
        case U'X': {
            if (page_took_clipboard(tab, "cut"))
                return true;
            platform::ClipboardContent const content = page_selection_content(tab);
            if (content.text.empty())
                return true;
            write_clipboard_content(content);
            return run_edit("deleteByCut");
        }
        case U'V': {
            // In an engine of its own thread with nothing told (its menu's
            // Paste): the shell reads, and sends the key back with it.
            if (engine_self && engine_self->threaded && !clipboard_fresh) {
                ask_shell(asks::PasteKey { static_cast<std::uint32_t>(key.letter), static_cast<std::uint32_t>(key.produced), key.ctrl, key.shift, key.alt });
                return true;
            }
            std::optional<platform::ClipboardContent> const content = read_clipboard_content();
            clipboard_fresh = false;
            if (!content || (content->text.empty() && content->html.empty() && content->png.empty()))
                return true;
            if (page_took_clipboard(tab, "paste", &*content))
                return true;
            script_started = std::chrono::steady_clock::now();
            // Ctrl+Shift+V pastes the text alone, as in every browser.
            realm.paste_into_editing_host({ content->text, key.shift ? std::string() : content->html });
            edited(tab);
            return true;
        }
        default: return false;
        }
    }
    switch (key.key) {
    case Key::Backspace: return run_edit(key.ctrl ? "deleteWordBackward" : "deleteContentBackward");
    case Key::Delete: return run_edit(key.ctrl ? "deleteWordForward" : "deleteContentForward");
    case Key::Enter: return run_edit(key.shift ? "insertLineBreak" : "insertParagraph");
    case Key::Left:
    case Key::Right:
    case Key::Up:
    case Key::Down:
    case Key::Home:
    case Key::End: return move_in_editing_host(tab, *editing, key);
    // A letter, a digit or a space arrives as text (type_into_editing_host);
    // its key is kept from the page's own handling — link hints, scrolling.
    case Key::Space:
    case Key::Letter:
    case Key::Escape: return true;
    default: return false;
    }
}

}
