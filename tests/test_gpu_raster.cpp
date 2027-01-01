#include "Test.h"

#include "GpuCompare.h"
#include "core/Bitmap.h"
#include "css/StyleResolver.h"
#include "dom/Dom.h"
#include "html/TreeBuilder.h"
#include "layout/Layout.h"
#include "paint/DisplayList.h"
#include "paint/Painter.h"
#include "text/FontManager.h"

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>

// The display list's player on the GPU held to the software one: a page
// with every kind of item, and lists recorded by hand for the kinds a page
// needs a fetch for, played both ways and compared pixel by pixel — whole,
// in parts, with every kind in turn left to the software player, and again
// from the caches. The pictures are compared premultiplied, as the GPU
// holds them, and agree when no channel of any pixel is more than 2 apart.
//
// It runs on whatever Vulkan device the machine has, a CPU implementation
// included; with none it says so and is not run, unless
// SASHFOLD_REQUIRE_GPU=1 makes that a failure.

using namespace sashfold;

#ifdef SASHFOLD_VULKAN

namespace {

using gpu::raster::Rasterizer;
using Kind = paint::DisplayList::Kind;

struct Page {
    std::unique_ptr<dom::Document> document;
    css::StyleMap styles;
    layout::LayoutResult result;
};

Page lay_out(std::string_view html, float width)
{
    Page page;
    page.document = html::parse_document(html);
    page.styles = css::resolve_styles(*page.document, css::collect_stylesheets(*page.document, nullptr, {}), {});
    page.result = layout::layout_document(*page.document, page.styles, width);
    return page;
}

// One of everything the painter draws without a fetch.
char const* const everything = R"HTML(<!doctype html><html><head><style>
body { margin: 8px; font-size: 16px; background: #fbfbf4 }
div { box-sizing: border-box }
.card { width: 300px; height: 70px; margin: 12px 20px; padding: 6px }
</style></head><body>
<div class="card" style="background: #2a6; border-radius: 18px 4px 30px 9px / 10px 22px; border: 3px solid #135">rounded</div>
<div class="card" style="border: 6px dotted #c33; border-right: 9px double #36c; border-bottom: 5px dashed #282; border-left: 8px groove #999">borders</div>
<div class="card" style="background: linear-gradient(40deg, #f06, #48f 60%, transparent), radial-gradient(circle at 30% 40%, #ff0, #080); border-radius: 12px">gradients</div>
<div class="card" style="background: repeating-conic-gradient(from 20deg, #000 0 10%, #fc0 0 20%)"></div>
<div class="card" style="background: #fff; box-shadow: 4px 6px 9px 2px rgba(0,0,0,.5), inset -3px -3px 6px #06c; border-radius: 10px">shadows</div>
<div class="card" style="font-size: 24px; color: #314; text-decoration: underline wavy #c0c; text-shadow: 2px 3px 2px #0a0, -3px -2px 0 rgba(200,0,0,.6)">Decorated <s>struck</s> <span style="text-decoration: overline dotted">dotted</span> <span style="text-decoration: underline dashed; -webkit-text-stroke: 1px #06c">dashes</span></div>
<div class="card" style="font-size: 2em; text-decoration: underline blue; width: 380px">This text is <sup style="text-decoration: underline green">raised</sup> <sub style="font-size: 13px">and lowered</sub>.</div>
<div class="card" style="color: rgba(20, 40, 160, .55); font-weight: bold; font-style: italic">Plain words in a translucent ink, bold and slanted.</div>
<div class="card" style="opacity: .6; background: #c40"><div style="background: #04c; width: 120px; height: 40px; margin-left: 100px">opacity</div></div>
<div class="card" style="opacity: .5; background: #093; overflow: hidden; border-radius: 20px"><div style="opacity: .5; background: #fff; height: 30px">an opacity in an opacity</div></div>
<div class="card" style="transform: rotate(8deg) scale(.9); background: #7b3; border: 2px solid #000">turned</div>
<div class="card" style="transform: scale(1.4, .7); transform-origin: 0 0; background: #b37">stretched</div>
<div class="card" style="filter: blur(2px) drop-shadow(5px 5px 2px #000) hue-rotate(40deg); background: #e80; width: 200px">filtered</div>
<div class="card" style="clip-path: polygon(0 0, 100% 20%, 80% 100%, 10% 80%); background: #08a">cut</div>
<div class="card" style="mask-image: linear-gradient(90deg, #000, transparent); background: #a08">masked</div>
<div class="card" style="background: #777"><div style="mix-blend-mode: multiply; background: #fc3; width: 150px; height: 40px">blended</div></div>
<div class="card" style="background: linear-gradient(#f00, #00f); -webkit-background-clip: text; background-clip: text; color: transparent; font-size: 40px">INK</div>
<div class="card" style="overflow: hidden; border-radius: 30px; background: #ddd"><div style="background: #306; color: #fff; width: 400px; height: 100px; margin: -10px">clipped along a curve</div></div>
<div class="card" style="outline: 3px dashed #f0f; outline-offset: 2px; writing-mode: vertical-rl; height: 110px">vertical <u>text</u></div>
<div class="card" style="outline: 4px solid #0aa; border-radius: 9px">ringed</div>
<div class="card" style="backdrop-filter: blur(3px) invert(1); position: relative; top: -40px; left: 60px; border-radius: 8px">behind</div>
<div class="card" style="opacity: .7"><div style="backdrop-filter: invert(1); height: 30px">behind, in a group</div></div>
<div class="card"><input type="checkbox" checked> <input type="radio"> <input value="field"> <select><option>one</option></select> <button>press</button></div>
<div class="card" style="columns: 3; column-rule: 2px dotted #050">a b c d e f g h i j k l m n o p q r s t u v w x y z a b c d e f g h</div>
</body></html>)HTML";

// A picture with something different in every pixel, translucent in part.
std::shared_ptr<Bitmap> pattern(int width, int height, unsigned seed)
{
    auto picture = std::make_shared<Bitmap>(width, height, Color::rgba(0, 0, 0, 0));
    std::span<std::uint8_t> const pixels = picture->writable_pixels();
    unsigned state = seed * 2654435761u + 12345u;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            state = state * 1664525u + 1013904223u;
            std::size_t const at = (static_cast<std::size_t>(y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(x)) * 4u;
            pixels[at + 0] = static_cast<std::uint8_t>((state >> 8) ^ static_cast<unsigned>(x));
            pixels[at + 1] = static_cast<std::uint8_t>((state >> 16) ^ static_cast<unsigned>(y));
            pixels[at + 2] = static_cast<std::uint8_t>(state >> 24);
            pixels[at + 3] = x < width / 2 ? 255 : static_cast<std::uint8_t>((x * 7 + y * 13) & 0xff);
        }
    }
    return picture;
}

