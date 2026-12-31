#include "ui/SiteRules.h"

#include "platform/Random.h"

#include "core/Json.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <optional>

namespace sashfold::ui {

namespace {

std::string lowered(std::string_view text)
{
    std::string out(text);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

std::string quoted(std::string_view text)
{
    std::string out = "\"";
    for (char const ch : text) {
        auto const c = static_cast<unsigned char>(ch);
        if (c == '"')
            out += "\\\"";
        else if (c == '\\')
            out += "\\\\";
        else if (c < 0x20) {
            char buffer[8];
            std::snprintf(buffer, sizeof buffer, "\\u%04x", static_cast<unsigned>(c));
            out += buffer;
        } else {
            out += ch;
        }
    }
    return out + "\"";
}

bool known_permission(std::string_view name)
{
    std::vector<SiteRules::Permission> const& all = SiteRules::permissions();
    return std::any_of(all.begin(), all.end(), [name](SiteRules::Permission const& one) { return one.name == name; });
}

// The four numbers of a dotted address; nothing for anything else.
std::optional<std::array<int, 4>> ipv4_of(std::string_view host)
{
    std::array<int, 4> parts {};
    std::size_t part = 0;
    int digits = 0;
    int value = 0;
    for (char const c : host) {
        if (c >= '0' && c <= '9') {
            value = value * 10 + (c - '0');
            if (++digits > 3 || value > 255)
                return std::nullopt;
        } else if (c == '.' && digits > 0 && part < 3) {
            parts[part++] = value;
            value = 0;
            digits = 0;
        } else {
            return std::nullopt;
        }
    }
    if (part != 3 || digits == 0)
        return std::nullopt;
    parts[3] = value;
    return parts;
}

bool is_hex_text(std::string_view text)
{
    return !text.empty() && std::all_of(text.begin(), text.end(), [](char const c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

}

bool is_local_host(std::string_view host_as_written)
{
    std::string host = lowered(host_as_written);
    if (!host.empty() && host.back() == '.')
        host.pop_back();
    if (host.empty())
        return true;
    if (host == "localhost" || host.ends_with(".localhost") || host.ends_with(".local") || host.ends_with(".internal")
        || host.ends_with(".home.arpa") || host.ends_with(".lan"))
        return true;
    // An IPv6 address, as a URL writes one: loopback, link-local, unique local.
    if (host.front() == '[' || host.find(':') != std::string::npos) {
        std::string_view inner = host;
        if (!inner.empty() && inner.front() == '[')
            inner.remove_prefix(1);
        if (!inner.empty() && inner.back() == ']')
            inner.remove_suffix(1);
        return inner == "::1" || inner.starts_with("fe8") || inner.starts_with("fe9") || inner.starts_with("fea") || inner.starts_with("feb")
            || inner.starts_with("fc") || inner.starts_with("fd");
    }
    if (std::optional<std::array<int, 4>> const ip = ipv4_of(host)) {
        std::array<int, 4> const& a = *ip;
        return a[0] == 127 || a[0] == 10 || (a[0] == 172 && a[1] >= 16 && a[1] <= 31) || (a[0] == 192 && a[1] == 168)
            || (a[0] == 169 && a[1] == 254) || a[0] == 0;
    }
    // A name with no dot is a machine of the reader's own network.
    return host.find('.') == std::string::npos;
}

void SiteRules::allow_plain_http(std::string_view host)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    m_plain_http.insert(lowered(host));
}

bool SiteRules::plain_http_allowed(std::string_view host) const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return m_plain_http.contains(lowered(host));
}

bool SiteRules::forget_plain_http(std::string_view host)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return m_plain_http.erase(lowered(host)) > 0;
}

std::vector<std::string> SiteRules::plain_http_hosts() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return std::vector<std::string>(m_plain_http.begin(), m_plain_http.end());
}

std::vector<SiteRules::Permission> const& SiteRules::permissions()
{
    static std::vector<Permission> const all = {
        { "camera", "Camera", "The site asks before it may use one.", true },
        { "microphone", "Microphone", "The site asks before it may use one.", true },
        { "popups", "Pop-ups", "A window opens only when you have just pressed something on the page." },
        { "autoplay", "Sound that starts by itself", "A video or a sound starts by itself only when it is silent." },
    };
    return all;
}

SiteRules::Answer SiteRules::answer(std::string_view permission, std::string_view origin) const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    auto const found = m_answers.find({ std::string(origin), std::string(permission) });
    return found == m_answers.end() ? Answer::Unsaid : found->second;
}

