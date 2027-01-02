#include "ui/BrowserImpl.h"

namespace sashfold::ui {

ChromeLayout Browser::Impl::layout_chrome() const
{
    if (page_fullscreen()) {
        // A page's element is shown full screen: the page has the whole
        // window, and nothing of the shell's is drawn or hit.
        ChromeLayout whole;
        whole.content = Rect { 0, 0, width, height };
        return whole;
    }
    Theme const& t = theme;
    ChromeLayout c;
    // An engine's frame is its page's: none of the chrome is laid out in
    // it, only what is drawn over a page and is the page's own — the
    // developer tools under it, the words at its foot, its menus.
    bool const page_only = engine_self != nullptr;
    int content_top = 0;
    if (!page_only) {
        c.tab_strip = Rect { 0, 0, width, t.tab_strip_height };
        c.toolbar = Rect { 0, t.tab_strip_height, width, t.toolbar_height };
        content_top = t.tab_strip_height + t.toolbar_height;
    }
    if (!page_only && bookmarks_bar_shown()) {
        // The bar is the toolbar's second row, and takes its height from the content.
        c.bookmarks_bar = Rect { 0, content_top, width, t.bookmarks_bar_height };
        content_top += t.bookmarks_bar_height;
    }
    if (!page_only && question_showing()) {
        // A question, under the toolbar and over the find bar: what is
        // asked at the left, the answers at the right; and under them
        // what an extension would be let do.
        int const more = access_asks.empty() ? 0 : static_cast<int>(access_lines().size()) * access_line_height() + t.padding;
        c.permission_bar = Rect { 0, content_top, width, t.find_height + more };
        int const button_height = t.address_height;
        int const button_y = content_top + (t.find_height - button_height) / 2;
        auto const button_width = [&](std::string_view label) {
            return static_cast<int>(text_width(decode_utf8(std::string(label)), t.font_size) + 0.5f) + 4 * t.padding;
        };
        int right = width - t.padding;
        c.permission_close = Rect { right - button_height, button_y, button_height, button_height };
        right = c.permission_close.x - t.padding;
        c.permission_block = Rect { right - button_width(refusal_label()), button_y, button_width(refusal_label()), button_height };
        right = c.permission_block.x - t.padding;
        c.permission_allow = Rect { right - button_width("Allow"), button_y, button_width("Allow"), button_height };
        content_top += c.permission_bar.height;
    }
    if (!page_only && find_open) {
        // The find bar sits under the toolbar and takes its height from the content.
        c.find_bar = Rect { 0, content_top, width, t.find_height };
        int const box_width = std::min(std::clamp(width / 2, 120, 360), std::max(0, width - 2 * t.padding));
        c.find_box = Rect { t.padding, content_top + (t.find_height - t.address_height) / 2,
            box_width, t.address_height };
        content_top += t.find_height;
    }
    // The page has the window down to its foot. What the shell has to
    // say — where a link leads, what is loading, a notice — floats over
    // the page's bottom corner while there is something to say, and is
    // not there otherwise: no bar is kept for it.
    // (While files are on their way the status bar has the window's foot.)
    int foot = height;
    if (!page_only && at_foot.up) {
        int tall = static_cast<int>(std::lround(30 * scale));
        int const thick = static_cast<int>(std::lround(14 * scale));
        int const under = tall - (tall - thick) * 3 / 5 - thick;
        // (A picture stands on the tube, and has room made for it.)
        if (bar_kit && bar_kit->pictures.any_at_end())
            tall = std::max(tall, under + thick + static_cast<int>(std::lround(static_cast<float>(bar_kit->look.picture_height + 2) * scale)));
        foot = std::max(content_top, height - tall);
        c.download_bar = Rect { 0, foot, width, height - foot };
        int const wide = std::min(static_cast<int>(std::lround(240 * scale)), width / 3);
        int const edge = static_cast<int>(std::lround(14 * scale));
        c.download_tube = Rect { width - edge - wide, foot + tall - under - thick, wide, thick };
    }
    c.content = Rect { 0, content_top, width, std::max(0, foot - content_top) };
    // An extension's side panel takes the right of it.
    if (dock) {
        int const wide = dock_wide();
        c.dock = Rect { c.content.right() - wide, c.content.y, wide, c.content.height };
        c.content.width -= wide;
    }
    if (devtools_open && !pages_in_engines) {
        // The panel takes the bottom of the content.
        int const tools = devtools_height_in(c.content.height);
        c.devtools = Rect { 0, c.content.bottom() - tools, width, tools };
        c.content.height -= tools;
        DevtoolsPlaces const places = devtools_places(c.devtools);
        c.devtools_tree = places.tree;
        c.devtools_styles = places.rules;
    }
    // (Where the pages are in engines, the words at a page's foot are
    // its engine's to say, in the page's picture.)
    if (std::string const said = pages_in_engines ? std::string() : status_text(); status_worth_showing(said)) {
        // As wide as its words, up to three fifths of the window.
        int const wanted = static_cast<int>(text_width(decode_utf8(said), t.status_font_size) + 0.5f) + 2 * t.padding;
        int const box_width = std::min(wanted, std::max(0, width * 3 / 5));
        c.status = Rect { 0, c.content.bottom() - t.status_height, box_width, t.status_height };
    }
    if (palette_open) {
        // The palette floats over the top of the content, centred: the
        // query box, then the commands shown, a row of text each; with
        // nothing matching, one row's room for saying so.
        int const box_width = std::min(std::max(240, width * 3 / 5), std::max(0, width - 4 * t.padding));
        int const row_height = static_cast<int>(t.font_size * 2);
        std::size_t const shown = std::min(palette_matches.size(), palette_rows_shown);
        int const rows_height = static_cast<int>(std::max<std::size_t>(shown, 1)) * row_height;
        int const palette_height = std::min(c.content.height - 2 * t.padding,
            3 * t.padding + t.address_height + rows_height + t.padding);
        c.palette = Rect { (width - box_width) / 2, c.content.y + 2 * t.padding, box_width, std::max(0, palette_height) };
        c.palette_box = Rect { c.palette.x + t.padding, c.palette.y + t.padding, box_width - 2 * t.padding, t.address_height };
        int const rows_top = c.palette_box.bottom() + t.padding;
        for (std::size_t i = 0; i < shown; ++i) {
            Rect const row { c.palette.x + t.padding, rows_top + static_cast<int>(i) * row_height,
                box_width - 2 * t.padding, row_height };
            if (row.bottom() > c.palette.bottom() - t.padding)
                break;
            c.palette_rows.push_back(row);
        }
    }
    if (page_only) {
        c.menus.reserve(menus.size());
        for (std::size_t i = 0; i < menus.size(); ++i)
            c.menus.push_back(lay_out_menu(menus[i], i > 0 ? &c.menus[i - 1] : nullptr, i > 1 ? &c.menus[i - 2] : nullptr));
        return c;
    }

    // The window's controls, when the shell draws the frame: three
    // buttons at the strip's right end, which the tabs make room for.
    int reserved = 0;
    c.window_controls = window_controls;
    if (window_controls) {
        int const button_y = (t.tab_strip_height - t.button_size) / 2;
        c.close_button = Rect { width - t.padding - t.button_size, button_y, t.button_size, t.button_size };
        c.maximize_button = Rect { c.close_button.x - t.padding - t.button_size, button_y, t.button_size, t.button_size };
        c.minimize_button = Rect { c.maximize_button.x - t.padding - t.button_size, button_y, t.button_size, t.button_size };
        reserved = 3 * (t.button_size + t.padding);
    }
    int const count = static_cast<int>(tabs.size());
    // A pinned tab is its icon and the room about it, no more; the
    // others share what the pinned ones leave.
    int const pinned = static_cast<int>(pinned_count());
    int const pinned_width = t.tab_icon_size + 2 * (t.padding + 2);
    int const shared = count - pinned;
    int const available = width - 3 * t.padding - t.button_size - reserved - pinned * (pinned_width + t.tab_gap);
    int tab_width = shared > 0 ? (available - (shared - 1) * t.tab_gap) / shared : t.tab_max_width;
    tab_width = std::clamp(tab_width, t.tab_min_width, t.tab_max_width);
    // Attached, a tab stands on the toolbar; floating, it sits in the
    // middle of the strip with the strip showing above and below it.
    int const tab_y = t.tab_shape == TabShape::Floating ? (t.tab_strip_height - t.tab_height) / 2
                                                        : t.tab_strip_height - t.tab_height;
    int const close_size = std::max(10, t.tab_height - 12);
    int x = t.padding;
    for (int i = 0; i < count; ++i) {
        int const this_width = i < pinned ? pinned_width : tab_width;
        Rect const tab { x, tab_y, this_width, t.tab_height };
        c.tabs.push_back(tab);
        // A pinned tab has no close button: an empty rect, which nothing hits.
        c.tab_close_buttons.push_back(i < pinned ? Rect {}
                                                 : Rect { tab.right() - t.padding - close_size,
                                                       tab.y + (tab.height - close_size) / 2, close_size, close_size });
        x += this_width + t.tab_gap;
    }
    int const new_tab_x = std::min(x + t.padding / 2, width - t.padding - t.button_size - reserved);
    c.new_tab_button = Rect { new_tab_x, tab_y + (t.tab_height - t.button_size) / 2,
        t.button_size, t.button_size };

    int const button_y = c.toolbar.y + (t.toolbar_height - t.button_size) / 2;
    int const step = t.button_size + t.padding;
    c.back_button = Rect { t.padding, button_y, t.button_size, t.button_size };
    c.forward_button = Rect { t.padding + step, button_y, t.button_size, t.button_size };
    c.reload_button = Rect { t.padding + 2 * step, button_y, t.button_size, t.button_size };
    if (home_button_shown)
        c.home_button = Rect { t.padding + 3 * step, button_y, t.button_size, t.button_size };
    int const address_x = (home_button_shown ? c.home_button : c.reload_button).right() + 2 * t.padding;
    // The main menu's button sits at the toolbar's right end, the
    // reader button before it; the address bar takes what lies between.
    c.menu_button = Rect { std::max(address_x, width - t.padding - t.button_size), button_y,
        t.button_size, t.button_size };
    c.reader_button = Rect { std::max(address_x, c.menu_button.x - step), button_y,
        t.button_size, t.button_size };
    c.star_button = Rect { std::max(address_x, c.reader_button.x - step), button_y, t.button_size, t.button_size };
    // The downloads button stands before the star once something has
    // been downloaded, and the address bar gives it the room.
    int address_end = c.star_button.x;
    if (download_list->size() > 0) {
        c.downloads_button = Rect { std::max(address_x, c.star_button.x - step), button_y, t.button_size, t.button_size };
        address_end = c.downloads_button.x;
    }
    // The extensions' buttons stand before those: as many as leave the
    // address bar a third of the toolbar.
    if (!extension_buttons.empty()) {
        int const least_address = std::max(width / 3, 6 * t.button_size);
        int const room = address_end - 2 * t.padding - address_x - least_address;
        std::size_t const shown = std::min(extension_buttons.size(), static_cast<std::size_t>(std::max(0, room) / std::max(1, step)));
        int button_x = address_end - static_cast<int>(shown) * step;
        for (std::size_t i = 0; i < shown; ++i) {
            c.extension_buttons.push_back(Rect { button_x, button_y, t.button_size, t.button_size });
            button_x += step;
        }
        if (shown != 0)
            address_end = c.extension_buttons.front().x;
    }
    c.address = Rect { address_x, c.toolbar.y + (t.toolbar_height - t.address_height) / 2,
        std::max(0, address_end - 2 * t.padding - address_x), t.address_height };
    // What the field says of the connection, at its left end: the dot,
    // and the words Not secure where they stand (paint_header draws
    // them where this puts them).
    if (std::optional<SiteMark> const mark = site_mark()) {
        int const dot = std::max(4, t.address_height / 4);
        int reach = t.padding + dot + t.padding;
        if (mark->words)
            reach += static_cast<int>(text_width(U"Not secure", t.font_size) + 0.5f) + t.padding;
        Rect const site { c.address.x + t.border_width + 2, c.address.y + t.border_width + 2, reach,
            std::max(1, c.address.height - 2 * t.border_width - 4) };
        if (site.right() < c.address.right() - 4 * t.padding)
            c.site_button = site;
    }
    // The zoom of the page in front, at the field's right end while it is
    // not the level every page begins at: a press puts it back.
    if (Tab const* const front = active_tab(); front && zoom_percent(*front) != default_zoom) {
        int const chip_width = static_cast<int>(text_width(decode_utf8(zoom_label(*front)), t.status_font_size) + 0.5f) + 2 * t.padding;
        int const chip_height = std::max(1, t.address_height - 2 * (t.border_width + 2));
        Rect const chip { c.address.right() - t.border_width - 2 - chip_width, c.address.y + (t.address_height - chip_height) / 2, chip_width,
            chip_height };
        if (chip.x > c.address.x + 4 * t.padding)
            c.zoom_chip = chip;
    }
    // What the address bar offers, in a list hung under it, a row each.
    if (suggesting && !suggestions.empty()) {
        int const row_height = static_cast<int>(t.font_size * 2);
        int const rows = static_cast<int>(std::min<std::size_t>(suggestions.size(), 8));
        c.suggestions = Rect { c.address.x, c.address.bottom() + std::max(2, t.border_width * 2), c.address.width,
            rows * row_height + t.padding };
        for (int i = 0; i < rows; ++i) {
            c.suggestion_rows.push_back(Rect { c.suggestions.x + t.padding / 2, c.suggestions.y + t.padding / 2 + i * row_height,
                c.suggestions.width - t.padding, row_height });
        }
    }

    // The bar's bookmarks, left to right while they fit. Every one but
    // the last leaves room for the chevrons, which stand at the bar's
    // right end when any did not fit and open the rest as a menu.
    if (!c.bookmarks_bar.is_empty()) {
        std::vector<int> const& widths = bookmark_widths();
        std::vector<BookmarkNode> const& on_bar = bookmarks.bar().children;
        int const item_height = std::max(1, t.bookmarks_bar_height - t.padding);
        int const item_y = c.bookmarks_bar.y + (t.bookmarks_bar_height - item_height) / 2;
        int bar_x = t.padding;
        for (std::size_t i = 0; i < on_bar.size() && i < widths.size(); ++i) {
            bool const last = i + 1 == on_bar.size();
            int const limit = width - t.padding - (last ? 0 : t.button_size + t.padding);
            if (bar_x + widths[i] > limit)
                break;
            c.bookmark_items.push_back(Rect { bar_x, item_y, widths[i], item_height });
            c.bookmark_ids.push_back(on_bar[i].id);
            bar_x += widths[i] + t.padding / 2;
        }
        if (c.bookmark_items.size() < on_bar.size())
            c.bookmarks_overflow = Rect { width - t.padding - t.button_size, item_y, t.button_size, item_height };
    }

    // The open menus, over everything: each submenu placed by the menu
    // it opened from.
    c.menus.reserve(menus.size());
    for (std::size_t i = 0; i < menus.size(); ++i)
        c.menus.push_back(lay_out_menu(menus[i], i > 0 ? &c.menus[i - 1] : nullptr, i > 1 ? &c.menus[i - 2] : nullptr));
    return c;
}

void Browser::Impl::paint_extension_buttons(ChromeLayout const& c)
{
    Theme const& t = theme;
    std::uint64_t const front = front_tab_for_extensions();
    for (std::size_t i = 0; i < c.extension_buttons.size() && i < extension_buttons.size(); ++i) {
        ExtensionButton const& button = extension_buttons[i];
        Rect const rect = c.extension_buttons[i];
        bool const on = button.enabled_for(front);
        if (hover == Hover::ExtensionButton && hover_index == i && on) {
            frame.fill_round_rect(rect, t.button_corner_radius,
                pressed == Hover::ExtensionButton ? t.button_active_background : t.button_hover_background);
        }
        int const size = icon_size();
        Rect const where { rect.x + (rect.width - size) / 2, rect.y + (rect.height - size) / 2, size, size };
        if (button.icon) {
            frame.draw_scaled(*button.icon, where);
        } else {
            std::u32string const letter = decode_utf8(button.name).substr(0, 1);
            float const font = static_cast<float>(size);
            draw_text(frame, letter, static_cast<float>(where.x) + (static_cast<float>(size) - text_width(letter, font)) / 2,
                centered_baseline(rect, font), font, on ? t.toolbar_icon : t.button_disabled_text);
        }
        std::string const badge = badge_text(button, front);
        if (!badge.empty()) {
            std::u32string const words = decode_utf8(badge).substr(0, 4);
            float const font = std::max(8.0f, t.font_size * 0.62f);
            int const badge_width = std::min(rect.width, static_cast<int>(text_width(words, font)) + 2 * std::max(2, t.padding / 3));
            int const badge_height = static_cast<int>(font) + 2;
            Rect const pill { rect.right() - badge_width, rect.bottom() - badge_height, badge_width, badge_height };
            frame.fill_round_rect(pill, std::max(2, badge_height / 4), button.badge_color);
            draw_text(frame, words, static_cast<float>(pill.x) + (static_cast<float>(pill.width) - text_width(words, font)) / 2,
                centered_baseline(pill, font), font, Color { 255, 255, 255, 255 });
        }
    }
}

void Browser::Impl::paint_button(Rect const& rect, Icon icon, bool enabled, bool hovered, bool held)
{
    if (hovered && enabled)
        frame.fill_round_rect(rect, theme.button_corner_radius,
            held ? theme.button_active_background : theme.button_hover_background);
    draw_icon(frame, icon, rect, icon_size(), enabled ? theme.toolbar_icon : theme.button_disabled_text);
}

void Browser::Impl::paint_videos()
{
    video_dirty = false;
    Tab const* const tab = active_tab();
    if (!tab || !tab->document)
        return;
    Stopwatch const painting(profile.video_paint_ms, &profile.last_paint_ms);
    ++profile.video_paints;
    ChromeLayout const c = layout_chrome();
    for (paint::PaintedPicture const& picture : tab->painted_pictures) {
        bool const video = std::any_of(tab->videos_seen.begin(), tab->videos_seen.end(), [&](auto const& seen) {
            auto const image = tab->images.find(seen.first);
            return image != tab->images.end() && image->second.bitmap.get() == picture.bitmap;
        });
        if (!video)
            continue;
        Bitmap part(picture.rect.width, picture.rect.height, theme.content_background);
        paint::paint_page(part, tab->layout, -static_cast<float>(picture.rect.x),
            -static_cast<float>(tab->scroll_y + picture.rect.y), &tab->backgrounds, &tab->scrolls, nullptr, &tab->shown_apart);
        frame.blit(part, c.content.x + picture.rect.x, c.content.y + picture.rect.y);
    }
    note_frame_painted(std::nullopt);
}

void Browser::Impl::paint()
{
    Stopwatch const painting(profile.paint_ms, &profile.last_paint_ms);
    // The status bar moves many times a second while a file arrives, and is
    // drawn alone where nothing may lie over it.
    if (std::exchange(at_foot.dirty, false) && !dirty) {
        ChromeLayout const c = layout_chrome();
        Rect const list = downloads_panel ? panel_painted : Rect {};
        if (something_floats(true) || (!list.is_empty() && list.bottom() + 8 * static_cast<int>(std::ceil(scale)) > c.download_bar.y)) {
            dirty.mark();
        } else {
            note_frame_painted(paint_download_bar(c, !at_foot.words_dirty));
            if (!header_dirty && !content_dirty && !tall_pending && !panel_dirty)
                return;
        }
    }
    // And so is the list under the downloads button, over what it covers.
    if (std::exchange(panel_dirty, false) && !dirty) {
        if (!header_dirty && !content_dirty && !tall_pending && paint_downloads_panel_alone())
            return;
        dirty.mark();
    }
    // When a theme's picture moved and nothing else changed, and nothing
    // floats over the header, the header is painted again and the page
    // under it is left as it was painted.
    bool const header_only = header_dirty && !dirty && !content_dirty && !find_open && !something_floats();
    // The page's engine painted a video's new picture and nothing else
    // changed: the page's picture is put into the frame again, which the
    // engine has counted, and no paint of the window's is.
    // A security key's sheet over the page is painted with the window.
    std::optional<FieldMessage> const field_message = front_field_message();
    bool const sheet_over_page = front_key_sheet() || front_dialog() || key_settings_up() || field_message;
    bool const video_only = pages_in_engines && content_dirty && !content_whole && !dirty && !header_dirty && !sheet_over_page;
    // The page's picture is new, the chrome is as it was painted, and
    // nothing of the shell's lies over the page: the picture goes into
    // the frame, and the header above it is left as it is.
    bool const page_alone = pages_in_engines && content_dirty && !dirty && !header_dirty && menus.empty() && !palette_open && !sheet_over_page
        && !suggesting;
    // The page's pictures are layers under the shell's frame: a new one,
    // or the same ones moved by a scroll, is another plan and nothing
    // painted here, whatever of the shell's lies over the page.
    if (page_in_layers() && content_dirty && !dirty && !header_dirty) {
        content_dirty = false;
        content_whole = false;
        return;
    }
    // A picture that moves starts its clock when it is first shown.
    for (ThemeLayers* const surface : { &frame_pictures, &toolbar_pictures, &tab_background_pictures }) {
        for (ThemeLayers::Layer& layer : surface->layers) {
            if (layer.animation && layer.next_frame_at < 0)
                layer.next_frame_at = script_now() + layer.animation->delay_ms();
        }
    }
    if (header_only) {
        ++profile.header_paints;
    } else if (video_only) {
        // counted where it was painted
    } else {
        ++profile.paints;
        profile.painted_pixels += static_cast<std::uint64_t>(frame.width()) * static_cast<std::uint64_t>(frame.height());
        // The page is painted whole, its videos' pictures as they are now.
        video_dirty = false;
        if (Tab* const shown = active_tab())
            shown->painted_pictures.clear();
    }
    drop_stale_preedit();
    ChromeLayout const c = layout_chrome();
    Tab const* const tab = active_tab();
    net::Url const* const url = tab && tab->current() ? &tab->current()->final_url : nullptr;
    // An engine's frame is its page's: no header is drawn in it.
    if (!engine_self && !page_alone)
        paint_header(c, tab, url);
    if (header_only) {
        header_dirty = false;
        // What a header painted alone can reach: down to the page.
        note_frame_painted(Rect { 0, 0, width, std::max(c.content.y, c.bookmarks_bar.is_empty() ? c.toolbar.bottom() : c.bookmarks_bar.bottom()) });
        return;
    }
    paint_below(c, tab, field_message);
    note_frame_painted(std::nullopt);
}

void Browser::Impl::paint_header(ChromeLayout const& c, Tab const* const tab, net::Url const* const url)
{
    Theme const& t = theme;

    // The header — the tab strip and the toolbar — begins as the frame:
    // its color, another when the window is not the one in front, and
    // over it the theme's pictures. Everything after composites, so
    // whatever a theme makes translucent lets the frame through.
    // It runs down through the bookmarks bar while that is shown: the bar
    // is the toolbar's second row, and a theme flows into it.
    Rect const header { 0, 0, width, c.bookmarks_bar.is_empty() ? c.toolbar.bottom() : c.bookmarks_bar.bottom() };
    frame.fill_rect(header, window_active ? t.chrome_background : t.chrome_background_inactive);
    paint_pictures(frame_pictures, header, { header });
    // The tabs that are loading, and the step their rings are drawn at.
    loading_drawn = loading_signature();
    int const ring_phase = spinner_phase();

    // Tab strip.
    for (std::size_t i = 0; i < c.tabs.size(); ++i) {
        Rect const rect = c.tabs[i];
        bool const is_active = i == active;
        bool const hovered = (hover == Hover::Tab || hover == Hover::TabClose) && hover_index == i;
        // Attached, only the top corners round: the shape runs on below
        // the tab by the corners' height and is cut off at the tab's
        // foot, not left for the toolbar to cover — a toolbar with an
        // alpha would show it. Floating, the tab is its own rounded box.
        bool const floating = t.tab_shape == TabShape::Floating;
        Rect const shape { rect.x, rect.y, rect.width, rect.height + (floating ? 0 : t.tab_corner_radius) };
        auto const fill_tab = [&](Color color) {
            // A tab the color of the frame is a tab that shows the frame.
            if (color == t.chrome_background)
                return;
            frame.set_clip(rect);
            frame.fill_round_rect(shape, t.tab_corner_radius, color);
            frame.set_clip(std::nullopt);
        };
        auto const tab_pictures = [&](ThemeLayers& pictures) {
            if (pictures.layers.empty())
                return;
            std::vector<Rect> rows = Bitmap::round_rect_bands(shape, t.tab_corner_radius);
            for (Rect& row : rows) // cut off at the tab's foot, as its fill is
                row.height = std::max(0, std::min(row.bottom(), rect.bottom()) - row.y);
            paint_pictures(pictures, header, rows);
        };
        if (is_active) {
            // The tab in front is of a piece with the toolbar: its color,
            // and the toolbar's pictures carried up into it.
            fill_tab(t.tab_active_background);
            tab_pictures(toolbar_pictures);
        } else {
            // Any other wears its color at rest and its pictures, and the
            // pointer's color goes over both.
            fill_tab(t.tab_inactive_background);
            tab_pictures(tab_background_pictures);
            if (hovered)
                fill_tab(t.tab_hover_background);
        }
        // The tab in front wears the theme's line, when the theme names
        // one: along its top where tabs are attached, around it where
        // they float — the outline that browser gives its tab in front.
        if (is_active && t.tab_line.a != 0) {
            if (floating)
                frame.fill_round_box(rect, t.tab_corner_radius, t.border_width, t.tab_line, Color::rgba(0, 0, 0, 0));
            else
                frame.fill_rect(Rect { rect.x + t.tab_corner_radius, rect.y, std::max(0, rect.width - 2 * t.tab_corner_radius),
                                    std::max(2, t.border_width * 2) },
                    t.tab_line);
        }
        // A private tab wears a stripe of its own along its top,
        if (is_private(tabs[i].container)) {
            int const stripe = std::max(2, t.border_width * 2);
            frame.fill_rect(Rect { rect.x + t.tab_corner_radius, rect.y, std::max(0, rect.width - 2 * t.tab_corner_radius), stripe },
                t.tab_private);
        }
        // and a tab in a container the container's color.
        if (Browser::Container const* const container = container_named(tabs[i].container)) {
            int const stripe = std::max(2, t.border_width * 2);
            frame.fill_rect(Rect { rect.x + t.tab_corner_radius, rect.y, std::max(0, rect.width - 2 * t.tab_corner_radius), stripe },
                container->color);
        }
        if (tabs[i].pinned) {
            // A pinned tab is its icon, in the middle of it: the page's
            // own, or a sheet of paper for a page that has none. No
            // title, and nothing to close it by.
            int const size = t.tab_icon_size;
            if (tab_loading(tabs[i])) {
                draw_spinner(frame, rect, size, t.tab_loading, ring_phase);
            } else if (tabs[i].favicon) {
                frame.draw_scaled(*tabs[i].favicon,
                    Rect { rect.x + (rect.width - size) / 2, rect.y + (rect.height - size) / 2, size, size });
            } else {
                draw_icon(frame, Icon::Page, rect, size, is_active ? t.tab_text : t.chrome_text_muted);
            }
            if (!recording_words(tabs[i].recording).empty())
                draw_recording_sign(frame, Rect { rect.x + (rect.width + size) / 2 - size / 2, rect.y + (rect.height + size) / 2 - size / 2, size * 5 / 8, size * 5 / 8 });
            continue;
        }
        Rect const close = c.tab_close_buttons[i];
        float text_x = static_cast<float>(rect.x + t.padding + 2);
        if (!is_active && dialogs->has_question(key_owner(tabs[i]), question_tab(tabs[i]))) {
            // A tab behind whose page waits for an answer: a dot in the
            // accent before its title.
            int const size = t.tab_icon_size;
            int const dot = std::max(4, size / 2);
            frame.fill_round_rect(Rect { rect.x + t.padding + 2 + (size - dot) / 2, rect.y + (rect.height - dot) / 2, dot, dot }, dot / 2, t.accent);
            text_x += static_cast<float>(size + 6);
        } else if (!is_active && security_keys->has_request(key_owner(tabs[i]))) {
            // A tab behind with a security key's request wears a key in
            // the accent before its title: its sheet shows when it is
            // the tab in front.
            int const size = t.tab_icon_size;
            draw_icon(frame, Icon::Key, Rect { rect.x + t.padding + 2, rect.y + (rect.height - size) / 2, size, size }, size, t.accent);
            text_x += static_cast<float>(size + t.padding);
        } else if (tab_loading(tabs[i])) {
            // A page on its way: a ring that turns, where its icon goes.
            int const size = t.tab_icon_size;
            draw_spinner(frame, Rect { rect.x + t.padding + 2, rect.y + (rect.height - size) / 2, size, size }, size, t.tab_loading,
                ring_phase);
            text_x += static_cast<float>(size + t.padding);
        } else if (tabs[i].favicon) {
            // The icon before the title, which moves over only when one
            // decoded, so a page without one paints as it always did.
            int const size = t.tab_icon_size;
            Rect const icon { rect.x + t.padding + 2, rect.y + (rect.height - size) / 2, size, size };
            frame.draw_scaled(*tabs[i].favicon, icon);
            text_x += static_cast<float>(size + t.padding);
        }
        if (!recording_words(tabs[i].recording).empty()) {
            // The page sees or hears the reader: said by its tab wherever
            // that is, before its title and whatever else stands there.
            int const size = t.tab_icon_size;
            draw_recording_sign(frame, Rect { static_cast<int>(text_x), rect.y + (rect.height - size * 5 / 8) / 2, size * 5 / 8, size * 5 / 8 });
            text_x += static_cast<float>(size * 5 / 8 + 6);
        }
        float const max_width = static_cast<float>(close.x - t.padding) - text_x;
        std::u32string const title
            = ellipsize(decode_utf8(tab_title(tabs[i])), max_width, t.tab_font_size);
        draw_text(frame, title, text_x, centered_baseline(rect, t.tab_font_size), t.tab_font_size,
            is_active ? t.tab_text : t.chrome_text_muted);
        bool const close_hover = hover == Hover::TabClose && hover_index == i;
        if (close_hover)
            frame.fill_round_rect(close, close.width / 2, t.button_hover_background);
        // The cross is two thirds the size of the round it sits in.
        draw_icon(frame, Icon::Close, close, std::max(8, close.width * 2 / 3),
            is_active ? t.tab_text : close_hover ? t.chrome_text : t.chrome_text_muted);
    }
    if (hover == Hover::NewTab)
        frame.fill_round_rect(c.new_tab_button, t.button_corner_radius, t.button_hover_background);
    draw_icon(frame, Icon::Plus, c.new_tab_button, icon_size(), t.chrome_text);
    if (c.window_controls) {
        // The window's own controls: a line, a square, a cross.
        auto const button = [&](Rect const& rect, Hover which, Icon icon) {
            if (hover == which)
                frame.fill_round_rect(rect, t.button_corner_radius, t.button_hover_background);
            draw_icon(frame, icon, rect, icon_size(), t.chrome_text);
        };
        button(c.minimize_button, Hover::Minimize, Icon::Minimize);
        button(c.maximize_button, Hover::Maximize, Icon::Maximize);
        button(c.close_button, Hover::WindowClose, Icon::Close);
    }

    // Toolbar — and under it the bookmarks bar, which is of a piece with
    // it: its color, its pictures, and the line along its foot moved down
    // to the bar's.
    Rect const toolbar_rows { c.toolbar.x, c.toolbar.y, c.toolbar.width, header.bottom() - c.toolbar.y };
    frame.fill_rect(toolbar_rows, t.toolbar_background);
    paint_pictures(toolbar_pictures, header, { toolbar_rows });
    frame.fill_rect(Rect { 0, toolbar_rows.bottom() - t.border_width, width, t.border_width },
        t.chrome_border);
    // The line a theme may draw along the toolbar's top, broken where
    // the tab in front runs into the toolbar — which a floating tab
    // does not.
    if (t.toolbar_top_separator.a != 0) {
        Rect const front = active < c.tabs.size() && t.tab_shape == TabShape::Attached ? c.tabs[active] : Rect {};
        int const gap_from = front.is_empty() ? width : std::clamp(front.x, 0, width);
        int const gap_to = front.is_empty() ? width : std::clamp(front.right(), gap_from, width);
        frame.fill_rect(Rect { 0, c.toolbar.y, gap_from, t.border_width }, t.toolbar_top_separator);
        frame.fill_rect(Rect { gap_to, c.toolbar.y, width - gap_to, t.border_width }, t.toolbar_top_separator);
    }
    paint_button(c.back_button, Icon::Back, can_go(-1), hover == Hover::Back, pressed == Hover::Back);
    paint_button(c.forward_button, Icon::Forward, can_go(+1), hover == Hover::Forward, pressed == Hover::Forward);
    // Reload is Stop while the page in front is loading: a cross.
    paint_button(c.reload_button, tab && tab_loading(*tab) ? Icon::Close : Icon::Reload, tab && tab->current() != nullptr,
        hover == Hover::Reload, pressed == Hover::Reload);
    if (!c.home_button.is_empty())
        paint_button(c.home_button, Icon::Home, true, hover == Hover::Home, pressed == Hover::Home);
    paint_button(c.reader_button, Icon::Reader, reader_available(), hover == Hover::Reader, pressed == Hover::Reader);
    paint_button(c.star_button, page_bookmarked() ? Icon::StarFilled : Icon::Star, can_bookmark_page(), hover == Hover::Star,
        pressed == Hover::Star);
    paint_extension_buttons(c);
    if (!c.downloads_button.is_empty()) {
        // In the accent while a download has arrived that the reader has
        // not looked at yet.
        bool const news = download_list->additions() != downloads_seen;
        if (hover == Hover::Downloads)
            frame.fill_round_rect(c.downloads_button, t.button_corner_radius,
                pressed == Hover::Downloads ? t.button_active_background : t.button_hover_background);
        draw_icon(frame, Icon::Download, c.downloads_button, icon_size(), news ? t.toolbar_icon_attention : t.toolbar_icon);
        // While a file is on its way, a line along the button's foot
        // fills as it arrives — the whole line, dimmer, when the server
        // has not said how large the file is.
        if (download_list->downloading() > 0) {
            int const line = std::max(2, static_cast<int>(std::lround(2 * scale)));
            int const inset = t.padding / 2;
            Rect const track { c.downloads_button.x + inset, c.downloads_button.bottom() - line - 1, std::max(1, c.downloads_button.width - 2 * inset), line };
            frame.fill_rect(track, t.chrome_border);
            int const sixteenths = downloads_fraction_drawn();
            Rect const filled { track.x, track.y, sixteenths < 0 ? track.width : track.width * sixteenths / 16, track.height };
            frame.fill_rect(filled, sixteenths < 0 ? t.toolbar_icon : t.toolbar_icon_attention);
        }
    }

    // The bookmarks bar: each bookmark its icon — the page's own, a
    // folder's, or a blank sheet — and its title in the toolbar's text
    // color, the one under the pointer lit as a toolbar button is; the
    // chevrons at the right end when some did not fit.
    for (std::size_t i = 0; i < c.bookmark_items.size(); ++i) {
        BookmarkNode const* const node = bookmarks.find(c.bookmark_ids[i]);
        if (!node)
            continue;
        Rect const& item = c.bookmark_items[i];
        if (node->separator) {
            // A line down the middle of its place, in the border's color.
            int const line = std::max(1, t.border_width);
            int const inset = std::max(2, item.height / 5);
            frame.fill_rect(Rect { item.x + (item.width - line) / 2, item.y + inset, line, std::max(1, item.height - 2 * inset) }, t.chrome_border);
            continue;
        }
        if (hover == Hover::Bookmark && hover_index == i && !carrying())
            frame.fill_round_rect(item, t.button_corner_radius,
                pressed == Hover::Bookmark ? t.button_active_background : t.button_hover_background);
        float text_x = static_cast<float>(item.x + t.padding);
        if (bar_shows_icon()) {
            Rect const icon { item.x + t.padding, item.y + (item.height - t.tab_icon_size) / 2, t.tab_icon_size, t.tab_icon_size };
            if (std::shared_ptr<Bitmap const> const picture = node->folder ? nullptr : bookmark_icon(*node))
                frame.draw_scaled(*picture, icon);
            else
                draw_icon(frame, node->folder ? Icon::Folder : Icon::Page, icon, t.tab_icon_size, t.toolbar_text);
            text_x = static_cast<float>(icon.right() + t.padding);
        }
        float const room = static_cast<float>(item.right() - t.padding) - text_x;
        if (room > 0 && bar_shows_name(*node)) {
            draw_text(frame, ellipsize(decode_utf8(bookmark_label(*node)), room, t.font_size), text_x,
                centered_baseline(item, t.font_size), t.font_size, t.toolbar_text);
        }
        // The one being carried away is faint where it still stands.
        if (carrying() && carry->id == node->id && !carry->copies)
            frame.fill_rect(item, Color::rgba(t.toolbar_background.r, t.toolbar_background.g, t.toolbar_background.b, 170));
    }
    if (!c.bookmarks_overflow.is_empty()) {
        if (hover == Hover::BookmarksOverflow)
            frame.fill_round_rect(c.bookmarks_overflow, t.button_corner_radius, t.button_hover_background);
        draw_icon(frame, Icon::Chevrons, c.bookmarks_overflow, icon_size(), t.toolbar_text);
    }
    paint_button(c.menu_button, Icon::Menu, true, hover == Hover::MenuButton || main_menu_open);
    // The toolbar button the keyboard is on wears a ring in the accent.
    if (chrome_focus && *chrome_focus != ChromeStop::Address) {
        Rect const button = chrome_stop_rect(c, *chrome_focus);
        int const ring = std::max(2, static_cast<int>(std::lround(2 * scale)));
        frame.fill_round_box(Rect { button.x - 1, button.y - 1, button.width + 2, button.height + 2 },
            t.button_corner_radius + 1, ring, t.accent, Color::rgba(0, 0, 0, 0));
    }

    // Address bar.
    // A field with the focus wears its own colors, which a theme may
    // set apart from the field at rest.
    Color const address_fill = address_focus ? t.address_background_focus : t.address_background;
    Color const address_ink = address_focus ? t.address_text_focus : t.address_text;
    frame.fill_round_box(c.address, t.address_corner_radius, t.border_width,
        address_focus ? t.address_border_focus : t.address_border, address_fill);
    Rect const inner { c.address.x + t.border_width, c.address.y + t.border_width,
        c.address.width - 2 * t.border_width, c.address.height - 2 * t.border_width };
    int text_left = inner.x + t.padding + 2;
    if (std::optional<SiteMark> const mark = url ? site_mark() : std::nullopt) {
        // What the connection is, as a dot — and in words where it is
        // not secure: a page over plain HTTP, a site reached only
        // through a certificate exception the reader made (as Chrome
        // says both). The two are a button: what is known of the site.
        if (!c.site_button.is_empty() && (hover == Hover::SiteButton || site_menu_open))
            frame.fill_round_rect(c.site_button, t.button_corner_radius,
                pressed == Hover::SiteButton || site_menu_open ? t.button_active_background : t.button_hover_background);
        int const dot = std::max(4, t.address_height / 4);
        frame.fill_round_rect(Rect { text_left, inner.y + (inner.height - dot) / 2, dot, dot },
            dot / 2, mark->secure ? t.secure_indicator : t.insecure_indicator);
        text_left += dot + t.padding;
        if (mark->words) {
            std::u32string const words = U"Not secure";
            Rect const local { 0, 0, inner.width, inner.height };
            draw_text(frame, words, static_cast<float>(text_left), static_cast<float>(inner.y) + centered_baseline(local, t.font_size),
                t.font_size, t.insecure_indicator);
            text_left += static_cast<int>(text_width(words, t.font_size) + 0.5f) + 2 * t.padding;
        }
    }
    int const text_right = c.zoom_chip.is_empty() ? inner.right() - t.padding : c.zoom_chip.x - t.padding;
    Rect const text_area { text_left, inner.y, std::max(0, text_right - text_left), inner.height };
    if (!c.zoom_chip.is_empty() && tab) {
        frame.fill_round_rect(c.zoom_chip, std::max(1, c.zoom_chip.height / 2),
            hover == Hover::ZoomChip ? t.button_active_background : t.address_chip_background);
        std::u32string const label = decode_utf8(zoom_label(*tab));
        float const label_width = text_width(label, t.status_font_size);
        draw_text(frame, label, static_cast<float>(c.zoom_chip.x) + (static_cast<float>(c.zoom_chip.width) - label_width) / 2,
            centered_baseline(c.zoom_chip, t.status_font_size), t.status_font_size, t.address_chip_text);
    }
    if (!text_area.is_empty()) {
        // Drawn onto the field through a clip, and not onto a strip of
        // the field's color laid over it: a field a theme makes
        // translucent must stay so under its text.
        frame.set_clip(text_area);
        // The composing text of an input method sits at the caret,
        // underlined, and the caret stands after it.
        std::u32string const composing
            = address_focus && preedit_owner == PreeditOwner::Address ? decode_utf8(preedit) : std::u32string();
        std::size_t const caret_index = decode_utf8(address.substr(0, caret)).size();
        std::u32string text = decode_utf8(address);
        text.insert(std::min(caret_index, text.size()), composing);
        Rect const local { 0, 0, text_area.width, text_area.height };
        float const baseline = static_cast<float>(text_area.y) + centered_baseline(local, t.font_size);
        // Where the words before a place end, as the chrome's face measures them.
        auto const reach = [&](std::size_t count) {
            return static_cast<int>(text_width_to(text, count, t.font_size) + 0.5f);
        };
        bool const selected = address_focus && address_all_selected() && composing.empty();
        bool const partly = address_focus && address_selected() && !selected && composing.empty();
        if (selected) {
            frame.fill_rect(Rect { text_area.x, text_area.y + 2, static_cast<int>(text_width(text, t.font_size) + 0.5f),
                                text_area.height - 4 },
                t.address_selection);
            draw_text(frame, text, static_cast<float>(text_area.x), baseline, t.font_size, t.address_selection_text);
        } else if (partly) {
            // A part of it: the band under that part, and the words in
            // three pieces — before it, over it in the color of selected
            // text, after it — each drawn once, through a clip of its own.
            auto const [from_byte, to_byte] = address_range();
            int const band_from = text_area.x + reach(decode_utf8(std::string_view(address).substr(0, from_byte)).size());
            int const band_to = std::min(text_area.right(),
                text_area.x + reach(decode_utf8(std::string_view(address).substr(0, to_byte)).size()));
            Rect const band { band_from, text_area.y + 2, std::max(0, band_to - band_from), text_area.height - 4 };
            frame.fill_rect(band, t.address_selection);
            Rect const before { text_area.x, text_area.y, std::max(0, band_from - text_area.x), text_area.height };
            Rect const over { band_from, text_area.y, band.width, text_area.height };
            Rect const after { band_to, text_area.y, std::max(0, text_area.right() - band_to), text_area.height };
            for (auto const& [piece, color] : { std::pair<Rect, Color> { before, address_ink },
                     std::pair<Rect, Color> { over, t.address_selection_text }, std::pair<Rect, Color> { after, address_ink } }) {
                if (piece.is_empty())
                    continue;
                frame.set_clip(piece);
                draw_text(frame, text, static_cast<float>(text_area.x), baseline, t.font_size, color);
            }
            frame.set_clip(text_area);
        } else {
            draw_text(frame, text, static_cast<float>(text_area.x), baseline, t.font_size, address_ink);
        }
        if (!composing.empty()) {
            int const from = reach(caret_index);
            int const to = reach(caret_index + composing.size());
            frame.fill_rect(Rect { text_area.x + from, text_area.y + text_area.height - 6, to - from, 1 }, address_ink);
        }
        if (address_focus && caret_shown()) {
            int const caret_x = reach(caret_index + composing.size());
            frame.fill_rect(Rect { text_area.x + caret_x, text_area.y + 4, 1, text_area.height - 8 }, t.accent);
        }
        frame.set_clip(std::nullopt);
    }

    // A page's question: the site and what it asks, and the answers.
    note_question();
    if (!c.permission_bar.is_empty() && tab) {
        frame.fill_rect(c.permission_bar, t.chrome_background);
        frame.fill_rect(Rect { 0, c.permission_bar.bottom() - t.border_width, width, t.border_width }, t.chrome_border);
        auto const text_button = [&](Rect const& box, std::string_view label, bool primary, bool hovered) {
            // The answer that grants is the one in the accent; its words
            // are in whichever of the chrome's two colors reads on it.
            Color const fill = primary ? t.accent : hovered ? t.button_hover_background : t.address_background;
            frame.fill_round_box(box, t.address_corner_radius, t.border_width,
                primary ? t.accent : hovered ? t.address_border_focus : t.address_border, fill);
            if (primary && hovered)
                frame.fill_round_rect(box, t.address_corner_radius, Color::rgba(0xff, 0xff, 0xff, 0x26));
            std::u32string const words = decode_utf8(std::string(label));
            float const words_width = text_width(words, t.font_size);
            int const accent_light = (2126 * t.accent.r + 7152 * t.accent.g + 722 * t.accent.b) / 10000; // 0 to 255
            Color const ink = !primary ? t.chrome_text : accent_light > 140 ? Color::rgb(0x10, 0x12, 0x16) : Color::rgb(0xff, 0xff, 0xff);
            draw_text(frame, words, static_cast<float>(box.x) + (static_cast<float>(box.width) - words_width) / 2,
                centered_baseline(box, t.font_size), t.font_size, ink);
        };
        text_button(c.permission_allow, "Allow", true, hover == Hover::PermissionAllow || question_focus == 0);
        text_button(c.permission_block, refusal_label(), false, hover == Hover::PermissionBlock || question_focus == 1);
        paint_button(c.permission_close, Icon::Close, true, hover == Hover::PermissionClose || question_focus == 2, pressed == Hover::PermissionClose);
        // The keyboard's answer has the focus ring: the accent, two
        // pixels out from the button with a pixel's gap, as a focused
        // field's.
        if (question_focus) {
            Rect const& focused = *question_focus == 0 ? c.permission_allow : *question_focus == 1 ? c.permission_block : c.permission_close;
            Rect const ring { focused.x - 3, focused.y - 3, focused.width + 6, focused.height + 6 };
            frame.fill_round_box(ring, t.address_corner_radius + 3, 2, t.accent, Color::rgba(0, 0, 0, 0));
        }
        Rect const label { t.padding * 2, c.permission_bar.y, std::max(0, c.permission_allow.x - 4 * t.padding), t.find_height };
        if (!access_asks.empty()) {
            // The extension's name and what it wants, a line for each.
            float const room = static_cast<float>(label.width);
            std::u32string const question = decode_utf8(" asks for permission to:");
            std::u32string const name = ellipsize(decode_utf8(access_asks.front().name),
                std::max(room - text_width(question, t.font_size), room * 0.4f), t.font_size);
            float const baseline = centered_baseline(label, t.font_size);
            draw_text(frame, name, static_cast<float>(label.x), baseline, t.font_size, t.chrome_text);
            float const name_width = text_width(name, t.font_size);
            if (room > name_width)
                draw_text(frame, ellipsize(question, room - name_width, t.font_size), static_cast<float>(label.x) + name_width, baseline,
                    t.font_size, t.chrome_text_muted);
            Rect row { label.x, label.bottom(), width - 2 * label.x, access_line_height() };
            for (std::u32string const& line : access_lines()) {
                draw_text(frame, line, static_cast<float>(row.x), centered_baseline(row, t.font_size), t.font_size, t.chrome_text);
                row.y += row.height;
            }
        } else if (CaptureQuestion const* const asked = capture_question(*tab); label.width > 0 && (asked || notification_question(*tab))) {
            // The site in the chrome's own color, the question after it
            // muted. In a narrow window the question is said shorter
            // before the site's name is cut, and the name keeps what the
            // question leaves: what is asked matters as much as who asks.
            std::u32string const whole_name = decode_utf8(site_shown(asked ? asked->site : *notification_question(*tab)));
            float const room = static_cast<float>(label.width);
            std::u32string question = decode_utf8(asked ? capture_words(asked->ask, false) : " wants to show notifications");
            if (text_width(whole_name, t.font_size) + text_width(question, t.font_size) > room)
                question = decode_utf8(asked ? capture_words(asked->ask, true) : ": notifications?");
            float const question_width = text_width(question, t.font_size);
            std::u32string const name = ellipsize(whole_name, std::max(room - question_width, room * 0.4f), t.font_size);
            float const baseline = centered_baseline(label, t.font_size);
            draw_text(frame, name, static_cast<float>(label.x), baseline, t.font_size, t.chrome_text);
            float const name_width = text_width(name, t.font_size);
            if (room - name_width > 0)
                draw_text(frame, ellipsize(question, room - name_width, t.font_size),
                    static_cast<float>(label.x) + name_width, baseline, t.font_size, t.chrome_text_muted);
        }
    }

    // Find bar: the query box and the count of matches.
    if (find_open) {
        frame.fill_rect(c.find_bar, t.chrome_background);
        frame.fill_rect(Rect { 0, c.find_bar.bottom() - t.border_width, width, t.border_width },
            t.chrome_border);
        Color const find_fill = find_focus ? t.address_background_focus : t.address_background;
        Color const find_ink = find_focus ? t.address_text_focus : t.address_text;
        frame.fill_round_box(c.find_box, t.address_corner_radius, t.border_width,
            find_focus ? t.address_border_focus : t.address_border, find_fill);
        Rect const box_inner { c.find_box.x + t.border_width, c.find_box.y + t.border_width,
            c.find_box.width - 2 * t.border_width, c.find_box.height - 2 * t.border_width };
        Rect const box_text { box_inner.x + t.padding, box_inner.y,
            std::max(0, box_inner.width - 2 * t.padding), box_inner.height };
        if (!box_text.is_empty()) {
            frame.set_clip(box_text); // onto the box itself, as the address bar's text is
            std::u32string const composing
                = find_focus && preedit_owner == PreeditOwner::Find ? decode_utf8(preedit) : std::u32string();
            std::size_t const caret_index = decode_utf8(find_query.substr(0, find_caret)).size();
            std::u32string query = decode_utf8(find_query);
            query.insert(std::min(caret_index, query.size()), composing);
            Rect const local { 0, 0, box_text.width, box_text.height };
            float const baseline = static_cast<float>(box_text.y) + centered_baseline(local, t.font_size);
            auto const reach = [&](std::size_t count) {
                return static_cast<int>(text_width_to(query, count, t.font_size) + 0.5f);
            };
            if (find_focus && find_select_all && !query.empty())
                frame.fill_rect(Rect { box_text.x, box_text.y + 2, static_cast<int>(text_width(query, t.font_size) + 0.5f),
                                    box_text.height - 4 },
                    t.address_selection);
            draw_text(frame, ellipsize(query, static_cast<float>(box_text.width), t.font_size),
                static_cast<float>(box_text.x), baseline, t.font_size,
                find_focus && find_select_all && !query.empty() ? t.address_selection_text : find_ink);
            if (!composing.empty()) {
                int const from = reach(caret_index);
                int const to = reach(caret_index + composing.size());
                frame.fill_rect(Rect { box_text.x + from, box_text.y + box_text.height - 6, to - from, 1 }, find_ink);
            }
            if (find_focus && caret_shown()) {
                int const caret_x = reach(caret_index + composing.size());
                frame.fill_rect(Rect { box_text.x + caret_x, box_text.y + 4, 1, box_text.height - 8 }, t.accent);
            }
            frame.set_clip(std::nullopt);
        }
        std::string const count = tab ? find_status(*tab) : std::string();
        if (!count.empty()) {
            Rect const label { c.find_box.right() + 2 * t.padding, c.find_bar.y,
                std::max(0, width - c.find_box.right() - 3 * t.padding), t.find_height };
            draw_text(frame, decode_utf8(count), static_cast<float>(label.x),
                centered_baseline(label, t.font_size), t.font_size, t.chrome_text_muted);
        }
    }

}

std::uint64_t Browser::Impl::tall_epoch(Tab const& tab) const
{
    std::uint64_t folded = dirty.generation * 0x9E3779B97F4A7C15ull ^ tab.paint_epoch * 0xBF58476D1CE4E5B9ull;
    folded ^= tab.backgrounds.size() * 0x94D049BB133111EBull;
    folded ^= planes_fold; // a box that comes to be shown apart, or no longer is, is in the bands or out of them
    folded ^= scrollers_fold;
    for (auto const& [url, picture] : tab.backgrounds) {
        // (A picture that moves has a new bitmap at every frame, and
        // tells the bands that show it by their elements' stamps:
        // advance_page_pictures.)
        if (!tab.moving.contains(url))
            folded ^= static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(picture.get())) * 0x100000001B3ull;
    }
    return folded;
}

