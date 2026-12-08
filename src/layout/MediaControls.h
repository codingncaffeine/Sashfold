#pragma once

// The controls a media element shows when it has the controls attribute
// (HTML §4.8.11.13): a bar to play and pause, a timeline that shows how
// far playback has come and how much is buffered and that seeks where it
// is pressed or dragged, the time, and buttons for the sound and (for a
// video) full screen. Laid out as Chrome lays them out: an <audio> is the
// bar alone, a rounded 300 by 54 box; a <video> has it over the bottom of
// its picture, on a shade, shown while the video is paused, pointed at or
// focused, and hidden a few seconds after the pointer leaves it playing.
//
// The shell keeps one view per element and writes it again in place as
// playback moves; layout hands it to the painter with the box it fills,
// and the same geometry answers which part a press lands on.

#include <cmath>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace sashfold::text {
class FontStack;
}

namespace sashfold::layout {

enum class MediaControlsPart {
    None, // outside the controls
    Body, // a video's picture, away from the bar: a press plays or pauses
    Play,
    Timeline,
    Mute,
    Volume, // the volume slider beside the sound button (a video's, while pointed at)
    Fullscreen,
};

struct MediaControlsView {
    bool paused = true;
    bool ended = false;
    bool waiting = false;
    bool muted = false;
    bool failed = false;
    bool fullscreen = false;
    double position = 0;
    double duration = std::numeric_limits<double>::quiet_NaN();
    double volume = 1;
    std::vector<std::pair<double, double>> buffered;
    // What the reader is doing with it.
    bool bar_shown = true; // a video's bar is up
    MediaControlsPart hover = MediaControlsPart::None;
    bool focused = false;
    // The timeline held down and dragged: where it shows, 0 to 1, ahead of
    // the seek it asks for.
    std::optional<double> scrubbing;
    bool operator==(MediaControlsView const&) const = default;
};

// Where each part is, in the coordinates of the box the controls fill
// (device px). A part that does not fit the box is left empty.
struct MediaControlsGeometry {
    struct Box {
        float x = 0;
        float y = 0;
        float width = 0;
        float height = 0;
        bool empty() const { return width <= 0 || height <= 0; }
        bool contains(float px, float py) const { return !empty() && px >= x && px < x + width && py >= y && py < y + height; }
    };
    Box bar; // the whole bar (an audio element's whole box)
    Box play;
    Box time; // where the time is written, left aligned
    Box timeline; // the track, its height the line drawn
    Box timeline_hit; // taller than the line, to be easy to press
    Box mute;
    Box volume; // the slider's track; empty unless shown
    Box volume_hit;
    Box fullscreen;
    float text_size = 13; // device px
    float icon = 16; // an icon's side, device px
};

// `fonts` measure the time as it will be written; without them it is
// taken at a sans face's width.
MediaControlsGeometry media_controls_geometry(float x, float y, float width, float height, bool video, float scale,
    MediaControlsView const& view, text::FontStack const* fonts = nullptr);

// The part at a point, and for the timeline and the volume slider where
// along them, 0 to 1.
struct MediaControlsHit {
    MediaControlsPart part = MediaControlsPart::None;
    double along = 0;
};
MediaControlsHit media_controls_hit(MediaControlsGeometry const& geometry, bool video, MediaControlsView const& view, float px, float py);

// "1:05 / 3:20" (hours when the length has them); the position alone when
// the length is not known or endless.
std::string media_time_text(double position, double duration);

}
