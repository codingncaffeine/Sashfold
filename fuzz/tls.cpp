// libFuzzer harness for what a TLS server sends: the records, the handshake
// messages in them and the data after it, for TLS 1.3 and 1.2. The first
// byte is the size of the pieces the rest is fed in. It is linked with a copy
// of the engine in which nothing is encrypted and every signature holds, so
// that the input is read all the way in (src/net/tls/Tls13.cpp).

#include "net/tls/Tls13.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>

using namespace sashfold;

extern "C" int LLVMFuzzerTestOneInput(std::uint8_t const* data, std::size_t size)
{
    if (size == 0)
        return 0;
    tls::TlsConfig config;
    config.server_name = "localhost";
    config.private_key.fill(0x41);
    config.p256_private_key.fill(0x42);
    config.p384_private_key.fill(0x43);
    config.mlkem_seed.fill(0x44);
    config.client_random.fill(0x45);
    config.session_id.fill(0x46);
    config.offer_post_quantum = false; // its keys are most of the time a run takes
    config.verify_chain = [](std::vector<tls::Certificate> const&, std::string&) { return true; };
    config.on_ticket = [](tls::Ticket) {};
    config.on_session = [](tls::Session12) {};
    tls::TlsEngine engine(std::move(config));
    (void)engine.start();
    std::span<std::uint8_t const> rest(data + 1, size - 1);
    std::size_t const piece = std::max<std::size_t>(data[0], 1) * 8;
    while (!rest.empty()) {
        std::span<std::uint8_t const> const now = rest.first(std::min(piece, rest.size()));
        rest = rest.subspan(now.size());
        tls::TlsOutput out;
        if (!engine.feed(now, out) || engine.state() == tls::TlsState::Closed)
            break;
    }
    if (engine.connected())
        (void)engine.close_notify();
    return 0;
}
