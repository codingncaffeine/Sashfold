#include "bindings/Internal.h"
#include "bindings/NodeSupport.h"

#include "bindings/Eme.h"
#include "bindings/Fetching.h"
#include "bindings/MediaStream.h"

#include "core/Bitmap.h"
#include "core/TraceClock.h"
#include "js/Runtime.h"
#include "media/AudioDecoder.h"
#include "media/ClearKey.h"
#include "media/FrameDecoder.h"
#include "media/StreamBuffer.h"
#include "media/VideoPipeline.h"
#include "media/Wav.h"
#include "platform/Audio.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Media: the media element's own state (HTML §4.8.11) — loading, the ready
// state, the playback position kept against the clock, seeking, the play
// promises and the events each change fires — and Media Source Extensions
// over it: MediaSource, SourceBuffer, SourceBufferList, TimeRanges. A page
// hands a SourceBuffer bytes; media::StreamBuffer files them as coded
// frames; the element reads what is buffered from there. The element can
// only be fed through a MediaSource: any other source fails to load, as it
// does in a browser without a decoder for it.

namespace sashfold::bindings {

namespace {

using media::StreamBuffer;
using media::TimeRange;
using media::TimeRanges;

constexpr double tick_ms = 50;
constexpr double video_tick_ms = 8; // half a 60 fps frame
// The longest playback waits after a start or a seek for the video's
// pictures (a decoder that makes none does not hold the sound longer), and
// how many it waits for besides the one shown: a decoder that starts again
// is slow for its first few.
constexpr double preroll_limit_ms = 1000;
constexpr std::size_t preroll_pictures = 3;
// Coded frames are handed to the pipeline this far ahead of the position,
// and pictures made this far ahead: a frame's picture is ready before its
// time comes, and a page that stops appending still has a second of it.
constexpr std::int64_t nanoseconds = 1'000'000'000;
constexpr std::int64_t handover_ahead_ns = 1'000'000'000;
constexpr std::int64_t pictures_ahead_ns = 250'000'000;
constexpr double time_update_ms = 250;
constexpr double enough_ahead_seconds = 3.0;
constexpr double future_ahead_seconds = 0.05;

enum ReadyState : int { HaveNothing = 0,
    HaveMetadata = 1,
    HaveCurrentData = 2,
    HaveFutureData = 3,
    HaveEnoughData = 4 };
enum NetworkState : int { NetworkEmpty = 0,
    NetworkIdle = 1,
    NetworkLoading = 2,
    NetworkNoSource = 3 };

// Whether this build answers that it plays anything: it does, sound and
// picture, unless SASHFOLD_MEDIA=0 asks for a page to be told it cannot —
// to compare a page without it, or to step around a fault in it.
bool playback_enabled()
{
    static bool const enabled = [] {
        char const* const value = std::getenv("SASHFOLD_MEDIA");
        return value == nullptr || value[0] != '0';
    }();
    return enabled;
}

// The pipeline's own account on stderr, under SASHFOLD_MEDIA_TRACE=1: what a
// page asked for, what it appended and what became of it.
bool tracing()
{
    static bool const enabled = [] {
        char const* const value = std::getenv("SASHFOLD_MEDIA_TRACE");
        return value != nullptr && value[0] == '1';
    }();
    return enabled;
}

void trace(std::string const& line)
{
    if (tracing())
        std::cerr << "media: " + trace_stamp() + line + "\n"; // one write: other threads trace too
}

// The event being dispatched and the page's functions that were running, on
// one line, for a call the trace names: which of a player's paths asked to
// play or to pause, and in answer to what.
std::string called_from(Realm::Internals& in)
{
    if (!tracing())
        return {};
    std::string text;
    if (in.current_event.is_object()) {
        if (auto const* const event = dynamic_cast<EventObject const*>(in.current_event.as_object()))
            text = " in a " + event->type + " event";
    }
    std::string stack = in.interpreter.stack_text(js::Value::undefined(), 64);
    std::size_t const first_line_end = stack.find('\n');
    if (first_line_end == std::string::npos)
        return text;
    stack = stack.substr(first_line_end);
    for (std::size_t here = stack.find("\n    at "); here != std::string::npos; here = stack.find("\n    at ", here))
        stack.replace(here, 8, " <- ");
    return text + stack;
}

// Which media element a traced call went to: a player may keep more than one.
std::string on(dom::Element const& element)
{
    if (!tracing())
        return {};
    std::ostringstream text;
    text << " on " << element.local_name();
    if (dom::Attr const* const classes = element.find_attribute("class"); classes != nullptr && !classes->value.empty())
        text << "." << classes->value.substr(0, classes->value.find(' '));
    text << "@" << static_cast<void const*>(&element) << (element.is_connected() ? "" : " (not in a document)");
    return text.str();
}

class MediaSourceObject;

class TimeRangesObject final : public js::Object {
public:
    TimeRangesObject(js::Object* prototype, TimeRanges the_ranges)
        : Object(prototype, Class::Host)
        , ranges(std::move(the_ranges))
    {
    }
    TimeRanges ranges;
};

// A media element's state, kept by its wrapper for the element's life.
struct MediaFetch;

class MediaStateObject final : public js::Object {
public:
    explicit MediaStateObject(NodeWrapper& the_wrapper)
        : Object(nullptr, Class::Host)
        , wrapper(&the_wrapper)
    {
    }
    NodeWrapper* wrapper;
    MediaSourceObject* source = nullptr;
    int ready_state = HaveNothing;
    int network_state = NetworkEmpty;
    bool paused = true;
    bool seeking = false;
    bool ended_fired = false;
    bool loaded_data = false;
    double duration = std::nan("");
    // The playback position as of `position_at` on the realm's clock; it
    // moves with the clock only while `advancing`.
    double position = 0;
    double position_at = 0;
    bool advancing = false;
    double playback_rate = 1;
    double default_playback_rate = 1;
    double volume = 1;
    bool muted = false;
    double last_time_update = 0;
    double last_time_update_position = -1; // what the last periodic timeupdate reported
    double last_progress = -1e12; // when the element last said progress
    std::string current_src; // what the resource selection chose, "" until it ran
    bool preserves_pitch = true;
    // The element's track lists, made when first asked for; none has a track.
    js::Value text_tracks = js::Value::undefined();
    js::Value audio_tracks = js::Value::undefined();
    js::Value video_tracks = js::Value::undefined();
    // requestVideoFrameCallback: each called once, with the next picture shown.
    std::vector<std::pair<std::uint32_t, js::Value>> frame_callbacks;
    std::uint32_t next_frame_callback = 1;
    std::uint32_t video_width = 0;
    std::uint32_t video_height = 0;
    TimeRanges played;
    js::Value error = js::Value::null();
    std::vector<std::pair<js::Value, js::Value>> play_promises; // resolve, reject
    bool timer_armed = false;
    bool load_considered = false; // the src the parser gave it has been looked at
    // The <source> child being tried, or tried last (its wrapper), while the
    // element has no src; and whether every one has failed, so that the next
    // one put in is tried (HTML §4.8.11.5, mode "children").
    js::Value candidate = js::Value::undefined();
    bool awaiting_source = false;
    // A file preload="none" keeps from being fetched until it is played.
    std::optional<net::Url> deferred;
    // HTML's can autoplay flag: the autoplay attribute starts the element
    // once a load, until the page or the reader plays or pauses it.
    bool can_autoplay = true;
    bool leaving = false; // taken out of its document: looked at in a task
    std::uint64_t loads = 0; // how often the load algorithm has run
    std::uint64_t generation = 0;

    // A file the element fetched whole, and the way out to the speakers it
    // is played through. The device is opened when playing begins and let
    // go with the element; where the machine has no sound server there is
    // none, and the element plays silently against the clock, which is what
    // a browser does on a machine with no sound card.
    std::shared_ptr<media::Sound const> sound;
    std::shared_ptr<platform::AudioDevice> device; // (shared with the clock a host's compositor reads)
    bool device_tried = false;
    double sound_base = 0; // where in the sound the open stream began
    std::size_t fed_frames = 0; // of the sound, handed to the device

    // Sound from a MediaSource, decoded as it is played: the decoder, what
    // it made that the device has not taken yet (with the frames at its
    // head still to be thrown away after a seek's pre-roll), and the
    // presentation time of the next coded frame to read.
    // A file the element plays by itself (a src that is not WAVE), filed by
    // the same buffer a MediaSource's SourceBuffer uses: as its parts come
    // (a host with loader threads), or whole.
    std::unique_ptr<StreamBuffer> file_buffer;
    std::shared_ptr<MediaFetch> fetch; // the file's parts on their way, while they are
    bool file_complete = true; // every byte of the file is in file_buffer (or sound)
    bool metadata_seen = false; // the file's tracks were read and the page told

    std::unique_ptr<media::AudioDecoder> audio; // the track's codec, Opus or AAC, giving the device's rate and channels
    std::vector<float> pending;
    std::size_t pending_skip = 0;
    std::int64_t next_audio_ns = 0;
    bool stream_started = false;
    // For the media trace: packets decoded, and those that failed or that
    // no decoder here reads (stood in for by silence).
    std::uint64_t packets_decoded = 0;
    std::uint64_t packets_failed = 0;
    double last_stream_trace = 0;

    // Pictures from a MediaSource's video, made off the page's thread by the
    // machine's video hardware (media/VideoPipeline.h): the coded frames
    // handed over up to `next_video_ns`, the last of them by time and size
    // (a frame the page replaced since is noticed by those), and the picture
    // shown — a bitmap the page's layout holds, written again in place as
    // each frame comes due. `picture_shape` counts new bitmaps, and
    // `picture_frames` the frames put in them.
    //
    // Where the host shows video itself (HostHooks::video_layers) the
    // pipeline follows `clock`, which says where playback is to whoever
    // asks between this element's ticks, and the host takes the pictures
    // from the pipeline as they come due: the bitmap then only has the
    // picture's size, for the layout, and is written when something reads
    // it (a canvas) — `picture_stale` until then, `shown_serial` the
    // picture it was last brought up to.
    std::shared_ptr<media::VideoPipeline> video;
    std::shared_ptr<media::PlaybackClock> clock;
    std::uint64_t shown_serial = 0;
    bool picture_stale = false;
    bool video_tried = false;
    bool video_started = false;
    bool video_awaiting = false; // a seek's picture not shown yet
    double video_awaiting_since = 0; // in.now() when it began to be awaited
    bool prerolled = false; // since the start or the seek, playback has had the pictures it waits for
    bool preroll_asked = false; // the clock is told to wait for them
    std::uint64_t preroll_generation = 0; // one more at every start or seek the clock waits on
    bool presenting = false; // listed in the realm's presenting_media
    std::int64_t next_video_ns = 0; // past the latest presentation time handed over
    std::int64_t next_video_decode_ns = 0; // the decode time of the next frame to hand over
    bool video_needs_key = false; // frames were taken back: the next handed over must be a key frame
    std::shared_ptr<Bitmap> picture;
    std::uint64_t picture_shape = 0;
    std::uint64_t picture_frames = 0;
    double last_video_trace = 0;

    // Encrypted Media (EME §7): the MediaKeys set on the element and the
    // keys its sessions hold, read as frames are handed to the decoders;
    // whether setMediaKeys is under way; whether playback waits for a key;
    // the initialization data an encrypted event has been fired for since
    // the last load.
    js::Value media_keys = js::Value::null();
    std::shared_ptr<media::KeyStore const> keys;
    bool attaching_media_keys = false;
    bool waiting_for_key = false;
    std::vector<media::InitData> init_data_seen;
    // The pipeline's counts when the first decrypted frame since the
    // pictures last began was handed over: frames that fail to decode from
    // there on, with no picture made, are media that cannot be decoded.
    std::optional<media::VideoPipeline::Counts> decrypted_from;

    // srcObject, which goes before the src attribute (HTML §4.8.11.2): null,
    // a MediaStream, a MediaSource or a Blob. The stream being played, once
    // it has been chosen; the last picture taken of its video; and those
    // listening to its tracks for the speakers.
    js::Value src_object = js::Value::null();
    MediaStreamObject* stream = nullptr;
    MediaStreamTrackObject* stream_video = nullptr;
    std::uint64_t stream_picture = 0;
    std::vector<std::unique_ptr<TrackListener>> stream_sounds;

    void trace(js::Tracer& tracer) override;
};

class SourceBufferObject final : public EventTargetObject {
public:
    explicit SourceBufferObject(js::Object* prototype)
        : EventTargetObject(prototype)
    {
    }
    MediaSourceObject* parent = nullptr; // null once removed
    StreamBuffer buffer;
    bool updating = false;
    bool first_init_seen = false;
    std::uint64_t generation = 0; // bumped by abort(): an append under way is dropped

    void trace(js::Tracer& tracer) override;
    std::size_t size_in_bytes() const override { return EventTargetObject::size_in_bytes() + sizeof(StreamBuffer); }
};

class SourceBufferListObject final : public EventTargetObject {
public:
    explicit SourceBufferListObject(js::Object* prototype)
        : EventTargetObject(prototype)
    {
    }
    std::vector<SourceBufferObject*> items;

    std::optional<js::Value> get(js::Interpreter& interpreter, js::PropertyKey const& key, js::Value const& receiver) override
    {
        if (key.is_index())
            return key.as_index() < items.size() ? js::Value::object(items[key.as_index()]) : js::Value::undefined();
        return Object::get(interpreter, key, receiver);
    }
    void trace(js::Tracer& tracer) override
    {
        EventTargetObject::trace(tracer);
        for (SourceBufferObject* item : items)
            tracer.visit(static_cast<js::Object*>(item));
    }
};

class MediaSourceObject final : public EventTargetObject {
public:
    explicit MediaSourceObject(js::Object* prototype)
        : EventTargetObject(prototype)
    {
    }
    enum Ready { Closed,
        Open,
        Ended };
    Ready ready = Closed;
    double duration = std::nan("");
    MediaStateObject* attached = nullptr;
    SourceBufferListObject* buffers = nullptr;
    SourceBufferListObject* active = nullptr;

