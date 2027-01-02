#include "ui/BrowserImpl.h"

#include "core/Timeline.h"

namespace sashfold::ui {

std::unique_ptr<bindings::Realm> Browser::Impl::make_realm(Tab& tab, net::Url const& url, bool media_document)
{
    dom::Document* const document = tab.document.get();
    net::Url const page_url = url;
    std::string const container = tab.container;
    bindings::HostHooks hooks;
    hooks.media_document = media_document;
    hooks.policy = tab.policy.get();
    if (tab.policy)
        hooks.cross_origin_isolated = net::cross_origin_isolated(tab.policy->opener_policy(), tab.policy->embedder_policy(), tab.policy->document_url());
    tab.document_id = tab.coming_document.empty() ? new_document_id() : std::exchange(tab.coming_document, std::string());
    tab.requests = tab.coming_requests ? std::exchange(tab.coming_requests, nullptr) : new_requests();
    net::RequestOwner const asks = owner_of(tab);
    // What a worker asks for: a shared one goes on without its page.
    net::RequestOwner worker_asks = asks;
    worker_asks.stop.reset();
    hooks.fetch_script = [this, page_url, container, asks, document](net::Url const& target, net::RequestGuard const& guard) -> std::optional<bindings::FetchedScript> {
        net::RequestOwnerScope const asking(with_asking_frame(asks, document));
        net::FetchResult result = loader.load_subresource(target, page_url, referrer_for(&page_url, target),
            net::ResourceKind::Script, guard, container);
        if (!result.response || result.response->status != 200)
            return std::nullopt;
        std::string const* const type = net::find_header(result.response->headers, "content-type");
        return bindings::FetchedScript(std::string(result.response->body.begin(), result.response->body.end()), type ? *type : std::string());
    };
    hooks.preflights = true;
    hooks.fetch_resource = [this, page_url, container, asks, document](net::Url const& target, net::ResourceRequest const& request,
                               net::RequestGuard const& guard) {
        net::RequestOwnerScope const asking(with_asking_frame(asks, document));
        return loader.load_resource(target, page_url, referrer_for(&page_url, target), request, guard, container);
    };
    hooks.prefetch_script = [this, page_url, container, asks, document](net::Url const& target) {
        net::RequestOwnerScope const asking(with_asking_frame(asks, document));
        loader.prefetch(target, page_url, referrer_for(&page_url, target), net::ResourceKind::Script, container);
    };
    hooks.open_websocket = [this, page_url, container, asks, document](net::WebSocket::Request request, net::WebSocket::Events events,
                               net::RequestGuard const& guard, std::string& refused) {
        net::RequestOwnerScope const asking(with_asking_frame(asks, document));
        return loader.open_websocket(std::move(request), std::move(events), page_url, guard, refused, container);
    };
    // A worker of the page's, on a thread of its own: the loader alone,
    // which is safe there and kept by them — nothing of the tab.
    hooks.worker_threads = worker_threads;
    hooks.storage_partition = container;
    hooks.worker_fetch = [loader = loader_kept, page_url, container, asks = worker_asks](net::Url const& target, net::ResourceRequest const& request,
                             net::RequestGuard const& guard) {
        net::RequestOwnerScope const asking(asks);
        return loader->load_resource(target, page_url, referrer_for(&page_url, target), request, guard, container);
    };
    hooks.worker_websocket = [loader = loader_kept, page_url, container, asks = worker_asks](net::WebSocket::Request request, net::WebSocket::Events events,
                                 net::RequestGuard const& guard, std::string& refused) {
        net::RequestOwnerScope const asking(asks);
        return loader->open_websocket(std::move(request), std::move(events), page_url, guard, refused, container);
    };
    // A media element's file, in parts on the loader's threads (the
    // loader outlives every page; the element's own token says whether
    // what comes back still has a taker).
    hooks.fetch_in_background = [this, page_url, container, asks, document](net::Url const& target, net::ResourceRequest const& request,
                                    net::RequestGuard const& guard, std::function<void(net::FetchResult const&)> done) {
        net::RequestOwnerScope const asking(with_asking_frame(asks, document));
        return loader.load_resource_in_background(target, page_url, referrer_for(&page_url, target), request, guard, container,
            std::move(done));
    };
    hooks.local_storage = [this, container](std::string const& origin) { return engine_self ? area_copy(origin) : storage_area(container, origin); };
    hooks.session_storage = [areas = tab.session_storage](std::string const& origin) { return &(*areas)[origin]; };
    hooks.indexed_db = [this, container](std::string const& origin) { return databases_for(container, origin); };
    hooks.file_storage = [this, container](std::string const& origin) { return file_storage(container, origin); };
    hooks.now = [this] { return script_now(); };
    if (HistoryEntry* const shown = tab.current(); shown && shown->navigation_started > 0) {
        hooks.time_origin = shown->navigation_started;
        shown->navigation_started = 0;
    }
    hooks.should_stop = [this] {
        if (engine_self) {
            // (At once in an engine that has been told to end.)
            // (But for the moment its page has to hear that it goes.)
            if (engine_self->stopping.load(std::memory_order_relaxed))
                return std::chrono::steady_clock::now() >= leaving_until;
            // A page on a thread of its own holds nobody up, so its
            // script is not cut short for running long, as it is in no
            // browser: it runs until it ends or the reader takes the
            // tab elsewhere.
            if (engine_self->threaded)
                return engine_self->interrupt.load(std::memory_order_relaxed);
        }
        // A page that shares its thread with the window, or with a
        // run that has to end (a script, a render): ten seconds.
        return std::chrono::steady_clock::now() - script_started > std::chrono::seconds(10);
    };
    hooks.js_heap_limit = js_heap_limit;
    // A page on a thread of its own has its videos shown by a compositor
    // on another (ui/PageCompositor.h): their pictures do not wait for
    // the page's scripts.
    hooks.video_layers = engine_self != nullptr && engine_self->threaded && video_layers;
    hooks.open_video = video_opener;
    if (engine_self && engine_self->away) {
        hooks.open_audio = [away = engine_self->away](platform::AudioFormat const& format, std::string& error) { return away->open_audio(format, error); };
    }
    // A page over its heap's ceiling: the reader is told where the
    // shell says things, and the words stay until something else is said.
    hooks.out_of_memory = [this, document] {
        if (Tab* const owner = tab_of(document)) {
            owner->status = "This page ran out of memory: its scripts were stopped";
            dirty.mark();
        }
    };
    // The page gave itself another address without loading anything
    // (history.pushState, replaceState): the entry in front takes it, or
    // a new one does and what was ahead of it goes — and the address
    // field follows, so what the reader copies is where they are.
    hooks.traverse_history = [this, document](int delta) {
        Tab* const owner = tab_of(document);
        if (!owner || owner->side || owner->document.get() != document)
            return;
        ask_of_shell(asks::GoInHistory { delta });
    };
    if (Tab* const owner = tab_of(document); owner && owner->current())
        hooks.session_history = session_of(*owner);
    hooks.history_changed = [this, document](net::Url const& now_at, bindings::HistoryChange change, int step) {
        Tab* const owner = tab_of(document);
        HistoryEntry* const entry = owner ? owner->current() : nullptr;
        if (!entry)
            return;
        using enum bindings::HistoryChange;
        net::Url const before = entry->final_url;
        if (change == StepsDropped) {
            // A frame is gone, and the entries only it had made.
            std::vector<int> const left = owner->session ? owner->session->steps() : std::vector<int> {};
            std::vector<HistoryEntry> kept;
            for (HistoryEntry& one : owner->history) {
                if (std::binary_search(left.begin(), left.end(), one.step))
                    kept.push_back(std::move(one));
            }
            if (kept.empty())
                return; // (There is always the page's own.)
            owner->history = std::move(kept);
            owner->index = 0;
            for (std::size_t i = 0; i < owner->history.size(); ++i) {
                if (owner->history[i].step <= step)
                    owner->index = i;
            }
        } else if (change == Pushed || change == FramePushed) {
            entry->scroll_y = owner->scroll_y;
            HistoryEntry next = *entry;
            next.url = now_at;
            next.final_url = now_at;
            next.pushed = next.pushed || change == Pushed;
            next.step = step;
            owner->history.resize(owner->index + 1);
            owner->history.push_back(std::move(next));
            owner->index = owner->history.size() - 1;
            if (change == Pushed)
                note_visit(*owner); // another address is another visit
        } else if (change == Replaced) {
            entry->url = now_at;
            entry->final_url = now_at;
        }
        if (change == Pushed || change == Replaced)
            address_changed(*owner, before, now_at, false);
        if (owner == active_tab())
            sync_address();
        dirty.mark();
    };
    // An element of a frame's document is measured in that document,
    // from the frame's own viewport: a frame's hooks are the page's.
    hooks.layout_box = [this, document](dom::Element const& element) -> std::optional<bindings::LayoutBox> {
        Tab* const owner = tab_of(document);
        if (!owner)
            return std::nullopt;
        ensure_fresh(*owner);
        FrameView const* const view = view_of(*owner, frame_holding_in(owner->frames, element.document()));
        std::optional<bindings::LayoutBox> box = bindings::find_element_box(
            view ? view->layout.root : owner->layout.root, element, view ? view->styles : owner->styles);
        if (box && page_scale(*owner) != 1) {
            box->x = static_cast<float>(to_css_px(*owner, box->x));
            box->y = static_cast<float>(to_css_px(*owner, box->y));
            box->width = static_cast<float>(to_css_px(*owner, box->width));
            box->height = static_cast<float>(to_css_px(*owner, box->height));
            for (float* const edge : { &box->padding_top, &box->padding_right, &box->padding_bottom, &box->padding_left })
                *edge = static_cast<float>(to_css_px(*owner, *edge));
            if (box->seen) {
                for (float& part : *box->seen)
                    part = static_cast<float>(to_css_px(*owner, part));
            }
        }
        return box;
    };
    hooks.layout_boxes = [this, document](std::vector<dom::Element const*> const& elements)
        -> std::unordered_map<dom::Element const*, bindings::LayoutBox> {
        Tab* const owner = tab_of(document);
        if (!owner)
            return {};
        ensure_fresh(*owner);
        FrameView const* const view = view_of(*owner, frame_holding_in(owner->frames, *document));
        std::unordered_map<dom::Element const*, bindings::LayoutBox> boxes = bindings::find_element_boxes(
            view ? view->layout.root : owner->layout.root, elements, view ? view->styles : owner->styles);
        if (page_scale(*owner) != 1) {
            for (auto& [element, box] : boxes) {
                box.x = static_cast<float>(to_css_px(*owner, box.x));
                box.y = static_cast<float>(to_css_px(*owner, box.y));
                box.width = static_cast<float>(to_css_px(*owner, box.width));
                box.height = static_cast<float>(to_css_px(*owner, box.height));
                for (float* const edge : { &box.padding_top, &box.padding_right, &box.padding_bottom, &box.padding_left })
                    *edge = static_cast<float>(to_css_px(*owner, *edge));
                if (box.seen) {
                    for (float& part : *box.seen)
                        part = static_cast<float>(to_css_px(*owner, part));
                }
            }
        }
        return boxes;
    };
    hooks.text_boxes = [this, document](dom::Node const& text, std::uint32_t from, std::uint32_t to) -> std::vector<bindings::LayoutBox> {
        Tab* const owner = tab_of(document);
        if (!owner)
            return {};
        ensure_fresh(*owner);
        FrameView const* const view = view_of(*owner, frame_holding_in(owner->frames, text.document()));
        std::vector<bindings::LayoutBox> boxes = bindings::find_text_boxes(view ? view->layout.root : owner->layout.root, text, from, to);
        if (page_scale(*owner) != 1) {
            for (bindings::LayoutBox& box : boxes) {
                box.x = static_cast<float>(to_css_px(*owner, box.x));
                box.y = static_cast<float>(to_css_px(*owner, box.y));
                box.width = static_cast<float>(to_css_px(*owner, box.width));
                box.height = static_cast<float>(to_css_px(*owner, box.height));
                if (box.seen) {
                    for (float& part : *box.seen)
                        part = static_cast<float>(to_css_px(*owner, part));
                }
            }
        }
        return boxes;
    };
    hooks.computed_style = [this, document](dom::Element const& element) -> css::ComputedStyle const* {
        Tab* const owner = tab_of(document);
        if (!owner)
            return nullptr;
        ensure_fresh(*owner);
        FrameView const* const view = view_of(*owner, frame_holding_in(owner->frames, element.document()));
        css::StyleMap const& styles = view ? view->styles : owner->styles;
        auto const it = styles.find(&element);
        return it == styles.end() ? nullptr : &it->second;
    };
    hooks.computed_pseudo_style = [this, document](dom::Element const& element, std::string_view pseudo) -> std::optional<css::ComputedStyle> {
        Tab* const owner = tab_of(document);
        if (!owner)
            return std::nullopt;
        ensure_fresh(*owner);
        FrameView const* const view = view_of(*owner, frame_holding_in(owner->frames, element.document()));
        css::StyleSet const* const set = view ? view->style_set.get() : (owner->style_set ? &*owner->style_set : nullptr);
        if (!set)
            return std::nullopt;
        return css::resolve_pseudo_style(element, *set, view ? view->styles : owner->styles, pseudo);
    };
    hooks.layout_pseudo_box = [this, document](dom::Element const& element, std::string_view pseudo) -> std::optional<bindings::LayoutBox> {
        Tab* const owner = tab_of(document);
        if (!owner)
            return std::nullopt;
        ensure_fresh(*owner);
        FrameView const* const view = view_of(*owner, frame_holding_in(owner->frames, element.document()));
        std::optional<bindings::LayoutBox> box = bindings::find_generated_box(
            view ? view->layout.root : owner->layout.root, element, view ? view->styles : owner->styles, pseudo);
        if (box && page_scale(*owner) != 1) {
            box->x = static_cast<float>(to_css_px(*owner, box->x));
            box->y = static_cast<float>(to_css_px(*owner, box->y));
            box->width = static_cast<float>(to_css_px(*owner, box->width));
            box->height = static_cast<float>(to_css_px(*owner, box->height));
        }
        return box;
    };
    // elementFromPoint: the point on the document's own viewport — the page's,
    // or a frame's inside its cell — scrolled, in device px, through the
    // same lookup a click takes.
    hooks.element_from_point = [this, document](float x, float y) -> dom::Element const* {
        Tab* const owner = tab_of(document);
        if (!owner)
            return nullptr;
        ensure_fresh(*owner);
        float const per = page_scale(*owner);
        float const px = static_cast<float>(x) * per;
        FrameView const* const view = view_of(*owner, frame_holding_in(owner->frames, *document));
        if (view)
            return target_at(view->layout.root, px, static_cast<float>(y) * per + static_cast<float>(view->scroll_y), view->styles);
        return target_at(owner->layout.root, px, static_cast<float>(y) * per + static_cast<float>(owner->scroll_y), owner->styles);
    };
    hooks.caret_from_point = [this, document](float x, float y) -> std::optional<std::pair<dom::Node*, std::uint32_t>> {
        Tab* const owner = tab_of(document);
        if (!owner)
            return std::nullopt;
        ensure_fresh(*owner);
        float const per = page_scale(*owner);
        FrameView const* const view = view_of(*owner, frame_holding_in(owner->frames, *document));
        return bindings::find_caret(view ? view->layout.root : owner->layout.root, x * per,
            y * per + static_cast<float>(view ? view->scroll_y : owner->scroll_y));
    };
    hooks.navigate = [this, document, page_url](net::Url const& target, std::shared_ptr<net::PostedForm const> const& post,
                         bindings::NavigationManner const& how) {
        if (Tab* const owner = tab_of(document)) {
            // Sent on before it had loaded, with nothing of the reader's
            // in it, a page leaves no entry behind it to go back to
            // (HTML §7.2.4, Location-object navigate).
            bool const sent_on = owner->document.get() == document && owner->realm && !owner->realm->completely_loaded();
            bool const acted = std::chrono::steady_clock::now() < activation_until;
            owner->sent_on_by_script = !how.form && !how.reload && (sent_on || (how.script && how.in_place));
            HistoryEntry const* const shown = owner->current();
            owner->sent_as = how.form ? "form_submit" : how.reload ? "reload" : "";
            queue(index_of(*owner), target, how.in_place || (sent_on && !acted && !post) ? Mode::Replace : Mode::Push, false, posted_to(target, post), false,
                // (A page of the shell's own is nobody else: sender_of.)
                shown && shown->internal ? SentBy {} : SentBy { page_url.serialize(), owner->realm && owner->realm->origin_text() == "null", how.referrer });
        }
    };
    // A move to a fragment of the page's own document, which the page has
    // made already: a history entry of its own, the address, the scroll.
    hooks.navigated_to_fragment = [this, document](net::Url const& target, bool in_place) {
        Tab* const owner = tab_of(document);
        if (!owner || owner->document.get() != document)
            return;
        HistoryEntry const* const current = owner->current();
        if (!current)
            return;
        net::Url const before = current->final_url;
        HistoryEntry copy = *current;
        copy.url = target;
        copy.final_url = target;
        copy.scroll_y = 0;
        if (owner->session)
            copy.step = owner->session->step();
        if (in_place) {
            owner->history[owner->index] = std::move(copy);
        } else {
            owner->history.resize(owner->index + 1);
            owner->history.push_back(std::move(copy));
            owner->index = owner->history.size() - 1;
        }
        note_visit(*owner); // another address is another visit
        address_changed(*owner, before, target, true);
        if (target.fragment)
            scroll_to_fragment(*owner, *target.fragment);
        if (owner == active_tab())
            sync_address();
        dirty.mark();
    };
    // A window the page opens: a new tab in the page's container, with
    // no history behind it, only while
    // the reader's last click or key is fresh — opened on the next tick,
    // never in the middle of the script asking.
    hooks.open_window = [this, document](net::Url const& target, std::string const& referrer, std::shared_ptr<bindings::OpenerLink> link,
                            std::shared_ptr<net::PostedForm const> const& post) {
        if (Tab* const owner = tab_of(document)) {
            // This tab's later documents are the opener's side too.
            if (link)
                owner->opened_links.push_back(link);
            SentBy by = sender_of(*owner);
            by.referrer = referrer;
            pending_windows.push_back(PendingWindow { owner->container, target, index_of(*owner), true, std::move(link), posted_to(target, post), std::move(by) });
        }
    };
    hooks.dialog = [this, document, url](bindings::HostHooks::DialogKind kind, std::string const& message, std::string const& text) {
        Tab* const owner = tab_of(document);
        return owner ? ask_reader(*owner, url, kind, message, text) : bindings::HostHooks::DialogAnswer {};
    };
    hooks.opener = tab.opener_link;
    // A page that is in a frame of another page's: the window that holds the
    // frame, the documents it is inside, and the tab's site.
    if (tab.framed) {
        link_up_embedder(tab);
        hooks.embedder = tab.embedder_link;
        hooks.embedder_top = tab.embedder_top_link;
        hooks.embedder_origins = tab.framed->inside;
        hooks.embedder_site = tab.framed->within;
    }
    if (HistoryEntry const* const shown = tab.current(); shown && !shown->internal)
        hooks.referrer = shown->referrer;
    hooks.opened = tab.opened_links;
    if (HistoryEntry const* const shown = tab.current())
        hooks.tied_windows_kept_out = kind_of(shown->url) == PageKind::Own && !ext::is_extension_scheme(shown->url.scheme);
    // window.close() of a window a script opened, and focus(): the tab
    // is closed (on the next tick: never under the script asking) or
    // brought to the front, by the shell that keeps the tabs.
    hooks.closes_itself = tab.panel;
    hooks.close_window = [this, document] {
        if (engine_self) {
            ask_shell(asks::Plain { asks::Plain::What::CloseTab });
            return;
        }
        pending_closes.push_back(document);
    };
    hooks.focus_window = [this, document] {
        if (engine_self) {
            ask_shell(asks::Plain { asks::Plain::What::SelectTab });
            return;
        }
        if (Tab const* const owner = tab_of(document))
            select_tab(index_of(*owner));
    };
    // What the reader does to the page, its realm knows. An extension's
    // page hears of its button too, which is the shell's.
    hooks.user_activation = [this, own = ext::is_extension_scheme(url.scheme), made = std::chrono::steady_clock::now()] {
        return own && std::chrono::steady_clock::now() < activation_until && activation_until - activation_lasts >= made;
    };
    hooks.activated_before = is_web_scheme(url.scheme) && tab.activated_origin == url.serialize_origin();
    // What the reader has said the page's site may do (ui/SiteRules.h),
    // asked as it is needed: an answer given while the page is open holds.
    hooks.site_permission = [this, origin = is_web_scheme(url.scheme) ? url.serialize_origin() : std::string()](std::string_view permission) {
        if (origin.empty())
            return 0;
        std::optional<bool> const may = site_may(permission, origin);
        return !may ? 0 : *may ? 1 : -1;
    };
    // The cameras and microphones: who may use them is asked of the reader,
    // and a sign on the tab says while they are in use. A private tab's
    // site has names for them that end with the page.
    hooks.capture = capture_asking ? capture_asking->devices_for(is_web_scheme(url.scheme) ? url.serialize_origin() : std::string()) : capture_devices;
    if (is_web_scheme(url.scheme)) {
        bool const kept = !is_private(container);
        hooks.ask_capture = [this, document, site = url.serialize_origin(), kept](bindings::CaptureAsk const& ask, std::function<void(std::optional<bool>)> done) {
            ask_about_capture(document, { site, ask, std::move(done), kept });
        };
        if (kept) {
            hooks.capture_salt = [this](std::string_view origin) { return capture_secret_of(origin); };
        }
    }
    tab.recording = {};
    hooks.capture_changed = [this, document](bindings::CaptureUse const& use) {
        if (Tab* const owner = tab_of(document)) {
            owner->recording = use;
            dirty.mark();
        }
    };
    hooks.write_clipboard = [this](bindings::ClipboardItems const& items) {
        write_clipboard_content(platform::ClipboardContent { items.text, items.html, items.png });
    };
    hooks.copy_selection = [this, document](bool cut) {
        Tab* const owner = tab_of(document);
        if (!owner || owner != active_tab())
            return false;
        // What the script selected a moment ago is what is copied.
        pull_selection(*owner);
        std::uint64_t const before = clipboard_writes;
        if (cut && tab_with_focused_control())
            cut_in_control();
        else
            copy_selection();
        return clipboard_writes != before;
    };
    // An extension's own page: its scripts get the extension API, with
    // the extension's words and the host's answers behind it, and the
    // page a place on the extensions' bus for as long as it is there.
    // What it is is fixed when the page is made.
    tab.extension_member.reset();
    tab.injections.clear();
    tab.content_worlds.clear();
    tab.scripted.clear();
    tab.extension_stops.clear();
    tab.frame_numbers.clear();
    tab.frame_of_document.clear();
    tab.frames_seen.clear();
    tab.frame_members.clear();
    tab.frames_on_their_way.clear();
    tab.frames_failed.clear();
    tab.document_failed = false;
    tab.document_told = false;
    tab.frames_numbered = 0;
    tab.content_url = page_url;
    hooks.before_scripts = [this, document] {
        if (Tab* const owner = tab_of(document)) {
            navigation_arrived(*owner);
            run_content_scripts(*owner, ext::RunAt::DocumentStart);
        }
        if (Tab* const owner = tab_of(document))
            run_waiting_injections(*owner, true);
    };
    hooks.content_loaded = [this, document] {
        if (Tab* const owner = tab_of(document))
            run_content_scripts(*owner, ext::RunAt::DocumentEnd);
        // (Which may have taken the page away.)
        if (Tab* const owner = tab_of(document))
            navigation_read(*owner);
    };
    // The same for each of the page's frames, whose documents are
    // chosen scripts by their own addresses; a frame's scripts go with
    // its document.
    hooks.frame_point = [this, document](bindings::Realm& inner, dom::Element const& holder, bindings::FramePoint point) {
        Tab* const owner = tab_of(document);
        if (!owner)
            return;
        if (point == bindings::FramePoint::Gone) {
            for (auto const& [number, seen] : std::map<std::uint64_t, Tab::FrameSeen>(owner->frames_seen)) {
                if (seen.document == &inner.document())
                    injections_leave_frame(*owner, number, seen.document_id);
            }
            std::erase_if(owner->content_worlds, [&inner](Tab::ContentWorld const& one) { return one.frame == &inner; });
            owner->frame_of_document.erase(&inner.document());
            owner->frame_members.erase(&inner.document());
            std::erase_if(owner->frames_seen, [&inner](auto const& seen) { return seen.second.document == &inner.document(); });
            return;
        }
        owner->frame_of_document[&inner.document()] = frame_number(*owner, holder);
        {
            auto const above = owner->frame_of_document.find(&holder.document());
            owner->frames_seen[frame_number(*owner, holder)] = Tab::FrameSeen { inner.url().serialize(),
                above == owner->frame_of_document.end() ? 0 : above->second, &inner.document(),
                point == bindings::FramePoint::Start ? new_document_id() : owner->frames_seen[frame_number(*owner, holder)].document_id,
                point == bindings::FramePoint::Start ? owner->frames_failed.erase(frame_number(*owner, holder)) != 0
                                                     : owner->frames_seen[frame_number(*owner, holder)].failed,
                &inner, &holder,
                point == bindings::FramePoint::Start ? new_requests() : owner->frames_seen[frame_number(*owner, holder)].requests };
        }
        Tab::FrameSeen const seen = owner->frames_seen[frame_number(*owner, holder)];
        // An extension that follows navigation hears of a frame's
        // document as it hears of the tab's own: that it is on its way
        // and there, before the extension's scripts in it run and send
        // word from a frame it would not know; and then that it has loaded.
        if (point == bindings::FramePoint::Start) {
            if (auto const own = owner->frame_members.find(&inner.document()); own != owner->frame_members.end()) {
                extensions->bus().name_document(own->second->id, seen.document_id, inner.origin_text());
                if (own->second->away)
                    own->second->away->extension_named(own->second->id, seen.document_id, inner.origin_text());
                owner->content_worlds.push_back({ "a frame of its own", own->second, &inner, &inner });
                owner->frame_members.erase(own);
            }
            if (owner->frames_on_their_way.erase(frame_number(*owner, holder)) == 0)
                tell_navigation_begins(*owner, &holder, inner.url());
            if (seen.failed)
                tell_navigation_failed(*owner, inner.url(), navigation_spot(*owner, &holder), "did not load");
            else
                tell_navigation_arrived(*owner, "onCommitted", inner.url(), navigation_spot(*owner, &holder), "auto_subframe", {});
            run_content_scripts(*owner, ext::RunAt::DocumentStart, &inner, &holder);
        } else if (point == bindings::FramePoint::Read) {
            run_content_scripts(*owner, ext::RunAt::DocumentEnd, &inner, &holder);
            if (!seen.failed)
                tell_document_there(*owner, "onDOMContentLoaded", inner.url(), navigation_spot(*owner, &holder));
        } else {
            run_content_scripts(*owner, ext::RunAt::DocumentIdle, &inner, &holder);
            if (!seen.failed)
                tell_document_there(*owner, "onCompleted", inner.url(), navigation_spot(*owner, &holder));
        }
    };
    // The new-tab page of the shell's own making changes in place: what
    // is chosen on it is asked here, and answered with its parts.
    if (HistoryEntry const* const shown = tab.current(); is_about_newtab(page_url) && shown && shown->internal && is_about_newtab(shown->url)) {
        hooks.own_page_request = [this, document](std::string_view query) {
            Tab* const owner = tab_of(document);
            return owner ? new_tab_answer(*owner, query) : std::string("{}");
        };
    }
    tab.extension_member = dress_extension_page(tab, hooks, page_url, page_url);
    hooks.dress_frame = [this, document](bindings::HostHooks& frame_hooks, net::Url const& frame_url, net::Url const& origin,
                            dom::Element const& holder, dom::Document const& inner) {
        Tab* const owner = tab_of(document);
        if (!owner || !ext::is_extension_scheme(origin.scheme))
            return;
        if (std::shared_ptr<ExtensionMember> member = dress_extension_page(*owner, frame_hooks, frame_url, origin, &holder))
            owner->frame_members[&inner] = std::move(member);
    };
    // Notifications: the site is the document's, fixed when it was made.
    std::string const site = notification_site(page_url);
    hooks.notification_permission = [this, site] { return notification_state(site); };
    hooks.ask_notification_permission = [this, document, site] { ask_about_notifications(document, site); };
    hooks.show_notification = [this, document, site](bindings::NotificationRequest const& request) {
        return show_notice(document, site, request);
    };
    hooks.close_notification = [this, document](std::uint64_t id) { close_notice(document, id); };
    // Web Authentication: the ceremony runs on the requests of the shell
    // that keeps the chrome, its sheet over this tab; the page's realm
    // ending cancels it through the second hook. A document has the
    // reader's focus while its tab is the one in front of the window
    // that has the keyboard.
    if (engine_self && engine_self->away) {
        hooks.security_key_ceremony = [away = engine_self->away](bindings::HostHooks::SecurityKeyAsk const& ask, auth::Request const& request,
                                          std::function<void(auth::Outcome)> done) { return away->start_key(ask, request, std::move(done)); };
        hooks.cancel_security_key_ceremony = [away = engine_self->away](std::uint64_t id, bool by_page) { away->cancel_key(id, by_page); };
    } else {
        std::shared_ptr<SecurityKeyRequests> const keys = engine_self ? engine_self->shell->security_keys : security_keys;
        void const* const owner = engine_self ? static_cast<void const*>(engine_self) : static_cast<void const*>(document);
        hooks.security_key_ceremony = [keys, owner](bindings::HostHooks::SecurityKeyAsk const& ask, auth::Request const& request,
                                          std::function<void(auth::Outcome)> done) { return keys->start(owner, ask, request, std::move(done)); };
        hooks.cancel_security_key_ceremony = [keys](std::uint64_t id, bool by_page) { keys->cancel(id, by_page); };
    }
    hooks.document_focused = [this, document] { return window_active && page_shown && tab_of(document) == active_tab(); };
    // Whether the page can be seen, which its scripts are told: a tab
    // behind another cannot, nor one of a window that is out of sight.
    // (An extension's pages, which are in no tab, always say they can.)
    hooks.document_visible = [this, document] {
        Tab const* const owner = tab_of(document);
        // (A page in a frame is seen when the tab it is in is: it is told.)
        return !owner || (owner->side && !owner->framed) || owner->panel || owner->offscreen || (window_visible && page_shown && owner == active_tab());
    };
    // A page's element going full screen: only the page in front, and
    // only its own document (a frame is refused before it asks). The
    // page gets the whole window — the chrome is put away — and the
    // window asks for the whole screen; leaving brings both back.
    hooks.request_fullscreen = [this, document](bool enter) {
        Tab const* const owner = tab_of(document);
        if (!owner || owner != shown_tab())
            return false;
        bool turned = false;
        if (enter) {
            fullscreen_document = document;
            turned = true;
        } else if (fullscreen_document == document) {
            fullscreen_document = nullptr;
            turned = true;
        }
        if (turned) {
            // A page on a thread of its own tells the shell now, not when
            // its turn ends: the page's own answer to the change may hold
            // that turn for a while, and the window should not wait on it.
            if (engine_self && engine_self->away) {
                engine_self->away->fullscreen(enter);
            } else if (engine_self && engine_self->threaded) {
                {
                    std::lock_guard<std::mutex> const lock(engine_self->mutex);
                    engine_self->fullscreen_now = enter;
                }
                if (engine_self->wake_shell)
                    engine_self->wake_shell();
            } else {
                window_request = enter ? Browser::WindowRequest::EnterFullscreen : Browser::WindowRequest::ExitFullscreen;
            }
        }
        dirty.mark();
        return true;
    };
    hooks.scroll_to = [this, document](dom::Document const& from, int, int y) {
        Tab* const owner = tab_of(document);
        if (!owner)
            return;
        ensure_fresh(*owner);
        if (dom::Element const* const frame_container = frame_holding_in(owner->frames, from)) {
            scroll_frame_to(*owner, frames_to(*owner, frame_container), to_device_px(*owner, y));
            return;
        }
        set_scroll(*owner, to_device_px(*owner, y));
    };
    // The boxes that scroll, as a script reads and moves them: the page's
    // own; a frame's are read but not yet moved from here.
    hooks.follows_page = [this, document](dom::Element const& element) -> std::pair<bool, bool> {
        Tab* const owner = tab_of(document);
        if (!owner)
            return { false, false };
        ensure_fresh(*owner);
        FrameView const* const view = view_of(*owner, frame_holding_in(owner->frames, element.document()));
        return layout::follows_page(view ? view->layout.root : owner->layout.root, element);
    };
    hooks.element_scroll = [this, document](dom::Element const& element) -> std::optional<bindings::ElementScroll> {
        Tab* const owner = tab_of(document);
        if (!owner)
            return std::nullopt;
        ensure_fresh(*owner);
        FrameView const* const view = view_of(*owner, frame_holding_in(owner->frames, element.document()));
        layout::Fragment const* const box = bindings::find_element_fragment(view ? view->layout.root : owner->layout.root, element);
        if (box == nullptr)
            return std::nullopt;
        bindings::ElementScroll at = bindings::scroll_of_box(*box, view ? &view->scrolls : &owner->scrolls);
        at.x = static_cast<float>(to_css_px(*owner, at.x));
        at.y = static_cast<float>(to_css_px(*owner, at.y));
        at.range_x = static_cast<float>(to_css_px(*owner, at.range_x));
        at.range_y = static_cast<float>(to_css_px(*owner, at.range_y));
        at.least_x = static_cast<float>(to_css_px(*owner, at.least_x));
        at.least_y = static_cast<float>(to_css_px(*owner, at.least_y));
        at.clipped_x = static_cast<float>(to_css_px(*owner, at.clipped_x));
        at.clipped_y = static_cast<float>(to_css_px(*owner, at.clipped_y));
        return at;
    };
    hooks.scroll_element = [this, document](dom::Element const& element, float x, float y) {
        Tab* const owner = tab_of(document);
        if (!owner)
            return;
        ensure_fresh(*owner);
        if (dom::Element const* const frame_container = frame_holding_in(owner->frames, element.document())) {
            std::vector<FrameStep> const chain = frames_to(*owner, frame_container);
            layout::Fragment const* const inside = chain.empty() ? nullptr : bindings::find_element_fragment(chain.back().view->layout.root, element);
            if (inside && layout::is_scroll_container(*inside)) {
                layout::ScrollOffset const at = layout::scroll_of(*inside, &chain.back().view->scrolls);
                scroll_frame_box_by(*owner, chain, *inside, static_cast<float>(to_device_px(*owner, static_cast<double>(x))) - at.x,
                    static_cast<float>(to_device_px(*owner, static_cast<double>(y))) - at.y);
            }
            return;
        }
        if (&element.document() != owner->document.get())
            return;
        if (layout::Fragment const* const box = bindings::find_element_fragment(owner->layout.root, element))
            scroll_box_to(*owner, *box, layout::ScrollOffset { static_cast<float>(to_device_px(*owner, static_cast<double>(x))), static_cast<float>(to_device_px(*owner, static_cast<double>(y))) });
    };
    hooks.snap_container = [this, document](dom::Document const& from, dom::Element const* scroller) -> std::optional<layout::SnapContainer> {
        Tab* const owner = tab_of(document);
        if (!owner)
            return std::nullopt;
        ensure_fresh(*owner);
        FrameView const* const view = view_of(*owner, frame_holding_in(owner->frames, from));
        if (!view && &from != owner->document.get())
            return std::nullopt;
        ChromeLayout const c = layout_chrome();
        std::optional<layout::SnapContainer> found = view
            ? layout::snap_container(view->layout, scroller, static_cast<float>(view->width), static_cast<float>(view->height),
                  layout::ScrollOffset { 0, static_cast<float>(view->scroll_y) }, view->scrolls)
            : layout::snap_container(owner->layout, scroller, static_cast<float>(c.content.width), static_cast<float>(c.content.height),
                  layout::ScrollOffset { 0, static_cast<float>(owner->scroll_y) }, owner->scrolls);
        return found ? std::optional(layout::divided(std::move(*found), page_scale(*owner))) : std::nullopt;
    };
    hooks.snapping_scrollers = [this, document](dom::Document const& from) -> std::vector<dom::Element const*> {
        Tab* const owner = tab_of(document);
        if (!owner)
            return {};
        ensure_fresh(*owner);
        FrameView const* const view = view_of(*owner, frame_holding_in(owner->frames, from));
        if (!view && &from != owner->document.get())
            return {};
        return layout::snapping_scrollers(view ? view->layout : owner->layout);
    };
    hooks.scroll_position = [this, document](dom::Document const& from) -> std::pair<int, int> {
        Tab* const owner = tab_of(document);
        if (!owner)
            return { 0, 0 };
        if (FrameView const* const view = view_of(*owner, frame_holding_in(owner->frames, from)))
            return { 0, static_cast<int>(std::lround(to_css_px(*owner, static_cast<float>(view->scroll_y)))) };
        return { 0, static_cast<int>(std::lround(to_css_px(*owner, static_cast<float>(owner->scroll_y)))) };
    };
    hooks.cookie_get = [this, container](net::Url const& asker, net::Url const* first_party) { return document_cookies(container, asker, first_party); };
    hooks.cookie_set = [this, container](net::Url const& asker, net::Url const* first_party, std::string_view line) {
        set_document_cookie(container, asker, first_party, line);
    };
    hooks.control_value = [this, document](dom::Element const& element) -> std::optional<std::string> {
        Tab* const owner = tab_of(document);
        if (!owner)
            return std::nullopt;
        auto const it = owner->controls.states.find(&element);
        if (it == owner->controls.states.end())
            return std::nullopt;
        return it->second.value;
    };
    hooks.set_control_value = [this, document](dom::Element const& element, std::optional<std::string> value) {
        if (Tab* const owner = tab_of(document)) {
            // A value set by script: the reader's history of edits is
            // let go, as every engine lets it go (the selection is the
            // realm's to move).
            layout::ControlState& state = state_of(*owner, element);
            state.value = std::move(value);
            state.date.reset();
            state.undo.clear();
            state.redo.clear();
            state.coalescing.clear();
        }
    };
    hooks.control_files = [this, document](dom::Element const& element)
        -> std::optional<std::pair<std::vector<dom::forms::ChosenFile>, std::uint64_t>> {
        Tab* const owner = tab_of(document);
        if (!owner)
            return std::nullopt;
        auto const it = owner->controls.states.find(&element);
        if (it == owner->controls.states.end())
            return std::pair<std::vector<dom::forms::ChosenFile>, std::uint64_t> {};
        return std::pair { it->second.files, it->second.files_version };
    };
    hooks.set_control_files = [this, document](dom::Element const& element, std::vector<dom::forms::ChosenFile> files) {
        if (Tab* const owner = tab_of(document)) {
            layout::ControlState& state = state_of(*owner, element);
            state.files = std::move(files);
            ++state.files_version;
            restyle_control(element);
            relayout(*owner);
            dirty.mark();
        }
    };
    hooks.show_picker = [this, document](dom::Element& element) {
        if (Tab* const owner = tab_of(document))
            show_picker(*owner, element);
    };
    hooks.follow_link = [this, document](dom::Element const& link, net::Url const& leads_to, std::string const& target, bool ctrl, bool shift) {
        if (Tab* const owner = tab_of(document); owner && owner->realm) {
            dom::Element const* const holder = frame_holding_in(owner->frames, link.document());
            FrameView const* const view = view_of(*owner, holder);
            bindings::Realm const& whose = view && view->realm ? *view->realm : *owner->realm;
            clicked_link = ClickedLink { leads_to, target, holder, ctrl, shift, whose.referrer_to(leads_to, &link) };
        }
    };
    hooks.download_link = [this, document](net::Url const& leads_to, std::string const& name, std::optional<bindings::HostHooks::MadeHere> const& made) {
        if (Tab* const owner = tab_of(document))
            download_named(*owner, leads_to, name, made);
    };
    hooks.report_validity = [this, document](dom::Element const& element) {
        if (Tab* const owner = tab_of(document))
            tell_problem(*owner, element);
    };
    hooks.control_selection = [this, document](dom::Element const& element) -> std::optional<dom::forms::TextSelection> {
        Tab* const owner = tab_of(document);
        if (!owner)
            return std::nullopt;
        auto const it = owner->controls.states.find(&element);
        if (it == owner->controls.states.end())
            return std::nullopt;
        return it->second.selection;
    };
    hooks.set_control_selection = [this, document](dom::Element const& element, dom::forms::TextSelection const& selection) {
        if (Tab* const owner = tab_of(document)) {
            layout::ControlState& state = state_of(*owner, element);
            state.selection = selection;
            state.coalescing.clear();
            state.goal_x.reset();
        }
    };
    hooks.control_checked = [this, document](dom::Element const& element) -> std::optional<bool> {
        Tab* const owner = tab_of(document);
        if (!owner)
            return std::nullopt;
        auto const it = owner->controls.states.find(&element);
        if (it == owner->controls.states.end())
            return std::nullopt;
        return it->second.checked;
    };
    hooks.set_control_checked = [this, document](dom::Element const& element, std::optional<bool> checked) {
        if (Tab* const owner = tab_of(document))
            state_of(*owner, element).checked = checked;
    };
    hooks.focus = [this, document](dom::Element const* element) {
        if (Tab* const owner = tab_of(document)) {
            // element.focus(): the selection the control had stays
            // (Blink's restore-on-focus), the caret at the start of one
            // nothing has selected in. What the reader typed in the
            // control the script takes the focus from is committed.
            if (owner->controls.edited && owner->controls.edited != element)
                commit_text_change(*owner);
            // blur() and the focus fixup leave Tab to go on from where
            // the focus was, as both engines do.
            if (element)
                owner->focus_start = nullptr;
            else if (owner->controls.focused && owner->controls.focused->is_connected())
                owner->focus_start = owner->controls.focused;
            owner->controls.focused = element;
        }
    };
    hooks.focused = [this, document]() -> dom::Element const* {
        Tab* const owner = tab_of(document);
        return owner ? owner->controls.focused : nullptr;
    };
    hooks.documents_closing = [this, document](dom::Element const& closing_frame, std::vector<dom::Document const*> const& closing_documents) {
        if (Tab* const owner = tab_of(document))
            forget_documents(*owner, closing_frame, closing_documents);
    };
    hooks.image_size = [this, document](dom::Element const& element) -> std::optional<std::pair<int, int>> {
        Tab* const owner = tab_of(document);
        if (!owner)
            return std::nullopt;
        auto const it = owner->images.find(&element);
        if (it == owner->images.end() || !it->second.bitmap)
            return std::nullopt;
        // The picture's density is per device px; naturalWidth is CSS px.
        float const density = (it->second.density > 0 ? it->second.density : 1.0f) * page_scale(*owner);
        return std::pair<int, int> { static_cast<int>(std::lround(static_cast<float>(it->second.bitmap->width()) / density)),
            static_cast<int>(std::lround(static_cast<float>(it->second.bitmap->height()) / density)) };
    };
    hooks.pictures_awaited = [this, document] {
        Tab* const owner = tab_of(document);
        return owner && pictures_awaited(*owner);
    };
    hooks.image_state = [this, document](dom::Element const& element) -> bindings::ImageState {
        Tab* const owner = tab_of(document);
        return owner ? image_state(*owner, element) : bindings::ImageState::None;
    };
    // A canvas's text is shaped in the page's own fonts, whichever tab
    // the process laid out last.
    hooks.with_fonts = [this, document](std::function<void()> const& use) {
        Tab* const owner = tab_of(document);
        if (!owner) {
            use();
            return;
        }
        std::vector<text::FontManager::PageFace> const before = text::FontManager::instance().page_faces();
        text::FontManager::instance().set_page_fonts(owner->fonts);
        use();
        text::FontManager::instance().restore_page_faces(before);
    };
    // The decoded picture the page shows, for a canvas that draws it:
    // the one the tab fetched, not a second fetch, with where its bytes
    // came from after its redirects. A source the network did not give
    // (a data: URL) is its own origin; one fetched but not noted is
    // left unknown, which the canvas counts as another origin's.
    hooks.image_picture = [this, document](dom::Element const& element) -> bindings::HostPicture {
        bindings::HostPicture picture;
        Tab* const owner = tab_of(document);
        if (!owner || image_state(*owner, element) != bindings::ImageState::Available)
            return picture;
        auto const it = owner->images.find(&element);
        if (it == owner->images.end())
            return picture;
        picture.bitmap = it->second.bitmap;
        std::optional<net::Url> const base = image_base(*owner);
        std::string const source = base ? image_source_key(*owner, element, *base) : std::string();
        if (auto const noted = owner->picture_origins->find(source); noted != owner->picture_origins->end()) {
            picture.from = noted->second.from;
            picture.allow_origin = noted->second.allow_origin;
            picture.allow_credentials = noted->second.allow_credentials;
        } else if (std::optional<net::Url> const named = net::parse_url(source);
                   named && named->scheme != "http" && named->scheme != "https") {
            picture.from = *named;
        }
        return picture;
    };
    hooks.image_decodes = [](std::vector<std::uint8_t> const& bytes) { return decode_image_bytes(bytes).has_value(); };
    hooks.console = [this, document](std::string_view level, std::string_view message) {
        std::string const line = std::string(level) + ": " + std::string(message);
        if (Tab* const owner = tab_of(document)) {
            owner->log(line);
            if (devtools_open)
                dirty.mark();
            if (timeline_on() && (owner->side || !owner->content_worlds.empty() || level == "error"))
                timeline((owner->side ? "side tab " : "tab ") + std::to_string(tab_id(*owner)), "console " + timeline_text(line));
        }
        if (level == "error")
            std::fprintf(stderr, "[page] %s\n", line.c_str());
        // (With SASHFOLD_EXT_TRACE set, everything an extension's
        // background or popup says: they have no console to open.)
        else if (static bool const traced = std::getenv("SASHFOLD_EXT_TRACE") != nullptr; traced && tab_of(document) && tab_of(document)->side)
            std::fprintf(stderr, "[extension] %s\n", line.c_str());
    };
    css::MediaContext const media = media_context(tab);
    hooks.viewport_width = static_cast<float>(to_css_px(tab, media.width));
    hooks.viewport_height = static_cast<float>(to_css_px(tab, media.height));
    hooks.device_scale = page_scale(tab);
    hooks.user_agent = std::string(net::user_agent());
    // A frame's document gets a realm of its own, fetched through the tab
    // that shows the page, by the framing rules its frames are drawn by.
    hooks.frame_document = [this, document](dom::Element const& iframe, net::Url const& base,
                               net::ContentSecurityPolicy* policy, std::vector<bindings::FrameAncestor> const& ancestors,
                               std::optional<net::Url> const& target) -> std::optional<bindings::FrameDocument> {
        Tab* const owner = tab_of(document);
        if (!owner)
            return std::nullopt;
        net::RequestOwner for_frame = owner_for_frame(*owner, iframe);
        for_frame.sent_by_opaque = !ancestors.empty() && ancestors.back().opaque;
        net::RequestOwnerScope const asking(std::move(for_frame));
        FrameFiles const files = bindings::frame_may_download(iframe, ancestors) ? FrameFiles::Saved : FrameFiles::Refused;
        // Where frames of other sites are pages of their own, the window may
        // keep this one's document. (Not yet one that is sandboxed: its page
        // would have to be. Nor one inside a frame of the page's own: that
        // frame is painted as a picture, with no place to leave open.)
        std::optional<loading::FrameMayGo> may_go;
        if (frames_apart() && engine_self && engine_self->site && iframe.is_html("iframe") && !iframe.find_attribute("sandbox")
            && ancestors.size() == 1 && !ancestors.front().opaque)
            may_go.emplace();
        return frame_followed(*owner, iframe, base, target,
            [&] { return frame_document_for(iframe, base, policy, ancestors, target, frame_fetcher(*owner, nullptr, files)); });
    };
    hooks.frame_went = [this, document](dom::Element const& holder, std::uint64_t handed, std::vector<bindings::FrameAncestor> const& ancestors,
                           std::shared_ptr<bindings::OpenerLink> link) {
        if (Tab* const owner = tab_of(document))
            frame_went(*owner, holder, handed, ancestors, std::move(link));
    };
    hooks.posted_frame_document = [this, document](dom::Element const& iframe, net::Url const& base,
                                      net::ContentSecurityPolicy* policy, std::vector<bindings::FrameAncestor> const& ancestors,
                                      net::Url const& target, net::PostedForm const& form) -> std::optional<bindings::FrameDocument> {
        Tab* const owner = tab_of(document);
        if (!owner)
            return std::nullopt;
        net::RequestOwner for_frame = owner_for_frame(*owner, iframe);
        for_frame.sent_by_opaque = !ancestors.empty() && ancestors.back().opaque;
        net::RequestOwnerScope const asking(std::move(for_frame));
        FrameFiles const files = bindings::frame_may_download(iframe, ancestors) ? FrameFiles::Saved : FrameFiles::Refused;
        bool const to_the_web = is_web_scheme(target.scheme) || ext::is_extension_scheme(target.scheme);
        return frame_followed(*owner, iframe, base, target,
            [&] { return frame_document_for(iframe, base, policy, ancestors, target, frame_fetcher(*owner, to_the_web ? &form : nullptr, files)); });
    };
    auto realm = std::make_unique<bindings::Realm>(*document, url, std::move(hooks));
    realm->trace_if_asked();
    // What other threads hand this page (a media file's parts, a
    // worker's words) wakes its loop through the worker threads' wake.
    // Without them, a page on a thread of its own is woken by poking
    // its engine: a message from a window it opened comes that way.
    if (worker_threads != nullptr) {
        realm->set_wake_loop([threads = worker_threads] { threads->wake(); });
    } else if (!engine_weak.expired()) {
        realm->set_wake_loop([weak = engine_weak] {
            if (std::shared_ptr<Engine> const engine = weak.lock()) {
                {
                    std::lock_guard<std::mutex> const lock(engine->mutex);
                    engine->poked = true;
                }
                engine->wake.notify_one();
            }
        });
    }
    // The scripts asked for ahead of this document are parsed for this
    // page's heap; one an earlier page holds already (a load that began
    // no navigation of the network's) gives way to a fresh one.
    if (!tab.scripts_ahead || !realm->interpreter().set_script_preparer(tab.scripts_ahead)) {
        tab.scripts_ahead = std::make_shared<js::ScriptPreparer>();
        realm->interpreter().set_script_preparer(tab.scripts_ahead);
    }
    // SASHFOLD_PRELUDE=<file.js>: a script run in each page's realm before
    // the page's own, as a DevTools client adds one to every new document:
    // the instrument that puts the same marks on the same clock here and
    // in another browser.
    if (std::string const& source = prelude(); !source.empty())
        realm->run(source, "sashfold-prelude");
    return realm;
}

std::string const& Browser::Impl::prelude()
{
    static std::string const source = [] {
        char const* const path = std::getenv("SASHFOLD_PRELUDE");
        std::ifstream file;
        if (path != nullptr && path[0] != '\0')
            file.open(path, std::ios::binary);
        return file.is_open() ? std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>()) : std::string();
    }();
    return source;
}

