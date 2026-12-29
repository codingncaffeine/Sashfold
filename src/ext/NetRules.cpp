#include "ext/NetRules.h"

#include "ext/Bus.h"
#include "js/Regex.h"
#include "js/Strings.h"
#include "net/Filters.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace sashfold::ext {

namespace {

struct TypeName {
    std::string_view name;
    RequestType type;
};
constexpr TypeName type_names[] = {
    { "main_frame", RequestType::MainFrame },
    { "sub_frame", RequestType::SubFrame },
    { "stylesheet", RequestType::Stylesheet },
    { "script", RequestType::Script },
    { "image", RequestType::Image },
    { "font", RequestType::Font },
    { "object", RequestType::Object },
    { "xmlhttprequest", RequestType::Xhr },
    { "ping", RequestType::Ping },
    { "csp_report", RequestType::CspReport },
    { "media", RequestType::Media },
    { "websocket", RequestType::WebSocket },
    { "other", RequestType::Other },
};
constexpr std::uint16_t every_type = (1 << 13) - 1;

std::string lowercase(std::string_view text)
{
    std::string out(text);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

bool is_ascii(std::string_view text)
{
    return std::all_of(text.begin(), text.end(), [](char c) { return static_cast<unsigned char>(c) < 0x80; });
}

bool is_token_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '%';
}

// What `^` stands for: anything but a letter, a digit, or one of `_ - . %`.
bool is_separator(char c)
{
    return !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.' || c == '%');
}

// Whether the pattern (`*` for any run, `^` for one separator or the end)
// matches the subject from `at`: exactly there, or, `floating`, from
// anywhere at or after it. With `to_end` the match must reach the
// subject's end.
bool glob(std::string_view pattern, std::string_view subject, std::size_t at, bool floating, bool to_end)
{
    std::size_t p = 0;
    std::size_t s = at;
    std::size_t star_p = floating ? 0 : std::string_view::npos;
    std::size_t star_s = at;
    while (true) {
        if (p < pattern.size() && pattern[p] == '*') {
            star_p = ++p;
            star_s = s;
            continue;
        }
        if (p == pattern.size()) {
            if (!to_end || s == subject.size())
                return true;
        } else if (s < subject.size() && (pattern[p] == '^' ? is_separator(subject[s]) : pattern[p] == subject[s])) {
            ++p;
            ++s;
            continue;
        } else if (s == subject.size() && pattern[p] == '^') {
            ++p;
            continue;
        }
        if (star_p == std::string_view::npos || star_s >= subject.size())
            return false;
        p = star_p;
        s = ++star_s;
    }
}

// Whether the host is one of the (sorted) domains or lies under one.
bool host_among(std::string_view host, std::vector<std::string> const& domains)
{
    while (!host.empty()) {
        if (std::binary_search(domains.begin(), domains.end(), host))
            return true;
        std::size_t const dot = host.find('.');
        if (dot == std::string_view::npos)
            return false;
        host.remove_prefix(dot + 1);
    }
    return false;
}

bool fail(std::string* problem, std::string words)
{
    if (problem)
        *problem = std::move(words);
    return false;
}

std::optional<std::int64_t> whole_number(JsonValue const& value)
{
    if (!value.is_number() || std::floor(value.as_number()) != value.as_number() || std::fabs(value.as_number()) > 9007199254740992.0)
        return std::nullopt;
    return static_cast<std::int64_t>(value.as_number());
}

// A list of texts under `key`: false for one that is there and is no such
// list. `non_empty` refuses a list with nothing in it.
bool read_texts(JsonValue const& from, std::string_view key, std::vector<std::string>& out, bool lower, bool non_empty, std::string* problem)
{
    JsonValue const* const list = from.get(key);
    if (!list || list->is_null())
        return true;
    if (!list->is_array())
        return fail(problem, std::string(key) + " must be a list");
    for (JsonValue const& entry : list->as_array()) {
        if (!entry.is_string())
            return fail(problem, std::string(key) + " must be a list of strings");
        out.push_back(lower ? lowercase(entry.as_string()) : entry.as_string());
    }
    if (non_empty && out.empty())
        return fail(problem, std::string(key) + " must not be empty");
    return true;
}

bool read_domains(JsonValue const& from, std::string_view key, std::vector<std::string>& out, bool non_empty, std::string* problem)
{
    if (!read_texts(from, key, out, true, non_empty, problem))
        return false;
    for (std::string const& domain : out) {
        if (!is_ascii(domain))
            return fail(problem, std::string(key) + " must hold only ASCII names");
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return true;
}

bool read_types(JsonValue const& from, std::string_view key, std::optional<std::uint16_t>& out, std::string* problem)
{
    JsonValue const* const list = from.get(key);
    if (!list || list->is_null())
        return true;
    std::vector<std::string> names;
    if (!read_texts(from, key, names, false, key == "resourceTypes", problem))
        return false;
    std::uint16_t bits = 0;
    for (std::string const& name : names) {
        // A type this has no requests of (webtransport, webbundle) names nothing.
        if (std::optional<RequestType> const type = request_type_named(name))
            bits = static_cast<std::uint16_t>(bits | static_cast<std::uint16_t>(*type));
    }
    out = bits;
    return true;
}

bool read_tabs(JsonValue const& from, std::string_view key, std::vector<std::int64_t>& out, std::string* problem)
{
    JsonValue const* const list = from.get(key);
    if (!list || list->is_null())
        return true;
    if (!list->is_array())
        return fail(problem, std::string(key) + " must be a list");
    for (JsonValue const& entry : list->as_array()) {
        std::optional<std::int64_t> const tab = whole_number(entry);
        if (!tab)
            return fail(problem, std::string(key) + " must be a list of tab numbers");
        out.push_back(*tab);
    }
    return true;
}

bool read_header_changes(JsonValue const& action, std::string_view key, std::vector<HeaderChange>& out, std::string* problem)
{
    JsonValue const* const list = action.get(key);
    if (!list || list->is_null())
        return true;
    if (!list->is_array())
        return fail(problem, std::string(key) + " must be a list");
    for (JsonValue const& entry : list->as_array()) {
        JsonValue const* const header = entry.get("header");
        JsonValue const* const operation = entry.get("operation");
        JsonValue const* const value = entry.get("value");
        if (!header || !header->is_string() || header->as_string().empty() || !operation || !operation->is_string())
            return fail(problem, std::string(key) + ": each entry names a header and an operation");
        HeaderChange change;
        change.header = lowercase(header->as_string());
        std::string const& how = operation->as_string();
        if (how == "append")
            change.operation = HeaderChange::Operation::Append;
        else if (how == "set")
            change.operation = HeaderChange::Operation::Set;
        else if (how == "remove")
            change.operation = HeaderChange::Operation::Remove;
        else
            return fail(problem, std::string(key) + ": the operation must be append, set or remove");
        if (change.operation == HeaderChange::Operation::Remove) {
            if (value && !value->is_null())
                return fail(problem, std::string(key) + ": a header that is removed takes no value");
        } else {
            if (!value || !value->is_string())
                return fail(problem, std::string(key) + ": a header that is appended or set needs a value");
            change.value = value->as_string();
        }
        out.push_back(std::move(change));
    }
    return true;
}

bool read_optional_text(JsonValue const& from, std::string_view key, std::optional<std::string>& out, std::string* problem)
{
    JsonValue const* const value = from.get(key);
    if (!value || value->is_null())
        return true;
    if (!value->is_string())
        return fail(problem, "transform." + std::string(key) + " must be a string");
    out = value->as_string();
    return true;
}

bool read_transform(JsonValue const& json, UrlTransform& out, std::string* problem)
{
    if (!json.is_object())
        return fail(problem, "redirect.transform must be an object");
    if (!read_optional_text(json, "scheme", out.scheme, problem) || !read_optional_text(json, "host", out.host, problem)
        || !read_optional_text(json, "port", out.port, problem) || !read_optional_text(json, "path", out.path, problem)
        || !read_optional_text(json, "query", out.query, problem) || !read_optional_text(json, "fragment", out.fragment, problem)
        || !read_optional_text(json, "username", out.username, problem) || !read_optional_text(json, "password", out.password, problem))
        return false;
    if (out.scheme && *out.scheme != "http" && *out.scheme != "https" && *out.scheme != "ftp" && *out.scheme != "chrome-extension"
        && *out.scheme != "moz-extension")
        return fail(problem, "transform.scheme must be http, https, ftp or an extension's");
    if (out.port && !std::all_of(out.port->begin(), out.port->end(), [](char c) { return c >= '0' && c <= '9'; }))
        return fail(problem, "transform.port must be digits, or empty");
    if (out.query && !out.query->empty() && out.query->front() != '?')
        return fail(problem, "transform.query must be empty or begin with ?");
    if (out.fragment && !out.fragment->empty() && out.fragment->front() != '#')
        return fail(problem, "transform.fragment must be empty or begin with #");
    if (JsonValue const* const query = json.get("queryTransform"); query && !query->is_null()) {
        if (out.query)
            return fail(problem, "a transform gives query or queryTransform, not both");
        if (!read_texts(*query, "removeParams", out.remove_parameters, false, false, problem))
            return false;
        if (JsonValue const* const list = query->get("addOrReplaceParams"); list && !list->is_null()) {
            if (!list->is_array())
                return fail(problem, "queryTransform.addOrReplaceParams must be a list");
            for (JsonValue const& entry : list->as_array()) {
                JsonValue const* const key = entry.get("key");
                JsonValue const* const value = entry.get("value");
                if (!key || !key->is_string() || !value || !value->is_string())
                    return fail(problem, "queryTransform.addOrReplaceParams: each entry has a key and a value");
                QueryParameter parameter;
                parameter.key = key->as_string();
                parameter.value = value->as_string();
                if (JsonValue const* const only = entry.get("replaceOnly"); only && only->is_bool())
                    parameter.replace_only = only->as_bool();
                out.add_or_replace_parameters.push_back(std::move(parameter));
            }
        }
    }
    return true;
}

// A query's key or value as it is written into a URL.
std::string query_escaped(std::string_view text)
{
    std::string out;
    for (unsigned char const c : text) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~'
            || c == '*' || c == '!' || c == '(' || c == ')' || c == '\'') {
            out.push_back(static_cast<char>(c));
        } else if (c == ' ') {
            out.push_back('+');
        } else {
            char buffer[4];
            std::snprintf(buffer, sizeof buffer, "%%%02X", c);
            out += buffer;
        }
    }
    return out;
}

