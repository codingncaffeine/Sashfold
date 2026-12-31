#include "ext/Manifest.h"

#include "core/Json.h"

#include <algorithm>
#include <array>
#include <charconv>

namespace sashfold::ext {

namespace {

// The manifest's text without its comments: `//` outside a string to the
// end of the line. The line breaks stay, so a parser's position still means
// the line the author wrote.
std::string without_comments(std::string_view text)
{
    if (text.starts_with("\xEF\xBB\xBF"))
        text.remove_prefix(3);
    std::string out;
    out.reserve(text.size());
    bool in_string = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        char const c = text[i];
        if (in_string) {
            out.push_back(c);
            if (c == '\\' && i + 1 < text.size())
                out.push_back(text[++i]);
            else if (c == '"')
                in_string = false;
            continue;
        }
        if (c == '"') {
            in_string = true;
        } else if (c == '/' && i + 1 < text.size() && text[i + 1] == '/') {
            while (i < text.size() && text[i] != '\n')
                ++i;
            if (i < text.size())
                out.push_back('\n');
            continue;
        }
        out.push_back(c);
    }
    return out;
}

void say(std::vector<std::string>* problems, std::string text)
{
    if (problems)
        problems->push_back(std::move(text));
}

std::string text_of(JsonValue const* value)
{
    return value && value->is_string() ? value->as_string() : std::string {};
}

bool flag_of(JsonValue const* value, bool otherwise)
{
    return value && value->is_bool() ? value->as_bool() : otherwise;
}

std::vector<std::string> texts_of(JsonValue const* value)
{
    std::vector<std::string> out;
    if (value && value->is_array()) {
        for (JsonValue const& item : value->as_array()) {
            if (item.is_string())
                out.push_back(item.as_string());
        }
    }
    return out;
}

std::vector<MatchPattern> patterns_of(JsonValue const* value, std::string_view where, std::vector<std::string>* problems)
{
    std::vector<MatchPattern> out;
    for (std::string const& text : texts_of(value)) {
        if (std::optional<MatchPattern> pattern = MatchPattern::parse(text))
            out.push_back(std::move(*pattern));
        else
            say(problems, std::string(where) + ": \"" + text + "\" is not a match pattern");
    }
    return out;
}

// A path as the package spells it: no leading slash, so that "/popup.html"
// and "popup.html" name one file.
std::string path_of(JsonValue const* value)
{
    std::string path = text_of(value);
    while (!path.empty() && path.front() == '/')
        path.erase(path.begin());
    return path;
}

std::vector<std::string> paths_of(JsonValue const* value)
{
    std::vector<std::string> out = texts_of(value);
    for (std::string& path : out) {
        while (!path.empty() && path.front() == '/')
            path.erase(path.begin());
    }
    return out;
}

IconSet icons_of(JsonValue const* value)
{
    IconSet icons;
    if (!value)
        return icons;
    if (value->is_string()) {
        icons[0] = path_of(value);
    } else if (value->is_object()) {
        for (JsonValue::Member const& member : value->as_object()) {
            int size = 0;
            auto const [end, error] = std::from_chars(member.first.data(), member.first.data() + member.first.size(), size);
            if (error != std::errc {} || end != member.first.data() + member.first.size() || !member.second.is_string())
                continue;
            icons[size] = path_of(&member.second);
        }
    }
    return icons;
}

ToolbarButton button_of(JsonValue const& value)
{
    ToolbarButton button;
    button.title = text_of(value.get("default_title"));
    button.popup = path_of(value.get("default_popup"));
    button.icons = icons_of(value.get("default_icon"));
    return button;
}

// Whether a V2 permission is a host rather than an API's name: the API
// names have no colon and no angle bracket.
bool looks_like_a_host(std::string_view permission)
{
    return permission == "<all_urls>" || permission.find("://") != std::string_view::npos;
}

void read_permissions(JsonValue const* list, std::string_view where, std::vector<std::string>& names,
    std::vector<MatchPattern>& hosts, std::vector<std::string>* problems)
{
    for (std::string const& permission : texts_of(list)) {
        if (!looks_like_a_host(permission)) {
            if (std::find(names.begin(), names.end(), permission) == names.end())
                names.push_back(permission);
            continue;
        }
        if (std::optional<MatchPattern> pattern = MatchPattern::parse(permission)) {
            if (std::find(hosts.begin(), hosts.end(), *pattern) == hosts.end())
                hosts.push_back(std::move(*pattern));
        } else {
            say(problems, std::string(where) + ": \"" + permission + "\" is not a match pattern");
        }
    }
}

std::string_view system_key_name()
{
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "mac";
#else
    return "linux";
#endif
}

constexpr std::array<std::string_view, 11> passed_over_keys {
    // Read by a store or a build tool, or saying nothing a browser acts on.
    "$schema", "developer", "offline_enabled", "storage", "differential_fingerprint", "browser_style",
    "externally_connectable", "oauth2", "cross_origin_embedder_policy", "cross_origin_opener_policy", "export"
};

}

