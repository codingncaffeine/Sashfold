#include "ext/Menus.h"

#include "core/Json.h"
#include "ext/Api.h"
#include "ext/Bus.h"
#include "ext/Store.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace sashfold::ext {

namespace {

ApiAnswer failed(std::string words)
{
    ApiAnswer answer;
    answer.error = std::move(words);
    return answer;
}

// An entry's name as JSON: a quoted text, or a whole number.
std::optional<std::string> id_json(JsonValue const* value)
{
    if (value && value->is_string())
        return json_quoted(value->as_string());
    if (value && value->is_number() && std::isfinite(value->as_number()) && value->as_number() == std::trunc(value->as_number())) {
        char text[32];
        std::snprintf(text, sizeof text, "%.0f", value->as_number());
        return std::string(text);
    }
    return std::nullopt;
}

std::string patterns_json(std::vector<MatchPattern> const& patterns)
{
    std::string out = "[";
    for (std::size_t i = 0; i < patterns.size(); ++i)
        out += (i ? "," : "") + json_quoted(patterns[i].text());
    return out + "]";
}

// An entry as it is kept, which is how it was made.
std::string kept_json(MenuEntry const& entry)
{
    std::string out = "{\"id\":" + entry.id;
    if (!entry.parent.empty())
        out += ",\"parentId\":" + entry.parent;
    out += ",\"title\":" + json_quoted(entry.title) + ",\"type\":" + json_quoted(entry.type);
    if (!entry.contexts.empty()) {
        out += ",\"contexts\":[";
        for (std::size_t i = 0; i < entry.contexts.size(); ++i)
            out += (i ? "," : "") + json_quoted(entry.contexts[i]);
        out += "]";
    }
    out += std::string(",\"checked\":") + (entry.checked ? "true" : "false") + ",\"enabled\":" + (entry.enabled ? "true" : "false")
        + ",\"visible\":" + (entry.visible ? "true" : "false");
    if (!entry.document_patterns.empty())
        out += ",\"documentUrlPatterns\":" + patterns_json(entry.document_patterns);
    if (!entry.target_patterns.empty() || !entry.target_globs.empty()) {
        std::string list = patterns_json(entry.target_patterns);
        for (std::string const& glob : entry.target_globs)
            list.insert(list.size() - 1, (list.size() > 2 ? "," : "") + json_quoted(glob));
        out += ",\"targetUrlPatterns\":" + list;
    }
    return out + "}";
}

// The properties a call names, read into the entry: those and no others.
std::optional<std::string> read_properties(JsonValue const& from, MenuEntry& entry)
{
    if (JsonValue const* const title = from.get("title"); title && title->is_string())
        entry.title = title->as_string();
    if (JsonValue const* const type = from.get("type"); type && type->is_string()) {
        std::string const& name = type->as_string();
        if (name != "normal" && name != "checkbox" && name != "radio" && name != "separator")
            return "The type of a menu item is not one there is: " + name + ".";
        entry.type = name;
    }
    if (JsonValue const* const contexts = from.get("contexts"); contexts && contexts->is_array()) {
        entry.contexts.clear();
        for (JsonValue const& one : contexts->as_array()) {
            if (one.is_string())
                entry.contexts.push_back(one.as_string());
        }
    }
    for (auto const& [key, into] : { std::pair<std::string_view, bool*> { "checked", &entry.checked }, { "enabled", &entry.enabled }, { "visible", &entry.visible } }) {
        if (JsonValue const* const value = from.get(key); value && value->is_bool())
            *into = value->as_bool();
    }
    for (auto const& [key, into] : { std::pair<std::string_view, std::vector<MatchPattern>*> { "documentUrlPatterns", &entry.document_patterns },
             { "targetUrlPatterns", &entry.target_patterns } }) {
        JsonValue const* const list = from.get(key);
        if (!list || !list->is_array())
            continue;
        std::vector<MatchPattern> read;
        std::vector<std::string> globs;
        for (JsonValue const& one : list->as_array()) {
            std::optional<MatchPattern> pattern = one.is_string() ? MatchPattern::parse(one.as_string()) : std::nullopt;
            if (pattern)
                read.push_back(std::move(*pattern));
            else if (one.is_string() && into == &entry.target_patterns && one.as_string().find(':') != std::string::npos)
                globs.push_back(one.as_string());
            else
                return "Invalid url pattern '" + (one.is_string() ? one.as_string() : std::string()) + "'";
        }
        *into = std::move(read);
        if (into == &entry.target_patterns)
            entry.target_globs = std::move(globs);
    }
    return std::nullopt;
}

// A title as a menu shows it: "%s" is the selection, and the "&" that
// marks a key elsewhere is taken out ("&&" is one "&").
std::string label_of(std::string_view title, std::string_view selection)
{
    std::string out;
    for (std::size_t i = 0; i < title.size(); ++i) {
        if (title[i] == '%' && i + 1 < title.size() && title[i + 1] == 's') {
            // (A long selection is cut, as menus of both browsers cut it.)
            std::size_t cut = std::min<std::size_t>(selection.size(), 40);
            while (cut < selection.size() && cut > 0 && (static_cast<unsigned char>(selection[cut]) & 0xC0) == 0x80)
                --cut;
            out += selection.substr(0, cut);
            if (cut < selection.size())
                out += "…";
            ++i;
        } else if (title[i] == '&') {
            if (i + 1 < title.size() && title[i + 1] == '&') {
                out += '&';
                ++i;
            }
        } else {
            out += title[i];
        }
    }
    return out;
}

bool any_matches(std::vector<MatchPattern> const& patterns, net::Url const& url)
{
    return std::any_of(patterns.begin(), patterns.end(), [&](MatchPattern const& pattern) { return pattern.matches(url); });
}

}

