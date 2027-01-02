#include "ui/BrowserImpl.h"

namespace sashfold::ui {

void Browser::Impl::mouse_move(int x, int y)
{
    if (builtin_chooser) {
        builtin_chooser->layout(layout_chrome().content, chooser_look());
        builtin_chooser->mouse_move(x, y);
        dirty.mark();
        return;
    }
    if (page_buttons == 0 && !selecting && downloads_panel_placed()) {
        if (downloads_panel->bounds().contains(x, y)) {
            mouse_x = x;
            mouse_y = y;
            hover = Hover::None;
            hover_link.reset();
            if (downloads_panel->hover(x, y))
                dirty.mark();
            return;
        }
        if (downloads_panel->leave()) {
            downloads_panel_until = std::max(downloads_panel_until, script_now() + downloads_panel_after_ms);
            dirty.mark();
        }
    }
    if (picker_placed()) {
        mouse_x = x;
        mouse_y = y;
        if (picker_held) {
            open_picker->picker->drag(x, y);
            picker_acted();
        } else if (open_picker->picker->hover(x, y)) {
            dirty.mark();
        }
        return;
    }
    // Over an extension's popup, or dragging from it, the pointer is
    // its page's; it is told when the pointer leaves.
    if (Tab* const its = panel_tab()) {
        if (on_panel(x, y) || panel->buttons != 0) {
            auto const [px, py] = to_panel(x, y);
            panel->pointer_on = true;
            mouse_x = x; // where the pointer is, for the shape it takes
            mouse_y = y;
            tell_page(*its, news::PointerMoved { px, py, false }, true);
            return;
        }
        if (panel->pointer_on) {
            panel->pointer_on = false;
            tell_page(*its, news::PointerMoved { -1, -1, false });
        }
    }
    // Its side panel the same; a drag of its edge makes it wider or
    // narrower, and its cross lights under the pointer.
    if (dock) {
        // (Where the pointer is, for the shape it takes over the panel.)
        ChromeLayout const c = layout_chrome();
        if (dock->sizing || dock->buttons != 0 || c.dock.contains(x, y) || dock_edge_rect(c).contains(x, y)) {
            mouse_x = x;
            mouse_y = y;
        }
        if (dock->sizing) {
            dock_width = std::clamp(static_cast<int>(static_cast<float>(width - x) / scale), 240, 640);
            dirty.mark();
            return;
        }
        bool const on_close = dock_close_rect(c).contains(x, y);
        if (on_close != dock->close_hot) {
            dock->close_hot = on_close;
            dirty.mark();
        }
        if (Tab* const its = dock_tab()) {
            if (dock_page_rect(c).contains(x, y) || dock->buttons != 0) {
                auto const [px, py] = to_dock(c, x, y);
                dock->pointer_on = true;
                tell_page(*its, news::PointerMoved { px, py, false }, true);
                return;
            }
            if (dock->pointer_on) {
                dock->pointer_on = false;
                tell_page(*its, news::PointerMoved { -1, -1, false });
            }
        }
    }
    if (front_dialog() && (dialog_sheet.bounds().contains(x, y) || layout_chrome().content.contains(x, y))) {
        dialog_sheet.mouse_move(x, y);
        dirty.mark();
        return;
    }
    if (front_key_sheet() && (key_sheet.bounds().contains(x, y) || layout_chrome().content.contains(x, y))) {
        key_sheet.mouse_move(x, y);
        dirty.mark();
        return;
    }
    if (key_settings_up() && (key_settings.bounds().contains(x, y) || layout_chrome().content.contains(x, y))) {
        key_settings.mouse_move(x, y);
        dirty.mark();
        return;
    }
    update_hover(x, y);
    // A press held on the address bar: the selection follows the pointer.
    if (address_dragging && address_focus) {
        address_move(address_place_at(x), true);
        dirty.mark();
        return;
    }
    if (carry_moved(x, y))
        return;
    // Out of the window with the button held: a page's drag under way
    // goes on as the desktop's (Wayland and Windows keep a held button's
    // pointer the window's, wherever it goes).
    bool const outside = x < 0 || y < 0 || x >= width || y >= height;
    if (pages_in_engines) {
        // A thumb or a selection being dragged is the page's.
        if ((page_buttons & 2) != 0) {
            if (!page_drag_data.empty() && page_link_over_bookmarks(x, y, page_drag_data))
                return;
            auto const [px, py] = to_page(x, y);
            if (outside && drag_out_starter)
                tell_front(news::Act { news::Act::What::DragLeftWindow });
            else
                tell_front(news::PointerMoved { px, py, true });
        }
        return;
    }
    if (outside && drag_op && !drag_op->external && drag_out_starter) {
        drag_left_window();
        return;
    }
    if (media_drag) {
        if (Tab* const tab = active_tab(); tab && tab->document) {
            if (std::optional<std::pair<float, float>> const point = page_point(x, y))
                drag_media_controls(*tab, point->first);
            else
                drag_media_controls(*tab, static_cast<float>(x - layout_chrome().content.x));
        }
        return;
    }
    if (devtools.resizing) {
        drag_devtools(y);
        return;
    }
    if (bar_drag) {
        Tab* const tab = active_tab();
        ChromeLayout const c = layout_chrome();
        layout::Fragment const* const box
            = tab ? fragment_for(tab->layout.root, bar_drag->box) : nullptr;
        if (box) {
            // The pointer may leave the bar; the thumb follows it along
            // its own axis all the same, which is what a drag means.
            drag_bar_to(*tab, *box, bar_drag->vertical, bar_drag->grab,
                static_cast<float>(x - c.content.x),
                static_cast<float>(y - c.content.y + tab->scroll_y));
        }
        return;
    }
    if (drag_op && !drag_op->external && drag_op->realm) {
        Tab const* const front = active_tab();
        if (front && realm_alive(*front, drag_op->realm) && drag_op->realm->dragging()
            && page_link_over_bookmarks(x, y, drag_op->realm->drag_data()))
            return;
    }
    if (drag_op) {
        drag_moved(x, y);
        return;
    }
    if (field_drag) {
        if (Tab* const tab = active_tab(); tab && tab->document)
            drag_in_text_control(*tab, x, y);
        return;
    }
    if (list_drag) {
        if (Tab* const tab = active_tab(); tab && tab->document)
            drag_in_list_box(*tab, y);
        return;
    }
    if (slider_drag) {
        if (Tab* const tab = active_tab(); tab && tab->document)
            drag_slider(*tab, x, y);
    }
    if (drag_candidate) {
        int const threshold = static_cast<int>(std::lround(4 * scale));
        if (std::abs(x - drag_candidate->x) >= threshold || std::abs(y - drag_candidate->y) >= threshold) {
            if (begin_drag()) {
                drag_moved(x, y);
                return;
            }
        }
    }
    if (!selecting)
        return;
    Tab* const tab = active_tab();
    if (!tab || !tab->selection)
        return;
    // The drag may leave the content area: the point is held to its edges.
    ChromeLayout const c = layout_chrome();
    float const px = static_cast<float>(std::clamp(x, c.content.x, c.content.x + c.content.width - 1)
        - c.content.x);
    float const py = static_cast<float>(std::clamp(y, c.content.y, c.content.y + c.content.height - 1)
        - c.content.y + tab->scroll_y);
    if (tab->selection_frame) {
        // A selection in a frame follows the pointer in that document,
        // past the frame's edges too.
        std::vector<FrameStep> const chain = frames_to(*tab, tab->selection_frame);
        if (chain.empty())
            return;
        auto const [ox, oy] = origin_of(chain);
        if (std::optional<TextPosition> const focus = position_at(chain.back().view->runs, px - ox, py - oy);
            focus && !(*focus == tab->selection->focus)) {
            tab->selection->focus = *focus;
            if (editing_drag)
                push_selection(*tab); // an editor's: its document's selection too
            repaint_frames(*tab, chain);
        }
        return;
    }
    if (std::optional<TextPosition> const focus = position_at(tab->runs, px, py);
        focus && !(*focus == tab->selection->focus)) {
        tab->selection->focus = *focus;
        push_selection(*tab);
        dirty.mark();
    }
}

void Browser::Impl::mouse_up(int button)
{
    dialog_sheet.mouse_up(); // (a selection dragged in a page's prompt)
    if (std::exchange(downloads_panel_held, false))
        return;
    if (std::exchange(picker_held, false)) {
        if (open_picker)
            open_picker->picker->release();
        return;
    }
    // A drag of the side panel's edge ends; its cross closes it when the
    // button comes up still on it; a button that went down on its page
    // comes up on it.
    if (dock && dock->sizing) {
        dock->sizing = false;
        dirty.mark();
        return;
    }
    if (dock && dock->close_pressed) {
        bool const still_on = dock->close_hot;
        dock->close_pressed = false;
        if (still_on)
            close_dock();
        dirty.mark();
        return;
    }
    if (dock && (dock->buttons & (1 << button)) != 0) {
        dock->buttons &= ~(1 << button);
        if (Tab* const its = dock_tab())
            tell_page(*its, news::PointerReleased { button });
        dirty.mark();
        return;
    }
    // A button that went down on an extension's popup comes up on it.
    if (panel && (panel->buttons & (1 << button)) != 0) {
        panel->buttons &= ~(1 << button);
        if (Tab* const its = panel_tab())
            tell_page(*its, news::PointerReleased { button });
        dirty.mark();
        return;
    }
    if (button == 1)
        address_dragging = false;
    if (button == 1 && carry) {
        bool const carried = carry->under_way;
        bool const from_page = carry->from == BookmarkCarry::From::Page;
        drop_carry();
        if (carried && from_page) {
            // The page's drag ends with nothing dropped on the page; the
            // button's coming up is told to it below, as ever.
            if (pages_in_engines)
                tell_front(news::Act { news::Act::What::CancelDrag });
            else if (drag_op)
                cancel_drag();
        } else if (carried) {
            menu_press_button = 0;
            pressed = Hover::None;
            dirty.mark();
            return;
        }
    }
    // The button came up here: no desktop drag holds the pointer (while
    // one does, it is the compositor's), so one handed over and never
    // taken up — refused, or lost — ends with nothing done.
    if (drag_out_open && button == 1)
        drag_out_ended("none");
    if (button == 1 && media_drag) {
        if (Tab* const tab = active_tab())
            release_media_controls(*tab);
        else
            media_drag.reset();
    }
    if (pages_in_engines && (page_buttons & (1 << button)) != 0) {
        page_buttons &= ~(1 << button);
        tell_front(news::PointerReleased { button });
    }
    if (button == 1 && drag_op) {
        finish_drag();
        drag_candidate.reset();
        pressed_realm = nullptr; // no mouseup or click after a drag
        if (pressed != Hover::None) {
            pressed = Hover::None;
            dirty.mark();
        }
        return;
    }
    if (button == 1 && drag_candidate) {
        // A press in the selection that did not become a drag does now
        // what a press does: the caret, or the selection let go.
        bool const in_selection = drag_candidate->kind == "selection";
        bool const in_field = drag_candidate->field != nullptr;
        drag_candidate.reset();
        if (in_field && !pages_in_engines) {
            if (Tab* const tab = active_tab(); tab && tab->document) {
                press_in_text_control(*tab, mouse_x, mouse_y, false);
                field_drag.reset();
            }
        } else
        if (in_selection && !pages_in_engines) {
            if (Tab* const tab = active_tab(); tab && tab->document) {
                std::optional<PageHit> const hit = page_hit(mouse_x, mouse_y);
                if (!(hit && hit->element && press_in_editing_host(*tab, *hit->element, mouse_x, mouse_y, false)))
                    clear_selection(*tab);
            }
        }
    }
    if (button == 1 && field_drag) {
        if (Tab* const tab = active_tab(); tab && tab->document)
            end_text_control_drag(*tab);
        field_drag.reset();
    }
    spin_hold.reset();
    if (button == 1 && slider_drag) {
        if (Tab* const tab = active_tab(); tab && tab->document)
            end_slider_drag(*tab);
        slider_drag.reset();
    }
    if (button == 1 && list_drag) {
        if (Tab* const tab = active_tab(); tab && tab->document)
            end_list_drag(*tab);
        list_drag.reset();
    }
    if (button == 1) {
        selecting = false;
        editing_drag = false;
        if (devtools.resizing) {
            devtools.resizing = false;
            share_devtools();
            dirty.mark();
        }
        bar_drag.reset();
        if (pressed != Hover::None) {
            pressed = Hover::None;
            dirty.mark();
        }
    }
    // The button that opened a menu, let go over one of its items after
    // a slide there, chooses it: press, slide, release. A click's own
    // few pixels of travel are no slide — a menu opens with its first
    // item a hair from the pointer, and a shaky click must not choose it.
    if (button == menu_press_button) {
        menu_press_button = 0;
        int const travelled = std::abs(mouse_x - menu_press_x) + std::abs(mouse_y - menu_press_y);
        int const slide = static_cast<int>(std::lround(12 * scale));
        if (!menus.empty() && hover == Hover::MenuRow && travelled >= slide)
            choose_menu_item_at(hover_level, hover_index, false);
    }
    release_on_page(button);
}

void Browser::Impl::mouse_down(int x, int y, int button, platform::Modifiers const& modifiers)
{
    drop_field_problem();
    if (builtin_chooser) {
        builtin_chooser->layout(layout_chrome().content, chooser_look());
        builtin_chooser->mouse_down(x, y, button, modifiers);
        dirty.mark();
        return;
    }
    if (downloads_panel_placed()) {
        if (downloads_panel->bounds().contains(x, y)) {
            downloads_panel_held = true;
            if (button == 1) {
                downloads_panel_taken = true;
                downloads_seen = download_list->additions();
                downloads_panel->press(x, y);
                downloads_panel_acted();
            }
            return;
        }
        // Off it the press closes it. Where the reader had it open, and
        // on its own button, that is all the press does.
        bool const done = downloads_panel_taken || layout_chrome().downloads_button.contains(x, y);
        close_downloads_panel();
        if (done)
            return;
    }
    if (picker_placed()) {
        // Off the picker the press closes it, and does nothing more.
        if (!open_picker->picker->bounds().contains(x, y)) {
            close_picker();
            return;
        }
        if (button == 1) {
            picker_held = true;
            open_picker->picker->press(x, y);
            picker_acted();
        }
        return;
    }
    // An extension's popup takes a press on it. A press anywhere else
    // closes it, as a press off a menu closes the menu; on its own
    // button that is all the press does.
    if (panel) {
        if (Tab* const its = on_panel(x, y) ? panel_tab() : nullptr) {
            auto const [px, py] = to_panel(x, y);
            panel->buttons |= 1 << button;
            note_activation();
            tell_page(*its, news::PointerPressed { px, py, button, held_keys(modifiers), std::nullopt });
            dirty.mark();
            return;
        }
        std::optional<std::size_t> const on_button = extension_button_at(layout_chrome(), x, y);
        bool const its_own = on_button && *on_button == panel->button;
        // (Its extension's question is answered with it still open: it
        // is the popup that is waiting for the answer.)
        if (access_asks.empty() || !layout_chrome().permission_bar.contains(x, y))
            close_panel();
        if (its_own)
            return;
    }
    // An extension's side panel: a press on its page is the page's and
    // gives it the keyboard, one on its cross closes it when it is let
    // go there, one on its edge begins a drag that sizes it. A press
    // anywhere else takes the keyboard back for the window.
    if (dock) {
        ChromeLayout const c = layout_chrome();
        if (button == 1 && dock_edge_rect(c).contains(x, y)) {
            dock->sizing = true;
            return;
        }
        if (c.dock.contains(x, y)) {
            if (button == 1 && dock_close_rect(c).contains(x, y)) {
                dock->close_pressed = true;
                dock->close_hot = true;
            } else if (Tab* const its = dock_page_rect(c).contains(x, y) ? dock_tab() : nullptr) {
                auto const [px, py] = to_dock(c, x, y);
                dock->buttons |= 1 << button;
                dock->keys = true;
                note_activation();
                tell_page(*its, news::PointerPressed { px, py, button, held_keys(modifiers), std::nullopt });
            }
            dirty.mark();
            return;
        }
        dock->keys = false;
    }
    // So is a page's question.
    if (front_dialog() && (dialog_sheet.bounds().contains(x, y) || layout_chrome().content.contains(x, y))) {
        if (button == 1 && dialog_sheet.bounds().contains(x, y)) {
            blur_address();
            act_on_dialog(dialog_sheet.mouse_down(x, y, modifiers.shift));
        }
        dirty.mark();
        return;
    }
    // A security key's sheet is modal to its tab: a press on it is its,
    // and one on the page under it is nobody's.
    if (front_key_sheet() && (key_sheet.bounds().contains(x, y) || layout_chrome().content.contains(x, y))) {
        if (button == 1 && key_sheet.bounds().contains(x, y))
            act_on_key_sheet(key_sheet.mouse_down(x, y));
        dirty.mark();
        return;
    }
    // The key settings are modal to the window's content likewise.
    if (key_settings_up() && (key_settings.bounds().contains(x, y) || layout_chrome().content.contains(x, y))) {
        if (button == 1 && key_settings.bounds().contains(x, y))
            key_settings.mouse_down(x, y);
        dirty.mark();
        return;
    }
    if (carry) {
        // Another button while something is carried gives the carrying up.
        bool const was_under_way = carry->under_way;
        end_carry();
        if (was_under_way)
            return;
    }
    page_drag_data.clear(); // a new press: no page's drag is under way yet
    update_hover(x, y);
    // A press on a link opens a connection to its origin while the button
    // is still down, as Chromium and Firefox do: the navigation the
    // release starts finds the handshake done or under way.
    if (button == 1 && hover == Hover::Content && hover_link && (hover_link->scheme == "http" || hover_link->scheme == "https")) {
        if (Tab const* const front = active_tab(); front && front->current())
            loader.preconnect(*hover_link, front->current()->final_url, false, front->container);
    }
    note_activation();
    menu_press_button = 0;
    if (Tab const* const front = active_tab(); pages_in_engines && front && front->page_menu_open && hover != Hover::Content) {
        // A press off the page closes the page's menu, and — as with a
        // menu of the shell's — does nothing more, but for a right click.
        tell_front(news::CloseMenus {});
        if (button != 3)
            return;
    }
    if (!menus.empty()) {
        // An open menu takes the press: on an item it chooses it, on
        // the menu's own box it does nothing, and anywhere else it
        // closes the menus and does nothing more — but for a right
        // click, which asks for the menu of where it landed.
        if (hover == Hover::MenuRow) {
            // One of the reader's bookmarks is chosen when the button
            // comes up on it, so that it can be carried off instead.
            if (std::uint64_t const bookmark = menus[hover_level].items[hover_index].bookmark; button == 1 && bookmark != 0) {
                BookmarkCarry held;
                held.id = bookmark;
                held.from = BookmarkCarry::From::Menu;
                held.menu_level = hover_level;
                held.menu_row = hover_index;
                held.copies = modifiers.ctrl;
                press_to_carry(std::move(held), x, y);
                return;
            }
            choose_menu_item_at(hover_level, hover_index, false);
            return;
        }
        if (hover == Hover::MenuScroll) {
            // A press on a strip: a few rows that way.
            scroll_menu(hover_level, hover_index == 0 ? -3 : 3);
            menu_scroll_from = script_now();
            return;
        }
        if (hover == Hover::Menu)
            return;
        close_menus();
        if (button != 3)
            return;
    }
    if (button == 3 && pages_in_engines && hover == Hover::Content && !palette_open) {
        // The page's own menu, or what its script makes of the click.
        press_page(x, y, button, modifiers);
        dirty.mark();
        return;
    }
    if (button == 3) {
        open_menu_at(x, y, modifiers.shift);
        if (!menus.empty()) {
            menu_press_button = button;
            menu_press_x = x;
            menu_press_y = y;
        }
        dirty.mark();
        return;
    }
    if (button == 1) {
        // The frame the shell draws: a press in the band along the
        // window's edges resizes it, before anything under the band.
        if (window_controls) {
            if (Browser::WindowRequest const edge = resize_edge_at(x, y); edge != Browser::WindowRequest::None) {
                window_request = edge;
                return;
            }
        }
        // A press outside the palette closes it; one on a row runs the row.
        if (palette_open && hover != Hover::Palette && hover != Hover::PaletteRow)
            close_palette();
        pressed = hover; // a toolbar button paints itself held until the button comes up
        if (chrome_focus) {
            chrome_focus.reset(); // the pointer takes the keyboard's place
            dirty.mark();
        }
        if (hover != Hover::PermissionAllow && hover != Hover::PermissionBlock && hover != Hover::PermissionClose)
            question_focus.reset(); // a press elsewhere takes the keyboard with it
        switch (hover) {
        case Hover::Palette: break;
        case Hover::PaletteRow: run_palette_match(palette_first_shown() + hover_index); break;
        case Hover::TabClose: request_close(hover_index); break;
        case Hover::Tab:
            select_tab(hover_index);
            // Taken down to the bookmarks bar, the tab's page is bookmarked there.
            if (Tab const* const taken = active_tab()) {
                if (std::optional<std::pair<std::string, std::string>> const page = page_to_bookmark(*this, *taken)) {
                    BookmarkCarry held;
                    held.from = BookmarkCarry::From::Tab;
                    held.title = page->first;
                    held.url = page->second;
                    press_to_carry(std::move(held), x, y);
                }
            }
            break;
        case Hover::NewTab: new_tab(); break;
        case Hover::Minimize: window_request = Browser::WindowRequest::Minimize; break;
        case Hover::Maximize: window_request = Browser::WindowRequest::ToggleMaximize; break;
        case Hover::WindowClose: request_close_window(); break;
        case Hover::DragHandle: window_request = Browser::WindowRequest::Move; break;
        case Hover::Back: go(-1); break;
        case Hover::Forward: go(+1); break;
        case Hover::Reload: reload_or_stop(); break;
        case Hover::Home: go_home(); break;
        case Hover::SiteButton: open_site_menu(); break;
        case Hover::Reader: toggle_reader(); break;
        case Hover::Star: bookmark_page(); break;
        case Hover::Downloads: open_downloads_panel(true); break;
        case Hover::ExtensionButton: press_extension_button(hover_index); break;
        case Hover::Bookmark: {
            // A bookmark opens when the button comes up on it, and is
            // carried when the pointer moves first; a folder's menu
            // drops at once, and the folder is carried by a move that
            // does not go down into it.
            ChromeLayout const bar = layout_chrome();
            BookmarkNode const* const node
                = hover_index < bar.bookmark_ids.size() ? bookmarks.find(bar.bookmark_ids[hover_index]) : nullptr;
            if (!node)
                break;
            BookmarkCarry held;
            held.id = node->id;
            held.from = BookmarkCarry::From::Bar;
            held.folder_button = node->folder;
            held.opens_in_tab = modifiers.ctrl;
            held.copies = modifiers.ctrl;
            bool const folder = node->folder;
            press_to_carry(std::move(held), x, y);
            if (folder) {
                open_bar_folder(bar, hover_index);
                if (!menus.empty()) {
                    menu_press_button = button;
                    menu_press_x = x;
                    menu_press_y = y;
                }
            }
            break;
        }
        case Hover::BookmarksOverflow:
            press_bookmark_under(hover, hover_index, 1);
            if (!menus.empty()) {
                menu_press_button = button;
                menu_press_x = x;
                menu_press_y = y;
            }
            break;
        case Hover::BookmarksBar: break;
        case Hover::MenuButton:
            open_main_menu();
            if (!menus.empty()) {
                menu_press_button = button;
                menu_press_x = x;
                menu_press_y = y;
            }
            break;
        case Hover::Menu: // no menu is open here: the block above answered
        case Hover::MenuScroll:
        case Hover::MenuRow: break;
        case Hover::Address:
            // The first press takes the keyboard and selects it all, as
            // in every browser; a press on the field that has it places
            // the caret, and Shift with it extends the selection.
            if (Tab const* const front = active_tab(); !address_focus && front && address_mark(layout_chrome()).contains(x, y)) {
                // The mark at its head stands for the page: carried to
                // the bookmarks bar, the page is bookmarked there.
                if (std::optional<std::pair<std::string, std::string>> const page = page_to_bookmark(*this, *front)) {
                    BookmarkCarry held;
                    held.from = BookmarkCarry::From::Address;
                    held.title = page->first;
                    held.url = page->second;
                    press_to_carry(std::move(held), x, y);
                    break;
                }
            }
            if (!address_focus)
                focus_address(true);
            else
                press_in_address(x, modifiers.shift);
            break;
        case Hover::ZoomChip: step_zoom(0); break;
        case Hover::Suggestion:
            accept_suggestion(hover_index, !modifiers.ctrl ? "currentTab" : modifiers.shift ? "newForegroundTab" : "newBackgroundTab");
            break;
        case Hover::FindBox:
            blur_address();
            focus_find(true);
            break;
        case Hover::PermissionAllow:
            if (question_wait().count() == 0)
                answer_question(true);
            break;
        case Hover::PermissionBlock: answer_question(false); break;
        case Hover::PermissionClose: answer_question(std::nullopt); break;
        case Hover::PermissionBar: break;
        case Hover::DevtoolsEdge:
            devtools.resizing = true;
            devtools.held = y - layout_chrome().devtools.y;
            break;
        case Hover::DevtoolsTree:
        case Hover::DevtoolsPanel:
            blur_address();
            blur_find();
            press_devtools(x, y);
            break;
        case Hover::Content:
            blur_address();
            blur_find();
            if (pages_in_engines) {
                press_page(x, y, button, modifiers);
                break;
            }
            // A bar is drawn over the content, so it answers first: a
            // thumb is taken hold of, the track beside it moves a
            // scrollport at a time.
            if (Tab* const tab = active_tab()) {
                std::optional<std::pair<float, float>> const point = page_point(x, y);
                std::optional<BarHit> const hit
                    = point ? bar_at(tab->layout.root, point->first, point->second, tab->scrolls)
                            : std::nullopt;
                if (hit) {
                    tab->scroller = hit->box->element;
                    if (hit->on_thumb)
                        bar_drag = BarDrag { hit->box->element, hit->vertical, hit->grab };
                    else
                        page_bar(*tab, *hit);
                    break;
                }
            }
            devtools.focus = DevtoolsFocus::None;
            if (devtools_open && devtools.picking) {
                // The press says which element to inspect, and nothing to the page.
                if (Tab* const tab = active_tab())
                    pick_at(*tab, x, y);
                break;
            }
            // The page hears the click first — the frame's document, for
            // a click inside a frame — and preventDefault keeps the shell
            // from following a link or toggling a control.
            if (Tab* const tab = active_tab(); tab && tab->document) {
                std::optional<std::pair<float, float>> const point = page_point(x, y);
                std::vector<FrameStep> const chain
                    = point ? frames_at(*tab, point->first, point->second) : std::vector<FrameStep> {};
                FrameView* const view = chain.empty() ? nullptr : chain.back().view;
                bindings::Realm* const realm = view ? view->realm : tab->realm.get();
                if (point && realm) {
                    layout::Fragment const& root = view ? view->layout.root : tab->layout.root;
                    float const px = view ? chain.back().x : point->first;
                    float const py = view ? chain.back().y : point->second;
                    if (on_unseen_extension_part(*tab, point->first, point->second, chain)) {
                        pressed_realm = nullptr;
                        tab->status = "The page hides part of an extension here, so your click was ignored";
                        tab->log("error: a press on part of an extension that the page hides was ignored");
                        dirty.mark();
                        break;
                    }
                    if (dom::Element const* const target = target_at(root, px, py, view ? view->styles : tab->styles)) {
                        ChromeLayout const chrome = layout_chrome();
                        bindings::MouseInit init;
                        init.client_x = static_cast<int>(std::lround(
                            to_css_px(*tab, view ? px : static_cast<float>(x - chrome.content.x))));
                        init.client_y = static_cast<int>(std::lround(to_css_px(*tab, 
                            view ? py - static_cast<float>(view->scroll_y) : static_cast<float>(y - chrome.content.y))));
                        init.ctrl = modifiers.ctrl;
                        init.shift = modifiers.shift;
                        init.alt = modifiers.alt;
                        dom::Element& element = const_cast<dom::Element&>(*target);
                        script_started = std::chrono::steady_clock::now();
                        // The press: pointerdown and mousedown now; the
                        // click, and what it does, when the button
                        // comes up (mouse_up → release_on_page).
                        pressed_realm = realm;
                        pressed_at_x = x;
                        pressed_at_y = y;
                        pressed_client = { init.client_x, init.client_y };
                        press_modifiers = modifiers;
                        bool const proceed = realm->pointer_pressed(element, init);
                        ensure_fresh(*tab);
                        dirty.mark();
                        if (!proceed || !tab->document)
                            break;
                        update_hover(x, y); // the page may have changed under the pointer
                        // An element's own controls answer a press the page
                        // left alone; it takes the focus as a click does.
                        if (button == 1 && !view && press_media_controls(*tab, point->first, point->second)) {
                            press_focus(x, y);
                            break;
                        }
                    }
                }
            }
            // A press that may begin a drag: on a link, a picture or an
            // element made draggable, or in the selection — which then
            // stays selected until the release shows it was a click.
            drag_candidate.reset();
            if (button == 1 && !modifiers.shift) {
                if (Tab* const tab = active_tab(); tab && tab->document) {
                    drag_candidate = drag_candidate_at(*tab, x, y);
                    if (drag_candidate && drag_candidate->kind == "selection")
                        break;
                }
            }
            // A press in an editing host puts the caret there — the
            // page's, or one in the frame under the pointer.
            if (Tab* const tab = active_tab(); tab && tab->document) {
                std::optional<std::pair<float, float>> const point = page_point(x, y);
                std::vector<FrameStep> const chain = point ? frames_at(*tab, point->first, point->second) : std::vector<FrameStep> {};
                dom::Element const* const target = !point ? nullptr
                    : chain.empty() ? target_at(tab->layout.root, point->first, point->second, tab->styles)
                                    : target_at(chain.back().view->layout.root, chain.back().x, chain.back().y, chain.back().view->styles);
                if (target && press_in_editing_host(*tab, *target, x, y, modifiers.shift))
                    break;
            }
            if (Tab* const tab = active_tab(); tab && tab->document && press_side_button(*tab, x, y))
                break;
            // A press in a text field: the caret there, a word or the
            // line with a second or third, a selection with a drag.
            if (Tab* const tab = active_tab(); tab && tab->document && press_in_text_control(*tab, x, y, modifiers.shift))
                break;
            // A drop-down opens, a list box begins choosing.
            if (Tab* const tab = active_tab(); tab && tab->document && press_in_control(*tab, x, y, modifiers))
                break;
            // What a press does on its own: the focus leaves a control
            // pressed outside of, and a drag on plain text starts a
            // selection. A control's activation and a link's following
            // wait for the click, at the release — but a button or a box
            // has the focus from the press on it (a label's press leaves
            // the focus where it is until its click).
            if (dom::Element const* const control = control_at(x, y)) {
                Tab* const tab = active_tab();
                std::optional<Rect> const at = tab && tab->document ? control_rect(*tab, *control) : std::nullopt;
                if (at ? at->contains(x, y) : layout::lays_out_contents(*control))
                    press_focus(x, y);
            } else {
                press_focus(x, y);
                if (!hover_link) {
                    if (Tab* const tab = active_tab())
                        start_selection(*tab, x, y);
                }
            }
            break;
        case Hover::None: blur_address(); break;
        }
    } else if (button == 2) {
        if (pages_in_engines && hover == Hover::Content) {
            press_page(x, y, button, modifiers);
        } else if (hover == Hover::Content && hover_link) {
            // The middle button: a tab of its own, as Ctrl with a click.
            net::Url const url = *hover_link; // the hover moves with the tabs
            SentBy const by = active_tab() ? sender_of(*active_tab(), url, link_under_pointer(*active_tab())) : SentBy {};
            if (modifiers.shift)
                open_in_front(url, by);
            else
                open_in_new_tab(url, by);
        } else if (hover == Hover::Tab || hover == Hover::TabClose) {
            request_close(hover_index);
        } else if (hover == Hover::Bookmark) {
            press_bookmark_under(hover, hover_index, 2); // a tab of its own, as a link's is
        }
    }
    dirty.mark();
}

void Browser::Impl::open_in_new_tab(net::Url const& url, SentBy by)
{
    Tab const* const from = active_tab();
    open_tab_beside(from ? from->container : std::string(), url, active, settings_for_page().open_tabs_in_front, nullptr, std::nullopt, std::move(by));
}

void Browser::Impl::open_in_front(net::Url const& url, SentBy by)
{
    Tab const* const from = active_tab();
    open_tab_beside(from ? from->container : std::string(), url, active, true, nullptr, std::nullopt, std::move(by));
}

void Browser::Impl::open_tab_beside(std::string const& container, net::Url const& url, std::size_t opener, bool to_front,
    std::shared_ptr<bindings::OpenerLink> link, std::optional<PostedForm> post, SentBy by)
{
    if (engine_self) {
        // A tab is the shell's to open, beside the tab whose page asked.
        asks::OpenTabBeside asked { container, url.serialize(), to_front, 0, std::nullopt, by.address, by.opaque, by.referrer };
        if (link) {
            std::lock_guard<std::mutex> const lock(engine_self->mutex);
            asked.link = ++engine_self->last_link;
            if (engine_self->away) {
                bindings::opener_link_named(*link, { engine_self->number, asked.link });
                engine_self->away->offers_link({ engine_self->number, asked.link }, link);
            } else {
                engine_self->links_offered[asked.link] = std::move(link);
            }
        }
        if (post)
            asked.form = asks::OpenTabBeside::Form { std::move(post->content_type), std::move(post->body), std::move(post->origin) };
        ask_shell(asked);
        link_up(link, false); // (after the window knows of it)
        return;
    }
    if (to_front)
        blur_address();
    Tab tab;
    tab.container = container;
    tab.opener_link = std::move(link);
    if (opener < tabs.size()) {
        tab.window = tabs[opener].window;
        tab.opener_tab = tab_id(tabs[opener]);
        tab.returns_to_opener = true;
        if (Engine const* const from = tab.opener_link ? tabs[opener].engine.get() : nullptr; from && from->site)
            tab.begins_as = from->site->is();
    }
    tab.history.push_back(blank_entry());
    // The run is the tab in front's: a tab behind it that opens a window
    // neither reads it nor adds to it.
    bool const from_front = !to_front && opener == active;
    std::size_t const run = from_front ? opened_beside : 0;
    // Beside its opener — after the pinned tabs, where the opener is one.
    std::size_t const position
        = std::max(tabs.empty() ? 0 : std::min(opener, tabs.size() - 1) + 1 + run, pinned_count());
    std::size_t const at = insert_tab(position, std::move(tab), to_front);
    if (from_front)
        opened_beside = run + 1;
    for (Tab& from : tabs) {
        if (from.id != 0 && from.id == tabs[at].opener_tab)
            tell_navigation_target(from, tabs[at], url);
    }
    render(tabs[at]);
    if (to_front)
        sync_address();
    queue(at, url, Mode::Push, false, std::move(post), false, std::move(by));
}

void Browser::Impl::open_tab_in(std::string const& container, net::Url const& url)
{
    if (engine_self) {
        ask_shell(asks::OpenTab { url.serialize(), container, false });
        return;
    }
    blur_address();
    add_blank_tab(container);
    queue(active, url, Mode::Push);
}

void Browser::Impl::scroll_by(int delta)
{
    Tab* const tab = active_tab();
    if (!tab)
        return;
    if (tab->scroller_frame && scroll_frame_by(*tab, frames_to(*tab, tab->scroller_frame), delta))
        return;
    if (layout::Fragment const* const box = keyboard_scroller(*tab)) {
        if (scroll_box_by(*tab, *box, 0, static_cast<float>(delta)))
            return;
    }
    if (reader_scrolls(tab->layout))
        set_scroll(*tab, tab->scroll_y + delta);
}

bool Browser::Impl::reader_scrolls(layout::LayoutResult const& page)
{
    return page.viewport_overflow_y != css::Overflow::Hidden
        && page.viewport_overflow_y != css::Overflow::Clip;
}

void Browser::Impl::scroll_to_end(bool far_end)
{
    Tab* const tab = active_tab();
    if (!tab)
        return;
    if (tab->scroller_frame) {
        std::vector<FrameStep> const chain = frames_to(*tab, tab->scroller_frame);
        if (!chain.empty() && reader_scrolls(chain.back().view->layout)
            && scroll_frame_to(*tab, chain, far_end ? chain.back().view->max_scroll() : 0))
            return;
    }
    if (layout::Fragment const* const box = keyboard_scroller(*tab)) {
        layout::ScrollOffset const at = layout::scroll_of(*box, &tab->scrolls);
        if (scroll_box_to(*tab, *box,
                layout::ScrollOffset { at.x, far_end ? box->scroll_range_y : 0.0f }))
            return;
    }
    if (reader_scrolls(tab->layout))
        set_scroll(*tab, far_end ? max_scroll(*tab) : 0);
}

void Browser::Impl::wheel_at(int x, int y, int notches)
{
    int const delta = -notches * theme.scroll_step;
    if (wheel_to_page(x, y, 0, delta))
        scroll_pixels_at(x, y, delta);
}

bool Browser::Impl::wheel_to_page(int x, int y, int dx, int dy, bool ctrl)
{
    std::optional<PageHit> hit = page_hit(x, y);
    if (!hit || !hit->element || !hit->realm)
        return true;
    hit->init.ctrl = hit->init.ctrl || ctrl;
    Tab const* const front = active_tab();
    double const per_px = front ? static_cast<double>(page_scale(*front)) : 1.0;
    return hit->realm->wheel(*hit->element, hit->init, static_cast<double>(dx) / per_px, static_cast<double>(dy) / per_px);
}

void Browser::Impl::zoom_wheel_at(int x, int y, int notches)
{
    if (notches == 0)
        return;
    if (wheel_to_page(x, y, 0, -notches * theme.scroll_step, true))
        step_zoom(notches > 0 ? +1 : -1);
}

void Browser::Impl::zoom_scroll_at(int x, int y, int dy)
{
    if (!wheel_to_page(x, y, 0, dy, true)) {
        zoom_travel = 0;
        return;
    }
    zoom_travel += dy;
    int const step = std::max(1, 2 * theme.scroll_step);
    while (zoom_travel >= step) {
        step_zoom(-1);
        zoom_travel -= step;
    }
    while (zoom_travel <= -step) {
        step_zoom(+1);
        zoom_travel += step;
    }
}

void Browser::Impl::wheel_regions(Tab const& tab, std::vector<Rect>& out, bool& everywhere) const
{
    everywhere = tab.realm && tab.realm->wheel_listening_everywhere();
    std::unordered_set<dom::Element const*> listening;
    if (tab.realm) {
        for (dom::Element const* element : tab.realm->wheel_listening_elements())
            listening.insert(element);
    }
    dom::Element const* const root = tab.layout.root.element;
    std::function<void(layout::Fragment const&)> walk = [&](layout::Fragment const& box) {
        bool const listened = box.element && listening.contains(box.element);
        // (A box whose contents the window moves itself is the window's
        // to scroll: ScrollPicture::scrollers.)
        bool const windows_own = box.element && std::any_of(kept_scrollers.begin(), kept_scrollers.end(),
            [&](KeptScroller const& one) { return one.apart && one.element == box.element; });
        bool const scrolls = box.element && box.element != root && box.element->parent() != root && !windows_own
            && layout::is_scroll_container(box) && reader_can_scroll(box)
            && (box.scroll_extent_y() > 0 || box.scroll_extent_x() > 0 || holds_push(box));
        bool const lists = box.control && box.control->line_count > box.control->rows_shown;
        if (listened || scrolls || lists) {
            out.push_back(Rect { static_cast<int>(std::floor(box.x)), static_cast<int>(std::floor(box.y)),
                static_cast<int>(std::ceil(box.width)) + 1, static_cast<int>(std::ceil(box.height)) + 1 });
        }
        for (layout::Fragment const& child : box.children)
            walk(child);
    };
    walk(tab.layout.root);
    // A frame takes the wheel for its own document.
    for (auto const& [container, drawn] : tab.frames) {
        if (layout::Fragment const* const box = fragment_for(tab.layout.root, container))
            out.push_back(Rect { static_cast<int>(std::floor(box->x)), static_cast<int>(std::floor(box->y)),
                static_cast<int>(std::ceil(box->width)) + 1, static_cast<int>(std::ceil(box->height)) + 1 });
    }
}

void Browser::Impl::scroll_pixels_at(int x, int y, int delta)
{
    if (delta == 0)
        return;
    if (devtools_open && !pages_in_engines && layout_chrome().devtools.contains(x, y)) {
        scroll_devtools(x, y, delta);
        return;
    }
    Tab* const tab = active_tab();
    std::optional<std::pair<float, float>> const point = page_point(x, y);
    // A list box with rows out of sight scrolls by them.
    if (dom::Element const* const control = tab && tab->document && point ? control_at(x, y) : nullptr;
        control && layout::control_kind(*control) == layout::ControlKind::Select) {
        auto const [box, origin] = control_fragment(*tab, *control);
        if (box && box->control->line_count > box->control->rows_shown && !box->control->lines.empty()) {
            float const row = std::max(1.0f, box->control->lines.front().bottom - box->control->lines.front().top);
            list_travel = (delta > 0) == (list_travel > 0) ? list_travel + static_cast<float>(delta) : static_cast<float>(delta);
            int const rows = static_cast<int>(list_travel / row);
            bool const at_end = delta > 0 ? box->control->first_row + box->control->rows_shown >= box->control->line_count : box->control->first_row == 0;
            if (!at_end) {
                list_travel -= static_cast<float>(rows) * row;
                if (rows != 0)
                    scroll_list_box(*tab, *control, rows);
                return;
            }
            list_travel = 0;
        }
    }
    if (tab && point) {
        // A frame under the point takes the push first — a box inside
        // it, else its document — and passes it to the frame around it,
        // and on to the page, when it has no room left; the keyboard
        // follows whichever frame took it.
        std::vector<FrameStep> chain = frames_at(*tab, point->first, point->second);
        while (!chain.empty()) {
            FrameStep const& step = chain.back();
            bool held = false;
            layout::Fragment const* const inner = scroller_at(
                step.view->layout.root, step.x, step.y, static_cast<float>(delta), step.view->scrolls, held);
            if (held)
                return;
            std::optional<layout::ScrollOffset> const push
                = inner ? wheel_delta(*inner, static_cast<float>(delta), step.view->scrolls) : std::nullopt;
            dom::Element const* const container = step.container;
            if ((inner && push && scroll_frame_box_by(*tab, chain, *inner, push->x, push->y))
                || scroll_frame_by(*tab, chain, delta)) {
                tab->scroller = nullptr;
                tab->scroller_frame = container;
                return;
            }
            if (step.view->layout.root.style && holds_push(step.view->layout.root))
                return;
            chain.pop_back();
        }
        tab->scroller_frame = nullptr;
        bool held = false;
        layout::Fragment const* const box = scroller_at(
            tab->layout.root, point->first, point->second, static_cast<float>(delta), tab->scrolls, held);
        if (held)
            return;
        std::optional<layout::ScrollOffset> const step
            = box ? wheel_delta(*box, static_cast<float>(delta), tab->scrolls) : std::nullopt;
        if (box && step) {
            tab->scroller = box->element;
            scroll_box_by(*tab, *box, step->x, step->y);
            return;
        }
        tab->scroller = nullptr;
    }
    scroll_by(delta);
}

void Browser::Impl::key_down(KeyEvent const& key)
{
    if (carrying()) {
        // Escape gives the carrying up; no other key is anyone's meanwhile.
        if (key.key == Key::Escape)
            end_carry();
        return;
    }
    if (builtin_chooser) {
        builtin_chooser->layout(layout_chrome().content, chooser_look());
        builtin_chooser->key(key);
        dirty.mark();
        return;
    }
    if (downloads_panel_taken && downloads_panel_placed()) {
        // (A chord is a command of the window's, which goes on.)
        if (!key.ctrl && !key.alt) {
            downloads_panel->key(key);
            downloads_panel_acted();
            return;
        }
        close_downloads_panel();
    }
    if (picker_placed()) {
        if ((key.key == Key::F4 || key.key == Key::Up) && (key.key == Key::F4 || key.alt)) {
            close_picker();
            return;
        }
        open_picker->picker->key(key);
        picker_acted();
        return;
    }
    if (key.key == Key::Escape)
        drop_field_problem();
    if (!address_focus && !find_focus && !palette_open && menus.empty() && front_dialog()) {
        DialogSheetAction action;
        if (dialog_sheet.key(key, action)) {
            act_on_dialog(action);
            return;
        }
    }
    // The keys are a security key sheet's while it is up and the reader
    // is not in the address bar, the find bar or the palette.
    if (!address_focus && !find_focus && !palette_open && menus.empty() && front_key_sheet()) {
        KeySheetAction action;
        if (key_sheet.key(key, action)) {
            act_on_key_sheet(action);
            return;
        }
    }
    if (!address_focus && !find_focus && !palette_open && menus.empty() && key_settings_up() && key_settings.key(key)) {
        dirty.mark();
        return;
    }
    // Escape lets go of a drag: nothing is dropped.
    if (drag_op && key.key == Key::Escape && !pages_in_engines) {
        cancel_drag();
        return;
    }
    // A key scrolls, selects and moves through the page as it is laid
    // out for the window as it is now.
    if (Tab* const front = active_tab()) {
        ensure_fresh(*front);
        // A focused element a script took out of the page left the
        // focus to the viewport, and no event said so (HTML's node
        // removing steps): Tab goes on from the page's edge.
        if (front->controls.focused && !front->controls.focused->is_connected())
            front->controls.focused = nullptr;
    }
    clear_preedit();
    note_activation();
    // Esc leaves a page's full screen before the page or the shell sees
    // it: the way out the Fullscreen spec keeps for the reader.
    if (page_fullscreen() && key.key == Key::Escape) {
        leave_fullscreen();
        return;
    }
    // An open menu takes every key.
    if (!menus.empty()) {
        menu_key(key);
        return;
    }
    // And so does a menu of the page's own, or its link hints.
    if (Tab const* const front = active_tab(); pages_in_engines && front && front->page_modal) {
        key_to_page(key);
        return;
    }
    if (hints_active) {
        hint_key(key);
        return;
    }
    if (key.key == Key::F12
        || (key.ctrl && key.shift && key.key == Key::Letter && key.letter == U'I')) {
        toggle_devtools();
        return;
    }
    // Ctrl+Shift+C: the panel, with the next press on the page picking an element.
    if (key.ctrl && key.shift && !key.alt && key.key == Key::Letter && key.letter == U'C' && !address_focus && !find_focus) {
        start_picking();
        return;
    }
    if (!address_focus && !find_focus && !palette_open && devtools_key(key))
        return;
    // The palette takes every key while it is open.
    if (palette_open) {
        edit_palette(key);
        return;
    }
    if (key.ctrl && key.shift && key.key == Key::Letter && key.letter == U'P') {
        open_palette({});
        return;
    }
    // A page's question waiting under the toolbar is answered from the
    // keyboard too: Alt+Shift+A goes to it (Chrome's key for a prompt
    // that waits), and while it is there it has the keys.
    if (question_takes(key))
        return;
    // Escape stops the page in front where it is still loading, as its
    // button does; the key goes on to whoever else hears it.
    if (key.key == Key::Escape && !key.ctrl && !key.alt && !key.shift && !address_focus && !find_focus && !engine_self
        && front_loading())
        stop_loading(active);
    // A toolbar button with the keyboard takes its keys.
    if (chrome_key(key))
        return;
    // An extension's command: the extension's, and neither the page's
    // nor a shortcut of the window's — but for the few the window keeps
    // whatever anyone else wants of them (a tab opened, a tab closed).
    if ((key.ctrl || key.alt) && !address_focus && !find_focus && !(key.ctrl && reserved_chord(key)) && run_extension_command(key)) {
        dirty.mark();
        return;
    }
    // The page hears a key meant for it — not the shell's own chords —
    // at the focused control, else the document; preventDefault keeps
    // the shell's handling from running.
    if (pages_in_engines && !key.ctrl && !key.alt && !address_focus && !find_focus) {
        // The page's key: the page hears it, and what it leaves alone
        // its engine acts on — a field typed in, the page moved, a
        // reload.
        key_to_page(key);
        return;
    }
    if ((!key.ctrl || !reserved_chord(key)) && !key.alt && !address_focus && !find_focus) {
        if (Tab* const tab = active_tab(); tab && tab->realm && tab->document) {
            dom::Element const* const target = tab->controls.focused;
            script_started = std::chrono::steady_clock::now();
            bindings::Realm* const realm = target ? realm_for(*tab, *target) : tab->realm.get();
            bool const proceed = realm->dispatch_key_event(const_cast<dom::Element*>(target), "keydown",
                key_init_for(key));
            ensure_fresh(*tab);
            if (!proceed) {
                dirty.mark();
                return;
            }
            if (media_key(*tab, target, key))
                return;
        }
    }
    // Escape closes the popover or dialog the page opened last, before it
    // is anything else's.
    if (!pages_in_engines && key.key == Key::Escape && !key.ctrl && !key.alt && !address_focus && !find_focus && !palette_open) {
        if (Tab* const tab = active_tab(); tab && tab->realm && tab->document) {
            script_started = std::chrono::steady_clock::now();
            bindings::Realm* const inner = tab->controls.focused ? realm_for(*tab, *tab->controls.focused) : nullptr;
            if ((inner && inner->close_requested()) || (inner != tab->realm.get() && tab->realm->close_requested())) {
                ensure_fresh(*tab);
                relayout(*tab);
                dirty.mark();
                return;
            }
        }
    }
    // An editing host with the focus takes the keys that edit and move.
    if (!pages_in_engines && !address_focus && !find_focus && !palette_open) {
        if (Tab* const tab = active_tab(); tab && editing_key(*tab, key))
            return;
    }
    if (key.key == Key::Menu || (key.key == Key::F10 && key.shift)) {
        open_menu_by_keyboard();
        return;
    }
    if (key.ctrl && key.shift && key.key == Key::Letter && key.letter == U'Q') {
        request_close_window();
        return;
    }
    if (key.ctrl && key.key == Key::Letter) {
        switch (key.letter) {
        case U'L': focus_address(true); return;
        case U'T':
            if (key.shift)
                reopen_closed_tab(); // the tab closed last, back where it stood
            else
                new_tab();
            return;
        case U'U': view_source(); return;
        case U'D': bookmark_page(); return;
        case U'H': open_own_page("about:history"); return;
        case U'J': open_own_page("about:downloads"); return;
        case U'B':
            if (key.shift)
                toggle_bookmarks_bar();
            else if (pages_in_engines && !address_focus && !find_focus)
                key_to_page(key);
            return;
        case U'O':
            if (key.shift)
                open_bookmarks_page();
            return;
        case U'X':
            if (address_focus) {
                cut_address();
            } else if (pages_in_engines) {
                key_to_page(key);
            } else {
                cut_in_control();
            }
            return;
        case U'N':
            if (key.shift)
                new_private_tab(); // as in most browsers
            return;
        case U'E':
            if (key.shift)
                new_tab_in(next_container()); // the container after this tab's, round to the default
            else if (pages_in_engines)
                key_to_page(key);
            return;
        // Zoom. A page in an engine of its own hears the chord first,
        // and what it leaves alone comes back to the shell as a step.
        case U'=':
        case U'+':
        case U'-':
        case U'0':
            if (pages_in_engines && !address_focus && !find_focus)
                key_to_page(key);
            else
                step_zoom(key.letter == U'-' ? -1 : key.letter == U'0' ? 0 : +1);
            return;
        case U',': open_settings(); return;
        case U'W': request_close(active); return;
        case U'R': reload(); return;
        case U'A':
            if (address_focus) {
                address_select_all();
                dirty.mark();
            } else if (pages_in_engines) {
                key_to_page(key);
            } else if (Tab* const with_control = tab_with_focused_control()) {
                select_all_in_control(*with_control);
            } else if (Tab* const tab = active_tab()) {
                select_all_text(*tab);
            }
            return;
        // Ctrl+C and Ctrl+V are keys the page hears too (editors watch
        // them), and Ctrl+Shift+V is a paste of the text alone: a page in
        // an engine of its own gets the key itself.
        case U'C':
        case U'V':
            if (pages_in_engines && !address_focus && !find_focus && !palette_open)
                key_to_page(key);
            else if (key.letter == U'C')
                copy_selection();
            else
                paste();
            return;
        case U'F': open_find(); return;
        case U'9': select_tab(tabs.size() - 1); return;
        default:
            if (key.letter >= U'1' && key.letter <= U'8')
                select_tab(static_cast<std::size_t>(key.letter - U'1'));
            else if (address_focus && (key.letter == U'Z' || key.letter == U'Y')) {
                // The address bar's own edits, back and forth.
                if (address_undo(key.letter == U'Y' || key.shift)) {
                    suggest(false);
                    dirty.mark();
                }
            } else if (Tab* const with_control = !pages_in_engines && !address_focus && !find_focus ? tab_with_focused_control() : nullptr;
                     with_control && (key.letter == U'Z' || key.letter == U'Y'))
                field_key(*with_control, *with_control->controls.focused, key);
            else if (pages_in_engines && !address_focus && !find_focus)
                key_to_page(key); // none of the window's: the page's (Ctrl+B in an editor)
            return;
        }
    }
    // Ctrl+Shift+Delete: clear browsing data, as in every browser.
    if (key.ctrl && key.shift && key.key == Key::Delete) {
        open_own_page("about:history?view=clear");
        return;
    }
    if (key.ctrl && key.key == Key::Tab) {
        if (tabs.size() > 1 && settings().ctrl_tab_recent)
            cycle_tabs_by_use(key.shift);
        else if (tabs.size() > 1)
            select_tab(key.shift ? (active + tabs.size() - 1) % tabs.size()
                                 : (active + 1) % tabs.size());
        return;
    }
    if (key.alt && key.key == Key::Left) {
        go(-1);
        return;
    }
    if (key.alt && key.key == Key::Right) {
        go(+1);
        return;
    }
    if (key.alt && key.key == Key::Home) {
        go_home();
        return;
    }
    if (key.key == Key::F5) {
        reload();
        return;
    }
    // Tab: from the address bar along the toolbar, in the page through
    // its order (the page's keydown did not cancel it).
    if (key.key == Key::Tab && !key.ctrl && !key.alt && !find_focus) {
        if (address_focus) {
            chrome_tab(key.shift);
            return;
        }
        if (!pages_in_engines) {
            if (Tab* const tab = active_tab()) {
                // Through the parts of a date first, and into the next
                // one at its near end.
                dom::Element const* const from = tab->controls.focused;
                if (from && layout::is_control(*from) && layout::control_kind(*from) == layout::ControlKind::Date && date_key(*tab, *from, key))
                    return;
                sequential_focus(*tab, key.shift);
                dom::Element const* const to = tab->controls.focused;
                if (to && to != from && layout::is_control(*to) && layout::control_kind(*to) == layout::ControlKind::Date) {
                    layout::DateEdit edit = layout::date_edit(*to, &tab->controls);
                    edit.at = key.shift ? layout::date_parts_shown(dom::forms::input_type(*to), layout::date_shows_seconds(*to, &tab->controls)).size() - 1 : 0;
                    edit.typed.clear();
                    state_of(*tab, *to).date = std::move(edit);
                    relayout(*tab);
                    dirty.mark();
                }
                return;
            }
            focus_chrome_edge(key.shift);
            return;
        }
    }
    if (find_focus) {
        edit_find(key);
        return;
    }
    if (address_focus) {
        edit_address(key);
        return;
    }
    if (pages_in_engines) {
        key_to_page(key); // a chord that is none of the shell's
        return;
    }
    if (edit_control(key))
        return;
    Tab* const tab = active_tab();
    if (!tab)
        return;
    if (focused_element_key(*tab, key))
        return;
    scroll_where_focused(*tab);
    // A bare f with nothing focused: labels on the links in view.
    if (key.key == Key::Letter && !key.ctrl && !key.alt && !key.shift
        && (key.letter == U'F' || key.letter == U'f')) {
        start_hints(*tab);
        return;
    }
    if (key.shift && extend_selection(*tab, key))
        return;
    if (key.key == Key::Escape && tab->selection) {
        clear_selection(*tab);
        return;
    }
    ChromeLayout const c = layout_chrome();
    int const page = std::max(theme.scroll_step, c.content.height - theme.scroll_step);
    switch (key.key) {
    case Key::Down: scroll_by(theme.scroll_step); break;
    case Key::Up: scroll_by(-theme.scroll_step); break;
    case Key::PageDown: scroll_by(page); break;
    case Key::Space: scroll_by(key.shift ? -page : page); break;
    case Key::PageUp: scroll_by(-page); break;
    case Key::Home: scroll_to_end(false); break;
    case Key::End: scroll_to_end(true); break;
    case Key::Backspace: go(key.shift ? +1 : -1); break;
    default: break;
    }
}

void Browser::Impl::edit_address(KeyEvent const& key)
{
    auto const [from, to] = address_range();
    switch (key.key) {
    case Key::Enter: {
        if (suggesting && !suggestions.empty()) {
            accept_suggestion(suggestion_chosen, key.alt ? "newForegroundTab" : "currentTab");
            break;
        }
        std::string const typed = address;
        blur_address();
        navigate(typed);
        break;
    }
    case Key::Escape:
        // The list first: it closes, and the field holds what was typed.
        if (suggesting) {
            address = address_typed;
            caret = address.size();
            address_anchor = caret;
            leave_keyword();
            close_suggestions();
            break;
        }
        blur_address();
        sync_address();
        break;
    case Key::Up:
        move_suggestion(-1);
        break;
    case Key::Down:
        move_suggestion(+1);
        break;
    case Key::Backspace:
        if (from != to)
            address_replace(from, to, {});
        else if (caret > 0)
            address_replace(address_step(caret, false, key.ctrl), caret, {});
        suggest(false);
        break;
    case Key::Delete:
        // Shift+Delete on a visited page's row takes the page out of history.
        if (key.shift && suggesting && suggestion_chosen < suggestions.size()
            && suggestions[suggestion_chosen].kind == Suggestion::Kind::History) {
            history_store->remove_url(suggestions[suggestion_chosen].url);
            address = address_typed;
            caret = address.size();
            address_anchor = caret;
            suggest(false);
            break;
        }
        if (key.shift && suggesting && suggestion_chosen < suggestions.size() && suggestions[suggestion_chosen].deletable) {
            delete_keyword_row(suggestion_chosen);
            break;
        }
        if (from != to)
            address_replace(from, to, {});
        else if (caret < address.size())
            address_replace(caret, address_step(caret, true, key.ctrl), {});
        suggest(false);
        break;
    case Key::Left:
        // Without Shift a selection is let go of at its near end.
        if (!key.shift && from != to)
            address_move(from, false);
        else
            address_move(address_step(caret, false, key.ctrl), key.shift);
        break;
    case Key::Right:
        if (!key.shift && from != to)
            address_move(to, false);
        else
            address_move(address_step(caret, true, key.ctrl), key.shift);
        break;
    case Key::Home: address_move(0, key.shift); break;
    case Key::End: address_move(address.size(), key.shift); break;
    default:
        return;
    }
    dirty.mark();
}

void Browser::Impl::commit_text(std::string const& text)
{
    if (text.empty())
        return;
    if (!address_focus && !find_focus && !palette_open && menus.empty() && type_into_devtools(text))
        return;
    if (pages_in_engines && !address_focus && !find_focus && !palette_open && menus.empty() && !hints_active) {
        tell_front(news::Composed { text, true });
        return;
    }
    if (Tab* const tab = active_tab(); tab && !address_focus && !find_focus && !palette_open && menus.empty() && !hints_active) {
        if (std::optional<EditingFocus> const editing = editing_focus(*tab)) {
            // The composition ends with the method's text; with none
            // going on, the text goes in as one insertText, as typed.
            script_started = std::chrono::steady_clock::now();
            if (editing->realm->composing())
                editing->realm->end_composition(text);
            else
                editing->realm->edit("insertText", text);
            edited(*tab);
            return;
        }
    }
    for (char32_t const c : decode_utf8(text))
        text_input(c);
}

void Browser::Impl::set_preedit(std::string const& text)
{
    if (find_focus) {
        preedit = text;
        preedit_owner = PreeditOwner::Find;
    } else if (address_focus) {
        preedit = text;
        preedit_owner = PreeditOwner::Address;
    } else if (pages_in_engines) {
        tell_front(news::Composed { text, false });
        return;
    } else if (Tab* const tab = tab_with_focused_control()) {
        // A rich editor composes in its DOM, as Chrome does: the page
        // hears each change (compositionupdate, insertCompositionText).
        if (std::optional<EditingFocus> const editing = editing_focus(*tab)) {
            if (text.empty() && !editing->realm->composing())
                return;
            script_started = std::chrono::steady_clock::now();
            if (text.empty())
                editing->realm->end_composition(std::string());
            else
                editing->realm->compose(text);
            edited(*tab);
            return;
        }
        if (tab->controls.preedit == text && tab->controls.preedit_owner == tab->controls.focused)
            return;
        tab->controls.preedit = text;
        tab->controls.preedit_owner = tab->controls.focused;
        relayout(*tab);
    } else {
        return;
    }
    dirty.mark();
}

void Browser::Impl::clear_preedit()
{
    if (!preedit.empty()) {
        preedit.clear();
        dirty.mark();
    }
    preedit_owner = PreeditOwner::None;
    for (Tab& tab : tabs) {
        // A rich editor's composition ends with what was composed (the
        // page's, or a frame's that has the focus).
        std::optional<EditingFocus> const editing = editing_focus(tab);
        bindings::Realm* const composing = editing && editing->realm->composing() ? editing->realm
            : tab.realm && tab.realm->composing()                                ? tab.realm.get()
                                                                                   : nullptr;
        if (composing) {
            script_started = std::chrono::steady_clock::now();
            composing->end_composition(std::nullopt);
            edited(tab);
        }
        if (!tab.controls.preedit.empty() || tab.controls.preedit_owner) {
            tab.controls.preedit.clear();
            tab.controls.preedit_owner = nullptr;
            relayout(tab);
            dirty.mark();
        }
    }
}

Browser::WindowRequest Browser::Impl::resize_edge_at(int x, int y) const
{
    using Request = Browser::WindowRequest;
    // Eight CSS pixels, as the frames of the desktops' own windows give:
    // narrower and the band is missed, wider and the page's edge is lost.
    int const band = std::max(6, static_cast<int>(std::lround(8 * scale)));
    bool const left = x < band;
    bool const right = x >= width - band;
    bool const top = y < band;
    bool const bottom = y >= height - band;
    if (top && left)
        return Request::ResizeTopLeft;
    if (top && right)
        return Request::ResizeTopRight;
    if (bottom && left)
        return Request::ResizeBottomLeft;
    if (bottom && right)
        return Request::ResizeBottomRight;
    if (top)
        return Request::ResizeTop;
    if (bottom)
        return Request::ResizeBottom;
    if (left)
        return Request::ResizeLeft;
    if (right)
        return Request::ResizeRight;
    return Request::None;
}

void Browser::Impl::drop_stale_preedit()
{
    bool const stale = (preedit_owner == PreeditOwner::Address && !address_focus)
        || (preedit_owner == PreeditOwner::Find && !find_focus);
    if (stale) {
        preedit.clear();
        preedit_owner = PreeditOwner::None;
        dirty.mark();
    }
    for (Tab& tab : tabs) {
        if (tab.controls.preedit_owner && tab.controls.preedit_owner != tab.controls.focused) {
            tab.controls.preedit.clear();
            tab.controls.preedit_owner = nullptr;
            relayout(tab);
            dirty.mark();
        }
    }
}

std::optional<Rect> Browser::Impl::text_input_area()
{
    drop_stale_preedit();
    ChromeLayout const c = layout_chrome();
    Theme const& t = theme;
    auto const caret_in = [&](Rect const& box, int text_left, std::string const& text, std::size_t at) {
        Rect const inner { box.x + t.border_width, box.y + t.border_width, box.width - 2 * t.border_width,
            box.height - 2 * t.border_width };
        // After the words before it, as the chrome's face measures them.
        std::u32string const before = decode_utf8(text.substr(0, std::min(at, text.size())));
        int const x = text_left + static_cast<int>(text_width(before, t.font_size) + 0.5f);
        return Rect { std::min(x, inner.right()), inner.y, 1, std::max(1, inner.height) };
    };
    if (palette_open)
        return caret_in(c.palette_box, c.palette_box.x + t.border_width + t.padding, palette_query, palette_caret);
    if (find_focus && find_open)
        return caret_in(c.find_box, c.find_box.x + t.border_width + t.padding, find_query, find_caret);
    if (address_focus)
        return caret_in(c.address, c.address.x + t.border_width + t.padding + 2, address, caret);
    if (pages_in_engines) {
        // The caret of a field of the page's, as its engine has it,
        // moved to where the page is in the window.
        Tab* const front = active_tab();
        if (!front || !front->engine)
            return std::nullopt;
        std::optional<Rect> area
            = front->engine->threaded ? front->page_text_input : front->engine->browser->text_input_area();
        if (area) {
            area->x += c.content.x;
            area->y += c.content.y;
        }
        return area;
    }
    Tab* const tab = tab_with_focused_control();
    if (!tab)
        return std::nullopt;
    // An editing host's caret, where the document's selection has it.
    if (std::optional<EditingFocus> const editing = editing_focus(*tab)) {
        std::optional<bindings::Realm::SelectionPoints> const points = editing->realm->selection();
        std::optional<EditingSurface> const surface = surface_of(*tab, editing->frame);
        std::optional<CaretBox> const box = points && surface ? caret_box(*surface, *points->focus, points->focus_offset) : std::nullopt;
        if (!box)
            return std::nullopt;
        return Rect { c.content.x + static_cast<int>(std::lround(surface->x + box->x)),
            c.content.y + static_cast<int>(std::lround(surface->y + box->top)) - tab->scroll_y, 1,
            std::max(1, static_cast<int>(std::lround(box->height))) };
    }
    // The control's box, in the page or in the frame it is in, moved by
    // where that frame's document sits on the page.
    std::vector<FrameStep> const chain
        = frames_to(*tab, frame_holding_in(tab->frames, tab->controls.focused->document()));
    layout::Fragment const& root = chain.empty() ? tab->layout.root : chain.back().view->layout.root;
    auto const [ox, oy] = origin_of(chain);
    layout::Fragment const* const box = fragment_for(root, tab->controls.focused);
    if (!box || !box->control || !box->control->focus_x)
        return std::nullopt;
    return Rect { c.content.x + static_cast<int>(std::lround(*box->control->focus_x + ox)),
        c.content.y + static_cast<int>(std::lround(box->control->y + oy)) - tab->scroll_y, 1,
        std::max(1, static_cast<int>(std::lround(box->control->height))) };
}

void Browser::Impl::text_input(char32_t code_point)
{
    if (builtin_chooser && code_point >= 0x20 && code_point != 0x7F) {
        builtin_chooser->layout(layout_chrome().content, chooser_look());
        builtin_chooser->text(code_point);
        dirty.mark();
        return;
    }
    if (!address_focus && !find_focus && !palette_open && menus.empty() && front_dialog()) {
        dialog_sheet.text(code_point);
        dirty.mark();
        return;
    }
    if (!address_focus && !find_focus && !palette_open && menus.empty() && front_key_sheet()) {
        key_sheet.text(code_point);
        dirty.mark();
        return;
    }
    if (!address_focus && !find_focus && !palette_open && menus.empty() && key_settings_up()) {
        key_settings.text(code_point);
        dirty.mark();
        return;
    }
    if (code_point < 0x20 || code_point == 0x7F || hints_active)
        return; // a hint's letters are keys, not text
    // Text while a rich editor composes: the method's commit, one code
    // point at a time (a window that has no whole commit to give).
    if (Tab* const tab = active_tab(); tab && !pages_in_engines && !address_focus && !find_focus && !palette_open) {
        if (std::optional<EditingFocus> const editing = editing_focus(*tab); editing && editing->realm->composing()) {
            std::string utf8;
            append_utf8(utf8, code_point);
            script_started = std::chrono::steady_clock::now();
            editing->realm->end_composition(utf8);
            edited(*tab);
            return;
        }
    }
    clear_preedit();
    if (downloads_panel_taken && downloads_panel_placed())
        return;
    if (picker_placed()) {
        open_picker->picker->text(code_point);
        picker_acted();
        return;
    }
    if (!menus.empty()) {
        menu_letter(code_point);
        return;
    }
    if (Tab const* const front = active_tab(); pages_in_engines && front && front->page_modal) {
        tell_front(news::Typed { code_point });
        return;
    }
    if (palette_open) {
        type_into_palette(code_point);
        return;
    }
    if (find_focus) {
        type_into_find(code_point);
        return;
    }
    if (!address_focus && pages_in_engines) {
        tell_front(news::Typed { code_point });
        return;
    }
    if (!address_focus && devtools_field()) {
        std::string typed;
        append_utf8(typed, code_point);
        type_into_devtools(typed);
        return;
    }
    if (!address_focus) {
        if (type_into_editing_host(code_point))
            return;
        type_into_control(code_point); // beforeinput and input with it
        return;
    }
    std::string utf8;
    append_utf8(utf8, code_point);
    auto const [from, to] = address_range();
    address_replace(from, to, utf8, true);
    suggest(true);
    dirty.mark();
}

}
