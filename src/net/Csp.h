#pragma once

// Content Security Policy (Level 3): a document's policies, from the
// Content-Security-Policy and Content-Security-Policy-Report-Only headers
// and from <meta http-equiv=content-security-policy>, and what they say
// about every request the page makes, every inline script and style it
// carries, every string it would compile into code, and every form it
// submits. The policy belongs to the document, on the page's side of the
// loader seam; the loader is handed a guard that asks it again on every
// redirect hop, paths ignored, as the specification has it. A report-only
// policy refuses nothing. Every violation, refused or not, is described to
// the page's console once, and no report ever leaves the machine:
// report-uri and report-to are read and left alone.

#include "crypto/Sha2.h"
#include "net/Filters.h"
#include "net/Http.h"
#include "net/Url.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace sashfold::net {

// What an inline check is for (§6.7.3): a <script>'s text, an event
// handler attribute, a <style>'s text, a style="" attribute.
enum class InlineKind : std::uint8_t { Script, ScriptAttribute, Style, StyleAttribute };

// The page's say on a request the loader carries out for it: the refusal
// for a URL — the one asked for, or one a redirect leads to — or nullopt
// when it may go; and whether an insecure URL is upgraded before anything
// else. An empty guard says nothing.
struct RequestGuard {
    std::function<std::optional<std::string>(Url const& url, bool redirected)> refusal;
    bool upgrade_insecure = false;
    // The document the request is made for, when the realm asking knows
    // it: a frame's own address and not its page's. The Referer and
    // Sec-Fetch-Site of the request are told from it (Fetch §4.1 takes
    // both from the request's client), where the page's would say a
    // frame's request to its own origin came from across sites.
    std::optional<Url> client;
    // The Referer a frame's navigation sends, already worked out by the
    // referrer policy; empty for none, and unset when nothing was said.
    std::optional<std::string> referrer;
    // Whether that document's origin is no one's (a sandboxed frame's).
    bool client_opaque = false;
    // The page's say on a response before anything uses it — Fetch's
    // cross-origin resource policy check, with the document's embedder
    // policy — given its final URL and headers; nullopt when it may be used.
    std::function<std::optional<std::string>(Url const& url, std::vector<Header> const& headers)> response_refusal;
    // Whether it has a say on a request (the response check is apart: every page has one).
    explicit operator bool() const { return static_cast<bool>(refusal) || upgrade_insecure; }
};

// A document's or a worker's Cross-Origin-Embedder-Policy (HTML §7.1.4).
enum class EmbedderPolicy : std::uint8_t { UnsafeNone, RequireCorp, Credentialless };
// The enforced policy a response's headers give (Cross-Origin-Embedder-Policy,
// a structured-field token with parameters); unsafe-none when absent or not understood.
EmbedderPolicy embedder_policy_of(std::vector<Header> const& headers);
// Its Cross-Origin-Opener-Policy (HTML §7.1.3).
enum class OpenerPolicy : std::uint8_t { UnsafeNone, SameOriginAllowPopups, SameOrigin, NoopenerAllowPopups };
OpenerPolicy opener_policy_of(std::vector<Header> const& headers);
// Origin-Agent-Cluster (HTML §7.1.2): a structured boolean, true alone asking.
bool origin_agent_cluster_of(std::vector<Header> const& headers);
// Referrer-Policy: the last token that names a policy, in lowercase; empty
// for none.
std::string referrer_policy_of(std::vector<Header> const& headers);
// Whether a top-level document with these policies, at this URL, gets a
// cross-origin isolated agent cluster (HTML §7.1.3.1, "obtain a browsing
// context group": COOP same-origin with an embedder policy, in a secure context).
bool cross_origin_isolated(OpenerPolicy, EmbedderPolicy, Url const& url);
// Fetch's cross-origin resource policy check (§3.2.4) for a no-cors
// response from `response_url`, asked for by a document of origin
// `client` under `policy`: the refusal, or nullopt. A navigation (a
// frame's document) is checked only under a policy other than unsafe-none.
std::optional<std::string> corp_refusal(Url const& client, EmbedderPolicy policy, Url const& response_url, std::vector<Header> const& headers,
    bool navigation = false);

