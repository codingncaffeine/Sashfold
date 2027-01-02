#include "ui/BrowserImpl.h"

namespace sashfold::ui {

dom::Element const* Browser::Impl::target_at(layout::Fragment const& root, float px, float py, css::StyleMap const& styles)
{
    // A point on an inline <svg> lands on the shape under it.
    std::optional<paint::PointHit> const hit = paint::hit_test(root, px, py, [&styles](dom::Element const& element) -> css::ComputedStyle const* {
        auto const it = styles.find(&element);
        return it == styles.end() ? nullptr : &it->second;
    });
    return hit ? hit->element : nullptr;
}

namespace {

// How much of an element its own style lets be seen, from 0 to 1.
float seen_through_style(css::ComputedStyle const& style)
{
    float seen = style.opacity;
    if (style.masked() || style.mix_blend != css::BlendMode::Normal)
        return 0;
    if (style.filter) {
        using Kind = css::FilterFunction::Kind;
        for (css::FilterFunction const& function : *style.filter) {
            if (function.kind == Kind::Opacity)
                seen *= function.amount;
            else if (function.kind == Kind::Reference || (function.kind == Kind::Blur && function.amount > 3)
                || (function.kind == Kind::Contrast && function.amount < 0.3f)
                || (function.kind == Kind::Brightness && (function.amount < 0.3f || function.amount > 3)))
                return 0;
        }
    }
    return seen;
}

// The product of what `each` says of the elements around this one.
float through_ancestors(dom::Element const& element, css::StyleMap const& styles, float (*each)(css::ComputedStyle const&))
{
    float seen = 1;
    for (dom::Node const* node = dom::flat_parent(element); node; node = dom::flat_parent(*node)) {
        if (!node->is_element())
            continue;
        if (auto const it = styles.find(static_cast<dom::Element const*>(node)); it != styles.end())
            seen *= each(it->second);
    }
    return seen;
}

bool within(dom::Node const* node, dom::Element const& outer)
{
    for (; node; node = dom::flat_parent(*node)) {
        if (node == &outer)
            return true;
    }
    return false;
}

// The outermost of the elements around this one, itself included, that an
// extension's script put in the page.
dom::Element const* extension_part_around(dom::Element const* element)
{
    dom::Element const* part = nullptr;
    for (dom::Node const* node = element; node; node = dom::flat_parent(*node)) {
        if (node->is_element() && static_cast<dom::Element const*>(node)->of_extension)
            part = static_cast<dom::Element const*>(node);
    }
    return part;
}

// Whether the reader sees `part` at a point of the document it is in. What
// is inside it is its own business: a control may well be drawn by one
// element and pressed on a see-through one over it.
bool seen_at(dom::Element const& part, layout::Fragment const& root, float px, float py, css::StyleMap const& styles)
{
    constexpr float enough = 0.5f;
    auto const style = styles.find(&part);
    if (style == styles.end() || seen_through_style(style->second) * through_ancestors(part, styles, seen_through_style) < enough)
        return false;
    float let_through = 1; // by what lies over it
    bool covered = false;
    (void)paint::hit_test_by(root, px, py, [&](dom::Element const& element, css::ComputedStyle const& own, paint::PointHit::Part kind) {
        if (within(&element, part))
            return own.pointer_events && !own.inert;
        if (extension_part_around(&element))
            return false;
        float ink = 1;
        if (kind == paint::PointHit::Part::Box) {
            bool const pictured = own.background_images && !own.background_images->empty() && !own.background_clips_text();
            bool const filled = pictured || own.backdrop_filter
                || (own.box_shadow && std::any_of(own.box_shadow->begin(), own.box_shadow->end(), [](auto const& shadow) { return shadow.inset; }));
            ink = filled ? 1 : static_cast<float>(own.background_color.a) / 255;
        } else if (kind == paint::PointHit::Part::Words) {
            ink = static_cast<float>(own.color.a) / 255;
        }
        // (By its opacity alone: any other effect may leave it as solid as it was.)
        auto const opacity = [](css::ComputedStyle const& around) { return around.opacity; };
        let_through *= 1 - ink * own.opacity * through_ancestors(element, styles, opacity);
        covered = let_through < enough;
        return covered;
    });
    return !covered;
}

}

bool Browser::Impl::on_unseen_extension_part(Tab const& tab, float px, float py, std::vector<FrameStep> const& chain)
{
    // From the page inwards: once in an extension's part, every frame around
    // it has been looked at too.
    std::vector<dom::Element const*> parts; // by the document: what is looked at there
    bool any = false;
    HistoryEntry const* const entry = tab.current();
    bool in_extension = entry && ext::is_extension_scheme(entry->final_url.scheme);
    for (std::size_t i = 0; i <= chain.size(); ++i) {
        layout::Fragment const& root = i == 0 ? tab.layout.root : chain[i - 1].view->layout.root;
        css::StyleMap const& styles = i == 0 ? tab.styles : chain[i - 1].view->styles;
        float const x = i == 0 ? px : chain[i - 1].x;
        float const y = i == 0 ? py : chain[i - 1].y;
        dom::Element const* const container = i < chain.size() ? chain[i].container : nullptr;
        dom::Element const* part = extension_part_around(container ? container : target_at(root, x, y, styles));
        bool const inner_is_extension = container && chain[i].view->realm
            && ext::is_extension_scheme(chain[i].view->realm->base_url().scheme);
        if (!in_extension && (part || inner_is_extension))
            any = true;
        parts.push_back(part ? part : container);
        in_extension = in_extension || inner_is_extension;
    }
    if (!any)
        return false;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (!parts[i])
            continue;
        layout::Fragment const& root = i == 0 ? tab.layout.root : chain[i - 1].view->layout.root;
        css::StyleMap const& styles = i == 0 ? tab.styles : chain[i - 1].view->styles;
        if (!seen_at(*parts[i], root, i == 0 ? px : chain[i - 1].x, i == 0 ? py : chain[i - 1].y, styles))
            return true;
    }
    return false;
}

