#include "ui/AddonsPage.h"

#include "ui/InternalPages.h"

namespace sashfold::ui {

namespace {

std::string escaped(std::string_view text)
{
    return html_escape(text);
}

constexpr std::string_view piece_icon
    = R"(<svg class="ico" width="16" height="16" viewBox="0 0 16 16"><path d="M6.2 2.5h3.6v2.1a1.4 1.4 0 1 0 2.2 1.2h1.5v7.7h-11v-3.2a1.5 1.5 0 1 0 0-2.9V4.6h3.7z" fill="none" stroke="currentColor" stroke-width="1.2" stroke-linejoin="round"/></svg>)";
constexpr std::string_view large_piece
    = R"(<svg width="56" height="56" viewBox="0 0 16 16"><path d="M6.2 2.5h3.6v2.1a1.4 1.4 0 1 0 2.2 1.2h1.5v7.7h-11v-3.2a1.5 1.5 0 1 0 0-2.9V4.6h3.7z" fill="none" stroke="currentColor" stroke-width="0.8" stroke-linejoin="round"/></svg>)";
constexpr std::string_view plain_face
    = R"(<svg class="face" width="36" height="36" viewBox="0 0 16 16"><path d="M6.2 2.5h3.6v2.1a1.4 1.4 0 1 0 2.2 1.2h1.5v7.7h-11v-3.2a1.5 1.5 0 1 0 0-2.9V4.6h3.7z" fill="none" stroke="currentColor" stroke-width="0.8" stroke-linejoin="round"/></svg>)";

constexpr std::string_view brush_icon
    = R"(<svg class="ico" width="16" height="16" viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.2" stroke-linejoin="round"><path d="M13.8 2.200L7 9M13.800 2.200c-3 1-6 3.300-8 5.600l1.700 1.700c2.300-2 5.300-4.300 6.300-7.300zM5.300 8.600c-1.700 0-2.500 1-2.700 2.400c-.1 1-.4 1.700-1.100 2.300c2.200.6 5-.1 5.300-2.900"/></svg>)";

std::string asking(std::string_view what, std::string_view id)
{
    return "about:addons?" + std::string(what) + "=" + encode_query_value(id);
}

// Where a package came from and what stands behind it, in a few words.
std::string origin_words(ext::Installed const& entry)
{
    std::string words;
    if (entry.unpacked())
        words = "Loaded from a folder";
    else
        words = entry.flavor == ext::Flavor::Firefox ? "A Firefox package" : "A Chrome package";
    words += " \xC2\xB7 Manifest V" + std::to_string(entry.manifest_version);
    switch (entry.signature) {
    case ext::Signature::Verified:
        words += " \xC2\xB7 Signed by its publisher";
        break;
    case ext::Signature::None:
        if (!entry.unpacked())
            words += " \xC2\xB7 Not signed";
        break;
    case ext::Signature::Broken:
        break;
    }
    return words;
}

// Its own picture, or the piece that stands for one that brings none.
std::string picture_of(AddonsPageContent const& content, std::string const& id)
{
    if (auto const found = content.icons.find(id); found != content.icons.end())
        return "<img class=\"face\" alt=\"\" src=\"" + escaped(found->second) + "\">";
    return std::string(plain_face);
}

std::string toggle(bool on, std::string const& label, std::string const& address)
{
    return "<a class=\"switch" + std::string(on ? " on" : "") + "\" role=\"switch\" aria-checked=\"" + (on ? "true" : "false") + "\" aria-label=\""
        + escaped(label) + "\" href=\"" + escaped(address) + "\"><span class=\"knob\"></span></a>";
}

}

AddonsRequest addons_request_of(std::optional<std::string> const& url_query)
{
    AddonsRequest request;
    if (!url_query)
        return request;
    for (auto const& [name, value] : query_fields(*url_query)) {
        if (name == "install" && !value.empty())
            request.install = value;
        else if (name == "from" && !value.empty())
            request.from = value;
        else if (name == "offer" || name == "accept" || name == "decline") {
            std::uint64_t token = 0;
            bool number = !value.empty() && value.size() < 18;
            for (char const c : value) {
                number = number && c >= '0' && c <= '9';
                token = token * 10 + static_cast<std::uint64_t>(c - '0');
            }
            if (number)
                (name == "offer" ? request.offer : name == "accept" ? request.accept : request.decline) = token;
        }
        else if (name == "choose")
            (value == "folder" ? request.choose_folder : request.choose_file) = true;
        else if (name == "on" && !value.empty())
            request.on = value;
        else if (name == "off" && !value.empty())
            request.off = value;
        else if (name == "private-on" && !value.empty())
            request.private_on = value;
        else if (name == "private-off" && !value.empty())
            request.private_off = value;
        else if (name == "take-back" && !value.empty())
            request.take_back = value;
        else if (name == "remove" && !value.empty())
            request.remove = value;
        else if (name == "sure")
            request.sure = true;
    }
    return request;
}