// http → https and ws → wss, an explicit default port along with the
// scheme: what upgrade-insecure-requests does to a request.
Url upgraded_insecure(Url url);

class ContentSecurityPolicy {
public:
    // One source expression of a directive's value, parsed (§6.7.2).
    struct Source {
        enum class Kind : std::uint8_t { Keyword, Nonce, Hash, Scheme, Host, Any };
        Kind kind = Kind::Keyword;
        std::string keyword; // 'self', 'unsafe-inline', … without the quotes, lowercased
        std::string nonce; // as written
        crypto::HashId algorithm = crypto::HashId::Sha256;
        std::vector<std::uint8_t> digest;
        std::string scheme; // a scheme-source, or a host-source's scheme part; lowercased
        std::string host; // lowercased: "*", "*.rest", or a host
        std::optional<std::string> port; // "*" or digits
        std::string path; // as written; empty for none
    };

    struct Directive {
        std::string name; // lowercased
        std::vector<std::string> values; // as written
        std::vector<Source> sources; // the values a fetch directive's list parses to
        std::string text() const; // the name and the values, space-separated
        bool has_keyword(std::string_view keyword) const;
    };

    struct Policy {
        std::vector<Directive> directives;
        bool report_only = false;
        bool from_meta = false;
        Directive const* find(std::string_view name) const;
    };

    // The document's URL is what 'self' means.
    explicit ContentSecurityPolicy(Url document_url = {});

    // Every violation — refused or report-only — and every parse problem,
    // described once each. Set it before the policies are added.
    void set_reporter(std::function<void(std::string_view message)> report);

    // A header's value: one policy, or several separated by commas.
    void add_header(std::string_view value, bool report_only);
    // A <meta http-equiv=content-security-policy> content attribute:
    // report-uri, frame-ancestors and sandbox are dropped from it, as the
    // HTML specification says. The same content twice is one policy.
    void add_meta(std::string_view content);

    bool empty() const { return m_policies.empty(); }
    std::vector<Policy> const& policies() const { return m_policies; }
    // How many requests, inline blocks, compilations and submissions an
    // enforced policy refused.
    std::size_t refusals() const { return m_refusals; }
    // What a copy of this policy judged on another thread (a fetch's
    // redirects, followed on a loader's thread) said and refused, told here
    // as if this one had: each message reported once, the refusals counted.
    void adopt_reports(std::vector<std::string> const& messages, std::size_t refusals);

    // What an extension's script gave the document, which this policy is not
    // over: an address, wherever it redirects to, and an inline text.
    void exempt(Url const& url);
    void exempt_inline(InlineKind kind, std::string_view source);

    // The guard for a request of `kind`, made for an element carrying
    // `nonce` (empty for none) that the parser inserted or a script did
    // ('strict-dynamic' lets the latter through).
    RequestGuard guard(ResourceKind kind, std::string nonce = {}, bool parser_inserted = true);
    // The refusal for a request, reported; nullopt when it may go. A
    // redirect's target is judged with the paths of the sources ignored.
    std::optional<std::string> request_refusal(ResourceKind kind, Url const& url, bool redirected,
        std::string_view nonce = {}, bool parser_inserted = true);
    // Whether a request for `url` would be let through as the policy stands,
    // asked ahead of time by whoever fetches a page's resources before the
    // page asks for them: nothing is reported and nothing is counted. The
    // element's nonce, when its tag was scanned, lets a nonce policy say
    // yes; the element is taken to be the parser's, so 'strict-dynamic'
    // without a matching nonce answers no — which only means "do not
    // fetch it early".
    bool allows_quietly(ResourceKind kind, Url const& url, std::string_view nonce = {}) const;
    // An inline script, an event handler attribute, a <style> or a style=""
    // attribute: `source` is its text, hashed against the hash sources.
    std::optional<std::string> inline_refusal(InlineKind kind, std::string_view nonce, std::string_view source);
    // eval, Function and their kin: HostEnsureCanCompileStrings.
    std::optional<std::string> eval_refusal();
    // EnsureCSPDoesNotBlockWasmByteCompilation (CSP3 §4.4): script-src, else
    // default-src, must carry 'unsafe-eval' or 'wasm-unsafe-eval'.
    std::optional<std::string> wasm_refusal();
    // A form's submission URL, judged by form-action.
    std::optional<std::string> form_action_refusal(Url const& action);
    // frame-ancestors, for this policy's document about to be shown in a
    // frame: the refusal when an enforced policy's list does not match every
    // document the frame is inside, `ancestors` — each by its origin, one
    // with an opaque origin matching nothing — or nullopt.
    std::optional<std::string> frame_ancestors_refusal(std::vector<Url> const& ancestors);
    // Whether an enforced policy says frame-ancestors at all: when one does,
    // the document's X-Frame-Options header is not read (HTML says so).
    bool governs_framing() const;

