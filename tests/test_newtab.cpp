#include "Test.h"

#include "core/Json.h"
#include "ui/NewTabPage.h"
#include "ui/NewTabStore.h"
#include "ui/Settings.h"

#include <string>
#include <vector>

// The new-tab page: what it is drawn as for each way it can be set, the
// panel's choices as addresses of its own, and that nothing a reader wrote
// reaches the markup unescaped; its parts as its script is given them; and
// what is kept in its widgets, held to its limits and read back from its
// file.

using namespace sashfold;
using namespace sashfold::ui;

namespace {

bool holds(std::string const& text, std::string_view part) { return text.find(part) != std::string::npos; }

std::size_t count(std::string const& text, std::string_view part)
{
    std::size_t times = 0;
    for (std::size_t at = text.find(part); at != std::string::npos; at = text.find(part, at + part.size()))
        ++times;
    return times;
}

// The page at 9:41 on Monday, January 5, 2026.
NewTabPage monday_morning()
{
    NewTabPage page;
    page.year = 2026;
    page.month = 1;
    page.day = 5;
    page.weekday = 1;
    page.hour = 9;
    page.minute = 41;
    return page;
}

std::string with(NewTabPage const& page, std::string_view section)
{
    NewTabPage open = page;
    open.customizing = true;
    open.section = section;
    return new_tab_page(open);
}

}

