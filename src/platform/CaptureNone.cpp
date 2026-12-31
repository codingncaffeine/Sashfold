#include "platform/Capture.h"

// Capture where this build cannot reach the machine's cameras and
// microphones yet: there are none, and a page that asks is told so.

namespace sashfold::platform {

std::vector<CaptureDevice> list_capture_devices() { return {}; }

std::shared_ptr<Camera> open_system_camera(std::string const&, CameraMode const&, std::string& error)
{
    error = "this build has no way to reach the machine's cameras";
    return nullptr;
}

std::shared_ptr<Microphone> open_system_microphone(std::string const&, std::string& error)
{
    error = "this build has no way to reach the machine's microphones";
    return nullptr;
}

std::unique_ptr<CaptureWatch> watch_capture_devices(std::function<void()>) { return nullptr; }

}
