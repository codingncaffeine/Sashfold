#include "ui/Search.h"

#include "ui/InternalPages.h"

#include <array>

namespace sashfold::ui {

namespace {

// The engines a build comes with, in the alphabet's order: none is put
// first, and none is chosen for the reader.
constexpr std::array<SearchEngine, 9> engines { {
    { "bing", "Bing", "https://www.bing.com/search?q=%s" },
    { "brave", "Brave Search", "https://search.brave.com/search?q=%s" },
    { "duckduckgo", "DuckDuckGo", "https://duckduckgo.com/?q=%s" },
    { "ecosia", "Ecosia", "https://www.ecosia.org/search?q=%s" },
    { "google", "Google", "https://www.google.com/search?q=%s" },
    { "kagi", "Kagi", "https://kagi.com/search?q=%s" },
    { "mojeek", "Mojeek", "https://www.mojeek.com/search?q=%s" },
    { "startpage", "Startpage", "https://www.startpage.com/sp/search?query=%s" },
    { "wikipedia", "Wikipedia", "https://en.wikipedia.org/wiki/Special:Search?search=%s" },
} };

std::string trimmed(std::string_view text)
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\n' || text.front() == '\r'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\n' || text.back() == '\r'))
        text.remove_suffix(1);
    return std::string(text);
}

}

std::span<SearchEngine const> search_engines()
{
    return engines;
}

SearchEngine const* search_engine(std::string_view id)
{
    for (SearchEngine const& engine : engines) {
        if (engine.id == id)
            return &engine;
    }
    return nullptr;
}

bool search_url_valid(std::string_view url)
{
    return (url.starts_with("https://") || url.starts_with("http://")) && url.find("%s") != std::string_view::npos
        && url.find(' ') == std::string_view::npos && url.size() <= 2000;
}

std::string search_address(std::string_view url, std::string_view words)
{
    // The words as a form writes a value: a space a +, what is not a
    // letter, a digit or one of -._~* as %xx.
    static constexpr char digits[] = "0123456789ABCDEF";
    std::string encoded;
    for (char const ch : words) {
        auto const c = static_cast<unsigned char>(ch);
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' || c == '~' || c == '*') {
            encoded += ch;
        } else if (c == ' ') {
            encoded += '+';
        } else {
            encoded += '%';
            encoded += digits[c >> 4];
            encoded += digits[c & 15];
        }
    }
    std::string out(url);
    if (std::size_t const at = out.find("%s"); at != std::string::npos)
        out.replace(at, 2, encoded);
    return out;
}

SearchRequest search_request_of(std::optional<std::string> const& url_query)
{
    SearchRequest request;
    if (!url_query)
        return request;
    for (auto const& [name, value] : query_fields(*url_query)) {
        if (name == "q")
            request.words = trimmed(value);
        else if (name == "use")
            request.use = value;
        else if (name == "name")
            request.name = trimmed(value);
        else if (name == "url")
            request.url = trimmed(value);
        else if (name == "forget")
            request.forget = true;
    }
    if (request.url && request.url->empty())
        request.url.reset();
    return request;
}

std::string search_choice_page(SearchRequest const& view, std::string_view current_name, std::string_view current_url,
    std::string_view notice)
{
    return search_choice_page(view, current_name, current_url, notice, search_engines());
}

std::string search_choice_page(SearchRequest const& view, std::string_view current_name, std::string_view current_url,
    std::string_view notice, std::span<SearchEngine const> offered)
{
    std::string const words_field = view.words.empty() ? std::string() : "&q=" + encode_query_value(view.words);
    std::string body = "<div class=\"top\"><h1>Search engine</h1></div>\n";
    if (!notice.empty())
        body += "<p class=\"notice\">" + html_escape(notice) + "</p>\n";
    body += "<div class=\"card\">\n<div class=\"section\"><p class=\"explain\">";
    if (!view.words.empty())
        body += "You typed <b>" + html_escape(view.words) + "</b>, which is not a web address. ";
    body += "Sashfold does not pick a search engine for you, and nothing you type is sent to one until you choose. ";
    body += offered.empty() ? "Enter the one that words typed into the address bar should go to. "
                            : "Choose the one that words typed into the address bar should go to. ";
    body += "You can change it here at any time, from <i>Settings</i> in the main menu.</p></div>\n";
    bool listed = false;
    for (SearchEngine const& engine : offered) {
        bool const chosen = !current_url.empty() && current_url == engine.url;
        listed = listed || chosen;
        body += "<div class=\"item\"><div class=\"what\"><span class=\"name\">" + html_escape(engine.name) + "</span><div class=\"sub\">"
            + html_escape(engine.url) + "</div></div><div class=\"do\">";
        if (chosen)
            body += "<span class=\"sure\" style=\"color: var(--chosen-text)\">In use</span>";
        else
            body += "<a class=\"button\" href=\"about:search?use=" + std::string(engine.id) + html_escape(words_field) + "\">Use "
                + html_escape(engine.name) + "</a>";
        body += "</div></div>\n";
    }
    if (!current_url.empty() && !listed) {
        body += "<div class=\"item\"><div class=\"what\"><span class=\"name\">" + html_escape(current_name) + "</span><div class=\"sub\">"
            + html_escape(current_url) + "</div></div><div class=\"do\"><span class=\"sure\" style=\"color: var(--chosen-text)\">In use</span></div></div>\n";
    }
    body += "<div class=\"foot\"><p class=\"explain\">";
    body += offered.empty() ? "Your search engine: its name, and the address a search goes to, with <b>%s</b> where the words go. "
                              "To find that address, search for something on the engine's own site and copy the address of the "
                              "results page, then put %s where your words are."
                            : "Any other: its name, and the address a search goes to, with <b>%s</b> where the words go.";
    body += "</p><form class=\"line\" action=\"about:search\">";
    if (!view.words.empty())
        body += "<input type=\"hidden\" name=\"q\" value=\"" + html_escape(view.words) + "\">";
    body += "<input name=\"name\" placeholder=\"Name\" value=\"" + html_escape(view.name.value_or("")) + "\">"
            "<input class=\"wide\" name=\"url\" placeholder=\"https://search.example/?q=%s\" value=\""
        + html_escape(view.url.value_or("")) + "\"><button>Use this one</button></form>";
    if (!current_url.empty())
        body += "<p class=\"explain\" style=\"margin: 0\"><a href=\"about:search?forget=1\">Use none</a>: words typed into the address bar "
                "then open this page again.</p>";
    body += "</div>\n</div>\n";
    return internal_page("Search engine", body, manager_page_style());
}

}