void Browser::Impl::refresh_sticky_apart(Tab const& tab)
{
    if (sticky_apart_layouts == profile.relayouts && sticky_apart_root == &tab.layout.root)
        return;
    sticky_apart.clear();
    for (layout::Fragment const* box : paint::sticky_apart_boxes(tab.layout))
        sticky_apart.insert(box);
    sticky_apart_layouts = profile.relayouts;
    sticky_apart_root = &tab.layout.root;
}

bool Browser::Impl::planes_wanted()
{
    static bool const wanted = [] {
        char const* const value = std::getenv("SASHFOLD_PLANES");
        return !(value && value[0] == '0');
    }();
    return wanted;
}

std::uint64_t Browser::Impl::fold(std::uint64_t seed, std::uint64_t value)
{
    std::uint64_t z = seed + 0x9E3779B97F4A7C15ull + value;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

std::uint64_t Browser::Impl::fold(std::uint64_t seed, double value)
{
    std::uint64_t raw = 0;
    std::memcpy(&raw, &value, sizeof raw);
    return fold(seed, raw);
}

std::uint64_t Browser::Impl::fold(std::uint64_t seed, Rect const& value)
{
    return fold(fold(seed, static_cast<std::uint64_t>(static_cast<std::uint32_t>(value.x)) << 32 | static_cast<std::uint32_t>(value.y)),
        static_cast<std::uint64_t>(static_cast<std::uint32_t>(value.width)) << 32 | static_cast<std::uint32_t>(value.height));
}

bool Browser::Impl::sample_plane(Tab const& tab, css::DocumentAnimations const& animations, dom::Element const& element, layout::Fragment const& box,
    std::vector<css::Animation const*> const& list, double corner_x, double corner_y, Rect const& ink, KeptPlane& kept) const
{
    double const doc_now = *animations.now;
    double const frame_ms = 1000.0 / 60.0;
    double step = frame_ms;
    std::size_t count = 241;
    bool repeats = false;
    if (list.size() == 1) {
        css::Animation const& one = *list.front();
        css::EffectTiming const& timing = one.effect->timing;
        css::ComputedTiming const computed = one.effect->computed_timing();
        double const rate = std::abs(one.playback_rate);
        if (std::isinf(timing.iterations) && computed.duration > 0 && rate > 0 && computed.phase == css::AnimationPhase::Active
            && !one.pending()) {
            bool const there_and_back = timing.direction == css::PlaybackDirection::Alternate
                || timing.direction == css::PlaybackDirection::AlternateReverse;
            double const period = computed.duration * (there_and_back ? 2 : 1) / rate;
            if (period <= 4000) {
                count = std::max<std::size_t>(2, static_cast<std::size_t>(std::ceil(period / frame_ms)));
                step = period / static_cast<double>(count);
                repeats = true;
            }
        }
    }
    std::vector<double> times(count);
    for (std::size_t i = 0; i < count; ++i)
        times[i] = doc_now + static_cast<double>(i) * step;
    std::vector<css::ComputedStyle> const styles = css::animated_styles_at(element, *tab.style_set, tab.styles, times);
    if (styles.size() != count)
        return false;
    auto motion = std::make_shared<PlaneMotion>();
    motion->first_ms = *animations.clock_origin + doc_now;
    motion->step_ms = step;
    motion->repeats = repeats;
    motion->to_page.reserve(count);
    motion->opacity.reserve(count);
    double left = 1e18, top = 1e18, right = -1e18, bottom = -1e18;
    for (css::ComputedStyle const& style : styles) {
        css::Matrix4 const matrix = style.transforms ? style.transforms->matrix(static_cast<double>(box.width), static_cast<double>(box.height))
                                                     : css::Matrix4 {};
        css::PlaneTransform const placed = css::PlaneTransform::translation(corner_x, corner_y) * css::PlaneTransform::of(matrix);
        double l = 0, t = 0, r = 0, b = 0;
        if (!placed.map_rect(ink.x, ink.y, ink.width, ink.height, l, t, r, b))
            return false;
        left = std::min(left, l);
        top = std::min(top, t);
        right = std::max(right, r);
        bottom = std::max(bottom, b);
        motion->to_page.push_back(placed.h);
        motion->opacity.push_back(std::clamp(style.opacity, 0.0f, 1.0f));
    }
    if (!(right > left) || !(bottom > top) || right - left > 1e6 || bottom - top > 1e6)
        return false;
    int const x0 = static_cast<int>(std::floor(left)) - 2;
    int const y0 = static_cast<int>(std::floor(top)) - 2;
    kept.reach = Rect { x0, y0, static_cast<int>(std::ceil(right)) + 2 - x0, static_cast<int>(std::ceil(bottom)) + 2 - y0 };
    kept.motion = std::move(motion);
    kept.sampled_to_ms = doc_now + static_cast<double>(count - 1) * step;
    return true;
}

std::vector<Browser::Impl::ActivePlane> Browser::Impl::refresh_planes(Tab const& tab)
{
    struct Candidate {
        dom::Element const* element = nullptr;
        layout::Fragment const* box = nullptr;
        std::vector<css::Animation const*> list;
        KeptPlane kept;
        std::shared_ptr<Bitmap const> canvas = nullptr; // a canvas's bitmap: the candidate is its picture, which stays where it is
    };
    std::vector<Candidate> candidates;
    css::DocumentAnimations* const animations = tab.document ? css::DocumentAnimations::find(*tab.document) : nullptr;
    if (planes_wanted() && animations != nullptr && animations->now && animations->clock_origin && tab.style_set
        && tab.layout.root.style != nullptr && !tab.layout.vertical) {
        static constexpr std::string_view moves[] = { "transform", "translate", "rotate", "scale", "opacity" };
        std::unordered_map<dom::Element const*, std::vector<css::Animation const*>> by_element;
        std::unordered_set<dom::Element const*> refused;
        for (std::shared_ptr<css::Animation> const& animation : animations->animations()) {
            css::KeyframeEffect const* const effect = animation->effect.get();
            if (effect == nullptr || effect->target == nullptr || effect->pseudo != css::PseudoElement::None)
                continue;
            if (!effect->is_current() && !effect->in_effect())
                continue;
            bool only_moves = !effect->target_properties().empty();
            for (std::string const& name : effect->target_properties())
                only_moves = only_moves && std::find(std::begin(moves), std::end(moves), name) != std::end(moves);
            if (!only_moves)
                refused.insert(effect->target);
            else
                by_element[effect->target].push_back(animation.get());
        }
        for (auto& [element, list] : by_element) {
            if (refused.contains(element))
                continue;
            bool const running = std::any_of(list.begin(), list.end(), [](css::Animation const* one) {
                return one->play_state() == css::PlayState::Running && one->effect->is_current();
            });
            if (!running)
                continue;
            layout::Fragment const* const box = fragment_for(tab.layout.root, element);
            if (box == nullptr || box->style == nullptr || box->element != element || !paint::can_paint_plane(*box))
                continue;
            // A box layout turns for a vertical page, one that hides its
            // back, one measured in its content box and one seen in its
            // parent's perspective are painted by their page, as before.
            css::ComputedStyle const& style = *box->style;
            if (style.transforms
                && (style.transforms->frame != 0 || style.transforms->backface_hidden || style.transforms->box == css::TransformBox::ContentBox
                    || style.transforms->box == css::TransformBox::FillBox))
                continue;
            dom::Node const* const above = dom::flat_parent(*element);
            auto const parent = above != nullptr && above->is_element() ? tab.styles.find(static_cast<dom::Element const*>(above)) : tab.styles.end();
            if (parent == tab.styles.end() || parent->second.perspective)
                continue;
            candidates.push_back({ element, box, std::move(list), {} });
        }
    }
    // The page's canvases, each where the page draws it: laid over the page
    // by the window, a new drawing is nothing for the page to paint. (One
    // an animation moves is that animation's box, with its drawing in it;
    // one drawn with its pixels kept sharp is the page's.)
    canvases_in_page = false;
    if (planes_wanted() && tab.layout.root.style != nullptr && !tab.layout.vertical) {
        for (auto const& [element, seen] : tab.canvases) {
            layout::Fragment const* const box = fragment_for(tab.layout.root, element);
            if (box == nullptr || box->element != element || !box->image || box->style == nullptr || box->style->hidden())
                continue; // not shown at all: nothing of it is painted, by anybody
            bool const moved = std::any_of(candidates.begin(), candidates.end(), [element](Candidate const& one) { return one.element == element; });
            if (moved || box->image->bitmap != seen.bitmap || box->image->crisp || seen.bitmap->width() <= 0 || seen.bitmap->height() <= 0) {
                canvases_in_page = true;
                continue;
            }
            candidates.push_back({ element, box, {}, {}, seen.bitmap });
        }
    } else {
        canvases_in_page = !tab.canvases.empty();
    }
    std::sort(candidates.begin(), candidates.end(), [](Candidate const& a, Candidate const& b) { return std::less<>()(a.element, b.element); });

    // Where each will be, worked out again when its animations or its
    // box changed, or what was worked out is about to run out.
    for (auto candidate = candidates.begin(); candidate != candidates.end();) {
        layout::Fragment const& box = *candidate->box;
        KeptPlane& kept = candidate->kept;
        if (auto const was = std::find_if(kept_planes.begin(), kept_planes.end(), [&](KeptPlane const& one) { return one.element == candidate->element; });
            was != kept_planes.end() && was->canvas == candidate->canvas)
            kept = *was;
        kept.element = candidate->element;
        if (candidate->canvas) {
            // Where the page draws it, a little more: the painter says the
            // rectangle itself when it is asked (below).
            layout::Fragment::ImageBox const& image = *box.image;
            float const left = image.drawn ? image.drawn->x : image.x;
            float const top = image.drawn ? image.drawn->y : image.y;
            float const wide = image.drawn ? image.drawn->width : image.width;
            float const tall = image.drawn ? image.drawn->height : image.height;
            int const x0 = static_cast<int>(std::floor(left)) - 1;
            int const y0 = static_cast<int>(std::floor(top)) - 1;
            kept.canvas = candidate->canvas;
            kept.reach = Rect { x0, y0, static_cast<int>(std::ceil(left + wide)) + 1 - x0, static_cast<int>(std::ceil(top + tall)) + 1 - y0 };
            ++candidate;
            continue;
        }
        // The box's corner before any move along the page, which layout
        // makes by moving the box itself.
        css::Matrix4 const matrix = box.style->transforms ? box.style->transforms->matrix(static_cast<double>(box.width), static_cast<double>(box.height))
                                                         : css::Matrix4 {};
        bool const moved = matrix.is_translation_2d();
        double const corner_x = static_cast<double>(box.x) - (moved ? matrix.m[3][0] : 0);
        double const corner_y = static_cast<double>(box.y) - (moved ? matrix.m[3][1] : 0);
        std::optional<Rect> const bounds = paint::plane_bounds(box);
        if (!bounds) {
            candidate = candidates.erase(candidate);
            continue;
        }
        Rect const ink { bounds->x - static_cast<int>(std::floor(box.x)), bounds->y - static_cast<int>(std::floor(box.y)), bounds->width + 1, bounds->height + 1 };
        std::uint64_t key = fold(fold(0x51AB5u, std::round(corner_x * 16)), std::round(corner_y * 16));
        key = fold(fold(fold(key, static_cast<double>(box.width)), static_cast<double>(box.height)), ink);
        for (css::Animation const* one : candidate->list) {
            key = fold(fold(key, one), one->effect.get());
            key = fold(fold(key, one->start_time.value_or(-1e300)), one->hold_time.value_or(-1e300));
            key = fold(fold(key, one->playback_rate), static_cast<std::uint64_t>(one->pending() ? 1 : 0) | static_cast<std::uint64_t>(one->play_state()) << 8);
            css::EffectTiming const& timing = one->effect->timing;
            key = fold(fold(fold(key, timing.delay), timing.end_delay), timing.iterations);
            key = fold(fold(fold(key, timing.duration.value_or(-1)), timing.iteration_start), static_cast<std::uint64_t>(timing.direction));
            key = fold(fold(key, static_cast<std::uint64_t>(one->effect->keyframes().size())), one->effect->keyframes().data());
        }
        bool const stands = kept.motion && kept.motion_key == key && (kept.motion->repeats || *animations->now + 1500 < kept.sampled_to_ms);
        if (!stands) {
            if (!sample_plane(tab, *animations, *candidate->element, box, candidate->list, corner_x, corner_y, ink, kept)) {
                candidate = candidates.erase(candidate);
                continue;
            }
            kept.motion_key = key;
        }
        ++candidate;
    }

    // Which of them nothing paints over. The answer for one stands while
    // the rest of the page does: its styles and tree, what its boxes
    // scroll, and which other boxes are apart.
    std::uint64_t page_state = fold(fold(0x9A6Eu, tab.paint_epoch), tab.paint_clock - tab.plane_stamps);
    // (The tree's changes without those that are only of style: an
    // animation's every frame is one of those, and the stamps above
    // already tell the styles of the rest of the page.)
    page_state = fold(fold(fold(page_state, tab.page_mutations - tab.page_style_mutations), dirty.generation),
        static_cast<double>(tab.layout.page_height));
    page_state = fold(page_state, static_cast<std::uint64_t>(tab.scrolls.size()));
    for (auto const& [element, offset] : tab.scrolls)
        page_state ^= fold(fold(fold(0x5C011u, element), static_cast<double>(offset.x)), static_cast<double>(offset.y));
    std::unordered_set<layout::Fragment const*> all;
    std::unordered_set<Bitmap const*> all_pictures;
    for (Candidate const& candidate : candidates) {
        if (candidate.canvas)
            all_pictures.insert(candidate.canvas.get());
        else
            all.insert(candidate.box);
    }
    for (Candidate& candidate : candidates) {
        KeptPlane& kept = candidate.kept;
        std::uint64_t const key = fold(fold(fold(page_state, kept.reach), candidate.element), candidate.canvas.get());
        if (kept.probe_key == key)
            continue;
        kept.probe_key = key;
        kept.safe = false;
        kept.clip.reset();
        Rect const reach = kept.reach;
        // (A canvas may fill a large screen, and what is painted where it
        // goes is little: the page behind it.)
        if (reach.is_empty() || static_cast<long long>(reach.width) * reach.height > (candidate.canvas ? 16LL : 4LL) * 1024 * 1024)
            continue;
        // The page where the box goes, painted without it: as it stood
        // when the painter came to the box, and when it was done. The
        // same picture twice: nothing that paints after the box paints
        // there. (The other boxes are painted where they are now: one
        // that paints after this one and over it keeps this one in the
        // bands, and the order the rest paint in is noted.)
        Stopwatch const probing(profile.scroll_paint_ms);
        std::unordered_set<layout::Fragment const*> const alone { candidate.box };
        std::unordered_set<Bitmap const*> const picture_alone { candidate.canvas.get() };
        Bitmap probe(reach.width, reach.height, theme.content_background);
        std::optional<Bitmap> under;
        std::vector<paint::ApartBoxes::Reached> reached;
        paint::ApartBoxes apart { candidate.canvas ? nullptr : &alone, &reached, &all, candidate.canvas ? nullptr : candidate.box, &under };
        apart.pictures = candidate.canvas ? &picture_alone : nullptr;
        apart.pictures_noted = &all_pictures;
        apart.watched_picture = candidate.canvas.get();
        paint::paint_page(probe, tab.layout, -static_cast<float>(reach.x), -static_cast<float>(reach.y), &tab.backgrounds, &tab.scrolls,
            nullptr, &tab.shown_apart, paint::FixedBoxes::Without, &apart);
        auto const found = std::find_if(reached.begin(), reached.end(), [&](paint::ApartBoxes::Reached const& one) {
            return candidate.canvas ? one.picture == candidate.canvas.get() : one.box == candidate.box;
        });
        if (found != reached.end() && !found->rounded && under && under->pixels() == probe.pixels()) {
            kept.safe = true;
            if (found->clip)
                kept.clip = Rect { found->clip->x + reach.x, found->clip->y + reach.y, found->clip->width, found->clip->height };
            if (candidate.canvas) {
                // Its one place: from the drawing's own pixels to the
                // rectangle the page scales it into, cut to that rectangle.
                Rect const drawn { found->drawn.x + reach.x, found->drawn.y + reach.y, found->drawn.width, found->drawn.height };
                int const wide = candidate.canvas->width();
                int const tall = candidate.canvas->height();
                if (drawn.is_empty()) {
                    kept.safe = false;
                } else {
                    auto place = std::make_shared<PlaneMotion>();
                    place->step_ms = 1;
                    place->to_page.push_back({ static_cast<double>(drawn.width) / wide, 0, static_cast<double>(drawn.x), 0,
                        static_cast<double>(drawn.height) / tall, static_cast<double>(drawn.y), 0, 0, 1 });
                    place->opacity.push_back(1);
                    kept.motion = std::move(place);
                    kept.solid_edges = drawn.width != wide || drawn.height != tall;
                    if (kept.clip) {
                        int const x0 = std::max(kept.clip->x, drawn.x);
                        int const y0 = std::max(kept.clip->y, drawn.y);
                        kept.clip = Rect { x0, y0, std::max(0, std::min(kept.clip->right(), drawn.right()) - x0),
                            std::max(0, std::min(kept.clip->bottom(), drawn.bottom()) - y0) };
                    } else {
                        kept.clip = drawn;
                    }
                    kept.offset_x = 0;
                    kept.offset_y = 0;
                }
            }
        }
        for (std::size_t i = 0; i < reached.size(); ++i) {
            for (Candidate& other : candidates) {
                if (reached[i].picture != nullptr ? other.canvas.get() == reached[i].picture : (!other.canvas && other.box == reached[i].box))
                    other.kept.order = i;
            }
        }
        ++profile.plane_probes;
    }

    // What stands is kept for the next painting, and those apart said.
    std::vector<KeptPlane> next;
    next.reserve(candidates.size());
    for (Candidate& candidate : candidates)
        next.push_back(std::move(candidate.kept));
    kept_planes = std::move(next);
    std::vector<ActivePlane> apart_now;
    Tab& mine = const_cast<Tab&>(tab);
    mine.plane_elements.clear();
    std::uint64_t folded = 0;
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        if (!kept_planes[i].safe) {
            canvases_in_page = canvases_in_page || candidates[i].canvas != nullptr;
            continue;
        }
        apart_now.push_back({ &kept_planes[i], candidates[i].box });
        // (A canvas's own stamps — its style changed — are the page's to
        // look at again: where it is drawn may have moved.)
        if (!candidates[i].canvas)
            mine.plane_elements.insert(candidates[i].element);
    }
    std::stable_sort(apart_now.begin(), apart_now.end(), [](ActivePlane const& a, ActivePlane const& b) { return a.kept->order < b.kept->order; });
    for (ActivePlane const& one : apart_now)
        folded = fold(folded + 1, one.kept->element);
    planes_fold = folded;
    return apart_now;
}

