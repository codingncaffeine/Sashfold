#include "net/HttpAuth.h"

#include "core/Base64.h"
#include "crypto/Md5.h"
#include "crypto/Sha2.h"
#include "net/Filters.h"
#include "platform/Random.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <span>

namespace sashfold::net {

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

bool is_token_character(char const c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
        || std::string_view("!#$%&'*+-.^_`|~").find(c) != std::string_view::npos;
}

bool is_token68_character(char const c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
        || std::string_view("-._~+/").find(c) != std::string_view::npos;
}

std::span<std::uint8_t const> bytes_of(std::string_view text)
{
    return { reinterpret_cast<std::uint8_t const*>(text.data()), text.size() };
}

template <typename Digest>
std::string hex(Digest const& digest)
{
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    for (std::uint8_t const byte : digest) {
        out.push_back(digits[byte >> 4]);
        out.push_back(digits[byte & 15]);
    }
    return out;
}

enum class Hash : std::uint8_t { Md5, Sha256 };

// The hash a challenge names, and whether it is one of a session; nothing
// for one that is not known here.
struct Algorithm {
    Hash hash = Hash::Md5;
    bool session = false;
};
std::optional<Algorithm> algorithm_of(HttpChallenge const& challenge)
{
    std::string const* const named = challenge.parameter("algorithm");
    if (!named)
        return Algorithm {};
    std::string const name = lowered(*named);
    if (name == "md5")
        return Algorithm { Hash::Md5, false };
    if (name == "md5-sess")
        return Algorithm { Hash::Md5, true };
    if (name == "sha-256")
        return Algorithm { Hash::Sha256, false };
    if (name == "sha-256-sess")
        return Algorithm { Hash::Sha256, true };
    return std::nullopt;
}

// Which protection of those it offers is taken: "auth", else "auth-int";
// empty for a challenge that names none (as servers of RFC 2069 do), and
// nothing for one that offers only what is not known.
std::optional<std::string> protection_of(HttpChallenge const& challenge)
{
    std::string const* const offered = challenge.parameter("qop");
    if (!offered)
        return std::string();
    bool whole = false;
    std::string const list = lowered(*offered);
    for (std::size_t at = 0; at < list.size();) {
        std::size_t const end = std::min(list.find_first_of(", \t", at), list.size());
        std::string_view const one = std::string_view(list).substr(at, end - at);
        if (one == "auth")
            return "auth";
        whole = whole || one == "auth-int";
        at = end + 1;
    }
    return whole ? std::optional<std::string>("auth-int") : std::nullopt;
}

// How strong an answer to it is; 0 for one that cannot be answered.
int strength(HttpChallenge const& challenge)
{
    if (challenge.scheme == "basic")
        return 1;
    if (challenge.scheme != "digest" || !challenge.parameter("nonce") || !challenge.parameter("realm") || !protection_of(challenge))
        return 0;
    std::optional<Algorithm> const algorithm = algorithm_of(challenge);
    return !algorithm ? 0 : algorithm->hash == Hash::Md5 ? 2 : 3;
}

std::string in_quotes(std::string_view text)
{
    std::string out = "\"";
    for (char const c : text) {
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F) // nothing that would end the field
            continue;
        if (c == '"' || c == '\\')
            out.push_back('\\');
        out.push_back(c);
    }
    return out + "\"";
}

// The folder an address is in, up to and with its last slash.
std::string folder_of(Url const& url)
{
    std::string const path = url.serialize_path();
    std::size_t const slash = path.rfind('/');
    return slash == std::string::npos ? std::string("/") : path.substr(0, slash + 1);
}

// The origin a user name is good for: a socket's is that of the page's
// address it would be.
std::string origin_of(Url const& url)
{
    Url page = url;
    page.scheme = url.scheme == "ws" ? "http" : url.scheme == "wss" ? "https" : url.scheme;
    return page.serialize_origin();
}

std::string percent_decoded(std::string_view text)
{
    auto const digit = [](char const c) {
        return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
    };
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '%' && i + 2 < text.size() && digit(text[i + 1]) >= 0 && digit(text[i + 2]) >= 0) {
            out.push_back(static_cast<char>(digit(text[i + 1]) * 16 + digit(text[i + 2])));
            i += 2;
        } else {
            out.push_back(text[i]);
        }
    }
    return out;
}

