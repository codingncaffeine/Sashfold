#pragma once

// Written by tools/gen-encodings.py; do not edit.
//
// The tables are those of the WHATWG Encoding Standard, which its license puts
// under the BSD 3-Clause License where they are part of source code:
// Copyright (c) WHATWG (Apple, Google, Mozilla, Microsoft). All rights reserved.
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are met:
// 1. Redistributions of source code must retain the above copyright notice,
//    this list of conditions and the following disclaimer.
// 2. Redistributions in binary form must reproduce the above copyright notice,
//    this list of conditions and the following disclaimer in the documentation
//    and/or other materials provided with the distribution.
// 3. Neither the name of the copyright holder nor the names of its contributors
//    may be used to endorse or promote products derived from this software
//    without specific prior written permission.
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
// AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
// IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
// DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
// FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
// DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
// SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
// CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
// OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
// OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace sashfold {

// The encodings of the standard; those of one byte a character first.
enum class TextEncoding : std::uint8_t {
    Ibm866,
    Iso8859_2,
    Iso8859_3,
    Iso8859_4,
    Iso8859_5,
    Iso8859_6,
    Iso8859_7,
    Iso8859_8,
    Iso8859_8I,
    Iso8859_10,
    Iso8859_13,
    Iso8859_14,
    Iso8859_15,
    Iso8859_16,
    Koi8R,
    Koi8U,
    Macintosh,
    Windows874,
    Windows1250,
    Windows1251,
    Windows1252,
    Windows1253,
    Windows1254,
    Windows1255,
    Windows1256,
    Windows1257,
    Windows1258,
    XMacCyrillic,
    Utf8,
    Gbk,
    Gb18030,
    Big5,
    EucJp,
    Iso2022Jp,
    ShiftJis,
    EucKr,
    Replacement,
    Utf16Be,
    Utf16Le,
    XUserDefined,
};

namespace encoding_data {

inline constexpr std::size_t single_byte_encodings = 28;
struct Label {
    std::string_view label;
    TextEncoding encoding;
};
extern std::string_view const names[40]; // by encoding
extern Label const labels[228]; // in the order of their letters
// What the bytes from 0x80 up stand for; 0 for nothing.
extern std::uint16_t const single_byte[single_byte_encodings][128];
// The indexes, by pointer; 0 for nothing. Of Big5's code points the ones in
// the second supplementary plane are those from `big5_astral`'s bits.
extern std::uint16_t const big5[19782];
extern std::uint8_t const big5_astral[2473];
extern std::uint16_t const euc_kr[23940];
extern std::uint16_t const gb18030[23940];
extern std::uint16_t const jis0208[11280];
extern std::uint16_t const jis0212[8836];
extern std::uint16_t const iso_2022_jp_katakana[63];
struct Range {
    std::uint32_t pointer;
    std::uint32_t code_point;
};
extern Range const gb18030_ranges[207];

}

}