std::vector<Browser::Impl::ActiveScroller> Browser::Impl::refresh_scrollers(Tab const& tab, std::vector<ActivePlane> const& planes, double now_ms)
{
    struct Candidate {
        ActiveScroller found;
        KeptScroller kept;
    };
    std::vector<Candidate> candidates;
    if (planes_wanted() && tab.layout.root.style != nullptr && !tab.layout.vertical) {
        dom::Element const* const root = tab.layout.root.element;
        auto const holds = [](dom::Element const* outer, dom::Element const* inner) {
            for (dom::Node const* node = inner; node != nullptr; node = dom::flat_parent(*node)) {
                if (node == outer)
                    return true;
            }
            return false;
        };
        std::function<void(layout::Fragment const&)> walk = [&](layout::Fragment const& box) {
            if (candidates.size() >= 8)
                return;
            bool const scrolls = box.element != nullptr && box.element != root && box.element->parent() != root && layout::is_scroll_container(box)
                && reader_can_scroll(box) && (box.scroll_extent_y() > 0 || box.scroll_extent_x() > 0);
            if (!scrolls) {
                for (layout::Fragment const& child : box.children)
                    walk(child);
                return;
            }
            // What is inside a box that scrolls goes with it, another
            // box that scrolls included: nothing in it is looked at.
            layout::ScrollOffset const at = layout::scroll_of(box, &tab.scrolls);
            Rect const port = paint::scrollport_of(box);
            int const offset = static_cast<int>(std::lround(at.y));
            int const most = static_cast<int>(std::lround(box.scroll_range_y));
            int const across = static_cast<int>(std::lround(at.x));
            int const most_across = std::max(0, static_cast<int>(std::lround(box.scroll_range_x)));
            bool const down_alone = std::abs(at.y - static_cast<float>(offset)) < 0.01f && std::abs(at.x - static_cast<float>(across)) < 0.01f
                && most > 0 && box.scroll_least_x >= 0 && box.scroll_least_y >= 0 && !port.is_empty() && port.height + most <= 32768 && port.width + most_across <= 8192;
            bool with_a_plane = false;
            for (ActivePlane const& plane : planes)
                with_a_plane = with_a_plane || holds(box.element, plane.kept->element) || holds(plane.kept->element, box.element);
            if (!down_alone || with_a_plane || !paint::can_scroll_apart(box)) {
                static bool const traced = [] { char const* const asked = std::getenv("SASHFOLD_TRACE_FRAMES"); return asked && *asked && *asked != '0'; }();
                if (traced)
                    std::cerr << "scroller: " + trace_stamp() + "not a candidate: "
                            + (!down_alone ? "it does not scroll down the page, by whole pixels, within what is kept of a box" : with_a_plane ? "a box an animation moves is with it" : "its contents do not move as one with it")
                            + "\n";
                return;
            }
            ActiveScroller found;
            found.box = &box;
            found.port = port;
            found.origin_x = port.x - across;
            found.origin_y = port.y - offset;
            found.offset_x = across;
            found.offset_y = offset;
            found.max_x = most_across;
            found.max_y = most;
            found.holds_push = holds_push(box);
            found.rows = port.height + most;
            found.columns = port.width + most_across;
            candidates.push_back({ found, {} });
        };
        walk(tab.layout.root);
    }

    // Whether each can be. The answer for a box that is apart stands
    // while the page's bands around it do (what is inside it is not in
    // them, and how far it is scrolled changes nothing of how the two
    // ways compare); for one that is not, it is asked again when the
    // page has changed, a second at the soonest.
    std::uint64_t page_state = fold(fold(0x5C2011u, tab.paint_epoch), tab.paint_clock - tab.plane_stamps);
    page_state = fold(fold(fold(page_state, tab.page_mutations - tab.page_style_mutations), dirty.generation),
        static_cast<double>(tab.layout.page_height));
    page_state = fold(page_state, planes_fold);
    std::unordered_set<layout::Fragment const*> plane_boxes;
    for (ActivePlane const& plane : planes) {
        if (!plane.kept->canvas) // (a canvas is painted where it is, in what is asked here)
            plane_boxes.insert(plane.box);
    }
    for (Candidate& candidate : candidates) {
        ActiveScroller const& found = candidate.found;
        KeptScroller& kept = candidate.kept;
        if (auto const was = std::find_if(kept_scrollers.begin(), kept_scrollers.end(),
                [&](KeptScroller const& one) { return one.element == found.box->element; });
            was != kept_scrollers.end())
            kept = std::move(*was);
        kept.element = found.box->element;
        if (kept.number == 0)
            kept.number = ++scrollers_numbered;
        Rect const port = found.port;
        std::uint64_t const shape = fold(fold(fold(0x5A9Eu, Rect { port.x, 0, port.width, port.height }), kept.element),
            static_cast<std::uint64_t>(found.rows) << 32 | static_cast<std::uint32_t>(found.columns));
        bool const again = kept.probe_shape != shape
            || (kept.apart ? kept.around_now != kept.around_probed : kept.probe_state != page_state && now_ms - kept.probed_at_ms >= 1000);
        if (!again)
            continue;
        {
            static bool const traced = [] { char const* const asked = std::getenv("SASHFOLD_TRACE_FRAMES"); return asked && *asked && *asked != '0'; }();
            if (traced)
                std::cerr << "scroller: " + trace_stamp() + "asked, as "
                        + (kept.probe_shape != shape ? "its shape is new" : kept.apart ? "the page around it was painted anew" : "the page has changed")
                        + "\n";
        }
        kept.probe_shape = shape;
        kept.probe_state = page_state;
        kept.around_probed = kept.around_now;
        kept.probed_at_ms = now_ms;
        kept.apart = false;
        kept.clip.reset();
        if (static_cast<long long>(port.width) * port.height > 4LL * 1024 * 1024)
            continue;
        Stopwatch const probing(profile.scroll_paint_ms);
        ++profile.plane_probes;
        // The page without the contents first: whether the painter comes
        // to them, and through what, which is asked before anything
        // else is painted.
        std::unordered_set<layout::Fragment const*> const alone { found.box };
        std::vector<paint::ApartBoxes::Reached> reached;
        paint::ApartBoxes const without { planes.empty() ? nullptr : &plane_boxes, &reached, nullptr, nullptr, nullptr, &alone };
        Bitmap parts(port.width, port.height, theme.content_background);
        paint::paint_page(parts, tab.layout, -static_cast<float>(port.x), -static_cast<float>(port.y), &tab.backgrounds, &tab.scrolls, nullptr,
            &tab.shown_apart, paint::FixedBoxes::Without, &without);
        auto const came = std::find_if(reached.begin(), reached.end(), [&](paint::ApartBoxes::Reached const& one) { return one.box == found.box; });
        bool const reaches = came != reached.end() && !came->rounded;
        std::shared_ptr<Bitmap> const contents
            = reaches ? paint::paint_scroller_contents(tab.layout, *found.box, port, &tab.backgrounds, &tab.scrolls) : nullptr;
        static bool const traced = [] { char const* const asked = std::getenv("SASHFOLD_TRACE_FRAMES"); return asked && *asked && *asked != '0'; }();
        if (!reaches || !contents) {
            if (traced)
                std::cerr << "scroller: " + trace_stamp() + "not apart: "
                        + (came == reached.end() ? "the painter did not come to its contents" : came->rounded ? "a rounded clip holds it" : "its contents could not be painted")
                        + "\n";
            continue;
        }
        paint::ApartBoxes const as_ever { planes.empty() ? nullptr : &plane_boxes, nullptr, nullptr, nullptr, nullptr, nullptr };
        Bitmap whole(port.width, port.height, theme.content_background);
        paint::paint_page(whole, tab.layout, -static_cast<float>(port.x), -static_cast<float>(port.y), &tab.backgrounds, &tab.scrolls, nullptr,
            &tab.shown_apart, paint::FixedBoxes::Without, &as_ever);
        parts.set_clip(came->clip);
        parts.draw(*contents, 0, 0);
        {
            ShownScroller bar;
            bar.offset_y = found.offset_y;
            bar.max_y = found.max_y;
            bar.offset_x = found.offset_x;
            bar.max_x = found.max_x;
            say_bar(bar, kept, *found.box);
            draw_bar(parts, bar, -port.x, -port.y, found.offset_y);
        }
        parts.set_clip(std::nullopt);
        int furthest = 0;
        PixelView const a = whole.pixels();
        PixelView const b = parts.pixels();
        for (std::size_t i = 0; i < a.size() && furthest <= 2; ++i)
            furthest = std::max(furthest, std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i])));
        if (traced) {
            std::string where;
            for (std::size_t i = 0; i < a.size() && furthest > 2; ++i) {
                if (std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i])) > 2) {
                    std::size_t const pixel = i / 4;
                    where = ", first at " + std::to_string(pixel % static_cast<std::size_t>(port.width)) + ","
                        + std::to_string(pixel / static_cast<std::size_t>(port.width)) + " (" + std::to_string(a[i]) + " painted, " + std::to_string(b[i])
                        + " laid over)";
                    break;
                }
            }
            std::cerr << "scroller: " + trace_stamp() + (furthest > 2 ? "not apart: its contents laid over the page are not the page painted" : "apart") + ", "
                    + std::to_string(port.width) + "x" + std::to_string(port.height) + " at " + std::to_string(port.x) + "," + std::to_string(port.y) + where + "\n";
        }
        if (furthest > 2)
            continue;
        kept.apart = true;
        if (came->clip)
            kept.clip = Rect { came->clip->x + port.x, came->clip->y + port.y, came->clip->width, came->clip->height };
    }

    std::vector<KeptScroller> next;
    next.reserve(candidates.size());
    for (Candidate& candidate : candidates)
        next.push_back(std::move(candidate.kept));
    kept_scrollers = std::move(next);
    std::vector<ActiveScroller> apart_now;
    std::uint64_t folded = 0;
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        if (!kept_scrollers[i].apart)
            continue;
        candidates[i].found.kept = &kept_scrollers[i];
        apart_now.push_back(candidates[i].found);
        folded = fold(folded + 1, kept_scrollers[i].element);
    }
    scrollers_fold = folded;
    return apart_now;
}

