#pragma once

// The constant tables of VP8 (RFC 6386), generated into Vp8Data.cpp by
// tools/gen-vp8-tables.py from the RFC's text.

#include <cstdint>

namespace sashfold::media::vp8data {

extern std::uint8_t const coeff_update_probs[4][8][3][11];
extern std::uint8_t const default_coeff_probs[4][8][3][11];
extern std::uint8_t const kf_bmode_probs[10][10][9];
extern std::uint8_t const bmode_probs[9];
extern std::uint8_t const mode_contexts[6][4];
extern std::uint8_t const sub_mv_ref_probs[5][3];
extern std::uint8_t const mv_update_probs[2][19];
extern std::uint8_t const default_mv_probs[2][19];
extern std::int16_t const dc_qlookup[128];
extern std::int16_t const ac_qlookup[128];
extern std::int16_t const sixtap_filters[8][6];
extern std::int16_t const bilinear_filters[8][6];

}
