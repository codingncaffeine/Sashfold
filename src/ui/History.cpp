#include "ui/History.h"

#include "core/Json.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <optional>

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

// The words of a query: what stands between its spaces, in lower case.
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

// An address without what every address has: its scheme and slashes, and a
// leading "www." — what a reader types the beginning of.
std::string_view without_prefix(std::string_view url)
{
    if (std::size_t const scheme = url.find("://"); scheme != std::string_view::npos)
        url.remove_prefix(scheme + 3);
    if (url.starts_with("www."))
        url.remove_prefix(4);
    return url;
}

// What a visit counts for by its age, in buckets: the latest count most.
double weight_of_age(std::int64_t seconds)
{
    std::int64_t const day = 24 * 60 * 60;
    if (seconds <= 4 * day)
        return 100;
    if (seconds <= 14 * day)
        return 70;
    if (seconds <= 31 * day)
        return 50;
    if (seconds <= 90 * day)
        return 30;
    return 10;
}

}

bool History::keeps(std::string_view url)
{
    if (url.empty() || url.size() > 2000)
        return false;
    for (std::string_view const scheme : { "http://", "https://", "file://", "data:" }) {
        if (url.starts_with(scheme))
            return true;
    }
    return false;
}

std::uint32_t History::page_of(std::string_view url)
{
    std::string key(url);
    if (auto const found = m_index.find(key); found != m_index.end())
        return found->second;
    auto const index = static_cast<std::uint32_t>(m_pages.size());
    Page page;
    page.url = key;
    page.lower_url = lowered(key);
    m_pages.push_back(std::move(page));
    m_index.emplace(std::move(key), index);
    return index;
}

void History::visit(std::string_view url, std::string_view title, std::int64_t time, bool typed)
{
    if (!keeps(url))
        return;
    std::lock_guard<std::mutex> const lock(m_mutex);
    if (m_kept_days <= 0)
        return;
    std::uint32_t const index = page_of(url);
    Page& page = m_pages[index];
    if (!title.empty() && page.title != title) {
        page.title = std::string(title);
        page.lower_title = lowered(title);
    }
    ++page.visits;
    if (typed)
        ++page.typed;
    page.last = std::max(page.last, time);
    m_visits.push_back(Visit { m_next_id++, time, index, typed });
    if (m_visits.size() > kept_visits) {
        // The oldest go, a tenth at a time, so that this is rare.
        m_visits.erase(m_visits.begin(), m_visits.begin() + static_cast<std::ptrdiff_t>(kept_visits / 10));
        recount();
    }
    ++m_changes;
}

void History::set_title(std::string_view url, std::string_view title)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    auto const found = m_index.find(std::string(url));
    if (found == m_index.end() || title.empty() || m_pages[found->second].title == title)
        return;
    m_pages[found->second].title = std::string(title);
    m_pages[found->second].lower_title = lowered(title);
    ++m_changes;
}

std::vector<HistoryVisit> History::visits(std::string_view words, std::size_t limit, std::size_t skip, std::size_t* total) const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    std::vector<std::string> const wanted = words_of(words);
    // Which pages answer the words, worked out once a page.
    std::vector<char> answers;
    if (!wanted.empty()) {
        answers.resize(m_pages.size(), 0);
        for (std::size_t i = 0; i < m_pages.size(); ++i) {
            Page const& page = m_pages[i];
            answers[i] = std::all_of(wanted.begin(), wanted.end(), [&page](std::string const& word) {
                return page.lower_url.find(word) != std::string::npos || page.lower_title.find(word) != std::string::npos;
            });
        }
    }
    std::vector<HistoryVisit> out;
    std::size_t seen = 0;
    for (std::size_t i = m_visits.size(); i-- > 0;) {
        Visit const& visit = m_visits[i];
        if (!wanted.empty() && !answers[visit.page])
            continue;
        if (seen >= skip && out.size() < limit) {
            Page const& page = m_pages[visit.page];
            out.push_back(HistoryVisit { visit.id, visit.time, page.url, page.title });
        }
        ++seen;
        if (total == nullptr && out.size() >= limit)
            break;
    }
    if (total != nullptr)
        *total = seen;
    return out;
}

