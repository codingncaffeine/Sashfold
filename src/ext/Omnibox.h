#pragma once

// What an extension says in the address bar once the reader has typed its
// keyword (the manifest's "omnibox") and a space: the words of its rows.

#include <optional>
#include <string>
#include <string_view>

namespace sashfold::ext {

// Whether what stands in the address bar is for the keyword's extension,
// and then what was written after the keyword and its space.
std::optional<std::string> after_keyword(std::string_view typed, std::string_view keyword);

// The words of a description written with Chrome's marks for its styles
// (<match>, <dim>, <url>, any other element the same): the marks taken out,
// the entities read. Nothing when it is not well-formed.
std::optional<std::string> plain_description(std::string_view marked);

// The first row's words, from the extension's own for it: "%s" stands for
// what was typed.
std::string default_description(std::string text, std::string_view typed);

}
