#include "layout/MediaControls.h"

#include "text/FontManager.h"

#include <algorithm>
#include <cstdio>

namespace sashfold::layout {

MediaControlsGeometry media_controls_geometry(float x, float y, float width, float height, bool video, float scale,
    MediaControlsView const& view, text::FontStack const* fonts)
{
    using Box = MediaControlsGeometry::Box;
    MediaControlsGeometry g;
    float const s = scale > 0 ? scale : 1.0f;
    g.text_size = 13 * s;
    g.icon = 16 * s;
    std::string const time = media_time_text(view.position, view.duration);
    // As wide as it is in the faces it is written in (drawn glyph by glyph
    // at their advances); else digits near half an em, as in sans faces.
    float time_width = static_cast<float>(time.size()) * 0.58f * g.text_size;
    if (fonts) {
        time_width = 0;
        for (char c : time) {
            text::FontStack::Glyph const glyph = fonts->glyph_for(static_cast<char32_t>(static_cast<unsigned char>(c)));
            time_width += glyph.face->advance(glyph.glyph, g.text_size);
        }
    }
    if (!video) {
        g.bar = Box { x, y, width, height };
        float const middle = y + height / 2;
        float const button = 32 * s;
        float const pad = 8 * s;
        if (width < button + 2 * pad)
            return g;
        g.play = Box { x + pad, middle - button / 2, button, button };
        if (width >= 2 * button + 3 * pad)
            g.mute = Box { x + width - pad - button, middle - button / 2, button, button };
        float left = g.play.x + g.play.width + 4 * s;
        float const right = (g.mute.empty() ? x + width - pad : g.mute.x) - 10 * s;
        if (right - left >= time_width + 40 * s) {
            g.time = Box { left, middle - g.text_size, time_width, 2 * g.text_size };
            left += time_width + 10 * s;
        }
        if (right - left >= 24 * s) {
            g.timeline = Box { left, middle - 2 * s, right - left, 4 * s };
            g.timeline_hit = Box { left - 4 * s, middle - 10 * s, right - left + 8 * s, 20 * s };
        }
        return g;
    }
    // A video's bar: 48 CSS px at its foot (all of it, in a box shorter
    // than that), the timeline along its top and the buttons under it.
    float const bar_height = std::min(height, 56 * s);
    g.bar = Box { x, y + height - bar_height, width, bar_height };
    float const button = 36 * s;
    float const row = y + height - 22 * s;
    float const pad = 6 * s;
    if (width < button + 2 * pad)
        return g;
    g.play = Box { x + pad, row - button / 2, button, button };
    if (width >= 2 * button + 3 * pad)
        g.fullscreen = Box { x + width - pad - button, row - button / 2, button, button };
    float left = g.play.x + button;
    float const right = g.fullscreen.empty() ? x + width - pad : g.fullscreen.x;
    if (right - left >= button) {
        g.mute = Box { left, row - button / 2, button, button };
        left += button;
    }
    // The volume slider opens beside the sound button while either is
    // pointed at, as Chrome's does.
    bool const volume_open = view.hover == MediaControlsPart::Mute || view.hover == MediaControlsPart::Volume;
    if (volume_open && !g.mute.empty() && right - left >= 64 * s) {
        g.volume = Box { left + 4 * s, row - 2 * s, 52 * s, 4 * s };
        g.volume_hit = Box { left, row - 12 * s, 60 * s, 24 * s };
        left += 64 * s;
    }
    if (right - left >= time_width + 8 * s)
        g.time = Box { left + 6 * s, row - g.text_size, time_width, 2 * g.text_size };
    float const track_left = x + 12 * s;
    float const track_right = x + width - 12 * s;
    if (track_right - track_left >= 24 * s && height >= 60 * s) {
        float const line = y + height - 48 * s;
        g.timeline = Box { track_left, line - 2 * s, track_right - track_left, 4 * s };
        g.timeline_hit = Box { track_left - 6 * s, line - 8 * s, track_right - track_left + 12 * s, 16 * s };
    }
    return g;
}

MediaControlsHit media_controls_hit(MediaControlsGeometry const& g, bool video, MediaControlsView const& view, float px, float py)
{
    MediaControlsHit hit;
    auto along = [](MediaControlsGeometry::Box const& track, float at) {
        return track.width > 0 ? std::clamp(static_cast<double>((at - track.x) / track.width), 0.0, 1.0) : 0.0;
    };
    bool const bar_live = !video || view.bar_shown;
    if (bar_live) {
        if (g.timeline_hit.contains(px, py)) {
            hit.part = MediaControlsPart::Timeline;
            hit.along = along(g.timeline, px);
            return hit;
        }
        if (g.volume_hit.contains(px, py)) {
            hit.part = MediaControlsPart::Volume;
            hit.along = along(g.volume, px);
            return hit;
        }
        for (auto const& [box, part] : { std::pair { g.play, MediaControlsPart::Play }, std::pair { g.mute, MediaControlsPart::Mute },
                 std::pair { g.fullscreen, MediaControlsPart::Fullscreen } }) {
            if (box.contains(px, py)) {
                hit.part = part;
                return hit;
            }
        }
        if (!video && g.bar.contains(px, py)) {
            hit.part = MediaControlsPart::None;
            return hit;
        }
    }
    if (video && !(bar_live && g.bar.contains(px, py)))
        hit.part = MediaControlsPart::Body;
    return hit;
}

std::string media_time_text(double position, double duration)
{
    auto format = [](double seconds, bool hours) {
        if (!std::isfinite(seconds) || seconds < 0)
            seconds = 0;
        long const whole = static_cast<long>(seconds);
        char out[32];
        if (hours)
            std::snprintf(out, sizeof out, "%ld:%02ld:%02ld", whole / 3600, (whole / 60) % 60, whole % 60);
        else
            std::snprintf(out, sizeof out, "%ld:%02ld", whole / 60, whole % 60);
        return std::string(out);
    };
    bool const known = std::isfinite(duration) && duration > 0;
    bool const hours = (known ? duration : position) >= 3600;
    if (!known)
        return format(position, hours);
    return format(position, hours) + " / " + format(duration, hours);
}

}