std::optional<js::Regex> compiled(std::u16string const& expression, bool case_sensitive, std::string* reason)
{
    js::RegexFlags flags;
    flags.ignore_case = !case_sensitive;
    js::Regex::CompileError error;
    std::optional<js::Regex> regex = js::Regex::compile(expression, flags, &error);
    if (!regex && reason)
        *reason = error.message;
    return regex;
}

}

std::optional<RequestType> request_type_named(std::string_view name)
{
    for (TypeName const& one : type_names) {
        if (one.name == name)
            return one.type;
    }
    return std::nullopt;
}

std::string_view request_type_name(RequestType type)
{
    for (TypeName const& one : type_names) {
        if (one.type == type)
            return one.name;
    }
    return "other";
}

NetRequest make_net_request(net::Url const& url, net::Url const* initiator, RequestType type, std::string_view method, std::int64_t tab)
{
    NetRequest request;
    request.url = url.serialize(true);
    request.url_lower = lowercase(request.url);
    request.host = lowercase(url.host);
    if (!url.host.empty()) {
        if (std::size_t const scheme_end = request.url.find("://"); scheme_end != std::string::npos) {
            request.host_at = scheme_end + 3;
            // Past a name and password, which are no part of the host.
            std::size_t const path_at = request.url.find_first_of("/?#", request.host_at);
            std::size_t const at_sign = request.url.rfind('@', path_at == std::string::npos ? request.url.size() : path_at);
            if (at_sign != std::string::npos && at_sign >= request.host_at)
                request.host_at = at_sign + 1;
            if (request.host_at < request.url.size() && request.url[request.host_at] == '[') {
                request.host_end = request.url.find(']', request.host_at);
                if (request.host_end != std::string::npos)
                    ++request.host_end;
            } else {
                request.host_end = request.url.find_first_of(":/?#", request.host_at);
            }
            if (request.host_end == std::string::npos)
                request.host_end = request.url.size();
        }
    }
    if (initiator && !initiator->host.empty()) {
        request.has_initiator = true;
        request.initiator_host = lowercase(initiator->host);
        request.third_party = net::registrable_domain(request.host) != net::registrable_domain(request.initiator_host);
    }
    request.type = type;
    request.method = lowercase(method.empty() ? std::string_view("get") : method);
    request.tab = tab;
    return request;
}