bool SiteRules::set_answer(std::string_view permission, std::string_view origin, Answer answer)
{
    if (!known_permission(permission) || origin.empty() || origin.size() > 300)
        return false;
    std::lock_guard<std::mutex> const lock(m_mutex);
    std::pair<std::string, std::string> const key { std::string(origin), std::string(permission) };
    auto const found = m_answers.find(key);
    if (answer == Answer::Unsaid) {
        if (found == m_answers.end())
            return true;
        m_answers.erase(found);
    } else {
        if (found != m_answers.end() && found->second == answer)
            return true;
        m_answers[key] = answer;
    }
    ++m_permission_changes;
    return true;
}

std::vector<SiteRules::Said> SiteRules::said() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    std::vector<Said> out;
    for (auto const& [key, answer] : m_answers)
        out.push_back({ key.first, key.second, answer });
    return out;
}

std::size_t SiteRules::forget_site(std::string_view origin)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    std::size_t const gone = std::erase_if(m_answers, [origin](auto const& one) { return one.first.first == origin; });
    if (gone > 0)
        ++m_permission_changes;
    return gone;
}

std::string SiteRules::permissions_json() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    std::string out = "{\n  \"version\": 1,\n  \"sites\": [";
    bool first = true;
    for (auto const& [key, answer] : m_answers) {
        out += std::string(first ? "\n" : ",\n") + "    { \"site\": " + quoted(key.first) + ", \"permission\": " + quoted(key.second)
            + ", \"answer\": " + (answer == Answer::Allow ? "\"allow\"" : "\"block\"") + " }";
        first = false;
    }
    return out + (first ? "]\n}\n" : "\n  ]\n}\n");
}

bool SiteRules::restore_permissions(std::string_view json)
{
    std::optional<JsonValue> const root = JsonValue::parse(json);
    if (!root || !root->is_object())
        return false;
    JsonValue const* const sites = root->get("sites");
    if (!sites || !sites->is_array())
        return false;
    std::map<std::pair<std::string, std::string>, Answer> read;
    for (JsonValue const& one : sites->as_array()) {
        JsonValue const* const site = one.get("site");
        JsonValue const* const permission = one.get("permission");
        JsonValue const* const answer = one.get("answer");
        if (!site || !site->is_string() || !permission || !permission->is_string() || !answer || !answer->is_string())
            continue;
        if (!known_permission(permission->as_string()) || site->as_string().empty() || site->as_string().size() > 300)
            continue;
        if (answer->as_string() == "allow")
            read[{ site->as_string(), permission->as_string() }] = Answer::Allow;
        else if (answer->as_string() == "block")
            read[{ site->as_string(), permission->as_string() }] = Answer::Block;
    }
    std::lock_guard<std::mutex> const lock(m_mutex);
    if (read != m_answers) {
        m_answers = std::move(read);
        ++m_permission_changes;
    }
    return true;
}

std::uint64_t SiteRules::permissions_changes() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return m_permission_changes;
}

std::string SiteRules::capture_secret(std::string_view origin, std::int64_t now)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    if (auto const found = m_capture_secrets.find(origin); found != m_capture_secrets.end())
        return found->second.first;
    std::array<std::uint8_t, 32> bytes {};
    platform::fill_random(bytes);
    std::string secret;
    for (std::uint8_t const byte : bytes) {
        secret += "0123456789abcdef"[byte >> 4];
        secret += "0123456789abcdef"[byte & 15];
    }
    m_capture_secrets.emplace(std::string(origin), std::pair(secret, now));
    ++m_capture_secret_changes;
    return secret;
}

std::size_t SiteRules::forget_capture_secrets(std::int64_t since, std::string_view origin)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    std::size_t const gone = std::erase_if(m_capture_secrets,
        [since, origin](auto const& one) { return one.second.second >= since && (origin.empty() || one.first == origin); });
    if (gone > 0)
        ++m_capture_secret_changes;
    return gone;
}

