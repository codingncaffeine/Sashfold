#include "ui/BrowserImpl.h"

namespace sashfold::ui {

int Browser::Impl::max_scroll(Tab const& tab) const
{
    ChromeLayout const c = layout_chrome();
    int const page_height = static_cast<int>(tab.layout.page_height + 0.5f);
    return std::max(0, page_height - c.content.height);
}

void Browser::Impl::set_scroll(Tab& tab, int y)
{
    int const clamped = std::clamp(y, 0, max_scroll(tab));
    if (clamped == tab.scroll_y)
        return;
    tab.scroll_y = clamped;
    if (HistoryEntry* const entry = tab.current())
        entry->scroll_y = clamped;
    settle_scrolls(tab);
    // The page moved under the view: what it shows is painted from the
    // bands kept, which see for themselves any box that moved with it.
    dirty.scrolled();
    if (tab.realm)
        tab.realm->scrolled(nullptr);
}

void Browser::Impl::settle_scrolls(Tab& tab)
{
    ChromeLayout const c = layout_chrome();
    layout::apply_scroll(tab.layout.root, tab.scrolls, tab.applied);
    layout::apply_page_scroll(tab.layout, static_cast<float>(std::max(1, c.content.width)),
        static_cast<float>(std::max(1, c.content.height)),
        layout::ScrollOffset { 0, static_cast<float>(tab.scroll_y) }, tab.applied_page,
        &tab.applied);
    // A scroll that can place a box elsewhere asks for another layout.
    layout::LayoutResult::ScrollPlaced const& placed = tab.layout.scroll_placed;
    if (placed.page && tab.laid_scroll_y != tab.scroll_y)
        tab.scroll_stale = true;
    for (dom::Element const* const scroller : placed.scrollers) {
        auto const now = tab.scrolls.find(scroller);
        auto const then = tab.laid_scrolls.find(scroller);
        layout::ScrollOffset const a = now == tab.scrolls.end() ? layout::ScrollOffset {} : now->second;
        layout::ScrollOffset const b = then == tab.laid_scrolls.end() ? layout::ScrollOffset {} : then->second;
        if (a.x != b.x || a.y != b.y)
            tab.scroll_stale = true;
    }
}

bool Browser::Impl::in_scrollport(layout::Fragment const& box, float px, float py)
{
    css::ComputedStyle const& s = *box.style;
    float const left = box.x + s.border_left.width;
    float const top = box.y + s.border_top.width;
    float const right = box.x + box.width - s.border_right.width;
    float const bottom = box.y + box.height - s.border_bottom.width;
    return px >= left && px < right && py >= top && py < bottom;
}

bool Browser::Impl::reader_can_scroll(layout::Fragment const& box)
{
    if (!layout::is_scroll_container(box) || !box.element)
        return false;
    css::ComputedStyle const& s = *box.style;
    return s.overflow_x != css::Overflow::Hidden || s.overflow_y != css::Overflow::Hidden;
}

std::optional<layout::ScrollOffset> Browser::Impl::wheel_delta(
    layout::Fragment const& box, float delta, layout::ScrollOffsets const& at)
{
    layout::ScrollOffset const now = layout::scroll_of(box, &at);
    if ((delta > 0 && now.y < box.scroll_range_y) || (delta < 0 && now.y > box.scroll_least_y))
        return layout::ScrollOffset { 0, delta };
    if ((delta > 0 && now.x < box.scroll_range_x) || (delta < 0 && now.x > box.scroll_least_x))
        return layout::ScrollOffset { delta, 0 };
    return std::nullopt;
}

bool Browser::Impl::holds_push(layout::Fragment const& box)
{
    css::ScrollStyle::Overscroll const past = css::scroll_style_of(*box.style).overscroll_y;
    return past == css::ScrollStyle::Overscroll::Contain || past == css::ScrollStyle::Overscroll::None;
}

layout::Fragment const* Browser::Impl::scroller_at(
    layout::Fragment const& box, float px, float py, float delta, layout::ScrollOffsets const& at, bool& held)
{
    bool const clips = layout::is_scroll_container(box);
    if (clips && !in_scrollport(box, px, py))
        return nullptr; // what is inside it is out of sight here
    for (layout::Fragment const& child : box.children) {
        if (layout::Fragment const* const found = scroller_at(child, px, py, delta, at, held))
            return found;
        if (held)
            return nullptr;
    }
    if (!clips || !reader_can_scroll(box))
        return nullptr;
    if (wheel_delta(box, delta, at))
        return &box;
    held = holds_push(box);
    return nullptr;
}

bool Browser::Impl::scroll_box_to(Tab& tab, layout::Fragment const& box, layout::ScrollOffset want)
{
    if (!box.element)
        return false;
    want.x = std::clamp(want.x, box.scroll_least_x, box.scroll_range_x);
    want.y = std::clamp(want.y, box.scroll_least_y, box.scroll_range_y);
    layout::ScrollOffset& at = tab.scrolls[box.element];
    if (want.x == at.x && want.y == at.y)
        return false;
    at = want;
    settle_scrolls(tab);
    // A box whose contents are shown apart has moved nothing that is
    // painted but those contents, which are kept as they are and only
    // placed elsewhere: the bands' own numbers tell what little of the
    // page changed with it. Any other box's contents are in the page's
    // bands, wherever they reach.
    bool const contents_apart = std::any_of(kept_scrollers.begin(), kept_scrollers.end(),
        [&](KeptScroller const& one) { return one.apart && one.element == box.element; });
    if (contents_apart)
        dirty.covered();
    else
        dirty.mark();
    if (tab.realm)
        tab.realm->scrolled(box.element);
    return true;
}

bool Browser::Impl::scroll_box_by(Tab& tab, layout::Fragment const& box, float dx, float dy)
{
    layout::ScrollOffset const at = layout::scroll_of(box, &tab.scrolls);
    return scroll_box_to(tab, box, layout::ScrollOffset { at.x + dx, at.y + dy });
}

layout::Fragment const* Browser::Impl::keyboard_scroller(Tab const& tab) const
{
    if (!tab.scroller)
        return nullptr;
    layout::Fragment const* const box = fragment_for(tab.layout.root, tab.scroller);
    if (!box || (box->scroll_extent_x() <= 0 && box->scroll_extent_y() <= 0))
        return nullptr;
    return box;
}

layout::Fragment const* Browser::Impl::scrollport_at(layout::Fragment const& box, float px, float py)
{
    bool const clips = layout::is_scroll_container(box);
    if (clips && !in_scrollport(box, px, py))
        return nullptr;
    // (The last of them first: of two that lie over each other, that is
    // the one on top.)
    for (layout::Fragment const& child : box.children | std::views::reverse) {
        if (layout::Fragment const* const found = scrollport_at(child, px, py))
            return found;
    }
    return clips ? &box : nullptr;
}

bool Browser::Impl::scroll_chain(layout::Fragment const& box, layout::Fragment const* target,
    layout::TextRun const* run, std::vector<layout::Fragment const*>& chain)
{
    if (&box == target)
        return true;
    for (layout::TextRun const& own : box.runs) {
        if (&own == run)
            return true;
    }
    bool const clips = layout::is_scroll_container(box);
    if (clips)
        chain.push_back(&box);
    for (layout::Fragment const& child : box.children) {
        if (scroll_chain(child, target, run, chain))
            return true;
    }
    if (clips)
        chain.pop_back();
    return false;
}

void Browser::Impl::reveal_within_boxes(Tab& tab, std::vector<layout::Fragment const*> const& chain,
    std::function<Rect()> const& where)
{
    for (layout::Fragment const* box : chain) {
        css::ComputedStyle const& s = *box->style;
        Rect const target = where();
        float const port_left = box->x + s.border_left.width;
        float const port_top = box->y + s.border_top.width;
        float const port_right = box->x + box->width - s.border_right.width;
        float const port_bottom = box->y + box->height - s.border_bottom.width;
        // A target too big for the scrollport is shown from its start
        // edge: seeing its end and nothing else is no use to a reader.
        float dx = 0;
        if (static_cast<float>(target.x) < port_left
            || static_cast<float>(target.width) > port_right - port_left)
            dx = static_cast<float>(target.x) - port_left;
        else if (static_cast<float>(target.right()) > port_right)
            dx = static_cast<float>(target.right()) - port_right;
        float dy = 0;
        if (static_cast<float>(target.y) < port_top
            || static_cast<float>(target.height) > port_bottom - port_top)
            dy = static_cast<float>(target.y) - port_top;
        else if (static_cast<float>(target.bottom()) > port_bottom)
            dy = static_cast<float>(target.bottom()) - port_bottom;
        if (dx != 0 || dy != 0)
            scroll_box_by(tab, *box, dx, dy);
    }
}

std::optional<Browser::Impl::BarHit> Browser::Impl::bar_at(layout::Fragment const& box, float px, float py,
    layout::ScrollOffsets const& at)
{
    bool const clips = layout::is_scroll_container(box);
    if (clips && !in_scrollport(box, px, py))
        return std::nullopt;
    for (layout::Fragment const& child : box.children) {
        if (std::optional<BarHit> const found = bar_at(child, px, py, at))
            return found;
    }
    if (!clips || !reader_can_scroll(box))
        return std::nullopt;
    layout::ScrollOffset const offset = layout::scroll_of(box, &at);
    int const x = static_cast<int>(px);
    int const y = static_cast<int>(py);
    if (std::optional<paint::ScrollbarGeometry> const bar
        = paint::vertical_scrollbar(box, offset)) {
        if (bar->track.contains(x, y)) {
            return BarHit { &box, true, bar->thumb.contains(x, y),
                py - static_cast<float>(bar->thumb.y) };
        }
    }
    if (std::optional<paint::ScrollbarGeometry> const bar
        = paint::horizontal_scrollbar(box, offset)) {
        if (bar->track.contains(x, y)) {
            return BarHit { &box, false, bar->thumb.contains(x, y),
                px - static_cast<float>(bar->thumb.x) };
        }
    }
    return std::nullopt;
}

void Browser::Impl::drag_bar_to(Tab& tab, layout::Fragment const& box, bool vertical, float grab, float px,
    float py)
{
    layout::ScrollOffset const at = layout::scroll_of(box, &tab.scrolls);
    std::optional<paint::ScrollbarGeometry> const bar
        = vertical ? paint::vertical_scrollbar(box, at) : paint::horizontal_scrollbar(box, at);
    if (!bar)
        return;
    float const track_start
        = static_cast<float>(vertical ? bar->track.y : bar->track.x);
    float const travel = static_cast<float>(vertical ? bar->track.height - bar->thumb.height
                                                     : bar->track.width - bar->thumb.width);
    if (travel <= 0)
        return;
    float const range = vertical ? box.scroll_extent_y() : box.scroll_extent_x();
    float const least = vertical ? box.scroll_least_y : box.scroll_least_x;
    float const along = std::clamp(((vertical ? py : px) - grab - track_start) / travel, 0.0f, 1.0f);
    layout::ScrollOffset want = at;
    (vertical ? want.y : want.x) = least + along * range;
    scroll_box_to(tab, box, want);
}

void Browser::Impl::page_bar(Tab& tab, BarHit const& hit)
{
    layout::Fragment const& box = *hit.box;
    css::ComputedStyle const& s = *box.style;
    float const port = hit.vertical
        ? box.height - s.border_top.width - s.border_bottom.width
        : box.width - s.border_left.width - s.border_right.width;
    float const step = hit.grab < 0 ? -port : port;
    scroll_box_by(tab, box, hit.vertical ? 0.0f : step, hit.vertical ? step : 0.0f);
}

css::MediaContext Browser::Impl::media_context(Tab const& tab)
{
    ChromeLayout const c = layout_chrome();
    return css::MediaContext { static_cast<float>(std::max(1, c.content.width)),
        static_cast<float>(std::max(1, c.content.height)), page_scale(tab) };
}

std::string Browser::Impl::zoom_key(HistoryEntry const& entry)
{
    net::Url const& url = entry.internal && !entry.error.empty() ? entry.url : entry.final_url;
    if (!url.host.empty())
        return url.host;
    if (url.scheme == "about")
        return "about:" + url.serialize_path();
    return url.scheme + ":";
}

int Browser::Impl::zoom_percent(Tab const& tab) const
{
    HistoryEntry const* const entry = tab.current();
    if (!entry)
        return default_zoom;
    auto const found = zoom_levels.find(zoom_key(*entry));
    return found != zoom_levels.end() ? found->second : default_zoom;
}

void Browser::Impl::set_zoom(int percent)
{
    if (Tab* const tab = active_tab())
        set_zoom_of(*tab, percent);
}

void Browser::Impl::set_zoom_of(Tab& zoomed, int percent)
{
    Tab* const tab = &zoomed;
    HistoryEntry const* const entry = tab->current();
    if (!entry)
        return;
    percent = std::clamp(percent, zoom_steps[0], zoom_steps[std::size(zoom_steps) - 1]);
    if (percent == zoom_percent(*tab))
        return;
    std::string const key = zoom_key(*entry);
    if (percent == default_zoom)
        zoom_levels.erase(key);
    else
        zoom_levels[key] = percent;
    ++zoom_changes;
    if (pages_in_engines)
        ask(*tab, [](Browser&) { }); // the page in front hears of it now, the others when next asked something
    dirty.mark();
}

void Browser::Impl::step_zoom(int direction)
{
    if (engine_self) {
        ask_shell(asks::StepZoom { direction });
        return;
    }
    Tab const* const tab = active_tab();
    if (!tab)
        return;
    int const now = zoom_percent(*tab);
    if (direction == 0) {
        set_zoom(default_zoom);
    } else if (direction > 0) {
        for (int const step : zoom_steps) {
            if (step > now) {
                set_zoom(step);
                return;
            }
        }
    } else {
        for (std::size_t i = std::size(zoom_steps); i-- > 0;) {
            if (zoom_steps[i] < now) {
                set_zoom(zoom_steps[i]);
                return;
            }
        }
    }
}

std::string Browser::Impl::zoom_json() const
{
    std::string out = "{\n  \"version\": 1,\n  \"sites\": {";
    bool first = true;
    for (auto const& [key, percent] : zoom_levels) {
        out += first ? "\n" : ",\n";
        first = false;
        out += "    " + json_quoted(key) + ": " + std::to_string(percent);
    }
    out += first ? "}\n}\n" : "\n  }\n}\n";
    return out;
}

bool Browser::Impl::restore_zoom(std::string_view json)
{
    std::optional<JsonValue> const root = JsonValue::parse(json);
    JsonValue const* const sites = root && root->is_object() ? root->get("sites") : nullptr;
    if (!sites || !sites->is_object())
        return false;
    std::map<std::string, int> levels;
    for (auto const& [key, value] : sites->as_object()) {
        if (!value.is_number())
            continue;
        int const percent = static_cast<int>(std::lround(value.as_number()));
        if (percent >= zoom_steps[0] && percent <= zoom_steps[std::size(zoom_steps) - 1] && percent != default_zoom)
            levels[key] = percent;
    }
    zoom_levels = std::move(levels);
    ++zoom_changes;
    dirty.mark();
    return true;
}

void Browser::Impl::note_paint_changes(Tab& tab, css::RestyleOutcome const& outcome)
{
    // The styles that may name a background picture not had yet (refresh_page).
    if (outcome.whole || tab.backgrounds_of.size() + outcome.changed.size() > 20000) {
        tab.backgrounds_of_all = true;
        tab.backgrounds_of.clear();
    } else if (!tab.backgrounds_of_all) {
        tab.backgrounds_of.insert(tab.backgrounds_of.end(), outcome.changed.begin(), outcome.changed.end());
    }
    if (outcome.whole || tab.paint_stamps.size() > 200000) {
        tab.paint_stamps.clear();
        ++tab.paint_epoch;
        return;
    }
    for (dom::Element const* element : outcome.changed) {
        tab.paint_stamps[element] = ++tab.paint_clock;
        if (tab.plane_elements.contains(element))
            ++tab.plane_stamps;
    }
}

std::optional<css::RestyleOutcome> Browser::Impl::restyle(Tab& tab, bool for_the_viewport)
{
    if (!tab.document)
        return std::nullopt;
    text::FontManager::instance().set_page_fonts(tab.fonts);
    css::MediaContext const media = media_context(tab);
    bool const width_changed = tab.style_media.width != media.width;
    bool const height_changed = tab.style_media.height != media.height;
    bool const same_viewport = !width_changed && !height_changed
        && tab.style_media.device_scale == media.device_scale && tab.style_media.preferences == media.preferences;
    bool compiled = false;
    if (!tab.style_set || (!same_viewport && !tab.style_set->same_rules_for(media))) {
        Stopwatch const compiling(profile.sheets_ms);
        Stopwatch const compile_part(profile.style_compile_ms);
        std::optional<net::Url> const base = tab.index < tab.history.size()
            ? std::optional<net::Url>(base_of(tab, tab.history[tab.index]))
            : std::nullopt;
        tab.style_set.emplace(tab.sheets, media, base ? &*base : nullptr);
        if (net::ContentSecurityPolicy* const policy = tab.policy.get()) {
            tab.style_set->set_style_attribute_check([policy](dom::Element const&, std::string_view text) {
                return !policy->inline_refusal(net::InlineKind::StyleAttribute, {}, text);
            });
        }
        compiled = true;
    } else if (!same_viewport) {
        tab.style_set->set_viewport(media.width, media.height);
    }
    tab.style_media = media;
    // The same rules, and nothing in them measured against the side of
    // the viewport that changed: the styles are what they were.
    bool const touched = (width_changed && tab.style_set->viewport_width_lengths())
        || (height_changed && tab.style_set->viewport_height_lengths());
    if (for_the_viewport && !compiled && !tab.styles.empty() && !touched)
        return std::nullopt;
    std::optional<css::RestyleOutcome> outcome;
    {
        // Only what changed since the last restyle is computed again,
        // unless nothing bounds the change; layout stays whole.
        Stopwatch const resolving(profile.restyle_ms);
        auto const restyle_started = std::chrono::steady_clock::now();
        tab.styled_states = tab.document->state_version();
        outcome = css::update_styles(*tab.document, *tab.style_set, tab.styles, tab.style_record);
        note_paint_changes(tab, *outcome);
        profile.restyled_elements += outcome->computed;
        profile.whole_restyles += outcome->whole ? 1 : 0;
        // What the restyle changed no longer stands in the boxes kept
        // for the next layout: a box is made from more of a style than
        // what moves it (an inline box only where there is something of
        // it to paint, a run of its own for a ::first-letter's color).
        if (outcome->whole || outcome->boxes_reset)
            tab.layout_cache->clear();
        else
            tab.layout_cache->drop(outcome->changed);
        // SASHFOLD_TRACE_FRAMES: why a restyle computed the whole
        // document, when it did.
        static bool const traced = [] { char const* const asked = std::getenv("SASHFOLD_TRACE_FRAMES"); return asked && *asked && *asked != '0'; }();
        if (traced && outcome->whole)
            std::cerr << "restyle: " + trace_stamp() + "whole, " + std::to_string(outcome->computed) + " elements: " + std::string(outcome->reason) + "\n";
        else if (traced)
            std::cerr << "restyle: " + trace_stamp() + std::to_string(outcome->computed) + " elements in "
                    + std::to_string(static_cast<long>(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - restyle_started).count()))
                    + " ms (has " + std::to_string(static_cast<long>(css::has_turned_ms())) + " ms so far)\n";
    }
    ++profile.restyles;
    return outcome;
}

