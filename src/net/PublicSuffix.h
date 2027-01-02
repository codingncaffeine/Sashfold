#pragma once

// Where one site ends and the next begins. Names are given out below some
// domains (com, co.uk, github.io) to anyone who asks, so what is right below
// one of those is a site, and two of them have nothing to do with each other.
// Which domains those are is the Public Suffix List's to say
// (PublicSuffixData.cpp).

#include "net/Url.h"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace sashfold::net {

// The part of a host its site is known by: a public suffix and the label
// before it. An IP address, and a host that is itself a public suffix, whole.
std::string registrable_domain(std::string_view host);

// Whether names below this host are given out to anyone. Of a name the list
// does not have, its last label is taken to be one.
bool is_public_suffix(std::string_view host);

// HTML §7.1.1 "obtain a site", serialized: the origin's scheme and registrable
// domain. Local files are one site, and an address of no origin is "null".
std::string site_of(Url const& url);

// One name of the list, in ASCII. The rules are sorted by name.
struct SuffixRule {
    enum Kind : std::uint8_t {
        Itself = 1, // it is a public suffix
        Below = 2, // every name right below it is
        Excepted = 4, // but not this one
    };
    std::string_view name;
    std::uint8_t kinds = 0;
};
std::span<SuffixRule const> public_suffix_rules();

}
