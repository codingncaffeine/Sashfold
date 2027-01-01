#include "ext/Api.h"

#include "crypto/Sha1.h"

#include "core/Json.h"
#include "ext/Permissions.h"
#include "ext/Storage.h"
#include "net/Cookies.h"
#include "net/Url.h"

#include <algorithm>
#include <chrono>
#include <cstdio>

namespace sashfold::ext {

namespace {

std::string json_string(std::string_view text)
{
    return json_quoted(text);
}

ApiAnswer failed(std::string words)
{
    ApiAnswer answer;
    answer.error = std::move(words);
    return answer;
}

// "keys": null for all of them, else a list of names.
std::optional<std::vector<std::string>> keys_of(JsonValue const& args)
{
    JsonValue const* const keys = args.get("keys");
    if (!keys || !keys->is_array())
        return std::nullopt;
    std::vector<std::string> out;
    for (JsonValue const& key : keys->as_array()) {
        if (key.is_string())
            out.push_back(key.as_string());
    }
    return out;
}

// What a change replaced, as { "key": "<the old value's JSON>" | null }.
std::string replaced_json(Storage::Replaced const& replaced)
{
    std::string out = "{";
    for (auto const& [key, old] : replaced) {
        if (out.size() > 1)
            out += ",";
        out += json_string(key) + ":" + (old ? json_string(*old) : std::string("null"));
    }
    return out + "}";
}

// A script of the extension's in a page of the web, or a user script: it runs
// in a process with the page, and is believed no further than it must be.
bool in_a_page(Context const& context) { return context.kind == ContextKind::Content || context.user_script; }

// The changes to an area, told to every part of the extension that
// may read it: each key
// with the JSON its value had and has, null for none.
void tell_of_changes(Bus& bus, std::string_view extension, std::string_view area, bool open_to_pages, Storage::Replaced const& replaced,
    std::vector<std::pair<std::string, std::string>> const* stored)
{
    std::string changes;
    for (auto const& [key, old] : replaced) {
        std::optional<std::string> now;
        if (stored) {
            for (auto const& [stored_key, value] : *stored) {
                if (stored_key == key)
                    now = value;
            }
        }
        if (old == now)
            continue;
        if (!changes.empty())
            changes += ",";
        changes += json_string(key) + ":{\"old\":" + (old ? json_string(*old) : std::string("null")) + ",\"new\":"
            + (now ? json_string(*now) : std::string("null")) + "}";
    }
    if (changes.empty())
        return;
    bus.post_all(extension, "{\"type\":\"storage\",\"area\":" + json_string(area) + ",\"changes\":{" + changes + "}}",
        [open_to_pages](Context const& one) { return !in_a_page(one) || (open_to_pages && !one.user_script); });
}

ApiAnswer storage_call(Storage& storage, Bus& bus, Context const& caller, std::string_view verb, JsonValue const& args)
{
    JsonValue const* const named = args.get("area");
    std::string const area = named && named->is_string() ? named->as_string() : std::string();
    if (!Storage::known_area(area))
        return failed("There is no such storage area.");
    std::string const& extension = caller.extension;
    if (verb == "access") {
        if (in_a_page(caller))
            return failed("Context cannot set the storage access level");
        JsonValue const* const level = args.get("level");
        bool const open = level && level->is_string() && level->as_string() == "TRUSTED_AND_UNTRUSTED_CONTEXTS";
        if (!open && !(level && level->is_string() && level->as_string() == "TRUSTED_CONTEXTS"))
            return failed("The access level is TRUSTED_CONTEXTS or TRUSTED_AND_UNTRUSTED_CONTEXTS.");
        storage.set_open_to_pages(area, open);
        return ApiAnswer {};
    }
    bool const open_to_pages = storage.open_to_pages(area);
    if (caller.user_script || (in_a_page(caller) && !open_to_pages))
        return failed("Access to storage is not allowed from this context.");
    std::optional<std::vector<std::string>> const keys = keys_of(args);
    ApiAnswer answer;
    if (verb == "get") {
        std::string out = "{";
        for (auto const& [key, value] : storage.get(area, keys ? &*keys : nullptr)) {
            if (out.size() > 1)
                out += ",";
            out += json_string(key) + ":" + json_string(value);
        }
        answer.json = out + "}";
    } else if (verb == "set") {
        std::vector<std::pair<std::string, std::string>> items;
        if (JsonValue const* const list = args.get("items"); list && list->is_array()) {
            for (JsonValue const& item : list->as_array()) {
                if (item.is_array() && item.as_array().size() == 2 && item.as_array()[0].is_string() && item.as_array()[1].is_string())
                    items.emplace_back(item.as_array()[0].as_string(), item.as_array()[1].as_string());
            }
        }
        Storage::Replaced replaced;
        std::string error;
        if (!storage.set(area, items, replaced, error))
            return failed(std::move(error));
        answer.json = replaced_json(replaced);
        tell_of_changes(bus, extension, area, open_to_pages, replaced, &items);
    } else if (verb == "remove") {
        Storage::Replaced const replaced = storage.remove(area, keys ? *keys : std::vector<std::string> {});
        answer.json = replaced_json(replaced);
        tell_of_changes(bus, extension, area, open_to_pages, replaced, nullptr);
    } else if (verb == "clear") {
        Storage::Replaced const replaced = storage.clear(area);
        answer.json = replaced_json(replaced);
        tell_of_changes(bus, extension, area, open_to_pages, replaced, nullptr);
    } else if (verb == "bytes") {
        answer.json = std::to_string(storage.bytes_in_use(area, keys ? &*keys : nullptr));
    } else {
        return failed("storage." + std::string(verb) + " is not supported yet.");
    }
    return answer;
}

std::uint64_t number_of(JsonValue const& args, std::string_view key)
{
    JsonValue const* const value = args.get(key);
    return value && value->is_number() && value->as_number() > 0 ? static_cast<std::uint64_t>(value->as_number()) : 0;
}

std::string text_of(JsonValue const& args, std::string_view key)
{
    JsonValue const* const value = args.get(key);
    return value && value->is_string() ? value->as_string() : std::string();
}

// The parts of the extension a message from `caller` to "the extension"
// reaches: its background and its pages, never its scripts in pages of the
// web, and never the caller itself. The same of another extension's.
std::vector<std::uint64_t> extension_side(Bus const& bus, Context const& caller, std::string const& extension)
{
    std::vector<std::uint64_t> out;
    for (Context const& other : bus.contexts(extension)) {
        if (other.id != caller.id && other.kind != ContextKind::Content)
            out.push_back(other.id);
    }
    return out;
}

// Whether an extension hears another: any does, unless its manifest names
// those it is open to (externally_connectable, which is Chrome's).
bool hears_extension(Loaded const& to, std::string_view from)
{
    if (to.entry.flavor != Flavor::Chrome)
        return true;
    std::optional<JsonValue> const manifest = JsonValue::parse(manifest_json_text(to.package.read_text("manifest.json").value_or("{}")));
    JsonValue const* const open = manifest && manifest->is_object() ? manifest->get("externally_connectable") : nullptr;
    if (!open || !open->is_object())
        return true;
    JsonValue const* const ids = open->get("ids");
    return ids && ids->is_array()
        && std::any_of(ids->as_array().begin(), ids->as_array().end(), [&](JsonValue const& one) { return one.is_string() && (one.as_string() == "*" || one.as_string() == from); });
}

ApiAnswer messaging_call(Store& store, Bus& bus, Context const& caller, std::string_view method, JsonValue const& args)
{
    ApiAnswer answer;
    // Who a message or a port is for: the extension's own parts, or those
    // of the one that is named, where it is on and hears this one.
    bool external = false;
    std::vector<std::uint64_t> theirs;
    if (method == "runtime.sendMessage" || method == "runtime.connect") {
        std::string const named = text_of(args, "extension");
        external = !named.empty() && named != caller.extension;
        if (!external) {
            theirs = extension_side(bus, caller, caller.extension);
        } else {
            std::optional<Installed> const other = store.find(named);
            std::shared_ptr<Loaded const> const loaded = other && other->enabled ? store.open(named) : nullptr;
            if (loaded && hears_extension(*loaded, caller.extension))
                theirs = extension_side(bus, caller, named);
        }
    }
    bool chrome = true;
    if (std::optional<Installed> const own = store.find(external ? text_of(args, "extension") : caller.extension))
        chrome = own->flavor == Flavor::Chrome;
    std::string const sender = sender_json(caller, bus.tab_told(caller.tab, chrome), chrome);
    if (method == "runtime.sendMessage") {
        answer.pending = bus.send_message(caller.id, theirs, text_of(args, "message"), sender, external);
        if (answer.pending == 0)
            return failed("Could not establish connection. Receiving end does not exist.");
    } else if (method == "runtime.respond") {
        JsonValue const* const error = args.get("error");
        bus.respond(number_of(args, "request"), caller.id, text_of(args, "response"),
            error && error->is_string() ? std::optional<std::string>(error->as_string()) : std::nullopt);
    } else if (method == "runtime.decline") {
        std::uint64_t const how = number_of(args, "how");
        bus.decline(number_of(args, "request"), caller.id, how == 2 ? Declined::Later : how == 1 ? Declined::NoAnswer : Declined::NoListener);
    } else if (method == "runtime.connect") {
        std::uint64_t const port = bus.open_port(caller.id, theirs, json_string(text_of(args, "name")), sender, external);
        // With no one to connect to the port is still handed out, and
        // closes at once with the error, as in both browsers.
        std::uint64_t const number = port != 0 ? port : bus.new_id();
        if (port == 0) {
            bus.post(caller.id, "{\"type\":\"port.disconnect\",\"port\":" + std::to_string(number) + ",\"error\":"
                + json_string("Could not establish connection. Receiving end does not exist.") + "}");
        }
        answer.json = "{\"port\":" + std::to_string(number) + "}";
    } else if (method == "tabs.sendMessage" || method == "tabs.connect") {
        // To the extension's scripts in that tab's page, and the page
        // itself where it is the extension's: every frame's, or the one
        // frame's or document's that is named.
        std::uint64_t const tab = number_of(args, "tab");
        JsonValue const* const named = args.get("frame");
        std::optional<std::uint64_t> const frame = named && named->is_number() && named->as_number() >= 0
            ? std::optional<std::uint64_t>(static_cast<std::uint64_t>(named->as_number()))
            : std::nullopt;
        std::string const document = text_of(args, "document");
        std::vector<std::uint64_t> to;
        for (Context const& other : bus.contexts(caller.extension)) {
            if (other.kind != ContextKind::Background && other.id != caller.id && other.tab == tab && tab != 0 && (!frame || other.frame == *frame)
                && (document.empty() || other.document == document))
                to.push_back(other.id);
        }
        if (method == "tabs.sendMessage") {
            answer.pending = bus.send_message(caller.id, to, text_of(args, "message"), sender);
            if (answer.pending == 0)
                return failed("Could not establish connection. Receiving end does not exist.");
        } else {
            std::uint64_t const port = bus.open_port(caller.id, to, json_string(text_of(args, "name")), sender);
            std::uint64_t const number = port != 0 ? port : bus.new_id();
            if (port == 0) {
                bus.post(caller.id, "{\"type\":\"port.disconnect\",\"port\":" + std::to_string(number) + ",\"error\":"
                    + json_string("Could not establish connection. Receiving end does not exist.") + "}");
            }
            answer.json = "{\"port\":" + std::to_string(number) + "}";
        }
    } else if (method == "port.accept") {
        bus.accept_port(number_of(args, "port"), caller.id);
    } else if (method == "port.decline") {
        bus.decline_port(number_of(args, "port"), caller.id);
    } else if (method == "port.post") {
        bus.port_post(number_of(args, "port"), caller.id, text_of(args, "message"));
    } else if (method == "port.disconnect") {
        bus.port_disconnect(number_of(args, "port"), caller.id);
    } else {
        return failed(std::string(method) + " is not supported yet.");
    }
    return answer;
}

// --- cookies -----------------------------------------------------------------------

// A cookie as the API describes one, with the name of the store it is in.
std::string cookie_json(net::Cookie const& cookie, std::string_view store, bool firefox)
{

    std::string out = "{\"name\":" + json_string(cookie.name) + ",\"value\":" + json_string(cookie.value) + ",\"domain\":"
        + json_string(cookie.host_only ? cookie.domain : "." + cookie.domain) + ",\"hostOnly\":" + (cookie.host_only ? "true" : "false")
        + ",\"path\":" + json_string(cookie.path) + ",\"secure\":" + (cookie.secure ? "true" : "false") + ",\"httpOnly\":"
        + (cookie.http_only ? "true" : "false") + ",\"sameSite\":\"" + (cookie.same_site.empty() ? "unspecified" : cookie.same_site == "none" ? "no_restriction" : cookie.same_site)
        + "\",\"session\":" + (cookie.expires ? "false" : "true");
    if (cookie.expires)
        out += ",\"expirationDate\":" + std::to_string(*cookie.expires);
    if (firefox)
        out += ",\"firstPartyDomain\":\"\",\"partitionKey\":null";
    return out + ",\"storeId\":" + json_string(store) + "}";
}

bool host_under(std::string_view host, std::string_view domain)
{
    return host == domain || (host.size() > domain.size() && host.ends_with(domain) && host[host.size() - domain.size() - 1] == '.');
}

// Whether the cookie is one a request for the URL would carry.
bool cookie_goes_to(net::Cookie const& cookie, net::Url const& url)
{
    if (cookie.host_only ? url.host != cookie.domain : !host_under(url.host, cookie.domain))
        return false;
    if (cookie.secure && url.scheme != "https")
        return false;
    std::string const path = url.serialize_path().empty() ? std::string("/") : url.serialize_path();
    return path == cookie.path || (path.starts_with(cookie.path) && (cookie.path.ends_with("/") || path[cookie.path.size()] == '/'));
}

// The address a cookie is a site's by, for asking whether the extension
// has that site's leave.
std::optional<net::Url> site_of(net::Cookie const& cookie)
{
    return net::parse_url(std::string(cookie.secure ? "https://" : "http://") + cookie.domain + "/");
}

bool flag_of(JsonValue const& details, std::string_view key, bool& out)
{
    JsonValue const* const value = details.get(key);
    if (!value || !value->is_bool())
        return false;
    out = value->as_bool();
    return true;
}

ApiAnswer cookies_call(Store& store, Context const& caller, Loaded const& loaded, std::string_view verb, JsonValue const& args)
{
    if (!loaded.manifest.has_permission("cookies"))
        return failed("The extension's manifest does not ask for cookies.");
    static JsonValue const none = *JsonValue::parse("{}");
    JsonValue const* details = args.get("details");
    if (!details || !details->is_object())
        details = &none;
    // The reader's own jar, or the private tabs' for a part of the
    // extension that is in one; or the store that is named, which may be a
    // container's.
    bool const firefox = loaded.entry.flavor == Flavor::Firefox;
    CookieStoreRef in;
    in.private_tabs = caller.private_tab;
    std::string container;
    if (std::string const named = text_of(*details, "storeId"); !named.empty()) {
        std::optional<CookieStoreRef> const asked = parse_cookie_store_id(named);
        bool known = asked.has_value();
        if (asked && asked->container != 0) {
            known = false;
            for (Store::ContainerRef const& one : store.containers()) {
                if (one.id == asked->container) {
                    container = one.key;
                    known = true;
                }
            }
        }
        if (!known)
            return failed("Invalid cookie store id: \"" + named + "\"" + (firefox ? "" : "."));
        in = *asked;
    }
    if (in.private_tabs) {
        std::optional<Installed> const entry = store.find(caller.extension);
        if (!entry || !entry->works_in(true))
            return failed("The extension is not allowed into private tabs.");
    }
    std::string const store_id = cookie_store_id(firefox, in);
    ApiAnswer answer;
    if (verb == "getAllCookieStores") {
        // (The shell's to answer, which knows the tabs in each store; with
        // no shell, the reader's own store and no tabs.)
        answer.json = "[{\"id\":" + json_string(cookie_store_id(firefox, {})) + ",\"tabIds\":[]}]";
        return answer;
    }
    net::CookieJar* const jar = store.cookie_jar(in.private_tabs, container);
    if (!jar)
        return failed("There are no cookies to be had here.");
    std::string const address = text_of(*details, "url");
    std::optional<net::Url> const url = address.empty() ? std::nullopt : net::parse_url(address);
    std::string const name = text_of(*details, "name");
    bool const named = details->get("name") != nullptr;
    auto const allowed = [&](net::Cookie const& cookie) {
        std::optional<net::Url> const site = site_of(cookie);
        return site && loaded.manifest.has_host_access(*site);
    };
    if (verb == "getAll") {
        std::string domain = text_of(*details, "domain");
        if (domain.starts_with("."))
            domain.erase(0, 1);
        std::string const path = text_of(*details, "path");
        bool secure = false;
        bool const by_secure = flag_of(*details, "secure", secure);
        bool session = false;
        bool const by_session = flag_of(*details, "session", session);
        std::int64_t const now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        answer.json = "[";
        for (net::Cookie const& cookie : jar->list()) {
            if ((cookie.expires && *cookie.expires <= now) || !allowed(cookie))
                continue;
            if ((url && !cookie_goes_to(cookie, *url)) || (named && cookie.name != name) || (!domain.empty() && !host_under(cookie.domain, domain))
                || (!path.empty() && cookie.path != path) || (by_secure && cookie.secure != secure) || (by_session && cookie.expires.has_value() == session))
                continue;
            answer.json += (answer.json.size() > 1 ? "," : "") + cookie_json(cookie, store_id, firefox);
        }
        answer.json += "]";
        return answer;
    }
    if (!url || (url->scheme != "http" && url->scheme != "https"))
        return failed("The cookie's url is missing, or is no address of the web.");
    if (!loaded.manifest.has_host_access(*url))
        return failed("No host permissions for cookies at url: \"" + address + "\".");
    // The cookie of that name a request for the address would carry: the
    // one with the longest path.
    auto const find = [&]() -> std::optional<net::Cookie> {
        std::optional<net::Cookie> best;
        for (net::Cookie const& cookie : jar->list()) {
            if (cookie.name == name && cookie_goes_to(cookie, *url) && (!best || cookie.path.size() > best->path.size()))
                best = cookie;
        }
        return best;
    };
    if (verb == "get") {
        std::optional<net::Cookie> const found = find();
        answer.json = found ? cookie_json(*found, store_id, firefox) : std::string("null");
    } else if (verb == "remove") {
        std::optional<net::Cookie> const found = find();
        if (found) {
            jar->remove([&](net::Cookie const& cookie) {
                return cookie.name == found->name && cookie.domain == found->domain && cookie.path == found->path;
            });
        }
        answer.json = found ? "{\"url\":" + json_string(address) + ",\"name\":" + json_string(name) + ",\"storeId\":" + json_string(store_id) + "}"
                            : std::string("null");
    } else if (verb == "set") {
        // Stored as the site itself would store it: a Set-Cookie line read
        // for the address, with what the details say.
        std::string line = name + "=" + text_of(*details, "value");
        if (std::string const domain = text_of(*details, "domain"); !domain.empty())
            line += "; Domain=" + domain;
        // (With no path it is the address's own folder, as for the site.)
        if (std::string const path = text_of(*details, "path"); !path.empty())
            line += "; Path=" + path;
        std::string const same_site = text_of(*details, "sameSite");
        if (same_site == "no_restriction" || same_site == "lax" || same_site == "strict")
            line += "; SameSite=" + (same_site == "no_restriction" ? std::string("None") : same_site);
        bool flag = false;
        if (flag_of(*details, "secure", flag) && flag)
            line += "; Secure";
        if (flag_of(*details, "httpOnly", flag) && flag)
            line += "; HttpOnly";
        std::int64_t const now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        if (JsonValue const* const expires = details->get("expirationDate"); expires && expires->is_number())
            line += "; Max-Age=" + std::to_string(static_cast<std::int64_t>(expires->as_number()) - now);
        jar->store(*url, nullptr, { net::Header { "Set-Cookie", line } }, now);
        std::optional<net::Cookie> const found = find();
        if (!found)
            return failed("Failed to parse or set cookie named \"" + name + "\".");
        answer.json = cookie_json(*found, store_id, firefox);
    } else {
        return failed("cookies." + std::string(verb) + " is not supported yet.");
    }
    return answer;
}

}

// One extension as the management API tells of it.
std::string extension_info(Loaded const& loaded)
{
    Installed const& entry = loaded.entry;
    Manifest const& manifest = loaded.manifest;
    std::string out = "{\"id\":" + json_string(entry.id) + ",\"name\":" + json_string(entry.name)
        + ",\"shortName\":" + json_string(manifest.short_name.empty() ? entry.name : loaded.messages.localize(manifest.short_name))
        + ",\"description\":" + json_string(entry.description) + ",\"version\":" + json_string(entry.version)
        + ",\"mayDisable\":true,\"mayEnable\":true,\"enabled\":" + (entry.enabled ? "true" : "false")
        + ",\"isApp\":false,\"type\":\"extension\",\"offlineEnabled\":false"
        + ",\"installType\":" + (entry.unpacked() ? "\"development\"" : "\"normal\"");
    if (!manifest.homepage_url.empty())
        out += ",\"homepageUrl\":" + json_string(manifest.homepage_url);
    if (std::string const& update = entry.flavor == Flavor::Firefox ? manifest.gecko_update_url : manifest.chrome_update_url; !update.empty())
        out += ",\"updateUrl\":" + json_string(update);
    out += ",\"optionsUrl\":" + json_string(entry.options_page.empty() ? std::string() : entry.base_address() + entry.options_page);
    out += ",\"icons\":[";
    bool first = true;
    for (auto const& [size, path] : manifest.icons) {
        if (size <= 0)
            continue;
        out += std::string(first ? "" : ",") + "{\"size\":" + std::to_string(size) + ",\"url\":"
            + json_string(entry.base_address() + (path.starts_with("/") ? path.substr(1) : path)) + "}";
        first = false;
    }
    out += "],\"permissions\":[";
    for (std::size_t i = 0; i < manifest.permissions.size(); ++i)
        out += (i ? "," : "") + json_string(manifest.permissions[i]);
    out += "],\"hostPermissions\":[";
    for (std::size_t i = 0; i < manifest.host_permissions.size(); ++i)
        out += (i ? "," : "") + json_string(manifest.host_permissions[i].text());
    return out + "]}";
}

// management.*: an extension about itself, and one that asks for
// "management" about the others and turning them on and off.
ApiAnswer management_call(Store& store, Context const& caller, std::string_view verb, JsonValue const& args)
{
    std::shared_ptr<Loaded const> const own = store.open(caller.extension);
    if (!own)
        return failed("The extension is no longer installed.");
    ApiAnswer answer;
    if (verb == "getSelf") {
        answer.json = extension_info(*own);
        return answer;
    }
    if (verb == "uninstallSelf") {
        // (Its contexts end as the shell next looks at what is installed.)
        if (!store.remove(caller.extension))
            return failed("The extension could not be removed.");
        return answer;
    }
    if (std::find(own->manifest.permissions.begin(), own->manifest.permissions.end(), "management") == own->manifest.permissions.end())
        return failed("The extension's manifest does not ask for management.");
    if (verb == "getAll") {
        answer.json = "[";
        bool first = true;
        for (Installed const& entry : store.list()) {
            std::shared_ptr<Loaded const> const loaded = store.open(entry.id);
            if (!loaded)
                continue;
            answer.json += (first ? "" : ",") + extension_info(*loaded);
            first = false;
        }
        answer.json += "]";
        return answer;
    }
    JsonValue const* const named = args.get("id");
    std::shared_ptr<Loaded const> const other = named && named->is_string() ? store.open(named->as_string()) : nullptr;
    if (!other)
        return failed("Failed to find extension with id " + (named && named->is_string() ? named->as_string() : std::string()) + ".");
    if (verb == "get") {
        answer.json = extension_info(*other);
        return answer;
    }
    if (verb == "setEnabled") {
        JsonValue const* const enabled = args.get("enabled");
        store.set_enabled(other->entry.id, enabled && enabled->is_bool() && enabled->as_bool());
        return answer;
    }
    return failed("management." + std::string(verb) + " is not supported yet.");
}

std::string identity_redirect_address(std::string_view id, bool firefox)
{
    if (!firefox)
        return "https://" + std::string(id) + ".chromiumapp.org/";
    crypto::Sha1::Digest const digest
        = crypto::Sha1::hash(std::span<std::uint8_t const>(reinterpret_cast<std::uint8_t const*>(id.data()), id.size()));
    std::string name;
    for (std::uint8_t const byte : digest) {
        name += "0123456789abcdef"[byte >> 4];
        name += "0123456789abcdef"[byte & 15];
    }
    return "https://" + name + ".extensions.allizom.org/";
}

std::string cookie_store_id(bool firefox, CookieStoreRef const& store)
{
    if (store.private_tabs)
        return firefox ? "firefox-private" : "1";
    if (store.container != 0)
        return "firefox-container-" + std::to_string(store.container);
    return firefox ? "firefox-default" : "0";
}

void tell_cookie_changed(Store& store, bool private_tabs, std::string_view container, net::CookieChange const& change)
{
    std::optional<net::Url> const site = site_of(change.cookie);
    if (!site || store.bus().empty())
        return;
    CookieStoreRef in;
    in.private_tabs = private_tabs;
    if (!container.empty()) {
        for (Store::ContainerRef const& one : store.containers()) {
            if (one.key == container)
                in.container = one.id;
        }
    }
    for (Installed const& entry : store.list()) {
        if (!entry.works_in(private_tabs))
            continue;
        std::shared_ptr<Loaded const> const loaded = store.open(entry.id);
        if (!loaded || !loaded->manifest.has_permission("cookies") || !loaded->manifest.has_host_access(*site))
            continue;
        store.bus().post_all(entry.id,
            "{\"type\":\"event\",\"name\":\"cookies.onChanged\",\"args\":[{\"removed\":" + std::string(change.removed ? "true" : "false") + ",\"cookie\":"
                + cookie_json(change.cookie, cookie_store_id(entry.flavor == Flavor::Firefox, in), entry.flavor == Flavor::Firefox) + ",\"cause\":\"" + std::string(change.cause) + "\"}]}");
    }
}

std::optional<CookieStoreRef> parse_cookie_store_id(std::string_view id)
{
    if (id == "0" || id == "firefox-default")
        return CookieStoreRef {};
    if (id == "1" || id == "firefox-private")
        return CookieStoreRef { true, 0 };
    constexpr std::string_view prefix = "firefox-container-";
    if (!id.starts_with(prefix) || id.size() == prefix.size() || id.size() > prefix.size() + 9)
        return std::nullopt;
    std::uint32_t number = 0;
    for (char const c : id.substr(prefix.size())) {
        if (c < '0' || c > '9')
            return std::nullopt;
        number = number * 10 + static_cast<std::uint32_t>(c - '0');
    }
    if (number == 0)
        return std::nullopt;
    return CookieStoreRef { false, number };
}

namespace {

// A proxy as Chrome's rules name one: {scheme, host, port}, the scheme
// "http" when none is said.
std::optional<net::ProxyServer> rule_server(JsonValue const* rule, std::string& why_not)
{
    if (!rule || !rule->is_object())
        return std::nullopt;
    JsonValue const* const host = rule->get("host");
    if (!host || !host->is_string() || host->as_string().empty()) {
        why_not = "A proxy server needs a host.";
        return std::nullopt;
    }
    std::string scheme = "http";
    if (JsonValue const* const named = rule->get("scheme"); named && named->is_string())
        scheme = named->as_string();
    net::ProxyServer server;
    if (scheme == "http")
        server.kind = net::ProxyServer::Kind::Http;
    else if (scheme == "https")
        server.kind = net::ProxyServer::Kind::Https;
    else if (scheme == "socks4")
        server.kind = net::ProxyServer::Kind::Socks4;
    else if (scheme == "socks5")
        server.kind = net::ProxyServer::Kind::Socks5;
    else {
        why_not = "A proxy server of the scheme \"" + scheme + "\" is not supported.";
        return std::nullopt;
    }
    // (Read as an address is everywhere else: brackets, case and all.)
    std::optional<net::ProxyServer> const read = net::parse_proxy_address(host->as_string(), server.kind);
    if (!read || read->direct() || !read->username.empty()) {
        why_not = "\"" + host->as_string() + "\" is not a proxy server's host.";
        return std::nullopt;
    }
    server.host = read->host;
    server.port = server.kind == net::ProxyServer::Kind::Https ? 443 : server.kind == net::ProxyServer::Kind::Http ? 80 : 1080;
    if (JsonValue const* const port = rule->get("port"); port && port->is_number()) {
        double const number = port->as_number();
        if (number < 1 || number > 65535 || number != static_cast<double>(static_cast<int>(number))) {
            why_not = "A proxy server's port is a number from 1 to 65535.";
            return std::nullopt;
        }
        server.port = static_cast<std::uint16_t>(number);
    }
    return server;
}

std::string text_member(JsonValue const& value, std::string_view key)
{
    JsonValue const* const member = value.get(key);
    return member && member->is_string() ? member->as_string() : std::string();
}

}

std::optional<ExtensionProxy> extension_proxy_of(JsonValue const& value, bool firefox, std::string& why_not)
{
    why_not.clear();
    ExtensionProxy out;
    if (!value.is_object()) {
        why_not = "The proxy settings are an object.";
        return std::nullopt;
    }
    if (firefox) {
        std::string const type = text_member(value, "proxyType");
        if (type == "none")
            return out;
        if (type == "system") {
            out.system = true;
            return out;
        }
        if (type == "autoConfig") {
            out.config.script_url = text_member(value, "autoConfigUrl");
            if (out.config.script_url.empty()) {
                why_not = "autoConfig needs an autoConfigUrl.";
                return std::nullopt;
            }
            out.config.mode = net::ProxyConfig::Mode::Script;
            return out;
        }
        if (type == "manual") {
            auto const server = [&](std::string_view key, net::ProxyServer::Kind unsaid) -> std::optional<net::ProxyServer> {
                std::string const text = text_member(value, key);
                std::optional<net::ProxyServer> read = text.empty() ? std::nullopt : net::parse_proxy_address(text, unsaid);
                if (!text.empty() && (!read || read->direct()))
                    why_not = "\"" + text + "\" is not a proxy's address.";
                return read;
            };
            out.config.http = server("http", net::ProxyServer::Kind::Http);
            out.config.https = server("ssl", net::ProxyServer::Kind::Http);
            JsonValue const* const version = value.get("socksVersion");
            bool const four = version && version->is_number() && version->as_number() == 4;
            out.config.fallback = server("socks", four ? net::ProxyServer::Kind::Socks4 : net::ProxyServer::Kind::Socks5);
            if (!why_not.empty())
                return std::nullopt;
            // One proxy for every protocol.
            if (JsonValue const* const all = value.get("httpProxyAll"); all && all->is_bool() && all->as_bool() && out.config.http)
                out.config.https = out.config.http;
            std::string const passed = text_member(value, "passthrough");
            std::string_view rest = passed;
            while (!rest.empty()) {
                std::size_t const end = std::min(rest.find(','), rest.size());
                std::string_view one = rest.substr(0, end);
                while (!one.empty() && one.front() == ' ')
                    one.remove_prefix(1);
                while (!one.empty() && one.back() == ' ')
                    one.remove_suffix(1);
                if (!one.empty())
                    out.config.bypass.emplace_back(one);
                rest.remove_prefix(std::min(end + 1, rest.size()));
            }
            if (out.config.http || out.config.https || out.config.fallback)
                out.config.mode = net::ProxyConfig::Mode::Manual;
            return out;
        }
        why_not = type == "autoDetect" ? std::string("Finding the proxy settings on the network by itself (autoDetect) is not supported yet.")
                                       : "\"" + type + "\" is not a proxyType.";
        return std::nullopt;
    }
    std::string const mode = text_member(value, "mode");
    if (mode == "direct")
        return out;
    if (mode == "system") {
        out.system = true;
        return out;
    }
    if (mode == "pac_script") {
        JsonValue const* const script = value.get("pacScript");
        if (!script || !script->is_object()) {
            why_not = "The mode pac_script needs a pacScript.";
            return std::nullopt;
        }
        out.config.script = text_member(*script, "data");
        out.config.script_url = text_member(*script, "url");
        if (out.config.script.empty() && out.config.script_url.empty()) {
            why_not = "A pacScript has data or a url.";
            return std::nullopt;
        }
        out.config.mode = net::ProxyConfig::Mode::Script;
        return out;
    }
    if (mode == "fixed_servers") {
        JsonValue const* const rules = value.get("rules");
        if (!rules || !rules->is_object()) {
            why_not = "The mode fixed_servers needs rules.";
            return std::nullopt;
        }
        std::optional<net::ProxyServer> const single = rule_server(rules->get("singleProxy"), why_not);
        std::optional<net::ProxyServer> const http = rule_server(rules->get("proxyForHttp"), why_not);
        std::optional<net::ProxyServer> const https = rule_server(rules->get("proxyForHttps"), why_not);
        std::optional<net::ProxyServer> const fallback = rule_server(rules->get("fallbackProxy"), why_not);
        if (!why_not.empty())
            return std::nullopt;
        if (single && (http || https || fallback)) {
            why_not = "A singleProxy stands alone: the proxies for single protocols are not named beside it.";
            return std::nullopt;
        }
        if (!single && !http && !https && !fallback) {
            why_not = "The rules name no proxy.";
            return std::nullopt;
        }
        out.config.mode = net::ProxyConfig::Mode::Manual;
        out.config.http = http;
        out.config.https = https;
        out.config.fallback = single ? single : fallback;
        if (JsonValue const* const bypass = rules->get("bypassList"); bypass && bypass->is_array()) {
            for (JsonValue const& one : bypass->as_array()) {
                if (one.is_string() && !one.as_string().empty())
                    out.config.bypass.push_back(one.as_string());
            }
        }
        return out;
    }
    why_not = mode == "auto_detect" ? std::string("Finding the proxy settings on the network by itself (auto_detect) is not supported yet.")
                                    : "\"" + mode + "\" is not a proxy mode.";
    return std::nullopt;
}

bool is_shell_method(std::string_view method)
{
    if (method == "cookies.getAllCookieStores" || method.starts_with("contextualIdentities.") || method.starts_with("browsingData.")
        || method.starts_with("proxy."))
        return true; // the stores there are tabs in, the reader's containers, what the browser has kept, the proxy in force: the shell's
    if (method == "tabs.sendMessage" || method == "tabs.connect")
        return false; // to the extension's scripts in a tab: the bus's
    if (method == "webNavigation.getAllFrames" || method == "webNavigation.getFrame")
        return true; // the frames of a tab's page: the page's to tell
    if (Scripts::answers(method))
        return false; // the scripts an extension registers: the store's
    if (method.starts_with("downloads.") || method.starts_with("offscreen.") || method.starts_with("notifications.")
        || method.starts_with("sidePanel.") || method.starts_with("omnibox.") || method.starts_with("identity.") || method == "permissions.request" || method == "permissions.remove" || method == "test.act")
        return true; // the downloads are the shell's, the pages shown nowhere, the desktop's notices and what the reader is asked
    return method.starts_with("tabs.") || method.starts_with("windows.") || method.starts_with("action.") || method.starts_with("scripting.");
}

std::string sender_json(Context const& context, std::string const& tab, bool chrome)
{
    std::string out = "{\"id\":" + json_string(context.extension);
    if (!context.url.empty()) {
        out += ",\"url\":" + json_string(context.url);
        if (!context.origin.empty())
            out += ",\"origin\":" + json_string(context.origin);
        else if (std::optional<net::Url> const url = net::parse_url(context.url))
            out += ",\"origin\":" + json_string(url->serialize_origin());
    }
    bool const in_tab = context.kind != ContextKind::Background && context.tab != 0;
    if (in_tab) {
        // As the shell last described it; one it has not yet, by what the
        // context says of it.
        out += ",\"tab\":" + (!tab.empty() ? tab : "{\"id\":" + std::to_string(context.tab) + ",\"url\":" + json_string(context.url)
            + ",\"incognito\":" + (context.private_tab ? "true" : "false") + "}");
        out += ",\"frameId\":" + std::to_string(context.frame);
    }
    // (Chrome tells of a document with its tab alone.)
    if (!context.document.empty() && (in_tab || !chrome)) {
        out += ",\"documentId\":" + json_string(context.document);
        if (chrome)
            out += ",\"documentLifecycle\":\"active\"";
    }
    if (!chrome) {
        out += ",\"contextId\":" + json_string(std::to_string(context.id)) + ",\"envType\":"
            + (context.kind == ContextKind::Content ? "\"content_child\"" : "\"addon_child\"");
    }
    // (A user script's message is told by the event that is for those.)
    if (context.user_script)
        out += ",\"userScript\":true";
    return out + "}";
}

namespace {

// All that a script in a page of the web may ask, whatever it was given to
// call: a page that got hold of the script's world has this and no more.
bool for_scripts_in_pages(std::string_view method)
{
    return method.starts_with("storage.") || method.starts_with("port.") || method == "runtime.sendMessage" || method == "runtime.respond"
        || method == "runtime.decline" || method == "runtime.connect";
}

}

ApiAnswer answer_call(Store& store, std::uint64_t caller_id, std::string_view method, std::string_view args_json)
{
    Bus& bus = store.bus();
    std::optional<Context> const caller = bus.context(caller_id);
    if (!caller)
        return failed("The extension is no longer running here.");
    std::optional<Installed> const entry = store.find(caller->extension);
    if (!entry || !entry->enabled)
        return failed("The extension is no longer installed.");
    std::optional<JsonValue> const args = JsonValue::parse(args_json);
    if (!args || !args->is_object())
        return failed("The call's arguments could not be read.");
    if (method == "test.say") {
        store.test_said(caller->extension, std::string(args_json));
        return ApiAnswer {};
    }
    if (in_a_page(*caller) && !for_scripts_in_pages(method))
        return failed(std::string(method) + " is not for a script in a page.");
    if (method.starts_with("storage.")) {
        std::shared_ptr<Storage> const storage = store.storage(caller->extension);
        if (!storage)
            return failed("There is nowhere to keep this extension's storage.");
        if (!storage->unlimited_known()) {
            std::shared_ptr<Loaded const> const loaded = store.open(caller->extension);
            storage->set_unlimited(loaded && loaded->manifest.has_permission("unlimitedStorage"));
        }
        return storage_call(*storage, bus, *caller, method.substr(8), *args);
    }
    // A port whose far end is a program on the computer, and the calls
    // that start one.
    if (method == "runtime.connectNative" || method == "runtime.sendNativeMessage") {
        std::shared_ptr<Loaded const> const loaded = store.open(caller->extension);
        JsonValue const* const name = args->get("name");
        if (!loaded || !name || !name->is_string())
            return failed("Invalid native messaging host name specified.");
        if (method == "runtime.connectNative")
            return store.native_ports().connect(*caller, *loaded, name->as_string());
        JsonValue const* const message = args->get("message");
        return store.native_ports().send_once(*caller, *loaded, name->as_string(), message && message->is_string() ? message->as_string() : "null");
    }
    if (method == "port.post" || method == "port.disconnect") {
        JsonValue const* const port = args->get("port");
        std::uint64_t const number = port && port->is_number() && port->as_number() >= 0 ? static_cast<std::uint64_t>(port->as_number()) : 0;
        if (number != 0 && store.native_ports().opened_by(number, caller_id)) {
            if (method == "port.post") {
                JsonValue const* const message = args->get("message");
                store.native_ports().post(number, message && message->is_string() ? message->as_string() : "null");
            } else {
                store.native_ports().disconnect(number);
            }
            return ApiAnswer {};
        }
    }
    if (method.starts_with("port.") || method == "runtime.sendMessage" || method == "runtime.respond" || method == "runtime.decline"
        || method == "runtime.connect" || method == "tabs.sendMessage" || method == "tabs.connect" || method == "scripting.done")
        return messaging_call(store, bus, *caller, method, *args);
    if (method.starts_with("declarativeNetRequest."))
        return store.requests().rules_call(*caller, method.substr(22), *args);
    if (method.starts_with("cookies.")) {
        std::shared_ptr<Loaded const> const loaded = store.open(caller->extension);
        if (!loaded)
            return failed("The extension is no longer installed.");
        return cookies_call(store, *caller, *loaded, method.substr(8), *args);
    }
    if (method == "dns.resolve") {
        std::shared_ptr<Loaded const> const loaded = store.open(caller->extension);
        if (!loaded || !loaded->manifest.has_permission("dns"))
            return failed("The extension's manifest does not ask for dns.");
        return store.names().resolve(*caller, *args);
    }
    if (method.starts_with("idle.")) {
        std::shared_ptr<Loaded const> const loaded = store.open(caller->extension);
        if (!loaded || !loaded->manifest.has_permission("idle"))
            return failed("The extension's manifest does not ask for idle.");
        return store.idle().call(caller->extension, method.substr(5), *args);
    }
    if (method.starts_with("worker."))
        return store.requests().worker_call(*caller, method.substr(7), *args);
    if (method.starts_with("webRequest."))
        return store.requests().listeners_call(*caller, method.substr(11), *args);
    if (Scripts::answers(method)) {
        std::shared_ptr<Loaded const> const loaded = store.open(caller->extension);
        if (!loaded)
            return failed("The extension is no longer installed.");
        return store.scripts().call(*caller, *loaded, method, *args);
    }
    if (method.starts_with("contextMenus.")) {
        std::shared_ptr<Loaded const> const loaded = store.open(caller->extension);
        if (!loaded)
            return failed("The extension is no longer installed.");
        return store.menus().call(*caller, *loaded, method.substr(13), *args);
    }
    if (method == "permissions.getAll" || method == "permissions.contains") {
        std::shared_ptr<Loaded const> const loaded = store.open(caller->extension);
        if (!loaded)
            return failed("The extension is no longer installed.");
        ApiAnswer answer;
        if (method == "permissions.getAll") {
            answer.json = access_json(access_of(loaded->manifest));
            return answer;
        }
        std::string problem;
        std::optional<Access> const wanted = read_access(*args, problem);
        if (!wanted)
            return failed(problem);
        answer.json = holds(loaded->manifest, *wanted) ? "true" : "false";
        return answer;
    }
    if (method.starts_with("management."))
        return management_call(store, *caller, method.substr(11), *args);
    if (method == "runtime.getContexts") {
        // The parts of the extension that are running now: its background,
        // its popup, and its pages in tabs. (Its scripts in pages of the
        // web are no contexts of this list, as in Chrome.)
        JsonValue const* const filter = args->get("filter");
        auto const wanted = [&](std::string_view key, std::string_view value) {
            JsonValue const* const list = filter && filter->is_object() ? filter->get(key) : nullptr;
            if (!list || !list->is_array())
                return true;
            for (JsonValue const& one : list->as_array()) {
                if (one.is_string() && one.as_string() == value)
                    return true;
            }
            return false;
        };
        auto const wanted_number = [&](std::string_view key, double value) {
            JsonValue const* const list = filter && filter->is_object() ? filter->get(key) : nullptr;
            return !list || !list->is_array()
                || std::any_of(list->as_array().begin(), list->as_array().end(), [&](JsonValue const& one) { return one.is_number() && one.as_number() == value; });
        };
        JsonValue const* const wanted_private = filter && filter->is_object() ? filter->get("incognito") : nullptr;
        ApiAnswer answer;
        answer.json = "[";
        for (Context const& one : bus.contexts(caller->extension)) {
            if (one.kind == ContextKind::Content)
                continue;
            std::string_view const type = one.kind == ContextKind::Background ? "BACKGROUND" : one.offscreen ? "OFFSCREEN_DOCUMENT"
                : one.tab != 0 ? "TAB" : "POPUP";
            std::optional<net::Url> const url = net::parse_url(one.url);
            std::string const origin = url ? url->serialize_origin() : std::string();
            if (!wanted("contextTypes", type) || !wanted("documentUrls", one.url) || !wanted("documentOrigins", origin))
                continue;
            bool const worker = one.kind == ContextKind::Background && entry->manifest_version == 3;
            double window = -1;
            if (one.tab != 0) {
                std::optional<JsonValue> const tab = JsonValue::parse(bus.tab_told(one.tab, true));
                JsonValue const* const in = tab ? tab->get("windowId") : nullptr;
                window = in && in->is_number() ? in->as_number() : 1;
            }
            if (!wanted_number("tabIds", one.tab != 0 ? static_cast<double>(one.tab) : -1) || !wanted_number("windowIds", window)
                || !wanted_number("frameIds", worker ? -1 : 0) || !wanted("contextIds", "context-" + std::to_string(one.id))
                || !wanted("documentIds", worker ? std::string() : "document-" + std::to_string(one.id))
                || (wanted_private && wanted_private->is_bool() && wanted_private->as_bool() != one.private_tab))
                continue;
            answer.json += std::string(answer.json.size() > 1 ? "," : "") + "{\"contextType\":\"" + std::string(type) + "\",\"contextId\":"
                + json_string("context-" + std::to_string(one.id)) + ",\"tabId\":" + (one.tab != 0 ? std::to_string(one.tab) : std::string("-1"))
                + ",\"windowId\":" + std::to_string(static_cast<std::int64_t>(window)) + ",\"frameId\":" + (worker ? "-1" : "0") + ",\"incognito\":"
                + (one.private_tab ? "true" : "false");
            if (!worker) {
                answer.json += ",\"documentId\":" + json_string("document-" + std::to_string(one.id)) + ",\"documentUrl\":" + json_string(one.url)
                    + ",\"documentOrigin\":" + json_string(origin);
            }
            answer.json += "}";
        }
        answer.json += "]";
        return answer;
    }
    if (method == "runtime.getPlatformInfo") {
        ApiAnswer answer;
#if defined(_WIN32)
        std::string const os = "win";
#elif defined(__APPLE__)
        std::string const os = "mac";
#else
        std::string const os = "linux";
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
        std::string const arch = "arm64";
#else
        std::string const arch = "x86-64";
#endif
        answer.json = "{\"os\":\"" + os + "\",\"arch\":\"" + arch + "\",\"nacl_arch\":\"" + arch + "\"}";
        return answer;
    }
    return failed(std::string(method) + " is not supported yet.");
}

}
