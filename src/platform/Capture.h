#pragma once

// The capture seam: the machine's cameras and microphones, for a page that
// the reader has let use them. On Linux a camera is a V4L2 device, read
// through the kernel's own interface, and a microphone is a recording
// stream of the sound server's (platform/linux/Capture*.cpp). Where nothing
// is implemented yet the machine has no devices, and a page is told so.
//
// Whoever uses a device pulls from it: a camera has a latest picture, and a
// microphone a ring of samples that each listener reads at a place of its
// own. Neither ever blocks. A device is in use for as long as somebody
// holds it, and is let go, its light with it, when the last one does.

#include "core/Bitmap.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace sashfold::platform {

struct CameraMode {
    int width = 0;
    int height = 0;
    double rate = 30; // pictures a second, at most
    // (core/Wire.h)
    template<typename Wire> void fields(Wire& wire) { wire(width, height, rate); }
    friend bool operator==(CameraMode const&, CameraMode const&) = default;
};

struct CaptureDevice {
    enum class Kind : std::uint8_t {
        Microphone,
        Camera,
        Display, // a screen, for getDisplayMedia()
    };
    Kind kind = Kind::Microphone;
    std::string id; // the system's name for it: never shown to a page
    std::string label; // what a person calls it
    std::string group; // the same for devices that are one piece of hardware
    bool preferred = false; // the system's default of its kind
    // A camera or a display.
    std::vector<CameraMode> modes;
    std::string facing; // "user", "environment", or empty when it is not known
    // A microphone.
    unsigned rate = 48000;
    unsigned channels = 1;
    double latency = 0.02; // seconds
    bool voice = false; // its noise and its level can be seen to; else it is heard as it is
    bool echo = false; // and what is played can be taken out of it
    // A display: the microphone's id that gives the sound it plays, when one does.
    std::string sound;
    // (core/Wire.h)
    template<typename Wire> void fields(Wire& wire)
    {
        wire.word(kind, Kind::Display);
        wire(id, label, group, preferred, modes, facing, rate, channels, latency, voice, echo, sound);
    }
    friend bool operator==(CaptureDevice const&, CaptureDevice const&) = default;
};

class Camera {
public:
    struct Frame {
        std::shared_ptr<Bitmap const> picture; // null before the first
        std::uint64_t serial = 0; // moves with each picture
    };
    virtual ~Camera() = default;
    virtual Frame latest() = 0;
    virtual CameraMode mode() const = 0;
    // False once the device has gone: unplugged, or taken away.
    virtual bool ok() const = 0;
};

class Microphone {
public:
    virtual ~Microphone() = default;
    virtual unsigned rate() const = 0;
    virtual unsigned channels() const = 0;
    // How many frames have been recorded since it was opened: where a new
    // listener begins.
    virtual std::uint64_t recorded() const = 0;
    // Copies interleaved frames from `at` on, as many as have been recorded
    // and fit, and moves `at` past them. A listener that fell behind what
    // the ring still holds goes on from the oldest sample there is.
    virtual std::size_t read(std::uint64_t& at, std::span<float> interleaved) = 0;
    virtual bool ok() const = 0;
    // What the loudspeakers play meanwhile, recorded at the same rate, or
    // null where that is not known.
    virtual std::shared_ptr<Microphone> played() const { return nullptr; }
};

// What a host gives its pages to capture with. Finding and opening devices
// waits on hardware, so each answer is given to a callback, once, now or
// later and on any thread.
class CaptureDevices {
public:
    virtual ~CaptureDevices() = default;
    virtual void list(std::function<void(std::vector<CaptureDevice>)> done) = 0;
    // Null, with why, for one that is gone or that something else is using.
    virtual void open_camera(std::string const& id, CameraMode const& mode,
        std::function<void(std::shared_ptr<Camera>, std::string error)> done) = 0;
    virtual void open_microphone(std::string const& id, std::function<void(std::shared_ptr<Microphone>, std::string error)> done) = 0;
};

// The machine's own devices, asked directly: these wait, and are called
// from a thread that may (never the window's or a page's).
std::vector<CaptureDevice> list_capture_devices();
std::shared_ptr<Camera> open_system_camera(std::string const& id, CameraMode const& mode, std::string& error);
std::shared_ptr<Microphone> open_system_microphone(std::string const& id, std::string& error);

// Says when a camera or a microphone has come or gone, on a thread of its
// own, until it is let go. Null where that cannot be known.
class CaptureWatch {
public:
    virtual ~CaptureWatch() = default;
};
std::unique_ptr<CaptureWatch> watch_capture_devices(std::function<void()> changed);

// Devices that are not there, for a headless run and the tests: two cameras,
// two microphones and a screen, running on the clock the caller gives (in
// milliseconds). A picture is a moving test card and a sound a quiet tone.
// No hardware is ever touched.
std::shared_ptr<CaptureDevices> virtual_capture_devices(std::function<double()> now_ms);

}
