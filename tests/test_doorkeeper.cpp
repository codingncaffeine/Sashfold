// The process that opens the machine's local sockets for the window
// (platform/linux/Doorkeeper.h): which bus messages it lets by, and, over a
// bus daemon of the test's own, a browser that has given up opening any.
#include "Test.h"

#include "platform/Confine.h"
#include "platform/linux/Doorkeeper.h"
#include "platform/ReadFile.h"
#include "platform/linux/SecretPlaces.h"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using namespace sashfold;
using namespace sashfold::platform;
using doorkeeper::Door;

namespace {

dbus::Message call_of(std::string destination, std::string interface, std::string member)
{
    dbus::Message message;
    message.serial = 7;
    message.destination = std::move(destination);
    message.path = "/";
    message.interface = std::move(interface);
    message.member = std::move(member);
    return message;
}

dbus::Message match_of(std::string const& rule)
{
    dbus::Message message = call_of("org.freedesktop.DBus", "org.freedesktop.DBus", "AddMatch");
    dbus::Writer body;
    body.string(rule);
    message.signature = "s";
    message.body = body.take();
    return message;
}

void test_policy()
{
    auto const session = [](dbus::Message const& message) { return doorkeeper::bus_call_allowed(Door::SessionBus, message); };
    auto const accessibility = [](dbus::Message const& message) { return doorkeeper::bus_call_allowed(Door::AccessibilityBus, message); };
    std::string const portal = "org.freedesktop.portal.Desktop";
    CHECK(session(call_of(portal, "org.freedesktop.portal.FileChooser", "OpenFile")));
    CHECK(session(call_of(portal, "org.freedesktop.portal.Settings", "ReadOne")));
    CHECK(session(call_of("org.freedesktop.Notifications", "org.freedesktop.Notifications", "Notify")));
    CHECK(session(match_of("type='signal',interface='org.freedesktop.portal.Request'")));
    // What would start a program, or have another started.
    CHECK(!session(call_of("org.freedesktop.systemd1", "org.freedesktop.systemd1.Manager", "StartTransientUnit")));
    CHECK(!session(call_of("org.freedesktop.DBus", "org.freedesktop.DBus", "StartServiceByName")));
    CHECK(!session(call_of("org.freedesktop.DBus", "org.freedesktop.DBus", "UpdateActivationEnvironment")));
    CHECK(!session(call_of(portal, "org.freedesktop.portal.Background", "RequestBackground")));
    CHECK(!session(call_of(portal, "org.freedesktop.portal.OpenURI", "OpenURI")));
    // Another program's secrets, by its name or by its number.
    CHECK(!session(call_of("org.freedesktop.secrets", "org.freedesktop.Secret.Service", "GetSecrets")));
    CHECK(!session(call_of(":1.5", "org.freedesktop.portal.FileChooser", "OpenFile")));
    CHECK(!session(call_of("org.freedesktop.DBus", "org.freedesktop.DBus.Monitoring", "BecomeMonitor")));
    CHECK(!session(call_of("org.freedesktop.DBus", "org.freedesktop.DBus", "RequestName")));
    CHECK(!session(match_of("eavesdrop='true'")));
    CHECK(!session(call_of("org.freedesktop.DBus", "org.freedesktop.DBus", "AddMatch"))); // no rule in it
    // A call that says no interface is a call to any of them.
    CHECK(!session(call_of(portal, "", "OpenFile")));
    // A message that is no answer and has an answer's number.
    dbus::Message posing = call_of("org.freedesktop.systemd1", "org.freedesktop.systemd1.Manager", "StartTransientUnit");
    posing.reply_serial = 3;
    CHECK(!session(posing));
    CHECK(!accessibility(posing));
    dbus::Message known = call_of(portal, "org.freedesktop.portal.Settings", "ReadOne");
    known.reply_serial = 3;
    CHECK(!session(known));
    posing.type = dbus::MessageType::Signal;
    CHECK(!session(posing));
    CHECK(!accessibility(posing));
    // On the accessibility bus the browser answers, announces, and says it is there.
    dbus::Message answer;
    answer.type = dbus::MessageType::MethodReturn;
    answer.serial = 8;
    answer.reply_serial = 4;
    answer.destination = ":1.2";
    CHECK(accessibility(answer));
    CHECK(!session(answer));
    answer.reply_serial = 0;
    CHECK(!accessibility(answer));
    dbus::Message event = call_of("", "org.a11y.atspi.Event.Object", "StateChanged");
    event.type = dbus::MessageType::Signal;
    CHECK(accessibility(event));
    CHECK(accessibility(call_of("org.a11y.atspi.Registry", "org.a11y.atspi.Socket", "Embed")));
    // Other programs' windows are not its to press buttons in.
    CHECK(!accessibility(call_of(":1.9", "org.a11y.atspi.Action", "DoAction")));
}

// Run in a child: the number of the first thing that was not as it should be.
int confined()
{
    if (!doorkeeper::split_off() || !doorkeeper::there())
        return 1;
    if (!keep_to_the_network())
        return 2;
    errno = 0;
    if (::socket(AF_UNIX, SOCK_STREAM, 0) != -1 || errno != EACCES)
        return 3;
    int pair[2];
    if (::socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) != -1)
        return 4;
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0)
        return 5;
    if (int const network = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0); network < 0)
        return 6;
    std::optional<dbus::SocketAddress> const address = dbus::session_bus_address();
    if (!address)
        return 7;
    for (int round = 0; round < 2; ++round) { // and again, once the first has gone
        std::unique_ptr<dbus::Connection> const bus = dbus::Connection::open(*address);
        if (!bus || !bus->unique_name().starts_with(":") || !bus->passes_fds())
            return 8;
        dbus::Service service(*bus);
        if (!service.add_match(std::string("type='signal',interface='org.example.Nothing'")))
            return 9;
        std::optional<dbus::Message> const refused = service.call(
            dbus::Service::method_call("org.freedesktop.systemd1", "/org/freedesktop/systemd1", "org.freedesktop.systemd1.Manager", "StartTransientUnit"), 3000);
        if (!refused || refused->error_name != "org.freedesktop.DBus.Error.AccessDenied")
            return 10;
        if (service.request_name("org.example.Sashfold", 0, 3000))
            return 11;
        // (It reaches the bus, which has no such service to answer.)
        std::optional<dbus::Message> const unanswered = service.call(
            dbus::Service::method_call("org.freedesktop.Notifications", "/org/freedesktop/Notifications", "org.freedesktop.Notifications", "GetCapabilities"), 3000);
        if (!unanswered || unanswered->error_name != "org.freedesktop.DBus.Error.ServiceUnknown")
            return 12;
    }
    std::optional<doorkeeper::Found> const here = doorkeeper::addresses_of("127.0.0.1");
    if (!here || here->addresses.size() != 1 || here->addresses[0].family != AF_INET)
        return 13;
    if (doorkeeper::addresses_of("no such host").has_value())
        return 14;
    // The sound server's door is the connection itself.
    int const sound = doorkeeper::open(Door::Sound);
    char heard = 0;
    if (sound < 0 || ::read(sound, &heard, 1) != 1 || heard != 's')
        return 15;
    if (doorkeeper::open(Door::Display) != -1) // none is running there
        return 16;
    // Files: HOME is a folder of the test's own.
    std::string const home = std::getenv("HOME");
    if (!keep_from_reading(secret_places(), {}))
        return 17;
    std::ofstream(home + "/made-later") << "later";
    if (std::ifstream(home + "/made-later") || read_file(home + "/made-later") != "later")
        return 18;
    if (read_file(home + "/made-later", 3)) // more than was asked for
        return 19;
    if (read_file(home + "/.ssh/id") || read_file(home + "/.ssh/picked") || read_file(home + "/link") || read_file(home + "/.ssh/../.ssh/id"))
        return 30;
    if (doorkeeper::open_file("/etc/passwd") != -1 || doorkeeper::open_file("/proc/self/environ") != -1 || doorkeeper::open_file(home) != -1)
        return 31;
    // Another browser's bookmarks are for bringing in; its cookies are not.
    if (read_file(home + "/.config/chromium/Default/Bookmarks") != "bookmarks" || read_file(home + "/.config/chromium/Default/Cookies"))
        return 32;
    if (read_file(home + "/.mozilla/firefox/one.default/bookmarkbackups/b.jsonlz4") != "backup" || read_file(home + "/.mozilla/firefox/one.default/key4.db"))
        return 33;
    // What the desktop's dialog says was picked, and nothing beside it.
    std::unique_ptr<dbus::Connection> const bus = dbus::Connection::open(*dbus::session_bus_address());
    if (!bus)
        return 34;
    bus->send(match_of("type='signal',interface='org.freedesktop.portal.Request'"));
    bool heard_pick = false;
    for (int tries = 0; tries < 100 && !heard_pick; ++tries) {
        std::optional<dbus::Message> const message = bus->receive(100);
        heard_pick = message && message->member == "Response";
    }
    if (!heard_pick)
        return 35;
    if (read_file(home + "/.ssh/picked") != "picked" || read_file(home + "/.ssh/id"))
        return 36;
    return 0;
}

