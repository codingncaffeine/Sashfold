#pragma once

// The Vorbis I specification's floor1_inverse_dB_table (§10.1): a floor
// curve's value, 0 to 255, as the amplitude it scales the spectrum by.
// Generated into VorbisData.cpp by tools/gen-vorbis-tables.py.

namespace sashfold::media::vorbis_data {

extern float const floor1_inverse_db[256];

}
