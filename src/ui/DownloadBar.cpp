#include "ui/DownloadBar.h"

#include <algorithm>
#include <cmath>

namespace sashfold::ui {

namespace {

constexpr float seconds_a_step = static_cast<float>(DownloadBar::step_ms / 1000);
constexpr float pi = 3.14159265f;

float smooth(float from, float to, float at)
{
    float const t = std::clamp((at - from) / (to - from), 0.0f, 1.0f);
    return t * t * (3 - 2 * t);
}

Color mixed(Color a, Color b, float t)
{
    t = std::clamp(t, 0.0f, 1.0f);
    auto const one = [t](std::uint8_t from, std::uint8_t to) {
        return static_cast<std::uint8_t>(std::lround(static_cast<float>(from) + (static_cast<float>(to) - static_cast<float>(from)) * t));
    };
    return Color::rgba(one(a.r, b.r), one(a.g, b.g), one(a.b, b.b), one(a.a, b.a));
}

Color faded(Color color, float alpha)
{
    color.a = static_cast<std::uint8_t>(std::lround(static_cast<float>(color.a) * std::clamp(alpha, 0.0f, 1.0f)));
    return color;
}

Color grayed(Color color, float kept)
{
    auto const gray = static_cast<std::uint8_t>((color.r * 54 + color.g * 183 + color.b * 19) / 256);
    return mixed(Color::rgba(gray, gray, gray, color.a), color, kept);
}

// How far a point is outside a box with round ends; less than 0 inside.
float outside(float x, float y, float left, float top, float right, float bottom, float radius)
{
    float const dx = std::max({ left + radius - x, x - (right - radius), 0.0f });
    float const dy = std::max({ top + radius - y, y - (bottom - radius), 0.0f });
    if (dx > 0 || dy > 0)
        return std::hypot(dx, dy) - radius;
    return -std::min({ x - left, right - x, y - top, bottom - y });
}

float bell(float away, float width)
{
    return std::exp(-(away * away) / (width * width));
}

}

std::optional<DownloadBarStyle> download_bar_style_named(std::string_view name)
{
    for (DownloadBarStyle const style : { DownloadBarStyle::Plain, DownloadBarStyle::Ooze, DownloadBarStyle::Snow }) {
        if (name_of(style) == name)
            return style;
    }
    return std::nullopt;
}

std::string_view name_of(DownloadBarStyle style)
{
    switch (style) {
    case DownloadBarStyle::Ooze: return "ooze";
    case DownloadBarStyle::Snow: return "snow";
    case DownloadBarStyle::Plain: break;
    }
    return "plain";
}

DownloadBarColors colors_of(DownloadBarStyle style, Color accent)
{
    switch (style) {
    case DownloadBarStyle::Ooze:
        return { Color::rgb(0x05, 0x4a, 0x1c), Color::rgb(0x16, 0x8f, 0x36), Color::rgb(0x6d, 0xf2, 0x5c), Color::rgb(0xe2, 0xff, 0xc8) };
    case DownloadBarStyle::Snow:
        return { Color::rgb(0x1f, 0x6d, 0x9c), Color::rgb(0x4a, 0xa6, 0xd0), Color::rgb(0xa8, 0xe4, 0xfa), Color::rgb(0xff, 0xff, 0xff) };
    case DownloadBarStyle::Plain:
        break;
    }
    Color const white = Color::rgb(255, 255, 255);
    return { mixed(accent, Color::rgb(0, 0, 0), 0.25f), accent, mixed(accent, white, 0.35f), mixed(accent, white, 0.8f) };
}

void DownloadBar::set_style(DownloadBarStyle style)
{
    if (style == m_style)
        return;
    m_style = style;
    m_particles.clear();
}

void DownloadBar::reset()
{
    DownloadBarStyle const style = m_style;
    float const length = m_length;
    *this = DownloadBar();
    m_style = style;
    m_length = length;
}

float DownloadBar::random()
{
    m_seed ^= m_seed << 13;
    m_seed ^= m_seed >> 17;
    m_seed ^= m_seed << 5;
    return static_cast<float>(m_seed >> 8) / static_cast<float>(1u << 24);
}

void DownloadBar::add(Particle particle)
{
    if (m_particles.size() < most_particles)
        m_particles.push_back(particle);
}

float DownloadBar::drawn_fill() const
{
    return m_state.fraction < 0 && m_done < 0 ? 1.0f : m_fill;
}

bool DownloadBar::moving(bool still) const
{
    bool const arriving = std::abs(m_fill - std::max(0.0f, m_state.fraction)) > 0.0005f;
    if (still)
        return arriving;
    switch (m_state.mood) {
    case Mood::Moving:
    case Mood::Stalled:
        return true;
    case Mood::Finished:
        return arriving || m_done < 0 || static_cast<double>(m_done) * 1000 < finish_ms;
    case Mood::Paused:
    case Mood::Failed:
        break;
    }
    return arriving || m_color > 0 || m_pace > 0 || !m_particles.empty();
}

bool DownloadBar::advance(double now_ms, State const& state, bool still)
{
    bool const changed = !(state == m_state);
    m_state = state;
    if (still) {
        bool const moved = moving(true);
        m_fill = std::max(0.0f, state.fraction);
        m_color = state.mood == Mood::Paused || state.mood == Mood::Failed ? 0.0f : 1.0f;
        m_particles.clear();
        m_at = now_ms;
        return changed || moved;
    }
    if (m_at < 0 || now_ms < m_at)
        m_at = now_ms;
    // (Left alone for long, as in a window that was hidden, it does not
    // make up for every step it missed.)
    m_at = std::max(m_at, now_ms - 10000);
    bool stepped = false;
    while (m_at + step_ms <= now_ms) {
        m_at += step_ms;
        if (moving(false)) {
            step(state);
            stepped = true;
        }
    }
    return changed || stepped;
}

void DownloadBar::step(State const& state)
{
    bool const resting = state.mood == Mood::Paused || state.mood == Mood::Failed;
    float const wanted_pace = resting ? 0.0f : state.mood == Mood::Stalled ? 0.25f : 1.0f;
    m_pace += std::clamp(wanted_pace - m_pace, -0.04f, 0.08f);
    m_color += std::clamp((resting ? 0.0f : 1.0f) - m_color, -0.06f, 0.12f);
    m_flow += static_cast<double>(seconds_a_step * m_pace);

    // The fill goes to where the download is, a part of the way a step.
    float const wanted = state.mood == Mood::Finished ? 1.0f : std::max(0.0f, state.fraction);
    float const away = wanted - m_fill;
    m_fill = std::abs(away) < 0.001f ? wanted : m_fill + away * 0.16f;

    bool const finishing = state.mood == Mood::Finished && m_fill > 0.985f;
    if (finishing && m_done < 0) {
        m_done = 0;
        int const burst = m_style == DownloadBarStyle::Plain ? 0 : 26;
        for (int i = 0; i < burst; ++i) {
            bool const snow = m_style == DownloadBarStyle::Snow;
            Particle one;
            one.kind = snow ? (i % 3 ? Kind::Flake : Kind::Glint) : Kind::Drop;
            one.x = m_length * (1 - 0.45f * random() * random());
            one.y = 0.05f;
            one.dx = (random() - 0.4f) * 46;
            one.dy = -(snow ? 0.5f + 0.9f * random() : 1.6f + 1.9f * random());
            one.size = snow ? 1.4f + 1.6f * random() : 0.8f + 1.2f * random();
            one.life = 0.9f + 0.7f * random();
            one.turn = random() * pi;
            add(one);
        }
    } else if (m_done >= 0) {
        m_done += seconds_a_step;
    }

    for (Particle& one : m_particles) {
        one.age += seconds_a_step;
        one.x += one.dx * seconds_a_step;
        one.y += one.dy * seconds_a_step;
        switch (one.kind) {
        case Kind::Bubble:
            one.x += std::sin(one.age * 5 + one.turn) * 0.12f;
            break;
        case Kind::Drop:
            one.dy += 6.5f * seconds_a_step; // it falls back
            break;
        case Kind::Flake:
            one.x += std::sin(one.age * 2 + one.turn) * 0.15f;
            one.turn += 0.9f * seconds_a_step;
            break;
        case Kind::Glint:
            break;
        }
    }
    // A bubble that comes up through the surface bursts into a drop.
    std::size_t const before = m_particles.size();
    for (std::size_t i = 0; i < before; ++i) {
        Particle& one = m_particles[i];
        if (one.kind != Kind::Bubble || one.y > 0.14f)
            continue;
        one.age = one.life;
        if (random() < 0.45f) {
            Particle drop;
            drop.kind = Kind::Drop;
            drop.x = one.x;
            drop.y = 0;
            drop.dx = (random() - 0.5f) * 14;
            drop.dy = -(1.0f + 1.0f * random());
            drop.size = 0.6f + 0.6f * random();
            drop.life = 0.6f;
            add(drop);
        }
    }
    std::erase_if(m_particles, [](Particle const& one) { return one.age >= one.life || (one.kind == Kind::Drop && one.y > 0.3f && one.dy > 0); });

    // What the fill makes as it goes: more the longer it is.
    if (state.mood != Mood::Moving || m_style == DownloadBarStyle::Plain)
        return;
    float const filled = drawn_fill() * m_length;
    m_owed += seconds_a_step * (1.5f + filled * (m_style == DownloadBarStyle::Ooze ? 0.045f : 0.055f));
    for (; m_owed >= 1; m_owed -= 1) {
        if (filled < 6)
            continue;
        Particle one;
        one.x = 3 + random() * (filled - 6);
        one.turn = random() * 2 * pi;
        if (m_style == DownloadBarStyle::Ooze) {
            one.kind = Kind::Bubble;
            one.y = 0.92f;
            one.dy = -(0.22f + 0.35f * random());
            one.dx = 2 + 5 * random();
            one.size = 0.9f + 1.7f * random() * random();
            one.life = 6;
        } else if (random() < 0.55f) {
            one.kind = Kind::Glint;
            one.y = 0.2f + 0.6f * random();
            one.size = 1.2f + 1.6f * random();
            one.life = 0.8f + 0.8f * random();
        } else {
            one.kind = Kind::Flake;
            one.y = -0.45f - 0.25f * random(); // it drifts down into the ice
            one.dy = 0.26f + 0.2f * random();
            one.dx = 3 + 4 * random();
            one.size = 1.9f + 1.5f * random();
            one.life = 3.2f;
        }
        add(one);
    }
}

void DownloadBar::paint(Bitmap& frame, Rect const& room, Rect const& tube, float scale, DownloadBarColors const& colors, Color glass, Color glass_edge) const
{
    if (tube.width < 8 || tube.height < 4)
        return;
    auto const left = static_cast<float>(tube.x);
    auto const top = static_cast<float>(tube.y);
    auto const right = static_cast<float>(tube.right());
    auto const bottom = static_cast<float>(tube.bottom());
    float const wall = std::max(1.0f, std::round(1.5f * scale));
    float const height = bottom - top;
    float const radius = height / 2;
    float const in_left = left + wall;
    float const in_top = top + wall;
    float const in_bottom = bottom - wall;
    float const in_height = in_bottom - in_top;
    float const in_length = right - left - 2 * wall;
    m_length = in_length / scale;

    bool const unknown = m_state.fraction < 0 && m_done < 0;
    float const fill_end = in_left + drawn_fill() * in_length;
    auto const flow = static_cast<float>(m_flow);
    float const flash = m_done < 0 ? 0.0f : std::max(0.0f, 1 - m_done / 0.7f);
    Color const deep = grayed(colors.deep, m_color);
    Color const middle = grayed(colors.middle, m_color);
    Color const bright = grayed(colors.bright, m_color);
    Color const glint = grayed(colors.glint, m_color);

    // The fill's color at a place in it: `u` along it in CSS px, `v` down it
    // from 0 to 1.
    auto const fill_color = [&](float u, float v) {
        float lit = 0;
        float shine = 0.35f * bell(v - 0.2f, 0.12f); // the glass's own
        Color base = mixed(middle, deep, smooth(0.15f, 1.0f, v));
        switch (m_style) {
        case DownloadBarStyle::Ooze: {
            float const first = 0.5f + 0.25f * std::sin(u * 0.060f - flow * 2.3f) + 0.13f * std::sin(u * 0.023f + flow * 1.1f);
            float const second = 0.55f + 0.27f * std::sin(u * 0.041f + flow * 1.7f + 2) + 0.10f * std::sin(u * 0.083f - flow * 2.9f);
            float const swell = 0.55f + 0.45f * std::sin(u * 0.031f - flow * 1.3f);
            lit = 0.85f * swell * bell(v - first, 0.15f) + 0.5f * (1.1f - swell) * bell(v - second, 0.24f);
            break;
        }
        case DownloadBarStyle::Snow:
            lit = 0.22f + 0.20f * std::sin(u * 0.045f - flow * 0.8f) * std::sin(u * 0.019f + v * 2 + flow * 0.5f) + 0.25f * (1 - v);
            break;
        case DownloadBarStyle::Plain: {
            float const sheen = std::fmod(flow * 70, 320.0f) - 60;
            lit = 0.2f * (1 - v) + 0.5f * bell(u - sheen + v * 8, 26);
            break;
        }
        }
        if (unknown) {
            // No end to go to: a crest goes up and down the whole tube.
            float const crest = (0.5f - 0.5f * std::cos(flow * 1.5f)) * in_length / scale;
            float const near = bell(u - crest, 34);
            base = mixed(deep, base, 0.35f + 0.65f * near);
            lit *= 0.25f + 0.75f * near;
            shine *= 0.5f + 0.5f * near;
        }
        Color const color = mixed(mixed(base, bright, lit + 0.55f * flash), glint, shine);
        return color;
    };

    bool const light_around = glass.r * 299 + glass.g * 587 + glass.b * 114 > 128000;
    Rect const reach = Rect { 0, 0, frame.width(), frame.height() };
    int const spill = static_cast<int>(std::ceil(3 * scale)); // the light it throws around it
    for (int y = std::max({ tube.y - spill, room.y, reach.y }); y < std::min({ tube.bottom() + spill, room.bottom(), reach.bottom() }); ++y) {
        for (int x = std::max({ tube.x - spill, room.x, reach.x }); x < std::min({ tube.right() + spill, room.right(), reach.right() }); ++x) {
            float const px = static_cast<float>(x) + 0.5f;
            float const py = static_cast<float>(y) + 0.5f;
            float const from_tube = outside(px, py, left, top, right, bottom, radius);
            float const shell = std::clamp(0.5f - from_tube, 0.0f, 1.0f);
            float const v = (py - in_top) / in_height;
            // The head of a liquid bulges and sways; of ice, it is round.
            float const sway = m_style == DownloadBarStyle::Ooze ? std::sin(v * 4 + flow * 4) * 1.1f * scale : 0.0f;
            if (shell < 1 && m_color > 0 && m_fill > 0.01f) {
                float const lights = std::clamp(1 - std::max(0.0f, from_tube) / static_cast<float>(spill), 0.0f, 1.0f);
                float const along = 1 - smooth(fill_end - 10 * scale, fill_end, px);
                if (along > 0)
                    frame.blend_pixel(x, y, faded(middle, (1 - shell) * lights * lights * along * (0.22f + 0.4f * flash) * m_color));
            }
            if (shell <= 0)
                continue;
            float const inside = std::clamp(0.5f - outside(px, py, in_left, in_top, right - wall, in_bottom, in_height / 2), 0.0f, 1.0f);
            frame.blend_pixel(x, y, faded(glass_edge, shell));
            if (inside <= 0)
                continue;
            frame.blend_pixel(x, y, faded(mixed(glass, Color::rgba(0, 0, 0, glass.a), 0.25f * (1 - smooth(0, 0.5f, v))), inside));
            if (fill_end - in_left < 1)
                continue;
            float const head = std::max(fill_end, in_left + in_height * 0.6f) + sway * std::min(1.0f, (right - wall - fill_end) / (4 * scale));
            float const wet = std::clamp(0.5f - outside(px, py, in_left - in_height, in_top, head, in_bottom, in_height / 2), 0.0f, 1.0f);
            if (wet <= 0)
                continue;
            Color color = fill_color((px - in_left) / scale, v);
            // The head catches the light.
            color = mixed(color, bright, unknown ? 0.0f : 0.45f * bell((head - px) / scale - 1.5f, 1.8f));
            frame.blend_pixel(x, y, faded(color, wet * inside));
        }
    }

    for (Particle const& one : m_particles) {
        float const cx = in_left + one.x * scale;
        float const cy = in_top + one.y * in_height;
        float const size = one.size * scale;
        bool const in_fill = one.kind != Kind::Drop && m_done < 0;
        if (in_fill && cx > fill_end - size)
            continue;
        // (White on a light window is nothing: out of the tube it takes the
        // fill's own color.)
        bool const out_of_it = cy < top || cx > right;
        Color const ink_color = one.kind == Kind::Drop ? bright : out_of_it && light_around ? middle : glint;
        float const left_to_it = one.life - one.age;
        float const shown = std::min({ 1.0f, one.age / 0.15f, left_to_it / 0.35f });
        float const reach_of_it = one.kind == Kind::Glint ? size * 2.6f : size + 1;
        for (int y = static_cast<int>(std::floor(cy - reach_of_it)); y <= static_cast<int>(std::ceil(cy + reach_of_it)); ++y) {
            for (int x = static_cast<int>(std::floor(cx - reach_of_it)); x <= static_cast<int>(std::ceil(cx + reach_of_it)); ++x) {
                if (x < std::max(room.x, reach.x) || y < std::max(room.y, reach.y) || x >= std::min(room.right(), reach.right()) || y >= std::min(room.bottom(), reach.bottom()))
                    continue;
                float const dx = static_cast<float>(x) + 0.5f - cx;
                float const dy = static_cast<float>(y) + 0.5f - cy;
                float const away = std::hypot(dx, dy);
                float ink = 0;
                switch (one.kind) {
                case Kind::Bubble:
                    // A ring, lighter inside, lit at its upper left.
                    ink = 0.75f * std::clamp(1 - std::abs(away - size) / (0.55f * scale), 0.0f, 1.0f) + (away < size ? 0.16f : 0.0f)
                        + 0.5f * bell(std::hypot(dx + size * 0.4f, dy + size * 0.4f), 0.5f * scale);
                    break;
                case Kind::Drop:
                    ink = std::clamp(size + 0.5f - away, 0.0f, 1.0f);
                    break;
                case Kind::Flake: {
                    // Six arms that thin out.
                    float const angle = std::atan2(dy, dx) + one.turn;
                    float const arm = std::abs(std::fmod(angle + 4 * pi, pi / 3) - pi / 6);
                    float const off = away * std::sin(pi / 6 - arm);
                    ink = std::clamp(size + 0.3f - away, 0.0f, 1.0f) * std::clamp(1.1f - off / (0.45f * scale), 0.0f, 1.0f);
                    break;
                }
                case Kind::Glint:
                    // A point of light with a cross of rays.
                    ink = bell(away, 0.7f * size) + 0.5f * (bell(dx, 0.3f * scale) * bell(dy, size) + bell(dy, 0.3f * scale) * bell(dx, size));
                    break;
                }
                if (ink > 0.01f)
                    frame.blend_pixel(x, y, faded(ink_color, ink * shown * std::max(0.3f, m_color)));
            }
        }
    }
}

}
