#include "ui/DownloadBar.h"

#include <algorithm>
#include <cmath>

namespace sashfold::ui {

namespace {

using Fill = DownloadBarLook::Fill;
using Particles = DownloadBarLook::Particles;
using Finish = DownloadBarLook::Finish;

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
        // (Never less than 0, so that a half more and cut off is rounded; this
        // runs several times for every pixel.)
        return static_cast<std::uint8_t>(static_cast<float>(from) + (static_cast<float>(to) - static_cast<float>(from)) * t + 0.5f);
    };
    return Color::rgba(one(a.r, b.r), one(a.g, b.g), one(a.b, b.b), one(a.a, b.a));
}

Color faded(Color color, float alpha)
{
    color.a = static_cast<std::uint8_t>(static_cast<float>(color.a) * std::clamp(alpha, 0.0f, 1.0f) + 0.5f);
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
    if (std::abs(away) > 2.5f * width)
        return 0; // less than a color can show
    return std::exp(-(away * away) / (width * width));
}

// A number from 0 up to 1 that is always the same for a place.
float speck(int x, int y)
{
    auto h = static_cast<std::uint32_t>(x) * 0x8da6b343u ^ static_cast<std::uint32_t>(y) * 0xd8163841u;
    h = (h ^ (h >> 13)) * 0x5bd1e995u;
    h ^= h >> 15;
    return static_cast<float>(h >> 8) / static_cast<float>(1u << 24);
}

// Those numbers with what lies between them, as clouds are made.
float cloud(float x, float y)
{
    float const left = std::floor(x);
    float const top = std::floor(y);
    float const across = (x - left) * (x - left) * (3 - 2 * (x - left));
    float const down = (y - top) * (y - top) * (3 - 2 * (y - top));
    int const i = static_cast<int>(left);
    int const j = static_cast<int>(top);
    float const upper = speck(i, j) + (speck(i + 1, j) - speck(i, j)) * across;
    float const lower = speck(i, j + 1) + (speck(i + 1, j + 1) - speck(i, j + 1)) * across;
    return upper + (lower - upper) * down;
}

// What is left of a division, never less than 0.
float wrapped(float value, float by)
{
    return value - by * std::floor(value / by);
}

// From the deep color at 0 to the glint at 1.
Color ramp(DownloadBarColors const& c, float heat)
{
    heat = std::clamp(heat, 0.0f, 1.0f) * 3;
    return heat < 1 ? mixed(c.deep, c.middle, heat) : heat < 2 ? mixed(c.middle, c.bright, heat - 1) : mixed(c.bright, c.glint, heat - 2);
}

// Round and round the four colors.
Color around(DownloadBarColors const& c, float turn)
{
    Color const all[] = { c.deep, c.middle, c.bright, c.glint };
    float const at = wrapped(turn, 1) * 4;
    int const one = std::min(3, static_cast<int>(at));
    return mixed(all[one], all[(one + 1) % 4], smooth(0, 1, at - static_cast<float>(one)));
}

Color ink_of(DownloadBarColors const& c, int ink)
{
    return ink == 0 ? c.deep : ink == 1 ? c.middle : ink == 2 ? c.bright : c.glint;
}

// Where in the fill a point is, in CSS px from its left and from 0 to 1 down
// it; how far from its head; and the fill's own time.
struct Place {
    float u = 0;
    float v = 0;
    float to_head = 0;
    float flow = 0;
};

