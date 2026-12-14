#include "js/Regex.h"

#include "core/CaseData.h"
#include "core/PropertyData.h"
#include "core/Unicode.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

// Regular expressions (§22.2). A pattern is parsed into a small tree by
// the §22.2.1 grammar (with Annex B.1.2's relaxations outside `u` mode),
// compiled to a flat instruction list, and run by a backtracking machine
// whose backtrack stack is explicit: choice points interleaved with the
// undo records that put captures and loop counters back when a choice
// point is resumed. The machine never recurses, so a hostile pattern can
// only spend its step budget, never the process's stack.

namespace sashfold::js {

// The compiled form. Nested types keep external linkage without leaking
// names into the namespace the other modules share.
struct RegexProgram {
    struct Range {
        char32_t first = 0;
        char32_t last = 0;
    };

    // A class after canonicalization: sorted, disjoint, non-adjacent ranges.
    struct CharClass {
        std::vector<Range> ranges;
        bool negated = false;

        bool contains(char32_t c) const
        {
            auto const it = std::upper_bound(ranges.begin(), ranges.end(), c,
                [](char32_t value, Range const& range) { return value < range.first; });
            if (it == ranges.begin())
                return false;
            return c <= std::prev(it)->last;
        }
    };

    enum class Op : std::uint8_t {
        Char, // a: the (canonicalized) character
        Any, // . outside dotAll: anything but a LineTerminator
        AnyAll, // . under dotAll, and [^]
        Class, // a: class index
        Backref, // a: group number
        BackrefSet, // a: index into backref_sets — same-named groups, at most one of which participated
        LineStart,
        LineEnd,
        WordBoundary,
        NotWordBoundary,
        Save, // a: capture slot
        Split, // try a first, then b
        Jump, // a
        RepeatInit, // a: loop; count = 0
        RepeatDecide, // a: loop; exit, enter, or push the alternative
        RepeatEnter, // a: loop; record the start, reset the body's captures
        RepeatExit, // a: loop; the empty-iteration check, count + 1, back to the top
        SimpleGreedy, // a: loop; the single-character body follows at pc + 1, the exit is pc + 2
        SimpleLazy, // likewise
        LookStart, // a: continuation pc, b: 1 when negative
        LookEnd,
        Match,
    };

    struct Instruction {
        Op op = Op::Match;
        std::uint32_t a = 0;
        std::uint32_t b = 0;
    };

    struct Loop {
        std::uint32_t min = 0;
        std::uint32_t max = 0; // infinite = no bound
        bool greedy = true;
        std::uint32_t first_slot = 0; // capture slots the body owns, reset per iteration
        std::uint32_t last_slot = 0; // (first > last when the body has no groups)
        std::uint32_t top_pc = 0;
        std::uint32_t body_pc = 0;
        std::uint32_t exit_pc = 0;
        std::uint32_t count_register = 0;
        std::uint32_t start_register = 0;
    };