std::optional<std::pair<float, float>> Browser::Impl::page_point(int x, int y) const
{
    ChromeLayout const c = layout_chrome();
    Tab const* const tab = active_tab();
    if (!tab || !tab->document || !c.content.contains(x, y))
        return std::nullopt;
    return std::pair<float, float> { static_cast<float>(x - c.content.x),
        static_cast<float>(y - c.content.y + tab->scroll_y) };
}

std::optional<Browser::Impl::PageHit> Browser::Impl::page_hit(int x, int y)
{
    Tab* const tab = active_tab();
    if (!tab || !tab->document)
        return std::nullopt;
    std::optional<std::pair<float, float>> const point = page_point(x, y);
    if (!point)
        return std::nullopt;
    std::vector<FrameStep> const chain = frames_at(*tab, point->first, point->second);
    FrameView* const view = chain.empty() ? nullptr : chain.back().view;
    bindings::Realm* const realm = view ? view->realm : tab->realm.get();
    if (!realm)
        return std::nullopt;
    layout::Fragment const& root = view ? view->layout.root : tab->layout.root;
    float const px = view ? chain.back().x : point->first;
    float const py = view ? chain.back().y : point->second;
    dom::Element const* const target = target_at(root, px, py, view ? view->styles : tab->styles);
    if (!target)
        return std::nullopt;
    ChromeLayout const chrome = layout_chrome();
    PageHit hit;
    hit.tab = tab;
    hit.view = view;
    hit.realm = realm;
    hit.element = const_cast<dom::Element*>(target);
    hit.init.client_x = static_cast<int>(std::lround(to_css_px(*tab, view ? px : static_cast<float>(x - chrome.content.x))));
    hit.init.client_y = static_cast<int>(std::lround(to_css_px(*tab, view ? py - static_cast<float>(view->scroll_y) : static_cast<float>(y - chrome.content.y))));
    return hit;
}

