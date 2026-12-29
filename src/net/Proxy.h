#pragma once

// Proxies: which server, if any, a request goes through on its way to the
// one its address names. The reader's settings say (none, what the system
// says, servers named by hand, or a script that picks one per address — a
// PAC file), or an extension that was let control them does. The answer for
// an address is a list in order of preference: a proxy that cannot be
// reached is passed over for the next, and remembered as down for a while.
//
// Four kinds of proxy are spoken to. An HTTP proxy forwards a plain request
// that names its whole address, and tunnels anything else on CONNECT. An
// HTTPS proxy is the same behind TLS of its own. SOCKS 4 (4a) and 5 tunnel
// everything, with the name looked up at the proxy. The tunnels are made
// where connections are (net/Connections.h).
//
// The settings are the process's: every fetch of every tab reads them.

#include "net/Url.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::net {

struct ProxyServer {
    enum class Kind : std::uint8_t { Direct, Http, Https, Socks4, Socks5 };
    Kind kind = Kind::Direct;
    std::string host; // a name or an address, without brackets
    std::uint16_t port = 0;
    // What to sign in with, when the settings say; else what was remembered
    // or is asked for when the proxy wants it.
    std::string username;
    std::string password;

    bool direct() const { return kind == Kind::Direct; }
    // "direct", or its kind and place: "https://proxy.example:443". Never
    // the credentials.
    std::string key() const;
    friend bool operator==(ProxyServer const&, ProxyServer const&) = default;
};

// "socks5://user:secret@host:1080", "https://host", "host:3128" (the kind
// then is `unsaid`). The schemes: http, https, socks (5), socks5, socks5h,
// socks4, socks4a. A port left out is the kind's usual one.
std::optional<ProxyServer> parse_proxy_address(std::string_view text, ProxyServer::Kind unsaid = ProxyServer::Kind::Http);

// What a PAC script answers: "PROXY host:port; HTTPS host:port; SOCKS5
// host:port; DIRECT", in order of preference (PROXY and HTTP are an HTTP
// proxy, SOCKS and SOCKS4 are SOCKS 4). Entries that say nothing known are
// left out; an answer with none left is a direct connection.
std::vector<ProxyServer> parse_pac_answer(std::string_view answer);

struct ProxyConfig {
    enum class Mode : std::uint8_t { Direct, Manual, Script };
    Mode mode = Mode::Direct;
    // Manual: the proxy for http addresses, the one for https addresses,
    // and the one for whatever has none of its own.
    std::optional<ProxyServer> http;
    std::optional<ProxyServer> https;
    std::optional<ProxyServer> fallback;
    // The addresses that go direct all the same (proxy_bypassed).
    std::vector<std::string> bypass;
    // Script: the PAC file's text, or where it is fetched from.
    std::string script;
    std::string script_url;

    friend bool operator==(ProxyConfig const&, ProxyConfig const&) = default;
};

// Whether an address goes direct by these rules, as browsers write them:
// "example.com", "*.example.com", ".example.com" (the same), "*:8080",
// "https://secure.example", "192.168.1.5", "10.0.0.0/8", "[fe80::]/10",
// "<local>" (names with no dot in them). This machine itself — localhost,
// 127.0.0.0/8, [::1] — always goes direct unless a rule says "<-loopback>".
bool proxy_bypassed(Url const& url, std::vector<std::string> const& rules);

// The settings the environment gives, as programs on this system read them:
// http_proxy, https_proxy and all_proxy (in either case) name the servers,
// no_proxy the hosts that go direct (a name there stands for its subdomains
// too). `variable` answers one by name; nothing set anywhere is Direct.
ProxyConfig proxy_config_from_environment(std::function<std::optional<std::string>(std::string_view)> const& variable);

// The settings in force. Changing them forgets which proxies were down and
// what the script answered; connections made before are not used again
// (their key in the pool names the proxy).
void set_proxy_config(ProxyConfig config);
ProxyConfig proxy_config();

// The script engine is above this layer: whoever has one evaluates a PAC
// file with it. Given the file's text and an address with its host, it
// answers what FindProxyForURL returned; nothing when the script failed.
using PacEvaluator = std::function<std::optional<std::string>(std::string const& script, std::string const& url, std::string const& host)>;
void set_pac_evaluator(PacEvaluator evaluator);

// The proxies for an address, the likeliest first; never empty. One entry
// that is direct means no proxy. An https address is shown to a script
// without its path and query. Proxies lately found down come last.
std::vector<ProxyServer> proxies_for(Url const& url);
// The same for whatever is told apart only by being secure or not (a
// WebSocket, a connection made ahead of its request).
std::vector<ProxyServer> proxies_for(bool secure, std::string const& host, std::uint16_t port);
void note_proxy_failed(ProxyServer const& proxy);
void note_proxy_worked(ProxyServer const& proxy);

// A proxy asked to be signed in to.
struct ProxyChallenge {
    ProxyServer proxy;
    std::string scheme; // "basic"
    std::string realm;
    std::string url; // the address that was being fetched
    bool failed_before = false; // what was tried last was refused
};
struct ProxyCredentials {
    std::string username;
    std::string password;
};
// Who is asked when a proxy wants signing in to and nothing is remembered
// for it (or what was remembered was refused): an extension that listens,
// the reader. It is called on the thread of the fetch, which waits.
using ProxyAuthAsk = std::function<std::optional<ProxyCredentials>(ProxyChallenge const& challenge)>;
void set_proxy_auth_ask(ProxyAuthAsk ask);
// What to sign in to a proxy with: what its entry in the settings says,
// else what was answered before; with a challenge, and nothing known or
// what was known refused, whoever is asked is asked.
std::optional<ProxyCredentials> proxy_credentials(ProxyServer const& proxy, ProxyChallenge const* challenge = nullptr);

// Told when a proxy could not be used: which, and why.
using ProxyErrorListener = std::function<void(ProxyServer const& proxy, std::string const& error)>;
void set_proxy_error_listener(ProxyErrorListener listener);
void report_proxy_error(ProxyServer const& proxy, std::string const& error);

// "Basic realm=\"x\"" and the like, from a Proxy-Authenticate field: the
// scheme in lower case and its realm.
struct AuthChallengeWords {
    std::string scheme;
    std::string realm;
};
AuthChallengeWords parse_auth_challenge(std::string_view field);
// The value of a Proxy-Authorization field for these credentials.
std::string basic_authorization(ProxyCredentials const& credentials);

}
