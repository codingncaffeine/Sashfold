#pragma once

// What a form that posts sends along with its navigation.

#include <cstdint>
#include <string>
#include <vector>

namespace sashfold::net {

// The body, the type it is sent as, and the origin of the document that
// submitted it (for the Origin header; "null" for a document that has none
// to give).
struct PostedForm {
    std::string content_type;
    std::vector<std::uint8_t> body;
    std::string origin;
    template<typename Wire> void fields(Wire& wire) { wire(content_type, body, origin); } // (core/Wire.h)
};

}
