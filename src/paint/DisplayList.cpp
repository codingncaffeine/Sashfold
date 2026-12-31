#include "paint/DisplayList.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace sashfold::paint {

namespace {

// The whole pixels a span of floats can touch, kept inside what an int holds.
Rect pixels_around(float left, float top, float right, float bottom)
{
    auto const whole = [](float value, bool up) {
        float const edge = up ? std::ceil(value) : std::floor(value);
        if (!(edge > -1.0e9f))
            return -1000000000;
        if (!(edge < 1.0e9f))
            return 1000000000;
        return static_cast<int>(edge);
    };
    int const x = whole(left, false);
    int const y = whole(top, false);
    return Rect { x, y, std::max(0, whole(right, true) - x), std::max(0, whole(bottom, true) - y) };
}

}

Recorder::Recorder(DisplayList& list, int width, int height, std::optional<Rect> clip)
    : m_list(list)
{
    list.width = width;
    list.height = height;
    // The first clip is none at all: what a group's plane begins with.
    if (list.clips.empty())
        list.clips.push_back(DisplayList::Clip {});
    Plane plane;
    plane.width = width;
    plane.height = height;
    plane.clip = clip;
    if (!clip)
        plane.known = 0;
    m_planes.push_back(std::move(plane));
}

void Recorder::set_clip(std::optional<Rect> clip)
{
    Plane& plane = m_planes.back();
    if (plane.clip == clip)
        return;
    plane.clip = clip;
    plane.known.reset();
}

void Recorder::push_round_clip(RoundedRect const& shape)
{
    Plane& plane = m_planes.back();
    m_list.round_clips.push_back(DisplayList::RoundClip { shape, plane.rounds.empty() ? 0 : plane.rounds.back() });
    plane.rounds.push_back(static_cast<std::uint32_t>(m_list.round_clips.size()));
    plane.known.reset();
}

void Recorder::truncate_round_clips(std::size_t depth)
{
    Plane& plane = m_planes.back();
    if (depth >= plane.rounds.size())
        return;
    plane.rounds.resize(depth);
    plane.known.reset();
}

std::uint32_t Recorder::clip_now()
{
    Plane& plane = m_planes.back();
    if (!plane.known) {
        std::uint32_t const rounds = plane.rounds.empty() ? 0 : plane.rounds.back();
        if (!plane.clip && rounds == 0) {
            plane.known = 0;
        } else {
            m_list.clips.push_back(DisplayList::Clip { plane.clip, rounds });
            plane.known = static_cast<std::uint32_t>(m_list.clips.size() - 1);
        }
    }
    return *plane.known;
}

void Recorder::add(DisplayList::Kind kind, Rect bounds, Color color, std::uint32_t data)
{
    DisplayList::Item item;
    item.kind = kind;
    item.color = color;
    item.clip = clip_now();
    item.data = data;
    item.bounds = bounds;
    m_list.items.push_back(item);
}

void Recorder::fill_rect(Rect rect, Color color)
{
    add(DisplayList::Kind::FillRect, rect, color, 0);
}

void Recorder::fill_rounded(RoundedRect const& shape, Color color)
{
    m_list.rounded.push_back(shape);
    add(DisplayList::Kind::FillRounded, shape.bounds(), color, static_cast<std::uint32_t>(m_list.rounded.size() - 1));
}

void Recorder::fill_round_rect(Rect rect, int radius, Color color)
{
    add(DisplayList::Kind::FillRoundRect, rect, color, static_cast<std::uint32_t>(std::max(0, radius)));
}

void Recorder::punch(Rect rect)
{
    add(DisplayList::Kind::Punch, rect, Color {}, 0);
}

void Recorder::punch(Rect rect, DisplayList::Opening opening)
{
    m_list.openings.push_back(std::move(opening));
    add(DisplayList::Kind::Punch, rect, Color {}, static_cast<std::uint32_t>(m_list.openings.size()));
}

void Recorder::open_instead(std::size_t opened_by, DisplayList::Opening opening)
{
    m_list.items.resize(opened_by + 1);
    DisplayList::Item& item = m_list.items[opened_by];
    m_list.openings.push_back(std::move(opening));
    item.kind = DisplayList::Kind::Punch;
    item.data = static_cast<std::uint32_t>(m_list.openings.size());
}

void Recorder::ring(RoundedRect const& outer, RoundedRect const& inner, Color color)
{
    m_list.rounded.push_back(outer);
    m_list.rounded.push_back(inner);
    add(DisplayList::Kind::Ring, outer.bounds(), color, static_cast<std::uint32_t>(m_list.rounded.size() - 2));
}