// The fill's color there. Its alpha is how much of the glass it covers.
Color fill_at(Fill fill, DownloadBarColors const& c, Place const& at, float& shine)
{
    auto const [u, v, to_head, flow] = at;
    Color const base = mixed(c.middle, c.deep, smooth(0.15f, 1.0f, v));
    Color const white = Color::rgb(255, 255, 255);
    auto const swirl = [&] {
        float const first = 0.5f + 0.25f * std::sin(u * 0.060f - flow * 2.3f) + 0.13f * std::sin(u * 0.023f + flow * 1.1f);
        float const second = 0.55f + 0.27f * std::sin(u * 0.041f + flow * 1.7f + 2) + 0.10f * std::sin(u * 0.083f - flow * 2.9f);
        float const swell = 0.55f + 0.45f * std::sin(u * 0.031f - flow * 1.3f);
        return 0.85f * swell * bell(v - first, 0.15f) + 0.5f * (1.1f - swell) * bell(v - second, 0.24f);
    };
    switch (fill) {
    case Fill::Plain:
        return mixed(base, c.bright, 0.2f * (1 - v) + 0.5f * bell(u - (wrapped(flow * 70, 320) - 60) + v * 8, 26));
    case Fill::Liquid:
        return mixed(base, c.bright, swirl());
    case Fill::Ice:
        return mixed(base, c.bright, 0.22f + 0.20f * std::sin(u * 0.045f - flow * 0.8f) * std::sin(u * 0.019f + v * 2 + flow * 0.5f) + 0.25f * (1 - v));
    case Fill::Flames: {
        float const lick = 0.62f * cloud(u * 0.10f, v * 1.5f + flow * 2.6f) + 0.38f * cloud(u * 0.23f + 40, v * 2.6f + flow * 4.4f);
        float const heat = v * 0.95f + lick * 1.15f - 0.55f;
        shine *= 0.3f;
        return faded(ramp(c, heat), 0.35f + 0.65f * smooth(0.0f, 0.3f, heat));
    }
    case Fill::Electric: {
        Color color = mixed(c.deep, c.middle, 0.35f * cloud(u * 0.05f - flow, v * 2));
        for (int arc = 0; arc < 2; ++arc) {
            auto const which = static_cast<float>(arc);
            float const y = 0.5f + 0.85f * (cloud(u * 0.07f + 31 * which, flow * 5 + 9 * which) - 0.5f)
                + 0.4f * (cloud(u * 0.35f + 17 * which, flow * 11) - 0.5f);
            float const alive = smooth(0.25f, 0.5f, cloud(flow * 3.1f + 50 * which, 3 + u * 0.01f));
            color = mixed(color, c.bright, 0.75f * alive * bell(v - y, 0.22f));
            color = mixed(color, c.glint, alive * bell(v - y, 0.075f));
        }
        return color;
    }
    case Fill::Nebula: {
        float const gas = 0.6f * cloud(u * 0.035f - flow * 0.35f, v * 1.3f + flow * 0.1f) + 0.4f * cloud(u * 0.09f + flow * 0.2f, v * 2.4f + 7);
        Color color = ramp(c, std::max(0.0f, gas * 1.5f - 0.42f) * 0.8f);
        // Stars that stay where they are and twinkle.
        int const column = static_cast<int>(std::floor(u / 7));
        int const row = static_cast<int>(v * 3);
        float const star = speck(column, row + 90);
        if (star > 0.72f) {
            float const du = u - (static_cast<float>(column) + 0.2f + 0.6f * speck(column, row + 7)) * 7;
            float const dv = (v - (static_cast<float>(row) + 0.5f) / 3) * 11;
            color = mixed(color, c.glint, bell(std::hypot(du, dv), 0.75f) * (0.55f + 0.45f * std::sin(flow * (2 + 4 * star) + star * 90)));
        }
        shine *= 0.6f;
        return color;
    }
    case Fill::Cord: {
        float const twist = wrapped(u * 0.16f + v * 1.1f, 1);
        Color color = mixed(c.deep, c.middle, 0.25f + 0.75f * bell(twist - 0.5f, 0.3f));
        color = mixed(color, c.deep, 0.5f * smooth(0.55f, 1, std::abs(v - 0.45f) * 2));
        // It glows towards where it burns.
        float const flicker = 0.85f + 0.15f * std::sin(flow * 23) * std::sin(flow * 37 + u);
        color = mixed(color, c.bright, 0.95f * bell(to_head, 20) * flicker);
        return mixed(color, c.glint, bell(to_head, 5.5f) * flicker);
    }
    case Fill::Blocks: {
        constexpr float wide = 8;
        auto const column = static_cast<int>(std::floor(u / wide));
        float const in_u = u - static_cast<float>(column) * wide;
        shine = 0;
        if (in_u < 1 || to_head + in_u < wide)
            return faded(c.deep, 0); // between two, or one that is not whole yet
        Color color = ink_of(c, ((column % 4) + 4) % 4);
        if (in_u < 2.2f || v < 0.16f)
            color = mixed(color, white, 0.45f);
        else if (in_u > wide - 1.3f || v > 0.84f)
            color = mixed(color, Color::rgb(0, 0, 0), 0.35f);
        // The newest lights up as it lands, and the others glimmer in turn.
        color = mixed(color, white, 0.16f + 0.16f * std::sin(flow * 5 - static_cast<float>(column) * 0.7f));
        return mixed(color, white, 0.6f * std::max(0.0f, 1 - (to_head + in_u - wide) / wide));
    }
    case Fill::Lava: {
        float const plates = cloud(u * 0.085f - flow * 0.22f, v * 1.9f + 3) * 0.7f + cloud(u * 0.19f - flow * 0.3f, v * 3.4f) * 0.3f;
        float const crack = bell(plates - 0.5f, 0.05f);
        float const glow = 0.75f + 0.25f * std::sin(flow * 1.9f + u * 0.05f);
        Color color = mixed(c.deep, c.middle, 0.9f * bell(plates - 0.5f, 0.16f) * glow);
        color = mixed(color, c.bright, crack * glow);
        shine *= 0.3f;
        return mixed(color, c.glint, 0.7f * crack * crack * glow);
    }
    case Fill::Waves: {
        float const top = 0.24f + 0.10f * std::sin(u * 0.11f - flow * 2.6f) + 0.07f * std::sin(u * 0.047f - flow * 1.5f + 1);
        float const back = 0.20f + 0.11f * std::sin(u * 0.08f - flow * 1.7f + 2.4f);
        float const in_front = smooth(top - 0.05f, top + 0.05f, v);
        float const behind = smooth(back - 0.05f, back + 0.05f, v);
        Color color = mixed(c.bright, c.deep, smooth(top, 1.05f, v) * 0.95f);
        color = mixed(color, c.middle, 0.35f * bell(v - 0.62f - 0.12f * std::sin(u * 0.06f + flow), 0.13f));
        color = mixed(mixed(c.bright, c.middle, 0.6f), color, in_front);
        color = mixed(color, c.glint, 0.8f * bell(v - top, 0.055f)); // the foam
        shine *= 0.5f;
        return faded(color, std::max(in_front, 0.75f * behind));
    }
    case Fill::Beam: {
        float const swell = 0.5f + 0.5f * std::sin(u * 0.055f - flow * 5);
        float const pulse = bell(wrapped(u - flow * 120, 90) - 45, 9);
        float const core = bell(v - 0.5f, 0.13f + 0.05f * swell + 0.12f * pulse);
        Color color = mixed(c.deep, c.middle, 0.35f + 0.65f * bell(v - 0.5f, 0.42f));
        color = mixed(color, c.bright, 0.9f * bell(v - 0.5f, 0.2f + 0.1f * swell) + 0.5f * pulse);
        shine *= 0.4f;
        return mixed(color, c.glint, core * (0.7f + 0.3f * pulse));
    }
    case Fill::Code: {
        constexpr float wide = 5;
        auto const column = static_cast<int>(std::floor(u / wide));
        constexpr int rows = 3;
        auto const row = std::min(rows - 1, static_cast<int>(v * rows));
        // Each column falls at a pace of its own, with a tail behind it.
        float const falls = wrapped(flow * (2.2f + 3 * speck(column, 5)) + 11 * speck(column, 6), 6);
        float const behind = falls - static_cast<float>(row);
        float const lit = behind < 0 ? 0.12f : std::max(0.12f, 1 - behind / 3.2f);
        // A character is three by four dots, and turns into another.
        auto const turn = static_cast<int>(std::floor(flow * 1.6f + 9 * speck(column, row)));
        auto const dot_x = static_cast<int>((u - static_cast<float>(column) * wide) / wide * 4);
        auto const dot_y = static_cast<int>((v * rows - static_cast<float>(row)) * 5);
        bool const ink = dot_x < 3 && dot_y < 4 && speck(column * 64 + row * 16 + dot_x * 4 + dot_y, turn) > 0.45f;
        shine *= 0.3f;
        Color const letter = behind >= 0 && behind < 1 ? c.glint : mixed(c.middle, c.bright, lit);
        return ink ? mixed(c.deep, letter, lit) : c.deep;
    }
    case Fill::Warp: {
        constexpr int lanes = 6;
        auto const lane = std::min(lanes - 1, static_cast<int>(v * lanes));
        float const fast = 50 + 90 * speck(lane, 3);
        float const apart = 46 + 40 * speck(lane, 8);
        float const along = wrapped(u - flow * fast + 200 * speck(lane, 4), apart);
        float const length = 10 + fast * 0.16f;
        // Brightest at its front, which is where it goes.
        float const streak = along < length ? along / length : 0.0f;
        float const across = bell((v * lanes - static_cast<float>(lane) - 0.5f), 0.34f);
        Color const sky = mixed(c.deep, c.middle, 0.55f * bell(v - 0.5f, 0.45f));
        shine *= 0.5f;
        return mixed(mixed(sky, c.bright, streak * across), c.glint, streak * streak * across);
    }
    case Fill::Bands: {
        Color const color = around(c, u * 0.008f + v * 0.06f - flow * 0.14f);
        return mixed(mixed(color, Color::rgb(0, 0, 0), 0.22f * smooth(0.5f, 1, v)), white, 0.12f * (1 - v));
    }
    case Fill::Potion: {
        Color const color = around(c, u * 0.0016f - flow * 0.09f);
        return mixed(mixed(color, Color::rgb(0, 0, 0), 0.42f * smooth(0.1f, 1, v)), white, 0.6f * swirl());
    }
    case Fill::Lights: {
        constexpr float apart = 13;
        auto const bulb = static_cast<int>(std::floor(u / apart));
        float const du = u - (static_cast<float>(bulb) + 0.5f) * apart;
        float const sag = 0.20f + 0.10f * (1 - 4 * du * du / (apart * apart)); // the wire between two
        float const away = std::hypot(du, (v - 0.58f) * 11);
        // They take turns, and the one at the head has only just come on.
        float const whole = smooth(3, 7, to_head + du);
        float const on = (0.72f + 0.28f * std::sin(flow * 2.4f + static_cast<float>(bulb) * pi * 0.5f)) * whole;
        Color const ink = ink_of(c, ((bulb % 4) + 4) % 4);
        Color color = Color::rgba(0x2c, 0x4a, 0x34, static_cast<std::uint8_t>(200 * bell(v - sag, 0.07f)));
        float const halo = 0.6f * on * bell(away, 5.5f);
        float const glass = whole * std::clamp(3.9f - away, 0.0f, 1.0f);
        if (halo > 0.02f || glass > 0) {
            Color const body = mixed(mixed(ink, Color::rgb(0, 0, 0), 0.3f * (1 - on)), white, 0.3f * on * bell(away, 4) + 0.55f * on * bell(std::hypot(du + 1, (v - 0.48f) * 11), 1.6f));
            color = mixed(color, body, std::max(glass, halo));
            color.a = std::max(color.a, static_cast<std::uint8_t>(255 * std::max(glass, halo)));
        }
        shine = 0;
        return color;
    }
    }
    return base;
}