std::string manifest_json_text(std::string_view text)
{
    return without_comments(text);
}

std::string pick_icon(IconSet const& icons, int size)
{
    if (icons.empty())
        return {};
    for (auto const& [have, path] : icons) {
        if (have >= size)
            return path;
    }
    return icons.rbegin()->second;
}

bool ContentScript::applies_to(net::Url const& url, bool top_frame) const
{
    if (!top_frame && !all_frames)
        return false;
    bool matched = false;
    for (MatchPattern const& pattern : matches) {
        if (pattern.matches(url)) {
            matched = true;
            break;
        }
    }
    if (!matched)
        return false;
    for (MatchPattern const& pattern : exclude_matches) {
        if (pattern.matches(url))
            return false;
    }
    std::string const spelled = url.serialize(true);
    if (!include_globs.empty()) {
        bool included = false;
        for (std::string const& glob : include_globs) {
            if (glob_matches(glob, spelled)) {
                included = true;
                break;
            }
        }
        if (!included)
            return false;
    }
    for (std::string const& glob : exclude_globs) {
        if (glob_matches(glob, spelled))
            return false;
    }
    return true;
}

bool Manifest::has_permission(std::string_view wanted) const
{
    return std::find(permissions.begin(), permissions.end(), wanted) != permissions.end();
}

bool Manifest::asks_for(std::string_view wanted) const
{
    return has_permission(wanted) || std::find(optional_permissions.begin(), optional_permissions.end(), wanted) != optional_permissions.end();
}

bool Manifest::has_host_access(net::Url const& url) const
{
    for (MatchPattern const& pattern : host_permissions) {
        if (pattern.matches_origin(url))
            return true;
    }
    return false;
}

std::string Manifest::effective_pages_policy() const
{
    if (!pages_policy.empty())
        return pages_policy;
    // Both stores give both manifest versions the same default.
    return "script-src 'self'; object-src 'self'";
}

int compare_versions(std::string_view a, std::string_view b)
{
    auto const next_part = [](std::string_view& text) {
        std::size_t const dot = text.find('.');
        std::string_view const part = text.substr(0, dot);
        text = dot == std::string_view::npos ? std::string_view {} : text.substr(dot + 1);
        return part;
    };
    while (!a.empty() || !b.empty()) {
        std::string_view const left = next_part(a);
        std::string_view const right = next_part(b);
        std::uint64_t left_number = 0;
        std::uint64_t right_number = 0;
        char const* const left_end = std::from_chars(left.data(), left.data() + left.size(), left_number).ptr;
        char const* const right_end = std::from_chars(right.data(), right.data() + right.size(), right_number).ptr;
        if (left_number != right_number)
            return left_number < right_number ? -1 : 1;
        std::string_view const left_tail(left_end, static_cast<std::size_t>(left.data() + left.size() - left_end));
        std::string_view const right_tail(right_end, static_cast<std::size_t>(right.data() + right.size() - right_end));
        if (left_tail != right_tail) {
            // A part with nothing after its number is the release; one with
            // a tail ("0b2") came before it.
            if (left_tail.empty())
                return 1;
            if (right_tail.empty())
                return -1;
            return left_tail < right_tail ? -1 : 1;
        }
    }
    return 0;
}

