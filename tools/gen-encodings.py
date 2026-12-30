#!/usr/bin/env python3
"""Writes src/core/EncodingData.{h,cpp}: the names, labels and index tables of
the WHATWG Encoding Standard (https://encoding.spec.whatwg.org/), from its own
encodings.json and indexes.json.

    curl -O https://encoding.spec.whatwg.org/encodings.json
    curl -O https://encoding.spec.whatwg.org/indexes.json
    tools/gen-encodings.py encodings.json indexes.json src/core
"""
import json
import re
import sys

NOTICE = """// Written by tools/gen-encodings.py; do not edit.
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
"""

encodings_path, indexes_path, folder = sys.argv[1:]
groups = json.load(open(encodings_path))
indexes = json.load(open(indexes_path))
encodings = [one for group in groups for one in group["encodings"]]


def identifier(name):
    fixed = {"UTF-16LE": "Utf16Le", "UTF-16BE": "Utf16Be", "x-user-defined": "XUserDefined", "x-mac-cyrillic": "XMacCyrillic"}
    if name in fixed:
        return fixed[name]
    parts = [part for part in re.split(r"[-_]", name) if part]
    out = "".join(part.capitalize() for part in parts)
    return re.sub(r"(\d)(\d*)$", r"\1\2", re.sub(r"(?<=8859)(?=\d)", "_", out))


single = [one for group in groups if "single-byte" in group["heading"] for one in group["encodings"]]


def numbers(values, per_line=16):
    lines = []
    for at in range(0, len(values), per_line):
        lines.append("    " + ", ".join("0x%X" % value if value else "0" for value in values[at:at + per_line]) + ",")
    return "\n".join(lines)


def table_of(one):
    return indexes["iso-8859-8" if one["name"] == "ISO-8859-8-I" else one["name"].lower()]


with open(folder + "/EncodingData.h", "w") as out:
    out.write("#pragma once\n\n" + NOTICE + """
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace sashfold {

// The encodings of the standard; those of one byte a character first.
enum class TextEncoding : std::uint8_t {
""")
    rest = [one for one in encodings if one not in single]
    for one in single + rest:
        out.write("    %s,\n" % identifier(one["name"]))
    out.write("""};

namespace encoding_data {

inline constexpr std::size_t single_byte_encodings = %d;
struct Label {
    std::string_view label;
    TextEncoding encoding;
};
extern std::string_view const names[%d]; // by encoding
extern Label const labels[%d]; // in the order of their letters
// What the bytes from 0x80 up stand for; 0 for nothing.
extern std::uint16_t const single_byte[single_byte_encodings][128];
// The indexes, by pointer; 0 for nothing. Of Big5's code points the ones in
// the second supplementary plane are those from `big5_astral`'s bits.
extern std::uint16_t const big5[%d];
extern std::uint8_t const big5_astral[%d];
extern std::uint16_t const euc_kr[%d];
extern std::uint16_t const gb18030[%d];
extern std::uint16_t const jis0208[%d];
extern std::uint16_t const jis0212[%d];
extern std::uint16_t const iso_2022_jp_katakana[%d];
struct Range {
    std::uint32_t pointer;
    std::uint32_t code_point;
};
extern Range const gb18030_ranges[%d];

}

}
""" % (len(single), len(encodings), sum(len(one["labels"]) for one in encodings), len(indexes["big5"]), (len(indexes["big5"]) + 7) // 8,
        len(indexes["euc-kr"]), len(indexes["gb18030"]), len(indexes["jis0208"]), len(indexes["jis0212"]),
        len(indexes["iso-2022-jp-katakana"]), len(indexes["gb18030-ranges"])))

with open(folder + "/EncodingData.cpp", "w") as out:
    out.write('#include "core/EncodingData.h"\n\n' + NOTICE + "\nnamespace sashfold::encoding_data {\n\n")
    out.write("std::string_view const names[] = {\n" + "".join('    "%s",\n' % one["name"] for one in single + rest) + "};\n\n")
    labels = sorted((label, identifier(one["name"])) for one in encodings for label in one["labels"])
    out.write("Label const labels[] = {\n" + "".join('    { "%s", TextEncoding::%s },\n' % one for one in labels) + "};\n\n")
    out.write("std::uint16_t const single_byte[single_byte_encodings][128] = {\n")
    for one in single:
        out.write("    // %s\n    {\n%s\n    },\n" % (one["name"], numbers([value or 0 for value in table_of(one)])))
    out.write("};\n\n")
    big5 = [value or 0 for value in indexes["big5"]]
    assert all(value < 0x10000 or 0x20000 <= value < 0x30000 for value in big5)
    out.write("std::uint16_t const big5[] = {\n%s\n};\n\n" % numbers([value & 0xFFFF for value in big5]))
    bits = [0] * ((len(big5) + 7) // 8)
    for at, value in enumerate(big5):
        if value >= 0x20000:
            bits[at // 8] |= 1 << (at % 8)
    out.write("std::uint8_t const big5_astral[] = {\n%s\n};\n\n" % numbers(bits, 24))
    for name in ("euc-kr", "gb18030", "jis0208", "jis0212", "iso-2022-jp-katakana"):
        values = [value or 0 for value in indexes[name]]
        assert max(values) < 0x10000
        out.write("std::uint16_t const %s[] = {\n%s\n};\n\n" % (name.replace("-", "_"), numbers(values)))
    out.write("Range const gb18030_ranges[] = {\n" + "".join("    { %d, 0x%X },\n" % tuple(one) for one in indexes["gb18030-ranges"]) + "};\n\n}\n")
