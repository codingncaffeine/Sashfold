#include "ext/Store.h"

#include "ext/Mirror.h"

#include "core/Json.h"
#include "crypto/Sha2.h"
#include "ext/Permissions.h"
#include "platform/Random.h"
#include "platform/ReadFile.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <system_error>

namespace sashfold::ext {

namespace {

void say(std::vector<std::string>* problems, std::string text)
{
    if (problems)
        problems->push_back(std::move(text));
}

std::string json_string(std::string_view text)
{
    std::string out = "\"";
    for (unsigned char const c : text) {
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (c < 0x20) {
                char buffer[8];
                std::snprintf(buffer, sizeof buffer, "\\u%04x", c);
                out += buffer;
            } else {
                out.push_back(static_cast<char>(c));
            }
        }
    }
    out.push_back('"');
    return out;
}

// A version 4 UUID, in lowercase.
std::string random_uuid()
{
    std::array<std::uint8_t, 16> bytes {};
    platform::fill_random(bytes);
    bytes[6] = static_cast<std::uint8_t>((bytes[6] & 0x0F) | 0x40);
    bytes[8] = static_cast<std::uint8_t>((bytes[8] & 0x3F) | 0x80);
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10)
            out.push_back('-');
        out.push_back(digits[bytes[i] >> 4]);
        out.push_back(digits[bytes[i] & 0x0F]);
    }
    return out;
}

// An identity as a folder's name: what is no letter, digit, dot, dash or
// underscore (a Firefox id's braces and its @) becomes an underscore.
std::string folder_name_of(std::string_view id)
{
    std::string out;
    for (char const c : id) {
        bool const plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_';
        out.push_back(plain ? c : '_');
    }
    return out.empty() ? std::string("extension") : out;
}

std::string_view container_name(Container container)
{
    switch (container) {
    case Container::Folder:
        return "folder";
    case Container::Xpi:
        return "xpi";
    case Container::Crx:
        return "crx";
    }
    return "folder";
}

std::string_view signature_name(Signature signature)
{
    switch (signature) {
    case Signature::None:
        return "none";
    case Signature::Verified:
        return "verified";
    case Signature::Broken:
        return "broken";
    }
    return "none";
}

// Whether a signing certificate's name is that add-on's: its id, or — for
// an id too long for a certificate's name — the SHA-256 of it in hex.
bool signed_for(std::string_view certificate_name, std::string_view id)
{
    if (certificate_name == id)
        return true;
    crypto::Sha256 hash;
    hash.update(std::span<std::uint8_t const>(reinterpret_cast<std::uint8_t const*>(id.data()), id.size()));
    std::string hex;
    for (std::uint8_t const byte : hash.finish()) {
        hex.push_back("0123456789abcdef"[byte >> 4]);
        hex.push_back("0123456789abcdef"[byte & 15]);
    }
    return certificate_name == hex;
}

std::string text_of(JsonValue const& object, std::string_view key)
{
    JsonValue const* const value = object.get(key);
    return value && value->is_string() ? value->as_string() : std::string {};
}

}

Store::Store()
    : m_requests(std::make_unique<Requests>(*this))
    , m_scripts(std::make_unique<Scripts>(*this))
    , m_menus(std::make_unique<Menus>(*this))
    , m_native(std::make_unique<NativePorts>(*this))
    , m_names(std::make_unique<Names>(m_bus))
    , m_idle(std::make_unique<Idle>(m_bus))
{
}

Store::~Store() = default;

void Store::set_cookie_jars(std::function<net::CookieJar*(bool private_tabs, std::string_view container)> jars)
{
    std::lock_guard lock(m_mutex);
    m_cookie_jars = std::move(jars);
}

net::CookieJar* Store::cookie_jar(bool private_tabs, std::string_view container) const
{
    std::function<net::CookieJar*(bool, std::string_view)> jars;
    {
        std::lock_guard lock(m_mutex);
        jars = m_cookie_jars;
    }
    return jars ? jars(private_tabs, container) : nullptr;
}

