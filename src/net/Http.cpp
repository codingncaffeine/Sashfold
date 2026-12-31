#include "net/Http.h"
#include "net/Stopper.h"

#include "core/Ascii.h"
#include "core/Brotli.h"
#include "core/Inflate.h"
#include "net/Cache.h"
#include "net/Connections.h"
#include "net/Cookies.h"
#include "net/DataUrl.h"
#include "net/Hsts.h"
#include "net/Http2Session.h"
#include "net/HttpAuth.h"
#include "platform/Tls.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <limits>
#include <memory>
#include <mutex>
#include <utility>
#include <variant>

namespace sashfold::net {

namespace {

// The proxies a fetch goes through, the likeliest first: one direct entry
// for none, and for a fetch that is to go straight to its server.
std::vector<ProxyServer> route_for(FetchOptions const& options, Url const& url)
{
    if (options.direct)
        return std::vector<ProxyServer>(1);
    return proxies_for(url);
}

constexpr std::size_t receive_chunk = 64 * 1024;

std::int64_t unix_now()
{
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// Buffered reader over the read callback: line- and byte-oriented access.
class ResponseReader {
public:
    explicit ResponseReader(std::function<std::ptrdiff_t(std::uint8_t*, std::size_t)> const& read)
        : m_read(read)
    {
    }

    // Reads until CRLF (tolerating bare LF); nullopt on error/EOF-before-line.
    std::optional<std::string> read_line(std::size_t max_length = 64 * 1024)
    {
        std::string line;
        while (line.size() < max_length) {
            std::optional<std::uint8_t> const byte = next_byte();
            if (!byte)
                return std::nullopt;
            if (*byte == '\n') {
                if (!line.empty() && line.back() == '\r')
                    line.pop_back();
                return line;
            }
            line += static_cast<char>(*byte);
        }
        return std::nullopt;
    }

    bool read_exact(std::vector<std::uint8_t>& out, std::size_t count)
    {
        while (count > 0) {
            if (m_position < m_buffer.size()) {
                std::size_t const take = std::min(count, m_buffer.size() - m_position);
                if (sink) {
                    if (!sink->write(m_buffer.data() + m_position, take))
                        return false;
                } else {
                    out.insert(out.end(), m_buffer.begin() + static_cast<std::ptrdiff_t>(m_position),
                        m_buffer.begin() + static_cast<std::ptrdiff_t>(m_position + take));
                }
                if (tap)
                    tap->append(m_buffer.data() + m_position, take);
                m_position += take;
                count -= take;
                continue;
            }
            if (!refill())
                return false;
        }
        return true;
    }

    // Told the body's bytes as they are read, once the headers are.
    BodyTap* tap = nullptr;
    // Handed the body's bytes in place of the caller's buffer, once it has
    // accepted the response.
    BodySink* sink = nullptr;

    // Bytes received but not consumed — past the end of a delimited body,
    // they belong to nothing we asked for.
    std::size_t buffered() const { return m_buffer.size() - m_position; }

    // Reads until the peer closes, appending to out (cap enforced).
    bool read_to_close(std::vector<std::uint8_t>& out, std::size_t max_total)
    {
        while (true) {
            if (m_position < m_buffer.size()) {
                std::size_t const take = m_buffer.size() - m_position;
                if (sink) {
                    if (!sink->write(m_buffer.data() + m_position, take))
                        return false;
                } else {
                    if (out.size() + take > max_total)
                        return false;
                    out.insert(out.end(), m_buffer.begin() + static_cast<std::ptrdiff_t>(m_position),
                        m_buffer.end());
                }
                if (tap)
                    tap->append(m_buffer.data() + m_position, take);
                m_position = m_buffer.size();
            }
            if (m_closed)
                return true;
            if (!refill() && !m_closed)
                return false;
        }
    }

private:
    std::optional<std::uint8_t> next_byte()
    {
        if (m_position >= m_buffer.size() && !refill())
            return std::nullopt;
        if (m_position >= m_buffer.size())
            return std::nullopt;
        return m_buffer[m_position++];
    }

    bool refill()
    {
        if (m_closed)
            return false;
        m_buffer.resize(receive_chunk);
        m_position = 0;
        std::ptrdiff_t const received = m_read(m_buffer.data(), m_buffer.size());
        if (received < 0) {
            m_buffer.clear();
            return false;
        }
        if (received == 0) {
            m_buffer.clear();
            m_closed = true;
            return false;
        }
        m_buffer.resize(static_cast<std::size_t>(received));
        return true;
    }

    std::function<std::ptrdiff_t(std::uint8_t*, std::size_t)> const& m_read;
    std::vector<std::uint8_t> m_buffer;
    std::size_t m_position = 0;
    bool m_closed = false;
};

std::string_view trim_ows(std::string_view text)
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t'))
        text.remove_suffix(1);
    return text;
}

} // namespace

std::string const* find_header(std::vector<Header> const& headers, std::string_view name)
{
    for (Header const& header : headers) {
        if (ascii_ci_equals(header.name, name))
            return &header.value;
    }
    return nullptr;
}

std::vector<std::string> header_values(std::vector<Header> const& headers, std::string_view name)
{
    std::vector<std::string> values;
    for (Header const& header : headers) {
        if (ascii_ci_equals(header.name, name))
            values.push_back(header.value);
    }
    return values;
}

std::string joined_header(std::vector<Header> const& headers, std::string_view name)
{
    std::string joined;
    for (std::string const& value : header_values(headers, name)) {
        if (!joined.empty())
            joined += ", ";
        joined += value;
    }
    return joined;
}

namespace {

std::mutex languages_mutex;
std::vector<std::string>& languages_held()
{
    static std::vector<std::string> held { "en-US", "en" };
    return held;
}

}

void set_languages(std::vector<std::string> languages)
{
    if (languages.empty())
        languages = { "en-US", "en" };
    std::lock_guard<std::mutex> const lock(languages_mutex);
    languages_held() = std::move(languages);
}

std::vector<std::string> languages()
{
    std::lock_guard<std::mutex> const lock(languages_mutex);
    return languages_held();
}

std::string accept_language()
{
    // navigator.languages answers with the same list (Window.cpp); the two
    // agree. Each tag after the first is a step less preferred, the steps
    // even over the list: two are "en-US,en;q=0.5".
    std::vector<std::string> const tags = languages();
    std::string header;
    for (std::size_t i = 0; i < tags.size(); ++i) {
        if (i == 0) {
            header = tags[i];
            continue;
        }
        int const tenths = std::max(1, static_cast<int>((10.0 * static_cast<double>(tags.size() - i)) / static_cast<double>(tags.size()) + 0.5));
        header += "," + tags[i] + ";q=0." + std::to_string(std::min(9, tenths));
    }
    return header;
}

std::vector<std::string> parse_language_list(std::string_view text)
{
    std::vector<std::string> tags;
    std::string tag;
    auto const take = [&] {
        // A language tag (BCP 47): letters and digits in runs of one to
        // eight, hyphens between, a language of two or three letters first.
        bool shaped = tag.size() >= 2 && tag.size() <= 35 && tag.front() != '-' && tag.back() != '-' && tag.find("--") == std::string::npos;
        std::size_t const first = tag.find('-');
        std::size_t const language = first == std::string::npos ? tag.size() : first;
        shaped = shaped && (language == 2 || language == 3);
        for (std::size_t i = 0; shaped && i < tag.size(); ++i) {
            auto const c = static_cast<unsigned char>(tag[i]);
            shaped = i < language ? is_ascii_alpha(c) : (is_ascii_alphanumeric(c) || c == '-');
        }
        if (shaped && tags.size() < 10 && std::find(tags.begin(), tags.end(), tag) == tags.end())
            tags.push_back(tag);
        tag.clear();
    };
    for (char const c : text) {
        if (c == ',' || c == ';' || c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            if (!tag.empty())
                take();
        } else {
            tag += c == '_' ? '-' : c;
        }
    }
    if (!tag.empty())
        take();
    return tags;
}

std::vector<std::string> languages_for_locale(std::string_view locale)
{
    locale = locale.substr(0, locale.find_first_of(".@"));
    std::string list(locale);
    if (std::size_t const region = locale.find('_'); region != std::string_view::npos)
        list += "," + std::string(locale.substr(0, region));
    std::vector<std::string> tags = locale == "C" || locale == "POSIX" ? std::vector<std::string>() : parse_language_list(list);
    for (std::string_view const fallback : { "en-US", "en" }) {
        if (std::find(tags.begin(), tags.end(), fallback) == tags.end())
            tags.emplace_back(fallback);
    }
    return tags;
}

std::string_view user_agent()
{
    // A string of the user's own choosing when SASHFOLD_USER_AGENT is set, as
    // every browser allows (Chrome's --user-agent, Firefox's override pref);
    // navigator.userAgent follows it, since the shell reads this function too.
    static std::string const chosen = [] {
        char const* const set = std::getenv("SASHFOLD_USER_AGENT");
        return set && *set ? std::string(set) : std::string();
    }();
    if (!chosen.empty()) return chosen;
    // The compatibility token an engine of its own ships, as Servo does:
    // Gecko's, at a Firefox release the web still serves (an ESR), with our
    // own name after it. A site that knows no Sashfold serves it what it
    // serves Firefox — the standards' paths, and fonts as WOFF2 — where a
    // bare token was refused (Google's sign-in answered 403) or sent the
    // oldest fallbacks. navigator follows (HTML's Gecko compatibility mode).
#ifdef _WIN32
    return "Mozilla/5.0 (Windows NT 10.0; Win64; x64; rv:140.0) Gecko/20100101 Firefox/140.0 Sashfold/" SASHFOLD_VERSION;
#elif defined(__APPLE__)
    return "Mozilla/5.0 (Macintosh; Intel Mac OS X 10.15; rv:140.0) Gecko/20100101 Firefox/140.0 Sashfold/" SASHFOLD_VERSION;
#else
    return "Mozilla/5.0 (X11; Linux x86_64; rv:140.0) Gecko/20100101 Firefox/140.0 Sashfold/" SASHFOLD_VERSION;
#endif
}

std::optional<RawResponse> read_response(
    std::function<std::ptrdiff_t(std::uint8_t*, std::size_t)> const& read,
    std::size_t max_body, bool head, BodyTap* tap, BodySink* sink)
{
    ResponseReader reader(read);
    RawResponse response;
    bool http11 = false;

    // The final response, past any interim 1xx ones (100 Continue, 103
    // Early Hints) — a bounded number, so a server cannot keep us here.
    int interim = 0;
    while (true) {
        std::optional<std::string> const status_line = reader.read_line();
        if (!status_line || status_line->size() < 12)
            return std::nullopt;
        if (!status_line->starts_with("HTTP/1.1 ") && !status_line->starts_with("HTTP/1.0 "))
            return std::nullopt;
        if (!is_ascii_digit(static_cast<unsigned char>((*status_line)[9]))
            || !is_ascii_digit(static_cast<unsigned char>((*status_line)[10]))
            || !is_ascii_digit(static_cast<unsigned char>((*status_line)[11])))
            return std::nullopt;
        http11 = status_line->starts_with("HTTP/1.1 ");
        response.http10 = !http11;
        response.status = ((*status_line)[9] - '0') * 100 + ((*status_line)[10] - '0') * 10
            + ((*status_line)[11] - '0');
        response.status_text.clear();
        if (status_line->size() > 13)
            response.status_text = status_line->substr(13);
        response.headers.clear();

        while (true) {
            std::optional<std::string> const line = reader.read_line();
            if (!line)
                return std::nullopt;
            if (line->empty())
                break;
            std::size_t const colon = line->find(':');
            if (colon == std::string::npos || colon == 0)
                return std::nullopt; // malformed header (or obsolete folding)
            Header header;
            header.name = line->substr(0, colon);
            for (char const c : header.name) {
                if (c == ' ' || c == '\t')
                    return std::nullopt; // no whitespace in field names
            }
            header.value = std::string(trim_ows(std::string_view(*line).substr(colon + 1)));
            response.headers.push_back(std::move(header));
            if (response.headers.size() > 500)
                return std::nullopt;
        }

        bool const is_interim
            = response.status >= 100 && response.status < 200 && response.status != 101;
        if (!is_interim)
            break;
        if (++interim > 8)
            return std::nullopt;
    }

    // A successful response's body is told to the tap as it comes.
    if (tap && !head && response.status >= 200 && response.status < 300) {
        std::string const* const encoding = find_header(response.headers, "content-encoding");
        tap->begin(encoding ? std::string(trim_ows(*encoding)) : std::string(),
            header_values(response.headers, "content-security-policy"));
        reader.tap = tap;
    }
    struct TapEnd {
        BodyTap* tap;
        ~TapEnd()
        {
            if (tap)
                tap->end();
        }
    } const tap_end { reader.tap };
    // A sink that takes the body has it handed over piece by piece, with
    // no bound on its size; and is told how it ended, whichever way this
    // function is left.
    struct SinkEnd {
        BodySink* sink = nullptr;
        bool whole = false;
        ~SinkEnd()
        {
            if (sink)
                sink->end(whole);
        }
    } sink_end;
    if (sink && !head && response.status != 204 && response.status != 304 && sink->accepts(response.status, response.headers)) {
        reader.sink = sink;
        // (And the tap is told no more of it: a file's worth of bytes is
        // not kept for whoever wanted a look at a page arriving.)
        reader.tap = nullptr;
        sink_end.sink = sink;
        response.body_taken = true;
        max_body = std::numeric_limits<std::size_t>::max();
    }
    // Framing: 204 and 304 carry no body whatever their headers say; then
    // chunked wins over Content-Length; neither means read-to-close, which
    // uses the connection up.
    bool delimited = true;
    std::string const* const transfer_encoding
        = find_header(response.headers, "transfer-encoding");
    if (head || response.status == 204 || response.status == 304) {
        // Nothing to read: a HEAD's headers describe a body that is not sent.
    } else if (transfer_encoding
        && ascii_ci_equals(trim_ows(*transfer_encoding), "chunked")) {
        while (true) {
            std::optional<std::string> const size_line = reader.read_line();
            if (!size_line)
                return std::nullopt;
            std::string_view size_text = *size_line;
            if (std::size_t const semicolon = size_text.find(';');
                semicolon != std::string_view::npos)
                size_text = size_text.substr(0, semicolon); // chunk extensions: ignored
            size_text = trim_ows(size_text);
            if (size_text.empty())
                return std::nullopt;
            std::size_t chunk_size = 0;
            for (char const c : size_text) {
                if (!is_ascii_hex_digit(static_cast<unsigned char>(c)))
                    return std::nullopt;
                if (chunk_size > (max_body >> 4))
                    return std::nullopt;
                chunk_size = chunk_size * 16 + hex_digit_value(static_cast<unsigned char>(c));
            }
            if (chunk_size == 0)
                break;
            if (chunk_size > max_body - response.body.size())
                return std::nullopt;
            if (!reader.read_exact(response.body, chunk_size))
                return std::nullopt;
            std::optional<std::string> const crlf = reader.read_line();
            if (!crlf || !crlf->empty())
                return std::nullopt;
        }
        // Trailer section: read and discard until the blank line.
        while (true) {
            std::optional<std::string> const trailer = reader.read_line();
            if (!trailer)
                return std::nullopt;
            if (trailer->empty())
                break;
        }
    } else if (std::string const* const content_length
        = find_header(response.headers, "content-length")) {
        std::string_view const text = trim_ows(*content_length);
        if (text.empty())
            return std::nullopt;
        std::size_t length = 0;
        for (char const c : text) {
            if (!is_ascii_digit(static_cast<unsigned char>(c)))
                return std::nullopt;
            if (length > max_body / 10)
                return std::nullopt;
            length = length * 10 + static_cast<std::size_t>(c - '0');
        }
        if (length > max_body)
            return std::nullopt;
        if (!reader.read_exact(response.body, length))
            return std::nullopt;
    } else {
        delimited = false;
        if (!reader.read_to_close(response.body, max_body))
            return std::nullopt;
    }

    // Persistence: HTTP/1.1 keeps the connection unless a Connection header
    // says close; HTTP/1.0 closes unless one says keep-alive. Every
    // Connection header counts, token by token. Bytes past the body mean
    // the stream is out of step with us, so that connection is not trusted.
    bool close_asked = false;
    bool keep_alive_asked = false;
    for (Header const& header : response.headers) {
        if (!ascii_ci_equals(header.name, "connection"))
            continue;
        std::string_view rest = header.value;
        while (true) {
            std::size_t const comma = rest.find(',');
            std::string_view const token = trim_ows(rest.substr(0, comma));
            if (ascii_ci_equals(token, "close"))
                close_asked = true;
            else if (ascii_ci_equals(token, "keep-alive"))
                keep_alive_asked = true;
            if (comma == std::string_view::npos)
                break;
            rest.remove_prefix(comma + 1);
        }
    }
    response.keep_alive = delimited && !close_asked && (http11 || keep_alive_asked)
        && reader.buffered() == 0;
    sink_end.whole = true;
    return response;
}

std::optional<std::vector<std::uint8_t>> decode_content(std::string_view encoding,
    std::vector<std::uint8_t> const& body, std::size_t max_output)
{
    std::string_view const trimmed = trim_ows(encoding);
    // No bytes decode to no bytes under every encoding, as the browsers
    // take it: a 204 or an empty 200 that names one has nothing to decode
    // (an empty stream is not a valid gzip or brotli one).
    if (trimmed.empty() || ascii_ci_equals(trimmed, "identity") || body.empty())
        return body;
    if (ascii_ci_equals(trimmed, "gzip") || ascii_ci_equals(trimmed, "x-gzip"))
        return gzip_decompress(body, max_output);
    if (ascii_ci_equals(trimmed, "deflate")) {
        // The web's "deflate" is zlib-wrapped in the spec but shipped raw by
        // some servers; accept both.
        if (auto zlibbed = zlib_decompress(body, max_output))
            return zlibbed;
        return inflate(body, max_output);
    }
    if (ascii_ci_equals(trimmed, "br"))
        return brotli_decompress(body, max_output);
    return std::nullopt; // unknown encoding
}

std::optional<std::vector<std::uint8_t>> decode_content_prefix(std::string_view encoding,
    std::vector<std::uint8_t> const& body, std::size_t max_output)
{
    std::string_view const trimmed = trim_ows(encoding);
    if (trimmed.empty() || ascii_ci_equals(trimmed, "identity"))
        return body;
    if (ascii_ci_equals(trimmed, "gzip") || ascii_ci_equals(trimmed, "x-gzip"))
        return gzip_decompress_prefix(body, max_output);
    if (ascii_ci_equals(trimmed, "br"))
        return brotli_decompress_prefix(body.data(), body.size(), max_output);
    return std::nullopt; // deflate is left to the whole body
}

namespace {

std::mutex revocation_stats_mutex;
RevocationStats revocation_totals;

// The HTTP/2 settings a new session starts with: the defaults, or what the
// caller's options say instead.
Http2Config http2_config(FetchOptions const& options)
{
    Http2Config config;
    if (options.http2_stream_window != 0)
        config.stream_window = options.http2_stream_window;
    if (options.http2_connection_window != 0)
        config.connection_window = options.http2_connection_window;
    if (options.http2_stall_ms > 0)
        config.stall_ms = options.http2_stall_ms;
    return config;
}

// The revocation lists a chain's validation asks for come over plain HTTP
// through this same client: installed on the platform seam once, by the
// first fetch of the process. Such a fetch carries no cookies, no cache and
// no pool, follows no redirect (a hop onto https would start a handshake
// from inside a handshake), and is bounded in size and in how long the
// point may keep it waiting; anything but a 200 is nothing.
void install_revocation_fetch()
{
    static bool const installed = [] {
        platform::set_revocation_fetch([](std::string const& text) -> std::vector<std::uint8_t> {
            std::optional<Url> const url = parse_url(text);
            if (!url || url->scheme != "http")
                return {};
            FetchOptions options;
            options.max_body = 8u * 1024u * 1024u;
            options.follow_redirects = false;
            options.receive_timeout_ms = 5000;
            options.headers.push_back({ "Accept", "application/pkix-crl, application/pkix-cert, application/pkcs7-mime, */*;q=0.1" });
            auto const started = std::chrono::steady_clock::now();
            FetchResult result = fetch(*url, options);
            {
                std::lock_guard<std::mutex> const lock(revocation_stats_mutex);
                ++revocation_totals.fetches;
                revocation_totals.ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
                revocation_totals.bytes += result.timing.bytes;
            }
            if (!result.response || result.response->status != 200)
                return {};
            return std::move(result.response->body);
        });
        return true;
    }();
    static_cast<void>(installed);
}

}

RevocationStats revocation_stats()
{
    std::lock_guard<std::mutex> const lock(revocation_stats_mutex);
    return revocation_totals;
}

namespace {
std::atomic<bool> privacy_control { true };
}

void set_global_privacy_control(bool on) { privacy_control.store(on, std::memory_order_relaxed); }
bool global_privacy_control() { return privacy_control.load(std::memory_order_relaxed); }

void FetchTiming::add(FetchTiming const& other)
{
    resolve_ms += other.resolve_ms;
    connect_ms += other.connect_ms;
    tls_ms += other.tls_ms;
    first_byte_ms += other.first_byte_ms;
    body_ms += other.body_ms;
    total_ms += other.total_ms;
    requests += other.requests;
    reused += other.reused;
    http2 += other.http2;
    bytes += other.bytes;
}

namespace {

// The caller's sink as a fetch offers it the responses of its hops: a
// redirect that is about to be followed keeps its body from it, and once it
// has taken a body the request is not sent a second time — what it wrote
// would be written twice. So does a response that asks for signing in, where
// the request does.
class HopSink final : public BodySink {
public:
    HopSink(std::shared_ptr<BodySink> inner, bool follows_redirects, bool signs_in)
        : m_inner(std::move(inner))
        , m_follows(follows_redirects)
        , m_signs_in(signs_in)
    {
    }
    void request(Url const& url) override { m_inner->request(url); }
    bool accepts(int status, std::vector<Header> const& headers) override
    {
        if (m_follows && status >= 300 && status < 400 && find_header(headers, "location"))
            return false;
        if (m_signs_in && status == 401 && challenge_to_answer(headers))
            return false;
        if (!m_inner->accepts(status, headers))
            return false;
        m_took.store(true);
        return true;
    }
    bool write(std::uint8_t const* data, std::size_t size) override { return m_inner->write(data, size); }
    void end(bool whole) override { m_inner->end(whole); }
    bool took() const { return m_took.load(); }

private:
    std::shared_ptr<BodySink> m_inner;
    bool m_follows;
    bool m_signs_in;
    std::atomic<bool> m_took { false };
};

}

// The fetch itself; `timing` collects what its connections and exchanges
// cost as they happen, whichever way the call returns.
static FetchResult fetch_hops(Url const& url, FetchOptions const& options, FetchTiming& timing)
{
    install_revocation_fetch();
    std::shared_ptr<HopSink> const hop_sink = options.sink ? std::make_shared<HopSink>(options.sink, options.follow_redirects, options.sign_in != nullptr) : nullptr;
    // Synthesized schemes resolve without touching the network.
    if (url.scheme == "data") {
        std::optional<DataUrlPayload> payload = parse_data_url(url);
        if (!payload)
            return { std::nullopt, "malformed data: URL" };
        if (payload->bytes.size() > options.max_body)
            return { std::nullopt, "data: URL body exceeds the cap" };
        FetchResponse response;
        response.status = 200;
        response.status_text = "OK";
        response.headers.push_back({ "Content-Type", std::move(payload->mime_type) });
        response.body = std::move(payload->bytes);
        response.final_url = url;
        return { std::move(response), "" };
    }
    if (url.scheme == "about") {
        // about:blank answers at the choke point so every pipeline can load
        // it; the shell's richer about: pages sit above fetch.
        if (url.has_opaque_path && url.serialize_path() == "blank") {
            FetchResponse response;
            response.status = 200;
            response.status_text = "OK";
            response.headers.push_back({ "Content-Type", "text/html;charset=utf-8" });
            response.final_url = url;
            return { std::move(response), "" };
        }
        return { std::nullopt, "no such about: page: " + url.serialize() };
    }

    Url current = url;
    // The method, headers and body of the hop in flight: a redirect may
    // turn them into a plain GET.
    std::string method = options.method.empty() ? std::string("GET") : options.method;
    std::vector<Header> headers = options.headers;
    std::vector<std::uint8_t> body = options.body;
    std::optional<SignInTry> sign_in;
    if (options.sign_in && !find_header(headers, "authorization"))
        sign_in.emplace(*options.sign_in);
    bool redirected = false;
    bool left_origin = false;
    bool origin_withheld = false;
    bool revalidation_off = false; // after a 304 for a copy that went meanwhile: ask plainly
    auto const lowered = [](std::string_view name) {
        std::string out(name);
        for (char& c : out) {
            if (c >= 'A' && c <= 'Z')
                c = static_cast<char>(c - 'A' + 'a');
        }
        return out;
    };
    // Where a response leads: on to the next hop, which is then `current`;
    // nowhere, for one that is no redirect; or to a refusal.
    enum class Onward : std::uint8_t { Stays, Followed, Refused };
    std::string refusal;
    auto const follow = [&](int status, std::vector<Header> const& came) {
        std::string const* const location
            = status >= 300 && status < 400 && options.follow_redirects ? find_header(came, "location") : nullptr;
        if (!location)
            return Onward::Stays;
        std::optional<Url> next = parse_url(*location, &current);
        if (!next) {
            refusal = "unparseable redirect Location: " + *location;
            return Onward::Refused;
        }
        if (options.hop_refusal) {
            if (std::optional<std::string> refused = options.hop_refusal(*next)) {
                refusal = std::move(*refused);
                return Onward::Refused;
            }
        }
        origin_withheld = withhold_origin(headers, current, *next) || origin_withheld;
        // What the caller signs in with is for the origin it was sent to
        // (Fetch, "HTTP-redirect fetch").
        if (current.serialize_origin() != next->serialize_origin())
            std::erase_if(headers, [&](Header const& header) { return lowered(header.name) == "authorization"; });
        left_origin = left_origin || next->serialize_origin() != url.serialize_origin();
        current = *next;
        current.fragment.reset(); // fragments do not travel
        redirected = true;
        // A 303 turns any method into a GET, and a 301 or 302 turns
        // a POST into one (Fetch §4.4 step 13); the body and the
        // headers that described it go with it. 307 and 308 keep
        // the request as it was.
        bool const to_get = status == 303 || ((status == 301 || status == 302) && method == "POST");
        if (to_get && method != "GET" && method != "HEAD") {
            method = "GET";
            body.clear();
            std::erase_if(headers, [&](Header const& header) {
                std::string const name = lowered(header.name);
                return name == "content-type" || name == "content-length" || name == "content-encoding"
                    || name == "content-language" || name == "content-location";
            });
        }
        return Onward::Followed;
    };
    // A cached copy as the answer: the result, or nothing when whoever may
    // change its head made a redirect of it, which was followed.
    auto const answer_with = [&](FetchResponse copy) -> std::optional<FetchResult> {
        if (options.edit_response) {
            ResponseHead head { copy.status, copy.status_text, copy.headers, copy.address, copy.from_cache };
            if (std::optional<std::string> refused = options.edit_response(current, head))
                return FetchResult { std::nullopt, std::move(*refused) };
            copy.status = head.status;
            copy.status_text = std::move(head.status_text);
            copy.headers = std::move(head.headers);
            switch (follow(copy.status, copy.headers)) {
            case Onward::Refused:
                return FetchResult { std::nullopt, std::move(refusal) };
            case Onward::Followed:
                return std::nullopt;
            case Onward::Stays:
                break;
            }
        }
        copy.redirected = redirected;
        copy.left_origin = left_origin;
        copy.origin_withheld = origin_withheld;
        return FetchResult { std::move(copy), "" };
    };
    for (int hop = 0; hop <= options.max_redirects; ++hop) {
        // A host that asked for HTTPS only gets nothing in the clear: the
        // hop is rewritten before the cache is asked or a connection opened.
        if (options.transport_security)
            current = options.transport_security->upgraded(std::move(current), unix_now());
        if (options.tap)
            options.tap->request(current);
        if (hop_sink)
            hop_sink->request(current);
        bool const secure = current.scheme == "https";
        if (secure && !platform::TlsSocket::available())
            return { std::nullopt,
                "https needs the platform TLS backend (our own TLS 1.3 client for Linux is "
                "not written yet)" };
        if (!secure && current.scheme != "http")
            return { std::nullopt, "unsupported scheme: " + current.scheme };
        if (!current.has_host() || current.host.empty())
            return { std::nullopt, "no host in URL" };

        // A fresh cached copy answers before any connection is made — on
        // every hop, so a redirect into a cached page costs one round trip.
        // A stale copy with a validator sends it along, so the origin may
        // answer 304 and spare the body.
        std::string revalidate_etag;
        std::string revalidate_modified;
        // The request's headers as they will be sent, for the cache to
        // match a varying response against: the caller's, the referrer and
        // the cookies (the rest the exchange sends alike every time).
        if (options.stop && options.stop->stopped())
            return { std::nullopt, aborted };
        std::string cookies;
        if (options.cookie_jar)
            cookies = options.cookie_jar->cookie_header(current, options.first_party, unix_now());
        std::vector<Header> sent_headers = headers;
        if (!options.referrer.empty())
            sent_headers.push_back({ "Referer", options.referrer });
        if (!cookies.empty())
            sent_headers.push_back({ "Cookie", cookies });
        // The request's fields after Host, in the order HTTP/1.1 writes
        // them; HTTP/2 sends the same ones, lowercased, after its
        // pseudo-fields.
        auto const make_fields = [&] {
            std::vector<Header> fields;
            fields.push_back({ "User-Agent", std::string(user_agent()) });
            if (find_header(headers, "accept") == nullptr)
                fields.push_back({ "Accept", "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8" });
            // Every request says which languages its reader reads, as every
            // browser's does (Fetch, "HTTP-network-or-cache fetch"); a page's
            // own Accept-Language, which fetch() lets it set, stands.
            if (find_header(headers, "accept-language") == nullptr)
                fields.push_back({ "Accept-Language", std::string(accept_language()) });
            fields.push_back({ "Accept-Encoding", options.identity ? "identity" : "gzip, deflate, br" });
            // The caller's headers; the ones the exchange owns are never theirs.
            for (Header const& header : headers) {
                std::string const name = lowered(header.name);
                if (name == "host" || name == "content-length" || name == "connection" || name == "accept-encoding"
                    || name == "cookie" || name == "transfer-encoding" || name == "user-agent")
                    continue;
                fields.push_back(header);
            }
            if (!revalidate_etag.empty() && find_header(headers, "if-none-match") == nullptr)
                fields.push_back({ "If-None-Match", revalidate_etag });
            if (!revalidate_modified.empty() && find_header(headers, "if-modified-since") == nullptr)
                fields.push_back({ "If-Modified-Since", revalidate_modified });
            if (!options.referrer.empty())
                fields.push_back({ "Referer", options.referrer });
            if (!cookies.empty())
                fields.push_back({ "Cookie", cookies });
            return fields;
        };
        if (options.cache && method == "GET") {
            HttpCache::Lookup const hit = options.cache->lookup(current, unix_now(), &sent_headers);
            if (hit.response && hit.fresh) {
                if (options.edit_request) {
                    std::vector<Header> fields = make_fields();
                    if (std::optional<std::string> refused = options.edit_request(current, method, fields))
                        return { std::nullopt, std::move(*refused) };
                }
                if (std::optional<FetchResult> answer = answer_with(*hit.response))
                    return std::move(*answer);
                continue;
            }
            if (hit.response && !revalidation_off) {
                revalidate_etag = hit.etag;
                revalidate_modified = hit.last_modified;
            }
        }
        bool const revalidating = !revalidate_etag.empty() || !revalidate_modified.empty();

        std::uint16_t const port = current.port.value_or(secure ? 443 : 80);
        // The proxies the address is to go through, the likeliest first
        // (one direct entry for none). A connection is pooled by the first.
        std::vector<ProxyServer> const route = route_for(options, current);
        std::string const key = origin_key(secure, current.host, port, route.front());

        // A connection opened here adds its lookup, connect and handshake
        // to the fetch's account.
        auto const open_connection = [&](std::string& error, bool offer_h2) {
            ConnectionTiming opened;
            std::optional<Connection> fresh = Connection::open_by_route(route, current.host, port, secure, error, &opened, offer_h2);
            timing.resolve_ms += opened.resolve_ms;
            timing.connect_ms += opened.connect_ms;
            timing.tls_ms += opened.tls_ms;
            return fresh;
        };

        std::string target = current.serialize_path();
        if (target.empty())
            target = "/";
        if (current.query)
            target += "?" + *current.query;
        std::string authority = current.serialize_host();
        if (current.port) {
            authority += ':';
            authority += std::to_string(*current.port);
        }
        std::vector<Header> fields = make_fields();
        if (options.edit_request) {
            if (std::optional<std::string> refused = options.edit_request(current, method, fields))
                return { std::nullopt, std::move(*refused) };
        }
        // (What answers the server's own challenge goes before one that
        // somebody who may change the fields put there.)
        if (std::optional<SignInTry::Sent> signing = sign_in ? sign_in->authorization(current, method, target, &body) : std::nullopt) {
            bool const there = find_header(fields, "authorization") != nullptr;
            if (signing->asked_for && there)
                std::erase_if(fields, [&](Header const& field) { return lowered(field.name) == "authorization"; });
            if (signing->asked_for || !there)
                fields.push_back({ "Authorization", std::move(signing->value) });
        }
        if (!body.empty() || method == "POST" || method == "PUT" || method == "PATCH")
            fields.push_back({ "Content-Length", std::to_string(body.size()) });
        // To the server itself the request names its path; to a proxy that
        // forwards it, its whole address (RFC 9112, 3.2.2), signed in where
        // the proxy is known to want that.
        auto const request_text = [&](std::string const& named, std::string const& proxy_authorization) {
            std::string text = method + " " + named + " HTTP/1.1\r\n";
            text += "Host: " + authority + "\r\n";
            for (Header const& field : fields)
                text += field.name + ": " + field.value + "\r\n";
            if (!proxy_authorization.empty())
                text += "Proxy-Authorization: " + proxy_authorization + "\r\n";
            text += options.pool ? "Connection: keep-alive\r\n\r\n" : "Connection: close\r\n\r\n";
            text.append(body.begin(), body.end());
            return text;
        };
        std::string const request = request_text(target, {});

        // One request-response exchange over a connection; the returned
        // error is empty on success.
        // The exchange's account: the wait from the request's last byte to
        // the response's first, then the rest of the response; a response
        // that never came is all wait.
        auto const exchange = [&](Connection& over, std::optional<RawResponse>& raw, bool pooled) {
            using clock = std::chrono::steady_clock;
            using ms = std::chrono::duration<double, std::milli>;
            std::string const forwarded = over.forwards() ? request_text(current.scheme + "://" + authority + target, over.proxy_authorization())
                                                          : std::string();
            std::string const& sent_text = over.forwards() ? forwarded : request;
            Stopper::Cut const cut(options.stop, [&over] { over.shutdown(); });
            if (!over.send_all(reinterpret_cast<std::uint8_t const*>(sent_text.data()), sent_text.size()))
                return std::string(cut.done() ? aborted : "send failed");
            auto const sent = clock::now();
            ++timing.requests;
            if (pooled)
                ++timing.reused;
            std::optional<clock::time_point> first;
            auto const read = [&over, &first, &timing](std::uint8_t* buffer, std::size_t size) {
                std::ptrdiff_t const got = over.receive(buffer, size);
                if (got > 0) {
                    if (!first)
                        first = clock::now();
                    timing.bytes += static_cast<std::size_t>(got);
                }
                return got;
            };
            raw = read_response(read, options.max_body, method == "HEAD", options.tap.get(), hop_sink.get());
            auto const done = clock::now();
            timing.first_byte_ms += ms(first.value_or(done) - sent).count();
            if (first)
                timing.body_ms += ms(done - *first).count();
            if (cut.done()) {
                raw.reset();
                return std::string(aborted);
            }
            if (!raw)
                return "malformed HTTP response from " + current.serialize_host();
            return std::string();
        };
        // HTTP/2 wherever TLS negotiates it (and, with prior knowledge, over
        // plain http); HTTP/1.1 otherwise. A request an HTTP/2 server never
        // processed goes once more on a new connection, and one an HTTP/2
        // server spoke the protocol badly to goes once more over HTTP/1.1,
        // which the origin speaks from then on.
        bool const h2_possible = secure || options.http2_prior_knowledge;
        bool http1_forced = false;
        bool retried = false;
        int proxy_sign_ins = 0;
        std::optional<RawResponse> raw;
        std::string failure;
        std::string address; // of the other end
        while (true) {
            bool const want_h2 = h2_possible && !http1_forced && !(options.pool && options.pool->http1_only(key));
            std::shared_ptr<Http2Session> session;
            bool reused = false;
            // The first connection to an origin that may speak HTTP/2 is
            // claimed, so the fetches beside it wait to share its session;
            // the claim is settled on every way out of this attempt.
            struct Claim {
                ConnectionPool* pool = nullptr;
                std::string const* key = nullptr;
                bool held = false;
                void settle(std::shared_ptr<Http2Session> opened, std::string why = {})
                {
                    if (held)
                        pool->settle(*key, std::move(opened), std::move(why));
                    held = false;
                }
                ~Claim() { settle(nullptr); }
            } claim;
            if (want_h2 && options.pool) {
                claim.pool = options.pool;
                claim.key = &key;
                std::string waited_failure;
                session = options.pool->find_session(key, unix_now(), claim.held, waited_failure);
                if (!waited_failure.empty())
                    return { std::nullopt, std::move(waited_failure) };
                reused = session != nullptr;
            }
            std::optional<Connection> connection;
            if (!session) {
                // An idle pooled connection to the origin first; a fresh one otherwise.
                if (options.pool && !claim.held) {
                    connection = options.pool->take(key, unix_now());
                    reused = connection.has_value();
                }
                if (!connection) {
                    std::string error;
                    connection = open_connection(error, want_h2 && secure);
                    if (!connection) {
                        claim.settle(nullptr, error);
                        return { std::nullopt, std::move(error) };
                    }
                    if (options.pool)
                        options.pool->note_opened();
                    bool const speaks_h2 = want_h2 && !connection->forwards() && (!secure || connection->alpn() == "h2");
                    if (speaks_h2) {
                        session = Http2Session::start(std::move(*connection), http2_config(options));
                        connection.reset();
                    }
                    // Word of HTTP/1.1 goes to the pool before the claim is
                    // settled, so the fetches waiting on it read that and
                    // do not open connections asking for h2 again.
                    if (want_h2 && options.pool && !session)
                        options.pool->note_http1_only(key);
                    claim.settle(session);
                    if (speaks_h2 && !session) {
                        failure = "the HTTP/2 preface could not be sent to " + current.serialize_host();
                        http1_forced = true;
                        continue;
                    }
                }
            }

            address = session ? session->peer() : connection->peer();
            if (session) {
                Http2Session::Request exchanged;
                exchanged.method = method;
                exchanged.scheme = current.scheme;
                exchanged.authority = authority;
                exchanged.path = target;
                exchanged.headers = fields;
                exchanged.body = body;
                exchanged.tap = options.tap;
                exchanged.sink = hop_sink;
                exchanged.stop = options.stop;
                Http2Session::Result result = session->exchange(exchanged, options.max_body, method == "HEAD", options.receive_timeout_ms);
                ++timing.requests;
                ++timing.http2;
                if (reused)
                    ++timing.reused;
                timing.first_byte_ms += result.first_byte_ms;
                timing.body_ms += result.body_ms;
                timing.bytes += result.bytes;
                if (result.outcome == Http2Session::Outcome::Done) {
                    raw = std::move(result.response);
                    break;
                }
                failure = std::move(result.error);
                // (Not once a sink has part of the body: it would get it twice.)
                if (hop_sink && hop_sink->took())
                    break;
                if (result.outcome == Http2Session::Outcome::Retry && !retried) {
                    retried = true;
                    if (options.pool)
                        options.pool->note_retried();
                    continue;
                }
                if (result.outcome == Http2Session::Outcome::ProtocolFailure) {
                    // The next attempt is HTTP/1.1, which never comes back here.
                    http1_forced = true;
                    if (options.pool) {
                        options.pool->note_http1_only(key);
                        options.pool->note_retried();
                    }
                    continue;
                }
                break;
            }

            if (options.receive_timeout_ms > 0)
                connection->set_receive_timeout(options.receive_timeout_ms);
            failure = exchange(*connection, raw, reused);
            if (!raw && reused && failure != aborted && !(hop_sink && hop_sink->took())) {
                // The pooled connection was dead — the server's idle timeout won
                // the race — so the request goes out once more, on a fresh one.
                options.pool->note_retried();
                std::string error;
                connection = open_connection(error, false);
                if (!connection)
                    return { std::nullopt, std::move(error) };
                options.pool->note_opened();
                failure = exchange(*connection, raw, false);
            }
            // A proxy that forwards the request wants signing in to first:
            // whoever answers that is asked, and the request goes again.
            // (A server's own 407, through no proxy, is only a response.)
            if (raw && raw->status == 407 && connection->forwards() && proxy_sign_ins < 2 && !(hop_sink && hop_sink->took())) {
                ProxyChallenge challenge;
                challenge.proxy = connection->proxy();
                for (Header const& header : raw->headers) {
                    if (lowered(header.name) != "proxy-authenticate")
                        continue;
                    AuthChallengeWords const words = parse_auth_challenge(header.value);
                    if (challenge.scheme.empty() || (words.scheme == "basic" && challenge.scheme != "basic")) {
                        challenge.scheme = words.scheme;
                        challenge.realm = words.realm;
                    }
                }
                challenge.url = current.serialize(true);
                challenge.failed_before = !connection->proxy_authorization().empty();
                ++proxy_sign_ins;
                if (proxy_credentials(connection->proxy(), &challenge)) {
                    raw.reset();
                    continue;
                }
            }
            // The connection outlives the response when the server left it open.
            if (raw && options.pool && raw->keep_alive)
                options.pool->give(key, std::move(*connection), unix_now());
            break;
        }
        if (!raw)
            return { std::nullopt, std::move(failure) };

        // (A 304 only says that the copy kept here still stands: it is the
        // copy's head that is shown, below.)
        bool const not_modified = revalidating && raw->status == 304;
        int const status_sent = raw->status;
        std::string const version = raw->http10 ? "HTTP/1.0" : "HTTP/1.1";
        std::vector<Header> headers_sent; // as the server sent them, where someone may change them
        if (options.edit_response && !not_modified) {
            headers_sent = raw->headers;
            ResponseHead head { raw->status, std::move(raw->status_text), std::move(raw->headers), address, false, version };
            if (std::optional<std::string> refused = options.edit_response(current, head))
                return { std::nullopt, std::move(*refused) };
            raw->status = head.status;
            raw->status_text = std::move(head.status_text);
            raw->headers = std::move(head.headers);
        }
        // Set-Cookie applies on every hop, redirects included.
        if (options.cookie_jar)
            options.cookie_jar->store(current, options.first_party, raw->headers, unix_now());
        // So does Strict-Transport-Security, from a host reached over TLS
        // (a handshake that failed never gets here).
        if (secure && options.transport_security)
            options.transport_security->note(current, raw->headers, unix_now());

        // 304: the stored copy stands, renewed by what came back with it.
        if (not_modified) {
            if (std::shared_ptr<FetchResponse const> const renewed = options.cache->refresh(current, raw->headers, unix_now())) {
                FetchResponse kept = *renewed;
                kept.address = address;
                if (std::optional<FetchResult> answer = answer_with(std::move(kept)))
                    return std::move(*answer);
                continue;
            }
            // The copy went while the exchange ran: once more, plainly.
            revalidation_off = true;
            --hop;
            continue;
        }

        if (raw->status == 401 && sign_in && !(hop_sink && hop_sink->took())) {
            ResponseHead const head { raw->status, raw->status_text, raw->headers, address, false, version };
            switch (sign_in->challenged(current, head, refusal)) {
            case SignInTry::Next::Refused:
                return { std::nullopt, std::move(refusal) };
            case SignInTry::Next::Again:
                --hop; // it is no redirect
                continue;
            case SignInTry::Next::Stays:
                break;
            }
        }

        switch (follow(raw->status, raw->headers)) {
        case Onward::Refused:
            return { std::nullopt, std::move(refusal) };
        case Onward::Followed:
            continue;
        case Onward::Stays:
            break;
        }

        FetchResponse response;
        response.status = raw->status;
        response.status_text = std::move(raw->status_text);
        response.headers = std::move(raw->headers);
        response.final_url = current;
        response.redirected = redirected;
        response.left_origin = left_origin;
        response.origin_withheld = origin_withheld;
        response.sent_headers = sent_headers;
        response.address = address;
        if (raw->body_taken) {
            // The sink has the body: nothing to decode, and nothing whole
            // to keep in the cache.
            response.body_taken = true;
            return { std::move(response), "" };
        }
        std::string const* const content_encoding
            = find_header(response.headers, "content-encoding");
        std::optional<std::vector<std::uint8_t>> decoded = decode_content(
            content_encoding ? *content_encoding : "", raw->body, options.max_body);
        if (!decoded)
            return { std::nullopt, "could not decode response body" };
        response.body = std::move(*decoded);
        if (options.cache && method == "GET" && status_sent == 200 && response.status == 200) {
            if (options.edit_response) {
                FetchResponse as_sent = response;
                as_sent.headers = std::move(headers_sent);
                options.cache->store(current, as_sent, unix_now(), &sent_headers);
            } else {
                options.cache->store(current, response, unix_now(), &sent_headers);
            }
        }
        return { std::move(response), "" };
    }
    return { std::nullopt, "too many redirects" };
}

bool withhold_origin(std::vector<Header>& headers, Url const& from, Url const& to)
{
    for (Header& header : headers) {
        if (header.name != "Origin" && header.name != "origin")
            continue;
        std::string const left = from.serialize_origin();
        if (header.value == "null" || header.value == left || left == to.serialize_origin())
            return false;
        header.value = "null";
        return true;
    }
    return false;
}

FetchResult fetch(Url const& url, FetchOptions const& options)
{
    using clock = std::chrono::steady_clock;
    auto const started = clock::now();
    FetchTiming timing;
    FetchResult result = fetch_hops(url, options, timing);
    timing.total_ms = std::chrono::duration<double, std::milli>(clock::now() - started).count();
    result.timing = timing;
    return result;
}

bool preconnect(Url const& asked, FetchOptions const& options)
{
    install_revocation_fetch();
    // The connection warmed is the one the fetch will use.
    Url const url = options.transport_security ? options.transport_security->upgraded(asked, unix_now()) : asked;
    ConnectionPool* const pool = options.pool;
    if (!pool || (url.scheme != "https" && url.scheme != "http") || !url.has_host() || url.host.empty())
        return false;
    bool const secure = url.scheme == "https";
    if (secure && !platform::TlsSocket::available())
        return false;
    std::uint16_t const port = url.port.value_or(secure ? 443 : 80);
    std::vector<ProxyServer> const route = route_for(options, url);
    std::string const key = origin_key(secure, url.host, port, route.front());
    bool const want_h2 = (secure || options.http2_prior_knowledge) && !pool->http1_only(key);
    if (!want_h2) {
        // An HTTP/1.1 origin gets one idle connection, if it has none.
        std::optional<Connection> kept = pool->take(key, unix_now());
        if (kept) {
            pool->give(key, std::move(*kept), unix_now());
            return false;
        }
        std::string error;
        std::optional<Connection> fresh = Connection::open_by_route(route, url.host, port, secure, error, nullptr, false);
        if (!fresh)
            return false;
        pool->note_opened();
        pool->give(key, std::move(*fresh), unix_now());
        return true;
    }
    // The origin's claim, as the first fetch to it takes one: a fetch that
    // comes meanwhile waits for this connection instead of opening its own.
    bool claimed = false;
    std::string waited_failure;
    if (pool->find_session(key, unix_now(), claimed, waited_failure) || !claimed)
        return false;
    std::string error;
    std::optional<Connection> connection = Connection::open_by_route(route, url.host, port, secure, error, nullptr, secure);
    if (!connection) {
        // Settled with no error: the fetches that waited connect on their
        // own rather than fail with what a hint ran into.
        pool->settle(key, nullptr);
        return false;
    }
    pool->note_opened();
    if (!secure || connection->alpn() == "h2") {
        std::shared_ptr<Http2Session> session = Http2Session::start(std::move(*connection), http2_config(options));
        pool->settle(key, session);
        return session != nullptr;
    }
    // The server chose HTTP/1.1: word of it goes to the pool before the
    // claim is settled, as fetch does, and the connection waits there.
    pool->note_http1_only(key);
    pool->settle(key, nullptr);
    pool->give(key, std::move(*connection), unix_now());
    return true;
}

}