void Browser::Impl::tell_page_pointer(int x, int y)
{
    if (pages_in_engines || devtools.picking)
        return;
    Tab* const tab = active_tab();
    if (!tab || !tab->document)
        return;
    bool const moved = x != pointer_sent_x || y != pointer_sent_y;
    pointer_sent_x = x;
    pointer_sent_y = y;
    if (moved)
        hover_media_controls(*tab, hover == Hover::Content ? page_point(x, y) : std::nullopt);
    std::optional<PageHit> const hit = hover == Hover::Content ? page_hit(x, y) : std::nullopt;
    bindings::Realm* const realm = hit ? hit->realm : nullptr;
    // While a button that went down in a document is held, the pointer
    // is that document's, wherever it goes: it hears of moves past its
    // edges at its root, or at the element that captured the pointer.
    if (pressed_realm != nullptr && pressed_realm != realm && realm_alive(*tab, pressed_realm)) {
        pointer_realm = pressed_realm;
        pressed_realm->pointer_moved(pressed_realm->document_root(), drag_point(*tab, x, y), moved);
        return;
    }
    point_at_search(*tab, hit ? hit->element : nullptr);
    // SASHFOLD_POINTER_TRACE=1: which element the page is told the
    // pointer is over, each time that changes — the instrument for a
    // page that does not react to the pointer.
    static bool const trace = [] { char const* const set = std::getenv("SASHFOLD_POINTER_TRACE"); return set != nullptr && set[0] == '1'; }();
    if (trace && (hit ? hit->element : nullptr) != pointer_traced) {
        pointer_traced = hit ? hit->element : nullptr;
        std::string name = "nothing";
        if (pointer_traced != nullptr) {
            name = pointer_traced->local_name();
            if (dom::Attr const* const id = pointer_traced->find_attribute("id"))
                name += "#" + id->value;
            if (dom::Attr const* const classes = pointer_traced->find_attribute("class"))
                name += "." + classes->value.substr(0, 60);
        }
        std::cerr << "pointer: " << trace_stamp() << "over " << name << " at " << x << "," << y << (hit ? " client " + std::to_string(hit->init.client_x) + "," + std::to_string(hit->init.client_y) : std::string()) << "\n";
    }
    if (pointer_realm != nullptr && pointer_realm != realm && realm_alive(*tab, pointer_realm))
        pointer_realm->pointer_moved(nullptr, bindings::MouseInit {}, false);
    pointer_realm = realm;
    if (realm != nullptr)
        realm->pointer_moved(hit->element, hit->init, moved);
}

void Browser::Impl::point_at_search(Tab& tab, dom::Element const* element)
{
    dom::Element const* const search
        = element && element->is_html("input") && dom::forms::input_type(*element) == "search" ? element : nullptr;
    dom::Element const* const before = tab.controls.search_under_pointer;
    if (search == before)
        return;
    tab.controls.search_under_pointer = search;
    std::vector<dom::Element const*> changed;
    for (dom::Element const* const box : { before, search }) {
        if (!box || !holds_control(tab, box))
            continue;
        changed.push_back(box);
        if (dom::Element const* const container = frame_holding_in(tab.frames, box->document()))
            mark_stale(tab.frames, container);
    }
    if (changed.empty())
        return;
    tab.layout_cache->drop(changed);
    relayout(tab);
    dirty.mark();
}

bool Browser::Impl::realm_in_frames(DrawnFrames const& frames, bindings::Realm const* realm)
{
    for (auto const& [element, drawn] : frames) {
        if (drawn.view && (drawn.view->realm == realm || realm_in_frames(drawn.view->frames, realm)))
            return true;
    }
    return false;
}

dom::Element const* Browser::Impl::control_at(int x, int y)
{
    Tab* const tab = active_tab();
    std::optional<std::pair<float, float>> const point = page_point(x, y);
    if (!tab || !point)
        return nullptr;
    // In a frame, the frame's document and its layout answer.
    std::vector<FrameStep> const chain = frames_at(*tab, point->first, point->second);
    layout::Fragment const& root = chain.empty() ? tab->layout.root : chain.back().view->layout.root;
    float const px = chain.empty() ? point->first : chain.back().x;
    float const py = chain.empty() ? point->second : chain.back().y;
    // Whatever is uppermost there, the control it belongs to answers: a
    // button hit on the words of a span inside it is still the button.
    dom::Element const* const hit = target_at(root, px, py, chain.empty() ? tab->styles : chain.back().view->styles);
    for (dom::Node const* node = hit; node; node = dom::flat_parent(*node)) {
        if (!node->is_element())
            continue;
        auto const& element = static_cast<dom::Element const&>(*node);
        if (layout::is_control(element))
            return &element;
        // (A link in a label has the press to itself.)
        if (dom::focus::is_link(element))
            return nullptr;
        if (element.is_html("label")) {
            dom::Element const* const labeled = bindings::labeled_control(const_cast<dom::Element&>(element));
            return labeled && layout::is_control(*labeled) ? labeled : nullptr;
        }
    }
    return nullptr;
}

