#pragma once

// The constant tables of the VP9 specification, generated into Vp9Data.cpp
// by tools/gen-vp9-tables.py from the specification's own text, under the
// names it gives them. Block sizes, transform sizes and types, modes and
// filters index them by the values sections 3 and 7 give.

#include <cstdint>

namespace sashfold::media::vp9data {

extern std::uint8_t const inv_map_table[255];
extern std::uint8_t const extra_bits[11][3];
extern std::uint8_t const cat_probs[7][14];
extern std::int8_t const mv_ref_blocks[13][8][2];
extern std::uint8_t const mode_2_counter[14];
extern std::uint8_t const counter_to_context[19];
extern std::uint8_t const idx_n_column_to_subblock[4][2];
extern std::int16_t const subpel_filters[4][16][8];
extern std::int16_t const dc_qlookup[3][256];
extern std::int16_t const ac_qlookup[3][256];
extern std::int16_t const cos64_lookup[33];
extern std::uint8_t const max_txsize_lookup[13];
extern std::uint8_t const ss_size_lookup[13][2][2];
extern std::int16_t const default_scan_4x4[16];
extern std::int16_t const col_scan_4x4[16];
extern std::int16_t const row_scan_4x4[16];
extern std::int16_t const default_scan_8x8[64];
extern std::int16_t const col_scan_8x8[64];
extern std::int16_t const row_scan_8x8[64];
extern std::int16_t const default_scan_16x16[256];
extern std::int16_t const col_scan_16x16[256];
extern std::int16_t const row_scan_16x16[256];
extern std::int16_t const default_scan_32x32[1024];
extern std::uint8_t const b_width_log2_lookup[13];
extern std::uint8_t const b_height_log2_lookup[13];
extern std::uint8_t const num_4x4_blocks_wide_lookup[13];
extern std::uint8_t const num_4x4_blocks_high_lookup[13];
extern std::uint8_t const mi_width_log2_lookup[13];
extern std::uint8_t const num_8x8_blocks_wide_lookup[13];
extern std::uint8_t const mi_height_log2_lookup[13];
extern std::uint8_t const num_8x8_blocks_high_lookup[13];
extern std::uint8_t const size_group_lookup[13];
extern std::uint8_t const tx_mode_to_biggest_tx_size[5];
extern std::uint8_t const subsize_lookup[4][13];
extern std::uint8_t const coefband_4x4[16];
extern std::uint8_t const coefband_8x8plus[1024];
extern std::uint8_t const energy_class[12];
extern std::uint8_t const mode2txfm_map[14];
extern std::uint8_t const pareto_table[128][8];
extern std::uint8_t const kf_partition_probs[16][3];
extern std::uint8_t const kf_y_mode_probs[10][10][9];
extern std::uint8_t const kf_uv_mode_probs[10][9];
extern std::uint8_t const default_partition_probs[16][3];
extern std::uint8_t const default_y_mode_probs[4][9];
extern std::uint8_t const default_uv_mode_probs[10][9];
extern std::uint8_t const default_skip_prob[3];
extern std::uint8_t const default_is_inter_prob[4];
extern std::uint8_t const default_comp_mode_prob[5];
extern std::uint8_t const default_comp_ref_prob[5];
extern std::uint8_t const default_single_ref_prob[5][2];
extern std::uint8_t const default_mv_sign_prob[2];
extern std::uint8_t const default_mv_bits_prob[2][10];
extern std::uint8_t const default_mv_class0_bit_prob[2];
extern std::uint8_t const default_tx_probs[4][2][3];
extern std::uint8_t const default_inter_mode_probs[7][3];
extern std::uint8_t const default_interp_filter_probs[4][2];
extern std::uint8_t const default_mv_joint_probs[3];
extern std::uint8_t const default_mv_class_probs[2][10];
extern std::uint8_t const default_mv_class0_fr_probs[2][2][3];
extern std::uint8_t const default_mv_class0_hp_prob[2];
extern std::uint8_t const default_mv_fr_probs[2][3];
extern std::uint8_t const default_mv_hp_prob[2];
extern std::uint8_t const default_coef_probs[4][2][2][6][6][3];

}
