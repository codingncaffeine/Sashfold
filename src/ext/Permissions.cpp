#include "ext/Permissions.h"

#include "core/Json.h"
#include "ext/Bus.h"

#include <algorithm>
#include <array>

namespace sashfold::ext {

namespace {

struct Warning {
    std::string_view permission;
    std::string_view words;
};

constexpr std::array<Warning, 25> warnings { {
    { "tabs", "Read your browsing history" },
    { "webNavigation", "Read your browsing history" },
    { "history", "Read and change your browsing history" },
    { "topSites", "Read a list of the websites you visit most" },
    { "sessions", "Read your browsing history" },
    { "bookmarks", "Read and change your bookmarks" },
    { "downloads", "Manage your downloads" },
    { "notifications", "Display notifications" },
    { "clipboardRead", "Read data you copy and paste" },
    { "clipboardWrite", "Modify data you copy and paste" },
    { "geolocation", "Detect your physical location" },
    { "nativeMessaging", "Communicate with cooperating native applications" },
    { "management", "Manage your extensions and themes" },
    { "privacy", "Change your privacy-related settings" },
    { "proxy", "Read and change all your data on all websites" },
    { "debugger", "Access the page debugger, and read and change all your data on all websites" },
    { "declarativeNetRequest", "Block content on any page" },
    { "declarativeNetRequestWithHostAccess", "Block content on the sites it can read" },
    { "webRequestBlocking", "Block content on the sites it can read" },
    { "browsingData", "Clear your browsing history, cookies and related data" },
    { "desktopCapture", "Capture content of your screen" },
    { "pageCapture", "Read and change all your data on all websites" },
    { "tabCapture", "Read and change all your data on all websites" },
    { "contentSettings", "Change what websites are allowed to do" },
    { "userScripts", "Run scripts from other sources on the sites it can read" },
} };

// A pattern's host as a reader would say it: "example.org", or "all sites
// under example.org".
std::string host_words(MatchPattern const& pattern)
{
    std::string_view text = pattern.text();
    std::size_t const scheme = text.find("://");
    if (scheme == std::string_view::npos)
        return std::string(text);
    text.remove_prefix(scheme + 3);
    text = text.substr(0, text.find('/'));
    if (text.starts_with("*."))
        return "all sites under " + std::string(text.substr(2));
    return std::string(text);
}

}

std::vector<std::string> permission_warnings(Manifest const& manifest)
{
    std::vector<std::string> out;
    auto const add = [&out](std::string line) {
        if (std::find(out.begin(), out.end(), line) == out.end())
            out.push_back(std::move(line));
    };
    // The sites: what its host permissions name, and what its scripts run on.
    std::vector<MatchPattern const*> sites;
    for (MatchPattern const& pattern : manifest.host_permissions)
        sites.push_back(&pattern);
    for (ContentScript const& script : manifest.content_scripts) {
        for (MatchPattern const& pattern : script.matches)
            sites.push_back(&pattern);
    }
    bool everywhere = false;
    std::vector<std::string> named;
    for (MatchPattern const* const pattern : sites) {
        if (pattern->covers_all_hosts()) {
            everywhere = true;
            continue;
        }
        std::string words = host_words(*pattern);
        if (!words.empty() && std::find(named.begin(), named.end(), words) == named.end())
            named.push_back(std::move(words));
    }
    if (everywhere) {
        add("Read and change all your data on all websites");
    } else if (!named.empty()) {
        std::string line = "Read and change your data on ";
        std::size_t const shown = std::min<std::size_t>(named.size(), 4);
        for (std::size_t i = 0; i < shown; ++i)
            line += (i == 0 ? "" : ", ") + named[i];
        if (named.size() > shown)
            line += " and " + std::to_string(named.size() - shown) + (named.size() - shown == 1 ? " other site" : " other sites");
        add(std::move(line));
    }
    for (std::string const& permission : manifest.permissions) {
        for (Warning const& warning : warnings) {
            if (warning.permission == permission) {
                // (Said already, in other words, by one that reads everything.)
                if (everywhere && warning.words == "Block content on the sites it can read")
                    add("Block content on any page");
                else
                    add(std::string(warning.words));
            }
        }
    }
    return out;
}

std::optional<Access> read_access(JsonValue const& from, std::string& problem)
{
    Access access;
    if (JsonValue const* const names = from.get("permissions"); names && names->is_array()) {
        for (JsonValue const& name : names->as_array()) {
            if (name.is_string() && std::find(access.permissions.begin(), access.permissions.end(), name.as_string()) == access.permissions.end())
                access.permissions.push_back(name.as_string());
        }
    }
    if (JsonValue const* const origins = from.get("origins"); origins && origins->is_array()) {
        for (JsonValue const& origin : origins->as_array()) {
            if (!origin.is_string())
                continue;
            std::optional<MatchPattern> pattern = MatchPattern::parse(origin.as_string());
            if (!pattern) {
                problem = "Invalid value for origin pattern " + origin.as_string() + ".";
                return std::nullopt;
            }
            if (std::find(access.origins.begin(), access.origins.end(), *pattern) == access.origins.end())
                access.origins.push_back(std::move(*pattern));
        }
    }
    return access;
}

std::string access_json(Access const& access)
{
    std::string out = "{\"permissions\":[";
    for (std::size_t i = 0; i < access.permissions.size(); ++i)
        out += (i ? "," : "") + json_quoted(access.permissions[i]);
    out += "],\"origins\":[";
    for (std::size_t i = 0; i < access.origins.size(); ++i)
        out += (i ? "," : "") + json_quoted(access.origins[i].text());
    return out + "]}";
}

namespace {

bool any_covers(std::vector<MatchPattern> const& patterns, MatchPattern const& wanted)
{
    return std::any_of(patterns.begin(), patterns.end(), [&](MatchPattern const& pattern) { return pattern.covers(wanted); });
}

}

Access access_of(Manifest const& manifest)
{
    return Access { manifest.permissions, manifest.host_permissions };
}

Access missing_from(Manifest const& manifest, Access const& wanted)
{
    Access out;
    for (std::string const& permission : wanted.permissions) {
        if (!manifest.has_permission(permission))
            out.permissions.push_back(permission);
    }
    for (MatchPattern const& origin : wanted.origins) {
        if (!any_covers(manifest.host_permissions, origin))
            out.origins.push_back(origin);
    }
    return out;
}

bool holds(Manifest const& manifest, Access const& wanted)
{
    return missing_from(manifest, wanted).empty();
}

std::optional<std::string> not_offered(Manifest const& manifest, Access const& wanted)
{
    for (std::string const& permission : wanted.permissions) {
        if (!manifest.asks_for(permission))
            return permission;
    }
    for (MatchPattern const& origin : wanted.origins) {
        if (!any_covers(manifest.host_permissions, origin) && !any_covers(manifest.optional_host_permissions, origin))
            return origin.text();
    }
    return std::nullopt;
}

std::vector<std::string> access_warnings(Access const& access)
{
    Manifest asked;
    asked.permissions = access.permissions;
    asked.host_permissions = access.origins;
    return permission_warnings(asked);
}

}