// What the kinds a page needs a fetch for draw, recorded by hand: pictures
// as they are, shrunk and grown, under a clip and a rounded one; an
// opening; tiles of a picture; a border image.
paint::DisplayList by_hand()
{
    paint::DisplayList list;
    paint::Recorder target(list, 320, 260, std::nullopt);
    target.fill_rect(Rect { 0, 0, 320, 260 }, Color::rgb(250, 240, 220));
    auto const first = pattern(60, 40, 1);
    auto const second = pattern(200, 160, 2);
    target.picture(first, Rect { 10, 10, 60, 40 }, false);
    target.picture(second, Rect { 80, 10, 50, 40 }, false);
    target.picture(first, Rect { 140, 10, 150, 90 }, false);
    target.set_clip(Rect { 20, 110, 70, 50 });
    target.picture(second, Rect { 0, 100, 200, 160 }, false);
    target.set_clip(std::nullopt);
    RoundedRect curve = RoundedRect::of(Rect { 110, 110, 90, 70 });
    curve.top_left_x = curve.top_left_y = 30;
    curve.bottom_right_x = 40;
    curve.bottom_right_y = 20;
    target.push_round_clip(curve);
    target.picture(second, Rect { 100, 100, 110, 90 }, false);
    target.fill_rect(Rect { 150, 100, 30, 90 }, Color::rgba(200, 0, 0, 120));
    target.punch(Rect { 120, 150, 40, 20 });
    target.truncate_round_clips(0);
    target.punch(Rect { 30, 60, 20, 20 });
    paint::DisplayList::Tiles tiles;
    tiles.picture = first;
    tiles.width = 30;
    tiles.height = 20;
    tiles.start_x = 205.5f;
    tiles.start_y = 195;
    tiles.step_x = 34;
    tiles.step_y = 22;
    tiles.end_x = 320;
    tiles.end_y = 260;
    tiles.clip = Rect { 210, 200, 100, 55 };
    target.set_clip(tiles.clip);
    target.tiles(tiles);
    target.set_clip(std::nullopt);
    paint::DisplayList::BorderImage image;
    image.picture = second;
    image.width = 200;
    image.height = 160;
    image.pieces.push_back({ 0, 0, 40, 40, Rect { 10, 190, 20, 20 }, { 10, 20, 20, 1 }, { 190, 20, 20, 1 } });
    image.pieces.push_back({ 40, 0, 120, 40, Rect { 30, 190, 120, 20 }, { 30, 30, 30, 4 }, { 190, 20, 20, 1 } });
    target.border_image(image, Rect { 10, 190, 140, 20 });
    return list;
}

