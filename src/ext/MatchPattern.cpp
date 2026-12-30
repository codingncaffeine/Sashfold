#include "ext/MatchPattern.h"

#include <array>

namespace sashfold::ext {

namespace {

constexpr std::array<std::string_view, 9> known_schemes { "http", "https", "ws", "wss", "ftp", "file", "data", "urn",
    "about" };

bool known_scheme(std::string_view scheme)
{
    for (std::string_view const known : known_schemes) {
        if (scheme == known)
            return true;
    }
    return scheme == "chrome-extension" || scheme == "moz-extension";
}

std::string lowered(std::string_view text)
{
    std::string out(text);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

}

bool glob_matches(std::string_view glob, std::string_view text, bool question_marks)
{
    // The two-finger walk: on a mismatch after a star, the star takes one
    // more character and the walk resumes behind it.
    std::size_t g = 0;
    std::size_t t = 0;
    std::size_t star = std::string_view::npos;
    std::size_t star_text = 0;
    while (t < text.size()) {
        if (g < glob.size() && glob[g] == '*') {
            star = g++;
            star_text = t;
        } else if (g < glob.size() && (glob[g] == text[t] || (question_marks && glob[g] == '?'))) {
            ++g;
            ++t;
        } else if (star != std::string_view::npos) {
            g = star + 1;
            t = ++star_text;
        } else {
            return false;
        }
    }
    while (g < glob.size() && glob[g] == '*')
        ++g;
    return g == glob.size();
}

std::optional<MatchPattern> MatchPattern::parse(std::string_view text, std::string* wrong)
{
    auto const no = [wrong](char const* words) {
        if (wrong)
            *wrong = words;
        return std::optional<MatchPattern>();
    };
    MatchPattern pattern;
    pattern.m_text = std::string(text);
    if (text == "<all_urls>") {
        pattern.m_all_urls = true;
        return pattern;
    }
    std::size_t const colon = text.find(':');
    if (colon == std::string_view::npos || colon == 0)
        return no("Missing scheme separator.");
    std::string const scheme = lowered(text.substr(0, colon));
    if (scheme == "*")
        pattern.m_any_scheme = true;
    else if (known_scheme(scheme))
        pattern.m_scheme = scheme;
    else
        return no(text.substr(colon).starts_with("://") ? "Invalid scheme." : "Missing scheme separator.");
    std::string_view rest = text.substr(colon + 1);
    // The schemes without an authority (data:text/html,*  urn:*  about:blank)
    // are a scheme and a path, and nothing more.
    if (scheme == "data" || scheme == "urn" || scheme == "about") {
        if (rest.empty())
            return no("Empty path.");
        pattern.m_any_host = true;
        pattern.m_path = std::string(rest);
        return pattern;
    }
    if (!rest.starts_with("//"))
        return no("Missing scheme separator.");
    rest.remove_prefix(2);
    std::size_t const slash = rest.find('/');
    if (slash == std::string_view::npos)
        return no("Empty path.");
    std::string_view host = rest.substr(0, slash);
    pattern.m_path = std::string(rest.substr(slash));
    if (scheme == "file") {
        // file:///path: any host there is counts as none.
        pattern.m_any_host = true;
        return pattern;
    }
    if (host.empty())
        return no("Empty host.");
    // A port, Chrome's way: digits or a star behind the last colon of a
    // host that is no IPv6 literal's inside.
    if (std::size_t const port_at = host.rfind(':'); port_at != std::string_view::npos && host.find(']', port_at) == std::string_view::npos) {
        std::string_view const port = host.substr(port_at + 1);
        host = host.substr(0, port_at);
        if (port != "*") {
            if (port.empty() || port.size() > 5)
                return no("Invalid port.");
            std::uint32_t value = 0;
            for (char const c : port) {
                if (c < '0' || c > '9')
                    return no("Invalid port.");
                value = value * 10 + static_cast<std::uint32_t>(c - '0');
            }
            if (value > 65535)
                return no("Invalid port.");
            pattern.m_port = static_cast<std::uint16_t>(value);
        }
    }
    if (host == "*") {
        pattern.m_any_host = true;
    } else if (host.starts_with("*.")) {
        pattern.m_subdomains = true;
        host.remove_prefix(2);
    }
    if (!pattern.m_any_host) {
        if (host.empty() || host.find('*') != std::string_view::npos)
            return no("Invalid host wildcard.");
        if (host.size() >= 2 && host.front() == '[' && host.back() == ']')
            host = host.substr(1, host.size() - 2);
        pattern.m_host = lowered(host);
    }
    return pattern;
}

bool MatchPattern::scheme_matches(std::string_view scheme) const
{
    if (m_all_urls)
        return scheme == "http" || scheme == "https" || scheme == "ws" || scheme == "wss" || scheme == "ftp"
            || scheme == "file" || scheme == "data";
    if (m_any_scheme)
        return scheme == "http" || scheme == "https" || scheme == "ws" || scheme == "wss";
    return scheme == m_scheme;
}

bool MatchPattern::host_matches(net::Url const& url) const
{
    if (m_all_urls || m_any_host)
        return true;
    std::string const host = lowered(url.host);
    if (m_port && url.port != m_port) {
        // A URL on its scheme's own port carries none; a pattern that names
        // that port still means it.
        bool const is_default = !url.port
            && ((*m_port == 80 && (url.scheme == "http" || url.scheme == "ws"))
                || (*m_port == 443 && (url.scheme == "https" || url.scheme == "wss"))
                || (*m_port == 21 && url.scheme == "ftp"));
        if (!is_default)
            return false;
    }
    if (host == m_host)
        return true;
    if (!m_subdomains || host.size() <= m_host.size())
        return false;
    return host.ends_with(m_host) && host[host.size() - m_host.size() - 1] == '.';
}

bool MatchPattern::matches_origin(net::Url const& url) const
{
    return scheme_matches(url.scheme) && host_matches(url);
}

bool MatchPattern::matches(net::Url const& url) const
{
    if (!matches_origin(url))
        return false;
    if (m_all_urls)
        return true;
    std::string path = url.serialize_path();
    if (path.empty())
        path = "/";
    // A pattern's path is read against the path and the query together,
    // and a path alone that fits is enough whatever the query says.
    if (url.query && glob_matches(m_path, path + "?" + *url.query, false))
        return true;
    return glob_matches(m_path, path, false);
}

bool MatchPattern::covers(MatchPattern const& other) const
{
    if (m_all_urls || m_text == other.m_text)
        return true;
    if (other.m_all_urls)
        return false;
    bool const web = other.m_scheme == "http" || other.m_scheme == "https" || other.m_scheme == "ws" || other.m_scheme == "wss";
    if (m_any_scheme ? !(other.m_any_scheme || web) : other.m_any_scheme || m_scheme != other.m_scheme)
        return false;
    if (m_port && m_port != other.m_port)
        return false;
    if (m_any_host)
        return true;
    if (other.m_any_host)
        return false;
    if (m_host == other.m_host)
        return m_subdomains || !other.m_subdomains;
    return m_subdomains && other.m_host.size() > m_host.size() && other.m_host.ends_with(m_host)
        && other.m_host[other.m_host.size() - m_host.size() - 1] == '.';
}

}