    void trace(js::Tracer& tracer) override
    {
        EventTargetObject::trace(tracer);
        tracer.visit(static_cast<js::Object*>(attached));
        tracer.visit(static_cast<js::Object*>(buffers));
        tracer.visit(static_cast<js::Object*>(active));
    }
};

void MediaStateObject::trace(js::Tracer& tracer)
{
    Object::trace(tracer);
    tracer.visit(static_cast<js::Object*>(wrapper));
    tracer.visit(static_cast<js::Object*>(source));
    tracer.visit(error);
    tracer.visit(candidate);
    for (auto const& [resolve, reject] : play_promises) {
        tracer.visit(resolve);
        tracer.visit(reject);
    }
    tracer.visit(text_tracks);
    tracer.visit(audio_tracks);
    tracer.visit(video_tracks);
    for (auto const& [id, callback] : frame_callbacks)
        tracer.visit(callback);
    tracer.visit(media_keys);
    tracer.visit(src_object);
    tracer.visit(static_cast<js::Object*>(stream));
    tracer.visit(static_cast<js::Object*>(stream_video));
}

// Whether the element's source is a MediaStream (§6.1 of Media Capture):
// it plays as it comes, at its own rate, and cannot be sought in.
bool is_live(MediaStateObject const& state)
{
    return state.src_object.is_object() && dynamic_cast<MediaStreamObject*>(state.src_object.as_object()) != nullptr;
}

void SourceBufferObject::trace(js::Tracer& tracer)
{
    EventTargetObject::trace(tracer);
    tracer.visit(static_cast<js::Object*>(parent));
}

template<typename T>
std::optional<T*> this_as(js::Interpreter& interp, js::Value const& this_value)
{
    if (this_value.is_object()) {
        if (auto* found = dynamic_cast<T*>(this_value.as_object()))
            return found;
    }
    return interp.throw_type_error("Illegal invocation");
}

// --- Events ---------------------------------------------------------------------------------

void fire(Realm::Internals& in, js::Object* target, std::string_view type)
{
    js::Interpreter::Roots const roots(in.interpreter);
    in.interpreter.root(js::Value::object(target));
    EventObject* event = in.new_event("Event", type, false, false);
    in.interpreter.root(js::Value::object(event));
    event->is_trusted = true;
    in.dispatch(*event, target);
}

void queue_fire(Realm::Internals& in, js::Object* target, std::string_view type)
{
    auto held = std::make_shared<js::Persistent>(in.interpreter.heap(), js::Value::object(target));
    in.post_task([&in, held, name = std::string(type)] {
        Realm::Internals::Entry const entry(in);
        fire(in, held->value().as_object(), name);
    });
}

void queue_element_event(Realm::Internals& in, MediaStateObject& state, std::string_view type)
{
    // (Loading something else discards the events still waiting: HTML §4.8.11.5.)
    auto held = std::make_shared<js::Persistent>(in.interpreter.heap(), js::Value::object(&state));
    in.post_task([&in, held, name = std::string(type), load = state.loads] {
        Realm::Internals::Entry const entry(in);
        auto const& target = static_cast<MediaStateObject const&>(*held->value().as_object());
        if (target.loads == load)
            fire(in, target.wrapper, name);
    });
}

// --- Types ----------------------------------------------------------------------------------

std::string ascii_lowered(std::string_view text)
{
    std::string out(text);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

std::string_view trimmed(std::string_view text)
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t'))
        text.remove_suffix(1);
    return text;
}

// A "vp09.PP.LL.DD[.CC.cp.tc.mc.FF]" codec string (the VP9 codec string
// of the WebM project): every profile and depth decodes, at the sampling
// its profile allows. The transfer functions of HDR (PQ, 16; HLG, 18) are
// refused, as the pictures are shown without tone mapping, and so are the
// colour matrices the conversion does not know (media/Yuv.h).
bool vp9_string_ours(std::string_view codec)
{
    if (!codec.starts_with("vp09."))
        return false;
    std::vector<int> fields;
    for (std::string_view rest = codec.substr(5);;) {
        std::size_t const dot = rest.find('.');
        std::string_view const field = rest.substr(0, dot);
        if (field.size() != 2 || field[0] < '0' || field[0] > '9' || field[1] < '0' || field[1] > '9')
            return false;
        fields.push_back((field[0] - '0') * 10 + (field[1] - '0'));
        if (dot == std::string_view::npos)
            break;
        rest = rest.substr(dot + 1);
    }
    if (fields.size() < 3)
        return false;
    int const profile = fields[0];
    int const depth = fields[2];
    if (profile > 3 || (profile < 2 ? depth != 8 : depth != 10 && depth != 12))
        return false;
    if (fields.size() > 3) {
        int const chroma = fields[3]; // 0, 1: 4:2:0; 2: 4:2:2; 3: 4:4:4
        bool const subsampled = chroma <= 1;
        if (chroma > 3 || subsampled != (profile == 0 || profile == 2))
            return false;
    }
    if (fields.size() > 5 && (fields[5] == 16 || fields[5] == 18))
        return false;
    if (fields.size() > 6) {
        int const matrix = fields[6];
        if (!(matrix == 1 || matrix == 2 || matrix == 5 || matrix == 6 || matrix == 7 || matrix == 9 || (matrix == 0 && fields.size() > 3 && fields[3] == 3)))
            return false;
    }
    return fields.size() <= 7 || fields[7] <= 1;
}

// The parameters a player adds to a type to ask about one stream — its
// size, rate, channels, transfer function — and sends impossible values of
// to learn whether the answer means anything. A name not known is passed
// over, as any MIME parameter is.
bool stream_parameter_ours(std::string_view name, std::string_view value)
{
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
        value = value.substr(1, value.size() - 2);
    auto const at_most = [value](double limit) {
        std::string const text(value);
        char* end = nullptr;
        double const number = std::strtod(text.c_str(), &end);
        return end != text.c_str() && *end == '\0' && number > 0 && number <= limit;
    };
    if (name == "width")
        return at_most(3840);
    if (name == "height")
        return at_most(2160);
    if (name == "framerate")
        return at_most(60);
    if (name == "bitrate")
        return at_most(100e6);
    if (name == "channels")
        return at_most(2);
    if (name == "eotf")
        return value == "bt709";
    if (name == "decode-to-texture")
        return value == "true" || value == "false";
    if (name == "experimental")
        return value == "allowed";
    if (name == "cryptoblockformat")
        return false; // encrypted media: none here
    return true;
}

// What this engine decodes: VP9, VP8, H.264, Opus, AAC and MP3 in WebM, MP4 and MP3 files.
// 0: not at all; 1: the container alone was named; 2: with codecs, every
// one of them ours.
int type_support(std::string_view type, bool codecs_required = false)
{
    std::string const lowered = ascii_lowered(type);
    std::string_view rest = lowered;
    std::size_t const semicolon = rest.find(';');
    std::string_view const essence = trimmed(rest.substr(0, semicolon));
    // WAVE needs no decoder between the file and the speakers, so it plays
    // whatever else this build can do. Its only codec parameter anyone
    // writes is "1", the whole numbers a plain file carries.
    for (std::string_view const wave : { "audio/wav", "audio/wave", "audio/x-wav", "audio/vnd.wave" }) {
        if (essence != wave)
            continue;
        if (semicolon == std::string_view::npos)
            return 1;
        std::string_view const parameter = trimmed(rest.substr(semicolon + 1));
        // No parameter after the semicolon, or a codecs parameter with no
        // value, names the container alone.
        if (parameter.empty() || parameter == "codecs" || parameter == "codecs=" || parameter == "codecs=\"\"")
            return 1;
        return parameter == "codecs=1" || parameter == "codecs=\"1\"" ? 2 : 0;
    }
    if (!playback_enabled())
        return 0;
    // MP3 by itself, under the names Chrome and Firefox take (RFC 3003's
    // audio/mpeg and the unofficial audio/mp3), with "mp3" the only codec
    // a page names; and AAC in ADTS (audio/aac, RFC 6416's name). Not to a
    // source buffer: those byte stream formats make the timestamps
    // themselves (MSE's generate timestamps flag), not here yet.
    bool const mpeg_audio = essence == "audio/mpeg" || essence == "audio/mp3" || essence == "audio/x-mp3" || essence == "audio/mpeg3";
    bool const adts = essence == "audio/aac" || essence == "audio/aacp" || essence == "audio/x-aac";
    bool const flac = essence == "audio/flac" || essence == "audio/x-flac";
    // Ogg: its sound (Vorbis, Opus, FLAC); no Ogg video (Theora, which
    // Chrome has dropped too). Not to a source buffer, which takes no Ogg.
    bool const ogg = essence == "audio/ogg" || essence == "application/ogg";
    if (ogg) {
        if (codecs_required)
            return 0;
        // A type that takes codecs, named without them: "maybe" (HTML
        // §4.8.11.3: never "probably" without the codecs parameter).
        if (semicolon == std::string_view::npos)
            return 1;
        std::string_view parameter = trimmed(rest.substr(semicolon + 1));
        if (parameter.empty() || parameter == "codecs" || parameter == "codecs=" || parameter == "codecs=\"\"")
            return 1;
        if (!parameter.starts_with("codecs="))
            return 0;
        std::string_view list = parameter.substr(7);
        if (list.size() >= 2 && list.front() == '"' && list.back() == '"')
            list = list.substr(1, list.size() - 2);
        while (!list.empty()) {
            std::size_t const comma = list.find(',');
            std::string_view const codec = trimmed(list.substr(0, comma));
            list = comma == std::string_view::npos ? std::string_view {} : list.substr(comma + 1);
            if (codec != "vorbis" && codec != "opus" && codec != "flac")
                return 0;
        }
        return 2;
    }
    if (mpeg_audio || adts || flac) {
        if (codecs_required)
            return 0;
        if (semicolon == std::string_view::npos)
            return 2;
        std::string_view parameter = trimmed(rest.substr(semicolon + 1));
        if (parameter.empty() || parameter == "codecs=\"\"")
            return 2;
        if (mpeg_audio && (parameter == "codecs=mp3" || parameter == "codecs=\"mp3\""))
            return 2;
        if (flac && (parameter == "codecs=flac" || parameter == "codecs=\"flac\""))
            return 2;
        if (adts && (parameter == "codecs=mp4a.40.2" || parameter == "codecs=\"mp4a.40.2\"" || parameter == "codecs=mp4a.40.5" || parameter == "codecs=\"mp4a.40.5\""))
            return 2;
        return 0;
    }
    bool const video = essence == "video/webm" || essence == "video/mp4";
    bool const mp4 = essence == "video/mp4" || essence == "audio/mp4";
    if (!video && essence != "audio/webm" && essence != "audio/mp4")
        return 0;
    int support = 1;
    rest = semicolon == std::string_view::npos ? std::string_view {} : rest.substr(semicolon + 1);
    while (!rest.empty()) {
        std::size_t const next = rest.find(';');
        std::string_view parameter = trimmed(rest.substr(0, next));
        rest = next == std::string_view::npos ? std::string_view {} : rest.substr(next + 1);
        std::size_t const equals = parameter.find('=');
        if (equals == std::string_view::npos)
            continue;
        std::string_view const name = trimmed(parameter.substr(0, equals));
        if (name != "codecs") {
            if (!stream_parameter_ours(name, trimmed(parameter.substr(equals + 1))))
                return 0;
            continue;
        }
        std::string_view list = trimmed(parameter.substr(equals + 1));
        if (list.size() >= 2 && list.front() == '"' && list.back() == '"')
            list = list.substr(1, list.size() - 2);
        // A codecs parameter with nothing in it names no codec: the
        // container alone was named — which is enough for canPlayType's
        // "maybe" and not for a source buffer, whose type must say what
        // it carries (media-source §3.1 isTypeSupported).
        if (trimmed(list).empty()) {
            if (codecs_required)
                return 0;
            continue;
        }
        while (!list.empty()) {
            std::size_t const comma = list.find(',');
            std::string_view const codec = trimmed(list.substr(0, comma));
            list = comma == std::string_view::npos ? std::string_view {} : list.substr(comma + 1);
            // H.264 as "avc1.PPCCLL" and "avc3.PPCCLL" (RFC 6381): the
            // profiles decoded here — Baseline (and Constrained Baseline),
            // Main and High by every decoder, and the professional ones by
            // the processor's (High 10, High 4:2:2, High 4:4:4 Predictive
            // and, with constraint_set3_flag, their Intra profiles; CAVLC
            // 4:4:4 Intra), whatever their constraint flags — and the bare
            // names; not Extended (its switching slices) nor the scalable
            // and multiview ones.
            auto const h264_profile_ours = [](std::string_view c) {
                if (c.size() == 4)
                    return true;
                if (c.size() < 7 || c[4] != '.')
                    return false;
                auto const hex = [](char ch) { return ch >= '0' && ch <= '9' ? ch - '0' : (ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : (ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1)); };
                int const hi = hex(c[5]), lo = hex(c[6]);
                if (hi < 0 || lo < 0)
                    return false;
                int const profile = hi * 16 + lo;
                return profile == 66 || profile == 77 || profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44;
            };
            bool const h264 = mp4 && video && (codec.starts_with("avc1") || codec.starts_with("avc3")) && h264_profile_ours(codec);
            // AAC-LC ("mp4a.40.2"), and the HE-AAC profiles ("mp4a.40.5",
            // "mp4a.40.29") whose LC core plays while SBR is owed.
            bool const aac = mp4 && (codec == "mp4a.40.2" || codec == "mp4a.40.02" || codec == "mp4a.40.5" || codec == "mp4a.40.05" || codec == "mp4a.40.29");
            bool const vp9 = video && (codec == "vp9" || vp9_string_ours(codec));
            // VP8, in WebM only (as browsers take it).
            bool const vp8 = video && !mp4 && (codec == "vp8" || codec == "vp8.0");
            // MP3 in MP4: its object type (0x6B, or 0x69 for the lower
            // rates) or its name.
            bool const mp3 = mp4 && (codec == "mp4a.6b" || codec == "mp4a.69" || codec == "mp3");
            bool const ours = codec == "opus" || h264 || aac || vp9 || vp8 || mp3 || (mp4 && codec == "flac") || (!mp4 && codec == "vorbis");
            if (!ours)
                return 0;
        }
        support = 2;
    }
    return support;
}

// --- TimeRanges and MediaError --------------------------------------------------------------

js::Value make_time_ranges(Realm::Internals& in, TimeRanges ranges)
{
    return js::Value::object(in.interpreter.heap().allocate<TimeRangesObject>(in.prototype("TimeRanges"), std::move(ranges)));
}

js::Value make_media_error(Realm::Internals& in, int code, std::string_view message)
{
    js::Heap::NoCollect const no_collect(in.interpreter.heap());
    js::Object* error = in.interpreter.heap().allocate<PlainPlatformObject>(in.prototype("MediaError"), in.realm_record);
    error->put(in.interpreter.key("code"), js::Value::number(code), js::Enumerable);
    error->put(in.interpreter.key("message"), in.string(message), js::Enumerable);
    return js::Value::object(error);
}

// --- The element's state --------------------------------------------------------------------

void run_load(Realm::Internals& in, MediaStateObject& state);
void schedule_selection(Realm::Internals& in, MediaStateObject& state);
void select_resource(Realm::Internals& in, MediaStateObject& state);
void resume_load(Realm::Internals& in, MediaStateObject& state);
bool holds_back(MediaStateObject const& state);
bool may_autoplay(Realm::Internals& in, MediaStateObject const& state);
void update_media(Realm::Internals& in, MediaStateObject& state);
void begin_seek(Realm::Internals& in, MediaStateObject& state, double time);
void update_sound(Realm::Internals& in, MediaStateObject& state);
void restart_device(MediaStateObject& state);
void fail_load(Realm::Internals& in, MediaStateObject& state, std::string_view message);
void fetch_media(Realm::Internals& in, MediaStateObject& state, net::Url const& url);
TimeRanges sound_buffered(MediaStateObject const& state);
void stream_media(Realm::Internals& in, MediaStateObject& state);
std::optional<double> heard_position(MediaStateObject const& state);
bool stream_played_out(MediaStateObject const& state);
StreamBuffer::Track const* audio_track(MediaStateObject const& state);
StreamBuffer::Track const* video_track(MediaStateObject const& state);
std::optional<double> first_locked_frame(MediaStateObject const& state, double position);
void end_of_stream(Realm::Internals& in, MediaSourceObject& source, std::string_view error);
void source_failed(Realm::Internals& in, MediaStateObject& state, int code, std::string_view message);
void open_video(Realm::Internals& in, MediaStateObject& state);
void present_video(Realm::Internals& in, MediaStateObject& state);
void publish_clock(Realm::Internals& in, MediaStateObject& state);

bool is_media_element(dom::Element const& element)
{
    return element.is_html("video") || element.is_html("audio");
}

bool has_source_child(dom::Element const& element)
{
    for (dom::Node const* const child : element.children()) {
        if (child->is_element() && static_cast<dom::Element const*>(child)->is_html("source"))
            return true;
    }
    return false;
}

MediaStateObject& state_of(Realm::Internals& in, dom::Element& element)
{
    NodeWrapper& wrapper = wrapper_for(in, element);
    if (js::Object* const kept = wrapper.same_object("media state"))
        return *static_cast<MediaStateObject*>(kept);
    MediaStateObject* made = nullptr;
    {
        js::Heap::NoCollect const no_collect(in.interpreter.heap());
        made = in.interpreter.heap().allocate<MediaStateObject>(wrapper);
        // Created with a muted attribute, the element starts muted (HTML
        // §4.8.11.13); the attribute says nothing after that.
        made->muted = element.find_attribute("muted") != nullptr;
        wrapper.keep_same_object("media state", made);
    }
    return *made;
}

// The state, the element's markup looked at once: a src or <source> children
// it came with are loaded from, whoever asks about it first.
MediaStateObject& live_state_of(Realm::Internals& in, dom::Element& element)
{
    MediaStateObject& state = state_of(in, element);
    if (!state.load_considered) {
        state.load_considered = true;
        if (element.find_attribute("src") != nullptr || has_source_child(element))
            run_load(in, state);
    }
    return state;
}

double current_position(Realm::Internals& in, MediaStateObject const& state)
{
    if (!state.advancing)
        return state.position;
    return state.position + (in.now() - state.position_at) / 1000.0 * state.playback_rate;
}

// The stream buffers the element plays from: its MediaSource's, or the one
// holding the file it fetched.
std::vector<StreamBuffer const*> buffers_of(MediaStateObject const& state)
{
    std::vector<StreamBuffer const*> out;
    if (state.file_buffer) {
        out.push_back(state.file_buffer.get());
        return out;
    }
    if (state.source != nullptr && state.source->buffers != nullptr) {
        for (SourceBufferObject const* buffer : state.source->buffers->items)
            out.push_back(&buffer->buffer);
    }
    return out;
}

TimeRanges element_buffered(MediaStateObject const& state)
{
    // A file the element holds whole is buffered from end to end.
    if (state.sound)
        return sound_buffered(state);
    if (state.file_buffer) {
        // Its first frame may be stamped a little after nought (a camera's,
        // or a cut's); the file is no less there from its beginning.
        TimeRanges ranges = state.file_buffer->buffered(true, state.file_complete);
        if (!ranges.empty())
            ranges.front().start = 0;
        return ranges;
    }
    if (state.source == nullptr || state.source->buffers == nullptr)
        return {};
    bool const ended = state.source->ready == MediaSourceObject::Ended;
    double highest = 0;
    for (SourceBufferObject const* buffer : state.source->buffers->items)
        highest = std::max(highest, buffer->buffer.highest_end());
    std::optional<TimeRanges> all;
    for (SourceBufferObject const* buffer : state.source->buffers->items) {
        TimeRanges ranges = buffer->buffer.buffered(ended);
        if (ended && !ranges.empty())
            ranges.back().end = std::max(ranges.back().end, highest);
        all = all ? media::intersect(*all, ranges) : std::move(ranges);
    }
    return all.value_or(TimeRanges {});
}

// Where the pictures stand: the playback position, but for a file whose
// first frame comes later than that, which shows it until it plays.
double picture_position(MediaStateObject const& state)
{
    if (!state.file_buffer || state.advancing)
        return state.position;
    StreamBuffer::Track const* const track = video_track(state);
    if (track == nullptr || track->frames.empty())
        return state.position;
    return std::max(state.position, static_cast<double>(track->frames.begin()->first) / static_cast<double>(nanoseconds));
}

void note_played(MediaStateObject& state, double from, double to)
{
    if (!(to > from))
        return;
    for (TimeRange& range : state.played) {
        if (from <= range.end + 0.001 && to >= range.start - 0.001) {
            range.start = std::min(range.start, from);
            range.end = std::max(range.end, to);
            return;
        }
    }
    state.played.push_back({ from, to });
    std::sort(state.played.begin(), state.played.end(), [](TimeRange const& a, TimeRange const& b) { return a.start < b.start; });
}

void settle_play_promises(Realm::Internals& in, MediaStateObject& state, bool resolve, std::string_view error_name = {}, std::string_view message = {})
{
    if (state.play_promises.empty())
        return;
    js::Interpreter::Roots const roots(in.interpreter);
    std::vector<std::pair<js::Value, js::Value>> const taken = std::exchange(state.play_promises, {});
    for (auto const& [resolver, rejecter] : taken) {
        in.interpreter.root(resolver);
        in.interpreter.root(rejecter);
    }
    for (auto const& [resolver, rejecter] : taken) {
        if (resolve) {
            in.call_reporting(resolver, js::Value::undefined(), {}, "play()");
        } else {
            js::Value const reason = dom_exception_value(in, error_name, message);
            in.interpreter.root(reason);
            js::Value const arguments[] = { reason };
            in.call_reporting(rejecter, js::Value::undefined(), arguments, "play()");
        }
    }
}

void arm_timer(Realm::Internals& in, MediaStateObject& state);
void update_stream(Realm::Internals& in, MediaStateObject& state, bool may_end);

void set_ready_state(Realm::Internals& in, MediaStateObject& state, int next)
{
    int const previous = state.ready_state;
    if (next == previous)
        return;
    trace("readyState " + std::to_string(previous) + " -> " + std::to_string(next) + " at " + std::to_string(state.position));
    state.ready_state = next;
    if (previous == HaveNothing)
        return; // loadedmetadata is fired by whoever read the metadata
    if (next >= HaveCurrentData && !state.loaded_data) {
        state.loaded_data = true;
        queue_element_event(in, state, "loadeddata");
    }
    if (next >= HaveFutureData && previous <= HaveCurrentData) {
        queue_element_event(in, state, "canplay");
        if (!state.paused) {
            queue_element_event(in, state, "playing");
            settle_play_promises(in, state, true);
        }
    }
    if (next == HaveEnoughData) {
        queue_element_event(in, state, "canplaythrough");
        dom::Node& node = state.wrapper->node();
        if (state.paused && state.can_autoplay && node.is_element() && static_cast<dom::Element&>(node).find_attribute("autoplay") != nullptr
            && may_autoplay(in, state)) {
            state.paused = false;
            queue_element_event(in, state, "play");
            queue_element_event(in, state, "playing");
        }
    }
    // A seek that lands where nothing is buffered drops the state too, and
    // says so: a player that nudges playback by seeking waits for it.
    if (next <= HaveCurrentData && previous >= HaveFutureData && !state.paused && !state.ended_fired) {
        queue_element_event(in, state, "timeupdate");
        queue_element_event(in, state, "waiting");
    }
}

void set_duration(Realm::Internals& in, MediaStateObject& state, double duration)
{
    if (duration == state.duration || (std::isnan(duration) && std::isnan(state.duration)))
        return;
    state.duration = duration;
    queue_element_event(in, state, "durationchange");
    if (!std::isnan(duration) && state.position > duration) {
        state.position = duration;
        state.seeking = true;
        queue_element_event(in, state, "seeking");
    }
}

// Brings everything that follows from the clock and from what is buffered
// up to date: the position, the ready state, a seek that can now finish,
// the end of playback.
void update_media(Realm::Internals& in, MediaStateObject& state)
{
    if (state.wrapper->detached())
        return;
    if (state.stream) {
        update_stream(in, state, false);
        return;
    }
    if (state.ready_state == HaveNothing)
        return;
    if (state.sound) {
        update_sound(in, state);
        return;
    }
    double const now = in.now();
    TimeRanges const buffered = element_buffered(state);
    // A file the element holds whole has nothing more to come, as an
    // ended MediaSource has; one still arriving in parts has.
    bool const source_ended = (state.source != nullptr && state.source->ready == MediaSourceObject::Ended)
        || (state.file_buffer != nullptr && state.file_complete);
    // Where the first frame that cannot be decrypted yet lies (EME §7.3):
    // playback goes no further than it until its key comes.
    std::optional<double> const locked = first_locked_frame(state, state.position);

    // While the element advances, what has been heard is the clock
    // everything else keeps to, as in every browser.
    if (state.advancing) {
        double const from = state.position;
        double target = from + (now - state.position_at) / 1000.0 * state.playback_rate;
        std::optional<double> const heard = heard_position(state);
        if (heard)
            target = std::max(from, *heard);
        TimeRange const* const range = media::range_at(buffered, from, true);
        double limit = range != nullptr ? range->end : from;
        if (locked)
            limit = std::min(limit, std::max(*locked, from));
        if (!std::isnan(state.duration))
            limit = std::min(limit, state.duration);
        if (heard && source_ended && limit - target < 0.1 && stream_played_out(state))
            target = limit;
        target = std::clamp(target, 0.0, std::max(limit, 0.0));
        state.position = target;
        note_played(state, from, target);
    }
    state.position_at = now;

    double const position = state.position;
    bool const at_end = !std::isnan(state.duration) && std::isfinite(state.duration) && position >= state.duration
        && (source_ended || state.source == nullptr);
    TimeRange const* const range = media::range_at(buffered, position, at_end);
    int ready = HaveMetadata;
    if (range != nullptr) {
        double const ahead = range->end - position;
        bool const to_the_end = !std::isnan(state.duration) && range->end >= state.duration && source_ended;
        if (to_the_end || ahead >= enough_ahead_seconds)
            ready = HaveEnoughData;
        else if (ahead > future_ahead_seconds)
            ready = HaveFutureData;
        else
            ready = HaveCurrentData;
    } else if (media::range_at(buffered, position, true) != nullptr) {
        ready = HaveCurrentData; // at the very end of what is buffered: the last picture, nothing after it
    }
    // A frame that cannot be decrypted ends what is ready where it lies.
    // Reached, playback waits for its key ("Queue a waitingforkey Event",
    // EME §7.3.4): the ready state falls to HAVE_CURRENT_DATA when the
    // frame at the position can be shown, to HAVE_METADATA when it cannot,
    // and the element says it waits. A key that comes lets it go on
    // ("Attempt to Resume Playback If Necessary", §7.3.5).
    bool waiting = false;
    if (range != nullptr && locked && *locked < range->end) {
        double const ahead = *locked - position;
        int const reachable = ahead <= 0 ? HaveMetadata : ahead >= enough_ahead_seconds ? HaveEnoughData : ahead > future_ahead_seconds ? HaveFutureData : HaveCurrentData;
        ready = std::min(ready, reachable);
        waiting = reachable <= HaveCurrentData;
    }
    if (waiting && !state.waiting_for_key) {
        state.waiting_for_key = true;
        trace("waiting for a key at " + std::to_string(*locked));
        queue_element_event(in, state, "waitingforkey");
    } else if (!waiting && state.waiting_for_key) {
        state.waiting_for_key = false;
        trace("the key came: playback goes on");
    }

    if (state.seeking && (range != nullptr || at_end)) {
        state.seeking = false;
        queue_element_event(in, state, "timeupdate");
        queue_element_event(in, state, "seeked");
    }
    set_ready_state(in, state, ready);

    if (at_end && !state.seeking) {
        if (!state.ended_fired) {
            state.ended_fired = true;
            queue_element_event(in, state, "timeupdate");
            dom::Node& node = state.wrapper->node();
            bool const loops = node.is_element() && static_cast<dom::Element&>(node).find_attribute("loop") != nullptr;
            if (loops) {
                begin_seek(in, state, 0);
            } else {
                if (!state.paused) {
                    state.paused = true;
                    queue_element_event(in, state, "pause");
                    settle_play_promises(in, state, false, "AbortError", "The play() request was interrupted because playback ended.");
                }
                queue_element_event(in, state, "ended");
            }
        }
    } else {
        state.ended_fired = false;
    }

    // Where the host shows the pictures on the real clock, the clock waits
    // after a start or a seek for the video's first picture and a few made
    // after it (or all there is to make), as every browser's pipeline
    // prerolls: playback begins on a picture, the sound with it, and the
    // first pictures are not dropped while the decoder starts again from the
    // key frame. (A page that paints its own video — a headless run, on a
    // clock of its own — takes what is made by then.)
    // (The pipeline first, so that the sound of a file with a picture waits
    // for the picture too.)
    if (!state.paused)
        open_video(in, state);
    // The thread that makes the pictures says when they are made (the
    // clock runs from then, whatever this thread is doing); the element
    // takes up the position the clock has reached.
    auto const prerolling_now = [&] {
        if (!state.clock || !state.video || state.prerolled || now - state.video_awaiting_since >= preroll_limit_ms)
            return false;
        return !state.clock->preroll_ready(state.preroll_generation);
    };
    auto const take_up_release = [&] {
        if (state.clock && state.preroll_asked && state.clock->released(state.preroll_generation)) {
            state.position = state.clock->seconds();
            state.position_at = now;
        }
        state.preroll_asked = false;
        state.prerolled = true;
    };
    bool const prerolling = prerolling_now();
    if (state.clock && state.video && !prerolling && !state.prerolled)
        take_up_release();
    bool const may_advance = !state.paused && !state.seeking && !state.ended_fired && state.ready_state >= HaveFutureData
        && state.playback_rate > 0;
    state.advancing = may_advance && !prerolling;
    state.preroll_asked = may_advance && prerolling;
    // The sound follows at once: it starts the moment playback does, and it
    // holds the moment playback stops.
    stream_media(in, state);
    // And the picture: the frame due at the position, playing, paused or
    // just seeked.
    publish_clock(in, state);
    present_video(in, state);
    // The pictures came while this turn ran: the element runs on from where
    // the clock is.
    if (prerolling && may_advance && !prerolling_now()) {
        take_up_release();
        state.advancing = true;
        stream_media(in, state);
        publish_clock(in, state);
    }
    // The periodic timeupdate says the position moved (HTML §4.8.11.8): a
    // clock held at the end of what is buffered is not news every 250 ms.
    if (state.advancing && now - state.last_time_update >= time_update_ms && state.position != state.last_time_update_position) {
        state.last_time_update = now;
        state.last_time_update_position = state.position;
        queue_element_event(in, state, "timeupdate");
    }
    arm_timer(in, state);
}

void arm_timer(Realm::Internals& in, MediaStateObject& state)
{
    // The clock is only watched while it can change something: playing, a
    // seek waiting for its data, or a picture not shown yet. With a picture
    // to show it is watched often enough to meet each frame near its time.
    bool const picture_owed = state.video && state.video_awaiting;
    // (A stream is watched while it plays, and until it has something to show.)
    bool const live = state.stream != nullptr && !state.ended_fired && (!state.paused || state.ready_state == HaveNothing);
    if (state.timer_armed
        || (!live && ((state.source == nullptr && !state.sound && !state.file_buffer) || (state.paused && !state.seeking && !picture_owed))))
        return;
    state.timer_armed = true;
    js::Interpreter::Roots const roots(in.interpreter);
    js::Value const held = js::Value::object(&state);
    in.interpreter.root(held);
    js::ClosureFunction* tick = in.interpreter.new_closure("media tick", 0, { held },
        [](js::Interpreter& inner, js::ClosureFunction& self, js::Value const&, Args) -> Native {
            auto& ticking = *static_cast<MediaStateObject*>(self.slot(0).as_object());
            ticking.timer_armed = false;
            if (ticking.stream && !ticking.wrapper->detached())
                update_stream(internals_of(inner), ticking, true);
            else
                update_media(internals_of(inner), ticking);
            return js::Value::undefined();
        });
    in.interpreter.root(js::Value::object(tick));
    // (Playback that waits for its first pictures is owed them too: they
    // are made within a few milliseconds, and it begins when this looks.)
    bool const often = live ? !state.paused : state.video && (state.advancing || picture_owed || state.preroll_asked);
    schedule_native(in, often ? video_tick_ms : tick_ms, js::Value::object(tick));
}

void seek(Realm::Internals& in, MediaStateObject& state, double time)
{
    if (is_live(state))
        return;
    if (state.ready_state == HaveNothing) {
        state.position = std::max(time, 0.0);
        return;
    }
    resume_load(in, state);
    update_media(in, state);
    if (!std::isnan(state.duration))
        time = std::min(time, state.duration);
    begin_seek(in, state, time);
}

// HTML §4.8.11.8's internal play steps: what play() does past its promise,
// and what the element's own controls do. A promise the page is waiting
// on settles with them.
void internal_play(Realm::Internals& in, MediaStateObject& state)
{
    state.can_autoplay = false;
    if (state.network_state == NetworkEmpty)
        schedule_selection(in, state);
    resume_load(in, state);
    update_media(in, state);
    if (state.ended_fired)
        seek(in, state, 0);
    if (state.paused) {
        state.paused = false;
        queue_element_event(in, state, "play");
        if (state.ready_state <= HaveCurrentData) {
            queue_element_event(in, state, "waiting");
        } else {
            queue_element_event(in, state, "playing");
            settle_play_promises(in, state, true);
        }
    } else if (state.ready_state >= HaveFutureData) {
        settle_play_promises(in, state, true);
    }
    update_media(in, state);
}

// And its internal pause steps.
void internal_pause(Realm::Internals& in, MediaStateObject& state)
{
    state.can_autoplay = false;
    update_media(in, state);
    if (!state.paused) {
        state.paused = true;
        state.advancing = false;
        queue_element_event(in, state, "timeupdate");
        queue_element_event(in, state, "pause");
        settle_play_promises(in, state, false, "AbortError", "The play() request was interrupted by a call to pause().");
        update_media(in, state); // the speakers are held where they stand
    }
}

// The seek itself, once the position is brought up to date: also what a
// looping element does at its end (HTML 4.8.11.8, "seek to the earliest
// possible position").
void begin_seek(Realm::Internals& in, MediaStateObject& state, double time)
{
    trace("seek to " + std::to_string(time));
    time = std::max(time, 0.0);
    state.seeking = true;
    state.advancing = false;
    state.ended_fired = false;
    state.position = time;
    state.position_at = in.now();
    // What the speakers still hold is of the old position: it goes, and the
    // sound is fed again from where the seek landed; the pictures begin
    // again from the key frame before it.
    restart_device(state);
    state.video_started = false;
    state.video_awaiting = state.video != nullptr;
    state.video_awaiting_since = in.now();
    state.prerolled = false;
    ++state.preroll_generation;
    publish_clock(in, state);
    queue_element_event(in, state, "seeking");
    auto held = std::make_shared<js::Persistent>(in.interpreter.heap(), js::Value::object(&state));
    in.post_task([&in, held] {
        Realm::Internals::Entry const entry(in);
        update_media(in, *static_cast<MediaStateObject*>(held->value().as_object()));
    });
}

// --- A file, played through the machine's speakers ---------------------------------------------

// The speakers, or whatever the host plays sound through instead (a
// headless run hears on the page's clock and makes no sound).
std::unique_ptr<platform::AudioDevice> open_speakers(Realm::Internals& in, platform::AudioFormat const& format, std::string& error)
{
    if (in.hooks.open_audio)
        return in.hooks.open_audio(format, error);
    return platform::AudioDevice::open(format, "Sashfold", error);
}

// Opens the way out, once, at the sound's own rate: a server resamples for
// its sink, which is its business and not the engine's. A machine with no
// sound server leaves the element playing silently against the clock, as a
// browser does on a machine with no sound card.
void open_device(Realm::Internals& in, MediaStateObject& state)
{
    if (state.device || state.device_tried || !state.sound)
        return;
    state.device_tried = true;
    platform::AudioFormat format;
    format.rate = state.sound->rate;
    format.channels = state.sound->channels;
    std::string error;
    state.device = open_speakers(in, format, error);
    trace(state.device ? "opened the speakers" : "no speakers: " + error);
    if (state.device) {
        state.device->set_volume(state.muted ? 0.0 : state.volume);
        state.sound_base = state.position;
        state.fed_frames = static_cast<std::size_t>(state.position * static_cast<double>(state.sound->rate));
    }
}

// Tops the device up with what it will take. The samples are decoded
// already, so this is a copy of a few milliseconds' worth; the socket and
// the waiting are the device's own thread.
void feed_device(MediaStateObject& state)
{
    if (!state.device || !state.device->ok() || !state.sound)
        return;
    media::Sound const& sound = *state.sound;
    std::size_t const total = sound.frames();
    while (state.fed_frames < total) {
        std::size_t const room = state.device->writable_frames();
        if (room == 0)
            return;
        std::size_t const frames = std::min(room, total - state.fed_frames);
        std::span<float const> const samples(sound.samples.data() + state.fed_frames * sound.channels, frames * sound.channels);
        std::size_t const taken = state.device->write(samples);
        if (taken == 0)
            return;
        state.fed_frames += taken;
    }
}

// Where the sound begins again after a seek, or when it is first played.
void restart_device(MediaStateObject& state)
{
    // A MediaSource's sound starts again from the new position at the next
    // tick, pre-roll and all.
    if (state.audio) {
        state.stream_started = false;
        if (state.device)
            state.device->flush();
        return;
    }
    if (!state.device || !state.sound)
        return;
    state.device->flush();
    state.sound_base = state.position;
    state.fed_frames = std::min(static_cast<std::size_t>(state.position * static_cast<double>(state.sound->rate)), state.sound->frames());
}

// --- Encrypted media on the element (EME §7.3) ----------------------------------------------

// The key a frame is decrypted with: none for a frame in the clear, nor for
// an encrypted one whose key the element's MediaKeys does not hold yet.
std::optional<media::ContentKey> key_for(MediaStateObject const& state, media::CodedFrame const& frame)
{
    if (!frame.encryption || !state.keys)
        return std::nullopt;
    return state.keys->find(frame.encryption->key_id);
}

// How far ahead of the position a frame that cannot be decrypted holds
// playback back: as far as the ready state looks.
constexpr double locked_horizon_seconds = enough_ahead_seconds + 0.1;

// When the first frame playback needs from `position` on cannot be
// decrypted yet: its presentation time — for the video, the earliest
// picture decoded from it on, as the frames after it in decoding order
// lean on it, and the video's decoding starts at the key frame before the
// position. Nothing when every frame within the horizon can be.
std::optional<double> first_locked_frame(MediaStateObject const& state, double position)
{
    StreamBuffer::Track const* const video = video_track(state);
    StreamBuffer::Track const* const audio = audio_track(state);
    bool const any = (video && !video->frames.empty() && video->description.encrypted) || (audio && !audio->frames.empty() && audio->description.encrypted);
    if (!any)
        return std::nullopt;
    auto const position_ns = static_cast<std::int64_t>(position * static_cast<double>(nanoseconds));
    auto const horizon_ns = position_ns + static_cast<std::int64_t>(locked_horizon_seconds * static_cast<double>(nanoseconds));
    // Key IDs looked up once a call: frames share a handful.
    std::vector<std::pair<std::vector<std::uint8_t>, bool>> known;
    auto const locked = [&](media::CodedFrame const& frame) {
        if (!frame.encryption)
            return false;
        if (!state.keys)
            return true;
        for (auto const& [id, have] : known) {
            if (id == frame.encryption->key_id)
                return !have;
        }
        bool const have = state.keys->find(frame.encryption->key_id).has_value();
        known.emplace_back(frame.encryption->key_id, have);
        return !have;
    };
    std::optional<std::int64_t> earliest;
    if (video && video->description.encrypted) {
        auto it = video->frames.upper_bound(position_ns);
        if (it != video->frames.begin())
            --it;
        while (it != video->frames.begin() && !it->second.key)
            --it;
        if (it != video->frames.end()) {
            for (auto order = video->decode_order.lower_bound(it->second.decode_time_ns); order != video->decode_order.end(); ++order) {
                if (order->second >= horizon_ns && order->first >= horizon_ns)
                    break;
                auto const frame = video->frames.find(order->second);
                if (frame == video->frames.end() || !locked(frame->second))
                    continue;
                // The pictures decoded from here on: the earliest of the
                // next few shown.
                std::int64_t first = frame->first;
                int seen = 0;
                for (auto after = order; after != video->decode_order.end() && seen < 16; ++after, ++seen)
                    first = std::min(first, after->second);
                earliest = first;
                break;
            }
        }
    }
    if (audio && audio->description.encrypted) {
        auto it = audio->frames.upper_bound(position_ns);
        if (it != audio->frames.begin())
            --it;
        for (; it != audio->frames.end() && it->first < horizon_ns; ++it) {
            if (locked(it->second)) {
                earliest = std::min(earliest.value_or(it->first), it->first);
                break;
            }
        }
    }
    if (!earliest)
        return std::nullopt;
    return static_cast<double>(*earliest) / static_cast<double>(nanoseconds);
}

js::Value array_buffer_of(js::Interpreter& interp, std::span<std::uint8_t const> bytes)
{
    std::optional<js::ArrayBufferObject*> const buffer = js::allocate_array_buffer(interp, nullptr, static_cast<double>(bytes.size()), std::nullopt);
    if (!buffer)
        return js::Value::null();
    if (!bytes.empty())
        std::memcpy((*buffer)->data(), bytes.data(), bytes.size());
    return js::Value::object(*buffer);
}

// "Initialization Data Encountered" (EME §7.3.1): an encrypted event at the
// element for each initialization data the stream carries, once for each
// one met since the last load; its type and bytes are given only for media
// of the document's own origin (or CORS-approved), as the page could read
// those bytes itself. `now` fires them at once, for a caller that is the
// task the stream was parsed in (an append, whose update and updateend
// come after: MSE's segment parser loop queues the encrypted event first).
void initialization_data_encountered(Realm::Internals& in, MediaStateObject& state, std::vector<media::InitData> found, bool readable, bool now)
{
    for (media::InitData& data : found) {
        bool const seen = std::any_of(state.init_data_seen.begin(), state.init_data_seen.end(),
            [&](media::InitData const& each) { return each.type == data.type && each.data == data.data; });
        if (seen)
            continue;
        state.init_data_seen.push_back(data);
        trace("encrypted: " + data.type + " initialization data, " + std::to_string(data.data.size()) + " bytes");
        std::optional<std::vector<std::uint8_t>> bytes;
        std::string type;
        if (readable) {
            type = data.type;
            bytes = std::move(data.data);
        }
        auto held = std::make_shared<js::Persistent>(in.interpreter.heap(), js::Value::object(state.wrapper));
        auto fire_encrypted = [&in, held, type = std::move(type), bytes = std::move(bytes)] {
            Realm::Internals::Entry const entry(in);
            js::Interpreter& interp = in.interpreter;
            js::Interpreter::Roots const roots(interp);
            js::Value const init_data = bytes ? interp.root(array_buffer_of(interp, *bytes)) : js::Value::null();
            js::Value const init_data_type = interp.root(in.string(type));
            EventObject* event = in.new_event("MediaEncryptedEvent", "encrypted", false, false);
            interp.root(js::Value::object(event));
            event->members = { init_data_type, init_data };
            event->is_trusted = true;
            in.dispatch(*event, held->value().as_object());
        };
        if (now)
            fire_encrypted();
        else
            in.post_task(std::move(fire_encrypted));
    }
}

// --- A MediaSource's sound, decoded as it plays ---------------------------------------------

// The sound track among the element's buffers that this engine decodes
// (Opus, AAC, MP3), if it has one.
StreamBuffer::Track const* audio_track(MediaStateObject const& state)
{
    for (StreamBuffer const* buffer : buffers_of(state)) {
        for (StreamBuffer::Track const& track : buffer->tracks()) {
            // (A whole file may name a track and hold nothing of it.)
            if (track.description.kind == media::WebmTrack::Kind::Audio && !(state.file_buffer && state.file_complete && track.frames.empty())
                && media::audio_codec_supported(track.description.codec_id))
                return &track;
        }
    }
    return nullptr;
}

// Whether the autoplay attribute may start it unasked (the rule browsers
// share): silent media always; sound only once the reader has acted on the
// page, or in a tab opened on the file itself.
bool may_autoplay(Realm::Internals& in, MediaStateObject const& state)
{
    if (state.muted || state.volume == 0 || in.hooks.media_document)
        return true;
    // A page the reader has let listen or watch may be heard too: the other
    // end of a call is not kept waiting for a click.
    if (state.stream) {
        if (std::none_of(state.stream->tracks.begin(), state.stream->tracks.end(), [](MediaStreamTrackObject const* track) { return !track->video && !track->ended; }))
            return true;
        if (std::any_of(in.media_tracks.begin(), in.media_tracks.end(), [](js::Object* track) { return static_cast<MediaStreamTrackObject*>(track)->device.has_value(); }))
            return true;
    }
    if (!state.stream && !state.sound && audio_track(state) == nullptr)
        return true;
    // What the reader has said of the site's sound goes before the rule.
    if (int const said = in.hooks.site_permission ? in.hooks.site_permission("autoplay") : 0; said != 0)
        return said > 0;
    return has_sticky_activation(in);
}

constexpr unsigned stream_rate = 48000;
constexpr std::size_t stream_channels = 2;

// Muted since it began: no speakers are opened for a sound nobody hears, and
// none of it is decoded. The time is the clock's, as a silent file's is,
// until it is unmuted.
bool plays_unheard(MediaStateObject const& state)
{
    return state.muted && !state.device && !state.sound;
}

// Begins the device's stream at the playback position. Opus settles over
// what came before (the track's SeekPreRoll, 80 ms where it names none), so
// decoding starts that far back and the pre-roll is thrown away.
void start_stream(MediaStateObject& state, StreamBuffer::Track const& track)
{
    auto const position_ns = static_cast<std::int64_t>(state.position * static_cast<double>(nanoseconds));
    auto const preroll_ns = static_cast<std::int64_t>(track.description.seek_preroll_ns > 0 ? track.description.seek_preroll_ns : 80'000'000u);
    auto it = track.frames.upper_bound(std::max<std::int64_t>(0, position_ns - preroll_ns));
    if (it != track.frames.begin())
        --it;
    // Nothing buffered where playback stands: nothing to start from yet.
    if (it == track.frames.end() || it->first > position_ns + 20'000'000)
        return;
    state.audio->reset();
    state.pending.clear();
    state.next_audio_ns = it->first;
    state.pending_skip = position_ns > it->first ? static_cast<std::size_t>((position_ns - it->first) * stream_rate / nanoseconds) : 0;
    state.device->flush();
    state.sound_base = state.position;
    state.stream_started = true;
    trace("sound starts at " + std::to_string(state.position) + " from the frame at " + std::to_string(static_cast<double>(it->first) / 1e9));
}

// Decodes ahead of the device as far as it will take and the buffers hold:
// its ring takes seconds of sound, so a page kept busy is not heard.
void feed_stream(MediaStateObject& state, StreamBuffer::Track const& track)
{
    for (int turns = 0; turns < 4096; ++turns) {
        if (state.pending_skip > 0 && !state.pending.empty()) {
            std::size_t const frames = std::min(state.pending_skip, state.pending.size() / stream_channels);
            state.pending.erase(state.pending.begin(), state.pending.begin() + static_cast<std::ptrdiff_t>(frames * stream_channels));
            state.pending_skip -= frames;
        }
        if (!state.pending.empty()) {
            std::size_t const room = state.device->writable_frames();
            if (room == 0)
                return;
            std::size_t const frames = std::min(room, state.pending.size() / stream_channels);
            std::size_t const taken = state.device->write(std::span<float const>(state.pending.data(), frames * stream_channels));
            if (taken == 0)
                return;
            state.pending.erase(state.pending.begin(), state.pending.begin() + static_cast<std::ptrdiff_t>(taken * stream_channels));
            continue;
        }
        if (state.device->writable_frames() == 0)
            return;
        // The next frame by time, allowing its start to round a nanosecond
        // or so either side of where the last one ended; a hole wider than
        // that waits for the page to fill it, and the speakers run dry.
        auto const it = track.frames.lower_bound(state.next_audio_ns - 1'000'000);
        if (it == track.frames.end() || it->first > state.next_audio_ns + StreamBuffer::gap_slack_ns(track))
            return;
        if (it->first > state.next_audio_ns + 1'000'000) {
            // A hole the buffered ranges count as one stretch is played as
            // silence, so what is heard keeps the stream's own time.
            auto const silent = static_cast<std::size_t>((it->first - state.next_audio_ns) * stream_rate / nanoseconds);
            state.pending.insert(state.pending.end(), silent * stream_channels, 0.0f);
            state.next_audio_ns = it->first;
            continue;
        }
        // An encrypted packet is decrypted here, where the sound is decoded;
        // one whose key has not come waits for it, and the speakers run dry
        // (EME §7.3.4). One whose description does not fit it cannot be
        // read, and is concealed as any packet that cannot be.
        std::vector<std::uint8_t> clear;
        std::span<std::uint8_t const> packet = it->second.data;
        if (it->second.encryption) {
            std::optional<media::ContentKey> const key = key_for(state, it->second);
            if (!key)
                return;
            clear = it->second.data;
            if (!media::decrypt_sample(*it->second.encryption, *key, clear))
                clear.clear();
            packet = clear;
        }
        media::AudioDecoder::Result const result = state.audio->decode(packet, state.pending);
        if (result.ok)
            state.packets_decoded++;
        else
            state.packets_failed++;
        // Time by the packet's own frames at the stream's rate: exact where
        // the speakers' rate is not the stream's and the output's count rounds.
        state.next_audio_ns = it->first + static_cast<std::int64_t>(result.input_frames) * nanoseconds / state.audio->native_rate();
    }
}

// Plays a MediaSource's sound while the element advances: the speakers are
// opened once, held while it waits, and topped up at every tick.
void stream_media(Realm::Internals& in, MediaStateObject& state)
{
    StreamBuffer::Track const* const track = audio_track(state);
    if (track == nullptr || plays_unheard(state))
        return;
    bool const through_speakers = state.advancing && state.playback_rate == 1;
    if (through_speakers && !state.device && !state.device_tried) {
        state.device_tried = true;
        platform::AudioFormat format;
        format.rate = stream_rate;
        format.channels = static_cast<unsigned>(stream_channels);
        std::string error;
        state.device = open_speakers(in, format, error);
        trace(state.device ? "opened the speakers for the stream" : "no speakers: " + error);
        if (state.device)
            state.device->set_volume(state.muted ? 0.0 : state.volume);
    }
    if (!state.device)
        return;
    state.device->set_paused(!through_speakers);
    if (!through_speakers)
        return;
    if (!state.audio) {
        std::string error;
        state.audio = media::open_audio_decoder(track->description.codec_id, track->description.codec_private, error);
        if (!state.audio) {
            trace("no sound decoder: " + error);
            return;
        }
        trace("sound decodes as " + track->description.codec_id);
    }
    if (!state.stream_started)
        start_stream(state, *track);
    if (state.stream_started)
        feed_stream(state, *track);
    if (tracing() && state.device->clock().played_seconds - state.last_stream_trace >= 1.0) {
        platform::AudioClock const clock = state.device->clock();
        state.last_stream_trace = clock.played_seconds;
        trace("sound: heard " + std::to_string(state.sound_base + clock.played_seconds) + " s, " + std::to_string(clock.latency_seconds)
            + " s in flight, " + std::to_string(state.packets_decoded) + " packets decoded, " + std::to_string(state.packets_failed) + " not");
    }
}

// Where playback is by what has been heard, once the speakers have said.
std::optional<double> heard_position(MediaStateObject const& state)
{
    // (At a rate the speakers do not play at there is no stream: a change
    // of rate ends it, and one is begun again only at a rate of one.)
    if (!state.stream_started || !state.device || !state.device->ok())
        return std::nullopt;
    platform::AudioClock const clock = state.device->clock();
    if (!clock.valid)
        return std::nullopt;
    return state.sound_base + clock.played_seconds;
}

// Whether everything decodable has been decoded and heard: the last frame
// of an ended stream rarely reaches the declared duration to the sample.
bool stream_played_out(MediaStateObject const& state)
{
    StreamBuffer::Track const* const track = audio_track(state);
    if (track == nullptr || !state.stream_started || !state.device || !state.pending.empty())
        return false;
    if (track->frames.lower_bound(state.next_audio_ns - 1'000'000) != track->frames.end())
        return false;
    platform::AudioClock const clock = state.device->clock();
    return clock.valid && clock.written_seconds - clock.played_seconds < 0.01;
}

// --- A MediaSource's pictures, made as they come due -------------------------------------------

// The video track among the element's buffers that this engine decodes
// (VP9, H.264), if it has one.
StreamBuffer::Track const* video_track(MediaStateObject const& state)
{
    for (StreamBuffer const* buffer : buffers_of(state)) {
        for (StreamBuffer::Track const& track : buffer->tracks()) {
            if (track.description.kind == media::WebmTrack::Kind::Video
                && (track.description.codec_id == "V_VP9" || track.description.codec_id == "V_VP8" || track.description.codec_id == "V_H264"))
                return &track;
        }
    }
    return nullptr;
}

// Where the host shows the pictures itself, playback runs on while this
// thread is kept by the page's scripts: the frames are handed over as far
// ahead as the sound already given to the speakers reaches (their ring
// holds five seconds, and a fifth of one more is on its way out), so the
// pictures last as long as the sound does.
constexpr std::int64_t shown_handover_ahead_ns = 5'500'000'000;

// requestVideoFrameCallback's callbacks, each once, for the picture just
// shown: called from a task of their own with the time and what is known
// of the frame (HTML's VideoFrameCallbackMetadata).
void deliver_frame_callbacks(Realm::Internals& in, MediaStateObject& state, std::int64_t time_ns, int width, int height)
{
    std::vector<std::pair<std::uint32_t, js::Value>> taken;
    taken.swap(state.frame_callbacks);
    std::vector<std::shared_ptr<js::Persistent>> held;
    held.reserve(taken.size());
    for (auto const& [id, callback] : taken)
        held.push_back(std::make_shared<js::Persistent>(in.interpreter.heap(), callback));
    double const media_time = static_cast<double>(time_ns) / 1e9;
    double const presented = static_cast<double>(state.picture_frames);
    in.post_task([&in, held, media_time, width, height, presented] {
        Realm::Internals::Entry const entry(in);
        js::Interpreter& interp = in.interpreter;
        js::Interpreter::Roots const roots(interp);
        double const now = in.now();
        js::Object* metadata = interp.new_object();
        interp.root(js::Value::object(metadata));
        for (auto const& [name, value] : std::initializer_list<std::pair<char const*, double>> { { "presentationTime", now },
                 { "expectedDisplayTime", now }, { "width", static_cast<double>(width) }, { "height", static_cast<double>(height) },
                 { "mediaTime", media_time }, { "presentedFrames", presented }, { "processingDuration", 0 } })
            metadata->put(interp.key(name), js::Value::number(value), js::Enumerable);
        js::Value const arguments[] = { js::Value::number(now), js::Value::object(metadata) };
        for (std::shared_ptr<js::Persistent> const& callback : held)
            in.call_reporting(callback->value(), js::Value::undefined(), arguments, "requestVideoFrameCallback");
    });
}

// Shows the frame due at the position: the coded frames go to the pipeline
// from the key frame at or before it, and the newest picture it has made
// whose time has come is written into the element's bitmap.
// Opens the element's video pipeline, once, when it has a video track.
void open_video(Realm::Internals& in, MediaStateObject& state)
{
    StreamBuffer::Track const* const track = video_track(state);
    if (track == nullptr)
        return;
    if (!state.video && !state.video_tried) {
        state.video_tried = true;
        std::string error;
        if (in.hooks.open_video)
            state.video = in.hooks.open_video(track->description.codec_id, track->description.codec_private, error);
        else
            state.video = media::VideoPipeline::open(track->description.codec_id, track->description.codec_private, error);
        trace(state.video ? "video decodes on " + state.video->device() : "no video decoder: " + error);
        state.video_awaiting = state.video != nullptr;
        state.video_awaiting_since = in.now();
        state.prerolled = false;
        ++state.preroll_generation;
        if (state.video && in.hooks.video_layers) {
            state.clock = std::make_shared<media::PlaybackClock>();
            state.video->follow(state.clock, pictures_ahead_ns);
            publish_clock(in, state);
            trace("the host shows the pictures");
        }
    }
}

// The element is one the host may be asked to show the pictures of.
void list_presenting(Realm::Internals& in, MediaStateObject& state)
{
    if (state.presenting)
        return;
    in.presenting_media.push_back(&state);
    state.presenting = true;
}

void present_video(Realm::Internals& in, MediaStateObject& state)
{
    StreamBuffer::Track const* const track = video_track(state);
    if (track == nullptr)
        return;
    open_video(in, state);
    if (!state.video)
        return;
    list_presenting(in, state);
    auto const position_ns = static_cast<std::int64_t>(picture_position(state) * static_cast<double>(nanoseconds));
    // Frames already handed over that the page has since replaced — a
    // change of quality appends another stream over what was buffered.
    // Those not yet decoded are taken back, and what replaced them is
    // handed over in their place; where the decoder has been given some of
    // them, or what was replaced reaches back before the position, the
    // pictures start again from a key frame. (What the page takes out
    // behind the position has been shown already: nothing to do.)
    if (auto const [changed_from, changed_to] = track->take_changed();
        state.video_started && changed_from < state.next_video_ns && changed_to >= position_ns) {
        if (changed_from > position_ns && state.video->drop_from(changed_from)) {
            state.next_video_ns = changed_from;
            if (auto const at = track->frames.lower_bound(changed_from); at != track->frames.end())
                state.next_video_decode_ns = at->second.decode_time_ns;
            state.video_needs_key = true;
        } else {
            state.video_started = false;
        }
    }
    if (!state.video_started) {
        auto it = track->frames.upper_bound(position_ns);
        if (it != track->frames.begin())
            --it;
        while (it != track->frames.begin() && !it->second.key)
            --it;
        if (it == track->frames.end() || !it->second.key)
            return; // nothing buffered to begin from yet
        state.video->flush();
        // The pipeline chooses the frames to make pictures of by the
        // position it was last told. It hears the new one before the first
        // frame from here is queued: its thread starts on them at once, and
        // by the position before a seek back it took the frame sought for
        // one already passed and made no picture of it.
        if (!state.clock)
            state.video->set_clock(position_ns, position_ns + pictures_ahead_ns);
        state.next_video_ns = it->first;
        state.next_video_decode_ns = it->second.decode_time_ns;
        state.video_needs_key = false;
        state.video_started = true;
        state.decrypted_from.reset();
        trace("pictures start at " + std::to_string(state.position) + " from the key frame at "
            + std::to_string(static_cast<double>(it->first) / 1e9));
    }
    // In the order a decoder takes them (a picture leaning on a later one
    // comes after it), as far ahead as the window reaches by presentation
    // time: a picture past the window holds back those behind it too.
    int handed = 0;
    std::int64_t const ahead_ns = state.clock ? shown_handover_ahead_ns : handover_ahead_ns;
    for (auto it = track->decode_order.lower_bound(state.next_video_decode_ns); it != track->decode_order.end() && handed < 240; ++it) {
        auto const frame = track->frames.find(it->second);
        if (frame == track->frames.end())
            continue;
        if (frame->first >= position_ns + ahead_ns)
            break;
        // An encrypted frame goes with its key, to be decrypted on the
        // pipeline's thread; one whose key has not come holds back it and
        // every frame after it (EME §7.3.4), so nothing the decoder could
        // not read is ever handed to it.
        std::optional<media::ContentKey> key;
        if (frame->second.encryption) {
            key = key_for(state, frame->second);
            if (!key)
                break;
        }
        // What takes the place of frames taken back begins with a key
        // frame, or the decoder cannot go on from what it holds.
        if (std::exchange(state.video_needs_key, false) && !frame->second.key) {
            state.video_started = false;
            break;
        }
        if (key) {
            if (!state.decrypted_from)
                state.decrypted_from = state.video->counts();
            state.video->push(frame->first, frame->second.data, frame->second.encryption, *key);
        } else
            state.video->push(frame->first, frame->second.data);
        state.next_video_decode_ns = it->first + 1;
        state.next_video_ns = std::max(state.next_video_ns, frame->first + 1);
        ++handed;
    }
    // Decrypted frames the decoder cannot read, not one of them decoded: a key that is not the content's (Clear Key's licenses carry no
    // check of their own, so a wrong key decrypts to noise), or a stream
    // whose encryption is not what it says. That is media that cannot be
    // decoded (HTML §4.8.11.5, MEDIA_ERR_DECODE; MSE's end of stream with a
    // decode error): the noise is never shown.
    if (state.decrypted_from && state.error.is_null()) {
        media::VideoPipeline::Counts const now_counts = state.video->counts();
        if (now_counts.failed >= state.decrypted_from->failed + 3 && now_counts.decoded == state.decrypted_from->decoded) {
            trace("decrypted frames do not decode: a decode error");
            state.decrypted_from.reset();
            if (state.source != nullptr && state.source->ready == MediaSourceObject::Open)
                end_of_stream(in, *state.source, "decode");
            else
                source_failed(in, state, 3, "The decrypted media could not be decoded.");
            return;
        }
    }
    if (state.clock) {
        // The host shows the pictures as they come due, whatever this
        // thread is doing; here the element only keeps count — and its
        // bitmap the picture's size, which is what the layout wants of it.
        if (std::shared_ptr<media::ShownPicture const> const shown = state.video->show(); shown && shown->serial != state.shown_serial) {
            int const width = shown->width;
            int const height = shown->height;
            if (!state.picture || state.picture->width() != width || state.picture->height() != height) {
                state.picture = std::make_shared<Bitmap>(width, height, Color::rgb(0, 0, 0));
                state.picture_shape++;
            }
            state.picture_frames += shown->serial - state.shown_serial;
            state.shown_serial = shown->serial;
            state.picture_stale = true;
            state.video_awaiting = false;
            if (!state.frame_callbacks.empty())
                deliver_frame_callbacks(in, state, shown->time_ns, width, height);
        }
    } else {
        state.video->set_clock(position_ns, position_ns + pictures_ahead_ns);
        if (std::optional<media::VideoPicture> frame = state.video->take(position_ns)) {
            if (!state.picture || state.picture->width() != frame->width || state.picture->height() != frame->height) {
                state.picture = std::make_shared<Bitmap>(frame->width, frame->height);
                state.picture_shape++;
            }
            std::swap(state.picture->writable_pixels(), frame->rgba);
            state.video->recycle(std::move(frame->rgba));
            state.picture_frames++;
            state.video_awaiting = false;
            if (!state.frame_callbacks.empty())
                deliver_frame_callbacks(in, state, frame->time_ns, frame->width, frame->height);
        }
    }
    if (tracing() && std::abs(state.position - state.last_video_trace) >= 1.0) {
        state.last_video_trace = state.position;
        media::VideoPipeline::Counts const counts = state.video->counts();
        trace("pictures: at " + std::to_string(state.position) + " s, " + std::to_string(state.picture_frames) + " shown, "
            + std::to_string(counts.decoded) + " decoded, " + std::to_string(counts.made) + " made, " + std::to_string(counts.skipped)
            + " late, " + std::to_string(counts.failed) + " failed, on " + state.video->device() + ", " + std::to_string(state.video->queued()) + " queued, longest wait "
            + std::to_string(static_cast<int>(state.video->take_longest_wait_ms() + 0.5)) + " ms");
    }
}

// Says where playback stands to the clock that the pipeline, and a host
// that shows the pictures itself, read between this element's own looks.
void publish_clock(Realm::Internals& in, MediaStateObject& state)
{
    if (!state.clock || !state.video)
        return;
    media::PlaybackClock::State said;
    said.advancing = state.advancing;
    said.position = picture_position(state);
    said.preroll = state.preroll_asked;
    said.preroll_alone = audio_track(state) == nullptr || plays_unheard(state); // with sound, the element starts both
    said.preroll_generation = state.preroll_generation;
    said.preroll_pictures = preroll_pictures;
    said.at = std::chrono::steady_clock::now();
    said.rate = state.playback_rate;
    // As far as the element itself would go before it looked again: the
    // end of what is buffered where it stands.
    TimeRanges const buffered = element_buffered(state);
    TimeRange const* const range = media::range_at(buffered, state.position, true);
    said.limit = range != nullptr ? range->end : state.position;
    if (!std::isnan(state.duration))
        said.limit = std::min(said.limit, state.duration);
    said.limit = std::max(said.limit, said.position);
    // A device the host gave hears on the page's own clock, which only the
    // page's thread may ask.
    if (heard_position(state) && !in.hooks.open_audio) {
        said.heard = [device = state.device, base = state.sound_base]() -> std::optional<double> {
            if (!device->ok())
                return std::nullopt;
            platform::AudioClock const clock = device->clock();
            if (!clock.valid)
                return std::nullopt;
            return base + clock.played_seconds;
        };
    }
    state.clock->set(std::move(said));
    state.video->clock_changed();
}

// What a file the element holds whole does as time passes: everything is
// buffered, so what moves is the position — by what has been HEARD where
// there are speakers, and by the clock where there are none.
void update_sound(Realm::Internals& in, MediaStateObject& state)
{
    media::Sound const& sound = *state.sound;
    double const duration = sound.seconds();
    double const now = in.now();
    bool const playing = !state.paused && !state.seeking && !state.ended_fired;
    // The device plays at the rate the samples were made for; a page that
    // asks for another rate is answered by the clock until there is a
    // resampler to ask for it properly.
    bool const through_speakers = state.playback_rate == 1;
    if (playing && through_speakers)
        open_device(in, state);
    if (state.device)
        state.device->set_paused(!playing || !through_speakers);
    if (playing && through_speakers)
        feed_device(state);
    bool const heard = playing && through_speakers && state.device && state.device->ok() && state.device->clock().valid;

    double const before = state.position;
    if (playing) {
        if (heard)
            state.position = state.sound_base + state.device->clock().played_seconds;
        else
            state.position += (now - state.position_at) / 1000.0 * state.playback_rate;
        state.position = std::clamp(state.position, 0.0, duration);
        note_played(state, before, state.position);
    }
    state.position_at = now;
    state.advancing = playing;

    if (state.seeking) {
        state.seeking = false;
        queue_element_event(in, state, "timeupdate");
        queue_element_event(in, state, "seeked");
    }
    set_ready_state(in, state, HaveEnoughData);

    // The end: the clock has run out, and nothing is left in flight.
    bool const drained = !state.device || !state.device->ok() || state.fed_frames >= sound.frames();
    if (state.position >= duration - 0.0005 && drained) {
        dom::Node& node = state.wrapper->node();
        bool const loops = node.is_element() && static_cast<dom::Element&>(node).find_attribute("loop") != nullptr;
        state.position = duration;
        if (loops) {
            seek(in, state, 0);
            return;
        }
        if (!state.ended_fired) {
            state.ended_fired = true;
            state.advancing = false;
            queue_element_event(in, state, "timeupdate");
            if (!state.paused) {
                state.paused = true;
                queue_element_event(in, state, "pause");
                settle_play_promises(in, state, false, "AbortError", "The play() request was interrupted because playback ended.");
            }
            queue_element_event(in, state, "ended");
        }
    }
    // The periodic timeupdate says the position moved (HTML §4.8.11.8): a
    // clock held at the end of what is buffered is not news every 250 ms.
    if (state.advancing && now - state.last_time_update >= time_update_ms && state.position != state.last_time_update_position) {
        state.last_time_update = now;
        state.last_time_update_position = state.position;
        queue_element_event(in, state, "timeupdate");
    }
    arm_timer(in, state);
}

// --- A MediaStream (Media Capture §6) ---------------------------------------------------------

constexpr unsigned stream_speaker_channels = 2;

// The sound of a stream's tracks, mixed and handed to the speakers as it
// comes: nothing is held back for later, and nothing is made up for.
void play_stream_sound(Realm::Internals& in, MediaStateObject& state, bool playing)
{
    if (!playing || plays_unheard(state)) {
        state.stream_sounds.clear();
        if (state.device) {
            state.device->set_paused(true);
            state.device->flush();
        }
        return;
    }
    // Who is listened to: the live sound tracks, each from the moment it is
    // first seen here.
    std::erase_if(state.stream_sounds, [&state](std::unique_ptr<TrackListener> const& listener) {
        return std::none_of(state.stream->tracks.begin(), state.stream->tracks.end(),
            [&](MediaStreamTrackObject const* track) { return !track->ended && track->sound == listener->sound(); });
    });
    for (MediaStreamTrackObject const* const track : state.stream->tracks) {
        if (track->video || track->ended || !track->sound)
            continue;
        if (std::none_of(state.stream_sounds.begin(), state.stream_sounds.end(), [&](auto const& listener) { return listener->sound() == track->sound; }))
            state.stream_sounds.push_back(std::make_unique<TrackListener>(track->sound, stream_rate, stream_speaker_channels));
    }
    if (state.stream_sounds.empty())
        return;
    if (!state.device && !state.device_tried) {
        state.device_tried = true;
        platform::AudioFormat format;
        format.rate = stream_rate;
        format.channels = stream_speaker_channels;
        std::string error;
        state.device = open_speakers(in, format, error);
        trace(state.device ? "opened the speakers for a stream" : "no speakers: " + error);
        if (state.device)
            state.device->set_volume(state.muted ? 0.0 : state.volume);
    }
    std::size_t frames = std::numeric_limits<std::size_t>::max();
    for (std::unique_ptr<TrackListener> const& listener : state.stream_sounds) {
        // (One that has nothing yet does not keep the others waiting.)
        if (std::size_t const ready = listener->ready(); ready != 0)
            frames = std::min(frames, ready);
    }
    if (!state.device || !state.device->ok() || frames == std::numeric_limits<std::size_t>::max())
        return;
    state.device->set_paused(false);
    // More on its way to the speakers than a conversation bears: what is
    // new waits for no old sound.
    if (platform::AudioClock const clock = state.device->clock(); clock.valid && clock.written_seconds - clock.played_seconds > 0.25)
        state.device->flush();
    frames = std::min(frames, state.device->writable_frames());
    std::vector<float> mixed(frames * stream_speaker_channels, 0.0F);
    for (std::unique_ptr<TrackListener> const& listener : state.stream_sounds)
        listener->add_to(mixed);
    static_cast<void>(state.device->write(mixed));
}

// Takes what the stream shows now into the element's picture. True when
// the size is another than it was.
bool take_stream_picture(Realm::Internals& in, MediaStateObject& state)
{
    MediaStreamTrackObject* showing = nullptr;
    for (MediaStreamTrackObject* const track : state.stream->tracks) {
        if (track->video && !track->ended) {
            showing = track;
            break;
        }
    }
    // (With none left, the last picture stays.)
    if (!showing)
        return false;
    platform::Camera::Frame const frame = track_picture(*showing);
    if (!frame.picture || (showing == state.stream_video && frame.serial == state.stream_picture))
        return false;
    state.stream_video = showing;
    state.stream_picture = frame.serial;
    int const width = frame.picture->width();
    int const height = frame.picture->height();
    if (!state.picture || state.picture->width() != width || state.picture->height() != height) {
        state.picture = std::make_shared<Bitmap>(*frame.picture);
        state.picture_shape++;
    } else {
        state.picture->writable_pixels() = frame.picture->pixels();
    }
    state.picture_frames++;
    list_presenting(in, state);
    if (!state.frame_callbacks.empty())
        deliver_frame_callbacks(in, state, static_cast<std::int64_t>(state.position * static_cast<double>(nanoseconds)), width, height);
    bool const resized = state.video_width != static_cast<std::uint32_t>(width) || state.video_height != static_cast<std::uint32_t>(height);
    state.video_width = static_cast<std::uint32_t>(width);
    state.video_height = static_cast<std::uint32_t>(height);
    return resized;
}

// What an element playing a stream does as time passes. Its end is only
// found where events can be fired at once (`may_end`), in a task: a page
// that stops the tracks sees the element go on until it is done.
void update_stream(Realm::Internals& in, MediaStateObject& state, bool may_end)
{
    MediaStreamObject const& stream = *state.stream;
    double const now = in.now();
    dom::Node& node = state.wrapper->node();
    bool const shows = node.is_element() && static_cast<dom::Element&>(node).is_html("video");
    if (state.advancing) {
        state.position += (now - state.position_at) / 1000.0;
        state.played = { { 0, state.position } };
    }
    state.position_at = now;

    auto const live = [&stream](bool video) {
        return std::any_of(stream.tracks.begin(), stream.tracks.end(), [video](MediaStreamTrackObject const* track) { return track->video == video && !track->ended; });
    };
    bool const goes_on = shows ? stream.active() : live(false);
    if (state.ended_fired) {
        // A track put in after the end: the stream is there to be played again.
        if (!goes_on)
            return;
        state.ended_fired = false;
        set_duration(in, state, std::numeric_limits<double>::infinity());
        if (state.can_autoplay && node.is_element() && static_cast<dom::Element&>(node).find_attribute("autoplay") != nullptr && may_autoplay(in, state))
            internal_play(in, state);
    }

    bool const resized = shows && take_stream_picture(in, state);
    if (state.ready_state == HaveNothing) {
        // The size of the picture is known with the first of them; sound
        // alone has nothing to wait for.
        if (goes_on && (shows && live(true) ? state.picture != nullptr : live(false))) {
            set_duration(in, state, std::numeric_limits<double>::infinity());
            if (resized)
                queue_element_event(in, state, "resize");
            state.ready_state = HaveMetadata;
            queue_element_event(in, state, "loadedmetadata");
            set_ready_state(in, state, HaveEnoughData);
        }
    } else if (resized) {
        queue_element_event(in, state, "resize");
    }

    if (!goes_on && may_end && state.ready_state != HaveNothing) {
        state.advancing = false;
        state.ended_fired = true;
        play_stream_sound(in, state, false);
        js::Interpreter::Roots const roots(in.interpreter);
        in.interpreter.root(js::Value::object(&state));
        state.duration = state.position;
        bool const was_playing = !std::exchange(state.paused, true);
        std::uint64_t const generation = state.generation;
        for (std::string_view const type : { "durationchange", "timeupdate", "pause", "ended" }) {
            // (A listener may have given the element something else to play.)
            if (state.generation != generation || state.wrapper->detached())
                return;
            if (type != "pause" || was_playing)
                fire(in, state.wrapper, type);
        }
        if (was_playing)
            settle_play_promises(in, state, false, "AbortError", "The play() request was interrupted because playback ended.");
        return;
    }
    // (The first timeupdate comes once there is some time to tell of.)
    if (!std::exchange(state.advancing, !state.paused && goes_on && state.ready_state >= HaveFutureData))
        state.last_time_update = now;
    play_stream_sound(in, state, state.advancing);
    if (state.advancing && now - state.last_time_update >= time_update_ms && state.position != state.last_time_update_position) {
        state.last_time_update = now;
        state.last_time_update_position = state.position;
        queue_element_event(in, state, "timeupdate");
    }
    arm_timer(in, state);
}

// What the element holds of a file it fetched: all of it, from the moment
// it is read.
TimeRanges sound_buffered(MediaStateObject const& state)
{
    if (!state.sound || state.sound->frames() == 0)
        return {};
    return TimeRanges { { 0, state.sound->seconds() } };
}

// --- A file fetched in parts while it plays --------------------------------------------------
//
// HTML's resource fetch algorithm as the shipping engines run it: ranges
// of the file asked for one after another on the host's loader threads,
// each handed to the element's thread as it comes, so playing begins once
// the start is here, the rest arrives while it plays, and the page's
// thread never waits on the network. A server that answers a range with
// the whole file (200) is taken at its word; one that cannot be reached
// fails the load. A WAVE file is decoded once it is whole, as before.

constexpr std::uint64_t first_range_bytes = 512 * 1024;
constexpr std::uint64_t range_bytes = 2 * 1024 * 1024;

struct MediaFetch {
    // The page's side, set once: how a part reaches the element's thread.
    std::shared_ptr<Agent::RemoteTasks> remote;
    std::weak_ptr<bool> alive;
    Realm::Internals* internals = nullptr;
    std::unique_ptr<js::Persistent> element; // the page's thread alone touches it
    std::uint64_t generation = 0;
    std::atomic<bool> cancelled { false };
    // The loader's side, set once.
    net::Url url;
    net::ResourceRequest request;
    net::RequestGuard guard;
    std::function<bool(net::Url const&, net::ResourceRequest const&, net::RequestGuard const&, std::function<void(net::FetchResult const&)>)> hook;
    // Written on the loader's thread, read on the page's, under the lock.
    std::mutex mutex;
    std::deque<std::vector<std::uint8_t>> arrived;
    std::uint64_t received = 0;
    std::uint64_t total = 0; // the file's size once the server said; 0 until then
    bool finished = false;
    // The element has enough to begin with and nobody has played it: no part
    // is asked for, and the next one's start is kept, until it is played.
    bool hold = false;
    std::optional<std::uint64_t> held_from;
    std::string error; // set: the fetch failed, and `finished`
    int parts = 0;
    // The page's side: a WAVE file's parts, kept until it is whole.
    std::vector<std::uint8_t> wave;

