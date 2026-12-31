#include "ui/DownloadsPage.h"

#include "ui/InternalPages.h"

#include <algorithm>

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

// The page's own drawings: a tray with an arrow into it, a sheet for a
// file, and a large tray for a list with nothing in it.
constexpr std::string_view tray_icon
    = R"(<svg class="ico" width="16" height="16" viewBox="0 0 16 16"><path d="M8 2v7.5M5 6.8l3 3 3-3M2.5 10.5v3h11v-3" fill="none" stroke="currentColor" stroke-width="1.3"/></svg>)";
constexpr std::string_view file_icon
    = R"(<svg class="ico" width="16" height="16" viewBox="0 0 16 16"><path d="M3.5 1.5h6l3 3v10h-9z" fill="none" stroke="currentColor" stroke-width="1.2"/><path d="M9.5 1.5v3h3" fill="none" stroke="currentColor" stroke-width="1.2"/></svg>)";
constexpr std::string_view large_tray
    = R"(<svg width="56" height="56" viewBox="0 0 16 16"><path d="M8 2v7.5M5 6.8l3 3 3-3M2.5 10.5v3h11v-3" fill="none" stroke="currentColor" stroke-width="0.8"/></svg>)";

std::string view_query(DownloadsRequest const& view)
{
    return view.search.empty() ? std::string() : "q=" + encode_query_value(view.search);
}

// An address of the page that asks for something and keeps the view.
std::string asking(DownloadsRequest const& view, std::string const& what)
{
    std::string const kept = view_query(view);
    return "about:downloads?" + what + (kept.empty() ? "" : "&" + kept);
}

}

DownloadsRequest downloads_request_of(std::optional<std::string> const& url_query)
{
    DownloadsRequest request;
    if (!url_query)
        return request;
    for (auto const& [name, value] : query_fields(*url_query)) {
        if (name == "q")
            request.search = trimmed(value);
        else if (name == "open")
            request.open = number_of(value);
        else if (name == "show")
            request.show = number_of(value);
        else if (name == "again")
            request.again = number_of(value);
        else if (name == "remove")
            request.remove = number_of(value);
        else if (name == "pause")
            request.pause = number_of(value);
        else if (name == "resume")
            request.resume = number_of(value);
        else if (name == "cancel")
            request.cancel = number_of(value);
        else if (name == "now")
            request.now = number_of(value);
        else if (name == "all") {
            request.pause_all = value == "pause";
            request.resume_all = value == "resume";
            request.retry_failed = value == "retry";
        } else if (name == "clear")
            request.clear = true;
    }
    return request;
}

std::string downloads_view_address(DownloadsRequest const& view)
{
    std::string const query = view_query(view);
    return query.empty() ? "about:downloads" : "about:downloads?" + query;
}

std::string download_time_left(std::uint64_t bytes_left, double bytes_per_second)
{
    if (bytes_per_second < 1)
        return {};
    double const seconds = static_cast<double>(bytes_left) / bytes_per_second;
    if (seconds > 99.0 * 3600)
        return {};
    auto const whole = static_cast<std::uint64_t>(seconds + 0.999);
    if (whole < 60)
        return std::to_string(std::max<std::uint64_t>(whole, 1)) + " s left";
    if (whole < 3600)
        return std::to_string((whole + 59) / 60) + " min left";
    std::uint64_t const minutes = (whole % 3600) / 60;
    return std::to_string(whole / 3600) + " h" + (minutes == 0 ? std::string() : " " + std::to_string(minutes) + " min") + " left";
}

