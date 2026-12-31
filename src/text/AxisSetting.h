#pragma once

#include <cstdint>

namespace sashfold::text {

// One axis of a variable font, set by font-variation-settings.
struct AxisSetting {
    std::uint32_t tag = 0;
    float value = 0;
    bool operator==(AxisSetting const&) const = default;
};

}
