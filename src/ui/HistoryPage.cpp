#include "ui/HistoryPage.h"

#include "ui/InternalPages.h"

#include <cstdio>

namespace sashfold::ui {

namespace {

std::string escaped(std::string_view text)
{
    return html_escape(text);
}

std::string trimmed(std::string_view text)
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\n' || text.front() == '\r'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\n' || text.back() == '\r'))
        text.remove_suffix(1);
    return std::string(text);
}

std::optional<std::uint64_t> number_of(std::string const& text)
{
    if (text.empty() || text.size() > 18)
        return std::nullopt;
    std::uint64_t value = 0;
    for (char const c : text) {
        if (c < '0' || c > '9')
            return std::nullopt;
        value = value * 10 + static_cast<std::uint64_t>(c - '0');
    }
    return value;
}

std::string counted(std::size_t count, char const* one, char const* many)
{
    return std::to_string(count) + " " + (count == 1 ? one : many);
}

// The page's own drawings: a clock for the list, a brush for clearing, a
// sheet for a page, and a large clock for a list with nothing in it.
constexpr std::string_view clock_icon
    = R"(<svg class="ico" width="16" height="16" viewBox="0 0 16 16"><circle cx="8" cy="8" r="6" fill="none" stroke="currentColor" stroke-width="1.2"/><path d="M8 4.5V8l2.5 1.5" fill="none" stroke="currentColor" stroke-width="1.2"/></svg>)";
constexpr std::string_view clear_icon
    = R"(<svg class="ico" width="16" height="16" viewBox="0 0 16 16"><path d="M3 4.5h10M6.5 4.5v-2h3v2M4.5 4.5l.7 9h5.6l.7-9" fill="none" stroke="currentColor" stroke-width="1.2"/></svg>)";
constexpr std::string_view page_icon
    = R"(<svg class="ico" width="16" height="16" viewBox="0 0 16 16"><path d="M3.5 1.5h6l3 3v10h-9z" fill="none" stroke="currentColor" stroke-width="1.2"/><path d="M9.5 1.5v3h3" fill="none" stroke="currentColor" stroke-width="1.2"/></svg>)";
constexpr std::string_view large_clock
    = R"(<svg width="56" height="56" viewBox="0 0 16 16"><circle cx="8" cy="8" r="6" fill="none" stroke="currentColor" stroke-width="0.7"/><path d="M8 4.5V8l2.5 1.5" fill="none" stroke="currentColor" stroke-width="0.7"/></svg>)";

// The list's part of a view's query: its search and its page.
std::string view_query(HistoryRequest const& view, std::size_t page)
{
    std::string query;
    if (!view.search.empty())
        query = "q=" + encode_query_value(view.search);
    if (page > 0)
        query += (query.empty() ? "" : "&") + std::string("p=") + std::to_string(page);
    return query;
}

// An address of the page that asks for something and keeps the view.
std::string asking(HistoryRequest const& view, std::string const& what)
{
    std::string const kept = view_query(view, view.page);
    return "about:history?" + what + (kept.empty() ? "" : "&" + kept);
}

// The host an address is on, as a row says where its page is; the address
// itself where it has none (a file, a document in itself).
std::string_view host_of(std::string_view url)
{
    std::size_t const scheme = url.find("://");
    if (scheme == std::string_view::npos)
        return {};
    std::string_view rest = url.substr(scheme + 3);
    rest = rest.substr(0, rest.find_first_of("/?#"));
    if (std::size_t const at = rest.rfind('@'); at != std::string_view::npos)
        rest.remove_prefix(at + 1);
    return rest;
}

std::string clear_view(HistoryRequest const& view)
{
    auto const option = [&view](char const* value, char const* words) {
        bool const chosen = view.range.empty() ? std::string_view(value) == "hour" : view.range == value;
        return std::string("<option value=\"") + value + "\"" + (chosen ? " selected" : "") + ">" + words + "</option>";
    };
    // Unsaid, history, cookies and the cache are all marked, as in the
    // dialog other browsers open.
    bool const fresh = !view.clear;
    auto const check = [fresh](char const* name, bool marked, char const* words, char const* explained) {
        return std::string("<label class=\"check\"><input type=\"checkbox\" name=\"") + name + "\"" + (fresh || marked ? " checked" : "")
            + "><span><b>" + words + "</b><br><span class=\"explain\">" + explained + "</span></span></label>\n";
    };
    std::string out = "<div class=\"head\"><h2>" + std::string(clear_icon) + " Clear browsing data</h2></div>\n"
                      "<form class=\"section clear\" action=\"about:history\"><input type=\"hidden\" name=\"clear\" value=\"1\">"
                      "<input type=\"hidden\" name=\"view\" value=\"clear\">\n"
                      "<label class=\"range\">Time range <select name=\"range\">";
    out += option("hour", "Last hour") + option("day", "Last 24 hours") + option("week", "Last 7 days") + option("month", "Last 4 weeks")
        + option("all", "All time");
    out += "</select></label>\n";
    out += check("history", view.history, "Browsing history", "The pages visited, as this page lists them and the address bar suggests them.");
    out += check("cookies", view.cookies, "Cookies and other site data",
        "Signs you out of most sites. Cookies, and what sites have stored on this computer, in every container.");
    out += check("cache", view.cache, "Cached pictures and files", "Copies kept to open pages faster. Sites may load more slowly on the next visit.");
    out += "<div class=\"buttons\"><button class=\"primary\" name=\"go\" value=\"1\">Clear data</button><a class=\"button\" href=\"about:history\">Cancel</a></div></form>\n";
    return out;
}

}

