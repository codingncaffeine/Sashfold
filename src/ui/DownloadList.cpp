#include "ui/DownloadList.h"

#include "core/Json.h"

#include <algorithm>
#include <cstdio>

namespace sashfold::ui {

namespace {

char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; }

std::string lowered(std::string_view text)
{
    std::string out(text);
    for (char& c : out)
        c = lower(c);
    return out;
}

std::vector<std::string> words_of(std::string_view text)
{
    std::vector<std::string> words;
    std::string word;
    for (char const c : text) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            if (!word.empty())
                words.push_back(std::move(word));
            word.clear();
        } else {
            word += lower(c);
        }
    }
    if (!word.empty())
        words.push_back(std::move(word));
    return words;
}

std::string quoted(std::string_view text)
{
    std::string out = "\"";
    for (char const ch : text) {
        auto const c = static_cast<unsigned char>(ch);
        if (c == '"') {
            out += "\\\"";
        } else if (c == '\\') {
            out += "\\\\";
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else if (c == '\t') {
            out += "\\t";
        } else if (c < 0x20) {
            char buffer[8];
            std::snprintf(buffer, sizeof buffer, "\\u%04x", static_cast<unsigned>(c));
            out += buffer;
        } else {
            out += ch;
        }
    }
    out += '"';
    return out;
}

}

std::uint64_t DownloadList::add(DownloadEntry entry)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    entry.id = m_next_id++;
    std::uint64_t const id = entry.id;
    // (One that is handed over with an error has failed, whatever else it says.)
    if (!entry.error.empty() && entry.state == DownloadState::Done)
        entry.state = DownloadState::Failed;
    m_entries.push_back(std::move(entry));
    if (m_entries.size() > kept)
        m_entries.erase(m_entries.begin(), m_entries.begin() + static_cast<std::ptrdiff_t>(m_entries.size() - kept));
    ++m_changes;
    ++m_additions;
    return id;
}

std::vector<DownloadEntry> DownloadList::entries(std::string_view words) const
{
    std::vector<std::string> const wanted = words_of(words);
    std::lock_guard<std::mutex> const lock(m_mutex);
    std::vector<DownloadEntry> out;
    for (std::size_t i = m_entries.size(); i-- > 0;) {
        DownloadEntry const& entry = m_entries[i];
        if (!wanted.empty()) {
            std::string const text = lowered(entry.file_name) + '\n' + lowered(entry.url);
            if (!std::all_of(wanted.begin(), wanted.end(), [&text](std::string const& word) { return text.find(word) != std::string::npos; }))
                continue;
        }
        out.push_back(entry);
    }
    return out;
}

std::optional<DownloadEntry> DownloadList::find(std::uint64_t id) const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    for (DownloadEntry const& entry : m_entries) {
        if (entry.id == id)
            return entry;
    }
    return std::nullopt;
}

std::size_t DownloadList::size() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return m_entries.size();
}

bool DownloadList::remove(std::uint64_t id)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    std::size_t const gone = std::erase_if(m_entries, [id](DownloadEntry const& entry) { return entry.id == id; });
    if (gone == 0)
        return false;
    ++m_changes;
    return true;
}

bool DownloadList::update(std::uint64_t id, std::function<void(DownloadEntry&)> const& change)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    for (DownloadEntry& entry : m_entries) {
        if (entry.id != id)
            continue;
        change(entry);
        entry.id = id;
        ++m_changes;
        return true;
    }
    return false;
}

void DownloadList::note_progress(std::uint64_t id, std::uint64_t bytes)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    for (DownloadEntry& entry : m_entries) {
        if (entry.id == id) {
            entry.bytes = bytes;
            ++m_progress;
            return;
        }
    }
}

std::uint64_t DownloadList::progress() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return m_progress;
}

std::size_t DownloadList::downloading() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return static_cast<std::size_t>(
        std::count_if(m_entries.begin(), m_entries.end(), [](DownloadEntry const& entry) { return entry.state == DownloadState::Downloading; }));
}

DownloadList::Amount DownloadList::amount_downloading() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    Amount amount { 0, 0 };
    for (DownloadEntry const& one : m_entries) {
        if (one.state != DownloadState::Downloading)
            continue;
        amount.arrived += one.total == 0 ? one.bytes : std::min(one.bytes, one.total);
        if (one.total == 0)
            amount.total.reset();
        else if (amount.total)
            *amount.total += one.total;
    }
    return amount;
}

std::size_t DownloadList::clear(std::int64_t from, std::int64_t until)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    // (What is on its way or held up is not history to be cleared.)
    std::size_t const gone = std::erase_if(m_entries,
        [from, until](DownloadEntry const& entry) { return !entry.unfinished() && entry.time >= from && entry.time < until; });
    if (gone > 0)
        ++m_changes;
    return gone;
}

