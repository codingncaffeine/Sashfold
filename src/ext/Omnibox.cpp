#include "ext/Omnibox.h"

#include "core/Ascii.h"
#include "core/Unicode.h"

#include <charconv>
#include <cstdint>
#include <vector>

namespace sashfold::ext {

std::optional<std::string> after_keyword(std::string_view typed, std::string_view keyword)
{
    if (keyword.empty() || typed.size() <= keyword.size() || typed[keyword.size()] != ' ' || !ascii_ci_equals(typed.substr(0, keyword.size()), keyword))
        return std::nullopt;
    return std::string(typed.substr(keyword.size() + 1));
}

std::optional<std::string> plain_description(std::string_view marked)
{
    std::string out;
    std::vector<std::string> open;
    while (!marked.empty()) {
        std::size_t const next = marked.find_first_of("<&");
        out += marked.substr(0, next);
        if (next == std::string_view::npos)
            break;
        marked.remove_prefix(next);
        std::size_t const end = marked.find(marked.front() == '<' ? '>' : ';');
        if (end == std::string_view::npos)
            return std::nullopt;
        std::string_view inner = marked.substr(1, end - 1);
        bool const tag = marked.front() == '<';
        marked.remove_prefix(end + 1);
        if (!tag) {
            if (inner == "lt")
                out += '<';
            else if (inner == "gt")
                out += '>';
            else if (inner == "amp")
                out += '&';
            else if (inner == "quot")
                out += '"';
            else if (inner == "apos")
                out += '\'';
            else {
                if (!inner.starts_with('#'))
                    return std::nullopt;
                inner.remove_prefix(1);
                int const base = inner.starts_with('x') ? 16 : 10;
                if (base == 16)
                    inner.remove_prefix(1);
                std::uint32_t code = 0;
                auto const [stop, problem] = std::from_chars(inner.data(), inner.data() + inner.size(), code, base);
                if (inner.empty() || problem != std::errc() || stop != inner.data() + inner.size() || code == 0 || code > 0x10FFFF || (code >= 0xD800 && code < 0xE000))
                    return std::nullopt;
                append_utf8(out, static_cast<char32_t>(code));
            }
            continue;
        }
        bool const closing = inner.starts_with('/');
        if (closing)
            inner.remove_prefix(1);
        bool const alone = !closing && inner.ends_with('/');
        if (alone)
            inner.remove_suffix(1);
        std::string const name(inner.substr(0, inner.find_first_of(" \t\n")));
        if (name.empty() || (!is_ascii_alpha(static_cast<unsigned char>(name.front())) && name.front() != '_'))
            return std::nullopt;
        if (closing) {
            if (open.empty() || open.back() != name)
                return std::nullopt;
            open.pop_back();
        } else if (!alone) {
            open.push_back(name);
        }
    }
    if (!open.empty())
        return std::nullopt;
    return out;
}

std::string default_description(std::string text, std::string_view typed)
{
    if (std::size_t const place = text.find("%s"); place != std::string::npos)
        text.replace(place, 2, typed.empty() ? std::string_view("<input>") : typed);
    return text;
}

}