std::size_t History::size() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return m_visits.size();
}

std::uint32_t History::visit_count(std::string_view url) const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    auto const found = m_index.find(std::string(url));
    return found == m_index.end() ? 0 : m_pages[found->second].visits;
}

void History::forget_visit_of(Visit const& visit)
{
    Page& page = m_pages[visit.page];
    if (page.visits > 0)
        --page.visits;
    if (visit.typed && page.typed > 0)
        --page.typed;
}

void History::recount()
{
    std::vector<Page> kept;
    std::vector<std::uint32_t> moved(m_pages.size(), std::numeric_limits<std::uint32_t>::max());
    for (Page& page : m_pages) {
        page.visits = 0;
        page.typed = 0;
        page.last = 0;
    }
    for (Visit const& visit : m_visits) {
        Page& page = m_pages[visit.page];
        ++page.visits;
        if (visit.typed)
            ++page.typed;
        page.last = std::max(page.last, visit.time);
    }
    for (std::size_t i = 0; i < m_pages.size(); ++i) {
        if (m_pages[i].visits == 0)
            continue;
        moved[i] = static_cast<std::uint32_t>(kept.size());
        kept.push_back(std::move(m_pages[i]));
    }
    for (Visit& visit : m_visits)
        visit.page = moved[visit.page];
    m_pages = std::move(kept);
    m_index.clear();
    for (std::size_t i = 0; i < m_pages.size(); ++i)
        m_index.emplace(m_pages[i].url, static_cast<std::uint32_t>(i));
}

bool History::remove_visit(std::uint64_t id)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    auto const found = std::find_if(m_visits.begin(), m_visits.end(), [id](Visit const& visit) { return visit.id == id; });
    if (found == m_visits.end())
        return false;
    m_visits.erase(found);
    recount();
    ++m_changes;
    return true;
}

std::size_t History::remove_url(std::string_view url)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    auto const found = m_index.find(std::string(url));
    if (found == m_index.end())
        return 0;
    std::uint32_t const page = found->second;
    std::size_t const before = m_visits.size();
    std::erase_if(m_visits, [page](Visit const& visit) { return visit.page == page; });
    std::size_t const gone = before - m_visits.size();
    recount();
    ++m_changes;
    return gone;
}

std::size_t History::clear(std::int64_t from, std::int64_t until)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    std::size_t const before = m_visits.size();
    std::erase_if(m_visits, [from, until](Visit const& visit) { return visit.time >= from && visit.time < until; });
    std::size_t const gone = before - m_visits.size();
    if (gone == 0)
        return 0;
    recount();
    ++m_changes;
    return gone;
}

void History::expire(std::int64_t now)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    std::int64_t const oldest = m_kept_days <= 0 ? std::numeric_limits<std::int64_t>::max() : now - std::int64_t { m_kept_days } * 24 * 60 * 60;
    std::size_t const before = m_visits.size();
    std::erase_if(m_visits, [oldest](Visit const& visit) { return visit.time < oldest; });
    if (m_visits.size() == before)
        return;
    recount();
    ++m_changes;
}

void History::set_kept_days(int days)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    m_kept_days = std::max(0, days);
}

int History::kept_days() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return m_kept_days;
}

