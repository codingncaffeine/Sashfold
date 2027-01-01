#include "ui/SettingsPage.h"

#include "ui/DownloadBarLook.h"
#include "ui/InternalPages.h"

#include <algorithm>
#include <array>

namespace sashfold::ui {

namespace {

struct Section {
    std::string_view id;
    std::string_view name;
    std::string_view icon; // what is drawn in a 16 by 16 square, in lines
};
constexpr std::array<Section, 7> sections { {
    { "general", "General", R"(<path d="M2 4.5h6.5M12.5 4.5h1.5M2 11.5h1.5M7.5 11.5H14"/><circle cx="10.5" cy="4.5" r="2"/><circle cx="5.5" cy="11.5" r="2"/>)" },
    { "appearance", "Appearance", R"(<circle cx="8" cy="8" r="3"/><path d="M8 1.5v1.6M8 12.9v1.6M1.5 8h1.6M12.9 8h1.6M3.4 3.4l1.1 1.1M11.5 11.5l1.1 1.1M3.4 12.6l1.1-1.1M11.5 4.5l1.1-1.1"/>)" },
    { "search", "Search", R"(<circle cx="7" cy="7" r="4.5"/><path d="M10.4 10.4L14 14"/>)" },
    { "privacy", "Privacy and security", R"(<path d="M8 1.8l5.2 2v3.7c0 3.2-2.1 5.6-5.2 6.7c-3.1-1.1-5.2-3.5-5.2-6.7V3.8z"/>)" },
    { "sites", "Sites", R"(<circle cx="8" cy="8" r="6"/><path d="M2 8h12M8 2c4 3.6 4 8.4 0 12c-4-3.6-4-8.4 0-12"/>)" },
    { "containers", "Containers", R"(<rect x="2" y="2" width="5" height="5" rx="1"/><rect x="9" y="2" width="5" height="5" rx="1"/><rect x="2" y="9" width="5" height="5" rx="1"/><rect x="9" y="9" width="5" height="5" rx="1"/>)" },
    { "profile", "Profile", R"(<circle cx="8" cy="5.2" r="2.9"/><path d="M2.4 14c.5-3 2.7-4.4 5.6-4.4s5.100 1.4 5.600 4.4"/>)" },
} };

constexpr std::array<std::string_view, 8> colors { "#3b82f6", "#f59e0b", "#22c55e", "#ec4899", "#8b5cf6", "#ef4444", "#14b8a6", "#64748b" };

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

bool known_section(std::string_view id)
{
    return std::any_of(sections.begin(), sections.end(), [id](Section const& section) { return section.id == id; });
}

// The query that keeps the view: its section, or the words searched for.
std::string view_query(SettingsRequest const& view)
{
    if (!view.search.empty())
        return "q=" + encode_query_value(view.search);
    return view.section.empty() || view.section == "general" ? std::string() : "section=" + view.section;
}

// An address of the page that asks for something, in the view shown.
std::string asking(SettingsRequest const& view, std::string const& what)
{
    std::string const kept = view_query(view);
    return "about:settings?" + (kept.empty() ? std::string() : kept + "&") + what;
}

// The hidden fields a form of the page carries to keep the view.
std::string view_fields(SettingsRequest const& view)
{
    if (!view.search.empty())
        return "<input type=\"hidden\" name=\"q\" value=\"" + escaped(view.search) + "\">";
    return view.section.empty() || view.section == "general" ? std::string()
                                                             : "<input type=\"hidden\" name=\"section\" value=\"" + escaped(view.section) + "\">";
}

// One thing the page lists: where it belongs, the words a search finds it
// by, and its markup.
struct Row {
    std::string_view section;
    std::string group; // the heading it stands under in its section
    std::string words;
    std::string html;
};

class Page {
public:
    explicit Page(SettingsPageContent const& content)
        : m_content(content)
        , m_view(content.view)
    {
    }

    void group(std::string_view section, std::string_view name)
    {
        m_section = section;
        m_group = std::string(name);
    }

    void add(std::string const& name, std::string const& detail, std::string const& control, std::string const& more_words = {},
        bool tall = false)
    {
        std::string html = "<div class=\"item" + std::string(tall ? " tall" : "") + "\"><div class=\"what\"><span class=\"name\">" + escaped(name)
            + "</span>";
        if (!detail.empty())
            html += "<div class=\"sub wrap\">" + escaped(detail) + "</div>";
        html += "</div><div class=\"do\">" + control + "</div></div>\n";
        m_rows.push_back({ m_section, m_group, lowered(name + " " + detail + " " + m_group + " " + more_words), std::move(html) });
    }

    // Markup of its own, found by the words given.
    void add_raw(std::string const& words, std::string html)
    {
        m_rows.push_back({ m_section, m_group, lowered(words + " " + m_group), std::move(html) });
    }

    // A switch: a link that turns the setting the other way.
    std::string toggle(std::string_view key, bool on, std::string const& label) const
    {
        return "<a class=\"switch" + std::string(on ? " on" : "") + "\" role=\"switch\" aria-checked=\"" + (on ? "true" : "false")
            + "\" aria-label=\"" + escaped(label) + "\" href=\""
            + escaped(asking(m_view, "set=" + std::string(key) + "&to=" + (on ? "off" : "on"))) + "\"><span class=\"knob\"></span></a>";
    }

    void add_switch(std::string_view key, bool on, std::string const& name, std::string const& detail, std::string const& more_words = {})
    {
        add(name, detail, toggle(key, on, name) + reset(key), more_words);
    }

