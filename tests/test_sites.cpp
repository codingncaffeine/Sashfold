#include "Test.h"

#include "core/Json.h"
#include "ui/InternalPages.h"
#include "ui/SitePage.h"
#include "ui/SiteRules.h"

#include <string>
#include <vector>

// What the reader says of single sites (ui/SiteRules.h) — the store, its
// two files, which hosts are the reader's own — and the site page
// (ui/SitePage.h): what its address asks, what it lists, and that nothing a
// site named reaches the markup unescaped.

using namespace sashfold;
using namespace sashfold::ui;

namespace {

bool holds(std::string const& text, std::string_view part) { return text.find(part) != std::string::npos; }

}

int main()
{
    // A machine of the reader's own: this computer, a private network, a
    // name with no dot. Anything else is a site of the web.
    {
        for (std::string_view const host : { "localhost", "LOCALHOST", "app.localhost", "printer.local", "router.lan", "nas.home.arpa",
                 "intranet", "127.0.0.1", "127.8.9.1", "10.0.0.5", "172.16.0.1", "172.31.255.255", "192.168.1.1", "169.254.3.4", "[::1]",
                 "[fe80::1]", "[fd12:3456::1]", "" })
            CHECK(is_local_host(host));
        for (std::string_view const host : { "example.org", "www.example.org", "172.15.0.1", "172.32.0.1", "192.169.1.1", "11.0.0.1",
                 "8.8.8.8", "localhost.example.org", "[2001:db8::1]", "local.example", "1.2.3" })
            CHECK(!is_local_host(host));
    }

    // Plain HTTP, allowed for a run of the browser: by host, whatever its case.
    {
        SiteRules rules;
        CHECK(!rules.plain_http_allowed("example.org"));
        rules.allow_plain_http("Example.ORG");
        CHECK(rules.plain_http_allowed("example.org"));
        CHECK(!rules.plain_http_allowed("www.example.org"));
        CHECK(rules.plain_http_hosts() == std::vector<std::string> { "example.org" });
        CHECK(rules.forget_plain_http("EXAMPLE.org"));
        CHECK(!rules.forget_plain_http("example.org"));
        CHECK(rules.plain_http_hosts().empty());
    }

    // Permissions: an answer by permission and origin, kept in a file that
    // reads back; a permission that is none is none; the count moves only
    // when something changed.
    {
        SiteRules rules;
        CHECK(rules.answer("popups", "https://example.org") == SiteRules::Answer::Unsaid);
        CHECK(rules.permissions_changes() == 0);
        CHECK(rules.set_answer("popups", "https://example.org", SiteRules::Answer::Allow));
        CHECK(rules.permissions_changes() == 1);
        CHECK(rules.set_answer("popups", "https://example.org", SiteRules::Answer::Allow)); // as it was
        CHECK(rules.permissions_changes() == 1);
        CHECK(rules.set_answer("autoplay", "https://example.org", SiteRules::Answer::Block));
        CHECK(rules.set_answer("popups", "http://other.example:8080", SiteRules::Answer::Block));
        CHECK(!rules.set_answer("geolocation", "https://example.org", SiteRules::Answer::Allow));
        CHECK(!rules.set_answer("popups", "", SiteRules::Answer::Allow));
        CHECK(rules.answer("popups", "https://example.org") == SiteRules::Answer::Allow);
        CHECK(rules.answer("autoplay", "https://example.org") == SiteRules::Answer::Block);
        CHECK(rules.answer("popups", "http://example.org") == SiteRules::Answer::Unsaid); // another origin
        CHECK(rules.said().size() == 3);
        std::string const text = rules.permissions_json();
        CHECK(JsonValue::parse(text).has_value());
        CHECK(holds(text, "{ \"site\": \"https://example.org\", \"permission\": \"popups\", \"answer\": \"allow\" }"));
        SiteRules read;
        CHECK(read.restore_permissions(text));
        CHECK(read.permissions_json() == text);
        CHECK(read.answer("popups", "http://other.example:8080") == SiteRules::Answer::Block);
        // Unsaid takes the answer away; a site forgotten loses every answer.
        CHECK(rules.set_answer("autoplay", "https://example.org", SiteRules::Answer::Unsaid));
        CHECK(rules.answer("autoplay", "https://example.org") == SiteRules::Answer::Unsaid);
        CHECK(rules.forget_site("https://example.org") == 1);
        CHECK(rules.forget_site("https://example.org") == 0);
        CHECK(rules.said().size() == 1);
        // A file that is not that file changes nothing; one with entries
        // that are none keeps the ones that are.
        std::uint64_t const count = read.permissions_changes();
        CHECK(!read.restore_permissions("[]"));
        CHECK(!read.restore_permissions("{ \"sites\": 3 }"));
        CHECK(!read.restore_permissions("not json"));
        CHECK(read.permissions_changes() == count);
        CHECK(read.restore_permissions("{ \"sites\": [ { \"site\": \"https://a.example\", \"permission\": \"geolocation\", \"answer\": \"allow\" },"
                                       " { \"site\": \"https://a.example\", \"permission\": \"popups\", \"answer\": \"maybe\" },"
                                       " { \"site\": 7, \"permission\": \"popups\", \"answer\": \"allow\" },"
                                       " { \"site\": \"https://b.example\", \"permission\": \"popups\", \"answer\": \"block\" } ] }"));
        CHECK(read.said().size() == 1);
        CHECK(read.answer("popups", "https://b.example") == SiteRules::Answer::Block);
        CHECK(SiteRules().permissions_json() == "{\n  \"version\": 1,\n  \"sites\": []\n}\n");
    }

    // Certificates gone on to, where they are kept: a host with a
    // fingerprint, once, in a file that reads back.
    {
        SiteRules rules;
        std::string const sha(64, 'a');
        rules.note_certificate("Self.Example", std::string(64, 'A'));
        rules.note_certificate("self.example", sha); // the same, again
        rules.note_certificate("self.example", "not hex");
        rules.note_certificate("", sha);
        CHECK(rules.certificates().size() == 1);
        CHECK(rules.certificates().front().first == "self.example" && rules.certificates().front().second == sha);
        CHECK(rules.certificates_changes() == 1);
        std::string const text = rules.certificates_json();
        CHECK(holds(text, "{ \"host\": \"self.example\", \"sha256\": \"" + sha + "\" }"));
        SiteRules read;
        CHECK(read.restore_certificates(text));
        CHECK(read.certificates() == rules.certificates());
        CHECK(!read.restore_certificates("{}"));
        CHECK(read.restore_certificates("{ \"exceptions\": [ { \"host\": \"x.example\", \"sha256\": \"short\" }, { \"host\": \"\", \"sha256\": \""
            + sha + "\" } ] }"));
        CHECK(read.certificates().empty());
        CHECK(rules.forget_certificate("SELF.example"));
        CHECK(!rules.forget_certificate("self.example"));
        CHECK(rules.certificates().empty());
    }

    // What an address of the page asks: a site by its origin, and of it a
    // permission, a cookie, everything it keeps (asked twice), an exception.
    // With no site named nothing is asked.
    {
        SiteRequest const plain = site_request_of(std::string("site=https%3A%2F%2Fexample.org"));
        CHECK(plain.site == "https://example.org" && !plain.acts());
        SiteRequest const permission = site_request_of(std::string("site=https://example.org&permission=popups&to=block"));
        CHECK(permission.acts() && permission.permission == std::optional<std::string>("popups") && permission.to == "block");
        SiteRequest const cookie = site_request_of(std::string("site=https://example.org&cookie=id&domain=example.org&path=%2Fa&in=Work"));
        CHECK(cookie.acts() && cookie.cookie_domain == "example.org" && cookie.cookie_path == "/a" && cookie.cookie_container == "Work");
        CHECK(!site_request_of(std::string("site=https://example.org&clear=1")).acts()); // asked once
        CHECK(site_request_of(std::string("site=https://example.org&clear=1&sure=1")).acts());
        CHECK(site_request_of(std::string("site=https://example.org&forget-http=1")).acts());
        CHECK(!site_request_of(std::string("clear=1&sure=1&permission=popups&to=allow")).acts());
        CHECK(site_request_of(std::string("q=exam")).search == "exam");
        CHECK(site_page_address("https://example.org") == "about:site?site=https%3A%2F%2Fexample.org");
        CHECK(site_view_address(permission) == "about:site?site=https%3A%2F%2Fexample.org");
        CHECK(site_view_address(SiteRequest {}) == "about:site");
    }

    // Sizes and moments, as the page writes them.
    {
        CHECK(size_words(0) == "0 bytes");
        CHECK(size_words(1) == "1 byte");
        CHECK(size_words(1023) == "1023 bytes");
        CHECK(size_words(1536) == "1.5 KB");
        CHECK(size_words(20 * 1024) == "20 KB");
        CHECK(size_words(3 * 1024 * 1024) == "3.0 MB");
        CHECK(date_words(0) == "1970-01-01 00:00 UTC");
        CHECK(date_words(1767225600) == "2026-01-01 00:00 UTC");
        CHECK(date_words(951782400 + 86399) == "2000-02-29 23:59 UTC");
        CHECK(date_words(-1) == "1969-12-31 23:59 UTC");
    }

    // The page for one site: its connection in words, its certificates,
    // what it may do with the address that changes each, its cookies with
    // the address that deletes each, and everything deleted asked twice.
    {
        SitePageContent content;
        content.view = site_request_of(std::string("site=https://example.org"));
        SitePageContent::Site site;
        site.origin = "https://example.org";
        site.host = "example.org";
        site.connection = "secure";
        site.protocol = "TLS 1.3";
        site.cipher_suite = "TLS_AES_128_GCM_SHA256";
        site.application_protocol = "h2";
        site.chain = { { "example.org", "CN=example.org", "An Authority", "CN=An Authority, O=Example", "2026-01-01 00:00 UTC", "2027-01-01 00:00 UTC",
            false, { "example.org", "www.example.org" }, "RSA, 2048 bits", "SHA-256 with RSA", "01:02", "AA:BB" } };
        site.permissions = { { "notifications", "Notifications", "The site asks before it may show any.", "ask" },
            { "popups", "Pop-ups", "A window opens only when you have just pressed something on the page.", "allow" } };
        site.cookies = { { "session", "example.org", "/", "", 14, false, true, true, "" },
            { "wide", "example.org", "/shop", "Work", 9, true, false, false, "2027-03-01 14:05 UTC" } };
        site.stored_items = 3;
        site.stored_bytes = 2048;
        site.blocked = 5;
        site.zoom = 125;
        content.site = site;
        std::string const page = site_page(content);
        CHECK(holds(page, "<h1>example.org</h1>"));
        CHECK(holds(page, "The connection is secure"));
        CHECK(holds(page, "TLS 1.3, TLS_AES_128_GCM_SHA256, HTTP/2"));
        CHECK(holds(page, "Issued by An Authority"));
        CHECK(holds(page, "For example.org, www.example.org"));
        CHECK(holds(page, "SHA-256 fingerprint: AA:BB"));
        CHECK(holds(page, "href=\"about:site?site=https%3A%2F%2Fexample.org&amp;permission=popups&amp;to=block\""));
        CHECK(holds(page, "<b>Allow</b>")); // what pop-ups are at now
        CHECK(holds(page, "href=\"about:site?site=https%3A%2F%2Fexample.org&amp;permission=notifications&amp;to=allow\""));
        CHECK(holds(page, "2 cookies, 2.0 KB in all"));
        CHECK(holds(page, "href=\"about:site?site=https%3A%2F%2Fexample.org&amp;cookie=session&amp;domain=example.org&amp;path=%2F&amp;in=\""));
        CHECK(holds(page, "for example.org and the sites under it, under /shop"));
        CHECK(holds(page, "Kept until 2027-03-01 14:05 UTC; in the Work container"));
        CHECK(holds(page, "sent over HTTPS only; hidden from the page's scripts"));
        CHECK(holds(page, "3 items, 2.0 KB"));
        CHECK(holds(page, "5 requests of this site's pages were refused"));
        CHECK(holds(page, "This site is shown at 125%."));
        CHECK(holds(page, "href=\"about:site?site=https%3A%2F%2Fexample.org&amp;clear=1\""));
        CHECK(!holds(page, "sure=1"));
        content.view = site_request_of(std::string("site=https://example.org&clear=1"));
        std::string const asked = site_page(content);
        CHECK(holds(asked, "Delete its cookies and everything it stored?"));
        CHECK(holds(asked, "clear=1&amp;sure=1"));
        // A site reached past a warning, or over plain HTTP by leave, says so
        // and offers the way back.
        content.view = site_request_of(std::string("site=https://example.org"));
        content.site->connection = "excepted";
        content.site->certificate_excepted = true;
        content.site->plain_http_allowed = true;
        std::string const excepted = site_page(content);
        CHECK(holds(excepted, "Not secure: you went on past a certificate warning"));
        CHECK(holds(excepted, "forget-certificate=1"));
        CHECK(holds(excepted, "forget-http=1"));
        CHECK(holds(excepted, "That lasts until Sashfold closes."));
        // A site that keeps nothing says so, and offers nothing to delete.
        content.site->cookies.clear();
        content.site->stored_items = 0;
        std::string const empty = site_page(content);
        CHECK(holds(empty, "This site has set no cookies and stored nothing on this computer."));
        CHECK(!holds(empty, "clear=1"));
    }

    // The list of sites, narrowed by the letters searched for.
    {
        SitePageContent content;
        content.sites = { { "https://example.org", 2, 4096, { "Pop-ups allowed" } }, { "http://plain.example", 0, 0, { "Plain HTTP allowed" } } };
        std::string const all = site_page(content);
        CHECK(holds(all, ">example.org</a>"));
        CHECK(holds(all, ">http://plain.example</a>")); // not HTTPS: its scheme is shown
        CHECK(holds(all, "2 cookies, 4.0 KB kept; Pop-ups allowed"));
        CHECK(holds(all, "2 sites"));
        content.view = site_request_of(std::string("q=PLAIN"));
        std::string const some = site_page(content);
        CHECK(holds(some, "1 site<"));
        CHECK(!holds(some, ">example.org</a>"));
        content.view = site_request_of(std::string("q=zzz"));
        CHECK(holds(site_page(content), "No site kept here has those letters in its name."));
        content.sites.clear();
        content.view = SiteRequest {};
        CHECK(holds(site_page(content), "No site has set a cookie, stored anything or been given a permission."));
    }

    // Nothing a site named reaches the markup as markup: its host, a
    // cookie's name, domain and path, a certificate's names, a container.
    {
        std::string const bad = "<script>alert(1)</script>\"'&";
        SitePageContent content;
        content.view = site_request_of("site=" + encode_query_value(bad));
        content.notice = bad;
        SitePageContent::Site site;
        site.origin = bad;
        site.host = bad;
        site.connection = "excepted";
        site.protocol = bad;
        site.cipher_suite = bad;
        site.application_protocol = bad;
        site.chain = { { bad, bad, bad, bad, bad, bad, true, { bad, bad }, bad, bad, bad, bad } };
        site.permissions = { { "popups", bad, bad, "ask" } };
        site.cookies = { { bad, bad, bad, bad, 1, true, true, true, bad } };
        site.certificate_excepted = true;
        site.plain_http_allowed = true;
        content.site = site;
        std::string const page = site_page(content);
        CHECK(!holds(page, "<script>alert"));
        CHECK(!holds(page, "alert(1)</script>"));
        content.site.reset();
        content.sites = { { bad, 1, 1, { bad } } };
        content.view = site_request_of("q=" + encode_query_value(bad));
        std::string const list = site_page(content);
        CHECK(!holds(list, "<script>alert"));
        CHECK(!holds(list, "alert(1)</script>"));
    }

    return sashfold::test::report("sites");
}
