#include "Test.h"

#include "core/Unicode.h"
#include "html/Encoding.h"
#include "net/Url.h"
#include "html/TreeBuilder.h"
#include "html/TreeDump.h"

#include <string>
#include <string_view>

using namespace sashfold;
using html::Encoding;

namespace {

std::string sniff_name(std::string_view bytes)
{
    switch (html::sniff_encoding(bytes).encoding) {
    case Encoding::Utf8: return "utf-8";
    case Encoding::Utf16Le: return "utf-16le";
    case Encoding::Utf16Be: return "utf-16be";
    case Encoding::Windows1252: return "windows-1252";
    case Encoding::XUserDefined: return "x-user-defined";
    case Encoding::ShiftJis: return "shift_jis";
    default: return "another";
    }
    return "?";
}

} // namespace

int main()
{
    // --- BOM sniffing outranks everything ------------------------------------
    CHECK_EQ(sniff_name("\xEF\xBB\xBFhello"), "utf-8");
    CHECK_EQ(html::sniff_encoding("\xEF\xBB\xBFhello").bom_length, std::size_t { 3 });
    CHECK_EQ(sniff_name(std::string_view("\xFE\xFF\x00h", 4)), "utf-16be");
    CHECK_EQ(sniff_name(std::string_view("\xFF\xFEh\x00", 4)), "utf-16le");
    CHECK_EQ(sniff_name("\xEF\xBB\xBF<meta charset=windows-1252>"), "utf-8"); // BOM wins over meta

    // --- Label table ---------------------------------------------------------
    CHECK(text_encoding_from_label("UTF-8") == Encoding::Utf8);
    CHECK(text_encoding_from_label("  utf8\t") == Encoding::Utf8);
    CHECK(text_encoding_from_label("Latin1") == Encoding::Windows1252);
    CHECK(text_encoding_from_label("ISO-8859-1") == Encoding::Windows1252);
    CHECK(text_encoding_from_label("us-ascii") == Encoding::Windows1252);
    CHECK(text_encoding_from_label("UTF-16") == Encoding::Utf16Le);
    CHECK(text_encoding_from_label("x-user-defined") == Encoding::XUserDefined);
    CHECK(text_encoding_from_label("shift_jis") == Encoding::ShiftJis);
    CHECK(!text_encoding_from_label("").has_value());

    // --- Meta prescan --------------------------------------------------------
    CHECK_EQ(sniff_name("<html><head><meta charset=\"windows-1252\"></head>"), "windows-1252");
    CHECK_EQ(sniff_name("<meta charset=utf-8>"), "utf-8");
    CHECK_EQ(sniff_name("<META CHARSET=UTF-8>"), "utf-8");
    CHECK_EQ(sniff_name("<meta charset = 'iso-8859-1'>"), "windows-1252");
    CHECK_EQ(sniff_name("<meta http-equiv=\"Content-Type\" content=\"text/html; charset=windows-1252\">"),
        "windows-1252");
    // content= without the http-equiv pragma is inert (both directions).
    CHECK_EQ(sniff_name("<meta content=\"text/html; charset=utf-8\">x\x80"), "windows-1252");
    CHECK_EQ(sniff_name("<meta content=\"text/html; charset=windows-1252\">plain"), "utf-8");
    // A 16-bit family label from meta means UTF-8 (the bytes were ASCII-ish).
    CHECK_EQ(sniff_name("<meta charset=utf-16>\x80"), "utf-8");
    // x-user-defined from meta means windows-1252.
    CHECK_EQ(sniff_name("<meta charset=x-user-defined>"), "windows-1252");
    // Commented-out metas are skipped.
    CHECK_EQ(sniff_name("<!-- <meta charset=windows-1252> --><meta charset=utf-8>"), "utf-8");
    // Unknown label: prescan keeps going, later meta wins.
    CHECK_EQ(sniff_name("<meta charset=klingon><meta charset=utf-8>"), "utf-8");
    CHECK_EQ(sniff_name("<meta charset=shift_jis><meta charset=utf-8>"), "shift_jis");
    // A second charset attribute on the same meta is ignored.
    CHECK_EQ(sniff_name("<meta charset=utf-8 charset=windows-1252>"), "utf-8");
    // A meta past the first 1024 bytes counts when the parser would come to it.
    {
        std::string big(1100, 'a');
        big += "<meta charset=windows-1252>";
        CHECK_EQ(sniff_name(big), "windows-1252"); // (it changes the encoding)
    }

    // --- Fallbacks -----------------------------------------------------------
    CHECK_EQ(sniff_name("plain ascii"), "utf-8");
    CHECK_EQ(sniff_name("caf\xC3\xA9"), "utf-8"); // valid UTF-8 stays UTF-8
    CHECK_EQ(sniff_name("caf\xE9 au lait"), "windows-1252"); // invalid UTF-8 falls back

    // --- Decoders ------------------------------------------------------------
    CHECK(html::decode("caf\xE9", Encoding::Windows1252) == std::u32string(U"café"));
    CHECK(html::decode("\x80\x99", Encoding::Windows1252) == std::u32string(U"€™"));
    CHECK(html::decode(std::string { '\x8D', '\x9D' }, Encoding::Windows1252)
        == (std::u32string { 0x8D, 0x9D })); // C1 controls pass through
    CHECK(html::decode(std::string_view("h\x00i\x00", 4), Encoding::Utf16Le) == std::u32string(U"hi"));
    CHECK(html::decode(std::string_view("\x00h\x00i", 4), Encoding::Utf16Be) == std::u32string(U"hi"));
    // Surrogate pair: U+1F600 in UTF-16LE (D83D DE00).
    CHECK(html::decode(std::string_view("\x3D\xD8\x00\xDE", 4), Encoding::Utf16Le)
        == std::u32string(U"\U0001F600"));
    // Lone high surrogate and odd trailing byte become U+FFFD.
    CHECK(html::decode(std::string_view("\x3D\xD8", 2), Encoding::Utf16Le) == std::u32string(U"�"));
    CHECK(html::decode(std::string_view("h\x00i", 3), Encoding::Utf16Le) == std::u32string(U"h�"));

    // --- End to end: bytes in, tree out --------------------------------------
    {
        auto document = html::parse_document_bytes("<meta charset=windows-1252><p>caf\xE9");
        std::string const dump = html::dump_document(*document);
        CHECK(dump.find("caf\xC3\xA9") != std::string::npos); // é re-encoded as UTF-8 by the dump
    }
    {
        // UTF-16LE with BOM: "<p>hi"
        std::string bytes = "\xFF\xFE";
        for (char const c : std::string_view("<p>hi")) {
            bytes += c;
            bytes += '\0';
        }
        auto document = html::parse_document_bytes(bytes);
        std::string const dump = html::dump_document(*document);
        CHECK(dump.find("\"hi\"") != std::string::npos);
    }

    // --- The legacy encodings -------------------------------------------------
    {
        struct Case {
            char const* label;
            std::string_view bytes;
            std::u32string_view text;
        };
        Case const cases[] = {
            { "windows-1251", "\xCF\xF0\xE8\xE2\xE5\xF2", U"Привет" },
            { "koi8-r", "\xF0\xD2\xC9\xD7\xC5\xD4", U"Привет" },
            { "ibm866", "\x8F\xE0\xA8\xA2\xA5\xE2", U"Привет" },
            { "iso-8859-2", "\xB1\xEA", U"ąę" },
            { "shift_jis", "\x93\xFA\x96\x7B\x8C\xEA\xB1", U"日本語ｱ" },
            { "euc-jp", "\xC6\xFC\xCB\xDC\xB8\xEC\x8E\xB1", U"日本語ｱ" },
            { "iso-2022-jp", "a\x1B$BF|K\\8l\x1B(Bb", U"a日本語b" },
            { "euc-kr", "\xC7\xD1\xB1\xDB", U"한글" },
            { "gbk", "\xD6\xD0\xCE\xC4", U"中文" },
            { "gb18030", "\xD6\xD0\x81\x30\x81\x30\x90\x30\x81\x30", U"中\u0080\U00010000" },
            { "big5", "\xA4\xA4\xA4\xE5", U"中文" },
        };
        for (Case const& one : cases) {
            Encoding const encoding = *text_encoding_from_label(one.label);
            CHECK(html::decode(one.bytes, encoding) == one.text);
            // A byte at a time comes to the same.
            LegacyDecoder decoder(encoding);
            std::u32string pieces;
            for (char const& byte : one.bytes)
                decoder.decode({ &byte, 1 }, false, false, pieces);
            decoder.decode({}, true, false, pieces);
            CHECK(pieces == one.text);
            CHECK_EQ(html::encode_for_form(to_utf8(one.text), encoding), std::string(one.bytes));
        }
        // Half a character at the end is an error; and a byte that cannot
        // follow is read again when it is ASCII.
        CHECK(html::decode("\x93", Encoding::ShiftJis) == std::u32string(U"\uFFFD"));
        CHECK(html::decode("\x93<b>", Encoding::EucKr) == std::u32string(U"\uFFFD<b>"));
        // What an encoding has no bytes for goes as a reference.
        CHECK_EQ(html::encode_for_form("я中", Encoding::Windows1251), std::string("\xFF&#20013;"));
        CHECK(html::decode("anything", Encoding::Replacement) == std::u32string(U"\uFFFD"));
        // An address on such a page has its query in the page's encoding, and
        // nothing else.
        net::Url base = *net::parse_url("http://example.test/");
        base.query_encoding = Encoding::ShiftJis;
        CHECK_EQ(net::parse_url("/日?q=日本 я中", &base)->serialize(), "http://example.test/%E6%97%A5?q=%93%FA%96{%20%84%91%92%86");
        CHECK_EQ(net::parse_url("ws://example.test/?q=日", &base)->serialize(), "ws://example.test/?q=%E6%97%A5");
    }

    // --- Which it is ----------------------------------------------------------
    {
        html::EncodingHints from_web;
        from_web.web = true;
        // The transport comes before the page's own word, a mark before both.
        html::EncodingHints named = from_web;
        named.charset = "euc-kr";
        CHECK(html::sniff_encoding("<meta charset=big5>", named).encoding == Encoding::EucKr);
        CHECK(html::sniff_encoding("\xEF\xBB\xBF<meta charset=big5>", named).encoding == Encoding::Utf8);
        CHECK(html::sniff_encoding("<meta charset=big5>", from_web).encoding == Encoding::Big5);
        // UTF-8 that does not say so: a file's, not a server's.
        CHECK(html::sniff_encoding("caf\xC3\xA9").encoding == Encoding::Utf8);
        CHECK(html::sniff_encoding("caf\xC3\xA9", from_web).encoding == Encoding::Windows1252);
        // It may say so late, as long as it is the page that does.
        std::string const filler = "<!doctype html><!-- " + std::string(2000, 'x') + " -->";
        CHECK(html::sniff_encoding(filler + "<meta charset=utf-8>caf\xC3\xA9", from_web).encoding == Encoding::Utf8);
        CHECK(html::sniff_encoding(filler + "<script>'<meta charset=big5>'</script>", from_web).encoding == Encoding::Windows1252);
        // Around it a page that does.
        html::EncodingHints framed = from_web;
        framed.parent = Encoding::Koi8R;
        CHECK(html::sniff_encoding("plain", framed).encoding == Encoding::Koi8R);
        // And nobody's word: what the bytes make words in.
        auto const guessed = [&](std::u32string_view text, Encoding encoding) {
            return html::sniff_encoding("<p>" + html::encode_for_form(to_utf8(text), encoding) + "</p>", from_web).encoding == encoding;
        };
        std::u32string_view const russian = U"Все счастливые семьи похожи друг на друга, каждая несчастливая семья несчастлива по-своему.";
        CHECK(guessed(russian, Encoding::Windows1251));
        CHECK(guessed(russian, Encoding::Koi8U));
        CHECK(guessed(russian, Encoding::Ibm866));
        std::u32string_view const japanese = U"吾輩は猫である。名前はまだ無い。どこで生れたかとんと見当がつかぬ。";
        CHECK(guessed(japanese, Encoding::ShiftJis));
        CHECK(guessed(japanese, Encoding::EucJp));
        CHECK(guessed(U"모든 인간은 태어날 때부터 자유로우며 그 존엄과 권리에 있어 동등하다.", Encoding::EucKr));
        CHECK(guessed(U"人人生而自由，在尊严和权利上一律平等。他们赋有理性和良心。", Encoding::Gbk));
        CHECK(guessed(U"人人生而自由，在尊嚴和權利上一律平等。他們賦有理性和良心。", Encoding::Big5));
        CHECK(guessed(U"Όλοι οι άνθρωποι γεννιούνται ελεύθεροι και ίσοι στην αξιοπρέπεια.", Encoding::Windows1253));
        CHECK(guessed(U"Zażółć gęślą jaźń, wszyscy ludzie rodzą się wolni i równi.", Encoding::Windows1250));
        CHECK(guessed(U"Tous les êtres humains naissent libres et égaux en dignité.", Encoding::Windows1252));
    }

    return sashfold::test::report("encoding");
}