std::optional<Manifest> parse_manifest(std::string_view text, std::vector<std::string>* problems)
{
    std::optional<JsonValue> const parsed = JsonValue::parse(without_comments(text));
    if (!parsed || !parsed->is_object()) {
        say(problems, "manifest.json is not a JSON object");
        return std::nullopt;
    }
    JsonValue const& root = *parsed;
    Manifest manifest;

    if (JsonValue const* const version = root.get("manifest_version"); version && version->is_number())
        manifest.manifest_version = static_cast<int>(version->as_number());
    if (manifest.manifest_version != 2 && manifest.manifest_version != 3) {
        say(problems, "manifest_version must be 2 or 3");
        return std::nullopt;
    }
    manifest.name = text_of(root.get("name"));
    manifest.version = text_of(root.get("version"));
    if (manifest.name.empty()) {
        say(problems, "the manifest has no name");
        return std::nullopt;
    }
    if (manifest.version.empty()) {
        say(problems, "the manifest has no version");
        return std::nullopt;
    }

    for (JsonValue::Member const& member : root.as_object()) {
        std::string const& key = member.first;
        JsonValue const& value = member.second;
        if (key == "manifest_version" || key == "name" || key == "version") {
            continue;
        } else if (key == "short_name") {
            manifest.short_name = text_of(&value);
        } else if (key == "version_name") {
            manifest.version_name = text_of(&value);
        } else if (key == "description") {
            manifest.description = text_of(&value);
        } else if (key == "author") {
            // Chrome writes { "email": … }, Firefox a name.
            manifest.author = text_of(&value);
        } else if (key == "homepage_url") {
            manifest.homepage_url = text_of(&value);
        } else if (key == "default_locale") {
            manifest.default_locale = text_of(&value);
        } else if (key == "icons") {
            manifest.icons = icons_of(&value);
        } else if (key == "background") {
            manifest.background.scripts = paths_of(value.get("scripts"));
            manifest.background.page = path_of(value.get("page"));
            manifest.background.service_worker = path_of(value.get("service_worker"));
            manifest.background.persistent = flag_of(value.get("persistent"), true);
            manifest.background.module = text_of(value.get("type")) == "module";
        } else if (key == "action" || key == "browser_action") {
            if (value.is_object())
                manifest.action = button_of(value);
        } else if (key == "page_action") {
            if (value.is_object())
                manifest.page_action = button_of(value);
        } else if (key == "user_scripts") {
            manifest.user_scripts = value.is_object();
            if (value.is_object())
                manifest.user_scripts_api = path_of(value.get("api_script"));
        } else if (key == "content_scripts") {
            if (!value.is_array())
                continue;
            for (JsonValue const& item : value.as_array()) {
                if (!item.is_object())
                    continue;
                ContentScript script;
                script.matches = patterns_of(item.get("matches"), "content_scripts.matches", problems);
                script.exclude_matches = patterns_of(item.get("exclude_matches"), "content_scripts.exclude_matches", problems);
                script.include_globs = texts_of(item.get("include_globs"));
                script.exclude_globs = texts_of(item.get("exclude_globs"));
                script.js = paths_of(item.get("js"));
                script.css = paths_of(item.get("css"));
                std::string const run_at = text_of(item.get("run_at"));
                if (run_at == "document_start")
                    script.run_at = RunAt::DocumentStart;
                else if (run_at == "document_end")
                    script.run_at = RunAt::DocumentEnd;
                if (text_of(item.get("world")) == "MAIN")
                    script.world = ScriptWorld::Main;
                script.all_frames = flag_of(item.get("all_frames"), false);
                script.match_about_blank = flag_of(item.get("match_about_blank"), false);
                script.match_origin_as_fallback = flag_of(item.get("match_origin_as_fallback"), false);
                if (script.matches.empty()) {
                    say(problems, "a content script with no matches was left out");
                    continue;
                }
                manifest.content_scripts.push_back(std::move(script));
            }
        } else if (key == "permissions") {
            read_permissions(&value, "permissions", manifest.permissions, manifest.host_permissions, problems);
        } else if (key == "optional_permissions") {
            read_permissions(&value, "optional_permissions", manifest.optional_permissions,
                manifest.optional_host_permissions, problems);
        } else if (key == "host_permissions") {
            for (MatchPattern& pattern : patterns_of(&value, "host_permissions", problems)) {
                if (std::find(manifest.host_permissions.begin(), manifest.host_permissions.end(), pattern)
                    == manifest.host_permissions.end())
                    manifest.host_permissions.push_back(std::move(pattern));
            }
        } else if (key == "optional_host_permissions") {
            for (MatchPattern& pattern : patterns_of(&value, "optional_host_permissions", problems))
                manifest.optional_host_permissions.push_back(std::move(pattern));
        } else if (key == "options_ui") {
            manifest.options_page = path_of(value.get("page"));
            manifest.options_in_tab = flag_of(value.get("open_in_tab"), false);
        } else if (key == "options_page") {
            if (manifest.options_page.empty()) {
                manifest.options_page = path_of(&value);
                manifest.options_in_tab = true;
            }
        } else if (key == "devtools_page") {
            manifest.devtools_page = path_of(&value);
        } else if (key == "side_panel") {
            manifest.side_panel = path_of(value.get("default_path"));
        } else if (key == "sidebar_action") {
            if (manifest.side_panel.empty())
                manifest.side_panel = path_of(value.get("default_panel"));
            manifest.side_panel_title = text_of(value.get("default_title"));
            manifest.side_panel_at_install = flag_of(value.get("open_at_install"), true);
        } else if (key == "chrome_url_overrides") {
            manifest.new_tab_page = path_of(value.get("newtab"));
        } else if (key == "omnibox") {
            manifest.omnibox_keyword = text_of(value.get("keyword"));
        } else if (key == "web_accessible_resources") {
            if (!value.is_array())
                continue;
            AccessibleResources everywhere;
            everywhere.everywhere = true;
            for (JsonValue const& item : value.as_array()) {
                if (item.is_string()) {
                    everywhere.resources.push_back(path_of(&item));
                } else if (item.is_object()) {
                    AccessibleResources entry;
                    entry.resources = paths_of(item.get("resources"));
                    entry.matches = patterns_of(item.get("matches"), "web_accessible_resources.matches", problems);
                    entry.extension_ids = texts_of(item.get("extension_ids"));
                    manifest.web_accessible_resources.push_back(std::move(entry));
                }
            }
            if (!everywhere.resources.empty())
                manifest.web_accessible_resources.push_back(std::move(everywhere));
        } else if (key == "content_security_policy") {
            if (value.is_string()) {
                manifest.pages_policy = value.as_string();
            } else {
                manifest.pages_policy = text_of(value.get("extension_pages"));
                manifest.sandbox_policy = text_of(value.get("sandbox"));
            }
        } else if (key == "commands") {
            if (!value.is_object())
                continue;
            for (JsonValue::Member const& entry : value.as_object()) {
                Command command;
                command.name = entry.first;
                command.description = text_of(entry.second.get("description"));
                if (JsonValue const* const keys = entry.second.get("suggested_key")) {
                    command.key = text_of(keys->get(system_key_name()));
                    if (command.key.empty())
                        command.key = text_of(keys->get("default"));
                }
                manifest.commands.push_back(std::move(command));
            }
        } else if (key == "declarative_net_request") {
            JsonValue const* const resources = value.get("rule_resources");
            if (!resources || !resources->is_array())
                continue;
            for (JsonValue const& item : resources->as_array()) {
                RuleResource resource;
                resource.id = text_of(item.get("id"));
                resource.path = path_of(item.get("path"));
                resource.enabled = flag_of(item.get("enabled"), true);
                if (!resource.id.empty() && !resource.path.empty())
                    manifest.rule_resources.push_back(std::move(resource));
            }
        } else if (key == "browser_specific_settings" || key == "applications") {
            JsonValue const* const gecko = value.get("gecko");
            if (!gecko)
                continue;
            if (manifest.gecko_id.empty())
                manifest.gecko_id = text_of(gecko->get("id"));
            if (manifest.gecko_min_version.empty())
                manifest.gecko_min_version = text_of(gecko->get("strict_min_version"));
            if (manifest.gecko_update_url.empty())
                manifest.gecko_update_url = text_of(gecko->get("update_url"));
        } else if (key == "key") {
            manifest.chrome_key = text_of(&value);
        } else if (key == "update_url") {
            manifest.chrome_update_url = text_of(&value);
        } else if (key == "minimum_chrome_version") {
            manifest.minimum_chrome_version = text_of(&value);
        } else if (key == "incognito") {
            manifest.incognito = text_of(&value);
        } else if (std::find(passed_over_keys.begin(), passed_over_keys.end(), key) == passed_over_keys.end()) {
            manifest.unread_keys.push_back(key);
        }
    }
    return manifest;
}

}
