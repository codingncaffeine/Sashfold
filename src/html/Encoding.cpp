#include "html/Encoding.h"

#include "core/Unicode.h"
#include "html/EncodingGuess.h"

#include <algorithm>
#include <vector>

namespace sashfold::html {

namespace {

bool is_ascii_whitespace_byte(unsigned char byte)
{
    return byte == 0x09 || byte == 0x0A || byte == 0x0C || byte == 0x0D || byte == 0x20;
}

char to_lower_byte(unsigned char byte)
{
    return static_cast<char>(byte >= 'A' && byte <= 'Z' ? byte + 0x20 : byte);
}

// The prescan's "get an attribute". Returns false when there is no further
// attribute; leaves `position` on the byte that ended the scan.
bool prescan_get_attribute(std::string_view bytes, std::size_t& position,
    std::string& name, std::string& value)
{
    name.clear();
    value.clear();

    while (position < bytes.size()
        && (is_ascii_whitespace_byte(static_cast<unsigned char>(bytes[position])) || bytes[position] == '/'))
        ++position;
    if (position >= bytes.size() || bytes[position] == '>')
        return false;

    // Attribute name.
    while (position < bytes.size()) {
        char const byte = bytes[position];
        if (byte == '=' && !name.empty()) {
            ++position;
            break;
        }
        if (is_ascii_whitespace_byte(static_cast<unsigned char>(byte))) {
            // Spaces between name and a possible "=".
            while (position < bytes.size()
                && is_ascii_whitespace_byte(static_cast<unsigned char>(bytes[position])))
                ++position;
            if (position >= bytes.size() || bytes[position] != '=')
                return true; // value-less attribute
            ++position;
            break;
        }
        if (byte == '/' || byte == '>')
            return true; // value-less attribute
        name += to_lower_byte(static_cast<unsigned char>(byte));
        ++position;
    }
    if (position >= bytes.size())
        return true;

    while (position < bytes.size()
        && is_ascii_whitespace_byte(static_cast<unsigned char>(bytes[position])))
        ++position;
    if (position >= bytes.size())
        return true;

    // Attribute value.
    if (bytes[position] == '"' || bytes[position] == '\'') {
        char const quote = bytes[position++];
        while (position < bytes.size()) {
            char const byte = bytes[position++];
            if (byte == quote)
                return true;
            value += to_lower_byte(static_cast<unsigned char>(byte));
        }
        return true; // unterminated: processing will stop at the 1024-byte cap anyway
    }
    while (position < bytes.size()) {
        char const byte = bytes[position];
        if (is_ascii_whitespace_byte(static_cast<unsigned char>(byte)) || byte == '>')
            return true;
        value += to_lower_byte(static_cast<unsigned char>(byte));
        ++position;
    }
    return true;
}

// Spec "algorithm for extracting a character encoding from a meta element":
// finds charset=... inside a content="text/html; charset=..." style value.
std::optional<std::string> extract_charset_from_content(std::string_view content)
{
    std::size_t search = 0;
    while (true) {
        std::size_t const found = content.find("charset", search);
        if (found == std::string_view::npos)
            return std::nullopt;
        std::size_t position = found + 7;
        while (position < content.size()
            && is_ascii_whitespace_byte(static_cast<unsigned char>(content[position])))
            ++position;
        if (position >= content.size() || content[position] != '=') {
            search = position;
            continue;
        }
        ++position;
        while (position < content.size()
            && is_ascii_whitespace_byte(static_cast<unsigned char>(content[position])))
            ++position;
        if (position >= content.size())
            return std::nullopt;
        if (content[position] == '"' || content[position] == '\'') {
            char const quote = content[position++];
            std::size_t const end = content.find(quote, position);
            if (end == std::string_view::npos)
                return std::nullopt;
            return std::string(content.substr(position, end - position));
        }
        std::size_t end = position;
        while (end < content.size()
            && !is_ascii_whitespace_byte(static_cast<unsigned char>(content[end]))
            && content[end] != ';')
            ++end;
        return std::string(content.substr(position, end - position));
    }
}

bool starts_with_ci(std::string_view bytes, std::size_t position, std::string_view lowercase_needle)
{
    if (position + lowercase_needle.size() > bytes.size())
        return false;
    for (std::size_t i = 0; i < lowercase_needle.size(); ++i) {
        if (to_lower_byte(static_cast<unsigned char>(bytes[position + i])) != lowercase_needle[i])
            return false;
    }
    return true;
}

bool is_valid_utf8(std::string_view bytes)
{
    std::size_t i = 0;
    while (i < bytes.size()) {
        unsigned char const lead = static_cast<unsigned char>(bytes[i]);
        int continuations = 0;
        char32_t code_point = 0;
        char32_t minimum = 0;
        if (lead < 0x80) {
            ++i;
            continue;
        }
        if ((lead & 0xE0) == 0xC0) {
            continuations = 1;
            code_point = lead & 0x1Fu;
            minimum = 0x80;
        } else if ((lead & 0xF0) == 0xE0) {
            continuations = 2;
            code_point = lead & 0x0Fu;
            minimum = 0x800;
        } else if ((lead & 0xF8) == 0xF0) {
            continuations = 3;
            code_point = lead & 0x07u;
            minimum = 0x10000;
        } else {
            return false;
        }
        if (i + static_cast<std::size_t>(continuations) >= bytes.size())
            return false;
        for (int k = 1; k <= continuations; ++k) {
            unsigned char const byte = static_cast<unsigned char>(bytes[i + static_cast<std::size_t>(k)]);
            if ((byte & 0xC0) != 0x80)
                return false;
            code_point = (code_point << 6) | (byte & 0x3Fu);
        }
        if (code_point < minimum || code_point > 0x10FFFF
            || (code_point >= 0xD800 && code_point <= 0xDFFF))
            return false;
        i += 1 + static_cast<std::size_t>(continuations);
    }
    return true;
}

std::u32string decode_utf16(std::string_view bytes, bool big_endian)
{
    std::u32string out;
    out.reserve(bytes.size() / 2);
    std::size_t const pairs = bytes.size() / 2;
    std::size_t i = 0;
    while (i < pairs) {
        unsigned char const first = static_cast<unsigned char>(bytes[2 * i]);
        unsigned char const second = static_cast<unsigned char>(bytes[2 * i + 1]);
        char32_t unit = big_endian ? (static_cast<char32_t>(first) << 8) | second
                                   : (static_cast<char32_t>(second) << 8) | first;
        ++i;
        if (unit >= 0xD800 && unit <= 0xDBFF) {
            if (i < pairs) {
                unsigned char const third = static_cast<unsigned char>(bytes[2 * i]);
                unsigned char const fourth = static_cast<unsigned char>(bytes[2 * i + 1]);
                char32_t const low = big_endian ? (static_cast<char32_t>(third) << 8) | fourth
                                                : (static_cast<char32_t>(fourth) << 8) | third;
                if (low >= 0xDC00 && low <= 0xDFFF) {
                    ++i;
                    out.push_back(0x10000 + ((unit - 0xD800) << 10) + (low - 0xDC00));
                    continue;
                }
            }
            out.push_back(replacement_character);
            continue;
        }
        if (unit >= 0xDC00 && unit <= 0xDFFF) {
            out.push_back(replacement_character);
            continue;
        }
        out.push_back(unit);
    }
    if (bytes.size() % 2 != 0)
        out.push_back(replacement_character);
    return out;
}

} // namespace

// The charset parameter of a MIME type, if it has one.
std::optional<std::string> charset_of(std::string_view content_type)
{
    std::size_t at = 0;
    while ((at = content_type.find(';', at)) != std::string_view::npos) {
        ++at;
        while (at < content_type.size() && (content_type[at] == ' ' || content_type[at] == '\t'))
            ++at;
        std::size_t const equals = content_type.find('=', at);
        if (equals == std::string_view::npos)
            return std::nullopt;
        std::string name(content_type.substr(at, equals - at));
        for (char& c : name)
            c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
        std::size_t const end = content_type.find(';', equals);
        std::string_view value = content_type.substr(equals + 1, end == std::string_view::npos ? std::string_view::npos : end - equals - 1);
        if (!value.empty() && value.front() == '"' && value.size() >= 2 && value.back() == '"')
            value = value.substr(1, value.size() - 2);
        if (name == "charset")
            return std::string(value);
    }
    return std::nullopt;
}

Encoding output_encoding(Encoding encoding)
{
    return encoding == Encoding::Replacement || encoding == Encoding::Utf16Be || encoding == Encoding::Utf16Le ? Encoding::Utf8 : encoding;
}

std::string encode_for_form(std::string_view utf8, Encoding encoding)
{
    if (output_encoding(encoding) == Encoding::Utf8)
        return std::string(utf8);
    return encode_legacy(decode_utf8(utf8), encoding, [](char32_t missing, std::string& out) {
        out += "&#" + std::to_string(static_cast<std::uint32_t>(missing)) + ";";
    });
}

// The prescan over all the bytes given. `past_text`: what a script, a style
// sheet or a title holds is no markup, and passed over.
static std::optional<Encoding> scan_for_encoding(std::string_view bytes, bool past_text)
{
    std::size_t position = 0;
    while (position < bytes.size()) {
        if (starts_with_ci(bytes, position, "<!--")) {
            std::size_t const end = bytes.find("-->", position + 4);
            if (end == std::string_view::npos)
                return std::nullopt;
            position = end + 3;
            continue;
        }
        if (starts_with_ci(bytes, position, "<meta")
            && position + 5 < bytes.size()
            && (is_ascii_whitespace_byte(static_cast<unsigned char>(bytes[position + 5]))
                || bytes[position + 5] == '/')) {
            position += 5;
            bool got_pragma = false;
            std::optional<bool> need_pragma;
            std::optional<Encoding> charset;
            std::string name;
            std::string value;
            std::vector<std::string> seen;
            while (prescan_get_attribute(bytes, position, name, value)) {
                if (name.empty())
                    continue;
                if (std::find(seen.begin(), seen.end(), name) != seen.end())
                    continue;
                seen.push_back(name);
                if (name == "http-equiv") {
                    if (value == "content-type")
                        got_pragma = true;
                } else if (name == "content") {
                    if (!charset) {
                        if (std::optional<std::string> extracted = extract_charset_from_content(value)) {
                            charset = text_encoding_from_label(*extracted);
                            if (charset)
                                need_pragma = true;
                        }
                    }
                } else if (name == "charset") {
                    charset = text_encoding_from_label(value);
                    need_pragma = false;
                }
            }
            if (!need_pragma || (*need_pragma && !got_pragma) || !charset) {
                ++position;
                continue;
            }
            if (*charset == Encoding::Utf16Le || *charset == Encoding::Utf16Be)
                return Encoding::Utf8; // a 16-bit family label in ASCII-compatible bytes
            if (*charset == Encoding::XUserDefined)
                return Encoding::Windows1252;
            return charset;
        }
        if (position + 1 < bytes.size() && bytes[position] == '<'
            && (((bytes[position + 1] | 0x20) >= 'a' && (bytes[position + 1] | 0x20) <= 'z')
                || (bytes[position + 1] == '/' && position + 2 < bytes.size()
                    && (bytes[position + 2] | 0x20) >= 'a' && (bytes[position + 2] | 0x20) <= 'z'))) {
            // A tag: skip to the first whitespace or ">", then drain attributes.
            std::string tag;
            while (position < bytes.size()
                && !is_ascii_whitespace_byte(static_cast<unsigned char>(bytes[position]))
                && bytes[position] != '>')
                tag += to_lower_byte(static_cast<unsigned char>(bytes[position++]));
            std::string name;
            std::string value;
            while (prescan_get_attribute(bytes, position, name, value)) { }
            ++position;
            if (past_text && (tag == "<script" || tag == "<style" || tag == "<title" || tag == "<textarea" || tag == "<noscript")) {
                std::string const closing = "</" + tag.substr(1);
                while (position < bytes.size() && !starts_with_ci(bytes, position, closing))
                    ++position;
            }
            continue;
        }
        if (position + 1 < bytes.size() && bytes[position] == '<'
            && (bytes[position + 1] == '!' || bytes[position + 1] == '/' || bytes[position + 1] == '?')) {
            std::size_t const end = bytes.find('>', position + 2);
            if (end == std::string_view::npos)
                return std::nullopt;
            position = end + 1;
            continue;
        }
        ++position;
    }
    return std::nullopt;
}

std::optional<Encoding> prescan_for_encoding(std::string_view bytes)
{
    return scan_for_encoding(bytes.substr(0, 1024), false);
}

// The encoding a byte order mark says, and its length; no length for none.
static SniffedEncoding marked_encoding(std::string_view bytes)
{
    if (bytes.starts_with("\xEF\xBB\xBF"))
        return { Encoding::Utf8, 3 };
    if (bytes.starts_with("\xFE\xFF"))
        return { Encoding::Utf16Be, 2 };
    if (bytes.starts_with("\xFF\xFE"))
        return { Encoding::Utf16Le, 2 };
    return { Encoding::Utf8, 0 };
}

SniffedEncoding sniff_encoding(std::string_view bytes, EncodingHints const& hints)
{
    if (SniffedEncoding const marked = marked_encoding(bytes); marked.bom_length != 0)
        return marked;
    if (std::optional<Encoding> const named = text_encoding_from_label(hints.charset))
        return { *named, 0 };
    if (std::optional<Encoding> prescanned = prescan_for_encoding(bytes))
        return { *prescanned, 0 };
    // A meta element further down changes the encoding when the parser comes
    // to it ("change the encoding"); all the bytes are here, so it is found now.
    if (std::optional<Encoding> const later = scan_for_encoding(bytes, true))
        return { *later, 0 };
    if (hints.parent)
        return { *hints.parent, 0 };
    if (is_valid_utf8(bytes))
        return { hints.web ? Encoding::Windows1252 : Encoding::Utf8, 0 };
    return { guess_encoding(bytes, hints.domain), 0 };
}

std::u32string decode_marked(std::string_view bytes, Encoding fallback)
{
    SniffedEncoding const marked = marked_encoding(bytes);
    return decode(bytes.substr(marked.bom_length), marked.bom_length != 0 ? marked.encoding : fallback);
}

std::u32string decode(std::string_view bytes, Encoding encoding)
{
    switch (encoding) {
    case Encoding::Utf8:
        return decode_utf8(bytes);
    case Encoding::Utf16Le:
        return decode_utf16(bytes, false);
    case Encoding::Utf16Be:
        return decode_utf16(bytes, true);
    default: {
        std::u32string out;
        out.reserve(bytes.size());
        LegacyDecoder(encoding).decode(bytes, true, false, out);
        return out;
    }
    }
}

std::u32string decode_document_bytes(std::string_view bytes, EncodingHints const& hints)
{
    SniffedEncoding const sniffed = sniff_encoding(bytes, hints);
    return decode(bytes.substr(sniffed.bom_length), sniffed.encoding);
}

}