void Recorder::border_ring(RoundedRect const& outer, std::array<css::BorderSide const*, 4> const& sides)
{
    m_list.border_rings.push_back(DisplayList::BorderRing { outer, { *sides[0], *sides[1], *sides[2], *sides[3] } });
    add(DisplayList::Kind::BorderRing, outer.bounds(), Color {}, static_cast<std::uint32_t>(m_list.border_rings.size() - 1));
}

void Recorder::tiles(DisplayList::Tiles tiles)
{
    Rect const bounds = tiles.clip;
    m_list.tiles.push_back(std::move(tiles));
    add(DisplayList::Kind::Tiles, bounds, Color {}, static_cast<std::uint32_t>(m_list.tiles.size() - 1));
}

void Recorder::border_image(DisplayList::BorderImage image, Rect whole)
{
    m_list.border_images.push_back(std::move(image));
    add(DisplayList::Kind::BorderImage, whole, Color {}, static_cast<std::uint32_t>(m_list.border_images.size() - 1));
}

void Recorder::outer_shadow(DisplayList::Shadow shadow, Color color)
{
    Rect const bounds = shadow.area;
    m_list.shadows.push_back(shadow);
    add(DisplayList::Kind::OuterShadow, bounds, color, static_cast<std::uint32_t>(m_list.shadows.size() - 1));
}

void Recorder::inset_shadow(DisplayList::Shadow shadow, Color color)
{
    Rect const bounds = shadow.area;
    m_list.shadows.push_back(shadow);
    add(DisplayList::Kind::InsetShadow, bounds, color, static_cast<std::uint32_t>(m_list.shadows.size() - 1));
}

void DisplayList::clear()
{
    width = 0;
    height = 0;
    items.clear();
    clips.clear();
    round_clips.clear();
    rounded.clear();
    border_rings.clear();
    tiles.clear();
    border_images.clear();
    shadows.clear();
    runs.clear();
    decorations.clear();
    texts.clear();
    text_shadows.clear();
    pictures.clear();
    shapes.clear();
    backdrops.clear();
    openings.clear();
    groups.clear();
    reads_around = false;
    watched.reset();
}

std::uint32_t Recorder::add_run(DisplayList::GlyphRun run, DisplayList::Decorations const* decorations)
{
    // How far the ink can reach from the pen's start. A glyph is taken to
    // stay within two ems of its pen along the line and three across it,
    // which holds a synthesized slant, an overhang and a mark stacked on a
    // mark; a decoration reaches as far as its band, a dash or a dot that
    // begins in the run a little past its end, and an outline half its
    // width further.
    float scale = 1;
    float first = 0;
    float last = 0;
    float highest = 0;
    float lowest = 0;
    if (run.shaped) {
        // The pen ends where the shaped text says it does, and every glyph
        // stands between its start and there, moved by its own offsets.
        float back = 0;
        float ahead = 0;
        for (text::PlacedGlyph const& glyph : run.shaped->glyphs) {
            scale = std::max(scale, glyph.scale);
            back = std::min(back, glyph.x_offset);
            ahead = std::max(ahead, glyph.x_offset);
            highest = std::min(highest, glyph.y_offset);
            lowest = std::max(lowest, glyph.y_offset);
        }
        float const travel = std::max(run.shaped->width, run.shaped->pen_end);
        first = std::min(0.0f, travel) + back;
        last = std::max(0.0f, travel) + ahead;
    }
    float const em = std::max(1.0f, run.style.font_size * scale);
    float const pen_width = std::max(0.0f, run.style.text_stroke_width) + 2;
    float along = 0;
    float over = 0;
    float under = 0;
    if (decorations && (!decorations->under.empty() || !decorations->through.empty())) {
        for (std::vector<DecorationBand> const* const bands : { &decorations->under, &decorations->through }) {
            for (DecorationBand const& band : *bands) {
                along = std::max(along, 6 * band.thickness);
                if (band.drawn)
                    along = std::max({ along, first - band.drawn->from + 6 * band.thickness, band.drawn->to - last + 6 * band.thickness });
                over = std::min(over, band.top - band.thickness);
                under = std::max(under, band.top + band.extent + band.thickness);
            }
        }
        m_list.decorations.push_back(*decorations);
        run.decorations = static_cast<std::uint32_t>(m_list.decorations.size());
    }
    run.before = -first + 2 * em + pen_width + along;
    run.after = last + 2 * em + pen_width + along;
    run.above = std::max(-highest + 3 * em + pen_width, -over + 2);
    run.below = std::max(lowest + 3 * em + pen_width, under + 2);
    m_list.runs.push_back(std::move(run));
    return static_cast<std::uint32_t>(m_list.runs.size() - 1);
}