struct Both {
    Bitmap software;
    Bitmap drawn;
    test::GpuCompare::Difference difference;
};

// A list, or a part of it, played both ways.
Both play_both(Rasterizer& rasterizer, paint::DisplayList const& list, Rect part, Rasterizer::Options const& options = {})
{
    Both both { Bitmap(part.width, part.height, Color::rgba(0, 0, 0, 0)), Bitmap(1, 1), {} };
    Bitmap whole(list.width, list.height, Color::rgba(0, 0, 0, 0));
    paint::play(list, whole);
    both.software.blit(whole, -part.x, -part.y);
    Rasterizer::Picture* const picture = rasterizer.make_picture(part.width, part.height);
    CHECK(picture != nullptr);
    if (!picture)
        return both;
    bool const played = rasterizer.play(list, *picture, part, options);
    CHECK(played);
    if (!played)
        std::cerr << "  " << rasterizer.error() << "\n";
    CHECK(rasterizer.read_back(*picture, both.drawn));
    rasterizer.destroy_picture(picture);
    both.difference = test::GpuCompare::difference(both.software, both.drawn);
    return both;
}

std::uint64_t all_ways(Rasterizer::Counts const& counts, Kind kind)
{
    std::size_t const index = static_cast<std::size_t>(kind);
    return counts.drawn[index] + counts.kept[index] + counts.software[index] + counts.read_back[index];
}