Menus::Menus(Store& store)
    : m_store(store)
{
}

Menus::~Menus() = default;

// (Called with the lock held.)
Menus::Extension& Menus::entries_of(std::string_view extension)
{
    auto found = m_extensions.find(extension);
    if (found == m_extensions.end())
        found = m_extensions.emplace(std::string(extension), Extension {}).first;
    Extension& mine = found->second;
    if (mine.read)
        return mine;
    mine.read = true;
    std::shared_ptr<Loaded const> const loaded = m_store.open(extension);
    std::string const folder = m_store.folder_of(extension);
    if (!loaded || folder.empty())
        return mine;
    Background const& background = loaded->manifest.background;
    mine.lasting = !background.service_worker.empty() || !background.persistent;
    if (!mine.lasting)
        return mine;
    mine.file = (std::filesystem::path(folder) / "menus.json").string();
    std::ifstream in(mine.file, std::ios::binary);
    if (!in)
        return mine;
    std::stringstream text;
    text << in.rdbuf();
    std::optional<JsonValue> const kept = JsonValue::parse(text.str());
    if (!kept || !kept->is_array())
        return mine;
    for (JsonValue const& one : kept->as_array()) {
        std::optional<std::string> const id = one.is_object() ? id_json(one.get("id")) : std::nullopt;
        if (!id)
            continue;
        MenuEntry entry;
        entry.id = *id;
        entry.parent = id_json(one.get("parentId")).value_or("");
        if (!read_properties(one, entry))
            mine.entries.push_back(std::move(entry));
    }
    return mine;
}

void Menus::save(Extension const& extension) const
{
    if (extension.file.empty())
        return;
    std::string list = "[";
    for (MenuEntry const& entry : extension.entries)
        list += (list.size() > 1 ? "," : "") + kept_json(entry);
    std::error_code error;
    std::filesystem::create_directories(std::filesystem::path(extension.file).parent_path(), error);
    std::string const fresh = extension.file + ".new";
    {
        std::ofstream out(fresh, std::ios::binary | std::ios::trunc);
        if (!out)
            return;
        out << list << "]\n";
    }
    std::filesystem::rename(fresh, extension.file, error);
}

