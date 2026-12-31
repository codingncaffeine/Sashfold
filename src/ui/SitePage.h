#pragma once

// about:site: what is known of one site, and what the reader has said of
// it — how its pages came (the protocol, the cipher, the certificates the
// server showed), what it may do, the cookies it set and what it stored,
// each of them to be changed or deleted there. With no site named, every
// site that has anything kept, to go to. The dot at the left of the address
// bar leads here. It is laid out as the settings page is, and acts the same
// way: a link of the page names what is asked in the page's own address,
// the shell does it and draws the page again. Pure: the shell hands in what
// the page lists.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::ui {

// What an address of the page asks for, read from its query.
struct SiteRequest {
    std::string site; // an origin ("https://example.org"); empty: the list of sites
    std::string search; // the words the list is narrowed by

    std::optional<std::string> permission; // a permission by its name ("notifications", "popups", "autoplay"),
    std::string to; // and what the site is to be given for it: "allow", "block" or "ask"
    std::optional<std::string> cookie; // one cookie deleted, by its name,
    std::string cookie_domain; // its domain,
    std::string cookie_path; // its path,
    std::string cookie_container; // and the container it is in
    bool clear = false; // everything the site set and stored, deleted
    bool sure = false; // what was asked twice: that
    bool forget_certificate = false; // the certificate exception taken back
    bool forget_http = false; // and the leave to use plain HTTP
    bool forget_zoom = false; // the site's own zoom, given up

    bool acts() const
    {
        return permission || cookie || (clear && sure) || forget_certificate || forget_http || forget_zoom;
    }
};

SiteRequest site_request_of(std::optional<std::string> const& url_query);
// The address of the view a request shows, without what it asked to be done.
std::string site_view_address(SiteRequest const& view);
// The page's address for one site.
std::string site_page_address(std::string_view origin);

struct SitePageContent {
    SiteRequest view;
    std::string notice; // what was just done, in words; empty for nothing
    bool problem = false;

    struct Certificate {
        std::string subject; // whom it is for, by name
        std::string subject_whole; // "CN=…, O=…, C=…"
        std::string issuer; // who issued it, by name
        std::string issuer_whole;
        std::string valid_from; // a date, as the page writes one
        std::string valid_to;
        bool outdated = false; // not valid today
        std::vector<std::string> names; // the names it is for (the server's own alone)
        std::string key; // "RSA, 2048 bits", "Elliptic curve P-256"
        std::string signature; // "SHA-256 with RSA"
        std::string serial; // hex, with colons
        std::string sha256; // hex, with colons
    };
    struct Cookie {
        std::string name;
        std::string domain;
        std::string path;
        std::string container; // the name its container's data is filed under; empty: none
        std::size_t bytes = 0;
        bool for_subdomains = false;
        bool secure = false;
        bool http_only = false;
        std::string expires; // a date; empty for one that lasts until the browser closes
        std::string container_title = {}; // what its container is called, where that is not the name
    };
    struct Permission {
        std::string name;
        std::string title;
        std::string unsaid; // what happens while the reader has said nothing
        std::string answer; // "allow", "block" or "ask"
        bool asked = false; // unsaid, the reader is asked
    };
    struct Site {
        std::string origin;
        std::string host;
        // How its pages come: "secure", "plain" (over HTTP), "excepted"
        // (past a certificate warning), "local" (this computer or the
        // reader's own network, over HTTP), or "unknown" (nothing of it
        // has been fetched in this run).
        std::string connection = "unknown";
        std::string protocol;
        std::string cipher_suite;
        std::string application_protocol;
        std::vector<Certificate> chain;
        bool certificate_excepted = false; // an exception of the reader's is in force for its host
        bool certificate_kept = false; // and is kept for later runs
        bool plain_http_allowed = false; // the reader went on to it over plain HTTP
        bool https_always = false; // it asked to be reached over HTTPS only (HSTS)
        std::vector<Permission> permissions;
        int zoom = 0; // percent, when it has a level of its own; 0 for none
        std::vector<Cookie> cookies;
        std::size_t stored_items = 0; // what its pages keep in localStorage,
        std::size_t stored_bytes = 0; // and how large that is
        std::size_t databases = 0;
        std::uint64_t database_bytes = 0;
        std::size_t blocked = 0; // requests of its pages the filter lists refused in this run
    };
    std::optional<Site> site;

    // The list: every site with something kept.
    struct Listed {
        std::string origin;
        std::size_t cookies = 0;
        std::uint64_t bytes = 0; // cookies and what it stored, together
        std::vector<std::string> said; // "Notifications allowed", "Pop-ups blocked", "Zoom 125%"…
    };
    std::vector<Listed> sites;
};

std::string site_page(SitePageContent const& content);

// A size in words: "812 bytes", "3.4 KB", "12 MB".
std::string size_words(std::uint64_t bytes);
// A moment as a date and a time of day, in UTC: "2027-03-01 14:05 UTC".
std::string date_words(std::int64_t unix_seconds);

}