void Browser::Impl::refresh_page(Tab& tab)
{
    HistoryEntry* const entry = tab.current();
    if (!entry || !tab.document)
        return;
    // The page's stylesheets come through the loader with the page as
    // first party and the usual referrer policy; a sheet that fails to
    // load is simply absent.
    net::Url const& page_url = entry->final_url;
    net::ContentSecurityPolicy* const policy = tab.policy.get();
    auto const fetch_kind = [&](net::ResourceKind kind) {
        return [&, kind](net::Url const& url, std::string_view nonce) -> std::optional<css::FetchedSheet> {
            std::string const key = url.serialize();
            std::string const failure_key = (kind == net::ResourceKind::Font ? "font " : "sheet ") + key;
            if (tab.sheet_failures.contains(failure_key))
                return std::nullopt;
            net::RequestGuard const guard = policy ? policy->guard(kind, std::string(nonce)) : net::RequestGuard {};
            net::RequestOwnerScope const asking(owner_of(tab));
            net::FetchResult result
                = loader.load_subresource(url, page_url, referrer_for(&page_url, url), kind, guard, tab.container);
            if (!result.response || result.response->status != 200) {
                tab.sheet_failures.insert(failure_key);
                return std::nullopt;
            }
            std::string const* header = net::find_header(result.response->headers, "content-type");
            if (kind != net::ResourceKind::Stylesheet)
                return css::FetchedSheet { std::move(result.response->body), header ? *header : "" };
            // A sheet's bytes are decoded into text once: a page's
            // sheets are collected again whenever a script adds one,
            // and the bytes come back from the cache as they were. The
            // bytes are hashed eight at a time, which is cheap beside
            // decoding them, and the size guards the hash.
            std::vector<std::uint8_t> const& bytes = result.response->body;
            std::uint64_t hash = 1469598103934665603u;
            std::size_t i = 0;
            for (; i + 8 <= bytes.size(); i += 8) {
                std::uint64_t word = 0;
                std::memcpy(&word, bytes.data() + i, 8);
                hash = (hash ^ word) * 1099511628211u;
            }
            for (; i < bytes.size(); ++i)
                hash = (hash ^ bytes[i]) * 1099511628211u;
            std::string const type = header ? *header : "";
            auto const kept = tab.sheet_texts.find(key);
            if (kept != tab.sheet_texts.end() && kept->second.size == bytes.size() && kept->second.hash == hash)
                return css::FetchedSheet { {}, type, kept->second.text };
            ++profile.sheet_decodes;
            auto text = std::make_shared<std::string const>(css::decode_stylesheet(bytes, type, tab.document ? tab.document->encoding : std::string()));
            tab.sheet_texts[key] = Tab::KeptSheetText { bytes.size(), hash, text };
            return css::FetchedSheet { {}, type, std::move(text) };
        };
    };
    auto const fetch_sheet = fetch_kind(net::ResourceKind::Stylesheet);
    auto const fetch_font = fetch_kind(net::ResourceKind::Font);
    // SASHFOLD_TRACE_REFRESH=1: what each refresh of the page spent where.
    static bool const refresh_traced = [] { char const* const asked = std::getenv("SASHFOLD_TRACE_REFRESH"); return asked && *asked == '1'; }();
    using refresh_clock = std::chrono::steady_clock;
    refresh_clock::time_point mark = refresh_clock::now();
    std::string refresh_line;
    auto const lap = [&](char const* what) {
        if (!refresh_traced)
            return;
        refresh_clock::time_point const now = refresh_clock::now();
        char part[64];
        std::snprintf(part, sizeof part, " %s %.2f", what, std::chrono::duration<double, std::milli>(now - mark).count());
        refresh_line += part;
        mark = now;
    };
    std::string const signature = sheet_signature(*tab.document) + css::scripted_sheets_signature(*tab.document);
    lap("signature");
    if (signature != tab.sheet_signature && tab.style_set) {
        // SASHFOLD_TRACE_FRAMES: where the page's sheets changed.
        static bool const traced = [] { char const* const asked = std::getenv("SASHFOLD_TRACE_FRAMES"); return asked && *asked && *asked != '0'; }();
        if (traced) {
            std::size_t at = 0;
            while (at < signature.size() && at < tab.sheet_signature.size() && signature[at] == tab.sheet_signature[at])
                ++at;
            std::cerr << "sheets: " + trace_stamp() + "changed at " + std::to_string(at) + " of " + std::to_string(signature.size())
                    + ": was \"" + tab.sheet_signature.substr(at, 60) + "\" now \"" + signature.substr(at, 60) + "\"\n";
        }
    }
    if (signature != tab.sheet_signature || !tab.style_set) {
        Stopwatch const collecting(profile.sheets_ms);
        ++profile.sheet_collections;
        // The head's <meta> policies, for a page parsed without scripts.
        if (policy)
            bindings::adopt_meta_policies(*policy, *tab.document);
        css::InlineSheetCheck inline_check;
        if (policy) {
            inline_check = [policy](dom::Element const& style, std::string_view text) {
                dom::Attr const* const nonce = style.find_attribute("nonce");
                return !policy->inline_refusal(net::InlineKind::Style, nonce ? nonce->value : std::string(), text);
            };
        }
        std::vector<css::LinkSheetOutcome> links;
        tab.sheets = css::collect_stylesheets(*tab.document, &page_url, fetch_sheet, media_context(tab), inline_check, &links);
        // Each stylesheet link's load or error event, once for each sheet
        // it names (HTML §4.6.7): the page may be waiting on it.
        std::unordered_map<dom::Element const*, std::string> heard;
        for (css::LinkSheetOutcome& link : links) {
            auto const before = tab.link_sheets.find(link.element);
            if ((before == tab.link_sheets.end() || before->second != link.url) && tab.realm)
                tab.realm->resource_settled(*link.element, link.loaded);
            heard.emplace(link.element, std::move(link.url));
        }
        tab.link_sheets = std::move(heard);
        // The lists' element-hiding rules for this page, last, so their
        // !important beats the page's own.
        if (std::optional<css::SheetSource> hiding = cosmetic_sheet(hidden_selectors(tab, page_url.host), *tab.document))
            tab.sheets.push_back(std::move(*hiding));
        Stopwatch const fonting(profile.fonts_ms);
        if (text::page_fonts_on_demand()) {
            // Nothing is asked for here: a font is fetched when the
            // page's text first needs it (load_font), which is the only
            // way to know that it does. The ones asked for already are
            // taken as they have come, and the moment a font is given
            // to come from the cache starts over.
            tab.font_grace_ms = 50;
            bool owed = false;
            tab.fonts = collect_fonts(
                tab,
                [&](net::Url const& url, std::string_view nonce) { return fetch_font_bytes(tab, page_url, url, nonce); },
                owed);
            tab.fonts_owed = owed;
        } else {
            collect_every_font(tab, page_url, fetch_font);
        }
        tab.fonts_taken_at = std::chrono::steady_clock::now();
        tab.style_set.reset();
        tab.sheet_signature = signature;
    }
    lap("sheets");
    std::optional<css::RestyleOutcome> const restyled = restyle(tab);
    lap(restyled && !restyled->whole && !restyled->layout ? "restyle-nolayout" : "restyle");
    auto const fetch_image = [&](net::Url const& url) -> std::optional<std::vector<std::uint8_t>> {
        if (HistoryEntry const* const own = own_picture(tab, url))
            return own_picture_bytes(*tab.picture_origins, url, *own);
        net::RequestGuard const guard = policy ? policy->guard(net::ResourceKind::Image) : net::RequestGuard {};
        net::RequestOwnerScope const asking(owner_of(tab));
        net::FetchResult result = loader.load_subresource(url, page_url, referrer_for(&page_url, url),
            net::ResourceKind::Image, guard, tab.container);
        if (!result.response || result.response->status != 200)
            return std::nullopt;
        note_picture_origin(*tab.picture_origins, url, *result.response);
        return std::move(result.response->body);
    };
    // Pictures are decoded once: only a page with an <img> not seen yet
    // is walked again (the fetches come from the cache; the decoding
    // does not).
    // An object or an embed its realm decided shows a picture is walked
    // for too, once.
    layout::EmbeddedStates const embedded = tab.realm ? bindings::embedded_states(*tab.realm) : layout::EmbeddedStates {};
    bool const unfetched_embedded = std::any_of(embedded.begin(), embedded.end(), [&tab](auto const& decided) {
        return decided.second == layout::Embedded::Image && !tab.images.contains(decided.first);
    });
    bool pictures_settle = false;
    {
        Stopwatch const collecting(profile.images_ms);
        forget_changed_pictures(tab);
        if (tab.images.empty() || has_unfetched_image(*tab.document, tab.images) || unfetched_embedded) {
            // Every picture the page will want is asked for first, all
            // at once — the same walk with nothing fetched, so the
            // sources are the ones the passes below will choose — and
            // the passes then find them arriving together.
            {
                std::vector<net::Url> wanted;
                ImageFetcher const note = [&wanted](net::Url const& url) -> std::optional<std::vector<std::uint8_t>> {
                    wanted.push_back(url);
                    return std::nullopt;
                };
                collect_images(*tab.document, &page_url, note, media_context(tab), tab.realm ? &embedded : nullptr,
                    ImagePass { &tab.images, 0, nullptr, {} });
                collect_background_images(tab.styles, note, &tab.backgrounds, nullptr, nullptr,
                    tab.backgrounds_of_all ? nullptr : &tab.backgrounds_of);
                for (net::Url const& url : wanted) {
                    if (std::shared_ptr<net::FetchTicket> ticket
                        = ask_ahead(tab, page_url, url, net::ResourceKind::Image, tab.policy.get());
                        ticket && !ticket->done())
                        tab.pictures_coming.push_back(std::move(ticket));
                }
                tab.pictures_asked_ahead = tab.pictures_asked_ahead || !tab.pictures_coming.empty();
                tab.pictures_taken_at = std::chrono::steady_clock::now();
            }
            // One pass now, of what is here, so the page shows; what is
            // on its way is taken as it comes, a pass per batch.
            bool more = false;
            layout::ImageMap fresh = collect_images(*tab.document, &page_url, fetch_image, media_context(tab),
                tab.realm ? &embedded : nullptr, ImagePass { &tab.images, images_per_pass, &more, picture_arrived(tab), tab.pictures_ahead.get(), &tab.moving });
            take_pictures(tab, fresh);
            tab.images_owed = more;
        }
        pictures_settle = tab.realm != nullptr;
        // The backgrounds the styles name now that were not had before.
        // (Of the styles changed since the last look alone, where that is known.)
        for (auto& [url, bitmap] : collect_background_images(tab.styles, fetch_image, &tab.backgrounds, tab.pictures_ahead.get(), &page_url,
                 tab.backgrounds_of_all ? nullptr : &tab.backgrounds_of, &tab.moving))
            tab.backgrounds[url] = std::move(bitmap);
        tab.backgrounds_of_all = false;
        tab.backgrounds_of.clear();
    }
    lap("pictures");
    take_title(tab);
    // The page's icon: the last <link rel=icon>, else /favicon.ico on a
    // web scheme; fetched once per URL through the same loader, decoded
    // by what its bytes say, an ICO at the tab's size. A page with none,
    // or one whose icon fails, draws no icon and its title stays put.
    std::optional<net::Url> icon_url;
    if (std::string const href = find_icon_href(*tab.document); !href.empty()) {
        net::Url const base = base_of(tab, *entry);
        icon_url = net::parse_url(href, &base);
    } else if (is_web_scheme(page_url.scheme) && !entry->internal) {
        icon_url = net::parse_url("/favicon.ico", &page_url); // not for an error page: no request to a site that failed or was refused
    }
    std::string const icon_key = icon_url ? icon_url->serialize() : std::string();
    if (icon_key != tab.favicon_key) {
        tab.favicon_key = icon_key;
        tab.favicon.reset();
        if (icon_url) {
            if (std::optional<std::vector<std::uint8_t>> const bytes = fetch_image(*icon_url);
                bytes && bytes->size() <= max_icon_bytes) {
                if (std::optional<Bitmap> decoded = decode_image_bytes(*bytes, theme.tab_icon_size))
                    tab.favicon = std::make_shared<Bitmap const>(std::move(*decoded));
            }
        }
    }
    // A bookmarked page's icon is kept with its bookmark: the bar shows it
    // when the page is not open.
    if (tab.favicon)
        keep_bookmark_icon(*entry, *tab.favicon);
    lap("title+icon");
    relayout(tab);
    lap("relayout");
    if (refresh_traced)
        std::cerr << "refresh:" + refresh_line + "\n";
    tab.page_mutations = tab.realm ? tab.realm->tree_mutation_count() : 0;
    tab.page_style_mutations = tab.realm ? tab.realm->style_mutation_count() : 0;
    if (pictures_settle)
        tab.realm->pictures_came();
}