Browser::Impl::CursorAsk Browser::Impl::cursor_ask_at(int x, int y)
{
    Tab* const tab = active_tab();
    std::optional<std::pair<float, float>> const point = page_point(x, y);
    if (!tab || !tab->document || !point)
        return {};
    std::vector<FrameStep> const chain = frames_at(*tab, point->first, point->second);
    layout::Fragment const& root = chain.empty() ? tab->layout.root : chain.back().view->layout.root;
    css::StyleMap const& styles = chain.empty() ? tab->styles : chain.back().view->styles;
    std::optional<paint::PointHit> const hit = paint::hit_test(root, chain.empty() ? point->first : chain.back().x,
        chain.empty() ? point->second : chain.back().y, [&styles](dom::Element const& element) -> css::ComputedStyle const* {
            auto const it = styles.find(&element);
            return it == styles.end() ? nullptr : &it->second;
        });
    CursorAsk ask;
    if (!hit || !hit->element)
        return ask;
    bool selectable = true;
    if (auto const it = styles.find(hit->element); it != styles.end()) {
        ask.keyword = it->second.cursor;
        selectable = it->second.selectable();
    }
    // Words that cannot be selected (user-select: none) are not given an
    // I-beam, as in the other engines.
    ask.over_words = hit->part == paint::PointHit::Part::Words && selectable;
    return ask;
}

bool Browser::Impl::unselectable_at(layout::Fragment const& root, css::StyleMap const& styles, float x, float y)
{
    std::optional<paint::PointHit> const hit = paint::hit_test(root, x, y,
        [&styles](dom::Element const& element) -> css::ComputedStyle const* {
            auto const it = styles.find(&element);
            return it == styles.end() ? nullptr : &it->second;
        });
    if (!hit || !hit->element)
        return false;
    auto const it = styles.find(hit->element);
    return it != styles.end() && !it->second.selectable();
}

platform::Cursor Browser::Impl::shape_of(css::Cursor keyword)
{
    using P = platform::Cursor;
    // In the order of css::Cursor.
    static constexpr P shapes[] = { P::Arrow, P::Arrow, P::None, P::ContextMenu, P::Help, P::Hand, P::Progress, P::Wait,
        P::Cell, P::Crosshair, P::Text, P::VerticalText, P::DragLink, P::DragCopy, P::DragMove, P::NoDrop, P::NotAllowed,
        P::Grab, P::Grabbing, P::ResizeEast, P::ResizeNorth, P::ResizeNorthEast, P::ResizeNorthWest, P::ResizeSouth,
        P::ResizeSouthEast, P::ResizeSouthWest, P::ResizeWest, P::ResizeHorizontal, P::ResizeVertical,
        P::ResizeDiagonalUp, P::ResizeDiagonalDown, P::ResizeColumn, P::ResizeRow, P::AllScroll, P::ZoomIn, P::ZoomOut };
    static_assert(std::size(shapes) == std::size(css::cursor_keywords));
    return shapes[static_cast<std::size_t>(keyword)];
}

std::optional<Browser::Impl::LinkHit> Browser::Impl::link_under(int x, int y)
{
    ChromeLayout const c = layout_chrome();
    Tab* const tab = active_tab();
    HistoryEntry const* const entry = tab ? tab->current() : nullptr;
    if (!tab || !tab->document || !entry || !c.content.contains(x, y))
        return std::nullopt;
    float px = static_cast<float>(x - c.content.x);
    float py = static_cast<float>(y - c.content.y + tab->scroll_y);
    std::vector<FrameStep> const chain = frames_at(*tab, px, py);
    layout::Fragment const* root = &tab->layout.root;
    net::Url base = base_of(*tab, *entry);
    css::StyleMap const* styles = &tab->styles;
    dom::Element const* link_frame = nullptr;
    if (!chain.empty()) {
        FrameStep const& step = chain.back();
        root = &step.view->layout.root;
        styles = &step.view->styles;
        base = step.view->realm->base_url();
        link_frame = step.container;
        px = step.x;
        py = step.y;
    }
    dom::Element const* const hit = target_at(*root, px, py, *styles);
    for (dom::Node const* node = hit; node; node = dom::flat_parent(*node)) {
        if (!node->is_element())
            continue;
        auto const& element = static_cast<dom::Element const&>(*node);
        if (!dom::focus::is_link(element))
            continue;
        dom::Attr const* href = element.find_attribute("href");
        if (!href)
            href = element.find_attribute("xlink:href");
        std::optional<net::Url> url = net::parse_url(href->value, &base);
        if (!url)
            return std::nullopt;
        dom::Attr const* const target = element.find_attribute("target");
        return LinkHit { std::move(*url), link_frame, target ? target->value : std::string() };
    }
    return std::nullopt;
}

std::optional<net::Url> Browser::Impl::link_at(int x, int y)
{
    std::optional<LinkHit> const hit = link_under(x, y);
    return hit ? std::optional<net::Url>(hit->url) : std::nullopt;
}