net::RequestOwner Browser::Impl::owner_for_frame(Tab& tab, dom::Element const& iframe)
{
    net::RequestOwner for_frame = owner_of(tab);
    NavigationSpot const spot = navigation_spot(tab, &iframe);
    for_frame.frame = static_cast<std::int64_t>(spot.frame);
    for_frame.parent_frame = spot.parent;
    for_frame.document = spot.document;
    for_frame.parent_document = spot.parent_document;
    return for_frame;
}

net::RequestOwner Browser::Impl::owner_inside_frame(Tab& tab, dom::Element const& iframe)
{
    net::RequestOwner inside = owner_for_frame(tab, iframe);
    FrameView const* const view = view_of(tab, &iframe);
    inside.sent_by_opaque = view && view->realm && view->realm->origin_text() == "null";
    return inside;
}

FrameFetcher Browser::Impl::frame_fetcher(Tab& tab, PostedForm const* posted, FrameFiles files)
{
    HistoryEntry const* const entry = tab.current();
    net::Url const page_url = entry ? entry->final_url : net::Url {};
    std::string const container = tab.container;
    auto const frame_pdfs = entry ? entry->frame_pdfs : nullptr;
    return [this, page_url, container, frame_pdfs, posted, files, owner = owner_of(tab), page = tab.document.get()](net::Url const& url,
               net::Url const& from, net::ResourceKind kind, net::RequestGuard const& guard, dom::Element const* holder) -> std::optional<FrameResponse> {
        // (Asked for a frame's document, whoever asks has said which frame.)
        std::optional<net::RequestOwnerScope> asking;
        bool const document = kind == net::ResourceKind::Subdocument || kind == net::ResourceKind::Object;
        Tab* const shown_in = !document && holder ? tab_of(page) : nullptr;
        if (shown_in)
            asking.emplace(owner_inside_frame(*shown_in, *holder));
        else if (!net::current_request_owner().known())
            asking.emplace(owner);
        // A file to save goes where the page's own would, and the page does
        // not wait for the end of it.
        bool const may_be_file = kind == net::ResourceKind::Subdocument && files != FrameFiles::Shown;
        std::string const referrer = referrer_for(&from, url);
        auto const taken = std::make_shared<loading::TakenFile>();
        std::shared_ptr<net::BodySink> const sink = !may_be_file ? nullptr
            : files == FrameFiles::Saved ? download_sink(referrer, container, taken) : std::make_shared<loading::RefusingSink>();
        net::FetchResult result = document && posted
            ? loader.submit_in_frame(url, page_url, referrer, *posted, kind, guard, container)
            : sink ? loader.load_frame(url, page_url, referrer, guard, container, sink)
                   : loader.load_subresource(url, page_url, referrer, kind, guard, container);
        if (std::uint64_t const id = taken->download(); id != 0) {
            ask_where_to_save(id);
            if (Tab* const of_page = tab_of(page); of_page && !taken->name().empty())
                of_page->status = downloading_words(taken->name());
            return std::nullopt;
        }
        // Another site's, which the window keeps for a page of its own.
        if (document && result.handed != 0) {
            FrameResponse kept;
            kept.url = url;
            kept.handed = result.handed;
            return kept;
        }
        if (!result.response || (!document && result.response->status != 200))
            return std::nullopt;
        std::string const* const type = net::find_header(result.response->headers, "content-type");
        if (document && frame_pdfs && result.response->status == 200
            && is_pdf_response(type ? *type : std::string(), result.response->body)) {
            // A PDF in a frame, an embed or an object opens in the
            // viewer there, as in every browser, the page it is in
            // allowed to ask for it. The response's framing rules still
            // stand (frame-ancestors, X-Frame-Options); its other
            // policies are the site's, not the viewer's.
            std::string const* const disposition = net::find_header(result.response->headers, "content-disposition");
            std::shared_ptr<PdfHandle> const pdf = open_pdf(std::move(result.response->body), result.response->final_url,
                download_file_name(disposition, result.response->final_url), page_url);
            frame_pdfs->push_back(pdf);
            std::string const viewer = pdf_viewer_page(*pdf);
            std::vector<net::Header> headers;
            for (net::Header const& header : result.response->headers) {
                bool const policy = ascii_ci_equals(header.name, "content-security-policy");
                if (!policy && !ascii_ci_equals(header.name, "content-security-policy-report-only")) {
                    headers.push_back(header);
                    continue;
                }
                if (!policy)
                    continue;
                // Only the frame-ancestors directive of an enforced policy.
                std::size_t start = 0;
                while (start <= header.value.size()) {
                    std::size_t const end = std::min(header.value.find(';', start), header.value.size());
                    std::string const directive = trim(header.value.substr(start, end - start));
                    if (starts_with_ci(directive, "frame-ancestors"))
                        headers.push_back(net::Header { header.name, directive });
                    start = end + 1;
                }
            }
            return FrameResponse { std::vector<std::uint8_t>(viewer.begin(), viewer.end()), "text/html; charset=utf-8",
                result.response->final_url, std::move(headers), 200 };
        }
        // One that came whole: what a form was answered with, or a small
        // archive, which the downloads look at before they take it.
        std::string const* const disposition = net::find_header(result.response->headers, "content-disposition");
        if (may_be_file && result.response->status == 200 && is_download_response(type ? *type : std::string(), disposition)) {
            if (files == FrameFiles::Saved && !downloads_directory.empty()) {
                std::string const name = download_file_name(disposition, result.response->final_url);
                std::string const words = download_words(
                    save_listed(name, result.response->body, result.response->final_url, referrer, type ? *type : std::string()),
                    result.response->body.size());
                if (Tab* const of_page = tab_of(page))
                    of_page->status = words;
            }
            return std::nullopt;
        }
        return FrameResponse { std::move(result.response->body), type ? *type : "", result.response->final_url,
            std::move(result.response->headers), result.response->status };
    };
}