    // Runs `step` on the page's thread with the element, if both still are.
    void post(std::shared_ptr<MediaFetch> const& self, std::function<void(Realm::Internals&, MediaStateObject&)> step)
    {
        auto run = [self, step = std::move(step)] {
            if (self->alive.expired() || !self->element || self->cancelled.load())
                return;
            auto* target = static_cast<MediaStateObject*>(self->element->value().as_object());
            step(*self->internals, *target);
        };
        std::function<void()> wake;
        {
            std::lock_guard<std::mutex> const lock(remote->mutex);
            remote->tasks.push_back(std::move(run));
            wake = remote->wake;
        }
        if (wake)
            wake();
    }
};

void take_media_parts(Realm::Internals& in, MediaStateObject& state);

// "bytes a-b/total" (or "bytes a-b/*") → total, 0 when unknown.
std::uint64_t content_range_total(std::vector<net::Header> const& headers)
{
    std::string const* const value = net::find_header(headers, "content-range");
    if (value == nullptr)
        return 0;
    std::size_t const slash = value->find('/');
    if (slash == std::string::npos)
        return 0;
    char* end = nullptr;
    unsigned long long const total = std::strtoull(value->c_str() + slash + 1, &end, 10);
    return end != value->c_str() + slash + 1 ? total : 0;
}

// Asks for the part from `from`, `length` bytes long; the answer, on the
// loader's thread, files the bytes and asks for the next part.
void request_media_part(std::shared_ptr<MediaFetch> const& fetch, std::uint64_t from, std::uint64_t length)
{
    net::ResourceRequest request = fetch->request;
    request.headers.push_back({ "Range", "bytes=" + std::to_string(from) + "-" + std::to_string(from + length - 1) });
    bool const asked = fetch->hook(fetch->url, request, fetch->guard, [fetch, from, length](net::FetchResult const& result) {
        if (fetch->cancelled.load())
            return;
        bool more = false;
        std::uint64_t next = from;
        {
            std::lock_guard<std::mutex> const lock(fetch->mutex);
            if (!result.response) {
                fetch->error = result.error.empty() ? "the media could not be fetched" : result.error;
                fetch->finished = true;
            } else {
                net::FetchResponse const& response = *result.response;
                ++fetch->parts;
                if (response.status == 206) {
                    std::uint64_t const total = content_range_total(response.headers);
                    if (total > 0)
                        fetch->total = total;
                    fetch->received += response.body.size();
                    fetch->arrived.push_back(response.body);
                    next = from + response.body.size();
                    // More while the server gave a full part and the end is not reached.
                    more = !response.body.empty() && response.body.size() >= length
                        && (fetch->total == 0 || fetch->received < fetch->total);
                    if (fetch->total > 0 && fetch->received >= fetch->total)
                        more = false;
                    fetch->finished = !more;
                } else if (response.status == 200 && from == 0) {
                    // The whole file: a server that takes no ranges.
                    fetch->total = response.body.size();
                    fetch->received = response.body.size();
                    fetch->arrived.push_back(response.body);
                    fetch->finished = true;
                } else if (response.status == 416 && from > 0) {
                    fetch->finished = true; // past the end: the file was shorter than its first answer said
                } else if (response.status >= 200 && response.status < 300 && from == 0) {
                    fetch->total = response.body.size();
                    fetch->received = response.body.size();
                    fetch->arrived.push_back(response.body);
                    fetch->finished = true;
                } else {
                    fetch->error = "the server answered " + std::to_string(response.status);
                    fetch->finished = true;
                }
            }
            if (more && fetch->hold) {
                fetch->held_from = next;
                more = false;
            }
        }
        fetch->post(fetch, [](Realm::Internals& in, MediaStateObject& state) { take_media_parts(in, state); });
        if (more && !fetch->cancelled.load())
            request_media_part(fetch, next, range_bytes);
    });
    if (!asked) {
        std::lock_guard<std::mutex> const lock(fetch->mutex);
        fetch->error = "the host gave no loader";
        fetch->finished = true;
    }
}

void start_progressive_fetch(Realm::Internals& in, MediaStateObject& state, net::Url const& url)
{
    auto fetch = std::make_shared<MediaFetch>();
    fetch->remote = in.agent.remote_tasks;
    fetch->alive = in.alive;
    fetch->internals = &in;
    fetch->element = std::make_unique<js::Persistent>(in.interpreter.heap(), js::Value::object(&state));
    fetch->generation = state.generation;
    fetch->url = url;
    fetch->request.method = "GET";
    fetch->request.headers.push_back({ "Accept", "*/*" });
    // No crossorigin attribute: mode no-cors, credentials included (HTML §4.8.11.5).
    fetch->request.credentials = true;
    fetch->request.destination = "audio";
    fetch->guard = in.request_guard(net::ResourceKind::Media);
    fetch->hook = in.hooks.fetch_in_background;
    state.fetch = fetch;
    state.file_complete = false;
    state.metadata_seen = false;
    state.network_state = NetworkLoading;
    trace("fetching " + url.serialize() + " in parts");
    request_media_part(fetch, 0, first_range_bytes);
}

// The parts that have come, filed; the page told of the file's tracks the
// first time they can be read, of progress, and of the end.
void take_media_parts(Realm::Internals& in, MediaStateObject& state)
{
    std::shared_ptr<MediaFetch> const fetch = state.fetch;
    if (!fetch || fetch->generation != state.generation)
        return;
    std::deque<std::vector<std::uint8_t>> parts;
    bool finished = false;
    std::string error;
    std::uint64_t received = 0;
    std::uint64_t total = 0;
    {
        std::lock_guard<std::mutex> const lock(fetch->mutex);
        parts.swap(fetch->arrived);
        finished = fetch->finished;
        error = fetch->error;
        received = fetch->received;
        total = fetch->total;
    }
    if (!error.empty()) {
        trace("fetch failed: " + error);
        state.fetch.reset();
        fail_load(in, state, "The media could not be fetched.");
        return;
    }
    // A WAVE file is read whole: its parts are kept until the end.
    std::vector<std::uint8_t>& wave = fetch->wave;
    for (std::vector<std::uint8_t>& part : parts) {
        if (!state.file_buffer && !state.sound) {
            bool const riff = part.size() >= 12 && part[0] == 'R' && part[1] == 'I' && part[2] == 'F' && part[3] == 'F';
            if (riff || !wave.empty()) {
                wave.insert(wave.end(), part.begin(), part.end());
                continue;
            }
            state.file_buffer = std::make_unique<StreamBuffer>();
        }
        if (!wave.empty()) {
            wave.insert(wave.end(), part.begin(), part.end());
            continue;
        }
        StreamBuffer::Appended const appended = state.file_buffer->append(part);
        if (!appended.ok) {
            trace("the file does not parse");
            fetch->cancelled.store(true);
            state.fetch.reset();
            state.file_buffer.reset();
            fail_load(in, state, "No decoder is available for this source.");
            return;
        }
        // A file of another origin keeps its initialization data to itself
        // (EME §7.3.1: CORS-same-origin media only).
        std::vector<media::InitData> found = state.file_buffer->take_init_data();
        if (!found.empty()) {
            bool const same_origin = fetch->url.serialize_origin() == in.origin_url.serialize_origin() && fetch->url.serialize_origin() != "null";
            initialization_data_encountered(in, state, std::move(found), same_origin, false);
        }
    }
    if (!wave.empty() && finished) {
        std::optional<media::Sound> decoded = media::decode_wav(wave);
        wave.clear();
        state.fetch.reset();
        state.file_complete = true;
        if (!decoded || decoded->frames() == 0) {
            fail_load(in, state, "No decoder is available for this source.");
            return;
        }
        state.sound = std::make_shared<media::Sound const>(std::move(*decoded));
        state.network_state = NetworkIdle;
        state.ready_state = HaveMetadata;
        state.position_at = in.now();
        queue_element_event(in, state, "loadedmetadata");
        set_duration(in, state, state.sound->seconds());
        update_sound(in, state);
        return;
    }
    if (state.file_buffer && !state.metadata_seen && state.file_buffer->has_init()) {
        bool playable = false;
        for (StreamBuffer::Track const& track : state.file_buffer->tracks()) {
            std::string const& codec = track.description.codec_id;
            if (codec == "V_VP9" || codec == "V_VP8" || codec == "V_H264" || media::audio_codec_supported(codec))
                playable = true;
        }
        if (!playable) {
            fetch->cancelled.store(true);
            state.fetch.reset();
            state.file_buffer.reset();
            fail_load(in, state, "No decoder is available for this source.");
            return;
        }
        state.metadata_seen = true;
        if (StreamBuffer::Track const* const video = state.file_buffer->track_of(media::WebmTrack::Kind::Video)) {
            state.video_width = video->description.width;
            state.video_height = video->description.height;
            queue_element_event(in, state, "resize");
        }
        state.ready_state = HaveMetadata;
        state.position_at = in.now();
        queue_element_event(in, state, "loadedmetadata");
        // The duration the file's header gives; trimmed to the frames once
        // whole. A stream with none in its header (an MP3 at a constant bit
        // rate) is measured by the file's size, as browsers do.
        std::optional<double> duration = state.file_buffer->duration_seconds();
        if (!duration && total > 0)
            duration = state.file_buffer->duration_for_size(total);
        set_duration(in, state, duration.value_or(state.file_buffer->highest_end()));
        trace("file: " + std::to_string(state.file_buffer->tracks().size()) + " tracks, " + std::to_string(state.duration) + " s from the header");
    }
    double const now = in.now();
    if (now - state.last_progress >= 350 || finished) {
        state.last_progress = now;
        queue_element_event(in, state, "progress");
    }
    if (finished) {
        state.fetch.reset();
        // All of it came, and nothing in it says what it is.
        if (!state.metadata_seen) {
            state.file_buffer.reset();
            fail_load(in, state, "No decoder is available for this source.");
            return;
        }
        state.file_complete = true;
        state.network_state = NetworkIdle;
        queue_element_event(in, state, "suspend");
        if (state.file_buffer) {
            double const duration = std::min(state.file_buffer->duration_seconds().value_or(state.file_buffer->highest_end()),
                state.file_buffer->highest_end());
            set_duration(in, state, duration);
            trace("file whole: " + std::to_string(received) + " bytes, " + std::to_string(duration) + " s");
        }
    }
    if (state.file_buffer && state.metadata_seen)
        update_media(in, state);
    if (state.fetch == fetch && !finished) {
        bool const hold = state.ready_state >= HaveFutureData && holds_back(state);
        std::lock_guard<std::mutex> const lock(fetch->mutex);
        if (hold && !fetch->hold) {
            state.network_state = NetworkIdle;
            queue_element_event(in, state, "suspend");
            trace("held at " + std::to_string(received) + " bytes until it is played");
        }
        fetch->hold = hold;
    }
}

// The element's preload attribute (HTML §4.8.11.5): "none", "metadata" (also
// when it is missing or says something unknown) or "auto" (also when empty).
std::string_view preload_of(MediaStateObject const& state)
{
    dom::Node& node = state.wrapper->node();
    dom::Attr const* const preload = node.is_element() ? static_cast<dom::Element&>(node).find_attribute("preload") : nullptr;
    if (preload == nullptr)
        return "metadata";
    std::string const said = ascii_lowered(preload->value);
    return said == "none" ? "none" : said.empty() || said == "auto" ? "auto" : "metadata";
}

// Whether the element waits to be played before it fetches more of its file
// than it needs to begin.
bool holds_back(MediaStateObject const& state)
{
    dom::Node& node = state.wrapper->node();
    bool const starts_itself = state.can_autoplay && node.is_element() && static_cast<dom::Element&>(node).find_attribute("autoplay") != nullptr;
    return state.paused && !state.seeking && !starts_itself && preload_of(state) != "auto";
}

// It is played, sought in, or its preload changed: the file put off is
// fetched, and one held is fetched on.
void resume_load(Realm::Internals& in, MediaStateObject& state)
{
    if (state.deferred) {
        net::Url const url = *std::exchange(state.deferred, std::nullopt);
        state.network_state = NetworkLoading;
        fetch_media(in, state, url);
        return;
    }
    std::shared_ptr<MediaFetch> const fetch = state.fetch;
    if (!fetch)
        return;
    std::optional<std::uint64_t> from;
    {
        std::lock_guard<std::mutex> const lock(fetch->mutex);
        if (!fetch->hold)
            return;
        fetch->hold = false;
        from = std::exchange(fetch->held_from, std::nullopt);
        if (!fetch->finished)
            state.network_state = NetworkLoading;
    }
    if (from)
        request_media_part(fetch, *from, range_bytes);
}

// Plays a file that is here whole; one nothing here decodes fails the way
// a browser without that decoder does.
void take_media_file(Realm::Internals& in, MediaStateObject& target, std::vector<std::uint8_t> const& bytes)
{
    std::optional<media::Sound> decoded = media::decode_wav(bytes);
    if (!decoded || decoded->frames() == 0) {
        // A WebM or MP4 file: filed whole, played as a MediaSource's
        // stream is, by the buffer's tracks.
        auto buffer = std::make_unique<StreamBuffer>();
        StreamBuffer::Appended const appended = buffer->append(bytes);
        bool playable = appended.ok && buffer->has_init();
        if (playable) {
            playable = false;
            for (StreamBuffer::Track const& track : buffer->tracks()) {
                std::string const& codec = track.description.codec_id;
                if (codec == "V_VP9" || codec == "V_VP8" || codec == "V_H264" || media::audio_codec_supported(codec))
                    playable = true;
            }
        }
        if (!playable) {
            fail_load(in, target, "No decoder is available for this source.");
            return;
        }
        target.file_buffer = std::move(buffer);
        if (StreamBuffer::Track const* const video = target.file_buffer->track_of(media::WebmTrack::Kind::Video)) {
            target.video_width = video->description.width;
            target.video_height = video->description.height;
            queue_element_event(in, target, "resize");
        }
        target.network_state = NetworkIdle;
        target.ready_state = HaveMetadata;
        target.position_at = in.now();
        queue_element_event(in, target, "loadedmetadata");
        // As long as the frames the file holds: a header that claims more
        // (an encoder's priming counted in) would never be reached.
        double const duration = std::min(target.file_buffer->duration_seconds().value_or(target.file_buffer->highest_end()),
            target.file_buffer->highest_end());
        set_duration(in, target, duration);
        trace("file: " + std::to_string(target.file_buffer->tracks().size()) + " tracks, " + std::to_string(duration) + " s");
        update_media(in, target);
        return;
    }
    target.sound = std::make_shared<media::Sound const>(std::move(*decoded));
    target.network_state = NetworkIdle;
    target.ready_state = HaveMetadata;
    target.position_at = in.now();
    queue_element_event(in, target, "loadedmetadata");
    set_duration(in, target, target.sound->seconds());
    update_sound(in, target);
}

// Fetches a src that names no MediaSource and reads what came back. Only
// what this build decodes plays; anything else fails the way a browser
// without that decoder does.
void fetch_media(Realm::Internals& in, MediaStateObject& state, net::Url const& url)
{
    if (in.hooks.fetch_in_background && (url.scheme == "http" || url.scheme == "https")) {
        start_progressive_fetch(in, state, url);
        return;
    }
    PageRequest request;
    request.url = url;
    request.mode = FetchMode::NoCors;
    request.credentials = FetchCredentials::SameOrigin;
    request.destination = "audio";
    auto held = std::make_shared<js::Persistent>(in.interpreter.heap(), js::Value::object(&state));
    auto shared = std::make_shared<PageRequest>(std::move(request));
    std::uint64_t const generation = state.generation;
    in.post_task([&in, held, shared, generation] {
        Realm::Internals::Entry const entry(in);
        auto& target = *static_cast<MediaStateObject*>(held->value().as_object());
        if (target.generation != generation)
            return;
        FetchOutcome const outcome = perform_fetch(in, *shared);
        if (target.generation != generation)
            return;
        trace("fetched " + shared->url.serialize() + ": " + (outcome.ok ? std::to_string(outcome.body.size()) + " bytes" : outcome.error));
        if (!outcome.ok || outcome.status < 200 || outcome.status >= 300) {
            fail_load(in, target, "The media could not be fetched.");
            return;
        }
        take_media_file(in, target, outcome.body);
    });
}

// --- MediaSource on the element -------------------------------------------------------------

void remove_all_buffers(Realm::Internals& in, MediaSourceObject& source)
{
    if (source.active != nullptr && !source.active->items.empty()) {
        source.active->items.clear();
        queue_fire(in, source.active, "removesourcebuffer");
    }
    if (source.buffers != nullptr && !source.buffers->items.empty()) {
        for (SourceBufferObject* buffer : source.buffers->items) {
            buffer->parent = nullptr;
            ++buffer->generation;
            buffer->updating = false;
        }
        source.buffers->items.clear();
        queue_fire(in, source.buffers, "removesourcebuffer");
    }
}

void detach_source(Realm::Internals& in, MediaStateObject& state)
{
    MediaSourceObject* const source = state.source;
    if (source == nullptr)
        return;
    state.source = nullptr;
    source->attached = nullptr;
    source->ready = MediaSourceObject::Closed;
    source->duration = std::nan("");
    remove_all_buffers(in, *source);
    queue_fire(in, source, "sourceclose");
}

void detach_stream(MediaStateObject& state)
{
    if (state.stream)
        std::erase(state.stream->players, static_cast<js::Object*>(&state));
    state.stream = nullptr;
    state.stream_video = nullptr;
    state.stream_picture = 0;
    state.stream_sounds.clear();
}

void try_sources(Realm::Internals& in, MediaStateObject& state);

// The next <source> is tried in a task, as the algorithm awaits a stable
// state between them.
void schedule_next_source(Realm::Internals& in, MediaStateObject& state)
{
    std::uint64_t const generation = ++state.generation;
    auto held = std::make_shared<js::Persistent>(in.interpreter.heap(), js::Value::object(&state));
    in.post_task([&in, held, generation] {
        Realm::Internals::Entry const entry(in);
        auto& chosen = *static_cast<MediaStateObject*>(held->value().as_object());
        if (chosen.generation == generation && !chosen.wrapper->detached())
            try_sources(in, chosen);
    });
}

void fail_load(Realm::Internals& in, MediaStateObject& state, std::string_view message)
{
    trace("load failed: " + std::string(message));
    // A <source> that fails is the <source>'s error, and the next is tried.
    if (state.candidate.is_object() && state.ready_state == HaveNothing) {
        queue_fire(in, state.candidate.as_object(), "error");
        schedule_next_source(in, state);
        return;
    }
    state.error = make_media_error(in, 4, message);
    state.network_state = NetworkNoSource;
    queue_element_event(in, state, "error");
    settle_play_promises(in, state, false, "NotSupportedError", "The element has no supported sources.");
}

// The media element load algorithm (HTML §4.8.11.5) as far as this engine
// has resources to select: a MediaSource by its object URL, or a failure.
void run_load(Realm::Internals& in, MediaStateObject& state)
{
    state.load_considered = true;
    state.candidate = js::Value::undefined();
    state.awaiting_source = false;
    state.deferred.reset();
    state.can_autoplay = true;
    ++state.generation;
    ++state.loads;
    settle_play_promises(in, state, false, "AbortError", "The play() request was interrupted by a new load request.");
    detach_source(in, state);
    detach_stream(state);
    if (state.network_state != NetworkEmpty) {
        queue_element_event(in, state, "emptied");
        state.ready_state = HaveNothing;
        state.paused = true;
        state.seeking = false;
        state.advancing = false;
        state.ended_fired = false;
        state.loaded_data = false;
        state.position = 0;
        state.played.clear();
        state.video_width = 0;
        state.video_height = 0;
        state.duration = std::nan("");
    }
    state.sound.reset();
    state.file_buffer.reset();
    if (state.fetch) {
        state.fetch->cancelled.store(true); // the parts on their way go nowhere
        state.fetch.reset();
    }
    state.file_complete = true;
    state.metadata_seen = false;
    state.device.reset();
    state.device_tried = false;
    state.fed_frames = 0;
    state.sound_base = 0;
    state.audio.reset();
    state.pending.clear();
    state.pending_skip = 0;
    state.next_audio_ns = 0;
    state.stream_started = false;
    // The decoder is kept for the next stream; what it held and the
    // picture shown are not.
    if (state.video)
        state.video->flush();
    state.video_started = false;
    state.video_awaiting = false;
    state.next_video_ns = 0;
    state.video_needs_key = false;
    state.waiting_for_key = false;
    state.init_data_seen.clear();
    if (state.picture) {
        state.picture.reset();
        state.picture_shape++;
    }
    state.advancing = false;
    publish_clock(in, state); // the clock lets go of the speakers with the element
    state.error = js::Value::null();
    // (A stream has no rate but its own, and what was set waits until it is gone.)
    if (!is_live(state))
        state.playback_rate = state.default_playback_rate;
    state.current_src.clear();
    schedule_selection(in, state);
}

// The resource selection algorithm's first steps (HTML §4.8.11.5): the
// element has no source, and the choice waits for a stable state, so the
// page that set the source sees the element emptied, with no source and
// currentSrc empty, before anything is chosen. play() on an element that
// was never loaded comes here too, without the load algorithm's abort.
void schedule_selection(Realm::Internals& in, MediaStateObject& state)
{
    state.network_state = NetworkNoSource;
    std::uint64_t const generation = state.generation;
    auto held = std::make_shared<js::Persistent>(in.interpreter.heap(), js::Value::object(&state));
    auto const choose = [&in, held, generation, made = std::make_shared<bool>(false)] {
        if (std::exchange(*made, true))
            return;
        Realm::Internals::Entry const entry(in);
        auto& chosen = *static_cast<MediaStateObject*>(held->value().as_object());
        if (chosen.generation != generation || chosen.wrapper->detached())
            return;
        select_resource(in, chosen);
    };
    // A stable state is a microtask (HTML §8.1.7.3): the choice is made as
    // the script that asked for it ends. Asked for by the parser, with no
    // script to end, it is made in a task; and the document's load event
    // waits for it, so one still open then is made first.
    js::NativeFunction* const job = in.interpreter.new_native("", 0,
        [choose, alive = std::weak_ptr<bool>(in.alive)](js::Interpreter&, js::Value const&, Args) -> Native {
            if (!alive.expired())
                choose();
            return js::Value::undefined();
        });
    in.interpreter.enqueue_microtask(js::Value::object(job), {});
    in.post_task(choose);
    if (in.ready_state != "complete")
        in.media_choices.push_back(choose);
}

void attach_source(Realm::Internals& in, MediaStateObject& state, MediaSourceObject& source)
{
    if (source.ready != MediaSourceObject::Closed || source.attached != nullptr) {
        fail_load(in, state, "The MediaSource is already in use.");
        return;
    }
    state.source = &source;
    source.attached = &state;
    source.ready = MediaSourceObject::Open;
    queue_fire(in, &source, "sourceopen");
    trace("MediaSource attached");
}

// The resource fetch algorithm: a MediaSource by its object URL is attached,
// anything else is a file to fetch and read.
void load_resource(Realm::Internals& in, MediaStateObject& state, net::Url const& url)
{
    auto const named = in.media_source_urls.find(url.serialize(true));
    auto* const source = named != in.media_source_urls.end() ? dynamic_cast<MediaSourceObject*>(named->second) : nullptr;
    if (source == nullptr) {
        // preload="none": nothing is asked for until it is played.
        // (A blob: is had already, or is nothing: that is said at once.)
        if (url.scheme != "blob" && preload_of(state) == "none" && holds_back(state)) {
            state.deferred = url;
            state.network_state = NetworkIdle;
            queue_element_event(in, state, "suspend");
            return;
        }
        fetch_media(in, state, url);
        return;
    }
    attach_source(in, state, *source);
}

// The <source> children in turn, from the one after the last tried: one with
// no address, a type nothing here plays or a media query that does not match
// fails at once with an error of its own; the first left is loaded. With none
// left the element waits for another to be put in.
void try_sources(Realm::Internals& in, MediaStateObject& state)
{
    dom::Node& node = state.wrapper->node();
    if (!node.is_element())
        return;
    auto& element = static_cast<dom::Element&>(node);
    dom::Node const* tried = nullptr;
    if (state.candidate.is_object()) {
        dom::Node const& last = static_cast<NodeWrapper*>(state.candidate.as_object())->node();
        if (last.parent() == &element)
            tried = &last;
    }
    state.awaiting_source = false;
    state.network_state = NetworkLoading;
    std::vector<dom::Node*> const children = element.children();
    for (dom::Node* const child : children) {
        if (tried != nullptr) {
            if (child == tried)
                tried = nullptr;
            continue;
        }
        if (!child->is_element() || !static_cast<dom::Element*>(child)->is_html("source"))
            continue;
        auto const& offered = static_cast<dom::Element&>(*child);
        js::Value const wrapped = js::Value::object(&wrapper_for(in, *child));
        state.candidate = wrapped;
        dom::Attr const* const src = offered.find_attribute("src");
        dom::Attr const* const type = offered.find_attribute("type");
        dom::Attr const* const query = offered.find_attribute("media");
        std::optional<net::Url> const url = src != nullptr && !src->value.empty() ? net::parse_url(src->value, &in.base_url()) : std::nullopt;
        if (url)
            state.current_src = url->serialize();
        if (!url || (type != nullptr && !type->value.empty() && type_support(type->value) == 0)
            || (query != nullptr && !css::media_query_matches(query->value, media_context(in)))) {
            queue_fire(in, wrapped.as_object(), "error");
            continue;
        }
        load_resource(in, state, *url);
        return;
    }
    state.network_state = NetworkNoSource;
    state.awaiting_source = true;
    // A play() waiting on the choice hears that nothing can be played.
    settle_play_promises(in, state, false, "NotSupportedError", "The element has no supported sources.");
}

// The resource selection algorithm, from step 6: the src attribute, else
// the <source> children, else nothing to load.
void select_resource(Realm::Internals& in, MediaStateObject& state)
{
    dom::Node& node = state.wrapper->node();
    if (!node.is_element())
        return;
    auto& element = static_cast<dom::Element&>(node);
    // srcObject before all else (step 6): what it holds is loaded, with no
    // address to say (currentSrc stays empty) and nothing to preload.
    if (state.src_object.is_object()) {
        state.network_state = NetworkLoading;
        queue_element_event(in, state, "loadstart");
        js::Object* const given = state.src_object.as_object();
        if (auto* const stream = dynamic_cast<MediaStreamObject*>(given)) {
            state.stream = stream;
            stream->players.push_back(&state);
            state.position_at = in.now();
            update_stream(in, state, true);
        } else if (auto* const source = dynamic_cast<MediaSourceObject*>(given)) {
            attach_source(in, state, *source);
        } else if (auto* const blob = dynamic_cast<BlobObject*>(given)) {
            take_media_file(in, state, blob->bytes());
        }
        return;
    }
    dom::Attr const* const src = element.find_attribute("src");
    if (src == nullptr) {
        if (!has_source_child(element)) {
            // Nothing to load: a play() waiting on the choice hears so.
            state.network_state = NetworkEmpty;
            settle_play_promises(in, state, false, "NotSupportedError", "The element has no supported sources.");
            return;
        }
        queue_element_event(in, state, "loadstart");
        try_sources(in, state);
        return;
    }
    state.network_state = NetworkLoading;
    queue_element_event(in, state, "loadstart");
    if (src->value.empty()) {
        fail_load(in, state, "The src attribute is empty.");
        return;
    }
    std::optional<net::Url> const url = net::parse_url(src->value, &in.base_url());
    state.current_src = url ? url->serialize() : std::string(src->value);
    if (url)
        load_resource(in, state, *url);
    else
        fail_load(in, state, "That is not an address a media element can load.");
}

// A fault in the stream, or endOfStream() with an error (MSE §3.5.6): a
// load that never got its metadata fails; one that did stops with a fatal
// error.
void source_failed(Realm::Internals& in, MediaStateObject& state, int code, std::string_view message)
{
    if (state.ready_state == HaveNothing) {
        fail_load(in, state, message);
        return;
    }
    state.error = make_media_error(in, code, message);
    state.network_state = NetworkIdle;
    state.advancing = false;
    queue_element_event(in, state, "error");
}

void end_of_stream(Realm::Internals& in, MediaSourceObject& source, std::string_view error)
{
    trace("endOfStream " + std::string(error));
    source.ready = MediaSourceObject::Ended;
    queue_fire(in, &source, "sourceended");
    MediaStateObject* const state = source.attached;
    if (error.empty()) {
        double highest = 0;
        for (SourceBufferObject const* buffer : source.buffers->items)
            highest = std::max(highest, buffer->buffer.highest_end());
        source.duration = highest;
        if (state != nullptr) {
            set_duration(in, *state, highest);
            update_media(in, *state);
        }
    } else if (state != nullptr) {
        source_failed(in, *state, error == "network" ? 2 : 3, error == "network" ? "A network error ended the stream." : "The stream could not be decoded.");
    }
}

// What an append or a removal leaves behind for the element to notice.
void buffer_changed(Realm::Internals& in, SourceBufferObject& buffer, bool init_segment)
{
    MediaSourceObject* const source = buffer.parent;
    if (source == nullptr)
        return;
    MediaStateObject* const state = source->attached;
    if (init_segment && !buffer.first_init_seen) {
        buffer.first_init_seen = true;
        source->active->items.push_back(&buffer);
        queue_fire(in, source->active, "addsourcebuffer");
    }
    if (init_segment && std::isnan(source->duration))
        source->duration = buffer.buffer.duration_seconds().value_or(std::numeric_limits<double>::infinity());
    double const highest = buffer.buffer.highest_end();
    if (!std::isnan(source->duration) && highest > source->duration)
        source->duration = highest;
    if (state == nullptr)
        return;
    set_duration(in, *state, source->duration);
    if (init_segment) {
        if (StreamBuffer::Track const* const video = buffer.buffer.track_of(media::WebmTrack::Kind::Video)) {
            if (video->description.width != state->video_width || video->description.height != state->video_height) {
                state->video_width = video->description.width;
                state->video_height = video->description.height;
                queue_element_event(in, *state, "resize");
            }
        }
        bool all = true;
        for (SourceBufferObject const* each : source->buffers->items)
            all = all && each->first_init_seen;
        if (all && state->ready_state == HaveNothing) {
            state->ready_state = HaveMetadata;
            state->network_state = NetworkIdle;
            state->position_at = in.now();
            queue_element_event(in, *state, "loadedmetadata");
        }
    }
    update_media(in, *state);
    // What a script appended is the script's own to read: the
    // initialization data in it is always given (EME §7.3.1).
    std::vector<media::InitData> found = buffer.buffer.take_init_data();
    if (!found.empty())
        initialization_data_encountered(in, *state, std::move(found), true, true);
}

// --- SourceBuffer ---------------------------------------------------------------------------

// The checks every changing call begins with; the "prepare append" half
// reopens an ended source (MSE §3.5.4).
Native refuse_if_busy(Realm::Internals& in, SourceBufferObject const& buffer)
{
    if (buffer.parent == nullptr)
        return in.throw_dom_exception("InvalidStateError", "This SourceBuffer has been removed from its MediaSource.");
    if (buffer.updating)
        return in.throw_dom_exception("InvalidStateError", "This SourceBuffer is still processing an append or a removal.");
    return js::Value::undefined();
}

void reopen_if_ended(Realm::Internals& in, MediaSourceObject& source)
{
    if (source.ready == MediaSourceObject::Ended) {
        source.ready = MediaSourceObject::Open;
        queue_fire(in, &source, "sourceopen");
    }
}

void finish_update(Realm::Internals& in, SourceBufferObject& buffer, bool failed)
{
    buffer.updating = false;
    fire(in, &buffer, failed ? "error" : "update");
    fire(in, &buffer, "updateend");
    // Media that arrived is progress on the element, said at most every
    // 350 ms while the source feeds it, as the shipping engines say it.
    if (!failed && buffer.parent != nullptr && buffer.parent->attached != nullptr) {
        MediaStateObject& state = *buffer.parent->attached;
        double const now = in.now();
        if (now - state.last_progress >= 350) {
            state.last_progress = now;
            queue_element_event(in, state, "progress");
        }
    }
}

Native append_buffer(js::Interpreter& interp, js::Value const& this_value, Args args)
{
    Realm::Internals& in = internals_of(interp);
    std::optional<SourceBufferObject*> const found = this_as<SourceBufferObject>(interp, this_value);
    if (!found)
        return std::nullopt;
    SourceBufferObject& buffer = **found;
    std::optional<std::span<std::uint8_t const>> const bytes = buffer_source_bytes(js::argument(args, 0));
    if (!bytes)
        return interp.throw_type_error("Failed to execute 'appendBuffer' on 'SourceBuffer': parameter 1 is not an ArrayBuffer or a view of one.");
    if (Native refused = refuse_if_busy(in, buffer); !refused)
        return refused;
    MediaSourceObject& source = *buffer.parent;
    if (source.attached != nullptr && !source.attached->error.is_null())
        return in.throw_dom_exception("InvalidStateError", "The media element has an error.");
    reopen_if_ended(in, source);
    double const position = source.attached != nullptr ? current_position(in, *source.attached) : 0;
    if (!buffer.buffer.evict(position, bytes->size()))
        return in.throw_dom_exception("QuotaExceededError", "The SourceBuffer is full, and nothing before the playback position is left to give up.");

    auto data = std::make_shared<std::vector<std::uint8_t>>(bytes->begin(), bytes->end());
    buffer.updating = true;
    std::uint64_t const generation = buffer.generation;
    // updatestart is owed from the moment of the call (MSE §3.5.4 step 10):
    // an abort() that comes before the append runs still sees it first.
    queue_fire(in, &buffer, "updatestart");
    auto held = std::make_shared<js::Persistent>(interp.heap(), this_value);
    in.post_task([&in, held, data, generation] {
        Realm::Internals::Entry const entry(in);
        auto& target = *static_cast<SourceBufferObject*>(held->value().as_object());
        if (target.generation != generation || target.parent == nullptr)
            return;
        StreamBuffer::Appended const appended = target.buffer.append(*data);
        if (tracing()) {
            std::string line = "append " + std::to_string(data->size()) + " bytes" + (appended.ok ? "" : " FAILED") + (appended.init_segment ? " init" : "")
                + " held=" + std::to_string(target.buffer.bytes()) + " buffered=";
            for (TimeRange const& range : target.buffer.buffered())
                line += "[" + std::to_string(range.start) + "," + std::to_string(range.end) + ")";
            for (StreamBuffer::Track const& track : target.buffer.tracks())
                line += " " + track.description.codec_id + ":" + std::to_string(track.frames.size());
            trace(line);
        }
        buffer_changed(in, target, appended.init_segment);
        finish_update(in, target, !appended.ok);
        if (!appended.ok && target.parent != nullptr && target.parent->ready == MediaSourceObject::Open)
            end_of_stream(in, *target.parent, "decode");
    });
    return js::Value::undefined();
}

Native remove_range(js::Interpreter& interp, js::Value const& this_value, Args args)
{
    Realm::Internals& in = internals_of(interp);
    std::optional<SourceBufferObject*> const found = this_as<SourceBufferObject>(interp, this_value);
    if (!found)
        return std::nullopt;
    SourceBufferObject& buffer = **found;
    std::optional<double> const start = interp.to_number(js::argument(args, 0));
    if (!start)
        return std::nullopt;
    std::optional<double> const end = interp.to_number(js::argument(args, 1));
    if (!end)
        return std::nullopt;
    if (Native refused = refuse_if_busy(in, buffer); !refused)
        return refused;
    MediaSourceObject& source = *buffer.parent;
    if (std::isnan(source.duration))
        return interp.throw_type_error("Failed to execute 'remove' on 'SourceBuffer': the duration is not known.");
    if (std::isnan(*start) || *start < 0 || *start > source.duration)
        return interp.throw_type_error("Failed to execute 'remove' on 'SourceBuffer': the start is outside the media.");
    if (std::isnan(*end) || *end <= *start)
        return interp.throw_type_error("Failed to execute 'remove' on 'SourceBuffer': the end must be after the start.");
    reopen_if_ended(in, source);

    buffer.updating = true;
    std::uint64_t const generation = buffer.generation;
    auto held = std::make_shared<js::Persistent>(interp.heap(), this_value);
    in.post_task([&in, held, generation, from = *start, to = *end] {
        Realm::Internals::Entry const entry(in);
        auto& target = *static_cast<SourceBufferObject*>(held->value().as_object());
        if (target.generation != generation || target.parent == nullptr)
            return;
        fire(in, &target, "updatestart");
        if (target.generation != generation || target.parent == nullptr)
            return;
        target.buffer.remove(from, to);
        buffer_changed(in, target, false);
        finish_update(in, target, false);
    });
    return js::Value::undefined();
}

void install_source_buffer(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Object* proto = define_interface(in, "SourceBuffer", in.prototype("EventTarget"));
    define_operation(interpreter, *proto, "appendBuffer", 1, append_buffer);
    define_operation(interpreter, *proto, "remove", 2, remove_range);
    define_operation(interpreter, *proto, "abort", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<SourceBufferObject*> const found = this_as<SourceBufferObject>(interp, this_value);
        if (!found)
            return std::nullopt;
        SourceBufferObject& buffer = **found;
        if (buffer.parent == nullptr || buffer.parent->ready != MediaSourceObject::Open)
            return internals.throw_dom_exception("InvalidStateError", "The MediaSource is not open.");
        if (buffer.updating) {
            ++buffer.generation;
            buffer.updating = false;
            queue_fire(internals, &buffer, "abort");
            queue_fire(internals, &buffer, "updateend");
        }
        buffer.buffer.reset_parser();
        buffer.buffer.append_window_start = 0;
        buffer.buffer.append_window_end = std::numeric_limits<double>::infinity();
        return js::Value::undefined();
    });
    define_operation(interpreter, *proto, "changeType", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<SourceBufferObject*> const found = this_as<SourceBufferObject>(interp, this_value);
        if (!found)
            return std::nullopt;
        std::optional<std::string> const type = internals.to_utf8(js::argument(args, 0));
        if (!type)
            return std::nullopt;
        if (type->empty())
            return interp.throw_type_error("Failed to execute 'changeType' on 'SourceBuffer': the type is empty.");
        if (Native refused = refuse_if_busy(internals, **found); !refused)
            return refused;
        if (type_support(*type, true) == 0)
            return internals.throw_dom_exception("NotSupportedError", "The type is not supported.");
        reopen_if_ended(internals, *(*found)->parent);
        (*found)->buffer.reset_parser();
        return js::Value::undefined();
    });

