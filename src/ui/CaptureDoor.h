#pragma once

// The machine's cameras and microphones as a page reaches them. The devices
// are the window's side's; the page's side has cameras and microphones of its
// own that ask for each picture and each stretch of sound with a message of
// bytes (core/Wire.h), so that it may be in another process.
//
// A page has one connection. Through it, it opens only what the window has
// let it have: one device of a kind for each time the reader allowed it
// (Connection::allow), and what they have allowed the site for good.
//
// A camera's pictures go to the page in blocks of shared memory, which belong
// to that page's use of that camera and to nothing else. A page may keep hold
// of a block it was given for as long as it likes, so a block is never used
// for another page's pictures, nor for any once the camera is closed.
//
// The order of Question, Answer and Told is the wire's: a new one goes at its
// end.

#include "core/Wire.h"
#include "platform/Capture.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace sashfold::platform {
class SharedBlock; // platform/SharedMemory.h
}

namespace sashfold::ui::capture {

// The most frames of sound one answer carries, the most devices a page may
// have open, and the most pictures of one camera it may hold.
inline constexpr std::uint32_t most_frames = 16384;
inline constexpr std::size_t most_open = 32;
inline constexpr std::size_t most_held = 16;

// Whether there is anything to capture with at all.
struct Any {
    template<typename Wire> void fields(Wire&) { }
    bool operator==(Any const&) const = default;
};
// These three are answered later, under their number (Told).
struct List {
    std::uint64_t number = 0;
    template<typename Wire> void fields(Wire& wire) { wire(number); }
    bool operator==(List const&) const = default;
};
struct OpenCamera {
    std::uint64_t number = 0;
    std::string site; // the document's origin
    std::string id;
    platform::CameraMode mode;
    template<typename Wire> void fields(Wire& wire) { wire(number, site, id, mode); }
    bool operator==(OpenCamera const&) const = default;
};
struct OpenMicrophone {
    std::uint64_t number = 0;
    std::string site;
    std::string id;
    template<typename Wire> void fields(Wire& wire) { wire(number, site, id); }
    bool operator==(OpenMicrophone const&) const = default;
};
// Of a device that is open, by the number it was given. A camera's latest
// picture, unless it is the one the page has (`seen`).
struct Look {
    std::uint64_t device = 0;
    std::uint64_t seen = 0;
    template<typename Wire> void fields(Wire& wire) { wire(device, seen); }
    bool operator==(Look const&) const = default;
};
// What a microphone has recorded from `at` on, up to `frames` of it.
struct Listen {
    std::uint64_t device = 0;
    std::uint64_t at = 0;
    std::uint32_t frames = 0; // no more than most_frames
    template<typename Wire> void fields(Wire& wire) { wire(device, at, frames); }
    bool operator==(Listen const&) const = default;
};
// How a device is, and nothing of what it sees or hears.
struct How {
    std::uint64_t device = 0;
    template<typename Wire> void fields(Wire& wire) { wire(device); }
    bool operator==(How const&) const = default;
};
// The page no longer holds a picture: its block may be written again.
struct LetGo {
    std::uint64_t device = 0;
    std::uint64_t picture = 0;
    template<typename Wire> void fields(Wire& wire) { wire(device, picture); }
    bool operator==(LetGo const&) const = default;
};
struct Close {
    std::uint64_t device = 0;
    template<typename Wire> void fields(Wire& wire) { wire(device); }
    bool operator==(Close const&) const = default;
};

using Question = std::variant<Any, List, OpenCamera, OpenMicrophone, Look, Listen, How, LetGo, Close>;

// The question could not be read, or is of a device that is not open.
struct Refused {
    template<typename Wire> void fields(Wire&) { }
    bool operator==(Refused const&) const = default;
};
// Yes or no; of a question that is answered later, that it was heard.
struct Says {
    bool yes = false;
    template<typename Wire> void fields(Wire& wire) { wire(yes); }
    bool operator==(Says const&) const = default;
};
// A picture in the block beside the answer or, one of few bytes, in `bytes`.
struct Picture {
    std::uint64_t serial = 0;
    std::int32_t width = 0;
    std::int32_t height = 0;
    std::vector<std::uint8_t> bytes;
    template<typename Wire> void fields(Wire& wire) { wire(serial, width, height, bytes); }
    bool operator==(Picture const&) const = default;
};
struct Seen {
    std::optional<Picture> picture; // none: nothing newer than what the page has
    template<typename Wire> void fields(Wire& wire) { wire(picture); }
    bool operator==(Seen const&) const = default;
};
struct Heard {
    std::uint64_t at = 0; // past the last frame of `samples`
    std::vector<float> samples; // interleaved
    template<typename Wire> void fields(Wire& wire) { wire(at, samples); }
    bool operator==(Heard const&) const = default;
};
struct Is {
    bool ok = false;
    platform::CameraMode mode; // a camera's
    std::uint64_t recorded = 0; // a microphone's
    template<typename Wire> void fields(Wire& wire) { wire(ok, mode, recorded); }
    bool operator==(Is const&) const = default;
};

using Answer = std::variant<Refused, Says, Seen, Heard, Is>;

struct DevicesAre {
    std::uint64_t number = 0;
    std::vector<platform::CaptureDevice> devices;
    template<typename Wire> void fields(Wire& wire) { wire(number, devices); }
    bool operator==(DevicesAre const&) const = default;
};
struct CameraOpened {
    std::uint64_t number = 0;
    std::uint64_t device = 0; // 0: it could not be, and why
    std::string error;
    template<typename Wire> void fields(Wire& wire) { wire(number, device, error); }
    bool operator==(CameraOpened const&) const = default;
};
struct MicrophoneOpened {
    struct One {
        std::uint64_t device = 0;
        std::uint32_t rate = 0;
        std::uint32_t channels = 0;
        template<typename Wire> void fields(Wire& wire) { wire(device, rate, channels); }
        bool operator==(One const&) const = default;
    };
    std::uint64_t number = 0;
    std::optional<One> microphone;
    std::optional<One> played; // Microphone::played
    std::string error;
    template<typename Wire> void fields(Wire& wire) { wire(number, microphone, played, error); }
    bool operator==(MicrophoneOpened const&) const = default;
};

using Told = std::variant<DevicesAre, CameraOpened, MicrophoneOpened>;

// What goes back for a question: bytes, and the block a picture lies in.
struct Answered {
    std::vector<std::uint8_t> bytes;
    std::shared_ptr<platform::SharedBlock> block;
};

// A connection as the page has it, wherever the window is. Safe from any thread.
class Door {
public:
    virtual ~Door() = default;
    // Who hears what is answered later (Told), on any thread.
    virtual void tell(std::function<void(std::vector<std::uint8_t>)> tell) = 0;
    virtual Answered answer(std::vector<std::uint8_t> const& question) = 0;
};

// The window's side of a page's connection. Safe from any thread.
class Connection final : public Door {
public:
    explicit Connection(std::shared_ptr<platform::CaptureDevices> devices);
    ~Connection() override;
    Connection(Connection const&) = delete;
    Connection& operator=(Connection const&) = delete;

    void tell(std::function<void(std::vector<std::uint8_t>)> tell) override;
    Answered answer(std::vector<std::uint8_t> const& question) override;

    // --- For the window alone ---
    void set_devices(std::shared_ptr<platform::CaptureDevices> devices);
    // Whether the reader has allowed a site the "camera" or the "microphone"
    // for good. Asked from any thread.
    void set_allowed(std::function<bool(std::string const& site, std::string_view permission)> allowed);
    // The page may open one of each of these now: a screen with its sound.
    void allow(bool camera, bool microphone, bool display);
    // Every device the page has open is closed, and those on their way are
    // not given to it: the reader has stopped it.
    void close_all();
    std::size_t open() const;

private:
    struct Kept;
    std::shared_ptr<Kept> m_kept; // held by nothing that is on its way
};

// The page's side.
class Asking {
public:
    explicit Asking(std::shared_ptr<Door> connection);
    // Devices like any others to the scripts of a document of that origin;
    // null where there is nothing to capture with.
    std::shared_ptr<platform::CaptureDevices> devices_for(std::string site) const;

private:
    std::shared_ptr<Door> m_connection;
    struct Waiting;
    class Devices;
    std::shared_ptr<Waiting> m_waiting; // for what is answered later
};

}
