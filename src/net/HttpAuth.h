#pragma once

// Signing in to a site that asks for it with a 401 (RFC 9110, section 11):
// what the server's WWW-Authenticate fields ask, the Authorization that
// answers them — Basic (RFC 7617) and Digest (RFC 7616: MD5 and SHA-256,
// with and without a session, auth and auth-int) — and what the reader
// signed in with, remembered until the program ends and sent ahead with
// what lies under the same folder.
//
// Of what a server offers, the strongest that is known here is answered. A
// scheme that is not known (Negotiate, NTLM, Bearer) is not answered.

#include "net/Http.h"
#include "net/Url.h"

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sashfold::net {

struct Credentials {
    std::string username; // UTF-8, both
    std::string password;

    friend bool operator==(Credentials const&, Credentials const&) = default;
};

// One challenge of a WWW-Authenticate field, its scheme and its parameters'
// names in lower case.
struct HttpChallenge {
    std::string scheme;
    std::string token; // what stands in place of parameters ("Negotiate TlRM...")
    std::vector<std::pair<std::string, std::string>> parameters;

    std::string const* parameter(std::string_view name) const;
    std::string realm() const; // as the server wrote it
};

// Every challenge of a field, which may hold several, in its order.
std::vector<HttpChallenge> parse_challenges(std::string_view field);
// The strongest that can be answered of the ones a response's headers make;
// nothing when none can.
std::optional<HttpChallenge> challenge_to_answer(std::vector<Header> const& headers);

// A realm to show or to tell of: UTF-8 as it is, anything else read as
// Latin-1.
std::string readable_realm(std::string_view realm);

std::string basic_answer(Credentials const& credentials);
// What a Digest is computed over beside the challenge and the credentials.
struct DigestOver {
    std::string_view method;
    std::string_view target; // the path and the query, as the request line has them
    std::vector<std::uint8_t> const* body = nullptr;
    std::string_view cnonce;
    std::uint32_t count = 1; // how often the server's nonce was used, this time too
};
std::string digest_answer(HttpChallenge const& challenge, Credentials const& credentials, DigestOver const& over);

// What was signed in with: by the site it was done under (`within`, below),
// the origin and the realm. Every member may be called from any thread.
class SignIns {
public:
    struct Kept {
        HttpChallenge challenge;
        Credentials credentials;
    };
    // To send with a request before it is asked for: that of the closest
    // folder above its address.
    std::optional<Kept> ahead(std::string_view within, Url const& url) const;
    std::optional<Kept> known(std::string_view within, Url const& url, HttpChallenge const& challenge) const;
    void remember(std::string_view within, Url const& url, HttpChallenge const& challenge, Credentials const& credentials);
    // They were refused. Others kept there meanwhile stay.
    void forget(std::string_view within, Url const& url, HttpChallenge const& challenge, Credentials const& refused);
    std::uint32_t next_count(std::string const& nonce);

    // What was signed in with since a time (unix seconds; 0: ever), or to
    // one host.
    std::size_t clear_since(std::int64_t since);
    std::size_t clear_host(std::string_view host);

private:
    struct Entry {
        std::string within;
        std::string origin;
        std::string host;
        Kept kept;
        std::vector<std::string> folders;
        std::int64_t at = 0;
    };
    Entry const* find(std::string_view within, std::string const& origin, HttpChallenge const& challenge) const;

    mutable std::mutex m_mutex;
    std::vector<Entry> m_entries; // the latest last
    std::map<std::string, std::uint32_t> m_counts; // by nonce
};

// Who is asked when nothing known answers a challenge. It is called on the
// thread of the request, which waits.
struct SignInQuestion {
    Url const& url;
    HttpChallenge const& challenge;
    ResponseHead const& head;
    // What the server refused just now, if anything was sent.
    std::optional<Credentials> refused;
};
struct SignInAnswer {
    std::optional<Credentials> credentials; // nothing: the response stays as it is
    std::optional<std::string> refusal; // ends the request
};
using SignInAsk = std::function<SignInAnswer(SignInQuestion const&)>;

// How a request signs in: what is remembered, for whom, and who is asked.
struct SignInWays {
    SignIns* kept = nullptr;
    // The site (net::registrable_domain) of the page the request is made
    // for; empty for a page's own document. What was signed in with
    // elsewhere is not sent from another site's page.
    std::string page_site;
    SignInAsk ask;
};

// One request's signing in, through every address it is led to.
class SignInTry {
public:
    explicit SignInTry(SignInWays const& ways)
        : m_ways(ways)
    {
    }
    // The Authorization to send, if any. `asked_for`: it answers a challenge
    // the server made to this very request.
    struct Sent {
        std::string value;
        bool asked_for = false;
    };
    std::optional<Sent> authorization(Url const& url, std::string_view method, std::string_view target, std::vector<std::uint8_t> const* body);

    enum class Next : std::uint8_t { Stays, Again, Refused };
    // The server answered 401: whether the request is to be made again, or
    // is ended (`refusal`).
    Next challenged(Url const& url, ResponseHead const& head, std::string& refusal);

private:
    std::string within(Url const& url) const;

    SignInWays const& m_ways;
    std::string m_url; // the address it is at
    std::optional<SignIns::Kept> m_sending;
    bool m_asked_for = false;
    bool m_own_tried = false; // the address's own user name and password
    int m_turns = 0;
};

}
