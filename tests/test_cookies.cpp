#include "Test.h"

#include "net/Cookies.h"
#include "net/Url.h"

using namespace sashfold;
using namespace sashfold::net;

namespace {

Url url_of(std::string const& text)
{
    auto const url = parse_url(text);
    CHECK(url.has_value());
    return url ? *url : Url {};
}

std::vector<Header> set_cookie(std::initializer_list<char const*> values)
{
    std::vector<Header> headers;
    headers.push_back({ "Server", "test" });
    for (char const* value : values)
        headers.push_back({ "Set-Cookie", value });
    return headers;
}

}

int main()
{
    // The cookie-date grammar (RFC 6265 §5.1.1) in its natural habitats.
    CHECK_EQ(parse_cookie_date("Wed, 09 Jun 2021 10:18:14 GMT").value_or(0),
        std::int64_t { 1623233894 });
    CHECK_EQ(parse_cookie_date("09-Jun-21 10:18:14").value_or(0), std::int64_t { 1623233894 });
    CHECK_EQ(parse_cookie_date("Jun 9 2021 10:18:14").value_or(0), std::int64_t { 1623233894 });
    CHECK_EQ(parse_cookie_date("Thu, 01 Jan 1970 00:00:00 GMT").value_or(-1), std::int64_t { 0 });
    // Two-digit years split at 70.
    CHECK_EQ(parse_cookie_date("31-Dec-69 23:59:59").value_or(0), std::int64_t { 3155759999 });
    CHECK(parse_cookie_date("01-Jan-70 00:00:00").value_or(-1) == 0);
    CHECK(!parse_cookie_date("Jun 2021 10:18:14").has_value()); // no day
    CHECK(!parse_cookie_date("32 Jun 2021 10:18:14").has_value()); // day out of range
    CHECK(!parse_cookie_date("09 Jun 12345 10:18:14").has_value()); // 5-digit year token

    std::int64_t const now = 1'700'000'000;
    Url const page = url_of("http://example.com/shop/cart");
    Url const secure_page = url_of("https://example.com/shop/cart");

    // Basics: store, send back, and keep to the host.
    {
        CookieJar jar;
        jar.store(page, nullptr, set_cookie({ "sid=abc123" }), now);
        CHECK_EQ(jar.cookie_header(page, nullptr, now), std::string("sid=abc123"));
        CHECK_EQ(jar.cookie_header(url_of("http://other.com/"), nullptr, now), std::string(""));
        // Host-only: the bare domain does not leak to subdomains.
        CHECK_EQ(jar.cookie_header(url_of("http://sub.example.com/"), nullptr, now),
            std::string(""));
    }

    // Domain attribute widens to subdomains; a foreign domain drops the cookie.
    {
        CookieJar jar;
        Url const www = url_of("http://www.example.com/");
        jar.store(www, nullptr, set_cookie({ "wide=1; Domain=example.com", "bad=1; Domain=other.com" }),
            now);
        CHECK_EQ(jar.size(), std::size_t { 1 });
        CHECK_EQ(jar.cookie_header(url_of("http://example.com/"), nullptr, now),
            std::string("wide=1"));
        CHECK_EQ(jar.cookie_header(url_of("http://deep.sub.example.com/"), nullptr, now),
            std::string("wide=1"));
        CHECK_EQ(jar.cookie_header(url_of("http://notexample.com/"), nullptr, now),
            std::string(""));
    }

    // Paths: the default path comes from the request; matching is prefix-wise.
    {
        CookieJar jar;
        jar.store(page, nullptr, set_cookie({ "here=1" }), now); // default path /shop
        jar.store(page, nullptr, set_cookie({ "everywhere=1; Path=/" }), now);
        CHECK_EQ(jar.cookie_header(url_of("http://example.com/shop/checkout"), nullptr, now),
            std::string("here=1; everywhere=1")); // longer path first
        CHECK_EQ(jar.cookie_header(url_of("http://example.com/blog"), nullptr, now),
            std::string("everywhere=1"));
        CHECK_EQ(jar.cookie_header(url_of("http://example.com/shopping"), nullptr, now),
            std::string("everywhere=1")); // /shop does not match /shopping
    }

    // Secure: https-only in both directions.
    {
        CookieJar jar;
        jar.store(page, nullptr, set_cookie({ "s=1; Secure" }), now);
        CHECK_EQ(jar.size(), std::size_t { 0 }); // refused over http
        jar.store(secure_page, nullptr, set_cookie({ "s=1; Secure" }), now);
        CHECK_EQ(jar.size(), std::size_t { 1 });
        CHECK_EQ(jar.cookie_header(secure_page, nullptr, now), std::string("s=1"));
        CHECK_EQ(jar.cookie_header(page, nullptr, now), std::string(""));
    }

    // Expiry: Max-Age wins over Expires; zero or negative deletes.
    {
        CookieJar jar;
        jar.store(page, nullptr,
            set_cookie({ "t=1; Max-Age=50; Expires=Wed, 09 Jun 2021 10:18:14 GMT" }), now);
        CHECK_EQ(jar.cookie_header(page, nullptr, now + 49), std::string("t=1"));
        CHECK_EQ(jar.cookie_header(page, nullptr, now + 51), std::string(""));
        jar.store(page, nullptr, set_cookie({ "t=1; Max-Age=100" }), now);
        jar.store(page, nullptr, set_cookie({ "t=gone; Max-Age=0" }), now);
        CHECK_EQ(jar.cookie_header(page, nullptr, now + 1), std::string(""));
        // A lifetime of more seconds than an int counts is a long one: the
        // cookie is kept past the session, not for the session alone.
        jar.store(page, nullptr, set_cookie({ "long=1; Max-Age=3000000000", "longer=1; Max-Age=99999999999999999999" }), now);
        std::vector<Cookie> const kept = jar.list();
        CHECK_EQ(kept.size(), std::size_t { 2 });
        for (Cookie const& cookie : kept)
            CHECK(cookie.expires.has_value() && *cookie.expires >= now + 3000000000);
    }

    // Replacement: same (name, domain, path) overwrites in place.
    {
        CookieJar jar;
        jar.store(page, nullptr, set_cookie({ "v=old" }), now);
        jar.store(page, nullptr, set_cookie({ "v=new" }), now);
        CHECK_EQ(jar.size(), std::size_t { 1 });
        CHECK_EQ(jar.cookie_header(page, nullptr, now), std::string("v=new"));
    }

    // No cookie is for everyone below a public suffix; the host that is one
    // has its own, which goes to no other.
    {
        CookieJar jar;
        jar.store(url_of("https://a.github.io/"), nullptr, set_cookie({ "all=1; Domain=github.io", "mine=1; Domain=a.github.io" }), now);
        jar.store(url_of("https://shop.co.uk/"), nullptr, set_cookie({ "all=1; Domain=co.uk" }), now);
        CHECK_EQ(jar.size(), std::size_t { 1 });
        CHECK_EQ(jar.cookie_header(url_of("https://b.github.io/"), nullptr, now), std::string(""));
        jar.store(url_of("https://github.io/"), nullptr, set_cookie({ "own=1; Domain=github.io" }), now);
        CHECK_EQ(jar.cookie_header(url_of("https://github.io/"), nullptr, now), std::string("own=1"));
        CHECK_EQ(jar.cookie_header(url_of("https://b.github.io/"), nullptr, now), std::string(""));
        // Nor is one that an older file has.
        CookieJar read;
        read.load(".github.io\tTRUE\t/\tFALSE\t0\tall\t1\n.example.com\tTRUE\t/\tFALSE\t0\tsite\t1\n", now);
        CHECK_EQ(read.size(), std::size_t { 1 });
    }

    // Two hosts of one site are no third parties to each other.
    {
        CookieJar jar;
        Url const www = url_of("https://www.example.com/");
        Url const api = url_of("https://api.example.com/");
        jar.store(api, &www, set_cookie({ "sid=1" }), now);
        CHECK_EQ(jar.cookie_header(api, &www, now), std::string("sid=1"));
        Url const one = url_of("https://one.github.io/");
        Url const other = url_of("https://other.github.io/");
        jar.store(one, &other, set_cookie({ "no=1" }), now);
        CHECK_EQ(jar.cookie_header(one, nullptr, now), std::string(""));
    }

    // The third-party gate: a page of another site closes the jar entirely.
    {
        CookieJar jar;
        Url const first_party = url_of("http://news.site/");
        jar.store(page, &first_party, set_cookie({ "track=me" }), now);
        CHECK_EQ(jar.size(), std::size_t { 0 });
        // Same-host first party behaves as first-party.
        Url const same = url_of("http://example.com/");
        jar.store(page, &same, set_cookie({ "ok=1" }), now);
        CHECK_EQ(jar.size(), std::size_t { 1 });
        // Stored first-party cookies do not travel on third-party requests.
        CHECK_EQ(jar.cookie_header(page, &first_party, now), std::string(""));
        CHECK_EQ(jar.cookie_header(page, &same, now), std::string("ok=1"));
    }

    // A page's script neither sees an HttpOnly cookie, nor makes one, nor
    // writes over one or takes it away; the server does all of it.
    {
        CookieJar jar;
        Url const site = url_of("https://example.com/");
        jar.store(site, nullptr, set_cookie({ "sid=secret; HttpOnly; Path=/", "theme=dark; Path=/" }), now);
        CHECK_EQ(jar.cookie_header(site, nullptr, now), std::string("sid=secret; theme=dark"));
        CHECK_EQ(jar.cookie_header(site, nullptr, now, true), std::string("theme=dark"));
        jar.store(site, nullptr, set_cookie({ "sid=mine; Path=/", "sid=; Max-Age=0; Path=/", "own=1; HttpOnly; Path=/", "theme=light; Path=/" }), now, true);
        CHECK_EQ(jar.cookie_header(site, nullptr, now), std::string("sid=secret; theme=light"));
        jar.store(site, nullptr, set_cookie({ "sid=next; HttpOnly; Path=/" }), now);
        CHECK_EQ(jar.cookie_header(site, nullptr, now), std::string("sid=next; theme=light"));
    }

    // The jar as a cookies.txt file and back: an HttpOnly cookie, a
    // domain cookie with a date, a secure one and a session one each keep
    // what they are; one that expired between is left behind; the header
    // the copy assembles is the header the original sends; comments and
    // broken lines are skipped; a second read replaces, never doubles.
    {
        CookieJar jar;
        Url const site = url_of("https://example.com/dir/page");
        CHECK_EQ(jar.changes(), std::uint64_t { 0 });
        jar.store(site, nullptr,
            set_cookie({ "sid=abc; HttpOnly; Path=/", "theme=dark; Expires=Wed, 09 Jun 2031 10:18:14 GMT; Domain=example.com",
                "s=1; Secure", "old=1; Max-Age=1" }),
            now);
        CHECK_EQ(jar.size(), std::size_t { 4 });
        CHECK(jar.changes() >= 4);
        std::string const text = jar.serialize();
        CHECK(text.starts_with("# Netscape HTTP Cookie File\n"));
        CHECK(text.find("#HttpOnly_example.com\tFALSE\t/\tFALSE\t0\tsid\tabc\n") != std::string::npos);
        CHECK(text.find(".example.com\tTRUE\t/dir\tFALSE\t1938766694\ttheme\tdark\n") != std::string::npos);
        CHECK(text.find("example.com\tFALSE\t/dir\tTRUE\t0\ts\t1\n") != std::string::npos);
        CHECK(text.find("\told\t1\n") != std::string::npos);
        CookieJar copy;
        copy.load(text, now + 5);
        CHECK_EQ(copy.size(), std::size_t { 3 });
        CHECK(copy.changes() >= 3);
        CHECK_EQ(copy.cookie_header(site, nullptr, now + 5), jar.cookie_header(site, nullptr, now + 5));
        // Over plain http the secure cookie stays home; the longer path first.
        CHECK_EQ(copy.cookie_header(url_of("http://example.com/dir/x"), nullptr, now + 5), std::string("theme=dark; sid=abc"));
        CHECK_EQ(copy.serialize(), copy.serialize());
        copy.load("# a comment\nnot a cookie line\n\tshort\n", now);
        CHECK_EQ(copy.size(), std::size_t { 3 });
        copy.load(text, now + 5);
        CHECK_EQ(copy.size(), std::size_t { 3 });
    }

    // What a cookie says of requests from other sites is kept, and through
    // the file; a word that is none of the three is nothing said.
    {
        CookieJar jar;
        Url const site = url_of("https://example.com/");
        jar.store(site, nullptr, set_cookie({ "a=1; Path=/; SameSite=Lax" }), now);
        jar.store(site, nullptr, set_cookie({ "b=1; Path=/; SameSite=None; Secure" }), now);
        jar.store(site, nullptr, set_cookie({ "c=1; Path=/; SameSite=sometimes" }), now);
        jar.store(site, nullptr, set_cookie({ "d=1; Path=/" }), now);
        CookieJar copy;
        copy.load(jar.serialize(), now);
        CHECK_EQ(copy.serialize(), jar.serialize());
        for (CookieJar const* const one : { &jar, &copy }) {
            std::string modes;
            for (Cookie const& cookie : one->list())
                modes += cookie.name + ":" + cookie.same_site + " ";
            CHECK_EQ(modes, std::string("a:lax b:none c: d: "));
        }
    }

    // When a cookie was first set is kept — through being set again, and
    // through the file — and cookies are dropped by it: those first set at
    // or after a moment, or all of them.
    {
        CookieJar jar;
        Url const site = url_of("https://example.com/");
        Url const other = url_of("https://other.example/");
        jar.store(site, nullptr, set_cookie({ "early=1; Path=/" }), now);
        jar.store(other, nullptr, set_cookie({ "middle=1; Path=/" }), now + 3600);
        jar.store(site, nullptr, set_cookie({ "late=1; Path=/" }), now + 7200);
        jar.store(site, nullptr, set_cookie({ "early=2; Path=/" }), now + 7300); // set again: as old as it was
        std::string const text = jar.serialize();
        CHECK(text.find("example.com\tFALSE\t/\tFALSE\t0\tearly\t2\n#Stored\t" + std::to_string(now) + "\texample.com\t/\tearly\n") != std::string::npos);
        CHECK(text.find("#Stored\t" + std::to_string(now + 7200) + "\texample.com\t/\tlate\n") != std::string::npos);
        // The file read back clears the same way.
        CookieJar copy;
        copy.load(text, now + 7400);
        CHECK_EQ(copy.serialize(), text);
        for (CookieJar* const one : { &jar, &copy }) {
            std::uint64_t const before = one->changes();
            CHECK_EQ(one->clear_since(now + 9000), std::size_t { 0 }); // nothing that late
            CHECK_EQ(one->changes(), before);
            CHECK_EQ(one->clear_since(now + 7200), std::size_t { 1 }); // the moment itself is included
            CHECK(one->changes() > before);
            CHECK_EQ(one->cookie_header(site, nullptr, now + 7400), std::string("early=2"));
            CHECK_EQ(one->clear_since(now + 1), std::size_t { 1 });
            CHECK_EQ(one->cookie_header(other, nullptr, now + 7400), std::string(""));
            CHECK_EQ(one->size(), std::size_t { 1 });
            CHECK_EQ(one->clear_since(0), std::size_t { 1 }); // all of them
            CHECK_EQ(one->size(), std::size_t { 0 });
        }
        // A cookie another program's file brought, with no word of when it
        // was set, is old: only "all" takes it.
        CookieJar foreign;
        foreign.load("example.com\tFALSE\t/\tFALSE\t0\tplain\t1\n#Stored\tnot-a-number\texample.com\t/\tplain\n#Stored\t5\n", now);
        CHECK_EQ(foreign.size(), std::size_t { 1 });
        CHECK_EQ(foreign.clear_since(1), std::size_t { 0 });
        CHECK_EQ(foreign.clear_since(0), std::size_t { 1 });
    }

    // Whoever watches a jar hears of every change, in order, with its cause,
    // and may ask the jar about it.
    {
        CookieJar jar;
        std::string heard;
        jar.watch([&](CookieChange const& change) {
            heard += (change.removed ? "-" : "+") + change.cookie.name + "=" + change.cookie.value + ":" + std::string(change.cause) + "/"
                + std::to_string(jar.size()) + " ";
        });
        jar.store(page, nullptr, set_cookie({ "a=1", "gone=1; Max-Age=0" }), now);
        CHECK_EQ(heard, std::string("+a=1:explicit/1 "));
        heard.clear();
        jar.store(page, nullptr, set_cookie({ "a=2" }), now);
        CHECK_EQ(heard, std::string("-a=1:overwrite/1 +a=2:explicit/1 "));
        heard.clear();
        jar.store(page, nullptr, set_cookie({ "a=3; Max-Age=0" }), now);
        CHECK_EQ(heard, std::string("-a=2:expired_overwrite/0 "));
        heard.clear();
        jar.store(page, nullptr, set_cookie({ "b=1; Max-Age=10" }), now);
        jar.store(page, nullptr, set_cookie({ "c=1" }), now + 20);
        CHECK_EQ(heard, std::string("+b=1:explicit/1 +c=1:explicit/1 -b=1:expired/1 "));
        heard.clear();
        CHECK_EQ(jar.remove([](Cookie const&) { return true; }), std::size_t { 1 });
        CHECK_EQ(heard, std::string("-c=1:explicit/0 "));
    }

    return sashfold::test::report("cookies");
}
