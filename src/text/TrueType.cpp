#include "text/TrueType.h"

#include "text/Cff.h"
#include "text/Woff.h"

#include "core/Unicode.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <utility>

namespace sashfold::text {

namespace {

constexpr std::uint32_t make_tag(char a, char b, char c, char d)
{
    return static_cast<std::uint32_t>(static_cast<unsigned char>(a)) << 24
        | static_cast<std::uint32_t>(static_cast<unsigned char>(b)) << 16
        | static_cast<std::uint32_t>(static_cast<unsigned char>(c)) << 8
        | static_cast<std::uint32_t>(static_cast<unsigned char>(d));
}

constexpr std::uint32_t tag_ttcf = make_tag('t', 't', 'c', 'f');
constexpr std::uint32_t tag_true = make_tag('t', 'r', 'u', 'e');
constexpr std::uint32_t tag_otto = make_tag('O', 'T', 'T', 'O');
constexpr std::uint32_t tag_head = make_tag('h', 'e', 'a', 'd');
constexpr std::uint32_t tag_hhea = make_tag('h', 'h', 'e', 'a');
constexpr std::uint32_t tag_hmtx = make_tag('h', 'm', 't', 'x');
constexpr std::uint32_t tag_maxp = make_tag('m', 'a', 'x', 'p');
constexpr std::uint32_t tag_loca = make_tag('l', 'o', 'c', 'a');
constexpr std::uint32_t tag_glyf = make_tag('g', 'l', 'y', 'f');
constexpr std::uint32_t tag_cmap = make_tag('c', 'm', 'a', 'p');
constexpr std::uint32_t tag_name = make_tag('n', 'a', 'm', 'e');
constexpr std::uint32_t tag_os2 = make_tag('O', 'S', '/', '2');
constexpr std::uint32_t tag_cff = make_tag('C', 'F', 'F', ' ');
constexpr std::uint32_t tag_kern = make_tag('k', 'e', 'r', 'n');
constexpr std::uint32_t tag_gpos = make_tag('G', 'P', 'O', 'S');
constexpr std::uint32_t tag_cblc = make_tag('C', 'B', 'L', 'C');
constexpr std::uint32_t tag_cbdt = make_tag('C', 'B', 'D', 'T');
constexpr std::uint32_t tag_sbix = make_tag('s', 'b', 'i', 'x');
constexpr std::uint32_t tag_colr = make_tag('C', 'O', 'L', 'R');
constexpr std::uint32_t tag_cpal = make_tag('C', 'P', 'A', 'L');
constexpr std::uint32_t tag_post = make_tag('p', 'o', 's', 't');
constexpr std::uint32_t tag_png = make_tag('p', 'n', 'g', ' ');

// Nothing a font can say moves an offset past this: keeps every table
// offset inside 32 bits and a hostile file from asking for the world.
constexpr std::size_t max_font_bytes = 256u * 1024u * 1024u;
constexpr int max_composite_depth = 8;
constexpr int max_components = 256;
constexpr std::size_t max_points = 65535;

// Simple-glyph flag bits.
constexpr std::uint8_t flag_on_curve = 0x01;
constexpr std::uint8_t flag_x_short = 0x02;
constexpr std::uint8_t flag_y_short = 0x04;
constexpr std::uint8_t flag_repeat = 0x08;
constexpr std::uint8_t flag_x_same_or_positive = 0x10;
constexpr std::uint8_t flag_y_same_or_positive = 0x20;

// Composite component flag bits.
constexpr std::uint16_t comp_args_are_words = 0x0001;
constexpr std::uint16_t comp_args_are_xy = 0x0002;
constexpr std::uint16_t comp_have_scale = 0x0008;
constexpr std::uint16_t comp_more_components = 0x0020;
constexpr std::uint16_t comp_have_xy_scale = 0x0040;
constexpr std::uint16_t comp_have_two_by_two = 0x0080;
constexpr std::uint16_t comp_scaled_offset = 0x0800;
constexpr std::uint16_t comp_unscaled_offset = 0x1000;

// OS/2 fsSelection bits.
constexpr std::uint16_t selection_italic = 0x0001;
constexpr std::uint16_t selection_use_typo_metrics = 0x0080;

// head macStyle bits.
constexpr std::uint16_t mac_style_bold = 0x0001;
constexpr std::uint16_t mac_style_italic = 0x0002;

// Bounds-checked big-endian reads over the whole file: a read outside the
// file yields zero, and callers that must know call `has` first.
struct Reader {
    std::span<std::uint8_t const> bytes;

    bool has(std::size_t offset, std::size_t length) const
    {
        return offset <= bytes.size() && length <= bytes.size() - offset;
    }

    std::uint8_t u8(std::size_t at) const { return has(at, 1) ? bytes[at] : 0; }

    std::uint16_t u16(std::size_t at) const
    {
        if (!has(at, 2))
            return 0;
        return static_cast<std::uint16_t>(static_cast<unsigned>(bytes[at]) << 8
            | static_cast<unsigned>(bytes[at + 1]));
    }

    std::int16_t i16(std::size_t at) const { return static_cast<std::int16_t>(u16(at)); }

    std::uint32_t u32(std::size_t at) const
    {
        if (!has(at, 4))
            return 0;
        return static_cast<std::uint32_t>(bytes[at]) << 24
            | static_cast<std::uint32_t>(bytes[at + 1]) << 16
            | static_cast<std::uint32_t>(bytes[at + 2]) << 8
            | static_cast<std::uint32_t>(bytes[at + 3]);
    }
};

// A sequential reader over one span. Running off the end clears `ok` and
// every later read yields zero, so a parse checks `ok` once at the end.
class Cursor {
public:
    Cursor(Reader const& reader, std::size_t from, std::size_t to)
        : m_reader(reader)
        , m_pos(from)
        , m_end(std::min(to, reader.bytes.size()))
        , m_ok(from <= m_end)
    {
    }

    bool ok() const { return m_ok; }

    std::uint8_t u8()
    {
        if (!take(1))
            return 0;
        return m_reader.bytes[m_pos++];
    }
    std::int8_t i8() { return static_cast<std::int8_t>(u8()); }
    std::uint16_t u16()
    {
        if (!take(2))
            return 0;
        std::uint16_t const value = m_reader.u16(m_pos);
        m_pos += 2;
        return value;
    }
    std::int16_t i16() { return static_cast<std::int16_t>(u16()); }
    void skip(std::size_t count)
    {
        if (take(count))
            m_pos += count;
    }

private:
    bool take(std::size_t count)
    {
        if (!m_ok || count > m_end - m_pos) {
            m_ok = false;
            return false;
        }
        return true;
    }

