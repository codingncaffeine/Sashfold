#pragma once

// Determining the character encoding of a byte stream (spec 13.2.3) plus the
// decoding itself: BOM sniffing, the <meta> prescan, and every encoding of the
// WHATWG Encoding standard (the legacy ones by core/TextEncoding.h).
// windows-1252, the web's true default, is the final fallback.

#include "core/TextEncoding.h"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace sashfold::html {

using Encoding = TextEncoding;

// The charset parameter of a Content-Type, if it has one.
std::optional<std::string> charset_of(std::string_view content_type);

// The encoding a form or an address is written in for a page in this one
// ("get an output encoding"): UTF-8 for UTF-16 and for replacement.
Encoding output_encoding(Encoding encoding);

// Spec "prescan a byte stream to determine its encoding": scans up to the
// first 1024 bytes for <meta charset> / <meta http-equiv=content-type>,
// with the spec's post-rules applied (a 16-bit family label means UTF-8,
// x-user-defined means windows-1252). nullopt when nothing was found.
std::optional<Encoding> prescan_for_encoding(std::string_view bytes);

// What is known of a byte stream besides its bytes.
struct EncodingHints {
    std::string charset; // the one its transport named, Content-Type's; empty for none
    // Whether it came from a web server: a page that is UTF-8 has to say so
    // then, as it has to in every browser. A local file need not.
    bool web = false;
    std::string domain; // the last label of its host ("jp"), for the guess
    // The encoding of the page of the same origin whose frame it is for.
    std::optional<Encoding> parent {};
};

struct SniffedEncoding {
    Encoding encoding;
    std::size_t bom_length = 0; // bytes to strip before decoding
};

// BOM first (it outranks everything), then the transport's charset, then the
// meta prescan, then the page around it. For want of all those: UTF-8 when a
// local stream is valid UTF-8, windows-1252 when one from the web is, and
// else what the bytes look like (html/EncodingGuess.h).
SniffedEncoding sniff_encoding(std::string_view bytes, EncodingHints const& hints = {});

// Decode with errors replaced by U+FFFD (never throws).
std::u32string decode(std::string_view bytes, Encoding encoding);
// The standard's "decode": a byte order mark outranks the encoding given.
std::u32string decode_marked(std::string_view bytes, Encoding fallback);

// UTF-8 text in the encoding a form is sent in, with a character it lacks
// written as a character reference.
std::string encode_for_form(std::string_view utf8, Encoding encoding);

// sniff_encoding + BOM strip + decode, in one call.
std::u32string decode_document_bytes(std::string_view bytes, EncodingHints const& hints = {});

}
