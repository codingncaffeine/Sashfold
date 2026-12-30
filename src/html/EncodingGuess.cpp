#include "html/EncodingGuess.h"

#include "core/Unicode.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <string>

namespace sashfold::html {

namespace {

using enum TextEncoding;

// As much of a page as is looked at, and as many characters past ASCII.
constexpr std::size_t bytes_read = 512 * 1024;
constexpr std::size_t characters_read = 20000;

constexpr bool within(char32_t c, char32_t from, char32_t to) { return c >= from && c <= to; }

// --- Encodings of one byte a character ----------------------------------------------------------

struct Model {
    TextEncoding encoding;
    // Letters past ASCII of the languages written in it, the common ones
    // first, in lower case.
    std::u32string_view letters;
    // Whether they are mixed with ASCII's in a word (Latin), or make up
    // words of their own.
    bool latin;
    // Domains whose pages are likely in it, each between spaces.
    std::string_view domains;
};

constexpr std::u32string_view cyrillic = U"оеаинтсрвлкмдпуяыьгзбчйхжшюцщэфъіїєґёўјљњџћђѓќѕ";
constexpr std::u32string_view greek = U"αοιετσνηυρπκμλωςδγχθάίόέήφβξώύζψϊϋΐΰ";
constexpr std::u32string_view polish = U"łąężśćóńź";
constexpr std::u32string_view czech = U"íáéčěšřžýůúóťďňľôäĺŕ"; // and Slovak
constexpr std::u32string_view hungarian = U"áéőöíóüűú";
constexpr std::u32string_view croatian = U"čšžćđ"; // and Slovenian, Serbian in Latin letters
constexpr std::u32string_view romanian = U"ăţîşâ";

// The first of two that read the bytes equally well is taken.
constexpr std::array models {
    Model { Windows1252, U"éèàêçôîùûâïëœ", true, " fr be ch ca lu " },
    Model { Windows1252, U"äüößåøæéàèáó", true, " de at ch se no dk fi li " },
    Model { Windows1252, U"óáíéñãçúêõàâüô", true, " es pt br mx ar cl co pe ve cat " },
    Model { Windows1252, U"áíðéóþúöýæ", true, " is " },
    Model { Windows1252, U"àèéùòìëï", true, " it nl uk us ie au nz " },
    Model { Windows1251, cyrillic, false, " ru by ua bg rs mk kz su mn kg " },
    Model { Koi8U, cyrillic, false, " ru ua su " },
    Model { Iso8859_5, cyrillic, false, " rs mk " },
    Model { Ibm866, cyrillic, false, " ru " },
    Model { Windows1250, polish, true, " pl " },
    Model { Iso8859_2, polish, true, " pl " },
    Model { Windows1250, czech, true, " cz sk " },
    Model { Iso8859_2, czech, true, " cz sk " },
    Model { Windows1250, hungarian, true, " hu " },
    Model { Iso8859_2, hungarian, true, " hu " },
    Model { Windows1250, croatian, true, " hr si ba rs me " },
    Model { Iso8859_2, croatian, true, " hr si ba rs me " },
    Model { Windows1250, romanian, true, " ro md " },
    Model { Iso8859_2, romanian, true, " ro md " },
    Model { Windows1254, U"ıüşöğçâîû", true, " tr az " },
    Model { Windows1257, U"āēīšūļņžčģķ", true, " lv " },
    Model { Windows1257, U"ėšįųžąūčę", true, " lt " },
    Model { Windows1257, U"äõüöšž", true, " ee " },
    Model { Windows1253, greek, false, " gr cy " },
    Model { Iso8859_7, greek, false, " gr cy " },
    Model { Windows1255, U"יוהלארתבמשנעדקחפגצטסזכםןךףץ", false, " il " },
    Model { Windows1256, U"اليمنورتبةعدسفهكقحجشطصخأإءضذثزغىئظآؤپچژگ", false, " eg sa ae ir iq jo kw lb ma sy tn dz " },
    Model { Windows874, U"านรอกเงมยลวดทสต่ี้ัิะปบคหืุ์แจพช็ขูใไำึโผธศษซถฟภณญฐฝฉฮๆฯฤฏฎฆฒฌ", false, " th " },
    Model { Windows1258, U"đưôơăâêáàóéíúạ\u0300\u0301\u0303\u0309\u0323ìòùè", true, " vn " },
};

// The few letters those languages have in upper case beside a plain offset.
char32_t lowered(char32_t c)
{
    if (within(c, 0xC0, 0xDE) && c != 0xD7)
        return c + 0x20;
    if (within(c, 0x410, 0x42F))
        return c + 0x20;
    if (within(c, 0x400, 0x40F))
        return c + 0x50;
    if (within(c, 0x391, 0x3AB) && c != 0x3A2)
        return c + 0x20;
    if (c == 0x130)
        return U'i';
    if (c == 0x178)
        return 0xFF;
    if (within(c, 0x139, 0x148) || within(c, 0x179, 0x17E))
        return c % 2 == 1 ? c + 1 : c;
    if (within(c, 0x100, 0x137) || within(c, 0x14A, 0x177) || within(c, 0x218, 0x21B) || c == 0x490 || c == 0x1A0)
        return c % 2 == 0 ? c + 1 : c;
    switch (c) {
    case 0x1AF: return 0x1B0;
    case 0x386: return 0x3AC;
    case 0x388: return 0x3AD;
    case 0x389: return 0x3AE;
    case 0x38A: return 0x3AF;
    case 0x38C: return 0x3CC;
    case 0x38E: return 0x3CD;
    case 0x38F: return 0x3CE;
    default: return c;
    }
}

// Letters written so at the end of a word alone.
bool is_final_form(char32_t c)
{
    return c == 0x3C2 || c == 0x5DA || c == 0x5DD || c == 0x5DF || c == 0x5E3 || c == 0x5E5;
}

// Punctuation and signs a page in any of them has between its words.
bool is_punctuation(char32_t c)
{
    return c == 0xA0 || c == 0xA9 || c == 0xAE || c == 0xAB || c == 0xBB || c == 0xB0 || c == 0xB7 || c == 0xA7 || c == 0xAD || c == 0x2116
        || c == 0x20AC || c == 0x2122 || within(c, 0x2013, 0x203A) || c == 0xBF || c == 0xA1 || c == 0xA3 || c == 0x60C || c == 0x61F || c == 0x61B
        || c == 0x200F || c == 0x200E || c == 0x200C || c == 0x0E3F || c == 0xB4;
}

// How well the bytes read in an encoding: about 1 a character for a language
// of its own, less than nothing for one it is not.
std::optional<double> single_byte_score(std::string_view bytes, Model const& model)
{
    auto const& table = encoding_data::single_byte[static_cast<std::size_t>(model.encoding)];
    double score = 0;
    std::size_t counted = 0;
    std::size_t unmapped = 0;
    // The word being read.
    std::size_t foreign = 0; // its letters past ASCII
    std::size_t plain = 0; // its ASCII letters
    char32_t previous = 0; // the character before this one, 0 for no letter
    bool previous_upper = false;
    bool after_apostrophe = false; // one that opened the word
    auto const end_word = [&] {
        if (is_final_form(previous))
            score += 0.7;
        if (foreign != 0 && plain != 0 && !model.latin)
            score -= 2.0 * static_cast<double>(std::min(foreign, plain));
        // (Hardly a word of a Latin alphabet is all accents.)
        if (model.latin && plain == 0 && foreign > 2)
            score -= 1.5 * static_cast<double>(foreign);
        foreign = plain = 0;
        previous = 0;
        previous_upper = false;
    };
    for (char const raw : bytes) {
        auto const byte = static_cast<unsigned char>(raw);
        if (byte < 0x80) {
            if ((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z')) {
                ++plain;
                previous = byte;
                previous_upper = byte <= 'Z';
            } else {
                end_word();
            }
            continue;
        }
        if (++counted > characters_read)
            break;
        char32_t const c = table[byte - 0x80];
        if (c == 0 || within(c, 0x80, 0x9F)) {
            // Nothing there, or a control no page has: more than a slip of
            // that says it is another encoding.
            if (++unmapped > 2 + counted / 200)
                return std::nullopt;
            score -= 8;
            end_word();
            continue;
        }
        char32_t const lower = lowered(c);
        std::size_t const rank = model.letters.find(lower);
        if (rank == std::u32string_view::npos) {
            bool const mark = is_punctuation(c);
            // A mark is at a word's edge; an apostrophe may be inside it.
            score -= mark ? (previous != 0 && (c < 0x2013) ? 0.3 : 0) : 3;
            if (mark)
                --counted;
            bool const opens = c == 0x2019 && previous == 0;
            end_word();
            after_apostrophe = opens;
            continue;
        }
        bool const upper = lower != c;
        double const part = static_cast<double>(rank) / static_cast<double>(model.letters.size());
        double worth = part < 0.25 ? 1.3 : part < 0.5 ? 0.9 : part < 0.75 ? 0.4 : 0;
        // A capital after a small letter is no word's.
        if (upper && previous != 0 && !previous_upper)
            worth = -2;
        else if (upper)
            worth -= 0.3;
        if (is_final_form(previous))
            worth -= 3;
        if (after_apostrophe)
            worth -= 1;
        after_apostrophe = false;
        score += worth;
        ++foreign;
        previous = c;
        previous_upper = upper;
    }
    end_word();
    if (counted == 0)
        return 0.0;
    return score / static_cast<double>(counted);
}

// --- Encodings of two bytes a character ---------------------------------------------------------

// How well text decoded from one of them reads: by the script its language
// is written in, and by where the language's common characters are.
struct Reading {
    double score = 0;
    std::size_t characters = 0;
};

std::optional<Reading> two_byte_reading(std::string_view bytes, TextEncoding encoding)
{
    std::u32string text;
    LegacyDecoder decoder(encoding);
    decoder.decode(bytes, false, false, text);
    std::size_t errors = 0;
    std::size_t kana = 0;
    std::size_t hangul = 0;
    std::size_t han = 0;
    std::size_t common_han = 0;
    std::size_t halfwidth = 0;
    std::size_t rare = 0;
    std::size_t marks = 0;
    for (char32_t const c : text) {
        if (c < 0x80)
            continue;
        if (c == replacement_character) {
            ++errors;
        } else if (within(c, 0x3041, 0x30FF)) {
            ++kana;
        } else if (within(c, 0xAC00, 0xD7A3)) {
            // Those of KS X 1001 are the ones that are used.
            std::optional<std::string> const pair = legacy_bytes(c, EucKr);
            if (pair && static_cast<unsigned char>((*pair)[0]) >= 0xB0 && static_cast<unsigned char>((*pair)[1]) >= 0xA1)
                ++hangul;
            else
                ++rare;
        } else if (within(c, 0x4E00, 0x9FFF)) {
            ++han;
            // Each standard has its common characters in a first level.
            std::optional<std::string> const pair = legacy_bytes(c, encoding);
            if (!pair || pair->size() != 2)
                continue;
            auto const lead = static_cast<unsigned char>((*pair)[0]);
            auto const trail = static_cast<unsigned char>((*pair)[1]);
            bool common = false;
            switch (encoding) {
            case Gb18030: common = within(lead, 0xB0, 0xD7) && trail >= 0xA1; break;
            case Big5: common = within(lead, 0xA4, 0xC6); break;
            case EucJp: common = within(lead, 0xB0, 0xCF); break;
            case ShiftJis: common = within(lead, 0x88, 0x97) || (lead == 0x98 && trail < 0x9F); break;
            default: break;
            }
            common_han += common ? 1 : 0;
        } else if (within(c, 0xFF61, 0xFF9F)) {
            ++halfwidth;
        } else if (within(c, 0x3000, 0x3020) || within(c, 0xFF01, 0xFF5E) || within(c, 0x2010, 0x2040) || c == 0xB7 || c == 0xD7) {
            ++marks;
        } else {
            ++rare;
        }
        if (kana + hangul + han + halfwidth + rare + marks > characters_read)
            break;
    }
    std::size_t const all = kana + hangul + han + halfwidth + rare + marks;
    if (all == 0 || errors > all / 100)
        return std::nullopt;
    double const total = static_cast<double>(all);
    double score = -4.0 * static_cast<double>(errors) - 1.5 * static_cast<double>(rare);
    switch (encoding) {
    case EucJp:
    case ShiftJis:
        score += 1.3 * static_cast<double>(kana) + static_cast<double>(common_han) - 1.0 * static_cast<double>(han - common_han)
            - 1.0 * static_cast<double>(halfwidth);
        // Hardly a sentence of Japanese is without kana.
        if (kana * 12 < han)
            score -= 0.7 * static_cast<double>(han);
        break;
    case EucKr: score += 1.3 * static_cast<double>(hangul) - 0.5 * static_cast<double>(han) - 1.0 * static_cast<double>(kana); break;
    default: score += static_cast<double>(common_han) - 1.0 * static_cast<double>(han - common_han) - 0.5 * static_cast<double>(kana); break;
    }
    score += 0.2 * static_cast<double>(marks);
    return Reading { score / total, all };
}

struct TwoByte {
    TextEncoding encoding;
    std::string_view domains;
};
constexpr std::array two_byte {
    TwoByte { ShiftJis, " jp " },
    TwoByte { EucJp, " jp " },
    TwoByte { EucKr, " kr " },
    TwoByte { Gb18030, " cn sg " },
    TwoByte { Big5, " tw hk mo " },
};

bool names(std::string_view domains, std::string_view domain)
{
    return !domain.empty() && domains.find(" " + std::string(domain) + " ") != std::string_view::npos;
}

}

TextEncoding guess_encoding(std::string_view bytes, std::string_view domain)
{
    bytes = bytes.substr(0, bytes_read);
    auto first = std::find_if(bytes.begin(), bytes.end(), [](char c) { return static_cast<unsigned char>(c) >= 0x80; });
    if (first == bytes.end())
        return Windows1252;
    // (From the start of the word it is in.)
    while (first != bytes.begin() && within(static_cast<unsigned char>(*std::prev(first)) | 0x20u, U'a', U'z'))
        --first;
    bytes.remove_prefix(static_cast<std::size_t>(first - bytes.begin()));

    TextEncoding best = Windows1252;
    double best_score = -1000;
    // The domain is worth as much as the bytes are few.
    std::size_t const high = static_cast<std::size_t>(std::count_if(bytes.begin(), bytes.end(), [](char c) { return static_cast<unsigned char>(c) >= 0x80; }));
    double const hint = 0.15 + 1.5 / (3.0 + static_cast<double>(high) / 4.0);
    auto const consider = [&](TextEncoding encoding, double score, std::string_view domains) {
        if (names(domains, domain))
            score += hint;
        if (score > best_score + 1e-9) {
            best_score = score;
            best = encoding;
        }
    };
    for (Model const& model : models) {
        if (std::optional<double> const score = single_byte_score(bytes, model))
            consider(model.encoding, *score, model.domains);
    }
    for (TwoByte const& one : two_byte) {
        if (std::optional<Reading> const reading = two_byte_reading(bytes, one.encoding))
            consider(one.encoding, reading->score, one.domains);
    }
    // (gb18030 reads all that GBK does; a page of it sends its forms as GBK.)
    return best == Gb18030 ? Gbk : best;
}

}