bool is_utf8(std::string_view bytes)
{
    for (std::size_t i = 0; i < bytes.size();) {
        auto const lead = static_cast<unsigned char>(bytes[i]);
        std::size_t const more = lead < 0x80 ? 0 : lead >= 0xC2 && lead < 0xE0 ? 1 : lead >= 0xE0 && lead < 0xF0 ? 2 : lead >= 0xF0 && lead < 0xF5 ? 3 : 4;
        if (more == 4 || more >= bytes.size() - i)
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

std::int64_t unix_seconds()
{
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

constexpr std::size_t most_entries = 200;
constexpr std::size_t most_folders = 16;
constexpr std::size_t most_nonces = 1024;
constexpr int most_turns = 20;

}

std::string const* HttpChallenge::parameter(std::string_view name) const
{
    for (auto const& [key, value] : parameters) {
        if (key == name)
            return &value;
    }
    return nullptr;
}

std::string HttpChallenge::realm() const
{
    std::string const* const named = parameter("realm");
    return named ? *named : std::string();
}

std::vector<HttpChallenge> parse_challenges(std::string_view field)
{
    std::vector<HttpChallenge> out;
    std::size_t at = 0;
    auto const skip_space = [&] {
        while (at < field.size() && (field[at] == ' ' || field[at] == '\t'))
            ++at;
    };
    auto const token = [&] {
        std::size_t const from = at;
        while (at < field.size() && is_token_character(field[at]))
            ++at;
        return field.substr(from, at - from);
    };
    while (true) {
        while (at < field.size() && (field[at] == ' ' || field[at] == '\t' || field[at] == ','))
            ++at;
        if (at >= field.size())
            return out;
        std::string_view const word = token();
        if (word.empty()) { // nothing a field may hold there: it is passed over
            ++at;
            continue;
        }
        bool const spaced = at < field.size() && (field[at] == ' ' || field[at] == '\t');
        skip_space();
        if (at < field.size() && field[at] == '=' && !out.empty()) {
            ++at;
            skip_space();
            std::string value;
            if (at < field.size() && field[at] == '"') {
                for (++at; at < field.size() && field[at] != '"'; ++at) {
                    if (field[at] == '\\' && at + 1 < field.size())
                        ++at;
                    value.push_back(field[at]);
                }
                ++at;
            } else {
                // (Read as far as the next comma: some servers leave the
                // quotes off a value that needs them.)
                std::size_t const end = std::min(field.find(',', at), field.size());
                std::string_view plain = field.substr(at, end - at);
                while (!plain.empty() && (plain.back() == ' ' || plain.back() == '\t'))
                    plain.remove_suffix(1);
                value = std::string(plain);
                at = end;
            }
            // (The first of two that share a name is the one that counts.)
            if (std::string const name = lowered(word); !out.back().parameter(name))
                out.back().parameters.emplace_back(name, std::move(value));
            continue;
        }
        HttpChallenge challenge;
        challenge.scheme = lowered(word);
        if (spaced) {
            std::size_t end = at;
            while (end < field.size() && is_token68_character(field[end]))
                ++end;
            while (end < field.size() && field[end] == '=')
                ++end;
            std::size_t next = end;
            while (next < field.size() && (field[next] == ' ' || field[next] == '\t'))
                ++next;
            if (end > at && (next >= field.size() || field[next] == ',')) {
                challenge.token = std::string(field.substr(at, end - at));
                at = next;
            }
        }
        out.push_back(std::move(challenge));
    }
}

std::optional<HttpChallenge> challenge_to_answer(std::vector<Header> const& headers)
{
    std::optional<HttpChallenge> chosen;
    for (std::string const& field : header_values(headers, "www-authenticate")) {
        for (HttpChallenge& one : parse_challenges(field)) {
            if (strength(one) > (chosen ? strength(*chosen) : 0))
                chosen = std::move(one);
        }
    }
    return chosen;
}

std::string readable_realm(std::string_view realm)
{
    if (is_utf8(realm))
        return std::string(realm);
    std::string out;
    for (char const c : realm) {
        auto const byte = static_cast<unsigned char>(c);
        if (byte < 0x80) {
            out.push_back(c);
        } else {
            out.push_back(static_cast<char>(0xC0 | (byte >> 6)));
            out.push_back(static_cast<char>(0x80 | (byte & 0x3F)));
        }
    }
    return out;
}

std::string basic_answer(Credentials const& credentials)
{
    return "Basic " + base64_encode(bytes_of(credentials.username + ":" + credentials.password));
}

std::string digest_answer(HttpChallenge const& challenge, Credentials const& credentials, DigestOver const& over)
{
    Algorithm const algorithm = algorithm_of(challenge).value_or(Algorithm {});
    std::string const protection = protection_of(challenge).value_or(std::string());
    auto const hashed_bytes = [&](std::span<std::uint8_t const> bytes) {
        return algorithm.hash == Hash::Md5 ? hex(crypto::Md5::hash(bytes)) : hex(crypto::Sha256::hash(bytes));
    };
    auto const hashed = [&](std::string const& text) { return hashed_bytes(bytes_of(text)); };
    std::string const realm = challenge.realm();
    std::string const* const nonce_given = challenge.parameter("nonce");
    std::string const nonce = nonce_given ? *nonce_given : std::string();
    std::string const cnonce(over.cnonce);
    char count[16];
    std::snprintf(count, sizeof count, "%08x", static_cast<unsigned>(over.count));

    std::string secret = hashed(credentials.username + ":" + realm + ":" + credentials.password);
    if (algorithm.session)
        secret = hashed(secret + ":" + nonce + ":" + cnonce);
    std::string request = std::string(over.method) + ":" + std::string(over.target);
    if (protection == "auth-int")
        request += ":" + hashed_bytes(over.body ? std::span<std::uint8_t const>(*over.body) : std::span<std::uint8_t const>());
    std::string const response = protection.empty()
        ? hashed(secret + ":" + nonce + ":" + hashed(request))
        : hashed(secret + ":" + nonce + ":" + count + ":" + cnonce + ":" + protection + ":" + hashed(request));

    std::string const* const hides_name = challenge.parameter("userhash");
    bool const hidden = hides_name && lowered(*hides_name) == "true";
    std::string out = "Digest username=" + in_quotes(hidden ? hashed(credentials.username + ":" + realm) : credentials.username)
        + ", realm=" + in_quotes(realm) + ", nonce=" + in_quotes(nonce) + ", uri=" + in_quotes(over.target);
    if (std::string const* const named = challenge.parameter("algorithm"))
        out += ", algorithm=" + *named;
    out += ", response=\"" + response + "\"";
    if (std::string const* const opaque = challenge.parameter("opaque"))
        out += ", opaque=" + in_quotes(*opaque);
    if (!protection.empty())
        out += ", qop=" + protection + ", nc=" + count;
    if (!protection.empty() || algorithm.session)
        out += ", cnonce=" + in_quotes(cnonce);
    if (hidden)
        out += ", userhash=true";
    return out;
}

SignIns::Entry const* SignIns::find(std::string_view within, std::string const& origin, HttpChallenge const& challenge) const
{
    std::string const realm = challenge.realm();
    for (Entry const& entry : m_entries) {
        if (entry.origin == origin && entry.within == within && entry.kept.challenge.scheme == challenge.scheme
            && entry.kept.challenge.realm() == realm)
            return &entry;
    }
    return nullptr;
}

std::optional<SignIns::Kept> SignIns::ahead(std::string_view within, Url const& url) const
{
    std::string const origin = origin_of(url);
    std::string const folder = folder_of(url);
    std::lock_guard<std::mutex> const lock(m_mutex);
    Entry const* closest = nullptr;
    std::size_t length = 0;
    for (Entry const& entry : m_entries) {
        if (entry.origin != origin || entry.within != within)
            continue;
        for (std::string const& known : entry.folders) {
            if (known.size() > length && folder.starts_with(known)) {
                closest = &entry;
                length = known.size();
            }
        }
    }
    return closest ? std::optional(closest->kept) : std::nullopt;
}

std::optional<SignIns::Kept> SignIns::known(std::string_view within, Url const& url, HttpChallenge const& challenge) const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    Entry const* const entry = find(within, origin_of(url), challenge);
    return entry ? std::optional(entry->kept) : std::nullopt;
}

void SignIns::remember(std::string_view within, Url const& url, HttpChallenge const& challenge, Credentials const& credentials)
{
    std::string const origin = origin_of(url);
    std::string const folder = folder_of(url);
    std::lock_guard<std::mutex> const lock(m_mutex);
    Entry entry;
    if (Entry const* const had = find(within, origin, challenge)) {
        entry = *had;
        m_entries.erase(m_entries.begin() + (had - m_entries.data()));
    } else {
        entry.within = within;
        entry.origin = origin;
        entry.host = url.host;
    }
    entry.kept = { challenge, credentials };
    entry.at = unix_seconds();
    if (std::none_of(entry.folders.begin(), entry.folders.end(), [&](std::string const& known) { return folder.starts_with(known); })) {
        std::erase_if(entry.folders, [&](std::string const& known) { return known.starts_with(folder); });
        if (entry.folders.size() >= most_folders)
            entry.folders.erase(entry.folders.begin());
        entry.folders.push_back(folder);
    }
    if (m_entries.size() >= most_entries)
        m_entries.erase(m_entries.begin());
    m_entries.push_back(std::move(entry));
}

void SignIns::forget(std::string_view within, Url const& url, HttpChallenge const& challenge, Credentials const& refused)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    if (Entry const* const entry = find(within, origin_of(url), challenge); entry && entry->kept.credentials == refused)
        m_entries.erase(m_entries.begin() + (entry - m_entries.data()));
}

