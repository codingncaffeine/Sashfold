// libFuzzer harness for what an extension's author writes and the browser
// reads before anyone is asked: the package's header, the manifest, match
// patterns, and the rules for requests, matched against a request.

#include "core/Json.h"
#include "ext/Manifest.h"
#include "ext/MatchPattern.h"
#include "ext/NetRules.h"
#include "ext/Package.h"
#include "net/Url.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

using namespace sashfold;

extern "C" int LLVMFuzzerTestOneInput(std::uint8_t const* data, std::size_t size)
{
    std::span<std::uint8_t const> const bytes(data, size);
    std::string_view const text(reinterpret_cast<char const*>(data), size);
    if (std::optional<ext::CrxHeader> const header = ext::parse_crx_header(bytes))
        (void)ext::verify_crx(*header, bytes);
    (void)ext::normalize_package_path(text);
    (void)ext::id_from_manifest_key(text);
    (void)ext::parse_manifest(text);
    static std::optional<net::Url> const url = net::parse_url("https://user@www.example.com:8443/a/b.js?q=1#f");
    if (std::optional<ext::MatchPattern> const pattern = ext::MatchPattern::parse(text)) {
        (void)pattern->matches(*url);
        (void)pattern->matches_origin(*url);
        (void)pattern->covers(*pattern);
    }
    if (size < 4096)
        (void)ext::glob_matches(text.substr(0, size / 2), text.substr(size / 2));
    std::optional<JsonValue> const json = JsonValue::parse(text);
    if (!json)
        return 0;
    ext::RuleSet rules;
    auto const add = [&rules](JsonValue const& one) {
        if (std::optional<ext::NetRule> rule = ext::parse_net_rule(one, true))
            rules.add(std::move(*rule));
    };
    if (json->is_array()) {
        for (JsonValue const& one : json->as_array())
            add(one);
    } else {
        add(*json);
    }
    rules.matching(ext::make_net_request(*url, &*url, ext::RequestType::Script, "get", 1), [](ext::NetRule const&) { });
    return 0;
}
