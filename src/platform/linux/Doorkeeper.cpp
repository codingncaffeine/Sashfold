#include "platform/linux/Doorkeeper.h"

#include "platform/Confine.h"
#include "platform/linux/FileChooserPortal.h"
#include "platform/linux/PulseConnection.h"
#include "platform/linux/SecretPlaces.h"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string_view>
#include <thread>
#include <utility>

#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace sashfold::platform::doorkeeper {

namespace {

int g_keeper = -1;

constexpr std::size_t longest_request = 4097; // a kind and a path

// One message with at most one descriptor beside it.
bool send_one(int socket, std::span<std::uint8_t const> bytes, int file)
{
    iovec part { const_cast<std::uint8_t*>(bytes.data()), bytes.size() };
    msghdr message {};
    message.msg_iov = &part;
    message.msg_iovlen = 1;
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))] {};
    if (file >= 0) {
        message.msg_control = control;
        message.msg_controllen = sizeof control;
        cmsghdr* const header = CMSG_FIRSTHDR(&message);
        header->cmsg_level = SOL_SOCKET;
        header->cmsg_type = SCM_RIGHTS;
        header->cmsg_len = CMSG_LEN(sizeof(int));
        std::memcpy(CMSG_DATA(header), &file, sizeof file);
    }
    ssize_t sent = -1;
    while ((sent = ::sendmsg(socket, &message, MSG_NOSIGNAL)) < 0 && errno == EINTR) { }
    return sent == static_cast<ssize_t>(bytes.size());
}

