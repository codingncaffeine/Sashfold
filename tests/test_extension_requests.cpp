// The extensions' say on requests: the rules of declarativeNetRequest as
// they are read and matched (ext/NetRules.h), and what an installed
// extension's rules do with a request (ext/Requests.h) — against the
// fixture tests/fixtures/extensions/gatekeeper.

#include "core/Json.h"
#include "ext/Api.h"
#include "ext/NetRules.h"
#include "ext/Requests.h"
#include "ext/Store.h"
#include "Test.h"

#include <algorithm>
#include <filesystem>
#include <string>

using namespace sashfold;
using namespace sashfold::ext;

static std::optional<NetRule> rule_of(std::string_view json, std::string* problem = nullptr)
{
    std::optional<JsonValue> const value = JsonValue::parse(json);
    return value ? parse_net_rule(*value, true, problem) : std::nullopt;
}

static std::string problem_of(std::string_view json)
{
    std::string problem;
    return rule_of(json, &problem) ? std::string("(none)") : problem;
}

struct Asked {
    std::string url;
    RequestType type = RequestType::Image;
    std::string initiator = {};
    std::string method = "GET";
    std::int64_t tab = 1;
};

static bool hits(std::string_view condition, Asked const& asked)
{
    std::optional<NetRule> const rule = rule_of("{\"id\":1,\"action\":{\"type\":\"block\"},\"condition\":" + std::string(condition) + "}");
    std::optional<net::Url> const url = net::parse_url(asked.url);
    std::optional<net::Url> const initiator = asked.initiator.empty() ? std::nullopt : net::parse_url(asked.initiator);
    if (!rule || !url)
        return false;
    return rule->matches(make_net_request(*url, initiator ? &*initiator : nullptr, asked.type, asked.method, asked.tab));
}

static bool filter_hits(std::string_view filter, std::string_view url)
{
    return hits("{\"urlFilter\":\"" + std::string(filter) + "\"}", Asked { std::string(url) });
}

