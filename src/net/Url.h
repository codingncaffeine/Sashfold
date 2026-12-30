#pragma once

// The WHATWG URL parser — a security component: it defines origin identity.
// The basic URL parser state machine, host parsing (domains, IPv4, IPv6,
// opaque hosts), percent-encoding, and the serializers, from the live spec.
// Domain-to-ASCII is the full WHATWG algorithm over UTS #46 with the
// generated mapping table and NFC (Idna.h); the vendored WPT urltestdata
// suite passes 893/893, ratcheted in CI.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::net {

struct Url {
    enum class HostKind : std::uint8_t {
        None, // no host (e.g. opaque paths, most file: URLs have Empty instead)
        Empty, // present but empty (file://, or http:// pre-host errors)
        Domain,
        Ipv4,
        Ipv6,
        Opaque, // non-special schemes
    };

    std::string scheme; // lowercase, without the ':'
    std::string username;
    std::string password;
    HostKind host_kind = HostKind::None;
    std::string host; // serialized; IPv6 stored without brackets
    std::optional<std::uint16_t> port; // absent when default or none
    bool has_opaque_path = false;
    std::vector<std::string> path; // opaque path: one joined element
    std::optional<std::string> query; // without '?'
    std::optional<std::string> fragment; // without '#'

    // No part of the address: a document's base URL carries what the queries
    // of the addresses resolved against it are encoded in, which is the
    // document's own encoding ("encoding-parse a URL").
    enum class QueryEncoding : std::uint8_t { Utf8, Windows1252 };
    QueryEncoding query_encoding = QueryEncoding::Utf8;

    bool is_special() const;
    bool includes_credentials() const { return !username.empty() || !password.empty(); }
    bool has_host() const { return host_kind != HostKind::None; }

    std::string serialize(bool exclude_fragment = false) const;
    std::string serialize_host() const; // brackets around IPv6
    std::string serialize_path() const;
    // The origin of a document at this URL: "null" for an opaque one. An
    // extension's own addresses (chrome-extension:, moz-extension:) are an
    // origin each, as in the browsers the schemes come from.
    std::string serialize_origin() const;
    // The origin as the URL Standard gives it for the URL alone, which is
    // what URL.origin and a link's origin answer: "null" for every scheme
    // the standard does not name, an extension's among them.
    std::string serialize_standard_origin() const;

    // The WPT/CSSOM-shaped component views.
    std::string protocol() const { return scheme + ":"; }
    std::string host_with_port() const;
    std::string port_string() const;
    std::string search() const { return query && !query->empty() ? "?" + *query : ""; }
    std::string hash() const { return fragment && !fragment->empty() ? "#" + *fragment : ""; }
};

// The basic URL parser (no state override); the base says what the query is
// encoded in (Url::query_encoding), and the answer itself never does.
// nullopt == failure.
std::optional<Url> parse_url(std::string_view input, Url const* base = nullptr);

// The parts a setter of the URL interface, of a hyperlink element or of
// the location changes (URL §6.4), each applied under its own rules by the
// parser run with that part's state override. A value that cannot apply
// leaves the URL as it was.
enum class UrlPart { Protocol, Username, Password, Host, Hostname, Port, Pathname, Search, Hash };
void apply_url_setter(Url& url, UrlPart part, std::string_view value);

}
