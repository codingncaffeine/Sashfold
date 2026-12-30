#include "ui/AddonsPage.h"

#include "ui/InternalPages.h"

namespace sashfold::ui {

namespace {

std::string escaped(std::string_view text)
{
    return html_escape(text);
}

constexpr std::string_view piece_icon
    = R"(<svg class="ico" width="16" height="16" viewBox="0 0 16 16"><path d="M6.2 2.5h3.6v2.1a1.4 1.4 0 1 0 2.2 1.2h1.5v7.7h-11v-3.2a1.5 1.5 0 1 0 0-2.9V4.6h3.7z" fill="none" stroke="#5a6f96" stroke-width="1.2" stroke-linejoin="round"/></svg>)";
constexpr std::string_view large_piece
    = R"(<svg width="56" height="56" viewBox="0 0 16 16"><path d="M6.2 2.5h3.6v2.1a1.4 1.4 0 1 0 2.2 1.2h1.5v7.7h-11v-3.2a1.5 1.5 0 1 0 0-2.9V4.6h3.7z" fill="none" stroke="#c3c9d4" stroke-width="0.8" stroke-linejoin="round"/></svg>)";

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
    if (!content.runs) {
        body += "<p class=\"notice\">Extensions run here: their background, their toolbar buttons, their own pages, and their scripts in "
                "the pages you visit. They can also block and change what those pages load.</p>\n";
    }

    std::size_t on = 0;
    for (ext::Installed const& entry : content.extensions)
        on += entry.enabled ? 1 : 0;
    body += "<div class=\"panes\">\n<div class=\"side\"><div class=\"card places\">\n";
    body += "<a class=\"place here\" href=\"about:addons\">" + std::string(piece_icon)
        + "<span class=\"label\">Extensions</span><span class=\"count\">" + std::to_string(content.extensions.size()) + "</span></a>\n";
    body += "<a class=\"place\" href=\"about:themes\"><span class=\"label\">Themes</span></a>\n</div>\n";
    body += "<div class=\"card pad\"><h3>Add one</h3>"
            "<p class=\"hint\" style=\"margin: 0\">Extensions made for Firefox (.xpi) and for Chrome (.crx) both install here.</p>"
            "<form action=\"about:addons\"><input name=\"from\" placeholder=\"An add-on\xE2\x80\x99s address at either store\">"
            "<button>Get it</button></form>"
            "<p class=\"hint\">Paste the address of its page at addons.mozilla.org or at the Chrome Web Store.</p>"
            "<p><a class=\"button\" href=\"about:addons?choose=file\">Install from a file\xE2\x80\xA6</a></p>"
            "<p><a href=\"about:addons?choose=folder\">Load a folder, for development\xE2\x80\xA6</a></p>"
            "<p class=\"hint\">A Chrome package's signature is checked before it is installed. "
            "A package that was changed after it was signed is refused.</p></div>\n"
            "<div class=\"card pad\"><h3>Private tabs</h3><p class=\"hint\" style=\"margin: 0\">An extension stays out of private tabs "
            "until you allow it there. One that is allowed can see what you do in them.</p></div>\n</div>\n";

