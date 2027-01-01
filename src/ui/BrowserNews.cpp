#include "ui/BrowserImpl.h"

#include "ui/PageNews.h"

// What the window tells every page (ui/PageNews.h), and a page hearing it.

namespace sashfold::ui {

namespace {

template<typename... Cases> struct Cases_of : Cases... {
    using Cases::operator()...;
};

}

void Browser::Impl::tell_pages(news::PageNews const& news)
{
    // Always as bytes, which is how a page in a process of its own will have
    // it: what cannot be written down and read back is found out here.
    std::shared_ptr<std::vector<std::uint8_t> const> const bytes = std::make_shared<std::vector<std::uint8_t>>(news::encode(news));
    tell_pages([bytes](Browser& page) { page.m_impl->hear_news(page, *bytes); });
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

void Browser::Impl::tell_theme_presets()
{
    news::ThemePresets told;
    for (Browser::ThemePreset const& one : theme_presets)
        told.presets.push_back({ one.name, one.path });
    tell_pages(told);
}

void Browser::Impl::tell_containers()
{
    news::Containers told;
    for (Browser::Container const& one : containers)
        told.containers.push_back({ one.name, one.color.r, one.color.g, one.color.b, one.color.a, one.id, one.title, one.icon });
    tell_pages(told);
}

void Browser::Impl::hear_news(Browser& page, std::vector<std::uint8_t> const& bytes)
{
    std::optional<news::PageNews> news = news::decode(bytes.data(), bytes.size());
    if (!news) {
        std::cerr << "a message to the pages could not be read (" << bytes.size() << " bytes)\n";
        return;
    }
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
                std::vector<Browser::ThemePreset> presets;
                for (news::ThemePresets::One& one : told.presets)
                    presets.push_back({ std::move(one.name), std::move(one.path) });
                page.set_theme_presets(std::move(presets));
            },
            [&](news::Containers& told) {
                std::vector<Browser::Container> now;
                for (news::Containers::One& one : told.containers)
                    now.push_back({ std::move(one.name), Color { one.red, one.green, one.blue, one.alpha }, one.id, std::move(one.title), std::move(one.icon) });
                page.set_containers(std::move(now));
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
        },
        *news);
}

}
