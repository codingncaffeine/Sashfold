#pragma once

// The cookie jar (RFC 6265): Set-Cookie parsing including the cookie-date
// grammar, domain and path matching, expiry, and per-request assembly — with
// the policy built in: THIRD-PARTY COOKIES ARE BLOCKED BY DEFAULT.
// A request whose host differs from the first-party (top-level document)
// host neither sends nor stores cookies. That is stricter than the spec —
// site-level grouping needs the public-suffix list, which arrives with the
// content-blocking era — and honest about it.
//
// The jar keeps no file of its own: it serializes to and reads from the
// Netscape cookies.txt format — what curl and wget read and write — and
// the shell's profile decides where that file lives and when it is
// written.

#include "net/Http.h"
#include "net/Url.h"

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::net {

struct Cookie {
    std::string name;
    std::string value;
    std::string domain; // canonical lowercase, no leading dot
    std::string path;
    bool host_only = true;
    bool secure = false;
    bool http_only = false;
    // What the site said of requests from other sites: "none", "lax" or
    // "strict"; empty when it said nothing.
    std::string same_site;
    std::optional<std::int64_t> expires; // unix seconds; absent = session cookie
    std::int64_t created = 0; // insertion order for the §5.4 sort
    // When it was first set, in unix seconds; 0 when that is not known (a
    // cookies file another program wrote). What "clear the last hour" goes by.
    std::int64_t stored = 0;
};

// One cookie put in a jar, or gone from it. `cause` is the word the
// extensions' API has for it: "explicit" (set, or dropped by hand),
// "overwrite" (another of its name took its place), "expired_overwrite"
// (that one had expired already), "expired", and "evicted" (for room).
struct CookieChange {
    Cookie cookie;
    bool removed = false;
    std::string_view cause = "explicit";
};

// A jar serves every fetch made for its container, and those run on several
// threads at once: every call takes the jar's lock.
class CookieJar {
public:
    // Stores every Set-Cookie header of a response received for url. A
    // null first_party means the request IS the top-level navigation.
    // `by_script`: a page's script sets it (document.cookie), which may
    // neither make an HttpOnly cookie nor touch one (RFC 6265 §5.3).
    void store(Url const& url, Url const* first_party,
        std::vector<Header> const& response_headers, std::int64_t now, bool by_script = false);

    // The Cookie header value for a request ("" = send no header).
    // `for_script`: what document.cookie shows, which is every one of them
    // but the HttpOnly ones.
    std::string cookie_header(Url const& url, Url const* first_party, std::int64_t now, bool for_script = false) const;

    std::size_t size() const
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        return m_cookies.size();
    }

    // The jar as a Netscape cookies.txt file: one cookie per line —
    // domain (a leading dot where subdomains count), the subdomain flag,
    // path, the secure flag, the expiry in Unix seconds (0 for a session
    // cookie), name, value — an HttpOnly cookie's line prefixed
    // `#HttpOnly_` as curl writes it. And a file read back, added to what
    // the jar holds, a cookie already expired left out.
    // When each cookie was first set goes into the file too, on a comment
    // line of its own after the cookie's (`#Stored`, the moment, then the
    // cookie's domain, path and name), which other readers of the format
    // pass over.
    std::string serialize() const;
    void load(std::string_view text, std::int64_t now);
    // Drops the cookies first set at or after a moment — every cookie for
    // 0 — and says how many went.
    std::size_t clear_since(std::int64_t since);
    // Every cookie kept, as it stands; and the ones `which` picks out
    // dropped — how many went.
    std::vector<Cookie> list() const;
    std::size_t remove(std::function<bool(Cookie const&)> const& which);
    // Moves whenever a cookie is stored, replaced, dropped or read in: a
    // host writes the jar out when it has moved.
    std::uint64_t changes() const
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        return m_changes;
    }

    // Called with every change, in order, on the thread that made it and with
    // the jar free again; set before the jar is used.
    void watch(std::function<void(CookieChange const&)> watcher) { m_watcher = std::move(watcher); }

private:
    std::vector<CookieChange> store_held(Url const& url, std::vector<Header> const& response_headers, std::int64_t now, bool by_script);
    std::size_t drop(std::function<bool(Cookie const&)> const& which);
    void tell(std::vector<CookieChange> const& changes) const;

    std::function<void(CookieChange const&)> m_watcher;
    mutable std::mutex m_mutex;
    std::vector<Cookie> m_cookies;
    std::int64_t m_counter = 0; // creation tiebreaker
    std::uint64_t m_changes = 0;
};

// Exposed for tests: RFC 6265 §5.1.1 cookie-date -> unix seconds.
std::optional<std::int64_t> parse_cookie_date(std::string_view text);

}
