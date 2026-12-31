#include "ui/SitePage.h"

#include "ui/InternalPages.h"
#include "ui/SettingsPage.h"

#include <algorithm>
#include <cstdio>

namespace sashfold::ui {

namespace {

std::string escaped(std::string_view text) { return html_escape(text); }

std::string trimmed(std::string_view text)
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\n' || text.front() == '\r'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\n' || text.back() == '\r'))
        text.remove_suffix(1);
    return std::string(text);
}

std::string lowered(std::string_view text)
{
    std::string out(text);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

std::string counted(std::size_t count, std::string_view one, std::string_view many)
{
    return std::to_string(count) + " " + std::string(count == 1 ? one : many);
}

// The site as the reader is shown it: its host, with the scheme only where
// that is not HTTPS.
std::string site_shown(std::string_view origin)
{
    if (origin.starts_with("https://"))
        return std::string(origin.substr(8));
    return std::string(origin);
}

// An address of the page that asks for something of the site shown.
std::string asking(SiteRequest const& view, std::string const& what)
{
    return "about:site?site=" + encode_query_value(view.site) + "&" + what;
}

std::string link(SiteRequest const& view, std::string const& what, std::string const& label, std::string_view classes = "button")
{
    return "<a class=\"" + std::string(classes) + "\" href=\"" + escaped(asking(view, what)) + "\">" + escaped(label) + "</a>";
}

// A heading, and the card its rows stand in; the card before it is closed.
std::string group(std::string_view name, bool first = false)
{
    return std::string(first ? "" : "</div>\n") + "<h2 class=\"group\">" + escaped(name) + "</h2>\n<div class=\"card\">\n";
}

std::string note(std::string const& words) { return "<div class=\"note\">" + escaped(words) + "</div>\n"; }

// A row: what it is, what is said of it in lines, and what can be done.
std::string item(std::string const& name, std::vector<std::string> const& lines, std::string const& control, bool asked = false)
{
    std::string html = "<div class=\"item" + std::string(asked ? " asked" : "") + "\"><div class=\"what\"><span class=\"name\">" + escaped(name)
        + "</span>";
    for (std::string const& line : lines) {
        if (!line.empty())
            html += "<div class=\"sub wrap\">" + escaped(line) + "</div>";
    }
    return html + "</div><div class=\"do\">" + control + "</div></div>\n";
}

std::string choices(SiteRequest const& view, std::vector<std::pair<std::string, std::string>> const& offered, std::string const& chosen,
    std::string const& what)
{
    std::string html = "<span class=\"seg\">";
    for (auto const& [value, label] : offered) {
        if (value == chosen)
            html += "<b>" + escaped(label) + "</b>";
        else
            html += "<a href=\"" + escaped(asking(view, what + encode_query_value(value))) + "\">" + escaped(label) + "</a>";
    }
    return html + "</span>";
}

std::string connection_rows(SitePageContent::Site const& site, SiteRequest const& view)
{
    std::string html = group("Connection", true);
    std::string words;
    std::vector<std::string> lines;
    if (site.connection == "secure") {
        words = "The connection is secure";
        lines.push_back("What you send to this site and what it sends you is encrypted, and its certificate says it is "
            + site.host + ".");
    } else if (site.connection == "excepted") {
        words = "Not secure: you went on past a certificate warning";
        lines.push_back("The connection is encrypted, but the site's certificate did not check out, so it may not be the real "
            + site.host + ".");
    } else if (site.connection == "plain") {
        words = "Not secure: this site uses plain HTTP";
        lines.push_back("Anyone between you and the site can read and change what is sent. Do not type passwords or card numbers here.");
    } else if (site.connection == "local") {
        words = "A site on this computer or your own network, over plain HTTP";
        lines.push_back("Nothing is encrypted, which is usual for a machine of your own.");
    } else {
        words = "Nothing has been fetched from this site since Sashfold started";
        lines.push_back("What its connection is like is known once a page of it has been opened.");
    }
    if (!site.protocol.empty()) {
        std::string how = site.protocol;
        if (!site.cipher_suite.empty())
            how += ", " + site.cipher_suite;
        if (!site.application_protocol.empty())
            how += ", " + std::string(site.application_protocol == "h2" ? "HTTP/2" : site.application_protocol == "http/1.1" ? "HTTP/1.1" : site.application_protocol);
        lines.push_back(how);
    }
    if (site.https_always)
        lines.push_back("The site has asked to be reached over HTTPS only, and Sashfold holds it to that.");
    html += item(words, lines, {});
    if (site.certificate_excepted) {
        html += item("Certificate exception",
            { site.certificate_kept ? "You chose to go on with this site's certificate, and that choice is kept until you take it back."
                                    : "You chose to go on with this site's certificate. That lasts until Sashfold closes." },
            link(view, "forget-certificate=1", "Take it back", "button danger"));
    }
    if (site.plain_http_allowed) {
        html += item("Plain HTTP allowed",
            { "Your settings ask for HTTPS everywhere, and you chose to go on to this site without. That lasts until Sashfold closes." },
            link(view, "forget-http=1", "Take it back", "button danger"));
    }
    if (!site.chain.empty())
        html += group(site.chain.size() == 1 ? "Certificate" : "Certificates, the site's own first");
    for (SitePageContent::Certificate const& certificate : site.chain) {
        std::vector<std::string> lines_of;
        lines_of.push_back("Issued by " + certificate.issuer);
        lines_of.push_back("Valid from " + certificate.valid_from + " to " + certificate.valid_to
            + (certificate.outdated ? " (not valid today)" : ""));
        if (!certificate.names.empty()) {
            std::string names = "For ";
            for (std::size_t i = 0; i < certificate.names.size() && i < 12; ++i)
                names += (i ? ", " : "") + certificate.names[i];
            if (certificate.names.size() > 12)
                names += " and " + std::to_string(certificate.names.size() - 12) + " more";
            lines_of.push_back(names);
        }
        if (!certificate.key.empty())
            lines_of.push_back("Key: " + certificate.key + (certificate.signature.empty() ? "" : "; signed with " + certificate.signature));
        lines_of.push_back("Subject: " + certificate.subject_whole);
        lines_of.push_back("Issuer: " + certificate.issuer_whole);
        lines_of.push_back("Serial number: " + certificate.serial);
        lines_of.push_back("SHA-256 fingerprint: " + certificate.sha256);
        html += item(certificate.subject, lines_of, {});
    }
    return html;
}

std::string permission_rows(SitePageContent::Site const& site, SiteRequest const& view)
{
    std::string html = group("Permissions");
    for (SitePageContent::Permission const& permission : site.permissions) {
        std::string const what = "permission=" + permission.name + "&to=";
        html += item(permission.title, { permission.answer == "ask" ? permission.unsaid : std::string() },
            choices(view,
                { { "ask", permission.asked ? "Ask" : "As usual" }, { "allow", "Allow" }, { "block", "Block" } },
                permission.answer, what));
    }
    if (site.zoom != 0)
        html += item("Zoom", { "This site is shown at " + std::to_string(site.zoom) + "%." }, link(view, "forget-zoom=1", "Reset", "plain"));
    return html;
}

std::string data_rows(SitePageContent::Site const& site, SiteRequest const& view)
{
    std::string html = group("Cookies and stored data");
    std::uint64_t cookie_bytes = 0;
    for (SitePageContent::Cookie const& cookie : site.cookies)
        cookie_bytes += cookie.bytes;
    bool const anything = !site.cookies.empty() || site.stored_items > 0 || site.databases > 0;
    if (!anything) {
        html += note("This site has set no cookies and stored nothing on this computer.");
    } else {
        bool const asked = view.clear && !view.sure;
        std::string const summary = counted(site.cookies.size(), "cookie", "cookies") + ", "
            + size_words(cookie_bytes + site.stored_bytes + site.database_bytes) + " in all";
        html += item("Everything this site keeps here", { summary, "Deleting it signs you out of the site." },
            asked ? "<span class=\"sure\">Delete its cookies and everything it stored?</span>" + link(view, "clear=1&sure=1", "Delete", "button danger")
                    + "<a class=\"button\" href=\"" + escaped(site_view_address(view)) + "\">Keep</a>"
                  : link(view, "clear=1", "Delete everything\xE2\x80\xA6", "button danger"),
            asked);
    }
    if (site.stored_items > 0)
        html += item("Local storage", { counted(site.stored_items, "item", "items") + ", " + size_words(site.stored_bytes) }, {});
    if (site.databases > 0)
        html += item("Databases",
            { counted(site.databases, "database", "databases") + (site.database_bytes > 0 ? ", " + size_words(site.database_bytes) : std::string()) }, {});
    for (SitePageContent::Cookie const& cookie : site.cookies) {
        std::string about = size_words(cookie.bytes) + "; for " + (cookie.for_subdomains ? cookie.domain + " and the sites under it" : cookie.domain);
        if (cookie.path != "/" && !cookie.path.empty())
            about += ", under " + cookie.path;
        std::string kept = cookie.expires.empty() ? "Kept until Sashfold closes" : "Kept until " + cookie.expires;
        if (cookie.secure)
            kept += "; sent over HTTPS only";
        if (cookie.http_only)
            kept += "; hidden from the page's scripts";
        if (!cookie.container.empty())
            kept += "; in the " + (cookie.container_title.empty() ? cookie.container : cookie.container_title) + " container";
        html += item(cookie.name.empty() ? std::string("(a cookie with no name)") : cookie.name, { about, kept },
            link(view,
                "cookie=" + encode_query_value(cookie.name) + "&domain=" + encode_query_value(cookie.domain) + "&path="
                    + encode_query_value(cookie.path) + "&in=" + encode_query_value(cookie.container),
                "Delete", "danger"));
    }
    return html;
}

std::string list_page(SitePageContent const& content)
{
    SiteRequest const& view = content.view;
    std::string body = "<div class=\"top\"><h1>Sites</h1><form class=\"search\" action=\"about:site\">"
                       "<input name=\"q\" placeholder=\"Search sites\" value=\""
        + escaped(view.search) + "\"><button>Search</button></form></div>\n";
    if (!content.notice.empty())
        body += "<p class=\"notice" + std::string(content.problem ? " problem" : "") + "\">" + escaped(content.notice) + "</p>\n";
    body += "<div class=\"main card\">\n";
    std::string const wanted = lowered(view.search);
    std::size_t shown = 0;
    std::string rows;
    for (SitePageContent::Listed const& site : content.sites) {
        if (!wanted.empty() && lowered(site.origin).find(wanted) == std::string::npos)
            continue;
        ++shown;
        std::string about;
        if (site.cookies > 0)
            about += counted(site.cookies, "cookie", "cookies");
        if (site.bytes > 0)
            about += (about.empty() ? "" : ", ") + size_words(site.bytes) + " kept";
        for (std::string const& said : site.said)
            about += (about.empty() ? "" : "; ") + said;
        rows += "<div class=\"item\"><div class=\"what\"><a class=\"name\" href=\"" + escaped(site_page_address(site.origin)) + "\">"
            + escaped(site_shown(site.origin)) + "</a><div class=\"sub wrap\">" + escaped(about) + "</div></div><div class=\"do\"><a href=\""
            + escaped(site_page_address(site.origin)) + "\">Open</a></div></div>\n";
    }
    body += "<div class=\"head\"><h2>" + std::string(wanted.empty() ? "Every site with something kept" : "\xE2\x80\x9C" + escaped(view.search) + "\xE2\x80\x9D")
        + "</h2><span class=\"tools\"><span class=\"muted\">" + counted(shown, "site", "sites") + "</span>"
        + (wanted.empty() ? std::string() : "<a href=\"about:site\">Clear the search</a>")
        + "<a href=\"about:settings?section=sites\">Settings</a></span></div>\n";
    if (shown == 0)
        body += "<div class=\"empty\"><p>"
            + std::string(wanted.empty() ? "No site has set a cookie, stored anything or been given a permission."
                                         : "No site kept here has those letters in its name.")
            + "</p></div>\n";
    body += rows;
    body += "</div>\n";
    return internal_page("Sites", body, std::string(manager_page_style()) + std::string(settings_page_style()));
}

}