void Store::set_containers(std::vector<ContainerRef> containers)
{
    std::lock_guard lock(m_mutex);
    m_containers = std::move(containers);
}

std::vector<Store::ContainerRef> Store::containers() const
{
    std::lock_guard lock(m_mutex);
    return m_containers;
}

std::string Store::folder_of(std::string_view id) const
{
    std::lock_guard lock(m_mutex);
    return m_directory.empty() ? std::string() : (std::filesystem::path(m_directory) / folder_name_of(id)).string();
}

void Store::set_directory(std::string directory)
{
    std::lock_guard lock(m_mutex);
    m_directory = std::move(directory);
}

void Store::set_locale(std::string locale)
{
    Telling const telling(*this);
    std::lock_guard lock(m_mutex);
    if (m_locale != locale)
        m_open.clear();
    m_locale = std::move(locale);
}

std::vector<Installed> Store::list() const
{
    std::lock_guard lock(m_mutex);
    return m_list;
}

std::optional<Installed> Store::find(std::string_view id) const
{
    std::lock_guard lock(m_mutex);
    for (Installed const& entry : m_list) {
        if (entry.id == id)
            return entry;
    }
    return std::nullopt;
}

std::optional<Installed> Store::find_host(std::string_view host) const
{
    std::lock_guard lock(m_mutex);
    for (Installed const& entry : m_list) {
        if (entry.host == host)
            return entry;
    }
    return std::nullopt;
}

std::string Store::locale() const
{
    std::lock_guard lock(m_mutex);
    return m_locale;
}

void Store::set_listener(std::function<void(Store&)> listener)
{
    std::lock_guard lock(m_mutex);
    m_listener = std::move(listener);
}

namespace {

thread_local int tellings = 0;

}

Store::Telling::Telling(Store& store)
    : m_store(store)
{
    ++tellings;
}

Store::Telling::~Telling()
{
    if (--tellings > 0)
        return;
    std::function<void(Store&)> listener;
    {
        std::lock_guard lock(m_store.m_mutex);
        listener = m_store.m_listener;
    }
    if (listener)
        listener(m_store);
}

void Store::mirror(Mirror mirror, File file)
{
    std::map<std::string, Scripts::Registered, std::less<>> scripts;
    std::vector<Installed> list;
    for (Mirror::One& one : mirror.extensions) {
        scripts.insert_or_assign(one.entry.id, std::move(one.registered));
        list.push_back(std::move(one.entry));
    }
    m_scripts->hear(std::move(scripts));
    std::lock_guard lock(m_mutex);
    // (An open one is opened anew where what it was opened from has changed.)
    std::erase_if(m_open, [&](auto const& open) {
        Installed const& was = open.second->entry;
        return m_locale != mirror.locale || std::none_of(list.begin(), list.end(), [&](Installed const& is) {
            return is.id == was.id && is.host == was.host && is.revision == was.revision && is.version == was.version
                && is.private_allowed == was.private_allowed && is.granted.permissions == was.granted.permissions && is.granted.origins == was.granted.origins;
        });
    });
    m_locale = std::move(mirror.locale);
    m_mirror_testing = mirror.testing;
    m_list = std::move(list);
    m_file = std::move(file);
    ++m_changes;
}

std::uint64_t Store::changes() const
{
    std::lock_guard lock(m_mutex);
    return m_changes;
}

std::optional<std::string> Store::install(std::string const& path, std::int64_t now, std::vector<std::string>* problems)
{
    std::error_code error;
    std::filesystem::path where(path);
    if (std::filesystem::is_regular_file(where, error) && where.filename() == "manifest.json")
        where = where.parent_path();
    if (std::filesystem::is_directory(where, error)) {
        std::optional<Package> const package = Package::open_path(where.string(), problems);
        if (!package)
            return std::nullopt;
        return adopt(*package, nullptr, where.filename().string(), now, problems);
    }
    std::optional<std::string> const read = platform::read_file(where);
    if (!read) {
        say(problems, path + " could not be read");
        return std::nullopt;
    }
    std::vector<std::uint8_t> bytes(read->begin(), read->end());
    return install_archive(std::move(bytes), where.filename().string(), now, problems);
}