    define_getter(in, *proto, "updating", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<SourceBufferObject*> const found = this_as<SourceBufferObject>(interp, this_value);
        if (!found)
            return std::nullopt;
        return js::Value::boolean((*found)->updating);
    });
    define_getter(in, *proto, "buffered", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<SourceBufferObject*> const found = this_as<SourceBufferObject>(interp, this_value);
        if (!found)
            return std::nullopt;
        if ((*found)->parent == nullptr)
            return internals.throw_dom_exception("InvalidStateError", "This SourceBuffer has been removed from its MediaSource.");
        return make_time_ranges(internals, (*found)->buffer.buffered((*found)->parent->ready == MediaSourceObject::Ended));
    });
    define_getter(
        in, *proto, "mode",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<SourceBufferObject*> const found = this_as<SourceBufferObject>(interp, this_value);
            if (!found)
                return std::nullopt;
            return internals_of(interp).string((*found)->buffer.mode == StreamBuffer::Mode::Sequence ? "sequence" : "segments");
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            Realm::Internals& internals = internals_of(interp);
            std::optional<SourceBufferObject*> const found = this_as<SourceBufferObject>(interp, this_value);
            if (!found)
                return std::nullopt;
            std::optional<std::string> const mode = internals.to_utf8(js::argument(args, 0));
            if (!mode)
                return std::nullopt;
            if (*mode != "segments" && *mode != "sequence")
                return js::Value::undefined(); // not a value of the enumeration: ignored
            if (Native refused = refuse_if_busy(internals, **found); !refused)
                return refused;
            StreamBuffer& buffer = (*found)->buffer;
            if (buffer.parsing_media_segment())
                return internals.throw_dom_exception("InvalidStateError", "A media segment is being parsed.");
            reopen_if_ended(internals, *(*found)->parent);
            buffer.mode = *mode == "sequence" ? StreamBuffer::Mode::Sequence : StreamBuffer::Mode::Segments;
            if (buffer.mode == StreamBuffer::Mode::Sequence)
                buffer.group_start = buffer.group_end();
            return js::Value::undefined();
        });

    struct Number {
        char const* name;
        double StreamBuffer::* member;
    };
    static constexpr Number numbers[] = { { "timestampOffset", &StreamBuffer::timestamp_offset },
        { "appendWindowStart", &StreamBuffer::append_window_start }, { "appendWindowEnd", &StreamBuffer::append_window_end } };
    for (Number const& number : numbers) {
        auto const member = number.member;
        std::string const name = number.name;
        define_getter(
            in, *proto, name,
            [member](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                std::optional<SourceBufferObject*> const found = this_as<SourceBufferObject>(interp, this_value);
                if (!found)
                    return std::nullopt;
                return js::Value::number((*found)->buffer.*member);
            },
            [member, name](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                Realm::Internals& internals = internals_of(interp);
                std::optional<SourceBufferObject*> const found = this_as<SourceBufferObject>(interp, this_value);
                if (!found)
                    return std::nullopt;
                std::optional<double> const value = interp.to_number(js::argument(args, 0));
                if (!value)
                    return std::nullopt;
                StreamBuffer& buffer = (*found)->buffer;
                if (name == "timestampOffset" && !std::isfinite(*value))
                    return interp.throw_type_error("The provided double value is non-finite.");
                if (Native refused = refuse_if_busy(internals, **found); !refused)
                    return refused;
                if (name == "timestampOffset") {
                    if (buffer.parsing_media_segment())
                        return internals.throw_dom_exception("InvalidStateError", "A media segment is being parsed.");
                    reopen_if_ended(internals, *(*found)->parent);
                    if (buffer.mode == StreamBuffer::Mode::Sequence)
                        buffer.group_start = *value;
                } else if (name == "appendWindowStart") {
                    if (!std::isfinite(*value) || *value < 0 || *value >= buffer.append_window_end)
                        return interp.throw_type_error("The append window's start must be at least 0 and before its end.");
                } else if (std::isnan(*value) || *value <= buffer.append_window_start) {
                    return interp.throw_type_error("The append window's end must be after its start.");
                }
                buffer.*member = *value;
                return js::Value::undefined();
            });
    }
    static constexpr std::string_view buffer_events[] = { "updatestart", "update", "updateend", "error", "abort" };
    define_event_handlers(in, *proto, buffer_events);

    js::Object* list = define_interface(in, "SourceBufferList", in.prototype("EventTarget"));
    define_getter(in, *list, "length", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<SourceBufferListObject*> const found = this_as<SourceBufferListObject>(interp, this_value);
        if (!found)
            return std::nullopt;
        return js::Value::number(static_cast<double>((*found)->items.size()));
    });
    static constexpr std::string_view list_events[] = { "addsourcebuffer", "removesourcebuffer" };
    define_event_handlers(in, *list, list_events);
}