// Reads once, with the descriptors that came beside. Those past `most` are
// closed.
ssize_t receive_with_files(int socket, std::span<std::uint8_t> into, std::vector<int>& files, std::size_t most)
{
    iovec part { into.data(), into.size() };
    msghdr message {};
    message.msg_iov = &part;
    message.msg_iovlen = 1;
    alignas(cmsghdr) char control[CMSG_SPACE(16 * sizeof(int))] {};
    message.msg_control = control;
    message.msg_controllen = sizeof control;
    ssize_t got = -1;
    while ((got = ::recvmsg(socket, &message, MSG_CMSG_CLOEXEC)) < 0 && errno == EINTR) { }
    if (got < 0)
        return got;
    for (cmsghdr* header = CMSG_FIRSTHDR(&message); header != nullptr; header = CMSG_NXTHDR(&message, header)) {
        if (header->cmsg_level != SOL_SOCKET || header->cmsg_type != SCM_RIGHTS)
            continue;
        std::size_t const count = (header->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (std::size_t i = 0; i < count; ++i) {
            int file = -1;
            std::memcpy(&file, CMSG_DATA(header) + i * sizeof(int), sizeof file);
            if (files.size() < most)
                files.push_back(file);
            else
                ::close(file);
        }
    }
    return got;
}

int connected(std::string const& path)
{
    sockaddr_un address {};
    address.sun_family = AF_UNIX;
    if (path.empty() || path.size() >= sizeof address.sun_path)
        return -1;
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    int const file = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (file >= 0 && ::connect(file, reinterpret_cast<sockaddr const*>(&address), sizeof address) != 0) {
        ::close(file);
        return -1;
    }
    return file;
}

std::string display_path()
{
    char const* const display = std::getenv("WAYLAND_DISPLAY");
    std::string path = display != nullptr && *display ? display : "wayland-0";
    if (path.front() == '/')
        return path;
    char const* const runtime = std::getenv("XDG_RUNTIME_DIR");
    return runtime != nullptr && *runtime ? std::string(runtime) + "/" + path : std::string();
}

// --- Files -----------------------------------------------------------------------

// What the reader picked in the desktop's dialog, as the desktop said it.
std::mutex g_picked_lock;
std::vector<std::string> g_picked;

void note_picked(dbus::Message const& message)
{
    if (message.type != dbus::MessageType::Signal || message.interface != "org.freedesktop.portal.Request" || message.member != "Response")
        return;
    for (std::string const& path : paths_chosen(message)) {
        std::error_code error;
        std::filesystem::path const whole = std::filesystem::canonical(path, error);
        std::lock_guard const lock(g_picked_lock);
        if (!error && g_picked.size() < 65536)
            g_picked.push_back(whole.string());
    }
}

// Judged by where the opened file really is, not by what it was asked for as.
bool may_be_read(std::string const& path)
{
    std::vector<std::string> const places = secret_places();
    bool const of_a_home = [&] {
        for (char const* const name : { "HOME", "XDG_CONFIG_HOME", "XDG_DATA_HOME" }) {
            char const* const folder = std::getenv(name);
            std::error_code error;
            if (folder != nullptr && *folder == '/' && is_under(path, std::filesystem::weakly_canonical(folder, error).string()))
                return true;
        }
        return false;
    }();
    if (!of_a_home)
        return false; // the browser opens what it may of the rest itself
    auto const secret = [&](std::string const& one) {
        return std::any_of(places.begin(), places.end(), [&](std::string const& place) { return is_under(one, place); });
    };
    if (!secret(path) || is_bookmarks_of_a_browser(path))
        return true;
    // A folder picked gives what is under it only when it is itself in such a
    // place: whoever picks their whole home folder did not mean their keys.
    std::lock_guard const lock(g_picked_lock);
    return std::any_of(g_picked.begin(), g_picked.end(), [&](std::string const& picked) { return secret(picked) && is_under(path, picked); });
}

void fetch_file(std::string const& path, int socket)
{
    int file = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
    struct stat what {};
    char real[4097];
    ssize_t length = -1;
    if (file >= 0 && ::fstat(file, &what) == 0 && S_ISREG(what.st_mode))
        length = ::readlink(("/proc/self/fd/" + std::to_string(file)).c_str(), real, sizeof real);
    bool const given = length > 0 && static_cast<std::size_t>(length) < sizeof real && may_be_read(std::string(real, static_cast<std::size_t>(length)));
    std::uint8_t const word = given ? 'y' : 'n';
    send_one(socket, { &word, 1 }, given ? file : -1);
    if (file >= 0)
        ::close(file);
    ::close(socket);
}

// --- The buses -------------------------------------------------------------------

std::optional<dbus::SocketAddress> accessibility_address()
{
    if (char const* const given = std::getenv("AT_SPI_BUS_ADDRESS"); given != nullptr && *given)
        return dbus::parse_address(given);
    std::optional<dbus::SocketAddress> const session = dbus::session_bus_address();
    std::unique_ptr<dbus::Connection> const bus = session ? dbus::Connection::open(*session) : nullptr;
    if (!bus)
        return std::nullopt;
    dbus::Service asker(*bus);
    std::optional<dbus::Message> const reply = asker.call(dbus::Service::method_call("org.a11y.Bus", "/org/a11y/bus", "org.a11y.Bus", "GetAddress"), 3000);
    if (!reply || reply->type != dbus::MessageType::MethodReturn)
        return std::nullopt;
    dbus::Reader body(reply->body);
    std::optional<std::string> const given = body.string();
    return given ? dbus::parse_address(*given) : std::nullopt;
}

bool write_all(int socket, std::span<std::uint8_t const> bytes)
{
    while (!bytes.empty()) {
        ssize_t const sent = ::send(socket, bytes.data(), bytes.size(), MSG_NOSIGNAL);
        if (sent < 0 && errno == EINTR)
            continue;
        if (sent <= 0)
            return false;
        bytes = bytes.subspan(static_cast<std::size_t>(sent));
    }
    return true;
}

bool write_text(int socket, std::string_view text)
{
    return write_all(socket, { reinterpret_cast<std::uint8_t const*>(text.data()), text.size() });
}

// The bus's side of the handshake, for the browser: who it is was borne out
// by its being handed this socket. What came after BEGIN is left in `rest`.
bool greet(int socket, std::vector<std::uint8_t>& rest)
{
    std::string heard;
    for (;;) {
        std::size_t const end = heard.find("\r\n");
        if (end == std::string::npos) {
            std::uint8_t bytes[512];
            ssize_t const got = heard.size() > 4096 ? 0 : ::recv(socket, bytes, sizeof bytes, 0);
            if (got < 0 && errno == EINTR)
                continue;
            if (got <= 0)
                return false;
            heard.append(reinterpret_cast<char const*>(bytes), static_cast<std::size_t>(got));
            continue;
        }
        std::string line = heard.substr(0, end);
        heard.erase(0, end + 2);
        if (!line.empty() && line.front() == '\0')
            line.erase(0, 1);
        if (line == "BEGIN") {
            rest.assign(heard.begin(), heard.end());
            return true;
        }
        std::string_view const answer = line.starts_with("AUTH EXTERNAL") ? "OK 00000000000000000000000000000000\r\n"
            : line == "NEGOTIATE_UNIX_FD"                                 ? "AGREE_UNIX_FD\r\n"
                                                                          : "ERROR\r\n";
        if (!write_text(socket, answer))
            return false;
    }
}

// Carries messages between the browser's end and the bus until either goes.
void carry(Door kind, int socket)
{
    std::optional<dbus::SocketAddress> const address = kind == Door::SessionBus ? dbus::session_bus_address() : accessibility_address();
    std::shared_ptr<dbus::Connection> const bus = address ? dbus::Connection::open(*address) : nullptr;
    std::vector<std::uint8_t> pending;
    if (!bus || !greet(socket, pending)) {
        ::close(socket);
        return;
    }
    // What the bus says goes to the browser as it was read. (One thread
    // writes what the bus sends and one what is answered here: a lock.)
    auto const writing = std::make_shared<std::mutex>();
    auto const tell = [socket, writing](dbus::Message const& message) {
        std::lock_guard const lock(*writing);
        return write_all(socket, dbus::encode(message));
    };
    int over[2] = { -1, -1 };
    if (::pipe2(over, O_CLOEXEC) != 0) {
        ::close(socket);
        return;
    }
    std::thread hearing([&] {
        for (;;) {
            std::optional<dbus::Message> const message = bus->receive(-1, over[0]);
            if (message && kind == Door::SessionBus)
                note_picked(*message); // before the browser hears of it
            if (message ? !tell(*message) : true)
                break;
        }
        ::shutdown(socket, SHUT_RDWR); // the other half ends too
    });
    std::vector<int> files;
    bool going = true;
    while (going) {
        std::size_t used = 0;
        bool malformed = false;
        std::optional<dbus::Message> message = dbus::decode(pending, used, malformed);
        if (malformed)
            break;
        if (used != 0) {
            pending.erase(pending.begin(), pending.begin() + static_cast<std::ptrdiff_t>(used));
            if (!message)
                break; // one that does not parse: nothing after it is believed
            // Its descriptors are the first that came and were not yet taken.
            std::size_t const own = std::min<std::size_t>(message->fd_count, files.size());
            message->fds.assign(files.begin(), files.begin() + static_cast<std::ptrdiff_t>(own));
            files.erase(files.begin(), files.begin() + static_cast<std::ptrdiff_t>(own));
            message->sender.clear();
            bool const call = message->type == dbus::MessageType::MethodCall;
            if (call && message->destination == "org.freedesktop.DBus" && message->member == "Hello") {
                // (The bus was greeted as this connection was made.)
                dbus::Writer name;
                name.string(bus->unique_name());
                dbus::Message reply;
                reply.type = dbus::MessageType::MethodReturn;
                reply.serial = 1;
                reply.reply_serial = message->serial;
                reply.sender = "org.freedesktop.DBus";
                reply.destination = bus->unique_name();
                reply.signature = "s";
                reply.body = name.take();
                going = tell(reply);
            } else if (own == message->fd_count && bus_call_allowed(kind, *message)) {
                going = bus->forward(*message);
            } else if (call && !message->no_reply_expected) {
                dbus::Writer words;
                words.string("The browser makes no such call.");
                dbus::Message reply;
                reply.type = dbus::MessageType::Error;
                reply.serial = 1;
                reply.reply_serial = message->serial;
                reply.error_name = "org.freedesktop.DBus.Error.AccessDenied";
                reply.sender = "org.freedesktop.DBus";
                reply.destination = bus->unique_name();
                reply.signature = "s";
                reply.body = words.take();
                going = tell(reply);
            }
            for (int const file : message->fds)
                ::close(file);
            continue;
        }
        std::uint8_t bytes[16384];
        ssize_t const got = receive_with_files(socket, bytes, files, 16);
        if (got <= 0)
            break;
        pending.insert(pending.end(), bytes, bytes + got);
    }
    (void)!::write(over[1], "x", 1);
    hearing.join();
    for (int const file : files)
        ::close(file);
    ::close(over[0]);
    ::close(over[1]);
    ::close(socket);
}

// --- Names -----------------------------------------------------------------------

void put32(std::vector<std::uint8_t>& out, std::uint32_t value)
{
    std::uint8_t bytes[4];
    std::memcpy(bytes, &value, sizeof bytes);
    out.insert(out.end(), bytes, bytes + sizeof bytes);
}

// The answer: the length of the canonical name and the name, then each address
// as its family, type, protocol and length, and its bytes.
void look_up(std::string const& host, bool canonical_name, int socket)
{
    addrinfo hints {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    hints.ai_flags = canonical_name ? AI_CANONNAME : 0;
    addrinfo* results = nullptr;
    std::vector<std::uint8_t> out;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &results) == 0) {
        std::string_view const name = results->ai_canonname != nullptr ? std::string_view(results->ai_canonname) : std::string_view();
        put32(out, static_cast<std::uint32_t>(name.size()));
        out.insert(out.end(), name.begin(), name.end());
        for (addrinfo const* entry = results; entry != nullptr; entry = entry->ai_next) {
            if ((entry->ai_family != AF_INET && entry->ai_family != AF_INET6) || entry->ai_addrlen > sizeof(sockaddr_storage))
                continue;
            put32(out, static_cast<std::uint32_t>(entry->ai_family));
            put32(out, static_cast<std::uint32_t>(entry->ai_socktype));
            put32(out, static_cast<std::uint32_t>(entry->ai_protocol));
            put32(out, static_cast<std::uint32_t>(entry->ai_addrlen));
            auto const* const bytes = reinterpret_cast<std::uint8_t const*>(entry->ai_addr);
            out.insert(out.end(), bytes, bytes + entry->ai_addrlen);
        }
        freeaddrinfo(results);
    }
    write_all(socket, out);
    ::close(socket);
}