ApiAnswer Menus::call(Context const& caller, Loaded const& loaded, std::string_view verb, JsonValue const& args)
{
    if (!loaded.manifest.has_permission("contextMenus") && !loaded.manifest.has_permission("menus"))
        return failed("The extension's manifest does not ask for contextMenus.");
    std::lock_guard const lock(m_mutex);
    Extension& mine = entries_of(caller.extension);
    ApiAnswer answer;
    auto const find = [&](std::string_view id) {
        return std::find_if(mine.entries.begin(), mine.entries.end(), [&](MenuEntry const& entry) { return entry.id == id; });
    };
    // An entry may not come to lie under itself, or under one that lies under it.
    auto const lies_under = [&](std::string_view entry, std::string_view under) {
        for (std::string at(entry); !at.empty();) {
            if (at == under)
                return true;
            auto const found = find(at);
            at = found == mine.entries.end() ? std::string() : found->parent;
        }
        return false;
    };
    JsonValue const* const properties = args.get("properties");
    if (verb == "create") {
        std::optional<std::string> const id = properties && properties->is_object() ? id_json(properties->get("id")) : std::nullopt;
        if (!id)
            return failed("A menu item needs an id.");
        if (find(*id) != mine.entries.end())
            return failed("Cannot create item with duplicate id " + (id->starts_with("\"") ? id->substr(1, id->size() - 2) : *id));
        if (loaded.entry.flavor == Flavor::Chrome && mine.entries.size() >= 1000)
            return failed("An extension can create a maximum of 1000 menu items.");
        MenuEntry entry;
        entry.id = *id;
        if (JsonValue const* const parent = properties->get("parentId"); parent && !parent->is_null()) {
            std::optional<std::string> const named = id_json(parent);
            if (!named || find(*named) == mine.entries.end())
                return failed("Cannot find menu item with id " + (named ? (named->starts_with("\"") ? named->substr(1, named->size() - 2) : *named) : std::string("?")));
            entry.parent = *named;
        }
        if (std::optional<std::string> const error = read_properties(*properties, entry))
            return failed(*error);
        if (entry.title.empty() && entry.type != "separator")
            return failed("Extension menu items must have a title unless they are separators.");
        mine.entries.push_back(std::move(entry));
        save(mine);
        return answer;
    }
    std::optional<std::string> const id = id_json(args.get("id"));
    auto const named = id ? find(*id) : mine.entries.end();
    if (verb == "update") {
        if (named == mine.entries.end())
            return failed("Cannot find menu item with id " + (id ? (id->starts_with("\"") ? id->substr(1, id->size() - 2) : *id) : std::string("?")));
        MenuEntry changed = *named;
        if (properties && properties->is_object()) {
            if (JsonValue const* const parent = properties->get("parentId")) {
                std::optional<std::string> const under = parent->is_null() ? std::optional<std::string>(std::string()) : id_json(parent);
                if (!under || (!under->empty() && find(*under) == mine.entries.end()))
                    return failed("Cannot find menu item with id " + (under ? *under : std::string("?")));
                if (!under->empty() && lies_under(*under, changed.id))
                    return failed("Cannot set an item to be a child of itself or one of its children.");
                changed.parent = *under;
            }
            if (std::optional<std::string> const error = read_properties(*properties, changed))
                return failed(*error);
        }
        *named = std::move(changed);
        save(mine);
        return answer;
    }
    if (verb == "remove") {
        if (named == mine.entries.end())
            return failed("Cannot find menu item with id " + (id ? (id->starts_with("\"") ? id->substr(1, id->size() - 2) : *id) : std::string("?")));
        // With everything that lies under it.
        std::string const gone = *id;
        std::erase_if(mine.entries, [&](MenuEntry const& entry) { return lies_under(entry.id, gone) && entry.id != gone; });
        mine.entries.erase(find(gone));
        save(mine);
        return answer;
    }
    if (verb == "removeAll") {
        mine.entries.clear();
        save(mine);
        return answer;
    }
    return failed("contextMenus." + std::string(verb) + " is not supported yet.");
}

