#pragma once

// What goes between two windows, and between two message ports, whose pages are
// in two processes: plain values that are written on a line (core/Wire.h), by
// way of the browser's window, which looks at each of them and knows where the
// other side is.

#include <compare>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace sashfold::bindings {

// A message port whose other end is in another process (Ports.cpp): the channel
// between the two goes by a name, which the process that made it gives it.
struct PortName {
    std::uint64_t process = 0;
    std::uint64_t number = 0;
    template<typename Wire> void fields(Wire& wire) { wire(process, number); }
    auto operator<=>(PortName const&) const = default;
};
struct PortEnd {
    PortName of;
    std::uint8_t end = 0; // 0 or 1
    template<typename Wire> void fields(Wire& wire) { wire(of, end); }
    auto operator<=>(PortEnd const&) const = default;
};
struct PortDeed {
    PortEnd to;
    bool closed = false; // the other end is, and nothing more comes from it
    std::vector<std::uint8_t> message; // message_to_wire
    std::vector<PortEnd> ports; // the ends that go along with it
    template<typename Wire> void fields(Wire& wire) { wire(to, closed, message, ports); }
    bool operator==(PortDeed const&) const = default;
};
// A window that a page opened, and that page: by the page that made it and its
// number there.
struct OpenerLinkName {
    std::uint64_t engine = 0; // of the page that made it; 0: a link that is here
    std::uint64_t number = 0;
    auto operator<=>(OpenerLinkName const&) const = default;
};

// What the window at one side does to the one at the other, or says of itself,
// as it goes between the two: by way of the browser's window, which looks at
// each and knows where the other side is.
struct WindowDeed {
    enum class What : std::uint8_t {
        Message, // window.postMessage
        Navigate, // its location is set
        Close,
        Focus,
        There, // a document of the side that says it has come
        Severed, // a policy has cut the two apart
        Disowned, // the opened window has set its opener to null
    };
    What what = What::Message;
    bool to_opened = false; // the side it is done to; of the last three, the one that says it
    std::string origin; // of who does it; of There, its document's
    std::optional<std::string> required; // Message: the origin it is meant for; none: any
    std::string address; // Navigate
    std::string referrer; // and what it gives for one
    std::uint8_t policy = 0; // There: the document's net::OpenerPolicy
    std::vector<std::uint8_t> message; // Message: message_to_wire
    std::vector<PortEnd> ports; // the ends of channels that go along with it
    template<typename Wire> void fields(Wire& wire)
    {
        wire.word(what, What::Disowned);
        wire(to_opened, origin, required, address, referrer, policy, message, ports);
    }
    bool operator==(WindowDeed const&) const = default;
};
// How things stand with a link, for a process that is to have it.
struct OpenerLinkState {
    OpenerLinkName name;
    std::string opener_origin;
    std::uint8_t opener_policy = 0;
    bool severed = false;
    bool disowned = false;
    bool closed = false;
    bool opener_gone = false;
};

}