    RegexFlags flags;
    std::vector<Instruction> code;
    std::vector<CharClass> classes;
    std::vector<Loop> loops;
    std::vector<std::vector<std::uint32_t>> backref_sets;
    std::size_t group_count = 0;
    std::vector<std::pair<std::u16string, std::size_t>> group_names;
    std::uint32_t register_count = 2; // capture slots first, then two per loop
};

namespace {

using Range = RegexProgram::Range;
using CharClass = RegexProgram::CharClass;
using Op = RegexProgram::Op;
using Instruction = RegexProgram::Instruction;
using Loop = RegexProgram::Loop;

constexpr std::uint32_t unset = std::numeric_limits<std::uint32_t>::max();
constexpr std::uint32_t infinite = unset;
// A quantifier bound past this is refused outright rather than believed.
constexpr std::uint32_t max_quantifier_bound = 65535;
// Group nesting the parser will follow before calling the pattern hostile.
constexpr int max_nesting_depth = 100;
// The backtrack stack's ceiling in entries (12 bytes each): past it a match
// gives up the way an exhausted step budget does.
constexpr std::size_t max_stack_entries = 8u * 1024u * 1024u;
// Entries pack their kind into the top bits of a 32-bit word; the low bits
// hold a pc or a register, so a program must fit under this many of each.
constexpr std::uint32_t entry_kind_shift = 29;
constexpr std::uint32_t entry_low_mask = (1u << entry_kind_shift) - 1u;

std::size_t g_step_budget = 20'000'000;

bool is_high_surrogate(char32_t c) { return c >= 0xD800 && c <= 0xDBFF; }
bool is_low_surrogate(char32_t c) { return c >= 0xDC00 && c <= 0xDFFF; }
char32_t combine_surrogates(char32_t high, char32_t low)
{
    return 0x10000 + ((high - 0xD800) << 10) + (low - 0xDC00);
}

// LineTerminator (§12.3): LF, CR, LS, PS.
bool is_line_terminator(char32_t c) { return c == 0x0A || c == 0x0D || c == 0x2028 || c == 0x2029; }
bool is_decimal_digit(char32_t c) { return c >= '0' && c <= '9'; }
bool is_octal_digit(char32_t c) { return c >= '0' && c <= '7'; }
bool is_ascii_letter(char32_t c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool is_ascii_word(char32_t c) { return is_ascii_letter(c) || is_decimal_digit(c) || c == '_'; }
bool is_hex_digit(char32_t c)
{
    return is_decimal_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
std::uint32_t hex_value(char32_t c)
{
    if (is_decimal_digit(c))
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return 10 + (c - 'a');
    return 10 + (c - 'A');
}
// SyntaxCharacter (§22.2.1): ^ $ \ . * + ? ( ) [ ] { } |
bool is_syntax_character(char32_t c)
{
    switch (c) {
    case '^':
    case '$':
    case '\\':
    case '.':
    case '*':
    case '+':
    case '?':
    case '(':
    case ')':
    case '[':
    case ']':
    case '{':
    case '}':
    case '|':
        return true;
    default:
        return false;
    }
}

// Canonicalize (§22.2.2.7.3) without `u`: the character's uppercase
// mapping, except that a non-ASCII character whose uppercase is ASCII keeps
// itself (so ſ and K never fold into s and k), and a character whose FULL
// uppercase is more than one code unit stays as it is. The core tables are
// the simple mappings, which already leave ß, ŉ, ǰ and the ligatures
// alone; the Greek letters with ypogegrammeni are the ones with a simple
// mapping and a two-unit full one, so they are pinned by hand here.
char32_t canonicalize_non_unicode(char32_t ch)
{
    if ((ch >= 0x1F80 && ch <= 0x1F87) || (ch >= 0x1F90 && ch <= 0x1F97) || (ch >= 0x1FA0 && ch <= 0x1FA7)
        || ch == 0x1FB3 || ch == 0x1FC3 || ch == 0x1FF3)
        return ch;
    char32_t const upper = to_uppercase(ch);
    if (upper > 0xFFFF)
        return ch;
    if (ch >= 128 && upper < 128)
        return ch;
    return upper;
}

// Canonicalize under `u`: simple case folding (CaseFolding.txt statuses C
// and S). The tables carry the simple upper and lower mappings, and the
// fold is lower(upper(ch)) for every cased letter but a handful:
// U+0130 and U+0131 have no C or S folding and stay themselves, and three
// letters with no simple case mapping at all were given a status-S folding
// because their full foldings coincide with another letter's.
char32_t canonicalize_unicode(char32_t ch)
{
    switch (ch) {
    case 0x130:
    case 0x131:
        return ch;
    case 0x1FD3: // GREEK SMALL LETTER IOTA WITH DIALYTIKA AND OXIA
        return 0x390;
    case 0x1FE3: // GREEK SMALL LETTER UPSILON WITH DIALYTIKA AND OXIA
        return 0x3B0;
    case 0xFB05: // LATIN SMALL LIGATURE LONG S T
        return 0xFB06;
    default:
        return to_lowercase(to_uppercase(ch));
    }
}

struct CaseFoldEntry {
    char32_t from = 0;
    char32_t non_unicode = 0;
    char32_t unicode = 0;
};

// Every code point that Canonicalize moves, in either mode, with where it
// goes. Only a code point with a simple mapping can move — those are the
// members of the case runs, plus the three status-S foldings pinned in
// canonicalize_unicode — so the table is built from the runs rather than
// by scanning all of Unicode.
std::vector<CaseFoldEntry> const& case_fold_table()
{
    static std::vector<CaseFoldEntry> const table = [] {
        std::vector<char32_t> candidates { 0x1FD3, 0x1FE3, 0xFB05 };
        auto const gather = [&](auto const& runs) {
            for (CaseRun const& run : runs)
                for (char32_t c = run.first; c <= run.last; c += run.stride)
                    candidates.push_back(c);
        };
        gather(simple_uppercase_runs);
        gather(simple_lowercase_runs);
        std::sort(candidates.begin(), candidates.end());
        candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
        std::vector<CaseFoldEntry> entries;
        for (char32_t const c : candidates) {
            CaseFoldEntry entry;
            entry.from = c;
            entry.non_unicode = c <= 0xFFFF ? canonicalize_non_unicode(c) : c;
            entry.unicode = canonicalize_unicode(c);
            if (entry.non_unicode != c || entry.unicode != c)
                entries.push_back(entry);
        }
        return entries;
    }();
    return table;
}

std::vector<Range> normalized(std::vector<Range> ranges)
{
    std::sort(ranges.begin(), ranges.end(), [](Range const& a, Range const& b) { return a.first < b.first; });
    std::vector<Range> merged;
    for (Range const& range : ranges) {
        if (!merged.empty() && range.first <= merged.back().last + 1)
            merged.back().last = std::max(merged.back().last, range.last);
        else
            merged.push_back(range);
    }
    return merged;
}

// The complement within [0, max_char] of a normalized range list.
std::vector<Range> complemented(std::vector<Range> const& ranges, char32_t max_char)
{
    std::vector<Range> out;
    char32_t next = 0;
    bool exhausted = false;
    for (Range const& range : ranges) {
        if (range.first > next)
            out.push_back({ next, range.first - 1 });
        if (range.last >= max_char) {
            exhausted = true;
            break;
        }
        next = range.last + 1;
    }
    if (!exhausted && next <= max_char)
        out.push_back({ next, max_char });
    return out;
}

// CharacterSetMatcher (§22.2.2.7.1) under ignoreCase asks whether some
// member a of the set has Canonicalize(a) equal to the canonicalized input
// character — that is, whether the input's canonical form lies in the
// canonical image of the set. The image is the set with every member that
// moves replaced by where it goes; computed once here so the matcher does
// one range lookup per character.
std::vector<Range> canonicalized(std::vector<Range> const& ranges, bool unicode)
{
    auto const& table = case_fold_table();
    std::vector<char32_t> removed;
    std::vector<Range> added;
    for (Range const& range : ranges) {
        auto it = std::lower_bound(table.begin(), table.end(), range.first,
            [](CaseFoldEntry const& entry, char32_t value) { return entry.from < value; });
        for (; it != table.end() && it->from <= range.last; ++it) {
            char32_t const mapped = unicode ? it->unicode : it->non_unicode;
            if (mapped == it->from)
                continue;
            removed.push_back(it->from);
            added.push_back({ mapped, mapped });
        }
    }
    if (removed.empty())
        return ranges;
    std::vector<Range> out;
    std::size_t k = 0;
    for (Range const& range : ranges) {
        char32_t start = range.first;
        bool open = true;
        while (k < removed.size() && removed[k] <= range.last) {
            char32_t const point = removed[k++];
            if (point > start)
                out.push_back({ start, point - 1 });
            if (point == std::numeric_limits<char32_t>::max()) {
                open = false;
                break;
            }
            start = point + 1;
        }
        if (open && start <= range.last)
            out.push_back({ start, range.last });
    }
    out.insert(out.end(), added.begin(), added.end());
    return normalized(std::move(out));
}

std::vector<Range> digit_ranges() { return { { '0', '9' } }; }

// \s is WhiteSpace (§12.2: TAB VT FF SP NBSP ZWNBSP and Zs) plus
// LineTerminator (§22.2.2.9 CharacterClassEscape :: s).
std::vector<Range> space_ranges()
{
    return { { 0x09, 0x0D }, { 0x20, 0x20 }, { 0xA0, 0xA0 }, { 0x1680, 0x1680 }, { 0x2000, 0x200A },
        { 0x2028, 0x2029 }, { 0x202F, 0x202F }, { 0x205F, 0x205F }, { 0x3000, 0x3000 }, { 0xFEFF, 0xFEFF } };
}

// WordCharacters (§22.2.2.9.3): the basic word characters and, under `u`
// with ignoreCase, every character whose canonical form is one of them
// (ſ and K), so that \w, \W and \b agree with the case folding.
std::vector<Range> word_ranges(bool unicode, bool ignore_case)
{
    std::vector<Range> ranges { { '0', '9' }, { 'A', 'Z' }, { '_', '_' }, { 'a', 'z' } };
    if (unicode && ignore_case) {
        for (CaseFoldEntry const& entry : case_fold_table())
            if (entry.unicode != entry.from && is_ascii_word(entry.unicode) && !is_ascii_word(entry.from))
                ranges.push_back({ entry.from, entry.from });
    }
    return normalized(std::move(ranges));
}

// The set a CharacterClassEscape letter (d D s S w W) stands for.
std::vector<Range> class_escape_ranges(char16_t letter, bool unicode, bool ignore_case)
{
    char32_t const max_char = unicode ? 0x10FFFF : 0xFFFF;
    switch (letter) {
    case u'd':
        return digit_ranges();
    case u'D':
        return complemented(digit_ranges(), max_char);
    case u's':
        return space_ranges();
    case u'S':
        return complemented(space_ranges(), max_char);
    case u'w':
        return word_ranges(unicode, ignore_case);
    default:
        return complemented(word_ranges(unicode, ignore_case), max_char);
    }
}

// ---- Unicode property escapes (§22.2.2.9 UnicodePropertyValueExpression) ----

namespace properties = ::sashfold::unicode_properties;

// The general categories by every name ECMA-262 accepts, each as the set
// of two-letter categories it covers (the single letters and LC group them).
struct CategoryName {
    char const* name;
    char const* categories; // two-letter codes run together
};

constexpr CategoryName category_names[] = {
    { "Cased_Letter", "LuLlLt" }, { "LC", "LuLlLt" },
    { "Close_Punctuation", "Pe" }, { "Pe", "Pe" },
    { "Connector_Punctuation", "Pc" }, { "Pc", "Pc" },
    { "Control", "Cc" }, { "Cc", "Cc" }, { "cntrl", "Cc" },
    { "Currency_Symbol", "Sc" }, { "Sc", "Sc" },
    { "Dash_Punctuation", "Pd" }, { "Pd", "Pd" },
    { "Decimal_Number", "Nd" }, { "Nd", "Nd" }, { "digit", "Nd" },
    { "Enclosing_Mark", "Me" }, { "Me", "Me" },
    { "Final_Punctuation", "Pf" }, { "Pf", "Pf" },
    { "Format", "Cf" }, { "Cf", "Cf" },
    { "Initial_Punctuation", "Pi" }, { "Pi", "Pi" },
    { "Letter", "LuLlLtLmLo" }, { "L", "LuLlLtLmLo" },
    { "Letter_Number", "Nl" }, { "Nl", "Nl" },
    { "Line_Separator", "Zl" }, { "Zl", "Zl" },
    { "Lowercase_Letter", "Ll" }, { "Ll", "Ll" },
    { "Mark", "MnMcMe" }, { "M", "MnMcMe" }, { "Combining_Mark", "MnMcMe" },
    { "Math_Symbol", "Sm" }, { "Sm", "Sm" },
    { "Modifier_Letter", "Lm" }, { "Lm", "Lm" },
    { "Modifier_Symbol", "Sk" }, { "Sk", "Sk" },
    { "Nonspacing_Mark", "Mn" }, { "Mn", "Mn" },
    { "Number", "NdNlNo" }, { "N", "NdNlNo" },
    { "Open_Punctuation", "Ps" }, { "Ps", "Ps" },
    { "Other", "CcCfCsCoCn" }, { "C", "CcCfCsCoCn" },
    { "Other_Letter", "Lo" }, { "Lo", "Lo" },
    { "Other_Number", "No" }, { "No", "No" },
    { "Other_Punctuation", "Po" }, { "Po", "Po" },
    { "Other_Symbol", "So" }, { "So", "So" },
    { "Paragraph_Separator", "Zp" }, { "Zp", "Zp" },
    { "Private_Use", "Co" }, { "Co", "Co" },
    { "Punctuation", "PcPdPsPePiPfPo" }, { "P", "PcPdPsPePiPfPo" }, { "punct", "PcPdPsPePiPfPo" },
    { "Separator", "ZsZlZp" }, { "Z", "ZsZlZp" },
    { "Space_Separator", "Zs" }, { "Zs", "Zs" },
    { "Spacing_Mark", "Mc" }, { "Mc", "Mc" },
    { "Surrogate", "Cs" }, { "Cs", "Cs" },
    { "Symbol", "SmScSkSo" }, { "S", "SmScSkSo" },
    { "Titlecase_Letter", "Lt" }, { "Lt", "Lt" },
    { "Unassigned", "Cn" }, { "Cn", "Cn" },
    { "Uppercase_Letter", "Lu" }, { "Lu", "Lu" },
};

std::optional<std::vector<Range>> general_category_ranges(std::string_view name)
{
    for (CategoryName const& entry : category_names) {
        if (name != entry.name)
            continue;
        std::string_view const wanted = entry.categories;
        std::vector<Range> ranges;
        std::size_t const runs = std::size(properties::general_category_runs);
        for (std::size_t i = 0; i < runs; ++i) {
            std::string_view const code = properties::general_category_codes[properties::general_category_runs[i].category];
            if (wanted.find(code) == std::string_view::npos)
                continue;
            char32_t const first = properties::general_category_runs[i].first;
            char32_t const last = i + 1 < runs ? properties::general_category_runs[i + 1].first - 1 : 0x10FFFF;
            ranges.push_back({ first, last });
        }
        return normalized(std::move(ranges));
    }
    return std::nullopt;
}

std::optional<std::vector<Range>> script_ranges(std::string_view name, bool extensions)
{
    std::optional<std::uint16_t> id;
    for (properties::ScriptName const& entry : properties::script_names)
        if (name == entry.name)
            id = entry.script;
    if (!id)
        return std::nullopt;
    std::vector<Range> ranges;
    for (properties::ScriptRange const& range : properties::script_ranges)
        if (range.script == *id)
            ranges.push_back({ range.first, range.last });
    if (ranges.empty() && (name == "Unknown" || name == "Zzzz")) {
        // Unknown is what no line of Scripts.txt claims.
        std::vector<Range> claimed;
        for (properties::ScriptRange const& range : properties::script_ranges)
            claimed.push_back({ range.first, range.last });
        return complemented(normalized(std::move(claimed)), 0x10FFFF);
    }
    if (!extensions)
        return normalized(std::move(ranges));
    // Script_Extensions: a code point with an entry belongs to the scripts
    // that entry lists instead of its own Script.
    std::vector<Range> overridden;
    std::vector<Range> listed;
    for (properties::ScriptExtension const& extension : properties::script_extension_ranges) {
        overridden.push_back({ extension.first, extension.last });
        for (std::uint32_t k = 0; k < extension.count; ++k)
            if (properties::script_extension_scripts[extension.offset + k] == *id)
                listed.push_back({ extension.first, extension.last });
    }
    std::vector<Range> const not_overridden = complemented(normalized(std::move(overridden)), 0x10FFFF);
    std::vector<Range> kept;
    for (Range const& range : normalized(std::move(ranges)))
        for (Range const& free : not_overridden) {
            char32_t const first = std::max(range.first, free.first);
            char32_t const last = std::min(range.last, free.last);
            if (first <= last)
                kept.push_back({ first, last });
        }
    kept.insert(kept.end(), listed.begin(), listed.end());
    return normalized(std::move(kept));
}

std::optional<std::vector<Range>> binary_property_ranges(std::string_view name)
{
    if (name == "Any")
        return std::vector<Range> { { 0, 0x10FFFF } };
    if (name == "ASCII")
        return std::vector<Range> { { 0, 0x7F } };
    if (name == "Assigned")
        return general_category_ranges("Cn").transform([](std::vector<Range> const& unassigned) { return complemented(unassigned, 0x10FFFF); });
    for (properties::BinaryProperty const& property : properties::binary_properties) {
        if (name != property.name && (property.alias[0] == '\0' || name != property.alias))
            continue;
        std::vector<Range> ranges;
        for (std::uint32_t k = 0; k < property.range_count; ++k) {
            properties::CodeRange const& range = properties::binary_property_ranges[property.first_range + k];
            ranges.push_back({ range.first, range.last });
        }
        return ranges;
    }
    return std::nullopt;
}

// `name` alone, or `name=value`. Nullopt is an unknown name or value.
std::optional<std::vector<Range>> property_escape_ranges(std::string_view expression)
{
    std::size_t const equals = expression.find('=');
    if (equals == std::string_view::npos) {
        if (auto const category = general_category_ranges(expression))
            return category;
        return binary_property_ranges(expression);
    }
    std::string_view const name = expression.substr(0, equals);
    std::string_view const value = expression.substr(equals + 1);
    if (name == "General_Category" || name == "gc")
        return general_category_ranges(value);
    if (name == "Script" || name == "sc")
        return script_ranges(value, false);
    if (name == "Script_Extensions" || name == "scx")
        return script_ranges(value, true);
    return std::nullopt;
}

// RegExpIdentifierName (§22.2.1) is IdentifierStart (IdentifierPart)*.
// Stand-ins for the lexer's ID_Start / ID_Continue tests: ASCII exactly,
// and above it any code point that is not a separator, control, format
// character or lone surrogate — marks may continue a name but not start
// one. The names a page writes are ASCII in practice.
bool is_identifier_start(char32_t c)
{
    if (c < 0x80)
        return is_ascii_letter(c) || c == '$' || c == '_';
    return !is_first_letter_skipped(c) && !is_surrogate(c) && !is_combining_mark(c);
}
bool is_identifier_part(char32_t c)
{
    if (c < 0x80)
        return is_ascii_word(c) || c == '$';
    if (c == 0x200C || c == 0x200D)
        return true;
    return !is_first_letter_skipped(c) && !is_surrogate(c);
}

void append_utf16(std::u16string& out, char32_t c)
{
    if (c > 0xFFFF) {
        c -= 0x10000;
        out.push_back(static_cast<char16_t>(0xD800 + (c >> 10)));
        out.push_back(static_cast<char16_t>(0xDC00 + (c & 0x3FF)));
    } else {
        out.push_back(static_cast<char16_t>(c));
    }
}

// ---------------------------------------------------------------- parsing

enum class NodeKind : std::uint8_t {
    Empty,
    Char,
    Any,
    Class,
    Backref,
    NamedBackref, // resolved to Backref or BackrefSet once the whole pattern is parsed
    BackrefSet,
    LineStart,
    LineEnd,
    WordBoundary,
    NotWordBoundary,
    Group,
    NonCapturingGroup,
    Lookahead,
    Alternation,
    Sequence,
    Repeat,
};

// What an instruction's `b` says beside the opcode: the character before the
// position is read (a lookbehind), letters match whatever their case, and
// ^ and $ hold at line ends. The last two, with `.` matching line ends, are
// the flags as they stand where the term is written, for a modifier group
// turns them on and off inside it (§22.2.1 RegularExpressionModifiers).
constexpr std::uint32_t reads_backward = 1;
constexpr std::uint32_t folds_case = 2;
constexpr std::uint32_t by_lines = 4;

struct Modes {
    bool ignore_case = false;
    bool multiline = false;
    bool dot_all = false;
};

struct Node {
    Modes modes;
    NodeKind kind = NodeKind::Empty;
    char32_t ch = 0; // Char
    std::uint32_t index = 0; // Class: class index; Group, Backref: group number
    bool negative = false; // Lookahead
    bool behind = false; // Lookahead: a lookbehind, whose body is matched from its end back to its start
    bool greedy = true; // Repeat
    std::uint32_t min = 0; // Repeat
    std::uint32_t max = 0;
    std::uint32_t first_group = 0; // Repeat: the capturing groups inside the body
    std::uint32_t last_group = 0;
    std::uint32_t child = 0; // Group, NonCapturingGroup, Lookahead, Repeat
    std::vector<std::uint32_t> children; // Alternation, Sequence
    std::vector<std::uint32_t> group_set; // BackrefSet: the groups sharing the name
};

// Where a named group sits: for each enclosing Disjunction, which of its
// Alternatives holds the group. Two groups may share a name only when
// some common Disjunction has them in different Alternatives, so that
// they can never both participate (§22.2.1.1 MightBothParticipate).
using AlternativePath = std::vector<std::pair<std::uint32_t, std::uint32_t>>;

bool might_both_participate(AlternativePath const& a, AlternativePath const& b)
{
    std::size_t const common = std::min(a.size(), b.size());
    for (std::size_t i = 0; i < common; ++i) {
        if (a[i].first != b[i].first)
            break;
        if (a[i].second != b[i].second)
            return false;
    }
    return true;
}

struct ClassAtom {
    bool is_set = false;
    char32_t ch = 0;
    std::vector<Range> set;
};

struct Escape {
    enum class Kind : std::uint8_t { Character, ClassEscape, Backslash, Property };
    Kind kind = Kind::Character;
    char32_t ch = 0;
    char16_t letter = 0; // ClassEscape: d D s S w W
    std::vector<Range> set; // Property: \p{…} or \P{…}
};

struct PendingName {
    std::uint32_t node = 0;
    std::u16string name;
    std::size_t offset = 0;
};

class PatternParser {
public:
    PatternParser(std::u16string_view pattern, RegexFlags flags)
        : m_pattern(pattern)
        , m_unicode(flags.unicode || flags.unicode_sets)
        , m_sets(flags.unicode_sets)
        , m_modes { flags.ignore_case, flags.multiline, flags.dot_all }
    {
    }

    bool parse();

    Regex::CompileError const& error() const { return m_error; }
    std::vector<Node> const& nodes() const { return m_nodes; }
    std::uint32_t root() const { return m_root; }
    std::vector<CharClass>& classes() { return m_classes; }
    std::uint32_t group_count() const { return m_group_index; }
    std::vector<std::pair<std::u16string, std::size_t>>& names() { return m_names; }

private:
    bool at_end() const { return m_pos >= m_pattern.size(); }
    char16_t unit() const { return m_pattern[m_pos]; }
    char16_t unit_at(std::size_t offset) const
    {
        return m_pos + offset < m_pattern.size() ? m_pattern[m_pos + offset] : u'\0';
    }
    bool at(char16_t c) const { return !at_end() && unit() == c; }
    bool error(std::string message, std::size_t offset)
    {
        if (!m_failed) {
            m_failed = true;
            m_error.message = std::move(message);
            m_error.offset = offset;
        }
        return false;
    }
    std::uint32_t make(Node node)
    {
        node.modes = m_modes;
        m_nodes.push_back(std::move(node));
        return static_cast<std::uint32_t>(m_nodes.size() - 1);
    }
    std::uint32_t make_simple(NodeKind kind)
    {
        Node node;
        node.kind = kind;
        return make(std::move(node));
    }
    std::uint32_t make_char(char32_t ch)
    {
        Node node;
        node.kind = NodeKind::Char;
        node.ch = ch;
        return make(std::move(node));
    }
    std::uint32_t make_class(std::vector<Range> ranges, bool negated)
    {
        CharClass cls;
        cls.ranges = normalized(std::move(ranges));
        if (m_modes.ignore_case)
            cls.ranges = canonicalized(cls.ranges, m_unicode);
        cls.negated = negated;
        m_classes.push_back(std::move(cls));
        Node node;
        node.kind = NodeKind::Class;
        node.index = static_cast<std::uint32_t>(m_classes.size() - 1);
        return make(std::move(node));
    }

    // One PatternCharacter: a code point under `u` (a surrogate pair is
    // one character there, §22.2.1.1), a code unit otherwise.
    char32_t read_pattern_char()
    {
        char16_t const first = m_pattern[m_pos++];
        if (m_unicode && is_high_surrogate(first) && !at_end() && is_low_surrogate(unit()))
            return combine_surrogates(first, m_pattern[m_pos++]);
        return first;
    }
    // Group names read code points in every mode (RegExpIdentifierName
    // joins a surrogate pair even without `u`).
    char32_t read_code_point()
    {
        char16_t const first = m_pattern[m_pos++];
        if (is_high_surrogate(first) && !at_end() && is_low_surrogate(unit()))
            return combine_surrogates(first, m_pattern[m_pos++]);
        return first;
    }

    void prescan();
    std::optional<std::uint32_t> parse_disjunction(int depth);
    std::optional<std::uint32_t> parse_alternative(int depth);
    std::optional<std::uint32_t> parse_term(int depth);
    std::optional<std::uint32_t> parse_group_body(int depth, std::size_t group_start);
    enum class Braced : std::uint8_t { NotQuantifier, Quantifier, Error };
    Braced parse_braced_quantifier(std::uint32_t& min, std::uint32_t& max);
    std::optional<std::uint32_t> parse_atom_escape();
    bool parse_escape(bool in_class, Escape& out);
    std::optional<char32_t> parse_unicode_escape(bool unicode_mode);
    char32_t parse_legacy_octal();
    std::optional<std::u16string> parse_group_name();
    std::optional<std::uint32_t> parse_class();
    bool parse_class_atom(ClassAtom& out);
    // What a class holds under `v`: characters, and strings of none or of
    // more than one.
    struct ClassSet {
        std::vector<Range> ranges;
        std::vector<std::u32string> strings;
    };
    std::optional<std::uint32_t> parse_set_class(int depth);
    bool parse_set_contents(int depth, ClassSet& out);
    bool parse_set_operand(int depth, ClassSet& out, std::optional<char32_t>& character);
    bool parse_set_character(char32_t& out);
    bool parse_class_strings(ClassSet& out);
    bool at_operator(char16_t c) const { return at(c) && unit_at(1) == c; }
    void fold(ClassSet& set) const;
    std::vector<Range> everything_but(std::vector<Range> ranges) const;

    std::u16string_view m_pattern;
    std::size_t m_pos = 0;
    bool m_unicode; // u or v: characters are code points
    bool m_sets; // v: classes nest, subtract and hold strings
    Modes m_modes; // as they stand at the current position
    std::uint32_t m_total_groups = 0; // from the prescan: what \N may refer to
    bool m_has_named_groups = false;
    std::uint32_t m_group_index = 0; // groups opened so far, in order
    std::vector<Node> m_nodes;
    std::vector<CharClass> m_classes;
    std::vector<std::pair<std::u16string, std::size_t>> m_names;
    std::vector<AlternativePath> m_name_paths; // parallel to m_names
    std::vector<PendingName> m_pending_names;
    AlternativePath m_path; // the alternatives enclosing the current position
    std::uint32_t m_next_disjunction = 0;
    std::uint32_t m_root = 0;
    Regex::CompileError m_error;
    bool m_failed = false;
};

// Whether \N is a backreference depends on how many groups the WHOLE
// pattern has (§22.2.1.1 counts CountLeftCapturingParensWithin the
// Pattern; Annex B.1.2 makes the rest a legacy octal escape), and whether
// \k is a reference depends on whether any group is named. Both are known
// before parsing by a pass that only tracks escapes and classes.
void PatternParser::prescan()
{
    std::size_t in_class = 0; // how many are open: they nest under `v`
    std::size_t const size = m_pattern.size();
    for (std::size_t i = 0; i < size; ++i) {
        char16_t const c = m_pattern[i];
        if (c == u'\\') {
            ++i;
            continue;
        }
        if (in_class) {
            if (c == u']')
                --in_class;
            else if (c == u'[' && m_sets)
                ++in_class;
            continue;
        }
        if (c == u'[') {
            in_class = 1;
            continue;
        }
        if (c != u'(')
            continue;
        if (i + 1 < size && m_pattern[i + 1] == u'?') {
            if (i + 3 < size && m_pattern[i + 2] == u'<' && m_pattern[i + 3] != u'=' && m_pattern[i + 3] != u'!') {
                ++m_total_groups;
                m_has_named_groups = true;
            }
            continue;
        }
        ++m_total_groups;
    }
}

bool PatternParser::parse()
{
    prescan();
    auto const root = parse_disjunction(0);
    if (!root)
        return false;
    if (!at_end())
        return error("Unmatched ')'", m_pos);
    // A named reference may precede its group (§22.2.1.1 checks the whole
    // pattern for the name), so they resolve after the parse. A name held
    // by several groups (in different alternatives) refers to whichever
    // of them participated.
    for (PendingName const& pending : m_pending_names) {
        std::vector<std::uint32_t> numbers;
        for (auto const& entry : m_names)
            if (entry.first == pending.name)
                numbers.push_back(static_cast<std::uint32_t>(entry.second));
        if (numbers.empty())
            return error("Invalid named capture referenced", pending.offset);
        Node& node = m_nodes[pending.node];
        if (numbers.size() == 1) {
            node.kind = NodeKind::Backref;
            node.index = numbers[0];
        } else {
            node.kind = NodeKind::BackrefSet;
            node.group_set = std::move(numbers);
        }
    }
    m_root = *root;
    return true;
}

std::optional<std::uint32_t> PatternParser::parse_disjunction(int depth)
{
    if (depth > max_nesting_depth) {
        error("Regular expression too deeply nested", m_pos);
        return std::nullopt;
    }
    std::uint32_t const disjunction = m_next_disjunction++;
    std::vector<std::uint32_t> alternatives;
    for (;;) {
        m_path.emplace_back(disjunction, static_cast<std::uint32_t>(alternatives.size()));
        auto const alternative = parse_alternative(depth);
        m_path.pop_back();
        if (!alternative)
            return std::nullopt;
        alternatives.push_back(*alternative);
        if (at(u'|')) {
            ++m_pos;
            continue;
        }
        break;
    }
    if (alternatives.size() == 1)
        return alternatives[0];
    Node node;
    node.kind = NodeKind::Alternation;
    node.children = std::move(alternatives);
    return make(std::move(node));
}

std::optional<std::uint32_t> PatternParser::parse_alternative(int depth)
{
    std::vector<std::uint32_t> terms;
    while (!at_end() && unit() != u'|' && unit() != u')') {
        auto const term = parse_term(depth);
        if (!term)
            return std::nullopt;
        terms.push_back(*term);
    }
    if (terms.empty())
        return make_simple(NodeKind::Empty);
    if (terms.size() == 1)
        return terms[0];
    Node node;
    node.kind = NodeKind::Sequence;
    node.children = std::move(terms);
    return make(std::move(node));
}

std::optional<std::uint32_t> PatternParser::parse_group_body(int depth, std::size_t group_start)
{
    auto const body = parse_disjunction(depth + 1);
    if (!body)
        return std::nullopt;
    if (!at(u')')) {
        error("Unterminated group", group_start);
        return std::nullopt;
    }
    ++m_pos;
    return body;
}

// QuantifierPrefix :: { DecimalDigits } | { DecimalDigits , } | { DecimalDigits , DecimalDigits }.
// Consumes the braces only when they form one of those; a `{` that does
// not is left for the caller (a literal under Annex B, an error under `u`).
PatternParser::Braced PatternParser::parse_braced_quantifier(std::uint32_t& min, std::uint32_t& max)
{
    std::size_t const start = m_pos;
    std::size_t i = m_pos + 1;
    auto const read_number = [&](std::uint32_t& out) {
        if (i >= m_pattern.size() || !is_decimal_digit(m_pattern[i]))
            return false;
        std::uint64_t value = 0;
        while (i < m_pattern.size() && is_decimal_digit(m_pattern[i])) {
            value = std::min<std::uint64_t>(value * 10 + (m_pattern[i] - u'0'), 1u << 30);
            ++i;
        }
        out = static_cast<std::uint32_t>(value);
        return true;
    };
    if (!read_number(min))
        return Braced::NotQuantifier;
    if (i < m_pattern.size() && m_pattern[i] == u'}') {
        max = min;
        ++i;
    } else {
        if (i >= m_pattern.size() || m_pattern[i] != u',')
            return Braced::NotQuantifier;
        ++i;
        if (i < m_pattern.size() && m_pattern[i] == u'}') {
            max = infinite;
            ++i;
        } else {
            if (!read_number(max))
                return Braced::NotQuantifier;
            if (i >= m_pattern.size() || m_pattern[i] != u'}')
                return Braced::NotQuantifier;
            ++i;
        }
    }
    m_pos = i;
    if (max != infinite && min > max) {
        error("numbers out of order in {} quantifier", start);
        return Braced::Error;
    }
    if (min > max_quantifier_bound || (max != infinite && max > max_quantifier_bound)) {
        error("Quantifier bound too large (above 65535)", start);
        return Braced::Error;
    }
    return Braced::Quantifier;
}

std::optional<std::uint32_t> PatternParser::parse_term(int depth)
{
    std::size_t const term_start = m_pos;
    std::uint32_t const groups_before = m_group_index;
    bool quantifiable = true;
    bool lookaround = false; // a quantifier on one that cannot take it is an Invalid quantifier
    std::optional<std::uint32_t> atom;
    char16_t const c = unit();
    switch (c) {
    case u'^':
        ++m_pos;
        atom = make_simple(NodeKind::LineStart);
        quantifiable = false;
        break;
    case u'$':
        ++m_pos;
        atom = make_simple(NodeKind::LineEnd);
        quantifiable = false;
        break;
    case u'\\':
        if (unit_at(1) == u'b' || unit_at(1) == u'B') {
            atom = make_simple(unit_at(1) == u'b' ? NodeKind::WordBoundary : NodeKind::NotWordBoundary);
            m_pos += 2;
            quantifiable = false;
            break;
        }
        ++m_pos;
        atom = parse_atom_escape();
        break;
    case u'(': {
        if (unit_at(1) == u'?') {
            char16_t const kind = unit_at(2);
            if (kind == u'=' || kind == u'!') {
                m_pos += 3;
                auto const body = parse_group_body(depth, term_start);
                if (!body)
                    return std::nullopt;
                Node node;
                node.kind = NodeKind::Lookahead;
                node.negative = kind == u'!';
                node.child = *body;
                atom = make(std::move(node));
                // Annex B.1.2: a lookahead is a QuantifiableAssertion
                // outside `u` mode; under `u` a quantifier on it is an error.
                quantifiable = !m_unicode;
                lookaround = true;
                break;
            }
            if (kind == u'<' && (unit_at(3) == u'=' || unit_at(3) == u'!')) {
                // A lookbehind is an Assertion and never a QuantifiableAssertion,
                // in `u` mode or out of it (Annex B.1.2 only opens lookahead).
                bool const negative = unit_at(3) == u'!';
                m_pos += 4;
                auto const body = parse_group_body(depth, term_start);
                if (!body)
                    return std::nullopt;
                Node node;
                node.kind = NodeKind::Lookahead;
                node.negative = negative;
                node.behind = true;
                node.child = *body;
                atom = make(std::move(node));
                quantifiable = false;
                lookaround = true;
                break;
            }
            if (kind == u':') {
                m_pos += 3;
                auto const body = parse_group_body(depth, term_start);
                if (!body)
                    return std::nullopt;
                Node node;
                node.kind = NodeKind::NonCapturingGroup;
                node.child = *body;
                atom = make(std::move(node));
                break;
            }
            if (kind == u'i' || kind == u'm' || kind == u's' || kind == u'-') {
                // (?ims-ims:…): the flags turned on, then those turned off,
                // each named once, and not none at all.
                m_pos += 2;
                Modes inside = m_modes;
                bool off = false;
                std::u16string seen;
                while (!at_end() && unit() != u':') {
                    char16_t const letter = m_pattern[m_pos++];
                    if (letter == u'-' && !off) {
                        off = true;
                        continue;
                    }
                    bool* const mode = letter == u'i' ? &inside.ignore_case
                        : letter == u'm'              ? &inside.multiline
                        : letter == u's'              ? &inside.dot_all
                                                      : nullptr;
                    if (!mode || seen.find(letter) != std::u16string::npos) {
                        error("Invalid group", term_start);
                        return std::nullopt;
                    }
                    seen += letter;
                    *mode = !off;
                }
                if (at_end() || seen.empty()) {
                    error("Invalid group", term_start);
                    return std::nullopt;
                }
                ++m_pos;
                Modes const outside = std::exchange(m_modes, inside);
                auto const body = parse_group_body(depth, term_start);
                m_modes = outside;
                if (!body)
                    return std::nullopt;
                Node node;
                node.kind = NodeKind::NonCapturingGroup;
                node.child = *body;
                atom = make(std::move(node));
                break;
            }
            if (kind == u'<') {
                m_pos += 3;
                auto const name = parse_group_name();
                if (!name)
                    return std::nullopt;
                for (std::size_t k = 0; k < m_names.size(); ++k) {
                    if (m_names[k].first == *name && might_both_participate(m_name_paths[k], m_path)) {
                        error("Duplicate capture group name", term_start);
                        return std::nullopt;
                    }
                }
                std::uint32_t const number = ++m_group_index;
                m_names.emplace_back(*name, number);
                m_name_paths.push_back(m_path);
                auto const body = parse_group_body(depth, term_start);
                if (!body)
                    return std::nullopt;
                Node node;
                node.kind = NodeKind::Group;
                node.index = number;
                node.child = *body;
                atom = make(std::move(node));
                break;
            }
            error("Invalid group", term_start);
            return std::nullopt;
        }
        ++m_pos;
        std::uint32_t const number = ++m_group_index;
        auto const body = parse_group_body(depth, term_start);
        if (!body)
            return std::nullopt;
        Node node;
        node.kind = NodeKind::Group;
        node.index = number;
        node.child = *body;
        atom = make(std::move(node));
        break;
    }
    case u'*':
    case u'+':
    case u'?':
        error("Nothing to repeat", term_start);
        return std::nullopt;
    case u'{': {
        // Annex B.1.2: a `{` that does not open a quantifier is a literal
        // (ExtendedPatternCharacter); one that does, with nothing before
        // it, is InvalidBracedQuantifier — an error in every mode.
        std::uint32_t min = 0;
        std::uint32_t max = 0;
        Braced const braced = parse_braced_quantifier(min, max);
        if (braced == Braced::Error)
            return std::nullopt;
        if (braced == Braced::Quantifier) {
            error("Nothing to repeat", term_start);
            return std::nullopt;
        }
        if (m_unicode) {
            error("Lone quantifier brackets", term_start);
            return std::nullopt;
        }
        ++m_pos;
        atom = make_char(u'{');
        break;
    }
    case u']':
    case u'}':
        if (m_unicode) {
            error("Lone quantifier brackets", term_start);
            return std::nullopt;
        }
        ++m_pos;
        atom = make_char(c);
        break;
    case u'.':
        ++m_pos;
        atom = make_simple(NodeKind::Any);
        break;
    case u'[':
        atom = m_sets ? parse_set_class(depth) : parse_class();
        break;
    default:
        atom = make_char(read_pattern_char());
        break;
    }
    if (!atom)
        return std::nullopt;
    if (at_end())
        return atom;

    std::uint32_t min = 0;
    std::uint32_t max = 0;
    bool has_quantifier = false;
    std::size_t const quantifier_start = m_pos;
    switch (unit()) {
    case u'*':
        min = 0;
        max = infinite;
        has_quantifier = true;
        ++m_pos;
        break;
    case u'+':
        min = 1;
        max = infinite;
        has_quantifier = true;
        ++m_pos;
        break;
    case u'?':
        min = 0;
        max = 1;
        has_quantifier = true;
        ++m_pos;
        break;
    case u'{': {
        Braced const braced = parse_braced_quantifier(min, max);
        if (braced == Braced::Error)
            return std::nullopt;
        if (braced == Braced::Quantifier) {
            has_quantifier = true;
        } else if (m_unicode) {
            error("Incomplete quantifier", quantifier_start);
            return std::nullopt;
        }
        break;
    }
    default:
        break;
    }
    if (!has_quantifier)
        return atom;
    if (!quantifiable) {
        error(lookaround ? "Invalid quantifier" : "Nothing to repeat", term_start);
        return std::nullopt;
    }
    Node node;
    node.kind = NodeKind::Repeat;
    node.child = *atom;
    node.min = min;
    node.max = max;
    node.greedy = true;
    if (at(u'?')) {
        ++m_pos;
        node.greedy = false;
    }
    node.first_group = groups_before + 1;
    node.last_group = m_group_index;
    return make(std::move(node));
}

// AtomEscape (§22.2.1): after the backslash. Backreferences and \k are
// decided here; everything else is a CharacterEscape or class escape
// shared with character classes.
std::optional<std::uint32_t> PatternParser::parse_atom_escape()
{
    std::size_t const escape_start = m_pos - 1;
    if (at_end()) {
        error("\\ at end of pattern", escape_start);
        return std::nullopt;
    }
    char16_t const c = unit();
    if (c >= u'1' && c <= u'9') {
        std::size_t const digits_start = m_pos;
        std::uint64_t number = 0;
        while (!at_end() && is_decimal_digit(unit())) {
            number = std::min<std::uint64_t>(number * 10 + (unit() - u'0'), 1u << 30);
            ++m_pos;
        }
        if (number <= m_total_groups) {
            Node node;
            node.kind = NodeKind::Backref;
            node.index = static_cast<std::uint32_t>(number);
            return make(std::move(node));
        }
        if (m_unicode) {
            error("Invalid escape", escape_start);
            return std::nullopt;
        }
        // Annex B.1.2: not a group the pattern has, so it is a legacy
        // octal escape (or the identity escape of 8 or 9) instead.
        m_pos = digits_start;
    } else if (c == u'k' && (m_unicode || m_has_named_groups)) {
        ++m_pos;
        if (!at(u'<')) {
            error("Invalid named reference", escape_start);
            return std::nullopt;
        }
        ++m_pos;
        auto const name = parse_group_name();
        if (!name)
            return std::nullopt;
        Node node;
        node.kind = NodeKind::NamedBackref;
        std::uint32_t const index = make(std::move(node));
        m_pending_names.push_back({ index, *name, escape_start });
        return index;
    }
    Escape escape;
    if (!parse_escape(false, escape))
        return std::nullopt;
    switch (escape.kind) {
    case Escape::Kind::Character:
        return make_char(escape.ch);
    case Escape::Kind::ClassEscape:
        return make_class(class_escape_ranges(escape.letter, m_unicode, m_modes.ignore_case), false);
    case Escape::Kind::Backslash:
        return make_char(u'\\');
    case Escape::Kind::Property:
        return make_class(std::move(escape.set), false);
    }
    return std::nullopt;
}

// CharacterEscape and CharacterClassEscape (§22.2.1), plus what Annex
// B.1.2 adds outside `u` mode: identity escapes for anything, legacy
// octal escapes, and `\c` with no letter after it, which leaves the
// backslash as a literal and the `c` to be read again as itself.
bool PatternParser::parse_escape(bool in_class, Escape& out)
{
    std::size_t const escape_start = m_pos - 1;
    if (at_end())
        return error("\\ at end of pattern", escape_start);
    char16_t const c = unit();
    out.kind = Escape::Kind::Character;
    switch (c) {
    case u'd':
    case u'D':
    case u's':
    case u'S':
    case u'w':
    case u'W':
        ++m_pos;
        out.kind = Escape::Kind::ClassEscape;
        out.letter = c;
        return true;
    case u'p':
    case u'P':
        if (m_unicode) {
            ++m_pos;
            if (!at(u'{'))
                return error("Invalid property name", escape_start);
            std::size_t const name_start = ++m_pos;
            while (!at_end() && unit() != u'}')
                ++m_pos;
            if (at_end())
                return error("Invalid property name", escape_start);
            std::string expression;
            for (std::size_t i = name_start; i < m_pos; ++i) {
                char16_t const unit_i = m_pattern[i];
                bool const allowed = is_ascii_letter(unit_i) || is_decimal_digit(unit_i) || unit_i == u'_' || unit_i == u'=';
                if (!allowed)
                    return error("Invalid property name", escape_start);
                expression.push_back(static_cast<char>(unit_i));
            }
            ++m_pos; // }
            std::optional<std::vector<Range>> set = property_escape_ranges(expression);
            if (!set)
                return error("Invalid property name", escape_start);
            out.kind = Escape::Kind::Property;
            out.set = normalized(std::move(*set));
            if (c == u'P')
                out.set = complemented(out.set, 0x10FFFF);
            return true;
        }
        ++m_pos;
        out.ch = c;
        return true;
    case u'b': // only reached inside a class: ClassEscape :: b is backspace
        ++m_pos;
        out.ch = 0x08;
        return true;
    case u'-':
        // ClassEscape :: [+UnicodeMode] -; an identity escape otherwise.
        if (m_unicode && !in_class)
            return error("Invalid escape", escape_start);
        ++m_pos;
        out.ch = u'-';
        return true;
    case u'c': {
        char16_t const next = unit_at(1);
        if (is_ascii_letter(next)) {
            m_pos += 2;
            out.ch = next % 32;
            return true;
        }
        // Annex B.1.2 ClassControlLetter: a digit or _ after \c in a class.
        if (in_class && !m_unicode && (is_decimal_digit(next) || next == u'_')) {
            m_pos += 2;
            out.ch = next % 32;
            return true;
        }
        if (m_unicode)
            return error("Invalid unicode escape", escape_start);
        out.kind = Escape::Kind::Backslash;
        return true;
    }
    case u'0':
        if (is_decimal_digit(unit_at(1))) {
            // \0 followed by a digit: CharacterEscape :: 0 [lookahead ∉
            // DecimalDigit] fails, so under `u` it is an error and under
            // Annex B a LegacyOctalEscapeSequence.
            if (m_unicode)
                return error("Invalid decimal escape", escape_start);
            out.ch = parse_legacy_octal();
            return true;
        }
        ++m_pos;
        out.ch = 0;
        return true;
    case u'1':
    case u'2':
    case u'3':
    case u'4':
    case u'5':
    case u'6':
    case u'7':
        if (m_unicode)
            return error(in_class ? "Invalid class escape" : "Invalid escape", escape_start);
        out.ch = parse_legacy_octal();
        return true;
    case u'8':
    case u'9':
        if (m_unicode)
            return error(in_class ? "Invalid class escape" : "Invalid escape", escape_start);
        ++m_pos;
        out.ch = c;
        return true;
    case u'x':
        if (is_hex_digit(unit_at(1)) && is_hex_digit(unit_at(2))) {
            out.ch = hex_value(unit_at(1)) * 16 + hex_value(unit_at(2));
            m_pos += 3;
            return true;
        }
        if (m_unicode)
            return error("Invalid escape", escape_start);
        ++m_pos;
        out.ch = u'x';
        return true;
    case u'u': {
        ++m_pos;
        std::size_t const after_u = m_pos;
        auto const value = parse_unicode_escape(m_unicode);
        if (value) {
            out.ch = *value;
            return true;
        }
        if (m_unicode)
            return error("Invalid Unicode escape", escape_start);
        m_pos = after_u;
        out.ch = u'u';
        return true;
    }
    case u't':
        ++m_pos;
        out.ch = 0x09;
        return true;
    case u'n':
        ++m_pos;
        out.ch = 0x0A;
        return true;
    case u'v':
        ++m_pos;
        out.ch = 0x0B;
        return true;
    case u'f':
        ++m_pos;
        out.ch = 0x0C;
        return true;
    case u'r':
        ++m_pos;
        out.ch = 0x0D;
        return true;
    case u'k':
        // Inside a class, or outside one with no named groups: an identity
        // escape only when Annex B applies and no group is named
        // (SourceCharacterIdentityEscape[+NamedCaptureGroups] excludes k).
        if (m_unicode || m_has_named_groups)
            return error("Invalid escape", escape_start);
        ++m_pos;
        out.ch = u'k';
        return true;
    default:
        break;
    }
    if (is_syntax_character(c) || c == u'/') {
        ++m_pos;
        out.ch = c;
        return true;
    }
    if (m_unicode)
        return error("Invalid escape", escape_start);
    out.ch = read_pattern_char();
    return true;
}

// LegacyOctalEscapeSequence (Annex B.1.2): up to three digits, but a first
// digit of 4–7 takes at most one more so the value stays below 256.
char32_t PatternParser::parse_legacy_octal()
{
    char32_t value = unit() - u'0';
    ++m_pos;
    if (at_end() || !is_octal_digit(unit()))
        return value;
    value = value * 8 + (unit() - u'0');
    ++m_pos;
    if (value >= 32 || at_end() || !is_octal_digit(unit()))
        return value;
    value = value * 8 + (unit() - u'0');
    ++m_pos;
    return value;
}

// RegExpUnicodeEscapeSequence after the `u`. In Unicode mode: u{…} or
// uHHHH, with a lead-and-trail pair of the latter joined (§22.2.1). Without
// it: uHHHH only. Consumes nothing on failure.
std::optional<char32_t> PatternParser::parse_unicode_escape(bool unicode_mode)
{
    std::size_t const start = m_pos;
    if (unicode_mode && at(u'{')) {
        std::size_t i = m_pos + 1;
        char32_t value = 0;
        std::size_t digits = 0;
        while (i < m_pattern.size() && is_hex_digit(m_pattern[i])) {
            value = value * 16 + hex_value(m_pattern[i]);
            ++digits;
            ++i;
            if (value > 0x10FFFF)
                return std::nullopt;
        }
        if (digits == 0 || i >= m_pattern.size() || m_pattern[i] != u'}')
            return std::nullopt;
        m_pos = i + 1;
        return value;
    }
    auto const four_hex = [&](std::size_t from, char32_t& out) {
        if (from + 4 > m_pattern.size())
            return false;
        char32_t value = 0;
        for (std::size_t k = 0; k < 4; ++k) {
            if (!is_hex_digit(m_pattern[from + k]))
                return false;
            value = value * 16 + hex_value(m_pattern[from + k]);
        }
        out = value;
        return true;
    };
    char32_t value = 0;
    if (!four_hex(start, value))
        return std::nullopt;
    m_pos = start + 4;
    if (unicode_mode && is_high_surrogate(value) && unit_at(0) == u'\\' && unit_at(1) == u'u') {
        char32_t low = 0;
        if (four_hex(m_pos + 2, low) && is_low_surrogate(low)) {
            m_pos += 6;
            return combine_surrogates(value, low);
        }
    }
    return value;
}

// GroupName :: < RegExpIdentifierName >, after the `<`.
std::optional<std::u16string> PatternParser::parse_group_name()
{
    std::size_t const name_start = m_pos;
    std::u16string name;
    bool first = true;
    for (;;) {
        if (at_end()) {
            error("Invalid capture group name", name_start);
            return std::nullopt;
        }
        if (unit() == u'>') {
            ++m_pos;
            break;
        }
        char32_t code_point = 0;
        if (unit() == u'\\') {
            ++m_pos;
            std::optional<char32_t> escaped;
            if (at(u'u')) {
                ++m_pos;
                escaped = parse_unicode_escape(true);
            }
            if (!escaped) {
                error("Invalid capture group name", name_start);
                return std::nullopt;
            }
            code_point = *escaped;
        } else {
            code_point = read_code_point();
        }
        if (first ? !is_identifier_start(code_point) : !is_identifier_part(code_point)) {
            error("Invalid capture group name", name_start);
            return std::nullopt;
        }
        append_utf16(name, code_point);
        first = false;
    }
    if (name.empty()) {
        error("Invalid capture group name", name_start);
        return std::nullopt;
    }
    return name;
}

// CharacterClass :: [ ClassContents ] and [^ ClassContents ].
std::optional<std::uint32_t> PatternParser::parse_class()
{
    std::size_t const class_start = m_pos;
    ++m_pos;
    bool negated = false;
    if (at(u'^')) {
        ++m_pos;
        negated = true;
    }
    std::vector<Range> ranges;
    auto const add_atom = [&](ClassAtom const& atom) {
        if (atom.is_set)
            ranges.insert(ranges.end(), atom.set.begin(), atom.set.end());
        else
            ranges.push_back({ atom.ch, atom.ch });
    };
    for (;;) {
        if (at_end()) {
            error("Unterminated character class", class_start);
            return std::nullopt;
        }
        if (unit() == u']') {
            ++m_pos;
            break;
        }
        std::size_t const atom_start = m_pos;
        ClassAtom first;
        if (!parse_class_atom(first))
            return std::nullopt;
        // NonemptyClassRanges :: ClassAtom - ClassAtom ClassContents: a dash
        // opens a range when anything but the closing bracket follows it (a
        // pattern may hold a real U+0000, so this cannot lean on unit_at's
        // end-of-pattern stand-in).
        if (at(u'-') && m_pos + 1 < m_pattern.size() && m_pattern[m_pos + 1] != u']') {
            ++m_pos;
            ClassAtom second;
            if (!parse_class_atom(second))
                return std::nullopt;
            if (first.is_set || second.is_set) {
                // NonemptyClassRangesNoDash with a class escape on either
                // side is an error under `u`; Annex B.1.2 reads the three
                // pieces as themselves instead.
                if (m_unicode) {
                    error("Invalid character class", atom_start);
                    return std::nullopt;
                }
                add_atom(first);
                ranges.push_back({ u'-', u'-' });
                add_atom(second);
                continue;
            }
            if (first.ch > second.ch) {
                error("Range out of order in character class", atom_start);
                return std::nullopt;
            }
            ranges.push_back({ first.ch, second.ch });
            continue;
        }
        add_atom(first);
    }
    return make_class(std::move(ranges), negated);
}

bool PatternParser::parse_class_atom(ClassAtom& out)
{
    out.is_set = false;
    if (unit() != u'\\') {
        out.ch = read_pattern_char();
        return true;
    }
    ++m_pos;
    Escape escape;
    if (!parse_escape(true, escape))
        return false;
    switch (escape.kind) {
    case Escape::Kind::Character:
        out.ch = escape.ch;
        return true;
    case Escape::Kind::ClassEscape:
        out.is_set = true;
        out.set = class_escape_ranges(escape.letter, m_unicode, m_modes.ignore_case);
        return true;
    case Escape::Kind::Backslash:
        out.ch = u'\\';
        return true;
    case Escape::Kind::Property:
        out.is_set = true;
        out.set = std::move(escape.set);
        return true;
    }
    return false;
}

// --- Classes under `v` (§22.2.1 ClassSetExpression) ---

// Both sides of a set operation are compared by their canonical characters
// when letters match whatever their case (MaybeSimpleCaseFolding).
void PatternParser::fold(ClassSet& set) const
{
    set.ranges = normalized(std::move(set.ranges));
    if (m_modes.ignore_case) {
        set.ranges = canonicalized(set.ranges, true);
        for (std::u32string& text : set.strings) {
            for (char32_t& c : text)
                c = canonicalize_unicode(c);
        }
    }
    std::sort(set.strings.begin(), set.strings.end());
    set.strings.erase(std::unique(set.strings.begin(), set.strings.end()), set.strings.end());
}

// The complement of a folded set: of the canonical characters alone when
// letters match whatever their case, since no other is ever asked about.
std::vector<Range> PatternParser::everything_but(std::vector<Range> ranges) const
{
    if (m_modes.ignore_case) {
        for (CaseFoldEntry const& entry : case_fold_table()) {
            if (entry.unicode != entry.from)
                ranges.push_back({ entry.from, entry.from });
        }
        ranges = normalized(std::move(ranges));
    }
    return complemented(ranges, 0x10FFFF);
}

std::optional<std::uint32_t> PatternParser::parse_set_class(int depth)
{
    std::size_t const class_start = m_pos;
    bool const negated = unit_at(1) == u'^';
    m_pos += negated ? 2 : 1;
    ClassSet set;
    if (!parse_set_contents(depth + 1, set))
        return std::nullopt;
    if (negated && !set.strings.empty()) {
        error("Negated character class may contain strings", class_start);
        return std::nullopt;
    }
    std::uint32_t const characters = make_class(std::move(set.ranges), negated);
    if (set.strings.empty())
        return characters;
    // The longest string first, the single characters among the rest by
    // their length of one, the empty string last (§22.2.2.8).
    std::stable_sort(set.strings.begin(), set.strings.end(), [](std::u32string const& a, std::u32string const& b) { return a.size() > b.size(); });
    Node choice;
    choice.kind = NodeKind::Alternation;
    bool empty = false;
    for (std::u32string const& text : set.strings) {
        if (text.empty()) {
            empty = true;
            continue;
        }
        Node sequence;
        sequence.kind = NodeKind::Sequence;
        for (char32_t const c : text)
            sequence.children.push_back(make_char(c));
        choice.children.push_back(make(std::move(sequence)));
    }
    choice.children.push_back(characters);
    if (empty)
        choice.children.push_back(make_simple(NodeKind::Empty));
    Node group;
    group.kind = NodeKind::NonCapturingGroup;
    group.child = make(std::move(choice));
    return make(std::move(group));
}

// ClassUnion, ClassIntersection or ClassSubtraction up to and with the
// closing bracket: one kind of operator to a class.
bool PatternParser::parse_set_contents(int depth, ClassSet& out)
{
    std::size_t const start = m_pos;
    if (depth > max_nesting_depth)
        return error("Regular expression too large", start);
    enum class Kind : std::uint8_t { First, Union, Intersection, Subtraction };
    Kind kind = Kind::First;
    for (;;) {
        if (at_end())
            return error("Unterminated character class", start);
        if (unit() == u']') {
            ++m_pos;
            fold(out);
            return true;
        }
        bool const intersects = at_operator(u'&');
        bool const subtracts = !intersects && at_operator(u'-');
        if (intersects || subtracts) {
            Kind const asked = intersects ? Kind::Intersection : Kind::Subtraction;
            // An operator stands between two operands and is the class's only kind.
            if (m_pos == start || (kind != Kind::First && kind != asked))
                return error("Invalid set operation in character class", m_pos);
            kind = asked;
            m_pos += 2;
            if (intersects && at(u'&'))
                return error("Invalid character in character class", m_pos);
            ClassSet right;
            std::optional<char32_t> character;
            if (at_end() || !parse_set_operand(depth, right, character))
                return error("Invalid set operation in character class", m_pos);
            fold(out);
            fold(right);
            std::vector<Range> const others = intersects ? complemented(right.ranges, 0x10FFFF) : right.ranges;
            // a minus b is everything outside (what is outside a, or in b).
            std::vector<Range> outside = complemented(out.ranges, 0x10FFFF);
            outside.insert(outside.end(), others.begin(), others.end());
            out.ranges = complemented(normalized(std::move(outside)), 0x10FFFF);
            std::erase_if(out.strings, [&](std::u32string const& text) {
                return std::binary_search(right.strings.begin(), right.strings.end(), text) != intersects;
            });
            continue;
        }
        if (kind == Kind::Intersection || kind == Kind::Subtraction)
            return error("Invalid set operation in character class", m_pos);
        bool const first = m_pos == start;
        std::size_t const operand_start = m_pos;
        std::optional<char32_t> character;
        if (!parse_set_operand(depth, out, character))
            return false;
        if (character && at(u'-') && unit_at(1) != u'-') {
            ++m_pos;
            char32_t last = 0;
            if (at_end() || !parse_set_character(last))
                return error("Invalid character class", operand_start);
            if (*character > last)
                return error("Range out of order in character class", operand_start);
            out.ranges.push_back({ *character, last });
            kind = Kind::Union;
            continue;
        }
        // A lone operand may yet be the left side of an operator.
        if (!first)
            kind = Kind::Union;
    }
}

// ClassSetOperand: a nested class, a \q{…}, an escape that names a set, or
// one character, which is also said, for a range may start there. What it
// holds is added to `out`.
bool PatternParser::parse_set_operand(int depth, ClassSet& out, std::optional<char32_t>& character)
{
    if (unit() == u'[') {
        std::size_t const start = m_pos;
        bool const negated = unit_at(1) == u'^';
        m_pos += negated ? 2 : 1;
        ClassSet inner;
        if (!parse_set_contents(depth + 1, inner))
            return false;
        if (negated) {
            if (!inner.strings.empty())
                return error("Negated character class may contain strings", start);
            inner.ranges = everything_but(std::move(inner.ranges));
        }
        out.ranges.insert(out.ranges.end(), inner.ranges.begin(), inner.ranges.end());
        out.strings.insert(out.strings.end(), inner.strings.begin(), inner.strings.end());
        return true;
    }
    if (unit() == u'\\') {
        char16_t const letter = unit_at(1);
        if (letter == u'q') {
            m_pos += 2;
            return parse_class_strings(out);
        }
        if (letter == u'd' || letter == u'D' || letter == u's' || letter == u'S' || letter == u'w' || letter == u'W' || letter == u'p' || letter == u'P') {
            ++m_pos;
            Escape escape;
            if (!parse_escape(true, escape))
                return false;
            std::vector<Range> set
                = escape.kind == Escape::Kind::Property ? std::move(escape.set) : class_escape_ranges(escape.letter, true, m_modes.ignore_case);
            // The capital ones are the complement of the set already folded.
            if (m_modes.ignore_case && (letter == u'D' || letter == u'S' || letter == u'W' || letter == u'P'))
                set = everything_but(canonicalized(complemented(normalized(std::move(set)), 0x10FFFF), true));
            out.ranges.insert(out.ranges.end(), set.begin(), set.end());
            return true;
        }
    }
    char32_t c = 0;
    if (!parse_set_character(c))
        return false;
    character = c;
    out.ranges.push_back({ c, c });
    return true;
}

// ClassSetCharacter: the characters that mean something in a class, and the
// pairs kept for later, only behind a backslash.
bool PatternParser::parse_set_character(char32_t& out)
{
    static constexpr std::u16string_view doubled = u"&!#$%*+,.:;<=>?@^`~";
    static constexpr std::u16string_view syntax = u"()[]{}/-|";
    static constexpr std::u16string_view punctuation = u"&-!#%,:;<=>@`~";
    std::size_t const start = m_pos;
    char16_t const c = unit();
    if (c != u'\\') {
        if (syntax.find(c) != std::u16string_view::npos)
            return error("Invalid character in character class", start);
        if (doubled.find(c) != std::u16string_view::npos && m_pos + 1 < m_pattern.size() && unit_at(1) == c)
            return error("Invalid set operation in character class", start);
        out = read_pattern_char();
        return true;
    }
    ++m_pos;
    if (!at_end() && punctuation.find(unit()) != std::u16string_view::npos) {
        out = m_pattern[m_pos++];
        return true;
    }
    Escape escape;
    if (!parse_escape(true, escape))
        return false;
    if (escape.kind != Escape::Kind::Character)
        return error("Invalid character class", start);
    out = escape.ch;
    return true;
}

// \q{abc|d|}: strings, one of a single character being that character.
bool PatternParser::parse_class_strings(ClassSet& out)
{
    std::size_t const start = m_pos;
    if (!at(u'{'))
        return error("Invalid escape", start);
    ++m_pos;
    std::u32string text;
    for (;;) {
        if (at_end())
            return error("Invalid escape", start);
        if (unit() == u'|' || unit() == u'}') {
            if (text.size() == 1)
                out.ranges.push_back({ text[0], text[0] });
            else
                out.strings.push_back(text);
            text.clear();
            if (m_pattern[m_pos++] == u'}')
                return true;
            continue;
        }
        char32_t c = 0;
        if (!parse_set_character(c))
            return false;
        text += c;
    }
}

// ------------------------------------------------------------- compiling

class CodeGenerator {
public:
    CodeGenerator(PatternParser const& parser, RegexProgram& program)
        : m_nodes(parser.nodes())
        , m_program(program)
        , m_unicode(program.flags.unicode || program.flags.unicode_sets)
    {
    }

    void generate(std::uint32_t root)
    {
        emit(root);
        add({ Op::Match, 0, 0 });
        m_program.register_count = static_cast<std::uint32_t>(2 * (m_program.group_count + 1) + 2 * m_program.loops.size());
    }

private:
    std::uint32_t add(Instruction instruction)
    {
        m_program.code.push_back(instruction);
        return static_cast<std::uint32_t>(m_program.code.size() - 1);
    }
    std::uint32_t here() const { return static_cast<std::uint32_t>(m_program.code.size()); }

    char32_t canonical(char32_t ch) const
    {
        return m_unicode ? canonicalize_unicode(ch) : canonicalize_non_unicode(ch);
    }

    // A body that is one character wide and owns no capture, seen through
    // any (?:…) wrapping: the loop over it needs no per-iteration state.
    std::optional<std::uint32_t> single_character(std::uint32_t index) const
    {
        Node const* node = &m_nodes[index];
        if (m_backward) // the simple loops read forward only
            return std::nullopt;
        while (node->kind == NodeKind::NonCapturingGroup)
            node = &m_nodes[node->child];
        if (node->kind == NodeKind::Char || node->kind == NodeKind::Any || node->kind == NodeKind::Class)
            return static_cast<std::uint32_t>(node - m_nodes.data());
        return std::nullopt;
    }

    // An instruction's `b`: in a lookbehind (m_backward) the consuming ones
    // read the character before the position and step back over it.
    std::uint32_t marks_of(Node const& node) const
    {
        return (m_backward ? reads_backward : 0) | (node.modes.ignore_case ? folds_case : 0) | (node.modes.multiline ? by_lines : 0);
    }
    void emit_single(Node const& node)
    {
        std::uint32_t const how = marks_of(node);
        switch (node.kind) {
        case NodeKind::Char:
            add({ Op::Char, node.modes.ignore_case ? canonical(node.ch) : node.ch, how });
            break;
        case NodeKind::Any:
            add({ node.modes.dot_all ? Op::AnyAll : Op::Any, 0, how });
            break;
        default:
            add({ Op::Class, node.index, how });
            break;
        }
    }

    // Recursion here follows the tree the parser built, whose depth the
    // parser capped; a level of grouping adds at most a few frames.
    void emit(std::uint32_t index)
    {
        Node const& node = m_nodes[index];
        switch (node.kind) {
        case NodeKind::Empty:
            break;
        case NodeKind::Char:
        case NodeKind::Any:
        case NodeKind::Class:
            emit_single(node);
            break;
        case NodeKind::Backref:
        case NodeKind::NamedBackref:
            add({ Op::Backref, node.index, marks_of(node) });
            break;
        case NodeKind::BackrefSet:
            m_program.backref_sets.push_back(node.group_set);
            add({ Op::BackrefSet, static_cast<std::uint32_t>(m_program.backref_sets.size() - 1), marks_of(node) });
            break;
        case NodeKind::LineStart:
            add({ Op::LineStart, 0, marks_of(node) });
            break;
        case NodeKind::LineEnd:
            add({ Op::LineEnd, 0, marks_of(node) });
            break;
        case NodeKind::WordBoundary:
            add({ Op::WordBoundary, 0, marks_of(node) });
            break;
        case NodeKind::NotWordBoundary:
            add({ Op::NotWordBoundary, 0, marks_of(node) });
            break;
        case NodeKind::Group:
            // Matched backward, a group's end is met first.
            add({ Op::Save, m_backward ? 2 * node.index + 1 : 2 * node.index, 0 });
            emit(node.child);
            add({ Op::Save, m_backward ? 2 * node.index : 2 * node.index + 1, 0 });
            break;
        case NodeKind::NonCapturingGroup:
            emit(node.child);
            break;
        case NodeKind::Lookahead: {
            // A lookahead body is matched forward and a lookbehind's
            // backward (§22.2.2.4), whichever direction encloses it.
            bool const enclosing = m_backward;
            m_backward = node.behind;
            std::uint32_t const start = add({ Op::LookStart, 0, node.negative ? 1u : 0u });
            emit(node.child);
            add({ Op::LookEnd, 0, 0 });
            m_program.code[start].a = here();
            m_backward = enclosing;
            break;
        }
        case NodeKind::Alternation: {
            std::vector<std::uint32_t> jumps;
            for (std::size_t i = 0; i < node.children.size(); ++i) {
                if (i + 1 < node.children.size()) {
                    std::uint32_t const split = add({ Op::Split, 0, 0 });
                    m_program.code[split].a = here();
                    emit(node.children[i]);
                    jumps.push_back(add({ Op::Jump, 0, 0 }));
                    m_program.code[split].b = here();
                } else {
                    emit(node.children[i]);
                }
            }
            for (std::uint32_t const jump : jumps)
                m_program.code[jump].a = here();
            break;
        }
        case NodeKind::Sequence:
            if (m_backward) {
                for (auto child = node.children.rbegin(); child != node.children.rend(); ++child)
                    emit(*child);
            } else {
                for (std::uint32_t const child : node.children)
                    emit(child);
            }
            break;
        case NodeKind::Repeat:
            emit_repeat(node);
            break;
        }
    }

    void emit_repeat(Node const& node)
    {
        // RepeatMatcher (§22.2.2.3.1) with max = 0 is the continuation
        // alone; the body's groups stay unset because it never runs.
        if (node.max == 0)
            return;
        Loop loop;
        loop.min = node.min;
        loop.max = node.max;
        loop.greedy = node.greedy;
        loop.first_slot = 2 * node.first_group;
        loop.last_slot = node.first_group > node.last_group ? loop.first_slot - 1 : 2 * node.last_group + 1;
        std::uint32_t const id = static_cast<std::uint32_t>(m_program.loops.size());
        loop.count_register = static_cast<std::uint32_t>(2 * (m_program.group_count + 1) + 2 * id);
        loop.start_register = loop.count_register + 1;
        if (auto const single = single_character(node.child)) {
            add({ node.greedy ? Op::SimpleGreedy : Op::SimpleLazy, id, 0 });
            emit_single(m_nodes[*single]);
            m_program.loops.push_back(loop);
            return;
        }
        add({ Op::RepeatInit, id, 0 });
        loop.top_pc = add({ Op::RepeatDecide, id, 0 });
        loop.body_pc = add({ Op::RepeatEnter, id, 0 });
        m_program.loops.push_back(loop);
        emit(node.child);
        add({ Op::RepeatExit, id, 0 });
        m_program.loops[id].exit_pc = here();
    }

    std::vector<Node> const& m_nodes;
    RegexProgram& m_program;
    bool m_unicode;
    bool m_backward = false; // emitting the body of a lookbehind
};

// -------------------------------------------------------------- matching

enum class EntryKind : std::uint32_t {
    Undo = 0, // low: register; a: its previous value
    Choice = 1, // low: pc to resume; a: position
    Look = 2, // low: continuation pc; a: position; b: 1 when negative
    Backoff = 3, // low: pc of a SimpleGreedy; a: position; b: characters still giveable
    Advance = 4, // low: pc of a SimpleLazy; a: position; b: characters still takeable
};

struct Entry {
    std::uint32_t tag = 0;
    std::uint32_t a = 0;
    std::uint32_t b = 0;
};

Entry make_entry(EntryKind kind, std::uint32_t low, std::uint32_t a, std::uint32_t b)
{
    return { (static_cast<std::uint32_t>(kind) << entry_kind_shift) | low, a, b };
}
EntryKind kind_of(Entry const& entry) { return static_cast<EntryKind>(entry.tag >> entry_kind_shift); }
std::uint32_t low_of(Entry const& entry) { return entry.tag & entry_low_mask; }

class Matcher {
public:
    enum class Outcome : std::uint8_t { Matched, Failed, Exhausted };

    Matcher(RegexProgram const& program, std::u16string_view input, std::size_t budget)
        : m_program(program)
        , m_input(input)
        , m_length(static_cast<std::uint32_t>(input.size()))
        , m_budget(budget)
        , m_unicode(program.flags.unicode || program.flags.unicode_sets)
    {
    }

    Outcome run(std::uint32_t start);
    std::vector<std::uint32_t> const& registers() const { return m_registers; }

private:
    // The character at pos: a code point under `u` (a pair is one
    // character), a code unit otherwise. pos < m_length.
    char32_t read_char(std::uint32_t pos, std::uint32_t& width) const
    {
        char16_t const first = m_input[pos];
        width = 1;
        if (m_unicode && is_high_surrogate(first) && pos + 1 < m_length && is_low_surrogate(m_input[pos + 1])) {
            width = 2;
            return combine_surrogates(first, m_input[pos + 1]);
        }
        return first;
    }
    // The character that ends at pos (pos > 0).
    char32_t read_char_before(std::uint32_t pos) const
    {
        char16_t const last = m_input[pos - 1];
        if (m_unicode && is_low_surrogate(last) && pos >= 2 && is_high_surrogate(m_input[pos - 2]))
            return combine_surrogates(m_input[pos - 2], last);
        return last;
    }
    // One character back from pos, never before start: the inverse of the
    // forward walk, since a pair the walk crossed is never split.
    std::uint32_t step_back(std::uint32_t pos, std::uint32_t start) const
    {
        if (m_unicode && pos >= start + 2 && is_low_surrogate(m_input[pos - 1]) && is_high_surrogate(m_input[pos - 2]))
            return pos - 2;
        return pos - 1;
    }
    char32_t canonicalize(char32_t c) const
    {
        return m_unicode ? canonicalize_unicode(c) : canonicalize_non_unicode(c);
    }
    // IsWordChar (§22.2.2.9.3).
    bool is_word_char(char32_t c, bool folds) const
    {
        if (is_ascii_word(c))
            return true;
        return m_unicode && folds && is_ascii_word(canonicalize_unicode(c));
    }
    bool word_before(std::uint32_t pos, bool folds) const { return pos > 0 && is_word_char(read_char_before(pos), folds); }
    bool word_at(std::uint32_t pos, bool folds) const
    {
        std::uint32_t width = 0;
        return pos < m_length && is_word_char(read_char(pos, width), folds);
    }
    // The same test on the character that ends at pos (a lookbehind's
    // direction); pos > 0. `width` is how far back it reaches.
    bool matches_single_before(Instruction const& instruction, std::uint32_t pos, std::uint32_t& width) const
    {
        char32_t const c = read_char_before(pos);
        width = c > 0xFFFF ? 2 : 1;
        return accepts_single(instruction, c);
    }
    bool matches_single(Instruction const& instruction, std::uint32_t pos, std::uint32_t& width) const
    {
        return accepts_single(instruction, read_char(pos, width));
    }
    bool accepts_single(Instruction const& instruction, char32_t c) const
    {
        switch (instruction.op) {
        case Op::Char:
            return ((instruction.b & folds_case) != 0 ? canonicalize(c) : c) == instruction.a;
        case Op::Any:
            return !is_line_terminator(c);
        case Op::AnyAll:
            return true;
        case Op::Class: {
            CharClass const& cls = m_program.classes[instruction.a];
            return cls.contains((instruction.b & folds_case) != 0 ? canonicalize(c) : c) != cls.negated;
        }
        default:
            return false;
        }
    }

    void push(Entry entry)
    {
        if (m_stack.size() >= max_stack_entries) {
            m_overflow = true;
            return;
        }
        m_stack.push_back(entry);
    }
    void set_register(std::uint32_t slot, std::uint32_t value)
    {
        push(make_entry(EntryKind::Undo, slot, m_registers[slot], 0));
        m_registers[slot] = value;
    }

    bool match_backreference(std::uint32_t group, std::uint32_t& pos, std::uint32_t how) const;
    bool finish_lookahead(std::uint32_t& pc, std::uint32_t& pos);
    bool backtrack(std::uint32_t& pc, std::uint32_t& pos);

    RegexProgram const& m_program;
    std::u16string_view m_input;
    std::uint32_t m_length;
    std::size_t m_budget;
    std::size_t m_steps = 0;
    bool m_unicode;
    bool m_overflow = false;
    std::vector<std::uint32_t> m_registers;
    std::vector<Entry> m_stack;
};

// BackreferenceMatcher (§22.2.2.7.2): a group that did not participate
// matches the empty string; otherwise the captured text must recur here,
// character by character under ignoreCase.
bool Matcher::match_backreference(std::uint32_t group, std::uint32_t& pos, std::uint32_t how) const
{
    bool const backward = (how & reads_backward) != 0;
    bool const folds = (how & folds_case) != 0;
    std::uint32_t const start = m_registers[2 * group];
    std::uint32_t const end = m_registers[2 * group + 1];
    if (start == unset || end == unset)
        return true;
    if (backward) {
        // In a lookbehind the captured text must end where the match now
        // is, compared from its last character back.
        std::uint32_t i = end;
        std::uint32_t j = pos;
        while (i > start) {
            if (j == 0)
                return false;
            char32_t const a = read_char_before(i);
            char32_t const b = read_char_before(j);
            if (folds ? canonicalize(a) != canonicalize(b) : a != b)
                return false;
            i -= a > 0xFFFF ? 2 : 1;
            j -= b > 0xFFFF ? 2 : 1;
        }
        pos = j;
        return true;
    }
    if (!folds) {
        std::uint32_t const length = end - start;
        if (length > m_length - pos)
            return false;
        for (std::uint32_t i = 0; i < length; ++i)
            if (m_input[start + i] != m_input[pos + i])
                return false;
        pos += length;
        return true;
    }
    std::uint32_t i = start;
    std::uint32_t j = pos;
    while (i < end) {
        if (j >= m_length)
            return false;
        std::uint32_t width_i = 0;
        std::uint32_t width_j = 0;
        char32_t const a = read_char(i, width_i);
        char32_t const b = read_char(j, width_j);
        if (canonicalize(a) != canonicalize(b))
            return false;
        i += width_i;
        j += width_j;
    }
    pos = j;
    return true;
}

// The body of a lookahead has matched. Per §22.2.2.4, a positive one
// continues from where it began with the body's captures kept and its
// choice points discarded (the assertion is atomic): the undo records
// above the marker are kept, in order, so a later backtrack past the
// assertion still restores everything. A negative one has just failed:
// the body's effects are undone and matching backtracks past the marker.
bool Matcher::finish_lookahead(std::uint32_t& pc, std::uint32_t& pos)
{
    std::size_t index = m_stack.size();
    while (index > 0 && kind_of(m_stack[index - 1]) != EntryKind::Look)
        --index;
    Entry const marker = m_stack[index - 1];
    if (marker.b == 0) {
        std::size_t write = index - 1;
        for (std::size_t j = index; j < m_stack.size(); ++j)
            if (kind_of(m_stack[j]) == EntryKind::Undo)
                m_stack[write++] = m_stack[j];
        m_stack.resize(write);
        pos = marker.a;
        pc = low_of(marker);
        return true;
    }
    for (std::size_t j = m_stack.size(); j > index; --j) {
        Entry const& entry = m_stack[j - 1];
        if (kind_of(entry) == EntryKind::Undo)
            m_registers[low_of(entry)] = entry.a;
    }
    m_stack.resize(index - 1);
    return false;
}

// Pops the stack to the nearest thing that can be resumed, restoring
// registers on the way. False when nothing is left: the attempt failed.
bool Matcher::backtrack(std::uint32_t& pc, std::uint32_t& pos)
{
    for (;;) {
        if (m_stack.empty())
            return false;
        Entry const entry = m_stack.back();
        std::uint32_t const low = low_of(entry);
        switch (kind_of(entry)) {
        case EntryKind::Undo:
            m_registers[low] = entry.a;
            m_stack.pop_back();
            break;
        case EntryKind::Choice:
            m_stack.pop_back();
            pc = low;
            pos = entry.a;
            return true;
        case EntryKind::Look:
            // The body failed: a negative assertion holds and matching goes
            // on after it; a positive one fails through to what came before.
            m_stack.pop_back();
            if (entry.b != 0) {
                pc = low;
                pos = entry.a;
                return true;
            }
            break;
        case EntryKind::Backoff: {
            Loop const& loop = m_program.loops[m_program.code[low].a];
            std::uint32_t const previous = step_back(entry.a, m_registers[loop.start_register]);
            if (entry.b <= 1) {
                m_stack.pop_back();
            } else {
                m_stack.back().a = previous;
                m_stack.back().b = entry.b - 1;
            }
            pc = low + 2;
            pos = previous;
            return true;
        }
        case EntryKind::Advance: {
            std::uint32_t width = 0;
            if (entry.a < m_length && matches_single(m_program.code[low + 1], entry.a, width)) {
                std::uint32_t const next = entry.a + width;
                if (entry.b == 1) {
                    m_stack.pop_back();
                } else {
                    m_stack.back().a = next;
                    if (entry.b != infinite)
                        m_stack.back().b = entry.b - 1;
                }
                ++m_steps;
                pc = low + 2;
                pos = next;
                return true;
            }
            m_stack.pop_back();
            break;
        }
        }
    }
}

Matcher::Outcome Matcher::run(std::uint32_t start)
{
    m_registers.assign(m_program.register_count, unset);
    m_registers[0] = start;
    m_stack.clear();
    std::uint32_t pc = 0;
    std::uint32_t pos = start;
    for (;;) {
        if (++m_steps > m_budget || m_overflow)
            return Outcome::Exhausted;
        bool ok = true;
        Instruction const& instruction = m_program.code[pc];
        switch (instruction.op) {
        case Op::Char:
        case Op::Any:
        case Op::AnyAll:
        case Op::Class: {
            std::uint32_t width = 0;
            if ((instruction.b & reads_backward) != 0) {
                if (pos > 0 && matches_single_before(instruction, pos, width)) {
                    pos -= width;
                    ++pc;
                } else {
                    ok = false;
                }
            } else if (pos < m_length && matches_single(instruction, pos, width)) {
                pos += width;
                ++pc;
            } else {
                ok = false;
            }
            break;
        }
        case Op::Backref:
            ok = match_backreference(instruction.a, pos, instruction.b);
            if (ok)
                ++pc;
            break;
        case Op::BackrefSet: {
            // BackreferenceMatcher (§22.2.2.7.2) over the groups sharing a
            // name: they sit in different alternatives, so at most one has
            // a value; with none it matches the empty string.
            std::uint32_t chosen = 0;
            for (std::uint32_t const group : m_program.backref_sets[instruction.a]) {
                if (m_registers[2 * group] != unset && m_registers[2 * group + 1] != unset) {
                    chosen = group;
                    break;
                }
            }
            ok = chosen == 0 || match_backreference(chosen, pos, instruction.b);
            if (ok)
                ++pc;
            break;
        }
        case Op::LineStart:
            // Multiline ^ also holds after a LineTerminator (§22.2.2.4).
            ok = pos == 0 || ((instruction.b & by_lines) != 0 && is_line_terminator(m_input[pos - 1]));
            if (ok)
                ++pc;
            break;
        case Op::LineEnd:
            ok = pos == m_length || ((instruction.b & by_lines) != 0 && is_line_terminator(m_input[pos]));
            if (ok)
                ++pc;
            break;
        case Op::WordBoundary:
            ok = word_before(pos, (instruction.b & folds_case) != 0) != word_at(pos, (instruction.b & folds_case) != 0);
            if (ok)
                ++pc;
            break;
        case Op::NotWordBoundary:
            ok = word_before(pos, (instruction.b & folds_case) != 0) == word_at(pos, (instruction.b & folds_case) != 0);
            if (ok)
                ++pc;
            break;
        case Op::Save:
            set_register(instruction.a, pos);
            ++pc;
            break;
        case Op::Split:
            push(make_entry(EntryKind::Choice, instruction.b, pos, 0));
            pc = instruction.a;
            break;
        case Op::Jump:
            pc = instruction.a;
            break;
        case Op::RepeatInit:
            set_register(m_program.loops[instruction.a].count_register, 0);
            ++pc;
            break;
        case Op::RepeatDecide: {
            // RepeatMatcher (§22.2.2.3.1): max reached is the continuation
            // alone; below min the body is mandatory; between, a greedy
            // loop tries the body with the exit as its alternative and a
            // lazy one the reverse.
            Loop const& loop = m_program.loops[instruction.a];
            std::uint32_t const count = m_registers[loop.count_register];
            if (loop.max != infinite && count >= loop.max) {
                pc = loop.exit_pc;
            } else if (count < loop.min) {
                pc = loop.body_pc;
            } else if (loop.greedy) {
                push(make_entry(EntryKind::Choice, loop.exit_pc, pos, 0));
                pc = loop.body_pc;
            } else {
                push(make_entry(EntryKind::Choice, loop.body_pc, pos, 0));
                pc = loop.exit_pc;
            }
            break;
        }
        case Op::RepeatEnter: {
            // Each iteration starts with the body's captures undefined
            // (§22.2.2.3.1 step 4: cap[k] = undefined for the body's groups).
            Loop const& loop = m_program.loops[instruction.a];
            set_register(loop.start_register, pos);
            for (std::uint32_t slot = loop.first_slot; slot <= loop.last_slot; ++slot)
                if (m_registers[slot] != unset)
                    set_register(slot, unset);
            ++pc;
            break;
        }
        case Op::RepeatExit: {
            // An iteration past the minimum that consumed nothing fails
            // (§22.2.2.3.1 step 2.b), which is what stops (a*)* and (?:)*.
            Loop const& loop = m_program.loops[instruction.a];
            std::uint32_t const count = m_registers[loop.count_register];
            if (count >= loop.min && pos == m_registers[loop.start_register]) {
                ok = false;
                break;
            }
            set_register(loop.count_register, count + 1);
            pc = loop.top_pc;
            break;
        }
        case Op::SimpleGreedy: {
            // A loop whose body is one character and no capture: take as
            // many as allowed, and give them back one at a time from a
            // single backtrack entry rather than one choice point each.
            Loop const& loop = m_program.loops[instruction.a];
            Instruction const& body = m_program.code[pc + 1];
            set_register(loop.start_register, pos);
            std::uint32_t count = 0;
            std::uint32_t p = pos;
            while (count < loop.max && p < m_length) {
                std::uint32_t width = 0;
                if (!matches_single(body, p, width))
                    break;
                p += width;
                ++count;
                if (++m_steps > m_budget)
                    return Outcome::Exhausted;
            }
            if (count < loop.min) {
                ok = false;
                break;
            }
            if (count > loop.min)
                push(make_entry(EntryKind::Backoff, pc, p, count - loop.min));
            pos = p;
            pc += 2;
            break;
        }
        case Op::SimpleLazy: {
            Loop const& loop = m_program.loops[instruction.a];
            Instruction const& body = m_program.code[pc + 1];
            std::uint32_t count = 0;
            std::uint32_t p = pos;
            while (count < loop.min) {
                std::uint32_t width = 0;
                if (p >= m_length || !matches_single(body, p, width)) {
                    ok = false;
                    break;
                }
                p += width;
                ++count;
                ++m_steps;
            }
            if (!ok)
                break;
            if (loop.max == infinite || count < loop.max)
                push(make_entry(EntryKind::Advance, pc, p, loop.max == infinite ? infinite : loop.max - count));
            pos = p;
            pc += 2;
            break;
        }
        case Op::LookStart:
            push(make_entry(EntryKind::Look, instruction.a, pos, instruction.b));
            ++pc;
            break;
        case Op::LookEnd:
            ok = finish_lookahead(pc, pos);
            break;
        case Op::Match:
            m_registers[1] = pos;
            return Outcome::Matched;
        }
        if (m_overflow || m_steps > m_budget)
            return Outcome::Exhausted;
        if (ok)
            continue;
        if (!backtrack(pc, pos))
            return Outcome::Failed;
    }
}

}

// ------------------------------------------------------------ RegexFlags

std::optional<RegexFlags> RegexFlags::parse(std::u16string_view text)
{
    RegexFlags flags;
    for (char16_t const c : text) {
        bool* field = nullptr;
        switch (c) {
        case u'd':
            field = &flags.has_indices;
            break;
        case u'g':
            field = &flags.global;
            break;
        case u'i':
            field = &flags.ignore_case;
            break;
        case u'm':
            field = &flags.multiline;
            break;
        case u's':
            field = &flags.dot_all;
            break;
        case u'u':
            field = &flags.unicode;
            break;
        case u'v':
            field = &flags.unicode_sets;
            break;
        case u'y':
            field = &flags.sticky;
            break;
        default:
            return std::nullopt;
        }
        if (*field)
            return std::nullopt;
        *field = true;
    }
    if (flags.unicode && flags.unicode_sets)
        return std::nullopt;
    return flags;
}

std::u16string RegexFlags::to_string() const
{
    std::u16string out;
    if (has_indices)
        out += u'd';
    if (global)
        out += u'g';
    if (ignore_case)
        out += u'i';
    if (multiline)
        out += u'm';
    if (dot_all)
        out += u's';
    if (unicode)
        out += u'u';
    if (unicode_sets)
        out += u'v';
    if (sticky)
        out += u'y';
    return out;
}

// ----------------------------------------------------------------- Regex

// A pattern as it is kept: read once (its groups known, its errors said),
// its program generated when it is first run. Immutable to its users; the
// program is filled in behind them.
struct Regex::Compiled {
    std::u16string pattern;
    RegexFlags flags;
    std::size_t group_count = 0;
    std::vector<std::pair<std::u16string, std::size_t>> group_names;
    std::unique_ptr<RegexProgram> program; // null until the first exec
};

namespace {

// A pattern long enough that its program could pass the machine's limits
// is generated when it is read, so that "too large" is still said then.
constexpr std::size_t eager_program_length = 1'000'000;
// The patterns this thread has read, by flags and source: a literal is
// read by the parser and asked for again at every evaluation, and a page
// builds the same RegExp from the same string many times over. Emptied
// when it passes its bound; what is in use is held by its users.
constexpr std::size_t compiled_cache_entries = 4096;
constexpr std::size_t compiled_cache_units = 4u * 1024u * 1024u;

thread_local Regex::Census t_census;

std::unique_ptr<RegexProgram> generate_program(PatternParser& parser, RegexFlags flags, Regex::CompileError* error)
{
    auto program = std::make_unique<RegexProgram>();
    program->flags = flags;
    program->group_count = parser.group_count();
    program->group_names = std::move(parser.names());
    program->classes = std::move(parser.classes());
    std::sort(program->group_names.begin(), program->group_names.end(),
        [](auto const& a, auto const& b) { return a.second < b.second; });
    CodeGenerator generator(parser, *program);
    generator.generate(parser.root());
    ++t_census.generated;
    if (program->code.size() >= entry_low_mask || program->register_count >= entry_low_mask) {
        if (error)
            *error = { "Regular expression too large", 0 };
        return nullptr;
    }
    return program;
}

}

Regex::Regex() = default;
Regex::~Regex() = default;
Regex::Regex(Regex&&) noexcept = default;
Regex& Regex::operator=(Regex&&) noexcept = default;
Regex::Regex(Regex const&) = default;
Regex& Regex::operator=(Regex const&) = default;

Regex::Census Regex::census()
{
    return t_census;
}

std::optional<Regex> Regex::compile(std::u16string_view pattern, RegexFlags flags, CompileError* error)
{
    thread_local std::unordered_map<std::u16string, std::shared_ptr<Compiled>> patterns;
    thread_local std::size_t units = 0;
    ++t_census.asked;
    std::u16string key = flags.to_string();
    key += u'/';
    key += pattern;
    if (auto const known = patterns.find(key); known != patterns.end()) {
        Regex regex;
        regex.m_compiled = known->second;
        return regex;
    }
    PatternParser parser(pattern, flags);
    ++t_census.read;
    if (!parser.parse()) {
        if (error)
            *error = parser.error();
        return std::nullopt;
    }
    auto compiled = std::make_shared<Compiled>();
    compiled->pattern = std::u16string(pattern);
    compiled->flags = flags;
    compiled->group_count = parser.group_count();
    compiled->group_names = parser.names();
    std::sort(compiled->group_names.begin(), compiled->group_names.end(), [](auto const& a, auto const& b) { return a.second < b.second; });
    if (pattern.size() >= eager_program_length) {
        compiled->program = generate_program(parser, flags, error);
        if (!compiled->program)
            return std::nullopt;
    }
    if (patterns.size() >= compiled_cache_entries || units + key.size() > compiled_cache_units) {
        patterns.clear();
        units = 0;
    }
    units += key.size();
    patterns.emplace(std::move(key), compiled);
    Regex regex;
    regex.m_compiled = std::move(compiled);
    return regex;
}

// The program, generated the first time the pattern is run. The pattern
// was read without error when it was compiled, so reading it again here
// cannot fail; a program past the machine's limits is none.
RegexProgram const* Regex::program() const
{
    if (!m_compiled)
        return nullptr;
    if (!m_compiled->program) {
        PatternParser parser(m_compiled->pattern, m_compiled->flags);
        if (!parser.parse())
            return nullptr;
        m_compiled->program = generate_program(parser, m_compiled->flags, nullptr);
    }
    return m_compiled->program.get();
}

std::optional<Regex::Match> Regex::exec(std::u16string_view input, std::size_t start, bool* budget_exhausted) const
{
    if (budget_exhausted)
        *budget_exhausted = false;
    ++t_census.executions;
    RegexProgram const* const compiled = program();
    if (compiled == nullptr || start > input.size())
        return std::nullopt;
    if (input.size() >= static_cast<std::size_t>(unset) - 2) {
        // Positions are 32-bit inside the machine; a string this long is
        // beyond what a script can build, and refusing is not a wrong answer.
        if (budget_exhausted)
            *budget_exhausted = true;
        return std::nullopt;
    }
    RegexFlags const& program_flags = compiled->flags;
    bool const by_code_point = program_flags.unicode || program_flags.unicode_sets;
    Matcher matcher(*compiled, input, g_step_budget);
    std::uint32_t pos = static_cast<std::uint32_t>(start);
    // RegExpBuiltinExec (§22.2.7.2) step 12: under `u` the matcher starts
    // at the character that contains lastIndex, so a position inside a
    // surrogate pair backs up to the pair's lead.
    if (by_code_point && pos > 0 && pos < input.size() && is_low_surrogate(input[pos])
        && is_high_surrogate(input[pos - 1]))
        --pos;
    // A pattern that opens with ^ outside multiline mode can only match at
    // the start of the input, so a failure there is the whole answer rather
    // than the first of one attempt per position.
    bool const anchored = compiled->code[0].op == Op::LineStart && (compiled->code[0].b & by_lines) == 0;
    if (anchored && pos > 0)
        return std::nullopt;
    for (;;) {
        Matcher::Outcome const outcome = matcher.run(pos);
        if (outcome == Matcher::Outcome::Matched) {
            Match match;
            std::vector<std::uint32_t> const& registers = matcher.registers();
            match.groups.reserve(compiled->group_count + 1);
            for (std::size_t group = 0; group <= compiled->group_count; ++group) {
                std::uint32_t const s = registers[2 * group];
                std::uint32_t const e = registers[2 * group + 1];
                if (s == unset || e == unset)
                    match.groups.emplace_back(std::nullopt);
                else
                    match.groups.emplace_back(std::make_pair(static_cast<std::size_t>(s), static_cast<std::size_t>(e)));
            }
            return match;
        }
        if (outcome == Matcher::Outcome::Exhausted) {
            if (budget_exhausted)
                *budget_exhausted = true;
            return std::nullopt;
        }
        if (program_flags.sticky || anchored || pos >= input.size())
            return std::nullopt;
        // AdvanceStringIndex (§22.2.7.3): by a code point under `u`.
        if (by_code_point && pos + 1 < input.size() && is_high_surrogate(input[pos]) && is_low_surrogate(input[pos + 1]))
            pos += 2;
        else
            pos += 1;
    }
}

std::size_t Regex::group_count() const
{
    return m_compiled ? m_compiled->group_count : 0;
}

std::vector<std::pair<std::u16string, std::size_t>> const& Regex::group_names() const
{
    static std::vector<std::pair<std::u16string, std::size_t>> const none;
    return m_compiled ? m_compiled->group_names : none;
}

RegexFlags Regex::flags() const
{
    return m_compiled ? m_compiled->flags : RegexFlags {};
}

void Regex::set_step_budget(std::size_t budget)
{
    g_step_budget = budget;
}

std::size_t Regex::step_budget()
{
    return g_step_budget;
}

}
