#include "ui/BrowserImpl.h"

#include "ui/PageLineWords.h"

namespace sashfold::ui {

Browser::Impl::Impl(Loader& the_loader, Theme the_theme, int the_width, int the_height)
    : loader(the_loader)
    , theme(std::move(the_theme))
    , base_theme(theme)
    , width(std::max(the_width, 1))
    , height(std::max(the_height, 1))
    , frame(width, height, theme.chrome_background)
{
    load_theme_pictures();
    add_blank_tab();
}

Browser::Impl::Impl(Loader& the_loader, Theme the_theme, int the_width, int the_height, Engine& the_engine, float the_scale,
    Tab the_tab, bool blank)
    : engine_self(&the_engine)
    , loader(the_loader)
    , theme(the_theme.scaled(the_scale))
    , base_theme(std::move(the_theme))
    , scale(the_scale)
    , width(std::max(the_width, 1))
    , height(std::max(the_height, 1))
    , frame(width, height, theme.chrome_background)
{
    tabs.push_back(std::move(the_tab));
    if (blank)
        render(tabs.front());
    sync_address();
}

Browser::Impl::Engine* Browser::Impl::engine_of(Tab& tab)
{
    if (!pages_in_engines && !tab.side)
        return nullptr;
    if (!tab.engine) {
        tab_id(tab);
        tab.engine = make_engine(tab, room_of(tab));
    }
    return tab.engine.get();
}

Browser::Impl::PageKind Browser::Impl::kind_of(net::Url const& url)
{
    if (ext::is_extension_scheme(url.scheme))
        return PageKind::Own;
    if (url.scheme != "about" || is_about_blank(url))
        return PageKind::Web;
    // (The ways past a warning, which stands in a site's place.)
    std::string const path = url.serialize_path();
    return path == "https-only" || path == "certificate" ? PageKind::Web : PageKind::Own;
}

bool Browser::Impl::sites_apart()
{
    // Where pages have a process, each site has one. SASHFOLD_SITE_ENGINES=0
    // puts them all in one; 1 keeps sites apart where there is none.
    static std::optional<bool> const asked = [] {
        char const* const is = std::getenv("SASHFOLD_SITE_ENGINES");
        return is && *is ? std::optional(*is == '1') : std::nullopt;
    }();
    return asked.value_or(pages_split_off());
}

void Browser::Impl::change_engine(Tab& tab, PageKind kind, bool keep, std::string const& site)
{
    if (!pages_by_kind || !pages_in_engines || tab.side)
        return;
    tab_id(tab);
    if (!tab.engine) {
        tab.engine = make_engine(tab, room_of(tab), kind);
        return;
    }
    if (tab.engine->kind == kind) {
        std::string const now = tab.engine->site ? tab.engine->site->is() : std::string();
        if (now.empty() || site.empty() || now == site)
            return;
    }
    // The page there is shown until the one that comes has been painted.
    bool const shown = tab.engine.get() == picture_of;
    std::shared_ptr<PagePicture const> const picture = shown ? shown_picture : nullptr;
    std::shared_ptr<PicturePatches const> const patches = shown ? shown_patches : nullptr;
    std::vector<HistoryEntry> history = history_with_pages(tab);
    if (keep && tab.engine->threaded && !tab.left) {
        tab.left = Tab::Left { std::move(tab.engine), std::move(tab.injections_sent), tab.favicon, tab.favicon_key, tab.page_profile, false,
            tab.current() ? tab.current()->final_url.serialize() : std::string() };
        tab.injections_sent.clear();
        tab.engine.reset();
        tab.page_profile = {};
    } else {
        retire(tab);
    }
    tab.history = std::move(history);
    if (HistoryEntry const* const entry = tab.current())
        tab.scroll_y = entry->scroll_y;
    tab.loads_heard = tab.loads_sent;
    tab.engine = make_engine(tab, room_of(tab), kind, site);
    if (shown) {
        shown_picture = picture;
        shown_patches = patches;
        show_picture_in(tab.left ? tab.left->engine.get() : tab.engine.get());
    }
    see_to_links();
}

// What is shown stands for that engine's page from now on, and is not scrolled
// by the window: it is another one's picture.
void Browser::Impl::show_picture_in(Engine const* engine)
{
    picture_of = engine;
    shown_scroll.reset();
    scroll_current = false;
    wheels_sent.clear();
    inner_wheels_sent.clear();
}

void Browser::Impl::settle_left(Tab& tab)
{
    if (!tab.left || !tab.engine)
        return;
    HistoryEntry const* const entry = tab.current();
    bool arrived = entry && kind_of(entry->url) == tab.engine->kind;
    if (arrived && tab.left->engine->kind == tab.engine->kind) {
        // From one site to another: by whose the document there is.
        std::string const site = loading::site_shown(entry->final_url);
        arrived = site.empty() || !tab.engine->site ? entry->final_url.serialize() != tab.left->from : site == tab.engine->site->is();
    }
    if (arrived) {
        add_page_profile(retired_profile, tab.left->profile);
        if (picture_of == tab.left->engine.get())
            show_picture_in(tab.engine.get());
        stop_engine(tab.left->engine);
        tab.left.reset();
        return;
    }
    tab.left->load_over = !tab.navigating && tab.loads_heard >= tab.loads_sent;
}

bool Browser::Impl::may_come_back(Tab const& tab) const
{
    // (What the page on its way has asked for is done first.)
    return tab.left && tab.left->load_over && tab.loads_heard >= tab.loads_sent && tab.engine && tab.engine->requests.empty();
}

void Browser::Impl::come_back(Tab& tab)
{
    Tab::Left left = std::move(*tab.left);
    tab.left.reset();
    news::CameBack told;
    told.sent = tab.loads_sent;
    told.begun = tab.loads_begun;
    told.status = tab.status;
    {
        std::lock_guard<std::mutex> const lock(stores_mutex);
        told.theme = tab.engine->theme_taken;
    }
    retire(tab);
    tab.engine = std::move(left.engine);
    tab.injections_sent = std::move(left.injections_sent);
    tab.favicon = std::move(left.favicon);
    tab.favicon_key = std::move(left.favicon_key);
    tab.page_profile = left.profile;
    tell_page(tab, told);
    see_to_links();
    sync_address();
    dirty.mark();
}

bool Browser::Impl::is_elsewhere(net::Url const& url) const
{
    return engine_self && engine_self->kind && kind_of(url) != *engine_self->kind;
}

bool Browser::Impl::Engine::may_be_at(HistoryEntry const& entry) const
{
    if (!site)
        return true;
    // (A page that failed is under the address that was asked for.)
    std::string const shown = loading::site_shown(entry.internal && !entry.error.empty() ? entry.url : entry.final_url);
    return kind_of(entry.url) == PageKind::Web && (shown.empty() || shown == site->is());
}

bool Browser::Impl::is_elsewhere(HistoryEntry const& entry) const
{
    if (entry.elsewhere != 0 || is_elsewhere(entry.url))
        return true;
    if (!engine_self || !engine_self->site)
        return false;
    std::string const site = loading::site_shown(entry.final_url);
    std::string const own = engine_self->site->is();
    return !site.empty() && !own.empty() && site != own;
}

void Browser::Impl::go_to_other_site(Tab& tab, Pending const& load, net::Url const& url, std::uint64_t handed, bool over_http)
{
    // (The page that shows it goes on telling of the navigation.)
    tab.on_its_way.reset();
    if (HistoryEntry* const entry = tab.current())
        entry->scroll_y = tab.scroll_y;
    news::Load on;
    on.address = url.serialize();
    on.how = load.mode == Mode::Push ? news::Load::How::Push : news::Load::How::Replace;
    if (load.post)
        on.form = news::Load::Form { load.post->content_type, load.post->body, load.post->origin };
    on.typed = load.typed;
    on.by = sender_told(load.by);
    on.handed = handed;
    on.over_http = over_http;
    on.form_sent = tab.arrives_by == "form_submit";
    on.by_script = std::find(tab.arrives_with.begin(), tab.arrives_with.end(), "client_redirect") != tab.arrives_with.end();
    go_elsewhere(std::move(on), 0);
}

void Browser::Impl::go_elsewhere(std::optional<news::Load> load, int steps, std::optional<asks::GoElsewhere::Warning> warning)
{
    asks::GoElsewhere asked { std::move(load), steps, {}, warning };
    if (engine_self->kind == PageKind::Web) {
        std::lock_guard<std::mutex> const lock(bindings::storage_areas_mutex());
        for (auto const& [origin, area] : *tabs.front().session_storage) {
            if (!area.items.empty())
                asked.session.push_back({ origin, area.items });
        }
        for (HistoryEntry const& entry : tabs.front().history) {
            if (entry.page != 0 && !entry.bytes.empty())
                asked.pages.push_back({ entry.page, begin::encode_entry(entry) });
        }
    }
    ask_shell(asked);
}

void Browser::Impl::hear_elsewhere(Tab& tab, asks::GoElsewhere asked)
{
    // (The reader has sent the tab on meanwhile.)
    if (!tab.engine || !tab.engine->kind || tab.loads_heard < tab.loads_sent)
        return;
    std::optional<net::Url> const url = asked.load ? net::parse_url(asked.load->address) : std::nullopt;
    keep_pages(tab, std::move(asked.pages));
    if (asked.warning)
        return url ? show_warning(tab, *url, std::move(asked)) : void();
    auto const target = static_cast<std::ptrdiff_t>(tab.index) + asked.steps;
    if (asked.load ? !url : target < 0 || target >= static_cast<std::ptrdiff_t>(tab.history.size()))
        return;
    PageKind const kind = kind_of(url ? *url : tab.history[static_cast<std::size_t>(target)].url);
    // (Whose document it is, is the window's to say, and not the page's.)
    std::shared_ptr<loading::HandedDocument> handed;
    if (asked.load && asked.load->handed != 0) {
        handed = tab.engine->handed ? tab.engine->handed->take(asked.load->handed) : nullptr;
        if (!handed)
            return;
    }
    std::string const site = handed ? loading::site_shown(handed->from())
        : url                       ? std::string()
                                    : loading::site_shown(tab.history[static_cast<std::size_t>(target)].final_url);
    std::string const now = tab.engine->site ? tab.engine->site->is() : std::string();
    // (What a page with no site yet hands over is of a site whose pages are in
    // another process.)
    if (kind == *tab.engine->kind && (site.empty() || site == now || (now.empty() && !handed))) {
        if (handed)
            handed->stop();
        return;
    }
    if (tab.left) {
        // From a page that has not arrived to one of the kind that was left.
        come_back(tab);
        if (!url) {
            tell_page(tab, news::GoBy { asked.steps });
            return;
        }
        if (handed) {
            tab.session_kept = std::move(asked.session);
            change_engine(tab, kind, true, site);
        }
    } else {
        if (*tab.engine->kind == PageKind::Web)
            tab.session_kept = std::move(asked.session);
        if (!url)
            tab.index = static_cast<std::size_t>(target);
        change_engine(tab, kind, url.has_value(), site);
    }
    if (!url) {
        tell_page(tab, news::Act { news::Act::What::ShowKept });
        sync_address();
        dirty.mark();
        return;
    }
    news::Load& load = *asked.load;
    std::optional<PostedForm> post;
    if (load.form)
        post = PostedForm { std::move(load.form->content_type), std::move(load.form->body), std::move(load.form->origin) };
    Mode const mode = load.how == news::Load::How::Push ? Mode::Push : Mode::Replace;
    SentBy by { load.by.address, load.by.opaque, load.by.referrer };
    if (!handed)
        return queue(index_of(tab), *url, mode, load.https_first, std::move(post), load.typed, std::move(by));
    // (Under the address that was asked for, and no other the page names.)
    net::Url const& there = handed->asked();
    bool const behind = url->scheme == "view-source" || url->scheme == "reader";
    std::optional<net::Url> const asked_for = behind ? net::parse_url(url->serialize_path()) : url;
    bool const same = asked_for && asked_for->serialize(true) == there.serialize(true);
    HandedLoad const how { handed->number(), load.over_http, load.form_sent, load.by_script };
    static_cast<void>(tab.engine->site->is_foreign(handed->from()));
    tab.engine->handed->keep(handed);
    queue(index_of(tab), same ? *url : there, mode, false, std::move(post), load.typed, std::move(by), how);
}

// A file of the reader's, or its source or its text.
bool Browser::Impl::shows_a_file(net::Url const& url)
{
    return url.scheme == "file" || ((url.scheme == "view-source" || url.scheme == "reader") && url.serialize_path().starts_with("file:"));
}

// The window sends a tab there: a file, where it is one, is read for it.
void Browser::Impl::may_show(Tab& tab, net::Url const& url)
{
    Engine* const engine = shows_a_file(url) ? engine_of(tab) : nullptr;
    if (!engine)
        return;
    if (!engine->site)
        engine->reads_files->store(true);
    else if (std::optional<net::Url> const file = url.scheme == "file" ? url : net::parse_url(url.serialize_path()))
        engine->site->send_to(*file);
}

// Whether a page in the process may name an address to the window: a file is
// the reader's to open, and is only the page's where they opened one there.
bool Browser::Impl::may_name(Engine const& engine, net::Url const& url)
{
    if (engine.site)
        return !shows_a_file(url) || engine.site->is() == "file:";
    return !engine.line || engine.kind != PageKind::Web || engine.reads_files->load() || !shows_a_file(url);
}

// The warning stands in the site's place, under its address, and is one of the
// browser's own pages: made from what the window's side was refused, and out
// of reach of the web's pages, so that only the reader goes on past it.
void Browser::Impl::show_warning(Tab& tab, net::Url const& url, asks::GoElsewhere asked)
{
    std::optional<std::string> const error = tab.engine->failures->of(url.host);
    if (*tab.engine->kind != PageKind::Web || !error)
        return;
    HistoryEntry entry;
    entry.url = url;
    entry.final_url = url;
    if (*asked.warning == asks::GoElsewhere::Warning::PlainHttp)
        plain_http_warning(entry, url, *error);
    else
        fail_entry(entry, url, *error);
    std::string const status = entry.error;
    tab.session_kept = std::move(asked.session);
    if (asked.load->how == news::Load::How::Push && !tab.history.empty()) {
        tab.history.resize(tab.index + 1);
        tab.history.push_back(std::move(entry));
        tab.index = tab.history.size() - 1;
    } else if (!tab.history.empty()) {
        tab.history[tab.index] = std::move(entry);
    } else {
        tab.history.push_back(std::move(entry));
        tab.index = 0;
    }
    change_engine(tab, PageKind::Own);
    tab.status = status;
    tell_page(tab, news::Act { news::Act::What::ShowKept });
    if (&tab == active_tab())
        sync_address();
    dirty.mark();
}

std::uint64_t Browser::Impl::tab_id(Tab& tab)
{
    static std::atomic<std::uint64_t> next { 1 };
    if (tab.id == 0)
        tab.id = next.fetch_add(1);
    return tab.id;
}

net::RequestOwner Browser::Impl::owner_of(Tab& tab)
{
    net::RequestOwner owner;
    owner.tab = tab.side ? std::int64_t { -1 } : static_cast<std::int64_t>(tab_id(tab));
    owner.flow = tab.flow;
    // What is asked for ahead of a document that is still arriving is
    // that document's already.
    bool const ahead = tab.navigating && !tab.coming_document.empty();
    owner.document = ahead ? tab.coming_document : tab.document_id;
    if (std::shared_ptr<net::StopWhenGone> const& ends_with = ahead ? tab.coming_requests : tab.requests)
        owner.stop = ends_with->stopper();
    return owner;
}

std::uint64_t Browser::Impl::frame_number(Tab& tab, dom::Element const& container)
{
    auto const [entry, made] = tab.frame_numbers.try_emplace(&container, 0);
    if (made)
        entry->second = ++tab.frames_numbered;
    return entry->second;
}

// --- The public surface --------------------------------------------------------

Browser::Browser(Loader& loader, Theme theme, int width, int height)
    : m_impl(std::make_unique<Impl>(loader, std::move(theme), width, height))
{
    // The reader's preferences for every page are the whole program's: a
    // new shell begins with them as a new profile has them.
    css::set_page_preferences({});
    text::FontManager::instance().set_generic_families({}, {}, {});
    // Downloads are fetched through the session's own loader.
    m_impl->download_manager->set_fetch(download_fetch());
    m_impl->ask_for_sign_ins(false);
}

// What an engine's shell is made with: the loader and the theme of the shell
// it is a tab of, the page's part of the window and the display's scale, the
// engine, and the tab — with the history it came with — it is the page of.
struct Browser::PageOnly {
    Loader& loader;
    Theme const& theme;
    Rect rect;
    float scale;
    Impl::Engine& engine;
    Impl::Tab& tab; // taken
    bool blank;
};

Browser::Browser(PageOnly const& page)
    : m_impl(std::make_unique<Impl>(page.loader, page.theme, page.rect.width, page.rect.height, page.engine, page.scale,
          std::move(page.tab), page.blank))
{
}

Browser::~Browser() = default;

begin::Page Browser::Impl::page_beginning(Tab const& tab, Rect const& rect, bool blank, bool shown) const
{
    begin::Page is;
    is.theme = base_theme;
    is.rect = rect;
    is.scale = scale;
    is.container = tab.container;
    is.history = tab.history;
    is.index = tab.index;
    is.scroll_y = tab.scroll_y;
    is.icon = said_icon(tab.favicon.get());
    is.favicon_key = tab.favicon_key;
    is.id = tab.id;
    is.side = tab.side;
    is.panel = tab.panel;
    is.offscreen = tab.offscreen;
    is.flow = tab.flow;
    is.panel_room = tab.panel_room;
    is.blank = blank;
    is.shown = shown;
    is.window_active = window_active;
    is.window_visible = window_visible;
    is.video_layers = video_layers;
    // (A page in a frame is shown under its page's picture, as one picture.)
    is.in_layers = layered && page_threads && !tab.framed;
    is.script_heap_limit = js_heap_limit;
    is.downloads_directory = downloads_directory;
    is.notifications_available = notifications_available;
    is.containers = containers_told();
    is.caret.blinks = caret_blinks;
    if (caret_blink_fixed)
        is.caret.fixed = news::CaretBlinks::Fixed { caret_blink_fixed->half_ms, caret_blink_fixed->timeout_ms };
    is.spelling = spelling_now();
    is.settings = page_settings_of(settings());
    is.devtools_open = devtools_open;
    is.devtools_height = devtools.height;
    is.find_open = find_open;
    is.find_query = find_query;
    is.zoom_levels = zoom_levels;
    is.default_zoom = default_zoom;
    return is;
}

begin::OwnPages Browser::Impl::own_pages_beginning() const
{
    begin::OwnPages is;
    is.profile_folder = profile_folder;
    is.user_themes_directory = user_themes_directory;
    is.wallpapers_directory = wallpapers_directory;
    is.weather_directory = weather_directory;
    is.theme_gallery = theme_gallery_api;
    is.bookmark_backups_directory = bookmark_backups_directory;
    is.bookmark_sources_home = bookmark_sources_home;
    is.shipped_theme_file = shipped_theme_file;
    is.theme_file_now = theme_file_now;
    is.theme_presets = theme_presets_told();
    is.update = { newer_version, update_checks, update_waits, update_installs };
    is.updates_available = updates_available;
    is.notification_sites = notification_sites;
    for (auto const& [name, rules] : filter_lists)
        is.filters.lists.push_back({ name, rules });
    is.filters.folder = filter_folder;
    is.languages.languages = system_languages;
    is.proxies = { proxy_words.overridden, proxy_words.system };
    return is;
}

void Browser::Impl::begin_as(begin::Page& page, begin::OwnPages& own, Reached& reached)
{
    page_shown = page.shown;
    window_active = page.window_active;
    window_visible = page.window_visible;
    video_layers = page.video_layers;
    in_layers = page.in_layers;
    js_heap_limit = static_cast<std::size_t>(page.script_heap_limit);
    downloads_directory = page.downloads_directory;
    downloads_default = std::move(page.downloads_directory);
    notifications_available = page.notifications_available;
    containers = containers_of(std::move(page.containers));
    caret_blinks = page.caret.blinks;
    if (page.caret.fixed)
        caret_blink_fixed = platform::CaretBlink { page.caret.fixed->half_ms, page.caret.fixed->timeout_ms };
    hear_spelling(page.spelling);
    page_settings = page.settings;
    devtools_open = page.devtools_open;
    devtools.height = page.devtools_height;
    find_open = page.find_open;
    find_query = std::move(page.find_query);
    zoom_levels = std::move(page.zoom_levels);
    default_zoom = page.default_zoom;

    profile_folder = std::move(own.profile_folder);
    user_themes_directory = std::move(own.user_themes_directory);
    wallpapers_directory = std::move(own.wallpapers_directory);
    weather_directory = std::move(own.weather_directory);
    theme_gallery_api = std::move(own.theme_gallery);
    bookmark_backups_directory = std::move(own.bookmark_backups_directory);
    bookmark_sources_home = std::move(own.bookmark_sources_home);
    shipped_theme_file = std::move(own.shipped_theme_file);
    theme_file_now = std::move(own.theme_file_now);
    theme_presets = presets_of(std::move(own.theme_presets));
    newer_version = std::move(own.update.newer_version);
    update_checks = own.update.checks;
    update_waits = own.update.waits;
    update_installs = own.update.installs;
    updates_available = own.updates_available;
    notification_sites = std::move(own.notification_sites);
    filter_lists.clear();
    for (news::FilterList& one : own.filters.lists)
        filter_lists.emplace_back(std::move(one.name), static_cast<std::size_t>(one.rules));
    filter_folder = std::move(own.filters.folder);
    system_languages = std::move(own.languages.languages);
    proxy_words = { own.proxies.overridden, std::move(own.proxies.system) };

    capture_asking = std::make_unique<capture::Asking>(engine_self->away ? engine_self->away->capture() : engine_self->capture);
    moving_frames = std::move(reached.moving_frames);
    loader_kept = std::move(reached.loader);
    worker_threads = reached.worker_threads;
    video_opener = std::move(reached.video_opener);
    clock = std::move(reached.clock);
    wall_clock = std::move(reached.wall_clock);
    unix_clock = std::move(reached.unix_clock);
    local_clock = std::move(reached.local_clock);
    if (reached.history_store) // (a page of the web has an empty one of its own)
        history_store = std::move(reached.history_store);
    site_rules = std::move(reached.site_rules);
    extensions = std::move(reached.extensions);
    if (reached.download_list)
        download_list = std::move(reached.download_list);
    if (reached.download_manager)
        download_manager = std::move(reached.download_manager);
    if (reached.desktop_answers)
        desktop_answers = std::move(reached.desktop_answers);
    file_opener = std::move(reached.file_opener);
    if (reached.settings_store)
        settings_store = std::move(reached.settings_store);
    if (reached.new_tab_store)
        new_tab_store = std::move(reached.new_tab_store);
    if (reached.weather_desk)
        weather_desk = std::move(reached.weather_desk);
    bookmarks = std::move(reached.bookmarks);
    bookmarks_known = bookmarks.changes();
}

std::unique_ptr<Browser> Browser::Impl::make_page(EngineSetup setup, Engine& engine)
{
    std::optional<begin::Page> page = begin::decode_page(setup.page.data(), setup.page.size());
    std::optional<begin::OwnPages> own = begin::decode_own_pages(setup.own_pages.data(), setup.own_pages.size());
    if (!page || !own) {
        // (The window's own code wrote it: a page that begins as nothing
        // says so, and is a blank one.)
        std::cerr << "engine: what a page is to begin as could not be read\n";
        page.emplace();
        page->history.push_back(blank_entry());
        page->blank = true;
        own.emplace();
    }
    Tab tab;
    tab.container = std::move(page->container);
    tab.history = std::move(page->history);
    tab.index = page->index;
    tab.scroll_y = page->scroll_y;
    tab.favicon = read_icon(page->icon).value_or(nullptr);
    tab.favicon_key = std::move(page->favicon_key);
    tab.id = page->id;
    tab.side = page->side;
    tab.framed = std::move(page->framed);
    tab.panel = page->panel;
    tab.offscreen = page->offscreen;
    tab.flow = page->flow;
    tab.panel_room = page->panel_room;
    tab.loads_heard = page->loads_heard;
    tab.loads_begun = page->loads_begun;
    for (asks::GoElsewhere::Area& area : page->session)
        (*tab.session_storage)[std::move(area.origin)].items = std::move(area.items);
    tab.opener_link = std::move(setup.reached.opener_link);
    tab.opened_links = std::move(setup.reached.opened_links);
    auto made = std::unique_ptr<Browser>(
        new Browser(PageOnly { *setup.reached.loader, page->theme, page->rect, page->scale, engine, tab, page->blank }));
    made->m_impl->begin_as(*page, *own, setup.reached);
    for (Tab& one : made->m_impl->tabs)
        made->m_impl->link_up_embedder(one);
    for (Tab const& one : made->m_impl->tabs) {
        made->m_impl->link_up(one.opener_link, true);
        for (std::shared_ptr<bindings::OpenerLink> const& link : one.opened_links)
            made->m_impl->link_up(link, false);
    }
    return made;
}

std::shared_ptr<Browser::Impl::Engine> Browser::Impl::make_engine(Tab const& tab, Rect const& rect, std::optional<PageKind> kind, std::string site)
{
    auto engine = std::make_shared<Engine>();
    if (pages_by_kind && (!tab.side || tab.framed))
        engine->kind = kind ? *kind : tab.current() ? kind_of(tab.current()->url) : PageKind::Web;
    if (engine->kind == PageKind::Web && page_threads && sites_apart()) {
        if (HistoryEntry const* const entry = tab.current(); entry && site.empty())
            site = loading::site_shown(entry->final_url);
        engine->site = std::make_shared<loading::PageSite>(site.empty() ? tab.begins_as : std::move(site));
        engine->handed = std::make_shared<loading::HandedOver>();
    }
    engine->shell = this;
    engine->number = ++engines_made;
    engine->container = tab.container;
    engine->capture->set_devices(capture_devices);
    engine->capture->set_allowed([rules = site_rules, its = engine->site](std::string const& whose, std::string_view permission) {
        return rules->answer(permission, whose) == SiteRules::Answer::Allow && (!its || its->may_speak_for(whose, "a device"));
    });
    // A tab that is the one blank entry every new tab begins as is drawn by
    // the engine as it is made.
    bool const blank = tab.history.size() == 1 && is_about_blank(tab.history.front().url) && !tab.history.front().unloaded
        && tab.history.front().bytes.empty();
    engine->began_blank = blank;
    engine->follows = tab.left.has_value();
    // (A page in a frame is shown when the tab it is in is.)
    Tab const* const front = active_tab();
    engine->shown_told = &tab == front || tab.panel
        || (tab.framed && front && std::any_of(framed_pages.begin(), framed_pages.end(), [&](FramedPage const& page) { return page.tab.get() == &tab && page.within_tab == front->id; }));
    engine->seen->store(engine->shown_told && window_visible);
    engine->bookmarks_told = bookmarks.changes();
    engine->zoom_told = zoom_changes;
    EngineSetup setup;
    begin::Page beginning = page_beginning(tab, rect, blank, engine->shown_told);
    engine->told_of = engine->whose();
    beginning.zoom_levels = zooms_of(*engine);
    for (HistoryEntry& entry : beginning.history) {
        if (engine->may_be_at(entry))
            continue;
        engine->places.push_back(std::move(entry));
        entry = blank_entry();
        entry.elsewhere = engine->places.size();
    }
    beginning.loads_heard = tab.loads_sent;
    beginning.loads_begun = tab.loads_begun;
    beginning.framed = tab.framed;
    if (engine->kind == PageKind::Web)
        beginning.session = tab.session_kept;
    for (Tab::KeptPage const& page : tab.pages_kept) {
        if (engine->kind == PageKind::Web && (!engine->site || page.site == engine->site->is()))
            beginning.pages.push_back(page.is);
    }
    setup.page = begin::encode(beginning);
    begin::OwnPages own = own_pages_beginning();
    if (engine->kind == PageKind::Web) {
        begin::OwnPages of_web;
        of_web.notification_sites = notifications_of(*engine);
        own = std::move(of_web);
    }
    setup.own_pages = begin::encode(own);
    setup.reached = Reached { loader_kept, tab.opener_link, tab.opened_links, moving_frames, worker_threads, video_opener, clock, wall_clock, unix_clock,
        local_clock, history_store, site_rules, extensions, download_list, download_manager, desktop_answers, file_opener, settings_store,
        new_tab_store, weather_desk, bookmarks };
    if (engine->kind == PageKind::Web) {
        // What only the browser's own pages show or change.
        Reached& reached = setup.reached;
        reached.history_store.reset();
        reached.download_list.reset();
        reached.download_manager.reset();
        reached.desktop_answers.reset();
        reached.file_opener = nullptr;
        reached.settings_store.reset();
        reached.new_tab_store.reset();
        reached.weather_desk.reset();
        reached.bookmarks = {};
    } else if (engine->kind == PageKind::Own) {
        // (The windows that a page of the web opened, or that opened it, are
        // its own; the tab has them for when it is back there.)
        setup.reached.opener_link.reset();
        setup.reached.opened_links.clear();
    }
    if (!page_threads) {
        engine->browser = make_page(std::move(setup), *engine);
        return engine;
    }
    // The page's shell is made on the thread that is its own.
    engine->threaded = true;
    loading::Desk::Of whose;
    whose.container = tab.container;
    whose.tab = static_cast<std::int64_t>(tab.id);
    whose.save = [manager = download_manager, list = download_list, container = tab.container](std::string const& referrer,
                     std::function<void(std::uint64_t, std::string)> taken) -> std::shared_ptr<net::BodySink> {
        return manager->directory().empty() ? nullptr : saving_sink(manager, list, referrer, container, std::move(taken));
    };
    whose.failures = engine->failures;
    whose.site = engine->site;
    whose.handed = engine->handed;
    if (engine->site && frames_apart()) {
        engine->frames_handed = std::make_shared<loading::HandedOver>(64);
        whose.frames_handed = engine->frames_handed;
    }
    if (tab.framed && engine->site) {
        // What it asks for is asked for the page of the tab it is in, and
        // what it stores is kept under that tab's site.
        engine->site->set_within(tab.framed->within);
        std::optional<net::Url> under = net::parse_url(tab.framed->within);
        for (FramedPage const& page : framed_pages) {
            if (page.tab.get() != &tab)
                continue;
            for (Tab const& top : tabs) {
                if (top.id == page.within_tab && top.current())
                    under = top.current()->final_url;
            }
        }
        if (under)
            whose.framed_under = std::make_shared<net::Url const>(std::move(*under));
    }
    if (engine->kind == PageKind::Web) {
        whose.reads_files = engine->reads_files;
        if (std::any_of(tab.history.begin(), tab.history.end(), [](HistoryEntry const& entry) { return shows_a_file(entry.url) || shows_a_file(entry.final_url); }))
            engine->reads_files->store(true);
    }
    engine->told_rect = rect;
    engine->told_scale = scale;
    engine->wake_shell = wake_window;
    if (begins_away(tab, *engine) && begin_away(engine, setup, rect, whose))
        return engine;
    setup.reached.loader = loading::asking_loader(loader, errands, std::move(whose), [weak = std::weak_ptr<Engine>(engine)] {
        std::shared_ptr<Engine> const waiting = weak.lock();
        if (!waiting)
            return;
        {
            std::lock_guard<std::mutex> const lock(waiting->mutex);
            waiting->poked = true;
        }
        waiting->wake.notify_one();
    });
    {
        std::lock_guard<std::mutex> const lock(page_wakes->mutex);
        page_wakes->engines.push_back(engine);
    }
    engine->thread.emplace([engine, setup = std::make_shared<EngineSetup>(std::move(setup))] { run_engine(engine, std::move(*setup)); });
    return engine;
}

void Browser::set_pages_in_engines(bool apart)
{
    if (m_impl->pages_in_engines == apart || m_impl->engine_self)
        return;
    // The tabs there are start again, empty: before anything is opened
    // that is the one blank tab a shell begins with.
    std::vector<std::string> containers;
    for (Impl::Tab& tab : m_impl->tabs) {
        containers.push_back(tab.container);
        m_impl->retire(tab);
    }
    m_impl->tabs.clear();
    m_impl->pending.clear();
    m_impl->pending_windows.clear();
    m_impl->pending_closes.clear();
    // Nothing had been opened: what was counted was the blank tab's that
    // is gone, and the tab that takes its place is counted afresh.
    m_impl->profile = Profile {};
    m_impl->retired_profile = Profile {};
    m_impl->pages_in_engines = apart;
    m_impl->active = 0;
    for (std::string& container : containers)
        m_impl->add_blank_tab(std::move(container));
    m_impl->active = 0;
    m_impl->dirty.mark();
}

bool Browser::pages_in_engines() const { return m_impl->pages_in_engines; }

void Browser::set_page_threads(std::function<void()> wake)
{
    m_impl->page_threads = true;
    // Where there is a process for the web's pages (split_off_pages), they are
    // in it, and the browser's own pages are in engines apart from theirs.
    // SASHFOLD_PAGE_PROCESS=1 has them apart where there is none.
    m_impl->pages_away = Impl::pages_split_off();
    char const* const asked = std::getenv("SASHFOLD_PAGE_PROCESS");
    m_impl->pages_by_kind = m_impl->pages_away || (asked && *asked == '1');
    m_impl->dialogs->set_wake(wake);
    m_impl->ask_for_sign_ins(true);
    m_impl->wake_window = std::move(wake);
}

void Browser::set_video_layers(bool apart) { m_impl->video_layers = apart; }

void Browser::set_video_opener(std::function<std::shared_ptr<media::VideoPipeline>(std::string const& codec_id, std::span<std::uint8_t const> codec_private, std::string& error)> opener)
{
    m_impl->video_opener = std::move(opener);
}

bool Browser::page_threads() const { return m_impl->page_threads; }

bool Browser::pages_at_work() const
{
    if (!m_impl->page_threads)
        return false;
    // (One in another process answers in its turn: late if it was at work.)
    auto const asked = std::chrono::steady_clock::now();
    if (m_impl->probe("at_work") && std::chrono::steady_clock::now() - asked > std::chrono::milliseconds(4))
        return true;
    return std::any_of(m_impl->tabs.begin(), m_impl->tabs.end(), [dialogs = m_impl->dialogs](Impl::Tab const& tab) {
        if (!tab.engine || !tab.engine->threaded)
            return false;
        // (One that waits for the reader's answer is not at work.)
        if (dialogs->has_question(tab.engine.get()) || tab.engine->waits_for_sign_in)
            return false;
        {
            std::lock_guard<std::mutex> const lock(tab.engine->mutex);
            if (!tab.engine->jobs.empty())
                return true;
        }
        std::unique_lock<std::mutex> const turn(tab.engine->turn, std::try_to_lock);
        return !turn.owns_lock();
    });
}

std::function<void()> Browser::page_waker() const
{
    return [wakes = m_impl->page_wakes] {
        std::vector<std::shared_ptr<Impl::Engine>> engines;
        {
            std::lock_guard<std::mutex> const lock(wakes->mutex);
            for (std::weak_ptr<Impl::Engine> const& listed : wakes->engines) {
                if (std::shared_ptr<Impl::Engine> engine = listed.lock())
                    engines.push_back(std::move(engine));
            }
        }
        for (std::shared_ptr<Impl::Engine> const& engine : engines) {
            {
                std::lock_guard<std::mutex> const lock(engine->mutex);
                engine->poked = true;
            }
            engine->wake.notify_one();
        }
    };
}

void Browser::set_theme(Theme theme) { m_impl->set_base_theme(std::move(theme)); }

void Browser::open_palette(std::string const& query) { m_impl->open_palette(query); }
bool Browser::menu_open() const
{
    if (std::optional<std::vector<std::string>> const told = m_impl->probe("menu_open"); told && !told->empty())
        return m_impl->menus_open() || !told->front().empty();
    Impl::FrontPage const page = m_impl->front_page();
    return m_impl->menus_open() || (page && page->menu_open());
}

std::string Browser::menu_text() const
{
    if (m_impl->menus.empty()) {
        if (std::optional<std::vector<std::string>> const told = m_impl->probe("menu_text"); told && !told->empty())
            return told->front();
    }
    // The shell's own menu, else the one the page in front has open.
    if (Impl::FrontPage const page = m_impl->front_page(); page && m_impl->menus.empty())
        return page->menu_text();
    return m_impl->menu_text();
}

std::vector<std::string> Browser::menu_labels() const
{
    std::vector<std::string> labels;
    if (m_impl->menus.empty())
        return labels;
    for (Impl::MenuItem const& item : m_impl->menus.back().items)
        labels.push_back(item.separator() ? "-" : item.label);
    return labels;
}

bool Browser::choose_menu_item(std::string const& label)
{
    if (m_impl->menus.empty()) {
        if (std::optional<std::vector<std::string>> const told = m_impl->probe("choose_menu_item", { label }); told && !told->empty())
            return !told->front().empty();
    }
    if (m_impl->front_page() && m_impl->menus.empty()) {
        bool chosen = false;
        m_impl->call_front([&chosen, &label](Browser& page) { chosen = page.choose_menu_item(label); });
        return chosen;
    }
    return m_impl->choose_menu_item(label);
}
void Browser::open_main_menu() { m_impl->open_main_menu(); }
bool Browser::main_menu_open() const { return m_impl->main_menu_open; }
bool Browser::palette_open() const { return m_impl->palette_open; }
std::string Browser::palette_selection() const { return m_impl->palette_selection(); }
void Browser::set_theme_presets(std::vector<ThemePreset> presets)
{
    m_impl->theme_presets = std::move(presets);
    m_impl->tell_theme_presets();
}
std::optional<std::string> Browser::take_theme_request()
{
    std::optional<std::string> request = std::move(m_impl->theme_request);
    m_impl->theme_request.reset();
    return request;
}

bool Browser::hardware_video_decoding() const { return media::hardware_video_decoding(); }

void Browser::open_settings() { m_impl->open_settings(); }
void Browser::clear_for_close() { m_impl->clear_for_close(); }
Settings Browser::settings() const { return m_impl->settings(); }
std::uint64_t Browser::settings_changes() const { return m_impl->settings_store->changes(); }
void Browser::set_theme_files(std::string shipped, std::string now)
{
    m_impl->shipped_theme_file = std::move(shipped);
    m_impl->theme_file_now = std::move(now);
}
void Browser::set_profile_folder(std::string folder)
{
    m_impl->profile_folder = std::move(folder);
    m_impl->tell_pages(news::Place { news::Place::What::Profile, m_impl->profile_folder });
}
void Browser::set_filter_lists(std::vector<std::pair<std::string, std::size_t>> lists, std::string folder)
{
    m_impl->filter_lists = std::move(lists);
    m_impl->filter_folder = std::move(folder);
    news::FilterLists told { {}, m_impl->filter_folder };
    for (auto const& [name, rules] : m_impl->filter_lists)
        told.lists.push_back({ name, rules });
    m_impl->tell_pages(told);
}
void Browser::set_updates_available(bool available)
{
    m_impl->updates_available = available;
    m_impl->tell_pages(news::UpdatesAvailable { available });
}
void Browser::set_system_languages(std::vector<std::string> languages)
{
    if (languages.empty())
        return;
    m_impl->system_languages = std::move(languages);
    m_impl->use_languages();
    m_impl->tell_pages(news::SystemLanguages { m_impl->system_languages });
}
void Browser::set_system_proxy(net::ProxyConfig config)
{
    m_impl->system_proxy = std::move(config);
    m_impl->use_proxy();
    m_impl->tell_proxy_words();
}
void Browser::set_proxy_override(std::optional<net::ProxyConfig> config)
{
    m_impl->proxy_override = std::move(config);
    m_impl->use_proxy();
    m_impl->tell_proxy_words();
}
std::uint64_t Browser::containers_changes() const { return m_impl->containers_changes; }
std::vector<std::string> Browser::take_removed_containers() { return std::exchange(m_impl->containers_removed, {}); }

Theme const& Browser::theme() const { return m_impl->theme; }
std::vector<std::string> const& Browser::theme_problems() const { return m_impl->theme_problems; }

void Browser::set_scale(float scale)
{
    float const clamped = std::clamp(scale, 0.5f, 8.0f);
    if (!(scale > 0) || clamped == m_impl->scale)
        return;
    m_impl->close_menus(); // hung from a point of the old geometry
    m_impl->tell_pages(news::CloseMenus {});
    m_impl->scale = clamped;
    m_impl->theme = m_impl->base_theme.scaled(clamped);
    // Nothing is laid out here: see resize().
    m_impl->dirty.mark();
}

float Browser::scale() const { return m_impl->scale; }

void Browser::set_downloads_wake(std::function<void()> wake)
{
    if (!m_impl->engine_self)
        m_impl->download_manager->set_on_change(std::move(wake));
}
bool Browser::downloads_busy() const { return m_impl->download_manager->busy(); }
bool Browser::downloads_stopping() const { return m_impl->download_manager->stopping(); }
void Browser::set_download_fetch(DownloadManager::Fetch fetch)
{
    if (!m_impl->engine_self)
        m_impl->download_manager->set_fetch(std::move(fetch));
}
DownloadManager::Fetch Browser::download_fetch()
{
    return [loader = &m_impl->loader](DownloadManager::Request const& request, std::shared_ptr<net::BodySink> const& sink) {
        return loader->download(request.url, request.referrer, request.headers, sink, request.container);
    };
}
void Browser::set_download_retries(int count, int first_wait_ms) { m_impl->download_manager->set_retries(count, first_wait_ms); }
void Browser::set_downloads_refresh_ms(int milliseconds) { Impl::downloads_refresh_ms.store(std::max(0, milliseconds)); }

void Browser::set_downloads_directory(std::string directory)
{
    // The desktop's folder, or the one a run was started with: where files
    // go unless the reader's settings name another.
    m_impl->downloads_default = std::move(directory);
    m_impl->use_downloads_directory();
}

void Browser::set_js_heap_limit(std::size_t bytes)
{
    m_impl->js_heap_limit = bytes;
    m_impl->tell_pages(news::ScriptHeapLimit { bytes });
}

void Browser::set_update_notice(std::string newer_version, bool checks, bool waits, bool installs)
{
    m_impl->newer_version = newer_version;
    m_impl->update_checks = checks;
    m_impl->update_waits = waits && !newer_version.empty();
    m_impl->update_installs = installs;
    m_impl->tell_pages(news::UpdateNotice { newer_version, checks, waits, installs });
}

void Browser::set_file_chooser(FileChooserFactory factory)
{
    m_impl->file_chooser = std::move(factory);
}

bool Browser::file_chooser_open() const
{
    return m_impl->open_chooser.has_value();
}

std::optional<std::string> Browser::builtin_chooser_shows() const
{
    if (!m_impl->builtin_chooser)
        return std::nullopt;
    return m_impl->builtin_chooser->folder() + " | " + m_impl->builtin_chooser->rows_text();
}

bool Browser::builtin_chooser_reading() const
{
    return m_impl->builtin_chooser && m_impl->builtin_chooser->reading();
}

void Browser::set_security_key_transport(std::shared_ptr<auth::Transport> transport, std::function<void()> wake)
{
    m_impl->key_settings.set_transport(transport, wake);
    m_impl->security_keys->set_transport(std::move(transport));
    m_impl->security_keys->set_wake(std::move(wake));
}

std::string Browser::key_sheet_shows() { return m_impl->front_key_sheet() ? m_impl->key_sheet.shows() : std::string(); }

std::string Browser::key_sheet_focus() { return m_impl->front_key_sheet() ? m_impl->key_sheet.focus_name() : std::string("none"); }

std::optional<Rect> Browser::key_sheet_button(std::string_view name)
{
    return m_impl->front_key_sheet() ? m_impl->key_sheet.button(name) : std::nullopt;
}

std::optional<Rect> Browser::key_sheet_account(std::size_t index)
{
    return m_impl->front_key_sheet() ? m_impl->key_sheet.account_row(index) : std::nullopt;
}

bool Browser::tab_has_key_request(std::size_t index) const
{
    return index < m_impl->tabs.size() && m_impl->security_keys->has_request(Impl::key_owner(m_impl->tabs[index]));
}

std::size_t Browser::security_key_requests() const { return m_impl->security_keys->active(); }

std::string Browser::key_settings_shows() { return m_impl->key_settings_up() ? m_impl->key_settings.shows() : std::string(); }

std::string Browser::key_settings_focus() { return m_impl->key_settings_up() ? m_impl->key_settings.focus_name() : std::string("none"); }

std::optional<Rect> Browser::key_settings_box(std::string_view name, std::optional<std::size_t> row)
{
    if (!m_impl->key_settings_up())
        return std::nullopt;
    return row ? m_impl->key_settings.row(*row) : m_impl->key_settings.button(name);
}

void Browser::set_builtin_chooser_folder(std::string folder)
{
    m_impl->builtin_chooser_folder = std::move(folder);
}

bool Browser::notices_coming() const
{
    return !m_impl->waiting_notices.empty();
}

void Browser::set_on_raise_window(std::function<void(std::string const& token)> raise)
{
    m_impl->raise_window = std::move(raise);
}

void Browser::set_notifier(platform::Notifier* notifier)
{
    m_impl->notifier = notifier;
    m_impl->hear_notifier();
}

void Browser::set_capture_devices(std::shared_ptr<platform::CaptureDevices> devices, bool watch)
{
    m_impl->capture_devices = std::move(devices);
    m_impl->capture_watch.reset();
    if (watch) {
        m_impl->capture_watch = platform::watch_capture_devices([moved = m_impl->capture_moved, waker = m_impl->wake_window] {
            moved->store(true);
            if (waker)
                waker();
        });
    }
    auto const give = [this](Impl::Tab const& tab) {
        if (tab.engine)
            tab.engine->capture->set_devices(m_impl->capture_devices);
    };
    for (Impl::Tab const& tab : m_impl->tabs)
        give(tab);
    for (Impl::SidePage const& side : m_impl->side_pages)
        give(*side.tab);
}

std::string Browser::tab_recording(std::size_t index) const
{
    return index < m_impl->tabs.size() ? Impl::recording_words(m_impl->tabs[index].recording) : std::string();
}

void Browser::set_notification_sites(std::map<std::string, bool> sites)
{
    m_impl->notification_sites = std::move(sites);
    m_impl->tell_notification_sites();
}

std::map<std::string, bool> const& Browser::notification_sites() const
{
    return m_impl->notification_sites;
}

void Browser::set_on_notification_sites_changed(std::function<void()> changed)
{
    m_impl->on_notification_sites_changed = std::move(changed);
}

std::string Browser::editor_misspellings()
{
    if (std::optional<std::vector<std::string>> const told = m_impl->probe("editor_misspellings"); told && !told->empty())
        return told->front();
    if (Impl::FrontPage const page = m_impl->front_page())
        return page->editor_misspellings();
    Impl::Tab* const tab = m_impl->active_tab();
    if (!tab)
        return {};
    m_impl->refresh_editor_spelling(*tab);
    std::string words;
    for (Impl::Tab::EditorMisspelling const& wrong : tab->editor_misspelled)
        words += (words.empty() ? "" : " ") + Impl::utf8_of(wrong.word);
    return words;
}

std::string Browser::question_focus() const
{
    std::optional<int> const at = m_impl->question_focus;
    return !at ? "none" : *at == 0 ? "allow" : *at == 1 ? "block" : "close";
}

std::chrono::milliseconds Browser::question_wait() { return m_impl->question_wait(); }

std::string Browser::question() const
{
    if (!m_impl->access_asks.empty()) {
        std::string words = m_impl->access_asks.front().name + " asks for permission to: ";
        for (std::size_t i = 0; i < m_impl->access_asks.front().lines.size(); ++i)
            words += (i ? "; " : "") + m_impl->access_asks.front().lines[i];
        return words;
    }
    if (Impl::Tab const* const tab = m_impl->active_tab()) {
        if (Impl::CaptureQuestion const* const asked = m_impl->capture_question(*tab))
            return Impl::site_shown(asked->site) + Impl::capture_words(asked->ask, false);
    }
    std::string const site = notification_question();
    return site.empty() ? site : site + " wants to show notifications";
}

std::string Browser::question_refusal() const { return std::string(m_impl->refusal_label()); }

void Browser::answer_question(std::optional<bool> answer) { m_impl->answer_question(answer); }

void Browser::note_reader_act() { m_impl->note_activation(); }

void Browser::plan_access_answers(std::optional<bool> answer) { m_impl->planned_access = answer; }

std::string Browser::notification_question() const
{
    Impl::Tab const* const tab = m_impl->active_tab();
    std::string const* const site = tab ? m_impl->notification_question(*tab) : nullptr;
    return site ? Impl::site_shown(*site) : std::string();
}

void Browser::answer_notification_question(std::optional<bool> allowed)
{
    m_impl->answer_notification_question(m_impl->active, allowed);
}

void Browser::set_worker_threads(bindings::WorkerThreads* threads)
{
    m_impl->worker_threads = threads;
    m_impl->tell_pages([threads](Browser& page) { page.set_worker_threads(threads); });
}

void Browser::set_extensions_directory(std::string directory)
{
    m_impl->extensions->set_directory(std::move(directory));
}
std::shared_ptr<ext::Store> Browser::extension_store() const { return m_impl->extensions; }
std::string Browser::extension_buttons() const
{
    std::string out;
    std::uint64_t const front = m_impl->front_tab_for_extensions();
    for (Impl::ExtensionButton const& button : m_impl->extension_buttons) {
        if (!out.empty())
            out += " | ";
        out += button.title_for(front);
        if (std::string const badge = m_impl->badge_text(button, front); !badge.empty())
            out += "[" + badge + "]";
        if (!button.enabled_for(front))
            out += " (off)";
    }
    return out;
}
void Browser::press_extension_button(std::size_t index) { m_impl->press_extension_button(index); }
void Browser::address_panel(bool on) { m_impl->address_panel = on; }
bool Browser::toggle_side_panel(std::size_t index)
{
    bool const done = m_impl->toggle_dock(index);
    m_impl->dirty.mark();
    return done;
}
void Browser::address_side_panel(bool on) { m_impl->address_dock = on; }
std::string Browser::side_panel() const
{
    Impl::Tab const* const tab = m_impl->dock_tab();
    if (!tab)
        return {};
    Rect const rect = m_impl->dock_page_rect(m_impl->layout_chrome());
    std::string out = m_impl->dock->title + ":";
    if (tab->current() && !tab->current()->title.empty())
        out += " " + tab->current()->title;
    return out + " " + std::to_string(rect.width) + "x" + std::to_string(rect.height) + (m_impl->dock_current() ? "" : " (not shown yet)");
}
std::string Browser::extension_panel() const
{
    Impl::Tab const* const tab = m_impl->panel_tab();
    if (!tab)
        return {};
    std::optional<ext::Installed> const installed = m_impl->extensions->find(m_impl->panel->extension);
    std::string out = installed ? installed->name : m_impl->panel->extension;
    if (!m_impl->panel->settled)
        return out + " (not shown yet)";
    Rect const rect = m_impl->panel_page_rect(m_impl->layout_chrome());
    return out + " " + std::to_string(rect.width) + "x" + std::to_string(rect.height) + " at " + std::to_string(rect.x) + "," + std::to_string(rect.y);
}

void Browser::set_wallpapers_directory(std::string directory)
{
    m_impl->wallpapers_directory = std::move(directory);
    m_impl->tell_pages(news::Place { news::Place::What::Wallpapers, m_impl->wallpapers_directory });
}

void Browser::set_weather_directory(std::string directory)
{
    m_impl->weather_directory = std::move(directory);
    m_impl->tell_pages(news::Place { news::Place::What::Weather, m_impl->weather_directory });
}

std::optional<std::string> Browser::take_weather_question() { return m_impl->weather_desk->take_question(); }
void Browser::answer_weather(std::optional<std::string> body) { m_impl->weather_desk->answer(std::move(body), m_impl->unix_now()); }

void Browser::set_user_themes_directory(std::string directory)
{
    {
        // (A page's thread reads it as a theme comes: answer_at_door.)
        std::lock_guard<std::mutex> const lock(m_impl->stores_mutex);
        m_impl->user_themes_directory = std::move(directory);
    }
    m_impl->tell_pages(news::Place { news::Place::What::UserThemes, m_impl->user_themes_directory });
}

void Browser::set_theme_gallery_source(std::string address)
{
    m_impl->theme_gallery_api = std::move(address);
    m_impl->tell_pages(news::Place { news::Place::What::ThemeGallery, m_impl->theme_gallery_api });
}

void Browser::resize(int width, int height)
{
    // The size is taken, and that is all: no tab is laid out and no frame is
    // made. A window being dragged goes through dozens of sizes a second,
    // and a page laid out for each — every tab's, as this once did — is a
    // window that answers nothing for as long as the queue of sizes lasts.
    // The tab in front is laid out for the size there is when the next
    // frame is asked for (frame, ensure_fresh); the others when shown.
    if (std::max(width, 1) == m_impl->width && std::max(height, 1) == m_impl->height)
        return;
    m_impl->close_menus(); // hung from a point of the old geometry
    m_impl->tell_front(news::CloseMenus {});
    m_impl->width = std::max(width, 1);
    m_impl->height = std::max(height, 1);
    m_impl->dirty.mark();
}

int Browser::width() const { return m_impl->width; }
int Browser::height() const { return m_impl->height; }

void Browser::mouse_move(int x, int y) { m_impl->mouse_move(x, y); }
void Browser::drag_enter(int x, int y, std::vector<std::string> const& formats, DragReader read, DragAnswer answer)
{
    m_impl->os_drag_enter(x, y, formats, std::move(read), std::move(answer));
}
void Browser::set_drag_out(DragOutStarter start) { m_impl->drag_out_starter = std::move(start); }
void Browser::drag_out_ended(std::string const& effect) { m_impl->drag_out_ended(effect); }
void Browser::drag_move(int x, int y) { m_impl->os_drag_move(x, y); }
void Browser::drag_leave() { m_impl->os_drag_leave(); }
bool Browser::drag_drop(int x, int y) { return m_impl->os_drag_drop(x, y); }
void Browser::mouse_down(int x, int y, int button, platform::Modifiers modifiers)
{
    m_impl->caret_rests();
    m_impl->end_tab_cycle();
    m_impl->mouse_down(x, y, button, modifiers);
}
void Browser::mouse_up(int, int, int button) { m_impl->mouse_up(button); }

void Browser::wheel(int x, int y, int notches, platform::Modifiers modifiers)
{
    // Over an extension's popup the wheel is its page's.
    if (Impl::Tab* const its = m_impl->on_panel(x, y) ? m_impl->panel_tab() : nullptr) {
        auto const [px, py] = m_impl->to_panel(x, y);
        m_impl->tell_page(*its, news::Wheel { px, py, notches, Impl::held_keys(modifiers), std::nullopt });
        m_impl->dirty.mark();
        return;
    }
    // Over its side panel the same; over the panel's strip it is nobody's.
    if (m_impl->dock) {
        ChromeLayout const c = m_impl->layout_chrome();
        if (c.dock.contains(x, y)) {
            if (Impl::Tab* const its = m_impl->dock_page_rect(c).contains(x, y) ? m_impl->dock_tab() : nullptr) {
                auto const [px, py] = m_impl->to_dock(c, x, y);
                m_impl->tell_page(*its, news::Wheel { px, py, notches, Impl::held_keys(modifiers), std::nullopt });
                m_impl->dirty.mark();
            }
            return;
        }
    }
    if (m_impl->builtin_chooser) {
        m_impl->builtin_chooser->layout(m_impl->layout_chrome().content, m_impl->chooser_look());
        m_impl->builtin_chooser->wheel(x, y, notches);
        m_impl->dirty.mark();
        return;
    }
    if (m_impl->over_downloads_panel(x, y))
        return;
    if (m_impl->picker_placed()) {
        if (m_impl->open_picker->picker->bounds().contains(x, y) && m_impl->open_picker->picker->wheel(x, y, notches))
            m_impl->picker_acted();
        return;
    }
    m_impl->update_hover(x, y);
    if (!m_impl->menus.empty()) {
        // An open menu holds the pointer: nothing under it moves, and a
        // menu longer than its box scrolls.
        if (m_impl->hover == Impl::Hover::MenuRow || m_impl->hover == Impl::Hover::Menu || m_impl->hover == Impl::Hover::MenuScroll)
            m_impl->scroll_menu(m_impl->hover_level, -3 * notches);
        return;
    }
    if (modifiers.ctrl) {
        // With Ctrl held the wheel zooms the page, unless the page takes it.
        if (m_impl->pages_in_engines) {
            if (m_impl->page_rect().contains(x, y)) {
                auto const [px, py] = m_impl->to_page(x, y);
                m_impl->tell_front(news::ZoomAt { px, py, notches, false });
            }
        } else if (m_impl->layout_chrome().content.contains(x, y)) {
            m_impl->zoom_wheel_at(x, y, notches);
        }
        return;
    }
    if (m_impl->pages_in_engines) {
        if (m_impl->page_rect().contains(x, y)) {
            auto const [px, py] = m_impl->to_page(x, y);
            std::uint64_t const step = m_impl->note_wheel(m_impl->may_scroll_ahead(px, py) ? -notches * m_impl->theme.scroll_step : 0, px, py);
            m_impl->tell_front(news::Wheel { px, py, notches, {}, step });
        }
        return;
    }
    if (m_impl->layout_chrome().content.contains(x, y))
        m_impl->wheel_at(x, y, notches);
    m_impl->refresh_hover();
}

void Browser::scroll_pixels(int x, int y, int dx, int dy, platform::Modifiers modifiers)
{
    static_cast<void>(dx); // the page scrolls vertically only, as the wheel does
    if (m_impl->over_downloads_panel(x, y))
        return;
    m_impl->update_hover(x, y);
    if (!m_impl->menus.empty()) {
        // An open menu holds the pointer, and one longer than its box is
        // scrolled by whole rows, as the pixels add up to them.
        if (m_impl->hover == Impl::Hover::MenuRow || m_impl->hover == Impl::Hover::Menu || m_impl->hover == Impl::Hover::MenuScroll) {
            m_impl->menu_scroll_pixels += dy;
            int const row = std::max(1, m_impl->menu_row_height());
            int const rows = m_impl->menu_scroll_pixels / row;
            m_impl->menu_scroll_pixels -= rows * row;
            if (rows != 0)
                m_impl->scroll_menu(m_impl->hover_level, rows);
        }
        return;
    }
    if (modifiers.ctrl) {
        if (m_impl->pages_in_engines) {
            if (m_impl->page_rect().contains(x, y)) {
                auto const [px, py] = m_impl->to_page(x, y);
                m_impl->tell_front(news::ZoomAt { px, py, dy, true });
            }
        } else if (m_impl->layout_chrome().content.contains(x, y)) {
            m_impl->zoom_scroll_at(x, y, dy);
        }
        return;
    }
    if (m_impl->pages_in_engines) {
        if (m_impl->page_rect().contains(x, y)) {
            auto const [px, py] = m_impl->to_page(x, y);
            std::uint64_t const step = m_impl->note_wheel(m_impl->may_scroll_ahead(px, py) ? dy : 0, px, py);
            m_impl->tell_front(news::ScrollPixels { px, py, dx, dy, step });
        }
        return;
    }
    if (m_impl->layout_chrome().content.contains(x, y))
        if (m_impl->wheel_to_page(x, y, dx, dy))
            m_impl->scroll_pixels_at(x, y, dy);
    m_impl->refresh_hover();
}

void Browser::key_down(platform::KeyEvent const& key)
{
    // An extension's popup has the keys while it is open.
    if (m_impl->panel_tab()) {
        m_impl->panel_key(key);
        return;
    }
    // A side panel that was pressed last has the keys that are no command
    // of the window's.
    if (m_impl->dock_takes(key)) {
        m_impl->dock_key(key);
        return;
    }
    m_impl->caret_rests();
    if (!(key.ctrl && key.key == platform::Key::Tab))
        m_impl->end_tab_cycle();
    m_impl->key_down(key);
}
void Browser::text_input(char32_t code_point)
{
    if (Impl::Tab* const its = m_impl->panel_tab()) {
        m_impl->tell_page(*its, news::Typed { code_point });
        m_impl->dirty.mark();
        return;
    }
    if (Impl::Tab* const its = m_impl->dock && m_impl->dock->keys ? m_impl->dock_tab() : nullptr) {
        m_impl->tell_page(*its, news::Typed { code_point });
        m_impl->dirty.mark();
        return;
    }
    m_impl->caret_rests();
    m_impl->text_input(code_point);
}
void Browser::preedit(std::string const& text)
{
    if (Impl::Tab* const its = m_impl->panel_tab()) {
        m_impl->tell_page(*its, news::Composed { text, false });
        m_impl->dirty.mark();
        return;
    }
    if (Impl::Tab* const its = m_impl->dock && m_impl->dock->keys ? m_impl->dock_tab() : nullptr) {
        m_impl->tell_page(*its, news::Composed { text, false });
        m_impl->dirty.mark();
        return;
    }
    m_impl->caret_rests();
    m_impl->set_preedit(text);
}
void Browser::commit_text(std::string const& text)
{
    if (Impl::Tab* const its = m_impl->panel_tab()) {
        m_impl->tell_page(*its, news::Composed { text, true });
        m_impl->dirty.mark();
        return;
    }
    if (Impl::Tab* const its = m_impl->dock && m_impl->dock->keys ? m_impl->dock_tab() : nullptr) {
        m_impl->tell_page(*its, news::Composed { text, true });
        m_impl->dirty.mark();
        return;
    }
    m_impl->caret_rests();
    m_impl->commit_text(text);
}
std::optional<Rect> Browser::text_input_area() const { return m_impl->text_input_area(); }

void Browser::set_window_controls(bool shown)
{
    if (m_impl->window_controls == shown)
        return;
    m_impl->window_controls = shown;
    m_impl->refresh_hover();
    m_impl->dirty.mark();
}

bool Browser::window_controls() const { return m_impl->window_controls; }

std::size_t Browser::framed_pages() const { return m_impl->framed_pages.size(); }

std::size_t Browser::page_processes() const
{
    std::set<std::shared_ptr<Impl::WebProcess>> all;
    for (Impl::Tab const& tab : m_impl->tabs) {
        if (std::shared_ptr<Impl::WebProcess> process = tab.engine ? tab.engine->process.lock() : nullptr)
            all.insert(std::move(process));
    }
    return all.size();
}

std::optional<std::string> Browser::page_site() const
{
    Impl::Tab const* const tab = m_impl->active_tab();
    return tab && tab->engine && tab->engine->site ? std::optional(tab->engine->site->is()) : std::nullopt;
}

std::string Browser::given_as(std::string const& address)
{
    if (std::optional<std::vector<std::string>> const told = m_impl->probe("given_as", { address }); told && !told->empty())
        return told->front();
    std::string given;
    if (m_impl->front_page()) {
        m_impl->call_front([&given, &address](Browser& page) { given = page.given_as(address); });
        return given;
    }
    std::optional<net::Url> const url = net::parse_url(address);
    if (!url || !m_impl->engine_self)
        return given;
    auto const note = [&given](bool is, char const* what) {
        if (is)
            given += std::string(given.empty() ? "" : " ") + what;
    };
    std::string const origin = url->serialize_origin();
    note(std::holds_alternative<door::AreaIs>(m_impl->ask_door(door::OpenArea { origin })), "storage");
    note(std::holds_alternative<door::CookiesAre>(m_impl->ask_door(door::CookiesOf { address, std::nullopt })), "cookies");
    note(std::holds_alternative<door::PermissionIs>(m_impl->ask_door(door::SitePermission { "camera", origin })), "permission");
    note(std::holds_alternative<door::SecretIs>(m_impl->ask_door(door::CaptureSecret { origin })), "devices");
    note(std::holds_alternative<door::Done>(m_impl->ask_door(door::NameVisit { address, "Renamed" })), "title");
    return given;
}

void Browser::pretend_to_be_at(std::string const& address)
{
    if (m_impl->probe("pretend_to_be_at", { address }))
        return;
    if (m_impl->front_page()) {
        m_impl->call_front([&address](Browser& page) { page.pretend_to_be_at(address); });
        return;
    }
    Impl::Tab* const tab = m_impl->active_tab();
    HistoryEntry* const entry = tab ? tab->current() : nullptr;
    if (std::optional<net::Url> const url = net::parse_url(address); url && entry) {
        entry->final_url = *url;
        m_impl->dirty.mark();
    }
}

Browser::WindowRequest Browser::take_window_request()
{
    WindowRequest const request = m_impl->window_request;
    m_impl->window_request = WindowRequest::None;
    return request;
}

void Browser::set_spell_service(std::shared_ptr<SpellService> spell)
{
    {
        std::lock_guard<std::mutex> const lock(m_impl->stores_mutex);
        m_impl->spell = std::move(spell);
    }
    m_impl->spell_seen = 0;
    ++m_impl->spell_services;
    m_impl->tell_spelling();
    m_impl->dirty.mark();
}

void Browser::set_caret_blinks(bool blinks, std::optional<platform::CaretBlink> fixed)
{
    m_impl->caret_blinks = blinks;
    m_impl->caret_blink_fixed = fixed;
    news::CaretBlinks told { blinks, std::nullopt };
    if (fixed)
        told.fixed = { fixed->half_ms, fixed->timeout_ms };
    m_impl->tell_pages(told);
    m_impl->dirty.mark();
}

void Browser::set_window_active(bool active)
{
    if (m_impl->window_active == active)
        return;
    m_impl->window_active = active;
    m_impl->tell_pages(news::WindowActive { active });
    m_impl->dirty.mark();
}

bool Browser::window_active() const { return m_impl->window_active; }

void Browser::set_window_visible(bool visible)
{
    if (m_impl->window_visible == visible)
        return;
    m_impl->window_visible = visible;
    // (What plays a page's pictures apart from its painting hears at once.)
    for (Impl::Tab& tab : m_impl->tabs) {
        if (tab.engine)
            tab.engine->set_seen(visible && tab.engine->shown_told);
    }
    m_impl->tell_pages(news::WindowVisible { visible });
    if (!visible)
        return;
    // Shown again: a picture that moves goes on from the frame it stopped
    // on, its clock started afresh at the next paint — it does not play
    // back the time it was out of sight — and the whole frame is painted.
    for (Impl::ThemeLayers* const surface :
        { &m_impl->frame_pictures, &m_impl->toolbar_pictures, &m_impl->tab_background_pictures }) {
        for (Impl::ThemeLayers::Layer& layer : surface->layers)
            layer.next_frame_at = -1;
    }
    m_impl->dirty.mark();
}

bool Browser::window_visible() const { return m_impl->window_visible; }

std::string Browser::bookmarks_json() const { return m_impl->bookmarks.to_json(); }
std::uint64_t Browser::bookmarks_changes() const { return m_impl->bookmarks.changes(); }

bool Browser::restore_bookmarks(std::string_view json)
{
    std::optional<Bookmarks> read = Bookmarks::from_json(json);
    if (!read)
        return false;
    m_impl->bookmarks = std::move(*read);
    m_impl->refresh_hover();
    m_impl->dirty.mark();
    return true;
}

void Browser::bookmark_page() { m_impl->bookmark_page(); }

std::size_t Browser::import_bookmarks_html(std::string_view html)
{
    std::size_t const came = m_impl->bookmarks.import_netscape_html(html);
    m_impl->refresh_hover();
    m_impl->dirty.mark();
    return came;
}

void Browser::set_bookmark_backups_directory(std::string directory)
{
    m_impl->bookmark_backups_directory = std::move(directory);
    m_impl->tell_pages(news::Place { news::Place::What::BookmarkBackups, m_impl->bookmark_backups_directory });
}

void Browser::set_bookmark_sources_home(std::string home)
{
    m_impl->bookmark_sources_home = std::move(home);
    m_impl->tell_pages(news::Place { news::Place::What::BookmarkSources, m_impl->bookmark_sources_home });
}

std::vector<std::string> Browser::bookmarks_bar_titles() const
{
    ChromeLayout const c = m_impl->layout_chrome();
    std::vector<std::string> titles;
    for (std::uint64_t const id : c.bookmark_ids) {
        if (BookmarkNode const* const node = m_impl->bookmarks.find(id))
            titles.push_back(node->separator ? std::string("-") : node->folder ? "[" + Impl::bookmark_label(*node) + "]" : Impl::bookmark_label(*node));
    }
    if (!c.bookmarks_overflow.is_empty())
        titles.push_back("\xc2\xbb");
    return titles;
}

std::string Browser::bookmark_carry_text() const
{
    return m_impl->carry_text();
}

std::string Browser::bookmarks_text() const
{
    std::function<std::string(std::vector<BookmarkNode> const&)> const list = [&](std::vector<BookmarkNode> const& nodes) {
        std::string out;
        for (BookmarkNode const& node : nodes) {
            if (!out.empty())
                out += " | ";
            if (node.separator)
                out += "-";
            else if (node.folder)
                out += "[" + Impl::bookmark_label(node) + (node.children.empty() ? "" : ": " + list(node.children)) + "]";
            else
                out += Impl::bookmark_label(node);
        }
        return out;
    };
    std::string const other = list(m_impl->bookmarks.other().children);
    return list(m_impl->bookmarks.bar().children) + (other.empty() ? "" : " ; " + other);
}

std::vector<int> Browser::bookmarks_bar_widths() const
{
    ChromeLayout const c = m_impl->layout_chrome();
    std::vector<int> widths;
    for (Rect const& item : c.bookmark_items)
        widths.push_back(item.width);
    return widths;
}


void Browser::navigate(std::string const& typed) { m_impl->navigate(typed); }
void Browser::open(net::Url const& url) { m_impl->open(url); }
void Browser::open_in_new_tab(net::Url const& url) { m_impl->open_in_new_tab(url); }
void Browser::back() { m_impl->go(-1); }
void Browser::forward() { m_impl->go(+1); }
void Browser::reload() { m_impl->reload(); }
void Browser::go_home() { m_impl->go_home(); }
void Browser::desktop_appearance_changed()
{
    m_impl->use_page_looks(m_impl->settings());
}
void Browser::stop() { m_impl->stop_loading(m_impl->active); }
int Browser::zoom_percent() const
{
    Impl::Tab const* const tab = m_impl->active_tab();
    return tab ? m_impl->zoom_percent(*tab) : m_impl->default_zoom;
}
void Browser::step_zoom(int direction) { m_impl->step_zoom(direction); }

std::vector<std::string> Browser::profile_files()
{
    return { "zoom.json", "history.json", "settings.json", "newtab.json", "weather.json", "downloads.json", "site-permissions.json", "capture-names.json", "certificate-exceptions.json",
        "extensions.json" };
}
std::string Browser::profile_file(std::string_view name) const
{
    if (name == "zoom.json")
        return m_impl->zoom_json();
    if (name == "history.json")
        return m_impl->history_store->json();
    if (name == "settings.json")
        return m_impl->settings_store->json();
    if (name == "newtab.json")
        return m_impl->new_tab_store->json();
    if (name == "weather.json")
        return m_impl->weather_desk->json();
    if (name == "downloads.json")
        return m_impl->download_list->json();
    if (name == "site-permissions.json")
        return m_impl->site_rules->permissions_json();
    if (name == "capture-names.json")
        return m_impl->site_rules->capture_secrets_json();
    if (name == "certificate-exceptions.json")
        return m_impl->site_rules->certificates_json();
    if (name == "extensions.json")
        return m_impl->extensions->json();
    return {};
}
std::function<std::string()> Browser::profile_file_maker(std::string_view name) const
{
    if (name == "history.json")
        return [history = m_impl->history_store] { return history->json(); };
    return nullptr;
}
bool Browser::restore_profile_file(std::string_view name, std::string_view text)
{
    if (name == "zoom.json")
        return m_impl->restore_zoom(text);
    if (name == "history.json") {
        if (!m_impl->history_store->restore(text))
            return false;
        m_impl->history_store->expire(m_impl->unix_now());
        return true;
    }
    if (name == "settings.json") {
        if (!m_impl->settings_store->restore(text))
            return false;
        m_impl->take_settings();
        return true;
    }
    if (name == "weather.json")
        return m_impl->weather_desk->restore(text);
    if (name == "newtab.json") {
        if (!m_impl->new_tab_store->restore(text))
            return false;
        // A timer that ran out while the browser was closed is no news.
        m_impl->new_tab_store->settle(m_impl->unix_now());
        m_impl->new_tab_store->take_ended();
        return true;
    }
    if (name == "downloads.json") {
        if (!m_impl->download_list->restore(text))
            return false;
        m_impl->downloads_seen = m_impl->download_list->additions(); // what an earlier run saved is no news
        m_impl->dirty.mark();
        return true;
    }
    if (name == "site-permissions.json")
        return m_impl->site_rules->restore_permissions(text);
    if (name == "capture-names.json")
        return m_impl->site_rules->restore_capture_secrets(text);
    if (name == "certificate-exceptions.json") {
        if (!m_impl->site_rules->restore_certificates(text))
            return false;
        // The ones kept are in force from the start: the TLS client is told.
        for (auto const& [host, sha256] : m_impl->site_rules->certificates())
            platform::add_certificate_exception(host, sha256);
        return true;
    }
    if (name == "extensions.json") {
        if (!m_impl->extensions->restore(text))
            return false;
        m_impl->expect_backgrounds();
        return true;
    }
    return false;
}
std::uint64_t Browser::profile_file_changes(std::string_view name) const
{
    if (name == "zoom.json")
        return m_impl->zoom_changes;
    if (name == "history.json")
        return m_impl->history_store->changes();
    if (name == "settings.json")
        return m_impl->settings_store->changes();
    if (name == "newtab.json")
        return m_impl->new_tab_store->changes();
    if (name == "weather.json")
        return m_impl->weather_desk->changes();
    if (name == "downloads.json")
        return m_impl->download_list->changes();
    if (name == "site-permissions.json")
        return m_impl->site_rules->permissions_changes();
    if (name == "capture-names.json")
        return m_impl->site_rules->capture_secrets_changes();
    if (name == "certificate-exceptions.json")
        return m_impl->site_rules->certificates_changes();
    if (name == "extensions.json")
        return m_impl->extensions->changes();
    return 0;
}

void Browser::set_file_opener(std::function<void(std::string const& path, platform::OpenAs how, std::function<void(bool taken)> done)> opener)
{
    m_impl->file_opener = std::move(opener);
    m_impl->tell_pages([told = m_impl->file_opener](Browser& page) { page.set_file_opener(told); });
}
std::string Browser::downloads() const { return m_impl->downloads_text(); }
bool Browser::downloads_news() const { return m_impl->download_list->additions() != m_impl->downloads_seen; }

std::string Browser::address_suggestions() const { return m_impl->suggestions_text(); }
void Browser::set_preconnects(bool on) { m_impl->preconnects = on; }
std::string Browser::search_engine_name() const { return m_impl->settings().search_name; }

void Browser::set_time_source(std::function<std::int64_t()> unix_now, std::function<WallTime(std::int64_t)> local_time)
{
    m_impl->unix_clock = std::move(unix_now);
    m_impl->local_clock = std::move(local_time);
    if (!m_impl->engine_self)
        m_impl->download_manager->set_clock(m_impl->unix_clock);
    m_impl->tell_pages([now = m_impl->unix_clock, local = m_impl->local_clock](Browser& page) { page.set_time_source(now, local); });
}
void Browser::open_history() { m_impl->open_own_page("about:history"); }
std::string Browser::history_suggestions(std::string const& typed, std::size_t limit) const
{
    std::string out;
    for (HistorySuggestion const& one : m_impl->history_store->suggest(typed, m_impl->unix_now(), limit))
        out += (out.empty() ? "" : " | ") + one.url;
    return out;
}
bool Browser::tab_loading(std::size_t index) const { return index < m_impl->tabs.size() && m_impl->tab_loading(m_impl->tabs[index]); }
void Browser::new_tab() { m_impl->new_tab(); }
void Browser::close_tab(std::size_t index) { m_impl->close_tab(index); }
void Browser::request_close(std::size_t index) { m_impl->request_close(index); }
void Browser::request_close_window() { m_impl->request_close_window(); }
PageDialogs& Browser::dialogs() { return *m_impl->dialogs; }
std::string Browser::field_message() const
{
    std::optional<FieldMessage> const message = m_impl->front_field_message();
    return message && !field_message_box(*message, m_impl->layout_chrome().content, m_impl->chooser_look()).is_empty() ? message->text : std::string();
}

std::optional<PickerTold> Browser::picker_told() const { return m_impl->front_picker(); }
std::string Browser::downloads_panel_state() const
{
    return !m_impl->downloads_panel_placed() ? "shut" : m_impl->downloads_panel_taken ? "open" : "by itself";
}
std::string Browser::download_bar_text() const
{
    return m_impl->at_foot.up ? m_impl->at_foot.words : std::string("none");
}
std::string Browser::downloads_panel_text() const
{
    m_impl->refresh_downloads_panel();
    return m_impl->downloads_panel ? m_impl->downloads_panel->rows_text() : std::string();
}

DialogSheet const* Browser::dialog_sheet() { return m_impl->front_dialog() ? &m_impl->dialog_sheet : nullptr; }
void Browser::press_dialog(std::string_view control)
{
    if (!m_impl->front_dialog())
        return;
    for (auto const& [name, box] : m_impl->dialog_sheet.controls()) {
        if (name == control) {
            m_impl->act_on_dialog(m_impl->dialog_sheet.mouse_down(box.x + box.width / 2, box.y + box.height / 2, false));
            m_impl->dialog_sheet.mouse_up();
            return;
        }
    }
}
void Browser::select_tab(std::size_t index) { m_impl->select_tab(index); }
void Browser::reopen_closed_tab() { m_impl->reopen_closed_tab(); }
void Browser::duplicate_tab(std::size_t index) { m_impl->duplicate_tab(index); }

bool Browser::has_pending_load() const
{
    if (page_loading() || *m_impl->folders_being_read > 0)
        return true;
    // An extension's page with something left for it to hear, a background
    // with a step to take, something a page asked of the shell it is, and
    // news of the tabs that extensions have not been told.
    if (m_impl->extension_events_waiting() || m_impl->side_pages_busy() || (!m_impl->engine_self && !m_impl->shell_requests.empty())
        || m_impl->extension_tabs_news() || m_impl->panel_unsettled() || m_impl->dock_unsettled() || m_impl->offscreen_untold() || m_impl->flows_waiting() || m_impl->extensions_unsynced())
        return true;
    // The same of each tab's page, where the pages are in engines without
    // threads of their own.
    if (m_impl->pages_in_engines && !m_impl->page_threads) {
        return std::any_of(m_impl->tabs.begin(), m_impl->tabs.end(),
            [](Impl::Tab const& tab) { return tab.engine && tab.engine->browser->has_pending_load(); });
    }
    return false;
}

bool Browser::page_loading() const
{
    if (m_impl->downloads_pages_stale() || m_impl->desktop_answers_waiting())
        return true;
    if (m_impl->page_threads) {
        // As the pages last said.
        return m_impl->page_requests_waiting()
            || std::any_of(m_impl->tabs.begin(), m_impl->tabs.end(), [dialogs = m_impl->dialogs](Impl::Tab const& tab) {
                   // (One that waits for the reader to sign in comes no further.)
                   return tab.page_loading && !dialogs->has_question(nullptr, Impl::question_tab(tab));
               });
    }
    if (m_impl->pages_in_engines) {
        // A page of any tab's with a load under way, or something a page
        // has asked of the shell.
        return m_impl->page_requests_waiting()
            || std::any_of(m_impl->tabs.begin(), m_impl->tabs.end(),
                [](Impl::Tab const& tab) { return tab.engine && tab.engine->browser->page_loading(); });
    }
    if (load_ready() || m_impl->any_navigating())
        return true;
    // Pictures or fonts on their way to the page in front: nothing to do
    // now, and not done either.
    Impl::Tab const* const tab = m_impl->shown_tab();
    return (tab && tab->fonts_owed) || m_impl->tab_owed_pictures();
}

bool Browser::navigating() const
{
    Impl::Tab const* const tab = m_impl->active_tab();
    return tab && (tab->navigating.has_value() || std::any_of(m_impl->pending.begin(), m_impl->pending.end(), [this](Impl::Pending const& load) {
        return load.tab == m_impl->active;
    }));
}

bool Browser::load_ready() const
{
    if (m_impl->downloads_pages_stale() || m_impl->desktop_answers_waiting())
        return true;
    // (With the pages on threads of their own, their loading is theirs: the
    // shell's step is what a page has asked of it.)
    if (m_impl->page_threads)
        return m_impl->page_requests_waiting();
    if (m_impl->pages_in_engines) {
        return m_impl->page_requests_waiting()
            || std::any_of(m_impl->tabs.begin(), m_impl->tabs.end(),
                [](Impl::Tab const& tab) { return tab.engine && tab.engine->browser->load_ready(); });
    }
    if (!m_impl->pending.empty() || !m_impl->pending_windows.empty() || !m_impl->pending_closes.empty() || m_impl->any_navigation_ready())
        return true;
    Impl::Tab const* const tab = m_impl->shown_tab();
    Impl::Tab const* const pictured = m_impl->tab_owed_pictures();
    return (pictured && Impl::pictures_ready(*pictured)) || (tab && Impl::fonts_ready(*tab));
}

bool Browser::tick()
{
    // What the desktop says of the notices first: a page that hears of one
    // may have something to do about it in this same step.
    m_impl->hear_spell();
    m_impl->take_settings();
    m_impl->refresh_settings_pages();
    bool const clipboard_heard = m_impl->hear_clipboard();
    bool const keys_heard = m_impl->hear_security_keys();
    m_impl->hear_dialogs();
    bool const chooser_heard = m_impl->hear_chooser() || clipboard_heard || keys_heard;
    bool const desktop_heard = m_impl->hear_desktop();
    m_impl->hear_capture();
    bool const notices_heard = m_impl->hear_notifier() || chooser_heard || desktop_heard;
    m_impl->sync_extension_pages();
    m_impl->tell_extensions_of_tabs();
    m_impl->tell_extensions_of_downloads();
    m_impl->tend_offscreen_pages();
    if (m_impl->tend_flows())
        return true;
    if (m_impl->tend_panel())
        return true;
    if (m_impl->tend_dock())
        return true;
    if (m_impl->do_own_requests())
        return true;
    if (m_impl->page_threads) {
        m_impl->hear_pages();
        m_impl->tell_shown();
        m_impl->refresh_downloads_pages();
        return m_impl->do_page_request() || notices_heard;
    }
    m_impl->refresh_downloads_pages();
    if (!m_impl->engine_self && m_impl->tick_side_pages())
        return true;
    if (m_impl->pages_in_engines) {
        // What a page asked of the shell first, as a window a page asks for
        // always came first; then a step of the first page that has one to
        // take; and with none, a moment's wait by a page that is waiting.
        m_impl->tell_shown();
        if (m_impl->do_page_request())
            return true;
        for (int waiting = 0; waiting < 2; ++waiting) {
            for (std::size_t i = 0; i < m_impl->tabs.size(); ++i) {
                Impl::Tab& tab = m_impl->tabs[i];
                if (!tab.engine || !(waiting ? tab.engine->browser->has_pending_load() : tab.engine->browser->load_ready()))
                    continue;
                bool more = false;
                m_impl->ask(tab, [&more](Browser& page) { more = page.tick(); });
                return more || has_pending_load();
            }
        }
        return false;
    }
    // What a background asked of the shell, where the tabs' pages are the
    // shell's own.
    if (!m_impl->engine_self && m_impl->do_page_request())
        return true;
    // What the host left for the extensions' pages here is handed to them.
    {
        bool handed = false;
        for (Impl::Tab& tab : m_impl->tabs)
            handed = m_impl->hand_extension_events(tab) || handed;
        if (handed)
            return true;
    }
    // A window a page asked for opens first: its tab, then its load queued
    // like any other.
    if (!m_impl->pending_windows.empty()) {
        Impl::PendingWindow const window = m_impl->pending_windows.front();
        m_impl->pending_windows.erase(m_impl->pending_windows.begin());
        // (Asked of the shell it is a tab of, in an engine.)
        // Beside the tab whose page asked — in front, when a page asked.
        m_impl->open_tab_beside(window.container, window.url, window.opener, window.to_front, window.link, window.post, window.by);
    }
    // A window a script opened closes itself.
    if (!m_impl->pending_closes.empty()) {
        dom::Document const* const document = m_impl->pending_closes.front();
        m_impl->pending_closes.erase(m_impl->pending_closes.begin());
        if (Impl::Tab* const tab = m_impl->tab_of(document))
            m_impl->close_tab(m_impl->index_of(*tab));
        return true;
    }
    // A load begun on another thread is taken up where it has something to
    // show for itself.
    if (m_impl->advance_navigations())
        return true;
    if (m_impl->pending.empty()) {
        // The page shown takes the fonts that have come, and is laid out
        // in them.
        if (Impl::Tab* const tab = m_impl->shown_tab(); tab && tab->fonts_owed && Impl::fonts_ready(*tab)) {
            m_impl->continue_fonts(*tab);
            return true;
        }
        // The page shown takes the next of its pictures: those that have come.
        // So does one that is not, until it is loaded.
        if (Impl::Tab* const tab = m_impl->tab_owed_pictures()) {
            if (Impl::pictures_ready(*tab)) {
                m_impl->continue_images(*tab);
                return true;
            }
            // All still on their way: a moment's wait, as for a document —
            // on one of them, or, when none is followed here, on the clock.
            bool waited = false;
            for (std::shared_ptr<net::FetchTicket> const& ticket : tab->pictures_coming) {
                if (!ticket->done()) {
                    ticket->wait_for(5);
                    waited = true;
                    break;
                }
            }
            if (!waited)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            return true;
        }
        // Fonts still on their way, and nothing else to do: a moment on one
        // of them, the same way.
        if (Impl::Tab* const tab = m_impl->shown_tab(); tab && tab->fonts_owed) {
            bool waited = false;
            for (std::shared_ptr<net::FetchTicket> const& ticket : tab->fonts_coming) {
                if (!ticket->done()) {
                    ticket->wait_for(5);
                    waited = true;
                    break;
                }
            }
            if (!waited)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            return true;
        }
        // Nothing to do but wait for a fetch that is on its way: a moment of
        // that, so that a caller who ticks until the loading is over does
        // not spin — the window's own loop asks load_ready() and sleeps on
        // its events instead.
        for (Impl::Tab const& tab : m_impl->tabs) {
            if (!tab.navigating)
                continue;
            if (!tab.navigating->entry && tab.navigating->document)
                tab.navigating->document->wait_for(5);
            else if (!tab.navigating->blocking.empty() && tab.navigating->blocking.front())
                tab.navigating->blocking.front()->wait_for(5);
            return true;
        }
        return false;
    }
    Impl::Pending const load = m_impl->pending.front();
    m_impl->pending.erase(m_impl->pending.begin());
    return m_impl->perform(load);
}

std::string Browser::session_json() const { return m_impl->session_json(); }
bool Browser::restore_session(std::string_view json) { return m_impl->restore_session(json); }

void Browser::have_page_ask(std::vector<std::uint8_t> ask)
{
    m_impl->ask_front([ask = std::move(ask)](Browser& page) { page.m_impl->shell_requests.push_back(ask); });
}

void Browser::set_containers(std::vector<Container> containers, std::uint32_t next_id)
{
    m_impl->containers_next = std::max(m_impl->containers_next, next_id);
    if (!m_impl->engine_self) {
        // (A page's shell is told the containers as the window numbered them.)
        m_impl->number_containers(containers);
    }
    m_impl->containers = std::move(containers);
    if (!m_impl->engine_self)
        m_impl->tell_store_of_containers();
    m_impl->tell_containers();
    m_impl->dirty.mark();
}
std::uint32_t Browser::containers_next_id() const { return m_impl->containers_next; }
std::vector<Browser::Container> Browser::containers_from_json(std::string_view text, std::uint32_t* next)
{
    std::vector<Container> containers;
    std::optional<JsonValue> const parsed = JsonValue::parse(text);
    if (!parsed)
        return containers;
    JsonValue const* list = &*parsed;
    if (parsed->is_object()) {
        list = parsed->get("containers");
        if (JsonValue const* const least = parsed->get("next"); next && least && least->is_number() && least->as_number() >= 1)
            *next = std::min(least->as_whole<std::uint32_t>(), 4'000'000'000u);
    }
    if (!list || !list->is_array())
        return containers;
    for (JsonValue const& value : list->as_array()) {
        JsonValue const* const name = value.is_object() ? value.get("name") : nullptr;
        if (!name || !name->is_string() || name->as_string().empty())
            continue;
        Container container;
        if (JsonValue const* const id = value.get("id"); id && id->is_number() && id->as_number() >= 1)
            container.id = std::min(id->as_whole<std::uint32_t>(), 4'000'000'000u);
        bool duplicate = false;
        for (Container const& existing : containers)
            duplicate = duplicate || existing.name == name->as_string() || (container.id != 0 && existing.id == container.id);
        if (duplicate)
            continue;
        container.name = name->as_string();
        container.color = Color::rgb(0x8f, 0x96, 0xa3);
        if (JsonValue const* const color = value.get("color"); color && color->is_string()) {
            if (std::optional<Color> const parsed_color = parse_theme_color(color->as_string()))
                container.color = *parsed_color;
        }
        if (JsonValue const* const title = value.get("title"); title && title->is_string() && title->as_string() != container.name)
            container.title = title->as_string();
        if (JsonValue const* const icon = value.get("icon"); icon && icon->is_string()
            && std::ranges::find(container_icons(), std::string_view(icon->as_string())) != container_icons().end())
            container.icon = icon->as_string();
        containers.push_back(std::move(container));
    }
    return containers;
}

std::string Browser::containers_to_json(std::vector<Container> const& containers, std::uint32_t next)
{
    std::string text = "{\"next\": " + std::to_string(next) + ", \"containers\": [";
    bool first = true;
    for (Container const& container : containers) {
        char color[8];
        std::snprintf(color, sizeof color, "#%02x%02x%02x", static_cast<unsigned>(container.color.r),
            static_cast<unsigned>(container.color.g), static_cast<unsigned>(container.color.b));
        text += std::string(first ? "\n" : ",\n") + "  {\"id\": " + std::to_string(container.id) + ", \"name\": " + ext::json_quoted(container.name)
            + ", \"color\": \"" + color + "\"";
        if (!container.title.empty())
            text += ", \"title\": " + ext::json_quoted(container.title);
        if (!container.icon.empty())
            text += ", \"icon\": " + ext::json_quoted(container.icon);
        text += "}";
        first = false;
    }
    return text + (first ? "]}\n" : "\n]}\n");
}
std::span<std::string_view const> Browser::container_icons()
{
    static constexpr std::string_view icons[] = { "fingerprint", "briefcase", "dollar", "cart", "circle", "gift", "vacation",
        "food", "fruit", "pet", "tree", "chill", "fence" };
    return icons;
}
std::vector<Browser::Container> const& Browser::containers() const { return m_impl->containers; }
void Browser::new_tab_in(std::string const& container) { m_impl->new_tab_in(container); }
std::string const& Browser::active_container() const
{
    static std::string const none;
    Impl::Tab const* const tab = m_impl->active_tab();
    return tab ? tab->container : none;
}

std::string Browser::storage_json() const { return m_impl->storage_json(); }
bool Browser::restore_storage(std::string_view json) { return m_impl->restore_storage(json); }
std::uint64_t Browser::storage_changes() const { return m_impl->storage_changes(); }
void Browser::set_storage_directory(std::string directory) { m_impl->storage_directory = std::move(directory); }
void Browser::forget_indexed_db() 
{
    m_impl->indexed_db.clear();
    m_impl->file_storages.clear();
}

bool Browser::run_scripts()
{
    Impl& impl = *m_impl;
    bool ran = false;
    // The window's loop comes here every turn, and the notifier woke it:
    // what the desktop said of the notices is heard now, and the chooser.
    impl.hear_notifier();
    impl.hear_chooser();
    impl.hear_clipboard();
    impl.hear_security_keys();
    impl.hear_dialogs();
    impl.note_storage_times();
    if (impl.page_threads) {
        // The pages' timers are their threads' to run: the shell hears what
        // the pages have said, and keeps its own clockwork.
        impl.hear_pages();
        impl.tell_shown();
        impl.tell_room();
        return impl.advance_clockwork();
    }
    if (impl.pages_in_engines) {
        // Every page's timers, each in its engine, in the tabs' order; then
        // the shell's own clockwork.
        impl.tell_shown();
        for (std::size_t i = 0; i < impl.tabs.size(); ++i) {
            if (impl.tabs[i].engine)
                impl.ask(impl.tabs[i], [&ran](Browser& page) { ran = page.run_scripts() || ran; });
        }
        if (impl.run_side_pages())
            ran = true;
        if (impl.advance_clockwork())
            ran = true;
        return ran;
    }
    if (!impl.engine_self && impl.run_side_pages())
        ran = true;
    for (Impl::Tab& tab : impl.tabs) {
        if (!tab.realm)
            continue;
        impl.script_started = std::chrono::steady_clock::now();
        if (impl.hand_extension_events(tab))
            ran = true;
        if (tab.realm && tab.realm->look_at_visibility())
            ran = true;
        if (tab.realm && tab.realm->run_pending())
            ran = true;
    }
    // Full screen whose page is gone — navigated away, or its tab closed —
    // gives the window and the chrome back.
    if (impl.fullscreen_document != nullptr && impl.tab_of(impl.fullscreen_document) == nullptr) {
        impl.fullscreen_document = nullptr;
        impl.window_request = WindowRequest::ExitFullscreen;
        impl.dirty.mark();
    }
    Impl::Tab* const shown = impl.shown_tab();
    if (shown) {
        impl.take_video_frames(*shown);
        impl.update_media_controls(*shown);
        impl.ensure_fresh(*shown);
    }
    for (Impl::Tab& tab : impl.tabs) {
        if (&tab != shown)
            impl.keep_title(tab);
        if (&tab != shown && tab.side)
            impl.load_unseen_sheets(tab);
    }
    impl.serve_accessibility();
    // The shell's own clockwork rides the same wake: a theme's pictures
    // that move.
    if (impl.advance_clockwork())
        ran = true;
    return ran;
}

std::optional<double> Browser::next_timer_ms() const
{
    std::optional<double> soonest;
    if (m_impl->page_threads)
        return m_impl->next_clockwork_ms();
    if (m_impl->pages_in_engines) {
        // The soonest of the pages' timers, and of the theme's pictures.
        std::optional<double> due;
        for (Impl::Tab const& tab : m_impl->tabs) {
            if (!tab.engine)
                continue;
            if (std::optional<double> const its = tab.engine->browser->next_timer_ms(); its && (!due || *its < *due))
                due = its;
        }
        if (std::optional<double> const its = m_impl->next_side_timer_ms(); its && (!due || *its < *due))
            due = its;
        if (std::optional<double> const theme = m_impl->next_clockwork_ms(); theme && (!due || *theme < *due))
            due = theme;
        return due;
    }
    for (Impl::Tab const& tab : m_impl->tabs) {
        if (!tab.realm)
            continue;
        if (std::optional<double> const due = tab.realm->next_timer_due()) {
            if (!soonest || *due < *soonest)
                soonest = *due;
        }
    }
    std::optional<double> due;
    if (soonest)
        due = std::max(0.0, *soonest - m_impl->script_now());
    if (!m_impl->engine_self) {
        if (std::optional<double> const its = m_impl->next_side_timer_ms(); its && (!due || *its < *due))
            due = its;
    }
    if (std::optional<double> const theme = m_impl->next_clockwork_ms()) {
        if (!due || *theme < *due)
            due = *theme;
    }
    return due;
}

void Browser::set_clock(std::function<double()> now)
{
    m_impl->clock = std::move(now);
    m_impl->tell_pages([told = m_impl->clock](Browser& page) { page.set_clock(told); });
}

void Browser::clock_moved()
{
    // (Being asked anything wakes a page's thread, which then looks at its
    // timers; and its compositor looks at its layers' clocks.)
    if (m_impl->page_threads)
        m_impl->tell_pages(news::ClockMoved {});
}

void Browser::set_wall_clock(std::function<WallTime()> now)
{
    m_impl->wall_clock = std::move(now);
    m_impl->tell_pages([told = m_impl->wall_clock](Browser& page) { page.set_wall_clock(told); });
}
std::size_t Browser::blocked_requests() const { return m_impl->loader.blocked_requests(); }

bool Browser::run_page_script(std::string const& source)
{
    if (std::optional<std::vector<std::string>> const told = m_impl->probe("run_page_script", { source }); told && !told->empty())
        return !told->front().empty();
    if (m_impl->front_page()) {
        bool ran = false;
        m_impl->call_front([&ran, &source](Browser& page) { ran = page.run_page_script(source); });
        return ran;
    }
    Impl::Tab* const tab = m_impl->active_tab();
    if (!tab || !tab->realm)
        return false;
    m_impl->script_started = std::chrono::steady_clock::now();
    tab->realm->run(source, "sashfold-driver");
    m_impl->ensure_fresh(*tab);
    m_impl->dirty.mark();
    return true;
}

bool Browser::run_page_script(std::string const& source, std::function<void(std::string const& json)> done)
{
    if (std::optional<std::vector<std::string>> const told = m_impl->probe("ask_page_script", { source })) {
        if (!told->empty())
            done(told->front());
        return !told->empty();
    }
    if (m_impl->front_page()) {
        bool ran = false;
        m_impl->call_front([&ran, &source, &done](Browser& page) { ran = page.run_page_script(source, done); });
        return ran;
    }
    Impl::Tab* const tab = m_impl->active_tab();
    if (!tab || !tab->realm)
        return false;
    m_impl->script_started = std::chrono::steady_clock::now();
    tab->realm->run_injected({ { source, "sashfold-driver" } }, false, true,
        [done = std::move(done)](std::string const& result, std::string const&) { done(result); });
    m_impl->ensure_fresh(*tab);
    m_impl->dirty.mark();
    return true;
}

std::string Browser::console_text() const
{
    if (std::optional<std::vector<std::string>> const told = m_impl->probe("console_text"); told && !told->empty())
        return told->front();
    if (Impl::FrontPage const page = m_impl->front_page())
        return page->console_text();
    Impl::Tab const* const tab = m_impl->active_tab();
    if (!tab)
        return {};
    std::string text;
    for (std::string const& line : tab->console)
        text += line + "\n";
    return text;
}

Bitmap const& Browser::frame()
{
    // The frame is made at the window's size when one is asked for, and not
    // as the sizes come in (see resize); the tab in front is laid out for
    // that size here, once.
    if (m_impl->frame.width() != m_impl->width || m_impl->frame.height() != m_impl->height) {
        m_impl->frame = Bitmap(m_impl->width, m_impl->height, m_impl->theme.chrome_background);
        m_impl->dirty.mark();
        m_impl->note_frame_painted(std::nullopt);
    }
    if (m_impl->pages_in_engines)
        m_impl->take_picture(); // the page in front paints itself, in its engine
    if (!m_impl->engine_self && m_impl->panel)
        m_impl->take_panel_picture(); // and an extension's popup, in its own
    if (!m_impl->engine_self && m_impl->dock)
        m_impl->take_dock_picture(); // and its side panel
    if (Impl::Tab* const tab = m_impl->active_tab())
        m_impl->ensure_fresh(*tab);
    if (m_impl->dirty || m_impl->header_dirty || m_impl->content_dirty || m_impl->tall_pending || m_impl->at_foot.dirty || m_impl->panel_dirty) {
        if (Impl::PaintDirt::traced())
            std::cerr << "paint (" << (m_impl->engine_self ? "page" : "window") << "):" << (m_impl->dirty ? " dirty" : "") << (m_impl->header_dirty ? " header" : "")
                      << (m_impl->content_dirty ? " content" : "") << (m_impl->tall_pending ? " bands left over" : "") << (m_impl->window_visible ? "" : ", not visible") << "\n";
        m_impl->paint();
    }
    if (m_impl->video_dirty)
        m_impl->paint_videos();
    if (m_impl->plane_pictures_dirty)
        m_impl->refresh_plane_pictures();
    if (m_impl->layered && !m_impl->making_plan) {
        // The plan, put together as a compositor that keeps its pictures
        // would: what a window that draws layers shows.
        m_impl->make_plan();
        m_impl->plan_compositor.render(m_impl->plan, m_impl->plan_frame);
        return m_impl->plan_frame;
    }
    return m_impl->frame;
}

void Browser::set_layered(bool layered)
{
    if (m_impl->engine_self || m_impl->layered == layered)
        return;
    m_impl->layered = layered;
    m_impl->dirty.mark();
    m_impl->note_frame_painted(std::nullopt);
}

bool Browser::layered() const { return m_impl->layered; }

gpu::FramePlan const& Browser::frame_plan()
{
    m_impl->making_plan = true;
    static_cast<void>(frame());
    m_impl->making_plan = false;
    m_impl->make_plan();
    return m_impl->plan;
}

std::optional<Rect> Browser::take_frame_change()
{
    Rect const changed = std::exchange(m_impl->frame_changed, Rect {});
    bool const whole = std::exchange(m_impl->frame_changed_whole, false);
    return whole || m_impl->layered ? std::nullopt : std::optional(changed);
}

bool Browser::needs_paint() const
{
    if (m_impl->page_threads) {
        // A picture the page in front has published and the frame has not.
        Impl::Tab const* const tab = m_impl->active_tab();
        if (tab && tab->left) {
            if (m_impl->picture_of != tab->left->engine.get())
                return true;
        } else if (Impl::Engine* const engine = tab ? tab->engine.get() : nullptr) {
            std::lock_guard<std::mutex> const lock(engine->mutex);
            if (engine != m_impl->picture_of || engine->pictures != engine->pictures_taken)
                return true;
        }
    } else if (Impl::FrontPage const page = m_impl->front_page(); page && page->needs_paint()) {
        return true;
    }
    return m_impl->dirty || m_impl->header_dirty || m_impl->video_dirty || m_impl->plane_pictures_dirty || m_impl->content_dirty || m_impl->tall_pending
        || m_impl->at_foot.dirty || m_impl->panel_dirty;
}

void Browser::settle_video(double timeout_ms)
{
    if (m_impl->probe("settle_video", { std::to_string(static_cast<int>(timeout_ms)) }))
        return;
    if (m_impl->front_page()) {
        m_impl->call_front([timeout_ms](Browser& page) { page.settle_video(timeout_ms); });
        return;
    }
    Impl::Tab* const tab = m_impl->active_tab();
    if (!tab || !tab->realm)
        return;
    tab->realm->settle_video(timeout_ms);
    m_impl->take_video_frames(*tab);
    m_impl->update_media_controls(*tab);
}
Profile const& Browser::profile() const { return m_impl->whole_profile(); }

void Browser::shed_quiet_memory()
{
    for (Impl::Tab& tab : m_impl->tabs) {
        if (tab.realm)
            tab.realm->interpreter().heap().collect_if_grown();
    }
}

bool Browser::has_memory_to_shed() const
{
    return std::any_of(m_impl->tabs.begin(), m_impl->tabs.end(), [](Impl::Tab const& tab) { return tab.realm && tab.realm->interpreter().heap().has_grown(); });
}

Browser::EngineAccount Browser::engine_account() const
{
    EngineAccount account;
    if (m_impl->page_threads) {
        Impl::Tab const* const front = m_impl->active_tab();
        return front ? front->page_account : account;
    }
    if (Impl::FrontPage const page = m_impl->front_page())
        return page->engine_account();
    Impl::Tab const* const tab = m_impl->active_tab();
    if (!tab || !tab->realm)
        return account;
    js::Interpreter& interpreter = tab->realm->interpreter();
    js::Interpreter::Account const& code = interpreter.account();
    js::Heap::Account const& heap = interpreter.heap().account();
    account.engine_ms = tab->realm->stats().script_ms;
    account.parse_ms = code.parse_ms;
    account.bodies_parsed_late = code.bodies_parsed_late;
    account.late_parse_ms = code.late_parse_ms;
    account.programs_parsed_ahead = code.programs_parsed_ahead;
    account.parse_ahead_ms = code.parse_ahead_ms;
    account.parse_ahead_wait_ms = code.parse_ahead_wait_ms;
    account.compile_ms = code.compile_ms;
    account.functions_compiled = code.functions_compiled;
    account.blocks_compiled_to_machine = code.blocks_compiled_to_machine;
    account.machine_compile_ms = code.machine_compile_ms;
    account.vm_ms = code.vm_ms;
    account.natives_ms = code.natives_ms;
    account.ic_hits = interpreter.cache_hits();
    account.ic_misses = interpreter.cache_misses();
    account.gc_ms = heap.collect_ms;
    account.gc_longest_ms = heap.longest_collect_ms;
    account.collections = heap.collections;
    account.live_cells = heap.live_cells;
    account.live_bytes = heap.live_bytes;
    return account;
}

std::size_t Browser::pictures() const
{
    if (std::optional<std::vector<std::string>> const told = m_impl->probe("pictures"); told && !told->empty())
        return static_cast<std::size_t>(std::atoi(told->front().c_str()));
    if (Impl::FrontPage const page = m_impl->front_page())
        return page->pictures();
    Impl::Tab const* const tab = m_impl->active_tab();
    if (!tab)
        return 0;
    std::size_t decoded = 0;
    for (auto const& [element, image] : tab->images) {
        if (image.bitmap)
            ++decoded;
    }
    return decoded;
}

platform::Cursor Browser::cursor() const
{
    // The band along the edges of a frame the shell draws resizes the
    // window: the pointer says so before it is pressed, as every desktop's
    // frame does, or nobody would find it.
    if (m_impl->window_controls && m_impl->mouse_x >= 0 && m_impl->mouse_y >= 0) {
        using Request = Browser::WindowRequest;
        switch (m_impl->resize_edge_at(m_impl->mouse_x, m_impl->mouse_y)) {
        case Request::ResizeTop:
        case Request::ResizeBottom: return Cursor::ResizeVertical;
        case Request::ResizeLeft:
        case Request::ResizeRight: return Cursor::ResizeHorizontal;
        case Request::ResizeTopLeft:
        case Request::ResizeBottomRight: return Cursor::ResizeDiagonalDown;
        case Request::ResizeTopRight:
        case Request::ResizeBottomLeft: return Cursor::ResizeDiagonalUp;
        default: break;
        }
    }
    if (m_impl->over_downloads_panel(m_impl->mouse_x, m_impl->mouse_y))
        return Cursor::Arrow;
    if (m_impl->carrying()) {
        Impl::BookmarkCarry const& held = *m_impl->carry;
        if (held.over == Impl::BookmarkCarry::Over::Nothing)
            return Cursor::NoDrop;
        if (held.over != Impl::BookmarkCarry::Over::Folder)
            return Cursor::DragLink;
        return held.id == 0 || held.copies ? Cursor::DragCopy : Cursor::DragMove;
    }
    if (m_impl->drag_op) {
        std::string const& operation = m_impl->drag_op->operation;
        return operation == "copy" ? Cursor::DragCopy : operation == "move" ? Cursor::DragMove : operation == "link" ? Cursor::DragLink : Cursor::NoDrop;
    }
    // Over an extension's popup the pointer is what the popup's page says,
    // as over a tab's: a hand over its links, an I-beam in its fields.
    if (m_impl->panel && !m_impl->engine_self && m_impl->menus.empty()
        && (m_impl->panel->buttons != 0 || m_impl->on_panel(m_impl->mouse_x, m_impl->mouse_y))) {
        Impl::Tab const* const its = m_impl->panel_tab();
        if (!its || !its->engine)
            return Cursor::Arrow;
        return its->engine->threaded ? its->page_cursor : its->engine->browser->cursor();
    }
    // An extension's side panel: its edge says it can be dragged, and over
    // its page the pointer is what that page says.
    if (m_impl->dock && !m_impl->engine_self && m_impl->menus.empty()) {
        ChromeLayout const c = m_impl->layout_chrome();
        int const x = m_impl->mouse_x;
        int const y = m_impl->mouse_y;
        if (m_impl->dock->sizing || m_impl->dock_edge_rect(c).contains(x, y))
            return Cursor::ResizeHorizontal;
        if (c.dock.contains(x, y) || m_impl->dock->buttons != 0) {
            Impl::Tab const* const its = m_impl->dock_tab();
            if (!its || !its->engine || !(m_impl->dock_page_rect(c).contains(x, y) || m_impl->dock->buttons != 0))
                return Cursor::Arrow;
            if (its->engine->threaded)
                return its->page_cursor;
            return its->engine->browser->cursor();
        }
    }
    if (m_impl->hover == Impl::Hover::Content && m_impl->pages_in_engines) {
        // What the pointer is over on the page is the page's to say.
        if (m_impl->page_threads) {
            Impl::Tab const* const front = m_impl->active_tab();
            return front ? front->page_cursor : Cursor::Arrow;
        }
        if (Impl::FrontPage const page = m_impl->front_page())
            return page->cursor();
        return Cursor::Arrow;
    }
    if (m_impl->hover == Impl::Hover::DevtoolsEdge || m_impl->devtools.resizing)
        return Cursor::ResizeRow;
    if (m_impl->hover == Impl::Hover::Content && m_impl->devtools.picking)
        return Cursor::Crosshair;
    if (m_impl->hover == Impl::Hover::Content) {
        // The page's own word first (CSS UI 4 `cursor`); `auto` is by what
        // is there, as in every engine: an I-beam in a text field and over
        // words that can be selected, a hand over a link, else the arrow.
        Impl::CursorAsk const ask = m_impl->cursor_ask_at(m_impl->mouse_x, m_impl->mouse_y);
        if (ask.keyword != css::Cursor::Auto)
            return Impl::shape_of(ask.keyword);
        if (dom::Element const* const control = m_impl->control_at(m_impl->mouse_x, m_impl->mouse_y))
            return layout::is_text_kind(layout::control_kind(*control)) ? Cursor::Text
                                                                          : Cursor::Arrow;
        if (m_impl->hover_link)
            return Cursor::Hand;
        if (ask.over_words)
            return Cursor::Text;
    }
    if (m_impl->hover == Impl::Hover::Address)
        return Cursor::Text;
    return Cursor::Arrow;
}

std::string Browser::window_title() const
{
    std::string const title = page_title();
    // (A private tab in front says so in the window's own title too.)
    std::string const name = tab_private(active_tab()) ? "Sashfold (Private)" : "Sashfold";
    return title.empty() ? name : title + " - " + name;
}
void Browser::new_private_tab() { m_impl->new_private_tab(); }
bool Browser::tab_private(std::size_t index) const
{
    return index < m_impl->tabs.size() && Impl::is_private(m_impl->tabs[index].container);
}

std::size_t Browser::tab_count() const { return m_impl->tabs.size(); }
std::size_t Browser::active_tab() const { return m_impl->active; }
std::string Browser::tab_title(std::size_t index) const
{
    return index < m_impl->tabs.size() ? m_impl->tab_title(m_impl->tabs[index]) : std::string();
}
std::size_t Browser::closed_tab_count() const { return m_impl->closed_tabs.size(); }
bool Browser::tab_pinned(std::size_t index) const { return index < m_impl->tabs.size() && m_impl->tabs[index].pinned; }

net::Url const* Browser::current_url() const
{
    HistoryEntry const* const entry = current_entry();
    return entry ? &entry->final_url : nullptr;
}

HistoryEntry const* Browser::current_entry() const
{
    Impl::Tab const* const tab = m_impl->active_tab();
    return tab ? tab->current() : nullptr;
}

bool Browser::can_go_back() const { return m_impl->can_go(-1); }
bool Browser::can_go_forward() const { return m_impl->can_go(+1); }
std::string const& Browser::address_text() const { return m_impl->address; }
bool Browser::address_focused() const { return m_impl->address_focus; }

std::pair<std::size_t, std::size_t> Browser::address_selection() const
{
    return m_impl->address_range();
}

std::string Browser::site_mark_text() const
{
    std::optional<Impl::SiteMark> const mark = m_impl->site_mark();
    return !mark ? "none" : mark->secure ? "secure" : mark->words ? "Not secure" : "dot";
}

std::string Browser::chrome_focus_name() const
{
    using Stop = Impl::ChromeStop;
    if (m_impl->address_focus)
        return "address";
    if (!m_impl->chrome_focus)
        return "";
    switch (*m_impl->chrome_focus) {
    case Stop::Back: return "back";
    case Stop::Forward: return "forward";
    case Stop::Reload: return "reload";
    case Stop::Home: return "home";
    case Stop::Address: return "address";
    case Stop::Star: return "star";
    case Stop::Reader: return "reader";
    case Stop::Menu: return "menu";
    }
    return "";
}
std::string Browser::status_text() const
{
    if (std::optional<std::vector<std::string>> const told = m_impl->probe("status_text"); told && !told->empty())
        return told->front();
    // The words at the page's foot are the page's to say, where it is in
    // an engine: where a link leads, what is loading.
    if (Impl::FrontPage const page = m_impl->front_page())
        return page->status_text();
    return m_impl->status_text();
}

std::string Browser::page_title() const
{
    if (m_impl->address_panel) {
        Impl::Tab const* const its = m_impl->panel_tab();
        return its && its->current() ? its->current()->title : std::string();
    }
    if (m_impl->address_dock) {
        Impl::Tab const* const its = m_impl->dock_tab();
        return its && its->current() ? its->current()->title : std::string();
    }
    HistoryEntry const* const entry = current_entry();
    return entry ? entry->title : std::string();
}

std::string Browser::page_html() const
{
    if (std::optional<std::vector<std::string>> const told = m_impl->probe("page_html"); told && !told->empty())
        return told->front();
    if (Impl::FrontPage const page = m_impl->front_page())
        return page->page_html();
    Impl::Tab const* const tab = m_impl->active_tab();
    if (!tab || !tab->document)
        return std::string();
    // With every shadow tree, each as the <template shadowrootmode> under
    // its host: most of a page built from components is inside them.
    html::ShadowRootSerialization shadow;
    dom::Node const& top = *tab->document;
    dom::for_each_shadow_including(top, [&shadow](dom::Node const& node) {
        if (node.is_shadow_root())
            shadow.roots.push_back(static_cast<dom::ShadowRoot const*>(&node));
    });
    return html::serialize_children(*tab->document, shadow);
}

namespace {

// The fragment tree as --dump-layout prints it: one box per line with its
// element, position, size and flags, then its text runs.
void write_fragments(std::ostream& out, layout::Fragment const& fragment, int depth)
{
    std::string const indent(static_cast<std::size_t>(depth) * 2, ' ');
    std::string name = "anonymous";
    if (fragment.element) {
        name = fragment.element->local_name();
        if (dom::Attr const* id = fragment.element->find_attribute("id"))
            name += "#" + id->value;
        if (dom::Attr const* class_attribute = fragment.element->find_attribute("class"))
            name += "." + class_attribute->value;
    }
    std::string flags;
    if (fragment.floating)
        flags += " float";
    if (fragment.positioned)
        flags += fragment.out_of_flow ? " out-of-flow" : " positioned";
    if (fragment.stacking_context)
        flags += " stacking-context";
    if (fragment.image)
        flags += " image";
    if (fragment.control)
        flags += " control";
    // What the box paints with: its colour, its opacity when below one, its
    // SVG fill when it is an image box — for an icon laid out and not seen.
    if (fragment.style != nullptr) {
        auto const hex = [](Color const& c) {
            char text[16];
            std::snprintf(text, sizeof text, "#%02x%02x%02x", c.r, c.g, c.b);
            return std::string(text) + (c.a == 255 ? std::string() : "/" + std::to_string(c.a));
        };
        flags += " color=" + hex(fragment.style->color);
        if (fragment.style->opacity < 1)
            flags += " opacity=" + std::to_string(fragment.style->opacity);
        if (fragment.style->hidden())
            flags += " hidden";
        if (fragment.image) {
            css::SvgPaint const& fill = fragment.style->fill;
            flags += std::string(" fill=")
                + (fill.kind == css::SvgPaint::Kind::None            ? std::string("none")
                      : fill.kind == css::SvgPaint::Kind::CurrentColor ? std::string("currentColor")
                      : fill.kind == css::SvgPaint::Kind::Reference    ? "url(#" + fill.reference + ")"
                                                                        : hex(fill.color));
        }
    }
    out << indent << name << " @ " << fragment.x << "," << fragment.y << " " << fragment.width << "x" << fragment.height << flags << "\n";
    for (layout::TextRun const& run : fragment.runs)
        out << indent << "  \"" << to_utf8(run.text) << "\" @ " << run.x << "," << run.baseline_y << " w " << run.width << "\n";
    for (layout::Fragment const& child : fragment.children)
        write_fragments(out, child, depth + 1);
}

}

std::string Browser::layout_text() const
{
    if (std::optional<std::vector<std::string>> const told = m_impl->probe("layout_text"); told && !told->empty())
        return told->front();
    if (Impl::FrontPage const page = m_impl->front_page())
        return page->layout_text();
    Impl::Tab const* const tab = m_impl->active_tab();
    if (!tab || !tab->document)
        return {};
    std::ostringstream out;
    write_fragments(out, tab->layout.root, 0);
    return out.str();
}

std::string Browser::page_text() const
{
    if (std::optional<std::vector<std::string>> const told = m_impl->probe("page_text"); told && !told->empty())
        return told->front();
    if (Impl::FrontPage const page = m_impl->front_page())
        return page->page_text();
    Impl::Tab const* const tab = m_impl->active_tab();
    std::string text;
    float last_baseline = 0;
    if (tab && tab->document) {
        Impl::collect_text(tab->layout.root, text, last_baseline);
        // The frames' documents' text after the page's, each frame's after
        // the one it is in.
        std::function<void(DrawnFrames const&)> const frames = [&](DrawnFrames const& drawn) {
            for (auto const& [element, frame] : drawn) {
                if (!frame.view)
                    continue;
                Impl::collect_text(frame.view->layout.root, text, last_baseline);
                frames(frame.view->frames);
            }
        };
        frames(tab->frames);
    }
    return text;
}

int Browser::scroll_y() const
{
    if (std::optional<std::vector<std::string>> const told = m_impl->probe("scroll_y"); told && !told->empty())
        return std::atoi(told->front().c_str());
    if (Impl::FrontPage const page = m_impl->front_page())
        return page->scroll_y();
    Impl::Tab const* const tab = m_impl->active_tab();
    return tab ? tab->scroll_y : 0;
}

std::pair<int, int> Browser::box_scroll_at(int x, int y) const
{
    {
        auto const [px, py] = m_impl->to_page(x, y);
        if (std::optional<std::vector<std::string>> const told = m_impl->probe("box_scroll_at", { std::to_string(px), std::to_string(py) }); told && told->size() == 2)
            return { std::atoi((*told)[0].c_str()), std::atoi((*told)[1].c_str()) };
    }
    if (Impl::FrontPage const page = m_impl->front_page()) {
        auto const [px, py] = m_impl->to_page(x, y);
        return page->box_scroll_at(px, py);
    }
    Impl::Tab* const tab = m_impl->active_tab();
    std::optional<std::pair<float, float>> const point = m_impl->page_point(x, y);
    if (!tab || !point)
        return { 0, 0 };
    // Inside a frame, the innermost scrolling thing under the point is a box
    // of the frame's document, else the document itself down its frame.
    std::vector<Impl::FrameStep> const chain = Impl::frames_at(*tab, point->first, point->second);
    if (!chain.empty()) {
        Impl::FrameStep const& step = chain.back();
        if (layout::Fragment const* const box = Impl::scrollport_at(step.view->layout.root, step.x, step.y)) {
            layout::ScrollOffset const at = layout::scroll_of(*box, &step.view->scrolls);
            return { static_cast<int>(at.x + 0.5f), static_cast<int>(at.y + 0.5f) };
        }
        return { 0, step.view->scroll_y };
    }
    layout::Fragment const* const box
        = Impl::scrollport_at(tab->layout.root, point->first, point->second);
    if (!box)
        return { 0, 0 };
    layout::ScrollOffset const at = layout::scroll_of(*box, &tab->scrolls);
    return { static_cast<int>(at.x + 0.5f), static_cast<int>(at.y + 0.5f) };
}

std::optional<net::Url> Browser::link_at(int x, int y) const
{
    {
        auto const [px, py] = m_impl->to_page(x, y);
        if (std::optional<std::vector<std::string>> const told = m_impl->probe("link_at", { std::to_string(px), std::to_string(py) }))
            return told->empty() ? std::nullopt : net::parse_url(told->front());
    }
    if (Impl::FrontPage const page = m_impl->front_page()) {
        auto const [px, py] = m_impl->to_page(x, y);
        return page->link_at(px, py);
    }
    return m_impl->link_at(x, y);
}

std::optional<Browser::Labeled> Browser::find_labeled(std::string const& label) const
{
    if (std::optional<std::vector<std::string>> const told = m_impl->probe("find_labeled", { label })) {
        Rect const rect = m_impl->page_rect();
        return told->size() == 3 ? std::optional(Labeled { std::atoi((*told)[0].c_str()) + rect.x, std::atoi((*told)[1].c_str()) + rect.y, (*told)[2] }) : std::nullopt;
    }
    if (Impl::FrontPage const page = m_impl->front_page()) {
        std::optional<Labeled> found = page->find_labeled(label);
        if (found) {
            Rect const rect = m_impl->page_rect();
            found->x += rect.x;
            found->y += rect.y;
        }
        return found;
    }
    Impl::Tab const* const tab = m_impl->active_tab();
    if (!tab || !tab->document)
        return std::nullopt;
    Rect const content = m_impl->layout_chrome().content;
    std::function<std::optional<Labeled>(layout::Fragment const&)> const search = [&](layout::Fragment const& box) -> std::optional<Labeled> {
        if (dom::Attr const* const named = box.element ? box.element->find_attribute("aria-label") : nullptr; named && named->value == label) {
            dom::Attr const* const checked = box.element->find_attribute("aria-checked");
            return Labeled { content.x + static_cast<int>(box.x + box.width / 2), content.y + static_cast<int>(box.y + box.height / 2) - tab->scroll_y,
                checked ? checked->value : std::string() };
        }
        for (layout::Fragment const& child : box.children) {
            if (std::optional<Labeled> const found = search(child))
                return found;
        }
        return std::nullopt;
    };
    return search(tab->layout.root);
}

std::optional<std::pair<int, int>> Browser::find_text(std::string const& text, std::size_t nth) const
{
    if (std::optional<std::vector<std::string>> const told = m_impl->probe("find_text", { text, std::to_string(nth) })) {
        Rect const rect = m_impl->page_rect();
        return told->size() == 2 ? std::optional(std::pair(std::atoi((*told)[0].c_str()) + rect.x, std::atoi((*told)[1].c_str()) + rect.y)) : std::nullopt;
    }
    if (Impl::FrontPage const page = m_impl->front_page()) {
        // Found in the page's own frame, and given as a point of the window.
        std::optional<std::pair<int, int>> at = page->find_text(text, nth);
        if (at) {
            Rect const rect = m_impl->address_panel ? m_impl->panel_page_rect(m_impl->layout_chrome())
                : m_impl->address_dock ? m_impl->dock_page_rect(m_impl->layout_chrome()) : m_impl->page_rect();
            at->first += rect.x;
            at->second += rect.y;
        }
        return at;
    }
    std::size_t skip = nth;
    Impl::Tab* const tab = m_impl->active_tab();
    if (!tab || !tab->document || text.empty())
        return std::nullopt;
    ChromeLayout const chrome = m_impl->layout_chrome();
    std::optional<Impl::TextHit> const hit = m_impl->find_text_in(tab->layout.root, text, *tab, chrome, skip);
    if (hit)
        return std::make_pair(hit->x, hit->y);
    // Then the frames' documents, the found run's center moved by where its
    // frame's document sits on the page.
    std::function<std::optional<std::pair<int, int>>(DrawnFrames&)> const search
        = [&](DrawnFrames& drawn) -> std::optional<std::pair<int, int>> {
        for (auto& [element, frame] : drawn) {
            if (!frame.view)
                continue;
            if (std::optional<Impl::TextHit> const found = m_impl->find_text_in(frame.view->layout.root, text, *tab, chrome, skip)) {
                auto const [ox, oy] = Impl::origin_of(Impl::frames_to(*tab, element));
                return std::make_pair(found->x + static_cast<int>(std::lround(ox)), found->y + static_cast<int>(std::lround(oy)));
            }
            if (std::optional<std::pair<int, int>> const inner = search(frame.view->frames))
                return inner;
        }
        return std::nullopt;
    };
    return search(tab->frames);
}

ChromeLayout Browser::chrome_layout() const
{
    ChromeLayout chrome = m_impl->layout_chrome();
    if (Impl::FrontPage const page = m_impl->front_page()) {
        // The menus the page in front has open, and the panel under it, are
        // in its own frame: given here as they lie in the window.
        Rect const rect = m_impl->page_rect();
        ChromeLayout const its = page->chrome_layout();
        auto const placed = [&rect](Rect box) {
            if (!box.is_empty()) {
                box.x += rect.x;
                box.y += rect.y;
            }
            return box;
        };
        if (chrome.menus.empty()) {
            for (MenuBox const& menu : its.menus) {
                MenuBox moved;
                moved.box = placed(menu.box);
                for (Rect const& row : menu.rows)
                    moved.rows.push_back(placed(row));
                chrome.menus.push_back(std::move(moved));
            }
        }
        chrome.content = placed(its.content);
        chrome.status = placed(its.status);
        chrome.devtools = placed(its.devtools);
        chrome.devtools_tree = placed(its.devtools_tree);
        chrome.devtools_styles = placed(its.devtools_styles);
    }
    if (std::optional<line::Lies> const lies = m_impl->probe_layout()) {
        Rect const rect = m_impl->page_rect();
        auto const placed = [&rect](Rect box) {
            if (!box.is_empty()) {
                box.x += rect.x;
                box.y += rect.y;
            }
            return box;
        };
        bool const own = !chrome.menus.empty();
        for (std::vector<Rect> const& its : lies->menus) {
            if (own)
                break;
            MenuBox menu;
            for (Rect const& one : its)
                menu.rows.push_back(placed(one));
            if (!menu.rows.empty()) {
                menu.box = menu.rows.front();
                menu.rows.erase(menu.rows.begin());
            }
            chrome.menus.push_back(std::move(menu));
        }
        chrome.content = placed(lies->boxes[0]);
        chrome.status = placed(lies->boxes[1]);
        chrome.devtools = placed(lies->boxes[2]);
        chrome.devtools_tree = placed(lies->boxes[3]);
        chrome.devtools_styles = placed(lies->boxes[4]);
    }
    return chrome;
}

namespace {

// The first control with this name in the page's document, else in a
// frame's, each frame's document after the one it is in.
dom::Element const* control_named_anywhere(dom::Document const& document, DrawnFrames const& frames, std::string const& name)
{
    if (dom::Element const* const control = control_named(document, name))
        return control;
    for (auto const& [element, frame] : frames) {
        if (!frame.view)
            continue;
        if (dom::Element const* const control = control_named_anywhere(*frame.view->document, frame.view->frames, name))
            return control;
    }
    return nullptr;
}

}

bool Browser::focus_control(std::string const& name)
{
    if (std::optional<std::vector<std::string>> const told = m_impl->probe("focus_control", { name }); told && !told->empty())
        return !told->front().empty();
    if (m_impl->front_page()) {
        bool focused = false;
        m_impl->call_front([&focused, &name](Browser& page) { focused = page.focus_control(name); });
        return focused;
    }
    Impl::Tab* const tab = m_impl->active_tab();
    if (!tab || !tab->document)
        return false;
    dom::Element const* const control = control_named_anywhere(*tab->document, tab->frames, name);
    if (!control || !layout::is_control(*control))
        return false;
    m_impl->focus_control(*tab, control, false);
    m_impl->caret_to_end(*tab, *control);
    m_impl->relayout(*tab);
    m_impl->dirty.mark();
    return true;
}

std::optional<std::string> Browser::control_value(std::string const& name) const
{
    if (std::optional<std::vector<std::string>> const told = m_impl->probe("control_value", { name }))
        return told->empty() ? std::nullopt : std::optional(told->front());
    if (Impl::FrontPage const page = m_impl->front_page())
        return page->control_value(name);
    Impl::Tab const* const tab = m_impl->active_tab();
    if (!tab || !tab->document)
        return std::nullopt;
    dom::Element const* const control = control_named_anywhere(*tab->document, tab->frames, name);
    if (!control)
        return std::nullopt;
    return layout::control_value(*control, &tab->controls);
}

std::string Browser::focused_control_name() const
{
    if (!m_impl->address_focus && !m_impl->find_focus) {
        if (std::optional<std::vector<std::string>> const told = m_impl->probe("focused_control_name"); told && !told->empty())
            return told->front();
    }
    if (Impl::FrontPage const page = m_impl->front_page())
        return m_impl->address_focus || m_impl->find_focus ? std::string() : page->focused_control_name();
    Impl::Tab const* const tab = m_impl->active_tab();
    if (!tab || !tab->controls.focused)
        return "";
    // A control by its name; an element that has none (an editing host)
    // by its id.
    dom::Attr const* name = tab->controls.focused->find_attribute("name");
    if (!name)
        name = tab->controls.focused->find_attribute("id");
    return name ? name->value : "";
}

dom::Element const* Browser::focused_element() const
{
    if (m_impl->address_focus || m_impl->find_focus || m_impl->chrome_focus)
        return nullptr;
    Impl::Tab const* const tab = m_impl->active_tab();
    if (!tab || !tab->controls.focused || !tab->controls.focused->is_connected())
        return nullptr;
    return tab->controls.focused;
}

bool Browser::focus_element(dom::Element const& element)
{
    Impl::Tab* const tab = m_impl->active_tab();
    if (!tab || !tab->document || !Impl::tab_holds_node(*tab, &element))
        return false;
    dom::focus::Environment const env = m_impl->focus_environment(*tab);
    dom::Element const* target = &element;
    if (dom::ShadowRoot const* const shadow = element.shadow_root(); shadow && shadow->delegates_focus)
        target = dom::focus::focus_delegate(element, env);
    else if (!dom::focus::is_focusable_area(element, env))
        target = nullptr;
    if (!target)
        return false;
    m_impl->chrome_focus.reset();
    m_impl->blur_address();
    m_impl->focus_by_keyboard(*tab, *target);
    return true;
}

bool Browser::focus_element_with_id(std::string const& id)
{
    if (std::optional<std::vector<std::string>> const told = m_impl->probe("focus_element_with_id", { id }); told && !told->empty())
        return !told->front().empty();
    if (m_impl->front_page()) {
        bool focused = false;
        m_impl->call_front([&focused, &id](Browser& page) { focused = page.focus_element_with_id(id); });
        return focused;
    }
    Impl::Tab const* const tab = m_impl->active_tab();
    dom::Element const* const element = tab && tab->document ? element_by_id(*tab->document, id) : nullptr;
    return element && focus_element(*element);
}

std::string Browser::focused_element_id() const
{
    if (!m_impl->address_focus && !m_impl->find_focus && !m_impl->chrome_focus) {
        if (std::optional<std::vector<std::string>> const told = m_impl->probe("focused_element_id"); told && !told->empty())
            return told->front();
    }
    if (Impl::FrontPage const page = m_impl->front_page())
        return m_impl->address_focus || m_impl->find_focus || m_impl->chrome_focus ? std::string() : page->focused_element_id();
    Impl::Tab const* const tab = m_impl->active_tab();
    if (!tab || !tab->controls.focused)
        return "";
    dom::Attr const* const id = tab->controls.focused->find_attribute("id");
    return id ? id->value : "";
}

std::string Browser::selected_text() const
{
    if (std::optional<std::vector<std::string>> const told = m_impl->probe("selected_text"); told && !told->empty())
        return told->front();
    if (Impl::FrontPage const page = m_impl->front_page())
        return page->selected_text();
    Impl::Tab const* const tab = m_impl->active_tab();
    return tab ? Impl::selected_text(*tab) : std::string();
}

bool Browser::select_text(std::string const& text)
{
    if (std::optional<std::vector<std::string>> const told = m_impl->probe("select_text", { text }); told && !told->empty())
        return !told->front().empty();
    if (m_impl->front_page()) {
        bool selected = false;
        m_impl->call_front([&selected, &text](Browser& page) { selected = page.select_text(text); });
        if (selected)
            m_impl->blur_address();
        return selected;
    }
    Impl::Tab* const tab = m_impl->active_tab();
    if (!tab || text.empty())
        return false;
    std::u32string const needle = decode_utf8(text);
    // A line is a stretch of runs sharing a baseline, in tree order; the
    // text may span several of its runs. The page's runs first, then each
    // frame's.
    auto const find_in = [&](std::vector<layout::TextRun const*> const& runs) -> std::optional<Impl::Selection> {
        std::size_t line_start = 0;
        while (line_start < runs.size()) {
            std::size_t line_end = line_start + 1;
            while (line_end < runs.size() && runs[line_end]->baseline_y == runs[line_start]->baseline_y)
                ++line_end;
            std::u32string line;
            std::vector<std::size_t> starts; // each run's offset within `line`
            for (std::size_t i = line_start; i < line_end; ++i) {
                starts.push_back(line.size());
                line += runs[i]->text;
            }
            std::size_t const at = line.find(needle);
            if (at != std::u32string::npos) {
                auto const locate = [&](std::size_t index) {
                    std::size_t run = 0;
                    for (std::size_t k = 0; k < starts.size(); ++k) {
                        if (starts[k] <= index)
                            run = k;
                    }
                    return Impl::TextPosition { line_start + run, index - starts[run] };
                };
                return Impl::Selection { locate(at), locate(at + needle.size()) };
            }
            line_start = line_end;
        }
        return std::nullopt;
    };
    m_impl->clear_selection(*tab);
    if (std::optional<Impl::Selection> const found = find_in(tab->runs)) {
        tab->selection = *found;
        m_impl->blur_address();
        m_impl->dirty.mark();
        return true;
    }
    std::function<bool(DrawnFrames&)> const search = [&](DrawnFrames& drawn) {
        for (auto& [element, frame] : drawn) {
            if (!frame.view)
                continue;
            if (std::optional<Impl::Selection> const found = find_in(frame.view->runs)) {
                tab->selection = *found;
                tab->selection_frame = element;
                tab->selection_view = frame.view;
                m_impl->repaint_frames(*tab, Impl::frames_to(*tab, element));
                m_impl->blur_address();
                return true;
            }
            if (search(frame.view->frames))
                return true;
        }
        return false;
    };
    return search(tab->frames);
}

std::string Browser::find_status() const
{
    Impl::Tab const* const tab = m_impl->active_tab();
    return tab ? m_impl->find_status(*tab) : std::string();
}

void Browser::toggle_reader() { m_impl->toggle_reader(); }

std::size_t Browser::hint_count() const
{
    if (std::optional<std::vector<std::string>> const told = m_impl->probe("hint_count"); told && !told->empty())
        return static_cast<std::size_t>(std::atoi(told->front().c_str()));
    if (Impl::FrontPage const page = m_impl->front_page())
        return page->hint_count();
    return m_impl->hints_active ? m_impl->hints.size() : 0;
}

bool Browser::inspect_text(std::string const& text)
{
    if (std::optional<std::vector<std::string>> const told = m_impl->probe("inspect_text", { text }); told && !told->empty())
        return !told->front().empty();
    if (m_impl->front_page()) {
        bool inspected = false;
        m_impl->call_front([&inspected, &text](Browser& page) { inspected = page.inspect_text(text); });
        return inspected;
    }
    Impl::Tab* const tab = m_impl->active_tab();
    if (!tab || text.empty())
        return false;
    std::u32string const needle = decode_utf8(text);
    for (layout::TextRun const* const run : tab->runs) {
        if (run->element && run->text.find(needle) != std::u32string::npos) {
            m_impl->inspect(*tab, run->element);
            return true;
        }
    }
    return false;
}

std::string Browser::inspected_summary() const
{
    if (std::optional<std::vector<std::string>> const told = m_impl->probe("inspected_summary"); told && !told->empty())
        return told->front();
    if (Impl::FrontPage const page = m_impl->front_page())
        return page->inspected_summary();
    Impl::Tab const* const tab = m_impl->active_tab();
    return tab ? Impl::node_summary(tab->inspected) : std::string();
}

}