void Browser::Impl::relayout(Tab& tab)
{
    if (!tab.document)
        return;
    // What changed since the last restyle without a script — the focus,
    // the pointer, a control's checkedness or value — is styled first:
    // the selectors read those states. Nothing marked costs a walk.
    if (tab.style_set && tab.document->state_version() != tab.styled_states)
        restyle(tab);
    // The page's own fonts answer this tab's families; another tab may
    // have set its own since.
    text::FontManager::instance().set_page_fonts(tab.fonts);
    ChromeLayout const c = layout_chrome();
    if (tab.laid_out_scale != page_scale(tab))
        tab.layout_cache->clear();
    // A picture that came, went or changed since the last layout: its
    // element's box, and the boxes around it, are laid out afresh.
    {
        std::vector<dom::Element const*> pictured;
        for (auto const& [element, image] : tab.images) {
            auto const had = tab.laid_pictures.find(element);
            if (had == tab.laid_pictures.end() || had->second != image.bitmap.get())
                pictured.push_back(element);
        }
        // (One whose picture went is not walked: it may be gone from the
        // document, freed, and its leaving marked the boxes around it.)
        if (pictured.size() > 256)
            tab.layout_cache->clear();
        else
            tab.layout_cache->drop(pictured);
        tab.laid_pictures.clear();
        for (auto const& [element, image] : tab.images)
            tab.laid_pictures.emplace(element, image.bitmap.get());
    }
    tab.laid_out_width = c.content.width;
    tab.laid_out_height = c.content.height;
    tab.laid_out_scale = page_scale(tab);
    tab.laid_out_preferences = css::page_preferences_changes();
    layout::EmbeddedStates const embedded = tab.realm ? bindings::embedded_states(*tab.realm) : layout::EmbeddedStates {};
    static bool const relayout_traced = [] { char const* const asked = std::getenv("SASHFOLD_TRACE_REFRESH"); return asked && *asked == '1'; }();
    auto relayout_mark = std::chrono::steady_clock::now();
    std::string relayout_line;
    auto const relayout_lap = [&](char const* what) {
        if (!relayout_traced)
            return;
        auto const now = std::chrono::steady_clock::now();
        char part[64];
        std::snprintf(part, sizeof part, " %s %.2f", what, std::chrono::duration<double, std::milli>(now - relayout_mark).count());
        relayout_line += part;
        relayout_mark = now;
    };
    relayout_lap("before");
    {
        Stopwatch const laying_out(profile.relayout_ms);
        // Where the reader has things scrolled to: what follows an
        // anchor through a scroller is placed by it.
        layout::LaidOutScrolls const scrolled { &tab.scrolls, { 0, static_cast<float>(tab.scroll_y) } };
        tab.laid_scrolls = tab.scrolls;
        tab.laid_scroll_y = tab.scroll_y;
        tab.scroll_stale = false;
        tab.layout = layout::layout_document(*tab.document, tab.styles,
            static_cast<float>(std::max(1, c.content.width)), &tab.images, &tab.controls,
            static_cast<float>(std::max(1, c.content.height)), page_scale(tab), tab.realm ? &embedded : nullptr, &tab.backgrounds,
            tab.layout_cache.get(), &scrolled, tab.panel ? &tab.content_widths : nullptr);
        // Container queries answered against the boxes the layout made:
        // the containers whose boxes changed are restyled, with what is
        // in them, and the page laid out again.
        layout::settle_containers(*tab.style_set, tab.layout, [&] {
            css::RestyleOutcome const outcome = css::update_styles(*tab.document, *tab.style_set, tab.styles, tab.style_record);
            note_paint_changes(tab, outcome);
            profile.restyled_elements += outcome.computed;
            if (outcome.whole || outcome.boxes_reset)
                tab.layout_cache->clear();
            else
                tab.layout_cache->drop(outcome.changed);
            tab.layout = layout::layout_document(*tab.document, tab.styles,
                static_cast<float>(std::max(1, c.content.width)), &tab.images, &tab.controls,
                static_cast<float>(std::max(1, c.content.height)), page_scale(tab), tab.realm ? &embedded : nullptr, &tab.backgrounds,
                tab.layout_cache.get(), &scrolled, tab.panel ? &tab.content_widths : nullptr);
        });
    }
    ++profile.relayouts;
    relayout_lap("layout");
    // The frames' documents, drawn into the layout; a frame drawn before
    // at the same size is taken as it was — but the frame whose document
    // holds the focused control is drawn again, and so is the one that
    // held it, since the caret and what was typed are in the picture.
    // Their documents set fonts of their own, so the page's are put back.
    if (HistoryEntry const* const entry = tab.current()) {
        dom::Element const* const focus_frame
            = tab.controls.focused ? frame_holding_in(tab.frames, tab.controls.focused->document()) : nullptr;
        for (dom::Element const* const container : { tab.focus_frame, focus_frame }) {
            if (container)
                mark_stale(tab.frames, container);
        }
        tab.focus_frame = focus_frame;
        {
            Stopwatch const drawing(profile.frames_ms);
            draw_frames(entry->final_url, tab.layout, frame_fetcher(tab), page_scale(tab), tab.policy.get(), &tab.frames, tab.realm.get(),
                &tab.controls);
        }
        gather_away_marks(tab);
        tab.closed_views.clear();
        text::FontManager::instance().set_page_fonts(tab.fonts);
    }
    relayout_lap("frames");
    tab.scroll_y = std::clamp(tab.scroll_y, 0, max_scroll(tab));
    // A page laid out again is at every scrollport's origin: what the
    // reader had moved is put back on, held inside whatever the new
    // shape can reach. Before the runs are gathered, so the selection
    // and find-in-page read the coordinates the content is drawn at.
    tab.applied.clear();
    tab.applied_page = {};
    settle_scrolls(tab);
    // The selection pointed into the old layout's runs — the page's, or
    // a frame's whose view was made again; one in a frame whose view
    // stands keeps its positions and its picture.
    relayout_lap("scrolls");
    tab.runs.clear();
    gather_runs(tab.layout.root, tab.runs);
    tab.media_controlled.clear();
    gather_media_controls(tab.layout.root, tab.media_controlled);
    tab.busy_bars.clear();
    gather_busy_bars(tab.layout.root, tab.busy_bars);
    tab.busy_frames.clear();
    gather_busy_frames(tab.frames, tab.busy_frames);
    put_busy_bars(tab, busy_place());
    bool keep_selection = false;
    if (tab.selection && tab.selection_frame) {
        std::shared_ptr<FrameView> const view = tab.selection_view.lock();
        keep_selection = view && view_of(tab, tab.selection_frame) == view.get();
    }
    if (!keep_selection) {
        tab.selection.reset();
        tab.selection_frame = nullptr;
        tab.selection_view.reset();
        selecting = false;
    }
    relayout_lap("runs");
    update_matches(tab);
    stop_hints(); // the labels pointed into the old layout
    relayout_lap("matches");
    if (relayout_traced)
        std::cerr << "relayout:" + relayout_line + "\n";
}