    // One of several: the one in use marked, the others links.
    std::string choices(std::vector<std::pair<std::string, std::string>> const& offered, std::string const& chosen,
        std::string const& what) const
    {
        std::string html = "<span class=\"seg\">";
        for (auto const& [value, label] : offered) {
            if (value == chosen)
                html += "<b>" + escaped(label) + "</b>";
            else
                html += "<a href=\"" + escaped(asking(m_view, what + encode_query_value(value))) + "\">" + escaped(label) + "</a>";
        }
        return html + "</span>";
    }

    // A value written in: a field and its button.
    std::string field(std::string_view key, std::string const& value, std::string const& placeholder, std::string const& button) const
    {
        return "<form class=\"write\" action=\"about:settings\">" + view_fields(m_view) + "<input type=\"hidden\" name=\"set\" value=\""
            + std::string(key) + "\"><input name=\"to\" aria-label=\"" + escaped(placeholder) + "\" placeholder=\"" + escaped(placeholder)
            + "\" value=\"" + escaped(value) + "\"><button>" + escaped(button) + "</button></form>";
    }

    std::string link(std::string const& what, std::string const& label, std::string_view classes = "button") const
    {
        return "<a class=\"" + std::string(classes) + "\" href=\"" + escaped(asking(m_view, what)) + "\">" + escaped(label) + "</a>";
    }

    // A setting that is not as a new profile has it can be put back.
    std::string reset(std::string_view key) const
    {
        Settings const fresh;
        if (setting_text(m_content.settings, key) == setting_text(fresh, key))
            return {};
        return link("reset=" + std::string(key), "Reset", "plain");
    }

