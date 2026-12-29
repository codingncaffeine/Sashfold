#include "ext/Permissions.h"

#include <algorithm>
#include <array>

namespace sashfold::ext {

namespace {

struct Warning {
    std::string_view permission;
    std::string_view words;
};

constexpr std::array<Warning, 22> warnings { {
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

}
