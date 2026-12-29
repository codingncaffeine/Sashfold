#include "Test.h"

#include "core/Json.h"
#include "net/Http.h"
#include "ui/InternalPages.h"
#include "ui/Settings.h"
#include "ui/WorldClocks.h"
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

    // The proxy: its six settings, what each can hold, what the network is
    // given for them, and the rows the page shows for each way of setting it.
    {
        Settings const fresh;
        CHECK(holds(settings_json(fresh), "\"proxy\": \"system\""));
        CHECK(holds(settings_json(fresh), "\"proxy-http\": \"\""));
        Settings set;
        std::string why;
        CHECK(set_setting(set, "proxy", "manual", why));
        CHECK(set_setting(set, "proxy-http", "  web.test:3128 ", why));
        CHECK(set_setting(set, "proxy-https", "https://secure.test", why));
        CHECK(set_setting(set, "proxy-socks", "socks.test:1080", why));
        CHECK(set_setting(set, "proxy-bypass", "example.com, *.inside.test ;10.0.0.0/8", why));
        CHECK(set_setting(set, "proxy-script", "https://example.com/proxy.pac", why));
        CHECK_EQ(set.proxy_http, std::string("web.test:3128"));
        CHECK_EQ(*setting_text(set, "proxy"), std::string("manual"));
        CHECK_EQ(*setting_text(set, "proxy-socks"), std::string("socks.test:1080"));
        // What a setting cannot hold is refused, in words, and nothing changes.
        Settings const before = set;
        for (auto const& [key, value] : std::vector<std::pair<std::string, std::string>> { { "proxy", "sometimes" }, { "proxy-http", "ftp://old.test" },
                 { "proxy-http", "web.test:99999" }, { "proxy-https", "two words:80" }, { "proxy-socks", "direct://" },
                 { "proxy-script", "proxy.pac" }, { "proxy-script", "file:///etc/proxy.pac" }, { "proxy-bypass", std::string(2001, 'a') } }) {
            why.clear();
            CHECK(!set_setting(set, key, value, why));
            CHECK(!why.empty());
        }
        CHECK(set == before);
        CHECK(!set_setting(set, "proxy", "sometimes", why));
        CHECK_EQ(why, std::string("The proxy is none, the system's, the servers named here, or a proxy script."));
        // Kept in the file and read back.
        std::optional<Settings> const back = parse_settings(settings_json(set));
        CHECK(back && *back == set);
        CHECK(holds(settings_json(set), "\"proxy-bypass\": \"example.com, *.inside.test ;10.0.0.0/8\""));

        // What the network is given.
        net::ProxyConfig system;
        system.mode = net::ProxyConfig::Mode::Manual;
        system.http = net::parse_proxy_address("system.test:8080");
        net::ProxyConfig const by_hand = proxy_config_of(set, system);
        CHECK(by_hand.mode == net::ProxyConfig::Mode::Manual);
        CHECK(by_hand.http && by_hand.http->key() == "http://web.test:3128");
        CHECK(by_hand.https && by_hand.https->key() == "https://secure.test:443");
        CHECK(by_hand.fallback && by_hand.fallback->key() == "socks5://socks.test:1080"); // SOCKS 5 unless it says otherwise
        CHECK_EQ(by_hand.bypass.size(), std::size_t { 3 });
        CHECK_EQ(by_hand.bypass.size() == 3 ? by_hand.bypass[1] : std::string(), std::string("*.inside.test"));
        CHECK(by_hand.script_url.empty()); // the script's address is kept, and not in use
        CHECK(set_setting(set, "proxy", "system", why));
        CHECK(proxy_config_of(set, system) == system);
        CHECK(proxy_config_of(set, net::ProxyConfig {}).mode == net::ProxyConfig::Mode::Direct);
        CHECK(set_setting(set, "proxy", "none", why));
        CHECK(proxy_config_of(set, system).mode == net::ProxyConfig::Mode::Direct);
        CHECK(set_setting(set, "proxy", "script", why));
        CHECK(proxy_config_of(set, system).mode == net::ProxyConfig::Mode::Script);
        CHECK_EQ(proxy_config_of(set, system).script_url, std::string("https://example.com/proxy.pac"));
        CHECK(!proxy_config_of(set, system).http); // and the servers named by hand are not
        // Set by hand with no server named, or to a script with no address, is no proxy.
        Settings empty;
        CHECK(set_setting(empty, "proxy", "manual", why));
        CHECK(proxy_config_of(empty, system).mode == net::ProxyConfig::Mode::Direct);
        CHECK(set_setting(empty, "proxy", "script", why));
        CHECK(proxy_config_of(empty, system).mode == net::ProxyConfig::Mode::Direct);

        // The page: one row to choose with, and the rows of what was chosen.
        SettingsPageContent content;
        content.view = settings_request_of(std::string("section=general"));
        std::string page = settings_page(content);
        CHECK(holds(page, ">Network<"));
        CHECK(holds(page, "href=\"about:settings?set=proxy&amp;to=manual\""));
        CHECK(holds(page, "<b>Use the system&#39;s</b>") || holds(page, "<b>Use the system's</b>"));
        CHECK(holds(page, "The system&#39;s proxy variables (http_proxy, https_proxy, all_proxy) name none, so sites are reached directly.")
            || holds(page, "The system's proxy variables (http_proxy, https_proxy, all_proxy) name none, so sites are reached directly."));
        CHECK(!holds(page, "name=\"set\" value=\"proxy-http\""));
        content.system_proxy = "http://system.test:8080 for http";
        CHECK(holds(settings_page(content), "Your system&#39;s: http://system.test:8080 for http.")
            || holds(settings_page(content), "Your system's: http://system.test:8080 for http."));
        content.proxy_overridden = true;
        page = settings_page(content);
        CHECK(holds(page, "Sashfold was started with its own proxy setting, which is in use until it is closed."));
        CHECK(!holds(page, "system.test")); // what is not in use is not said to be
        content.proxy_overridden = false;
        content.settings.proxy = Settings::Proxy::Manual;
        content.settings.proxy_http = "web.test:3128\"><script>x</script>";
        page = settings_page(content);
        for (std::string_view const key : { "proxy-http", "proxy-https", "proxy-socks", "proxy-bypass" })
            CHECK(holds(page, "name=\"set\" value=\"" + std::string(key) + "\""));
        CHECK(!holds(page, "name=\"set\" value=\"proxy-script\""));
        CHECK(!holds(page, "<script>x</script>"));
        content.settings.proxy = Settings::Proxy::Script;
        page = settings_page(content);
        CHECK(holds(page, "name=\"set\" value=\"proxy-script\""));
        CHECK(!holds(page, "name=\"set\" value=\"proxy-http\""));
        // And a search for it finds it.
        content.view = settings_request_of(std::string("q=socks"));
        content.settings.proxy = Settings::Proxy::Manual;
        CHECK(holds(settings_page(content), "SOCKS proxy"));
    }

    // The new-tab page as its own cog sets it: the settings that are the
    // page's to change, and what the page is drawn as for each.
    {
        Settings const fresh;
        CHECK(holds(settings_json(fresh), "\"new-tab-clock\": \"digital\""));
        CHECK(holds(settings_json(fresh), "\"new-tab-year\": false"));
        Settings set;
        std::string why;
        CHECK(set_setting(set, "new-tab-clock", "analog", why));
        CHECK(set_setting(set, "new-tab-clock-12h", "on", why));
        CHECK(set_setting(set, "new-tab-greeting", "off", why));
        CHECK(set_setting(set, "new-tab-year", "on", why));
        CHECK(set.new_tab_clock == Settings::NewTabClock::Analog && set.new_tab_clock_12h && !set.new_tab_greeting && set.new_tab_year);
        CHECK(!set_setting(set, "new-tab-clock", "sundial", why));
        CHECK_EQ(why, std::string("The new-tab page's clock shows the time in figures, as a clock face, or not at all."));
        CHECK(!set_setting(set, "new-tab-day", "sometimes", why));
        std::optional<Settings> const back = parse_settings(settings_json(set));
        CHECK(back && *back == set);
        // Only these are the page's own: not what a new tab opens on, and
        // nothing else the settings hold.
        CHECK(is_new_tab_setting("new-tab-clock"));
        CHECK(is_new_tab_setting("new-tab-year"));
        CHECK(!is_new_tab_setting("new-tab"));
        CHECK(!is_new_tab_setting("new-tab-nonsense"));

        // Its wallpaper: the kind, which of Sashfold's own, the reader's
        // picture and folder. A new profile takes the default kind and a
        // different one of Sashfold's for every tab.
        CHECK(holds(settings_json(fresh), "\"new-tab-wallpaper\": \"default\""));
        CHECK(holds(settings_json(fresh), "\"new-tab-wallpaper-sashfold\": \"shuffle\""));
        CHECK(holds(settings_json(fresh), "\"new-tab-wallpaper-picture\": \"\""));
        Settings walls;
        for (std::string_view const kind : { "sashfold", "picture", "folder", "none", "default" }) {
            CHECK(set_setting(walls, "new-tab-wallpaper", kind, why));
            CHECK_EQ(setting_text(walls, "new-tab-wallpaper").value_or("?"), std::string(kind));
        }
        CHECK(!set_setting(walls, "new-tab-wallpaper", "tiles", why));
        CHECK_EQ(why, std::string("The new-tab page's wallpaper is the default, one of Sashfold's, a picture of yours, a folder of yours, or none."));
        CHECK(set_setting(walls, "new-tab-wallpaper-sashfold", "bluebird-03", why));
        CHECK_EQ(walls.new_tab_wallpaper_sashfold, std::string("bluebird-03"));
        // (A name is a file's without its ending: nothing that could be a path.)
        for (std::string_view const bad : { "", "../secrets", "a/b", "Blue Bird", "a.png" })
            CHECK(!set_setting(walls, "new-tab-wallpaper-sashfold", bad, why));
        CHECK_EQ(walls.new_tab_wallpaper_sashfold, std::string("bluebird-03"));
        CHECK(set_setting(walls, "new-tab-wallpaper-picture", "  /home/reader/Pictures/a cat.gif ", why));
        CHECK_EQ(walls.new_tab_wallpaper_picture, std::string("/home/reader/Pictures/a cat.gif"));
        CHECK(set_setting(walls, "new-tab-wallpaper-folder", "/home/reader/Pictures", why));
        CHECK(!set_setting(walls, "new-tab-wallpaper-folder", "/home/reader/\x01", why));
        CHECK_EQ(why, std::string("That is not a folder's path."));
        CHECK(set_setting(walls, "new-tab-wallpaper-picture", "", why)); // none chosen again
        CHECK(set_setting(walls, "new-tab-wallpaper", "folder", why));
        std::optional<Settings> const walls_back = parse_settings(settings_json(walls));
        CHECK(walls_back && *walls_back == walls);
        CHECK(is_new_tab_setting("new-tab-wallpaper"));
        CHECK(is_new_tab_setting("new-tab-wallpaper-folder"));

        // Its clocks for other places: what a reader's words mean as a time
        // zone, the setting that lists the clocks, and what each says.
        CHECK_EQ(find_time_zone("tokyo").zone.value_or("?"), std::string("Asia/Tokyo"));
        CHECK_EQ(find_time_zone("  New York ").zone.value_or("?"), std::string("America/New_York"));
        CHECK_EQ(find_time_zone("europe/paris").zone.value_or("?"), std::string("Europe/Paris"));
        CHECK_EQ(find_time_zone("america/new york").zone.value_or("?"), std::string("America/New_York"));
        CHECK_EQ(find_time_zone("Mumbai").zone.value_or("?"), std::string("Asia/Kolkata"));
        CHECK_EQ(find_time_zone("san francisco").zone.value_or("?"), std::string("America/Los_Angeles"));
        CHECK_EQ(find_time_zone("St. Louis").zone.value_or("?"), std::string("America/Chicago"));
        // (Another name the database keeps for a zone is a zone to the reader,
        // called what they asked for.)
        CHECK_EQ(find_time_zone("Saigon").zone.value_or("?"), std::string("Asia/Saigon"));
        CHECK_EQ(label_of(WorldClock { "Asia/Saigon", "" }), std::string("Saigon"));
        // (The beginning of a place's name, when only one begins so.)
        CHECK_EQ(find_time_zone("reykj").zone.value_or("?"), std::string("Atlantic/Reykjavik"));
        CHECK(find_time_zone("UTC").zone.has_value());
        ZoneAnswer const nowhere = find_time_zone("Atlantis");
        CHECK(!nowhere.zone && nowhere.near.empty());
        ZoneAnswer const several = find_time_zone("san");
        CHECK(!several.zone && several.near.size() >= 2 && several.near.size() <= 6);
        CHECK(!find_time_zone("").zone && !find_time_zone("../../etc/passwd").zone);
        // Every large city filed under another's zone names a zone that is there.
        for (std::string_view const city : { "abu dhabi", "beijing", "boston", "cape town", "delhi", "frankfurt", "geneva", "montreal",
                 "osaka", "rio de janeiro", "seattle", "tel aviv", "washington dc", "wellington" }) {
            std::optional<std::string> const zone = find_time_zone(city).zone;
            CHECK(zone.has_value());
            if (zone)
                CHECK(world_clock_time(*zone, 1767631280, 2026, 1, 5).has_value());
        }

        std::vector<WorldClock> const listed = world_clocks_of("asia/tokyo=Home | Europe/London|Nowhere/Land|Asia/Kolkata=a=b");
        CHECK_EQ(listed.size(), std::size_t { 3 });
        if (listed.size() == 3) {
            CHECK(listed[0] == (WorldClock { "Asia/Tokyo", "Home" }));
            CHECK(listed[1] == (WorldClock { "Europe/London", "" }));
            CHECK(listed[2] == (WorldClock { "Asia/Kolkata", "a=b" }));
            CHECK_EQ(label_of(listed[0]), std::string("Home"));
            CHECK_EQ(label_of(listed[1]), std::string("London"));
        }
        CHECK_EQ(world_clocks_text(listed), std::string("Asia/Tokyo=Home|Europe/London|Asia/Kolkata=a=b"));
        CHECK_EQ(place_of("America/Argentina/Buenos_Aires"), std::string("Buenos Aires"));
        CHECK_EQ(world_clocks_of("UTC|UTC|UTC|UTC|UTC|UTC").size(), max_world_clocks);
        Settings clocks;
        CHECK(set_setting(clocks, "new-tab-world-clocks", "asia/tokyo=Home|europe/london", why));
        CHECK_EQ(clocks.new_tab_world_clocks, std::string("Asia/Tokyo=Home|Europe/London"));
        CHECK(!set_setting(clocks, "new-tab-world-clocks", "Asia/Tokyo|Moon/Tranquility", why));
        CHECK_EQ(why, std::string("\"Moon/Tranquility\" is not a time zone. Write one as Europe/Paris or Asia/Tokyo."));
        CHECK(!set_setting(clocks, "new-tab-world-clocks", "UTC|UTC|UTC|UTC|UTC", why));
        CHECK_EQ(why, std::string("The new-tab page shows four clocks for other places at most."));
        CHECK(!set_setting(clocks, "new-tab-world-clocks", "UTC=a name that goes on and on and on, well past forty letters", why));
        CHECK_EQ(clocks.new_tab_world_clocks, std::string("Asia/Tokyo=Home|Europe/London"));
        std::optional<Settings> const clocks_back = parse_settings(settings_json(clocks));
        CHECK(clocks_back && *clocks_back == clocks);
        CHECK(set_setting(clocks, "new-tab-world-clocks", "", why));
        CHECK(is_new_tab_setting("new-tab-world-clocks"));

        // 2026-01-05 16:41:20 UTC, read by someone whose own date is the 5th.
        auto const says = [](std::string const& zone, std::int64_t moment, int year, int month, int day) {
            std::optional<WorldClockTime> const time = world_clock_time(zone, moment, year, month, day);
            return time ? std::to_string(time->hour) + ":" + std::to_string(time->minute) + " " + std::to_string(time->day_offset) : std::string("none");
        };
        CHECK_EQ(says("Europe/London", 1767631280, 2026, 1, 5), std::string("16:41 0"));
        CHECK_EQ(says("Asia/Tokyo", 1767631280, 2026, 1, 5), std::string("1:41 1"));
        CHECK_EQ(says("Asia/Kolkata", 1767631280, 2026, 1, 5), std::string("22:11 0"));
        CHECK_EQ(says("Pacific/Honolulu", 1767631280, 2026, 1, 5), std::string("6:41 0"));
        CHECK_EQ(says("America/New_York", 1767631280, 2026, 1, 5), std::string("11:41 0"));
        // (Read from where it is already the 6th, Honolulu is a day behind.)
        CHECK_EQ(says("Pacific/Honolulu", 1767631280, 2026, 1, 6), std::string("6:41 -1"));
        // (In July New York keeps daylight time: four hours behind, not five.)
        CHECK_EQ(says("America/New_York", 1782907200, 2026, 7, 1), std::string("8:0 0"));
        CHECK_EQ(says("Moon/Tranquility", 1767631280, 2026, 1, 5), std::string("none"));
        CHECK(!is_new_tab_setting("proxy"));
        CHECK(!is_new_tab_setting("home-page"));

        // As a new profile has it: the time in figures, the greeting, the
        // date, and a cog that opens the panel.
        NewTabPage page;
        page.hour = 9;
        page.minute = 41;
        page.date = "Monday, January 5";
        std::string html = new_tab_page(page);
        CHECK(holds(html, "<div class=clock id=clock>09:41</div>"));
        CHECK(holds(html, "<div class=greeting id=greeting>Good morning</div>"));
        CHECK(holds(html, "<div class=date>Monday, January 5</div>"));
        CHECK(holds(html, "href=\"about:newtab?customize=1\" aria-label=\"Customize this page\""));
        CHECK(!holds(html, "class=panel"));
        CHECK(!holds(html, "class=face"));
        // Twelve hours, with AM and PM: midnight and noon are twelve.
        page.twelve_hour = true;
        CHECK(holds(new_tab_page(page), "id=clock>9:41 AM<"));
        page.hour = 0;
        page.minute = 5;
        CHECK(holds(new_tab_page(page), "id=clock>12:05 AM<"));
        page.hour = 12;
        page.minute = 0;
        CHECK(holds(new_tab_page(page), "id=clock>12:00 PM<"));
        page.hour = 15;
        page.minute = 7;
        CHECK(holds(new_tab_page(page), "id=clock>3:07 PM<"));
        // A face with hands: a mark for each hour, and the hands where the
        // time has them (an hour is thirty degrees, a minute six, and a
        // minute moves the hour hand half a degree).
        page.clock = NewTabPage::Clock::Analog;
        page.hour = 9;
        page.minute = 41;
        html = new_tab_page(page);
        CHECK(holds(html, "<div class=face role=img aria-label=\"9:41 AM\">"));
        CHECK(holds(html, "id=hh style=\"transform: rotate(290.5deg)\""));
        CHECK(holds(html, "id=mh style=\"transform: rotate(246deg)\""));
        std::size_t marks = 0;
        for (std::size_t at = html.find("<div class=\"mark"); at != std::string::npos; at = html.find("<div class=\"mark", at + 1))
            ++marks;
        CHECK_EQ(marks, std::size_t { 12 });
        CHECK(!holds(html, "id=clock"));
        page.hour = 21;
        page.minute = 0;
        CHECK(holds(new_tab_page(page), "id=hh style=\"transform: rotate(270.0deg)\""));
        // No clock, no greeting, no date: none of them is there.
        page.clock = NewTabPage::Clock::None;
        page.greeting = false;
        page.date.clear();
        html = new_tab_page(page);
        CHECK(!holds(html, "id=clock") && !holds(html, "class=face") && !holds(html, "id=greeting") && !holds(html, "<div class=date>"));
        CHECK(holds(html, "class=\"cog\"")); // the cog is always there

        // The panel: each choice an address of the page's own, the one in
        // use marked; what could not be taken said, and never as markup.
        page = NewTabPage {};
        page.customizing = true;
        page.notice = "<b>no</b>";
        html = new_tab_page(page);
        CHECK(holds(html, "<div class=panel role=dialog aria-label=\"Customize this page\">"));
        CHECK(holds(html, "<b>Digital</b>"));
        CHECK(holds(html, "<a href=\"about:newtab?customize=1&amp;set=new-tab-clock&amp;to=analog\">Analog</a>"));
        CHECK(holds(html, "<a href=\"about:newtab?customize=1&amp;set=new-tab-year&amp;to=on\">On</a>"));
        CHECK(holds(html, "<a href=\"about:newtab?customize=1&amp;set=new-tab-greeting&amp;to=off\">Off</a>"));
        CHECK(holds(html, "12-hour time"));
        CHECK(holds(html, "class=\"cog open\" href=\"about:newtab\"")); // open, the cog closes it
        CHECK(holds(html, "&lt;b&gt;no&lt;/b&gt;"));
        CHECK(!holds(html, "<b>no</b>"));
        // (Twelve hours is a choice of the figures alone.)
        page.clock = NewTabPage::Clock::Analog;
        CHECK(!holds(new_tab_page(page), "12-hour time"));

        // The wallpaper's part of the panel: the five kinds, and under the
        // one chosen what it has to choose from.
        page = NewTabPage {};
        page.customizing = true;
        html = new_tab_page(page);
        CHECK(holds(html, "<h3>WALLPAPER</h3>"));
        CHECK(holds(html, "<b>Default</b>"));
        CHECK(holds(html, "<a href=\"about:newtab?customize=1&amp;set=new-tab-wallpaper&amp;to=folder\">My folder</a>"));
        CHECK(holds(html, "<a href=\"about:newtab?customize=1&amp;set=new-tab-wallpaper&amp;to=none\">None</a>"));
        CHECK(!holds(html, "class=thumbs") && !holds(html, "choose="));
        // Sashfold's own: a small picture of each, the one kept marked.
        page.wallpaper = NewTabPage::Wallpaper::Sashfold;
        page.sashfold_wallpapers = { { "bluebird-01", "file:///opt/sashfold/wallpapers/bluebird-01.jpg" },
            { "bluebird-02", "file:///opt/sashfold/wallpapers/bluebird-02.jpg" } };
        page.pictures = { "file:///opt/sashfold/wallpapers/bluebird-02.jpg" };
        html = new_tab_page(page);
        CHECK(holds(html, "<b>Sashfold\xE2\x80\x99s</b>"));
        CHECK(holds(html, "<span>Shuffle</span><span class=seg><b>On</b>"));
        // (Turning the shuffle off keeps the one this tab shows.)
        CHECK(holds(html, "<a href=\"about:newtab?customize=1&amp;set=new-tab-wallpaper-sashfold&amp;to=bluebird-02\">Off</a>"));
        CHECK(holds(html, "<a href=\"about:newtab?customize=1&amp;set=new-tab-wallpaper-sashfold&amp;to=bluebird-01\" style=\"background-image: "
                          "url(&quot;file:///opt/sashfold/wallpapers/bluebird-01.jpg&quot;)\" aria-label=\"Wallpaper 1\""));
        CHECK(!holds(html, "<a class=on"));
        page.sashfold_choice = "bluebird-01";
        html = new_tab_page(page);
        CHECK(holds(html, "<a class=on href=\"about:newtab?customize=1&amp;set=new-tab-wallpaper-sashfold&amp;to=bluebird-01\""));
        CHECK(holds(html, "<a href=\"about:newtab?customize=1&amp;set=new-tab-wallpaper-sashfold&amp;to=shuffle\">On</a>"));
        page.sashfold_wallpapers.clear();
        CHECK(holds(new_tab_page(page), "wallpapers are not installed here"));
        // The reader's picture and folder: where each is, written as text,
        // the way to the chooser, and what could not be shown.
        page.wallpaper = NewTabPage::Wallpaper::Picture;
        page.wallpaper_picture = "/home/reader/<cat>.gif";
        page.wallpaper_note = "The picture is not where it was: /home/reader/<cat>.gif";
        html = new_tab_page(page);
        CHECK(holds(html, "<p class=path>/home/reader/&lt;cat&gt;.gif</p>"));
        CHECK(holds(html, "<a class=pick href=\"about:newtab?customize=1&amp;choose=picture\">"));
        CHECK(holds(html, "<p class=note>The picture is not where it was: /home/reader/&lt;cat&gt;.gif</p>"));
        CHECK(!holds(html, "<cat>"));
        page.wallpaper = NewTabPage::Wallpaper::Folder;
        page.wallpaper_folder = "/home/reader/Pictures";
        html = new_tab_page(page);
        CHECK(holds(html, "<p class=path>/home/reader/Pictures</p>"));
        CHECK(holds(html, "<a class=pick href=\"about:newtab?customize=1&amp;choose=folder\">"));
        // Clocks for other places: a row under the date, each with the
        // time there, its name and the day where that is not the reader's;
        // in the panel each can be taken away, and a form adds one.
        page = NewTabPage {};
        page.zone_clocks = { { "Home <1>", "Asia/Tokyo", 1, 41, 1 }, { "London", "Europe/London", 16, 41, 0 } };
        html = new_tab_page(page);
        CHECK(holds(html, "<div class=zt data-minutes=\"101\" data-day=\"1\">01:41</div><div class=zn>Home &lt;1&gt;</div><div class=zd>Tomorrow</div>"));
        CHECK(holds(html, "<div class=zt data-minutes=\"1001\" data-day=\"0\">16:41</div><div class=zn>London</div><div class=zd></div>"));
        page.twelve_hour = true;
        html = new_tab_page(page);
        CHECK(holds(html, ">1:41 AM</div>") && holds(html, ">4:41 PM</div>"));
        CHECK(!holds(html, "WORLD CLOCKS"));
        page.customizing = true;
        html = new_tab_page(page);
        CHECK(holds(html, "<h3>WORLD CLOCKS</h3>"));
        CHECK(holds(html, "<span>Home &lt;1&gt;<small>Asia/Tokyo</small></span><a class=plain href=\"about:newtab?customize=1&amp;clock-remove=1\""));
        CHECK(holds(html, "clock-remove=2"));
        CHECK(holds(html, "<input name=clock-add ") && holds(html, "<input name=clock-name "));
        page.zone_clocks_full = true;
        html = new_tab_page(page);
        CHECK(!holds(html, "<input name=clock-add ") && holds(html, "Four clocks at most."));
        CHECK(!holds(new_tab_page(NewTabPage {}), "class=zones"));

        // Over a wallpaper the words carry a shadow; over the theme's own
        // pictures and colors they do not.
        page = NewTabPage {};
        page.pictures = { "file:///pictures/one.png" };
        CHECK(!holds(new_tab_page(page), "text-shadow"));
        page.over_wallpaper = true;
        CHECK(holds(new_tab_page(page), ".center { text-shadow:"));
    }

    // A page that could not be had: the advice is to check the address,
    // unless what failed was a proxy on the way, which is then where the
    // reader is sent to look.
    {
        std::string const site = error_page("Sashfold can't reach example.test", "could not connect to example.test", "http://example.test/");
        CHECK(holds(site, "Check the address, then try again"));
        CHECK(!holds(site, "about:settings?q=proxy"));
        for (std::string_view const why : { "could not connect to the proxy at proxy.test:8080", "the proxy at proxy.test:8080 needs signing in to",
                 "the proxy at proxy.test:8080 refused the connection to example.test (403 Forbidden)",
                 "the SOCKS proxy at proxy.test:1080 cannot reach the host (to example.test)",
                 "TLS handshake or certificate validation failed for the proxy at proxy.test:443" }) {
            std::string const page = error_page("Sashfold can't reach example.test", why, "http://example.test/");
            CHECK(holds(page, "The problem is with the proxy, not the address."));
            CHECK(holds(page, "<a href=\"about:settings?q=proxy\">proxy settings</a>"));
            CHECK(!holds(page, "Check the address, then try again"));
        }
        // (A site whose own name has the word in it is still a site.)
        CHECK(holds(error_page("Sashfold can't reach proxy.example.test", "could not connect to proxy.example.test", "http://proxy.example.test/"),
            "Check the address, then try again"));
    }

    return sashfold::test::report("settings");
}
