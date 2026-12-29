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
    case ext::Signature::Unchecked:
        words += " \xC2\xB7 Signed; the signature is not checked yet";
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
    if (!content.runs) {
        body += "<p class=\"notice\">Extensions run here: their background, their own pages, and their scripts in the pages you visit. "
                "Their toolbar buttons and their control over network requests are still being built.</p>\n";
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
                body += "<a class=\"button\" href=\"" + escaped(addons_install_address(entry.path)) + "\">Reload</a>";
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
</style>
)";
    return internal_page("Add-ons", body, std::string(manager_page_style()) + std::string(own_style));
}

}