// ---------------------------------------------------------------------------------

// Each request comes with the socket its answer is for, and is seen to on a
// thread of its own: a name that takes its time holds up nothing else.
[[noreturn]] void serve(int requests)
{
    for (;;) {
        std::uint8_t request[longest_request];
        std::vector<int> files;
        ssize_t const length = receive_with_files(requests, request, files, 1);
        if (length <= 0)
            ::_exit(0); // the browser has gone
        if (files.empty())
            continue;
        int const socket = files[0];
        auto const door = static_cast<Door>(request[0]);
        try {
            if (door == Door::SessionBus || door == Door::AccessibilityBus) {
                std::thread(carry, door, socket).detach();
                continue;
            }
            if (door == Door::Names && length > 2) {
                std::string host(reinterpret_cast<char const*>(request) + 2, static_cast<std::size_t>(length) - 2);
                std::thread(look_up, std::move(host), request[1] == 'c', socket).detach();
                continue;
            }
            if (door == Door::File && length > 1) {
                std::string path(reinterpret_cast<char const*>(request) + 1, static_cast<std::size_t>(length) - 1);
                std::thread(fetch_file, std::move(path), socket).detach();
                continue;
            }
        } catch (std::exception const&) { // no thread to be had
            ::close(socket);
            continue;
        }
        if (door == Door::Display || door == Door::Sound) {
            int const server = connected(door == Door::Display ? display_path() : pulse::server_path());
            std::uint8_t const word = server >= 0 ? 'y' : 'n';
            send_one(socket, { &word, 1 }, server);
            if (server >= 0)
                ::close(server);
        }
        ::close(socket);
    }
}

