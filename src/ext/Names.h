#pragma once

// The addresses of a host by its name, for an extension that asks
// (dns.resolve, which only Firefox has). The system's resolver answers in
// its own time, on a thread of the question's; the answer is left for the
// caller on the bus. While requests go through a proxy no name is looked up
// here: that is the proxy's to do, and asking would tell the network where
// the reader goes.

#include "ext/Bus.h"
#include "platform/Net.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace sashfold {
class JsonValue;
}

namespace sashfold::ext {

struct ApiAnswer;

class Names {
public:
    explicit Names(Bus& bus);
    ~Names(); // questions still under way are let go of

    // `args`: {hostname, flags: [...]}.
    ApiAnswer resolve(Context const& caller, JsonValue const& args);

    // What looks a name up, for a test that has no network to ask.
    using Look = std::function<std::optional<platform::HostAddresses>(std::string const& host)>;
    void set_look(Look look);

private:
    struct Shared;
    std::shared_ptr<Shared> m_shared;
};

}
