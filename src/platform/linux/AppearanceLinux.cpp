#include "platform/Appearance.h"

// The look the Linux desktop is set to (Appearance.h has the order), asked
// of the desktop portal on a thread of its own: a desktop with no portal
// never holds the window up, and stays light, with motion. The thread
// stays with the portal and hears its SettingChanged signal.

#include "platform/linux/DBus.h"

#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace sashfold::platform {

namespace {

std::atomic<bool> g_dark { false };
std::atomic<bool> g_reduced { false };
std::atomic<bool> g_started { false };

constexpr std::string_view appearance_space = "org.freedesktop.appearance";
constexpr std::string_view gnome_space = "org.gnome.desktop.interface";

// A setting's value as a number, out of the variant (or the variant inside
// a variant, as the older Read answers) the portal sends: a boolean or a
// 32-bit number. Nothing for any other type.
std::optional<std::uint32_t> number_in_variant(dbus::Reader& reader)
{
    std::optional<std::string> type = reader.signature();
    if (type && *type == "v")
        type = reader.signature();
    if (!type || (*type != "b" && *type != "i" && *type != "u") || !reader.align(4))
        return std::nullopt;
    return reader.uint32();
}

// org.freedesktop.portal.Settings.ReadOne, or the older Read.
std::optional<std::uint32_t> portal_read(dbus::Connection& connection, std::string_view space, std::string_view key)
{
    for (char const* member : { "ReadOne", "Read" }) {
        dbus::Writer arguments;
        arguments.string(space);
        arguments.string(key);
        dbus::Message call;
        call.destination = "org.freedesktop.portal.Desktop";
        call.path = "/org/freedesktop/portal/desktop";
        call.interface = "org.freedesktop.portal.Settings";
        call.member = member;
        call.signature = "ss";
        call.body = arguments.take();
        std::uint32_t const serial = connection.send(std::move(call));
        if (serial == 0)
            return std::nullopt;
        for (int waited = 0; waited < 20; ++waited) {
            std::optional<dbus::Message> const answer = connection.receive(100);
            if (connection.closed())
                return std::nullopt;
            if (!answer || answer->reply_serial != serial)
                continue;
            if (answer->type != dbus::MessageType::MethodReturn)
                break; // try the older method, or give up
            dbus::Reader reader(answer->body);
            return number_in_variant(reader);
        }
    }
    return std::nullopt;
}

// What one setting says, taken up: true when what appearance() answers moved.
bool take(std::string_view space, std::string_view key, std::uint32_t value, bool& portal_speaks_of_motion)
{
    if (space == appearance_space && key == "color-scheme") {
        // 1 asks for dark; 0 has no preference and 2 asks for light.
        return g_dark.exchange(value == 1) != (value == 1);
    }
    if (space == appearance_space && key == "reduced-motion") {
        portal_speaks_of_motion = true;
        return g_reduced.exchange(value == 1) != (value == 1);
    }
    if (space == gnome_space && key == "enable-animations" && !portal_speaks_of_motion)
        return g_reduced.exchange(value == 0) != (value == 0);
    return false;
}

void follow_portal(std::function<void()> const& changed)
{
    std::optional<dbus::SocketAddress> const address = dbus::session_bus_address();
    if (!address)
        return;
    std::unique_ptr<dbus::Connection> const connection = dbus::Connection::open(*address);
    if (!connection)
        return;
    {
        dbus::Message match;
        match.destination = "org.freedesktop.DBus";
        match.path = "/org/freedesktop/DBus";
        match.interface = "org.freedesktop.DBus";
        match.member = "AddMatch";
        match.signature = "s";
        dbus::Writer rule;
        rule.string("type='signal',interface='org.freedesktop.portal.Settings',member='SettingChanged',"
                    "path='/org/freedesktop/portal/desktop'");
        match.body = rule.take();
        match.no_reply_expected = true;
        connection->send(std::move(match));
    }
    bool portal_speaks_of_motion = false;
    bool moved = false;
    if (std::optional<std::uint32_t> const scheme = portal_read(*connection, appearance_space, "color-scheme"))
        moved = take(appearance_space, "color-scheme", *scheme, portal_speaks_of_motion) || moved;
    if (std::optional<std::uint32_t> const motion = portal_read(*connection, appearance_space, "reduced-motion"))
        moved = take(appearance_space, "reduced-motion", *motion, portal_speaks_of_motion) || moved;
    else if (std::optional<std::uint32_t> const animates = portal_read(*connection, gnome_space, "enable-animations"))
        moved = take(gnome_space, "enable-animations", *animates, portal_speaks_of_motion) || moved;
    if (moved && changed)
        changed();
    // SettingChanged(namespace, key, value).
    while (!connection->closed()) {
        std::optional<dbus::Message> const signal = connection->receive(60000);
        if (!signal || signal->type != dbus::MessageType::Signal || signal->member != "SettingChanged"
            || signal->interface != "org.freedesktop.portal.Settings")
            continue;
        dbus::Reader reader(signal->body);
        std::optional<std::string> const space = reader.string();
        std::optional<std::string> const key = reader.string();
        if (!space || !key)
            continue;
        std::optional<std::uint32_t> const value = number_in_variant(reader);
        if (value && take(*space, *key, *value, portal_speaks_of_motion) && changed)
            changed();
    }
}

}

void start_appearance_lookup(std::function<void()> changed)
{
    if (g_started.exchange(true))
        return;
    std::thread([changed = std::move(changed)] { follow_portal(changed); }).detach();
}

Appearance appearance()
{
    return { g_dark.load(), g_reduced.load() };
}

}
