#include "Test.h"

#include "core/Bitmap.h"
#include "css/StyleResolver.h"
#include "dom/Dom.h"
#include "html/TreeBuilder.h"
#include "layout/Layout.h"
#include "paint/DisplayList.h"
#include "paint/Painter.h"
#include "text/FontManager.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <vector>

// The display list: what a page's painting is recorded as. A list played is
// the page painted; it holds nothing of the layout it came from, and is the
// same picture on any thread, any number of times; a part of it played is
// that part of the whole; and every item's bounds hold all it draws.

using namespace sashfold;

namespace {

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

// A page with one of everything the painter draws without a fetch.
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
<div class="card" style="opacity: .6; background: #c40"><div style="background: #04c; width: 120px; height: 40px; margin-left: 100px">opacity</div></div>
<div class="card" style="transform: rotate(8deg) scale(.9); background: #7b3; border: 2px solid #000">turned</div>
<div class="card" style="transform: scale(1.4, .7); transform-origin: 0 0; background: #b37">stretched</div>
<div class="card" style="filter: blur(2px) drop-shadow(5px 5px 2px #000) hue-rotate(40deg); background: #e80; width: 200px">filtered</div>
<div class="card" style="clip-path: polygon(0 0, 100% 20%, 80% 100%, 10% 80%); background: #08a">cut</div>
<div class="card" style="mask-image: linear-gradient(90deg, #000, transparent); background: #a08">masked</div>
<div class="card" style="background: #777"><div style="mix-blend-mode: multiply; background: #fc3; width: 150px; height: 40px">blended</div></div>
<div class="card" style="background: linear-gradient(#f00, #00f); -webkit-background-clip: text; background-clip: text; color: transparent; font-size: 40px">INK</div>
<div class="card" style="overflow: hidden; border-radius: 30px; background: #ddd"><div style="background: #306; width: 400px; height: 100px; margin: -10px">clipped along a curve</div></div>
<div class="card" style="outline: 3px dashed #f0f; outline-offset: 2px; writing-mode: vertical-rl; height: 110px">vertical <u>text</u></div>
<div class="card" style="outline: 4px solid #0aa; border-radius: 9px">ringed</div>
<div class="card" style="backdrop-filter: blur(3px) invert(1); position: relative; top: -40px; left: 60px; border-radius: 8px">behind</div>
<div class="card"><input type="checkbox" checked> <input type="radio"> <input value="field"> <select><option>one</option></select> <button>press</button></div>
<div class="card" style="columns: 3; column-rule: 2px dotted #050">a b c d e f g h i j k l m n o p q r s t u v w x y z a b c d e f g h</div>
</body></html>)HTML";

// What turns the page above into one that reads around itself.
constexpr std::string_view backdrop = "backdrop-filter: blur(3px) invert(1);";

Bitmap painted(Page const& page, int width, int height)
{
    Bitmap canvas(width, height, page.result.canvas_background);
    paint::paint_page(canvas, page.result, 0, 0, nullptr);
    return canvas;
}

bool has(paint::DisplayList const& list, paint::DisplayList::Kind kind)
{
    return std::any_of(list.items.begin(), list.items.end(), [kind](paint::DisplayList::Item const& item) { return item.kind == kind; });
}

// How many pixels of two pictures of one size differ inside `within`, and
// how many outside it.
struct Differences {
    int inside = 0;
    int outside = 0;
};
Differences compare(Bitmap const& a, Bitmap const& b, Rect within)
{
    Differences count;
    for (int y = 0; y < a.height(); ++y) {
        for (int x = 0; x < a.width(); ++x) {
            if (a.pixel(x, y) == b.pixel(x, y))
                continue;
            if (within.contains(x, y))
                ++count.inside;
            else
                ++count.outside;
        }
    }
    return count;
}

} // namespace

