#include "core/TextEncoding.h"

#include "core/Ascii.h"

#include <algorithm>
#include <iterator>
#include <span>
#include <unordered_map>

namespace sashfold {

namespace data = encoding_data;

namespace {

bool within(int byte, int from, int to) { return byte >= from && byte <= to; }

char32_t big5_at(std::size_t pointer)
{
    if (pointer >= std::size(data::big5) || data::big5[pointer] == 0)
        return 0;
    bool const astral = (data::big5_astral[pointer / 8] >> (pointer % 8)) & 1;
    return static_cast<char32_t>(data::big5[pointer]) + (astral ? 0x20000 : 0);
}

char32_t at(std::span<std::uint16_t const> index, std::size_t pointer) { return pointer < index.size() ? index[pointer] : 0; }

// index gb18030 ranges code point; 0 for none.
char32_t gb18030_range_at(std::uint32_t pointer)
{
    if ((pointer > 39419 && pointer < 189000) || pointer > 1237575)
        return 0;
    if (pointer == 7457)
        return 0xE7C7;
    auto const after = std::upper_bound(std::begin(data::gb18030_ranges), std::end(data::gb18030_ranges), pointer,
        [](std::uint32_t wanted, data::Range const& range) { return wanted < range.pointer; });
    data::Range const& range = *std::prev(after);
    return range.code_point + (pointer - range.pointer);
}

std::uint32_t gb18030_range_pointer(char32_t c)
{
    if (c == 0xE7C7)
        return 7457;
    auto const after = std::upper_bound(std::begin(data::gb18030_ranges), std::end(data::gb18030_ranges), c,
        [](char32_t wanted, data::Range const& range) { return wanted < range.code_point; });
    data::Range const& range = *std::prev(after);
    return range.pointer + (c - range.code_point);
}

// An index the other way around, made when it is first asked: the first
// pointer of each code point. `skip_from` to `skip_to` are left out.
using Pointers = std::unordered_map<char32_t, std::uint32_t>;
template <typename At>
Pointers pointers_of(std::size_t size, At&& code_point_at, std::size_t skip_from = 0, std::size_t skip_to = 0)
{
    Pointers out;
    out.reserve(size);
    for (std::size_t pointer = 0; pointer < size; ++pointer) {
        if (pointer >= skip_from && pointer < skip_to)
            continue;
        if (char32_t const c = code_point_at(pointer))
            out.emplace(c, static_cast<std::uint32_t>(pointer));
    }
    return out;
}

std::optional<std::uint32_t> pointer_in(Pointers const& index, char32_t c)
{
    auto const found = index.find(c);
    return found == index.end() ? std::nullopt : std::optional<std::uint32_t>(found->second);
}

std::optional<std::uint32_t> jis0208_pointer(char32_t c)
{
    static Pointers const index = pointers_of(std::size(data::jis0208), [](std::size_t p) { return at(data::jis0208, p); });
    return pointer_in(index, c);
}

bool is_label_whitespace(char c) { return c == '\t' || c == '\n' || c == '\f' || c == '\r' || c == ' '; }

std::string two(std::uint32_t first, std::uint32_t second)
{
    return { static_cast<char>(static_cast<unsigned char>(first)), static_cast<char>(static_cast<unsigned char>(second)) };
}

// The private-use characters whose two bytes the 2022 revision of GB 18030
// gave to others: written as they were before it.
struct Kept {
    char32_t character;
    std::uint16_t bytes;
};
constexpr Kept gb18030_kept[] = {
    { 0xE78D, 0xA6D9 }, { 0xE78E, 0xA6DA }, { 0xE78F, 0xA6DB }, { 0xE790, 0xA6DC }, { 0xE791, 0xA6DD }, { 0xE792, 0xA6DE },
    { 0xE793, 0xA6DF }, { 0xE794, 0xA6EC }, { 0xE795, 0xA6ED }, { 0xE796, 0xA6F3 }, { 0xE81E, 0xFE59 }, { 0xE826, 0xFE61 },
    { 0xE82B, 0xFE66 }, { 0xE82C, 0xFE67 }, { 0xE832, 0xFE6D }, { 0xE843, 0xFE7E }, { 0xE854, 0xFE90 }, { 0xE864, 0xFEA0 },
};

std::optional<std::string> gb18030_bytes(char32_t c, bool gbk)
{
    if (c == 0xE5E5)
        return std::nullopt;
    if (gbk && c == 0x20AC)
        return "\x80";
    for (Kept const& kept : gb18030_kept) {
        if (kept.character == c)
            return two(kept.bytes >> 8, kept.bytes & 0xFF);
    }
    static Pointers const index = pointers_of(std::size(data::gb18030), [](std::size_t p) { return at(data::gb18030, p); });
    if (std::optional<std::uint32_t> const pointer = pointer_in(index, c)) {
        std::uint32_t const trail = *pointer % 190;
        return two(*pointer / 190 + 0x81, trail + (trail < 0x3F ? 0x40 : 0x41));
    }
    if (gbk)
        return std::nullopt;
    std::uint32_t const pointer = gb18030_range_pointer(c);
    return two(pointer / 12600 + 0x81, pointer % 12600 / 1260 + 0x30) + two(pointer % 1260 / 10 + 0x81, pointer % 10 + 0x30);
}

std::optional<std::string> big5_bytes(char32_t c)
{
    // (The characters of the Hong Kong supplement are read, never written;
    // and six that are there twice are written the second way.)
    static Pointers const index = [] {
        Pointers out = pointers_of(std::size(data::big5), big5_at, 0, (0xA1 - 0x81) * 157);
        for (std::size_t pointer = 0; pointer < std::size(data::big5); ++pointer) {
            char32_t const one = big5_at(pointer);
            if (one == 0x2550 || one == 0x255E || one == 0x2561 || one == 0x256A || one == 0x5341 || one == 0x5345)
                out[one] = static_cast<std::uint32_t>(pointer);
        }
        return out;
    }();
    std::optional<std::uint32_t> const pointer = pointer_in(index, c);
    if (!pointer)
        return std::nullopt;
    std::uint32_t const trail = *pointer % 157;
    return two(*pointer / 157 + 0x81, trail + (trail < 0x3F ? 0x40 : 0x62));
}

std::optional<std::string> shift_jis_bytes(char32_t c)
{
    if (c == 0x80)
        return "\x80";
    if (c == 0xA5)
        return "\\";
    if (c == 0x203E)
        return "~";
    if (c >= 0xFF61 && c <= 0xFF9F)
        return std::string(1, static_cast<char>(static_cast<unsigned char>(c - 0xFF61 + 0xA1)));
    static Pointers const index = pointers_of(std::size(data::jis0208), [](std::size_t p) { return at(data::jis0208, p); }, 8272, 8836);
    std::optional<std::uint32_t> const pointer = pointer_in(index, c == 0x2212 ? U'\uFF0D' : c);
    if (!pointer)
        return std::nullopt;
    std::uint32_t const lead = *pointer / 188;
    std::uint32_t const trail = *pointer % 188;
    return two(lead + (lead < 0x1F ? 0x81 : 0xC1), trail + (trail < 0x3F ? 0x40 : 0x41));
}

std::optional<std::string> euc_jp_bytes(char32_t c)
{
    if (c == 0xA5)
        return "\\";
    if (c == 0x203E)
        return "~";
    if (c >= 0xFF61 && c <= 0xFF9F)
        return two(0x8E, c - 0xFF61 + 0xA1);
    std::optional<std::uint32_t> const pointer = jis0208_pointer(c == 0x2212 ? U'\uFF0D' : c);
    return pointer ? std::optional<std::string>(two(*pointer / 94 + 0xA1, *pointer % 94 + 0xA1)) : std::nullopt;
}

std::optional<std::string> euc_kr_bytes(char32_t c)
{
    static Pointers const index = pointers_of(std::size(data::euc_kr), [](std::size_t p) { return at(data::euc_kr, p); });
    std::optional<std::uint32_t> const pointer = pointer_in(index, c);
    return pointer ? std::optional<std::string>(two(*pointer / 190 + 0x81, *pointer % 190 + 0x41)) : std::nullopt;
}

}

std::optional<TextEncoding> text_encoding_from_label(std::string_view label)
{
    while (!label.empty() && is_label_whitespace(label.front()))
        label.remove_prefix(1);
    while (!label.empty() && is_label_whitespace(label.back()))
        label.remove_suffix(1);
    std::string lowered;
    for (char const c : label)
        lowered += static_cast<char>(to_ascii_lowercase(static_cast<unsigned char>(c)));
    auto const found = std::lower_bound(std::begin(data::labels), std::end(data::labels), std::string_view(lowered),
        [](data::Label const& one, std::string_view wanted) { return one.label < wanted; });
    return found != std::end(data::labels) && found->label == lowered ? std::optional<TextEncoding>(found->encoding) : std::nullopt;
}

std::string_view text_encoding_name(TextEncoding encoding) { return data::names[static_cast<std::size_t>(encoding)]; }

bool LegacyDecoder::decode(std::string_view bytes, bool last, bool fatal, std::u32string& out)
{
    for (std::size_t next = 0;;) {
        int byte = end;
        if (!m_restored.empty()) {
            byte = m_restored.back();
            m_restored.pop_back();
        } else if (next < bytes.size()) {
            byte = static_cast<unsigned char>(bytes[next++]);
        } else if (!last) {
            return true;
        }
        Step const step_taken = step(byte, out);
        if (step_taken == Step::Finished)
            return true;
        if (step_taken == Step::Error) {
            if (fatal) {
                m_restored.clear();
                return false;
            }
            out.push_back(U'\uFFFD');
        }
    }
}

LegacyDecoder::Step LegacyDecoder::step(int byte, std::u32string& out)
{
    if (static_cast<std::size_t>(m_encoding) < data::single_byte_encodings || m_encoding == TextEncoding::XUserDefined) {
        if (byte == end)
            return Step::Finished;
        char32_t const c = byte < 0x80 ? static_cast<char32_t>(byte)
            : m_encoding == TextEncoding::XUserDefined
            ? static_cast<char32_t>(0xF780 + byte - 0x80)
            : static_cast<char32_t>(data::single_byte[static_cast<std::size_t>(m_encoding)][byte - 0x80]);
        if (byte >= 0x80 && c == 0)
            return Step::Error;
        out.push_back(c);
        return Step::Continue;
    }
    switch (m_encoding) {
    case TextEncoding::Gbk:
    case TextEncoding::Gb18030: return gb18030_step(byte, out);
    case TextEncoding::Big5:
    case TextEncoding::EucJp:
    case TextEncoding::ShiftJis:
    case TextEncoding::EucKr: return two_byte_step(byte, out);
    case TextEncoding::Iso2022Jp: return iso_2022_jp_step(byte, out);
    case TextEncoding::Replacement:
        if (byte == end || m_flag)
            return byte == end ? Step::Finished : Step::Continue;
        m_flag = true;
        return Step::Error;
    default: return byte == end ? Step::Finished : Step::Continue;
    }
}

LegacyDecoder::Step LegacyDecoder::gb18030_step(int byte, std::u32string& out)
{
    if (byte == end) {
        bool const unfinished = m_first != 0;
        m_first = m_second = m_third = 0;
        return unfinished ? Step::Error : Step::Finished;
    }
    std::uint8_t const value = static_cast<std::uint8_t>(byte);
    if (m_third != 0) {
        std::uint32_t const pointer = (m_first - 0x81u) * 12600u + (m_second - 0x30u) * 1260u + (m_third - 0x81u) * 10u + (value - 0x30u);
        if (!within(byte, 0x30, 0x39))
            m_restored.insert(m_restored.end(), { value, m_third, m_second });
        m_first = m_second = m_third = 0;
        char32_t const c = within(byte, 0x30, 0x39) ? gb18030_range_at(pointer) : 0;
        if (c == 0)
            return Step::Error;
        out.push_back(c);
        return Step::Continue;
    }
    if (m_second != 0) {
        if (within(byte, 0x81, 0xFE)) {
            m_third = value;
            return Step::Continue;
        }
        m_restored.insert(m_restored.end(), { value, m_second });
        m_first = m_second = 0;
        return Step::Error;
    }
    if (m_first != 0) {
        if (within(byte, 0x30, 0x39)) {
            m_second = value;
            return Step::Continue;
        }
        std::uint8_t const lead = m_first;
        m_first = 0;
        char32_t const c = within(byte, 0x40, 0x7E) || within(byte, 0x80, 0xFE)
            ? at(data::gb18030, static_cast<std::size_t>((lead - 0x81) * 190 + byte - (byte < 0x7F ? 0x40 : 0x41)))
            : 0;
        if (c != 0) {
            out.push_back(c);
            return Step::Continue;
        }
        if (byte < 0x80)
            m_restored.push_back(value);
        return Step::Error;
    }
    if (byte <= 0x80) {
        out.push_back(byte == 0x80 ? U'\u20AC' : static_cast<char32_t>(byte));
        return Step::Continue;
    }
    if (byte == 0xFF)
        return Step::Error;
    m_first = value;
    return Step::Continue;
}

// Big5, EUC-JP, Shift_JIS and EUC-KR: a lead byte, and the one after it.
LegacyDecoder::Step LegacyDecoder::two_byte_step(int byte, std::u32string& out)
{
    int const lead = m_first;
    m_first = 0;
    if (byte == end) {
        m_flag = false;
        return lead != 0 ? Step::Error : Step::Finished;
    }
    std::uint8_t const value = static_cast<std::uint8_t>(byte);
    if (lead == 0) {
        bool leads = false;
        switch (m_encoding) {
        case TextEncoding::EucJp: leads = byte == 0x8E || byte == 0x8F || within(byte, 0xA1, 0xFE); break;
        case TextEncoding::ShiftJis:
            leads = within(byte, 0x81, 0x9F) || within(byte, 0xE0, 0xFC);
            if (byte == 0x80 || within(byte, 0xA1, 0xDF)) {
                out.push_back(byte == 0x80 ? U'\u0080' : static_cast<char32_t>(0xFF61 - 0xA1 + byte));
                return Step::Continue;
            }
            break;
        default: leads = within(byte, 0x81, 0xFE); break;
        }
        if (leads)
            m_first = value;
        else if (byte < 0x80)
            out.push_back(static_cast<char32_t>(byte));
        else
            return Step::Error;
        return Step::Continue;
    }
    char32_t c = 0;
    switch (m_encoding) {
    case TextEncoding::Big5:
        if (within(byte, 0x40, 0x7E) || within(byte, 0xA1, 0xFE)) {
            std::size_t const pointer = static_cast<std::size_t>((lead - 0x81) * 157 + byte - (byte < 0x7F ? 0x40 : 0x62));
            // Four that are two characters each.
            if (pointer == 1133 || pointer == 1135 || pointer == 1164 || pointer == 1166) {
                out.push_back(pointer < 1140 ? U'\u00CA' : U'\u00EA');
                out.push_back(pointer == 1133 || pointer == 1164 ? U'\u0304' : U'\u030C');
                return Step::Continue;
            }
            c = big5_at(pointer);
        }
        break;
    case TextEncoding::EucKr:
        if (within(byte, 0x41, 0xFE))
            c = at(data::euc_kr, static_cast<std::size_t>((lead - 0x81) * 190 + byte - 0x41));
        break;
    case TextEncoding::ShiftJis:
        if (within(byte, 0x40, 0x7E) || within(byte, 0x80, 0xFC)) {
            std::size_t const pointer = static_cast<std::size_t>((lead - (lead < 0xA0 ? 0x81 : 0xC1)) * 188 + byte - (byte < 0x7F ? 0x40 : 0x41));
            c = pointer >= 8836 && pointer <= 10715 ? static_cast<char32_t>(0xE000 - 8836 + pointer) : at(data::jis0208, pointer);
        }
        break;
    default: // EUC-JP
        if (lead == 0x8E && within(byte, 0xA1, 0xDF)) {
            c = static_cast<char32_t>(0xFF61 - 0xA1 + byte);
        } else if (lead == 0x8F && within(byte, 0xA1, 0xFE) && !m_flag) {
            m_flag = true;
            m_first = value;
            return Step::Continue;
        } else if (within(lead, 0xA1, 0xFE) && within(byte, 0xA1, 0xFE)) {
            std::size_t const pointer = static_cast<std::size_t>((lead - 0xA1) * 94 + byte - 0xA1);
            c = m_flag ? at(data::jis0212, pointer) : at(data::jis0208, pointer);
        }
        m_flag = false;
        break;
    }
    if (c != 0) {
        out.push_back(c);
        return Step::Continue;
    }
    if (byte < 0x80)
        m_restored.push_back(value);
    return Step::Error;
}

LegacyDecoder::Step LegacyDecoder::iso_2022_jp_step(int byte, std::u32string& out)
{
    std::uint8_t const value = static_cast<std::uint8_t>(byte == end ? 0 : byte);
    if (m_state == State::EscapeStart) {
        if (byte == 0x24 || byte == 0x28) {
            m_first = value;
            m_state = State::Escape;
            return Step::Continue;
        }
        if (byte != end)
            m_restored.push_back(value);
        m_flag = false;
        m_state = m_output_state;
        return Step::Error;
    }
    if (m_state == State::Escape) {
        std::uint8_t const lead = m_first;
        m_first = 0;
        std::optional<State> state;
        if (lead == 0x28 && byte == 0x42)
            state = State::Ascii;
        else if (lead == 0x28 && byte == 0x4A)
            state = State::Roman;
        else if (lead == 0x28 && byte == 0x49)
            state = State::Katakana;
        else if (lead == 0x24 && (byte == 0x40 || byte == 0x42))
            state = State::Lead;
        if (state) {
            m_state = m_output_state = *state;
            bool const output = m_flag;
            m_flag = true;
            return output ? Step::Error : Step::Continue;
        }
        if (byte != end)
            m_restored.push_back(value);
        m_restored.push_back(lead);
        m_flag = false;
        m_state = m_output_state;
        return Step::Error;
    }
    bool const trail = m_state == State::Trail;
    if (byte == 0x1B) {
        m_state = State::EscapeStart;
        return trail ? Step::Error : Step::Continue;
    }
    if (trail) {
        m_state = State::Lead;
        char32_t const c = within(byte, 0x21, 0x7E) ? at(data::jis0208, static_cast<std::size_t>((m_first - 0x21) * 94 + byte - 0x21)) : 0;
        if (c == 0)
            return Step::Error;
        out.push_back(c);
        return Step::Continue;
    }
    if (byte == end)
        return Step::Finished;
    m_flag = false;
    if (m_state == State::Lead) {
        if (!within(byte, 0x21, 0x7E))
            return Step::Error;
        m_first = value;
        m_state = State::Trail;
        return Step::Continue;
    }
    if (m_state == State::Katakana) {
        if (!within(byte, 0x21, 0x5F))
            return Step::Error;
        out.push_back(static_cast<char32_t>(0xFF61 - 0x21 + byte));
        return Step::Continue;
    }
    if (byte >= 0x80 || byte == 0x0E || byte == 0x0F)
        return Step::Error;
    bool const roman = m_state == State::Roman;
    out.push_back(roman && byte == 0x5C ? U'\u00A5' : roman && byte == 0x7E ? U'\u203E' : static_cast<char32_t>(byte));
    return Step::Continue;
}

std::optional<std::string> iso_2022_jp_pair(char32_t c)
{
    if (c == 0x2212)
        c = 0xFF0D;
    if (c >= 0xFF61 && c <= 0xFF9F)
        c = data::iso_2022_jp_katakana[c - 0xFF61];
    std::optional<std::uint32_t> const pointer = jis0208_pointer(c);
    return pointer ? std::optional<std::string>(two(*pointer / 94 + 0x21, *pointer % 94 + 0x21)) : std::nullopt;
}

std::optional<std::string> legacy_bytes(char32_t c, TextEncoding encoding)
{
    if (c < 0x80)
        return std::string(1, static_cast<char>(c));
    if (static_cast<std::size_t>(encoding) < data::single_byte_encodings) {
        auto const& table = data::single_byte[static_cast<std::size_t>(encoding)];
        auto const found = c <= 0xFFFF ? std::find(std::begin(table), std::end(table), static_cast<std::uint16_t>(c)) : std::end(table);
        if (found == std::end(table))
            return std::nullopt;
        return std::string(1, static_cast<char>(static_cast<unsigned char>(0x80 + (found - std::begin(table)))));
    }
    switch (encoding) {
    case TextEncoding::Gbk: return gb18030_bytes(c, true);
    case TextEncoding::Gb18030: return gb18030_bytes(c, false);
    case TextEncoding::Big5: return big5_bytes(c);
    case TextEncoding::EucJp: return euc_jp_bytes(c);
    case TextEncoding::ShiftJis: return shift_jis_bytes(c);
    case TextEncoding::EucKr: return euc_kr_bytes(c);
    case TextEncoding::XUserDefined:
        if (c >= 0xF780 && c <= 0xF7FF)
            return std::string(1, static_cast<char>(static_cast<unsigned char>(c - 0xF780 + 0x80)));
        return std::nullopt;
    default: return std::nullopt;
    }
}

}
