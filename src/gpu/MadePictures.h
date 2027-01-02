#pragma once

// The pictures on the GPU that a page paints in, or its video decoder writes
// to, and the window then draws. Their memory is made by the window: a page
// asks for a picture of a size and is given a number and a descriptor to take
// the memory over by, and when something is painted there it says the number.
// So how large a picture is, and in what memory, is never the page's word.
//
// The window keeps what it made until the page is done with it, and what it
// draws from until it has drawn. There is one of these for the pages that
// share the window's process, and one for each process of pages, which can so
// say no number of another's. In such a process it is the same to its pages,
// and asks the window for each picture.

#include "gpu/YuvPicture.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>

namespace sashfold::gpu {

class MadePictures : public std::enable_shared_from_this<MadePictures> {
public:
    enum class Kind : std::uint8_t {
        Colors, // four bytes a pixel, painted in
        Luma, // one byte: the planes of a video's frame
        Chroma, // two bytes
    };
    // The most pixels one may have (8192 x 8192), and the most there may be.
    static constexpr std::int64_t most_pixels = std::int64_t { 1 } << 26;
    static constexpr std::size_t most_pictures = 8192;
    static constexpr std::uint64_t most_bytes = std::uint64_t { 4 } << 30;

    // Who makes them: the window's device, by whoever owns it. Called on any
    // thread. False when it cannot.
    using Maker = std::function<bool(Kind kind, int width, int height, SharedPlanes::Plane& into)>;
    void set_maker(void const* owner, DeviceIdentity const& device, Maker maker);
    void withdraw_maker(void const* owner);
    // The device whose pictures it makes; none where it makes none.
    std::optional<DeviceIdentity> device() const;

    MadePictures() = default;
    // For a process of pages: numbers of its own, for what the maker of
    // `window` makes.
    explicit MadePictures(std::shared_ptr<MadePictures> window);
    // In such a process: who is asked for one (0: it is not to be had), and
    // who hears that one is done with. Said once, before any is wanted.
    using Asker = std::function<std::uint64_t(Kind kind, DeviceIdentity const& device, int width, int height, SharedPlanes::Plane& into)>;
    void ask_elsewhere(Asker asker, std::function<void(std::uint64_t number)> done);

    // --- For a page ---
    // One to paint in, on the GPU the page's own device is of; null when it
    // is not to be had. Done with when it is let go.
    std::shared_ptr<SharedImage const> image(DeviceIdentity const& device, int width, int height);
    std::shared_ptr<SharedPlanes const> planes(DeviceIdentity const& device, int width, int height);
    void done(std::uint64_t number);

    // --- For the window ---
    // One made for who asked from elsewhere: its number, or 0. The descriptor
    // in `into` is the caller's to close.
    std::uint64_t make(Kind kind, DeviceIdentity const& device, int width, int height, SharedPlanes::Plane& into);
    // What is under a number a page said, to draw from; null when it is none
    // of that kind.
    std::shared_ptr<SharedImage const> image_said(std::uint64_t number) const;
    std::shared_ptr<SharedPlanes const> planes_said(std::uint64_t luma, std::uint64_t chroma) const;

    struct Counts {
        std::size_t pictures = 0;
        std::uint64_t bytes = 0;
    };
    Counts counts() const;

private:
    struct Made {
        Kind kind = Kind::Colors;
        // (Its descriptor is closed with it.)
        std::shared_ptr<SharedImage const> image;
    };
    std::shared_ptr<SharedImage const> said(std::uint64_t number, Kind kind) const;

    std::shared_ptr<MadePictures> const m_window;
    Asker m_asker;
    std::function<void(std::uint64_t)> m_done;
    mutable std::mutex m_mutex;
    void const* m_owner = nullptr;
    DeviceIdentity m_device;
    Maker m_maker;
    std::unordered_map<std::uint64_t, Made> m_made;
    std::uint64_t m_bytes = 0;
    std::uint64_t m_last = 0;
};

// The window's.
std::shared_ptr<MadePictures> const& made_pictures();

}
