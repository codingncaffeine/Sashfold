#pragma once

// The legacy encodings of the WHATWG Encoding Standard, read and written:
// what pages were written in before UTF-8, and what a form or an address on
// such a page is sent in. (UTF-8 and UTF-16 are read by core/Unicode.h and
// html/Encoding.h; asked for one of them, these answer nothing.)

#include "core/EncodingData.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold {

// "Get an encoding": by a label, whatever its letters' case and the
// whitespace around it.
std::optional<TextEncoding> text_encoding_from_label(std::string_view label);
std::string_view text_encoding_name(TextEncoding encoding);

// One encoding's decoder, given its bytes in as many pieces as they come in.
class LegacyDecoder {
public:
    explicit LegacyDecoder(TextEncoding encoding)
        : m_encoding(encoding)
    {
    }

    // `last`: nothing follows, and a character left unfinished is an error.
    // An error is U+FFFD, or for a `fatal` decoder the end: false.
    bool decode(std::string_view bytes, bool last, bool fatal, std::u32string& out);
    void reset() { *this = LegacyDecoder(m_encoding); }

private:
    enum class Step : std::uint8_t { Continue, Error, Finished };
    enum class State : std::uint8_t { Ascii, Roman, Katakana, Lead, Trail, EscapeStart, Escape };
    static constexpr int end = -1;
    Step step(int byte, std::u32string& out);
    Step gb18030_step(int byte, std::u32string& out);
    Step two_byte_step(int byte, std::u32string& out);
    Step iso_2022_jp_step(int byte, std::u32string& out);

    TextEncoding m_encoding;
    std::uint8_t m_first = 0;
    std::uint8_t m_second = 0;
    std::uint8_t m_third = 0;
    bool m_flag = false; // EUC-JP's jis0212, ISO-2022-JP's output, replacement's error returned
    State m_state = State::Ascii;
    State m_output_state = State::Ascii;
    std::vector<std::uint8_t> m_restored; // bytes to be read again, the next one last
};

// The text's bytes in a legacy encoding. A character it has no bytes for is
// handed to `missing` with what has been written so far.
template <typename Missing>
std::string encode_legacy(std::u32string_view text, TextEncoding encoding, Missing&& missing);

// The bytes of one character, for the encodings that keep no state (all but
// ISO-2022-JP); nothing when it has none there.
std::optional<std::string> legacy_bytes(char32_t character, TextEncoding encoding);
// The two bytes of ISO-2022-JP's jis0208 for a character, from 0x21 up.
std::optional<std::string> iso_2022_jp_pair(char32_t character);

template <typename Missing>
std::string encode_legacy(std::u32string_view text, TextEncoding encoding, Missing&& missing)
{
    std::string out;
    if (encoding != TextEncoding::Iso2022Jp) {
        for (char32_t const c : text) {
            if (std::optional<std::string> const bytes = legacy_bytes(c, encoding))
                out += *bytes;
            else
                missing(c, out);
        }
        return out;
    }
    enum class Mode : std::uint8_t { Ascii, Roman, Jis };
    Mode mode = Mode::Ascii;
    auto const enter = [&](Mode wanted) {
        if (mode != wanted)
            out += wanted == Mode::Ascii ? "\x1B(B" : wanted == Mode::Roman ? "\x1B(J" : "\x1B$B";
        mode = wanted;
    };
    for (char32_t const c : text) {
        if (mode != Mode::Jis && (c == 0x0E || c == 0x0F || c == 0x1B)) {
            missing(U'\uFFFD', out); // (never the character itself, which could end the encoding's own marks)
        } else if (c < 0x80) {
            if (mode != Mode::Roman || c == U'\\' || c == U'~')
                enter(Mode::Ascii);
            if (c == 0x0E || c == 0x0F || c == 0x1B)
                missing(U'\uFFFD', out);
            else
                out += static_cast<char>(c);
        } else if (c == 0xA5 || c == 0x203E) {
            enter(Mode::Roman);
            out += c == 0xA5 ? '\\' : '~';
        } else if (std::optional<std::string> const pair = iso_2022_jp_pair(c)) {
            enter(Mode::Jis);
            out += *pair;
        } else {
            if (mode == Mode::Jis)
                enter(Mode::Ascii);
            missing(c, out);
        }
    }
    enter(Mode::Ascii);
    return out;
}

}
