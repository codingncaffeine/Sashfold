#pragma once

// The host's side of the extension API: what a call from an extension's
// script (`storage.local.get`, …) is answered with. The script's side — the
// `chrome` and `browser` objects, their promises, callbacks and events — is
// written in JS (bindings/Extension.js) over one bridge: a method's name and
// its arguments as JSON go in, a result as JSON or an error's words come
// back. This is where a name is given its meaning.
//
// A stored value crosses the bridge as the JSON text the script made of it,
// inside a JSON string: the host keeps and returns it without reading it.

#include "core/Json.h"
#include "ext/Store.h"
#include "net/Cookies.h"
#include "net/Proxy.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace sashfold::ext {

struct ApiAnswer {
    std::string json = "null"; // the result
    std::string error; // set: the call failed, and these are the words for runtime.lastError
    // Set: the answer comes later, as the "reply" event of this number left
    // for the caller on the bus (ext/Bus.h).
    std::uint64_t pending = 0;
};

// Answers one call made by the context `caller` of the bus, which says
// whose extension it is. A method this build does not have yet answers
// with an error that names it.
ApiAnswer answer_call(Store& store, std::uint64_t caller, std::string_view method, std::string_view args_json);

// The address a sign-in an extension starts (identity.launchWebAuthFlow) is
// sent back to: no site's, and read by the browser alone. Chrome names it
// by the extension's id; Firefox by the SHA-1 of the id, in hexadecimal.
std::string identity_redirect_address(std::string_view id, bool firefox);

// A cookie store as extensions name one: the reader's own jar, the private
// tabs', or a container's by its number. Firefox says "firefox-default",
// "firefox-private" and "firefox-container-<n>"; Chrome "0" and "1", and
// has no containers (one is named there the way Firefox names it).
struct CookieStoreRef {
    bool private_tabs = false;
    std::uint32_t container = 0; // 0: none
};
std::string cookie_store_id(bool firefox, CookieStoreRef const& store);
// Tells the extensions that may see the cookie of a change to it
// (cookies.onChanged); from any thread. `container` is the jar's.
void tell_cookie_changed(Store& store, bool private_tabs, std::string_view container, net::CookieChange const& change);
// Either browser's names are read, whoever asks; nullopt for anything else.
std::optional<CookieStoreRef> parse_cookie_store_id(std::string_view id);

// The proxy settings an extension made, read from the value it gave them
// in: Chrome's ProxyConfig ({mode: "direct" | "system" | "fixed_servers" |
// "pac_script" | "auto_detect", rules, pacScript}), or Firefox's
// ({proxyType: "none" | "system" | "manual" | "autoConfig" | "autoDetect",
// http, ssl, socks, socksVersion, passthrough, autoConfigUrl, httpProxyAll}).
struct ExtensionProxy {
    bool system = false; // the system's own settings are asked for: `config` says nothing
    net::ProxyConfig config;
};
// Nothing, with why in words, for a value that is none of those, or that
// asks for what is not here (finding a proxy script by itself on the
// network).
std::optional<ExtensionProxy> extension_proxy_of(JsonValue const& value, bool firefox, std::string& why_not);

// Whether the method is one the shell that keeps the tabs answers (its
// tabs and windows), which the page's host hands on to it.
bool is_shell_method(std::string_view method);

// What a context says of itself to whoever it sends a message: the
// `sender` a listener is handed.
std::string sender_json(Context const& context, std::string const& tab = {}, bool chrome = true);

}