std::optional<std::string> Store::install_archive(std::vector<std::uint8_t> bytes, std::string const& named, std::int64_t now,
    std::vector<std::string>* problems)
{
    std::optional<Package> const package = Package::open_archive(bytes, named, problems);
    if (!package)
        return std::nullopt;
    return adopt(*package, &bytes, named, now, problems);
}

std::optional<Store::Inspected> Store::inspect(Package const& package, std::string const& named, std::vector<std::string>* problems) const
{
    if (package.signature() == Signature::Broken) {
        say(problems, named + " was changed after it was signed, and is not installed");
        return std::nullopt;
    }
    std::optional<std::string> const text = package.read_text("manifest.json");
    std::optional<Manifest> manifest = text ? parse_manifest(*text, problems) : std::nullopt;
    if (!manifest) {
        if (!text)
            say(problems, named + ": its manifest.json could not be read");
        return std::nullopt;
    }
    // A theme, a language pack or a dictionary says so by its key. (A
    // manifest that names nothing that runs is an extension all the same, as
    // in both browsers: its pages may be opened by their addresses.)
    std::optional<JsonValue> const keys = JsonValue::parse(manifest_json_text(*text));
    if (keys && (keys->get("theme") || keys->get("langpack_id") || keys->get("dictionaries")) && !manifest->background.present()
        && manifest->content_scripts.empty() && !manifest->action) {
        say(problems, named + " holds nothing that runs: it is not an extension (a theme is put on from the themes page)");
        return std::nullopt;
    }

    Installed entry;
    entry.container = package.container();
    entry.signature = package.signature();
    entry.manifest_version = manifest->manifest_version;
    entry.version = manifest->version;
    entry.private_refused = manifest->incognito == "not_allowed";
    entry.options_page = manifest->options_page;
    // Whose package it is: a .crx is Chrome's and an .xpi Firefox's; a
    // folder is Firefox's when its manifest names a Firefox identity and
    // gives no Chrome key.
    if (package.container() == Container::Crx)
        entry.flavor = Flavor::Chrome;
    else if (package.container() == Container::Xpi)
        entry.flavor = Flavor::Firefox;
    else
        entry.flavor = !manifest->gecko_id.empty() && manifest->chrome_key.empty() ? Flavor::Firefox : Flavor::Chrome;

    if (entry.flavor == Flavor::Chrome) {
        entry.id = package.carried_id();
        if (entry.id.empty())
            entry.id = id_from_manifest_key(manifest->chrome_key);
        if (entry.id.empty())
            entry.id = id_from_folder(package.folder());
    } else {
        // A signed package was signed for one add-on, which its manifest
        // may name too: the same one, or the package is another's.
        if (package.signature() == Signature::Verified && !manifest->gecko_id.empty() && !signed_for(package.carried_id(), manifest->gecko_id)) {
            say(problems, named + " was signed for another add-on (" + package.carried_id() + "), and is not installed");
            return std::nullopt;
        }
        entry.id = !manifest->gecko_id.empty() ? manifest->gecko_id : package.carried_id();
        if (entry.id.empty()) {
            // An unsigned archive naming no identity: one from its name, as
            // Firefox gives a temporary add-on.
            std::string const from_name = id_from_folder(manifest->name);
            entry.id = from_name.substr(0, 16) + "@temporary-addon";
        }
    }
    std::string locale;
    {
        std::lock_guard lock(m_mutex);
        locale = m_locale;
    }
    Messages const words = Messages::load(package, manifest->default_locale, locale, entry.host.empty() ? entry.id : entry.host, entry.flavor == Flavor::Firefox);
    entry.name = words.localize(manifest->name);
    entry.description = words.localize(manifest->description);
    if (entry.name.empty())
        entry.name = manifest->name;
    return Inspected { std::move(entry), std::move(*manifest) };
}

