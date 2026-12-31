#pragma once

// The two halves of the capture seam on Linux (platform/Capture.h): the
// sound server's sources and the kernel's video devices.

#include "platform/Capture.h"

#include <string>
#include <string_view>
#include <vector>

namespace sashfold::platform {

// The microphones the sound server knows, its default first. A source that
// only repeats what a device plays (a monitor) is not one.
std::vector<CaptureDevice> pulse_microphones();

// The cameras under a sysfs folder, spoken to through the nodes of a device
// folder: /sys/class/video4linux and /dev, or a test's own.
std::vector<CaptureDevice> v4l2_cameras(std::string const& sysfs_root = "/sys/class/video4linux", std::string const& device_root = "/dev");

// The piece of hardware a path under /sys/devices belongs to: the USB
// device whose interfaces its camera and its microphone are, else the path's
// own device. The same for both halves, so that a page can tell that a
// microphone is a camera's.
std::string hardware_of(std::string_view sysfs_path);

// The kernel's calls the camera makes, for a test to answer in its place.
struct V4l2Calls {
    int (*open)(char const* path, int flags);
    int (*close)(int fd);
    int (*control)(int fd, unsigned long request, void* argument); // ioctl
    void* (*map)(std::size_t length, int fd, long long offset); // null when it fails
    int (*unmap)(void* address, std::size_t length);
    // Whether a picture waits, within the time given: 1, 0, or -1 for a device that is gone.
    int (*wait)(int fd, int wake, int wait_ms);
};
V4l2Calls const& kernel_v4l2_calls();
std::vector<CameraMode> v4l2_modes(V4l2Calls const& calls, int fd);
std::shared_ptr<Camera> open_v4l2_camera(V4l2Calls const& calls, std::string const& path, CameraMode const& mode, std::string& error);

}
