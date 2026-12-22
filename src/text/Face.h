#pragma once

// Face: one font, at any size — what layout measures with and paint draws
// with. Two kinds exist: the built-in Sashfold Mono, and a TrueType file
// read by text::TrueTypeFont and drawn by text::rasterize. Glyph ids are
// the face's own; 0 always means "no glyph here".

#include "core/Bitmap.h"
#include "text/TrueType.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

namespace sashfold::text {

namespace shaping {
struct FaceCache;
}

struct FaceMetrics {
    float ascent; // px above the baseline
    float descent; // px below the baseline, positive
    float line_gap; // extra leading the face asks for
    // The height of a lower-case x, px — what a length in `ex` measures.
    // Zero when the face does not say, and the caller falls back to the half
    // of the font size the specification allows.
    float x_height = 0;
    // The height of a capital letter, px; zero when the face does not say
    // (the ascent then stands for it).
    float cap_height = 0;
    // Other baselines of the face, px above the line its glyphs stand on
    // (css-inline-3 §4.2, appendix A): the alphabetic one — which a font
    // may keep off its own zero line — and the bottom and top of the
    // ideographic em box and of the ideographic character face. Where the
    // font has no BASE table they are made from its ascent and descent.
    float alphabetic = 0;
    float ideographic_under = 0;
    float ideographic_over = 0;
    float ideographic_face_under = 0;
    float ideographic_face_over = 0;
    // The central baseline (halfway up the ideographic em box where the
    // font places one, else halfway between the descent and the ascent),
    // the hanging one and the mathematical one, px above the same line.
    // The last two stand four fifths and half of the ascent above the
    // alphabetic baseline where the font does not say.
    float central = 0;
    float hanging = 0;
    float math = 0;
    // The font's own lines, px: the underline's top edge below the
    // baseline and its thickness, the strikeout's top edge above it and its
    // thickness. A thickness of 0 is a font that does not say.
    float underline_offset = 0;
    float underline_thickness = 0;
    float strikeout_offset = 0;
    float strikeout_thickness = 0;
};

class Face {
public:
    virtual ~Face() = default;

    virtual std::string const& family() const = 0;
    virtual bool is_bold() const = 0;
    virtual bool is_italic() const = 0;
    // Whether every weight and slant the face draws is its own design, not
    // faked from regular outlines — so font-synthesis: none takes none of
    // them away. The built-in face strokes each glyph at the weight and
    // slant it is asked for; an outline font has only the faces it ships.
    virtual bool designs_every_style() const { return false; }
    virtual bool is_monospace() const = 0;

    // 0 when the face has no glyph for the code point.
    virtual std::uint32_t glyph_index(char32_t code_point) const = 0;
    // Whether the face is asked for the code point at all: a page font
    // kept to a unicode-range says no outside it, every other face yes,
    // whatever its glyphs. The first available font (css-fonts-4 §2.1) is
    // the first that says yes to the space.
    virtual bool covers(char32_t code_point) const;
    virtual FaceMetrics metrics(float size) const = 0;
    virtual float advance(std::uint32_t glyph, float size) const = 0;
    // The adjustment to the advance between two of this face's glyphs side
    // by side, px: what the font's kerning tables say of the pair, and 0
    // for a face without any — the built-in face, or a font that kerns
    // nothing. Negative pulls the pair together, as AV and To are.
    virtual float kerning(std::uint32_t left, std::uint32_t right, float size) const;
    // Blends one glyph with its origin at (x, baseline_y). A weight or slant
    // the face was not designed with is synthesized.
    virtual void draw_glyph(Bitmap& target, std::uint32_t glyph, float x, float baseline_y,
        float size, Color color, bool bold, bool italic) const = 0;
    // A baseline that draws a glyph on the rows `baseline_y` does, and
    // still on those rows, moved with it, when it is moved by whole pixels:
    // what a glyph drawn into a picture of its own, away from its place on
    // the page, is drawn at. A face that rounds its pen alone needs no
    // other than the baseline itself; one that rounds it with a measure of
    // its own gives one that the measure cannot tip the other way.
    virtual float settled_baseline(float baseline_y, float size) const
    {
        static_cast<void>(size);
        return baseline_y;
    }

    // What draw_glyph blends for a glyph that is plain coverage in the one
    // ink it is given: `width` by `height` values, row after row, kept by
    // the face for as long as the face lives, laid with their corner at
    //   (floor(x + 0.5) + left, floor(baseline_y - rise + 0.5) + top),
    // each pixel the ink at alpha * coverage / 255. No size: the glyph
    // draws nothing. Not `plain` for a glyph that is drawn another way (in
    // colors of its own, or from a picture), which only draw_glyph draws.
    // It is how a player that keeps glyphs in an atlas draws the pixels the
    // software player does.
    struct Coverage {
        bool plain = false;
        int left = 0;
        int top = 0;
        int width = 0;
        int height = 0;
        std::uint8_t const* alpha = nullptr;
        float rise = 0;
    };
    virtual Coverage coverage(std::uint32_t glyph, float size, bool bold, bool italic) const
    {
        static_cast<void>(glyph);
        static_cast<void>(size);
        static_cast<void>(bold);
        static_cast<void>(italic);
        return {};
    }

    // The same glyph turned a quarter circle for a vertical line, its pen
    // at (baseline_x, y). Clockwise — the way every vertical writing mode
    // but `sideways-lr` turns a horizontal script — puts the advance down
    // the page and the ascenders to the right. Drawn through a scratch
    // bitmap, so every face gets it from the upright glyph it can already
    // draw.
    void draw_glyph_turned(Bitmap& target, std::uint32_t glyph, float baseline_x, float y,
        float size, Color color, bool bold, bool italic, bool clockwise) const;

    // The font behind the face when it is an OpenType file: what the
    // shaper (Shaper.h) reads the layout tables from. Null for the
    // built-in face.
    virtual TrueTypeFont const* truetype_font() const { return nullptr; }
    // The face that owns the font, for one that only restricts another
    // (a unicode-range): the shaper's tables are kept on that one.
    virtual Face const& layout_face() const { return *this; }
    // What the shaper keeps for this face: its layout tables, parsed on the
    // first shaping and shared by every thread after, and its plans.
    // Defined in Shaper.cpp; null when the face has no font file.
    shaping::FaceCache const* shaping_cache() const;

private:
    mutable std::once_flag m_shaping_once;
    mutable std::shared_ptr<shaping::FaceCache const> m_shaping;
};

// Sashfold Mono as a Face: glyph ids are code points. Its glyph_index is
// honest about what it lacks, but draw_glyph draws any code point, the
// unknown ones as the box — so it closes every fallback chain.
Face const& builtin_face();

// A face over a parsed TrueType font; owns the font and a mask cache.
std::unique_ptr<Face> make_truetype_face(TrueTypeFont font);

}