std::optional<std::string> Store::adopt(Package const& package, std::vector<std::uint8_t> const* archive, std::string const& named,
    std::int64_t now, std::vector<std::string>* problems)
{
    Telling const telling(*this);
    std::optional<Inspected> inspected = inspect(package, named, problems);
    if (!inspected)
        return std::nullopt;
    Installed entry = std::move(inspected->entry);
    entry.installed_at = now;

    std::lock_guard lock(m_mutex);
    if (m_directory.empty()) {
        say(problems, "There is no profile to keep extensions in.");
        return std::nullopt;
    }
    auto const earlier = std::find_if(m_list.begin(), m_list.end(), [&](Installed const& one) { return one.id == entry.id; });
    entry.news = earlier != m_list.end() ? "update" : "install";
    entry.revision = ++m_revisions; // a number no earlier installing had
    if (earlier != m_list.end()) {
        entry.previous_version = earlier->version;
        entry.host = earlier->host;
        entry.enabled = earlier->enabled;
        entry.private_allowed = earlier->private_allowed && !entry.private_refused;
        entry.installed_at = earlier->installed_at;
        entry.proxy = earlier->proxy;
        entry.granted = earlier->granted;
    } else {
        entry.host = entry.flavor == Flavor::Firefox ? random_uuid() : entry.id;
    }

    std::error_code error;
    if (archive) {
        std::filesystem::path const folder = std::filesystem::path(m_directory) / folder_name_of(entry.id);
        std::filesystem::create_directories(folder, error);
        std::filesystem::path const file
            = folder / (folder_name_of(entry.version) + (package.container() == Container::Crx ? ".crx" : ".xpi"));
        // Written whole beside its place and moved into it, so that a
        // package half written is never the one that is read.
        std::filesystem::path const arriving = file.string() + ".part";
        {
            std::ofstream out(arriving, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<char const*>(archive->data()), static_cast<std::streamsize>(archive->size()));
            if (!out) {
                say(problems, named + " could not be written into the profile");
                std::filesystem::remove(arriving, error);
                return std::nullopt;
            }
        }
        std::filesystem::rename(arriving, file, error);
        if (error) {
            say(problems, named + " could not be written into the profile");
            std::filesystem::remove(arriving, error);
            return std::nullopt;
        }
        entry.path = file.string();
        // The version it takes the place of.
        if (earlier != m_list.end() && !earlier->unpacked() && earlier->path != entry.path)
            std::filesystem::remove(earlier->path, error);
    } else {
        entry.path = package.folder();
    }

    std::string const id = entry.id;
    if (earlier != m_list.end())
        *earlier = std::move(entry);
    else
        m_list.push_back(std::move(entry));
    std::erase_if(m_open, [&](auto const& open) { return open.first == id; });
    ++m_changes;
    return id;
}

std::optional<Offer> Store::make_offer(Package const& package, std::string path, std::vector<std::uint8_t> bytes, std::string const& named,
    std::vector<std::string>* problems)
{
    std::optional<Inspected> inspected = inspect(package, named, problems);
    if (!inspected)
        return std::nullopt;
    Pending pending;
    pending.offer.entry = std::move(inspected->entry);
    pending.offer.warnings = permission_warnings(inspected->manifest);
    pending.path = std::move(path);
    pending.bytes = std::move(bytes);
    pending.named = named;
    std::lock_guard lock(m_mutex);
    if (m_directory.empty()) {
        say(problems, "There is no profile to keep extensions in.");
        return std::nullopt;
    }
    for (Installed const& one : m_list) {
        if (one.id == pending.offer.entry.id)
            pending.offer.installed_version = one.version;
    }
    pending.offer.token = m_next_token++;
    // The last few offers are kept; an older one has been walked away from.
    if (m_pending.size() >= 4)
        m_pending.erase(m_pending.begin());
    m_pending.push_back(std::move(pending));
    return m_pending.back().offer;
}

