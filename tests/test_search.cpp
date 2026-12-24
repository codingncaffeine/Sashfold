#include "Test.h"

#include "ui/Search.h"

#include <array>
#include <set>
#include <string>

// Searching from the address bar: the engines on offer, the address a search
// goes to, what about:search's own address asks, and the page — on which no
// engine is marked until the reader has chosen one.

using namespace sashfold;
using namespace sashfold::ui;

namespace {

// Three engines of the test's own, by name.
constexpr std::array<SearchEngine, 3> sample { {
    { "alpha", "Alpha Search", "https://alpha.example/find?q=%s" },
    { "beta", "Beta Search", "https://search.beta.example/?q=%s" },
    { "gamma", "Gamma Search", "https://gamma.example/s/%s" },
} };

}

int main()
{
    // Whatever engines a build comes with: by name, each with an id of its
    // own and an address a search can go to.
    {
        std::set<std::string> ids;
        std::string before;
        for (SearchEngine const& engine : search_engines()) {
            CHECK(ids.insert(std::string(engine.id)).second);
            CHECK(search_url_valid(engine.url));
            CHECK(std::string(engine.name) > before); // the alphabet's order: none is put first
            before = std::string(engine.name);
            CHECK(search_engine(engine.id) == &engine);
        }
        CHECK(search_engine("nothing-of-the-kind") == nullptr);
        CHECK(search_engine("") == nullptr);
    }

    // An address to search with: http or https, with a place for the words.
    CHECK(search_url_valid("https://search.example/?q=%s"));
    CHECK(search_url_valid("http://search.example/find/%s"));
    CHECK(!search_url_valid("https://search.example/?q="));
    CHECK(!search_url_valid("search.example/?q=%s"));
    CHECK(!search_url_valid("file:///home/reader/search.html?q=%s"));
    CHECK(!search_url_valid("javascript:alert('%s')"));
    CHECK(!search_url_valid("https://search.example/?q=%s and more"));
    CHECK(!search_url_valid(""));

    // The words go in as a form writes a value.
    CHECK_EQ(search_address("https://search.example/?q=%s", "two words"), "https://search.example/?q=two+words");
    CHECK_EQ(search_address("https://search.example/?q=%s&lang=en", "a&b=c d"), "https://search.example/?q=a%26b%3Dc+d&lang=en");
    CHECK_EQ(search_address("https://search.example/find/%s", "caf\xc3\xa9 100%"), "https://search.example/find/caf%C3%A9+100%25");
    CHECK_EQ(search_address("https://search.example/?q=%s", "what's \"this\"?"), "https://search.example/?q=what%27s+%22this%22%3F");
    CHECK_EQ(search_address("https://search.example/?q=%s", ""), "https://search.example/?q=");

    // What the page's address asks.
    {
        SearchRequest const none = search_request_of(std::nullopt);
        CHECK(!none.acts() && none.words.empty());
        SearchRequest const words = search_request_of(std::string("q=+two+words+"));
        CHECK_EQ(words.words, "two words");
        CHECK(!words.acts());
        SearchRequest const use = search_request_of(std::string("use=beta&q=x"));
        CHECK(use.acts() && use.use && *use.use == "beta");
        CHECK_EQ(use.words, "x");
        SearchRequest const own = search_request_of(std::string("name=+Mine+&url=https%3A%2F%2Fsearch.example%2F%3Fq%3D%25s"));
        CHECK(own.acts() && own.name && *own.name == "Mine" && own.url && *own.url == "https://search.example/?q=%s");
        CHECK(!search_request_of(std::string("name=Mine&url=")).acts()); // nothing written in
        CHECK(search_request_of(std::string("forget=1")).acts());
    }

    // The page. With none chosen, every engine on offer has its button and
    // none is marked; the words that brought the reader here ride along.
    {
        SearchRequest view;
        view.words = "tom & <jerry>";
        std::string const page = search_choice_page(view, {}, {}, {}, sample);
        CHECK(page.find("<title>Search engine</title>") != std::string::npos);
        CHECK(page.find("In use") == std::string::npos);
        CHECK(page.find("Use none") == std::string::npos);
        for (SearchEngine const& engine : sample) {
            CHECK(page.find("about:search?use=" + std::string(engine.id) + "&amp;q=tom%20%26%20%3Cjerry%3E") != std::string::npos);
            CHECK(page.find("Use " + std::string(engine.name) + "</a>") != std::string::npos);
        }
        CHECK(page.find("Choose the one that words typed") != std::string::npos);
        CHECK(page.find("You typed <b>tom &amp; &lt;jerry&gt;</b>") != std::string::npos);
        CHECK(page.find("<jerry>") == std::string::npos);
        CHECK(page.find("name=\"q\" value=\"tom &amp; &lt;jerry&gt;\"") != std::string::npos);
        // Opened on its own, with no words waiting.
        std::string const plain = search_choice_page({}, {}, {}, {}, sample);
        CHECK(plain.find("You typed") == std::string::npos);
        CHECK(plain.find("about:search?use=beta\"") != std::string::npos);
    }
    // With one chosen, that one is marked and has no button; the way back
    // to none is offered.
    {
        SearchEngine const& chosen = sample[1];
        std::string const page = search_choice_page({}, chosen.name, chosen.url, "Words typed into the address bar now go to Beta Search.", sample);
        CHECK(page.find("Use Beta Search</a>") == std::string::npos);
        CHECK(page.find("Use Alpha Search</a>") != std::string::npos);
        CHECK(page.find("In use") != std::string::npos);
        CHECK(page.find("In use", page.find("In use") + 1) == std::string::npos); // one, and only one
        CHECK(page.find("about:search?forget=1") != std::string::npos);
        CHECK(page.find("<p class=\"notice\">Words typed into the address bar now go to Beta Search.</p>") != std::string::npos);
        // One the reader wrote in is listed after the rest, as the one in use.
        std::string const own = search_choice_page({}, "Mine & yours", "https://search.example/?q=%s", {}, sample);
        CHECK(own.find("Mine &amp; yours") != std::string::npos);
        CHECK(own.find("https://search.example/?q=%s") != std::string::npos);
        CHECK(own.find("In use") != std::string::npos);
        CHECK(own.find("Use Beta Search</a>") != std::string::npos);
        // What was written wrongly is kept in the form, to be put right.
        SearchRequest wrong;
        wrong.name = "Mine";
        wrong.url = "search.example";
        std::string const again = search_choice_page(wrong, {}, {}, "That address cannot be searched with.", sample);
        CHECK(again.find("name=\"name\" placeholder=\"Name\" value=\"Mine\"") != std::string::npos);
        CHECK(again.find("value=\"search.example\"") != std::string::npos);
    }
    // With no engines on offer, the page asks for the reader's own and says
    // how to find its address; one written in is still shown as in use.
    {
        std::string const page = search_choice_page({}, {}, {}, {}, {});
        CHECK(page.find("Enter the one that words typed") != std::string::npos);
        CHECK(page.find("Your search engine: its name") != std::string::npos);
        CHECK(page.find("about:search?use=") == std::string::npos);
        CHECK(page.find("In use") == std::string::npos);
        std::string const chosen = search_choice_page({}, "Mine", "https://search.example/?q=%s", {}, {});
        CHECK(chosen.find("In use") != std::string::npos);
        CHECK(chosen.find("about:search?forget=1") != std::string::npos);
    }

    return sashfold::test::report("search");
}