int main(int argc, char** argv)
{
    std::string const fixtures = argc > 1 ? argv[1] : "tests/fixtures/extensions";
    std::string const profile = argc > 2 ? argv[2] : "test-extension-requests-store";
    std::string const gatekeeper = "fbimlcngoipamenhiiiahinfkcmfamcd";

    // --- A filter's anchors, wildcards and separators --------------------------------
    CHECK(filter_hits("abc", "https://example.test/xabcx"));
    CHECK(!filter_hits("abd", "https://example.test/xabcx"));
    CHECK(filter_hits("a*c", "https://example.test/a-then-c"));
    CHECK(filter_hits("ABC", "https://example.test/abc")); // case is nothing unless said
    CHECK(filter_hits("abc", "https://example.test/ABC"));
    CHECK(!hits("{\"urlFilter\":\"ABC\",\"isUrlFilterCaseSensitive\":true}", Asked { "https://example.test/abc" }));
    CHECK(hits("{\"urlFilter\":\"aBc\",\"isUrlFilterCaseSensitive\":true}", Asked { "https://example.test/aBc" }));
    // "|" at either end: the URL's own ends.
    CHECK(filter_hits("|https://example.test/", "https://example.test/page"));
    CHECK(!filter_hits("|example.test/", "https://example.test/page"));
    CHECK(filter_hits("page|", "https://example.test/page"));
    CHECK(!filter_hits("page|", "https://example.test/page?x"));
    CHECK(filter_hits("|https://example.test/page|", "https://example.test/page"));
    CHECK(filter_hits("|https://*/page|", "https://example.test/page"));
    // "||": at the start of a label of the host, and nowhere else.
    CHECK(filter_hits("||example.test", "https://example.test/"));
    CHECK(filter_hits("||example.test", "https://www.example.test/"));
    CHECK(filter_hits("||example.test", "http://a.b.example.test:8080/x"));
    CHECK(!filter_hits("||example.test", "https://notexample.test/"));
    CHECK(!filter_hits("||example.test", "https://other.test/?to=example.test"));
    CHECK(!filter_hits("||ample.test", "https://example.test/"));
    CHECK(filter_hits("||example.test", "https://name:word@example.test/"));
    // "^": one character that separates, or the URL's end.
    CHECK(filter_hits("||example.test^", "https://example.test/"));
    CHECK(filter_hits("||example.test^", "https://example.test"));
    CHECK(filter_hits("||example.test^", "https://example.test:8443/"));
    CHECK(!filter_hits("||example.test^", "https://example.test.evil/"));
    CHECK(!filter_hits("||example.test^", "https://example.testing/"));
    CHECK(filter_hits("^ad^", "https://example.test/ad/banner"));
    CHECK(filter_hits("^ad^", "https://example.test/?ad"));
    CHECK(!filter_hits("^ad^", "https://example.test/admin"));
    CHECK(!filter_hits("^ad^", "https://example.test/a_d"));
    CHECK(filter_hits("/ads/*/banner^", "https://example.test/ads/1/banner?x"));
    CHECK(filter_hits("*", "https://example.test/"));
    // The fragment is no part of what is matched.
    CHECK(!filter_hits("secret", "https://example.test/page#secret"));

    // --- The rest of a condition --------------------------------------------------------
    // With no types said, everything but a tab's own document.
    CHECK(hits("{\"urlFilter\":\"x\"}", Asked { "https://a.test/x", RequestType::Script }));
    CHECK(!hits("{\"urlFilter\":\"x\"}", Asked { "https://a.test/x", RequestType::MainFrame }));
    CHECK(hits("{\"urlFilter\":\"x\",\"resourceTypes\":[\"main_frame\"]}", Asked { "https://a.test/x", RequestType::MainFrame }));
    CHECK(!hits("{\"urlFilter\":\"x\",\"resourceTypes\":[\"main_frame\"]}", Asked { "https://a.test/x", RequestType::Image }));
    CHECK(hits("{\"urlFilter\":\"x\",\"excludedResourceTypes\":[\"image\"]}", Asked { "https://a.test/x", RequestType::MainFrame }));
    CHECK(!hits("{\"urlFilter\":\"x\",\"excludedResourceTypes\":[\"image\"]}", Asked { "https://a.test/x", RequestType::Image }));
    CHECK(hits("{}", Asked { "https://a.test/anything", RequestType::Font }));
    // The hosts asked, and the hosts that ask.
    CHECK(hits("{\"requestDomains\":[\"a.test\"]}", Asked { "https://a.test/" }));
    CHECK(hits("{\"requestDomains\":[\"A.test\"]}", Asked { "https://deep.sub.a.test/" }));
    CHECK(!hits("{\"requestDomains\":[\"a.test\"]}", Asked { "https://ba.test/" }));
    CHECK(!hits("{\"excludedRequestDomains\":[\"a.test\"]}", Asked { "https://sub.a.test/" }));
    CHECK(hits("{\"excludedRequestDomains\":[\"a.test\"]}", Asked { "https://b.test/" }));
    CHECK(hits("{\"initiatorDomains\":[\"page.test\"]}", Asked { "https://a.test/", RequestType::Image, "https://www.page.test/" }));
    CHECK(!hits("{\"initiatorDomains\":[\"page.test\"]}", Asked { "https://a.test/", RequestType::Image, "https://other.test/" }));
    CHECK(!hits("{\"initiatorDomains\":[\"page.test\"]}", Asked { "https://a.test/" })); // no one asks
    CHECK(!hits("{\"excludedInitiatorDomains\":[\"page.test\"]}", Asked { "https://a.test/", RequestType::Image, "https://page.test/" }));
    CHECK(hits("{\"excludedInitiatorDomains\":[\"page.test\"]}", Asked { "https://a.test/" }));
    CHECK(hits("{\"domains\":[\"page.test\"]}", Asked { "https://a.test/", RequestType::Image, "https://page.test/" })); // the older name
    CHECK(!hits("{\"excludedDomains\":[\"page.test\"]}", Asked { "https://a.test/", RequestType::Image, "https://page.test/" }));
    // Whether the request stays on its page's site.
    CHECK(hits("{\"domainType\":\"thirdParty\"}", Asked { "https://cdn.test/", RequestType::Image, "https://page.test/" }));
    CHECK(!hits("{\"domainType\":\"thirdParty\"}", Asked { "https://img.page.test/", RequestType::Image, "https://www.page.test/" }));
    CHECK(hits("{\"domainType\":\"firstParty\"}", Asked { "https://img.page.test/", RequestType::Image, "https://www.page.test/" }));
    CHECK(!hits("{\"domainType\":\"firstParty\"}", Asked { "https://cdn.test/", RequestType::Image, "https://page.test/" }));
    // Methods and tabs.
    CHECK(hits("{\"requestMethods\":[\"post\"]}", Asked { "https://a.test/", RequestType::Xhr, "", "POST" }));
    CHECK(!hits("{\"requestMethods\":[\"post\"]}", Asked { "https://a.test/", RequestType::Xhr, "", "GET" }));
    CHECK(!hits("{\"excludedRequestMethods\":[\"get\"]}", Asked { "https://a.test/", RequestType::Xhr, "", "GET" }));
    CHECK(hits("{\"tabIds\":[4,5]}", Asked { "https://a.test/", RequestType::Image, "", "GET", 5 }));
    CHECK(!hits("{\"tabIds\":[4,5]}", Asked { "https://a.test/", RequestType::Image, "", "GET", 6 }));
    CHECK(!hits("{\"excludedTabIds\":[6]}", Asked { "https://a.test/", RequestType::Image, "", "GET", 6 }));
    CHECK(hits("{\"tabIds\":[-1]}", Asked { "https://a.test/", RequestType::Image, "", "GET", -1 }));
    // An expression in place of a filter.
    CHECK(hits("{\"regexFilter\":\"^https://[a-z]+\\\\.test/item/\\\\d+$\"}", Asked { "https://shop.test/item/12" }));
    CHECK(!hits("{\"regexFilter\":\"^https://[a-z]+\\\\.test/item/\\\\d+$\"}", Asked { "https://shop.test/item/x" }));
    CHECK(hits("{\"regexFilter\":\"ITEM\"}", Asked { "https://shop.test/item/1" }));
    CHECK(!hits("{\"regexFilter\":\"ITEM\",\"isUrlFilterCaseSensitive\":true}", Asked { "https://shop.test/item/1" }));

    // --- What is no rule ----------------------------------------------------------------
    CHECK_EQ(problem_of("[]"), std::string("a rule must be an object"));
    CHECK_EQ(problem_of("{\"action\":{\"type\":\"block\"}}"), std::string("a rule needs an id of 1 or more"));
    CHECK_EQ(problem_of("{\"id\":0,\"action\":{\"type\":\"block\"}}"), std::string("a rule needs an id of 1 or more"));
    CHECK_EQ(problem_of("{\"id\":1.5,\"action\":{\"type\":\"block\"}}"), std::string("a rule needs an id of 1 or more"));
    CHECK_EQ(problem_of("{\"id\":3}"), std::string("rule 3: the action has no type"));
    CHECK_EQ(problem_of("{\"id\":3,\"action\":{\"type\":\"explode\"}}"), std::string("rule 3: there is no action \"explode\""));
    CHECK_EQ(problem_of("{\"id\":3,\"priority\":0,\"action\":{\"type\":\"block\"}}"), std::string("rule 3: the priority must be 1 or more"));
    CHECK_EQ(problem_of("{\"id\":3,\"action\":{\"type\":\"block\"},\"condition\":{\"urlFilter\":\"\"}}"),
        std::string("rule 3: the urlFilter must be ASCII and not empty"));
    CHECK_EQ(problem_of("{\"id\":3,\"action\":{\"type\":\"block\"},\"condition\":{\"urlFilter\":\"||*x\"}}"),
        std::string("rule 3: a urlFilter cannot begin with ||*"));
    CHECK_EQ(problem_of("{\"id\":3,\"action\":{\"type\":\"block\"},\"condition\":{\"urlFilter\":\"a\",\"regexFilter\":\"a\"}}"),
        std::string("rule 3: a condition has a urlFilter or a regexFilter, not both"));
    CHECK(problem_of("{\"id\":3,\"action\":{\"type\":\"block\"},\"condition\":{\"regexFilter\":\"(\"}}").starts_with("rule 3: the regexFilter is not one this can run"));
    CHECK_EQ(problem_of("{\"id\":3,\"action\":{\"type\":\"block\"},\"condition\":{\"resourceTypes\":[]}}"),
        std::string("rule 3: resourceTypes must not be empty"));
    CHECK_EQ(problem_of("{\"id\":3,\"action\":{\"type\":\"block\"},\"condition\":{\"resourceTypes\":[\"image\"],\"excludedResourceTypes\":[\"image\"]}}"),
        std::string("rule 3: a resource type is both included and excluded"));
    CHECK_EQ(problem_of("{\"id\":3,\"action\":{\"type\":\"block\"},\"condition\":{\"initiatorDomains\":[]}}"),
        std::string("rule 3: initiatorDomains must not be empty"));
    CHECK_EQ(problem_of("{\"id\":3,\"action\":{\"type\":\"block\"},\"condition\":{\"domainType\":\"second\"}}"),
        std::string("rule 3: the domainType must be firstParty or thirdParty"));
    CHECK_EQ(problem_of("{\"id\":3,\"action\":{\"type\":\"allowAllRequests\"},\"condition\":{\"urlFilter\":\"a\"}}"),
        std::string("rule 3: allowAllRequests applies to main_frame and sub_frame requests only, and must name them"));
    CHECK_EQ(problem_of("{\"id\":3,\"action\":{\"type\":\"redirect\"}}"), std::string("rule 3: a redirect says where to"));
    CHECK_EQ(problem_of("{\"id\":3,\"action\":{\"type\":\"redirect\",\"redirect\":{}}}"),
        std::string("rule 3: a redirect gives exactly one of url, extensionPath, transform and regexSubstitution"));
    CHECK_EQ(problem_of("{\"id\":3,\"action\":{\"type\":\"redirect\",\"redirect\":{\"url\":\"javascript:alert(1)\"}}}"),
        std::string("rule 3: redirect.url is not an address a request can be sent to"));
    CHECK_EQ(problem_of("{\"id\":3,\"action\":{\"type\":\"redirect\",\"redirect\":{\"extensionPath\":\"x.js\"}}}"),
        std::string("rule 3: redirect.extensionPath must begin with /"));
    CHECK_EQ(problem_of("{\"id\":3,\"action\":{\"type\":\"redirect\",\"redirect\":{\"regexSubstitution\":\"https://a.test/\\\\1\"}},\"condition\":{\"urlFilter\":\"a\"}}"),
        std::string("rule 3: redirect.regexSubstitution needs a regexFilter"));
    CHECK_EQ(problem_of("{\"id\":3,\"action\":{\"type\":\"redirect\",\"redirect\":{\"transform\":{\"scheme\":\"file\"}}}}"),
        std::string("rule 3: transform.scheme must be http, https, ftp or an extension's"));
    CHECK_EQ(problem_of("{\"id\":3,\"action\":{\"type\":\"modifyHeaders\"}}"), std::string("rule 3: modifyHeaders names no header"));
    CHECK_EQ(problem_of("{\"id\":3,\"action\":{\"type\":\"modifyHeaders\",\"requestHeaders\":[{\"header\":\"a\",\"operation\":\"set\"}]}}"),
        std::string("rule 3: requestHeaders: a header that is appended or set needs a value"));
    CHECK_EQ(problem_of("{\"id\":3,\"action\":{\"type\":\"modifyHeaders\",\"requestHeaders\":[{\"header\":\"a\",\"operation\":\"remove\",\"value\":\"x\"}]}}"),
        std::string("rule 3: requestHeaders: a header that is removed takes no value"));
    // A rule kept is given back as it was written.
    {
        std::optional<NetRule> const kept = rule_of("{\"id\":7,\"priority\":3,\"action\":{\"type\":\"block\"},\"condition\":{\"urlFilter\":\"||a.test^\",\"tabIds\":[1,2]}}");
        CHECK(kept.has_value());
        if (kept) {
            CHECK_EQ(kept->source, std::string("{\"id\":7,\"priority\":3,\"action\":{\"type\":\"block\"},\"condition\":{\"urlFilter\":\"||a.test^\",\"tabIds\":[1,2]}}"));
            CHECK_EQ(kept->priority, 3u);
            CHECK(kept->domain_anchor);
            CHECK_EQ(kept->pattern, std::string("a.test^"));
        }
    }
    CHECK(regex_supported("^https://a\\.test/(\\d+)$", false));
    CHECK(!regex_supported("(", false));
    CHECK(!regex_supported("", false));

    // --- A URL's parts changed ------------------------------------------------------------
    {
        auto const changed = [](std::string_view transform, std::string_view url) {
            std::optional<NetRule> const rule = rule_of("{\"id\":1,\"action\":{\"type\":\"redirect\",\"redirect\":{\"transform\":" + std::string(transform) + "}}}");
            std::optional<net::Url> const from = net::parse_url(url);
            std::optional<net::Url> const to = rule && rule->redirect.transform && from ? transformed(*from, *rule->redirect.transform) : std::nullopt;
            return to ? to->serialize() : std::string("(none)");
        };
        CHECK_EQ(changed("{\"scheme\":\"https\"}", "http://a.test/p?q=1#f"), std::string("https://a.test/p?q=1#f"));
        CHECK_EQ(changed("{\"host\":\"b.test\",\"port\":\"8080\"}", "http://a.test/p"), std::string("http://b.test:8080/p"));
        CHECK_EQ(changed("{\"port\":\"\"}", "http://a.test:81/p"), std::string("http://a.test/p"));
        CHECK_EQ(changed("{\"path\":\"/new\",\"query\":\"\",\"fragment\":\"#top\"}", "http://a.test/old?q=1"), std::string("http://a.test/new#top"));
        CHECK_EQ(changed("{\"query\":\"?x=y\"}", "http://a.test/p?q=1"), std::string("http://a.test/p?x=y"));
        CHECK_EQ(changed("{\"username\":\"u\",\"password\":\"p\"}", "http://a.test/"), std::string("http://u:p@a.test/"));
        CHECK_EQ(changed("{\"queryTransform\":{\"removeParams\":[\"utm\",\"gone\"]}}", "http://a.test/p?utm=1&keep=2&utm=3"), std::string("http://a.test/p?keep=2"));
        CHECK_EQ(changed("{\"queryTransform\":{\"removeParams\":[\"only\"]}}", "http://a.test/p?only=1"), std::string("http://a.test/p"));
        CHECK_EQ(changed("{\"queryTransform\":{\"addOrReplaceParams\":[{\"key\":\"a\",\"value\":\"new\"},{\"key\":\"b\",\"value\":\"x y&z\"}]}}", "http://a.test/p?a=old&c=1"),
            std::string("http://a.test/p?a=new&c=1&b=x+y%26z"));
        CHECK_EQ(changed("{\"queryTransform\":{\"addOrReplaceParams\":[{\"key\":\"a\",\"value\":\"new\",\"replaceOnly\":true}]}}", "http://a.test/p?c=1"),
            std::string("http://a.test/p?c=1"));
    }

    // --- Headers changed --------------------------------------------------------------------
    {
        using Op = HeaderChange::Operation;
        std::vector<net::Header> headers { { "Accept", "text/html" }, { "Cookie", "a=1" }, { "X-Old", "1" } };
        apply_header_changes(headers, { { "x-old", Op::Remove, "" }, { "accept", Op::Append, "image/png" }, { "x-new", Op::Set, "first" },
                                          { "x-new", Op::Set, "second" }, { "x-new", Op::Append, "third" }, { "x-old", Op::Set, "back" },
                                          { "cookie", Op::Append, "b=2" } },
            false);
        auto const value = [&](std::string_view name) {
            std::string all;
            for (net::Header const& header : headers) {
                if (header.name == name)
                    all += (all.empty() ? "" : "|") + header.value;
            }
            return all;
        };
        CHECK_EQ(value("Accept"), std::string("text/html, image/png"));
        CHECK_EQ(value("x-new"), std::string("first, third")); // the first to set it stands; a later one may add
        CHECK_EQ(value("X-Old") + value("x-old"), std::string()); // removed stays removed
        CHECK_EQ(value("Cookie"), std::string("a=1; b=2"));
        std::vector<net::Header> answered { { "Set-Cookie", "a=1" }, { "Set-Cookie", "b=2" }, { "Server", "x" } };
        apply_header_changes(answered, { { "set-cookie", Op::Remove, "" }, { "x-seen", Op::Append, "one" }, { "x-seen", Op::Append, "two" } }, true);
        CHECK_EQ(answered.size(), std::size_t { 3 });
        CHECK_EQ(answered[1].value + answered[2].value, std::string("onetwo")); // a response says a header twice
    }

    // --- Many rules, filed and found --------------------------------------------------------
    {
        RuleSet rules;
        for (std::uint32_t i = 1; i <= 2000; ++i) {
            std::string const condition = i % 3 == 0 ? "{\"requestDomains\":[\"host" + std::to_string(i) + ".test\"]}"
                : i % 3 == 1                         ? "{\"urlFilter\":\"||site" + std::to_string(i) + ".test^\"}"
                                                     : "{\"urlFilter\":\"/path" + std::to_string(i) + "/*.js\"}";
            std::optional<NetRule> rule = rule_of("{\"id\":" + std::to_string(i) + ",\"action\":{\"type\":\"block\"},\"condition\":" + condition + "}");
            CHECK(rule.has_value());
            if (rule)
                rules.add(std::move(*rule));
        }
        CHECK_EQ(rules.size(), std::size_t { 2000 });
        auto const found = [&](std::string_view url) {
            std::vector<std::uint32_t> ids;
            std::optional<net::Url> const parsed = net::parse_url(url);
            rules.matching(make_net_request(*parsed, nullptr, RequestType::Script, "GET", 1), [&](NetRule const& rule) { ids.push_back(rule.id); });
            std::sort(ids.begin(), ids.end());
            std::string out;
            for (std::uint32_t const id : ids)
                out += (out.empty() ? "" : ",") + std::to_string(id);
            return out;
        };
        // What the index finds is what trying every rule finds.
        auto const tried = [&](std::string_view url) {
            std::string out;
            std::optional<net::Url> const parsed = net::parse_url(url);
            NetRequest const request = make_net_request(*parsed, nullptr, RequestType::Script, "GET", 1);
            for (NetRule const* const rule : rules.all()) {
                if (rule->matches(request))
                    out += (out.empty() ? "" : ",") + std::to_string(rule->id);
            }
            return out;
        };
        for (std::string_view const url : { "https://www.site100.test/path101/a.js", "https://host300.test/", "https://a.host300.test/path302/x.js",
                 "https://nothing.test/", "https://site1.test/path2/b.js?path5/c.js" }) {
            CHECK_EQ(found(url), tried(url));
        }
        CHECK_EQ(found("https://www.site100.test/path101/a.js"), std::string("100,101"));
        CHECK_EQ(found("https://a.host300.test/path302/x.js"), std::string("300,302"));
        CHECK_EQ(found("https://nothing.test/"), std::string());
        // Taken out, a rule is found no more; put in again under its number, it is the new one.
        CHECK(rules.remove(100));
        CHECK(!rules.remove(100));
        CHECK_EQ(found("https://www.site100.test/path101/a.js"), std::string("101"));
        rules.add(*rule_of("{\"id\":101,\"action\":{\"type\":\"allow\"},\"condition\":{\"urlFilter\":\"nothing\"}}"));
        CHECK_EQ(found("https://www.site100.test/path101/a.js"), std::string());
        CHECK_EQ(found("https://nothing.test/"), std::string("101"));
        CHECK_EQ(rules.size(), std::size_t { 1999 });
        for (std::uint32_t i = 1; i <= 1500; ++i)
            rules.remove(i);
        CHECK_EQ(rules.size(), std::size_t { 500 });
        CHECK_EQ(found("https://host1800.test/"), std::string("1800"));
        CHECK_EQ(found("https://host300.test/"), std::string());
        CHECK(rules.find(1800) != nullptr);
        CHECK(rules.find(300) == nullptr);
    }

    // --- An installed extension's rules -------------------------------------------------------
    std::error_code error;
    std::filesystem::remove_all(profile, error);
    {
        Store store;
        store.set_directory(profile);
        std::vector<std::string> problems;
        std::optional<std::string> const id = store.install(fixtures + "/gatekeeper", 1000, &problems);
        CHECK(id.has_value());
        CHECK_EQ(id.value_or(""), gatekeeper);
        Requests& requests = store.requests();
        CHECK(requests.active());
        struct Answer {
            std::string kind;
            std::string to;
            std::shared_ptr<RequestPass> pass;
        };
        auto const ask = [&](Asked const& asked, std::string const& top = {}, bool private_tab = false) {
            std::optional<net::Url> const url = net::parse_url(asked.url);
            std::optional<net::Url> const initiator = asked.initiator.empty() ? std::nullopt : net::parse_url(asked.initiator);
            std::optional<net::Url> const document = top.empty() ? initiator : net::parse_url(top);
            RequestInfo info;
            info.url = &*url;
            info.initiator = initiator ? &*initiator : nullptr;
            info.top = document ? &*document : nullptr;
            info.type = asked.type;
            info.method = asked.method;
            info.tab = asked.tab;
            info.private_tab = private_tab;
            RequestVerdict verdict = requests.before_request(info);
            Answer answer;
            answer.kind = verdict.kind == RequestVerdict::Kind::Block ? "block:" + verdict.by
                : verdict.kind == RequestVerdict::Kind::Redirect      ? "redirect"
                                                                      : "go";
            answer.to = verdict.redirect ? verdict.redirect->serialize() : std::string();
            answer.pass = verdict.pass;
            return answer;
        };
        Requests::Counts const counts = requests.counts(gatekeeper);
        CHECK_EQ(counts.static_rules, std::size_t { 15 }); // sixteen written, one of them no rule
        CHECK_EQ(counts.problems.size(), std::size_t { 1 });
        if (!counts.problems.empty())
            CHECK_EQ(counts.problems[0], std::string("main: rule 12: there is no action \"nothing\""));

        // Refused; let through by a weightier rule; and only at a label of the host.
        CHECK_EQ(ask({ "http://barred.test/banner.png", RequestType::Image, "http://page.test/" }).kind, std::string("block:Gatekeeper"));
        CHECK_EQ(ask({ "http://sub.barred.test/banner.png", RequestType::Script, "http://page.test/" }).kind, std::string("block:Gatekeeper"));
        CHECK_EQ(ask({ "http://barred.test/allowed/banner.png", RequestType::Image, "http://page.test/" }).kind, std::string("go"));
        CHECK_EQ(ask({ "http://notbarred.test/banner.png", RequestType::Image, "http://page.test/" }).kind, std::string("go"));
        CHECK_EQ(ask({ "http://other.test/?next=barred.test", RequestType::Image, "http://page.test/" }).kind, std::string("go"));
        // A tab's own document only by a rule that names it.
        CHECK_EQ(ask({ "http://barred.test/", RequestType::MainFrame }).kind, std::string("go"));
        CHECK_EQ(ask({ "http://walled.test/", RequestType::MainFrame }).kind, std::string("block:Gatekeeper"));
        CHECK_EQ(ask({ "http://walled.test/x.png", RequestType::Image, "http://page.test/" }).kind, std::string("go"));
        // What is not of the web is no one's to judge. What an extension's
        // page asks for is its own rules' to judge, and no other extension's.
        CHECK_EQ(ask({ "file:///barred.test/banner.png", RequestType::Image }).kind, std::string("go"));
        CHECK_EQ(ask({ "http://barred.test/banner.png", RequestType::Image, "chrome-extension://" + gatekeeper + "/panel.html" }).kind, std::string("block:Gatekeeper"));
        CHECK_EQ(ask({ "http://barred.test/banner.png", RequestType::Image, "chrome-extension://aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/panel.html" }).kind, std::string("go"));
        // Sent to a file of the extension's, where it may act for both the address and the page.
        Answer redirected = ask({ "http://www.redirect.test/pic.png", RequestType::Image, "http://www.redirect.test/page" });
        CHECK_EQ(redirected.kind, std::string("redirect"));
        CHECK_EQ(redirected.to, "chrome-extension://" + gatekeeper + "/pixel.png");
        CHECK_EQ(ask({ "http://www.redirect.test/pic.png", RequestType::Script, "http://www.redirect.test/page" }).kind, std::string("go"));
        CHECK_EQ(ask({ "http://www.redirect.test/pic.png", RequestType::Image, "http://page.test/" }).kind, std::string("go")); // not for that page
        CHECK_EQ(ask({ "http://noaccess.test/", RequestType::MainFrame }).kind, std::string("go")); // nor for that address
        // Sent over HTTPS, once.
        Answer const upgraded = ask({ "http://upgrade.test/a.js", RequestType::Script, "http://page.test/" });
        CHECK_EQ(upgraded.kind + " " + upgraded.to, std::string("redirect https://upgrade.test/a.js"));
        CHECK_EQ(ask({ "https://upgrade.test/a.js", RequestType::Script, "http://page.test/" }).kind, std::string("go"));
        // By what an expression caught, and by parts.
        Answer const item = ask({ "http://www.redirect.test/item/42", RequestType::MainFrame });
        CHECK_EQ(item.kind + " " + item.to, std::string("redirect https://www.redirect.test/thing?id=42"));
        CHECK_EQ(ask({ "http://www.redirect.test/item/x", RequestType::MainFrame }).kind, std::string("go"));
        Answer const moved = ask({ "http://old.redirect.test/a/b?utm=1&keep=2", RequestType::MainFrame });
        CHECK_EQ(moved.kind + " " + moved.to, std::string("redirect https://new.redirect.test/a/b?keep=2&from=old+site"));
        // By who asks.
        CHECK_EQ(ask({ "http://cdn.test/tracker.js", RequestType::Script, "http://www.page.test/" }).kind, std::string("block:Gatekeeper"));
        CHECK_EQ(ask({ "http://cdn.test/tracker.js", RequestType::Script, "http://other.test/" }).kind, std::string("go"));
        CHECK_EQ(ask({ "http://www.page.test/tracker.js", RequestType::Script, "http://www.page.test/" }).kind, std::string("go"));
        // By how.
        CHECK_EQ(ask({ "http://posts.test/form", RequestType::Xhr, "http://page.test/", "POST" }).kind, std::string("block:Gatekeeper"));
        CHECK_EQ(ask({ "http://posts.test/form", RequestType::Xhr, "http://page.test/", "GET" }).kind, std::string("go"));
        // Everything a trusted page asks for goes, whatever a lesser rule says.
        CHECK_EQ(ask({ "http://barred.test/banner.png", RequestType::Image, "http://trusted.test/" }).kind, std::string("go"));
        CHECK_EQ(ask({ "http://barred.test/banner.png", RequestType::Image, "http://frame.test/", "GET", 1 }, "http://trusted.test/").kind, std::string("go"));
        // Headers, both ways.
        Answer const headed = ask({ "http://headers.test/data", RequestType::Xhr, "http://headers.test/" });
        CHECK_EQ(headed.kind, std::string("go"));
        CHECK(headed.pass != nullptr);
        if (headed.pass) {
            std::vector<net::Header> sent { { "Accept-Language", "en" }, { "Accept", "*/*" } };
            std::optional<net::Url> const where = net::parse_url("http://headers.test/data");
            requests.before_send(*headed.pass, *where, sent);
            CHECK_EQ(sent.size(), std::size_t { 2 });
            CHECK_EQ(sent[1].name + "=" + sent[1].value, std::string("x-gate=open"));
            net::ResponseHead came;
            came.status = 200;
            came.status_text = "OK";
            came.headers = { { "Set-Cookie", "a=1" }, { "Content-Type", "text/plain" } };
            CHECK(!requests.headers_received(*headed.pass, *where, came).has_value());
            CHECK_EQ(came.headers.size(), std::size_t { 2 });
            CHECK_EQ(came.headers[1].name + "=" + came.headers[1].value, std::string("x-seen=gatekeeper"));
        }
        CHECK(ask({ "http://plain.test/data", RequestType::Xhr, "http://plain.test/" }).pass == nullptr);
        // A private tab, until the reader lets the extension into those.
        CHECK_EQ(ask({ "http://barred.test/banner.png", RequestType::Image, "http://page.test/" }, {}, true).kind, std::string("go"));
        CHECK(store.set_private_allowed(gatekeeper, true));
        CHECK_EQ(ask({ "http://barred.test/banner.png", RequestType::Image, "http://page.test/" }, {}, true).kind, std::string("block:Gatekeeper"));

        // --- The API ----------------------------------------------------------------------
        Context joining;
        joining.extension = gatekeeper;
        std::uint64_t const page = store.bus().join(joining, [] {});
        auto const call = [&](std::string_view method, std::string_view args) {
            ApiAnswer const answer = answer_call(store, page, "declarativeNetRequest." + std::string(method), args);
            return answer.error.empty() ? answer.json : "error: " + answer.error;
        };
        CHECK_EQ(call("getEnabledRulesets", "{}"), std::string("[\"main\"]"));
        CHECK_EQ(call("getDynamicRules", "{}"), std::string("[]"));
        CHECK_EQ(call("getAvailableStaticRuleCount", "{}"), std::string("329985"));
        CHECK_EQ(call("isRegexSupported", "{\"options\":{\"regex\":\"^a(b)$\"}}"), std::string("{\"isSupported\":true}"));
        CHECK_EQ(call("isRegexSupported", "{\"options\":{\"regex\":\"(\"}}"), std::string("{\"isSupported\":false,\"reason\":\"syntaxError\"}"));
        // A ruleset of its package turned on, and one rule of another off.
        CHECK_EQ(ask({ "http://extra.test/x.js", RequestType::Script, "http://page.test/" }).kind, std::string("go"));
        CHECK_EQ(call("updateEnabledRulesets", "{\"options\":{\"enableRulesetIds\":[\"nowhere\"]}}"), std::string("error: Invalid ruleset id: nowhere."));
        CHECK_EQ(call("updateEnabledRulesets", "{\"options\":{\"enableRulesetIds\":[\"extra\"]}}"), std::string("null"));
        CHECK_EQ(call("getEnabledRulesets", "{}"), std::string("[\"main\",\"extra\"]"));
        CHECK_EQ(ask({ "http://extra.test/x.js", RequestType::Script, "http://page.test/" }).kind, std::string("block:Gatekeeper"));
        CHECK_EQ(call("updateStaticRules", "{\"options\":{\"rulesetId\":\"main\",\"disableRuleIds\":[11]}}"), std::string("null"));
        CHECK_EQ(call("getDisabledRuleIds", "{\"options\":{\"rulesetId\":\"main\"}}"), std::string("[11]"));
        CHECK_EQ(ask({ "http://posts.test/form", RequestType::Xhr, "http://page.test/", "POST" }).kind, std::string("go"));
        // Rules added while it runs: all of a change, or none of it.
        std::string const later = "{\"id\":100,\"action\":{\"type\":\"block\"},\"condition\":{\"urlFilter\":\"||later.test^\"}}";
        CHECK_EQ(call("updateDynamicRules", "{\"options\":{\"addRules\":[" + later + ",{\"id\":101,\"action\":{\"type\":\"explode\"}}]}}"),
            std::string("error: The rule could not be added: rule 101: there is no action \"explode\"."));
        CHECK_EQ(call("getDynamicRules", "{}"), std::string("[]"));
        CHECK_EQ(call("updateDynamicRules", "{\"options\":{\"addRules\":[" + later + "]}}"), std::string("null"));
        CHECK_EQ(call("updateDynamicRules", "{\"options\":{\"addRules\":[" + later + "]}}"),
            std::string("error: Rule with id 100 does not have a unique ID."));
        CHECK_EQ(call("updateDynamicRules", "{\"options\":{\"removeRuleIds\":[100],\"addRules\":[" + later + "]}}"), std::string("null"));
        CHECK_EQ(call("getDynamicRules", "{}"), "[" + later + "]");
        CHECK_EQ(call("getDynamicRules", "{\"filter\":{\"ruleIds\":[5]}}"), std::string("[]"));
        CHECK_EQ(ask({ "http://later.test/x.js", RequestType::Script, "http://page.test/" }).kind, std::string("block:Gatekeeper"));
        CHECK_EQ(call("updateDynamicRules", "{\"options\":{\"addRules\":[{\"id\":102,\"action\":{\"type\":\"block\"},\"condition\":{\"tabIds\":[3]}}]}}"),
            std::string("error: Rule 102: only a session's rules can name tabs."));
        // Rules for this run only, which may name tabs.
        CHECK_EQ(call("updateSessionRules", "{\"options\":{\"addRules\":[{\"id\":1,\"action\":{\"type\":\"block\"},\"condition\":{\"urlFilter\":\"||tabbed.test^\",\"tabIds\":[7]}}]}}"),
            std::string("null"));
        CHECK_EQ(ask({ "http://tabbed.test/x.js", RequestType::Script, "http://page.test/", "GET", 7 }).kind, std::string("block:Gatekeeper"));
        CHECK_EQ(ask({ "http://tabbed.test/x.js", RequestType::Script, "http://page.test/", "GET", 8 }).kind, std::string("go"));
        Requests::Counts const after = requests.counts(gatekeeper);
        CHECK_EQ(after.static_rules, std::size_t { 16 });
        CHECK_EQ(after.dynamic_rules, std::size_t { 1 });
        CHECK_EQ(after.session_rules, std::size_t { 1 });
        // What a request it describes would meet.
        CHECK_EQ(call("testMatchOutcome", "{\"request\":{\"url\":\"http://barred.test/a.png\",\"type\":\"image\",\"initiator\":\"http://page.test/\"}}"),
            std::string("{\"matchedRules\":[{\"ruleId\":1,\"rulesetId\":\"main\"}]}"));
        CHECK_EQ(call("testMatchOutcome", "{\"request\":{\"url\":\"http://later.test/a.png\",\"type\":\"image\"}}"),
            std::string("{\"matchedRules\":[{\"ruleId\":100,\"rulesetId\":\"_dynamic\"}]}"));
        CHECK_EQ(call("testMatchOutcome", "{\"request\":{\"url\":\"http://quiet.test/a.png\",\"type\":\"image\"}}"), std::string("{\"matchedRules\":[]}"));
        // The count on its button, for a tab, from when it asks for one; a
        // tab that goes to a new page starts again.
        CHECK(!requests.badge_count(gatekeeper, 21).has_value());
        std::uint64_t const badges = requests.badge_changes();
        CHECK_EQ(call("setExtensionActionOptions", "{\"options\":{\"displayActionCountAsBadgeText\":true}}"), std::string("null"));
        CHECK(requests.badge_changes() != badges);
        CHECK_EQ(requests.badge_count(gatekeeper, 21).value_or(99), std::uint64_t { 0 });
        ask({ "http://barred.test/1.png", RequestType::Image, "http://page.test/", "GET", 21 });
        ask({ "http://barred.test/2.png", RequestType::Image, "http://page.test/", "GET", 21 });
        ask({ "http://quiet.test/3.png", RequestType::Image, "http://page.test/", "GET", 21 });
        ask({ "http://barred.test/allowed/4.png", RequestType::Image, "http://page.test/", "GET", 21 }); // let through: not counted
        CHECK_EQ(requests.badge_count(gatekeeper, 21).value_or(99), std::uint64_t { 2 });
        CHECK_EQ(requests.badge_count(gatekeeper, 22).value_or(99), std::uint64_t { 0 });
        std::string const matched = call("getMatchedRules", "{\"filter\":{\"tabId\":21}}");
        CHECK(matched.starts_with("{\"rulesMatchedInfo\":[{\"rule\":{\"ruleId\":1,\"rulesetId\":\"main\"},\"tabId\":21,\"timeStamp\":"));
        CHECK(matched.find("\"ruleId\":2,") != std::string::npos); // the rule that let one through is told of too
        CHECK(call("getMatchedRules", "{\"filter\":{\"tabId\":22}}") == "{\"rulesMatchedInfo\":[]}");
        requests.page_begins(21);
        CHECK_EQ(requests.badge_count(gatekeeper, 21).value_or(99), std::uint64_t { 0 });
        store.bus().leave(page);

        // Turned off it has no say; turned on again it has what it kept —
        // the rules it added and its switches — and not the session's.
        CHECK(store.set_enabled(gatekeeper, false));
        CHECK(!requests.active());
        CHECK_EQ(ask({ "http://barred.test/banner.png", RequestType::Image, "http://page.test/" }).kind, std::string("go"));
        CHECK(store.set_enabled(gatekeeper, true));
        CHECK(requests.active());
    }
    {
        // Another run of the browser, from what the profile keeps.
        Store first;
        first.set_directory(profile);
        std::optional<std::string> const id = first.install(fixtures + "/gatekeeper", 1000);
        CHECK(id.has_value());
        Requests::Counts const counts = first.requests().counts(gatekeeper);
        CHECK_EQ(counts.static_rules, std::size_t { 16 }); // "extra" is still on
        CHECK_EQ(counts.dynamic_rules, std::size_t { 1 });
        CHECK_EQ(counts.session_rules, std::size_t { 0 });
        std::optional<net::Url> const url = net::parse_url("http://later.test/x.js");
        std::optional<net::Url> const posts = net::parse_url("http://posts.test/form");
        std::optional<net::Url> const from = net::parse_url("http://page.test/");
        RequestInfo info;
        info.url = &*url;
        info.initiator = &*from;
        info.top = &*from;
        info.type = RequestType::Script;
        CHECK(first.requests().before_request(info).kind == RequestVerdict::Kind::Block);
        info.url = &*posts;
        info.type = RequestType::Xhr;
        info.method = "POST";
        CHECK(first.requests().before_request(info).kind == RequestVerdict::Kind::Go); // rule 11 is still off
        // Removed, its rules go with it.
        CHECK(first.remove(gatekeeper));
        CHECK(!first.requests().active());
        CHECK(!std::filesystem::exists(std::filesystem::path(profile) / gatekeeper / "rules.json"));
    }
    std::filesystem::remove_all(profile, error);
    return test::report("test_extension_requests");
}
