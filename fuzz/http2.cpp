// libFuzzer harness for what an HTTP/2 server sends: the input fed to the
// frame reader in pieces, every frame checked and its fields read as its
// type has them, and the header blocks taken through one HPACK decoder, as
// a connection's are. The first byte is the size of the pieces.

#include "net/Hpack.h"
#include "net/Http2.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

using namespace sashfold::net;

extern "C" int LLVMFuzzerTestOneInput(std::uint8_t const* data, std::size_t size)
{
    if (size == 0)
        return 0;
    std::size_t const piece = std::max<std::size_t>(data[0], 1);
    std::span<std::uint8_t const> rest(data + 1, size - 1);
    hpack::Decoder decoder;
    (void)decoder.decode(rest); // the input as one header block
    h2::FrameReader reader;
    while (!rest.empty()) {
        std::span<std::uint8_t const> const now = rest.first(std::min(piece, rest.size()));
        rest = rest.subspan(now.size());
        reader.feed(now);
        while (std::optional<h2::Frame> const frame = reader.next()) {
            if (h2::check_frame(*frame))
                continue;
            if (frame->is(h2::FrameType::Headers))
                (void)decoder.decode(h2::frame_content(*frame));
            else if (frame->is(h2::FrameType::Continuation))
                (void)decoder.decode(frame->payload); // no padding of its own, as the session reads it
            else if (frame->is(h2::FrameType::Data))
                (void)h2::frame_content(*frame);
            else if (frame->is(h2::FrameType::Settings)) {
                h2::FrameError error;
                (void)h2::parse_settings(*frame, error);
            } else if (frame->is(h2::FrameType::Goaway))
                (void)h2::parse_goaway(*frame);
            else if (frame->is(h2::FrameType::RstStream))
                (void)h2::parse_rst_stream(*frame);
            else if (frame->is(h2::FrameType::WindowUpdate))
                (void)h2::parse_window_update(*frame);
        }
        if (reader.error())
            break;
    }
    return 0;
}
