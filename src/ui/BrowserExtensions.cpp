#include "ui/BrowserImpl.h"

#include "core/Jpeg.h"
#include "core/Timeline.h"

namespace sashfold::ui {

namespace {

// A call of the API and its answer, as the timeline has them. One answered
// later is answered by the reply of that number, which its caller hears.
void note_call(ext::Store const& store, std::uint64_t caller, std::string_view method, std::string_view arguments, ext::ApiAnswer const& answer)
{
    if (!timeline_on())
        return;
    std::optional<ext::Context> const context = store.bus().context(caller);
    timeline(context ? ext::timeline_name(*context) : "#" + std::to_string(caller),
        "call " + std::string(method) + " " + timeline_text(arguments) + " -> "
            + (!answer.error.empty()       ? "ERROR " + answer.error
                    : answer.pending != 0 ? "answered later, as " + std::to_string(answer.pending)
                                          : timeline_text(answer.json)));
}

std::string timeline_place(std::uint64_t tab, std::uint64_t frame, std::string_view document)
{
    return "tab " + std::to_string(tab) + " frame " + std::to_string(frame) + " doc " + std::string(document.substr(0, 8));
}

}

std::span<Browser::Impl::IdentityColor const> Browser::Impl::identity_colors()
{
    static constexpr IdentityColor colors[] = {
        { "blue", Color::rgb(0x37, 0xad, 0xff) },
        { "turquoise", Color::rgb(0x00, 0xc7, 0x9a) },
        { "green", Color::rgb(0x51, 0xcd, 0x00) },
        { "yellow", Color::rgb(0xff, 0xcb, 0x00) },
        { "orange", Color::rgb(0xff, 0x9f, 0x00) },
        { "red", Color::rgb(0xff, 0x61, 0x3d) },
        { "pink", Color::rgb(0xff, 0x4b, 0xda) },
        { "purple", Color::rgb(0xaf, 0x51, 0xf5) },
        { "toolbar", Color::rgb(0x7c, 0x7c, 0x7d) },
    };
    return colors;
}

std::string_view Browser::Impl::identity_color_name(Color const color)
{
    std::string_view best;
    int least = 0;
    for (IdentityColor const& one : identity_colors()) {
        int const r = int(one.color.r) - int(color.r);
        int const g = int(one.color.g) - int(color.g);
        int const b = int(one.color.b) - int(color.b);
        int const distance = r * r + g * g + b * b;
        if (best.empty() || distance < least) {
            best = one.name;
            least = distance;
        }
    }
    return best;
}

std::string Browser::Impl::identity_json(Browser::Container const& container)
{
    char code[8];
    std::snprintf(code, sizeof code, "#%02x%02x%02x", static_cast<unsigned>(container.color.r), static_cast<unsigned>(container.color.g),
        static_cast<unsigned>(container.color.b));
    std::string const icon = container.icon.empty() ? std::string("fingerprint") : container.icon;
    return "{\"name\":" + ext::json_quoted(container.shown()) + ",\"icon\":\"" + icon + "\",\"iconUrl\":\"resource://usercontext-content/"
        + icon + ".svg\",\"color\":\"" + std::string(identity_color_name(container.color)) + "\",\"colorCode\":\"" + code
        + "\",\"cookieStoreId\":\"" + ext::cookie_store_id(true, { false, container.id }) + "\"}";
}

void Browser::Impl::tell_extensions_of_containers(std::vector<Browser::Container> const& before)
{
    if (extensions->bus().empty())
        return;
    std::vector<std::string> events;
    auto const event = [&events](std::string_view name, Browser::Container const& container) {
        events.push_back("{\"type\":\"event\",\"name\":\"contextualIdentities." + std::string(name) + "\",\"args\":[{\"contextualIdentity\":"
            + identity_json(container) + "}]}");
    };
    auto const in = [](std::vector<Browser::Container> const& list, std::uint32_t id) -> Browser::Container const* {
        for (Browser::Container const& one : list) {
            if (one.id == id)
                return &one;
        }
        return nullptr;
    };
    for (Browser::Container const& was : before) {
        if (!in(containers, was.id))
            event("onRemoved", was);
    }
    for (Browser::Container const& now : containers) {
        Browser::Container const* const was = in(before, now.id);
        if (!was)
            event("onCreated", now);
        else if (identity_json(*was) != identity_json(now))
            event("onUpdated", now);
    }
    if (events.empty())
        return;
    auto const hears = [](ext::Context const& context) { return context.kind != ext::ContextKind::Content; };
    for (ext::Installed const& installed : extensions->list()) {
        if (!installed.enabled || installed.flavor != ext::Flavor::Firefox || extensions->bus().contexts(installed.id).empty())
            continue;
        std::shared_ptr<ext::Loaded const> const extension = extensions->open(installed.id);
        if (!extension || !extension->manifest.has_permission("contextualIdentities"))
            continue;
        for (std::string const& one : events)
            extensions->bus().post_all(installed.id, one, hears);
    }
}

ext::ApiAnswer Browser::Impl::identities_call(ext::Loaded const& extension, std::string const& method, JsonValue const& args)
{
    ext::ApiAnswer answer;
    auto const failed = [&answer](std::string words) {
        answer.error = std::move(words);
        return answer;
    };
    if (extension.entry.flavor != ext::Flavor::Firefox || !extension.manifest.has_permission("contextualIdentities"))
        return failed("The extension's manifest does not ask for contextualIdentities.");
    auto const text = [](JsonValue const* in, std::string_view key) -> std::optional<std::string> {
        JsonValue const* const value = in ? in->get(key) : nullptr;
        return value && value->is_string() ? std::optional<std::string>(value->as_string()) : std::nullopt;
    };
    JsonValue const* const details = args.get("details");
    // What the details say of a color and an icon, each one of Firefox's names.
    std::optional<std::string> const color_name = text(details, "color");
    std::optional<std::string> const icon = text(details, "icon");
    std::optional<Color> color;
    if (color_name) {
        for (IdentityColor const& one : identity_colors()) {
            if (one.name == *color_name)
                color = one.color;
        }
        if (!color)
            return failed("Invalid color name " + *color_name + " for container");
    }
    if (icon && std::ranges::find(Browser::container_icons(), std::string_view(*icon)) == Browser::container_icons().end())
        return failed("Invalid icon " + *icon + " for container");
    // The container a call names by its cookie store.
    std::string const named = text(&args, "id").value_or(std::string());
    auto const place = [&]() -> std::optional<std::size_t> {
        std::optional<ext::CookieStoreRef> const store = ext::parse_cookie_store_id(named);
        if (!store || store->private_tabs || store->container == 0)
            return std::nullopt;
        for (std::size_t i = 0; i < containers.size(); ++i) {
            if (containers[i].id == store->container)
                return i;
        }
        return std::nullopt;
    };
    if (method == "contextualIdentities.query") {
        std::optional<std::string> const called = text(details, "name");
        answer.json = "[";
        for (Browser::Container const& container : containers) {
            if (called && container.shown() != *called)
                continue;
            answer.json += (answer.json.size() > 1 ? "," : "") + identity_json(container);
        }
        answer.json += "]";
        return answer;
    }
    if (method == "contextualIdentities.create") {
        std::optional<std::string> const called = text(details, "name");
        if (!called || !color || !icon)
            return failed("A container is made with a name, a color and an icon.");
        std::vector<Browser::Container> now = containers;
        Browser::Container added;
        added.name = fresh_container_name(now, *called);
        added.color = *color;
        added.icon = *icon;
        if (added.name != *called)
            added.title = *called;
        // (Numbered here, so that the answer can name it.)
        added.id = containers_next++;
        std::uint32_t const id = added.id;
        now.push_back(std::move(added));
        containers_set(std::move(now));
        if (Browser::Container const* const made = container_numbered(id))
            answer.json = identity_json(*made);
        return answer;
    }
    if (method == "contextualIdentities.move") {
        // The containers named, in the order given, put at a place among the rest.
        JsonValue const* const ids = args.get("ids");
        JsonValue const* const position = args.get("position");
        std::vector<std::uint32_t> moving;
        for (JsonValue const& one : ids && ids->is_array() ? ids->as_array() : std::vector<JsonValue>()) {
            std::optional<ext::CookieStoreRef> const store = one.is_string() ? ext::parse_cookie_store_id(one.as_string()) : std::nullopt;
            if (!store || store->container == 0 || !container_numbered(store->container))
                return failed("Invalid contextual identity: " + (one.is_string() ? one.as_string() : std::string()));
            if (std::find(moving.begin(), moving.end(), store->container) != moving.end())
                return failed("Duplicate contextual identity: " + one.as_string());
            moving.push_back(store->container);
        }
        double const to = position && position->is_number() ? position->as_number() : -2;
        std::size_t const rest = containers.size() - moving.size();
        if (to < -1 || to > static_cast<double>(rest) || moving.empty())
            return failed("Invalid position " + std::to_string(static_cast<long long>(to)) + " for moving the contextual identities");
        std::vector<Browser::Container> now;
        std::vector<Browser::Container> moved;
        for (std::uint32_t const id : moving)
            moved.push_back(*container_numbered(id));
        for (Browser::Container const& one : containers) {
            if (std::find(moving.begin(), moving.end(), one.id) == moving.end())
                now.push_back(one);
        }
        std::size_t const at = to < 0 ? now.size() : static_cast<std::size_t>(to);
        now.insert(now.begin() + static_cast<std::ptrdiff_t>(at), moved.begin(), moved.end());
        containers_set(std::move(now));
        return answer;
    }
    std::optional<std::size_t> const at = place();
    if (!at)
        return failed("Invalid contextual identity: " + named);
    if (method == "contextualIdentities.get") {
        answer.json = identity_json(containers[*at]);
        return answer;
    }
    if (method == "contextualIdentities.update") {
        std::vector<Browser::Container> now = containers;
        Browser::Container& changed = now[*at];
        if (std::optional<std::string> const called = text(details, "name"))
            changed.title = *called == changed.name ? std::string() : *called;
        if (color)
            changed.color = *color;
        if (icon)
            changed.icon = *icon;
        std::uint32_t const id = changed.id;
        containers_set(std::move(now));
        if (Browser::Container const* const made = container_numbered(id))
            answer.json = identity_json(*made);
        return answer;
    }
    if (method == "contextualIdentities.remove") {
        answer.json = identity_json(containers[*at]);
        std::vector<Browser::Container> now = containers;
        std::string const gone = now[*at].name;
        now.erase(now.begin() + static_cast<std::ptrdiff_t>(*at));
        containers_set(std::move(now), gone);
        return answer;
    }
    return failed(method + " is not supported yet.");
}

std::string Browser::Impl::proxy_level_for(std::string_view extension) const
{
    if (proxy_override)
        return "not_controllable"; // the browser was started with its own
    std::optional<ProxyControl> const control = proxy_control();
    if (!control)
        return "controllable_by_this_extension";
    return control->entry.id == extension ? "controlled_by_this_extension" : "controlled_by_other_extensions";
}

std::string Browser::Impl::proxy_rule_json(net::ProxyServer const& server)
{
    std::string_view const scheme = server.kind == net::ProxyServer::Kind::Https ? "https"
        : server.kind == net::ProxyServer::Kind::Socks4 ? "socks4" : server.kind == net::ProxyServer::Kind::Socks5 ? "socks5" : "http";
    return "{\"scheme\":\"" + std::string(scheme) + "\",\"host\":" + ext::json_quoted(server.host) + ",\"port\":" + std::to_string(server.port) + "}";
}

std::string Browser::Impl::proxy_value_for(bool firefox) const
{
    std::optional<ProxyControl> const control = proxy_override ? std::nullopt : proxy_control();
    if (control && (control->entry.flavor == ext::Flavor::Firefox) == firefox)
        return control->entry.proxy;
    bool system = false;
    net::ProxyConfig config;
    if (proxy_override) {
        config = *proxy_override;
    } else if (control) {
        system = control->proxy.system;
        config = control->proxy.config;
    } else {
        system = settings().proxy == Settings::Proxy::System;
        config = proxy_config_of(settings(), system_proxy);
    }
    auto const place_of = [](std::optional<net::ProxyServer> const& server) {
        return server ? ext::json_quoted(server->key()) : std::string("\"\"");
    };
    std::string bypass;
    for (std::string const& rule : config.bypass)
        bypass += (bypass.empty() ? "" : ",") + rule;
    if (firefox) {
        if (system)
            return "{\"proxyType\":\"system\"}";
        if (config.mode == net::ProxyConfig::Mode::Script)
            return "{\"proxyType\":\"autoConfig\",\"autoConfigUrl\":" + ext::json_quoted(config.script_url) + "}";
        if (config.mode == net::ProxyConfig::Mode::Manual) {
            return "{\"proxyType\":\"manual\",\"http\":" + place_of(config.http) + ",\"ssl\":" + place_of(config.https) + ",\"socks\":"
                + place_of(config.fallback) + ",\"passthrough\":" + ext::json_quoted(bypass) + "}";
        }
        return "{\"proxyType\":\"none\"}";
    }
    if (system)
        return "{\"mode\":\"system\"}";
    if (config.mode == net::ProxyConfig::Mode::Script) {
        return "{\"mode\":\"pac_script\",\"pacScript\":{"
            + (config.script.empty() ? "\"url\":" + ext::json_quoted(config.script_url) : "\"data\":" + ext::json_quoted(config.script)) + "}}";
    }
    if (config.mode == net::ProxyConfig::Mode::Manual) {
        std::string rules;
        auto const add = [&rules](std::string_view name, std::optional<net::ProxyServer> const& server) {
            if (server)
                rules += (rules.empty() ? "" : ",") + ("\"" + std::string(name) + "\":") + proxy_rule_json(*server);
        };
        add("proxyForHttp", config.http);
        add("proxyForHttps", config.https);
        add("fallbackProxy", config.fallback);
        std::string list;
        for (std::string const& rule : config.bypass)
            list += (list.empty() ? "" : ",") + ext::json_quoted(rule);
        return "{\"mode\":\"fixed_servers\",\"rules\":{" + rules + (rules.empty() ? "" : ",") + "\"bypassList\":[" + list + "]}}";
    }
    return "{\"mode\":\"direct\"}";
}

void Browser::Impl::proxy_control_changed()
{
    if (engine_self)
        return;
    std::optional<ProxyControl> const control = proxy_control();
    std::string now = control ? control->entry.id + "\n" + control->entry.proxy : std::string();
    use_proxy();
    if (now == proxy_control_seen)
        return;
    proxy_control_seen = std::move(now);
    if (extensions->bus().empty())
        return;
    auto const hears = [](ext::Context const& context) { return context.kind != ext::ContextKind::Content; };
    for (ext::Installed const& installed : extensions->list()) {
        if (!installed.enabled || extensions->bus().contexts(installed.id).empty())
            continue;
        std::shared_ptr<ext::Loaded const> const extension = extensions->open(installed.id);
        if (!extension || !extension->manifest.has_permission("proxy"))
            continue;
        extensions->bus().post_all(installed.id,
            "{\"type\":\"event\",\"name\":\"proxy.settings.onChange\",\"args\":[{\"value\":"
                + proxy_value_for(installed.flavor == ext::Flavor::Firefox) + ",\"levelOfControl\":\"" + proxy_level_for(installed.id) + "\"}]}",
            hears);
    }
}

ext::ApiAnswer Browser::Impl::proxy_call(ext::Loaded const& extension, std::string const& method, JsonValue const& args)
{
    ext::ApiAnswer answer;
    auto const failed = [&answer](std::string words) {
        answer.error = std::move(words);
        return answer;
    };
    if (!extension.manifest.has_permission("proxy"))
        return failed("The extension's manifest does not ask for proxy.");
    bool const firefox = extension.entry.flavor == ext::Flavor::Firefox;
    if (method == "proxy.settings.get") {
        answer.json = "{\"value\":" + proxy_value_for(firefox) + ",\"levelOfControl\":\"" + proxy_level_for(extension.entry.id) + "\"}";
        return answer;
    }
    if (method == "proxy.settings.set") {
        JsonValue const* const details = args.get("details");
        JsonValue const* const value = details ? details->get("value") : nullptr;
        if (!value)
            return failed("proxy.settings.set needs a value.");
        std::string why_not;
        if (!ext::extension_proxy_of(*value, firefox, why_not))
            return failed(why_not);
        // (Kept with the extension, and in force at once where it is
        // this extension's to decide.)
        extensions->set_proxy(extension.entry.id, ext::json_text(*value));
        proxy_control_changed();
        if (firefox)
            answer.json = proxy_level_for(extension.entry.id) == "controlled_by_this_extension" ? "true" : "false";
        return answer;
    }
    if (method == "proxy.settings.clear") {
        extensions->set_proxy(extension.entry.id, {});
        proxy_control_changed();
        if (firefox)
            answer.json = "true";
        return answer;
    }
    return failed(method + " is not supported yet.");
}

ext::ApiAnswer Browser::Impl::browsing_data_call(ext::Loaded const& extension, std::string const& method, JsonValue const& args)
{
    ext::ApiAnswer answer;
    auto const failed = [&answer](std::string words) {
        answer.error = std::move(words);
        return answer;
    };
    if (!extension.manifest.has_permission("browsingData"))
        return failed("The extension's manifest does not ask for browsingData.");
    bool const firefox = extension.entry.flavor == ext::Flavor::Firefox;
    if (method == "browsingData.settings") {
        // What the reader's own clearing would take now: everything it
        // can, from the beginning.
        std::string kinds;
        for (std::string_view const kind : { "cache", "cookies", "downloads", "formData", "history", "indexedDB", "localStorage",
                 "passwords", "pluginData", "serviceWorkers" })
            kinds += std::string(kinds.empty() ? "" : ",") + "\"" + std::string(kind) + "\":true";
        std::string taken = kinds;
        for (std::string_view const kind : { "downloads", "formData", "passwords", "pluginData", "serviceWorkers" }) {
            std::string const on = "\"" + std::string(kind) + "\":true";
            taken.replace(taken.find(on), on.size(), "\"" + std::string(kind) + "\":false");
        }
        answer.json = "{\"options\":{\"since\":0},\"dataToRemove\":{" + taken + "},\"dataRemovalPermitted\":{" + kinds + "}}";
        return answer;
    }
    if (method != "browsingData.remove")
        return failed(method + " is not supported yet.");
    JsonValue const* const options = args.get("options");
    JsonValue const* const kinds = args.get("kinds");
    auto const wanted = [kinds](std::string_view kind) {
        JsonValue const* const value = kinds ? kinds->get(kind) : nullptr;
        return value && value->is_bool() && value->as_bool();
    };
    std::int64_t since = 0;
    if (JsonValue const* const from = options ? options->get("since") : nullptr; from && from->is_number() && from->as_number() > 0)
        since = from->as_whole<std::int64_t>() / 1000;
    // Within these hosts alone (Firefox's `hostnames`, and the hosts of
    // Chrome's `origins`), in this cookie store alone.
    std::vector<std::string> hosts;
    bool by_host = false;
    for (std::string_view const key : { "hostnames", "origins" }) {
        JsonValue const* const list = options ? options->get(key) : nullptr;
        if (!list || !list->is_array())
            continue;
        by_host = true;
        for (JsonValue const& one : list->as_array()) {
            if (!one.is_string())
                continue;
            std::optional<net::Url> const origin = key == "origins" ? net::parse_url(one.as_string()) : std::nullopt;
            hosts.push_back(origin ? origin->host : one.as_string());
        }
    }
    if (options && options->get("excludeOrigins"))
        return failed("browsingData.remove with excludeOrigins is not supported yet.");
    std::optional<std::string> only_container; // the name it is filed under
    bool private_store = false;
    if (JsonValue const* const named = options ? options->get("cookieStoreId") : nullptr; named && named->is_string()) {
        std::optional<ext::CookieStoreRef> const store = ext::parse_cookie_store_id(named->as_string());
        Browser::Container const* const in = store && store->container != 0 ? container_numbered(store->container) : nullptr;
        if (!store || (store->container != 0 && !in))
            return failed("Invalid cookie store id: \"" + named->as_string() + "\"" + (firefox ? "" : "."));
        private_store = store->private_tabs;
        only_container = private_store ? std::string(private_container_name) : in ? in->name : std::string();
    }
    if (private_store && !extension.entry.works_in(true))
        return failed("The extension is not allowed into private tabs.");

    if (wanted("history") && history_store)
        history_store->clear(since, std::numeric_limits<std::int64_t>::max());
    if (wanted("cache"))
        loader.clear_data(since, false, true);
    if (wanted("cookies")) {
        if (!by_host && !only_container) {
            loader.clear_data(since, true, false);
        } else {
            std::vector<std::string> stores;
            if (only_container)
                stores.push_back(*only_container);
            else
                stores = loader.cookie_containers();
            for (std::string const& store : stores) {
                if (is_private(store) && !private_store)
                    continue;
                net::CookieJar* const jar = extensions->cookie_jar(is_private(store), store);
                if (!jar)
                    continue;
                jar->remove([&](net::Cookie const& cookie) {
                    if (since > 0 && cookie.stored < since)
                        return false;
                    return !by_host || std::find(hosts.begin(), hosts.end(), cookie.domain) != hosts.end();
                });
            }
        }
    }
    bool const areas = wanted("localStorage");
    bool const databases = wanted("indexedDB");
    if (areas || databases) {
        std::string_view const in = only_container && !private_store ? std::string_view(*only_container) : std::string_view();
        if (only_container && only_container->empty() && !by_host) {
            // (The reader's own store has no name to clear by: its sites' origins one by one would be
            // needed. Cleared with the rest only when no store is named.)
            return failed("browsingData.remove of stored data in the default cookie store alone is not supported yet.");
        }
        if (!by_host) {
            clear_shared_storage(since, {}, private_store, in, areas, databases);
        } else {
            for (std::string const& host : hosts) {
                for (std::string_view const scheme : { "http://", "https://" })
                    clear_shared_storage(since, std::string(scheme) + host, private_store, {}, areas, databases);
            }
        }
    }
    if (wanted("downloads") && !by_host) {
        // Off the list; the files stay where they are. One on its way is left to come.
        std::vector<std::uint64_t> gone;
        for (DownloadEntry const& entry : download_list->entries()) {
            if (!entry.unfinished() && entry.time >= since)
                gone.push_back(entry.id);
        }
        for (std::uint64_t const id : gone)
            download_manager->remove(id);
    }
    return answer;
}

std::string Browser::Impl::cookie_stores_json(ext::Installed const& installed)
{
    bool const firefox = installed.flavor == ext::Flavor::Firefox;
    std::vector<std::pair<std::string, std::string>> stores; // a store's name, and its tabs' numbers
    stores.emplace_back(ext::cookie_store_id(firefox, {}), std::string());
    for (Tab* const tab : tabs_for(installed)) {
        // (A container is a store of its own only where the browser has containers.)
        std::string const name = firefox || is_private(tab->container) ? cookie_store_of(*tab, firefox) : ext::cookie_store_id(false, {});
        auto found = std::find_if(stores.begin(), stores.end(), [&name](auto const& one) { return one.first == name; });
        if (found == stores.end())
            found = stores.insert(stores.end(), { name, std::string() });
        found->second += (found->second.empty() ? "" : ",") + std::to_string(tab_id(*tab));
    }
    std::string out = "[";
    for (auto const& [name, ids] : stores) {
        out += std::string(out.size() > 1 ? "," : "") + "{\"id\":" + ext::json_quoted(name) + ",\"tabIds\":[" + ids + "]"
            + (firefox ? std::string(",\"incognito\":") + (name == "firefox-private" ? "true" : "false") : std::string()) + "}";
    }
    return out + "]";
}

void Browser::Impl::note_front()
{
    if (engine_self || active >= tabs.size())
        return;
    Tab& tab = tabs[active];
    window_fronts[tab.window] = tab_id(tab);
    tab.last_in_front = static_cast<double>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
}

std::vector<std::uint32_t> Browser::Impl::extension_windows() const
{
    std::vector<std::uint32_t> out;
    for (Tab const& tab : tabs) {
        if (std::find(out.begin(), out.end(), tab.window) == out.end())
            out.push_back(tab.window);
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::uint64_t Browser::Impl::front_of_window(std::uint32_t window)
{
    if (active < tabs.size() && tabs[active].window == window)
        return tab_id(tabs[active]);
    auto const noted = window_fronts.find(window);
    std::uint64_t first = 0;
    for (Tab& tab : tabs) {
        if (tab.window != window)
            continue;
        if (noted != window_fronts.end() && tab_id(tab) == noted->second)
            return noted->second;
        if (first == 0)
            first = tab_id(tab);
    }
    return first;
}

std::size_t Browser::Impl::place_in_window(Tab const& tab) const
{
    std::size_t place = 0;
    for (Tab const& one : tabs) {
        if (&one == &tab)
            break;
        if (one.window == tab.window)
            ++place;
    }
    return place;
}

std::size_t Browser::Impl::strip_position(std::uint32_t window, std::optional<std::size_t> place, Tab const* without) const
{
    std::size_t counted = 0;
    std::size_t position = 0;
    std::optional<std::size_t> after;
    for (Tab const& tab : tabs) {
        if (&tab == without)
            continue;
        if (tab.window == window) {
            if (place && counted == *place)
                return position;
            ++counted;
            after = position + 1;
        }
        ++position;
    }
    return after.value_or(position);
}

void Browser::Impl::take_tab_to(std::uint64_t id, std::uint32_t window, std::optional<std::size_t> place)
{
    std::size_t from = 0;
    while (from < tabs.size() && tabs[from].id != id)
        ++from;
    if (from == tabs.size())
        return;
    TabMoved told { id, tabs[from].window, window, place_in_window(tabs[from]), 0 };
    bool const was_front = from == active;
    std::size_t to = strip_position(window, place, &tabs[from]);
    std::size_t const pinned = pinned_count() - (tabs[from].pinned ? 1 : 0);
    to = tabs[from].pinned ? std::min(to, pinned) : std::max(to, pinned);
    quiet_moves = true;
    if (told.from_window != window && window_fronts[told.from_window] == id)
        window_fronts.erase(told.from_window);
    move_tab(from, std::min(to, tabs.size() - 1));
    quiet_moves = false;
    for (Tab& tab : tabs) {
        if (tab.id != id)
            continue;
        tab.window = window;
        told.to = place_in_window(tab);
    }
    if (was_front)
        note_front();
    if (told.from_window != window || told.from != told.to)
        tab_moves.push_back(told);
}

std::string Browser::Impl::told_address(bool chrome, net::Url const& url)
{
    if (url.scheme == "about" && chrome) {
        for (auto const& [ours, theirs] : internal_names) {
            if (url.serialize_path() == ours)
                return "chrome://" + std::string(theirs) + "/";
        }
    }
    return url.serialize();
}

bool Browser::Impl::may_know(ext::Loaded const& extension, net::Url const& url) const
{
    bool const own = ext::is_extension_scheme(url.scheme) && url.host == extension.entry.host;
    return own || extension.manifest.has_permission("tabs") || extension.manifest.has_host_access(url);
}

std::string Browser::Impl::tab_json(Tab& tab, ext::Loaded const& extension, std::optional<bool> loading)
{
    // (The reader's press of its button lets it know that page, too.)
    bool const let_on = button_grants(extension.entry, tab);
    return tab_json_as(tab, extension.entry.flavor == ext::Flavor::Chrome, extension.manifest.has_permission("cookies"), loading,
        [&](net::Url const& url) { return let_on || may_know(extension, url); });
}

std::string Browser::Impl::tab_json_as(Tab& tab, bool chrome, bool with_store, std::optional<bool> loading, std::function<bool(net::Url const&)> const& known)
{
    std::uint64_t const id = tab_id(tab);
    bool const in_front = id == front_of_window(tab.window);
    bool const busy = loading.value_or(tab_loading(tab));
    auto const flag = [](bool value) { return value ? "true" : "false"; };
    std::string out = "{\"id\":" + std::to_string(id) + ",\"index\":" + std::to_string(place_in_window(tab)) + ",\"windowId\":" + std::to_string(tab.window);
    out += std::string(",\"active\":") + flag(in_front) + ",\"highlighted\":" + flag(in_front || tab.highlighted);
    out += std::string(",\"pinned\":") + flag(tab.pinned) + ",\"incognito\":" + flag(is_private(tab.container));
    out += std::string(",\"status\":\"") + (busy ? "loading" : "complete") + "\"";
    out += std::string(",\"discarded\":false,\"audible\":false,\"mutedInfo\":{\"muted\":false},\"groupId\":-1,\"splitViewId\":-1,\"autoDiscardable\":") + flag(tab.may_discard);
    std::ostringstream seen;
    seen << std::fixed << std::setprecision(0) << tab.last_in_front;
    out += ",\"lastAccessed\":" + seen.str();
    if (chrome) {
        out += std::string(",\"selected\":") + flag(in_front) + ",\"frozen\":false";
    } else {
        out += ",\"attention\":false,\"hidden\":false,\"isArticle\":false,\"isInReaderMode\":false";
        out += ",\"sharingState\":{\"camera\":false,\"microphone\":false}";
    }
    if (tab.opener_tab != 0 && std::any_of(tabs.begin(), tabs.end(), [&](Tab const& one) { return one.id == tab.opener_tab && one.window == tab.window; }))
        out += ",\"openerTabId\":" + std::to_string(tab.opener_tab);
    if (!chrome && with_store)
        out += ",\"cookieStoreId\":" + ext::json_quoted(cookie_store_of(tab, true));
    std::optional<net::Url> const going = busy && !tab.load_address.empty() ? net::parse_url(tab.load_address) : std::nullopt;
    if (HistoryEntry const* const entry = tab.current(); entry && known(page_address(*entry))) {
        // (Before its first document is there, a tab has no address in Chrome.)
        bool const none_yet = chrome && going && tab.history.size() == 1 && is_about_blank(entry->url);
        std::string const told = told_address(chrome, page_address(*entry));
        out += ",\"url\":" + ext::json_quoted(none_yet ? std::string() : told);
        out += ",\"title\":" + ext::json_quoted(none_yet ? std::string(is_about_newtab(*going) ? "New Tab" : "") : entry->title.empty() ? told : entry->title);
        if (tab.favicon && !tab.favicon_key.empty())
            out += ",\"favIconUrl\":" + ext::json_quoted(tab.favicon_key);
    }
    if (chrome && going && known(*going))
        out += ",\"pendingUrl\":" + ext::json_quoted(told_address(chrome, *going));
    Rect const room = page_rect();
    out += ",\"width\":" + std::to_string(room.width) + ",\"height\":" + std::to_string(room.height) + "}";
    return out;
}

std::vector<Browser::Impl::Tab*> Browser::Impl::tabs_for(ext::Installed const& extension)
{
    std::vector<Tab*> out;
    for (Tab& tab : tabs) {
        if (extension_sees(extension, tab))
            out.push_back(&tab);
    }
    return out;
}

std::string Browser::Impl::window_json(ext::Loaded const& extension, std::uint32_t window, bool with_tabs)
{
    auto const made = windows_made.find(window);
    WindowMade const as = made != windows_made.end() ? made->second : WindowMade {};
    bool all_private = true;
    for (Tab const& tab : tabs)
        all_private = all_private && (tab.window != window || is_private(tab.container));
    std::string out = "{\"id\":" + std::to_string(window) + ",\"focused\":" + std::string(window_active && focused_window() == window ? "true" : "false")
        + ",\"incognito\":" + (all_private ? "true" : "false") + ",\"type\":\"" + as.type + "\",\"state\":\"" + as.state
        + "\",\"alwaysOnTop\":false,\"top\":" + std::to_string(as.top.value_or(0)) + ",\"left\":" + std::to_string(as.left.value_or(0))
        + ",\"width\":" + std::to_string(as.width.value_or(width)) + ",\"height\":" + std::to_string(as.height.value_or(height));
    if (with_tabs) {
        out += ",\"tabs\":[";
        bool first = true;
        for (Tab* const tab : tabs_for(extension.entry)) {
            if (tab->window != window)
                continue;
            out += (first ? "" : ",") + tab_json(*tab, extension);
            first = false;
        }
        out += "]";
    }
    return out + "}";
}

std::optional<net::Url> Browser::Impl::extension_destination(ext::Loaded const& extension, std::string const& text, std::string const& from, std::string& refused)
{
    bool const chrome = extension.entry.flavor == ext::Flavor::Chrome;
    std::optional<net::Url> base = chrome ? std::nullopt : net::parse_url(from);
    if (!base || !ext::is_extension_scheme(base->scheme))
        base = net::parse_url(extension.entry.base_address());
    std::optional<net::Url> url = net::parse_url(text, base ? &*base : nullptr);
    refused = chrome ? "Invalid url: \"" + text + "\"." : "Illegal URL: " + (url ? url->serialize() : text);
    if (!url)
        return std::nullopt;
    // The addresses that bring a browser down on purpose.
    static constexpr std::string_view deadly[] = { "crash", "kill", "hang", "shorthang", "badcastcrash", "crashdump", "gpucrash", "gpuhang",
        "memory-exhaust", "inducebrowsercrashforrealz", "delayeduithreadhang", "uithreadhang", "quit", "restart" };
    std::string const named = url->scheme == "about" ? url->serialize_path() : url->scheme == "chrome" && url->has_host() ? url->serialize_host() : std::string();
    if (chrome && std::find(std::begin(deadly), std::end(deadly), named) != std::end(deadly)) {
        refused = "I'm sorry. I'm afraid I can't do that.";
        return std::nullopt;
    }
    if (url->scheme == "chrome" && chrome) {
        for (auto const& [ours, theirs] : internal_names) {
            if (url->has_host() && url->serialize_host() == theirs)
                return net::parse_url("about:" + std::string(ours));
        }
    }
    if (chrome && url->scheme == "javascript")
        refused = "JavaScript URLs are not allowed in API based extension navigations. Use chrome.scripting.executeScript instead.";
    else if (chrome && url->scheme == "file")
        refused = "Cannot navigate to a file URL without local file access.";
    // (In Firefox another extension's page as well.)
    bool const own = ext::is_extension_scheme(url->scheme) && (url->host == extension.entry.host || (!chrome && url->scheme == "moz-extension"));
    if (!own && !is_about_blank(*url) && !is_about_newtab(*url) && !is_web_scheme(url->scheme) && !(chrome && url->scheme == "data"))
        return std::nullopt;
    // (What follows the page's name is for the page's own panel to say.)
    if (is_about_newtab(*url))
        url->query.reset();
    return url;
}

std::optional<net::Url> Browser::Impl::extension_destination(ext::Loaded const& extension, std::string const& text)
{
    std::string refused;
    return extension_destination(extension, text, {}, refused);
}

std::string Browser::Impl::zoom_told(Tab const& tab) const
{
    std::ostringstream out;
    // (The page is drawn at whole percents; an extension reads back what it said.)
    bool const as_said = tab.zoom_mode == 1 || (tab.zoom_mode == 0 && std::lround(tab.zoom_said * 100) == zoom_percent(tab));
    out << (as_said ? tab.zoom_said : tab.zoom_mode == 2 ? 1.0 : zoom_percent(tab) / 100.0);
    return out.str();
}

std::string Browser::Impl::zoom_settings_json(Tab const& tab) const
{
    static constexpr char const* modes[] = { "automatic", "manual", "disabled" };
    std::ostringstream out;
    out << "{\"mode\":\"" << modes[tab.zoom_mode] << "\",\"scope\":\"" << (tab.zoom_mode == 0 ? "per-origin" : "per-tab")
        << "\",\"defaultZoomFactor\":" << default_zoom / 100.0 << "}";
    return out.str();
}

std::string Browser::Impl::shape_window(WindowMade& window, JsonValue const* said)
{
    if (!said)
        return {};
    WindowMade made = window;
    if (JsonValue const* const state = said->get("state"); state && state->is_string())
        made.state = state->as_string();
    bool sized = false;
    auto const take = [&](std::string_view key, std::optional<int>& into) {
        JsonValue const* const value = said->get(key);
        if (!value || !value->is_number())
            return true;
        sized = true;
        if (std::abs(value->as_number()) > 32767)
            return false;
        into = value->as_whole<int>();
        return true;
    };
    bool const fits = take("left", made.left) && take("top", made.top) && take("width", made.width) && take("height", made.height);
    if (!fits)
        return "Invalid value for bounds. Bounds must be at least 50% within visible screen space.";
    if (sized && said->get("state") && made.state != "normal")
        return "Invalid value for state";
    window = made;
    return {};
}

ext::ApiAnswer Browser::Impl::create_for_extension(ext::Installed const& installed, ext::Loaded const& extension, ext::Context const& caller, std::uint32_t here,
    bool in_new_window, JsonValue const* props)
{
    ext::ApiAnswer answer;
    auto const failed = [&answer](std::string words) {
        answer.error = std::move(words);
        answer.json = "null";
        return answer;
    };
    auto const member = [&](std::string_view key) { return props ? props->get(key) : nullptr; };
    auto const flag = [&](std::string_view key) {
        JsonValue const* const value = member(key);
        return value && value->is_bool() ? std::optional<bool>(value->as_bool()) : std::nullopt;
    };
    auto const number = [&](std::string_view key) {
        JsonValue const* const value = member(key);
        return value && value->is_number() ? std::optional<double>(value->as_number()) : std::nullopt;
    };
    bool const chrome = installed.flavor == ext::Flavor::Chrome;
    auto const tab_numbered = [&](double id) -> Tab* {
        for (Tab& tab : tabs) {
            if (static_cast<double>(tab_id(tab)) == id && extension_sees(installed, tab))
                return &tab;
        }
        return nullptr;
    };
    auto const no_tab = [&](double id) {
        std::string const name = std::to_string(static_cast<long long>(id));
        return failed(chrome ? "No tab with id: " + name + "." : "Invalid tab ID: " + name);
    };

    std::vector<net::Url> where;
    JsonValue const* const url = member("url");
    std::string refused;
    auto const take = [&](JsonValue const& value) {
        if (!value.is_string())
            return true;
        std::optional<net::Url> to = extension_destination(extension, value.as_string(), caller.url, refused);
        if (to)
            where.push_back(std::move(*to));
        return to.has_value();
    };
    if (url && url->is_array()) {
        for (JsonValue const& one : url->as_array()) {
            if (!take(one))
                return failed(refused);
        }
    } else if (url && !take(*url)) {
        return failed(refused);
    }

    // The window: one of its own, or the one named.
    std::uint32_t window = here;
    WindowMade made;
    Tab* taken = nullptr;
    if (in_new_window) {
        if (JsonValue const* const type = member("type"); type && type->is_string())
            made.type = type->as_string() == "panel" || type->as_string() == "detached_panel" ? std::string("popup") : type->as_string();
        if (std::string const wrong = shape_window(made, props); !wrong.empty())
            return failed(wrong);
        if (std::optional<double> const id = number("tabId")) {
            taken = tab_numbered(*id);
            if (!taken)
                return no_tab(*id);
        }
        window = next_window++;
    } else if (std::optional<double> const named = number("windowId"); named && *named != -2) {
        std::vector<std::uint32_t> const there = extension_windows();
        auto const found = std::find_if(there.begin(), there.end(), [&](std::uint32_t one) { return static_cast<double>(one) == *named; });
        if (found == there.end()) {
            std::string const name = std::to_string(static_cast<long long>(*named));
            return failed(chrome ? "No window with id: " + name + "." : "Invalid window ID: " + name);
        }
        window = *found;
    }
    std::optional<std::uint64_t> opener;
    if (std::optional<double> const named = number("openerTabId")) {
        Tab* const from = tab_numbered(*named);
        if (!from)
            return no_tab(*named);
        if (from->window != window)
            return failed("Tab opener must be in the same window as the updated tab.");
        opener = from->id;
    }

    // In the caller's container, or its window's front tab's; in the
    // cookie store the call names; or among the private tabs.
    std::string container;
    for (Tab& tab : tabs) {
        if (tab_id(tab) == (caller.tab != 0 ? caller.tab : front_of_window(here)))
            container = tab.container;
    }
    if (in_new_window && flag("incognito").value_or(false)) {
        if (!installed.works_in(true) && !chrome)
            return failed("Extension does not have permission for incognito mode");
        container = std::string(private_container_name);
    }
    if (JsonValue const* const named = member("cookieStoreId"); named && named->is_string()) {
        std::string const& name = named->as_string();
        if (!extension.manifest.has_permission("cookies"))
            return failed("No permission for cookieStoreId: " + name);
        std::optional<ext::CookieStoreRef> const store = ext::parse_cookie_store_id(name);
        Browser::Container const* const in = store && store->container != 0 ? container_numbered(store->container) : nullptr;
        if (!store)
            return failed("Illegal cookieStoreId: " + name);
        if (store->container != 0 && !in)
            return failed("No cookie store exists with ID " + name);
        if (store->private_tabs && !installed.works_in(true))
            return failed("Illegal to set private cookieStoreId in a non-private window");
        container = store->private_tabs ? std::string(private_container_name) : in ? in->name : std::string();
    }

    if (in_new_window)
        windows_made[window] = made;
    if (where.empty() && !taken)
        where.push_back(*net::parse_url("about:newtab"));
    bool const to_front = in_new_window ? flag("focused").value_or(true) : flag("active").value_or(flag("selected").value_or(true));
    std::uint64_t first = 0;
    std::uint64_t const taken_id = taken ? tab_id(*taken) : 0;
    std::optional<std::size_t> place;
    if (std::optional<double> const index = number("index"); index && *index >= 0)
        place = static_cast<std::size_t>(*index);
    for (std::size_t i = 0; i < where.size(); ++i) {
        // Where it is asked for; else, for Firefox, beside the tab that
        // opened it; else at its window's end.
        Tab tab;
        tab.container = container;
        tab.window = window;
        tab.opener_tab = opener.value_or(0);
        tab.returns_to_opener = tab.opener_tab != 0;
        tab.pinned = !in_new_window && flag("pinned").value_or(false);
        tab.history.push_back(blank_entry());
        std::size_t position = strip_position(window, place);
        if (!place && opener && !chrome) {
            for (std::size_t at = 0; at < tabs.size(); ++at) {
                if (tabs[at].id == *opener)
                    position = at + 1;
            }
        }
        std::size_t const pinned = pinned_count();
        position = tab.pinned ? std::min(position, pinned) : std::max(position, pinned);
        bool const front = to_front && i == 0;
        if (front)
            blur_address();
        std::size_t const at = insert_tab(position, std::move(tab), front);
        std::uint64_t const id = tab_id(tabs[at]);
        render(tabs[at]);
        if (front) {
            sync_address();
            tell_shown();
            refresh_hover();
        }
        queue(at, where[i], Mode::Push, false, std::nullopt, false, SentBy { caller.url.empty() ? extension.entry.base_address() : caller.url });
        if (first == 0)
            first = id;
    }
    if (taken_id != 0) {
        // Beside the pages the window was made with, the tab it takes over.
        take_tab_to(taken_id, window, std::nullopt);
        if (first == 0) {
            first = taken_id;
            if (Tab const* const tab = tab_numbered(static_cast<double>(first)); tab && to_front)
                select_tab(index_of(*tab));
        }
    }
    if (!to_front && in_new_window)
        window_fronts[window] = first;
    if (in_new_window) {
        // (A window of private tabs is not shown to one kept from them.)
        answer.json = container == private_container_name && !installed.works_in(true) ? std::string("null") : window_json(extension, window, true);
    } else if (Tab* const tab = tab_numbered(static_cast<double>(first))) {
        answer.json = tab_json(*tab, extension);
    }
    return answer;
}

// What is wrong with the name an extension wants a file to have in the
// downloads folder; empty for one that will do.
static std::string wrong_download_name(std::string const& name, bool firefox)
{
    if (name.empty())
        return firefox ? "filename must not be empty" : "Invalid filename";
    bool const rooted = name.front() == '/' || name.front() == '\\' || (name.size() > 1 && name[1] == ':');
    if (rooted)
        return firefox ? "filename must not be an absolute path" : "Invalid filename";
    bool strange = false;
    for (std::size_t from = 0; from <= name.size();) {
#if defined(_WIN32)
        std::size_t const slash = std::min(name.find_first_of("/\\", from), name.size());
#else
        std::size_t const slash = std::min(name.find('/', from), name.size());
#endif
        std::string const part = name.substr(from, slash - from);
        if (part == "..")
            return firefox ? "filename must not contain back-references (..)" : "Invalid filename";
        bool const passed_over = firefox && slash < name.size() && (part.empty() || part == ".");
        strange = strange || (!passed_over && safe_file_name(part) != part);
        from = slash + 1;
    }
    return !strange ? "" : firefox ? "filename must not contain illegal characters" : "Invalid filename";
}

// Whether an extension may say this header of a request for a file: those
// that are the browser's own to say it may not.
static bool is_download_header(std::string_view name)
{
    static constexpr std::string_view own[] = { "accept-charset", "accept-encoding", "access-control-request-headers",
        "access-control-request-method", "connection", "content-length", "cookie", "cookie2", "date", "dnt", "expect", "host",
        "keep-alive", "origin", "te", "trailer", "transfer-encoding", "upgrade", "via", "range", "if-range" };
    std::string lower;
    for (char const c : name) {
        bool const letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        if (!letter && std::string_view("!#$%&'*+-.^_`|~").find(c) == std::string_view::npos)
            return false;
        lower += c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    }
    return !lower.empty() && !lower.starts_with("proxy-") && !lower.starts_with("sec-") && std::find(std::begin(own), std::end(own), lower) == std::end(own);
}

ext::ApiAnswer Browser::Impl::extension_shell_call(std::uint64_t caller_id, std::string const& method, std::string const& args_json)
{
    ext::ApiAnswer answer;
    auto const failed = [&answer](std::string words) {
        answer.error = std::move(words);
        return answer;
    };
    std::optional<ext::Context> const caller = extensions->bus().context(caller_id);
    std::shared_ptr<ext::Loaded const> const extension = caller ? extensions->open(caller->extension) : nullptr;
    std::optional<ext::Installed> const installed = caller ? extensions->find(caller->extension) : std::nullopt;
    std::optional<JsonValue> const args = JsonValue::parse(args_json);
    if (!extension || !installed || !installed->enabled || !args || !args->is_object())
        return failed("The extension is no longer running here.");
    auto const flag = [](JsonValue const* in, std::string_view key) -> std::optional<bool> {
        JsonValue const* const value = in ? in->get(key) : nullptr;
        return value && value->is_bool() ? std::optional<bool>(value->as_bool()) : std::nullopt;
    };
    auto const number = [](JsonValue const* in, std::string_view key) -> std::optional<double> {
        JsonValue const* const value = in ? in->get(key) : nullptr;
        return value && value->is_number() ? std::optional<double>(value->as_number()) : std::nullopt;
    };
    auto const text = [](JsonValue const* in, std::string_view key) -> std::optional<std::string> {
        JsonValue const* const value = in ? in->get(key) : nullptr;
        return value && value->is_string() ? std::optional<std::string>(value->as_string()) : std::nullopt;
    };
    bool const chrome = installed->flavor == ext::Flavor::Chrome;
    std::vector<Tab*> const seen = tabs_for(*installed);
    // The window a call is made in: that of the page that makes it, or
    // for one in no tab the window that has the focus.
    std::uint32_t here = focused_window();
    for (Tab* const tab : seen) {
        if (caller->tab != 0 && tab_id(*tab) == caller->tab)
            here = tab->window;
    }
    std::uint64_t const front = front_of_window(here);
    // The window a call names; none, or -2, is the one it is made in.
    auto const named_window = [&](JsonValue const* in, std::string_view key) -> std::optional<std::uint32_t> {
        std::optional<double> const given = number(in, key);
        if (!given || *given == -2)
            return here;
        for (std::uint32_t const window : extension_windows()) {
            if (static_cast<double>(window) == *given)
                return window;
        }
        return std::nullopt;
    };
    auto const no_window = [&](JsonValue const* in, std::string_view key) {
        std::string const name = std::to_string(static_cast<long long>(number(in, key).value_or(-1)));
        return failed(chrome ? "No window with id: " + name + "." : "Invalid window ID: " + name);
    };
    // The tab a call names, or the one in front when it names none.
    auto const named_tab = [&](JsonValue const* in, std::string_view key) -> Tab* {
        std::optional<double> const given = number(in, key);
        std::uint64_t const wanted = given ? static_cast<std::uint64_t>(std::max(0.0, *given)) : front;
        for (Tab* const tab : seen) {
            if (tab_id(*tab) == wanted)
                return tab;
        }
        return nullptr;
    };
    auto const no_tab = [&](JsonValue const* in, std::string_view key) {
        std::optional<double> const given = number(in, key);
        if (!given)
            return failed(chrome ? "No active tab" : "Cannot access activeTab");
        std::string const name = std::to_string(static_cast<long long>(*given));
        return failed(chrome ? "No tab with id: " + name + "." : "Invalid tab ID: " + name);
    };
    JsonValue const* const props = args->get("props");

    if (method.starts_with("action."))
        return extension_button_call(*installed, *extension, method, *args);
    if (method.starts_with("omnibox."))
        return keyword_call(*installed, *extension, method, *args);
    if (method.starts_with("sidePanel."))
        return side_panel_call(*installed, *extension, method, *args);
    if (method.starts_with("identity."))
        return identity_call(*installed, caller_id, method, *args);
    if (method.starts_with("contextualIdentities."))
        return identities_call(*extension, method, *args);
    if (method.starts_with("browsingData."))
        return browsing_data_call(*extension, method, *args);
    if (method.starts_with("proxy."))
        return proxy_call(*extension, method, *args);
    if (method == "test.act" && extensions->testing()) {
        note_activation();
        return answer;
    }
    if (method.starts_with("permissions."))
        return access_call(*installed, *extension, caller_id, method, *args);
    if (method == "cookies.getAllCookieStores") {
        if (!extension->manifest.has_permission("cookies"))
            return failed("The extension's manifest does not ask for cookies.");
        answer.json = cookie_stores_json(*installed);
        return answer;
    }
    if (method == "tabs.captureVisibleTab") {
        // A picture of the page in front (or of the tab that is named),
        // for an extension that has the page's site, was let onto the
        // tab by a press of its button, or whose own page it is.
        std::optional<std::uint32_t> const window = named_window(&*args, "window");
        if (!window)
            return no_window(&*args, "window");
        Tab* tab = named_tab(&*args, "tab");
        if (number(&*args, "window")) {
            std::uint64_t const its_front = front_of_window(*window);
            auto const found = std::find_if(seen.begin(), seen.end(), [&](Tab* one) { return tab_id(*one) == its_front; });
            tab = found != seen.end() ? *found : nullptr;
        }
        if (!tab)
            return no_tab(&*args, "tab");
        HistoryEntry const* const entry = tab->current();
        bool const own = entry && entry->url.scheme == installed->scheme() && entry->url.host == installed->host;
        bool const granted = entry && (own || extension->manifest.has_host_access(page_address(*entry)) || button_grants(*installed, *tab));
        if (!granted)
            return failed("Either the '<all_urls>' or 'activeTab' permission is required.");
        std::shared_ptr<Bitmap const> const picture = tab_picture(*tab);
        if (!picture || picture->width() <= 0 || picture->height() <= 0)
            return failed("Failed to capture tab: there is no picture of the page yet.");
        // (Chrome's is a JPEG unless a PNG is asked for, Firefox's a PNG
        // unless a JPEG is.)
        JsonValue const* const options = args->get("options");
        bool const of_chrome = extension->entry.flavor == ext::Flavor::Chrome;
        std::string const format = text(options, "format").value_or(of_chrome ? "jpeg" : "png");
        int const quality = static_cast<int>(std::clamp(number(options, "quality").value_or(of_chrome ? 90 : 92), 0.0, 100.0));
        std::vector<std::uint8_t> const file = format == "jpeg" ? encode_jpeg(*picture, quality) : encode_png(*picture);
        answer.json = ext::json_quoted((format == "jpeg" ? "data:image/jpeg;base64," : "data:image/png;base64,") + base64_encode(file));
        return answer;
    }
    if (method.starts_with("notifications.")) {
        // A notice of the extension's own, shown by the desktop as a
        // page's is, under the extension's name. The reader let it show
        // them when they added it: its permission said so.
        if (!extension->manifest.has_permission("notifications"))
            return failed("The extension's manifest does not ask for notifications.");
        std::string_view const verb = std::string_view(method).substr(14);
        std::string const name = text(&*args, "id").value_or("");
        auto const mine = std::find_if(shown_notices.begin(), shown_notices.end(),
            [&](auto const& shown) { return shown.second.extension == installed->id && shown.second.name == name; });
        if (verb == "getAll") {
            answer.json = "{";
            for (auto const& [id, shown] : shown_notices) {
                if (shown.extension == installed->id)
                    answer.json += (answer.json.size() > 1 ? "," : "") + ext::json_quoted(shown.name) + ":true";
            }
            answer.json += "}";
            return answer;
        }
        if (verb == "clear") {
            answer.json = mine != shown_notices.end() ? "true" : "false";
            if (mine != shown_notices.end()) {
                if (notifier)
                    notifier->close(mine->first);
                shown_notices.erase(mine);
            }
            return answer;
        }
        if (verb != "create" && verb != "update")
            return failed(method + " is not supported yet.");
        if (verb == "update" && mine == shown_notices.end()) {
            answer.json = "false";
            return answer;
        }
        if (!notifier || !notifier->available())
            return failed("This desktop has no service that shows notifications.");
        JsonValue const* const options = args->get("options");
        platform::Notice notice = mine != shown_notices.end() ? mine->second.last : platform::Notice {};
        std::optional<std::string> const title = text(options, "title");
        std::optional<std::string> const message = text(options, "message");
        if (verb == "create" && (!title || !message))
            return failed("Some of the required properties are missing: type, iconUrl, title and message.");
        if (title)
            notice.title = *title;
        if (message) {
            notice.body = *message;
            if (std::optional<std::string> const more = text(options, "contextMessage"); more && !more->empty())
                notice.body += "\n" + *more;
        }
        notice.site = installed->name;
        notice.stays = flag(options, "requireInteraction").value_or(notice.stays);
        notice.silent = flag(options, "silent").value_or(notice.silent);
        // Its picture, when it is a file of the extension's own.
        if (std::optional<std::string> const icon = text(options, "iconUrl")) {
            std::optional<net::Url> const base = net::parse_url(installed->base_address());
            std::optional<net::Url> const where = base ? net::parse_url(*icon, &*base) : std::nullopt;
            if (where && where->scheme == base->scheme && where->host == base->host) {
                std::string path = where->serialize_path();
                while (path.starts_with("/"))
                    path = path.substr(1);
                if (std::optional<std::vector<std::uint8_t>> const bytes = extension->package.read(path, max_icon_bytes))
                    notice.picture = notice_picture(*bytes);
            }
        }
        std::uint64_t const replaces = mine != shown_notices.end() ? mine->first : 0;
        std::uint64_t const id = notifier->show(notice, replaces);
        if (replaces != 0)
            shown_notices.erase(replaces);
        ShownNotice owner;
        owner.extension = installed->id;
        owner.name = name;
        owner.last = notice;
        shown_notices[id] = std::move(owner);
        answer.json = verb == "create" ? ext::json_quoted(name) : std::string("true");
        return answer;
    }
    if (method.starts_with("offscreen.")) {
        JsonValue const* const parameters = args->get("parameters");
        return offscreen_call(*installed, *extension, caller_id, std::string_view(method).substr(10), text(parameters, "url"));
    }
    if (method.starts_with("downloads.")) {
        if (!extension->manifest.asks_for("downloads"))
            return failed("The extension's manifest does not ask for downloads.");
        std::string_view const verb = std::string_view(method).substr(10);
        bool const firefox = extension->entry.flavor != ext::Flavor::Chrome;
        if (verb == "download") {
            JsonValue const* const options = args->get("options");
            std::optional<std::string> const wanted_url = text(options, "url");
            std::optional<net::Url> const url = wanted_url ? net::parse_url(*wanted_url) : std::nullopt;
            if (!url)
                return failed("Invalid URL.");
            std::shared_ptr<bindings::BlobUrls::Entry const> const made = url->scheme == "blob" ? bindings::BlobUrls::find(url->serialize(true)) : nullptr;
            if (!made && !is_web_scheme(url->scheme) && url->scheme != "data")
                return failed("Invalid URL.");
            // The name the extension asks for is one under the downloads
            // folder, in a folder there if it names one, and never a path
            // out of it.
            std::string name = text(options, "filename").value_or("");
            std::string folder = downloads_directory;
            if (JsonValue const* const given = options->get("filename"); given && given->is_string()) {
                if (std::string const wrong = wrong_download_name(name, firefox); !wrong.empty())
                    return failed(wrong);
                std::replace(name.begin(), name.end(), '%', '_');
#if defined(_WIN32)
                std::replace(name.begin(), name.end(), '\\', '/');
#endif
                if (std::size_t const slash = name.find_last_of('/'); slash != std::string::npos) {
                    folder = (std::filesystem::path(downloads_directory) / name.substr(0, slash)).string();
                    name = name.substr(slash + 1);
                }
            }
            std::vector<net::Header> headers;
            std::string referrer;
            if (JsonValue const* const given = options->get("headers"); given && given->is_array()) {
                for (JsonValue const& one : given->as_array()) {
                    std::string const header = text(&one, "name").value_or("");
                    std::string const value = text(&one, "value").value_or("");
                    if (!is_download_header(header))
                        return failed(firefox ? "Forbidden request header name" : "Unsafe request header name");
                    if (value.find_first_of(std::string_view("\r\n\0", 3)) != std::string::npos)
                        return failed("Invalid request header value");
                    if (ascii_ci_equals(header, "referer"))
                        referrer = value;
                    else
                        headers.push_back({ header, value });
                }
            }
            std::uint64_t id = 0;
            if (made && !downloads_directory.empty()) {
                name = name.empty() ? download_file_name(nullptr, *url) : safe_file_name(name);
                note_download(save_download(folder, name, made->bytes, *url, std::string()), name, url->serialize(), made->type, made->bytes.size(), &id);
            } else if (!made && !downloads_directory.empty()) {
                // (One for a folder of its own is put there when it is whole.
                // Two at once do not take one name.)
                std::string destination;
                if (folder != downloads_directory) {
                    std::filesystem::path const wanted(name);
                    std::vector<DownloadEntry> const listed = download_list->entries();
                    for (int turn = 0; turn < 1000; ++turn) {
                        std::string const tried = turn == 0 ? name : wanted.stem().string() + " (" + std::to_string(turn) + ")" + wanted.extension().string();
                        std::string const fresh = fresh_download_name(folder, tried);
                        if (fresh.empty())
                            break;
                        std::string const path = (std::filesystem::path(folder) / fresh).string();
                        if (std::none_of(listed.begin(), listed.end(), [&](DownloadEntry const& one) { return one.unfinished() && one.destination == path; })) {
                            destination = path;
                            name = fresh;
                            break;
                        }
                    }
                    if (destination.empty())
                        return failed("There is no such folder to download to.");
                }
                id = download_manager->start(*url, referrer, std::string(), name, std::move(headers), destination);
            }
            if (id == 0)
                return failed("There is no folder to download to.");
            answer.json = std::to_string(id);
            return answer;
        }
        if (verb == "search") {
            JsonValue const* const query = args->get("query");
            std::optional<double> const id = number(query, "id");
            std::optional<std::string> const state = text(query, "state");
            std::optional<std::string> const from_url = text(query, "url");
            std::optional<double> const limit = number(query, "limit");
            answer.json = "[";
            std::size_t told = 0;
            for (DownloadEntry const& entry : download_list->entries()) {
                std::string const item = download_item(entry);
                if (id && entry.id != static_cast<std::uint64_t>(*id))
                    continue;
                if (state && item.find("\"state\":\"" + *state + "\"") == std::string::npos)
                    continue;
                if (from_url && entry.url != *from_url)
                    continue;
                if (limit && *limit > 0 && told >= static_cast<std::size_t>(*limit))
                    break;
                answer.json += (told++ ? "," : "") + item;
            }
            answer.json += "]";
            return answer;
        }
        std::optional<double> const which = number(&*args, "id");
        std::uint64_t const id = which ? static_cast<std::uint64_t>(std::max(0.0, *which)) : 0;
        if (verb == "pause" || verb == "resume" || verb == "cancel") {
            bool const done = verb == "pause" ? download_manager->pause(id) : verb == "resume" ? download_manager->resume(id) : download_manager->cancel(id);
            if (!done && verb != "cancel")
                return failed(verb == "pause" ? "Download must be in progress" : "Download must be paused");
            return answer;
        }
        if (verb == "removeFile" || verb == "open" || verb == "show" || verb == "showDefaultFolder") {
            if (verb == "showDefaultFolder") {
                if (file_opener && !downloads_directory.empty())
                    file_opener(downloads_directory, platform::OpenAs::File, [](bool) {});
                return answer;
            }
            if (verb == "open") {
                // A file is opened only for one that may, and from what the
                // reader did: never by an extension of its own accord.
                if (!extension->manifest.has_permission("downloads.open"))
                    return failed("The \"downloads.open\" permission is required");
                std::optional<ext::Context> const asking = extensions->bus().context(caller_id);
                if (std::chrono::steady_clock::now() >= activation_until
                    || (asking && asking->kind == ext::ContextKind::Page && activation_until - activation_lasts < asking->joined))
                    return failed(firefox ? "downloads.open may only be called from a user input handler" : "User gesture required");
            }
            std::optional<DownloadEntry> const entry = download_list->find(id);
            if (!entry)
                return failed(firefox ? "Invalid download id " + std::to_string(id) : "Invalid downloadId");
            if (verb != "show" && entry->state != DownloadState::Done)
                return failed(!firefox ? "Download must be complete" : verb == "open" ? "Download has not completed." : "Cannot remove incomplete download id " + std::to_string(id));
            if (verb == "removeFile") {
                std::error_code error;
                bool const there = !entry->path.empty() && std::filesystem::is_regular_file(entry->path, error);
                if (!there)
                    return failed(firefox ? "Could not remove download id " + std::to_string(id) + " because the file doesn't exist" : "Download file already deleted");
                if (!std::filesystem::remove(entry->path, error))
                    return failed("Unable to remove file");
                download_list->update(id, [](DownloadEntry& now) { now.missing = true; });
                dirty.mark();
                return answer;
            }
            open_download(*entry, verb == "open" ? platform::OpenAs::File : platform::OpenAs::InFolder);
            if (firefox && verb == "show")
                answer.json = "true";
            return answer;
        }
        if (verb == "erase") {
            JsonValue const* const query = args->get("query");
            std::optional<double> const one = number(query, "id");
            answer.json = "[";
            bool any = false;
            for (DownloadEntry const& entry : download_list->entries()) {
                if ((one && entry.id != static_cast<std::uint64_t>(*one)) || entry.unfinished())
                    continue;
                if (download_manager->remove(entry.id)) {
                    answer.json += (any ? "," : "") + std::to_string(entry.id);
                    any = true;
                }
            }
            answer.json += "]";
            return answer;
        }
        return failed(method + " is not supported yet.");
    }
    if (method == "webNavigation.getAllFrames" || method == "webNavigation.getFrame") {
        // (A tab that is not there has no frames to tell of: null, as
        // both browsers answer.)
        Tab* const tab = named_tab(&*args, "tab");
        if (!tab) {
            answer.json = "null";
            return answer;
        }
        FramesQuery query;
        query.chrome = extension->entry.flavor == ext::Flavor::Chrome;
        query.one = method == "webNavigation.getFrame";
        if (std::optional<double> const asked = query.one ? number(&*args, "frame") : std::nullopt)
            query.frame = static_cast<std::int64_t>(*asked);
        if (query.one)
            query.document = text(&*args, "document").value_or("");
        query.tab = tab_id(*tab);
        query.to = caller_id;
        answer.pending = ~std::uint64_t { 0 };
        pending_frames = std::move(query);
        pending_frames_tab = tab->id;
        return answer;
    }
    if (method == "scripting.execute") {
        // Scripts or style sheets sent into a tab's page. What is sent is
        // read here; whom it goes to and whether the extension may is
        // the page's to say, which knows its frames and what they show
        // (run_injection), and so is the answer.
        return read_injection(*installed, *extension, *caller, caller_id, *args, named_tab(&*args, "tab"));
    }
    if (method == "tabs.query") {
        JsonValue const* const query = args->get("query");
        std::vector<ext::MatchPattern> patterns;
        bool by_address = false;
        if (JsonValue const* const urls = query ? query->get("url") : nullptr) {
            by_address = true;
            auto const add = [&patterns](JsonValue const& one) {
                if (!one.is_string())
                    return;
                if (std::optional<ext::MatchPattern> pattern = ext::MatchPattern::parse(one.as_string()))
                    patterns.push_back(std::move(*pattern));
            };
            if (urls->is_array()) {
                for (JsonValue const& one : urls->as_array())
                    add(one);
            } else {
                add(*urls);
            }
        }
        // (A window that is not there has no tabs: that is no error.)
        std::optional<std::uint32_t> const window = named_window(query, "windowId");
        bool const by_window = number(query, "windowId").has_value();
        std::optional<std::string> const kind = text(query, "windowType");
        answer.json = "[";
        bool first = true;
        for (Tab* const tab : seen) {
            bool const in_front = tab_id(*tab) == front_of_window(tab->window);
            if (by_window && window != tab->window)
                continue;
            if (std::optional<bool> const wanted = flag(query, "currentWindow"); wanted && *wanted != (tab->window == here))
                continue;
            if (std::optional<bool> const wanted = flag(query, "lastFocusedWindow"); wanted && *wanted != (tab->window == focused_window()))
                continue;
            if (kind) {
                auto const made = windows_made.find(tab->window);
                if (*kind != (made != windows_made.end() ? made->second.type : std::string("normal")))
                    continue;
            }
            if (std::optional<bool> const wanted = flag(query, "active"); wanted && *wanted != in_front)
                continue;
            if (std::optional<bool> const wanted = flag(query, "highlighted"); wanted && *wanted != (in_front || tab->highlighted))
                continue;
            if (std::optional<bool> const wanted = flag(query, "pinned"); wanted && *wanted != tab->pinned)
                continue;
            if (std::optional<bool> const wanted = flag(query, "autoDiscardable"); wanted && *wanted != tab->may_discard)
                continue;
            if (std::optional<double> const wanted = number(query, "openerTabId"); wanted && static_cast<double>(tab->opener_tab) != *wanted)
                continue;
            if (std::optional<double> const wanted = number(query, "groupId"); wanted && *wanted != -1)
                continue;
            if (flag(query, "audible") == std::optional<bool>(true) || flag(query, "muted") == std::optional<bool>(true)
                || flag(query, "frozen") == std::optional<bool>(true) || flag(query, "hidden") == std::optional<bool>(true))
                continue;
            if (std::optional<bool> const wanted = flag(query, "discarded"); wanted && *wanted)
                continue;
            if (std::optional<std::string> const wanted = text(query, "status"); wanted && *wanted != (tab_loading(*tab) ? "loading" : "complete"))
                continue;
            if (std::optional<double> const wanted = number(query, "index"); wanted && static_cast<double>(place_in_window(*tab)) != *wanted)
                continue;
            if (JsonValue const* const stores = query ? query->get("cookieStoreId") : nullptr; stores && (stores->is_string() || stores->is_array())) {
                // In the store named, or in one of several.
                std::string const own = cookie_store_of(*tab, true);
                auto const is_own = [&own](JsonValue const& one) {
                    std::optional<ext::CookieStoreRef> const store = one.is_string() ? ext::parse_cookie_store_id(one.as_string()) : std::nullopt;
                    return store && ext::cookie_store_id(true, *store) == own;
                };
                if (stores->is_string() ? !is_own(*stores) : std::none_of(stores->as_array().begin(), stores->as_array().end(), is_own))
                    continue;
            }
            HistoryEntry const* const entry = tab->current();
            bool const known = entry && may_know(*extension, page_address(*entry));
            if (by_address) {
                // By address only among the tabs whose address it may know.
                if (!known || std::none_of(patterns.begin(), patterns.end(), [&](ext::MatchPattern const& pattern) { return pattern.matches(page_address(*entry)); }))
                    continue;
            }
            if (std::optional<std::string> const wanted = text(query, "title"); wanted && (!known || !ext::glob_matches(*wanted, entry->title.empty() ? told_address(chrome, page_address(*entry)) : entry->title)))
                continue;
            answer.json += (first ? "" : ",") + tab_json(*tab, *extension);
            first = false;
        }
        answer.json += "]";
        return answer;
    }
    if (method == "tabs.get") {
        Tab* const tab = named_tab(&*args, "tab");
        if (!tab || !number(&*args, "tab"))
            return no_tab(&*args, "tab");
        answer.json = tab_json(*tab, *extension);
        return answer;
    }
    if (method == "tabs.getCurrent") {
        // The tab the calling page is in; a background is in none.
        for (Tab* const tab : seen) {
            if (caller->tab != 0 && tab_id(*tab) == caller->tab)
                answer.json = tab_json(*tab, *extension);
        }
        return answer;
    }
    auto const tab_numbered = [this](std::uint64_t id) -> Tab* {
        for (Tab& tab : tabs) {
            if (tab.id == id)
                return &tab;
        }
        return nullptr;
    };
    if (method == "tabs.create" || method == "windows.create")
        return create_for_extension(*installed, *extension, *caller, here, method == "windows.create", props);
    if (method == "tabs.update") {
        Tab* tab = named_tab(&*args, "tab");
        if (!tab)
            return no_tab(&*args, "tab");
        std::uint64_t const id = tab_id(*tab);
        if (std::optional<double> const opener = number(props, "openerTabId")) {
            Tab* const from = *opener > 0 ? tab_numbered(static_cast<std::uint64_t>(*opener)) : nullptr;
            if (from == tab)
                return failed("Cannot set a tab's opener to itself.");
            if (!from && *opener != -1)
                return no_tab(props, "openerTabId");
            if (from && from->window != tab->window)
                return failed("Tab opener must be in the same window as the updated tab.");
            tab->opener_tab = from ? from->id : 0;
            tab->returns_to_opener = from != nullptr;
        }
        if (std::optional<std::string> const to = text(props, "url")) {
            std::string refused;
            std::optional<net::Url> const url = extension_destination(*extension, *to, caller->url, refused);
            if (!url)
                return failed(refused);
            if (chrome && to->size() > std::size_t { 2 } * 1024 * 1024)
                return failed("Navigation rejected."); // longer than an address may be
            queue(index_of(*tab), *url, flag(props, "loadReplace").value_or(false) ? Mode::Replace : Mode::Push, false, std::nullopt, false,
                SentBy { caller->url.empty() ? extension->entry.base_address() : caller->url });
        }
        if (std::optional<bool> const may = flag(props, "autoDiscardable"))
            tab->may_discard = *may;
        if (std::optional<bool> const pinned = flag(props, "pinned"))
            set_pinned(index_of(*tab), *pinned);
        tab = tab_numbered(id);
        if (flag(props, "active").value_or(flag(props, "selected").value_or(false)) || flag(props, "highlighted").value_or(false))
            select_tab(index_of(*tab));
        answer.json = tab_json(*tab, *extension);
        return answer;
    }
    // The tabs a call names, all there or none taken.
    std::vector<std::uint64_t> ids;
    if (JsonValue const* const list = args->get("tabs"); list && list->is_array()) {
        for (JsonValue const& one : list->as_array()) {
            if (!one.is_number())
                continue;
            if (std::none_of(seen.begin(), seen.end(), [&](Tab* tab) { return static_cast<double>(tab_id(*tab)) == one.as_number(); })) {
                std::string const name = std::to_string(static_cast<long long>(one.as_number()));
                return failed(chrome ? "No tab with id: " + name + "." : "Invalid tab ID: " + name);
            }
            ids.push_back(one.as_whole<std::uint64_t>());
        }
    }
    if (method == "tabs.move") {
        if (ids.empty())
            return failed("No tabs given.");
        std::optional<std::uint32_t> const window = number(props, "windowId") ? named_window(props, "windowId") : std::nullopt;
        if (number(props, "windowId") && !window)
            return no_window(props, "windowId");
        double const index = number(props, "index").value_or(-1);
        std::optional<std::size_t> place = index < 0 ? std::nullopt : std::optional<std::size_t>(static_cast<std::size_t>(index));
        answer.json = "[";
        for (std::uint64_t const id : ids) {
            Tab const* const tab = tab_numbered(id);
            take_tab_to(id, window.value_or(tab->window), place);
            if (place)
                ++*place; // the next one stands after it
        }
        for (std::uint64_t const id : ids)
            answer.json += (answer.json.size() > 1 ? "," : "") + tab_json(*tab_numbered(id), *extension);
        answer.json += "]";
        return answer;
    }
    if (method == "tabs.highlight") {
        // By their places in a window: the first of them comes to the front.
        std::optional<std::uint32_t> const window = named_window(props, "windowId");
        if (!window)
            return no_window(props, "windowId");
        std::vector<std::uint64_t> chosen;
        auto const take = [&](JsonValue const& one) {
            if (!one.is_number())
                return true;
            for (Tab* const tab : seen) {
                if (tab->window == *window && static_cast<double>(place_in_window(*tab)) == one.as_number()) {
                    chosen.push_back(tab_id(*tab));
                    return true;
                }
            }
            answer.error = "No tab at index: " + std::to_string(static_cast<long long>(one.as_number())) + ".";
            return false;
        };
        if (JsonValue const* const places = props ? props->get("tabs") : nullptr; places && places->is_array()) {
            for (JsonValue const& one : places->as_array()) {
                if (!take(one))
                    return answer;
            }
        } else if (places && !take(*places)) {
            return answer;
        }
        if (chosen.empty())
            return failed("No highlighted tab");
        select_tab(index_of(*tab_numbered(chosen.front())));
        for (std::uint64_t const id : chosen)
            tab_numbered(id)->highlighted = true;
        answer.json = window_json(*extension, *window, !chrome || flag(props, "populate").value_or(true));
        return answer;
    }
    if (method == "tabs.remove") {
        for (std::uint64_t const id : ids) {
            if (Tab const* const tab = tab_numbered(id))
                close_tab(index_of(*tab));
        }
        return answer;
    }
    if (method == "tabs.reload" || method == "tabs.goBack" || method == "tabs.goForward") {
        Tab* const tab = named_tab(&*args, "tab");
        if (!tab)
            return no_tab(&*args, "tab");
        if (method == "tabs.reload") {
            reload_tab(index_of(*tab));
            return answer;
        }
        int const step = method == "tabs.goBack" ? -1 : 1;
        if (step < 0 ? tab->index == 0 : tab->index + 1 >= tab->history.size())
            return failed("Cannot find a next page in history.");
        go_in(*tab, step);
        return answer;
    }
    if (method == "tabs.duplicate") {
        Tab* const tab = named_tab(&*args, "tab");
        if (!tab || !number(&*args, "tab"))
            return no_tab(&*args, "tab");
        std::vector<std::uint64_t> before;
        for (Tab& one : tabs)
            before.push_back(tab_id(one));
        duplicate_tab(index_of(*tab));
        for (Tab& one : tabs) {
            if (std::find(before.begin(), before.end(), tab_id(one)) == before.end())
                answer.json = tab_json(one, *extension);
        }
        return answer;
    }
    if (method == "tabs.getZoom" || method == "tabs.setZoom" || method == "tabs.getZoomSettings" || method == "tabs.setZoomSettings") {
        // Automatic: the browser's own level of the site. Manual: the
        // extension draws at the level it is told of. Disabled: none.
        Tab* const tab = named_tab(&*args, "tab");
        if (!tab)
            return no_tab(&*args, "tab");
        if (method == "tabs.getZoom") {
            answer.json = zoom_told(*tab);
            return answer;
        }
        if (method == "tabs.getZoomSettings") {
            answer.json = zoom_settings_json(*tab);
            return answer;
        }
        if (method == "tabs.setZoom") {
            double const factor = number(&*args, "factor").value_or(0);
            double const least = zoom_steps[0] / 100.0;
            double const most = zoom_steps[std::size(zoom_steps) - 1] / 100.0;
            if (tab->zoom_mode == 2)
                return failed("Cannot zoom a tab in disabled mode.");
            if (factor != 0 && (factor < least || factor > most))
                return failed("Zoom value " + std::to_string(factor) + " out of range (must be between " + std::to_string(least) + " and " + std::to_string(most) + ")");
            double const wanted = factor == 0 ? default_zoom / 100.0 : factor;
            tab->zoom_said = wanted;
            if (tab->zoom_mode != 1)
                set_zoom_of(*tab, static_cast<int>(std::lround(wanted * 100)));
            return answer;
        }
        std::string const mode = text(props, "mode").value_or("automatic");
        if (mode != "automatic" && text(props, "scope") == std::optional<std::string>("per-origin"))
            return failed("Can only set scope to \"per-origin\" in \"automatic\" mode.");
        tab->zoom_mode = mode == "manual" ? 1 : mode == "disabled" ? 2 : 0;
        tab->zoom_said = zoom_percent(*tab) / 100.0;
        return answer;
    }
    if (method == "windows.getAll" || method == "windows.get" || method == "windows.getLastFocused") {
        JsonValue const* const info = args->get("info") && args->get("info")->is_object() ? args->get("info") : nullptr;
        bool const with_tabs = flag(info, "populate").value_or(false);
        if (method == "windows.getLastFocused") {
            answer.json = window_json(*extension, focused_window(), with_tabs);
            return answer;
        }
        if (method == "windows.get") {
            std::optional<std::uint32_t> const window = named_window(&*args, "window");
            if (!window)
                return no_window(&*args, "window");
            answer.json = window_json(*extension, *window, with_tabs);
            return answer;
        }
        JsonValue const* const types = info ? info->get("windowTypes") : nullptr;
        answer.json = "[";
        for (std::uint32_t const window : extension_windows()) {
            if (std::none_of(seen.begin(), seen.end(), [&](Tab* tab) { return tab->window == window; }))
                continue; // only of tabs it may not see
            auto const made = windows_made.find(window);
            std::string const type = made != windows_made.end() ? made->second.type : std::string("normal");
            if (types && types->is_array()
                && std::none_of(types->as_array().begin(), types->as_array().end(), [&](JsonValue const& one) { return one.is_string() && one.as_string() == type; }))
                continue;
            answer.json += (answer.json.size() > 1 ? "," : "") + window_json(*extension, window, with_tabs);
        }
        answer.json += "]";
        return answer;
    }
    if (method == "windows.update") {
        std::optional<std::uint32_t> const window = named_window(&*args, "window");
        if (!window)
            return no_window(&*args, "window");
        if (std::string const wrong = shape_window(windows_made[*window], props); !wrong.empty())
            return failed(wrong);
        std::optional<bool> const focus = flag(props, "focused");
        std::uint32_t to = *window;
        if (focus == std::optional<bool>(false) && focused_window() == *window) {
            for (std::uint32_t const other : extension_windows()) {
                if (other != *window)
                    to = other;
            }
        }
        if (focus && to != focused_window() && (*focus || to != *window)) {
            if (Tab const* const tab = tab_numbered(front_of_window(to)))
                select_tab(index_of(*tab));
        }
        answer.json = window_json(*extension, *window, false);
        return answer;
    }
    if (method == "windows.remove") {
        std::optional<std::uint32_t> const window = named_window(&*args, "window");
        if (!window)
            return no_window(&*args, "window");
        windows_closing.insert(*window);
        std::vector<std::uint64_t> its;
        for (Tab& tab : tabs) {
            if (tab.window == *window)
                its.push_back(tab_id(tab));
        }
        for (std::uint64_t const id : its) {
            if (Tab const* const tab = tab_numbered(id))
                close_tab(index_of(*tab));
        }
        return answer;
    }
    return failed(method + " is not supported yet.");
}

std::shared_ptr<Bitmap const> Browser::Impl::tab_picture(Tab& tab)
{
    if (Engine* const engine = engine_of(tab)) {
        std::shared_ptr<PagePicture const> now;
        if (engine->threaded) {
            std::lock_guard<std::mutex> const lock(engine->mutex);
            now = engine->picture;
        } else {
            ask(tab, paint_for_shell);
            now = engine->picture;
        }
        return now ? now->get() : nullptr;
    }
    Rect const room = page_rect();
    if (&tab != active_tab() || room.width <= 0 || room.height <= 0 || frame.width() <= 0)
        return nullptr;
    auto cut = std::make_shared<Bitmap>(room.width, room.height, Color::rgba(255, 255, 255, 255));
    cut->blit(frame, -room.x, -room.y);
    return cut;
}

std::optional<bindings::FrameDocument> Browser::Impl::frame_followed(Tab& tab, dom::Element const& iframe, net::Url const& base,
    std::optional<net::Url> const& target, std::function<std::optional<bindings::FrameDocument>()> const& load)
{
    dom::Document const* const page = tab.document.get();
    std::uint64_t const number = frame_number(tab, iframe);
    std::optional<net::Url> going = target;
    if (!going && iframe.is_html("iframe") && iframe.find_attribute("srcdoc"))
        going = net::parse_url("about:srcdoc");
    if (!going) {
        if (dom::Attr const* const src = iframe.find_attribute(iframe.is_html("object") ? "data" : "src"))
            going = net::parse_url(src->value, &base);
    }
    if (going) {
        tab.frames_on_their_way.insert(number);
        tell_navigation_begins(tab, &iframe, *going);
    }
    std::optional<bindings::FrameDocument> answer = load();
    if (!answer && tab.document.get() == page)
        tab.frames_failed.insert(number);
    return answer;
}

void Browser::Impl::answer_frames(Tab& tab, FramesQuery const& query)
{
    struct One {
        std::uint64_t number = 0;
        std::int64_t parent = -1;
        std::string url;
        std::string document;
        bool failed = false;
    };
    HistoryEntry const* const entry = tab.current();
    std::vector<One> all { { 0, -1, entry ? entry->final_url.serialize() : std::string("about:blank"), tab.document_id, tab.document_failed } };
    for (auto const& [number, seen] : tab.frames_seen)
        all.push_back({ number, static_cast<std::int64_t>(seen.parent), seen.url, seen.document_id, seen.failed });
    // (One frame asked for by its number is not told its own number or
    // its tab's in Chrome.)
    auto const told = [&](One const& one) {
        std::string out = "{\"errorOccurred\":" + std::string(one.failed ? "true" : "false") + ",\"url\":" + ext::json_quoted(one.url)
            + ",\"parentFrameId\":" + std::to_string(one.parent) + ",\"documentId\":\"" + one.document + "\"";
        if (!query.one || !query.chrome)
            out += ",\"frameId\":" + std::to_string(one.number);
        if (!query.chrome)
            out += ",\"tabId\":" + std::to_string(query.tab);
        else if (!query.one)
            out += ",\"processId\":1";
        for (One const& above : all) {
            if (one.parent >= 0 && above.number == static_cast<std::uint64_t>(one.parent))
                out += ",\"parentDocumentId\":\"" + above.document + "\"";
        }
        if (query.chrome)
            out += std::string(",\"frameType\":\"") + (one.number == 0 ? "outermost_frame" : "sub_frame") + "\",\"documentLifecycle\":\"active\"";
        return out + "}";
    };
    std::string result;
    std::string error;
    if (query.one) {
        auto const found = std::find_if(all.begin(), all.end(), [&](One const& one) {
            return (!query.frame || (*query.frame >= 0 && one.number == static_cast<std::uint64_t>(*query.frame)))
                && (query.document.empty() || one.document == query.document);
        });
        result = found == all.end() ? std::string("null") : told(*found);
        if (found == all.end() && !query.chrome && query.document.empty())
            error = "No frame found with frameId: " + std::to_string(query.frame.value_or(0));
    } else {
        for (One const& one : all)
            result += (result.empty() ? "[" : ",") + told(one);
        result += "]";
    }
    reply_to_extension(*extensions, window_away().get(), query.to, query.reply, !error.empty(), error.empty() ? result : error);
}

bool Browser::Impl::file_kind_fits(std::string_view file, bool sheet)
{
    std::size_t const dot = file.rfind('.');
    std::string kind = dot == std::string_view::npos ? std::string() : std::string(file.substr(dot + 1));
    for (char& c : kind)
        c = c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c;
    return sheet ? kind == "css" || kind == "scss" : kind == "js" || kind == "mjs" || kind == "cjs";
}

ext::ApiAnswer Browser::Impl::read_injection(ext::Installed const& installed, ext::Loaded const& extension, ext::Context const& caller, std::uint64_t caller_id,
    JsonValue const& args, Tab* tab)
{
    ext::ApiAnswer answer;
    auto const failed = [&answer](std::string words) {
        answer.error = std::move(words);
        answer.json = "null";
        return answer;
    };
    auto const member = [&](std::string_view key) {
        JsonValue const* const value = args.get(key);
        return value && !value->is_null() ? value : nullptr;
    };
    auto const text = [&](std::string_view key) {
        JsonValue const* const value = member(key);
        return value && value->is_string() ? value->as_string() : std::string();
    };
    auto const flag = [&](std::string_view key) {
        JsonValue const* const value = member(key);
        return value && value->is_bool() && value->as_bool();
    };
    bool const chrome = installed.flavor == ext::Flavor::Chrome;
    bool const sheet = text("kind") != "script";
    Injection injection;
    injection.extension = installed.id;
    injection.sheets_off = text("kind") == "remove";
    injection.tabs_api = text("api") == "tabs";
    injection.main_world = text("world") == "MAIN";
    if (text("world") == "USER_SCRIPT")
        injection.user_world = text("worldId");
    if (JsonValue const* const id = member("worldId"); id && id->is_string()) {
        if (std::optional<std::string> wrong = ext::world_id_refused(injection.main_world, &id->as_string()))
            return failed(std::move(*wrong));
    }
    injection.match_blank = flag("matchAboutBlank");
    injection.all_frames = flag("allFrames");
    injection.at_start = flag("atStart");
    bool const user = flag("user");

    auto const add_code = [&](std::string const& code) {
        if (sheet)
            injection.sheets.push_back({ "code:" + installed.id + ":" + code, code, {}, user, chrome });
        else
            injection.scripts.push_back({ code, installed.base_address() + "injected.js" });
    };
    auto const add_file = [&](std::string const& file) -> std::string { // the words of what is wrong with it
        std::string path = file;
        if (!chrome) {
            // Firefox takes it for an address, from the page that asks.
            std::optional<net::Url> const base = net::parse_url(caller.url.empty() ? installed.base_address() : caller.url);
            std::optional<net::Url> const at = net::parse_url(file, base ? &*base : nullptr);
            std::string const named_at = at ? at->serialize(true) : std::string();
            if (!named_at.starts_with(installed.base_address()))
                return "Files to be injected must be within the extension";
            path = ext::percent_decoded(named_at.substr(installed.base_address().size()));
        }
        std::optional<std::string> const plain = ext::normalize_package_path(path, true);
        if (chrome && plain && !file_kind_fits(*plain, sheet)) {
            return "Could not load file '" + *plain + "' for content script, content scripts can only be loaded from supported "
                + (sheet ? "CSS files such as .css files." : "JavaScript files such as .js files.");
        }
        if (chrome && plain && injection.sheets_off) { // known by its name: it is not read
            injection.sheets.push_back({ "file:" + installed.base_address() + *plain, {}, {}, user, chrome });
            return {};
        }
        std::optional<std::string> const source = plain ? extension.package.read_text(*plain, std::size_t { 64 } << 20, true) : std::nullopt;
        if (!source)
            return chrome ? "Could not load file: '" + file + "'." : "Unable to load script: " + installed.base_address() + path;
        if (chrome && to_utf8(decode_utf8(*source)) != *source)
            return "Could not load file '" + file + (injection.tabs_api ? "' for content script. It isn't UTF-8 encoded." : "'. It isn't UTF-8 encoded.");
        std::string const source_at = installed.base_address() + *plain;
        if (sheet) {
            injection.sheets.push_back({ "file:" + source_at, extension.messages.localize(*source), chrome ? std::string() : source_at, user, chrome });
        } else {
            injection.scripts.push_back({ *source, source_at });
        }
        return {};
    };
    if (JsonValue const* const sources = member("sources"); sources && sources->is_array()) {
        // (Chrome looks at their names before it reads any.)
        std::set<std::string> names;
        for (JsonValue const& one : sources->as_array()) {
            JsonValue const* const file = chrome && one.is_object() ? one.get("file") : nullptr;
            std::optional<std::string> const plain = file && file->is_string() ? ext::normalize_package_path(file->as_string(), true) : std::nullopt;
            if (plain && file_kind_fits(*plain, sheet) && !names.insert(*plain).second)
                return failed("Duplicate file specified: '" + file->as_string() + "'.");
        }
        for (JsonValue const& one : sources->as_array()) {
            JsonValue const* const code = one.is_object() ? one.get("code") : nullptr;
            JsonValue const* const file = one.is_object() ? one.get("file") : nullptr;
            if (code && code->is_string()) {
                add_code(code->as_string());
            } else if (file && file->is_string()) {
                if (std::string const wrong = add_file(file->as_string()); !wrong.empty())
                    return failed(wrong);
            }
        }
    }
    if (!tab) {
        JsonValue const* const given = member("tab");
        std::string const name = given && given->is_number() ? std::to_string(static_cast<long long>(given->as_number())) : std::string("-1");
        return failed(chrome ? "No tab with id: " + name + (injection.tabs_api ? "." : "") : "Invalid tab ID: " + name);
    }
    if (JsonValue const* const frames = member("frames"); frames && frames->is_array()) {
        for (JsonValue const& one : frames->as_array()) {
            if (one.is_number())
                injection.frames.push_back(one.as_whole<std::int64_t>());
        }
        // (Told to send it to no frame at all, Firefox does that.)
        if (injection.frames.empty() && !chrome) {
            answer.json = "[]";
            return answer;
        }
    }
    if (JsonValue const* const documents = member("documents"); documents && documents->is_array()) {
        for (JsonValue const& one : documents->as_array()) {
            if (one.is_string())
                injection.documents.push_back(one.as_string());
        }
    }
    if (auto const press = button_presses.find({ installed.id, tab->id }); press != button_presses.end() && extension.manifest.has_permission("activeTab"))
        injection.pressed_for = press->second;
    injection.tab = tab_id(*tab);
    // Chrome judges the page that is there when it is asked, whatever page
    // comes after it; the one the scripts then find is judged again.
    bool const at_top = injection.documents.empty() && (injection.frames.empty() || injection.frames == std::vector<std::int64_t> { 0 });
    if (HistoryEntry const* const entry = tab->current();
        chrome && at_top && entry && entry->error.empty() && (is_web_scheme(entry->final_url.scheme) || entry->final_url.scheme == "file")) {
        PagePart top;
        top.url = entry->final_url;
        if (std::string refused = injection_refused(injection, extension.manifest, { top }, top); !refused.empty())
            return failed(std::move(refused));
    }
    injection.answer = std::make_shared<PageAnswer>();
    injection.answer->store = extensions;
    injection.answer->to = caller_id;
    answer.pending = ~std::uint64_t { 0 }; // the page answers: nothing is answered here
    pending_injection = std::move(injection);
    pending_injection_tab = tab->id;
    return answer;
}

std::string Browser::Impl::page_identity(net::Url const& url)
{
    std::string const origin = url.serialize_origin();
    return origin == "null" ? url.serialize(true) : origin;
}

bool Browser::Impl::button_grants(ext::Installed const& installed, Tab const& tab) const
{
    HistoryEntry const* const entry = tab.current();
    auto const press = button_presses.find({ installed.id, tab.id });
    if (!entry || press == button_presses.end() || press->second != page_identity(entry->url))
        return false;
    // (Only one that asked for it: a press alone lets nobody in.)
    std::shared_ptr<ext::Loaded const> const loaded = extensions->open(installed.id);
    return loaded && loaded->manifest.has_permission("activeTab");
}

std::vector<Browser::Impl::PagePart> Browser::Impl::page_parts(Tab& tab)
{
    std::vector<PagePart> parts;
    parts.push_back({ 0, 0, tab.realm.get(), nullptr, tab.content_url, tab.document_id, tab.document_failed });
    for (auto const& [number, seen] : tab.frames_seen) {
        if (seen.realm)
            parts.push_back({ number, seen.parent, seen.realm, seen.holder, seen.realm->url(), seen.document_id, seen.failed });
    }
    return parts;
}

net::Url Browser::Impl::judged_by(std::vector<PagePart> const& parts, PagePart const& part)
{
    PagePart const* at = &part;
    while (at->frame != 0 && (at->url.scheme == "about" || at->url.scheme == "data" || at->url.scheme == "blob")) {
        auto const above = std::find_if(parts.begin(), parts.end(), [&](PagePart const& one) { return one.frame == at->parent; });
        if (above == parts.end())
            break;
        at = &*above;
    }
    return at->url;
}

std::string Browser::Impl::injection_refused(Injection const& injection, ext::Manifest const& manifest, std::vector<PagePart> const& parts, PagePart const& part)
{
    net::Url const judged = judged_by(parts, part);
    bool const blank = part.url.scheme == "about" || part.url.scheme == "data" || part.url.scheme == "blob";
    bool const reached = (is_web_scheme(judged.scheme) || judged.scheme == "file")
        && (manifest.has_host_access(judged) || (!injection.pressed_for.empty() && page_identity(judged) == injection.pressed_for));
    if (reached && !(injection.tabs_api && blank && !injection.match_blank))
        return {};
    if (ext::is_extension_scheme(part.url.scheme) && part.url.host != injection.extension)
        return "Cannot access a chrome-extension:// URL of different extension";
    if (part.frame == 0 && !is_web_scheme(part.url.scheme) && part.url.scheme != "file" && !ext::is_extension_scheme(part.url.scheme))
        return "Cannot access a chrome:// URL";
    if (!manifest.has_permission("tabs"))
        return "Cannot access contents of the page. Extension manifest must request permission to access the respective host.";
    if (injection.tabs_api && blank && !injection.match_blank) {
        return "Cannot access \"" + part.url.serialize() + "\" at origin \"" + part.realm->origin_text()
            + "\". Extension must have permission to access the frame's origin, and matchAboutBlank must be true.";
    }
    return "Cannot access contents of url \"" + (injection.tabs_api ? part.url : judged).serialize()
        + "\". Extension manifest must request permission to access this host.";
}

void Browser::Impl::put_host_sheet(bindings::Realm& over, dom::Document::HostSheet const& sheet, bool once)
{
    dom::Document& document = over.document();
    if (once && std::any_of(document.host_sheets.begin(), document.host_sheets.end(), [&](dom::Document::HostSheet const& one) { return one.key == sheet.key && one.user == sheet.user; }))
        return;
    document.host_sheets.push_back(sheet);
    ++document.host_sheets_version;
    over.note_mutation();
}

void Browser::Impl::take_host_sheet(bindings::Realm& over, dom::Document::HostSheet const& sheet)
{
    dom::Document& document = over.document();
    auto const found = std::find_if(document.host_sheets.rbegin(), document.host_sheets.rend(),
        [&](dom::Document::HostSheet const& one) { return one.key == sheet.key && one.user == sheet.user; });
    if (found == document.host_sheets.rend())
        return;
    document.host_sheets.erase(std::next(found).base());
    ++document.host_sheets_version;
    over.note_mutation();
}

void Browser::Impl::run_injection(Tab& tab, Injection const& injection)
{
    std::optional<ext::Installed> const installed = extensions->find(injection.extension);
    std::shared_ptr<ext::Loaded const> const loaded = installed ? extensions->open(installed->id) : nullptr;
    if (!loaded) {
        injection.answer->fail("The extension is no longer there.");
        return;
    }
    bool const chrome = installed->flavor == ext::Flavor::Chrome;
    // A tab that has shown nothing yet, with its first page on the way:
    // it is that page it is meant for.
    std::size_t const index = index_of(tab);
    bool const coming = tab.on_its_way || std::any_of(pending.begin(), pending.end(), [index](Pending const& load) { return load.tab == index; });
    if (coming && (!tab.realm || tab.content_url.scheme == "about")) {
        tab.injections_waiting.push_back(injection);
        return;
    }
    std::string const tab_name = std::to_string(injection.tab);
    if (!tab.realm) {
        injection.answer->fail(chrome ? "Cannot access contents of the page. Extension manifest must request permission to access the respective host."
                                      : "Missing host permission for the tab");
        return;
    }
    std::vector<PagePart> const parts = page_parts(tab);
    std::vector<PagePart> chosen;
    // (However often a document is named, it is run in once.)
    auto const choose = [&](PagePart const& part) {
        if (std::none_of(chosen.begin(), chosen.end(), [&](PagePart const& one) { return one.frame == part.frame; }))
            chosen.push_back(part);
    };
    std::vector<std::int64_t> frames = injection.frames;
    if (frames.empty() && injection.documents.empty() && (chrome || !injection.all_frames))
        frames.push_back(0);
    std::vector<std::int64_t> not_there;
    std::string missing;
    for (std::int64_t const wanted : frames) {
        auto const found = std::find_if(parts.begin(), parts.end(),
            [&](PagePart const& part) { return wanted >= 0 && part.frame == static_cast<std::uint64_t>(wanted); });
        if (found != parts.end()) {
            choose(*found);
        } else if (chrome) {
            injection.answer->fail("No frame with id " + std::to_string(wanted) + (injection.tabs_api ? " in tab " + tab_name + "." : " in tab with id " + tab_name));
            return;
        } else if (std::find(not_there.begin(), not_there.end(), wanted) == not_there.end()) {
            not_there.push_back(wanted);
            missing += (missing.empty() ? "" : ", ") + std::to_string(wanted);
        }
    }
    if (!missing.empty()) {
        injection.answer->fail("Invalid frame IDs: [" + missing + "].");
        return;
    }
    for (std::string const& wanted : injection.documents) {
        auto const found = std::find_if(parts.begin(), parts.end(), [&](PagePart const& part) { return part.document == wanted; });
        if (found == parts.end()) {
            bool const formed = wanted.size() == 32 && wanted.find_first_not_of("0123456789ABCDEF") == std::string::npos;
            injection.answer->fail(!chrome ? "Invalid documentId: " + wanted
                    : formed               ? "No document with id " + wanted + " in tab with id " + tab_name
                                           : "Invalid document id " + wanted);
            return;
        }
        choose(*found);
    }
    // In Chrome one named that is refused refuses it all, and of those
    // below it the refused are passed over; in Firefox any is passed
    // over, and it is an error when none is left.
    if (chrome) {
        for (PagePart const& part : chosen) {
            std::string refused = injection_refused(injection, loaded->manifest, parts, part);
            if (refused.empty() && part.failed)
                refused = "Frame with ID " + std::to_string(part.frame) + " is showing error page";
            if (!refused.empty()) {
                injection.answer->fail(refused);
                return;
            }
        }
    }
    if (injection.all_frames) {
        for (PagePart const& part : parts) {
            bool below = !chrome;
            for (PagePart const* at = &part; !below && at->frame != 0;) {
                below = std::any_of(chosen.begin(), chosen.end(), [&](PagePart const& one) { return one.frame == at->parent; });
                auto const above = std::find_if(parts.begin(), parts.end(), [&](PagePart const& one) { return one.frame == at->parent; });
                if (above == parts.end())
                    break;
                at = &*above;
            }
            if (below && !part.failed && injection_refused(injection, loaded->manifest, parts, part).empty())
                choose(part);
        }
    }
    if (!chrome) {
        std::erase_if(chosen, [&](PagePart const& part) { return part.failed || !injection_refused(injection, loaded->manifest, parts, part).empty(); });
        if (chosen.empty()) {
            bool const one = frames.size() == 1 && frames.front() == 0;
            injection.answer->fail(std::string("Missing host permission for the tab") + (one ? "" : " or frames"));
            return;
        }
    }
    if (!injection.sheets.empty() || injection.scripts.empty()) {
        for (PagePart const& part : chosen) {
            for (dom::Document::HostSheet const& sheet : injection.sheets) {
                if (injection.sheets_off)
                    take_host_sheet(*part.realm, sheet);
                else
                    put_host_sheet(*part.realm, sheet, !chrome);
            }
        }
        if (timeline_on()) {
            for (PagePart const& part : chosen) {
                timeline(timeline_place(injection.tab, part.frame, part.document),
                    std::to_string(injection.sheets.size()) + (injection.sheets_off ? " style sheets taken off by " : " style sheets put in by ") + injection.extension.substr(0, 12));
            }
        }
        injection.answer->result("null");
        return;
    }
    auto const run = std::make_shared<Tab::RunningInjection>();
    run->number = ++injections_made;
    run->tabs_api = injection.tabs_api;
    run->chrome = chrome;
    run->say = [answer = injection.answer](std::string const& result, std::string const& error) {
        if (error.empty())
            answer->result(result);
        else
            answer->fail(error);
    };
    // (Should the page go before all have answered.)
    injection.answer->gone = !chrome ? "The page was left before the script had answered."
        : injection.tabs_api         ? "The tab was closed."
                                     : "Frame with ID 0 was removed.";
    for (PagePart const& part : chosen)
        run->parts.push_back({ part.frame, part.document });
    tab.injections.push_back(run);
    dom::Document const* const document = tab.document.get();
    for (PagePart const& part : chosen) {
        // An earlier one's scripts may have taken this one's document
        // away, or the page.
        Tab* const owner = tab_of(document);
        if (!owner || !owner->realm)
            return;
        std::vector<PagePart> const now = page_parts(*owner);
        if (std::none_of(now.begin(), now.end(), [&](PagePart const& one) { return one.document == part.document && one.realm == part.realm; }))
            continue; // (which was said as it went)
        bindings::Realm& where = injection.main_world
            ? *part.realm
            : content_world(*owner, *installed, loaded, part.frame == 0 ? nullptr : part.realm, part.holder, injection.user_world);
        if (timeline_on()) {
            std::string names;
            for (bindings::Realm::InjectedScript const& script : injection.scripts)
                names += " " + timeline_text(script.name, 200);
            timeline(timeline_place(injection.tab, part.frame, part.document),
                injection.extension.substr(0, 12) + " runs" + names + (injection.main_world ? " in the page's own world" : ""));
        }
        where.run_injected(injection.scripts, !chrome, !(chrome && injection.tabs_api),
            [this, document, number = run->number, in_frame = part.frame](std::string const& result, std::string const& error) {
                if (Tab* const shown = tab_of(document))
                    injection_answered(*shown, number, in_frame, result, error);
            });
    }
}

void Browser::Impl::injection_answered(Tab& tab, std::uint64_t number, std::uint64_t in_frame, std::string const& result, std::string const& error)
{
    auto const place = std::find_if(tab.injections.begin(), tab.injections.end(), [&](auto const& one) { return one->number == number; });
    if (place == tab.injections.end())
        return;
    std::shared_ptr<Tab::RunningInjection> const run = *place;
    for (Tab::RunningInjection::Part& part : run->parts) {
        if (part.frame == in_frame && !part.said) {
            part.said = true;
            part.result = result;
            part.error = error;
        }
    }
    if (std::any_of(run->parts.begin(), run->parts.end(), [](auto const& part) { return !part.said; }))
        return;
    tab.injections.erase(place);
    take_title(tab); // (a script may have named the page, or sent it on)
    say_where();
    // (One document alone that failed is the call's failure; of several,
    // Chrome leaves out the ones that did, and Firefox says of each
    // what it came to — but for the methods of tabs, where the first
    // failure is the call's.)
    Tab::RunningInjection::Part const& first = run->parts.front();
    if (run->chrome ? (run->tabs_api || run->parts.size() == 1) && !first.error.empty() : run->tabs_api) {
        for (Tab::RunningInjection::Part const& part : run->parts) {
            if (!part.error.empty()) {
                run->say({}, part.error);
                return;
            }
        }
    }
    std::string all;
    for (Tab::RunningInjection::Part const& part : run->parts) {
        if (run->chrome && !part.error.empty())
            continue;
        all += all.empty() ? "[" : ",";
        if (run->tabs_api) {
            all += part.result;
            continue;
        }
        all += "{\"frameId\":" + std::to_string(part.frame) + ",\"documentId\":\"" + part.document + "\",";
        all += part.error.empty() ? "\"result\":" + part.result : "\"error\":" + ext::json_quoted(part.error);
        all += "}";
    }
    run->say(all.empty() ? "[]" : all + "]", {});
}

void Browser::Impl::injections_leave_frame(Tab& tab, std::uint64_t in_frame, std::string const& document)
{
    std::vector<std::shared_ptr<Tab::RunningInjection>> const running = tab.injections;
    for (std::shared_ptr<Tab::RunningInjection> const& run : running) {
        for (Tab::RunningInjection::Part const& part : run->parts) {
            if (part.document == document && !part.said) {
                injection_answered(tab, run->number, in_frame, {},
                    run->chrome && run->tabs_api ? "The frame was removed." : "Frame with ID " + std::to_string(in_frame) + " was removed.");
                break;
            }
        }
    }
}

void Browser::Impl::send_injection(Tab& tab, Injection const& injection)
{
    news::Inject told;
    told.extension = injection.extension;
    for (bindings::Realm::InjectedScript const& one : injection.scripts)
        told.scripts.push_back({ one.source, one.name });
    for (dom::Document::HostSheet const& one : injection.sheets)
        told.sheets.push_back({ one.key, one.text, one.base, one.user, one.ahead });
    told.sheets_off = injection.sheets_off;
    told.main_world = injection.main_world;
    told.user_world = injection.user_world;
    told.tabs_api = injection.tabs_api;
    told.match_blank = injection.match_blank;
    told.all_frames = injection.all_frames;
    told.at_start = injection.at_start;
    told.frames = injection.frames;
    told.documents = injection.documents;
    told.tab = injection.tab;
    told.pressed_for = injection.pressed_for;
    told.to = injection.answer->to;
    told.reply = injection.answer->reply;
    tab.injections_sent[told.reply] = injection.answer;
    await_reply(tab, told.to, told.reply);
    tell_page(tab, told);
}

void Browser::Impl::hear_injection(news::Inject told)
{
    Injection injection;
    injection.extension = std::move(told.extension);
    for (news::Inject::Script& one : told.scripts)
        injection.scripts.push_back({ std::move(one.source), std::move(one.name) });
    for (news::Inject::Sheet& one : told.sheets)
        injection.sheets.push_back({ std::move(one.key), std::move(one.text), std::move(one.base), one.user, one.ahead });
    injection.sheets_off = told.sheets_off;
    injection.main_world = told.main_world;
    injection.user_world = std::move(told.user_world);
    injection.tabs_api = told.tabs_api;
    injection.match_blank = told.match_blank;
    injection.all_frames = told.all_frames;
    injection.at_start = told.at_start;
    injection.frames = std::move(told.frames);
    injection.documents = std::move(told.documents);
    injection.tab = told.tab;
    injection.pressed_for = std::move(told.pressed_for);
    injection.answer = std::make_shared<PageAnswer>();
    injection.answer->store = extensions;
    injection.answer->away = window_away();
    injection.answer->to = told.to;
    injection.answer->reply = told.reply;
    ask_shell(asks::InjectionTaken { told.reply });
    run_injection(tabs.front(), injection);
}

void Browser::Impl::run_waiting_injections(Tab& tab, bool at_start_alone)
{
    std::vector<Injection> ready;
    std::vector<Injection> later;
    for (Injection& one : tab.injections_waiting)
        (at_start_alone && !one.at_start ? later : ready).push_back(std::move(one));
    tab.injections_waiting = std::move(later);
    dom::Document const* const document = tab.document.get();
    for (Injection const& one : ready) {
        Tab* const owner = tab_of(document);
        if (!owner)
            return;
        run_injection(*owner, one);
    }
}

void Browser::Impl::answer_extension_call(std::uint64_t caller, std::uint64_t reply, std::string const& method, std::string const& args_json)
{
    hear_wheres(); // what the caller was told by a page, the shell knows too
    ext::ApiAnswer const answer = extension_shell_call(caller, method, args_json);
    if (pending_offscreen) {
        // The document just asked for answers when it has loaded.
        pending_offscreen.reset();
        for (SidePage& page : side_pages) {
            if (page.offscreen && page.asked_by == caller && page.reply == 0)
                page.reply = reply;
        }
        return;
    }
    if (pending_flow) {
        // The sign-in just begun answers when it ends.
        for (AuthFlow& flow : auth_flows) {
            if (flow.number == *pending_flow)
                flow.reply = reply;
        }
        pending_flow.reset();
        return;
    }
    if (pending_access) {
        // The question just put to the reader answers when they do.
        pending_access = false;
        access_asks.back().reply = reply;
        return;
    }
    if (pending_frames) {
        FramesQuery query = std::move(*pending_frames);
        pending_frames.reset();
        query.reply = reply;
        for (Tab& tab : tabs) {
            if (tab.id != pending_frames_tab)
                continue;
            if (engine_of(tab)) {
                await_reply(tab, query.to, query.reply);
                tell_page(tab, news::FramesAsked { query.frame, query.document, query.one, query.chrome, query.tab, query.to, query.reply });
            } else {
                answer_frames(tab, query);
            }
            return;
        }
        extensions->bus().post(caller, "{\"type\":\"reply\",\"id\":" + std::to_string(reply) + ",\"result\":null}");
        return;
    }
    // An injection is answered by the page it goes to.
    if (pending_injection) {
        Injection injection = std::move(*pending_injection);
        pending_injection.reset();
        injection.answer->reply = reply;
        for (Tab& tab : tabs) {
            if (tab.id != pending_injection_tab)
                continue;
            if (engine_of(tab))
                send_injection(tab, injection);
            else
                run_injection(tab, injection);
            return;
        }
        injection.answer->fail("The tab was closed.");
        return;
    }
    std::string event = "{\"type\":\"reply\",\"id\":" + std::to_string(reply);
    if (!answer.error.empty())
        event += ",\"error\":" + ext::json_quoted(answer.error);
    else
        event += ",\"result\":" + (answer.json.empty() ? std::string("null") : answer.json);
    extensions->bus().post(caller, event + "}");
}

std::vector<Browser::Impl::TabSeen> Browser::Impl::tabs_now()
{
    std::vector<TabSeen> now;
    for (Tab& tab : tabs) {
        TabSeen one;
        one.id = tab_id(tab);
        one.window = tab.window;
        if (HistoryEntry const* const entry = tab.current()) {
            one.url = page_address(*entry).serialize();
            one.title = entry->title;
        }
        if (tab.favicon)
            one.icon = tab.favicon_key;
        one.zoom = zoom_told(tab);
        one.loading = tab_loading(tab);
        one.pinned = tab.pinned;
        one.private_tab = is_private(tab.container);
        one.highlighted = tab.highlighted || one.id == front_of_window(tab.window);
        one.may_discard = tab.may_discard;
        one.loads = tab.loads_begun;
        for (TabSeen const& earlier : tabs_seen) {
            if (earlier.id == one.id)
                one.commit_told = earlier.commit_told;
        }
        now.push_back(std::move(one));
    }
    return now;
}

Browser::Impl::WindowsSeen Browser::Impl::windows_now()
{
    WindowsSeen now;
    for (std::uint32_t const window : extension_windows())
        now.fronts[window] = front_of_window(window);
    now.focused = window_active ? focused_window() : 0;
    return now;
}

bool Browser::Impl::extension_tabs_news()
{
    if (engine_self || extensions->bus().empty())
        return false;
    return !tab_moves.empty() || tabs_now() != tabs_seen || windows_now() != windows_seen;
}

// What both browsers call a download the server answered with an error.
static std::string refusal_reason(int status)
{
    if (status == 204 || status == 205 || status == 404)
        return "SERVER_BAD_CONTENT";
    if (status == 403)
        return "SERVER_FORBIDDEN";
    if (status == 401 || status == 402 || status == 407)
        return "SERVER_UNAUTHORIZED";
    return status >= 400 ? "SERVER_FAILED" : "NETWORK_FAILED";
}

std::string Browser::Impl::download_item(DownloadEntry const& entry)
{
    auto const moment = [](std::int64_t seconds) {
        std::time_t const at = static_cast<std::time_t>(seconds);
        std::tm parts {};
#if defined(_WIN32)
        gmtime_s(&parts, &at);
#else
        gmtime_r(&at, &parts);
#endif
        char text[32];
        std::strftime(text, sizeof text, "%Y-%m-%dT%H:%M:%S.000Z", &parts);
        return std::string(text);
    };
    bool const over = entry.state == DownloadState::Done;
    bool const stopped = entry.state == DownloadState::Failed || entry.state == DownloadState::Canceled;
    std::string const where = !entry.path.empty() ? entry.path : !entry.destination.empty() ? entry.destination : entry.file_name;
    std::string out = "{\"id\":" + std::to_string(entry.id) + ",\"url\":" + ext::json_quoted(entry.url) + ",\"finalUrl\":" + ext::json_quoted(entry.url)
        + ",\"referrer\":" + ext::json_quoted(entry.referrer) + ",\"filename\":" + ext::json_quoted(where)
        + ",\"incognito\":" + (is_private(entry.container) ? "true" : "false") + ",\"danger\":\"safe\""
        + ",\"mime\":" + ext::json_quoted(entry.content_type) + ",\"startTime\":" + ext::json_quoted(moment(entry.time))
        + ",\"state\":" + (over ? "\"complete\"" : stopped ? "\"interrupted\"" : "\"in_progress\"")
        + ",\"paused\":" + (entry.state == DownloadState::Paused ? "true" : "false")
        + ",\"canResume\":" + (entry.state == DownloadState::Paused || (entry.state == DownloadState::Failed && entry.ranges) ? "true" : "false")
        + ",\"bytesReceived\":" + std::to_string(entry.bytes) + ",\"totalBytes\":" + std::to_string(over ? entry.bytes : entry.total == 0 ? 0 : entry.total)
        + ",\"fileSize\":" + std::to_string(over ? entry.bytes : entry.total) + ",\"exists\":" + (stopped || entry.missing ? "false" : "true");
    if (over)
        out += ",\"endTime\":" + ext::json_quoted(moment(entry.time));
    if (stopped)
        out += std::string(",\"error\":") + (entry.state == DownloadState::Canceled ? "\"USER_CANCELED\"" : ext::json_quoted(refusal_reason(entry.refused)));
    return out + "}";
}

void Browser::Impl::tell_extensions_of_downloads()
{
    if (engine_self || !download_list || download_list->changes() == downloads_told)
        return;
    bool const first = downloads_told == ~std::uint64_t { 0 };
    downloads_told = download_list->changes();
    std::vector<DownloadEntry> const now = download_list->entries();
    std::vector<std::string> events;
    auto const event = [&](std::string_view name, std::string const& args) {
        events.push_back("{\"type\":\"event\",\"name\":\"downloads." + std::string(name) + "\",\"args\":[" + args + "]}");
    };
    auto const state_name = [](DownloadState state) {
        return state == DownloadState::Done ? "complete" : state == DownloadState::Failed || state == DownloadState::Canceled ? "interrupted" : "in_progress";
    };
    std::map<std::uint64_t, DownloadSeen> seen;
    for (auto entry = now.rbegin(); entry != now.rend(); ++entry) {
        seen[entry->id] = DownloadSeen { entry->state, entry->path };
        auto before = downloads_as_told.find(entry->id);
        if (before == downloads_as_told.end()) {
            if (first)
                continue;
            // One that is over before it was told of is told as it began,
            // and then that it ended: an extension waits for the change.
            DownloadEntry began = *entry;
            if (state_name(entry->state) != std::string_view("in_progress"))
                began.state = DownloadState::Downloading;
            event("onCreated", download_item(began));
            before = downloads_as_told.emplace(entry->id, DownloadSeen { began.state, began.path }).first;
        }
        std::string delta;
        if (state_name(before->second.state) != std::string_view(state_name(entry->state))) {
            delta += std::string(",\"state\":{\"previous\":\"") + state_name(before->second.state) + "\",\"current\":\"" + state_name(entry->state) + "\"}";
            JsonValue const item = *JsonValue::parse(download_item(*entry));
            for (std::string_view const name : { "endTime", "error" }) {
                if (JsonValue const* const value = item.get(name); value && value->is_string())
                    delta += ",\"" + std::string(name) + "\":{\"current\":" + ext::json_quoted(value->as_string()) + "}";
            }
        }
        if ((before->second.state == DownloadState::Paused) != (entry->state == DownloadState::Paused)) {
            delta += std::string(",\"paused\":{\"previous\":") + (before->second.state == DownloadState::Paused ? "true" : "false")
                + ",\"current\":" + (entry->state == DownloadState::Paused ? "true" : "false") + "}";
        }
        if (before->second.path != entry->path && !entry->path.empty())
            delta += ",\"filename\":{\"previous\":" + ext::json_quoted(before->second.path) + ",\"current\":" + ext::json_quoted(entry->path) + "}";
        if (!delta.empty())
            event("onChanged", "{\"id\":" + std::to_string(entry->id) + delta + "}");
    }
    for (auto const& [id, was] : downloads_as_told) {
        if (!seen.contains(id))
            event("onErased", std::to_string(id));
    }
    downloads_as_told = std::move(seen);
    if (events.empty() || extensions->bus().empty())
        return;
    auto const hears = [](ext::Context const& context) { return context.kind != ext::ContextKind::Content; };
    for (ext::Installed const& installed : extensions->list()) {
        std::shared_ptr<ext::Loaded const> const extension = installed.enabled ? extensions->open(installed.id) : nullptr;
        if (!extension || !extension->manifest.asks_for("downloads"))
            continue;
        for (std::string const& one : events)
            extensions->bus().post_all(installed.id, one, hears);
    }
}

void Browser::Impl::tell_extensions_of_tabs()
{
    if (engine_self)
        return;
    std::vector<TabSeen> now = tabs_now();
    WindowsSeen const windows = windows_now();
    std::vector<TabMoved> const moves = std::exchange(tab_moves, {});
    if (now == tabs_seen && windows == windows_seen && moves.empty())
        return;
    std::vector<TabSeen> const before = tabs_seen;
    WindowsSeen const windows_before = std::exchange(windows_seen, windows);
    auto const earlier_of = [&before](std::uint64_t id) {
        return std::find_if(before.begin(), before.end(), [id](TabSeen const& one) { return one.id == id; });
    };
    // What each tab's load has come to since: that a document is there
    // is said once a load, with its address or without.
    struct Step {
        bool began = false; // a load began
        bool committed = false; // its document is there
        bool finished = false;
        bool went = false; // to another address
    };
    std::vector<Step> steps;
    for (TabSeen& one : now) {
        Step step;
        auto const was = earlier_of(one.id);
        // (A tab that is new was empty and loading, whatever it is by now.)
        bool const was_loading = was == before.end() || was->loading;
        std::uint64_t const loads = was == before.end() ? 0 : was->loads;
        step.went = was == before.end() ? one.url != "about:blank" : was->url != one.url;
        bool const again = one.loads != loads;
        step.began = (one.loading && !was_loading) || again;
        if (step.began || was == before.end())
            one.commit_told = false;
        step.finished = !one.loading && (was_loading || again || step.went);
        step.committed = step.went || (step.finished && !one.commit_told);
        if (step.committed)
            one.commit_told = true;
        steps.push_back(step);
    }
    tabs_seen = now;
    // What the sender of a message is told to be in: its tab as it is
    // now, whichever extension hears it.
    for (TabSeen const& gone : before) {
        if (std::none_of(now.begin(), now.end(), [&](TabSeen const& one) { return one.id == gone.id; }))
            extensions->bus().tab_is(gone.id, {}, {});
    }
    for (Tab& tab : tabs) {
        auto const all = [](net::Url const&) { return true; };
        extensions->bus().tab_is(tab_id(tab), tab_json_as(tab, true, false, std::nullopt, all), tab_json_as(tab, false, true, std::nullopt, all));
    }
    std::set<std::uint32_t> const closing = std::exchange(windows_closing, {});
    for (auto made = windows_made.begin(); made != windows_made.end();)
        made = windows.fronts.contains(made->first) ? std::next(made) : windows_made.erase(made);
    if (extensions->bus().empty())
        return;
    auto const hears = [](ext::Context const& context) { return context.kind != ext::ContextKind::Content; };
    for (ext::Installed const& installed : extensions->list()) {
        if (!installed.enabled || extensions->bus().contexts(installed.id).empty())
            continue;
        std::shared_ptr<ext::Loaded const> const extension = extensions->open(installed.id);
        if (!extension)
            continue;
        bool const chrome = installed.flavor == ext::Flavor::Chrome;
        auto const raise = [&](std::string_view name, std::string const& args) {
            extensions->bus().post_all(installed.id, "{\"type\":\"event\",\"name\":\"" + std::string(name) + "\",\"args\":[" + args + "]}", hears);
        };
        auto const tab_of_id = [&](std::uint64_t id) -> Tab* {
            for (Tab& tab : tabs) {
                if (tab.id == id)
                    return &tab;
            }
            return nullptr;
        };
        for (auto const& [window, front] : windows.fronts) {
            Tab* const tab = tab_of_id(front);
            if (!windows_before.fronts.contains(window) && tab && extension_sees(installed, *tab))
                raise("windows.onCreated", window_json(*extension, window, false));
        }
        for (TabSeen const& gone : before) {
            if (!installed.works_in(gone.private_tab) || std::any_of(now.begin(), now.end(), [&](TabSeen const& one) { return one.id == gone.id; }))
                continue;
            raise("tabs.onRemoved", std::to_string(gone.id) + ",{\"windowId\":" + std::to_string(gone.window) + ",\"isWindowClosing\":"
                    + (closing.contains(gone.window) ? "true" : "false") + "}");
        }
        for (std::size_t i = 0; i < now.size(); ++i) {
            TabSeen const& one = now[i];
            Step const& step = steps[i];
            Tab* const tab = tab_of_id(one.id);
            if (!tab || !installed.works_in(one.private_tab))
                continue;
            auto const was = earlier_of(one.id);
            bool const made = was == before.end();
            if (made)
                raise("tabs.onCreated", tab_json(*tab, *extension, one.loading || one.loads > 0));
            std::optional<net::Url> const url = net::parse_url(one.url);
            bool const known = url && may_know(*extension, *url);
            auto const changed = [&](std::string const& change, bool loading) {
                raise("tabs.onUpdated", std::to_string(one.id) + ",{" + change + "}," + tab_json(*tab, *extension, loading));
            };
            // Loading, with the address once its document is there; what
            // else is new of it; complete: the order a listener waiting
            // for a page to finish counts on. (Firefox says a load as it
            // begins, too.)
            if (step.began && !chrome && !made)
                changed("\"status\":\"loading\"", true);
            if (step.committed)
                changed("\"status\":\"loading\"" + (step.went && known ? ",\"url\":" + ext::json_quoted(told_address(chrome, *url)) : std::string()), true);
            if ((made || was->icon != one.icon) && known && !one.icon.empty())
                changed("\"favIconUrl\":" + ext::json_quoted(one.icon), one.loading);
            if ((made || was->title != one.title) && known && !one.title.empty())
                changed("\"title\":" + ext::json_quoted(one.title), one.loading || step.finished);
            if (step.finished)
                changed("\"status\":\"complete\"", false);
            if (made)
                continue;
            if (was->pinned != one.pinned)
                changed(std::string("\"pinned\":") + (one.pinned ? "true" : "false"), one.loading);
            if (was->may_discard != one.may_discard)
                changed(std::string("\"autoDiscardable\":") + (one.may_discard ? "true" : "false"), one.loading);
            if (was->zoom != one.zoom) {
                raise("tabs.onZoomChange", "{\"tabId\":" + std::to_string(one.id) + ",\"oldZoomFactor\":" + was->zoom + ",\"newZoomFactor\":" + one.zoom
                        + ",\"zoomSettings\":" + zoom_settings_json(*tab) + "}");
            }
        }
        for (TabMoved const& move : moves) {
            Tab* const tab = tab_of_id(move.id);
            if (!tab || !extension_sees(installed, *tab) || earlier_of(move.id) == before.end())
                continue;
            std::string const which = std::to_string(move.id);
            if (move.from_window == move.to_window) {
                raise("tabs.onMoved", which + ",{\"windowId\":" + std::to_string(move.to_window) + ",\"fromIndex\":" + std::to_string(move.from)
                        + ",\"toIndex\":" + std::to_string(move.to) + "}");
            } else {
                raise("tabs.onDetached", which + ",{\"oldWindowId\":" + std::to_string(move.from_window) + ",\"oldPosition\":" + std::to_string(move.from) + "}");
                raise("tabs.onAttached", which + ",{\"newWindowId\":" + std::to_string(move.to_window) + ",\"newPosition\":" + std::to_string(move.to) + "}");
            }
        }
        for (auto const& [window, front] : windows.fronts) {
            Tab* const tab = tab_of_id(front);
            if (!tab || !extension_sees(installed, *tab))
                continue;
            std::string const in = ",\"windowId\":" + std::to_string(window);
            auto const earlier = windows_before.fronts.find(window);
            if (earlier == windows_before.fronts.end() || earlier->second != front) {
                std::string details = "{\"tabId\":" + std::to_string(front) + in;
                if (!chrome && earlier != windows_before.fronts.end() && earlier->second != 0)
                    details += ",\"previousTabId\":" + std::to_string(earlier->second);
                raise("tabs.onActivated", details + "}");
            }
            std::string chosen;
            std::string chosen_before;
            for (TabSeen const& one : now) {
                if (one.window == window && one.highlighted)
                    chosen += (chosen.empty() ? "" : ",") + std::to_string(one.id);
            }
            for (TabSeen const& one : before) {
                if (one.window == window && one.highlighted)
                    chosen_before += (chosen_before.empty() ? "" : ",") + std::to_string(one.id);
            }
            if (chosen != chosen_before)
                raise("tabs.onHighlighted", "{\"tabIds\":[" + chosen + "]" + in + "}");
        }
        for (auto const& [window, front] : windows_before.fronts) {
            if (!windows.fronts.contains(window))
                raise("windows.onRemoved", std::to_string(window));
        }
        if (windows.focused != windows_before.focused)
            raise("windows.onFocusChanged", windows.focused == 0 ? std::string("-1") : std::to_string(windows.focused));
    }
}

bool Browser::Impl::extension_events_waiting() const
{
    return std::any_of(tabs.begin(), tabs.end(), [](Tab const& tab) {
        if (!tab.realm)
            return false;
        if (tab.extension_member && tab.extension_member->store->bus().waiting(tab.extension_member->id))
            return true;
        return std::any_of(tab.content_worlds.begin(), tab.content_worlds.end(),
            [](Tab::ContentWorld const& content) { return content.member && content.member->store->bus().waiting(content.member->id); });
    });
}

std::function<void()> Browser::Impl::extension_waker() const
{
    if (engine_weak.expired())
        return wake_window;
    return [weak = engine_weak] {
        if (std::shared_ptr<Engine> const engine = weak.lock()) {
            {
                std::lock_guard<std::mutex> const lock(engine->mutex);
                engine->poked = true;
            }
            engine->wake.notify_one();
        }
    };
}

std::shared_ptr<PageAway> const& Browser::Impl::window_away() const
{
    static std::shared_ptr<PageAway> const none;
    return engine_self ? engine_self->away : none;
}

std::shared_ptr<Browser::Impl::ExtensionMember> Browser::Impl::join_extensions(ext::Context joining)
{
    joining.id = extensions->bus().join(joining, extension_waker());
    if (std::shared_ptr<PageAway> const& window = window_away())
        window->extension_joins(joining);
    return std::make_shared<ExtensionMember>(extensions, joining.id, window_away());
}

void Browser::Impl::ExtensionMember::leave_window()
{
    if (away)
        away->extension_leaves(id);
}

ext::ApiAnswer Browser::Impl::call_as(ExtensionMember const& member, std::string_view method, std::string_view arguments)
{
    return member.away ? member.away->extension_calls(member.id, method, arguments) : ext::answer_call(*member.store, member.id, method, arguments);
}

void Browser::Impl::reply_to_extension(ext::Store& store, PageAway* away, std::uint64_t to, std::uint64_t reply, bool failed, std::string const& is)
{
    if (away)
        away->extension_reply({ to, reply, failed, is });
    else
        store.bus().post(to, "{\"type\":\"reply\",\"id\":" + std::to_string(reply) + (failed ? ",\"error\":" + ext::json_quoted(is) : ",\"result\":" + is) + "}");
}

void Browser::Impl::await_reply(Tab& tab, std::uint64_t to, std::uint64_t reply)
{
    Engine* const engine = tab.engine.get();
    if (!engine || !engine->line)
        return;
    std::lock_guard<std::mutex> const lock(engine->mutex);
    engine->replies_awaited.emplace(to, reply);
}

std::shared_ptr<Browser::Impl::ExtensionMember> Browser::Impl::dress_extension_page(Tab& tab, bindings::HostHooks& hooks, net::Url const& page_url, net::Url const& origin,
    dom::Element const* holder)
{
    if (!ext::is_extension_scheme(origin.scheme))
        return nullptr;
    std::optional<ext::Installed> const installed = extensions->find_host(origin.host);
    // (In a frame of a private tab's page, only one the reader let into those.)
    bool const works = installed && (holder ? installed->works_in(is_private(tab.container)) : installed->enabled);
    std::shared_ptr<ext::Loaded const> const loaded = works ? extensions->open(installed->id) : nullptr;
    if (!loaded || installed->scheme() != origin.scheme)
        return nullptr;
    ext::Manifest const& manifest = loaded->manifest;
    bindings::ExtensionContext context;
    context.id = installed->id;
    context.base_address = installed->base_address();
    context.redirect_address = ext::identity_redirect_address(installed->id, installed->flavor == ext::Flavor::Firefox);
    context.manifest_json = ext::manifest_json_text(loaded->package.read_text("manifest.json").value_or("{}"));
    context.ui_locale = loaded->messages.ui_locale();
    context.private_tab = is_private(tab.container);
    context.private_allowed = installed->private_allowed;
    context.testing = extensions->testing();
    bool const background = !holder && tab.side && !tab.panel && !tab.offscreen && tab.flow == 0;
    context.background = background;
    context.service_worker = background && !manifest.background.service_worker.empty()
        && (manifest.background.scripts.empty() || installed->flavor == ext::Flavor::Chrome);
    context.view = tab.panel ? (tab.docked ? "sidebar" : "popup") : tab.side ? "" : "tab";
    context.tab = tab.side ? 0 : tab_id(tab);
    ext::Context joining;
    joining.extension = installed->id;
    joining.kind = background ? ext::ContextKind::Background : ext::ContextKind::Page;
    joining.tab = tab.side ? 0 : tab_id(tab);
    joining.frame = holder ? frame_number(tab, *holder) : 0;
    joining.offscreen = tab.offscreen;
    joining.url = page_url.serialize();
    // (A frame's document is named once it is there: Bus::name_document.)
    if (!holder && !context.service_worker)
        joining.document = tab.document_id;
    joining.private_tab = context.private_tab;
    std::shared_ptr<ExtensionMember> const member = join_extensions(std::move(joining));
    hooks.extension = [context] { return std::optional<bindings::ExtensionContext>(context); };
    hooks.extension_message = [loaded](std::string_view name, std::vector<std::string> const& substitutions) {
        return loaded->messages.get(name, substitutions);
    };
    hooks.extension_frame = frame_of_document(tab.document.get());
    hooks.extension_host_access = [store = extensions, id = installed->id](net::Url const& target) {
        return (target.scheme == "http" || target.scheme == "https") && store->may_reach(id, target);
    };
    hooks.extension_call = [this, member, document = tab.document.get()](std::string_view method, std::string_view arguments) {
        say_where();
        say_tab_shown(document);
        if (!member->away && ext::is_shell_method(method)) {
            // The shell's to answer, on its own thread and in its
            // own turn; the answer comes back as a reply.
            std::uint64_t const reply = member->store->bus().new_id();
            note_call(*member->store, member->id, method, arguments, { "null", {}, reply });
            ask_of_shell(asks::ExtensionCall { member->id, reply, std::string(method), std::string(arguments) });
            return bindings::ExtensionAnswer { "null", {}, reply };
        }
        ext::ApiAnswer answer = call_as(*member, method, arguments);
        note_call(*member->store, member->id, method, arguments, answer);
        return bindings::ExtensionAnswer { std::move(answer.json), std::move(answer.error), answer.pending };
    };
    return member;
}

// HostHooks::extension_frame for the scripts of one page.
std::function<std::pair<std::int64_t, std::string>(dom::Element const*)> Browser::Impl::frame_of_document(dom::Document const* page)
{
    return [this, page](dom::Element const* holder) -> std::pair<std::int64_t, std::string> {
        Tab* const tab = tab_of(page);
        if (tab == nullptr)
            return { -1, {} };
        if (holder == nullptr)
            return { 0, tab->document_id };
        auto const numbered = tab->frame_numbers.find(holder);
        if (numbered == tab->frame_numbers.end())
            return { -1, {} };
        auto const shown = tab->frames_seen.find(numbered->second);
        return { static_cast<std::int64_t>(numbered->second), shown == tab->frames_seen.end() ? std::string() : shown->second.document_id };
    };
}

bindings::Realm& Browser::Impl::content_world(Tab& tab, ext::Installed const& installed, std::shared_ptr<ext::Loaded const> const& loaded,
    bindings::Realm* inner, dom::Element const* holder, std::optional<std::string> const& user_world)
{
    // A document has room for ten of an extension's user script worlds:
    // what is for another runs in the default one.
    std::string const users = installed.id + "/user/";
    std::string named = user_world ? users + *user_world : installed.id;
    if (user_world && !user_world->empty() && !user_world->starts_with("_")) {
        auto const of_users = [&](Tab::ContentWorld const& content) { return content.frame == inner && content.extension.starts_with(users); };
        bool const there = std::any_of(tab.content_worlds.begin(), tab.content_worlds.end(),
            [&](Tab::ContentWorld const& content) { return of_users(content) && content.extension == named; });
        if (!there && std::count_if(tab.content_worlds.begin(), tab.content_worlds.end(), of_users) >= 10)
            return content_world(tab, installed, loaded, inner, holder, std::string());
    }
    for (Tab::ContentWorld const& content : tab.content_worlds) {
        if (content.extension == named && content.frame == inner)
            return *content.world;
    }
    // Over the page's own document, or over a inner's: each a sender of
    // its own, known by its inner's number.
    bindings::Realm& over = inner ? *inner : *tab.realm;
    ext::Context joining;
    joining.extension = installed.id;
    joining.kind = ext::ContextKind::Content;
    joining.tab = tab_id(tab);
    joining.frame = inner && holder ? frame_number(tab, *holder) : 0;
    joining.url = inner ? inner->url().serialize() : tab.content_url.serialize();
    joining.origin = over.origin_text();
    auto const seen = tab.frames_seen.find(joining.frame);
    joining.document = joining.frame == 0 || seen == tab.frames_seen.end() ? tab.document_id : seen->second.document_id;
    joining.private_tab = is_private(tab.container);
    joining.user_script = user_world.has_value();
    if (timeline_on()) {
        timeline(timeline_place(joining.tab, joining.frame, joining.document),
            "a world is made for " + named.substr(0, 12) + (user_world ? " (user scripts, \"" + *user_world + "\")" : "") + " over " + timeline_text(joining.url, 200));
    }
    // One that may not send messages is sent none, and is no one's to ask.
    bool const speaks = !user_world || extensions->scripts().user_messaging(installed.id, *user_world);
    std::shared_ptr<ExtensionMember> const member = speaks
        ? join_extensions(std::move(joining))
        : nullptr;
    bindings::ExtensionContext context;
    context.user_script = user_world.has_value();
    // (A script of Firefox's sees past its view of the page without the API.)
    context.alone = !speaks;
    bool const sees_past = !speaks && installed.flavor == ext::Flavor::Firefox;
    context.id = installed.id;
    context.base_address = installed.base_address();
    context.redirect_address = ext::identity_redirect_address(installed.id, installed.flavor == ext::Flavor::Firefox);
    context.manifest_json = ext::manifest_json_text(loaded->package.read_text("manifest.json").value_or("{}"));
    context.ui_locale = loaded->messages.ui_locale();
    context.private_tab = is_private(tab.container);
    context.private_allowed = installed.private_allowed;
    context.testing = extensions->testing();
    context.content = true;
    auto const stops = tab.extension_stops.find(installed.id);
    std::string const realm_name = stops == tab.extension_stops.end() ? named : named + "#" + std::to_string(stops->second);
    bindings::Realm& world = over.world(realm_name, [&] {
        bindings::HostHooks hooks = over.hooks();
        // (frame_point stays: a frame the script puts in the page is one of
        // the page's, with its own place among the extensions' parts.)
        hooks.before_scripts = nullptr;
        hooks.content_loaded = nullptr;
        hooks.policy = nullptr; // the page's policy is over the page's scripts
        // The same extension's world over a frame that a script of this
        // one reaches, by the page's tree.
        hooks.world_over = [this, document = tab.document.get(), id = installed.id, user_world](bindings::Realm& reached) -> bindings::Realm* {
            Tab* const owner = tab_of(document);
            std::optional<ext::Installed> const known = extensions->find(id);
            if (!owner || !owner->realm || !known)
                return nullptr;
            std::shared_ptr<ext::Loaded const> const package = extensions->open(id);
            if (!package)
                return nullptr;
            if (&reached == owner->realm.get())
                return &content_world(*owner, *known, package, nullptr, nullptr, user_world);
            for (auto const& [number, shown] : owner->frames_seen) {
                if (shown.realm == &reached)
                    return &content_world(*owner, *known, package, &reached, shown.holder, user_world);
            }
            return nullptr;
        };
        hooks.page_judges_inline_scripts = installed.flavor == ext::Flavor::Firefox;
        // The extension's own is over these: since version 3 of the
        // manifest none compiles strings, but in a user script world
        // that the extension lets.
        std::optional<std::string> policy = user_world ? extensions->scripts().user_policy(installed.id, *user_world) : std::nullopt;
        if (!policy && loaded->manifest.manifest_version >= 3)
            policy = "script-src 'self' 'wasm-unsafe-eval'; object-src 'self'";
        if (policy) {
            hooks.world_policy = std::make_shared<net::ContentSecurityPolicy>(net::parse_url(installed.base_address()).value_or(net::Url {}));
            hooks.world_policy->add_header(*policy, false);
        }
        if (!speaks) {
            hooks.extension = sees_past ? std::function([context] { return std::optional<bindings::ExtensionContext>(context); }) : nullptr;
            hooks.extension_message = nullptr;
            hooks.extension_frame = nullptr;
            hooks.extension_call = nullptr;
            return hooks;
        }
        hooks.extension = [context] { return std::optional<bindings::ExtensionContext>(context); };
        hooks.extension_frame = frame_of_document(tab.document.get());
        hooks.extension_message = [loaded](std::string_view name, std::vector<std::string> const& substitutions) {
            return loaded->messages.get(name, substitutions);
        };
        hooks.extension_call = [this, member, document = tab.document.get()](std::string_view method, std::string_view arguments) {
            // (A script in a page has no call that is the shell's.)
            if (method.starts_with("runtime.")) {
                say_where();
                say_tab_shown(document);
            }
            ext::ApiAnswer answer = call_as(*member, method, arguments);
            note_call(*member->store, member->id, method, arguments, answer);
            return bindings::ExtensionAnswer { std::move(answer.json), std::move(answer.error), answer.pending };
        };
        return hooks;
    });
    tab.content_worlds.push_back({ named, member, &world, inner });
    // (A world that may not send messages has `chrome` all the same.)
    if (!speaks && !user_world->starts_with("_"))
        world.run("Object.defineProperty(globalThis, 'chrome', { value: {}, writable: true, configurable: true });", installed.base_address());
    return world;
}

dom::Document::HostSheet Browser::Impl::extension_sheet(ext::Installed const& installed, std::string key, std::string text, std::string const& path, bool user)
{
    bool const chrome = installed.flavor == ext::Flavor::Chrome;
    return { std::move(key), std::move(text), chrome || path.empty() ? std::string() : installed.base_address() + path, user, chrome };
}

void Browser::Impl::note_content_script(Tab& tab, dom::Element const* holder, ext::RunAt when, std::string const& name, bool main_world)
{
    std::uint64_t const in_frame = holder ? frame_number(tab, *holder) : 0;
    auto const seen = tab.frames_seen.find(in_frame);
    timeline(timeline_place(tab_id(tab), in_frame, in_frame == 0 || seen == tab.frames_seen.end() ? tab.document_id : seen->second.document_id),
        std::string("content script at document_") + (when == ext::RunAt::DocumentStart ? "start: " : when == ext::RunAt::DocumentEnd ? "end: " : "idle: ")
            + timeline_text(name, 200) + (main_world ? " in the page's own world" : ""));
}

void Browser::Impl::extension_started_over_page(Tab& tab, std::string const& id)
{
    if (!tab.realm)
        return;
    // (Not where the page's own coming has seen to it since the start.)
    if (!tab.scripted.contains({ id, tab.document_id })) {
        for (ext::RunAt const when : { ext::RunAt::DocumentStart, ext::RunAt::DocumentEnd, ext::RunAt::DocumentIdle })
            run_content_scripts(tab, when, nullptr, nullptr, &id);
    }
    // (By number: a script may take a frame away, or make one, which has
    // the scripts by itself.)
    std::vector<std::uint64_t> numbers;
    for (auto const& [number, seen] : tab.frames_seen) {
        if (!tab.scripted.contains({ id, seen.document_id }))
            numbers.push_back(number);
    }
    for (std::uint64_t const number : numbers) {
        for (ext::RunAt const when : { ext::RunAt::DocumentStart, ext::RunAt::DocumentEnd, ext::RunAt::DocumentIdle }) {
            auto const seen = tab.frames_seen.find(number);
            if (!tab.realm || seen == tab.frames_seen.end() || seen->second.realm == nullptr || seen->second.failed)
                break;
            run_content_scripts(tab, when, seen->second.realm, seen->second.holder, &id);
        }
    }
    refresh_page(tab);
}

void Browser::Impl::extension_stopped_over_page(Tab& tab, std::string const& id)
{
    std::erase_if(tab.scripted, [&id](std::pair<std::string, std::string> const& one) { return one.first == id; });
    std::string const users = id + "/user/";
    bool any = false;
    for (Tab::ContentWorld& content : tab.content_worlds) {
        if (content.extension != id && !content.extension.starts_with(users))
            continue;
        any = true;
        content.extension = "stopped/" + content.extension;
        if (content.member)
            extensions->bus().leave(content.member->id);
    }
    if (any)
        ++tab.extension_stops[id];
}

void Browser::Impl::run_content_scripts(Tab& tab, ext::RunAt when, bindings::Realm* inner, dom::Element const* holder, std::string const* only)
{
    if (!tab.realm || tab.side)
        return;
    net::Url const url = inner ? inner->url() : tab.content_url;
    // A inner the page wrote itself (about:blank, srcdoc) has no address
    // to be chosen by: it is its page's, for a script that asks for such.
    bool const written = inner != nullptr && url.scheme == "about";
    // One made of a data: or a blob: address is its page's for a script that
    // asks for those as well (match_origin_as_fallback).
    bool const made = inner != nullptr && (url.scheme == "data" || url.scheme == "blob");
    // An empty tab is no site's: in Firefox a script for every site that asks
    // for such documents runs there too.
    bool const empty = inner == nullptr && is_about_blank(url);
    if (!written && !made && !empty && !is_web_scheme(url.scheme) && url.scheme != "file")
        return;
    bool const by_page = written || made;
    auto const fits = [&](ext::ContentScript const& script, bool firefox, auto const& applies) {
        if (empty) {
            auto const all_of = [&](std::string_view scheme) {
                return std::any_of(script.matches.begin(), script.matches.end(), [scheme](ext::MatchPattern const& one) {
                    return one.covers_all_hosts() && (one.is_all_urls() || one.path() == "/*") && one.matches(*net::parse_url(std::string(scheme) + "://a.test/"));
                });
            };
            return firefox && (script.match_about_blank || script.match_origin_as_fallback) && script.include_globs.empty() && all_of("http") && all_of("https");
        }
        if (!by_page)
            return applies(url, inner == nullptr);
        return (script.match_origin_as_fallback || (written && script.match_about_blank)) && applies(tab.content_url, false);
    };
    bool const private_tab = is_private(tab.container);
    auto const numbered = holder ? tab.frames_seen.find(frame_number(tab, *holder)) : tab.frames_seen.end();
    std::string const document = holder && numbered != tab.frames_seen.end() ? numbered->second.document_id : tab.document_id;
    for (ext::Installed const& installed : extensions->list()) {
        if (!installed.works_in(private_tab) || (only != nullptr && installed.id != *only))
            continue;
        if (when == ext::RunAt::DocumentStart)
            tab.scripted.insert({ installed.id, document });
        std::shared_ptr<ext::Loaded const> const loaded = extensions->open(installed.id);
        if (!loaded)
            continue;
        // A file that several of the manifest's entries name for this
        // document is put into it once at each point, as both browsers
        // do: the entries share their common files, which declare
        // names that cannot be declared twice.
        std::set<std::pair<bool, std::string>> put; // (in the page's own world, the path)
        for (ext::ContentScript const& script : loaded->manifest.content_scripts) {
            if (!tab.realm)
                return; // a script sent the page elsewhere
            if (!fits(script, installed.flavor == ext::Flavor::Firefox, [&](net::Url const& at, bool top) { return script.applies_to(at, top); }))
                continue;
            if (when == ext::RunAt::DocumentStart) {
                for (std::string const& path : script.css) {
                    std::optional<std::string> const text = put.insert({ false, "css:" + path }).second ? loaded->package.read_text(path) : std::nullopt;
                    if (!text)
                        continue;
                    put_host_sheet(inner ? *inner : *tab.realm,
                        extension_sheet(installed, "file:" + installed.base_address() + path, loaded->messages.localize(*text), path, false), false);
                }
            }
            if (script.run_at != when)
                continue;
            for (std::string const& path : script.js) {
                if (!put.insert({ script.world == ext::ScriptWorld::Main, path }).second)
                    continue;
                std::optional<std::string> const source = loaded->package.read_text(path);
                if (!source || !tab.realm)
                    continue;
                bindings::Realm& main = inner ? *inner : *tab.realm;
                bindings::Realm& where = script.world == ext::ScriptWorld::Main ? main : content_world(tab, installed, loaded, inner, holder);
                if (timeline_on())
                    note_content_script(tab, holder, when, installed.base_address() + path, script.world == ext::ScriptWorld::Main);
                where.run(*source, installed.base_address() + path);
            }
        }
        // The scripts it registered while running (ext/Scripts.h), after
        // its manifest's, by the same rules.
        for (ext::RegisteredScript const& registered : extensions->scripts().of(installed.id)) {
            if (!tab.realm)
                return;
            ext::ContentScript const& script = registered.script;
            if (!fits(script, installed.flavor == ext::Flavor::Firefox, [&](net::Url const& at, bool top) { return registered.applies_to(at, top); }))
                continue;
            // (The manifest's are leave enough of themselves; these are not.)
            if (!empty && !loaded->manifest.has_host_access(by_page ? tab.content_url : url))
                continue;
            std::optional<std::string> const user_world = registered.own_world ? std::optional<std::string>(registered.world_id) : std::nullopt;
            auto const text_of = [&](ext::RegisteredScript::Part const& part, bool sheet) -> std::optional<std::string> {
                if (part.code)
                    return part.text;
                std::optional<std::string> text = loaded->package.read_text(part.text);
                return text && sheet ? std::optional<std::string>(loaded->messages.localize(*text)) : text;
            };
            if (when == ext::RunAt::DocumentStart) {
                for (ext::RegisteredScript::Part const& part : registered.css) {
                    if (std::optional<std::string> const text = text_of(part, true)) {
                        put_host_sheet(inner ? *inner : *tab.realm,
                            extension_sheet(installed, part.code ? "code:" + installed.id + ":" + part.text : "file:" + installed.base_address() + part.text,
                                *text, part.code ? std::string() : part.text, false),
                            false);
                    }
                }
            }
            if (script.run_at != when)
                continue;
            if (registered.prepared) {
                // The extension's own script comes first, once a document,
                // and then hears of this one's world.
                bindings::Realm& own = content_world(tab, installed, loaded, inner, holder);
                auto const at = std::find_if(tab.content_worlds.begin(), tab.content_worlds.end(), [&](Tab::ContentWorld const& one) { return one.world == &own; });
                std::string const& api = loaded->manifest.user_scripts_api;
                if (at != tab.content_worlds.end() && !at->prepares) {
                    at->prepares = true;
                    if (std::optional<std::string> const source = api.empty() ? std::nullopt : loaded->package.read_text(api))
                        own.run(*source, installed.base_address() + api);
                }
                if (!tab.realm)
                    return;
                bindings::Realm& prepared = content_world(tab, installed, loaded, inner, holder, user_world);
                own.before_user_script(prepared, registered.metadata);
            }
            for (ext::RegisteredScript::Part const& part : registered.js) {
                std::optional<std::string> const source = text_of(part, false);
                if (!source || !tab.realm)
                    continue;
                bindings::Realm& main = inner ? *inner : *tab.realm;
                bindings::Realm& where = script.world == ext::ScriptWorld::Main ? main : content_world(tab, installed, loaded, inner, holder, user_world);
                std::string const name = installed.base_address() + (part.code ? "registered/" + registered.id + ".js" : part.text);
                if (timeline_on())
                    note_content_script(tab, holder, when, name, script.world == ext::ScriptWorld::Main);
                where.run(*source, name);
            }
        }
    }
}

Browser::Impl::FrontPage Browser::Impl::front_page() const
{
    FrontPage front;
    Tab const* const tab = address_panel ? panel_tab() : address_dock ? dock_tab() : pages_in_engines ? active_tab() : nullptr;
    if (!tab || !tab->engine)
        return front;
    if (tab->engine->threaded)
        front.held = std::unique_lock<std::mutex>(tab->engine->turn);
    front.page = tab->engine->browser.get();
    return front;
}

std::string Browser::Impl::new_document_id()
{
    std::array<std::uint8_t, 16> bytes {};
    platform::fill_random(bytes);
    std::string out;
    for (std::uint8_t const byte : bytes) {
        out += "0123456789ABCDEF"[byte >> 4];
        out += "0123456789ABCDEF"[byte & 15];
    }
    return out;
}

Browser::Impl::NavigationSpot Browser::Impl::navigation_spot(Tab& tab, dom::Element const* holder)
{
    NavigationSpot spot;
    if (!holder) {
        spot.document = tab.document_id;
        return spot;
    }
    spot.frame = frame_number(tab, *holder);
    if (auto const own = tab.frames_seen.find(spot.frame); own != tab.frames_seen.end())
        spot.document = own->second.document_id;
    auto const above = tab.frame_of_document.find(&holder->document());
    spot.parent = above == tab.frame_of_document.end() ? 0 : static_cast<std::int64_t>(above->second);
    auto const around = spot.parent > 0 ? tab.frames_seen.find(static_cast<std::uint64_t>(spot.parent)) : tab.frames_seen.end();
    spot.parent_document = around == tab.frames_seen.end() ? tab.document_id : around->second.document_id;
    return spot;
}

std::string Browser::Impl::navigation_error(net::Url const& url, std::string const& error, bool chrome)
{
    struct Named {
        std::string_view part; // of our own words
        std::string_view chrome;
        std::string_view firefox;
    };
    static constexpr Named names[] = {
        { "aborted", "net::ERR_ABORTED", "2152398850" },
        { "could not connect", "net::ERR_CONNECTION_REFUSED", "2152398861" },
        { "resolve", "net::ERR_NAME_NOT_RESOLVED", "2152398878" },
        { "certificate", "net::ERR_CERT_AUTHORITY_INVALID", "2153390067" },
        { "blocked", "net::ERR_BLOCKED_BY_CLIENT", "2152398850" },
        { "timed out", "net::ERR_CONNECTION_TIMED_OUT", "2152398862" },
    };
    bool const local = url.scheme == "file" || ext::is_extension_scheme(url.scheme);
    std::string_view name = local ? (chrome ? "net::ERR_FILE_NOT_FOUND" : "2152857618") : (chrome ? "net::ERR_FAILED" : "2147500037");
    for (Named const& one : names) {
        if (error.find(one.part) != std::string::npos) {
            name = chrome ? one.chrome : one.firefox;
            break;
        }
    }
    return (chrome ? std::string() : std::string("Error code ")) + std::string(name);
}

void Browser::Impl::tell_navigation(Tab& tab, std::string_view name, net::Url const& url, NavigationSpot const& spot,
    std::function<std::string(bool chrome)> const& more)
{
    if (timeline_on())
        timeline((tab.side ? "side " : "") + timeline_place(tab_id(tab), spot.frame, spot.document), std::string(name) + " " + timeline_text(url.serialize(), 200));
    std::shared_ptr<PageAway> const& window = window_away();
    if (tab.side || (!window && extensions->bus().empty()))
        return;
    // Neither the pages of the browser's own nor, but to Firefox's
    // extensions and to its own, an extension's.
    bool const told = is_web_scheme(url.scheme) || url.scheme == "file" || url.scheme == "data"
        || (url.scheme == "about" && (url.serialize_path() == "blank" || url.serialize_path() == "srcdoc"));
    bool const of_extension = ext::is_extension_scheme(url.scheme);
    if (!told && !of_extension)
        return;
    bool const private_tab = is_private(tab.container);
    char stamp[40];
    std::snprintf(stamp, sizeof stamp, "%.3f", std::chrono::duration<double, std::milli>(std::chrono::system_clock::now().time_since_epoch()).count());
    auto const hears = [](ext::Context const& context) { return context.kind != ext::ContextKind::Content; };
    for (ext::Installed const& installed : extensions->list()) {
        if (!installed.works_in(private_tab))
            continue;
        bool const chrome = installed.flavor == ext::Flavor::Chrome;
        if (of_extension && chrome && !(url.scheme == installed.scheme() && url.host == installed.host))
            continue;
        std::shared_ptr<ext::Loaded const> const loaded = extensions->open(installed.id);
        if (!loaded || !loaded->manifest.has_permission("webNavigation"))
            continue;
        std::string event = "{\"tabId\":" + std::to_string(tab_id(tab)) + ",\"url\":" + ext::json_quoted(url.serialize()) + ",\"timeStamp\":" + stamp;
        if (name != "onCreatedNavigationTarget") {
            event += ",\"frameId\":" + std::to_string(spot.frame) + ",\"parentFrameId\":" + std::to_string(spot.parent);
            if (!spot.document.empty())
                event += ",\"documentId\":\"" + spot.document + "\"";
            if (!spot.parent_document.empty())
                event += ",\"parentDocumentId\":\"" + spot.parent_document + "\"";
            if (chrome)
                event += std::string(",\"frameType\":\"") + (spot.frame == 0 ? "outermost_frame" : "sub_frame") + "\",\"documentLifecycle\":\"active\"";
        }
        if (more)
            event += more(chrome);
        event += "}";
        if (window)
            window->extension_navigates({ installed.id, std::string(name), event });
        else
            extensions->bus().post_all(installed.id, "{\"type\":\"event\",\"name\":\"webNavigation." + std::string(name) + "\",\"args\":[" + event + "]}", hears);
    }
}

void Browser::Impl::tell_navigation_begins(Tab& tab, dom::Element const* holder, net::Url const& url)
{
    NavigationSpot spot = navigation_spot(tab, holder);
    spot.document.clear();
    tell_navigation(tab, "onBeforeNavigate", url, spot, [](bool chrome) { return in_process(chrome, false); });
}

void Browser::Impl::tell_navigation_failed(Tab& tab, net::Url const& url, NavigationSpot const& spot, std::string const& error, bool there)
{
    tell_navigation(tab, "onErrorOccurred", url, spot,
        [&](bool chrome) { return in_process(chrome, there) + ",\"error\":" + ext::json_quoted(navigation_error(url, error, chrome)); });
}

void Browser::Impl::tell_navigation_arrived(Tab& tab, std::string_view name, net::Url const& url, NavigationSpot const& spot, std::string const& transition,
    std::vector<std::string_view> const& qualifiers)
{
    std::string how = ",\"transitionType\":\"" + transition + "\",\"transitionQualifiers\":[";
    for (std::string_view const one : qualifiers)
        how += (how.back() == '[' ? "\"" : ",\"") + std::string(one) + "\"";
    how += "]";
    tell_navigation(tab, name, url, spot, [&](bool chrome) { return in_process(chrome, true) + how; });
}

void Browser::Impl::navigation_begins(Tab& tab, Pending const& load)
{
    navigation_dropped(tab, true);
    std::string_view const sent_as = std::exchange(tab.sent_as, std::string_view());
    tab.arrives_by = load.typed ? "typed" : load.mode == Mode::Reload ? "reload" : load.post ? "form_submit" : sent_as.empty() ? "link" : sent_as;
    tab.arrives_with.clear();
    if (std::exchange(tab.sent_on_by_script, false))
        tab.arrives_with.push_back("client_redirect");
    if (std::exchange(tab.traversing, false))
        tab.arrives_with.push_back("forward_back");
    if (load.handed.form_sent)
        tab.arrives_by = "form_submit";
    if (load.handed.by_script)
        tab.arrives_with.push_back("client_redirect");
    if (load.typed)
        tab.arrives_with.push_back("from_address_bar");
    tab.on_its_way = load.url;
    tab.coming_document = new_document_id();
    tab.coming_requests = new_requests();
    if (load.handed.number == 0) // (or the page it began in has said so)
        tell_navigation_begins(tab, nullptr, load.url);
}

void Browser::Impl::navigation_dropped(Tab& tab, bool for_another)
{
    if (!tab.on_its_way)
        return;
    net::Url const url = *std::exchange(tab.on_its_way, std::nullopt);
    NavigationSpot spot;
    spot.document = new_document_id();
    tell_navigation_failed(tab, url, spot, "aborted");
    if (!for_another)
        run_waiting_injections(tab, false);
}

void Browser::Impl::navigation_arrived(Tab& tab)
{
    HistoryEntry const* const entry = tab.current();
    if (!entry)
        return;
    // (A page shown again without a load, going back or forward.)
    if (!tab.on_its_way) {
        tab.arrives_by = "link";
        tab.arrives_with.clear();
        if (!std::exchange(tab.traversing, false))
            return;
        tab.arrives_with.push_back("forward_back");
        tell_navigation_begins(tab, nullptr, tab.content_url);
    }
    tab.on_its_way.reset();
    tab.document_failed = entry->internal && !entry->error.empty();
    if (tab.document_failed) {
        tell_navigation_failed(tab, tab.content_url, navigation_spot(tab, nullptr), entry->error);
        return;
    }
    if (entry->final_url.serialize(true) != entry->url.serialize(true) && is_web_scheme(entry->url.scheme))
        tab.arrives_with.push_back("server_redirect");
    tab.document_told = true;
    tell_navigation_arrived(tab, "onCommitted", tab.content_url, navigation_spot(tab, nullptr), tab.arrives_by, tab.arrives_with);
}

void Browser::Impl::navigation_completed(Tab& tab)
{
    tell_of_document(tab, "onCompleted");
}

void Browser::Impl::tell_of_document(Tab& tab, std::string_view name)
{
    HistoryEntry const* const entry = tab.current();
    if (entry && tab.document_told)
        tell_document_there(tab, name, entry->final_url, navigation_spot(tab, nullptr)); // (the address it has by now)
}

void Browser::Impl::address_changed(Tab& tab, net::Url const& before, net::Url const& now, bool to_a_place)
{
    if (!tab.document_told)
        return;
    std::string const a = before.serialize();
    std::string const b = now.serialize();
    bool const place = a != b && before.serialize(true) == now.serialize(true);
    std::vector<std::string_view> how;
    if (to_a_place && tab.realm && !tab.realm->completely_loaded())
        how.push_back("client_redirect");
    tell_navigation_arrived(tab, place ? "onReferenceFragmentUpdated" : "onHistoryStateUpdated", now, navigation_spot(tab, nullptr), "link", how);
}

void Browser::Impl::tell_navigation_target(Tab& from, Tab& opened, net::Url const& url)
{
    std::uint64_t const source = tab_id(from);
    tell_navigation(opened, "onCreatedNavigationTarget", url, {}, [source](bool chrome) {
        return ",\"sourceTabId\":" + std::to_string(source) + ",\"sourceFrameId\":0" + (chrome ? ",\"sourceProcessId\":1" : "");
    });
}

void Browser::Impl::add_extension_rows(std::vector<MenuItem>& items, Tab& tab, ext::MenuPlace const& place)
{
    if (!is_web_scheme(place.page.scheme) && place.page.scheme != "file")
        return;
    asks::MenuPlace said { place.page.serialize(), {}, {}, place.selection, place.editable };
    if (place.link)
        said.link = place.link->serialize();
    if (place.picture)
        said.picture = place.picture->serialize();
    std::shared_ptr<PageAway> const& window = window_away();
    line::Rows const rows = window ? window->extension_rows(said) : extension_rows(*extensions, is_private(tab.container), said);
    bool first = true;
    for (line::RowsOf const& its : rows.of) {
        auto const row = [&](auto const& self, line::Row const& one) -> MenuItem {
            MenuItem item;
            if (one.separator)
                return item;
            item.label = one.label;
            item.enabled = one.enabled;
            item.checked = one.checked;
            for (line::Row const& child : one.under)
                item.children.push_back(self(self, child));
            if (one.under.empty())
                item.run = [this, chosen = asks::ExtensionRowChosen { its.extension, one.id, said }] { ask_of_shell(chosen); };
            return item;
        };
        if (first)
            items.push_back({});
        first = false;
        if (its.rows.size() == 1) {
            items.push_back(row(row, its.rows.front()));
        } else {
            MenuItem group = menu_item(its.name, {}, {});
            for (line::Row const& one : its.rows)
                group.children.push_back(row(row, one));
            items.push_back(std::move(group));
        }
    }
}

static std::optional<ext::MenuPlace> place_of(asks::MenuPlace const& said)
{
    std::optional<net::Url> const page = net::parse_url(said.page);
    if (!page)
        return std::nullopt;
    ext::MenuPlace place;
    place.page = *page;
    if (said.link)
        place.link = net::parse_url(*said.link);
    if (said.picture)
        place.picture = net::parse_url(*said.picture);
    place.selection = said.selection;
    place.editable = said.editable;
    return place;
}

line::Rows Browser::Impl::extension_rows(ext::Store& store, bool private_tab, asks::MenuPlace const& said)
{
    line::Rows rows;
    std::optional<ext::MenuPlace> const place = place_of(said);
    if (!place)
        return rows;
    auto const row = [](auto const& self, ext::MenuShown const& one) -> line::Row {
        std::string const& type = one.entry.type;
        line::Row is { one.entry.id, one.label, type == "separator", one.entry.enabled, one.entry.checked && (type == "checkbox" || type == "radio"), {} };
        for (ext::MenuShown const& child : one.children)
            is.under.push_back(self(self, child));
        return is;
    };
    for (ext::Installed const& installed : store.list()) {
        if (!installed.works_in(private_tab))
            continue;
        line::RowsOf its { installed.id, installed.name, {} };
        for (ext::MenuShown const& one : store.menus().shown(installed.id, *place))
            its.rows.push_back(row(row, one));
        if (!its.rows.empty())
            rows.of.push_back(std::move(its));
    }
    return rows;
}

void Browser::Impl::extension_row_chosen(Tab& tab, asks::ExtensionRowChosen const& asked)
{
    std::optional<ext::MenuPlace> const place = place_of(asked.place);
    std::optional<ext::Installed> const installed = extensions->find(asked.extension);
    if (!place || !installed || !installed->works_in(is_private(tab.container)))
        return;
    std::optional<ext::Menus::Chosen> const chosen = extensions->menus().choose(asked.extension, asked.row);
    std::shared_ptr<ext::Loaded const> const loaded = extensions->open(asked.extension);
    if (!chosen || !loaded)
        return;
    button_presses[{ asked.extension, tab_id(tab) }] = page_identity(place->page);
    extensions->bus().post_all(asked.extension,
        "{\"type\":\"event\",\"name\":\"contextMenus.onClicked\",\"args\":[" + ext::Menus::info_json(*chosen, *place, 0) + "," + tab_json(tab, *loaded) + "]}",
        [](ext::Context const& context) { return context.kind != ext::ContextKind::Content; });
}

}
