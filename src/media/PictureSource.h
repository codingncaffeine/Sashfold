#pragma once

// What shows pictures one after another by a clock of its own, to whoever
// puts them on the screen apart from the page's painting (a page's
// compositor, ui/PageCompositor.h): a video's pipeline, and a picture that
// moves (an animated GIF, PNG or WebP). The one that shows them asks for
// the picture due now, from its own thread, and is told when to ask again.

#include "core/Bitmap.h"
#include "media/Yuv.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace sashfold::media {

// A picture as it is shown by a source that follows a clock: held by
// whoever shows it for as long as it does, and never written again.
struct ShownPicture {
    std::int64_t time_ns = 0;
    std::uint64_t serial = 0; // one more with every picture shown
    int width = 0;
    int height = 0;
    // One of the two: the picture converted for the painter, or as it was
    // decoded (a pipeline that keeps pictures so, for a picture that can
    // be).
    Bitmap bitmap { 0, 0 };
    std::shared_ptr<gpu::YuvPicture const> decoded;
    // The painter's picture either way; a decoded one is converted at the
    // first call.
    Bitmap const& rgba() const { return decoded ? decoded->rgba() : bitmap; }
};

class PictureSource {
public:
    virtual ~PictureSource() = default;

    // The picture due by the source's clock: the newest whose time has
    // come, or the one shown last while none newer is due; null until the
    // first. From any thread.
    virtual std::shared_ptr<ShownPicture const> show() = 0;
    // How long until another picture comes due, as the clock runs now;
    // nothing when none is waiting or the clock stands.
    virtual std::optional<std::chrono::nanoseconds> next_picture_in() const = 0;
    // Called, from any thread, whenever there may be a new picture to show
    // sooner than next_picture_in said.
    virtual void set_waker(std::function<void()> waker) = 0;
    // Whoever shows the pictures makes their colors itself: a source that
    // can hands them over as they were decoded (ShownPicture::decoded).
    virtual void keep_decoded(bool) { }
    // Where the source stands, in words, for the media trace.
    virtual std::string standing() const { return {}; }
};

}