bool NetRule::matches(NetRequest const& request) const
{
    if ((types & static_cast<std::uint16_t>(request.type)) == 0)
        return false;
    if (party != -1 && request.third_party != (party == 1))
        return false;
    if (!methods.empty() && std::find(methods.begin(), methods.end(), request.method) == methods.end())
        return false;
    if (std::find(excluded_methods.begin(), excluded_methods.end(), request.method) != excluded_methods.end())
        return false;
    if (!tabs.empty() && std::find(tabs.begin(), tabs.end(), request.tab) == tabs.end())
        return false;
    if (std::find(excluded_tabs.begin(), excluded_tabs.end(), request.tab) != excluded_tabs.end())
        return false;
    if (!request_domains.empty() && !host_among(request.host, request_domains))
        return false;
    if (!excluded_request_domains.empty() && host_among(request.host, excluded_request_domains))
        return false;
    if (!initiator_domains.empty() && !(request.has_initiator && host_among(request.initiator_host, initiator_domains)))
        return false;
    if (!excluded_initiator_domains.empty() && request.has_initiator && host_among(request.initiator_host, excluded_initiator_domains))
        return false;
    if (has_regex)
        return regex_groups(request).has_value();
    if (!has_url_filter)
        return true;
    std::string_view const subject = case_sensitive ? std::string_view(request.url) : std::string_view(request.url_lower);
    if (start_anchor)
        return glob(pattern, subject, 0, false, end_anchor);
    if (domain_anchor) {
        if (request.host_at == std::string::npos)
            return false;
        for (std::size_t at = request.host_at; at < request.host_end; ++at) {
            if ((at == request.host_at || subject[at - 1] == '.') && glob(pattern, subject, at, false, end_anchor))
                return true;
        }
        return false;
    }
    return glob(pattern, subject, 0, true, end_anchor);
}

