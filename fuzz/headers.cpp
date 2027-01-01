// libFuzzer harness for the small languages a server's answer carries: the
// content security policy, asked about an address and an inline script, a
// cookie's date, and a bookmarks file brought in from another browser.

#include "net/Cookies.h"
#include "net/Csp.h"
#include "net/Url.h"
#include "ui/BookmarkSources.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

using namespace sashfold;

extern "C" int LLVMFuzzerTestOneInput(std::uint8_t const* data, std::size_t size)
{
    std::string_view const text(reinterpret_cast<char const*>(data), size);
    static std::optional<net::Url> const page = net::parse_url("https://www.example.com/page");
    static std::optional<net::Url> const other = net::parse_url("http://cdn.example.net:81/a/b.js?q");
    net::ContentSecurityPolicy policy(*page);
    policy.add_header(text, false);
    policy.add_meta(text);
    (void)policy.request_refusal(net::ResourceKind::Script, *other, false, "abc");
    (void)policy.request_refusal(net::ResourceKind::Image, *page, true, {});
    (void)policy.inline_refusal(net::InlineKind::Script, "abc", "f()");
    (void)policy.eval_refusal();
    (void)policy.form_action_refusal(*other);
    (void)policy.frame_ancestors_refusal({ *other });
    (void)net::parse_cookie_date(text);
    (void)ui::mozlz4_decompress({ data, size }, 1u << 20);
    return 0;
}
