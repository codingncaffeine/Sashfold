#include "css/CounterStyles.h"

#include "core/Ascii.h"
#include "core/Unicode.h"
#include "css/FontFeatures.h"
#include "css/LengthMath.h"
#include "css/Parser.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <mutex>
#include <string>

namespace sashfold::css {

namespace {

using Algorithm = CounterStyle::Algorithm;

std::string lowercased(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (char const c : text)
        out += static_cast<char>(to_ascii_lowercase(static_cast<unsigned char>(c)));
    return out;
}

std::string utf8_of(char32_t code_point)
{
    std::string out;
    append_utf8(out, code_point);
    return out;
}

// How many characters a reader counts in a text, near enough for padding:
// its code points, the marks that sit on another left out.
std::size_t characters_in(std::string_view text)
{
    std::size_t count = 0;
    for (char32_t const c : decode_utf8(text)) {
        bool const mark = (c >= 0x0300 && c <= 0x036F) || (c >= 0x1AB0 && c <= 0x1AFF) || (c >= 0x1DC0 && c <= 0x1DFF)
            || (c >= 0x20D0 && c <= 0x20FF) || (c >= 0xFE00 && c <= 0xFE0F) || (c >= 0xFE20 && c <= 0xFE2F) || c == 0x200D;
        if (!mark)
            ++count;
    }
    return count;
}

// Past this many symbols a value is written by the fallback style: one
// symbol to a value in a symbolic style is a megabyte of marker for the
// millionth item (§3.1.4 lets an engine stop at sixty or more).
constexpr std::size_t symbol_limit = 120;

std::string decimal_text(long long value)
{
    return std::to_string(value);
}

// §7.1, the longhand East Asian styles, in their extended form (the
// limited form's range, -9999 to 9999, written the same way): the number in
// groups of four digits, each digit with the marker of its place in the
// group and each group with its own marker.
struct Longhand {
    char32_t digits[10];
    char32_t places[3]; // ten, hundred, thousand
    std::u32string_view groups[3]; // ten thousand, a hundred million, a million million
    enum class Kind : std::uint8_t { Chinese, Japanese, Korean };
    Kind kind;
    bool informal;
};

Longhand const* longhand_of(Algorithm algorithm)
{
    static constexpr Longhand simp_informal { { 0x96F6, 0x4E00, 0x4E8C, 0x4E09, 0x56DB, 0x4E94, 0x516D, 0x4E03, 0x516B, 0x4E5D },
        { 0x5341, 0x767E, 0x5343 }, { U"\x4E07", U"\x4EBF", U"\x4E07\x4EBF" }, Longhand::Kind::Chinese, true };
    static constexpr Longhand simp_formal { { 0x96F6, 0x58F9, 0x8D30, 0x53C1, 0x8086, 0x4F0D, 0x9646, 0x67D2, 0x634C, 0x7396 },
        { 0x62FE, 0x4F70, 0x4EDF }, { U"\x4E07", U"\x4EBF", U"\x4E07\x4EBF" }, Longhand::Kind::Chinese, false };
    static constexpr Longhand trad_informal { { 0x96F6, 0x4E00, 0x4E8C, 0x4E09, 0x56DB, 0x4E94, 0x516D, 0x4E03, 0x516B, 0x4E5D },
        { 0x5341, 0x767E, 0x5343 }, { U"\x842C", U"\x5104", U"\x5146" }, Longhand::Kind::Chinese, true };
    static constexpr Longhand trad_formal { { 0x96F6, 0x58F9, 0x8CB3, 0x53C3, 0x8086, 0x4F0D, 0x9678, 0x67D2, 0x634C, 0x7396 },
        { 0x62FE, 0x4F70, 0x4EDF }, { U"\x842C", U"\x5104", U"\x5146" }, Longhand::Kind::Chinese, false };
    static constexpr Longhand japanese_informal { { 0x3007, 0x4E00, 0x4E8C, 0x4E09, 0x56DB, 0x4E94, 0x516D, 0x4E03, 0x516B, 0x4E5D },
        { 0x5341, 0x767E, 0x5343 }, { U"\x4E07", U"\x5104", U"\x5146" }, Longhand::Kind::Japanese, true };
    static constexpr Longhand japanese_formal { { 0x96F6, 0x58F1, 0x5F10, 0x53C2, 0x56DB, 0x4F0D, 0x516D, 0x4E03, 0x516B, 0x4E5D },
        { 0x62FE, 0x767E, 0x9621 }, { U"\x842C", U"\x5104", U"\x5146" }, Longhand::Kind::Japanese, false };
    static constexpr Longhand hangul_formal { { 0xC601, 0xC77C, 0xC774, 0xC0BC, 0xC0AC, 0xC624, 0xC721, 0xCE60, 0xD314, 0xAD6C },
        { 0xC2ED, 0xBC31, 0xCC9C }, { U"\xB9CC", U"\xC5B5", U"\xC870" }, Longhand::Kind::Korean, false };
    static constexpr Longhand hanja_informal { { 0x96F6, 0x4E00, 0x4E8C, 0x4E09, 0x56DB, 0x4E94, 0x516D, 0x4E03, 0x516B, 0x4E5D },
        { 0x5341, 0x767E, 0x5343 }, { U"\x842C", U"\x5104", U"\x5146" }, Longhand::Kind::Korean, true };
    static constexpr Longhand hanja_formal { { 0x96F6, 0x58F9, 0x8CB3, 0x53C3, 0x56DB, 0x4E94, 0x516D, 0x4E03, 0x516B, 0x4E5D },
        { 0x62FE, 0x767E, 0x4EDF }, { U"\x842C", U"\x5104", U"\x5146" }, Longhand::Kind::Korean, false };
    switch (algorithm) {
    case Algorithm::SimpChineseInformal: return &simp_informal;
    case Algorithm::SimpChineseFormal: return &simp_formal;
    case Algorithm::TradChineseInformal: return &trad_informal;
    case Algorithm::TradChineseFormal: return &trad_formal;
    case Algorithm::JapaneseInformal: return &japanese_informal;
    case Algorithm::JapaneseFormal: return &japanese_formal;
    case Algorithm::KoreanHangulFormal: return &hangul_formal;
    case Algorithm::KoreanHanjaInformal: return &hanja_informal;
    case Algorithm::KoreanHanjaFormal: return &hanja_formal;
    default: return nullptr;
    }
}

std::optional<std::string> longhand_text(Longhand const& style, unsigned long long value)
{
    if (value > 9999999999999999ull)
        return std::nullopt;
    if (value == 0)
        return utf8_of(style.digits[0]);
    int groups[4];
    int count = 0;
    for (unsigned long long left = value; left > 0; left /= 10000)
        groups[count++] = static_cast<int>(left % 10000);
    bool const chinese = style.kind == Longhand::Kind::Chinese;
    std::u32string out;
    // Chinese writes a run of zeros between two digits as one zero, and
    // none for the zeros that end a group (or the number); the others
    // write no zero at all.
    bool zero_owed = false;
    for (int at = count - 1; at >= 0; --at) {
        int const group = groups[at];
        if (group == 0)
            continue;
        if (style.kind == Longhand::Kind::Korean && !out.empty())
            out += U' ';
        int const digit_at[4] = { group % 10, group / 10 % 10, group / 100 % 10, group / 1000 };
        bool written = false; // a digit of this group is out
        for (int place = 3; place >= 0; --place) {
            int const digit = digit_at[place];
            if (digit == 0) {
                // Not the zeros in front of the number's first digit.
                zero_owed = chinese && (written || at != count - 1);
                continue;
            }
            if (zero_owed)
                out += style.digits[0];
            zero_owed = false;
            bool bare = false; // a one left unwritten before its marker
            if (digit == 1 && style.informal) {
                if (chinese)
                    bare = place == 1 && group >= 10 && group <= 19; // ten to nineteen
                else if (place > 0)
                    bare = true;
                else
                    bare = style.kind == Longhand::Kind::Korean && at == 1 && group == 1; // ten thousand
            }
            if (!bare)
                out += style.digits[digit];
            if (place > 0)
                out += style.places[place - 1];
            written = true;
        }
        zero_owed = false;
        if (at > 0)
            out += style.groups[at - 1];
    }
    std::string utf8;
    for (char32_t const c : out)
        append_utf8(utf8, c);
    return utf8;
}

// §7.2.
std::optional<std::string> ethiopic_text(unsigned long long value)
{
    if (value < 1)
        return std::nullopt;
    if (value == 1)
        return utf8_of(0x1369);
    std::vector<int> groups; // two digits each, the least significant first
    for (unsigned long long left = value; left > 0; left /= 100)
        groups.push_back(static_cast<int>(left % 100));
    std::string out;
    for (std::size_t at = groups.size(); at-- > 0;) {
        int const group = groups[at];
        bool const most = at + 1 == groups.size();
        bool const odd = at % 2 == 1;
        bool const digits_gone = group == 0 || (most && group == 1) || (odd && group == 1);
        if (!digits_gone) {
            if (group / 10 > 0)
                append_utf8(out, static_cast<char32_t>(0x1372 + group / 10 - 1));
            if (group % 10 > 0)
                append_utf8(out, static_cast<char32_t>(0x1369 + group % 10 - 1));
        }
        if (odd) {
            if (group != 0)
                append_utf8(out, 0x137B);
        } else if (at != 0) {
            append_utf8(out, 0x137C);
        }
    }
    return out;
}

bool uses_negative_sign(Algorithm algorithm)
{
    switch (algorithm) {
    case Algorithm::Symbolic:
    case Algorithm::Alphabetic:
    case Algorithm::Numeric:
    case Algorithm::Additive:
    case Algorithm::SimpChineseInformal:
    case Algorithm::SimpChineseFormal:
    case Algorithm::TradChineseInformal:
    case Algorithm::TradChineseFormal:
    case Algorithm::JapaneseInformal:
    case Algorithm::JapaneseFormal:
    case Algorithm::KoreanHangulFormal:
    case Algorithm::KoreanHanjaInformal:
    case Algorithm::KoreanHanjaFormal:
        return true;
    default:
        return false;
    }
}

bool in_range(CounterStyle const& style, long long value)
{
    if (!style.range_auto) {
        for (auto const& [low, high] : style.ranges) {
            if (value >= low && value <= high)
                return true;
        }
        return false;
    }
    switch (style.algorithm) {
    case Algorithm::Alphabetic:
    case Algorithm::Symbolic:
        return value >= 1;
    case Algorithm::Additive:
        return value >= 0;
    default:
        return true;
    }
}

// The style's own writing of a value that is in its range, sign and padding
// apart; nullopt when it has no way to write it.
std::optional<std::string> initial_text(CounterStyle const& style, long long value, CounterFlow flow)
{
    unsigned long long const magnitude = value < 0 ? 0ull - static_cast<unsigned long long>(value) : static_cast<unsigned long long>(value);
    std::size_t const count = style.symbols.size();
    switch (style.algorithm) {
    case Algorithm::Cyclic: {
        if (count == 0)
            return std::nullopt;
        long long const n = static_cast<long long>(count);
        long long const index = (((value - 1) % n) + n) % n;
        return style.symbols[static_cast<std::size_t>(index)];
    }
    case Algorithm::Fixed: {
        long long const index = value - style.first_symbol;
        if (index < 0 || index >= static_cast<long long>(count))
            return std::nullopt;
        return style.symbols[static_cast<std::size_t>(index)];
    }
    case Algorithm::Symbolic: {
        if (count == 0 || magnitude == 0)
            return std::nullopt;
        std::string const& symbol = style.symbols[static_cast<std::size_t>((magnitude - 1) % count)];
        unsigned long long const times = (magnitude + count - 1) / count;
        if (times > symbol_limit)
            return std::nullopt;
        std::string out;
        for (unsigned long long i = 0; i < times; ++i)
            out += symbol;
        return out;
    }
    case Algorithm::Alphabetic: {
        if (count < 2 || magnitude == 0)
            return std::nullopt;
        std::vector<std::size_t> digits;
        for (unsigned long long left = magnitude; left > 0; left = (left - 1) / count)
            digits.push_back(static_cast<std::size_t>((left - 1) % count));
        std::string out;
        for (std::size_t i = digits.size(); i-- > 0;)
            out += style.symbols[digits[i]];
        return out;
    }
    case Algorithm::Numeric: {
        if (count < 2)
            return std::nullopt;
        if (magnitude == 0)
            return style.symbols[0];
        std::vector<std::size_t> digits;
        for (unsigned long long left = magnitude; left > 0; left /= count)
            digits.push_back(static_cast<std::size_t>(left % count));
        std::string out;
        for (std::size_t i = digits.size(); i-- > 0;)
            out += style.symbols[digits[i]];
        return out;
    }
    case Algorithm::Additive: {
        if (magnitude == 0) {
            for (auto const& [weight, symbol] : style.additive_symbols) {
                if (weight == 0)
                    return symbol;
            }
            return std::nullopt;
        }
        unsigned long long left = magnitude;
        std::string out;
        std::size_t written = 0;
        for (auto const& [weight, symbol] : style.additive_symbols) {
            if (weight == 0 || static_cast<unsigned long long>(weight) > left)
                continue;
            unsigned long long const times = left / static_cast<unsigned long long>(weight);
            written += static_cast<std::size_t>(std::min<unsigned long long>(times, symbol_limit + 1));
            if (written > symbol_limit)
                return std::nullopt;
            for (unsigned long long i = 0; i < times; ++i)
                out += symbol;
            left -= times * static_cast<unsigned long long>(weight);
            if (left == 0)
                return out;
        }
        return std::nullopt;
    }
    case Algorithm::SimpChineseInformal:
    case Algorithm::SimpChineseFormal:
    case Algorithm::TradChineseInformal:
    case Algorithm::TradChineseFormal:
    case Algorithm::JapaneseInformal:
    case Algorithm::JapaneseFormal:
    case Algorithm::KoreanHangulFormal:
    case Algorithm::KoreanHanjaInformal:
    case Algorithm::KoreanHanjaFormal:
        return longhand_text(*longhand_of(style.algorithm), magnitude);
    case Algorithm::EthiopicNumeric:
        return value < 1 ? std::nullopt : ethiopic_text(magnitude);
    case Algorithm::Hebrew: {
        if (value < 1 || value > 999999)
            return std::nullopt;
        // A numeral below a thousand, from the style's additive list.
        auto const below = [&style](unsigned long long left) {
            std::string out;
            for (auto const& [weight, symbol] : style.additive_symbols) {
                while (weight > 0 && left >= static_cast<unsigned long long>(weight)) {
                    out += symbol;
                    left -= static_cast<unsigned long long>(weight);
                }
            }
            return out;
        };
        std::string out;
        if (magnitude >= 1000)
            out = below(magnitude / 1000) + "\xD7\xB3"; // U+05F3, geresh
        return out + below(magnitude % 1000);
    }
    case Algorithm::DisclosureClosed:
        // Along the line: to its end, which is down in vertical text.
        if (flow.lines != CounterFlow::Lines::Horizontal)
            return utf8_of(flow.rtl ? 0x25B4 : 0x25BE);
        return utf8_of(flow.rtl ? 0x25C2 : 0x25B8);
    case Algorithm::DisclosureOpen:
        // Across the line: toward the lines to come.
        if (flow.lines == CounterFlow::Lines::VerticalRl)
            return utf8_of(0x25C2);
        if (flow.lines == CounterFlow::Lines::VerticalLr)
            return utf8_of(0x25B8);
        return utf8_of(0x25BE);
    }
    return std::nullopt;
}

std::string text_of(CounterStyle const* style, long long value, CounterFlow flow, int depth)
{
    // A chain of fallbacks is finite as it is made (a loop is cut where it
    // closes); the count is a second bound.
    if (style == nullptr || depth > 64)
        return decimal_text(value);
    if (!in_range(*style, value))
        return text_of(style->fallback.get(), value, flow, depth + 1);
    std::optional<std::string> made = initial_text(*style, value, flow);
    if (!made)
        return text_of(style->fallback.get(), value, flow, depth + 1);
    bool const signed_value = value < 0 && uses_negative_sign(style->algorithm);
    if (style->pad_length > 0) {
        std::size_t have = characters_in(*made);
        if (signed_value)
            have += characters_in(style->negative_prefix) + characters_in(style->negative_suffix);
        std::size_t const wanted = static_cast<std::size_t>(std::min(style->pad_length, 4096));
        std::string padded;
        for (std::size_t i = have; i < wanted; ++i)
            padded += style->pad_symbol;
        *made = padded + *made;
    }
    if (signed_value)
        return style->negative_prefix + *made + style->negative_suffix;
    return *made;
}

// --- The predefined styles (§6, §7) ---------------------------------------------------

struct Predefined {
    std::unordered_map<std::string, std::shared_ptr<CounterStyle const>> by_name;
};

std::vector<std::string> run_of(char32_t first, int count)
{
    std::vector<std::string> out;
    for (int i = 0; i < count; ++i)
        out.push_back(utf8_of(static_cast<char32_t>(first + static_cast<char32_t>(i))));
    return out;
}

std::vector<std::string> each_of(std::u32string_view letters)
{
    std::vector<std::string> out;
    for (char32_t const c : letters)
        out.push_back(utf8_of(c));
    return out;
}

// An additive list written as weight and text in turn.
struct Weighted {
    int weight;
    std::u32string text;
};

Predefined make_predefined()
{
    Predefined all;
    auto const add = [&all](CounterStyle style) -> std::shared_ptr<CounterStyle const> {
        style.sign_off();
        auto made = std::make_shared<CounterStyle const>(std::move(style));
        all.by_name[made->name] = made;
        return made;
    };
    auto const numeric = [&](std::string name, std::vector<std::string> digits) {
        CounterStyle style;
        style.name = std::move(name);
        style.algorithm = Algorithm::Numeric;
        style.symbols = std::move(digits);
        return add(std::move(style));
    };
    auto const alphabetic = [&](std::string name, std::vector<std::string> letters, std::string suffix = ". ") {
        CounterStyle style;
        style.name = std::move(name);
        style.algorithm = Algorithm::Alphabetic;
        style.symbols = std::move(letters);
        style.suffix = std::move(suffix);
        return add(std::move(style));
    };
    auto const sign = [&](std::string name, Algorithm algorithm, char32_t glyph) {
        CounterStyle style;
        style.name = std::move(name);
        style.algorithm = algorithm;
        if (algorithm == Algorithm::Cyclic)
            style.symbols = { utf8_of(glyph) };
        style.suffix = " ";
        style.sign = true;
        return add(std::move(style));
    };
    auto const additive = [&](std::string name, std::vector<Weighted> const& list, long long low, long long high) {
        CounterStyle style;
        style.name = std::move(name);
        style.algorithm = Algorithm::Additive;
        for (Weighted const& entry : list) {
            std::string text;
            for (char32_t const c : entry.text)
                append_utf8(text, c);
            style.additive_symbols.emplace_back(entry.weight, std::move(text));
        }
        style.range_auto = false;
        style.ranges = { { low, high } };
        return style;
    };

    // §6.1, numeric.
    numeric("decimal", run_of(U'0', 10));
    {
        CounterStyle style = *all.by_name["decimal"];
        style.name = "decimal-leading-zero";
        style.pad_length = 2;
        style.pad_symbol = "0";
        add(std::move(style));
    }
    static constexpr std::pair<char const*, char32_t> digit_sets[] = {
        { "arabic-indic", 0x0660 }, { "bengali", 0x09E6 }, { "cambodian", 0x17E0 }, { "khmer", 0x17E0 },
        { "devanagari", 0x0966 }, { "gujarati", 0x0AE6 }, { "gurmukhi", 0x0A66 }, { "kannada", 0x0CE6 },
        { "lao", 0x0ED0 }, { "malayalam", 0x0D66 }, { "mongolian", 0x1810 }, { "myanmar", 0x1040 },
        { "oriya", 0x0B66 }, { "persian", 0x06F0 }, { "tamil", 0x0BE6 }, { "telugu", 0x0C66 },
        { "thai", 0x0E50 }, { "tibetan", 0x0F20 },
    };
    for (auto const& [name, zero] : digit_sets)
        numeric(name, run_of(zero, 10));
    std::shared_ptr<CounterStyle const> cjk_decimal;
    {
        CounterStyle style;
        style.name = "cjk-decimal";
        style.algorithm = Algorithm::Numeric;
        style.symbols = each_of(U"\x3007\x4E00\x4E8C\x4E09\x56DB\x4E94\x516D\x4E03\x516B\x4E5D");
        style.range_auto = false;
        style.ranges = { { 0, CounterStyle::infinite_high } };
        style.suffix = "\xE3\x80\x81"; // U+3001
        cjk_decimal = add(std::move(style));
    }

    // §6.1, additive.
    {
        std::vector<Weighted> upper, lower;
        for (int power = 3; power >= 0; --power) {
            for (int digit = 9; digit >= 1; --digit) {
                int weight = digit;
                for (int i = 0; i < power; ++i)
                    weight *= 10;
                char32_t const letter = static_cast<char32_t>(0x0531 + power * 9 + (digit - 1));
                upper.push_back({ weight, std::u32string(1, letter) });
                lower.push_back({ weight, std::u32string(1, static_cast<char32_t>(letter + 0x30)) });
            }
        }
        add(additive("armenian", upper, 1, 9999));
        add(additive("upper-armenian", upper, 1, 9999));
        add(additive("lower-armenian", lower, 1, 9999));
    }
    add(additive("georgian",
        {
            { 10000, U"\x10F5" }, { 9000, U"\x10F0" }, { 8000, U"\x10EF" }, { 7000, U"\x10F4" }, { 6000, U"\x10EE" },
            { 5000, U"\x10ED" }, { 4000, U"\x10EC" }, { 3000, U"\x10EB" }, { 2000, U"\x10EA" }, { 1000, U"\x10E9" },
            { 900, U"\x10E8" }, { 800, U"\x10E7" }, { 700, U"\x10E6" }, { 600, U"\x10E5" }, { 500, U"\x10E4" },
            { 400, U"\x10F3" }, { 300, U"\x10E2" }, { 200, U"\x10E1" }, { 100, U"\x10E0" }, { 90, U"\x10DF" },
            { 80, U"\x10DE" }, { 70, U"\x10DD" }, { 60, U"\x10F2" }, { 50, U"\x10DC" }, { 40, U"\x10DB" },
            { 30, U"\x10DA" }, { 20, U"\x10D9" }, { 10, U"\x10D8" }, { 9, U"\x10D7" }, { 8, U"\x10F1" },
            { 7, U"\x10D6" }, { 6, U"\x10D5" }, { 5, U"\x10D4" }, { 4, U"\x10D3" }, { 3, U"\x10D2" },
            { 2, U"\x10D1" }, { 1, U"\x10D0" },
        },
        1, 19999));
    {
        CounterStyle hebrew = additive("hebrew",
        {
            { 400, U"\x5EA" }, { 300, U"\x5E9" }, { 200, U"\x5E8" },
            { 100, U"\x5E7" }, { 90, U"\x5E6" }, { 80, U"\x5E4" }, { 70, U"\x5E2" }, { 60, U"\x5E1" }, { 50, U"\x5E0" },
            { 40, U"\x5DE" }, { 30, U"\x5DC" }, { 20, U"\x5DB" }, { 19, U"\x5D9\x5D8" }, { 18, U"\x5D9\x5D7" },
            { 17, U"\x5D9\x5D6" }, { 16, U"\x5D8\x5D6" }, { 15, U"\x5D8\x5D5" }, { 10, U"\x5D9" }, { 9, U"\x5D8" },
            { 8, U"\x5D7" }, { 7, U"\x5D6" }, { 6, U"\x5D5" }, { 5, U"\x5D4" }, { 4, U"\x5D3" }, { 3, U"\x5D2" },
            { 2, U"\x5D1" }, { 1, U"\x5D0" },
        },
        1, 999999);
        hebrew.algorithm = Algorithm::Hebrew;
        add(std::move(hebrew));
    }
    add(additive("lower-roman",
        {
            { 1000, U"m" }, { 900, U"cm" }, { 500, U"d" }, { 400, U"cd" }, { 100, U"c" }, { 90, U"xc" }, { 50, U"l" },
            { 40, U"xl" }, { 10, U"x" }, { 9, U"ix" }, { 5, U"v" }, { 4, U"iv" }, { 1, U"i" },
        },
        1, 3999));
    add(additive("upper-roman",
        {
            { 1000, U"M" }, { 900, U"CM" }, { 500, U"D" }, { 400, U"CD" }, { 100, U"C" }, { 90, U"XC" }, { 50, U"L" },
            { 40, U"XL" }, { 10, U"X" }, { 9, U"IX" }, { 5, U"V" }, { 4, U"IV" }, { 1, U"I" },
        },
        1, 3999));

    // §6.2, alphabetic.
    alphabetic("lower-alpha", run_of(U'a', 26));
    alphabetic("lower-latin", run_of(U'a', 26));
    alphabetic("upper-alpha", run_of(U'A', 26));
    alphabetic("upper-latin", run_of(U'A', 26));
    alphabetic("lower-greek",
        each_of(U"\x3B1\x3B2\x3B3\x3B4\x3B5\x3B6\x3B7\x3B8\x3B9\x3BA\x3BB\x3BC\x3BD\x3BE\x3BF\x3C0\x3C1\x3C3\x3C4\x3C5\x3C6\x3C7\x3C8\x3C9"));
    std::string const ideographic_comma = "\xE3\x80\x81";
    alphabetic("hiragana",
        each_of(U"\x3042\x3044\x3046\x3048\x304A\x304B\x304D\x304F\x3051\x3053\x3055\x3057\x3059\x305B\x305D\x305F\x3061\x3064\x3066\x3068"
                U"\x306A\x306B\x306C\x306D\x306E\x306F\x3072\x3075\x3078\x307B\x307E\x307F\x3080\x3081\x3082\x3084\x3086\x3088\x3089\x308A"
                U"\x308B\x308C\x308D\x308F\x3090\x3091\x3092\x3093"),
        ideographic_comma);
    alphabetic("hiragana-iroha",
        each_of(U"\x3044\x308D\x306F\x306B\x307B\x3078\x3068\x3061\x308A\x306C\x308B\x3092\x308F\x304B\x3088\x305F\x308C\x305D\x3064\x306D"
                U"\x306A\x3089\x3080\x3046\x3090\x306E\x304A\x304F\x3084\x307E\x3051\x3075\x3053\x3048\x3066\x3042\x3055\x304D\x3086\x3081"
                U"\x307F\x3057\x3091\x3072\x3082\x305B\x3059"),
        ideographic_comma);
    alphabetic("katakana",
        each_of(U"\x30A2\x30A4\x30A6\x30A8\x30AA\x30AB\x30AD\x30AF\x30B1\x30B3\x30B5\x30B7\x30B9\x30BB\x30BD\x30BF\x30C1\x30C4\x30C6\x30C8"
                U"\x30CA\x30CB\x30CC\x30CD\x30CE\x30CF\x30D2\x30D5\x30D8\x30DB\x30DE\x30DF\x30E0\x30E1\x30E2\x30E4\x30E6\x30E8\x30E9\x30EA"
                U"\x30EB\x30EC\x30ED\x30EF\x30F0\x30F1\x30F2\x30F3"),
        ideographic_comma);
    alphabetic("katakana-iroha",
        each_of(U"\x30A4\x30ED\x30CF\x30CB\x30DB\x30D8\x30C8\x30C1\x30EA\x30CC\x30EB\x30F2\x30EF\x30AB\x30E8\x30BF\x30EC\x30BD\x30C4\x30CD"
                U"\x30CA\x30E9\x30E0\x30A6\x30F0\x30CE\x30AA\x30AF\x30E4\x30DE\x30B1\x30D5\x30B3\x30A8\x30C6\x30A2\x30B5\x30AD\x30E6\x30E1"
                U"\x30DF\x30B7\x30F1\x30D2\x30E2\x30BB\x30B9"),
        ideographic_comma);

    // §6.3, symbolic; §6.4.
    sign("disc", Algorithm::Cyclic, 0x2022);
    sign("circle", Algorithm::Cyclic, 0x25E6);
    sign("square", Algorithm::Cyclic, 0x25AA);
    sign("disclosure-open", Algorithm::DisclosureOpen, 0);
    sign("disclosure-closed", Algorithm::DisclosureClosed, 0);

    // §6.5, fixed.
    auto const fixed = [&](std::string name, std::u32string_view signs) {
        CounterStyle style;
        style.name = std::move(name);
        style.algorithm = Algorithm::Fixed;
        style.symbols = each_of(signs);
        style.suffix = ideographic_comma;
        style.fallback = cjk_decimal;
        add(std::move(style));
    };
    fixed("cjk-earthly-branch", U"\x5B50\x4E11\x5BC5\x536F\x8FB0\x5DF3\x5348\x672A\x7533\x9149\x620C\x4EA5");
    fixed("cjk-heavenly-stem", U"\x7532\x4E59\x4E19\x4E01\x620A\x5DF1\x5E9A\x8F9B\x58EC\x7678");

    // §7.1, the longhand East Asian styles.
    std::string const minus_ja = "\xE3\x83\x9E\xE3\x82\xA4\xE3\x83\x8A\xE3\x82\xB9"; // マイナス
    std::string const minus_ko = "\xEB\xA7\x88\xEC\x9D\xB4\xEB\x84\x88\xEC\x8A\xA4 "; // 마이너스, a space after
    auto const longhand = [&](std::string name, Algorithm algorithm, std::string suffix, std::string negative,
                              std::shared_ptr<CounterStyle const> fallback) {
        CounterStyle style;
        style.name = std::move(name);
        style.algorithm = algorithm;
        style.range_auto = false;
        style.ranges = { { -9999999999999999ll, 9999999999999999ll } };
        style.suffix = std::move(suffix);
        style.negative_prefix = std::move(negative);
        style.fallback = std::move(fallback);
        add(std::move(style));
    };
    longhand("japanese-informal", Algorithm::JapaneseInformal, ideographic_comma, minus_ja, cjk_decimal);
    longhand("japanese-formal", Algorithm::JapaneseFormal, ideographic_comma, minus_ja, cjk_decimal);
    longhand("korean-hangul-formal", Algorithm::KoreanHangulFormal, ", ", minus_ko, nullptr);
    longhand("korean-hanja-informal", Algorithm::KoreanHanjaInformal, ", ", minus_ko, nullptr);
    longhand("korean-hanja-formal", Algorithm::KoreanHanjaFormal, ", ", minus_ko, nullptr);
    longhand("simp-chinese-informal", Algorithm::SimpChineseInformal, ideographic_comma, "\xE8\xB4\x9F", cjk_decimal); // 负
    longhand("simp-chinese-formal", Algorithm::SimpChineseFormal, ideographic_comma, "\xE8\xB4\x9F", cjk_decimal);
    longhand("trad-chinese-informal", Algorithm::TradChineseInformal, ideographic_comma, "\xE8\xB2\xA0", cjk_decimal); // 負
    longhand("trad-chinese-formal", Algorithm::TradChineseFormal, ideographic_comma, "\xE8\xB2\xA0", cjk_decimal);
    longhand("cjk-ideographic", Algorithm::TradChineseInformal, ideographic_comma, "\xE8\xB2\xA0", cjk_decimal);

    // §7.2.
    {
        CounterStyle style;
        style.name = "ethiopic-numeric";
        style.algorithm = Algorithm::EthiopicNumeric;
        style.range_auto = false;
        style.ranges = { { 1, CounterStyle::infinite_high } };
        style.suffix = "/ ";
        add(std::move(style));
    }
    return all;
}

Predefined const& predefined()
{
    static Predefined const all = make_predefined();
    return all;
}

// --- Descriptors ------------------------------------------------------------------------

std::vector<ComponentValue const*> significant_of(std::vector<ComponentValue> const& values)
{
    std::vector<ComponentValue const*> out;
    for (ComponentValue const& value : values) {
        if (!value.is_token(Token::Type::Whitespace))
            out.push_back(&value);
    }
    return out;
}

// A custom identifier (css-values-4 §4.2): no CSS-wide keyword, nor `default`.
bool is_custom_ident(ComponentValue const& value)
{
    if (!value.is_token(Token::Type::Ident))
        return false;
    std::string const& name = value.token().value;
    for (std::string_view const reserved : { "initial", "inherit", "unset", "revert", "revert-layer", "default" }) {
        if (ascii_ci_equals(name, reserved))
            return false;
    }
    return true;
}

bool is_style_name(ComponentValue const& value)
{
    return is_custom_ident(value) && !ascii_ci_equals(value.token().value, "none");
}

bool is_image(ComponentValue const& value)
{
    if (value.is_token(Token::Type::Url))
        return true;
    if (!value.is_function())
        return false;
    std::string const name = lowercased(value.function().name);
    if (name == "url" || name == "src" || name == "image" || name == "image-set" || name == "-webkit-image-set" || name == "cross-fade"
        || name == "element")
        return true;
    return name.ends_with("-gradient");
}

// <symbol> = <string> | <image> | <custom-ident>
struct Symbol {
    std::string text; // what is written for it; a picture writes nothing
    std::string css;
};

std::optional<Symbol> symbol_of(ComponentValue const& value, CounterValueWriter const& write)
{
    if (value.is_token(Token::Type::String))
        return Symbol { value.token().value, css_string_text(value.token().value) };
    if (is_custom_ident(value))
        return Symbol { value.token().value, serialize_identifier(value.token().value) };
    if (value.is_token(Token::Type::Url))
        return Symbol { {}, "url(" + css_string_text(value.token().value) + ")" };
    if (is_image(value))
        return Symbol { {}, write ? write(value) : std::string() };
    return std::nullopt;
}

// `floor`: the least the value may be. A number written below it is not a
// value at all; a calc() that comes to less is the floor (css-values-4
// §10.12, a math function's result is clamped to the range it is used in).
std::optional<long long> integer_of(ComponentValue const& value, CounterNumberReader const& number,
    std::optional<long long> floor = std::nullopt)
{
    double read = 0;
    if (value.is_token(Token::Type::Number)) {
        if (value.token().numeric_type != Token::NumericType::Integer)
            return std::nullopt;
        read = value.token().numeric_value;
        if (floor && read < static_cast<double>(*floor))
            return std::nullopt;
    } else if (value.is_function() && is_math_function(value.function().name) && number) {
        std::optional<double> const worked = number(value);
        if (!worked || !std::isfinite(*worked))
            return std::nullopt;
        read = std::floor(*worked + 0.5); // a calc() where an integer goes rounds to the nearest
        if (floor)
            read = std::max(read, static_cast<double>(*floor));
    } else {
        return std::nullopt;
    }
    if (read <= static_cast<double>(std::numeric_limits<int>::min()))
        return std::numeric_limits<int>::min();
    if (read >= static_cast<double>(std::numeric_limits<int>::max()))
        return std::numeric_limits<int>::max();
    return static_cast<long long>(read);
}

// Each descriptor read into the rule and written as text, by one function,
// so that what the object model writes is what the cascade read.
struct Read {
    std::string text;
    std::function<void(CounterStyleRule&)> set;
};

std::optional<Read> read_descriptor(std::string_view name, std::vector<ComponentValue> const& value, CounterNumberReader const& number,
    CounterValueWriter const& write)
{
    std::vector<ComponentValue const*> const values = significant_of(value);
    if (values.empty())
        return std::nullopt;
    if (name == "system") {
        if (!values[0]->is_token(Token::Type::Ident))
            return std::nullopt;
        std::string const keyword = lowercased(values[0]->token().value);
        using System = CounterStyleRule::System;
        static constexpr std::pair<std::string_view, System> plain[] = {
            { "cyclic", System::Cyclic }, { "numeric", System::Numeric }, { "alphabetic", System::Alphabetic },
            { "symbolic", System::Symbolic }, { "additive", System::Additive },
        };
        for (auto const& [word, system] : plain) {
            if (keyword == word) {
                if (values.size() != 1)
                    return std::nullopt;
                return Read { keyword, [system](CounterStyleRule& rule) { rule.system = system; } };
            }
        }
        if (keyword == "fixed") {
            if (values.size() == 1)
                return Read { "fixed", [](CounterStyleRule& rule) { rule.system = System::Fixed, rule.first_symbol = 1; } };
            std::optional<long long> const first = values.size() == 2 ? integer_of(*values[1], number) : std::nullopt;
            if (!first)
                return std::nullopt;
            int const at = static_cast<int>(*first);
            return Read { "fixed " + std::to_string(at), [at](CounterStyleRule& rule) { rule.system = System::Fixed, rule.first_symbol = at; } };
        }
        if (keyword == "extends") {
            if (values.size() != 2 || !is_style_name(*values[1]))
                return std::nullopt;
            std::string const extended = counter_style_name(values[1]->token().value);
            return Read { "extends " + serialize_identifier(extended),
                [extended](CounterStyleRule& rule) { rule.system = System::Extends, rule.extends = extended; } };
        }
        return std::nullopt;
    }
    if (name == "symbols") {
        std::vector<std::string> symbols;
        std::string text;
        for (ComponentValue const* one : values) {
            std::optional<Symbol> const symbol = symbol_of(*one, write);
            if (!symbol)
                return std::nullopt;
            symbols.push_back(symbol->text);
            text += (text.empty() ? "" : " ") + symbol->css;
        }
        return Read { text, [symbols](CounterStyleRule& rule) { rule.symbols = symbols; } };
    }
    if (name == "additive-symbols") {
        // [ <integer [0,∞]> && <symbol> ]#, the weights strictly decreasing.
        std::vector<std::pair<int, std::string>> list;
        std::string text;
        std::size_t at = 0;
        while (at < values.size()) {
            if (at + 1 >= values.size())
                return std::nullopt;
            ComponentValue const* weight_value = values[at];
            ComponentValue const* symbol_value = values[at + 1];
            std::optional<long long> weight = integer_of(*weight_value, number, 0);
            if (!weight) {
                std::swap(weight_value, symbol_value);
                weight = integer_of(*weight_value, number, 0);
            }
            std::optional<Symbol> const symbol = weight ? symbol_of(*symbol_value, write) : std::nullopt;
            if (!symbol)
                return std::nullopt;
            if (!list.empty() && *weight >= list.back().first)
                return std::nullopt;
            list.emplace_back(static_cast<int>(*weight), symbol->text);
            text += (text.empty() ? "" : ", ") + std::to_string(*weight) + " " + symbol->css;
            at += 2;
            if (at < values.size()) {
                if (!values[at]->is_token(Token::Type::Comma) || at + 1 == values.size())
                    return std::nullopt;
                ++at;
            }
        }
        if (list.empty())
            return std::nullopt;
        return Read { text, [list](CounterStyleRule& rule) { rule.additive_symbols = list; } };
    }
    if (name == "negative") {
        if (values.size() > 2)
            return std::nullopt;
        std::optional<Symbol> const before = symbol_of(*values[0], write);
        std::optional<Symbol> const after = values.size() == 2 ? symbol_of(*values[1], write) : std::optional<Symbol>(Symbol {});
        if (!before || !after)
            return std::nullopt;
        std::pair<std::string, std::string> const signs { before->text, after->text };
        return Read { before->css + (values.size() == 2 ? " " + after->css : ""), [signs](CounterStyleRule& rule) { rule.negative = signs; } };
    }
    if (name == "prefix" || name == "suffix") {
        std::optional<Symbol> const symbol = values.size() == 1 ? symbol_of(*values[0], write) : std::nullopt;
        if (!symbol)
            return std::nullopt;
        bool const leading = name == "prefix";
        return Read { symbol->css, [leading, text = symbol->text](CounterStyleRule& rule) { (leading ? rule.prefix : rule.suffix) = text; } };
    }
    if (name == "range") {
        CounterStyleRule::Range range;
        if (values.size() == 1 && values[0]->is_token(Token::Type::Ident) && ascii_ci_equals(values[0]->token().value, "auto"))
            return Read { "auto", [range](CounterStyleRule& rule) { rule.range = range; } };
        range.automatic = false;
        std::string text;
        std::size_t at = 0;
        while (at < values.size()) {
            if (at + 1 >= values.size())
                return std::nullopt;
            long long bound[2];
            std::string written[2];
            for (int side = 0; side < 2; ++side) {
                ComponentValue const& one = *values[at + static_cast<std::size_t>(side)];
                if (one.is_token(Token::Type::Ident) && ascii_ci_equals(one.token().value, "infinite")) {
                    bound[side] = side == 0 ? CounterStyle::infinite_low : CounterStyle::infinite_high;
                    written[side] = "infinite";
                    continue;
                }
                std::optional<long long> const read = integer_of(one, number);
                if (!read)
                    return std::nullopt;
                bound[side] = *read;
                written[side] = std::to_string(*read);
            }
            if (bound[0] > bound[1])
                return std::nullopt;
            range.bounds.emplace_back(bound[0], bound[1]);
            text += (text.empty() ? "" : ", ") + written[0] + " " + written[1];
            at += 2;
            if (at < values.size()) {
                if (!values[at]->is_token(Token::Type::Comma) || at + 1 == values.size())
                    return std::nullopt;
                ++at;
            }
        }
        return Read { text, [range](CounterStyleRule& rule) { rule.range = range; } };
    }
    if (name == "pad") {
        if (values.size() != 2)
            return std::nullopt;
        ComponentValue const* length_value = values[0];
        ComponentValue const* symbol_value = values[1];
        std::optional<long long> length = integer_of(*length_value, number, 0);
        if (!length) {
            std::swap(length_value, symbol_value);
            length = integer_of(*length_value, number, 0);
        }
        std::optional<Symbol> const symbol = length ? symbol_of(*symbol_value, write) : std::nullopt;
        if (!symbol)
            return std::nullopt;
        std::pair<int, std::string> const pad { static_cast<int>(*length), symbol->text };
        return Read { std::to_string(*length) + " " + symbol->css, [pad](CounterStyleRule& rule) { rule.pad = pad; } };
    }
    if (name == "fallback") {
        if (values.size() != 1 || !is_style_name(*values[0]))
            return std::nullopt;
        std::string const fallback = counter_style_name(values[0]->token().value);
        return Read { serialize_identifier(fallback), [fallback](CounterStyleRule& rule) { rule.fallback = fallback; } };
    }
    if (name == "speak-as") {
        // auto | bullets | numbers | words | spell-out | <counter-style-name>:
        // read, and kept by the object model; nothing here speaks.
        if (values.size() != 1 || !values[0]->is_token(Token::Type::Ident))
            return std::nullopt;
        std::string const word = lowercased(values[0]->token().value);
        if (word == "auto" || word == "bullets" || word == "numbers" || word == "words" || word == "spell-out")
            return Read { word, [](CounterStyleRule&) {} };
        if (!is_style_name(*values[0]))
            return std::nullopt;
        return Read { serialize_identifier(counter_style_name(values[0]->token().value)), [](CounterStyleRule&) {} };
    }
    return std::nullopt;
}

}

// --- The styles --------------------------------------------------------------------------

void CounterStyle::sign_off()
{
    std::string out = name;
    out += '\x1f';
    out += std::to_string(static_cast<int>(algorithm)) + ' ' + std::to_string(first_symbol) + (sign ? " s" : "");
    out += '\x1f';
    for (std::string const& symbol : symbols) {
        out += symbol;
        out += '\x1e';
    }
    out += '\x1f';
    for (auto const& [weight, symbol] : additive_symbols) {
        out += std::to_string(weight) + ' ' + symbol;
        out += '\x1e';
    }
    out += '\x1f';
    out += negative_prefix + '\x1e' + negative_suffix + '\x1e' + prefix + '\x1e' + suffix;
    out += '\x1f';
    if (!range_auto) {
        for (auto const& [low, high] : ranges)
            out += std::to_string(low) + ' ' + std::to_string(high) + ',';
    } else {
        out += 'a';
    }
    out += '\x1f';
    out += std::to_string(pad_length) + ' ' + pad_symbol;
    out += '\x1f';
    if (fallback)
        out += fallback->signature;
    signature = std::move(out);
}

std::string counter_text(CounterStyle const* style, long long value, CounterFlow flow)
{
    return text_of(style, value, flow, 0);
}

std::shared_ptr<CounterStyle const> predefined_counter_style(std::string_view name)
{
    auto const& all = predefined().by_name;
    auto const found = all.find(std::string(name));
    return found == all.end() ? nullptr : found->second;
}

bool CounterStyleRule::defines_a_style() const
{
    std::size_t const count = symbols ? symbols->size() : 0;
    switch (system) {
    case System::Cyclic:
    case System::Fixed:
    case System::Symbolic:
        return count >= 1;
    case System::Alphabetic:
    case System::Numeric:
        return count >= 2;
    case System::Additive:
        return additive_symbols && !additive_symbols->empty();
    case System::Extends:
        return !symbols && !additive_symbols;
    }
    return false;
}

bool counter_style_name_is_valid(std::string_view name, bool in_rule)
{
    if (name.empty())
        return false;
    for (std::string_view const reserved : { "initial", "inherit", "unset", "revert", "revert-layer", "default", "none" }) {
        if (ascii_ci_equals(name, reserved))
            return false;
    }
    if (in_rule) {
        for (std::string_view const fixed : { "decimal", "disc", "square", "circle", "disclosure-open", "disclosure-closed" }) {
            if (ascii_ci_equals(name, fixed))
                return false;
        }
    }
    return true;
}

std::string counter_style_name(std::string_view written)
{
    std::string lower = lowercased(written);
    if (predefined().by_name.contains(lower))
        return lower;
    return std::string(written);
}

std::optional<std::string> counter_style_descriptor_text(std::string_view name, std::vector<ComponentValue> const& value,
    CounterNumberReader const& number, CounterValueWriter const& write)
{
    std::optional<Read> read = read_descriptor(name, value, number, write);
    return read ? std::optional(std::move(read->text)) : std::nullopt;
}

std::optional<CounterStyleRule> counter_style_rule(std::vector<ComponentValue> const& prelude, std::vector<Declaration> const& declarations,
    CounterNumberReader const& number)
{
    std::vector<ComponentValue const*> const named = significant_of(prelude);
    if (named.size() != 1 || !named[0]->is_token(Token::Type::Ident) || !counter_style_name_is_valid(named[0]->token().value, true))
        return std::nullopt;
    CounterStyleRule rule;
    rule.name = counter_style_name(named[0]->token().value);
    for (Declaration const& declaration : declarations) {
        if (declaration.important)
            continue;
        if (std::optional<Read> const read = read_descriptor(lowercased(declaration.name), declaration.value, number, {}))
            read->set(rule);
    }
    return rule;
}

bool counter_style_system_keeps_algorithm(std::vector<ComponentValue> const& before, std::vector<ComponentValue> const& after)
{
    CounterStyleRule was, is;
    if (!before.empty()) {
        std::optional<Read> const read = read_descriptor("system", before, {}, {});
        if (read)
            read->set(was);
    }
    std::optional<Read> const read = read_descriptor("system", after, {}, {});
    if (!read)
        return false;
    read->set(is);
    return was.system == is.system;
}

bool counter_style_symbols_fit(std::vector<ComponentValue> const* system, std::string_view descriptor, std::vector<ComponentValue> const& value)
{
    CounterStyleRule rule;
    if (system != nullptr) {
        if (std::optional<Read> const read = read_descriptor("system", *system, {}, {}))
            read->set(rule);
    }
    std::optional<Read> const read = read_descriptor(descriptor, value, {}, {});
    if (!read)
        return false;
    read->set(rule);
    using System = CounterStyleRule::System;
    if (rule.system == System::Extends)
        return false;
    if (descriptor == "symbols") {
        if (rule.system == System::Additive)
            return true;
        return rule.symbols->size() >= (rule.system == System::Alphabetic || rule.system == System::Numeric ? 2u : 1u);
    }
    return true;
}

std::optional<SymbolsFunction> symbols_function(std::vector<ComponentValue> const& arguments)
{
    // symbols( <symbols-type>? [ <string> | <image> ]+ ), as browsers take
    // it: strings alone, a picture making the whole function invalid.
    std::vector<ComponentValue const*> const values = significant_of(arguments);
    CounterStyle style;
    style.algorithm = Algorithm::Symbolic;
    style.suffix = " ";
    std::string text = "symbols(";
    std::size_t at = 0;
    if (!values.empty() && values[0]->is_token(Token::Type::Ident)) {
        std::string const type = lowercased(values[0]->token().value);
        if (type == "cyclic")
            style.algorithm = Algorithm::Cyclic;
        else if (type == "numeric")
            style.algorithm = Algorithm::Numeric;
        else if (type == "alphabetic")
            style.algorithm = Algorithm::Alphabetic;
        else if (type == "symbolic")
            style.algorithm = Algorithm::Symbolic;
        else if (type == "fixed")
            style.algorithm = Algorithm::Fixed;
        else
            return std::nullopt;
        // (The default type is not written out.)
        if (type != "symbolic")
            text += type + " ";
        at = 1;
    }
    for (bool first = true; at < values.size(); ++at, first = false) {
        if (!values[at]->is_token(Token::Type::String))
            return std::nullopt;
        style.symbols.push_back(values[at]->token().value);
        text += (first ? "" : " ") + css_string_text(values[at]->token().value);
    }
    bool const two = style.algorithm == Algorithm::Alphabetic || style.algorithm == Algorithm::Numeric;
    if (style.symbols.size() < (two ? 2u : 1u))
        return std::nullopt;
    text += ")";
    style.sign_off();
    return SymbolsFunction { std::make_shared<CounterStyle const>(std::move(style)), std::move(text) };
}

// --- Finding a name's style ------------------------------------------------------------

CounterStyleFinder::Found CounterStyleFinder::rule_named(CounterStyleScope const* scope, std::string const& name)
{
    for (; scope != nullptr; scope = scope->outer) {
        if (scope->rules == nullptr)
            continue;
        auto const found = scope->rules->find(name);
        if (found != scope->rules->end())
            return { &found->second, scope };
    }
    return {};
}

std::shared_ptr<CounterStyle const> CounterStyleFinder::find(CounterStyleScope const* scope, std::string const& name)
{
    std::vector<CounterStyleRule const*> making;
    bool cut = false;
    return named(scope, name, making, cut);
}

std::shared_ptr<CounterStyle const> CounterStyleFinder::named(CounterStyleScope const* scope, std::string const& name,
    std::vector<CounterStyleRule const*>& making, bool& cut)
{
    Found const found = rule_named(scope, name);
    if (found.rule == nullptr)
        return predefined_counter_style(name);
    return make(found, making, cut);
}

std::shared_ptr<CounterStyle const> CounterStyleFinder::make(Found found, std::vector<CounterStyleRule const*>& making, bool& cut)
{
    if (auto const made = m_made.find(found.rule); made != m_made.end())
        return made->second;
    // A fallback that leads back to a style being made: the loop ends in
    // decimal (§3.8), and what was made on the way is for this once.
    if (std::find(making.begin(), making.end(), found.rule) != making.end()) {
        cut = true;
        return nullptr;
    }
    using System = CounterStyleRule::System;
    // The rules it extends, in turn (§3.1.7): to one with symbols of its
    // own, to a predefined style, or to decimal — for a name nothing
    // defines, and for every rule of a ring of rules extending each other.
    std::vector<Found> chain { found };
    std::shared_ptr<CounterStyle const> base;
    bool base_is_decimal = false;
    while (chain.back().rule->system == System::Extends) {
        Found const next = rule_named(chain.back().scope, chain.back().rule->extends);
        if (next.rule == nullptr) {
            base = predefined_counter_style(chain.back().rule->extends);
            base_is_decimal = base == nullptr;
            break;
        }
        auto const ring = std::find_if(chain.begin(), chain.end(), [&](Found const& one) { return one.rule == next.rule; });
        if (ring != chain.end()) {
            chain.erase(ring + 1, chain.end());
            base_is_decimal = true;
            break;
        }
        chain.push_back(next);
    }
    if (base_is_decimal)
        base = predefined_counter_style("decimal");

    making.push_back(found.rule);
    bool cut_here = false;
    CounterStyle style;
    std::size_t from = chain.size();
    if (base) {
        style = *base;
        style.sign = false;
    } else {
        // The rule at the chain's end has a system of its own.
        CounterStyleRule const& rule = *chain.back().rule;
        switch (rule.system) {
        case System::Cyclic: style.algorithm = Algorithm::Cyclic; break;
        case System::Numeric: style.algorithm = Algorithm::Numeric; break;
        case System::Alphabetic: style.algorithm = Algorithm::Alphabetic; break;
        case System::Symbolic: style.algorithm = Algorithm::Symbolic; break;
        case System::Additive: style.algorithm = Algorithm::Additive; break;
        case System::Fixed: style.algorithm = Algorithm::Fixed; break;
        case System::Extends: break;
        }
        style.first_symbol = rule.first_symbol;
        if (rule.symbols)
            style.symbols = *rule.symbols;
        if (rule.additive_symbols)
            style.additive_symbols = *rule.additive_symbols;
    }
    // Each rule's own descriptors over what it extends, the first rule's last.
    for (std::size_t at = from; at-- > 0;) {
        Found const& one = chain[at];
        CounterStyleRule const& rule = *one.rule;
        if (rule.negative) {
            style.negative_prefix = rule.negative->first;
            style.negative_suffix = rule.negative->second;
        }
        if (rule.prefix)
            style.prefix = *rule.prefix;
        if (rule.suffix)
            style.suffix = *rule.suffix;
        if (rule.range) {
            style.range_auto = rule.range->automatic;
            style.ranges = rule.range->bounds;
        }
        if (rule.pad) {
            style.pad_length = rule.pad->first;
            style.pad_symbol = rule.pad->second;
        }
        if (rule.fallback)
            style.fallback = named(one.scope, *rule.fallback, making, cut_here);
    }
    making.pop_back();
    style.name = found.rule->name;
    style.sign_off();
    auto made = std::make_shared<CounterStyle const>(std::move(style));
    if (!cut_here)
        m_made[found.rule] = made;
    else if (!making.empty())
        cut = true;
    return made;
}

// --- The property's value ---------------------------------------------------------------

ListStyleType ListStyleType::none()
{
    static std::shared_ptr<Value const> const value = std::make_shared<Value const>(Value { Kind::None, false, "none", nullptr });
    return ListStyleType(value);
}

ListStyleType ListStyleType::string(std::string text)
{
    return ListStyleType(std::make_shared<Value const>(Value { Kind::String, false, std::move(text), nullptr }));
}

ListStyleType ListStyleType::named(std::string name, std::shared_ptr<CounterStyle const> style)
{
    // A predefined style under its own name: one value for every use.
    static std::mutex guard;
    static std::unordered_map<CounterStyle const*, std::shared_ptr<Value const>> kept;
    if (style && style == predefined_counter_style(name)) {
        if (name == "disc")
            return ListStyleType();
        std::lock_guard const lock(guard);
        std::shared_ptr<Value const>& value = kept[style.get()];
        if (!value)
            value = std::make_shared<Value const>(Value { Kind::Style, false, std::move(name), std::move(style) });
        return ListStyleType(value);
    }
    return ListStyleType(std::make_shared<Value const>(Value { Kind::Style, false, std::move(name), std::move(style) }));
}

ListStyleType ListStyleType::symbols(SymbolsFunction made)
{
    return ListStyleType(std::make_shared<Value const>(Value { Kind::Style, true, std::move(made.text), std::move(made.style) }));
}

ListStyleType ListStyleType::decimal()
{
    static ListStyleType const value = named("decimal", predefined_counter_style("decimal"));
    return value;
}

std::string_view ListStyleType::text() const
{
    return m_value ? std::string_view(m_value->text) : std::string_view("disc");
}

CounterStyle const* ListStyleType::style() const
{
    static std::shared_ptr<CounterStyle const> const disc = predefined_counter_style("disc");
    if (!m_value)
        return disc.get();
    return m_value->kind == Kind::Style ? m_value->style.get() : nullptr;
}

bool ListStyleType::is_sign() const
{
    if (kind() != Kind::Style)
        return false;
    CounterStyle const* const found = style();
    return found != nullptr && found->sign;
}

bool ListStyleType::is_disclosure() const
{
    if (!is_sign())
        return false;
    Algorithm const algorithm = style()->algorithm;
    return algorithm == Algorithm::DisclosureClosed || algorithm == Algorithm::DisclosureOpen;
}

std::string ListStyleType::css_text() const
{
    if (!m_value)
        return "disc";
    switch (m_value->kind) {
    case Kind::None:
        return "none";
    case Kind::String:
        return css_string_text(m_value->text);
    case Kind::Style:
        return m_value->anonymous ? m_value->text : serialize_identifier(m_value->text);
    }
    return {};
}

bool ListStyleType::operator==(ListStyleType const& other) const
{
    if (m_value == other.m_value)
        return true;
    static std::shared_ptr<Value const> const disc
        = std::make_shared<Value const>(Value { Kind::Style, false, "disc", predefined_counter_style("disc") });
    Value const& a = m_value ? *m_value : *disc;
    Value const& b = other.m_value ? *other.m_value : *disc;
    if (a.kind != b.kind || a.anonymous != b.anonymous || a.text != b.text)
        return false;
    if (a.style == b.style)
        return true;
    return a.style && b.style && a.style->signature == b.style->signature;
}

std::string format_counter(long long value, ListStyleType const& style, CounterFlow flow)
{
    switch (style.kind()) {
    case ListStyleType::Kind::None:
        return {};
    case ListStyleType::Kind::String:
        return std::string(style.text());
    case ListStyleType::Kind::Style:
        return counter_text(style.style(), value, flow);
    }
    return {};
}

std::string marker_string(long long value, ListStyleType const& style, CounterFlow flow)
{
    switch (style.kind()) {
    case ListStyleType::Kind::None:
        return {};
    case ListStyleType::Kind::String:
        return std::string(style.text());
    case ListStyleType::Kind::Style: {
        CounterStyle const* const found = style.style();
        if (found == nullptr)
            return counter_text(nullptr, value, flow) + ". ";
        return found->prefix + counter_text(found, value, flow) + found->suffix;
    }
    }
    return {};
}

std::string serialize_identifier(std::string_view text)
{
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        unsigned char const c = static_cast<unsigned char>(text[i]);
        bool const digit = c >= '0' && c <= '9';
        if (c < 0x20 || c == 0x7f || (digit && (i == 0 || (i == 1 && text[0] == '-')))) {
            static constexpr char hex[] = "0123456789abcdef";
            out += '\\';
            if (c >= 0x10)
                out += hex[c >> 4];
            out += hex[c & 0xF];
            out += ' ';
        } else if (i == 0 && c == '-' && text.size() == 1) {
            out += "\\-";
        } else if (c >= 0x80 || c == '-' || c == '_' || digit || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
            out += static_cast<char>(c);
        } else {
            out += '\\';
            out += static_cast<char>(c);
        }
    }
    return out;
}

}
