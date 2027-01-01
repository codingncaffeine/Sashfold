// libFuzzer harness for what a page says of itself (ui/PageSaid.h): bytes
// from a process nobody vouches for. What is read is said again, and has to
// read the same.

#include "ui/PageSaid.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>

using namespace sashfold::ui;

extern "C" int LLVMFuzzerTestOneInput(std::uint8_t const* data, std::size_t size)
{
    if (std::optional<said::Said> const read = said::decode_said(data, size)) {
        std::vector<std::uint8_t> const again = said::encode(*read);
        std::optional<said::Said> const twice = said::decode_said(again.data(), again.size());
        if (!twice || !(static_cast<said::Where const&>(*twice) == *read))
            std::abort();
    }
    (void)said::decode_where(data, size);
    return 0;
}