std::optional<std::vector<std::string>> NetRule::regex_groups(NetRequest const& request) const
{
    if (!has_regex)
        return std::nullopt;
    // Read anew on the thread that asks: an expression met before on a
    // thread is the one it kept, and none is shared between two.
    std::optional<js::Regex> const expression = compiled(regex, case_sensitive, nullptr);
    if (!expression)
        return std::nullopt;
    std::u16string const subject = js::utf16_from_utf8(request.url);
    std::optional<js::Regex::Match> const match = expression->exec(subject, 0);
    if (!match)
        return std::nullopt;
    std::vector<std::string> groups;
    for (auto const& group : match->groups)
        groups.push_back(group ? js::utf8_from_utf16(std::u16string_view(subject).substr(group->first, group->second - group->first)) : std::string());
    return groups;
}

bool regex_supported(std::string_view expression, bool case_sensitive, std::string* reason)
{
    if (expression.empty() || !is_ascii(expression)) {
        if (reason)
            *reason = "The expression must be ASCII and not empty.";
        return false;
    }
    return compiled(js::utf16_from_utf8(expression), case_sensitive, reason).has_value();
}

std::optional<NetRule> parse_net_rule(JsonValue const& json, bool keep_source, std::string* problem)
{
    auto const refuse = [&](std::string words) -> std::optional<NetRule> {
        fail(problem, std::move(words));
        return std::nullopt;
    };
    if (!json.is_object())
        return refuse("a rule must be an object");
    NetRule rule;
    JsonValue const* const id = json.get("id");
    std::optional<std::int64_t> const id_number = id ? whole_number(*id) : std::nullopt;
    if (!id_number || *id_number < 1 || *id_number > 0xffffffffLL)
        return refuse("a rule needs an id of 1 or more");
    rule.id = static_cast<std::uint32_t>(*id_number);
    auto const refuse_rule = [&](std::string words) { return refuse("rule " + std::to_string(rule.id) + ": " + std::move(words)); };
    if (JsonValue const* const priority = json.get("priority"); priority && !priority->is_null()) {
        std::optional<std::int64_t> const number = whole_number(*priority);
        if (!number || *number < 1 || *number > 0xffffffffLL)
            return refuse_rule("the priority must be 1 or more");
        rule.priority = static_cast<std::uint32_t>(*number);
    }

    JsonValue const* const action = json.get("action");
    JsonValue const* const type = action ? action->get("type") : nullptr;
    if (!type || !type->is_string())
        return refuse_rule("the action has no type");
    std::string const& kind = type->as_string();
    if (kind == "block")
        rule.action = RuleAction::Block;
    else if (kind == "redirect")
        rule.action = RuleAction::Redirect;
    else if (kind == "allow")
        rule.action = RuleAction::Allow;
    else if (kind == "upgradeScheme")
        rule.action = RuleAction::UpgradeScheme;
    else if (kind == "modifyHeaders")
        rule.action = RuleAction::ModifyHeaders;
    else if (kind == "allowAllRequests")
        rule.action = RuleAction::AllowAllRequests;
    else
        return refuse_rule("there is no action \"" + kind + "\"");

    // --- The condition -----------------------------------------------------------
    static JsonValue const no_condition = *JsonValue::parse("{}");
    JsonValue const* condition = json.get("condition");
    if (!condition || condition->is_null())
        condition = &no_condition;
    if (!condition->is_object())
        return refuse_rule("the condition must be an object");
    std::string words;
    if (JsonValue const* const sensitive = condition->get("isUrlFilterCaseSensitive"); sensitive && sensitive->is_bool())
        rule.case_sensitive = sensitive->as_bool();
    JsonValue const* const url_filter = condition->get("urlFilter");
    JsonValue const* const regex_filter = condition->get("regexFilter");
    bool const has_filter = url_filter && !url_filter->is_null();
    bool const has_regex = regex_filter && !regex_filter->is_null();
    if (has_filter && has_regex)
        return refuse_rule("a condition has a urlFilter or a regexFilter, not both");
    if (has_filter) {
        if (!url_filter->is_string() || url_filter->as_string().empty() || !is_ascii(url_filter->as_string()))
            return refuse_rule("the urlFilter must be ASCII and not empty");
        std::string_view filter = url_filter->as_string();
        if (filter.starts_with("||*"))
            return refuse_rule("a urlFilter cannot begin with ||*");
        if (filter.starts_with("||")) {
            rule.domain_anchor = true;
            filter.remove_prefix(2);
        } else if (filter.starts_with("|")) {
            rule.start_anchor = true;
            filter.remove_prefix(1);
        }
        if (filter.ends_with("|")) {
            rule.end_anchor = true;
            filter.remove_suffix(1);
        }
        rule.has_url_filter = true;
        rule.pattern = rule.case_sensitive ? std::string(filter) : lowercase(filter);
    }
    if (has_regex) {
        if (!regex_filter->is_string() || !regex_supported(regex_filter->as_string(), rule.case_sensitive, &words))
            return refuse_rule("the regexFilter is not one this can run" + (words.empty() ? std::string() : ": " + words));
        rule.has_regex = true;
        rule.regex = js::utf16_from_utf8(regex_filter->as_string());
    }
    if (!read_domains(*condition, "initiatorDomains", rule.initiator_domains, true, &words)
        || !read_domains(*condition, "excludedInitiatorDomains", rule.excluded_initiator_domains, false, &words)
        || !read_domains(*condition, "requestDomains", rule.request_domains, true, &words)
        || !read_domains(*condition, "excludedRequestDomains", rule.excluded_request_domains, false, &words))
        return refuse_rule(words);
    // The names the two lists had first.
    if (rule.initiator_domains.empty() && !read_domains(*condition, "domains", rule.initiator_domains, true, &words))
        return refuse_rule(words);
    if (rule.excluded_initiator_domains.empty() && !read_domains(*condition, "excludedDomains", rule.excluded_initiator_domains, false, &words))
        return refuse_rule(words);
    std::optional<std::uint16_t> included;
    std::optional<std::uint16_t> excluded;
    if (!read_types(*condition, "resourceTypes", included, &words) || !read_types(*condition, "excludedResourceTypes", excluded, &words))
        return refuse_rule(words);
    if (included && excluded && (*included & *excluded) != 0)
        return refuse_rule("a resource type is both included and excluded");
    if (included)
        rule.types = *included;
    else if (excluded)
        rule.types = static_cast<std::uint16_t>(every_type & ~*excluded);
    else
        rule.types = static_cast<std::uint16_t>(every_type & ~static_cast<std::uint16_t>(RequestType::MainFrame));
    if (!read_texts(*condition, "requestMethods", rule.methods, true, true, &words)
        || !read_texts(*condition, "excludedRequestMethods", rule.excluded_methods, true, false, &words))
        return refuse_rule(words);
    if (JsonValue const* const party = condition->get("domainType"); party && party->is_string()) {
        if (party->as_string() == "firstParty")
            rule.party = 0;
        else if (party->as_string() == "thirdParty")
            rule.party = 1;
        else
            return refuse_rule("the domainType must be firstParty or thirdParty");
    }
    if (!read_tabs(*condition, "tabIds", rule.tabs, &words) || !read_tabs(*condition, "excludedTabIds", rule.excluded_tabs, &words))
        return refuse_rule(words);

    // --- What the action needs ---------------------------------------------------
    if (rule.action == RuleAction::AllowAllRequests) {
        std::uint16_t const frames = static_cast<std::uint16_t>(RequestType::MainFrame) | static_cast<std::uint16_t>(RequestType::SubFrame);
        if (!included || *included == 0 || (*included & ~frames) != 0)
            return refuse_rule("allowAllRequests applies to main_frame and sub_frame requests only, and must name them");
    }
    if (rule.action == RuleAction::Redirect) {
        JsonValue const* const redirect = action->get("redirect");
        if (!redirect || !redirect->is_object())
            return refuse_rule("a redirect says where to");
        int given = 0;
        if (JsonValue const* const to = redirect->get("url"); to && !to->is_null()) {
            std::optional<net::Url> const url = to->is_string() ? net::parse_url(to->as_string()) : std::nullopt;
            if (!url || url->scheme == "javascript")
                return refuse_rule("redirect.url is not an address a request can be sent to");
            rule.redirect.url = url->serialize();
            ++given;
        }
        if (JsonValue const* const path = redirect->get("extensionPath"); path && !path->is_null()) {
            if (!path->is_string() || !path->as_string().starts_with("/"))
                return refuse_rule("redirect.extensionPath must begin with /");
            rule.redirect.extension_path = path->as_string();
            ++given;
        }
        if (JsonValue const* const substitution = redirect->get("regexSubstitution"); substitution && !substitution->is_null()) {
            if (!substitution->is_string() || !rule.has_regex)
                return refuse_rule("redirect.regexSubstitution needs a regexFilter");
            rule.redirect.regex_substitution = substitution->as_string();
            ++given;
        }
        if (JsonValue const* const transform = redirect->get("transform"); transform && !transform->is_null()) {
            UrlTransform read;
            if (!read_transform(*transform, read, &words))
                return refuse_rule(words);
            rule.redirect.transform = std::move(read);
            ++given;
        }
        if (given != 1)
            return refuse_rule("a redirect gives exactly one of url, extensionPath, transform and regexSubstitution");
    }
    if (rule.action == RuleAction::ModifyHeaders) {
        if (!read_header_changes(*action, "requestHeaders", rule.request_headers, &words)
            || !read_header_changes(*action, "responseHeaders", rule.response_headers, &words))
            return refuse_rule(words);
        if (rule.request_headers.empty() && rule.response_headers.empty())
            return refuse_rule("modifyHeaders names no header");
    }
    if (keep_source)
        rule.source = json_text(json);
    return rule;
}