std::string DownloadList::json() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    std::string out = "{\n  \"version\": 1,\n  \"downloads\": [";
    bool first = true;
    for (DownloadEntry const& entry : m_entries) {
        out += first ? "\n" : ",\n";
        first = false;
        out += "    { \"name\": " + quoted(entry.file_name) + ", \"path\": " + quoted(entry.path) + ", \"url\": " + quoted(entry.url)
            + ", \"type\": " + quoted(entry.content_type) + ", \"bytes\": " + std::to_string(entry.bytes) + ", \"time\": "
            + std::to_string(entry.time);
        if (!entry.error.empty())
            out += ", \"error\": " + quoted(entry.error);
        // What only a download that is not whole has to say.
        if (entry.state != DownloadState::Done) {
            out += std::string(", \"state\": ")
                + (entry.state == DownloadState::Downloading ? "\"downloading\""
                        : entry.state == DownloadState::Waiting ? "\"waiting\""
                        : entry.state == DownloadState::Paused ? "\"paused\""
                        : entry.state == DownloadState::Canceled ? "\"canceled\""
                                                                 : "\"failed\"");
            if (entry.total != 0)
                out += ", \"total\": " + std::to_string(entry.total);
            if (!entry.partial.empty())
                out += ", \"partial\": " + quoted(entry.partial);
            if (!entry.destination.empty())
                out += ", \"destination\": " + quoted(entry.destination);
            if (entry.ranges)
                out += ", \"ranges\": true";
            if (!entry.validator.empty())
                out += ", \"validator\": " + quoted(entry.validator);
            if (!entry.referrer.empty())
                out += ", \"referrer\": " + quoted(entry.referrer);
            if (!entry.container.empty())
                out += ", \"container\": " + quoted(entry.container);
        }
        out += " }";
    }
    out += first ? "]\n}\n" : "\n  ]\n}\n";
    return out;
}

bool DownloadList::restore(std::string_view json)
{
    std::optional<JsonValue> const root = JsonValue::parse(json);
    JsonValue const* const list = root && root->is_object() ? root->get("downloads") : nullptr;
    if (!list || !list->is_array())
        return false;
    std::vector<DownloadEntry> read;
    auto const text_of = [](JsonValue const& value, char const* key) {
        JsonValue const* const field = value.get(key);
        return field && field->is_string() ? field->as_string() : std::string();
    };
    auto const number_of = [](JsonValue const& value, char const* key) {
        JsonValue const* const field = value.get(key);
        return field && field->is_number() && field->as_number() > 0 ? field->as_number() : 0.0;
    };
    for (JsonValue const& value : list->as_array()) {
        if (!value.is_object())
            continue;
        DownloadEntry entry;
        entry.file_name = text_of(value, "name");
        entry.path = text_of(value, "path");
        entry.url = text_of(value, "url");
        entry.content_type = text_of(value, "type");
        entry.bytes = static_cast<std::uint64_t>(number_of(value, "bytes"));
        entry.time = static_cast<std::int64_t>(number_of(value, "time"));
        entry.error = text_of(value, "error");
        if (entry.file_name.empty())
            continue;
        std::string const state = text_of(value, "state");
        if (state.empty()) {
            // (A file written before downloads had states: one with an
            // error had failed.)
            entry.state = entry.error.empty() ? DownloadState::Done : DownloadState::Failed;
        } else {
            entry.state = state == "paused" ? DownloadState::Paused : state == "canceled" ? DownloadState::Canceled : DownloadState::Failed;
            if (state == "downloading" && entry.error.empty())
                entry.error = "It was still on its way when the browser was closed.";
            if (state == "waiting" && entry.error.empty())
                entry.error = "It was still waiting its turn when the browser was closed.";
            entry.total = static_cast<std::uint64_t>(number_of(value, "total"));
            entry.partial = text_of(value, "partial");
            entry.destination = text_of(value, "destination");
            JsonValue const* const ranges = value.get("ranges");
            entry.ranges = ranges && ranges->is_bool() && ranges->as_bool();
            entry.validator = text_of(value, "validator");
            entry.referrer = text_of(value, "referrer");
            entry.container = text_of(value, "container");
        }
        read.push_back(std::move(entry));
    }
    if (read.size() > kept)
        read.erase(read.begin(), read.begin() + static_cast<std::ptrdiff_t>(read.size() - kept));
    std::lock_guard<std::mutex> const lock(m_mutex);
    m_entries = std::move(read);
    m_next_id = 1;
    for (DownloadEntry& entry : m_entries)
        entry.id = m_next_id++;
    ++m_changes;
    return true;
}

std::uint64_t DownloadList::changes() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return m_changes;
}

std::uint64_t DownloadList::additions() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return m_additions;
}

std::string download_size_words(std::uint64_t bytes)
{
    if (bytes < 1000)
        return std::to_string(bytes) + (bytes == 1 ? " byte" : " bytes");
    static constexpr char const* units[] = { "KB", "MB", "GB", "TB" };
    double amount = static_cast<double>(bytes) / 1000.0;
    std::size_t unit = 0;
    while (amount >= 999.95 && unit + 1 < std::size(units)) {
        amount /= 1000.0;
        ++unit;
    }
    char text[32];
    // One decimal under ten, none from ten up: 1.5 KB, 12 MB.
    if (amount < 9.95)
        std::snprintf(text, sizeof text, "%.1f %s", amount, units[unit]);
    else
        std::snprintf(text, sizeof text, "%.0f %s", amount, units[unit]);
    return text;
}

}