FrameView* Browser::Impl::view_in(DrawnFrames const& frames, dom::Element const* container)
{
    if (!container)
        return nullptr;
    if (auto const it = frames.find(container); it != frames.end())
        return it->second.view.get();
    for (auto const& [element, drawn] : frames) {
        if (!drawn.view)
            continue;
        if (FrameView* const found = view_in(drawn.view->frames, container))
            return found;
    }
    return nullptr;
}

std::shared_ptr<FrameView> Browser::Impl::shared_view_in(DrawnFrames const& frames, dom::Element const* container)
{
    if (!container)
        return nullptr;
    if (auto const it = frames.find(container); it != frames.end())
        return it->second.view;
    for (auto const& [element, drawn] : frames) {
        if (!drawn.view)
            continue;
        if (std::shared_ptr<FrameView> found = shared_view_in(drawn.view->frames, container))
            return found;
    }
    return nullptr;
}

dom::Element const* Browser::Impl::frame_holding_in(DrawnFrames const& frames, dom::Document const& document)
{
    for (auto const& [element, drawn] : frames) {
        if (!drawn.view)
            continue;
        if (drawn.view->document == &document)
            return element;
        if (dom::Element const* const found = frame_holding_in(drawn.view->frames, document))
            return found;
    }
    return nullptr;
}