// --- MediaSource ----------------------------------------------------------------------------

void install_media_source(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Object* proto = define_interface(in, "MediaSource", in.prototype("EventTarget"),
        [](js::Interpreter& interp, Args, js::Object*) -> Native {
            Realm::Internals& internals = internals_of(interp);
            js::Interpreter::Roots const roots(interp);
            auto* made = interp.heap().allocate<MediaSourceObject>(internals.prototype("MediaSource"));
            interp.root(js::Value::object(made));
            made->buffers = interp.heap().allocate<SourceBufferListObject>(internals.prototype("SourceBufferList"));
            made->active = interp.heap().allocate<SourceBufferListObject>(internals.prototype("SourceBufferList"));
            return js::Value::object(made);
        },
        0);
    js::Value const constructor = *interpreter.get(*interpreter.global(), interpreter.key("MediaSource"));
    define_operation(interpreter, *constructor.as_object(), "isTypeSupported", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        std::optional<std::string> const type = internals_of(interp).to_utf8(js::argument(args, 0));
        if (!type)
            return std::nullopt;
        trace("isTypeSupported " + *type + " -> " + (type_support(*type, true) > 0 ? "yes" : "no"));
        return js::Value::boolean(type_support(*type, true) > 0);
    });
    // A static attribute: an accessor on the interface object (WebIDL).
    define_getter(in, *constructor.as_object(), "canConstructInDedicatedWorker",
        [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::boolean(false); });

    define_getter(in, *proto, "readyState", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<MediaSourceObject*> const found = this_as<MediaSourceObject>(interp, this_value);
        if (!found)
            return std::nullopt;
        static constexpr std::string_view names[] = { "closed", "open", "ended" };
        return internals_of(interp).string(names[(*found)->ready]);
    });
    define_getter(in, *proto, "sourceBuffers", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<MediaSourceObject*> const found = this_as<MediaSourceObject>(interp, this_value);
        if (!found)
            return std::nullopt;
        return js::Value::object((*found)->buffers);
    });
    define_getter(in, *proto, "activeSourceBuffers", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<MediaSourceObject*> const found = this_as<MediaSourceObject>(interp, this_value);
        if (!found)
            return std::nullopt;
        return js::Value::object((*found)->active);
    });
    define_getter(
        in, *proto, "duration",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<MediaSourceObject*> const found = this_as<MediaSourceObject>(interp, this_value);
            if (!found)
                return std::nullopt;
            return js::Value::number((*found)->ready == MediaSourceObject::Closed ? std::nan("") : (*found)->duration);
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            Realm::Internals& internals = internals_of(interp);
            std::optional<MediaSourceObject*> const found = this_as<MediaSourceObject>(interp, this_value);
            if (!found)
                return std::nullopt;
            std::optional<double> const value = interp.to_number(js::argument(args, 0));
            if (!value)
                return std::nullopt;
            if (std::isnan(*value) || *value < 0)
                return interp.throw_type_error("Failed to set the 'duration' property on 'MediaSource': the value is negative or not a number.");
            MediaSourceObject& source = **found;
            if (source.ready != MediaSourceObject::Open)
                return internals.throw_dom_exception("InvalidStateError", "The MediaSource is not open.");
            // The duration change algorithm (MSE §3.15.1): a duration before
            // the latest frame BEGINS is refused; one inside the last frame
            // is rounded up to where that frame ends.
            double highest_start = 0;
            double highest_end = 0;
            for (SourceBufferObject const* buffer : source.buffers->items) {
                if (buffer->updating)
                    return internals.throw_dom_exception("InvalidStateError", "A SourceBuffer is still updating.");
                highest_start = std::max(highest_start, buffer->buffer.highest_start());
                highest_end = std::max(highest_end, buffer->buffer.highest_end());
            }
            if (*value < highest_start)
                return internals.throw_dom_exception("InvalidStateError", "The duration cannot be set before the latest frame buffered; remove that first.");
            double const duration = std::max(*value, highest_end);
            source.duration = duration;
            if (source.attached != nullptr) {
                set_duration(internals, *source.attached, duration);
                update_media(internals, *source.attached);
            }
            return js::Value::undefined();
        });

    define_operation(interpreter, *proto, "addSourceBuffer", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<MediaSourceObject*> const found = this_as<MediaSourceObject>(interp, this_value);
        if (!found)
            return std::nullopt;
        std::optional<std::string> const type = internals.to_utf8(js::argument(args, 0));
        if (!type)
            return std::nullopt;
        if (type->empty())
            return interp.throw_type_error("Failed to execute 'addSourceBuffer' on 'MediaSource': the type is empty.");
        if (type_support(*type, true) == 0)
            return internals.throw_dom_exception("NotSupportedError", "The type is not supported.");
        MediaSourceObject& source = **found;
        if (source.ready != MediaSourceObject::Open)
            return internals.throw_dom_exception("InvalidStateError", "The MediaSource is not open.");
        if (source.buffers->items.size() >= 16)
            return internals.throw_dom_exception("QuotaExceededError", "This MediaSource cannot hold another SourceBuffer.");
        js::Interpreter::Roots const roots(interp);
        auto* made = interp.heap().allocate<SourceBufferObject>(internals.prototype("SourceBuffer"));
        interp.root(js::Value::object(made));
        trace("addSourceBuffer " + *type);
        {
            std::string const lowered = ascii_lowered(*type);
            std::string_view const essence = trimmed(std::string_view(lowered).substr(0, lowered.find(';')));
            made->buffer.expect(essence == "video/mp4" || essence == "audio/mp4" ? StreamBuffer::Container::Mp4 : StreamBuffer::Container::WebM);
        }
        made->parent = &source;
        source.buffers->items.push_back(made);
        queue_fire(internals, source.buffers, "addsourcebuffer");
        return js::Value::object(made);
    });
    define_operation(interpreter, *proto, "removeSourceBuffer", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<MediaSourceObject*> const found = this_as<MediaSourceObject>(interp, this_value);
        if (!found)
            return std::nullopt;
        js::Value const given = js::argument(args, 0);
        auto* const buffer = given.is_object() ? dynamic_cast<SourceBufferObject*>(given.as_object()) : nullptr;
        if (buffer == nullptr)
            return interp.throw_type_error("Failed to execute 'removeSourceBuffer' on 'MediaSource': parameter 1 is not of type 'SourceBuffer'.");
        MediaSourceObject& source = **found;
        auto& items = source.buffers->items;
        auto const where = std::find(items.begin(), items.end(), buffer);
        if (where == items.end())
            return internals.throw_dom_exception("NotFoundError", "The SourceBuffer is not in this MediaSource.");
        if (buffer->updating) {
            ++buffer->generation;
            buffer->updating = false;
            queue_fire(internals, buffer, "abort");
            queue_fire(internals, buffer, "updateend");
        }
        auto& active = source.active->items;
        auto const active_where = std::find(active.begin(), active.end(), buffer);
        if (active_where != active.end()) {
            active.erase(active_where);
            queue_fire(internals, source.active, "removesourcebuffer");
        }
        items.erase(where);
        buffer->parent = nullptr;
        queue_fire(internals, source.buffers, "removesourcebuffer");
        if (source.attached != nullptr)
            update_media(internals, *source.attached);
        return js::Value::undefined();
    });
    define_operation(interpreter, *proto, "endOfStream", 0, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<MediaSourceObject*> const found = this_as<MediaSourceObject>(interp, this_value);
        if (!found)
            return std::nullopt;
        std::string error;
        if (!js::argument(args, 0).is_undefined()) {
            std::optional<std::string> const given = internals.to_utf8(args[0]);
            if (!given)
                return std::nullopt;
            if (*given != "network" && *given != "decode")
                return interp.throw_type_error("Failed to execute 'endOfStream' on 'MediaSource': the error is not 'network' or 'decode'.");
            error = *given;
        }
        MediaSourceObject& source = **found;
        if (source.ready != MediaSourceObject::Open)
            return internals.throw_dom_exception("InvalidStateError", "The MediaSource is not open.");
        for (SourceBufferObject const* buffer : source.buffers->items) {
            if (buffer->updating)
                return internals.throw_dom_exception("InvalidStateError", "A SourceBuffer is still updating.");
        }
        end_of_stream(internals, source, error);
        return js::Value::undefined();
    });
    for (auto const& [name, length] : { std::pair { "setLiveSeekableRange", 2 }, std::pair { "clearLiveSeekableRange", 0 } }) {
        define_operation(interpreter, *proto, name, length, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<MediaSourceObject*> const found = this_as<MediaSourceObject>(interp, this_value);
            if (!found)
                return std::nullopt;
            if ((*found)->ready != MediaSourceObject::Open)
                return internals_of(interp).throw_dom_exception("InvalidStateError", "The MediaSource is not open.");
            return js::Value::undefined();
        });
    }
    static constexpr std::string_view source_events[] = { "sourceopen", "sourceended", "sourceclose" };
    define_event_handlers(in, *proto, source_events);
}

