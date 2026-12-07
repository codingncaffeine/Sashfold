// The certificate warning (M8.12): the page names what failed in words and
// offers the way on only when the shell gives it one, else says why there
// is none; the exceptions the reader makes from it are kept per host and
// per certificate, case aside, and one for a host leaves every other
// certificate from that host refused.

#include "Test.h"

#include "platform/Tls.h"
#include "ui/InternalPages.h"

#include <string>

using namespace sashfold;

namespace {

bool contains(std::string const& text, std::string_view part)
{
    return text.find(part) != std::string::npos;
}

void test_page()
{
    std::string const proceed = ui::certificate_error_page("self-signed.example", "https://self-signed.example/",
        "certificate chain does not reach a trusted anchor", "about:certificate?proceed=0123", {});
    CHECK(contains(proceed, "Your connection is not private"));
    CHECK(contains(proceed, "self-signed")); // the reason in words
    CHECK(contains(proceed, "about:certificate?proceed=0123"));
    CHECK(contains(proceed, "Proceed to self-signed.example (unsafe)"));

    std::string const refused = ui::certificate_error_page("hsts.example", "https://hsts.example/",
        "certificate has expired", {}, "This site asks to be reached securely only (HSTS).");
    CHECK(contains(refused, "has expired"));
    CHECK(!contains(refused, "id=proceed")); // no way on
    CHECK(contains(refused, "HSTS"));

    std::string const escaped = ui::certificate_error_page("<b>x</b>", "https://x/", {}, {}, {});
    CHECK(!contains(escaped, "<b>x</b>")); // the host is text, never markup
}

void test_exceptions()
{
    CHECK(!platform::host_has_certificate_exception("site.example"));
    platform::add_certificate_exception("Site.Example", "ABCDEF01");
    CHECK(platform::has_certificate_exception("site.example", "abcdef01"));
    CHECK(platform::host_has_certificate_exception("SITE.example"));
    CHECK(!platform::has_certificate_exception("site.example", "abcdef02")); // another certificate
    CHECK(!platform::has_certificate_exception("other.example", "abcdef01")); // another host
    CHECK(!platform::host_has_certificate_exception("other.example"));
}

} // namespace

int main()
{
    test_page();
    test_exceptions();
    return test::report("certificate_warning");
}