void test_gpu()
{
    char const* const required = std::getenv("SASHFOLD_REQUIRE_GPU");
    std::string error;
    gpu::vulkan::DeviceWish wish;
    wish.software_too = true;
    std::unique_ptr<gpu::vulkan::Device> const device = gpu::vulkan::Device::open(wish, error);
    if (!device) {
        std::cout << "no Vulkan device (" << error << "): the display list on the GPU is not run\n";
        if (required && std::strcmp(required, "1") == 0)
            test::fail("SASHFOLD_REQUIRE_GPU=1 and no Vulkan device: " + error, __FILE__, __LINE__);
        return;
    }
    std::cout << "the display list on " << device->name() << (device->is_software() ? " (a CPU implementation)" : "") << "\n";
    std::unique_ptr<Rasterizer> const rasterizer = Rasterizer::create(*device, error);
    CHECK(rasterizer != nullptr);
    if (!rasterizer) {
        std::cerr << "  " << error << "\n";
        return;
    }

    int const width = 420;
    Page const page = lay_out(everything, static_cast<float>(width));
    int const height = static_cast<int>(page.result.page_height + 0.5f);
    paint::DisplayList const list = paint::record_page(width, height, std::nullopt, page.result);
    Rect const whole { 0, 0, width, height };

    // --- The page, whole ---------------------------------------------------------
    {
        Both const both = play_both(*rasterizer, list, whole);
        CHECK_EQ(both.difference.past, 0);
        CHECK(both.difference.greatest <= 2);
        // The picture is not an empty one that an empty one would match.
        CHECK(both.drawn.pixel(40, 40) == Color::rgb(0x22, 0xaa, 0x66));
        // Every kind of item on the page went one way or another, and the
        // kinds the GPU draws went its way.
        Rasterizer::Counts const& counts = rasterizer->counts();
        for (Kind const kind : { Kind::FillRect, Kind::FillRounded, Kind::FillRoundRect, Kind::Ring, Kind::BorderRing, Kind::Tiles,
                 Kind::OuterShadow, Kind::InsetShadow, Kind::Text, Kind::TextShadow, Kind::BackdropFilter, Kind::Opacity, Kind::Effects,
                 Kind::Transform, Kind::Apart }) {
            if (!CHECK(all_ways(counts, kind) > 0))
                std::cerr << "  no item of kind " << static_cast<int>(kind) << " was played\n";
        }
        auto const of = [](std::array<std::uint64_t, Rasterizer::kinds> const& way, Kind kind) { return way[static_cast<std::size_t>(kind)]; };
        CHECK(of(counts.drawn, Kind::FillRect) > 0);
        CHECK(of(counts.drawn, Kind::Text) > 0);
        CHECK(of(counts.kept, Kind::Text) > 0); // the decorated runs
        CHECK(of(counts.drawn, Kind::Opacity) >= 3);
        CHECK_EQ(of(counts.read_back, Kind::Opacity), 1u); // the one with a backdrop filter in it
        CHECK(of(counts.kept, Kind::FillRounded) > 0);
        CHECK(of(counts.kept, Kind::BorderRing) > 0);
        CHECK(of(counts.kept, Kind::OuterShadow) > 0);
        CHECK(of(counts.kept, Kind::Tiles) > 0);
        CHECK(of(counts.kept, Kind::Transform) > 0);
        CHECK(of(counts.read_back, Kind::BackdropFilter) > 0);
        CHECK(of(counts.read_back, Kind::Effects) > 0); // the blend mode
        CHECK(counts.glyphs > 20);
    }

    // --- Again, from what was kept -----------------------------------------------
    {
        Rasterizer::Counts const before = rasterizer->counts();
        Both const both = play_both(*rasterizer, list, whole);
        CHECK_EQ(both.difference.past, 0);
        Rasterizer::Counts const& after = rasterizer->counts();
        CHECK_EQ(after.glyphs, before.glyphs);
        // Only what reads the page under it is drawn afresh and sent again:
        // the glyphs, the kept pictures and the clips' coverage are not.
        CHECK(after.uploaded_bytes - before.uploaded_bytes < before.uploaded_bytes * 3 / 4);
        CHECK_EQ(after.software[static_cast<std::size_t>(Kind::Text)], before.software[static_cast<std::size_t>(Kind::Text)]);
    }

    // --- What is kept is kept by all its pixels come from ---------------------------
    {
        // One thing changed at a time in a page whose every item is kept:
        // each must be drawn as itself, never as the page before it. The
        // first again at the end, and moved down the page, draws nothing again.
        std::string const base = "<!DOCTYPE html><body style='margin:0;padding-top:20px;font:20px sans-serif'>GAP<div style='width:300px;filter:blur(1px)'>"
                                 "<p style='color:#204060;margin:8px'>under a filter</p></div>"
                                 "<p style='margin:8px'><u style='text-decoration:underline 2px #c03020'>lined text</u></p>"
                                 "<div style='transform:rotate(4deg);width:200px;height:40px;background:#88cc44;border-radius:9px'>turned</div>"
                                 "<svg width=80 height=60><path d='M5 5 L70 20 L30 55 Z' fill='#5030a0'/></svg>"
                                 "<p style='margin:8px;text-shadow:2px 2px 3px #808080'>shade</p>";
        auto const with = [&](std::string_view from, std::string_view to) {
            std::string made = base;
            std::size_t const at = made.find(from);
            CHECK(at != std::string::npos);
            if (at != std::string::npos)
                made.replace(at, from.size(), to);
            return made;
        };
        std::vector<std::string> const pages { with("GAP", ""), with("#204060", "#a04060"), with("blur(1px)", "blur(3px)"),
            with("under a filter", "under a felter"), with("underline 2px", "underline 4px"), with("#c03020", "#20c030"), with("rotate(4deg)", "rotate(7deg)"),
            with("#88cc44", "#cc8844"), with("border-radius:9px", "border-radius:19px"), with("L70 20", "L60 20"), with("#5030a0", "#a03050"),
            with("2px 2px 3px", "2px 4px 3px"), with("3px #808080", "5px #808080"), with("GAP", "") };
        auto const record = [&](std::string const& source) {
            Page const laid = lay_out(source, 400);
            return paint::record_page(400, 420, std::nullopt, laid.result);
        };
        Rect const all { 0, 0, 400, 420 };
        for (std::size_t i = 0; i < pages.size(); ++i) {
            if (!CHECK_EQ(play_both(*rasterizer, record(pages[i]), all).difference.past, 0))
                std::cerr << "  the page changed as number " << i << "\n";
        }
        // Dashes, dots and waves keep step with the page: the same word some
        // pixels along is another picture.
        for (std::string_view const style : { "dashed", "dotted", "wavy" }) {
            for (int const along : { 0, 1, 2, 5, 11 }) {
                std::string const lined = "<!DOCTYPE html><body style='margin:0;font:20px sans-serif'><p style='margin:9px 0 0 " + std::to_string(along)
                    + "px'><u style='text-decoration:underline 3px " + std::string(style) + " #c03020'>lined text</u></p>";
                CHECK_EQ(play_both(*rasterizer, record(lined), all).difference.past, 0);
            }
        }
        CHECK_EQ(play_both(*rasterizer, record(pages.back()), all).difference.past, 0);
        std::uint64_t const sent = rasterizer->counts().uploaded_bytes;
        std::uint64_t const software = rasterizer->counts().software[static_cast<std::size_t>(Kind::Effects)];
        CHECK_EQ(play_both(*rasterizer, record(with("GAP", "<div style='height:37px'></div>")), all).difference.past, 0);
        // (But the SVG's picture, which every layout makes anew.)
        CHECK_EQ(rasterizer->counts().uploaded_bytes, sent + 80u * 60u * 4u);
        CHECK_EQ(rasterizer->counts().software[static_cast<std::size_t>(Kind::Effects)], software);
    }

    // --- A box that bands cut at different rows is kept once ---------------------
    {
        // A turned and blurred box under a rounded clip, recorded for four
        // bands that each cut it elsewhere: one picture of it is drawn, and
        // each band is what the processor paints of it, cut to the band.
        std::string const tall = "<!DOCTYPE html><body style='margin:0'><div style='height:90px'></div>"
                                 "<div style='width:300px;height:300px;overflow:hidden;border-radius:12px'>"
                                 "<div style='transform:scale(1.2) rotate(3deg);height:300px;filter:blur(6px);"
                                 "background:linear-gradient(#c03020,#2040c0);font:24px sans-serif;color:#fff'>words</div></div>"
                                 "<div style='height:600px'></div>";
        Page const laid = lay_out(tall, 400);
        std::size_t const turned = static_cast<std::size_t>(Kind::Transform);
        std::uint64_t const made = rasterizer->counts().kept_made[turned];
        std::uint64_t const kept = rasterizer->counts().kept[turned];
        for (int const top : { 0, 64, 128, 256 }) {
            paint::DisplayList const band = paint::record_page(400, 128, std::nullopt, laid.result, 0, -static_cast<float>(top));
            Both const both = play_both(*rasterizer, band, Rect { 0, 0, 400, 128 });
            CHECK_EQ(both.difference.past, 0);
            Bitmap painted(400, 128, Color::rgb(255, 255, 255));
            paint::paint_page(painted, laid.result, 0, -static_cast<float>(top));
            test::GpuCompare::Difference const cut = test::GpuCompare::difference(painted, both.drawn);
            if (!CHECK_EQ(cut.past, 0))
                std::cerr << "  the band at " << top << " is not what the processor paints of it (" << cut.past << " pixels apart)\n";
        }
        CHECK_EQ(rasterizer->counts().kept[turned] - kept, 4u);
        if (!CHECK_EQ(rasterizer->counts().kept_made[turned] - made, 1u))
            std::cerr << "  the box was drawn " << rasterizer->counts().kept_made[turned] - made << " times\n";
    }

    // --- A box kept whole is drawn again when anything of it changes -------------
    {
        // The box above kept from earlier bands, then recorded again with
        // one thing about it changed — the clip around it, its words, its
        // blur, its turn — and boxes the bands cut otherwise: one turned
        // and drawn small, which is halved first, a shadow cast far down
        // across a band's edge, a box faded as a whole. Each band is what
        // the processor paints of it, never a picture kept from before.
        auto const bands_of = [&](std::string const& source, char const* what) {
            Page const laid = lay_out(source, 400);
            Bitmap page_whole(400, 600, Color::rgb(255, 255, 255));
            paint::paint_page(page_whole, laid.result);
            for (int const top : { 0, 64, 128, 192, 320 }) {
                paint::DisplayList const band = paint::record_page(400, 128, std::nullopt, laid.result, 0, -static_cast<float>(top));
                Both const both = play_both(*rasterizer, band, Rect { 0, 0, 400, 128 });
                CHECK_EQ(both.difference.past, 0);
                Bitmap painted(400, 128, Color::rgb(255, 255, 255));
                paint::paint_page(painted, laid.result, 0, -static_cast<float>(top));
                test::GpuCompare::Difference const cut = test::GpuCompare::difference(painted, both.drawn);
                if (!CHECK_EQ(cut.past, 0))
                    std::cerr << "  " << what << ", the band at " << top << ": " << cut.past << " pixels apart\n";
                // And both are the whole page there.
                Bitmap there(400, 128, Color::rgb(255, 255, 255));
                there.blit(page_whole, 0, -top);
                long const painted_off = test::GpuCompare::difference(there, painted).past;
                long const drawn_off = test::GpuCompare::difference(there, both.drawn).past;
                if (!CHECK_EQ(painted_off, 0L) || !CHECK_EQ(drawn_off, 0L))
                    std::cerr << "  " << what << ", the band at " << top << ": painted " << painted_off << ", drawn " << drawn_off
                              << " pixels apart from the whole page\n";
            }
        };
        auto const turned_in = [](std::string_view clip, std::string_view turn, std::string_view blur, std::string_view words) {
            return "<!DOCTYPE html><body style='margin:0'><div style='height:90px'></div><div style='width:300px;height:" + std::string(clip)
                + "px;overflow:hidden;border-radius:12px'><div style='transform:" + std::string(turn) + ";height:300px;filter:blur(" + std::string(blur)
                + "px);background:linear-gradient(#c03020,#2040c0);font:24px sans-serif;color:#fff'>" + std::string(words)
                + "</div></div><div style='height:600px'></div>";
        };
        bands_of(turned_in("300", "scale(1.2) rotate(3deg)", "6", "words"), "as it was");
        bands_of(turned_in("170", "scale(1.2) rotate(3deg)", "6", "words"), "a shorter clip");
        bands_of(turned_in("300", "scale(1.2) rotate(3deg)", "6", "other words"), "other words");
        bands_of(turned_in("300", "scale(1.2) rotate(3deg)", "9", "words"), "a wider blur");
        bands_of(turned_in("300", "scale(1.2) rotate(5deg)", "6", "words"), "turned further");
        bands_of(turned_in("300", "rotate(20deg) scale(.3)", "1", "words"), "turned and drawn small");
        bands_of("<!DOCTYPE html><body style='margin:0'><div style='height:100px'></div><div style='width:240px;height:60px;background:#e80;"
                 "filter:drop-shadow(30px 90px 3px #000)'>cast</div><div style='height:600px'></div>",
            "a shadow cast down");
        bands_of("<!DOCTYPE html><body style='margin:0'><div style='height:40px'></div><div style='opacity:.6;width:320px;height:380px;"
                 "background:repeating-linear-gradient(#0a4 0 7px,#fff 7px 13px)'>faded</div><div style='height:600px'></div>",
            "a faded box");
    }

    // --- Parts of it -------------------------------------------------------------
    {
        // Without the backdrop filters, which make a list one to play whole.
        std::string source = everything;
        for (std::string_view const filter : { "backdrop-filter: blur(3px) invert(1);", "backdrop-filter: invert(1);" }) {
            std::size_t const at = source.find(filter);
            CHECK(at != std::string::npos);
            source.erase(at, filter.size());
        }
        Page const plain = lay_out(source, static_cast<float>(width));
        int const plain_height = static_cast<int>(plain.result.page_height + 0.5f);
        paint::DisplayList const parts = paint::record_page(width, plain_height, std::nullopt, plain.result);
        CHECK(!parts.reads_around);
        for (Rect const part : { Rect { 0, 0, width, 256 }, Rect { 0, 256, width, 256 }, Rect { 90, 410, 170, 505 }, Rect { 0, plain_height - 300, width, 300 } }) {
            Both const both = play_both(*rasterizer, parts, part);
            CHECK_EQ(both.difference.past, 0);
        }
        // And with them: the part is cut from the whole.
        CHECK(list.reads_around);
        Both const both = play_both(*rasterizer, list, Rect { 30, 1300, 300, 400 });
        CHECK_EQ(both.difference.past, 0);
    }

    // --- Every kind in turn left to the software player ----------------------------
    {
        for (unsigned kind = 0; kind < Rasterizer::kinds; ++kind) {
            Rasterizer::Options options;
            options.in_software = 1u << kind;
            Both const both = play_both(*rasterizer, list, whole, options);
            if (!CHECK_EQ(both.difference.past, 0))
                std::cerr << "  with kind " << kind << " left to the software player\n";
        }
        Rasterizer::Options options;
        options.in_software = ~0u;
        CHECK_EQ(play_both(*rasterizer, list, whole, options).difference.past, 0);
    }

    // --- Pictures, openings, tiles and a border image ------------------------------
    {
        paint::DisplayList const hand = by_hand();
        Rasterizer::Counts const before = rasterizer->counts();
        Both const both = play_both(*rasterizer, hand, Rect { 0, 0, hand.width, hand.height });
        CHECK_EQ(both.difference.past, 0);
        CHECK(both.difference.greatest <= 2);
        Rasterizer::Counts const& after = rasterizer->counts();
        auto const drawn = [&](Kind kind) { return after.drawn[static_cast<std::size_t>(kind)] - before.drawn[static_cast<std::size_t>(kind)]; };
        CHECK_EQ(drawn(Kind::Picture), 5u);
        CHECK_EQ(drawn(Kind::Punch), 2u);
        // An opening is one: nothing of the picture is left in it.
        CHECK_EQ(both.drawn.pixel(40, 70).a, 0);
        CHECK_EQ(both.software.pixel(40, 70).a, 0);
        CHECK_EQ(play_both(*rasterizer, hand, Rect { 100, 90, 130, 120 }).difference.past, 0);
    }

    // --- A picture painted on again in place ---------------------------------------
    {
        auto const changing = pattern(64, 64, 9);
        auto const record = [&] {
            paint::DisplayList made;
            paint::Recorder target(made, 80, 80, std::nullopt);
            target.fill_rect(Rect { 0, 0, 80, 80 }, Color::rgb(255, 255, 255));
            target.picture(changing, Rect { 8, 8, 64, 64 }, false);
            return made;
        };
        CHECK_EQ(play_both(*rasterizer, record(), Rect { 0, 0, 80, 80 }).difference.past, 0);
        std::span<std::uint8_t> const pixels = changing->writable_pixels();
        for (std::size_t i = 0; i < pixels.size(); i += 4)
            pixels[i] = static_cast<std::uint8_t>(255 - pixels[i]);
        CHECK_EQ(play_both(*rasterizer, record(), Rect { 0, 0, 80, 80 }).difference.past, 0);
    }

    // --- The caches kept to a budget -----------------------------------------------
    {
        rasterizer->set_budget(1);
        for (int i = 0; i < 3; ++i)
            CHECK_EQ(play_both(*rasterizer, list, whole).difference.past, 0);
        rasterizer->set_budget(std::uint64_t { 256 } << 20);
        CHECK(!rasterizer->lost());
    }
}

}

#endif

int main()
{
    text::FontManager::instance().set_system_fonts(false);
#ifdef SASHFOLD_VULKAN
    test_gpu();
#else
    std::cout << "the display list on the GPU is drawn through Vulkan on Linux alone: not run\n";
#endif
    return sashfold::test::report("display list on the GPU");
}
