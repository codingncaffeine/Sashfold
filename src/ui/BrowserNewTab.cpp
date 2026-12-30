#include "ui/BrowserImpl.h"

namespace sashfold::ui {

void Browser::Impl::reload()
{
    Tab* const tab = active_tab();
    HistoryEntry const* const entry = tab ? tab->current() : nullptr;
    if (!entry)
        return;
    queue(active, entry->url, Mode::Reload, false, std::nullopt, false, SentBy { entry->sent_by, entry->sent_by_opaque });
}

void Browser::Impl::new_tab_in(std::string const& container)
{
    blur_address();
    add_blank_tab(container);
    // What the reader has a new tab open on: the home page, nothing at
    // all, or — as it comes — the new-tab page.
    Settings const set = settings();
    if (set.new_tab == Settings::NewTab::Blank) {
        focus_address(false);
        refresh_hover();
        return;
    }
    if (set.new_tab == Settings::NewTab::Home && !set.home_page.empty()) {
        if (std::optional<net::Url> const home = first_home_page()) {
            queue(active, *home, Mode::Replace);
            refresh_hover();
            return;
        }
    }
    if (pages_in_engines)
        ask(tabs[active], [container](Browser& shell) { shell.m_impl->become_new_tab_page(container); });
    else
        become_new_tab_page(container);
    focus_address(false);
    refresh_hover();
}

void Browser::Impl::become_new_tab_page(std::string const& container)
{
    if (HistoryEntry* const entry = tabs[active].current()) {
        entry->url = *net::parse_url("about:newtab");
        entry->final_url = entry->url;
        entry->internal = true;
        render(tabs[active]);
        sync_address();
    }
    if (!container.empty())
        tabs[active].status = "New tab in the " + container_title(container) + " container";
}

void Browser::Impl::go_home()
{
    if (tabs.empty())
        return;
    std::vector<net::Url> homes;
    for (std::string const& home : home_pages(settings().home_page)) {
        if (std::optional<net::Url> where = net::parse_url(home))
            homes.push_back(std::move(*where));
    }
    if (homes.empty())
        homes.push_back(*net::parse_url("about:newtab"));
    blur_address();
    std::string const container = tabs[active].container;
    std::size_t const front = active;
    queue(front, homes.front(), Mode::Push);
    for (std::size_t i = 1; i < homes.size(); ++i)
        open_tab_beside(container, homes[i], front, false);
}

std::optional<net::Url> Browser::Impl::first_home_page() const
{
    for (std::string const& home : home_pages(settings().home_page)) {
        if (std::optional<net::Url> where = net::parse_url(home))
            return where;
    }
    return std::nullopt;
}

bool Browser::Impl::is_wallpaper_file(std::filesystem::path const& path)
{
    std::string extension = path.extension().string();
    for (char& c : extension)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return extension == ".png" || extension == ".apng" || extension == ".jpg" || extension == ".jpeg" || extension == ".gif"
        || extension == ".webp" || extension == ".bmp" || extension == ".svg";
}

bool Browser::Impl::is_wallpaper_video(std::filesystem::path const& path)
{
    std::string extension = path.extension().string();
    for (char& c : extension)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return extension == ".mp4" || extension == ".m4v" || extension == ".webm";
}

std::vector<std::filesystem::path> Browser::Impl::wallpaper_files(std::string const& folder, bool videos)
{
    std::vector<std::filesystem::path> files;
    if (folder.empty())
        return files;
    std::error_code error;
    for (std::filesystem::directory_iterator entry(folder, error), end; !error && entry != end; entry.increment(error)) {
        if (entry->is_regular_file(error) && (is_wallpaper_file(entry->path()) || (videos && is_wallpaper_video(entry->path()))))
            files.push_back(entry->path());
        if (files.size() >= 20000)
            break; // (a folder of everything: enough to choose from)
    }
    std::sort(files.begin(), files.end());
    return files;
}

std::string Browser::Impl::file_address(std::filesystem::path const& path)
{
    std::error_code error;
    std::filesystem::path const whole = std::filesystem::absolute(path, error);
    std::string generic = (error ? path : whole).generic_string();
    if (!generic.starts_with("/"))
        generic = "/" + generic; // file:///C:/... on Windows
    std::optional<net::Url> const url = net::parse_url("file://" + generic);
    return url ? url->serialize() : std::string();
}

std::vector<std::string> Browser::Impl::new_tab_pictures(Tab const* tab)
{
    std::vector<std::string> urls;
    std::vector<std::filesystem::path> const files = wallpaper_files(theme.new_tab_backgrounds);
    if (files.empty())
        return urls;
    // (Counted by the shell that keeps the tabs, whichever tab's page asks.)
    // A page made again behind the one in front takes no turn.
    std::atomic<std::size_t>& turns = engine_self ? engine_self->shell->new_tabs_opened : new_tabs_opened;
    std::size_t const first = (!tab || is_in_front(*tab) ? turns++ : turns.load()) % files.size();
    for (std::size_t i = 0; i < files.size(); ++i) {
        if (std::string named = file_address(files[(first + i) % files.size()]); !named.empty())
            urls.push_back(std::move(named));
    }
    return urls;
}

Browser::Impl::NewTabBackdrop Browser::Impl::new_tab_backdrop(Settings const& set, Tab* tab)
{
    using Kind = Settings::NewTabWallpaper;
    NewTabBackdrop backdrop;
    Kind kind = set.new_tab_wallpaper;
    if (kind == Kind::None || kind == Kind::Color)
        return backdrop;
    if (kind == Kind::Default) {
        backdrop.pictures = new_tab_pictures(tab);
        if (!backdrop.pictures.empty())
            return backdrop;
        kind = Kind::Sashfold; // a theme with no pictures of its own
    }
    std::vector<std::filesystem::path> files;
    std::string chosen_from;
    std::error_code error;
    if (kind == Kind::Sashfold) {
        files = wallpaper_files(wallpapers_directory);
        chosen_from = "sashfold|" + set.new_tab_wallpaper_sashfold;
        if (shuffles_wallpapers(set.new_tab_wallpaper_sashfold)) {
            // (A set with none here: any of them.)
            auto const takes = [&set](std::filesystem::path const& file) { return shuffle_takes(set.new_tab_wallpaper_sashfold, file.stem().string()); };
            if (std::ranges::any_of(files, takes))
                std::erase_if(files, std::not_fn(takes));
        } else {
            auto const named = std::find_if(files.begin(), files.end(), [&set](std::filesystem::path const& file) {
                return file.stem().string() == set.new_tab_wallpaper_sashfold;
            });
            // (One named that is not there any more: any of them.)
            if (named != files.end())
                files = { *named };
        }
    } else if (kind == Kind::Picture) {
        std::filesystem::path const picture(set.new_tab_wallpaper_picture);
        chosen_from = "picture|" + set.new_tab_wallpaper_picture;
        if (set.new_tab_wallpaper_picture.empty())
            backdrop.note = "No picture is chosen yet.";
        else if (!std::filesystem::is_regular_file(picture, error))
            backdrop.note = "The file is not where it was: " + set.new_tab_wallpaper_picture;
        else if (!is_wallpaper_file(picture) && !is_wallpaper_video(picture))
            backdrop.note = "That file is not a kind of picture or video this page can show.";
        else
            files = { picture };
    } else {
        chosen_from = "folder|" + set.new_tab_wallpaper_folder;
        if (set.new_tab_wallpaper_folder.empty())
            backdrop.note = "No folder is chosen yet.";
        else if (!std::filesystem::is_directory(set.new_tab_wallpaper_folder, error))
            backdrop.note = "The folder is not where it was: " + set.new_tab_wallpaper_folder;
        else if (files = wallpaper_files(set.new_tab_wallpaper_folder, true); files.empty())
            backdrop.note = "That folder has no pictures or videos in it.";
    }
    if (files.empty())
        return backdrop;
    std::vector<std::string> addresses;
    for (std::filesystem::path const& file : files) {
        if (std::string named = file_address(file); !named.empty())
            addresses.push_back(std::move(named));
    }
    if (addresses.empty())
        return backdrop;
    backdrop.wallpaper = true;
    // One that stays for the hour or the day is the same in every tab
    // until that is over: which one is told by the hour or the day.
    std::uint64_t period = 0;
    if (addresses.size() > 1 && set.new_tab_shuffle_every != "tab") {
        WallTime const now = wall_clock ? wall_clock() : local_now();
        period = static_cast<std::uint64_t>(now.year) * 372u + static_cast<std::uint64_t>(now.month) * 31u + static_cast<std::uint64_t>(now.day);
        if (set.new_tab_shuffle_every == "hour")
            period = period * 24u + static_cast<std::uint64_t>(now.hour);
        chosen_from += "|" + set.new_tab_shuffle_every + "|" + std::to_string(period);
    }
    // The one this tab took before, while it is still there to take.
    if (tab && tab->wallpaper_for == chosen_from
        && std::find(addresses.begin(), addresses.end(), tab->wallpaper) != addresses.end()) {
        backdrop.pictures = { tab->wallpaper };
        return backdrop;
    }
    // Another at random: by the clock and the count of new tabs, and
    // not the one the last new tab took where there is another.
    // ⛔ The count and the last one taken are those of the tabs in
    // front, one after the other. A change of the wallpaper has every
    // tab behind take another too, each on its own thread and in no
    // order: they go by their own numbers and leave no mark, or the
    // next new tab could show the picture the reader is looking at.
    Impl& keeper = engine_self ? *engine_self->shell : *this;
    bool const in_front = !tab || is_in_front(*tab);
    std::uint64_t seed = period * 0x9E3779B97F4A7C15ull;
    if (period == 0) {
        std::uint64_t const turn = in_front ? static_cast<std::uint64_t>(keeper.new_tabs_opened++) + 1 : ~tab_id(*tab);
        seed = static_cast<std::uint64_t>(std::llround(script_now())) * 0x9E3779B97F4A7C15ull ^ turn * 0xBF58476D1CE4E5B9ull;
    }
    seed ^= seed >> 31;
    seed *= 0x94D049BB133111EBull;
    seed ^= seed >> 29;
    std::size_t pick = static_cast<std::size_t>(seed % addresses.size());
    auto const folded = [](std::string const& text) { return static_cast<std::uint64_t>(std::hash<std::string> {}(text)) | 1u; };
    if (period == 0 && addresses.size() > 1 && folded(addresses[pick]) == keeper.wallpaper_last.load())
        pick = (pick + 1) % addresses.size();
    if (in_front)
        keeper.wallpaper_last.store(folded(addresses[pick]));
    if (tab) {
        tab->wallpaper = addresses[pick];
        tab->wallpaper_for = chosen_from;
    }
    backdrop.pictures = { addresses[pick] };
    return backdrop;
}

std::string Browser::Impl::new_tab_document(Tab* tab, net::Url const* url, HistoryEntry* entry, bool own_page,
    std::size_t tab_index)
{
    return new_tab_page(asked_new_tab(tab, url && url->query ? *url->query : std::string_view(), entry, own_page, tab_index));
}

std::string Browser::Impl::site_host(std::string const& where)
{
    std::optional<net::Url> const url = net::parse_url(where);
    std::string host = url ? host_of(*url) : std::string();
    if (host.starts_with("www."))
        host.erase(0, 4);
    return host;
}

std::string Browser::Impl::icon_address(std::string const& png)
{
    return png.empty() ? std::string() : "data:image/png;base64,"
            + base64_encode(std::span(reinterpret_cast<std::uint8_t const*>(png.data()), png.size()));
}

std::string Browser::Impl::bookmark_icon(std::string const& where) const
{
    BookmarkNode const* const kept = bookmarks.find_url(where);
    return kept ? icon_address(kept->icon) : std::string();
}

bool Browser::Impl::advance_focus_timer()
{
    if (engine_self)
        return false;
    new_tab_store->settle(unix_now());
    std::optional<bool> const ended = new_tab_store->take_ended();
    if (!ended)
        return false;
    NewTabContent const kept = new_tab_store->get();
    if (notifier) {
        platform::Notice notice;
        notice.title = *ended ? "Focus time is over" : "The break is over";
        int const next = *ended ? kept.break_minutes : kept.focus_minutes;
        std::string const minutes = std::to_string(next) + (next == 1 ? " minute" : " minutes");
        notice.body = *ended ? "Take a break for " + minutes + "." : "Ready for another " + minutes + " of focus?";
        notifier->show(notice);
    }
    return true;
}

std::optional<double> Browser::Impl::next_focus_timer_ms()
{
    std::optional<std::int64_t> const left = engine_self ? std::nullopt : new_tab_store->seconds_left(unix_now());
    // (Looked at every minute at least: a computer that slept wakes to
    // another time than the one it was waiting for.)
    return left ? std::optional(std::clamp(static_cast<double>(*left) * 1000.0, 250.0, 60000.0)) : std::nullopt;
}

NewTabPage Browser::Impl::asked_new_tab(Tab* tab, std::string_view query, HistoryEntry* entry, bool own_page, std::size_t tab_index)
{
    NewTabPage page;
    struct Drawing {
        Impl& shell;
        Tab const* before;
        ~Drawing() { shell.new_tab_drawing = before; }
    } const drawing { *this, new_tab_drawing };
    new_tab_drawing = tab;
    // A change shown before it is made (preview=1), on this page alone.
    std::optional<Settings> previewed;
    if (!query.empty()) {
        std::string key;
        std::string value;
        std::string choose;
        std::string clock_add;
        std::string clock_name;
        std::string clock_remove;
        std::string clock_problem;
        bool restore = false;
        bool preview = false;
        // Why the last choice was not taken is said until the reader
        // does something else on the panel.
        if (own_page)
            new_tab_notice.clear();
        std::string widget_on;
        std::string widget_off;
        std::string widget_up;
        std::string search;
        for (auto const& [name, text] : query_fields(query)) {
            if (name == "customize")
                page.customizing = text == "1";
            else if (name == "set")
                key = text;
            else if (name == "to")
                value = text;
            else if (name == "choose")
                choose = text;
            else if (name == "panel-at" && tab)
                tab->new_tab_panel_scroll = std::clamp(std::atoi(text.c_str()), 0, 100000);
            else if (name == "section" && tab) {
                if (tab->new_tab_section != text)
                    tab->new_tab_panel_scroll = 0;
                tab->new_tab_section = text;
            } else if (name == "restore")
                restore = text == "1";
            else if (name == "preview")
                preview = text == "1";
            else if (name == "clock-add")
                clock_add = text;
            else if (name == "clock-name")
                clock_name = text;
            else if (name == "clock-remove")
                clock_remove = text;
            else if (name == "widget-on")
                widget_on = text;
            else if (name == "widget-off")
                widget_off = text;
            else if (name == "widget-up")
                widget_up = text;
            else if (name == "month" && tab)
                tab->new_tab_month = std::clamp(std::atoi(text.c_str()), -1200, 1200);
            else if (name == "search")
                search = text;
            else if (own_page && name == "weather-search")
                weather_desk->search(text);
            else if (own_page && name == "weather-place")
                weather_desk->choose(static_cast<std::size_t>(std::max(1, std::atoi(text.c_str()))) - 1);
            else if (own_page && name == "weather-forget")
                weather_desk->forget();
            else if (own_page && NewTabStore::is_change(name))
                new_tab_store->change(name, text, unix_now(), new_tab_notice);
        }
        if (own_page && !search.empty()) {
            // As if it were typed in the address bar.
            ask_of_shell([search](Impl& shell, std::size_t at) {
                if (at == shell.active)
                    shell.navigate(trim(search));
            });
        }
        // A widget put on the page, after those that are there, taken
        // off it, or moved one place up.
        if (!widget_on.empty() || !widget_off.empty() || !widget_up.empty()) {
            key = "new-tab-widgets";
            std::vector<std::string> widgets = new_tab_widgets_of(settings().new_tab_widgets);
            if (!widget_on.empty() && std::ranges::find(widgets, widget_on) == widgets.end())
                widgets.push_back(widget_on);
            std::erase(widgets, widget_off);
            if (auto const at = std::ranges::find(widgets, widget_up); at != widgets.end() && at != widgets.begin())
                std::iter_swap(at, at - 1);
            for (std::string const& widget : widgets)
                value += (value.empty() ? "" : ",") + widget;
        }
        // A clock for another place added, by a city's or a zone's
        // name, or taken away, by its place in the row: the setting
        // that lists them is written again.
        if (!clock_add.empty() || !clock_remove.empty()) {
            key = "new-tab-world-clocks";
            std::vector<WorldClock> clocks = world_clocks_of(settings().new_tab_world_clocks);
            if (!clock_remove.empty()) {
                std::size_t const at = static_cast<std::size_t>(std::atoi(clock_remove.c_str()));
                if (at >= 1 && at <= clocks.size())
                    clocks.erase(clocks.begin() + static_cast<std::ptrdiff_t>(at - 1));
            } else if (clocks.size() < max_world_clocks) {
                ZoneAnswer const answer = find_time_zone(clock_add);
                if (answer.zone) {
                    clocks.push_back({ *answer.zone, clock_name });
                } else {
                    clock_problem = "No time zone is called \"" + clock_add + "\".";
                    if (!answer.near.empty()) {
                        clock_problem += " Did you mean ";
                        for (std::size_t i = 0; i < answer.near.size(); ++i)
                            clock_problem += (i == 0 ? "" : i + 1 == answer.near.size() ? " or " : ", ") + answer.near[i];
                        clock_problem += "?";
                    } else {
                        clock_problem += " Try a city, such as Tokyo, or a zone, such as Europe/Paris.";
                    }
                }
            }
            value = world_clocks_text(clocks);
        }
        if (own_page && (choose == "picture" || choose == "folder")) {
            // The system's file chooser, the shell's to open; its answer
            // comes back as the address that sets what was chosen.
            platform::FileChoice choice;
            choice.directory = choose == "folder";
            choice.title = choice.directory ? "Choose a folder of wallpapers" : "Choose a wallpaper";
            if (!choice.directory)
                choice.filters.push_back(platform::FileFilter { "Pictures and videos",
                    { "*.png", "*.apng", "*.jpg", "*.jpeg", "*.gif", "*.webp", "*.bmp", "*.svg", "*.mp4", "*.m4v", "*.webm" },
                    { "image/png", "image/apng", "image/jpeg", "image/gif", "image/webp", "image/bmp", "image/svg+xml", "video/mp4", "video/x-m4v",
                        "video/webm" } });
            std::string const answer_to = std::string("about:newtab?customize=1&set=new-tab-wallpaper-") + choose + "&to=";
            if (engine_self)
                ask_shell([choice, answer_to](Impl& shell, std::size_t at) { shell.open_file_chooser(at, nullptr, choice, answer_to); });
            else
                open_file_chooser(tab_index, nullptr, std::move(choice), answer_to);
        }
        if (preview && own_page && is_new_tab_setting(key)) {
            std::string unused;
            previewed = settings();
            if (!set_setting(*previewed, key, value, unused))
                previewed.reset();
            key.clear();
            choose.clear();
        }
        if (restore && own_page) {
            Settings as_new = settings();
            restore_new_tab_look(as_new);
            if (settings_store->set(as_new))
                settings_changed();
        }
        if (!key.empty() && own_page && is_new_tab_setting(key)) {
            std::string why_not = clock_problem;
            bool taken = clock_problem.empty() && settings_store->set_value(key, value, why_not);
            // One of Sashfold's, a picture, a folder or a color chosen
            // is also the kind of wallpaper wanted from now on.
            static constexpr std::string_view of_wallpaper = "new-tab-wallpaper-";
            if (taken && !value.empty() && std::string_view(key).starts_with(of_wallpaper))
                taken = settings_store->set_value("new-tab-wallpaper", std::string(std::string_view(key).substr(of_wallpaper.size())), why_not);
            if (taken)
                settings_changed();
            else
                new_tab_notice = std::move(why_not);
        }
    }
    // The address kept is that of what is shown, which is not one that
    // asks for anything.
    if (entry) {
        if (std::optional<net::Url> const view = net::parse_url(page.customizing ? "about:newtab?customize=1" : "about:newtab")) {
            entry->url = *view;
            entry->final_url = *view;
        }
    }
    if (!page.customizing)
        new_tab_notice.clear();
    // The panel opens where its rows were scrolled to when the choice
    // that made this page was taken, on the section that showed. (Kept
    // with the tab: the page is made again from its plain address as
    // soon as it is shown.)
    if (tab) {
        if (!page.customizing) {
            tab->new_tab_panel_scroll = 0;
            tab->new_tab_section.clear();
        }
        page.panel_scroll = tab->new_tab_panel_scroll;
        page.section = tab->new_tab_section;
    }
    page.notice = new_tab_notice;
    page.set = previewed ? *previewed : settings();
    Settings const& set = page.set;
    WallTime const now = wall_clock ? wall_clock() : local_now();
    page.year = now.year;
    page.month = now.month;
    page.day = now.day;
    page.weekday = now.weekday;
    page.hour = std::clamp(now.hour, 0, 23);
    page.minute = std::clamp(now.minute, 0, 59);
    page.second = std::clamp(now.second, 0, 59);
    NewTabBackdrop backdrop = new_tab_backdrop(set, tab);
    page.pictures = std::move(backdrop.pictures);
    page.over_wallpaper = backdrop.wallpaper;
    page.video = backdrop.wallpaper && page.pictures.size() == 1 && is_wallpaper_video(page.pictures.front());
    page.wallpaper_note = std::move(backdrop.note);
    // The clocks for other places, each as it stands at this moment.
    {
        std::int64_t const moment = unix_now();
        WallTime const& here = now; // the reader's own date, as the page's clock has it
        std::vector<WorldClock> const clocks = world_clocks_of(set.new_tab_world_clocks);
        for (WorldClock const& kept : clocks) {
            if (std::optional<WorldClockTime> const there = world_clock_time(kept.zone, moment, here.year, here.month, here.day))
                page.zone_clocks.push_back({ label_of(kept), kept.zone, there->hour, there->minute, there->day_offset });
        }
        page.zone_clocks_full = clocks.size() >= max_world_clocks;
    }
    // What is kept on the page, the timer turned to what comes next when
    // it has run out; and the sites to go to.
    page.moment = unix_now();
    new_tab_store->settle(page.moment);
    page.content = new_tab_store->get();
    page.month_shown = tab ? tab->new_tab_month : 0;
    page.search_name = set.search_url.empty() ? std::string() : set.search_name;
    constexpr std::size_t most_sites = 8;
    std::vector<std::string> const widgets_shown = new_tab_widgets_of(set.new_tab_widgets);
    if (std::ranges::find(widgets_shown, "weather") != widgets_shown.end()) {
        // The host is woken to put the question, where there is one; the
        // page asks here again until it is answered.
        if (weather_desk->wanted(page.moment))
            ask_of_shell([](Impl&, std::size_t) {});
        page.weather = weather_desk->report();
        std::vector<std::string> const spoken = set.languages.empty() ? system_languages : net::parse_language_list(set.languages);
        page.fahrenheit = set.new_tab_weather_unit == "auto" ? !spoken.empty() && spoken.front() == "en-US" : set.new_tab_weather_unit == "fahrenheit";
        if (!weather_directory.empty()) {
            if (std::string const folder = file_address(std::filesystem::path(weather_directory)); !folder.empty())
                page.weather_pictures = folder + (folder.ends_with('/') ? "" : "/");
        }
    }
    if (set.new_tab_shortcuts == "visited") {
        for (HistorySuggestion const& site : history_store->most_visited(page.moment, most_sites, page.content.hidden_sites))
            page.sites.push_back({ site.title, site.url, site_host(site.url), bookmark_icon(site.url) });
    } else if (set.new_tab_shortcuts == "bookmarks") {
        for (BookmarkNode const& node : bookmarks.bar().children) {
            std::optional<net::Url> const url = node.folder || node.separator ? std::nullopt : net::parse_url(node.url);
            if (url && (url->scheme == "http" || url->scheme == "https") && page.sites.size() < most_sites)
                page.sites.push_back({ node.title, node.url, site_host(node.url), icon_address(node.icon) });
        }
    }
    if (page.customizing) {
        // Sashfold's own, for the panel's small pictures.
        for (std::filesystem::path const& file : wallpaper_files(wallpapers_directory)) {
            if (std::string named = file_address(file); !named.empty())
                page.sashfold_wallpapers.push_back({ file.stem().string(), std::move(named) });
        }
        page.font_families = text::FontManager::instance().family_names();
    }
    page.rotate_ms = theme.new_tab_rotate_ms;
    // The page's own colors where the theme names them, the chrome's
    // where it does not; a background named alone is that color flat.
    page.background = theme.new_tab_background.value_or(theme.chrome_background);
    page.background_end = theme.new_tab_background_end.value_or(
        theme.new_tab_background ? *theme.new_tab_background
                                 : mix(theme.tab_active_background, theme.accent, 0.35f));
    page.text = theme.new_tab_text.value_or(theme.chrome_text);
    page.text_muted = theme.new_tab_text_muted.value_or(theme.chrome_text_muted);
    auto const color_of = [](std::string_view text) {
        auto const pair = [&text](std::size_t at) { return static_cast<std::uint8_t>(std::stoi(std::string(text.substr(at, 2)), nullptr, 16)); };
        return Color { pair(1), pair(3), pair(5), 255 };
    };
    Color const white { 255, 255, 255, 255 };
    Color const ink { 22, 24, 30, 255 };
    if (page.over_wallpaper) {
        // Over a picture nobody chose colors for, the words are light
        // (the page lays a shade under them and over the picture).
        page.text = white;
        page.text_muted = Color { 236, 238, 242, 255 };
    } else if (set.new_tab_wallpaper == Settings::NewTabWallpaper::Color) {
        // Over a color, light or dark, whichever reads.
        std::string_view const colors = set.new_tab_wallpaper_color;
        page.background = color_of(colors.substr(0, 7));
        page.background_end = colors.size() > 8 ? color_of(colors.substr(8)) : page.background;
        Color const middle = mix(page.background, page.background_end, 0.5f);
        bool const pale = middle.r * 299 + middle.g * 587 + middle.b * 114 > 150 * 1000;
        page.text = pale ? ink : white;
        page.text_muted = mix(page.text, middle, 0.25f);
    }
    if (set.new_tab_text_color != "auto") {
        page.text = color_of(set.new_tab_text_color);
        page.text_muted = page.over_wallpaper ? page.text : mix(page.text, page.background, 0.25f);
    }
    page.accent = set.new_tab_accent == "auto" ? theme.accent : color_of(set.new_tab_accent);
    page.panel_background = theme.popup_background;
    page.panel_text = theme.popup_text;
    page.panel_text_muted = theme.popup_text_muted;
    page.panel_border = theme.popup_border;
    page.panel_field = mix(theme.popup_background, theme.popup_text, 0.08f);
    if (tab)
        tab->new_tab_drawn = settings_store->changes();
    return page;
}

}