std::string downloads_page(DownloadsPageContent const& content)
{
    DownloadsRequest const& view = content.view;
    bool const searching = !view.search.empty();

    std::string body = "<div class=\"top\"><h1>Downloads</h1><form class=\"search\" action=\"about:downloads\">"
                       "<input name=\"q\" placeholder=\"Search downloads\" value=\""
        + escaped(view.search) + "\"><button>Search</button></form></div>\n";
    if (!content.notice.empty())
        body += "<p class=\"notice\">" + escaped(content.notice) + "</p>\n";

    body += "<div class=\"panes\">\n<div class=\"side\"><div class=\"card places\">\n";
    body += "<a class=\"place here\" href=\"about:downloads\">" + std::string(tray_icon)
        + "<span class=\"label\">Downloads</span><span class=\"count\">" + std::to_string(content.kept) + "</span></a>\n</div>\n";
    body += "<div class=\"card pad\"><h3>Where files go</h3><p class=\"hint\" style=\"margin: 0; overflow-wrap: anywhere\">";
    body += content.folder.empty() ? std::string("No downloads folder is set, so nothing is saved.") : escaped(content.folder);
    body += "</p><p class=\"hint\">Ctrl+J opens this page. A file is opened only when you ask, by the program your desktop has for it. "
            "Taking a download off this list leaves its file where it is.</p></div>\n</div>\n";

    body += "<div class=\"main card\">\n";
    if (searching) {
        body += "<div class=\"head\"><h2>\xE2\x80\x9C" + escaped(view.search) + "\xE2\x80\x9D</h2><span class=\"tools\"><span class=\"muted\">"
            + std::to_string(content.rows.size()) + (content.rows.size() == 1 ? " download" : " downloads")
            + " found</span><a href=\"about:downloads\">Clear the search</a></span></div>\n";
    } else if (!content.rows.empty()) {
        // What can be done with several at once, where there are several.
        std::size_t coming = 0;
        std::size_t held = 0;
        std::size_t failed = 0;
        for (DownloadRow const& row : content.rows) {
            DownloadEntry const& entry = row.entry;
            coming += entry.state == DownloadState::Downloading || entry.state == DownloadState::Waiting ? 1 : 0;
            held += entry.state == DownloadState::Paused ? 1 : 0;
            failed += entry.state == DownloadState::Failed && !entry.url.empty() ? 1 : 0;
        }
        std::string several;
        if (coming >= 2)
            several += "<a href=\"about:downloads?all=pause\">Pause all</a>";
        if (held >= 2)
            several += "<a href=\"about:downloads?all=resume\">Resume all</a>";
        if (failed >= 2)
            several += "<a href=\"about:downloads?all=retry\">Retry all that failed</a>";
        body += "<div class=\"head\"><h2>" + std::string(tray_icon) + " Downloads</h2><span class=\"tools\">" + several
            + "<a href=\"about:downloads?clear=1\">"
                "Clear the list</a></span></div>\n";
    }
    if (content.rows.empty()) {
        body += "<div class=\"empty\">" + std::string(large_tray)
            + (searching ? "<p>No download's name or address holds those words.</p>"
                         : "<p>Nothing has been downloaded yet.</p><p class=\"muted\">Files you download are listed here, the latest first.</p>")
            + "</div>\n";
    }
    for (DownloadRow const& row : content.rows) {
        DownloadEntry const& entry = row.entry;
        std::string const id = std::to_string(entry.id);
        if (entry.state != DownloadState::Done) {
            // One that is not whole: on its way, held up, failed or given up.
            bool const coming = entry.state == DownloadState::Downloading;
            bool const waiting = entry.state == DownloadState::Waiting;
            std::string const amount = entry.total != 0
                ? download_size_words(entry.bytes) + " of " + download_size_words(entry.total)
                : download_size_words(entry.bytes);
            int const percent = entry.total != 0 ? static_cast<int>(std::min<std::uint64_t>(100, entry.bytes * 100 / entry.total)) : 0;
            body += "<div class=\"item\">" + std::string(file_icon) + "<div class=\"what\"><span class=\"name" + std::string(coming || waiting ? "" : " gone")
                + "\">" + escaped(entry.file_name) + "</span><div class=\"sub\">" + escaped(entry.url) + "</div><div class=\"sub path\">";
            if (coming) {
                body += escaped(amount);
                if (entry.total != 0)
                    body += " \xC2\xB7 " + std::to_string(percent) + "%";
                if (row.speed >= 1) {
                    body += " \xC2\xB7 " + escaped(download_size_words(static_cast<std::uint64_t>(row.speed))) + "/s";
                    std::string const left
                        = entry.total > entry.bytes ? download_time_left(entry.total - entry.bytes, row.speed) : std::string();
                    if (!left.empty())
                        body += " \xC2\xB7 " + left;
                }
                if (!entry.error.empty())
                    body += " \xC2\xB7 <span class=\"sure\">" + escaped(entry.error) + "</span>";
            } else if (waiting) {
                body += "Waiting for its turn" + (entry.bytes != 0 ? " \xC2\xB7 " + escaped(amount) : std::string());
            } else if (entry.state == DownloadState::Paused) {
                body += "Paused \xC2\xB7 " + escaped(amount);
            } else if (entry.state == DownloadState::Canceled) {
                body += "Canceled";
            } else {
                body += "<span class=\"sure\">Failed: " + escaped(entry.error) + "</span>";
                if (entry.bytes != 0 && !entry.partial.empty())
                    body += " \xC2\xB7 " + escaped(amount) + " kept";
            }
            body += "</div>";
            if (entry.unfinished()) {
                body += "<div class=\"bar\"><div class=\"" + std::string(entry.total == 0 ? "done unknown" : coming ? "done" : "done held") + "\" style=\"width: "
                    + std::to_string(entry.total != 0 ? percent : coming ? 100 : 0) + "%\"></div></div>";
            }
            body += "</div><div class=\"do\">";
            if (waiting) {
                body += "<a href=\"" + escaped(asking(view, "now=" + id)) + "\">Start now</a>";
            }
            if (coming || waiting) {
                body += "<a href=\"" + escaped(asking(view, "pause=" + id)) + "\">Pause</a><a class=\"danger\" href=\""
                    + escaped(asking(view, "cancel=" + id)) + "\">Cancel</a>";
            } else {
                if (!entry.url.empty()) {
                    body += "<a href=\"" + escaped(asking(view, "resume=" + id)) + "\">"
                        + (entry.state == DownloadState::Paused ? "Resume" : entry.state == DownloadState::Failed ? "Retry" : "Download again") + "</a>";
                }
                if (entry.state == DownloadState::Paused)
                    body += "<a class=\"danger\" href=\"" + escaped(asking(view, "cancel=" + id)) + "\">Cancel</a>";
                body += "<a class=\"danger\" href=\"" + escaped(asking(view, "remove=" + id)) + "\">Remove from list</a>";
            }
            body += "</div></div>\n";
            continue;
        }
        bool const failed = !entry.error.empty();
        bool const usable = !failed && row.there;
        body += "<div class=\"item\">" + std::string(file_icon) + "<div class=\"what\">";
        if (usable)
            body += "<a class=\"name\" href=\"" + escaped(asking(view, "open=" + id)) + "\">" + escaped(entry.file_name) + "</a>";
        else
            body += "<span class=\"name gone\">" + escaped(entry.file_name) + "</span>";
        body += "<div class=\"sub\">" + escaped(entry.url) + "</div><div class=\"sub path\">";
        if (failed)
            body += "<span class=\"sure\">Failed: " + escaped(entry.error) + "</span>";
        else
            body += escaped(download_size_words(entry.bytes)) + " \xC2\xB7 " + escaped(row.when)
                + (row.there ? std::string() : " \xC2\xB7 <span class=\"sure\">the file is no longer there</span>");
        body += "</div></div><div class=\"do\">";
        if (usable) {
            body += "<a href=\"" + escaped(asking(view, "open=" + id)) + "\">Open</a><a href=\"" + escaped(asking(view, "show=" + id))
                + "\">Show in folder</a>";
        }
        if (!entry.url.empty())
            body += "<a href=\"" + escaped(asking(view, "again=" + id)) + "\">Download again</a>";
        body += "<a class=\"danger\" href=\"" + escaped(asking(view, "remove=" + id)) + "\">Remove from list</a></div></div>\n";
    }
    body += "</div>\n</div>\n";

    static constexpr std::string_view more_style = R"(<style>
.name.gone { color: var(--muted) }
.sub.path .sure { font-size: 13px }
.bar { height: 6px; margin-top: 8px; max-width: 420px; border-radius: 3px; background: var(--line); overflow: hidden }
.bar .done { height: 6px; border-radius: 3px; background: var(--accent) }
.bar .done.unknown { background: var(--chosen) }
.bar .done.held { background: var(--faint) }
</style>)";
    return internal_page("Downloads", body, std::string(manager_page_style()) + std::string(more_style));
}

}
