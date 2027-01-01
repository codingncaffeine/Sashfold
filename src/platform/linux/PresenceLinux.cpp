#include "platform/Presence.h"

#include "platform/linux/DBus.h"

#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <thread>

// Whether the screen is locked, as the desktop's screen saver says it:
// ActiveChanged(boolean), which both KDE and GNOME send as they lock and
// unlock. (How long the computer has gone unused comes through the window:
// WindowWayland.cpp.)

namespace sashfold::platform {

namespace {

std::atomic<bool> g_allowed = false;
std::atomic<bool> g_following = false;

constexpr char const* screen_savers[] = { "org.freedesktop.ScreenSaver", "org.gnome.ScreenSaver" };

void follow_screen_saver()
{
    std::optional<dbus::SocketAddress> const address = dbus::session_bus_address();
    std::unique_ptr<dbus::Connection> const connection = address ? dbus::Connection::open(*address) : nullptr;
    if (!connection)
        return;
    for (char const* const name : screen_savers) {
        dbus::Message match;
        match.destination = "org.freedesktop.DBus";
        match.path = "/org/freedesktop/DBus";
        match.interface = "org.freedesktop.DBus";
        match.member = "AddMatch";
        match.signature = "s";
        dbus::Writer rule;
        rule.string(std::string("type='signal',sender='") + name + "',interface='" + name + "',member='ActiveChanged'");
        match.body = rule.take();
        match.no_reply_expected = true;
        connection->send(std::move(match));
    }
    while (!connection->closed()) {
        std::optional<dbus::Message> const signal = connection->receive(60000);
        if (!signal || signal->type != dbus::MessageType::Signal || signal->member != "ActiveChanged" || signal->signature != "b"
            || (signal->interface != screen_savers[0] && signal->interface != screen_savers[1]))
            continue;
        dbus::Reader reader(signal->body);
        if (std::optional<bool> const active = reader.boolean())
            set_locked(*active);
    }
    set_locked(false); // nobody is left to say that it was unlocked
}

}

void allow_following_presence()
{
    g_allowed = true;
}

void follow_presence()
{
    if (g_allowed && !g_following.exchange(true))
        std::thread(follow_screen_saver).detach();
}

}