std::uint32_t SignIns::next_count(std::string const& nonce)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    // (A server that sees a count again says its nonce is stale, and gives
    // another.)
    if (m_counts.size() >= most_nonces && !m_counts.contains(nonce))
        m_counts.clear();
    return ++m_counts[nonce];
}

std::size_t SignIns::clear_since(std::int64_t since)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return std::erase_if(m_entries, [since](Entry const& entry) { return entry.at >= since; });
}

std::size_t SignIns::clear_host(std::string_view host)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return std::erase_if(m_entries, [host](Entry const& entry) { return entry.host == host; });
}

// Empty where the page's site is the one the address is on.
std::string SignInTry::within(Url const& url) const
{
    return m_ways.page_site == registrable_domain(url.host) ? std::string() : m_ways.page_site;
}

std::optional<SignInTry::Sent> SignInTry::authorization(Url const& url, std::string_view method, std::string_view target,
    std::vector<std::uint8_t> const* body)
{
    if (!m_ways.kept)
        return std::nullopt;
    if (std::string address = url.serialize(true); address != m_url) {
        m_url = std::move(address);
        m_asked_for = false;
        m_own_tried = false;
        m_sending.reset();
        // An address that brings a user name of its own is asked for without
        // one first: only the server's challenge says what it is for.
        if (url.username.empty() && url.password.empty())
            m_sending = m_ways.kept->ahead(within(url), url);
    }
    if (!m_sending)
        return std::nullopt;
    if (m_sending->challenge.scheme == "basic")
        return Sent { basic_answer(m_sending->credentials), m_asked_for };
    std::uint8_t random[16];
    platform::fill_random(random);
    std::string const cnonce = hex(random);
    std::string const* const nonce = m_sending->challenge.parameter("nonce");
    DigestOver const over { method, target, body, cnonce, m_ways.kept->next_count(nonce ? *nonce : std::string()) };
    return Sent { digest_answer(m_sending->challenge, m_sending->credentials, over), m_asked_for };
}