bool Browser::Impl::mark_stale(DrawnFrames& frames, dom::Element const* container)
{
    for (auto& [element, drawn] : frames) {
        if (element == container || (drawn.view && mark_stale(drawn.view->frames, container))) {
            drawn.stale = true;
            return true;
        }
    }
    return false;
}

bindings::Realm* Browser::Impl::realm_for(Tab& tab, dom::Element const& element)
{
    if (FrameView* const view = view_of(tab, frame_holding_in(tab.frames, element.document())))
        return view->realm;
    return tab.realm.get();
}

layout::Fragment* Browser::Impl::fragment_for_mut(layout::Fragment& fragment, dom::Element const* target)
{
    if (fragment.element == target)
        return &fragment;
    for (layout::Fragment& child : fragment.children) {
        if (layout::Fragment* const found = fragment_for_mut(child, target))
            return found;
    }
    return nullptr;
}

layout::Fragment* Browser::Impl::frame_fragment_at(layout::Fragment& fragment, DrawnFrames const& frames, float px, float py)
{
    if (!reachable_within(fragment, px, py))
        return nullptr;
    for (layout::Fragment& child : fragment.children) {
        if (layout::Fragment* const hit = frame_fragment_at(child, frames, px, py))
            return hit;
    }
    if (!fragment.element || !fragment.image)
        return nullptr;
    auto const it = frames.find(fragment.element);
    if (it == frames.end() || !it->second.view)
        return nullptr;
    layout::Fragment::ImageBox const& box = *fragment.image;
    bool const inside = px >= box.x && px < box.x + box.width && py >= box.y && py < box.y + box.height;
    return inside ? &fragment : nullptr;
}

void Browser::Impl::frames_under(layout::Fragment& root, DrawnFrames& frames, float px, float py, std::vector<FrameStep>& chain)
{
    layout::Fragment* const hit = frame_fragment_at(root, frames, px, py);
    if (!hit)
        return;
    auto const it = frames.find(hit->element);
    FrameView& view = *it->second.view;
    float const x = px - hit->image->x;
    float const y = py - hit->image->y + static_cast<float>(view.scroll_y);
    chain.push_back(FrameStep { &view, hit, hit->element, &frames, x, y });
    frames_under(view.layout.root, view.frames, x, y, chain);
}

std::vector<Browser::Impl::FrameStep> Browser::Impl::frames_at(Tab& tab, float px, float py)
{
    std::vector<FrameStep> chain;
    frames_under(tab.layout.root, tab.frames, px, py, chain);
    return chain;
}

bool Browser::Impl::frames_to_in(layout::Fragment& root, DrawnFrames& frames, dom::Element const* container,
    std::vector<FrameStep>& chain)
{
    for (auto& [element, drawn] : frames) {
        if (!drawn.view)
            continue;
        layout::Fragment* const fragment = fragment_for_mut(root, element);
        if (!fragment || !fragment->image)
            continue;
        chain.push_back(FrameStep { drawn.view.get(), fragment, element, &frames, 0, 0 });
        if (element == container || frames_to_in(drawn.view->layout.root, drawn.view->frames, container, chain))
            return true;
        chain.pop_back();
    }
    return false;
}

std::vector<Browser::Impl::FrameStep> Browser::Impl::frames_to(Tab& tab, dom::Element const* container)
{
    std::vector<FrameStep> chain;
    if (container && !frames_to_in(tab.layout.root, tab.frames, container, chain))
        chain.clear();
    return chain;
}

std::pair<float, float> Browser::Impl::origin_of(std::vector<FrameStep> const& chain)
{
    float x = 0;
    float y = 0;
    for (FrameStep const& step : chain) {
        x += step.fragment->image->x;
        y += step.fragment->image->y - static_cast<float>(step.view->scroll_y);
    }
    return { x, y };
}

