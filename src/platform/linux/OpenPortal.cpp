// A file opened, or shown in its folder, by the desktop portal
// (xdg-desktop-portal, OpenURI.OpenFile and OpenURI.OpenDirectory): the
// file goes over the bus as a descriptor, and the desktop does the opening.
// Where the portal cannot show a folder, the file manager's own interface
// (org.freedesktop.FileManager1.ShowItems) is asked instead.
#include "platform/OpenFile.h"

#include "platform/linux/DBus.h"

#include <chrono>
#include <fcntl.h>
#include <thread>
#include <unistd.h>

namespace sashfold::platform {

namespace {

// Sends a call and waits a few seconds for its answer: whether it was a
// return and not an error.
bool answered(dbus::Connection& connection, dbus::Message call)
{
    std::uint32_t const serial = connection.send(std::move(call));
    if (serial == 0)
        return false;
    auto const asked = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - asked < std::chrono::seconds(5)) {
        std::optional<dbus::Message> const message = connection.receive(200);
        if (connection.closed())
            return false;
        if (message && message->reply_serial == serial)
            return message->type == dbus::MessageType::MethodReturn;
    }
    return false;
}

// "file://" and the path, with what an address cannot hold as %xx.
std::string file_uri(std::string const& path)
{
    static constexpr char digits[] = "0123456789ABCDEF";
    std::string uri = "file://";
    for (char const ch : path) {
        auto const c = static_cast<unsigned char>(ch);
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '/' || c == '-' || c == '.' || c == '_' || c == '~') {
            uri += ch;
        } else {
            uri += '%';
            uri += digits[c >> 4];
            uri += digits[c & 15];
        }
    }
    return uri;
}

bool ask_desktop(std::string const& path, OpenAs how)
{
    std::optional<dbus::SocketAddress> const address = dbus::session_bus_address();
    std::unique_ptr<dbus::Connection> const connection = address ? dbus::Connection::open(*address) : nullptr;
    if (!connection)
        return false;
    if (connection->passes_fds()) {
        // A file to open is read by whoever opens it; one to be shown in
        // its folder is only named.
        int const fd = ::open(path.c_str(), (how == OpenAs::File ? O_RDONLY : O_PATH) | O_CLOEXEC);
        if (fd >= 0) {
            dbus::Writer arguments;
            arguments.string(""); // no parent window named
            arguments.uint32(0); // the file descriptor: the first passed
            arguments.array(8, [] { }); // no options
            dbus::Message call;
            call.destination = "org.freedesktop.portal.Desktop";
            call.path = "/org/freedesktop/portal/desktop";
            call.interface = "org.freedesktop.portal.OpenURI";
            call.member = how == OpenAs::File ? "OpenFile" : "OpenDirectory";
            call.signature = "sha{sv}";
            call.body = arguments.take();
            call.fds = { fd };
            bool const taken = answered(*connection, std::move(call));
            ::close(fd); // the bus holds its own copy
            if (taken)
                return true;
        }
    }
    if (how != OpenAs::InFolder)
        return false;
    // The file manager itself: ShowItems(uris, startup id).
    dbus::Writer arguments;
    arguments.array(4, [&] { arguments.string(file_uri(path)); });
    arguments.string("");
    dbus::Message call;
    call.destination = "org.freedesktop.FileManager1";
    call.path = "/org/freedesktop/FileManager1";
    call.interface = "org.freedesktop.FileManager1";
    call.member = "ShowItems";
    call.signature = "ass";
    call.body = arguments.take();
    return answered(*connection, std::move(call));
}

}

void open_with_desktop(std::string path, OpenAs how, std::function<void(bool taken)> done)
{
    std::thread([path = std::move(path), how, done = std::move(done)] {
        bool const taken = ask_desktop(path, how);
        if (done)
            done(taken);
    }).detach();
}

}