void Browser::Impl::paint_banded(Tab const& tab, Bitmap& content, int band_width, int view_height, int reach, double now_ms,
    std::vector<ActivePlane> const& planes, std::vector<ActiveScroller> const& scrollers, gpu::raster::PagePainter* on_gpu, bool together)
{
    auto const band_of = [](int row) { return row >= 0 ? row / tall_band_rows : -((-row + tall_band_rows - 1) / tall_band_rows); };
    std::uint64_t const epoch = tall_epoch(tab);
    if (band_width != tall_width) {
        tall_bands.clear();
        tall_width = band_width;
    }
    int const above = std::clamp(tab.scroll_y, 0, 2 * view_height);
    int const below = std::clamp(reach - tab.scroll_y, 0, 4 * view_height);
    int const first = band_of(tab.scroll_y - above);
    int const last = band_of(tab.scroll_y + view_height + below - 1);
    int const view_first = band_of(tab.scroll_y);
    int const view_last = band_of(tab.scroll_y + std::max(1, view_height) - 1);
    std::erase_if(tall_bands, [&](auto const& entry) { return entry.first < first || entry.first > last; });
    refresh_sticky_apart(tab);
    // The boxes shown apart: left out of the bands, each with a number
    // of its own that moves when its style does in more than what the
    // compositor moves it by.
    std::unordered_set<layout::Fragment const*> apart_boxes;
    std::unordered_map<layout::Fragment const*, std::uint64_t> plane_seeds;
    std::unordered_set<Bitmap const*> apart_pictures; // and the canvases laid over the bands
    for (ActivePlane const& one : planes) {
        static constexpr std::string_view moved_by[] = { "transforms", "opacity" };
        KeptPlane& kept = *one.kept;
        if (kept.canvas) {
            apart_pictures.insert(kept.canvas.get());
            continue;
        }
        if (!kept.style_seen || css::first_style_difference_beyond(*kept.style_seen, *one.box->style, moved_by)) {
            ++kept.seed;
            kept.style_seen = std::make_shared<css::ComputedStyle const>(*one.box->style);
        }
        apart_boxes.insert(one.box);
        plane_seeds.emplace(one.box, kept.seed);
    }
    // And the boxes whose contents are shown apart: the contents in
    // bands of their own, counted from where they begin, and the box's
    // own number in the page's bands marked with how far it is
    // scrolled (its bars are painted there).
    std::unordered_set<layout::Fragment const*> apart_scrollers;
    std::unordered_map<layout::Fragment const*, paint::ScrollerBands> scroller_asks;
    for (ActiveScroller const& one : scrollers) {
        auto const stamped = tab.paint_stamps.find(one.kept->element);
        paint::ScrollerBands asked;
        asked.seed = fold(fold(0x5EEDu, stamped == tab.paint_stamps.end() ? 0 : stamped->second), one.box->style);
        // (Nothing the page's bands hold of the box moves with its
        // scrolling: its bars are the window's to draw.)
        asked.mark = 0;
        asked.origin_x = static_cast<float>(one.origin_x);
        asked.origin_y = static_cast<float>(one.origin_y);
        asked.first_band = 0;
        asked.band_count = (one.rows + tall_band_rows - 1) / tall_band_rows;
        apart_scrollers.insert(one.box);
        scroller_asks.emplace(one.box, asked);
    }
    paint::ApartBoxes const planes_apart = [&] {
        paint::ApartBoxes apart { &apart_boxes, nullptr, nullptr, nullptr, nullptr, &apart_scrollers };
        apart.pictures = &apart_pictures;
        return apart;
    }();
    paint::ApartBoxes const* const left_out = planes.empty() && scrollers.empty() ? nullptr : &planes_apart;
    paint::BandSignatures const signed_now = [&] {
        Stopwatch const signing(profile.band_sign_ms);
        return paint::band_signatures(tab.layout, tall_band_rows, first, last - first + 1, tab.paint_stamps, sticky_apart, caret_shown(),
            static_cast<float>(tab.scroll_y), planes.empty() ? nullptr : &plane_seeds, scrollers.empty() ? nullptr : &scroller_asks);
    }();
    tall_apart_signature = signed_now.apart;
    auto const signature_of = [&](int index) { return signed_now.bands[static_cast<std::size_t>(index - first)]; };
    // Paints the bands from..to (inclusive) at once, in one walk of the
    // boxes; the pictures noted when asked (in the view's coordinates).
    auto const paint_bands = [&](int from, int to, bool note_pictures) {
        int const top = from * tall_band_rows;
        int const rows = (to - from + 1) * tall_band_rows;
        // SASHFOLD_TRACE_FRAMES: each run of bands painted, why its
        // first band was behind, and what it cost.
        static bool const traced = [] { char const* const asked = std::getenv("SASHFOLD_TRACE_FRAMES"); return asked && *asked && *asked != '0'; }();
        std::optional<std::chrono::steady_clock::time_point> const began
            = traced ? std::optional(std::chrono::steady_clock::now()) : std::nullopt;
        std::string why;
        if (traced) {
            auto const found = tall_bands.find(from);
            why = found == tall_bands.end()                       ? "new"
                : found->second.epoch != epoch                    ? "epoch"
                : found->second.signature != signature_of(from) ? "signature"
                                                                : "old";
        }
        auto const said = [&] {
            if (!began)
                return;
            std::cerr << "bands: " + trace_stamp() + std::to_string(from) + ".." + std::to_string(to) + " (rows " + std::to_string(top) + ", view "
                    + std::to_string(view_first) + ".." + std::to_string(view_last) + "), " + why + ", "
                    + std::to_string(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - *began).count()) + " ms\n";
        };
        if (on_gpu != nullptr) {
            auto const recording = std::make_shared<gpu::raster::Recording const>(
                paint::record_page(band_width, rows, std::nullopt, tab.layout, 0, -static_cast<float>(top), &tab.backgrounds, &tab.scrolls, nullptr,
                    &tab.shown_apart, paint::FixedBoxes::Without, left_out),
                theme.content_background);
            for (int index = from; index <= to; ++index) {
                Rect const part { 0, (index - from) * tall_band_rows, band_width, tall_band_rows };
                BandPicture band;
                // (One the GPU would not draw is the processor's.)
                auto drawn = std::make_shared<gpu::raster::DrawnPicture const>(recording, part, on_gpu->draw(recording->list(), part));
                if (drawn->on_gpu())
                    band.drawn = std::move(drawn);
                else
                    band.bitmap = drawn->software();
                tall_bands[index] = TallBand { std::move(band), epoch, signature_of(index), now_ms };
            }
            said();
            return;
        }
        Bitmap region(band_width, rows, theme.content_background);
        std::vector<paint::PaintedPicture> pictures;
        paint::paint_page(region, tab.layout, 0, -static_cast<float>(top), &tab.backgrounds, &tab.scrolls,
            note_pictures ? &pictures : nullptr, &tab.shown_apart, paint::FixedBoxes::Without, left_out);
        if (note_pictures) {
            for (paint::PaintedPicture placed : pictures) {
                placed.rect.y += top - tab.scroll_y;
                placed.drawn.y += top - tab.scroll_y;
                active_tab()->painted_pictures.push_back(placed);
            }
        }
        for (int index = from; index <= to; ++index) {
            std::shared_ptr<Bitmap> band = bitmap_to_show(band_width, tall_band_rows, std::nullopt); // (the blit covers it)
            band->blit(region, 0, -(index - from) * tall_band_rows);
            tall_bands[index] = TallBand { BandPicture { std::move(band), nullptr }, epoch, signature_of(index), now_ms };
        }
        said();
    };
    // (A canvas laid over the page is no video here: nothing of it is in the bands.)
    bool const with_videos = !tab.video_pipelines.empty() || !tab.shown_apart.empty()
        || std::any_of(tab.videos_seen.begin(), tab.videos_seen.end(), [&tab](auto const& seen) { return !tab.canvases_apart.contains(seen.first); });
    bool view_current = !with_videos;
    for (int index = view_first; view_current && index <= view_last; ++index) {
        auto const found = tall_bands.find(index);
        view_current = found != tall_bands.end() && found->second.epoch == epoch && found->second.signature == signature_of(index)
            && now_ms - found->second.painted_at < tall_band_trust_ms;
    }
    if (!view_current && with_videos) {
        paint_bands(view_first, view_last, true);
        ++profile.view_band_paints;
    } else if (!view_current) {
        // The view's bands behind, in runs: what is damaged and no more.
        for (int index = view_first; index <= view_last; ++index) {
            auto const found = tall_bands.find(index);
            bool const stale = found == tall_bands.end() || found->second.epoch != epoch || found->second.signature != signature_of(index)
                || now_ms - found->second.painted_at >= tall_band_trust_ms;
            if (!stale)
                continue;
            int to = index;
            while (to + 1 <= view_last) {
                auto const next = tall_bands.find(to + 1);
                if (next != tall_bands.end() && next->second.epoch == epoch && next->second.signature == signature_of(to + 1)
                    && now_ms - next->second.painted_at < tall_band_trust_ms)
                    break;
                ++to;
            }
            paint_bands(index, to, false);
            ++profile.view_band_paints;
            index = to;
        }
    } else {
        ++profile.view_band_reuses;
    }
    // (`together`: the view is put together here, in `content`. Where the
    // page is said in its parts it is not: the window lays the parts itself.)
    for (int index = view_first; together && index <= view_last; ++index)
        content.blit(*tall_bands[index].picture.pixels(), 0, index * tall_band_rows - tab.scroll_y);
    // SASHFOLD_CHECK_PAINT: a view shown from kept bands against the
    // view painted now; any pixel apart is a change nothing said.
    static bool const checked = [] { char const* const value = std::getenv("SASHFOLD_CHECK_PAINT"); return value && *value && *value != '0'; }();
    if (checked && view_current && together) {
        Bitmap fresh(content.width(), content.height(), theme.content_background);
        paint::paint_page(fresh, tab.layout, 0, -static_cast<float>(tab.scroll_y), &tab.backgrounds, &tab.scrolls, nullptr,
            &tab.shown_apart, paint::FixedBoxes::Without, left_out);
        std::size_t apart = 0;
        int first_x = -1;
        int first_y = -1;
        for (int y = 0; y < fresh.height(); ++y) {
            for (int x = 0; x < fresh.width(); ++x) {
                if (fresh.pixel(x, y) != content.pixel(x, y)) {
                    ++apart;
                    if (first_y < 0) {
                        first_x = x;
                        first_y = y;
                    }
                }
            }
        }
        if (apart > 0) {
            Color const was = content.pixel(first_x, first_y);
            Color const now = fresh.pixel(first_x, first_y);
            std::cerr << "paint check: " << apart << " pixels of the kept view differ from a fresh paint, the first at " << first_x << "," << first_y
                      << " (scrolled to " << tab.scroll_y << "): kept " << int(was.r) << "," << int(was.g) << "," << int(was.b) << "," << int(was.a)
                      << " fresh " << int(now.r) << "," << int(now.g) << "," << int(now.b) << "," << int(now.a) << "\n";
            // The first few apart, each where it is, once a run.
            static int told = 0;
            if (told++ == 0) {
                int listed = 0;
                for (int y = 0; y < fresh.height() && listed < 24; ++y) {
                    for (int x = 0; x < fresh.width() && listed < 24; ++x) {
                        if (fresh.pixel(x, y) != content.pixel(x, y)) {
                            ++listed;
                            std::cerr << "  " << x << "," << y << " kept " << int(content.pixel(x, y).r) << " fresh " << int(fresh.pixel(x, y).r) << "\n";
                        }
                    }
                }
            }
        }
    }
    // And on the GPU: each band of the view, as the GPU holds it, against
    // the band painted now by the processor, a level or two apart as
    // the two players round (gpu::raster::Rasterizer).
    if (checked && on_gpu != nullptr) {
        for (int index = view_first; index <= view_last; ++index) {
            BandPicture const& band = tall_bands[index].picture;
            Bitmap held(1, 1);
            if (!band.drawn || !band.drawn->on_gpu() || !on_gpu->read_back(*band.drawn->on_gpu(), held))
                continue;
            Bitmap fresh(band_width, tall_band_rows, theme.content_background);
            paint::paint_page(fresh, tab.layout, 0, -static_cast<float>(index * tall_band_rows), &tab.backgrounds, &tab.scrolls, nullptr,
                &tab.shown_apart, paint::FixedBoxes::Without, left_out);
            if (held.width() != fresh.width() || held.height() != fresh.height()) {
                std::cerr << "paint check: the GPU's band " << index << " is " << held.width() << "x" << held.height() << ", not " << fresh.width()
                          << "x" << fresh.height() << "\n";
                continue;
            }
            PixelView const p = fresh.pixels();
            PixelView const q = held.pixels();
            std::size_t apart = 0;
            std::size_t first_apart = 0;
            for (std::size_t i = 0; i < p.size(); i += 4) {
                unsigned const a = p[i + 3];
                int worst = std::abs(static_cast<int>(a) - static_cast<int>(q[i + 3]));
                for (std::size_t c = 0; c < 3; ++c)
                    worst = std::max(worst, std::abs(static_cast<int>((p[i + c] * a + 127u) / 255u) - static_cast<int>(q[i + c])));
                if (worst > 2 && apart++ == 0)
                    first_apart = i / 4;
            }
            if (apart > 0)
                std::cerr << "paint check: " << apart << " pixels of the GPU's band " << index << " differ from a fresh paint, the first at "
                          << first_apart % static_cast<std::size_t>(band_width) << "," << index * tall_band_rows + static_cast<int>(first_apart / static_cast<std::size_t>(band_width))
                          << " (scrolled to " << tab.scroll_y << ")\n";
            // (How many were checked, now and then, so a check that ran
            // and found nothing is told from one that did not run.)
            static std::uint64_t checks = 0;
            if (++checks % 100 == 1)
                std::cerr << "paint check: " << checks << " bands of the GPU checked\n";
        }
    }
    // The rest, nearest the view first, in runs of up to four bands,
    // for as long as the budget lasts — a turn that painted the view
    // paints one run at most.
    Stopwatch const painting_apart(profile.scroll_paint_ms);
    auto const started = std::chrono::steady_clock::now();
    auto const behind = [&](int index) {
        auto const found = tall_bands.find(index);
        return found == tall_bands.end() || found->second.epoch != epoch || found->second.signature != signature_of(index);
    };
    tall_pending = false;
    int runs = 0;
    for (int distance = 1; distance <= std::max(view_first - first, last - view_last); ++distance) {
        for (int const index : { view_last + distance, view_first - distance }) {
            if (index < first || index > last || !behind(index))
                continue;
            double const spent = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
            if ((runs > 0 && (spent >= 6 || !view_current)) || runs >= 4) {
                tall_pending = true;
                continue;
            }
            // A run away from the view: this band and its behind
            // neighbors further out.
            int from = index;
            int to = index;
            if (index > view_last) {
                while (to + 1 <= last && to - from < 3 && behind(to + 1))
                    ++to;
            } else {
                while (from - 1 >= first && to - from < 3 && behind(from - 1))
                    --from;
            }
            paint_bands(from, to, false);
            ++profile.scroll_strip_paints;
            ++runs;
        }
    }
    // The boxes that scroll with their contents apart: the contents'
    // bands near the scrollport, each painted when what it shows
    // changed — scrolling the box changes none — then laid into the
    // page's own picture where the box is scrolled to, and said for
    // the window.
    painted_scrollers.clear();
    for (ActiveScroller const& one : scrollers) {
        KeptScroller& kept = *one.kept;
        auto const signs = signed_now.scrollers.find(one.box);
        if (signs == signed_now.scrollers.end())
            continue;
        if (kept.width != one.columns) {
            kept.bands.clear();
            kept.width = one.columns;
        }
        // What the page painted around the box, for whether it can
        // still be shown apart (refresh_scrollers): the page's bands the
        // scrollport lies in, when all of them were signed.
        {
            int const band_first = band_of(one.port.y);
            int const band_last = band_of(one.port.bottom() - 1);
            if (band_first >= first && band_last <= last) {
                std::uint64_t around = 0xA20DDu;
                for (int index = band_first; index <= band_last; ++index)
                    around = fold(around, signature_of(index));
                kept.around_now = around;
            }
        }
        int const total = static_cast<int>(signs->second.size());
        // What the window may come to show while the page is busy: the
        // contents some way to either side of what is in sight. What is
        // in sight is painted now; the rest nearest first, so many at a
        // painting, and what is left at the paintings after.
        int const ahead = std::clamp(4 * one.port.height, 1024, 4096);
        int const near_first = std::max(0, one.offset_y - ahead) / tall_band_rows;
        int const near_last = std::min(total - 1, (one.offset_y + one.port.height + ahead - 1) / tall_band_rows);
        int const seen_first = one.offset_y / tall_band_rows;
        int const seen_last = std::min(total - 1, (one.offset_y + one.port.height - 1) / tall_band_rows);
        // A band that no longer shows the contents is let go wherever it
        // is; those far from the scrollport when there are many.
        std::erase_if(kept.bands, [&](auto const& entry) {
            return entry.first >= total || entry.second.epoch != epoch
                || entry.second.signature != signs->second[static_cast<std::size_t>(entry.first)] || entry.first < near_first - 16
                || entry.first > near_last + 16;
        });
        std::vector<int> wanted;
        for (int index = near_first; index <= near_last; ++index) {
            if (!kept.bands.contains(index))
                wanted.push_back(index);
        }
        auto const away = [&](int index) { return index < seen_first ? seen_first - index : index > seen_last ? index - seen_last : 0; };
        std::stable_sort(wanted.begin(), wanted.end(), [&](int a, int b) { return away(a) < away(b); });
        int beyond_sight = 0;
        for (int const index : wanted) {
            if (away(index) > 0 && ++beyond_sight > 12)
                break;
            Rect const area { one.origin_x, one.origin_y + index * tall_band_rows, one.columns, tall_band_rows };
            if (std::shared_ptr<Bitmap const> picture = to_show(paint::paint_scroller_contents(tab.layout, *one.box, area, &tab.backgrounds, &tab.scrolls))) {
                kept.bands[index] = TallBand { BandPicture { std::move(picture), nullptr }, epoch, signs->second[static_cast<std::size_t>(index)], now_ms };
                ++profile.plane_paints;
            }
        }
        Rect const through = kept.clip.value_or(one.port);
        std::optional<Rect> const held = content.clip();
        content.set_clip(Rect { through.x, through.y - tab.scroll_y, through.width, through.height });
        ShownScroller shown;
        shown.key = kept.number;
        shown.port = one.port;
        shown.clip = kept.clip;
        shown.content_x = one.origin_x;
        shown.offset_y = one.offset_y;
        shown.max_y = one.max_y;
        shown.offset_x = one.offset_x;
        shown.max_x = one.max_x;
        shown.holds_push = one.holds_push;
        for (auto const& [index, band] : kept.bands) {
            if (together)
                content.draw(*band.picture.bitmap, one.origin_x, one.origin_y + index * tall_band_rows - tab.scroll_y);
            shown.bands.emplace_back(index * tall_band_rows, band.picture.bitmap);
        }
        say_bar(shown, kept, *one.box);
        if (together)
            draw_bar(content, shown, 0, -tab.scroll_y, one.offset_y);
        content.set_clip(held);
        painted_scrollers.push_back(std::move(shown));
    }
    // The boxes shown apart: each one's picture, painted when what it
    // shows changed — its motion changes nothing of it — then drawn
    // into the page's own picture where the page's frame has it, and
    // said for the window with where it will be.
    painted_planes.clear();
    for (ActivePlane const& one : planes) {
        KeptPlane& kept = *one.kept;
        auto const signature = signed_now.planes.find(one.box);
        std::uint64_t const now_signed = signature == signed_now.planes.end() ? 0 : signature->second;
        if (kept.canvas) {
            // A canvas: its drawing as it stands, copied when it is another.
            auto const seen = tab.canvases.find(kept.element);
            if (seen == tab.canvases.end() || seen->second.bitmap != kept.canvas)
                continue;
            if (!kept.picture || kept.canvas_frames != seen->second.frames) {
                kept.picture = canvas_picture(*kept.canvas);
                kept.canvas_frames = seen->second.frames;
            }
        } else if (!kept.picture || kept.signature != now_signed || kept.epoch != epoch) {
            kept.picture.reset();
            if (std::optional<paint::PaintedPlane> const plane = paint::paint_plane(tab.layout, *one.box, &tab.backgrounds, &tab.scrolls)) {
                kept.picture = to_show(plane->picture);
                kept.offset_x = static_cast<double>(plane->x) - static_cast<double>(one.box->x);
                kept.offset_y = static_cast<double>(plane->y) - static_cast<double>(one.box->y);
                ++profile.plane_paints;
            }
            kept.signature = now_signed;
            kept.epoch = epoch;
        }
        if (!kept.picture || !kept.motion)
            continue;
        std::array<double, 9> to_page {};
        float opacity = 1;
        if (together && plane_at(*kept.motion, planes_frame_ms, to_page, opacity)) {
            std::optional<Rect> const held = content.clip();
            if (kept.clip)
                content.set_clip(Rect { kept.clip->x, kept.clip->y - tab.scroll_y, kept.clip->width, kept.clip->height });
            content.draw_transformed(*kept.picture,
                planes_joined(plane_moved(0, -static_cast<double>(tab.scroll_y)), planes_joined(to_page, plane_moved(kept.offset_x, kept.offset_y))),
                opacity, kept.solid_edges);
            content.set_clip(held);
        }
        painted_planes.push_back({ kept.picture, kept.offset_x, kept.offset_y, kept.motion, kept.clip, kept.solid_edges });
    }
    if (!painted_planes.empty())
        ++profile.paints_with_planes;
}