void Browser::Impl::repaint_frames(Tab& tab, std::vector<FrameStep> const& chain)
{
    for (std::size_t i = chain.size(); i-- > 0;) {
        FrameStep const& step = chain[i];
        std::shared_ptr<Bitmap const> picture = step.view->paint();
        if (tab.selection && tab.selection_frame == step.container) {
            Bitmap banded(step.view->width, step.view->height, Color::rgba(0, 0, 0, 0));
            banded.blit(*picture, 0, 0);
            auto const [start, end] = ordered(*tab.selection);
            paint_bands(banded, step.view->runs, start, end, theme.selection, static_cast<float>(step.view->scroll_y), true);
            picture = std::make_shared<Bitmap const>(std::move(banded));
        }
        step.fragment->image->bitmap = picture;
        if (auto const it = step.holder->find(step.container); it != step.holder->end())
            it->second.bitmap = picture;
    }
    text::FontManager::instance().set_page_fonts(tab.fonts);
    dirty.mark();
}

bool Browser::Impl::scroll_frame_to(Tab& tab, std::vector<FrameStep> const& chain, int y)
{
    if (chain.empty())
        return false;
    FrameView& view = *chain.back().view;
    int const want = std::clamp(y, 0, view.max_scroll());
    if (want == view.scroll_y)
        return false;
    view.scroll_y = want;
    view.settle_scrolls();
    repaint_frames(tab, chain);
    if (view.realm)
        view.realm->scrolled(nullptr);
    return true;
}

bool Browser::Impl::scroll_frame_by(Tab& tab, std::vector<FrameStep> const& chain, int dy)
{
    return !chain.empty() && reader_scrolls(chain.back().view->layout)
        && scroll_frame_to(tab, chain, chain.back().view->scroll_y + dy);
}

bool Browser::Impl::scroll_frame_box_by(Tab& tab, std::vector<FrameStep> const& chain, layout::Fragment const& box, float dx, float dy)
{
    if (chain.empty() || !box.element)
        return false;
    FrameView& view = *chain.back().view;
    layout::ScrollOffset const at = layout::scroll_of(box, &view.scrolls);
    layout::ScrollOffset const want { std::clamp(at.x + dx, box.scroll_least_x, box.scroll_range_x),
        std::clamp(at.y + dy, box.scroll_least_y, box.scroll_range_y) };
    if (want.x == at.x && want.y == at.y)
        return false;
    view.scrolls[box.element] = want;
    view.settle_scrolls();
    repaint_frames(tab, chain);
    if (view.realm)
        view.realm->scrolled(box.element);
    return true;
}

void Browser::Impl::navigate_document(Tab& tab, dom::Document const& document, net::Url const& url)
{
    if (FrameView* const view = view_of(tab, frame_holding_in(tab.frames, document))) {
        view->realm->navigate(url);
        return;
    }
    queue(index_of(tab), url, Mode::Push, false, std::nullopt, false, sender_of(tab, url));
}

FrameView* Browser::Impl::view_named(DrawnFrames const& frames, std::string const& name)
{
    for (auto const& [element, drawn] : frames) {
        if (!drawn.view)
            continue;
        if (std::optional<std::string> const own = drawn.view->realm->target_name(); own && *own == name)
            return drawn.view.get();
        if (FrameView* const found = view_named(drawn.view->frames, name))
            return found;
    }
    return nullptr;
}

void Browser::Impl::follow_link_to(net::Url const url, std::string const target, dom::Element const* link_frame, std::optional<std::string> referrer)
{
    Tab* const tab = active_tab();
    if (!tab)
        return;
    // The frames down to the link's own, empty for a link on the page.
    std::vector<FrameStep> const chain = frames_to(*tab, link_frame);
    if (link_frame && chain.empty())
        return; // a frame no longer drawn live
    bool const self = target.empty() || ascii_ci_equals(target, "_self");
    SentBy by = chain.empty() ? sender_of(*tab, url)
                              : SentBy { chain.back().view->realm->url().serialize(), chain.back().view->realm->origin_text() == "null",
                                    chain.back().view->realm->referrer_to(url) };
    if (referrer)
        by.referrer = std::move(referrer);
    // A javascript: link runs in the document it is for; opened in a tab
    // of its own it would have nothing to run in.
    if (chain.empty() && url.scheme == "javascript") {
        if (tab->realm && !ascii_ci_equals(target, "_blank"))
            tab->realm->navigate(url);
        dirty.mark();
        return;
    }
    if (ascii_ci_equals(target, "_blank")) {
        open_in_front(url, by);
    } else if (ascii_ci_equals(target, "_top") || (chain.empty() && (self || ascii_ci_equals(target, "_parent")))) {
        open(url, by);
    } else if (ascii_ci_equals(target, "_parent")) {
        if (chain.size() == 1)
            open(url, by);
        else
            chain[chain.size() - 2].view->realm->navigate(url);
    } else if (self) {
        chain.back().view->realm->navigate(url);
    } else if (FrameView* const named = view_named(tab->frames, target)) {
        named->realm->navigate(url);
    } else {
        open_in_front(url, by); // a name no frame goes by: a tab of its own
    }
    dirty.mark();
}

bool Browser::Impl::restyle_alone(Tab& tab)
{
    std::uint64_t const tree = tab.realm->tree_mutation_count();
    std::uint64_t const own_styles = tab.realm->style_mutation_count();
    bool const alone = tab.page_mutations != ~std::uint64_t(0) && tab.style_set && tab.page_style_mutations <= own_styles
        && tree - tab.page_mutations == own_styles - tab.page_style_mutations;
    ChromeLayout const c = layout_chrome();
    if (!alone || tab.laid_out_width != c.content.width || tab.laid_out_height != c.content.height
        || tab.laid_out_scale != page_scale(tab) || tab.laid_out_preferences != css::page_preferences_changes()) {
        static bool const traced_not = [] { char const* const asked = std::getenv("SASHFOLD_TRACE_FRAMES"); return asked && *asked && *asked != '0'; }();
        if (traced_not)
            std::cerr << "restyle alone: " + trace_stamp() + "no: " + std::to_string(tree - tab.page_mutations) + " changes, "
                    + std::to_string(own_styles - tab.page_style_mutations) + " of styles\n";
        return false;
    }
    std::optional<css::RestyleOutcome> const outcome = restyle(tab);
    tab.page_mutations = tree;
    tab.page_style_mutations = own_styles;
    bool kept = false;
    // (A box placed by an anchor goes where a transform takes that anchor.)
    if (outcome && !outcome->whole && !outcome->layout && !tab.style_set->reads_anchors()) {
        Stopwatch const laying_out(profile.relayout_ms);
        kept = layout::restyle_in_place(tab.layout, outcome->repainted, tab.styles, &tab.images);
    }
    static bool const traced = [] { char const* const asked = std::getenv("SASHFOLD_TRACE_FRAMES"); return asked && *asked && *asked != '0'; }();
    if (traced && outcome)
        std::cerr << "restyle alone: " + trace_stamp() + std::to_string(outcome->computed) + " computed, "
                + (outcome->whole ? "whole" : outcome->layout ? "boxes move (" + outcome->moved + ")" : std::to_string(outcome->repainted.size()) + " repainted")
                + (kept ? ", layout kept\n" : ", laid out\n");
    if (!kept)
        return false; // the whole way: new pictures fetched, the sheets, the layout
    ++profile.layouts_kept;
    return true;
}

int Browser::Impl::inner_scrolled_to(ShownScroller const& scroller) const
{
    int at = scroller.offset_y;
    if (!shown_scroll)
        return at;
    for (InnerWheel const& wheel : inner_wheels_sent) {
        if (wheel.key == scroller.key && wheel.step > shown_scroll->wheels_applied)
            at = std::clamp(at + wheel.delta, 0, scroller.max_y);
    }
    return at;
}

