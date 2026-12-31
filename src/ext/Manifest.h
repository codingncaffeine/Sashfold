#pragma once

// An extension's manifest.json, read into one model whichever store it was
// written for. Manifest V2 and V3 both: `browser_action` and `action` are
// one button, `permissions` that are match patterns (V2) join
// `host_permissions` (V3), a background is a page, a list of scripts or a
// service worker, and Firefox's `browser_specific_settings` sits beside
// Chrome's `key` and `update_url`. What a manifest says that this model has
// no place for is listed by key (`unread_keys`), never dropped in silence.

#include "ext/MatchPattern.h"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::ext {

enum class RunAt : std::uint8_t { DocumentStart, DocumentEnd, DocumentIdle };
enum class ScriptWorld : std::uint8_t { Isolated, Main };

struct ContentScript {
    std::vector<MatchPattern> matches;
    std::vector<MatchPattern> exclude_matches;
    std::vector<std::string> include_globs;
    std::vector<std::string> exclude_globs;
    std::vector<std::string> js;
    std::vector<std::string> css;
    RunAt run_at = RunAt::DocumentIdle;
    ScriptWorld world = ScriptWorld::Isolated;
    bool all_frames = false;
    bool match_about_blank = false;
    bool match_origin_as_fallback = false;

    // Whether the script belongs in a document at this URL. A frame is
    // asked with `top_frame` false and takes it only under all_frames.
    bool applies_to(net::Url const& url, bool top_frame) const;
};

// Pictures by their size in pixels, as "icons" and "default_icon" give
// them; a single path is kept under size 0.
using IconSet = std::map<int, std::string>;

// The path of the picture that suits `size` best: the smallest one at
// least that large, else the largest there is. Empty for an empty set.
std::string pick_icon(IconSet const& icons, int size);

struct ToolbarButton {
    std::string title;
    std::string popup;
    IconSet icons;
};

struct Background {
    std::vector<std::string> scripts;
    std::string page;
    std::string service_worker;
    bool persistent = true; // V2 only: false is an event page
    bool module = false; // "type": "module"
    bool present() const { return !scripts.empty() || !page.empty() || !service_worker.empty(); }
};

struct Command {
    std::string name;
    std::string description;
    std::string key; // for this system, else the default; empty when none is suggested
};

struct AccessibleResources {
    std::vector<std::string> resources; // globs over the package's paths
    std::vector<MatchPattern> matches; // V3; empty with `everywhere` set for V2
    std::vector<std::string> extension_ids;
    bool everywhere = false;
};

struct RuleResource {
    std::string id;
    std::string path;
    bool enabled = true;
};

struct Manifest {
    int manifest_version = 0;
    std::string name;
    std::string short_name;
    std::string version;
    std::string version_name;
    std::string description;
    std::string author;
    std::string homepage_url;
    std::string default_locale;
    IconSet icons;

    Background background;
    std::optional<ToolbarButton> action; // V3 `action`, V2 `browser_action`
    std::optional<ToolbarButton> page_action;
    std::vector<ContentScript> content_scripts;
    // Firefox's `user_scripts`, of version 2: the extension registers user
    // scripts one by one, and this file of its own prepares each one's world
    // before the script runs (empty: none does).
    bool user_scripts = false;
    std::string user_scripts_api;

    std::vector<std::string> permissions; // API names only
    std::vector<std::string> optional_permissions;
    std::vector<MatchPattern> host_permissions;
    std::vector<MatchPattern> optional_host_permissions;

    std::string options_page;
    bool options_in_tab = false;
    std::string devtools_page;
    std::string side_panel; // Chrome's side_panel.default_path, Firefox's sidebar_action.default_panel
    std::string side_panel_title; // sidebar_action.default_title; empty: the extension's name
    bool side_panel_at_install = false; // a sidebar_action opens when its extension is installed, unless open_at_install is false
    std::string new_tab_page; // chrome_url_overrides.newtab
    std::string omnibox_keyword;

    std::vector<AccessibleResources> web_accessible_resources;
    std::string pages_policy; // the Content Security Policy of its own pages; empty = the default
    std::string sandbox_policy;
    std::vector<Command> commands;
    std::vector<RuleResource> rule_resources; // declarative_net_request.rule_resources

    std::string gecko_id; // browser_specific_settings.gecko.id (or applications.gecko.id)
    std::string gecko_min_version;
    std::string gecko_update_url;
    std::string chrome_key; // base64 of the public key, as written
    std::string chrome_update_url;
    std::string minimum_chrome_version;
    std::string incognito; // "spanning", "split" or "not_allowed"; empty when unsaid

    std::vector<std::string> unread_keys;

    bool has_permission(std::string_view name) const;
    // The same, or among the permissions it may ask the reader for later.
    bool asks_for(std::string_view name) const;
    // Whether its host permissions (the optional ones aside) cover the URL.
    bool has_host_access(net::Url const& url) const;
    // The policy its pages run under: its own, or the store's default for
    // its manifest version.
    std::string effective_pages_policy() const;
};

// The manifest the text describes. Comments (`//` to the line's end) and a
// byte order mark are passed over, as both browsers pass over them. Nullopt
// with the reasons in `problems` for what is no manifest: no JSON object, no
// name, no version, a manifest_version other than 2 or 3. What is wrong but
// can be left out (a pattern that does not parse, a content script with no
// matches) is left out and said in `problems` too.
std::optional<Manifest> parse_manifest(std::string_view text, std::vector<std::string>* problems = nullptr);

// A manifest's text as plain JSON: its comments and a byte order mark
// taken out, its lines kept.
std::string manifest_json_text(std::string_view text);

// "1.2.3.4" against "1.10": negative, zero or positive as `a` is older,
// the same or newer. Parts that are missing count as zero; what follows a
// part's digits (Firefox's "1.0b2") is compared as text.
int compare_versions(std::string_view a, std::string_view b);

}