std::shared_ptr<Bitmap const> Browser::Impl::canvas_picture(Bitmap const& now)
{
    if (now.pixels().size() <= small_picture_bytes || !engine_self || !engine_self->threaded)
        return std::make_shared<Bitmap const>(now);
    std::shared_ptr<Bitmap> const in_block = bitmap_to_show(now.width(), now.height(), std::nullopt);
    std::ranges::copy(now.pixels(), in_block->writable_pixels().begin());
    return in_block;
}

void Browser::Impl::refresh_plane_pictures()
{
    plane_pictures_dirty = false;
    Tab const* const tab = active_tab();
    if (!tab || !painted_scroll || tab->canvases_apart.empty())
        return;
    bool another = false;
    for (KeptPlane& kept : kept_planes) {
        if (!kept.canvas || !kept.picture || !tab->canvases_apart.contains(kept.element))
            continue;
        auto const seen = tab->canvases.find(kept.element);
        if (seen == tab->canvases.end() || seen->second.bitmap != kept.canvas || seen->second.frames == kept.canvas_frames)
            continue;
        kept.picture = canvas_picture(*kept.canvas);
        kept.canvas_frames = seen->second.frames;
        for (ShownPlane& shown : painted_planes) {
            if (shown.motion == kept.motion)
                shown.picture = kept.picture;
        }
        another = true;
    }
    if (!another)
        return;
    // The page's parts as they were last painted, with the new drawing:
    // nothing else of them is another.
    auto with_it = std::make_shared<ScrollPicture>(*painted_scroll);
    with_it->planes = painted_planes;
    painted_scroll = std::move(with_it);
    ++profile.canvas_frames_apart;
}

