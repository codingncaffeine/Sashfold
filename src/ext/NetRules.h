#pragma once

// The rules an extension gives for the requests pages make
// (declarativeNetRequest): each a condition a request is held against and
// what is done with one that meets it — refused, sent elsewhere, sent over
// HTTPS, let through whatever a lesser rule says, or sent and answered with
// headers changed. Data, read once and matched here: no script of the
// extension's runs while a request waits.
//
// A rule is read from the JSON both stores write it in. What is wrong with
// one is said and the rule left out, as both browsers leave it out of a
// ruleset that is otherwise good.

#include "core/Json.h"
#include "net/Url.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace sashfold::ext {

// What a request is for, as the rules and the webRequest events name it.
enum class RequestType : std::uint16_t {
    MainFrame = 1 << 0, // a tab's document
    SubFrame = 1 << 1,
    Stylesheet = 1 << 2,
    Script = 1 << 3,
    Image = 1 << 4,
    Font = 1 << 5,
    Object = 1 << 6,
    Xhr = 1 << 7, // fetch() and XMLHttpRequest
    Ping = 1 << 8,
    CspReport = 1 << 9,
    Media = 1 << 10,
    WebSocket = 1 << 11,
    Other = 1 << 12,
};
std::optional<RequestType> request_type_named(std::string_view name);
std::string_view request_type_name(RequestType type);

enum class RuleAction : std::uint8_t { Block, Redirect, Allow, UpgradeScheme, ModifyHeaders, AllowAllRequests };

struct HeaderChange {
    enum class Operation : std::uint8_t { Append, Set, Remove };
    std::string header; // lowercase
    Operation operation = Operation::Set;
    std::string value;
};

struct QueryParameter {
    std::string key;
    std::string value;
    bool replace_only = false;
};

// The parts of a URL a redirect changes; one that is not set stays.
struct UrlTransform {
    std::optional<std::string> scheme;
    std::optional<std::string> host;
    std::optional<std::string> port;
    std::optional<std::string> path;
    std::optional<std::string> query;
    std::optional<std::string> fragment;
    std::optional<std::string> username;
    std::optional<std::string> password;
    std::vector<std::string> remove_parameters;
    std::vector<QueryParameter> add_or_replace_parameters;
};

// Where a redirect leads: exactly one of the four is set.
struct Redirect {
    std::string url;
    std::string extension_path; // a path in the extension's package, from "/"
    std::string regex_substitution; // with \0 to \9 for what the rule's expression caught
    std::optional<UrlTransform> transform;
};

// A request as the rules see it: made once, held against many rules.
struct NetRequest {
    std::string url; // without its fragment
    std::string url_lower;
    std::size_t host_at = std::string::npos; // where the host lies in both texts
    std::size_t host_end = std::string::npos;
    std::string host; // lowercase
    bool has_initiator = false;
    std::string initiator_host; // of the document that asks; lowercase
    bool third_party = false; // the request's site is not its initiator's
    RequestType type = RequestType::Other;
    std::string method; // lowercase
    std::int64_t tab = -1; // the tab it is made for; -1 for none
};
// `initiator` is the document that asks: null for a navigation the reader
// began.
NetRequest make_net_request(net::Url const& url, net::Url const* initiator, RequestType type, std::string_view method, std::int64_t tab);

struct NetRule {
    std::uint32_t id = 0;
    std::uint32_t priority = 1;
    RuleAction action = RuleAction::Block;
    Redirect redirect;
    std::vector<HeaderChange> request_headers;
    std::vector<HeaderChange> response_headers;

    // --- The condition ---------------------------------------------------------
    bool has_url_filter = false;
    std::string pattern; // the filter with its anchors taken off; lowercase unless case_sensitive
    bool domain_anchor = false; // "||": at the start of a label of the host
    bool start_anchor = false;
    bool end_anchor = false;
    bool has_regex = false;
    std::u16string regex;
    bool case_sensitive = false;
    // Each list sorted, lowercase.
    std::vector<std::string> initiator_domains;
    std::vector<std::string> excluded_initiator_domains;
    std::vector<std::string> request_domains;
    std::vector<std::string> excluded_request_domains;
    std::uint16_t types = 0; // RequestType bits it applies to
    std::vector<std::string> methods; // lowercase; empty: every method
    std::vector<std::string> excluded_methods;
    int party = -1; // -1 either, 0 first-party only, 1 third-party only
    std::vector<std::int64_t> tabs; // empty: every tab
    std::vector<std::int64_t> excluded_tabs;

    // The rule as it was given, for the rules an extension asks to have
    // back; empty for a rule of its package, which it never asks for.
    std::string source;

    // Whether the request meets the condition.
    bool matches(NetRequest const& request) const;
    // What the expression caught in the request's URL: group 0 the whole
    // match. Nullopt for a rule with no expression, or no match.
    std::optional<std::vector<std::string>> regex_groups(NetRequest const& request) const;
};

// The rule the JSON describes, or nullopt with what is wrong with it.
// `keep_source` keeps the rule's own text in `source`.
std::optional<NetRule> parse_net_rule(JsonValue const& json, bool keep_source, std::string* problem = nullptr);

// Whether both browsers' expression syntax and ours take the expression:
// what an extension asks before it relies on a rule that has one.
bool regex_supported(std::string_view expression, bool case_sensitive, std::string* reason = nullptr);

// A JSON value as text.
std::string json_text(JsonValue const& value);

// A URL with the transform applied; nullopt when what comes of it is no URL.
std::optional<net::Url> transformed(net::Url const& url, UrlTransform const& transform);

// Rules kept for matching. Each is filed under a word any URL it matches
// must contain whole, or under the hosts it names, so that a request tries
// only the rules that could meet it; a rule with neither is tried every
// time.
class RuleSet {
public:
    // Replaces a rule of the same id.
    void add(NetRule rule);
    bool remove(std::uint32_t id);
    void clear();
    std::size_t size() const { return m_live; }
    bool empty() const { return m_live == 0; }
    NetRule const* find(std::uint32_t id) const;
    // Every rule, in the order they were added.
    std::vector<NetRule const*> all() const;
    // Calls `found` with each rule the request meets.
    void matching(NetRequest const& request, std::function<void(NetRule const&)> const& found) const;

private:
    void index(std::uint32_t at);
    void rebuild();

    std::vector<NetRule> m_rules;
    std::vector<bool> m_dead; // removed, and still in m_rules until the next rebuild
    std::size_t m_live = 0;
    std::unordered_map<std::uint32_t, std::uint32_t> m_by_id; // a rule's id → its place
    std::unordered_map<std::string, std::vector<std::uint32_t>> m_by_token;
    std::unordered_map<std::string, std::vector<std::uint32_t>> m_by_host;
    std::vector<std::uint32_t> m_untokened;
};

}