std::optional<Offer> Store::offer(std::string const& path, std::vector<std::string>* problems)
{
    std::error_code error;
    std::filesystem::path where(path);
    if (std::filesystem::is_regular_file(where, error) && where.filename() == "manifest.json")
        where = where.parent_path();
    std::optional<Package> const package = Package::open_path(where.string(), problems);
    if (!package)
        return std::nullopt;
    return make_offer(*package, where.string(), {}, where.filename().string(), problems);
}

std::optional<Offer> Store::offer_archive(std::vector<std::uint8_t> bytes, std::string const& named, std::vector<std::string>* problems)
{
    std::optional<Package> const package = Package::open_archive(bytes, named, problems);
    if (!package)
        return std::nullopt;
    return make_offer(*package, {}, std::move(bytes), named, problems);
}

std::optional<Offer> Store::offered(std::uint64_t token) const
{
    std::lock_guard lock(m_mutex);
    for (Pending const& pending : m_pending) {
        if (pending.offer.token == token)
            return pending.offer;
    }
    return std::nullopt;
}

std::optional<std::string> Store::accept(std::uint64_t token, std::int64_t now, std::vector<std::string>* problems)
{
    Pending taken;
    {
        std::lock_guard lock(m_mutex);
        auto const found = std::find_if(m_pending.begin(), m_pending.end(), [&](Pending const& one) { return one.offer.token == token; });
        if (found == m_pending.end()) {
            say(problems, "That offer is no longer there: choose the extension again.");
            return std::nullopt;
        }
        taken = std::move(*found);
        m_pending.erase(found);
    }
    if (!taken.path.empty())
        return install(taken.path, now, problems);
    return install_archive(std::move(taken.bytes), taken.named, now, problems);
}

void Store::decline(std::uint64_t token)
{
    std::lock_guard lock(m_mutex);
    std::erase_if(m_pending, [&](Pending const& one) { return one.offer.token == token; });
}

void Store::set_sources(std::string catalog, std::string chrome_packages)
{
    std::lock_guard lock(m_mutex);
    m_catalog = std::move(catalog);
    m_chrome_packages = std::move(chrome_packages);
}

std::string Store::catalog() const
{
    std::lock_guard lock(m_mutex);
    return m_catalog;
}

std::string Store::chrome_packages() const
{
    std::lock_guard lock(m_mutex);
    return m_chrome_packages;
}

bool Store::remove(std::string_view id)
{
    Telling const telling(*this);
    m_scripts->forget(id);
    m_menus->forget(id);
    std::lock_guard lock(m_mutex);
    auto const found = std::find_if(m_list.begin(), m_list.end(), [&](Installed const& one) { return one.id == id; });
    if (found == m_list.end())
        return false;
    if (!m_directory.empty()) {
        // Its folder in the profile — its package's copy and what it stored
        // — and only that: the path removed is put together from the
        // profile's own, never read from the list. A developer's folder is
        // somewhere else, and stays.
        std::error_code error;
        std::filesystem::path const folder = std::filesystem::path(m_directory) / folder_name_of(found->id);
        if (folder.parent_path() == std::filesystem::path(m_directory))
            std::filesystem::remove_all(folder, error);
    }
    std::erase_if(m_open, [&](auto const& open) { return open.first == id; });
    std::erase_if(m_storages, [&](auto const& kept) { return kept.first == id; });
    m_list.erase(found);
    ++m_changes;
    return true;
}

bool Store::set_enabled(std::string_view id, bool enabled)
{
    Telling const telling(*this);
    if (!enabled) {
        m_scripts->end_session(id);
        m_menus->end_session(id);
    }
    std::lock_guard lock(m_mutex);
    for (Installed& entry : m_list) {
        if (entry.id != id)
            continue;
        if (entry.enabled != enabled) {
            entry.enabled = enabled;
            ++m_changes;
        }
        return true;
    }
    return false;
}

std::optional<std::pair<std::string, std::string>> Store::take_news(std::string_view id)
{
    std::lock_guard lock(m_mutex);
    for (Installed& entry : m_list) {
        if (entry.id != id || entry.news.empty())
            continue;
        return std::make_pair(std::exchange(entry.news, {}), entry.previous_version);
    }
    return std::nullopt;
}