void Browser::Impl::add_page_layers(ChromeLayout const& c, Tab const* const tab)
{
    if (c.content.is_empty())
        return;
    auto const add = [&](std::shared_ptr<Bitmap const> picture, int x, int y, bool blend) {
        gpu::Layer layer;
        layer.picture = std::move(picture);
        layer.x = x;
        layer.y = y;
        layer.clip = c.content;
        layer.blend = blend;
        plan.layers.push_back(std::move(layer));
    };
    gpu::Layer under;
    under.clip = c.content;
    under.color = theme.content_background;
    plan.layers.push_back(under);
    if (!tab || !tab->engine)
        return;
    std::optional<int> const moved_to = scrolled_to();
    bool const no_patches = (!shown_patches || shown_patches->empty()) && tab->frame_places.empty();
    // The time the page's planes are shown at in this frame, whichever
    // way the page is drawn (one drawn as one picture has them in it).
    std::optional<double> const planes_at = planes_time();
    planes_shown_at = planes_at;
    if (moved_to || (shown_scroll && shown_scroll->in_parts && !shown_scroll->bands.empty() && scroll_current && no_patches)) {
        // The page's bands where the page stands — or, while its
        // thread has not caught up with the wheel, where the wheel has
        // taken it — under what it painted over them, its fixed boxes
        // and the scroll bar's thumb: the bands the GPU already holds
        // are sent nothing.
        int const at = moved_to.value_or(shown_scroll->scroll_y);
        for (auto const& [top, band] : shown_scroll->bands) {
            int const y = c.content.y + top - at;
            if (y >= c.content.bottom() || y + band.height() <= c.content.y)
                continue;
            if (band.bitmap) {
                add(band.bitmap, c.content.x, y, false);
            } else {
                add(nullptr, c.content.x, y, false);
                plan.layers.back().drawn = band.drawn;
            }
        }
        // What is inside the boxes that scroll, each where the box is
        // scrolled to — or where the wheel has taken it, while the
        // page has not heard — through the box's scrollport.
        for (ShownScroller const& scroller : shown_scroll->scrollers) {
            int const inner = inner_scrolled_to(scroller);
            Rect const through = scroller.clip.value_or(scroller.port);
            int const x0 = std::max(c.content.x + through.x, c.content.x);
            int const y0 = std::max(c.content.y + through.y - at, c.content.y);
            Rect const clip { x0, y0, std::min(c.content.x + through.right(), c.content.right()) - x0,
                std::min(c.content.y + through.bottom() - at, c.content.bottom()) - y0 };
            if (clip.is_empty())
                continue;
            for (auto const& [top, band] : scroller.bands) {
                int const y = c.content.y + scroller.port.y - inner + top - at;
                if (y >= clip.bottom() || y + band->height() <= clip.y)
                    continue;
                gpu::Layer layer;
                layer.picture = band;
                layer.x = c.content.x + scroller.content_x;
                layer.y = y;
                layer.clip = clip;
                layer.blend = true;
                plan.layers.push_back(std::move(layer));
            }
            // Its bar over them: the track, and the thumb where the box
            // is scrolled to.
            if (!scroller.track.is_empty() && scroller.thumb) {
                Rect const track { c.content.x + scroller.track.x, c.content.y + scroller.track.y - at, scroller.track.width, scroller.track.height };
                int const tx0 = std::max(track.x, clip.x);
                int const ty0 = std::max(track.y, clip.y);
                gpu::Layer laid;
                laid.clip = Rect { tx0, ty0, std::min(track.right(), clip.right()) - tx0, std::min(track.bottom(), clip.bottom()) - ty0 };
                laid.color = paint::bar_track_color();
                if (!laid.clip.is_empty())
                    plan.layers.push_back(laid);
                gpu::Layer thumb;
                thumb.picture = scroller.thumb;
                thumb.x = c.content.x + scroller.thumb_now.x;
                thumb.y = c.content.y + scroller.thumb_y(inner) - at;
                thumb.clip = clip;
                thumb.blend = true;
                plan.layers.push_back(std::move(thumb));
            }
            // And the bar across its foot, where the page has it.
            if (!scroller.track_across.is_empty() && scroller.thumb_across) {
                Rect const track { c.content.x + scroller.track_across.x, c.content.y + scroller.track_across.y - at,
                    scroller.track_across.width, scroller.track_across.height };
                int const tx0 = std::max(track.x, clip.x);
                int const ty0 = std::max(track.y, clip.y);
                gpu::Layer laid;
                laid.clip = Rect { tx0, ty0, std::min(track.right(), clip.right()) - tx0, std::min(track.bottom(), clip.bottom()) - ty0 };
                laid.color = paint::bar_track_color();
                if (!laid.clip.is_empty())
                    plan.layers.push_back(laid);
                gpu::Layer thumb;
                thumb.picture = scroller.thumb_across;
                thumb.x = c.content.x + scroller.thumb_across_at.x;
                thumb.y = c.content.y + scroller.thumb_across_at.y - at;
                thumb.clip = clip;
                thumb.blend = true;
                plan.layers.push_back(std::move(thumb));
            }
        }
        // The boxes an animation moves, over the bands in the order they
        // paint, each where its motion has it now.
        if (planes_at) {
            for (ShownPlane const& shown : shown_scroll->planes) {
                std::array<double, 9> to_page {};
                float opacity = 1;
                if (!shown.picture || !shown.motion || !plane_at(*shown.motion, *planes_at, to_page, opacity))
                    continue;
                gpu::Layer layer;
                layer.picture = shown.picture;
                layer.transform = planes_joined(plane_moved(c.content.x, static_cast<double>(c.content.y) - at),
                    planes_joined(to_page, plane_moved(shown.offset_x, shown.offset_y)));
                layer.opacity = opacity;
                layer.solid_edges = shown.solid_edges;
                layer.clip = c.content;
                if (shown.clip) {
                    Rect const through { c.content.x + shown.clip->x, c.content.y + shown.clip->y - at, shown.clip->width, shown.clip->height };
                    int const x0 = std::max(through.x, c.content.x);
                    int const y0 = std::max(through.y, c.content.y);
                    layer.clip = Rect { x0, y0, std::min(through.right(), c.content.right()) - x0, std::min(through.bottom(), c.content.bottom()) - y0 };
                }
                if (!layer.clip.is_empty())
                    plan.layers.push_back(std::move(layer));
            }
        }
        if (shown_scroll->over)
            add(shown_scroll->over, c.content.x + shown_scroll->over_rect.x, c.content.y + shown_scroll->over_rect.y + shown_scroll->scroll_y - at, true);
        if (shown_scroll->fixed)
            add(shown_scroll->fixed, c.content.x, c.content.y, true);
        if (shown_scroll->thumb)
            add(shown_scroll->thumb, c.content.x + shown_scroll->thumb_rect.x, c.content.y + shown_scroll->thumb_rect.y, true);
    } else if (shown_picture) {
        // A video left to the compositor goes under the page's picture,
        // which is open where the video shows: black, then the frame
        // scaled into its rectangle, both kept to the video's place.
        // So does the page in a frame, where the picture is open for it.
        bool beneath = false;
        if (!tab->frame_places.empty()) {
            add_framed_layers(*tab, c.content.x, c.content.y, c.content);
            beneath = true;
        }
        if (shown_patches) {
            for (PicturePatch const& patch : *shown_patches) {
                if (patch.bitmap)
                    continue;
                int const x0 = std::max(c.content.x + patch.rect.x, c.content.x);
                int const y0 = std::max(c.content.y + patch.rect.y, c.content.y);
                Rect const place { x0, y0, std::min(c.content.x + patch.rect.right(), c.content.right()) - x0,
                    std::min(c.content.y + patch.rect.bottom(), c.content.bottom()) - y0 };
                if (place.is_empty())
                    continue;
                beneath = true;
                gpu::Layer black;
                black.clip = place;
                black.color = Color::rgb(0, 0, 0);
                plan.layers.push_back(black);
                if (patch.frame && patch.placed) {
                    add_placed_layers(patch, c.content.x + patch.rect.x, c.content.y + patch.rect.y, place);
                } else if (patch.frame || patch.decoded) {
                    gpu::Layer video;
                    video.picture = patch.frame;
                    video.yuv = patch.decoded;
                    video.dest = Rect { c.content.x + patch.drawn.x, c.content.y + patch.drawn.y, patch.drawn.width, patch.drawn.height };
                    video.clip = place;
                    plan.layers.push_back(std::move(video));
                }
            }
        }
        add(shown_picture->get(), c.content.x, c.content.y, beneath);
        if (shown_patches) {
            for (PicturePatch const& patch : *shown_patches) {
                if (patch.bitmap)
                    add(patch.bitmap, c.content.x + patch.rect.x, c.content.y + patch.rect.y, false);
            }
        }
    }
}

void Browser::Impl::add_placed_layers(PicturePatch const& patch, int x, int y, Rect place)
{
    paint::Placement const& placed = *patch.placed;
    gpu::Layer under;
    under.clip = place;
    under.picture = placed.under;
    under.x = x;
    under.y = y;
    if (placed.under)
        plan.layers.push_back(under);
    gpu::Layer one;
    one.picture = patch.frame;
    one.clip = place;
    if (placed.transform) {
        one.transform = *placed.transform;
        (*one.transform)[2] += x;
        (*one.transform)[5] += y;
        one.solid_edges = true;
        plan.layers.push_back(std::move(one));
        return;
    }
    int const own_width = patch.frame->width();
    int const own_height = patch.frame->height();
    for (paint::Placement::Span const& down : placed.down) {
        for (paint::Placement::Span const& across : placed.across) {
            Rect const tile { x + across.at, y + down.at, across.size, down.size };
            if (tile.x >= place.right() || tile.right() <= place.x || tile.y >= place.bottom() || tile.bottom() <= place.y)
                continue;
            gpu::Layer laid = one;
            if (tile.width == own_width && tile.height == own_height) {
                laid.x = tile.x;
                laid.y = tile.y;
                laid.blend = placed.see_through;
            } else if (!placed.see_through) {
                laid.dest = tile;
            } else {
                laid.transform = std::array<double, 9> { static_cast<double>(tile.width) / own_width, 0, static_cast<double>(tile.x), 0,
                    static_cast<double>(tile.height) / own_height, static_cast<double>(tile.y), 0, 0, 1 };
                laid.solid_edges = true;
                int const left = std::max(place.x, tile.x);
                int const top = std::max(place.y, tile.y);
                laid.clip = Rect { left, top, std::min(place.right(), tile.right()) - left, std::min(place.bottom(), tile.bottom()) - top };
            }
            plan.layers.push_back(std::move(laid));
        }
    }
}

void Browser::Impl::make_plan()
{
    plan.width = frame.width();
    plan.height = frame.height();
    plan.background = theme.chrome_background;
    plan.layers.clear();
    if (!frame_layer || frame_layer.get() != &frame)
        frame_layer = std::shared_ptr<Bitmap const>(std::shared_ptr<void>(), &frame);
    bool const open = page_in_layers();
    if (open)
        add_page_layers(layout_chrome(), active_tab());
    gpu::Layer shell;
    shell.picture = frame_layer;
    shell.clip = Rect { 0, 0, frame.width(), frame.height() };
    shell.blend = open;
    shell.version = frame_version;
    if (!frame_changed_whole)
        shell.changed = frame_changed;
    plan.layers.push_back(std::move(shell));
    frame_changed_whole = false;
    frame_changed = Rect {};
}

