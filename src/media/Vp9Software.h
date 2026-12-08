#pragma once

// VP9 decoded on the processor (media/Vp9Software.cpp and the
// Vp9Software*.cpp stages): what Vp9Accelerator::open gives where the
// machine has no hardware decoder for the stream, or when asked for
// VideoApi::Software. Every profile: 8, 10 and 12 bits, 4:2:0, 4:2:2,
// 4:4:0 and 4:4:4.

#include "media/Vp9Accelerator.h"

#include <memory>

namespace sashfold::media {

// The largest picture taken: level 6.2's, 8192x4352 (35,651,584 samples).
constexpr long long vp9_max_frame_pixels = 35651584;

// A picture with more samples than `max_pixels` is refused (a fuzzer's
// harness passes a small bound to keep its memory low). `threads`: how
// many decode each picture; 0 for SASHFOLD_VP9_THREADS or the machine's
// cores.
std::unique_ptr<Vp9Accelerator> open_software_vp9(long long max_pixels = vp9_max_frame_pixels, int threads = 0);

}