// Asks, and gives the end the answer comes on.
int ask(Door door, std::string_view more)
{
    int ends[2];
    if (g_keeper < 0 || more.size() + 1 > longest_request || ::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) != 0)
        return -1;
    std::vector<std::uint8_t> request { static_cast<std::uint8_t>(door) };
    request.insert(request.end(), more.begin(), more.end());
    bool const asked = send_one(g_keeper, request, ends[1]);
    ::close(ends[1]);
    if (!asked) {
        ::close(ends[0]);
        return -1;
    }
    return ends[0];
}

}

bool bus_call_allowed(Door bus, dbus::Message const& message)
{
    using dbus::MessageType;
    auto const is = [&](std::string_view destination, std::string_view interface, std::initializer_list<std::string_view> members) {
        return message.destination == destination && message.interface == interface
            && std::find(members.begin(), members.end(), message.member) != members.end();
    };
    if (message.type != MessageType::MethodCall) {
        // Only on the accessibility bus is the browser asked anything, and has
        // it anything to announce. An answer is one in every respect: a signal
        // with a call's number in it has passed for an answer elsewhere.
        if (bus != Door::AccessibilityBus)
            return false;
        bool const answer = message.type == MessageType::MethodReturn || message.type == MessageType::Error;
        return answer == (message.reply_serial != 0) && (answer || message.destination.empty());
    }
    if (message.reply_serial != 0)
        return false;
    if (is("org.freedesktop.DBus", "org.freedesktop.DBus", { "AddMatch", "RemoveMatch" })) {
        // (A match may ask to hear what is said between others.)
        dbus::Reader body(message.body);
        std::optional<std::string> const rule = message.signature == "s" ? body.string() : std::nullopt;
        return rule && rule->find("eavesdrop") == std::string::npos;
    }
    if (bus == Door::AccessibilityBus) {
        return is("org.a11y.atspi.Registry", "org.a11y.atspi.Socket", { "Embed", "Unembed" })
            || is("org.a11y.atspi.Registry", "org.a11y.atspi.Registry", { "GetRegisteredEvents" });
    }
    constexpr std::string_view portal = "org.freedesktop.portal.Desktop";
    return is(portal, "org.freedesktop.portal.Settings", { "Read", "ReadOne", "ReadAll" })
        || is(portal, "org.freedesktop.portal.FileChooser", { "OpenFile", "SaveFile" })
        || is(portal, "org.freedesktop.portal.Print", { "Print", "PreparePrint" })
        || is(portal, "org.freedesktop.portal.OpenURI", { "OpenFile", "OpenDirectory" })
        || is(portal, "org.freedesktop.portal.Request", { "Close" })
        || is("org.freedesktop.FileManager1", "org.freedesktop.FileManager1", { "ShowItems" })
        || is("org.a11y.Bus", "org.a11y.Bus", { "GetAddress" })
        || is("org.freedesktop.Notifications", "org.freedesktop.Notifications",
            { "Notify", "CloseNotification", "GetCapabilities", "GetServerInformation" });
}

