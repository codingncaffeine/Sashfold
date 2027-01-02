#pragma once

// The chrome's icons: line drawings on a grid of sixteen units, stroked a
// unit and a half wide with round ends and round corners, drawn at whatever
// size a button asks for in whatever color its theme gives — a browser
// theme's icons color lands on every one of them.
//
// They are drawn by a rasterizer of their own, and on purpose not by the
// SVG one. The chrome's pictures are compared byte for byte on three
// operating systems; an arc, a round cap or a miter drawn through a sine or
// an arc cosine is the same picture only as far as three math libraries
// agree in their last bit. Here an icon is a few segments and ring arcs
// held as whole numbers, a pixel's coverage is how many of its sixty-four
// sub-samples lie within the stroke, and whether one does is decided by
// comparing products of whole numbers: no floating point is involved, so
// every machine draws the same bytes.

#include "core/Bitmap.h"

namespace sashfold::ui {

enum class Icon {
    Back,
    Forward,
    Reload,
    Reader,
    Menu,
    Plus,
    Close,
    Minimize,
    Maximize,
    Page, // a sheet with a folded corner: a pinned tab whose page has no icon of its own
    Star, // the page is not bookmarked: a five-pointed outline
    StarFilled, // it is: the same star, filled with its own strokes
    Folder, // a folder of bookmarks
    Chevrons, // two chevrons pointing right: the bookmarks that did not fit on the bar
    ChevronUp, // one pointing up, and one down: a menu has more rows that way
    ChevronDown,
    Key, // a key lying on its side, its ring at the left: a security key's request
    Search, // a lens: a search the address bar offers
    Window, // a window with its bar along the top: a tab that is open, to go to
    Download, // an arrow down into a tray: what has been downloaded
    Home, // a house: its roof, its walls and its door
    Pause, // two upright bars: a download held up
    Play, // a triangle pointing right: gone on with
    Pick, // a frame with an arrow at its corner: choose an element of the page
    Inspect, // two angle brackets: the page as it was written
    Prompt, // a window with a prompt in it: the console
    Trash, // a bin with its lid
};

// The icon `size` device px square, centered in `box`, in `color`.
void draw_icon(Bitmap& target, Icon icon, Rect const& box, int size, Color color);

// How much of the pixel (x, y) of the icon drawn `size` px square its
// strokes cover, 0 to 255: what draw_icon composites through. For tests.
std::uint8_t icon_coverage(Icon icon, int size, int x, int y);

// What a tab wears while its page is loading: a ring three quarters round,
// its open quarter beginning at step `phase` of spinner_phases around the
// clock from three, so that drawing the phases in turn turns the ring.
inline constexpr int spinner_phases = 16;
// The red dot of something being recorded, as large as the box.
void draw_recording_sign(Bitmap& target, Rect const& box);
void draw_spinner(Bitmap& target, Rect const& box, int size, Color color, int phase);
std::uint8_t spinner_coverage(int phase, int size, int x, int y);

}