namespace {

// The pixels a run can touch with its pen starting at `left` along the
// line and its baseline at `line`.
Rect ink_of(DisplayList::GlyphRun const& run, float left, float line)
{
    if (!run.vertical)
        return pixels_around(left - run.before, line - run.above, left + run.after, line + run.below);
    // Turned: the line runs down the page, or up it, and what was above the
    // baseline is to its right, or to its left.
    float const from = run.clockwise ? left - run.before : left - run.after;
    float const to = run.clockwise ? left + run.after : left + run.before;
    float const reach = std::max(run.above, run.below);
    return pixels_around(line - reach, from, line + reach, to);
}

}

void Recorder::text(std::uint32_t run, float left, float line, Color ink, bool one_ink)
{
    DisplayList::Text text;
    text.run = run;
    text.left = left;
    text.line = line;
    text.one_ink = one_ink;
    Rect const bounds = ink_of(m_list.runs[run], left, line);
    m_list.texts.push_back(text);
    add(DisplayList::Kind::Text, bounds, ink, static_cast<std::uint32_t>(m_list.texts.size() - 1));
}

void Recorder::text_shadow(std::uint32_t run, float left, float line, Rect area, float blur, Color shade)
{
    DisplayList::Text text;
    text.run = run;
    text.left = left;
    text.line = line;
    text.one_ink = true;
    m_list.text_shadows.push_back(DisplayList::TextShadow { area, blur });
    text.shadow = static_cast<std::uint32_t>(m_list.text_shadows.size());
    m_list.texts.push_back(text);
    add(DisplayList::Kind::TextShadow, area, shade, static_cast<std::uint32_t>(m_list.texts.size() - 1));
}

void Recorder::picture(std::shared_ptr<Bitmap const> bitmap, Rect drawn, bool video)
{
    m_list.pictures.push_back(DisplayList::Picture { std::move(bitmap), video });
    add(DisplayList::Kind::Picture, drawn, Color {}, static_cast<std::uint32_t>(m_list.pictures.size() - 1));
}

void Recorder::shapes(std::vector<svg::Polygon> polygons, Rect limit, Color color)
{
    m_list.shapes.push_back(DisplayList::Shapes { std::move(polygons), limit });
    add(DisplayList::Kind::Shapes, limit, color, static_cast<std::uint32_t>(m_list.shapes.size() - 1));
}

void Recorder::backdrop_filter(DisplayList::Backdrop backdrop)
{
    Rect const bounds = backdrop.area;
    m_list.backdrops.push_back(std::move(backdrop));
    m_list.reads_around = true;
    add(DisplayList::Kind::BackdropFilter, bounds, Color {}, static_cast<std::uint32_t>(m_list.backdrops.size() - 1));
}

void Recorder::cut_to_ink()
{
    add(DisplayList::Kind::CutToInk, Rect { 0, 0, width(), height() }, Color {}, 0);
}

void Recorder::watched()
{
    if (!m_list.watched)
        m_list.watched = m_list.items.size();
}

void Recorder::begin_group(DisplayList::Kind kind, DisplayList::Group group)
{
    // A transformed group is put back wherever the transform takes it; a
    // layer of a mask or of a background stands on its group's own plane.
    Rect bounds = group.area;
    if (kind == DisplayList::Kind::Transform)
        bounds = group.shown;
    else if (kind == DisplayList::Kind::Ink || kind == DisplayList::Kind::ApartLayer || kind == DisplayList::Kind::MaskLayer)
        bounds = Rect { 0, 0, group.area.width, group.area.height };
    Plane plane;
    plane.width = group.area.width;
    plane.height = group.area.height;
    plane.known = 0;
    plane.opened_by = static_cast<std::uint32_t>(m_list.items.size());
    m_list.groups.push_back(std::move(group));
    add(kind, bounds, Color {}, static_cast<std::uint32_t>(m_list.groups.size() - 1));
    m_planes.push_back(std::move(plane));
}

void Recorder::end_content()
{
    DisplayList::Item const& opened = m_list.items[m_planes.back().opened_by];
    m_list.groups[opened.data].content_end = static_cast<std::uint32_t>(m_list.items.size());
}

void Recorder::end_group()
{
    std::uint32_t const opened_by = m_planes.back().opened_by;
    m_planes.pop_back();
    DisplayList::Item const opened = m_list.items[opened_by];
    DisplayList::Group& group = m_list.groups[opened.data];
    group.end = static_cast<std::uint32_t>(m_list.items.size());
    if (opened.kind != DisplayList::Kind::Effects)
        group.content_end = group.end;
    // The End carries what its group opened with, for whoever reads the
    // list backwards or lands on it.
    DisplayList::Item end;
    end.kind = DisplayList::Kind::End;
    end.clip = opened.clip;
    end.data = opened.data;
    end.bounds = opened.bounds;
    m_list.items.push_back(end);
}

}
