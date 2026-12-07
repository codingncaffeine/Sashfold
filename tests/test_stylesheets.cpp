#include "Test.h"

#include "css/Parser.h"
#include "css/StyleResolver.h"
#include "css/Stylesheets.h"
#include "dom/Dom.h"
#include "html/TreeBuilder.h"
#include "net/Http.h"
#include "net/Url.h"
#include "text/FontManager.h"
#include "ui/ShellLoader.h"

#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

// External stylesheets: <link rel=stylesheet> and @import fetched in
// cascade order through a fetcher the caller supplies, relative references
// resolved against the document, cycles and depth bounded, print sheets
// and alternates left alone; bytes decoded by the CSS charset rules; the
// cascade honoring the order the sheets arrived in. Then the real shell
// loader over data: URLs, so no network is needed.

using namespace sashfold;

namespace {

struct FakeFetcher {
    std::map<std::string, std::string> sheets; // url -> text
    std::vector<std::string> requested;

    std::optional<css::FetchedSheet> operator()(net::Url const& url, std::string_view)
    {
        requested.push_back(url.serialize());
        auto const it = sheets.find(url.serialize());
        if (it == sheets.end())
            return std::nullopt;
        return css::FetchedSheet { std::vector<std::uint8_t>(it->second.begin(), it->second.end()),
            "text/css" };
    }
};

dom::Element const* find_by_id(dom::Node const& node, std::string_view id)
{
    if (node.is_element()) {
        auto const& element = static_cast<dom::Element const&>(node);
        if (dom::Attr const* attribute = element.find_attribute("id"); attribute
            && attribute->value == id)
            return &element;
    }
    for (dom::Node const* child : node.children()) {
        if (dom::Element const* found = find_by_id(*child, id))
            return found;
    }
    return nullptr;
}

int red_of(css::StyleMap const& styles, dom::Document const& document, std::string_view id)
{
    dom::Element const* element = find_by_id(document, id);
    if (!element)
        return -1;
    auto const it = styles.find(element);
    return it == styles.end() ? -1 : it->second.color.r;
}

std::vector<std::uint8_t> bytes_of(std::string_view text)
{
    return std::vector<std::uint8_t>(text.begin(), text.end());
}

} // namespace