void Browser::Impl::render(Tab& tab)
{
    if (pages_in_engines) {
        // The page is its engine's to draw. An engine just made has
        // drawn the blank page its tab began as; any other is asked to
        // draw the entry its tab stands on.
        bool const made_now = !tab.engine;
        Engine& engine = *engine_of(tab);
        if (!(made_now && engine.began_blank))
            tell_page(tab, news::Act { news::Act::What::Render });
        dirty.mark();
        return;
    }
    HistoryEntry* const entry = tab.current();
    // The accessibility tree and the realm go before the document they
    // point into.
    tab.accessibility.reset();
    if (tab.realm) {
        script_started = std::chrono::steady_clock::now();
        tab.realm->unload();
        tab.activated_origin = tab.realm->has_been_active() ? tab.realm->url().serialize_origin() : std::string();
    }
    tab.realm.reset();
    tab.dialogs_asked = 0;
    tab.dialogs_silenced = false;
    tab.console.clear();
    if (!entry) {
        tab.document.reset();
        tab.controls = {};
        tab.scrolls.clear();
        tab.applied.clear();
        tab.scroller = nullptr;
        tab.inspected = nullptr;
        devtools.pointed = nullptr;
        forget_page(tab);
        tab.frames.clear();
        return;
    }
    // The new-tab page is of the moment it is shown, not of its first
    // opening: coming back to it gets the time now and the next picture.
    // (With the cog's panel open where its address says so; nothing is
    // asked of the page by coming back to it.)
    if (is_about_newtab(entry->url)) {
        net::Url const shown = entry->url;
        set_document(*entry, new_tab_document(&tab, &shown));
    }
    std::string const& type = entry->content_type;
    std::string generated;
    std::string_view source = bytes_view(entry->bytes);
    DocumentKind const shown_as = document_kind(type, source);
    bool const html = shown_as == DocumentKind::Page;
    if (!html) {
        std::string const shown_url = entry->final_url.serialize();
        if (shown_as == DocumentKind::Text)
            generated = text_page(entry->final_url, entry->bytes, type);
        else if (shown_as == DocumentKind::Image)
            generated = image_document_page(shown_url, download_file_name(nullptr, entry->final_url));
        else if (shown_as == DocumentKind::Media)
            generated = media_document_page(shown_url, download_file_name(nullptr, entry->final_url));
        else
            generated = unsupported_content_page(shown_url, type, entry->bytes.size());
        source = generated;
    }
    tab.document = std::make_unique<dom::Document>();
    tab.layout_cache->clear(); // keyed by element, as the scroll offsets below
    tab.laid_pictures.clear();
    tab.controls = {}; // a new document: nothing typed into it yet
    // ⛔ And nothing scrolled in it. These are keyed by element, and the
    // elements of the document being replaced are about to be freed: a
    // new document that happens to put an element at the same address
    // would inherit a scroll offset belonging to a page that is gone.
    tab.scrolls.clear();
    tab.applied.clear();
    tab.scroller = nullptr;
    tab.inspected = nullptr;
    forget_page(tab);
    tab.tree_scroll = 0;
    tab.tree_toggled.clear();
    devtools.pointed = nullptr;
    tab.images.clear();
    tab.image_sources.clear();
    // (Its moving pictures shown apart are layers no longer: the places
    // they were shown in are named by bitmaps that are about to go.)
    if (!tab.moving.empty()) {
        for (auto& [where, picture] : tab.moving) {
            if (picture.apart)
                picture.playing->play_apart({}, false);
        }
        std::erase_if(tab.video_pipelines, [](auto const& layer) { return dynamic_cast<PlayingPicture const*>(layer.second.get()) != nullptr; });
        tab.shown_apart.clear();
        for (auto const& [bitmap, shows] : tab.video_pipelines)
            tab.shown_apart.push_back(bitmap);
    }
    tab.moving.clear();
    tab.moving_view = {};
    tab.link_sheets.clear();
    tab.picture_origins->clear();
    tab.pictures_coming.clear(); // the pictures of the page that is going
    tab.pictures_asked_ahead = false;
    tab.backgrounds.clear();
    tab.backgrounds_of_all = true;
    tab.backgrounds_of.clear();
    tab.frames.clear();
    tab.sheets.clear();
    tab.sheet_texts.clear();
    tab.sheet_failures.clear();
    tab.fonts.clear();
    // The fonts of the page that is going are asked for no more: its
    // loader is emptied for whatever still holds one of its waits.
    tab.fonts_asked.clear();
    tab.font_bytes.clear();
    tab.fonts_coming.clear();
    tab.fonts_owed = false;
    if (tab.font_loader)
        *tab.font_loader = nullptr;
    tab.font_loader.reset();
    tab.style_set.reset();
    tab.sheet_signature.clear();
    tab.styles.clear();
    tab.style_record = {};
    tab.paint_stamps.clear();
    ++tab.paint_epoch;
    tab.layout = layout::LayoutResult {};
    tab.runs.clear();
    tab.busy_bars.clear();
    tab.busy_frames.clear();
    tab.selection.reset();
    tab.page_mutations = ~std::uint64_t(0); // nothing computed yet: the first question computes
    tab.layout_cache->clear(); // boxes of another document
    tab.scroll_y = entry->scroll_y;
    // The page's policy, from its headers now and from its <meta>
    // elements as the parse meets them; every violation is a console
    // line of the page's.
    tab.policy = std::make_shared<net::ContentSecurityPolicy>(entry->final_url);
    tab.policy->set_reporter([this, document = tab.document.get()](std::string_view message) {
        if (Tab* const owner = tab_of(document)) {
            owner->log("error: " + std::string(message));
            if (devtools_open)
                dirty.mark();
        }
    });
    for (std::string const& header : entry->csp_headers)
        tab.policy->add_header(header, false);
    for (std::string const& header : entry->csp_report_only_headers)
        tab.policy->add_header(header, true);
    tab.policy->set_cross_origin_policies(entry->cross_origin_headers);
    // The page is parsed with its scripts running, each as its end tag
    // goes by; a script that asks for a box gets the page laid out as
    // it stands. A document sandboxed without allow-scripts parses with
    // scripting off, so its <noscript> content shows.
    // What its markup names is asked for before the parse begins, which
    // waits for each script where it stands.
    if (html)
        ask_ahead_for_markup(tab, entry->final_url, source, tab.policy.get());
    tab.realm = make_realm(tab, entry->final_url, shown_as == DocumentKind::Media);
    if (!entry->refresh_header.empty())
        tab.realm->refresh_after_load(entry->refresh_header);
    script_started = std::chrono::steady_clock::now();
    tab.realm->parse_document(source, html ? std::string_view(type) : std::string_view("text/html"),
        tab.policy->sandbox_allows_scripts());
    tab.realm->document_parsed();
    // The extensions' scripts that wait for the page to be at rest,
    // which is as soon as a browser may run them.
    run_content_scripts(tab, ext::RunAt::DocumentIdle);
    run_waiting_injections(tab, false);
    navigation_completed(tab);
    refresh_page(tab);
    if (entry->scroll_y == 0 && entry->final_url.fragment && !entry->final_url.fragment->empty())
        scroll_to_fragment(tab, *entry->final_url.fragment);
    dirty.mark();
}

dom::Element const* Browser::Impl::element_under(Tab const& tab, int x, int y) const
{
    std::optional<std::pair<float, float>> const point = page_point(x, y);
    if (!point)
        return nullptr;
    return target_at(tab.layout.root, point->first, point->second, tab.styles);
}

void Browser::Impl::keep_bookmark_icon(HistoryEntry const& entry, Bitmap const& icon)
{
    BookmarkNode const* const marked = bookmarks.find_url(entry.final_url.serialize());
    if (!marked || !marked->icon.empty())
        return;
    std::vector<std::uint8_t> const png = encode_png(icon);
    bookmarks.set_icon(marked->id, std::string(png.begin(), png.end()));
}

}
