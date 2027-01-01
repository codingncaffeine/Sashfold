#pragma once
// Native messaging: an extension talking to a program on the computer that
// its maker installed beside it (a password manager's desktop program, a
// download manager). The program is registered the way both browsers have
// it: a small manifest, named after the host, in a folder the browser looks
// in (on Windows, named by the registry), which says where the program is
// and which extensions may start it. The folders are Sashfold's own: a
// program installed for another browser is not touched.
//
// A message either way is its length as four bytes in the machine's order
// and then that many bytes of JSON, on the program's input and output.
#include "ext/Bus.h"
#include "platform/Process.h"

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace sashfold::ext {

class Store;
struct ApiAnswer;
struct Loaded;

struct NativeHost {
    std::string name;
    std::string program; // the path of what is started
    std::string manifest; // the path of the manifest that named it
};

// The host of that name, for that extension: found among the manifests of
// the extension's own kind of browser, and allowing the extension. What is
// wrong, in the words both browsers use, when it is not to be had.
std::optional<NativeHost> find_native_host(std::string_view name, Loaded const& extension, std::string& error);

// The program a request for a host stands for, looked up afresh: what the
// process that starts programs is given (platform/Process.h). The request is
// the kind of browser, the extension's id and the host's name, a line each.
std::optional<platform::ProgramToStart> program_of_native_host(std::string const& asked);

// The folders looked in, in place of the system's (and of the registry):
// a test's own. Empty: the system's again.
void set_native_host_folders(std::vector<std::string> folders);

// The longest message a host may send (as in Chrome), and one may be sent.
constexpr std::uint32_t native_message_from_host_limit = 1024u * 1024u;
constexpr std::uint32_t native_message_to_host_limit = 64u * 1024u * 1024u;

// The hosts that are running, each at the far end of a port of one
// context's or answering one message.
class NativePorts {
public:
    explicit NativePorts(Store& store);
    ~NativePorts();

    // runtime.connectNative: the host started, and the port it is at.
    ApiAnswer connect(Context const& caller, Loaded const& extension, std::string_view name);
    // runtime.sendNativeMessage: the host started for one message and its
    // one answer, which comes later as the reply.
    ApiAnswer send_once(Context const& caller, Loaded const& extension, std::string_view name, std::string_view message_json);

    bool owns(std::uint64_t port);
    // Whether it is a port that context opened: no other may use it.
    bool opened_by(std::uint64_t port, std::uint64_t context);
    // What the extension posts to a port goes to the host.
    void post(std::uint64_t port, std::string_view message_json);
    // The extension closed the port, or the context that held it went.
    void disconnect(std::uint64_t port);
    void left(std::uint64_t context);

private:
    struct Running;
    void retire();

    Store& m_store;
    std::mutex m_mutex;
    std::map<std::uint64_t, std::shared_ptr<Running>> m_ports;
    std::vector<std::shared_ptr<Running>> m_over; // ended: their threads are joined the next time anything is asked
};

}