std::string json_text(JsonValue const& value)
{
    switch (value.type()) {
    case JsonValue::Type::Null:
        return "null";
    case JsonValue::Type::Bool:
        return value.as_bool() ? "true" : "false";
    case JsonValue::Type::Number: {
        double const number = value.as_number();
        char buffer[40];
        if (std::floor(number) == number && std::fabs(number) < 9007199254740992.0)
            std::snprintf(buffer, sizeof buffer, "%lld", static_cast<long long>(number));
        else if (std::isfinite(number))
            std::snprintf(buffer, sizeof buffer, "%.17g", number);
        else
            return "null";
        return buffer;
    }
    case JsonValue::Type::String:
        return json_quoted(value.as_string());
    case JsonValue::Type::Array: {
        std::string out = "[";
        for (JsonValue const& entry : value.as_array()) {
            if (out.size() > 1)
                out += ",";
            out += json_text(entry);
        }
        return out + "]";
    }
    case JsonValue::Type::Object: {
        std::string out = "{";
        for (auto const& [key, member] : value.as_object()) {
            if (out.size() > 1)
                out += ",";
            out += json_quoted(key) + ":" + json_text(member);
        }
        return out + "}";
    }
    }
    return "null";
}

std::optional<net::Url> transformed(net::Url const& url, UrlTransform const& transform)
{
    std::string const scheme = transform.scheme ? *transform.scheme : url.scheme;
    std::string const username = transform.username ? *transform.username : url.username;
    std::string const password = transform.password ? *transform.password : url.password;
    std::string const host = transform.host ? *transform.host : url.serialize_host();
    std::string port = transform.port ? *transform.port : (url.port ? std::to_string(*url.port) : std::string());
    std::string path = transform.path ? *transform.path : url.serialize_path();
    if (path.empty() || path.front() != '/')
        path = "/" + path;
    std::optional<std::string> query = url.query;
    if (transform.query) {
        query = transform.query->empty() ? std::nullopt : std::optional<std::string>(transform.query->substr(1));
    } else if (!transform.remove_parameters.empty() || !transform.add_or_replace_parameters.empty()) {
        // The query as its pairs, in order, each kept as it was written.
        std::vector<std::pair<std::string, std::string>> pairs; // (key as written, the whole pair)
        std::string_view rest = query ? std::string_view(*query) : std::string_view();
        while (!rest.empty()) {
            std::size_t const amp = rest.find('&');
            std::string_view const pair = rest.substr(0, amp);
            rest.remove_prefix(amp == std::string_view::npos ? rest.size() : amp + 1);
            if (pair.empty())
                continue;
            pairs.emplace_back(std::string(pair.substr(0, pair.find('='))), std::string(pair));
        }
        std::erase_if(pairs, [&](auto const& pair) {
            return std::find(transform.remove_parameters.begin(), transform.remove_parameters.end(), pair.first) != transform.remove_parameters.end();
        });
        for (QueryParameter const& parameter : transform.add_or_replace_parameters) {
            std::string const written = query_escaped(parameter.key) + "=" + query_escaped(parameter.value);
            auto const found = std::find_if(pairs.begin(), pairs.end(), [&](auto const& pair) { return pair.first == parameter.key; });
            if (found != pairs.end())
                found->second = written;
            else if (!parameter.replace_only)
                pairs.emplace_back(parameter.key, written);
        }
        std::string joined;
        for (auto const& pair : pairs)
            joined += (joined.empty() ? "" : "&") + pair.second;
        query = joined.empty() ? std::nullopt : std::optional<std::string>(std::move(joined));
    }
    std::optional<std::string> fragment = url.fragment;
    if (transform.fragment)
        fragment = transform.fragment->empty() ? std::nullopt : std::optional<std::string>(transform.fragment->substr(1));

    std::string text = scheme + "://";
    if (!username.empty() || !password.empty()) {
        text += username;
        if (!password.empty())
            text += ":" + password;
        text += "@";
    }
    text += host;
    if (!port.empty())
        text += ":" + port;
    text += path;
    if (query)
        text += "?" + *query;
    if (fragment)
        text += "#" + *fragment;
    return net::parse_url(text);
}

