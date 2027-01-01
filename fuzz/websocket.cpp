// libFuzzer harness for what a WebSocket server sends after the handshake:
// the input fed to the frame reader in pieces of the size its first byte
// says. Whatever the pieces, the messages must be those of the input fed
// whole.

#include "net/WebSocketFrames.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <vector>

using namespace sashfold::net;

namespace {

std::vector<ws::Incoming> read(std::span<std::uint8_t const> rest, std::size_t piece, int& error)
{
    std::vector<ws::Incoming> all;
    ws::FrameReader reader;
    while (!rest.empty() && reader.error().empty()) {
        reader.feed(rest.first(std::min(piece, rest.size())));
        rest = rest.subspan(std::min(piece, rest.size()));
        while (std::optional<ws::Incoming> incoming = reader.next())
            all.push_back(std::move(*incoming));
    }
    error = reader.error_code();
    return all;
}

}

extern "C" int LLVMFuzzerTestOneInput(std::uint8_t const* data, std::size_t size)
{
    if (size == 0)
        return 0;
    std::span<std::uint8_t const> const bytes(data + 1, size - 1);
    int whole_error = 0;
    int pieces_error = 0;
    std::vector<ws::Incoming> const whole = read(bytes, size, whole_error);
    std::vector<ws::Incoming> const pieces = read(bytes, std::max<std::size_t>(data[0], 1), pieces_error);
    if (whole_error != pieces_error || whole.size() != pieces.size())
        std::abort();
    for (std::size_t i = 0; i < whole.size(); ++i) {
        if (whole[i].opcode != pieces[i].opcode || whole[i].data != pieces[i].data || whole[i].code != pieces[i].code || whole[i].reason != pieces[i].reason)
            std::abort();
    }
    return 0;
}