bool Store::set_proxy(std::string_view id, std::string value_json)
{
    std::lock_guard lock(m_mutex);
    for (Installed& entry : m_list) {
        if (entry.id != id)
            continue;
        if (entry.proxy != value_json) {
            entry.proxy = std::move(value_json);
            ++m_changes;
        }
        return true;
    }
    return false;
}

std::optional<Access> Store::grant(std::string_view id, Access const& access)
{
    std::optional<Telling> telling(std::in_place, *this);
    std::shared_ptr<Loaded const> const loaded = open(id);
    if (!loaded)
        return std::nullopt;
    Access fresh = missing_from(loaded->manifest, access);
    std::unique_lock lock(m_mutex);
    auto const entry = std::find_if(m_list.begin(), m_list.end(), [&](Installed const& one) { return one.id == id; });
    if (entry == m_list.end())
        return std::nullopt;
    if (fresh.empty())
        return fresh;
    for (std::string const& permission : fresh.permissions) {
        if (std::find(entry->granted.permissions.begin(), entry->granted.permissions.end(), permission) == entry->granted.permissions.end())
            entry->granted.permissions.push_back(permission);
    }
    for (MatchPattern const& origin : fresh.origins) {
        if (std::find(entry->granted.origins.begin(), entry->granted.origins.end(), origin) == entry->granted.origins.end())
            entry->granted.origins.push_back(origin);
    }
    std::erase_if(m_open, [&](auto const& one) { return one.first == id; });
    ++m_changes;
    lock.unlock();
    telling.reset(); // the pages first: the extension may go on at once
    m_bus.post_all(id, "{\"type\":\"event\",\"name\":\"permissions.onAdded\",\"args\":[" + access_json(fresh) + "]}",
        [](Context const& context) { return context.kind != ContextKind::Content; });
    return fresh;
}

std::optional<Access> Store::revoke(std::string_view id, Access const& access)
{
    std::optional<Telling> telling(std::in_place, *this);
    std::unique_lock lock(m_mutex);
    auto const entry = std::find_if(m_list.begin(), m_list.end(), [&](Installed const& one) { return one.id == id; });
    if (entry == m_list.end())
        return std::nullopt;
    Access gone;
    std::erase_if(entry->granted.permissions, [&](std::string const& held) {
        bool const goes = std::find(access.permissions.begin(), access.permissions.end(), held) != access.permissions.end();
        if (goes)
            gone.permissions.push_back(held);
        return goes;
    });
    std::erase_if(entry->granted.origins, [&](MatchPattern const& held) {
        bool const goes = std::any_of(access.origins.begin(), access.origins.end(), [&](MatchPattern const& one) { return one.covers(held); });
        if (goes)
            gone.origins.push_back(held);
        return goes;
    });
    if (gone.empty())
        return gone;
    std::erase_if(m_open, [&](auto const& one) { return one.first == id; });
    ++m_changes;
    lock.unlock();
    telling.reset(); // the pages first: the extension may go on at once
    m_bus.post_all(id, "{\"type\":\"event\",\"name\":\"permissions.onRemoved\",\"args\":[" + access_json(gone) + "]}",
        [](Context const& context) { return context.kind != ContextKind::Content; });
    return gone;
}

bool Store::may_reach(std::string_view id, net::Url const& url) const
{
    {
        // (An open one serves here even for a developer's folder: this is
        // asked for every request its pages make.)
        std::lock_guard lock(m_mutex);
        for (auto const& [open_id, loaded] : m_open) {
            if (open_id == id)
                return loaded->manifest.has_host_access(url);
        }
    }
    std::shared_ptr<Loaded const> const loaded = open(id);
    return loaded && loaded->manifest.has_host_access(url);
}

