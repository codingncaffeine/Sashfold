#pragma once

// addresses_of (platform/Net.h), written once for both systems: whoever
// includes this has included its sockets' headers first.

#include "platform/Net.h"
#ifdef __linux__
#include "platform/linux/Doorkeeper.h"
#endif

#include <algorithm>

namespace sashfold::platform {

inline std::optional<HostAddresses> resolve_name(std::string const& host)
{
#ifdef __linux__
    if (doorkeeper::there()) {
        std::optional<doorkeeper::Found> const found = doorkeeper::addresses_of(host, true);
        if (!found)
            return std::nullopt;
        HostAddresses given;
        given.canonical_name = found->canonical_name;
        for (doorkeeper::Address const& one : found->addresses) {
            char text[128] = {};
            if (getnameinfo(reinterpret_cast<sockaddr const*>(one.bytes.data()), static_cast<socklen_t>(one.bytes.size()), text, sizeof text, nullptr, 0, NI_NUMERICHOST) == 0
                && std::find(given.addresses.begin(), given.addresses.end(), text) == given.addresses.end())
                given.addresses.emplace_back(text);
        }
        return given;
    }
#endif
    addrinfo hints {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_CANONNAME;
    addrinfo* results = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &results) != 0)
        return std::nullopt;
    HostAddresses out;
    for (addrinfo const* entry = results; entry; entry = entry->ai_next) {
        if (entry->ai_canonname && out.canonical_name.empty())
            out.canonical_name = entry->ai_canonname;
        char text[128] = {};
        if (getnameinfo(entry->ai_addr, static_cast<socklen_t>(entry->ai_addrlen), text, sizeof text, nullptr, 0, NI_NUMERICHOST) != 0)
            continue;
        if (std::find(out.addresses.begin(), out.addresses.end(), text) == out.addresses.end())
            out.addresses.emplace_back(text);
    }
    freeaddrinfo(results);
    if (out.addresses.empty())
        return std::nullopt;
    return out;
}

}
