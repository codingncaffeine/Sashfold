#include "platform/Tls.h"

#include <algorithm>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

// The one part of the TLS seam every OS shares: where the net layer leaves
// the HTTP fetch a validator may use for revocation lists.

namespace sashfold::platform {

namespace {

RevocationFetch& revocation_fetch_slot()
{
    static RevocationFetch fetch;
    return fetch;
}

}

void set_revocation_fetch(RevocationFetch fetch)
{
    revocation_fetch_slot() = std::move(fetch);
}

RevocationFetch const& revocation_fetch()
{
    return revocation_fetch_slot();
}

namespace {

std::mutex revocation_directory_mutex;
std::string revocation_directory_slot;

}

void set_revocation_directory(std::string directory)
{
    std::lock_guard<std::mutex> const lock(revocation_directory_mutex);
    revocation_directory_slot = std::move(directory);
}

std::string revocation_directory()
{
    std::lock_guard<std::mutex> const lock(revocation_directory_mutex);
    return revocation_directory_slot;
}

namespace {

std::mutex exceptions_mutex;
std::vector<std::pair<std::string, std::string>> exceptions_slot; // host, SHA-256 hex

std::string lower(std::string_view text)
{
    std::string out(text);
    for (char& c : out)
        c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return out;
}

}

void add_certificate_exception(std::string const& host, std::string const& sha256_hex)
{
    std::lock_guard<std::mutex> const lock(exceptions_mutex);
    std::pair<std::string, std::string> entry { lower(host), lower(sha256_hex) };
    if (std::find(exceptions_slot.begin(), exceptions_slot.end(), entry) == exceptions_slot.end())
        exceptions_slot.push_back(std::move(entry));
}

bool has_certificate_exception(std::string_view host, std::string_view sha256_hex)
{
    std::lock_guard<std::mutex> const lock(exceptions_mutex);
    std::pair<std::string, std::string> const wanted { lower(host), lower(sha256_hex) };
    return std::find(exceptions_slot.begin(), exceptions_slot.end(), wanted) != exceptions_slot.end();
}

bool host_has_certificate_exception(std::string_view host)
{
    std::lock_guard<std::mutex> const lock(exceptions_mutex);
    std::string const wanted = lower(host);
    return std::any_of(exceptions_slot.begin(), exceptions_slot.end(), [&](auto const& entry) { return entry.first == wanted; });
}

}
