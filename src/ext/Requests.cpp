#include "ext/Requests.h"

#include "ext/Api.h"
#include "ext/Resources.h"
#include "ext/Store.h"

#include "core/Base64.h"
#include "net/RequestOwner.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <span>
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
        listener.rank = rank_of(listener.extension);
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
    // (Of a page or a frame on its way, who sent it there is no matter.)
    return !info.initiator || info.opaque || info.type == RequestType::MainFrame || info.type == RequestType::SubFrame
        || !judged_scheme(info.initiator->scheme) || manifest.has_host_access(*info.initiator);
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
    // A filter is of one response: led on, the request is another's.
    if (info.request != 0)
        end_filters(info.request, "Channel redirected");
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
    bool const judged = judged_scheme(info.url->scheme);
    if (!judged && !is_extension_scheme(info.url->scheme))
        return verdict;
    // What another extension's page asks for is not an extension's to
    // judge, but where such a page sends a tab is.
    std::string const own_page = info.initiator && is_extension_scheme(info.initiator->scheme) && info.type != RequestType::MainFrame
        ? info.initiator->serialize_origin()
        : std::string();
    NetRequest const request = make_net_request(*info.url, info.initiator, info.type, info.method, info.tab);
    {
        std::lock_guard lock(m_mutex);
        sync();
        struct Chosen {
            Extension* extension;
            Decision decision;
        };
        std::vector<Chosen> chosen;
        if (judged) {
            for (Extension& extension : m_extensions) {
                if (info.private_tab && !extension.works_private)
                    continue;
                if (!own_page.empty() && extension.loaded->entry.base_address() != own_page + "/")
                    continue;
                Decision decision = decide(extension, request, info);
                if (decision.rule || !decision.header_rules.empty())
                    chosen.push_back({ &extension, std::move(decision) });
            }
        }
        // A refusal by any extension stands; then the first that sends the
        // request elsewhere.
        for (Chosen& one : chosen) {
            if (one.decision.rule && one.decision.rule->action == RuleAction::Block) {
                note(*one.extension, *one.decision.rule, one.decision.ruleset, info.tab, true);
                verdict.kind = RequestVerdict::Kind::Block;
                verdict.by = one.extension->loaded->entry.name;
                break;
            }
        }
        for (Chosen& one : chosen) {
            if (verdict.kind != RequestVerdict::Kind::Go)
                break;
            if (!one.decision.rule || (one.decision.rule->action != RuleAction::Redirect && one.decision.rule->action != RuleAction::UpgradeScheme))
                continue;
            std::optional<net::Url> to = destination(*one.extension, *one.decision.rule, request, *info.url);
            if (!to || to->serialize() == info.url->serialize())
                continue;
            note(*one.extension, *one.decision.rule, one.decision.ruleset, info.tab, true);
            verdict.kind = RequestVerdict::Kind::Redirect;
            verdict.by = one.extension->loaded->entry.name;
            verdict.redirect = std::move(to);
        }
        for (Chosen& one : chosen) {
            if (verdict.kind != RequestVerdict::Kind::Go)
                break;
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
    // The listeners are told of every request, one the rules have decided
    // among them: only the answers to that are not waited for.
    std::vector<Answered> const answers = tell("onBeforeRequest", *verdict.pass, *info.url, {}, verdict.kind == RequestVerdict::Kind::Go);
    if (verdict.kind == RequestVerdict::Kind::Go) {
        auto const refused = std::find_if(answers.begin(), answers.end(), [](Answered const& one) { return truthy(one.response, "cancel"); });
        if (refused != answers.end()) {
            verdict.kind = RequestVerdict::Kind::Block;
            verdict.by = refused->extension;
        } else if (std::optional<SentTo> to = sent_to(answers, *verdict.pass, *info.url)) {
            verdict.kind = RequestVerdict::Kind::Redirect;
            verdict.by = std::move(to->by);
            verdict.redirect = std::move(to->url);
        }
    }
    if (verdict.kind == RequestVerdict::Kind::Block) {
        verdict.pass->refused = true;
        finished(*verdict.pass, *info.url, 0, false, "blocked by an extension");
        verdict.pass.reset();
    } else if (verdict.kind == RequestVerdict::Kind::Redirect) {
        More more;
        more.both = ",\"statusCode\":307,\"statusLine\":\"HTTP/1.1 307 Internal Redirect\",\"fromCache\":false,\"redirectUrl\":"
            + json_quoted(verdict.redirect->serialize());
        tell("onBeforeRedirect", *verdict.pass, *info.url, more);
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

// Whether the bytes are text (UTF-8), as what JSON carries has to be.
bool is_text(std::string_view bytes)
{
    for (std::size_t i = 0; i < bytes.size();) {
        auto const lead = static_cast<unsigned char>(bytes[i]);
        std::size_t const more = lead < 0x80 ? 0 : lead >= 0xC2 && lead < 0xE0 ? 1 : lead >= 0xE0 && lead < 0xF0 ? 2 : lead >= 0xF0 && lead < 0xF5 ? 3 : 4;
        if (more == 4 || i + more >= bytes.size() + (more == 0 ? 1 : 0))
            return false;
        for (std::size_t k = 1; k <= more; ++k) {
            auto const next = static_cast<unsigned char>(bytes[i + k]);
            unsigned char const least = k > 1 ? 0x80 : lead == 0xE0 ? 0xA0 : lead == 0xF0 ? 0x90 : 0x80;
            unsigned char const most = k > 1 ? 0xBF : lead == 0xED ? 0x9F : lead == 0xF4 ? 0x8F : 0xBF;
            if (next < least || next > most)
                return false;
        }
        i += more + 1;
    }
    return true;
}

// The headers Chrome keeps from an extension that did not ask for them by
// name ("extraHeaders"), and does not let it change.
bool kept_back(std::string_view lower_name, bool response)
{
    if (response)
        return lower_name == "set-cookie";
    return lower_name == "accept-encoding" || lower_name == "accept-language" || lower_name == "cookie" || lower_name == "origin"
        || lower_name == "referer";
}

std::vector<net::Header> without_kept_back(std::vector<net::Header> headers, bool response)
{
    std::erase_if(headers, [&](net::Header const& header) { return kept_back(lowercase(header.name), response); });
    return headers;
}

std::string headers_json(std::vector<net::Header> const& headers)
{
    std::string out = "[";
    for (net::Header const& header : headers) {
        out += std::string(out.size() > 1 ? "," : "") + "{\"name\":" + json_quoted(header.name);
        if (is_text(header.value)) {
            out += ",\"value\":" + json_quoted(header.value) + "}";
            continue;
        }
        out += ",\"binaryValue\":[";
        for (char const byte : header.value)
            out += (out.back() == '[' ? "" : ",") + std::to_string(static_cast<unsigned char>(byte));
        out += "]}";
    }
    return out + "]";
}

bool is_header_name(std::string_view name)
{
    return !name.empty() && std::all_of(name.begin(), name.end(), [](char const c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
            || std::string_view("!#$%&'*+-.^_`|~").find(c) != std::string_view::npos;
    });
}

// The headers a listener answered with, in place of the ones it was shown;
// nothing when one of them could not be sent, for then none is heeded.
std::optional<std::vector<net::Header>> headers_of(JsonValue const& response, std::string_view key)
{
    JsonValue const* const list = response.get(key);
    if (!list || !list->is_array())
        return std::nullopt;
    std::vector<net::Header> out;
    for (JsonValue const& entry : list->as_array()) {
        JsonValue const* const name = entry.get("name");
        JsonValue const* const value = entry.get("value");
        JsonValue const* const bytes = entry.get("binaryValue");
        if (!name || !name->is_string() || !is_header_name(name->as_string()))
            return std::nullopt;
        net::Header header { name->as_string(), {} };
        if (value && value->is_string()) {
            header.value = value->as_string();
        } else if (bytes && bytes->is_array()) {
            for (JsonValue const& byte : bytes->as_array()) {
                if (!byte.is_number() || byte.as_number() < 0 || byte.as_number() > 255)
                    return std::nullopt;
                header.value.push_back(static_cast<char>(static_cast<unsigned char>(byte.as_number())));
            }
        } else {
            return std::nullopt;
        }
        if (header.value.find_first_of(std::string_view("\0\r\n", 3)) != std::string::npos)
            return std::nullopt;
        out.push_back(std::move(header));
    }
    return out;
}

// The names of the headers the rules change.
std::set<std::string> names_in(std::vector<HeaderChange> const& changes)
{
    std::set<std::string> out;
    for (HeaderChange const& change : changes)
        out.insert(change.header);
    return out;
}

// What was sent with a request, as the listeners are told of it: a form's
// fields by name, or the bytes (in base64, which the extension's side makes
// bytes of again).
std::string body_json(std::vector<std::uint8_t> const& body, std::string const& content_type)
{
    std::string const text(body.begin(), body.end());
    std::vector<std::pair<std::string, std::vector<std::string>>> fields;
    auto const add = [&](std::string const& name, std::string value) {
        auto const known = std::find_if(fields.begin(), fields.end(), [&](auto const& one) { return one.first == name; });
        if (known != fields.end())
            known->second.push_back(std::move(value));
        else
            fields.push_back({ name, { std::move(value) } });
    };
    std::string const type = lowercase(content_type);
    bool form = false;
    if (type.starts_with("application/x-www-form-urlencoded")) {
        auto const decoded = [](std::string_view part) {
            auto const digit = [](char const c) {
                return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            };
            std::string out;
            for (std::size_t i = 0; i < part.size(); ++i) {
                if (part[i] == '%' && i + 2 < part.size() && digit(part[i + 1]) >= 0 && digit(part[i + 2]) >= 0) {
                    out.push_back(static_cast<char>(digit(part[i + 1]) * 16 + digit(part[i + 2])));
                    i += 2;
                } else {
                    out.push_back(part[i] == '+' ? ' ' : part[i]);
                }
            }
            return out;
        };
        form = true;
        for (std::size_t at = 0; at < text.size();) {
            std::size_t const end = std::min(text.find('&', at), text.size());
            std::string_view const part = std::string_view(text).substr(at, end - at);
            std::size_t const equals = part.find('=');
            if (!part.empty())
                add(decoded(part.substr(0, equals)), equals == std::string_view::npos ? std::string() : decoded(part.substr(equals + 1)));
            at = end + 1;
        }
    } else if (std::size_t const named = type.find("boundary="); type.starts_with("multipart/form-data") && named != std::string::npos) {
        std::string boundary = content_type.substr(named + 9);
        if (boundary.starts_with('"'))
            boundary = boundary.substr(1, boundary.find('"', 1) - 1);
        else
            boundary = boundary.substr(0, boundary.find_first_of("; "));
        std::string const mark = "--" + boundary;
        std::size_t at = text.starts_with(mark) ? 0 : std::string::npos;
        while (at != std::string::npos) {
            std::size_t const head = at + mark.size() + 2;
            if (text.compare(at + mark.size(), 2, "--") == 0) {
                form = true; // read to its end
                break;
            }
            std::size_t const blank = text.find("\r\n\r\n", head - 2);
            std::size_t const end = blank == std::string::npos ? blank : text.find("\r\n" + mark, blank + 2);
            if (end == std::string::npos)
                break;
            std::string const lines = text.substr(head, blank - head);
            auto const parameter = [&](std::string const& key) -> std::optional<std::string> {
                std::size_t const from = lines.find(key);
                std::size_t const until = from == std::string::npos ? from : lines.find('"', from + key.size());
                return until == std::string::npos ? std::nullopt : std::optional(lines.substr(from + key.size(), until - from - key.size()));
            };
            std::optional<std::string> name = parameter("; name=\"");
            std::optional<std::string> const file = parameter("; filename=\"");
            if (!name)
                break;
            std::size_t const from = blank + 4;
            // (A name is sent with its quotes and line ends escaped.)
            for (auto const& [sent, meant] : { std::pair { "%22", "\"" }, std::pair { "%0D", "\r" }, std::pair { "%0A", "\n" } }) {
                for (std::size_t found = name->find(sent); found != std::string::npos; found = name->find(sent, found + 1))
                    name->replace(found, 3, meant);
            }
            add(*name, file ? *file : end > from ? text.substr(from, end - from) : std::string());
            at = end + 2;
        }
    }
    bool const all_text = std::all_of(fields.begin(), fields.end(), [](auto const& field) {
        return is_text(field.first) && std::all_of(field.second.begin(), field.second.end(), [](std::string const& value) { return is_text(value); });
    });
    if (!form || !all_text)
        return "{\"raw\":[{\"bytes\":\"" + base64_encode(body) + "\"}]}";
    std::string out = "{\"formData\":{";
    for (auto const& [name, values] : fields) {
        out += (out.back() == '{' ? "" : ",") + json_quoted(name) + ":[";
        for (std::string const& value : values)
            out += (out.back() == '[' ? "" : ",") + json_quoted(value);
        out += "]";
    }
    return out + "}}";
}

// How a request that failed is put in the words each browser has for it.
std::string request_error(std::string_view error, bool chrome)
{
    struct Named {
        std::string_view part; // of our own words
        std::string_view chrome;
        std::string_view firefox;
    };
    static constexpr Named names[] = {
        { "blocked", "net::ERR_BLOCKED_BY_CLIENT", "NS_ERROR_ABORT" },
        { "aborted", "net::ERR_ABORTED", "NS_BINDING_ABORTED" },
        { "no such file", "net::ERR_FILE_NOT_FOUND", "NS_ERROR_FILE_NOT_FOUND" },
        { "too many redirects", "net::ERR_TOO_MANY_REDIRECTS", "NS_ERROR_REDIRECT_LOOP" },
        { "through the proxy", "net::ERR_TUNNEL_CONNECTION_FAILED", "NS_ERROR_PROXY_CONNECTION_REFUSED" },
        { "the proxy at", "net::ERR_PROXY_CONNECTION_FAILED", "NS_ERROR_PROXY_CONNECTION_REFUSED" },
        { "could not connect", "net::ERR_CONNECTION_REFUSED", "NS_ERROR_CONNECTION_REFUSED" },
        { "resolve", "net::ERR_NAME_NOT_RESOLVED", "NS_ERROR_UNKNOWN_HOST" },
        { "certificate", "net::ERR_CERT_AUTHORITY_INVALID", "SEC_ERROR_UNKNOWN_ISSUER" },
        { "malformed", "net::ERR_EMPTY_RESPONSE", "NS_ERROR_NET_RESET" },
        { "timed out", "net::ERR_CONNECTION_TIMED_OUT", "NS_ERROR_NET_TIMEOUT" },
    };
    for (Named const& one : names) {
        if (error.find(one.part) != std::string_view::npos)
            return std::string(chrome ? one.chrome : one.firefox);
    }
    return chrome ? "net::ERR_FAILED" : "NS_ERROR_FAILURE";
}

}

bool Requests::Listener::chrome() const
{
    return loaded->entry.flavor == Flavor::Chrome;
}

void Requests::set_patience(std::chrono::milliseconds patience)
{
    std::lock_guard lock(m_mutex);
    m_patience = patience;
    m_sign_in_patience = patience;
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
    if (method == "filter")
        return filter_call(caller, args);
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
    // (A call is answered on the thread of the part that makes it.)
    listener.thread = std::this_thread::get_id();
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
            else // one there are no requests of here: not every type, for all that
                listener.types = static_cast<std::uint16_t>(listener.types | 0x8000);
        }
        if (JsonValue const* const tab = filter->get("tabId"); tab && tab->is_number())
            listener.tab = static_cast<std::int64_t>(tab->as_number());
        if (JsonValue const* const window = filter->get("windowId"); window && window->is_number())
            listener.window = static_cast<std::int64_t>(window->as_number());
        if (JsonValue const* const only = filter->get("incognito"); only && only->is_bool())
            listener.private_tabs = only->as_bool();
    }
    for (std::string const& extra : names_of(args, "extra")) {
        if (extra == "blocking" || extra == "asyncBlocking")
            listener.blocking = true;
        else if (extra == "requestHeaders")
            listener.request_headers = true;
        else if (extra == "responseHeaders")
            listener.response_headers = true;
        else if (extra == "requestBody")
            listener.body = true;
        else if (extra == "extraHeaders")
            listener.extra_headers = true;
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
    listener.rank = rank_of(listener.extension);
    std::lock_guard lock(m_mutex);
    std::erase_if(m_listeners, [&](Listener const& one) { return one.context == listener.context && one.event == listener.event && one.number == listener.number; });
    m_listeners.push_back(std::move(listener));
    m_listener_count.store(m_listeners.size());
    return {};
}

ApiAnswer Requests::worker_call(Context const& caller, std::string_view method, JsonValue const& args)
{
    if (caller.kind != ContextKind::Background)
        return failed("Only a service worker listens for requests.");
    if (method == "answer")
        return listeners_call(caller, method, args);
    if (method != "listen")
        return failed("worker." + std::string(method) + " is not supported.");
    std::lock_guard lock(m_mutex);
    m_workers[caller.extension] = { caller.id, std::this_thread::get_id() };
    m_worker_count.store(m_workers.size());
    return {};
}

std::optional<Requests::WorkerResponse> Requests::ask_worker(WorkerRequest const& request)
{
    if (m_worker_count.load() == 0)
        return std::nullopt;
    std::optional<Installed> const entry = m_store.find_host(request.url->host);
    if (!entry)
        return std::nullopt;
    Bus& bus = m_store.bus();
    std::uint64_t context = 0;
    std::uint64_t reply = 0;
    bool pumps = false;
    {
        std::lock_guard lock(m_mutex);
        auto const found = m_workers.find(entry->id);
        if (found == m_workers.end())
            return std::nullopt;
        context = found->second.context;
        if (!bus.context(context).has_value()) {
            m_workers.erase(found);
            m_worker_count.store(m_workers.size());
            return std::nullopt;
        }
        pumps = m_pump && std::this_thread::get_id() == m_pump_thread;
        if (m_unanswering.contains(context) || (!pumps && found->second.thread == std::this_thread::get_id()))
            return std::nullopt;
        reply = bus.new_id();
        m_waits[reply] = Wait { context, entry->name, false, {} };
        ++m_waiting;
    }
    std::string event = "{\"type\":\"fetch\",\"reply\":" + std::to_string(reply) + ",\"url\":" + json_quoted(request.url->serialize()) + ",\"method\":"
        + json_quoted(request.method) + ",\"destination\":" + json_quoted(request.destination) + ",\"headers\":[";
    if (request.headers) {
        bool first = true;
        for (net::Header const& header : *request.headers) {
            event += std::string(first ? "" : ",") + "[" + json_quoted(header.name) + "," + json_quoted(header.value) + "]";
            first = false;
        }
    }
    event += "]";
    if (request.body && !request.body->empty())
        event += ",\"body\":\"" + base64_encode(*request.body) + "\"";
    bus.post(context, event + "}");

    std::unique_lock lock(m_mutex);
    auto const until = std::chrono::steady_clock::now() + m_patience;
    std::shared_ptr<net::Stopper> const stop = net::current_request_owner().stop;
    bool given_up = false;
    int turns = 0;
    while (!m_waits[reply].done) {
        if (pumps) {
            std::function<bool()> const pump = m_pump;
            lock.unlock();
            bool const ran = pump();
            lock.lock();
            if (!ran || ++turns >= 64)
                break;
            continue;
        }
        m_answered.wait_for(lock, std::chrono::milliseconds(50), [&] { return m_waits[reply].done; });
        given_up = (stop && stop->stopped()) || !bus.context(context).has_value();
        if (given_up || std::chrono::steady_clock::now() >= until)
            break;
    }
    Wait const wait = std::move(m_waits[reply]);
    m_waits.erase(reply);
    --m_waiting;
    if (!wait.done && !pumps && !given_up)
        m_unanswering.insert(context);
    lock.unlock();
    std::optional<JsonValue> const said = wait.response.empty() ? std::nullopt : JsonValue::parse(wait.response);
    if (!said)
        return std::nullopt;
    WorkerResponse response;
    JsonValue const* const status = said->get("status");
    if (!status || !status->is_number() || status->as_number() < 200 || status->as_number() > 599) {
        response.failed = true;
        return response;
    }
    response.status = static_cast<int>(status->as_number());
    if (JsonValue const* const text = said->get("statusText"); text && text->is_string())
        response.status_text = text->as_string();
    if (JsonValue const* const headers = said->get("headers"); headers && headers->is_array()) {
        for (JsonValue const& pair : headers->as_array()) {
            if (pair.is_array() && pair.as_array().size() == 2 && pair.as_array()[0].is_string() && pair.as_array()[1].is_string())
                response.headers.push_back({ pair.as_array()[0].as_string(), pair.as_array()[1].as_string() });
        }
    }
    if (JsonValue const* const body = said->get("body"); body && body->is_string()) {
        if (std::optional<std::vector<std::uint8_t>> bytes = base64_decode(body->as_string()))
            response.body = std::move(*bytes);
    }
    return response;
}

// How many of the extensions were installed after this one.
std::size_t Requests::rank_of(std::string_view id) const
{
    std::vector<Installed> const list = m_store.list();
    auto const self = std::find_if(list.begin(), list.end(), [&](Installed const& one) { return one.id == id; });
    if (self == list.end())
        return list.size();
    std::size_t later = 0;
    for (auto one = list.begin(); one != list.end(); ++one)
        later += one->installed_at > self->installed_at || (one->installed_at == self->installed_at && one > self) ? 1 : 0;
    return later;
}

// What the listeners are told of a request, set down once. (With the lock
// held.)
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
    pass.preflight = info.preflight;
    pass.synchronous = info.synchronous;
    if (info.initiator) {
        pass.initiator = info.initiator->serialize(true);
        pass.origin = info.opaque ? std::string("null") : info.initiator->serialize_origin();
        pass.opaque = pass.origin == "null";
    }
    if (info.top)
        pass.document = info.top->serialize(true);
    if (info.type != RequestType::MainFrame) {
        pass.frame = info.frame;
        pass.parent_frame = info.frame == 0 ? -1 : std::max<std::int64_t>(0, info.parent_frame);
        pass.parent_document_id = info.parent_document;
        // (The document a frame is to have has no name yet.)
        if (info.type != RequestType::SubFrame)
            pass.document_id = info.document;
    }
    if (!pass.heard)
        return;
    if (info.body && !info.body->empty() && (pass.method == "POST" || pass.method == "PUT")
        && std::any_of(m_listeners.begin(), m_listeners.end(), [](Listener const& one) { return one.body; }))
        pass.body = body_json(*info.body, info.content_type);
    if (std::any_of(m_listeners.begin(), m_listeners.end(), [](Listener const& one) { return !one.chrome(); })) {
        pass.store = pass.private_tab ? "firefox-private" : "firefox-default";
        if (std::string const told = pass.tab >= 0 ? m_store.bus().tab_told(static_cast<std::uint64_t>(pass.tab), false) : std::string(); !told.empty()) {
            std::optional<JsonValue> const tab = JsonValue::parse(told);
            if (JsonValue const* const store = tab ? tab->get("cookieStoreId") : nullptr; store && store->is_string())
                pass.store = store->as_string();
        }
    }
}