int exit_code_of(pid_t child)
{
    int status = 0;
    ::waitpid(child, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

void test_confined()
{
    if (::access("/usr/bin/dbus-daemon", X_OK) != 0) {
        std::printf("test_doorkeeper: no dbus-daemon here; the round trip is not run\n");
        return;
    }
    std::error_code error;
    std::filesystem::path const folder = std::filesystem::absolute("doorkeeper-scratch", error);
    std::filesystem::remove_all(folder, error);
    std::filesystem::create_directories(folder, error);
    std::string const name = "sashfold-test-doorkeeper-" + std::to_string(::getpid());
    std::ofstream(folder / "bus.conf") << "<!DOCTYPE busconfig PUBLIC \"-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN\" "
                                          "\"http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd\">\n"
                                          "<busconfig><type>session</type><listen>unix:abstract=" << name << "</listen><auth>EXTERNAL</auth>"
                                          "<policy context=\"default\"><allow send_destination=\"*\" eavesdrop=\"true\"/><allow eavesdrop=\"true\"/>"
                                          "<allow own=\"*\"/></policy></busconfig>\n";
    std::string const config = "--config-file=" + (folder / "bus.conf").string();
    pid_t const daemon = ::fork();
    if (daemon == 0) {
        ::execl("/usr/bin/dbus-daemon", "dbus-daemon", config.c_str(), "--nofork", "--nopidfile", static_cast<char*>(nullptr));
        ::_exit(127);
    }
    ::setenv("DBUS_SESSION_BUS_ADDRESS", ("unix:abstract=" + name).c_str(), 1);
    bool up = false;
    for (int tries = 0; tries < 200 && !up; ++tries) {
        up = dbus::Connection::open(*dbus::session_bus_address()) != nullptr;
        if (!up)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(up);
    if (up) {
        // A sound server that says one letter to whoever comes.
        // (In the temporary folder: a socket's path has room for 107 letters.)
        std::string const server = (std::filesystem::temp_directory_path(error) / (name + ".sound")).string();
        sockaddr_un name_of_server {};
        name_of_server.sun_family = AF_UNIX;
        CHECK(server.size() < sizeof name_of_server.sun_path);
        server.copy(name_of_server.sun_path, sizeof name_of_server.sun_path - 1);
        int const listener = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        CHECK(::bind(listener, reinterpret_cast<sockaddr const*>(&name_of_server), sizeof name_of_server) == 0 && ::listen(listener, 1) == 0);
        ::setenv("PULSE_SERVER", ("unix:" + server).c_str(), 1);
        ::setenv("WAYLAND_DISPLAY", (folder / "no-display").c_str(), 1);
        std::filesystem::path const home = std::filesystem::canonical(folder) / "home";
        auto const put = [&](char const* file, char const* text) {
            std::filesystem::create_directories((home / file).parent_path(), error);
            std::ofstream(home / file) << text;
        };
        put(".ssh/id", "key");
        put(".ssh/picked", "picked");
        put(".config/chromium/Default/Bookmarks", "bookmarks");
        put(".config/chromium/Default/Cookies", "cookies");
        put(".mozilla/firefox/one.default/bookmarkbackups/b.jsonlz4", "backup");
        put(".mozilla/firefox/one.default/key4.db", "keys");
        std::filesystem::create_symlink(home / ".ssh/id", home / "link", error);
        ::setenv("HOME", home.c_str(), 1);
        ::unsetenv("XDG_CONFIG_HOME");
        ::unsetenv("XDG_DATA_HOME");
        // The desktop, which says over and over that one file was picked (and
        // the home folder, which gives nothing in the secret places).
        pid_t const desktop = ::fork();
        if (desktop == 0) {
            std::unique_ptr<dbus::Connection> const bus = dbus::Connection::open(*dbus::session_bus_address());
            dbus::Message said;
            said.type = dbus::MessageType::Signal;
            said.path = "/org/freedesktop/portal/desktop/request/1/x";
            said.interface = "org.freedesktop.portal.Request";
            said.member = "Response";
            said.signature = "ua{sv}";
            dbus::Writer body;
            body.uint32(0);
            body.array(8, [&] {
                body.align(8);
                body.string("uris");
                body.signature("as");
                body.array(4, [&] {
                    body.string("file://" + home.string() + "/.ssh/picked");
                    body.string("file://" + home.string());
                });
            });
            said.body = body.take();
            while (bus && bus->send(dbus::Message(said)) != 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            ::_exit(0);
        }
        pid_t const child = ::fork();
        if (child == 0)
            ::_exit(confined());
        pid_t const speaker = ::fork();
        if (speaker == 0) {
            int const come = ::accept(listener, nullptr, nullptr);
            ::_exit(::write(come, "s", 1) == 1 ? 0 : 1);
        }
        CHECK_EQ(exit_code_of(child), 0);
        ::kill(desktop, SIGKILL);
        ::waitpid(desktop, nullptr, 0);
        ::kill(speaker, SIGKILL);
        ::waitpid(speaker, nullptr, 0);
        ::close(listener);
        std::filesystem::remove(server, error);
    }
    ::kill(daemon, SIGTERM);
    ::waitpid(daemon, nullptr, 0);
    std::filesystem::remove_all(folder, error);
}

}

int main()
{
    test_policy();
    test_confined();
    return test::report("doorkeeper");
}
