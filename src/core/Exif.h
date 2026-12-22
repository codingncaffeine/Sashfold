#pragma once

// The orientation a picture's Exif block asks for (CIPA DC-008, tag 0x0112):
// which way round the stored rows are to be shown. A camera held sideways
// stores what its sensor saw and says so here, and a browser turns the
// picture back (css-images-3 §6.2, image-orientation: from-image).

#include "core/Bitmap.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace sashfold {

// 1 to 8 as the tag has it: 1 as stored, 2 mirrored, 3 turned half round,
// 4 upside down, 5 to 8 the same four with rows and columns exchanged
// first (6 is the common "turn a quarter clockwise to show"). 1 when the
// block says nothing or cannot be read. `tiff` begins at the TIFF header
// ("II" or "MM").
int exif_orientation(std::uint8_t const* tiff, std::size_t size);

// The same of a whole file: a JPEG's APP1 "Exif" segment, a PNG's eXIf
// chunk (or the "Raw profile type exif" text some writers leave instead),
// a WebP's EXIF chunk. 1 for anything else.
int jpeg_orientation(std::vector<std::uint8_t> const& bytes);
int png_orientation(std::vector<std::uint8_t> const& bytes);
int webp_orientation(std::vector<std::uint8_t> const& bytes);

// The resolution a file gives for itself in pixels per CSS px (96 to the
// inch): a PNG's pHYs chunk in pixels per metre, a JPEG's JFIF density.
// 0 when it gives none, or one that differs across and down.
float png_resolution(std::vector<std::uint8_t> const& bytes);
float jpeg_resolution(std::vector<std::uint8_t> const& bytes);

// The picture as the orientation says to show it; its `natural.orientation`
// records the turn made.
Bitmap oriented(Bitmap source, int orientation);

// The picture as it was stored, for image-orientation: none: the turn its
// decoder made taken back. The same picture when none was made. Kept for
// as long as the turned one lives.
std::shared_ptr<Bitmap const> as_stored(std::shared_ptr<Bitmap const> const& shown);

}
