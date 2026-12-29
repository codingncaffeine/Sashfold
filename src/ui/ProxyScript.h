#pragma once

// A proxy script (a PAC file) is JavaScript with one function to call,
// FindProxyForURL(url, host), which answers the proxies an address goes
// through ("PROXY host:port; DIRECT"). The net layer knows what to do with
// the answer (net/Proxy.h); this is where the function is run, on the
// script engine, with the helpers such a file expects to find
// (isPlainHostName, dnsDomainIs, shExpMatch, isInNet, dnsResolve and the
// rest).
//
// The engine a script runs on is kept, on a thread of its own, for as long
// as the same script is asked about: an address costs one call. A script
// that runs on and on is stopped after a few seconds.

#include <optional>
#include <string>

namespace sashfold::ui {

// What the script's FindProxyForURL answers for the address; nothing when
// the script does not parse, has no such function, throws or takes too
// long. Safe from any thread; the calls take turns.
std::optional<std::string> evaluate_proxy_script(std::string const& script, std::string const& url, std::string const& host);

// Makes this what the net layer asks (net::set_pac_evaluator).
void install_proxy_script_evaluator();

}