// How much of a pixel a leaf-shaped thing covers: pointed at both ends.
float leaf_shape(float dx, float dy, float turn, float size, float plump)
{
    float const along = (dx * std::cos(turn) + dy * std::sin(turn)) / size;
    float const across = (dy * std::cos(turn) - dx * std::sin(turn)) / size;
    return std::clamp((plump * (1 - along * along) - std::abs(across)) * size + 0.5f, 0.0f, 1.0f);
}

}

float DownloadBar::haste_of(double bytes_per_second)
{
    if (bytes_per_second < 10e3)
        return 0;
    return static_cast<float>(std::round(std::clamp((std::log10(bytes_per_second) - 4) / 4, 0.0, 1.0) * 8) / 8);
}

void DownloadBar::set_look(DownloadBarLook const& look)
{
    if (look == m_look)
        return;
    m_look = look;
    m_particles.clear();
}

void DownloadBar::reset()
{
    DownloadBarLook look = std::move(m_look);
    float const length = m_length;
    *this = DownloadBar();
    m_look = std::move(look);
    m_length = length;
}

DownloadBarColors DownloadBar::inks(Color accent) const
{
    DownloadBarColors const colors = m_look.colors.value_or(download_bar_colors_of(accent));
    return { grayed(colors.deep, m_color), grayed(colors.middle, m_color), grayed(colors.bright, m_color), grayed(colors.glint, m_color) };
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

void DownloadBar::throw_finish()
{
    auto const count = [this](int many) { return static_cast<int>(std::lround(static_cast<float>(many) * std::min(1.5f, std::max(0.4f, m_look.amount)))); };
    // Up out of the tube, nearest its end: what a splash and its kin do.
    auto const toss = [&](Kind kind, int many, float up, float spread, float size, float life) {
        for (int i = 0; i < count(many); ++i) {
            Particle one;
            one.kind = kind;
            one.x = m_length * (1 - 0.45f * random() * random());
            one.y = 0.05f;
            one.dx = (random() - 0.4f) * spread;
            one.dy = -up * (0.45f + 0.55f * random());
            one.size = size * (0.55f + 0.45f * random());
            one.life = life * (0.55f + 0.45f * random());
            one.turn = random() * pi;
            one.ink = static_cast<int>(random() * 4);
            add(one);
        }
    };
    switch (m_look.finish) {
    case Finish::None: break;
    case Finish::Splash: toss(Kind::Drop, 26, 3.5f, 46, 2, 1.6f); break;
    case Finish::Snow:
        toss(Kind::Flake, 17, 1.4f, 46, 3, 1.6f);
        toss(Kind::Glint, 9, 1.4f, 46, 3, 1.6f);
        break;
    case Finish::Glitter:
        for (int i = 0; i < count(26); ++i) {
            Particle one;
            one.kind = Kind::Glint;
            one.x = m_length * random();
            one.y = -0.6f + 1.4f * random();
            one.size = 1.3f + 2 * random();
            one.age = -0.8f * random();
            one.life = 0.4f + 0.4f * random();
            add(one);
        }
        break;
    case Finish::Embers: toss(Kind::Ember, 34, 1.5f, 40, 1.9f, 1.6f); break;
    case Finish::Sparks: toss(Kind::Spark, 30, 3.4f, 120, 1.2f, 0.9f); break;
    case Finish::Confetti: toss(Kind::Paper, 34, 3.6f, 60, 2, 1.6f); break;
    case Finish::Leaves: toss(Kind::Leaf, 20, 1.7f, 46, 4, 1.6f); break;
    case Finish::Petals: toss(Kind::Petal, 24, 1.7f, 46, 3, 1.6f); break;
    case Finish::Bats: toss(Kind::Bat, 11, 1.0f, 70, 5.5f, 1.6f); break;
    case Finish::Fireworks:
        for (int burst = 0; burst < 4; ++burst) {
            float const x = m_length * (0.15f + 0.75f * random());
            float const y = -0.15f - 0.35f * random();
            for (int i = 0; i < count(18); ++i) {
                float const angle = 2 * pi * (static_cast<float>(i) + random() * 0.4f) / static_cast<float>(count(18));
                float const force = 17 + 9 * random();
                Particle one;
                one.kind = Kind::Spark;
                one.x = x;
                one.y = y;
                one.dx = std::cos(angle) * force;
                one.dy = std::sin(angle) * force / 11;
                one.size = 1 + 0.5f * random();
                one.age = -0.24f * static_cast<float>(burst);
                one.life = 0.55f + 0.25f * random();
                one.ink = 2 + burst % 2;
                add(one);
            }
        }
        break;
    }
}

void DownloadBar::make_particle(float filled)
{
    Particle one;
    one.x = 3 + random() * std::max(0.0f, filled - 6);
    one.turn = random() * 2 * pi;
    one.ink = static_cast<int>(random() * 4);
    switch (m_look.particles) {
    case Particles::None:
        return;
    case Particles::Bubbles:
        one.kind = Kind::Bubble;
        one.y = 0.92f;
        one.dy = -(0.22f + 0.35f * random());
        one.dx = 2 + 5 * random();
        one.size = 0.9f + 1.7f * random() * random();
        one.life = 6;
        break;
    case Particles::Snow:
        if (random() < 0.45f) {
            one.kind = Kind::Flake;
            one.y = -0.45f - 0.25f * random(); // it drifts down into the ice
            one.dy = 0.26f + 0.2f * random();
            one.dx = 3 + 4 * random();
            one.size = 1.9f + 1.5f * random();
            one.life = 3.2f;
            break;
        }
        [[fallthrough]];
    case Particles::Glitter:
        one.kind = Kind::Glint;
        one.y = 0.2f + 0.6f * random();
        one.size = 1.2f + 1.6f * random();
        one.life = 0.8f + 0.8f * random();
        break;
    case Particles::Embers:
        one.kind = Kind::Ember;
        one.y = 0.3f + 0.4f * random();
        one.dy = -(0.5f + 0.7f * random());
        one.dx = (random() - 0.35f) * 12;
        one.size = 0.7f + 0.8f * random();
        one.life = 0.9f + 0.7f * random();
        break;
    case Particles::Sparks:
        // From the head, where it is happening.
        one.kind = Kind::Spark;
        one.x = filled;
        one.y = 0.3f + 0.4f * random();
        one.dx = (random() - 0.45f) * 90;
        one.dy = -2.6f * random() + 0.4f;
        one.size = 0.7f + 0.6f * random();
        one.life = 0.25f + 0.35f * random();
        one.ink = random() < 0.5f ? 2 : 3;
        break;
    case Particles::Stars:
        one.y = 0.2f + 0.6f * random();
        if (random() < 0.15f) {
            one.kind = Kind::Star;
            one.dx = 90 + 60 * random();
            one.dy = 0.25f;
            one.size = 1.1f;
            one.life = 0.9f;
        } else {
            one.kind = Kind::Glint;
            one.size = 1 + 1.5f * random();
            one.life = 0.9f + 0.9f * random();
        }
        break;
    case Particles::Leaves:
    case Particles::Petals:
        one.kind = m_look.particles == Particles::Leaves ? Kind::Leaf : Kind::Petal;
        one.y = -0.5f - 0.3f * random();
        one.dy = 0.28f + 0.2f * random();
        one.dx = 6 + 8 * random();
        one.size = (one.kind == Kind::Leaf ? 2.8f : 2.1f) + 1.1f * random();
        one.life = 4;
        break;
    case Particles::Bats:
        one.kind = Kind::Bat;
        one.y = -0.35f + 0.9f * random();
        one.dx = 16 + 20 * random();
        one.dy = (random() - 0.5f) * 0.2f;
        one.size = 3.6f + 1.8f * random();
        one.life = 2.6f;
        break;
    }
    add(one);
}

void DownloadBar::step(State const& state)
{
    bool const resting = state.mood == Mood::Paused || state.mood == Mood::Failed;
    // (Light and stars show the speed most; the others a little.)
    float const by_speed = m_look.fill == Fill::Beam || m_look.fill == Fill::Warp ? 0.8f : 0.25f;
    float const wanted_pace = resting ? 0.0f : state.mood == Mood::Stalled ? 0.25f : 1 + by_speed * (2 * state.haste - 1);
    m_pace += std::clamp(wanted_pace - m_pace, -0.04f, 0.08f);
    m_color += std::clamp((resting ? 0.0f : 1.0f) - m_color, -0.06f, 0.12f);
    m_flow += static_cast<double>(seconds_a_step * m_pace * m_look.pace);

    // The fill goes to where the download is, a part of the way a step.
    float const wanted = state.mood == Mood::Finished ? 1.0f : std::max(0.0f, state.fraction);
    float const away = wanted - m_fill;
    m_fill = std::abs(away) < 0.001f ? wanted : m_fill + away * 0.16f;

    bool const finishing = state.mood == Mood::Finished && m_fill > 0.985f;
    if (finishing && m_done < 0) {
        m_done = 0;
        throw_finish();
    } else if (m_done >= 0) {
        m_done += seconds_a_step;
    }

    for (Particle& one : m_particles) {
        one.age += seconds_a_step;
        if (one.age < 0)
            continue;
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
        case Kind::Ember:
            one.x += std::sin(one.age * 7 + one.turn) * 0.22f;
            break;
        case Kind::Spark:
            one.dy += 3.2f * seconds_a_step;
            one.dx *= 0.95f;
            break;
        case Kind::Leaf:
        case Kind::Petal:
            one.x += std::sin(one.age * 2.4f + one.turn) * 0.3f;
            one.dy += (0.35f - one.dy) * 0.06f; // it settles into a fall
            one.turn += (one.kind == Kind::Leaf ? 1.7f : 1.1f) * seconds_a_step;
            break;
        case Kind::Bat:
            one.y += std::sin(one.age * 5 + one.turn) * 0.012f;
            break;
        case Kind::Paper:
            one.dy += 5 * seconds_a_step;
            one.turn += 7 * seconds_a_step;
            break;
        case Kind::Glint:
        case Kind::Star:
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
    if (state.mood != Mood::Moving || m_look.particles == Particles::None)
        return;
    float const filled = drawn_fill() * m_length;
    // (Sparks all come from one place, and bats are few.)
    float const often = m_look.particles == Particles::Sparks ? 26
        : m_look.particles == Particles::Bats                 ? 0.5f + filled * 0.007f
        : m_look.particles == Particles::Leaves || m_look.particles == Particles::Petals ? 1 + filled * 0.02f
                                                              : 1.5f + filled * 0.05f;
    m_owed += seconds_a_step * often * m_look.amount * (0.6f + 0.8f * state.haste);
    for (; m_owed >= 1; m_owed -= 1) {
        if (filled >= 6)
            make_particle(filled);
    }
}

void DownloadBar::paint(Bitmap& frame, Rect const& room, Rect const& tube, float scale, Color accent, Color glass, Color glass_edge,
    DownloadBarPictures const* pictures, bool pictures_at_end) const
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
    DownloadBarColors const colors = inks(accent);
    Color const& middle = colors.middle;
    Color const& bright = colors.bright;
    // Where the four colors stand side by side none of them is the light.
    bool const several = m_look.fill == Fill::Bands || m_look.fill == Fill::Potion || m_look.fill == Fill::Blocks || m_look.fill == Fill::Lights;
    Color const glint = several ? Color::rgb(255, 255, 255) : colors.glint;
    bool const wet = m_look.fill == Fill::Liquid || m_look.fill == Fill::Potion || m_look.fill == Fill::Waves;
    Bitmap const* const laid = pictures ? pictures->at(DownloadBarLook::FillPicture) : nullptr;
    // No end to go to: a crest goes up and down the whole tube.
    float const crest = (0.5f - 0.5f * std::cos(flow * 1.5f)) * in_length / scale;

    // The fill's color at a place in it: `u` along it in CSS px, `v` down it
    // from 0 to 1.
    auto const fill_color = [&](float u, float v, float head) {
        float shine = 0.35f * bell(v - 0.2f, 0.12f); // the glass's own
        Color color;
        if (laid) {
            // A picture as tall as the tube, one beside the other.
            float const size = in_height / scale / static_cast<float>(laid->height());
            auto const x = static_cast<int>(wrapped(u / size, static_cast<float>(laid->width())));
            auto const y = std::clamp(static_cast<int>(v * static_cast<float>(laid->height())), 0, laid->height() - 1);
            color = grayed(laid->pixel(std::min(x, laid->width() - 1), y), m_color);
        } else {
            color = fill_at(m_look.fill, colors, { u, v, head - u, flow }, shine);
        }
        if (unknown) {
            float const near = bell(u - crest, 34);
            Color dim = colors.deep;
            dim.a = color.a;
            color = mixed(dim, color, 0.3f + 0.7f * near);
            shine *= 0.5f + 0.5f * near;
        }
        std::uint8_t const covers = color.a;
        color = mixed(mixed(color, several ? glint : bright, 0.5f * flash), glint, shine);
        color.a = covers;
        return color;
    };

    bool const light_around = glass.r * 299 + glass.g * 587 + glass.b * 114 > 128000;
    Rect const reach = Rect { 0, 0, frame.width(), frame.height() };
    int const spill = static_cast<int>(std::ceil(3 * scale)); // the light it throws around it
    for (int y = std::max({ tube.y - spill, room.y, reach.y }); y < std::min({ tube.bottom() + spill, room.bottom(), reach.bottom() }); ++y) {
        // Between its round ends a row is the same distance from every edge.
        float const row_y = static_cast<float>(y) + 0.5f;
        float const middle_tube = std::max(top - row_y, row_y - bottom);
        float const middle_in = std::max(in_top - row_y, row_y - in_bottom);
        for (int x = std::max({ tube.x - spill, room.x, reach.x }); x < std::min({ tube.right() + spill, room.right(), reach.right() }); ++x) {
            float const px = static_cast<float>(x) + 0.5f;
            float const py = row_y;
            bool const between = px > left + height && px < right - height;
            float const from_tube = between ? middle_tube : outside(px, py, left, top, right, bottom, radius);
            // (The light is only beside the fill.)
            if (from_tube > 0.5f && px > fill_end)
                continue;
            float const shell = std::clamp(0.5f - from_tube, 0.0f, 1.0f);
            float const v = (py - in_top) / in_height;
            // The head of a liquid bulges and sways; of ice, it is round.
            float const sway = wet ? std::sin(v * 4 + flow * 4) * 1.1f * scale : 0.0f;
            if (shell < 1 && m_color > 0 && m_fill > 0.01f) {
                float const lights = std::clamp(1 - std::max(0.0f, from_tube) / static_cast<float>(spill), 0.0f, 1.0f);
                float const along = 1 - smooth(fill_end - 10 * scale, fill_end, px);
                if (along > 0)
                    frame.blend_pixel(x, y, faded(middle, (1 - shell) * lights * lights * along * (0.22f + 0.4f * flash) * m_color));
            }
            if (shell <= 0)
                continue;
            float const inside = std::clamp(0.5f - (between ? middle_in : outside(px, py, in_left, in_top, right - wall, in_bottom, in_height / 2)), 0.0f, 1.0f);
            Color fill {};
            float covered = 0;
            if (inside > 0 && fill_end - in_left >= 1 && px <= fill_end + in_height) {
                float const head = std::max(fill_end, in_left + in_height * 0.6f) + sway * std::min(1.0f, (right - wall - fill_end) / (4 * scale));
                covered = std::clamp(0.5f - (between && px < head - in_height ? middle_in : outside(px, py, in_left - in_height, in_top, head, in_bottom, in_height / 2)), 0.0f, 1.0f);
                if (covered > 0) {
                    fill = fill_color((px - in_left) / scale, v, (head - in_left) / scale);
                    std::uint8_t const covers = fill.a;
                    // The head catches the light.
                    if (!unknown && m_look.fill != Fill::Blocks)
                        fill = mixed(fill, several ? glint : bright, 0.45f * bell((head - px) / scale - 1.5f, 1.8f));
                    fill.a = covers;
                }
            }
            // (Under a fill that hides it there is no glass to draw.)
            if (covered * inside < 1 || fill.a < 255) {
                if (inside < 1)
                    frame.blend_pixel(x, y, faded(glass_edge, shell));
                if (inside > 0)
                    frame.blend_pixel(x, y, faded(mixed(glass, Color::rgba(0, 0, 0, glass.a), 0.25f * (1 - smooth(0, 0.5f, v))), inside));
            }
            if (covered > 0)
                frame.blend_pixel(x, y, faded(fill, covered * inside));
        }
    }

    for (Particle const& one : m_particles) {
        if (one.age < 0)
            continue;
        float const cx = in_left + one.x * scale;
        float const cy = in_top + one.y * in_height;
        float const size = one.size * scale;
        bool const in_fill = (one.kind == Kind::Bubble || one.kind == Kind::Flake || one.kind == Kind::Glint || one.kind == Kind::Star) && m_done < 0;
        if (in_fill && cx > fill_end - size)
            continue;
        // (White on a light window is nothing: out of the tube it takes the
        // fill's own color.)
        bool const out_of_it = cy < top || cx > right;
        float const gone = one.age / one.life;
        Color ink_color = out_of_it && light_around ? middle : glint;
        switch (one.kind) {
        case Kind::Drop: ink_color = bright; break;
        case Kind::Ember: ink_color = mixed(out_of_it && light_around ? bright : colors.glint, middle, gone); break;
        case Kind::Spark: ink_color = out_of_it && light_around ? mixed(middle, bright, 0.5f) : mixed(ink_of(colors, one.ink), middle, gone * 0.5f); break;
        case Kind::Leaf: ink_color = ink_of(colors, one.ink == 3 ? 2 : one.ink); break;
        case Kind::Petal: ink_color = out_of_it && light_around ? middle : one.ink % 2 ? bright : mixed(bright, glint, 0.5f); break;
        case Kind::Bat: ink_color = out_of_it && !light_around ? bright : Color::rgb(0x1a, 0x08, 0x26); break;
        case Kind::Paper: ink_color = ink_of(colors, one.ink); break;
        default: break;
        }
        float const shown = std::min({ 1.0f, one.age / (one.kind == Kind::Spark ? 0.03f : 0.15f), (one.life - one.age) / 0.35f });
        float const reach_of_it = one.kind == Kind::Glint ? size * 2.6f : one.kind == Kind::Star ? 12 * scale : size + 1;
        float const fast = std::max(1.0f, std::hypot(one.dx, one.dy * 11));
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
                case Kind::Ember:
                    ink = bell(away, 0.75f * size) * (0.75f + 0.25f * std::sin(one.age * 19 + one.turn));
                    break;
                case Kind::Spark:
                case Kind::Star: {
                    // A line behind it, the way it came.
                    float const behind = -(dx * one.dx + dy * one.dy * 11) / fast;
                    float const beside = (dy * one.dx - dx * one.dy * 11) / fast;
                    float const tail = (one.kind == Kind::Star ? 11.0f : std::min(5.0f, 1 + fast * 0.05f)) * scale;
                    ink = behind < -scale || behind > tail ? 0.0f : bell(beside, 0.55f * size) * (1 - std::max(0.0f, behind) / tail);
                    break;
                }
                case Kind::Leaf:
                    ink = leaf_shape(dx, dy, one.turn, size, 0.5f);
                    break;
                case Kind::Petal:
                    ink = leaf_shape(dx, dy, one.turn, size, 0.68f);
                    break;
                case Kind::Bat: {
                    // Two wings that beat, and a body between them.
                    float const out = std::abs(dx) / size;
                    float const beat = std::sin(one.age * 15 + one.turn);
                    float const over = -size * (0.18f + 0.5f * beat) * std::sin(std::min(1.0f, out) * 2.4f);
                    float const under = over + size * (0.62f * (1 - out) + 0.16f * std::abs(std::cos(out * 8)));
                    ink = out > 1 ? 0.0f : std::clamp(std::min(dy - over, under - dy) + 0.5f, 0.0f, 1.0f);
                    ink = std::max(ink, std::clamp(size * 0.28f - std::hypot(dx, dy - size * 0.1f) + 0.5f, 0.0f, 1.0f));
                    break;
                }
                case Kind::Paper: {
                    // It turns as it falls, and is thin from the side.
                    float const flat = std::abs(std::cos(one.turn)) * size;
                    ink = std::clamp(size * 0.6f + 0.5f - std::abs(dx), 0.0f, 1.0f) * std::clamp(flat + 0.3f - std::abs(dy), 0.0f, 1.0f);
                    break;
                }
                }
                if (ink > 0.01f)
                    frame.blend_pixel(x, y, faded(ink_color, ink * shown * std::max(0.3f, m_color)));
            }
        }
    }

    // And the picture at the fill's end, its feet on the tube.
    if (!pictures || !pictures_at_end)
        return;
    DownloadBarLook::Picture const which = m_state.mood == Mood::Moving ? DownloadBarLook::Moving
        : m_state.mood == Mood::Stalled                                ? DownloadBarLook::Slow
        : m_state.mood == Mood::Paused                                 ? DownloadBarLook::Paused
        : m_state.mood == Mood::Finished                               ? DownloadBarLook::Finished
                                                                       : DownloadBarLook::Failed;
    Bitmap const* const picture = pictures->at(which);
    if (!picture)
        return;
    auto const tall = static_cast<int>(std::lround(static_cast<float>(m_look.picture_height) * scale));
    int const wide = std::clamp(static_cast<int>(std::lround(static_cast<double>(tall) * picture->width() / picture->height())), 1, 3 * tall);
    float const stands = unknown ? in_left + crest * scale : std::max(fill_end, in_left);
    int const from_x = std::clamp(static_cast<int>(std::lround(stands)) - wide / 2, room.x, std::max(room.x, room.right() - wide));
    int const from_y = tube.y + static_cast<int>(std::lround(scale)) - tall;
    for (int y = std::max({ from_y, room.y, 0 }); y < std::min({ from_y + tall, room.bottom(), frame.height() }); ++y) {
        for (int x = std::max(from_x, 0); x < std::min({ from_x + wide, room.right(), frame.width() }); ++x) {
            // The mean of what of the picture falls on this pixel.
            int const x0 = (x - from_x) * picture->width() / wide;
            int const x1 = std::max(x0 + 1, (x - from_x + 1) * picture->width() / wide);
            int const y0 = (y - from_y) * picture->height() / tall;
            int const y1 = std::max(y0 + 1, (y - from_y + 1) * picture->height() / tall);
            unsigned red = 0, green = 0, blue = 0, alpha = 0, seen = 0;
            for (int py = y0; py < std::min(y1, picture->height()); ++py) {
                for (int px = x0; px < std::min(x1, picture->width()); ++px) {
                    Color const one = picture->pixel(px, py);
                    red += static_cast<unsigned>(one.r) * one.a;
                    green += static_cast<unsigned>(one.g) * one.a;
                    blue += static_cast<unsigned>(one.b) * one.a;
                    alpha += one.a;
                    ++seen;
                }
            }
            if (alpha == 0)
                continue;
            frame.blend_pixel(x, y, Color::rgba(static_cast<std::uint8_t>(red / alpha), static_cast<std::uint8_t>(green / alpha),
                static_cast<std::uint8_t>(blue / alpha), static_cast<std::uint8_t>(alpha / seen)));
        }
    }
}

}