    bool upgrade_insecure_requests() const { return m_upgrade_insecure; }
    // The document's embedder and opener policies, from its response's
    // headers (set by whoever reads them; a guard checks responses by them).
    void set_cross_origin_policies(std::vector<Header> const& headers)
    {
        m_embedder = embedder_policy_of(headers);
        m_opener = opener_policy_of(headers);
        m_wants_own_cluster = origin_agent_cluster_of(headers);
        m_referrer_policy = referrer_policy_of(headers);
    }
    // The response's Referrer-Policy, in lowercase: the last it names that
    // is one; empty for none.
    std::string const& referrer_policy() const { return m_referrer_policy; }
    // What the next frame's navigation says of where it comes from, which its
    // guard carries to the loader.
    void set_navigation_referrer(std::optional<std::string> referrer) { m_navigation_referrer = std::move(referrer); }
    void set_embedder_policy(EmbedderPolicy policy) { m_embedder = policy; }
    EmbedderPolicy embedder_policy() const { return m_embedder; }
    OpenerPolicy opener_policy() const { return m_opener; }
    // Whether the document's response asked for an agent cluster of its
    // origin's own (Origin-Agent-Cluster).
    bool wants_own_cluster() const { return m_wants_own_cluster; }
    Url const& document_url() const { return m_document_url; }
    // The sandbox directive, from a header only: scripts and forms are
    // off unless every sandboxing policy allows them.
    bool sandboxed() const { return m_sandboxed; }
    // The words of each sandbox directive, as an iframe's attribute has them.
    std::vector<std::string> const& sandbox_directives() const { return m_sandbox_directives; }
    bool sandbox_allows_scripts() const { return !m_sandboxed || m_sandbox_scripts; }
    bool sandbox_allows_forms() const { return !m_sandboxed || m_sandbox_forms; }
    bool sandbox_allows_downloads() const { return !m_sandboxed || m_sandbox_downloads; }

    // The base64 of a text's SHA-256, as a policy would name it.
    static std::string sha256_source(std::string_view text);

    // Exposed for tests: one serialized policy, parsed.
    Policy parse_policy(std::string_view text, bool report_only, bool from_meta);

private:
    void add_policy(Policy policy);
    void report(std::string_view message);
    bool is_exempt(Url const& url) const;
    // The directive of a policy that governs `effective` after the
    // fallback chain, or null when none does.
    static Directive const* governing(Policy const& policy, std::string_view effective);
    bool source_matches(Source const& source, Url const& url, bool redirected) const;
    bool list_matches(Directive const& directive, Url const& url, bool redirected) const;
    bool inline_matches(Directive const& directive, InlineKind kind, std::string_view nonce, std::string_view source) const;

    Url m_document_url;
    std::function<void(std::string_view)> m_report;
    std::vector<Policy> m_policies;
    std::unordered_set<std::string> m_reported;
    std::unordered_set<std::string> m_meta_seen;
    std::unordered_set<std::string> m_exempt; // by exempt_address and exempt_text
    std::size_t m_refusals = 0;
    bool m_upgrade_insecure = false;
    EmbedderPolicy m_embedder = EmbedderPolicy::UnsafeNone;
    OpenerPolicy m_opener = OpenerPolicy::UnsafeNone;
    bool m_wants_own_cluster = false;
    std::string m_referrer_policy;
    std::optional<std::string> m_navigation_referrer;
    bool m_sandboxed = false;
    std::vector<std::string> m_sandbox_directives;
    bool m_sandbox_scripts = true;
    bool m_sandbox_forms = true;
    bool m_sandbox_downloads = true;
};

}