bool Store::set_private_allowed(std::string_view id, bool allowed)
{
    Telling const telling(*this);
    std::lock_guard lock(m_mutex);
    for (Installed& entry : m_list) {
        if (entry.id != id)
            continue;
        if (allowed && entry.private_refused)
            return false;
        if (entry.private_allowed != allowed) {
            entry.private_allowed = allowed;
            ++m_changes;
        }
        return true;
    }
    return false;
}

std::shared_ptr<Loaded const> Store::open(std::string_view id, std::vector<std::string>* problems) const
{
    std::lock_guard lock(m_mutex);
    for (auto const& [open_id, loaded] : m_open) {
        // A developer's folder is read anew each time: it is what they edit.
        if (open_id == id && !loaded->entry.unpacked())
            return loaded;
    }
    auto const found = std::find_if(m_list.begin(), m_list.end(), [&](Installed const& one) { return one.id == id; });
    if (found == m_list.end())
        return nullptr;
    std::optional<Package> package = m_file
        ? Package::elsewhere(found->container, [file = m_file, whose = *found](std::string const& path) { return file(whose, path); })
        : Package::open_path(found->path, problems);
    if (!package || package->signature() == Signature::Broken)
        return nullptr;
    std::optional<std::string> const text = package->read_text("manifest.json");
    std::optional<Manifest> manifest = text ? parse_manifest(*text, problems) : std::nullopt;
    if (!manifest)
        return nullptr;
    Messages words = Messages::load(*package, manifest->default_locale, m_locale, found->host, found->flavor == Flavor::Firefox);
    // What the reader granted counts for as long as the manifest still says
    // the extension may ask for it: a later version may not.
    Access added;
    for (std::string const& permission : found->granted.permissions) {
        if (!not_offered(*manifest, Access { { permission }, {} }))
            added.permissions.push_back(permission);
    }
    for (MatchPattern const& origin : found->granted.origins) {
        if (!not_offered(*manifest, Access { {}, { origin } }))
            added.origins.push_back(origin);
    }
    added = missing_from(*manifest, added);
    manifest->permissions.insert(manifest->permissions.end(), added.permissions.begin(), added.permissions.end());
    manifest->host_permissions.insert(manifest->host_permissions.end(), added.origins.begin(), added.origins.end());
    auto loaded = std::make_shared<Loaded const>(Loaded { *found, std::move(*package), std::move(*manifest), std::move(added), std::move(words) });
    std::erase_if(m_open, [&](auto const& open) { return open.first == id; });
    m_open.emplace_back(std::string(id), loaded);
    return loaded;
}

std::shared_ptr<Storage> Store::storage(std::string_view id)
{
    std::lock_guard lock(m_mutex);
    for (auto const& [kept_id, storage] : m_storages) {
        if (kept_id == id)
            return storage;
    }
    bool const installed = std::any_of(m_list.begin(), m_list.end(), [&](Installed const& one) { return one.id == id; });
    if (!installed || m_directory.empty())
        return nullptr;
    std::filesystem::path const file = std::filesystem::path(m_directory) / folder_name_of(id) / "storage.json";
    auto storage = std::make_shared<Storage>(file.string());
    m_storages.emplace_back(std::string(id), storage);
    return storage;
}

void Store::set_test_listener(std::function<void(std::string const& id, std::string const& json)> listener)
{
    Telling const telling(*this);
    std::lock_guard<std::mutex> const hold(m_mutex);
    m_test_listener = std::move(listener);
}

bool Store::testing() const
{
    std::lock_guard<std::mutex> const hold(m_mutex);
    return m_mirror_testing || m_test_listener;
}

void Store::test_said(std::string const& id, std::string const& json) const
{
    std::function<void(std::string const& id, std::string const& json)> listener;
    {
        std::lock_guard<std::mutex> const hold(m_mutex);
        listener = m_test_listener;
    }
    if (listener)
        listener(id, json);
}