std::string addons_piece_icon() { return std::string(piece_icon); }
std::string addons_brush_icon() { return std::string(brush_icon); }

std::string addons_install_address(std::string_view path)
{
    return "about:addons?install=" + encode_query_value(path);
}

std::string addons_page(AddonsPageContent const& content)
{
    std::string body = "<div class=\"top\"><h1>Add-ons</h1></div>\n";
    if (!content.notice.empty()) {
        body += "<p class=\"notice\">" + escaped(content.notice);
        for (std::string const& line : content.details)
            body += "<br><span class=\"muted\">" + escaped(line) + "</span>";
        body += "</p>\n";
    }
    if (content.offer) {
        // What the reader is asked before an extension is added: what it is,
        // where it came from, and what it asks to be allowed to do.
        ext::Offer const& offer = *content.offer;
        std::string const token = std::to_string(offer.token);
        body += "<div class=\"card pad offer\"><h2>";
        body += offer.installed_version.empty() ? "Add " + escaped(offer.entry.name) + "?"
            : offer.installed_version == offer.entry.version ? "Install " + escaped(offer.entry.name) + " again?"
                                                             : "Update " + escaped(offer.entry.name) + " from " + escaped(offer.installed_version) + " to "
                                                                 + escaped(offer.entry.version) + "?";
        body += "</h2><p class=\"muted\" style=\"margin: 0\">Version " + escaped(offer.entry.version) + " \xC2\xB7 " + escaped(origin_words(offer.entry))
            + "</p>";
        if (!offer.entry.description.empty())
            body += "<p>" + escaped(offer.entry.description) + "</p>";
        if (offer.warnings.empty()) {
            body += "<p>It asks for nothing beyond its own pages and storage.</p>";
        } else {
            body += "<p>It can:</p><ul>";
            for (std::string const& warning : offer.warnings)
                body += "<li>" + escaped(warning) + "</li>";
            body += "</ul>";
        }
        if (offer.entry.signature == ext::Signature::None && !offer.entry.unpacked())
            body += "<p class=\"hint\">This package is not signed: add it only if you trust where it came from.</p>";
        body += "<p><a class=\"button primary\" href=\"about:addons?accept=" + token + "\">Add</a> <a class=\"button\" href=\"about:addons?decline="
            + token + "\">Cancel</a></p></div>\n";
    }
    std::size_t on = 0;
    for (ext::Installed const& entry : content.extensions)
        on += entry.enabled ? 1 : 0;
    body += "<div class=\"panes\">\n<div class=\"side\"><div class=\"card places\">\n";
    body += "<a class=\"place here\" href=\"about:addons\">" + std::string(piece_icon)
        + "<span class=\"label\">Extensions</span><span class=\"count\">" + std::to_string(content.extensions.size()) + "</span></a>\n";
    body += "<a class=\"place\" href=\"about:themes\">" + std::string(brush_icon) + "<span class=\"label\">Themes</span></a>\n</div>\n</div>\n";

    body += "<div class=\"main\">\n<div class=\"card add\"><h3>Add an extension</h3>"
            "<form action=\"about:addons\"><input name=\"from\" aria-label=\"The address of an extension\" "
            "placeholder=\"Paste its address from addons.mozilla.org or the Chrome Web Store\"><button class=\"primary\">Get it</button></form>"
            "<div class=\"hint\">Extensions made for Firefox and for Chrome both work here.</div>"
            "<div class=\"ways\"><a class=\"button\" href=\"about:addons?choose=file\">Install from a file\xE2\x80\xA6</a>"
            "<a class=\"button\" href=\"about:addons?choose=folder\">Load a folder\xE2\x80\xA6</a></div></div>\n";
    if (!content.extensions.empty()) {
        body += "<div class=\"head\"><h2>Installed</h2><span class=\"tools\"><span class=\"muted\">" + std::to_string(on) + " of "
            + std::to_string(content.extensions.size()) + " on</span></span></div>\n";
    } else {
        body += "<div class=\"card empty\">" + std::string(large_piece)
            + "<p>No extensions are installed.</p><p class=\"muted\">The ones you add are listed here.</p></div>\n";
    }
    for (ext::Installed const& entry : content.extensions) {
        bool const asked = content.removing && content.removing->id == entry.id;
        body += "<div class=\"card addon" + std::string(asked ? " asked" : "") + std::string(entry.enabled ? "" : " off") + "\"><div class=\"about\">"
            + picture_of(content, entry.id) + "<div class=\"what\"><div class=\"line\"><span class=\"name\">" + escaped(entry.name)
            + "</span><span class=\"version\">" + escaped(entry.version) + "</span></div>";
        if (!entry.description.empty())
            body += "<div class=\"sub\">" + escaped(entry.description) + "</div>";
        body += "<div class=\"sub path\">" + escaped(origin_words(entry));
        if (entry.unpacked())
            body += " \xC2\xB7 " + escaped(entry.path);
        body += "</div>";
        // What the reader let it have since, where that is anything they were asked about.
        if (std::vector<std::string> const since = ext::access_warnings(entry.granted); !since.empty()) {
            body += "<div class=\"sub path\">You also let it: ";
            for (std::size_t i = 0; i < since.size(); ++i)
                body += (i ? "; " : "") + escaped(since[i]);
            body += ". <a href=\"" + escaped(asking("take-back", entry.id)) + "\">Take that back</a></div>";
        }
        body += "</div>" + toggle(entry.enabled, "Use " + entry.name, asking(entry.enabled ? "off" : "on", entry.id)) + "</div>";
        if (asked) {
            body += "<div class=\"acts\"><span class=\"sure\">Remove " + escaped(entry.name) + "? What it has stored goes with it.</span>"
                "<a class=\"button danger\" href=\"" + escaped(asking("remove", entry.id) + "&sure=1") + "\">Remove</a>"
                "<a class=\"button\" href=\"about:addons\">Cancel</a></div>";
        } else {
            body += "<div class=\"acts\"><span class=\"private\">";
            if (entry.private_refused)
                body += "Does not work in private tabs: its maker rules them out.";
            else
                body += toggle(entry.private_allowed, "Allow in private tabs", asking(entry.private_allowed ? "private-off" : "private-on", entry.id))
                    + "<span>Allow in private tabs</span>";
            body += "</span>";
            if (entry.enabled && !entry.options_page.empty())
                body += "<a class=\"button\" href=\"" + escaped(entry.base_address() + entry.options_page) + "\">Options</a>";
            if (entry.unpacked())
                body += "<a class=\"button\" href=\"" + escaped(addons_install_address(entry.path) + "&sure=1") + "\">Reload</a>";
            body += "<a class=\"button danger\" href=\"" + escaped(asking("remove", entry.id)) + "\">Remove</a></div>";
        }
        body += "</div>\n";
    }
    body += "</div>\n</div>\n";
    static constexpr std::string_view own_style = R"(<style>
.main > .head { padding: 0 4px 12px 4px; border-bottom: 0 }
.addon .about { display: flex; align-items: flex-start; gap: 16px; padding: 18px 20px 16px 20px }
.addon .face { flex: none; width: 36px; height: 36px }
.addon svg.face { color: var(--faint) }
.addon.off .face, .addon.off .what { opacity: 0.6 }
.addon .line { display: flex; align-items: baseline; gap: 8px; margin: 0 }
.addon .name { font-size: 15px; font-weight: 600 }
.addon .version { font-size: 12px; color: var(--faint) }
.addon .sub { white-space: normal; margin-top: 2px }
.addon .acts { display: flex; align-items: center; gap: 8px; padding: 10px 20px; border-top: 1px solid var(--line) }
.addon .acts a.button { padding: 4px 12px; font-size: 13px }
.addon .private { flex: 1; min-width: 0; display: flex; align-items: center; gap: 10px; font-size: 13px; color: var(--muted) }
.addon .sure { flex: 1; min-width: 0 }
.addon.asked { border-color: var(--bad-line) }
.addon.asked .acts { background-color: var(--bad-soft) }
.add { padding: 20px }
.add form { display: flex; gap: 8px; margin: 0 0 8px 0 }
.add form input { flex: 1; min-width: 0 }
.add .ways { display: flex; gap: 8px; margin: 16px 0 0 0 }
.offer { padding: 20px 24px; border-color: var(--accent) }
.offer h2 { margin: 0 0 4px 0 }
.offer ul { margin: 4px 0 12px 0 }
</style>
)";
    return internal_page("Add-ons", body, std::string(manager_page_style()) + std::string(own_style));
}

}
