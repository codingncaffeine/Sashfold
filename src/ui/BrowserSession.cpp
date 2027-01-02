#include "ui/BrowserImpl.h"

namespace sashfold::ui {

Profile const& Browser::Impl::whole_profile() const
{
    if (!pages_in_engines) {
        reported_profile = profile;
        reported_profile.picture_frames = moving_frames->load();
        return reported_profile;
    }
    reported_profile = profile;
    add_page_profile(reported_profile, retired_profile);
    for (Tab const& tab : tabs) {
        if (tab.engine)
            add_page_profile(reported_profile, tab.engine->threaded ? tab.page_profile : tab.engine->page().profile);
    }
    reported_profile.picture_frames = moving_frames->load();
    // (The count is the whole process's, and any page of it can tell.)
    for (Tab const& tab : tabs) {
        if (std::optional<std::vector<std::string>> const told = probe_of(tab, "picture_frames"); told && !told->empty()) {
            picture_frames_away = std::strtoull(told->front().c_str(), nullptr, 10);
            break;
        }
    }
    reported_profile.picture_frames += picture_frames_away;
    return reported_profile;
}

HistoryEntry Browser::Impl::blank_entry()
{
    HistoryEntry entry;
    entry.url = *net::parse_url("about:blank");
    entry.final_url = entry.url;
    entry.content_type = "text/html";
    entry.status = 200;
    return entry;
}

void Browser::Impl::add_blank_tab(std::string container)
{
    Tab tab;
    tab.container = std::move(container);
    tab.history.push_back(blank_entry());
    std::size_t const at = insert_tab(tabs.size(), std::move(tab), true);
    render(tabs[at]);
    sync_address();
}

std::size_t Browser::Impl::insert_tab(std::size_t position, Tab tab, bool to_front)
{
    close_menus(); // a tab's menu names its tab by where it stood
    position = std::min(position, tabs.size());
    bool const first = tabs.empty();
    tabs.insert(tabs.begin() + static_cast<std::ptrdiff_t>(position), std::move(tab));
    for (Pending& load : pending) {
        if (load.tab >= position)
            ++load.tab;
    }
    for (PendingWindow& window : pending_windows) {
        if (window.opener >= position)
            ++window.opener;
    }
    if (to_front || first) {
        active = position;
        opened_beside = 0;
    } else if (active >= position) {
        ++active;
    }
    note_front();
    dirty.mark();
    return position;
}

void Browser::Impl::new_private_tab()
{
    if (engine_self) {
        ask_shell(asks::Plain { asks::Plain::What::NewPrivateTab });
        return;
    }
    blur_address();
    add_blank_tab(std::string(private_container_name));
    private_session = true;
    if (std::optional<net::Url> const page = net::parse_url("about:private"))
        queue(active, *page, Mode::Replace);
    focus_address(false);
    refresh_hover();
}

void Browser::Impl::open_link_privately(net::Url const& url)
{
    // (Who led there is not said: a private tab begins with nothing.)
    if (engine_self) {
        ask_shell(asks::OpenTab { url.serialize(), {}, true });
        return;
    }
    private_session = true;
    open_tab_beside(std::string(private_container_name), url, active, true);
}

void Browser::Impl::end_private_session_if_over()
{
    if (engine_self || !private_session || any_private_tab())
        return;
    private_session = false;
    loader.end_private_session();
    {
        std::scoped_lock const lock(stores_mutex, bindings::storage_areas_mutex());
        std::string const prefix = std::string(private_container_name) + "\n";
        for (auto& [key, area] : storage) {
            if (key.starts_with(prefix) && !area.items.empty()) {
                area.items.clear();
                area_emptied(key, ++area.changes);
            }
        }
        std::erase_if(indexed_db, [&prefix](auto const& kept) { return kept.first.starts_with(prefix); });
        std::erase_if(file_storages, [&prefix](auto const& kept) { return kept.first.starts_with(prefix); });
    }
    for (DownloadEntry const& entry : download_list->entries()) {
        if (is_private(entry.container) && !entry.unfinished())
            download_list->remove(entry.id);
    }
    dirty.mark();
}

Browser::Container const* Browser::Impl::container_named(std::string_view name) const
{
    if (name.empty())
        return nullptr;
    for (Browser::Container const& container : containers)
        if (container.name == name)
            return &container;
    return nullptr;
}

Browser::Container const* Browser::Impl::container_numbered(std::uint32_t id) const
{
    for (Browser::Container const& container : containers)
        if (container.id == id && id != 0)
            return &container;
    return nullptr;
}

std::string Browser::Impl::container_title(std::string_view name) const
{
    Browser::Container const* const container = container_named(name);
    return container ? container->shown() : std::string(name);
}

void Browser::Impl::number_containers(std::vector<Browser::Container>& list)
{
    for (Browser::Container const& container : list)
        containers_next = std::max(containers_next, container.id + 1);
    for (Browser::Container& container : list) {
        if (container.id == 0)
            container.id = containers_next++;
    }
}

std::string Browser::Impl::fresh_container_name(std::vector<Browser::Container> const& list, std::string_view title)
{
    std::string const stem = title.empty() ? std::string("Container") : std::string(title);
    std::string name = stem;
    auto const taken = [&list](std::string const& wanted) {
        return std::any_of(list.begin(), list.end(), [&wanted](Browser::Container const& one) { return one.name == wanted; });
    };
    for (int count = 2; taken(name); ++count)
        name = stem + " " + std::to_string(count);
    return name;
}

void Browser::Impl::tell_store_of_containers()
{
    std::vector<ext::Store::ContainerRef> refs;
    for (Browser::Container const& container : containers)
        refs.push_back({ container.id, container.name });
    extensions->set_containers(std::move(refs));
}

std::string Browser::Impl::next_container() const
{
    Tab const* const tab = active_tab();
    if (!tab || containers.empty())
        return {};
    if (tab->container.empty())
        return containers.front().name;
    for (std::size_t i = 0; i < containers.size(); ++i) {
        if (containers[i].name == tab->container)
            return i + 1 < containers.size() ? containers[i + 1].name : std::string();
    }
    return containers.front().name;
}

bindings::StorageArea* Browser::Impl::storage_area(std::string_view container, std::string_view origin)
{
    // The areas themselves, which are the shell's; a page in an engine has
    // a copy (area_copy).
    std::lock_guard<std::mutex> const lock(stores_mutex);
    return &storage[storage_key(container, origin)];
}

std::string Browser::Impl::storage_folder_name(std::string_view container, std::string_view origin)
{
    auto const encode = [](std::string_view text) {
        static constexpr char hex[] = "0123456789ABCDEF";
        std::string out;
        for (char const c : text) {
            auto const byte = static_cast<unsigned char>(c);
            if (is_ascii_alphanumeric(byte) || byte == '.' || byte == '-') {
                out.push_back(c);
            } else {
                out.push_back('%');
                out.push_back(hex[byte >> 4]);
                out.push_back(hex[byte & 0xF]);
            }
        }
        return out;
    };
    std::string name = encode(origin);
    if (!container.empty())
        name += "^" + encode(container);
    return name;
}

bool Browser::Impl::is_place_of(std::string_view place, std::string_view origin)
{
    std::size_t const within = place.find('^');
    if (place.substr(0, within) == origin)
        return true;
    std::optional<net::Url> const url = within == std::string_view::npos ? std::nullopt : net::parse_url(origin);
    return url && place.substr(within + 1) == net::site_of(*url);
}

bool Browser::Impl::is_folder_of(std::string_view folder, std::string_view origin)
{
    std::string_view const place = folder.substr(0, folder.find('^')); // (the container is after it)
    std::string const own = storage_folder_name({}, origin);
    if (place == own || place.starts_with(own + "%5E"))
        return true;
    std::optional<net::Url> const url = net::parse_url(origin);
    return url && place.ends_with("%5E" + storage_folder_name({}, net::site_of(*url)));
}

std::shared_ptr<idb::Databases> Browser::Impl::databases_for(std::string_view container, std::string_view origin)
{
    // (A page's are those of the container its engine is in, whatever it says.)
    if (engine_self && engine_self->away)
        return engine_self->away->databases(origin);
    if (engine_self)
        return databases::asking_databases(idb::databases_of(engine_self->shell->kept_databases(engine_self->container, origin)));
    return idb::databases_of(kept_databases(container, origin));
}

std::shared_ptr<idb::Storage> Browser::Impl::kept_databases(std::string_view container, std::string_view origin)
{
    std::lock_guard<std::mutex> const lock(stores_mutex);
    std::shared_ptr<idb::Storage>& kept = indexed_db[storage_key(container, origin)];
    if (!kept) {
        // (A private tab's databases are kept in memory alone.)
        std::filesystem::path directory;
        if (!storage_directory.empty() && !is_private(container))
            directory = std::filesystem::path(storage_directory) / storage_folder_name(container, origin) / "indexeddb";
        kept = std::make_shared<idb::Storage>(directory);
    }
    return kept;
}

std::shared_ptr<fs::Storage> Browser::Impl::file_storage(std::string_view container, std::string_view origin)
{
    if (engine_self && engine_self->away)
        return files::asking_storage(engine_self->away->files(origin));
    if (engine_self)
        return files::asking_storage(engine_self->shell->files_connection(*engine_self, origin));
    return kept_files(container, origin);
}

std::shared_ptr<files::Connection> Browser::Impl::files_connection(Engine const& engine, std::string_view origin)
{
    return std::make_shared<files::Connection>(kept_files(engine.container, origin));
}

std::shared_ptr<fs::KeptStorage> Browser::Impl::kept_files(std::string_view container, std::string_view origin)
{
    std::lock_guard<std::mutex> const lock(stores_mutex);
    std::shared_ptr<fs::KeptStorage>& kept = file_storages[storage_key(container, origin)];
    if (!kept) {
        std::filesystem::path directory;
        if (!storage_directory.empty() && !is_private(container))
            directory = std::filesystem::path(storage_directory) / storage_folder_name(container, origin) / "files";
        kept = std::make_shared<fs::KeptStorage>(directory);
    }
    return kept;
}

std::string Browser::Impl::storage_json() const
{
    std::string out = "{\n  \"version\": 1,\n  \"areas\": [\n";
    bool first = true;
    // (The areas are the pages' too, which may be on threads of their own.)
    std::scoped_lock const lock(stores_mutex, bindings::storage_areas_mutex());
    for (auto const& [key, area] : storage) {
        if (area.items.empty())
            continue;
        std::size_t const newline = key.find('\n');
        std::string const container = key.substr(0, newline);
        if (is_private(container))
            continue; // what a private tab's sites store is kept in memory alone
        std::string const origin = newline == std::string::npos ? std::string() : key.substr(newline + 1);
        out += first ? "    {" : ",\n    {";
        first = false;
        out += "\"container\": " + json_quoted(container) + ", \"origin\": " + json_quoted(origin);
        if (auto const stamp = storage_stamps.find(key); stamp != storage_stamps.end() && stamp->second.modified != 0)
            out += ", \"modified\": " + std::to_string(stamp->second.modified);
        out += ", \"items\": [";
        for (std::size_t i = 0; i < area.items.size(); ++i) {
            out += i == 0 ? "\n      [" : ",\n      [";
            out += json_quoted(area.items[i].first) + ", " + json_quoted(area.items[i].second) + "]";
        }
        out += area.items.empty() ? "]}" : "\n    ]}";
    }
    out += first ? "  ]\n}\n" : "\n  ]\n}\n";
    return out;
}

bool Browser::Impl::restore_storage(std::string_view text)
{
    std::optional<JsonValue> const parsed = JsonValue::parse(text);
    if (!parsed || !parsed->is_object())
        return false;
    JsonValue const* const areas = parsed->get("areas");
    if (!areas || !areas->is_array())
        return false;
    for (JsonValue const& area_value : areas->as_array()) {
        if (!area_value.is_object())
            continue;
        JsonValue const* const origin = area_value.get("origin");
        JsonValue const* const items = area_value.get("items");
        if (!origin || !origin->is_string() || !items || !items->is_array())
            continue;
        std::string container;
        if (JsonValue const* const name = area_value.get("container"); name && name->is_string())
            container = name->as_string();
        bindings::StorageArea& area = *storage_area(container, origin->as_string());
        std::scoped_lock const lock(stores_mutex, bindings::storage_areas_mutex());
        if (JsonValue const* const modified = area_value.get("modified"); modified && modified->is_number())
            storage_stamps[storage_key(container, origin->as_string())] = StorageStamp { area.changes, modified->as_whole<std::int64_t>() };
        for (JsonValue const& item : items->as_array()) {
            if (!item.is_array() || item.as_array().size() != 2 || !item.as_array()[0].is_string()
                || !item.as_array()[1].is_string())
                continue;
            std::string const& key = item.as_array()[0].as_string();
            bool replaced = false;
            for (auto& [existing, value] : area.items) {
                if (existing == key) {
                    value = item.as_array()[1].as_string();
                    replaced = true;
                }
            }
            if (!replaced)
                area.items.emplace_back(key, item.as_array()[1].as_string());
        }
    }
    return true;
}

std::uint64_t Browser::Impl::storage_changes() const
{
    note_storage_times();
    std::uint64_t total = 0;
    std::scoped_lock const lock(stores_mutex, bindings::storage_areas_mutex());
    for (auto const& [key, area] : storage)
        total += area.changes;
    return total;
}

void Browser::Impl::note_storage_times() const
{
    if (engine_self)
        return;
    std::int64_t const now = unix_now();
    std::scoped_lock const lock(stores_mutex, bindings::storage_areas_mutex());
    for (auto const& [key, area] : storage) {
        StorageStamp& stamp = storage_stamps[key];
        if (stamp.seen != area.changes) {
            stamp.seen = area.changes;
            stamp.modified = now;
        }
    }
}

std::size_t Browser::Impl::clear_site_storage(std::int64_t since)
{
    if (engine_self) {
        // The stores are the shell's, under their lock; the tabs'
        // sessionStorage it reaches through its pages.
        std::size_t const cleared = engine_self->shell->clear_shared_storage(since);
        ask_shell(asks::Plain { asks::Plain::What::ClearSessionStorage });
        return cleared;
    }
    std::size_t const cleared = clear_shared_storage(since);
    clear_session_storage();
    return cleared;
}

std::size_t Browser::Impl::clear_shared_storage(std::int64_t since, std::string_view only_origin, bool private_only,
    std::string_view only_container, bool areas, bool databases)
{
    note_storage_times();
    // The names a site knows the reader's cameras by are data of its own.
    if (areas && !private_only && only_container.empty())
        site_rules->forget_capture_secrets(since, only_origin);
    std::set<std::string> cleared;
    std::int64_t const now = unix_now();
    // Whether a store's key — its container, a line break, its origin —
    // is one of the site's; and a folder of the storage directory.
    auto const of_site = [only_origin, private_only, only_container](std::string const& key) {
        std::size_t const newline = key.find('\n');
        if (!only_container.empty())
            return newline != std::string::npos && std::string_view(key).substr(0, newline) == only_container;
        if (only_origin.empty())
            return true;
        return newline != std::string::npos && is_place_of(std::string_view(key).substr(newline + 1), only_origin)
            && is_private(std::string_view(key).substr(0, newline)) == private_only;
    };
    std::string const container_ending = only_container.empty() ? std::string() : storage_folder_name(only_container, {});
    auto const folder_of_site = [only_origin, &container_ending](std::filesystem::path const& folder) {
        std::string const name = folder.filename().string();
        if (!container_ending.empty())
            return name.ends_with(container_ending);
        return only_origin.empty() || is_folder_of(name, only_origin);
    };
    if (areas) {
        std::scoped_lock const lock(stores_mutex, bindings::storage_areas_mutex());
        for (auto& [key, area] : storage) {
            if (area.items.empty() || !of_site(key))
                continue;
            auto const stamp = storage_stamps.find(key);
            // (An area never seen to change is one an earlier run left: old.)
            std::int64_t const modified = stamp != storage_stamps.end() ? stamp->second.modified : 0;
            if (since > 0 && modified < since)
                continue;
            area.items.clear();
            area_emptied(key, ++area.changes);
            storage_stamps[key] = StorageStamp { area.changes, now };
            cleared.insert(key);
        }
    }
    // IndexedDB, an origin at a time: one whose files have changed
    // since then, or — with no files — any. A database a page has open
    // or is working on is left to it.
    std::error_code error;
    auto const changed_since = [&](std::filesystem::path const& folder) {
        if (since <= 0)
            return true;
        auto const threshold = std::filesystem::file_time_type::clock::now() - std::chrono::seconds(std::max<std::int64_t>(0, now - since));
        std::filesystem::directory_iterator it(folder, error);
        for (std::filesystem::directory_iterator const end; !error && it != end; it.increment(error)) {
            std::error_code read;
            if (it->path().extension() == ".db" && std::filesystem::last_write_time(it->path(), read) >= threshold && !read)
                return true;
        }
        return false;
    };
    std::set<std::filesystem::path> loaded;
    if (databases) {
        std::lock_guard<std::mutex> const lock(stores_mutex);
        for (auto& [key, kept] : indexed_db) {
            if (!kept)
                continue;
            if (!kept->directory().empty())
                loaded.insert(kept->directory());
            if (!of_site(key))
                continue;
            if (!kept->directory().empty() && !changed_since(kept->directory()))
                continue;
            std::lock_guard<std::mutex> const inside(kept->mutex());
            bool any = false;
            for (auto const& [name, version] : kept->databases()) {
                idb::Storage::Database& database = kept->database(name);
                if (!database.exists || !database.connections.empty() || !database.transactions.empty() || !database.queue.empty())
                    continue;
                kept->erase(database);
                any = true;
            }
            if (any)
                cleared.insert(key);
        }
    }
    if (databases) {
        // The files the sites' scripts keep: those of the origins this run
        // has asked about, then the folders of the others.
        auto const files_since = [&](std::filesystem::path const& folder) {
            if (since <= 0)
                return true;
            auto const threshold = std::filesystem::file_time_type::clock::now() - std::chrono::seconds(std::max<std::int64_t>(0, now - since));
            std::error_code walking;
            std::filesystem::recursive_directory_iterator it(folder, walking);
            for (std::filesystem::recursive_directory_iterator const end; !walking && it != end; it.increment(walking)) {
                std::error_code read;
                if (std::filesystem::last_write_time(it->path(), read) >= threshold && !read)
                    return true;
            }
            return false;
        };
        std::set<std::filesystem::path> asked;
        {
            std::lock_guard<std::mutex> const lock(stores_mutex);
            for (auto const& [key, kept] : file_storages) {
                asked.insert(kept->directory());
                if (!of_site(key) || (!kept->directory().empty() && !files_since(kept->directory())))
                    continue;
                bool const any = !kept->list({})->empty();
                kept->clear();
                if (any)
                    cleared.insert(key);
            }
        }
        if (!storage_directory.empty() && !(private_only && !only_origin.empty())) {
            std::error_code listing;
            std::filesystem::directory_iterator it(storage_directory, listing);
            for (std::filesystem::directory_iterator const end; !listing && it != end; it.increment(listing)) {
                std::filesystem::path const folder = it->path() / "files";
                std::error_code removing;
                if (!asked.contains(folder) && folder_of_site(it->path()) && std::filesystem::is_directory(folder, removing) && files_since(folder)
                    && std::filesystem::remove_all(folder, removing) > 0 && !removing)
                    cleared.insert("\n" + it->path().filename().string());
            }
        }
    }
    if (databases && !storage_directory.empty() && !(private_only && !only_origin.empty())) {
        // The origins no page has asked about in this run: their files.
        // (The private tabs' sites have none.)
        std::filesystem::directory_iterator it(storage_directory, error);
        for (std::filesystem::directory_iterator const end; !error && it != end; it.increment(error)) {
            std::filesystem::path const folder = it->path() / "indexeddb";
            std::error_code probe;
            if (loaded.contains(folder) || !folder_of_site(it->path()) || !std::filesystem::is_directory(folder, probe)
                || !changed_since(folder))
                continue;
            bool any = false;
            std::filesystem::directory_iterator files(folder, probe);
            for (std::filesystem::directory_iterator const files_end; !probe && files != files_end; files.increment(probe)) {
                std::error_code removing;
                if (files->path().extension() == ".db" && std::filesystem::remove(files->path(), removing))
                    any = true;
            }
            if (any)
                cleared.insert("\n" + it->path().filename().string());
        }
    }
    return cleared.size();
}

Browser::Impl::SiteStorage Browser::Impl::site_storage(std::string_view origin, bool private_view)
{
    if (engine_self)
        return engine_self->shell->site_storage(origin, private_view);
    SiteStorage found;
    std::set<std::filesystem::path> counted;
    {
        std::scoped_lock const lock(stores_mutex, bindings::storage_areas_mutex());
        for (auto const& [key, area] : storage) {
            std::size_t const newline = key.find('\n');
            if (newline == std::string::npos || !is_place_of(std::string_view(key).substr(newline + 1), origin)
                || is_private(std::string_view(key).substr(0, newline)) != private_view)
                continue;
            found.local_items += area.items.size();
            for (auto const& [name, value] : area.items)
                found.local_bytes += name.size() + value.size();
        }
    }
    std::error_code error;
    if (!storage_directory.empty() && !private_view) {
        std::filesystem::directory_iterator it(storage_directory, error);
        for (std::filesystem::directory_iterator const end; !error && it != end; it.increment(error)) {
            std::string const name = it->path().filename().string();
            if (!is_folder_of(name, origin))
                continue;
            std::error_code probe;
            std::uint64_t own = 0;
            std::filesystem::recursive_directory_iterator own_files(it->path() / "files", probe);
            for (std::filesystem::recursive_directory_iterator const own_end; !probe && own_files != own_end; own_files.increment(probe)) {
                std::error_code sizing;
                std::uintmax_t const size = own_files->is_regular_file(sizing) ? own_files->file_size(sizing) : 0;
                own += sizing ? 0 : size;
            }
            if (own > 0) {
                ++found.databases;
                found.database_bytes += own;
            }
            probe.clear();
            std::filesystem::directory_iterator files(it->path() / "indexeddb", probe);
            for (std::filesystem::directory_iterator const files_end; !probe && files != files_end; files.increment(probe)) {
                if (files->path().extension() != ".db")
                    continue;
                std::error_code sizing;
                std::uintmax_t const size = std::filesystem::file_size(files->path(), sizing);
                ++found.databases;
                found.database_bytes += sizing ? 0 : size;
            }
        }
    } else {
        std::lock_guard<std::mutex> const lock(stores_mutex);
        for (auto const& [key, kept] : indexed_db) {
            std::size_t const newline = key.find('\n');
            if (!kept || newline == std::string::npos || !is_place_of(std::string_view(key).substr(newline + 1), origin)
                || is_private(std::string_view(key).substr(0, newline)) != private_view)
                continue;
            std::lock_guard<std::mutex> const inside(kept->mutex());
            found.databases += kept->databases().size();
        }
    }
    return found;
}

std::vector<std::string> Browser::Impl::storing_origins()
{
    if (engine_self)
        return engine_self->shell->storing_origins();
    std::set<std::string> origins;
    {
        std::scoped_lock const lock(stores_mutex, bindings::storage_areas_mutex());
        // (What the private tabs' sites store is no part of the list.)
        for (auto const& [key, area] : storage) {
            std::size_t const newline = key.find('\n');
            if (!area.items.empty() && newline != std::string::npos && !is_private(std::string_view(key).substr(0, newline)))
                origins.insert(key.substr(newline + 1, key.find('^', newline) - newline - 1));
        }
        for (auto const& [key, kept] : indexed_db) {
            std::size_t const newline = key.find('\n');
            if (kept && newline != std::string::npos && !is_private(std::string_view(key).substr(0, newline)))
                origins.insert(key.substr(newline + 1, key.find('^', newline) - newline - 1));
        }
    }
    return std::vector<std::string>(origins.begin(), origins.end());
}

void Browser::Impl::clear_session_storage()
{
    if (pages_in_engines) {
        for (Tab& tab : tabs)
            tab.session_kept.clear();
        tell_pages(news::ClearSessionStorage {});
        return;
    }
    std::lock_guard<std::mutex> const lock(bindings::storage_areas_mutex());
    for (Tab& tab : tabs) {
        for (auto& [origin, area] : *tab.session_storage) {
            if (area.items.empty())
                continue;
            area.items.clear();
            ++area.changes;
        }
    }
}

std::string Browser::Impl::json_quoted(std::string_view text)
{
    std::string out = "\"";
    for (char const ch : text) {
        auto const c = static_cast<unsigned char>(ch);
        if (c == '"')
            out += "\\\"";
        else if (c == '\\')
            out += "\\\\";
        else if (c == '\n')
            out += "\\n";
        else if (c == '\r')
            out += "\\r";
        else if (c == '\t')
            out += "\\t";
        else if (c < 0x20) {
            char buffer[8];
            std::snprintf(buffer, sizeof buffer, "\\u%04x", static_cast<unsigned>(c));
            out += buffer;
        } else {
            out += ch;
        }
    }
    out += '"';
    return out;
}

std::string Browser::Impl::session_json() const
{
    // A private tab is no part of a session: the tabs written are the
    // others, and the one in front is counted among them.
    std::vector<std::size_t> kept;
    std::size_t front = 0;
    for (std::size_t t = 0; t < tabs.size(); ++t) {
        if (is_private(tabs[t].container))
            continue;
        if (t <= active)
            front = kept.size();
        kept.push_back(t);
    }
    std::string out = "{\n  \"version\": 1,\n  \"active\": " + std::to_string(front) + ",\n  \"tabs\": [\n";
    // A tab as the session writes one: where it is in its history, its
    // container, `more` of its own, and every entry of the history.
    auto const write_tab = [&out](std::size_t index, std::string const& container, std::string const& more,
                               std::vector<HistoryEntry> const& history, bool last) {
        out += "    {\"index\": " + std::to_string(index) + ", \"container\": " + json_quoted(container) + more
            + ", \"entries\": [\n";
        for (std::size_t e = 0; e < history.size(); ++e) {
            HistoryEntry const& entry = history[e];
            out += "      {\"url\": " + json_quoted(entry.url.serialize()) + ", \"final_url\": "
                + json_quoted(entry.final_url.serialize()) + ", \"title\": " + json_quoted(entry.title)
                + ", \"scroll\": " + std::to_string(entry.scroll_y) + "}";
            out += e + 1 < history.size() ? ",\n" : "\n";
        }
        out += "    ]}";
        out += last ? "\n" : ",\n";
    };
    std::string const pinned_member = ", \"pinned\": true"; // written for a pinned tab, and only for one
    for (std::size_t k = 0; k < kept.size(); ++k) {
        Tab const& tab = tabs[kept[k]];
        write_tab(tab.index, tab.container, tab.pinned ? pinned_member : std::string(), tab.history, k + 1 == kept.size());
    }
    out += "  ]";
    // The tabs closed last, the newest last, each with where it stood:
    // Ctrl+Shift+T brings them back after a restart as before it.
    if (!closed_tabs.empty()) {
        out += ",\n  \"closed\": [\n";
        for (std::size_t t = 0; t < closed_tabs.size(); ++t) {
            ClosedTab const& closed = closed_tabs[t];
            write_tab(closed.index, closed.container,
                ", \"position\": " + std::to_string(closed.position) + (closed.pinned ? pinned_member : std::string()),
                closed.history, t + 1 == closed_tabs.size());
        }
        out += "  ]";
    }
    out += "\n}\n";
    return out;
}

std::vector<Browser::Impl::Tab> Browser::Impl::tabs_of_session(JsonValue const& session, std::string_view list,
    std::vector<std::size_t>* positions)
{
    std::vector<Tab> restored;
    JsonValue const* const tabs_value = session.get(list);
    if (!tabs_value || !tabs_value->is_array())
        return restored;
    for (JsonValue const& tab_value : tabs_value->as_array()) {
        JsonValue const* const entries = tab_value.is_object() ? tab_value.get("entries") : nullptr;
        if (!entries || !entries->is_array())
            continue;
        Tab tab;
        for (JsonValue const& entry_value : entries->as_array()) {
            JsonValue const* const url_value = entry_value.is_object() ? entry_value.get("url") : nullptr;
            if (!url_value || !url_value->is_string())
                continue;
            std::optional<net::Url> const url = net::parse_url(url_value->as_string());
            if (!url)
                continue;
            HistoryEntry entry = is_about_blank(*url) ? blank_entry() : HistoryEntry {};
            entry.url = *url;
            entry.final_url = *url;
            entry.unloaded = !is_about_blank(*url);
            if (JsonValue const* const final = entry_value.get("final_url"); final && final->is_string()) {
                if (std::optional<net::Url> const parsed = net::parse_url(final->as_string()))
                    entry.final_url = *parsed;
            }
            if (JsonValue const* const title = entry_value.get("title"); title && title->is_string())
                entry.title = title->as_string();
            if (JsonValue const* const scroll = entry_value.get("scroll"); scroll && scroll->is_number())
                entry.scroll_y = std::clamp(scroll->as_whole<int>(), 0, 1'000'000'000);
            tab.history.push_back(std::move(entry));
        }
        if (tab.history.empty())
            continue;
        tab.index = tab.history.size() - 1;
        if (JsonValue const* const index = tab_value.get("index"); index && index->is_number() && index->as_number() >= 0)
            tab.index = std::min(index->as_whole<std::size_t>(), tab.history.size() - 1);
        if (JsonValue const* const container = tab_value.get("container"); container && container->is_string())
            tab.container = container->as_string();
        if (JsonValue const* const pinned = tab_value.get("pinned"); pinned && pinned->is_bool())
            tab.pinned = pinned->as_bool();
        tab.scroll_y = tab.history[tab.index].scroll_y;
        restored.push_back(std::move(tab));
        if (positions) {
            JsonValue const* const position = tab_value.get("position");
            positions->push_back(position && position->is_number() && position->as_number() >= 0
                    ? std::min(position->as_whole<std::size_t>(), std::size_t { 1'000'000 })
                    : 0);
        }
    }
    return restored;
}

bool Browser::Impl::restore_session(std::string_view text)
{
    std::optional<JsonValue> const session = JsonValue::parse(text);
    if (!session || !session->is_object())
        return false;
    std::vector<Tab> restored = tabs_of_session(*session);
    if (restored.empty())
        return false;
    // The old tabs go, their loads with them; the find bar and the
    // hints belonged to pages that are gone.
    pending.clear();
    blur_address();
    find_open = false;
    find_focus = false;
    hints_active = false;
    hints.clear();
    menus.clear();
    open_picker.reset();
    field_problem.reset();
    slider_drag.reset();
    spin_hold.reset();
    select_list = nullptr;
    main_menu_open = false;
    site_menu_open = false;
    for (Tab& tab : tabs)
        retire(tab); // the engines of the tabs that go
    tabs = std::move(restored);
    active = 0;
    opened_beside = 0;
    if (JsonValue const* const active_value = session->get("active"); active_value && active_value->is_number() && active_value->as_number() >= 0)
        active = std::min(active_value->as_whole<std::size_t>(), tabs.size() - 1);
    // The pinned tabs are the strip's first, whatever order a file says:
    // each one found after a tab that is not pinned moves up to the row.
    // (Nothing is drawn or loading yet: the tabs move, and the one in
    // front is followed; there is nothing else to tell.)
    std::size_t row = 0;
    for (std::size_t i = 0; i < tabs.size(); ++i) {
        if (!tabs[i].pinned)
            continue;
        if (i != row) {
            std::rotate(tabs.begin() + static_cast<std::ptrdiff_t>(row), tabs.begin() + static_cast<std::ptrdiff_t>(i),
                tabs.begin() + static_cast<std::ptrdiff_t>(i) + 1);
            if (active == i)
                active = row;
            else if (active >= row && active < i)
                ++active;
        }
        ++row;
    }
    // The tabs closed last come over too, the newest of them kept when
    // the file lists more than are kept.
    closed_tabs.clear();
    std::vector<std::size_t> positions;
    std::vector<Tab> closed = tabs_of_session(*session, "closed", &positions);
    std::size_t const from = closed.size() > closed_tabs_kept ? closed.size() - closed_tabs_kept : 0;
    for (std::size_t i = from; i < closed.size(); ++i)
        closed_tabs.push_back(ClosedTab { std::move(closed[i].history), closed[i].index,
            std::move(closed[i].container), positions[i], nullptr, {}, closed[i].pinned });
    // The active tab shows at once — its title until its page arrives —
    // and its page is queued like a navigation; the others wait to be
    // shown.
    render(tabs[active]);
    ensure_loaded(active);
    sync_address();
    refresh_hover();
    dirty.mark();
    return true;
}

}