    Reader const& m_reader;
    std::size_t m_pos;
    std::size_t m_end;
    bool m_ok;
};

std::int16_t clamp16(long long value)
{
    return static_cast<std::int16_t>(std::clamp<long long>(value, -32768, 32767));
}

// F2Dot14 times an integer, rounded to nearest.
long long fixed_mul(long long fixed, long long value)
{
    long long const product = fixed * value;
    return (product + (product >= 0 ? 8192 : -8192)) / 16384;
}

} // namespace

// Appends code points [first, last] -> glyph.., merging with the previous run
// when the mapping simply continues it.
void TrueTypeFont::push_run(std::vector<Run>& runs, char32_t first, char32_t last,
    std::uint32_t glyph)
{
    if (!runs.empty()) {
        Run& back = runs.back();
        if (back.last + 1 == first && back.glyph + (first - back.first) == glyph) {
            back.last = last;
            return;
        }
    }
    runs.push_back(Run { first, last, glyph });
}

// A format 4 segment with idRangeOffset 0: glyph = (c + delta) mod 65536,
// which walks in step with c until it wraps, so the run splits there.
void TrueTypeFont::push_delta_run(std::vector<Run>& runs, char32_t first, char32_t last,
    std::uint16_t delta)
{
    std::uint32_t const first_glyph = (first + delta) & 0xFFFFu;
    std::uint32_t const span = last - first;
    if (first_glyph + span <= 0xFFFFu) {
        push_run(runs, first, last, first_glyph);
        return;
    }
    char32_t const wrap_at = first + (0xFFFFu - first_glyph);
    push_run(runs, first, wrap_at, first_glyph);
    push_run(runs, wrap_at + 1, last, 0);
}

std::size_t TrueTypeFont::face_count(std::span<std::uint8_t const> bytes)
{
    if (bytes.size() < 12 || bytes.size() > max_font_bytes)
        return 0;
    if (std::vector<std::uint8_t> const head(bytes.begin(), bytes.begin() + 4); is_woff(head) || is_woff2(head)) {
        // A web font wrapper holds a font, or under WOFF 2.0 perhaps a
        // collection; how many faces is known once it is unwrapped.
        std::vector<std::uint8_t> const wrapped(bytes.begin(), bytes.end());
        std::optional<std::vector<std::uint8_t>> const unwrapped
            = is_woff(wrapped) ? unwrap_woff(wrapped, max_font_bytes) : unwrap_woff2(wrapped, max_font_bytes);
        return unwrapped ? face_count(*unwrapped) : 0;
    }
    Reader const reader { bytes };
    std::uint32_t const version = reader.u32(0);
    if (version == tag_ttcf) {
        std::size_t const declared = reader.u32(8);
        return std::min(declared, (bytes.size() - 12) / 4);
    }
    if (version == 0x00010000 || version == tag_true || version == tag_otto)
        return 1;
    return 0;
}

std::optional<TrueTypeFont> TrueTypeFont::parse(std::vector<std::uint8_t> bytes,
    std::size_t face_index)
{
    if (bytes.size() < 12 || bytes.size() > max_font_bytes)
        return std::nullopt;
    if (is_woff(bytes) || is_woff2(bytes)) {
        std::optional<std::vector<std::uint8_t>> unwrapped
            = is_woff(bytes) ? unwrap_woff(bytes, max_font_bytes) : unwrap_woff2(bytes, max_font_bytes);
        if (!unwrapped)
            return std::nullopt;
        bytes = std::move(*unwrapped);
    }
    return parse_held(FontBytes(std::move(bytes)), face_index);
}

std::optional<TrueTypeFont> TrueTypeFont::parse_held(FontBytes bytes, std::size_t face_index)
{
    if (bytes.size() < 12 || bytes.size() > max_font_bytes)
        return std::nullopt;
    // (A wrapped font is unwrapped into bytes of its own.)
    if (std::vector<std::uint8_t> const head(bytes.begin(), bytes.begin() + 4); is_woff(head) || is_woff2(head))
        return parse(std::vector<std::uint8_t>(bytes.begin(), bytes.end()), face_index);
    TrueTypeFont font;
    font.m_bytes = std::move(bytes);
    if (!font.load(face_index))
        return std::nullopt;
    return std::optional<TrueTypeFont>(std::move(font));
}

std::vector<FaceInfo> TrueTypeFont::scan_file(std::string const& path)
{
    std::vector<FaceInfo> faces;
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return faces;
    // Reads [offset, offset + length) into a buffer; false when the file is shorter.
    auto const read_at = [&](std::uint32_t offset, std::size_t length, std::vector<std::uint8_t>& into) {
        into.assign(length, 0);
        file.clear();
        file.seekg(static_cast<std::streamoff>(offset));
        file.read(reinterpret_cast<char*>(into.data()), static_cast<std::streamsize>(length));
        return static_cast<std::size_t>(file.gcount()) == length;
    };

    std::vector<std::uint8_t> header;
    if (!read_at(0, 12, header))
        return faces;
    Reader const header_reader { header };
    std::vector<std::uint32_t> directories;
    if (header_reader.u32(0) == tag_ttcf) {
        std::size_t const count = std::min<std::size_t>(header_reader.u32(8), 64);
        std::vector<std::uint8_t> offsets;
        if (!read_at(12, count * 4, offsets))
            return faces;
        Reader const offsets_reader { offsets };
        for (std::size_t i = 0; i < count; ++i)
            directories.push_back(offsets_reader.u32(i * 4));
    } else {
        directories.push_back(0);
    }

    for (std::size_t index = 0; index < directories.size(); ++index) {
        std::vector<std::uint8_t> directory;
        if (!read_at(directories[index], 12, directory))
            continue;
        Reader const directory_reader { directory };
        std::uint32_t const version = directory_reader.u32(0);
        if (version != 0x00010000 && version != tag_true && version != tag_otto)
            continue;
        std::size_t const table_count = std::min<std::size_t>(directory_reader.u16(4), 512);
        std::vector<std::uint8_t> records;
        if (!read_at(directories[index] + 12, table_count * 16, records))
            continue;
        Reader const records_reader { records };

        // A face made of just the naming tables, laid end to end, so the
        // ordinary loaders can read it.
        TrueTypeFont face;
        std::vector<std::uint8_t> tables;
        bool has_glyf = false;
        bool color = false;
        for (std::size_t i = 0; i < table_count; ++i) {
            std::uint32_t const tag = records_reader.u32(i * 16);
            std::uint32_t const offset = records_reader.u32(i * 16 + 8);
            std::uint32_t const length = records_reader.u32(i * 16 + 12);
            if (tag == tag_glyf || tag == tag_cff)
                has_glyf = has_glyf || length != 0;
            if (tag == tag_cbdt || tag == tag_sbix || tag == tag_colr)
                color = color || length != 0;
            if (tag != tag_head && tag != tag_name && tag != tag_os2)
                continue;
            if (length == 0 || length > 1u << 20)
                continue;
            std::vector<std::uint8_t> bytes;
            if (!read_at(offset, length, bytes))
                continue;
            Table const table { static_cast<std::uint32_t>(tables.size()), length };
            tables.insert(tables.end(), bytes.begin(), bytes.end());
            if (tag == tag_head)
                face.m_head = table;
            else if (tag == tag_name)
                face.m_name = table;
            else
                face.m_os2 = table;
        }
        if (face.m_head.length < 54)
            continue;
        face.m_bytes = FontBytes(std::move(tables));
        Reader const face_reader { face.m_bytes };
        face.m_mac_style = face_reader.u16(face.m_head.offset + 44);
        face.m_weight_class = (face.m_mac_style & mac_style_bold) ? 700 : 400;
        face.m_italic = (face.m_mac_style & mac_style_italic) != 0;
        face.load_names();
        face.load_os2();
        if (face.m_family.empty())
            continue;
        FaceInfo info { path, index, face.m_family, face.m_subfamily, face.m_weight_class, face.m_stretch,
            face.m_italic, has_glyf || color, { 0, 0, 0, 0 }, color };
        if (face.m_os2.length >= 58) {
            for (std::size_t i = 0; i < 4; ++i)
                info.unicode_ranges[i] = face_reader.u32(face.m_os2.offset + 42 + i * 4);
        }
        faces.push_back(std::move(info));
    }
    return faces;
}

std::optional<int> os2_unicode_range_bit(char32_t c)
{
    struct Range {
        char32_t first;
        char32_t last;
        std::uint8_t bit;
    };
    // The OS/2 table's ranges, by bit. Blocks that share a bit are listed
    // separately; supplementary planes fall under bit 57 unless named.
    static constexpr Range ranges[] = {
        { 0x0000, 0x007F, 0 }, { 0x0080, 0x00FF, 1 }, { 0x0100, 0x017F, 2 }, { 0x0180, 0x024F, 3 },
        { 0x0250, 0x02AF, 4 }, { 0x1D00, 0x1DBF, 4 }, { 0x02B0, 0x02FF, 5 }, { 0xA700, 0xA71F, 5 },
        { 0x0300, 0x036F, 6 }, { 0x1DC0, 0x1DFF, 6 }, { 0x0370, 0x03FF, 7 }, { 0x2C80, 0x2CFF, 8 },
        { 0x0400, 0x052F, 9 }, { 0x2DE0, 0x2DFF, 9 }, { 0xA640, 0xA69F, 9 }, { 0x0530, 0x058F, 10 },
        { 0x0590, 0x05FF, 11 }, { 0xA500, 0xA63F, 12 }, { 0x0600, 0x06FF, 13 }, { 0x0750, 0x077F, 13 },
        { 0x07C0, 0x07FF, 14 }, { 0x0900, 0x097F, 15 }, { 0x0980, 0x09FF, 16 }, { 0x0A00, 0x0A7F, 17 },
        { 0x0A80, 0x0AFF, 18 }, { 0x0B00, 0x0B7F, 19 }, { 0x0B80, 0x0BFF, 20 }, { 0x0C00, 0x0C7F, 21 },
        { 0x0C80, 0x0CFF, 22 }, { 0x0D00, 0x0D7F, 23 }, { 0x0E00, 0x0E7F, 24 }, { 0x0E80, 0x0EFF, 25 },
        { 0x10A0, 0x10FF, 26 }, { 0x2D00, 0x2D2F, 26 }, { 0x1B00, 0x1B7F, 27 }, { 0x1100, 0x11FF, 28 },
        { 0x1E00, 0x1EFF, 29 }, { 0x2C60, 0x2C7F, 29 }, { 0xA720, 0xA7FF, 29 }, { 0x1F00, 0x1FFF, 30 },
        { 0x2000, 0x206F, 31 }, { 0x2E00, 0x2E7F, 31 }, { 0x2070, 0x209F, 32 }, { 0x20A0, 0x20CF, 33 },
        { 0x20D0, 0x20FF, 34 }, { 0x2100, 0x214F, 35 }, { 0x2150, 0x218F, 36 }, { 0x2190, 0x21FF, 37 },
        { 0x27F0, 0x27FF, 37 }, { 0x2900, 0x297F, 37 }, { 0x2B00, 0x2BFF, 37 }, { 0x2200, 0x22FF, 38 },
        { 0x27C0, 0x27EF, 38 }, { 0x2980, 0x29FF, 38 }, { 0x2A00, 0x2AFF, 38 }, { 0x2300, 0x23FF, 39 },
        { 0x2400, 0x243F, 40 }, { 0x2440, 0x245F, 41 }, { 0x2460, 0x24FF, 42 }, { 0x2500, 0x257F, 43 },
        { 0x2580, 0x259F, 44 }, { 0x25A0, 0x25FF, 45 }, { 0x2600, 0x26FF, 46 }, { 0x2700, 0x27BF, 47 },
        { 0x3000, 0x303F, 48 }, { 0x3040, 0x309F, 49 }, { 0x30A0, 0x30FF, 50 }, { 0x31F0, 0x31FF, 50 },
        { 0x3100, 0x312F, 51 }, { 0x31A0, 0x31BF, 51 }, { 0x3130, 0x318F, 52 }, { 0xA840, 0xA87F, 53 },
        { 0x3200, 0x32FF, 54 }, { 0x3300, 0x33FF, 55 }, { 0xAC00, 0xD7AF, 56 }, { 0x10900, 0x1091F, 58 },
        { 0x2E80, 0x2FDF, 59 }, { 0x2FF0, 0x2FFF, 59 }, { 0x3190, 0x319F, 59 }, { 0x3400, 0x4DBF, 59 },
        { 0x4E00, 0x9FFF, 59 }, { 0x20000, 0x2A6DF, 59 }, { 0xE000, 0xF8FF, 60 }, { 0x31C0, 0x31EF, 61 },
        { 0xF900, 0xFAFF, 61 }, { 0x2F800, 0x2FA1F, 61 }, { 0xFB00, 0xFB4F, 62 }, { 0xFB50, 0xFDFF, 63 },
        { 0xFE20, 0xFE2F, 64 }, { 0xFE10, 0xFE1F, 65 }, { 0xFE30, 0xFE4F, 65 }, { 0xFE50, 0xFE6F, 66 },
        { 0xFE70, 0xFEFF, 67 }, { 0xFF00, 0xFFEF, 68 }, { 0xFFF0, 0xFFFF, 69 }, { 0x0F00, 0x0FFF, 70 },
        { 0x0700, 0x074F, 71 }, { 0x0780, 0x07BF, 72 }, { 0x0D80, 0x0DFF, 73 }, { 0x1000, 0x109F, 74 },
        { 0x1200, 0x139F, 75 }, { 0x2D80, 0x2DDF, 75 }, { 0x13A0, 0x13FF, 76 }, { 0x1400, 0x167F, 77 },
        { 0x1680, 0x169F, 78 }, { 0x16A0, 0x16FF, 79 }, { 0x1780, 0x17FF, 80 }, { 0x19E0, 0x19FF, 80 },
        { 0x1800, 0x18AF, 81 }, { 0x2800, 0x28FF, 82 }, { 0xA000, 0xA4CF, 83 }, { 0x1700, 0x177F, 84 },
        { 0x10300, 0x1032F, 85 }, { 0x10330, 0x1034F, 86 }, { 0x10400, 0x1044F, 87 },
        { 0x1D000, 0x1D24F, 88 }, { 0x1D400, 0x1D7FF, 89 }, { 0xF0000, 0x10FFFD, 90 },
        { 0xFE00, 0xFE0F, 91 }, { 0xE0100, 0xE01EF, 91 }, { 0xE0000, 0xE007F, 92 }, { 0x1900, 0x194F, 93 },
        { 0x1950, 0x197F, 94 }, { 0x1980, 0x19DF, 95 }, { 0x1A00, 0x1A1F, 96 }, { 0x2C00, 0x2C5F, 97 },
        { 0x2D30, 0x2D7F, 98 }, { 0x4DC0, 0x4DFF, 99 }, { 0xA800, 0xA82F, 100 }, { 0x10000, 0x1013F, 101 },
        { 0x10140, 0x1018F, 102 }, { 0x10380, 0x1039F, 103 }, { 0x103A0, 0x103DF, 104 },
        { 0x10450, 0x1047F, 105 }, { 0x10480, 0x104AF, 106 }, { 0x10800, 0x1083F, 107 },
        { 0x10A00, 0x10A5F, 108 }, { 0x1D300, 0x1D35F, 109 }, { 0x12000, 0x1247F, 110 },
        { 0x1D360, 0x1D37F, 111 }, { 0x1B80, 0x1BBF, 112 }, { 0x1C00, 0x1C4F, 113 }, { 0x1C50, 0x1C7F, 114 },
        { 0xA880, 0xA8DF, 115 }, { 0xA900, 0xA92F, 116 }, { 0xA930, 0xA95F, 117 }, { 0xAA00, 0xAA5F, 118 },
        { 0x10190, 0x101CF, 119 }, { 0x101D0, 0x101FF, 120 }, { 0x10280, 0x102DF, 121 },
        { 0x10920, 0x1093F, 121 }, { 0x1F000, 0x1F09F, 122 },
    };
    for (Range const& range : ranges) {
        if (c >= range.first && c <= range.last)
            return range.bit;
    }
    if (c >= 0x10000 && c <= 0x10FFFF)
        return 57; // "non-Plane 0": the font has something up there
    return std::nullopt;
}

bool TrueTypeFont::load(std::size_t face_index)
{
    Reader const reader { m_bytes };
    std::uint32_t directory = 0;
    if (reader.u32(0) == tag_ttcf) {
        if (face_index >= face_count(m_bytes))
            return false;
        std::size_t const at = 12 + face_index * 4;
        if (!reader.has(at, 4))
            return false;
        directory = reader.u32(at);
    } else if (face_index != 0) {
        return false;
    }
    if (!load_directory(directory))
        return false;
    if (!load_head_and_metrics())
        return false;
    if (!load_cmap())
        return false;
    load_names();
    load_os2();
    load_kerning();
    load_color();
    // CFF outlines, when there is no glyf table to draw from.
    if (!m_has_glyf && m_has_cff) {
        if (std::optional<CffFont> cff = CffFont::parse(m_bytes, m_cff_table.offset, m_cff_table.length))
            m_cff = std::make_shared<CffFont const>(std::move(*cff));
    }
    return true;
}

bool TrueTypeFont::load_directory(std::uint32_t offset)
{
    Reader const reader { m_bytes };
    if (!reader.has(offset, 12))
        return false;
    std::uint32_t const version = reader.u32(offset);
    if (version != 0x00010000 && version != tag_true && version != tag_otto)
        return false;
    std::uint16_t const table_count = reader.u16(offset + 4);
    if (table_count == 0 || !reader.has(offset + 12, static_cast<std::size_t>(table_count) * 16))
        return false;
    for (std::uint16_t i = 0; i < table_count; ++i) {
        std::size_t const record = offset + 12 + static_cast<std::size_t>(i) * 16;
        std::uint32_t const tag = reader.u32(record);
        std::uint32_t const table_offset = reader.u32(record + 8);
        std::uint32_t const table_length = reader.u32(record + 12);
        if (table_length == 0 || table_offset >= m_bytes.size())
            continue; // an empty or absent table is simply not there
        Table const table { table_offset,
            std::min(table_length, static_cast<std::uint32_t>(m_bytes.size() - table_offset)) };
        m_tables.emplace_back(tag, table);
        switch (tag) {
        case tag_head: m_head = table; break;
        case tag_hhea: m_hhea = table; break;
        case tag_hmtx: m_hmtx = table; break;
        case tag_maxp: m_maxp = table; break;
        case tag_loca: m_loca = table; break;
        case tag_glyf: m_glyf = table; break;
        case tag_cmap: m_cmap = table; break;
        case tag_name: m_name = table; break;
        case tag_os2: m_os2 = table; break;
        case tag_cff:
            m_cff_table = table;
            m_has_cff = true;
            break;
        case tag_kern: m_kern = table; break;
        case tag_gpos: m_gpos = table; break;
        case tag_cblc: m_cblc = table; break;
        case tag_cbdt: m_cbdt = table; break;
        case tag_sbix: m_sbix = table; break;
        case tag_colr: m_colr = table; break;
        case tag_cpal: m_cpal = table; break;
        case tag_post: m_post = table; break;
        default: break;
        }
    }
    return true;
}

bool TrueTypeFont::load_head_and_metrics()
{
    Reader const reader { m_bytes };
    if (m_head.length < 54 || m_maxp.length < 6 || m_hhea.length < 36 || !m_hmtx.present())
        return false;

    m_units_per_em = reader.u16(m_head.offset + 18);
    if (m_units_per_em < 16 || m_units_per_em > 16384)
        return false;
    m_mac_style = reader.u16(m_head.offset + 44);
    std::int16_t const index_to_loc = reader.i16(m_head.offset + 50);
    if (index_to_loc != 0 && index_to_loc != 1)
        return false;
    m_long_loca = index_to_loc == 1;

    m_glyph_count = reader.u16(m_maxp.offset + 4);
    if (m_glyph_count == 0)
        return false;

    m_ascender = reader.i16(m_hhea.offset + 4);
    m_descender = reader.i16(m_hhea.offset + 6);
    m_line_gap = reader.i16(m_hhea.offset + 8);
    m_metric_count = reader.u16(m_hhea.offset + 34);
    if (m_metric_count == 0)
        return false;
    m_metric_count = std::min(m_metric_count, m_glyph_count);

    m_has_glyf = m_glyf.present() && m_loca.present();
    m_weight_class = (m_mac_style & mac_style_bold) ? 700 : 400;
    m_italic = (m_mac_style & mac_style_italic) != 0;
    return true;
}

bool TrueTypeFont::load_cmap()
{
    if (!m_cmap.present())
        return true; // metrics and outlines still serve; nothing maps
    Reader const reader { m_bytes };
    std::size_t const base = m_cmap.offset;
    std::size_t const end = base + m_cmap.length;
    if (m_cmap.length < 4)
        return true;
    std::size_t const record_count = std::min<std::size_t>(reader.u16(base + 2), (m_cmap.length - 4) / 8);

    struct Candidate {
        int score;
        std::size_t offset;
    };
    std::vector<Candidate> candidates;
    for (std::size_t i = 0; i < record_count; ++i) {
        std::size_t const record = base + 4 + i * 8;
        std::uint16_t const platform = reader.u16(record);
        std::uint16_t const encoding = reader.u16(record + 2);
        std::uint32_t const offset = reader.u32(record + 4);
        int score = 0;
        if (platform == 0)
            score = encoding == 5 ? 0 : 3; // Unicode; 5 is variation sequences
        else if (platform == 3)
            score = encoding == 10 ? 4 : encoding == 1 ? 2 : encoding == 0 ? 1 : 0;
        if (score == 0 || offset >= m_cmap.length)
            continue;
        candidates.push_back(Candidate { score, base + offset });
    }
    std::stable_sort(candidates.begin(), candidates.end(),
        [](Candidate const& a, Candidate const& b) { return a.score > b.score; });

    // Every subtable kept apart as well, for lookups by platform and encoding.
    for (std::size_t i = 0; i < record_count; ++i) {
        std::size_t const record = base + 4 + i * 8;
        std::uint32_t const offset = reader.u32(record + 4);
        if (offset >= m_cmap.length)
            continue;
        Subtable subtable;
        subtable.platform = reader.u16(record);
        subtable.encoding = reader.u16(record + 2);
        if (!load_cmap_subtable(base + offset, subtable.runs))
            continue;
        std::stable_sort(subtable.runs.begin(), subtable.runs.end(), [](Run const& a, Run const& b) { return a.first < b.first; });
        m_subtables.push_back(std::move(subtable));
    }
    for (Candidate const& candidate : candidates) {
        std::vector<Run> runs;
        if (candidate.offset >= end || !load_cmap_subtable(candidate.offset, runs) || runs.empty())
            continue;
        std::stable_sort(runs.begin(), runs.end(),
            [](Run const& a, Run const& b) { return a.first < b.first; });
        // Overlaps are a malformed font's problem to lose: the earlier run wins.
        for (Run run : runs) {
            if (!m_runs.empty() && run.first <= m_runs.back().last) {
                char32_t const first = m_runs.back().last + 1;
                if (first > run.last)
                    continue;
                run.glyph += first - run.first;
                run.first = first;
                if (run.glyph > 0xFFFFu)
                    continue;
            }
            push_run(m_runs, run.first, run.last, run.glyph);
        }
        if (!m_runs.empty())
            return true;
    }
    return true;
}

bool TrueTypeFont::load_cmap_subtable(std::size_t at, std::vector<Run>& runs) const
{
    Reader const reader { m_bytes };
    std::size_t const end = static_cast<std::size_t>(m_cmap.offset) + m_cmap.length;
    if (at + 4 > end)
        return false;
    std::uint16_t const format = reader.u16(at);
    switch (format) {
    case 0: {
        if (at + 6 + 256 > end)
            return false;
        for (char32_t c = 0; c < 256; ++c) {
            if (std::uint8_t const glyph = reader.u8(at + 6 + c))
                push_run(runs, c, c, glyph);
        }
        return true;
    }
    case 4: {
        std::size_t const segment_count = reader.u16(at + 6) / 2;
        if (segment_count == 0 || at + 16 + segment_count * 8 > end)
            return false;
        std::size_t const ends = at + 14;
        std::size_t const starts = ends + segment_count * 2 + 2;
        std::size_t const deltas = starts + segment_count * 2;
        std::size_t const range_offsets = deltas + segment_count * 2;
        for (std::size_t i = 0; i < segment_count; ++i) {
            char32_t const last = reader.u16(ends + i * 2);
            char32_t const first = reader.u16(starts + i * 2);
            std::uint16_t const delta = reader.u16(deltas + i * 2);
            std::size_t const range_offset_at = range_offsets + i * 2;
            std::uint16_t const range_offset = reader.u16(range_offset_at);
            if (first > last)
                continue;
            if (range_offset == 0) {
                push_delta_run(runs, first, last, delta);
                continue;
            }
            for (char32_t c = first; c <= last; ++c) {
                std::size_t const glyph_at = range_offset_at + range_offset + (c - first) * 2;
                if (glyph_at + 2 > end)
                    break; // the array runs off the table: the rest is unmapped
                std::uint32_t glyph = reader.u16(glyph_at);
                if (glyph != 0)
                    glyph = (glyph + delta) & 0xFFFFu;
                if (glyph != 0)
                    push_run(runs, c, c, glyph);
                if (c == 0xFFFF)
                    break;
            }
        }
        return true;
    }
    case 6: {
        if (at + 10 > end)
            return false;
        char32_t const first = reader.u16(at + 6);
        std::size_t const count = std::min<std::size_t>(reader.u16(at + 8), (end - (at + 10)) / 2);
        for (std::size_t i = 0; i < count; ++i) {
            if (std::uint16_t const glyph = reader.u16(at + 10 + i * 2))
                push_run(runs, first + static_cast<char32_t>(i), first + static_cast<char32_t>(i), glyph);
        }
        return true;
    }
    case 12: {
        if (at + 16 > end)
            return false;
        std::size_t const group_count = std::min<std::size_t>(reader.u32(at + 12), (end - (at + 16)) / 12);
        for (std::size_t i = 0; i < group_count; ++i) {
            std::size_t const group = at + 16 + i * 12;
            std::uint32_t const first = reader.u32(group);
            std::uint32_t last = reader.u32(group + 4);
            std::uint32_t const glyph = reader.u32(group + 8);
            if (first > last || first > 0x10FFFF || glyph > 0xFFFFu)
                continue;
            last = std::min<std::uint32_t>(last, 0x10FFFF);
            if (glyph + (last - first) > 0xFFFFu)
                last = first + (0xFFFFu - glyph);
            push_run(runs, first, last, glyph);
        }
        return true;
    }
    default:
        return false;
    }
}

void TrueTypeFont::load_names()
{
    m_family = name_string(16);
    if (m_family.empty())
        m_family = name_string(1);
    m_subfamily = name_string(17);
    if (m_subfamily.empty())
        m_subfamily = name_string(2);
}

std::string TrueTypeFont::name_string(std::uint16_t name_id) const
{
    if (m_name.length < 6)
        return {};
    Reader const reader { m_bytes };
    std::size_t const base = m_name.offset;
    std::size_t const end = base + m_name.length;
    std::size_t const count = std::min<std::size_t>(reader.u16(base + 2), (m_name.length - 6) / 12);
    std::size_t const storage = base + reader.u16(base + 4);
    int best_score = 0;
    std::string best;
    for (std::size_t i = 0; i < count; ++i) {
        std::size_t const record = base + 6 + i * 12;
        std::uint16_t const platform = reader.u16(record);
        std::uint16_t const encoding = reader.u16(record + 2);
        std::uint16_t const language = reader.u16(record + 4);
        if (reader.u16(record + 6) != name_id)
            continue;
        std::size_t const length = reader.u16(record + 8);
        std::size_t const at = storage + reader.u16(record + 10);
        int score = 0;
        bool utf16 = true;
        if (platform == 3 && (encoding == 1 || encoding == 10))
            score = language == 0x0409 ? 6 : 5;
        else if (platform == 0)
            score = 4;
        else if (platform == 3)
            score = 3;
        else if (platform == 1 && encoding == 0) {
            score = language == 0 ? 2 : 1;
            utf16 = false;
        }
        if (score <= best_score || at + length > end)
            continue;
        std::string text;
        if (utf16) {
            for (std::size_t j = 0; j + 1 < length; j += 2) {
                char32_t unit = reader.u16(at + j);
                if (unit >= 0xD800 && unit <= 0xDBFF && j + 3 < length) {
                    char32_t const low = reader.u16(at + j + 2);
                    if (low >= 0xDC00 && low <= 0xDFFF) {
                        unit = 0x10000 + ((unit - 0xD800) << 10) + (low - 0xDC00);
                        j += 2;
                    }
                }
                append_utf8(text, is_surrogate(unit) ? 0xFFFD : unit);
            }
        } else {
            for (std::size_t j = 0; j < length; ++j) {
                std::uint8_t const byte = reader.u8(at + j);
                if (byte < 0x80)
                    text.push_back(static_cast<char>(byte));
            }
        }
        if (text.empty())
            continue;
        best = std::move(text);
        best_score = score;
    }
    return best;
}

float TrueTypeFont::metric_delta(std::uint32_t metric, std::vector<AxisSetting> const& settings) const
{
    auto const table_of = [&](std::uint32_t tag) {
        for (auto const& [name, table] : m_tables) {
            if (name == tag)
                return table;
        }
        return Table {};
    };
    Table const axes = table_of(make_tag('f', 'v', 'a', 'r'));
    Table const metrics = table_of(make_tag('M', 'V', 'A', 'R'));
    if (!axes.present() || !metrics.present())
        return 0;
    Reader const reader { m_bytes };
    // Where the instance stands on each axis, -1 to 1 with 0 the default
    // (fvar, bent by avar).
    std::size_t const first_axis = axes.offset + reader.u16(axes.offset + 4);
    std::uint16_t const axis_count = reader.u16(axes.offset + 8);
    std::uint16_t const axis_size = reader.u16(axes.offset + 10);
    if (axis_count == 0 || axis_count > 64 || axis_size < 20)
        return 0;
    auto const fixed = [&](std::size_t at) { return static_cast<float>(static_cast<std::int32_t>(reader.u32(at))) / 65536.0f; };
    auto const fraction = [&](std::size_t at) { return static_cast<float>(reader.i16(at)) / 16384.0f; };
    std::vector<float> place(axis_count, 0.0f);
    for (std::size_t i = 0; i < axis_count; ++i) {
        std::size_t const axis = first_axis + i * axis_size;
        float const least = fixed(axis + 4);
        float const usual = fixed(axis + 8);
        float const most = fixed(axis + 12);
        for (AxisSetting const& setting : settings) {
            if (setting.tag != reader.u32(axis))
                continue;
            float const value = std::clamp(setting.value, std::min(least, usual), std::max(most, usual));
            place[i] = value < usual ? (value - usual) / (usual - least) : value > usual ? (value - usual) / (most - usual) : 0.0f;
        }
    }
    if (Table const bends = table_of(make_tag('a', 'v', 'a', 'r')); bends.present() && reader.u16(bends.offset + 6) == axis_count) {
        std::size_t at = bends.offset + 8;
        for (float& coordinate : place) {
            std::uint16_t const points = reader.u16(at);
            at += 2;
            float const before = coordinate;
            for (std::uint16_t k = 1; k < points; ++k) {
                float const from = fraction(at + (k - 1) * 4u);
                float const to = fraction(at + k * 4u);
                if (before < from || before > to || to <= from)
                    continue;
                float const low = fraction(at + (k - 1) * 4u + 2);
                float const high = fraction(at + k * 4u + 2);
                coordinate = low + (high - low) * (before - from) / (to - from);
                break;
            }
            at += points * std::size_t { 4 };
        }
    }
    // The metric's row in the item variation store.
    std::uint16_t const record_size = reader.u16(metrics.offset + 6);
    std::uint16_t const record_count = reader.u16(metrics.offset + 8);
    std::uint16_t const store_offset = reader.u16(metrics.offset + 10);
    if (store_offset == 0 || record_size < 8)
        return 0;
    std::size_t const store = metrics.offset + store_offset;
    for (std::size_t i = 0; i < record_count; ++i) {
        std::size_t const record = metrics.offset + 12 + i * record_size;
        if (reader.u32(record) != metric)
            continue;
        std::uint16_t const outer = reader.u16(record + 4);
        std::uint16_t const inner = reader.u16(record + 6);
        if (outer >= reader.u16(store + 6))
            return 0;
        std::size_t const regions = store + reader.u32(store + 2);
        std::uint16_t const region_axes = reader.u16(regions);
        std::uint16_t const region_total = reader.u16(regions + 2);
        std::size_t const data = store + reader.u32(store + 8 + outer * std::size_t { 4 });
        std::uint16_t const wide = reader.u16(data + 2);
        std::uint16_t const region_count = reader.u16(data + 4);
        if (inner >= reader.u16(data) || region_axes != axis_count)
            return 0;
        // The first `words` deltas of a row are wider than the rest: two
        // bytes and one, or four and two.
        bool const long_words = (wide & 0x8000) != 0;
        std::size_t const words = std::min<std::size_t>(wide & 0x7FFF, region_count);
        std::size_t const big = long_words ? 4 : 2;
        std::size_t const small = long_words ? 2 : 1;
        std::size_t const row = data + 6 + region_count * std::size_t { 2 } + inner * (words * big + (region_count - words) * small);
        float sum = 0;
        for (std::size_t r = 0; r < region_count; ++r) {
            std::uint16_t const region = reader.u16(data + 6 + r * 2);
            if (region >= region_total)
                continue;
            float scale = 1;
            for (std::size_t a = 0; a < axis_count && scale != 0; ++a) {
                std::size_t const at = regions + 4 + (region * std::size_t { axis_count } + a) * 6;
                float const start = fraction(at);
                float const peak = fraction(at + 2);
                float const end = fraction(at + 4);
                float const here = place[a];
                if (peak == 0 || start > peak || peak > end || (start < 0 && end > 0) || here == peak)
                    continue;
                scale *= here <= start || here >= end ? 0.0f
                    : here < peak                     ? (here - start) / (peak - start)
                                                      : (end - here) / (end - peak);
            }
            std::size_t const at = row + (r < words ? r * big : words * big + (r - words) * small);
            float const delta = r < words ? (long_words ? static_cast<float>(static_cast<std::int32_t>(reader.u32(at))) : static_cast<float>(reader.i16(at)))
                : long_words              ? static_cast<float>(reader.i16(at))
                                          : static_cast<float>(static_cast<std::int8_t>(reader.u8(at)));
            sum += delta * scale;
        }
        return sum;
    }
    return 0;
}

void TrueTypeFont::load_os2()
{
    Reader const reader { m_bytes };
    // The underline the font asks for: `post` holds its position and
    // thickness at offsets 8 and 10, whatever the table's version.
    if (m_post.present() && m_post.length >= 12) {
        m_underline_position = reader.i16(m_post.offset + 8);
        m_underline_thickness = reader.i16(m_post.offset + 10);
    }
    if (m_os2.length < 78)
        return;
    std::size_t const base = m_os2.offset;
    m_strikeout_thickness = reader.i16(base + 26);
    m_strikeout_position = reader.i16(base + 28);
    std::uint16_t const weight = reader.u16(base + 4);
    if (weight >= 1 && weight <= 1000)
        m_weight_class = weight;
    // usWidthClass 1..9 is ultra-condensed to ultra-expanded: the
    // percentages CSS font-stretch names, 50 to 200 with 100 at 5.
    std::uint16_t const width = reader.u16(base + 6);
    if (width >= 1 && width <= 9) {
        constexpr int percents[] = { 50, 62, 75, 87, 100, 112, 125, 150, 200 };
        m_stretch = percents[width - 1];
    }
    std::uint16_t const selection = reader.u16(base + 62);
    if (selection & selection_italic)
        m_italic = true;
    if (selection & selection_use_typo_metrics) {
        std::int16_t const typo_ascender = reader.i16(base + 68);
        std::int16_t const typo_descender = reader.i16(base + 70);
        if (typo_ascender != 0 || typo_descender != 0) {
            m_ascender = typo_ascender;
            m_descender = typo_descender;
            m_line_gap = reader.i16(base + 72);
        }
    }
    if (m_ascender == 0 && m_descender == 0) {
        // hhea said nothing: the Windows metrics are the last word.
        m_ascender = clamp16(reader.u16(base + 74));
        m_descender = clamp16(-static_cast<long long>(reader.u16(base + 76)));
    }
    if (m_os2.length >= 90) {
        m_x_height = reader.i16(base + 86);
        m_cap_height = reader.i16(base + 88);
    }
    // BASE (OpenType §BASE): the horizontal axis's baseline tags, and for
    // the default script (DFLT, else latn, else the first there is) the
    // coordinate of each. Every read stays inside the table.
    std::span<std::uint8_t const> const table_bytes = table(make_tag('B', 'A', 'S', 'E'));
    auto const u16 = [&](std::size_t at) -> std::optional<std::size_t> {
        if (at + 2 > table_bytes.size())
            return std::nullopt;
        return static_cast<std::size_t>(table_bytes[at]) << 8 | table_bytes[at + 1];
    };
    std::optional<std::size_t> const axis = u16(4);
    if (!axis || *axis == 0)
        return;
    std::optional<std::size_t> const tag_list = u16(*axis);
    std::optional<std::size_t> const script_list = u16(*axis + 2);
    if (!tag_list || !script_list || *tag_list == 0 || *script_list == 0)
        return;
    std::size_t const tags_at = *axis + *tag_list;
    std::size_t const scripts_at = *axis + *script_list;
    std::optional<std::size_t> const tag_count = u16(tags_at);
    std::optional<std::size_t> const script_count = u16(scripts_at);
    if (!tag_count || !script_count || *script_count == 0)
        return;
    auto const tag_at = [&](std::size_t at) -> std::uint32_t {
        if (at + 4 > table_bytes.size())
            return 0;
        return make_tag(static_cast<char>(table_bytes[at]), static_cast<char>(table_bytes[at + 1]), static_cast<char>(table_bytes[at + 2]),
            static_cast<char>(table_bytes[at + 3]));
    };
    std::optional<std::size_t> script;
    int best = 0;
    for (std::size_t i = 0; i < *script_count; ++i) {
        std::size_t const record = scripts_at + 2 + i * 6;
        std::uint32_t const name = tag_at(record);
        int const rank = name == make_tag('D', 'F', 'L', 'T') ? 3 : name == make_tag('l', 'a', 't', 'n') ? 2 : 1;
        std::optional<std::size_t> const offset = u16(record + 4);
        if (offset && rank > best) {
            best = rank;
            script = scripts_at + *offset;
        }
    }
    std::optional<std::size_t> const values = script ? u16(*script) : std::nullopt;
    if (!values || *values == 0)
        return;
    std::size_t const values_at = *script + *values;
    std::optional<std::size_t> const coordinates = u16(values_at + 2);
    for (std::size_t i = 0; coordinates && i < std::min(*coordinates, *tag_count); ++i) {
        std::optional<std::size_t> const offset = u16(values_at + 4 + i * 2);
        std::optional<std::size_t> const coordinate = offset ? u16(values_at + *offset + 2) : std::nullopt;
        if (!coordinate)
            continue;
        std::int16_t const value = static_cast<std::int16_t>(static_cast<std::uint16_t>(*coordinate));
        std::uint32_t const name = tag_at(tags_at + 2 + i * 4);
        if (name == make_tag('r', 'o', 'm', 'n'))
            m_baselines.alphabetic = value;
        else if (name == make_tag('i', 'd', 'e', 'o'))
            m_baselines.ideographic_under = value;
        else if (name == make_tag('i', 'd', 't', 'p'))
            m_baselines.ideographic_over = value;
        else if (name == make_tag('i', 'c', 'f', 'b'))
            m_baselines.face_under = value;
        else if (name == make_tag('i', 'c', 'f', 't'))
            m_baselines.face_over = value;
        else if (name == make_tag('h', 'a', 'n', 'g'))
            m_baselines.hanging = value;
        else if (name == make_tag('m', 'a', 't', 'h'))
            m_baselines.math = value;
    }
}

std::uint16_t TrueTypeFont::glyph_index(char32_t code_point) const
{
    auto const it = std::upper_bound(m_runs.begin(), m_runs.end(), code_point,
        [](char32_t c, Run const& run) { return c < run.first; });
    if (it == m_runs.begin())
        return 0;
    Run const& run = *(it - 1);
    if (code_point > run.last)
        return 0;
    std::uint32_t const glyph = run.glyph + (code_point - run.first);
    return glyph < m_glyph_count ? static_cast<std::uint16_t>(glyph) : 0;
}

std::optional<std::uint16_t> TrueTypeFont::subtable_glyph(std::uint16_t platform, std::uint16_t encoding, char32_t code) const
{
    for (Subtable const& subtable : m_subtables) {
        if (subtable.platform != platform || subtable.encoding != encoding)
            continue;
        auto const it = std::upper_bound(subtable.runs.begin(), subtable.runs.end(), code,
            [](char32_t c, Run const& run) { return c < run.first; });
        if (it == subtable.runs.begin())
            return std::uint16_t { 0 };
        Run const& run = *(it - 1);
        if (code > run.last)
            return std::uint16_t { 0 };
        std::uint32_t const glyph = run.glyph + (code - run.first);
        return glyph < m_glyph_count ? static_cast<std::uint16_t>(glyph) : std::uint16_t { 0 };
    }
    return std::nullopt;
}

std::vector<std::string> TrueTypeFont::glyph_names(char const* (*standard_name)(int)) const
{
    Reader const reader { m_bytes };
    std::vector<std::string> names;
    if (!m_post.present() || m_post.length < 32)
        return names;
    std::size_t const base = m_post.offset;
    std::uint32_t const format = reader.u32(base);
    if (format == 0x00010000) {
        for (int i = 0; i < 258 && i < m_glyph_count; ++i) {
            char const* name = standard_name(i);
            names.emplace_back(name ? name : "");
        }
        return names;
    }
    if (format != 0x00020000 || m_post.length < 34)
        return names;
    std::size_t const count = std::min<std::size_t>(reader.u16(base + 32), m_glyph_count);
    std::size_t const indices = base + 34;
    std::size_t const end = base + m_post.length;
    if (indices + count * 2 > end)
        return names;
    // The Pascal strings after the index array, in order.
    std::vector<std::string> custom;
    for (std::size_t at = indices + reader.u16(base + 32) * 2u; at < end && custom.size() < 65536;) {
        std::size_t const n = reader.u8(at);
        if (at + 1 + n > end)
            break;
        custom.emplace_back(reinterpret_cast<char const*>(m_bytes.data() + at + 1), n);
        at += 1 + n;
    }
    for (std::size_t g = 0; g < count; ++g) {
        std::uint16_t const index = reader.u16(indices + g * 2);
        if (index < 258) {
            char const* name = standard_name(index);
            names.emplace_back(name ? name : "");
        } else if (static_cast<std::size_t>(index - 258) < custom.size()) {
            names.push_back(custom[index - 258]);
        } else {
            names.emplace_back();
        }
    }
    return names;
}

std::size_t TrueTypeFont::mapped_code_points() const
{
    std::size_t total = 0;
    for (Run const& run : m_runs)
        total += run.last - run.first + 1;
    return total;
}

std::uint16_t TrueTypeFont::advance_width(std::uint16_t glyph) const
{
    if (m_metric_count == 0 || glyph >= m_glyph_count)
        return 0;
    std::size_t const index = std::min<std::size_t>(glyph, m_metric_count - 1u);
    std::size_t const at = index * 4;
    if (at + 2 > m_hmtx.length)
        return 0;
    return Reader { m_bytes }.u16(m_hmtx.offset + at);
}

std::int16_t TrueTypeFont::left_side_bearing(std::uint16_t glyph) const
{
    if (m_metric_count == 0 || glyph >= m_glyph_count)
        return 0;
    std::size_t const at = glyph < m_metric_count
        ? static_cast<std::size_t>(glyph) * 4 + 2
        : static_cast<std::size_t>(m_metric_count) * 4
            + static_cast<std::size_t>(glyph - m_metric_count) * 2;
    if (at + 2 > m_hmtx.length)
        return 0;
    return Reader { m_bytes }.i16(m_hmtx.offset + at);
}

namespace {

// An OpenType coverage table: the index of a glyph in it, or -1.
int coverage_index(Reader const& reader, std::size_t at, std::uint16_t glyph)
{
    std::uint16_t const format = reader.u16(at);
    if (format == 1) {
        std::size_t const count = reader.u16(at + 2);
        if (!reader.has(at + 4, count * 2))
            return -1;
        std::size_t low = 0;
        std::size_t high = count;
        while (low < high) {
            std::size_t const mid = (low + high) / 2;
            std::uint16_t const candidate = reader.u16(at + 4 + mid * 2);
            if (candidate < glyph)
                low = mid + 1;
            else if (candidate > glyph)
                high = mid;
            else
                return static_cast<int>(mid);
        }
        return -1;
    }
    if (format == 2) {
        std::size_t const count = reader.u16(at + 2);
        if (!reader.has(at + 4, count * 6))
            return -1;
        std::size_t low = 0;
        std::size_t high = count;
        while (low < high) {
            std::size_t const mid = (low + high) / 2;
            std::size_t const record = at + 4 + mid * 6;
            std::uint16_t const first = reader.u16(record);
            std::uint16_t const last = reader.u16(record + 2);
            if (glyph < first)
                high = mid;
            else if (glyph > last)
                low = mid + 1;
            else
                return static_cast<int>(reader.u16(record + 4) + (glyph - first));
        }
        return -1;
    }
    return -1;
}

// An OpenType class definition: a glyph's class, 0 when it names none.
std::uint16_t glyph_class(Reader const& reader, std::size_t at, std::uint16_t glyph)
{
    std::uint16_t const format = reader.u16(at);
    if (format == 1) {
        std::uint16_t const first = reader.u16(at + 2);
        std::size_t const count = reader.u16(at + 4);
        if (glyph < first || static_cast<std::size_t>(glyph - first) >= count || !reader.has(at + 6, count * 2))
            return 0;
        return reader.u16(at + 6 + static_cast<std::size_t>(glyph - first) * 2);
    }
    if (format == 2) {
        std::size_t const count = reader.u16(at + 2);
        if (!reader.has(at + 4, count * 6))
            return 0;
        std::size_t low = 0;
        std::size_t high = count;
        while (low < high) {
            std::size_t const mid = (low + high) / 2;
            std::size_t const record = at + 4 + mid * 6;
            std::uint16_t const first = reader.u16(record);
            std::uint16_t const last = reader.u16(record + 2);
            if (glyph < first)
                high = mid;
            else if (glyph > last)
                low = mid + 1;
            else
                return reader.u16(record + 4);
        }
    }
    return 0;
}

// A GPOS value record: how long it is with these fields set, and its
// xAdvance, which sits after the placements when it is there at all.
std::size_t value_record_size(std::uint16_t format)
{
    std::size_t fields = 0;
    for (unsigned bits = format & 0xFFu; bits != 0; bits >>= 1)
        fields += bits & 1u;
    return fields * 2;
}

std::int16_t value_x_advance(Reader const& reader, std::size_t at, std::uint16_t format)
{
    if (!(format & 0x0004))
        return 0;
    std::size_t skip = 0;
    if (format & 0x0001)
        skip += 2;
    if (format & 0x0002)
        skip += 2;
    return reader.i16(at + skip);
}

} // namespace

void TrueTypeFont::load_kerning()
{
    Reader const reader { m_bytes };
    // GPOS first: every lookup a `kern` feature names, and in each the pair
    // positioning subtables — type 2 outright, or type 9 extensions around
    // one. A few dozen is more than any font has; the cap bounds a hostile
    // one.
    constexpr std::size_t most = 64;
    if (m_gpos.length >= 10 && reader.u16(m_gpos.offset) == 1) {
        std::size_t const gpos = m_gpos.offset;
        std::size_t const feature_list = gpos + reader.u16(gpos + 6);
        std::size_t const lookup_list = gpos + reader.u16(gpos + 8);
        std::size_t const feature_count = reader.u16(feature_list);
        std::size_t const lookup_count = reader.u16(lookup_list);
        std::vector<bool> wanted(lookup_count, false);
        for (std::size_t i = 0; i < feature_count; ++i) {
            std::size_t const record = feature_list + 2 + i * 6;
            if (reader.u32(record) != tag_kern)
                continue;
            std::size_t const feature = feature_list + reader.u16(record + 4);
            std::size_t const count = reader.u16(feature + 2);
            for (std::size_t j = 0; j < count; ++j) {
                std::size_t const index = reader.u16(feature + 4 + j * 2);
                if (index < lookup_count)
                    wanted[index] = true;
            }
        }
        for (std::size_t l = 0; l < lookup_count && m_gpos_pair_subtables.size() < most; ++l) {
            if (!wanted[l])
                continue;
            std::size_t const lookup = lookup_list + reader.u16(lookup_list + 2 + l * 2);
            std::uint16_t const type = reader.u16(lookup);
            std::size_t const subtable_count = reader.u16(lookup + 4);
            for (std::size_t s = 0; s < subtable_count && m_gpos_pair_subtables.size() < most; ++s) {
                std::size_t subtable = lookup + reader.u16(lookup + 6 + s * 2);
                if (type == 9) {
                    if (reader.u16(subtable) != 1 || reader.u16(subtable + 2) != 2)
                        continue;
                    subtable += reader.u32(subtable + 4);
                } else if (type != 2) {
                    continue;
                }
                if (reader.has(subtable, 16))
                    m_gpos_pair_subtables.push_back(static_cast<std::uint32_t>(subtable));
            }
        }
    }
    if (!m_gpos_pair_subtables.empty())
        return;
    // The `kern` table, version 0: its horizontal format 0 subtables.
    if (m_kern.length >= 4 && reader.u16(m_kern.offset) == 0) {
        std::size_t const count = reader.u16(m_kern.offset + 2);
        std::size_t at = m_kern.offset + 4;
        for (std::size_t i = 0; i < count && m_kern_subtables.size() < most; ++i) {
            if (!reader.has(at, 14))
                break;
            std::uint16_t const length = reader.u16(at + 2);
            std::uint16_t const coverage = reader.u16(at + 4);
            bool const horizontal = (coverage & 0x0001) != 0;
            bool const cross_stream = (coverage & 0x0004) != 0;
            if (horizontal && !cross_stream && (coverage >> 8) == 0)
                m_kern_subtables.push_back(static_cast<std::uint32_t>(at));
            if (length < 6)
                break;
            at += length;
        }
    }
}

std::int16_t TrueTypeFont::gpos_pair_adjustment(std::uint32_t subtable, std::uint16_t left, std::uint16_t right) const
{
    Reader const reader { m_bytes };
    std::uint16_t const format = reader.u16(subtable);
    std::uint16_t const value_format1 = reader.u16(subtable + 4);
    std::uint16_t const value_format2 = reader.u16(subtable + 6);
    if (!(value_format1 & 0x0004))
        return 0;
    int const index = coverage_index(reader, subtable + reader.u16(subtable + 2), left);
    if (index < 0)
        return 0;
    std::size_t const size1 = value_record_size(value_format1);
    std::size_t const size2 = value_record_size(value_format2);
    if (format == 1) {
        std::size_t const set_count = reader.u16(subtable + 8);
        if (static_cast<std::size_t>(index) >= set_count)
            return 0;
        std::size_t const set = subtable + reader.u16(subtable + 10 + static_cast<std::size_t>(index) * 2);
        std::size_t const pair_count = reader.u16(set);
        std::size_t const record_size = 2 + size1 + size2;
        if (!reader.has(set + 2, pair_count * record_size))
            return 0;
        std::size_t low = 0;
        std::size_t high = pair_count;
        while (low < high) {
            std::size_t const mid = (low + high) / 2;
            std::size_t const record = set + 2 + mid * record_size;
            std::uint16_t const second = reader.u16(record);
            if (second < right)
                low = mid + 1;
            else if (second > right)
                high = mid;
            else
                return value_x_advance(reader, record + 2, value_format1);
        }
        return 0;
    }
    if (format == 2) {
        std::uint16_t const class1 = glyph_class(reader, subtable + reader.u16(subtable + 8), left);
        std::uint16_t const class2 = glyph_class(reader, subtable + reader.u16(subtable + 10), right);
        std::size_t const class1_count = reader.u16(subtable + 12);
        std::size_t const class2_count = reader.u16(subtable + 14);
        if (class1 >= class1_count || class2 >= class2_count)
            return 0;
        std::size_t const record = subtable + 16 + (class1 * class2_count + class2) * (size1 + size2);
        return value_x_advance(reader, record, value_format1);
    }
    return 0;
}

std::int16_t TrueTypeFont::kern_table_adjustment(std::uint32_t subtable, std::uint16_t left, std::uint16_t right) const
{
    Reader const reader { m_bytes };
    std::size_t const pair_count = reader.u16(subtable + 6);
    std::size_t const pairs = subtable + 14;
    if (!reader.has(pairs, pair_count * 6))
        return 0;
    std::uint32_t const wanted = static_cast<std::uint32_t>(left) << 16 | right;
    std::size_t low = 0;
    std::size_t high = pair_count;
    while (low < high) {
        std::size_t const mid = (low + high) / 2;
        std::uint32_t const candidate = reader.u32(pairs + mid * 6);
        if (candidate < wanted)
            low = mid + 1;
        else if (candidate > wanted)
            high = mid;
        else
            return reader.i16(pairs + mid * 6 + 4);
    }
    return 0;
}

void TrueTypeFont::load_color()
{
    Reader const reader { m_bytes };
    constexpr std::size_t most = 64;
    // CBLC: one record per strike — its size (ppemY), its glyph range and
    // the index subtables that map the range into CBDT.
    if (m_cblc.length >= 8 && m_cbdt.present()) {
        std::size_t const sizes = std::min<std::size_t>(reader.u32(m_cblc.offset + 4), most);
        for (std::size_t i = 0; i < sizes; ++i) {
            std::size_t const at = m_cblc.offset + 8 + i * 48;
            if (!reader.has(at, 48))
                break;
            Strike strike;
            strike.offset = static_cast<std::uint32_t>(m_cblc.offset + reader.u32(at));
            strike.count = reader.u32(at + 8);
            strike.first_glyph = reader.u16(at + 40);
            strike.last_glyph = reader.u16(at + 42);
            strike.ppem = reader.u8(at + 45);
            if (strike.ppem == 0 || strike.count == 0 || strike.offset >= m_bytes.size())
                continue;
            m_strikes.push_back(strike);
        }
    }
    // sbix: one strike per size, each an offset per glyph and one past the last.
    if (m_sbix.length >= 8) {
        std::size_t const strikes = std::min<std::size_t>(reader.u32(m_sbix.offset + 4), most);
        for (std::size_t i = 0; i < strikes; ++i) {
            std::size_t const at = m_sbix.offset + reader.u32(m_sbix.offset + 8 + i * 4);
            if (!reader.has(at, 4))
                continue;
            Strike strike;
            strike.sbix = true;
            strike.ppem = reader.u16(at);
            strike.offset = static_cast<std::uint32_t>(at);
            if (strike.ppem == 0)
                continue;
            m_strikes.push_back(strike);
        }
    }
    std::sort(m_strikes.begin(), m_strikes.end(), [](Strike const& a, Strike const& b) { return a.ppem < b.ppem; });

    // COLR version 0 with the first CPAL palette.
    if (m_colr.length >= 14 && m_cpal.length >= 14 && reader.u16(m_colr.offset) == 0) {
        std::uint32_t const base_count = reader.u16(m_colr.offset + 2);
        std::size_t const base_records = m_colr.offset + reader.u32(m_colr.offset + 4);
        std::size_t const layer_records = m_colr.offset + reader.u32(m_colr.offset + 8);
        std::uint32_t const layer_count = reader.u16(m_colr.offset + 12);
        std::uint16_t const entries = reader.u16(m_cpal.offset + 2);
        std::uint16_t const palettes = reader.u16(m_cpal.offset + 4);
        std::uint16_t const records = reader.u16(m_cpal.offset + 6);
        std::size_t const colors = m_cpal.offset + reader.u32(m_cpal.offset + 8);
        std::uint16_t const first = reader.u16(m_cpal.offset + 12);
        if (base_count != 0 && entries != 0 && palettes != 0 && first + entries <= records
            && reader.has(base_records, static_cast<std::size_t>(base_count) * 6)
            && reader.has(layer_records, static_cast<std::size_t>(layer_count) * 4)
            && reader.has(colors + static_cast<std::size_t>(first) * 4, static_cast<std::size_t>(entries) * 4)) {
            m_color_glyph_count = base_count;
            m_color_base_records = static_cast<std::uint32_t>(base_records);
            m_color_layer_records = static_cast<std::uint32_t>(layer_records);
            m_color_layer_count = layer_count;
            m_palette_records = static_cast<std::uint32_t>(colors + static_cast<std::size_t>(first) * 4);
            m_palette_size = entries;
        }
    }
}

std::vector<TrueTypeFont::ColorLayer> TrueTypeFont::color_layers(std::uint16_t glyph) const
{
    std::vector<ColorLayer> layers;
    if (m_color_glyph_count == 0)
        return layers;
    Reader const reader { m_bytes };
    // The base glyph records are sorted by glyph.
    std::size_t low = 0;
    std::size_t high = m_color_glyph_count;
    while (low < high) {
        std::size_t const mid = (low + high) / 2;
        std::size_t const record = m_color_base_records + mid * 6;
        std::uint16_t const candidate = reader.u16(record);
        if (candidate < glyph) {
            low = mid + 1;
        } else if (candidate > glyph) {
            high = mid;
        } else {
            std::size_t const first = reader.u16(record + 2);
            std::size_t const count = std::min<std::size_t>(reader.u16(record + 4), 256);
            for (std::size_t k = 0; k < count && first + k < m_color_layer_count; ++k) {
                std::size_t const layer = m_color_layer_records + (first + k) * 4;
                ColorLayer out;
                out.glyph = reader.u16(layer);
                std::uint16_t const palette = reader.u16(layer + 2);
                if (palette == 0xFFFF) {
                    out.foreground = true;
                } else if (palette < m_palette_size) {
                    std::size_t const color = m_palette_records + static_cast<std::size_t>(palette) * 4;
                    out.blue = reader.u8(color);
                    out.green = reader.u8(color + 1);
                    out.red = reader.u8(color + 2);
                    out.alpha = reader.u8(color + 3);
                } else {
                    continue;
                }
                layers.push_back(out);
            }
            break;
        }
    }
    return layers;
}

std::optional<TrueTypeFont::BitmapGlyph> TrueTypeFont::bitmap_glyph(std::uint16_t glyph, float size) const
{
    if (m_strikes.empty())
        return std::nullopt;
    // The strike nearest the size: the smallest at or above it, then the
    // rest of those, then the ones below from the largest down — the first
    // that has the glyph.
    std::vector<Strike const*> order;
    for (Strike const& strike : m_strikes) {
        if (static_cast<float>(strike.ppem) >= size)
            order.push_back(&strike);
    }
    for (std::size_t i = m_strikes.size(); i-- > 0;) {
        if (static_cast<float>(m_strikes[i].ppem) < size)
            order.push_back(&m_strikes[i]);
    }
    for (Strike const* strike : order) {
        std::optional<BitmapGlyph> found = strike->sbix ? sbix_glyph(*strike, glyph) : cblc_glyph(*strike, glyph);
        if (found)
            return found;
    }
    return std::nullopt;
}

std::optional<TrueTypeFont::BitmapGlyph> TrueTypeFont::cblc_glyph(Strike const& strike, std::uint16_t glyph) const
{
    Reader const reader { m_bytes };
    if (glyph < strike.first_glyph || glyph > strike.last_glyph)
        return std::nullopt;
    std::size_t const array = strike.offset;
    std::size_t const subtables = std::min<std::size_t>(strike.count, 512);
    for (std::size_t i = 0; i < subtables; ++i) {
        std::size_t const entry = array + i * 8;
        if (!reader.has(entry, 8))
            return std::nullopt;
        std::uint16_t const first = reader.u16(entry);
        std::uint16_t const last = reader.u16(entry + 2);
        if (glyph < first || glyph > last)
            continue;
        std::size_t const sub = array + reader.u32(entry + 4);
        if (!reader.has(sub, 8))
            return std::nullopt;
        std::uint16_t const index_format = reader.u16(sub);
        std::uint16_t const image_format = reader.u16(sub + 2);
        std::size_t const image_data = m_cbdt.offset + reader.u32(sub + 4);
        BitmapGlyph out;
        out.ppem = strike.ppem;
        // The big metrics an index subtable can carry: height, width, the
        // bearings to the picture's left and top, the advance.
        auto const big_metrics = [&](std::size_t at) {
            out.height = reader.u8(at);
            out.width = reader.u8(at + 1);
            out.left = static_cast<std::int8_t>(reader.u8(at + 2));
            out.bottom = static_cast<std::int8_t>(reader.u8(at + 3)) - out.height;
        };
        std::size_t at = 0;
        std::size_t length = 0;
        std::size_t const k = static_cast<std::size_t>(glyph - first);
        switch (index_format) {
        case 1: {
            std::size_t const offsets = sub + 8 + k * 4;
            if (!reader.has(offsets, 8))
                return std::nullopt;
            std::uint32_t const from = reader.u32(offsets);
            std::uint32_t const to = reader.u32(offsets + 4);
            if (to <= from)
                return std::nullopt;
            at = image_data + from;
            length = to - from;
            break;
        }
        case 3: {
            std::size_t const offsets = sub + 8 + k * 2;
            if (!reader.has(offsets, 4))
                return std::nullopt;
            std::uint16_t const from = reader.u16(offsets);
            std::uint16_t const to = reader.u16(offsets + 2);
            if (to <= from)
                return std::nullopt;
            at = image_data + from;
            length = static_cast<std::size_t>(to - from);
            break;
        }
        case 2: {
            std::uint32_t const image_size = reader.u32(sub + 8);
            big_metrics(sub + 12);
            at = image_data + k * image_size;
            length = image_size;
            break;
        }
        case 4: {
            std::size_t const count = std::min<std::size_t>(reader.u32(sub + 8), 65536);
            if (!reader.has(sub + 12, (count + 1) * 4))
                return std::nullopt;
            for (std::size_t j = 0; j < count; ++j) {
                std::size_t const pair = sub + 12 + j * 4;
                if (reader.u16(pair) != glyph)
                    continue;
                std::uint16_t const from = reader.u16(pair + 2);
                std::uint16_t const to = reader.u16(pair + 6);
                if (to <= from)
                    return std::nullopt;
                at = image_data + from;
                length = static_cast<std::size_t>(to - from);
                break;
            }
            if (length == 0)
                return std::nullopt;
            break;
        }
        case 5: {
            std::uint32_t const image_size = reader.u32(sub + 8);
            big_metrics(sub + 12);
            std::size_t const count = std::min<std::size_t>(reader.u32(sub + 20), 65536);
            if (!reader.has(sub + 24, count * 2))
                return std::nullopt;
            std::size_t low = 0;
            std::size_t high = count;
            bool found = false;
            while (low < high) {
                std::size_t const mid = (low + high) / 2;
                std::uint16_t const candidate = reader.u16(sub + 24 + mid * 2);
                if (candidate < glyph) {
                    low = mid + 1;
                } else if (candidate > glyph) {
                    high = mid;
                } else {
                    at = image_data + mid * image_size;
                    length = image_size;
                    found = true;
                    break;
                }
            }
            if (!found)
                return std::nullopt;
            break;
        }
        default:
            return std::nullopt;
        }
        // The image: its own metrics when the format carries them, then the PNG.
        std::size_t png_at = at;
        std::size_t png_length = 0;
        if (image_format == 17) {
            if (length < 9)
                return std::nullopt;
            out.height = reader.u8(at);
            out.width = reader.u8(at + 1);
            out.left = static_cast<std::int8_t>(reader.u8(at + 2));
            out.bottom = static_cast<std::int8_t>(reader.u8(at + 3)) - out.height;
            png_at = at + 9;
            png_length = std::min<std::size_t>(reader.u32(at + 5), length - 9);
        } else if (image_format == 18) {
            if (length < 12)
                return std::nullopt;
            big_metrics(at);
            png_at = at + 12;
            png_length = std::min<std::size_t>(reader.u32(at + 8), length - 12);
        } else if (image_format == 19) {
            if (length < 4)
                return std::nullopt;
            png_at = at + 4;
            png_length = std::min<std::size_t>(reader.u32(at), length - 4);
        } else {
            return std::nullopt;
        }
        if (png_length < 8 || !reader.has(png_at, png_length))
            return std::nullopt;
        out.png.assign(m_bytes.begin() + static_cast<std::ptrdiff_t>(png_at),
            m_bytes.begin() + static_cast<std::ptrdiff_t>(png_at + png_length));
        return out;
    }
    return std::nullopt;
}

std::optional<TrueTypeFont::BitmapGlyph> TrueTypeFont::sbix_glyph(Strike const& strike, std::uint16_t glyph) const
{
    Reader const reader { m_bytes };
    if (glyph >= m_glyph_count)
        return std::nullopt;
    std::size_t const offsets = static_cast<std::size_t>(strike.offset) + 4 + static_cast<std::size_t>(glyph) * 4;
    if (!reader.has(offsets, 8))
        return std::nullopt;
    std::uint32_t const from = reader.u32(offsets);
    std::uint32_t const to = reader.u32(offsets + 4);
    if (to < from || to - from < 16)
        return std::nullopt;
    std::size_t const data = strike.offset + from;
    if (!reader.has(data, to - from))
        return std::nullopt;
    // A graphic's origin offsets name its bottom-left corner from the pen;
    // only PNG graphics are read (not 'dupe', which points at another
    // glyph's, nor JPEG or TIFF).
    if (reader.u32(data + 4) != tag_png)
        return std::nullopt;
    BitmapGlyph out;
    out.ppem = strike.ppem;
    out.left = reader.i16(data);
    out.bottom = reader.i16(data + 2);
    out.png.assign(m_bytes.begin() + static_cast<std::ptrdiff_t>(data + 8),
        m_bytes.begin() + static_cast<std::ptrdiff_t>(data + (to - from)));
    return out;
}

std::int16_t TrueTypeFont::kerning(std::uint16_t left, std::uint16_t right) const
{
    // GPOS: the first subtable that has the pair speaks for it — one that
    // kerns it by nothing reads as not having it, to the same width.
    for (std::uint32_t const subtable : m_gpos_pair_subtables) {
        if (std::int16_t const adjustment = gpos_pair_adjustment(subtable, left, right))
            return adjustment;
    }
    // The kern table's subtables accumulate.
    int total = 0;
    for (std::uint32_t const subtable : m_kern_subtables)
        total += kern_table_adjustment(subtable, left, right);
    return static_cast<std::int16_t>(std::clamp(total, -32768, 32767));
}

std::span<std::uint8_t const> TrueTypeFont::table(std::uint32_t tag) const
{
    for (auto const& [table_tag, table] : m_tables) {
        if (table_tag == tag)
            return std::span<std::uint8_t const>(m_bytes.data() + table.offset, table.length);
    }
    return {};
}

std::optional<TrueTypeFont::GlyphBox> TrueTypeFont::glyph_box(std::uint16_t glyph) const
{
    if (m_has_glyf) {
        std::uint32_t offset = 0;
        std::uint32_t length = 0;
        if (!glyph_span(glyph, offset, length) || length < 10)
            return std::nullopt;
        Reader const reader { m_bytes };
        GlyphBox box { reader.i16(offset + 2), reader.i16(offset + 4), reader.i16(offset + 6), reader.i16(offset + 8) };
        // The outline's origin is where hmtx puts the left side bearing;
        // the box is moved there when the two disagree.
        std::int16_t const bearing = left_side_bearing(glyph);
        auto const width = static_cast<std::int32_t>(box.x_max) - box.x_min;
        box.x_min = bearing;
        box.x_max = static_cast<std::int16_t>(std::clamp<std::int32_t>(bearing + width, -32768, 32767));
        return box;
    }
    std::optional<GlyphOutline> const shape = outline(glyph);
    if (!shape || shape->points.empty())
        return std::nullopt;
    return GlyphBox { shape->x_min, shape->y_min, shape->x_max, shape->y_max };
}

bool TrueTypeFont::glyph_span(std::uint16_t glyph, std::uint32_t& offset, std::uint32_t& length) const
{
    if (!m_has_glyf || glyph >= m_glyph_count)
        return false;
    Reader const reader { m_bytes };
    std::uint32_t start;
    std::uint32_t next;
    if (m_long_loca) {
        std::size_t const at = static_cast<std::size_t>(glyph) * 4;
        if (at + 8 > m_loca.length)
            return false;
        start = reader.u32(m_loca.offset + at);
        next = reader.u32(m_loca.offset + at + 4);
    } else {
        std::size_t const at = static_cast<std::size_t>(glyph) * 2;
        if (at + 4 > m_loca.length)
            return false;
        start = static_cast<std::uint32_t>(reader.u16(m_loca.offset + at)) * 2;
        next = static_cast<std::uint32_t>(reader.u16(m_loca.offset + at + 2)) * 2;
    }
    if (next < start || start > m_glyf.length)
        return false;
    next = std::min(next, m_glyf.length);
    offset = m_glyf.offset + start;
    length = next - start;
    return true;
}

std::optional<GlyphOutline> TrueTypeFont::outline(std::uint16_t glyph) const
{
    GlyphOutline out;
    if (!m_has_glyf && m_cff) {
        if (glyph >= m_glyph_count || !m_cff->outline(m_bytes, glyph, out))
            return std::nullopt;
        // Charstring units are the font's own unless the matrix says not.
        float const scale = m_cff->units_scale(m_units_per_em);
        if (scale != 1.0f) {
            for (GlyphPoint& point : out.points) {
                point.x = static_cast<std::int16_t>(std::clamp(std::lround(point.x * scale), -32768L, 32767L));
                point.y = static_cast<std::int16_t>(std::clamp(std::lround(point.y * scale), -32768L, 32767L));
            }
        }
    } else if (!outline_into(glyph, out, 0)) {
        return std::nullopt;
    }
    if (!out.points.empty()) {
        out.x_min = out.x_max = out.points[0].x;
        out.y_min = out.y_max = out.points[0].y;
        for (GlyphPoint const& point : out.points) {
            out.x_min = std::min(out.x_min, point.x);
            out.x_max = std::max(out.x_max, point.x);
            out.y_min = std::min(out.y_min, point.y);
            out.y_max = std::max(out.y_max, point.y);
        }
    }
    return out;
}

bool TrueTypeFont::outline_into(std::uint16_t glyph, GlyphOutline& out, int depth) const
{
    std::uint32_t offset = 0;
    std::uint32_t length = 0;
    if (!glyph_span(glyph, offset, length))
        return false;
    if (length == 0)
        return true; // no contours at all: a space
    if (length < 10)
        return false;
    std::int16_t const contour_count = Reader { m_bytes }.i16(offset);
    return contour_count >= 0 ? parse_simple_glyph(offset, length, out)
                              : parse_composite_glyph(offset, length, out, depth);
}

bool TrueTypeFont::parse_simple_glyph(std::uint32_t offset, std::uint32_t length,
    GlyphOutline& out) const
{
    Reader const reader { m_bytes };
    Cursor cursor(reader, offset, static_cast<std::size_t>(offset) + length);
    std::int16_t const contour_count = cursor.i16();
    cursor.skip(8); // the file's bounding box: recomputed from the points
    if (contour_count < 0)
        return false;

    std::size_t const base = out.points.size();
    std::vector<std::uint16_t> ends;
    ends.reserve(static_cast<std::size_t>(contour_count));
    for (std::int16_t i = 0; i < contour_count; ++i) {
        std::uint16_t const end = cursor.u16();
        if (i > 0 && end <= ends.back())
            return false; // contours must advance
        ends.push_back(end);
    }
    std::size_t const point_count = ends.empty() ? 0 : static_cast<std::size_t>(ends.back()) + 1;
    if (base + point_count > max_points)
        return false;
    cursor.skip(cursor.u16()); // instructions: no hinting here
    if (!cursor.ok())
        return false;

    std::vector<std::uint8_t> flags;
    flags.reserve(point_count);
    while (flags.size() < point_count && cursor.ok()) {
        std::uint8_t const flag = cursor.u8();
        flags.push_back(flag);
        if (flag & flag_repeat) {
            std::size_t const repeats = std::min<std::size_t>(cursor.u8(), point_count - flags.size());
            flags.insert(flags.end(), repeats, flag);
        }
    }
    if (!cursor.ok())
        return false;

    out.points.resize(base + point_count);
    long long value = 0;
    for (std::size_t i = 0; i < point_count; ++i) {
        std::uint8_t const flag = flags[i];
        if (flag & flag_x_short) {
            long long const delta = cursor.u8();
            value += (flag & flag_x_same_or_positive) ? delta : -delta;
        } else if (!(flag & flag_x_same_or_positive)) {
            value += cursor.i16();
        }
        out.points[base + i].x = clamp16(value);
        out.points[base + i].on_curve = (flag & flag_on_curve) != 0;
    }
    value = 0;
    for (std::size_t i = 0; i < point_count; ++i) {
        std::uint8_t const flag = flags[i];
        if (flag & flag_y_short) {
            long long const delta = cursor.u8();
            value += (flag & flag_y_same_or_positive) ? delta : -delta;
        } else if (!(flag & flag_y_same_or_positive)) {
            value += cursor.i16();
        }
        out.points[base + i].y = clamp16(value);
    }
    if (!cursor.ok())
        return false;
    for (std::uint16_t const end : ends)
        out.contour_ends.push_back(static_cast<std::uint16_t>(base + end));
    return true;
}

bool TrueTypeFont::parse_composite_glyph(std::uint32_t offset, std::uint32_t length,
    GlyphOutline& out, int depth) const
{
    if (depth >= max_composite_depth)
        return false;
    Reader const reader { m_bytes };
    Cursor cursor(reader, static_cast<std::size_t>(offset) + 10,
        static_cast<std::size_t>(offset) + length);
    int components = 0;
    std::uint16_t flags = 0;
    do {
        if (++components > max_components)
            return false;
        flags = cursor.u16();
        std::uint16_t const component = cursor.u16();
        bool const xy_values = (flags & comp_args_are_xy) != 0;
        long long arg1;
        long long arg2;
        if (flags & comp_args_are_words) {
            arg1 = xy_values ? cursor.i16() : cursor.u16();
            arg2 = xy_values ? cursor.i16() : cursor.u16();
        } else {
            arg1 = xy_values ? cursor.i8() : cursor.u8();
            arg2 = xy_values ? cursor.i8() : cursor.u8();
        }
        // The 2x2 in F2Dot14: x' = a*x + c*y, y' = b*x + d*y, in the order
        // the file spells them (xscale, scale01, scale10, yscale).
        long long a = 16384;
        long long b = 0;
        long long c = 0;
        long long d = 16384;
        if (flags & comp_have_scale) {
            a = d = cursor.i16();
        } else if (flags & comp_have_xy_scale) {
            a = cursor.i16();
            d = cursor.i16();
        } else if (flags & comp_have_two_by_two) {
            a = cursor.i16();
            b = cursor.i16();
            c = cursor.i16();
            d = cursor.i16();
        }
        if (!cursor.ok())
            return false;

        GlyphOutline child;
        if (!outline_into(component, child, depth + 1))
            return false;
        bool const identity = a == 16384 && b == 0 && c == 0 && d == 16384;
        if (!identity) {
            for (GlyphPoint& point : child.points) {
                long long const x = point.x;
                long long const y = point.y;
                point.x = clamp16(fixed_mul(a, x) + fixed_mul(c, y));
                point.y = clamp16(fixed_mul(b, x) + fixed_mul(d, y));
            }
        }
        long long dx;
        long long dy;
        if (xy_values) {
            dx = arg1;
            dy = arg2;
            if (!identity && (flags & comp_scaled_offset) && !(flags & comp_unscaled_offset)) {
                dx = fixed_mul(a, arg1) + fixed_mul(c, arg2);
                dy = fixed_mul(b, arg1) + fixed_mul(d, arg2);
            }
        } else {
            // Point matching: parent point arg1 lands on child point arg2.
            if (static_cast<std::size_t>(arg1) >= out.points.size()
                || static_cast<std::size_t>(arg2) >= child.points.size())
                return false;
            dx = out.points[static_cast<std::size_t>(arg1)].x
                - child.points[static_cast<std::size_t>(arg2)].x;
            dy = out.points[static_cast<std::size_t>(arg1)].y
                - child.points[static_cast<std::size_t>(arg2)].y;
        }
        if (out.points.size() + child.points.size() > max_points)
            return false;
        std::size_t const base = out.points.size();
        for (GlyphPoint const& point : child.points)
            out.points.push_back(GlyphPoint { clamp16(point.x + dx), clamp16(point.y + dy), point.on_curve });
        for (std::uint16_t const end : child.contour_ends)
            out.contour_ends.push_back(static_cast<std::uint16_t>(base + end));
    } while (flags & comp_more_components);
    return true;
}

}
