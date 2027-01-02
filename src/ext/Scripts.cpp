#include "ext/Scripts.h"

#include "core/Json.h"
#include "ext/Api.h"
#include "ext/Bus.h"
#include "ext/Store.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <optional>
#include <set>
#include <sstream>

namespace sashfold::ext {

namespace {

ApiAnswer failed(std::string words)
{
    ApiAnswer answer;
    answer.error = std::move(words);
    return answer;
}

enum class Kind : std::uint8_t {
    Content, // scripting.registerContentScripts
    User, // userScripts.register
    Gecko, // contentScripts.register, and Firefox's older userScripts.register
};

std::string_view run_at_name(RunAt when)
{
    return when == RunAt::DocumentStart ? "document_start" : when == RunAt::DocumentEnd ? "document_end" : "document_idle";
}

std::string list_json(std::vector<std::string> const& texts)
{
    std::string out = "[";
    for (std::size_t i = 0; i < texts.size(); ++i)
        out += (i ? "," : "") + json_quoted(texts[i]);
    return out + "]";
}

std::string patterns_json(std::vector<MatchPattern> const& patterns)
{
    std::string out = "[";
    for (std::size_t i = 0; i < patterns.size(); ++i)
        out += (i ? "," : "") + json_quoted(patterns[i].text());
    return out + "]";
}

// A script as the API tells it back, which is also how it is kept.
std::string told(RegisteredScript const& script)
{
    ContentScript const& how = script.script;
    std::string out = "{\"id\":" + json_quoted(script.id) + ",\"matches\":" + patterns_json(how.matches);
    if (!how.exclude_matches.empty())
        out += ",\"excludeMatches\":" + patterns_json(how.exclude_matches);
    if (!how.include_globs.empty())
        out += ",\"includeGlobs\":" + list_json(how.include_globs);
    if (!how.exclude_globs.empty())
        out += ",\"excludeGlobs\":" + list_json(how.exclude_globs);
    auto const parts = [&](std::string_view key, std::vector<RegisteredScript::Part> const& list) {
        if (list.empty())
            return;
        out += ",\"" + std::string(key) + "\":[";
        for (std::size_t i = 0; i < list.size(); ++i) {
            out += i ? "," : "";
            if (script.user)
                out += std::string("{\"") + (list[i].code ? "code" : "file") + "\":" + json_quoted(list[i].text) + "}";
            else
                out += json_quoted(list[i].text);
        }
        out += "]";
    };
    parts("js", script.js);
    parts("css", script.css);
    out += std::string(",\"allFrames\":") + (how.all_frames ? "true" : "false") + ",\"runAt\":\"" + std::string(run_at_name(how.run_at)) + "\"";
    if (script.user) {
        out += std::string(",\"world\":") + (script.own_world ? "\"USER_SCRIPT\"" : "\"MAIN\"");
        if (!script.world_id.empty())
            out += ",\"worldId\":" + json_quoted(script.world_id);
    } else {
        out += std::string(",\"matchOriginAsFallback\":") + (how.match_origin_as_fallback ? "true" : "false") + ",\"world\":"
            + (how.world == ScriptWorld::Main ? "\"MAIN\"" : "\"ISOLATED\"") + ",\"persistAcrossSessions\":" + (script.persist ? "true" : "false");
    }
    return out + "}";
}

// One script read from what a call gave. `given` is updated in place when
// `update` is set: only the properties the call names change.
std::optional<std::string> read_script(JsonValue const& from, Kind kind, Loaded const& loaded, bool update, RegisteredScript& given)
{
    std::string const named = (kind == Kind::User ? "User script with ID '" : "Script with ID '") + given.id + "'";
    auto const patterns = [&](std::string_view key, std::vector<MatchPattern>& into) -> std::optional<std::string> {
        JsonValue const* const list = from.get(key);
        if (!list || list->is_null())
            return std::nullopt;
        if (!list->is_array())
            return named + " has an invalid value for " + std::string(key) + ".";
        std::vector<MatchPattern> read;
        for (std::size_t i = 0; i < list->as_array().size(); ++i) {
            JsonValue const& one = list->as_array()[i];
            std::string wrong = "It is not a match pattern.";
            std::optional<MatchPattern> pattern = one.is_string() ? MatchPattern::parse(one.as_string(), &wrong) : std::nullopt;
            if (pattern && loaded.entry.flavor == Flavor::Chrome && one.as_string().starts_with("chrome-extension:")) {
                pattern.reset(); // no page there is an extension's to run scripts in
                wrong = "Invalid scheme.";
            }
            if (!pattern)
                return "Script with ID '" + given.id + "' has invalid value for " + std::string(key) + "[" + std::to_string(i) + "]: "
                    + wrong;
            read.push_back(std::move(*pattern));
        }
        into = std::move(read);
        return std::nullopt;
    };
    auto const texts = [&](std::string_view key, std::vector<std::string>& into) {
        JsonValue const* const list = from.get(key);
        if (!list || !list->is_array())
            return;
        into.clear();
        for (JsonValue const& one : list->as_array()) {
            if (one.is_string())
                into.push_back(one.as_string());
        }
    };
    auto const flag = [&](std::string_view key, bool& into) {
        if (JsonValue const* const value = from.get(key); value && value->is_bool())
            into = value->as_bool();
    };
    // Sources: a path, or for a user script and for Firefox's call an
    // object with `file` or `code`.
    auto const parts = [&](std::string_view key, std::vector<RegisteredScript::Part>& into) -> std::optional<std::string> {
        JsonValue const* const list = from.get(key);
        if (!list || list->is_null())
            return std::nullopt;
        if (!list->is_array())
            return named + " has an invalid value for " + std::string(key) + ".";
        std::vector<RegisteredScript::Part> read;
        for (JsonValue const& one : list->as_array()) {
            RegisteredScript::Part part;
            if (one.is_string() && kind == Kind::Content) {
                part.text = one.as_string();
            } else if (one.is_object() && kind != Kind::Content) {
                JsonValue const* const code = one.get("code");
                JsonValue const* const file = one.get("file");
                if (kind == Kind::User && (code && code->is_string()) == (file && file->is_string()))
                    return named + " must specify exactly one of 'code' or 'file' as a js source.";
                if (code && code->is_string()) {
                    part.code = true;
                    part.text = code->as_string();
                } else if (file && file->is_string()) {
                    part.text = file->as_string();
                } else {
                    return named + " has a source that is neither a file nor code.";
                }
            } else {
                return named + " has an invalid value for " + std::string(key) + ".";
            }
            if (!part.code) {
                // A path is the package's, however it is written: from its
                // root, or as an address of the extension's own.
                std::string const base = loaded.entry.base_address();
                if (part.text.starts_with(base))
                    part.text = part.text.substr(base.size());
                while (part.text.starts_with("/"))
                    part.text = part.text.substr(1);
                if (!loaded.package.read(part.text, 64u << 20))
                    return "Could not load " + std::string(key == "css" ? "css" : "javascript") + " '" + part.text + "' for script.";
            }
            read.push_back(std::move(part));
        }
        into = std::move(read);
        return std::nullopt;
    };
    ContentScript& how = given.script;
    if (std::optional<std::string> error = patterns("matches", how.matches))
        return error;
    if (std::optional<std::string> error = patterns("excludeMatches", how.exclude_matches))
        return error;
    texts("includeGlobs", how.include_globs);
    texts("excludeGlobs", how.exclude_globs);
    if (std::optional<std::string> error = parts("js", given.js))
        return error;
    if (std::optional<std::string> error = parts("css", given.css))
        return error;
    flag("allFrames", how.all_frames);
    flag("matchOriginAsFallback", how.match_origin_as_fallback);
    flag("matchAboutBlank", how.match_about_blank);
    if (loaded.entry.flavor == Flavor::Chrome && how.match_origin_as_fallback && std::any_of(how.matches.begin(), how.matches.end(), [](MatchPattern const& one) { return !one.is_all_urls() && one.path() != "/*"; }))
        return "The path component for scripts with 'match_origin_as_fallback' must be '*'.";
    if (JsonValue const* const when = from.get("runAt"); when && when->is_string()) {
        std::string const& name = when->as_string();
        how.run_at = name == "document_start" ? RunAt::DocumentStart : name == "document_end" ? RunAt::DocumentEnd : RunAt::DocumentIdle;
    }
    if (JsonValue const* const world = from.get("world"); world && world->is_string()) {
        if (kind == Kind::User) {
            given.own_world = world->as_string() != "MAIN";
            how.world = world->as_string() == "MAIN" ? ScriptWorld::Main : ScriptWorld::Isolated;
        } else {
            how.world = world->as_string() == "MAIN" ? ScriptWorld::Main : ScriptWorld::Isolated;
        }
    }
    if (JsonValue const* const world = from.get("worldId"); world && world->is_string()) {
        if (std::optional<std::string> wrong = kind == Kind::User ? world_id_refused(!given.own_world, &world->as_string()) : std::nullopt)
            return wrong;
        given.world_id = world->as_string();
    } else if (kind == Kind::User && !given.own_world && !given.world_id.empty()) {
        return world_id_refused(true, &given.world_id);
    }
    if (kind == Kind::Content)
        flag("persistAcrossSessions", given.persist);
    if (!update || from.get("matches") || from.get("includeGlobs")) {
        if (how.matches.empty() && (kind != Kind::User || how.include_globs.empty()))
            return named + " must specify 'matches'.";
    }
    if (given.js.empty() && (kind == Kind::User || given.css.empty()))
        return kind == Kind::User ? named + " must specify at least one js source."
                                  : named + " must specify at least one js or css file.";
    return std::nullopt;
}

std::optional<std::set<std::string>> wanted_ids(JsonValue const& args)
{
    JsonValue const* const filter = args.get("filter");
    JsonValue const* const ids = filter && filter->is_object() ? filter->get("ids") : nullptr;
    if (!ids || !ids->is_array())
        return std::nullopt;
    std::set<std::string> wanted;
    for (JsonValue const& one : ids->as_array()) {
        if (one.is_string())
            wanted.insert(one.as_string());
    }
    return wanted;
}

}

std::optional<std::string> world_id_refused(bool main_world, std::string const* named)
{
    if (!named)
        return std::nullopt;
    if (main_world)
        return "World ID can only be specified for USER_SCRIPT worlds.";
    if (named->starts_with("_"))
        return "World IDs beginning with '_' are reserved.";
    if (named->size() > 256)
        return "World IDs must be at most 256 characters.";
    return std::nullopt;
}

bool RegisteredScript::applies_to(net::Url const& url, bool top_frame) const
{
    if (!user)
        return !script.matches.empty() && script.applies_to(url, top_frame);
    // A user script is for the pages its patterns name and for those its
    // globs do, where a content script is for the pages that both name.
    if (!top_frame && !script.all_frames)
        return false;
    std::string const spelled = url.serialize(true);
    auto const matches = [&](MatchPattern const& pattern) { return pattern.matches(url); };
    auto const fits = [&](std::string const& glob) { return glob_matches(glob, spelled); };
    if (std::any_of(script.exclude_matches.begin(), script.exclude_matches.end(), matches)
        || std::any_of(script.exclude_globs.begin(), script.exclude_globs.end(), fits))
        return false;
    if (std::any_of(script.matches.begin(), script.matches.end(), matches))
        return true;
    return (url.scheme == "http" || url.scheme == "https")
        && std::any_of(script.include_globs.begin(), script.include_globs.end(), fits);
}

Scripts::Scripts(Store& store)
    : m_store(store)
{
}

Scripts::~Scripts() = default;

bool Scripts::answers(std::string_view method)
{
    return method == "scripting.registerContentScripts" || method == "scripting.getRegisteredContentScripts"
        || method == "scripting.updateContentScripts" || method == "scripting.unregisterContentScripts"
        || method.starts_with("userScripts.") || method.starts_with("contentScripts.");
}

// (Called with the lock held.)
Scripts::Extension& Scripts::entry(std::string_view extension)
{
    auto found = m_extensions.find(extension);
    if (found == m_extensions.end())
        found = m_extensions.emplace(std::string(extension), Extension {}).first;
    Extension& mine = found->second;
    if (mine.read)
        return mine;
    mine.read = true;
    std::string const folder = m_store.folder_of(extension);
    if (folder.empty())
        return mine;
    mine.file = (std::filesystem::path(folder) / "scripts.json").string();
    std::shared_ptr<Loaded const> const loaded = m_store.open(extension);
    std::ifstream in(mine.file, std::ios::binary);
    if (!in || !loaded)
        return mine;
    std::stringstream text;
    text << in.rdbuf();
    std::optional<JsonValue> const kept = JsonValue::parse(text.str());
    if (!kept || !kept->is_object())
        return mine;
    for (auto const& [key, kind] : { std::pair<std::string_view, Kind> { "content", Kind::Content }, { "user", Kind::User } }) {
        JsonValue const* const list = kept->get(key);
        if (!list || !list->is_array())
            continue;
        for (JsonValue const& one : list->as_array()) {
            JsonValue const* const id = one.get("id");
            if (!one.is_object() || !id || !id->is_string())
                continue;
            RegisteredScript script;
            script.id = id->as_string();
            script.user = kind == Kind::User;
            script.own_world = script.user;
            // (A file the package no longer has: the script is left out.)
            if (!read_script(one, kind, *loaded, false, script))
                mine.scripts.push_back(std::move(script));
        }
    }
    if (JsonValue const* const worlds = kept->get("worlds"); worlds && worlds->is_object()) {
        for (auto const& [name, value] : worlds->as_object()) {
            World world;
            if (JsonValue const* const messaging = value.get("messaging"); messaging && messaging->is_bool())
                world.messaging = messaging->as_bool();
            if (JsonValue const* const csp = value.get("csp"); csp && csp->is_string())
                world.csp = csp->as_string();
            mine.worlds[name] = std::move(world);
        }
    }
    return mine;
}

void Scripts::save(Extension const& extension) const
{
    if (extension.file.empty())
        return;
    std::string content = "[";
    std::string user = "[";
    for (RegisteredScript const& script : extension.scripts) {
        if (!script.persist)
            continue;
        std::string& into = script.user ? user : content;
        into += (into.size() > 1 ? "," : "") + told(script);
    }
    std::string worlds = "{";
    for (auto const& [name, world] : extension.worlds) {
        worlds += (worlds.size() > 1 ? "," : "") + json_quoted(name) + ":{\"messaging\":" + (world.messaging ? "true" : "false")
            + (world.csp ? ",\"csp\":" + json_quoted(*world.csp) : std::string()) + "}";
    }
    std::error_code error;
    std::filesystem::create_directories(std::filesystem::path(extension.file).parent_path(), error);
    std::string const fresh = extension.file + ".new";
    {
        std::ofstream out(fresh, std::ios::binary | std::ios::trunc);
        if (!out)
            return;
        out << "{\"content\":" << content << "],\"user\":" << user << "],\"worlds\":" << worlds << "}}\n";
    }
    std::filesystem::rename(fresh, extension.file, error);
}

std::vector<RegisteredScript> Scripts::of(std::string_view extension)
{
    std::lock_guard const lock(m_mutex);
    return entry(extension).scripts;
}

bool Scripts::user_messaging(std::string_view extension, std::string_view world_id)
{
    std::lock_guard const lock(m_mutex);
    Extension& mine = entry(extension);
    auto const found = mine.worlds.find(world_id);
    if (found != mine.worlds.end())
        return found->second.messaging;
    // A world with no configuration of its own has the default world's.
    auto const fallback = mine.worlds.find(std::string_view());
    return fallback != mine.worlds.end() && fallback->second.messaging;
}

std::optional<std::string> Scripts::user_policy(std::string_view extension, std::string_view world_id)
{
    std::lock_guard const lock(m_mutex);
    Extension& mine = entry(extension);
    auto found = mine.worlds.find(world_id);
    if (found == mine.worlds.end())
        found = mine.worlds.find(std::string_view());
    return found == mine.worlds.end() ? std::nullopt : found->second.csp;
}

Scripts::Registered Scripts::registered(std::string_view extension)
{
    std::lock_guard const lock(m_mutex);
    Extension const& mine = entry(extension);
    return { mine.scripts, mine.worlds };
}

void Scripts::hear(std::map<std::string, Registered, std::less<>> all)
{
    std::lock_guard const lock(m_mutex);
    m_extensions.clear();
    for (auto& [id, is] : all) {
        Extension mine;
        mine.read = true;
        mine.scripts = std::move(is.scripts);
        mine.worlds = std::move(is.worlds);
        m_extensions.emplace(id, std::move(mine));
    }
}

void Scripts::end_session(std::string_view extension)
{
    std::lock_guard const lock(m_mutex);
    auto const found = m_extensions.find(extension);
    if (found != m_extensions.end())
        std::erase_if(found->second.scripts, [](RegisteredScript const& script) { return !script.persist; });
}

void Scripts::forget(std::string_view extension)
{
    std::lock_guard const lock(m_mutex);
    auto const found = m_extensions.find(extension);
    if (found != m_extensions.end())
        m_extensions.erase(found);
}

ApiAnswer Scripts::call(Context const& caller, Loaded const& loaded, std::string_view method, JsonValue const& args)
{
    bool const prepared = method.starts_with("userScripts.") && loaded.entry.flavor == Flavor::Firefox && loaded.manifest.manifest_version < 3;
    if (prepared && !loaded.manifest.user_scripts)
        return failed("The extension's manifest has no user_scripts.");
    Kind const kind = prepared ? Kind::Gecko : method.starts_with("userScripts.") ? Kind::User : method.starts_with("contentScripts.") ? Kind::Gecko : Kind::Content;
    std::string_view const verb = method.substr(method.find('.') + 1);
    std::string_view const permission = kind == Kind::User ? "userScripts" : "scripting";
    if (kind != Kind::Gecko && !loaded.manifest.has_permission(permission))
        return failed("The extension's manifest does not ask for " + std::string(permission) + ".");
    Store::Telling const telling(m_store); // (said past the lock, and before the call is answered)
    std::lock_guard const lock(m_mutex);
    Extension& mine = entry(caller.extension);
    ApiAnswer answer;
    auto const of_kind = [&](RegisteredScript const& script) { return script.user == (kind == Kind::User); };
    auto const find = [&](std::string_view id) {
        return std::find_if(mine.scripts.begin(), mine.scripts.end(), [&](RegisteredScript const& script) { return of_kind(script) && script.id == id; });
    };

    if (kind == Kind::Gecko) {
        // contentScripts.register(options) and userScripts.register(options):
        // one script, named here, that lasts until it is unregistered or the
        // session ends.
        if (verb == "register") {
            JsonValue const* const options = args.get("options");
            if (!options || !options->is_object())
                return failed("contentScripts.register: the options are missing.");
            RegisteredScript script;
            script.id = "_registered_" + std::to_string(++mine.made);
            script.persist = false;
            if (std::optional<std::string> const error = read_script(*options, kind, loaded, false, script))
                return failed(*error);
            for (MatchPattern const& wanted : script.script.matches) {
                if (std::none_of(loaded.manifest.host_permissions.begin(), loaded.manifest.host_permissions.end(), [&](MatchPattern const& one) { return one.covers(wanted); }))
                    return failed(std::string("Permission denied to register a ") + (prepared ? "user" : "content") + " script for " + wanted.text());
            }
            if (prepared) {
                script.prepared = true;
                script.own_world = true;
                script.world_id = script.id;
                if (JsonValue const* const metadata = args.get("metadata"); metadata && metadata->is_string())
                    script.metadata = metadata->as_string();
            }
            answer.json = "{\"id\":" + json_quoted(script.id) + "}";
            mine.scripts.push_back(std::move(script));
            return answer;
        }
        if (verb == "unregister") {
            JsonValue const* const id = args.get("id");
            auto const found = id && id->is_string() ? find(id->as_string()) : mine.scripts.end();
            if (found != mine.scripts.end())
                mine.scripts.erase(found);
            return answer;
        }
        return failed(std::string(method) + " is not supported yet.");
    }

    if (verb == "registerContentScripts" || verb == "register" || verb == "updateContentScripts" || verb == "update") {
        bool const update = verb.starts_with("update");
        JsonValue const* const list = args.get("scripts");
        if (!list || !list->is_array())
            return failed(std::string(method) + ": the scripts are missing.");
        std::vector<RegisteredScript> read;
        for (JsonValue const& one : list->as_array()) {
            JsonValue const* const id = one.is_object() ? one.get("id") : nullptr;
            if (!id || !id->is_string() || id->as_string().empty())
                return failed("Script's ID must not be empty");
            if (id->as_string().starts_with("_"))
                return failed("Script's ID '" + id->as_string() + "' must not start with '_'");
            if (std::any_of(read.begin(), read.end(), [&](RegisteredScript const& other) { return other.id == id->as_string(); }))
                return failed("Duplicate script ID '" + id->as_string() + "'");
            auto const existing = find(id->as_string());
            RegisteredScript script;
            if (update) {
                if (existing == mine.scripts.end())
                    return failed("Script with ID '" + id->as_string() + "' does not exist or is not fully registered");
                script = *existing;
            } else {
                if (existing != mine.scripts.end())
                    return failed("Duplicate script ID '" + id->as_string() + "'");
                script.id = id->as_string();
                script.user = kind == Kind::User;
                script.own_world = script.user;
            }
            if (std::optional<std::string> const error = read_script(one, kind, loaded, update, script))
                return failed(*error);
            read.push_back(std::move(script));
        }
        // Those of one call run in the order of their names, after those of
        // the calls before it.
        if (!update)
            std::stable_sort(read.begin(), read.end(), [](RegisteredScript const& one, RegisteredScript const& other) { return one.id < other.id; });
        for (RegisteredScript& script : read) {
            auto const existing = find(script.id);
            if (existing != mine.scripts.end())
                *existing = std::move(script);
            else
                mine.scripts.push_back(std::move(script));
        }
        save(mine);
        return answer;
    }
    if (verb == "getRegisteredContentScripts" || verb == "getScripts") {
        std::optional<std::set<std::string>> const wanted = wanted_ids(args);
        answer.json = "[";
        for (RegisteredScript const& script : mine.scripts) {
            if (!of_kind(script) || script.id.starts_with("_") || (wanted && !wanted->contains(script.id)))
                continue;
            answer.json += (answer.json.size() > 1 ? "," : "") + told(script);
        }
        answer.json += "]";
        return answer;
    }
    if (verb == "unregisterContentScripts" || verb == "unregister") {
        std::optional<std::set<std::string>> wanted = wanted_ids(args);
        // An empty list names no user script, and every other script.
        if (wanted && wanted->empty() && kind != Kind::User)
            wanted.reset();
        if (wanted) {
            for (std::string const& id : *wanted) {
                if (id.starts_with("_"))
                    return failed("Script's ID '" + id + "' must not start with '_'");
                if (find(id) == mine.scripts.end())
                    return failed("Nonexistent script ID '" + id + "'");
            }
        }
        std::erase_if(mine.scripts, [&](RegisteredScript const& script) {
            return of_kind(script) && !script.id.starts_with("_") && (!wanted || wanted->contains(script.id));
        });
        save(mine);
        return answer;
    }
    if (kind == Kind::User && verb == "configureWorld") {
        JsonValue const* const properties = args.get("properties");
        auto const property = [&](std::string_view key) { return properties && properties->is_object() ? properties->get(key) : nullptr; };
        JsonValue const* const id = property("worldId");
        std::string const name = id && id->is_string() ? id->as_string() : std::string();
        if (std::optional<std::string> wrong = world_id_refused(false, &name))
            return failed(*wrong);
        if (mine.worlds.size() >= 100)
            return failed("You may only configure up to 100 individual user script worlds.");
        // What the call does not name stays as it was.
        auto const existing = mine.worlds.find(name);
        World const before = existing == mine.worlds.end() ? World {} : existing->second;
        World world = before;
        if (JsonValue const* const messaging = property("messaging"); messaging && messaging->is_bool())
            world.messaging = messaging->as_bool();
        if (JsonValue const* const csp = property("csp"); csp && csp->is_string())
            world.csp = csp->as_string();
        if (world.messaging != before.messaging || world.csp != before.csp) {
            mine.worlds[name] = std::move(world);
            save(mine);
        }
        return answer;
    }
    if (kind == Kind::User && verb == "getWorldConfigurations") {
        answer.json = "[";
        for (auto const& [name, world] : mine.worlds) {
            answer.json += std::string(answer.json.size() > 1 ? "," : "") + "{\"messaging\":" + (world.messaging ? "true" : "false");
            if (world.csp)
                answer.json += ",\"csp\":" + json_quoted(*world.csp);
            if (!name.empty())
                answer.json += ",\"worldId\":" + json_quoted(name);
            answer.json += "}";
        }
        answer.json += "]";
        return answer;
    }
    if (kind == Kind::User && verb == "resetWorldConfiguration") {
        JsonValue const* const id = args.get("worldId");
        std::string const name = id && id->is_string() ? id->as_string() : std::string();
        if (std::optional<std::string> wrong = world_id_refused(false, &name))
            return failed(*wrong);
        mine.worlds.erase(name);
        save(mine);
        return answer;
    }
    return failed(std::string(method) + " is not supported yet.");
}

}
