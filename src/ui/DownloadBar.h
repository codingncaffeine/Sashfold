#pragma once

// The bar a download fills as it arrives: a glass tube drawn live at the
// true percentage, with something in it that moves. What is in it is a
// style; what it does follows how the download is going.
//
// It keeps a clock of its own in steps of one length and draws from numbers
// of its own, so the same times and the same states give the same picture.

#include "core/Bitmap.h"

#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace sashfold::ui {

enum class DownloadBarStyle {
    Plain, // the theme's accent, with a slow sheen
    Ooze, // a green liquid that swirls and bubbles
    Snow, // ice with flakes and glints in it
};

std::optional<DownloadBarStyle> download_bar_style_named(std::string_view name);
std::string_view name_of(DownloadBarStyle style);

// The colors a style is drawn in, from the depths of the fill to its glints.
struct DownloadBarColors {
    Color deep;
    Color middle;
    Color bright;
    Color glint;

    friend bool operator==(DownloadBarColors const&, DownloadBarColors const&) = default;
};
DownloadBarColors colors_of(DownloadBarStyle style, Color accent);

class DownloadBar {
public:
    enum class Mood {
        Moving,
        Stalled, // nothing has arrived for a while
        Paused,
        Finished,
        Failed,
    };
    struct State {
        float fraction = 0; // 0 to 1, or less than 0 while the size is not known
        Mood mood = Mood::Moving;

        friend bool operator==(State const&, State const&) = default;
    };

    static constexpr double step_ms = 1000.0 / 30;
    // How long the finish is worth watching.
    static constexpr double finish_ms = 1600;
    static constexpr std::size_t most_particles = 64;

    void set_style(DownloadBarStyle style);
    DownloadBarStyle style() const { return m_style; }

    // Empty again, for a download that begins.
    void reset();
    // Brought to a moment of the caller's clock. A bar that is `still` moves
    // nothing but its fill. True when it looks different than it did.
    bool advance(double now_ms, State const& state, bool still);
    // Whether another step would change it.
    bool moving(bool still) const;

    // The tube in `tube`, in the frame's pixels; what flies out of it stays
    // within `room`.
    void paint(Bitmap& frame, Rect const& room, Rect const& tube, float scale, DownloadBarColors const& colors, Color glass, Color glass_edge) const;

private:
    enum class Kind { Bubble, Drop, Flake, Glint };
    struct Particle {
        Kind kind = Kind::Bubble;
        float x = 0; // in CSS px from the tube's left, along a tube of any length
        float y = 0; // 0 at the tube's top, 1 at its foot
        float dx = 0; // a second
        float dy = 0;
        float size = 1; // its radius, in CSS px
        float age = 0; // in seconds
        float life = 1;
        float turn = 0;
    };

    float random(); // from 0 up to 1
    void step(State const& state);
    void add(Particle particle);
    float drawn_fill() const;

    DownloadBarStyle m_style = DownloadBarStyle::Ooze;
    State m_state;
    std::vector<Particle> m_particles;
    double m_at = -1; // the moment the last step stands for
    double m_flow = 0; // the liquid's own time, which slows with the download
    float m_pace = 1;
    float m_fill = 0; // what is drawn, which follows the fraction
    float m_color = 1; // 0 once it is paused or failed
    float m_done = -1; // seconds since it finished
    float m_owed = 0;
    std::uint32_t m_seed = 0x2545f491;
    mutable float m_length = 200; // the tube's, as last painted, in CSS px
};

}
