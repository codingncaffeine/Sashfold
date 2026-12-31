#include "ui/InternalPages.h"

#include "core/Unicode.h"
#include "html/DocumentBase.h"

#include "ui/UpdateCheck.h"

namespace sashfold::ui {

namespace {

// The style every internal page shares — the supported property set only, so it
// renders exactly on today's engine. The colors have names, each with a value for light
// pages and one for dark, by the choice the reader made for every page.
constexpr std::string_view page_style = R"(<style>
:root {
color-scheme: light dark;
--page: #f5f6f8; --card: #ffffff; --line: #e4e7ec; --control-line: #c8cdd6; --hover: #eef1f5;
--text: #1b1e24; --muted: #5c6573; --faint: #858d9a;
--accent: #2360d1; --accent-hover: #1b4fb0; --on-accent: #ffffff; --chosen: #e4ecfb; --chosen-text: #1c4ea8;
--good: #20683a; --good-soft: #e9f5ec; --good-line: #b9dcc3; --bad: #b3352b; --bad-soft: #fcefed; --bad-line: #ecbdb7;
--off: #aab1bd; --knob: #ffffff;
}
@media (prefers-color-scheme: dark) {
:root {
--page: #17191e; --card: #20232a; --line: #2f333c; --control-line: #484e5a; --hover: #2a2e37;
--text: #e8eaef; --muted: #a2a9b6; --faint: #7d8592;
--accent: #7eaaf8; --accent-hover: #9bbdfa; --on-accent: #10141c; --chosen: #283650; --chosen-text: #a9c6fb;
--good: #8fd6a4; --good-soft: #1f3026; --good-line: #33553f; --bad: #f29a91; --bad-soft: #38221f; --bad-line: #6b3a35;
--off: #5b6270; --knob: #ffffff;
}
}
html { background-color: var(--page) }
body { margin: 0; padding: 48px 56px; color: var(--text); font-size: 16px; line-height: 1.5 }
h1 { font-size: 28px; margin: 0 0 16px 0 }
h2 { font-size: 18px; margin: 28px 0 8px 0 }
p { margin: 0 0 12px 0 }
.url { color: var(--muted); font-size: 14px; word-break: break-all }
.box { background-color: var(--card); border: 1px solid var(--line); padding: 20px 24px; margin: 0 0 20px 0; border-radius: 12px }
.warn { background-color: var(--bad-soft); border: 1px solid var(--bad-line); padding: 20px 24px; margin: 0 0 20px 0; border-radius: 12px }
.muted { color: var(--muted) }
pre { font-size: 13px; line-height: 1.4; white-space: pre-wrap; margin: 0 }
a { color: var(--accent) }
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
body { max-width: 1080px; margin: 0 auto; padding: 32px 40px 48px 40px; font-family: sans-serif; font-size: 15px }
.top { display: flex; gap: 32px; align-items: center; margin: 0 0 24px 0 }
.top h1 { flex: none; width: 220px; box-sizing: border-box; padding: 0 0 0 12px; margin: 0; font-size: 24px; line-height: 36px; font-weight: 600 }
.search { flex: 1; min-width: 0; display: flex; gap: 8px; margin: 0 }
.search input { flex: 1; min-width: 0; padding: 8px 14px }
input, select { box-sizing: border-box; padding: 7px 10px; font-size: 14px; border: 1px solid var(--control-line); border-radius: 8px; background-color: var(--card); color: var(--text) }
input:focus, select:focus { border-color: var(--accent); outline: 1px solid var(--accent) }
button, a.button { flex: none; display: inline-block; white-space: nowrap; box-sizing: border-box; padding: 7px 14px; font-size: 14px; line-height: 20px; border: 1px solid var(--control-line); border-radius: 8px; background-color: var(--card); color: var(--text); text-decoration: none; font-family: sans-serif }
button:hover, a.button:hover { background-color: var(--hover) }
button.primary, a.button.primary { background-color: var(--accent); border-color: var(--accent); color: var(--on-accent) }
button.primary:hover, a.button.primary:hover { background-color: var(--accent-hover); border-color: var(--accent-hover) }
a.button.danger { color: var(--bad) }
a.button.danger:hover { background-color: var(--bad-soft); border-color: var(--bad-line) }
.notice { background-color: var(--good-soft); border: 1px solid var(--good-line); border-radius: 10px; padding: 10px 16px; margin: 0 0 20px 0; font-size: 14px }
.panes { display: flex; gap: 32px; align-items: flex-start }
.side { width: 220px; flex: none }
.main { flex: 1; min-width: 0 }
.card { background-color: var(--card); border: 1px solid var(--line); border-radius: 12px; margin: 0 0 24px 0; overflow: hidden }
.card.pad { padding: 16px 20px }
.side .card { background-color: transparent; border: 0; border-radius: 0; overflow: visible }
.side .card.pad { padding: 16px 12px 0 12px; border-top: 1px solid var(--line) }
h3 { font-size: 13px; line-height: 18px; margin: 0 0 8px 0; color: var(--text); font-weight: 600 }
.places { padding: 0 }
.place { display: flex; align-items: center; gap: 10px; min-height: 20px; padding: 8px 12px; margin: 0 0 2px 0; border-radius: 8px; color: var(--text); text-decoration: none; font-size: 14px; line-height: 20px }
.place .ico { color: var(--muted) }
.place:hover { background-color: var(--hover) }
.place.here { background-color: var(--chosen); color: var(--chosen-text); font-weight: 600 }
.place.here .ico { color: var(--chosen-text) }
.place .label { flex: 1; min-width: 0 }
.place .count { color: var(--muted); font-size: 12px; font-weight: normal }
.rule { height: 1px; background-color: var(--line); margin: 10px 12px }
.choices a, .choices b { display: block; padding: 5px 10px; margin: 0 -10px 2px -10px; border-radius: 6px; font-size: 13px; font-weight: normal; text-decoration: none; color: var(--text) }
.choices a:hover { background-color: var(--hover) }
.choices b { color: var(--chosen-text); background-color: var(--chosen); font-weight: 600 }
.hint { font-size: 12px; line-height: 18px; color: var(--muted); margin: 10px 0 0 0 }
.head { display: flex; align-items: center; justify-content: space-between; min-height: 28px; padding: 12px 20px; border-bottom: 1px solid var(--line) }
.head:last-child { border-bottom: 0 }
.top.one h1 { flex: 1; width: auto; min-width: 0; overflow-wrap: anywhere }
.head h2 { flex: 1; min-width: 0; margin: 0; font-size: 15px; line-height: 24px; font-weight: 600; white-space: nowrap; overflow: hidden }
.tools { flex: none; white-space: nowrap }
.head .ico { margin: 0 6px 0 0; color: var(--muted) }
.tools a, .tools .muted { margin: 0 0 0 16px; font-size: 13px }
.crumbs { padding: 10px 20px 0 20px; font-size: 13px; color: var(--muted) }
.ico { flex: none; vertical-align: middle; color: var(--muted) }
.item { display: flex; align-items: center; gap: 14px; padding: 12px 20px; border-bottom: 1px solid var(--line) }
.item:last-child { border-bottom: 0 }
.item + .foot { border-top: 0 }
.item.asked { background-color: var(--bad-soft) }
.what { flex: 1; min-width: 0 }
.name { display: block; font-size: 14px; line-height: 20px; color: var(--text); text-decoration: none; white-space: nowrap; overflow: hidden }
a.name:hover { color: var(--accent); text-decoration: underline }
.sub { font-size: 13px; line-height: 18px; color: var(--muted); white-space: nowrap; overflow: hidden }
.sub.path { color: var(--faint) }
.do { flex: none }
.do a { margin: 0 0 0 14px; font-size: 13px; color: var(--muted); text-decoration: none }
.do a:hover { color: var(--accent) }
.do a.danger:hover { color: var(--bad) }
.do a.button { color: var(--text); font-size: 13px }
.do a.button.danger { color: var(--bad) }
.sure { font-size: 13px; color: var(--bad) }
.switch { display: inline-flex; align-items: center; flex: none; text-decoration: none }
.switch .knob { display: inline-block; box-sizing: border-box; width: 36px; height: 20px; border-radius: 10px; background-color: var(--off); padding: 3px }
.switch .knob::before { content: ""; display: block; width: 14px; height: 14px; border-radius: 7px; background-color: var(--knob) }
.switch.on .knob { background-color: var(--accent); padding-left: 19px }
.switch:hover .knob { background-color: var(--muted) }
.switch.on:hover .knob { background-color: var(--accent-hover) }
.seg { display: inline-flex; flex-wrap: wrap; gap: 2px; padding: 2px; border-radius: 9px; background-color: var(--hover) }
.seg a, .seg b { display: inline-block; padding: 4px 12px; border: 1px solid transparent; border-radius: 7px; font-size: 13px; line-height: 18px; font-weight: normal; text-decoration: none; color: var(--muted) }
.item .do .seg a { color: var(--muted); font-size: 13px; margin: 0 }
.item .do .seg a:hover { color: var(--text) }
.seg b { border-color: var(--line); color: var(--text); background-color: var(--card); font-weight: 600 }
.item.editing { display: block; background-color: var(--hover) }
.fields { display: flex; gap: 12px }
.fields label { flex: 1; min-width: 0; font-size: 13px; color: var(--muted) }
.fields label.long { flex: 2 }
.fields input, .fields select { display: block; width: 100%; margin: 4px 0 0 0 }
.buttons { margin: 12px 0 0 0 }
.buttons a.button { margin: 0 0 0 8px }
.empty { padding: 56px 24px; text-align: center; color: var(--text) }
.empty svg { color: var(--control-line) }
.empty p { margin: 12px 0 0 0; font-weight: 600 }
.empty p.muted { margin: 4px 0 0 0; font-weight: normal; font-size: 14px }
.foot { padding: 14px 20px; border-top: 1px solid var(--line) }
.line { display: flex; flex-wrap: wrap; gap: 8px; margin: 0 0 10px 0 }
.line input { width: 220px }
.line input.wide { flex: 1 1 180px; min-width: 180px; width: auto }
.section { padding: 18px 20px 6px 20px; border-bottom: 1px solid var(--line) }
.section .item { padding: 10px 0 }
.section .line { margin: 12px 0 }
.section .item + p { margin: 12px 0 }
.explain { font-size: 13px; color: var(--muted); margin: 0 0 8px 0 }
.none { font-size: 13px; color: var(--muted); margin: 0 0 12px 0 }
@media (max-width: 860px) {
body { padding: 24px 20px }
.panes, .top { gap: 16px }
.side, .top h1 { width: 180px }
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

std::string bytes_as_text(std::vector<std::uint8_t> const& bytes, html::EncodingHints hints, std::string_view content_type)
{
    hints.charset = html::charset_of(content_type).value_or("");
    return to_utf8(html::decode_document_bytes({ reinterpret_cast<char const*>(bytes.data()), bytes.size() }, hints));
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

} // namespace

std::string source_page(net::Url const& url, std::vector<std::uint8_t> const& bytes, std::string_view content_type)
{
    std::string const address = url.serialize();
    std::string body = "<p class=url>view-source: " + html_escape(address) + "</p>";
    body += "<div class=box><pre>" + html_escape(bytes_as_text(bytes, html::encoding_hints_of(url), content_type)) + "</pre></div>";
    return wrap("view-source:" + address, body);
}

std::string text_page(net::Url const& url, std::vector<std::uint8_t> const& bytes, std::string_view content_type)
{
    // (Text has no way to say it is UTF-8, so it need not.)
    html::EncodingHints hints = html::encoding_hints_of(url);
    hints.web = false;
    return wrap(url.serialize(), "<pre>" + html_escape(bytes_as_text(bytes, hints, content_type)) + "</pre>");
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
