#pragma once

// The one way out of the browser to the other programs on this machine.
//
// A process that may open any local socket may ask the session's service
// manager to start a program for it, or a key agent to sign for it, whatever
// else has been taken from it. So the window's process gives up opening them
// (platform/Confine.h's keep_to_the_network), and a process split off before
// that, which holds no page, does it instead. It is asked for a door by its
// kind and never by an address:
//
//   the display server and the sound server: the connection itself;
//   the session's bus and the accessibility bus: a connection that carries
//   only the calls this browser makes (bus_call_allowed). Every message is
//   read and written anew, so the bus never sees a byte that was not
//   understood here;
//   a file, opened for reading, unless it is in a place where secrets are
//   kept (platform/linux/SecretPlaces.h) and the reader did not pick it in
//   the desktop's own dialog;
//   a host's addresses, which the system's resolver finds over local sockets
//   of its own.

#include "platform/linux/DBus.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace sashfold::platform::doorkeeper {

enum class Door : char {
    Display = 'D',
    Sound = 'S',
    SessionBus = 'B',
    AccessibilityBus = 'A',
    Names = 'N',
    File = 'F',
};

// Splits the process off. Called with one thread running, once what the
// environment says of the servers is settled. False when it cannot be.
bool split_off();
// Whether there is one: if so every door below is asked of it.
bool there();

// A connected socket, the caller's to close; -1 when there is none to be had.
int open(Door door);

// A file of the home folder, by its whole path, opened for reading: one made
// since the browser gave up opening those itself. -1 when it may not be had.
int open_file(std::string const& path);

struct Address {
    int family = 0;
    int socktype = 0;
    int protocol = 0;
    std::vector<std::uint8_t> bytes; // a sockaddr
};
struct Found {
    std::string canonical_name; // where it was asked for
    std::vector<Address> addresses; // in the resolver's order
};
// Nothing when the name has no address.
std::optional<Found> addresses_of(std::string const& host, bool canonical_name = false);

// Whether a message from the browser may go to that bus.
bool bus_call_allowed(Door bus, dbus::Message const& message);

}
