#pragma once

// The bar a download fills as it arrives: a glass tube drawn live at the
// true percentage, with something in it that moves. What is in it is a look
// (ui/DownloadBarLook.h); what it does follows how the download is going.
//
// It keeps a clock of its own in steps of one length and draws from numbers
// of its own, so the same times and the same states give the same picture.

#include "core/Bitmap.h"
#include "ui/DownloadBarLook.h"

#include <cstdint>
#include <vector>

namespace sashfold::ui {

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
        float haste = 0.5f; // how fast it comes, 0 to 1 (haste_of)

        friend bool operator==(State const&, State const&) = default;
    };

    static constexpr double step_ms = 1000.0 / 30;
    // How long the finish is worth watching.
    static constexpr double finish_ms = 1600;
    static constexpr std::size_t most_particles = 96;
    // A speed in bytes a second as a bar shows it: 10 KB is 0, 1 MB half, and
    // 100 MB 1, in a few steps so that it is not another one every moment.
    static float haste_of(double bytes_per_second);

    void set_look(DownloadBarLook const& look);
    DownloadBarLook const& look() const { return m_look; }

    // Empty again, for a download that begins.
    void reset();
    // Brought to a moment of the caller's clock. A bar that is `still` moves
    // nothing but its fill. True when it looks different than it did.
    bool advance(double now_ms, State const& state, bool still);
    // Whether another step would change it.
    bool moving(bool still) const;

    // The tube in `tube`, in the frame's pixels; what flies out of it stays
    // within `room`. A look that names no colors is drawn in the accent's. The
    // picture at the fill's end is drawn where `pictures_at_end` says so.
    void paint(Bitmap& frame, Rect const& room, Rect const& tube, float scale, Color accent, Color glass, Color glass_edge,
        DownloadBarPictures const* pictures = nullptr, bool pictures_at_end = false) const;

private:
    enum class Kind { Bubble, Drop, Flake, Glint, Ember, Spark, Star, Leaf, Petal, Bat, Paper };
    struct Particle {
        Kind kind = Kind::Bubble;
        float x = 0; // in CSS px from the tube's left, along a tube of any length
        float y = 0; // 0 at the tube's top, 1 at its foot
        float dx = 0; // a second
        float dy = 0;
        float size = 1; // its radius, in CSS px
        float age = 0; // in seconds; less than 0: still to come
        float life = 1;
        float turn = 0;
        int ink = 2; // which of the four colors, for a kind that comes in several
    };

    float random(); // from 0 up to 1
    void step(State const& state);
    void add(Particle particle);
    void throw_finish();
    void make_particle(float filled);
    DownloadBarColors inks(Color accent) const;
    float drawn_fill() const;

    DownloadBarLook m_look;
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
