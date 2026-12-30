#pragma once

// What a page that says nothing about its encoding is written in (the
// encoding sniffing algorithm's step for "frequency analysis or some other
// algorithm"). Read from the bytes: which encodings they are possible in at
// all, and in which of those they make words of a language.

#include "core/TextEncoding.h"

#include <string_view>

namespace sashfold::html {

// `domain`: the last label of the host the page came from ("ru"), or nothing;
// it settles what the bytes leave open. Bytes that are all ASCII are
// windows-1252. Never UTF-8: whoever may guess that asks before.
TextEncoding guess_encoding(std::string_view bytes, std::string_view domain);

}
