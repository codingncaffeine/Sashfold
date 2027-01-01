#include "ui/BrowserImpl.h"

#include "platform/ReadFile.h"

namespace sashfold::ui {

void Browser::Impl::settings_changed()
{
    if (engine_self) {
        ask_shell([](Impl& shell, std::size_t) { shell.take_settings(); });
        return;
    }
    take_settings();
}

void Browser::Impl::use_page_looks(Settings const& now)
{
    platform::Appearance const desktop = platform::appearance();
    css::PagePreferences wanted = css::page_preferences();
    wanted.dark = now.page_colors == Settings::Colors::Dark || (now.page_colors == Settings::Colors::Auto && desktop.dark);
    wanted.reduced_motion = now.reduced_motion == Settings::Motion::Reduced
        || (now.reduced_motion == Settings::Motion::Auto && desktop.reduced_motion);
    wanted.medium_font_size = static_cast<float>(now.font_size);
    wanted.minimum_font_size = static_cast<float>(now.font_size_minimum);
    wanted.sans_serif_default = now.font_default == "sans-serif";
    std::array<std::string, 3> const families { now.font_serif, now.font_sans_serif, now.font_monospace };
    if (families != generic_families_set) {
        generic_families_set = families;
        text::FontManager::instance().set_generic_families(families[0], families[1], families[2]);
        ++wanted.generic_families;
    }
    motion_reduced = wanted.reduced_motion;
    if (!css::set_page_preferences(wanted))
        return;
    for (Tab& tab : tabs) {
        if (tab.engine)
            ask(tab, [](Browser& page) { page.m_impl->dirty.mark(); });
    }
    dirty.mark();
}

std::optional<Browser::Impl::SiteMark> Browser::Impl::site_mark() const
{
    Tab const* const tab = active_tab();
    HistoryEntry const* const entry = tab ? tab->current() : nullptr;
    if (!entry || address_focus || !is_web_scheme(entry->final_url.scheme))
        return std::nullopt;
    std::string const host = host_of(entry->final_url);
    if (entry->final_url.scheme != "https")
        return SiteMark { false, !entry->internal && !is_local_host(host) };
    if (platform::host_has_certificate_exception(host))
        return SiteMark { false, true };
    return SiteMark { !entry->internal || entry->error.empty(), false };
}

void Browser::Impl::take_settings()
{
    std::uint64_t const changes = settings_store->changes();
    if (changes == settings_taken || engine_self)
        return;
    settings_taken = changes;
    Settings const now = settings();
    if (now.default_zoom != default_zoom) {
        default_zoom = now.default_zoom;
        // A site kept at what is now every site's level is no longer apart.
        std::erase_if(zoom_levels, [this](auto const& site) { return site.second == default_zoom; });
        ++zoom_changes;
        if (!pages_in_engines) {
            for (Tab& tab : tabs)
                relayout(tab);
        } else if (Tab* const front = active_tab()) {
            ask(*front, [](Browser&) { }); // the page in front hears of it now, the others when next asked something
        }
        sync_address();
    }
    home_button_shown = now.home_button;
    downloads_status_bar = now.downloads_status_bar;
    if (std::exchange(download_animation, now.download_animation) != now.download_animation)
        use_download_bar();
    use_page_looks(now);
    // Certificates gone on to are kept only while the reader has them
    // kept: turned off, the ones kept are let go of (and stay in force
    // until the browser closes, as any exception does).
    if (!now.keep_certificate_exceptions) {
        for (auto const& [host, sha256] : site_rules->certificates())
            site_rules->forget_certificate(host);
    }
    net::set_global_privacy_control(now.global_privacy_control);
    media::set_hardware_video_decoding(now.hardware_video_decoding);
    if (history_store->kept_days() != now.history_days) {
        history_store->set_kept_days(now.history_days);
        history_store->expire(unix_now());
    }
    use_downloads_directory();
    // (Only what has changed: a script sets the retries itself.)
    if (std::exchange(downloads_at_once, now.downloads_at_once) != now.downloads_at_once)
        download_manager->set_at_once(now.downloads_at_once);
    if (std::exchange(download_retries, now.download_retries) != now.download_retries)
        download_manager->set_retry_count(now.download_retries);
    use_languages();
    use_proxy();
    if (std::string const wanted = theme_file_wanted(now); !wanted.empty() && wanted != theme_file_now)
        put_on_theme(wanted);
    if (!now.suggest_history || !now.suggest_bookmarks || !now.suggest_tabs)
        close_suggestions();
    refresh_settings_pages();
    // The new-tab pages that are open follow what its cog changed in one
    // of them, or what the settings file was given.
    if (new_tab_look.empty())
        new_tab_look = new_tab_look_of(Settings {}); // as a new profile has it
    if (std::string look = new_tab_look_of(now); look != new_tab_look) {
        new_tab_look = std::move(look);
        refresh_new_tab_pages();
    }
    dirty.mark();
}

std::string Browser::Impl::new_tab_look_of(Settings const& set)
{
    std::string look;
    for (std::string_view const key : setting_keys()) {
        if (is_new_tab_setting(key))
            look += setting_text(set, key).value_or(std::string()) + '\n';
    }
    return look;
}

void Browser::Impl::refresh_new_tab_pages()
{
    std::uint64_t const changes = settings_store->changes();
    for (std::size_t i = 0; i < tabs.size(); ++i) {
        Tab& tab = tabs[i];
        HistoryEntry const* const entry = tab.current();
        if (!entry || !is_about_newtab(entry->url))
            continue;
        if (pages_in_engines) {
            if (tab.engine)
                ask(tab, [](Browser& page) { page.m_impl->refresh_new_tab_pages(); });
            continue;
        }
        if (&tab == new_tab_drawing || tab.new_tab_drawn == changes || tab.navigating
            || std::any_of(pending.begin(), pending.end(), [i](Pending const& load) { return load.tab == i; }))
            continue;
        queue(i, net::Url(entry->url), Mode::Replace);
    }
}

std::optional<Browser::Impl::ProxyControl> Browser::Impl::proxy_control() const
{
    std::optional<ProxyControl> found;
    for (ext::Installed const& entry : extensions->list()) {
        if (!entry.enabled || entry.proxy.empty() || (found && found->entry.installed_at >= entry.installed_at))
            continue;
        std::optional<JsonValue> const value = JsonValue::parse(entry.proxy);
        std::string why_not;
        std::optional<ext::ExtensionProxy> proxy
            = value ? ext::extension_proxy_of(*value, entry.flavor == ext::Flavor::Firefox, why_not) : std::nullopt;
        if (proxy)
            found = ProxyControl { entry, std::move(*proxy) };
    }
    return found;
}

void Browser::Impl::use_proxy()
{
    if (engine_self)
        return;
    net::ProxyConfig config;
    if (proxy_override) {
        config = *proxy_override;
    } else if (std::optional<ProxyControl> const control = proxy_control()) {
        config = control->proxy.system ? system_proxy : control->proxy.config;
    } else {
        config = proxy_config_of(settings(), system_proxy);
    }
    // A proxy script is run by the script engine, which the network
    // layer is handed here.
    if (config.mode == net::ProxyConfig::Mode::Script)
        install_proxy_script_evaluator();
    net::set_proxy_config(std::move(config));
}

void Browser::Impl::use_languages()
{
    if (engine_self)
        return;
    std::string const named = settings().languages;
    net::set_languages(named.empty() ? system_languages : net::parse_language_list(named));
    // Extensions speak the first of them: their names on the add-ons
    // page and their own messages.
    {
        std::vector<std::string> const spoken = named.empty() ? system_languages : net::parse_language_list(named);
        extensions->set_locale(spoken.empty() ? std::string("en-US") : spoken.front());
    }
}

void Browser::Impl::use_downloads_directory()
{
    std::string const named = settings().downloads_folder;
    std::string const wanted = named.empty() ? downloads_default : named;
    if (wanted == downloads_directory)
        return;
    downloads_directory = wanted;
    if (!engine_self)
        download_manager->set_directory(downloads_directory);
    tell_pages([told = downloads_directory](Browser& page) {
        page.m_impl->downloads_default = told;
        page.m_impl->use_downloads_directory();
    });
}

std::string Browser::Impl::search_document(net::Url const& url, HistoryEntry& entry, std::size_t tab_index, bool own_page)
{
    SearchRequest request = search_request_of(url.query);
    bool const asked = request.acts();
    std::string notice;
    if (asked && own_page) {
        std::string name;
        std::string where;
        if (request.forget) {
            set_search_engine({}, {});
            notice = "No search engine is chosen now.";
        } else if (request.use) {
            if (SearchEngine const* const engine = ui::search_engine(*request.use)) {
                name = engine->name;
                where = engine->url;
            }
        } else if (request.url) {
            if (search_url_valid(*request.url)) {
                where = *request.url;
                std::optional<net::Url> const parsed = net::parse_url(where);
                name = request.name && !request.name->empty() ? *request.name : parsed ? parsed->host : where;
            } else {
                notice = "That address cannot be searched with: it has to begin with https:// or http:// and have %s where the words go.";
            }
        }
        if (!where.empty()) {
            set_search_engine(name, where);
            notice = "Words typed into the address bar now go to " + name + ".";
            if (!request.words.empty()) {
                if (std::optional<net::Url> const results = net::parse_url(search_address(where, request.words)))
                    queue(tab_index, *results, Mode::Replace);
            }
        }
    }
    if (asked) {
        // The entry keeps the view's address, not the asking's.
        std::string const view = request.words.empty() ? std::string("about:search")
                                                       : "about:search?q=" + encode_query_value(request.words);
        if (std::optional<net::Url> const kept = net::parse_url(view)) {
            entry.url = *kept;
            entry.final_url = *kept;
        }
    }
    SearchRequest shown;
    shown.words = request.words;
    if (!notice.empty() && notice.starts_with("That address")) {
        shown.name = request.name; // what was written, to be put right
        shown.url = request.url;
    }
    Settings const chosen = settings();
    return search_choice_page(shown, chosen.search_name, chosen.search_url, notice);
}

std::string Browser::Impl::hex_of(Color const& color)
{
    char text[8];
    std::snprintf(text, sizeof text, "#%02x%02x%02x", static_cast<unsigned>(color.r), static_cast<unsigned>(color.g), static_cast<unsigned>(color.b));
    return text;
}

Browser::Impl::ThemeFrom Browser::Impl::theme_from(std::string const& path) const
{
    if (user_themes_directory.empty())
        return ThemeFrom::Shipped;
    std::filesystem::path const file(path);
    std::filesystem::path const folder(user_themes_directory);
    if (file.parent_path() == folder)
        return ThemeFrom::Own;
    if (file.parent_path().parent_path() == folder / "converted")
        return ThemeFrom::Converted;
    return ThemeFrom::Shipped;
}

std::string Browser::Impl::remove_theme(std::string const& name)
{
    auto const found = std::find_if(theme_presets.begin(), theme_presets.end(),
        [&name](Browser::ThemePreset const& preset) { return preset.name == name; });
    if (found == theme_presets.end())
        return "There is no theme by that name.";
    Browser::ThemePreset const preset = *found;
    ThemeFrom const from = theme_from(preset.path);
    if (from == ThemeFrom::Shipped)
        return preset.name + " comes with Sashfold and stays.";
    if (preset.name == base_theme.name && !shipped_theme_file.empty())
        put_on_theme(shipped_theme_file);
    std::error_code error;
    std::filesystem::path const file(preset.path);
    if (from == ThemeFrom::Own) {
        std::filesystem::remove(file, error);
    } else {
        // The conversion's own folder, and nothing else: one level
        // under "converted", by the name it was written under.
        std::filesystem::path const folder = file.parent_path();
        if (folder.filename().empty() || folder.filename() == "." || folder.filename() == "..")
            return "That theme's files could not be removed.";
        std::filesystem::remove_all(folder, error);
    }
    if (error || std::filesystem::exists(file, error))
        return preset.name + " could not be removed: " + (error ? error.message() : std::string("its file is still there")) + ".";
    std::erase_if(theme_presets, [&name](Browser::ThemePreset const& one) { return one.name == name; });
    if (engine_self) {
        ask_shell([presets = theme_presets](Impl& shell, std::size_t) {
            shell.theme_presets = presets;
            shell.tell_pages([presets](Browser& page) { page.set_theme_presets(presets); });
        });
    }
    return "Removed the theme " + preset.name + ".";
}

void Browser::Impl::containers_set(std::vector<Browser::Container> now, std::string removed)
{
    if (engine_self) {
        containers = now;
        ask_shell([now, removed](Impl& shell, std::size_t) { shell.containers_set(now, removed); });
        return;
    }
    std::vector<Browser::Container> const before = containers;
    number_containers(now);
    containers = std::move(now);
    ++containers_changes;
    if (!removed.empty()) {
        containers_removed.push_back(removed);
        // Its tabs go with it, the last first so the others keep their places.
        for (std::size_t i = tabs.size(); i-- > 0;) {
            if (tabs[i].container == removed && tabs.size() > 1)
                close_tab(i);
        }
        // And its cookies and what sites stored in it: a container made
        // later under the same name begins with nothing.
        loader.remove_site_cookies({}, removed);
        clear_shared_storage(0, {}, false, removed);
    }
    tell_store_of_containers();
    tell_extensions_of_containers(before);
    tell_pages([now = containers](Browser& page) { page.set_containers(now); });
    refresh_hover();
    dirty.mark();
}

std::string Browser::Impl::show_folder(std::string const& path, std::string const& called)
{
    std::error_code error;
    if (path.empty() || !std::filesystem::is_directory(path, error))
        return "There is no " + called + " to show.";
    if (!file_opener)
        return "There is no desktop here to show the " + called + " with.";
    file_opener(path, platform::OpenAs::File, [answers = desktop_answers, called](bool taken) {
        if (taken)
            return;
        std::lock_guard<std::mutex> const lock(answers->mutex);
        answers->refused.push_back("Your desktop did not show the " + called + ".");
    });
    return "Asked your desktop to show the " + called + ".";
}

std::string Browser::Impl::settings_document(net::Url const& url, HistoryEntry& entry, std::size_t tab_index, bool own_page)
{
    SettingsRequest request = settings_request_of(url.query);
    bool const asked = request.acts();
    // (The page drawn here shows what it changes: it is not one to draw again.)
    settings_drawing = true;
    struct Drawn {
        bool& drawing;
        ~Drawn() { drawing = false; }
    } const drawn { settings_drawing };
    SettingsPageContent content;
    content.notice = std::move(settings_notice);
    content.problem = settings_problem;
    settings_notice.clear();
    settings_problem = false;
    auto const said = [&content](std::string words, bool problem = false) {
        content.notice = std::move(words);
        content.problem = problem;
    };
    if (asked && own_page) {
        std::string why_not;
        if (request.reset) {
            Settings const fresh;
            if (std::optional<std::string> const value = setting_text(fresh, *request.reset)) {
                request.set = request.reset;
                request.to = *value;
            } else {
                said("There is no setting by that name.", true);
            }
        }
        if (request.set) {
            std::string value = request.to;
            bool refused = false;
            if (*request.set == "home-page" && !value.empty()) {
                // As an address typed into the bar is read: a host alone is a site.
                bool https_first = false;
                if (std::optional<net::Url> const home = address_of(value, https_first))
                    value = home->serialize();
                else
                    refused = true;
                if (refused)
                    said("That is not an address a home page can have.", true);
            } else if (*request.set == "downloads-folder" && !value.empty()) {
                std::error_code error;
                if (!std::filesystem::is_directory(value, error)) {
                    refused = true;
                    said("There is no folder at " + value + ".", true);
                }
            } else if (*request.set == "theme") {
                refused = true; // a theme is put on by its name, from the list
            } else if ((*request.set == "font-serif" || *request.set == "font-sans-serif" || *request.set == "font-monospace")
                && !trim(value).empty()) {
                // A family this computer has, under the name it has it by.
                std::string const wanted = trim(value);
                std::vector<std::string> const installed = text::FontManager::instance().family_names();
                auto const found = std::find_if(installed.begin(), installed.end(),
                    [&wanted](std::string const& family) { return ascii_ci_equals(family, wanted); });
                if (found == installed.end()) {
                    refused = true;
                    said("There is no font family called " + wanted + " on this computer.", true);
                } else {
                    value = *found;
                }
            }
            if (!refused) {
                if (settings_store->set_value(*request.set, value, why_not)) {
                    settings_changed();
                    said("Saved.");
                } else {
                    said(why_not, true);
                }
            }
        }
        if (request.home == "open") {
            // The pages of the web that are open, in the strip's order,
            // each once: the shell knows them, and says them to this
            // page in an address of its own — the ones to take, or that
            // there is none.
            auto const tell = [](Impl& shell, std::size_t at) {
                std::string homes;
                std::vector<std::string> seen;
                for (Tab const& tab : shell.tabs) {
                    HistoryEntry const* const open = tab.current();
                    if (!open || open->internal || !is_web_scheme(open->url.scheme))
                        continue;
                    std::string const where = open->url.serialize();
                    if (where.find('|') != std::string::npos || std::find(seen.begin(), seen.end(), where) != seen.end())
                        continue;
                    seen.push_back(where);
                    homes += (homes.empty() ? "" : "|") + where;
                }
                std::string const told = seen.empty() ? std::string("about:settings?home=none") : "about:settings?home=take&to=" + encode_query_value(homes);
                if (std::optional<net::Url> const page = net::parse_url(told))
                    shell.queue(at, *page, Mode::Replace);
            };
            if (engine_self)
                ask_shell(tell);
            else
                tell(*this, tab_index);
        } else if (request.home == "none") {
            said("No page of the web is open to be a home page.", true);
        } else if (request.home == "take") {
            std::size_t const count = home_pages(request.to).size();
            if (count > 0 && settings_store->set_value("home-page", request.to, why_not)) {
                settings_changed();
                said(count == 1 ? "The page that is open is the home page now."
                                : "The " + std::to_string(count) + " pages that are open are the home pages now.");
            } else {
                said(why_not.empty() ? std::string("No page of the web is open to be a home page.") : why_not, true);
            }
        }
        if (request.engine) {
            if (*request.engine == "none") {
                set_search_engine({}, {});
                said("No search engine is chosen now.");
            } else if (SearchEngine const* const engine = ui::search_engine(*request.engine)) {
                set_search_engine(std::string(engine->name), std::string(engine->url));
                said("Words typed into the address bar now go to " + std::string(engine->name) + ".");
            }
        }
        if (request.engine_url) {
            if (search_url_valid(*request.engine_url)) {
                std::optional<net::Url> const parsed = net::parse_url(*request.engine_url);
                std::string const name = !request.engine_name.empty() ? request.engine_name : parsed ? parsed->host : *request.engine_url;
                set_search_engine(name, *request.engine_url);
                said("Words typed into the address bar now go to " + name + ".");
            } else {
                said("That address cannot be searched with: it has to begin with https:// or http:// and have %s where the words go.", true);
            }
        }
        if (request.theme) {
            auto const found = std::find_if(theme_presets.begin(), theme_presets.end(),
                [&request](Browser::ThemePreset const& preset) { return preset.name == *request.theme; });
            if (found != theme_presets.end()) {
                Browser::ThemePreset const preset = *found;
                put_on_theme(preset.path);
                said("Put on: " + preset.name);
            }
        }
        if (request.theme_remove && request.sure)
            said(remove_theme(*request.theme_remove));
        if (request.bar) {
            std::optional<BookmarksBarMode> const mode = *request.bar == "always" ? std::optional(BookmarksBarMode::Always)
                : *request.bar == "newtab"                                        ? std::optional(BookmarksBarMode::NewTab)
                : *request.bar == "never"                                         ? std::optional(BookmarksBarMode::Never)
                                                                                  : std::nullopt;
            if (mode) {
                bookmarks.set_bar_mode(*mode);
                said("Saved.");
            }
        }
        if (spell && request.spelling) {
            spell->set_enabled(*request.spelling == "on");
            said("Saved.");
        }
        if (spell && request.spelling_language) {
            std::vector<std::string> const known = spell->languages();
            if (std::find(known.begin(), known.end(), *request.spelling_language) != known.end()) {
                spell->set_language(*request.spelling_language);
                said("Spelling is checked with the " + *request.spelling_language + " dictionary now.");
            }
        }
        if (request.notify && notification_sites.contains(*request.notify)) {
            std::optional<bool> const answer = request.notify_to == "allow" ? std::optional(true)
                : request.notify_to == "block"                              ? std::optional(false)
                                                                            : std::nullopt;
            if (answer || request.notify_to == "ask") {
                std::string const site = *request.notify;
                if (answer)
                    notification_sites[site] = *answer;
                else
                    notification_sites.erase(site);
                if (engine_self)
                    ask_shell([site, answer](Impl& shell, std::size_t) { shell.set_notification_site(site, answer); });
                else
                    set_notification_site(site, answer);
                said(answer ? "Saved." : site_shown(site) + " may ask again.");
            }
        }
        if (request.zoom_forget && zoom_levels.erase(*request.zoom_forget) > 0) {
            ++zoom_changes;
            if (engine_self) {
                ask_shell([site = *request.zoom_forget](Impl& shell, std::size_t) {
                    if (shell.zoom_levels.erase(site) > 0)
                        ++shell.zoom_changes;
                    shell.dirty.mark();
                });
            }
            said("That site is shown at " + std::to_string(default_zoom) + "% again.");
        }
        auto const container_named = [this](std::string const& name) {
            return std::find_if(containers.begin(), containers.end(), [&name](Browser::Container const& one) { return one.name == name; });
        };
        auto const name_fits = [](std::string const& name) {
            return !name.empty() && name.size() <= 40
                && std::none_of(name.begin(), name.end(), [](char const c) { return static_cast<unsigned char>(c) < 0x20; });
        };
        // (Two containers may be filed under different names and yet be
        // called the same by an extension; the reader's own are told apart.)
        auto const called = [this](std::string const& title, Browser::Container const* but = nullptr) {
            return std::any_of(containers.begin(), containers.end(),
                [&](Browser::Container const& one) { return &one != but && one.shown() == title; });
        };
        if (request.container_add) {
            if (!name_fits(*request.container_add)) {
                said("A container's name is up to forty letters.", true);
            } else if (called(*request.container_add)) {
                said("There is a container called " + *request.container_add + " already.", true);
            } else {
                std::vector<Browser::Container> now = containers;
                std::string const color = is_hex_color(request.color) ? request.color : std::string(container_colors()[now.size() % container_colors().size()]);
                Browser::Container added;
                added.name = fresh_container_name(now, *request.container_add);
                added.color = parse_theme_color(color).value_or(Color::rgb(0x64, 0x74, 0x8b));
                if (added.name != *request.container_add)
                    added.title = *request.container_add;
                now.push_back(std::move(added));
                containers_set(std::move(now));
                said("Added the container " + *request.container_add + ".");
            }
        }
        if (request.container) {
            auto const found = container_named(*request.container);
            if (found != containers.end()) {
                std::vector<Browser::Container> now = containers;
                Browser::Container& changed = now[static_cast<std::size_t>(found - containers.begin())];
                if (is_hex_color(request.color)) {
                    changed.color = parse_theme_color(request.color).value_or(changed.color);
                    containers_set(std::move(now));
                    said("Saved.");
                } else if (request.container_title) {
                    if (!name_fits(*request.container_title)) {
                        said("A container's name is up to forty letters.", true);
                    } else if (called(*request.container_title, &*found)) {
                        said("There is a container called " + *request.container_title + " already.", true);
                    } else if (*request.container_title != found->shown()) {
                        std::string const was = found->shown();
                        changed.title = *request.container_title == changed.name ? std::string() : *request.container_title;
                        containers_set(std::move(now));
                        said("Renamed the container " + was + " to " + *request.container_title + ".");
                    }
                }
            }
        }
        if (request.container_remove && request.sure) {
            auto const found = container_named(*request.container_remove);
            if (found != containers.end()) {
                std::vector<Browser::Container> now = containers;
                now.erase(now.begin() + (found - containers.begin()));
                std::string const gone = *request.container_remove;
                std::string const was = found->shown();
                containers_set(std::move(now), gone);
                said("Removed the container " + was + ", its tabs, its cookies and its stored data.");
            }
        }
        if (request.choose_downloads) {
            platform::FileChoice choice;
            choice.title = "Choose where downloads are saved";
            choice.directory = true;
            if (engine_self)
                ask_shell([choice](Impl& shell, std::size_t at) { shell.open_file_chooser(at, nullptr, choice); });
            else
                open_file_chooser(tab_index, nullptr, choice);
        }
        if (request.open) {
            if (*request.open == "profile")
                said(show_folder(profile_folder, "profile folder"));
            else if (*request.open == "downloads")
                said(show_folder(downloads_directory, "downloads folder"));
            else if (*request.open == "themes")
                said(show_folder(user_themes_directory, "themes folder"));
        }
        if (request.keys) {
            if (engine_self)
                ask_shell([](Impl& shell, std::size_t) {
                    if (shell.security_keys->active() == 0)
                        shell.key_settings.open();
                });
            else if (security_keys->active() == 0)
                key_settings.open();
        }
    }
    if (asked) {
        if (std::optional<net::Url> const view = net::parse_url(settings_view_address(request))) {
            entry.url = *view;
            entry.final_url = *view;
        }
        // What was asked is done: the page shows the view, not the asking.
        SettingsRequest view;
        view.section = request.section;
        view.search = request.search;
        request = std::move(view);
    }

    content.view = request;
    content.settings = settings();
    content.downloads_folder = downloads_directory;
    content.can_choose_folder = true;
    content.can_open_folders = static_cast<bool>(file_opener);
    content.spelling_available = spell && spell->ready();
    if (spell) {
        content.spelling_on = spell->enabled();
        content.spelling_language = spell->language();
        content.spelling_languages = spell->languages();
    }
    for (std::string const& tag : system_languages)
        content.system_languages += (content.system_languages.empty() ? "" : ", ") + tag;
    content.proxy_overridden = proxy_override.has_value();
    if (std::optional<ProxyControl> const control = proxy_control())
        content.proxy_extension = control->entry.name;
    // What the system's proxy settings come to: each server by what it is for.
    if (system_proxy.mode == net::ProxyConfig::Mode::Manual) {
        auto const say = [&content](std::optional<net::ProxyServer> const& server, std::string_view what) {
            if (server)
                content.system_proxy += (content.system_proxy.empty() ? "" : ", ") + server->key() + " for " + std::string(what);
        };
        say(system_proxy.http, "http");
        say(system_proxy.https, "https");
        say(system_proxy.fallback, "the rest");
    }
    content.version = std::string(version_string);
    content.newer_version = newer_version;
    content.updates_available = updates_available;
    content.update_installs = update_installs;
    for (Browser::ThemePreset const& preset : theme_presets) {
        ThemeFrom const from = theme_from(preset.path);
        content.themes.push_back({ preset.name,
            from == ThemeFrom::Shipped ? "Comes with Sashfold" : from == ThemeFrom::Own ? "Your own" : "Made for another browser, converted",
            preset.name == base_theme.name, from != ThemeFrom::Shipped });
    }
    content.bookmarks_bar = bookmarks.bar_mode() == BookmarksBarMode::Never ? "never"
        : bookmarks.bar_mode() == BookmarksBarMode::NewTab              ? "newtab"
                                                                            : "always";
    {
        platform::Appearance const desktop = platform::appearance();
        content.system_dark = desktop.dark;
        content.system_reduced_motion = desktop.reduced_motion;
    }
    content.certificate_exceptions = site_rules->certificates().size();
    content.visits_kept = history_store->size();
    content.filter_lists = filter_lists;
    content.filter_folder = filter_folder;
    for (auto const& [site, allowed] : notification_sites)
        content.notification_sites.emplace_back(site, allowed);
    for (auto const& [site, percent] : zoom_levels)
        content.zoom_sites.emplace_back(site, percent);
    for (SiteRules::Said const& given : site_rules->said()) {
        for (SiteRules::Permission const& permission : SiteRules::permissions()) {
            if (permission.name == given.permission)
                content.site_answers.emplace_back(given.origin,
                    std::string(permission.title) + (given.answer == SiteRules::Answer::Allow ? " allowed" : " blocked"));
        }
    }
    for (auto const& [host, sha256] : site_rules->certificates())
        content.site_answers.emplace_back("https://" + host, "A certificate you chose to go on with is kept");
    for (std::string const& host : site_rules->plain_http_hosts())
        content.site_answers.emplace_back("http://" + host, "Plain HTTP allowed until Sashfold closes");
    for (Browser::Container const& container : containers)
        content.containers.push_back({ container.name, hex_of(container.color), container.title });
    content.profile_folder = profile_folder;
    if (tab_index < tabs.size())
        tabs[tab_index].settings_drawn = settings_store->changes();
    settings_said = content.notice;
    settings_said_problem = content.problem;
    settings_said_at = std::chrono::steady_clock::now();
    refresh_hover();
    dirty.mark();
    return settings_page(content);
}

void Browser::Impl::refresh_settings_pages()
{
    std::uint64_t const changes = settings_store->changes();
    if (changes == settings_refreshed || settings_drawing)
        return;
    settings_refreshed = changes;
    for (std::size_t i = 0; i < tabs.size(); ++i) {
        Tab& tab = tabs[i];
        HistoryEntry const* const entry = tab.current();
        if (!entry || entry->url.scheme != "about" || entry->url.serialize_path() != "settings")
            continue;
        if (pages_in_engines) {
            if (tab.engine)
                ask(tab, [](Browser& page) { page.m_impl->refresh_settings_pages(); });
            continue;
        }
        if (tab.settings_drawn == changes || tab.navigating
            || std::any_of(pending.begin(), pending.end(), [i](Pending const& load) { return load.tab == i; }))
            continue;
        // (What it said a moment ago — of a theme the window has only now
        // put on — it says still.)
        if (settings_notice.empty() && !settings_said.empty()
            && std::chrono::steady_clock::now() - settings_said_at < std::chrono::seconds(6)) {
            settings_notice = settings_said;
            settings_problem = settings_said_problem;
        }
        if (std::optional<net::Url> const view = net::parse_url(settings_view_address(settings_request_of(entry->url.query))))
            queue(i, *view, Mode::Replace);
    }
}

std::string Browser::Impl::hex_with_colons(std::span<std::uint8_t const> bytes)
{
    std::string out;
    for (std::uint8_t const byte : bytes) {
        if (!out.empty())
            out += ':';
        out += "0123456789ABCDEF"[byte >> 4];
        out += "0123456789ABCDEF"[byte & 15];
    }
    return out;
}

SitePageContent::Certificate Browser::Impl::certificate_shown(tls::Certificate const& certificate, std::int64_t now, bool servers_own)
{
    SitePageContent::Certificate shown;
    shown.subject = name_shown(certificate.subject);
    shown.subject_whole = certificate.subject.display;
    shown.issuer = name_shown(certificate.issuer);
    shown.issuer_whole = certificate.issuer.display;
    shown.valid_from = date_words(certificate.not_before);
    shown.valid_to = date_words(certificate.not_after);
    shown.outdated = now < certificate.not_before || now > certificate.not_after;
    if (servers_own)
        shown.names = certificate.subject_alt_name.dns_names;
    using KeyKind = tls::PublicKey::Kind;
    if (certificate.public_key.kind == KeyKind::Rsa)
        shown.key = "RSA, " + std::to_string(certificate.public_key.rsa.n.bit_length()) + " bits";
    else if (certificate.public_key.kind == KeyKind::Ec)
        shown.key = std::string("Elliptic curve ")
            + (certificate.public_key.curve == crypto::CurveId::P256 ? "P-256" : certificate.public_key.curve == crypto::CurveId::P384 ? "P-384" : "P-521");
    using Signed = tls::SignatureKind;
    std::string const hash = certificate.signature_algorithm.hash == crypto::HashId::Sha256 ? "SHA-256"
        : certificate.signature_algorithm.hash == crypto::HashId::Sha384                    ? "SHA-384"
        : certificate.signature_algorithm.hash == crypto::HashId::Sha512                    ? "SHA-512"
                                                                                            : "SHA-1";
    if (certificate.signature_algorithm.kind == Signed::RsaPkcs1)
        shown.signature = hash + " with RSA";
    else if (certificate.signature_algorithm.kind == Signed::RsaPss)
        shown.signature = hash + " with RSA-PSS";
    else if (certificate.signature_algorithm.kind == Signed::Ecdsa)
        shown.signature = hash + " with ECDSA";
    shown.serial = hex_with_colons(certificate.serial);
    crypto::Sha256::Digest const digest = crypto::Sha256::hash(certificate.der);
    shown.sha256 = hex_with_colons(digest);
    return shown;
}

std::string Browser::Impl::permission_answer(std::string const& permission, std::string const& origin) const
{
    if (permission == "notifications") {
        auto const found = notification_sites.find(origin);
        return found == notification_sites.end() ? "ask" : found->second ? "allow" : "block";
    }
    SiteRules::Answer const answer = site_rules->answer(permission, origin);
    return answer == SiteRules::Answer::Allow ? "allow" : answer == SiteRules::Answer::Block ? "block" : "ask";
}

bool Browser::Impl::set_permission(std::string const& permission, std::string const& origin, std::string const& to)
{
    if (to != "allow" && to != "block" && to != "ask")
        return false;
    if (permission == "notifications") {
        std::optional<bool> const answer = to == "allow" ? std::optional(true) : to == "block" ? std::optional(false) : std::nullopt;
        if (answer)
            notification_sites[origin] = *answer;
        else
            notification_sites.erase(origin);
        if (engine_self)
            ask_shell([origin, answer](Impl& shell, std::size_t) { shell.set_notification_site(origin, answer); });
        else
            set_notification_site(origin, answer);
        return true;
    }
    if (!site_rules->set_answer(permission, origin,
            to == "allow" ? SiteRules::Answer::Allow : to == "block" ? SiteRules::Answer::Block : SiteRules::Answer::Unsaid))
        return false;
    if (permission == "camera" || permission == "microphone") {
        // (Said on purpose, whatever was waved away before.)
        auto const may_ask_again = [what = std::pair { origin, std::string(permission) }](Impl& shell) { shell.questions_closed.erase(what); };
        if (engine_self)
            ask_shell([may_ask_again](Impl& shell, std::size_t) { may_ask_again(shell); });
        else
            may_ask_again(*this);
        capture_rules_changed();
    }
    return true;
}

std::vector<std::string> Browser::Impl::site_cookie_containers(bool private_view)
{
    if (private_view)
        return { std::string(private_container_name) };
    return loader.cookie_containers();
}

SitePageContent::Site Browser::Impl::site_facts(std::string const& origin, bool private_view)
{
    SitePageContent::Site site;
    site.origin = origin;
    std::optional<net::Url> const url = net::parse_url(origin + "/");
    site.host = url ? host_of(*url) : origin;
    bool const https = url && url->scheme == "https";
    bool const local = is_local_host(site.host);
    site.certificate_excepted = platform::host_has_certificate_exception(site.host);
    for (auto const& [host, sha256] : site_rules->certificates())
        site.certificate_kept = site.certificate_kept || host == site.host;
    site.plain_http_allowed = site_rules->plain_http_allowed(site.host);
    site.https_always = loader.requires_https(site.host);
    std::int64_t const now = unix_now();
    if (https) {
        if (std::optional<platform::TlsFacts> const facts = platform::tls_facts(site.host, url->port.value_or(443))) {
            site.connection = facts->excepted || site.certificate_excepted ? "excepted" : "secure";
            site.protocol = facts->protocol;
            site.cipher_suite = facts->cipher_suite;
            site.application_protocol = facts->application_protocol;
            for (std::size_t i = 0; i < facts->chain.size(); ++i) {
                if (std::optional<tls::Certificate> const certificate = tls::parse_certificate(facts->chain[i]))
                    site.chain.push_back(certificate_shown(*certificate, now, i == 0));
            }
        } else if (site.certificate_excepted) {
            site.connection = "excepted";
        }
    } else if (url && url->scheme == "http") {
        site.connection = local ? "local" : "plain";
    }
    site.permissions.push_back({ "notifications", "Notifications", "The site asks before it may show any.", permission_answer("notifications", origin), true });
    for (SiteRules::Permission const& permission : SiteRules::permissions())
        site.permissions.push_back({ std::string(permission.name), std::string(permission.title), std::string(permission.unsaid),
            permission_answer(std::string(permission.name), origin), permission.asked });
    if (auto const zoom = zoom_levels.find(site.host); zoom != zoom_levels.end())
        site.zoom = zoom->second;
    for (std::string const& container : site_cookie_containers(private_view)) {
        for (Loader::SiteCookie const& cookie : loader.site_cookies(site.host, container)) {
            // (The private tabs' container has no name to show.)
            site.cookies.push_back({ cookie.name, cookie.domain, cookie.path, private_view ? std::string() : container, cookie.bytes,
                !cookie.host_only, cookie.secure, cookie.http_only, cookie.expires ? date_words(*cookie.expires) : std::string(),
                private_view || container.empty() ? std::string() : container_title(container) });
        }
    }
    SiteStorage const stored = site_storage(origin, private_view);
    site.stored_items = stored.local_items;
    site.stored_bytes = stored.local_bytes;
    site.databases = stored.databases;
    site.database_bytes = stored.database_bytes;
    site.blocked = loader.blocked_requests_for(site.host);
    return site;
}

std::vector<SitePageContent::Listed> Browser::Impl::sites_listed()
{
    std::map<std::string, SitePageContent::Listed> sites;
    auto const at = [&sites](std::string const& origin) -> SitePageContent::Listed& {
        SitePageContent::Listed& one = sites[origin];
        one.origin = origin;
        return one;
    };
    // A cookie is its domain's: listed under that domain's HTTPS site,
    // or its HTTP one where only that has anything else kept.
    std::vector<std::pair<std::string, std::size_t>> cookie_hosts;
    for (std::string const& container : loader.cookie_containers()) {
        for (Loader::SiteCookie const& cookie : loader.site_cookies({}, container))
            cookie_hosts.emplace_back(cookie.domain, cookie.bytes);
    }
    for (std::string const& origin : storing_origins()) {
        SiteStorage const stored = site_storage(origin);
        if (stored.any())
            at(origin).bytes += stored.local_bytes + stored.database_bytes;
    }
    for (auto const& [site, allowed] : notification_sites)
        at(site).said.push_back(allowed ? "Notifications allowed" : "Notifications blocked");
    for (SiteRules::Said const& said : site_rules->said()) {
        for (SiteRules::Permission const& permission : SiteRules::permissions()) {
            if (permission.name == said.permission)
                at(said.origin).said.push_back(std::string(permission.title) + (said.answer == SiteRules::Answer::Allow ? " allowed" : " blocked"));
        }
    }
    for (std::string const& host : site_rules->plain_http_hosts())
        at("http://" + host).said.push_back("Plain HTTP allowed");
    for (auto const& [host, sha256] : site_rules->certificates())
        at("https://" + host).said.push_back("Certificate exception kept");
    for (auto const& [host, bytes] : cookie_hosts) {
        std::string const secure = "https://" + host;
        std::string const plain = "http://" + host;
        SitePageContent::Listed& one = at(!sites.contains(secure) && sites.contains(plain) ? plain : secure);
        ++one.cookies;
        one.bytes += bytes;
    }
    std::vector<SitePageContent::Listed> out;
    for (auto& [origin, one] : sites)
        out.push_back(std::move(one));
    return out;
}

std::string Browser::Impl::site_document(net::Url const& url, HistoryEntry& entry, bool own_page, bool private_view)
{
    SiteRequest request = site_request_of(url.query);
    SitePageContent content;
    auto const said = [&content](std::string words, bool problem = false) {
        content.notice = std::move(words);
        content.problem = problem;
    };
    // A site is an origin of the web; anything else is the list.
    std::optional<net::Url> const named = request.site.empty() ? std::nullopt : net::parse_url(request.site + "/");
    if (!request.site.empty() && (!named || !is_web_scheme(named->scheme) || named->serialize_origin() != request.site)) {
        if (named && is_web_scheme(named->scheme))
            request.site = named->serialize_origin();
        else
            request = SiteRequest {};
    }
    bool const asked = request.acts();
    if (asked && own_page && !request.site.empty()) {
        std::string const origin = request.site;
        std::string const host = host_of(*net::parse_url(origin + "/"));
        if (request.permission) {
            if (set_permission(*request.permission, origin, request.to))
                said("Saved.");
        }
        if (request.cookie) {
            // (A private tab's page deletes from the private tabs' jar,
            // and no other page reaches into that one.)
            std::string const container = private_view ? std::string(private_container_name) : request.cookie_container;
            std::size_t const gone = !private_view && is_private(container) ? 0
                : loader.remove_site_cookies(host, container, *request.cookie, request.cookie_domain, request.cookie_path);
            said(gone > 0 ? "Deleted the cookie " + *request.cookie + "." : "That cookie is no longer there.", gone == 0);
        }
        if (request.clear && request.sure) {
            std::size_t cookies = 0;
            for (std::string const& container : site_cookie_containers(private_view))
                cookies += loader.remove_site_cookies(host, container);
            if (engine_self)
                engine_self->shell->clear_shared_storage(0, origin, private_view);
            else
                clear_shared_storage(0, origin, private_view);
            said("Deleted " + std::to_string(cookies) + (cookies == 1 ? " cookie" : " cookies") + " and what " + host + " had stored.");
        }
        if (request.forget_certificate) {
            platform::remove_certificate_exceptions(host);
            site_rules->forget_certificate(host);
            said("The certificate exception for " + host + " is taken back. A page of it that is open stays as it is until it is loaded again.");
        }
        if (request.forget_http && site_rules->forget_plain_http(host))
            said(host + " is asked for over HTTPS again.");
        if (request.forget_zoom && zoom_levels.erase(host) > 0) {
            ++zoom_changes;
            if (engine_self) {
                ask_shell([host](Impl& shell, std::size_t) {
                    if (shell.zoom_levels.erase(host) > 0)
                        ++shell.zoom_changes;
                    shell.dirty.mark();
                });
            }
            said("That site is shown at " + std::to_string(default_zoom) + "% again.");
        }
    }
    if (asked || request.clear) {
        // The asking is done, or was asked once and waits to be asked
        // again: the entry is the view's either way, apart from that.
        SiteRequest view;
        view.site = request.site;
        view.search = request.search;
        view.clear = request.clear && !request.sure;
        if (std::optional<net::Url> const shown = net::parse_url(site_view_address(view))) {
            entry.url = *shown;
            entry.final_url = *shown;
        }
        request = std::move(view);
    }
    content.view = request;
    if (!request.site.empty())
        content.site = site_facts(request.site, private_view);
    else
        content.sites = sites_listed();
    refresh_hover();
    dirty.mark();
    return site_page(content);
}

std::optional<std::string> Browser::Impl::site_in_front() const
{
    Tab const* const tab = active_tab();
    HistoryEntry const* const entry = tab ? tab->current() : nullptr;
    if (!entry || !is_web_scheme(entry->final_url.scheme))
        return std::nullopt;
    return entry->final_url.serialize_origin();
}

void Browser::Impl::open_site_page(std::string const& origin)
{
    if (std::optional<net::Url> const page = net::parse_url(site_page_address(origin))) {
        Tab const* const from = active_tab();
        open_tab_beside(from ? from->container : std::string(), *page, active, true);
    }
}

void Browser::Impl::open_site_menu()
{
    std::optional<std::string> const origin = site_in_front();
    ChromeLayout const c = layout_chrome();
    if (!origin || c.site_button.is_empty())
        return;
    Tab const* const tab = active_tab();
    SitePageContent::Site const site = site_facts(*origin, tab && is_private(tab->container));
    std::vector<MenuItem> items;
    HistoryEntry const* const entry = tab ? tab->current() : nullptr;
    bool const shells_own = entry && entry->internal;
    std::string const line = shells_own ? "This page is Sashfold's own, shown in the site's place"
        : site.connection == "secure"   ? "The connection is secure"
        : site.connection == "excepted" ? "Not secure: you went on past a certificate warning"
        : site.connection == "plain"    ? "Not secure: this site uses plain HTTP"
        : site.connection == "local"    ? "A site on your own network, over plain HTTP"
                                        : "The connection is not known";
    items.push_back(menu_item(line, site.protocol, [] { }, false));
    if (!site.chain.empty())
        items.push_back(menu_item("Certificate issued by " + site.chain.front().issuer, {}, [this, origin] { open_site_page(*origin); }));
    if (std::string const recording = recording_words(tab->recording); !recording.empty()) {
        items.push_back(menu_item(recording, {}, [] { }, false));
        items.push_back(menu_item("Stop recording", {}, [this] {
            if (Tab* const front = active_tab())
                stop_recording(*front);
        }));
    }
    items.push_back({});
    std::uint64_t kept = site.stored_bytes + site.database_bytes;
    for (SitePageContent::Cookie const& cookie : site.cookies)
        kept += cookie.bytes;
    items.push_back(menu_item("Cookies and site data",
        std::to_string(site.cookies.size()) + (site.cookies.size() == 1 ? " cookie, " : " cookies, ") + size_words(kept),
        [this, origin] { open_site_page(*origin); }));
    for (SitePageContent::Permission const& permission : site.permissions) {
        MenuItem row = menu_item(permission.title, {}, [] { });
        for (auto const& [value, label] : { std::pair<std::string, std::string> { "ask", permission.asked ? "Ask" : "As usual" },
                 std::pair<std::string, std::string> { "allow", "Allow" }, std::pair<std::string, std::string> { "block", "Block" } }) {
            MenuItem choice = menu_item(label, {}, [this, name = permission.name, origin, value] {
                set_permission(name, *origin, value);
                if (Tab* const front = active_tab())
                    say_status(*front, "Saved for " + site_shown(*origin));
            });
            choice.checked = permission.answer == value;
            row.children.push_back(std::move(choice));
        }
        items.push_back(std::move(row));
    }
    if (site.blocked > 0)
        items.push_back(menu_item(std::to_string(site.blocked) + (site.blocked == 1 ? " request blocked" : " requests blocked"), {}, [] { }, false));
    items.push_back({});
    items.push_back(menu_item("Site settings", {}, [this, origin] { open_site_page(*origin); }));
    open_menu(std::move(items), c.site_button.x, c.address.bottom() + theme.border_width);
    site_menu_open = !menus.empty();
}

void Browser::Impl::set_base_theme(Theme loaded)
{
    bool const other_bar = loaded.download_bar != base_theme.download_bar;
    base_theme = std::move(loaded);
    if (other_bar && !engine_self)
        use_download_bar();
    theme = base_theme.scaled(scale);
    load_theme_pictures();
    if (pages_in_engines) {
        // Each page takes the theme itself, for what of it a page shows.
        for (std::size_t i = 0; i < tabs.size(); ++i) {
            if (tabs[i].engine && tabs[i].engine.get() != theme_told_by)
                ask(tabs[i], [told = base_theme](Browser& shell) { shell.set_theme(told); });
        }
        refresh_hover();
        dirty.mark();
        return;
    }
    for (Tab& tab : tabs) {
        // The new-tab page is made of the theme's colors and pictures:
        // one that is showing is made again, not left in the theme it
        // opened under.
        HistoryEntry const* const entry = tab.current();
        if (entry && is_about_newtab(entry->url))
            render(tab);
        else
            relayout(tab);
    }
    refresh_hover();
    dirty.mark();
}

void Browser::Impl::load_theme_pictures()
{
    // (An engine draws no header: the theme's pictures, and the face the
    // chrome's words are set in, are the shell's that keeps the chrome.)
    if (engine_self)
        return;
    // The face its words are set in goes on with the rest of the theme.
    set_chrome_font_family(base_theme.font_family);
    bookmark_widths_at = ~std::uint64_t { 0 }; // another face, other widths
    theme_problems.clear();
    auto const load = [&](std::vector<ThemePicture> const& named, ThemeLayers& into, char const* surface) {
        into = ThemeLayers {};
        for (std::size_t i = 0; i < named.size(); ++i) {
            auto const problem = [&](std::string const& what) {
                theme_problems.push_back(std::string("theme: images.") + surface + "[" + std::to_string(i)
                    + "]: " + what + ": " + named[i].path);
            };
            std::error_code error;
            std::uintmax_t const size = std::filesystem::file_size(named[i].path, error);
            if (error) {
                problem("cannot read");
                continue;
            }
            if (size > max_theme_picture_bytes) {
                problem("larger than a theme's picture may be");
                continue;
            }
            std::optional<std::string> const read = platform::read_file(named[i].path, max_theme_picture_bytes);
            if (!read) {
                problem("cannot read"); // there, and not ours to open
                continue;
            }
            std::vector<std::uint8_t> bytes(read->begin(), read->end());
            std::optional<Bitmap> decoded = decode_image_bytes(bytes);
            if (!decoded || decoded->width() <= 0 || decoded->height() <= 0) {
                problem("not a picture in a format read here");
                continue;
            }
            if (static_cast<std::int64_t>(decoded->width()) * decoded->height() > max_theme_picture_pixels) {
                problem("more pixels than a theme's picture may have");
                continue;
            }
            ThemeLayers::Layer layer { std::move(*decoded), named[i], std::nullopt, 0, nullptr, -1 };
            if (std::optional<AnimatedImage> moving = AnimatedImage::open(std::move(bytes))) {
                layer.animation = std::make_unique<AnimatedImage>(std::move(*moving));
                layer.picture = layer.animation->canvas();
            }
            into.layers.push_back(std::move(layer));
        }
    };
    load(base_theme.frame_pictures, frame_pictures, "frame");
    load(base_theme.toolbar_pictures, toolbar_pictures, "toolbar");
    load(base_theme.tab_background_pictures, tab_background_pictures, "tab-background");
}

bool Browser::Impl::advance_theme_pictures()
{
    if (!window_visible || motion_reduced)
        return false; // nobody is looking, or the reader asks for less motion
    double const now = script_now();
    bool moved = false;
    for (ThemeLayers* const surface : { &frame_pictures, &toolbar_pictures, &tab_background_pictures }) {
        for (ThemeLayers::Layer& layer : surface->layers) {
            if (!layer.animation || layer.animation->finished())
                continue;
            if (layer.next_frame_at < 0)
                layer.next_frame_at = now + layer.animation->delay_ms();
            if (now < layer.next_frame_at)
                continue;
            int steps = 0;
            while (now >= layer.next_frame_at && steps < 8 && layer.animation->advance()) {
                layer.next_frame_at += layer.animation->delay_ms();
                ++steps;
            }
            if (now >= layer.next_frame_at)
                layer.next_frame_at = now + layer.animation->delay_ms();
            if (steps == 0)
                continue;
            layer.picture = layer.animation->canvas();
            layer.scaled.reset();
            layer.scaled_for = 0;
            surface->laid.reset();
            moved = true;
        }
    }
    if (moved)
        header_dirty = true;
    return moved;
}

}
