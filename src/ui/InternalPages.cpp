#include "ui/InternalPages.h"

#include "ui/UpdateCheck.h"

namespace sashfold::ui {

namespace {

// The style every internal page shares — the supported property set only, so it
// renders exactly on today's engine. Content colors are not themed: these
// are pages, not chrome.
constexpr std::string_view page_style = R"(<style>
html { background-color: #f7f7f5 }
body { margin: 0; padding: 48px 56px; color: #1d1f24; font-size: 16px; line-height: 1.5 }
h1 { font-size: 28px; margin: 0 0 16px 0 }
h2 { font-size: 18px; margin: 28px 0 8px 0 }
p { margin: 0 0 12px 0 }
.url { color: #5d6470; font-size: 14px; word-break: break-all }
.box { background-color: #ffffff; border: 1px solid #d9dbe0; padding: 20px 24px; margin: 0 0 20px 0 }
.warn { background-color: #fbeeed; border: 1px solid #e8b4ae; padding: 20px 24px; margin: 0 0 20px 0 }
.muted { color: #5d6470 }
pre { font-size: 13px; line-height: 1.4; white-space: pre-wrap; margin: 0 }
a { color: #1f5fbf }
</style>)";

std::string wrap(std::string_view title, std::string_view body)
{
    std::string page = "<!doctype html><html><head><meta charset=utf-8><title>";
    page += html_escape(title);
    page += "</title>";
    page += page_style;
    page += "</head><body>";
    page += body;
    page += "</body></html>";
    return page;
}

} // namespace

std::vector<std::pair<std::string, std::string>> query_fields(std::string_view query)
{
    auto const hex = [](char c) {
        return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
    };
    auto const decoded = [&hex](std::string_view text) {
        std::string out;
        for (std::size_t i = 0; i < text.size(); ++i) {
            if (text[i] == '+') {
                out += ' ';
            } else if (text[i] == '%' && i + 2 < text.size() && hex(text[i + 1]) >= 0 && hex(text[i + 2]) >= 0) {
                out += static_cast<char>(hex(text[i + 1]) * 16 + hex(text[i + 2]));
                i += 2;
            } else {
                out += text[i];
            }
        }
        return out;
    };
    std::vector<std::pair<std::string, std::string>> fields;
    while (!query.empty()) {
        std::size_t const amp = query.find('&');
        std::string_view const pair = query.substr(0, amp);
        query = amp == std::string_view::npos ? std::string_view() : query.substr(amp + 1);
        if (pair.empty())
            continue;
        std::size_t const equals = pair.find('=');
        fields.emplace_back(decoded(pair.substr(0, equals)),
            equals == std::string_view::npos ? std::string() : decoded(pair.substr(equals + 1)));
    }
    return fields;
}

std::string encode_query_value(std::string_view value)
{
    static constexpr char digits[] = "0123456789ABCDEF";
    std::string out;
    for (char const ch : value) {
        auto const c = static_cast<unsigned char>(ch);
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' || c == '~') {
            out += ch;
        } else {
            out += '%';
            out += digits[c >> 4];
            out += digits[c & 15];
        }
    }
    return out;
}

std::string_view manager_page_style()
{
    // A <style> element, as internal_page asks for one: what is handed over
    // goes into the head as it is.
    static constexpr std::string_view style = R"(<style>
body { padding: 36px 48px; font-family: sans-serif }
.top { display: flex; flex-wrap: wrap; gap: 12px; align-items: center; justify-content: space-between; margin: 0 0 20px 0 }
.top h1 { margin: 0 }
.search { display: flex; gap: 8px }
.search input { width: 320px }
input, select { box-sizing: border-box; padding: 7px 10px; font-size: 15px; border: 1px solid #c9ccd3; border-radius: 6px; background-color: #ffffff; color: #1d1f24 }
button, a.button { display: inline-block; box-sizing: border-box; padding: 7px 14px; font-size: 14px; border: 1px solid #c9ccd3; border-radius: 6px; background-color: #ffffff; color: #1d1f24; text-decoration: none }
button:hover, a.button:hover { background-color: #f0f2f6 }
button.primary, a.button.primary { background-color: #1f5fbf; border-color: #1f5fbf; color: #ffffff }
a.button.danger { border-color: #c4463a; color: #a5342a }
.notice { background-color: #eef6ee; border: 1px solid #b7d8b7; border-radius: 8px; padding: 10px 16px; margin: 0 0 20px 0 }
.panes { display: flex; gap: 24px; align-items: flex-start }
.side { width: 290px; flex: none }
.main { flex: 1; min-width: 0 }
.card { background-color: #ffffff; border: 1px solid #d9dbe0; border-radius: 10px; margin: 0 0 20px 0; overflow: hidden }
.card.pad { padding: 16px }
h3 { font-size: 14px; margin: 0 0 10px 0; color: #1d1f24 }
.places { padding: 8px }
.place { display: flex; align-items: center; gap: 8px; padding: 8px 12px 8px 12px; border-radius: 6px; color: #1d1f24; text-decoration: none; font-size: 15px }
.place:hover { background-color: #f0f2f6 }
.place.here { background-color: #e6eefb; color: #174a99; font-weight: bold }
.place .label { flex: 1; min-width: 0 }
.place .count { color: #5d6470; font-size: 13px; font-weight: normal }
.rule { height: 1px; background-color: #ececf0; margin: 8px 4px 8px 4px }
.choices a, .choices b { display: block; padding: 7px 10px; margin: 0 0 4px 0; border: 1px solid #d9dbe0; border-radius: 6px; font-size: 14px; font-weight: normal; text-decoration: none; color: #1d1f24 }
.choices a:hover { background-color: #f0f2f6 }
.choices b { border-color: #1f5fbf; color: #174a99; background-color: #e6eefb }
.hint { font-size: 13px; color: #5d6470; margin: 10px 0 0 0 }
.head { display: flex; align-items: center; justify-content: space-between; padding: 16px 20px 14px 20px; border-bottom: 1px solid #ececf0 }
.head h2 { flex: 1; min-width: 0; margin: 0; font-size: 19px; white-space: nowrap; overflow: hidden }
.tools { flex: none; white-space: nowrap }
.head .ico { margin: 0 4px 0 0 }
.tools a, .tools .muted { margin: 0 0 0 18px; font-size: 14px }
.crumbs { padding: 10px 20px 0 20px; font-size: 13px; color: #5d6470 }
.ico { flex: none; vertical-align: middle }
.item { display: flex; align-items: center; gap: 12px; padding: 10px 20px 10px 20px; border-bottom: 1px solid #f0f1f4 }
.item:hover { background-color: #f7f8fb }
.item.asked { background-color: #fdf3f2 }
.what { flex: 1; min-width: 0 }
.name { display: block; font-size: 15px; color: #1d1f24; text-decoration: none; white-space: nowrap; overflow: hidden }
a.name:hover { color: #1f5fbf; text-decoration: underline }
.sub { font-size: 13px; color: #5d6470; white-space: nowrap; overflow: hidden }
.sub.path { color: #8a919e }
.do { flex: none }
.do a { margin: 0 0 0 14px; font-size: 13px; color: #5d6470; text-decoration: none }
.do a:hover { color: #1f5fbf; text-decoration: underline }
.do a.danger:hover { color: #a5342a }
.do a.button { color: #1d1f24; font-size: 14px }
.do a.button.danger { color: #a5342a }
.sure { font-size: 13px; color: #a5342a }
.item.editing { display: block; background-color: #f7f8fb }
.fields { display: flex; gap: 12px }
.fields label { flex: 1; min-width: 0; font-size: 13px; color: #5d6470 }
.fields label.long { flex: 2 }
.fields input, .fields select { display: block; width: 100%; margin: 4px 0 0 0 }
.buttons { margin: 12px 0 0 0 }
.buttons a.button { margin: 0 0 0 8px }
.empty { padding: 44px 20px 40px 20px; text-align: center; color: #1d1f24 }
.empty p { margin: 10px 0 0 0 }
.foot { padding: 16px 20px 16px 20px; background-color: #fafbfc }
.line { display: flex; flex-wrap: wrap; gap: 8px; margin: 0 0 10px 0 }
.line input { width: 220px }
.line input.wide { flex: 1 1 180px; min-width: 180px; width: auto }
.section { padding: 18px 20px 6px 20px; border-bottom: 1px solid #ececf0 }
.section .item { padding: 10px 0 10px 0 }
.section .line { margin: 12px 0 12px 0 }
.explain { font-size: 14px; color: #5d6470; margin: 0 0 8px 0 }
.none { font-size: 14px; color: #5d6470; margin: 0 0 12px 0 }
@media (max-width: 960px) {
body { padding: 24px 20px }
.panes { gap: 16px }
.side { width: 230px }
.search input { width: 240px }
}
</style>)";
    return style;
}

std::string internal_page(std::string_view title, std::string_view body, std::string_view more_style)
{
    std::string page = "<!doctype html><html><head><meta charset=utf-8><title>";
    page += html_escape(title);
    page += "</title>";
    page += page_style;
    page += more_style;
    page += "</head><body>";
    page += body;
    page += "</body></html>";
    return page;
}

namespace {

std::string bytes_as_text(std::vector<std::uint8_t> const& bytes)
{
    return std::string(bytes.begin(), bytes.end());
}

} // namespace

std::string html_escape(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (char const c : text) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        default: out += c; break;
        }
    }
    return out;
}

std::string error_page(std::string_view heading, std::string_view detail, std::string_view url)
{
    std::string body = "<h1>" + html_escape(heading) + "</h1>";
    body += "<div class=box><p>" + html_escape(detail) + "</p>";
    body += "<p class=url>" + html_escape(url) + "</p></div>";
    // What failed may not be the site at all: a proxy on the way to it that
    // could not be reached, refused, or wants signing in to (the network
    // says so in these words, net/Connections.cpp). The address is then no
    // help, and the proxy's settings are where to look.
    bool const proxy = detail.find("the proxy at ") != std::string_view::npos || detail.find("the SOCKS proxy at ") != std::string_view::npos
        || detail.find("the proxy script") != std::string_view::npos;
    if (proxy) {
        body += "<p class=muted>The problem is with the proxy, not the address. Check the <a href=\"about:settings?q=proxy\">proxy settings</a>, "
                "or the extension that sets the proxy, then try again with the reload button or F5.</p>";
    } else {
        body += "<p class=muted>Check the address, then try again with the reload button or F5.</p>";
    }
    return wrap(heading, body);
}

std::string certificate_error_page(std::string_view host, std::string_view url, std::string_view reason,
    std::string_view proceed, std::string_view no_proceed)
{
    // The validator's reason, said as what it means for the reader.
    std::string what = "Its certificate did not check out.";
    if (reason.find("not valid for this host") != std::string_view::npos)
        what = "Its certificate is for a different site, not " + std::string(host) + ".";
    else if (reason.find("expired") != std::string_view::npos)
        what = "Its certificate has expired.";
    else if (reason.find("not yet valid") != std::string_view::npos)
        what = "Its certificate is not valid yet, or this computer's clock is wrong.";
    else if (reason.find("trusted anchor") != std::string_view::npos)
        what = "Its certificate was not issued by an authority Sashfold trusts: it may be self-signed, or "
               "the site left out part of its chain.";
    else if (reason.find("revoked") != std::string_view::npos)
        what = "Its certificate has been revoked by the authority that issued it.";
    else if (reason.find("weak") != std::string_view::npos || reason.find("unsupported") != std::string_view::npos)
        what = "Its certificate uses a key or signature too weak to trust.";
    std::string body = "<h1>Your connection is not private</h1>";
    body += "<div class=warn><p>Sashfold could not confirm that this is the real <b>" + html_escape(host)
        + "</b>. " + html_escape(what) + " Someone could be trying to intercept what you send, or the site "
          "is misconfigured.</p>";
    body += "<p>Nothing was sent to the site.</p>";
    body += "<p class=url>" + html_escape(url) + "</p></div>";
    body += "<details><summary>Advanced</summary>";
    if (!reason.empty())
        body += "<p class=muted>The check that failed: " + html_escape(reason) + ".</p>";
    if (!proceed.empty()) {
        body += "<p>If you understand the risk and know this site, you can go on. Sashfold will accept this "
                "certificate from this site until you close the browser, and the address field will say "
                "Not secure.</p>";
        body += "<p><a id=proceed href=\"" + html_escape(proceed) + "\">Proceed to " + html_escape(host) + " (unsafe)</a></p>";
    } else if (!no_proceed.empty()) {
        body += "<p>" + html_escape(no_proceed) + "</p>";
    }
    body += "</details>";
    return wrap("Privacy error", body);
}

std::string private_tab_page(bool in_private)
{
    std::string body = "<h1>Private tab</h1>";
    if (!in_private) {
        body += "<div class=box><p>This tab is not a private one. Ctrl+Shift+N opens a private tab, and so does New private tab in "
                "the main menu.</p></div>";
    }
    body += "<div class=box><p><b>Not kept once the last private tab is closed:</b> the pages you visit in private tabs, their cookies, "
            "what their sites store, and what they cache. None of it is written to your profile, and private tabs share none of it "
            "with your other tabs: you are signed out everywhere when you start.</p>";
    body += "<p><b>Kept:</b> the files you download, and the bookmarks you add.</p></div>";
    body += "<p class=muted>A private tab hides what you do from other people who use this computer. It does not hide it from the "
            "sites you visit, from your internet provider, or from whoever runs the network you are on.</p>";
    return wrap("Private tab", body);
}

std::string https_only_page(std::string_view host, std::string_view http_url, std::string_view reason, std::string_view proceed,
    std::string_view no_proceed)
{
    std::string body = "<h1>This site has no secure connection</h1>";
    body += "<div class=warn><p>You have Sashfold set to use HTTPS everywhere, and <b>" + html_escape(host)
        + "</b> could not be reached that way. Over plain HTTP, anyone between you and the site can read and change "
          "what is sent, passwords and card numbers included.</p>";
    body += "<p>Nothing was sent to the site without encryption.</p>";
    body += "<p class=url>" + html_escape(http_url) + "</p></div>";
    if (!reason.empty())
        body += "<p class=muted>What the secure connection said: " + html_escape(reason) + ".</p>";
    if (!proceed.empty()) {
        body += "<p>If you know this site and do not mind, you can go on. Sashfold will use plain HTTP for this site until "
                "you close the browser, and the address field will say Not secure.</p>";
        body += "<p><a id=proceed href=\"" + html_escape(proceed) + "\">Continue to the HTTP site</a> &nbsp; "
                "<a href=\"about:settings?section=privacy\">Settings</a></p>";
    } else if (!no_proceed.empty()) {
        body += "<p>" + html_escape(no_proceed) + "</p>";
    }
    return wrap("No secure connection", body);
}

std::string about_sashfold_page(std::string_view newer_version, bool update_checks, bool update_waits, bool update_installs)
{
    std::string body = "<h1>Sashfold</h1>";
    body += "<p>Version " + std::string(version_string) + "</p>";
    if (!newer_version.empty() && update_waits) {
        std::string const address = release_page_address(newer_version);
        body += "<div class=box><p><b>Sashfold " + html_escape(newer_version) + " is ready.</b> It has been fetched and checked "
            "against the release key built into this build, and takes this one's place the next time Sashfold starts. <a href=\""
            + html_escape(address) + "\">What changed</a>.</p></div>";
    } else if (!newer_version.empty() && update_installs) {
        std::string const address = release_page_address(newer_version);
        body += "<div class=box><p><b>Sashfold " + html_escape(newer_version) + " is out.</b> It is being fetched; once it has been "
            "checked against the release key built into this build it takes this one's place the next time Sashfold starts. <a href=\""
            + html_escape(address) + "\">What changed</a>.</p></div>";
    } else if (!newer_version.empty()) {
        std::string const address = release_page_address(newer_version);
        body += "<div class=box><p><b>Sashfold " + html_escape(newer_version) + " is out.</b> <a href=\"" + html_escape(address)
            + "\">What changed, and where to get it</a>. Nothing is downloaded or replaced on its own.</p></div>";
    }
    body += "<div class=box><p>A web browser engine written from scratch, every byte, for "
            "Windows, Linux, and macOS. HTML, CSS, layout, text, fonts, images, networking, "
            "TLS on Linux, and the JavaScript engine are all written in this repository; the "
            "operating system's own interfaces and the language runtime are the only things "
            "beneath it.</p>";
    body += "<p>No telemetry. No sponsored tiles. No default-search auction. No account. No cloud "
            "AI. No silent updates.</p></div>";
    body += update_checks
        ? "<p>Once a day Sashfold asks its releases page whether a newer version exists — one request, no "
          "cookies — and says so here and in the menu. Starting it with <code>--no-update-check</code> turns "
          "that off.</p>"
        : "<p>The daily check for a newer version is off.</p>";
    if (update_checks && update_installs)
        body += "<p>This build replaces itself: a newer release is fetched from the releases page, checked against a "
                "key built into Sashfold, and put in place the next time it starts — the menu says so first, and the "
                "program it replaces is kept beside the new one. The same switch turns that off.</p>";
    body += "<h2>Where things stand</h2>";
    body += "<p>Pages load over HTTP and HTTPS through the engine's own fetch pipeline, with a "
            "cookie jar that blocks third-party cookies by default and a session cache. Themes "
            "are data: every color and size of this window comes from "
            "<code>themes/default.json</code>.</p>";
    body += "<h2>Pages</h2>";
    body += "<p><a href=\"about:blank\">about:blank</a> &middot; view-source: in front of any "
            "URL shows its source.</p>";
    body += "<p class=muted><a href=\"https://sashfold.com/\">sashfold.com</a> &middot; "
            "<a href=\"https://github.com/codingncaffeine/Sashfold\">source on GitHub</a></p>";
    return wrap("About Sashfold", body);
}

std::string extension_blocked_page(std::string_view url, std::string_view extension)
{
    std::string body = "<h1>An extension blocked this page</h1>";
    body += "<p class=url>" + html_escape(url) + "</p>";
    body += "<div class=box><p><b>" + html_escape(extension) + "</b> keeps this page from loading.</p></div>";
    body += "<p>You can turn the extension off, or remove it, under <a href=\"about:addons\">Add-ons</a>, and try again.</p>";
    return wrap("An extension blocked this page", body);
}

std::string blocked_page(std::string_view url, std::string_view list, std::string_view rule, bool nefarious)
{
    std::string body = nefarious ? "<h1>Sashfold kept you off this site</h1>" : "<h1>Sashfold blocked this page</h1>";
    body += "<p class=url>" + html_escape(url) + "</p>";
    if (nefarious) {
        body += "<div class=warn><p>A list of phishing and malware sites on this computer names it: <b>"
            + html_escape(list) + "</b>, the line <code>" + html_escape(rule)
            + "</code>. Sashfold consulted no service to decide this; the list is a file of yours, "
              "read here, and nothing about this visit left the machine.</p></div>";
        body += "<p>If the list is wrong, remove the line from the file in the blocklists folder's "
                "<code>nefarious</code> directory and try again. There is no way through from this page.</p>";
    } else {
        body += "<div class=box><p>A filter list on this computer blocks it as a page: <b>" + html_escape(list)
            + "</b>, the rule <code>" + html_escape(rule) + "</code>.</p></div>";
        body += "<p>Filter lists live in the blocklists folder's <code>filters</code> directory; edit or "
                "remove the list and try again.</p>";
    }
    return wrap(nefarious ? "Sashfold kept you off this site" : "Sashfold blocked this page", body);
}

namespace {

std::string hex(Color color)
{
    static constexpr char digits[] = "0123456789abcdef";
    std::string out = "#";
    for (std::uint8_t const value : { color.r, color.g, color.b }) {
        out += digits[value >> 4];
        out += digits[value & 15];
    }
    return out;
}

// A JavaScript string literal that is also safe inside a <script> element.
std::string js_string(std::string_view text)
{
    std::string out = "\"";
    for (unsigned char const c : text) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += static_cast<char>(c);
        } else if (c == '<') {
            out += "\\x3c";
        } else if (c == '>') {
            out += "\\x3e";
        } else if (c == '&') {
            out += "\\x26";
        } else if (c < 0x20) {
            static constexpr char digits[] = "0123456789abcdef";
            out += "\\u00";
            out += digits[c >> 4];
            out += digits[c & 15];
        } else {
            out += static_cast<char>(c);
        }
    }
    out += '"';
    return out;
}

std::string greeting_for(int hour)
{
    if (hour < 5)
        return "Good night";
    if (hour < 12)
        return "Good morning";
    if (hour < 18)
        return "Good afternoon";
    if (hour < 22)
        return "Good evening";
    return "Good night";
}

std::string two_digits(int value)
{
    return (value < 10 ? "0" : "") + std::to_string(value);
}

} // namespace

std::string new_tab_page(NewTabPage const& page)
{
    bool const digital = page.clock == NewTabPage::Clock::Digital;
    bool const analog = page.clock == NewTabPage::Clock::Analog;
    std::string html = "<!doctype html><html><head><meta charset=utf-8><title>New Tab</title><style>\n";
    html += "html, body { margin: 0; height: 100% }\n";
    // (Under a picture that covers the page there is the color alone: a
    // gradient nobody sees would be painted again for every frame of a
    // picture that moves.)
    html += "body { background-color: " + hex(page.background) + "; "
        + (page.pictures.empty() ? "background-image: linear-gradient(160deg, " + hex(page.background) + ", " + hex(page.background_end) + "); "
                                 : std::string())
        + "color: " + hex(page.text) + "; font-family: sans-serif; overflow: hidden }\n";
    html += ".bg { position: absolute; left: 0; top: 0; right: 0; bottom: 0; background-size: cover; "
            "background-position: center; background-repeat: no-repeat }\n";
    html += "#b1 { opacity: 0 }\n";
    if (page.video)
        html += "video.bg { width: 100%; height: 100%; object-fit: cover }\n";
    html += ".scrim { position: absolute; left: 0; top: 0; right: 0; bottom: 0; background-color: rgba(0, 0, 0, 0.25) }\n";
    html += ".center { position: absolute; left: 0; top: 0; right: 0; bottom: 0; display: flex; flex-direction: column; "
            "align-items: center; justify-content: center; text-align: center }\n";
    html += ".clock { font-size: 96px; font-weight: bold; letter-spacing: 2px; line-height: 1 }\n";
    html += ".greeting { font-size: 28px; margin-top: 18px }\n";
    html += ".date { font-size: 16px; color: " + hex(page.text_muted) + "; margin-top: 8px }\n";
    if (page.over_wallpaper)
        html += ".center { text-shadow: 0 1px 6px rgba(0, 0, 0, 0.6) }\n";
    if (!page.zone_clocks.empty()) {
        html += ".zones { display: flex; justify-content: center; margin-top: 26px }\n";
        html += ".zone { margin: 0 18px }\n";
        html += ".zone .zt { font-size: 28px; font-weight: bold; line-height: 1.2 }\n";
        html += ".zone .zn { font-size: 14px; margin-top: 2px }\n";
        html += ".zone .zd { font-size: 12px; color: " + hex(page.text_muted) + "; min-height: 15px }\n";
    }
    if (analog) {
        // A face with a mark for each hour and two hands, each turned about
        // the middle of the face. (The face is 220 px across with a border
        // of 4: what is inside it is 212, and its middle 106 from the top.)
        html += ".face { position: relative; width: 220px; height: 220px; box-sizing: border-box; border: 4px solid " + hex(page.text)
            + "; border-radius: 50% }\n";
        html += ".mark { position: absolute; left: 50%; top: 0; width: 0; height: 106px; transform-origin: 0 100% }\n";
        html += ".mark i { position: absolute; left: -1px; top: 7px; width: 2px; height: 8px; background-color: " + hex(page.text_muted) + " }\n";
        html += ".mark.quarter i { left: -2px; width: 4px; height: 14px; background-color: " + hex(page.text) + " }\n";
        html += ".hand { position: absolute; left: 50%; bottom: 50%; transform-origin: 50% 100%; border-radius: 3px; background-color: "
            + hex(page.text) + " }\n";
        html += "#hh { width: 6px; height: 56px; margin-left: -3px }\n";
        html += "#mh { width: 4px; height: 84px; margin-left: -2px }\n";
        html += ".pin { position: absolute; left: 50%; top: 50%; width: 12px; height: 12px; margin: -6px 0 0 -6px; border-radius: 50%; "
                "background-color: " + hex(page.text) + " }\n";
        html += ".face + .greeting { margin-top: 22px }\n";
    }
    // The cog, and the panel it opens: over whatever the page shows.
    html += ".cog { position: absolute; right: 16px; top: 14px; width: 28px; height: 28px; color: " + hex(page.text) + "; opacity: 0.6 }\n";
    html += ".cog:hover, .cog.open { opacity: 1 }\n";
    html += ".cog svg { display: block }\n";
    if (page.customizing) {
        // (In a short window the panel's rows scroll between its title and
        // its Done button, which stay where they are.)
        html += ".panel { position: absolute; right: 16px; top: 52px; width: 304px; box-sizing: border-box; padding: 14px 0 14px 0; "
                "border-radius: 10px; background-color: rgba(22, 24, 30, 0.9); color: #f2f3f5; font-size: 14px; text-align: left; "
                "max-height: calc(100% - 68px); display: flex; flex-direction: column }\n";
        html += ".panel h2 { margin: 0 16px 4px 16px; font-size: 15px; flex: none }\n";
        html += ".panel .rows { flex: 1 1 auto; min-height: 0; overflow-y: auto; padding: 0 16px 2px 16px }\n";
        html += ".panel .foot { flex: none; padding: 0 16px }\n";
        html += ".panel h3 { margin: 14px 0 2px 0; font-size: 12px; font-weight: normal; color: #a9afbb; letter-spacing: 1px }\n";
        html += ".panel .row { display: flex; align-items: center; justify-content: space-between; margin-top: 8px }\n";
        html += ".panel .seg a, .panel .seg b { display: inline-block; margin-left: 4px; padding: 4px 9px; border: 1px solid #5b6270; "
                "border-radius: 6px; color: #f2f3f5; font-weight: normal; text-decoration: none }\n";
        html += ".panel .seg b { background-color: #f2f3f5; border-color: #f2f3f5; color: #16181e }\n";
        html += ".panel .seg a:hover { border-color: #f2f3f5 }\n";
        html += ".panel .note { margin: 8px 0 0 0; color: #ffb4a8 }\n";
        html += ".panel .kinds { display: flex; flex-wrap: wrap; margin: 6px 0 0 -4px }\n";
        html += ".panel .kinds a, .panel .kinds b { margin-top: 4px }\n";
        html += ".panel .thumbs { display: flex; flex-wrap: wrap; margin: 6px 0 0 -6px }\n";
        html += ".panel .thumbs a { display: block; width: 44px; height: 25px; margin: 6px 0 0 6px; border: 2px solid transparent; "
                "border-radius: 5px; background-color: #3a3f4b; background-size: cover; background-position: center }\n";
        html += ".panel .thumbs a:hover { border-color: #a9afbb }\n";
        html += ".panel .thumbs a.on { border-color: #f2f3f5 }\n";
        html += ".panel .path { margin: 8px 0 0 0; color: #a9afbb; font-size: 12px; overflow-wrap: anywhere }\n";
        html += ".panel .hint { margin: 8px 0 0 0; color: #a9afbb; font-size: 12px }\n";
        html += ".panel .pick { display: inline-block; margin-top: 8px; padding: 4px 9px; border: 1px solid #5b6270; border-radius: 6px; "
                "color: #f2f3f5; text-decoration: none }\n";
        html += ".panel .pick:hover { border-color: #f2f3f5 }\n";
        html += ".panel .row small { color: #a9afbb; font-size: 12px; margin-left: 6px }\n";
        html += ".panel .row .plain { color: #a9afbb }\n";
        html += ".panel .row .plain:hover { color: #f2f3f5 }\n";
        html += ".panel form { display: flex; flex-wrap: wrap; margin: 8px 0 0 -6px }\n";
        html += ".panel form input { flex: 1 1 100px; min-width: 0; margin: 4px 0 0 6px; padding: 4px 7px; border: 1px solid #5b6270; "
                "border-radius: 6px; background-color: #16181e; color: #f2f3f5; font-size: 13px }\n";
        html += ".panel form button { margin: 4px 0 0 6px; padding: 4px 12px; border: 1px solid #f2f3f5; border-radius: 6px; "
                "background-color: #f2f3f5; color: #16181e; font-size: 13px }\n";
        html += ".panel .done { display: inline-block; margin-top: 16px; padding: 5px 14px; border-radius: 6px; background-color: #f2f3f5; "
                "color: #16181e; text-decoration: none }\n";
    }
    html += "</style></head><body data-hour=\"" + std::to_string(page.hour) + "\" data-minute=\""
        + std::to_string(page.minute) + "\" data-next-minute-ms=\"" + std::to_string(page.next_minute_ms) + "\">";
    if (page.video && !page.pictures.empty()) {
        // (The words' scrim over it, as over a picture.)
        html += "<video class=bg id=film autoplay muted loop src=\"" + html_escape(page.pictures.front()) + "\"></video><div class=scrim></div>";
    } else if (!page.pictures.empty()) {
        // Two picture layers — the next one fades in over the one showing —
        // and a scrim so the words read over any picture.
        html += "<div class=bg id=b0 style=\"background-image: url(&quot;" + html_escape(page.pictures.front())
            + "&quot;)\"></div><div class=bg id=b1></div><div class=scrim></div>";
    }
    // The time as the page opens: in figures, counting twenty-four hours or
    // twelve with AM and PM, or as a face whose hands stand at it.
    int const hour12 = page.hour % 12 == 0 ? 12 : page.hour % 12;
    std::string const figures = page.twelve_hour
        ? std::to_string(hour12) + ":" + two_digits(page.minute) + (page.hour < 12 ? " AM" : " PM")
        : two_digits(page.hour) + ":" + two_digits(page.minute);
    html += "<div class=center>";
    if (digital) {
        html += "<div class=clock id=clock>" + figures + "</div>";
    } else if (analog) {
        html += "<div class=face role=img aria-label=\"" + figures + "\">";
        for (int mark = 0; mark < 12; ++mark) {
            html += "<div class=\"mark" + std::string(mark % 3 == 0 ? " quarter" : "") + "\" style=\"transform: rotate("
                + std::to_string(mark * 30) + "deg)\"><i></i></div>";
        }
        // (An hour is thirty degrees, and a minute moves the hour hand half of one.)
        int const hour_tenths = (page.hour % 12) * 300 + page.minute * 5;
        html += "<div class=hand id=hh style=\"transform: rotate(" + std::to_string(hour_tenths / 10) + "." + std::to_string(hour_tenths % 10)
            + "deg)\"></div><div class=hand id=mh style=\"transform: rotate(" + std::to_string(page.minute * 6)
            + "deg)\"></div><div class=pin></div></div>";
    }
    if (page.greeting)
        html += "<div class=greeting id=greeting>" + greeting_for(page.hour) + "</div>";
    if (!page.date.empty())
        html += "<div class=date>" + html_escape(page.date) + "</div>";
    if (!page.zone_clocks.empty()) {
        // The clocks for other places: the time there, what the reader
        // calls the place, and the day where it is not the reader's own.
        auto const figures_of = [&page](int hour, int minute) {
            int const of_twelve = hour % 12 == 0 ? 12 : hour % 12;
            return page.twelve_hour ? std::to_string(of_twelve) + ":" + two_digits(minute) + (hour < 12 ? " AM" : " PM")
                                    : two_digits(hour) + ":" + two_digits(minute);
        };
        html += "<div class=zones>";
        for (NewTabPage::ZoneClock const& clock : page.zone_clocks) {
            html += "<div class=zone><div class=zt data-minutes=\"" + std::to_string(clock.hour * 60 + clock.minute) + "\" data-day=\""
                + std::to_string(clock.day_offset) + "\">" + figures_of(clock.hour, clock.minute) + "</div><div class=zn>"
                + html_escape(clock.label) + "</div><div class=zd>"
                + std::string(clock.day_offset < 0 ? "Yesterday" : clock.day_offset > 0 ? "Tomorrow" : "") + "</div></div>";
        }
        html += "</div>";
    }
    html += "</div>";
    // The cog: it opens the panel, and closes it when it is open.
    html += "<a class=\"cog" + std::string(page.customizing ? " open" : "") + "\" href=\""
        + std::string(page.customizing ? "about:newtab" : "about:newtab?customize=1")
        + "\" aria-label=\"Customize this page\" title=\"Customize this page\">"
          // (A ring with eight teeth: the teeth are short thick strokes
          // outward from the ring, four upright and four on the slant.)
          "<svg width=\"28\" height=\"28\" viewBox=\"0 0 28 28\" fill=\"none\" stroke=\"currentColor\">"
          "<circle cx=\"14\" cy=\"14\" r=\"6\" stroke-width=\"3.2\"/>"
          "<path stroke-width=\"4.2\" d=\"M14 2.6v4M14 21.4v4M2.6 14h4M21.4 14h4M5.94 5.94l2.83 2.83M19.23 19.23l2.83 2.83M5.94 22.06l2.83-2.83M19.23 8.77l2.83-2.83\"/>"
          "</svg></a>";
    if (page.customizing) {
        // Each choice is an address of the page's own, which the shell
        // honors from this page alone and answers with the page as it then is.
        auto const choice = [](std::string_view key, std::string_view value, std::string_view label, bool chosen) {
            if (chosen)
                return "<b>" + std::string(label) + "</b>";
            return "<a href=\"about:newtab?customize=1&amp;set=" + std::string(key) + "&amp;to=" + std::string(value) + "\">" + std::string(label)
                + "</a>";
        };
        auto const on_off = [&choice](std::string_view key, bool on) {
            return "<span class=seg>" + choice(key, "on", "On", on) + choice(key, "off", "Off", !on) + "</span>";
        };
        html += "<div class=panel role=dialog aria-label=\"Customize this page\"><h2>Customize this page</h2><div class=rows id=rows>";
        if (!page.notice.empty())
            html += "<p class=note>" + html_escape(page.notice) + "</p>";
        html += "<h3>CLOCK</h3>";
        html += "<div class=row><span>Style</span><span class=seg>" + choice("new-tab-clock", "digital", "Digital", digital)
            + choice("new-tab-clock", "analog", "Analog", analog) + choice("new-tab-clock", "none", "None", !digital && !analog) + "</span></div>";
        if (digital)
            html += "<div class=row><span>12-hour time</span>" + on_off("new-tab-clock-12h", page.twelve_hour) + "</div>";
        html += "<div class=row><span>Greeting</span>" + on_off("new-tab-greeting", page.greeting) + "</div>";
        html += "<h3>DATE</h3>";
        html += "<div class=row><span>Day of the week</span>" + on_off("new-tab-day", page.day) + "</div>";
        html += "<div class=row><span>Month and day</span>" + on_off("new-tab-date", page.month_and_day) + "</div>";
        html += "<div class=row><span>Year</span>" + on_off("new-tab-year", page.year) + "</div>";
        // The wallpaper: which kind, and under it what that kind has to
        // choose from.
        using Wallpaper = NewTabPage::Wallpaper;
        html += "<h3>WALLPAPER</h3>";
        html += "<div class=\"seg kinds\">" + choice("new-tab-wallpaper", "default", "Default", page.wallpaper == Wallpaper::Default)
            + choice("new-tab-wallpaper", "sashfold", "Sashfold\xE2\x80\x99s", page.wallpaper == Wallpaper::Sashfold)
            + choice("new-tab-wallpaper", "picture", "My picture", page.wallpaper == Wallpaper::Picture)
            + choice("new-tab-wallpaper", "folder", "My folder", page.wallpaper == Wallpaper::Folder)
            + choice("new-tab-wallpaper", "none", "None", page.wallpaper == Wallpaper::None) + "</div>";
        if (!page.wallpaper_note.empty())
            html += "<p class=note>" + html_escape(page.wallpaper_note) + "</p>";
        if (page.wallpaper == Wallpaper::Sashfold) {
            if (page.sashfold_wallpapers.empty()) {
                html += "<p class=hint>Sashfold\xE2\x80\x99s wallpapers are not installed here.</p>";
            } else {
                bool const shuffled = page.sashfold_choice == "shuffle";
                html += "<div class=row><span>Shuffle</span><span class=seg>"
                    + choice("new-tab-wallpaper-sashfold", "shuffle", "On", shuffled);
                // (Off keeps the one this tab shows.)
                std::string showing = page.sashfold_wallpapers.front().name;
                for (NewTabPage::Own const& own : page.sashfold_wallpapers) {
                    if (!page.pictures.empty() && own.url == page.pictures.front())
                        showing = own.name;
                }
                html += choice("new-tab-wallpaper-sashfold", showing, "Off", !shuffled) + "</span></div>";
                html += std::string("<p class=hint>") + (shuffled ? "Every new tab shows a different one. Pick one to keep it."
                                                                   : "Every new tab shows the one picked.") + "</p><div class=thumbs>";
                int number = 0;
                for (NewTabPage::Own const& own : page.sashfold_wallpapers) {
                    ++number;
                    html += "<a" + std::string(!shuffled && own.name == page.sashfold_choice ? " class=on" : "")
                        + " href=\"about:newtab?customize=1&amp;set=new-tab-wallpaper-sashfold&amp;to=" + html_escape(own.name)
                        + "\" style=\"background-image: url(&quot;" + html_escape(own.url) + "&quot;)\" aria-label=\"Wallpaper "
                        + std::to_string(number) + "\" title=\"Wallpaper " + std::to_string(number) + "\"></a>";
                }
                html += "</div>";
            }
        } else if (page.wallpaper == Wallpaper::Picture) {
            if (!page.wallpaper_picture.empty())
                html += "<p class=path>" + html_escape(page.wallpaper_picture) + "</p>";
            html += "<a class=pick href=\"about:newtab?customize=1&amp;choose=picture\">Choose a picture or video\xE2\x80\xA6</a>";
            html += "<p class=hint>GIFs and other pictures that move play, and so do MP4 and WebM videos, without their sound.</p>";
        } else if (page.wallpaper == Wallpaper::Folder) {
            if (!page.wallpaper_folder.empty())
                html += "<p class=path>" + html_escape(page.wallpaper_folder) + "</p>";
            html += "<a class=pick href=\"about:newtab?customize=1&amp;choose=folder\">Choose a folder\xE2\x80\xA6</a>";
            html += "<p class=hint>Every new tab shows one of its pictures or videos, taken at random. GIFs and videos play, without sound.</p>";
        } else if (page.wallpaper == Wallpaper::Default) {
            html += "<p class=hint>Your theme\xE2\x80\x99s pictures when it has some, and one of Sashfold\xE2\x80\x99s when it has none.</p>";
        }
        // The clocks for other places: each with the way to take it away,
        // and a form that adds one by a city's or a zone's name.
        html += "<h3>WORLD CLOCKS</h3>";
        for (std::size_t index = 0; index < page.zone_clocks.size(); ++index) {
            NewTabPage::ZoneClock const& clock = page.zone_clocks[index];
            html += "<div class=row><span>" + html_escape(clock.label) + "<small>" + html_escape(clock.zone) + "</small></span>"
                "<a class=plain href=\"about:newtab?customize=1&amp;clock-remove=" + std::to_string(index + 1) + "\" aria-label=\"Remove the clock for "
                + html_escape(clock.label) + "\">Remove</a></div>";
        }
        if (page.zone_clocks_full) {
            html += "<p class=hint>Four clocks at most. Remove one to add another.</p>";
        } else {
            html += "<form action=\"about:newtab\"><input type=hidden name=customize value=1><input type=hidden name=panel-at value=0>"
                    "<input name=clock-add aria-label=\"A city or a time zone\" placeholder=\"City or time zone\">"
                    "<input name=clock-name aria-label=\"What to call it (optional)\" placeholder=\"Name (optional)\">"
                    "<button>Add</button></form>";
        }
        html += "</div><div class=foot><a class=done href=\"about:newtab\">Done</a></div></div>";
    }
    // The page keeps its own time from the minute it opened, on the page's
    // timers: no Date, so the replay's virtual clock drives it too.
    html += "<script>(function () {\n"
            "var body = document.body, hour = Number(body.getAttribute('data-hour')), minute = Number(body.getAttribute('data-minute'));\n"
            "var clock = document.getElementById('clock'), greeting = document.getElementById('greeting');\n"
            "var hourHand = document.getElementById('hh'), minuteHand = document.getElementById('mh');\n"
            "var twelve = "
        + std::string(page.twelve_hour ? "true" : "false")
        + ";\n"
          "function pad(n) { return (n < 10 ? '0' : '') + n; }\n"
          "function greet(h) { return h < 5 ? 'Good night' : h < 12 ? 'Good morning' : h < 18 ? 'Good afternoon' : h < 22 ? 'Good evening' : 'Good night'; }\n"
          "function figures() { return twelve ? (hour % 12 === 0 ? 12 : hour % 12) + ':' + pad(minute) + (hour < 12 ? ' AM' : ' PM') : pad(hour) + ':' + pad(minute); }\n"
          "var zones = document.querySelectorAll('.zt');\n"
          "function zoneFigures(m) { var h = Math.floor(m / 60), n = m % 60; return twelve ? (h % 12 === 0 ? 12 : h % 12) + ':' + pad(n) + (h < 12 ? ' AM' : ' PM') : pad(h) + ':' + pad(n); }\n"
          // Each other place's clock a minute on with the page's own; its
          // day moves when midnight passes there, or here.
          "function tickZones(midnightHere) { for (var i = 0; i < zones.length; i += 1) { var z = zones[i], m = Number(z.getAttribute('data-minutes')) + 1, "
          "d = Number(z.getAttribute('data-day')) - (midnightHere ? 1 : 0);\n"
          "    if (m === 1440) { m = 0; d += 1; } z.setAttribute('data-minutes', m); z.setAttribute('data-day', d); z.textContent = zoneFigures(m);\n"
          "    z.parentNode.querySelector('.zd').textContent = d < 0 ? 'Yesterday' : d > 0 ? 'Tomorrow' : ''; } }\n"
          "function show() { if (clock) clock.textContent = figures(); if (greeting) greeting.textContent = greet(hour);\n"
          "  if (hourHand) { hourHand.setAttribute('style', 'transform: rotate(' + ((hour % 12) * 30 + minute / 2) + 'deg)'); "
          "minuteHand.setAttribute('style', 'transform: rotate(' + (minute * 6) + 'deg)'); } }\n"
          "function tick() { minute += 1; if (minute === 60) { minute = 0; hour = (hour + 1) % 24; } tickZones(hour === 0 && minute === 0); show(); "
          "setTimeout(tick, 60000); }\n"
          "setTimeout(tick, Number(body.getAttribute('data-next-minute-ms')));\n";
    if (page.video) {
        // Out of sight — another tab in front, the window put away — it
        // stands still, and goes on from there when it is seen again.
        html += "var film = document.getElementById('film');\n"
                "function watch() { if (document.hidden) film.pause(); else film.play().catch(function () {}); }\n"
                "if (film) { document.addEventListener('visibilitychange', watch); if (document.hidden) film.pause(); }\n";
    }
    if (page.pictures.size() > 1 && page.rotate_ms > 0) {
        html += "var pictures = [";
        for (std::size_t i = 0; i < page.pictures.size(); ++i)
            html += (i == 0 ? "" : ", ") + js_string(page.pictures[i]);
        html += "], next = 1, under = document.getElementById('b0'), over = document.getElementById('b1');\n"
                "function css(url, opacity) { return 'background-image: url(\"' + url + '\"); opacity: ' + opacity; }\n"
                // Twenty-five steps of forty milliseconds: a second's crossfade
                // on the top layer, then the bottom layer takes the picture
                // over and the top one clears for the next.
                "function rotate() { var url = pictures[next]; next = (next + 1) % pictures.length; var step = 0;\n"
                "  function fade() { step += 1; over.setAttribute('style', css(url, step / 25));\n"
                "    if (step < 25) { setTimeout(fade, 40); } else { under.setAttribute('style', css(url, 1)); "
                "over.setAttribute('style', css(url, 0)); setTimeout(rotate, "
            + std::to_string(page.rotate_ms) + "); } }\n"
                                               "  setTimeout(fade, 40); }\n"
                                               "setTimeout(rotate, "
            + std::to_string(page.rotate_ms) + ");\n";
    }
    if (page.customizing) {
        // The panel stays where the reader had scrolled it: a choice made
        // in it says how far down its rows were, and the page it makes
        // opens there.
        html += "var rows = document.getElementById('rows'), panel = rows ? rows.parentNode : null;\n"
                "if (rows) { rows.scrollTop = "
            + std::to_string(std::max(0, page.panel_scroll))
            + ";\n"
              "  panel.addEventListener('click', function (event) { var a = event.target; while (a && a.nodeName !== 'A') a = a.parentNode;\n"
              "    var to = a ? a.getAttribute('href') : null; if (to && to.indexOf('customize=1') > 0 && to.indexOf('panel-at=') < 0) "
              "a.setAttribute('href', to + '&panel-at=' + Math.round(rows.scrollTop)); }, true);\n"
              "  var form = panel.querySelector('form'); if (form) form.addEventListener('submit', function () { "
              "var at = form.querySelector('[name=panel-at]'); if (at) at.value = Math.round(rows.scrollTop); }); }\n";
    }
    html += "})();</script></body></html>";
    return html;
}

std::string source_page(std::string_view url, std::vector<std::uint8_t> const& bytes)
{
    std::string body = "<p class=url>view-source: " + html_escape(url) + "</p>";
    body += "<div class=box><pre>" + html_escape(bytes_as_text(bytes)) + "</pre></div>";
    return wrap("view-source:" + std::string(url), body);
}

std::string text_page(std::string_view title, std::vector<std::uint8_t> const& bytes)
{
    return wrap(title, "<pre>" + html_escape(bytes_as_text(bytes)) + "</pre>");
}

std::string image_document_page(std::string_view url, std::string_view title)
{
    return "<!doctype html><html><head><meta charset=utf-8><meta name=viewport content=\"width=device-width, minimum-scale=0.1\">"
           "<title>"
        + html_escape(title)
        + "</title><style>html{height:100%}body{margin:0;height:100%;background:#0e0e0e;display:flex;"
          "align-items:center;justify-content:center}"
          "img{display:block;max-width:100%;max-height:100%;background:hsl(0,0%,90%);user-select:none}</style>"
          "</head><body><img src=\""
        + html_escape(url) + "\" alt=\"" + html_escape(url) + "\"></body></html>";
}

std::string media_document_page(std::string_view url, std::string_view title)
{
    return "<!doctype html><html><head><meta charset=utf-8><meta name=viewport content=\"width=device-width\">"
           "<title>"
        + html_escape(title)
        + "</title><style>html{height:100%}body{margin:0;height:100%;background:#000;display:flex;"
          "align-items:center;justify-content:center}video{max-width:100%;max-height:100%}</style>"
          "</head><body><video controls autoplay name=media src=\""
        + html_escape(url) + "\"></video></body></html>";
}

std::string unsupported_content_page(std::string_view url, std::string_view content_type,
    std::size_t byte_count)
{
    std::string body = "<h1>Sashfold can't show this</h1>";
    body += "<div class=box><p>The server sent <b>" + html_escape(content_type) + "</b> ("
        + std::to_string(byte_count) + " bytes). This version renders HTML and plain text, and "
          "there is no downloads folder to save anything else to, so nothing was written to "
          "disk.</p>";
    body += "<p class=url>" + html_escape(url) + "</p></div>";
    return wrap("Unsupported content", body);
}

std::string download_page(std::string_view file_name, std::string_view path,
    std::size_t byte_count, std::string_view content_type, bool marked)
{
    std::string body = "<h1>Downloaded</h1>";
    body += "<div class=box><p><b>" + html_escape(file_name) + "</b>, " + std::to_string(byte_count)
        + " bytes of " + html_escape(content_type) + "</p>";
    body += "<p class=url>" + html_escape(path) + "</p>";
    if (marked)
        body += "<p class=muted>Marked as downloaded from the Internet, so the system treats it "
                "with the usual caution.</p>";
    body += "</div><p class=muted>Sashfold never opens what it downloads. Open it yourself, "
            "from the folder, when you mean to.</p>";
    return wrap("Downloaded " + std::string(file_name), body);
}

}
