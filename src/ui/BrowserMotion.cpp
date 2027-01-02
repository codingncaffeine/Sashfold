#include "ui/BrowserImpl.h"

namespace sashfold::ui {

bool Browser::Impl::tab_loading(Tab const& tab) const
{
    if (tab.navigating || tab.loads_sent > tab.loads_heard)
        return true;
    if (pages_in_engines) {
        if (!tab.engine)
            return false;
        return tab.engine->threaded ? tab.page_loading : tab.engine->browser->page_loading();
    }
    std::size_t const index = index_of(tab);
    if (std::any_of(pending.begin(), pending.end(), [index](Pending const& load) { return load.tab == index; }))
        return true;
    return &tab == tab_owed_pictures() || (&tab == shown_tab() && tab.fonts_owed);
}

bool Browser::Impl::front_loading() const
{
    Tab const* const tab = active_tab();
    return tab && tab_loading(*tab);
}

std::string Browser::Impl::loading_signature() const
{
    std::string signature;
    bool any = false;
    for (Tab const& tab : tabs) {
        bool const loading = tab_loading(tab);
        signature += loading ? '1' : '0';
        any = any || loading;
    }
    if (any && window_visible)
        signature += static_cast<char>('a' + spinner_phase());
    // (And the downloads button: there or not, with news or without.)
    if (!engine_self)
        signature += " d" + std::to_string(download_list->size()) + (download_list->additions() != downloads_seen ? "!" : "")
            + (download_list->downloading() > 0 ? " a" + std::to_string(downloads_fraction_drawn()) : std::string());
    return signature;
}

bool Browser::Impl::advance_loading()
{
    if (engine_self || loading_signature() == loading_drawn)
        return false;
    header_dirty = true;
    return true;
}

std::optional<double> Browser::Impl::next_loading_ms() const
{
    if (engine_self || !window_visible)
        return std::nullopt;
    if (std::none_of(tabs.begin(), tabs.end(), [this](Tab const& tab) { return tab_loading(tab); }))
        return std::nullopt;
    double const now = std::max(0.0, script_now());
    return spinner_step_ms - std::fmod(now, spinner_step_ms) + 0.5;
}

void Browser::Impl::stop_loading(std::size_t tab_index)
{
    if (tab_index >= tabs.size())
        return;
    Tab& tab = tabs[tab_index];
    if (pages_in_engines) {
        if (tab.engine) {
            leave_script(tab);
            if (tab.engine->line)
                tab.engine->leave_away(false);
            tab.engine->stop_requests(false);
            tell_page(tab, news::Act { news::Act::What::StopLoading });
        }
        return;
    }
    if (!tab_loading(tab))
        return;
    std::erase_if(pending, [tab_index](Pending const& load) { return load.tab == tab_index; });
    tab.navigating.reset();
    tab.coming_requests.reset();
    if (tab.requests)
        tab.requests->stopper()->stop_what_runs();
    for (auto const& [number, seen] : tab.frames_seen) {
        if (seen.requests)
            seen.requests->stopper()->stop_what_runs();
    }
    navigation_dropped(tab);
    tab.images_owed = false;
    tab.pictures_coming.clear();
    tab.fonts_owed = false;
    tab.fonts_coming.clear();
    if (tab.realm)
        tab.realm->pictures_came(); // (none of them will now)
    tab.status = "Stopped";
    if (&tab == active_tab())
        sync_address();
    refresh_hover();
    dirty.mark();
}

void Browser::Impl::reload_or_stop()
{
    if (front_loading())
        stop_loading(active);
    else
        reload();
}

void Browser::Impl::caret_rests()
{
    caret_rest_from = script_now();
    if (!caret_drawn_shown)
        dirty.mark();
}

bool Browser::Impl::caret_displayed()
{
    if (address_focus || find_focus || palette_open)
        return true;
    if (page_threads || pages_in_engines)
        return false; // the pages' engines blink their own
    Tab* const tab = active_tab();
    return tab && (tab_with_focused_control() == tab || editing_focus(*tab).has_value());
}

bool Browser::Impl::caret_phase_shown() const
{
    if (!caret_blinks)
        return true;
    std::optional<platform::CaretBlink> const blink = caret_blink_now();
    if (!blink || blink->half_ms <= 0)
        return true;
    auto const elapsed = static_cast<long long>(std::max(0.0, script_now() - caret_rest_from.value_or(script_now())));
    if (blink->timeout_ms > 0 && elapsed >= blink->timeout_ms)
        return true;
    return (elapsed / blink->half_ms) % 2 == 0;
}

bool Browser::Impl::caret_shown()
{
    bool const shown = caret_phase_shown();
    caret_drawn_shown = shown;
    return window_active && shown;
}

std::optional<double> Browser::Impl::next_caret_flip_ms()
{
    if (!caret_blinks || !window_visible || !window_active || !caret_displayed())
        return std::nullopt;
    std::optional<platform::CaretBlink> const blink = caret_blink_now();
    if (!blink || blink->half_ms <= 0)
        return std::nullopt;
    auto const elapsed = static_cast<long long>(std::max(0.0, script_now() - caret_rest_from.value_or(script_now())));
    if (blink->timeout_ms > 0 && elapsed >= blink->timeout_ms)
        return caret_drawn_shown ? std::nullopt : std::optional<double>(0.0);
    return static_cast<double>(blink->half_ms - elapsed % blink->half_ms) + 1.0;
}

bool Browser::Impl::advance_caret()
{
    if (!caret_blinks || !caret_displayed())
        return false;
    if (caret_phase_shown() == caret_drawn_shown)
        return false;
    dirty.mark();
    return true;
}

std::optional<double> Browser::Impl::planes_time() const
{
    if (!shown_scroll || shown_scroll->planes.empty() || !shown_scroll->in_parts || !window_visible)
        return std::nullopt;
    double const now = script_now();
    return now - shown_scroll->frame_ms > 34 ? now : shown_scroll->frame_ms;
}

bool Browser::Impl::planes_move(double at_ms) const
{
    if (!shown_scroll)
        return false;
    for (ShownPlane const& shown : shown_scroll->planes) {
        if (!shown.motion || shown.motion->to_page.empty())
            continue;
        if (shown.motion->repeats
            || at_ms < shown.motion->first_ms + shown.motion->step_ms * static_cast<double>(shown.motion->to_page.size() - 1))
            return true;
    }
    return false;
}

bool Browser::Impl::advance_planes()
{
    std::optional<double> const at = planes_time();
    if (!at || (planes_shown_at && *planes_shown_at == *at) || !planes_move(*at))
        return false;
    content_dirty = true;
    return true;
}

Browser::Impl::Tab const* Browser::Impl::tab_with_moving_pictures() const
{
    Tab const* const tab = shown_tab();
    // (An engine's page asks its shell's own word, which holds from the
    // moment the shell says it and not from this thread's next turn.)
    bool const seen = window_visible && (!engine_self || engine_self->seen->load());
    return tab && tab->document && !tab->moving.empty() && seen ? tab : nullptr;
}

void Browser::Impl::settle_moving_layers(Tab& tab)
{
    std::unordered_set<Bitmap const*> moving_now;
    for (auto const& [where, picture] : tab.moving) {
        if (picture.apart)
            moving_now.insert(picture.shown.get());
    }
    std::erase_if(tab.video_pipelines, [&](auto const& layer) {
        return dynamic_cast<PlayingPicture const*>(layer.second.get()) != nullptr && !moving_now.contains(layer.first);
    });
    for (auto const& [where, picture] : tab.moving) {
        if (picture.apart)
            tab.video_pipelines[picture.shown.get()] = picture.playing;
    }
    gather_shown_apart(tab);
    dirty.mark();
}

void Browser::Impl::settle_refused_layers(Tab& tab)
{
    auto const back_to_the_page = [&tab](Bitmap const* bitmap) {
        for (auto& [where, picture] : tab.moving) {
            if (!picture.apart || picture.shown.get() != bitmap)
                continue;
            picture.never_apart = true;
            tab.moving_view = {}; // (looked at again at the next turn)
        }
    };
    for (std::size_t i = 0; i < tab.painted_pictures.size(); ++i) {
        paint::PaintedPicture const& one = tab.painted_pictures[i];
        if (one.refused) {
            back_to_the_page(one.bitmap);
            continue;
        }
        if (!one.placed)
            continue;
        for (std::size_t j = 0; j < tab.painted_pictures.size(); ++j) {
            paint::PaintedPicture const& other = tab.painted_pictures[j];
            if (j == i || other.refused || !tab.video_pipelines.contains(other.bitmap))
                continue;
            if (other.rect.x < one.rect.right() && one.rect.x < other.rect.right() && other.rect.y < one.rect.bottom()
                && one.rect.y < other.rect.bottom()) {
                back_to_the_page(one.bitmap);
                break;
            }
        }
    }
}

bool Browser::Impl::advance_page_pictures()
{
    Tab* const tab = const_cast<Tab*>(tab_with_moving_pictures());
    // The pictures of a page that stopped being seen — another tab came
    // to the front, the window went out of sight — stop their clocks:
    // seen again, each goes on from the frame it had, for as long as
    // that frame is shown.
    if (tab != moving_live) {
        for (Tab& other : tabs) {
            if (&other == tab || other.moving_view == Tab::MovingView {})
                continue;
            other.moving_view = {};
            for (auto& [where, picture] : other.moving) {
                picture.playing->pause();
                if (picture.apart)
                    picture.playing->play_apart(clock_for_layers(), false);
            }
        }
        moving_live = tab;
    }
    if (!tab)
        return false;
    double const now = script_now();
    bool const looked = moving_view_now(*tab) == tab->moving_view;
    bool const due = std::any_of(tab->moving.begin(), tab->moving.end(), [now](auto const& entry) {
        std::optional<double> const at = entry.second.playing->due_at();
        return at && now >= *at;
    });
    // A picture shown apart whose place no painting has said yet: looked
    // for again (next_page_picture_ms asks for the turn).
    bool const unplaced = std::any_of(tab->moving.begin(), tab->moving.end(), [](auto const& entry) {
        return entry.second.apart && !entry.second.placed;
    });
    if (looked && !due && !unplaced)
        return false;
    // One that nothing holds any more (its elements left the page, or
    // name another picture now) is let go.
    bool layers_changed = false;
    std::erase_if(tab->moving, [&](auto const& entry) {
        Bitmap const* const shown = entry.second.shown.get();
        bool const held = std::any_of(tab->images.begin(), tab->images.end(), [shown](auto const& image) { return image.second.bitmap.get() == shown; })
            || std::any_of(tab->backgrounds.begin(), tab->backgrounds.end(), [shown](auto const& background) { return background.second.get() == shown; });
        if (!held && entry.second.apart) {
            entry.second.playing->play_apart({}, false);
            layers_changed = true;
        }
        return !held;
    });
    tab->moving_view = moving_view_now(*tab);
    std::unordered_set<Bitmap const*> bitmaps;
    std::unordered_set<std::string> addresses;
    for (auto const& [where, picture] : tab->moving) {
        bitmaps.insert(picture.shown.get());
        if (tab->backgrounds.contains(where))
            addresses.insert(where);
    }
    layout::PictureUses const uses = layout::picture_uses(tab->layout, bitmaps, addresses, static_cast<float>(tab->scroll_y),
        static_cast<float>(tab->scroll_y + std::max(0, tab->laid_out_height)));
    bool const layers = pictures_shown_apart();
    std::unordered_map<Bitmap const*, std::shared_ptr<Bitmap const>> next;
    bool whole = false;
    bool stamped = false;
    for (auto& [where, picture] : tab->moving) {
        picture.playing->count_into(moving_frames);
        picture.playing->watch(engine_self ? engine_self->seen : nullptr);
        auto const named = uses.named.find(where);
        bool const in_view = uses.shown.contains(picture.shown.get()) || uses.named_in_view.contains(where);
        // Shown apart: when it can be, and while the painting really
        // leaves its place open (a painting that did not, three looks
        // running, means it never will: a background of more tiles than
        // its style said, say).
        bool const plain = picture.playing->always_opaque() && !uses.laid.contains(picture.shown.get()) && !uses.named_laid.contains(where);
        auto const area = uses.area.find(picture.shown.get());
        auto const named_area = uses.named_area.find(where);
        bool const large = std::max(area == uses.area.end() ? 0.0f : area->second, named_area == uses.named_area.end() ? 0.0f : named_area->second)
            >= least_laid_area;
        // (Out of view it is the page's, which plays nothing: a page with
        // no layers in it is scrolled by the window.)
        bool const can_be_apart = layers && in_view && !picture.never_apart && (plain || large || !tab->video_pipelines.empty())
            && !uses.not_apart.contains(picture.shown.get()) && !uses.named_not_apart.contains(where);
        if (can_be_apart && picture.apart && !picture.placed) {
            bool const said = std::any_of(tab->painted_pictures.begin(), tab->painted_pictures.end(),
                [&](paint::PaintedPicture const& placed) { return placed.bitmap == picture.shown.get() && !placed.refused; });
            if (said)
                picture.placed = true;
            else if (++picture.unplaced > 3)
                picture.never_apart = true;
        }
        if (can_be_apart && !picture.never_apart) {
            if (!picture.apart) {
                picture.apart = true;
                picture.placed = false;
                picture.unplaced = 0;
                layers_changed = true;
            }
            picture.playing->play_apart(clock_for_layers(), true);
            continue;
        }
        if (picture.apart) {
            // Back to the page: its boxes take the frame it has come to.
            picture.apart = false;
            picture.playing->play_apart({}, false);
            layers_changed = true;
            std::shared_ptr<Bitmap const> taken = picture.playing->frame();
            if (taken != picture.shown) {
                next.emplace(picture.shown.get(), taken);
                picture.shown = std::move(taken);
            }
        }
        if (!in_view) {
            picture.playing->pause(); // out of view: it waits
            continue;
        }
        if (!picture.playing->step(now))
            continue;
        std::shared_ptr<Bitmap const> taken = picture.playing->frame();
        next.emplace(picture.shown.get(), taken);
        picture.shown = std::move(taken);
        // What paints it by a style is told by its element's stamp: the
        // bands it lies in are painted again, the others kept.
        if (named != uses.named.end()) {
            for (dom::Element const* const element : named->second) {
                tab->paint_stamps[element] = ++tab->paint_clock;
                if (tab->plane_elements.contains(element))
                    ++tab->plane_stamps;
                stamped = true;
            }
            whole = whole || uses.on_canvas.contains(where);
        }
    }
    // The boxes as laid out take the new frames; and so do the maps the
    // next layout and the painter read them from.
    std::size_t boxes = 0;
    if (!next.empty()) {
        boxes = layout::swap_pictures(tab->layout, next);
        for (auto& [element, image] : tab->images) {
            if (auto const found = next.find(image.bitmap.get()); found != next.end())
                image.bitmap = found->second;
        }
        for (auto& [where, bitmap] : tab->backgrounds) {
            if (auto const found = next.find(bitmap.get()); found != next.end())
                bitmap = found->second;
        }
    }
    if (layers_changed)
        settle_moving_layers(*tab); // another set of places to leave open: painted again, whole
    else if (whole)
        dirty.mark(); // the canvas's own picture: every band shows it
    else if (boxes > 0 || stamped)
        dirty.covered(); // the bands' own numbers tell which
    return layers_changed || !next.empty();
}

std::optional<double> Browser::Impl::next_page_picture_ms() const
{
    Tab const* const tab = tab_with_moving_pictures();
    if (!tab)
        return std::nullopt;
    if (moving_view_now(*tab) != tab->moving_view)
        return 0.0; // which of them are in view is to be asked again
    std::optional<double> soonest;
    for (auto const& [where, picture] : tab->moving) {
        // (One shown apart is the compositor's to wake for; until a
        // painting has said where its place is, it is looked at again.)
        std::optional<double> const at = picture.apart ? (picture.placed || picture.never_apart ? std::nullopt : std::optional<double>(script_now() + 50))
                                                       : picture.playing->due_at();
        if (at && (!soonest || *at < *soonest))
            soonest = at;
    }
    if (!soonest)
        return std::nullopt;
    return std::max(0.0, *soonest - script_now());
}

void Browser::Impl::gather_busy_frames(DrawnFrames const& frames, std::vector<dom::Element const*>& out)
{
    for (auto const& [element, drawn] : frames) {
        if (!drawn.view)
            continue;
        if (!drawn.view->busy_bars.empty())
            out.push_back(element);
        gather_busy_frames(drawn.view->frames, out);
    }
}

float Browser::Impl::busy_place() const
{
    // (Asked of the whole program's preferences: a page's own shell is
    // not told the settings.)
    if (css::page_preferences().reduced_motion)
        return 0.5f;
    double const at = std::floor(std::max(0.0, script_now()) / busy_step_ms) * busy_step_ms;
    return static_cast<float>((1 - std::cos(2 * std::numbers::pi * std::fmod(at, busy_round_ms) / busy_round_ms)) / 2);
}

bool Browser::Impl::busy_bar_between(std::vector<layout::Fragment*> const& bars, float top, float bottom)
{
    return std::ranges::any_of(bars, [top, bottom](layout::Fragment const* bar) {
        return bar->control->y < bottom && bar->control->y + bar->control->height > top;
    });
}

bool Browser::Impl::busy_bars_in_view(Tab& tab)
{
    float const top = static_cast<float>(tab.scroll_y);
    float const bottom = top + static_cast<float>(tab.laid_out_height);
    return busy_bar_between(tab.busy_bars, top, bottom)
        || std::ranges::any_of(tab.busy_frames, [&](dom::Element const* container) { return busy_frame_in_view(frames_to(tab, container), top, bottom); });
}

bool Browser::Impl::busy_frame_in_view(std::vector<FrameStep> const& chain, float top, float bottom)
{
    if (chain.empty())
        return false;
    // What of the frame's document its own cell shows, and the page's
    // window over that.
    FrameView const& view = *chain.back().view;
    float const origin = origin_of(chain).second;
    float const shown = static_cast<float>(view.scroll_y);
    return busy_bar_between(view.busy_bars, std::max(shown, top - origin), std::min(shown + static_cast<float>(view.height), bottom - origin));
}

bool Browser::Impl::put_busy_bars(Tab& tab, float place)
{
    auto const put = [place](std::vector<layout::Fragment*> const& bars) {
        bool moved = false;
        for (layout::Fragment* const bar : bars)
            moved |= std::exchange(bar->control->busy_at, place) != place;
        return moved;
    };
    bool moved = put(tab.busy_bars);
    for (dom::Element const* const container : tab.busy_frames) {
        std::vector<FrameStep> const chain = frames_to(tab, container);
        if (!chain.empty() && put(chain.back().view->busy_bars)) {
            repaint_frames(tab, chain);
            moved = true;
        }
    }
    return moved;
}

Browser::Impl::Tab* Browser::Impl::tab_with_busy_bars()
{
    Tab* const tab = shown_tab();
    bool const seen = window_visible && (!engine_self || engine_self->seen->load());
    return tab && tab->document && seen && !(tab->busy_bars.empty() && tab->busy_frames.empty()) && busy_bars_in_view(*tab) ? tab : nullptr;
}

std::optional<double> Browser::Impl::next_busy_bar_ms()
{
    if (css::page_preferences().reduced_motion || !tab_with_busy_bars())
        return std::nullopt;
    return busy_step_ms - std::fmod(std::max(0.0, script_now()), busy_step_ms) + 0.1;
}

bool Browser::Impl::advance_busy_bars()
{
    Tab* const tab = tab_with_busy_bars();
    if (!tab || !put_busy_bars(*tab, busy_place()))
        return false;
    dirty.mark();
    return true;
}

bool Browser::Impl::advance_clockwork()
{
    bool const pictures_ran = advance_page_pictures();
    bool const theme_ran = advance_theme_pictures();
    bool const caret_ran = advance_caret();
    bool const spin_ran = advance_spin();
    bool const glided = advance_glide();
    bool const planes_ran = advance_planes();
    bool const loading_ran = advance_loading();
    bool const carry_ran = advance_carry();
    bool const timer_ran = advance_focus_timer();
    bool const problem_ran = advance_field_problem();
    bool const bars_ran = advance_busy_bars();
    bool const downloads_ran = advance_downloads_panel();
    bool const menu_ran = advance_menu_scroll();
    bool const foot_ran = advance_download_bar();
    return menu_ran || foot_ran || downloads_ran || bars_ran || problem_ran || timer_ran || pictures_ran || theme_ran || caret_ran || spin_ran || glided || planes_ran || loading_ran || carry_ran;
}

std::optional<double> Browser::Impl::next_clockwork_ms()
{
    std::optional<double> due = next_theme_frame_ms();
    if (std::optional<double> const step = next_page_picture_ms(); step && (!due || *step < *due))
        due = step;
    if (smooth.running)
        due = due ? std::min(*due, 8.0) : 8.0; // the glide's frames
    if (std::optional<double> const at = planes_time(); at && planes_move(*at))
        due = due ? std::min(*due, 8.0) : 8.0; // the planes', while the page may be kept
    if (std::optional<double> const flip = next_caret_flip_ms(); flip && (!due || *flip < *due))
        due = flip;
    if (std::optional<double> const step = next_spin_ms(); step && (!due || *step < *due))
        due = step;
    if (std::optional<double> const turn = next_loading_ms(); turn && (!due || *turn < *due))
        due = turn;
    if (std::optional<double> const opens = next_carry_ms(); opens && (!due || *opens < *due))
        due = opens;
    if (std::optional<double> const ends = next_flow_ms(); ends && (!due || *ends < *due))
        due = ends;
    if (std::optional<double> const ends = next_focus_timer_ms(); ends && (!due || *ends < *due))
        due = ends;
    if (std::optional<double> const ends = next_field_problem_ms(); ends && (!due || *ends < *due))
        due = ends;
    if (std::optional<double> const step = next_busy_bar_ms(); step && (!due || *step < *due))
        due = step;
    if (std::optional<double> const step = next_downloads_panel_ms(); step && (!due || *step < *due))
        due = step;
    if (std::optional<double> const step = next_download_bar_ms(); step && (!due || *step < *due))
        due = step;
    if (std::optional<double> const step = next_menu_scroll_ms(); step && (!due || *step < *due))
        due = step;
    return due;
}

bool Browser::Impl::menu_scroll_rests() const
{
    return hover == Hover::MenuScroll && hover_level < menus.size();
}

std::optional<double> Browser::Impl::next_menu_scroll_ms() const
{
    if (!menu_scroll_rests() || !menu_scroll_from)
        return std::nullopt;
    return std::max(0.0, *menu_scroll_from + menu_scroll_step_ms - script_now());
}

bool Browser::Impl::advance_menu_scroll()
{
    // The pointer rests on a strip: a row at a time, for as long as it does
    // and there are rows that way.
    if (!menu_scroll_rests()) {
        menu_scroll_from.reset();
        return false;
    }
    double const now = script_now();
    if (!menu_scroll_from) {
        menu_scroll_from = now;
        return false;
    }
    if (now - *menu_scroll_from < menu_scroll_step_ms)
        return false;
    // (As many rows as steps have gone by, a few at most: a clock that
    // jumped does not throw the menu to its end.)
    int const steps = static_cast<int>(std::min(4.0, (now - *menu_scroll_from) / menu_scroll_step_ms));
    menu_scroll_from = now;
    return scroll_menu(hover_level, hover_index == 0 ? -steps : steps);
}

std::optional<double> Browser::Impl::next_theme_frame_ms() const
{
    if (!window_visible || motion_reduced)
        return std::nullopt; // and the loop is not woken for it
    std::optional<double> soonest;
    for (ThemeLayers const* const surface : { &frame_pictures, &toolbar_pictures, &tab_background_pictures }) {
        for (ThemeLayers::Layer const& layer : surface->layers) {
            if (!layer.animation || layer.animation->finished())
                continue;
            double const due = layer.next_frame_at < 0 ? script_now() + layer.animation->delay_ms()
                                                       : layer.next_frame_at;
            if (!soonest || due < *soonest)
                soonest = due;
        }
    }
    if (!soonest)
        return std::nullopt;
    return std::max(0.0, *soonest - script_now());
}

Bitmap const* Browser::Impl::laid_pictures(ThemeLayers& surface, Rect const& area)
{
    if (surface.layers.empty() || area.is_empty())
        return nullptr;
    if (surface.laid && surface.laid->width() == area.width && surface.laid->height() == area.height
        && surface.laid_scale == scale)
        return &*surface.laid;
    Bitmap laid(area.width, area.height, Color::rgba(0, 0, 0, 0));
    auto const floor_div = [](int value, int by) { return value >= 0 ? value / by : -((-value + by - 1) / by); };
    for (auto layer = surface.layers.rbegin(); layer != surface.layers.rend(); ++layer) {
        // A picture's size is in CSS px, as every metric of a theme is.
        int const tile_width = std::max(1, static_cast<int>(std::lround(static_cast<float>(layer->picture.width()) * scale)));
        int const tile_height = std::max(1, static_cast<int>(std::lround(static_cast<float>(layer->picture.height()) * scale)));
        auto const held = [&](ThemePicture::Hold hold, int room, int size) {
            switch (hold) {
            case ThemePicture::Hold::Start: return 0;
            case ThemePicture::Hold::Center: return floor_div(room - size, 2);
            case ThemePicture::Hold::End: return room - size;
            }
            return 0;
        };
        // Where the picture itself lies.
        int const at_x = held(layer->how.across, area.width, tile_width);
        int const at_y = held(layer->how.down, area.height, tile_height);
        bool const repeats = layer->how.repeat_across || layer->how.repeat_down;
        if (!repeats || static_cast<std::int64_t>(tile_width) * tile_height > max_theme_tile_pixels) {
            // Shown once, or so large that few copies fit: drawn
            // straight in, copy by copy. Only what lands inside the
            // area is worked out, so a wallpaper held by its top costs
            // the strip of it that shows, at any scale.
            int const first_x = layer->how.repeat_across ? at_x + floor_div(-at_x, tile_width) * tile_width : at_x;
            int const first_y = layer->how.repeat_down ? at_y + floor_div(-at_y, tile_height) * tile_height : at_y;
            for (int y = first_y; y < area.height; y += tile_height) {
                for (int x = first_x; x < area.width; x += tile_width) {
                    laid.draw_scaled(layer->picture, Rect { x, y, tile_width, tile_height });
                    if (!layer->how.repeat_across)
                        break;
                }
                if (!layer->how.repeat_down)
                    break;
            }
            continue;
        }
        // A tile: scaled once and kept, then read around and around,
        // so that a tile of a pixel or two costs the area and not a
        // call for every copy.
        Bitmap const* tile = &layer->picture;
        if (scale != 1) {
            if (!layer->scaled || layer->scaled_for != scale) {
                Bitmap scaled(tile_width, tile_height, Color::rgba(0, 0, 0, 0));
                scaled.draw_scaled(layer->picture, Rect { 0, 0, tile_width, tile_height });
                layer->scaled = std::move(scaled);
                layer->scaled_for = scale;
            }
            tile = &*layer->scaled;
        }
        int const from_x = layer->how.repeat_across ? 0 : std::max(0, at_x);
        int const to_x = layer->how.repeat_across ? area.width : std::min(area.width, at_x + tile_width);
        int const from_y = layer->how.repeat_down ? 0 : std::max(0, at_y);
        int const to_y = layer->how.repeat_down ? area.height : std::min(area.height, at_y + tile_height);
        for (int y = from_y; y < to_y; ++y) {
            int const tile_y = (y - at_y) - floor_div(y - at_y, tile_height) * tile_height;
            for (int x = from_x; x < to_x; ++x) {
                int const tile_x = (x - at_x) - floor_div(x - at_x, tile_width) * tile_width;
                laid.blend_pixel(x, y, tile->pixel(tile_x, tile_y));
            }
        }
    }
    surface.laid = std::move(laid);
    surface.laid_scale = scale;
    return &*surface.laid;
}

void Browser::Impl::paint_pictures(ThemeLayers& surface, Rect const& area, std::vector<Rect> const& through)
{
    Bitmap const* const laid = laid_pictures(surface, area);
    if (!laid)
        return;
    for (Rect const& clip : through) {
        if (clip.is_empty())
            continue;
        frame.set_clip(clip);
        frame.draw(*laid, area.x, area.y);
    }
    frame.set_clip(std::nullopt);
}

MenuBox Browser::Impl::lay_out_menu(MenuLevel const& level, MenuBox const* parent, MenuBox const* grandparent) const
{
    Theme const& t = theme;
    // The widest label and the widest shortcut as the chrome's face
    // measures them, and between and beside them room counted in the
    // width of its figures.
    float const figure = text_width(U"0", t.font_size);
    float label_width = 0;
    float shortcut_width = 0;
    bool any_checked = false;
    bool any_children = false;
    int rows_height = 0;
    for (MenuItem const& item : level.items) {
        label_width = std::max(label_width, text_width(decode_utf8(item.label), t.font_size) + (item.indented ? 2 * figure : 0.0f));
        shortcut_width = std::max(shortcut_width, text_width(decode_utf8(item.shortcut), t.font_size));
        any_checked = any_checked || item.checked;
        any_children = any_children || !item.children.empty();
        rows_height += item.separator() ? menu_separator_height() : menu_row_height();
    }
    // The label, a column for the check marks when any item has one, and
    // at the right end the shortcuts or the mark of a submenu.
    float const right_column = std::max(shortcut_width > 0 ? shortcut_width + 3 * figure : 0.0f,
        any_children ? 2 * figure : 0.0f);
    float const columns = label_width + (any_checked ? 2 * figure : 0.0f) + right_column;
    int const inset = menu_inset();
    int const wanted = static_cast<int>(std::ceil(columns)) + 4 * t.padding + 2 * inset;
    int const least = static_cast<int>(std::ceil(12 * figure)) + 4 * t.padding + 2 * inset;
    int const box_width = std::min(std::max(wanted, level.least_width > 0 ? level.least_width : least), std::max(1, width));
    int room = std::max(1, height);
    int x = level.x;
    int y = level.y;
    // A select's list goes under it, or over it where that has more
    // room and the list needs it, and never covers it.
    bool over = false;
    if (level.above >= 0) {
        if (level.most_rows > 0)
            rows_height = std::min(rows_height, static_cast<int>(level.most_rows) * menu_row_height());
        int const under = height - level.y;
        over = rows_height + 2 * inset > under && level.above > under;
        room = std::max(menu_row_height() + 2 * inset, over ? level.above : under);
    }
    // A menu with more rows than the window has room for is scrolled. One
    // that hangs from a bar — a folder of bookmarks, the chevrons, a
    // button's menu — hangs under what opened it, or stands over it where
    // that side has more room: it does not cover what opened it, nor the
    // bars above that. One opened at the pointer has the window's height.
    bool const tall = !parent && level.above < 0 && rows_height + 2 * inset > room;
    bool const hangs = tall && (level.bookmark_folder != 0 || level.right_aligned);
    bool const tall_up = hangs && level.y > height - level.y;
    int const strip = menu_scroll_strip_height();
    if (hangs)
        room = std::max(3 * menu_row_height() + 2 * strip + 2 * inset, tall_up ? level.y : height - level.y);
    int box_height = std::min(rows_height + 2 * inset, room);
    // (Cut short, a list ends with a whole row.)
    if (level.above >= 0 && rows_height + 2 * inset > room)
        box_height = std::max(1, (room - 2 * inset) / menu_row_height()) * menu_row_height() + 2 * inset;
    // Scrolled, a menu has a strip at its top and one at its foot, and
    // whole rows between them. (A submenu as well, which is as tall as the
    // window when it has more rows than that.)
    // (Where every row is as tall as the next, it ends with a whole one.)
    bool const scrolled = level.above < 0 && rows_height + 2 * inset > box_height;
    bool const even_rows = std::none_of(level.items.begin(), level.items.end(), [](MenuItem const& item) { return item.separator(); });
    if (scrolled && even_rows)
        box_height = std::max(1, (box_height - 2 * inset - 2 * strip) / menu_row_height()) * menu_row_height() + 2 * strip + 2 * inset;
    if (parent && level.parent_row && *level.parent_row < parent->rows.size()) {
        // To the parent's right; to its left when only that side has
        // room; and with room on neither, against the window's edge on
        // the roomier side, over as little of the parent as it can be.
        int const overlap = 2 * t.border_width;
        int const to_right = parent->box.right() - overlap;
        int const to_left = parent->box.x - box_width + overlap;
        // (A menu that opened to its own parent's left goes on leftwards
        // while there is room, and does not fold back over that parent.)
        bool const leftwards = grandparent != nullptr && parent->box.x < grandparent->box.x;
        if (leftwards && to_left >= 0)
            x = to_left;
        else if (to_right + box_width <= width)
            x = to_right;
        else if (to_left >= 0)
            x = to_left;
        else
            x = width - parent->box.right() >= parent->box.x ? width - box_width : 0;
        y = parent->rows[*level.parent_row].y - inset;
    } else if (level.above >= 0) {
        if (over)
            y = level.above - box_height;
    } else {
        if (level.right_aligned)
            x -= box_width;
        else if (x + box_width > width)
            x = level.x - box_width;
        if (hangs)
            y = tall_up ? level.y - box_height : level.y;
        else if (y + box_height > height)
            y = level.y - box_height >= 0 ? level.y - box_height : height - box_height;
    }
    x = std::clamp(x, 0, std::max(0, width - box_width));
    y = std::clamp(y, 0, std::max(0, height - box_height));
    MenuBox box;
    box.box = Rect { x, y, box_width, box_height };
    int row_y = y + inset;
    int rows_foot = box.box.bottom() - inset;
    if (scrolled) {
        box.scroll_up = Rect { x + inset, y + inset, box_width - 2 * inset, strip };
        box.scroll_down = Rect { x + inset, box.box.bottom() - inset - strip, box_width - 2 * inset, strip };
        row_y += strip;
        rows_foot -= strip;
    }
    for (std::size_t i = 0; i < level.items.size(); ++i) {
        // The rows scrolled past have no box: nothing is on them.
        if (i < level.first_row) {
            box.rows.push_back(Rect {});
            continue;
        }
        MenuItem const& item = level.items[i];
        int const row_height = item.separator() ? menu_separator_height() : menu_row_height();
        if (row_y + row_height > rows_foot)
            break;
        box.rows.push_back(Rect { x + inset, row_y, box_width - 2 * inset, row_height });
        row_y += row_height;
    }
    return box;
}

}
