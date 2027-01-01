// libFuzzer harness for a page's bytes before they are text: the first byte
// picks the encoding, and the rest is decoded whole, decoded in two pieces
// (which must come to the same), guessed at, and written back.

#include "core/TextEncoding.h"
#include "html/Encoding.h"
#include "html/EncodingGuess.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>

using namespace sashfold;

extern "C" int LLVMFuzzerTestOneInput(std::uint8_t const* data, std::size_t size)
{
    if (size < 2)
        return 0;
    static constexpr std::string_view labels[] = { "big5", "euc-jp", "euc-kr", "gb18030", "gbk", "iso-2022-jp", "shift_jis", "windows-1252",
        "koi8-r", "x-user-defined", "replacement", "windows-874", "iso-8859-8-i", "macintosh" };
    std::string_view const bytes(reinterpret_cast<char const*>(data) + 2, size - 2);
    (void)html::guess_encoding(bytes, "jp");
    (void)html::decode_document_bytes(bytes);
    std::optional<TextEncoding> const encoding = text_encoding_from_label(labels[data[0] % std::size(labels)]);
    if (!encoding)
        return 0;
    std::u32string whole;
    LegacyDecoder(*encoding).decode(bytes, true, false, whole);
    std::u32string pieces;
    LegacyDecoder decoder(*encoding);
    std::size_t const cut = bytes.empty() ? 0 : data[1] % (bytes.size() + 1);
    decoder.decode(bytes.substr(0, cut), false, false, pieces);
    decoder.decode(bytes.substr(cut), true, false, pieces);
    if (whole != pieces)
        std::abort();
    (void)encode_legacy(whole, *encoding, [](char32_t, std::string& out) { out += '?'; });
    return 0;
}