HistoryRequest history_request_of(std::optional<std::string> const& url_query)
{
    HistoryRequest request;
    if (!url_query)
        return request;
    for (auto const& [name, value] : query_fields(*url_query)) {
        if (name == "q")
            request.search = trimmed(value);
        else if (name == "p")
            request.page = static_cast<std::size_t>(number_of(value).value_or(0));
        else if (name == "view")
            request.clear_view = value == "clear";
        else if (name == "remove")
            request.remove = number_of(value);
        else if (name == "forget")
            request.forget = value;
        else if (name == "clear")
            request.clear = true;
        else if (name == "range")
            request.range = value;
        else if (name == "history")
            request.history = true;
        else if (name == "cookies")
            request.cookies = true;
        else if (name == "cache")
            request.cache = true;
    }
    if (request.forget && request.forget->empty())
        request.forget.reset();
    return request;
}

std::string history_view_address(HistoryRequest const& view)
{
    if (view.clear_view)
        return "about:history?view=clear";
    std::string const query = view_query(view, view.page);
    return query.empty() ? "about:history" : "about:history?" + query;
}

std::optional<std::int64_t> history_range_start(std::string_view range, std::int64_t now)
{
    constexpr std::int64_t hour = 60 * 60;
    if (range == "hour")
        return now - hour;
    if (range == "day")
        return now - 24 * hour;
    if (range == "week")
        return now - 7 * 24 * hour;
    if (range == "month")
        return now - 28 * 24 * hour;
    if (range == "all")
        return 0;
    return std::nullopt;
}

std::string history_range_words(std::string_view range)
{
    if (range == "hour")
        return "the last hour";
    if (range == "day")
        return "the last 24 hours";
    if (range == "week")
        return "the last 7 days";
    if (range == "month")
        return "the last 4 weeks";
    return "all time";
}

