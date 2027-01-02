#include "ui/BrowserImpl.h"

namespace sashfold::ui {

void Browser::Impl::call_front(std::function<void(Browser&)> const& job)
{
    Tab* const tab = address_panel ? panel_tab() : address_dock ? dock_tab() : active_tab();
    Engine* const engine = tab ? engine_of(*tab) : nullptr;
    if (!engine)
        return;
    if (!engine->threaded) {
        ask(*tab, job);
        return;
    }
    if (engine->line) // (a page in another process is not to be read in place)
        return;
    struct Done {
        std::mutex mutex;
        std::condition_variable told;
        bool begun = false;
        bool given_up = false;
        bool done = false;
    };
    std::shared_ptr<Done> const done = std::make_shared<Done>();
    ask(*tab, [job, done](Browser& page) {
        {
            std::lock_guard<std::mutex> const lock(done->mutex);
            if (done->given_up)
                return;
            done->begun = true;
        }
        job(page);
        {
            std::lock_guard<std::mutex> const lock(done->mutex);
            done->done = true;
        }
        done->told.notify_one();
    });
    std::unique_lock<std::mutex> lock(done->mutex);
    // (A page that waits for the reader's answer comes to nothing else
    // before it has one: the job is let go of, not waited for.)
    while (!done->told.wait_for(lock, std::chrono::milliseconds(20), [&done] { return done->done; })) {
        if (!done->begun && (dialogs->has_question(engine) || engine->waits_for_sign_in)) {
            done->given_up = true;
            break;
        }
    }
    lock.unlock();
    hear_pages();
}

void Browser::Impl::paint_for_shell(Browser& shell)
{
    Impl& page = *shell.m_impl;
    Engine& engine = *page.engine_self;
    std::uint64_t const paints = page.profile.paints;
    std::uint64_t const video_paints = page.profile.video_paints;
    Bitmap const& painted = shell.frame();
    bool const whole = page.profile.paints != paints || !engine.picture;
    if (!whole && page.profile.video_paints == video_paints)
        return;
    engine.picture = std::make_shared<PagePicture const>(std::make_shared<Bitmap const>(painted));
    ++engine.pictures;
    if (whole)
        ++engine.whole_pictures;
}

std::optional<PageDrawn> Browser::Impl::Engine::carried(std::shared_ptr<PagePicture const> shown, std::shared_ptr<PicturePatches const> on_it,
    std::optional<std::shared_ptr<ScrollPicture const>> scroll)
{
    if (scroll)
        scroll_said = std::move(*scroll);
    std::optional<PageDrawn> read = reader.read(sender.say({ std::move(shown), scroll_said, std::move(on_it) }));
    if (!read) {
        // (The page's own code made it: once the page is another process,
        // this is that process's end.)
        std::cerr << "engine: a page's picture could not be read\n";
    }
    return read;
}

void Browser::Impl::Engine::say_away(std::shared_ptr<PagePicture const> shown, std::shared_ptr<PicturePatches const> on_it,
    std::optional<std::shared_ptr<ScrollPicture const>> scroll, bool whole)
{
    if (scroll)
        scroll_said = std::move(*scroll);
    away->drawn(sender.say({ std::move(shown), scroll_said, std::move(on_it) }), whole);
}

void Browser::Impl::Engine::take_drawn(PageDrawn drawn, bool whole)
{
    picture = std::move(drawn.picture);
    patches = std::move(drawn.patches);
    scroll_picture = std::move(drawn.scroll);
    ++pictures;
    if (whole)
        ++whole_pictures;
}

std::shared_ptr<Bitmap> Browser::Impl::bitmap_to_show(int columns, int rows, std::optional<Color> fill)
{
    if (engine_self && engine_self->threaded)
        return fill ? engine_self->sender.pool().picture(columns, rows, *fill) : engine_self->sender.pool().unpainted(columns, rows);
    return std::make_shared<Bitmap>(columns, rows, fill.value_or(Color::rgba(0, 0, 0, 0)));
}

std::shared_ptr<Bitmap const> Browser::Impl::to_show(std::shared_ptr<Bitmap const> painted)
{
    if (!painted || painted->block() || painted->pixels().size() <= small_picture_bytes || !engine_self || !engine_self->threaded)
        return painted;
    std::shared_ptr<Bitmap> const in_block = bitmap_to_show(painted->width(), painted->height(), std::nullopt);
    std::ranges::copy(painted->pixels(), in_block->writable_pixels().begin());
    return in_block;
}

void Browser::Impl::take_picture()
{
    Tab* const tab = active_tab();
    if (!tab)
        return;
    tell_shown();
    take_framed_pictures();
    if (page_threads) {
        // What the page's thread last published; nothing is asked for.
        // (That of the page the tab is leaving, until the next has come.)
        Engine* const engine = tab->left ? tab->left->engine.get() : engine_of(*tab);
        if (tab->left && picture_of == engine)
            return;
        std::lock_guard<std::mutex> const lock(engine->mutex);
        if (engine != picture_of) {
            // Another tab's page is the one shown now: its picture as
            // it stands, which is none until it has painted once.
            picture_of = engine;
            shown_picture = engine->picture;
            shown_patches = engine->patches;
            shown_scroll = engine->scroll_picture;
            scroll_current = shown_scroll != nullptr;
            wheels_sent.clear();
            inner_wheels_sent.clear();
            engine->pictures_taken = engine->pictures;
            engine->whole_pictures_taken = engine->whole_pictures;
            return;
        }
        if (engine->pictures != engine->pictures_taken) {
            content_dirty = true;
            if (engine->whole_pictures != engine->whole_pictures_taken)
                content_whole = true;
            engine->pictures_taken = engine->pictures;
            engine->whole_pictures_taken = engine->whole_pictures;
            shown_picture = engine->picture;
            shown_patches = engine->patches;
            // A picture said without another to scroll (a video's new
            // frame painted alone) is ahead of the one there is.
            scroll_current = false;
        }
        if (shown_scroll != engine->scroll_picture) {
            shown_scroll = engine->scroll_picture;
            scroll_current = shown_scroll != nullptr;
            // The steps the page has taken are in its picture.
            while (shown_scroll && !wheels_sent.empty() && wheels_sent.front().first <= shown_scroll->wheels_applied)
                wheels_sent.pop_front();
            while (shown_scroll && !inner_wheels_sent.empty() && inner_wheels_sent.front().step <= shown_scroll->wheels_applied)
                inner_wheels_sent.pop_front();
            content_dirty = true;
        }
        return;
    }
    ask(*tab, paint_for_shell);
    Engine& engine = *tab->engine;
    if (engine.pictures != engine.pictures_taken) {
        content_dirty = true;
        if (engine.whole_pictures != engine.whole_pictures_taken)
            content_whole = true;
        engine.pictures_taken = engine.pictures;
        engine.whole_pictures_taken = engine.whole_pictures;
    }
    shown_picture = engine.picture;
}

Browser::Impl::Where Browser::Impl::where_now()
{
    Where where;
    Tab& tab = tabs.front();
    where.history.reserve(tab.history.size());
    for (HistoryEntry const& entry : tab.history)
        where.history.push_back(said::bare(entry));
    where.index = tab.index;
    where.navigating = tab.navigating.has_value()
        || std::any_of(pending.begin(), pending.end(), [](Pending const& load) { return load.tab == 0; });
    if (tab.navigating)
        where.load_address = tab.navigating->load.url.serialize();
    else if (auto const load = std::find_if(pending.begin(), pending.end(), [](Pending const& one) { return one.tab == 0; }); load != pending.end())
        where.load_address = load->url.serialize();
    where.loads_heard = tab.loads_heard;
    where.loads_begun = tab.loads_begun;
    return where;
}

void Browser::Impl::say_where()
{
    if (!engine_self || !engine_self->threaded || tabs.empty())
        return;
    Where now = where_now();
    if (where_said && *where_said == now)
        return;
    where_said = now;
    std::vector<std::uint8_t> const bytes = said::encode(now);
    if (engine_self->away) {
        engine_self->away->where(bytes);
        return;
    }
    std::optional<Where> heard = said::decode_where(bytes.data(), bytes.size());
    if (!heard) {
        std::cerr << "engine: where a page is could not be read\n";
        return;
    }
    now = std::move(*heard);
    std::lock_guard<std::mutex> const lock(engine_self->mutex);
    engine_self->take_where(std::move(now));
}

void Browser::Impl::say_tab_shown(dom::Document const* document)
{
    Tab* const tab = engine_self ? (tabs.empty() ? nullptr : &tabs.front()) : tab_of(document);
    HistoryEntry const* const entry = tab ? tab->current() : nullptr;
    if (!entry || tab->side || entry->internal)
        return;
    // (A document whose first scripts run has not loaded, whatever became of
    // the load that brought it.)
    bool const loading = tab_loading(*tab) || !tab->realm || !tab->realm->completely_loaded();
    if (std::shared_ptr<PageAway> const& window = window_away())
        window->extension_shows({ page_address(*entry).serialize(), entry->title, loading });
    else
        extensions->bus().tab_shows(tab_id(*tab), page_address(*entry).serialize(), entry->title, loading);
}

bool Browser::Impl::hear_where(Tab& tab, Where where)
{
    for (HistoryEntry& entry : where.history) {
        if (!tab.engine)
            break;
        if (entry.elsewhere != 0 && entry.elsewhere <= tab.engine->places.size()) {
            entry = tab.engine->places[entry.elsewhere - 1];
            continue;
        }
        // (A file is the reader's to open.)
        if (entry.elsewhere == 0 && tab.engine->may_be_at(entry) && may_name(*tab.engine, entry.url) && may_name(*tab.engine, entry.final_url))
            continue;
        std::cerr << "a page said that it is at " << entry.final_url.serialize() << ", which is not its own: it is ended\n";
        std::lock_guard<std::mutex> const lock(tab.engine->mutex);
        tab.engine->lost = true;
        return false;
    }
    bool changed = tab.index != where.index || tab.history.size() != where.history.size() || tab.navigating.has_value() != where.navigating;
    for (std::size_t i = 0; !changed && i < where.history.size(); ++i) {
        HistoryEntry const& was = tab.history[i];
        HistoryEntry const& is = where.history[i];
        changed = was.title != is.title || was.internal != is.internal || was.error != is.error
            || was.unloaded != is.unloaded || was.url.serialize() != is.url.serialize()
            || was.final_url.serialize() != is.final_url.serialize();
    }
    if (tab.engine)
        tab.engine->own_page_shown |= shows_own_page(tab);
    tab.history = std::move(where.history);
    tab.index = where.index;
    if (tab.engine)
        tab.engine->own_page_shown |= shows_own_page(tab);
    tab.loads_heard = where.loads_heard;
    tab.loads_begun = where.loads_begun;
    if (tab.loads_heard >= tab.loads_sent)
        tab.load_address = std::move(where.load_address);
    if (where.navigating) {
        Navigating on_its_way; // only that there is one: the load itself is the engine's
        tab.navigating = std::move(on_its_way);
    } else {
        tab.navigating.reset();
    }
    return changed;
}

bool Browser::Impl::shows_own_page(Tab const& tab)
{
    HistoryEntry const* const entry = tab.current();
    return entry && entry->internal && entry->url.scheme == "about" && !is_about_blank(entry->url);
}

void Browser::Impl::hear_wheres()
{
    if (!page_threads)
        return;
    for (Tab& tab : tabs) {
        if (!tab.engine || !tab.engine->threaded)
            continue;
        std::optional<Where> where;
        {
            std::lock_guard<std::mutex> const lock(tab.engine->mutex);
            where = std::exchange(tab.engine->where, std::nullopt);
        }
        if (where && hear_where(tab, std::move(*where))) {
            if (&tab == active_tab())
                sync_address();
            dirty.mark();
        }
    }
}

Browser::Impl::Said Browser::Impl::say()
{
    Said said;
    Tab& tab = tabs.front();
    // Where the painting left the places of frames open for pages of their own.
    if (!tab.away_marks.empty()) {
        ChromeLayout const c = layout_chrome();
        for (paint::PaintedPicture const& placed : tab.painted_pictures) {
            auto const mark = tab.away_marks.find(placed.bitmap);
            if (mark == tab.away_marks.end() || placed.refused)
                continue;
            said.frames.push_back({ mark->second, Rect { c.content.x + placed.rect.x, c.content.y + placed.rect.y, placed.rect.width, placed.rect.height },
                Rect { c.content.x + placed.drawn.x, c.content.y + placed.drawn.y, placed.drawn.width, placed.drawn.height } });
        }
    }
    static_cast<Where&>(said) = where_now();
    where_said = said;
    said.status = tab.status;
    if (icon_said != tab.favicon) {
        said.icon = said_icon(tab.favicon.get());
        icon_said = tab.favicon;
    }
    said.favicon_key = tab.favicon_key;
    said.fullscreen = page_fullscreen();
    said.recording = tab.recording;
    said.menu_open = menus_open();
    said.modal = said.menu_open || hints_active;
    said.guards_leaving = tab.realm && tab.realm->guards_leaving();
    said.field_message = own_field_message();
    said.picker = own_picker();
    said.find_status = find_status(tab);
    said.window_request = window_request;
    window_request = Browser::WindowRequest::None;
    if (bookmarks_known != bookmarks.changes()) {
        said.bookmarks = bookmarks;
        bookmarks_known = bookmarks.changes();
    }
    tell_gone_capture_questions();
    said.requests = std::move(shell_requests);
    shell_requests.clear();
    if (tab.panel && tab.document) {
        // As wide as its document asks to be, as each browser sizes a
        // popup of its own: Chrome's is the narrowest its content fits
        // in, Firefox's the width at which nothing in it has to wrap.
        // Neither depends on the room the popup has now, so a width in
        // percent of that room does not hold it small.
        bool const firefox = tab.current() && tab.current()->final_url.scheme == "moz-extension";
        float const across = firefox ? tab.content_widths.max : tab.content_widths.min;
        said.wanted_width = static_cast<int>(std::ceil(across > 0 ? across : tab.layout.root.width));
        said.wanted_height = static_cast<int>(std::ceil(tab.layout.page_height));
    }
    return said;
}

void Browser::Impl::hear(Tab& tab, Said said)
{
    Engine& engine = *tab.engine;
    if (tab.frame_places != said.frames) {
        tab.frame_places = std::move(said.frames);
        tell_framed_rooms(tab);
        content_dirty = true;
        dirty.mark();
    }
    bool const front = &tab == active_tab();
    bool changed = tab.status != said.status;
    changed = hear_where(tab, std::move(static_cast<Where&>(said))) || changed;
    tab.status = std::move(said.status);
    if (said.icon) {
        if (std::optional<std::shared_ptr<Bitmap const>> icon = read_icon(*said.icon)) {
            bool const same = tab.favicon && *icon ? tab.favicon->width() == (*icon)->width() && tab.favicon->pixels() == (*icon)->pixels() : tab.favicon == *icon;
            if (!same) {
                tab.favicon = std::move(*icon);
                changed = true;
            }
            // (A page that has no bookmarks leaves it to the window to keep
            // its icon with the one that is for it.)
            if (HistoryEntry const* const entry = tab.current(); entry && tab.favicon && engine.kind == PageKind::Web)
                keep_bookmark_icon(*entry, *tab.favicon);
        } else {
            std::cerr << "what a page said of its icon could not be read (" << said.icon->size() << " bytes)\n";
        }
    }
    tab.favicon_key = std::move(said.favicon_key);
    if (tab.page_fullscreen != said.fullscreen || tab.page_find_status != said.find_status
        || tab.page_menu_open != said.menu_open || tab.page_field_message != said.field_message) {
        tab.page_fullscreen = said.fullscreen;
        tab.page_find_status = std::move(said.find_status);
        tab.page_field_message = std::move(said.field_message);
        changed = true;
    }
    if (tab.recording != said.recording) {
        tab.recording = said.recording;
        changed = true;
    }
    tab.page_picker = std::move(said.picker);
    tab.page_modal = said.modal;
    tab.page_menu_open = said.menu_open;
    if (tab.panel && (tab.panel_wants_width != said.wanted_width || tab.panel_wants_height != said.wanted_height)) {
        tab.panel_wants_width = said.wanted_width;
        tab.panel_wants_height = said.wanted_height;
        changed = true;
    }
    tab.guards_leaving = said.guards_leaving;
    if (engine.threaded) {
        if (tab.page_cursor != said.cursor || tab.page_text_input != said.text_input_area)
            changed = true;
        tab.page_cursor = said.cursor;
        tab.page_text_input = said.text_input_area;
        tab.page_profile = said.profile;
        tab.page_account = said.account;
        tab.page_loading = said.loading;
    }
    // (A page has the window fill the screen, or leave it, and no more.)
    if ((said.window_request == Browser::WindowRequest::EnterFullscreen || said.window_request == Browser::WindowRequest::ExitFullscreen) && front)
        window_request = said.window_request;
    tell_of_its_site(tab);
    if (said.bookmarks && engine.kind != PageKind::Web) {
        bookmarks = std::move(*said.bookmarks);
        engine.bookmarks_told = bookmarks.changes();
        changed = true;
    }
    for (ShellRequest& request : said.requests)
        engine.requests.push_back({ std::move(request), engine.own_page_shown && engine.kind != PageKind::Web });
    engine.own_page_shown = shows_own_page(tab);
    settle_left(tab);
    if (changed) {
        if (front)
            sync_address();
        dirty.mark();
    }
}

void Browser::Impl::leave_script(Tab& tab)
{
    if (Engine* const engine = engine_of(tab); engine && engine->threaded) {
        engine->interrupt = true;
        if (engine->line) {
            engine->leave_away(true);
            return;
        }
        // Held up by a question of signing in, it is held up by a
        // request: that ends, and the question with it.
        if (engine->waits_for_sign_in)
            engine->stop_requests(false);
    }
}

void Browser::Impl::script_left()
{
    if (engine_self)
        engine_self->interrupt.store(false, std::memory_order_relaxed);
}

void Browser::Impl::ask(Tab& tab, std::function<void(Browser&)> const& job, bool a_move) { ask(tab, job, nullptr, a_move); }

void Browser::Impl::ask(Tab& tab, std::shared_ptr<std::vector<std::uint8_t> const> const& news, bool a_move)
{
    ask(tab, [news](Browser& page) { page.m_impl->hear_news(page, *news); }, news.get(), a_move);
}

void Browser::Impl::ask(Tab& tab, std::function<void(Browser&)> const& job, std::vector<std::uint8_t> const* news, bool a_move)
{
    Engine* const engine = engine_of(tab);
    if (!engine)
        return;
    std::shared_ptr<Engine> const held = tab.engine; // the job may close its own tab
    // Its part of the window, and the display's scale, as they are now:
    // a page always knows the room it has, as a whole shell's does.
    Rect const rect = room_of(tab);
    if (engine->threaded) {
        // Handed to the page's thread, with what the page is to be told
        // first; nothing is waited for. A move of the pointer takes the
        // place of the move before it that the page has not got to.
        {
            std::lock_guard<std::mutex> const lock(engine->mutex);
            engine->told_rect = rect;
            engine->told_scale = scale;
            if (engine->kind != PageKind::Web && engine->bookmarks_told != bookmarks.changes()) {
                engine->told_bookmarks = bookmarks;
                engine->bookmarks_told = bookmarks.changes();
            }
            if (engine->zoom_told != zoom_changes) {
                engine->told_zoom = std::make_pair(zooms_of(*engine), default_zoom);
                engine->zoom_told = zoom_changes;
            }
            if (engine->line) {
                if (clock)
                    engine->told_clock = clock();
                engine->tell_away(news, a_move, std::exchange(engine->told_zoom, std::nullopt));
                return;
            }
            if (a_move && engine->last_job_is_a_move && !engine->jobs.empty())
                engine->jobs.back() = job;
            else
                engine->jobs.push_back(job);
            engine->last_job_is_a_move = a_move;
        }
        engine->wake.notify_one();
        return;
    }
    Impl& page = engine->page();
    if (engine->bookmarks_told != bookmarks.changes()) {
        page.bookmarks = bookmarks;
        page.bookmarks_known = bookmarks.changes();
        engine->bookmarks_told = bookmarks.changes();
    }
    if (engine->zoom_told != zoom_changes) {
        page.take_zoom(zoom_levels, default_zoom);
        engine->zoom_told = zoom_changes;
    }
    page.take_room(rect, scale);
    job(*engine->browser);
    hear(tab, page.say());
}

void Browser::Impl::take_zoom(std::map<std::string, int> levels, int normal)
{
    zoom_levels = std::move(levels);
    default_zoom = normal;
    ++zoom_changes;
    dirty.mark();
}

void Browser::Impl::take_room(Rect const& rect, float to_scale)
{
    if (width == std::max(rect.width, 1) && height == std::max(rect.height, 1) && scale == to_scale)
        return;
    width = std::max(rect.width, 1);
    height = std::max(rect.height, 1);
    if (scale != to_scale) {
        scale = to_scale;
        theme = base_theme.scaled(scale);
    }
    dirty.mark();
}

void Browser::Impl::run_engine(std::shared_ptr<Engine> const self, EngineSetup setup)
{
    using steady = std::chrono::steady_clock;
    platform::MemoryWatch::add_page_thread(); // should memory run away, this thread says where it stood
    // A fetch that waits for the reader to sign in lets the window read
    // the page meanwhile, as a page's own question does (ask_reader).
    net::set_thread_turn(
        [engine = self.get()] {
            engine->waits_for_sign_in = true;
            if (engine->away)
                engine->away->waits_for_sign_in(true);
            // (The reader went elsewhere just before: leave_script did
            // not see it wait.)
            if (engine->interrupt)
                engine->stop_requests(false);
            engine->turn.unlock();
        },
        [engine = self.get()] {
            engine->turn.lock();
            engine->waits_for_sign_in = false;
            if (engine->away)
                engine->away->waits_for_sign_in(false);
        });
    {
        std::lock_guard<std::mutex> const turn(self->turn);
        self->browser = make_page(std::move(setup), *self);
        self->page().engine_weak = self;
    }
    // No more pictures a second than a display shows.
    constexpr auto frame_interval = std::chrono::milliseconds(7);
    steady::time_point painted_at {};
    std::optional<steady::time_point> wake_at = steady::now();
    std::string said_before;
    // Made when the page first has a video to show; `composing` while
    // the picture last handed to it had one.
    std::unique_ptr<PageCompositor> compositor;
    bool composing = false;
    bool hidden_before = false;
    steady::time_point shed_at = steady::now(); // when the page's garbage was last looked at
    bool follows = self->follows; // (and its first document has not come)
    std::uint64_t const page_before = follows && !self->page().tabs.empty() && self->page().tabs.front().current() ? self->page().tabs.front().current()->page : 0;
    std::uint64_t const loads_before = follows && !self->page().tabs.empty() ? self->page().tabs.front().loads_heard : 0;
    for (;;) {
        std::deque<std::function<void(Browser&)>> batch;
        Rect rect;
        float scale = 1;
        std::optional<Bookmarks> marks;
        std::optional<std::pair<std::map<std::string, int>, int>> zooms;
        {
            std::unique_lock<std::mutex> lock(self->mutex);
            auto const something = [&] { return self->stopping.load() || !self->jobs.empty() || self->poked; };
            if (wake_at)
                self->wake.wait_until(lock, *wake_at, something);
            else
                self->wake.wait(lock, something);
            if (self->stopping.load())
                break;
            batch.swap(self->jobs);
            self->last_job_is_a_move = false;
            self->poked = false;
            rect = self->told_rect;
            scale = self->told_scale;
            marks = std::move(self->told_bookmarks);
            self->told_bookmarks.reset();
            zooms = std::move(self->told_zoom);
            self->told_zoom.reset();
        }
        std::shared_ptr<Bitmap const> picture;
        std::shared_ptr<PagePicture const> parts; // or, drawn on the GPU, its parts
        std::shared_ptr<ScrollPicture const> scroll; // and, painted whole, what the window scrolls of it
        std::vector<VideoLayer> layers;
        bool whole = false;
        bool hidden = false;
        Said said;
        std::string said_now;
        {
            std::lock_guard<std::mutex> const turn(self->turn);
            // SASHFOLD_TRACE_FRAMES: a turn of this thread of a quarter
            // of a second or more, and where it went — what the shell
            // waits on before it hears anything the page said.
            static bool const traced = [] { char const* const asked = std::getenv("SASHFOLD_TRACE_FRAMES"); return asked && *asked && *asked != '0'; }();
            steady::time_point const began = steady::now();
            Impl& page = self->page();
            Profile const profile_before = page.profile;
            page.take_room(rect, scale);
            if (marks) {
                page.bookmarks = std::move(*marks);
                page.bookmarks_known = page.bookmarks.changes();
            }
            if (zooms)
                page.take_zoom(std::move(zooms->first), zooms->second);
            for (std::function<void(Browser&)> const& job : batch)
                job(*self->browser);
            steady::time_point const jobs_done = steady::now();
            if (self->browser->load_ready())
                self->browser->tick();
            self->browser->run_scripts();
            steady::time_point const scripts_done = steady::now();
            struct TurnReport {
                bool traced;
                steady::time_point began, jobs_done, scripts_done;
                std::size_t jobs;
                Profile const& before;
                Profile const& after;
                ~TurnReport()
                {
                    steady::time_point const ended = steady::now();
                    auto const ms = [](steady::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
                    if (traced && ms(ended - began) >= 250)
                        std::cerr << "engine: " + trace_stamp() + "turn " + std::to_string(ms(ended - began)) + " ms — " + std::to_string(jobs)
                                + " jobs " + std::to_string(ms(jobs_done - began)) + " ms, scripts " + std::to_string(ms(scripts_done - jobs_done))
                                + " ms, paint and the rest " + std::to_string(ms(ended - scripts_done)) + " ms; of all of it "
                                + std::to_string(after.restyles - before.restyles) + " restyles in " + std::to_string(after.restyle_ms - before.restyle_ms)
                                + " ms (" + std::to_string(after.restyled_elements - before.restyled_elements) + " elements, "
                                + std::to_string(after.whole_restyles - before.whole_restyles) + " whole), " + std::to_string(after.relayouts - before.relayouts)
                                + " layouts in " + std::to_string(after.relayout_ms - before.relayout_ms) + " ms, sheets "
                                + std::to_string(after.sheets_ms - before.sheets_ms) + " ms\n";
                }
            } const report { traced, began, jobs_done, scripts_done, batch.size(), profile_before, page.profile };
            if (follows) {
                Tab const& its = page.tabs.front();
                bool const over = its.loads_heard > loads_before && !self->browser->page_loading();
                follows = !over && its.current() && its.current()->page == page_before;
            }
            if (!follows && page.page_shown && self->browser->needs_paint() && steady::now() - painted_at >= frame_interval) {
                std::uint64_t const paints = page.profile.paints;
                std::uint64_t const video_paints = page.profile.video_paints;
                std::uint64_t const canvas_frames = page.profile.canvas_frames_apart;
                page.said_by_compositor = compositor != nullptr;
                Bitmap const& painted = self->browser->frame();
                // (A canvas's new drawing, handed over with the page's parts
                // as they were: said as a painting of the page is.)
                whole = page.profile.paints != paints || page.profile.canvas_frames_apart != canvas_frames;
                if (whole || page.profile.video_paints != video_paints) {
                    if (page.painted_in_parts && page.painted_scroll)
                        parts = std::make_shared<PagePicture const>(page.painted_scroll, painted.width(), painted.height(), page.theme.content_background);
                    else {
                        std::shared_ptr<Bitmap> const copy = page.bitmap_to_show(painted.width(), painted.height(), std::nullopt);
                        std::ranges::copy(painted.pixels(), copy->writable_pixels().begin());
                        picture = copy;
                    }
                    if (whole)
                        scroll = page.painted_scroll;
                    // Where the painting left a video's place open, and
                    // whose pictures go there.
                    Tab const& its = page.tabs.front();
                    page.settle_refused_layers(page.tabs.front());
                    if (!its.video_pipelines.empty()) {
                        ChromeLayout const c = page.layout_chrome();
                        for (paint::PaintedPicture const& placed : its.painted_pictures) {
                            auto const layer = its.video_pipelines.find(placed.bitmap);
                            if (layer == its.video_pipelines.end() || placed.refused)
                                continue;
                            layers.push_back({ Rect { c.content.x + placed.rect.x, c.content.y + placed.rect.y, placed.rect.width, placed.rect.height },
                                Rect { c.content.x + placed.drawn.x, c.content.y + placed.drawn.y, placed.drawn.width, placed.drawn.height },
                                layer->second, dynamic_cast<PlayingPicture const*>(layer->second.get()) == nullptr, placed.placed });
                        }
                    }
                }
                painted_at = steady::now();
            }
            // (A page nobody sees keeps no memory ready to paint in.)
            if (!page.page_shown && !hidden_before)
                self->sender.pool().let_go();
            hidden = hidden_before = !page.page_shown;
            said = page.say();
            said.cursor = self->browser->cursor();
            said.text_input_area = page.page_shown ? self->browser->text_input_area() : std::nullopt;
            said.profile = page.profile;
            said.account = self->browser->engine_account();
            said.loading = self->browser->page_loading();
            said_now = page.said_in_short(said);
            // When the next turn is due: now, while there is a step of
            // loading to take or a picture owed; at the next timer; and
            // a moment on, while something is on its way.
            wake_at.reset();
            steady::time_point const now = steady::now();
            if (self->browser->load_ready()) {
                wake_at = now;
            } else {
                if (std::optional<double> const due = self->browser->next_timer_ms())
                    wake_at = now + std::chrono::microseconds(static_cast<long long>(std::max(0.0, *due) * 1000.0));
                if (page.page_shown && self->browser->needs_paint()) {
                    steady::time_point const frame_at = painted_at + frame_interval;
                    if (!wake_at || frame_at < *wake_at)
                        wake_at = frame_at;
                }
                if (said.loading) {
                    steady::time_point const look_at = now + std::chrono::milliseconds(8);
                    if (!wake_at || look_at < *wake_at)
                        wake_at = look_at;
                }
            }
            // A page that has done its loading is collected now and then,
            // if its heap has grown: a turn is taken for that alone when
            // nothing else wakes the page.
            constexpr auto shed_every = std::chrono::seconds(10);
            if (!said.loading && now - shed_at >= shed_every) {
                self->browser->shed_quiet_memory();
                shed_at = now;
            }
            if (self->browser->has_memory_to_shed()) {
                steady::time_point const shed_due = std::max(shed_at + shed_every, now + std::chrono::seconds(1));
                if (!wake_at || shed_due < *wake_at)
                    wake_at = shed_due;
            }
        }
        // A page with a video in it is said by its compositor, which
        // puts the video's pictures on it as they come due — now, and
        // for as long as this thread is kept by the turn after this.
        // Once there is a compositor every picture goes through it, so
        // that they are said in the order they were painted. A page
        // that is not shown has nothing put on it.
        if (compositor && std::exchange(self->page().clock_jumped, false))
            compositor->poke();
        if (picture && (compositor || !layers.empty())) {
            if (!compositor) {
                compositor = std::make_unique<PageCompositor>(
                    [engine = self.get()](std::shared_ptr<Bitmap const> page, std::shared_ptr<PicturePatches const> patches,
                        bool page_is_new, bool painted_whole) {
                        std::lock_guard<std::mutex> const saying(engine->drawn_mutex);
                        std::optional<std::shared_ptr<ScrollPicture const>> its_scroll;
                        {
                            std::lock_guard<std::mutex> const lock(engine->mutex);
                            if (engine->scroll_submitted && engine->scroll_submitted->first == page) {
                                its_scroll = std::move(engine->scroll_submitted->second);
                                engine->scroll_submitted.reset();
                            }
                        }
                        if (engine->away) {
                            engine->say_away(page ? std::make_shared<PagePicture const>(std::move(page)) : nullptr, std::move(patches),
                                std::move(its_scroll), page_is_new && painted_whole);
                            return;
                        }
                        if (std::optional<PageDrawn> drawn = engine->carried(
                                page ? std::make_shared<PagePicture const>(std::move(page)) : nullptr, std::move(patches), std::move(its_scroll))) {
                            std::lock_guard<std::mutex> const lock(engine->mutex);
                            engine->take_drawn(std::move(*drawn), page_is_new && painted_whole);
                        }
                        if (engine->wake_shell)
                            engine->wake_shell();
                    },
                    // Where the shell draws layers, a video's frame is
                    // scaled into its place by the window's compositor.
                    self->page().in_layers);
            }
            composing = !layers.empty();
            if (whole) {
                std::lock_guard<std::mutex> const lock(self->mutex);
                self->scroll_submitted = { picture, std::move(scroll) };
            }
            compositor->submit(std::move(picture), std::move(layers), whole);
            picture = nullptr;
        } else if (hidden && composing) {
            compositor->submit(nullptr, {}, false);
            composing = false;
        }
        // Said when it is news: another picture, something asked of the
        // shell, or words that differ from the last said.
        if (picture)
            parts = std::make_shared<PagePicture const>(std::move(picture));
        bool const news = parts || !said.requests.empty() || said.bookmarks || said.icon
            || said.window_request != Browser::WindowRequest::None || said_now != said_before || std::exchange(self->page().say_again, false);
        if (!news)
            continue;
        said_before = std::move(said_now);
        if (self->away) {
            if (parts) {
                std::lock_guard<std::mutex> const saying(self->drawn_mutex);
                self->say_away(std::move(parts), nullptr,
                    whole ? std::optional<std::shared_ptr<ScrollPicture const>>(std::move(scroll)) : std::nullopt, whole);
            }
            self->away->said(said::encode(said));
            continue;
        }
        // To the window as bytes, and read there; the reader's bookmarks are
        // the browser's own page's to say, which stays in this process.
        {
            std::vector<std::uint8_t> const bytes = said::encode(said);
            std::optional<Said> heard = said::decode_said(bytes.data(), bytes.size());
            if (!heard) {
                // (The page's own code made it: once the page is another
                // process, this is that process's end.)
                std::cerr << "engine: what a page said could not be read\n";
                continue;
            }
            heard->bookmarks = std::move(said.bookmarks);
            said = std::move(*heard);
        }
        {
            std::unique_lock<std::mutex> saying(self->drawn_mutex, std::defer_lock);
            std::optional<PageDrawn> drawn;
            if (parts) {
                saying.lock();
                drawn = self->carried(std::move(parts), nullptr,
                    whole ? std::optional<std::shared_ptr<ScrollPicture const>>(std::move(scroll)) : std::nullopt);
            }
            std::lock_guard<std::mutex> const lock(self->mutex);
            self->take_said(std::move(said));
            if (drawn)
                self->take_drawn(std::move(*drawn), whole);
        }
        if (self->wake_shell)
            self->wake_shell();
    }
    compositor.reset(); // its thread ends before the page whose pictures it shows
    // The page ends where it lived. A tab that was closed leaves its
    // history, with its pages, for whoever asks it back.
    {
        std::lock_guard<std::mutex> const turn(self->turn);
        self->page().unload_page();
        std::shared_ptr<KeptHistory> leave;
        {
            std::lock_guard<std::mutex> const lock(self->mutex);
            leave = self->leave_history;
        }
        if (leave) {
            Tab& its = self->page().tabs.front();
            if (HistoryEntry* const entry = its.current())
                entry->scroll_y = its.scroll_y;
            std::lock_guard<std::mutex> const lock(leave->mutex);
            leave->history = std::move(its.history);
            leave->ready = true;
        }
        self->browser.reset();
    }
    platform::MemoryWatch::remove_page_thread();
    std::lock_guard<std::mutex> const lock(self->mutex);
    self->finished = true;
}

std::string Browser::Impl::said_in_short(Said const& said) const
{
    std::string words = std::to_string(said.index) + '/' + std::to_string(said.history.size()) + '\n' + said.status + '\n'
        + said.find_status + '\n' + said.favicon_key + '\n';
    if (said.index < said.history.size()) {
        HistoryEntry const& entry = said.history[said.index];
        words += entry.url.serialize() + '\n' + entry.final_url.serialize() + '\n' + entry.title + '\n' + entry.error + '\n';
    }
    words += std::to_string(said.navigating) + std::to_string(said.fullscreen) + std::to_string(said.modal)
        + std::to_string(said.menu_open) + recording_words(said.recording) + std::to_string(said.loading) + std::to_string(said.guards_leaving)
        + std::to_string(static_cast<int>(said.cursor));
    words += ' ' + std::to_string(said.wanted_width) + 'x' + std::to_string(said.wanted_height);
    for (said::FramePlace const& place : said.frames) {
        words += " f" + std::to_string(place.number);
        for (Rect const& at : { place.rect, place.drawn })
            words += ':' + std::to_string(at.x) + ',' + std::to_string(at.y) + ',' + std::to_string(at.width) + ',' + std::to_string(at.height);
    }
    if (said.text_input_area) {
        words += ' ' + std::to_string(said.text_input_area->x) + ',' + std::to_string(said.text_input_area->y) + ','
            + std::to_string(said.text_input_area->height);
    }
    if (said.field_message) {
        Rect const& field = said.field_message->field;
        words += '\n' + said.field_message->text + ' ' + std::to_string(field.x) + ',' + std::to_string(field.y) + ','
            + std::to_string(field.width) + ',' + std::to_string(field.height);
    }
    if (said.picker) {
        words += '\n' + said.picker->name + ' ' + std::to_string(said.picker->box.x) + ',' + std::to_string(said.picker->box.y);
        for (PickerPart const& part : said.picker->parts)
            words += '\n' + part.name + '=' + part.value + (part.focused ? '*' : ' ') + (part.chosen ? '+' : ' ');
    }
    return words;
}

void Browser::Impl::hear_pages()
{
    if (!page_threads)
        return;
    if (pages_away) {
        // The desktop says how a caret blinks some time after the start.
        std::optional<platform::CaretBlink> const blink = platform::caret_blink();
        std::pair<int, int> const now = blink ? std::pair(blink->half_ms, blink->timeout_ms) : std::pair(-1, -1);
        if (std::exchange(caret_blink_told, now) != now)
            tell_looks();
        tell_assisted();
    }
    for (std::size_t i = 0; i < tabs.size(); ++i) {
        Engine* const engine = tabs[i].engine.get();
        if (!engine || !engine->threaded)
            continue;
        std::optional<Said> said;
        std::optional<bool> fullscreen_now;
        std::vector<ShellRequest> calls;
        {
            std::lock_guard<std::mutex> const lock(engine->mutex);
            if (engine->said_new) {
                said = std::move(engine->said);
                engine->said = Said {};
                engine->said_new = false;
            }
            fullscreen_now = engine->fullscreen_now;
            engine->fullscreen_now.reset();
            calls.swap(engine->extension_calls);
        }
        if (said)
            hear(tabs[i], std::move(*said));
        for (ShellRequest& call : calls)
            engine->requests.push_back({ std::move(call), false, true });
        // Full screen comes and goes as soon as the page says so: the
        // window asks for the screen, or gives it back, and the page is
        // given the room while it is still answering the change. Heard
        // after what the page said at the end of its last turn, which
        // came before it.
        if (fullscreen_now) {
            Tab& tab = tabs[i];
            tab.page_fullscreen = *fullscreen_now;
            if (&tab == active_tab())
                window_request = *fullscreen_now ? Browser::WindowRequest::EnterFullscreen : Browser::WindowRequest::ExitFullscreen;
            dirty.mark();
        }
    }
    // The backgrounds: what they ask of the shell, and whether they are
    // loading; they have no picture and no window to ask for.
    for (SidePage& side : side_pages) {
        Engine* const engine = side.tab->engine.get();
        if (!engine || !engine->threaded)
            continue;
        std::optional<Said> said;
        {
            std::lock_guard<std::mutex> const lock(engine->mutex);
            if (engine->said_new) {
                said = std::move(engine->said);
                engine->said = Said {};
                engine->said_new = false;
            }
            engine->fullscreen_now.reset();
        }
        if (said) {
            said->window_request = Browser::WindowRequest::None;
            said->bookmarks.reset();
            hear(*side.tab, std::move(*said));
        }
    }
    hear_framed_pages();
    std::erase_if(leaving, [](std::shared_ptr<Engine> const& engine) {
        {
            std::lock_guard<std::mutex> const lock(engine->mutex);
            if (!engine->finished)
                return false;
        }
        // (The thread's body holds the engine: let go with the thread.)
        if (engine->thread)
            engine->thread->join();
        engine->thread.reset();
        return true;
    });
    for (Tab& tab : tabs) {
        bool lost = false;
        if (tab.engine && tab.engine->threaded) {
            std::lock_guard<std::mutex> const lock(tab.engine->mutex);
            lost = tab.engine->lost;
        }
        if (lost)
            page_lost(tab);
    }
    let_go_of_served();
}

void Browser::Impl::stop_engine(std::shared_ptr<Engine> const& engine)
{
    if (!engine || !engine->threaded)
        return;
    end_framed_pages_in(engine->number);
    {
        std::lock_guard<std::mutex> const lock(page_wakes->mutex);
        std::erase_if(page_wakes->engines,
            [&engine](std::weak_ptr<Engine> const& listed) { return listed.expired() || listed.lock() == engine; });
    }
    engine->stopping.store(true);
    if (engine->line)
        engine->end_away();
    engine->stop_requests(true);
    {
        std::lock_guard<std::mutex> const lock(engine->mutex);
    }
    engine->wake.notify_one();
    leaving.push_back(engine);
}

void Browser::Impl::end_engines()
{
    for (Tab& tab : tabs) {
        if (tab.left)
            stop_engine(tab.left->engine);
        tab.left.reset();
        stop_engine(tab.engine);
        tab.engine.reset();
    }
    for (SidePage& side : side_pages)
        stop_side_page(side);
    side_pages.clear();
    end_away();
    for (std::shared_ptr<Engine> const& engine : leaving) {
        if (!engine->thread)
            continue;
        engine->thread->join();
        engine->thread.reset(); // its body holds the engine
    }
    leaving.clear();
}

Browser::Impl::~Impl()
{
    if (requests_pump_set) {
        extensions->requests().set_pump(nullptr);
        net::set_ticket_wait_work(nullptr);
    }
    // A page's engine ending is its tab gone (or the browser): the same
    // as close_tab says to the windows it is tied to.
    // (Where a tab goes from one engine to another the shell says it, which
    // has the links too.)
    for (Tab const& tab : tabs) {
        if (engine_self && engine_self->kind && !tab.side)
            continue;
        if (tab.opener_link)
            bindings::opened_window_closed(*tab.opener_link);
        for (std::shared_ptr<bindings::OpenerLink> const& link : tab.opened_links)
            bindings::opener_window_closed(*link);
    }
    // A clipboard read still out finds no one to wake.
    {
        std::lock_guard const lock(wake_sink->mutex);
        wake_sink->wake = nullptr;
    }
    end_engines();
    if (!engine_self)
        errands->close();
}

void Browser::Impl::ask_front(std::function<void(Browser&)> const& job)
{
    // Behind a clipboard read that is out, in the order asked: a key
    // after Ctrl+V is the page's after the paste.
    if (!deferred.empty()) {
        deferred.push_back({ nullptr, [this, job](std::optional<platform::ClipboardContent>) { ask_front_now(job); } });
        return;
    }
    ask_front_now(job);
}

void Browser::Impl::ask_front_now(std::function<void(Browser&)> const& job)
{
    if (Tab* const tab = active_tab())
        ask(*tab, job);
}

std::pair<int, int> Browser::Impl::to_page(int x, int y) const
{
    Rect const rect = page_rect();
    return { x - rect.x, y - rect.y };
}

bool Browser::Impl::do_own_requests()
{
    if (engine_self || shell_requests.empty())
        return false;
    ShellRequest const request = std::move(shell_requests.front());
    shell_requests.erase(shell_requests.begin());
    hear_ask(active, nullptr, { request, true }); // the shell is whole: nothing crossed
    return true;
}

bool Browser::Impl::do_page_request()
{
    if (take_themes_come() || tell_area_news())
        return true;
    see_to_links();
    for (std::size_t i = 0; i < tabs.size(); ++i) {
        std::shared_ptr<Engine> const engine = tabs[i].engine; // the request may close its tab
        if (!engine || engine->requests.empty())
            continue;
        Engine::Heard const request = std::move(engine->requests.front());
        engine->requests.erase(engine->requests.begin());
        hear_ask(i, engine, request);
        return true;
    }
    for (Tab& tab : tabs) {
        if (may_come_back(tab)) {
            come_back(tab);
            return true;
        }
    }
    // A background's: it is no tab, and is named by a place past the last.
    for (SidePage& side : side_pages) {
        std::shared_ptr<Engine> const engine = side.tab->engine;
        if (!engine || engine->requests.empty())
            continue;
        Engine::Heard const request = std::move(engine->requests.front());
        engine->requests.erase(engine->requests.begin());
        // (A popup is named by the place after that, and a side panel
        // by the one after the popup's: what each asks to have closed
        // is itself.)
        hear_ask(side.panel ? tabs.size() + 1 : side.dock ? tabs.size() + 2 : tabs.size(), engine, request);
        return true;
    }
    // A page in a frame: no tab either, named by a place past them all.
    for (FramedPage& page : framed_pages) {
        std::shared_ptr<Engine> const engine = page.tab->engine;
        if (!engine || engine->requests.empty())
            continue;
        Engine::Heard const request = std::move(engine->requests.front());
        engine->requests.erase(engine->requests.begin());
        hear_ask(tabs.size() + 3, engine, request);
        return true;
    }
    return false;
}

bool Browser::Impl::page_requests_waiting() const
{
    {
        std::lock_guard<std::mutex> const lock(stores_mutex);
        if (!area_news.empty() || !themes_come.empty())
            return true;
    }
    return std::any_of(tabs.begin(), tabs.end(), [this](Tab const& tab) { return (tab.engine && !tab.engine->requests.empty()) || may_come_back(tab); })
        || std::any_of(side_pages.begin(), side_pages.end(),
            [](SidePage const& side) { return side.tab->engine && !side.tab->engine->requests.empty(); })
        || std::any_of(framed_pages.begin(), framed_pages.end(),
            [](FramedPage const& page) { return page.tab->engine && !page.tab->engine->requests.empty(); });
}

void Browser::Impl::tell_shown()
{
    if (!pages_in_engines)
        return;
    for (std::size_t i = 0; i < tabs.size(); ++i) {
        Engine* const engine = tabs[i].engine.get();
        bool const shown = i == active;
        if (!engine || engine->shown_told == shown)
            continue;
        engine->shown_told = shown;
        engine->set_seen(shown && window_visible);
        tell_page(tabs[i], news::Shown { shown });
    }
    // The pages in a tab's frames are shown with the tab.
    Tab const* const front = active_tab();
    for (FramedPage& page : framed_pages) {
        Engine* const engine = page.tab->engine.get();
        bool const shown = front && page.within_tab == front->id;
        if (!engine || engine->shown_told == shown)
            continue;
        engine->shown_told = shown;
        engine->set_seen(shown && window_visible);
        tell_page(*page.tab, news::Shown { shown });
    }
}

void Browser::Impl::say_status(Tab& tab, std::string words)
{
    if (pages_in_engines) {
        tell_page(tab, news::Status { std::move(words) });
        return;
    }
    tab.status = std::move(words);
}

void Browser::Impl::tell_left(Tab::Left const& left, std::shared_ptr<std::vector<std::uint8_t> const> const& news)
{
    if (left.engine->line)
        left.engine->tell_away(news.get(), false, std::nullopt);
    else
        tell_left(left, [news](Browser& page) { page.m_impl->hear_news(page, *news); });
}

void Browser::Impl::tell_left(Tab::Left const& left, std::function<void(Browser&)> const& job)
{
    if (left.engine->line)
        return;
    {
        std::lock_guard<std::mutex> const lock(left.engine->mutex);
        left.engine->jobs.push_back(job);
        left.engine->last_job_is_a_move = false;
    }
    left.engine->wake.notify_one();
}

void Browser::Impl::tell_pages(std::function<void(Browser&)> const& job)
{
    for (std::size_t i = 0; i < tabs.size(); ++i) {
        if (tabs[i].engine)
            ask(tabs[i], job);
        if (tabs[i].left)
            tell_left(*tabs[i].left, job);
    }
}

void Browser::Impl::keep_pages(Tab& tab, std::vector<asks::GoElsewhere::Kept> pages)
{
    std::string const site = tab.engine && tab.engine->site ? tab.engine->site->is() : std::string();
    for (asks::GoElsewhere::Kept& page : pages) {
        std::erase_if(tab.pages_kept, [&](Tab::KeptPage const& one) { return one.is.page == page.page; });
        tab.pages_kept.push_back({ std::move(page), site });
    }
    // (What has left the history is not come back to.)
    std::erase_if(tab.pages_kept, [&](Tab::KeptPage const& one) {
        return std::none_of(tab.history.begin(), tab.history.end(), [&](HistoryEntry const& entry) { return entry.page == one.is.page; });
    });
    std::size_t room = most_pages_kept;
    auto from = tab.pages_kept.end();
    while (from != tab.pages_kept.begin() && std::prev(from)->is.entry.size() <= room)
        room -= (--from)->is.entry.size();
    tab.pages_kept.erase(tab.pages_kept.begin(), from);
}

std::vector<HistoryEntry> Browser::Impl::history_with_pages(Tab& tab)
{
    if (Engine* const engine = pages_in_engines ? tab.engine.get() : nullptr; engine && engine->threaded) {
        // The pages' bytes are the page's thread's: what the shell has
        // is where each entry is, and an entry without its page is
        // fetched again when it is shown.
        std::vector<HistoryEntry> bare = tab.history;
        for (HistoryEntry& entry : bare) {
            if (entry.bytes.empty() && !is_about_blank(entry.url))
                entry.unloaded = entry.page == 0
                    || std::none_of(tab.pages_kept.begin(), tab.pages_kept.end(), [&](Tab::KeptPage const& one) { return one.is.page == entry.page; });
        }
        return bare;
    } else if (engine) {
        Tab& its = engine->page().tabs.front();
        if (HistoryEntry* const entry = its.current())
            entry->scroll_y = its.scroll_y;
        return its.history;
    }
    return tab.history;
}

void Browser::Impl::unload_page()
{
    Tab& tab = tabs.front();
    if (!tab.realm)
        return;
    script_started = std::chrono::steady_clock::now();
    leaving_until = script_started + std::chrono::milliseconds(500);
    tab.realm->unload();
    leaving_until = {};
}

void Browser::Impl::retire(Tab& tab)
{
    if (tab.left) {
        add_page_profile(retired_profile, tab.left->profile);
        stop_engine(tab.left->engine);
        tab.left.reset();
    }
    if (!tab.engine)
        return;
    if (tab.engine->threaded) {
        add_page_profile(retired_profile, tab.page_profile);
        stop_engine(tab.engine);
    } else {
        add_page_profile(retired_profile, tab.engine->page().profile);
        tab.engine->page().unload_page();
    }
    if (tab.engine.get() == picture_of || &tab == active_tab()) {
        picture_of = nullptr;
        shown_picture.reset();
        shown_patches.reset();
    }
    tab.engine.reset();
    tab.injections_sent.clear();
}

void Browser::Impl::tell_room()
{
    Tab* const tab = page_threads ? active_tab() : nullptr;
    Engine* const engine = tab ? tab->engine.get() : nullptr;
    if (!engine)
        return;
    Rect const rect = page_rect();
    bool stale = false;
    {
        std::lock_guard<std::mutex> const lock(engine->mutex);
        stale = engine->told_rect != rect || engine->told_scale != scale;
    }
    if (stale)
        ask(*tab, [](Browser&) { });
}

void Browser::Impl::add_page_profile(Profile& sum, Profile const& page)
{
    sum.restyles += page.restyles;
    sum.restyled_elements += page.restyled_elements;
    sum.whole_restyles += page.whole_restyles;
    sum.relayouts += page.relayouts;
    sum.layouts_kept += page.layouts_kept;
    sum.video_paints += page.video_paints;
    sum.video_paint_ms += page.video_paint_ms;
    sum.sheet_collections += page.sheet_collections;
    sum.sheet_decodes += page.sheet_decodes;
    sum.fonts_asked += page.fonts_asked;
    sum.commit_ms += page.commit_ms;
    sum.sheets_ms += page.sheets_ms;
    sum.fonts_ms += page.fonts_ms;
    sum.style_compile_ms += page.style_compile_ms;
    sum.images_ms += page.images_ms;
    sum.restyle_ms += page.restyle_ms;
    sum.relayout_ms += page.relayout_ms;
    sum.frames_ms += page.frames_ms;
    sum.paint_ms += page.paint_ms;
    sum.scroll_paint_ms += page.scroll_paint_ms;
    sum.scroll_strip_paints += page.scroll_strip_paints;
    sum.plane_probes += page.plane_probes;
    sum.plane_paints += page.plane_paints;
    sum.paints_with_planes += page.paints_with_planes;
    sum.canvas_frames_apart += page.canvas_frames_apart;
    sum.view_band_paints += page.view_band_paints;
    sum.view_band_reuses += page.view_band_reuses;
    sum.band_sign_ms += page.band_sign_ms;
}

}
