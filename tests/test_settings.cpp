#include "Test.h"

#include "core/Json.h"
#include "net/Http.h"
#include "ui/InternalPages.h"
#include "ui/Settings.h"
#include "ui/SettingsPage.h"

#include <string>
#include <thread>
#include <vector>

// The settings: one store kept as readable text, a file an earlier build
// wrote read as it is, a key this build does not know kept as found, each
// value held to what its setting can have; and the settings page — what its
// address asks, the sections it lists, its search, and that nothing a
// stranger named reaches the markup unescaped.

using namespace sashfold;
using namespace sashfold::ui;

namespace {

bool holds(std::string const& text, std::string_view part) { return text.find(part) != std::string::npos; }

}

int main()
{
    // A new profile's settings, written out: every key is there to be read
    // and edited, and the text reads back as the same settings.
    {
        Settings const fresh;
        std::string const text = settings_json(fresh);
        CHECK(JsonValue::parse(text).has_value());
        for (std::string_view const key : setting_keys())
            CHECK(holds(text, "\"" + std::string(key) + "\": "));
        CHECK(holds(text, "\"startup\": \"restore\""));
        CHECK(holds(text, "\"default-zoom\": 100"));
        CHECK(holds(text, "\"history-days\": 90"));
        CHECK(holds(text, "\"search\": null"));
        CHECK(holds(text, "\"global-privacy-control\": true"));
        std::optional<Settings> const back = parse_settings(text);
        CHECK(back.has_value());
        CHECK(back && *back == fresh);
    }

    // Every setting changed, kept and read back.
    {
        Settings changed;
        std::string why;
        CHECK(set_setting(changed, "startup", "home", why));
        CHECK(set_setting(changed, "home-page", "https://example.org/start", why));
        CHECK(set_setting(changed, "new-tab", "blank", why));
        CHECK(set_setting(changed, "downloads-folder", "/home/reader/My Files", why));
        CHECK(set_setting(changed, "default-zoom", "125", why));
        CHECK(set_setting(changed, "theme", "/themes/a \"quoted\" one.json", why));
        CHECK(set_setting(changed, "history-days", "0", why));
        for (std::string_view const key : { "suggest-history", "suggest-bookmarks", "suggest-tabs", "complete-addresses", "preconnect",
                 "global-privacy-control", "content-blocking", "hardware-video-decoding", "graphics-card", "check-for-updates" })
            CHECK(set_setting(changed, key, "off", why));
        changed.search_name = "Mine";
        changed.search_url = "https://search.example/?q=%s";
        CHECK(changed.startup == Settings::Startup::Home);
        CHECK(changed.new_tab == Settings::NewTab::Blank);
        CHECK(changed.default_zoom == 125);
        CHECK(changed.history_days == 0);
        CHECK(!changed.graphics_card && !changed.preconnect && !changed.content_blocking);
        std::optional<Settings> const back = parse_settings(settings_json(changed));
        CHECK(back && *back == changed);
        for (std::string_view const key : setting_keys()) {
            if (key != "search")
                CHECK(setting_text(changed, key).has_value());
        }
        CHECK(setting_text(changed, "default-zoom") == std::optional<std::string>("125"));
        CHECK(!setting_text(changed, "no-such-setting"));
    }

    // A value a setting cannot have is refused, in words, and changes nothing.
    {
        Settings settings;
        Settings const before = settings;
        std::string why;
        CHECK(!set_setting(settings, "default-zoom", "101", why));
        CHECK(!why.empty());
        CHECK(!set_setting(settings, "default-zoom", "", why));
        CHECK(!set_setting(settings, "default-zoom", "1e2", why));
        CHECK(!set_setting(settings, "history-days", "91", why));
        CHECK(!set_setting(settings, "startup", "everything", why));
        CHECK(!set_setting(settings, "new-tab", "restore", why));
        CHECK(!set_setting(settings, "global-privacy-control", "true", why));
        CHECK(!set_setting(settings, "home-page", "two words", why));
        CHECK(!set_setting(settings, "home-page", std::string("a\nb"), why));
        CHECK(!set_setting(settings, "downloads-folder", std::string("a\tb"), why));
        CHECK(!set_setting(settings, "search", "x", why));
        CHECK(!set_setting(settings, "no-such-setting", "on", why));
        CHECK(settings == before);
    }

    // The file as builds before this one wrote it — one writer kept the theme
    // and two switches, another the search engine — is read as it is.
    {
        std::optional<Settings> const theme_only = parse_settings("{\n  \"theme\": \"/profile/themes/converted/sample/theme.json\"\n}\n");
        CHECK(theme_only && theme_only->theme == "/profile/themes/converted/sample/theme.json");
        CHECK(theme_only && theme_only->global_privacy_control && theme_only->history_days == 90);
        std::optional<Settings> const switches
            = parse_settings("{\n  \"hardware-video-decoding\": false,\n  \"global-privacy-control\": false\n}\n");
        CHECK(switches && !switches->hardware_video_decoding && !switches->global_privacy_control && switches->theme.empty());
        std::optional<Settings> const search
            = parse_settings("{\n  \"version\": 1,\n  \"search\": { \"name\": \"Mine\", \"url\": \"https://search.example/?q=%s\" }\n}\n");
        CHECK(search && search->search_name == "Mine" && search->search_url == "https://search.example/?q=%s");
    }

    // What the file holds that no setting can have leaves that setting as a
    // new profile has it, and the rest stand; a text that is no object is no
    // settings file at all.
    {
        std::optional<Settings> const odd = parse_settings(
            "{ \"default-zoom\": 9999, \"history-days\": \"long\", \"startup\": 3, \"preconnect\": \"no\", \"new-tab\": \"blank\","
            " \"search\": { \"url\": \"ftp://nowhere/%s\" }, \"home-page\": \"has a space\" }");
        CHECK(odd.has_value());
        CHECK(odd && odd->default_zoom == 100 && odd->history_days == 90 && odd->startup == Settings::Startup::Restore && odd->preconnect);
        CHECK(odd && odd->new_tab == Settings::NewTab::Blank && odd->search_url.empty() && odd->home_page.empty());
        CHECK(!parse_settings("[1, 2]"));
        CHECK(!parse_settings("not json"));
        CHECK(!parse_settings(""));
        CHECK(parse_settings("{}").has_value());
    }

    // The store: a key this build does not know is kept as it was found,
    // through every change; the count moves only when something changed.
    {
        SettingsStore store;
        CHECK(store.changes() == 0);
        CHECK(store.restore("{ \"version\": 1, \"default-zoom\": 110, \"a-later-setting\": { \"depth\": [1, 2.5, \"three\", null, true] },"
                            " \"another\": \"kept \\\"too\\\"\" }"));
        CHECK(store.changes() == 1);
        CHECK(store.get().default_zoom == 110);
        std::string why;
        CHECK(store.set_value("history-days", "30", why));
        CHECK(store.changes() == 2);
        CHECK(store.set_value("history-days", "30", why)); // as it is already
        CHECK(store.changes() == 2);
        CHECK(!store.set_value("history-days", "31", why));
        CHECK(store.changes() == 2);
        std::string const text = store.json();
        CHECK(holds(text, "\"a-later-setting\": { \"depth\": [1, 2.5, \"three\", null, true] }"));
        CHECK(holds(text, "\"another\": \"kept \\\"too\\\"\""));
        CHECK(holds(text, "\"history-days\": 30"));
        CHECK(JsonValue::parse(text).has_value());
        // Its own text read back changes nothing.
        CHECK(store.restore(text));
        CHECK(store.changes() == 2);
        CHECK(!store.restore("nonsense"));
        CHECK(store.get().default_zoom == 110);
        Settings changed = store.get();
        CHECK(!store.set(changed));
        changed.preconnect = false;
        CHECK(store.set(changed));
        CHECK(store.changes() == 3);
    }

    // One store, many threads: every change lands.
    {
        SettingsStore store;
        std::vector<std::thread> threads;
        for (int thread = 0; thread < 4; ++thread) {
            threads.emplace_back([&store, thread] {
                std::string why;
                for (int turn = 0; turn < 200; ++turn) {
                    store.set_value(thread % 2 ? "preconnect" : "suggest-tabs", turn % 2 ? "on" : "off", why);
                    (void)store.get();
                    (void)store.json();
                }
            });
        }
        for (std::thread& thread : threads)
            thread.join();
        CHECK(store.get().preconnect && store.get().suggest_tabs);
        CHECK(parse_settings(store.json()).has_value());
    }

    // The languages pages are asked for: a list of language tags as a reader
    // writes one, kept tidy; what is no tag is refused whole. What every
    // request states follows the list, each tag a step less preferred.
    {
        Settings settings;
        std::string why;
        CHECK(set_setting(settings, "languages", " de_DE,de ;  en-US  en ", why));
        CHECK(settings.languages == "de-DE, de, en-US, en");
        CHECK(set_setting(settings, "languages", "", why));
        CHECK(settings.languages.empty());
        CHECK(!set_setting(settings, "languages", "german, en", why));
        CHECK(!set_setting(settings, "languages", "en, <b>", why));
        CHECK(!set_setting(settings, "languages", "e", why));
        CHECK(settings.languages.empty());
        std::optional<Settings> const read = parse_settings("{ \"languages\": \"fr-CA, fr\" }");
        CHECK(read && read->languages == "fr-CA, fr");

        using Tags = std::vector<std::string>;
        CHECK(net::parse_language_list("de-DE, de, de, en") == (Tags { "de-DE", "de", "en" }));
        CHECK(net::parse_language_list("zh-Hant-TW") == (Tags { "zh-Hant-TW" }));
        CHECK(net::parse_language_list("1x, -en, en-, e, english, en--US").empty());
        CHECK(net::parse_language_list("a1, b2, c3, aa, bb, cc, dd, ee, ff, gg, hh, ii, jj, kk").size() == 10);
        CHECK(net::languages_for_locale("de_DE.UTF-8") == (Tags { "de-DE", "de", "en-US", "en" }));
        CHECK(net::languages_for_locale("en_US.UTF-8") == (Tags { "en-US", "en" }));
        CHECK(net::languages_for_locale("pt_BR@latin") == (Tags { "pt-BR", "pt", "en-US", "en" }));
        CHECK(net::languages_for_locale("C") == (Tags { "en-US", "en" }));
        CHECK(net::languages_for_locale("") == (Tags { "en-US", "en" }));

        CHECK(net::languages() == (Tags { "en-US", "en" }));
        CHECK(net::accept_language() == "en-US,en;q=0.5");
        net::set_languages({ "de-DE", "de", "en-US", "en" });
        CHECK(net::accept_language() == "de-DE,de;q=0.8,en-US;q=0.5,en;q=0.3");
        net::set_languages({ "fr" });
        CHECK(net::accept_language() == "fr");
        net::set_languages({});
        CHECK(net::accept_language() == "en-US,en;q=0.5");
    }

    // In words.
    {
        CHECK(history_days_words(0) == "Do not keep history");
        CHECK(history_days_words(7) == "1 week");
        CHECK(history_days_words(90) == "90 days");
        CHECK(history_days_words(365) == "1 year");
        CHECK(history_days_words(730) == "2 years");
        bool default_offered = false;
        for (int const percent : zoom_choices())
            default_offered = default_offered || percent == 100;
        CHECK(default_offered);
    }

    // What an address of the page asks.
    {
        SettingsRequest const plain = settings_request_of(std::nullopt);
        CHECK(plain.section == "general" && !plain.acts());
        CHECK(settings_view_address(plain) == "about:settings");
        SettingsRequest const section = settings_request_of(std::string("section=privacy"));
        CHECK(section.section == "privacy" && !section.acts());
        CHECK(settings_view_address(section) == "about:settings?section=privacy");
        CHECK(settings_request_of(std::string("section=nowhere")).section == "general");
        SettingsRequest const set = settings_request_of(std::string("section=search&set=preconnect&to=off"));
        CHECK(set.acts() && set.set == std::optional<std::string>("preconnect") && set.to == "off");
        CHECK(settings_view_address(set) == "about:settings?section=search");
        SettingsRequest const searched = settings_request_of(std::string("q=+zoom+level+&set=default-zoom&to=110"));
        CHECK(searched.search == "zoom level" && searched.acts());
        CHECK(settings_view_address(searched) == "about:settings?q=" + encode_query_value("zoom level"));
        // What takes something away is asked twice.
        CHECK(!settings_request_of(std::string("theme-remove=Sample")).acts());
        CHECK(settings_request_of(std::string("theme-remove=Sample&sure=1")).acts());
        CHECK(!settings_request_of(std::string("container-remove=Work")).acts());
        CHECK(settings_request_of(std::string("container-remove=Work&sure=1")).acts());
        CHECK(settings_request_of(std::string("reset=default-zoom")).acts());
        CHECK(settings_request_of(std::string("notify=https%3A%2F%2Fa.example&to=block")).notify_to == "block");
        CHECK(!settings_request_of(std::string("container-add=+++")).acts());
        CHECK(!settings_request_of(std::string("engine-url=")).acts());
        CHECK(is_hex_color("#3b82f6") && is_hex_color("#ABCDEF"));
        CHECK(!is_hex_color("3b82f6") && !is_hex_color("#3b82f") && !is_hex_color("#3b82fg") && !is_hex_color("#3b82f6;"));
        for (std::string_view const color : container_colors())
            CHECK(is_hex_color(color));
    }

    // The page: a section at a time, with what the settings hold marked.
    {
        SettingsPageContent content;
        content.view = settings_request_of(std::nullopt);
        content.version = "9.9";
        content.downloads_folder = "/home/reader/Downloads";
        std::string const general = settings_page(content);
        CHECK(holds(general, "<title>Settings</title>"));
        CHECK(holds(general, "When Sashfold starts"));
        CHECK(holds(general, "<b>Open the tabs from last time</b>"));
        CHECK(holds(general, "href=\"about:settings?set=startup&amp;to=home\""));
        CHECK(holds(general, "<b>100%</b>"));
        CHECK(holds(general, "href=\"about:settings?set=default-zoom&amp;to=125\""));
        CHECK(holds(general, "This is Sashfold 9.9."));
        CHECK(holds(general, "Files go to /home/reader/Downloads."));
        CHECK(!holds(general, "Tell sites not to sell")); // another section's
        CHECK(!holds(general, ">Reset<")); // nothing is changed yet

        content.view = settings_request_of(std::string("section=privacy"));
        content.settings.global_privacy_control = false;
        content.settings.history_days = 30;
        content.filter_lists = { { "easylist", 40000 }, { "easyprivacy", 20000 } };
        std::string const privacy = settings_page(content);
        CHECK(holds(privacy, "Tell sites not to sell or share my data"));
        CHECK(holds(privacy, "href=\"about:settings?section=privacy&amp;set=global-privacy-control&amp;to=on\""));
        CHECK(holds(privacy, "aria-checked=\"false\" aria-label=\"Tell sites not to sell or share my data\""));
        CHECK(holds(privacy, "href=\"about:settings?section=privacy&amp;reset=global-privacy-control\""));
        CHECK(holds(privacy, "<b>30 days</b>"));
        CHECK(holds(privacy, "2 lists with 60000 rules: easylist, easyprivacy."));
        CHECK(holds(privacy, "about:history?view=clear"));
        CHECK(!holds(privacy, "When Sashfold starts"));
    }

    // A search looks through every section, and says where each answer is.
    {
        SettingsPageContent content;
        content.view = settings_request_of(std::string("q=ZOOM"));
        content.zoom_sites = { { "example.org", 150 } };
        std::string const found = settings_page(content);
        CHECK(holds(found, "Pages start at"));
        CHECK(holds(found, "General \xE2\x80\xBA Zoom"));
        CHECK(holds(found, "Sites \xE2\x80\xBA Zoom"));
        CHECK(holds(found, "Shown at 150%."));
        CHECK(!holds(found, "Home page"));
        CHECK(holds(found, "href=\"about:settings?q=ZOOM&amp;set=default-zoom&amp;to=110\"")); // the search is kept
        content.view = settings_request_of(std::string("q=no+setting+says+this"));
        std::string const none = settings_page(content);
        CHECK(holds(none, "0 settings found"));
        CHECK(holds(none, "No setting's name or description holds those words."));
    }

    // Nothing a stranger named reaches the markup as markup: a theme's
    // name, a site, a container, a folder, the words searched for.
    {
        std::string const bad = "<script>alert(1)</script>\"'&";
        SettingsPageContent content;
        content.notice = bad;
        content.downloads_folder = bad;
        content.settings.home_page = bad;
        content.settings.downloads_folder = bad;
        content.settings.search_name = bad;
        content.settings.search_url = "https://search.example/?q=%s&x=" + bad;
        content.themes = { { bad, bad, false, true }, { "Plain", "Comes with Sashfold", true, false } };
        content.notification_sites = { { bad, true } };
        content.zoom_sites = { { bad, 150 } };
        content.containers = { { bad, bad } };
        content.spelling_available = true;
        content.spelling_language = bad;
        content.spelling_languages = { bad, "en_US" };
        content.filter_lists = { { bad, 1 } };
        content.filter_folder = bad;
        content.profile_folder = bad;
        content.newer_version = bad;
        content.version = bad;
        for (std::string_view const section : { "general", "appearance", "search", "privacy", "sites", "containers", "profile" }) {
            content.view = settings_request_of("section=" + std::string(section) + "&theme-remove=" + encode_query_value(bad)
                + "&container-remove=" + encode_query_value(bad));
            std::string const page = settings_page(content);
            CHECK(!holds(page, "<script>alert"));
            CHECK(!holds(page, "alert(1)</script>"));
        }
        content.view = settings_request_of("q=" + encode_query_value(bad));
        CHECK(!holds(settings_page(content), "<script>alert"));
        // A container's color that is no color is not written into a style.
        content.view = settings_request_of(std::string("section=containers"));
        content.containers = { { "Odd", "red; background: url(x)" } };
        CHECK(!holds(settings_page(content), "url(x)"));
    }

    // The themes: the one in use is marked, the reader's own can go — asked
    // twice — and the ones a build ships cannot.
    {
        SettingsPageContent content;
        content.view = settings_request_of(std::string("section=appearance"));
        content.themes = { { "Shipped", "Comes with Sashfold", true, false }, { "Mine", "Your own", false, true } };
        std::string const page = settings_page(content);
        CHECK(holds(page, "href=\"about:settings?section=appearance&amp;theme=Mine\""));
        CHECK(holds(page, "href=\"about:settings?section=appearance&amp;theme-remove=Mine\""));
        CHECK(!holds(page, "theme-remove=Shipped"));
        CHECK(!holds(page, "theme=Shipped")); // in use already
        content.view = settings_request_of(std::string("section=appearance&theme-remove=Mine"));
        std::string const asked = settings_page(content);
        CHECK(holds(asked, "Remove this theme and its files?"));
        CHECK(holds(asked, "theme-remove=Mine&amp;sure=1"));
    }

    // The settings added to the page's later sections: each holds what it
    // can have and nothing else, and reads back from the file.
    {
        Settings changed;
        std::string why;
        for (std::string_view const key : { "home-button", "open-tabs-in-front", "ctrl-tab-recent", "ask-where-to-save", "https-only",
                 "keep-certificate-exceptions" })
            CHECK(set_setting(changed, key, "on", why));
        CHECK(set_setting(changed, "open-pdfs", "off", why));
        CHECK(set_setting(changed, "page-colors", "dark", why));
        CHECK(set_setting(changed, "reduced-motion", "on", why));
        CHECK(set_setting(changed, "font-default", "sans-serif", why));
        CHECK(set_setting(changed, "font-size", "20", why));
        CHECK(set_setting(changed, "font-size-minimum", "12", why));
        CHECK(set_setting(changed, "font-serif", "Noto Serif", why));
        CHECK(set_setting(changed, "font-sans-serif", " Noto Sans ", why));
        CHECK(set_setting(changed, "font-monospace", "DejaVu Sans Mono", why));
        CHECK(changed.home_button && changed.open_tabs_in_front && changed.ctrl_tab_recent && changed.ask_where_to_save && changed.https_only
            && changed.keep_certificate_exceptions && !changed.open_pdfs);
        CHECK(changed.page_colors == Settings::Colors::Dark && changed.reduced_motion == Settings::Motion::Reduced);
        CHECK(changed.font_size == 20 && changed.font_size_minimum == 12 && changed.font_default == "sans-serif");
        CHECK(changed.font_sans_serif == "Noto Sans"); // trimmed
        std::string const text = settings_json(changed);
        CHECK(holds(text, "\"page-colors\": \"dark\""));
        CHECK(holds(text, "\"reduced-motion\": \"on\""));
        CHECK(holds(text, "\"font-size\": 20"));
        CHECK(holds(text, "\"font-size-minimum\": 12"));
        CHECK(holds(text, "\"https-only\": true"));
        CHECK(holds(text, "\"open-pdfs\": false"));
        std::optional<Settings> const back = parse_settings(text);
        CHECK(back && *back == changed);
        // A new profile: light or dark as the system is, motion as the
        // system is, 16 px serif text with no smallest size, PDFs shown.
        Settings const fresh;
        CHECK(setting_text(fresh, "page-colors") == std::optional<std::string>("auto"));
        CHECK(setting_text(fresh, "reduced-motion") == std::optional<std::string>("auto"));
        CHECK(setting_text(fresh, "font-size") == std::optional<std::string>("16"));
        CHECK(setting_text(fresh, "font-size-minimum") == std::optional<std::string>("0"));
        CHECK(setting_text(fresh, "font-default") == std::optional<std::string>("serif"));
        CHECK(setting_text(fresh, "open-pdfs") == std::optional<std::string>("on"));
        CHECK(setting_text(fresh, "https-only") == std::optional<std::string>("off"));

        Settings const before = changed;
        CHECK(!set_setting(changed, "page-colors", "sepia", why));
        CHECK(!set_setting(changed, "reduced-motion", "true", why));
        CHECK(!set_setting(changed, "font-default", "monospace", why));
        CHECK(!set_setting(changed, "font-size", "19", why));
        CHECK(!set_setting(changed, "font-size", "400", why));
        CHECK(!set_setting(changed, "font-size-minimum", "8", why));
        CHECK(!set_setting(changed, "font-serif", "a;b", why));
        CHECK(!set_setting(changed, "font-serif", "x{y}", why));
        CHECK(!set_setting(changed, "font-serif", std::string("a\nb"), why));
        CHECK(!set_setting(changed, "https-only", "yes", why));
        CHECK(changed == before);
        // What the file holds that no such setting can have leaves it as a
        // new profile has it.
        std::optional<Settings> const odd = parse_settings(
            "{ \"page-colors\": \"sepia\", \"font-size\": 19, \"font-size-minimum\": \"big\", \"reduced-motion\": true, \"https-only\": \"on\" }");
        CHECK(odd && odd->page_colors == Settings::Colors::Auto && odd->font_size == 16 && odd->font_size_minimum == 0
            && odd->reduced_motion == Settings::Motion::Auto && !odd->https_only);
    }

    // Several home pages: written with | between them, kept one | apart, each
    // an address without spaces; none of them empty.
    {
        Settings settings;
        std::string why;
        CHECK(set_setting(settings, "home-page", " https://a.example/ | https://b.example/x ||", why));
        CHECK(settings.home_page == "https://a.example/|https://b.example/x");
        std::vector<std::string> const pages = home_pages(settings.home_page);
        CHECK(pages.size() == 2 && pages[0] == "https://a.example/" && pages[1] == "https://b.example/x");
        CHECK(home_pages("").empty());
        CHECK(home_pages(" | ").empty());
        CHECK(!set_setting(settings, "home-page", "https://a.example/|two words", why));
        CHECK(settings.home_page == "https://a.example/|https://b.example/x");
        std::string many;
        for (int i = 0; i < 21; ++i)
            many += (i ? "|" : "") + std::string("https://example.org/") + std::to_string(i);
        CHECK(!set_setting(settings, "home-page", many, why));
    }

    // The rows for them are on the page, in their sections, each with the
    // address that sets it.
    {
        SettingsPageContent content;
        content.view = settings_request_of(std::string("section=appearance"));
        content.system_dark = true;
        std::string const looks = settings_page(content);
        CHECK(holds(looks, "Show pages"));
        CHECK(holds(looks, "which is dark now"));
        CHECK(holds(looks, "href=\"about:settings?section=appearance&amp;set=page-colors&amp;to=dark\""));
        CHECK(holds(looks, "href=\"about:settings?section=appearance&amp;set=reduced-motion&amp;to=on\""));
        CHECK(holds(looks, "href=\"about:settings?section=appearance&amp;set=font-size&amp;to=20\""));
        CHECK(holds(looks, "href=\"about:settings?section=appearance&amp;set=font-size-minimum&amp;to=12\""));
        CHECK(holds(looks, "Fixed-width font"));
        content.view = settings_request_of(std::string("section=privacy"));
        content.certificate_exceptions = 2;
        std::string const privacy = settings_page(content);
        CHECK(holds(privacy, "Use HTTPS everywhere"));
        CHECK(holds(privacy, "href=\"about:settings?section=privacy&amp;set=https-only&amp;to=on\""));
        CHECK(holds(privacy, "2 are in force now"));
        content.view = settings_request_of(std::string());
        std::string const general = settings_page(content);
        CHECK(holds(general, "Show a Home button on the toolbar"));
        CHECK(holds(general, "href=\"about:settings?home=open\""));
        CHECK(holds(general, "Ask where to save each file"));
        CHECK(holds(general, "Open PDFs in Sashfold"));
        CHECK(holds(general, "Ctrl+Tab goes through tabs by recent use"));
        // What an address of the page asks: the open pages as home pages.
        CHECK(settings_request_of(std::string("home=open")).acts());
        CHECK(settings_request_of(std::string("home=take&to=a%7Cb")).to == "a|b");
        CHECK(!settings_request_of(std::string("home=everything")).acts());
        // And the sites' other answers are listed, each leading to its page.
        content.view = settings_request_of(std::string("section=sites"));
        content.site_answers = { { "https://example.org", "Pop-ups allowed" }, { "<b>bad</b>", "<i>x</i>" } };
        std::string const sites = settings_page(content);
        CHECK(holds(sites, "Pop-ups allowed."));
        CHECK(holds(sites, "href=\"about:site?site=https%3A%2F%2Fexample.org\""));
        CHECK(!holds(sites, "<b>bad</b>"));
        CHECK(!holds(sites, "<i>x</i>"));
    }

    return sashfold::test::report("settings");
}
