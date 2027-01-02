#include "net/PublicSuffix.h"

#include "core/Ascii.h"

#include <algorithm>
#include <optional>

namespace sashfold::net {

namespace {

std::string ascii_lowercase(std::string_view text)
{
    std::string out(text);
    for (char& c : out)
        c = static_cast<char>(to_ascii_lowercase(static_cast<unsigned char>(c)));
    return out;
}

std::uint8_t kinds_of(std::string_view name)
{
    std::span<SuffixRule const> const rules = public_suffix_rules();
    auto const found = std::ranges::lower_bound(rules, name, {}, &SuffixRule::name);
    return found != rules.end() && found->name == name ? found->kinds : std::uint8_t { 0 };
}

bool is_address(std::string_view host)
{
    return host.empty() || host.front() == '['
        || std::ranges::all_of(host, [](char c) { return is_ascii_digit(static_cast<unsigned char>(c)) || c == '.'; });
}

// What is left of a name past its first label; nothing past the last.
std::string_view past_label(std::string_view name)
{
    std::size_t const dot = name.find('.');
    return dot == std::string_view::npos ? std::string_view() : name.substr(dot + 1);
}

// The public suffix a host ends in, which may be all of it. The longest rule
// that fits it is the one that holds, and an exception holds over any.
std::string_view suffix_of(std::string_view host)
{
    std::string_view last = host;
    for (std::string_view name = host; !name.empty(); name = past_label(name)) {
        std::uint8_t const kinds = kinds_of(name);
        std::string_view const above = past_label(name);
        if (kinds & SuffixRule::Excepted)
            return above;
        if ((kinds & SuffixRule::Itself) || (!above.empty() && (kinds_of(above) & SuffixRule::Below)))
            return name;
        last = name;
    }
    return last;
}

}

std::string registrable_domain(std::string_view host)
{
    std::string const whole = ascii_lowercase(host);
    if (is_address(whole))
        return whole;
    // (A name may be written with the root's dot at its end.)
    std::string_view const name = std::string_view(whole).substr(0, whole.size() - (whole.ends_with('.') ? 1 : 0));
    std::string_view const suffix = suffix_of(name);
    if (suffix.size() >= name.size())
        return whole;
    std::string_view const before = name.substr(0, name.size() - suffix.size() - 1);
    std::size_t const dot = before.rfind('.');
    return whole.substr(dot == std::string_view::npos ? 0 : dot + 1);
}

bool is_public_suffix(std::string_view host)
{
    std::string const whole = ascii_lowercase(host);
    if (is_address(whole))
        return false;
    std::string_view const name = std::string_view(whole).substr(0, whole.size() - (whole.ends_with('.') ? 1 : 0));
    return suffix_of(name) == name;
}

std::string site_of(Url const& url)
{
    if (url.scheme == "file")
        return "file:";
    if (url.scheme == "blob") {
        std::optional<Url> const made_by = parse_url(url.serialize_path());
        return made_by && made_by->scheme != "blob" ? site_of(*made_by) : "null";
    }
    if (url.host.empty() || url.serialize_origin() == "null")
        return "null";
    return url.scheme + "://" + registrable_domain(url.serialize_host());
}

}
