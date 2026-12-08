#pragma once

// The Huffman codebooks of MPEG-1/2 Audio Layer III (ISO/IEC 11172-3 Annex B
// Table 3-B.7), generated into Mp3Data.cpp by tools/gen-mp3-tables.py:
// books 0 to 31 code a pair (x in the high nibble of the value, y in the
// low), and their linbits say how many more bits a 15 carries; books 32
// and 33 are the quadruple tables A and B, whose value holds v, w, x and y
// as its four low bits, v the highest. With them, the synthesis window.

#include <cstdint>

namespace sashfold::media::mp3_data {

struct HuffmanEntry {
    std::uint8_t value;
    std::uint8_t length;
    std::uint32_t code;
};

struct Codebook {
    HuffmanEntry const* entries; // null: the book is not used (0, 4, 14)
    int count;
    int linbits;
    int xlen; // the values run below this (16 for the escape books)
};

extern Codebook const codebooks[34];

// The synthesis filterbank's window D (Table 3-B.3).
extern float const synthesis_window[512];

}
