// libFuzzer harness for the message bus: the input decoded as messages, each
// encoded again and judged, its body walked as the file dialog's answer.

#include "platform/linux/DBus.h"
#include "platform/linux/Doorkeeper.h"
#include "platform/linux/FileChooserPortal.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <string_view>

using namespace sashfold::platform;

extern "C" int LLVMFuzzerTestOneInput(std::uint8_t const* data, std::size_t size)
{
    std::span<std::uint8_t const> rest(data, size);
    (void)dbus::parse_address(std::string_view(reinterpret_cast<char const*>(data), size));
    for (int messages = 0; messages < 16; ++messages) {
        std::size_t used = 0;
        bool malformed = false;
        std::optional<dbus::Message> const message = dbus::decode(rest, used, malformed);
        if (malformed || used == 0)
            break;
        rest = rest.subspan(used);
        if (!message)
            continue;
        (void)paths_chosen(*message);
        bool const allowed = doorkeeper::bus_call_allowed(doorkeeper::Door::SessionBus, *message);
        // What is passed on is read at the other end as what was judged here.
        std::vector<std::uint8_t> const again = dbus::encode(*message);
        std::size_t used_again = 0;
        bool wrong = false;
        std::optional<dbus::Message> const same = dbus::decode(again, used_again, wrong);
        if (allowed && (!same || !doorkeeper::bus_call_allowed(doorkeeper::Door::SessionBus, *same)))
            std::abort();
    }
    return 0;
}