int main()
{
    // --- Collection: order, resolution, conditions, cycles -----------------------
    net::Url const base = *net::parse_url("https://example.test/dir/page.html");
    FakeFetcher fetcher;
    fetcher.sheets["https://example.test/dir/a.css"]
        = "@import \"b.css\";\n@import url(sub/c.css) print;\np { color: rgb(1, 0, 0) }";
    fetcher.sheets["https://example.test/dir/b.css"] = "@import 'a.css';\np { color: rgb(2, 0, 0) }";
    fetcher.sheets["https://example.test/dir/sub/c.css"] = "p { color: rgb(3, 0, 0) }";
    fetcher.sheets["https://example.test/abs.css"] = "p { color: rgb(4, 0, 0) }";
    fetcher.sheets["https://cdn.test/x.css"] = "p { color: rgb(5, 0, 0) }";
    auto const document = html::parse_document(std::string_view(R"(<!doctype html>
<html><head>
  <style>p { color: rgb(9, 0, 0) }</style>
  <link rel="stylesheet" href="a.css">
  <link rel="alternate stylesheet" href="/abs.css">
  <link rel="StyleSheet" href="/abs.css" media="print">
  <link rel="stylesheet" href="https://cdn.test/missing.css">
  <link rel="stylesheet">
  <link rel="stylesheet" href="/abs.css" disabled>
  <link rel="icon" href="/favicon.ico">
  <link rel="stylesheet" href="/abs.css" type="text/plain">
  <style media="print">p { color: rgb(8, 0, 0) }</style>
  <style type="text/less">p { color: rgb(6, 0, 0) }</style>
  <style type="TEXT/CSS">p { color: rgb(7, 0, 0) }</style>
  <link rel="stylesheet" href="https://cdn.test/x.css" type="text/css" media="screen, print">
</head><body><p id="p">text</p></body></html>)"));
    std::vector<css::SheetSource> const sheets = css::collect_stylesheets(*document, &base,
        [&](net::Url const& url, std::string_view nonce) { return fetcher(url, nonce); });
    // In order: the first <style>, b (imported by a, whose import of a is a
    // cycle), a itself, the last <style>, then x. Print, alternate,
    // disabled, wrongly typed and missing sheets are absent.
    if (CHECK_EQ(sheets.size(), 5u)) {
        CHECK(sheets[0].text.find("rgb(9") != std::string::npos);
        CHECK(sheets[0].url && sheets[0].url->serialize() == base.serialize());
        CHECK(sheets[1].text.find("rgb(2") != std::string::npos);
        CHECK(sheets[1].url && sheets[1].url->serialize() == "https://example.test/dir/b.css");
        CHECK(sheets[2].text.find("rgb(1") != std::string::npos);
        CHECK(sheets[3].text.find("rgb(7") != std::string::npos);
        CHECK(sheets[4].text.find("rgb(5") != std::string::npos);
    }
    // Each URL asked for once: a, b, missing, x; never c (print) or abs.
    CHECK_EQ(fetcher.requested.size(), 4u);
    auto const asked = [&](std::string const& url) {
        return std::find(fetcher.requested.begin(), fetcher.requested.end(), url)
            != fetcher.requested.end();
    };
    CHECK(asked("https://example.test/dir/a.css"));
    CHECK(asked("https://example.test/dir/b.css"));
    CHECK(asked("https://cdn.test/missing.css"));
    CHECK(asked("https://cdn.test/x.css"));
    CHECK(!asked("https://example.test/dir/sub/c.css"));
    CHECK(!asked("https://example.test/abs.css"));

    // The cascade takes the sheets in that order: the last one wins.
    CHECK_EQ(red_of(css::resolve_styles(*document, sheets), *document, "p"), 5);
    // Without a fetcher only the <style> elements count.
    CHECK_EQ(red_of(css::resolve_styles(*document), *document, "p"), 7);
    CHECK(css::collect_stylesheets(*document, nullptr, {}).size() == 2);

    // Imports stop a few levels down.
    FakeFetcher deep;
    for (int level = 0; level < 10; ++level) {
        deep.sheets["https://deep.test/" + std::to_string(level) + ".css"]
            = "@import \"" + std::to_string(level + 1) + ".css\"; p { color: rgb(" + std::to_string(level) + ", 0, 0) }";
    }
    auto const deep_document = html::parse_document(std::string_view(
        R"(<link rel="stylesheet" href="https://deep.test/0.css"><p id="p">x</p>)"));
    std::vector<css::SheetSource> const deep_sheets = css::collect_stylesheets(*deep_document, nullptr,
        [&](net::Url const& url, std::string_view nonce) { return deep(url, nonce); });
    CHECK_EQ(deep_sheets.size(), 5u); // levels 4, 3, 2, 1, 0
    CHECK(!deep_sheets.empty() && deep_sheets.back().text.find("rgb(0,") != std::string::npos);

    // --- @import parsing ----------------------------------------------------------------
    std::vector<std::string> const imports = css::import_urls(
        "@charset \"utf-8\";\n@import url(\"a.css\");\n@import 'b.css' screen;\n"
        "@import url(c.css) print;\n@import url(d.css) (min-width: 1px);\np {}\n@import \"late.css\";");
    if (CHECK_EQ(imports.size(), 3u)) {
        CHECK_EQ(imports[0], std::string("a.css"));
        CHECK_EQ(imports[1], std::string("b.css"));
        CHECK_EQ(imports[2], std::string("d.css"));
    }

    // --- @font-face ------------------------------------------------------------------------------
    css::MediaContext const font_media { 800, 600 };
    std::vector<css::FontFaceRule> const faces = css::font_face_rules(
        "@font-face { font-family: Ahem; src: url('/fonts/Ahem.ttf'); }\n"
        "@font-face { font-family: \"Two Words\"; font-weight: bold; font-style: italic;\n"
        "  src: local(\"Two Words\"), url(two.woff2) format(\"woff2\"), url(two.ttf) format(truetype) tech(variations); }\n"
        "@font-face { font-family: Ranged; font-weight: 300 800; src: url(ranged.otf) format(\"opentype\"); }\n"
        "@media (min-width: 600px) { @font-face { font-family: Wide; src: url(wide.ttf); } }\n"
        "@media (max-width: 500px) { @font-face { font-family: Narrow; src: url(narrow.ttf); } }\n"
        "@font-face { font-family: Subset; font-stretch: condensed;\n"
        "  unicode-range: U+0041-005A, u+00E9, U+1F6??, U+110000; src: url(subset.ttf); }\n"
        "@font-face { src: url(nameless.ttf); }\n"
        "@font-face { font-family: Sourceless; }\n"
        "@font-face { font-family: Junk; src: 12px; }\n",
        font_media);
    if (CHECK_EQ(faces.size(), 5u)) {
        CHECK_EQ(faces[0].family, std::string("Ahem"));
        CHECK_EQ(faces[0].weight, 400);
        CHECK_EQ(faces[0].stretch, 100);
        CHECK(faces[0].unicode_ranges.empty());
        CHECK(!faces[0].italic);
        // The descriptors that pick and restrict a face: font-stretch as a
        // percentage, and unicode-range tokenized again as ranges — a
        // wildcard fills its low digits, a range past Unicode is dropped.
        CHECK_EQ(faces[4].family, std::string("Subset"));
        CHECK_EQ(faces[4].stretch, 75);
        if (CHECK_EQ(faces[4].unicode_ranges.size(), 3u)) {
            CHECK(faces[4].unicode_ranges[0] == std::make_pair(char32_t { 0x41 }, char32_t { 0x5A }));
            CHECK(faces[4].unicode_ranges[1] == std::make_pair(char32_t { 0xE9 }, char32_t { 0xE9 }));
            CHECK(faces[4].unicode_ranges[2] == std::make_pair(char32_t { 0x1F600 }, char32_t { 0x1F6FF }));
        }
        CHECK_EQ(faces[0].sources.size(), 1u);
        CHECK_EQ(faces[0].sources[0].url, std::string("/fonts/Ahem.ttf"));
        CHECK(faces[0].sources[0].format.empty());
        CHECK_EQ(faces[1].family, std::string("Two Words"));
        CHECK_EQ(faces[1].weight, 700);
        CHECK(faces[1].italic);
        if (CHECK_EQ(faces[1].sources.size(), 3u)) {
            CHECK_EQ(faces[1].sources[0].local, std::string("Two Words"));
            CHECK(faces[1].sources[0].url.empty());
            CHECK_EQ(faces[1].sources[1].url, std::string("two.woff2"));
            CHECK_EQ(faces[1].sources[1].format, std::string("woff2"));
            CHECK_EQ(faces[1].sources[2].url, std::string("two.ttf"));
            CHECK_EQ(faces[1].sources[2].format, std::string("truetype"));
        }
        CHECK_EQ(faces[2].weight, 300);
        CHECK_EQ(faces[3].family, std::string("Wide"));
    }
    // Fetching: the first readable source of each rule, resolved against
    // its sheet, each URL once; a rule whose sources are all web-font
    // formats or unreachable brings nothing.
    FakeFetcher font_fetcher;
    font_fetcher.sheets["https://example.test/dir/fonts/a.ttf"] = "AAAA";
    font_fetcher.sheets["https://example.test/dir/w.woff"] = "WOFF";
    font_fetcher.sheets["https://example.test/two.ttf"] = "TWO";
    std::vector<css::SheetSource> const font_sheets {
        css::SheetSource { "@font-face { font-family: A; src: url(fonts/a.ttf); }\n"
                           "@font-face { font-family: A; font-weight: 700; src: url(fonts/a.ttf); }\n"
                           "@font-face { font-family: W; src: url(w.woff) format(\"woff\"), url(w.woff2); }\n"
                           "@font-face { font-family: Gone; src: url(missing.ttf), url(fonts/a.ttf?v=2#x); }\n",
            base },
        css::SheetSource { "@font-face { font-family: Two; src: local(Two), url(/two.ttf) format(truetype); }",
            base },
    };
    std::vector<text::PageFont> const fonts = css::collect_page_fonts(font_sheets,
        [&](net::Url const& url, std::string_view nonce) { return font_fetcher(url, nonce); }, font_media);
    if (CHECK_EQ(fonts.size(), 4u)) {
        CHECK_EQ(fonts[0].family, std::string("A"));
        CHECK_EQ(fonts[0].bytes.size(), 4u);
        CHECK_EQ(fonts[1].weight, 700);
        CHECK_EQ(fonts[2].family, std::string("W")); // a WOFF is a font this engine reads
        CHECK(fonts[2].bytes == bytes_of("WOFF"));
        CHECK_EQ(fonts[3].family, std::string("Two"));
        CHECK(fonts[3].bytes == bytes_of("TWO"));
    }
    // a.ttf once, w.woff once, missing.ttf once, a.ttf?v=2 once (a different
    // URL), two.ttf once; no woff2 at all.
    CHECK_EQ(font_fetcher.requested.size(), 5u);
    CHECK(std::find(font_fetcher.requested.begin(), font_fetcher.requested.end(),
              std::string("https://example.test/dir/w.woff2"))
        == font_fetcher.requested.end());
    CHECK(css::collect_page_fonts(font_sheets, {}, font_media).empty());

    // --- Decoding ----------------------------------------------------------------------------
    CHECK_EQ(css::decode_stylesheet(bytes_of("\xEF\xBB\xBFp{}"), ""), std::string("p{}"));
    CHECK_EQ(css::decode_stylesheet(bytes_of(std::string_view("\xFF\xFEp\0{\0}\0", 8)), ""),
        std::string("p{}"));
    CHECK_EQ(css::decode_stylesheet(bytes_of("a\xE9"), "text/css; charset=windows-1252"),
        std::string("a\xC3\xA9"));
    CHECK_EQ(css::decode_stylesheet(bytes_of("a\xE9"), "text/css; charset=\"ISO-8859-1\""),
        std::string("a\xC3\xA9"));
    CHECK_EQ(css::decode_stylesheet(bytes_of("@charset \"windows-1252\";\xE9"), ""),
        std::string("@charset \"windows-1252\";\xC3\xA9"));
    CHECK_EQ(css::decode_stylesheet(bytes_of("\xC3\xA9"), "text/css"), std::string("\xC3\xA9"));
    CHECK_EQ(css::decode_stylesheet(bytes_of("\xE9"), ""), std::string("\xEF\xBF\xBD")); // U+FFFD

    // --- Media queries --------------------------------------------------------------------------
    css::MediaContext const wide { 800, 600 };
    css::MediaContext const narrow { 400, 700 };
    auto const wide_says = [&](char const* query) { return css::media_query_matches(query, wide); };
    auto const narrow_says = [&](char const* query) { return css::media_query_matches(query, narrow); };
    // A scaled display: the viewport is 800 device px, which is 400 CSS px
    // at a scale of two, and a query's lengths are CSS px.
    {
        css::MediaContext const scaled { 800, 600, 2 };
        auto const scaled_says = [&](char const* query) { return css::media_query_matches(query, scaled); };
        CHECK(scaled_says("(max-width: 400px)"));
        CHECK(!scaled_says("(min-width: 401px)"));
        CHECK(scaled_says("(min-width: 25em)"));
        CHECK(!scaled_says("(min-width: 26em)"));
        CHECK(scaled_says("(width: 100vw)"));
        CHECK(scaled_says("(min-resolution: 2dppx)"));
        CHECK(scaled_says("(resolution: 192dpi)"));
        CHECK(!scaled_says("(min-resolution: 3x)"));
        CHECK(scaled_says("(-webkit-min-device-pixel-ratio: 2)"));
        CHECK(!css::media_query_matches("(min-resolution: 2dppx)", wide));
    }
    // Styles resolved for that display land in device px: every absolute
    // length doubled, the initial font size with them, and the relative
    // units off those; a query in a sheet judged in CSS px.
    {
        auto const scaled_document = html::parse_document(std::string_view(R"(<!doctype html>
<html><head><style>
  p { width: 100px; font-size: 1em; margin-left: 1in; border-top: medium solid; padding-left: 2rem }
  h1 { font-size: x-large; line-height: 3ex }
  #vw { width: 50vw }
  @media (max-width: 400px) { #q { color: rgb(9, 0, 0) } }
  @media (max-width: 399px) { #q { color: rgb(1, 0, 0) } }
</style></head><body><p id="p">p</p><h1 id="h">h</h1><div id="vw">v</div><div id="q">q</div></body></html>)"));
        std::vector<css::SheetSource> const scaled_sheets = css::collect_stylesheets(*scaled_document, nullptr, {});
        css::StyleMap const styles = css::resolve_styles(*scaled_document, scaled_sheets, css::MediaContext { 800, 600, 2 });
        auto const style_of = [&](std::string_view id) -> css::ComputedStyle const* {
            dom::Element const* element = find_by_id(*scaled_document, id);
            auto const it = element ? styles.find(element) : styles.end();
            return it == styles.end() ? nullptr : &it->second;
        };
        css::ComputedStyle const* p = style_of("p");
        css::ComputedStyle const* h = style_of("h");
        css::ComputedStyle const* vw = style_of("vw");
        CHECK(p && h && vw);
        if (p && h && vw) {
            CHECK_EQ(p->width.value, 200.0f);
            CHECK_EQ(p->font_size, 32.0f);
            CHECK_EQ(p->margin_left.value, 192.0f);
            CHECK_EQ(p->border_top.width, 6.0f);
            CHECK_EQ(p->padding_left.value, 64.0f);
            CHECK_EQ(h->font_size, 48.0f);
            CHECK_EQ(vw->width.value, 400.0f);
        }
        CHECK_EQ(red_of(styles, *scaled_document, "q"), 9);
        // The same sheets at scale one: the written numbers.
        css::StyleMap const plain = css::resolve_styles(*scaled_document, scaled_sheets, css::MediaContext { 800, 600, 1 });
        auto const plain_it = plain.find(find_by_id(*scaled_document, "p"));
        CHECK(plain_it != plain.end() && plain_it->second.width.value == 100.0f && plain_it->second.font_size == 16.0f);
        CHECK_EQ(red_of(plain, *scaled_document, "q"), 0); // 800 CSS px: neither query holds, the color stays black
    }
    CHECK(wide_says(""));
    CHECK(wide_says("screen"));
    CHECK(wide_says("all"));
    CHECK(wide_says("Screen, print"));
    CHECK(wide_says("only screen and (min-width: 1px)"));
    CHECK(wide_says("not print"));
    CHECK(!wide_says("print"));
    CHECK(!wide_says("print, speech"));
    CHECK(!wide_says("not screen"));
    CHECK(!wide_says("tty"));
    // Widths, both syntaxes, and the em unit.
    CHECK(wide_says("(min-width: 600px)"));
    CHECK(!narrow_says("(min-width: 600px)"));
    CHECK(!wide_says("(max-width: 599px)"));
    CHECK(narrow_says("(max-width: 599px)"));
    CHECK(wide_says("(max-width: 50em)"));
    CHECK(wide_says("(width >= 800px)"));
    CHECK(!wide_says("(width > 800px)"));
    CHECK(wide_says("(600px <= width <= 900px)"));
    CHECK(!narrow_says("(600px <= width <= 900px)"));
    CHECK(wide_says("screen and (min-width: 600px) and (max-width: 900px)"));
    CHECK(!wide_says("screen and (min-width: 600px) and (max-width: 700px)"));
    CHECK(wide_says("(min-width: 900px), (min-height: 500px)")); // a list: any query
    CHECK(wide_says("((min-width: 900px) or (min-height: 500px))"));
    CHECK(!wide_says("not all and (min-width: 600px)"));
    CHECK(narrow_says("not all and (min-width: 600px)"));
    // Orientation, ratio, resolution, the preference and pointer features.
    CHECK(wide_says("(orientation: landscape)"));
    CHECK(narrow_says("(orientation: portrait)"));
    CHECK(wide_says("(min-aspect-ratio: 4/3)"));
    CHECK(!narrow_says("(min-aspect-ratio: 4/3)"));
    CHECK(wide_says("(min-resolution: 1dppx)"));
    CHECK(!wide_says("(min-resolution: 2dppx)"));
    CHECK(wide_says("(-webkit-min-device-pixel-ratio: 1)"));
    CHECK(!wide_says("(-webkit-min-device-pixel-ratio: 1.5)"));
    CHECK(wide_says("(prefers-color-scheme: light)"));
    CHECK(!wide_says("(prefers-color-scheme: dark)"));
    CHECK(wide_says("(prefers-reduced-motion: no-preference)"));
    CHECK(!wide_says("(prefers-reduced-motion: reduce)"));
    CHECK(wide_says("(hover: hover) and (pointer: fine)"));
    CHECK(!wide_says("(hover: none)"));
    CHECK(wide_says("(scripting: none)"));
    CHECK(wide_says("(color)"));
    CHECK(!wide_says("(monochrome)"));
    CHECK(wide_says("not all and (monochrome)"));
    // Unknown features make their query false, even negated; garbage too.
    CHECK(!wide_says("(made-up-feature: 3)"));
    CHECK(!wide_says("not all and (made-up-feature: 3)"));
    CHECK(!wide_says("screen and"));
    CHECK(wide_says("screen and (made-up: 1), screen")); // the other query carries the list
    // The <link media> and @import gates see the same evaluator.
    CHECK(css::import_urls("@import url(a.css) (min-width: 600px);", narrow).empty());
    CHECK_EQ(css::import_urls("@import url(a.css) layer(base) screen and (min-width: 600px);", wide).size(), 1u);
    // css-cascade-5 §2: the layer an import goes into, the layers named
    // ahead of it, and a supports() condition that keeps it out.
    {
        std::vector<css::ImportRule> const rules = css::import_rules(
            "@layer reset, theme.dark; @import 'a.css' layer(theme.dark); @import 'b.css' layer;"
            " @import 'c.css' supports(display: grid); @import 'd.css' supports(not (display: grid));"
            " @import 'e.css' supports(made-up: 1) layer(x);",
            wide);
        CHECK_EQ(rules.size(), 3u);
        if (rules.size() == 3) {
            CHECK(rules[0].url == "a.css" && rules[0].layer == std::optional<std::string>("theme.dark"));
            CHECK(rules[0].layers_before == std::vector<std::string>({ "reset", "theme.dark" }));
            CHECK(rules[1].url == "b.css" && rules[1].layer == std::optional<std::string>(""));
            CHECK(rules[2].url == "c.css" && !rules[2].layer);
        }
    }

    // --- @media blocks in the cascade ---------------------------------------------------------
    auto const responsive = html::parse_document(std::string_view(R"(<!doctype html>
<html><head><style>
  @media screen { @media (min-width: 1px) { p { color: rgb(9, 0, 0) } } }
  @media print { p { color: rgb(6, 0, 0) } }
  @media not all and (monochrome) { p { color: rgb(8, 0, 0) } }
  @media screen and (max-width: 500px) { p { color: rgb(7, 0, 0) } }
  @media (min-width: 600px) { p { color: rgb(5, 0, 0) } }
  @supports (display: no-such-display) { p { color: rgb(4, 0, 0) } }
</style></head><body><p id="p">x</p></body></html>)"));
    std::vector<css::SheetSource> const responsive_sheets
        = css::collect_stylesheets(*responsive, nullptr, {});
    // The @supports condition is unmet, so its rule, written last, adds
    // nothing; the @media blocks decide.
    CHECK_EQ(red_of(css::resolve_styles(*responsive, responsive_sheets, wide), *responsive, "p"), 5);
    CHECK_EQ(red_of(css::resolve_styles(*responsive, responsive_sheets, narrow), *responsive, "p"), 7);
    // A compiled set resolves the same, as often as asked, and counts the
    // rules the context admitted (the UA sheet's included).
    css::StyleSet const wide_set(responsive_sheets, wide);
    css::StyleSet const narrow_set(responsive_sheets, narrow);
    CHECK_EQ(red_of(css::resolve_styles(*responsive, wide_set), *responsive, "p"), 5);
    CHECK_EQ(red_of(css::resolve_styles(*responsive, wide_set), *responsive, "p"), 5);
    CHECK_EQ(red_of(css::resolve_styles(*responsive, narrow_set), *responsive, "p"), 7);
    CHECK_EQ(wide_set.rule_count(), narrow_set.rule_count());
    CHECK(wide_set.rule_count() > 3);
    CHECK_EQ(wide_set.media().width, 800.0f);
    // Whether a set would hold the same rules for another viewport: it
    // would while every condition it met comes to what it came to. The
    // sheet's conditions turn at 500 and 600 px (the one inside the print
    // block was never met); 800 wide, neither 700 nor 601 changes any, 599
    // turns one, 450 two — and another scale is never the same.
    CHECK(wide_set.same_rules_for(wide));
    CHECK(wide_set.same_rules_for(css::MediaContext { 700, 300 }));
    CHECK(wide_set.same_rules_for(css::MediaContext { 601, 600 }));
    CHECK(!wide_set.same_rules_for(css::MediaContext { 599, 600 }));
    CHECK(!wide_set.same_rules_for(narrow));
    CHECK(narrow_set.same_rules_for(css::MediaContext { 500, 100 }));
    CHECK(!narrow_set.same_rules_for(css::MediaContext { 501, 700 }));
    CHECK(!wide_set.same_rules_for(css::MediaContext { 800, 600, 2 }));
    // Whether the last resolution took a length against the viewport: none
    // here; and one that does is resolved against the size the set was last
    // told (set_viewport), the sheets not read again.
    static_cast<void>(css::resolve_styles(*responsive, wide_set));
    CHECK(!wide_set.viewport_lengths());
    auto const measured = html::parse_document(std::string_view(
        R"HTML(<style>p { width: 50vw; margin-left: 10vh }</style><p id="p">x</p>)HTML"));
    css::StyleSet measured_set(css::collect_stylesheets(*measured, nullptr, {}), wide);
    auto const width_of = [&](css::StyleMap const& styles) {
        for (auto const& [element, style] : styles) {
            if (element->is_html("p"))
                return style.width.value;
        }
        return -1.0f;
    };
    CHECK_EQ(width_of(css::resolve_styles(*measured, measured_set)), 400.0f);
    CHECK(measured_set.viewport_lengths());
    measured_set.set_viewport(500, 600);
    CHECK_EQ(measured_set.media().width, 500.0f);
    CHECK_EQ(width_of(css::resolve_styles(*measured, measured_set)), 250.0f);
    CHECK(measured_set.viewport_lengths());
    // By side: a length against the height alone says so, and the width's
    // is not said of it.
    auto const tall = html::parse_document(std::string_view(R"HTML(<style>p { height: 50vh }</style><p id="p">x</p>)HTML"));
    css::StyleSet const tall_set(css::collect_stylesheets(*tall, nullptr, {}), wide);
    static_cast<void>(css::resolve_styles(*tall, tall_set));
    CHECK(tall_set.viewport_height_lengths());
    CHECK(!tall_set.viewport_width_lengths());
    CHECK(measured_set.viewport_width_lengths());
    CHECK(measured_set.viewport_height_lengths()); // its margin is in vh
    // A sheet is read once and kept for the sets compiled from it — for the
    // sixty-four sheets used last. A set holds what it was compiled from for
    // as long as it lives: seventy other sheets later, this one's sheet long
    // out of the keeping, it resolves as it did.
    {
        std::vector<css::SheetSource> early { css::SheetSource { "p { color: rgb(11, 0, 0) }", std::nullopt } };
        css::StyleSet const early_set(early, wide);
        CHECK_EQ(red_of(css::resolve_styles(*responsive, early_set), *responsive, "p"), 11);
        for (int i = 0; i < 70; ++i) {
            std::vector<css::SheetSource> other {
                css::SheetSource { "p { color: rgb(" + std::to_string(100 + i) + ", 0, 0) }", std::nullopt } };
            css::StyleSet const other_set(other, wide);
            CHECK_EQ(red_of(css::resolve_styles(*responsive, other_set), *responsive, "p"), 100 + i);
        }
        CHECK_EQ(red_of(css::resolve_styles(*responsive, early_set), *responsive, "p"), 11);
        // And read again, it is the sheet it was.
        css::StyleSet const again_set(early, narrow);
        CHECK_EQ(red_of(css::resolve_styles(*responsive, again_set), *responsive, "p"), 11);
    }
    auto const link_media = html::parse_document(std::string_view(
        R"HTML(<style media="(max-width: 500px)">p { color: rgb(3, 0, 0) }</style><p id="p">x</p>)HTML"));
    CHECK_EQ(css::collect_stylesheets(*link_media, nullptr, {}, wide).size(), 0u);
    CHECK_EQ(css::collect_stylesheets(*link_media, nullptr, {}, narrow).size(), 1u);
    // An XHTML page's CDATA-wrapped sheet, parsed as HTML: the markers are
    // dropped so the sheet is not swallowed into a bracket block.
    auto const cdata = html::parse_document(std::string_view(
        "<style>\n  <![CDATA[\n  p { color: rgb(9, 0, 0) }\n  ]]>\n</style><p id=\"p\">x</p>"));
    CHECK_EQ(red_of(css::resolve_styles(*cdata), *cdata, "p"), 9);
    auto const plain_brackets = html::parse_document(std::string_view(
        "<style>p { color: rgb(9, 0, 0) } ]]></style><p id=\"p\">x</p>"));
    CHECK_EQ(red_of(css::resolve_styles(*plain_brackets), *plain_brackets, "p"), 9);

    // --- The shell loader, over data: URLs -----------------------------------------------------
    ui::ShellLoader loader;
    net::Url const page = *net::parse_url(
        "data:text/html,<link rel=stylesheet href=\"data:text/css,p{color:rgb(6,0,0)}\"><p id=q>q</p>");
    net::FetchResult const result = loader.load(page, "", false);
    if (CHECK(result.response.has_value())) {
        auto const loaded = html::parse_document_bytes(
            std::string(result.response->body.begin(), result.response->body.end()));
        std::vector<css::SheetSource> const loaded_sheets = css::collect_stylesheets(*loaded,
            &result.response->final_url, [&](net::Url const& url, std::string_view) -> std::optional<css::FetchedSheet> {
                net::FetchResult sub = loader.load_subresource(url, result.response->final_url, "");
                if (!sub.response || sub.response->status != 200)
                    return std::nullopt;
                std::string const* type = net::find_header(sub.response->headers, "content-type");
                return css::FetchedSheet { std::move(sub.response->body), type ? *type : "" };
            });
        CHECK_EQ(loaded_sheets.size(), 1u);
        CHECK_EQ(red_of(css::resolve_styles(*loaded, loaded_sheets), *loaded, "q"), 6);
    }

    // --- Each sheet's text is parsed once ------------------------------------------
    // The shell collects a page's sheets again whenever a script adds one,
    // and then gathers their fonts and compiles their rules again. Every
    // reader shares one parsed sheet per text, so the second round parses
    // nothing, and the first parses each text once (plus the user-agent
    // sheet, if nothing above has had it parsed yet).
    {
        FakeFetcher once;
        once.sheets["https://example.test/once/a.css"]
            = "@import \"b.css\";\n@font-face { font-family: OnceFace; src: url(once.ttf) }\np { color: rgb(11, 0, 0) }";
        once.sheets["https://example.test/once/b.css"] = "p { color: rgb(12, 0, 0) }";
        once.sheets["https://example.test/once/once.ttf"] = "FONT BYTES ONE";
        net::Url const once_base = *net::parse_url("https://example.test/once/page.html");
        auto const once_document = html::parse_document(std::string_view(R"(<!doctype html>
<html><head><link rel="stylesheet" href="a.css"><style>p { color: rgb(13, 0, 0) }</style></head>
<body><p id="p">text</p></body></html>)"));
        auto const fetch = [&](net::Url const& url, std::string_view nonce) { return once(url, nonce); };
        auto const round = [&]() {
            std::vector<css::SheetSource> const round_sheets = css::collect_stylesheets(*once_document, &once_base, fetch);
            std::vector<text::PageFont> const round_fonts = css::collect_page_fonts(round_sheets, fetch);
            css::StyleSet const round_set(round_sheets, {}, &once_base);
            return round_sheets.size() + round_fonts.size();
        };
        std::size_t const before = css::stylesheets_parsed();
        std::size_t const hashed_before = text::font_bytes_hashed();
        CHECK_EQ(round(), 4u); // three sheets and the font
        std::size_t const first = css::stylesheets_parsed() - before;
        CHECK(first >= 3 && first <= 4);
        CHECK_EQ(text::font_bytes_hashed() - hashed_before, std::size_t { 1 });
        CHECK_EQ(round(), 4u);
        CHECK_EQ(css::stylesheets_parsed() - before, first);
        // The font's bytes are hashed once for the URL, not once a round...
        CHECK_EQ(text::font_bytes_hashed() - hashed_before, std::size_t { 1 });
        // ...unless the bytes at the URL change, even at the same length.
        once.sheets["https://example.test/once/once.ttf"] = "FONT BYTES TWO";
        CHECK_EQ(round(), 4u);
        CHECK_EQ(text::font_bytes_hashed() - hashed_before, std::size_t { 2 });
    }

    // A font source still on its way holds its rule: the rule takes no
    // later source meanwhile (a fallback it would be seen to swap away
    // from), and the next collection, with the source come, has it. A rule
    // whose first readable source cannot be had at all takes the next.
    {
        std::vector<css::SheetSource> const waiting_sheets {
            css::SheetSource { "@font-face { font-family: Slow; src: url(slow.ttf), url(quick.ttf); }\n"
                               "@font-face { font-family: Gone; src: url(missing.ttf), url(quick.ttf); }\n"
                               "@font-face { font-family: Quick; src: url(quick.ttf); }\n",
                *net::parse_url("https://example.test/w/page.css") },
        };
        bool slow_pending = true;
        std::size_t asked_for_quick = 0;
        auto const waiting_fetch = [&](net::Url const& url, std::string_view) -> std::optional<css::FetchedSheet> {
            std::string const key = url.serialize();
            if (key == "https://example.test/w/slow.ttf") {
                if (slow_pending) {
                    css::FetchedSheet waiting { {}, "" };
                    waiting.pending = true;
                    return waiting;
                }
                return css::FetchedSheet { bytes_of("SLOW"), "" };
            }
            if (key == "https://example.test/w/quick.ttf") {
                ++asked_for_quick;
                return css::FetchedSheet { bytes_of("QUICK"), "" };
            }
            return std::nullopt;
        };
        std::vector<text::PageFont> const first = css::collect_page_fonts(waiting_sheets, waiting_fetch);
        if (CHECK_EQ(first.size(), 2u)) {
            CHECK_EQ(first[0].family, std::string("Gone"));
            CHECK(first[0].bytes == bytes_of("QUICK"));
            CHECK_EQ(first[1].family, std::string("Quick"));
        }
        CHECK_EQ(asked_for_quick, std::size_t { 1 }); // once for both rules
        slow_pending = false;
        std::vector<text::PageFont> const second = css::collect_page_fonts(waiting_sheets, waiting_fetch);
        if (CHECK_EQ(second.size(), 3u)) {
            CHECK_EQ(second[0].family, std::string("Slow"));
            CHECK(second[0].bytes == bytes_of("SLOW"));
        }
    }

    // --- Fonts on demand ---------------------------------------------------------------------
    // Collected to be fetched when text needs them, a page's fonts are every
    // rule's descriptors and readable sources and not one fetch; the ones
    // the page has asked for already are fetched as they always were.
    {
        std::vector<css::SheetSource> const lazy_sheets {
            css::SheetSource { "@font-face { font-family: One; src: url(one.eot), url(one.woff2) format(\"woff2\"), url(one.ttf); }\n"
                               "@font-face { font-family: Two; font-weight: 700; unicode-range: U+41-5A; src: url(two.ttf); }\n"
                               "@font-face { font-family: Old; src: url(old.eot); }\n"
                               "@font-face { font-family: Slow; src: url(slow.ttf), url(one.ttf); }\n",
                *net::parse_url("https://example.test/lazy/page.css") },
        };
        std::vector<std::string> fetched;
        bool slow_pending = true;
        css::SheetFetcher const lazy_fetch = [&](net::Url const& url, std::string_view) -> std::optional<css::FetchedSheet> {
            std::string const key = url.serialize();
            fetched.push_back(key);
            if (key == "https://example.test/lazy/slow.ttf" && slow_pending) {
                css::FetchedSheet waiting { {}, "" };
                waiting.pending = true;
                return waiting;
            }
            if (key.ends_with(".woff2"))
                return std::nullopt;
            return css::FetchedSheet { bytes_of("FONT " + key), "" };
        };
        auto const font_loader = std::make_shared<text::PageFontLoader>();
        std::vector<text::PageFont> const declared = css::collect_page_fonts(lazy_sheets, lazy_fetch, {}, font_loader);
        CHECK(fetched.empty());
        if (CHECK_EQ(declared.size(), 3u)) { // Old has no source this engine reads
            CHECK_EQ(declared[0].family, std::string("One"));
            CHECK(declared[0].bytes.empty());
            if (CHECK(declared[0].waiting != nullptr)) {
                // The sources in the order to try them, each where it is; the .eot left out.
                CHECK(declared[0].waiting->urls
                    == (std::vector<std::string> { "https://example.test/lazy/one.woff2", "https://example.test/lazy/one.ttf" }));
                CHECK(declared[0].waiting->loader == font_loader);
                CHECK(!declared[0].waiting->coming);
            }
            CHECK_EQ(declared[1].family, std::string("Two"));
            CHECK_EQ(declared[1].weight, 700);
            CHECK(declared[1].unicode_ranges == (std::vector<std::pair<char32_t, char32_t>> { { 0x41, 0x5A } }));
            CHECK(declared[1].waiting != nullptr);
            CHECK_EQ(declared[2].family, std::string("Slow"));
        }
        // What the page has asked for, by its first source, is fetched as a
        // collection fetches: the next source where the first cannot be had,
        // and a font still on its way left waiting and marked as coming.
        auto const was_asked = [](std::string const& source) {
            return source == "https://example.test/lazy/one.woff2" || source == "https://example.test/lazy/slow.ttf";
        };
        std::vector<text::PageFont> const some = css::collect_page_fonts(lazy_sheets, lazy_fetch, {}, font_loader, was_asked);
        CHECK(fetched
            == (std::vector<std::string> { "https://example.test/lazy/one.woff2", "https://example.test/lazy/one.ttf",
                "https://example.test/lazy/slow.ttf" }));
        if (CHECK_EQ(some.size(), 3u)) {
            CHECK(some[0].waiting == nullptr);
            CHECK(some[0].bytes == bytes_of("FONT https://example.test/lazy/one.ttf"));
            CHECK(some[0].bytes_hash != 0);
            CHECK(some[1].waiting != nullptr && some[1].bytes.empty());
            CHECK(some[2].waiting != nullptr && some[2].waiting->coming);
        }
        slow_pending = false;
        std::vector<text::PageFont> const all = css::collect_page_fonts(lazy_sheets, lazy_fetch, {}, font_loader, was_asked);
        if (CHECK_EQ(all.size(), 3u)) {
            CHECK(all[2].waiting == nullptr);
            CHECK(all[2].bytes == bytes_of("FONT https://example.test/lazy/slow.ttf"));
        }

        // A page may declare more fonts than it will ever be allowed to
        // fetch at once: collected whole, the fortieth is among them, where
        // the collection that fetches every one stops at its bound.
        std::string many;
        for (int i = 0; i < 40; ++i)
            many += "@font-face { font-family: Many" + std::to_string(i) + "; src: url(many" + std::to_string(i) + ".ttf); }\n";
        std::vector<css::SheetSource> const many_sheets {
            css::SheetSource { many, *net::parse_url("https://example.test/lazy/many.css") },
        };
        std::vector<text::PageFont> const many_declared = css::collect_page_fonts(many_sheets, lazy_fetch, {}, font_loader);
        if (CHECK_EQ(many_declared.size(), 40u))
            CHECK_EQ(many_declared[39].family, std::string("Many39"));
        CHECK_EQ(css::collect_page_fonts(many_sheets, lazy_fetch).size(), 32u);

        // A page that fetches where it stands: the loader tries a font's
        // sources in order, hashes what came as a collection does, and
        // answers that there is none when none can be had — and once the
        // page's fetcher is gone, the loader is empty.
        std::shared_ptr<text::PageFontLoader> kept;
        if (!text::page_fonts_on_demand()) {
            // Switched off (SASHFOLD_LAZY=0), the same page fetches every
            // font as its sheets are read, as it always did.
            css::FontsOnDemand const on_demand(lazy_fetch);
            slow_pending = false;
            std::vector<text::PageFont> const eager = on_demand.collect(lazy_sheets);
            if (CHECK_EQ(eager.size(), 3u)) {
                CHECK(eager[0].waiting == nullptr && !eager[0].bytes.empty());
                CHECK(eager[2].waiting == nullptr && !eager[2].bytes.empty());
            }
        } else {
            css::FontsOnDemand const on_demand(lazy_fetch);
            std::vector<text::PageFont> const waiting = on_demand.collect(lazy_sheets);
            if (CHECK_EQ(waiting.size(), 3u) && CHECK(waiting[0].waiting != nullptr)) {
                kept = waiting[0].waiting->loader;
                fetched.clear();
                text::PageFontLoad const one = (*kept)(*waiting[0].waiting);
                CHECK(one.outcome == text::PageFontLoad::Outcome::Loaded);
                CHECK(one.bytes == bytes_of("FONT https://example.test/lazy/one.ttf"));
                CHECK(one.bytes_hash != 0);
                CHECK(fetched
                    == (std::vector<std::string> { "https://example.test/lazy/one.woff2", "https://example.test/lazy/one.ttf" }));
                text::PageFontWait nowhere;
                nowhere.urls = { "https://example.test/lazy/none.woff2" };
                CHECK((*kept)(nowhere).outcome == text::PageFontLoad::Outcome::Failed);
                slow_pending = true;
                CHECK((*kept)(*waiting[2].waiting).outcome == text::PageFontLoad::Outcome::Coming);
            }
        }
        CHECK(!text::page_fonts_on_demand() || (kept && !*kept));

        // A fetch's answer as a loader gives it: nothing for a fetch that
        // failed, that is still on its way, or that came back empty.
        CHECK(!css::loaded_page_font("https://example.test/x.ttf", std::nullopt));
        CHECK(!css::loaded_page_font("https://example.test/x.ttf", css::FetchedSheet { {}, "" }));
        std::optional<text::PageFontLoad> const loaded
            = css::loaded_page_font("https://example.test/x.ttf", css::FetchedSheet { bytes_of("X"), "" });
        CHECK(loaded && loaded->outcome == text::PageFontLoad::Outcome::Loaded && loaded->bytes == bytes_of("X"));
    }

    return test::report("stylesheets");
}
