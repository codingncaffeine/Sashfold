#include "ui/BrowserImpl.h"

#include "ui/PageNews.h"

// What the window tells every page (ui/PageNews.h) and a page hearing it, and
// what a page asks of the window (ui/PageAsks.h) and the window hearing that.

namespace sashfold::ui {

namespace {

template<typename... Cases> struct Cases_of : Cases... {
    using Cases::operator()...;
};

platform::Modifiers modifiers_of(news::HeldKeys const& keys) { return { keys.ctrl, keys.shift, keys.alt }; }
SentBy sent_by(news::Sender& told) { return { std::move(told.address), told.opaque, std::move(told.referrer) }; }

}

std::vector<Browser::ThemePreset> Browser::Impl::presets_of(news::ThemePresets told)
{
    std::vector<Browser::ThemePreset> presets;
    for (news::ThemePresets::One& one : told.presets)
        presets.push_back({ std::move(one.name), std::move(one.path) });
    return presets;
}

std::vector<Browser::Container> Browser::Impl::containers_of(news::Containers told)
{
    std::vector<Browser::Container> containers;
    for (news::Containers::One& one : told.containers)
        containers.push_back({ std::move(one.name), Color { one.red, one.green, one.blue, one.alpha }, one.id, std::move(one.title), std::move(one.icon) });
    return containers;
}

void Browser::Impl::tell_pages(news::PageNews const& news)
{
    // Always as bytes, which is how a page in a process of its own will have
    // it: what cannot be written down and read back is found out here.
    std::shared_ptr<std::vector<std::uint8_t> const> const bytes = std::make_shared<std::vector<std::uint8_t>>(news::encode(news));
    bool const all = !news::is_for_own_pages(news);
    for (std::size_t i = 0; i < tabs.size(); ++i) {
        if (tabs[i].engine && (all || tabs[i].engine->kind != PageKind::Web))
            ask(tabs[i], bytes);
        if (tabs[i].left && (all || tabs[i].left->engine->kind != PageKind::Web))
            tell_left(*tabs[i].left, bytes);
    }
    // (The pages in frames are pages of the web.)
    for (FramedPage& page : framed_pages) {
        if (all && page.tab->engine)
            ask(*page.tab, bytes);
    }
}

void Browser::Impl::tell_page(Tab& tab, news::PageNews const& news, bool a_move)
{
    if (tab.engine && tab.engine->kind == PageKind::Web && news::is_for_own_pages(news))
        return;
    std::shared_ptr<std::vector<std::uint8_t> const> const bytes = std::make_shared<std::vector<std::uint8_t>>(news::encode(news));
    if (Tab* const typed_in = keys_page(tab, news))
        return ask(*typed_in, bytes, a_move);
    note_pointer_told(tab, news, *bytes);
    ask(tab, bytes, a_move);
}

void Browser::Impl::tell_front(news::PageNews const& news)
{
    std::shared_ptr<std::vector<std::uint8_t> const> const bytes = std::make_shared<std::vector<std::uint8_t>>(news::encode(news));
    // (Kept for a tab with a page in one of its frames: what is typed may
    // be that page's, and what the pointer does is noted.)
    Tab const* const front = active_tab();
    std::shared_ptr<news::PageNews const> const kept
        = front && (front->keys_to_frame != 0 || !front->frame_places.empty()) ? std::make_shared<news::PageNews const>(news) : nullptr;
    auto const now = [this, bytes, kept] {
        Tab* const tab = active_tab();
        if (!tab)
            return;
        if (kept) {
            if (Tab* const typed_in = keys_page(*tab, *kept))
                return ask(*typed_in, bytes);
            note_pointer_told(*tab, *kept, *bytes);
        }
        ask(*tab, bytes);
    };
    // Behind a clipboard read that is out, in the order asked (ask_front).
    if (!deferred.empty())
        deferred.push_back({ nullptr, [now](std::optional<platform::ClipboardContent>) { now(); } });
    else
        now();
}

void Browser::Impl::tell_front_now(news::PageNews const& news)
{
    if (Tab* const tab = active_tab())
        tell_page(*tab, news);
}

news::KeyPressed Browser::Impl::key_told(KeyEvent const& key)
{
    news::KeyPressed told;
    told.key = key.key;
    told.letter = key.letter;
    told.produced = key.produced;
    told.keys = { key.ctrl, key.shift, key.alt };
    return told;
}

std::optional<news::Clipboard> Browser::Impl::clipboard_shown(std::optional<platform::ClipboardContent> const& content)
{
    if (!content)
        return std::nullopt;
    return news::Clipboard { content->text, content->html, content->png };
}

void Browser::Impl::hear_act(news::Act::What what)
{
    using What = news::Act::What;
    switch (what) {
    case What::DragLeftWindow: drag_left_window(); return;
    case What::CancelDrag:
        if (drag_op)
            cancel_drag();
        return;
    case What::DragLeft: page_drag_leave(); return;
    case What::CopySelection: copy_selection(); return;
    case What::StartPicking: start_picking(); return;
    case What::LeaveFullscreen: leave_fullscreen(); return;
    case What::StopRecording:
        if (!tabs.empty() && tabs.front().realm)
            tabs.front().realm->stop_capture();
        return;
    case What::ScrollToMatch: scroll_to_match(tabs.front()); return;
    case What::RefreshBookmarks: refresh_bookmarks_pages(); return;
    case What::RefreshDownloads: refresh_downloads_pages(); return;
    case What::RefreshNewTab: refresh_new_tab_pages(); return;
    case What::RefreshSettings: refresh_settings_pages(); return;
    case What::Render: render(tabs.front()); return;
    case What::ShowKept: show_kept(0); return;
    case What::StopLoading:
        script_left();
        stop_loading(0);
        return;
    case What::Redraw: dirty.mark(); return;
    }
}

void Browser::Impl::tell_proxy_words()
{
    std::string system;
    // What the system's come to: each server by what it is for.
    if (system_proxy.mode == net::ProxyConfig::Mode::Manual) {
        auto const say = [&system](std::optional<net::ProxyServer> const& server, std::string_view what) {
            if (server)
                system += (system.empty() ? "" : ", ") + server->key() + " for " + std::string(what);
        };
        say(system_proxy.http, "http");
        say(system_proxy.https, "https");
        say(system_proxy.fallback, "the rest");
    }
    proxy_words = { proxy_override.has_value(), std::move(system) };
    tell_pages(news::ProxyWords { proxy_words.overridden, proxy_words.system });
}

news::ThemePresets Browser::Impl::theme_presets_told() const
{
    news::ThemePresets told;
    for (Browser::ThemePreset const& one : theme_presets)
        told.presets.push_back({ one.name, one.path });
    return told;
}

news::Containers Browser::Impl::containers_told() const
{
    news::Containers told;
    for (Browser::Container const& one : containers)
        told.containers.push_back({ one.name, one.color.r, one.color.g, one.color.b, one.color.a, one.id, one.title, one.icon });
    return told;
}

void Browser::Impl::tell_theme_presets() { tell_pages(theme_presets_told()); }
void Browser::Impl::tell_containers() { tell_pages(containers_told()); }

void Browser::Impl::hear_news(Browser& page, std::vector<std::uint8_t> const& bytes)
{
    std::optional<news::PageNews> news = news::decode(bytes.data(), bytes.size());
    if (!news) {
        std::cerr << "a message to the pages could not be read (" << bytes.size() << " bytes)\n";
        return;
    }
    auto const take_clipboard = [this](std::optional<news::Clipboard> told) {
        clipboard_told.reset();
        if (told)
            clipboard_told = platform::ClipboardContent { std::move(told->text), std::move(told->html), std::move(told->png) };
        clipboard_fresh = true;
    };
    std::visit(
        Cases_of {
            [&](news::Place& told) {
                using What = news::Place::What;
                switch (told.what) {
                case What::Profile: page.set_profile_folder(std::move(told.where)); return;
                case What::Downloads:
                    downloads_default = std::move(told.where);
                    use_downloads_directory();
                    return;
                case What::Wallpapers: page.set_wallpapers_directory(std::move(told.where)); return;
                case What::Weather: page.set_weather_directory(std::move(told.where)); return;
                case What::UserThemes: page.set_user_themes_directory(std::move(told.where)); return;
                case What::ThemeGallery: page.set_theme_gallery_source(std::move(told.where)); return;
                case What::BookmarkBackups: page.set_bookmark_backups_directory(std::move(told.where)); return;
                case What::BookmarkSources: page.set_bookmark_sources_home(std::move(told.where)); return;
                }
            },
            [&](news::ThemePresets& told) {
                page.set_theme_presets(presets_of(std::move(told)));
            },
            [&](news::Containers& told) {
                page.set_containers(containers_of(std::move(told)));
            },
            [&](news::FilterLists& told) {
                std::vector<std::pair<std::string, std::size_t>> lists;
                for (news::FilterList& one : told.lists)
                    lists.emplace_back(std::move(one.name), static_cast<std::size_t>(one.rules));
                page.set_filter_lists(std::move(lists), std::move(told.folder));
            },
            [&](news::UpdatesAvailable const& told) { page.set_updates_available(told.available); },
            [&](news::UpdateNotice& told) { page.set_update_notice(std::move(told.newer_version), told.checks, told.waits, told.installs); },
            [&](news::SystemLanguages& told) { system_languages = std::move(told.languages); },
            [&](news::ProxyWords& told) {
                proxy_words = { told.overridden, std::move(told.system) };
            },
            [&](news::ScriptHeapLimit const& told) { page.set_js_heap_limit(static_cast<std::size_t>(told.bytes)); },
            [&](news::CaretBlinks const& told) {
                page.set_caret_blinks(told.blinks,
                    told.fixed ? std::optional(platform::CaretBlink { told.fixed->half_ms, told.fixed->timeout_ms }) : std::nullopt);
            },
            [&](news::WindowActive const& told) { page.set_window_active(told.active); },
            [&](news::WindowVisible const& told) { page.set_window_visible(told.visible); },
            [&](news::Notifications& told) {
                notification_sites = std::move(told.sites);
                notifications_available = told.available;
            },
            [&](news::Devtools const& told) { set_devtools(told.open); },
            [&](news::DevtoolsHeight const& told) {
                if (devtools.height == told.height)
                    return;
                devtools.height = told.height;
                dirty.mark();
            },
            [&](news::CloseMenus const&) { close_menus(); },
            [&](news::ClockMoved const&) { clock_jumped = true; },
            [&](news::PermissionsChanged const&) {
                for (Tab const& tab : tabs) {
                    if (tab.realm)
                        tab.realm->permissions_changed();
                }
            },
            [&](news::CaptureDevicesChanged const&) {
                for (Tab const& tab : tabs) {
                    if (tab.realm)
                        tab.realm->capture_devices_changed();
                }
            },
            [&](news::ClearSessionStorage const&) { clear_session_storage(); },
            [&](news::AreaChanged const& told) { hear_area_change(told); },
            [&](news::PageSettings const& told) { page_settings = told; },
            [&](news::SpellingIs const& told) { hear_spelling(told); },
            [&](news::FilesChosen& told) { 
                if (!told.files) {
                    files_answered(told.number, std::nullopt);
                    return;
                }
                FilesFound found { files_taken(std::move(*told.files)), std::move(told.unreadable) };
                files_answered(told.number, std::move(found));
            },
            [&](news::CaptureAnswer const& told) {
                auto const asked = capture_asked.find(told.number);
                if (asked == capture_asked.end())
                    return;
                CaptureQuestion const question = std::move(asked->second);
                capture_asked.erase(asked);
                question.done(told.allowed);
            },
            [&](news::Act const& told) { hear_act(told.what); },
            [&](news::PointerMoved const& told) {
                if (told.held)
                    page.mouse_move(told.x, told.y);
                else
                    update_hover(told.x, told.y);
                // Over a frame that is a page of its own, or dragged on from
                // a press in one: that page's too. Gone from one: it is told.
                Tab& tab = tabs.front();
                std::uint64_t const over = told.held && tab.away_pressed != 0 ? tab.away_pressed : away_frame_under(told.x, told.y);
                if (tab.away_hovered != 0 && tab.away_hovered != over)
                    to_frame(tab.away_hovered, news::PointerMoved { -1, -1, false });
                tab.away_hovered = over;
                if (over != 0)
                    to_frame(over, *news);
            },
            [&](news::PointerPressed const& told) {
                if (told.can_paste)
                    clipboard_offered = *told.can_paste;
                page.mouse_down(told.x, told.y, told.button, modifiers_of(told.keys));
                Tab& tab = tabs.front();
                tab.away_pressed = away_frame_under(told.x, told.y);
                // (Said of every press: what the reader types next is the
                // frame's, or this page's again.)
                to_frame(tab.away_pressed, *news, true);
            },
            [&](news::PointerReleased const& told) {
                page.mouse_up(0, 0, told.button);
                Tab& tab = tabs.front();
                if (std::uint64_t const in_frame = std::exchange(tab.away_pressed, 0); in_frame != 0)
                    to_frame(in_frame, *news);
            },
            [&](news::Wheel const& told) {
                // (Over a frame that is a page of its own, that page scrolls.)
                if (to_frame_under(*news, told.x, told.y))
                    return;
                page.wheel(told.x, told.y, told.notches, modifiers_of(told.keys));
                if (told.step)
                    wheels_applied = *told.step;
            },
            [&](news::ScrollPixels const& told) {
                if (to_frame_under(*news, told.x, told.y))
                    return;
                page.scroll_pixels(told.x, told.y, told.across, told.down);
                wheels_applied = told.step;
            },
            [&](news::ZoomAt const& told) {
                if (told.pixels)
                    zoom_scroll_at(told.x, told.y, told.amount);
                else
                    zoom_wheel_at(told.x, told.y, told.amount);
            },
            [&](news::KeyPressed& told) {
                if (told.can_paste)
                    clipboard_offered = *told.can_paste;
                if (told.pastes)
                    take_clipboard(std::move(told.clipboard));
                KeyEvent key;
                key.key = told.key;
                key.letter = static_cast<char32_t>(told.letter);
                key.produced = static_cast<char32_t>(told.produced);
                key.ctrl = told.keys.ctrl;
                key.shift = told.keys.shift;
                key.alt = told.keys.alt;
                page.key_down(key);
            },
            [&](news::Paste& told) {
                if (told.read)
                    take_clipboard(std::move(told.clipboard));
                paste();
            },
            [&](news::Typed const& told) { page.text_input(static_cast<char32_t>(told.code_point)); },
            [&](news::Composed const& told) {
                if (told.done)
                    page.commit_text(told.text);
                else
                    page.preedit(told.text);
            },
            [&](news::FocusEntered const& told) { enter_page_focus(told.backward); },
            [&](news::OpenMenu const& told) { open_content_menu(told.x, told.y, told.regardless); },
            [&](news::Find& told) {
                find_open = told.open;
                find_query = std::move(told.words);
                if (told.anew) {
                    refind();
                    return;
                }
                update_matches(tabs.front());
                dirty.mark();
            },
            [&](news::FindStep const& told) { find_step(told.direction); },
            [&](news::DragEntered& told) {
                page_drag_enter(told.x, told.y, told.types, files_taken(std::move(told.files)));
            },
            [&](news::DragMoved const& told) { page_drag_move(told.x, told.y); },
            [&](news::DragDropped& told) {
                std::vector<std::pair<std::string, std::string>> data;
                for (news::Datum& one : told.data)
                    data.emplace_back(std::move(one.type), std::move(one.data));
                last_drop_taken = page_drag_drop(told.x, told.y, std::move(data));
            },
            [&](news::DragOutEnded const& told) { drag_out_finished(told.effect); },
            [&](news::Load& told) {
                script_left();
                tabs.front().loads_heard = told.sent;
                std::optional<net::Url> url = net::parse_url(told.address);
                if (!url)
                    return;
                std::optional<PostedForm> post;
                if (told.form)
                    post = PostedForm { std::move(told.form->content_type), std::move(told.form->body), std::move(told.form->origin) };
                queue(0, std::move(*url),
                    told.how == news::Load::How::Push        ? Mode::Push
                        : told.how == news::Load::How::Replace ? Mode::Replace
                                                               : Mode::Reload,
                    told.https_first, std::move(post), told.typed, sent_by(told.by),
                    HandedLoad { told.handed, told.over_http, told.form_sent, told.by_script });
            },
            [&](news::Open& told) {
                script_left();
                if (std::optional<net::Url> const url = net::parse_url(told.address))
                    open(*url, sent_by(told.by));
            },
            [&](news::DoneToWindow& told) { done_to_window(std::move(told)); },
            [&](news::LinkIs const& told) { link_is(told); },
            [&](news::DoneToFrame& told) { done_to_frame(std::move(told)); },
            [&](news::FrameIs const& told) { frame_is(told); },
            [&](news::CameBack& told) {
                Tab& tab = tabs.front();
                say_again = true;
                tab.loads_heard = told.sent;
                tab.loads_begun = std::max(tab.loads_begun, told.begun);
                tab.status = std::move(told.status);
                HistoryEntry const* const entry = tab.current();
                if (!told.theme.empty() && entry && entry->url.scheme == "about" && entry->url.serialize_path() == "themes") {
                    themes_notice = theme_words(told.theme);
                    // The same words, order and page as the reader had.
                    if (std::optional<net::Url> const again = net::parse_url(gallery_address(gallery_query_of(entry->url.query))))
                        queue(0, *again, Mode::Replace);
                }
                dirty.mark();
            },
            [&](news::GoBy const& told) {
                script_left();
                go(told.steps);
            },
            [&](news::Reload const& told) {
                script_left();
                tabs.front().loads_heard = told.sent;
                reload_tab(0);
            },
            [&](news::BecomeNewTab const& told) { become_new_tab_page(told.container); },
            [&](news::ShowInternal const& told) {
                if (std::optional<net::Url> const url = net::parse_url(told.address))
                    show_internal(told.html, *url, told.status);
            },
            [&](news::Shown const& told) {
                page_shown = told.shown;
                dirty.mark();
            },
            [&](news::Status& told) {
                tabs.front().status = std::move(told.words);
                dirty.mark();
            },
            [&](news::MayClose const& told) { ask_shell(asks::LeaveAnswer { may_leave_page(tabs.front(), false), told.with_window }); },
            [&](news::NotificationAnswered const& told) {
                if (!tabs.empty())
                    notification_answered(tabs.front(), told.site, told.state);
            },
            [&](news::NoticeEvent const& told) {
                if (!tabs.empty())
                    notice_event(tabs.front(), told.id, told.type, told.token);
            },
            [&](news::SignInFlow const& told) { tabs.front().flow = told.number; },
            [&](news::ExtensionOverPage const& told) {
                if (tabs.empty())
                    return;
                if (told.starts)
                    extension_started_over_page(tabs.front(), told.id);
                else
                    extension_stopped_over_page(tabs.front(), told.id);
            },
            [&](news::ThemeIs& told) { page.set_theme(std::move(told.theme)); },
            [&](news::FramesAsked& told) {
                FramesQuery query;
                query.frame = told.frame;
                query.document = std::move(told.document);
                query.one = told.one;
                query.chrome = told.chrome;
                query.tab = told.tab;
                query.to = told.to;
                query.reply = told.reply;
                answer_frames(tabs.front(), query);
            },
            [&](news::Inject& told) { hear_injection(std::move(told)); },
        },
        *news);
}

void Browser::Impl::ask_shell(asks::PageAsk const& ask)
{
    shell_requests.push_back(asks::encode(ask));
}

void Browser::Impl::hear_ask(std::size_t tab, std::shared_ptr<Engine> const& engine, Engine::Heard const& heard)
{
    std::vector<std::uint8_t> const& bytes = heard.ask;
    std::optional<asks::PageAsk> ask = asks::decode(bytes.data(), bytes.size());
    if (!ask) {
        std::cerr << "what a page asked could not be read (" << bytes.size() << " bytes)\n";
        return;
    }
    if (engine && engine->line && !heard.by_window && std::holds_alternative<asks::ExtensionCall>(*ask)) {
        std::cerr << "a page's process made an extension's call in its own name\n"; // (Served makes them, for the members it knows)
        return;
    }
    if (!heard.of_own_page && asks::is_for_own_pages(*ask)) {
        std::cerr << "a page asked what only the browser's own pages may (" << ask->index() << ")\n";
        return;
    }
    // What a page asks for a site, it asks for its own.
    auto const its_own = [engine](std::string const& site, char const* what) { return !engine || engine->may_speak_for(site, what); };
    std::visit(
        Cases_of {
            [&](asks::Plain const& asked) {
                using What = asks::Plain::What;
                switch (asked.what) {
                case What::CloseTab: close_tab(tab); return;
                case What::SelectTab: select_tab(tab); return;
                case What::PasteIntoPage: paste_into_page(tab); return;
                case What::NewPrivateTab: new_private_tab(); return;
                case What::ClearSessionStorage: clear_session_storage(); return;
                case What::TakeSettings: take_settings(); return;
                case What::CaptureRulesChanged: capture_rules_changed(); return;
                case What::DownloadsSeen:
                    if (tab == active) {
                        downloads_looked_at();
                        dirty.mark();
                    }
                    return;
                case What::SecurityKeySettings:
                    if (security_keys->active() == 0)
                        key_settings.open();
                    return;
                case What::OpenPagesAsHomes: offer_open_pages(tab); return;
                case What::Wake: return;
                }
            },
            [&](asks::AskWhereToSave const& asked) { ask_where_to_save(asked.download); },
            [&](asks::FocusToolbar const& asked) { focus_chrome_edge(asked.backward); },
            [&](asks::OpenDevtools const& asked) { set_devtools(asked.open); },
            [&](asks::DevtoolsView const& asked) {
                if (asked.pane <= static_cast<std::uint8_t>(DevtoolsPane::Console))
                    devtools.pane = static_cast<DevtoolsPane>(asked.pane);
                if (asked.side <= static_cast<std::uint8_t>(DevtoolsSide::Computed))
                    devtools.side = static_cast<DevtoolsSide>(asked.side);
                if (devtools.height == asked.height)
                    return;
                devtools.height = asked.height;
                tell_pages(news::DevtoolsHeight { asked.height });
            },
            [&](asks::DragAnswer const& asked) { os_drag_answer(asked.operation); },
            [&](asks::DragData& asked) {
                page_drag_data.clear();
                for (asks::DragData::Item& item : asked.items)
                    page_drag_data.emplace_back(std::move(item.type), std::move(item.data));
            },
            [&](asks::PasteKey const& asked) {
                KeyEvent key;
                key.key = Key::Letter;
                key.letter = static_cast<char32_t>(asked.letter);
                key.produced = static_cast<char32_t>(asked.produced);
                key.ctrl = asked.ctrl;
                key.shift = asked.shift;
                key.alt = asked.alt;
                key_into_page(tab, key);
            },
            [&](asks::OpenTab const& asked) {
                std::optional<net::Url> const url = net::parse_url(asked.address);
                if (!url || (engine && !may_name(*engine, *url)))
                    return;
                if (asked.in_private)
                    open_link_privately(*url);
                else
                    open_tab_in(asked.container, *url);
            },
            [&](asks::PutOnTheme const& asked) { put_on_theme_from(asked.path, tab); },
            [&](asks::SetThemePresets& asked) {
                theme_presets = presets_of(std::move(asked.now));
                tell_theme_presets();
            },
            [&](asks::SetContainers& asked) { containers_set(containers_of(std::move(asked.now)), std::move(asked.removed)); },
            [&](asks::MayNotify const& asked) {
                if (its_own(asked.site, "a question about notifications"))
                    show_notification_question(tab, asked.site);
            },
            [&](asks::SetNotificationSite const& asked) { set_notification_site(asked.site, asked.allowed); },
            [&](asks::ShowNotice& asked) {
                if (!its_own(asked.site, "a notification"))
                    return;
                bindings::NotificationRequest request;
                request.title = std::move(asked.title);
                request.body = std::move(asked.body);
                request.tag = std::move(asked.tag);
                request.icon = std::move(asked.icon);
                request.require_interaction = asked.require_interaction;
                request.silent = asked.silent;
                show_notice_for(tab, asked.id, asked.site, request);
            },
            [&](asks::CloseNotice const& asked) { close_notice_for(tab, asked.id); },
            [&](asks::BringForward const& asked) { bring_forward(tab, asked.token); },
            [&](asks::ForgetZoom const& asked) {
                if (zoom_levels.erase(asked.site) > 0)
                    ++zoom_changes;
                dirty.mark();
            },
            [&](asks::MayAskAgain const& asked) {
                if (its_own(asked.origin, "a question"))
                    questions_closed.erase(std::pair { asked.origin, asked.permission });
            },
            [&](asks::StepZoom const& asked) {
                if (tab == active)
                    step_zoom(asked.direction < 0 ? -1 : asked.direction > 0 ? 1 : 0);
            },
            [&](asks::LeaveAnswer const& asked) {
                if (tab >= tabs.size())
                    return;
                tabs[tab].close_asked = false;
                tabs[tab].close_agreed = asked.agreed && asked.with_window;
                if (!asked.agreed && asked.with_window) {
                    for (Tab& other : tabs)
                        other.close_agreed = false; // the window stays, and so do they
                }
                if (asked.agreed && asked.with_window)
                    request_close_window();
                else if (asked.agreed)
                    close_tab(tab);
            },
            [&](asks::PreviewDownloadBar const& asked) {
                DownloadBarPreview preview;
                preview.chosen = asked.chosen;
                if (asked.held) {
                    if (asked.held->mood > static_cast<std::uint8_t>(DownloadBar::Mood::Failed) || !std::isfinite(asked.held->fraction)
                        || !std::isfinite(asked.held->haste))
                        return;
                    preview.held = DownloadBar::State { std::min(asked.held->fraction, 1.0f), static_cast<DownloadBar::Mood>(asked.held->mood),
                        std::clamp(asked.held->haste, 0.0f, 1.0f) };
                }
                preview_download_bar(preview);
            },
            [&](asks::WriteClipboard& asked) {
                platform::write_clipboard({ std::move(asked.text), std::move(asked.html), std::move(asked.png) });
            },
            [&](asks::Search const& asked) {
                if (tab == active)
                    navigate(trim(asked.words));
            },
            [&](asks::GoInHistory const& asked) {
                if (tab < tabs.size())
                    go_in(tabs[tab], asked.steps);
            },
            [&](asks::DockExtension const& asked) { dock_at_install(asked.id); },
            [&](asks::ChooseFiles const& asked) { open_file_chooser(tab, asked); },
            [&](asks::GoElsewhere& asked) {
                if (tab < tabs.size() && tabs[tab].engine == engine)
                    hear_elsewhere(tabs[tab], std::move(asked));
            },
            [&](asks::DoToWindow& asked) { hear_window_deed(tab, engine, asked); },
            [&](asks::FrameGoes& asked) { hear_frame_goes(engine, asked); },
            [&](asks::DoToFrame& asked) { hear_frame_deed(engine, asked); },
            [&](asks::FrameOver const& asked) { hear_frame_over(engine, asked.frame); },
            [&](asks::ToFrame& asked) { hear_to_frame(engine, asked); },
            [&](asks::ShowDropped const& asked) {
                std::string const path = engine ? engine->given->dropped(asked.number) : std::string();
                if (std::optional<net::Url> const url = path.empty() ? std::nullopt : net::parse_url("file://" + percent_encode_path(path)))
                    queue(tab, *url, Mode::Push);
            },
            [&](asks::OpenTabBeside& asked) {
                std::shared_ptr<bindings::OpenerLink> link;
                if (engine && engine->line && asked.link != 0) {
                    link = link_away(*engine, asked.link);
                    links_between[bindings::opener_link_name(*link)]; // (from now on)
                } else if (engine && asked.link != 0) {
                    std::lock_guard<std::mutex> const lock(engine->mutex);
                    if (auto offered = engine->links_offered.extract(asked.link))
                        link = std::move(offered.mapped());
                }
                std::optional<net::Url> const url = net::parse_url(asked.address);
                if (!url || (engine && !may_name(*engine, *url)))
                    return;
                std::optional<PostedForm> post;
                if (asked.form)
                    post = PostedForm { std::move(asked.form->content_type), std::move(asked.form->body), std::move(asked.form->origin) };
                // (Of the tab too, whose next page may be in another engine.)
                if (link && pages_by_kind && tab < tabs.size())
                    tabs[tab].opened_links.push_back(link);
                open_tab_beside(asked.container, *url, tab, asked.to_front, std::move(link), std::move(post), SentBy { std::move(asked.by), asked.by_opaque, std::move(asked.by_referrer) });
            },
            [&](asks::AskCapture& asked) {
                if (tab >= tabs.size() || !its_own(asked.site, "a question about devices"))
                    return;
                CaptureQuestion question;
                question.site = std::move(asked.site);
                question.waits = std::make_shared<bool const>(true);
                question.ask = { asked.camera, asked.microphone, asked.display, question.waits };
                question.kept = !is_private(tabs[tab].container);
                question.page_number = asked.number;
                question.done = [this, asker = tab_id(tabs[tab]), number = asked.number, camera = asked.camera, microphone = asked.microphone, display = asked.display](std::optional<bool> allowed) {
                    auto const its = std::find_if(tabs.begin(), tabs.end(), [asker](Tab const& one) { return one.id == asker; });
                    if (its == tabs.end())
                        return;
                    if (allowed.value_or(false) && its->engine)
                        its->engine->capture->allow(camera, microphone, display);
                    tell_page(*its, news::CaptureAnswer { number, allowed });
                };
                show_capture_question(tab, std::move(question));
            },
            [&](asks::CaptureGone const& asked) {
                if (tab < tabs.size() && std::erase_if(tabs[tab].capture_questions, [&](CaptureQuestion const& one) { return one.page_number == asked.number; }) > 0)
                    dirty.mark();
            },
            [&](asks::StartDragOut& asked) {
                platform::Window::DragOut out;
                for (asks::DragData::Item& item : asked.data.items)
                    out.data.emplace_back(std::move(item.type), std::move(item.data));
                out.copy = asked.copy;
                out.move = asked.move;
                start_drag_out(out);
            },
            [&](asks::ExtensionCall const& asked) { answer_extension_call(asked.caller, asked.reply, asked.method, asked.arguments); },
            [&](asks::ExtensionRowChosen& asked) {
                if (tab < tabs.size())
                    extension_row_chosen(tabs[tab], asked);
            },
            [&](asks::InjectionTaken const& asked) {
                // (By its engine: a request is heard where its tab stands now.)
                if (tab >= tabs.size())
                    return;
                if (auto sent = tabs[tab].injections_sent.extract(asked.reply))
                    sent.mapped()->said = true;
            },
        },
        *ask);
}

}