// --- RuleSet -----------------------------------------------------------------------

void RuleSet::index(std::uint32_t at)
{
    NetRule const& rule = m_rules[at];
    // The longest word of the filter that stands whole in any URL it
    // matches: one with something other than `*` on both of its sides.
    std::string best;
    if (rule.has_url_filter) {
        std::string const pattern = rule.case_sensitive ? lowercase(rule.pattern) : rule.pattern;
        std::size_t i = 0;
        while (i < pattern.size()) {
            if (!is_token_char(pattern[i])) {
                ++i;
                continue;
            }
            std::size_t const start = i;
            while (i < pattern.size() && is_token_char(pattern[i]))
                ++i;
            bool const bounded_before = start == 0 ? (rule.start_anchor || rule.domain_anchor) : pattern[start - 1] != '*';
            bool const bounded_after = i == pattern.size() ? rule.end_anchor : pattern[i] != '*';
            if (bounded_before && bounded_after && i - start > best.size())
                best = pattern.substr(start, i - start);
        }
    }
    if (!best.empty()) {
        m_by_token[best].push_back(at);
    } else if (!rule.request_domains.empty()) {
        for (std::string const& domain : rule.request_domains)
            m_by_host[domain].push_back(at);
    } else {
        m_untokened.push_back(at);
    }
}