std::string size_words(std::uint64_t bytes)
{
    if (bytes < 1024)
        return std::to_string(bytes) + (bytes == 1 ? " byte" : " bytes");
    char text[32];
    double const kilobytes = static_cast<double>(bytes) / 1024.0;
    if (kilobytes < 1024.0) {
        std::snprintf(text, sizeof text, kilobytes < 10 ? "%.1f KB" : "%.0f KB", kilobytes);
        return text;
    }
    double const megabytes = kilobytes / 1024.0;
    if (megabytes < 1024.0) {
        std::snprintf(text, sizeof text, megabytes < 10 ? "%.1f MB" : "%.0f MB", megabytes);
        return text;
    }
    std::snprintf(text, sizeof text, "%.1f GB", megabytes / 1024.0);
    return text;
}

std::string date_words(std::int64_t unix_seconds)
{
    // The civil date of a count of days (the proleptic Gregorian calendar).
    std::int64_t days = unix_seconds / 86400;
    std::int64_t rest = unix_seconds % 86400;
    if (rest < 0) {
        rest += 86400;
        --days;
    }
    days += 719468;
    std::int64_t const era = (days >= 0 ? days : days - 146096) / 146097;
    std::int64_t const day_of_era = days - era * 146097;
    std::int64_t const year_of_era = (day_of_era - day_of_era / 1460 + day_of_era / 36524 - day_of_era / 146096) / 365;
    std::int64_t const day_of_year = day_of_era - (365 * year_of_era + year_of_era / 4 - year_of_era / 100);
    std::int64_t const month_part = (5 * day_of_year + 2) / 153;
    std::int64_t const day = day_of_year - (153 * month_part + 2) / 5 + 1;
    std::int64_t const month = month_part < 10 ? month_part + 3 : month_part - 9;
    std::int64_t const year = year_of_era + era * 400 + (month <= 2 ? 1 : 0);
    char text[128];
    std::snprintf(text, sizeof text, "%04lld-%02lld-%02lld %02lld:%02lld UTC", static_cast<long long>(year), static_cast<long long>(month),
        static_cast<long long>(day), static_cast<long long>(rest / 3600), static_cast<long long>(rest % 3600 / 60));
    return text;
}