void Browser::Impl::paint_below(ChromeLayout const& c, Tab const* const tab, std::optional<FieldMessage> const& field_message)
{
    Theme const& t = theme;

    // Content. (A page's picture that covers its part of the window
    // needs nothing painted under it.)
    std::shared_ptr<Bitmap const> const picture
        = pages_in_engines && tab && tab->engine && shown_picture && !page_in_layers() ? shown_picture->get() : nullptr;
    if (page_in_layers()) {
        // The page's place is left open: its pictures are layers under
        // this frame (add_page_layers), and what the shell lays over
        // the page below is laid over nothing.
        frame.punch(c.content);
    } else if (!picture || picture->width() < c.content.width || picture->height() < c.content.height)
        frame.fill_rect(c.content, t.content_background);
    if (page_in_layers()) {
    } else if (pages_in_engines) {
        // The page as its engine last painted it, into the page's part
        // of the window and no further.
        std::optional<int> const moved_to = tab && tab->engine ? scrolled_to() : std::nullopt;
        if (moved_to && !c.content.is_empty()) {
            // The page's thread has not caught up with the wheel: its
            // taller picture, moved to where the wheel has taken the
            // page, under its fixed boxes.
            frame.set_clip(c.content);
            frame.fill_rect(c.content, t.content_background);
            for (auto const& [top, band] : shown_scroll->bands)
                frame.blit(*band.pixels(), c.content.x, c.content.y + top - *moved_to);
            if (shown_scroll->fixed)
                frame.draw(*shown_scroll->fixed, c.content.x, c.content.y);
            if (shown_scroll->thumb)
                frame.draw(*shown_scroll->thumb, c.content.x + shown_scroll->thumb_rect.x, c.content.y + shown_scroll->thumb_rect.y);
            frame.set_clip(std::nullopt);
        } else if (tab && tab->engine && shown_picture && !c.content.is_empty() && !tab->frame_places.empty()) {
            // The pages in its frames first, then the page's own picture
            // over them, which is open where they show.
            frame.set_clip(c.content);
            frame.fill_rect(c.content, t.content_background);
            paint_framed(frame, *tab, c.content.x, c.content.y, c.content);
            frame.set_clip(c.content);
            frame.draw(*picture, c.content.x, c.content.y);
            frame.set_clip(std::nullopt);
        } else if (tab && tab->engine && shown_picture && !c.content.is_empty()) {
            frame.set_clip(c.content);
            frame.blit(*picture, c.content.x, c.content.y);
            if (shown_patches)
                put_patches(frame, *shown_patches, c.content.x, c.content.y, picture.get());
            frame.set_clip(std::nullopt);
        }
    } else if (tab && tab->document && !c.content.is_empty()) {
        painted_in_parts = false;
        paint::CaretsShown const carets(caret_shown());
        // An engine's page is painted taller than its part of the
        // window, above and below as far as the page can go, and
        // without its fixed boxes, which go on a layer of their own: the
        // window scrolls the two itself while this thread is busy. The
        // part in view is taken from the middle, and what is drawn over
        // the page below goes back into it.
        int const reach = max_scroll(*tab);
        // An engine's page is painted in bands kept around the view,
        // above and below as far as the page can go, without its fixed
        // boxes, which go on a layer of their own: the window scrolls
        // the two itself while this thread is busy (paint_banded).
        double const now_ms = script_now();
        if (engine_self != nullptr && active_tab() == tab)
            refresh_sticky_apart(*tab);
        // (A page with a frame that is a page of its own is painted as one
        // picture, its fixed boxes in it: the frame's place is left open in
        // that picture wherever the frame stands, in a fixed box too.)
        paint::FixedApart const fixed_kind = !tab->away_marks.empty() ? paint::FixedApart::Tangled
            : engine_self != nullptr && active_tab() == tab ? paint::fixed_apart(tab->layout, &sticky_apart) : paint::FixedApart::None;
        // Fixed boxes tangled with the page (something else paints over
        // one) cannot stay still apart from it: no picture to scroll.
        bool const scrolls_apart = engine_self != nullptr && active_tab() == tab && fixed_kind != paint::FixedApart::Tangled;
        // The boxes an animation moves are shown apart, where the window
        // draws layers and has no video's place to keep open (a page with
        // one is shown as one picture). So are the page's canvases, each
        // laid over the page where the page would have drawn it; a page
        // with a canvas that cannot be is shown as one with a video is.
        bool const with_videos = !tab->video_pipelines.empty() || !tab->shown_apart.empty()
            || std::any_of(tab->videos_seen.begin(), tab->videos_seen.end(), [tab](auto const& seen) { return !tab->canvases.contains(seen.first); });
        Tab& painted_tab = const_cast<Tab&>(*tab);
        std::vector<ActivePlane> planes;
        bool const planes_asked = scrolls_apart && in_layers && !with_videos;
        bool page_with_videos = with_videos || !tab->canvases.empty();
        painted_tab.canvases_apart.clear();
        if (planes_asked) {
            planes = refresh_planes(*tab);
            if (canvases_in_page) {
                planes.clear();
                planes_fold = 0;
                painted_tab.plane_elements.clear();
            } else {
                page_with_videos = false;
                for (ActivePlane const& plane : planes) {
                    if (plane.kept->canvas)
                        painted_tab.canvases_apart.insert(plane.kept->element);
                }
            }
        }
        // Where the window draws layers and offers its GPU, the page is
        // drawn there, by this thread, and said in parts: not one pixel
        // of it is painted by the processor. (A page with a video is
        // still shown as one picture.)
        // What a page lays over itself — a menu, a select's list, a picker,
        // a dialog, its developer tools — is painted into the page's own
        // picture, after the page: while there is any, the page is shown as
        // that one picture, and not in parts, which would leave it out.
        bool const plain = !something_floats() && c.devtools.is_empty();
        std::shared_ptr<gpu::raster::PagePainter> const painter
            = in_layers && plain && engine_self != nullptr && active_tab() == tab && !page_with_videos && !said_by_compositor && t.content_background.a == 255
            ? gpu::raster::page_painter()
            : nullptr;
        // Painted by the processor, a page the window scrolls itself is said
        // in its parts all the same — its bands in memory the window reads,
        // and what is laid over them — and nothing is put together here: the
        // window lays the parts, as it lays those drawn on its GPU. So a
        // page's process needs no device of its own for that.
        bool const in_parts = painter != nullptr
            || (in_layers && plain && scrolls_apart && engine_self != nullptr && engine_self->threaded && active_tab() == tab && !page_with_videos
                && !said_by_compositor && t.content_background.a == 255);
        BandPicture view_drawn; // the whole view, where it is one picture drawn there
        Bitmap content = in_parts ? Bitmap(0, 0) : Bitmap(c.content.width, c.content.height, t.content_background);
        if (!scrolls_apart) {
            tall_bands.clear();
            tall_pending = false;
            if (fixed_kind == paint::FixedApart::Tangled)
                painted_scroll.reset();
        }
        if (scrolls_apart) {
            std::vector<ActiveScroller> scrollers;
            if (planes_asked && !page_with_videos) {
                css::DocumentAnimations const* const animations = css::DocumentAnimations::find(*tab->document);
                planes_frame_ms = animations && animations->now && animations->clock_origin ? *animations->clock_origin + *animations->now : now_ms;
                scrollers = refresh_scrollers(*tab, planes, now_ms);
            } else if (planes_asked) {
                // (What was asked of its planes is kept: asked again at the
                // next painting, it is answered from that.)
                kept_scrollers.clear();
                scrollers_fold = 0;
            } else if (!kept_planes.empty() || planes_fold != 0 || !kept_scrollers.empty() || scrollers_fold != 0) {
                kept_planes.clear();
                planes_fold = 0;
                kept_scrollers.clear();
                scrollers_fold = 0;
                painted_tab.plane_elements.clear();
            }
            paint_banded(*tab, content, c.content.width, c.content.height, reach, now_ms, planes, scrollers, painter.get(), !in_parts);
        } else if (painter) {
            // Fixed boxes tangled with the page: the view is drawn whole,
            // each time, which on the GPU is little.
            auto const recording = std::make_shared<gpu::raster::Recording const>(
                paint::record_page(c.content.width, c.content.height, std::nullopt, tab->layout, 0, -static_cast<float>(tab->scroll_y),
                    &tab->backgrounds, &tab->scrolls, &active_tab()->painted_pictures, &tab->shown_apart),
                t.content_background);
            Rect const whole { 0, 0, c.content.width, c.content.height };
            auto drawn = std::make_shared<gpu::raster::DrawnPicture const>(recording, whole, painter->draw(recording->list(), whole));
            if (drawn->on_gpu())
                view_drawn.drawn = std::move(drawn);
            else
                view_drawn.bitmap = drawn->software();
            painted_planes.clear();
            painted_scrollers.clear();
        } else {
            paint::paint_page(content, tab->layout, 0, -static_cast<float>(tab->scroll_y),
                &tab->backgrounds, &tab->scrolls, &active_tab()->painted_pictures, &tab->shown_apart);
        }
        // What is painted over the page from here on — the find bar's
        // matches, the selection, carets, hints — goes into a picture
        // of its own where the shell draws layers, made at the first
        // thing painted, so the bands under it are shown as they are.
        std::optional<Bitmap> over;
        auto const top = [&]() -> Bitmap& {
            if (!painter && (!in_layers || !scrolls_apart))
                return content;
            if (!over)
                over.emplace(c.content.width, c.content.height, Color::rgba(0, 0, 0, 0));
            return *over;
        };
        // The find bar's matches, the current one stronger; then the
        // selection over them, all as translucent bands.
        if (find_open) {
            for (std::size_t m = 0; m < tab->matches.size(); ++m) {
                Match const& match = tab->matches[m];
                paint_bands(top(), *tab, match.start, match.end,
                    m == tab->current_match ? t.find_current : t.find_highlight);
            }
        }
        if (Tab* const front = active_tab(); front == tab)
            pull_selection(*front);
        if (tab->selection && !tab->selection_frame) { // a frame's is in the frame's picture
            auto const [start, end] = ordered(*tab->selection);
            paint_bands(top(), *tab, start, end, t.selection, true);
        }
        // The caret in an editing host with the focus.
        if (Tab* const front = active_tab(); front == tab) {
            if (std::optional<EditingFocus> const editing = editing_focus(*front)) {
                std::optional<bindings::Realm::SelectionPoints> const points = editing->realm->selection();
                std::optional<EditingSurface> const surface = surface_of(*front, editing->frame);
                // On the page: the document's own coordinates moved to
                // where its frame is, then up by the page's scrolling.
                float const ox = surface ? surface->x : 0;
                float const oy = (surface ? surface->y : 0) - static_cast<float>(tab->scroll_y);
                // Its misspelled words, each with the red wave.
                const_cast<Impl*>(this)->refresh_editor_spelling(*front);
                if (surface) {
                    for (Tab::EditorMisspelling const& wrong : front->editor_misspelled) {
                        std::optional<TextPosition> const from = text_position_of(*surface->runs, *wrong.node, wrong.from);
                        std::optional<TextPosition> const to = text_position_of(*surface->runs, *wrong.node, wrong.to);
                        if (from && to)
                            paint_waves(top(), *surface->runs, *from, *to, ox, -oy, scale);
                    }
                }
                // The composing text, underlined as every system draws it.
                if (std::optional<bindings::Realm::CompositionSpan> const span = editing->realm->composition_span(); span && surface) {
                    std::optional<TextPosition> const from = text_position_of(*surface->runs, *span->node, span->start);
                    std::optional<TextPosition> const to = text_position_of(*surface->runs, *span->node, span->end);
                    std::optional<CaretBox> const box = caret_box(*surface, *span->node, span->end);
                    if (from && to)
                        paint_underlines(top(), *surface->runs, *from, *to, box ? box->color : Color::rgb(0, 0, 0), ox, -oy,
                            std::max(1, static_cast<int>(std::lround(scale))));
                }
                if (points && surface && points->anchor == points->focus && points->anchor_offset == points->focus_offset && caret_shown()) {
                    if (std::optional<CaretBox> const box = caret_box(*surface, *points->focus, points->focus_offset)) {
                        int const caret_width = std::max(1, static_cast<int>(std::lround(scale)));
                        top().fill_rect(Rect { static_cast<int>(std::lround(box->x + ox)), static_cast<int>(std::lround(box->top + oy)), caret_width,
                                              std::max(1, static_cast<int>(std::lround(box->height))) },
                            box->color);
                    }
                }
            }
        }
        // A drag: where an editor would take the drop, its caret; and what
        // is dragged, beside the pointer.
        if (drag_op && active_tab() == tab) {
            ChromeLayout const chrome = layout_chrome();
            if (drag_op->drop_field) {
                if (std::optional<Rect> const drop_caret = const_cast<Impl*>(this)->field_caret_rect(const_cast<Tab&>(*tab), *drag_op->drop_field, drag_op->drop_index)) {
                    int const caret_width = std::max(2, static_cast<int>(std::lround(2 * scale)));
                    top().fill_rect(Rect { drop_caret->x - chrome.content.x, drop_caret->y - chrome.content.y, caret_width, drop_caret->height },
                        Color::rgb(0x1a, 0x1a, 0x1a));
                }
            }
            if (drag_op->drop_point && drag_op->drop_host) {
                dom::Element const* const container = &drag_op->drop_host->document() == tab->document.get()
                    ? nullptr
                    : frame_holding_in(tab->frames, drag_op->drop_host->document());
                if (std::optional<EditingSurface> const surface = surface_of(const_cast<Tab&>(*tab), container)) {
                    if (std::optional<CaretBox> const box = caret_box(*surface, *drag_op->drop_point->first, drag_op->drop_point->second)) {
                        int const caret_width = std::max(2, static_cast<int>(std::lround(2 * scale)));
                        top().fill_rect(Rect { static_cast<int>(std::lround(surface->x + box->x)),
                                              static_cast<int>(std::lround(surface->y + box->top)) - tab->scroll_y, caret_width,
                                              std::max(1, static_cast<int>(std::lround(box->height))) },
                            box->color);
                    }
                }
            }
            if (!drag_op->label.empty()) {
                float const size = t.tab_font_size;
                std::string first_line = drag_op->label.substr(0, drag_op->label.find('\n'));
                std::u32string label = decode_utf8(first_line);
                if (label.size() > 40)
                    label = label.substr(0, 39) + U'…';
                int const label_width = static_cast<int>(text_width(label, size) + 0.5f) + 12;
                int const label_height = static_cast<int>(size + 0.5f) + 8;
                int const offset = static_cast<int>(std::lround(14 * scale));
                Rect const box { mouse_x - chrome.content.x + offset, mouse_y - chrome.content.y + offset, label_width, label_height };
                top().fill_round_rect(box, 4, Color::rgba(0x20, 0x22, 0x26, 0xc8));
                draw_text(top(), label, static_cast<float>(box.x + 6), centered_baseline(box, size), size, Color::rgb(0xf2, 0xf2, 0xf2), true);
            }
        }
        if (hints_active) {
            // The labels still possible, each at its link's top-left.
            float const size = t.tab_font_size;
            for (Hint const& hint : hints) {
                if (hint.label.compare(0, hint_typed.size(), hint_typed) != 0)
                    continue;
                std::u32string const label = decode_utf8(hint.label);
                int const label_width = static_cast<int>(text_width(label, size) + 0.5f) + 6;
                int const label_height = static_cast<int>(size + 0.5f) + 4;
                Rect const box { static_cast<int>(hint.x + 0.5f),
                    static_cast<int>(hint.y - static_cast<float>(tab->scroll_y) + 0.5f) - 2,
                    label_width, label_height };
                top().fill_round_rect(box, 3, t.hint_background);
                draw_text(top(), label, static_cast<float>(box.x + 3), centered_baseline(box, size),
                    size, t.hint_text, true);
            }
        }
        paint_devtools_overlay(top(), *tab);
        int const page_height = static_cast<int>(tab->layout.page_height + 0.5f);
        std::optional<Rect> thumb_rect;
        Color thumb_paint;
        if (page_height > c.content.height && reader_scrolls(tab->layout)) {
            int const track = c.content.height;
            int const thumb = std::max(20, static_cast<int>(
                static_cast<long long>(track) * c.content.height / page_height));
            int const travel = std::max(0, track - thumb);
            int const scroll_range = max_scroll(*tab);
            int const thumb_y = scroll_range > 0
                ? static_cast<int>(static_cast<long long>(travel) * tab->scroll_y / scroll_range)
                : 0;
            Color const thumb_color = Color::rgba(t.chrome_text_muted.r, t.chrome_text_muted.g,
                t.chrome_text_muted.b, 140);
            thumb_rect = Rect { c.content.width - 8, thumb_y + 2, 5, thumb - 4 };
            thumb_paint = thumb_color;
            if (!scrolls_apart && !painter)
                content.fill_round_rect(*thumb_rect, 2, thumb_color);
        }
        if (scrolls_apart || painter) {
            // The fixed boxes and the scroll bar's thumb stay where they
            // are while the page moves under them. The fixed boxes are
            // painted again only when the page's content changed.
            std::shared_ptr<Bitmap const> fixed;
            bool const thumb_apart = in_layers && thumb_rect;
            if (fixed_kind == paint::FixedApart::Apart || thumb_rect) {
                Stopwatch const painting_apart(profile.scroll_paint_ms);
                if (fixed_kind == paint::FixedApart::Apart
                    && (!fixed_boxes || fixed_boxes_generation != tall_epoch(*tab) || fixed_boxes_signature != tall_apart_signature
                        || fixed_boxes->width() != c.content.width
                        || fixed_boxes->height() != c.content.height)) {
                    // SASHFOLD_TRACE_FRAMES: why the fixed boxes were painted again, and whether
                    // they came out as they were.
                    static bool const traced = [] { char const* const asked = std::getenv("SASHFOLD_TRACE_FRAMES"); return asked && *asked && *asked != '0'; }();
                    char const* const why = !fixed_boxes                                                  ? "none yet"
                        : fixed_boxes->width() != c.content.width || fixed_boxes->height() != c.content.height ? "a new size"
                        : fixed_boxes_generation != tall_epoch(*tab)                                       ? "the epoch moved"
                                                                                                            : "their signature moved";
                    auto const began = std::chrono::steady_clock::now();
                    std::shared_ptr<Bitmap> painted = bitmap_to_show(c.content.width, c.content.height, Color::rgba(0, 0, 0, 0));
                    paint::paint_page(*painted, tab->layout, 0, -static_cast<float>(tab->scroll_y), &tab->backgrounds,
                        &tab->scrolls, nullptr, &tab->shown_apart, paint::FixedBoxes::Only);
                    // Painted the same as before, the picture there is
                    // is kept: whoever holds what it made of it — a
                    // texture — keeps that too.
                    bool const same = fixed_boxes && fixed_boxes->width() == painted->width() && fixed_boxes->height() == painted->height()
                        && fixed_boxes->pixels() == painted->pixels();
                    if (traced)
                        std::cerr << "fixed: " + trace_stamp() + "painted, as " + why + ", "
                                + std::to_string(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count()) + " ms, "
                                + (same ? "the same" : "changed") + "\n";
                    if (!same)
                        fixed_boxes = std::move(painted);
                    fixed_boxes_generation = tall_epoch(*tab);
                    fixed_boxes_signature = tall_apart_signature;
                } else if (fixed_kind == paint::FixedApart::Apart) {
                    // SASHFOLD_CHECK_PAINT: the fixed boxes kept, against
                    // the fixed boxes painted now.
                    static bool const checked = [] { char const* const value = std::getenv("SASHFOLD_CHECK_PAINT"); return value && *value && *value != '0'; }();
                    if (checked) {
                        Bitmap fresh(c.content.width, c.content.height, Color::rgba(0, 0, 0, 0));
                        paint::paint_page(fresh, tab->layout, 0, -static_cast<float>(tab->scroll_y), &tab->backgrounds, &tab->scrolls, nullptr,
                            &tab->shown_apart, paint::FixedBoxes::Only);
                        std::size_t apart = 0;
                        for (int y = 0; y < fresh.height(); ++y) {
                            for (int x = 0; x < fresh.width(); ++x)
                                apart += fresh.pixel(x, y) == fixed_boxes->pixel(x, y) ? 0 : 1;
                        }
                        if (apart > 0)
                            std::cerr << "paint check: " << apart << " pixels of the kept fixed boxes differ from a fresh paint (scrolled to " << tab->scroll_y
                                      << ")\n";
                        static std::uint64_t checks = 0;
                        if (++checks % 100 == 1)
                            std::cerr << "paint check: the kept fixed boxes checked " << checks << " times\n";
                    }
                }
                if (thumb_apart) {
                    // The fixed boxes as they were painted, for as long
                    // as they stand; the thumb is a picture of its own.
                    if (fixed_kind == paint::FixedApart::Apart)
                        fixed = fixed_boxes;
                    if (!thumb_picture || thumb_picture->width() != thumb_rect->width || thumb_picture->height() != thumb_rect->height
                        || !(thumb_picture_color == thumb_paint)) {
                        auto drawn = std::make_shared<Bitmap>(thumb_rect->width, thumb_rect->height, Color::rgba(0, 0, 0, 0));
                        drawn->fill_round_rect(Rect { 0, 0, thumb_rect->width, thumb_rect->height }, 2, thumb_paint);
                        thumb_picture = std::move(drawn);
                        thumb_picture_color = thumb_paint;
                    }
                } else {
                    std::shared_ptr<Bitmap> with_thumb;
                    if (fixed_kind == paint::FixedApart::Apart)
                        with_thumb = std::make_shared<Bitmap>(*fixed_boxes);
                    else
                        with_thumb = std::make_shared<Bitmap>(c.content.width, c.content.height, Color::rgba(0, 0, 0, 0));
                    if (thumb_rect)
                        with_thumb->fill_round_rect(*thumb_rect, 2, thumb_paint);
                    fixed = std::move(with_thumb);
                }
            }
            // Into the page's own picture in the order the layers lie:
            // what was painted over the page, its fixed boxes, the thumb.
            if (over && !in_parts)
                content.draw(*over, 0, 0);
            if (fixed && !in_parts)
                content.draw(*fixed, 0, 0);
            if (thumb_apart && !in_parts)
                content.draw(*thumb_picture, thumb_rect->x, thumb_rect->y);
            auto scrolled = std::make_shared<ScrollPicture>();
            if (scrolls_apart) {
                for (auto const& [index, band] : tall_bands)
                    scrolled->bands.emplace_back(index * tall_band_rows, band.picture);
            } else {
                scrolled->bands.emplace_back(tab->scroll_y, view_drawn);
                scrolled->view_alone = true;
            }
            scrolled->fixed = to_show(std::move(fixed));
            scrolled->in_parts = in_layers && plain;
            scrolled->planes = painted_planes;
            scrolled->frame_ms = planes_frame_ms;
            scrolled->scrollers = painted_scrollers;
            if (over) {
                // Cut to what was painted: a caret in a field is a few
                // pixels of the view, and they are all that is kept.
                PixelView const pixels = over->pixels();
                int const w = over->width();
                int const h = over->height();
                int x_first = w, x_last = -1, y_first = h, y_last = -1;
                for (int y = 0; y < h; ++y) {
                    std::uint8_t const* const row = pixels.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4u;
                    int first = -1, last = -1;
                    for (int x = 0; x < w; ++x) {
                        if (row[static_cast<std::size_t>(x) * 4u + 3] != 0) {
                            if (first < 0)
                                first = x;
                            last = x;
                        }
                    }
                    if (first < 0)
                        continue;
                    x_first = std::min(x_first, first);
                    x_last = std::max(x_last, last);
                    y_first = std::min(y_first, y);
                    y_last = y;
                }
                if (x_last >= x_first) {
                    Rect const painted { x_first, y_first, x_last - x_first + 1, y_last - y_first + 1 };
                    if (painted.width == w && painted.height == h) {
                        scrolled->over = to_show(std::make_shared<Bitmap const>(std::move(*over)));
                    } else {
                        std::vector<std::uint8_t> cut(static_cast<std::size_t>(painted.width) * static_cast<std::size_t>(painted.height) * 4u);
                        for (int y = 0; y < painted.height; ++y) {
                            std::size_t const from = (static_cast<std::size_t>(painted.y + y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(painted.x)) * 4u;
                            std::memcpy(cut.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(painted.width) * 4u, pixels.data() + from,
                                static_cast<std::size_t>(painted.width) * 4u);
                        }
                        scrolled->over = to_show(std::make_shared<Bitmap const>(painted.width, painted.height, std::move(cut)));
                    }
                    scrolled->over_rect = painted;
                }
            }
            if (thumb_apart) {
                scrolled->thumb = thumb_picture;
                scrolled->thumb_rect = *thumb_rect;
            }
            scrolled->origin_y = scrolled->bands.empty() ? tab->scroll_y : scrolled->bands.front().first;
            scrolled->scroll_y = tab->scroll_y;
            scrolled->max_scroll = reach;
            scrolled->wheels_applied = wheels_applied;
            wheel_regions(*tab, scrolled->wheel_regions, scrolled->wheel_everywhere);
            if (!c.devtools.is_empty())
                scrolled->page_foot = c.content.height;
            painted_scroll = std::move(scrolled);
            painted_in_parts = in_parts;
        }
        if (!in_parts)
            frame.blit(content, c.content.x, c.content.y);
    }

    lay_out_devtools(&frame);

    // What the address bar offers, over the page under the bar: a row
    // each — what it is, by its icon; what it is called; and, dimmer,
    // where it leads — the chosen one marked.
    if (suggesting && !c.suggestions.is_empty()) {
        frame.fill_round_box(c.suggestions, t.address_corner_radius, t.border_width, t.popup_border, t.popup_background);
        for (std::size_t i = 0; i < c.suggestion_rows.size() && i < suggestions.size(); ++i) {
            Rect const row = c.suggestion_rows[i];
            Suggestion const& offered = suggestions[i];
            bool const chosen = i == suggestion_chosen;
            bool const pointed = hover == Hover::Suggestion && hover_index == i;
            if (chosen || pointed)
                frame.fill_round_rect(row, t.button_corner_radius, t.popup_highlight);
            if (chosen)
                frame.fill_rect(Rect { row.x, row.y + 4, std::max(2, t.border_width * 3), row.height - 8 }, t.accent);
            Icon const icon = offered.kind == Suggestion::Kind::Search ? Icon::Search
                : offered.kind == Suggestion::Kind::Tab                ? Icon::Window
                : offered.kind == Suggestion::Kind::Bookmark           ? Icon::StarFilled
                : offered.kind == Suggestion::Kind::Extension          ? Icon::Window
                                                                       : Icon::Page;
            int const size = t.tab_icon_size;
            Rect const icon_box { row.x + 2 * t.padding, row.y + (row.height - size) / 2, size, size };
            draw_icon(frame, icon, icon_box, size, chosen ? t.popup_highlight_text : t.popup_text_muted);
            float const left = static_cast<float>(icon_box.right() + 2 * t.padding);
            float const room = static_cast<float>(row.right() - 2 * t.padding) - left;
            if (room <= 0)
                continue;
            std::u32string const title = ellipsize(decode_utf8(offered.title), room, t.font_size);
            float const baseline = centered_baseline(row, t.font_size);
            draw_text(frame, title, left, baseline, t.font_size, chosen || pointed ? t.popup_highlight_text : t.popup_text);
            float const after = left + text_width(title, t.font_size);
            if (!offered.detail.empty() && room - (after - left) > static_cast<float>(8 * t.padding)) {
                std::u32string const detail = ellipsize(U"\u2014 " + decode_utf8(offered.detail),
                    room - (after - left) - static_cast<float>(2 * t.padding), t.font_size);
                draw_text(frame, detail, after + static_cast<float>(2 * t.padding), baseline, t.font_size, t.popup_text_muted);
            }
        }
    }

    // The command palette, over the page: the query box and the
    // commands the query leaves, the highlighted one marked.
    if (palette_open && !c.palette.is_empty()) {
        frame.fill_round_box(c.palette, t.address_corner_radius, t.border_width, t.popup_border, t.popup_background);
        frame.fill_round_box(c.palette_box, t.address_corner_radius, t.border_width, t.address_border_focus,
            t.address_background_focus);
        Rect const box_inner { c.palette_box.x + t.border_width, c.palette_box.y + t.border_width,
            c.palette_box.width - 2 * t.border_width, c.palette_box.height - 2 * t.border_width };
        Rect const box_text { box_inner.x + t.padding, box_inner.y, std::max(0, box_inner.width - 2 * t.padding), box_inner.height };
        if (!box_text.is_empty()) {
            frame.set_clip(box_text); // onto the box itself, as the address bar's text is
            std::u32string const query = decode_utf8(palette_query);
            std::size_t const caret_index = decode_utf8(palette_query.substr(0, palette_caret)).size();
            Rect const local { 0, 0, box_text.width, box_text.height };
            float const baseline = static_cast<float>(box_text.y) + centered_baseline(local, t.font_size);
            float const left = static_cast<float>(box_text.x);
            if (palette_select_all && !query.empty())
                frame.fill_rect(Rect { box_text.x, box_text.y + 2, static_cast<int>(text_width(query, t.font_size) + 0.5f), box_text.height - 4 }, t.address_selection);
            if (query.empty())
                draw_text(frame, U"Type a command", left, baseline, t.font_size, t.chrome_text_muted);
            else
                draw_text(frame, ellipsize(query, static_cast<float>(box_text.width), t.font_size), left, baseline, t.font_size,
                    palette_select_all ? t.address_selection_text : t.address_text_focus);
            int const caret_x = static_cast<int>(text_width_to(query, caret_index, t.font_size) + 0.5f);
            if (caret_shown())
                frame.fill_rect(Rect { box_text.x + caret_x, box_text.y + 4, 1, box_text.height - 8 }, t.accent);
            frame.set_clip(std::nullopt);
        }
        std::size_t const first = palette_first_shown();
        for (std::size_t i = 0; i < c.palette_rows.size(); ++i) {
            Rect const row = c.palette_rows[i];
            std::size_t const match = first + i;
            if (match >= palette_matches.size())
                break;
            bool const selected = match == palette_index;
            if (selected) {
                frame.fill_round_rect(row, t.button_corner_radius, t.popup_highlight);
                frame.fill_rect(Rect { row.x, row.y + 4, std::max(2, t.border_width * 3), row.height - 8 }, t.accent);
            }
            std::u32string const label = ellipsize(decode_utf8(palette_commands[palette_matches[match]].label),
                static_cast<float>(row.width - 3 * t.padding), t.font_size);
            draw_text(frame, label, static_cast<float>(row.x + 2 * t.padding), centered_baseline(row, t.font_size),
                t.font_size, selected ? t.popup_highlight_text : t.popup_text_muted);
        }
        if (palette_matches.empty()) {
            Rect const row { c.palette.x + t.padding, c.palette_box.bottom() + t.padding, c.palette.width - 2 * t.padding,
                static_cast<int>(t.font_size * 2) };
            draw_text(frame, U"No command matches", static_cast<float>(row.x + 2 * t.padding),
                centered_baseline(row, t.font_size), t.font_size, t.popup_text_muted);
        }
    }

    paint_download_bar(c);

    // What the shell has to say, over the page's bottom left corner: a
    // box bordered along its top and its right, the corner between them
    // round — a bordered box hung a corner's width past the window's
    // left and the content's foot, and shown through its own rectangle.
    if (!c.status.is_empty()) {
        int const r = t.button_corner_radius;
        frame.set_clip(c.status);
        frame.fill_round_box(Rect { c.status.x - r, c.status.y, c.status.width + r, c.status.height + r }, r,
            t.border_width, t.chrome_border, t.status_background);
        std::u32string const status = ellipsize(decode_utf8(status_text()),
            static_cast<float>(c.status.width - 2 * t.padding), t.status_font_size);
        draw_text(frame, status, static_cast<float>(c.status.x + t.padding),
            centered_baseline(c.status, t.status_font_size), t.status_font_size, t.status_text);
        frame.set_clip(std::nullopt);
    }

    if (field_message)
        paint_field_message(frame, *field_message, c.content, chooser_look());
    // A security key's sheet, under the toolbar over its tab's page.
    if (front_key_sheet())
        key_sheet.paint(frame);
    if (front_dialog())
        dialog_sheet.paint(frame);
    if (key_settings_up())
        key_settings.paint(frame);
    paint_dock(c);
    paint_panel(c);
    paint_menus(c);
    if (downloads_panel_placed())
        downloads_panel->paint(frame);
    panel_painted = downloads_panel ? downloads_panel->bounds() : Rect {};
    if (picker_placed())
        open_picker->picker->paint(frame);
    paint_carry();
    // The window's own file chooser, over everything (it is modal).
    if (builtin_chooser) {
        builtin_chooser->layout(c.content, chooser_look());
        builtin_chooser->paint(frame);
    }

    dirty = false;
    header_dirty = false;
    content_dirty = false;
    content_whole = false;
}

bool Browser::Impl::something_floats() { return downloads_panel || something_floats(true); }

bool Browser::Impl::paint_downloads_panel_alone()
{
    // (Seen through, or of another size or place than it was, it shows what
    // is under it.)
    if (something_floats(true) || !downloads_panel_placed() || downloads_panel->bounds() != panel_painted || theme.popup_background.a != 255
        || theme.popup_border.a != 255)
        return false;
    downloads_panel->paint_again(frame);
    note_frame_painted(panel_painted);
    return true;
}

// (The downloads button's list aside: that is for the caller to see to.)
bool Browser::Impl::something_floats(bool)
{
    return !menus.empty() || palette_open || suggesting || open_picker || builtin_chooser || carry || panel || front_key_sheet()
        || front_dialog() || key_settings_up();
}

Rect Browser::Impl::paint_download_bar(ChromeLayout const& c, bool tube_alone)
{
    if (c.download_bar.is_empty())
        return {};
    at_foot.dirty = false;
    Theme const& t = theme;
    Rect const& bar = c.download_bar;
    // What moves keeps to the tube and the room around it, and from one
    // step to the next that is all that is painted.
    int const edge = std::max(1, t.border_width);
    int const beside = c.download_tube.x - t.padding;
    Rect const inside { beside, bar.y + edge, bar.right() - beside, bar.height - edge };
    auto const paint_tube = [&] {
        at_foot.bar.paint(frame, inside, c.download_tube, scale, t.accent, t.address_background, t.status_text, bar_kit ? &bar_kit->pictures : nullptr, true);
    };
    if (tube_alone && t.status_background.a == 255) {
        frame.fill_rect(inside, t.status_background);
        paint_tube();
        return inside;
    }
    at_foot.words_dirty = false;
    frame.fill_rect(bar, t.status_background);
    frame.fill_rect(Rect { bar.x, bar.y, bar.width, edge }, t.chrome_border);
    // How much of it there is stands before the tube.
    int room = c.download_tube.x - 2 * t.padding;
    if (at_foot.state.fraction >= 0) {
        std::u32string const percent = decode_utf8(std::to_string(static_cast<int>(at_foot.state.fraction * 100)) + "%");
        int const wide = static_cast<int>(std::ceil(text_width(U"100%", t.status_font_size)));
        draw_text(frame, percent, static_cast<float>(room) - text_width(percent, t.status_font_size), centered_baseline(bar, t.status_font_size),
            t.status_font_size, t.status_text);
        room -= wide + 2 * t.padding;
    }
    int const from = bar.x + 2 * t.padding;
    draw_text(frame, ellipsize(decode_utf8(at_foot.words), static_cast<float>(std::max(0, room - from)), t.status_font_size), static_cast<float>(from),
        centered_baseline(bar, t.status_font_size), t.status_font_size, t.status_text);
    paint_tube();
    return bar;
}

void Browser::Impl::paint_menus(ChromeLayout const& c)
{
    Theme const& t = theme;
    float const advance = text_width(U"0", t.font_size); // the room between a menu's columns, as it is laid out
    for (std::size_t l = 0; l < c.menus.size() && l < menus.size(); ++l) {
        MenuBox const& box = c.menus[l];
        MenuLevel const& level = menus[l];
        frame.fill_round_box(box.box, t.button_corner_radius, t.border_width, t.popup_border, t.popup_background);
        bool any_checked = false;
        for (MenuItem const& item : level.items)
            any_checked = any_checked || item.checked;
        for (std::size_t i = 0; i < box.rows.size() && i < level.items.size(); ++i) {
            MenuItem const& item = level.items[i];
            Rect const row = box.rows[i];
            if (i < level.first_row)
                continue;
            if (item.separator()) {
                frame.fill_rect(Rect { row.x + t.padding, row.y + row.height / 2,
                                    std::max(0, row.width - 2 * t.padding), t.border_width },
                    t.popup_border);
                continue;
            }
            // (While a bookmark is carried the mark of where it would go
            // is what shows, not the row the pointer happens to be on.)
            bool const lit = level.highlighted == i && item.choosable() && !carrying();
            if (lit)
                frame.fill_round_rect(row, t.button_corner_radius, t.popup_highlight);
            bool const carried = item.bookmark != 0 && carrying() && carry->id == item.bookmark && !carry->copies;
            Color const color = !item.enabled || carried ? t.popup_disabled_text : lit ? t.popup_highlight_text : t.popup_text;
            float const baseline = centered_baseline(row, t.font_size);
            float x = static_cast<float>(row.x + 2 * t.padding) + (item.indented ? 2 * advance : 0.0f);
            float right = static_cast<float>(row.right() - 2 * t.padding);
            if (any_checked) {
                if (item.checked)
                    draw_text(frame, std::u32string_view(&glyph_check, 1), x, baseline, t.font_size, color);
                x += 2 * advance;
            }
            if (!item.children.empty()) {
                draw_text(frame, std::u32string_view(&glyph_submenu, 1), right - advance, baseline, t.font_size, color);
                right -= 2 * advance;
            } else if (!item.shortcut.empty()) {
                std::u32string const shortcut = decode_utf8(item.shortcut);
                float const shortcut_x = right - text_width(shortcut, t.font_size);
                draw_text(frame, shortcut, shortcut_x, baseline, t.font_size,
                    item.enabled ? t.popup_text_muted : t.popup_disabled_text);
                right = shortcut_x - advance;
            }
            draw_text(frame, ellipsize(decode_utf8(item.label), right - x, t.font_size), x, baseline,
                t.font_size, item.heading && item.enabled ? t.popup_text_muted : color);
        }
        // The strips of a menu that is scrolled: a mark on each, plain
        // while there are rows that way, faint when there are none, and lit
        // under the pointer.
        if (!box.scroll_up.is_empty()) {
            bool const more_up = level.first_row > 0;
            bool const more_down = box.rows.size() < level.items.size();
            for (int which = 0; which < 2; ++which) {
                Rect const strip = which == 0 ? box.scroll_up : box.scroll_down;
                bool const more = which == 0 ? more_up : more_down;
                bool const lit = more && hover == Hover::MenuScroll && hover_level == l && hover_index == static_cast<std::size_t>(which);
                if (lit)
                    frame.fill_round_rect(strip, t.button_corner_radius, t.popup_highlight);
                draw_icon(frame, which == 0 ? Icon::ChevronUp : Icon::ChevronDown, strip, std::min(icon_size(), strip.height),
                    !more ? t.popup_disabled_text : lit ? t.popup_highlight_text : t.popup_text_muted);
            }
        }
        // A menu with more rows than it shows says where it is in them.
        if (level.first_row > 0 || box.rows.size() < level.items.size()) {
            int const inset = menu_inset();
            int const track = box.box.height - 2 * inset - box.scroll_up.height - box.scroll_down.height;
            int const bar = std::max(2, static_cast<int>(std::lround(4 * scale)));
            auto const count = static_cast<float>(level.items.size());
            auto const shown = static_cast<float>(box.rows.size() - level.first_row);
            int const thumb = std::max(4 * bar, static_cast<int>(static_cast<float>(track) * shown / count));
            float const travel = std::max(1.0f, count - shown);
            int const top = static_cast<int>(static_cast<float>(track - thumb) * std::min(1.0f, static_cast<float>(level.first_row) / travel));
            frame.fill_round_rect(Rect { box.box.right() - inset - bar, box.box.y + inset + box.scroll_up.height + top, bar, thumb }, bar / 2,
                t.popup_text_muted);
        }
    }
}

bool Browser::Impl::can_go(int delta) const
{
    Tab const* const tab = active_tab();
    if (!tab)
        return false;
    auto const target = static_cast<std::ptrdiff_t>(tab->index) + delta;
    return target >= 0 && target < static_cast<std::ptrdiff_t>(tab->history.size());
}

std::string Browser::Impl::status_text() const
{
    // (What a link of the new-tab page's own does is said by its words;
    // its address says nothing to a reader.)
    if (hover_link && !is_about_newtab(*hover_link))
        return hover_link->serialize();
    Tab const* const tab = active_tab();
    return tab ? tab->status : std::string();
}

void Browser::Impl::collect_text(layout::Fragment const& fragment, std::string& out,
    float& last_baseline)
{
    for (layout::TextRun const& run : fragment.runs) {
        if (!out.empty() && run.baseline_y != last_baseline)
            out += '\n';
        last_baseline = run.baseline_y;
        out += to_utf8(run.text);
    }
    for (layout::Fragment const& child : fragment.children)
        collect_text(child, out, last_baseline);
}

}