// --- HTMLMediaElement -----------------------------------------------------------------------

void install_media_element(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Object* ranges = define_interface(in, "TimeRanges", nullptr);
    define_getter(in, *ranges, "length", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<TimeRangesObject*> const found = this_as<TimeRangesObject>(interp, this_value);
        if (!found)
            return std::nullopt;
        return js::Value::number(static_cast<double>((*found)->ranges.size()));
    });
    for (bool const start : { true, false }) {
        define_operation(interpreter, *ranges, start ? "start" : "end", 1, [start](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<TimeRangesObject*> const found = this_as<TimeRangesObject>(interp, this_value);
            if (!found)
                return std::nullopt;
            std::optional<double> const index = interp.to_number(js::argument(args, 0));
            if (!index)
                return std::nullopt;
            TimeRanges const& held = (*found)->ranges;
            if (std::isnan(*index) || *index < 0 || *index >= static_cast<double>(held.size()))
                return internals_of(interp).throw_dom_exception("IndexSizeError", "The index is not in the ranges.");
            TimeRange const& range = held[static_cast<std::size_t>(*index)];
            return js::Value::number(start ? range.start : range.end);
        });
    }
    js::Object* media_error = define_interface(in, "MediaError", nullptr);
    js::Value const error_constructor = *interpreter.get(*interpreter.global(), interpreter.key("MediaError"));
    for (auto const& [name, value] : { std::pair { "MEDIA_ERR_ABORTED", 1 }, std::pair { "MEDIA_ERR_NETWORK", 2 }, std::pair { "MEDIA_ERR_DECODE", 3 },
             std::pair { "MEDIA_ERR_SRC_NOT_SUPPORTED", 4 } }) {
        media_error->put(interpreter.key(name), js::Value::number(value), js::Enumerable);
        error_constructor.as_object()->put(interpreter.key(name), js::Value::number(value), js::Enumerable);
    }

    // What getVideoPlaybackQuality() answers with, and the track lists —
    // each empty: the engine reads no text tracks and exposes no audio or
    // video track objects yet, but a player asking finds the lists, their
    // length and their events, as it would in any browser.
    define_interface(in, "VideoPlaybackQuality", nullptr);
    for (char const* const name : { "TextTrackList", "AudioTrackList", "VideoTrackList" }) {
        js::Object* list = define_interface(in, name, in.prototype("EventTarget"));
        define_getter(in, *list, "length", [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::number(0); });
        define_operation(interpreter, *list, "getTrackById", 1, [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::null(); });
        static constexpr std::string_view list_events[] = { "change", "addtrack", "removetrack" };
        define_event_handlers(in, *list, list_events);
    }

    js::Object& element = *in.prototype("HTMLMediaElement");
    js::Object& video_element = *in.prototype("HTMLVideoElement");
    // The handlers Encrypted Media puts on a media element and Picture-in-
    // Picture on a video, beside the GlobalEventHandlers every element has.
    static constexpr std::string_view media_event_types[] = { "encrypted", "waitingforkey" };
    static constexpr std::string_view video_event_types[] = { "enterpictureinpicture", "leavepictureinpicture" };
    define_event_handlers(in, element, media_event_types);
    define_event_handlers(in, video_element, video_event_types);
    element_getter(in, element, "currentSrc", [](Realm::Internals& internals, dom::Element& e) -> Native {
        return internals.string(live_state_of(internals, e).current_src);
    });
    element_accessor(
        in, element, "srcObject", [](Realm::Internals& internals, dom::Element& e) -> Native { return state_of(internals, e).src_object; },
        [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
            if (!value.is_nullish()
                && !(value.is_object()
                    && (dynamic_cast<MediaStreamObject*>(value.as_object()) || dynamic_cast<MediaSourceObject*>(value.as_object())
                        || dynamic_cast<BlobObject*>(value.as_object()))))
                return internals.interpreter.throw_type_error("Failed to set the 'srcObject' property on 'HTMLMediaElement': The provided value is not of type '(MediaStream or MediaSource or Blob)'.");
            MediaStateObject& state = state_of(internals, e);
            bool const was_live = is_live(state);
            double const rate = state.playback_rate;
            state.src_object = value.is_object() ? value : js::Value::null();
            run_load(internals, state);
            // The rate a stream kept out of sight is the default one now.
            if (was_live && !is_live(state) && state.playback_rate != rate)
                queue_element_event(internals, state, "ratechange");
            return js::Value::undefined();
        });
    // A stream has nothing to load ahead of itself: preload says "none" while
    // one is there, and writing it waits (Media Capture §6.1).
    element_accessor(
        in, element, "preload",
        [](Realm::Internals& internals, dom::Element& e) -> Native {
            MediaStateObject& state = state_of(internals, e);
            return internals.string(is_live(state) ? std::string_view("none") : preload_of(state));
        },
        [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
            std::optional<std::string> const text = internals.to_utf8(value);
            if (!text)
                return std::nullopt;
            if (!is_live(state_of(internals, e)))
                set_attribute(internals, e, "preload", *text);
            return js::Value::undefined();
        });
    element_getter(in, element, "paused", [](Realm::Internals& internals, dom::Element& e) -> Native { return js::Value::boolean(live_state_of(internals, e).paused); });
    element_getter(in, element, "seeking", [](Realm::Internals& internals, dom::Element& e) -> Native { return js::Value::boolean(live_state_of(internals, e).seeking); });
    element_getter(in, element, "ended", [](Realm::Internals& internals, dom::Element& e) -> Native { return js::Value::boolean(live_state_of(internals, e).ended_fired); });
    element_getter(in, element, "duration", [](Realm::Internals& internals, dom::Element& e) -> Native { return js::Value::number(live_state_of(internals, e).duration); });
    element_getter(in, element, "readyState", [](Realm::Internals& internals, dom::Element& e) -> Native { return js::Value::number(live_state_of(internals, e).ready_state); });
    element_getter(in, element, "networkState", [](Realm::Internals& internals, dom::Element& e) -> Native { return js::Value::number(live_state_of(internals, e).network_state); });
    element_getter(in, element, "error", [](Realm::Internals& internals, dom::Element& e) -> Native { return live_state_of(internals, e).error; });
    element_getter(in, element, "buffered", [](Realm::Internals& internals, dom::Element& e) -> Native { return make_time_ranges(internals, element_buffered(live_state_of(internals, e))); });
    element_getter(in, element, "played", [](Realm::Internals& internals, dom::Element& e) -> Native {
        MediaStateObject& state = live_state_of(internals, e);
        update_media(internals, state);
        return make_time_ranges(internals, state.played);
    });
    element_getter(in, element, "seekable", [](Realm::Internals& internals, dom::Element& e) -> Native {
        MediaStateObject const& state = live_state_of(internals, e);
        TimeRanges seekable;
        // A file held whole can be sought anywhere within it.
        if (state.sound)
            return make_time_ranges(internals, sound_buffered(state));
        if (state.source != nullptr && !std::isnan(state.duration)) {
            if (std::isfinite(state.duration)) {
                seekable.push_back({ 0, state.duration });
            } else {
                TimeRanges const buffered = element_buffered(state);
                if (!buffered.empty())
                    seekable.push_back({ 0, buffered.back().end });
            }
        }
        return make_time_ranges(internals, std::move(seekable));
    });
    element_accessor(
        in, element, "currentTime",
        [](Realm::Internals& internals, dom::Element& e) -> Native {
            MediaStateObject& state = live_state_of(internals, e);
            update_media(internals, state);
            return js::Value::number(state.position);
        },
        [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
            std::optional<double> const time = internals.interpreter.to_number(value);
            if (!time)
                return std::nullopt;
            if (!std::isfinite(*time))
                return internals.interpreter.throw_type_error("Failed to set the 'currentTime' property on 'HTMLMediaElement': the value is non-finite.");
            seek(internals, live_state_of(internals, e), *time);
            return js::Value::undefined();
        });

    struct Rate {
        char const* name;
        double MediaStateObject::* member;
        char const* event;
    };
    static constexpr Rate rates[] = { { "playbackRate", &MediaStateObject::playback_rate, "ratechange" },
        { "defaultPlaybackRate", &MediaStateObject::default_playback_rate, "ratechange" }, { "volume", &MediaStateObject::volume, "volumechange" } };
    for (Rate const& rate : rates) {
        auto const member = rate.member;
        std::string const event = rate.event;
        bool const is_volume = event == "volumechange";
        std::string const name = rate.name;
        element_accessor(
            in, element, rate.name,
            [member, is_volume](Realm::Internals& internals, dom::Element& e) -> Native {
                MediaStateObject const& state = live_state_of(internals, e);
                return js::Value::number(!is_volume && is_live(state) ? 1 : state.*member);
            },
            [member, event, is_volume, name](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
                std::optional<double> const number = internals.interpreter.to_number(value);
                if (!number)
                    return std::nullopt;
                trace(name + " = " + std::to_string(*number) + on(e) + called_from(internals));
                if (!std::isfinite(*number))
                    return internals.interpreter.throw_type_error("The provided double value is non-finite.");
                if (is_volume && (*number < 0 || *number > 1))
                    return internals.throw_dom_exception("IndexSizeError", "The volume must be between 0 and 1.");
                MediaStateObject& state = live_state_of(internals, e);
                if (!is_volume && is_live(state))
                    return js::Value::undefined();
                update_media(internals, state); // the position so far moved at the old rate
                if (state.*member != *number) {
                    state.*member = *number;
                    if (is_volume && state.device)
                        state.device->set_volume(state.muted ? 0.0 : state.volume);
                    // The speakers play at one rate only: at any other the
                    // position goes by the clock, and the sound begins
                    // again from where that has brought it when the rate
                    // is back.
                    if (member == &MediaStateObject::playback_rate)
                        restart_device(state);
                    queue_element_event(internals, state, event);
                }
                update_media(internals, state);
                return js::Value::undefined();
            });
    }
    element_accessor(
        in, element, "muted", [](Realm::Internals& internals, dom::Element& e) -> Native { return js::Value::boolean(live_state_of(internals, e).muted); },
        [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
            MediaStateObject& state = live_state_of(internals, e);
            bool const muted = js::Interpreter::to_boolean(value);
            trace(std::string("muted = ") + (muted ? "true" : "false") + on(e) + called_from(internals));
            if (muted != state.muted) {
                state.muted = muted;
                if (state.device)
                    state.device->set_volume(muted ? 0.0 : state.volume);
                queue_element_event(internals, state, "volumechange");
            }
            return js::Value::undefined();
        });

    element_accessor(
        in, element, "defaultMuted", [](Realm::Internals&, dom::Element& e) -> Native { return js::Value::boolean(e.find_attribute("muted") != nullptr); },
        [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
            if (js::Interpreter::to_boolean(value))
                set_attribute(internals, e, "muted", "");
            else
                remove_attribute(internals, e, "muted");
            return js::Value::undefined();
        });
    element_accessor(
        in, element, "preservesPitch", [](Realm::Internals& internals, dom::Element& e) -> Native { return js::Value::boolean(live_state_of(internals, e).preserves_pitch); },
        [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
            live_state_of(internals, e).preserves_pitch = js::Interpreter::to_boolean(value);
            return js::Value::undefined();
        });
    auto const track_list = [](Realm::Internals& internals, dom::Element& e, js::Value MediaStateObject::* slot, char const* interface) -> Native {
        MediaStateObject& state = live_state_of(internals, e);
        if ((state.*slot).is_undefined()) {
            js::Heap::NoCollect const no_collect(internals.interpreter.heap());
            state.*slot = js::Value::object(internals.interpreter.heap().allocate<EventTargetObject>(internals.prototype(interface)));
        }
        return state.*slot;
    };
    element_getter(in, element, "textTracks", [track_list](Realm::Internals& internals, dom::Element& e) -> Native {
        return track_list(internals, e, &MediaStateObject::text_tracks, "TextTrackList");
    });
    element_getter(in, element, "audioTracks", [track_list](Realm::Internals& internals, dom::Element& e) -> Native {
        return track_list(internals, e, &MediaStateObject::audio_tracks, "AudioTrackList");
    });
    element_getter(in, element, "videoTracks", [track_list](Realm::Internals& internals, dom::Element& e) -> Native {
        return track_list(internals, e, &MediaStateObject::video_tracks, "VideoTrackList");
    });

    // What a player reads of the pictures: the frames decoded and the ones
    // shown too late, through getVideoPlaybackQuality() and the older
    // webkit counters alike; and a callback for the next picture shown.
    auto const picture_counts = [](Realm::Internals& internals, dom::Element& e) {
        MediaStateObject& state = live_state_of(internals, e);
        return state.video ? state.video->counts() : media::VideoPipeline::Counts {};
    };
    element_getter(in, video_element, "webkitDecodedFrameCount", [picture_counts](Realm::Internals& internals, dom::Element& e) -> Native {
        return js::Value::number(static_cast<double>(picture_counts(internals, e).decoded));
    });
    element_getter(in, video_element, "webkitDroppedFrameCount", [picture_counts](Realm::Internals& internals, dom::Element& e) -> Native {
        return js::Value::number(static_cast<double>(picture_counts(internals, e).skipped));
    });
    element_method(in, video_element, "getVideoPlaybackQuality", 0, [picture_counts](Realm::Internals& internals, dom::Element& e, Args) -> Native {
        media::VideoPipeline::Counts const counts = picture_counts(internals, e);
        js::Heap::NoCollect const no_collect(internals.interpreter.heap());
        js::Object* quality = internals.interpreter.heap().allocate<PlainPlatformObject>(internals.prototype("VideoPlaybackQuality"), internals.realm_record);
        quality->put(internals.interpreter.key("creationTime"), js::Value::number(internals.now()), js::Enumerable);
        quality->put(internals.interpreter.key("totalVideoFrames"), js::Value::number(static_cast<double>(counts.decoded)), js::Enumerable);
        quality->put(internals.interpreter.key("droppedVideoFrames"), js::Value::number(static_cast<double>(counts.skipped)), js::Enumerable);
        quality->put(internals.interpreter.key("corruptedVideoFrames"), js::Value::number(0), js::Enumerable);
        return js::Value::object(quality);
    });
    element_method(in, video_element, "requestVideoFrameCallback", 1, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        js::Value const callback = js::argument(args, 0);
        if (!js::Interpreter::is_callable(callback))
            return internals.interpreter.throw_type_error("Failed to execute 'requestVideoFrameCallback' on 'HTMLVideoElement': parameter 1 is not of type 'Function'.");
        MediaStateObject& state = live_state_of(internals, e);
        std::uint32_t const id = state.next_frame_callback++;
        state.frame_callbacks.emplace_back(id, callback);
        return js::Value::number(id);
    });
    element_method(in, video_element, "cancelVideoFrameCallback", 1, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        std::optional<double> const id = internals.interpreter.to_number(js::argument(args, 0));
        if (!id)
            return std::nullopt;
        MediaStateObject& state = live_state_of(internals, e);
        std::erase_if(state.frame_callbacks, [&id](std::pair<std::uint32_t, js::Value> const& entry) { return static_cast<double>(entry.first) == *id; });
        return js::Value::undefined();
    });

    element_method(in, element, "load", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
        run_load(internals, state_of(internals, e));
        return js::Value::undefined();
    });
    element_method(in, element, "pause", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
        trace("pause()" + on(e) + called_from(internals));
        internal_pause(internals, live_state_of(internals, e));
        return js::Value::undefined();
    });
    element_promise_method(in, element, "play", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
        js::Interpreter& interp = internals.interpreter;
        trace("play()" + on(e) + called_from(internals));
        MediaStateObject& state = live_state_of(internals, e);
        // Only a source that failed refuses at once (HTML §4.8.11.8 play(),
        // step 2). A source not yet chosen — the selection runs a task after
        // src was set — leaves the promise pending: playback begins, and the
        // promise settles, when the data comes, or the load fails.
        if (!state.error.is_null())
            return rejected_promise(interp, dom_exception_value(internals, "NotSupportedError", "The element has no supported sources."));
        std::optional<js::PromiseCapability> const capability
            = js::new_promise_capability(interp, js::Value::object(interp.intrinsics().promise_constructor));
        if (!capability)
            return std::nullopt;
        js::Interpreter::Roots const roots(interp);
        interp.root(capability->promise);
        state.play_promises.emplace_back(capability->resolve, capability->reject);
        internal_play(internals, state);
        return capability->promise;
    });
    element_method(in, element, "canPlayType", 1, [](Realm::Internals& internals, dom::Element&, Args args) -> Native {
        std::optional<std::string> const type = internals.to_utf8(js::argument(args, 0));
        if (!type)
            return std::nullopt;
        int const support = type_support(*type);
        trace("canPlayType " + *type + " -> " + std::to_string(support));
        return internals.string(support == 2 ? "probably" : support == 1 ? "maybe" : "");
    });
    // Encrypted Media (EME §7): the MediaKeys the element decrypts with.
    element_getter(in, element, "mediaKeys", [](Realm::Internals& internals, dom::Element& e) -> Native { return live_state_of(internals, e).media_keys; });
    element_promise_method(in, element, "setMediaKeys", 1, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        js::Interpreter& interp = internals.interpreter;
        MediaStateObject& state = live_state_of(internals, e);
        js::Value const given = js::argument(args, 0);
        if (!given.is_null() && !media_keys_store(given))
            return as_promise(interp, interp.throw_type_error("Failed to execute 'setMediaKeys' on 'HTMLMediaElement': parameter 1 is not of type 'MediaKeys'."));
        // §7.2.1 steps 1 to 3.
        if (given.is_object() && state.media_keys.is_object() && given.as_object() == state.media_keys.as_object())
            return resolved_promise(interp, js::Value::undefined());
        if (state.attaching_media_keys)
            return rejected_promise(interp, dom_exception_value(internals, "InvalidStateError", "The element's MediaKeys are being set already."));
        state.attaching_media_keys = true;
        std::optional<js::PromiseCapability> const capability
            = js::new_promise_capability(interp, js::Value::object(interp.intrinsics().promise_constructor));
        if (!capability)
            return std::nullopt;
        js::Interpreter::Roots const roots(interp);
        interp.root(capability->promise);
        auto held_state = std::make_shared<js::Persistent>(interp.heap(), js::Value::object(&state));
        auto held_keys = std::make_shared<js::Persistent>(interp.heap(), given);
        auto resolve = std::make_shared<js::Persistent>(interp.heap(), capability->resolve);
        auto reject = std::make_shared<js::Persistent>(interp.heap(), capability->reject);
        // Step 5, in parallel and then in a task.
        internals.post_task([&internals, held_state, held_keys, resolve, reject] {
            Realm::Internals::Entry const entry(internals);
            js::Interpreter& inner = internals.interpreter;
            js::Interpreter::Roots const task_roots(inner);
            auto& target = *static_cast<MediaStateObject*>(held_state->value().as_object());
            js::Value const keys = held_keys->value();
            target.attaching_media_keys = false;
            // A MediaKeys is one element's at a time (step 5.1).
            if (keys.is_object() && !claim_media_keys(keys, &target)) {
                js::Value const reason = inner.root(dom_exception_value(internals, "QuotaExceededError", "The MediaKeys object is already in use by another media element."));
                js::Value const arguments[] = { reason };
                internals.call_reporting(reject->value(), js::Value::undefined(), arguments, "setMediaKeys()");
                return;
            }
            // Step 5.2: the element stops decrypting with the old ones;
            // what is decoded already stays decoded.
            if (target.media_keys.is_object())
                release_media_keys(target.media_keys, &target);
            target.media_keys = keys;
            target.keys = media_keys_store(keys);
            trace(keys.is_object() ? "setMediaKeys: a MediaKeys is set" : "setMediaKeys: none");
            // Step 5.3: "Attempt to Resume Playback If Necessary".
            media_keys_changed(internals, &target);
            js::Value const arguments[] = { js::Value::undefined() };
            internals.call_reporting(resolve->value(), js::Value::undefined(), arguments, "setMediaKeys()");
        });
        return capability->promise;
    });
    for (auto const& [name, value] : { std::pair { "NETWORK_EMPTY", 0 }, std::pair { "NETWORK_IDLE", 1 }, std::pair { "NETWORK_LOADING", 2 },
             std::pair { "NETWORK_NO_SOURCE", 3 }, std::pair { "HAVE_NOTHING", 0 }, std::pair { "HAVE_METADATA", 1 },
             std::pair { "HAVE_CURRENT_DATA", 2 }, std::pair { "HAVE_FUTURE_DATA", 3 }, std::pair { "HAVE_ENOUGH_DATA", 4 } })
        element.put(interpreter.key(name), js::Value::number(value), js::Enumerable);

    js::Object& video = *in.prototype("HTMLVideoElement");
    element_getter(in, video, "videoWidth", [](Realm::Internals& internals, dom::Element& e) -> Native {
        MediaStateObject const& state = live_state_of(internals, e);
        return js::Value::number(state.ready_state >= HaveMetadata ? state.video_width : 0);
    });
    element_getter(in, video, "videoHeight", [](Realm::Internals& internals, dom::Element& e) -> Native {
        MediaStateObject const& state = live_state_of(internals, e);
        return js::Value::number(state.ready_state >= HaveMetadata ? state.video_height : 0);
    });
    // Picture-in-Picture: no window of this engine floats a video yet, so
    // document.pictureInPictureEnabled is false and a request is refused
    // as the standard refuses one then (NotSupportedError).
    reflect_boolean(in, video, "disablePictureInPicture", "disablepictureinpicture");
    element_promise_method(in, video, "requestPictureInPicture", 0, [](Realm::Internals& internals, dom::Element&, Args) -> Native {
        return rejected_promise(internals.interpreter, dom_exception_value(internals, "NotSupportedError", "Picture-in-Picture is not available."));
    });
}