std::string history_day_words(int year, int month, int day, int weekday)
{
    static constexpr char const* days[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
    static constexpr char const* months[] = { "January", "February", "March", "April", "May", "June", "July", "August", "September",
        "October", "November", "December" };
    return std::string(days[((weekday % 7) + 7) % 7]) + ", " + months[((month - 1) % 12 + 12) % 12] + " " + std::to_string(day) + ", "
        + std::to_string(year);
}

std::string history_time_words(int hour, int minute)
{
    int const twelve = hour % 12 == 0 ? 12 : hour % 12;
    char text[16];
    std::snprintf(text, sizeof text, "%d:%02d %s", twelve, ((minute % 60) + 60) % 60, hour % 24 < 12 ? "AM" : "PM");
    return text;
}

std::string history_page(HistoryPageContent const& content)
{
    HistoryRequest const& view = content.view;
    bool const searching = !view.search.empty();

    std::string body = "<div class=\"top\"><h1>History</h1><form class=\"search\" action=\"about:history\">"
                       "<input name=\"q\" placeholder=\"Search history\" value=\""
        + escaped(view.search) + "\"><button>Search</button></form></div>\n";
    if (!content.notice.empty())
        body += "<p class=\"notice\">" + escaped(content.notice) + "</p>\n";

    body += "<div class=\"panes\">\n<div class=\"side\"><div class=\"card places\">\n";
    body += "<a class=\"place" + std::string(view.clear_view ? "" : " here") + "\" href=\"about:history\">" + std::string(clock_icon)
        + "<span class=\"label\">History</span><span class=\"count\">" + std::to_string(content.kept) + "</span></a>\n";
    body += "<div class=\"rule\"></div><a class=\"place" + std::string(view.clear_view ? " here" : "")
        + "\" href=\"about:history?view=clear\">" + std::string(clear_icon) + "<span class=\"label\">Clear browsing data</span></a>\n</div>\n";
    // How long visits are kept is the reader's to set, on the settings page.
    std::string const kept_for = content.kept_days <= 0 ? std::string("History is turned off: no visit is kept.")
        : content.kept_days % 365 == 0 ? "Visits are kept for " + std::string(content.kept_days == 365 ? "a year" : std::to_string(content.kept_days / 365) + " years") + "."
                                       : "Visits are kept for " + std::to_string(content.kept_days) + " days.";
    body += "<div class=\"card pad\"><h3>About history</h3><p class=\"hint\" style=\"margin: 0\">" + kept_for
        + " <a href=\"about:settings?section=privacy\">Change that in Settings.</a> Ctrl+H opens "
          "this page, and Ctrl+Shift+Delete opens Clear browsing data.</p></div>\n</div>\n";

    body += "<div class=\"main card\">\n";
    if (view.clear_view) {
        body += clear_view(view);
    } else {
        if (searching) {
            body += "<div class=\"head\"><h2>\xE2\x80\x9C" + escaped(view.search) + "\xE2\x80\x9D</h2><span class=\"tools\"><span class=\"muted\">"
                + counted(content.total, "visit", "visits") + " found</span><a href=\"about:history\">Clear the search</a></span></div>\n";
        }
        if (content.rows.empty()) {
            body += "<div class=\"empty\">" + std::string(large_clock)
                + (searching ? "<p>No visit's title or address holds those words.</p>"
                             : content.total > 0 ? "<p>There are no visits this far back.</p>"
                                                 : "<p>Nothing has been visited yet.</p><p class=\"muted\">The pages you open are listed here, "
                                                   "the latest first.</p>")
                + "</div>\n";
        }
        std::string day;
        for (HistoryRow const& row : content.rows) {
            if (row.day != day) {
                day = row.day;
                body += "<div class=\"day\">" + escaped(day) + "</div>\n";
            }
            HistoryVisit const& visit = row.visit;
            std::string const host(host_of(visit.url));
            body += "<div class=\"item\"><span class=\"when\">" + escaped(row.time) + "</span>" + std::string(page_icon) + "<div class=\"what\">"
                + "<a class=\"name\" href=\"" + escaped(visit.url) + "\">" + escaped(visit.title.empty() ? visit.url : visit.title) + "</a>"
                + "<div class=\"sub\">" + escaped(host.empty() ? visit.url : host) + "</div></div><div class=\"do\">";
            if (!host.empty() && !searching)
                body += "<a href=\"about:history?q=" + escaped(encode_query_value(host)) + "\">More from this site</a>";
            body += "<a class=\"danger\" href=\"" + escaped(asking(view, "remove=" + std::to_string(visit.id))) + "\">Remove</a></div></div>\n";
        }
        // Newer and older pages of the list, where it has more than one.
        std::size_t const shown_before = view.page * content.per_page;
        bool const older = shown_before + content.rows.size() < content.total;
        if (view.page > 0 || older) {
            body += "<div class=\"foot pages\">";
            if (view.page > 0) {
                std::string const query = view_query(view, view.page - 1);
                body += "<a class=\"button\" href=\"about:history" + escaped(query.empty() ? "" : "?" + query) + "\">Newer</a>";
            }
            if (older)
                body += "<a class=\"button\" href=\"about:history?" + escaped(view_query(view, view.page + 1)) + "\">Older</a>";
            body += "<span class=\"muted\">" + std::to_string(shown_before + (content.rows.empty() ? 0 : 1)) + "\xE2\x80\x93"
                + std::to_string(shown_before + content.rows.size()) + " of " + std::to_string(content.total) + "</span></div>\n";
        }
    }
    body += "</div>\n</div>\n";

    static constexpr std::string_view more_style = R"(<style>
.day { padding: 16px 20px 8px 20px; font-size: 14px; font-weight: bold; color: var(--text); background-color: var(--card); border-bottom: 1px solid var(--line) }
.when { flex: none; width: 70px; font-size: 13px; color: var(--muted) }
.pages { display: flex; align-items: center; gap: 8px }
.pages .muted { font-size: 13px; margin: 0 0 0 8px }
.clear { padding: 18px 20px 20px 20px; border-bottom: 0 }
.range { display: block; font-size: 14px; color: var(--text); margin: 0 0 16px 0 }
.range select { margin: 0 0 0 8px }
.check { display: flex; align-items: flex-start; gap: 10px; margin: 0 0 14px 0; font-size: 15px }
.check input { flex: none; width: 16px; height: 16px; padding: 0; margin: 3px 0 0 0; border-radius: 3px }
.check .explain { font-size: 13px }
</style>)";
    return internal_page("History", body, std::string(manager_page_style()) + std::string(more_style));
}

}
