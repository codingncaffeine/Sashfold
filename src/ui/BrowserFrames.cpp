// Frames that are pages of their own (_plans/FRAME-PROCESS-DESIGN.md): a frame
// whose document is another site's than its page's is not in that page. The
// window's loader keeps the document (loading::Desk), the page keeps a
// stand-in and asks for a page to be made (asks::FrameGoes), and the window
// makes one, in the document's site's process: an engine like a tab's with no
// place in the strip. The two windows reach each other over a link, by way of
// the browser's window, which knows which page each is and takes neither's
// word for it.

#include "ui/BrowserImpl.h"

#include <iostream>

namespace sashfold::ui {

bool Browser::Impl::frames_apart()
{
    // Only where a site's pages have a process of their own, which is Linux.
    // (Elsewhere a frame's page would be one more page of the same process,
    // which gains nothing, and on Windows what such a page posts to the page
    // that holds its frame does not arrive yet.)
#if defined(__linux__)
    static bool const asked = [] {
        char const* const is = std::getenv("SASHFOLD_FRAME_PROCESSES");
        return is && *is == '1';
    }();
    return asked;
#else
    return false;
#endif
}

namespace {

// SASHFOLD_FRAME_TRACE=1: a line on stderr for each step a frame's page and
// what the reader does to it take, on either side.
void trace(std::string const& words)
{
    static bool const asked = [] {
        char const* const is = std::getenv("SASHFOLD_FRAME_TRACE");
        return is && *is == '1';
    }();
    if (asked)
        std::cerr << "frames: " + words + "\n";
}

}

// --- The window's side ---------------------------------------------------------------------------

namespace {

// The most pages one window shows in frames, and the most documents a frame
// may be inside.
constexpr std::size_t most_framed_pages = 512;
constexpr std::size_t most_inside = 16;

}

Browser::Impl::FramedPage* Browser::Impl::framed_page_of(Engine const* engine)
{
    for (FramedPage& page : framed_pages) {
        if (engine && page.tab->engine.get() == engine)
            return &page;
    }
    return nullptr;
}

Browser::Impl::FramedPage* Browser::Impl::framed_page_at(std::uint64_t holder, std::uint64_t number)
{
    for (FramedPage& page : framed_pages) {
        if (page.holder == holder && page.frame == number)
            return &page;
    }
    return nullptr;
}

Browser::Impl::Tab* Browser::Impl::tab_with(Engine const* engine)
{
    if (!engine)
        return nullptr;
    for (Tab& tab : tabs) {
        if (tab.engine.get() == engine)
            return &tab;
    }
    for (SidePage& side : side_pages) {
        if (side.tab->engine.get() == engine)
            return side.tab.get();
    }
    for (FramedPage& page : framed_pages) {
        if (page.tab->engine.get() == engine)
            return page.tab.get();
    }
    return nullptr;
}

Browser::Impl::Tab* Browser::Impl::tab_with(std::uint64_t engine_number)
{
    auto const is = [engine_number](Tab const& tab) { return tab.engine && tab.engine->number == engine_number; };
    for (Tab& tab : tabs) {
        if (is(tab))
            return &tab;
    }
    for (SidePage& side : side_pages) {
        if (is(*side.tab))
            return side.tab.get();
    }
    for (FramedPage& page : framed_pages) {
        if (is(*page.tab))
            return page.tab.get();
    }
    return nullptr;
}

void Browser::Impl::stop_framed_page(FramedPage& page)
{
    stop_engine(page.tab->engine);
    page.tab->engine.reset();
}

void Browser::Impl::end_framed_pages_in(std::uint64_t holder)
{
    // (One at a time, by where they are now: ending one ends what is in it.)
    for (;;) {
        auto const found = std::find_if(framed_pages.begin(), framed_pages.end(), [holder](FramedPage const& page) { return page.holder == holder; });
        if (found == framed_pages.end())
            return;
        FramedPage over = std::move(*found);
        framed_pages.erase(found);
        stop_framed_page(over);
    }
}

void Browser::Impl::hear_frame_goes(std::shared_ptr<Engine> const& engine, asks::FrameGoes& asked)
{
    if (!engine || !engine->site || !engine->frames_handed)
        return;
    std::shared_ptr<loading::HandedDocument> const handed = engine->frames_handed->take(asked.handed);
    Tab* const holder = tab_with(engine.get());
    auto const none = [&] {
        if (handed)
            handed->stop();
        if (holder)
            tell_page(*holder, news::FrameIs { asked.frame, false });
    };
    if (!handed || !holder || asked.frame == 0)
        return none();
    // (The frame shows one document at a time.)
    hear_frame_over(engine, asked.frame);
    if (framed_pages.size() >= most_framed_pages)
        return none();
    // The documents it is inside. This page's own are the page's to name,
    // and of its site alone; what this page is inside in turn, the window
    // knows.
    std::vector<std::string> inside;
    for (std::string& origin : asked.inside) {
        if (inside.size() >= most_inside || !engine->site->may_speak_for(origin, "a frame's place"))
            return none();
        inside.push_back(std::move(origin));
    }
    FramedPage const* const above = framed_page_of(engine.get());
    std::string within = engine->site->is();
    std::uint64_t within_tab = 0;
    if (above) {
        for (std::string const& further : above->tab->framed->inside) {
            if (inside.size() < most_inside)
                inside.push_back(further);
        }
        within = above->tab->framed->within;
        within_tab = above->within_tab;
    } else {
        within_tab = tab_id(*holder);
    }
    // The site's own say on being shown in a frame is judged here: the page
    // that asked has no part of the response.
    std::string const site = loading::site_shown(handed->from());
    if (site.empty())
        return none();

    FramedPage page;
    page.tab = std::make_unique<Tab>();
    page.tab->side = true;
    page.tab->container = holder->container;
    begin::Page::Framed framed;
    framed.inside = std::move(inside);
    framed.within = std::move(within);
    framed.name = asked.name.substr(0, 1024);
    framed.sandbox = asked.sandbox;
    framed.under_the_top = above == nullptr;
    page.tab->framed = std::move(framed);
    page.tab->history.push_back(blank_entry());
    page.holder = engine->number;
    page.frame = asked.frame;
    page.within_tab = within_tab;
    // (Its room is the frame's, where the page that holds it has said that.)
    for (said::FramePlace const& place : holder->frame_places) {
        if (place.number == asked.frame)
            page.tab->frame_room = Rect { 0, 0, std::clamp(place.drawn.width, 1, 16384), std::clamp(place.drawn.height, 1, 16384) };
    }
    Tab& tab = *page.tab;
    framed_pages.push_back(std::move(page));
    tab.engine = make_engine(tab, room_of(tab), PageKind::Web, site);
    if (!tab.engine || !tab.engine->site || !tab.engine->handed) {
        // (Sites are not kept apart after all: nothing to show it in.)
        framed_pages.pop_back();
        return none();
    }
    // Given the document that was kept, under the address that was asked for.
    static_cast<void>(tab.engine->site->is_foreign(handed->from()));
    tab.engine->handed->keep(handed);
    news::Load told;
    told.address = handed->asked().serialize();
    told.how = news::Load::How::Replace;
    told.sent = ++tab.loads_sent;
    told.handed = handed->number();
    tab.load_address = told.address;
    tell_page(tab, told);
    tell_framed_rooms(*holder);
    dirty.mark();
}

void Browser::Impl::hear_frame_over(std::shared_ptr<Engine> const& engine, std::uint64_t number)
{
    if (!engine)
        return;
    auto const found = std::find_if(framed_pages.begin(), framed_pages.end(),
        [&](FramedPage const& page) { return page.holder == engine->number && page.frame == number; });
    if (found == framed_pages.end())
        return;
    FramedPage over = std::move(*found);
    framed_pages.erase(found);
    stop_framed_page(over); // (and the pages in its own frames)
    dirty.mark();
}

void Browser::Impl::hear_frame_deed(std::shared_ptr<Engine> const& engine, asks::DoToFrame& asked)
{
    if (!engine || !engine->site)
        return;
    bindings::WindowDeed& deed = asked.is;
    using What = bindings::WindowDeed::What;
    if (deed.what != What::Message && deed.what != What::Navigate && deed.what != What::Focus)
        return; // (what a window says of itself, and closing, are for tabs)
    // (A frame of the page's own may be the one that does it.)
    if (!deed.origin.empty() && deed.origin != "null" && !engine->site->may_be_from(deed.origin)) {
        std::cerr << "a page of " << engine->site->is() << " was refused to speak as " << deed.origin << "\n";
        return;
    }
    // Whom it is done to: the page in one of this page's frames; or, from a
    // page in a frame, the page that holds the frame.
    FramedPage* const own = framed_page_of(engine.get());
    FramedPage* const inner = framed_page_at(engine->number, asked.frame);
    Tab* to = nullptr;
    news::DoneToFrame told;
    if (own && asked.frame <= 1 && !inner) {
        to = tab_with(own->holder);
        told.frame = own->frame;
        deed.to_opened = false;
    } else if (inner) {
        to = inner->tab.get();
        told.frame = 0;
        deed.to_opened = true;
    }
    if (!to || !to->engine)
        return;
    Engine& there = *to->engine;
    switch (deed.what) {
    case What::Message: {
        // A message for a certain origin is not shown to a page of another.
        if (deed.required && *deed.required != "null" && there.site) {
            std::optional<net::Url> const wanted = net::parse_url(*deed.required);
            std::string const of = wanted ? loading::site_shown(*wanted) : std::string();
            if (!wanted || (!of.empty() && !there.site->is().empty() && of != there.site->is()))
                return;
        }
        if (!move_ports(deed.ports, engine->process.lock(), there.process.lock()))
            return;
        told.is = std::move(deed);
        tell_page(*to, told);
        return;
    }
    case What::Navigate: {
        std::optional<net::Url> const url = net::parse_url(deed.address);
        if (!url || url->scheme == "javascript" || !may_name(*engine, *url))
            return;
        // The page in a frame is sent on by the page that holds it; the page
        // that holds it, when it is the tab's own, by the page in the frame.
        news::Load load;
        load.address = url->serialize();
        load.how = news::Load::How::Push;
        load.by = sender_told(SentBy { deed.origin == "null" ? std::string() : deed.origin + "/", deed.origin == "null", std::string() });
        if (std::optional<net::Url> const from = net::parse_url(deed.referrer); from && engine->site->may_be_from(from->serialize_origin()))
            load.by.referrer = deed.referrer;
        if (auto const in_strip = std::find_if(tabs.begin(), tabs.end(), [to](Tab const& tab) { return &tab == to; }); in_strip != tabs.end()) {
            queue(static_cast<std::size_t>(in_strip - tabs.begin()), *url, Mode::Push, false, std::nullopt, false,
                SentBy { load.by.address, load.by.opaque, load.by.referrer.value_or(std::string()) });
            return;
        }
        load.sent = ++to->loads_sent;
        to->load_address = load.address;
        tell_page(*to, load);
        return;
    }
    default: return;
    }
}

void Browser::Impl::hear_framed_pages()
{
    for (std::size_t at = 0; at < framed_pages.size(); ++at) {
        Engine* const engine = framed_pages[at].tab->engine.get();
        if (!engine || !engine->threaded)
            continue;
        std::optional<Said> said;
        bool lost = false;
        {
            std::lock_guard<std::mutex> const lock(engine->mutex);
            if (engine->said_new) {
                said = std::move(engine->said);
                engine->said = Said {};
                engine->said_new = false;
            }
            engine->fullscreen_now.reset();
            lost = engine->lost;
        }
        FramedPage& page = framed_pages[at];
        if (lost) {
            // Its process ended: the frame is empty, and says it loaded, as
            // one does whose document could not be had.
            if (Tab* const holder = tab_with(page.holder))
                tell_page(*holder, news::FrameIs { page.frame, false });
            FramedPage over = std::move(page);
            framed_pages.erase(framed_pages.begin() + static_cast<std::ptrdiff_t>(at));
            stop_framed_page(over);
            --at;
            continue;
        }
        if (!said)
            continue;
        bool const loading = said->loading;
        said->window_request = Browser::WindowRequest::None;
        said->bookmarks.reset();
        hear(*page.tab, std::move(*said));
        // (By their place again: what it said may have ended other pages.)
        if (at >= framed_pages.size() || framed_pages[at].tab->engine.get() != engine)
            continue;
        FramedPage& heard = framed_pages[at];
        Tab const& tab = *heard.tab;
        bool const there = tab.loads_heard >= tab.loads_sent && !loading && tab.current() && !is_about_blank(tab.current()->url);
        if (there && !heard.loaded) {
            if (Tab* const holder = tab_with(heard.holder))
                tell_page(*holder, news::FrameIs { heard.frame, true });
        }
        heard.loaded = there;
    }
}

namespace {

Rect overlap(Rect const& a, Rect const& b)
{
    int const x0 = std::max(a.x, b.x);
    int const y0 = std::max(a.y, b.y);
    return Rect { x0, y0, std::min(a.right(), b.right()) - x0, std::min(a.bottom(), b.bottom()) - y0 };
}

// Pages in frames of pages in frames: so many deep are shown.
constexpr int most_frames_deep = 8;

}

void Browser::Impl::tell_framed_rooms(Tab const& holder)
{
    if (!holder.engine)
        return;
    for (said::FramePlace const& place : holder.frame_places) {
        FramedPage* const page = framed_page_at(holder.engine->number, place.number);
        if (!page || !page->tab->engine)
            continue;
        Rect const room { 0, 0, std::clamp(place.drawn.width, 1, 16384), std::clamp(place.drawn.height, 1, 16384) };
        if (page->tab->frame_room == room)
            continue;
        page->tab->frame_room = room;
        ask(*page->tab, [](Browser&) { });
    }
}

void Browser::Impl::take_framed_pictures()
{
    Tab const* const front = active_tab();
    for (FramedPage& page : framed_pages) {
        Engine* const engine = page.tab->engine.get();
        if (!engine || !front || page.within_tab != front->id)
            continue;
        std::lock_guard<std::mutex> const lock(engine->mutex);
        if (engine->pictures == engine->pictures_taken && page.shown == engine->picture)
            continue;
        engine->pictures_taken = engine->pictures;
        engine->whole_pictures_taken = engine->whole_pictures;
        page.shown = engine->picture;
        content_dirty = true;
        content_whole = true;
    }
}

void Browser::Impl::add_framed_layers(Tab const& holder, int x, int y, Rect const& clip, int depth)
{
    if (!holder.engine || depth > most_frames_deep)
        return;
    for (said::FramePlace const& place : holder.frame_places) {
        FramedPage const* const page = framed_page_at(holder.engine->number, place.number);
        Rect const seen = overlap(Rect { x + place.rect.x, y + place.rect.y, place.rect.width, place.rect.height }, clip);
        if (seen.is_empty())
            continue;
        // (Until its page has painted: the page's own ground.)
        gpu::Layer ground;
        ground.clip = seen;
        ground.color = theme.content_background;
        plan.layers.push_back(ground);
        if (!page || !page->shown)
            continue;
        bool const open = !page->tab->frame_places.empty();
        if (open)
            add_framed_layers(*page->tab, x + place.drawn.x, y + place.drawn.y, seen, depth + 1);
        gpu::Layer layer;
        layer.picture = page->shown->get();
        layer.x = x + place.drawn.x;
        layer.y = y + place.drawn.y;
        layer.clip = seen;
        layer.blend = open;
        plan.layers.push_back(std::move(layer));
    }
}

void Browser::Impl::paint_framed(Bitmap& onto, Tab const& holder, int x, int y, Rect const& clip, int depth)
{
    if (!holder.engine || depth > most_frames_deep)
        return;
    for (said::FramePlace const& place : holder.frame_places) {
        FramedPage const* const page = framed_page_at(holder.engine->number, place.number);
        Rect const seen = overlap(Rect { x + place.rect.x, y + place.rect.y, place.rect.width, place.rect.height }, clip);
        if (seen.is_empty() || !page || !page->shown)
            continue;
        std::shared_ptr<Bitmap const> const picture = page->shown->get();
        if (!picture)
            continue;
        bool const open = !page->tab->frame_places.empty();
        if (open)
            paint_framed(onto, *page->tab, x + place.drawn.x, y + place.drawn.y, seen, depth + 1);
        onto.set_clip(seen);
        if (open)
            onto.draw(*picture, x + place.drawn.x, y + place.drawn.y);
        else
            onto.blit(*picture, x + place.drawn.x, y + place.drawn.y);
    }
    onto.set_clip(std::nullopt);
}

// What the window tells a page of the pointer and the wheel, which the page
// may pass on to a frame.
namespace {

bool of_the_pointer(news::PageNews const& news)
{
    return std::holds_alternative<news::PointerMoved>(news) || std::holds_alternative<news::PointerPressed>(news)
        || std::holds_alternative<news::PointerReleased>(news) || std::holds_alternative<news::Wheel>(news)
        || std::holds_alternative<news::ScrollPixels>(news);
}

bool typed(news::PageNews const& news)
{
    return std::holds_alternative<news::KeyPressed>(news) || std::holds_alternative<news::Typed>(news) || std::holds_alternative<news::Composed>(news)
        || std::holds_alternative<news::Paste>(news);
}

constexpr std::size_t most_pointer_told = 32;

}

void Browser::Impl::note_pointer_told(Tab& tab, news::PageNews const& news, std::vector<std::uint8_t> const& bytes)
{
    if (engine_self || tab.frame_places.empty() || !of_the_pointer(news))
        return;
    // (A press anywhere: what is typed is the tab's own page's again, until
    // that page says the press fell on a frame.)
    if (std::holds_alternative<news::PointerPressed>(news))
        tab.keys_to_frame = 0;
    tab.pointer_told.push_back(bytes);
    while (tab.pointer_told.size() > most_pointer_told)
        tab.pointer_told.pop_front();
}

Browser::Impl::Tab* Browser::Impl::keys_page(Tab& tab, news::PageNews const& news)
{
    if (engine_self || tab.keys_to_frame == 0 || !tab.engine || !typed(news))
        return nullptr;
    FramedPage* const page = framed_page_at(tab.engine->number, tab.keys_to_frame);
    if (!page || !page->tab->engine) {
        tab.keys_to_frame = 0;
        return nullptr;
    }
    return page->tab.get();
}

void Browser::Impl::hear_to_frame(std::shared_ptr<Engine> const& engine, asks::ToFrame& asked)
{
    Tab* const holder = tab_with(engine.get());
    if (!holder || !engine)
        return;
    // (A press that fell on no frame: what is typed is the page's own.)
    if (asked.frame == 0) {
        holder->keys_to_frame = 0;
        return;
    }
    FramedPage* const page = framed_page_at(engine->number, asked.frame);
    auto const place = std::find_if(holder->frame_places.begin(), holder->frame_places.end(),
        [&](said::FramePlace const& one) { return one.number == asked.frame; });
    std::optional<news::PageNews> input = news::decode(asked.input.data(), asked.input.size());
    trace("to frame " + std::to_string(asked.frame) + (page ? "" : ", which has no page") + (place == holder->frame_places.end() ? ", which has no place" : "")
        + (input ? "" : ", unread") + "; " + std::to_string(holder->pointer_told.size()) + " told");
    if (!page || !page->tab->engine || place == holder->frame_places.end() || !input || !of_the_pointer(*input))
        return;
    // Only what the window itself told the page, and once. (That the pointer
    // has left the frame, the page alone knows.)
    auto* const moved = std::get_if<news::PointerMoved>(&*input);
    bool const left = moved && moved->x == -1 && moved->y == -1 && !moved->held;
    if (!left) {
        auto const told = std::find(holder->pointer_told.rbegin(), holder->pointer_told.rend(), asked.input);
        if (told == holder->pointer_told.rend())
            return;
        holder->pointer_told.erase(std::next(told).base());
    }
    // Where it fell, in the frame: inside what is seen of it, but for a
    // button let go or a drag that left it.
    bool a_move = false;
    bool inside = true;
    auto const into = [&](std::int32_t& x, std::int32_t& y) {
        inside = place->rect.contains(x, y);
        x -= place->drawn.x;
        y -= place->drawn.y;
    };
    if (moved && !left) {
        into(moved->x, moved->y);
        a_move = true;
        inside = inside || moved->held;
    } else if (auto* const press = std::get_if<news::PointerPressed>(&*input)) {
        into(press->x, press->y);
        press->can_paste.reset();
        if (inside && asked.takes_keys)
            holder->keys_to_frame = asked.frame;
    } else if (auto* const wheel = std::get_if<news::Wheel>(&*input)) {
        into(wheel->x, wheel->y);
        wheel->step.reset();
    } else if (auto* const pixels = std::get_if<news::ScrollPixels>(&*input)) {
        into(pixels->x, pixels->y);
    }
    trace(inside ? "passed on" : "outside its place");
    if (inside)
        tell_page(*page->tab, *input, a_move);
}

// --- The page's side -----------------------------------------------------------------------------

std::uint64_t Browser::Impl::away_frame_under(int x, int y)
{
    Tab* const tab = active_tab();
    if (!tab || tab->away_frames.empty())
        return 0;
    std::optional<PageHit> const hit = page_hit(x, y);
    trace("under " + std::to_string(x) + "," + std::to_string(y) + ": " + (!hit ? "nothing" : hit->view ? "a frame of the page's own" : hit->element->local_name()));
    if (!hit || hit->view)
        return 0;
    for (auto const& [number, away] : tab->away_frames) {
        if (away.container == hit->element)
            return number;
    }
    return 0;
}

void Browser::Impl::to_frame(std::uint64_t number, news::PageNews const& news, bool takes_keys)
{
    if (!engine_self || tabs.empty() || (tabs.front().away_frames.empty() && number == 0))
        return;
    ask_shell(asks::ToFrame { number, number == 0 ? std::vector<std::uint8_t>() : news::encode(news), takes_keys });
}

bool Browser::Impl::to_frame_under(news::PageNews const& news, int x, int y)
{
    std::uint64_t const number = away_frame_under(x, y);
    if (number != 0)
        to_frame(number, news);
    return number != 0;
}

void Browser::Impl::gather_away_marks(Tab& tab)
{
    std::unordered_map<Bitmap const*, std::uint64_t> marks;
    for (auto const& [element, drawn] : tab.frames) {
        if (!drawn.away || !drawn.bitmap)
            continue;
        for (auto const& [number, away] : tab.away_frames) {
            if (away.container == element)
                marks.emplace(drawn.bitmap.get(), number);
        }
    }
    if (marks == tab.away_marks)
        return;
    tab.away_marks = std::move(marks);
    gather_shown_apart(tab);
    dirty.mark();
}

void Browser::Impl::gather_shown_apart(Tab& tab)
{
    tab.shown_apart.clear();
    for (auto const& [bitmap, source] : tab.video_pipelines)
        tab.shown_apart.push_back(bitmap);
    for (auto const& [mark, number] : tab.away_marks)
        tab.shown_apart.push_back(mark);
}

void Browser::Impl::frame_went(Tab& tab, dom::Element const& container, std::uint64_t handed, std::vector<bindings::FrameAncestor> const& ancestors,
    std::shared_ptr<bindings::OpenerLink> link)
{
    std::uint64_t const number = ++away_frames_made;
    tab.away_frames[number] = Tab::AwayFrame { &container, link };
    std::weak_ptr<bool> const here(here_still);
    bindings::opener_link_says(*link, false, [this, number, here](bindings::WindowDeed deed) {
        if (!here.expired())
            ask_shell(asks::DoToFrame { number, std::move(deed) });
    });
    bindings::opener_link_closes(*link, [this, number, here](bool) {
        if (here.expired())
            return;
        for (Tab& one : tabs)
            one.away_frames.erase(number);
        ask_shell(asks::FrameOver { number });
    });
    asks::FrameGoes goes;
    goes.frame = number;
    goes.handed = handed;
    if (dom::Attr const* const name = container.find_attribute("name"))
        goes.name = name->value;
    for (auto above = ancestors.rbegin(); above != ancestors.rend(); ++above)
        goes.inside.push_back(above->opaque ? std::string("null") : above->origin.serialize_origin());
    ask_shell(std::move(goes));
}

void Browser::Impl::done_to_frame(news::DoneToFrame told)
{
    if (tabs.empty())
        return;
    Tab& tab = tabs.front();
    std::shared_ptr<bindings::OpenerLink> link;
    if (told.is.to_opened) {
        // (Done to this page's own window, which is in a frame.)
        link = told.frame == 1 && tab.embedder_top_link ? tab.embedder_top_link : tab.embedder_link;
    } else if (auto const found = tab.away_frames.find(told.frame); found != tab.away_frames.end()) {
        link = found->second.link;
    }
    if (link)
        bindings::opener_link_takes(link, std::move(told.is));
}

void Browser::Impl::frame_is(news::FrameIs const& told)
{
    if (tabs.empty())
        return;
    Tab& tab = tabs.front();
    auto const found = tab.away_frames.find(told.frame);
    if (found == tab.away_frames.end() || !tab.realm)
        return;
    // (Loaded, or never to be: its load is owed no longer either way.)
    tab.realm->away_frame_loaded(const_cast<dom::Element&>(*found->second.container));
}

void Browser::Impl::link_up_embedder(Tab& tab)
{
    if (!tab.framed || tab.embedder_link)
        return;
    tab.embedder_link = bindings::make_frame_link();
    bindings::opener_link_side_is(*tab.embedder_link, false, true);
    bindings::opener_link_says(*tab.embedder_link, true, [this, here = std::weak_ptr<bool>(here_still)](bindings::WindowDeed deed) {
        if (!here.expired())
            ask_shell(asks::DoToFrame { 0, std::move(deed) });
    });
}

}