    std::vector<Row> const& rows() const { return m_rows; }

private:
    SettingsPageContent const& m_content;
    SettingsRequest const& m_view;
    std::string_view m_section;
    std::string m_group;
    std::vector<Row> m_rows;
};

std::string swatch(std::string_view color, int size = 14)
{
    return "<span class=\"swatch\" style=\"width: " + std::to_string(size) + "px; height: " + std::to_string(size) + "px; background-color: "
        + (is_hex_color(color) ? std::string(color) : std::string("#64748b")) + "\"></span>";
}

std::string counted(std::size_t count, std::string_view one, std::string_view many)
{
    return std::to_string(count) + " " + std::string(count == 1 ? one : many);
}

void general_rows(Page& page, SettingsPageContent const& content)
{
    Settings const& settings = content.settings;
    SettingsRequest const& view = content.view;

    page.group("general", "Start-up");
    page.add("When Sashfold starts", {},
        page.choices({ { "restore", "Open the tabs from last time" }, { "home", "Open the home page" }, { "new-tab", "Open a new tab" } },
            *setting_text(settings, "startup"), "set=startup&to=")
            + page.reset("startup"),
        "startup restore session previous tabs", true);
    page.add("Home page",
        std::string(settings.home_page.empty() ? "None is set: the new-tab page stands in for it. " : "")
            + "Alt+Home goes to the home page. For several, write their addresses with | between them: a start that opens the home page "
              "opens each in a tab of its own.",
        page.field("home-page", settings.home_page, "https://example.org/", "Save") + page.link("home=open", "Use the open pages", "plain")
            + (settings.home_page.empty() ? std::string() : page.link("set=home-page&to=", "Use the new-tab page", "plain")),
        "homepage address several multiple", true);
    page.add_switch("home-button", settings.home_button, "Show a Home button on the toolbar", "It stands after Reload and does what Alt+Home does.",
        "homepage toolbar");
    page.add("New tabs open on", {},
        page.choices({ { "new-tab", "The new-tab page" }, { "home", "The home page" }, { "blank", "A blank page" } },
            *setting_text(settings, "new-tab"), "set=new-tab&to=")
            + page.reset("new-tab"),
        "newtab blank");

    page.group("general", "Tabs");
    page.add_switch("open-tabs-in-front", settings.open_tabs_in_front, "Go to a tab opened from a link at once",
        "Ctrl with a click, the middle button and Open in new tab open a link in a tab behind the page you are reading. With this on you are "
        "taken to that tab.",
        "background foreground switch new tab link");
    page.add_switch("ctrl-tab-recent", settings.ctrl_tab_recent, "Ctrl+Tab goes through tabs by recent use",
        "The first press goes back to the tab you were on before this one. Off, it goes to the next tab along the strip.",
        "switch tabs order mru keyboard");

    page.group("general", "Downloads");
    {
        std::string control = page.field("downloads-folder", settings.downloads_folder,
            content.downloads_folder.empty() ? "A folder's path" : content.downloads_folder, "Save");
        if (content.can_choose_folder)
            control += page.link("choose-downloads=1", "Choose a folder\xE2\x80\xA6");
        if (content.can_open_folders && !content.downloads_folder.empty())
            control += page.link("open=downloads", "Show the folder", "plain");
        if (!settings.downloads_folder.empty())
            control += page.link("set=downloads-folder&to=", "Use the desktop's folder", "plain");
        page.add("Save files to",
            content.downloads_folder.empty() ? "There is no downloads folder here: a file that is no page is not saved."
                                             : "Files go to " + content.downloads_folder + ". Ctrl+J lists them.",
            control, "download folder directory location", true);
    }
    page.add_switch("ask-where-to-save", settings.ask_where_to_save, "Ask where to save each file",
        content.can_choose_folder ? "A download begins at once, and you are asked for its place and name while it arrives. Closing the "
                                    "question without choosing gives the download up."
                                  : "There is no file chooser on this desktop to ask with: files go to the folder above.",
        "download save as location prompt");
    page.add_switch("downloads-panel", settings.downloads_panel, "Show downloads when one begins",
        "The list under the downloads button opens by itself for a few seconds. Off, it opens only when you press the button.",
        "download panel popup progress");
    page.add_switch("downloads-status-bar", settings.downloads_status_bar, "Show a status bar while files download",
        "It sits along the bottom of the window, says what is arriving, and goes away when everything has. Press it to see the list.",
        "download status bar bottom progress");
    page.add("Download animation", "What moves in a download's progress bar, in the status bar and in the list under the downloads button.",
        "<span class=\"muted\">" + escaped(download_bar_title(settings.download_animation))
            + "</span><a class=\"button\" href=\"about:download-bars\">Choose\xE2\x80\xA6</a>"
            + (settings.download_animation == "none" ? std::string() : page.link("set=download-animation&to=none", "Turn off", "plain"))
            + page.reset("download-animation"),
        "download animated progress bar effect style theme custom own fire snow ooze off");
    {
        std::vector<std::pair<std::string, std::string>> counts;
        for (int const count : downloads_at_once_choices())
            counts.emplace_back(std::to_string(count), count == 0 ? std::string("No limit") : std::to_string(count));
        page.add("Downloads at once", "The others wait for their turn and start by themselves.",
            page.choices(counts, std::to_string(settings.downloads_at_once), "set=downloads-at-once&to=") + page.reset("downloads-at-once"),
            "download limit queue parallel simultaneous");
        std::vector<std::pair<std::string, std::string>> tries;
        for (int const count : download_retry_choices())
            tries.emplace_back(std::to_string(count), count == 0 ? std::string("Never") : count == 1 ? std::string("Once") : std::to_string(count) + " times");
        page.add("Retry a lost download", "A download that loses its connection is tried again after a wait, which gets longer each time.",
            page.choices(tries, std::to_string(settings.download_retries), "set=download-retries&to=") + page.reset("download-retries"),
            "download retry resume connection");
    }
    page.add_switch("open-pdfs", settings.open_pdfs, "Open PDFs in Sashfold", "Off, a PDF is saved like any other file.", "pdf viewer download");

    page.group("general", "Zoom");
    {
        std::vector<std::pair<std::string, std::string>> levels;
        for (int const percent : zoom_choices())
            levels.emplace_back(std::to_string(percent), std::to_string(percent) + "%");
        page.add("Pages start at", "A site you zoom keeps its own level; those are listed under Sites.",
            page.choices(levels, std::to_string(settings.default_zoom), "set=default-zoom&to=") + page.reset("default-zoom"),
            "default zoom size bigger smaller text", true);
    }

    page.group("general", "Languages");
    page.add("Languages to ask pages for",
        "A site that comes in several languages shows the first of these it has. Write them as tags, the one you would soonest read first: "
        "de-DE, de, en."
            + (settings.languages.empty() && !content.system_languages.empty()
                    ? " None is named, so your system's are asked for: " + content.system_languages + "."
                    : std::string()),
        page.field("languages", settings.languages, content.system_languages.empty() ? "en-US, en" : content.system_languages, "Save")
            + (settings.languages.empty() ? std::string() : page.link("set=languages&to=", "Use the system's", "plain")),
        "language locale accept-language translate", true);

    page.group("general", "Network");
    {
        std::string const mode = *setting_text(settings, "proxy");
        std::string about = "A proxy is a server your requests go through on their way to a site.";
        if (content.proxy_overridden)
            about += " Sashfold was started with its own proxy setting, which is in use until it is closed. What is set here is used after that.";
        // An extension that decides the proxy is named, with the way to
        // take the say back from it.
        bool const by_extension = !content.proxy_extension.empty() && !content.proxy_overridden;
        if (by_extension)
            about += " The extension " + content.proxy_extension + " is setting the proxy now. Turn it off to use what is set here.";
        if (settings.proxy == Settings::Proxy::System && !content.proxy_overridden && !by_extension) {
            // (What is read of the system is its proxy variables, and nothing else yet.)
            about += content.system_proxy.empty()
                ? " The system's proxy variables (http_proxy, https_proxy, all_proxy) name none, so sites are reached directly."
                : " Your system's: " + content.system_proxy + ".";
        }
        page.add("Proxy", about,
            page.choices({ { "none", "No proxy" }, { "system", "Use the system's" }, { "manual", "Set by hand" }, { "script", "Proxy script" } },
                mode, "set=proxy&to=")
                + page.reset("proxy") + (by_extension ? std::string("<a class=\"button\" href=\"about:addons\">Open add-ons</a>") : std::string()),
            "proxy network connection vpn socks pac", true);
        if (settings.proxy == Settings::Proxy::Manual) {
            page.add("Proxy for http addresses", "Written as host:port. Leave it empty for none.",
                page.field("proxy-http", settings.proxy_http, "proxy.example:8080", "Save"), "proxy http server", true);
            page.add("Proxy for https addresses", "Written as host:port. Begin it with https:// when the proxy itself is reached over TLS.",
                page.field("proxy-https", settings.proxy_https, "proxy.example:8080", "Save"), "proxy https ssl tls secure server", true);
            page.add("SOCKS proxy", "For whatever has no proxy above. SOCKS 5 unless it begins with socks4://.",
                page.field("proxy-socks", settings.proxy_socks, "proxy.example:1080", "Save"), "proxy socks socks5 socks4 server", true);
            page.add("Hosts that skip the proxy",
                "With commas between: example.com, *.example.org, 192.168.0.0/16. This computer itself always skips it.",
                page.field("proxy-bypass", settings.proxy_bypass, "example.com, *.example.org", "Save"), "proxy bypass exceptions no proxy for", true);
        } else if (settings.proxy == Settings::Proxy::Script) {
            page.add("Proxy script address", "A script (a PAC file) that picks the proxy for each address.",
                page.field("proxy-script", settings.proxy_script, "https://example.com/proxy.pac", "Save"), "proxy script pac automatic configuration", true);
        }
    }

    page.group("general", "Spelling");
    if (!content.spelling_available) {
        page.add("Check spelling as I type", "There is no dictionary to check with here.", "<span class=\"muted\">Not available</span>",
            "spell dictionary language");
    } else {
        page.add("Check spelling as I type", "Misspelled words in the fields of a page are underlined.",
            "<a class=\"switch" + std::string(content.spelling_on ? " on" : "") + "\" role=\"switch\" aria-checked=\""
                + (content.spelling_on ? "true" : "false") + "\" aria-label=\"Check spelling as I type\" href=\""
                + escaped(asking(view, std::string("spelling=") + (content.spelling_on ? "off" : "on")))
                + "\"><span class=\"knob\"></span></a>",
            "spell dictionary");
        if (content.spelling_languages.size() > 1) {
            std::vector<std::pair<std::string, std::string>> languages;
            for (std::string const& language : content.spelling_languages)
                languages.emplace_back(language, language);
            page.add("Dictionary", "The dictionaries found on this computer.",
                page.choices(languages, content.spelling_language, "spelling-language="), "spell language", true);
        }
    }

    page.group("general", "Updates");
    {
        std::string detail = "This is Sashfold " + content.version + ".";
        if (!content.newer_version.empty())
            detail += " Sashfold " + content.newer_version + " is out.";
        if (!content.updates_available)
            detail += " This run was started with the check turned off.";
        else if (settings.check_for_updates)
            detail += content.update_installs ? " A newer release is fetched, checked and installed at the next start."
                                              : " Once a day it asks whether a newer release is out; nothing is downloaded.";
        page.add_switch("check-for-updates", settings.check_for_updates, "Check for updates", detail, "version release upgrade");
    }
}

void appearance_rows(Page& page, SettingsPageContent const& content)
{
    SettingsRequest const& view = content.view;
    page.group("appearance", "Themes");
    for (SettingsPageContent::ThemeRow const& theme : content.themes) {
        bool const asked = view.theme_remove && *view.theme_remove == theme.name && !view.sure;
        std::string html = "<div class=\"item" + std::string(asked ? " asked" : "") + "\"><div class=\"what\"><span class=\"name\">"
            + escaped(theme.name) + "</span><div class=\"sub\">" + escaped(theme.from) + "</div></div><div class=\"do\">";
        if (asked) {
            html += "<span class=\"sure\">Remove this theme and its files?</span>"
                + page.link("theme-remove=" + encode_query_value(theme.name) + "&sure=1", "Remove", "button danger")
                + "<a class=\"button\" href=\"" + escaped(settings_view_address(view)) + "\">Keep</a>";
        } else {
            html += theme.on ? std::string("<span class=\"inuse\">In use</span>")
                             : page.link("theme=" + encode_query_value(theme.name), "Put on");
            if (theme.removable)
                html += page.link("theme-remove=" + encode_query_value(theme.name), "Remove", "danger");
        }
        html += "</div></div>\n";
        page.add_raw("theme themes " + theme.name + " " + theme.from, std::move(html));
    }
    page.add("More themes", "Themes made for other browsers can be put on from the themes page; nothing has to be saved or unpacked.",
        "<a class=\"button\" href=\"about:themes\">Browse themes</a>"
            + (content.can_open_folders && !content.profile_folder.empty() ? page.link("open=themes", "Show the themes folder", "plain")
                                                                            : std::string()),
        "theme gallery store firefox chrome");

    page.group("appearance", "Bookmarks bar");
    page.add("Show the bookmarks bar", "Ctrl+Shift+B shows and hides it.",
        page.choices({ { "always", "Always" }, { "newtab", "Only on the new-tab page" }, { "never", "Never" } }, content.bookmarks_bar, "bar="),
        "bookmark toolbar");

    Settings const& settings = content.settings;
    page.group("appearance", "Pages");
    page.add("Show pages",
        std::string("A site that has a dark design shows it when pages are dark, and the parts a site leaves to the browser, its "
                    "background, text, fields and buttons among them, are dark where the site says it copes with that. Automatic goes by "
                    "your system, which is ")
            + (content.system_dark ? "dark" : "light") + " now.",
        page.choices({ { "auto", "Automatic" }, { "light", "Light" }, { "dark", "Dark" } }, *setting_text(settings, "page-colors"),
            "set=page-colors&to=")
            + page.reset("page-colors"),
        "dark mode light color scheme night theme prefers-color-scheme", true);
    page.add("Motion",
        std::string("With less motion, pages are told you prefer it, a turn of the wheel moves the page at once, and a theme's pictures "
                    "stand still. Automatic goes by your system, which asks for ")
            + (content.system_reduced_motion ? "less motion" : "no less") + " now.",
        page.choices({ { "auto", "Automatic" }, { "on", "Less motion" }, { "off", "Full motion" } }, *setting_text(settings, "reduced-motion"),
            "set=reduced-motion&to=")
            + page.reset("reduced-motion"),
        "animation animations reduce motion smooth scrolling prefers-reduced-motion accessibility", true);

    page.group("appearance", "Fonts");
    page.add_raw("fonts text size family",
        "<div class=\"note\">These are for pages that name no font or size of their own. A page that does is shown as it asks, except that "
        "no text is drawn smaller than the smallest size set here.</div>\n");
    page.add("Text is shown in", {},
        page.choices({ { "serif", "A serif face" }, { "sans-serif", "A sans-serif face" } }, settings.font_default, "set=font-default&to=")
            + page.reset("font-default"),
        "font default serif sans");
    {
        std::vector<std::pair<std::string, std::string>> sizes;
        for (int const size : font_size_choices())
            sizes.emplace_back(std::to_string(size), std::to_string(size));
        page.add("Text size", "In CSS pixels: 16 is what every browser begins at.",
            page.choices(sizes, std::to_string(settings.font_size), "set=font-size&to=") + page.reset("font-size"), "font size default bigger smaller",
            true);
        std::vector<std::pair<std::string, std::string>> least;
        for (int const size : minimum_font_size_choices())
            least.emplace_back(std::to_string(size), size == 0 ? std::string("None") : std::to_string(size));
        page.add("Smallest text size", "Text a page asks for smaller than this is drawn at this size.",
            page.choices(least, std::to_string(settings.font_size_minimum), "set=font-size-minimum&to=") + page.reset("font-size-minimum"),
            "font size minimum small print", true);
    }
    static constexpr std::array<std::array<std::string_view, 3>, 3> faces { {
        { "font-serif", "Serif font", "serif" },
        { "font-sans-serif", "Sans-serif font", "sans-serif" },
        { "font-monospace", "Fixed-width font", "monospace" },
    } };
    for (std::array<std::string_view, 3> const& face : faces) {
        std::string const now = *setting_text(settings, face[0]);
        page.add(std::string(face[1]),
            "What pages get when they ask for " + std::string(face[2]) + ": a font family installed on this computer, by its name."
                + (now.empty() ? " None is named, so the system's is used." : std::string()),
            page.field(face[0], now, "A font family's name", "Save")
                + (now.empty() ? std::string() : page.link("set=" + std::string(face[0]) + "&to=", "Use the system's", "plain")),
            "font family typeface " + std::string(face[2]), true);
    }
}

void search_rows(Page& page, SettingsPageContent const& content)
{
    Settings const& settings = content.settings;
    SettingsRequest const& view = content.view;
    page.group("search", "Search engine");
    page.add_raw("search engine default",
        "<div class=\"note\">Words typed into the address bar that are no address go to the search engine chosen here. Sashfold does not "
        "pick one for you, and nothing you type is sent to one until you choose.</div>\n");
    bool listed = false;
    for (SearchEngine const& engine : content.engines) {
        bool const chosen = !settings.search_url.empty() && settings.search_url == engine.url;
        listed = listed || chosen;
        page.add(std::string(engine.name), std::string(engine.url),
            chosen ? std::string("<span class=\"inuse\">In use</span>") : page.link("engine=" + std::string(engine.id), "Use"),
            "search engine");
    }
    if (!settings.search_url.empty() && !listed)
        page.add(settings.search_name, settings.search_url, "<span class=\"inuse\">In use</span>", "search engine");
    page.add_raw("search engine other custom own address",
        "<div class=\"item tall\"><div class=\"what\"><span class=\"name\">Another search engine</span><div class=\"sub wrap\">Its name, and "
        "the address a search goes to, with %s where the words go.</div></div><div class=\"do\"><form class=\"write\" action=\"about:settings\">"
            + view_fields(view)
            + "<input class=\"short\" name=\"engine-name\" aria-label=\"Name\" placeholder=\"Name\"><input name=\"engine-url\" aria-label=\"Address\" "
              "placeholder=\"https://search.example/?q=%s\"><button>Use this one</button></form>"
            + (settings.search_url.empty() ? std::string() : page.link("engine=none", "Use none", "plain")) + "</div></div>\n");

    page.group("search", "Address bar");
    page.add_switch("suggest-history", settings.suggest_history, "Suggest pages from history", "The pages you have visited that match what you type.",
        "address bar suggestions dropdown");
    page.add_switch("suggest-bookmarks", settings.suggest_bookmarks, "Suggest bookmarks", {}, "address bar suggestions dropdown");
    page.add_switch("suggest-tabs", settings.suggest_tabs, "Suggest open tabs", "Choosing one goes to that tab instead of opening the page again.",
        "address bar suggestions dropdown switch");
    page.add_switch("complete-addresses", settings.complete_addresses, "Complete addresses as I type",
        "The address you most likely mean is written out and selected, so that Enter goes there.", "autofill inline completion");
    page.add_switch("preconnect", settings.preconnect, "Connect ahead to a completed address",
        "The connection is opened while you are still typing, so the page starts sooner. The site sees a connection before you press Enter.",
        "preload speed network");
}

void privacy_rows(Page& page, SettingsPageContent const& content)
{
    Settings const& settings = content.settings;
    page.group("privacy", "Tracking");
    page.add_switch("global-privacy-control", settings.global_privacy_control, "Tell sites not to sell or share my data",
        "Every request carries the Global Privacy Control signal.", "gpc do not track sec-gpc");
    {
        std::string detail;
        if (content.filter_lists.empty()) {
            detail = "No filter list was found" + (content.filter_folder.empty() ? std::string(".") : " in " + content.filter_folder + ".");
        } else {
            std::size_t rules = 0;
            for (auto const& [name, count] : content.filter_lists)
                rules += count;
            detail = counted(content.filter_lists.size(), "list", "lists") + " with " + counted(rules, "rule", "rules") + ": ";
            for (std::size_t i = 0; i < content.filter_lists.size(); ++i)
                detail += (i ? ", " : "") + content.filter_lists[i].first;
            detail += ".";
        }
        page.add_switch("content-blocking", settings.content_blocking, "Block ads and trackers", detail, "adblock filter lists content blocking");
    }

    page.group("privacy", "History");
    {
        std::vector<std::pair<std::string, std::string>> lengths;
        for (int const days : history_day_choices())
            lengths.emplace_back(std::to_string(days), history_days_words(days));
        page.add("Keep visited pages for", counted(content.visits_kept, "visit is", "visits are") + " kept now. Ctrl+H lists them.",
            page.choices(lengths, std::to_string(settings.history_days), "set=history-days&to=") + page.reset("history-days"),
            "history remember forget", true);
    }
    page.add("Clear browsing data", "History, cookies, what sites stored, and the cache, by how far back they go.",
        "<a class=\"button\" href=\"about:history?view=clear\">Clear browsing data\xE2\x80\xA6</a>", "delete cookies cache history");

    page.group("privacy", "When Sashfold closes");
    page.add_switch("clear-history-on-close", settings.clear_history_on_close, "Clear history",
        "The pages you visited, and the tabs you closed, are forgotten each time the window closes.", "delete history exit quit close");
    page.add_switch("clear-cookies-on-close", settings.clear_cookies_on_close, "Clear cookies and site data",
        "You are signed out of every site each time the window closes.", "delete cookies storage exit quit close sign out");
    page.add_switch("clear-cache-on-close", settings.clear_cache_on_close, "Clear the cache",
        "Files kept so that pages load sooner are deleted each time the window closes.", "delete cache exit quit close");

    page.group("privacy", "Security");
    page.add_switch("https-only", settings.https_only, "Use HTTPS everywhere",
        "A page asked for over plain HTTP is asked for over HTTPS in its place. Where a site has no HTTPS you are warned first, and can go "
        "on for that site until Sashfold closes. Sites on this computer and on your own network are left as they are.",
        "https only secure connections always upgrade http insecure");
    page.add_switch("keep-certificate-exceptions", settings.keep_certificate_exceptions, "Keep the certificates I chose to go on with",
        "A certificate warning lets you go on to a site you know. That choice lasts until Sashfold closes; with this on it is kept, in "
        "certificate-exceptions.json, until you take it back. "
            + (content.certificate_exceptions == 0 ? std::string("None is in force now.")
                                                   : counted(content.certificate_exceptions, "is", "are") + " in force now, listed under Sites."),
        "certificate exception warning proceed self-signed");
    page.add("Security keys", "A plugged-in key's PIN and the passkeys it holds.",
        content.security_keys_free ? page.link("keys=1", "Manage security keys") : std::string("<span class=\"muted\">A page is using the keys</span>"),
        "passkey fido webauthn pin");

    page.group("privacy", "Graphics");
    page.add_switch("hardware-video-decoding", settings.hardware_video_decoding, "Decode video with the graphics card",
        "Turn it off if videos show wrong colors or stutter. Videos opened from now on follow it.", "hardware acceleration video gpu");
    page.add_switch("graphics-card", settings.graphics_card, "Draw pages with the graphics card",
        "Turn it off if the window flickers or shows wrong pictures. It takes effect the next time Sashfold starts.",
        "hardware acceleration gpu compositor");
}

void site_rows(Page& page, SettingsPageContent const& content)
{
    page.group("sites", "Cookies, stored data and permissions");
    page.add("Every site with something kept",
        "Each site's cookies and what it stored, with their sizes, to delete one by one or all at once, and what each site may do. The dot "
        "at the left of the address bar opens the same for the site in front.",
        "<a class=\"button\" href=\"about:site\">Show the sites</a>", "cookies site data storage permissions pop-ups popups autoplay sound delete");
    for (auto const& [site, words] : content.site_answers) {
        page.add(site, words + ".", "<a class=\"plain\" href=\"about:site?site=" + encode_query_value(site) + "\">Change</a>",
            "permission pop-ups popups autoplay sound certificate http");
    }

    page.group("sites", "Notifications");
    if (content.notification_sites.empty())
        page.add_raw("notifications sites permission", "<div class=\"note\">No site has asked to show notifications yet. A site that asks is "
                                                       "listed here with your answer.</div>\n");
    for (auto const& [site, allowed] : content.notification_sites) {
        std::string const named = "notify=" + encode_query_value(site) + "&to=";
        page.add(site, allowed ? "May show notifications." : "May not show notifications.",
            page.choices({ { "allow", "Allow" }, { "block", "Block" } }, allowed ? "allow" : "block", named) + page.link(named + "ask", "Forget", "plain"),
            "notifications permission");
    }
    page.group("sites", "Zoom");
    if (content.zoom_sites.empty())
        page.add_raw("zoom sites", "<div class=\"note\">No site has a zoom level of its own. Ctrl with plus or minus zooms the site in front, "
                                   "and it is kept here.</div>\n");
    for (auto const& [site, percent] : content.zoom_sites)
        page.add(site, "Shown at " + std::to_string(percent) + "%.", page.link("zoom-forget=" + encode_query_value(site), "Reset", "plain"), "zoom");
}

void container_rows(Page& page, SettingsPageContent const& content)
{
    SettingsRequest const& view = content.view;
    page.group("containers", "Containers");
    page.add_raw("containers tabs cookies separate",
        "<div class=\"note\">A container keeps its tabs' cookies and stored data apart from every other tab's: the same site can be signed in "
        "to twice. New container tab, in the main menu, opens a tab in one.</div>\n");
    for (SettingsPageContent::ContainerRow const& container : content.containers) {
        std::string const named = "container=" + encode_query_value(container.name);
        bool const asked = view.container_remove && *view.container_remove == container.name && !view.sure;
        bool const renaming = view.container_rename && *view.container_rename == container.name;
        std::string html = "<div class=\"item" + std::string(asked ? " asked" : "") + "\">" + swatch(container.color)
            + "<div class=\"what\"><span class=\"name\">" + escaped(container.shown()) + "</span></div><div class=\"do\">";
        if (asked) {
            html += "<span class=\"sure\">Remove it with its tabs, cookies and stored data?</span>"
                + page.link("container-remove=" + encode_query_value(container.name) + "&sure=1", "Remove", "button danger")
                + "<a class=\"button\" href=\"" + escaped(settings_view_address(view)) + "\">Keep</a>";
        } else if (renaming) {
            // Its tabs, cookies and stored data stay as they are: only what it is called changes.
            html += "<form class=\"write\" action=\"about:settings\">" + view_fields(view) + "<input type=\"hidden\" name=\"container\" value=\""
                + escaped(container.name) + "\"><input class=\"short\" name=\"container-title\" aria-label=\"Name\" value=\""
                + escaped(container.shown()) + "\"><button>Rename</button></form><a class=\"button\" href=\""
                + escaped(settings_view_address(view)) + "\">Cancel</a>";
        } else {
            html += "<span class=\"swatches\">";
            for (std::string_view const color : colors) {
                if (color == container.color)
                    html += "<b>" + swatch(color, 16) + "</b>";
                else
                    html += "<a aria-label=\"Color " + std::string(color) + "\" href=\""
                        + escaped(asking(view, named + "&color=" + encode_query_value(color))) + "\">" + swatch(color, 16) + "</a>";
            }
            html += "</span>";
            html += page.link("container-rename=" + encode_query_value(container.name), "Rename", "plain");
            html += page.link("container-remove=" + encode_query_value(container.name), "Remove", "danger");
        }
        html += "</div></div>\n";
        page.add_raw("container " + container.shown(), std::move(html));
    }
    std::string const next_color(colors[content.containers.size() % colors.size()]);
    page.add_raw("container add new",
        "<div class=\"item\">" + swatch(next_color) + "<div class=\"what\"><span class=\"name\">A new container</span></div><div class=\"do\">"
        "<form class=\"write\" action=\"about:settings\">"
            + view_fields(view) + "<input type=\"hidden\" name=\"color\" value=\"" + next_color
            + "\"><input name=\"container-add\" aria-label=\"Name\" placeholder=\"Name\"><button>Add</button></form></div></div>\n");
}

void profile_rows(Page& page, SettingsPageContent const& content)
{
    page.group("profile", "This profile");
    if (content.profile_folder.empty()) {
        page.add_raw("profile folder files",
            "<div class=\"note\">This run keeps no profile: what is set here lasts until the window closes.</div>\n");
        return;
    }
    page.add("Profile folder", content.profile_folder,
        content.can_open_folders ? page.link("open=profile", "Show the folder") : std::string(), "profile directory files location");
    page.add_raw("profile files settings.json text edit",
        "<div class=\"note\">Everything Sashfold keeps is a file of this folder, and the settings are readable text. A change made to "
        "<b>settings.json</b> in an editor while Sashfold runs is taken up within a second.</div>\n");
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 15> files { {
        { "settings.json", "The settings of this page." },
        { "bookmarks.json", "Your bookmarks, their folders and how the bar shows them. Dated copies are in bookmark-backups." },
        { "history.json", "The pages you have visited." },
        { "session.json", "The tabs that are open, to be opened again at the next start." },
        { "downloads.json", "The list of what was downloaded. The files themselves are in the downloads folder." },
        { "zoom.json", "The zoom level of each site you have zoomed." },
        { "containers.json", "The containers, by name and color." },
        { "notifications.txt", "What you have said of each site's notifications." },
        { "site-permissions.json", "What else you have said single sites may do." },
        { "capture-names.json", "What the names sites know your cameras and microphones by are made from. Cleared with a site's data." },
        { "certificate-exceptions.json", "The certificates you chose to go on with, where your settings keep them." },
        { "cookies.txt", "Cookies; each container has a file of its own." },
        { "storage.json", "What sites have stored, with the larger stores in the storage folder." },
        { "themes", "Your own themes, and under converted the ones made for other browsers." },
        { "cache", "Files kept so that pages load sooner. It can be deleted at any time." },
    } };
    for (auto const& [name, what] : files)
        page.add(std::string(name), std::string(what), {}, "profile file");
}

constexpr std::string_view settings_style = R"(<style>
.item .do { display: flex; flex-wrap: wrap; align-items: center; justify-content: flex-end; gap: 8px; max-width: 62% }
.item .do a { margin: 0 }
.item.tall { display: block }
.item.tall .do { justify-content: flex-start; max-width: none; margin: 10px 0 2px 0 }
.sub.wrap { white-space: normal; overflow: visible }
.group { margin: 0 0 8px 0; padding: 0 4px; font-size: 15px; line-height: 24px; font-weight: 600; color: var(--text) }
.note { padding: 12px 20px; font-size: 13px; line-height: 18px; color: var(--muted); border-bottom: 1px solid var(--line) }
.note:last-child { border-bottom: 0 }
.write { display: flex; gap: 8px; margin: 0 }
.write input { width: 320px }
.write input.short { width: 150px }
.inuse { font-size: 13px; color: var(--chosen-text) }
.muted { font-size: 13px; color: var(--muted) }
.swatch { display: inline-block; flex: none; border-radius: 50%; vertical-align: middle }
.swatches { display: inline-flex; gap: 6px; align-items: center }
.swatches a, .swatches b { display: inline-block; padding: 2px; border: 2px solid transparent; border-radius: 50%; line-height: 0 }
.swatches b { border-color: var(--text) }
.swatches a:hover { border-color: var(--control-line) }
.notice.problem { background-color: var(--bad-soft); border-color: var(--bad-line) }
</style>)";

}