SiteRequest site_request_of(std::optional<std::string> const& url_query)
{
    SiteRequest request;
    if (!url_query)
        return request;
    for (auto const& [name, value] : query_fields(*url_query)) {
        if (name == "site")
            request.site = trimmed(value);
        else if (name == "q")
            request.search = trimmed(value);
        else if (name == "permission")
            request.permission = value;
        else if (name == "to")
            request.to = value;
        else if (name == "cookie")
            request.cookie = value;
        else if (name == "domain")
            request.cookie_domain = value;
        else if (name == "path")
            request.cookie_path = value;
        else if (name == "in")
            request.cookie_container = value;
        else if (name == "clear")
            request.clear = true;
        else if (name == "sure")
            request.sure = true;
        else if (name == "forget-certificate")
            request.forget_certificate = true;
        else if (name == "forget-http")
            request.forget_http = true;
        else if (name == "forget-zoom")
            request.forget_zoom = true;
    }
    // Nothing is asked of no site.
    if (request.site.empty()) {
        SiteRequest list;
        list.search = request.search;
        return list;
    }
    return request;
}

std::string site_page_address(std::string_view origin)
{
    return "about:site?site=" + encode_query_value(origin);
}

std::string site_view_address(SiteRequest const& view)
{
    if (!view.site.empty())
        return site_page_address(view.site);
    return view.search.empty() ? std::string("about:site") : "about:site?q=" + encode_query_value(view.search);
}

std::string site_page(SitePageContent const& content)
{
    if (!content.site)
        return list_page(content);
    SitePageContent::Site const& site = *content.site;
    SiteRequest const& view = content.view;
    std::string body = "<div class=\"top one\"><h1>" + escaped(site_shown(site.origin))
        + "</h1><span><a class=\"button\" href=\"about:site\">All sites</a></span></div>\n";
    if (!content.notice.empty())
        body += "<p class=\"notice" + std::string(content.problem ? " problem" : "") + "\">" + escaped(content.notice) + "</p>\n";
    body += "<div class=\"main\">\n";
    body += connection_rows(site, view);
    body += permission_rows(site, view);
    body += data_rows(site, view);
    if (site.blocked > 0) {
        body += group("Blocking");
        body += item("Requests blocked", { counted(site.blocked, "request", "requests") + " of this site's pages "
                                             + (site.blocked == 1 ? "was" : "were") + " refused by your filter lists since Sashfold started." },
            "<a href=\"about:settings?section=privacy\">Settings</a>");
    }
    body += "</div></div>\n";
    return internal_page(site_shown(site.origin), body, std::string(manager_page_style()) + std::string(settings_page_style()));
}

}