std::optional<Browser::Impl::TextHit> Browser::Impl::find_text_in(layout::Fragment const& fragment, std::string const& needle,
    Tab const& tab, ChromeLayout const& c, std::size_t& skip) const
{
    for (layout::TextRun const& run : fragment.runs) {
        std::string const text = to_utf8(run.text);
        std::size_t const at = text.find(needle);
        if (at == std::string::npos)
            continue;
        if (skip > 0) {
            --skip;
            continue;
        }
        std::size_t const before = decode_utf8(text.substr(0, at)).size();
        std::size_t const length = decode_utf8(needle).size();
        float const start = prefix_width(run, before);
        float const center_x = run.x + start + (prefix_width(run, before + length) - start) / 2.0f;
        float const center_y = run.baseline_y - run_metrics(run).ascent / 2.0f;
        return TextHit { c.content.x + static_cast<int>(center_x),
            c.content.y + static_cast<int>(center_y) - tab.scroll_y };
    }
    for (layout::Fragment const& child : fragment.children) {
        if (std::optional<TextHit> const hit = find_text_in(child, needle, tab, c, skip))
            return hit;
    }
    return std::nullopt;
}

void Browser::Impl::refresh_hover()
{
    if (mouse_x >= 0 && mouse_y >= 0)
        update_hover(mouse_x, mouse_y);
}