void RuleSet::rebuild()
{
    std::vector<NetRule> kept;
    kept.reserve(m_live);
    for (std::size_t i = 0; i < m_rules.size(); ++i) {
        if (!m_dead[i])
            kept.push_back(std::move(m_rules[i]));
    }
    m_rules = std::move(kept);
    m_dead.assign(m_rules.size(), false);
    m_by_id.clear();
    m_by_token.clear();
    m_by_host.clear();
    m_untokened.clear();
    for (std::uint32_t at = 0; at < m_rules.size(); ++at) {
        m_by_id[m_rules[at].id] = at;
        index(at);
    }
}

void RuleSet::add(NetRule rule)
{
    remove(rule.id);
    std::uint32_t const at = static_cast<std::uint32_t>(m_rules.size());
    m_by_id[rule.id] = at;
    m_rules.push_back(std::move(rule));
    m_dead.push_back(false);
    ++m_live;
    index(at);
}

bool RuleSet::remove(std::uint32_t id)
{
    auto const found = m_by_id.find(id);
    if (found == m_by_id.end())
        return false;
    m_dead[found->second] = true;
    m_by_id.erase(found);
    --m_live;
    // The places a removed rule was filed under are swept once they are
    // half of what there is.
    if (m_rules.size() > 64 && m_live * 2 < m_rules.size())
        rebuild();
    return true;
}