// Whether a listener is told of a request at all: one that fits what it
// asked for, and that its extension has the sites' leave to see. (With the
// lock held.)
bool Requests::may_hear(Listener const& listener, RequestPass const& pass, net::Url const& url)
{
    if (listener.types != 0 && (listener.types & static_cast<std::uint16_t>(pass.type)) == 0)
        return false;
    if (listener.tab && *listener.tab != pass.tab)
        return false;
    if (listener.private_tabs && *listener.private_tabs != pass.private_tab)
        return false;
    net::Url const address = as_page_address(url);
    if (!listener.urls.empty()
        && std::none_of(listener.urls.begin(), listener.urls.end(), [&](MatchPattern const& pattern) { return pattern.matches(url); }))
        return false;
    if (listener.window) {
        std::string const told = pass.tab >= 0 ? m_store.bus().tab_told(static_cast<std::uint64_t>(pass.tab), listener.chrome()) : std::string();
        std::optional<JsonValue> const tab = told.empty() ? std::nullopt : JsonValue::parse(told);
        JsonValue const* const window = tab ? tab->get("windowId") : nullptr;
        if (!window || !window->is_number() || static_cast<std::int64_t>(window->as_number()) != *listener.window)
            return false;
    }
    // Its own pages and files are its own to see, and another extension's
    // never are. Of the web it sees what the reader let it: the address,
    // and the page that asks for it — not the page that leads to it.
    Installed const& self = listener.loaded->entry;
    Manifest const& manifest = listener.loaded->manifest;
    std::optional<net::Url> const initiator = pass.initiator.empty() ? std::nullopt : net::parse_url(pass.initiator);
    bool const by_itself = initiator && initiator->scheme == self.scheme() && initiator->host == self.host;
    // Chrome never asks an extension that waits to be answered about what a
    // script of its own waits for: neither would ever go on.
    if (pass.synchronous && by_itself && listener.blocking && listener.chrome())
        return false;
    if (is_extension_scheme(url.scheme)) {
        // (To Firefox "<all_urls>" is every address of the web, and no more.)
        if (url.scheme != self.scheme() || url.host != self.host || (listener.urls.empty() && !listener.chrome()))
            return false;
    } else if (!manifest.has_host_access(address)) {
        return false;
    }
    bool const leads = pass.type == RequestType::MainFrame || pass.type == RequestType::SubFrame;
    if (initiator && !by_itself && !leads) {
        if (is_extension_scheme(initiator->scheme))
            return false;
        if (!pass.opaque && judged_scheme(initiator->scheme) && !manifest.has_host_access(*initiator))
            return false;
    }
    if (pass.private_tab) {
        std::optional<Installed> const entry = m_store.find(listener.extension);
        if (!entry || !entry->works_in(true))
            return false;
    }
    return true;
}

