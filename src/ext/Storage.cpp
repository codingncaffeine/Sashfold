#include "ext/Storage.h"

#include "core/Json.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <system_error>

namespace sashfold::ext {

namespace {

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

std::size_t bytes_of(std::map<std::string, std::string> const& area)
{
    std::size_t total = 0;
    for (auto const& [key, value] : area)
        total += key.size() + value.size();
    return total;
}

}

Storage::Storage(std::string file)
    : m_file(std::move(file))
{
    if (m_file.empty())
        return;
    std::ifstream in(m_file, std::ios::binary);
    if (!in)
        return;
    std::string const text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::optional<JsonValue> const parsed = JsonValue::parse(text);
    if (!parsed || !parsed->is_object())
        return;
    for (auto const& [name, into] : { std::pair<std::string_view, Area*> { "local", &m_local }, { "sync", &m_sync } }) {
        JsonValue const* const area = parsed->get(name);
        if (!area || !area->is_object())
            continue;
        for (JsonValue::Member const& member : area->as_object()) {
            if (member.second.is_string())
                (*into)[member.first] = member.second.as_string();
        }
    }
    if (JsonValue const* const said = parsed->get("open_to_pages"); said && said->is_object()) {
        for (JsonValue::Member const& member : said->as_object()) {
            if (known_area(member.first) && member.second.is_bool())
                m_open_to_pages[member.first] = member.second.as_bool();
        }
    }
}

bool Storage::known_area(std::string_view area)
{
    return area == "local" || area == "sync" || area == "session";
}

Storage::Area* Storage::area_of(std::string_view name)
{
    return name == "local" ? &m_local : name == "sync" ? &m_sync : name == "session" ? &m_session : nullptr;
}

Storage::Area const* Storage::area_of(std::string_view name) const
{
    return name == "local" ? &m_local : name == "sync" ? &m_sync : name == "session" ? &m_session : nullptr;
}

void Storage::write() const
{
    if (m_file.empty())
        return;
    std::string out = "{";
    bool first_area = true;
    for (auto const& [name, area] : { std::pair<std::string_view, Area const*> { "local", &m_local }, { "sync", &m_sync } }) {
        out += first_area ? "\n  " : ",\n  ";
        first_area = false;
        out += json_string(name) + ": {";
        bool first = true;
        for (auto const& [key, value] : *area) {
            out += first ? "\n    " : ",\n    ";
            first = false;
            out += json_string(key) + ": " + json_string(value);
        }
        out += first ? "}" : "\n  }";
    }
    if (!m_open_to_pages.empty()) {
        out += ",\n  \"open_to_pages\": {";
        bool first = true;
        for (auto const& [name, open] : m_open_to_pages) {
            out += std::string(first ? "" : ", ") + json_string(name) + ": " + (open ? "true" : "false");
            first = false;
        }
        out += "}";
    }
    out += "\n}\n";
    // Written whole beside its place and moved into it: a file half
    // written is never the one that is read.
    std::error_code error;
    std::filesystem::path const file(m_file);
    std::filesystem::create_directories(file.parent_path(), error);
    std::filesystem::path const arriving = m_file + ".part";
    {
        std::ofstream stream(arriving, std::ios::binary | std::ios::trunc);
        stream << out;
        if (!stream) {
            std::filesystem::remove(arriving, error);
            return;
        }
    }
    std::filesystem::rename(arriving, file, error);
    if (error)
        std::filesystem::remove(arriving, error);
}

std::map<std::string, std::string> Storage::get(std::string_view area, std::vector<std::string> const* keys) const
{
    std::lock_guard lock(m_mutex);
    Area const* const from = area_of(area);
    if (!from)
        return {};
    if (!keys)
        return *from;
    std::map<std::string, std::string> out;
    for (std::string const& key : *keys) {
        auto const found = from->find(key);
        if (found != from->end())
            out.insert(*found);
    }
    return out;
}

bool Storage::open_to_pages(std::string_view area) const
{
    std::lock_guard lock(m_mutex);
    auto const said = m_open_to_pages.find(area);
    return said != m_open_to_pages.end() ? said->second : area != "session";
}

void Storage::set_open_to_pages(std::string_view area, bool open)
{
    std::lock_guard lock(m_mutex);
    if (auto const said = m_open_to_pages.find(area); said != m_open_to_pages.end() && said->second == open)
        return; // said at every start of the extension, as a rule
    m_open_to_pages.insert_or_assign(std::string(area), open);
    write();
}

bool Storage::unlimited_known() const
{
    std::lock_guard lock(m_mutex);
    return m_unlimited.has_value();
}

void Storage::set_unlimited(bool unlimited)
{
    std::lock_guard lock(m_mutex);
    m_unlimited = unlimited;
}

bool Storage::set(std::string_view area, std::vector<std::pair<std::string, std::string>> const& items, Replaced& replaced, std::string& error)
{
    std::lock_guard lock(m_mutex);
    Area* const into = area_of(area);
    if (!into) {
        error = "There is no such storage area.";
        return false;
    }
    // Tried on a copy: a change that passes a limit stores nothing.
    Area after = *into;
    for (auto const& [key, value] : items) {
        if (area == "sync" && key.size() + value.size() > sync_bytes_per_item) {
            error = "QUOTA_BYTES_PER_ITEM quota exceeded";
            return false;
        }
        after[key] = value;
    }
    std::size_t const limit = area == "sync" ? sync_bytes : area == "session" ? session_bytes : local_bytes;
    if (bytes_of(after) > limit && !(area == "local" && m_unlimited.value_or(false))) {
        error = "QUOTA_BYTES quota exceeded";
        return false;
    }
    if (area == "sync" && after.size() > sync_items) {
        error = "MAX_ITEMS quota exceeded";
        return false;
    }
    for (auto const& [key, value] : items) {
        auto const had = into->find(key);
        replaced.emplace_back(key, had != into->end() ? std::optional<std::string>(had->second) : std::nullopt);
    }
    *into = std::move(after);
    if (area != "session")
        write();
    return true;
}

Storage::Replaced Storage::remove(std::string_view area, std::vector<std::string> const& keys)
{
    std::lock_guard lock(m_mutex);
    Replaced replaced;
    Area* const from = area_of(area);
    if (!from)
        return replaced;
    for (std::string const& key : keys) {
        auto const had = from->find(key);
        if (had == from->end())
            continue;
        replaced.emplace_back(key, had->second);
        from->erase(had);
    }
    if (!replaced.empty() && area != "session")
        write();
    return replaced;
}

Storage::Replaced Storage::clear(std::string_view area)
{
    std::lock_guard lock(m_mutex);
    Replaced replaced;
    Area* const from = area_of(area);
    if (!from)
        return replaced;
    for (auto const& [key, value] : *from)
        replaced.emplace_back(key, value);
    from->clear();
    if (!replaced.empty() && area != "session")
        write();
    return replaced;
}

std::size_t Storage::bytes_in_use(std::string_view area, std::vector<std::string> const* keys) const
{
    std::lock_guard lock(m_mutex);
    Area const* const from = area_of(area);
    if (!from)
        return 0;
    if (!keys)
        return bytes_of(*from);
    std::size_t total = 0;
    for (std::string const& key : *keys) {
        auto const found = from->find(key);
        if (found != from->end())
            total += found->first.size() + found->second.size();
    }
    return total;
}

}