void RuleSet::clear()
{
    m_rules.clear();
    m_dead.clear();
    m_live = 0;
    m_by_id.clear();
    m_by_token.clear();
    m_by_host.clear();
    m_untokened.clear();
}

NetRule const* RuleSet::find(std::uint32_t id) const
{
    auto const found = m_by_id.find(id);
    return found == m_by_id.end() ? nullptr : &m_rules[found->second];
}

std::vector<NetRule const*> RuleSet::all() const
{
    std::vector<NetRule const*> out;
    out.reserve(m_live);
    for (std::size_t i = 0; i < m_rules.size(); ++i) {
        if (!m_dead[i])
            out.push_back(&m_rules[i]);
    }
    return out;
}

void RuleSet::matching(NetRequest const& request, std::function<void(NetRule const&)> const& found) const
{
    if (m_live == 0)
        return;
    std::vector<std::uint32_t> candidates(m_untokened);
    if (!m_by_token.empty()) {
        std::string const& url = request.url_lower;
        std::size_t i = 0;
        while (i < url.size()) {
            if (!is_token_char(url[i])) {
                ++i;
                continue;
            }
            std::size_t const start = i;
            while (i < url.size() && is_token_char(url[i]))
                ++i;
            if (auto const filed = m_by_token.find(url.substr(start, i - start)); filed != m_by_token.end())
                candidates.insert(candidates.end(), filed->second.begin(), filed->second.end());
        }
    }
    if (!m_by_host.empty()) {
        std::string_view host = request.host;
        while (!host.empty()) {
            if (auto const filed = m_by_host.find(std::string(host)); filed != m_by_host.end())
                candidates.insert(candidates.end(), filed->second.begin(), filed->second.end());
            std::size_t const dot = host.find('.');
            if (dot == std::string_view::npos)
                break;
            host.remove_prefix(dot + 1);
        }
    }
    std::sort(candidates.begin(), candidates.end());
    candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
    for (std::uint32_t const at : candidates) {
        if (!m_dead[at] && m_rules[at].matches(request))
            found(m_rules[at]);
    }
}

}
