#include "ext/Stores.h"

#include "core/Json.h"
#include "crypto/Sha2.h"

namespace sashfold::ext {

namespace {

bool chrome_id(std::string_view text)
{
    if (text.size() != 32)
        return false;
    for (char const c : text) {
        if (c < 'a' || c > 'p')
            return false;
    }
    return true;
}

std::string_view trimmed(std::string_view text)
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\n' || text.front() == '\r'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\n' || text.back() == '\r'))
        text.remove_suffix(1);
    return text;
}

}

StoreAddress parse_store_address(std::string_view given)
{
    StoreAddress address;
    std::string_view const text = trimmed(given);
    if (chrome_id(text)) {
        address.kind = StoreAddress::Kind::Chrome;
        address.name = std::string(text);
        return address;
    }
    std::optional<net::Url> const url = net::parse_url(text);
    if (!url || (url->scheme != "https" && url->scheme != "http"))
        return address;
    if (url->host == "addons.mozilla.org") {
        // /<locale>/firefox/addon/<slug>/ — the part after "addon".
        for (std::size_t i = 0; i + 1 < url->path.size(); ++i) {
            if (url->path[i] == "addon" && !url->path[i + 1].empty()) {
                address.kind = StoreAddress::Kind::Firefox;
                address.name = url->path[i + 1];
                return address;
            }
        }
        return address;
    }
    if (url->host == "chromewebstore.google.com" || url->host == "chrome.google.com") {
        // /detail/<name>/<id> or /detail/<id>: the part that is an id.
        for (std::string const& part : url->path) {
            if (chrome_id(part)) {
                address.kind = StoreAddress::Kind::Chrome;
                address.name = part;
                return address;
            }
        }
    }
    return address;
}

std::optional<CatalogEntry> parse_catalog_entry(std::string_view json, net::Url const& from)
{
    std::optional<JsonValue> const parsed = JsonValue::parse(json);
    if (!parsed || !parsed->is_object())
        return std::nullopt;
    JsonValue const* const version = parsed->get("current_version");
    JsonValue const* file = version ? version->get("file") : nullptr;
    // (Older answers list the files.)
    if (!file && version) {
        if (JsonValue const* const files = version->get("files"); files && files->is_array() && !files->as_array().empty())
            file = &files->as_array().front();
    }
    JsonValue const* const where = file ? file->get("url") : nullptr;
    if (!where || !where->is_string())
        return std::nullopt;
    std::optional<net::Url> const package = net::parse_url(where->as_string(), &from);
    if (!package)
        return std::nullopt;
    CatalogEntry entry;
    entry.package_url = package->serialize();
    if (JsonValue const* const type = parsed->get("type"); type && type->is_string())
        entry.type = type->as_string();
    if (JsonValue const* const guid = parsed->get("guid"); guid && guid->is_string())
        entry.id = guid->as_string();
    if (JsonValue const* const hash = file->get("hash"); hash && hash->is_string()) {
        std::string_view text = hash->as_string();
        if (text.starts_with("sha256:"))
            entry.sha256 = std::string(text.substr(7));
    }
    return entry;
}

std::string sha256_hex(std::span<std::uint8_t const> bytes)
{
    crypto::Sha256::Digest const digest = crypto::Sha256::hash(bytes);
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    for (std::uint8_t const byte : digest) {
        out.push_back(digits[byte >> 4]);
        out.push_back(digits[byte & 0x0F]);
    }
    return out;
}

}
