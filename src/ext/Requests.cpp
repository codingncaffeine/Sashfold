#include "ext/Requests.h"

#include "ext/Api.h"
#include "ext/Resources.h"
#include "ext/Store.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace sashfold::ext {

namespace {

// What both stores let an extension's package hold, and what every
// extension is promised of it.
constexpr std::size_t static_rule_limit = 330000;
constexpr std::size_t dynamic_rule_limit = 30000;
constexpr std::size_t session_rule_limit = 5000;
constexpr std::size_t matched_kept = 2000;

std::string lowercase(std::string_view text)
{
    std::string out(text);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

double now_ms()
{
    return std::chrono::duration<double, std::milli>(std::chrono::system_clock::now().time_since_epoch()).count();
}

ApiAnswer failed(std::string words)
{
    ApiAnswer answer;
    answer.error = std::move(words);
    return answer;
}

// The order in which, of two rules of one priority, the first decides.
int rank(RuleAction action)
{
    switch (action) {
    case RuleAction::Allow:
        return 5;
    case RuleAction::AllowAllRequests:
        return 4;
    case RuleAction::Block:
        return 3;
    case RuleAction::UpgradeScheme:
        return 2;
    case RuleAction::Redirect:
        return 1;
    case RuleAction::ModifyHeaders:
        return 0;
    }
    return 0;
}

bool judged_scheme(std::string_view scheme)
{
    return scheme == "http" || scheme == "https" || scheme == "ws" || scheme == "wss";
}

std::vector<std::uint32_t> ids_of(JsonValue const& args, std::string_view key)
{
    std::vector<std::uint32_t> out;
    if (JsonValue const* const list = args.get(key); list && list->is_array()) {
        for (JsonValue const& entry : list->as_array()) {
            if (entry.is_number() && entry.as_number() >= 1 && entry.as_number() <= 4294967295.0)
                out.push_back(static_cast<std::uint32_t>(entry.as_number()));
        }
    }
    return out;
}

bool truthy(JsonValue const& response, std::string_view key)
{
    JsonValue const* const value = response.get(key);
    return value && value->is_bool() && value->as_bool();
}

std::vector<std::string> names_of(JsonValue const& args, std::string_view key)
{
    std::vector<std::string> out;
    if (JsonValue const* const list = args.get(key); list && list->is_array()) {
        for (JsonValue const& entry : list->as_array()) {
            if (entry.is_string())
                out.push_back(entry.as_string());
        }
    }
    return out;
}

}

void apply_header_changes(std::vector<net::Header>& headers, std::vector<HeaderChange> const& changes, bool response)
{
    enum class Done : std::uint8_t { Appended, Set, Removed };
    std::map<std::string, Done> done;
    for (HeaderChange const& change : changes) {
        auto const had = done.find(change.header);
        if (had != done.end() && (had->second == Done::Removed || change.operation != HeaderChange::Operation::Append))
            continue;
        auto const same = [&](net::Header const& header) { return lowercase(header.name) == change.header; };
        switch (change.operation) {
        case HeaderChange::Operation::Remove:
            std::erase_if(headers, same);
            done[change.header] = Done::Removed;
            break;
        case HeaderChange::Operation::Set:
            std::erase_if(headers, same);
            headers.push_back({ change.header, change.value });
            done[change.header] = Done::Set;
            break;
        case HeaderChange::Operation::Append: {
            // A response may carry a header twice; a request says each
            // once, its values in a list.
            auto const found = std::find_if(headers.begin(), headers.end(), same);
            if (response || found == headers.end())
                headers.push_back({ change.header, change.value });
            else
                found->value += (change.header == "cookie" ? "; " : ", ") + change.value;
            if (had == done.end())
                done[change.header] = Done::Appended;
            break;
        }
        }
    }
}

Requests::Requests(Store& store)
    : m_store(store)
{
}

Requests::~Requests() = default;

Requests::Extension* Requests::find(std::string_view id)
{
    for (Extension& extension : m_extensions) {
        if (extension.id == id)
            return &extension;
    }
    return nullptr;
}

void Requests::sync()
{
    std::uint64_t const now = m_store.changes();
    if (now == m_seen)
        return;
    m_seen = now;
    std::vector<Installed> const list = m_store.list();
    std::erase_if(m_extensions, [&](Extension const& extension) {
        auto const entry = std::find_if(list.begin(), list.end(), [&](Installed const& one) { return one.id == extension.id; });
        return entry == list.end() || !entry->enabled || entry->revision != extension.revision;
    });
    for (Installed const& entry : list) {
        if (!entry.enabled)
            continue;
        std::shared_ptr<Loaded const> const loaded = m_store.open(entry.id);
        if (!loaded)
            continue;
        bool const plain = loaded->manifest.has_permission("declarativeNetRequest");
        bool const with_access = loaded->manifest.has_permission("declarativeNetRequestWithHostAccess");
        if (Extension* const known = find(entry.id)) {
            // (What it may do can have changed: the reader grants and takes back.)
            known->loaded = loaded;
            known->works_private = entry.private_allowed && !entry.private_refused;
            known->all_need_access = with_access && !plain;
            known->feedback = loaded->manifest.has_permission("declarativeNetRequestFeedback") || loaded->manifest.has_permission("activeTab");
            if (!plain && !with_access)
                std::erase_if(m_extensions, [&](Extension const& one) { return one.id == entry.id; });
            continue;
        }
        if (!plain && !with_access)
            continue;
        Extension extension;
        extension.id = entry.id;
        extension.revision = entry.revision;
        extension.loaded = loaded;
        extension.works_private = entry.private_allowed && !entry.private_refused;
        extension.all_need_access = with_access && !plain;
        extension.feedback = loaded->manifest.has_permission("declarativeNetRequestFeedback") || loaded->manifest.has_permission("activeTab");
        if (std::string const folder = m_store.folder_of(entry.id); !folder.empty())
            extension.file = (std::filesystem::path(folder) / "rules.json").string();
        load(extension);
        m_extensions.push_back(std::move(extension));
    }
    // Of two extensions with a say, the one installed last has it first.
    std::stable_sort(m_extensions.begin(), m_extensions.end(), [&](Extension const& a, Extension const& b) {
        auto const when = [&](Extension const& extension) {
            auto const entry = std::find_if(list.begin(), list.end(), [&](Installed const& one) { return one.id == extension.id; });
            return entry == list.end() ? std::int64_t { 0 } : entry->installed_at;
        };
        return when(a) > when(b);
    });
    m_any_rules.store(!m_extensions.empty());
}

// What each listener's extension may do, read again when anything about
// the extensions has changed. Called with the lock held.
void Requests::refresh_listeners()
{
    std::uint64_t const now = m_store.changes();
    if (now == m_listeners_seen)
        return;
    m_listeners_seen = now;
    for (Listener& listener : m_listeners) {
        if (std::shared_ptr<Loaded const> loaded = m_store.open(listener.extension))
            listener.loaded = std::move(loaded);
    }
    std::erase_if(m_listeners, [](Listener const& one) { return !one.loaded->manifest.has_permission("webRequest"); });
    m_listener_count.store(m_listeners.size());
}

void Requests::load(Extension& extension)
{
    for (RuleResource const& resource : extension.loaded->manifest.rule_resources) {
        StaticRules ruleset;
        ruleset.id = resource.id;
        ruleset.path = resource.path;
        ruleset.enabled = resource.enabled;
        extension.statics.push_back(std::move(ruleset));
    }
    // What the extension changed since: which rulesets are on, which of
    // their rules are off, and the rules it added while it ran.
    if (!extension.file.empty()) {
        std::ifstream in(extension.file, std::ios::binary);
        std::stringstream text;
        text << in.rdbuf();
        if (std::optional<JsonValue> const kept = in ? JsonValue::parse(text.str()) : std::nullopt) {
            for (StaticRules& ruleset : extension.statics) {
                if (JsonValue const* const sets = kept->get("rulesets")) {
                    if (JsonValue const* const on = sets->get(ruleset.id); on && on->is_bool())
                        ruleset.enabled = on->as_bool();
                }
                if (JsonValue const* const off = kept->get("disabled")) {
                    for (std::uint32_t const id : ids_of(*off, ruleset.id))
                        ruleset.disabled.insert(id);
                }
            }
            if (JsonValue const* const dynamic = kept->get("dynamic"); dynamic && dynamic->is_array()) {
                for (JsonValue const& entry : dynamic->as_array()) {
                    if (std::optional<NetRule> rule = parse_net_rule(entry, true))
                        extension.dynamic.add(std::move(*rule));
                }
            }
        }
    }
    for (StaticRules& ruleset : extension.statics) {
        if (ruleset.enabled)
            read_static(extension, ruleset);
    }
    count_frame_rules(extension);
}

void Requests::read_static(Extension& extension, StaticRules& ruleset)
{
    if (ruleset.read)
        return;
    ruleset.read = true;
    std::optional<std::string> const text = extension.loaded->package.read_text(ruleset.path, 64u << 20);
    std::optional<JsonValue> const rules = text ? JsonValue::parse(*text) : std::nullopt;
    if (!rules || !rules->is_array()) {
        extension.problems.push_back("The ruleset \"" + ruleset.id + "\" (" + ruleset.path + ") could not be read.");
        return;
    }
    for (JsonValue const& entry : rules->as_array()) {
        std::string problem;
        if (std::optional<NetRule> rule = parse_net_rule(entry, false, &problem))
            ruleset.rules.add(std::move(*rule));
        else if (extension.problems.size() < 50)
            extension.problems.push_back(ruleset.id + ": " + problem);
    }
}

void Requests::count_frame_rules(Extension& extension)
{
    std::size_t count = 0;
    auto const of = [&](RuleSet const& rules) {
        for (NetRule const* const rule : rules.all())
            count += rule->action == RuleAction::AllowAllRequests ? 1 : 0;
    };
    for (StaticRules const& ruleset : extension.statics) {
        if (ruleset.enabled)
            of(ruleset.rules);
    }
    of(extension.dynamic);
    of(extension.session);
    extension.frame_rules = count;
}

void Requests::write(Extension const& extension) const
{
    if (extension.file.empty())
        return;
    std::string out = "{\"rulesets\":{";
    bool first = true;
    for (StaticRules const& ruleset : extension.statics) {
        out += (first ? "" : ",") + json_quoted(ruleset.id) + ":" + (ruleset.enabled ? "true" : "false");
        first = false;
    }
    out += "},\"disabled\":{";
    first = true;
    for (StaticRules const& ruleset : extension.statics) {
        if (ruleset.disabled.empty())
            continue;
        out += (first ? "" : ",") + json_quoted(ruleset.id) + ":[";
        first = false;
        bool first_id = true;
        for (std::uint32_t const id : ruleset.disabled) {
            out += (first_id ? "" : ",") + std::to_string(id);
            first_id = false;
        }
        out += "]";
    }
    out += "},\"dynamic\":[";
    first = true;
    for (NetRule const* const rule : extension.dynamic.all()) {
        out += (first ? "" : ",") + rule->source;
        first = false;
    }
    out += "]}\n";
    std::error_code ignored;
    std::filesystem::create_directories(std::filesystem::path(extension.file).parent_path(), ignored);
    std::string const scratch = extension.file + ".new";
    {
        std::ofstream file(scratch, std::ios::binary | std::ios::trunc);
        file << out;
        if (!file)
            return;
    }
    std::filesystem::rename(scratch, extension.file, ignored);
}

// (Under m_flow_mutex.)
void Requests::count_flows()
{
    m_flow_count.store(m_flows.size());
    m_flows_ended.store(static_cast<std::size_t>(
        std::count_if(m_flows.begin(), m_flows.end(), [](auto const& flow) { return flow.second.ended.has_value(); })));
}

void Requests::watch_flow(std::uint64_t flow, std::vector<std::string> ends)
{
    std::lock_guard lock(m_flow_mutex);
    m_flows[flow] = Flow { std::move(ends), std::nullopt };
    count_flows();
}

std::optional<std::string> Requests::flow_ended(std::uint64_t flow)
{
    std::lock_guard lock(m_flow_mutex);
    auto const found = m_flows.find(flow);
    if (found == m_flows.end() || !found->second.ended)
        return std::nullopt;
    std::optional<std::string> ended = std::move(found->second.ended);
    m_flows.erase(found);
    count_flows();
    return ended;
}

void Requests::forget_flow(std::uint64_t flow)
{
    std::lock_guard lock(m_flow_mutex);
    m_flows.erase(flow);
    count_flows();
}

bool Requests::active()
{
    if (m_listener_count.load() != 0 || m_flow_count.load() != 0)
        return true;
    std::lock_guard lock(m_mutex);
    sync();
    return m_any_rules.load();
}

// Whether the extension may act on this request by that rule: refusing,
// upgrading and letting through need no leave of the site; sending
// elsewhere and changing headers need its host permission, for the address
// asked and for the document that asks.
bool Requests::usable(Extension const& extension, NetRule const& rule, RequestInfo const& info) const
{
    bool const needs = extension.all_need_access || rule.action == RuleAction::Redirect || rule.action == RuleAction::ModifyHeaders;
    if (!needs)
        return true;
    Manifest const& manifest = extension.loaded->manifest;
    if (!manifest.has_host_access(*info.url))
        return false;
    return !info.initiator || !judged_scheme(info.initiator->scheme) || manifest.has_host_access(*info.initiator);
}

Requests::Decision Requests::decide(Extension& extension, NetRequest const& request, RequestInfo const& info)
{
    Decision decision;
    std::vector<std::pair<NetRule const*, std::string const*>> header_rules;
    static std::string const dynamic_name = "_dynamic";
    static std::string const session_name = "_session";
    bool const upgradeable = info.url->scheme == "http" || info.url->scheme == "ws";
    auto const better = [&](NetRule const& rule) {
        return !decision.rule || rule.priority > decision.rule->priority
            || (rule.priority == decision.rule->priority && rank(rule.action) > rank(decision.rule->action));
    };
    auto const take = [&](NetRule const& rule, std::string const& ruleset) {
        if (!usable(extension, rule, info))
            return;
        if (rule.action == RuleAction::ModifyHeaders) {
            header_rules.emplace_back(&rule, &ruleset);
            return;
        }
        if (rule.action == RuleAction::UpgradeScheme && !upgradeable)
            return;
        if (rule.action == RuleAction::Allow || rule.action == RuleAction::AllowAllRequests)
            decision.allow_priority = std::max(decision.allow_priority.value_or(0), rule.priority);
        if (better(rule)) {
            decision.rule = &rule;
            decision.ruleset = ruleset;
        }
    };
    auto const each = [&](NetRequest const& asked, std::function<void(NetRule const&, std::string const&)> const& found) {
        for (StaticRules const& ruleset : extension.statics) {
            if (!ruleset.enabled)
                continue;
            ruleset.rules.matching(asked, [&](NetRule const& rule) {
                if (!ruleset.disabled.contains(rule.id))
                    found(rule, ruleset.id);
            });
        }
        extension.dynamic.matching(asked, [&](NetRule const& rule) { found(rule, dynamic_name); });
        extension.session.matching(asked, [&](NetRule const& rule) { found(rule, session_name); });
    };
    each(request, take);
    // A rule that lets through everything a document asks for is held
    // against the documents the request is made in: the tab's, and the
    // frame's where that is another.
    if (extension.frame_rules != 0 && request.type != RequestType::MainFrame) {
        auto const frame = [&](net::Url const& document, net::Url const* its_parent, RequestType type) {
            if (!judged_scheme(document.scheme))
                return;
            each(make_net_request(document, its_parent, type, "get", request.tab), [&](NetRule const& rule, std::string const& ruleset) {
                if (rule.action == RuleAction::AllowAllRequests)
                    take(rule, ruleset);
            });
        };
        if (info.top)
            frame(*info.top, nullptr, RequestType::MainFrame);
        if (info.initiator && info.top && info.initiator->serialize(true) != info.top->serialize(true))
            frame(*info.initiator, info.top, RequestType::SubFrame);
    }
    // Headers are changed by the rules above every rule that lets the
    // request through, the weightiest first.
    std::stable_sort(header_rules.begin(), header_rules.end(), [](auto const& a, auto const& b) { return a.first->priority > b.first->priority; });
    for (auto const& [rule, ruleset] : header_rules) {
        if (!decision.allow_priority || rule->priority > *decision.allow_priority)
            decision.header_rules.emplace_back(rule, *ruleset);
    }
    return decision;
}

std::optional<net::Url> Requests::destination(Extension const& extension, NetRule const& rule, NetRequest const& request, net::Url const& url) const
{
    if (rule.action == RuleAction::UpgradeScheme) {
        net::Url upgraded = url;
        upgraded.scheme = url.scheme == "ws" ? "wss" : "https";
        if (upgraded.port == 80)
            upgraded.port.reset();
        return upgraded;
    }
    if (!rule.redirect.url.empty())
        return net::parse_url(rule.redirect.url);
    if (!rule.redirect.extension_path.empty())
        return net::parse_url(extension.loaded->entry.base_address() + rule.redirect.extension_path.substr(1));
    if (rule.redirect.transform)
        return transformed(url, *rule.redirect.transform);
    if (std::optional<std::vector<std::string>> const groups = rule.regex_groups(request)) {
        std::string const& form = rule.redirect.regex_substitution;
        std::string out;
        for (std::size_t i = 0; i < form.size(); ++i) {
            if (form[i] == '\\' && i + 1 < form.size()) {
                char const next = form[++i];
                if (next >= '0' && next <= '9') {
                    std::size_t const group = static_cast<std::size_t>(next - '0');
                    if (group < groups->size())
                        out += (*groups)[group];
                } else {
                    out.push_back(next);
                }
            } else {
                out.push_back(form[i]);
            }
        }
        return net::parse_url(out);
    }
    return std::nullopt;
}

void Requests::note(Extension& extension, NetRule const& rule, std::string const& ruleset, std::int64_t tab, bool counts)
{
    extension.matched.push_back({ rule.id, ruleset, tab, now_ms() });
    if (extension.matched.size() > matched_kept)
        extension.matched.pop_front();
    if (counts && tab >= 0) {
        ++extension.acted[tab];
        if (extension.badge)
            ++m_badge_changes;
    }
}

RequestVerdict Requests::before_request(RequestInfo const& info)
{
    RequestVerdict verdict;
    if (!info.url)
        return verdict;
    // A sign-in's page sent to the address that ends it: before any rule,
    // for no extension has a say over where another's sign-in ends.
    if (info.flow != 0 && info.type == RequestType::MainFrame && m_flow_count.load() != 0) {
        std::lock_guard lock(m_flow_mutex);
        auto const flow = m_flows.find(info.flow);
        if (flow != m_flows.end() && !flow->second.ended) {
            std::string const address = info.url->serialize();
            for (std::string const& end : flow->second.ends) {
                if (address.starts_with(end)) {
                    flow->second.ended = address;
                    count_flows();
                    verdict.kind = RequestVerdict::Kind::Block;
                    verdict.by = "the sign-in it was opened for";
                    return verdict;
                }
            }
        }
    }
    if (!judged_scheme(info.url->scheme))
        return verdict;
    if ((info.initiator && is_extension_scheme(info.initiator->scheme)) || (info.top && is_extension_scheme(info.top->scheme)))
        return verdict;
    NetRequest const request = make_net_request(*info.url, info.initiator, info.type, info.method, info.tab);
    {
        std::lock_guard lock(m_mutex);
        sync();
        struct Chosen {
            Extension* extension;
            Decision decision;
        };
        std::vector<Chosen> chosen;
        for (Extension& extension : m_extensions) {
            if (info.private_tab && !extension.works_private)
                continue;
            Decision decision = decide(extension, request, info);
            if (decision.rule || !decision.header_rules.empty())
                chosen.push_back({ &extension, std::move(decision) });
        }
        // A refusal by any extension stands; then the first that sends the
        // request elsewhere.
        for (Chosen& one : chosen) {
            if (one.decision.rule && one.decision.rule->action == RuleAction::Block) {
                note(*one.extension, *one.decision.rule, one.decision.ruleset, info.tab, true);
                verdict.kind = RequestVerdict::Kind::Block;
                verdict.by = one.extension->loaded->entry.name;
                return verdict;
            }
        }
        for (Chosen& one : chosen) {
            if (!one.decision.rule || (one.decision.rule->action != RuleAction::Redirect && one.decision.rule->action != RuleAction::UpgradeScheme))
                continue;
            std::optional<net::Url> to = destination(*one.extension, *one.decision.rule, request, *info.url);
            if (!to || to->serialize() == info.url->serialize())
                continue;
            note(*one.extension, *one.decision.rule, one.decision.ruleset, info.tab, true);
            verdict.kind = RequestVerdict::Kind::Redirect;
            verdict.by = one.extension->loaded->entry.name;
            verdict.redirect = std::move(to);
            return verdict;
        }
        for (Chosen& one : chosen) {
            if (one.decision.rule)
                note(*one.extension, *one.decision.rule, one.decision.ruleset, info.tab, false);
            for (auto const& [rule, ruleset] : one.decision.header_rules) {
                if (!verdict.pass)
                    verdict.pass = std::make_shared<RequestPass>();
                verdict.pass->request_headers.insert(verdict.pass->request_headers.end(), rule->request_headers.begin(), rule->request_headers.end());
                verdict.pass->response_headers.insert(verdict.pass->response_headers.end(), rule->response_headers.begin(), rule->response_headers.end());
                note(*one.extension, *rule, ruleset, info.tab, true);
            }
        }
        if (m_listener_count.load() != 0) {
            if (!verdict.pass)
                verdict.pass = std::make_shared<RequestPass>();
            verdict.pass->heard = true;
        }
        if (verdict.pass)
            describe(*verdict.pass, info, request);
    }
    if (!verdict.pass || !verdict.pass->heard)
        return verdict;
    // The listeners next: one may refuse the request, or send it elsewhere.
    for (Answered const& answer : tell("onBeforeRequest", *verdict.pass, *info.url, {}, nullptr, nullptr)) {
        if (truthy(answer.response, "cancel")) {
            tell("onErrorOccurred", *verdict.pass, *info.url, ",\"fromCache\":false,\"error\":\"net::ERR_BLOCKED_BY_CLIENT\"", nullptr, nullptr);
            verdict.kind = RequestVerdict::Kind::Block;
            verdict.by = answer.extension;
            verdict.pass.reset();
            return verdict;
        }
        std::optional<net::Url> to;
        if (JsonValue const* const where = answer.response.get("redirectUrl"); where && where->is_string())
            to = net::parse_url(where->as_string(), info.url);
        else if (truthy(answer.response, "upgradeToSecure") && (info.url->scheme == "http" || info.url->scheme == "ws")) {
            to = *info.url;
            to->scheme = info.url->scheme == "ws" ? "wss" : "https";
        }
        if (to && to->scheme != "javascript" && to->serialize() != info.url->serialize()) {
            verdict.kind = RequestVerdict::Kind::Redirect;
            verdict.by = answer.extension;
            verdict.redirect = std::move(to);
            return verdict;
        }
    }
    return verdict;
}

void Requests::page_begins(std::int64_t tab)
{
    std::lock_guard lock(m_mutex);
    for (Extension& extension : m_extensions) {
        if (extension.acted.erase(tab) != 0 && extension.badge)
            ++m_badge_changes;
    }
}

// --- webRequest --------------------------------------------------------------------

namespace {

// An address as the listeners' patterns and an extension's host
// permissions see it: a socket's as the page's it would be.
net::Url as_page_address(net::Url const& url)
{
    net::Url out = url;
    if (out.scheme == "ws")
        out.scheme = "http";
    else if (out.scheme == "wss")
        out.scheme = "https";
    return out;
}

std::string headers_json(std::vector<net::Header> const& headers)
{
    std::string out = "[";
    for (net::Header const& header : headers)
        out += std::string(out.size() > 1 ? "," : "") + "{\"name\":" + json_quoted(header.name) + ",\"value\":" + json_quoted(header.value) + "}";
    return out + "]";
}

// The headers a listener answered with, in place of the ones it was shown.
std::optional<std::vector<net::Header>> headers_of(JsonValue const& response, std::string_view key)
{
    JsonValue const* const list = response.get(key);
    if (!list || !list->is_array())
        return std::nullopt;
    std::vector<net::Header> out;
    for (JsonValue const& entry : list->as_array()) {
        JsonValue const* const name = entry.get("name");
        JsonValue const* const value = entry.get("value");
        if (name && name->is_string() && !name->as_string().empty())
            out.push_back({ name->as_string(), value && value->is_string() ? value->as_string() : std::string() });
    }
    return out;
}

// What a listener changed, carried over to the headers as they stand now
// (another listener may have changed them since both were shown them): the
// names it took out go, and the names whose values it changed are as it
// left them.
void carry_changes(std::vector<net::Header>& now, std::vector<net::Header> const& shown, std::vector<net::Header> const& answered)
{
    auto const values = [](std::vector<net::Header> const& of, std::string const& name) {
        std::vector<std::string> out;
        for (net::Header const& header : of) {
            if (lowercase(header.name) == name)
                out.push_back(header.value);
        }
        return out;
    };
    std::set<std::string> names;
    for (net::Header const& header : shown)
        names.insert(lowercase(header.name));
    for (net::Header const& header : answered)
        names.insert(lowercase(header.name));
    for (std::string const& name : names) {
        std::vector<std::string> const after = values(answered, name);
        if (values(shown, name) == after)
            continue;
        std::erase_if(now, [&](net::Header const& header) { return lowercase(header.name) == name; });
        for (net::Header const& header : answered) {
            if (lowercase(header.name) == name)
                now.push_back(header);
        }
    }
}

}

void Requests::set_patience(std::chrono::milliseconds patience)
{
    std::lock_guard lock(m_mutex);
    m_patience = patience;
}

void Requests::set_pump(std::function<bool()> pump)
{
    std::lock_guard lock(m_mutex);
    m_pump = std::move(pump);
    m_pump_thread = std::this_thread::get_id();
}

ApiAnswer Requests::listeners_call(Context const& caller, std::string_view method, JsonValue const& args)
{
    auto const number_of = [&](std::string_view key) {
        JsonValue const* const value = args.get(key);
        return value && value->is_number() && value->as_number() > 0 ? static_cast<std::uint64_t>(value->as_number()) : std::uint64_t { 0 };
    };
    if (method == "answer") {
        std::lock_guard lock(m_mutex);
        m_unanswering.erase(caller.id); // it answers: it is waited for again
        if (auto const wait = m_waits.find(number_of("reply")); wait != m_waits.end() && wait->second.context == caller.id && !wait->second.done) {
            wait->second.done = true;
            if (JsonValue const* const response = args.get("response"); response && response->is_object())
                wait->second.response = json_text(*response);
            m_answered.notify_all();
        }
        return {};
    }
    JsonValue const* const named = args.get("event");
    std::string const event = named && named->is_string() ? named->as_string() : std::string();
    if (method == "unlisten") {
        std::lock_guard lock(m_mutex);
        std::erase_if(m_listeners, [&](Listener const& one) { return one.context == caller.id && one.event == event && one.number == number_of("listener"); });
        m_listener_count.store(m_listeners.size());
        return {};
    }
    if (method != "listen")
        return failed("webRequest." + std::string(method) + " is not supported yet.");
    std::shared_ptr<Loaded const> const loaded = m_store.open(caller.extension);
    if (!loaded || !loaded->manifest.has_permission("webRequest"))
        return failed("The extension's manifest does not ask for webRequest.");
    Listener listener;
    listener.context = caller.id;
    listener.extension = caller.extension;
    listener.event = event;
    listener.number = number_of("listener");
    listener.loaded = loaded;
    if (JsonValue const* const filter = args.get("filter"); filter && filter->is_object()) {
        bool everything = false;
        for (std::string const& text : names_of(*filter, "urls")) {
            std::optional<MatchPattern> pattern = MatchPattern::parse(text);
            if (!pattern)
                return failed("'" + text + "' is not a valid URL pattern.");
            everything = everything || pattern->is_all_urls();
            listener.urls.push_back(std::move(*pattern));
        }
        if (everything)
            listener.urls.clear();
        for (std::string const& name : names_of(*filter, "types")) {
            if (std::optional<RequestType> const type = request_type_named(name))
                listener.types = static_cast<std::uint16_t>(listener.types | static_cast<std::uint16_t>(*type));
        }
        if (JsonValue const* const tab = filter->get("tabId"); tab && tab->is_number())
            listener.tab = static_cast<std::int64_t>(tab->as_number());
    }
    for (std::string const& extra : names_of(args, "extra")) {
        if (extra == "blocking" || extra == "asyncBlocking")
            listener.blocking = true;
        else if (extra == "requestHeaders")
            listener.request_headers = true;
        else if (extra == "responseHeaders")
            listener.response_headers = true;
    }
    // (Answering a sign-in is let to an extension that asked for that
    // alone, which is all a version 3 manifest may ask for.)
    bool const may_block = loaded->manifest.has_permission("webRequestBlocking")
        || (event == "onAuthRequired" && loaded->manifest.has_permission("webRequestAuthProvider"));
    if (listener.blocking && !may_block)
        return failed("You do not have permission to use blocking webRequest listeners. Be sure to declare the webRequestBlocking permission in your manifest.");
    // Only these four wait for an answer; the rest are told and no more.
    if (event != "onBeforeRequest" && event != "onBeforeSendHeaders" && event != "onHeadersReceived" && event != "onAuthRequired")
        listener.blocking = false;
    std::lock_guard lock(m_mutex);
    std::erase_if(m_listeners, [&](Listener const& one) { return one.context == listener.context && one.event == listener.event && one.number == listener.number; });
    m_listeners.push_back(std::move(listener));
    m_listener_count.store(m_listeners.size());
    return {};
}

// What the listeners are told of a request, set down once.
void Requests::describe(RequestPass& pass, RequestInfo const& info, NetRequest const& request)
{
    if (pass.id == 0)
        pass.id = info.request != 0 ? info.request : m_next_request++;
    pass.url = request.url;
    pass.type = info.type;
    pass.method = info.method.empty() ? std::string("GET") : std::string(info.method);
    pass.tab = info.tab;
    pass.private_tab = info.private_tab;
    pass.third_party = request.third_party;
    if (info.initiator) {
        pass.initiator = info.initiator->serialize(true);
        pass.origin = info.initiator->serialize_origin();
    }
    if (info.top)
        pass.document = info.top->serialize(true);
    if (info.type != RequestType::MainFrame) {
        pass.frame = info.frame;
        pass.parent_frame = info.frame == 0 ? -1 : std::max<std::int64_t>(0, info.parent_frame);
    }
}

std::vector<Requests::Answered> Requests::tell(std::string_view event, RequestPass const& pass, net::Url const& url, std::string const& more,
    std::vector<net::Header> const* request_headers, std::vector<net::Header> const* response_headers)
{
    struct Told {
        Listener listener;
        std::uint64_t reply = 0;
        bool unwaited = false; // asked for an answer that is not waited for
    };
    std::vector<Told> told;
    Bus& bus = m_store.bus();
    {
        std::lock_guard lock(m_mutex);
        // A listener whose part of the extension is gone is no listener.
        std::erase_if(m_listeners, [&](Listener const& one) { return !bus.context(one.context).has_value(); });
        m_listener_count.store(m_listeners.size());
        net::Url const address = as_page_address(url);
        std::optional<net::Url> const initiator = pass.initiator.empty() ? std::nullopt : net::parse_url(pass.initiator);
        refresh_listeners();
        for (Listener const& listener : m_listeners) {
            if (listener.event != event)
                continue;
            if (listener.types != 0 && (listener.types & static_cast<std::uint16_t>(pass.type)) == 0)
                continue;
            if (listener.tab && *listener.tab != pass.tab)
                continue;
            if (!listener.urls.empty()
                && std::none_of(listener.urls.begin(), listener.urls.end(), [&](MatchPattern const& pattern) { return pattern.matches(address); }))
                continue;
            // An extension hears of a request only where it has the
            // site's leave: for the address, and for the page that asks.
            Manifest const& manifest = listener.loaded->manifest;
            if (!manifest.has_host_access(address))
                continue;
            if (initiator && judged_scheme(initiator->scheme) && !manifest.has_host_access(*initiator))
                continue;
            if (pass.private_tab) {
                std::optional<Installed> const entry = m_store.find(listener.extension);
                if (!entry || !entry->works_in(true))
                    continue;
            }
            Told one { listener, 0 };
            if (listener.blocking) {
                // (Asked for its answer either way; waited for unless it
                // has stopped answering.)
                one.reply = bus.new_id();
                if (m_unanswering.contains(listener.context)) {
                    one.unwaited = true;
                } else {
                    m_waits[one.reply] = Wait { listener.context, listener.loaded->entry.name, false, {} };
                    ++m_waiting;
                }
            }
            told.push_back(std::move(one));
        }
    }
    if (told.empty())
        return {};
    char stamp[40];
    std::snprintf(stamp, sizeof stamp, "%.3f", now_ms());
    std::string details = "{\"requestId\":\"" + std::to_string(pass.id) + "\",\"url\":" + json_quoted(url.serialize(true)) + ",\"method\":"
        + json_quoted(pass.method) + ",\"frameId\":" + std::to_string(pass.frame) + ",\"parentFrameId\":" + std::to_string(pass.parent_frame)
        + ",\"tabId\":" + std::to_string(pass.tab) + ",\"type\":" + json_quoted(request_type_name(pass.type)) + ",\"timeStamp\":" + stamp
        + ",\"incognito\":" + (pass.private_tab ? "true" : "false") + ",\"thirdParty\":" + (pass.third_party ? "true" : "false");
    if (!pass.initiator.empty())
        details += ",\"initiator\":" + json_quoted(pass.origin) + ",\"originUrl\":" + json_quoted(pass.initiator);
    if (!pass.document.empty())
        details += ",\"documentUrl\":" + json_quoted(pass.document);
    details += more;
    for (Told const& one : told) {
        std::string event_json = "{\"type\":\"webRequest\",\"event\":" + json_quoted(event) + ",\"listener\":" + std::to_string(one.listener.number)
            + ",\"details\":" + details;
        if (request_headers && one.listener.request_headers)
            event_json += ",\"requestHeaders\":" + headers_json(*request_headers);
        if (response_headers && one.listener.response_headers)
            event_json += ",\"responseHeaders\":" + headers_json(*response_headers);
        event_json += "}";
        if (one.reply != 0)
            event_json += ",\"reply\":" + std::to_string(one.reply);
        bus.post(one.listener.context, event_json + "}");
    }
    std::vector<Answered> answers;
    if (std::none_of(told.begin(), told.end(), [](Told const& one) { return one.reply != 0 && !one.unwaited; }))
        return answers;
    // The answers are waited for: by letting the listeners run, where they
    // run on this thread, and otherwise until they come, their part of the
    // extension goes, or a few seconds have passed.
    std::unique_lock lock(m_mutex);
    auto const all_in = [&] {
        return std::all_of(told.begin(), told.end(), [&](Told const& one) { return one.reply == 0 || one.unwaited || m_waits[one.reply].done; });
    };
    bool const pumps = m_pump && std::this_thread::get_id() == m_pump_thread;
    auto const until = std::chrono::steady_clock::now() + m_patience;
    int turns = 0;
    while (!all_in()) {
        if (pumps) {
            std::function<bool()> const pump = m_pump;
            lock.unlock();
            bool const ran = pump();
            lock.lock();
            if (!ran || ++turns >= 64)
                break;
            continue;
        }
        m_answered.wait_for(lock, std::chrono::milliseconds(50), all_in);
        for (Told const& one : told) {
            if (one.reply != 0 && !one.unwaited && !m_waits[one.reply].done && !bus.context(one.listener.context).has_value())
                m_waits[one.reply].done = true;
        }
        if (std::chrono::steady_clock::now() >= until)
            break;
    }
    for (Told const& one : told) {
        if (one.reply == 0 || one.unwaited)
            continue;
        // One that let the wait run out is not waited for again until it
        // answers.
        if (!m_waits[one.reply].done && !pumps)
            m_unanswering.insert(one.listener.context);
        Wait const wait = std::move(m_waits[one.reply]);
        m_waits.erase(one.reply);
        --m_waiting;
        if (std::optional<JsonValue> response = wait.response.empty() ? std::nullopt : JsonValue::parse(wait.response))
            answers.push_back({ wait.extension, std::move(*response) });
    }
    return answers;
}

std::optional<std::string> Requests::before_send(RequestPass& pass, net::Url const& url, std::vector<net::Header>& headers)
{
    apply_header_changes(headers, pass.request_headers, false);
    if (!pass.heard || m_listener_count.load() == 0)
        return std::nullopt;
    std::vector<net::Header> const shown = headers;
    for (Answered const& answer : tell("onBeforeSendHeaders", pass, url, {}, &shown, nullptr)) {
        if (truthy(answer.response, "cancel"))
            return "blocked by an extension: " + answer.extension;
        if (std::optional<std::vector<net::Header>> const changed = headers_of(answer.response, "requestHeaders"))
            carry_changes(headers, shown, *changed);
    }
    tell("onSendHeaders", pass, url, {}, &headers, nullptr);
    return std::nullopt;
}

std::optional<Requests::SignIn> Requests::auth_required(net::Url const& url, std::string_view scheme, std::string_view realm,
    std::string_view host, std::uint16_t port)
{
    if (m_listener_count.load() == 0)
        return std::nullopt;
    // (The request that met the proxy is not known down where the proxy is
    // spoken to: the listeners are told of one of its own number, for no tab.)
    RequestPass pass;
    pass.id = m_next_request.fetch_add(1);
    pass.url = url.serialize(true);
    pass.method = "GET";
    pass.heard = true;
    std::string const more = ",\"scheme\":" + json_quoted(scheme) + ",\"realm\":" + json_quoted(realm) + ",\"challenger\":{\"host\":"
        + json_quoted(host) + ",\"port\":" + std::to_string(port) + "},\"isProxy\":true,\"statusCode\":407"
        + ",\"statusLine\":\"HTTP/1.1 407 Proxy Authentication Required\"";
    for (Answered const& answer : tell("onAuthRequired", pass, url, more, nullptr, nullptr)) {
        if (truthy(answer.response, "cancel"))
            return std::nullopt;
        JsonValue const* const given = answer.response.get("authCredentials");
        JsonValue const* const username = given && given->is_object() ? given->get("username") : nullptr;
        JsonValue const* const password = given && given->is_object() ? given->get("password") : nullptr;
        if (username && username->is_string() && password && password->is_string())
            return SignIn { username->as_string(), password->as_string() };
    }
    return std::nullopt;
}

std::optional<std::string> Requests::headers_received(RequestPass& pass, net::Url const& url, int status, std::vector<net::Header>& headers)
{
    apply_header_changes(headers, pass.response_headers, true);
    if (!pass.heard || m_listener_count.load() == 0)
        return std::nullopt;
    pass.status = status;
    pass.status_line = "HTTP/1.1 " + std::to_string(status);
    std::string const more = ",\"statusCode\":" + std::to_string(status) + ",\"statusLine\":" + json_quoted(pass.status_line) + ",\"fromCache\":false";
    std::vector<net::Header> const shown = headers;
    for (Answered const& answer : tell("onHeadersReceived", pass, url, more, nullptr, &shown)) {
        if (truthy(answer.response, "cancel"))
            return "blocked by an extension: " + answer.extension;
        if (std::optional<std::vector<net::Header>> const changed = headers_of(answer.response, "responseHeaders"))
            carry_changes(headers, shown, *changed);
    }
    std::string const* const location = status >= 300 && status < 400 ? net::find_header(headers, "location") : nullptr;
    if (std::optional<net::Url> const next = location ? net::parse_url(*location, &url) : std::nullopt)
        tell("onBeforeRedirect", pass, url, more + ",\"redirectUrl\":" + json_quoted(next->serialize()), nullptr, &headers);
    else
        tell("onResponseStarted", pass, url, more, nullptr, &headers);
    return std::nullopt;
}

void Requests::finished(RequestPass& pass, net::Url const& url, int status, bool from_cache, std::string_view error)
{
    if (!pass.heard || m_listener_count.load() == 0)
        return;
    if (status != 0) {
        std::string const line = pass.status_line.empty() ? "HTTP/1.1 " + std::to_string(status) : pass.status_line;
        tell("onCompleted", pass, url,
            ",\"statusCode\":" + std::to_string(status) + ",\"statusLine\":" + json_quoted(line) + ",\"fromCache\":" + (from_cache ? "true" : "false"),
            nullptr, nullptr);
    } else {
        tell("onErrorOccurred", pass, url, ",\"fromCache\":false,\"error\":" + json_quoted(error.empty() ? std::string_view("net::ERR_FAILED") : error), nullptr,
            nullptr);
    }
}

std::optional<std::uint64_t> Requests::badge_count(std::string_view extension, std::int64_t tab)
{
    std::lock_guard lock(m_mutex);
    Extension const* const found = find(extension);
    if (!found || !found->badge)
        return std::nullopt;
    auto const count = found->acted.find(tab);
    return count == found->acted.end() ? 0 : count->second;
}

Requests::Counts Requests::counts(std::string_view id)
{
    std::lock_guard lock(m_mutex);
    sync();
    Counts counts;
    if (Extension const* const extension = find(id)) {
        for (StaticRules const& ruleset : extension->statics) {
            if (ruleset.enabled)
                counts.static_rules += ruleset.rules.size();
        }
        counts.dynamic_rules = extension->dynamic.size();
        counts.session_rules = extension->session.size();
        counts.problems = extension->problems;
    }
    return counts;
}

// Rules taken out and rules put in, as one change: nothing changes when a
// rule that is to go in is wrong, or would share its number.
ApiAnswer Requests::update_rules(Extension& extension, RuleSet& rules, bool dynamic, JsonValue const& args)
{
    JsonValue const* const options = args.get("options");
    if (!options || !options->is_object())
        return failed("The rules to change were not given.");
    std::vector<std::uint32_t> const removed = ids_of(*options, "removeRuleIds");
    std::vector<NetRule> added;
    if (JsonValue const* const list = options->get("addRules"); list && list->is_array()) {
        for (JsonValue const& entry : list->as_array()) {
            std::string problem;
            std::optional<NetRule> rule = parse_net_rule(entry, true, &problem);
            if (!rule)
                return failed("The rule could not be added: " + problem + ".");
            if (!dynamic ? false : (!rule->tabs.empty() || !rule->excluded_tabs.empty()))
                return failed("Rule " + std::to_string(rule->id) + ": only a session's rules can name tabs.");
            bool const stays = rules.find(rule->id) && std::find(removed.begin(), removed.end(), rule->id) == removed.end();
            bool const twice = std::any_of(added.begin(), added.end(), [&](NetRule const& other) { return other.id == rule->id; });
            if (stays || twice)
                return failed("Rule with id " + std::to_string(rule->id) + " does not have a unique ID.");
            added.push_back(std::move(*rule));
        }
    }
    std::size_t staying = rules.size();
    for (std::uint32_t const id : removed)
        staying -= rules.find(id) ? 1 : 0;
    if (staying + added.size() > (dynamic ? dynamic_rule_limit : session_rule_limit))
        return failed(dynamic ? "Dynamic rule count exceeded." : "Session rule count exceeded.");
    for (std::uint32_t const id : removed)
        rules.remove(id);
    for (NetRule& rule : added)
        rules.add(std::move(rule));
    count_frame_rules(extension);
    if (dynamic)
        write(extension);
    return {};
}

ApiAnswer Requests::rules_call(Context const& caller, std::string_view method, JsonValue const& args)
{
    std::lock_guard lock(m_mutex);
    sync();
    Extension* const extension = find(caller.extension);
    if (!extension)
        return failed("The extension's manifest does not ask for declarativeNetRequest.");
    ApiAnswer answer;
    auto const rules_json = [&](RuleSet const& rules) {
        // All of them, or the ones whose numbers are asked for.
        JsonValue const* const filter = args.get("filter");
        std::optional<std::vector<std::uint32_t>> wanted;
        if (filter && filter->get("ruleIds"))
            wanted = ids_of(*filter, "ruleIds");
        std::string out = "[";
        for (NetRule const* const rule : rules.all()) {
            if (wanted && std::find(wanted->begin(), wanted->end(), rule->id) == wanted->end())
                continue;
            out += (out.size() > 1 ? "," : "") + rule->source;
        }
        return out + "]";
    };
    if (method == "getDynamicRules") {
        answer.json = rules_json(extension->dynamic);
    } else if (method == "getSessionRules") {
        answer.json = rules_json(extension->session);
    } else if (method == "updateDynamicRules") {
        return update_rules(*extension, extension->dynamic, true, args);
    } else if (method == "updateSessionRules") {
        return update_rules(*extension, extension->session, false, args);
    } else if (method == "getEnabledRulesets") {
        answer.json = "[";
        for (StaticRules const& ruleset : extension->statics) {
            if (ruleset.enabled)
                answer.json += (answer.json.size() > 1 ? "," : "") + json_quoted(ruleset.id);
        }
        answer.json += "]";
    } else if (method == "updateEnabledRulesets") {
        JsonValue const* const options = args.get("options");
        if (!options || !options->is_object())
            return failed("The rulesets to change were not given.");
        std::vector<std::string> const off = names_of(*options, "disableRulesetIds");
        std::vector<std::string> const on = names_of(*options, "enableRulesetIds");
        for (std::string const& id : off) {
            if (std::none_of(extension->statics.begin(), extension->statics.end(), [&](StaticRules const& one) { return one.id == id; }))
                return failed("Invalid ruleset id: " + id + ".");
        }
        for (std::string const& id : on) {
            if (std::none_of(extension->statics.begin(), extension->statics.end(), [&](StaticRules const& one) { return one.id == id; }))
                return failed("Invalid ruleset id: " + id + ".");
        }
        for (StaticRules& ruleset : extension->statics) {
            if (std::find(on.begin(), on.end(), ruleset.id) != on.end()) {
                ruleset.enabled = true;
                read_static(*extension, ruleset);
            } else if (std::find(off.begin(), off.end(), ruleset.id) != off.end()) {
                ruleset.enabled = false;
            }
        }
        count_frame_rules(*extension);
        write(*extension);
    } else if (method == "updateStaticRules" || method == "getDisabledRuleIds") {
        JsonValue const* const options = args.get("options");
        JsonValue const* const named = options ? options->get("rulesetId") : nullptr;
        auto const ruleset = std::find_if(extension->statics.begin(), extension->statics.end(),
            [&](StaticRules const& one) { return named && named->is_string() && one.id == named->as_string(); });
        if (ruleset == extension->statics.end())
            return failed("Invalid ruleset id: " + (named && named->is_string() ? named->as_string() : std::string()) + ".");
        if (method == "getDisabledRuleIds") {
            answer.json = "[";
            for (std::uint32_t const id : ruleset->disabled)
                answer.json += (answer.json.size() > 1 ? "," : "") + std::to_string(id);
            answer.json += "]";
        } else {
            for (std::uint32_t const id : ids_of(*options, "disableRuleIds"))
                ruleset->disabled.insert(id);
            for (std::uint32_t const id : ids_of(*options, "enableRuleIds"))
                ruleset->disabled.erase(id);
            write(*extension);
        }
    } else if (method == "getAvailableStaticRuleCount") {
        std::size_t used = 0;
        for (StaticRules const& ruleset : extension->statics)
            used += ruleset.enabled ? ruleset.rules.size() : 0;
        answer.json = std::to_string(used >= static_rule_limit ? 0 : static_rule_limit - used);
    } else if (method == "isRegexSupported") {
        JsonValue const* const options = args.get("options");
        JsonValue const* const regex = options ? options->get("regex") : nullptr;
        JsonValue const* const sensitive = options ? options->get("isCaseSensitive") : nullptr;
        std::string reason;
        bool const supported = regex && regex->is_string()
            && regex_supported(regex->as_string(), sensitive && sensitive->is_bool() ? sensitive->as_bool() : false, &reason);
        answer.json = supported ? "{\"isSupported\":true}" : "{\"isSupported\":false,\"reason\":\"syntaxError\"}";
    } else if (method == "setExtensionActionOptions") {
        JsonValue const* const options = args.get("options");
        if (JsonValue const* const shown = options ? options->get("displayActionCountAsBadgeText") : nullptr; shown && shown->is_bool()) {
            extension->badge = shown->as_bool();
            ++m_badge_changes;
        }
        if (JsonValue const* const update = options ? options->get("tabUpdate") : nullptr; update && update->is_object()) {
            JsonValue const* const tab = update->get("tabId");
            JsonValue const* const by = update->get("increment");
            if (tab && tab->is_number() && by && by->is_number()) {
                std::uint64_t& count = extension->acted[static_cast<std::int64_t>(tab->as_number())];
                double const next = static_cast<double>(count) + by->as_number();
                count = next <= 0 ? 0 : static_cast<std::uint64_t>(next);
                ++m_badge_changes;
            }
        }
    } else if (method == "getMatchedRules") {
        if (!extension->feedback)
            return failed("The extension must have the declarativeNetRequestFeedback permission, or activeTab, to ask which rules matched.");
        JsonValue const* const filter = args.get("filter");
        JsonValue const* const tab = filter ? filter->get("tabId") : nullptr;
        JsonValue const* const since = filter ? filter->get("minTimeStamp") : nullptr;
        answer.json = "{\"rulesMatchedInfo\":[";
        bool first = true;
        for (Matched const& one : extension->matched) {
            if (tab && tab->is_number() && one.tab != static_cast<std::int64_t>(tab->as_number()))
                continue;
            if (since && since->is_number() && one.at < since->as_number())
                continue;
            char stamp[40];
            std::snprintf(stamp, sizeof stamp, "%.0f", one.at);
            answer.json += std::string(first ? "" : ",") + "{\"rule\":{\"ruleId\":" + std::to_string(one.rule) + ",\"rulesetId\":"
                + json_quoted(one.ruleset) + "},\"tabId\":" + std::to_string(one.tab) + ",\"timeStamp\":" + stamp + "}";
            first = false;
        }
        answer.json += "]}";
    } else if (method == "testMatchOutcome") {
        // What its rules would do with a request it describes: the rule
        // that would decide, and the ones that would change its headers.
        JsonValue const* const asked = args.get("request");
        JsonValue const* const address = asked ? asked->get("url") : nullptr;
        std::optional<net::Url> const url = address && address->is_string() ? net::parse_url(address->as_string()) : std::nullopt;
        JsonValue const* const kind = asked ? asked->get("type") : nullptr;
        std::optional<RequestType> const type = kind && kind->is_string() ? request_type_named(kind->as_string()) : std::nullopt;
        if (!url || !type)
            return failed("The request to try needs a url and a type.");
        JsonValue const* const from = asked->get("initiator");
        std::optional<net::Url> const initiator = from && from->is_string() ? net::parse_url(from->as_string()) : std::nullopt;
        JsonValue const* const how = asked->get("method");
        JsonValue const* const tab = asked->get("tabId");
        RequestInfo info;
        info.url = &*url;
        info.initiator = initiator ? &*initiator : nullptr;
        info.top = info.initiator;
        info.type = *type;
        std::string const method_name = how && how->is_string() ? how->as_string() : std::string("get");
        info.method = method_name;
        info.tab = tab && tab->is_number() ? static_cast<std::int64_t>(tab->as_number()) : -1;
        answer.json = "{\"matchedRules\":[";
        if (judged_scheme(url->scheme)) {
            Decision const decision = decide(*extension, make_net_request(*url, info.initiator, *type, method_name, info.tab), info);
            bool first = true;
            auto const say = [&](NetRule const& rule, std::string const& ruleset) {
                answer.json += std::string(first ? "" : ",") + "{\"ruleId\":" + std::to_string(rule.id) + ",\"rulesetId\":" + json_quoted(ruleset) + "}";
                first = false;
            };
            if (decision.rule)
                say(*decision.rule, decision.ruleset);
            for (auto const& [rule, ruleset] : decision.header_rules)
                say(*rule, ruleset);
        }
        answer.json += "]}";
    } else {
        return failed("declarativeNetRequest." + std::string(method) + " is not supported yet.");
    }
    return answer;
}

}