ShownScroller const* Browser::Impl::inner_scroller_at(int px, int py, int delta, bool& pages_own) const
{
    pages_own = false;
    if (!shown_scroll || delta == 0)
        return nullptr;
    int const page_y = py + wheel_target().value_or(shown_scroll->scroll_y);
    for (ShownScroller const& scroller : shown_scroll->scrollers) {
        if (!scroller.clip.value_or(scroller.port).contains(px, page_y))
            continue;
        int const at = inner_scrolled_to(scroller);
        if (std::clamp(at + delta, 0, scroller.max_y) != at)
            return &scroller;
        pages_own = scroller.holds_push || (delta > 0 && scroller.offset_x < scroller.max_x) || (delta < 0 && scroller.offset_x > 0);
        return nullptr;
    }
    return nullptr;
}

std::uint64_t Browser::Impl::note_wheel(int delta, int px, int py)
{
    // Over a box the window scrolls itself, the step is the box's: its
    // contents move at once, and the page is where it was.
    bool pages_own = false;
    ShownScroller const* const inner = px >= 0 ? inner_scroller_at(px, py, delta, pages_own) : nullptr;
    if (pages_own)
        delta = 0;
    if (inner != nullptr) {
        std::uint64_t const step = ++wheels_numbered;
        if (inner_wheels_sent.size() >= 4096)
            inner_wheels_sent.pop_front();
        inner_wheels_sent.push_back({ step, inner->key, delta });
        content_dirty = true;
        return step;
    }
    double const now = script_now();
    std::optional<double> const shown_at = smooth.running ? std::optional<double>(glide_at(now)) : std::nullopt;
    std::optional<int> const before = wheel_target();
    std::uint64_t const step = ++wheels_numbered;
    if (wheels_sent.size() >= 4096)
        wheels_sent.pop_front();
    wheels_sent.emplace_back(step, delta);
    if (std::optional<int> const after = wheel_target()) {
        double const from = shown_at ? *shown_at : static_cast<double>(before.value_or(*after));
        // (No glide where less motion is asked for: the page is there at once.)
        smooth = SmoothScroll { from, static_cast<double>(*after), now, from != static_cast<double>(*after) && !motion_reduced };
    }
    static bool const traced = [] { char const* const asked = std::getenv("SASHFOLD_TRACE_FRAMES"); return asked && *asked && *asked != '0'; }();
    if (traced)
        std::cerr << "wheel: " + trace_stamp() + "step " + std::to_string(step) + " by " + std::to_string(delta)
                + (shown_scroll ? " picture at " + std::to_string(shown_scroll->scroll_y) + " took " + std::to_string(shown_scroll->wheels_applied)
                                : std::string(" no picture to scroll"))
                + (smooth.running ? " gliding " + std::to_string(static_cast<int>(smooth.from)) + " to " + std::to_string(static_cast<int>(smooth.to)) : std::string()) + "\n";
    content_dirty = true;
    return step;
}

bool Browser::Impl::may_scroll_ahead(int px, int py) const
{
    if (!shown_scroll)
        return true;
    if (shown_scroll->wheel_everywhere || py >= shown_scroll->page_foot)
        return false;
    int const page_y = py + scrolled_to().value_or(shown_scroll->scroll_y);
    for (Rect const& region : shown_scroll->wheel_regions) {
        if (region.contains(px, page_y))
            return false;
    }
    return true;
}

std::optional<int> Browser::Impl::wheel_target() const
{
    if (!shown_scroll || shown_scroll->bands.empty() || shown_scroll->view_alone)
        return std::nullopt;
    long long moved = 0;
    for (auto const& [step, delta] : wheels_sent) {
        if (step > shown_scroll->wheels_applied)
            moved += delta;
    }
    return static_cast<int>(std::clamp<long long>(shown_scroll->scroll_y + moved, 0, shown_scroll->max_scroll));
}

double Browser::Impl::glide_at(double now) const
{
    double const t = std::clamp((now - smooth.started_ms) / smooth_scroll_ms, 0.0, 1.0);
    double const eased = 1 - (1 - t) * (1 - t) * (1 - t);
    return smooth.from + (smooth.to - smooth.from) * eased;
}

bool Browser::Impl::advance_glide()
{
    if (!smooth.running)
        return false;
    content_dirty = true;
    if (script_now() - smooth.started_ms >= smooth_scroll_ms)
        smooth.running = false;
    return true;
}

std::optional<int> Browser::Impl::scrolled_to() const
{
    // (A page with a frame that is a page of its own is shown as it was
    // painted: the frame's place does not move by the window's hand.)
    if (Tab const* const front = active_tab(); front && !front->frame_places.empty())
        return std::nullopt;
    if (!shown_scroll || shown_scroll->bands.empty() || shown_scroll->view_alone || (shown_patches && !shown_patches->empty()))
        return std::nullopt;
    double const now = script_now();
    std::optional<int> at;
    if (smooth.running && now - smooth.started_ms < smooth_scroll_ms)
        at = static_cast<int>(std::lround(glide_at(now)));
    else if (!wheels_sent.empty())
        at = wheel_target();
    if (!at || *at == shown_scroll->scroll_y)
        return std::nullopt;
    return at;
}

void Browser::Impl::load_unseen_sheets(Tab& tab)
{
    if (!tab.document || !tab.realm || tab.unseen_mutations == tab.realm->tree_mutation_count())
        return;
    tab.unseen_mutations = tab.realm->tree_mutation_count();
    std::vector<dom::Node const*> ahead { tab.document.get() };
    while (!ahead.empty()) {
        dom::Node const* const node = ahead.back();
        ahead.pop_back();
        if (node->is_element()) {
            auto const& element = static_cast<dom::Element const&>(*node);
            dom::Attr const* const rel = element.is_html("link") ? element.find_attribute("rel") : nullptr;
            if (rel && element.find_attribute("href") && ascii_lowercase(rel->value).find("stylesheet") != std::string::npos) {
                ensure_fresh(tab);
                return;
            }
        }
        for (dom::Node const* const child : node->children())
            ahead.push_back(child);
    }
}

void Browser::Impl::ensure_fresh(Tab& tab)
{
    if (!tab.document)
        return;
    if (tab.realm && tab.page_mutations != tab.realm->tree_mutation_count()) {
        if (!restyle_alone(tab))
            refresh_page(tab); // styles and layout both, for the viewport as it is
        dirty.covered();
        return;
    }
    if (tab.scroll_stale) {
        relayout(tab);
        dirty.covered();
        return;
    }
    // Laid out for another viewport — the window has changed size or
    // scale since, or the find bar or the developer tools took room.
    ChromeLayout const c = layout_chrome();
    if (tab.laid_out_width != c.content.width || tab.laid_out_height != c.content.height
        || tab.laid_out_scale != page_scale(tab) || tab.laid_out_preferences != css::page_preferences_changes()) {
        // (Or other preferences of the reader's: dark pages, less
        // motion, the size text begins at.)
        // Another scale — the reader zoomed, the window went to another
        // display: the page stays where it was read, so what was
        // scrolled by so many device px is scrolled by as many more or
        // fewer as the page has grown or shrunk.
        float const was_scale = tab.laid_out_scale;
        float const grown = was_scale > 0 ? page_scale(tab) / was_scale : 1.0f;
        if (grown != 1.0f) {
            tab.scroll_y = static_cast<int>(std::lround(static_cast<float>(tab.scroll_y) * grown));
            for (auto& [element, offset] : tab.scrolls) {
                offset.x *= grown;
                offset.y *= grown;
            }
        }
        restyle(tab, true);
        relayout(tab);
        if (grown != 1.0f)
            set_scroll(tab, tab.scroll_y); // held to what the page now has
        // The page hears of it: innerWidth, resize, its media queries.
        if (tab.realm) {
            css::MediaContext const media = media_context(tab);
            tab.realm->viewport_changed(static_cast<float>(to_css_px(tab, media.width)), static_cast<float>(to_css_px(tab, media.height)),
                page_scale(tab));
            if (tab.heard_preferences != css::page_preferences_changes()) {
                tab.heard_preferences = css::page_preferences_changes();
                tab.realm->preferences_changed();
            }
        }
        if (&tab == active_tab())
            refresh_hover();
        dirty.mark();
    }
}