int main()
{
    // As a new profile has it: the time in figures, the greeting, the date,
    // and a cog that opens the panel.
    {
        NewTabPage page = monday_morning();
        std::string html = new_tab_page(page);
        CHECK(holds(html, "id=clock>09:41</div>"));
        CHECK(holds(html, "<span id=greeting>Good morning</span></div>"));
        CHECK(holds(html, "<div class=date>Monday, January 5</div>"));
        CHECK(holds(html, "<a class=cog href=\"about:newtab?customize=1\" aria-label=\"Customize this page\""));
        CHECK(!holds(html, "class=panel") && !holds(html, "class=\"face") && !holds(html, "class=card") && !holds(html, "class=zones"));
        CHECK(!holds(html, "<form")); // nor the search box, which is off
        // Twelve hours, with AM and PM: midnight and noon are twelve.
        page.set.new_tab_clock_12h = true;
        CHECK(holds(new_tab_page(page), "id=clock>9:41 AM<"));
        page.hour = 0;
        page.minute = 5;
        CHECK(holds(new_tab_page(page), "id=clock>12:05 AM<"));
        page.hour = 12;
        page.minute = 0;
        CHECK(holds(new_tab_page(page), "id=clock>12:00 PM<"));
        page.hour = 15;
        page.minute = 7;
        page.second = 9;
        CHECK(holds(new_tab_page(page), "id=clock>3:07 PM<"));
        page.set.new_tab_clock_seconds = true;
        CHECK(holds(new_tab_page(page), "id=clock>3:07:09 PM<"));
        // The reader's name after the greeting, as text.
        page.set.new_tab_name = "<Sam>";
        CHECK(holds(new_tab_page(page), "Good afternoon</span>, &lt;Sam&gt;</div>"));
    }

    // A face with hands: a mark for each hour, and the hands where the time
    // has them (an hour is thirty degrees, a minute six, and a minute moves
    // the hour hand half a degree).
    {
        NewTabPage page = monday_morning();
        page.set.new_tab_clock = Settings::NewTabClock::Analog;
        std::string html = new_tab_page(page);
        CHECK(holds(html, "role=img aria-label=\"09:41\">"));
        CHECK(holds(html, "id=hh style=\"transform: rotate(290.5deg)\""));
        CHECK(holds(html, "id=mh style=\"transform: rotate(246deg)\""));
        CHECK_EQ(count(html, "<div class=\"mark"), std::size_t { 12 });
        CHECK(!holds(html, "id=clock") && !holds(html, "id=sh"));
        page.set.new_tab_clock_face = "numerals";
        page.set.new_tab_clock_seconds = true;
        page.second = 20;
        html = new_tab_page(page);
        CHECK_EQ(count(html, "<div class=numeral"), std::size_t { 12 });
        CHECK(holds(html, "left: calc(50% + 0.00 * var(--u)); top: calc(50% + -8.60 * var(--u))\">12</div>"));
        CHECK(holds(html, "left: calc(50% + 8.60 * var(--u)); top: calc(50% + 0.00 * var(--u))\">3</div>"));
        CHECK(holds(html, "left: calc(50% + -7.45 * var(--u)); top: calc(50% + 4.30 * var(--u))\">8</div>"));
        CHECK(holds(html, "id=sh style=\"transform: rotate(120deg)\""));
        page.set.new_tab_clock_face = "minimal";
        html = new_tab_page(page);
        CHECK(!holds(html, "<div class=\"mark") && !holds(html, "<div class=numeral"));
        // No clock, no greeting, no date: none of them is there.
        page.set.new_tab_clock = Settings::NewTabClock::None;
        page.set.new_tab_greeting = page.set.new_tab_day = page.set.new_tab_date = false;
        html = new_tab_page(page);
        CHECK(!holds(html, "id=clock") && !holds(html, "id=face") && !holds(html, "id=greeting") && !holds(html, "class=date"));
        CHECK(holds(html, "class=cog")); // the cog is always there
    }

    // The date, in every way of writing it, with and without its parts.
    {
        Settings set;
        auto const date = [&set](std::string_view format) {
            set.new_tab_date_format = std::string(format);
            return new_tab_date(set, 2026, 1, 5, 1);
        };
        CHECK_EQ(date("month-first"), std::string("Monday, January 5"));
        CHECK_EQ(date("day-first"), std::string("Monday 5 January"));
        set.new_tab_year = true;
        CHECK_EQ(date("month-first"), std::string("Monday, January 5, 2026"));
        CHECK_EQ(date("day-first"), std::string("Monday 5 January 2026"));
        CHECK_EQ(date("numbers-month-first"), std::string("Monday, 1/5/2026"));
        CHECK_EQ(date("numbers-day-first"), std::string("Monday, 05/01/2026"));
        CHECK_EQ(date("iso"), std::string("Monday, 2026-01-05"));
        set.new_tab_day = false;
        CHECK_EQ(date("iso"), std::string("2026-01-05"));
        set.new_tab_date = false;
        CHECK_EQ(date("iso"), std::string("2026"));
        set.new_tab_year = false;
        CHECK_EQ(date("iso"), std::string());
    }

    // Its look: the font, the size, the place, the wallpaper's shade.
    {
        NewTabPage page = monday_morning();
        std::string html = new_tab_page(page);
        CHECK(holds(html, "--font: sans-serif; --clock-font: sans-serif; --clock-size: 96px; --clock-weight: 700"));
        CHECK(holds(html, "#stage { align-items: center; justify-content: center; text-align: center }"));
        CHECK(holds(html, "linear-gradient(160deg"));
        page.set.new_tab_font = "Noto Serif";
        page.set.new_tab_clock_size = "huge";
        page.set.new_tab_clock_weight = "light";
        page.set.new_tab_position = "bottom-left";
        html = new_tab_page(page);
        CHECK(holds(html, "--font: \"Noto Serif\", sans-serif; --clock-font: \"Noto Serif\", sans-serif; --clock-size: 184px; --clock-weight: 300"));
        CHECK(holds(html, "#stage { align-items: flex-start; justify-content: flex-end; text-align: left; padding: 56px 64px }"));
        page.set.new_tab_clock_font = "monospace";
        CHECK(holds(new_tab_page(page), "--clock-font: monospace;"));
        // Over a wallpaper the words carry a shadow; over the theme's own
        // pictures and colors they do not, nor where the reader wants none.
        page.pictures = { "file:///pictures/one.png" };
        html = new_tab_page(page);
        CHECK(!holds(html, "text-shadow: 0 1px"));
        CHECK(!holds(html, "linear-gradient(160deg")); // nobody would see it
        CHECK(holds(html, ".scrim { background-color: rgba(0, 0, 0, 0.25) }"));
        page.over_wallpaper = true;
        CHECK(holds(new_tab_page(page), "text-shadow: 0 1px 6px"));
        page.set.new_tab_shadow = false;
        page.set.new_tab_dim = 5;
        page.set.new_tab_blur = 12;
        html = new_tab_page(page);
        CHECK(!holds(html, "text-shadow: 0 1px"));
        CHECK(holds(html, "rgba(0, 0, 0, 0.05)"));
        CHECK(holds(html, ".bg { filter: blur(12px) }") && holds(html, "--spill: -24px"));
    }

    // The panel: each choice an address of the page's own, the one in use
    // marked; what could not be taken said, and never as markup.
    {
        NewTabPage page = monday_morning();
        page.notice = "<b>no</b>";
        std::string html = with(page, "clock");
        CHECK(holds(html, "<div class=panel role=dialog aria-label=\"Customize this page\">"));
        CHECK(!holds(html, "class=cog "));
        CHECK(holds(html, "<b aria-current=true>Digital</b>"));
        CHECK(holds(html, "<a href=\"about:newtab?customize=1&amp;set=new-tab-clock&amp;to=analog\">Analog</a>"));
        CHECK(holds(html, "aria-checked=false href=\"about:newtab?customize=1&amp;set=new-tab-year&amp;to=on\"><span>Year</span>"));
        CHECK(holds(html, "aria-checked=true href=\"about:newtab?customize=1&amp;set=new-tab-greeting&amp;to=off\"><span>Greet me</span>"));
        CHECK(holds(html, "12-hour time"));
        CHECK(holds(html, "<option value=day-first>Monday 5 January</option>"));
        CHECK(holds(html, "&lt;b&gt;no&lt;/b&gt;") && !holds(html, "<b>no</b>"));
        CHECK(holds(html, "href=\"about:newtab?customize=1&amp;restore=1\""));
        // (Twelve hours is a choice of the figures alone.)
        page.set.new_tab_clock = Settings::NewTabClock::Analog;
        CHECK(!holds(with(page, "clock"), "12-hour time"));
        // A section it has not is its first.
        CHECK(holds(with(page, "nonsense"), "<h3>Wallpaper</h3>") && holds(with(page, ""), "<h3>Wallpaper</h3>"));
        CHECK_EQ(new_tab_sections().size(), std::size_t { 4 });
        // The fonts: the installed ones by name, the one in use chosen, and
        // one that is not installed any more still named.
        page.font_families = { "Alpha", "B<eta" };
        page.set.new_tab_font = "Alpha";
        html = with(page, "style");
        CHECK(holds(html, "<option selected>Alpha</option><option>B&lt;eta</option>"));
        page.set.new_tab_font = "Gone Sans";
        CHECK(holds(with(page, "style"), "<option selected>Gone Sans</option><option>Alpha</option>"));
    }

    // The wallpaper's part of the panel: the six kinds, and under the one
    // chosen what it has to choose from.
    {
        NewTabPage page = monday_morning();
        std::string html = with(page, "background");
        CHECK(holds(html, "class=on aria-current=true href=\"about:newtab?customize=1&amp;set=new-tab-wallpaper&amp;to=default\""));
        for (std::string_view const kind : { "sashfold", "picture", "folder", "color", "none" })
            CHECK(holds(html, "<a href=\"about:newtab?customize=1&amp;set=new-tab-wallpaper&amp;to=" + std::string(kind) + "\">"));
        CHECK(!holds(html, "class=thumbs") && !holds(html, "choose=") && !holds(html, "new-tab-dim"));
        // Sashfold's own: a small picture of each, the one kept marked.
        page.set.new_tab_wallpaper = Settings::NewTabWallpaper::Sashfold;
        page.sashfold_wallpapers = { { "bluebird-01", "file:///opt/sashfold/wallpapers/bluebird-01.jpg" },
            { "bluebird-02", "file:///opt/sashfold/wallpapers/bluebird-02.jpg" } };
        page.pictures = { "file:///opt/sashfold/wallpapers/bluebird-02.jpg" };
        html = with(page, "background");
        // (Turning the shuffle off keeps the one this tab shows.)
        CHECK(holds(html, "aria-checked=true href=\"about:newtab?customize=1&amp;set=new-tab-wallpaper-sashfold&amp;to=bluebird-02\"><span>Shuffle</span>"));
        CHECK(holds(html, "<a href=\"about:newtab?customize=1&amp;set=new-tab-wallpaper-sashfold&amp;to=bluebird-01\" style=\"background-image: "
                          "url(&quot;file:///opt/sashfold/wallpapers/bluebird-01.jpg&quot;)\" aria-label=\"Bluebird 1\""));
        CHECK(!holds(html, "Pick from") && !holds(html, "<h4>")); // one set: nothing to choose between
        CHECK(holds(html, "new-tab-shuffle-every") && holds(html, "data-set=new-tab-dim"));
        page.set.new_tab_wallpaper_sashfold = "bluebird-01";
        html = with(page, "background");
        CHECK(holds(html, "<a class=on href=\"about:newtab?customize=1&amp;set=new-tab-wallpaper-sashfold&amp;to=bluebird-01\""));
        CHECK(holds(html, "aria-checked=false href=\"about:newtab?customize=1&amp;set=new-tab-wallpaper-sashfold&amp;to=shuffle\""));
        CHECK(!holds(html, "new-tab-shuffle-every"));
        // Two sets: each under its name, whatever order the files come in, and
        // the shuffle kept to one of them on asking.
        page.sashfold_wallpapers = { { "abstract-01", "file:///w/abstract-01.jpg" }, { "bluebird-01", "file:///w/bluebird-01.jpg" },
            { "bluebird-02", "file:///w/bluebird-02.jpg" }, { "moss", "file:///w/moss.jpg" } };
        html = with(page, "background");
        CHECK(!holds(html, "Pick from")); // one is kept: nothing is shuffled
        CHECK(html.find("<h4>Bluebirds</h4>") < html.find("<h4>Abstract</h4>") && html.find("<h4>Abstract</h4>") < html.find("<h4>More</h4>"));
        CHECK(holds(html, "aria-label=\"Abstract 1\"") && holds(html, "aria-label=\"Bluebird 2\"") && holds(html, "aria-label=\"Wallpaper 1\""));
        page.set.new_tab_wallpaper_sashfold = "shuffle-abstract";
        html = with(page, "background");
        CHECK(holds(html, "aria-checked=true") && holds(html, "new-tab-shuffle-every"));
        CHECK(holds(html, "&amp;to=shuffle\">All</a>") && holds(html, "&amp;to=shuffle-bluebird\">Bluebirds</a>") && holds(html, "<b aria-current=true>Abstract</b>"));
        CHECK(shuffle_takes("shuffle", "moss") && shuffle_takes("shuffle", "abstract-04"));
        CHECK(shuffle_takes("shuffle-abstract", "abstract-04") && !shuffle_takes("shuffle-abstract", "bluebird-04"));
        CHECK(!shuffle_takes("shuffle-", "moss") && !shuffle_takes("bluebird-03", "bluebird-03"));
        CHECK(shuffles_wallpapers("shuffle-abstract") && !shuffles_wallpapers("abstract-01"));
        page.sashfold_wallpapers.clear();
        CHECK(holds(with(page, "background"), "wallpapers are not installed here"));
        // The reader's picture and folder: where each is, written as text,
        // the way to the chooser, and what could not be shown.
        page.set.new_tab_wallpaper = Settings::NewTabWallpaper::Picture;
        page.set.new_tab_wallpaper_picture = "/home/reader/<cat>.gif";
        page.wallpaper_note = "The picture is not where it was: /home/reader/<cat>.gif";
        html = with(page, "background");
        CHECK(holds(html, "<p class=path>/home/reader/&lt;cat&gt;.gif</p>"));
        CHECK(holds(html, "href=\"about:newtab?customize=1&amp;choose=picture\">"));
        CHECK(holds(html, "<p class=note>The picture is not where it was: /home/reader/&lt;cat&gt;.gif</p>"));
        CHECK(!holds(html, "<cat>"));
        page.set.new_tab_wallpaper = Settings::NewTabWallpaper::Folder;
        page.set.new_tab_wallpaper_folder = "/home/reader/Pictures";
        html = with(page, "background");
        CHECK(holds(html, "<p class=path>/home/reader/Pictures</p>"));
        CHECK(holds(html, "href=\"about:newtab?customize=1&amp;choose=folder\">"));
    }

    // Clocks for other places: a row under the date, each with the time
    // there, its name and the day where that is not the reader's; in the
    // panel each can be taken away, and a form adds one.
    {
        NewTabPage page = monday_morning();
        page.zone_clocks = { { "Home <1>", "Asia/Tokyo", 1, 41, 1 }, { "London", "Europe/London", 16, 41, 0 } };
        std::string html = new_tab_page(page);
        CHECK(holds(html, "<div class=zt data-minutes=\"101\" data-day=\"1\">01:41</div><div class=zn>Home &lt;1&gt;</div><div class=zd>Tomorrow</div>"));
        CHECK(holds(html, "<div class=zt data-minutes=\"1001\" data-day=\"0\">16:41</div><div class=zn>London</div><div class=zd></div>"));
        page.set.new_tab_clock_12h = true;
        html = new_tab_page(page);
        CHECK(holds(html, ">1:41 AM</div>") && holds(html, ">4:41 PM</div>"));
        html = with(page, "widgets");
        CHECK(holds(html, "<span>Home &lt;1&gt;<small>Asia/Tokyo</small></span><a class=plain href=\"about:newtab?customize=1&amp;clock-remove=1\""));
        CHECK(holds(html, "clock-remove=2") && holds(html, "name=clock-add ") && holds(html, "name=clock-name "));
        page.zone_clocks_full = true;
        html = with(page, "widgets");
        CHECK(!holds(html, "name=clock-add ") && holds(html, "Four clocks at most."));
    }

    // The widgets: those the setting names, in its order.
    {
        NewTabPage page = monday_morning();
        page.set.new_tab_widgets = "timer,todo,notes,calendar,countdown";
        page.content.lists[0].items = { { 7, "Water the <plants>", false }, { 8, "Post the letter", true } };
        page.content.notes = "\n</textarea><script>";
        page.content.countdown_date = "2026-01-15";
        std::string html = new_tab_page(page);
        CHECK(html.find("id=timer") < html.find("id=todo") && html.find("id=todo ") < html.find("id=notes "));
        CHECK(holds(html, "Water the &lt;plants&gt;</span>") && !holds(html, "<plants>"));
        CHECK(holds(html, "<div class=\"item done\" data-id=8>") && holds(html, "data-ask=\"todo-done=7\""));
        CHECK(holds(html, "<span>1 left</span>") && holds(html, "Clear done"));
        CHECK(holds(html, "\n\n&lt;/textarea&gt;&lt;script&gt;</textarea>"));
        CHECK(holds(html, "id=left>25:00</div>") && holds(html, ">Start</button>"));
        CHECK(holds(html, "<div class=count>10</div><div>days until 2026-01-15</div>"));
        // January 2026 begins on a Thursday: four days of December before it
        // in a week from Sunday, three in one from Monday.
        CHECK(holds(html, "<h4>January 2026</h4>") && holds(html, "<b>5</b>"));
        CHECK_EQ(count(html, "<span class=out>"), std::size_t { 4 });
        CHECK(holds(html, "<span class=out>28</span>"));
        page.set.new_tab_week_start = "monday";
        html = new_tab_page(page);
        CHECK_EQ(count(html, "<span class=out>"), std::size_t { 4 }); // three before, one after
        CHECK(!holds(html, "<span class=out>28</span>"));
        page.month_shown = -11;
        html = new_tab_page(page);
        CHECK(holds(html, "<h4>February 2025</h4>") && !holds(html, "<b>5</b>") && holds(html, ">Today</button>"));
        // The timer under way.
        page.moment = 1000;
        page.content.running = true;
        page.content.ends_at = 1090;
        html = new_tab_page(page);
        CHECK(holds(html, "id=left>01:30</div>") && holds(html, ">Pause</button>") && holds(html, ">Reset</button>"));
        CHECK(holds(html, "\"timer\":{\"left\":90,\"whole\":1500,\"running\":true}"));
        CHECK(holds(with(page, "widgets"), "widget-up=todo") && !holds(with(page, "widgets"), "widget-up=timer\""));
    }

    // The sites and the search box.
    {
        NewTabPage page = monday_morning();
        page.set.new_tab_search = true;
        page.set.new_tab_shortcuts = "visited";
        page.search_name = "A<b>";
        page.sites = { { "Mail & more", "https://mail.example/?a=1&b=2", "mail.example", "" }, { "", "https://two.example/", "two.example", "data:image/png;base64,AAAA" } };
        std::string const html = new_tab_page(page);
        CHECK(holds(html, "placeholder=\"Search with A&lt;b&gt; or enter an address\""));
        CHECK(holds(html, "<a href=\"https://mail.example/?a=1&amp;b=2\" title=\"Mail &amp; more\">") && holds(html, "\">M</span>"));
        CHECK(holds(html, "url(&quot;data:image/png;base64,AAAA&quot;)") && holds(html, "<span class=called>two.example</span>"));
        CHECK(holds(html, "data-ask=\"site-hide=mail.example\""));
    }

    // The parts, as the page's script is given them: JSON, with a mark that
    // is the same for the same contents and another for others.
    {
        NewTabPage page = monday_morning();
        page.set.new_tab_name = "\"\\</script>";
        auto const mark = [](NewTabPage const& of, std::string_view part) {
            std::optional<JsonValue> const json = JsonValue::parse(new_tab_parts(of));
            JsonValue const* const parts = json ? json->get("parts") : nullptr;
            JsonValue const* const one = parts ? parts->get(part) : nullptr;
            return one && one->get("mark") ? one->get("mark")->as_string() : std::string("none");
        };
        CHECK(mark(page, "stage") != "none");
        CHECK(holds(new_tab_page(page), "\"stage\":\"" + mark(page, "stage") + "\""));
        NewTabPage other = page;
        other.set.new_tab_font = "serif";
        CHECK(mark(other, "look") != mark(page, "look"));
        CHECK_EQ(mark(other, "stage"), mark(page, "stage"));
        CHECK_EQ(mark(other, "back"), mark(page, "back"));
        CHECK_EQ(count(new_tab_page(page), "</script>"), std::size_t { 2 });
    }

    // The settings that are new with it: each held to what it can have, and
    // read back from the file; and all of them put back as they came, but
    // for the clocks, which are a list the reader made.
    {
        Settings set;
        std::string why;
        for (auto const& [key, value] : std::vector<std::pair<std::string_view, std::string_view>> { { "new-tab-font", "Noto Sans" },
                 { "new-tab-clock-font", "monospace" }, { "new-tab-clock-size", "huge" }, { "new-tab-clock-weight", "light" }, { "new-tab-clock-face", "numerals" },
                 { "new-tab-text-color", "#abcdef" }, { "new-tab-accent", "#012345" }, { "new-tab-position", "bottom-right" }, { "new-tab-dim", "40" },
                 { "new-tab-blur", "8" }, { "new-tab-name", "Sam" }, { "new-tab-date-format", "iso" }, { "new-tab-shuffle-every", "day" },
                 { "new-tab-wallpaper-color", "#000000,#ffffff" }, { "new-tab-wallpaper", "color" }, { "new-tab-shadow", "off" }, { "new-tab-search", "on" },
                 { "new-tab-shortcuts", "visited" }, { "new-tab-widgets", "notes,todo" }, { "new-tab-widgets-at", "right" }, { "new-tab-widget-look", "clear" },
                 { "new-tab-week-start", "monday" }, { "new-tab-clock-seconds", "on" } }) {
            CHECK(set_setting(set, key, value, why));
            CHECK_EQ(setting_text(set, key).value_or("?"), std::string(value));
            CHECK(is_new_tab_setting(key));
        }
        std::optional<Settings> const read = parse_settings(settings_json(set));
        CHECK(read && *read == set);
        for (auto const& [key, value] : std::vector<std::pair<std::string_view, std::string_view>> { { "new-tab-font", "a\"; } body { color: red" },
                 { "new-tab-clock-font", "</style>" }, { "new-tab-clock-size", "" }, { "new-tab-clock-size", "enormous" }, { "new-tab-text-color", "red" },
                 { "new-tab-text-color", "#12345" }, { "new-tab-dim", "91" }, { "new-tab-dim", "-1" }, { "new-tab-blur", "41" }, { "new-tab-widgets", "todo,clippy" },
                 { "new-tab-widgets", "todo,todo" }, { "new-tab-wallpaper-color", "#000000," }, { "new-tab-wallpaper-color", "" } }) {
            Settings const before = set;
            why.clear();
            CHECK(!set_setting(set, key, value, why));
            CHECK(!why.empty());
            CHECK(set == before);
        }
        CHECK(set_setting(set, "new-tab-text-color", " #ABCDEF ", why));
        CHECK_EQ(set.new_tab_text_color, std::string("#abcdef"));
        CHECK(set_setting(set, "new-tab-world-clocks", "Asia/Tokyo", why));
        CHECK(set_setting(set, "home-page", "https://home.example/", why));
        restore_new_tab_look(set);
        Settings as_new;
        as_new.new_tab_world_clocks = "Asia/Tokyo";
        as_new.home_page = set.home_page;
        CHECK(set == as_new && !set.home_page.empty());
    }

    // What is kept in the widgets: the lists.
    {
        NewTabStore store;
        std::string why;
        auto const change = [&store, &why](std::string_view name, std::string_view value, std::int64_t now = 0) { return store.change(name, value, now, why); };
        CHECK_EQ(store.changes(), std::uint64_t { 0 });
        CHECK(change("todo-add", "  Buy\nmilk "));
        CHECK(change("todo-add", "Call home: now"));
        CHECK(change("todo-add", "   ")); // nothing, and nothing wrong
        CHECK_EQ(store.changes(), std::uint64_t { 2 });
        NewTabContent kept = store.get();
        CHECK_EQ(kept.lists.size(), std::size_t { 1 });
        CHECK_EQ(kept.lists[0].items.size(), std::size_t { 2 });
        CHECK_EQ(kept.lists[0].items[0].text, std::string("Buy milk"));
        std::string const first = std::to_string(kept.lists[0].items[0].id);
        CHECK(change("todo-done", first) && store.get().lists[0].items[0].done);
        CHECK(change("todo-text", first + ":Buy bread: brown") && store.get().lists[0].items[0].text == "Buy bread: brown");
        CHECK(change("todo-done", "999")); // one that is gone: another tab took it away
        CHECK(change("list-add", "Work"));
        CHECK_EQ(store.get().list_shown, std::size_t { 1 });
        CHECK(change("todo-add", "Report"));
        CHECK(change("list-name", "2:The office"));
        CHECK(change("list-show", "1") && change("todo-clear", "done"));
        kept = store.get();
        CHECK(kept.lists[0].items.size() == 1 && kept.lists[0].items[0].text == "Call home: now");
        CHECK(kept.lists[1].name == "The office" && kept.lists[1].items.size() == 1);
        // The file, and back.
        CHECK(change("notes", "One \"line\"\nand\tanother \\ \xE2\x82\xAC"));
        NewTabStore again;
        CHECK(again.restore(store.json()));
        CHECK_EQ(again.json(), store.json());
        CHECK_EQ(again.get().notes, std::string("One \"line\"\nand\tanother \\ \xE2\x82\xAC"));
        CHECK(!again.restore("not json") && again.json() == store.json());
        CHECK(again.restore("{ \"lists\": [ 3, { \"name\": 4, \"items\": [ { \"text\": \"\" }, { \"text\": \"x\" } ] } ], \"list-shown\": 9, \"timer\": "
                            "{ \"running\": true, \"left\": -5, \"focus-minutes\": 1e99 } }"));
        kept = again.get();
        CHECK(kept.lists.size() == 1 && kept.lists[0].name == "To do" && kept.lists[0].items.size() == 1 && kept.list_shown == 0);
        CHECK(!kept.running && kept.left == 1500 && kept.focus_minutes == 25);
        // Its limits: ten lists, a hundred items; and there is always a list.
        for (int i = 0; i < 8; ++i)
            CHECK(change("list-add", "More"));
        CHECK(!change("list-add", "One too many"));
        CHECK_EQ(why, std::string("Ten lists at most. Remove one to add another."));
        for (int i = 0; i < 100; ++i)
            CHECK(change("todo-add", "Item"));
        CHECK(!change("todo-add", "One too many"));
        CHECK_EQ(store.get().list_shown, std::size_t { 9 });
        for (int i = 0; i < 12; ++i)
            change("list-remove", "1");
        CHECK(store.get().lists.size() == 1 && store.get().lists[0].name == "To do" && store.get().list_shown == 0);
        std::string const long_text(600, 'a');
        CHECK(change("todo-add", std::string(499, 'a') + "\xE2\x82\xAC"));
        CHECK_EQ(store.get().lists[0].items[0].text.size(), std::size_t { 499 }); // cut between characters
        CHECK(!change("notes", std::string(100001, 'n')));
        CHECK(NewTabStore::is_change("sites-show") && !NewTabStore::is_change("set"));
    }

    // The focus timer: it stands, runs, is held and goes on; it runs out
    // into the break, and into the work after it, each said once.
    {
        NewTabStore store;
        std::string why;
        CHECK(store.change("timer-focus", "10", 0, why));
        CHECK_EQ(store.get().left, 600);
        CHECK(!store.change("timer-focus", "0", 0, why) && !store.change("timer-break", "ten", 0, why) && !store.change("timer-break", "181", 0, why));
        CHECK(!store.seconds_left(100).has_value());
        CHECK(store.change("timer", "start", 1000, why));
        CHECK_EQ(store.seconds_left(1100).value_or(-1), std::int64_t { 500 });
        CHECK(store.change("timer", "pause", 1200, why));
        CHECK(!store.get().running && store.get().left == 400);
        CHECK(store.change("timer", "start", 5000, why));
        store.settle(5399);
        CHECK(store.get().running && !store.take_ended());
        store.settle(5400);
        CHECK(!store.get().running && store.get().on_break && store.get().left == 300);
        std::optional<bool> ended = store.take_ended();
        CHECK(ended && *ended);
        CHECK(!store.take_ended());
        CHECK(store.change("timer", "start", 6000, why));
        store.settle(9000);
        ended = store.take_ended();
        CHECK(ended && !*ended && !store.get().on_break && store.get().left == 600);
        CHECK(store.change("timer", "skip", 0, why) && store.get().on_break && store.get().left == 300);
        CHECK(store.change("timer", "start", 0, why) && store.change("timer", "reset", 50, why));
        CHECK(!store.get().running && store.get().on_break && store.get().left == 300);
    }

    // The days to a date.
    {
        CHECK_EQ(days_until("2026-01-05", 2026, 1, 5).value_or(-99), 0);
        CHECK_EQ(days_until("2028-03-01", 2028, 2, 28).value_or(-99), 2);
        CHECK_EQ(days_until("2025-12-31", 2026, 1, 5).value_or(-99), -5);
        CHECK(!days_until("2026-02-30", 2026, 1, 5) && !days_until("soon", 2026, 1, 5) && !days_until("", 2026, 1, 5));
        NewTabStore store;
        std::string why;
        CHECK(!store.change("countdown-date", "2026-13-01", 0, why));
        CHECK(store.change("countdown-date", "2026-12-24", 0, why) && store.change("countdown-date", "", 0, why));
    }

    return sashfold::test::report("newtab");
}
