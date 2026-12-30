#pragma once

// An extension's own origin: what `chrome-extension://<id>/popup.html` and
// `moz-extension://<uuid>/icons/16.png` answer with, and to whom. The files
// are the package's; the rules are the stores':
//
// - The extension's own pages read all of it. So does the reader, typing an
//   address or following the browser's own links (its options page).
// - Anything else — a page of the web, another extension — reads only what
//   the manifest lists under web_accessible_resources, and under Manifest
//   V3 only from the sites or extensions that entry names.
// - An extension that is off answers for nothing.
//
// A page is served under the Content Security Policy its manifest gives or
// the default both stores give. A style sheet has its `__MSG_name__` words
// filled in. And a Manifest V2 background that is a list of scripts has a
// page made for it, at the name both browsers use.

#include "ext/Store.h"
#include "net/Url.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::ext {

inline constexpr std::string_view generated_background_page = "_generated_background_page.html";

bool is_extension_scheme(std::string_view scheme);

// A part of an address with its escapes (%20) undone.
std::string percent_decoded(std::string_view text);

// The media type a package's file is served as, by its name.
std::string content_type_of(std::string_view path);

// Whether a document at `requester` — not one of the extension's own — may
// read the file at `path` of it.
bool web_accessible(Loaded const& extension, std::string_view path, net::Url const& requester);

struct Resource {
    std::string content_type;
    std::vector<std::uint8_t> body;
    std::string policy; // a document's Content Security Policy; empty for anything else
};

// What the extension URL answers with. `requester` is the document asking,
// or null for the reader's own navigation. Nullopt with the reason in
// `refusal` when it answers with nothing.
std::optional<Resource> serve(Store const& store, net::Url const& url, net::Url const* requester, std::string* refusal = nullptr);

// The page an extension's background runs in when its manifest names
// scripts, or a service worker, and no page. A package made for Chrome
// that names both runs its service worker; one made for Firefox, its
// scripts.
std::string background_page_for(Manifest const& manifest, Flavor flavor = Flavor::Firefox);
// The path of the page its background is: the manifest's own, the
// generated one, or nothing for an extension without a background.
std::string background_path(Manifest const& manifest);

}