std::vector<Requests::Answered> Requests::tell(std::string_view event, RequestPass const& pass, net::Url const& url, More const& more, bool heeded)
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
        refresh_listeners();
        bool const pumps = m_pump && std::this_thread::get_id() == m_pump_thread;
        // The question a browser asks for itself ahead of a script's request
        // is told of, in Chrome, once some listener asked to see everything
        // of such a request, whatever event that one listens for.
        bool const asked_ahead = !pass.preflight || pass.preflight_told || std::any_of(m_listeners.begin(), m_listeners.end(), [&](Listener const& one) {
            return one.chrome() && one.extra_headers && may_hear(one, pass, url);
        });
        pass.preflight_told = pass.preflight && asked_ahead;
        // (Made again to sign in, a request is one that Chrome has told of.)
        bool const told_before = pass.again
            && (event == "onBeforeRequest" || event == "onBeforeSendHeaders" || event == "onSendHeaders" || event == "onHeadersReceived");
        for (Listener const& listener : m_listeners) {
            if (listener.event != event || (listener.chrome() && (!asked_ahead || told_before)) || !may_hear(listener, pass, url))
                continue;
            Told one { listener, 0 };
            if (listener.blocking && !listener.chrome()) {
                m_filterable[pass.id].insert(listener.extension);
                m_filterable_count.store(m_filterable.size());
            }
            if (listener.blocking) {
                // (Asked for its answer either way; waited for unless it
                // has stopped answering, or could not answer before this
                // thread goes on.)
                one.reply = bus.new_id();
                if (!heeded || m_unanswering.contains(listener.context) || (!pumps && listener.thread == std::this_thread::get_id())) {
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
    std::string const common = "{\"requestId\":\"" + std::to_string(pass.id) + "\",\"url\":" + json_quoted(url.serialize(true)) + ",\"method\":"
        + json_quoted(pass.method) + ",\"frameId\":" + std::to_string(pass.frame) + ",\"parentFrameId\":" + std::to_string(pass.parent_frame)
        + ",\"tabId\":" + std::to_string(pass.tab) + ",\"type\":" + json_quoted(request_type_name(pass.type)) + ",\"timeStamp\":" + stamp
        + (pass.document_id.empty() ? std::string() : ",\"documentId\":\"" + pass.document_id + "\"")
        + (pass.parent_document_id.empty() ? std::string() : ",\"parentDocumentId\":\"" + pass.parent_document_id + "\"") + more.both;
    std::string chrome = common + more.chrome;
    if (pass.frame >= 0)
        chrome += std::string(",\"frameType\":\"") + (pass.frame == 0 ? "outermost_frame" : "sub_frame") + "\",\"documentLifecycle\":\"active\"";
    std::string firefox = common + ",\"incognito\":" + (pass.private_tab ? "true" : "false") + ",\"thirdParty\":" + (pass.third_party ? "true" : "false")
        + ",\"cookieStoreId\":" + json_quoted(pass.store);
    if (!pass.initiator.empty())
        firefox += ",\"originUrl\":" + json_quoted(pass.initiator);
    if (!pass.document.empty())
        firefox += ",\"documentUrl\":" + json_quoted(pass.type == RequestType::SubFrame || pass.initiator.empty() ? pass.document : pass.initiator);
    firefox += ",\"frameAncestors\":[";
    if (pass.frame > 0 && pass.parent_frame > 0 && pass.type == RequestType::SubFrame)
        firefox += "{\"url\":" + json_quoted(pass.initiator) + ",\"frameId\":" + std::to_string(pass.parent_frame) + "},";
    if (pass.frame > 0)
        firefox += "{\"url\":" + json_quoted(pass.document) + ",\"frameId\":0}";
    firefox += "]" + more.firefox;
    std::optional<net::Url> const initiator = pass.initiator.empty() ? std::nullopt : net::parse_url(pass.initiator);
    for (Told const& one : told) {
        std::string event_json = "{\"type\":\"webRequest\",\"event\":" + json_quoted(event) + ",\"listener\":" + std::to_string(one.listener.number)
            + ",\"details\":" + (one.listener.chrome() ? chrome : firefox);
        // Chrome says whose page asks only where the extension may know it.
        if (one.listener.chrome() && initiator) {
            Installed const& self = one.listener.loaded->entry;
            if (pass.opaque || (initiator->scheme == self.scheme() && initiator->host == self.host) || one.listener.loaded->manifest.has_host_access(*initiator))
                event_json += ",\"initiator\":" + json_quoted(pass.origin);
        }
        bool const all = one.listener.extra_headers || !one.listener.chrome();
        if (more.request_headers && one.listener.request_headers)
            event_json += ",\"requestHeaders\":" + headers_json(all ? *more.request_headers : without_kept_back(*more.request_headers, false));
        if (more.response_headers && one.listener.response_headers)
            event_json += ",\"responseHeaders\":" + headers_json(all ? *more.response_headers : without_kept_back(*more.response_headers, true));
        if (one.listener.body && event == "onBeforeRequest" && !pass.body.empty())
            event_json += ",\"requestBody\":" + pass.body;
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
    auto const until = std::chrono::steady_clock::now() + (event == "onAuthRequired" ? m_sign_in_patience : m_patience);
    std::shared_ptr<net::Stopper> const stop = net::current_request_owner().stop;
    bool given_up = false;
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
        given_up = stop && stop->stopped();
        if (given_up || std::chrono::steady_clock::now() >= until)
            break;
    }
    for (Told const& one : told) {
        if (one.reply == 0 || one.unwaited)
            continue;
        // One that let the wait run out is not waited for again until it
        // answers.
        if (!m_waits[one.reply].done && !pumps && !given_up)
            m_unanswering.insert(one.listener.context);
        Wait const wait = std::move(m_waits[one.reply]);
        m_waits.erase(one.reply);
        --m_waiting;
        if (std::optional<JsonValue> response = wait.response.empty() ? std::nullopt : JsonValue::parse(wait.response))
            answers.push_back({ one.listener.extension, wait.extension, one.listener.chrome(), one.listener.extra_headers, one.listener.rank, std::move(*response) });
    }
    std::stable_sort(answers.begin(), answers.end(), [](Answered const& a, Answered const& b) { return a.rank < b.rank; });
    return answers;
}

void Requests::passed_over(Answered const& answer, RequestPass const& pass, std::string_view action)
{
    if (!answer.chrome)
        return;
    m_store.bus().post_all(answer.id,
        "{\"type\":\"event\",\"name\":\"webRequest.onActionIgnored\",\"args\":[{\"requestId\":\"" + std::to_string(pass.id) + "\",\"action\":\""
            + std::string(action) + "\"}]}",
        [](Context const& context) { return context.kind != ContextKind::Content; });
}

std::optional<Requests::SentTo> Requests::sent_to(std::vector<Answered> const& answers, RequestPass const& pass, net::Url const& url)
{
    struct Sent {
        Answered const* answer;
        net::Url to;
    };
    std::vector<Sent> sent;
    for (Answered const& answer : answers) {
        if (JsonValue const* const where = answer.response.get("redirectUrl"); where && where->is_string()) {
            // (A socket is not sent elsewhere.)
            std::optional<net::Url> to = pass.type == RequestType::WebSocket ? std::nullopt : net::parse_url(where->as_string());
            if (to && to->scheme != "javascript" && to->serialize() != url.serialize())
                sent.push_back({ &answer, std::move(*to) });
        } else if (truthy(answer.response, "upgradeToSecure") && (url.scheme == "http" || url.scheme == "ws")) {
            net::Url to = url;
            to.scheme = url.scheme == "ws" ? "wss" : "https";
            sent.push_back({ &answer, std::move(to) });
        }
    }
    if (sent.empty())
        return std::nullopt;
    // One that stops the request short, with nothing or with what is written
    // out in the address, goes before one that leads it on.
    auto const chosen = std::find_if(sent.begin(), sent.end(), [](Sent const& one) {
        return one.to.scheme == "data" || (one.to.scheme == "about" && one.to.serialize_path() == "blank");
    });
    Sent const& taken = chosen == sent.end() ? sent.front() : *chosen;
    for (Sent const& one : sent) {
        if (one.to.serialize() != taken.to.serialize())
            passed_over(*one.answer, pass, "redirect");
    }
    return SentTo { taken.to, taken.answer->extension };
}

std::optional<std::string> Requests::before_send(RequestPass& pass, net::Url const& url, std::vector<net::Header>& headers)
{
    if (!pass.heard || m_listener_count.load() == 0) {
        apply_header_changes(headers, pass.request_headers, false);
        return std::nullopt;
    }
    if (pass.again) {
        // The same request once more: as it went out before, but for the
        // cookies the server set meanwhile.
        for (Answered const& answer : tell("onBeforeRequest", pass, url, {})) {
            if (truthy(answer.response, "cancel")) {
                pass.refused = true;
                return "blocked by an extension: " + answer.extension;
            }
        }
        auto const same = [](std::string const* one, std::string const* other) { return one ? other && *one == *other : !other; };
        std::optional<net::Header> cookies;
        if (std::string const* const now = net::find_header(headers, "cookie"))
            cookies = net::Header { "Cookie", *now };
        if (same(net::find_header(pass.first_shown, "cookie"), net::find_header(pass.first_sent, "cookie"))) {
            std::erase_if(pass.first_sent, [](net::Header const& header) { return lowercase(header.name) == "cookie"; });
            if (cookies)
                pass.first_sent.push_back(*cookies);
        }
        headers = pass.first_sent;
    }
    std::vector<net::Header> const shown = headers;
    if (!pass.again)
        pass.first_shown = shown;
    More more;
    more.request_headers = &shown;
    std::vector<Answered> const answers = tell("onBeforeSendHeaders", pass, url, more);
    for (Answered const& answer : answers) {
        if (truthy(answer.response, "cancel")) {
            pass.refused = true;
            return "blocked by an extension: " + answer.extension;
        }
    }
    // Each answer is what its listener changed of what it was shown. Of two
    // of Chrome's extensions that would have one header differently, the
    // first has its way and nothing of the other's is heeded; the rules come
    // before both. Firefox lets the last one have it.
    std::set<std::string> const ruled = names_in(pass.request_headers);
    std::set<std::string> gone;
    std::map<std::string, std::string> given;
    auto const value_in = [](std::vector<net::Header> const& of, std::string const& name) -> std::string const* {
        return net::find_header(of, name);
    };
    for (Answered const& answer : answers) {
        std::optional<std::vector<net::Header>> const wanted = headers_of(answer.response, "requestHeaders");
        if (!wanted)
            continue;
        bool const all = answer.extra_headers || !answer.chrome;
        std::map<std::string, net::Header> gives;
        for (net::Header const& header : *wanted) {
            std::string const name = lowercase(header.name);
            if (all || !kept_back(name, false))
                gives[name] = header;
        }
        std::vector<std::string> takes;
        for (net::Header const& header : shown) {
            std::string const name = lowercase(header.name);
            if (!gives.contains(name) && (all || !kept_back(name, false)))
                takes.push_back(name);
        }
        std::erase_if(gives, [&](auto const& one) {
            std::string const* const had = value_in(shown, one.first);
            return had && *had == one.second.value;
        });
        bool conflict = std::any_of(takes.begin(), takes.end(), [&](std::string const& name) { return ruled.contains(name) || given.contains(name); });
        for (auto const& [name, header] : gives)
            conflict = conflict || ruled.contains(name) || gone.contains(name) || (given.contains(name) && given[name] != header.value);
        if (conflict && answer.chrome) {
            passed_over(answer, pass, "request_headers");
            continue;
        }
        for (std::string const& name : takes) {
            std::erase_if(headers, [&](net::Header const& header) { return lowercase(header.name) == name; });
            gone.insert(name);
        }
        for (auto const& [name, header] : gives) {
            auto const there = std::find_if(headers.begin(), headers.end(), [&](net::Header const& one) { return lowercase(one.name) == name; });
            if (there != headers.end())
                there->value = header.value;
            else
                headers.push_back(header);
            given[name] = header.value;
        }
    }
    if (!pass.again)
        apply_header_changes(headers, pass.request_headers, false);
    pass.first_sent = headers;
    more.request_headers = &headers;
    tell("onSendHeaders", pass, url, more);
    return std::nullopt;
}

Requests::SignInSay Requests::auth_required(net::Url const& url, std::string_view scheme, std::string_view realm,
    std::string_view host, std::uint16_t port)
{
    SignInSay say;
    if (m_listener_count.load() == 0)
        return say;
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
    std::vector<Answered> const answers = tell("onAuthRequired", pass, url, More { more, {}, {} });
    say.called_off = std::any_of(answers.begin(), answers.end(), [](Answered const& answer) { return truthy(answer.response, "cancel"); });
    if (!say.called_off)
        say.given = credentials_in(answers);
    return say;
}

// What the listeners sign in with. Of several of Chrome's extensions the
// one installed last decides, of Firefox's the one installed first.
std::optional<Requests::SignIn> Requests::credentials_in(std::vector<Answered> const& answers, Answered const** by)
{
    std::optional<SignIn> taken;
    bool chrome = false;
    for (Answered const& answer : answers) {
        JsonValue const* const given = answer.response.get("authCredentials");
        JsonValue const* const username = given && given->is_object() ? given->get("username") : nullptr;
        JsonValue const* const password = given && given->is_object() ? given->get("password") : nullptr;
        if (!username || !username->is_string() || !password || !password->is_string())
            continue;
        if (taken && (chrome || answer.chrome))
            continue;
        taken = SignIn { username->as_string(), password->as_string() };
        chrome = answer.chrome;
        if (by)
            *by = &answer;
    }
    return taken;
}

Requests::SignInSay Requests::auth_required(RequestPass& pass, net::Url const& url, net::HttpChallenge const& challenge,
    net::ResponseHead const& head)
{
    SignInSay say;
    if (!pass.heard || m_listener_count.load() == 0)
        return say;
    std::uint16_t const port = url.port.value_or(url.scheme == "https" || url.scheme == "wss" ? 443 : 80);
    More more;
    more.both = ",\"scheme\":" + json_quoted(challenge.scheme) + ",\"realm\":" + json_quoted(net::readable_realm(challenge.realm()))
        + ",\"challenger\":{\"host\":" + json_quoted(url.host) + ",\"port\":" + std::to_string(port) + "},\"isProxy\":false,\"statusCode\":"
        + std::to_string(head.status) + ",\"statusLine\":" + json_quoted(pass.status_line);
    more.response_headers = &head.headers;
    std::vector<Answered> const answers = tell("onAuthRequired", pass, url, more);
    for (Answered const& answer : answers) {
        if (!truthy(answer.response, "cancel"))
            continue;
        say.called_off = true;
        if (!answer.chrome) {
            pass.refused = true;
            say.refusal = "blocked by an extension: " + answer.extension;
        }
    }
    if (say.called_off)
        return say;
    Answered const* by = nullptr;
    say.given = credentials_in(answers, &by);
    for (Answered const& answer : answers) {
        if (say.given && &answer != by && answer.response.get("authCredentials")
            && json_text(*answer.response.get("authCredentials")) != json_text(*by->response.get("authCredentials")))
            passed_over(answer, pass, "auth_credentials");
    }
    return say;
}

std::optional<std::string> Requests::headers_received(RequestPass& pass, net::Url const& url, net::ResponseHead& head)
{
    if (!pass.heard || m_listener_count.load() == 0) {
        apply_header_changes(head.headers, pass.response_headers, true);
        return std::nullopt;
    }
    auto const describe_head = [&] {
        pass.status = head.status;
        pass.status_line = head.version + " " + std::to_string(head.status) + (head.status_text.empty() ? "" : " " + head.status_text);
        return ",\"statusCode\":" + std::to_string(head.status) + ",\"statusLine\":" + json_quoted(pass.status_line);
    };
    pass.address = head.address;
    pass.from_cache = head.from_cache;
    std::string const cached = std::string(",\"fromCache\":") + (head.from_cache ? "true" : "false");
    std::string const address = head.address.empty() ? std::string() : ",\"ip\":" + json_quoted(head.address);
    std::vector<net::Header> const shown = head.headers;
    More more;
    more.both = describe_head();
    more.firefox = cached + address;
    more.response_headers = &shown;
    std::vector<Answered> const answers = tell("onHeadersReceived", pass, url, more);
    for (Answered const& answer : answers) {
        if (truthy(answer.response, "cancel")) {
            pass.refused = true;
            return "blocked by an extension: " + answer.extension;
        }
    }
    // As for a request's headers — but a response may say one header twice,
    // so what an answer changes is told by name and value together.
    std::set<std::string> const ruled = names_in(pass.response_headers);
    std::set<std::pair<std::string, std::string>> gone;
    for (Answered const& answer : answers) {
        std::optional<std::vector<net::Header>> gives = headers_of(answer.response, "responseHeaders");
        if (!gives)
            continue;
        bool const all = answer.extra_headers || !answer.chrome;
        auto const not_its_own = [&](net::Header const& header) {
            std::string const name = lowercase(header.name);
            return ruled.contains(name) || (!all && kept_back(name, true));
        };
        std::erase_if(*gives, not_its_own);
        std::vector<net::Header> takes;
        for (net::Header const& header : shown) {
            if (not_its_own(header))
                continue;
            auto const same = std::find_if(gives->begin(), gives->end(),
                [&](net::Header const& one) { return one.value == header.value && lowercase(one.name) == lowercase(header.name); });
            if (same != gives->end())
                gives->erase(same);
            else
                takes.push_back(header);
        }
        if (answer.chrome && std::any_of(takes.begin(), takes.end(), [&](net::Header const& one) { return gone.contains({ lowercase(one.name), one.value }); })) {
            passed_over(answer, pass, "response_headers");
            continue;
        }
        for (net::Header const& header : takes) {
            auto const there = std::find_if(head.headers.begin(), head.headers.end(),
                [&](net::Header const& one) { return one.value == header.value && lowercase(one.name) == lowercase(header.name); });
            if (there != head.headers.end())
                head.headers.erase(there);
            gone.insert({ lowercase(header.name), header.value });
        }
        head.headers.insert(head.headers.end(), gives->begin(), gives->end());
    }
    apply_header_changes(head.headers, pass.response_headers, true);
    // An answer that names another address makes a redirect of the response,
    // whatever it was.
    if (std::optional<SentTo> const to = sent_to(answers, pass, url)) {
        head.status = 302;
        head.status_text = "Found";
        std::erase_if(head.headers, [](net::Header const& header) { return lowercase(header.name) == "location"; });
        head.headers.push_back({ "Location", to->url.serialize() });
        pass.sent_on = true;
    }
    pass.headers = head.headers;
    std::string const* const location = head.status >= 300 && head.status < 400 ? net::find_header(head.headers, "location") : nullptr;
    std::optional<net::Url> const next = location ? net::parse_url(*location, &url) : std::nullopt;
    more.both = describe_head() + cached + address + (next ? ",\"redirectUrl\":" + json_quoted(next->serialize()) : std::string());
    more.firefox.clear();
    more.response_headers = &pass.headers;
    // Signing in may bring another response in place of this one; and a
    // socket that was not opened has none.
    pass.start_held = !next && head.status == 401 && net::challenge_to_answer(head.headers).has_value();
    pass.again = pass.again || pass.start_held;
    if (pass.start_held || (pass.type == RequestType::WebSocket && head.status != 101))
        return std::nullopt;
    tell(next ? "onBeforeRedirect" : "onResponseStarted", pass, url, more);
    return std::nullopt;
}

void Requests::served(RequestPass& pass, net::Url const& url, std::vector<net::Header> const* headers)
{
    if (!pass.heard || m_listener_count.load() == 0)
        return;
    if (headers) {
        pass.headers = *headers;
        pass.status_line = "HTTP/1.1 200 OK";
        More more;
        more.both = ",\"statusCode\":200,\"statusLine\":\"HTTP/1.1 200 OK\",\"fromCache\":false";
        more.response_headers = &pass.headers;
        tell("onResponseStarted", pass, url, more);
    }
    finished(pass, url, headers ? 200 : 0, false, "no such file");
}

// --- Filters of a response ---------------------------------------------------------

namespace {

std::string filter_event(std::uint64_t number, std::string_view what, std::string_view more = {})
{
    return "{\"type\":\"filter\",\"filter\":" + std::to_string(number) + ",\"what\":\"" + std::string(what) + "\"" + std::string(more) + "}";
}

constexpr std::size_t filter_piece = std::size_t { 64 } * 1024;

}

ApiAnswer Requests::filter_call(Context const& caller, JsonValue const& args)
{
    auto const number_of = [&](std::string_view key) {
        JsonValue const* const value = args.get(key);
        return value && value->is_number() && value->as_number() > 0 ? static_cast<std::uint64_t>(value->as_number()) : std::uint64_t { 0 };
    };
    JsonValue const* const what = args.get("what");
    std::string const word = what && what->is_string() ? what->as_string() : std::string();
    std::lock_guard lock(m_mutex);
    if (word == "create") {
        // Only of a request the extension was told of, by a listener that
        // may answer for it, whose response is not being read yet: 0.
        std::uint64_t const request = number_of("request");
        auto const known = m_filterable.find(request);
        if (known == m_filterable.end() || !known->second.contains(caller.extension))
            return { "0", {}, 0 };
        std::uint64_t const number = m_store.bus().new_id();
        Filter filter;
        filter.request = request;
        filter.context = caller.id;
        filter.thread = std::this_thread::get_id();
        m_filters.emplace(number, std::move(filter));
        return { std::to_string(number), {}, 0 };
    }
    auto const found = m_filters.find(number_of("filter"));
    if (found == m_filters.end() || found->second.context != caller.id)
        return {};
    Filter& filter = found->second;
    if (word == "write") {
        JsonValue const* const data = args.get("data");
        if (std::optional<std::vector<std::uint8_t>> const bytes = data && data->is_string() ? base64_decode(data->as_string()) : std::nullopt)
            filter.written.insert(filter.written.end(), bytes->begin(), bytes->end());
    } else {
        filter.taken = std::max(filter.taken, static_cast<std::size_t>(number_of("taken")));
        filter.closed = filter.closed || word == "close";
        filter.disconnected = filter.disconnected || word == "disconnect";
    }
    m_answered.notify_all();
    return {};
}

bool Requests::filtered(RequestPass const& pass)
{
    if (m_filterable_count.load() == 0)
        return false;
    std::lock_guard lock(m_mutex);
    return std::any_of(m_filters.begin(), m_filters.end(), [&](auto const& one) { return one.second.request == pass.id && !one.second.begun; });
}

void Requests::filter_body(RequestPass const& pass, std::vector<std::uint8_t>& body)
{
    if (m_filterable_count.load() == 0)
        return;
    std::vector<std::uint64_t> mine;
    {
        std::lock_guard lock(m_mutex);
        m_filterable.erase(pass.id);
        m_filterable_count.store(m_filterable.size());
        for (auto& [number, filter] : m_filters) {
            if (filter.request != pass.id || filter.begun)
                continue;
            filter.begun = true;
            mine.push_back(number);
        }
        // (Numbers are given in the order they are asked for.)
        std::reverse(mine.begin(), mine.end());
        for (std::uint64_t const number : mine)
            m_store.bus().post(m_filters[number].context, filter_event(number, "start"));
    }
    for (std::uint64_t const number : mine)
        run_filter(number, body);
}

void Requests::run_filter(std::uint64_t number, std::vector<std::uint8_t>& body)
{
    Bus& bus = m_store.bus();
    std::size_t const pieces = (body.size() + filter_piece - 1) / filter_piece;
    std::vector<std::uint8_t> out;
    std::unique_lock lock(m_mutex);
    Filter& filter = m_filters[number]; // (only this function takes it away)
    bool const pumps = m_pump && std::this_thread::get_id() == m_pump_thread;
    std::shared_ptr<net::Stopper> const stop = net::current_request_owner().stop;
    // Listeners that run on this very thread cannot be waited for.
    if (!pumps && filter.thread == std::this_thread::get_id())
        filter.disconnected = true;
    std::size_t sent = 0;
    bool ended = false;
    auto heard = std::chrono::steady_clock::now();
    std::size_t taken = filter.taken;
    // An extension may take its time — it waits for something else, or the
    // reader — but one from which nothing comes at all is let go of.
    auto const patience = pumps ? m_patience : m_sign_in_patience;
    ++m_waiting;
    while (!filter.closed && !filter.disconnected) {
        if (!filter.written.empty() || filter.taken != taken) {
            heard = std::chrono::steady_clock::now();
            taken = filter.taken;
            out.insert(out.end(), filter.written.begin(), filter.written.end());
            filter.written.clear();
        }
        if (sent == filter.taken && sent < pieces) {
            std::size_t const from = sent * filter_piece;
            std::size_t const size = std::min(filter_piece, body.size() - from);
            bus.post(filter.context, filter_event(number, "data", ",\"data\":\"" + base64_encode(std::span(body).subspan(from, size)) + "\""));
            ++sent;
        } else if (sent == filter.taken && !ended) {
            bus.post(filter.context, filter_event(number, "stop"));
            ended = true;
        }
        if (pumps) {
            std::function<bool()> const pump = m_pump;
            lock.unlock();
            bool const ran = pump();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            lock.lock();
            if (!ran)
                filter.disconnected = true;
        } else {
            m_answered.wait_for(lock, std::chrono::milliseconds(50), [&] {
                return filter.closed || filter.disconnected || !filter.written.empty() || filter.taken != taken;
            });
        }
        if (filter.closed || filter.disconnected)
            break;
        if (!bus.context(filter.context).has_value() || (stop && stop->stopped()))
            filter.disconnected = true;
        else if (std::chrono::steady_clock::now() - heard >= patience) {
            bus.post(filter.context, filter_event(number, "error", ",\"error\":\"The filter was not closed in time\""));
            filter.disconnected = true;
        }
    }
    --m_waiting;
    out.insert(out.end(), filter.written.begin(), filter.written.end());
    // Disconnected, it has no more to say of the rest: it goes as it came.
    if (!filter.closed)
        out.insert(out.end(), body.begin() + static_cast<std::ptrdiff_t>(std::min(filter.taken * filter_piece, body.size())), body.end());
    m_filters.erase(number);
    lock.unlock();
    body = std::move(out);
}

void Requests::end_filters(std::uint64_t request, std::string_view error)
{
    if (m_filterable_count.load() == 0)
        return;
    std::lock_guard lock(m_mutex);
    m_filterable.erase(request);
    m_filterable_count.store(m_filterable.size());
    for (auto at = m_filters.begin(); at != m_filters.end();) {
        if (at->second.request != request || at->second.begun) {
            ++at;
            continue;
        }
        if (error.empty()) {
            m_store.bus().post(at->second.context, filter_event(at->first, "start"));
            m_store.bus().post(at->second.context, filter_event(at->first, "stop"));
        } else {
            m_store.bus().post(at->second.context, filter_event(at->first, "error", ",\"error\":" + json_quoted(error)));
        }
        at = m_filters.erase(at);
    }
}

void Requests::finished(RequestPass& pass, net::Url const& url, int status, bool from_cache, std::string_view error)
{
    end_filters(pass.id, {});
    if (!pass.heard || m_listener_count.load() == 0)
        return;
    std::string const cached = std::string(",\"fromCache\":") + (from_cache ? "true" : "false");
    More more;
    if (status == 0) {
        // (Chrome knows the server's address from the response's start on.)
        std::string const address = pass.address.empty() ? std::string() : ",\"ip\":" + json_quoted(pass.address);
        more.both = cached;
        more.chrome = (pass.refused ? std::string() : address) + ",\"error\":" + json_quoted(request_error(pass.refused ? "blocked" : error, true));
        more.firefox = address + ",\"error\":" + json_quoted(request_error(pass.refused ? "blocked" : error, false));
        tell("onErrorOccurred", pass, url, more);
        return;
    }
    more.both = ",\"statusCode\":" + std::to_string(status) + ",\"statusLine\":"
        + json_quoted(pass.status_line.empty() ? "HTTP/1.1 " + std::to_string(status) + (status == 200 ? " OK" : "") : pass.status_line) + cached
        + (pass.address.empty() ? std::string() : ",\"ip\":" + json_quoted(pass.address));
    more.response_headers = &pass.headers;
    if (std::exchange(pass.start_held, false))
        tell("onResponseStarted", pass, url, more);
    tell("onCompleted", pass, url, more);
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
            // (A request that is stopped, or goes elsewhere, has no headers to change.)
            bool const goes = !decision.rule || decision.rule->action == RuleAction::Allow || decision.rule->action == RuleAction::AllowAllRequests;
            if (goes) {
                for (auto const& [rule, ruleset] : decision.header_rules)
                    say(*rule, ruleset);
            }
        }
        answer.json += "]}";
    } else {
        return failed("declarativeNetRequest." + std::string(method) + " is not supported yet.");
    }
    return answer;
}

}