std::vector<HistorySuggestion> History::suggest(std::string_view typed, std::int64_t now, std::size_t limit) const
{
    std::vector<std::string> const wanted = words_of(typed);
    std::vector<HistorySuggestion> out;
    if (wanted.empty() || limit == 0)
        return out;
    // What was typed as one piece, the way an address is typed: without
    // its scheme, should the reader have written one.
    std::string whole = lowered(typed);
    while (!whole.empty() && (whole.back() == ' ' || whole.back() == '\t'))
        whole.pop_back();
    while (!whole.empty() && (whole.front() == ' ' || whole.front() == '\t'))
        whole.erase(whole.begin());
    std::string const typed_address(without_prefix(whole));

    std::lock_guard<std::mutex> const lock(m_mutex);
    for (Page const& page : m_pages) {
        if (page.visits == 0)
            continue;
        std::string const& url = page.lower_url;
        std::string_view const address = without_prefix(url);
        // How well it answers: the address begins with what was typed; a
        // part of its host does; every word is somewhere in the address or
        // the title.
        double answers = 0;
        if (whole.find("://") != std::string::npos) {
            // Typed with its scheme, an address is taken at its word.
            answers = url.starts_with(whole) ? 4 : 0;
        } else if (!typed_address.empty() && address.starts_with(typed_address)) {
            answers = 4;
        } else {
            std::string_view const host = address.substr(0, address.find_first_of("/?#"));
            bool label_begins = false;
            for (std::size_t at = 0; !typed_address.empty() && at < host.size();) {
                if (host.substr(at).starts_with(typed_address)) {
                    label_begins = true;
                    break;
                }
                std::size_t const dot = host.find('.', at);
                if (dot == std::string_view::npos)
                    break;
                at = dot + 1;
            }
            if (label_begins) {
                answers = 2;
            } else {
                if (std::all_of(wanted.begin(), wanted.end(), [&page](std::string const& word) {
                        return page.lower_url.find(word) != std::string::npos || page.lower_title.find(word) != std::string::npos;
                    }))
                    answers = 1;
            }
        }
        if (answers == 0)
            continue;
        // How often, how lately, and whether by typing: an address the
        // reader wrote out counts twenty times one a link led to.
        double const visits = static_cast<double>(page.visits - std::min(page.typed, page.visits)) + 20.0 * static_cast<double>(page.typed);
        double const score = answers * visits * weight_of_age(std::max<std::int64_t>(0, now - page.last));
        out.push_back(HistorySuggestion { page.url, page.title, score, page.visits, page.last });
    }
    std::sort(out.begin(), out.end(), [](HistorySuggestion const& a, HistorySuggestion const& b) {
        if (a.score != b.score)
            return a.score > b.score;
        if (a.last != b.last)
            return a.last > b.last;
        return a.url < b.url;
    });
    if (out.size() > limit)
        out.resize(limit);
    return out;
}

std::vector<HistorySuggestion> History::most_visited(std::int64_t now, std::size_t limit, std::span<std::string const> without) const
{
    std::vector<HistorySuggestion> sites;
    std::unordered_map<std::string, std::size_t> by_host;
    std::vector<double> best; // the score of the page each site is shown by
    std::lock_guard<std::mutex> const lock(m_mutex);
    for (Page const& page : m_pages) {
        if (page.visits == 0 || !page.lower_url.starts_with("http"))
            continue;
        std::string_view const address = without_prefix(page.lower_url);
        std::string host(address.substr(0, address.find_first_of("/?#")));
        if (host.empty() || std::ranges::find(without, host) != without.end())
            continue;
        double const score = static_cast<double>(page.visits) * weight_of_age(std::max<std::int64_t>(0, now - page.last));
        auto const [found, fresh] = by_host.try_emplace(std::move(host), sites.size());
        if (fresh) {
            sites.push_back({ page.url, page.title, 0, 0, 0 });
            best.push_back(-1);
        }
        HistorySuggestion& site = sites[found->second];
        site.score += score;
        site.visits += page.visits;
        site.last = std::max(site.last, page.last);
        if (score > best[found->second]) {
            best[found->second] = score;
            site.url = page.url;
            site.title = page.title;
        }
    }
    std::ranges::sort(sites, [](HistorySuggestion const& a, HistorySuggestion const& b) {
        return a.score != b.score ? a.score > b.score : a.last != b.last ? a.last > b.last : a.url < b.url;
    });
    if (sites.size() > limit)
        sites.resize(limit);
    return sites;
}