std::string SiteRules::capture_secrets_json() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    std::string out = "{\n  \"version\": 1,\n  \"sites\": [";
    bool first = true;
    for (auto const& [origin, secret] : m_capture_secrets) {
        out += std::string(first ? "\n" : ",\n") + "    { \"site\": " + quoted(origin) + ", \"secret\": " + quoted(secret.first)
            + ", \"made\": " + std::to_string(secret.second) + " }";
        first = false;
    }
    return out + (first ? "]\n}\n" : "\n  ]\n}\n");
}

bool SiteRules::restore_capture_secrets(std::string_view json)
{
    std::optional<JsonValue> const root = JsonValue::parse(json);
    JsonValue const* const sites = root && root->is_object() ? root->get("sites") : nullptr;
    if (!sites || !sites->is_array())
        return false;
    std::lock_guard<std::mutex> const lock(m_mutex);
    m_capture_secrets.clear();
    for (JsonValue const& one : sites->as_array()) {
        JsonValue const* const site = one.get("site");
        JsonValue const* const secret = one.get("secret");
        JsonValue const* const made = one.get("made");
        if (site && site->is_string() && !site->as_string().empty() && secret && secret->is_string() && secret->as_string().size() == 64 && made && made->is_number())
            m_capture_secrets[site->as_string()] = { secret->as_string(), static_cast<std::int64_t>(made->as_number()) };
    }
    return true;
}

std::uint64_t SiteRules::capture_secrets_changes() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return m_capture_secret_changes;
}

void SiteRules::note_certificate(std::string_view host, std::string_view sha256_hex)
{
    std::pair<std::string, std::string> entry { lowered(host), lowered(sha256_hex) };
    if (entry.first.empty() || !is_hex_text(entry.second))
        return;
    std::lock_guard<std::mutex> const lock(m_mutex);
    if (std::find(m_certificates.begin(), m_certificates.end(), entry) != m_certificates.end())
        return;
    m_certificates.push_back(std::move(entry));
    ++m_certificate_changes;
}

bool SiteRules::forget_certificate(std::string_view host)
{
    std::string const wanted = lowered(host);
    std::lock_guard<std::mutex> const lock(m_mutex);
    std::size_t const gone = std::erase_if(m_certificates, [&wanted](auto const& one) { return one.first == wanted; });
    if (gone > 0)
        ++m_certificate_changes;
    return gone > 0;
}

std::vector<std::pair<std::string, std::string>> SiteRules::certificates() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return m_certificates;
}

std::string SiteRules::certificates_json() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    std::string out = "{\n  \"version\": 1,\n  \"exceptions\": [";
    bool first = true;
    for (auto const& [host, sha256] : m_certificates) {
        out += std::string(first ? "\n" : ",\n") + "    { \"host\": " + quoted(host) + ", \"sha256\": " + quoted(sha256) + " }";
        first = false;
    }
    return out + (first ? "]\n}\n" : "\n  ]\n}\n");
}

bool SiteRules::restore_certificates(std::string_view json)
{
    std::optional<JsonValue> const root = JsonValue::parse(json);
    if (!root || !root->is_object())
        return false;
    JsonValue const* const exceptions = root->get("exceptions");
    if (!exceptions || !exceptions->is_array())
        return false;
    std::vector<std::pair<std::string, std::string>> read;
    for (JsonValue const& one : exceptions->as_array()) {
        JsonValue const* const host = one.get("host");
        JsonValue const* const sha256 = one.get("sha256");
        if (!host || !host->is_string() || !sha256 || !sha256->is_string())
            continue;
        std::pair<std::string, std::string> entry { lowered(host->as_string()), lowered(sha256->as_string()) };
        if (entry.first.empty() || entry.first.size() > 300 || entry.second.size() != 64 || !is_hex_text(entry.second))
            continue;
        if (std::find(read.begin(), read.end(), entry) == read.end())
            read.push_back(std::move(entry));
    }
    std::lock_guard<std::mutex> const lock(m_mutex);
    if (read != m_certificates) {
        m_certificates = std::move(read);
        ++m_certificate_changes;
    }
    return true;
}

std::uint64_t SiteRules::certificates_changes() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return m_certificate_changes;
}

}