void Browser::Impl::update_hover(int x, int y)
{
    // What is under the pointer is asked of the page as it is laid out
    // for the window as it is now.
    if (Tab* const front = active_tab())
        ensure_fresh(*front);
    int const from_x = mouse_x;
    int const from_y = mouse_y;
    mouse_x = x;
    mouse_y = y;
    ChromeLayout const c = layout_chrome();
    Hover next = Hover::None;
    std::size_t index = 0;
    std::size_t level = 0;
    std::optional<net::Url> link;
    dom::Element const* link_frame = nullptr;
    std::string link_target;
    for (std::size_t i = 0; i < c.tabs.size(); ++i) {
        if (c.tab_close_buttons[i].contains(x, y)) {
            next = Hover::TabClose;
            index = i;
            break;
        }
        if (c.tabs[i].contains(x, y)) {
            next = Hover::Tab;
            index = i;
            break;
        }
    }
    if (next == Hover::None) {
        if (c.new_tab_button.contains(x, y))
            next = Hover::NewTab;
        else if (c.window_controls && c.close_button.contains(x, y))
            next = Hover::WindowClose;
        else if (c.window_controls && c.maximize_button.contains(x, y))
            next = Hover::Maximize;
        else if (c.window_controls && c.minimize_button.contains(x, y))
            next = Hover::Minimize;
        else if (c.window_controls && c.tab_strip.contains(x, y))
            next = Hover::DragHandle; // the strip's empty part moves the window
        else if (c.back_button.contains(x, y))
            next = Hover::Back;
        else if (c.forward_button.contains(x, y))
            next = Hover::Forward;
        else if (c.reload_button.contains(x, y))
            next = Hover::Reload;
        else if (c.home_button.contains(x, y))
            next = Hover::Home;
        else if (c.site_button.contains(x, y))
            next = Hover::SiteButton;
        else if (c.reader_button.contains(x, y))
            next = Hover::Reader;
        else if (c.downloads_button.contains(x, y) || c.download_bar.contains(x, y))
            next = Hover::Downloads;
        else if (std::optional<std::size_t> const button = extension_button_at(c, x, y)) {
            next = Hover::ExtensionButton;
            index = *button;
        } else if (c.star_button.contains(x, y))
            next = Hover::Star;
        else if (!c.bookmarks_bar.is_empty() && c.bookmarks_bar.contains(x, y)) {
            next = Hover::BookmarksBar;
            if (c.bookmarks_overflow.contains(x, y))
                next = Hover::BookmarksOverflow;
            for (std::size_t i = 0; i < c.bookmark_items.size(); ++i) {
                if (c.bookmark_items[i].contains(x, y)) {
                    next = Hover::Bookmark;
                    index = i;
                }
            }
        }
        else if (c.menu_button.contains(x, y))
            next = Hover::MenuButton;
        else if (c.zoom_chip.contains(x, y))
            next = Hover::ZoomChip;
        else if (c.address.contains(x, y))
            next = Hover::Address;
        else if (c.permission_allow.contains(x, y))
            next = Hover::PermissionAllow;
        else if (c.permission_block.contains(x, y))
            next = Hover::PermissionBlock;
        else if (c.permission_close.contains(x, y))
            next = Hover::PermissionClose;
        else if (c.permission_bar.contains(x, y))
            next = Hover::PermissionBar;
        else if (find_open && c.find_box.contains(x, y))
            next = Hover::FindBox;
        else if (devtools_open && c.devtools.contains(x, y) && y < c.devtools.y + devtools_px(4))
            next = Hover::DevtoolsEdge;
        else if (devtools_open && c.devtools_tree.contains(x, y))
            next = Hover::DevtoolsTree;
        else if (devtools_open && c.devtools.contains(x, y))
            next = Hover::DevtoolsPanel;
        else if (c.content.contains(x, y)) {
            next = Hover::Content;
            // (In a shell that keeps the chrome alone, what is under the
            // pointer there is the page's engine's to know.)
            if (std::optional<LinkHit> found = pages_in_engines ? std::nullopt : link_under(x, y)) {
                link = std::move(found->url);
                link_frame = found->frame;
                link_target = std::move(found->target);
            }
        }
    }
    if (suggesting) {
        // The address bar's list lies over the content too.
        for (std::size_t i = 0; i < c.suggestion_rows.size(); ++i) {
            if (c.suggestion_rows[i].contains(x, y)) {
                next = Hover::Suggestion;
                index = i;
                link.reset();
                link_frame = nullptr;
                break;
            }
        }
    }
    if (palette_open) {
        // The palette lies over the content: what is under it is out of reach.
        for (std::size_t i = 0; i < c.palette_rows.size(); ++i) {
            if (c.palette_rows[i].contains(x, y)) {
                next = Hover::PaletteRow;
                index = i;
                link.reset();
                link_frame = nullptr;
                break;
            }
        }
        if (next != Hover::PaletteRow && c.palette.contains(x, y)) {
            next = Hover::Palette;
            link.reset();
            link_frame = nullptr;
        }
    }
    if (Tab const* const front = active_tab(); pages_in_engines && front && front->page_menu_open && next != Hover::Content) {
        // A menu of the page's holds the pointer as one of the shell's does.
        next = Hover::None;
        index = 0;
    }
    if (!menus.empty()) {
        // An open menu holds the pointer: nothing under it or beside it
        // answers until it closes. The innermost menu is on top.
        next = Hover::None;
        index = 0;
        link.reset();
        link_frame = nullptr;
        link_target.clear();
        for (std::size_t l = std::min(c.menus.size(), menus.size()); l-- > 0 && next == Hover::None;) {
            MenuBox const& box = c.menus[l];
            if (box.scroll_up.contains(x, y) || box.scroll_down.contains(x, y)) {
                next = Hover::MenuScroll;
                index = box.scroll_up.contains(x, y) ? 0 : 1;
                level = l;
                break;
            }
            for (std::size_t i = 0; i < box.rows.size(); ++i) {
                if (!box.rows[i].contains(x, y))
                    continue;
                if (menus[l].items[i].choosable()) {
                    next = Hover::MenuRow;
                    index = i;
                    level = l;
                } else {
                    next = Hover::Menu;
                }
                break;
            }
            if (next == Hover::None && box.box.contains(x, y))
                next = Hover::Menu;
        }
    }
    if (next != hover || index != hover_index || level != hover_level || !same_url(link, hover_link)
        || link_frame != hover_link_frame) {
        hover = next;
        hover_index = index;
        hover_level = level;
        hover_link = std::move(link);
        hover_link_frame = link_frame;
        hover_link_target = std::move(link_target);
        // What the page shows of the hover comes by its restyle.
        if (engine_self != nullptr)
            dirty.covered();
        else
            dirty.mark();
    }
    // What is lit in the panel follows the pointer.
    if (devtools_open && !pages_in_engines && (x != from_x || y != from_y) && (hover == Hover::DevtoolsTree || hover == Hover::DevtoolsPanel))
        dirty.mark();
    point_devtools(x, y);
    if (!menus.empty())
        follow_pointer_in_menus(from_x, from_y);
    tell_page_pointer(x, y);
    if (pages_in_engines) {
        // The page hears where the pointer is over it, at the point of
        // its own frame, and that it has left.
        if (hover == Hover::Content || (page_buttons & 2) != 0) {
            auto const [px, py] = to_page(x, y);
            pointer_on_page = true;
            if (Tab* const front = active_tab())
                tell_page(*front, news::PointerMoved { px, py, false }, true);
        } else if (pointer_on_page) {
            pointer_on_page = false;
            tell_front(news::PointerMoved { -1, -1, false });
        }
    }
}

}