SignInTry::Next SignInTry::challenged(Url const& url, ResponseHead const& head, std::string& refusal)
{
    if (!m_ways.kept || ++m_turns > most_turns)
        return Next::Stays;
    std::optional<HttpChallenge> const challenge = challenge_to_answer(head.headers);
    if (!challenge)
        return Next::Stays;
    auto const send = [&](Credentials const& credentials) {
        m_ways.kept->remember(within(url), url, *challenge, credentials);
        m_sending = SignIns::Kept { *challenge, credentials };
        m_asked_for = true;
        return Next::Again;
    };
    std::optional<Credentials> refused;
    if (m_sending && m_sending->challenge.scheme == challenge->scheme && m_sending->challenge.realm() == challenge->realm()) {
        // Only the server's nonce was too old: the same again, with the new.
        std::string const* const stale = challenge->parameter("stale");
        if (stale && lowered(*stale) == "true")
            return send(m_sending->credentials);
        refused = m_sending->credentials;
        m_ways.kept->forget(within(url), url, *challenge, *refused);
    }
    m_sending.reset();
    if (!m_own_tried && (!url.username.empty() || !url.password.empty())) {
        m_own_tried = true;
        Credentials const own { percent_decoded(url.username), percent_decoded(url.password) };
        if (own != refused)
            return send(own);
    }
    // What was signed in with to the same realm meanwhile, or in another
    // folder.
    if (std::optional<SignIns::Kept> const known = m_ways.kept->known(within(url), url, *challenge); known && known->credentials != refused)
        return send(known->credentials);
    if (!m_ways.ask)
        return Next::Stays;
    SignInAnswer answer = m_ways.ask(SignInQuestion { url, *challenge, head, refused });
    if (answer.refusal) {
        refusal = std::move(*answer.refusal);
        return Next::Refused;
    }
    return answer.credentials ? send(*answer.credentials) : Next::Stays;
}

}
