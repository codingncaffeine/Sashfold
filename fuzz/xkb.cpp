// libFuzzer harness for the keyboard map a Wayland compositor hands over:
// parsed, and a few keys asked about.

#include "platform/linux/Xkb.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

using namespace sashfold::platform;

extern "C" int LLVMFuzzerTestOneInput(std::uint8_t const* data, std::size_t size)
{
    std::optional<xkb::Keymap> const keymap = xkb::Keymap::parse(std::string_view(reinterpret_cast<char const*>(data), size));
    if (!keymap)
        return 0;
    for (std::uint32_t key = 0; key < 64; ++key) {
        for (std::uint32_t const mods : { 0u, 1u, 0x80u, 0xffffffffu })
            (void)xkb::keysym_code_point(keymap->keysym(key, mods, key % 5));
    }
    (void)keymap->modifier_mask("LevelThree");
    return 0;
}
