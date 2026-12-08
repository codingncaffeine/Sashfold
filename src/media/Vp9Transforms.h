#pragma once

// VP9's one-dimensional inverse transforms (specification section 8.7.1),
// generated into Vp9Transforms.cpp by tools/gen-vp9-transforms.py. Each
// reads its points from `in` and writes them to `out`, which may be the
// same array.

#include <cstdint>

namespace sashfold::media::vp9 {

void inverse_dct4(std::int32_t const* in, std::int32_t* out);
void inverse_dct8(std::int32_t const* in, std::int32_t* out);
void inverse_dct16(std::int32_t const* in, std::int32_t* out);
void inverse_dct32(std::int32_t const* in, std::int32_t* out);
void inverse_adst4(std::int32_t const* in, std::int32_t* out);
void inverse_adst8(std::int32_t const* in, std::int32_t* out);
void inverse_adst16(std::int32_t const* in, std::int32_t* out);

}
