#pragma once

// The machine's cameras and microphones as the browser's pages share them.
// Everything that waits on a device — finding them, opening one, letting it
// go — is done on a thread of the hub's own, never on a page's or the
// window's. A camera runs once however many tracks look through it: at the
// largest size and rate any of them asked for, which the others cut down.

#include "platform/Capture.h"

#include <memory>

namespace sashfold::ui {

// `list` and `open_camera` stand in for the machine's own in a test.
struct CaptureSource {
    std::vector<platform::CaptureDevice> (*list)() = platform::list_capture_devices;
    std::shared_ptr<platform::Camera> (*open_camera)(std::string const& id, platform::CameraMode const& mode, std::string& error) = platform::open_system_camera;
    std::shared_ptr<platform::Microphone> (*open_microphone)(std::string const& id, std::string& error) = platform::open_system_microphone;
};
std::shared_ptr<platform::CaptureDevices> make_capture_hub(CaptureSource source = {});

}
