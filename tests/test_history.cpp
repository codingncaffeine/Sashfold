#include "Test.h"

#include "ui/History.h"
#include "ui/HistoryPage.h"

#include <limits>
#include <string>
#include <vector>

// The reader's history: what it keeps, its visits latest first, searching
// them, taking them away one at a time, by address and by time, the file it
// is kept in, and the addresses it suggests for what is being typed.

using namespace sashfold;
using namespace sashfold::ui;

namespace {

std::string urls_of(std::vector<HistoryVisit> const& visits)
{
    std::string out;
    for (HistoryVisit const& visit : visits)
        out += (out.empty() ? "" : " ") + visit.url;
    return out;
}

std::string urls_of(std::vector<HistorySuggestion> const& found)
{
    std::string out;
    for (HistorySuggestion const& one : found)
        out += (out.empty() ? "" : " ") + one.url;
    return out;
}

constexpr std::int64_t day = 24 * 60 * 60;
constexpr std::int64_t now = 2000000000;

}

int main()
{
    // What is kept: pages of the web, files and data: addresses; not the
    // browser's own pages, scripts, or an address too long to list.
    CHECK(History::keeps("https://example.org/"));
    CHECK(History::keeps("http://example.org/a?b#c"));
    CHECK(History::keeps("file:///home/reader/notes.html"));
    CHECK(History::keeps("data:text/html,hello"));
    CHECK(!History::keeps("about:history"));
    CHECK(!History::keeps("about:blank"));
    CHECK(!History::keeps("view-source:https://example.org/"));
    CHECK(!History::keeps("reader:https://example.org/"));
    CHECK(!History::keeps("javascript:void(0)"));
    CHECK(!History::keeps("blob:https://example.org/1234"));
    CHECK(!History::keeps(""));
    CHECK(!History::keeps("https://example.org/" + std::string(2000, 'a')));

    // Visits come back the latest first, each with its page's title as it
    // is known now.
    {
        History h;
        CHECK_EQ(h.size(), std::size_t { 0 });
        CHECK_EQ(h.changes(), std::uint64_t { 0 });
        h.visit("https://one.example/", "One", now - 300);
        h.visit("https://two.example/", "", now - 200);
        h.visit("https://one.example/", "One again", now - 100);
        h.visit("about:history", "History", now - 50); // not kept
        CHECK_EQ(h.size(), std::size_t { 3 });
        CHECK(h.changes() > 0);
        std::vector<HistoryVisit> const all = h.visits({}, 100);
        CHECK_EQ(urls_of(all), "https://one.example/ https://two.example/ https://one.example/");
        CHECK_EQ(all[0].time, now - 100);
        CHECK_EQ(all[0].title, "One again");
        CHECK_EQ(all[2].title, "One again"); // the page's title, not the visit's
        CHECK_EQ(all[1].title, "");
        CHECK(all[0].id != all[2].id);
        // A title that arrives later.
        std::uint64_t const before = h.changes();
        h.set_title("https://two.example/", "Two");
        CHECK(h.changes() > before);
        CHECK_EQ(h.visits({}, 100)[1].title, "Two");
        std::uint64_t const same = h.changes();
        h.set_title("https://two.example/", "Two"); // nothing new: nothing to write
        h.set_title("https://nowhere.example/", "Nowhere");
        h.set_title("https://two.example/", "");
        CHECK_EQ(h.changes(), same);
        CHECK_EQ(h.visits({}, 100)[1].title, "Two");

        // A page of them at a time, and how many there are in all.
        std::size_t total = 0;
        CHECK_EQ(urls_of(h.visits({}, 1, 1, &total)), "https://two.example/");
        CHECK_EQ(total, std::size_t { 3 });
        CHECK_EQ(urls_of(h.visits({}, 2)), "https://one.example/ https://two.example/");
        CHECK_EQ(h.visits({}, 10, 3).size(), std::size_t { 0 });

        // Searching: every word, in the title or the address, whatever its case.
        CHECK_EQ(urls_of(h.visits("two", 100)), "https://two.example/");
        CHECK_EQ(urls_of(h.visits("ONE", 100, 0, &total)), "https://one.example/ https://one.example/");
        CHECK_EQ(total, std::size_t { 2 });
        CHECK_EQ(urls_of(h.visits("example again", 100)), "https://one.example/ https://one.example/");
        CHECK_EQ(urls_of(h.visits("example nothing", 100)), "");
        CHECK_EQ(urls_of(h.visits("  ", 100)).size(), urls_of(h.visits({}, 100)).size()); // no words: everything

        // One visit taken away: the other to the same page stays.
        std::uint64_t const latest = h.visits({}, 1)[0].id;
        CHECK(h.remove_visit(latest));
        CHECK(!h.remove_visit(latest));
        CHECK_EQ(urls_of(h.visits({}, 100)), "https://two.example/ https://one.example/");
        // Every visit to an address.
        h.visit("https://one.example/", "One", now - 10);
        CHECK_EQ(h.remove_url("https://one.example/"), std::size_t { 2 });
        CHECK_EQ(h.remove_url("https://one.example/"), std::size_t { 0 });
        CHECK_EQ(urls_of(h.visits({}, 100)), "https://two.example/");
        CHECK_EQ(urls_of(h.visits("one", 100)), ""); // and the page with them
    }

    // By time: from a moment up to, not including, another.
    {
        History h;
        h.visit("https://a.example/", "A", now - 3 * day);
        h.visit("https://b.example/", "B", now - 2 * 3600);
        h.visit("https://c.example/", "C", now - 600);
        h.visit("https://a.example/", "A", now - 60);
        CHECK_EQ(h.clear(now - 3600, now - 60), std::size_t { 1 }); // c alone: the end is not included
        CHECK_EQ(urls_of(h.visits({}, 100)), "https://a.example/ https://b.example/ https://a.example/");
        CHECK_EQ(h.clear(now - 3600, std::numeric_limits<std::int64_t>::max()), std::size_t { 1 });
        CHECK_EQ(urls_of(h.visits({}, 100)), "https://b.example/ https://a.example/");
        std::uint64_t const before = h.changes();
        CHECK_EQ(h.clear(now - 60, now), std::size_t { 0 });
        CHECK_EQ(h.changes(), before); // nothing went: nothing to write
        CHECK_EQ(h.clear(0, std::numeric_limits<std::int64_t>::max()), std::size_t { 2 });
        CHECK_EQ(h.size(), std::size_t { 0 });
    }

    // Visits older than ninety days are let go of.
    {
        History h;
        h.visit("https://old.example/", "Old", now - 91 * day);
        h.visit("https://kept.example/", "Kept", now - 89 * day);
        h.visit("https://old.example/", "Old", now - day);
        h.expire(now);
        CHECK_EQ(urls_of(h.visits({}, 100)), "https://old.example/ https://kept.example/");
        std::uint64_t const before = h.changes();
        h.expire(now);
        CHECK_EQ(h.changes(), before);
    }

    // The file: read back, it is the same history, typed visits and all;
    // what is not that file changes nothing.
    {
        History h;
        h.visit("https://one.example/", "One \"quoted\" \\ and\ttabbed", 1000, true);
        h.visit("https://two.example/caf\xc3\xa9", "Caf\xc3\xa9", 2000);
        h.visit("https://one.example/", "One \"quoted\" \\ and\ttabbed", 3000);
        std::string const text = h.json();
        CHECK(text.find("\"version\": 1") != std::string::npos);
        CHECK(text.find("\"visits\": [1000, 3000], \"typed\": [1000]") != std::string::npos);
        History back;
        CHECK(back.restore(text));
        CHECK_EQ(back.json(), text);
        CHECK_EQ(urls_of(back.visits({}, 100)), "https://one.example/ https://two.example/caf\xc3\xa9 https://one.example/");
        CHECK_EQ(back.visits({}, 100)[0].title, "One \"quoted\" \\ and\ttabbed");
        CHECK(!back.restore("not json"));
        CHECK(!back.restore("{ \"bookmarks\": [] }"));
        CHECK_EQ(back.size(), std::size_t { 3 });
        // An empty history is a file too, and reading it empties.
        History none;
        CHECK(back.restore(none.json()));
        CHECK_EQ(back.size(), std::size_t { 0 });
        // What a file should not hold is left out: an address history does
        // not keep, a visit that is no number; an address named twice is one page.
        CHECK(back.restore("{ \"pages\": [ { \"url\": \"about:blank\", \"visits\": [5] },"
                           " { \"url\": \"https://a.example/\", \"title\": \"A\", \"visits\": [7, \"x\"] },"
                           " { \"url\": \"https://a.example/\", \"visits\": [9] } ] }"));
        CHECK_EQ(back.size(), std::size_t { 2 });
        CHECK_EQ(back.remove_url("https://a.example/"), std::size_t { 2 });
    }

    // Suggestions: by how the address answers what was typed, how often and
    // how lately it was visited, and whether its address was typed.
    {
        History h;
        for (int i = 0; i < 5; ++i)
            h.visit("https://www.example.org/news", "Example news", now - day);
        h.visit("https://exotic.example/", "Exotic", now - day);
        h.visit("https://docs.example.org/guide", "The guide to examples", now - day);
        h.visit("https://other.test/about-example", "Elsewhere", now - day);
        h.visit("https://old.example.net/", "Old example", now - 60 * day);
        CHECK_EQ(urls_of(h.suggest("", now, 5)), "");
        CHECK_EQ(urls_of(h.suggest("exa", now, 0)), "");
        // What begins with it first — the address without its scheme and
        // www. — the more visited ahead; then a part of the host that
        // begins with it; then what holds it anywhere.
        CHECK_EQ(urls_of(h.suggest("ex", now, 10)),
            "https://www.example.org/news https://exotic.example/ https://docs.example.org/guide https://other.test/about-example https://old.example.net/");
        CHECK_EQ(urls_of(h.suggest("exo", now, 10)), "https://exotic.example/");
        CHECK_EQ(urls_of(h.suggest("example.org/n", now, 10)), "https://www.example.org/news");
        // Typed with its scheme, an address is taken at its word.
        CHECK_EQ(urls_of(h.suggest("https://www.example.org", now, 10)), "https://www.example.org/news");
        CHECK_EQ(urls_of(h.suggest("http://www.example.org", now, 10)), "");
        CHECK_EQ(urls_of(h.suggest("ex", now, 2)), "https://www.example.org/news https://exotic.example/");
        // Words of the title, in any order and case.
        CHECK_EQ(urls_of(h.suggest("GUIDE examples", now, 10)), "https://docs.example.org/guide");
        CHECK_EQ(urls_of(h.suggest("nothing", now, 10)), "");
        // An address the reader typed counts twenty times one a link led to:
        // typed once, the exotic one passes the one visited five times.
        h.visit("https://exotic.example/", "Exotic", now - day, true);
        CHECK_EQ(urls_of(h.suggest("ex", now, 2)), "https://exotic.example/ https://www.example.org/news");
        // And age tells: visited as often, the one seen this week is ahead
        // of the one seen two months ago.
        History aged;
        aged.visit("https://exa-old.example/", "Old", now - 60 * day);
        aged.visit("https://exa-new.example/", "New", now - day);
        CHECK_EQ(urls_of(aged.suggest("exa", now, 10)), "https://exa-new.example/ https://exa-old.example/");
        std::vector<HistorySuggestion> const scored = aged.suggest("exa", now, 10);
        CHECK(scored[0].score > scored[1].score);
        CHECK_EQ(scored[0].visits, std::uint32_t { 1 });
        CHECK_EQ(scored[0].last, now - day);
    }

    // The page's own address: what it shows and what it asks to be done.
    {
        HistoryRequest const none = history_request_of(std::nullopt);
        CHECK(!none.acts() && none.search.empty() && none.page == 0 && !none.clear_view);
        HistoryRequest const search = history_request_of(std::string("q=+two+words+&p=2"));
        CHECK_EQ(search.search, "two words");
        CHECK_EQ(search.page, std::size_t { 2 });
        CHECK(!search.acts());
        CHECK_EQ(history_view_address(search), "about:history?q=two%20words&p=2");
        HistoryRequest const remove = history_request_of(std::string("remove=17&q=x"));
        CHECK(remove.acts() && remove.remove && *remove.remove == 17);
        CHECK_EQ(history_view_address(remove), "about:history?q=x"); // the view, without the asking
        HistoryRequest const forget = history_request_of(std::string("forget=https%3A%2F%2Fa.example%2F%3Fq%3D1"));
        CHECK(forget.acts() && forget.forget && *forget.forget == "https://a.example/?q=1");
        CHECK(!history_request_of(std::string("forget=")).acts());
        CHECK(!history_request_of(std::string("remove=abc")).acts());
        HistoryRequest const clear = history_request_of(std::string("clear=1&view=clear&range=week&history=on&cache=on&go=1"));
        CHECK(clear.acts() && clear.clear && clear.clear_view && clear.history && clear.cache && !clear.cookies);
        CHECK_EQ(clear.range, "week");
        CHECK_EQ(history_view_address(clear), "about:history?view=clear");
        CHECK_EQ(history_view_address(none), "about:history");
    }

    // The ranges browsing data is cleared by.
    CHECK_EQ(history_range_start("hour", now).value_or(-1), now - 3600);
    CHECK_EQ(history_range_start("day", now).value_or(-1), now - day);
    CHECK_EQ(history_range_start("week", now).value_or(-1), now - 7 * day);
    CHECK_EQ(history_range_start("month", now).value_or(-1), now - 28 * day);
    CHECK_EQ(history_range_start("all", now).value_or(-1), std::int64_t { 0 });
    CHECK(!history_range_start("", now).has_value());
    CHECK(!history_range_start("year", now).has_value());
    CHECK_EQ(history_range_words("hour"), "the last hour");
    CHECK_EQ(history_range_words("all"), "all time");

    // A day and a time of day in words.
    CHECK_EQ(history_day_words(2026, 12, 23, 3), "Wednesday, December 23, 2026");
    CHECK_EQ(history_day_words(2026, 1, 5, 1), "Monday, January 5, 2026");
    CHECK_EQ(history_time_words(0, 5), "12:05 AM");
    CHECK_EQ(history_time_words(9, 41), "9:41 AM");
    CHECK_EQ(history_time_words(12, 0), "12:00 PM");
    CHECK_EQ(history_time_words(14, 5), "2:05 PM");
    CHECK_EQ(history_time_words(23, 59), "11:59 PM");

    // The page: a heading for each day, a row for each visit with its
    // title, its site and what can be done to it; what a title or an
    // address holds never becomes markup.
    {
        HistoryPageContent content;
        content.kept = 3;
        content.total = 3;
        content.rows.push_back({ { 9, now, "https://www.example.org/a?b=1&c=2", "Tom & <Jerry>" }, "Today \xE2\x80\x94 Tuesday, January 6, 2026", "9:42 AM" });
        content.rows.push_back({ { 8, now - 60, "file:///home/reader/notes.html", "" }, "Today \xE2\x80\x94 Tuesday, January 6, 2026", "9:41 AM" });
        content.rows.push_back({ { 7, now - day, "https://old.example/", "Old" }, "Yesterday \xE2\x80\x94 Monday, January 5, 2026", "9:42 AM" });
        std::string const page = history_page(content);
        CHECK(page.find("<title>History</title>") != std::string::npos);
        CHECK(page.find("Tom &amp; &lt;Jerry&gt;") != std::string::npos);
        CHECK(page.find("<Jerry>") == std::string::npos);
        CHECK(page.find("href=\"https://www.example.org/a?b=1&amp;c=2\"") != std::string::npos);
        CHECK(page.find("<div class=\"sub\">www.example.org</div>") != std::string::npos);
        CHECK(page.find("about:history?q=www.example.org") != std::string::npos); // more from this site
        CHECK(page.find("about:history?remove=9") != std::string::npos);
        // A page with no title is called by its address, and one with no
        // host — a file — has no site to show more of.
        CHECK(page.find(">file:///home/reader/notes.html</a>") != std::string::npos);
        // One heading a day, in the order of the rows.
        std::size_t const today = page.find("<div class=\"day\">Today");
        std::size_t const yesterday = page.find("<div class=\"day\">Yesterday");
        CHECK(today != std::string::npos && yesterday != std::string::npos && today < yesterday);
        CHECK(page.find("<div class=\"day\">Today", today + 1) == std::string::npos);
        CHECK(page.find("Older") == std::string::npos); // it all fits on one page

        // More than a page of them: the way to the older ones, and back.
        content.total = 400;
        CHECK(history_page(content).find("href=\"about:history?p=1\">Older</a>") != std::string::npos);
        CHECK(history_page(content).find("1\xE2\x80\x93" "3 of 400") != std::string::npos);
        content.view.page = 1;
        content.view.search = "ex";
        std::string const second = history_page(content);
        CHECK(second.find("href=\"about:history?q=ex\">Newer</a>") != std::string::npos);
        CHECK(second.find("href=\"about:history?q=ex&amp;p=2\">Older</a>") != std::string::npos);
        CHECK(second.find("about:history?remove=9&amp;q=ex&amp;p=1") != std::string::npos); // a removal keeps the view
        CHECK(second.find("400 visits found") != std::string::npos);

        // Nothing yet, nothing found, and the view that clears.
        HistoryPageContent empty;
        CHECK(history_page(empty).find("Nothing has been visited yet.") != std::string::npos);
        empty.view.search = "zebra";
        CHECK(history_page(empty).find("No visit's title or address holds those words.") != std::string::npos);
        HistoryPageContent clearing;
        clearing.view.clear_view = true;
        clearing.notice = "Cleared from the last hour: 2 visits.";
        std::string const clear_page = history_page(clearing);
        CHECK(clear_page.find("<option value=\"hour\" selected>Last hour</option>") != std::string::npos);
        CHECK(clear_page.find("name=\"history\" checked") != std::string::npos);
        CHECK(clear_page.find("name=\"cookies\" checked") != std::string::npos);
        CHECK(clear_page.find("name=\"cache\" checked") != std::string::npos);
        CHECK(clear_page.find("<p class=\"notice\">Cleared from the last hour: 2 visits.</p>") != std::string::npos);
        // Sent, the form shows what was sent.
        clearing.view = history_request_of(std::string("clear=1&view=clear&range=week&cache=on"));
        std::string const sent = history_page(clearing);
        CHECK(sent.find("<option value=\"week\" selected>") != std::string::npos);
        CHECK(sent.find("name=\"history\">") != std::string::npos);
        CHECK(sent.find("name=\"cache\" checked") != std::string::npos);
    }

    // The sites gone to most, one for each host: by how often and how lately
    // its pages were gone to, shown by the page of it gone to most; without
    // those the reader took away, and without files.
    {
        History h;
        std::int64_t const today = 1767631280;
        for (int i = 0; i < 3; ++i) {
            h.visit("https://www.news.example/front", "The front page", today - 100 - i);
            h.visit("file:///home/reader/page.html", "A file", today - 100 - i);
        }
        h.visit("https://news.example/story", "A story", today - 90);
        h.visit("https://NEWS.example/story", "A story", today - 80);
        h.visit("https://mail.example/", "Mail", today - 50);
        h.visit("https://mail.example/", "Mail", today - 40);
        h.visit("http://once.example/", "Once", today - 10);
        std::vector<HistorySuggestion> const all = h.most_visited(today, 8);
        CHECK_EQ(all.size(), std::size_t { 3 });
        if (all.size() == 3) {
            CHECK_EQ(all[0].url, std::string("https://www.news.example/front"));
            CHECK_EQ(all[0].title, std::string("The front page"));
            CHECK_EQ(all[0].visits, 5u);
            CHECK_EQ(all[1].url, std::string("https://mail.example/"));
            CHECK_EQ(all[2].url, std::string("http://once.example/"));
        }
        CHECK_EQ(h.most_visited(today, 2).size(), std::size_t { 2 });
        std::vector<std::string> const without { "news.example" };
        std::vector<HistorySuggestion> const fewer = h.most_visited(today, 8, without);
        CHECK(fewer.size() == 2 && fewer[0].url == "https://mail.example/");
        CHECK(History().most_visited(today, 8).empty());
    }

    return sashfold::test::report("history");
}