std::string Store::json() const
{
    std::lock_guard lock(m_mutex);
    std::string out = "{\n  \"extensions\": [";
    bool first = true;
    for (Installed const& entry : m_list) {
        out += first ? "\n" : ",\n";
        first = false;
        out += "    { \"id\": " + json_string(entry.id);
        out += ", \"flavor\": " + std::string(entry.flavor == Flavor::Firefox ? "\"firefox\"" : "\"chrome\"");
        out += ", \"host\": " + json_string(entry.host);
        out += ", \"name\": " + json_string(entry.name);
        out += ", \"version\": " + json_string(entry.version);
        out += ", \"description\": " + json_string(entry.description);
        out += ", \"path\": " + json_string(entry.path);
        out += ", \"options\": " + json_string(entry.options_page);
        out += ", \"container\": \"" + std::string(container_name(entry.container)) + "\"";
        out += ", \"signature\": \"" + std::string(signature_name(entry.signature)) + "\"";
        out += ", \"manifest_version\": " + std::to_string(entry.manifest_version);
        out += ", \"enabled\": " + std::string(entry.enabled ? "true" : "false");
        out += ", \"private\": " + std::string(entry.private_allowed ? "true" : "false");
        out += ", \"private_refused\": " + std::string(entry.private_refused ? "true" : "false");
        if (!entry.proxy.empty())
            out += ", \"proxy\": " + json_string(entry.proxy);
        if (!entry.granted.empty())
            out += ", \"granted\": " + access_json(entry.granted);
        out += ", \"installed\": " + std::to_string(entry.installed_at) + " }";
    }
    out += first ? "]\n}\n" : "\n  ]\n}\n";
    return out;
}

bool Store::restore(std::string_view json)
{
    Telling const telling(*this);
    std::optional<JsonValue> const parsed = JsonValue::parse(json);
    JsonValue const* const list = parsed ? parsed->get("extensions") : nullptr;
    if (!list || !list->is_array())
        return false;
    std::vector<Installed> restored;
    for (JsonValue const& item : list->as_array()) {
        if (!item.is_object())
            continue;
        Installed entry;
        entry.id = text_of(item, "id");
        entry.host = text_of(item, "host");
        entry.path = text_of(item, "path");
        if (entry.id.empty() || entry.host.empty() || entry.path.empty())
            continue;
        entry.flavor = text_of(item, "flavor") == "firefox" ? Flavor::Firefox : Flavor::Chrome;
        entry.name = text_of(item, "name");
        entry.version = text_of(item, "version");
        entry.description = text_of(item, "description");
        entry.options_page = text_of(item, "options");
        std::string const container = text_of(item, "container");
        entry.container = container == "xpi" ? Container::Xpi : container == "crx" ? Container::Crx : Container::Folder;
        std::string const signature = text_of(item, "signature");
        entry.signature = signature == "verified" ? Signature::Verified : Signature::None;
        if (JsonValue const* const version = item.get("manifest_version"); version && version->is_number())
            entry.manifest_version = static_cast<int>(version->as_number());
        if (JsonValue const* const enabled = item.get("enabled"); enabled && enabled->is_bool())
            entry.enabled = enabled->as_bool();
        if (JsonValue const* const refused = item.get("private_refused"); refused && refused->is_bool())
            entry.private_refused = refused->as_bool();
        if (JsonValue const* const allowed = item.get("private"); allowed && allowed->is_bool())
            entry.private_allowed = allowed->as_bool() && !entry.private_refused;
        if (JsonValue const* const installed = item.get("installed"); installed && installed->is_number())
            entry.installed_at = static_cast<std::int64_t>(installed->as_number());
        if (JsonValue const* const proxy = item.get("proxy"); proxy && proxy->is_string())
            entry.proxy = proxy->as_string();
        if (JsonValue const* const granted = item.get("granted"); granted && granted->is_object()) {
            std::string problem;
            entry.granted = read_access(*granted, problem).value_or(Access {});
        }
        bool const repeated = std::any_of(restored.begin(), restored.end(),
            [&](Installed const& one) { return one.id == entry.id || one.host == entry.host; });
        if (!repeated)
            restored.push_back(std::move(entry));
    }
    std::lock_guard lock(m_mutex);
    m_list = std::move(restored);
    m_open.clear();
    ++m_changes;
    return true;
}

}
