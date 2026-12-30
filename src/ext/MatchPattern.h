#pragma once

// Match patterns: how an extension's manifest names the pages it works on
// ("*://*.example.com/*", "<all_urls>"), and the globs beside them. One
// reader for both stores' spellings: Chrome's patterns may carry a port,
// Firefox's name ws, wss and data as schemes, and `*` as a scheme means
// http and https to both (Firefox adds ws and wss, which are added here).
//
// A pattern is scheme, host and path. The host is `*`, `*.` and a domain
// (the domain itself and everything under it), or one host exactly. The
// path is matched, with `*` for any run of characters, against the URL's
// path and its query when it has one; a pattern for an extension's host
// permissions is asked about the origin alone (`matches_origin`).

#include "net/Url.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace sashfold::ext {

class MatchPattern {
public:
    // Nullopt for text that is no pattern: an unknown scheme, a `*` inside
    // a host, a host with a path where a file needs none, no path at all.
    // `wrong`, when given, is then what is the matter with it.
    static std::optional<MatchPattern> parse(std::string_view text, std::string* wrong = nullptr);
    std::string const& path() const { return m_path; }

    bool matches(net::Url const& url) const;
    // The same with the path left out: whether the pattern covers anything
    // at the URL's scheme, host and port.
    bool matches_origin(net::Url const& url) const;
    // Whether this is "<all_urls>" or covers every host of http and https.
    bool covers_all_hosts() const { return m_all_urls || (m_any_host && (m_any_scheme || m_scheme == "http" || m_scheme == "https")); }
    bool is_all_urls() const { return m_all_urls; }
    // Whether every site the other pattern names is one of this one's: the
    // schemes, hosts and ports. Paths are left out, since a permission is
    // for a whole site.
    bool covers(MatchPattern const& other) const;
    std::string const& text() const { return m_text; }

    bool operator==(MatchPattern const& other) const { return m_text == other.m_text; }

private:
    bool scheme_matches(std::string_view scheme) const;
    bool host_matches(net::Url const& url) const;

    std::string m_text;
    bool m_all_urls = false;
    bool m_any_scheme = false; // "*": http, https, ws, wss
    std::string m_scheme;
    bool m_any_host = false;
    bool m_subdomains = false; // "*.example.com"
    std::string m_host; // lowercase
    std::optional<std::uint16_t> m_port; // absent: any port
    std::string m_path; // with its leading '/', `*` for any run
};

// Whether `text` fits the glob: `*` is any run of characters and `?` any
// one. This is the rule of a content script's include_globs and
// exclude_globs and of web_accessible_resources, and of a pattern's path.
bool glob_matches(std::string_view glob, std::string_view text, bool question_marks = true);

}