bool split_off()
{
    int ends[2];
    if (g_keeper >= 0 || ::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, ends) != 0)
        return false;
    pid_t const pid = ::fork();
    if (pid < 0) {
        ::close(ends[0]);
        ::close(ends[1]);
        return false;
    }
    if (pid == 0) {
        ::close(ends[0]);
        std::signal(SIGPIPE, SIG_IGN);
        // It reads what the browser sends it, so it is kept in too: it
        // writes no file. (Starting programs was given up before the split.)
        keep_writes_to({});
        serve(ends[1]);
    }
    ::close(ends[1]);
    g_keeper = ends[0];
    return true;
}

bool there() { return g_keeper >= 0; }

namespace {

// The one descriptor an answer brings.
int handed_over(int socket)
{
    std::uint8_t word = 0;
    std::vector<int> files;
    receive_with_files(socket, { &word, 1 }, files, 1);
    ::close(socket);
    return files.empty() ? -1 : files[0];
}

}

int open(Door door)
{
    int const socket = ask(door, {});
    return socket < 0 || door == Door::SessionBus || door == Door::AccessibilityBus ? socket : handed_over(socket);
}

int open_file(std::string const& path)
{
    int const socket = path.find('\0') == std::string::npos ? ask(Door::File, path) : -1;
    return socket < 0 ? -1 : handed_over(socket);
}

std::optional<Found> addresses_of(std::string const& host, bool canonical_name)
{
    int const socket = ask(Door::Names, (canonical_name ? "c" : "-") + host);
    if (socket < 0)
        return std::nullopt;
    std::vector<std::uint8_t> bytes;
    for (;;) {
        std::uint8_t some[4096];
        ssize_t const got = ::recv(socket, some, sizeof some, 0);
        if (got < 0 && errno == EINTR)
            continue;
        if (got <= 0 || bytes.size() > 1u << 20)
            break;
        bytes.insert(bytes.end(), some, some + got);
    }
    ::close(socket);
    Found out;
    std::uint32_t name_length = 0;
    if (bytes.size() < sizeof name_length)
        return std::nullopt;
    std::memcpy(&name_length, bytes.data(), sizeof name_length);
    if (name_length > bytes.size() - sizeof name_length)
        return std::nullopt;
    out.canonical_name.assign(reinterpret_cast<char const*>(bytes.data()) + sizeof name_length, name_length);
    for (std::size_t at = sizeof name_length + name_length; at + 16 <= bytes.size();) {
        std::uint32_t head[4];
        std::memcpy(head, bytes.data() + at, sizeof head);
        at += sizeof head;
        if (head[3] > sizeof(sockaddr_storage) || head[3] > bytes.size() - at)
            break;
        out.addresses.push_back({ static_cast<int>(head[0]), static_cast<int>(head[1]), static_cast<int>(head[2]),
            { bytes.begin() + static_cast<std::ptrdiff_t>(at), bytes.begin() + static_cast<std::ptrdiff_t>(at + head[3]) } });
        at += head[3];
    }
    if (out.addresses.empty())
        return std::nullopt;
    return out;
}

}
