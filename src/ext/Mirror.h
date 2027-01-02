#pragma once

// What a page in a process of its own knows of the reader's extensions: those
// that are on, and the scripts they registered, as one message. A store made
// from it (Store::mirror) opens them like the one it was written from, and
// asks for the files of their packages.

#include "ext/Store.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace sashfold::ext {

struct Mirror {
    struct One {
        Installed entry; // (without the place on the disk it is read from)
        Scripts::Registered registered;
    };
    std::string locale;
    bool testing = false;
    std::vector<One> extensions;
};

Mirror mirror_of(Store& store);
std::vector<std::uint8_t> encode(Mirror const& mirror);
std::optional<Mirror> decode_mirror(std::vector<std::uint8_t> const& bytes);

}