bool Browser::Impl::holds_anywhere(dom::Node const& root, dom::Element const* wanted)
{
    if (&root == wanted)
        return true;
    if (root.is_element()) {
        if (dom::ShadowRoot const* const shadow = static_cast<dom::Element const&>(root).shadow_root(); shadow && holds_anywhere(*shadow, wanted))
            return true;
    }
    for (dom::Node const* child : root.children()) {
        if (holds_anywhere(*child, wanted))
            return true;
    }
    return false;
}

bool Browser::Impl::frames_hold_anywhere(DrawnFrames const& frames, dom::Element const* wanted)
{
    for (auto const& [element, drawn] : frames) {
        if (drawn.view && drawn.view->document
            && (holds_anywhere(*drawn.view->document, wanted) || frames_hold_anywhere(drawn.view->frames, wanted)))
            return true;
    }
    return false;
}

void Browser::Impl::serve_accessibility()
{
    if (!PageAccessibility::wanted()) {
        for (Tab& tab : tabs)
            tab.accessibility.reset();
        return;
    }
    std::function<void()> wake;
    if (engine_self && engine_self->threaded) {
        wake = [engine = engine_self] {
            {
                std::lock_guard<std::mutex> const lock(engine->mutex);
                engine->poked = true;
            }
            engine->wake.notify_one();
        };
    } else {
        wake = [] { platform::wake_accessibility_window(); };
    }
    Tab const* const shown = shown_tab();
    std::vector<std::pair<std::size_t, AccessibilityAction>> actions;
    for (std::size_t i = 0; i < tabs.size(); ++i) {
        Tab& tab = tabs[i];
        if (!tab.document || (tab.realm && tab.page_mutations != tab.realm->tree_mutation_count()))
            continue;
        if (!tab.accessibility)
            tab.accessibility = std::make_unique<PageAccessibility>();
        PageAccessibility::Turn turn;
        turn.document = tab.document.get();
        turn.styles = &tab.styles;
        turn.root = &tab.layout.root;
        turn.controls = &tab.controls;
        turn.frames = &tab.frames;
        // The fragments are in page coordinates, with the boxes' own
        // scrolling and what is fixed or sticks moved for the page's
        // (settle_scrolls): the boxes are read again when it moves, and
        // the view says the page's scroll, which the painter takes off.
        turn.layout_generation = profile.relayouts * 1000003u + profile.restyles * 7919u + static_cast<std::uint64_t>(tab.scroll_y);
        turn.view.scroll_y = static_cast<float>(tab.scroll_y);
        HistoryEntry const* const entry = tab.current();
        bool const loading = tab.navigating.has_value()
            || std::any_of(pending.begin(), pending.end(), [i](Pending const& load) { return load.tab == i; });
        turn.view.shown = &tab == shown;
        turn.view.loading = loading;
        turn.view.url = entry ? entry->final_url.serialize() : std::string();
        turn.view.title = entry ? entry->title : std::string();
        if (entry && !entry->content_type.empty())
            turn.view.mime_type = entry->content_type.substr(0, entry->content_type.find(';'));
        turn.loaded = !loading;
        turn.page = engine_self ? engine_self->number : 0;
        std::vector<AccessibilityAction> asked;
        AccessibilitySink sink;
        sink.into = &asked;
        tab.accessibility->turn(turn, &sink, wake);
        for (AccessibilityAction& action : asked)
            actions.emplace_back(i, std::move(action));
    }
    // An action may open or close tabs: each is done only where its
    // element is still in the page of the tab at that place.
    for (auto& [index, action] : actions) {
        if (index >= tabs.size() || !tabs[index].document
            || !(holds_anywhere(*tabs[index].document, action.element) || frames_hold_anywhere(tabs[index].frames, action.element)))
            continue;
        do_accessibility_action(tabs[index], action);
    }
    // What came of them is for the tools to hear of: the page's next turn,
    // which nothing else may ask for.
    if (!actions.empty())
        wake();
}

void Browser::Impl::do_accessibility_action(Tab& tab, AccessibilityAction const& action)
{
    dom::Element& element = *action.element;
    using Kind = AccessibilityAction::Kind;
    switch (action.kind) {
    case Kind::Focus:
        focus_by_keyboard(tab, element);
        break;
    case Kind::Click:
        if (layout::is_control(element)) {
            layout::ControlKind const kind = layout::control_kind(element);
            if (kind == layout::ControlKind::File || kind == layout::ControlKind::Color || kind == layout::ControlKind::Date) {
                show_picker(tab, element);
                break;
            }
            if (layout::is_text_kind(kind)) {
                focus_by_keyboard(tab, element);
                break;
            }
        }
        // A link followed, a button pressed, a summary toggled: as Enter
        // on it, its click and then what it does.
        {
            KeyEvent enter;
            enter.key = Key::Enter;
            keyboard_activate(tab, element, enter);
        }
        break;
    case Kind::SetValue:
        if (layout::is_control(element) && layout::is_text_kind(layout::control_kind(element))) {
            // Typed over what is there: beforeinput, the value, input;
            // then committed, as leaving the field commits it: change.
            focus_control(tab, &element, true);
            std::size_t const length = field_text(tab, element).size();
            field_edit(tab, element, "insertReplacementText", 0, length, decode_utf8(action.value));
            commit_text_change(tab);
        } else if (layout::is_control(element) && layout::control_kind(element) == layout::ControlKind::Select) {
            for (dom::Element const* const option : dom::forms::select_options(element)) {
                if (dom::forms::option_value(*option) == action.value) {
                    choose_in_select(tab, element, { option });
                    break;
                }
            }
        } else if (layout::is_control(element)) {
            set_by_reader(tab, element, action.value, true);
        }
        break;
    case Kind::ScrollIntoView:
        // Its box (page coordinates) brought into the content area when
        // any of it is outside, its top at the area's top.
        if (layout::Fragment const* const box = fragment_for(tab.layout.root, &element)) {
            ChromeLayout const c = layout_chrome();
            float const top = box->y - static_cast<float>(tab.scroll_y);
            if (top < 0 || top + box->height > static_cast<float>(c.content.height))
                set_scroll(tab, static_cast<int>(box->y));
        }
        break;
    case Kind::SetSelection:
        if (layout::is_control(element) && layout::is_text_kind(layout::control_kind(element))) {
            std::size_t const length = field_text(tab, element).size();
            dom::forms::TextSelection selection;
            selection.start = std::min<std::size_t>(action.start, length);
            selection.end = std::clamp<std::size_t>(action.end, selection.start, length);
            selection.direction = dom::forms::TextSelection::Direction::Forward;
            focus_control(tab, &element, true);
            state_of(tab, element).selection = selection;
            relayout(tab);
            dirty.mark();
        }
        break;
    }
}

}