std::span<std::string_view const> container_colors() { return colors; }
std::string_view settings_page_style() { return settings_style; }

bool is_hex_color(std::string_view text)
{
    if (text.size() != 7 || text[0] != '#')
        return false;
    return std::all_of(text.begin() + 1, text.end(),
        [](char const c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); });
}

SettingsRequest settings_request_of(std::optional<std::string> const& url_query)
{
    SettingsRequest request;
    request.section = "general";
    if (!url_query)
        return request;
    for (auto const& [name, value] : query_fields(*url_query)) {
        if (name == "section") {
            if (known_section(value))
                request.section = value;
        } else if (name == "q")
            request.search = trimmed(value);
        else if (name == "set")
            request.set = value;
        else if (name == "to") {
            request.to = value;
            request.notify_to = value;
        } else if (name == "engine")
            request.engine = value;
        else if (name == "engine-url")
            request.engine_url = trimmed(value);
        else if (name == "engine-name")
            request.engine_name = trimmed(value);
        else if (name == "theme")
            request.theme = value;
        else if (name == "theme-remove")
            request.theme_remove = value;
        else if (name == "bar")
            request.bar = value;
        else if (name == "spelling")
            request.spelling = value;
        else if (name == "spelling-language")
            request.spelling_language = value;
        else if (name == "notify")
            request.notify = value;
        else if (name == "zoom-forget")
            request.zoom_forget = value;
        else if (name == "container-add")
            request.container_add = trimmed(value);
        else if (name == "container")
            request.container = value;
        else if (name == "container-title")
            request.container_title = trimmed(value);
        else if (name == "container-remove")
            request.container_remove = value;
        else if (name == "container-rename")
            request.container_rename = value;
        else if (name == "color")
            request.color = value;
        else if (name == "choose-downloads")
            request.choose_downloads = true;
        else if (name == "home")
            request.home = value == "open" || value == "none" || value == "take" ? value : std::string();
        else if (name == "open")
            request.open = value;
        else if (name == "keys")
            request.keys = true;
        else if (name == "sure")
            request.sure = true;
        else if (name == "reset")
            request.reset = value;
    }
    if (request.engine_url && request.engine_url->empty())
        request.engine_url.reset();
    if (request.container_add && request.container_add->empty())
        request.container_add.reset();
    return request;
}

