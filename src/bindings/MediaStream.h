#pragma once

// Media Capture and Streams' objects, for the files that make or use them:
// the media element that shows a stream (Media.cpp), the canvas that is
// captured as one (Canvas.cpp), Web Audio's source and destination nodes
// (WebAudio.cpp) and the structured clone that carries a track to another
// window (StructuredClone.cpp). MediaStream.cpp is where they live.

#include "bindings/Internal.h"
#include "media/Constraints.h"
#include "media/Resampler.h"
#include "platform/Capture.h"

#include <atomic>
#include <memory>
#include <string>
#include <vector>

namespace sashfold::bindings {

class MediaStreamObject;

// The sound of a track, as those who listen to it have it: a context's
// render thread reads it while the page's thread mutes it or ends it.
struct TrackSound {
    std::shared_ptr<platform::Microphone> from;
    std::atomic<bool> enabled { true };
    std::atomic<bool> live { true };
};

// One who listens to a track, from now on, at a rate and with channels of
// their own. A track that is disabled is heard as silence. Used from one
// thread, whichever that is.
class TrackListener {
public:
    TrackListener(std::shared_ptr<TrackSound> sound, unsigned rate, unsigned channels);
    // Takes in what has been recorded since, and says how many frames wait.
    std::size_t ready();
    // Mixes the first of them into the buffer, as many as fit.
    void add_to(std::span<float> interleaved);
    // Passes over what was recorded until now.
    void from_now();
    std::shared_ptr<TrackSound> const& sound() const { return m_sound; }

private:
    std::shared_ptr<TrackSound> m_sound;
    std::shared_ptr<platform::Microphone> m_from; // held past the track's end
    unsigned m_rate;
    unsigned m_channels;
    std::uint64_t m_at;
    std::unique_ptr<media::Resampler> m_resampler;
    std::vector<float> m_taken;
    std::vector<float> m_mixed;
    std::vector<float> m_waiting;
};

class MediaStreamTrackObject final : public EventTargetObject {
public:
    MediaStreamTrackObject(js::Object* prototype, Realm::Internals& in);
    ~MediaStreamTrackObject() override;
    void trace(js::Tracer& tracer) override;

    Realm::Internals& in;
    std::weak_ptr<bool> alive; // the realm's
    bool video = false;
    std::string id;
    std::string label;
    bool enabled = true;
    bool muted = false;
    bool ended = false;

    // Where it comes from: a camera (a canvas and a screen are seen as one),
    // or a microphone.
    std::shared_ptr<platform::Camera> camera;
    std::shared_ptr<TrackSound> sound;
    // The device, for a track of getUserMedia() or getDisplayMedia(): its
    // description, the ways it can run, and which of them was chosen.
    std::optional<platform::CaptureDevice> device;
    std::vector<media::Candidate> candidates;
    media::Constraints constraints;
    media::Settings settings;
    // What a captured canvas is, kept for the canvas attribute, and asked
    // for a frame by requestFrame().
    js::Object* canvas = nullptr;
    std::function<void()> request_frame;

    // The streams it is in, told when it ends.
    std::vector<MediaStreamObject*> streams;

    // The picture last made of the camera's: cut and scaled to the
    // settings, or black while the track is disabled.
    platform::Camera::Frame made;
    std::uint64_t made_from = 0;
    bool made_enabled = true;
    double made_at = -1e12;
};

class MediaStreamObject final : public EventTargetObject {
public:
    explicit MediaStreamObject(js::Object* prototype)
        : EventTargetObject(prototype)
    {
    }
    void trace(js::Tracer& tracer) override;
    bool active() const;

    std::string id;
    std::vector<MediaStreamTrackObject*> tracks;
    // The media elements playing it (their states), told of every change.
    std::vector<js::Object*> players;
};

// What a track shows now: null before its first frame. The serial moves
// with each new picture.
platform::Camera::Frame track_picture(MediaStreamTrackObject&);

MediaStreamObject* new_media_stream(Realm::Internals&, std::vector<MediaStreamTrackObject*> tracks);
// A live track with an id of its own; the caller gives it its source.
MediaStreamTrackObject* new_media_track(Realm::Internals&, bool video, std::string label, std::string_view interface = "MediaStreamTrack");
// The source has nothing more to give: the track ends, and says so.
void end_media_track(MediaStreamTrackObject&);

// A MediaStreamTrack on its way to another window (Media Capture Extensions,
// "Transferable MediaStreamTrack"): the same track, of the same id, over
// there, and an ended one here. A captured canvas's stays with its canvas.
struct MediaTrackCopy {
    bool video = false;
    std::string id;
    std::string label;
    bool enabled = true;
    bool muted = false;
    std::shared_ptr<platform::Camera> camera;
    std::shared_ptr<platform::Microphone> microphone;
    std::optional<platform::CaptureDevice> device;
    std::vector<media::Candidate> candidates;
    media::Constraints constraints;
    media::Settings settings;
};
bool transferable_media_track(js::Object const&);
// Null for one that has ended, which has nothing left to send.
std::shared_ptr<MediaTrackCopy const> take_media_track(js::Object&);
// Nothing in a realm that has no such tracks (a worker's).
std::optional<js::Value> media_track_from_copy(Realm::Internals&, MediaTrackCopy const&);

// Media.cpp: a stream an element plays has gained, lost or ended a track.
void media_stream_changed(js::Object* element_state);
// Canvas.cpp: the pictures of a canvas as it is drawn on, at most `rate` a
// second when that is given, only when asked for when it is 0. Nothing for
// a canvas whose pixels the page may not read.
struct CanvasCapture {
    std::shared_ptr<platform::Camera> camera;
    std::function<void()> request_frame;
};
std::optional<CanvasCapture> capture_canvas(Realm::Internals&, dom::Element& canvas, std::optional<double> rate);

}