// --- Text track cues (HTML §4.8.11.11.4, WebVTT §6) ----------------------------------------------

// A cue as a script makes and keeps one: its times, its text and where
// WebVTT says to put it. A player's own caption code builds these whether
// or not a track ever shows them.
class CueObject final : public EventTargetObject {
public:
    explicit CueObject(js::Object* prototype)
        : EventTargetObject(prototype)
    {
    }
    std::string id;
    double start = 0;
    double end = 0;
    bool pause_on_exit = false;
    std::string text;
    js::Value region = js::Value::null();
    std::string vertical;
    bool snap_to_lines = true;
    std::optional<double> line; // none: "auto"
    std::string line_align = "start";
    std::optional<double> position; // none: "auto"
    std::string position_align = "auto";
    double size = 100;
    std::string align = "center";
    void trace(js::Tracer& tracer) override
    {
        EventTargetObject::trace(tracer);
        tracer.visit(region);
    }
};

class CueRegionObject final : public js::Object {
public:
    explicit CueRegionObject(js::Object* prototype)
        : Object(prototype, Class::Host)
    {
    }
    std::string id;
    double width = 100;
    double lines = 3;
    double region_anchor_x = 0;
    double region_anchor_y = 100;
    double viewport_anchor_x = 0;
    double viewport_anchor_y = 100;
    std::string scroll;
};

// A WebVTT timestamp (§4.2.1, "collect a WebVTT timestamp"): hours are
// optional, minutes and seconds two digits each under sixty, three digits
// of milliseconds. Its time in milliseconds, or nothing.
std::optional<std::uint64_t> parse_cue_timestamp(std::string_view text)
{
    std::size_t at = 0;
    auto const digits = [&](std::size_t& count) -> std::uint64_t {
        std::uint64_t value = 0;
        count = 0;
        while (at < text.size() && text[at] >= '0' && text[at] <= '9') {
            value = value * 10 + static_cast<std::uint64_t>(text[at] - '0');
            ++at;
            ++count;
        }
        return value;
    };
    std::size_t count = 0;
    std::uint64_t first = digits(count);
    bool const hours_given = count != 2 || first > 59;
    if (count == 0 || at >= text.size() || text[at] != ':')
        return std::nullopt;
    ++at;
    std::uint64_t second = digits(count);
    if (count != 2)
        return std::nullopt;
    std::uint64_t hours = 0;
    std::uint64_t minutes = first;
    std::uint64_t seconds = second;
    if (hours_given || (at < text.size() && text[at] == ':')) {
        if (at >= text.size() || text[at] != ':')
            return std::nullopt;
        ++at;
        std::uint64_t const third = digits(count);
        if (count != 2)
            return std::nullopt;
        hours = first;
        minutes = second;
        seconds = third;
    }
    if (at >= text.size() || text[at] != '.')
        return std::nullopt;
    ++at;
    std::uint64_t const milliseconds = digits(count);
    if (count != 3 || at != text.size() || minutes > 59 || seconds > 59)
        return std::nullopt;
    return ((hours * 60 + minutes) * 60 + seconds) * 1000 + milliseconds;
}

// WebVTT §6.4, the cue text parsed (§6.3) and made into nodes: text, the
// spans (c, i, b, u, ruby, rt, v, lang) with their classes and their
// annotation, and each timestamp as a processing instruction.
dom::Node* cue_text_fragment(dom::Document& document, std::string_view text)
{
    dom::Node* const fragment = document.create<dom::DocumentFragment>();
    std::vector<std::pair<dom::Node*, std::string>> open { { fragment, "" } };
    std::string pending;
    auto const flush = [&] {
        if (pending.empty())
            return;
        dom::Text* const node = document.create<dom::Text>();
        node->data = std::move(pending);
        pending.clear();
        open.back().first->append_child(*node);
    };
    std::size_t at = 0;
    while (at < text.size()) {
        char const c = text[at];
        if (c == '&') {
            static constexpr std::pair<std::string_view, std::string_view> references[] = { { "&amp;", "&" }, { "&lt;", "<" },
                { "&gt;", ">" }, { "&lrm;", "\xE2\x80\x8E" }, { "&rlm;", "\xE2\x80\x8F" }, { "&nbsp;", "\xC2\xA0" } };
            bool matched = false;
            for (auto const& [name, value] : references) {
                if (text.substr(at).starts_with(name)) {
                    pending += value;
                    at += name.size();
                    matched = true;
                    break;
                }
            }
            if (!matched) {
                pending += c;
                ++at;
            }
            continue;
        }
        if (c != '<') {
            pending += c;
            ++at;
            continue;
        }
        std::size_t const close = text.find('>', at);
        std::string_view const tag = text.substr(at + 1, (close == std::string_view::npos ? text.size() : close) - at - 1);
        at = close == std::string_view::npos ? text.size() : close + 1;
        if (tag.empty())
            continue;
        if (tag.front() == '/') {
            std::string_view const name = tag.substr(1);
            if (open.size() > 1 && open.back().second == name) {
                flush();
                open.pop_back();
            } else if (name == "ruby" && open.size() > 2 && open.back().second == "rt" && open[open.size() - 2].second == "ruby") {
                flush();
                open.pop_back();
                open.pop_back();
            }
            continue;
        }
        if (tag.front() >= '0' && tag.front() <= '9') {
            if (std::optional<std::uint64_t> const time = parse_cue_timestamp(tag)) {
                flush();
                dom::ProcessingInstruction* const instruction = document.create<dom::ProcessingInstruction>();
                instruction->target = "timestamp";
                char written[32];
                std::snprintf(written, sizeof written, "%02llu:%02llu:%02llu.%03llu", static_cast<unsigned long long>(*time / 3600000),
                    static_cast<unsigned long long>(*time / 60000 % 60), static_cast<unsigned long long>(*time / 1000 % 60),
                    static_cast<unsigned long long>(*time % 1000));
                instruction->data = written;
                open.back().first->append_child(*instruction);
            }
            continue;
        }
        // A start tag: its name, then .classes, then an annotation.
        std::size_t const name_end = std::min(tag.find_first_of(". \t\n\f"), tag.size());
        std::string_view const name = tag.substr(0, name_end);
        std::size_t const classes_end = std::min(tag.find_first_of(" \t\n\f", name_end), tag.size());
        std::string classes;
        for (std::size_t from = name_end; from < classes_end;) {
            std::size_t const next = std::min(tag.find('.', from + 1), classes_end);
            if (next > from + 1)
                classes += (classes.empty() ? "" : " ") + std::string(tag.substr(from + 1, next - from - 1));
            from = next;
        }
        std::string annotation(tag.substr(classes_end));
        while (!annotation.empty() && (annotation.front() == ' ' || annotation.front() == '\t' || annotation.front() == '\n' || annotation.front() == '\f'))
            annotation.erase(0, 1);
        while (!annotation.empty() && (annotation.back() == ' ' || annotation.back() == '\t' || annotation.back() == '\n' || annotation.back() == '\f'))
            annotation.pop_back();
        std::string_view local;
        if (name == "c" || name == "v" || name == "lang")
            local = "span";
        else if (name == "i" || name == "b" || name == "u" || name == "ruby")
            local = name;
        else if (name == "rt" && open.back().second == "ruby")
            local = name;
        else
            continue;
        flush();
        dom::Element* const element = document.create<dom::Element>(std::string(dom::ns::html), std::string(local));
        if (!classes.empty())
            element->attributes().push_back({ "class", classes, "", "" });
        if (name == "v")
            element->attributes().push_back({ "title", annotation, "", "" });
        else if (name == "lang")
            element->attributes().push_back({ "lang", annotation, "", "" });
        open.back().first->append_child(*element);
        open.push_back({ element, std::string(name) });
    }
    flush();
    return fragment;
}