std::string settings_view_address(SettingsRequest const& view)
{
    std::string const query = view_query(view);
    return query.empty() ? "about:settings" : "about:settings?" + query;
}

std::string settings_page(SettingsPageContent const& content)
{
    SettingsRequest const& view = content.view;
    bool const searching = !view.search.empty();

    Page page(content);
    general_rows(page, content);
    appearance_rows(page, content);
    search_rows(page, content);
    privacy_rows(page, content);
    site_rows(page, content);
    container_rows(page, content);
    profile_rows(page, content);

    std::string body = "<div class=\"top\"><h1>Settings</h1><form class=\"search\" action=\"about:settings\">"
                       "<input name=\"q\" placeholder=\"Search settings\" value=\""
        + escaped(view.search) + "\"><button>Search</button></form></div>\n";
    if (!content.notice.empty())
        body += "<p class=\"notice" + std::string(content.problem ? " problem" : "") + "\">" + escaped(content.notice) + "</p>\n";

    body += "<div class=\"panes\">\n<div class=\"side\"><div class=\"card places\">\n";
    for (Section const& section : sections) {
        bool const here = !searching && view.section == section.id;
        body += "<a class=\"place" + std::string(here ? " here" : "") + "\" href=\"about:settings"
            + (section.id == "general" ? std::string() : "?section=" + std::string(section.id)) + "\"><svg class=\"ico\" width=\"16\" height=\"16\" viewBox=\"0 0 16 16\" fill=\"none\" stroke=\"currentColor\" stroke-width=\"1.3\" stroke-linecap=\"round\" stroke-linejoin=\"round\">"
            + std::string(section.icon) + "</svg><span class=\"label\">" + std::string(section.name)
            + "</span></a>\n";
    }
    body += "</div>\n</div>\n";

    // The words looked for: a row answers when it holds every one of them.
    std::vector<std::string> wanted;
    {
        std::string word;
        for (char const c : lowered(view.search) + " ") {
            if (c == ' ' || c == '\t') {
                if (!word.empty())
                    wanted.push_back(std::move(word));
                word.clear();
            } else {
                word += c;
            }
        }
    }

    body += "<div class=\"main\">\n";
    std::size_t found = 0;
    std::string listed;
    std::string_view section_shown;
    std::string group_shown;
    for (Row const& row : page.rows()) {
        if (searching) {
            if (!std::all_of(wanted.begin(), wanted.end(), [&row](std::string const& word) { return row.words.find(word) != std::string::npos; }))
                continue;
        } else if (row.section != view.section) {
            continue;
        }
        ++found;
        if (row.section != section_shown || row.group != group_shown) {
            section_shown = row.section;
            group_shown = row.group;
            std::string heading = escaped(row.group);
            if (searching) {
                for (Section const& section : sections) {
                    if (section.id == row.section && section.name != row.group)
                        heading = std::string(section.name) + " \xE2\x80\xBA " + heading;
                }
            }
            listed += (listed.empty() ? "" : "</div>\n");
            listed += "<h2 class=\"group\">" + heading + "</h2>\n<div class=\"card\">\n";
        }
        listed += row.html;
    }
    if (!listed.empty())
        listed += "</div>\n";
    if (searching) {
        body += "<div class=\"card\"><div class=\"head\"><h2>\xE2\x80\x9C" + escaped(view.search) + "\xE2\x80\x9D</h2><span class=\"tools\"><span class=\"muted\">"
            + counted(found, "setting", "settings") + " found</span><a href=\"about:settings\">Clear the search</a></span></div>\n";
        if (found == 0)
            body += "<div class=\"empty\"><p>No setting's name or description holds those words.</p></div>\n";
        body += "</div>\n";
    }
    body += listed;
    body += "</div>\n</div>\n";
    return internal_page("Settings", body, std::string(manager_page_style()) + std::string(settings_style));
}

}