    body += "<div class=\"main card\">\n";
    if (!content.extensions.empty()) {
        body += "<div class=\"head\"><h2>" + std::string(piece_icon) + " Extensions</h2><span class=\"tools\"><span class=\"muted\">"
            + std::to_string(on) + " of " + std::to_string(content.extensions.size()) + " on</span></span></div>\n";
    } else {
        body += "<div class=\"empty\">" + std::string(large_piece)
            + "<p>No extensions are installed.</p><p class=\"muted\">Install one from a file you have downloaded, or load a folder you are working on.</p></div>\n";
    }
    for (ext::Installed const& entry : content.extensions) {
        bool const asked = content.removing && content.removing->id == entry.id;
        body += "<div class=\"item addon" + std::string(asked ? " asked" : "") + "\">" + std::string(piece_icon) + "<div class=\"what\">";
        body += "<div class=\"line\"><span class=\"name" + std::string(entry.enabled ? "" : " gone") + "\">" + escaped(entry.name)
            + "</span> <span class=\"muted\">" + escaped(entry.version) + "</span><span class=\"state" + std::string(entry.enabled ? " on" : "")
            + "\">" + (entry.enabled ? "On" : "Off") + "</span></div>";
        if (!entry.description.empty())
            body += "<div class=\"sub\">" + escaped(entry.description) + "</div>";
        body += "<div class=\"sub path\">" + escaped(origin_words(entry));
        if (entry.unpacked())
            body += " \xC2\xB7 " + escaped(entry.path);
        body += "</div><div class=\"sub path\">";
        if (entry.private_refused)
            body += "Does not work in private tabs: its maker rules them out.";
        else if (entry.private_allowed)
            body += "Works in private tabs too.";
        else
            body += "Kept out of private tabs.";
        body += "</div>";
        // What the reader let it have since, where that is anything they were asked about.
        if (std::vector<std::string> const since = ext::access_warnings(entry.granted); !since.empty()) {
            body += "<div class=\"sub path\">You also let it: ";
            for (std::size_t i = 0; i < since.size(); ++i)
                body += (i ? "; " : "") + escaped(since[i]);
            body += ". <a href=\"" + escaped(asking("take-back", entry.id)) + "\">Take that back</a></div>";
        }
        if (asked) {
            body += "<div class=\"acts\"><span class=\"sure\">Remove " + escaped(entry.name) + "? What it has stored goes with it.</span> "
                "<a class=\"button danger\" href=\"" + escaped(asking("remove", entry.id) + "&sure=1") + "\">Remove</a>"
                "<a class=\"button\" href=\"about:addons\">Cancel</a></div>";
        } else {
            body += "<div class=\"acts\">";
            body += entry.enabled ? "<a class=\"button\" href=\"" + escaped(asking("off", entry.id)) + "\">Turn off</a>"
                                  : "<a class=\"button\" href=\"" + escaped(asking("on", entry.id)) + "\">Turn on</a>";
            if (!entry.private_refused) {
                body += entry.private_allowed
                    ? "<a class=\"button\" href=\"" + escaped(asking("private-off", entry.id)) + "\">Keep out of private tabs</a>"
                    : "<a class=\"button\" href=\"" + escaped(asking("private-on", entry.id)) + "\">Allow in private tabs</a>";
            }
            if (entry.enabled && !entry.options_page.empty())
                body += "<a class=\"button\" href=\"" + escaped(entry.base_address() + entry.options_page) + "\">Options</a>";
            if (entry.unpacked())
                body += "<a class=\"button\" href=\"" + escaped(addons_install_address(entry.path) + "&sure=1") + "\">Reload</a>";
            body += "<a class=\"button danger\" href=\"" + escaped(asking("remove", entry.id)) + "\">Remove</a></div>";
        }
        body += "</div></div>\n";
    }
    body += "</div>\n</div>\n";
    // The list's rows here are taller than the other managers': what is said
    // of an extension wraps, and what can be done with it sits under it.
    static constexpr std::string_view own_style = R"(<style>
.item.addon { align-items: flex-start; padding: 16px 20px 16px 20px }
.item.addon .ico { margin-top: 3px }
.addon .line { display: flex; align-items: baseline; gap: 8px }
.addon .name { display: inline; overflow: visible; font-weight: 600 }
.addon .sub { white-space: normal; margin-top: 2px }
.addon .state { margin-left: auto; font-size: 12px; padding: 1px 9px; border-radius: 10px; background-color: #eceef2; color: #5d6470 }
.addon .state.on { background-color: #e3f1e3; color: #2c6b2c }
.addon .acts { margin-top: 10px }
.addon .acts a.button { padding: 4px 11px; font-size: 13px; margin: 0 8px 0 0 }
.addon .sure { font-size: 13px; color: #a5342a; margin-right: 8px }
.offer { margin: 0 0 20px 0; border-color: #1f5fbf }
.offer h2 { margin: 0 0 4px 0 }
.offer ul { margin: 4px 0 12px 0 }
.side form { display: flex; gap: 6px; margin: 0 0 6px 0 }
.side form input { flex: 1; min-width: 0 }
</style>
)";
    return internal_page("Add-ons", body, std::string(manager_page_style()) + std::string(own_style));
}

}
