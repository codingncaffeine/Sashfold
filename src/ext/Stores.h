#pragma once

// The two stores' addresses, read: what a reader pastes to have an
// extension fetched — its page at addons.mozilla.org, its page at the
// Chrome Web Store, or a Chrome extension's bare id — and what Mozilla's
// catalog answers about one add-on: where its package is, and the hash
// the package must have.

#include "net/Url.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace sashfold::ext {

struct StoreAddress {
    enum class Kind : std::uint8_t { None, Firefox, Chrome };
    Kind kind = Kind::None;
    std::string name; // Firefox: the add-on's slug or id; Chrome: its thirty-two letters
};

StoreAddress parse_store_address(std::string_view text);

// One add-on as Mozilla's catalog describes it (its v5 API's
// /addons/addon/<slug>/).
struct CatalogEntry {
    std::string type; // "extension", "statictheme", …
    std::string id; // its guid
    std::string package_url;
    std::string sha256; // of the package, in lowercase hex; empty when none is given
};

// Nullopt for what is not such an answer. A package address written
// relative is read against `from`, the address that answered.
std::optional<CatalogEntry> parse_catalog_entry(std::string_view json, net::Url const& from);

std::string sha256_hex(std::span<std::uint8_t const> bytes);

}