std::vector<MenuShown> Menus::shown(std::string_view extension, MenuPlace const& place)
{
    std::lock_guard const lock(m_mutex);
    Extension& mine = entries_of(extension);
    // What is under the pointer: the page itself only where nothing more
    // particular is.
    std::vector<std::string_view> here;
    if (place.link)
        here.push_back("link");
    if (place.picture)
        here.push_back("image");
    if (place.video)
        here.push_back("video");
    if (place.audio)
        here.push_back("audio");
    if (!place.selection.empty())
        here.push_back("selection");
    if (place.editable)
        here.push_back("editable");
    if (here.empty())
        here.push_back("page");
    if (place.frame)
        here.push_back("frame");
    std::optional<net::Url> const target = place.link ? place.link : place.picture ? place.picture : place.video ? place.video : place.audio;
    auto const belongs = [&](MenuEntry const& entry, std::vector<std::string> const& contexts) {
        if (!entry.visible)
            return false;
        bool const in_context = std::any_of(contexts.begin(), contexts.end(), [&](std::string const& context) {
            return context == "all" || std::find(here.begin(), here.end(), context) != here.end();
        });
        if (!in_context)
            return false;
        if (!entry.document_patterns.empty() && !any_matches(entry.document_patterns, place.page))
            return false;
        if ((!entry.target_patterns.empty() || !entry.target_globs.empty()) && target && !any_matches(entry.target_patterns, *target)
            && std::none_of(entry.target_globs.begin(), entry.target_globs.end(),
                [&](std::string const& glob) { return glob_matches(glob, target->serialize()); }))
            return false;
        return true;
    };
    std::vector<std::string> const page_only { "page" };
    // (By the entry's place in the list: an entry lies after its parent.)
    auto const under = [&](auto const& self, std::string_view parent, std::vector<std::string> const& inherited) -> std::vector<MenuShown> {
        std::vector<MenuShown> out;
        for (MenuEntry const& entry : mine.entries) {
            if (entry.parent != parent)
                continue;
            std::vector<std::string> const& contexts = entry.contexts.empty() ? inherited : entry.contexts;
            if (!belongs(entry, contexts))
                continue;
            MenuShown one;
            one.entry = entry;
            one.label = label_of(entry.title, place.selection);
            one.children = self(self, entry.id, contexts);
            out.push_back(std::move(one));
        }
        return out;
    };
    return under(under, std::string_view(), page_only);
}

std::optional<Menus::Chosen> Menus::choose(std::string_view extension, std::string_view id)
{
    std::lock_guard const lock(m_mutex);
    Extension& mine = entries_of(extension);
    auto const found = std::find_if(mine.entries.begin(), mine.entries.end(), [&](MenuEntry const& entry) { return entry.id == id; });
    if (found == mine.entries.end())
        return std::nullopt;
    Chosen chosen;
    chosen.was_checked = found->checked;
    if (found->type == "checkbox") {
        found->checked = !found->checked;
    } else if (found->type == "radio") {
        // The radio entries beside it under the same parent, with no entry
        // of another kind between, are its run: it alone is marked.
        std::vector<MenuEntry*> siblings;
        for (MenuEntry& entry : mine.entries) {
            if (entry.parent == found->parent)
                siblings.push_back(&entry);
        }
        auto const at = std::find(siblings.begin(), siblings.end(), &*found);
        auto first = at;
        while (first != siblings.begin() && (*(first - 1))->type == "radio")
            --first;
        for (auto one = first; one != siblings.end() && (*one)->type == "radio"; ++one)
            (*one)->checked = *one == &*found;
    }
    chosen.entry = *found;
    if (found->type == "checkbox" || found->type == "radio")
        save(mine);
    return chosen;
}

std::string Menus::info_json(Chosen const& chosen, MenuPlace const& place, std::uint64_t frame)
{
    MenuEntry const& entry = chosen.entry;
    std::string out = "{\"menuItemId\":" + entry.id;
    if (!entry.parent.empty())
        out += ",\"parentMenuItemId\":" + entry.parent;
    out += std::string(",\"editable\":") + (place.editable ? "true" : "false") + ",\"frameId\":" + std::to_string(frame);
    if (place.frame)
        out += ",\"frameUrl\":" + json_quoted(place.page.serialize());
    else
        out += ",\"pageUrl\":" + json_quoted(place.page.serialize());
    if (place.link)
        out += ",\"linkUrl\":" + json_quoted(place.link->serialize());
    if (std::optional<net::Url> const& source = place.picture ? place.picture : place.video ? place.video : place.audio) {
        out += ",\"srcUrl\":" + json_quoted(source->serialize()) + ",\"mediaType\":"
            + (place.picture ? "\"image\"" : place.video ? "\"video\"" : "\"audio\"");
    }
    if (!place.selection.empty())
        out += ",\"selectionText\":" + json_quoted(place.selection);
    if (entry.type == "checkbox" || entry.type == "radio")
        out += std::string(",\"wasChecked\":") + (chosen.was_checked ? "true" : "false") + ",\"checked\":" + (entry.checked ? "true" : "false");
    return out + "}";
}

void Menus::end_session(std::string_view extension)
{
    std::lock_guard const lock(m_mutex);
    auto const found = m_extensions.find(extension);
    if (found != m_extensions.end() && !found->second.lasting)
        found->second.entries.clear();
}

void Menus::forget(std::string_view extension)
{
    std::lock_guard const lock(m_mutex);
    auto const found = m_extensions.find(extension);
    if (found != m_extensions.end())
        m_extensions.erase(found);
}

}
