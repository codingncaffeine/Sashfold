#pragma once

// Searching from the address bar. Words typed there that are no address go
// to a search engine — the one the reader chose. Sashfold comes with none
// chosen: the first search opens about:search, where the reader writes in
// the engine they use — its name, and the address a search goes to — or
// picks one of those on offer, listed in the alphabet's order with none
// marked. The choice is kept in the profile's settings. Pure: nothing here
// fetches.

#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace sashfold::ui {

struct SearchEngine {
    std::string_view id; // what the page's address names it by
    std::string_view name;
    std::string_view url; // where a search goes: its address, with %s where the words go
};

// The engines on offer, by name. The list a build comes with may be empty:
// the reader then writes their own in.
std::span<SearchEngine const> search_engines();
SearchEngine const* search_engine(std::string_view id);

// Whether an address can be searched with: http or https, with a %s in it.
bool search_url_valid(std::string_view url);
// The address of a search for some words: the %s of an engine's address
// given the words, as a query's value is written.
std::string search_address(std::string_view url, std::string_view words);

// What an address of about:search asks: the words to search for once an
// engine is chosen, the engine chosen by its id, or one written in.
struct SearchRequest {
    std::string words;
    std::optional<std::string> use;
    std::optional<std::string> name; // an engine written in: its name and its address
    std::optional<std::string> url;
    bool forget = false; // back to none chosen
    bool acts() const { return use || url || forget; }
};
SearchRequest search_request_of(std::optional<std::string> const& url_query);

// The page: the engines to choose from — `current` the name of the one
// chosen, empty for none — and what was just done or went wrong, in words.
// `offered` are the engines listed: a build's own, unless a test names others.
std::string search_choice_page(SearchRequest const& view, std::string_view current_name, std::string_view current_url,
    std::string_view notice);
std::string search_choice_page(SearchRequest const& view, std::string_view current_name, std::string_view current_url,
    std::string_view notice, std::span<SearchEngine const> offered);

}