std::string History::json() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    // A page a line: its address, its title, and when it was visited —
    // the moments the reader typed its address listed again under "typed".
    std::vector<std::vector<Visit const*>> by_page(m_pages.size());
    for (Visit const& visit : m_visits)
        by_page[visit.page].push_back(&visit);
    std::string out = "{\n  \"version\": 1,\n  \"pages\": [";
    bool first = true;
    for (std::size_t i = 0; i < m_pages.size(); ++i) {
        if (by_page[i].empty())
            continue;
        out += first ? "\n" : ",\n";
        first = false;
        out += "    { \"url\": " + quoted(m_pages[i].url) + ", \"title\": " + quoted(m_pages[i].title) + ", \"visits\": [";
        std::string typed;
        for (std::size_t v = 0; v < by_page[i].size(); ++v) {
            out += (v ? ", " : "") + std::to_string(by_page[i][v]->time);
            if (by_page[i][v]->typed)
                typed += (typed.empty() ? "" : ", ") + std::to_string(by_page[i][v]->time);
        }
        out += "]";
        if (!typed.empty())
            out += ", \"typed\": [" + typed + "]";
        out += " }";
    }
    out += first ? "]\n}\n" : "\n  ]\n}\n";
    return out;
}

bool History::restore(std::string_view json)
{
    std::optional<JsonValue> const root = JsonValue::parse(json);
    JsonValue const* const pages = root && root->is_object() ? root->get("pages") : nullptr;
    if (!pages || !pages->is_array())
        return false;
    std::vector<Page> read_pages;
    std::unordered_map<std::string, std::uint32_t> read_index;
    std::vector<Visit> read_visits;
    for (JsonValue const& entry : pages->as_array()) {
        JsonValue const* const url = entry.get("url");
        JsonValue const* const times = entry.get("visits");
        if (!url || !url->is_string() || !times || !times->is_array() || !keeps(url->as_string()))
            continue;
        std::vector<std::int64_t> typed;
        if (JsonValue const* const list = entry.get("typed"); list && list->is_array()) {
            for (JsonValue const& time : list->as_array()) {
                if (time.is_number())
                    typed.push_back(static_cast<std::int64_t>(time.as_number()));
            }
        }
        // An address the file names twice is one page.
        auto const known = read_index.find(url->as_string());
        auto const index = known != read_index.end() ? known->second : static_cast<std::uint32_t>(read_pages.size());
        if (known == read_index.end()) {
            Page page;
            page.url = url->as_string();
            page.lower_url = lowered(page.url);
            read_pages.push_back(std::move(page));
            read_index.emplace(url->as_string(), index);
        }
        if (JsonValue const* const title = entry.get("title"); title && title->is_string() && !title->as_string().empty()) {
            read_pages[index].title = title->as_string();
            read_pages[index].lower_title = lowered(title->as_string());
        }
        for (JsonValue const& time : times->as_array()) {
            if (!time.is_number())
                continue;
            auto const when = static_cast<std::int64_t>(time.as_number());
            auto const was_typed = std::find(typed.begin(), typed.end(), when);
            bool const by_typing = was_typed != typed.end();
            if (by_typing)
                typed.erase(was_typed); // each moment once
            read_visits.push_back(Visit { 0, when, index, by_typing });
        }
    }
    // In the order they were made; the same moment in the file's order.
    std::stable_sort(read_visits.begin(), read_visits.end(), [](Visit const& a, Visit const& b) { return a.time < b.time; });
    std::lock_guard<std::mutex> const lock(m_mutex);
    m_pages = std::move(read_pages);
    m_visits = std::move(read_visits);
    m_next_id = 1;
    for (Visit& visit : m_visits)
        visit.id = m_next_id++;
    recount();
    ++m_changes;
    return true;
}

std::uint64_t History::changes() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return m_changes;
}

}