int main()
{
    text::FontManager::instance().set_system_fonts(false);
    int const width = 420;

    // --- A list played is the page painted ---------------------------------------
    {
        Page const page = lay_out(everything, static_cast<float>(width));
        int const height = static_cast<int>(page.result.page_height + 0.5f);
        CHECK(height > 1500);
        Bitmap const direct = painted(page, width, height);
        paint::DisplayList const list = paint::record_page(width, height, std::nullopt, page.result);
        CHECK_EQ(list.width, width);
        CHECK_EQ(list.height, height);
        Bitmap played(width, height, page.result.canvas_background);
        paint::play(list, played);
        CHECK(played.pixels() == direct.pixels());
        // The page is made of what it was written with.
        using Kind = paint::DisplayList::Kind;
        for (Kind const kind : { Kind::FillRect, Kind::FillRounded, Kind::FillRoundRect, Kind::Ring, Kind::BorderRing, Kind::Tiles,
                 Kind::OuterShadow, Kind::InsetShadow, Kind::Text, Kind::TextShadow, Kind::BackdropFilter, Kind::CutToInk, Kind::Opacity,
                 Kind::Effects, Kind::Transform, Kind::Apart, Kind::Ink, Kind::ApartLayer, Kind::MaskLayer, Kind::End }) {
            if (!CHECK(has(list, kind)))
                std::cerr << "  no item of kind " << static_cast<int>(kind) << "\n";
        }
        // Every group is closed, and says where.
        for (std::size_t at = 0; at < list.items.size(); ++at) {
            paint::DisplayList::Item const& item = list.items[at];
            if (!paint::DisplayList::is_group(item.kind))
                continue;
            paint::DisplayList::Group const& group = list.groups[item.data];
            CHECK(group.end > at && group.end < list.items.size());
            CHECK(list.items[group.end].kind == Kind::End);
            CHECK_EQ(list.items[group.end].data, item.data);
            CHECK(group.content_end > at && group.content_end <= group.end);
        }
        // Played again, and over a picture that was already painted on.
        paint::play(list, played);
        CHECK(played.pixels() == direct.pixels());
    }

    // --- A page that blends on a canvas it gave no color -------------------------
    {
        Page const page = lay_out(R"HTML(<!doctype html><body style="margin: 0">
<div style="background: #f00; width: 100px; height: 50px"><div style="mix-blend-mode: difference; background: #0f0; width: 60px; height: 30px"></div></div>)HTML",
            200);
        paint::DisplayList const list = paint::record_page(200, 80, std::nullopt, page.result);
        CHECK(has(list, paint::DisplayList::Kind::Isolated));
        Bitmap played(200, 80, page.result.canvas_background);
        paint::play(list, played);
        CHECK(played.pixels() == painted(page, 200, 80).pixels());
        CHECK(played.pixel(10, 10) == Color::rgb(255, 255, 0));
    }

    // --- The list outlives the layout, and plays on another thread --------------
    {
        int height = 0;
        std::optional<Bitmap> direct;
        paint::DisplayList list;
        Color canvas;
        {
            Page const page = lay_out(everything, static_cast<float>(width));
            height = static_cast<int>(page.result.page_height + 0.5f);
            direct.emplace(painted(page, width, height));
            canvas = page.result.canvas_background;
            list = paint::record_page(width, height, std::nullopt, page.result);
        }
        // The document, its styles and its boxes are gone.
        Bitmap played(width, height, canvas);
        std::thread other([&] { paint::play(list, played); });
        other.join();
        CHECK(played.pixels() == direct->pixels());
    }

    // --- A band: recorded as it is painted --------------------------------------
    {
        Page const page = lay_out(everything, static_cast<float>(width));
        for (int const top : { 0, 150, 333, 900 }) {
            Bitmap direct(width, 256, page.result.canvas_background);
            paint::paint_page(direct, page.result, 0, -static_cast<float>(top));
            paint::DisplayList const list = paint::record_page(width, 256, std::nullopt, page.result, 0, -static_cast<float>(top));
            Bitmap played(width, 256, page.result.canvas_background);
            paint::play(list, played);
            CHECK(played.pixels() == direct.pixels());
        }
    }

    // --- A band shows what the whole page shows where it cuts a filter ----------
    {
        // A box blurred and casting a shadow down and across, cut by bands
        // through the box and through its shadow below it: each band's rows
        // are the page's.
        std::string const shadowed = "<!doctype html><body style='margin:0;background:#fff'><div style='height:60px'></div>"
                                     "<div style='width:200px;height:70px;background:#e80;color:#124;filter:blur(2px) drop-shadow(5px 9px 2px #000)'>"
                                     "words</div><div style='height:300px'></div>";
        Page const page = lay_out(shadowed, 300.0f);
        int const height = static_cast<int>(page.result.page_height + 0.5f);
        Bitmap const full = painted(page, 300, height);
        for (int const top : { 100, 125, 131, 140 }) {
            Bitmap band(300, 64, page.result.canvas_background);
            paint::paint_page(band, page.result, 0, -static_cast<float>(top));
            int apart = 0;
            for (int y = 0; y < 64 && top + y < height; ++y) {
                for (int x = 0; x < 300; ++x)
                    apart += band.pixel(x, y) == full.pixel(x, top + y) ? 0 : 1;
            }
            if (!CHECK_EQ(apart, 0))
                std::cerr << "  the band at " << top << " is not the page there\n";
        }
    }

    // --- A band shows a shadow cast farther than it is blurred -----------------
    {
        // A box whose shadow falls well below and beside it, further than
        // the shadow's blur reaches, and a backdrop filtered the same way
        // over stripes: a band whose edge cuts the shadow blurs it from the
        // rows on both sides of that edge, as the whole page does.
        std::string const cast = "<!doctype html><body style='margin:0;background:#fff'><div style='height:100px'></div>"
                                 "<div style='width:240px;height:60px;background:#e80;filter:drop-shadow(30px 90px 3px #000)'>cast</div>"
                                 "<div style='height:300px'></div>";
        std::string const behind = "<!doctype html><body style='margin:0;background:repeating-linear-gradient(#08c 0 6px,#fff 6px 11px)'>"
                                   "<div style='height:100px'></div><div style='width:240px;height:60px;"
                                   "backdrop-filter:drop-shadow(30px 90px 3px #000)'></div><div style='height:300px'></div>";
        for (std::string const* source : { &cast, &behind }) {
            Page const page = lay_out(*source, 300.0f);
            int const height = static_cast<int>(page.result.page_height + 0.5f);
            Bitmap const full = painted(page, 300, height);
            for (int top = 40; top < 260; top += 6) {
                Bitmap band(300, 64, page.result.canvas_background);
                paint::paint_page(band, page.result, 0, -static_cast<float>(top));
                int apart = 0;
                for (int y = 0; y < 64 && top + y < height; ++y) {
                    for (int x = 0; x < 300; ++x)
                        apart += band.pixel(x, y) == full.pixel(x, top + y) ? 0 : 1;
                }
                if (!CHECK_EQ(apart, 0))
                    std::cerr << "  " << (source == &cast ? "the shadow" : "the backdrop") << ": the band at " << top << " is not the page there\n";
            }
        }
    }

    // --- What is painted apart from the page is told by where it is in the view --
    {
        // A fixed bar with words, and a box that sticks below it with words
        // of its own: scrolled from one place to another, the bar stands
        // where it stood in the view, and its number is the same; laid out
        // again, both are; moved or changed in the view, they are not. (A
        // box stuck again at each scroll is moved there by as much as the
        // page scrolled, which leaves its last bits elsewhere each time:
        // its number may change while its picture does not.)
        auto const signed_at = [&](std::string const& source, std::vector<float> const& scrolls) {
            Page page = lay_out(source, 400.0f);
            layout::ScrollOffset applied;
            std::vector<std::uint64_t> said;
            for (float const scroll : scrolls) {
                layout::apply_page_scroll(page.result, 400, 300, layout::ScrollOffset { 0, scroll }, applied, nullptr);
                std::unordered_set<layout::Fragment const*> sticky;
                for (layout::Fragment const* box : paint::sticky_apart_boxes(page.result))
                    sticky.insert(box);
                said.push_back(paint::band_signatures(page.result, 128, 0, 1, {}, sticky, true, scroll).apart);
            }
            return said;
        };
        std::string const page = "<!doctype html><body style='margin:0;font:16px sans-serif'>"
                                 "<div style='position:fixed;top:0;left:0;width:400px;height:40px;background:#eee'>Fixed words</div>"
                                 "<div style='height:30000px'><div style='height:900.3px'></div>"
                                 "<div style='position:sticky;top:50.7px;height:30px;background:#cde'>Stuck words</div></div>";
        std::string const bar_alone = "<!doctype html><body style='margin:0;font:16px sans-serif'>"
                                      "<div style='position:fixed;top:0;left:0;width:400px;height:40px;background:#eee'>Fixed words</div>"
                                      "<div style='height:30000px'></div>";
        std::vector<float> const scrolls { 1260, 5400, 17003, 1260, 29000 };
        std::vector<std::uint64_t> const bar_said = signed_at(bar_alone, scrolls);
        for (std::size_t i = 1; i < bar_said.size(); ++i) {
            if (!CHECK(bar_said[i] == bar_said[0]))
                std::cerr << "  scrolled to " << scrolls[i] << ", the fixed bar is told otherwise than at " << scrolls[0] << "\n";
        }
        std::vector<std::uint64_t> const said = signed_at(page, { 1260 });
        // Laid out again, as a page is laid out again whenever anything in
        // it changes: the words are shaped anew, and paint as they did.
        {
            Page again = lay_out(page, 400.0f);
            std::vector<std::uint64_t> twice;
            for (int round = 0; round < 2; ++round) {
                if (round == 1)
                    again.result = layout::layout_document(*again.document, again.styles, 400.0f);
                layout::ScrollOffset applied;
                layout::apply_page_scroll(again.result, 400, 300, layout::ScrollOffset { 0, 1260 }, applied, nullptr);
                std::unordered_set<layout::Fragment const*> sticky;
                for (layout::Fragment const* box : paint::sticky_apart_boxes(again.result))
                    sticky.insert(box);
                twice.push_back(paint::band_signatures(again.result, 128, 0, 1, {}, sticky, true, 1260).apart);
            }
            CHECK(twice[0] == twice[1]);
        }
        // Not yet stuck: the box is somewhere else in the view.
        CHECK(signed_at(page, { 300 }).front() != said[0]);
        // The bar's words changed.
        std::string changed = page;
        changed.replace(changed.find("Fixed words"), 11, "Fixed wards");
        CHECK(signed_at(changed, { 1260 }).front() != said[0]);
    }

    // --- What is painted apart and moves by a sliver is told apart ---------------
    {
        // A fixed bar or a box that sticks, laid out again at a width that
        // moves it, or makes it wider, by a fiftieth of a pixel across the
        // middle of a pixel: its element and its style are the ones it had,
        // and where its picture comes out otherwise, its number does too.
        struct Moved {
            char const* what;
            std::string source;
            float before;
            float after;
        };
        std::string const tall = "<div style='height:3000px'></div>";
        std::vector<Moved> const moves {
            { "a fixed bar placed after a box", "<!doctype html><body style='margin:0'><div style='padding-top:2.5%'></div>"
                  "<div style='position:fixed;left:0;width:200px;height:20px;background:#123'></div>" + tall,
                419.6f, 420.4f },
            { "a fixed bar as wide as a part of the view", "<!doctype html><body style='margin:0'>"
                  "<div style='position:fixed;top:0;left:0;width:20%;height:20px;background:#123'></div>" + tall,
                422.45f, 422.55f },
            { "a box that sticks, not stuck yet", "<!doctype html><body style='margin:0'><div style='padding-top:2.5%'></div>"
                  "<div style='position:sticky;top:0;width:200px;height:20px;background:#123'></div>" + tall,
                419.6f, 420.4f },
        };
        for (Moved const& move : moves) {
            Page page = lay_out(move.source, move.before);
            std::uint64_t said[2] = { 0, 0 };
            std::optional<Bitmap> shown[2];
            for (int round = 0; round < 2; ++round) {
                if (round == 1)
                    page.result = layout::layout_document(*page.document, page.styles, move.after);
                std::unordered_set<layout::Fragment const*> sticky;
                for (layout::Fragment const* box : paint::sticky_apart_boxes(page.result))
                    sticky.insert(box);
                said[round] = paint::band_signatures(page.result, 128, 0, 1, {}, sticky, true, 0).apart;
                shown[round].emplace(300, 60, Color::rgba(0, 0, 0, 0));
                paint::paint_page(*shown[round], page.result, 0, 0, nullptr, nullptr, nullptr, nullptr, paint::FixedBoxes::Only);
            }
            bool const repainted = shown[0]->pixels() != shown[1]->pixels();
            // (The move is one the picture shows, or this proves nothing.)
            if (!CHECK(repainted))
                std::cerr << "  " << move.what << ": the picture is the same\n";
            if (repainted && !CHECK(said[0] != said[1]))
                std::cerr << "  " << move.what << ": painted otherwise, but told as it was\n";
        }
    }

    // --- A part of a list played is that part of the whole ----------------------
    {
        // Once with nothing that reads around itself, where what does not
        // touch the part is passed over, and once with a backdrop filter.
        std::string const source = everything;
        std::size_t const at = source.find(backdrop);
        CHECK(at != std::string::npos);
        std::string const plain = std::string(source).erase(at, backdrop.size());
        for (bool const reads : { false, true }) {
            Page const page = lay_out(reads ? source : plain, static_cast<float>(width));
            int const height = static_cast<int>(page.result.page_height + 0.5f);
            paint::DisplayList const list = paint::record_page(width, height, std::nullopt, page.result);
            CHECK_EQ(list.reads_around, reads);
            Bitmap whole(width, height, page.result.canvas_background);
            paint::play(list, whole);
            Color const marker = Color::rgb(1, 2, 3);
            int wrong_inside = 0;
            int wrong_outside = 0;
            // Bands down the page, and a rectangle in the middle of it.
            std::vector<Rect> parts;
            for (int top = 0; top < height; top += 37)
                parts.push_back(Rect { 0, top, width, std::min(37, height - top) });
            parts.push_back(Rect { 90, 410, 170, 505 });
            for (Rect const& part : parts) {
                Bitmap picture(width, height, marker);
                paint::play(list, picture, part);
                for (int y = 0; y < height; ++y) {
                    for (int x = 0; x < width; ++x) {
                        if (part.contains(x, y))
                            wrong_inside += picture.pixel(x, y) == whole.pixel(x, y) ? 0 : 1;
                        else
                            wrong_outside += picture.pixel(x, y) == marker ? 0 : 1;
                    }
                }
            }
            CHECK_EQ(wrong_inside, 0);
            CHECK_EQ(wrong_outside, 0);
        }
    }

    // --- An item played alone, into a picture of its own ------------------------
    {
        // What a player that draws most items itself asks of this one for
        // the rest: each item of the page's own plane, a group with all it
        // holds, drawn into a picture just large enough for what shows of
        // it. The picture holds, byte for byte, what the item draws in its
        // place on a picture of nothing.
        Page const page = lay_out(everything, static_cast<float>(width));
        int const height = static_cast<int>(page.result.page_height + 0.5f);
        paint::DisplayList const list = paint::record_page(width, height, std::nullopt, page.result);
        Color const nothing = Color::rgba(0, 0, 0, 0);
        int items = 0;
        int unlike = 0;
        for (std::size_t at = 0; at < list.items.size();) {
            paint::DisplayList::Item const& item = list.items[at];
            std::size_t const next = paint::DisplayList::is_group(item.kind) ? list.groups[item.data].end + 1 : at + 1;
            int const left = std::max(item.bounds.x, 0);
            int const top = std::max(item.bounds.y, 0);
            int const right = std::min(item.bounds.right(), width);
            int const bottom = std::min(item.bounds.bottom(), height);
            // An item that reads what is under it is not one to draw alone.
            bool const reads = item.kind == paint::DisplayList::Kind::BackdropFilter || item.kind == paint::DisplayList::Kind::Opacity;
            if (right > left && bottom > top && !reads) {
                Bitmap in_place(width, height, nothing);
                paint::play_item(list, at, in_place, 0, 0);
                Bitmap alone(right - left, bottom - top, nothing);
                paint::play_item(list, at, alone, left, top);
                bool same = true;
                bool cut = false;
                for (int y = 0; y < height; ++y) {
                    for (int x = 0; x < width; ++x) {
                        bool const inside = x >= left && x < right && y >= top && y < bottom;
                        if (inside)
                            same = same && alone.pixel(x - left, y - top) == in_place.pixel(x, y);
                        else
                            cut = cut || !(in_place.pixel(x, y) == nothing);
                    }
                }
                ++items;
                if (!same || cut) {
                    ++unlike;
                    std::cerr << "  item " << at << " of kind " << static_cast<int>(item.kind) << (cut ? " draws past its bounds" : " is not the same drawn alone")
                              << "\n";
                }
            }
            at = next;
        }
        CHECK(items > 100);
        CHECK_EQ(unlike, 0);
    }

    // --- The clip a picture is painted through ----------------------------------
    {
        Page const page = lay_out(everything, static_cast<float>(width));
        Rect const clip { 40, 60, 200, 300 };
        Bitmap direct(width, 500, Color::rgb(9, 9, 9));
        direct.set_clip(clip);
        paint::paint_page(direct, page.result);
        CHECK(direct.clip() == std::optional<Rect>(clip));
        Bitmap whole(width, 500, Color::rgb(9, 9, 9));
        paint::paint_page(whole, page.result);
        Differences const differences = compare(direct, whole, clip);
        CHECK_EQ(differences.inside, 0);
        CHECK(differences.outside > 0);
        CHECK(direct.pixel(0, 0) == Color::rgb(9, 9, 9));
    }

    return sashfold::test::report("display list");
}