void install_text_track_cues(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    using Callback = js::NativeFunction::Callback;

    // TextTrackCue: what every kind of cue has. Only its kinds are made.
    js::Object* const cue = define_interface(in, "TextTrackCue", in.prototype("EventTarget"));
    define_getter(in, *cue, "track", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        if (!this_as<CueObject>(interp, this_value))
            return std::nullopt;
        return js::Value::null();
    });
    auto const text_attribute = [&in](js::Object& proto, std::string_view name, std::string CueObject::* field) {
        define_getter(
            in, proto, name,
            Callback([field](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                std::optional<CueObject*> const found = this_as<CueObject>(interp, this_value);
                if (!found)
                    return std::nullopt;
                return internals_of(interp).string((*found)->*field);
            }),
            Callback([field](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                std::optional<CueObject*> const found = this_as<CueObject>(interp, this_value);
                if (!found)
                    return std::nullopt;
                std::optional<std::string> value = internals_of(interp).to_utf8(js::argument(args, 0));
                if (!value)
                    return std::nullopt;
                (*found)->*field = std::move(*value);
                return js::Value::undefined();
            }),
            MemberKind::Plain);
    };
    // A time: startTime refuses what is not finite, endTime does not
    // (HTML: `unrestricted double`, for a cue with no end).
    auto const time_attribute = [&in](js::Object& proto, std::string_view name, double CueObject::* field, bool restricted) {
        define_getter(
            in, proto, name,
            Callback([field](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                std::optional<CueObject*> const found = this_as<CueObject>(interp, this_value);
                if (!found)
                    return std::nullopt;
                return js::Value::number((*found)->*field);
            }),
            Callback([field, restricted](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                std::optional<CueObject*> const found = this_as<CueObject>(interp, this_value);
                if (!found)
                    return std::nullopt;
                std::optional<double> const value = interp.to_number(js::argument(args, 0));
                if (!value)
                    return std::nullopt;
                if (restricted && !std::isfinite(*value))
                    return interp.throw_type_error("The provided double value is non-finite.");
                (*found)->*field = *value;
                return js::Value::undefined();
            }),
            MemberKind::Plain);
    };
    text_attribute(*cue, "id", &CueObject::id);
    time_attribute(*cue, "startTime", &CueObject::start, true);
    time_attribute(*cue, "endTime", &CueObject::end, false);
    auto const flag_attribute = [&in](js::Object& proto, std::string_view name, bool CueObject::* field) {
        define_getter(
            in, proto, name,
            Callback([field](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                std::optional<CueObject*> const found = this_as<CueObject>(interp, this_value);
                if (!found)
                    return std::nullopt;
                return js::Value::boolean((*found)->*field);
            }),
            Callback([field](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                std::optional<CueObject*> const found = this_as<CueObject>(interp, this_value);
                if (!found)
                    return std::nullopt;
                (*found)->*field = js::Interpreter::to_boolean(js::argument(args, 0));
                return js::Value::undefined();
            }),
            MemberKind::Plain);
    };
    flag_attribute(*cue, "pauseOnExit", &CueObject::pause_on_exit);
    static constexpr std::string_view cue_events[] = { "enter", "exit" };
    define_event_handlers(in, *cue, cue_events);

    // VTTCue(startTime, endTime, text).
    js::Object* const vtt = define_interface(
        in, "VTTCue", cue,
        [](js::Interpreter& interp, Args args, js::Object*) -> Native {
            Realm::Internals& internals = internals_of(interp);
            if (args.size() < 3)
                return interp.throw_type_error("Failed to construct 'VTTCue': 3 arguments required, but only " + std::to_string(args.size()) + " present.");
            std::optional<double> const start = interp.to_number(args[0]);
            if (!start)
                return std::nullopt;
            if (!std::isfinite(*start))
                return interp.throw_type_error("Failed to construct 'VTTCue': The provided double value is non-finite.");
            std::optional<double> const end = interp.to_number(args[1]);
            if (!end)
                return std::nullopt;
            std::optional<std::string> text = internals.to_utf8(args[2]);
            if (!text)
                return std::nullopt;
            auto* const made = interp.heap().allocate<CueObject>(internals.prototype("VTTCue"));
            made->start = *start;
            made->end = *end;
            made->text = std::move(*text);
            return js::Value::object(made);
        },
        3);
    text_attribute(*vtt, "text", &CueObject::text);
    flag_attribute(*vtt, "snapToLines", &CueObject::snap_to_lines);
    // An enumeration: a value that is not one of its words is not set
    // (WebIDL §3.10.9), and nothing is thrown.
    auto const word_attribute = [&in](js::Object& proto, std::string_view name, std::string CueObject::* field,
                                    std::vector<std::string_view> words) {
        define_getter(
            in, proto, name,
            Callback([field](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                std::optional<CueObject*> const found = this_as<CueObject>(interp, this_value);
                if (!found)
                    return std::nullopt;
                return internals_of(interp).string((*found)->*field);
            }),
            Callback([field, words = std::move(words)](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                std::optional<CueObject*> const found = this_as<CueObject>(interp, this_value);
                if (!found)
                    return std::nullopt;
                std::optional<std::string> const value = internals_of(interp).to_utf8(js::argument(args, 0));
                if (!value)
                    return std::nullopt;
                if (std::find(words.begin(), words.end(), std::string_view(*value)) != words.end())
                    (*found)->*field = *value;
                return js::Value::undefined();
            }),
            MemberKind::Plain);
    };
    word_attribute(*vtt, "vertical", &CueObject::vertical, { "", "rl", "lr" });
    word_attribute(*vtt, "lineAlign", &CueObject::line_align, { "start", "center", "end" });
    word_attribute(*vtt, "positionAlign", &CueObject::position_align, { "line-left", "center", "line-right", "auto" });
    word_attribute(*vtt, "align", &CueObject::align, { "start", "center", "end", "left", "right" });
    // line and position: a number or "auto"; position is a percentage.
    auto const setting_attribute = [&in](js::Object& proto, std::string_view name, std::optional<double> CueObject::* field, bool percentage) {
        define_getter(
            in, proto, name,
            Callback([field](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                std::optional<CueObject*> const found = this_as<CueObject>(interp, this_value);
                if (!found)
                    return std::nullopt;
                if (std::optional<double> const& held = (*found)->*field)
                    return js::Value::number(*held);
                return internals_of(interp).string("auto");
            }),
            Callback([field, percentage](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                std::optional<CueObject*> const found = this_as<CueObject>(interp, this_value);
                if (!found)
                    return std::nullopt;
                Realm::Internals& internals = internals_of(interp);
                js::Value const given = js::argument(args, 0);
                if (given.is_string()) {
                    std::optional<std::string> const word = internals.to_utf8(given);
                    if (word && *word == "auto") {
                        ((*found)->*field).reset();
                        return js::Value::undefined();
                    }
                }
                std::optional<double> const value = interp.to_number(given);
                if (!value)
                    return std::nullopt;
                if (!std::isfinite(*value))
                    return interp.throw_type_error("The provided value is neither a finite number nor 'auto'.");
                if (percentage && (*value < 0 || *value > 100))
                    return internals.throw_dom_exception("IndexSizeError", "The value provided is outside the range [0, 100].");
                (*found)->*field = *value;
                return js::Value::undefined();
            }),
            MemberKind::Plain);
    };
    setting_attribute(*vtt, "line", &CueObject::line, false);
    setting_attribute(*vtt, "position", &CueObject::position, true);
    define_getter(
        in, *vtt, "size",
        Callback([](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<CueObject*> const found = this_as<CueObject>(interp, this_value);
            if (!found)
                return std::nullopt;
            return js::Value::number((*found)->size);
        }),
        Callback([](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<CueObject*> const found = this_as<CueObject>(interp, this_value);
            if (!found)
                return std::nullopt;
            std::optional<double> const value = interp.to_number(js::argument(args, 0));
            if (!value)
                return std::nullopt;
            if (!std::isfinite(*value))
                return interp.throw_type_error("The provided double value is non-finite.");
            if (*value < 0 || *value > 100)
                return internals_of(interp).throw_dom_exception("IndexSizeError", "The value provided is outside the range [0, 100].");
            (*found)->size = *value;
            return js::Value::undefined();
        }),
        MemberKind::Plain);
    define_getter(
        in, *vtt, "region",
        Callback([](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<CueObject*> const found = this_as<CueObject>(interp, this_value);
            if (!found)
                return std::nullopt;
            return (*found)->region;
        }),
        Callback([](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<CueObject*> const found = this_as<CueObject>(interp, this_value);
            if (!found)
                return std::nullopt;
            js::Value const given = js::argument(args, 0);
            if (given.is_null() || given.is_undefined())
                (*found)->region = js::Value::null();
            else if (given.is_object() && dynamic_cast<CueRegionObject*>(given.as_object()) != nullptr)
                (*found)->region = given;
            else
                return interp.throw_type_error("Failed to set the 'region' property on 'VTTCue': the value is not a VTTRegion.");
            return js::Value::undefined();
        }),
        MemberKind::Plain);
    define_operation(interpreter, *vtt, "getCueAsHTML", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<CueObject*> const found = this_as<CueObject>(interp, this_value);
        if (!found)
            return std::nullopt;
        Realm::Internals& internals = internals_of(interp);
        return js::Value::object(internals.wrap(*cue_text_fragment(*internals.document, (*found)->text)));
    });

    // VTTRegion(): where a group of cues scrolls.
    js::Object* const region = define_interface(
        in, "VTTRegion", nullptr,
        [](js::Interpreter& interp, Args, js::Object*) -> Native {
            return js::Value::object(interp.heap().allocate<CueRegionObject>(internals_of(interp).prototype("VTTRegion")));
        },
        0);
    auto const region_number = [&in, region](std::string_view name, double CueRegionObject::* field, bool percentage) {
        define_getter(
            in, *region, name,
            Callback([field](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                std::optional<CueRegionObject*> const found = this_as<CueRegionObject>(interp, this_value);
                if (!found)
                    return std::nullopt;
                return js::Value::number((*found)->*field);
            }),
            Callback([field, percentage](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                std::optional<CueRegionObject*> const found = this_as<CueRegionObject>(interp, this_value);
                if (!found)
                    return std::nullopt;
                std::optional<double> const value = interp.to_number(js::argument(args, 0));
                if (!value)
                    return std::nullopt;
                if (percentage) {
                    if (!std::isfinite(*value))
                        return interp.throw_type_error("The provided double value is non-finite.");
                    if (*value < 0 || *value > 100)
                        return internals_of(interp).throw_dom_exception("IndexSizeError", "The value provided is outside the range [0, 100].");
                    (*found)->*field = *value;
                } else {
                    // unsigned long: what is not finite is 0, the rest wraps.
                    (*found)->*field = std::isfinite(*value) ? std::fmod(std::trunc(*value), 4294967296.0) : 0;
                    if ((*found)->*field < 0)
                        (*found)->*field += 4294967296.0;
                }
                return js::Value::undefined();
            }),
            MemberKind::Plain);
    };
    region_number("width", &CueRegionObject::width, true);
    region_number("lines", &CueRegionObject::lines, false);
    region_number("regionAnchorX", &CueRegionObject::region_anchor_x, true);
    region_number("regionAnchorY", &CueRegionObject::region_anchor_y, true);
    region_number("viewportAnchorX", &CueRegionObject::viewport_anchor_x, true);
    region_number("viewportAnchorY", &CueRegionObject::viewport_anchor_y, true);
    auto const region_text = [&in, region](std::string_view name, std::string CueRegionObject::* field, bool scroll_word) {
        define_getter(
            in, *region, name,
            Callback([field](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                std::optional<CueRegionObject*> const found = this_as<CueRegionObject>(interp, this_value);
                if (!found)
                    return std::nullopt;
                return internals_of(interp).string((*found)->*field);
            }),
            Callback([field, scroll_word](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                std::optional<CueRegionObject*> const found = this_as<CueRegionObject>(interp, this_value);
                if (!found)
                    return std::nullopt;
                std::optional<std::string> value = internals_of(interp).to_utf8(js::argument(args, 0));
                if (!value)
                    return std::nullopt;
                if (!scroll_word || value->empty() || *value == "up")
                    (*found)->*field = std::move(*value);
                return js::Value::undefined();
            }),
            MemberKind::Plain);
    };
    region_text("id", &CueRegionObject::id, false);
    region_text("scroll", &CueRegionObject::scroll, true);
}

}

int media_type_support(std::string_view type)
{
    return type_support(type);
}

std::optional<MediaStatus> media_status(Realm::Internals& in, dom::Element const& element)
{
    if (!is_media_element(element) || &element.root() != in.document)
        return std::nullopt;
    auto& e = const_cast<dom::Element&>(element);
    MediaStateObject& state = live_state_of(in, e);
    update_media(in, state);
    MediaStatus status;
    status.paused = state.paused;
    status.ended = state.ended_fired;
    status.seeking = state.seeking;
    status.waiting = !state.paused && state.ready_state <= HaveCurrentData;
    status.muted = state.muted;
    status.failed = !state.error.is_null();
    status.has_video = element.is_html("video") && state.video_width > 0;
    js::Value const shown = fullscreen_element(in);
    status.fullscreen = shown.is_object() && shown.as_object() == static_cast<js::Object*>(state.wrapper);
    status.position = state.position;
    status.duration = state.duration;
    status.volume = state.volume;
    status.rate = state.playback_rate;
    for (TimeRange const& range : element_buffered(state))
        status.buffered.emplace_back(range.start, range.end);
    return status;
}

void media_action(Realm::Internals& in, dom::Element const& element, MediaAction action, double value)
{
    if (!is_media_element(element) || &element.root() != in.document)
        return;
    auto& e = const_cast<dom::Element&>(element);
    MediaStateObject& state = live_state_of(in, e);
    trace("controls: action " + std::to_string(static_cast<int>(action)) + " " + std::to_string(value) + on(e));
    switch (action) {
    case MediaAction::TogglePlay:
        update_media(in, state);
        if (state.paused || state.ended_fired)
            internal_play(in, state);
        else
            internal_pause(in, state);
        break;
    case MediaAction::SeekTo:
    case MediaAction::SeekBy: {
        update_media(in, state);
        double target = action == MediaAction::SeekTo ? value : state.position + value;
        if (!std::isfinite(target))
            return;
        if (!std::isnan(state.duration) && std::isfinite(state.duration))
            target = std::min(target, state.duration);
        seek(in, state, std::max(0.0, target));
        break;
    }
    case MediaAction::ToggleMute:
        state.muted = !state.muted;
        if (state.device)
            state.device->set_volume(state.muted ? 0.0 : state.volume);
        queue_element_event(in, state, "volumechange");
        break;
    case MediaAction::SetVolume: {
        double const volume = std::clamp(std::isfinite(value) ? value : 1.0, 0.0, 1.0);
        if (volume == state.volume && !state.muted)
            return;
        state.volume = volume;
        state.muted = false;
        if (state.device)
            state.device->set_volume(state.volume);
        queue_element_event(in, state, "volumechange");
        break;
    }
    case MediaAction::SetRate:
        if (!std::isfinite(value) || value <= 0 || value == state.playback_rate || is_live(state))
            return;
        update_media(in, state);
        state.playback_rate = value;
        restart_device(state);
        queue_element_event(in, state, "ratechange");
        update_media(in, state);
        break;
    case MediaAction::ToggleFullscreen: {
        js::Value const shown = fullscreen_element(in);
        if (shown.is_object() && shown.as_object() == static_cast<js::Object*>(state.wrapper)) {
            exit_fullscreen(in, std::nullopt);
        } else if (Native const promise = request_fullscreen(in, e); promise && promise->is_object()) {
            // The controls do not wait on it; a refusal is not the page's to hear.
            if (auto* made = dynamic_cast<js::PromiseObject*>(promise->as_object()))
                made->set_handled();
        }
        break;
    }
    }
}

void media_stream_changed(js::Object* element_state)
{
    auto* const state = dynamic_cast<MediaStateObject*>(element_state);
    if (state == nullptr || state->wrapper->detached())
        return;
    Realm::Internals& in = state->wrapper->realm().internals();
    auto held = std::make_shared<js::Persistent>(in.interpreter.heap(), js::Value::object(state));
    in.post_task([&in, held] {
        Realm::Internals::Entry const entry(in);
        auto& changed = *static_cast<MediaStateObject*>(held->value().as_object());
        if (changed.stream && !changed.wrapper->detached())
            update_stream(in, changed, true);
    });
}

void media_keys_changed(Realm::Internals& in, js::Object* element_state)
{
    auto* const state = dynamic_cast<MediaStateObject*>(element_state);
    if (state == nullptr || state->wrapper->detached())
        return;
    // The frames held back are looked at again: update_media lets
    // playback go on past those that can be decrypted now.
    update_media(in, *state);
}

void install_media(Realm::Internals& in)
{
    install_media_element(in);
    install_eme(in);
    install_text_track_cues(in);
    if (playback_enabled()) {
        install_source_buffer(in);
        install_media_source(in);
    }
}

bool is_media_tag(dom::Element const& element)
{
    return is_media_element(element) || element.is_html("source");
}

void media_inserted(Realm::Internals& in, dom::Element& element)
{
    // Only a document that is shown loads media: one a script parsed or
    // made has no browsing context.
    if (&element.document() != in.document)
        return;
    if (is_media_element(element)) {
        if (element.find_attribute("src") != nullptr || has_source_child(element))
            live_state_of(in, element);
        return;
    }
    // A <source> put into a media element without a src (HTML §4.8.9, the
    // insertion steps): the element chooses, or goes on choosing.
    dom::Node* const parent = element.parent();
    if (!element.is_html("source") || parent == nullptr || !parent->is_element() || !is_media_element(static_cast<dom::Element&>(*parent)))
        return;
    auto& media = static_cast<dom::Element&>(*parent);
    if (media.find_attribute("src") != nullptr)
        return;
    MediaStateObject& state = state_of(in, media);
    if (!state.load_considered || state.network_state == NetworkEmpty)
        run_load(in, state);
    else if (state.awaiting_source)
        schedule_next_source(in, state);
}

void media_removed(Realm::Internals& in, dom::Element& element)
{
    // Out of its document, and still out once the script is done, it is
    // paused (HTML §4.8.11.8, the removing steps); moved, it plays on.
    if (element.wrapper == nullptr || &element.document() != in.document || !is_media_element(element))
        return;
    MediaStateObject& state = state_of(in, element);
    if (state.leaving)
        return;
    state.leaving = true;
    auto held = std::make_shared<js::Persistent>(in.interpreter.heap(), js::Value::object(&state));
    in.post_task([&in, held] {
        Realm::Internals::Entry const entry(in);
        auto& left = *static_cast<MediaStateObject*>(held->value().as_object());
        left.leaving = false;
        if (!left.wrapper->detached() && !left.wrapper->node().is_connected())
            internal_pause(in, left);
    });
}

void media_preload_changed(Realm::Internals& in, dom::Element& element)
{
    if (!is_media_element(element))
        return;
    MediaStateObject& state = state_of(in, element);
    if (preload_of(state) != "none" || !holds_back(state))
        resume_load(in, state);
}

void settle_media_choices(Realm::Internals& in)
{
    while (!in.media_choices.empty()) {
        std::vector<std::function<void()>> const open = std::exchange(in.media_choices, {});
        for (std::function<void()> const& choose : open)
            choose();
    }
}

void media_src_changed(Realm::Internals& in, dom::Element& element)
{
    // Set or changed, the element loads again; removed, it does not (HTML
    // §4.8.11.2).
    if (is_media_element(element) && element.find_attribute("src") != nullptr)
        run_load(in, state_of(in, element));
}

bool register_media_source_url(Realm::Internals& in, js::Value const& value, std::string const& url)
{
    if (!value.is_object() || dynamic_cast<MediaSourceObject*>(value.as_object()) == nullptr)
        return false;
    in.media_source_urls[url] = value.as_object();
    return true;
}

// What a canvas draws of a video (HTML §4.12.5.1.15): the frame at its
// playback position once it has one, nothing before.
std::shared_ptr<Bitmap const> media_current_picture(Realm::Internals& in, dom::Element& element)
{
    if (!element.is_html("video"))
        return nullptr;
    MediaStateObject& state = live_state_of(in, element);
    if (state.ready_state < HaveCurrentData || !state.picture)
        return nullptr;
    // A picture the host shows is brought into the element's own bitmap
    // only now that something reads it.
    if (state.picture_stale && state.video) {
        std::shared_ptr<media::ShownPicture const> const shown = state.video->shown();
        if (shown && shown->width == state.picture->width() && shown->height == state.picture->height()) {
            state.picture->writable_pixels() = shown->rgba().pixels();
            state.picture_stale = false;
        }
    }
    return state.picture;
}

// The elements that show pictures, as they are now; an element out of the
// document leaves the list (and is listed again when it plays in it).
std::vector<VideoFrame> media_video_frames(Realm::Internals& in)
{
    std::vector<VideoFrame> frames;
    std::erase_if(in.presenting_media, [&frames](js::Object* object) {
        auto& state = *static_cast<MediaStateObject*>(object);
        if (state.wrapper->detached() || (!state.video && !state.stream)) {
            state.presenting = false;
            return true;
        }
        dom::Node& node = state.wrapper->node();
        if (state.picture && node.is_element()) {
            frames.push_back({ &static_cast<dom::Element&>(node), state.picture, state.picture_shape, state.picture_frames,
                state.clock ? state.video : nullptr });
        }
        return false;
    });
    return frames;
}

std::size_t media_settle_video(Realm::Internals& in, double timeout_ms)
{
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::duration<double, std::milli>(timeout_ms);
    std::size_t settled = 0;
    for (js::Object* const object : std::vector<js::Object*>(in.presenting_media)) {
        auto& state = *static_cast<MediaStateObject*>(object);
        if (!state.video || state.wrapper->detached())
            continue;
        for (;;) {
            // Asked before the picture is taken, so that the one made last
            // is taken on the way out.
            auto const position_ns = static_cast<std::int64_t>(picture_position(state) * static_cast<double>(nanoseconds));
            bool const done = state.video_started && state.video->caught_up(position_ns);
            present_video(in, state);
            if (done) {
                settled++;
                break;
            }
            // Nothing buffered to begin from, or out of time.
            if (!state.video_started || std::chrono::steady_clock::now() >= deadline)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    return settled;
}

void trace_presenting_media(Realm::Internals const& in, js::Tracer& tracer)
{
    for (js::Object* const state : in.presenting_media)
        tracer.visit(state);
}

}
